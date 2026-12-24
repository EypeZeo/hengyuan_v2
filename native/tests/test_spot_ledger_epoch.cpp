// SPDX-License-Identifier: proprietary
// LEDGER-01: epoch rotation. A ledger is bounded (orders, events, assets); rotate_epoch() closes the epoch and starts the next one from the
// ledger's own state. What these tests pin: the carried balances and fences, that a closed order cannot be posted twice, that live orders keep
// their progress, the crash windows around the commit point, and that a WAL belongs to exactly one epoch.
#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/spot_ledger_reconciler.hpp>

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

namespace hy {
class DurableSpotLedgerTestHooks {
public:
    static void crash_at(LedgerCrashPoint point) noexcept {
        DurableSpotLedgerStore::test_crash_point_.store(point, std::memory_order_relaxed);
    }
};
}  // namespace hy

namespace {

constexpr std::int64_t kOne = 100'000'000;
constexpr std::int64_t kNow = 1'800'000'000'000;  // the caller's clock for a rotation: never read by the store
constexpr std::int64_t kWeek = hy::kLedgerDefaultFenceRetentionMs;

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

// One fill of 1.000 BTCUSDT at 100.00 under `order_id`; `fills_so_far` sets the order's cumulative figures (the n-th fill of the order).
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

hy::OrderRecord record_for(const hy::CanonicalSpotExecution& e, std::int64_t filled_qty_ticks) {
    hy::OrderRecord r{};
    r.client_order_id = e.client_order_id;
    r.exchange_order_id = e.exchange_order_id;
    r.symbol_id = e.symbol_id;
    r.filled_qty_ticks = filled_qty_ticks;
    return r;
}

hy::AccountSnapshot snapshot(std::int64_t time_ms, const std::vector<hy::AssetBalanceInput>& assets) {
    hy::AccountSnapshot out{};
    EXPECT_EQ(hy::make_account_snapshot(time_ms, true, assets, out), hy::AccountSnapshotError::None);
    return out;
}

hy::AccountSnapshot opening() { return snapshot(1'000, {{"USDT", 10'000 * kOne}, {"BNB", kOne, 5}}); }

class EpochRotationTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-epoch-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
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
        hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::None);
        keys_.reset();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }
    std::string audit_path() const { return (directory_ / "audit.log").string(); }
    std::unique_ptr<hy::DurableSpotLedgerStore> make_store(std::uint64_t account = 42) const {
        return std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{audit_path(), hy::StoreEnvironment::Testnet, account, 11, 31, 1}, *keys_);
    }
    std::string seed_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::seed_path(audit_path(), epoch); }
    std::string wal_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::wal_path(audit_path(), epoch); }
    std::string tip_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::wal_tip_path(audit_path(), epoch); }
    std::string checkpoint_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::checkpoint_path(audit_path(), epoch); }

    static std::vector<unsigned char> read_file(const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    static void write_file(const std::string& path, const std::vector<unsigned char>& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }

    // A recovered store with an opening snapshot and `orders` single-fill orders (ids 9001..) posted.
    std::unique_ptr<hy::DurableSpotLedgerStore> store_with_orders(int orders) {
        auto store = make_store();
        EXPECT_TRUE(store->recover());
        EXPECT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
        for (int i = 1; i <= orders; ++i) {
            EXPECT_EQ(store->append_execution(fill(9000 + i, i)), hy::LedgerAppendResult::Applied);
        }
        return store;
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
};

constexpr std::span<const std::int64_t> kNoLiveOrders{};

TEST_F(EpochRotationTest, CarriesBalancesAndFencesIntoAFreshWalAndNothingIsDeleted) {
    auto store = store_with_orders(3);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
    // (While an epoch is current the store holds its WAL open, so the closed epoch's bytes are read after the switch and compared again later.)
    const auto old_wal = read_file(wal_file(0));
    EXPECT_EQ(old_wal.size(), 3 * hy::kSpotLedgerFrameSize);

    EXPECT_EQ(store->epoch(), 1u);
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_EQ(store->wal_sequence(), 0u);
    EXPECT_EQ(store->projection().event_count(), 0u);
    EXPECT_EQ(store->projection().order_count(), 0u);
    EXPECT_EQ(store->projection().fence_count(), 3u);
    EXPECT_EQ(store->projection().balance_of("BTC"), 3 * kOne);
    EXPECT_EQ(store->projection().balance_of("USDT"), -300 * kOne);
    EXPECT_EQ(store->projection().balance_of("BNB"), -300);
    EXPECT_TRUE(std::filesystem::exists(seed_file(1)));
    EXPECT_TRUE(std::filesystem::exists(wal_file(1)));
    EXPECT_TRUE(std::filesystem::exists(tip_file(0)));
    EXPECT_TRUE(std::filesystem::exists(checkpoint_file(0)));

    // The new epoch posts like any other, and the closed one is not touched by it.
    ASSERT_EQ(store->append_execution(fill(9004, 4)), hy::LedgerAppendResult::Applied);
    EXPECT_EQ(store->wal_sequence(), 1u);
    EXPECT_EQ(store->projection().balance_of("BTC"), 4 * kOne);
    EXPECT_EQ(read_file(wal_file(0)), old_wal) << "the closed epoch's WAL is untouched";
}

TEST_F(EpochRotationTest, ARedeliveredFirstFillOfAClosedOrderIsRefusedNotPostedTwice) {
    auto store = store_with_orders(3);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
    const auto hash = store->projection().state_hash();
    // Without the fence this would be a "first fill" of an order the new epoch has never seen, and would post again.
    EXPECT_EQ(store->projection().check(fill(9001, 1)), hy::LedgerApplyResult::RetiredOrder);
    EXPECT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Rejected);
    EXPECT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::Rejected);
    EXPECT_EQ(store->wal_sequence(), 0u);
    EXPECT_EQ(store->projection().state_hash(), hash);
    EXPECT_EQ(store->projection().balance_of("BTC"), 3 * kOne);
}

