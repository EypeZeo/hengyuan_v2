// SPDX-License-Identifier: proprietary
// LEDGER-01: the ledger-versus-exchange balance gate (spot_ledger_reconcile_gate.hpp). What these tests pin: the gate starts closed, the baseline
// snapshot opens it, a consistent snapshot after fills keeps it open, any difference closes it, a later consistent snapshot opens it again while a
// difference that stays (a deposit) keeps it closed, nothing is compared twice for one snapshot, a snapshot is compared with orders in flight too, an unhealthy ledger
// closes it at once, one quantum of difference is tolerated and two are not, and the harness asks the gate before it lets an order out.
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
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <tuple>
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

// One buy fill: +1 BTC, -100 USDT, -100 ticks of BNB commission (the same figures as the other ledger tests).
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
// What the exchange shows after `fills` single fills of the figures above.
hy::AccountSnapshot after_fills(std::int64_t stamp_ms, int fills) {
    return snapshot(stamp_ms, 10'000 * kOne - 100 * kOne * fills, kOne * fills, kOne - 100 * fills);
}

// The clock reading handed to the gate with a snapshot: just before the snapshot's own stamp, i.e. the ledger changed before this snapshot was requested.
std::int64_t seen_before(const hy::AccountSnapshot& s) { return s.timestamp_ms() - 1; }

class ReconcileGateTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-gate-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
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
    std::unique_ptr<hy::DurableSpotLedgerStore> make_store(bool with_opening = true, const char* name = "audit.log") const {
        auto store = std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{(directory_ / name).string(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, *keys_);
        EXPECT_TRUE(store->recover());
        if (with_opening) {
            EXPECT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
        }
        return store;
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
};

TEST_F(ReconcileGateTest, ItStartsClosedAndStaysClosedUntilThereIsASnapshot) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    EXPECT_TRUE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Unverified);
    EXPECT_FALSE(gate.update(*store, nullptr, true, 0));
    EXPECT_TRUE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.comparisons(), 0u);
}

TEST_F(ReconcileGateTest, TheBaselineSnapshotWithAnEmptyLedgerOpensIt) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto current = opening();  // the very snapshot the baseline was taken from
    EXPECT_TRUE(gate.update(*store, &current, true, seen_before(current)));
    EXPECT_FALSE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::None);
}

TEST_F(ReconcileGateTest, ASnapshotThatMatchesTheLedgerKeepsItOpenAndOneThatDoesNotClosesIt) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);

    const auto good = after_fills(2'000, 1);
    EXPECT_FALSE(gate.update(*store, &good, true, seen_before(good))) << "already Verified: no change to report";
    EXPECT_FALSE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.last_differences(), 0u);

    ASSERT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::Applied);
    const auto missing = after_fills(3'000, 1);  // the second fill never reached the balances
    EXPECT_TRUE(gate.update(*store, &missing, true, seen_before(missing)));
    EXPECT_TRUE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::BalanceMismatch);
    EXPECT_GT(gate.last_differences(), 0u);
}

TEST_F(ReconcileGateTest, ALaterConsistentSnapshotOpensItAgainButADepositKeepsItClosed) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);

    // the fill is in the ledger, the balances have not moved yet
    const auto lagging_later = snapshot(1'500, 10'000 * kOne, 0, kOne);
    EXPECT_TRUE(gate.update(*store, &lagging_later, true, seen_before(lagging_later)));
    ASSERT_TRUE(gate.blocks_risk_increase());

    const auto caught_up = after_fills(2'000, 1);
    EXPECT_TRUE(gate.update(*store, &caught_up, true, seen_before(caught_up)));
    EXPECT_FALSE(gate.blocks_risk_increase());

    // A deposit changes a balance the ledger knows nothing about: every later snapshot differs, and the gate stays closed.
    const auto deposited = snapshot(3'000, 10'000 * kOne - 100 * kOne + 50 * kOne, kOne, kOne - 100);
    EXPECT_TRUE(gate.update(*store, &deposited, true, seen_before(deposited)));
    EXPECT_TRUE(gate.blocks_risk_increase());
    const auto deposited_later = snapshot(4'000, 10'000 * kOne - 100 * kOne + 50 * kOne, kOne, kOne - 100);
    EXPECT_FALSE(gate.update(*store, &deposited_later, true, seen_before(deposited_later))) << "still the same verdict";
    EXPECT_TRUE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.comparisons(), 5u);
}

// Slice 13b: the gate no longer knows whether an order is in flight. A snapshot that shows a fill the ledger has not received (the reverse gap, or a
// real difference: the gate cannot tell them apart) closes it at once, with no second snapshot as grace, and the next consistent snapshot opens it.
TEST_F(ReconcileGateTest, ASnapshotAheadOfTheLedgerClosesItAtOnceAndTheNextConsistentOneOpensIt) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));

    const auto ahead = after_fills(2'000, 1);  // the exchange already filled; the ledger has no fill yet
    EXPECT_TRUE(gate.update(*store, &ahead, true, seen_before(ahead)));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::BalanceMismatch);
    EXPECT_EQ(gate.comparisons(), 2u);

    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);  // the fill reaches the ledger
    const auto caught_up = after_fills(3'000, 1);
    EXPECT_TRUE(gate.update(*store, &caught_up, true, seen_before(caught_up)));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
}

