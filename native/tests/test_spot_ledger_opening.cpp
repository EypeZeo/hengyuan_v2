// SPDX-License-Identifier: proprietary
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

namespace {

constexpr std::int64_t kOne = 100'000'000;

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

hy::CanonicalSpotExecution make_event() {
    hy::CanonicalSpotExecution e{};
    e.event_time_ms = 1'700'000'000'000;
    e.trade_id = 1;
    e.exchange_order_id = 9001;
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
    e.client_order_id = hy::make_client_order_id(1'700'000'000'000, 1, 0);
    std::memcpy(e.symbol, "BTCUSDT", 8);
    std::memcpy(e.base_asset, "BTC", 4);
    std::memcpy(e.quote_asset, "USDT", 5);
    std::memcpy(e.commission_asset, "BNB", 4);
    return e;
}

hy::AccountSnapshot snapshot(std::int64_t time_ms, const std::vector<hy::AssetBalanceInput>& assets,
                             bool can_trade = true) {
    hy::AccountSnapshot out{};
    EXPECT_EQ(hy::make_account_snapshot(time_ms, can_trade, assets, out), hy::AccountSnapshotError::None);
    return out;
}

hy::AccountSnapshot opening() { return snapshot(1'000, {{"USDT", 10'000 * kOne}, {"BNB", kOne, 5}}); }

class OpeningSnapshotTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-opening-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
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
    std::string opening_file() const { return hy::DurableSpotLedgerStore::opening_path(audit_path()); }
    std::unique_ptr<hy::DurableSpotLedgerStore> make_store(std::uint64_t account = 42) const {
        return std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{audit_path(), hy::StoreEnvironment::Testnet, account, 11, 31, 1}, *keys_);
    }
    std::vector<unsigned char> read_file(const std::string& path) const {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
};

TEST_F(OpeningSnapshotTest, IsRecordedOnceAndReadsBackAfterARestartWithTotalsAndTime) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    hy::AccountSnapshot read{};
    EXPECT_EQ(store->opening_snapshot(read), hy::OpeningReadResult::Missing);
    EXPECT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    const auto bytes = read_file(opening_file());
    ASSERT_FALSE(bytes.empty());

    // Never replaced -- not by another snapshot, not by the same one.
    EXPECT_EQ(store->record_opening_snapshot(snapshot(9'000, {{"USDT", 1}})), hy::OpeningRecordResult::AlreadyRecorded);
    EXPECT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::AlreadyRecorded);
    EXPECT_EQ(read_file(opening_file()), bytes);
    store.reset();

    store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->opening_snapshot(read), hy::OpeningReadResult::Ok);
    EXPECT_EQ(read.timestamp_ms(), 1'000);
    EXPECT_TRUE(read.can_trade());
    ASSERT_EQ(read.asset_count(), 2u);
    std::int64_t total = 0;
    ASSERT_NE(read.find("USDT"), nullptr);
    ASSERT_TRUE(read.find("USDT")->total(total));
    EXPECT_EQ(total, 10'000 * kOne);
    ASSERT_NE(read.find("BNB"), nullptr);
    ASSERT_TRUE(read.find("BNB")->total(total));
    EXPECT_EQ(total, kOne + 5);  // free + locked is what the account held
}

TEST_F(OpeningSnapshotTest, CannotBeRecordedAfterAFillOrWithoutAUsableSnapshot) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    EXPECT_EQ(store->record_opening_snapshot(hy::AccountSnapshot{}), hy::OpeningRecordResult::InvalidSnapshot);
    ASSERT_EQ(store->append_execution(make_event()), hy::LedgerAppendResult::Applied);
    EXPECT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::LedgerNotEmpty);
    EXPECT_FALSE(std::filesystem::exists(opening_file()));
    hy::AccountSnapshot read{};
    EXPECT_EQ(store->opening_snapshot(read), hy::OpeningReadResult::Missing);
}