TEST_F(EpochRotationTest, LiveOrdersKeepTheirProgressAcrossTheBoundary) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    ASSERT_EQ(store->append_execution(fill(9001, 1, 1)), hy::LedgerAppendResult::Applied);  // still working at the exchange
    ASSERT_EQ(store->append_execution(fill(9002, 2, 1)), hy::LedgerAppendResult::Applied);  // done
    const std::int64_t live[] = {9001};
    ASSERT_EQ(store->rotate_epoch(live, kNow), hy::RotationResult::Rotated);

    EXPECT_EQ(store->projection().order_count(), 1u);
    EXPECT_EQ(store->projection().fence_count(), 1u);
    // The live order's next fill continues from the carried progress: cumulative 2.000, not a "first" fill.
    ASSERT_EQ(store->append_execution(fill(9001, 3, 2)), hy::LedgerAppendResult::Applied);
    EXPECT_EQ(store->projection().balance_of("BTC"), 3 * kOne);
    // A fill that skips one is still a gap in the new epoch.
    EXPECT_EQ(store->append_execution(fill(9001, 5, 4)), hy::LedgerAppendResult::Rejected);
    // And the finished order stays closed.
    EXPECT_EQ(store->append_execution(fill(9002, 2, 1)), hy::LedgerAppendResult::Rejected);
}

TEST_F(EpochRotationTest, ARestartRecoversTheSameStateInTheNewEpochAndRotationsChain) {
    auto store = store_with_orders(3);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
    ASSERT_EQ(store->append_execution(fill(9004, 4)), hy::LedgerAppendResult::Applied);
    ASSERT_EQ(store->append_execution(fill(9005, 5)), hy::LedgerAppendResult::Applied);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
    ASSERT_EQ(store->append_execution(fill(9006, 6)), hy::LedgerAppendResult::Applied);
    const auto hash = store->projection().state_hash();
    store.reset();

    store = make_store();
    ASSERT_TRUE(store->recover());
    EXPECT_EQ(store->epoch(), 2u);
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_EQ(store->wal_sequence(), 1u);
    EXPECT_EQ(store->projection().state_hash(), hash);
    EXPECT_EQ(store->projection().fence_count(), 5u) << "three from epoch 0, two from epoch 1";
    EXPECT_EQ(store->projection().balance_of("BTC"), 6 * kOne);
    EXPECT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Rejected) << "a fence from two epochs back still holds";
    ASSERT_EQ(store->append_execution(fill(9007, 7)), hy::LedgerAppendResult::Applied);
}

