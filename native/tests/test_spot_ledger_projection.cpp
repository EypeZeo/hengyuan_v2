// LEDGER-01: canonical spot execution projection and its real WAL recovery.
#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>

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

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

hy::CanonicalSpotExecution make_event(std::int64_t trade_id = 1, std::int64_t order_id = 9001,
                                      hy::OrderSide side = hy::OrderSide::Buy) {
    hy::CanonicalSpotExecution e{};
    e.event_time_ms = 1'700'000'000'000;
    e.trade_id = trade_id;
    e.exchange_order_id = order_id;
    e.symbol_id = 0;
    e.side = side;
    e.price_scale = 2;
    e.qty_scale = 3;
    e.quote_scale = 4;
    e.commission_scale = 8;
    e.last_price_ticks = 10'000;             // 100.00
    e.last_fill_qty_ticks = 1'000;           // 1.000
    e.cumulative_filled_qty_ticks = 1'000;
    e.last_quote_qty_ticks = 1'000'000;      // 100.0000
    e.cumulative_quote_qty_ticks = 1'000'000;
    e.commission_ticks = 100;                // 0.00000100 BNB
    e.client_order_id = hy::make_client_order_id(1'700'000'000'000, 1, 0);
    std::memcpy(e.symbol, "BTCUSDT", 8);
    std::memcpy(e.base_asset, "BTC", 4);
    std::memcpy(e.quote_asset, "USDT", 5);
    std::memcpy(e.commission_asset, "BNB", 4);
    return e;
}

hy::CanonicalSpotExecution second_fill(const hy::CanonicalSpotExecution& first) {
    auto second = first;
    second.trade_id = 2;
    second.cumulative_filled_qty_ticks = 2 * first.last_fill_qty_ticks;
    second.cumulative_quote_qty_ticks = 2 * first.last_quote_qty_ticks;
    return second;
}

