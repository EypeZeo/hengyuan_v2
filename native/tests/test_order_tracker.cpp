// Layer for order_tracker.hpp: the reconcile/poll loop that drives Ambiguous
// orders toward a discovered state. Single-threaded here (poll_once() and
// drain_reconcile_events() are plain functions, exactly as testable as
// orchestrate_submit() itself) -- the cross-thread claim gets its own real
// two-thread TSan test (test_spsc_concurrency.cpp-adjacent, see plan).
#include <gtest/gtest.h>
#include <hengyuan/order_tracker.hpp>

#include "reconcile_test_clock.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <type_traits>
#include <vector>

using namespace hy;

static_assert(!std::is_convertible_v<std::int64_t, ReconcileTime>);
static_assert(!std::is_convertible_v<std::chrono::system_clock::time_point, ReconcileTime>);

// --- Mock QueryPort (mirrors test_live_submit_orchestrator.cpp's mock_submit pattern) ---

static QueryResult g_mock_query_result{};
static int g_mock_query_call_count = 0;

static QueryResult mock_query(const OrderExpectation& /*expected*/, void* /*ud*/) {
    ++g_mock_query_call_count;
    return g_mock_query_result;
}

namespace {

OrderRecord make_ambiguous_record(const char* coid, std::int64_t intended_qty_ticks = 100) {
    OrderRecord rec{};
    // See make_live_record() below for why snprintf rather than strncpy.
    std::snprintf(rec.client_order_id.id, sizeof(rec.client_order_id.id), "%s", coid);
    rec.symbol_id = 1;
    rec.intended_price_ticks = 5000;
    rec.intended_qty_ticks = intended_qty_ticks;
    rec.state = OrderState::Submitting;
    rec.transition_to(OrderState::Ambiguous);
    return rec;
}

// A copy of what the tracker currently holds for `coid` (nullopt if untracked) -- the R-10 tests
// read the stamped anchors and the sent-query count back through the tracker's public iterator.
std::optional<OrderRecord> tracked_record(OrderTracker& tracker, const char* coid) {
    std::optional<OrderRecord> out;
    tracker.for_each_active([&](InFlightHandle, OrderRecord& record, std::int64_t) {
        if (record.client_order_id.view() == coid) out = record;
    });
    return out;
}

class OrderTrackerTest : public ::testing::Test {
protected:
    void SetUp() override {
        g_mock_query_result = QueryResult{};
        g_mock_query_call_count = 0;
        query_port_.fn = mock_query;
        query_port_.user_data = nullptr;
    }

    OrderTracker tracker_;
    ToReconcileRing inbound_{};
    ReconcileEventRing outbound_{};
    QueryPort query_port_{};
    ReconcilePollPolicy policy_{};
};

}  // namespace

// --- OrderTracker basic behavior ---

TEST_F(OrderTrackerTest, TrackAndUntrack) {
    auto rec = make_ambiguous_record("HY-A");
    EXPECT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    EXPECT_EQ(tracker_.count(), 1u);
    tracker_.untrack("HY-A");
    EXPECT_EQ(tracker_.count(), 0u);
}

TEST_F(OrderTrackerTest, DuplicateCoidRejected) {
    auto rec = make_ambiguous_record("HY-A");
    EXPECT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    EXPECT_FALSE(tracker_.track(InFlightHandle{1, 1}, rec, test::reconcile_at_ms(1000)));
    EXPECT_EQ(tracker_.count(), 1u);
}

TEST_F(OrderTrackerTest, CapacityExhaustedFailsClosed) {
    char coid[32];
    for (std::size_t i = 0; i < OrderTracker::capacity(); ++i) {
        std::snprintf(coid, sizeof(coid), "HY-%zu", i);
        auto rec = make_ambiguous_record(coid);
        ASSERT_TRUE(tracker_.track(InFlightHandle{i, 1}, rec, test::reconcile_at_ms(1000)));
    }
    auto overflow = make_ambiguous_record("HY-OVERFLOW");
    EXPECT_FALSE(tracker_.track(InFlightHandle{99, 1}, overflow, test::reconcile_at_ms(1000)));
}

// --- poll_once: Found path, one case per legal target state ---

// SpscRing/OrderTracker are deliberately non-copy/move-assignable (spsc_ring.hpp);
// each case gets fresh local instances rather than reassigning the fixture's
// members, so this stays a single parameterized test instead of four near-
// identical ones without needing a workaround for that deletion.
TEST_F(OrderTrackerTest, FoundResolvesToEachExchangeFinalState) {
    const OrderState targets[] = {OrderState::Filled, OrderState::Cancelled,
                                   OrderState::Rejected, OrderState::Expired};
    for (OrderState target : targets) {
        SCOPED_TRACE(order_state_name(target));
        OrderTracker tracker;
        ToReconcileRing inbound;
        ReconcileEventRing outbound;

        auto rec = make_ambiguous_record("HY-A", 100);
        ASSERT_TRUE(tracker.track(InFlightHandle{0, 7}, rec, test::reconcile_at_ms(1000)));

        g_mock_query_result = QueryResult{QueryOutcome::Found, target, /*exchange_order_id=*/555,
                                           /*filled_qty=*/target == OrderState::Filled ? 100 : 0,
                                           /*avg_price=*/target == OrderState::Filled ? 5000 : 0};

        poll_once(tracker, inbound, outbound, query_port_, policy_, /*now_ms=*/test::reconcile_at_ms(1000));

        ReconcileEvent ev{};
        ASSERT_TRUE(outbound.try_pop(ev));
        EXPECT_EQ(ev.resulting_state, target);
        EXPECT_EQ(ev.exchange_order_id, 555);
        EXPECT_EQ(ev.handle.slot_index, 0u);
        EXPECT_EQ(ev.handle.generation, 7u);
        EXPECT_EQ(tracker.count(), 0u) << "resolved order must leave the tracker";
    }
}

TEST_F(OrderTrackerTest, FoundResolvesToStillLiveStates) {
    const OrderState targets[] = {OrderState::Accepted, OrderState::PartialFill};
    for (OrderState target : targets) {
        SCOPED_TRACE(order_state_name(target));
        OrderTracker tracker;
        ToReconcileRing inbound;
        ReconcileEventRing outbound;

        auto rec = make_ambiguous_record("HY-A", 100);
        ASSERT_TRUE(tracker.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
        g_mock_query_result = QueryResult{QueryOutcome::Found, target, 555, 40, 5000};

        poll_once(tracker, inbound, outbound, query_port_, policy_, test::reconcile_at_ms(1000));

        ReconcileEvent ev{};
        ASSERT_TRUE(outbound.try_pop(ev));
        EXPECT_EQ(ev.resulting_state, target);
        // AUDIT EXEC-INFLIGHT-003: this used to assert count()==0 -- reconciliation
        // discovered the order was still live and then dropped it. Since
        // drain_reconcile_events() correctly refuses to release a non-exchange-final
        // in-flight slot, that combination stranded the slot forever. A still-live
        // order must STAY tracked so it still has a route to a terminal state.
        EXPECT_EQ(tracker.count(), 1u)
            << "a still-live order must remain tracked until it reaches a terminal state";
    }
}

// --- Live-order polling: the terminal path for Accepted/PartialFill ---

namespace {
OrderRecord make_live_record(const char* coid, OrderState state,
                             std::int64_t intended_qty_ticks = 100) {
    OrderRecord rec{};
    // snprintf, not strncpy: strncpy(dst, src, kClientOrderIdLen) writes no
    // terminator when src is exactly kClientOrderIdLen chars, which GCC flags under
    // -Werror=stringop-truncation once the source is a runtime buffer it cannot
    // bound. Value-initialization happens to leave id[kClientOrderIdLen] zero, but
    // relying on that is exactly the kind of implicit invariant this repo avoids.
    std::snprintf(rec.client_order_id.id, sizeof(rec.client_order_id.id), "%s", coid);
    rec.symbol_id = 1;
    rec.intended_price_ticks = 5000;
    rec.intended_qty_ticks = intended_qty_ticks;
    rec.exchange_order_id = 555;
    rec.state = OrderState::Submitting;
    rec.transition_to(OrderState::Accepted);
    if (state == OrderState::PartialFill) rec.transition_to(OrderState::PartialFill);
    if (state == OrderState::CancelRequested) rec.transition_to(OrderState::CancelRequested);
    return rec;
}
}  // namespace

TEST_F(OrderTrackerTest, AcceptedOrderReachesFilledAndLeavesTracker) {
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{3, 9}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Filled, 555, 100, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::Filled);
    EXPECT_EQ(ev.filled_qty_ticks, 100);
    EXPECT_EQ(ev.handle.slot_index, 3u);
    EXPECT_EQ(tracker_.count(), 0u);
}

TEST_F(OrderTrackerTest, AcceptedOrderReachesOperatorCancelledAndLeavesTracker) {
    // The docs/NATIVE_EXIT_SAFETY_RUNBOOK.md case: the operator cancels from the
    // Binance app, so the order goes Accepted -> Cancelled with no local
    // CancelRequested. validate_transition() used to reject that edge outright
    // (audit STATE-TRANS-011).
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Cancelled, 555, 0, 0};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::Cancelled);
    EXPECT_EQ(tracker_.count(), 0u);
}

TEST_F(OrderTrackerTest, AcceptedOrderDiscoversCancelRequestedViaLivePoll) {
    // L4 §6.6: a resting order's ordinary flat-cadence live poll (NOT an Ambiguous
    // reconciliation) can discover PENDING_CANCEL -- exercises
    // detail::is_legal_query_target()'s Accepted->CancelRequested edge specifically, which is
    // a separate legality table from detail::is_legal_ambiguous_target() and was the bug this
    // batch's external review caught: it gates poll_once() for the live-poll path (line ~450)
    // before validate_transition() is ever consulted.
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::CancelRequested, 555, 0, 0};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev)) << "state changed (Accepted -> CancelRequested), must emit";
    EXPECT_EQ(ev.resulting_state, OrderState::CancelRequested);
    // CancelRequested is not exchange-final -- the cancel is still in flight on Binance's side,
    // so the order must stay tracked, unlike the *Cancelled tests above.
    EXPECT_EQ(tracker_.count(), 1u);
}

TEST_F(OrderTrackerTest, CancelRequestedOrderKeepsPollingUntilExchangeFinal) {
    auto rec = make_live_record("HY-CANCEL", OrderState::CancelRequested);
    ASSERT_TRUE(tracker_.track(InFlightHandle{2, 4}, rec, test::reconcile_at_ms(0)));

    // PENDING_CANCEL again: a definite answer, but no state/fill change and no
    // resolution event. Most importantly, this state remains pollable.
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::CancelRequested, 555, 0, 0};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
    EXPECT_EQ(tracker_.count(), 1u);
    EXPECT_EQ(g_mock_query_call_count, 1);

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Cancelled, 555, 0, 0};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_,
              test::reconcile_at_ms(1000 + policy_.live_poll_interval_ms));
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.prior_state, OrderState::CancelRequested);
    EXPECT_EQ(ev.resulting_state, OrderState::Cancelled);
    EXPECT_EQ(tracker_.count(), 0u);
    EXPECT_EQ(g_mock_query_call_count, 2);
}

TEST_F(OrderTrackerTest, CancelRequestedCanResolveToStillWorkingStates) {
    for (const auto target : {OrderState::Accepted, OrderState::PartialFill}) {
        SCOPED_TRACE(order_state_name(target));
        OrderTracker tracker;
        ToReconcileRing inbound;
        ReconcileEventRing outbound;
        auto rec = make_live_record("HY-CANCEL", OrderState::CancelRequested);
        ASSERT_TRUE(tracker.track(InFlightHandle{2, 4}, rec, test::reconcile_at_ms(0)));

        g_mock_query_result = QueryResult{QueryOutcome::Found, target, 555,
                                           target == OrderState::PartialFill ? 40 : 0,
                                           target == OrderState::PartialFill ? 5000 : 0};
        poll_once(tracker, inbound, outbound, query_port_, policy_, test::reconcile_at_ms(1000));

        ReconcileEvent ev{};
        ASSERT_TRUE(outbound.try_pop(ev));
        EXPECT_EQ(ev.prior_state, OrderState::CancelRequested);
        EXPECT_EQ(ev.resulting_state, target);
        EXPECT_EQ(tracker.count(), 1u) << "a failed cancel leaves the order working, not resolved";
        ASSERT_TRUE(tracked_record(tracker, "HY-CANCEL").has_value());
        EXPECT_EQ(tracked_record(tracker, "HY-CANCEL")->state, target);
    }
}

