// Subprocess helper for the order-submit process-crash recovery tests (FI-001, FI-002, FI-003, FI-031, FI-058), driven by
// test_order_submit_crash_recovery.cmake: one process submits an order through the real orchestrate_submit() over a real DurableAuditSink and
// leaves through std::_Exit at a chosen point; further processes open the same store and recover it. Some lives also feed a user-data stream
// report into the order through drain_hot_inputs() and leave around the frames its durable-first publisher writes (FI-031).
//
// Real: orchestrate_submit(), DurableAuditSink (files, MAC chain, tip anchor, lock), its recovery scan, apply_recovery(), StartupRecovery,
// SubmitReadiness with its ReconnectBarrier, the sweep transport (SweepPump/SweepJob), poll_once(), the durable-first reconcile publisher,
// drain_user_data_events() and UserDataDurablePublisher.
// Scripted: the submit port and the query port (local functions; each call is one line appended to a file, no network), the user-data stream
// reports (events built here and pushed into the ring a WebSocket session would fill), the private-stream feed
// and the account refresh of the readiness probe, and the clocks of the barrier and the reconcile loop. One thread plays both the hot and the
// reconcile side; they still talk through the rings only.
//
// Crash points are reached through the two dependency-injection ports, with no hook in production code. std::_Exit ends the process without
// destructors or atexit handlers. The forced-kill actions (test_order_submit_forced_kill.cmake) add the other kind: a process that submits in a
// loop and is killed from outside, at a moment nothing in it chose. Neither says anything about power loss: written data stays in the OS cache.
#include <hengyuan/live_submit_orchestrator.hpp>
#include <hengyuan/startup_recovery.hpp>
#include <hengyuan/sweep_pump.hpp>
#include <hengyuan/synthetic_readiness.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

using namespace hy;
namespace fs = std::filesystem;

