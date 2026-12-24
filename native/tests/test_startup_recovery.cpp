// 批次 6 6b-0d: startup_recovery.hpp tests.
//
// The recovery tests use a REAL DurableAuditSink on a real temp file, and the real reconcile path
// (apply_recovery -> poll_once -> drain_reconcile_events) against a fake exchange -- the point of
// this batch is that recovery actually happens, so nothing between the log and PositionTruth is
// mocked except the exchange itself. A "restart" is a destroyed sink re-opened over the same path
// (recovery runs in the constructor), exactly as test_durable_audit_sink.cpp does it.

#include <gtest/gtest.h>
#include "reconcile_test_clock.hpp"
#include <hengyuan/startup_recovery.hpp>

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#ifdef __linux__
#include <unistd.h>
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace hy;

namespace {

// --- durable-log record builders (same shapes test_durable_audit_sink.cpp uses) -----------------

AuditRecord make_intent(const char* coid, std::int64_t price, std::int64_t qty, std::uint32_t symbol_id,
                        OrderSide side = OrderSide::Buy) {
    AuditRecord rec{};
    rec.timestamp_ms = 1000;
    rec.event_type = AuditEventType::OrderIntentCreated;
    rec.mode = ExecutionMode::Live;
    rec.symbol_id = symbol_id;
    rec.set_client_order_id(coid);
    rec.price_ticks = price;
    rec.qty_ticks = qty;
    rec.resulting_state = OrderState::Intent;
    rec.side = side;
    return rec;
}

AuditRecord make_submitted(const char* coid, std::int64_t price, std::int64_t qty, std::uint32_t symbol_id) {
    AuditRecord rec{};
    rec.timestamp_ms = 1001;
    rec.event_type = AuditEventType::OrderSubmitted;
    rec.mode = ExecutionMode::Live;
    rec.symbol_id = symbol_id;
    rec.set_client_order_id(coid);
    rec.price_ticks = price;
    rec.qty_ticks = qty;
    rec.resulting_state = OrderState::Submitting;
    return rec;
}

AuditRecord make_accepted(const char* coid, std::uint32_t symbol_id, std::int64_t exch_id) {
    AuditRecord rec{};
    rec.timestamp_ms = 1002;
    rec.event_type = AuditEventType::OrderAccepted;
    rec.mode = ExecutionMode::Live;
    rec.symbol_id = symbol_id;
    rec.set_client_order_id(coid);
    rec.exchange_order_id = exch_id;
    rec.resulting_state = OrderState::Accepted;
    return rec;
}

AuditRecord make_partial_fill(const char* coid, std::uint32_t symbol_id, std::int64_t exch_id,
                              std::int64_t filled_qty, std::int64_t avg_price) {
    AuditRecord rec{};
    rec.timestamp_ms = 1003;
    rec.event_type = AuditEventType::OrderPartialFill;
    rec.mode = ExecutionMode::Live;
    rec.symbol_id = symbol_id;
    rec.set_client_order_id(coid);
    rec.exchange_order_id = exch_id;
    rec.resulting_state = OrderState::PartialFill;
    rec.filled_qty_ticks = filled_qty;
    rec.avg_fill_price_ticks = avg_price;
    return rec;
}

AuditRecord make_cancel_requested(const char* coid, std::uint32_t symbol_id, std::int64_t exch_id,
                                  std::int64_t filled_qty, std::int64_t avg_price) {
    AuditRecord rec = make_partial_fill(coid, symbol_id, exch_id, filled_qty, avg_price);
    rec.timestamp_ms = 1004;
    rec.event_type = AuditEventType::OrderCancelRequested;
    rec.resulting_state = OrderState::CancelRequested;
    return rec;
}

std::vector<std::byte> test_key() {
    static const char kKey[] = "startup-recovery-test-key";
    std::vector<std::byte> k(sizeof(kKey) - 1);
    for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::byte>(kKey[i]);
    return k;
}

// --- fake exchange behind the real QueryPort ---------------------------------------------------

struct FakeExchange {
    QueryOutcome outcome{QueryOutcome::Inconclusive};
    OrderState state{OrderState::Filled};
    std::int64_t filled_qty{0};
    std::int64_t exchange_order_id{555};
    // Like the real adapter (binance_private_rest.hpp:query_order_impl): a request with no symbol
    // is never sent, so a recovered order that lost its symbol stays unanswered.
    bool not_sent_without_symbol{false};
    int calls{0};
    std::vector<std::string> asked;  // the client order id of every query, in order
    std::vector<OrderExpectation> expectations;  // the complete captured request for each query
};

QueryResult fake_query(const OrderExpectation& exp, void* user_data) {
    auto* fx = static_cast<FakeExchange*>(user_data);
    ++fx->calls;
    fx->asked.emplace_back(exp.client_order_id.id);
    fx->expectations.push_back(exp);
    if (fx->not_sent_without_symbol && exp.rules_snapshot_at_submit.symbol[0] == '\0') return QueryResult::not_sent();
    QueryResult r{};
    r.outcome = fx->outcome;
    r.confirmed_state = fx->state;
    r.exchange_order_id = fx->exchange_order_id;
    r.filled_qty_ticks = fx->filled_qty;
    r.avg_fill_price_ticks = fx->filled_qty > 0 ? 100 : 0;
    return r;
}

// Symbol 1 is known (scales 2/2/4); anything else is "unknown symbol" (rules_version == 0).
SymbolRules rules_for_test(std::uint32_t symbol_id) {
    SymbolRules r{};
    if (symbol_id == 1) {
        r.rules_version = 1;
        r.price_scale = 2;
        r.qty_scale = 2;
        r.quote_scale = 4;
    }
    return r;
}

SymbolRules cancel_rules_for_test(std::uint32_t symbol_id, std::uint32_t version,
                                  std::uint8_t price_scale, std::uint8_t qty_scale,
                                  std::uint8_t quote_scale) {
    SymbolRules r = rules_for_test(symbol_id);
    r.rules_version = version;
    std::memcpy(r.symbol, "BTCUSDT", sizeof("BTCUSDT") - 1);
    r.price_scale = price_scale;
    r.qty_scale = qty_scale;
    r.quote_scale = quote_scale;
    return r;
}

RecoveryObservation healthy_env_obs() {
    RecoveryObservation o;
    o.clock_synced = true;
    o.exchange_info_loaded = true;
    o.sink_open = true;
    o.sink_fenced = false;
    o.scan_status = RecoveryScanStatus::Clean;
    o.account_fresh = true;
    o.user_data_connected = true;
    return o;
}

}  // namespace

// ================================================================================================
// StartupRecovery state machine -- pure, no sink
// ================================================================================================

