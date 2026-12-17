// SPDX-License-Identifier: proprietary
// LEDGER-01 mutation sweep (docs/MUTATION_SWEEP.md): the durable ledger reads its files defensively, and most of those checks sit in front of the MAC check, so a
// file damaged by chance fails the MAC whatever the field checks do and the other tests (one flipped byte) never reach them. Here the damage is made on
// purpose by someone who holds the key: a field is changed and the MAC is computed again with the store's key. The ledger must still refuse the file, each
// time for the one field that is wrong.
#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>

#include "durable_log_store_test_hooks.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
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
        std::error_code stale;
        std::filesystem::remove_all(directory_, stale);  // a directory a killed run left behind under a reused process id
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
    std::string tip_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::wal_tip_path(audit_path(), epoch); }
    std::string checkpoint_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::checkpoint_path(audit_path(), epoch); }
    // Windows refuses a delete or an overwrite now and then for a few milliseconds (a handle another process, a scanner or the indexer still holds), and a
    // file that is half removed or half written would be refused by the ledger for that alone. A removed file also stays "delete pending" for a moment,
    // during which its name cannot be created again (a store starting afresh would fail to write its tip there). So the removal is retried until the name
    // can be created again, and the writer until the file reads back as asked.
    static void remove_file(const std::string& path) {
        for (int attempt = 0; attempt < 500; ++attempt) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            if (!std::filesystem::exists(path, ec) && !ec) {
                bool creatable = false;
                {
                    std::ofstream probe(path, std::ios::binary | std::ios::trunc);
                    creatable = probe.is_open();
                }
                std::filesystem::remove(path, ec);
                if (creatable && !std::filesystem::exists(path, ec) && !ec) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    return;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ADD_FAILURE() << "could not remove " << path;
    }
    static Bytes read_file(const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    static void write_file(const std::string& path, const Bytes& bytes) {
        for (int attempt = 0; attempt < 500; ++attempt) {
            {
                std::ofstream out(path, std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            }
            if (read_file(path) == bytes) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ADD_FAILURE() << "could not write " << path;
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

    // An anchor file (tip or checkpoint) is two 512-byte slots, each starting with one record of kSpotLedgerTipSize bytes:
    // magic 8 | version | sequence u64 | state hash u64 | frame MAC 32 | key id u32 | MAC.
    static constexpr std::size_t kSlot = 512, kRecVersion = 8, kRecSequence = 9, kRecStateHash = 17, kRecKeyId = 57, kRecMacContent = 61;
    static std::uint64_t slot_sequence(const Bytes& file, std::size_t slot) {
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(file[slot * kSlot + kRecSequence + i]) << (8U * i);
        return v;
    }
    static std::uint64_t newest_sequence(const std::string& path) {
        const auto file = read_file(path);
        return std::max(slot_sequence(file, 0), slot_sequence(file, 1));
    }
    // The anchor file with only its newest record kept (the other slot is zeros), `tweak` applied to that record, and the record signed again.
    template <class Tweak>
    Bytes forged_anchor(Bytes file, Tweak&& tweak) const {
        const std::size_t keep = slot_sequence(file, 1) > slot_sequence(file, 0) ? 1 : 0;
        Bytes record(file.begin() + static_cast<std::ptrdiff_t>(keep * kSlot),
                     file.begin() + static_cast<std::ptrdiff_t>(keep * kSlot + hy::kSpotLedgerTipSize));
        tweak(record);
        sign(record, kRecMacContent, kRecMacContent);
        std::fill(file.begin(), file.end(), static_cast<unsigned char>(0));
        std::copy(record.begin(), record.end(), file.begin() + static_cast<std::ptrdiff_t>(keep * kSlot));
        return file;
    }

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
constexpr std::size_t kSdPrevSequence = 48, kSdPrevStateHash = 56, kSdPrevMac = 64;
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
    // The seed's MAC is the genesis of its epoch's frame chain, so a seed signed again no longer fits the WAL, tip and checkpoint the epoch already has
    // and would be refused for that alone. Those three are taken away while the seed is tried (the epoch then starts afresh from the seed), so the
    // verdict is the seed's own, and put back afterwards.
    template <class Tweak>
    bool accepted_after(Tweak&& tweak, bool keep_previous_tip = true) {
        auto bytes = original_;
        tweak(bytes);
        resign_trailing(bytes);
        const std::string files[] = {wal_file(1), tip_file(1), checkpoint_file(1)};
        std::vector<Bytes> saved;
        for (const auto& f : files) saved.push_back(read_file(f));
        const Bytes previous_tip = read_file(tip_file(0));
        for (const auto& f : files) remove_file(f);
        if (!keep_previous_tip) remove_file(tip_file(0));
        write_file(seed_file(1), bytes);
        const bool ok = recovers();
        for (const auto& f : files) remove_file(f);
        for (std::size_t i = 0; i < saved.size(); ++i) write_file(files[i], saved[i]);
        write_file(tip_file(0), previous_tip);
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

TEST_F(ForgedSeedTest, TheSeedIsReadByItsOwnMeritsOnceTheEpochHasNoFilesOfItsOwn) {
    EXPECT_TRUE(accepted_after([](Bytes&) {}));
    EXPECT_TRUE(accepted_after([](Bytes& b) { put_u64(b, kSdPrevStateHash, 1); }));  // only the sequence and the MAC of the last frame are linked
}

TEST_F(ForgedSeedTest, ASeedThatDisagreesWithTheClosedEpochsTipIsRefused) {
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kSdPrevSequence, 1); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kSdPrevMac] ^= 0x01; }));
    // with the closed epoch's tip archived away there is nothing to compare against, and the seed's own MAC is all there is
    EXPECT_TRUE(accepted_after([](Bytes& b) { put_u64(b, kSdPrevSequence, 1); }, false));
    EXPECT_TRUE(accepted_after([](Bytes& b) { b[kSdPrevMac] ^= 0x01; }, false));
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

// ---- the frames, tips and checkpoints of an epoch ---------------------------------------------------------------------------------------------

// frame: magic 8 | version | type | 0 | 0 | sequence u64 | time | trade id | order id | symbol id u32 | side | 4 scales | 3 zeros | ... | previous MAC 32 | key id u32 |
// reserved | MAC. The state these tests build is the late-fsync window: one complete frame whose tip never landed and whose checkpoint is still the one of the
// empty ledger, the only state in which a frame can be signed again without the tip and the checkpoint contradicting it.
constexpr std::size_t kFrVersion = 8, kFrType = 9, kFrZeroA = 10, kFrZeroB = 11, kFrSequence = 12, kFrTradeId = 28, kFrSide = 48, kFrZeros = 53,
                      kFrPreviousMac = hy::kSpotLedgerKeyIdOffset - hy::kMacLen, kFrKeyId = hy::kSpotLedgerKeyIdOffset, kFrReserved = hy::kSpotLedgerKeyIdOffset + 4;

class ForgedWalTest : public ForgedFilesTest {
protected:
    void SetUp() override {
        ForgedFilesTest::SetUp();
        {
            auto store = make_store();
            ASSERT_TRUE(store->recover());
            ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
            checkpoint0_ = read_file(checkpoint_file(0));
            ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
        }
        wal_ = read_file(wal_file(0));
        ASSERT_EQ(wal_.size(), hy::kSpotLedgerFrameSize);
        tip_ = read_file(tip_file(0));
    }
    void arrange(const Bytes& wal) const {
        write_file(wal_file(0), wal);
        remove_file(tip_file(0));
        write_file(checkpoint_file(0), checkpoint0_);
    }
    template <class Tweak>
    bool accepted_after(Tweak&& tweak) {
        auto bytes = wal_;
        tweak(bytes);
        sign(bytes, hy::kSpotLedgerMacContentSize, hy::kSpotLedgerMacOffset);
        arrange(bytes);
        const bool ok = recovers();
        arrange(wal_);
        return ok;
    }
    Bytes wal_, tip_, checkpoint0_;
};

TEST_F(ForgedWalTest, TheLateFsyncWindowRecoversAndAnchorsTheTipAgain) {
    EXPECT_TRUE(accepted_after([](Bytes&) {}));
    arrange(wal_);
    auto store = make_store();
    const bool first = store->recover();
    ASSERT_TRUE(first) << static_cast<int>(store->status());
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_EQ(newest_sequence(tip_file(0)), 1U);
    EXPECT_EQ(newest_sequence(checkpoint_file(0)), 1U);
    EXPECT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::Applied);
}

TEST_F(ForgedWalTest, ASignedFrameWithAWrongHeaderFieldIsRefused) {
    EXPECT_TRUE(accepted_after([](Bytes& b) { put_u64(b, kFrTradeId, 77); }));  // a different but legal fill is a legal frame
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[0] ^= 0x01; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[7] ^= 0x01; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrVersion] = 0; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrVersion] = 2; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrType] = 0; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrType] = 2; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrZeroA] = 1; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrZeroB] = 1; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kFrSequence, 2); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { put_u64(b, kFrSequence, 0); }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrPreviousMac] ^= 0x01; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrKeyId] ^= 0x01; }));
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrReserved] = 1; }));
}

