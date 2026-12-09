// SPDX-License-Identifier: proprietary
// LEDGER-01: the ledger-versus-exchange balance gate (spot_ledger_reconcile_gate.hpp). What these tests pin: the gate starts closed, the baseline
// snapshot opens it, a consistent snapshot after fills keeps it open, any difference closes it, a later consistent snapshot opens it again while a
// difference that stays (a deposit) keeps it closed, nothing is compared twice for one snapshot, a snapshot is compared with orders in flight too, an unhealthy ledger
// closes it at once, one quantum of difference is tolerated and two are not, and the harness asks the gate before it lets an order out.
#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/spot_ledger_reconcile_gate.hpp>
#include <hengyuan/spot_ledger_reconciler.hpp>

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

}  // namespace