TEST(SpotLedgerProjection, BuySellAndActualCommissionArePostedOnce) {
    hy::SpotLedgerProjection ledger;
    const auto buy = make_event();
    ASSERT_EQ(ledger.apply(buy), hy::LedgerApplyResult::Applied);
    EXPECT_EQ(ledger.balance_of("BTC"), 100'000'000);
    EXPECT_EQ(ledger.balance_of("USDT"), -10'000'000'000);
    EXPECT_EQ(ledger.balance_of("BNB"), -100);

    EXPECT_EQ(ledger.apply(buy), hy::LedgerApplyResult::AlreadyApplied);
    EXPECT_EQ(ledger.event_count(), 1u);
    EXPECT_EQ(ledger.balance_of("BTC"), 100'000'000);

    auto sell = make_event(2, 9002, hy::OrderSide::Sell);
    ASSERT_EQ(ledger.apply(sell), hy::LedgerApplyResult::Applied);
    EXPECT_EQ(ledger.balance_of("BTC"), 0);
    EXPECT_EQ(ledger.balance_of("USDT"), 0);
    EXPECT_EQ(ledger.balance_of("BNB"), -200);
}

TEST(SpotLedgerProjection, SameTradeIdWithDifferentContentIsAConflictNotASecondFill) {
    hy::SpotLedgerProjection ledger;
    const auto first = make_event();
    ASSERT_EQ(ledger.apply(first), hy::LedgerApplyResult::Applied);
    auto conflict = first;
    ++conflict.commission_ticks;
    EXPECT_EQ(ledger.apply(conflict), hy::LedgerApplyResult::DuplicateConflict);
    EXPECT_EQ(ledger.balance_of("BTC"), 100'000'000);
    EXPECT_EQ(ledger.balance_of("BNB"), -100);
    EXPECT_EQ(ledger.event_count(), 1u);
}

TEST(SpotLedgerProjection, MissingOrOutOfOrderCumulativeFillIsRejected) {
    hy::SpotLedgerProjection ledger;
    auto first = make_event();
    first.cumulative_filled_qty_ticks = 2'000;
    EXPECT_EQ(ledger.apply(first), hy::LedgerApplyResult::CumulativeGap);
    EXPECT_EQ(ledger.event_count(), 0u);

    const auto valid = make_event();
    ASSERT_EQ(ledger.apply(valid), hy::LedgerApplyResult::Applied);
    auto older = make_event(2);
    older.cumulative_filled_qty_ticks = 500;
    older.last_fill_qty_ticks = 500;
    older.cumulative_quote_qty_ticks = 500'000;
    older.last_quote_qty_ticks = 500'000;
    EXPECT_EQ(ledger.apply(older), hy::LedgerApplyResult::CumulativeGap);
    EXPECT_EQ(ledger.event_count(), 1u);
}

TEST(SpotLedgerProjection, CommissionUsesTheReportedAssetNotAFeeRateAssumption) {
    hy::SpotLedgerProjection ledger;
    auto event = make_event();
    std::memcpy(event.commission_asset, "BTC\0", 4);
    ASSERT_EQ(ledger.apply(event), hy::LedgerApplyResult::Applied);
    EXPECT_EQ(ledger.balance_of("BTC"), 100'000'000 - 100);
    EXPECT_EQ(ledger.balance_of("BNB"), 0);
}

TEST(SpotLedgerProjection, NonRepresentableQuantumAndEmbeddedGarbageFailClosed) {
    hy::SpotLedgerProjection ledger;
    auto event = make_event();
    event.qty_scale = 10;
    event.quote_scale = 10;
    event.last_price_ticks = 100;
    event.last_fill_qty_ticks = 1;
    event.cumulative_filled_qty_ticks = 1;
    event.last_quote_qty_ticks = 1;
    event.cumulative_quote_qty_ticks = 1;
    EXPECT_EQ(ledger.apply(event), hy::LedgerApplyResult::ArithmeticOverflow);
    EXPECT_EQ(ledger.event_count(), 0u);

    event = make_event();
    event.commission_asset[1] = '\0';
    event.commission_asset[2] = 'X';
    EXPECT_EQ(ledger.apply(event), hy::LedgerApplyResult::InvalidEvent);
}

class DurableSpotLedgerTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-ledger-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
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

    hy::DurableSpotLedgerConfig config() const {
        return hy::DurableSpotLedgerConfig{(directory_ / "audit.log").string(), hy::StoreEnvironment::Testnet,
                                           42, 11, 31, 1};
    }

    std::unique_ptr<hy::DurableSpotLedgerStore> make_store() const {
        return std::make_unique<hy::DurableSpotLedgerStore>(config(), *keys_);
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
};

TEST_F(DurableSpotLedgerTest, FreshStoreInitializesAndRecoversEmptyProjection) {
    auto first = make_store();
    ASSERT_TRUE(first->recover());
    EXPECT_EQ(first->projection().event_count(), 0u);
    const auto initial_hash = first->projection().state_hash();
    first.reset();
    auto second = make_store();
    ASSERT_TRUE(second->recover());
    EXPECT_EQ(second->projection().event_count(), 0u);
    EXPECT_EQ(second->projection().state_hash(), initial_hash);
}

TEST_F(DurableSpotLedgerTest, DuplicateAndConflictingEventsNeverReachTheWalTwice) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    const auto event = make_event();
    EXPECT_EQ(store->append_execution(event), hy::LedgerAppendResult::Applied);
    EXPECT_EQ(store->append_execution(event), hy::LedgerAppendResult::AlreadyApplied);
    EXPECT_EQ(store->wal_sequence(), 1u);
    EXPECT_EQ(store->projection().balance_of("BTC"), 100'000'000);

    auto conflict = event;
    ++conflict.commission_ticks;
    EXPECT_EQ(store->append_execution(conflict), hy::LedgerAppendResult::Rejected);
    EXPECT_EQ(store->wal_sequence(), 1u);
    EXPECT_EQ(store->projection().balance_of("BNB"), -100);
}

TEST_F(DurableSpotLedgerTest, BeforeWalAppendCrashLeavesNoEvent) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::BeforeWalAppend);
    EXPECT_EQ(store->append_execution(make_event()), hy::LedgerAppendResult::CrashInjected);
    store.reset();

    auto recovered = make_store();
    ASSERT_TRUE(recovered->recover());
    EXPECT_EQ(recovered->projection().event_count(), 0u);
    EXPECT_EQ(recovered->projection().balance_of("BTC"), 0);
}

