// SPDX-License-Identifier: proprietary
// store_control_log.hpp: the control-plane log --scope-run and --cancel-only open next to the audit log. Real logs, a real symbol registry
// and, for the last question an operator asks of such a store, the real hy_operator_resolve reading path (run_operator_tool --list).
// The harness binary itself is run by test_store_control_log_harness.cmake, up to the point where it would need credentials; what lies
// behind that point (which sink the refresh gets) is read from the source here.

#include <hengyuan/store_control_log.hpp>
#include <hengyuan/durable_rate_freeze.hpp>
#include <hengyuan/operator_resolution_tool.hpp>
#include <hengyuan/symbol_registry.hpp>

#include "operator_resolution_fakes.hpp"
#include "test_helpers/cxx_source_view.hpp"
#include "test_helpers/temp_directory.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#ifndef HY_NATIVE_SOURCE_DIR
#error "HY_NATIVE_SOURCE_DIR must name the native/ directory (see native/CMakeLists.txt)"
#endif

namespace {

using namespace hy;
namespace fs = std::filesystem;

constexpr std::uint32_t kKeyId = 1;
constexpr std::uint32_t kOtherKeyId = 2;
constexpr std::int64_t kCreatedMs = 1'790'000'000'000;   // the store's first snapshot
constexpr std::int64_t kRefreshMs = kCreatedMs + 60'000;  // exchangeInfo's serverTime in a later run
constexpr std::int64_t kSentMs = kRefreshMs + 5'000;      // an order of that run

ParsedExchangeInfo exchange_info(std::initializer_list<std::string_view> names, std::int64_t server_time_ms) {
    ParsedExchangeInfo parsed{};
    parsed.server_time_ms = server_time_ms;
    for (const std::string_view name : names) {
        SymbolRules& rules = parsed.symbols[parsed.symbol_count++];
        name.copy(rules.symbol, kSymbolNameLen - 1);
        rules.is_trading = true;
    }
    return parsed;
}

std::string file_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_text(const std::string& path, std::string_view bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// A store as hy_r6_prepare_drill --empty leaves it: an audit log without orders, and a control-plane log with one snapshot that names id 0.
class StoreControlLogTest : public ::testing::Test {
protected:
    test_helpers::TempDirectory dir_;
    std::string audit_path_;
    std::string control_path_;
    std::array<std::byte, kKekSize> kek_{};
    std::array<WrappedKeyRecord, 2> records_{};
    std::unique_ptr<KeyRing> keys_;

    void SetUp() override {
        audit_path_ = dir_.file("audit.log");
        control_path_ = store_control_log_path(audit_path_);
        kek_.fill(std::byte{0x5a});
        keys_ = std::make_unique<KeyRing>(kek_);
        const std::vector<std::byte> key(32, std::byte{0x33});
        const std::vector<std::byte> other_key(32, std::byte{0x44});
        ASSERT_EQ(keys_->add_key(kKeyId, key, records_[0]), KeyRingAddStatus::Ok);
        ASSERT_EQ(keys_->add_key(kOtherKeyId, other_key, records_[1]), KeyRingAddStatus::Ok);
        DurableAuditSink audit(audit_path_, *keys_, kKeyId);
        ASSERT_TRUE(audit.is_open());
        ControlPlaneLogSink control(control_path_, *keys_, kKeyId);
        SymbolRegistry registry;
        ASSERT_TRUE(registry.refresh_from_exchange_info(control, exchange_info({"BTCUSDT"}, kCreatedMs)));
    }

    StoreControlLog open(std::uint32_t key_id = kKeyId) { return open_store_control_log(audit_path_, *keys_, key_id); }

    void remove(std::string_view suffix) { ASSERT_TRUE(fs::remove(control_path_ + std::string(suffix))) << suffix; }

    std::vector<std::string> files() const {
        std::vector<std::string> names;
        for (const auto& entry : fs::directory_iterator(dir_.path)) names.push_back(entry.path().filename().string());
        std::sort(names.begin(), names.end());
        return names;
    }

    // A run: open the log, publish `names` through the registry, close.
    void run_refresh(std::initializer_list<std::string_view> names, std::int64_t server_time_ms) {
        const StoreControlLog log = open();
        ASSERT_TRUE(log.sink) << control_log_open_status_text(log.status);
        SymbolRegistry registry;
        ASSERT_TRUE(registry.refresh_from_exchange_info(*log.sink, exchange_info(names, server_time_ms)));
    }

    void leave_ambiguous_order(const char* coid, std::uint32_t symbol_id) {
        DurableAuditSink audit(audit_path_, *keys_, kKeyId);
        AuditRecord record{};
        record.timestamp_ms = kSentMs;
        record.mode = ExecutionMode::Live;
        record.symbol_id = symbol_id;
        record.price_ticks = 500'000;
        record.qty_ticks = 100;
        record.side = OrderSide::Buy;
        record.set_client_order_id(coid);
        record.event_type = AuditEventType::OrderIntentCreated;
        record.resulting_state = OrderState::Intent;
        ASSERT_TRUE(audit.append_durable(record, kSentMs).acked());
        record.event_type = AuditEventType::OrderSubmitPrepared;
        record.resulting_state = OrderState::Submitting;
        ASSERT_TRUE(audit.append_durable(record, kSentMs).acked());
    }

    // hy_operator_resolve --list over the store: what it prints about its unresolved orders.
    std::string listed() {
        const std::string kek_file = dir_.file("operator.kek");
        const std::string key_file = dir_.file("audit.keys");
        write_text(kek_file, {reinterpret_cast<const char*>(kek_.data()), kek_.size()});
#ifndef _WIN32
        ::chmod(kek_file.c_str(), 0600);
#endif
        const auto encoded = encode_audit_key_file(records_);
        write_text(key_file, {reinterpret_cast<const char*>(encoded.data()), encoded.size()});

        struct NoExchange final : operator_resolution::ExchangeProvider {
            operator_resolution::ExchangeReadPort* open(const operator_resolution::ToolOptions&, operator_resolution::SleepPort&,
                                                        operator_resolution::ConsolePort&) override {
                return nullptr;
            }
            RestRateLimitFreeze& freeze() noexcept override { return freeze_; }
            const ClockOffsetPublisher& clock() noexcept override { return clock_; }
            RestRateLimitFreeze freeze_;
            ClockOffsetPublisher clock_;
        } exchange;
        operator_resolution::testing::FakeWorld world;
        operator_resolution::testing::FakeSleeper sleeper(world);
        operator_resolution::testing::FakeConsole out;
        operator_resolution::testing::FakeConsole err;
        operator_resolution::ToolEnvironment env{out, err, sleeper, exchange};
        const std::vector<std::string_view> args{"--list",       "--audit-log",    audit_path_, "--control-log",    control_path_,
                                                 "--kek-file",   kek_file,         "--key-file", key_file,          "--audit-key-id",
                                                 "1",            "--control-key-id", "1"};
        EXPECT_EQ(operator_resolution::run_operator_tool(args, env), 0);
        std::string text;
        for (const auto* console : {&out, &err}) {
            for (const std::string& line : console->lines) text += line + "\n";
        }
        return text;
    }
};

TEST_F(StoreControlLogTest, TheLogIsControlDotLogBesideTheAuditLog) {
    EXPECT_EQ(control_path_, dir_.file("control.log"));
    EXPECT_EQ(store_control_log_path("audit.log"), "control.log");
}

// --- what is written can be read back ------------------------------------------------------------------------------------------------

TEST_F(StoreControlLogTest, ASymbolSnapshotIsReadBackAfterReopening) {
    ASSERT_NO_FATAL_FAILURE(run_refresh({"BTCUSDT", "ETHUSDT"}, kRefreshMs));
    const StoreControlLog reopened = open();
    ASSERT_EQ(reopened.status, ControlLogOpenStatus::Ok);
    ASSERT_TRUE(reopened.sink);
    EXPECT_EQ(reopened.sink->recovered_snapshot_count(), 2u);
    const SymbolNameLookup first = reopened.sink->recovered_symbol_name(0);
    EXPECT_EQ(first.name, "BTCUSDT");
    EXPECT_EQ(first.named_since_ms, kCreatedMs);
    const SymbolNameLookup second = reopened.sink->recovered_symbol_name(1);
    EXPECT_EQ(second.name, "ETHUSDT");
    EXPECT_EQ(second.named_since_ms, kRefreshMs);
}

TEST_F(StoreControlLogTest, TheOperatorToolNamesTheSymbolOfAnOrderOnlyBecauseTheRunRecordedIt) {
    ASSERT_NO_FATAL_FAILURE(leave_ambiguous_order("HY-1790000065000-1-0A0A", /*symbol_id=*/1));
    const std::string before = listed();
    EXPECT_NE(before.find("symbol unknown (id 1)"), std::string::npos) << before;
    EXPECT_NE(before.find("-> cannot be resolved: the control-plane log does not name this symbol"), std::string::npos) << before;

    ASSERT_NO_FATAL_FAILURE(run_refresh({"BTCUSDT", "ETHUSDT"}, kRefreshMs));
    const std::string after = listed();
    EXPECT_NE(after.find("HY-1790000065000-1-0A0A  state Ambiguous  Live  ETHUSDT"), std::string::npos) << after;
    EXPECT_NE(after.find("-> can be resolved"), std::string::npos) << after;
}

// A 429/418 freeze lies in the same log. It must not get in the way of the snapshots around it, nor of the tool that reads them.
TEST_F(StoreControlLogTest, FreezeFramesLeaveTheSymbolNamesReadableAndTheFreezeInForce) {
    {
        const StoreControlLog log = open();
        ASSERT_TRUE(log.sink);
        RestRateLimitFreeze freeze;
        DurableRateFreeze durable(freeze, *log.sink);
        for (const char* const retry_after : {"3600", ""}) {
            freeze.record(418, parse_retry_after(418, retry_after, 0));
            ASSERT_EQ(durable.persist(ClockOffsetPublisher{}), RateFreezePersist::Recorded) << "'" << retry_after << "'";
        }
    }
    ASSERT_NO_FATAL_FAILURE(run_refresh({"BTCUSDT", "ETHUSDT"}, kRefreshMs));
    ASSERT_NO_FATAL_FAILURE(leave_ambiguous_order("HY-1790000065000-1-0A0A", /*symbol_id=*/1));
    const std::string text = listed();
    EXPECT_NE(text.find("HY-1790000065000-1-0A0A  state Ambiguous  Live  ETHUSDT"), std::string::npos) << text;

    const StoreControlLog log = open();
    ASSERT_EQ(log.status, ControlLogOpenStatus::Ok);
    EXPECT_EQ(log.sink->recovered_symbol_name(1).name, "ETHUSDT");
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, *log.sink);
    EXPECT_EQ(durable.restore(), RateFreezeRestore::Permanent);
}

// --- FI-039: a later run is held to the symbol_ids an earlier one recorded ----------------------------------------------------------

// A new run: open the log, bind what it records, try to publish `names`.
class StoreControlLogRestart : public StoreControlLogTest {
protected:
    SymbolRefreshRefusal restart_and_refresh(std::initializer_list<std::string_view> names) {
        const StoreControlLog log = open();
        EXPECT_TRUE(log.sink) << control_log_open_status_text(log.status);
        SymbolRegistry registry;
        EXPECT_TRUE(log.sink && bind_recorded_symbol_names(registry, *log.sink));
        SymbolRefreshRefusal refusal{};
        const bool published = log.sink && registry.refresh_from_exchange_info(*log.sink, exchange_info(names, kRefreshMs), &refusal);
        EXPECT_EQ(published, refusal == SymbolRefreshRefusal::None);
        return refusal;
    }
};

TEST_F(StoreControlLogRestart, TheSameIdsAreAcceptedAndMayBeAppendedTo) {
    EXPECT_EQ(restart_and_refresh({"BTCUSDT"}), SymbolRefreshRefusal::None);
    EXPECT_EQ(restart_and_refresh({"BTCUSDT", "ETHUSDT"}), SymbolRefreshRefusal::None);
    EXPECT_EQ(restart_and_refresh({"BTCUSDT", "ETHUSDT"}), SymbolRefreshRefusal::None);
    EXPECT_EQ(open().sink->recovered_snapshot_count(), 4u);
}

TEST_F(StoreControlLogRestart, AnotherSymbolAtARecordedIdIsRefusedAndTheLogIsLeftAsItWas) {
    ASSERT_NO_FATAL_FAILURE(run_refresh({"BTCUSDT", "ETHUSDT"}, kRefreshMs));
    const std::string before = file_text(control_path_);
    EXPECT_EQ(restart_and_refresh({"ETHUSDT", "BTCUSDT"}), SymbolRefreshRefusal::BoundIdRenamed);
    EXPECT_EQ(restart_and_refresh({"BTCUSDT", "SOLUSDT"}), SymbolRefreshRefusal::BoundIdRenamed);
    EXPECT_EQ(restart_and_refresh({"BTCUSDT"}), SymbolRefreshRefusal::BoundIdRemoved);
    EXPECT_EQ(file_text(control_path_), before) << "a refused list that reached the log would poison the ids for good";
    EXPECT_EQ(restart_and_refresh({"BTCUSDT", "ETHUSDT"}), SymbolRefreshRefusal::None);
}

// A log written without the check (two runs, each accepting what it was given) cannot say what id 0 means.
TEST_F(StoreControlLogRestart, ALogThatGivesAnIdTwoNamesBindsNothing) {
    ASSERT_NO_FATAL_FAILURE(run_refresh({"ETHUSDT"}, kRefreshMs));
    const StoreControlLog log = open();
    ASSERT_TRUE(log.sink);
    SymbolRegistry registry;
    EXPECT_FALSE(bind_recorded_symbol_names(registry, *log.sink));
}

TEST_F(StoreControlLogRestart, ALogThatGivesOneNameToTwoIdsBindsNothing) {
    {
        const StoreControlLog log = open();
        ASSERT_TRUE(log.sink);
        std::array<SymbolRules, 2> twice{};
        for (SymbolRules& rules : twice) std::string_view("BTCUSDT").copy(rules.symbol, kSymbolNameLen - 1);
        SymbolRegistrySnapshotPayload snap{};
        snap.timestamp_ms = kRefreshMs;
        snap.rules_version = 2;
        snap.symbol_count = 2;
        ASSERT_TRUE(log.sink->append_snapshot(snap, twice).acked());
    }
    const StoreControlLog log = open();
    ASSERT_TRUE(log.sink);
    SymbolRegistry registry;
    EXPECT_FALSE(bind_recorded_symbol_names(registry, *log.sink));
}

// --- a snapshot that is not durable is not published ---------------------------------------------------------------------------------

TEST_F(StoreControlLogTest, ASnapshotWithoutADurableAcknowledgementIsNotPublished) {
    const std::string blocked = control_path_ + ".cp.tip.tmp";  // a directory here makes the tip anchor write fail on every platform
    ASSERT_TRUE(fs::create_directory(blocked));
    {
        const StoreControlLog log = open();
        ASSERT_TRUE(log.sink);
        SymbolRegistry registry;
        SymbolRefreshRefusal refusal{};
        EXPECT_FALSE(registry.refresh_from_exchange_info(*log.sink, exchange_info({"BTCUSDT"}, kRefreshMs), &refusal));
        EXPECT_EQ(refusal, SymbolRefreshRefusal::DurableWriteNotAcked);
        EXPECT_EQ(registry.current_rules_version(), 0u);
        EXPECT_EQ(registry.current_rules(0).rules_version, 0u);
        ASSERT_TRUE(fs::remove(blocked));
        EXPECT_FALSE(registry.refresh_from_exchange_info(*log.sink, exchange_info({"BTCUSDT"}, kRefreshMs), &refusal))
            << "the sink stays fenced for the rest of the process";
        EXPECT_EQ(registry.current_rules_version(), 0u);
    }
    EXPECT_EQ(open().status, ControlLogOpenStatus::Ok) << "one frame ahead of its anchor is the ordinary crash window";
}

// --- when the store may not be used --------------------------------------------------------------------------------------------------

TEST_F(StoreControlLogTest, AMissingLogIsRefusedAndNothingIsCreated) {
    remove("");
    const auto with_tip = files();
    EXPECT_EQ(open().status, ControlLogOpenStatus::Missing) << "the tip anchor survived";
    EXPECT_EQ(files(), with_tip);

    remove(".cp.tip");
    remove(".cp.lock");
    const auto without_trace = files();
    const StoreControlLog result = open();
    EXPECT_EQ(result.status, ControlLogOpenStatus::Missing) << "nothing is left to tell a lost log from a new one";
    EXPECT_FALSE(result.sink);
    EXPECT_EQ(files(), without_trace);
}

TEST_F(StoreControlLogTest, ADirectoryAtThePathIsNotALog) {
    remove("");
    ASSERT_TRUE(fs::create_directory(control_path_));
    EXPECT_EQ(open().status, ControlLogOpenStatus::Missing);
}

TEST_F(StoreControlLogTest, ALinkToTheLogIsNotFollowed) {
    const std::string moved = dir_.file("moved.log");
    fs::rename(control_path_, moved);
    std::error_code ec;
    fs::create_symlink(moved, control_path_, ec);
    if (ec) GTEST_SKIP() << "this account may not create symbolic links: " << ec.message();
    EXPECT_EQ(open().status, ControlLogOpenStatus::Missing);
}

TEST_F(StoreControlLogTest, AnEmptiedLogIsRefusedWithOrWithoutItsTip) {
    write_text(control_path_, "");
    EXPECT_EQ(open().status, ControlLogOpenStatus::NotRecovered) << "the tip anchor says there were frames";
    remove(".cp.tip");
    EXPECT_EQ(open().status, ControlLogOpenStatus::NoFrame);
    EXPECT_EQ(open().status, ControlLogOpenStatus::NoFrame) << "looking at it does not make it acceptable";
}

TEST_F(StoreControlLogTest, ALogThatLostItsLastFrameIsRefused) {
    ASSERT_NO_FATAL_FAILURE(run_refresh({"BTCUSDT"}, kRefreshMs));
    const std::string whole = file_text(control_path_);
    const std::string cut = whole.substr(0, whole.size() / 2);  // two snapshots of one symbol: equal frames
    write_text(control_path_, cut);
    EXPECT_EQ(open().status, ControlLogOpenStatus::NotRecovered);
    EXPECT_EQ(file_text(control_path_), cut);
}

TEST_F(StoreControlLogTest, ADamagedLogIsRefusedAndLeftAsItWas) {
    std::string bytes = file_text(control_path_);
    bytes[bytes.size() / 2] = static_cast<char>(bytes[bytes.size() / 2] ^ 0x01);
    write_text(control_path_, bytes);
    EXPECT_EQ(open().status, ControlLogOpenStatus::NotRecovered);
    EXPECT_EQ(file_text(control_path_), bytes);
}

TEST_F(StoreControlLogTest, ATornLastAppendIsRepaired) {
    const std::string whole = file_text(control_path_);
    write_text(control_path_, whole + whole.substr(0, 40));
    const StoreControlLog log = open();
    ASSERT_EQ(log.status, ControlLogOpenStatus::Ok);
    EXPECT_EQ(log.sink->recovered_torn_tail_bytes(), 40u);
}

TEST_F(StoreControlLogTest, AnotherKeyIdOrAnotherStoresLogIsRefusedAndLeftAsItWas) {
    const std::string own = file_text(control_path_);
    EXPECT_EQ(open(kOtherKeyId).status, ControlLogOpenStatus::NotRecovered);
    EXPECT_EQ(file_text(control_path_), own);

    // The same key id, other key bytes: the log and tip of a store that was made on its own.
    KeyRing foreign(kek_);
    WrappedKeyRecord record{};
    const std::vector<std::byte> key(32, std::byte{0x77});
    ASSERT_EQ(foreign.add_key(kKeyId, key, record), KeyRingAddStatus::Ok);
    remove("");
    remove(".cp.tip");
    {
        ControlPlaneLogSink control(control_path_, foreign, kKeyId);
        SymbolRegistry registry;
        ASSERT_TRUE(registry.refresh_from_exchange_info(control, exchange_info({"ETHUSDT"}, kCreatedMs)));
    }
    const std::string theirs = file_text(control_path_);
    EXPECT_EQ(open().status, ControlLogOpenStatus::NotRecovered);
    EXPECT_EQ(file_text(control_path_), theirs);
}

TEST_F(StoreControlLogTest, ASecondWriterIsRefusedWhileTheFirstHoldsTheLog) {
    {
        const StoreControlLog first = open();
        ASSERT_TRUE(first.sink);
        EXPECT_EQ(open().status, ControlLogOpenStatus::Unavailable);
        SymbolRegistry registry;
        EXPECT_TRUE(registry.refresh_from_exchange_info(*first.sink, exchange_info({"BTCUSDT"}, kRefreshMs))) << "the first is unharmed";
    }
    EXPECT_EQ(open().status, ControlLogOpenStatus::Ok);
}

TEST_F(StoreControlLogTest, AnAuditLogNamedControlDotLogIsNotTakenForTheControlLog) {
    const std::string audit_path = dir_.file("odd/control.log");
    ASSERT_TRUE(fs::create_directory(dir_.path / "odd"));
    { DurableAuditSink audit(audit_path, *keys_, kKeyId); }
    EXPECT_EQ(open_store_control_log(audit_path, *keys_, kKeyId).status, ControlLogOpenStatus::NoFrame) << "an audit log without orders";
    {
        DurableAuditSink audit(audit_path, *keys_, kKeyId);
        AuditRecord record{};
        record.set_client_order_id("HY-1790000065000-1-0A0A");
        record.event_type = AuditEventType::OrderIntentCreated;
        record.resulting_state = OrderState::Intent;
        ASSERT_TRUE(audit.append_durable(record, kSentMs).acked());
    }
    const std::string bytes = file_text(audit_path);
    EXPECT_EQ(open_store_control_log(audit_path, *keys_, kKeyId).status, ControlLogOpenStatus::NotRecovered);
    EXPECT_EQ(file_text(audit_path), bytes);
}

// --- the harness ---------------------------------------------------------------------------------------------------------------------

// The code of a file without comments, literals and white space, so that a reformatted line still matches.
std::string squashed(std::string text) {
    std::erase_if(text, [](unsigned char c) { return std::isspace(c) != 0; });
    return text;
}

// A textual guard, like the other source guards of this repo: the refresh runs behind the network calls, so no offline run reaches it.
class StoreControlLogWiring : public ::testing::Test {
protected:
    std::string code;

