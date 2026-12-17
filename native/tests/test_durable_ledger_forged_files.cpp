// SPDX-License-Identifier: proprietary
// LEDGER-01 mutation sweep (docs/MUTATION_SWEEP.md): the durable ledger reads its files defensively, and most of those checks sit in front of the MAC check, so a
// file damaged by chance fails the MAC whatever the field checks do and the other tests (one flipped byte) never reach them. Here the damage is made on
// purpose by someone who holds the key: a field is changed and the MAC is computed again with the store's key. The ledger must still refuse the file, each
// time for the one field that is wrong.
#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>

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

hy::CanonicalSpotExecution fill(std::int64_t order_id, std::int64_t trade_id) {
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
    e.cumulative_filled_qty_ticks = 1'000;
    e.last_quote_qty_ticks = 1'000'000;
    e.cumulative_quote_qty_ticks = 1'000'000;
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
    EXPECT_EQ(hy::make_account_snapshot(1'000, true, std::vector<hy::AssetBalanceInput>{{"USDT", 10'000 * kOne}, {"BNB", kOne, 5}}, out),
              hy::AccountSnapshotError::None);
    return out;
}

using Bytes = std::vector<unsigned char>;

void put_u64(Bytes& bytes, std::size_t offset, std::uint64_t value) {
    for (std::size_t i = 0; i < 8; ++i) bytes[offset + i] = static_cast<unsigned char>((value >> (8U * i)) & 0xFFU);
}

constexpr std::size_t kMagic = 8;

class ForgedFilesTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-forged-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
        std::filesystem::create_directories(directory_);
        std::array<std::byte, hy::kKekSize> kek{};
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x20 + i);
        keys_ = std::make_unique<hy::KeyRing>(kek);
        for (std::size_t i = 0; i < key_.size(); ++i) key_[i] = static_cast<std::byte>(0x41 + i);
        hy::WrappedKeyRecord wrapped{};
        ASSERT_EQ(keys_->add_key(1, key_, wrapped), hy::KeyRingAddStatus::Ok);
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
    std::string opening_file() const { return hy::DurableSpotLedgerStore::opening_path(audit_path()); }
    std::string seed_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::seed_path(audit_path(), epoch); }
    std::string wal_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::wal_path(audit_path(), epoch); }

    static Bytes read_file(const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    static void write_file(const std::string& path, const Bytes& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }

    // The store's MAC over `length` bytes of `bytes`, written at `at`.
    void sign(Bytes& bytes, std::size_t length, std::size_t at) const {
        std::vector<std::byte> content(length);
        std::memcpy(content.data(), bytes.data(), length);
        const auto digest = hy::crypto::hmac_sha256(std::span<const std::byte>(key_.data(), key_.size()), std::span<const std::byte>(content));
        std::memcpy(bytes.data() + at, digest.bytes.data(), hy::kMacLen);
    }
    // A record whose MAC is its last kMacLen bytes (the opening snapshot and the epoch seed).
    void resign_trailing(Bytes& bytes) const { sign(bytes, bytes.size() - hy::kMacLen, bytes.size() - hy::kMacLen); }

    // True when a fresh store accepts the files as they are on disk now.
    bool recovers() const {
        auto store = make_store();
        return store->recover();
    }
    hy::DurableLedgerStatus recover_status() const {
        auto store = make_store();
        (void)store->recover();
        return store->status();
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
    std::array<std::byte, hy::kKeyBlockSize> key_{};
};

// ---- the opening snapshot --------------------------------------------------------------------------------------------------------------------

// magic 8 | version | environment | can_trade | count | account u64 | uuid_lo u64 | uuid_hi u64 | time i64 | slots (name 16, total i64) | key id u32 | MAC
constexpr std::size_t kOpVersion = 8, kOpEnvironment = 9, kOpCanTrade = 10, kOpCount = 11, kOpAccount = 12, kOpUuidLo = 20, kOpUuidHi = 28, kOpTime = 36,
                      kOpSlots = 44, kOpSlotSize = hy::kSpotLedgerOpeningSlotSize;

class ForgedOpeningTest : public ForgedFilesTest {
protected:
    void SetUp() override {
        ForgedFilesTest::SetUp();
        {
            auto store = make_store();
            ASSERT_TRUE(store->recover());
            ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
        }
        original_ = read_file(opening_file());
        ASSERT_EQ(original_.size(), hy::kSpotLedgerOpeningSize);
    }
    // The file after `tweak`, signed again with the store's key.
    template <class Tweak>
    bool accepted_after(Tweak&& tweak) {
        auto bytes = original_;
        tweak(bytes);
        resign_trailing(bytes);
        write_file(opening_file(), bytes);
        const bool ok = recovers();
        write_file(opening_file(), original_);
        return ok;
    }
    Bytes original_;
};

TEST_F(ForgedOpeningTest, TheSigningHelperReproducesTheStoresOwnMac) {
    auto bytes = original_;
    resign_trailing(bytes);
    EXPECT_EQ(bytes, original_);
    EXPECT_TRUE(accepted_after([](Bytes&) {}));
}

TEST_F(ForgedOpeningTest, ASignedFileWithAWrongHeaderFieldIsRefused) {
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[0] ^= 0x01; }));  // magic
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kMagic - 1] ^= 0x01; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kOpVersion] = 0; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kOpVersion] = 2; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kOpEnvironment] ^= 0x01; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kOpCanTrade] = 2; }));
    EXPECT_TRUE(accepted_after([](Bytes& b) { b[kOpCanTrade] = 0; }));  // 0 and 1 are the two legal values
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kOpCount] = static_cast<unsigned char>(hy::kMaxAssets + 1); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kOpAccount, 43); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kOpUuidLo, 12); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kOpUuidHi, 1); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kOpTime, 0); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kOpTime, static_cast<std::uint64_t>(-1)); }));
    EXPECT_TRUE(accepted_after([](Bytes& b) { put_u64(b, kOpTime, 1); }));
    // the key id sits right before the MAC
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[b.size() - hy::kMacLen - 4] ^= 0x01; }));
}