TEST_F(OrderTrackerTest, ProgressivePartialFillWithoutStateChangePublishesOnlyTheDelta) {
    auto rec = make_live_record("HY-PROGRESS", OrderState::PartialFill);
    rec.filled_qty_ticks = 40;
    rec.avg_fill_price_ticks = 5000;
    ASSERT_TRUE(tracker_.track(InFlightHandle{2, 4}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::PartialFill, 555, 60, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev)) << "a larger cumulative fill is new information even when status is unchanged";
    EXPECT_EQ(ev.prior_state, OrderState::PartialFill);
    EXPECT_EQ(ev.resulting_state, OrderState::PartialFill);
    EXPECT_EQ(ev.filled_qty_ticks, 60);
    EXPECT_EQ(ev.fill_delta_qty_ticks, 20);
    EXPECT_EQ(tracker_.count(), 1u);
    EXPECT_EQ(tracked_record(tracker_, "HY-PROGRESS")->filled_qty_ticks, 60);

    // The identical snapshot on the next poll has no new delta and emits nothing.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_,
              test::reconcile_at_ms(1000 + policy_.live_poll_interval_ms));
    EXPECT_FALSE(outbound_.try_pop(ev));
}

TEST_F(OrderTrackerTest, CancelRequestedProgressiveFillPublishesDeltaAndKeepsResources) {
    InFlightRegistry in_flight;
    AuditRingSink audit;
    PositionTruth truth;
    auto rec = make_live_record("HY-CANCEL-FILL", OrderState::CancelRequested);
    rec.filled_qty_ticks = 40;
    rec.avg_fill_price_ticks = 5000;
    const InFlightHandle h = in_flight.register_submit_handle(rec.client_order_id.view());
    ASSERT_TRUE(h.valid());
    ASSERT_TRUE(tracker_.track(h, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::CancelRequested, 555, 60, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));
    drain_reconcile_events(in_flight, &audit, outbound_, 1000, &truth);

    EXPECT_EQ(truth.net_qty_ticks(1), 20) << "only 60 - 40 is newly credited";
    EXPECT_TRUE(in_flight.is_in_flight("HY-CANCEL-FILL"));
    EXPECT_EQ(tracker_.count(), 1u);

    // The final CANCELED snapshot repeats cumulative 60: release the slot but
    // do not credit that quantity a second time.
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Cancelled, 555, 60, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_,
              test::reconcile_at_ms(1000 + policy_.live_poll_interval_ms));
    drain_reconcile_events(in_flight, &audit, outbound_, 2000, &truth);

    EXPECT_EQ(truth.net_qty_ticks(1), 20);
    EXPECT_FALSE(in_flight.is_in_flight("HY-CANCEL-FILL"));
    EXPECT_EQ(tracker_.count(), 0u);
}

TEST_F(OrderTrackerTest, PartialFillOrderReachesCancelled) {
    auto rec = make_live_record("HY-LIVE", OrderState::PartialFill);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Cancelled, 555, 40, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::Cancelled);
    EXPECT_EQ(ev.filled_qty_ticks, 40);
    EXPECT_EQ(tracker_.count(), 0u);
}

TEST_F(OrderTrackerTest, StillRestingLiveOrderEmitsNoEventAndStaysTracked) {
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Accepted, 555, 0, 0};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev)) << "no state change means no event";
    EXPECT_EQ(tracker_.count(), 1u);
    EXPECT_EQ(g_mock_query_call_count, 1);
}

TEST_F(OrderTrackerTest, LiveOrderIsNeverEscalated) {
    // A resting order polled many times must NOT trip the Ambiguous quarantine
    // criterion (R-10): a live order is a normal steady state, not an anomaly.
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Accepted, 555, 0, 0};

    std::int64_t now = 1000;
    for (int i = 0; i < 20; ++i) {
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(now));
        now += policy_.live_poll_interval_ms;
    }

    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev)) << "a resting order must never escalate itself";
    EXPECT_EQ(tracker_.count(), 1u);
    EXPECT_GE(g_mock_query_call_count, 20);
}

TEST_F(OrderTrackerTest, LiveOrderRespectsFlatPollInterval) {
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Accepted, 555, 0, 0};

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));
    ASSERT_EQ(g_mock_query_call_count, 1);

    // Too soon: no second query.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_,
              test::reconcile_at_ms(1000 + policy_.live_poll_interval_ms - 1));
    EXPECT_EQ(g_mock_query_call_count, 1);

    // Interval elapsed: query again.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_,
              test::reconcile_at_ms(1000 + policy_.live_poll_interval_ms));
    EXPECT_EQ(g_mock_query_call_count, 2);
}

TEST_F(OrderTrackerTest, LivePartialFillGrowthPublishesEventBeforeTerminal) {
    auto rec = make_live_record("HY-LIVE", OrderState::PartialFill);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::PartialFill, 555, 60, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::PartialFill);
    EXPECT_EQ(ev.fill_delta_qty_ticks, 60);
    EXPECT_EQ(tracker_.count(), 1u);

    // ...and it still reaches a terminal state afterwards, with only the
    // remaining cumulative delta rather than the full 100 a second time.
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Filled, 555, 100, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_,
              test::reconcile_at_ms(1000 + policy_.live_poll_interval_ms));
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::Filled);
    EXPECT_EQ(ev.fill_delta_qty_ticks, 40);
    EXPECT_EQ(tracker_.count(), 0u);
}

// --- ReconcileEvent symbol_id/side/fill_delta_qty_ticks (TODO 1A.3 follow-up) ---

TEST_F(OrderTrackerTest, ReconcileEventCarriesSymbolIdSideAndFillDelta) {
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    rec.symbol_id = 7;
    rec.side = OrderSide::Sell;
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Filled, 555, 100, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.symbol_id, 7u);
    EXPECT_EQ(ev.side, OrderSide::Sell);
    // Baseline was 0 (never polled before track()) -> full amount is the delta.
    EXPECT_EQ(ev.fill_delta_qty_ticks, 100);
}

TEST_F(OrderTrackerTest, ReconcileEventFillDeltaIsIncrementalNotCumulative) {
    // PartialFill(40) already resting when tracked (as if a prior poll had
    // already observed 40 filled), THEN discovered PartialFill(60) growing to
    // Filled(100) on this poll -- the delta must be 100-40=60, not the full
    // 100, or PositionTruth would double-count the first 40.
    auto rec = make_live_record("HY-LIVE", OrderState::PartialFill);
    rec.filled_qty_ticks = 40;
    rec.avg_fill_price_ticks = 5000;
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Filled, 555, 100, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.fill_delta_qty_ticks, 60);
}

TEST_F(OrderTrackerTest, FilledWithShortQuantityIsRejected) {
    // An exchange (or a buggy adapter) claiming FILLED while filled_qty is short of
    // intended must not release the in-flight slot on an order that still has
    // quantity resting.
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Filled, 555, 99, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
    EXPECT_EQ(tracker_.count(), 1u) << "must stay tracked, not silently resolved";
}

TEST_F(OrderTrackerTest, LiveOrderCannotRegressToAmbiguous) {
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Ambiguous, 555, 0, 0};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
    EXPECT_EQ(tracker_.count(), 1u);
}

// The full audit chain: Ambiguous -> reconciled to still-live -> polled ->
// terminal -> in-flight slot released. This is the loop that did not close.
TEST_F(OrderTrackerTest, AmbiguousToLiveToTerminalReleasesInFlightSlot) {
    InFlightRegistry in_flight;
    AuditRingSink audit;

    auto rec = make_ambiguous_record("HY-CHAIN", 100);
    auto handle = in_flight.register_submit_handle(rec.client_order_id.view());
    ASSERT_TRUE(handle.valid());
    ASSERT_TRUE(inbound_.try_push(ReconcileIngress{handle, rec}));

    // 1) reconcile discovers the order is actually still live
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Accepted, 555, 0, 0};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));
    drain_reconcile_events(in_flight, &audit, outbound_, 1000);
    EXPECT_TRUE(in_flight.is_in_flight("HY-CHAIN")) << "still live: slot correctly retained";
    EXPECT_EQ(tracker_.count(), 1u) << "still live: still tracked";

    // 2) later it fills
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Filled, 555, 100, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_,
              test::reconcile_at_ms(1000 + policy_.live_poll_interval_ms));
    drain_reconcile_events(in_flight, &audit, outbound_, 2000);

    EXPECT_FALSE(in_flight.is_in_flight("HY-CHAIN")) << "terminal: slot must be released";
    EXPECT_EQ(in_flight.count(), 0u);
    EXPECT_EQ(tracker_.count(), 0u);
}

// The exhaustion scenario the audit reproduced, now driven all the way through.
TEST_F(OrderTrackerTest, SustainedAcceptedOrdersDoNotExhaustInFlightRegistry) {
    InFlightRegistry in_flight;
    AuditRingSink audit;

    for (std::size_t i = 0; i < kMaxInFlight * 2; ++i) {
        char coid[kClientOrderIdLen + 1];
        std::snprintf(coid, sizeof(coid), "HY-%zu", i);

        auto h = in_flight.register_submit_handle(coid);
        ASSERT_TRUE(h.valid()) << "submit #" << i << " was refused a slot";

        auto rec = make_live_record(coid, OrderState::Accepted);
        ASSERT_TRUE(inbound_.try_push(ReconcileIngress{h, rec}));

        const std::int64_t now = 1000 + static_cast<std::int64_t>(i) * policy_.live_poll_interval_ms;
        g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Filled, 555, 100, 5000};
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(now));
        drain_reconcile_events(in_flight, &audit, outbound_, now);
    }

    EXPECT_EQ(in_flight.count(), 0u) << "every filled order must have released its slot";
    EXPECT_EQ(tracker_.count(), 0u);
}

// --- poll_once: Inconclusive path ---

TEST_F(OrderTrackerTest, InconclusiveStaysTrackedAndAmbiguous) {
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    g_mock_query_result = QueryResult{};  // Inconclusive by default

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    EXPECT_EQ(tracker_.count(), 1u);
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev)) << "no event should be published for Inconclusive";
}

TEST_F(OrderTrackerTest, NullQueryPortIsNotSentAndNeverCounted) {
    QueryPort empty_port{};  // fn == nullptr
    EXPECT_FALSE(empty_port.is_valid());
    EXPECT_EQ(empty_port.call(OrderExpectation{}).outcome, QueryOutcome::NotSent)
        << "nothing can be sent through a port that is not wired";
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));

    poll_once(tracker_, inbound_, outbound_, empty_port, policy_, test::reconcile_at_ms(1000));

    EXPECT_EQ(tracker_.count(), 1u) << "null port must not crash/hang and must not resolve or escalate anything";
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->query_attempts, 0) << "an unwired port sends nothing, so counts nothing";
}

// --- poll_once: invalid/out-of-range Query results are rejected, never applied ---

TEST_F(OrderTrackerTest, IllegalConfirmedStateRejected) {
    auto rec = make_ambiguous_record("HY-A", 100);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    // Intent is not a legal Ambiguous target under any circumstance.
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Intent, 1, 0, 0};

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    EXPECT_EQ(tracker_.count(), 1u) << "must stay tracked, not silently transitioned";
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
}

TEST_F(OrderTrackerTest, FilledQtyExceedingIntendedQtyRejected) {
    auto rec = make_ambiguous_record("HY-A", /*intended_qty_ticks=*/100);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Filled, 1,
                                       /*filled_qty=*/101, /*avg_price=*/5000};

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    EXPECT_EQ(tracker_.count(), 1u);
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
}

TEST_F(OrderTrackerTest, NegativeFilledQtyRejected) {
    auto rec = make_ambiguous_record("HY-A", 100);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::PartialFill, 1, -1, 0};

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    EXPECT_EQ(tracker_.count(), 1u);
}

TEST_F(OrderTrackerTest, CumulativeFillCannotRegressDuringCancelFillRace) {
    for (const auto target : {OrderState::PartialFill, OrderState::CancelRequested}) {
        SCOPED_TRACE(order_state_name(target));
        OrderTracker tracker;
        ToReconcileRing inbound;
        ReconcileEventRing outbound;
        auto rec = make_live_record("HY-REGRESS", OrderState::CancelRequested);
        rec.filled_qty_ticks = 40;
        rec.avg_fill_price_ticks = 5000;
        ASSERT_TRUE(tracker.track(InFlightHandle{2, 4}, rec, test::reconcile_at_ms(0)));

        // Both the same-state report and the otherwise-legal reverse transition
        // would compute a negative delta if the cumulative high-water mark were
        // not checked before any state mutation.
        g_mock_query_result = QueryResult{QueryOutcome::Found, target, 555, 20, 5000};
        poll_once(tracker, inbound, outbound, query_port_, policy_, test::reconcile_at_ms(1000));

        ReconcileEvent ev{};
        EXPECT_FALSE(outbound.try_pop(ev));
        ASSERT_TRUE(tracked_record(tracker, "HY-REGRESS").has_value());
        EXPECT_EQ(tracked_record(tracker, "HY-REGRESS")->state, OrderState::CancelRequested);
        EXPECT_EQ(tracked_record(tracker, "HY-REGRESS")->filled_qty_ticks, 40);
    }
}