TEST_F(ForgedWalTest, ASignedFrameThatIsNotACanonicalExecutionIsRefused) {
    EXPECT_FALSE(accepted_after([](Bytes& b) { b[kFrSide] = 7; }));
}

TEST_F(ForgedWalTest, TheSigningHelperReproducesTheFramesOwnMac) {
    auto bytes = wal_;
    sign(bytes, hy::kSpotLedgerMacContentSize, hy::kSpotLedgerMacOffset);
    EXPECT_EQ(bytes, wal_);
}

TEST_F(ForgedWalTest, TheReservedBytesOfAWrittenFrameAreZero) {
    for (const std::size_t at : {kFrZeroA, kFrZeroB, kFrZeros, kFrZeros + 1, kFrZeros + 2, kFrReserved}) EXPECT_EQ(wal_[at], 0) << "byte " << at;
    EXPECT_EQ(wal_[kFrVersion], 1);
    EXPECT_EQ(wal_[kFrType], 1);
}

class ForgedAnchorTest : public ForgedFilesTest {
protected:
    void SetUp() override {
        ForgedFilesTest::SetUp();
        {
            auto store = make_store();
            ASSERT_TRUE(store->recover());
            ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
            ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
            checkpoint1_ = read_file(checkpoint_file(0));
            ASSERT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::Applied);
        }
        wal_ = read_file(wal_file(0));
        tip_ = read_file(tip_file(0));
        checkpoint2_ = read_file(checkpoint_file(0));
        ASSERT_EQ(wal_.size(), 2 * hy::kSpotLedgerFrameSize);
        ASSERT_EQ(newest_sequence(tip_file(0)), 2U);
        ASSERT_EQ(newest_sequence(checkpoint_file(0)), 2U);
    }
    void restore() const {
        write_file(wal_file(0), wal_);
        write_file(tip_file(0), tip_);
        write_file(checkpoint_file(0), checkpoint2_);
    }
    template <class Tweak>
    bool tip_accepted_after(Tweak&& tweak) {
        write_file(tip_file(0), forged_anchor(tip_, tweak));
        const bool ok = recovers();
        restore();
        return ok;
    }
    template <class Tweak>
    bool checkpoint_accepted_after(Tweak&& tweak) {
        write_file(checkpoint_file(0), forged_anchor(checkpoint1_, tweak));
        const bool ok = recovers();
        restore();
        return ok;
    }
    Bytes wal_, tip_, checkpoint1_, checkpoint2_;
};