TEST(StartupRecoveryStateMachine, DefaultObservationFailsClosedToDegraded) {
    StartupRecovery sm(10'000);
    EXPECT_EQ(sm.update(RecoveryObservation{}, 0), RunState::Degraded);
    EXPECT_EQ(sm.degraded_reason(), DegradedReason::SinkNotOpen);
}

TEST(StartupRecoveryStateMachine, BootstrapsUntilClockAndExchangeInfoAreReady) {
    StartupRecovery sm(10'000);
    auto o = healthy_env_obs();
    o.clock_synced = false;
    EXPECT_EQ(sm.update(o, 0), RunState::Bootstrapping);
    o.clock_synced = true;
    o.exchange_info_loaded = false;
    EXPECT_EQ(sm.update(o, 0), RunState::Bootstrapping);
    o.exchange_info_loaded = true;
    EXPECT_EQ(sm.update(o, 0), RunState::Recovering);  // waiting for apply_recovery()
}

TEST(StartupRecoveryStateMachine, EachUnhealthyDurableLogConditionDegradesWithItsOwnReason) {
    {
        StartupRecovery sm(10'000);
        auto o = healthy_env_obs();
        o.sink_fenced = true;
        EXPECT_EQ(sm.update(o, 0), RunState::Degraded);
        EXPECT_EQ(sm.degraded_reason(), DegradedReason::SinkFenced);
    }
    for (const auto status : {RecoveryScanStatus::Corrupt, RecoveryScanStatus::CapacityExceeded,
                              RecoveryScanStatus::IoError, RecoveryScanStatus::ExternalAnchorUnavailable}) {
        StartupRecovery sm(10'000);
        auto o = healthy_env_obs();
        o.scan_status = status;
        EXPECT_EQ(sm.update(o, 0), RunState::Degraded);
        EXPECT_EQ(sm.degraded_reason(), DegradedReason::RecoveryScanFailed);
    }
}

TEST(StartupRecoveryStateMachine, LogHealthIsCheckedInEveryStateNotJustAtStart) {
    StartupRecovery sm(10'000);
    auto o = healthy_env_obs();
    o.recovery_applied = true;
    ASSERT_EQ(sm.update(o, 0), RunState::Ready);
    o.sink_fenced = true;  // e.g. an append failed later and fenced the writer
    EXPECT_EQ(sm.update(o, 1), RunState::Degraded);
    EXPECT_EQ(sm.degraded_reason(), DegradedReason::SinkFenced);
}

TEST(StartupRecoveryStateMachine, IncompleteApplicationDegrades) {
    StartupRecovery sm(10'000);
    auto o = healthy_env_obs();
    o.recovery_applied = true;
    o.recovered_orders = 3;
    o.applied_orders = 2;
    EXPECT_EQ(sm.update(o, 0), RunState::Degraded);
    EXPECT_EQ(sm.degraded_reason(), DegradedReason::RepopulateIncomplete);
}

TEST(StartupRecoveryStateMachine, ReconcilingWaitsForEveryOrderToBeKnown) {
    StartupRecovery sm(10'000);
    auto o = healthy_env_obs();
    o.recovery_applied = true;
    o.recovered_orders = o.applied_orders = 1;
    o.unconfirmed_orders = 1;
    EXPECT_EQ(sm.update(o, 0), RunState::Reconciling);
    EXPECT_FALSE(sm.submit_enabled(o));
    o.unconfirmed_orders = 0;
    EXPECT_EQ(sm.update(o, 100), RunState::Ready);
    EXPECT_TRUE(sm.submit_enabled(o));
}

TEST(StartupRecoveryStateMachine, ReadyAlsoNeedsAFreshAccountAndAConnectedUserDataStream) {
    StartupRecovery sm(10'000);
    auto o = healthy_env_obs();
    o.recovery_applied = true;
    o.account_fresh = false;
    EXPECT_EQ(sm.update(o, 0), RunState::Reconciling);
    o.account_fresh = true;
    o.user_data_connected = false;
    EXPECT_EQ(sm.update(o, 1), RunState::Reconciling);
    o.user_data_connected = true;
    EXPECT_EQ(sm.update(o, 2), RunState::Ready);
}

// Ready is necessary, not sufficient: losing a live prerequisite switches submission off again
// without any state transition.
TEST(StartupRecoveryStateMachine, SubmitEnabledDropsWhenALivePrerequisiteIsLostAfterReady) {
    StartupRecovery sm(10'000);
    auto o = healthy_env_obs();
    o.recovery_applied = true;
    ASSERT_EQ(sm.update(o, 0), RunState::Ready);
    ASSERT_TRUE(sm.submit_enabled(o));

    auto lost_user_data = o;
    lost_user_data.user_data_connected = false;
    EXPECT_FALSE(sm.submit_enabled(lost_user_data));
    auto stale_account = o;
    stale_account.account_fresh = false;
    EXPECT_FALSE(sm.submit_enabled(stale_account));
    auto lost_clock = o;
    lost_clock.clock_synced = false;
    EXPECT_FALSE(sm.submit_enabled(lost_clock));
    EXPECT_EQ(sm.state(), RunState::Ready);  // state itself unchanged
}

TEST(StartupRecoveryStateMachine, ReconcileDeadlineIsStrictAndDegradesStickily) {
    StartupRecovery sm(1'000);
    auto o = healthy_env_obs();
    o.recovery_applied = true;
    o.recovered_orders = o.applied_orders = 1;
    o.unconfirmed_orders = 1;
    ASSERT_EQ(sm.update(o, 5'000), RunState::Reconciling);  // deadline counts from entering it
    EXPECT_EQ(sm.update(o, 6'000), RunState::Reconciling);  // exactly at the deadline: not yet
    EXPECT_EQ(sm.update(o, 6'001), RunState::Degraded);
    EXPECT_EQ(sm.degraded_reason(), DegradedReason::ReconcileTimeout);

    // Sticky: a perfect observation afterwards changes nothing, and submission stays off.
    auto perfect = healthy_env_obs();
    perfect.recovery_applied = true;
    EXPECT_EQ(sm.update(perfect, 7'000), RunState::Degraded);
    EXPECT_FALSE(sm.submit_enabled(perfect));
}

TEST(RunStateNames, AreDistinct) {
    const RunState all[] = {RunState::Bootstrapping, RunState::Recovering, RunState::Reconciling,
                            RunState::Ready, RunState::Degraded};
    for (std::size_t i = 0; i < std::size(all); ++i) {
        EXPECT_STRNE(run_state_name(all[i]), "?");
        for (std::size_t j = i + 1; j < std::size(all); ++j) {
            EXPECT_STRNE(run_state_name(all[i]), run_state_name(all[j]));
        }
    }
    EXPECT_STRNE(degraded_reason_name(DegradedReason::ReconcileTimeout), "?");
}

// ================================================================================================
// Recovery against a REAL durable log
// ================================================================================================

class StartupRecoveryLogTest : public ::testing::Test {
protected:
    std::string path_;
    std::unique_ptr<KeyRing> key_ring_;

    // Everything apply_recovery()/poll_once()/drain_reconcile_events() touch.
    InFlightRegistry in_flight_;
    OrderTracker tracker_;
    ToReconcileRing to_reconcile_;
    ReconcileEventRing reconcile_events_;
    PositionTruth truth_;
    OrderFillContext fill_context_;
    FakeExchange exchange_;
    ReconcilePollPolicy policy_{};

    void SetUp() override {
        static int counter = 0;
        ++counter;
#ifdef _WIN32
        char tmp[MAX_PATH];
        GetTempPathA(MAX_PATH, tmp);
        path_ = std::string(tmp) + "hy_startup_recovery_" + std::to_string(GetCurrentProcessId()) + "_" +
                std::to_string(counter) + ".log";
#else
        path_ = "/tmp/hy_startup_recovery_" + std::to_string(getpid()) + "_" + std::to_string(counter) + ".log";
#endif
        remove_all();
        std::array<std::byte, kKekSize> kek{};
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x30 + i);
        key_ring_ = std::make_unique<KeyRing>(kek);
        WrappedKeyRecord rec{};
        ASSERT_EQ(key_ring_->add_key(1, test_key(), rec), KeyRingAddStatus::Ok);
    }

    void TearDown() override { remove_all(); }

    void remove_all() {
        for (const char* suffix : {"", ".lock", ".tip", ".tip.tmp", ".keyrotations", ".keyrotations.lock",
                                   ".keyrotations.tip", ".keyrotations.tip.tmp", ".storeid",
                                   ".storeid.lock", ".storeid.tip", ".storeid.tip.tmp"}) {
            std::remove((path_ + suffix).c_str());
        }
    }

    void corrupt_log_byte(std::size_t offset) {
        std::fstream f(path_, std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(f.is_open());
        f.seekg(static_cast<std::streamoff>(offset));
        char b = 0;
        f.read(&b, 1);
        b = static_cast<char>(b ^ 0x01);
        f.seekp(static_cast<std::streamoff>(offset));
        f.write(&b, 1);
    }

    QueryPort port() { return QueryPort{&fake_query, &exchange_}; }

    // One reconcile-loop tick, exactly as a main loop runs it. `wall_ms` is the wall clock (R-10),
    // or OrderRecord::kClockUnset for a loop that has none.
    void tick(std::int64_t now_ms, std::int64_t wall_ms = OrderRecord::kClockUnset) {
        poll_once(tracker_, to_reconcile_, reconcile_events_, port(), policy_, hy::test::reconcile_at_ms(now_ms), wall_ms);
        drain_reconcile_events(in_flight_, nullptr, reconcile_events_, now_ms, &truth_, &fill_context_);
    }

    RecoveryApplyResult apply(const DurableAuditSink& sink, std::int64_t now_wall_ms = OrderRecord::kClockUnset) {
        return apply_recovery(sink.recovered_checkpoints(), in_flight_, to_reconcile_, truth_, fill_context_,
                              &rules_for_test, now_wall_ms);
    }

    RecoveryObservation observe(const DurableAuditSink& sink, const RecoveryApplyResult& applied) {
        auto o = healthy_env_obs();
        o.sink_open = sink.is_open();
        o.sink_fenced = sink.fenced();
        o.scan_status = sink.recovery_status();
        o.recovery_applied = true;
        o.recovered_orders = applied.recovered;
        o.applied_orders = applied.applied;
        o.unconfirmed_orders = tally_recovered_orders(in_flight_, tracker_, sink.recovered_checkpoints()).unconfirmed;
        return o;
    }
};

// A crash while Submitting recovers as Ambiguous -- the case where this process genuinely does
// not know whether the order exists. Nothing may be submitted until the exchange has answered.
TEST_F(StartupRecoveryLogTest, AmbiguousRecoveredOrderBlocksReadyUntilTheExchangeAnswers) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1001).acked());
    }  // "crash"

    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    ASSERT_EQ(restarted.recovered_checkpoints()[0].resulting_state, OrderState::Ambiguous);

    const RecoveryApplyResult applied = apply(restarted);
    ASSERT_TRUE(applied.ok());
    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"));

    StartupRecovery sm(60'000);
    exchange_.outcome = QueryOutcome::Inconclusive;  // exchange unreachable / no answer yet
    tick(0);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Reconciling);
    EXPECT_FALSE(sm.submit_enabled(observe(restarted, applied)));
    EXPECT_GE(exchange_.calls, 1);  // it really did go and ask, by clientOrderId

    // The exchange finally answers: the order was filled while we were down.
    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Filled;
    exchange_.filled_qty = 10;
    tick(1'000);
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));  // released once final
    EXPECT_EQ(truth_.net_qty_ticks(1), 10);          // and the fill is now in PositionTruth
    EXPECT_EQ(sm.update(observe(restarted, applied), 1'000), RunState::Ready);
    EXPECT_TRUE(sm.submit_enabled(observe(restarted, applied)));
}

// --- R-10 / L-30: the unresolved time survives a restart ---
//
// With frames stamped by a real wall time, the durable "first became uncertain" time seeds the order's
// wall anchor: the unresolved time is measured from the log, not from this process's own first sight
// of the order. Lenient rule (Owner's default): the time the process was DOWN does not count until the
// order has been sent one query in this life -- every recovered order gets one authoritative look.

namespace {
constexpr std::int64_t kT0 = 1'790'000'000'000;  // a plausible wall time (2026-09)
}

// A planned restart, an hour of downtime, an exchange that answers: the order must get its first
// query BEFORE any quarantine. Held against it unseen, that hour would put every restart that leaves
// an order unresolved into Degraded for want of a single GET.
TEST_F(StartupRecoveryLogTest, AnOrderLeftUnresolvedByAPlannedRestartGetsItsFirstQueryBeforeAnyQuarantine) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), kT0).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), kT0 + 100).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    constexpr std::int64_t kRestartWall = kT0 + 3'600'000;  // an hour of downtime
    ASSERT_TRUE(apply(restarted, kRestartWall).ok());

    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Filled;
    exchange_.filled_qty = 10;
    tick(0, kRestartWall);

    EXPECT_EQ(exchange_.calls, 1) << "the order was asked about first";
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A")) << "and it resolved: it was not quarantined unseen";
    EXPECT_EQ(truth_.net_qty_ticks(1), 10) << "the fill reached PositionTruth, which an escalation would not do";
}

TEST_F(StartupRecoveryLogTest, AnOrderStillUnansweredAfterItsFirstQueryIsQuarantinedAtOnce) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), kT0).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), kT0 + 100).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    constexpr std::int64_t kRestartWall = kT0 + 3'600'000;
    ASSERT_TRUE(apply(restarted, kRestartWall).ok());
    exchange_.outcome = QueryOutcome::Inconclusive;  // the exchange is not answering

    tick(0, kRestartWall);
    EXPECT_EQ(exchange_.calls, 1);
    EXPECT_EQ(tracker_.count(), 1u) << "the first look comes before the quarantine";

    tick(100, kRestartWall + 100);
    EXPECT_EQ(tracker_.count(), 0u) << "the hour of unresolved time now counts: quarantined";
    EXPECT_EQ(exchange_.calls, 1) << "escalation fires no further query";
    EXPECT_TRUE(in_flight_.is_in_flight("HY-A")) << "a quarantined order keeps its slot";
}

// L-30's point: a process that keeps crashing and restarting does not keep starting the clock over.
TEST_F(StartupRecoveryLogTest, ACrashLoopDoesNotResetTheUnresolvedTime) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), kT0).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), kT0 + 100).acked());
    }  // the first process dies with the order Submitting
    exchange_.outcome = QueryOutcome::Inconclusive;  // the exchange never answers

    // One "life" of the process: a fresh registry, tracker and rings (a restart forgets all of memory),
    // recovery from the SAME durable log, and a reconcile loop ticking every 100 ms of its own monotonic
    // clock (which starts at 0) against a wall clock that read `wall_start` at that moment. Returns the
    // wall time of the tick at which the order was quarantined, or -1.
    auto live = [&](std::int64_t wall_start, std::int64_t lifetime_ms) -> std::int64_t {
        DurableAuditSink sink(path_, *key_ring_, 1);
        InFlightRegistry in_flight;
        OrderTracker tracker;
        ToReconcileRing to_reconcile;
        ReconcileEventRing events;
        PositionTruth truth;
        OrderFillContext fill_context;
        const RecoveryApplyResult applied = apply_recovery(sink.recovered_checkpoints(), in_flight, to_reconcile,
                                                            truth, fill_context, &rules_for_test, wall_start);
        EXPECT_TRUE(applied.ok());
        for (std::int64_t mono = 0; mono <= lifetime_ms; mono += 100) {
            poll_once(tracker, to_reconcile, events, port(), policy_, hy::test::reconcile_at_ms(mono), wall_start + mono);
            drain_reconcile_events(in_flight, nullptr, events, mono, &truth, &fill_context);
            if (tracker.count() == 0) return wall_start + mono;  // only an escalation empties it here
        }
        return -1;
    };

    EXPECT_EQ(live(kT0 + 3'000, 4'000), -1) << "life 1 ends 7 s after the order became uncertain";
    EXPECT_EQ(live(kT0 + 9'000, 3'000), -1) << "life 2 ends 12 s after it";
    // Life 3 lives 2 s. Counted from its own start it could never reach 15 s; counted from the durable
    // log it is quarantined the moment 15 s have passed since the order became uncertain (the
    // Submitting frame, kT0 + 100), one query into its life.
    EXPECT_EQ(live(kT0 + 14'500, 2'000), kT0 + 15'100);
}