TEST_F(DurableSpotLedgerTest, EveryPostWriteCrashPointReplaysExactlyOnce) {
    const hy::LedgerCrashPoint points[] = {
        hy::LedgerCrashPoint::AfterWalAppendBeforeTip,
        hy::LedgerCrashPoint::AfterWalTipBeforeProjection,
        hy::LedgerCrashPoint::AfterProjectionBeforeCheckpoint,
        hy::LedgerCrashPoint::AfterCheckpoint,
    };
    for (const auto point : points) {
        SCOPED_TRACE(static_cast<unsigned>(point));
        const auto base_directory = directory_;
        directory_ = base_directory / ("case-" + std::to_string(static_cast<unsigned>(point)));
        std::filesystem::create_directories(directory_);
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        hy::DurableSpotLedgerTestHooks::crash_at(point);
        EXPECT_EQ(store->append_execution(make_event()), hy::LedgerAppendResult::CrashInjected);
        store.reset();

        auto recovered = make_store();
        ASSERT_TRUE(recovered->recover()) << "recovery status=" << static_cast<unsigned>(recovered->status());
        EXPECT_EQ(recovered->projection().event_count(), 1u);
        EXPECT_EQ(recovered->projection().balance_of("BTC"), 100'000'000);
        EXPECT_EQ(recovered->projection().balance_of("USDT"), -10'000'000'000);
        EXPECT_EQ(recovered->projection().balance_of("BNB"), -100);
        recovered.reset();

        auto again = make_store();
        ASSERT_TRUE(again->recover());
        EXPECT_EQ(again->projection().event_count(), 1u);
        EXPECT_EQ(again->projection().balance_of("BTC"), 100'000'000);
        again.reset();
        directory_ = base_directory;
    }
}

// Recovery must leave the WAL tip anchored so that the NEXT append, and a second crash on top of
// it, still recover: a stale tip left behind by recovery would make the second crash look corrupt.
TEST_F(DurableSpotLedgerTest, EveryCrashPointAcceptsTheNextEventAndSurvivesASecondCrash) {
    const hy::LedgerCrashPoint points[] = {
        hy::LedgerCrashPoint::AfterWalAppendBeforeTip,
        hy::LedgerCrashPoint::AfterWalTipBeforeProjection,
        hy::LedgerCrashPoint::AfterProjectionBeforeCheckpoint,
        hy::LedgerCrashPoint::AfterCheckpoint,
    };
    const auto base_directory = directory_;
    for (const auto first_point : points) {
        for (const auto second_point : points) {
            SCOPED_TRACE(std::to_string(static_cast<unsigned>(first_point)) + "/" +
                         std::to_string(static_cast<unsigned>(second_point)));
            directory_ = base_directory / ("case-" + std::to_string(static_cast<unsigned>(first_point)) + "-" +
                                           std::to_string(static_cast<unsigned>(second_point)));
            std::filesystem::create_directories(directory_);
            const auto first = make_event();
            const auto second = second_fill(first);

            auto store = make_store();
            ASSERT_TRUE(store->recover());
            hy::DurableSpotLedgerTestHooks::crash_at(first_point);
            ASSERT_EQ(store->append_execution(first), hy::LedgerAppendResult::CrashInjected);
            store.reset();

            store = make_store();
            ASSERT_TRUE(store->recover()) << "status=" << static_cast<unsigned>(store->status());
            // The crashed event is already durable: replaying it is a no-op, never a second posting.
            EXPECT_EQ(store->append_execution(first), hy::LedgerAppendResult::AlreadyApplied);
            hy::DurableSpotLedgerTestHooks::crash_at(second_point);
            ASSERT_EQ(store->append_execution(second), hy::LedgerAppendResult::CrashInjected);
            store.reset();

            store = make_store();
            ASSERT_TRUE(store->recover()) << "status=" << static_cast<unsigned>(store->status());
            EXPECT_EQ(store->projection().event_count(), 2u);
            EXPECT_EQ(store->projection().balance_of("BTC"), 200'000'000);
            EXPECT_EQ(store->append_execution(second), hy::LedgerAppendResult::AlreadyApplied);
            store.reset();
        }
    }
    directory_ = base_directory;
}

TEST_F(DurableSpotLedgerTest, OutOfOrderEventIsRejectedAndNeverReachesTheWal) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    const auto first = make_event();
    const auto second = second_fill(first);
    // The second fill arriving first has a cumulative quantity with no predecessor.
    EXPECT_EQ(store->append_execution(second), hy::LedgerAppendResult::Rejected);
    EXPECT_EQ(store->wal_sequence(), 0u);
    EXPECT_EQ(store->append_execution(first), hy::LedgerAppendResult::Applied);
    EXPECT_EQ(store->append_execution(second), hy::LedgerAppendResult::Applied);
    store.reset();

    auto recovered = make_store();
    ASSERT_TRUE(recovered->recover());
    EXPECT_EQ(recovered->wal_sequence(), 2u);
    EXPECT_EQ(recovered->projection().balance_of("BTC"), 200'000'000);
}