// An order resting on the exchange moves balance from free to locked and changes no total: it is no difference, and no wait for a quiet point.
TEST_F(ReconcileGateTest, AnOrderRestingOnTheExchangeIsNotADifferenceAndIsComparedAtOnce) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));

    std::vector<hy::AssetBalanceInput> assets{{"USDT", 9'000 * kOne, 1'000 * kOne}, {"BNB", kOne, 5}};
    hy::AccountSnapshot resting{};
    ASSERT_EQ(hy::make_account_snapshot(2'000, true, assets, resting), hy::AccountSnapshotError::None);
    EXPECT_FALSE(gate.update(*store, &resting, true, seen_before(resting))) << "consistent: still Verified, nothing to report";
    EXPECT_FALSE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.comparisons(), 2u) << "compared, not skipped";
}

// A ledger ahead of the snapshot (the Testnet case) still waits, with no order-in-flight shortcut around it.
TEST_F(ReconcileGateTest, ASnapshotBehindTheLedgerIsStillDeferredWhateverIsInFlight) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, 999));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto lagging = snapshot(1'500, 10'000 * kOne, 0, kOne);  // requested before the ledger booked it
    EXPECT_FALSE(gate.update(*store, &lagging, true, 2'000));
    EXPECT_FALSE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.comparisons(), 1u);
    EXPECT_EQ(gate.deferrals(), 1u);
}

TEST_F(ReconcileGateTest, AGateThatIsStillUnverifiedStaysClosedWithoutASnapshot) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    EXPECT_FALSE(gate.update(*store, nullptr, true, 0));
    EXPECT_TRUE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.comparisons(), 0u);
}

TEST_F(ReconcileGateTest, OneSnapshotIsComparedOnce) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto good = after_fills(2'000, 1);
    (void)gate.update(*store, &good, true, seen_before(good));
    const auto count = gate.comparisons();
    for (int i = 0; i < 5; ++i) (void)gate.update(*store, &good, true, seen_before(good));
    EXPECT_EQ(gate.comparisons(), count);
}

TEST_F(ReconcileGateTest, AnUnhealthyLedgerClosesItAtOnce) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    ASSERT_FALSE(gate.blocks_risk_increase());
    EXPECT_TRUE(gate.update(*store, &baseline, false, seen_before(baseline)));
    EXPECT_TRUE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::LedgerUnhealthy);
}

TEST_F(ReconcileGateTest, AnOpeningSnapshotThatCannotBeReadClosesItAndANewOneOpensItLater) {
    auto store = make_store(false);
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    EXPECT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::OpeningUnreadable);
    ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    EXPECT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    EXPECT_FALSE(gate.blocks_risk_increase());
}

TEST_F(ReconcileGateTest, OneQuantumOfDifferenceIsToleratedAndTwoAreNot) {
    int n = 0;
    for (const std::int64_t off : {std::int64_t{0}, std::int64_t{1}, std::int64_t{-1}, std::int64_t{2}, std::int64_t{-2}}) {
        const std::string name = "audit-" + std::to_string(++n) + ".log";
        auto store = make_store(true, name.c_str());
        hy::SpotLedgerReconcileGate gate;
        const auto baseline = opening();
        ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
        ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
        const auto offset_snapshot = snapshot(2'000, 10'000 * kOne - 100 * kOne, kOne + off, kOne - 100);
        (void)gate.update(*store, &offset_snapshot, true, seen_before(offset_snapshot));
        EXPECT_EQ(gate.blocks_risk_increase(), off > 1 || off < -1) << "off by " << off;
    }
}

