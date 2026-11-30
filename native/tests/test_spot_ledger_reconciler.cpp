// SPDX-License-Identifier: proprietary
#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/spot_ledger_reconciler.hpp>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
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

namespace hy {
class DurableSpotLedgerTestHooks {
public:
    static void crash_at(LedgerCrashPoint point) noexcept {
        DurableSpotLedgerStore::test_crash_point_.store(point, std::memory_order_relaxed);
    }
};
}  // namespace hy

namespace {

constexpr std::int64_t kOne = 100'000'000;  // 1.0 at kBalanceScale
// make_event(): buy 1.000 BTC at 100.00 USDT, commission 0.00000100 BNB.
constexpr std::int64_t kBtcDelta = kOne;
constexpr std::int64_t kUsdtDelta = -100 * kOne;
constexpr std::int64_t kBnbDelta = -100;

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

hy::CanonicalSpotExecution make_event(std::int64_t order_id = 9001, std::uint32_t coid_seq = 1) {
    hy::CanonicalSpotExecution e{};
    e.event_time_ms = 1'700'000'000'000;
    e.trade_id = 1;
    e.exchange_order_id = order_id;
    e.symbol_id = 0;
    e.side = hy::OrderSide::Buy;
    e.price_scale = 2;
    e.qty_scale = 3;
    e.quote_scale = 4;
    e.commission_scale = 8;
    e.last_price_ticks = 10'000;
    e.last_fill_qty_ticks = 1'000;
    e.cumulative_filled_qty_ticks = 1'000;
    e.last_quote_qty_ticks = 1'000'000;
    e.cumulative_quote_qty_ticks = 1'000'000;
    e.commission_ticks = 100;
    e.client_order_id = hy::make_client_order_id(1'700'000'000'000, coid_seq, 0);
    std::memcpy(e.symbol, "BTCUSDT", 8);
    std::memcpy(e.base_asset, "BTC", 4);
    std::memcpy(e.quote_asset, "USDT", 5);
    std::memcpy(e.commission_asset, "BNB", 4);
    return e;
}

hy::OrderRecord record_for(const hy::CanonicalSpotExecution& e, std::int64_t filled, std::int64_t order_id = -1) {
    hy::OrderRecord r{};
    r.client_order_id = e.client_order_id;
    r.exchange_order_id = order_id < 0 ? e.exchange_order_id : order_id;
    r.filled_qty_ticks = filled;
    return r;
}

hy::AccountSnapshot snapshot(std::int64_t time_ms, std::vector<hy::AssetBalanceInput> assets) {
    hy::AccountSnapshot out{};
    EXPECT_EQ(hy::make_account_snapshot(time_ms, true, assets, out), hy::AccountSnapshotError::None);
    return out;
}

// Opening: 10000 USDT, 1 BNB. After the buy: BTC +1, USDT -100, BNB -0.000001.
hy::AccountSnapshot opening() { return snapshot(1'000, {{"USDT", 10'000 * kOne}, {"BNB", kOne}}); }
hy::AccountSnapshot matching_current() {
    return snapshot(2'000, {{"BTC", kBtcDelta}, {"USDT", 10'000 * kOne + kUsdtDelta}, {"BNB", kOne + kBnbDelta}});
}

bool has(const hy::LedgerReconciliationReport& r, hy::LedgerDiscrepancyKind kind, std::string_view subject = {}) {
    for (std::size_t i = 0; i < r.count; ++i) {
        if (r.discrepancies[i].kind != kind) continue;
        if (subject.empty() || std::string_view(r.discrepancies[i].subject) == subject) return true;
    }
    return false;
}

hy::LedgerReconciliationReport run(const hy::SpotLedgerProjection& ledger, const std::vector<hy::OrderRecord>& orders,
                                   const hy::AccountSnapshot& open, const hy::AccountSnapshot& cur,
                                   std::int64_t tolerance = 0) {
    return hy::reconcile_spot_ledger({ledger, orders, open, cur, tolerance});
}