// A frame time ahead of the wall clock this process reads is not trusted: it would sit in the anchor
// (nothing moves a set anchor) and silence the wall clock for that order. apply_recovery() must hand
// the wall clock down so the check can see it.
TEST_F(StartupRecoveryLogTest, AFrameTimeAheadOfTheWallClockIsNotTrustedAndSeedsNoAnchor) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), kT0 + 3'600'000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), kT0 + 3'600'100).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_TRUE(apply(restarted, /*now_wall_ms=*/kT0).ok());
    exchange_.outcome = QueryOutcome::Inconclusive;
    tick(0, kT0);

    bool found = false;
    tracker_.for_each_active([&](InFlightHandle, OrderRecord& record, std::int64_t) {
        found = true;
        EXPECT_FALSE(record.wall_anchor_recovered);
        EXPECT_EQ(record.unknown_since_wall_ms, kT0) << "stamped by this process at first sight instead";
    });
    EXPECT_TRUE(found);
}

// THE double-count regression. The order was already 4/10 filled when we crashed, so seeding puts
// +4 in PositionTruth. When reconcile then reports the final cumulative 10, only the +6 that
// happened AFTER the crash may be added -- not +10.
TEST_F(StartupRecoveryLogTest, RecoveredPartialFillIsNotCountedTwiceWhenReconcileReportsTheFinalFill) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_partial_fill("HY-A", 1, 555, 4, 100), 1002).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    ASSERT_EQ(restarted.recovered_checkpoints()[0].resulting_state, OrderState::PartialFill);

    const RecoveryApplyResult applied = apply(restarted);
    ASSERT_TRUE(applied.ok());
    EXPECT_EQ(truth_.net_qty_ticks(1), 4);  // seeded from the log

    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Filled;
    exchange_.filled_qty = 10;  // cumulative
    tick(0);

    EXPECT_EQ(truth_.net_qty_ticks(1), 10);  // 4 seeded + 6 new. NOT 14.
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
}

TEST_F(StartupRecoveryLogTest, RecoveredSellOrderFoldsWithTheRightSign) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-S", 100, 10, 1, OrderSide::Sell), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-S", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_partial_fill("HY-S", 1, 556, 3, 100), 1002).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    const RecoveryApplyResult applied = apply(restarted);
    ASSERT_TRUE(applied.ok());
    EXPECT_EQ(truth_.net_qty_ticks(1), -3);

    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Filled;
    exchange_.filled_qty = 10;
    tick(0);
    EXPECT_EQ(truth_.net_qty_ticks(1), -10);  // -3 seeded, -7 more; never -13
}

// A resting order we knew about at the crash is a KNOWN state, so it does not block Ready -- but it
// stays in flight, which is what keeps the planner from stacking a second order on top of it.
// Private-stream migration M4 (order_durable_path.hpp): what the durable log holds for each recovered order is what the scan just reported, with ONE doubt
// the ABI-pinned checkpoint cannot express -- an Ambiguous checkpoint may be a last frame of Submitting (the scan remaps it). apply_recovery() seeds the
// shadow so that the doubt survives until the first frame any writer makes durable, and carries the quantity each order was sent with.
TEST_F(StartupRecoveryLogTest, RecoveredOrdersSeedTheirDurableShadowFromTheirCheckpoints) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-SUB", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-SUB", 100, 10, 1), 1001).acked());  // last frame Submitting
        ASSERT_TRUE(sink.append_durable(make_intent("HY-ACC", 100, 20, 1), 1002).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-ACC", 100, 20, 1), 1003).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-ACC", 1, 555), 1004).acked());
        ASSERT_TRUE(sink.append_durable(make_intent("HY-PART", 100, 10, 1), 1005).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-PART", 100, 10, 1), 1006).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-PART", 1, 556), 1007).acked());
        ASSERT_TRUE(sink.append_durable(make_partial_fill("HY-PART", 1, 556, 4, 100), 1008).acked());
    }  // "crash"

    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 3u);
    const RecoveryApplyResult applied = apply(restarted);
    ASSERT_TRUE(applied.ok());

    const OrderFillContextEntry* sub = fill_context_.find("HY-SUB");
    ASSERT_NE(sub, nullptr);
    EXPECT_EQ(sub->shadow.state, OrderState::Ambiguous);
    EXPECT_TRUE(sub->shadow.maybe_submitting) << "the log holds Submitting; the checkpoint only says Ambiguous";
    EXPECT_EQ(sub->shadow.filled_qty_ticks, 0);
    EXPECT_EQ(sub->intended_qty_ticks, 10);

    const OrderFillContextEntry* acc = fill_context_.find("HY-ACC");
    ASSERT_NE(acc, nullptr);
    EXPECT_EQ(acc->shadow.state, OrderState::Accepted);
    EXPECT_FALSE(acc->shadow.maybe_submitting) << "a live order's last frame is known exactly";
    EXPECT_EQ(acc->intended_qty_ticks, 20);

    const OrderFillContextEntry* part = fill_context_.find("HY-PART");
    ASSERT_NE(part, nullptr);
    EXPECT_EQ(part->shadow.state, OrderState::PartialFill);
    EXPECT_FALSE(part->shadow.maybe_submitting);
    EXPECT_EQ(part->shadow.filled_qty_ticks, 4);
    EXPECT_EQ(part->intended_qty_ticks, 10);
}

