// SPDX-License-Identifier: proprietary
#include <gtest/gtest.h>
#include <hengyuan/order_tracker.hpp>
#include <hengyuan/spot_ledger_feeder.hpp>
#include <hengyuan/spot_ledger_order_side_probe.hpp>
#include <hengyuan/user_data_hold_relay.hpp>

#include <atomic>
#include <chrono>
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

hy::ClientOrderId coid(std::uint32_t seq = 1) { return hy::make_client_order_id(1'700'000'000'000, seq, 0); }

// One fill of 1.000 BTCUSDT at 100.00; `fills_so_far` sets the cumulative figures of fill number trade_id.
hy::UserDataWsEvent trade(std::int64_t trade_id, std::uint32_t seq = 1, std::int64_t order_id = 9001) {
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
    ev.order_status = hy::OrderState::PartialFill;
    put(ev.last_qty_raw, "1.000");
    put(ev.cumulative_filled_qty_raw, std::to_string(trade_id) + ".000");
    put(ev.cumulative_quote_qty_raw, std::to_string(trade_id * 100) + ".0000");
    put(ev.last_price_raw, "100.00");
    put(ev.commission_raw, "0.00000100");
    put(ev.commission_asset, "BNB");
    return ev;
}

class SpotLedgerFeederTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-feeder-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
        std::filesystem::create_directories(directory_);
        std::array<std::byte, hy::kKekSize> kek{};
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x20 + i);
        keys_ = std::make_unique<hy::KeyRing>(kek);
        std::array<std::byte, hy::kKeyBlockSize> key{};
        for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(0x41 + i);
        hy::WrappedKeyRecord wrapped{};
        ASSERT_EQ(keys_->add_key(1, key, wrapped), hy::KeyRingAddStatus::Ok);
        store_ = std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{(directory_ / "audit.log").string(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1},
            *keys_);
        ASSERT_TRUE(store_->recover());
        symbols_.resize(1);
        ASSERT_TRUE(hy::make_spot_symbol_identity(0, "BTCUSDT", "BTC", "USDT", symbols_[0]));
        ASSERT_TRUE(live_.track(coid().view(), 0, hy::OrderSide::Buy, 2, 3, 4));
        feeder_ = std::make_unique<hy::SpotLedgerFeeder>(*store_, live_, symbols_);
    }
    void TearDown() override {
        feeder_.reset();
        store_.reset();
        keys_.reset();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    // Push the events through a real ring and the real drain, with the tap and nothing else.
    void drain(const std::vector<hy::UserDataWsEvent>& events, const hy::UserDataFillTap* tap) {
        hy::UserDataWsEventRing ring;
        for (const auto& ev : events) ASSERT_TRUE(ring.try_push(ev));
        hy::drain_user_data_events(in_flight_, nullptr, ring, 1'000, nullptr, &live_, nullptr, nullptr, nullptr, tap);
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
    std::unique_ptr<hy::DurableSpotLedgerStore> store_;
    std::vector<hy::SpotSymbolIdentity> symbols_;
    hy::InFlightRegistry in_flight_;  // empty: every order here is "no longer in flight"
    hy::OrderFillContext live_;
    std::unique_ptr<hy::SpotLedgerFeeder> feeder_;
};

TEST_F(SpotLedgerFeederTest, EveryFillOfABurstIsPostedEvenThoughNoOrderIsInFlight) {
    const auto tap = feeder_->tap();
    drain({trade(1), trade(2), trade(3)}, &tap);
    EXPECT_EQ(feeder_->stats().trades_seen, 3u);
    EXPECT_EQ(feeder_->stats().posted, 3u);
    EXPECT_TRUE(feeder_->clean());
    EXPECT_TRUE(feeder_->healthy());
    EXPECT_EQ(store_->wal_sequence(), 3u);
    EXPECT_EQ(store_->projection().balance_of("BTC"), 3 * kOne);
    EXPECT_EQ(store_->projection().balance_of("USDT"), -300 * kOne);
    EXPECT_EQ(store_->projection().balance_of("BNB"), -300);
}

TEST_F(SpotLedgerFeederTest, WithoutATapTheDrainDoesNotTouchTheLedger) {
    drain({trade(1), trade(2)}, nullptr);
    EXPECT_EQ(store_->wal_sequence(), 0u);
    EXPECT_EQ(feeder_->stats().trades_seen, 0u);
}

TEST_F(SpotLedgerFeederTest, AFillAfterTheOrderLeftTheLiveTableIsStillPosted) {
    const auto tap = feeder_->tap();
    drain({trade(1)}, &tap);  // the feeder copies the order's context on this first report
    live_.remove(coid().view());
    ASSERT_EQ(live_.find(coid().view()), nullptr);
    drain({trade(2)}, &tap);
    EXPECT_EQ(feeder_->stats().posted, 2u);
    EXPECT_TRUE(feeder_->clean());
    EXPECT_EQ(store_->projection().balance_of("BTC"), 2 * kOne);
}

TEST_F(SpotLedgerFeederTest, RegistrationRetainsAnImmediatelyFilledOrderAfterItLeavesTheLiveTable) {
    live_.set_track_tap(feeder_->track_tap());
    ASSERT_TRUE(live_.track(coid(2).view(), 0, hy::OrderSide::Buy, 2, 3, 4, 1000, "BTCUSDT"));
    live_.remove(coid(2).view());  // the REST response was already FILLED before the first WS report
    ASSERT_EQ(live_.find(coid(2).view()), nullptr);

    const auto tap = feeder_->tap();
    drain({trade(1, 2)}, &tap);
    EXPECT_EQ(feeder_->stats().trades_seen, 1u);
    EXPECT_EQ(feeder_->stats().posted, 1u);
    EXPECT_EQ(feeder_->stats().not_converted, 0u);
    EXPECT_TRUE(feeder_->clean());
    EXPECT_EQ(store_->wal_sequence(), 1u);
    EXPECT_EQ(store_->projection().balance_of("BTC"), kOne);
    EXPECT_EQ(store_->projection().balance_of("USDT"), -100 * kOne);
}

// The feeder keeps its own copy of an order's context, and asks the exchange about the order from it: the lifetime has to survive
// the copy, or the answer about an IOC order would never match.
TEST_F(SpotLedgerFeederTest, TheRetainedContextAsksWithTheLifetimeTheOrderWasSentWith) {
    live_.set_track_tap(feeder_->track_tap());
    ASSERT_TRUE(live_.track(coid(2).view(), 0, hy::OrderSide::Buy, 2, 3, 4, 1000, "BTCUSDT", 10'000));
    ASSERT_TRUE(live_.track(coid(3).view(), 0, hy::OrderSide::Buy, 2, 3, 4, 1000, "BTCUSDT", 10'000, hy::OrderType::LimitIoc));

    hy::OrderExpectation expectation{};
    std::int64_t exchange_order_id = 0;
    ASSERT_TRUE(feeder_->expectation_for(coid(2).view(), expectation, exchange_order_id));
    EXPECT_EQ(expectation.order_type, hy::OrderType::Limit);
    ASSERT_TRUE(feeder_->expectation_for(coid(3).view(), expectation, exchange_order_id));
    EXPECT_EQ(expectation.order_type, hy::OrderType::LimitIoc);
}

TEST_F(SpotLedgerFeederTest, ARetainedOrderIsNotADropButAFullTableIsCountedAndNotClean) {
    live_.set_track_tap(feeder_->track_tap());
    for (std::uint32_t seq = 100; seq < 100 + hy::kMaxInFlight; ++seq) {
        ASSERT_TRUE(live_.track(coid(seq).view(), 0, hy::OrderSide::Buy, 2, 3, 4));
        live_.remove(coid(seq).view());  // make room in the live table; the feeder keeps its copy
    }
    EXPECT_EQ(feeder_->stats().context_dropped, 0u);
    EXPECT_TRUE(feeder_->clean());
    ASSERT_TRUE(live_.track(coid(999).view(), 0, hy::OrderSide::Buy, 2, 3, 4));
    EXPECT_EQ(feeder_->stats().context_dropped, 1u);
    EXPECT_FALSE(feeder_->clean());
    EXPECT_TRUE(feeder_->healthy());
}

TEST_F(SpotLedgerFeederTest, AnOrderTheFeederNeverSawBeforeItLeftIsCountedNotGuessed) {
    const auto tap = feeder_->tap();
    live_.remove(coid().view());
    drain({trade(1)}, &tap);
    EXPECT_EQ(feeder_->stats().posted, 0u);
    EXPECT_EQ(feeder_->stats().not_converted, 1u);
    EXPECT_EQ(feeder_->stats().last_conversion_failure, hy::SpotFeedResult::UnknownOrder);
    EXPECT_FALSE(feeder_->clean());
    EXPECT_TRUE(feeder_->healthy());  // nothing was lost on the ledger side; the fill is simply unposted
    EXPECT_EQ(store_->wal_sequence(), 0u);
}

TEST_F(SpotLedgerFeederTest, RedeliveryIsRecognisedAndAGapIsRefusedAndCounted) {
    const auto tap = feeder_->tap();
    drain({trade(1), trade(1)}, &tap);
    EXPECT_EQ(feeder_->stats().posted, 1u);
    EXPECT_EQ(feeder_->stats().already_applied, 1u);
    EXPECT_TRUE(feeder_->clean());

    drain({trade(3)}, &tap);  // trade 2 never arrived
    EXPECT_EQ(feeder_->stats().rejected, 1u);
    EXPECT_EQ(feeder_->stats().last_append_failure, hy::LedgerAppendResult::Rejected);
    EXPECT_FALSE(feeder_->clean());
    EXPECT_EQ(store_->wal_sequence(), 1u);
}

TEST_F(SpotLedgerFeederTest, ReportsThatAreNotTradesAreIgnoredAndAnUnconfirmedAppendIsNotHealthy) {
    const auto tap = feeder_->tap();
    auto account_position = trade(1);
    account_position.kind = hy::UserDataEventKind::OutboundAccountPosition;
    auto cancelled = trade(1);
    cancelled.exec_type = hy::ExecutionType::Canceled;
    cancelled.trade_id = -1;
    drain({account_position, cancelled}, &tap);
    EXPECT_EQ(feeder_->stats().trades_seen, 0u);
    EXPECT_EQ(store_->wal_sequence(), 0u);

    hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::AfterWalAppendBeforeTip);
    drain({trade(1)}, &tap);
    EXPECT_EQ(feeder_->stats().unconfirmed, 1u);
    EXPECT_FALSE(feeder_->healthy());
    EXPECT_FALSE(feeder_->clean());
}

// Slice 14: what the orders that may still fill could account for (spot_ledger_inflight_bounds.hpp), as the feeder reports it for the reconcile gate.
TEST_F(SpotLedgerFeederTest, AnOrderTheLiveTableTracksAndTheFeederDoesNotRetainMakesTheBoundsIncomplete) {
    hy::InFlightFillBounds bounds{};
    ASSERT_TRUE(feeder_->collect_in_flight_bounds(bounds));  // the order SetUp tracked before any tap was installed
    EXPECT_FALSE(bounds.complete);
    EXPECT_EQ(bounds.count, 0u);
}

TEST_F(SpotLedgerFeederTest, ARetainedOrderGivesItsUnpostedQuantityInBalanceTicks) {
    live_.remove(coid().view());
    live_.set_track_tap(feeder_->track_tap());
    ASSERT_TRUE(live_.track(coid(2).view(), 0, hy::OrderSide::Buy, 2, 3, 4, 3000, "BTCUSDT"));  // 3.000 BTC
    hy::InFlightFillBounds bounds{};
    ASSERT_TRUE(feeder_->collect_in_flight_bounds(bounds));
    ASSERT_TRUE(bounds.complete);
    ASSERT_EQ(bounds.count, 1u);
    EXPECT_STREQ(bounds.orders[0].base, "BTC");
    EXPECT_STREQ(bounds.orders[0].quote, "USDT");
    EXPECT_EQ(bounds.orders[0].side, hy::OrderSide::Buy);
    EXPECT_EQ(bounds.orders[0].max_base_ticks, 3 * kOne);

    const auto tap = feeder_->tap();
    drain({trade(1, 2)}, &tap);  // 1.000 BTC posted for it
    ASSERT_TRUE(feeder_->collect_in_flight_bounds(bounds));
    ASSERT_TRUE(bounds.complete);
    ASSERT_EQ(bounds.count, 1u);
    EXPECT_EQ(bounds.orders[0].max_base_ticks, 2 * kOne) << "what the ledger holds for it is taken off";
}

TEST_F(SpotLedgerFeederTest, AnOrderAFinalReportClosedIsNotInTheBoundsEvenWhileTheLiveTableStillTracksIt) {
    live_.remove(coid().view());
    live_.set_track_tap(feeder_->track_tap());
    ASSERT_TRUE(live_.track(coid(2).view(), 0, hy::OrderSide::Buy, 2, 3, 4, 1000, "BTCUSDT"));
    auto closing = trade(1, 2);
    closing.order_status = hy::OrderState::Filled;
    const auto tap = feeder_->tap();
    drain({closing}, &tap);
    hy::InFlightFillBounds bounds{};
    ASSERT_TRUE(feeder_->collect_in_flight_bounds(bounds));
    EXPECT_TRUE(bounds.complete);
    EXPECT_EQ(bounds.count, 0u);
}

TEST_F(SpotLedgerFeederTest, AnOrderWhoseQuantityIsUnknownCannotBeBounded) {
    live_.remove(coid().view());
    live_.set_track_tap(feeder_->track_tap());
    ASSERT_TRUE(live_.track(coid(2).view(), 0, hy::OrderSide::Sell, 2, 3, 4, 0, "BTCUSDT"));  // intended quantity 0 = unknown
    hy::InFlightFillBounds bounds{};
    ASSERT_TRUE(feeder_->collect_in_flight_bounds(bounds));
    EXPECT_FALSE(bounds.complete);
    EXPECT_EQ(bounds.count, 0u);
}

TEST_F(SpotLedgerFeederTest, TheBoundsSourceReachesTheSameAnswer) {
    live_.remove(coid().view());
    live_.set_track_tap(feeder_->track_tap());
    ASSERT_TRUE(live_.track(coid(2).view(), 0, hy::OrderSide::Sell, 2, 3, 4, 1000, "BTCUSDT"));
    const hy::InFlightBoundsSource source = feeder_->bounds_source();
    ASSERT_TRUE(source.valid());
    hy::InFlightFillBounds bounds{};
    ASSERT_TRUE(source.fill(bounds));
    ASSERT_EQ(bounds.count, 1u);
    EXPECT_EQ(bounds.orders[0].side, hy::OrderSide::Sell);
    EXPECT_EQ(bounds.orders[0].max_base_ticks, kOne);
}

// The order-side probe (spot_ledger_order_side_probe.hpp): the exchange's record of each order that may still fill, next to what the ledger posted.
struct FakeOrderQuery {
    hy::QueryResult result{};
    int calls{0};
    hy::OrderExpectation last{};  // what the most recent call asked about
    static hy::QueryResult answer(const hy::OrderExpectation& expected, void* user_data) {
        auto* self = static_cast<FakeOrderQuery*>(user_data);
        ++self->calls;
        self->last = expected;
        return self->result;
    }
    hy::QueryPort port() { return hy::QueryPort{&FakeOrderQuery::answer, this}; }
};

hy::QueryResult found(std::int64_t exchange_order_id, std::int64_t filled_qty_ticks) {
    hy::QueryResult r{};
    r.outcome = hy::QueryOutcome::Found;
    r.exchange_order_id = exchange_order_id;
    r.filled_qty_ticks = filled_qty_ticks;
    return r;
}

class OrderSideProbeTest : public SpotLedgerFeederTest {
protected:
    // The order SetUp tracked, tracked by the reconcile table as the order path would have, with the exchange id the stream gave it.
    void track_in_reconcile(std::uint8_t qty_scale = 3) {
        hy::OrderRecord rec{};
        rec.client_order_id = coid();
        rec.symbol_id = 0;
        rec.side = hy::OrderSide::Buy;
        rec.intended_price_ticks = 10'000;
        rec.intended_qty_ticks = 5'000;
        rec.exchange_order_id = 9001;
        rec.rules_snapshot_at_submit.qty_scale = qty_scale;
        rec.state = hy::OrderState::Submitting;
        rec.transition_to(hy::OrderState::Accepted);
        ASSERT_TRUE(tracker_.track(hy::InFlightHandle{0, 1}, rec, hy::ReconcileTime{std::chrono::milliseconds{0}}));
    }
    // One fill of 1.000 BTC posted for the order; the report says it is still open.
    void post_one_fill() {
        const auto tap = feeder_->tap();
        drain({trade(1)}, &tap);
        ASSERT_EQ(feeder_->stats().posted, 1u);
    }

    hy::OrderTracker tracker_;
    FakeOrderQuery query_;
};

TEST_F(OrderSideProbeTest, ItSetsWhatTheExchangeSaysTheOrderFilledNextToWhatTheLedgerPosted) {
    post_one_fill();
    track_in_reconcile();
    query_.result = found(9001, 2'000);  // 2.000 BTC on the exchange, 1.000 posted
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());

    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(probe.source().fill(evidence));
    ASSERT_TRUE(evidence.complete);
    ASSERT_EQ(evidence.count, 1u);
    EXPECT_STREQ(evidence.orders[0].base, "BTC");
    EXPECT_STREQ(evidence.orders[0].quote, "USDT");
    EXPECT_EQ(evidence.orders[0].side, hy::OrderSide::Buy);
    EXPECT_EQ(evidence.orders[0].exchange_filled_ticks, 2 * kOne);
    EXPECT_EQ(evidence.orders[0].ledger_filled_ticks, kOne);
    EXPECT_EQ(query_.calls, 1);
    EXPECT_EQ(probe.rounds(), 1u);
    EXPECT_EQ(probe.queries(), 1u);
    EXPECT_EQ(probe.unanswered(), 0u);
    const auto& round = probe.last_round();
    EXPECT_EQ(round.open, 1u);
    EXPECT_EQ(round.answered, 1u);
    EXPECT_EQ(round.asked, 1u);
    EXPECT_EQ(round.first_unanswered_outcome, -1);
    EXPECT_TRUE(round.feeder_complete);
    EXPECT_TRUE(round.port_valid);
    EXPECT_FALSE(round.over_capacity);
}

TEST_F(OrderSideProbeTest, AnOrderTheExchangeDidNotAnswerMakesTheEvidenceIncomplete) {
    post_one_fill();
    track_in_reconcile();
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());
    for (const hy::QueryOutcome outcome : {hy::QueryOutcome::Inconclusive, hy::QueryOutcome::NotSent}) {
        query_.result = hy::QueryResult{};
        query_.result.outcome = outcome;
        hy::OrderSideEvidence evidence{};
        ASSERT_TRUE(probe.source().fill(evidence));
        EXPECT_FALSE(evidence.complete) << static_cast<int>(outcome);
        EXPECT_EQ(evidence.count, 0u);
        EXPECT_EQ(probe.last_round().open, 1u) << static_cast<int>(outcome);
        EXPECT_EQ(probe.last_round().answered, 0u) << static_cast<int>(outcome);
        EXPECT_EQ(probe.last_round().first_unanswered_outcome, static_cast<int>(outcome));
        EXPECT_FALSE(probe.last_round().first_coid_empty);
        EXPECT_TRUE(probe.last_round().first_symbol_empty);  // the fixture's record carries no symbol
    }
    EXPECT_EQ(probe.unanswered(), 2u);
}

TEST_F(OrderSideProbeTest, AnOrderTheReconcileTableDoesNotHoldAndWhoseSentPriceIsUnknownIsNotAskedAbout) {
    post_one_fill();  // the feeder retains the order and no report has closed it; the tracker is empty; SetUp tracked it without a price or quantity
    query_.result = found(9001, 2'000);
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(probe.source().fill(evidence));
    EXPECT_FALSE(evidence.complete);
    EXPECT_EQ(query_.calls, 0);
}

TEST_F(OrderSideProbeTest, AnOrderTheFeederDoesNotRetainMakesItIncompleteAndAClosedOrderIsNotAsked) {
    track_in_reconcile();
    query_.result = found(9001, 2'000);
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(probe.source().fill(evidence));
    EXPECT_FALSE(evidence.complete) << "the live table tracks an order the feeder has not retained: it cannot be covered";
    EXPECT_EQ(query_.calls, 0);

    auto filled = trade(1);
    filled.order_status = hy::OrderState::Filled;  // a final status: no further fill is expected
    const auto tap = feeder_->tap();
    drain({filled}, &tap);
    ASSERT_TRUE(probe.source().fill(evidence));
    EXPECT_TRUE(evidence.complete);
    EXPECT_EQ(evidence.count, 0u);
    EXPECT_EQ(query_.calls, 0);
}

TEST_F(OrderSideProbeTest, MoreOrdersThanTheQueryBudgetIsNotStartedAndAScaleThatDisagreesIsNotAnswered) {
    post_one_fill();
    track_in_reconcile();
    query_.result = found(9001, 2'000);
    hy::SpotLedgerOrderSideProbe none_allowed(*feeder_, tracker_, query_.port(), 0);
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(none_allowed.source().fill(evidence));
    EXPECT_FALSE(evidence.complete);
    EXPECT_EQ(query_.calls, 0);

    hy::OrderTracker other;
    hy::OrderRecord rec{};
    rec.client_order_id = coid();
    rec.exchange_order_id = 9001;
    rec.rules_snapshot_at_submit.qty_scale = 4;  // the feeder retained scale 3
    rec.state = hy::OrderState::Submitting;
    rec.transition_to(hy::OrderState::Accepted);
    ASSERT_TRUE(other.track(hy::InFlightHandle{0, 1}, rec, hy::ReconcileTime{std::chrono::milliseconds{0}}));
    hy::SpotLedgerOrderSideProbe mismatched(*feeder_, other, query_.port());
    ASSERT_TRUE(mismatched.source().fill(evidence));
    EXPECT_FALSE(evidence.complete);
    EXPECT_EQ(mismatched.unanswered(), 1u);
}

TEST_F(OrderSideProbeTest, WithoutAQueryPortTheEvidenceIsIncompleteAndTheExchangeIdFromTheRecordIsUsedWhenTheAnswerHasNone) {
    post_one_fill();
    track_in_reconcile();
    hy::SpotLedgerOrderSideProbe unwired(*feeder_, tracker_, hy::QueryPort{});
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(unwired.source().fill(evidence));
    EXPECT_FALSE(evidence.complete);

    query_.result = found(0, 1'000);  // the answer names no exchange id: the tracked record's is used
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());
    ASSERT_TRUE(probe.source().fill(evidence));
    ASSERT_TRUE(evidence.complete);
    EXPECT_EQ(evidence.orders[0].exchange_filled_ticks, kOne);
    EXPECT_EQ(evidence.orders[0].ledger_filled_ticks, kOne);
}

// The hold relay (user_data_hold_relay.hpp) is what makes the order side's situation happen on a real exchange: the fill is upstream of the order table
// and the feeder alike, so the order stays an active order for both while the exchange has already filled it.
TEST_F(OrderSideProbeTest, AFillTheRelayHoldsLeavesTheExchangeAheadOfTheLedgerUntilTheRelayLetsItGo) {
    live_.remove(coid().view());  // the order SetUp tracked is not this test's, and one the feeder does not retain would make the evidence incomplete
    live_.set_track_tap(feeder_->track_tap());
    ASSERT_TRUE(live_.track(coid(2).view(), 0, hy::OrderSide::Buy, 2, 3, 4, 1000, "BTCUSDT"));  // the feeder retains it at registration
    hy::OrderRecord rec{};
    rec.client_order_id = coid(2);
    rec.symbol_id = 0;
    rec.side = hy::OrderSide::Buy;
    rec.intended_price_ticks = 10'000;
    rec.intended_qty_ticks = 5'000;
    rec.exchange_order_id = 9001;
    rec.rules_snapshot_at_submit.qty_scale = 3;
    rec.state = hy::OrderState::Submitting;
    rec.transition_to(hy::OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(hy::InFlightHandle{0, 2}, rec, hy::ReconcileTime{std::chrono::milliseconds{0}}));

    hy::UserDataWsEventRing from_session;
    hy::UserDataWsEventRing to_pipeline;
    hy::UserDataHoldRelay relay(from_session, to_pipeline, hy::UserDataHoldConfig{1, 5'000});
    const auto tap = feeder_->tap();
    const auto pipeline_pass = [&] {
        hy::drain_user_data_events(in_flight_, nullptr, to_pipeline, 1'000, nullptr, &live_, nullptr, nullptr, nullptr, &tap);
    };

    ASSERT_TRUE(from_session.try_push(trade(1, 2)));  // the exchange has filled 1.000 BTC of the order
    relay.pump(0);
    pipeline_pass();
    ASSERT_TRUE(relay.holding());
    EXPECT_EQ(feeder_->stats().trades_seen, 0u);  // the stream is late: the ledger has not heard
    EXPECT_EQ(store_->projection().balance_of("BTC"), 0);

    query_.result = found(9001, 1'000);  // ... and the order query, which does not depend on the stream, says so
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(probe.source().fill(evidence));
    ASSERT_TRUE(evidence.complete);
    ASSERT_EQ(evidence.count, 1u);
    EXPECT_EQ(evidence.orders[0].exchange_filled_ticks, kOne);
    EXPECT_EQ(evidence.orders[0].ledger_filled_ticks, 0);

    relay.pump(5'000);  // the hold is over: the report arrives, late and unchanged
    pipeline_pass();
    EXPECT_FALSE(relay.holding());
    EXPECT_EQ(feeder_->stats().posted, 1u);
    EXPECT_EQ(store_->projection().balance_of("BTC"), kOne);
    ASSERT_TRUE(probe.source().fill(evidence));
    ASSERT_TRUE(evidence.complete);
    EXPECT_EQ(evidence.orders[0].exchange_filled_ticks, evidence.orders[0].ledger_filled_ticks);
}

// An order whose submit response was already FILLED never enters the reconcile table, yet the feeder keeps it until a report closes it. With the
// stream held it is exactly the order the exchange has filled and the ledger has not.
class OrderSideProbeUntrackedTest : public OrderSideProbeTest {
protected:
    // The order the feeder retains at registration, sent with a price and quantity; the reconcile table is left empty.
    void register_filled_at_submit(std::uint64_t seq = 2, hy::OrderSide side = hy::OrderSide::Buy, std::int64_t price = 10'000, std::int64_t qty = 5'000) {
        live_.remove(coid().view());
        live_.set_track_tap(feeder_->track_tap());
        ASSERT_TRUE(live_.track(coid(static_cast<std::uint32_t>(seq)).view(), 0, side, 2, 3, 4, qty, "BTCUSDT", price));
    }
};

TEST_F(OrderSideProbeUntrackedTest, AnOrderOnlyTheFeederRetainsIsAskedAboutFromWhatItWasSentWithAndFitsTheLedgerBehind) {
    register_filled_at_submit();
    hy::UserDataWsEventRing from_session;
    hy::UserDataWsEventRing to_pipeline;
    hy::UserDataHoldRelay relay(from_session, to_pipeline, hy::UserDataHoldConfig{1, 5'000});
    const auto tap = feeder_->tap();
    ASSERT_TRUE(from_session.try_push(trade(1, 2)));  // the exchange has filled 1.000 BTC; the report is held
    relay.pump(0);
    hy::drain_user_data_events(in_flight_, nullptr, to_pipeline, 1'000, nullptr, &live_, nullptr, nullptr, nullptr, &tap);
    ASSERT_TRUE(relay.holding());
    ASSERT_EQ(feeder_->stats().trades_seen, 0u);

    query_.result = found(9001, 1'000);
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());  // the tracker is empty
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(probe.source().fill(evidence));
    ASSERT_TRUE(evidence.complete);
    ASSERT_EQ(evidence.count, 1u);
    EXPECT_EQ(evidence.orders[0].exchange_filled_ticks, kOne);
    EXPECT_EQ(evidence.orders[0].ledger_filled_ticks, 0);
    EXPECT_EQ(query_.calls, 1);
    EXPECT_EQ(probe.unanswered(), 0u);
    EXPECT_EQ(probe.last_round().open, 1u);
    EXPECT_EQ(probe.last_round().answered, 1u);
    EXPECT_EQ(probe.last_round().asked, 1u);
    EXPECT_FALSE(probe.last_round().first_symbol_empty);

    // The question is exactly what the order was sent with: the REST answer is matched against all of it.
    EXPECT_EQ(query_.last.client_order_id.view(), coid(2).view());
    EXPECT_EQ(query_.last.rules_snapshot_at_submit.symbol_name(), "BTCUSDT");
    EXPECT_EQ(query_.last.side, hy::OrderSide::Buy);
    EXPECT_EQ(query_.last.order_type, hy::OrderType::Limit);
    EXPECT_EQ(query_.last.intended_price_ticks, 10'000);
    EXPECT_EQ(query_.last.intended_qty_ticks, 5'000);
    EXPECT_EQ(query_.last.rules_snapshot_at_submit.price_scale, 2);
    EXPECT_EQ(query_.last.rules_snapshot_at_submit.qty_scale, 3);
    EXPECT_EQ(query_.last.rules_snapshot_at_submit.quote_scale, 4);
    EXPECT_FALSE(query_.last.pending_cancel.present());

    // BTC up by the fill the ledger has not heard of, USDT down: the difference fits the order.
    hy::LedgerReconciliationReport report{};
    hy::detail::recon_add(report, hy::LedgerDiscrepancyKind::BalanceMismatch, "BTC", 0, kOne);
    hy::detail::recon_add(report, hy::LedgerDiscrepancyKind::BalanceMismatch, "USDT", 10'000 * kOne, 9'900 * kOne);
    EXPECT_EQ(hy::classify_against_order_side(report, evidence), hy::OrderSideVerdict::LedgerBehindFits);

    relay.pump(5'000);  // the hold is over: the report arrives, late and unchanged
    hy::drain_user_data_events(in_flight_, nullptr, to_pipeline, 1'000, nullptr, &live_, nullptr, nullptr, nullptr, &tap);
    ASSERT_TRUE(probe.source().fill(evidence));
    ASSERT_TRUE(evidence.complete);
    EXPECT_EQ(evidence.orders[0].exchange_filled_ticks, evidence.orders[0].ledger_filled_ticks);
}

TEST_F(OrderSideProbeUntrackedTest, TheExchangeIdAReportGaveTheOrderIsUsedWhenTheAnswerHasNone) {
    register_filled_at_submit();
    const auto tap = feeder_->tap();
    drain({trade(1, 2)}, &tap);  // posted: 1.000 BTC, the report carried exchange order id 9001
    ASSERT_EQ(feeder_->stats().posted, 1u);
    query_.result = found(0, 2'000);
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(probe.source().fill(evidence));
    ASSERT_TRUE(evidence.complete);
    EXPECT_EQ(evidence.orders[0].exchange_filled_ticks, 2 * kOne);
    EXPECT_EQ(evidence.orders[0].ledger_filled_ticks, kOne);
}

TEST_F(OrderSideProbeUntrackedTest, WhenTheExchangeDoesNotAnswerTheEvidenceStaysIncomplete) {
    register_filled_at_submit();
    const auto tap = feeder_->tap();
    drain({trade(1, 2)}, &tap);
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());
    for (const hy::QueryOutcome outcome : {hy::QueryOutcome::Inconclusive, hy::QueryOutcome::NotSent}) {
        query_.result = hy::QueryResult{};
        query_.result.outcome = outcome;
        hy::OrderSideEvidence evidence{};
        ASSERT_TRUE(probe.source().fill(evidence));
        EXPECT_FALSE(evidence.complete) << static_cast<int>(outcome);
        EXPECT_EQ(evidence.count, 0u);
        EXPECT_EQ(probe.last_round().first_unanswered_outcome, static_cast<int>(outcome));
    }
    EXPECT_EQ(probe.unanswered(), 2u);
}

// What the exchange's answer is matched against has to be known before a query is sent; otherwise nothing is sent and the evidence stays incomplete.
void expect_not_asked(OrderSideProbeUntrackedTest& t, const hy::SpotLedgerFeeder& feeder, const hy::OrderTracker& tracker, FakeOrderQuery& query) {
    (void)t;
    query.result = found(9001, 1'000);
    hy::SpotLedgerOrderSideProbe probe(feeder, tracker, query.port());
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(probe.source().fill(evidence));
    EXPECT_FALSE(evidence.complete);
    EXPECT_EQ(evidence.count, 0u);
    EXPECT_EQ(query.calls, 0);
    EXPECT_EQ(probe.unanswered(), 1u);
    EXPECT_EQ(probe.last_round().asked, 0u);
    EXPECT_EQ(probe.last_round().first_unanswered_outcome, 101);
}

TEST_F(OrderSideProbeUntrackedTest, AnOrderSentWithoutAKnownPriceIsNotAskedAboutAndNothingIsSent) {
    register_filled_at_submit(2, hy::OrderSide::Buy, /*price=*/0, 5'000);
    expect_not_asked(*this, *feeder_, tracker_, query_);
}

TEST_F(OrderSideProbeUntrackedTest, AnOrderSentWithoutAKnownQuantityIsNotAskedAboutAndNothingIsSent) {
    register_filled_at_submit(2, hy::OrderSide::Buy, 10'000, /*qty=*/0);
    expect_not_asked(*this, *feeder_, tracker_, query_);
}

TEST_F(OrderSideProbeUntrackedTest, AnOrderOfASymbolTheFeederHasNoIdentityForIsNotAskedAboutAndNothingIsSent) {
    live_.remove(coid().view());
    std::vector<hy::SpotSymbolIdentity> none;
    hy::SpotLedgerFeeder blind(*store_, live_, none);
    live_.set_track_tap(blind.track_tap());
    ASSERT_TRUE(live_.track(coid(2).view(), 0, hy::OrderSide::Buy, 2, 3, 4, 5'000, "BTCUSDT", 10'000));
    expect_not_asked(*this, blind, tracker_, query_);
    live_.set_track_tap();
}

TEST_F(OrderSideProbeUntrackedTest, AnOrderBothTablesHoldIsAskedAboutOnceFromTheReconcileRecord) {
    register_filled_at_submit();
    hy::OrderRecord rec{};
    rec.client_order_id = coid(2);
    rec.symbol_id = 0;
    rec.side = hy::OrderSide::Buy;
    rec.intended_price_ticks = 10'000;
    rec.intended_qty_ticks = 5'000;
    rec.exchange_order_id = 9001;
    rec.rules_snapshot_at_submit.qty_scale = 3;
    rec.state = hy::OrderState::Submitting;
    rec.transition_to(hy::OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(hy::InFlightHandle{0, 2}, rec, hy::ReconcileTime{std::chrono::milliseconds{0}}));
    const auto tap = feeder_->tap();
    drain({trade(1, 2)}, &tap);
    query_.result = found(9001, 2'000);
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(probe.source().fill(evidence));
    ASSERT_TRUE(evidence.complete);
    EXPECT_EQ(evidence.count, 1u);
    EXPECT_EQ(query_.calls, 1);
    EXPECT_TRUE(query_.last.rules_snapshot_at_submit.symbol[0] == '\0') << "the record's expectation, not the feeder's";
}

TEST_F(OrderSideProbeUntrackedTest, OneOrderInEachTableGivesTwoLinesAndAClosedOneIsNotAsked) {
    register_filled_at_submit(2);
    ASSERT_TRUE(live_.track(coid(3).view(), 0, hy::OrderSide::Sell, 2, 3, 4, 5'000, "BTCUSDT", 10'000));
    hy::OrderRecord rec{};
    rec.client_order_id = coid(3);
    rec.symbol_id = 0;
    rec.side = hy::OrderSide::Sell;
    rec.intended_price_ticks = 10'000;
    rec.intended_qty_ticks = 5'000;
    rec.exchange_order_id = 9002;
    rec.rules_snapshot_at_submit.qty_scale = 3;
    rec.state = hy::OrderState::Submitting;
    rec.transition_to(hy::OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(hy::InFlightHandle{0, 3}, rec, hy::ReconcileTime{std::chrono::milliseconds{0}}));
    ASSERT_TRUE(live_.track(coid(4).view(), 0, hy::OrderSide::Buy, 2, 3, 4, 5'000, "BTCUSDT", 10'000));
    auto closed = trade(1, 4, 9004);
    closed.order_status = hy::OrderState::Filled;
    const auto tap = feeder_->tap();
    drain({closed}, &tap);  // the feeder retained coid(4) and a report closed it
    query_.result = found(9001, 1'000);
    hy::SpotLedgerOrderSideProbe probe(*feeder_, tracker_, query_.port());
    hy::OrderSideEvidence evidence{};
    ASSERT_TRUE(probe.source().fill(evidence));
    EXPECT_TRUE(evidence.complete);
    EXPECT_EQ(evidence.count, 2u);
    EXPECT_EQ(query_.calls, 2);
}

}  // namespace