TEST_F(DurableSpotLedgerTest, TornTailIsDiscardedBeforeTheNextCompleteEvent) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->append_execution(make_event()), hy::LedgerAppendResult::Applied);
    store.reset();

    {
        std::ofstream out(config().audit_log_path + ".ledger.wal", std::ios::binary | std::ios::app);
        const std::vector<unsigned char> torn(64, 0xA5);
        out.write(reinterpret_cast<const char*>(torn.data()), static_cast<std::streamsize>(torn.size()));
        ASSERT_TRUE(out.good());
    }
    auto recovered = make_store();
    ASSERT_TRUE(recovered->recover());
    EXPECT_EQ(recovered->recovered_torn_bytes(), 64u);
    EXPECT_EQ(recovered->projection().event_count(), 1u);
    EXPECT_EQ(recovered->projection().balance_of("BTC"), 100'000'000);

    const auto second = second_fill(make_event());
    EXPECT_EQ(recovered->append_execution(second), hy::LedgerAppendResult::Applied);
    EXPECT_EQ(recovered->projection().event_count(), 2u);
    EXPECT_EQ(recovered->projection().balance_of("BTC"), 200'000'000);
}

TEST_F(DurableSpotLedgerTest, MissingOrTamperedCheckpointFailsClosedWithoutOverwritingIt) {
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    ASSERT_EQ(store->append_execution(make_event()), hy::LedgerAppendResult::Applied);
    store.reset();

    const auto checkpoint = hy::DurableSpotLedgerStore::checkpoint_path(config().audit_log_path);
    std::vector<unsigned char> original;
    {
        std::ifstream in(checkpoint, std::ios::binary);
        original.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    ASSERT_FALSE(original.empty());
    {
        std::ofstream out(checkpoint, std::ios::binary | std::ios::trunc);
        out.write("bad checkpoint", 14);
    }
    auto corrupt = make_store();
    EXPECT_FALSE(corrupt->recover());
    EXPECT_EQ(corrupt->status(), hy::DurableLedgerStatus::Corrupt);
    corrupt.reset();
    {
        // The unrecognised checkpoint is evidence: recovery must not have replaced it.
        std::ifstream in(checkpoint, std::ios::binary);
        const std::string after((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(after, "bad checkpoint");
    }

    std::filesystem::remove(checkpoint);
    auto missing = make_store();
    EXPECT_FALSE(missing->recover());
    EXPECT_EQ(missing->status(), hy::DurableLedgerStatus::Corrupt);
}

TEST_F(DurableSpotLedgerTest, SecondWriterCannotRecoverTheSameWal) {
    auto first = make_store();
    ASSERT_TRUE(first->recover());
    auto second = make_store();
    EXPECT_FALSE(second->recover());
    EXPECT_EQ(second->status(), hy::DurableLedgerStatus::Corrupt);
}

}  // namespace