// The Testnet case (2026-12-06): the ledger booked the SELL off the user-data stream, while the snapshot in hand was requested before it and still
// shows the balances from before. That snapshot is not compared, the verdict stands, and the next snapshot (requested after the ledger booked it) is.
TEST_F(ReconcileGateTest, ASnapshotRequestedBeforeTheLedgerChangedIsNotComparedAndTheVerdictStands) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, 999));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto after_first = after_fills(2'000, 1);
    EXPECT_FALSE(gate.update(*store, &after_first, true, 1'999));
    ASSERT_FALSE(gate.blocks_risk_increase());
    ASSERT_EQ(gate.comparisons(), 2u);

    ASSERT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::Applied);  // booked at steady 5'000
    const auto stale = after_fills(4'500, 1);  // requested at 4'500, before the ledger booked the second fill
    EXPECT_FALSE(gate.update(*store, &stale, true, 5'000)) << "not a mismatch: it is not compared at all";
    EXPECT_FALSE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.comparisons(), 2u);
    EXPECT_EQ(gate.deferrals(), 1u);
    for (int i = 0; i < 5; ++i) (void)gate.update(*store, &stale, true, 5'000 + i);
    EXPECT_EQ(gate.deferrals(), 1u) << "one snapshot is counted once";

    const auto fresh = after_fills(6'000, 2);  // requested after the ledger booked it
    EXPECT_FALSE(gate.update(*store, &fresh, true, 6'001));
    EXPECT_EQ(gate.comparisons(), 3u);
    EXPECT_FALSE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.last_differences(), 0u);
}

// Deferring must not hide a real difference: the first snapshot requested after the ledger changed is compared, and a fill it lacks closes the gate.
TEST_F(ReconcileGateTest, ARealDifferenceIsStillFoundByTheFirstSnapshotRequestedAfterTheChange) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, 999));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto stale = snapshot(1'500, 10'000 * kOne, 0, kOne);
    EXPECT_FALSE(gate.update(*store, &stale, true, 2'000));
    EXPECT_FALSE(gate.blocks_risk_increase());
    const auto lacking = snapshot(3'000, 10'000 * kOne, 0, kOne);  // requested after the change, and the balances still lack the fill
    EXPECT_TRUE(gate.update(*store, &lacking, true, 3'001));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::BalanceMismatch);
    EXPECT_STREQ(gate.first_subject(), "BTC");
    EXPECT_EQ(gate.first_expected(), kOne);
    EXPECT_EQ(gate.first_actual(), 0);
}

// A snapshot stamped at the very reading the ledger change was noticed at is not later, so it waits.
TEST_F(ReconcileGateTest, ASnapshotStampedAtTheReadingOfTheChangeWaitsAndTheNextOneIsCompared) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, 999));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto level = snapshot(2'000, 10'000 * kOne, 0, kOne);
    EXPECT_FALSE(gate.update(*store, &level, true, 2'000));
    EXPECT_EQ(gate.comparisons(), 1u);
    const auto later = after_fills(2'001, 1);
    EXPECT_FALSE(gate.update(*store, &later, true, 2'001));
    EXPECT_EQ(gate.comparisons(), 2u);
    EXPECT_FALSE(gate.blocks_risk_increase());
}

// A ledger a restart recovered is not a change: its first snapshot is compared at once, whatever the clock says.
TEST_F(ReconcileGateTest, ALedgerRecoveredWithEventsIsNotDeferred) {
    auto store = make_store();
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    hy::SpotLedgerReconcileGate gate;
    const auto current = after_fills(2'000, 1);
    EXPECT_TRUE(gate.update(*store, &current, true, 90'000));
    EXPECT_EQ(gate.comparisons(), 1u);
    EXPECT_EQ(gate.deferrals(), 0u);
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
}

// The bound: a ledger change that no snapshot requested after it has answered for kReconcileMaxDeferMs closes the gate, and such a snapshot opens it.
TEST_F(ReconcileGateTest, ALedgerChangeNoSnapshotAnswersForTooLongClosesTheGateUntilOneDoes) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, 999));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto stale = snapshot(9'000, 10'000 * kOne, 0, kOne);
    EXPECT_FALSE(gate.update(*store, &stale, true, 10'000));  // noticed at 10'000
    EXPECT_FALSE(gate.update(*store, &stale, true, 10'000 + hy::kReconcileMaxDeferMs)) << "at the bound, not past it";
    EXPECT_FALSE(gate.blocks_risk_increase());
    EXPECT_TRUE(gate.update(*store, &stale, true, 10'001 + hy::kReconcileMaxDeferMs));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::SnapshotBehindLedger);
    EXPECT_STREQ(hy::reconcile_gate_reason_name(gate.reason()), "snapshot_behind_ledger");

    const auto fresh = after_fills(50'000, 1);
    EXPECT_TRUE(gate.update(*store, &fresh, true, 50'001));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::None);
}

// The bound is looked at on every call, with no quiet point needed (a resting order can keep one from ever coming).
TEST_F(ReconcileGateTest, TheBoundIsCheckedOnEveryCallWhateverIsInFlight) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, 999));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto stale = snapshot(9'000, 10'000 * kOne, 0, kOne);
    EXPECT_FALSE(gate.update(*store, &stale, true, 10'000));
    EXPECT_FALSE(gate.blocks_risk_increase());
    EXPECT_TRUE(gate.update(*store, &stale, true, 500'000));
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::SnapshotBehindLedger);
}

TEST_F(ReconcileGateTest, TheFirstDifferenceNamesTheAssetAndTheFigures) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto missing = snapshot(2'000, 10'000 * kOne - 100 * kOne, 0, kOne - 100);  // the BTC never arrived
    ASSERT_TRUE(gate.update(*store, &missing, true, seen_before(missing)));
    ASSERT_GT(gate.last_differences(), 0u);
    EXPECT_EQ(gate.first_kind(), hy::LedgerDiscrepancyKind::BalanceMismatch);
    EXPECT_STREQ(gate.first_subject(), "BTC");
    EXPECT_EQ(gate.first_expected(), kOne);
    EXPECT_EQ(gate.first_actual(), 0);
    const auto good = after_fills(3'000, 1);
    ASSERT_TRUE(gate.update(*store, &good, true, seen_before(good)));
    EXPECT_EQ(gate.last_differences(), 0u);
    EXPECT_STREQ(gate.first_subject(), "");
}

// The harness declares only BTC and USDT to the account reader, so an asset a fill touches outside that scope has no balance in the snapshot: the
// ledger moves it, the snapshot cannot, and the gate closes. Pinned here so the behaviour is a known one: the first difference names the asset.
TEST_F(ReconcileGateTest, AFeeAssetTheSnapshotDoesNotCarryClosesTheGateAndIsNamed) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline)));
    auto e = fill(9001, 1);
    std::memcpy(e.commission_asset, "XRP", 4);
    ASSERT_EQ(store->append_execution(e), hy::LedgerAppendResult::Applied);
    std::vector<hy::AssetBalanceInput> assets{{"USDT", 10'000 * kOne - 100 * kOne}, {"BTC", kOne}};  // no XRP, as under a BTC/USDT scope
    hy::AccountSnapshot scoped{};
    ASSERT_EQ(hy::make_account_snapshot(2'000, true, assets, scoped), hy::AccountSnapshotError::None);
    EXPECT_TRUE(gate.update(*store, &scoped, true, seen_before(scoped)));
    EXPECT_TRUE(gate.blocks_risk_increase());
    EXPECT_STREQ(gate.first_subject(), "XRP");
    EXPECT_EQ(gate.first_expected(), -100);
    EXPECT_EQ(gate.first_actual(), 0);
}

// A completed order has no lifecycle record (the tracker releases it), so the order side of the full reconciler would call it unknown; the
// balances-only entry the gate uses does not look at orders at all.
TEST_F(ReconcileGateTest, TheBalancesOnlyComparisonLeavesTheOrderSideOut) {
    auto store = make_store();
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto base = opening();
    const auto current = after_fills(2'000, 1);
    const auto full = hy::reconcile_spot_ledger({store->projection(), {}, base, current, 0});
    EXPECT_FALSE(full.consistent()) << "the order is unknown to an empty lifecycle view";
    const auto balances = hy::reconcile_spot_ledger_balances(store->projection(), base, current, 0);
    EXPECT_TRUE(balances.consistent());
    EXPECT_EQ(balances.ledger_state_hash, store->projection().state_hash());
    EXPECT_EQ(balances.ledger_event_count, store->projection().event_count());
}

// The harness is the only user. The decision above is tested in isolation; this pins that the harness asks the gate every loop before the
// reconcile tick, and lets no scope order out while it is closed. A textual guard, like the other source guards of this repo.
TEST(ReconcileGateWiring, TheHarnessUpdatesTheGateEveryLoopAndOrdersWaitForIt) {
    const std::filesystem::path path = std::filesystem::path(HY_NATIVE_SOURCE_DIR) / "src" / "live_submit_preflight_harness.cpp";
    std::ifstream in(path, std::ios::binary);
    ASSERT_TRUE(in.good()) << path.string();
    const std::string src{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};

    const std::string update = "spot_ledger_reconcile_gate.update(";
    const auto at = src.find(update);
    ASSERT_NE(at, std::string::npos);
    EXPECT_EQ(src.find(update, at + 1), std::string::npos) << "exactly one update site";
    const std::string before = src.substr(at > 300 ? at - 300 : 0, at > 300 ? 300 : at);
    const std::string after = src.substr(at, 600);
    EXPECT_NE(before.find("spot_ledger_opening_ready"), std::string::npos) << "only once the baseline exists";
    EXPECT_NE(after.find("spot_ledger_feeder->healthy()"), std::string::npos);
    EXPECT_EQ(after.find("tracker().count()"), std::string::npos) << "no quiet point: compared with orders in flight too";
    EXPECT_NE(after.find("holder().view()"), std::string::npos) << "against the authoritative snapshot";
    EXPECT_NE(after.find("steady_ms"), std::string::npos) << "the clock the snapshot stamps are read from";
    EXPECT_NE(after.find("bounds_source()"), std::string::npos) << "the label asks the feeder which orders could still fill";
    const auto tick = src.find("private_pipeline->reconcile_tick(", at);
    ASSERT_NE(tick, std::string::npos);
    EXPECT_LT(tick - at, 900u) << "before the reconcile tick of the same loop pass";

    const std::string guard = "spot_ledger_reconcile_gate.blocks_risk_increase()";
    const auto g = src.find(guard);
    ASSERT_NE(g, std::string::npos);
    EXPECT_EQ(src.find(guard, g + 1), std::string::npos) << "exactly one order gate";
    const std::string around = src.substr(g > 200 ? g - 200 : 0, 600);
    EXPECT_NE(around.find("spot_ledger_opening_ready"), std::string::npos);
    EXPECT_NE(around.find("recovery().state() == RunState::Ready"), std::string::npos) << "in the same condition that lets service_order run";
}

// Slice 14: the label on a difference (spot_ledger_inflight_bounds.hpp). It never changes what the gate does: every case below ends Blocked.
hy::InFlightFillBound bound(hy::OrderSide side, std::int64_t max_base_ticks, const char* base = "BTC", const char* quote = "USDT") {
    hy::InFlightFillBound b{};
    std::strncpy(b.base, base, sizeof(b.base) - 1);
    std::strncpy(b.quote, quote, sizeof(b.quote) - 1);
    b.side = side;
    b.max_base_ticks = max_base_ticks;
    return b;
}

hy::InFlightFillBounds bounds_of(std::initializer_list<hy::InFlightFillBound> orders, bool complete = true) {
    hy::InFlightFillBounds out{};
    for (const auto& o : orders) out.orders[out.count++] = o;
    out.complete = complete;
    return out;
}

hy::LedgerReconciliationReport report_of(std::initializer_list<std::tuple<const char*, std::int64_t, std::int64_t>> rows,
                                         hy::LedgerDiscrepancyKind kind = hy::LedgerDiscrepancyKind::BalanceMismatch) {
    hy::LedgerReconciliationReport report{};
    for (const auto& [asset, expected, actual] : rows) hy::detail::recon_add(report, kind, asset, expected, actual);
    return report;
}

hy::InFlightBoundsSource source_of(const hy::InFlightFillBounds& bounds) {
    return hy::InFlightBoundsSource{&bounds, +[](const void* context, hy::InFlightFillBounds& out) noexcept {
                                        out = *static_cast<const hy::InFlightFillBounds*>(context);
                                        return true;
                                    }};
}

TEST(InFlightBoundsTest, ABuyFillNotYetPostedFitsItsBaseQuantityAndTheQuoteGoingDown) {
    const auto bounds = bounds_of({bound(hy::OrderSide::Buy, kOne)});
    // BTC up by half of what the order could still fill, USDT down, a commission asset down
    EXPECT_TRUE(hy::mismatch_could_be_in_flight_fill(
        report_of({{"BTC", 0, kOne / 2}, {"USDT", 10'000 * kOne, 9'950 * kOne}, {"BNB", kOne, kOne - 100}}), bounds));
    EXPECT_TRUE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 0, kOne}}), bounds)) << "exactly the unposted quantity";
}

TEST(InFlightBoundsTest, MoreThanTheOrderCouldStillFillIsNotExplained) {
    const auto bounds = bounds_of({bound(hy::OrderSide::Buy, kOne)});
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 0, kOne + 1}}), bounds));
}

TEST(InFlightBoundsTest, TheWrongDirectionIsNotExplained) {
    const auto buy = bounds_of({bound(hy::OrderSide::Buy, kOne)});
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", kOne, 0}}), buy)) << "a BUY cannot lower the base asset";
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 0, kOne / 2}, {"USDT", 0, 100 * kOne}}), buy))
        << "a BUY cannot raise the quote asset";
    const auto sell = bounds_of({bound(hy::OrderSide::Sell, kOne)});
    EXPECT_TRUE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", kOne, kOne / 2}, {"USDT", 0, 50 * kOne}}), sell));
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 0, kOne / 2}}), sell)) << "a SELL cannot raise the base asset";
}