TEST_F(StartupRecoveryLogTest, KnownLiveRecoveredOrderReachesReadyButStaysInFlight) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-A", 1, 555), 1002).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovered_checkpoints()[0].resulting_state, OrderState::Accepted);
    const RecoveryApplyResult applied = apply(restarted);
    ASSERT_TRUE(applied.ok());

    StartupRecovery sm(60'000);
    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Accepted;  // still resting, unchanged
    exchange_.filled_qty = 0;
    tick(0);

    const auto tally = tally_recovered_orders(in_flight_, tracker_, restarted.recovered_checkpoints());
    EXPECT_EQ(tally.known_live, 1u);
    EXPECT_EQ(tally.unconfirmed, 0u);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Ready);
    EXPECT_EQ(in_flight_.count(), 1u);  // still in flight -> the planner's one-order rule holds
}

// A recovered Live order must carry the exchange symbol and the parse scales into its reconcile request:
// the audit log records only symbol_id, and a request without a symbol is never sent (query_order_impl()
// answers NotSent), so the order would stay unanswered forever and Ready would never be reached.
TEST_F(StartupRecoveryLogTest, RecoveredLiveOrdersAreQueriedWithTheirSymbolAndScalesAndResolve) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-ACC", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-ACC", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-ACC", 1, 555), 1002).acked());
        ASSERT_TRUE(sink.append_durable(make_intent("HY-PART", 100, 10, 1), 1003).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-PART", 100, 10, 1), 1004).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-PART", 1, 556), 1005).acked());
        ASSERT_TRUE(sink.append_durable(make_partial_fill("HY-PART", 1, 556, 4, 100), 1006).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 2u);

    // The registry's current rules: symbol known, scales 2/6/8 (the lookup returns a copy each time).
    const auto live_rules = [](std::uint32_t symbol_id) { return cancel_rules_for_test(symbol_id, 7, 2, 6, 8); };
    const RecoveryApplyResult applied = apply_recovery(restarted.recovered_checkpoints(), in_flight_, to_reconcile_,
                                                       truth_, fill_context_, live_rules);
    ASSERT_TRUE(applied.ok());

    StartupRecovery sm(60'000);
    exchange_.not_sent_without_symbol = true;
    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Filled;
    exchange_.filled_qty = 10;
    tick(0);

    // Both orders were really asked about, each with the symbol and the scales the answer is parsed with.
    ASSERT_EQ(exchange_.expectations.size(), 2u);
    for (const OrderExpectation& asked : exchange_.expectations) {
        EXPECT_EQ(asked.rules_snapshot_at_submit.symbol_name(), "BTCUSDT");
        EXPECT_EQ(asked.rules_snapshot_at_submit.price_scale, 2);
        EXPECT_EQ(asked.rules_snapshot_at_submit.qty_scale, 6);
        EXPECT_EQ(asked.rules_snapshot_at_submit.quote_scale, 8);
        EXPECT_EQ(asked.rules_snapshot_at_submit.rules_version, 7u);
        EXPECT_FALSE(asked.pending_cancel.present());
    }
    // ... so the answer resolved them: slots released, nothing left unconfirmed, startup can finish.
    EXPECT_FALSE(in_flight_.is_in_flight("HY-ACC"));
    EXPECT_FALSE(in_flight_.is_in_flight("HY-PART"));
    EXPECT_EQ(tally_recovered_orders(in_flight_, tracker_, restarted.recovered_checkpoints()).unconfirmed, 0u);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Ready);
}

// Only a Live order whose exchange id is trustworthy may be asked about by symbol. A DryRun order never
// reached an exchange, a conflicting exchange id cannot be trusted, and rules whose symbol is not a
// terminated name cannot be put into a request: each keeps the empty symbol, so none is ever queried.
TEST_F(StartupRecoveryLogTest, RecoveredOrdersThatMustNotBeQueriedKeepNoSymbol) {
    const auto checkpoint = [](const char* coid, std::uint32_t symbol_id) {
        OrderRecoveryCheckpoint cp{};
        std::memcpy(cp.client_order_id.id, coid, std::strlen(coid));
        cp.resulting_state = OrderState::Accepted;
        cp.intended_price_ticks = 100;
        cp.intended_qty_ticks = 10;
        cp.symbol_id = symbol_id;
        cp.exchange_order_id = 555;
        cp.mode = ExecutionMode::Live;
        return cp;
    };
    OrderRecoveryCheckpoint dry_run = checkpoint("HY-DRY", 1);
    dry_run.mode = ExecutionMode::DryRun;
    OrderRecoveryCheckpoint conflict = checkpoint("HY-CONFLICT", 1);
    conflict.exchange_order_id_conflict = true;
    OrderRecoveryCheckpoint unterminated = checkpoint("HY-UNTERM", 2);
    const OrderRecoveryCheckpoint live = checkpoint("HY-LIVE", 1);
    const std::array<OrderRecoveryCheckpoint, 4> all{dry_run, conflict, unterminated, live};

    const auto rules = [](std::uint32_t symbol_id) {
        SymbolRules r = cancel_rules_for_test(1, 7, 2, 6, 8);
        if (symbol_id == 2) std::memset(r.symbol, 'X', sizeof(r.symbol));  // no terminator
        return r;
    };
    const RecoveryApplyResult applied = apply_recovery(std::span<const OrderRecoveryCheckpoint>(all), in_flight_,
                                                       to_reconcile_, truth_, fill_context_, rules);
    ASSERT_TRUE(applied.ok());

    exchange_.outcome = QueryOutcome::Inconclusive;
    tick(0);
    ASSERT_EQ(exchange_.expectations.size(), 4u);
    for (const OrderExpectation& asked : exchange_.expectations) {
        const std::string_view expected_symbol = asked.client_order_id.view() == "HY-LIVE" ? "BTCUSDT" : "";
        EXPECT_EQ(asked.rules_snapshot_at_submit.symbol_name(), expected_symbol)
            << asked.client_order_id.view();
    }
}

// B7 durable-cancel recovery: the cancel intent is written before the request leaves the process,
// then a restart must query through the recorded cancel identity and the submit-time precision.
// A working answer remains CancelRequested until the exchange gives an authoritative terminal
// answer, so neither startup Ready nor the in-flight release can occur on a nonterminal snapshot.
namespace {
DurableOrderAuditPort port_of(DurableAuditSink& sink);
}

TEST_F(StartupRecoveryLogTest, DurableCancelRecoveryKeepsCancelIdentityPrecisionAndSlotUntilTerminal) {
    const auto submit_rules = cancel_rules_for_test(1, 41, 2, 6, 8);
    ClientOrderId cancel_alias{};
    std::snprintf(cancel_alias.id, sizeof(cancel_alias.id), "%s", "HY-CANCEL-ALIAS");

    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-CANCEL", 5000, 100, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-CANCEL", 5000, 100, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-CANCEL", 1, 555), 1002).acked());
    }
    {
        // A cancel preparation is deliberately the first append of a fresh exclusive
        // session, so it is anchored to the checkpoint reconstructed by recovery.
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        ASSERT_TRUE(sink.append_cancel_prepared("HY-CANCEL", cancel_alias, submit_rules, 1003).acked());
    }

    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    const OrderRecoveryCheckpoint& cp = restarted.recovered_checkpoints()[0];
    ASSERT_EQ(cp.resulting_state, OrderState::CancelRequested);
    ASSERT_EQ(cp.exchange_order_id, 555);
    ASSERT_EQ(cp.filled_qty_ticks, 0);
    ASSERT_TRUE(cp.pending_cancel.present());
    EXPECT_EQ(cp.pending_cancel.alias.view(), "HY-CANCEL-ALIAS");
    EXPECT_EQ(std::string_view(cp.pending_cancel.symbol), "BTCUSDT");
    EXPECT_EQ(cp.pending_cancel.price_scale, 2);
    EXPECT_EQ(cp.pending_cancel.qty_scale, 6);
    EXPECT_EQ(cp.pending_cancel.quote_scale, 8);

    // The live registry now reports a changed scale triple. Recovery must validate the symbol,
    // but keep the scale snapshot that was captured with the durable cancel intent.
    const auto changed_rules = [](std::uint32_t symbol_id) {
        return cancel_rules_for_test(symbol_id, 42, 4, 3, 7);
    };
    const RecoveryApplyResult applied = apply_recovery(
        restarted.recovered_checkpoints(), in_flight_, to_reconcile_, truth_, fill_context_, changed_rules);
    ASSERT_TRUE(applied.ok());
    ASSERT_EQ(applied.applied, 1u);

    ReconcileDurablePublisher publisher(port_of(restarted));
    const auto durable_tick = [&](std::int64_t now_ms) {
        poll_once(tracker_, to_reconcile_, reconcile_events_, port(), policy_, hy::test::reconcile_at_ms(now_ms));
        drain_reconcile_events(in_flight_, nullptr, reconcile_events_, now_ms, &truth_, &fill_context_, &publisher);
    };
    StartupRecovery sm(60'000);
    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Accepted;
    exchange_.exchange_order_id = 555;
    exchange_.filled_qty = 0;

    // The exchange still reports a working order. The request carries the cancel alias and the
    // captured precision, while the tracker retains CancelRequested and the slot.
    durable_tick(0);
    ASSERT_EQ(exchange_.expectations.size(), 1u);
    const OrderExpectation& first = exchange_.expectations.back();
    EXPECT_EQ(first.pending_cancel.alias.view(), "HY-CANCEL-ALIAS");
    EXPECT_EQ(first.cancel_exchange_order_id, 555);
    EXPECT_EQ(first.rules_snapshot_at_submit.symbol_name(), "BTCUSDT");
    EXPECT_EQ(first.rules_snapshot_at_submit.price_scale, 2);
    EXPECT_EQ(first.rules_snapshot_at_submit.qty_scale, 6);
    EXPECT_EQ(first.rules_snapshot_at_submit.quote_scale, 8);
    EXPECT_TRUE(in_flight_.is_in_flight("HY-CANCEL"));
    EXPECT_EQ(tracker_.count(), 1u);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Reconciling);
    EXPECT_EQ(tally_recovered_orders(in_flight_, tracker_, restarted.recovered_checkpoints()).unconfirmed, 1u);

    // A partial fill during the cancel race is durable progress, but it still cannot release the
    // order. The recorded cumulative fill is preserved and only the newly observed quantity folds.
    exchange_.state = OrderState::PartialFill;
    exchange_.filled_qty = 40;
    durable_tick(policy_.live_poll_interval_ms);
    ASSERT_EQ(exchange_.expectations.size(), 2u);
    EXPECT_EQ(exchange_.expectations.back().pending_cancel.alias.view(), "HY-CANCEL-ALIAS");
    ASSERT_TRUE(in_flight_.is_in_flight("HY-CANCEL"));
    EXPECT_EQ(tracker_.count(), 1u);
    EXPECT_EQ(truth_.net_qty_ticks(1), 40);
    EXPECT_EQ(sm.update(observe(restarted, applied), policy_.live_poll_interval_ms), RunState::Reconciling);

    // A response for a different exchange order is inconclusive and must not change the durable
    // cancel state or release its resources.
    exchange_.exchange_order_id = 556;
    durable_tick(2 * policy_.live_poll_interval_ms);
    EXPECT_EQ(exchange_.calls, 3);
    EXPECT_TRUE(in_flight_.is_in_flight("HY-CANCEL"));
    EXPECT_EQ(tracker_.count(), 1u);
    EXPECT_EQ(truth_.net_qty_ticks(1), 40);

    // The original exchange order finally reports CANCELED. This is the first authoritative
    // terminal answer, so the reconcile path may release the slot and finish startup recovery.
    exchange_.exchange_order_id = 555;
    exchange_.state = OrderState::Cancelled;
    durable_tick(3 * policy_.live_poll_interval_ms);
    EXPECT_FALSE(in_flight_.is_in_flight("HY-CANCEL"));
    EXPECT_EQ(tracker_.count(), 0u);
    EXPECT_EQ(truth_.net_qty_ticks(1), 40);
    const auto final_tally = tally_recovered_orders(in_flight_, tracker_, restarted.recovered_checkpoints());
    EXPECT_EQ(publisher.acked_frames(), 2u);
    EXPECT_EQ(publisher.failed_appends(), 0u);
    EXPECT_EQ(final_tally.resolved, 1u);
    EXPECT_EQ(final_tally.unconfirmed, 0u);
    EXPECT_EQ(sm.update(observe(restarted, applied), 3 * policy_.live_poll_interval_ms), RunState::Ready);
}