TEST_F(OrderTrackerTest, NonzeroPriceWithZeroFilledQtyRejected) {
    auto rec = make_ambiguous_record("HY-A", 100);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    // Inconsistent: claims a fill price but zero quantity filled.
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Accepted, 1, 0, 5000};

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    EXPECT_EQ(tracker_.count(), 1u);
}

// --- poll_once: escalation (R-10, the UNKNOWN quarantine criterion) ---
//
// Owner decision 2026-09-29: an Ambiguous order goes to the operator when (1) at least 5 queries
// were actually SENT and at least 5000 ms have passed since it first became Ambiguous, or (2) at
// least 15000 ms have passed since then, whatever the count. Replaces "the third inconclusive
// query", which quarantined about a second in. Time is read on the monotonic clock poll_once() is
// driven by and, when supplied, the wall clock -- the larger elapsed time counts.

TEST_F(OrderTrackerTest, EscalatesOnceEnoughSentQueriesAndEnoughTimeHavePassed) {
    auto rec = make_ambiguous_record("HY-A");
    rec.query_attempts = 5;
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 3}, rec, test::reconcile_at_ms(1000)));  // first became Ambiguous at 1000

    // 5 queries already sent, but only 4999 ms in: keep asking (the query is sent, the count moves on).
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000 + 4999));
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
    EXPECT_EQ(g_mock_query_call_count, 1);
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->query_attempts, 6);

    // 5000 ms in: quarantine, without firing another query.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000 + 5000));
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
    EXPECT_EQ(ev.handle.generation, 3u);
    EXPECT_EQ(tracker_.count(), 0u);
    EXPECT_EQ(g_mock_query_call_count, 1) << "escalation must not fire another query";
}

TEST_F(OrderTrackerTest, TheThirdInconclusiveQueryNoLongerEscalates) {
    // The pre-R-10 cap: three inconclusive queries in about a second -> EscalatedToOperator.
    auto rec = make_ambiguous_record("HY-A");
    rec.query_attempts = 3;
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000 + 1000));

    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
    EXPECT_EQ(tracker_.count(), 1u);
    EXPECT_EQ(g_mock_query_call_count, 1) << "still Ambiguous: the reconcile query goes out";
}

TEST_F(OrderTrackerTest, HardCapEscalatesEvenIfNoQueryWasEverSent) {
    // Every query dies locally (the rate limiter refuses it, the clock is not fresh...): none is
    // "actually sent", so none counts -- but the time it burns still runs into the 15 s cap.
    g_mock_query_result = QueryResult::not_sent();
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    for (std::int64_t t = 0; t < 15'000; t += 250) {
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(t));
    }
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev)) << "not before the cap";
    ASSERT_TRUE(tracked_record(tracker_, "HY-A").has_value());
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->query_attempts, 0) << "nothing was sent, nothing counted";
    EXPECT_GT(g_mock_query_call_count, 10) << "the loop kept trying to send meanwhile";

    const int calls_before = g_mock_query_call_count;
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(15'000));
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
    EXPECT_EQ(tracker_.count(), 0u);
    EXPECT_EQ(g_mock_query_call_count, calls_before) << "escalation must not fire another query";
}

TEST_F(OrderTrackerTest, OnlySentQueriesCountTowardTheQuarantineCriterion) {
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, make_ambiguous_record("HY-A"), test::reconcile_at_ms(0)));

    g_mock_query_result = QueryResult::not_sent();
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(0));
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->query_attempts, 0) << "NotSent is not a sent query";

    g_mock_query_result = QueryResult{};  // Inconclusive: the request WAS sent
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->query_attempts, 1);
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000 + policy_.base_interval_ms));
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->query_attempts, 2);
}

TEST_F(OrderTrackerTest, LocallyRefusedPollsKeepTheBaseBackoffNotTheMaximum) {
    // Regression for the backoff index: with nothing counted yet, query_attempts is 0 and a naive
    // "query_attempts - 1" wraps a uint8 to 255 -- a saturated 5 s delay after a poll that never
    // left the process. The base interval must apply instead.
    g_mock_query_result = QueryResult::not_sent();
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(0));
    ASSERT_EQ(g_mock_query_call_count, 1);
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(policy_.base_interval_ms - 1));
    EXPECT_EQ(g_mock_query_call_count, 1) << "before the base interval: no new attempt";
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(policy_.base_interval_ms));
    EXPECT_EQ(g_mock_query_call_count, 2) << "at the base interval, not five seconds later";
}

TEST_F(OrderTrackerTest, DefaultCadenceQuarantinesAfterFiveSentQueriesAboutNineSecondsIn) {
    // The whole criterion driven by a realistic loop: an always-inconclusive exchange, the default
    // backoff (200 ms, x4, cap 5000 ms) and a 100 ms tick. Queries go out at 0, 0.2, 1.0, 4.2 and
    // 9.2 s; the fifth is the first that lands past the 5 s floor, so the order is quarantined at
    // the next tick -- 9.3 s in, with exactly five sent queries. The old rule did it at about 1 s.
    g_mock_query_result = QueryResult{};  // Inconclusive, every time
    constexpr std::int64_t kStart = 10'000;
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(kStart)));

    std::int64_t escalated_at = -1;
    for (std::int64_t t = kStart; t <= kStart + 20'000 && escalated_at < 0; t += 100) {
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(t));
        ReconcileEvent ev{};
        if (outbound_.try_pop(ev)) {
            EXPECT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
            escalated_at = t;
        }
    }
    ASSERT_GE(escalated_at, 0) << "an order that never resolves must reach the operator";
    EXPECT_EQ(g_mock_query_call_count, 5);
    EXPECT_EQ(escalated_at - kStart, 9300);
    EXPECT_GE(escalated_at - kStart, policy_.quarantine.min_elapsed_ms);
    EXPECT_LT(escalated_at - kStart, policy_.quarantine.hard_cap_ms);
}

TEST_F(OrderTrackerTest, WallClockAloneCanQuarantineWhenTheMonotonicClockStoodStill) {
    // A suspended host: the monotonic clock did not move, the wall clock did.
    constexpr std::int64_t kWall = 1'700'000'000'000;
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000), kWall));

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000), kWall + 14'999);
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000), kWall + 15'000);
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
}

TEST_F(OrderTrackerTest, WallClockSteppingBackwardsNeverPostponesQuarantine) {
    constexpr std::int64_t kWall = 1'700'000'000'000;
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000), kWall));

    // The wall clock is now an hour in the past; the monotonic clock says 15 s have gone by.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000 + 15'000), kWall - 3'600'000);
    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
}

TEST_F(OrderTrackerTest, CallersWithoutAWallClockDecideOnTheMonotonicClockAlone) {
    // Every call site that predates R-10 passes no wall clock and must keep working.
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000 + 14'999));
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000 + 15'000));
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
}

TEST_F(OrderTrackerTest, QuarantinePolicyIsConfigurable) {
    policy_.quarantine.min_sent_queries = 1;
    policy_.quarantine.min_elapsed_ms = 500;
    policy_.quarantine.hard_cap_ms = 2000;
    auto rec = make_ambiguous_record("HY-A");
    rec.query_attempts = 1;
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(499));  // one short of the floor
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(500));  // the configured floor
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
}

TEST_F(OrderTrackerTest, SentQueryCountSaturatesInsteadOfWrapping) {
    // A wrapped uint8 would read 0 and quietly stop counting toward the criterion.
    policy_.quarantine.hard_cap_ms = std::numeric_limits<std::int64_t>::max();
    policy_.quarantine.min_elapsed_ms = std::numeric_limits<std::int64_t>::max();
    auto rec = make_ambiguous_record("HY-A");
    rec.query_attempts = 254;
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0)));

    std::int64_t t = 0;
    for (int i = 0; i < 4; ++i, t += 5000) poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(t));
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->query_attempts, 255);
}

TEST_F(OrderTrackerTest, TrackStampsFirstSightOnBothClocksAndKeepsAnAnchorAlreadySet) {
    auto fresh = make_ambiguous_record("HY-FRESH");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, fresh, test::reconcile_at_ms(1000), 5000));
    EXPECT_EQ(tracked_record(tracker_, "HY-FRESH")->unknown_since_mono_ms, 1000);
    EXPECT_EQ(tracked_record(tracker_, "HY-FRESH")->unknown_since_wall_ms, 5000);

    auto stamped = make_ambiguous_record("HY-STAMPED");
    stamped.unknown_since_mono_ms = 42;
    stamped.unknown_since_wall_ms = 4200;
    ASSERT_TRUE(tracker_.track(InFlightHandle{1, 1}, stamped, test::reconcile_at_ms(1000), 5000));
    EXPECT_EQ(tracked_record(tracker_, "HY-STAMPED")->unknown_since_mono_ms, 42) << "an anchor already set is kept";
    EXPECT_EQ(tracked_record(tracker_, "HY-STAMPED")->unknown_since_wall_ms, 4200);

    auto live = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{2, 1}, live, test::reconcile_at_ms(1000), 5000));
    EXPECT_EQ(tracked_record(tracker_, "HY-LIVE")->unknown_since_mono_ms, OrderRecord::kClockUnset)
        << "a live order was never UNKNOWN in this loop: nothing is stamped";
}

TEST_F(OrderTrackerTest, IngressIsStampedOnTheReconcileLoopsOwnClocks) {
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(inbound_.try_push(ReconcileIngress{InFlightHandle{2, 9}, rec}));
    g_mock_query_result = QueryResult{};

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(7000), 9000);

    ASSERT_TRUE(tracked_record(tracker_, "HY-A").has_value());
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->unknown_since_mono_ms, 7000);
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->unknown_since_wall_ms, 9000);
}

TEST_F(OrderTrackerTest, PollOnceStampsARecordThatArrivedWithoutAnAnchor) {
    // Defense in depth: track() with no monotonic reading leaves the anchor unset; the first
    // poll_once() must close that door (an unset anchor reads as "no time has passed" for ever).
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(OrderRecord::kClockUnset)));
    ASSERT_EQ(tracked_record(tracker_, "HY-A")->unknown_since_mono_ms, OrderRecord::kClockUnset);

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(5000));
    EXPECT_EQ(tracked_record(tracker_, "HY-A")->unknown_since_mono_ms, 5000);

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(5000 + 15'000));
    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
}

TEST_F(OrderTrackerTest, LiveOrderIsNeverQuarantinedHoweverLongItRests) {
    auto rec = make_live_record("HY-LIVE", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(0), 1'700'000'000'000));
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Accepted, 555, 0, 0};

    // A day of ticks on both clocks: far past every quarantine threshold.
    for (std::int64_t t = 0; t <= 86'400'000; t += 60'000) {
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(t), 1'700'000'000'000 + t);
    }
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev));
    EXPECT_EQ(tracker_.count(), 1u);
}

TEST_F(OrderTrackerTest, TheInFlightSlotIsHeldThroughTheWholeWindowAndAfterQuarantine) {
    // Blueprint R-10 invariant: while the window runs, and after the order is quarantined, its
    // InFlightRegistry slot is NOT released -- a longer window costs occupancy, never an
    // unguarded exposure. Driven end to end: ring -> poll_once -> drain_reconcile_events.
    InFlightRegistry in_flight;
    AuditRingSink audit;
    auto rec = make_ambiguous_record("HY-Q");
    auto handle = in_flight.register_submit_handle(rec.client_order_id.view());
    ASSERT_TRUE(handle.valid());
    ASSERT_TRUE(inbound_.try_push(ReconcileIngress{handle, rec}));
    g_mock_query_result = QueryResult{};  // Inconclusive, every time

    bool quarantined = false;
    for (std::int64_t t = 0; t <= 20'000 && !quarantined; t += 100) {
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(t));
        drain_reconcile_events(in_flight, &audit, outbound_, t);
        EXPECT_TRUE(in_flight.is_in_flight("HY-Q")) << "the slot must be held at t=" << t;
        quarantined = (tracker_.count() == 0);  // poll_once untracks an escalated order
    }
    ASSERT_TRUE(quarantined) << "an order that never resolves must reach the operator";
    ASSERT_NE(audit.count(), 0u);
    EXPECT_EQ(audit.last()->event_type, AuditEventType::OrderEscalated);
    EXPECT_TRUE(in_flight.is_in_flight("HY-Q"))
        << "a quarantined order keeps its slot until an operator resolves it";
    EXPECT_EQ(in_flight.count(), 1u);
}

