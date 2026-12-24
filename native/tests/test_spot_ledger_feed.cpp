// SPDX-License-Identifier: proprietary
#include <gtest/gtest.h>
#include <hengyuan/spot_ledger_feed.hpp>
#include <hengyuan/spot_ledger_reconciler.hpp>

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

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

template <std::size_t N>
void put(char (&dst)[N], std::string_view text) {
    std::memset(dst, 0, N);
    std::memcpy(dst, text.data(), text.size());
}

hy::ClientOrderId coid() { return hy::make_client_order_id(1'700'000'000'000, 1, 0); }

// A BUY fill of 1.000 BTCUSDT at 100.00 (price scale 2, qty scale 3, quote scale 4), BNB commission.
hy::UserDataWsEvent fill_event(std::int64_t trade_id = 1, std::string_view cumulative_qty = "1.000",
                               std::string_view cumulative_quote = "100.0000") {
    hy::UserDataWsEvent ev{};
    ev.kind = hy::UserDataEventKind::ExecutionReport;
    ev.exec_type = hy::ExecutionType::Trade;
    ev.event_time_ms = 1'700'000'000'000;
    ev.exchange_order_id = 9001;
    ev.trade_id = trade_id;
    ev.coid = coid();
    ev.side = hy::OrderSide::Buy;
    ev.side_known = true;
    put(ev.last_qty_raw, "1.000");
    put(ev.cumulative_filled_qty_raw, cumulative_qty);
    put(ev.cumulative_quote_qty_raw, cumulative_quote);
    put(ev.last_price_raw, "100.00");
    put(ev.commission_raw, "0.00000100");
    put(ev.commission_asset, "BNB");
    return ev;
}

hy::OrderFillContext orders_with_btc_order() {
    hy::OrderFillContext orders;
    EXPECT_TRUE(orders.track(coid().view(), 0, hy::OrderSide::Buy, 2, 3, 4));
    return orders;
}

std::vector<hy::SpotSymbolIdentity> symbols() {
    hy::SpotSymbolIdentity id{};
    EXPECT_TRUE(hy::make_spot_symbol_identity(0, "BTCUSDT", "BTC", "USDT", id));
    return {id};
}

hy::SpotFeedResult convert(const hy::UserDataWsEvent& ev, const hy::OrderFillContext& orders,
                           const std::vector<hy::SpotSymbolIdentity>& syms, const hy::SpotLedgerProjection& ledger,
                           hy::CanonicalSpotExecution& out) {
    return hy::convert_user_data_fill(ev, orders.find(ev.coid.view()), syms, ledger, out);
}