TEST_F(EpochRotationTest, ACrashInTheNewEpochRecoversThroughTheLateFsyncWindowAsInEpochZero) {
    auto store = store_with_orders(2);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
    hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::AfterWalAppendBeforeTip);
    EXPECT_EQ(store->append_execution(fill(9003, 3)), hy::LedgerAppendResult::CrashInjected);
    store.reset();

    store = make_store();
    ASSERT_TRUE(store->recover());
    EXPECT_EQ(store->epoch(), 1u);
    EXPECT_EQ(store->wal_sequence(), 1u) << "the complete frame was kept";
    EXPECT_EQ(store->projection().balance_of("BTC"), 3 * kOne);
    EXPECT_EQ(store->append_execution(fill(9003, 3)), hy::LedgerAppendResult::AlreadyApplied);
}

TEST_F(EpochRotationTest, ACrashBeforeTheSeedCommitLeavesTheOldEpochCurrent) {
    auto store = store_with_orders(2);
    const auto hash = store->projection().state_hash();
    hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::BeforeSeedCommit);
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::CrashInjected);
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::NotReady) << "the crashed store is not usable until recover()";
    EXPECT_FALSE(std::filesystem::exists(seed_file(1)));
    store.reset();

    store = make_store();
    ASSERT_TRUE(store->recover());
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_EQ(store->projection().state_hash(), hash);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated) << "and the rotation can simply be done again";
}

TEST_F(EpochRotationTest, ACrashAfterTheSeedCommitRecoversIntoTheNewEpoch) {
    auto store = store_with_orders(2);
    hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::AfterSeedCommit);
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::CrashInjected);
    EXPECT_TRUE(std::filesystem::exists(seed_file(1)));
    EXPECT_FALSE(std::filesystem::exists(wal_file(1))) << "the switch had not happened";
    EXPECT_EQ(store->append_execution(fill(9003, 3)), hy::LedgerAppendResult::WriteUnconfirmed);
    store.reset();

    store = make_store();
    ASSERT_TRUE(store->recover());
    EXPECT_EQ(store->epoch(), 1u);
    EXPECT_EQ(store->wal_sequence(), 0u);
    EXPECT_EQ(store->projection().fence_count(), 2u);
    EXPECT_EQ(store->projection().balance_of("BTC"), 2 * kOne);
    ASSERT_EQ(store->append_execution(fill(9003, 3)), hy::LedgerAppendResult::Applied);
}

TEST_F(EpochRotationTest, RefusalsLeaveTheStoreWhereItWas) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::EmptyEpoch);
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::NoOpening) << "balances carried forward need a recorded opening";
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_FALSE(std::filesystem::exists(seed_file(1)));
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Ready);
    ASSERT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::Applied);
}

TEST_F(EpochRotationTest, AFenceIsCarriedForLessThanTheRetentionAndThenDropped) {
    auto store = store_with_orders(3);  // orders 9001..9003
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);  // all three fenced at kNow
    ASSERT_EQ(store->append_execution(fill(9004, 4)), hy::LedgerAppendResult::Applied);
    ASSERT_EQ(store->append_execution(fill(9005, 5)), hy::LedgerAppendResult::Applied);
    // One millisecond short of a week later the first three are still inside the retention.
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow + kWeek - 1), hy::RotationResult::Rotated);
    EXPECT_EQ(store->projection().fence_count(), 5u);
    ASSERT_EQ(store->append_execution(fill(9006, 6)), hy::LedgerAppendResult::Applied);
    store.reset();

    store = make_store();  // the retirement times were persisted: this store never saw them in memory
    ASSERT_TRUE(store->recover());
    EXPECT_EQ(store->epoch(), 2u);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow + kWeek), hy::RotationResult::Rotated);
    // Exactly a week: the first three go. 9004 and 9005, retired a millisecond before now, stay; 9006 is new.
    EXPECT_EQ(store->projection().fence_count(), 3u);
    EXPECT_FALSE(store->projection().is_fenced(9001));
    EXPECT_FALSE(store->projection().is_fenced(9003));
    EXPECT_TRUE(store->projection().is_fenced(9004));
    EXPECT_TRUE(store->projection().is_fenced(9006));
    // The stated trade-off, in one line: past the retention a redelivered first fill is no longer recognised.
    EXPECT_EQ(store->projection().check(fill(9001, 1)), hy::LedgerApplyResult::Applied);
    EXPECT_EQ(store->projection().check(fill(9004, 4)), hy::LedgerApplyResult::RetiredOrder);
}