// AUDIT ORDER-RECONCILED-SYMBOL-014's sibling: the escalation branch of poll_once() built its
// ReconcileEvent from the handle, the coid and the resulting state only, so every OrderEscalated
// audit record -- and the durable recovery checkpoint built from it -- carried symbol 0 / Buy,
// for exactly the orders a human has to resolve by hand.
TEST_F(OrderTrackerTest, EscalationEventCarriesTheOrdersIdentityButNoFillFields) {
    auto rec = make_ambiguous_record("HY-ESC");
    rec.symbol_id = 7;
    rec.side = OrderSide::Sell;
    rec.exchange_order_id = 4242;
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 5}, rec, test::reconcile_at_ms(0)));

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(policy_.quarantine.hard_cap_ms));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
    EXPECT_EQ(ev.symbol_id, 7u);
    EXPECT_EQ(ev.side, OrderSide::Sell);
    EXPECT_EQ(ev.exchange_order_id, 4242);
    // Nothing new was observed by an escalation: no fill may reach OrderFillContext/PositionTruth.
    EXPECT_EQ(ev.filled_qty_ticks, 0);
    EXPECT_EQ(ev.avg_fill_price_ticks, 0);
    EXPECT_EQ(ev.fill_delta_qty_ticks, 0);
}

TEST_F(OrderTrackerTest, EscalatedAuditRecordCarriesSymbolSideAndExchangeOrderId) {
    InFlightRegistry in_flight;
    AuditRingSink audit;
    auto rec = make_ambiguous_record("HY-ESC");
    rec.symbol_id = 7;
    rec.side = OrderSide::Sell;
    rec.exchange_order_id = 4242;
    auto handle = in_flight.register_submit_handle(rec.client_order_id.view());
    ASSERT_TRUE(handle.valid());
    ASSERT_TRUE(tracker_.track(handle, rec, test::reconcile_at_ms(0)));

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(policy_.quarantine.hard_cap_ms));
    drain_reconcile_events(in_flight, &audit, outbound_, policy_.quarantine.hard_cap_ms);

    ASSERT_NE(audit.count(), 0u);
    EXPECT_EQ(audit.last()->event_type, AuditEventType::OrderEscalated);
    EXPECT_EQ(audit.last()->symbol_id, 7u);
    EXPECT_EQ(audit.last()->side, OrderSide::Sell);
    EXPECT_EQ(audit.last()->exchange_order_id, 4242);
    EXPECT_TRUE(in_flight.is_in_flight("HY-ESC")) << "an escalated order keeps its slot";
}

// --- poll_once: backoff and throttling ---

TEST_F(OrderTrackerTest, BackoffDelaysNextQueryForSameOrder) {
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, /*now_ms=*/test::reconcile_at_ms(1000)));
    g_mock_query_result = QueryResult{};  // stays Inconclusive every time

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));
    EXPECT_EQ(g_mock_query_call_count, 1);

    // base_interval_ms defaults to 200; well before that has elapsed, must not
    // query again.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1050));
    EXPECT_EQ(g_mock_query_call_count, 1) << "too soon, must skip";

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1250));
    EXPECT_EQ(g_mock_query_call_count, 2) << "backoff elapsed, must query again";
}

TEST_F(OrderTrackerTest, RetryWaitUsesSteadyTimeAcrossClockReversalAndWallClockSteps) {
    constexpr std::int64_t kWall = 1'700'000'000'000;
    policy_.live_poll_interval_ms = 200;
    auto rec = make_live_record("HY-STEADY", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    g_mock_query_result = QueryResult{};

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000), kWall);
    ASSERT_EQ(g_mock_query_call_count, 1);

    // A backward steady reading and an hour-forward wall step cannot end the retry wait.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(900), kWall + 3'600'000);
    EXPECT_EQ(g_mock_query_call_count, 1);

    // The retry is still gated one millisecond before the interval, despite the wall clock stepping back.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1199), kWall - 3'600'000);
    EXPECT_EQ(g_mock_query_call_count, 1);

    // At the exact 200 ms steady interval, the next query is due.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1200), kWall - 3'600'000);
    EXPECT_EQ(g_mock_query_call_count, 2);
}

TEST_F(OrderTrackerTest, RetryWaitDoesNotOverflowAcrossTimePointExtremes) {
    constexpr std::int64_t kLow = std::numeric_limits<std::int64_t>::min() + 1;
    constexpr std::int64_t kHigh = std::numeric_limits<std::int64_t>::max();
    policy_.live_poll_interval_ms = 200;
    auto rec = make_live_record("HY-WIDE-INTERVAL", OrderState::Accepted);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(kLow)));
    g_mock_query_result = QueryResult{};

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(kLow));
    ASSERT_EQ(g_mock_query_call_count, 1);

    // The elapsed interval exceeds int64 milliseconds; it must be treated as due without signed overflow.
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(kHigh));
    EXPECT_EQ(g_mock_query_call_count, 2);
}

TEST_F(OrderTrackerTest, BackoffGrowsWithAttemptCount) {
    EXPECT_EQ(reconcile_backoff_delay_ms(policy_, 0), 200);
    EXPECT_EQ(reconcile_backoff_delay_ms(policy_, 1), 800);
    EXPECT_EQ(reconcile_backoff_delay_ms(policy_, 2), 3200);
    EXPECT_EQ(reconcile_backoff_delay_ms(policy_, 3), 5000) << "saturates at max_interval_ms";
    EXPECT_EQ(reconcile_backoff_delay_ms(policy_, 255), 5000) << "never overflows for a large attempt count";
}

TEST_F(OrderTrackerTest, DegenerateBackoffConfigFailsClosedNotImmediate) {
    ReconcilePollPolicy degenerate{};
    degenerate.base_interval_ms = 0;
    degenerate.max_interval_ms = 3000;
    EXPECT_EQ(reconcile_backoff_delay_ms(degenerate, 0), 3000)
        << "an unrepresentable backoff must delay, never mean immediate retry";
}

TEST_F(OrderTrackerTest, MaxQueriesPerTickThrottles) {
    policy_.max_queries_per_tick = 2;
    g_mock_query_result = QueryResult{};  // Inconclusive, so nothing gets untracked mid-scan
    char coid[32];
    for (int i = 0; i < 5; ++i) {
        std::snprintf(coid, sizeof(coid), "HY-%d", i);
        auto rec = make_ambiguous_record(coid);
        ASSERT_TRUE(tracker_.track(InFlightHandle{static_cast<std::size_t>(i), 1}, rec, test::reconcile_at_ms(0)));
    }

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    EXPECT_EQ(g_mock_query_call_count, 2) << "must stop at the per-tick budget, not query all 5";
    EXPECT_EQ(tracker_.count(), 5u) << "none resolved (Inconclusive), all remain tracked";
}

// --- ToReconcileRing ingestion ---

TEST_F(OrderTrackerTest, IngressIsDrainedIntoTracker) {
    auto rec = make_ambiguous_record("HY-A");
    ASSERT_TRUE(inbound_.try_push(ReconcileIngress{InFlightHandle{2, 9}, rec}));

    g_mock_query_result = QueryResult{};  // Inconclusive; just verify it got tracked at all
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    EXPECT_EQ(tracker_.count(), 1u);
    EXPECT_EQ(g_mock_query_call_count, 1) << "the ingested record must actually be polled";
}

// --- drain_reconcile_events: audit + conditional release, thread-boundary contract ---

namespace {

class DrainEventsTest : public ::testing::Test {
protected:
    InFlightRegistry in_flight_;
    AuditRingSink audit_;
    ReconcileEventRing events_{};
};

}  // namespace

TEST_F(DrainEventsTest, ExchangeFinalReleasesSlotAndAudits) {
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());
    ASSERT_TRUE(in_flight_.is_in_flight("HY-A"));

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Filled;
    ev.exchange_order_id = 777;
    ASSERT_TRUE(events_.try_push(ev));

    drain_reconcile_events(in_flight_, &audit_, events_, 2000);

    EXPECT_FALSE(in_flight_.is_in_flight("HY-A")) << "exchange-final must release the slot";
    ASSERT_NE(audit_.count(), 0u);
    EXPECT_EQ(audit_.last()->event_type, AuditEventType::OrderReconciled);
    EXPECT_EQ(audit_.last()->exchange_order_id, 777);
}

TEST_F(DrainEventsTest, EscalatedAuditsButDoesNotRelease) {
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::EscalatedToOperator;
    ASSERT_TRUE(events_.try_push(ev));

    drain_reconcile_events(in_flight_, &audit_, events_, 2000);

    EXPECT_TRUE(in_flight_.is_in_flight("HY-A")) << "escalated orders may still be live; must not release";
    ASSERT_NE(audit_.count(), 0u);
    EXPECT_EQ(audit_.last()->event_type, AuditEventType::OrderEscalated);
}

TEST_F(DrainEventsTest, StillLiveDiscoveryAuditsButDoesNotRelease) {
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Accepted;
    ASSERT_TRUE(events_.try_push(ev));

    drain_reconcile_events(in_flight_, &audit_, events_, 2000);

    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"))
        << "Accepted is not exchange-final -- the order may still be resting";
    EXPECT_EQ(audit_.last()->event_type, AuditEventType::OrderReconciled);
}

TEST_F(DrainEventsTest, StaleHandleAfterSlotReuseDoesNotReleaseWrongOrder) {
    auto stale = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(stale.valid());
    in_flight_.mark_resolved("HY-A");
    auto fresh = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(fresh.valid());

    ReconcileEvent ev{};
    ev.handle = stale;  // deliberately the OLD handle
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Filled;
    ASSERT_TRUE(events_.try_push(ev));

    drain_reconcile_events(in_flight_, &audit_, events_, 2000);

    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"))
        << "a stale reconcile event must not release the CURRENT occupant's slot";
}

TEST_F(DrainEventsTest, NullAuditSinkIsToleratedNotCrashed) {
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());
    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Rejected;
    ASSERT_TRUE(events_.try_push(ev));

    drain_reconcile_events(in_flight_, /*audit=*/nullptr, events_, 2000);

    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
}

// TODO 1A.3 follow-up: regression test for a real, pre-existing bug found
// while adding these fields -- drain_reconcile_events() is the ONLY place
// OrderReconciled/OrderEscalated AuditRecords are ever emitted, and it never
// assigned ar.symbol_id (or, before this batch, ar.side) at all. Every such
// AuditRecord's symbol_id had been the struct's default (0) since this
// function landed, unlike orchestrate_submit()'s own AuditRecord
// constructions, which do assign ctx.symbol_id.
TEST_F(DrainEventsTest, SymbolIdAndSideCarriedIntoAuditRecord) {
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Filled;
    ev.symbol_id = 9;
    ev.side = OrderSide::Sell;
    ASSERT_TRUE(events_.try_push(ev));

    drain_reconcile_events(in_flight_, &audit_, events_, 2000);

    ASSERT_NE(audit_.count(), 0u);
    EXPECT_EQ(audit_.last()->symbol_id, 9u);
    EXPECT_EQ(audit_.last()->side, OrderSide::Sell);
}

// --- PositionTruth fold-in ---

TEST_F(DrainEventsTest, PositionTruthFoldsPositiveFillDelta) {
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Filled;
    ev.symbol_id = 3;
    ev.side = OrderSide::Buy;
    ev.fill_delta_qty_ticks = 25;
    ASSERT_TRUE(events_.try_push(ev));

    PositionTruth truth;
    drain_reconcile_events(in_flight_, &audit_, events_, 2000, &truth);

    EXPECT_EQ(truth.net_qty_ticks(3), 25);
}

TEST_F(DrainEventsTest, PositionTruthIgnoresNonPositiveFillDelta) {
    // A state transition with no fill growth (e.g. Accepted -> Cancelled)
    // must not touch PositionTruth at all.
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Cancelled;
    ev.symbol_id = 3;
    ev.fill_delta_qty_ticks = 0;
    ASSERT_TRUE(events_.try_push(ev));

    PositionTruth truth;
    drain_reconcile_events(in_flight_, &audit_, events_, 2000, &truth);

    EXPECT_EQ(truth.net_qty_ticks(3), 0);
    EXPECT_EQ(truth.tracked_symbol_count(), 0u);
}

TEST_F(DrainEventsTest, NullPositionTruthIsToleratedNotCrashed) {
    // Trailing-default-parameter backward compatibility -- every existing
    // call site (this file's own earlier tests, live_submit_orchestrator.hpp
    // callers that predate this batch) omits the argument entirely and must
    // keep behaving exactly as before.
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Filled;
    ev.fill_delta_qty_ticks = 10;
    ASSERT_TRUE(events_.try_push(ev));

    drain_reconcile_events(in_flight_, &audit_, events_, 2000);  // no position_truth argument

    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
}

// --- OrderFillContext fold-in: the cross-mechanism double-count fix (TODO 1A.4 batch 2) ---