TEST(InFlightBoundsTest, AnAssetOfNoOrderCanOnlyHaveGoneDown) {
    const auto bounds = bounds_of({bound(hy::OrderSide::Buy, kOne)});
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 0, kOne / 2}, {"ETH", 0, 5}}), bounds)) << "a deposit of ETH";
    EXPECT_TRUE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 0, kOne / 2}, {"ETH", 5, 0}}), bounds));
}

TEST(InFlightBoundsTest, ADifferenceWithNothingOnABaseAssetIsNotAboutAFill) {
    const auto bounds = bounds_of({bound(hy::OrderSide::Buy, kOne)});
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(report_of({{"USDT", 10'000 * kOne, 9'900 * kOne}}), bounds));
}

TEST(InFlightBoundsTest, NoBoundsAnIncompleteSetOrAReportThatIsNotJustBalancesIsNeverExplained) {
    const auto diff = report_of({{"BTC", 0, kOne / 2}});
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(diff, bounds_of({})));
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(diff, bounds_of({bound(hy::OrderSide::Buy, kOne)}, false)));
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 0, kOne / 2}}, hy::LedgerDiscrepancyKind::ArithmeticOverflow),
                                                       bounds_of({bound(hy::OrderSide::Buy, kOne)})));
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(hy::LedgerReconciliationReport{}, bounds_of({bound(hy::OrderSide::Buy, kOne)})));
    hy::LedgerReconciliationReport truncated = diff;
    truncated.total = truncated.count + 1;
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(truncated, bounds_of({bound(hy::OrderSide::Buy, kOne)})));
}