TEST_F(StartupRecoveryLogTest, DurableCancelRecoveryRejectsCurrentSymbolMismatch) {
    const auto submit_rules = cancel_rules_for_test(1, 41, 2, 6, 8);
    ClientOrderId cancel_alias{};
    std::snprintf(cancel_alias.id, sizeof(cancel_alias.id), "%s", "HY-CANCEL-ALIAS");
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-CANCEL", 5000, 100, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-CANCEL", 5000, 100, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-CANCEL", 1, 555), 1002).acked());
    }
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        ASSERT_TRUE(sink.append_cancel_prepared("HY-CANCEL", cancel_alias, submit_rules, 1003).acked());
    }

    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
    const auto wrong_symbol_rules = [](std::uint32_t symbol_id) {
        auto rules = cancel_rules_for_test(symbol_id, 42, 4, 3, 7);
        std::memset(rules.symbol, 0, sizeof(rules.symbol));
        std::memcpy(rules.symbol, "ETHUSDT", sizeof("ETHUSDT") - 1);
        return rules;
    };
    const RecoveryApplyResult applied = apply_recovery(
        restarted.recovered_checkpoints(), in_flight_, to_reconcile_, truth_, fill_context_, wrong_symbol_rules);
    EXPECT_EQ(applied.recovered, 1u);
    EXPECT_EQ(applied.applied, 0u);
    EXPECT_FALSE(applied.ok());
    EXPECT_EQ(in_flight_.count(), 0u);
    ReconcileIngress ingress{};
    EXPECT_FALSE(to_reconcile_.try_pop(ingress));
}

// An order the exchange never answers about escalates to the operator after a few attempts. That
// is exactly the case that must NOT become Ready, and the failure must be permanent.
TEST_F(StartupRecoveryLogTest, AnOrderThatStaysUnknownTimesOutIntoStickyDegraded) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1001).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    const RecoveryApplyResult applied = apply(restarted);
    ASSERT_TRUE(applied.ok());

    StartupRecovery sm(10'000);
    exchange_.outcome = QueryOutcome::Inconclusive;  // never answers
    RunState state = RunState::Bootstrapping;
    for (std::int64_t t = 0; t <= 12'000; t += 250) {
        tick(t);
        state = sm.update(observe(restarted, applied), t);
    }
    EXPECT_EQ(state, RunState::Degraded);
    EXPECT_EQ(sm.degraded_reason(), DegradedReason::ReconcileTimeout);

    // The exchange finally starts answering -- too late: Degraded has no way out but a restart.
    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Filled;
    exchange_.filled_qty = 10;
    for (std::int64_t t = 13'000; t <= 16'000; t += 250) {
        tick(t);
        EXPECT_EQ(sm.update(observe(restarted, applied), t), RunState::Degraded);
    }
    EXPECT_FALSE(sm.submit_enabled(observe(restarted, applied)));
}

TEST_F(StartupRecoveryLogTest, FreshLogWithNothingToRecoverReachesReadyImmediately) {
    DurableAuditSink sink(path_, *key_ring_, 1);
    ASSERT_TRUE(sink.is_open());
    ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Clean);
    const RecoveryApplyResult applied = apply(sink);
    EXPECT_EQ(applied.recovered, 0u);
    EXPECT_TRUE(applied.ok());

    StartupRecovery sm(10'000);
    EXPECT_EQ(sm.update(observe(sink, applied), 0), RunState::Ready);
    EXPECT_TRUE(sm.submit_enabled(observe(sink, applied)));
}

TEST_F(StartupRecoveryLogTest, ACorruptedLogFencesTheSinkAndDegradesImmediately) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1001).acked());
    }
    corrupt_log_byte(20);  // inside the first frame

    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_TRUE(restarted.fenced());  // recovery could not account for the log

    const RecoveryApplyResult applied = apply(restarted);
    StartupRecovery sm(10'000);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Degraded);
    EXPECT_FALSE(sm.submit_enabled(observe(restarted, applied)));
}

TEST_F(StartupRecoveryLogTest, ApplyingRecoveryFailsClosedOnAnUnknownSymbol) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        // symbol 99 is not in rules_for_test(): it cannot be scaled, so it cannot be reconciled.
        ASSERT_TRUE(sink.append_durable(make_intent("HY-X", 100, 10, 99), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-X", 100, 10, 99), 1001).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);

    const RecoveryApplyResult applied = apply(restarted);
    EXPECT_FALSE(applied.ok());
    EXPECT_EQ(applied.applied, 0u);
    EXPECT_EQ(in_flight_.count(), 0u);  // nothing half-registered

    StartupRecovery sm(10'000);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Degraded);
    EXPECT_EQ(sm.degraded_reason(), DegradedReason::RepopulateIncomplete);
}

TEST_F(StartupRecoveryLogTest, TallyClassifiesResolvedKnownLiveAndUnconfirmed) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        // A: crashed Submitting -> Ambiguous.  B: known Accepted.  Both symbol 1.
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_intent("HY-B", 100, 10, 1), 1002).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-B", 100, 10, 1), 1003).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-B", 1, 556), 1004).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 2u);
    ASSERT_TRUE(apply(restarted).ok());

    // Before any tick nothing is tracked yet: both are unconfirmed.
    auto before = tally_recovered_orders(in_flight_, tracker_, restarted.recovered_checkpoints());
    EXPECT_EQ(before.total, 2u);
    EXPECT_EQ(before.unconfirmed, 2u);

    // The exchange says: everything is Accepted (A becomes known-live too).
    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Accepted;
    exchange_.filled_qty = 0;
    tick(0);
    auto after = tally_recovered_orders(in_flight_, tracker_, restarted.recovered_checkpoints());
    EXPECT_EQ(after.known_live, 2u);
    EXPECT_EQ(after.unconfirmed, 0u);
    EXPECT_EQ(after.resolved, 0u);
}

// ================================================================================================
// SAFE-03 slice 2 (SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md round 9): an Intent-only order was never sent
//
// A local refusal after the Intent frame (no operator confirmation, ...) leaves a client order id whose last
// durable frame is Intent. The recovery scan COUNTS it (DurableAuditSink::recovered_intent_orphans()) and makes
// no checkpoint for it, so apply_recovery() never registers it in flight and nothing reconciles it. Before slice
// 2 it was an open-order checkpoint -- registered, queried, never confirmed -- and a single one held
// StartupRecovery in Reconciling until the deadline made it Degraded.
// ================================================================================================