TEST_F(EpochRotationTest, ARetentionOfZeroCarriesNoOldFenceButStillFencesTheOrdersRetiredNow) {
    auto store = store_with_orders(2);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow, 0), hy::RotationResult::Rotated);
    EXPECT_EQ(store->projection().fence_count(), 2u) << "an order retired by this very rotation is always fenced";
    ASSERT_EQ(store->append_execution(fill(9003, 3)), hy::LedgerAppendResult::Applied);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow, 0), hy::RotationResult::Rotated);
    EXPECT_EQ(store->projection().fence_count(), 1u);
    EXPECT_FALSE(store->projection().is_fenced(9001));
    EXPECT_TRUE(store->projection().is_fenced(9003));
}

TEST_F(EpochRotationTest, ExpiredFencesFreeRoomUnderTheLimit) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    std::int64_t next = 10'000;
    const std::size_t per_epoch = hy::kLedgerMaxOrders;
    for (std::size_t epoch = 0; epoch < hy::kLedgerMaxFences / per_epoch; ++epoch) {
        for (std::size_t i = 0; i < per_epoch; ++i, ++next) {
            ASSERT_EQ(store->append_execution(fill(next, next)), hy::LedgerAppendResult::Applied);
        }
        ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
    }
    ASSERT_EQ(store->projection().fence_count(), hy::kLedgerMaxFences);
    ASSERT_EQ(store->append_execution(fill(next, next)), hy::LedgerAppendResult::Applied);
    // At the same instant the limit refuses (the previous test of this file); a week later the old fences have run out and the rotation fits.
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow + kWeek - 1), hy::RotationResult::FenceCapacity);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow + kWeek), hy::RotationResult::Rotated);
    EXPECT_EQ(store->projection().fence_count(), 1u);
    EXPECT_TRUE(store->projection().is_fenced(next));
}

TEST_F(EpochRotationTest, AFullFenceTableIsWrittenWholeAndSurvivesARestart) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    std::int64_t next = 10'000;
    const std::size_t per_epoch = hy::kLedgerMaxOrders;
    for (std::size_t epoch = 0; epoch < hy::kLedgerMaxFences / per_epoch; ++epoch) {
        for (std::size_t i = 0; i < per_epoch; ++i, ++next) {
            ASSERT_EQ(store->append_execution(fill(next, next)), hy::LedgerAppendResult::Applied);
        }
        ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated) << "epoch " << epoch;
    }
    ASSERT_EQ(store->projection().fence_count(), hy::kLedgerMaxFences);
    const auto epoch = store->epoch();
    EXPECT_EQ(std::filesystem::file_size(seed_file(epoch)), hy::kSpotLedgerSeedSize) << "the seed has a fixed size, every fence slot written";
    EXPECT_GT(hy::kSpotLedgerSeedSize, hy::kLedgerMaxFences * 16) << "and the table is what makes it large";
    const auto hash = store->projection().state_hash();
    store.reset();

    auto reopened = make_store();
    ASSERT_TRUE(reopened->recover());
    EXPECT_EQ(reopened->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_EQ(reopened->epoch(), epoch);
    EXPECT_EQ(reopened->projection().fence_count(), hy::kLedgerMaxFences);
    EXPECT_EQ(reopened->projection().state_hash(), hash);
    EXPECT_TRUE(reopened->projection().is_fenced(10'000)) << "the first fence";
    EXPECT_TRUE(reopened->projection().is_fenced(next - 1)) << "the last slot of the table";
    EXPECT_FALSE(reopened->projection().is_fenced(next));
    EXPECT_EQ(reopened->append_execution(fill(next - 1, next - 1)), hy::LedgerAppendResult::Rejected);
    EXPECT_EQ(reopened->append_execution(fill(10'000, 10'000)), hy::LedgerAppendResult::Rejected);
}

TEST_F(EpochRotationTest, TheEpochLimitRefusesTheRotationAndLeavesTheLedgerPostingAndRestartable) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    std::int64_t next = 10'000;
    // One fill and one rotation per epoch: the fences stay far below their own limit, so only the epoch count is being reached here.
    for (std::uint64_t epoch = 0; epoch < hy::kLedgerMaxEpochs; ++epoch, ++next) {
        ASSERT_EQ(store->append_execution(fill(next, next)), hy::LedgerAppendResult::Applied) << "epoch " << epoch;
        ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated) << "epoch " << epoch;
    }
    ASSERT_EQ(store->epoch(), hy::kLedgerMaxEpochs);
    ASSERT_EQ(store->append_execution(fill(next, next)), hy::LedgerAppendResult::Applied);
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::EpochLimit);
    EXPECT_EQ(store->epoch(), hy::kLedgerMaxEpochs);
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_FALSE(std::filesystem::exists(seed_file(hy::kLedgerMaxEpochs + 1)));
    EXPECT_EQ(store->append_execution(fill(next + 1, next + 1)), hy::LedgerAppendResult::Applied) << "the last epoch keeps posting until it is full";
    const auto hash = store->projection().state_hash();
    store.reset();

    auto reopened = make_store();
    ASSERT_TRUE(reopened->recover());
    EXPECT_EQ(reopened->epoch(), hy::kLedgerMaxEpochs);
    EXPECT_EQ(reopened->projection().state_hash(), hash);
}