TEST(InFlightBoundsTest, OrdersOfBothSidesOnOneBaseAssetAllowBothDirections) {
    const auto bounds = bounds_of({bound(hy::OrderSide::Buy, kOne), bound(hy::OrderSide::Sell, 2 * kOne)});
    EXPECT_TRUE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 5 * kOne, 3 * kOne}, {"USDT", 0, 1}}), bounds));
    EXPECT_FALSE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 5 * kOne, 3 * kOne - 1}}), bounds));
    EXPECT_TRUE(hy::mismatch_could_be_in_flight_fill(report_of({{"BTC", 0, kOne}}), bounds));
}

TEST(InFlightBoundsTest, QuantityTicksBecomeBalanceTicksOrFail) {
    std::int64_t out = 0;
    EXPECT_TRUE(hy::inflight_qty_to_balance_ticks(1000, 3, out));
    EXPECT_EQ(out, kOne);
    EXPECT_TRUE(hy::inflight_qty_to_balance_ticks(5, 8, out));
    EXPECT_EQ(out, 5);
    EXPECT_FALSE(hy::inflight_qty_to_balance_ticks(1, 9, out)) << "a scale beyond the balance scale";
    EXPECT_FALSE(hy::inflight_qty_to_balance_ticks(-1, 3, out));
    EXPECT_FALSE(hy::inflight_qty_to_balance_ticks(std::numeric_limits<std::int64_t>::max(), 3, out)) << "overflow";
}

class ReconcileGateLabelTest : public ReconcileGateTest {};

// The snapshot already holds a fill the ledger has not received: the gate closes (as in slice 13), and with the order's bound it says what that looks like.
TEST_F(ReconcileGateLabelTest, ASnapshotAheadOfTheLedgerIsLabelledAndStillBlocks) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    const auto bounds = bounds_of({bound(hy::OrderSide::Buy, kOne)});
    const auto source = source_of(bounds);
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline), source));

    const auto ahead = after_fills(2'000, 1);
    EXPECT_TRUE(gate.update(*store, &ahead, true, seen_before(ahead), source));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::BalanceMismatch);
    EXPECT_TRUE(gate.last_mismatch_fits_in_flight_fill());
    EXPECT_EQ(gate.in_flight_labelled_mismatches(), 1u);

    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto caught_up = after_fills(3'000, 1);
    EXPECT_TRUE(gate.update(*store, &caught_up, true, seen_before(caught_up), source));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
    EXPECT_FALSE(gate.last_mismatch_fits_in_flight_fill()) << "cleared by a consistent comparison";
    EXPECT_EQ(gate.in_flight_labelled_mismatches(), 1u) << "the total stays";
}

