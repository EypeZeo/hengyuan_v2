// SPDX-License-Identifier: proprietary
// LEDGER-01 mutation sweep (docs/MUTATION_SWEEP.md): the boundaries of SpotLedgerFeeder that the scenario tests step over -- an exchange order id of 1, a
// trade id of 0, the table that is one entry too small, the order whose symbol or quantity is unknown, and which of two orders a bound belongs to.
#include <gtest/gtest.h>
#include <hengyuan/spot_ledger_feeder.hpp>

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
constexpr std::int64_t kNow = 1'800'000'000'000;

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

hy::ClientOrderId coid(std::uint32_t seq) { return hy::make_client_order_id(1'700'000'000'000, seq, 0); }

// A TRADE execution report: `last` is the quantity of this fill and `cumulative` the order's total after it, both in whole units (three decimals).
hy::UserDataWsEvent trade(std::int64_t trade_id, std::uint32_t seq, std::int64_t order_id, int last, int cumulative,
                          hy::OrderState status = hy::OrderState::PartialFill) {
    hy::UserDataWsEvent ev{};
    ev.kind = hy::UserDataEventKind::ExecutionReport;
    ev.exec_type = hy::ExecutionType::Trade;
    ev.event_time_ms = 1'700'000'000'000 + trade_id;
    ev.exchange_order_id = order_id;
    ev.trade_id = trade_id;
    ev.coid = coid(seq);
    ev.side = hy::OrderSide::Buy;
    ev.side_known = true;
    ev.order_status_known = true;
    ev.order_status = status;
    put(ev.last_qty_raw, std::to_string(last) + ".000");
    put(ev.cumulative_filled_qty_raw, std::to_string(cumulative) + ".000");
    put(ev.cumulative_quote_qty_raw, std::to_string(cumulative * 100) + ".0000");
    put(ev.last_price_raw, "100.00");
    put(ev.commission_raw, "0.00000100");
    put(ev.commission_asset, "BNB");
    return ev;
}

// A report that is not a fill: it carries the order's exchange id and, when `status` is given, its state.
hy::UserDataWsEvent news(std::uint32_t seq, std::int64_t order_id, hy::OrderState status = hy::OrderState::Accepted) {
    hy::UserDataWsEvent ev{};
    ev.kind = hy::UserDataEventKind::ExecutionReport;
    ev.exec_type = hy::ExecutionType::New;
    ev.exchange_order_id = order_id;
    ev.coid = coid(seq);
    ev.order_status_known = true;
    ev.order_status = status;
    return ev;
}

class FeederBoundariesTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-feeder-bounds-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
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
        store_ = std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{(directory_ / "audit.log").string(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, *keys_);
        ASSERT_TRUE(store_->recover());
        symbols_.resize(1);
        ASSERT_TRUE(hy::make_spot_symbol_identity(0, "BTCUSDT", "BTC", "USDT", symbols_[0]));
        feeder_ = std::make_unique<hy::SpotLedgerFeeder>(*store_, live_, symbols_);
        live_.set_track_tap(feeder_->track_tap());  // every order is retained at registration, as in the live wiring
    }
    void TearDown() override {
        feeder_.reset();
        store_.reset();
        keys_.reset();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    // Registers an order (BTCUSDT, scales 2/3/4) of `intended` thousandths of a unit; `id` is the exchange id the live table already knows.
    void track(std::uint32_t seq, std::int64_t intended = 5000, std::int64_t id = 0, std::uint32_t symbol = 0, std::uint8_t qty_scale = 3) {
        ASSERT_TRUE(live_.track(coid(seq).view(), symbol, hy::OrderSide::Buy, 2, qty_scale, 4, intended, "BTCUSDT"));
        if (id > 0) {
            ASSERT_TRUE(live_.seed_shadow(coid(seq).view(), hy::DurableShadow{}, id));
        }
    }
    void forget(std::uint32_t seq) { live_.remove(coid(seq).view()); }

    hy::InFlightFillBounds bounds() const {
        hy::InFlightFillBounds out;
        EXPECT_TRUE(feeder_->collect_in_flight_bounds(out));
        return out;
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
    std::unique_ptr<hy::DurableSpotLedgerStore> store_;
    std::vector<hy::SpotSymbolIdentity> symbols_;
    hy::OrderFillContext live_;
    std::unique_ptr<hy::SpotLedgerFeeder> feeder_;
};

// ---- collect_live_orders ---------------------------------------------------------------------------------------------------------------------

TEST_F(FeederBoundariesTest, AnOrderTheLiveTableKnowsByExchangeIdOneIsNamed) {
    track(1, 5000, 1);
    std::array<std::int64_t, 4> out{};
    std::size_t n = 99;
    EXPECT_TRUE(feeder_->collect_live_orders(out, n));
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(out[0], 1);
}

TEST_F(FeederBoundariesTest, AnOrderWithoutAnIdTakesItFromAReportAndKeepsItAfterAReportWithoutOne) {
    track(1);
    std::array<std::int64_t, 4> out{};
    std::size_t n = 99;
    EXPECT_FALSE(feeder_->collect_live_orders(out, n));  // live tracks it, nobody has said which exchange order it is
    EXPECT_EQ(n, 0u);

    feeder_->on_report(news(1, 1));  // exchange id 1 is an id
    EXPECT_TRUE(feeder_->collect_live_orders(out, n));
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(out[0], 1);

    feeder_->on_report(news(1, 0));  // a report that carries no id does not wipe the one the order has
    EXPECT_TRUE(feeder_->collect_live_orders(out, n));
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(out[0], 1);
}

TEST_F(FeederBoundariesTest, ARetainedOpenOrderIsNamedOnlyOnceItHasAnId) {
    track(1);
    forget(1);  // the live table lost it; the feeder still holds it
    std::array<std::int64_t, 4> out{};
    std::size_t n = 99;
    EXPECT_TRUE(feeder_->collect_live_orders(out, n));
    EXPECT_EQ(n, 0u);  // no id yet: nothing to name, and nothing to be incomplete about

    feeder_->on_report(news(1, 1));
    EXPECT_TRUE(feeder_->collect_live_orders(out, n));
    ASSERT_EQ(n, 1u);
    EXPECT_EQ(out[0], 1);

    feeder_->on_report(news(1, 1, hy::OrderState::Filled));  // closed: no further fill is expected
    EXPECT_TRUE(feeder_->collect_live_orders(out, n));
    EXPECT_EQ(n, 0u);
}

TEST_F(FeederBoundariesTest, ATableOneEntryTooSmallIsIncompleteAndIsNeverWrittenPast) {
    track(1, 5000, 9001);
    track(2, 5000, 9002);
    forget(1);
    forget(2);
    feeder_->on_report(news(1, 9001));
    feeder_->on_report(news(2, 9002));
    std::array<std::int64_t, 3> out{-7, -7, -7};
    std::size_t n = 99;
    EXPECT_TRUE(feeder_->collect_live_orders(std::span<std::int64_t>(out.data(), 2), n));
    EXPECT_EQ(n, 2u);
    out = {-7, -7, -7};
    EXPECT_FALSE(feeder_->collect_live_orders(std::span<std::int64_t>(out.data(), 1), n));
    EXPECT_EQ(n, 1u);
    EXPECT_EQ(out[0], 9001);
    EXPECT_EQ(out[1], -7);  // past the span nothing is written
    EXPECT_EQ(out[2], -7);
    // the same id twice takes one place
    out = {-7, -7, -7};
    track(3, 5000, 9001);
    EXPECT_TRUE(feeder_->collect_live_orders(std::span<std::int64_t>(out.data(), 2), n));
    EXPECT_EQ(n, 2u);
}

// ---- collect_in_flight_bounds ----------------------------------------------------------------------------------------------------------------

TEST_F(FeederBoundariesTest, ABoundIsTheIntendedQuantityLessWhatTheLedgerHolds) {
    track(1, 5000);                      // 5.000
    feeder_->on_report(news(1, 9001));   // the order has an id, the ledger holds nothing for it yet
    auto b = bounds();
    ASSERT_EQ(b.count, 1u);
    EXPECT_TRUE(b.complete);
    EXPECT_EQ(b.orders[0].max_base_ticks, 5 * kOne);
    EXPECT_STREQ(b.orders[0].base, "BTC");
    EXPECT_STREQ(b.orders[0].quote, "USDT");
    EXPECT_EQ(b.orders[0].side, hy::OrderSide::Buy);

    feeder_->on_report(trade(1, 1, 9001, 1, 1));
    ASSERT_EQ(feeder_->stats().posted, 1u);
    b = bounds();
    ASSERT_EQ(b.count, 1u);
    EXPECT_EQ(b.orders[0].max_base_ticks, 4 * kOne);
}

TEST_F(FeederBoundariesTest, AnOrderWithoutAnIdYetHasTheWholeIntendedQuantityToFill) {
    track(1, 5000);
    const auto b = bounds();  // no report yet: the ledger cannot hold anything under an id nobody knows
    ASSERT_EQ(b.count, 1u);
    EXPECT_TRUE(b.complete);
    EXPECT_EQ(b.orders[0].max_base_ticks, 5 * kOne);
}

TEST_F(FeederBoundariesTest, ABoundNeverGoesBelowZeroAndNeverAboveTheIntendedQuantity) {
    track(1, 500);  // 0.500, but the exchange fills 1.000
    feeder_->on_report(trade(1, 1, 9001, 1, 1));
    ASSERT_EQ(feeder_->stats().posted, 1u);
    auto b = bounds();
    ASSERT_EQ(b.count, 1u);
    EXPECT_EQ(b.orders[0].max_base_ticks, 0);

    track(2, 1000);  // 1.000 intended, 1.000 filled: nothing left
    feeder_->on_report(trade(2, 2, 9002, 1, 1));
    b = bounds();
    ASSERT_EQ(b.count, 2u);
    EXPECT_EQ(b.orders[1].max_base_ticks, 0);
}

TEST_F(FeederBoundariesTest, ABoundForExchangeOrderIdOneCountsWhatTheLedgerHoldsForIt) {
    track(1, 5000);
    feeder_->on_report(trade(1, 1, 1, 2, 2));
    ASSERT_EQ(feeder_->stats().posted, 1u);
    const auto b = bounds();
    ASSERT_EQ(b.count, 1u);
    EXPECT_EQ(b.orders[0].max_base_ticks, 3 * kOne);
}

TEST_F(FeederBoundariesTest, EachOrdersBoundCountsItsOwnFills) {
    track(1, 5000);
    track(2, 5000);
    feeder_->on_report(trade(1, 1, 9001, 1, 1));
    feeder_->on_report(trade(2, 2, 9002, 2, 2));
    ASSERT_EQ(feeder_->stats().posted, 2u);
    const auto b = bounds();
    ASSERT_EQ(b.count, 2u);
    EXPECT_EQ(b.orders[0].max_base_ticks, 4 * kOne);
    EXPECT_EQ(b.orders[1].max_base_ticks, 3 * kOne);
}

TEST_F(FeederBoundariesTest, AnOrderThatCannotBeBoundedMakesTheBoundsIncompleteAndIsLeftOut) {
    track(1, 0);  // an unknown quantity
    auto b = bounds();
    EXPECT_FALSE(b.complete);
    EXPECT_EQ(b.count, 0u);

    track(2, 1);  // one thousandth is a quantity
    b = bounds();
    EXPECT_FALSE(b.complete);
    ASSERT_EQ(b.count, 1u);
    EXPECT_EQ(b.orders[0].max_base_ticks, 100'000);

    track(3, 5000, 0, 5);  // a symbol the feeder has no identity for
    b = bounds();
    EXPECT_FALSE(b.complete);
    EXPECT_EQ(b.count, 1u);

    track(4, 5000, 0, 0, 9);  // a quantity scale beyond the balance scale
    b = bounds();
    EXPECT_FALSE(b.complete);
    EXPECT_EQ(b.count, 1u);
}

TEST_F(FeederBoundariesTest, AnOrderTheFeederNeverRetainedMakesTheBoundsIncomplete) {
    live_.set_track_tap();  // detached: the registration never reaches the feeder
    track(1, 5000);
    const auto b = bounds();
    EXPECT_FALSE(b.complete);
    EXPECT_EQ(b.count, 0u);
    bool complete = true;
    EXPECT_EQ(feeder_->open_orders(complete), 0u);
    EXPECT_FALSE(complete);
}

// ---- order_side_entry ------------------------------------------------------------------------------------------------------------------------

TEST_F(FeederBoundariesTest, AnOrderSideLineNeedsAKnownOrderSymbolIdAndScale) {
    track(1, 5000);
    track(2, 5000, 0, 5);
    hy::OrderSideEntry entry{};
    EXPECT_TRUE(feeder_->order_side_entry(coid(1).view(), 9001, 2000, 3, entry));
    EXPECT_EQ(entry.exchange_filled_ticks, 2 * kOne);
    EXPECT_EQ(entry.ledger_filled_ticks, 0);
    EXPECT_EQ(entry.side, hy::OrderSide::Buy);
    EXPECT_STREQ(entry.base, "BTC");
    EXPECT_STREQ(entry.quote, "USDT");
    EXPECT_TRUE(feeder_->order_side_entry(coid(1).view(), 1, 0, 3, entry));  // exchange id 1 and a quantity of zero are fine
    EXPECT_FALSE(feeder_->order_side_entry(coid(3).view(), 9001, 2000, 3, entry));  // never registered
    EXPECT_FALSE(feeder_->order_side_entry(coid(2).view(), 9001, 2000, 3, entry));  // no identity for its symbol
    EXPECT_FALSE(feeder_->order_side_entry(coid(1).view(), 0, 2000, 3, entry));
    EXPECT_FALSE(feeder_->order_side_entry(coid(1).view(), -1, 2000, 3, entry));
    EXPECT_FALSE(feeder_->order_side_entry(coid(1).view(), 9001, 2000, 4, entry));  // not the scale it was registered with
    EXPECT_FALSE(feeder_->order_side_entry(coid(1).view(), 9001, 2000, 2, entry));
    EXPECT_FALSE(feeder_->order_side_entry(coid(1).view(), 9001, INT64_MAX, 3, entry));  // does not convert
    EXPECT_FALSE(feeder_->order_side_entry(coid(1).view(), 9001, -1, 3, entry));
}

TEST_F(FeederBoundariesTest, AnOrderSideLineCarriesWhatTheLedgerHolds) {
    track(1, 5000);
    feeder_->on_report(trade(1, 1, 9001, 1, 1));
    ASSERT_EQ(feeder_->stats().posted, 1u);
    hy::OrderSideEntry entry{};
    ASSERT_TRUE(feeder_->order_side_entry(coid(1).view(), 9001, 3000, 3, entry));
    EXPECT_EQ(entry.exchange_filled_ticks, 3 * kOne);
    EXPECT_EQ(entry.ledger_filled_ticks, kOne);
}

// ---- on_report -------------------------------------------------------------------------------------------------------------------------------

TEST_F(FeederBoundariesTest, OnlyExecutionReportsAreRead) {
    track(1);
    auto ev = trade(1, 1, 9001, 1, 1);
    ev.kind = hy::UserDataEventKind::BalanceUpdate;
    feeder_->on_report(ev);
    ev.kind = hy::UserDataEventKind::OutboundAccountPosition;
    feeder_->on_report(ev);
    EXPECT_EQ(feeder_->stats().trades_seen, 0u);
    EXPECT_EQ(feeder_->stats().posted, 0u);
    EXPECT_EQ(store_->wal_sequence(), 0u);
}

TEST_F(FeederBoundariesTest, ATradeWithTradeIdZeroIsASeenFillAndANegativeOneIsNot) {
    track(1);
    feeder_->on_report(trade(0, 1, 9001, 1, 1));
    EXPECT_EQ(feeder_->stats().trades_seen, 1u);
    feeder_->on_report(trade(-1, 1, 9001, 1, 2));
    EXPECT_EQ(feeder_->stats().trades_seen, 1u);
    feeder_->on_report(trade(1, 1, 9001, 1, 2));
    EXPECT_EQ(feeder_->stats().trades_seen, 2u);
}

TEST_F(FeederBoundariesTest, AnOrderMayStillFillOnlyWhileItIsRetainedAndNoReportClosedIt) {
    track(1);
    EXPECT_TRUE(feeder_->may_still_fill(coid(1).view()));
    EXPECT_FALSE(feeder_->may_still_fill(coid(2).view()));  // never registered
    EXPECT_FALSE(feeder_->may_still_fill(std::string_view{}));
    feeder_->on_report(news(1, 9001, hy::OrderState::Filled));
    EXPECT_FALSE(feeder_->may_still_fill(coid(1).view()));
}

TEST_F(FeederBoundariesTest, AnOrderRegisteredTwiceIsNeitherADropNorASecondEntry) {
    track(1);
    const auto* entry = live_.find(coid(1).view());
    ASSERT_NE(entry, nullptr);
    const auto tap = feeder_->track_tap();
    tap.call(coid(1).view(), *entry);
    tap.call(coid(1).view(), *entry);
    EXPECT_EQ(feeder_->stats().context_dropped, 0u);
    EXPECT_EQ(feeder_->retained(), 1u);
    bool complete = false;
    EXPECT_EQ(feeder_->open_orders(complete), 1u);
    EXPECT_TRUE(complete);
}

TEST_F(FeederBoundariesTest, AFullTableCountsTheDropAndLeavesTheTableAlone) {
    for (std::uint32_t i = 1; i <= hy::kMaxInFlight; ++i) track(i);
    EXPECT_EQ(feeder_->retained(), hy::kMaxInFlight);
    EXPECT_EQ(feeder_->stats().context_dropped, 0u);
    hy::OrderFillContextEntry extra{};
    const auto tap = feeder_->track_tap();
    tap.call(coid(hy::kMaxInFlight + 1).view(), extra);
    EXPECT_EQ(feeder_->stats().context_dropped, 1u);
    EXPECT_EQ(feeder_->retained(), hy::kMaxInFlight);
    EXPECT_FALSE(feeder_->clean());
}

// ---- evict_closed and the retired orders ------------------------------------------------------------------------------------------------------

class FeederRetiredTest : public FeederBoundariesTest {
protected:
    void SetUp() override {
        FeederBoundariesTest::SetUp();
        hy::AccountSnapshot snapshot{};
        ASSERT_EQ(hy::make_account_snapshot(1'000, true,
                                            std::vector<hy::AssetBalanceInput>{{"USDT", 10'000 * kOne}, {"BNB", kOne, 5}}, snapshot),
                  hy::AccountSnapshotError::None);
        ASSERT_EQ(store_->record_opening_snapshot(snapshot), hy::OpeningRecordResult::Recorded);
    }
};

TEST_F(FeederRetiredTest, AClosedOrderTheLedgerStillHoldsStaysAndOneItRetiredIsReleasedAndItsRedeliveryIsQuiet) {
    track(1, 1000);
    feeder_->on_report(trade(1, 1, 1, 1, 1, hy::OrderState::Filled));  // exchange order id 1, closed by this report
    ASSERT_EQ(feeder_->stats().posted, 1u);
    forget(1);
    EXPECT_EQ(feeder_->closed_untracked(), 1u);
    EXPECT_EQ(feeder_->evict_closed(), 0u);  // the ledger still holds order 1: a redelivery of one of its fills must still convert
    EXPECT_EQ(feeder_->retained(), 1u);

    ASSERT_EQ(store_->rotate_epoch(std::span<const std::int64_t>{}, kNow), hy::RotationResult::Rotated);
    ASSERT_TRUE(store_->projection().is_fenced(1));
    EXPECT_EQ(feeder_->evict_closed(), 1u);
    EXPECT_EQ(feeder_->retained(), 0u);
    EXPECT_EQ(feeder_->stats().evicted, 1u);

    feeder_->on_report(trade(1, 1, 1, 1, 1, hy::OrderState::Filled));  // the same fill, delivered again
    EXPECT_EQ(feeder_->stats().retired_refused, 1u);
    EXPECT_EQ(feeder_->stats().not_converted, 0u);
    EXPECT_TRUE(feeder_->clean());
}

TEST_F(FeederRetiredTest, AFillOfAnOrderNobodyKnowsIsNotConvertedAndIsNotAQuietRedelivery) {
    feeder_->on_report(trade(1, 7, 4242, 1, 1));  // never registered, never fenced
    EXPECT_EQ(feeder_->stats().retired_refused, 0u);
    EXPECT_EQ(feeder_->stats().not_converted, 1u);
    EXPECT_EQ(feeder_->stats().last_conversion_failure, hy::SpotFeedResult::UnknownOrder);
    EXPECT_FALSE(feeder_->clean());
}

}  // namespace