TEST_F(ForgedAnchorTest, ASignedTipOrCheckpointWithAWrongVersionOrKeyIdIsRefused) {
    EXPECT_TRUE(tip_accepted_after([](Bytes&) {}));
    EXPECT_FALSE(tip_accepted_after([](Bytes& r) { r[kRecVersion] = 0; }));
    EXPECT_FALSE(tip_accepted_after([](Bytes& r) { r[kRecVersion] = 2; }));
    EXPECT_FALSE(tip_accepted_after([](Bytes& r) { r[kRecKeyId] ^= 0x01; }));
    EXPECT_TRUE(checkpoint_accepted_after([](Bytes&) {}));
    EXPECT_FALSE(checkpoint_accepted_after([](Bytes& r) { r[kRecVersion] = 0; }));
    EXPECT_FALSE(checkpoint_accepted_after([](Bytes& r) { r[kRecKeyId] ^= 0x01; }));
}

TEST_F(ForgedAnchorTest, ACheckpointBehindTheWalWithAWrongStateHashIsRefused) {
    EXPECT_TRUE(checkpoint_accepted_after([](Bytes&) {}));  // a checkpoint one frame behind is the normal crash window
    EXPECT_FALSE(checkpoint_accepted_after([](Bytes& r) { r[kRecStateHash] ^= 0x01; }));
    EXPECT_FALSE(checkpoint_accepted_after([](Bytes& r) { r[kRecStateHash + 7] ^= 0x80; }));
}

TEST_F(ForgedAnchorTest, ACheckpointBehindTheWalIsBroughtForwardAndOneInStepIsLeftAlone) {
    const auto in_step = read_file(checkpoint_file(0));
    {
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        EXPECT_TRUE(store->retry_checkpoint());  // nothing to retry on a Ready store
    }
    EXPECT_EQ(read_file(checkpoint_file(0)), in_step);
    write_file(checkpoint_file(0), checkpoint1_);
    ASSERT_EQ(newest_sequence(checkpoint_file(0)), 1U);
    EXPECT_TRUE(recovers());
    EXPECT_EQ(newest_sequence(checkpoint_file(0)), 2U);
}

