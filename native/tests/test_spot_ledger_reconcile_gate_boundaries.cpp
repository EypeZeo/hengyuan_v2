// SPDX-License-Identifier: proprietary
// LEDGER-01 mutation sweep (docs/MUTATION_SWEEP.md): the transitions of SpotLedgerReconcileGate that the scenario tests do not reach -- an opening snapshot
// that becomes readable after the first look, an unhealthy ledger that recovers, an opening that is read once and kept, a snapshot stamped at the very
// instant the ledger changed, and the exact edge of the bound on a lag.
#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/spot_ledger_order_side.hpp>
#include <hengyuan/spot_ledger_reconcile_gate.hpp>
#include <hengyuan/spot_ledger_reconciler.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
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

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

// One buy fill: +1 BTC, -100 USDT, -100 ticks of BNB commission.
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

hy::AccountSnapshot snapshot(std::int64_t stamp_ms, std::int64_t usdt, std::int64_t btc, std::int64_t bnb_free) {
    std::vector<hy::AssetBalanceInput> assets{{"USDT", usdt}, {"BNB", bnb_free, 5}};
    if (btc != 0) assets.push_back({"BTC", btc});
    hy::AccountSnapshot out{};
    EXPECT_EQ(hy::make_account_snapshot(stamp_ms, true, assets, out), hy::AccountSnapshotError::None);
    return out;
}

hy::AccountSnapshot opening() { return snapshot(1'000, 10'000 * kOne, 0, kOne); }
hy::AccountSnapshot after_fills(std::int64_t stamp_ms, int fills) {
    return snapshot(stamp_ms, 10'000 * kOne - 100 * kOne * fills, kOne * fills, kOne - 100 * fills);
}
std::int64_t seen_before(const hy::AccountSnapshot& s) { return s.timestamp_ms() - 1; }

hy::OrderSideSource order_source_of(const hy::OrderSideEvidence& evidence) {
    return hy::OrderSideSource{&evidence, +[](const void* context, hy::OrderSideEvidence& out) noexcept {
                                   out = *static_cast<const hy::OrderSideEvidence*>(context);
                                   return true;
                               }};
}

class GateBoundariesTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-gate-bounds-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
        std::error_code stale;
        std::filesystem::remove_all(directory_, stale);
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
    std::unique_ptr<hy::DurableSpotLedgerStore> make_store(bool with_opening = true) const {
        auto store = std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{audit_path(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, *keys_);
        EXPECT_TRUE(store->recover());
        if (with_opening) {
            EXPECT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
        }
        return store;
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
};

TEST_F(GateBoundariesTest, AnOpeningThatBecomesReadableClearsTheBlockItCaused) {
    auto store = make_store(false);
    hy::SpotLedgerReconcileGate gate;
    EXPECT_TRUE(gate.update(*store, nullptr, true, 0));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::OpeningUnreadable);
    EXPECT_FALSE(gate.update(*store, nullptr, true, 1)) << "still nothing to read";
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::OpeningUnreadable);

    ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    EXPECT_TRUE(gate.update(*store, nullptr, true, 2));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Unverified);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::NotYetCompared);
    EXPECT_TRUE(gate.blocks_risk_increase());
}

TEST_F(GateBoundariesTest, AnUnhealthyLedgerThatRecoversStaysBlockedForItsOwnReasonUntilASnapshotIsCompared) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    EXPECT_TRUE(gate.update(*store, nullptr, false, 0));
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::LedgerUnhealthy);
    EXPECT_FALSE(gate.update(*store, nullptr, true, 1));  // healthy again, the opening is read on this pass, no snapshot yet
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::LedgerUnhealthy);

    const auto baseline = opening();
    EXPECT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
}