// THE key regression test for this batch's own core structural claim: without a shared
// baseline, an REST-observed cumulative fill and a previously-WS-observed partial fill of the
// SAME order would double-count. Pre-seeds OrderFillContext's baseline to 30 (simulating "WS
// already credited 30 via its own consume_delta() call, elsewhere"), then pushes a
// ReconcileEvent computed by poll_once()'s own WS-unaware private baseline as
// {filled_qty_ticks=100, fill_delta_qty_ticks=100} (poll_once() has no way to know WS already
// saw 30 of this). Asserts PositionTruth receives only +70 (100 shared-baseline-relative, minus
// the 30 already applied), not +100 -- proving the fix actually blocks the double-count, not
// just "reads correctly in isolation" the way order_fill_context.hpp's own unit tests already
// do for the primitive alone.
TEST_F(DrainEventsTest, FillContextPreventsCrossMechanismDoubleCount) {
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    OrderFillContext fill_context;
    ASSERT_TRUE(fill_context.track("HY-A", /*symbol_id=*/3, OrderSide::Buy, 0, 0, 0));
    ASSERT_EQ(fill_context.consume_delta("HY-A", 30), 30);  // simulates a prior WS credit

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Filled;
    ev.symbol_id = 3;
    ev.side = OrderSide::Buy;
    ev.filled_qty_ticks = 100;       // OrderTracker's own view: cumulative fill is now 100
    ev.fill_delta_qty_ticks = 100;   // OrderTracker's own (WS-unaware) private baseline was 0
    ASSERT_TRUE(events_.try_push(ev));

    PositionTruth truth;
    drain_reconcile_events(in_flight_, &audit_, events_, 2000, &truth, &fill_context);

    EXPECT_EQ(truth.net_qty_ticks(3), 70) << "must apply only the shared-baseline-relative "
                                              "delta (100-30=70), not the raw 100";
}

TEST_F(DrainEventsTest, FillContextRemovedOnExchangeFinalSymmetricWithInFlightRegistry) {
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    OrderFillContext fill_context;
    ASSERT_TRUE(fill_context.track("HY-A", 3, OrderSide::Buy, 0, 0, 0));
    ASSERT_EQ(fill_context.count(), 1u);

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Filled;  // exchange-final
    ev.filled_qty_ticks = 50;
    ASSERT_TRUE(events_.try_push(ev));

    drain_reconcile_events(in_flight_, &audit_, events_, 2000, /*position_truth=*/nullptr,
                            &fill_context);

    // The two tables' lifecycles must stay symmetric -- both released together, matching
    // InFlightRegistry's own resolve call in the same branch.
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
    EXPECT_EQ(fill_context.count(), in_flight_.count());
    EXPECT_EQ(fill_context.find("HY-A"), nullptr);
}

TEST_F(DrainEventsTest, FillContextNotRemovedWhenNotExchangeFinal) {
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    OrderFillContext fill_context;
    ASSERT_TRUE(fill_context.track("HY-A", 3, OrderSide::Buy, 0, 0, 0));

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::PartialFill;  // still live, not exchange-final
    ev.symbol_id = 3;
    ev.side = OrderSide::Buy;
    ev.filled_qty_ticks = 40;
    ASSERT_TRUE(events_.try_push(ev));

    PositionTruth truth;
    drain_reconcile_events(in_flight_, &audit_, events_, 2000, &truth, &fill_context);

    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"));
    EXPECT_NE(fill_context.find("HY-A"), nullptr) << "still-live orders keep their fill baseline";
    EXPECT_EQ(truth.net_qty_ticks(3), 40);
}

TEST_F(DrainEventsTest, NullFillContextIsUnchangedFromNarrowerSlice) {
    // Trailing-default-parameter backward compatibility, same discipline as
    // NullPositionTruthIsToleratedNotCrashed above -- every call site that predates this batch
    // (including this file's own earlier PositionTruth-only tests) omits the argument and must
    // keep using ev.fill_delta_qty_ticks directly, byte-identical to before.
    auto handle = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(handle.valid());

    ReconcileEvent ev{};
    ev.handle = handle;
    std::strncpy(ev.coid.id, "HY-A", kClientOrderIdLen);
    ev.resulting_state = OrderState::Filled;
    ev.symbol_id = 3;
    ev.side = OrderSide::Buy;
    ev.filled_qty_ticks = 100;
    ev.fill_delta_qty_ticks = 25;  // deliberately NOT equal to filled_qty_ticks
    ASSERT_TRUE(events_.try_push(ev));

    PositionTruth truth;
    drain_reconcile_events(in_flight_, &audit_, events_, 2000, &truth);  // no fill_context

    EXPECT_EQ(truth.net_qty_ticks(3), 25) << "must use fill_delta_qty_ticks directly, unchanged";
}

// --- Backpressure: a full outbound ring must not lose a resolution ---

TEST_F(OrderTrackerTest, FullOutboundRingKeepsOrderTrackedForRetry) {
    // Fill the ring completely with unrelated events so the real push must fail.
    for (std::size_t i = 0; i < outbound_.capacity(); ++i) {
        ReconcileEvent filler{};
        ASSERT_TRUE(outbound_.try_push(filler));
    }

    auto rec = make_ambiguous_record("HY-A", 100);
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, rec, test::reconcile_at_ms(1000)));
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Filled, 1, 100, 5000};

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(1000));

    EXPECT_EQ(tracker_.count(), 1u)
        << "publish failed (ring full) -- the resolution must not be lost, order stays tracked";
}

// --- poll_once: ReconcileEvent::prior_state (SAFE-03 slice 1) ---
//
// The durable publisher decides from prior_state whether a resolution needs an Ambiguous frame in front of it
// (see ReconcileDurablePublisher), so the reconcile loop must report the state it STARTED the poll from --
// not the one it ended in, and not a default.

TEST(ReconcileEventPriorState, ADefaultEventSaysNothingAboutItsPriorState) {
    const ReconcileEvent ev{};
    EXPECT_EQ(ev.prior_state, OrderState::Intent) << "Intent = not provided";
}

TEST_F(OrderTrackerTest, EventsCarryTheStateThePollStartedFrom) {
    struct Case {
        const char* name;
        OrderRecord record;
        OrderState found;
        OrderState expected_prior;
    };
    const Case cases[] = {
        {"Ambiguous -> Filled", make_ambiguous_record("HY-A", 100), OrderState::Filled, OrderState::Ambiguous},
        {"Ambiguous -> Cancelled", make_ambiguous_record("HY-A", 100), OrderState::Cancelled, OrderState::Ambiguous},
        {"Ambiguous -> Accepted", make_ambiguous_record("HY-A", 100), OrderState::Accepted, OrderState::Ambiguous},
        {"Accepted -> Filled", make_live_record("HY-A", OrderState::Accepted), OrderState::Filled,
         OrderState::Accepted},
        {"Accepted -> PartialFill", make_live_record("HY-A", OrderState::Accepted), OrderState::PartialFill,
         OrderState::Accepted},
        {"PartialFill -> Cancelled", make_live_record("HY-A", OrderState::PartialFill), OrderState::Cancelled,
         OrderState::PartialFill},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        OrderTracker tracker;
        ToReconcileRing inbound;
        ReconcileEventRing outbound;
        ASSERT_TRUE(tracker.track(InFlightHandle{0, 1}, c.record, test::reconcile_at_ms(0)));
        const std::int64_t filled = c.found == OrderState::Filled ? c.record.intended_qty_ticks
                                    : c.found == OrderState::PartialFill ? 40 : 0;
        g_mock_query_result = QueryResult{QueryOutcome::Found, c.found, 555, filled, filled > 0 ? 5000 : 0};

        poll_once(tracker, inbound, outbound, query_port_, policy_, test::reconcile_at_ms(1000));

        ReconcileEvent ev{};
        ASSERT_TRUE(outbound.try_pop(ev));
        EXPECT_EQ(ev.resulting_state, c.found);
        EXPECT_EQ(ev.prior_state, c.expected_prior);
    }
}

TEST_F(OrderTrackerTest, AnEscalationEventSaysItsOrderWasAmbiguous) {
    auto rec = make_ambiguous_record("HY-ESC");
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 5}, rec, test::reconcile_at_ms(0)));

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(policy_.quarantine.hard_cap_ms));

    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    ASSERT_EQ(ev.resulting_state, OrderState::EscalatedToOperator);
    EXPECT_EQ(ev.prior_state, OrderState::Ambiguous);
}

// ================================================================================================
// SAFE-03 slice 1 (audit P1-002): drain_reconcile_events() publishes durable-first
//
//   authoritative remote state -> durable ACK -> audit ring / PositionTruth -> in-flight slot release
//
// The fake sink records, INSIDE each append call, what memory looked like -- the ordering is the thing
// under test, so it has to be observed at the moment of the ACK, not inferred from the end state.
// ================================================================================================

namespace {

struct DurableProbe {
    std::vector<int> fail_calls;  // 1-based numbers of the append calls that answer Failed
    bool fail_all{false};
    int calls{0};
    std::vector<AuditRecord> frames;  // the acknowledged frames, in order
    struct Seen {
        bool slot_held;
        std::size_t audit_count;
        std::int64_t net_qty;
    };
    std::vector<Seen> seen;  // memory as seen from inside each append call (acknowledged or not)
    const InFlightRegistry* in_flight{nullptr};
    const AuditRingSink* audit{nullptr};
    const PositionTruth* truth{nullptr};
};

AuditAppendResult probe_append(void* user_data, const AuditRecord& rec, std::int64_t) noexcept {
    auto* p = static_cast<DurableProbe*>(user_data);
    ++p->calls;
    p->seen.push_back(DurableProbe::Seen{p->in_flight->is_in_flight(rec.client_order_id), p->audit->count(),
                                         p->truth->net_qty_ticks(rec.symbol_id)});
    AuditAppendResult r{};  // Failed by default
    const bool fail = p->fail_all || std::find(p->fail_calls.begin(), p->fail_calls.end(), p->calls) !=
                                         p->fail_calls.end();
    if (fail) return r;
    p->frames.push_back(rec);
    r.status = AuditAppendResult::Status::Acked;
    r.sequence = static_cast<std::uint64_t>(p->frames.size());
    return r;
}

class DrainDurableTest : public ::testing::Test {
protected:
    InFlightRegistry in_flight_;
    AuditRingSink audit_;
    ReconcileEventRing events_{};
    PositionTruth truth_;
    OrderFillContext fill_context_;
    DurableProbe probe_;
    ReconcileDurablePublisher publisher_;

    void SetUp() override {
        probe_.in_flight = &in_flight_;
        probe_.audit = &audit_;
        probe_.truth = &truth_;
        EXPECT_TRUE(publisher_.set_port(DurableOrderAuditPort{&probe_append, nullptr, &probe_}));
    }

    // Registers `coid` as in flight (and in the fill table) exactly as orchestrate_submit() does.
    InFlightHandle admit(const char* coid, std::uint32_t symbol_id = 3, OrderSide side = OrderSide::Buy) {
        const InFlightHandle h = in_flight_.register_submit_handle(coid);
        EXPECT_TRUE(h.valid());
        EXPECT_TRUE(fill_context_.track(coid, symbol_id, side, 0, 0, 0));
        return h;
    }

    void push(const char* coid, InFlightHandle h, OrderState result, OrderState prior, std::int64_t filled = 0,
              std::uint32_t symbol_id = 3, OrderSide side = OrderSide::Buy, std::int64_t exchange_order_id = 555,
              std::int64_t avg_price = 0) {
        ReconcileEvent ev{};
        ev.handle = h;
        std::snprintf(ev.coid.id, sizeof(ev.coid.id), "%s", coid);
        ev.resulting_state = result;
        ev.prior_state = prior;
        ev.symbol_id = symbol_id;
        ev.side = side;
        ev.exchange_order_id = exchange_order_id;
        ev.filled_qty_ticks = filled;
        ev.fill_delta_qty_ticks = filled;
        ev.avg_fill_price_ticks = avg_price;
        // M4: the publisher plans against the order's DurableShadow. These tests model the single-writer world, where the log holds exactly the state the
        // event says the order was in -- and an Ambiguous order may also be a last frame of Submitting, which is what shadow_of_recovered() keeps.
        (void)fill_context_.seed_shadow(coid, shadow_of_recovered(prior, 0));
        EXPECT_TRUE(events_.try_push(ev));
    }

    void drain(std::int64_t now_ms = 2000) {
        drain_reconcile_events(in_flight_, &audit_, events_, now_ms, &truth_, &fill_context_, &publisher_);
    }
};

}  // namespace