TEST_F(ForgedOpeningTest, ASignedFileWithAWrongAssetSlotIsRefused) {
    const auto name = [](std::size_t slot) { return kOpSlots + slot * kOpSlotSize; };
    const auto total = [&](std::size_t slot) { return name(slot) + hy::kLedgerAssetNameLen; };
    // the recorded snapshot has two assets: slots 0 and 1 are in use, the rest are empty
    EXPECT_FALSE(accepted_after([&](Bytes& b) { std::memset(&b[name(0)], 0, hy::kLedgerAssetNameLen); }));  // an unnamed asset in use
    EXPECT_FALSE(accepted_after([&](Bytes& b) { std::memset(&b[name(0)], 'A', hy::kLedgerAssetNameLen); }));  // a name without its terminator
    EXPECT_FALSE(accepted_after([&](Bytes& b) { b[name(0) + 9] = 'X'; }));                                   // bytes behind the terminator
    EXPECT_FALSE(accepted_after([&](Bytes& b) { put_u64(b, total(1), static_cast<std::uint64_t>(-1)); }));    // a negative total
    EXPECT_TRUE(accepted_after([&](Bytes& b) { put_u64(b, total(1), 0); }));                                  // an asset the account holds none of
    EXPECT_TRUE(accepted_after([&](Bytes& b) { put_u64(b, total(1), 1); }));
    EXPECT_FALSE(accepted_after([&](Bytes& b) { b[name(2)] = 'A'; }));                                       // an unused slot with a name
    EXPECT_FALSE(accepted_after([&](Bytes& b) { b[name(hy::kMaxAssets - 1)] = 'A'; }));
    EXPECT_FALSE(accepted_after([&](Bytes& b) { put_u64(b, total(2), 1); }));                                 // an unused slot with a total
    EXPECT_FALSE(accepted_after([&](Bytes& b) { put_u64(b, total(hy::kMaxAssets - 1), 1); }));
    EXPECT_FALSE(accepted_after([&](Bytes& b) { b[name(2) + 5] = 'X'; }));                                    // garbage in an unused name
}