TEST_F(OpeningSnapshotTest, AMissingOpeningLeavesTheReconcilerBlockingRiskIncrease) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->append_execution(make_event()), hy::LedgerAppendResult::Applied);
    hy::AccountSnapshot read{};
    ASSERT_EQ(store->opening_snapshot(read), hy::OpeningReadResult::Missing);
    // `read` is untouched, i.e. "never fetched": the report cannot be clean.
    const std::vector<hy::OrderRecord> none;
    const auto report = hy::reconcile_spot_ledger(
        {store->projection(), none, read, snapshot(2'000, {{"USDT", 1}}), 0});
    EXPECT_TRUE(report.block_risk_increase());
}

TEST_F(OpeningSnapshotTest, TamperedOrForeignOrLeftoverFilesFailClosedAndAreNeverOverwritten) {
    {
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    }
    const auto original = read_file(opening_file());

    // Another account's store over the same files.
    {
        auto foreign = make_store(43);
        EXPECT_FALSE(foreign->recover());
        EXPECT_EQ(foreign->status(), hy::DurableLedgerStatus::Corrupt);
        EXPECT_EQ(foreign->record_opening_snapshot(opening()), hy::OpeningRecordResult::NotReady);
    }
    EXPECT_EQ(read_file(opening_file()), original);

    // One flipped byte in an asset total.
    {
        auto tampered = original;
        tampered[60] ^= 0x01;
        std::ofstream out(opening_file(), std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(tampered.data()), static_cast<std::streamsize>(tampered.size()));
    }
    {
        auto store = make_store();
        EXPECT_FALSE(store->recover());
        EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Corrupt);
    }
    {
        std::ofstream out(opening_file(), std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(original.data()), static_cast<std::streamsize>(original.size()));
    }

    // A temporary left by a write that never completed.
    {
        std::ofstream out(opening_file() + ".tmp", std::ios::binary);
        out.write("partial", 7);
    }
    {
        auto store = make_store();
        EXPECT_FALSE(store->recover());
        EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Corrupt);
    }
    std::filesystem::remove(opening_file() + ".tmp");

    // With the files restored, the same store recovers and still reads the original.
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    hy::AccountSnapshot read{};
    EXPECT_EQ(store->opening_snapshot(read), hy::OpeningReadResult::Ok);
    EXPECT_EQ(read_file(opening_file()), original);
}

TEST_F(OpeningSnapshotTest, AnOpeningFileWithoutItsLedgerFailsClosed) {
    {
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
    }
    std::filesystem::remove(hy::DurableSpotLedgerStore::wal_path(audit_path()));
    std::filesystem::remove(hy::DurableSpotLedgerStore::wal_tip_path(audit_path()));
    std::filesystem::remove(hy::DurableSpotLedgerStore::checkpoint_path(audit_path()));
    auto store = make_store();
    EXPECT_FALSE(store->recover());
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Corrupt);
}

TEST_F(OpeningSnapshotTest, AFullSnapshotOfEveryAssetSlotRoundTrips) {
    std::vector<std::string> names;
    std::vector<hy::AssetBalanceInput> assets;
    for (std::size_t i = 0; i < hy::kMaxAssets; ++i) names.push_back("A" + std::to_string(i));
    for (std::size_t i = 0; i < names.size(); ++i) {
        assets.push_back({names[i], static_cast<std::int64_t>(i + 1) * kOne, 0});
    }
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->record_opening_snapshot(snapshot(77, assets, false)), hy::OpeningRecordResult::Recorded);
    store.reset();
    store = make_store();
    ASSERT_TRUE(store->recover());
    hy::AccountSnapshot read{};
    ASSERT_EQ(store->opening_snapshot(read), hy::OpeningReadResult::Ok);
    EXPECT_EQ(read.asset_count(), hy::kMaxAssets);
    EXPECT_FALSE(read.can_trade());
    EXPECT_EQ(read.timestamp_ms(), 77);
    std::int64_t total = 0;
    ASSERT_NE(read.find("A31"), nullptr);
    ASSERT_TRUE(read.find("A31")->total(total));
    EXPECT_EQ(total, 32 * kOne);
}

// Recorded opening, a fill, a restart: the reconciler gets its baseline from the store itself.
TEST_F(OpeningSnapshotTest, TheReconcilerUsesTheStoredOpeningAfterARestart) {
    {
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        ASSERT_EQ(store->record_opening_snapshot(snapshot(1'000, {{"USDT", 10'000 * kOne}, {"BNB", kOne}})),
                  hy::OpeningRecordResult::Recorded);
        ASSERT_EQ(store->append_execution(make_event()), hy::LedgerAppendResult::Applied);
    }
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    hy::AccountSnapshot read{};
    ASSERT_EQ(store->opening_snapshot(read), hy::OpeningReadResult::Ok);
    hy::OrderRecord record{};
    record.client_order_id = hy::make_client_order_id(1'700'000'000'000, 1, 0);
    record.exchange_order_id = 9001;
    record.filled_qty_ticks = 1'000;
    const std::vector<hy::OrderRecord> records{record};
    const auto current = snapshot(2'000, {{"BTC", kOne}, {"USDT", 10'000 * kOne - 100 * kOne}, {"BNB", kOne - 100}});
    EXPECT_TRUE(hy::reconcile_spot_ledger({store->projection(), records, read, current, 0}).consistent());
    // A deposit after opening shows up -- it is not absorbed into the baseline.
    const auto deposited = snapshot(2'000, {{"BTC", kOne}, {"USDT", 10'000 * kOne - 100 * kOne + 7}, {"BNB", kOne - 100}});
    EXPECT_FALSE(hy::reconcile_spot_ledger({store->projection(), records, read, deposited, 0}).consistent());
}

}  // namespace