TEST_F(DrainDurableTest, TheDurableAckComesBeforeEveryMemoryEffect) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, /*filled=*/100);

    drain();

    ASSERT_EQ(probe_.seen.size(), 1u);
    EXPECT_TRUE(probe_.seen[0].slot_held) << "the slot must still be held when the sink is asked";
    EXPECT_EQ(probe_.seen[0].audit_count, 0u) << "the audit ring must not know the resolution yet";
    EXPECT_EQ(probe_.seen[0].net_qty, 0) << "PositionTruth must not have moved yet";
    // ...and once the ACK is in, all of it happens.
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
    EXPECT_EQ(audit_.count(), 1u);
    EXPECT_EQ(truth_.net_qty_ticks(3), 100);
    EXPECT_EQ(fill_context_.find("HY-A"), nullptr);
    EXPECT_FALSE(publisher_.blocked());
    EXPECT_EQ(publisher_.acked_frames(), 1u);
    EXPECT_EQ(publisher_.failed_appends(), 0u);
}

TEST_F(DrainDurableTest, AnUnacknowledgedAppendPublishesNothingAndTheNextDrainRetriesTheSameResolution) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, /*filled=*/100);
    probe_.fail_calls = {1};

    drain();

    EXPECT_TRUE(in_flight_.is_in_flight("HY-A")) << "no durable record -> the slot stays held";
    EXPECT_EQ(truth_.net_qty_ticks(3), 0) << "no durable record -> PositionTruth does not move";
    EXPECT_EQ(audit_.count(), 0u) << "no durable record -> nothing in the audit ring either";
    EXPECT_NE(fill_context_.find("HY-A"), nullptr) << "the fill baseline lives as long as the slot";
    EXPECT_TRUE(publisher_.blocked());
    EXPECT_EQ(publisher_.failed_appends(), 1u);
    EXPECT_EQ(publisher_.acked_frames(), 0u);
    EXPECT_EQ(publisher_.pending().coid.view(), std::string_view("HY-A"));
    ReconcileEvent leftover{};
    EXPECT_FALSE(events_.try_pop(leftover)) << "it moved into the publisher: neither lost nor still queued";

    drain();  // the sink answers this time

    EXPECT_FALSE(publisher_.blocked());
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
    EXPECT_EQ(audit_.count(), 1u) << "published exactly once";
    EXPECT_EQ(truth_.net_qty_ticks(3), 100)
        << "applied exactly once: the failed attempt must not have consumed the fill delta";
    EXPECT_EQ(probe_.frames.size(), 1u);
    EXPECT_EQ(publisher_.acked_frames(), 1u);
    EXPECT_EQ(publisher_.failed_appends(), 1u);
    EXPECT_EQ(fill_context_.find("HY-A"), nullptr);
}

TEST_F(DrainDurableTest, AResolutionThatStaysUnacknowledgedKeepsBeingRetriedAndNeverPublishesAlone) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, 100);
    probe_.fail_all = true;

    for (int i = 0; i < 5; ++i) drain();

    EXPECT_EQ(probe_.calls, 5) << "every drain asks the sink again";
    EXPECT_EQ(publisher_.failed_appends(), 5u);
    EXPECT_TRUE(publisher_.blocked());
    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"));
    EXPECT_EQ(audit_.count(), 0u);
    EXPECT_EQ(truth_.net_qty_ticks(3), 0);
}

TEST_F(DrainDurableTest, ResolutionsKeepTheOrderTheyWereDiscoveredInAcrossAFailure) {
    const InFlightHandle ha = admit("HY-A");
    const InFlightHandle hb = admit("HY-B");
    push("HY-A", ha, OrderState::Filled, OrderState::Accepted, 100);
    push("HY-B", hb, OrderState::Cancelled, OrderState::Accepted);
    probe_.fail_calls = {1};

    drain();

    EXPECT_EQ(probe_.calls, 1) << "the sink is not asked about B while A is unacknowledged";
    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"));
    EXPECT_TRUE(in_flight_.is_in_flight("HY-B")) << "B waits in the ring behind A, untouched";
    EXPECT_EQ(audit_.count(), 0u);

    drain();

    ASSERT_EQ(probe_.frames.size(), 2u);
    EXPECT_STREQ(probe_.frames[0].client_order_id, "HY-A");
    EXPECT_STREQ(probe_.frames[1].client_order_id, "HY-B");
    ASSERT_EQ(audit_.count(), 2u);
    EXPECT_STREQ(audit_.at(0)->client_order_id, "HY-A");
    EXPECT_STREQ(audit_.at(1)->client_order_id, "HY-B");
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
    EXPECT_FALSE(in_flight_.is_in_flight("HY-B"));
}

TEST_F(DrainDurableTest, LiveAndEscalatedResolutionsAreMadeDurableToo) {
    struct Case {
        const char* coid;
        OrderState state;
        AuditEventType event;
        std::int64_t filled;
        std::size_t frames;  // new durable frames: an escalation of an Ambiguous order brings its Ambiguous re-record
    };
    const Case cases[] = {
        {"HY-ACC", OrderState::Accepted, AuditEventType::OrderReconciled, 0, 1},
        {"HY-PART", OrderState::PartialFill, AuditEventType::OrderReconciled, 40, 1},
        {"HY-ESC", OrderState::EscalatedToOperator, AuditEventType::OrderEscalated, 0, 2},
    };
    std::size_t expected_frames = 0;
    for (const Case& c : cases) {
        SCOPED_TRACE(c.coid);
        const InFlightHandle h = admit(c.coid);
        push(c.coid, h, c.state, OrderState::Ambiguous, c.filled);

        drain();

        expected_frames += c.frames;
        ASSERT_EQ(probe_.frames.size(), expected_frames);
        EXPECT_EQ(probe_.frames.back().resulting_state, c.state);
        EXPECT_EQ(probe_.frames.back().event_type, c.event);
        EXPECT_EQ(probe_.frames.back().filled_qty_ticks, c.filled);
        EXPECT_TRUE(in_flight_.is_in_flight(c.coid)) << "not exchange-final: the slot is still held";
    }
    EXPECT_EQ(truth_.net_qty_ticks(3), 40) << "the partial fill reached PositionTruth, after its ACK";
}

TEST_F(DrainDurableTest, CancelRequestedFillProgressIsDurableBeforeDeltaAndFinalRelease) {
    const InFlightHandle h = admit("HY-CANCEL");
    push("HY-CANCEL", h, OrderState::CancelRequested, OrderState::CancelRequested, /*filled=*/60);
    ASSERT_TRUE(fill_context_.seed_shadow("HY-CANCEL", DurableShadow{OrderState::CancelRequested, false, 40}));
    ASSERT_EQ(fill_context_.consume_delta("HY-CANCEL", 40), 40);  // 40 was already published before this test's new report
    truth_.apply_fill(3, OrderSide::Buy, 40);

    drain();

    ASSERT_EQ(probe_.frames.size(), 1u);
    EXPECT_EQ(probe_.frames[0].resulting_state, OrderState::CancelRequested);
    EXPECT_EQ(probe_.frames[0].filled_qty_ticks, 60);
    EXPECT_EQ(probe_.seen[0].net_qty, 40) << "the new 20 is not visible before its durable ACK";
    EXPECT_EQ(truth_.net_qty_ticks(3), 60);
    EXPECT_TRUE(in_flight_.is_in_flight("HY-CANCEL")) << "PENDING_CANCEL still holds every resource";

    push("HY-CANCEL", h, OrderState::Cancelled, OrderState::CancelRequested, /*filled=*/60);
    ASSERT_TRUE(fill_context_.seed_shadow("HY-CANCEL", DurableShadow{OrderState::CancelRequested, false, 60}));
    drain();

    ASSERT_EQ(probe_.frames.size(), 2u);
    EXPECT_EQ(probe_.frames[1].resulting_state, OrderState::Cancelled);
    EXPECT_EQ(probe_.frames[1].filled_qty_ticks, 60);
    EXPECT_EQ(truth_.net_qty_ticks(3), 60) << "the final snapshot repeats cumulative 60, so adds zero";
    EXPECT_FALSE(in_flight_.is_in_flight("HY-CANCEL"));
}

TEST_F(DrainDurableTest, TheDurableFrameAndTheAuditRingRecordCarryTheSameResolution) {
    const InFlightHandle h = admit("HY-A", /*symbol_id=*/9, OrderSide::Sell);
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, /*filled=*/100, /*symbol_id=*/9, OrderSide::Sell,
         /*exchange_order_id=*/777, /*avg_price=*/5000);

    drain(/*now_ms=*/4242);

    ASSERT_EQ(probe_.frames.size(), 1u);
    ASSERT_EQ(audit_.count(), 1u);
    const AuditRecord& durable = probe_.frames[0];
    const AuditRecord& ring = *audit_.at(0);
    EXPECT_EQ(durable.event_type, AuditEventType::OrderReconciled);
    EXPECT_EQ(durable.resulting_state, OrderState::Filled);
    EXPECT_EQ(durable.filled_qty_ticks, 100);
    EXPECT_EQ(durable.avg_fill_price_ticks, 5000);
    EXPECT_EQ(durable.exchange_order_id, 777);
    EXPECT_EQ(durable.symbol_id, 9u);
    EXPECT_EQ(durable.side, OrderSide::Sell);
    EXPECT_EQ(durable.timestamp_ms, 4242);
    EXPECT_STREQ(durable.client_order_id, "HY-A");
    EXPECT_EQ(ring.event_type, durable.event_type);
    EXPECT_EQ(ring.resulting_state, durable.resulting_state);
    EXPECT_EQ(ring.filled_qty_ticks, durable.filled_qty_ticks);
    EXPECT_EQ(ring.avg_fill_price_ticks, durable.avg_fill_price_ticks);
    EXPECT_EQ(ring.exchange_order_id, durable.exchange_order_id);
    EXPECT_EQ(ring.symbol_id, durable.symbol_id);
    EXPECT_EQ(ring.side, durable.side);
    EXPECT_EQ(ring.timestamp_ms, durable.timestamp_ms);
    EXPECT_STREQ(ring.client_order_id, durable.client_order_id);
}

TEST_F(DrainDurableTest, AnAmbiguousOrderResolvedToAStateSubmittingCannotReachGetsAnAmbiguousFrameFirst) {
    // After a restart the log may still say Submitting for an order the reconcile loop already knows as Ambiguous
    // (the recovery scan remaps it to an Ambiguous checkpoint in memory only). From Submitting, Cancelled / Expired / CancelRequested /
    // EscalatedToOperator are illegal transitions -- a frame saying so would make the next recovery scan Corrupt.
    int n = 0;
    for (OrderState result : {OrderState::Cancelled, OrderState::Expired, OrderState::CancelRequested,
                              OrderState::EscalatedToOperator}) {
        SCOPED_TRACE(order_state_name(result));
        char coid[32];
        std::snprintf(coid, sizeof(coid), "HY-%d", n++);
        const std::size_t frames_before = probe_.frames.size();
        const std::size_t audit_before = audit_.count();
        const InFlightHandle h = admit(coid);
        push(coid, h, result, OrderState::Ambiguous);

        drain();

        ASSERT_EQ(probe_.frames.size(), frames_before + 2);
        const AuditRecord& remap = probe_.frames[frames_before];
        const AuditRecord& resolution = probe_.frames[frames_before + 1];
        EXPECT_EQ(remap.event_type, AuditEventType::OrderAmbiguous);
        EXPECT_EQ(remap.resulting_state, OrderState::Ambiguous);
        EXPECT_EQ(remap.filled_qty_ticks, 0);
        EXPECT_EQ(remap.exchange_order_id, 0);
        EXPECT_STREQ(remap.client_order_id, coid);
        EXPECT_EQ(resolution.resulting_state, result);
        EXPECT_STREQ(resolution.client_order_id, coid);
        EXPECT_EQ(audit_.count(), audit_before + 1) << "the in-memory ring gets the resolution, not the remap";
    }
}

TEST_F(DrainDurableTest, ARetryAfterTheRemapFrameWasAcknowledgedDoesNotWriteItASecondTime) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Cancelled, OrderState::Ambiguous);
    probe_.fail_calls = {2};  // call 1 = the remap frame (acknowledged), call 2 = the resolution (not)

    drain();

    ASSERT_EQ(probe_.frames.size(), 1u);
    EXPECT_EQ(probe_.frames[0].event_type, AuditEventType::OrderAmbiguous);
    EXPECT_TRUE(publisher_.blocked());
    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"));
    EXPECT_EQ(audit_.count(), 0u);

    drain();

    ASSERT_EQ(probe_.frames.size(), 2u) << "remap once, resolution once";
    EXPECT_EQ(probe_.frames[0].event_type, AuditEventType::OrderAmbiguous);
    EXPECT_EQ(probe_.frames[1].event_type, AuditEventType::OrderReconciled);
    EXPECT_EQ(probe_.frames[1].resulting_state, OrderState::Cancelled);
    EXPECT_EQ(publisher_.acked_frames(), 2u);
    EXPECT_EQ(publisher_.failed_appends(), 1u);
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
}