TEST_F(ReconcileGateLabelTest, ADifferenceThatDoesNotFitBlocksWithoutTheLabelAndSoDoesOneWithNoSource) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    const auto too_small = bounds_of({bound(hy::OrderSide::Buy, kOne / 2)});
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline), source_of(too_small)));

    const auto ahead = after_fills(2'000, 1);  // a whole BTC, the order could account for half
    EXPECT_TRUE(gate.update(*store, &ahead, true, seen_before(ahead), source_of(too_small)));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_FALSE(gate.last_mismatch_fits_in_flight_fill());
    EXPECT_EQ(gate.in_flight_labelled_mismatches(), 0u);

    hy::SpotLedgerReconcileGate bare;
    ASSERT_TRUE(bare.update(*store, &baseline, true, seen_before(baseline)));
    EXPECT_TRUE(bare.update(*store, &ahead, true, seen_before(ahead)));
    EXPECT_EQ(bare.state(), hy::ReconcileGateState::Blocked);
    EXPECT_FALSE(bare.last_mismatch_fits_in_flight_fill());
}

// The order side (spot_ledger_order_side.hpp): what the exchange's own record of an order says next to what the ledger posted for it.
hy::OrderSideEntry order_entry(hy::OrderSide side, std::int64_t exchange_filled, std::int64_t ledger_filled, const char* base = "BTC",
                               const char* quote = "USDT") {
    hy::OrderSideEntry e{};
    std::strncpy(e.base, base, sizeof(e.base) - 1);
    std::strncpy(e.quote, quote, sizeof(e.quote) - 1);
    e.side = side;
    e.exchange_filled_ticks = exchange_filled;
    e.ledger_filled_ticks = ledger_filled;
    return e;
}

hy::OrderSideEvidence evidence_of(std::initializer_list<hy::OrderSideEntry> orders, bool complete = true) {
    hy::OrderSideEvidence out{};
    for (const auto& o : orders) out.orders[out.count++] = o;
    out.complete = complete;
    return out;
}

hy::OrderSideSource order_source_of(const hy::OrderSideEvidence& evidence) {
    return hy::OrderSideSource{&evidence, +[](const void* context, hy::OrderSideEvidence& out) noexcept {
                                   out = *static_cast<const hy::OrderSideEvidence*>(context);
                                   return true;
                               }};
}

TEST(OrderSideTest, FillsTheExchangeHasAndTheLedgerLacksExplainADifferenceThatFitsThem) {
    const auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)});
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne}, {"USDT", 10'000 * kOne, 9'900 * kOne}, {"BNB", kOne, kOne - 100}}), evidence),
              hy::OrderSideVerdict::LedgerBehindFits);
}

TEST(OrderSideTest, TheUnpostedQuantityIsWhatTheExchangeConfirmedNotWhatTheOrderWasSentWith) {
    // The order was sent for 1 BTC (the in-flight bound would allow a whole BTC); the exchange says half of it is filled and the ledger holds none.
    const auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, kOne / 2, 0)});
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne / 2}}), evidence), hy::OrderSideVerdict::LedgerBehindFits);
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne}}), evidence), hy::OrderSideVerdict::LedgerBehindNoFit);
    // Part of the fills is already in the ledger: only the difference between the two counts.
    const auto partly = evidence_of({order_entry(hy::OrderSide::Buy, 2 * kOne, kOne)});
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne}}), partly), hy::OrderSideVerdict::LedgerBehindFits);
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, 2 * kOne}}), partly), hy::OrderSideVerdict::LedgerBehindNoFit);
}

TEST(OrderSideTest, OrdersThatAgreeWithTheLedgerMeanTheDifferenceIsNotAnUnpostedFill) {
    // A difference that LOOKS like a fill of the order, but the exchange has nothing more filled than the ledger holds: a deposit of the same size.
    const auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, kOne, kOne)});
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne}}), evidence), hy::OrderSideVerdict::OrdersAgree);
}

TEST(OrderSideTest, MoreInTheLedgerThanTheExchangeSaysIsNeverExplained) {
    const auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, 0, kOne), order_entry(hy::OrderSide::Buy, kOne, 0, "ETH")});
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"ETH", 0, kOne}}), evidence), hy::OrderSideVerdict::LedgerAheadOfOrders);
}

TEST(OrderSideTest, ADifferenceBeyondWhatTheUnpostedFillsAccountForIsNotExplained) {
    const auto buy = evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)});
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne + 1}}), buy), hy::OrderSideVerdict::LedgerBehindNoFit);
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", kOne, 0}}), buy), hy::OrderSideVerdict::LedgerBehindNoFit) << "a BUY cannot lower the base";
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne / 2}, {"ETH", 0, 5}}), buy), hy::OrderSideVerdict::LedgerBehindNoFit)
        << "a deposit of ETH next to the fill";
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne / 2}, {"USDT", 0, 100 * kOne}}), buy), hy::OrderSideVerdict::LedgerBehindNoFit)
        << "a BUY cannot raise the quote asset";
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"USDT", 10'000 * kOne, 9'900 * kOne}}), buy), hy::OrderSideVerdict::LedgerBehindNoFit)
        << "nothing on the base asset";
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne}}, hy::LedgerDiscrepancyKind::ArithmeticOverflow), buy),
              hy::OrderSideVerdict::LedgerBehindNoFit);
    const auto sell = evidence_of({order_entry(hy::OrderSide::Sell, kOne, 0)});
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", kOne, kOne / 2}, {"USDT", 0, 50 * kOne}}), sell), hy::OrderSideVerdict::LedgerBehindFits);
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 0, kOne / 2}}), sell), hy::OrderSideVerdict::LedgerBehindNoFit);
}