TEST_F(GateBoundariesTest, TheOpeningIsReadOnceAndKept) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    ASSERT_EQ(gate.state(), hy::ReconcileGateState::Verified);

    std::error_code ec;
    ASSERT_TRUE(std::filesystem::remove(hy::DurableSpotLedgerStore::opening_path(audit_path()), ec));
    EXPECT_FALSE(gate.update(*store, nullptr, true, 10'000));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::None);
}

TEST_F(GateBoundariesTest, ASnapshotStampedAtTheInstantTheLedgerChangedIsDeferredAndCounted) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);

    const auto same_instant = after_fills(2'000, 1);
    EXPECT_FALSE(gate.update(*store, &same_instant, true, 2'000));  // the ledger changed at 2000; the snapshot was requested at 2000
    EXPECT_EQ(gate.deferrals(), 1u);
    EXPECT_EQ(gate.comparisons(), 1u);

    EXPECT_FALSE(gate.update(*store, &same_instant, true, 2'001));  // the same snapshot again is not counted again
    EXPECT_EQ(gate.deferrals(), 1u);

    const auto later = after_fills(2'002, 1);
    EXPECT_FALSE(gate.update(*store, &later, true, 2'002));
    EXPECT_EQ(gate.deferrals(), 1u) << "the ledger changed at 2000, this one was requested after it: compared, not deferred";
    EXPECT_EQ(gate.comparisons(), 2u);
}

TEST_F(GateBoundariesTest, ABaselineComparedAfterADifferenceForgetsTheDifference) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));

    const auto deposit = snapshot(2'000, 10'500 * kOne, 0, kOne);  // a deposit: the ledger has no event for it
    ASSERT_TRUE(gate.update(*store, &deposit, true, seen_before(deposit)));
    ASSERT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    ASSERT_GT(gate.last_differences(), 0u);
    ASSERT_STRNE(gate.first_subject(), "");

    EXPECT_TRUE(gate.update(*store, &baseline, true, 3'000));  // the exchange shows the baseline again
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
    EXPECT_EQ(gate.last_differences(), 0u);
    EXPECT_EQ(gate.first_subject()[0], '\0');
}

TEST_F(GateBoundariesTest, AConsistentComparisonAfterADifferenceClearsTheFirstDifferenceButNotItsKind) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    ASSERT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::Applied);

    const auto missing = after_fills(3'000, 1);  // the second fill never reached the balances
    ASSERT_TRUE(gate.update(*store, &missing, true, seen_before(missing)));
    ASSERT_EQ(gate.reason(), hy::ReconcileGateReason::BalanceMismatch);
    const auto kind = gate.first_kind();
    ASSERT_STRNE(gate.first_subject(), "");
    ASSERT_NE(gate.first_expected(), gate.first_actual());

    const auto caught_up = after_fills(4'000, 2);
    EXPECT_TRUE(gate.update(*store, &caught_up, true, seen_before(caught_up)));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
    EXPECT_EQ(gate.last_differences(), 0u);
    EXPECT_STREQ(gate.first_subject(), "");
    EXPECT_EQ(gate.first_expected(), 0);
    EXPECT_EQ(gate.first_actual(), 0);
    EXPECT_EQ(gate.first_kind(), kind);  // not touched when there is nothing to remember
}

TEST_F(GateBoundariesTest, TheKindOfTheFirstDifferenceSurvivesAConsistentComparison) {
    auto store = make_store();
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    hy::SpotLedgerReconcileGate gate;
    const auto not_newer = opening();  // the ledger holds a fill, the snapshot is not newer than the opening one: it cannot be compared with it
    ASSERT_TRUE(gate.update(*store, &not_newer, true, 5'000));
    ASSERT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    ASSERT_EQ(gate.first_kind(), hy::LedgerDiscrepancyKind::SnapshotNotNewer);

    const auto caught_up = after_fills(6'000, 1);
    EXPECT_TRUE(gate.update(*store, &caught_up, true, 6'000 - 1));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
    EXPECT_EQ(gate.first_kind(), hy::LedgerDiscrepancyKind::SnapshotNotNewer) << "nothing to remember from a consistent comparison";
}

TEST_F(GateBoundariesTest, ALagIsStillALagAtTheBoundOnANewSnapshotAndAFillNeverDeliveredPastIt) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    hy::OrderSideEvidence evidence{};
    evidence.count = 1;
    std::strncpy(evidence.orders[0].base, "BTC", sizeof(evidence.orders[0].base) - 1);
    std::strncpy(evidence.orders[0].quote, "USDT", sizeof(evidence.orders[0].quote) - 1);
    evidence.orders[0].side = hy::OrderSide::Buy;
    evidence.orders[0].exchange_filled_ticks = kOne;
    evidence.orders[0].ledger_filled_ticks = 0;
    evidence.complete = true;
    const auto source = order_source_of(evidence);
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline), hy::InFlightBoundsSource{}, source));

    const auto first = after_fills(2'000, 1);
    const std::int64_t began = seen_before(first);
    ASSERT_TRUE(gate.update(*store, &first, true, began, hy::InFlightBoundsSource{}, source));
    ASSERT_EQ(gate.reason(), hy::ReconcileGateReason::LedgerBehindOrders);

    // a snapshot fetched later, compared exactly at the bound: the episode began at `began`, so this is still the lag
    const auto second = after_fills(3'000, 1);
    EXPECT_FALSE(gate.update(*store, &second, true, began + hy::kReconcileMaxDeferMs, hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::LedgerBehindOrders);

    const auto third = after_fills(4'000, 1);
    EXPECT_TRUE(gate.update(*store, &third, true, began + hy::kReconcileMaxDeferMs + 1, hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::FillNotDelivered);
}

}  // namespace