TEST_F(StartupRecoveryLogTest, AnIntentOnlyOrderIsNeitherRegisteredNorReconciledAndStartupReachesReady) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
    }  // refused before the send, then "crash"

    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Clean);
    ASSERT_TRUE(restarted.recovered_checkpoints().empty());
    ASSERT_EQ(restarted.recovered_intent_orphans(), 1u);

    const RecoveryApplyResult applied = apply(restarted);
    EXPECT_EQ(applied.recovered, 0u);
    EXPECT_TRUE(applied.ok());
    EXPECT_EQ(in_flight_.count(), 0u);
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A")) << "it was never sent: it holds no in-flight slot";

    exchange_.outcome = QueryOutcome::Inconclusive;
    tick(0);
    EXPECT_TRUE(exchange_.asked.empty()) << "nothing is asked of the exchange about an order that was never sent";
    EXPECT_EQ(truth_.tracked_symbol_count(), 0u);

    StartupRecovery sm(10'000);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Ready);
    EXPECT_TRUE(sm.submit_enabled(observe(restarted, applied)));
}

TEST_F(StartupRecoveryLogTest, IntentOnlyOrdersBesideARealOpenOrderDoNotHoldBackItsResolution) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-O1", 100, 10, 1), 1000).acked());  // refused
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1002).acked());  // sent, then "crash"
        ASSERT_TRUE(sink.append_durable(make_intent("HY-O2", 100, 10, 1), 1003).acked());  // refused
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    ASSERT_EQ(restarted.recovered_intent_orphans(), 2u);

    const RecoveryApplyResult applied = apply(restarted);
    ASSERT_TRUE(applied.ok());
    EXPECT_EQ(applied.recovered, 1u);
    EXPECT_EQ(in_flight_.count(), 1u);
    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"));
    EXPECT_FALSE(in_flight_.is_in_flight("HY-O1"));
    EXPECT_FALSE(in_flight_.is_in_flight("HY-O2"));

    StartupRecovery sm(60'000);
    exchange_.outcome = QueryOutcome::Inconclusive;
    tick(0);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Reconciling) << "it waits for HY-A, and for HY-A only";

    exchange_.outcome = QueryOutcome::Found;
    exchange_.state = OrderState::Filled;
    exchange_.filled_qty = 10;
    tick(1'000);
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
    EXPECT_EQ(sm.update(observe(restarted, applied), 1'000), RunState::Ready);

    ASSERT_FALSE(exchange_.asked.empty());
    for (const std::string& coid : exchange_.asked) {
        EXPECT_EQ(coid, "HY-A") << "only the order that was sent is ever asked about";
    }
}

TEST_F(StartupRecoveryLogTest, MoreIntentOnlyOrdersThanTheInFlightRegistryHoldsStillStartUp) {
    // Seventy refusals in one life: past kMaxInFlight, which made the log CapacityExceeded and the start Degraded.
    constexpr std::size_t kRefused = kMaxInFlight + 6;
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        for (std::size_t i = 0; i < kRefused; ++i) {
            char coid[16];
            std::snprintf(coid, sizeof(coid), "HY-R%04u", static_cast<unsigned>(i));
            ASSERT_TRUE(sink.append_durable(make_intent(coid, 100, 10, 1), 1000 + static_cast<std::int64_t>(i)).acked());
        }
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Clean);
    ASSERT_EQ(restarted.recovered_intent_orphans(), kRefused);

    const RecoveryApplyResult applied = apply(restarted);
    EXPECT_EQ(applied.recovered, 0u);
    EXPECT_TRUE(applied.ok());
    EXPECT_EQ(in_flight_.count(), 0u);

    StartupRecovery sm(10'000);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Ready);
    EXPECT_TRUE(sm.submit_enabled(observe(restarted, applied)));
}

TEST_F(StartupRecoveryLogTest, AnIntentOrphanBudgetOverrunDegradesStartupAsAFailedRecoveryScan) {
    // The budget is a real bound: past it the log is CapacityExceeded, the sink is fenced, and startup is Degraded --
    // the operator cleans up or compacts, exactly as for every other RecoveryScanStatus failure.
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        for (const char* coid : {"HY-O1", "HY-O2", "HY-O3"}) {
            ASSERT_TRUE(sink.append_durable(make_intent(coid, 100, 10, 1), 1000).acked());
        }
    }
    DurableAuditSink restarted(path_, *key_ring_, 1, /*max_intent_orphans=*/2);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::CapacityExceeded);
    ASSERT_TRUE(restarted.fenced());

    const RecoveryApplyResult applied = apply(restarted);
    StartupRecovery sm(10'000);
    EXPECT_EQ(sm.update(observe(restarted, applied), 0), RunState::Degraded);
    EXPECT_FALSE(sm.submit_enabled(observe(restarted, applied)));
}

// ================================================================================================
// SAFE-03 slice 1 (audit P1-002): a reconcile resolution is made durable BEFORE it reaches memory, and what
// the drain writes must replay -- on a REAL durable log, across real restarts
//
// The fake-sink tests (test_order_tracker.cpp's DrainDurableTest) pin the ordering; these pin the other half:
// DurableAuditSink::run_recovery_scan() accepts a frame only if it repeats the order's state or is a legal
// transition from it, and calls the WHOLE log Corrupt otherwise. A recovered order whose last frame is
// Submitting is Ambiguous only in memory, so a bare Cancelled / Expired / Escalated frame after it would be
// exactly such a log.
// ================================================================================================

namespace {

AuditAppendResult sink_append(void* user_data, const AuditRecord& rec, std::int64_t now_ms) noexcept {
    return static_cast<DurableAuditSink*>(user_data)->append_durable(rec, now_ms);
}
bool sink_fenced(void* user_data) noexcept { return static_cast<DurableAuditSink*>(user_data)->fenced(); }
DurableOrderAuditPort port_of(DurableAuditSink& sink) {
    return DurableOrderAuditPort{&sink_append, &sink_fenced, &sink};
}
// A sink that never acknowledges: the durable medium is gone.
AuditAppendResult refusing_append(void*, const AuditRecord&, std::int64_t) noexcept { return AuditAppendResult{}; }

// Everything one life of the process remembers (a restart forgets all of it).
struct Life {
    InFlightRegistry in_flight;
    OrderTracker tracker;
    ToReconcileRing to_reconcile;
    ReconcileEventRing events;
    PositionTruth truth;
    OrderFillContext fill_context;
};

}  // namespace

class DurableReconcileLogTest : public StartupRecoveryLogTest {
protected:
    // Recovery of `sink`'s log into a fresh life.
    void recover(Life& life, const DurableAuditSink& sink, std::int64_t wall_ms = OrderRecord::kClockUnset) {
        const RecoveryApplyResult applied =
            apply_recovery(sink.recovered_checkpoints(), life.in_flight, life.to_reconcile, life.truth,
                           life.fill_context, &rules_for_test, wall_ms);
        EXPECT_TRUE(applied.ok());
    }

    // One reconcile-loop tick of that life, its drain publishing durable-first through `publisher`.
    void tick_life(Life& life, ReconcileDurablePublisher& publisher, std::int64_t mono_ms,
                   std::int64_t wall_ms = OrderRecord::kClockUnset) {
        poll_once(life.tracker, life.to_reconcile, life.events, port(), policy_, hy::test::reconcile_at_ms(mono_ms), wall_ms);
        drain_reconcile_events(life.in_flight, nullptr, life.events, mono_ms, &life.truth, &life.fill_context,
                               &publisher);
    }

    // The previous process died with this order's last durable frame being Submitting.
    void log_a_crash_while_submitting(const char* coid, std::int64_t at_ms = 1000) {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent(coid, 100, 10, 1), at_ms).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted(coid, 100, 10, 1), at_ms + 1).acked());
    }

    void exchange_says(OrderState state, std::int64_t filled_qty) {
        exchange_.outcome = QueryOutcome::Found;
        exchange_.state = state;
        exchange_.filled_qty = filled_qty;
    }
};

TEST_F(DurableReconcileLogTest, ARecoveredSubmittingOrderResolvedToCancelledLeavesALogThatReplaysClean) {
    log_a_crash_while_submitting("HY-A");
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovered_checkpoints().size(), 1u);
        ASSERT_EQ(sink.recovered_checkpoints()[0].resulting_state, OrderState::Ambiguous);
        auto life = std::make_unique<Life>();
        recover(*life, sink);
        ReconcileDurablePublisher publisher(port_of(sink));
        exchange_says(OrderState::Cancelled, 0);

        tick_life(*life, publisher, 0);

        EXPECT_FALSE(life->in_flight.is_in_flight("HY-A"));
        EXPECT_EQ(publisher.acked_frames(), 2u) << "the Ambiguous re-record, then the Cancelled resolution";
        EXPECT_EQ(publisher.failed_appends(), 0u);
    }
    DurableAuditSink after(path_, *key_ring_, 1);
    EXPECT_EQ(after.recovery_status(), RecoveryScanStatus::Clean)
        << "Submitting -> Cancelled written bare would make the whole log Corrupt";
    EXPECT_TRUE(after.recovered_checkpoints().empty()) << "Cancelled is exchange-final: nothing to recover";
}

TEST_F(DurableReconcileLogTest, ARecoveredSubmittingOrderEscalatedToTheOperatorLeavesALogThatReplaysAndKeepsItOpen) {
    log_a_crash_while_submitting("HY-A", kT0);
    constexpr std::int64_t kRestartWall = kT0 + 3'600'000;  // an hour of downtime
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        auto life = std::make_unique<Life>();
        recover(*life, sink, kRestartWall);
        ReconcileDurablePublisher publisher(port_of(sink));
        exchange_.outcome = QueryOutcome::Inconclusive;  // the exchange is not answering

        tick_life(*life, publisher, 0, kRestartWall);  // the first look: one query, no answer
        EXPECT_EQ(publisher.acked_frames(), 0u);
        tick_life(*life, publisher, 100, kRestartWall + 100);  // the hour of unresolved time now counts

        EXPECT_EQ(publisher.acked_frames(), 2u) << "the Ambiguous re-record, then the Escalated resolution";
        EXPECT_TRUE(life->in_flight.is_in_flight("HY-A")) << "escalated: the slot stays held for the operator";
    }
    DurableAuditSink after(path_, *key_ring_, 1);
    ASSERT_EQ(after.recovery_status(), RecoveryScanStatus::Recovered)
        << "Submitting -> EscalatedToOperator written bare would make the whole log Corrupt";
    ASSERT_EQ(after.recovered_checkpoints().size(), 1u);
    EXPECT_EQ(after.recovered_checkpoints()[0].resulting_state, OrderState::EscalatedToOperator);
    EXPECT_EQ(after.recovered_checkpoints()[0].symbol_id, 1u);
}