TEST_F(EpochRotationTest, NonsenseTimeArgumentsAreRefusedAndChangeNothing) {
    auto store = store_with_orders(2);
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, 0), hy::RotationResult::BadArguments);
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, -5), hy::RotationResult::BadArguments);
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, kNow, -1), hy::RotationResult::BadArguments);
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_FALSE(std::filesystem::exists(seed_file(1)));
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
}

TEST_F(EpochRotationTest, ARotationThatWouldNeedMoreFencesThanTheLimitIsRefusedNotTruncated) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    std::int64_t next = 10'000;
    const std::size_t per_epoch = hy::kLedgerMaxOrders;
    for (std::size_t epoch = 0; epoch < hy::kLedgerMaxFences / per_epoch; ++epoch) {
        for (std::size_t i = 0; i < per_epoch; ++i, ++next) {
            ASSERT_EQ(store->append_execution(fill(next, next)), hy::LedgerAppendResult::Applied);
        }
        ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated) << "epoch " << epoch;
    }
    EXPECT_EQ(store->projection().fence_count(), hy::kLedgerMaxFences);
    ASSERT_EQ(store->append_execution(fill(next, next)), hy::LedgerAppendResult::Applied);
    const auto epoch_before = store->epoch();
    EXPECT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::FenceCapacity);
    EXPECT_EQ(store->epoch(), epoch_before);
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_FALSE(std::filesystem::exists(seed_file(epoch_before + 1)));
    // A live order needs no fence: the same rotation succeeds when that one order is still working.
    const std::int64_t live[] = {next};
    EXPECT_EQ(store->rotate_epoch(live, kNow), hy::RotationResult::Rotated);
}