namespace {

constexpr int kCrashExit = 73;
constexpr std::uint32_t kKeyId = 17;
constexpr std::uint32_t kSymbol = 1;
constexpr std::uint32_t kSequence = 1;
constexpr std::int64_t kIntentNowMs = 1'000;  // fixed, so that "the same intent again" is the same client order id in every process
constexpr std::int64_t kPrice = 1'000;
constexpr std::int64_t kQty = 10;
constexpr std::int64_t kPartialQty = 4;
constexpr std::int64_t kExchangeOrderId = 4242;

std::string g_phase;

[[noreturn]] void fail(const std::string& what) {
    std::cerr << g_phase << ": " << what << '\n';
    std::exit(1);
}

#define REQUIRE(condition)                                                                        \
    do {                                                                                          \
        if (!(condition)) fail("line " + std::to_string(__LINE__) + ": expected " #condition);    \
    } while (false)

[[noreturn]] void crash(std::string_view where) {
    std::cout << g_phase << ": leaving the process " << where << std::endl;
    std::_Exit(kCrashExit);
}

// --- files the processes share -------------------------------------------------------------------------------------------------

struct Files {
    fs::path directory;
    fs::path log() const { return directory / "audit.log"; }
    fs::path posts() const { return directory / "posts.txt"; }
    fs::path queries() const { return directory / "queries.txt"; }
    fs::path done() const { return directory / "done.txt"; }  // one line per orchestrate_submit() that returned
};

void append_line(const fs::path& path, std::string_view line) {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    out << line << '\n';
    out.close();
    if (!out) fail("could not record a port call in " + path.string());
}

std::size_t count_lines(const fs::path& path, std::string_view only = {}) {
    std::ifstream in(path, std::ios::binary);
    std::size_t n = 0;
    for (std::string line; std::getline(in, line);) {
        if (only.empty() || line == only) ++n;
    }
    return n;
}

// --- the scripted ports ----------------------------------------------------------------------------------------------------------

enum class CrashPoint : std::uint8_t {
    None,
    AfterIntent,    // the Intent frame is durable; Prepared is not written
    AfterPrepared,  // the Prepared frame is durable; the submit port has not been entered
    InPort,         // the request "left" (recorded); no reply reached the caller
    BeforeOutcome,  // the reply arrived; its outcome frame is not written
    AfterOutcome,   // the outcome frame is durable; memory has not moved yet
    BeforeFinal,    // reconcile: the exchange gave a final state; the final frame is not written
    AfterFinal,     // reconcile: the final frame is durable; it has not been published to memory
    BeforeStream,         // stream: a report was taken from the ring; its frame is not written
    AfterStream,          // stream: the report's frame is durable; memory has not moved yet
    BetweenStreamFrames,  // stream, recovered order: the Ambiguous frame in front of the report is durable; the report's frame is not written
};

// The durable port handed to the orchestrator and the reconcile publisher: the real sink's adapters, with a place to leave the process
// before or after one particular append.
struct CrashingAudit {
    DurableAuditSink* sink{nullptr};
    CrashPoint point{CrashPoint::None};
    const PositionTruth* truth{nullptr};

    // At a stream crash point nothing of the report may be in memory yet: the order had no fill before it.
    void require_nothing_folded() const { REQUIRE(truth->net_qty_ticks(kSymbol) == 0); }

    static bool is_outcome(AuditEventType type) noexcept {
        return type != AuditEventType::OrderIntentCreated && type != AuditEventType::OrderSubmitPrepared;
    }

    static AuditAppendResult append(void* self, const AuditRecord& record, std::int64_t now_ms) noexcept {
        auto& a = *static_cast<CrashingAudit*>(self);
        if (a.point == CrashPoint::BeforeOutcome && is_outcome(record.event_type)) crash("before the outcome frame");
        if (a.point == CrashPoint::BeforeFinal && is_exchange_final(record.resulting_state)) crash("before the final frame");
        const bool from_stream = record.event_type == AuditEventType::UserDataStreamEventObserved;
        if (a.point == CrashPoint::BeforeStream && from_stream) {
            a.require_nothing_folded();
            crash("before the stream report's frame");
        }
        const AuditAppendResult r = durable_audit_sink_append_adapter(a.sink, record, now_ms);
        if (!r.acked()) return r;
        if (a.point == CrashPoint::AfterIntent && record.event_type == AuditEventType::OrderIntentCreated) crash("after the Intent ACK");
        if (a.point == CrashPoint::AfterPrepared && record.event_type == AuditEventType::OrderSubmitPrepared) crash("after the Prepared ACK");
        if (a.point == CrashPoint::AfterOutcome && is_outcome(record.event_type)) crash("after the outcome ACK");
        if (a.point == CrashPoint::AfterFinal && is_exchange_final(record.resulting_state)) crash("after the final ACK");
        if (a.point == CrashPoint::AfterStream && from_stream) {
            a.require_nothing_folded();
            crash("after the stream report's ACK");
        }
        if (a.point == CrashPoint::BetweenStreamFrames && record.event_type == AuditEventType::OrderAmbiguous) {
            a.require_nothing_folded();
            crash("between the Ambiguous frame and the stream report's frame");
        }
        return r;
    }
    static bool fenced(void* self) noexcept { return durable_audit_sink_fenced_adapter(static_cast<CrashingAudit*>(self)->sink); }
    static ClosureAppendResult closure(void* self, const never_sent::ClosureTarget& target, const AuditRecord& record,
                                       std::int64_t now_ms) noexcept {
        return durable_audit_sink_closure_adapter(static_cast<CrashingAudit*>(self)->sink, target, record, now_ms);
    }

    DurableOrderAuditPort port() noexcept { return DurableOrderAuditPort{&append, &fenced, this, &closure}; }
};

struct Submitter {
    const Files* files{nullptr};
    CrashPoint point{CrashPoint::None};
    SubmitResponse reply{};
};

SubmitResponse fake_submit(const char* coid, std::uint32_t, OrderSide, OrderType, std::int64_t, std::int64_t, const SymbolRules&,
                           void* self) {
    auto& s = *static_cast<Submitter*>(self);
    append_line(s.files->posts(), coid);
    if (s.point == CrashPoint::InPort) crash("after the send, before any reply");
    return s.reply;
}

std::uint32_t fake_rules_version(void*) { return 1; }

// What the fake exchange says. It answers only for an id it received (posts.txt) and only when the phase lets it; otherwise the query is
// Inconclusive, which is what the real adapter says about an order it cannot positively identify.
struct Exchange {
    const Files* files{nullptr};
    bool answering{false};
    OrderState state{OrderState::Ambiguous};
    std::int64_t filled{0};
};

QueryResult fake_query(const OrderExpectation& expected, void* self) {
    auto& e = *static_cast<Exchange*>(self);
    const std::string coid(expected.client_order_id.view());
    append_line(e.files->queries(), coid);
    QueryResult r{};
    if (!e.answering || count_lines(e.files->posts(), coid) == 0) return r;
    r.outcome = QueryOutcome::Found;
    r.confirmed_state = e.state;
    r.exchange_order_id = kExchangeOrderId;
    r.filled_qty_ticks = e.filled;
    r.avg_fill_price_ticks = e.filled > 0 ? kPrice : 0;
    return r;
}

SymbolRules make_rules() noexcept {
    SymbolRules rules{};
    std::memcpy(rules.symbol, "BTCUSDT", sizeof("BTCUSDT"));
    rules.is_trading = true;
    rules.min_price_ticks = 100;
    rules.max_price_ticks = 10'000'000;
    rules.tick_size_ticks = 100;
    rules.min_qty_ticks = 1;
    rules.max_qty_ticks = 1'000'000;
    rules.step_size_ticks = 1;
    rules.min_notional_ticks = 1'000;
    rules.price_scale = 0;
    rules.qty_scale = 8;
    rules.rules_version = 1;
    return rules;
}

// --- one life of the process -----------------------------------------------------------------------------------------------------

struct Life {
    const Files& files;
    std::array<std::byte, kKekSize> kek{};
    std::unique_ptr<KeyRing> keys;
    std::unique_ptr<DurableAuditSink> sink;
    CrashingAudit audit_port{};

    AuditRingSink audit;
    KillSwitch kill_switch;
    DryRunEvidenceChain evidence;
    SpotRateLimitTracker rate_limiter;
    InFlightRegistry in_flight;
    OrderFillContext fill_context;
    PositionTruth truth;
    SymbolRules rules{make_rules()};
    AccountSnapshot account{};

    ToReconcileRing to_reconcile;
    ReconcileEventRing reconcile_events;
    SweepRequestRing sweep_requests;
    OrderTracker tracker;
    SweepJob sweep_job{sweep_requests};
    StartupRecovery recovery{60'000};
    std::unique_ptr<SubmitReadiness> readiness;
    std::unique_ptr<SweepPump> pump;
    ReconcileDurablePublisher publisher;
    UserDataWsEventRing user_events;
    UserDataDurablePublisher user_publisher;

    Submitter submitter{};
    Exchange exchange{};
    OrchestratorContext ctx{};
    RecoveryApplyResult applied{};
    bool recovery_applied{false};
    std::int64_t clock_ms{1'000};  // the barrier's and the reconcile loop's monotonic clock

    explicit Life(const Files& f) : files(f) {
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x31u + i);
        keys = std::make_unique<KeyRing>(std::span<const std::byte, kKekSize>(kek.data(), kek.size()));
        std::array<std::byte, 32> plaintext{};
        for (std::size_t i = 0; i < plaintext.size(); ++i) plaintext[i] = static_cast<std::byte>(0x71u + i);
        WrappedKeyRecord wrapped{};
        REQUIRE(keys->add_key(kKeyId, std::span<const std::byte>(plaintext), wrapped) == KeyRingAddStatus::Ok);

        sink = std::make_unique<DurableAuditSink>(files.log().string(), *keys, kKeyId);
        REQUIRE(sink->is_open());
        REQUIRE(!sink->fenced());
        audit_port.sink = sink.get();
        audit_port.truth = &truth;

        AccountSnapshotBuilder builder;
        builder.set_can_trade(true);
        REQUIRE(builder.add_asset("USDT", 999'999, 0) == AccountSnapshotError::None);
        REQUIRE(builder.build(900, account) == AccountSnapshotError::None);

        audit.set_available(true);
        kill_switch.operator_reset();
        evidence.record(EvidencePath::SubmitSuccess, 1, 0xABCD, 1);
        evidence.record(EvidencePath::SubmitReject, 2, 0xABCD, 1);
        evidence.record(EvidencePath::SubmitAmbiguous, 3, 0xABCD, 1);
        evidence.record(EvidencePath::KillSwitch, 4, 0xABCD, 1);
        rate_limiter.configure(6000, 500, 60000, 5000, 100, 10);

        readiness = std::make_unique<SubmitReadiness>(recovery, kill_switch,
                                                      ReadinessProbe{&read_feed, &read_recovery, &read_clock, this});
        pump = std::make_unique<SweepPump>(*readiness, sweep_requests, SweepAccountProbe{&account_refreshed, nullptr});
        REQUIRE(publisher.set_port(audit_port.port()));
        REQUIRE(user_publisher.set_port(audit_port.port()));

        submitter.files = &files;
        exchange.files = &files;

        ctx.audit = &audit;
        ctx.kill_switch = &kill_switch;
        ctx.readiness = readiness.get();
        ctx.sweep = pump.get();
        ctx.evidence = &evidence;
        ctx.signer_ready = true;
        ctx.depth_synced = true;
        ctx.rate_limiter = &rate_limiter;
        ctx.in_flight = &in_flight;
        ctx.fill_context = &fill_context;
        ctx.position_truth = &truth;
        ctx.to_reconcile = &to_reconcile;
        ctx.reconcile_events = &reconcile_events;
        ctx.reconcile_durable = &publisher;
        ctx.user_data_events = &user_events;
        ctx.user_data_durable = &user_publisher;
        ctx.durable_audit = audit_port.port();
        ctx.symbol_rules = &rules;
        ctx.account = &account;
        ctx.base_asset = "BTC";
        ctx.quote_asset = "USDT";
        ctx.now_ms = kIntentNowMs;
        ctx.exposure_limits.freshness_max_age_ms = 30'000;
        ctx.exposure_limits.single_order_notional_cap = 500'000;
        ctx.exposure_limits.total_exposure_notional_cap = 1'000'000;
        ctx.price_ticks = kPrice;
        ctx.qty_ticks = kQty;
        ctx.symbol_id = kSymbol;
        ctx.sequence = kSequence;
        ctx.confirmation = OrderConfirmation{true, kSymbol, OrderSide::Buy, OrderType::Limit, kPrice, kQty, 1'000'000, 60'000};
        ctx.submit_port = SubmitPort{&fake_submit, &submitter, &fake_rules_version};
    }

    static FeedObservation read_feed(void* self) noexcept {
        const std::int64_t now = static_cast<Life*>(self)->clock_ms;
        FeedObservation o{};
        o.generation = 1;
        o.connected = true;
        o.last_activity_ms = now;
        o.sampled_at_ms = now;
        return o;
    }
    static RecoveryObservation read_recovery(void* self) noexcept { return static_cast<Life*>(self)->observe(); }
    static bool read_clock(void*) noexcept { return true; }
    static bool account_refreshed(void*, std::uint64_t) noexcept { return true; }

    RecoveryObservation observe() noexcept {
        RecoveryObservation o{};
        o.clock_synced = true;
        o.exchange_info_loaded = true;
        o.sink_open = sink->is_open();
        o.sink_fenced = sink->fenced();
        o.scan_status = sink->recovery_status();
        o.recovery_applied = recovery_applied;
        o.recovered_orders = applied.recovered;
        o.applied_orders = applied.applied;
        o.unconfirmed_orders =
            tally_recovered_orders_by_shadow(in_flight, fill_context, sink->recovered_checkpoints()).unconfirmed;
        o.account_fresh = true;
        o.user_data_connected = true;
        return o;
    }

    // The start of a process, in the order PrivateStreamPipeline::advance_recovery() takes it.
    void start() {
        REQUIRE(recovery.update(observe(), clock_ms) == RunState::Recovering);
        applied = apply_recovery(sink->recovered_checkpoints(), in_flight, to_reconcile, truth, fill_context,
                                 [this](std::uint32_t id) noexcept { return id == kSymbol ? rules : SymbolRules{}; });
        REQUIRE(applied.ok());
        recovery_applied = true;
        (void)recovery.update(observe(), clock_ms);
    }

    // One cycle of both loops.
    void tick() {
        clock_ms += 250;
        drain_hot_inputs(ctx);
        poll_once(tracker, to_reconcile, reconcile_events, QueryPort{&fake_query, &exchange}, ReconcilePollPolicy{},
                  ReconcileTime{std::chrono::milliseconds{clock_ms}}, OrderRecord::kClockUnset, &sweep_job);
        drain_hot_inputs(ctx);
        (void)recovery.update(observe(), clock_ms);
    }
    void run(int ticks) {
        for (int i = 0; i < ticks; ++i) tick();
    }

    bool may_submit() noexcept { return readiness->authorize(kIntentNowMs).ready(); }
};

const std::string& intent_coid() {
    static const std::string coid(make_client_order_id(kIntentNowMs, kSequence, kSymbol).view());
    return coid;
}

// --- the first life --------------------------------------------------------------------------------------------------------------

CrashPoint parse_point(std::string_view name) {
    if (name == "after-intent") return CrashPoint::AfterIntent;
    if (name == "after-prepared") return CrashPoint::AfterPrepared;
    if (name == "in-port") return CrashPoint::InPort;
    if (name == "before-outcome") return CrashPoint::BeforeOutcome;
    if (name == "after-outcome") return CrashPoint::AfterOutcome;
    if (name == "before-final") return CrashPoint::BeforeFinal;
    if (name == "after-final") return CrashPoint::AfterFinal;
    if (name == "before-stream") return CrashPoint::BeforeStream;
    if (name == "after-stream") return CrashPoint::AfterStream;
    if (name == "between-stream-frames") return CrashPoint::BetweenStreamFrames;
    fail("unknown crash point");
}

SubmitResponse parse_reply(std::string_view name) {
    SubmitResponse r{};
    r.outcome = SubmitOutcome::Accepted;
    r.exchange_order_id = kExchangeOrderId;
    if (name == "accepted") {
        r.exchange_status = OrderState::Accepted;
    } else if (name == "partial") {
        r.exchange_status = OrderState::PartialFill;
        r.filled_qty_ticks = kPartialQty;
        r.avg_fill_price_ticks = kPrice;
    } else if (name == "filled") {
        r.exchange_status = OrderState::Filled;
        r.filled_qty_ticks = kQty;
        r.avg_fill_price_ticks = kPrice;
    } else if (name == "expired") {
        r.exchange_status = OrderState::Expired;  // FI-058: a state no new order can be in
    } else {
        fail("unknown reply");
    }
    return r;
}

int submit_and_crash(const Files& files, std::string_view point, std::string_view reply) {
    REQUIRE(fs::is_empty(files.directory));
    const auto life = std::make_unique<Life>(files);
    life->start();
    life->run(2);  // an empty store: the barrier's sweep has nothing to ask about
    REQUIRE(life->may_submit());

    life->audit_port.point = parse_point(point);
    life->submitter.point = life->audit_port.point;
    life->submitter.reply = parse_reply(reply);
    const OrchestratorResult r = orchestrate_submit(life->ctx);
    fail("orchestrate_submit returned (gate " + std::to_string(static_cast<int>(r.gate)) + ") instead of leaving the process");
}

// --- killed from outside -------------------------------------------------------------------------------------------------------

std::string coid_of(std::uint32_t sequence) { return std::string(make_client_order_id(kIntentNowMs, sequence, kSymbol).view()); }

// A store with nothing in it, made by a process that ends normally: the kill is about orders, not about creating the files.
int init_store(const Files& files) {
    REQUIRE(fs::is_empty(files.directory));
    const auto life = std::make_unique<Life>(files);
    life->start();
    return 0;
}

// Orders one after another, each filled by its reply, until submit-and-kill ends the process. It never returns.
int submit_until_killed(const Files& files) {
    const auto life = std::make_unique<Life>(files);
    life->start();
    life->run(2);
    REQUIRE(life->may_submit());
    // The fixture's limits are sized for one order; here they must not be what stops the loop.
    // Windows of a day: a reservation that straddles a window boundary is refused, and the 10s ORDERS window would reach one.
    life->rate_limiter.configure(1'000'000'000, 0, 1'000'000'000, 0, 1'000'000'000, 0, RateLimitBudgetSplit::default_split(),
                                 std::chrono::steady_clock::now(), 86'400, 86'400, 86'400);
    life->ctx.exposure_limits.single_order_notional_cap = 1'000'000'000'000;
    life->ctx.exposure_limits.total_exposure_notional_cap = 1'000'000'000'000;
    life->submitter.reply = parse_reply("filled");
    for (std::uint32_t sequence = 1; sequence <= 5'000; ++sequence) {
        // The in-memory diagnostic ring holds 1024 records and refuses orders once full; nothing in this fixture drains it.
        life->ctx.audit->clear();
        life->ctx.sequence = sequence;
        const OrchestratorResult r = orchestrate_submit(life->ctx);
        if (r.gate != OrchestratorGate::SubmitFilled) {
            fail("order " + std::to_string(sequence) + " stopped at gate " + std::to_string(static_cast<int>(r.gate)) + " reason " + std::to_string(r.final_refusal ? static_cast<int>(*r.final_refusal) : 0) + " closure " + std::to_string(static_cast<int>(r.closure)) +
                 " frames " + std::to_string(life->sink->frame_count()));
        }
        append_line(files.done(), coid_of(sequence));
    }
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}

// Starts submit-until-killed on the same store as a child process and ends it from outside after `after`: SIGKILL on POSIX, TerminateProcess on
// Windows. It returns only once the child is gone, so its handles on the store are closed. The parent does the killing itself:
// execute_process(TIMEOUT) in a newer CMake reported the timeout and left the child running.
int submit_and_kill(std::string self, const Files& files, std::chrono::milliseconds after) {
    std::string directory = files.directory.string();
#ifdef _WIN32
    std::string command = "\"" + self + "\" submit-until-killed \"" + directory + "\"";
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    REQUIRE(CreateProcessA(self.c_str(), command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &child) != 0);
    REQUIRE(WaitForSingleObject(child.hProcess, static_cast<DWORD>(after.count())) == WAIT_TIMEOUT);  // still running
    REQUIRE(TerminateProcess(child.hProcess, 9) != 0);
    REQUIRE(WaitForSingleObject(child.hProcess, 30'000) == WAIT_OBJECT_0);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
#else
    std::string action = "submit-until-killed";
    char* arguments[] = {self.data(), action.data(), directory.data(), nullptr};
    pid_t child = 0;
    REQUIRE(posix_spawn(&child, self.c_str(), nullptr, nullptr, arguments, environ) == 0);
    std::this_thread::sleep_for(after);
    REQUIRE(kill(child, SIGKILL) == 0);
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);  // anything else: it had ended by itself
#endif
    return 0;
}

// Whatever instant the kill hit, the log must account for every order the port saw, and the next process must carry on from it without sending
// anything again.
int verify_after_kill(const Files& files) {
    const auto posts = static_cast<std::uint32_t>(count_lines(files.posts()));
    const auto done = static_cast<std::uint32_t>(count_lines(files.done()));
    REQUIRE(done <= posts && posts <= done + 1u);

    const auto life = std::make_unique<Life>(files);
    const RecoveryScanStatus status = life->sink->recovery_status();
    REQUIRE(!life->sink->fenced());
    REQUIRE(status == RecoveryScanStatus::Clean || status == RecoveryScanStatus::Recovered);

    // Three frames per finished order (Intent, Prepared, outcome), then what the order in progress had written: nothing, the Intent, the
    // Prepared as well, or -- posted and answered, but not yet noted in done.txt -- all three.
    const std::uint64_t frames = life->sink->frame_count();
    REQUIRE(frames >= 3ull * done);
    const std::uint64_t extra = frames - 3ull * done;
    const bool posted = posts == done + 1u;
    REQUIRE(extra <= 3u);
    REQUIRE(posted ? extra >= 2u : extra <= 2u);  // write-ahead: nothing is sent before its Prepared frame is durable

    const auto checkpoints = life->sink->recovered_checkpoints();
    const bool open_order = extra == 2u;
    REQUIRE(checkpoints.size() == (open_order ? 1u : 0u));
    REQUIRE(life->sink->recovered_intent_orphans() == (extra == 1u ? 1u : 0u));
    if (open_order) {
        REQUIRE(status == RecoveryScanStatus::Recovered);
        REQUIRE(checkpoints[0].client_order_id.view() == coid_of(done + 1u));
        REQUIRE(checkpoints[0].resulting_state == OrderState::Ambiguous);
    }

    life->start();
    if (open_order) {
        REQUIRE(life->in_flight.is_in_flight(coid_of(done + 1u)));
        REQUIRE(!life->may_submit());
        life->exchange.answering = true;  // it answers only for an id that is in posts.txt
        life->exchange.state = OrderState::Filled;
        life->exchange.filled = kQty;
        life->run(12);
        REQUIRE(count_lines(files.queries(), coid_of(done + 1u)) > 0u);
        REQUIRE(life->in_flight.is_in_flight(coid_of(done + 1u)) == !posted);  // an order the exchange never got stays unknown
    } else {
        life->run(8);
        REQUIRE(life->may_submit());
    }
    REQUIRE(count_lines(files.posts()) == posts);
    std::cout << "orders=" << posts << " extra=" << extra << " posted=" << posted << std::endl;
    return 0;
}

// --- the user-data stream --------------------------------------------------------------------------------------------------------

// One execution report about the order, as the session would put it in the ring. Quantities are ticks at the rules' qty_scale of 8.
void push_report(Life& life, OrderState status, std::int64_t filled) {
    UserDataWsEvent ev{};
    ev.kind = UserDataEventKind::ExecutionReport;
    ev.generation = 1;  // the generation read_feed() reports
    std::snprintf(ev.coid.id, sizeof(ev.coid.id), "%s", intent_coid().c_str());
    ev.exchange_order_id = kExchangeOrderId;
    ev.order_status = status;
    ev.order_status_known = true;
    ev.side = OrderSide::Buy;
    ev.side_known = true;
    std::snprintf(ev.cumulative_filled_qty_raw, sizeof(ev.cumulative_filled_qty_raw), "0.%08lld", static_cast<long long>(filled));
    std::snprintf(ev.cumulative_quote_qty_raw, sizeof(ev.cumulative_quote_qty_raw), "0");
    REQUIRE(life.user_events.try_push(ev));
}

// The order is accepted and its outcome frame is durable; then the stream reports on it, and the process leaves around the report's frame.
int submit_then_stream(const Files& files, CrashPoint point, OrderState status, std::int64_t filled) {
    REQUIRE(fs::is_empty(files.directory));
    const auto life = std::make_unique<Life>(files);
    life->start();
    life->run(2);
    REQUIRE(life->may_submit());
    life->submitter.reply = parse_reply("accepted");
    REQUIRE(orchestrate_submit(life->ctx).gate == OrchestratorGate::SubmitAccepted);
    REQUIRE(life->sink->frame_count() == 3u);
    life->audit_port.point = point;
    push_report(*life, status, filled);
    drain_hot_inputs(life->ctx);
    fail("the report never reached the durable port at the crash point");
}

// --- later lives -----------------------------------------------------------------------------------------------------------------

struct Expected {
    std::size_t posts{0};
    std::uint64_t frames{0};
    OrderState state{OrderState::Ambiguous};
    std::int64_t filled{0};
    std::int64_t exchange_order_id{0};
};

// What the restarted process finds: one open order, registered, with the right state, and nothing sent by finding it.
void require_recovered_order(Life& life, const Expected& want) {
    REQUIRE(count_lines(life.files.posts()) == want.posts);
    REQUIRE(count_lines(life.files.posts(), intent_coid()) == want.posts);
    REQUIRE(life.sink->recovery_status() == RecoveryScanStatus::Recovered);
    REQUIRE(life.sink->frame_count() == want.frames);
    REQUIRE(life.sink->recovered_never_sent() == 0u);
    REQUIRE(life.sink->recovered_intent_orphans() == 0u);
    const auto checkpoints = life.sink->recovered_checkpoints();
    REQUIRE(checkpoints.size() == 1u);
    REQUIRE(checkpoints[0].client_order_id.view() == intent_coid());
    REQUIRE(checkpoints[0].resulting_state == want.state);
    REQUIRE(checkpoints[0].intended_price_ticks == kPrice);
    REQUIRE(checkpoints[0].intended_qty_ticks == kQty);
    REQUIRE(checkpoints[0].filled_qty_ticks == want.filled);
    REQUIRE(checkpoints[0].exchange_order_id == want.exchange_order_id);
    life.start();
    REQUIRE(life.in_flight.is_in_flight(intent_coid()));
    REQUIRE(life.truth.net_qty_ticks(kSymbol) == want.filled);
}

// For an order the exchange has not answered for since the restart. Neither a new order nor the same intent again reaches the submit port:
// first because the barrier is shut, then with the barrier bypassed on purpose, so that the recovered in-flight slot has to refuse alone.
void require_no_send(Life& life, const Expected& want) {
    const std::uint64_t frames = life.sink->frame_count();
    REQUIRE(!life.may_submit());
    life.ctx.sequence = kSequence + 1;
    REQUIRE(orchestrate_submit(life.ctx).gate == OrchestratorGate::NotReady);
    life.ctx.sequence = kSequence;
    REQUIRE(orchestrate_submit(life.ctx).gate == OrchestratorGate::NotReady);
    SyntheticReadiness bypass(life.kill_switch);
    life.ctx.readiness = &bypass.readiness();
    life.ctx.sweep = nullptr;
    const OrchestratorResult again = orchestrate_submit(life.ctx);
    life.ctx.readiness = life.readiness.get();
    life.ctx.sweep = life.pump.get();
    if (count_lines(life.files.posts()) != want.posts) fail("RESEND: the submit port was entered again after a restart");
    REQUIRE(again.gate == OrchestratorGate::DuplicateInFlight);
    REQUIRE(life.sink->frame_count() == frames);
}

// FI-001: nothing after the Intent frame. Run twice; the second run shows the first changed nothing.
int intent_only(const Files& files) {
    const auto life = std::make_unique<Life>(files);
    REQUIRE(count_lines(files.posts()) == 0u);
    REQUIRE(life->sink->recovery_status() == RecoveryScanStatus::Clean);
    REQUIRE(life->sink->frame_count() == 1u);
    REQUIRE(life->sink->recovered_checkpoints().empty());
    REQUIRE(life->sink->recovered_intent_orphans() == 1u);
    life->start();
    REQUIRE(life->in_flight.count() == 0u);
    life->run(8);
    REQUIRE(life->recovery.state() == RunState::Ready);
    REQUIRE(life->may_submit());
    REQUIRE(count_lines(files.queries()) == 0u);
    REQUIRE(count_lines(files.posts()) == 0u);
    REQUIRE(life->sink->frame_count() == 1u);
    return 0;
}

// The exchange gives no usable answer: the order stays unknown, the barrier stays shut, and nothing is written or sent.
int unanswered(const Files& files, const Expected& want) {
    const auto life = std::make_unique<Life>(files);
    require_recovered_order(*life, want);
    const std::size_t queries_before = count_lines(files.queries(), intent_coid());
    require_no_send(*life, want);
    life->run(12);  // 3 s: inside the quarantine window
    REQUIRE(count_lines(files.queries(), intent_coid()) > queries_before);
    REQUIRE(count_lines(files.queries()) == count_lines(files.queries(), intent_coid()));
    REQUIRE(life->recovery.state() == RunState::Reconciling);
    REQUIRE(!life->may_submit());
    REQUIRE(life->in_flight.is_in_flight(intent_coid()));
    const OrderFillContextEntry* entry = life->fill_context.find(intent_coid());
    REQUIRE(entry != nullptr);
    REQUIRE(entry->shadow.state == OrderState::Ambiguous);
    REQUIRE(life->sink->frame_count() == want.frames);
    require_no_send(*life, want);
    return 0;
}

// No answer for longer than the quarantine's hard cap: the order goes to the operator. It is not closed, not released, not sent again.
int escalate(const Files& files, const Expected& want) {
    const auto life = std::make_unique<Life>(files);
    require_recovered_order(*life, want);
    life->run(80);  // 20 s
    const OrderFillContextEntry* entry = life->fill_context.find(intent_coid());
    REQUIRE(entry != nullptr);
    REQUIRE(entry->shadow.state == OrderState::EscalatedToOperator);
    REQUIRE(life->in_flight.is_in_flight(intent_coid()));
    REQUIRE(life->recovery.state() != RunState::Ready);
    REQUIRE(!life->may_submit());
    REQUIRE(life->sink->frame_count() > want.frames);
    require_no_send(*life, want);
    return 0;
}

// An escalated order stays escalated across a restart, even if the fake exchange would now answer for it.
int escalated_restart(const Files& files, std::size_t posts) {
    const auto life = std::make_unique<Life>(files);
    REQUIRE(life->sink->recovery_status() == RecoveryScanStatus::Recovered);
    REQUIRE(life->sink->recovered_checkpoints().size() == 1u);
    REQUIRE(life->sink->recovered_checkpoints()[0].resulting_state == OrderState::EscalatedToOperator);
    const std::size_t queries_before = count_lines(files.queries());
    life->start();
    life->exchange.answering = true;
    life->exchange.state = OrderState::Filled;
    life->exchange.filled = kQty;
    life->run(20);
    REQUIRE(count_lines(files.queries()) == queries_before);
    REQUIRE(life->in_flight.is_in_flight(intent_coid()));
    REQUIRE(life->recovery.state() != RunState::Ready);
    REQUIRE(!life->may_submit());
    require_no_send(*life, Expected{posts, 0, OrderState::EscalatedToOperator, 0, 0});
    return 0;
}

// The exchange answers the query: that, and only that, resolves the recovered order.
int converge(const Files& files, const Expected& want, OrderState to, std::int64_t filled) {
    const auto life = std::make_unique<Life>(files);
    require_recovered_order(*life, want);
    require_no_send(*life, want);
    const std::size_t queries_before = count_lines(files.queries(), intent_coid());

    life->exchange.answering = true;
    life->exchange.state = to;
    life->exchange.filled = filled;
    life->run(12);

    REQUIRE(count_lines(files.queries(), intent_coid()) > queries_before);
    REQUIRE(life->truth.net_qty_ticks(kSymbol) == filled);  // counted once, however many ticks saw the same answer
    REQUIRE(life->recovery.state() == RunState::Ready);
    REQUIRE(life->may_submit());
    REQUIRE(life->publisher.failed_appends() == 0u);
    REQUIRE(life->publisher.refused() == 0u);
    if (is_exchange_final(to)) {
        REQUIRE(!life->in_flight.is_in_flight(intent_coid()));
        REQUIRE(life->fill_context.find(intent_coid()) == nullptr);
        REQUIRE(life->sink->frame_count() > want.frames);
    } else {
        REQUIRE(life->in_flight.is_in_flight(intent_coid()));
        const OrderFillContextEntry* entry = life->fill_context.find(intent_coid());
        REQUIRE(entry != nullptr);
        REQUIRE(entry->shadow.state == to);
        REQUIRE(entry->shadow.filled_qty_ticks == filled);
        REQUIRE(entry->exchange_order_id == kExchangeOrderId);
        SyntheticReadiness bypass(life->kill_switch);
        life->ctx.readiness = &bypass.readiness();
        life->ctx.sweep = nullptr;
        REQUIRE(orchestrate_submit(life->ctx).gate == OrchestratorGate::DuplicateInFlight);
    }
    REQUIRE(count_lines(files.posts()) == want.posts);
    return 0;
}

// FI-031: the exchange says the order is finished and the process leaves around the final frame.
int crash_in_reconcile(const Files& files, const Expected& want, CrashPoint point) {
    const auto life = std::make_unique<Life>(files);
    require_recovered_order(*life, want);
    life->audit_port.point = point;
    REQUIRE(life->publisher.set_port(life->audit_port.port()));
    life->exchange.answering = true;
    life->exchange.state = OrderState::Filled;
    life->exchange.filled = kQty;
    life->run(12);
    fail("the final state never reached the durable port");
}

// A recovered order whose fate is unknown hears from the stream before any query answers.
int crash_in_stream(const Files& files, const Expected& want, CrashPoint point, OrderState status, std::int64_t filled) {
    const auto life = std::make_unique<Life>(files);
    require_recovered_order(*life, want);
    life->audit_port.point = point;
    push_report(*life, status, filled);
    drain_hot_inputs(life->ctx);
    fail("the report never reached the durable port at the crash point");
}

// The log says the order is finished: nothing is recovered, asked or sent.
int closed(const Files& files, std::size_t posts) {
    const auto life = std::make_unique<Life>(files);
    REQUIRE(life->sink->recovery_status() == RecoveryScanStatus::Clean);
    REQUIRE(life->sink->recovered_checkpoints().empty());
    REQUIRE(life->sink->recovered_intent_orphans() == 0u);
    REQUIRE(life->sink->recovered_never_sent() == 0u);
    const std::uint64_t frames = life->sink->frame_count();
    const std::size_t queries_before = count_lines(files.queries());
    life->start();
    life->exchange.answering = true;
    life->run(8);
    REQUIRE(life->recovery.state() == RunState::Ready);
    REQUIRE(life->may_submit());
    REQUIRE(life->in_flight.count() == 0u);
    REQUIRE(life->truth.net_qty_ticks(kSymbol) == 0);  // no checkpoint, so the finished order's fill is not folded in a second time
    REQUIRE(life->sink->frame_count() == frames);
    REQUIRE(count_lines(files.queries()) == queries_before);
    REQUIRE(count_lines(files.posts()) == posts);
    return 0;
}

OrderState parse_state(std::string_view name) {
    if (name == "ambiguous") return OrderState::Ambiguous;
    if (name == "accepted") return OrderState::Accepted;
    if (name == "partial") return OrderState::PartialFill;
    if (name == "filled") return OrderState::Filled;
    if (name == "expired") return OrderState::Expired;
    if (name == "canceled") return OrderState::Cancelled;
    fail("unknown state");
}

std::uint64_t parse_number(const char* text) { return std::strtoull(text, nullptr, 10); }

// An order whose fate the log does not know yet: Ambiguous, nothing filled, no exchange order id.
Expected unresolved(const char* posts, const char* frames) {
    return Expected{static_cast<std::size_t>(parse_number(posts)), parse_number(frames), OrderState::Ambiguous, 0, 0};
}

}  // namespace

// Usage: order_submit_crash_probe <action> <fixture-dir> [arguments]
//   submit <point> <reply>                          first life, exits 73
//   intent-only
//   unanswered <posts> <frames>
//   escalate <posts> <frames>
//   escalated-restart <posts>
//   converge <posts> <frames> <from> <from-filled> <from-exchange-id> <to> <to-filled>
//   crash-in-reconcile <posts> <frames> <point>     exits 73
//   submit-then-stream <point> <status> <filled>    first life, exits 73
//   crash-in-stream <posts> <frames> <point> <status> <filled>    exits 73
//   closed <posts>
//   init-store
//   submit-until-killed                             never returns
//   submit-and-kill <milliseconds>                  runs submit-until-killed in a child and kills it
//   verify-after-kill                               prints orders=<n>
int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: order_submit_crash_probe <action> <fixture-dir> [arguments]\n";
        return 2;
    }
    const std::string_view action(argv[1]);
    g_phase = std::string(action);
    const Files files{fs::path(argv[2])};
    const auto arguments = [&](int n) {
        if (argc != 3 + n) fail("wrong number of arguments");
    };

    if (action == "submit") {
        arguments(2);
        return submit_and_crash(files, argv[3], argv[4]);
    }
    if (action == "intent-only") {
        arguments(0);
        return intent_only(files);
    }
    if (action == "unanswered") {
        arguments(2);
        return unanswered(files, unresolved(argv[3], argv[4]));
    }
    if (action == "escalate") {
        arguments(2);
        return escalate(files, unresolved(argv[3], argv[4]));
    }
    if (action == "escalated-restart") {
        arguments(1);
        return escalated_restart(files, parse_number(argv[3]));
    }
    if (action == "converge") {
        arguments(7);
        const Expected want{static_cast<std::size_t>(parse_number(argv[3])), parse_number(argv[4]), parse_state(argv[5]),
                            static_cast<std::int64_t>(parse_number(argv[6])), static_cast<std::int64_t>(parse_number(argv[7]))};
        return converge(files, want, parse_state(argv[8]), static_cast<std::int64_t>(parse_number(argv[9])));
    }
    if (action == "crash-in-reconcile") {
        arguments(3);
        return crash_in_reconcile(files, unresolved(argv[3], argv[4]), parse_point(argv[5]));
    }
    if (action == "submit-then-stream") {
        arguments(3);
        return submit_then_stream(files, parse_point(argv[3]), parse_state(argv[4]), static_cast<std::int64_t>(parse_number(argv[5])));
    }
    if (action == "crash-in-stream") {
        arguments(5);
        return crash_in_stream(files, unresolved(argv[3], argv[4]), parse_point(argv[5]), parse_state(argv[6]),
                               static_cast<std::int64_t>(parse_number(argv[7])));
    }
    if (action == "init-store") {
        arguments(0);
        return init_store(files);
    }
    if (action == "submit-until-killed") {
        arguments(0);
        return submit_until_killed(files);
    }
    if (action == "submit-and-kill") {
        arguments(1);
        return submit_and_kill(argv[0], files, std::chrono::milliseconds(std::stoll(argv[3])));
    }
    if (action == "verify-after-kill") {
        arguments(0);
        return verify_after_kill(files);
    }
    if (action == "closed") {
        arguments(1);
        return closed(files, parse_number(argv[3]));
    }
    std::cerr << "unknown action: " << action << '\n';
    return 2;
}