class ForgedStoreTest : public ForgedFilesTest {};

TEST_F(ForgedStoreTest, ATipMissingFromAnEmptyWalIsRefused) {
    {
        auto store = make_store();
        ASSERT_TRUE(store->recover());  // an empty WAL with its tip and checkpoint
    }
    EXPECT_TRUE(recovers());
    remove_file(tip_file(0));
    EXPECT_FALSE(recovers());
}

TEST_F(ForgedStoreTest, AnOversizedWalIsCapacityExceededAndEveryLaterAppendSaysSo) {
    {
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    }
    auto wal = read_file(wal_file(0));
    wal.resize(hy::kSpotLedgerFrameSize * hy::kLedgerMaxEvents + 1, 0);
    write_file(wal_file(0), wal);
    auto store = make_store();
    EXPECT_FALSE(store->recover());
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::CapacityExceeded);
    EXPECT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::CapacityExceeded);
    EXPECT_FALSE(store->retry_checkpoint());
}

TEST_F(ForgedStoreTest, ACorruptStoreRefusesAppendsAndHasNothingToRetry) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
    store.reset();
    auto wal = read_file(wal_file(0));
    wal[0] ^= 0x01;
    write_file(wal_file(0), wal);
    store = make_store();
    EXPECT_FALSE(store->recover());
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Corrupt);
    EXPECT_EQ(store->append_execution(fill(9002, 2)), hy::LedgerAppendResult::Corrupt);
    EXPECT_FALSE(store->retry_checkpoint());
}

TEST_F(ForgedStoreTest, ASeedGapOrAStaleSeedTemporaryDecidesTheEpoch) {
    {
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        ASSERT_EQ(store->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
        ASSERT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::Applied);
        ASSERT_EQ(store->rotate_epoch(std::span<const std::int64_t>{}, kNow), hy::RotationResult::Rotated);
    }
    ASSERT_TRUE(recovers());
    const auto seed = read_file(seed_file(1));
    // epoch 3 on disk with no epoch 2: a gap is not something to guess about
    write_file(seed_file(3), seed);
    EXPECT_FALSE(recovers());
    remove_file(seed_file(3));
    EXPECT_TRUE(recovers());
    // a seed temporary of the next epoch is a write that never completed: removed, and the store opens in epoch 1
    write_file(seed_file(2) + ".tmp", seed);
    EXPECT_TRUE(recovers());
    EXPECT_FALSE(std::filesystem::exists(seed_file(2) + ".tmp"));
    // one that cannot be removed (a directory with something in it) fails closed
    std::filesystem::create_directories(seed_file(2) + ".tmp");
    write_file(seed_file(2) + ".tmp/x", seed);
    EXPECT_FALSE(recovers());
    std::error_code ec;
    std::filesystem::remove_all(seed_file(2) + ".tmp", ec);
    EXPECT_TRUE(recovers());
}

TEST_F(ForgedStoreTest, AnAnchorWriteThatFailsIsNotConfirmed) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    hy::AnchorWriteFailureSeamGuard fail(1);
    EXPECT_EQ(store->append_execution(fill(9001, 1)), hy::LedgerAppendResult::WriteUnconfirmed);
    EXPECT_EQ(store->status(), hy::DurableLedgerStatus::Degraded);
    EXPECT_EQ(hy::DurableLogStoreTestHooks::pending_anchor_write_failures(), 0U);
}

TEST_F(ForgedStoreTest, AConfigWithoutAnIdentityIsRefused) {
    const auto status = [&](hy::StoreEnvironment env, std::uint64_t account, std::uint64_t lo, std::uint64_t hi, std::uint32_t key) {
        hy::DurableSpotLedgerStore store(hy::DurableSpotLedgerConfig{audit_path(), env, account, lo, hi, key}, *keys_);
        return store.recover();
    };
    EXPECT_FALSE(status(static_cast<hy::StoreEnvironment>(99), 42, 11, 31, 1));
    EXPECT_FALSE(status(hy::StoreEnvironment::Testnet, 0, 11, 31, 1));
    EXPECT_FALSE(status(hy::StoreEnvironment::Testnet, 42, 0, 0, 1));
    EXPECT_FALSE(status(hy::StoreEnvironment::Testnet, 42, 11, 31, 0));
    EXPECT_TRUE(status(hy::StoreEnvironment::Testnet, 42, 0, 31, 1));
    EXPECT_TRUE(status(hy::StoreEnvironment::Testnet, 42, 11, 0, 1));
}

}  // namespace