TEST_F(ForgedOpeningTest, ASignedFileOfTheWrongSizeIsRefused) {
    auto longer = original_;
    longer.push_back(0);
    write_file(opening_file(), longer);
    EXPECT_FALSE(recovers());
    auto shorter = original_;
    shorter.pop_back();
    write_file(opening_file(), shorter);
    EXPECT_FALSE(recovers());
    write_file(opening_file(), original_);
    EXPECT_TRUE(recovers());
}

// ---- the epoch seed --------------------------------------------------------------------------------------------------------------------------

// magic 8 | version | environment | order count | reserved | fence count lo, hi | reserved | reserved | account | uuid_lo | uuid_hi | epoch | ...
constexpr std::size_t kSdVersion = 8, kSdEnvironment = 9, kSdOrderCount = 10, kSdReservedA = 11, kSdFencesLo = 12, kSdFencesHi = 13, kSdReservedB = 14,
                      kSdReservedC = 15, kSdAccount = 16, kSdUuidLo = 24, kSdUuidHi = 32, kSdEpoch = 40;

class ForgedSeedTest : public ForgedFilesTest {
protected:
    void SetUp() override {
        ForgedFilesTest::SetUp();
        {
            auto store = make_store();
            ASSERT_TRUE(store->recover());
            ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
            ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
            ASSERT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::Applied);
            ASSERT_EQ(store->rotate_epoch(std::span<const std::int64_t>{}, kNow), hy::RotationResult::Rotated);
        }
        original_ = read_file(seed_file(1));
        ASSERT_EQ(original_.size(), hy::kSpotLedgerSeedSize);
    }
    template <class Tweak>
    bool accepted_after(Tweak&& tweak) {
        auto bytes = original_;
        tweak(bytes);
        resign_trailing(bytes);
        write_file(seed_file(1), bytes);
        const bool ok = recovers();
        write_file(seed_file(1), original_);
        return ok;
    }
    Bytes original_;
};

TEST_F(ForgedSeedTest, TheSigningHelperReproducesTheStoresOwnMac) {
    auto bytes = original_;
    resign_trailing(bytes);
    EXPECT_EQ(bytes, original_);
    EXPECT_TRUE(accepted_after([](Bytes&) {}));
}

TEST_F(ForgedSeedTest, ASignedSeedWithAWrongHeaderFieldIsRefused) {
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[0] ^= 0x01; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kMagic - 1] ^= 0x01; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kSdVersion] = 1; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kSdVersion] = 3; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kSdEnvironment] ^= 0x01; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kSdReservedA] = 1; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kSdReservedB] = 1; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kSdReservedC] = 1; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kSdOrderCount] = static_cast<unsigned char>(hy::kLedgerMaxOrders + 1); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) {
        b[kSdFencesLo] = static_cast<unsigned char>((hy::kLedgerMaxFences + 1) & 0xFFU);
        b[kSdFencesHi] = static_cast<unsigned char>((hy::kLedgerMaxFences + 1) >> 8U);
    }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kSdAccount, 43); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kSdUuidLo, 12); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kSdUuidHi, 1); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kSdEpoch, 2); }));  // a seed names the epoch it starts, and it is read for epoch 1
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kSdEpoch, 0); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[b.size() - hy::kMacLen - 4] ^= 0x01; }));  // the key id
}

TEST_F(ForgedSeedTest, ASeedOfTheWrongSizeIsRefused) {
    auto longer = original_;
    longer.push_back(0);
    write_file(seed_file(1), longer);
    EXPECT_FALSE(recovers());
    auto shorter = original_;
    shorter.pop_back();
    write_file(seed_file(1), shorter);
    EXPECT_FALSE(recovers());
    write_file(seed_file(1), original_);
    EXPECT_TRUE(recovers());
}

}  // namespace