TEST_F(EpochRotationTest, TheReconcilerStaysConsistentAcrossARotation) {
    auto store = store_with_orders(3);
    ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
    ASSERT_EQ(store->append_execution(fill(9004, 4)), hy::LedgerAppendResult::Applied);
    hy::AccountSnapshot read{};
    ASSERT_EQ(store->opening_snapshot(read), hy::OpeningReadResult::Ok);
    // opening + four 1.000 BTC buys at 100.00, fee 1e-6 BNB each
    const auto current = snapshot(2'000, {{"USDT", (10'000 - 400) * kOne}, {"BTC", 4 * kOne}, {"BNB", kOne + 5 - 400}});
    // The lifecycle still holds a retired order (9001, closed in epoch 0) and the live one of this epoch (9004); both had one 1.000 fill.
    const std::vector<hy::OrderRecord> orders{record_for(fill(9001, 1), 1'000), record_for(fill(9004, 4), 1'000)};
    const auto report = hy::reconcile_spot_ledger({store->projection(), orders, read, current, 0});
    EXPECT_TRUE(report.consistent()) << "a retired order is posted, not unknown";
    EXPECT_FALSE(report.block_risk_increase());

    // An order with fills that was never posted and was never retired is still the discrepancy it always was.
    auto with_stranger = orders;
    with_stranger.push_back(record_for(fill(7777, 77), 1'000));
    const auto stranger = hy::reconcile_spot_ledger({store->projection(), with_stranger, read, current, 0});
    EXPECT_FALSE(stranger.consistent());
    EXPECT_TRUE(stranger.block_risk_increase());
}

TEST_F(EpochRotationTest, TamperedForeignOrBrokenSeedFilesFailClosed) {
    {
        auto store = store_with_orders(2);
        ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
    }
    const auto original = read_file(seed_file(1));
    ASSERT_FALSE(original.empty());

    {  // another account's store over the same files
        auto foreign = make_store(43);
        EXPECT_FALSE(foreign->recover());
        EXPECT_EQ(foreign->status(), hy::DurableLedgerStatus::Corrupt);
    }
    {  // one flipped byte in a carried balance
        auto tampered = original;
        tampered[100] ^= 0x01;
        write_file(seed_file(1), tampered);
        auto store = make_store();
        EXPECT_FALSE(store->recover());
        EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Corrupt);
        write_file(seed_file(1), original);
    }
    {  // the intact seed still recovers
        auto store = make_store();
        EXPECT_TRUE(store->recover());
        EXPECT_EQ(store->epoch(), 1u);
    }
    {  // a gap in the chain of seeds
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        ASSERT_EQ(store->append_execution(fill(9003, 3)), hy::LedgerAppendResult::Applied);
        ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
    }
    std::filesystem::remove(seed_file(1));
    {
        auto store = make_store();
        EXPECT_FALSE(store->recover());
        EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Corrupt);
    }
}

TEST_F(EpochRotationTest, AnUncommittedSeedTemporaryIsRemovedAndTheEpochRecoversNormally) {
    {
        auto store = store_with_orders(2);
    }
    write_file(seed_file(1) + ".tmp", {'p', 'a', 'r', 't', 'i', 'a', 'l'});
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_FALSE(std::filesystem::exists(seed_file(1) + ".tmp"));
    EXPECT_EQ(store->projection().balance_of("BTC"), 2 * kOne);
}

TEST_F(EpochRotationTest, AWalBelongsToExactlyOneEpoch) {
    {
        auto store = store_with_orders(2);
        ASSERT_EQ(store->rotate_epoch(kNoLiveOrders, kNow), hy::RotationResult::Rotated);
        ASSERT_EQ(store->append_execution(fill(9003, 3)), hy::LedgerAppendResult::Applied);
        ASSERT_EQ(store->append_execution(fill(9004, 4)), hy::LedgerAppendResult::Applied);
    }
    // Epoch 0 and epoch 1 both hold two frames. Put epoch 0's WAL, tip and checkpoint under epoch 1's names: every file is a valid one of this
    // store (same key, same account), so only the epoch binding can refuse it.
    write_file(wal_file(1), read_file(wal_file(0)));
    write_file(tip_file(1), read_file(tip_file(0)));
    write_file(checkpoint_file(1), read_file(checkpoint_file(0)));
    auto store = make_store();
    EXPECT_FALSE(store->recover());
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Corrupt);
}