TEST(OrderSideTest, UnpostedFillsOfOrdersOnBothSidesAreSummedPerDirection) {
    const auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0), order_entry(hy::OrderSide::Sell, 2 * kOne, 0)});
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 5 * kOne, 3 * kOne}, {"USDT", 0, 1}}), evidence), hy::OrderSideVerdict::LedgerBehindFits);
    EXPECT_EQ(hy::classify_against_order_side(report_of({{"BTC", 5 * kOne, 3 * kOne - 1}}), evidence), hy::OrderSideVerdict::LedgerBehindNoFit);
}

TEST(OrderSideTest, IncompleteEvidenceOrNothingToBoundIsNoEvidence) {
    const auto diff = report_of({{"BTC", 0, kOne}});
    EXPECT_EQ(hy::classify_against_order_side(diff, evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)}, false)), hy::OrderSideVerdict::NoEvidence);
    EXPECT_EQ(hy::classify_against_order_side(diff, evidence_of({})), hy::OrderSideVerdict::NoEvidence);
    EXPECT_EQ(hy::classify_against_order_side(hy::LedgerReconciliationReport{}, evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)})),
              hy::OrderSideVerdict::NoEvidence);
    hy::LedgerReconciliationReport truncated = diff;
    truncated.total = truncated.count + 1;
    EXPECT_EQ(hy::classify_against_order_side(truncated, evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)})), hy::OrderSideVerdict::NoEvidence);
    EXPECT_EQ(hy::classify_against_order_side(diff, evidence_of({order_entry(hy::OrderSide::Buy, -1, 0)})), hy::OrderSideVerdict::NoEvidence);
    EXPECT_FALSE(hy::OrderSideSource{}.valid());
    hy::OrderSideEvidence unused{};
    EXPECT_FALSE(hy::OrderSideSource{}.fill(unused));
}

class ReconcileGateOrderSideTest : public ReconcileGateTest {};

// The snapshot already holds a fill the ledger has not received, and the exchange's order record says so: the gate still closes, with a reason of its own.
TEST_F(ReconcileGateOrderSideTest, ALedgerBehindTheExchangesOrdersClosesTheGateAsLedgerBehindOrdersAndNeverOpensItBeforeTheLedgerCatchesUp) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    const auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)});
    const auto source = order_source_of(evidence);
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline), hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.order_side_queries(), 0u) << "a consistent comparison asks nothing";

    const auto ahead = after_fills(2'000, 1);
    EXPECT_TRUE(gate.update(*store, &ahead, true, seen_before(ahead), hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_TRUE(gate.blocks_risk_increase());
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::LedgerBehindOrders);
    EXPECT_STREQ(hy::reconcile_gate_reason_name(gate.reason()), "ledger_behind_orders");
    EXPECT_EQ(gate.last_order_side_verdict(), hy::OrderSideVerdict::LedgerBehindFits);
    EXPECT_EQ(gate.order_side_queries(), 1u);

    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto caught_up = after_fills(3'000, 1);
    EXPECT_TRUE(gate.update(*store, &caught_up, true, seen_before(caught_up), hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::None);
    EXPECT_EQ(gate.last_order_side_verdict(), hy::OrderSideVerdict::NoEvidence);
    EXPECT_EQ(gate.order_side_queries(), 1u) << "the consistent comparison asked nothing";
}

TEST_F(ReconcileGateOrderSideTest, ALagThatOutlastsTheBoundBecomesAFillTheStreamNeverDelivered) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    const auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)});
    const auto source = order_source_of(evidence);
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline), hy::InFlightBoundsSource{}, source));

    const auto ahead = after_fills(2'000, 1);
    const std::int64_t began = seen_before(ahead);
    ASSERT_TRUE(gate.update(*store, &ahead, true, began, hy::InFlightBoundsSource{}, source));
    ASSERT_EQ(gate.reason(), hy::ReconcileGateReason::LedgerBehindOrders);

    EXPECT_FALSE(gate.update(*store, &ahead, true, began + hy::kReconcileMaxDeferMs, hy::InFlightBoundsSource{}, source)) << "at the bound, not past it";
    EXPECT_TRUE(gate.update(*store, &ahead, true, began + hy::kReconcileMaxDeferMs + 1, hy::InFlightBoundsSource{}, source))
        << "the bound is looked at on every call, with no new snapshot";
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::FillNotDelivered);
    EXPECT_STREQ(hy::reconcile_gate_reason_name(gate.reason()), "fill_not_delivered");

    // A later snapshot that still shows the same lag does not start a new episode: it stays escalated.
    const auto later = after_fills(60'000, 1);
    EXPECT_FALSE(gate.update(*store, &later, true, seen_before(later), hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::FillNotDelivered);

    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    const auto caught_up = after_fills(70'000, 1);
    EXPECT_TRUE(gate.update(*store, &caught_up, true, seen_before(caught_up), hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
}

TEST_F(ReconcileGateOrderSideTest, AnEpisodeOfLagBeginsAgainAfterADifferenceThatWasSomethingElse) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)});
    const auto source = order_source_of(evidence);
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline), hy::InFlightBoundsSource{}, source));

    const auto ahead = after_fills(2'000, 1);
    ASSERT_TRUE(gate.update(*store, &ahead, true, seen_before(ahead), hy::InFlightBoundsSource{}, source));
    ASSERT_EQ(gate.reason(), hy::ReconcileGateReason::LedgerBehindOrders);

    // The next snapshot shows a deposit as well: it does not fit, so it is the plain mismatch.
    const auto deposit = snapshot(20'000, 10'000 * kOne - 100 * kOne, kOne, kOne - 100 + kOne);
    EXPECT_TRUE(gate.update(*store, &deposit, true, seen_before(deposit), hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::BalanceMismatch);
    EXPECT_EQ(gate.last_order_side_verdict(), hy::OrderSideVerdict::LedgerBehindNoFit);

    // Well after the first episode would have run out, the lag shows again: a new episode, not an escalated one.
    const auto ahead_again = after_fills(50'000, 1);
    EXPECT_TRUE(gate.update(*store, &ahead_again, true, seen_before(ahead_again), hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::LedgerBehindOrders);
}

TEST_F(ReconcileGateOrderSideTest, OrdersThatAgreeLeaveTheDifferenceAPlainMismatchWhateverItLooksLike) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    const auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, 0, 0)});
    const auto source = order_source_of(evidence);
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline), hy::InFlightBoundsSource{}, source));

    const auto ahead = after_fills(2'000, 1);  // a whole BTC more than the ledger, and no order has a fill the ledger lacks
    EXPECT_TRUE(gate.update(*store, &ahead, true, seen_before(ahead), hy::InFlightBoundsSource{}, source));
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Blocked);
    EXPECT_EQ(gate.reason(), hy::ReconcileGateReason::BalanceMismatch);
    EXPECT_EQ(gate.last_order_side_verdict(), hy::OrderSideVerdict::OrdersAgree);
}