TEST_F(DurableReconcileLogTest, ARecoveredSubmittingOrderResolvedToFilledNeedsNoExtraFrame) {
    log_a_crash_while_submitting("HY-A");
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        auto life = std::make_unique<Life>();
        recover(*life, sink);
        ReconcileDurablePublisher publisher(port_of(sink));
        exchange_says(OrderState::Filled, 10);

        tick_life(*life, publisher, 0);

        EXPECT_FALSE(life->in_flight.is_in_flight("HY-A"));
        EXPECT_EQ(life->truth.net_qty_ticks(1), 10);
        EXPECT_EQ(publisher.acked_frames(), 1u) << "Submitting -> Filled is legal as it stands";
    }
    DurableAuditSink after(path_, *key_ring_, 1);
    EXPECT_EQ(after.recovery_status(), RecoveryScanStatus::Clean);
    EXPECT_TRUE(after.recovered_checkpoints().empty());
}

TEST_F(DurableReconcileLogTest, AKnownLiveOrderCancelledByTheOperatorNeedsNoAmbiguousFrameEither) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-A", 1, 555), 1002).acked());
    }  // crash with the order known live
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovered_checkpoints().size(), 1u);
        ASSERT_EQ(sink.recovered_checkpoints()[0].resulting_state, OrderState::Accepted);
        auto life = std::make_unique<Life>();
        recover(*life, sink);
        ReconcileDurablePublisher publisher(port_of(sink));
        exchange_says(OrderState::Cancelled, 0);  // the operator cancelled it from the Binance app

        tick_life(*life, publisher, 0);

        EXPECT_FALSE(life->in_flight.is_in_flight("HY-A"));
        EXPECT_EQ(publisher.acked_frames(), 1u)
            << "an Ambiguous frame after Accepted would itself be an illegal transition";
    }
    DurableAuditSink after(path_, *key_ring_, 1);
    EXPECT_EQ(after.recovery_status(), RecoveryScanStatus::Clean);
    EXPECT_TRUE(after.recovered_checkpoints().empty());
}

// The crash window the whole change is about: the exchange has answered, the durable medium has not
// acknowledged, and the process dies. Nothing may have reached memory, and the restart must find the order
// still recoverable -- and settle it exactly once.
TEST_F(DurableReconcileLogTest, ACrashBetweenTheExchangeAnswerAndTheDurableAckLeavesTheOrderRecoverableAndItConvergesOnce) {
    log_a_crash_while_submitting("HY-A");
    exchange_says(OrderState::Filled, 10);
    {
        DurableAuditSink sink(path_, *key_ring_, 1);  // opened only to recover from; its port is not used
        auto life = std::make_unique<Life>();
        recover(*life, sink);
        ReconcileDurablePublisher refusing(DurableOrderAuditPort{&refusing_append, nullptr, nullptr});

        tick_life(*life, refusing, 0);

        EXPECT_TRUE(life->in_flight.is_in_flight("HY-A")) << "the exchange knows, the log does not: still in flight";
        EXPECT_EQ(life->truth.net_qty_ticks(1), 0) << "and the position has not moved";
        EXPECT_TRUE(refusing.blocked());
    }  // the process dies here
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        ASSERT_EQ(sink.recovered_checkpoints().size(), 1u);
        EXPECT_EQ(sink.recovered_checkpoints()[0].resulting_state, OrderState::Ambiguous)
            << "nothing was acknowledged, so the log still says unknown";
        auto life = std::make_unique<Life>();
        recover(*life, sink);
        ReconcileDurablePublisher publisher(port_of(sink));

        tick_life(*life, publisher, 0);

        EXPECT_FALSE(life->in_flight.is_in_flight("HY-A"));
        EXPECT_EQ(life->truth.net_qty_ticks(1), 10) << "settled once, not twice";
        EXPECT_EQ(publisher.acked_frames(), 1u);
    }
    DurableAuditSink after(path_, *key_ring_, 1);
    EXPECT_EQ(after.recovery_status(), RecoveryScanStatus::Clean);
}

// The other side of the same window: the append IS acknowledged and the process dies before it publishes
// anything. The log now says final, so the restart does not reconcile the order a second time.
TEST_F(DurableReconcileLogTest, AnAcknowledgedResolutionIsNotReconciledAgainAfterACrash) {
    log_a_crash_while_submitting("HY-A");
    exchange_says(OrderState::Filled, 10);
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        auto life = std::make_unique<Life>();
        recover(*life, sink);
        ReconcileDurablePublisher publisher(port_of(sink));
        poll_once(life->tracker, life->to_reconcile, life->events, port(), policy_, hy::test::reconcile_at_ms(0));

        ReconcileEvent ev{};
        AuditRecord record{};
        ASSERT_TRUE(publisher.next_acked(life->events, 0, ev, record));  // acknowledged...
        EXPECT_TRUE(life->in_flight.is_in_flight("HY-A")) << "...and nothing published yet";
    }  // the process dies here
    DurableAuditSink after(path_, *key_ring_, 1);
    EXPECT_EQ(after.recovery_status(), RecoveryScanStatus::Clean);
    EXPECT_TRUE(after.recovered_checkpoints().empty()) << "durably final: nothing left to reconcile";
}

TEST_F(DurableReconcileLogTest, SeveralRecoveredOrdersResolvedInOneTickEachGetTheirOwnLegalChain) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        // A: crashed Submitting.  B: known Accepted.
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_intent("HY-B", 100, 10, 1), 1002).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-B", 100, 10, 1), 1003).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-B", 1, 556), 1004).acked());
    }
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovered_checkpoints().size(), 2u);
        auto life = std::make_unique<Life>();
        recover(*life, sink);
        ReconcileDurablePublisher publisher(port_of(sink));
        exchange_says(OrderState::Cancelled, 0);  // the fake exchange gives both orders the same answer

        tick_life(*life, publisher, 0);

        EXPECT_EQ(life->in_flight.count(), 0u);
        EXPECT_EQ(publisher.acked_frames(), 3u) << "A: Ambiguous re-record + Cancelled; B: Cancelled";
        EXPECT_EQ(publisher.failed_appends(), 0u);
    }
    DurableAuditSink after(path_, *key_ring_, 1);
    EXPECT_EQ(after.recovery_status(), RecoveryScanStatus::Clean);
    EXPECT_TRUE(after.recovered_checkpoints().empty());
}

TEST_F(DurableReconcileLogTest, RecoveredCancelRequestedPublishesFillProgressThenFinalExactlyOnce) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-C", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-C", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-C", 1, 556), 1002).acked());
        ASSERT_TRUE(sink.append_durable(make_partial_fill("HY-C", 1, 556, 4, 100), 1003).acked());
        ASSERT_TRUE(sink.append_durable(make_cancel_requested("HY-C", 1, 556, 4, 100), 1004).acked());
    }
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        ASSERT_EQ(sink.recovered_checkpoints().size(), 1u);
        EXPECT_EQ(sink.recovered_checkpoints()[0].resulting_state, OrderState::CancelRequested);
        auto life = std::make_unique<Life>();
        recover(*life, sink);
        EXPECT_EQ(life->truth.net_qty_ticks(1), 4) << "recovery seeds the already-published cumulative fill once";
        ReconcileDurablePublisher publisher(port_of(sink));

        exchange_says(OrderState::CancelRequested, 6);
        tick_life(*life, publisher, 0);

        EXPECT_EQ(life->truth.net_qty_ticks(1), 6) << "same-state progress publishes only 6 - 4 after its ACK";
        EXPECT_EQ(publisher.acked_frames(), 1u);
        EXPECT_TRUE(life->in_flight.is_in_flight("HY-C"));
        ASSERT_NE(life->fill_context.find("HY-C"), nullptr);
        EXPECT_EQ(life->fill_context.find("HY-C")->shadow.state, OrderState::CancelRequested);
        EXPECT_EQ(life->fill_context.find("HY-C")->shadow.filled_qty_ticks, 6);

        exchange_says(OrderState::Cancelled, 6);
        tick_life(*life, publisher, policy_.live_poll_interval_ms);

        EXPECT_EQ(life->truth.net_qty_ticks(1), 6) << "the terminal snapshot repeats cumulative 6 and adds nothing";
        EXPECT_EQ(publisher.acked_frames(), 2u);
        EXPECT_FALSE(life->in_flight.is_in_flight("HY-C"));
    }
    DurableAuditSink after(path_, *key_ring_, 1);
    EXPECT_EQ(after.recovery_status(), RecoveryScanStatus::Clean);
    EXPECT_TRUE(after.recovered_checkpoints().empty());
}

// ================================================================================================
// Private-stream migration M5a: tally_recovered_orders_by_shadow()
//
// tally_recovered_orders() reads the in-flight registry AND the tracker, which a two-thread process keeps on different threads (the registry is plain
// memory of the hot thread; the tracker is the reconcile thread's). The shadow variant reads only what the hot thread owns: the registry and the
// DurableShadow of every order in the fill context, which every writer of order frames moves after the durable ACK (M4).
// ================================================================================================