TEST_F(DrainDurableTest, NoAmbiguousFrameWhereTheResolutionIsLegalFromSubmittingOrTheOrderWasLive) {
    // An Ambiguous frame in front of a LIVE order's resolution would itself be illegal (Accepted -> Ambiguous),
    // and in front of a resolution Submitting can reach it is simply noise.
    struct Case {
        OrderState prior;
        OrderState result;
    };
    const Case cases[] = {
        {OrderState::Ambiguous, OrderState::Accepted},    {OrderState::Ambiguous, OrderState::PartialFill},
        {OrderState::Ambiguous, OrderState::Filled},      {OrderState::Ambiguous, OrderState::Rejected},
        {OrderState::Accepted, OrderState::PartialFill},  {OrderState::Accepted, OrderState::Filled},
        {OrderState::Accepted, OrderState::Cancelled},    {OrderState::Accepted, OrderState::Expired},
        {OrderState::Accepted, OrderState::CancelRequested},
        {OrderState::PartialFill, OrderState::Filled},    {OrderState::PartialFill, OrderState::Cancelled},
        {OrderState::PartialFill, OrderState::Expired},   {OrderState::PartialFill, OrderState::CancelRequested},
        {OrderState::CancelRequested, OrderState::Accepted},
        {OrderState::CancelRequested, OrderState::PartialFill},
        {OrderState::CancelRequested, OrderState::Filled},
        {OrderState::CancelRequested, OrderState::Cancelled},
        {OrderState::CancelRequested, OrderState::Expired},
        {OrderState::Intent, OrderState::Cancelled},  // "prior not provided"
    };
    int n = 0;
    for (const Case& c : cases) {
        SCOPED_TRACE(std::string(order_state_name(c.prior)) + " -> " + order_state_name(c.result));
        char coid[32];
        std::snprintf(coid, sizeof(coid), "HY-%d", n++);
        const std::size_t before = probe_.frames.size();
        const InFlightHandle h = admit(coid);
        push(coid, h, c.result, c.prior);
        // "Prior not provided" is the prior_state path's own case (SAFE-03 slice 1): an order the fill table does not hold. With a shadow of Intent the
        // order would not be unknown but contradictory -- nothing of it was ever acknowledged, so there is nothing to follow.
        if (c.prior == OrderState::Intent) fill_context_.remove(coid);

        drain();

        ASSERT_EQ(probe_.frames.size(), before + 1) << "exactly one frame";
        EXPECT_EQ(probe_.frames.back().resulting_state, c.result);
        EXPECT_NE(probe_.frames.back().event_type, AuditEventType::OrderAmbiguous);
    }
}

TEST_F(DrainDurableTest, AnUnwiredPortNeverAcknowledgesAndPublishesNothing) {
    ReconcileDurablePublisher unwired;  // default: no port injected
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, 100);

    drain_reconcile_events(in_flight_, &audit_, events_, 2000, &truth_, &fill_context_, &unwired);

    EXPECT_TRUE(unwired.blocked());
    EXPECT_EQ(unwired.failed_appends(), 1u);
    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"));
    EXPECT_EQ(audit_.count(), 0u);
    EXPECT_EQ(truth_.net_qty_ticks(3), 0);
}

TEST_F(DrainDurableTest, ADrainWithNothingQueuedAsksTheSinkNothing) {
    drain();
    drain();
    EXPECT_EQ(probe_.calls, 0);
    EXPECT_FALSE(publisher_.blocked());
    EXPECT_EQ(publisher_.acked_frames(), 0u);
    EXPECT_EQ(publisher_.failed_appends(), 0u);
}

// --- Private-stream migration M4: the publisher plans against the order's DurableShadow, not against the reconcile thread's prior_state ----------------
//
// A second writer (the user-data publisher) can have moved the log past what the reconcile thread knows. Every test below sets the shadow AFTER push() --
// push() seeds it from the event's own prior_state, the single-writer world these fixtures model.

TEST_F(DrainDurableTest, AResolutionTheLogAlreadyHoldsWritesNoFrameButStillReleasesTheFinalOrder) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, /*filled=*/100);
    ASSERT_TRUE(fill_context_.seed_shadow("HY-A", DurableShadow{OrderState::Filled, false, 100}));  // the stream already delivered it, durably

    drain();

    EXPECT_EQ(probe_.calls, 0) << "the log says this already: nothing to write";
    EXPECT_EQ(publisher_.stale_skipped(), 1u);
    EXPECT_EQ(publisher_.refused(), 0u);
    EXPECT_EQ(publisher_.acked_frames(), 0u);
    EXPECT_FALSE(publisher_.blocked());
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A")) << "the resolution is still applied: a final order releases its slot";
    EXPECT_EQ(fill_context_.find("HY-A"), nullptr);
    EXPECT_EQ(audit_.count(), 1u) << "and still reaches the audit ring";
    EXPECT_EQ(truth_.net_qty_ticks(3), 100) << "memory catches up with what the log holds";
}

TEST_F(DrainDurableTest, AResolutionOlderThanWhatTheLogHoldsIsSkippedAndAFinalOrderIsNotReleasedByIt) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::PartialFill, OrderState::Accepted, /*filled=*/40);  // a REST answer from before the stream's FILLED
    ASSERT_TRUE(fill_context_.seed_shadow("HY-A", DurableShadow{OrderState::Filled, false, 100}));

    drain();

    EXPECT_EQ(probe_.calls, 0) << "a PartialFill after a Filled would make the whole log Corrupt";
    EXPECT_EQ(publisher_.stale_skipped(), 1u);
    EXPECT_TRUE(in_flight_.is_in_flight("HY-A")) << "PartialFill is not final: the later answer that says Filled releases it";
    EXPECT_NE(fill_context_.find("HY-A"), nullptr);
}

TEST_F(DrainDurableTest, AResolutionThatContradictsTheLogIsRefusedWithoutAFrameAndStillApplied) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Cancelled, OrderState::Accepted, /*filled=*/0);
    ASSERT_TRUE(fill_context_.seed_shadow("HY-A", DurableShadow{OrderState::Filled, false, 100}));  // both final, and different

    drain();

    EXPECT_EQ(probe_.calls, 0) << "no legal frame exists: nothing is written, so the log stays replayable";
    EXPECT_EQ(publisher_.refused(), 1u);
    EXPECT_EQ(publisher_.stale_skipped(), 0u);
    EXPECT_FALSE(publisher_.blocked()) << "a refusal is not a retry";
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A")) << "applied all the same: the exchange stays the truth and the slot is not leaked";
    EXPECT_EQ(audit_.count(), 1u);
}

TEST_F(DrainDurableTest, ThePlanFollowsTheShadowNotThePriorState) {
    // The reconcile thread still knows the order as Ambiguous; the stream has since moved the log to Accepted. Ambiguous after Accepted is illegal, and
    // the prior_state rule would write exactly that. Cancelled from Accepted is legal as it stands.
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Cancelled, OrderState::Ambiguous, /*filled=*/0);
    ASSERT_TRUE(fill_context_.seed_shadow("HY-A", DurableShadow{OrderState::Accepted, false, 0}));

    drain();

    ASSERT_EQ(probe_.frames.size(), 1u) << "no Ambiguous re-record";
    EXPECT_EQ(probe_.frames[0].resulting_state, OrderState::Cancelled);
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
}

TEST_F(DrainDurableTest, AnExactAmbiguousShadowNeedsNoRemapFrame) {
    // The orchestrator recorded the timeout itself, so the log is known to say Ambiguous: the re-record the prior_state rule would add is redundant.
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Cancelled, OrderState::Ambiguous, /*filled=*/0);
    ASSERT_TRUE(fill_context_.seed_shadow("HY-A", DurableShadow{OrderState::Ambiguous, false, 0}));

    drain();

    ASSERT_EQ(probe_.frames.size(), 1u);
    EXPECT_EQ(probe_.frames[0].resulting_state, OrderState::Cancelled);
}

TEST_F(DrainDurableTest, TheShadowMovesOnlyWithAnAcknowledgedFrameSoARetryPlansFromWhatTheLogHolds) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Cancelled, OrderState::Ambiguous, /*filled=*/0);  // maybe Submitting: Ambiguous first, then Cancelled
    probe_.fail_calls.push_back(2);  // the Ambiguous frame lands, the resolution does not

    drain();

    EXPECT_TRUE(publisher_.blocked());
    ASSERT_EQ(probe_.frames.size(), 1u);
    EXPECT_EQ(probe_.frames[0].resulting_state, OrderState::Ambiguous);
    const OrderFillContextEntry* e = fill_context_.find("HY-A");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->shadow.state, OrderState::Ambiguous) << "advanced for the frame that WAS acknowledged ...";
    EXPECT_FALSE(e->shadow.maybe_submitting) << "... which makes it exact";

    drain();

    ASSERT_EQ(probe_.frames.size(), 2u) << "the retry writes only the resolution: the Ambiguous frame is already in the log";
    EXPECT_EQ(probe_.frames[1].resulting_state, OrderState::Cancelled);
    EXPECT_FALSE(publisher_.blocked());
}

TEST_F(DrainDurableTest, AnAmbiguousReRecordThatIsNotAcknowledgedStopsTheResolutionBehindIt) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Cancelled, OrderState::Ambiguous, /*filled=*/0);  // maybe Submitting: the Ambiguous frame goes first
    probe_.fail_calls.push_back(1);

    drain();

    EXPECT_EQ(probe_.calls, 1) << "the resolution is not even tried: Submitting -> Cancelled written bare would make the whole log Corrupt";
    EXPECT_TRUE(publisher_.blocked());
    EXPECT_EQ(probe_.frames.size(), 0u);
    const OrderFillContextEntry* e = fill_context_.find("HY-A");
    ASSERT_NE(e, nullptr);
    EXPECT_TRUE(e->shadow.maybe_submitting) << "nothing was acknowledged: the doubt stays";
    EXPECT_TRUE(in_flight_.is_in_flight("HY-A"));

    drain();

    ASSERT_EQ(probe_.frames.size(), 2u);
    EXPECT_EQ(probe_.frames[0].resulting_state, OrderState::Ambiguous);
    EXPECT_EQ(probe_.frames[1].resulting_state, OrderState::Cancelled);
}

TEST_F(DrainDurableTest, TheAmbiguousReRecordCarriesTheFillTheShadowHolds) {
    // Not reachable from a log the orchestrator wrote (an Ambiguous order has no fill); the property keeps the frame legal whatever the log holds.
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Cancelled, OrderState::Ambiguous, /*filled=*/4);
    ASSERT_TRUE(fill_context_.seed_shadow("HY-A", DurableShadow{OrderState::Ambiguous, true, 4}));

    drain();

    ASSERT_EQ(probe_.frames.size(), 2u);
    EXPECT_EQ(probe_.frames[0].resulting_state, OrderState::Ambiguous);
    EXPECT_EQ(probe_.frames[0].filled_qty_ticks, 4);
    EXPECT_EQ(probe_.frames[1].resulting_state, OrderState::Cancelled);
}

TEST_F(DrainDurableTest, AFrameThatIsNotAcknowledgedLeavesTheShadowWhereItWas) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, /*filled=*/100);
    probe_.fail_all = true;

    drain();

    const OrderFillContextEntry* e = fill_context_.find("HY-A");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->shadow.state, OrderState::Accepted) << "a shadow ahead of the log makes the next planned frame illegal";
    EXPECT_EQ(e->shadow.filled_qty_ticks, 0);
}

TEST_F(DrainDurableTest, AnAcknowledgedResolutionMovesTheShadowToWhatItSaid) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::PartialFill, OrderState::Accepted, /*filled=*/40);

    drain();

    const OrderFillContextEntry* e = fill_context_.find("HY-A");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->shadow.state, OrderState::PartialFill);
    EXPECT_EQ(e->shadow.filled_qty_ticks, 40);
}

TEST_F(DrainDurableTest, AnOrderTheFillContextDoesNotHoldTakesThePriorStatePathAsBefore) {
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Cancelled, OrderState::Ambiguous, /*filled=*/0);
    fill_context_.remove("HY-A");  // no shadow to plan against

    drain();

    ASSERT_EQ(probe_.frames.size(), 2u) << "the Ambiguous re-record, then Cancelled: the rule SAFE-03 slice 1 wrote";
    EXPECT_EQ(probe_.frames[0].resulting_state, OrderState::Ambiguous);
    EXPECT_EQ(probe_.frames[1].resulting_state, OrderState::Cancelled);
    EXPECT_EQ(publisher_.stale_skipped(), 0u);
    EXPECT_EQ(publisher_.refused(), 0u);
}

TEST_F(DrainDurableTest, AFillPastTheQuantityTheOrderWasSentWithIsRefusedNotWritten) {
    const InFlightHandle h = in_flight_.register_submit_handle("HY-A");
    ASSERT_TRUE(h.valid());
    ASSERT_TRUE(fill_context_.track("HY-A", 3, OrderSide::Buy, 0, 0, 0, /*intended_qty_ticks=*/50));
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, /*filled=*/100);

    drain();

    EXPECT_EQ(probe_.calls, 0) << "the scan would take a Filled frame that overfills; this one is never written";
    EXPECT_EQ(publisher_.refused(), 1u);
}