TEST(SpotLedgerFeed, ATradeEventBecomesTheCanonicalExecutionAndPostsToTheProjection) {
    const auto orders = orders_with_btc_order();
    const auto syms = symbols();
    hy::SpotLedgerProjection ledger;
    hy::CanonicalSpotExecution e{};
    ASSERT_EQ(convert(fill_event(), orders, syms, ledger, e), hy::SpotFeedResult::Converted);
    EXPECT_EQ(e.price_scale, 2);
    EXPECT_EQ(e.qty_scale, 3);
    EXPECT_EQ(e.quote_scale, 4);
    EXPECT_EQ(e.last_price_ticks, 10'000);
    EXPECT_EQ(e.last_fill_qty_ticks, 1'000);
    EXPECT_EQ(e.cumulative_filled_qty_ticks, 1'000);
    EXPECT_EQ(e.last_quote_qty_ticks, 1'000'000);
    EXPECT_EQ(e.commission_ticks, 100);
    EXPECT_EQ(e.commission_scale, 8);
    EXPECT_STREQ(e.commission_asset, "BNB");
    EXPECT_STREQ(e.symbol, "BTCUSDT");
    EXPECT_STREQ(e.base_asset, "BTC");
    EXPECT_STREQ(e.quote_asset, "USDT");
    ASSERT_EQ(ledger.apply(e), hy::LedgerApplyResult::Applied);
    EXPECT_EQ(ledger.balance_of("BTC"), kOne);
    EXPECT_EQ(ledger.balance_of("USDT"), -100 * kOne);
    EXPECT_EQ(ledger.balance_of("BNB"), -100);
}

TEST(SpotLedgerFeed, EventsThatAreNotFillsAreIgnoredNotRefused) {
    const auto orders = orders_with_btc_order();
    const auto syms = symbols();
    const hy::SpotLedgerProjection ledger;
    hy::CanonicalSpotExecution e{};
    auto ev = fill_event();
    ev.kind = hy::UserDataEventKind::OutboundAccountPosition;
    EXPECT_EQ(convert(ev, orders, syms, ledger, e), hy::SpotFeedResult::NotAFill);
    ev = fill_event();
    ev.exec_type = hy::ExecutionType::Canceled;
    EXPECT_EQ(convert(ev, orders, syms, ledger, e), hy::SpotFeedResult::NotAFill);
    ev = fill_event();
    ev.trade_id = -1;
    EXPECT_EQ(convert(ev, orders, syms, ledger, e), hy::SpotFeedResult::NotAFill);
}

TEST(SpotLedgerFeed, UnknownOrderUnknownSymbolAndSideMismatchAreRefused) {
    const auto orders = orders_with_btc_order();
    const auto syms = symbols();
    const hy::SpotLedgerProjection ledger;
    hy::CanonicalSpotExecution e{};
    EXPECT_EQ(hy::convert_user_data_fill(fill_event(), nullptr, syms, ledger, e), hy::SpotFeedResult::UnknownOrder);
    EXPECT_EQ(convert(fill_event(), orders, {}, ledger, e), hy::SpotFeedResult::UnknownSymbol);

    auto wrong_side = fill_event();
    wrong_side.side = hy::OrderSide::Sell;
    EXPECT_EQ(convert(wrong_side, orders, syms, ledger, e), hy::SpotFeedResult::SideMismatch);
    wrong_side.side_known = false;  // an event that did not state its side cannot contradict the record
    EXPECT_EQ(convert(wrong_side, orders, syms, ledger, e), hy::SpotFeedResult::Converted);
    EXPECT_EQ(e.side, hy::OrderSide::Buy);  // the side always comes from the locally recorded order
}

TEST(SpotLedgerFeed, MalformedOrOverPreciseNumbersAreRefusedAndOutIsUntouched) {
    const auto orders = orders_with_btc_order();
    const auto syms = symbols();
    const hy::SpotLedgerProjection ledger;
    hy::CanonicalSpotExecution e{};
    e.trade_id = 424242;  // sentinel: must survive every refusal

    auto ev = fill_event();
    put(ev.last_qty_raw, "1.0x0");
    EXPECT_EQ(convert(ev, orders, syms, ledger, e), hy::SpotFeedResult::BadNumber);
    ev = fill_event();
    put(ev.last_price_raw, "100.001");  // more precision than price scale 2
    EXPECT_EQ(convert(ev, orders, syms, ledger, e), hy::SpotFeedResult::BadNumber);
    ev = fill_event();
    put(ev.cumulative_quote_qty_raw, "");
    EXPECT_EQ(convert(ev, orders, syms, ledger, e), hy::SpotFeedResult::BadNumber);
    ev = fill_event();
    put(ev.commission_asset, "bn b");  // a real commission must name a valid asset
    EXPECT_EQ(convert(ev, orders, syms, ledger, e), hy::SpotFeedResult::BadNumber);
    EXPECT_EQ(e.trade_id, 424242);
}

TEST(SpotLedgerFeed, ZeroOrAbsentCommissionIsStoredInTheOnlyCanonicalForm) {
    const auto orders = orders_with_btc_order();
    const auto syms = symbols();
    const hy::SpotLedgerProjection ledger;
    hy::CanonicalSpotExecution e{};
    auto ev = fill_event();
    put(ev.commission_raw, "0.00000000");  // asset still named, but nothing was charged
    ASSERT_EQ(convert(ev, orders, syms, ledger, e), hy::SpotFeedResult::Converted);
    EXPECT_EQ(e.commission_ticks, 0);
    EXPECT_EQ(e.commission_scale, 0);
    EXPECT_EQ(e.commission_asset[0], '\0');

    ev = fill_event();
    put(ev.commission_raw, "");
    put(ev.commission_asset, "");
    ASSERT_EQ(convert(ev, orders, syms, ledger, e), hy::SpotFeedResult::Converted);
    EXPECT_EQ(e.commission_ticks, 0);
}

TEST(SpotLedgerFeed, TheSecondFillsQuoteQuantityIsTheDifferenceFromWhatTheLedgerHolds) {
    const auto orders = orders_with_btc_order();
    const auto syms = symbols();
    hy::SpotLedgerProjection ledger;
    hy::CanonicalSpotExecution first{}, second{};
    ASSERT_EQ(convert(fill_event(), orders, syms, ledger, first), hy::SpotFeedResult::Converted);
    ASSERT_EQ(ledger.apply(first), hy::LedgerApplyResult::Applied);
    ASSERT_EQ(convert(fill_event(2, "2.000", "200.0000"), orders, syms, ledger, second), hy::SpotFeedResult::Converted);
    EXPECT_EQ(second.last_quote_qty_ticks, 1'000'000);
    ASSERT_EQ(ledger.apply(second), hy::LedgerApplyResult::Applied);
    EXPECT_EQ(ledger.balance_of("BTC"), 2 * kOne);

    // A cumulative quote figure below what is already posted is refused, not turned into a negative fill.
    EXPECT_EQ(convert(fill_event(3, "3.000", "50.0000"), orders, syms, ledger, second),
              hy::SpotFeedResult::QuoteRegression);
}

TEST(SpotLedgerFeed, ARedeliveredFillIsAlreadyAppliedAndAChangedOneIsAConflict) {
    const auto orders = orders_with_btc_order();
    const auto syms = symbols();
    hy::SpotLedgerProjection ledger;
    hy::CanonicalSpotExecution e{};
    ASSERT_EQ(convert(fill_event(), orders, syms, ledger, e), hy::SpotFeedResult::Converted);
    ASSERT_EQ(ledger.apply(e), hy::LedgerApplyResult::Applied);

    ASSERT_EQ(convert(fill_event(), orders, syms, ledger, e), hy::SpotFeedResult::Converted);
    EXPECT_EQ(ledger.apply(e), hy::LedgerApplyResult::AlreadyApplied);
    EXPECT_EQ(ledger.event_count(), 1u);

    ASSERT_EQ(convert(fill_event(1, "1.000", "101.0000"), orders, syms, ledger, e), hy::SpotFeedResult::Converted);
    EXPECT_EQ(ledger.apply(e), hy::LedgerApplyResult::DuplicateConflict);
    EXPECT_EQ(ledger.balance_of("BTC"), kOne);
}

class SpotLedgerFeedDurableTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-feed-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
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

TEST_F(SpotLedgerFeedDurableTest, AMissedEarlierFillIsRefusedAndNeverReachesTheWal) {
    const auto orders = orders_with_btc_order();
    const auto syms = symbols();
    auto store = make_store();
    ASSERT_TRUE(store->recover());
    // Trade 2 arrives first: cumulative 2.000 but "l" says 1.000 -- one fill is missing.
    const auto outcome = hy::feed_user_data_fill(*store, orders, syms, fill_event(2, "2.000", "200.0000"));
    EXPECT_EQ(outcome.conversion, hy::SpotFeedResult::Converted);
    EXPECT_EQ(outcome.append, hy::LedgerAppendResult::Rejected);
    EXPECT_FALSE(outcome.posted());
    EXPECT_EQ(store->wal_sequence(), 0u);
}

TEST_F(SpotLedgerFeedDurableTest, EventsFedThroughACrashRecoverAndReconcileToZeroDifferences) {
    const auto orders = orders_with_btc_order();
    const auto syms = symbols();
    {
        auto store = make_store();
        ASSERT_TRUE(store->recover());
        EXPECT_TRUE(hy::feed_user_data_fill(*store, orders, syms, fill_event()).posted());
        hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::AfterProjectionBeforeCheckpoint);
        const auto crashed = hy::feed_user_data_fill(*store, orders, syms, fill_event(2, "2.000", "200.0000"));
        EXPECT_EQ(crashed.conversion, hy::SpotFeedResult::Converted);
        EXPECT_EQ(crashed.append, hy::LedgerAppendResult::CrashInjected);
    }

    auto store = make_store();
    ASSERT_TRUE(store->recover());
    // The exchange redelivers the fill that was in flight when the process died.
    const auto again = hy::feed_user_data_fill(*store, orders, syms, fill_event(2, "2.000", "200.0000"));
    EXPECT_EQ(again.conversion, hy::SpotFeedResult::Converted);
    EXPECT_EQ(again.append, hy::LedgerAppendResult::AlreadyApplied);
    EXPECT_EQ(store->projection().event_count(), 2u);
    EXPECT_EQ(store->projection().balance_of("BTC"), 2 * kOne);

    hy::OrderRecord record{};
    record.client_order_id = coid();
    record.exchange_order_id = 9001;
    record.filled_qty_ticks = 2'000;
    const std::vector<hy::OrderRecord> records{record};
    hy::AccountSnapshot opening{}, current{};
    const std::vector<hy::AssetBalanceInput> before{{"USDT", 10'000 * kOne}, {"BNB", kOne}};
    const std::vector<hy::AssetBalanceInput> after{
        {"BTC", 2 * kOne}, {"USDT", 10'000 * kOne - 200 * kOne}, {"BNB", kOne - 200}};
    ASSERT_EQ(hy::make_account_snapshot(1'000, true, before, opening), hy::AccountSnapshotError::None);
    ASSERT_EQ(hy::make_account_snapshot(2'000, true, after, current), hy::AccountSnapshotError::None);
    const auto report = hy::reconcile_spot_ledger({store->projection(), records, opening, current, 0});
    EXPECT_TRUE(report.consistent());
}

}  // namespace