TEST_F(DurableReconcileLogTest, TheShadowTallyCountsRecoveredOrdersFromTheRegistryAndTheDurableShadows) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        // A: crashed Submitting -> recovered Ambiguous.  B: the last frame is Accepted.
        ASSERT_TRUE(sink.append_durable(make_intent("HY-A", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-A", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_intent("HY-B", 100, 10, 1), 1002).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-B", 100, 10, 1), 1003).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-B", 1, 556), 1004).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    auto life = std::make_unique<Life>();
    recover(*life, restarted);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 2u);

    // Nothing has been ticked: the tracker has not seen either order, so its tally calls both unconfirmed. The shadows already say what the log holds --
    // the one difference between the two variants, and a safe one (the sweep asks about every tracked order before the barrier is Reconciled).
    EXPECT_EQ(tally_recovered_orders(life->in_flight, life->tracker, restarted.recovered_checkpoints()).unconfirmed, 2u);
    const RecoveredOrderTally before = tally_recovered_orders_by_shadow(life->in_flight, life->fill_context, restarted.recovered_checkpoints());
    EXPECT_EQ(before.total, 2u);
    EXPECT_EQ(before.unconfirmed, 1u) << "A: the log says Ambiguous (possibly a Submitting)";
    EXPECT_EQ(before.known_live, 1u) << "B: the log says Accepted";
    EXPECT_EQ(before.resolved, 0u);

    // The exchange says Accepted for both; the reconcile publisher makes the resolution of A durable, which moves the shadow of A.
    ReconcileDurablePublisher publisher(port_of(restarted));
    exchange_says(OrderState::Accepted, 0);
    tick_life(*life, publisher, 0);
    ASSERT_NE(life->fill_context.find("HY-A"), nullptr);
    EXPECT_EQ(life->fill_context.find("HY-A")->shadow.state, OrderState::Accepted);
    const RecoveredOrderTally after = tally_recovered_orders_by_shadow(life->in_flight, life->fill_context, restarted.recovered_checkpoints());
    EXPECT_EQ(after.known_live, 2u);
    EXPECT_EQ(after.unconfirmed, 0u);
    EXPECT_EQ(after.resolved, 0u);
    const RecoveredOrderTally by_tracker = tally_recovered_orders(life->in_flight, life->tracker, restarted.recovered_checkpoints());
    EXPECT_EQ(by_tracker.known_live, after.known_live) << "once the tracker has seen the orders the two variants agree";
    EXPECT_EQ(by_tracker.unconfirmed, after.unconfirmed);
}

TEST_F(DurableReconcileLogTest, AFinishedOrderIsResolvedWhetherItsSlotIsReleasedOrStillWaitsForTheRestConfirmation) {
    log_a_crash_while_submitting("HY-A");
    log_a_crash_while_submitting("HY-B", 2000);
    DurableAuditSink sink(path_, *key_ring_, 1);
    auto life = std::make_unique<Life>();
    recover(*life, sink);
    ASSERT_EQ(sink.recovered_checkpoints().size(), 2u);

    // A: the user-data stream saw it fill and made that durable (M4); the slot is held until the reconcile thread confirms. B: its slot was released.
    life->fill_context.durable_acked("HY-A", OrderState::Filled, 10);
    ASSERT_TRUE(life->in_flight.is_in_flight("HY-A"));
    life->in_flight.mark_resolved("HY-B");

    const RecoveredOrderTally t = tally_recovered_orders_by_shadow(life->in_flight, life->fill_context, sink.recovered_checkpoints());
    EXPECT_EQ(t.resolved, 2u);
    EXPECT_EQ(t.unconfirmed, 0u);
    EXPECT_EQ(t.known_live, 0u);
}

TEST_F(DurableReconcileLogTest, AnOrderWithNoFillContextEntryIsUnconfirmedAndSoIsEveryUnfinishedState) {
    log_a_crash_while_submitting("HY-A");
    log_a_crash_while_submitting("HY-B", 2000);
    log_a_crash_while_submitting("HY-C", 3000);
    DurableAuditSink sink(path_, *key_ring_, 1);
    auto life = std::make_unique<Life>();
    recover(*life, sink);
    ASSERT_EQ(sink.recovered_checkpoints().size(), 3u);

    life->fill_context.remove("HY-A");                                             // in flight, but this process holds nothing about it
    life->fill_context.durable_acked("HY-B", OrderState::EscalatedToOperator, 0);  // handed to the operator: for good unknown to this process
    life->fill_context.durable_acked("HY-C", OrderState::CancelRequested, 0);      // a cancel in progress is not a positively known state either
    const RecoveredOrderTally t = tally_recovered_orders_by_shadow(life->in_flight, life->fill_context, sink.recovered_checkpoints());
    EXPECT_EQ(t.unconfirmed, 3u);
    EXPECT_EQ(t.known_live, 0u);
    EXPECT_EQ(t.resolved, 0u);
}

TEST_F(DurableReconcileLogTest, AnEscalatedRecoveredOrderStaysUnconfirmedAfterTheRealEscalationToo) {
    log_a_crash_while_submitting("HY-A", kT0);
    constexpr std::int64_t kRestartWall = kT0 + 3'600'000;  // an hour of downtime, as in the escalation test above
    DurableAuditSink sink(path_, *key_ring_, 1);
    auto life = std::make_unique<Life>();
    recover(*life, sink, kRestartWall);
    ReconcileDurablePublisher publisher(port_of(sink));
    exchange_.outcome = QueryOutcome::Inconclusive;
    tick_life(*life, publisher, 0, kRestartWall);
    tick_life(*life, publisher, 100, kRestartWall + 100);  // escalated: the frame is durable, the slot is held
    ASSERT_TRUE(life->in_flight.is_in_flight("HY-A"));
    ASSERT_NE(life->fill_context.find("HY-A"), nullptr);
    ASSERT_EQ(life->fill_context.find("HY-A")->shadow.state, OrderState::EscalatedToOperator);

    const RecoveredOrderTally t = tally_recovered_orders_by_shadow(life->in_flight, life->fill_context, sink.recovered_checkpoints());
    EXPECT_EQ(t.unconfirmed, 1u) << "escalated orders never leave the count: the process may not trade until the operator has dealt with them";
    EXPECT_EQ(tally_recovered_orders(life->in_flight, life->tracker, sink.recovered_checkpoints()).unconfirmed, 1u) << "...as in the tracker variant";
}

TEST_F(DurableReconcileLogTest, StartupRecoveryReachesReadyOnTheShadowTallyOnceTheReconcilePublisherHasMadeTheResolutionDurable) {
    log_a_crash_while_submitting("HY-A");
    DurableAuditSink sink(path_, *key_ring_, 1);
    auto life = std::make_unique<Life>();
    const RecoveryApplyResult applied = apply_recovery(sink.recovered_checkpoints(), life->in_flight, life->to_reconcile, life->truth, life->fill_context,
                                                       &rules_for_test);
    ASSERT_TRUE(applied.ok());
    ReconcileDurablePublisher publisher(port_of(sink));

    const auto observe_by_shadow = [&] {
        RecoveryObservation o = healthy_env_obs();
        o.sink_open = sink.is_open();
        o.sink_fenced = sink.fenced();
        o.scan_status = sink.recovery_status();
        o.recovery_applied = true;
        o.recovered_orders = applied.recovered;
        o.applied_orders = applied.applied;
        o.unconfirmed_orders = tally_recovered_orders_by_shadow(life->in_flight, life->fill_context, sink.recovered_checkpoints()).unconfirmed;
        return o;
    };

    StartupRecovery sm(60'000);
    EXPECT_EQ(sm.update(observe_by_shadow(), 0), RunState::Reconciling) << "A is Ambiguous in the log: unconfirmed, so not Ready";
    exchange_says(OrderState::Accepted, 0);
    tick_life(*life, publisher, 0);
    EXPECT_EQ(sm.update(observe_by_shadow(), 1), RunState::Ready) << "the resolution is durable and the shadow says Accepted: known live";
    EXPECT_TRUE(sm.submit_enabled(observe_by_shadow()));
    EXPECT_EQ(life->in_flight.count(), 1u) << "a known-live order still holds its slot, so the one-order-at-a-time rule keeps new intents out";
}

TEST_F(DurableReconcileLogTest, APartiallyFilledRecoveredOrderIsKnownLiveByItsShadow) {
    {
        DurableAuditSink sink(path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_durable(make_intent("HY-P", 100, 10, 1), 1000).acked());
        ASSERT_TRUE(sink.append_durable(make_submitted("HY-P", 100, 10, 1), 1001).acked());
        ASSERT_TRUE(sink.append_durable(make_accepted("HY-P", 1, 556), 1002).acked());
        ASSERT_TRUE(sink.append_durable(make_partial_fill("HY-P", 1, 556, 4, 100), 1003).acked());
    }
    DurableAuditSink restarted(path_, *key_ring_, 1);
    auto life = std::make_unique<Life>();
    recover(*life, restarted);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    ASSERT_EQ(life->fill_context.find("HY-P")->shadow.state, OrderState::PartialFill);

    const RecoveredOrderTally t = tally_recovered_orders_by_shadow(life->in_flight, life->fill_context, restarted.recovered_checkpoints());
    EXPECT_EQ(t.known_live, 1u) << "a resting, partly filled order is positively known to be live, like an Accepted one";
    EXPECT_EQ(t.unconfirmed, 0u);
    EXPECT_EQ(t.resolved, 0u);
}