struct Fixture {
    hy::SpotLedgerProjection ledger;
    hy::CanonicalSpotExecution event = make_event();
    Fixture() { EXPECT_EQ(ledger.apply(event), hy::LedgerApplyResult::Applied); }
};

TEST(SpotLedgerReconciler, AllThreeViewsAgreeIsConsistentAndReportsTheStateHash) {
    Fixture f;
    const auto report = run(f.ledger, {record_for(f.event, 1'000)}, opening(), matching_current());
    EXPECT_TRUE(report.consistent());
    EXPECT_FALSE(report.block_risk_increase());
    EXPECT_TRUE(report.balances_checked);
    EXPECT_EQ(report.total, 0u);
    EXPECT_EQ(report.ledger_event_count, 1u);
    EXPECT_EQ(report.ledger_state_hash, f.ledger.state_hash());
}

TEST(SpotLedgerReconciler, ReconcilingNeverChangesTheLedger) {
    Fixture f;
    const auto hash_before = f.ledger.state_hash();
    (void)run(f.ledger, {}, opening(), snapshot(2'000, {{"USDT", 1}}));
    EXPECT_EQ(f.ledger.state_hash(), hash_before);
    EXPECT_EQ(f.ledger.balance_of("BTC"), kBtcDelta);
}

TEST(SpotLedgerReconciler, LedgerBehindLifecycleNamesTheMissedFill) {
    Fixture f;
    const auto report = run(f.ledger, {record_for(f.event, 2'000)}, opening(), matching_current());
    ASSERT_TRUE(has(report, hy::LedgerDiscrepancyKind::LedgerBehindLifecycle, f.event.client_order_id.view()));
    EXPECT_EQ(report.discrepancies[0].expected, 2'000);
    EXPECT_EQ(report.discrepancies[0].actual, 1'000);
    EXPECT_TRUE(report.block_risk_increase());
}

TEST(SpotLedgerReconciler, LedgerAheadOfLifecycleIsReportedNotAbsorbed) {
    Fixture f;
    const auto report = run(f.ledger, {record_for(f.event, 500)}, opening(), matching_current());
    EXPECT_TRUE(has(report, hy::LedgerDiscrepancyKind::LedgerAheadOfLifecycle));
    EXPECT_EQ(f.ledger.balance_of("BTC"), kBtcDelta);
}

TEST(SpotLedgerReconciler, OrderKnownToOnlyOneSideIsReportedBothWays) {
    Fixture f;
    const auto unknown_to_lifecycle = run(f.ledger, {}, opening(), matching_current());
    EXPECT_TRUE(has(unknown_to_lifecycle, hy::LedgerDiscrepancyKind::OrderUnknownToLifecycle));

    hy::SpotLedgerProjection empty;
    const auto other = make_event(9002, 2);
    const auto unknown_to_ledger = run(empty, {record_for(other, 1'000)}, opening(), opening());
    EXPECT_TRUE(has(unknown_to_ledger, hy::LedgerDiscrepancyKind::OrderUnknownToLedger));
    // A lifecycle record with no fills is not a missing posting.
    const auto no_fill = run(empty, {record_for(other, 0)}, opening(), snapshot(2'000, {{"USDT", 10'000 * kOne}, {"BNB", kOne}}));
    EXPECT_EQ(no_fill.total, 0u);
}

TEST(SpotLedgerReconciler, SameClientOrderIdWithAnotherExchangeOrderIdIsReported) {
    Fixture f;
    const auto report = run(f.ledger, {record_for(f.event, 1'000, 7777)}, opening(), matching_current());
    EXPECT_TRUE(has(report, hy::LedgerDiscrepancyKind::OrderIdMismatch));
    // A record whose exchange id is not known yet (0) is not a mismatch.
    const auto unknown_id = run(f.ledger, {record_for(f.event, 1'000, 0)}, opening(), matching_current());
    EXPECT_TRUE(unknown_id.consistent());
}

TEST(SpotLedgerReconciler, BalanceDifferenceIsReportedPerAssetAndToleranceIsOneQuantumOnly) {
    Fixture f;
    const auto orders = std::vector<hy::OrderRecord>{record_for(f.event, 1'000)};
    const auto off_by_one = snapshot(2'000, {{"BTC", kBtcDelta + 1}, {"USDT", 10'000 * kOne + kUsdtDelta},
                                              {"BNB", kOne + kBnbDelta}});
    const auto strict = run(f.ledger, orders, opening(), off_by_one, 0);
    ASSERT_TRUE(has(strict, hy::LedgerDiscrepancyKind::BalanceMismatch, "BTC"));
    EXPECT_EQ(strict.total, 1u);
    EXPECT_EQ(strict.discrepancies[0].expected, kBtcDelta);
    EXPECT_EQ(strict.discrepancies[0].actual, kBtcDelta + 1);
    EXPECT_TRUE(run(f.ledger, orders, opening(), off_by_one, 1).consistent());
    EXPECT_FALSE(run(f.ledger, orders, opening(), off_by_one, -5).consistent());  // negative = zero

    // Locked funds count: free + locked is what the account holds.
    const auto locked_split = snapshot(2'000, {{"BTC", kBtcDelta - 10, 10}, {"USDT", 10'000 * kOne + kUsdtDelta},
                                                {"BNB", kOne + kBnbDelta}});
    EXPECT_TRUE(run(f.ledger, orders, opening(), locked_split).consistent());
}

TEST(SpotLedgerReconciler, UnexplainedMovementOutsideTheLedgerShowsUpAsMismatch) {
    Fixture f;
    const auto orders = std::vector<hy::OrderRecord>{record_for(f.event, 1'000)};
    // A deposit of an asset the ledger never traded, and a withdrawal of an opening-only asset.
    const auto current = snapshot(2'000, {{"BTC", kBtcDelta}, {"USDT", 10'000 * kOne + kUsdtDelta},
                                           {"BNB", kOne + kBnbDelta}, {"ETH", 5}});
    EXPECT_TRUE(has(run(f.ledger, orders, opening(), current), hy::LedgerDiscrepancyKind::BalanceMismatch, "ETH"));
    const auto opened_with_eth = snapshot(1'000, {{"USDT", 10'000 * kOne}, {"BNB", kOne}, {"ETH", 7}});
    const auto after = snapshot(2'000, {{"BTC", kBtcDelta}, {"USDT", 10'000 * kOne + kUsdtDelta},
                                         {"BNB", kOne + kBnbDelta}});
    EXPECT_TRUE(has(run(f.ledger, orders, opened_with_eth, after), hy::LedgerDiscrepancyKind::BalanceMismatch, "ETH"));
}

TEST(SpotLedgerReconciler, MissingOrStaleSnapshotsAreNeverACleanBill) {
    Fixture f;
    const auto orders = std::vector<hy::OrderRecord>{record_for(f.event, 1'000)};
    const hy::AccountSnapshot never_fetched{};

    auto report = run(f.ledger, orders, never_fetched, matching_current());
    EXPECT_TRUE(has(report, hy::LedgerDiscrepancyKind::BaselineMissing));
    EXPECT_FALSE(report.balances_checked);
    EXPECT_TRUE(report.block_risk_increase());

    report = run(f.ledger, orders, opening(), never_fetched);
    EXPECT_TRUE(has(report, hy::LedgerDiscrepancyKind::SnapshotMissing));
    EXPECT_TRUE(report.block_risk_increase());

    report = run(f.ledger, orders, matching_current(), opening());  // current older than opening
    EXPECT_TRUE(has(report, hy::LedgerDiscrepancyKind::SnapshotNotNewer));
    EXPECT_FALSE(report.balances_checked);
    EXPECT_TRUE(report.block_risk_increase());
}

TEST(SpotLedgerReconciler, BalanceArithmeticThatWouldOverflowIsReportedNotWrapped) {
    Fixture f;
    const auto orders = std::vector<hy::OrderRecord>{record_for(f.event, 1'000)};
    const auto huge = snapshot(1'000, {{"BTC", std::numeric_limits<std::int64_t>::max()}, {"USDT", 10'000 * kOne},
                                        {"BNB", kOne}});
    const auto report = run(f.ledger, orders, huge, matching_current());
    EXPECT_TRUE(has(report, hy::LedgerDiscrepancyKind::ArithmeticOverflow, "BTC"));
    EXPECT_TRUE(report.block_risk_increase());
}

TEST(SpotLedgerReconciler, ReportIsBoundedAndSaysWhenItWasTruncated) {
    hy::SpotLedgerProjection empty;
    std::vector<hy::OrderRecord> orders;
    for (std::uint32_t i = 1; i <= hy::kReconMaxDiscrepancies + 6; ++i) {
        orders.push_back(record_for(make_event(9000 + i, i), 1'000));
    }
    const auto report = run(empty, orders, opening(), opening());
    // opening() and current both at kOne: current is the same snapshot time, so also SnapshotNotNewer.
    EXPECT_EQ(report.count, hy::kReconMaxDiscrepancies);
    EXPECT_GT(report.total, report.count);
    EXPECT_TRUE(report.truncated());
    EXPECT_TRUE(report.block_risk_increase());
}

class DurableReconcileTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-recon-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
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
    std::unique_ptr<hy::DurableSpotLedgerStore> make_store() const {
        return std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{(directory_ / "audit.log").string(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1},
            *keys_);
    }
    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
};

// The acceptance case: crash at every point after the WAL append, restart, then the report must show
// no difference against the lifecycle and the exchange snapshot -- and a lifecycle that has moved on
// without the ledger must be reported, not hidden by the replay.
TEST_F(DurableReconcileTest, AfterEveryCrashPointTheRestartedLedgerReconcilesToZeroDifferences) {
    const hy::LedgerCrashPoint points[] = {
        hy::LedgerCrashPoint::AfterWalAppendBeforeTip,
        hy::LedgerCrashPoint::AfterWalTipBeforeProjection,
        hy::LedgerCrashPoint::AfterProjectionBeforeCheckpoint,
        hy::LedgerCrashPoint::AfterCheckpoint,
    };
    const auto base_directory = directory_;
    const auto event = make_event();
    for (const auto point : points) {
        SCOPED_TRACE(static_cast<unsigned>(point));
        directory_ = base_directory / ("case-" + std::to_string(static_cast<unsigned>(point)));
        std::filesystem::create_directories(directory_);
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        hy::DurableSpotLedgerTestHooks::crash_at(point);
        ASSERT_EQ(store->append_execution(event), hy::LedgerAppendResult::CrashInjected);
        store.reset();

        store = make_store();
        ASSERT_TRUE(store->recover());
        const auto clean = run(store->projection(), {record_for(event, 1'000)}, opening(), matching_current());
        EXPECT_TRUE(clean.consistent()) << "first difference kind="
                                        << (clean.count ? static_cast<unsigned>(clean.discrepancies[0].kind) : 0u);
        EXPECT_EQ(clean.ledger_state_hash, store->projection().state_hash());
        EXPECT_EQ(clean.ledger_event_count, 1u);

        // The lifecycle saw a second fill the ledger never durably recorded: it must be named.
        const auto behind = run(store->projection(), {record_for(event, 2'000)}, opening(), matching_current());
        EXPECT_TRUE(has(behind, hy::LedgerDiscrepancyKind::LedgerBehindLifecycle));
        EXPECT_TRUE(behind.block_risk_increase());
        store.reset();
        directory_ = base_directory;
    }
}

}  // namespace
