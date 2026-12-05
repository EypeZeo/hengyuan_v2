// SPDX-License-Identifier: proprietary
// LEDGER-01: the startup rotation decision (spot_ledger_startup_rotation.hpp). What these tests pin: nothing happens while capacity is not short,
// the epoch rotates at 3/4 of the order or event bound, the orders the fill context still tracks keep their progress and every other order is
// fenced, an order with no exchange id yet defers the rotation instead of guessing, and a due rotation that cannot be done is a failure.
#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/order_fill_context.hpp>
#include <hengyuan/spot_ledger_startup_rotation.hpp>
#include <hengyuan/startup_recovery.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

constexpr std::int64_t kOne = 100'000'000;
constexpr std::int64_t kNow = 1'800'000'000'000;

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

hy::CanonicalSpotExecution fill(std::int64_t order_id, std::int64_t trade_id, std::int64_t fills_so_far = 1) {
    hy::CanonicalSpotExecution e{};
    e.event_time_ms = 1'700'000'000'000 + trade_id;
    e.trade_id = trade_id;
    e.exchange_order_id = order_id;
    e.side = hy::OrderSide::Buy;
    e.price_scale = 2;
    e.qty_scale = 3;
    e.quote_scale = 4;
    e.commission_scale = 8;
    e.last_price_ticks = 10'000;
    e.last_fill_qty_ticks = 1'000;
    e.cumulative_filled_qty_ticks = 1'000 * fills_so_far;
    e.last_quote_qty_ticks = 1'000'000;
    e.cumulative_quote_qty_ticks = 1'000'000 * fills_so_far;
    e.commission_ticks = 100;
    e.client_order_id = hy::make_client_order_id(1'700'000'000'000, static_cast<std::uint32_t>(order_id % 60'000), 0);
    std::memcpy(e.symbol, "BTCUSDT", 8);
    std::memcpy(e.base_asset, "BTC", 4);
    std::memcpy(e.quote_asset, "USDT", 5);
    std::memcpy(e.commission_asset, "BNB", 4);
    return e;
}

hy::AccountSnapshot opening() {
    hy::AccountSnapshot out{};
    const std::vector<hy::AssetBalanceInput> assets{{"USDT", 10'000 * kOne}, {"BNB", kOne, 5}};
    EXPECT_EQ(hy::make_account_snapshot(1'000, true, assets, out), hy::AccountSnapshotError::None);
    return out;
}

class StartupRotationTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-startrot-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
        std::filesystem::create_directories(directory_);
        std::array<std::byte, hy::kKekSize> kek{};
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x20 + i);
        keys_ = std::make_unique<hy::KeyRing>(kek);
        std::array<std::byte, hy::kKeyBlockSize> key{};
        for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(0x41 + i);
        hy::WrappedKeyRecord wrapped{};
        ASSERT_EQ(keys_->add_key(1, key, wrapped), hy::KeyRingAddStatus::Ok);
    }
    void TearDown() override {
        keys_.reset();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }
    std::string audit_path() const { return (directory_ / "audit.log").string(); }
    std::unique_ptr<hy::DurableSpotLedgerStore> make_store() const {
        return std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{audit_path(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, *keys_);
    }
    std::string seed_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::seed_path(audit_path(), epoch); }

    // A recovered store with an opening snapshot and `orders` single-fill orders, ids 9001...
    std::unique_ptr<hy::DurableSpotLedgerStore> store_with_orders(int orders) {
        auto store = make_store();
        EXPECT_TRUE(store->recover());
        EXPECT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
        for (int i = 1; i <= orders; ++i) {
            EXPECT_EQ(store->append_execution(fill(9000 + i, i)), hy::LedgerAppendResult::Applied);
        }
        return store;
    }

    // The fill context as startup recovery leaves it: the order is tracked, and its exchange id is what recovery seeded (0 = not known).
    static void track(hy::OrderFillContext& context, std::int64_t order_id, std::int64_t exchange_id) {
        const auto coid = fill(order_id, 1).client_order_id;
        ASSERT_TRUE(context.track(coid.view(), 0, hy::OrderSide::Buy, 2, 3, 4));
        ASSERT_TRUE(context.seed_shadow(coid.view(), hy::DurableShadow{}, exchange_id));
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
};

TEST_F(StartupRotationTest, TheThresholdsAreThreeQuartersOfTheBounds) {
    EXPECT_EQ(hy::kLedgerRotationOrderThreshold, 48u);
    EXPECT_EQ(hy::kLedgerRotationEventThreshold, 3072u);
}

TEST_F(StartupRotationTest, NothingHappensWhileCapacityIsNotShort) {
    auto store = store_with_orders(static_cast<int>(hy::kLedgerRotationOrderThreshold) - 1);
    hy::OrderFillContext context;
    const auto report = hy::rotate_spot_ledger_at_startup(*store, context, kNow, true);
    EXPECT_EQ(report.outcome, hy::StartupRotationOutcome::NotDue);
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_FALSE(std::filesystem::exists(seed_file(1)));
    EXPECT_EQ(report.orders_before, hy::kLedgerRotationOrderThreshold - 1);
}

TEST_F(StartupRotationTest, AtTheOrderThresholdTheTrackedOrdersKeepTheirProgressAndEveryOtherOrderIsFenced) {
    auto store = store_with_orders(static_cast<int>(hy::kLedgerRotationOrderThreshold));
    hy::OrderFillContext context;
    track(context, 9001, 9001);
    track(context, 9002, 9002);
    const auto report = hy::rotate_spot_ledger_at_startup(*store, context, kNow, true);
    ASSERT_EQ(report.outcome, hy::StartupRotationOutcome::Rotated);
    EXPECT_EQ(report.result, hy::RotationResult::Rotated);
    EXPECT_EQ(report.live_orders, 2u);
    EXPECT_EQ(report.epoch_after, 1u);
    EXPECT_EQ(store->epoch(), 1u);
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_EQ(store->projection().order_count(), 2u);
    EXPECT_EQ(store->projection().fence_count(), hy::kLedgerRotationOrderThreshold - 2);
    EXPECT_EQ(report.fences_after, hy::kLedgerRotationOrderThreshold - 2);
    EXPECT_FALSE(store->projection().is_fenced(9001));
    EXPECT_TRUE(store->projection().is_fenced(9003));
    // The tracked order goes on from where it was; a retired one is refused.
    EXPECT_EQ(store->append_execution(fill(9001, 1000, 2)), hy::LedgerAppendResult::Applied);
    EXPECT_EQ(store->append_execution(fill(9003, 1001, 2)), hy::LedgerAppendResult::Rejected);
}

TEST_F(StartupRotationTest, AtTheEventThresholdTheEpochRotatesToo) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    for (std::size_t i = 1; i <= hy::kLedgerRotationEventThreshold; ++i) {
        ASSERT_EQ(store->append_execution(fill(9001, static_cast<std::int64_t>(i), static_cast<std::int64_t>(i))),
                  hy::LedgerAppendResult::Applied);
    }
    ASSERT_EQ(store->projection().order_count(), 1u) << "one order: only the event bound is short";
    hy::OrderFillContext context;
    track(context, 9001, 9001);
    const auto report = hy::rotate_spot_ledger_at_startup(*store, context, kNow, true);
    ASSERT_EQ(report.outcome, hy::StartupRotationOutcome::Rotated);
    EXPECT_EQ(store->epoch(), 1u);
    EXPECT_EQ(store->projection().event_count(), 0u) << "the new epoch starts with room again";
    EXPECT_EQ(store->projection().order_count(), 1u);
    EXPECT_EQ(store->append_execution(fill(9001, 5000, static_cast<std::int64_t>(hy::kLedgerRotationEventThreshold) + 1)),
              hy::LedgerAppendResult::Applied);
}

TEST_F(StartupRotationTest, ATrackedOrderWithoutAnExchangeIdDefersTheRotationInsteadOfGuessing) {
    auto store = store_with_orders(static_cast<int>(hy::kLedgerRotationOrderThreshold));
    hy::OrderFillContext context;
    track(context, 9001, 9001);
    track(context, 9002, 0);  // recovery could not say which exchange order this is
    const auto report = hy::rotate_spot_ledger_at_startup(*store, context, kNow, true);
    EXPECT_EQ(report.outcome, hy::StartupRotationOutcome::DeferredUnknownOrder);
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_FALSE(std::filesystem::exists(seed_file(1)));
    EXPECT_EQ(store->projection().fence_count(), 0u);
    EXPECT_EQ(store->append_execution(fill(9002, 1000, 2)), hy::LedgerAppendResult::Applied) << "nothing was fenced, so it still posts";
}

TEST_F(StartupRotationTest, ADueRotationThatCannotBeDoneIsAFailureNotASkip) {
    auto store = store_with_orders(static_cast<int>(hy::kLedgerRotationOrderThreshold));
    hy::OrderFillContext context;
    const auto report = hy::rotate_spot_ledger_at_startup(*store, context, 0, true);  // no usable clock
    EXPECT_EQ(report.outcome, hy::StartupRotationOutcome::Failed);
    EXPECT_EQ(report.result, hy::RotationResult::BadArguments);
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Ready);
    // With a clock it goes through: nothing was half done.
    EXPECT_EQ(hy::rotate_spot_ledger_at_startup(*store, context, kNow, true).outcome, hy::StartupRotationOutcome::Rotated);
}

TEST_F(StartupRotationTest, AFreshLedgerIsNotDue) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    hy::OrderFillContext context;
    EXPECT_EQ(hy::rotate_spot_ledger_at_startup(*store, context, kNow, true).outcome, hy::StartupRotationOutcome::NotDue);
}

TEST_F(StartupRotationTest, AnIncompleteRecoveryDefersTheRotationAndLeavesNoFence) {
    auto store = store_with_orders(static_cast<int>(hy::kLedgerRotationOrderThreshold));
    hy::OrderFillContext context;
    track(context, 9001, 9001);  // only the first recovered order made it into the table
    const auto report = hy::rotate_spot_ledger_at_startup(*store, context, kNow, false);
    EXPECT_EQ(report.outcome, hy::StartupRotationOutcome::DeferredRecoveryIncomplete);
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_FALSE(std::filesystem::exists(seed_file(1)));
    EXPECT_EQ(store->projection().fence_count(), 0u);
    // Not due: the recovery state does not matter, nothing is asked of it.
    auto small = hy::DurableSpotLedgerStore(hy::DurableSpotLedgerConfig{(directory_ / "small.log").string(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, *keys_);
    ASSERT_TRUE(small.recover());
    EXPECT_EQ(hy::rotate_spot_ledger_at_startup(small, context, kNow, false).outcome, hy::StartupRotationOutcome::NotDue);
}

// The whole chain, with the real apply_recovery(): the second recovered order has no trading rules, recovery stops there, and the ledger must neither
// rotate nor retire it. After the rules are in (a restart) the same two orders recover completely, the rotation goes through, and the second order's
// next valid fill posts.
TEST_F(StartupRotationTest, ARecoveredOrderWithoutRulesIsNotRetiredAndItsNextFillStillPostsAfterTheRestart) {
    auto store = store_with_orders(static_cast<int>(hy::kLedgerRotationOrderThreshold));
    auto checkpoint = [](std::int64_t order_id, std::uint32_t symbol_id) {
        hy::OrderRecoveryCheckpoint cp{};
        cp.client_order_id = fill(order_id, 1).client_order_id;
        cp.resulting_state = hy::OrderState::PartialFill;
        cp.intended_qty_ticks = 5'000;
        cp.filled_qty_ticks = 1'000;
        cp.symbol_id = symbol_id;
        cp.exchange_order_id = order_id;
        cp.side = hy::OrderSide::Buy;
        return cp;
    };
    const std::vector<hy::OrderRecoveryCheckpoint> checkpoints{checkpoint(9001, 0), checkpoint(9002, 1)};
    auto rules_for = [](bool second_known) {
        return [second_known](std::uint32_t symbol_id) {
            hy::SymbolRules rules{};
            std::memcpy(rules.symbol, symbol_id == 0 ? "BTCUSDT" : "ETHUSDT", 8);
            rules.price_scale = 2;
            rules.qty_scale = 3;
            rules.quote_scale = 4;
            rules.rules_version = (symbol_id == 0 || second_known) ? 1u : 0u;
            return rules;
        };
    };
    auto recover_into = [&](hy::OrderFillContext& context, bool second_known) {
        hy::InFlightRegistry in_flight;
        hy::ToReconcileRing to_reconcile;
        hy::PositionTruth truth;
        return hy::apply_recovery(checkpoints, in_flight, to_reconcile, truth, context, rules_for(second_known));
    };

    hy::OrderFillContext first_run;
    const auto partial = recover_into(first_run, false);
    ASSERT_FALSE(partial.ok());
    ASSERT_EQ(partial.applied, 1u);
    EXPECT_EQ(first_run.count(), 1u);
    const auto deferred = hy::rotate_spot_ledger_at_startup(*store, first_run, kNow, partial.ok());
    EXPECT_EQ(deferred.outcome, hy::StartupRotationOutcome::DeferredRecoveryIncomplete);
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_FALSE(store->projection().is_fenced(9002));

    // The restart, with the rules in: the same store, a fresh table.
    hy::OrderFillContext second_run;
    const auto complete = recover_into(second_run, true);
    ASSERT_TRUE(complete.ok());
    const auto rotated = hy::rotate_spot_ledger_at_startup(*store, second_run, kNow, complete.ok());
    ASSERT_EQ(rotated.outcome, hy::StartupRotationOutcome::Rotated);
    EXPECT_EQ(rotated.live_orders, 2u);
    EXPECT_FALSE(store->projection().is_fenced(9002));
    EXPECT_EQ(store->append_execution(fill(9002, 2000, 2)), hy::LedgerAppendResult::Applied);
}

// The harness is the only caller. The decision above is tested in isolation; this pins that the harness asks at the one safe point and does not go on
// when a due rotation failed. A textual guard, like the other source guards of this repo: it fails when the wiring is moved or dropped.
TEST(StartupRotationWiring, TheHarnessRotatesOncePerProcessAfterRecoveryAndStopsWhenADueRotationFails) {
    const std::filesystem::path path = std::filesystem::path(HY_NATIVE_SOURCE_DIR) / "src" / "live_submit_preflight_harness.cpp";
    std::ifstream in(path, std::ios::binary);
    ASSERT_TRUE(in.good()) << path.string();
    const std::string src{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const std::string call = "rotate_spot_ledger_at_startup(";
    const auto at = src.find(call);
    ASSERT_NE(at, std::string::npos);
    EXPECT_EQ(src.find(call, at + 1), std::string::npos) << "exactly one call site";
    const std::string before = src.substr(at > 600 ? at - 600 : 0, at > 600 ? 600 : at);
    const std::string after = src.substr(at, 900);
    EXPECT_NE(before.find("spot_ledger_opening_ready"), std::string::npos);
    EXPECT_NE(before.find("!spot_ledger_rotation_checked"), std::string::npos);
    EXPECT_NE(before.find("recovery_applied()"), std::string::npos) << "only after startup recovery handed the order table back";
    EXPECT_NE(after.find("recovery_result().ok()"), std::string::npos) << "and only when it registered every recovered order";
    EXPECT_NE(before.find("spot_ledger_rotation_checked = true"), std::string::npos) << "once per process, whatever the outcome";
    EXPECT_NE(after.find("StartupRotationOutcome::Failed"), std::string::npos);
    EXPECT_NE(after.find("exit_code = 2"), std::string::npos);
}

}  // namespace
