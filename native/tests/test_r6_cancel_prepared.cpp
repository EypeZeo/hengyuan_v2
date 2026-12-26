// SPDX-License-Identifier: proprietary
// hy_r6_prepare_drill --cancel-prepared, run as the real binary over a store that holds working orders. The store is written the way a
// --scope-run leaves one (a scope install, scoped preparations, a NeverSent closure), and reopened the way --cancel-only opens it.
// The refusals that need no working order are in test_r6_prepared_drill.cmake.

#include <hengyuan/durable_audit_export.hpp>
#include <hengyuan/spot_cancel_control.hpp>
#include <hengyuan/store_binding_writer.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#ifndef _WIN32
#include <sys/wait.h>
#endif

#ifndef HY_R6_DRILL_EXE
#error "HY_R6_DRILL_EXE must name the hy_r6_prepare_drill binary (see native/CMakeLists.txt)"
#endif

namespace fs = std::filesystem;

namespace {

using namespace hy;

constexpr std::uint64_t kUid = 71;
constexpr std::uint64_t kSerial = 41;

bool write_new_file(const fs::path& path, std::span<const std::byte> bytes) {
    ExclusiveOutputFile file;
    return file.create(path.string()) == ExclusiveOutputFile::OpenStatus::Ok &&
           file.write({reinterpret_cast<const char*>(bytes.data()), bytes.size()}) && file.commit();
}

AuditRecord order_record(const char* coid, AuditEventType event, OrderState state) {
    AuditRecord rec{};
    rec.timestamp_ms = 1000;
    rec.event_type = event;
    rec.mode = ExecutionMode::Live;
    rec.set_client_order_id(coid);
    rec.price_ticks = 100;
    rec.qty_ticks = 10;
    rec.resulting_state = state;
    return rec;
}

bool append_accepted_order(DurableAuditSink& sink, const char* coid, std::int64_t exchange_order_id) {
    auto prepared = order_record(coid, AuditEventType::OrderSubmitted, OrderState::Submitting);
    trade_scope_audit::tag_prepared(prepared, kSerial, 8);  // the balance scale: a notional of 100 * 10, inside the grant
    auto accepted = order_record(coid, AuditEventType::OrderAccepted, OrderState::Accepted);
    accepted.exchange_order_id = exchange_order_id;
    return sink.append_durable(order_record(coid, AuditEventType::OrderIntentCreated, OrderState::Intent), 1000).acked() &&
           sink.append_durable(prepared, 1001).acked() && sink.append_durable(accepted, 1002).acked();
}

class R6CancelPreparedDrill : public ::testing::Test {
protected:
    fs::path dir_;
    spot_cancel_control::StoreFiles files_;

    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("hy_r6_cancel_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        ASSERT_TRUE(fs::create_directory(dir_));
        files_ = {(dir_ / "audit.log").string(), 1, (dir_ / "operator.kek").string(), (dir_ / "audit.keys").string()};

        std::array<std::byte, kKekSize> kek{};
        kek.fill(std::byte{0x5a});
        std::array<std::byte, 32> key{};
        key.fill(std::byte{0x33});
        KeyRing keys(kek);
        WrappedKeyRecord record{};
        ASSERT_EQ(keys.add_key(1, key, record), KeyRingAddStatus::Ok);
        const auto encoded = encode_audit_key_file(std::span(&record, 1));
        ASSERT_TRUE(write_new_file(files_.kek, kek));
        ASSERT_TRUE(write_new_file(files_.wrapped_keys, encoded));
        write_orders(keys);
    }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    // HY-OPEN is Accepted, HY-PART is PartialFill, HY-NOTSENT was closed as never sent.
    void write_orders(KeyRing& keys) {
        DurableAuditSink sink(files_.log, keys, 1, kMaxIntentOrphans, AuditSinkOpenMode::Trading, NeverSentWrites::Enabled);
        ASSERT_EQ(ensure_store_binding(sink, files_.log, keys, StoreEnvironment::Testnet, kUid, 900),
                  EnsureBindingStatus::BoundNew);

        TradeScopeGrant grant{};
        grant.binding.store = {StoreEnvironment::Testnet, kUid, sink.store_uuid_lo(), sink.store_uuid_hi()};
        grant.binding.activation[0] = std::byte{1};
        grant.binding.scope_epoch.value = 9;
        grant.binding.policy_version = 3;
        grant.binding.strategy_version[0] = std::byte{2};
        grant.binding.key_id = 1;
        grant.serial = kSerial;
        grant.issued_at_ms = 500;
        grant.not_after_ms = 50'000;
        constexpr std::string_view kSymbol = "BTCUSDT";
        std::copy(kSymbol.begin(), kSymbol.end(), grant.symbol.begin());
        grant.sides = TradeScopeSides::Both;
        grant.limits = {1'000'000'000, 2'000'000'000, 2'000'000'000, 100};
        ASSERT_TRUE(sink.append_trade_scope_install(grant, 0, 900).acked());

        const auto intent = order_record("HY-NOTSENT", AuditEventType::OrderIntentCreated, OrderState::Intent);
        ASSERT_TRUE(sink.append_durable(intent, 1000).acked());
        ASSERT_EQ(sink.append_never_sent(never_sent::class_a_target_of(intent),
                                         never_sent::class_a_closure_of(intent, never_sent::Reason::TradeScopeRefused, 1001),
                                         1001).status,
                  NeverSentAppendStatus::Appended);

        ASSERT_TRUE(append_accepted_order(sink, "HY-OPEN", 555));
        ASSERT_TRUE(append_accepted_order(sink, "HY-PART", 556));
        auto partial = order_record("HY-PART", AuditEventType::OrderReconciled, OrderState::PartialFill);
        partial.exchange_order_id = 556;
        partial.filled_qty_ticks = 4;
        partial.avg_fill_price_ticks = 100;
        ASSERT_TRUE(sink.append_durable(partial, 1003).acked());
    }

    // The exit code of the tool; its stdout goes to <dir>/stdout.txt.
    int run_tool(std::string_view uid, std::string_view coid, std::string_view scales) const {
        std::string command = "\"" HY_R6_DRILL_EXE "\" --cancel-prepared \"" + dir_.string() + "\" --uid ";
        command.append(uid).append(" --coid ").append(coid).append(" --scales ").append(scales);
        command.append(" > \"").append((dir_ / "stdout.txt").string()).append("\"");
#ifdef _WIN32
        // cmd.exe strips one outer pair of quotes.
        command = "\"" + command + "\"";
        return std::system(command.c_str());
#else
        const int status = std::system(command.c_str());
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
    }

    std::string tool_output() const {
        std::ifstream in(dir_ / "stdout.txt", std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    std::uintmax_t log_size() const { return fs::file_size(files_.log); }

    static const OrderRecoveryCheckpoint* find(const DurableAuditSink& sink, std::string_view coid) {
        for (const auto& cp : sink.recovered_checkpoints()) {
            if (cp.client_order_id.view() == coid) return &cp;
        }
        return nullptr;
    }

    // What --cancel-only finds: a CancelRequested order whose pending cancel carries the printed alias and the given scales.
    void expect_pending(std::string_view coid, std::int64_t exchange_order_id) const {
        const auto output = tool_output();
        const auto store = spot_cancel_control::open_existing_store(files_, StoreEnvironment::Testnet);
        ASSERT_TRUE(store.sink);
        ASSERT_EQ(store.sink->recovery_status(), RecoveryScanStatus::Recovered);
        const auto* cp = find(*store.sink, coid);
        ASSERT_NE(cp, nullptr);
        EXPECT_EQ(cp->resulting_state, OrderState::CancelRequested);
        EXPECT_EQ(cp->exchange_order_id, exchange_order_id);
        ASSERT_TRUE(cp->pending_cancel.present());
        const auto alias = cp->pending_cancel.alias.view();
        EXPECT_EQ(alias.size(), 36u);
        EXPECT_EQ(alias.substr(0, 4), "HYC-");
        EXPECT_EQ(alias.substr(4).find_first_not_of("0123456789abcdef"), std::string_view::npos);
        EXPECT_STREQ(cp->pending_cancel.symbol, "BTCUSDT");
        EXPECT_EQ(cp->pending_cancel.price_scale, 8);
        EXPECT_EQ(cp->pending_cancel.qty_scale, 5);
        EXPECT_EQ(cp->pending_cancel.quote_scale, 7);
        EXPECT_NE(output.find("coid=" + std::string(coid)), std::string::npos) << output;
        EXPECT_NE(output.find("orderId=" + std::to_string(exchange_order_id)), std::string::npos) << output;
        EXPECT_NE(output.find("alias=" + std::string(alias)), std::string::npos) << output;
    }
};

TEST_F(R6CancelPreparedDrill, RecordsAPendingCancelOnceForAWorkingOrder) {
    ASSERT_EQ(run_tool("71", "HY-OPEN", "8 5 7"), 0);
    expect_pending("HY-OPEN", 555);

    const auto size = log_size();
    EXPECT_EQ(run_tool("71", "HY-OPEN", "8 5 7"), 1) << "a cancel is already pending";
    EXPECT_EQ(log_size(), size);

    // A partly filled order is working too.
    ASSERT_EQ(run_tool("71", "HY-PART", "8 5 7"), 0);
    expect_pending("HY-PART", 556);

    // The state is one the resend writer accepts.
    const auto store = spot_cancel_control::open_existing_store(files_, StoreEnvironment::Testnet);
    ASSERT_TRUE(store.sink);
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    EXPECT_TRUE(store.sink->append_cancel_resend("HY-OPEN", now_ms).acked());
}

TEST_F(R6CancelPreparedDrill, ARefusedRunAppendsNothing) {
    const auto size = log_size();
    EXPECT_EQ(run_tool("72", "HY-OPEN", "8 5 7"), 1) << "another account";
    EXPECT_EQ(run_tool("71", "HY-NOTSENT", "8 5 7"), 1) << "closed as never sent";
    EXPECT_EQ(run_tool("71", "HY-UNKNOWN", "8 5 7"), 1);
    EXPECT_EQ(run_tool("71", "HY-OPEN", "8 5 19"), 2) << "a scale above 18";
    EXPECT_EQ(log_size(), size);

    const auto store = spot_cancel_control::open_existing_store(files_, StoreEnvironment::Testnet);
    ASSERT_TRUE(store.sink);
    const auto* cp = find(*store.sink, "HY-OPEN");
    ASSERT_NE(cp, nullptr);
    EXPECT_EQ(cp->resulting_state, OrderState::Accepted);
    EXPECT_FALSE(cp->pending_cancel.present());
}

}  // namespace