    void SetUp() override {
        const std::string raw = file_text((fs::path(HY_NATIVE_SOURCE_DIR) / "src" / "live_submit_preflight_harness.cpp").string());
        ASSERT_FALSE(raw.empty());
        code = squashed(test_helpers::code_only(raw));
    }

    std::size_t position_of_the_only(std::string_view source) const {
        const std::string text = squashed(std::string(source));
        const std::size_t at = code.find(text);
        EXPECT_NE(at, std::string::npos) << "not found: " << source;
        EXPECT_TRUE(at == std::string::npos || code.find(text, at + 1) == std::string::npos) << "more than one: " << source;
        return at;
    }
};

TEST_F(StoreControlLogWiring, TheHarnessOpensTheStoresLogBeforeAnythingCanBeSignedAndJournalsToIt) {
    const std::size_t opened = position_of_the_only(
        "control_log = open_store_control_log(persistent_options->store.log, *store.keys, persistent_options->store.audit_key_id);"
        "if (!control_log.sink) {");
    const std::size_t condition = position_of_the_only("if (scope_run || cancel_only || production_reset) {");
    const std::size_t credentials = position_of_the_only("loader.load(credentials_file, allowlist)");
    const std::size_t chosen = position_of_the_only(
        "DurableControlPlaneSink& cp_sink = control_log.sink ? static_cast<DurableControlPlaneSink&>(*control_log.sink) : unrecorded_control_plane;");
    const std::size_t refreshed = position_of_the_only("if (!registry.refresh_from_exchange_info(cp_sink, parsed, &refresh_refusal)) {");
    const std::size_t bound = position_of_the_only("if (!bind_recorded_symbol_names(registry, *control_log.sink)) {");
    EXPECT_LT(opened, bound);
    EXPECT_LT(bound, credentials) << "a log that cannot say what an id means stops the run before a key is loaded";
    const std::size_t first_signed_request = position_of_the_only("fetch_exchange_account_uid(client, exchange_uid)");
    EXPECT_LT(condition, opened);
    EXPECT_LT(opened, credentials) << "no key is loaded yet when the log is judged";
    EXPECT_LT(credentials, chosen);
    EXPECT_LT(chosen, refreshed);
    EXPECT_LT(refreshed, first_signed_request) << "a snapshot that was not acknowledged stops the run before a signed request";
}

// What stands behind the network calls of the 429/418 freeze; the part before them is run by RateFreezeRestart* (test_rate_freeze_restart.cmake).
TEST_F(StoreControlLogWiring, TheRecordedFreezeIsRestoredBeforeTheFirstSignedRequest) {
    const std::size_t opened = position_of_the_only("control_log = open_store_control_log(");
    const std::size_t restored = position_of_the_only(
        "durable_freeze.emplace(rest_freeze, *control_log.sink);"
        "recorded_freeze = durable_freeze->restore();"
        "if (!pass_recorded_freeze(recorded_freeze, *durable_freeze, rest_freeze, cancel_only, persistent_options->duration_seconds)) return 1;");
    const std::size_t credentials = position_of_the_only("loader.load(credentials_file, allowlist)");
    const std::size_t client = position_of_the_only("BinancePrivateRestClient client(binding, std::move(creds), rest_freeze, &rate_limiter);");
    const std::size_t judged = position_of_the_only(
        "if (!sync_clock()) return 1;"
        "if (recorded_freeze == RateFreezeRestore::NeedsExchangeTime) {"
        "recorded_freeze = durable_freeze->restore(client.clock_publisher());"
        "if (recorded_freeze == RateFreezeRestore::NeedsExchangeTime) {");
    const std::size_t waited = position_of_the_only(
        "return 1;}"
        "if (!pass_recorded_freeze(recorded_freeze, *durable_freeze, rest_freeze, cancel_only, persistent_options->duration_seconds)) return 1;"
        "if (recorded_freeze == RateFreezeRestore::Frozen && !sync_clock()) return 1;");
    const std::size_t first_signed_request = position_of_the_only("fetch_exchange_account_uid(client, exchange_uid)");
    EXPECT_LT(opened, restored);
    EXPECT_LT(restored, credentials);
    EXPECT_LT(credentials, client);
    EXPECT_LT(client, judged);
    EXPECT_LT(judged, waited);
    EXPECT_LT(waited, first_signed_request);
}

// Every step of a run that can be answered 429/418 is followed by the write, on the thread that sent it.
TEST_F(StoreControlLogWiring, AFreezeIsWrittenAfterEveryStepThatCanMeetOne) {
    const std::size_t kept = position_of_the_only(
        "RateFreezeKeeper freeze_keeper(durable_freeze ? &*durable_freeze : nullptr, client.clock_publisher(), cancel_only);");
    EXPECT_LT(kept, position_of_the_only("fetch_exchange_account_uid(client, exchange_uid)")) << "its destructor writes on every way out after this";
    position_of_the_only("~RateFreezeKeeper() { (void)save(); }");

    // --cancel-only
    position_of_the_only("pipeline->reconcile_tick(reconcile_now, wall); if (!freeze_keeper.save() && freeze_keeper.may_end_after_failure()) break;");
    position_of_the_only("(void)freeze_keeper.save(); pipeline->supervisor().shutdown();");
    position_of_the_only("*alias, rules, reconcile_wall_now_ms(), {}); const bool freeze_kept = freeze_keeper.save();");
    // --owner-reset (run_owner_reset; a drill has no log and its keeper does nothing)
    position_of_the_only("client, kill_switch, freeze_keeper);");
    position_of_the_only("pipeline.reconcile_tick(reconcile_now, wall); if (!freeze_keeper.save() && freeze_keeper.may_end_after_failure()) break;");
    position_of_the_only("return freeze_keeper.save() ? exit_code : 2;");
    // --scope-run
    position_of_the_only("(void)freeze_keeper.save(); private_pipeline->reconcile_tick(reconcile_now, wall_now_ms);"
                         "if (!freeze_keeper.save() && freeze_keeper.may_end_after_failure()) {");
    position_of_the_only("(void)freeze_keeper.save(); ++poll_ticks;");
    position_of_the_only("if (!freeze_keeper.save()) exit_code = 2;");
}

}  // namespace