TEST(SpotLedgerProjectionSeed, ASeedStartsOnlyAnEmptyProjectionAndMalformedSeedsAreRefused) {
    hy::SpotLedgerProjection source;
    ASSERT_EQ(source.apply(fill(9001, 1)), hy::LedgerApplyResult::Applied);
    ASSERT_EQ(source.apply(fill(9002, 2)), hy::LedgerApplyResult::Applied);
    hy::SpotLedgerProjection::ProjectionSeed seed{};
    const std::int64_t live[] = {9002};
    ASSERT_TRUE(source.export_seed(live, kNow, hy::kLedgerDefaultFenceRetentionMs, seed));
    EXPECT_EQ(seed.order_count, 1u);
    EXPECT_EQ(seed.fence_count, 1u);
    EXPECT_EQ(seed.fences[0].exchange_order_id, 9001);
    EXPECT_EQ(seed.fences[0].retired_at_ms, kNow);

    EXPECT_FALSE(source.load_seed(seed)) << "a projection that already holds events is not empty";
    hy::SpotLedgerProjection target;
    ASSERT_TRUE(target.load_seed(seed));
    EXPECT_EQ(target.balance_of("BTC"), source.balance_of("BTC"));
    EXPECT_EQ(target.event_count(), 0u);
    EXPECT_TRUE(target.is_fenced(9001));
    EXPECT_FALSE(target.is_fenced(9002));
    EXPECT_FALSE(target.load_seed(seed)) << "and it is not empty a second time";

    auto duplicate_fence = seed;
    duplicate_fence.fences[1] = duplicate_fence.fences[0];
    duplicate_fence.fence_count = 2;
    EXPECT_FALSE(hy::SpotLedgerProjection{}.load_seed(duplicate_fence));
    auto fenced_live_order = seed;
    fenced_live_order.fences[1] = {9002, kNow};
    fenced_live_order.fence_count = 2;
    EXPECT_FALSE(hy::SpotLedgerProjection{}.load_seed(fenced_live_order));
    auto repeated_asset = seed;
    repeated_asset.assets[1] = repeated_asset.assets[0];
    EXPECT_FALSE(hy::SpotLedgerProjection{}.load_seed(repeated_asset));
    auto bad_asset_name = seed;
    std::memcpy(bad_asset_name.assets[0].asset, "btc", 4);
    EXPECT_FALSE(hy::SpotLedgerProjection{}.load_seed(bad_asset_name));
    auto non_positive_fence = seed;
    non_positive_fence.fences[0].exchange_order_id = 0;
    EXPECT_FALSE(hy::SpotLedgerProjection{}.load_seed(non_positive_fence));
    auto no_retirement_time = seed;
    no_retirement_time.fences[0].retired_at_ms = 0;
    EXPECT_FALSE(hy::SpotLedgerProjection{}.load_seed(no_retirement_time));
}

TEST(SpotLedgerProjectionSeed, FencesAreInTheStateHash) {
    hy::SpotLedgerProjection a;
    hy::SpotLedgerProjection b;
    hy::SpotLedgerProjection::ProjectionSeed with_fence{};
    with_fence.fences[0] = {9001, kNow};
    with_fence.fence_count = 1;
    ASSERT_TRUE(b.load_seed(with_fence));
    EXPECT_NE(a.state_hash(), b.state_hash());

    hy::SpotLedgerProjection later;
    auto later_fence = with_fence;
    later_fence.fences[0].retired_at_ms = kNow + 1;
    ASSERT_TRUE(later.load_seed(later_fence));
    EXPECT_NE(b.state_hash(), later.state_hash()) << "the retirement time is part of the state, so a checkpoint cannot lose it";
}