TEST_F(ReconcileGateOrderSideTest, NoSourceAnIncompleteAnswerOrALedgerAheadOfTheOrdersAreAllThePlainMismatch) {
    auto store = make_store();
    const auto baseline = opening();
    const auto ahead = after_fills(2'000, 1);

    hy::SpotLedgerReconcileGate bare;
    ASSERT_TRUE(bare.update(*store, &baseline, true, seen_before(baseline)));
    EXPECT_TRUE(bare.update(*store, &ahead, true, seen_before(ahead)));
    EXPECT_EQ(bare.reason(), hy::ReconcileGateReason::BalanceMismatch);
    EXPECT_EQ(bare.order_side_queries(), 0u);

    const auto incomplete = evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)}, false);
    hy::SpotLedgerReconcileGate unanswered;
    ASSERT_TRUE(unanswered.update(*store, &baseline, true, seen_before(baseline), hy::InFlightBoundsSource{}, order_source_of(incomplete)));
    EXPECT_TRUE(unanswered.update(*store, &ahead, true, seen_before(ahead), hy::InFlightBoundsSource{}, order_source_of(incomplete)));
    EXPECT_EQ(unanswered.reason(), hy::ReconcileGateReason::BalanceMismatch);
    EXPECT_EQ(unanswered.last_order_side_verdict(), hy::OrderSideVerdict::NoEvidence);
    EXPECT_EQ(unanswered.order_side_queries(), 1u);

    const auto behind_ledger = evidence_of({order_entry(hy::OrderSide::Buy, 0, kOne)});
    hy::SpotLedgerReconcileGate ledger_ahead;
    ASSERT_TRUE(ledger_ahead.update(*store, &baseline, true, seen_before(baseline), hy::InFlightBoundsSource{}, order_source_of(behind_ledger)));
    EXPECT_TRUE(ledger_ahead.update(*store, &ahead, true, seen_before(ahead), hy::InFlightBoundsSource{}, order_source_of(behind_ledger)));
    EXPECT_EQ(ledger_ahead.reason(), hy::ReconcileGateReason::BalanceMismatch);
    EXPECT_EQ(ledger_ahead.last_order_side_verdict(), hy::OrderSideVerdict::LedgerAheadOfOrders);
}

TEST_F(ReconcileGateOrderSideTest, ASnapshotThatIsDeferredOrConsistentIsNeverPutToTheExchange) {
    auto store = make_store();
    hy::SpotLedgerReconcileGate gate;
    const auto baseline = opening();
    const auto evidence = evidence_of({order_entry(hy::OrderSide::Buy, kOne, 0)});
    const auto source = order_source_of(evidence);
    ASSERT_TRUE(gate.update(*store, &baseline, true, seen_before(baseline), hy::InFlightBoundsSource{}, source));
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);

    // Requested before the ledger booked the fill: deferred, nothing compared, nothing asked.
    const auto stale = after_fills(1'500, 0);
    (void)gate.update(*store, &stale, true, 2'000, hy::InFlightBoundsSource{}, source);
    EXPECT_EQ(gate.order_side_queries(), 0u);

    const auto consistent = after_fills(3'000, 1);
    (void)gate.update(*store, &consistent, true, seen_before(consistent), hy::InFlightBoundsSource{}, source);
    EXPECT_EQ(gate.comparisons(), 2u) << "the baseline and this one; the deferred snapshot was not compared";
    EXPECT_EQ(gate.state(), hy::ReconcileGateState::Verified);
    EXPECT_EQ(gate.order_side_queries(), 0u);
}

}  // namespace