TEST(ReconcileDurablePublisherSurface, TheOnePendingResolutionHasOneOwner) {
    EXPECT_FALSE(std::is_copy_constructible_v<ReconcileDurablePublisher>);
    EXPECT_FALSE(std::is_copy_assignable_v<ReconcileDurablePublisher>);
    EXPECT_FALSE(std::is_move_constructible_v<ReconcileDurablePublisher>);
    EXPECT_FALSE(std::is_move_assignable_v<ReconcileDurablePublisher>);
}

TEST_F(DrainDurableTest, AnIdlePublisherCanBePointedAtAnotherPortButABlockedOneCannot) {
    DurableProbe other;
    other.in_flight = &in_flight_;
    other.audit = &audit_;
    other.truth = &truth_;
    const DurableOrderAuditPort other_port{&probe_append, nullptr, &other};

    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, 100);
    probe_.fail_calls = {1};
    drain();  // pops the resolution; the first port does not acknowledge it
    ASSERT_TRUE(publisher_.blocked());

    EXPECT_FALSE(publisher_.set_port(other_port)) << "a pending resolution stays with the port it started on";
    drain();  // ...and goes through that port, not the other one
    EXPECT_EQ(probe_.frames.size(), 1u);
    EXPECT_EQ(other.calls, 0);

    EXPECT_TRUE(publisher_.set_port(other_port)) << "idle again: it may be rebound";
    const InFlightHandle h2 = admit("HY-B");
    push("HY-B", h2, OrderState::Filled, OrderState::Accepted, 100);
    drain();
    EXPECT_EQ(other.frames.size(), 1u);
    EXPECT_EQ(probe_.frames.size(), 1u);
}

TEST_F(DrainDurableTest, WithoutAPublisherTheDrainStillPublishesToMemoryOnly) {
    // The documented legacy shape (the two sink-less demos, tests of the memory half): no durable record.
    const InFlightHandle h = admit("HY-A");
    push("HY-A", h, OrderState::Filled, OrderState::Accepted, 100);

    drain_reconcile_events(in_flight_, &audit_, events_, 2000, &truth_, &fill_context_);

    EXPECT_EQ(probe_.calls, 0);
    EXPECT_FALSE(in_flight_.is_in_flight("HY-A"));
    EXPECT_EQ(audit_.count(), 1u);
    EXPECT_EQ(truth_.net_qty_ticks(3), 100);
}

// --- Task 1A.5: typed tracking & poll_once() inbound drop observability ---

TEST_F(OrderTrackerTest, TrackDetailedDistinguishesEmptyDuplicateAndCapacityExhausted) {
    const auto t0 = test::reconcile_at_ms(1000);
    EXPECT_EQ(tracker_.track_detailed(InFlightHandle{0, 1}, make_ambiguous_record(""), t0),
              OrderTrackStatus::EmptyClientOrderId);

    const auto first = make_ambiguous_record("HY-0");
    EXPECT_EQ(tracker_.track_detailed(InFlightHandle{0, 1}, first, t0), OrderTrackStatus::Tracked);
    EXPECT_EQ(tracker_.track_detailed(InFlightHandle{1, 1}, first, t0), OrderTrackStatus::DuplicateClientOrderId);

    char coid[32];
    for (std::size_t i = 1; i < OrderTracker::capacity(); ++i) {
        std::snprintf(coid, sizeof(coid), "HY-%zu", i);
        ASSERT_EQ(tracker_.track_detailed(InFlightHandle{i, 1}, make_ambiguous_record(coid), t0),
                  OrderTrackStatus::Tracked);
    }
    EXPECT_EQ(tracker_.track_detailed(InFlightHandle{99, 1}, make_ambiguous_record("HY-OVERFLOW"), t0),
              OrderTrackStatus::CapacityExhausted);
    EXPECT_EQ(tracker_.count(), OrderTracker::capacity());
}

TEST_F(OrderTrackerTest, PollOnceRecordsInboundDropsByReasonAndTracksUntrackedUnknownFate) {
    const auto t0 = test::reconcile_at_ms(1000);

    // 1. Empty COID via inbound ring -> recorded and counted as unknown fate.
    ASSERT_TRUE(inbound_.try_push(ReconcileIngress{InFlightHandle{0, 1}, make_ambiguous_record("")}));
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, t0);
    EXPECT_EQ(tracker_.ingress_stats().dropped_empty_coid, 1u);
    EXPECT_EQ(tracker_.ingress_stats().dropped_duplicate_coid, 0u);
    EXPECT_EQ(tracker_.ingress_stats().dropped_capacity_exhausted, 0u);
    EXPECT_EQ(tracker_.ingress_stats().dropped_total(), 1u);
    EXPECT_EQ(tracker_.ingress_stats().dropped_untracked_orders(), 1u);
    EXPECT_EQ(tracker_.ingress_stats().last_dropped_status, OrderTrackStatus::EmptyClientOrderId);
    EXPECT_TRUE(tracker_.ingress_stats().last_dropped_coid.empty());
    EXPECT_EQ(tracker_.count_unknown_fate(), 1u);

    // 2. Duplicate COID via inbound ring -> recorded for diagnostics, does NOT inflate count_unknown_fate().
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, make_ambiguous_record("HY-DUP"), t0));
    ASSERT_TRUE(inbound_.try_push(ReconcileIngress{InFlightHandle{1, 1}, make_ambiguous_record("HY-DUP")}));
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, t0);
    EXPECT_EQ(tracker_.ingress_stats().dropped_duplicate_coid, 1u);
    EXPECT_EQ(tracker_.ingress_stats().dropped_total(), 2u);
    EXPECT_EQ(tracker_.ingress_stats().dropped_untracked_orders(), 1u);
    EXPECT_EQ(tracker_.ingress_stats().last_dropped_status, OrderTrackStatus::DuplicateClientOrderId);
    EXPECT_EQ(tracker_.ingress_stats().last_dropped_coid.view(), "HY-DUP");
    EXPECT_EQ(tracker_.count_unknown_fate(), 1u);

    // 3. Capacity exhaustion via inbound ring -> recorded and increments count_unknown_fate().
    char coid[32];
    for (std::size_t i = 1; i < OrderTracker::capacity(); ++i) {
        std::snprintf(coid, sizeof(coid), "HY-FILL-%zu", i);
        ASSERT_TRUE(tracker_.track(InFlightHandle{i, 1}, make_ambiguous_record(coid), t0));
    }
    ASSERT_EQ(tracker_.count(), OrderTracker::capacity());
    ASSERT_TRUE(inbound_.try_push(ReconcileIngress{InFlightHandle{99, 1}, make_ambiguous_record("HY-CAP-DROP")}));
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, t0);
    EXPECT_EQ(tracker_.ingress_stats().dropped_capacity_exhausted, 1u);
    EXPECT_EQ(tracker_.ingress_stats().dropped_total(), 3u);
    EXPECT_EQ(tracker_.ingress_stats().dropped_untracked_orders(), 2u);
    EXPECT_EQ(tracker_.ingress_stats().last_dropped_status, OrderTrackStatus::CapacityExhausted);
    EXPECT_EQ(tracker_.ingress_stats().last_dropped_coid.view(), "HY-CAP-DROP");
    EXPECT_EQ(tracker_.count_unknown_fate(), 2u);

    // 4. note_inbound_dropped(Tracked, ...) is a no-op.
    ClientOrderId dummy{};
    std::snprintf(dummy.id, sizeof(dummy.id), "%s", "HY-OK");
    tracker_.note_inbound_dropped(OrderTrackStatus::Tracked, dummy);
    EXPECT_EQ(tracker_.ingress_stats().dropped_total(), 3u);
    EXPECT_EQ(tracker_.ingress_stats().last_dropped_coid.view(), "HY-CAP-DROP");
}

// --- CANCEL_UNKNOWN: a recorded cancel without an exchange-final answer (task 1A.7) ---

namespace {

OrderRecord make_pending_cancel_record(const char* coid) {
    OrderRecord rec = make_live_record(coid, OrderState::CancelRequested);
    std::snprintf(rec.pending_cancel.alias.id, sizeof(rec.pending_cancel.alias.id), "%s", "HY-CXL-ALIAS");
    std::snprintf(rec.pending_cancel.symbol, sizeof(rec.pending_cancel.symbol), "%s", "BTCUSDT");
    return rec;
}

std::size_t cancel_unknown_count(const OrderTracker& tracker) {
    std::size_t n = 0;
    tracker.for_each_cancel_unknown([&](const OrderRecord&) { ++n; });
    return n;
}

}  // namespace

TEST_F(OrderTrackerTest, PendingCancelOfAWorkingOrderBecomesUnknownAfterFiveSentQueriesAndFiveSeconds) {
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, make_pending_cancel_record("HY-C"), test::reconcile_at_ms(0)));
    // The exchange still reports the order as NEW: the DELETE did not take effect, as far as anyone can tell.
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Accepted, 555, 0, 0};

    for (std::int64_t t = 0; t <= 6000; t += policy_.live_poll_interval_ms) {
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(t));
    }
    EXPECT_EQ(g_mock_query_call_count, 4);
    EXPECT_EQ(cancel_unknown_count(tracker_), 0u) << "enough time, not yet enough queries";
    EXPECT_EQ(tracker_.count_unknown_fate(), 0u);

    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(8000));
    EXPECT_EQ(cancel_unknown_count(tracker_), 1u);
    EXPECT_EQ(tracker_.count_unknown_fate(), 1u);
    ReconcileEvent ev{};
    EXPECT_FALSE(outbound_.try_pop(ev)) << "no state is invented and nothing is escalated";
    ASSERT_TRUE(tracked_record(tracker_, "HY-C").has_value());
    EXPECT_EQ(tracked_record(tracker_, "HY-C")->state, OrderState::CancelRequested);

    // Still polled; a final answer (an operator cancelled it on the exchange) resolves and clears it.
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Cancelled, 555, 0, 0};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(10'000));
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::Cancelled);
    EXPECT_EQ(tracker_.count(), 0u);
    EXPECT_EQ(cancel_unknown_count(tracker_), 0u);
    EXPECT_EQ(tracker_.count_unknown_fate(), 0u);
}

TEST_F(OrderTrackerTest, PendingCancelTheExchangeNeverAnswersBecomesUnknownAtTheHardCap) {
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, make_pending_cancel_record("HY-C"), test::reconcile_at_ms(0)));
    g_mock_query_result = QueryResult::not_sent();
    for (std::int64_t t = 0; t < 15'000; t += policy_.live_poll_interval_ms) {
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(t));
    }
    EXPECT_EQ(cancel_unknown_count(tracker_), 0u) << "unsent queries do not count toward the five";
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(16'000));
    EXPECT_EQ(cancel_unknown_count(tracker_), 1u);
    EXPECT_EQ(tracker_.count(), 1u);
}

TEST_F(OrderTrackerTest, ExchangeReportedPendingCancelWithoutALocalCancelIsNeverCancelUnknown) {
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, make_live_record("HY-C", OrderState::CancelRequested),
                               test::reconcile_at_ms(0)));
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::CancelRequested, 555, 0, 0};
    for (std::int64_t t = 0; t <= 40'000; t += policy_.live_poll_interval_ms) {
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(t));
    }
    EXPECT_EQ(cancel_unknown_count(tracker_), 0u);
    EXPECT_EQ(tracker_.count_unknown_fate(), 0u);
}

TEST_F(OrderTrackerTest, AFillWhileTheCancelIsUnknownIsPublishedOnce) {
    ASSERT_TRUE(tracker_.track(InFlightHandle{0, 1}, make_pending_cancel_record("HY-C"), test::reconcile_at_ms(0)));
    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::Accepted, 555, 0, 0};
    for (std::int64_t t = 0; t <= 8000; t += policy_.live_poll_interval_ms) {
        poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(t));
    }
    ASSERT_EQ(cancel_unknown_count(tracker_), 1u);

    g_mock_query_result = QueryResult{QueryOutcome::Found, OrderState::PartialFill, 555, 40, 5000};
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(10'000));
    poll_once(tracker_, inbound_, outbound_, query_port_, policy_, test::reconcile_at_ms(12'000));
    ReconcileEvent ev{};
    ASSERT_TRUE(outbound_.try_pop(ev));
    EXPECT_EQ(ev.resulting_state, OrderState::CancelRequested);
    EXPECT_EQ(ev.fill_delta_qty_ticks, 40);
    EXPECT_FALSE(outbound_.try_pop(ev));
    EXPECT_EQ(cancel_unknown_count(tracker_), 1u) << "a partial fill does not answer the cancel";
}