TEST(SpotLedgerProjectionSeed, ExportDropsFencesAtOrBeyondTheRetentionAndRefusesNonsenseArguments) {
    hy::SpotLedgerProjection::ProjectionSeed seed{};
    seed.fences[0] = {9001, 1'000};
    seed.fences[1] = {9002, 2'000};
    seed.fences[2] = {9003, 3'000};
    seed.fence_count = 3;
    hy::SpotLedgerProjection projection;
    ASSERT_TRUE(projection.load_seed(seed));
    const std::span<const std::int64_t> none;
    hy::SpotLedgerProjection::ProjectionSeed out{};

    ASSERT_TRUE(projection.export_seed(none, 3'500, 1'500, out));  // cutoff 2000: older than that, or exactly that, goes
    ASSERT_EQ(out.fence_count, 1u);
    EXPECT_EQ(out.fences[0].exchange_order_id, 9003);
    ASSERT_TRUE(projection.export_seed(none, 3'000, 1'001, out));  // cutoff 1999: 2000 is still inside
    EXPECT_EQ(out.fence_count, 2u);
    ASSERT_TRUE(projection.export_seed(none, 3'000, 1'000, out));  // cutoff 2000: exactly the retention is already out
    EXPECT_EQ(out.fence_count, 1u);
    EXPECT_EQ(out.fences[1].exchange_order_id, 0) << "an export is written in place: nothing of the previous, longer one is left behind";
    EXPECT_EQ(out.fences[2].exchange_order_id, 0);
    ASSERT_TRUE(projection.export_seed(none, 3'000, 10'000'000, out));  // a retention longer than the clock has run keeps everything
    EXPECT_EQ(out.fence_count, 3u);

    out = {};
    EXPECT_FALSE(projection.export_seed(none, 0, 1'000, out));
    EXPECT_FALSE(projection.export_seed(none, -5, 1'000, out));
    EXPECT_FALSE(projection.export_seed(none, 3'000, -1, out));
    EXPECT_EQ(out.fence_count, 0u) << "a refused export writes nothing";
}

TEST(SpotLedgerProjectionSeed, ADuplicateFenceIsRefusedWhereverTheTwoCopiesSitInAFullTable) {
    hy::SpotLedgerProjection::ProjectionSeed base{};
    for (std::size_t i = 0; i < hy::kLedgerMaxFences; ++i) base.fences[i] = {static_cast<std::int64_t>(i + 1), 1'000};
    base.fence_count = hy::kLedgerMaxFences;
    {
        hy::SpotLedgerProjection projection;
        EXPECT_TRUE(projection.load_seed(base)) << "a full table of distinct ids loads";
    }
    const std::size_t last = hy::kLedgerMaxFences - 1;
    const std::size_t pairs[][2] = {{0, last}, {0, 1}, {last - 1, last}, {17, 2'049}, {2'048, 2'049}};
    for (const auto& pair : pairs) {
        auto seed = base;
        seed.fences[pair[1]].exchange_order_id = seed.fences[pair[0]].exchange_order_id;
        hy::SpotLedgerProjection projection;
        EXPECT_FALSE(projection.load_seed(seed)) << "slots " << pair[0] << " and " << pair[1];
        EXPECT_EQ(projection.fence_count(), 0u) << "a refused seed changes nothing";
    }
    // Unsorted input is fine, and a table of two is checked as well.
    hy::SpotLedgerProjection::ProjectionSeed small{};
    small.fences[0] = {50, 1'000};
    small.fences[1] = {7, 1'000};
    small.fence_count = 2;
    EXPECT_TRUE(hy::SpotLedgerProjection{}.load_seed(small));
    small.fences[1].exchange_order_id = 50;
    EXPECT_FALSE(hy::SpotLedgerProjection{}.load_seed(small));
}

TEST(SpotLedgerProjectionSeed, ARefusedExportLeavesAPopulatedSeedAsItWasAndAFullTableStillTakesALiveOrder) {
    hy::SpotLedgerProjection::ProjectionSeed seed{};
    for (std::size_t i = 0; i < hy::kLedgerMaxFences; ++i) seed.fences[i] = {static_cast<std::int64_t>(i + 1), 1'000'000};
    seed.fence_count = hy::kLedgerMaxFences;
    hy::SpotLedgerProjection projection;
    ASSERT_TRUE(projection.load_seed(seed)) << "a table of exactly the limit is a well formed seed";
    ASSERT_EQ(projection.apply(fill(900001, 1)), hy::LedgerApplyResult::Applied);

    const std::span<const std::int64_t> none;
    hy::SpotLedgerProjection::ProjectionSeed out{};
    out.fence_count = 3;
    out.fences[0] = {42, 5};
    EXPECT_FALSE(projection.export_seed(none, 2'000'000, 10'000'000, out)) << "the full table plus the order just closed does not fit";
    EXPECT_EQ(out.fence_count, 3u);
    EXPECT_EQ(out.fences[0].exchange_order_id, 42) << "a refused export leaves what the caller held, not a half-written seed";

    const std::int64_t live[] = {900001};
    ASSERT_TRUE(projection.export_seed(live, 2'000'000, 10'000'000, out)) << "a live order needs no fence";
    EXPECT_EQ(out.order_count, 1u);
    EXPECT_EQ(out.fence_count, hy::kLedgerMaxFences);
    EXPECT_EQ(out.fences[hy::kLedgerMaxFences - 1].exchange_order_id, static_cast<std::int64_t>(hy::kLedgerMaxFences));
}

}  // namespace
