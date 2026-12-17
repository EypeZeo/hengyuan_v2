// C3 mutation sweep validation tests for order_tracker.hpp:
// kills every non-equivalent surviving mutant from the 200-mutant sweep
// (backoff boundaries, empty COID refusal, for_each_active_record, legal target
// sets, QueryResult numeric bounds, pending_cancel query handling, durable
// publisher failure/remap retry, and publish_planned intended_qty_ticks == 1).

#include <gtest/gtest.h>
#include <hengyuan/order_tracker.hpp>

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {

hy::OrderRecord make_order(std::string_view coid_str,
                           hy::OrderState state,
                           std::int64_t intended_qty = 100,
                           std::int64_t exchange_order_id = 500) {
    hy::OrderRecord rec{};
    rec.state = state;
    rec.symbol_id = 1;
    rec.side = hy::OrderSide::Buy;
    rec.intended_qty_ticks = intended_qty;
    rec.exchange_order_id = exchange_order_id;
    std::memset(rec.client_order_id.id, 0, sizeof(rec.client_order_id.id));
    if (!coid_str.empty()) {
        std::memcpy(rec.client_order_id.id, coid_str.data(), coid_str.size());
    }
    return rec;
}

struct ScriptedQuery {
    hy::QueryResult next{};
    int calls{0};

    static hy::QueryResult fn(const hy::OrderExpectation&, void* ud) {
        auto* self = static_cast<ScriptedQuery*>(ud);
        ++self->calls;
        return self->next;
    }

    hy::QueryPort port() noexcept { return hy::QueryPort{&ScriptedQuery::fn, this}; }
};

struct ScriptedDurableSink {
    std::vector<bool> results;
    std::size_t idx{0};
    std::vector<hy::AuditRecord> written;

    static hy::AuditAppendResult fn(void* ud, const hy::AuditRecord& rec, std::int64_t) noexcept {
        auto* self = static_cast<ScriptedDurableSink*>(ud);
        const bool ok = self->idx < self->results.size() ? self->results[self->idx++] : true;
        if (!ok) {
            return hy::AuditAppendResult{hy::AuditAppendResult::Status::Failed, 0};
        }
        self->written.push_back(rec);
        return hy::AuditAppendResult{hy::AuditAppendResult::Status::Acked,
                                     static_cast<std::uint64_t>(self->written.size())};
    }

    static bool fenced_fn(void*) noexcept { return false; }

    hy::DurableOrderAuditPort port() noexcept {
        return hy::DurableOrderAuditPort{&ScriptedDurableSink::fn, &ScriptedDurableSink::fenced_fn, this, nullptr};
    }
};

hy::ReconcilePollPolicy fast_policy() noexcept {
    hy::ReconcilePollPolicy p{};
    p.base_interval_ms = 10;
    p.max_interval_ms = 100;
    p.backoff_multiplier = 2;
    p.live_poll_interval_ms = 10;
    p.max_queries_per_tick = 16;
    return p;
}

TEST(OrderTrackerValidation, BackoffBoundaryValuesAndZeroMultiplier) {
    // Kills L194 int_plus (`base_interval_ms <= 1` would return max=100 instead of 1).
    hy::ReconcilePollPolicy p1{};
    p1.base_interval_ms = 1;
    p1.max_interval_ms = 100;
    p1.backoff_multiplier = 2;
    EXPECT_EQ(hy::reconcile_backoff_delay_ms(p1, 0), 1);

    // Kills L195 int_plus (`max_interval_ms > 1` would return 0 instead of 1).
    hy::ReconcilePollPolicy p2{};
    p2.base_interval_ms = 0;
    p2.max_interval_ms = 1;
    p2.backoff_multiplier = 2;
    EXPECT_EQ(hy::reconcile_backoff_delay_ms(p2, 0), 1);

    // Kills L200 int_plus (`backoff_multiplier == 1 ? 1 : ...` leaves multiplier=0 -> div-by-zero on attempt>=1).
    hy::ReconcilePollPolicy p3{};
    p3.base_interval_ms = 10;
    p3.max_interval_ms = 100;
    p3.backoff_multiplier = 0;
    EXPECT_EQ(hy::reconcile_backoff_delay_ms(p3, 1), 10);
}

TEST(OrderTrackerValidation, TrackRefusesEmptyCoidAndForEachActiveRecordVisitsOnlyActiveSlots) {
    hy::OrderTracker tracker;
    const auto empty_rec = make_order("", hy::OrderState::Ambiguous);
    // Kills L246 true_false (`if (coid.empty()) return true;`).
    EXPECT_FALSE(tracker.track(hy::InFlightHandle{}, empty_rec, hy::ReconcileTime{std::chrono::milliseconds{100}}));
    EXPECT_EQ(tracker.count(), 0u);

    const auto r1 = make_order("coid-a", hy::OrderState::Ambiguous);
    const auto r2 = make_order("coid-b", hy::OrderState::Accepted);
    ASSERT_TRUE(tracker.track(hy::InFlightHandle{0, 1}, r1, hy::ReconcileTime{std::chrono::milliseconds{100}}));
    ASSERT_TRUE(tracker.track(hy::InFlightHandle{1, 1}, r2, hy::ReconcileTime{std::chrono::milliseconds{100}}));

    // Kills L299 delete_guard & negate_condition in for_each_active_record().
    std::vector<std::string> seen;
    tracker.for_each_active_record([&](const hy::OrderRecord& rec) {
        seen.emplace_back(rec.client_order_id.view());
    });
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[0], "coid-a");
    EXPECT_EQ(seen[1], "coid-b");
}

TEST(OrderTrackerValidation, LegalTargetsRejectIllegalStatesAndAcceptCancelRequestedToExpired) {
    // Kills L458 eq_ne (`s != OrderState::CancelRequested` would accept Intent/EscalatedToOperator).
    EXPECT_FALSE(hy::detail::is_legal_ambiguous_target(hy::OrderState::Intent));
    EXPECT_FALSE(hy::detail::is_legal_ambiguous_target(hy::OrderState::EscalatedToOperator));
    EXPECT_TRUE(hy::detail::is_legal_ambiguous_target(hy::OrderState::CancelRequested));

    // Kills L509 eq_ne (`to != OrderState::Expired` would accept Rejected/Ambiguous from CancelRequested).
    EXPECT_FALSE(hy::detail::is_legal_query_target(hy::OrderState::CancelRequested, hy::OrderState::Rejected));
    EXPECT_FALSE(hy::detail::is_legal_query_target(hy::OrderState::CancelRequested, hy::OrderState::Ambiguous));
    EXPECT_TRUE(hy::detail::is_legal_query_target(hy::OrderState::CancelRequested, hy::OrderState::Expired));
}

TEST(OrderTrackerValidation, QueryResultNumericBoundsRejectNegativePriceInconsistentPriceAndNegativeOrderId) {
    const auto rec = make_order("coid-num", hy::OrderState::Ambiguous, /*intended_qty=*/100, /*exchange_order_id=*/0);

    // Kills L532 true_false (`avg_fill_price_ticks < 0`).
    hy::QueryResult neg_price{};
    neg_price.outcome = hy::QueryOutcome::Found;
    neg_price.confirmed_state = hy::OrderState::PartialFill;
    neg_price.exchange_order_id = 10;
    neg_price.filled_qty_ticks = 50;
    neg_price.avg_fill_price_ticks = -1;
    EXPECT_FALSE(hy::detail::is_valid_query_result(neg_price, rec));

    // Kills L533 delete_guard & true_false (`filled_qty_ticks == 0 && avg_fill_price_ticks != 0`).
    hy::QueryResult price_without_fill{};
    price_without_fill.outcome = hy::QueryOutcome::Found;
    price_without_fill.confirmed_state = hy::OrderState::Accepted;
    price_without_fill.exchange_order_id = 10;
    price_without_fill.filled_qty_ticks = 0;
    price_without_fill.avg_fill_price_ticks = 100;
    EXPECT_FALSE(hy::detail::is_valid_query_result(price_without_fill, rec));

    // Kills L534 delete_guard (`exchange_order_id < 0`).
    hy::QueryResult neg_id{};
    neg_id.outcome = hy::QueryOutcome::Found;
    neg_id.confirmed_state = hy::OrderState::Accepted;
    neg_id.exchange_order_id = -1;
    EXPECT_FALSE(hy::detail::is_valid_query_result(neg_id, rec));

    // Kills L534 relational (`<= 0`) & int_plus (`< 1`): exchange_order_id == 0 is valid (e.g. Rejected).
    hy::QueryResult zero_id{};
    zero_id.outcome = hy::QueryOutcome::Found;
    zero_id.confirmed_state = hy::OrderState::Rejected;
    zero_id.exchange_order_id = 0;
    EXPECT_TRUE(hy::detail::is_valid_query_result(zero_id, rec));
}

TEST(OrderTrackerValidation, PendingCancelQueryMismatchIsInconclusiveAndWorkingStatesRewriteToCancelRequested) {
    const auto policy = fast_policy();
    const hy::ReconcileTime t0{std::chrono::milliseconds{1'000}};

    // Case 1: pending_cancel present + Found with wrong exchange_order_id -> treated as Inconclusive (kills L774 delete_guard & eq_ne).
    {
        hy::OrderTracker tracker;
        hy::ToReconcileRing in;
        hy::ReconcileEventRing out;
        auto rec = make_order("pc-mismatch", hy::OrderState::Accepted, 100, /*exchange_order_id=*/777);
        std::memcpy(rec.pending_cancel.alias.id, "cancel-1", 9);
        ASSERT_TRUE(tracker.track(hy::InFlightHandle{0, 1}, rec, t0));

        ScriptedQuery q{};
        q.next.outcome = hy::QueryOutcome::Found;
        q.next.confirmed_state = hy::OrderState::Filled;
        q.next.exchange_order_id = 888;  // mismatch!
        q.next.filled_qty_ticks = 100;
        q.next.avg_fill_price_ticks = 500;

        hy::poll_once(tracker, in, out, q.port(), policy, t0);
        hy::ReconcileEvent ev{};
        EXPECT_FALSE(out.try_pop(ev));
        EXPECT_EQ(tracker.count(), 1u);
    }

    // Case 2: pending_cancel present + Found Accepted with matching id -> rewritten to CancelRequested (kills L777 delete_guard/negate/eq_ne).
    {
        hy::OrderTracker tracker;
        hy::ToReconcileRing in;
        hy::ReconcileEventRing out;
        auto rec = make_order("pc-acc", hy::OrderState::Accepted, 100, /*exchange_order_id=*/777);
        std::memcpy(rec.pending_cancel.alias.id, "cancel-1", 9);
        ASSERT_TRUE(tracker.track(hy::InFlightHandle{0, 1}, rec, t0));

        ScriptedQuery q{};
        q.next.outcome = hy::QueryOutcome::Found;
        q.next.confirmed_state = hy::OrderState::Accepted;
        q.next.exchange_order_id = 777;

        hy::poll_once(tracker, in, out, q.port(), policy, t0);
        hy::ReconcileEvent ev{};
        ASSERT_TRUE(out.try_pop(ev));
        EXPECT_EQ(ev.resulting_state, hy::OrderState::CancelRequested);
    }

    // Case 3: pending_cancel present + Found PartialFill with matching id -> rewritten to CancelRequested (kills L778 eq_ne).
    {
        hy::OrderTracker tracker;
        hy::ToReconcileRing in;
        hy::ReconcileEventRing out;
        auto rec = make_order("pc-pf", hy::OrderState::Accepted, 100, /*exchange_order_id=*/777);
        std::memcpy(rec.pending_cancel.alias.id, "cancel-1", 9);
        ASSERT_TRUE(tracker.track(hy::InFlightHandle{0, 1}, rec, t0));

        ScriptedQuery q{};
        q.next.outcome = hy::QueryOutcome::Found;
        q.next.confirmed_state = hy::OrderState::PartialFill;
        q.next.exchange_order_id = 777;
        q.next.filled_qty_ticks = 40;
        q.next.avg_fill_price_ticks = 500;

        hy::poll_once(tracker, in, out, q.port(), policy, t0);
        hy::ReconcileEvent ev{};
        ASSERT_TRUE(out.try_pop(ev));
        EXPECT_EQ(ev.resulting_state, hy::OrderState::CancelRequested);
        EXPECT_EQ(ev.filled_qty_ticks, 40);
    }

    // Case 4: pending_cancel present + Found Filled with matching id -> remains Filled (kills L777 negate_condition).
    {
        hy::OrderTracker tracker;
        hy::ToReconcileRing in;
        hy::ReconcileEventRing out;
        auto rec = make_order("pc-fill", hy::OrderState::Accepted, 100, /*exchange_order_id=*/777);
        std::memcpy(rec.pending_cancel.alias.id, "cancel-1", 9);
        ASSERT_TRUE(tracker.track(hy::InFlightHandle{0, 1}, rec, t0));

        ScriptedQuery q{};
        q.next.outcome = hy::QueryOutcome::Found;
        q.next.confirmed_state = hy::OrderState::Filled;
        q.next.exchange_order_id = 777;
        q.next.filled_qty_ticks = 100;
        q.next.avg_fill_price_ticks = 500;

        hy::poll_once(tracker, in, out, q.port(), policy, t0);
        hy::ReconcileEvent ev{};
        ASSERT_TRUE(out.try_pop(ev));
        EXPECT_EQ(ev.resulting_state, hy::OrderState::Filled);
        EXPECT_EQ(tracker.count(), 0u);
    }

    // Case 5: pending_cancel present + Inconclusive -> stays tracked without mismatch side-effects (kills L774 eq_ne).
    {
        hy::OrderTracker tracker;
        hy::ToReconcileRing in;
        hy::ReconcileEventRing out;
        auto rec = make_order("pc-inc", hy::OrderState::Accepted, 100, /*exchange_order_id=*/777);
        std::memcpy(rec.pending_cancel.alias.id, "cancel-1", 9);
        ASSERT_TRUE(tracker.track(hy::InFlightHandle{0, 1}, rec, t0));

        ScriptedQuery q{};
        q.next.outcome = hy::QueryOutcome::Inconclusive;
        q.next.confirmed_state = hy::OrderState::Accepted;
        q.next.exchange_order_id = 777;

        hy::poll_once(tracker, in, out, q.port(), policy, t0);
        hy::ReconcileEvent ev{};
        EXPECT_FALSE(out.try_pop(ev));
        EXPECT_EQ(tracker.count(), 1u);
    }
}

TEST(OrderTrackerValidation, DurablePublisherRemapFailureAndNoDuplicateRemapOnRetry) {
    // Build a resolution that requires an Ambiguous remap frame (prior=Ambiguous -> resulting=Cancelled,
    // which is not directly reachable from Submitting).
    hy::ReconcileEvent remap_ev{};
    remap_ev.kind = hy::ReconcileEventKind::Resolution;
    std::memcpy(remap_ev.coid.id, "remap-1", 8);
    remap_ev.prior_state = hy::OrderState::Ambiguous;
    remap_ev.resulting_state = hy::OrderState::Cancelled;
    remap_ev.filled_qty_ticks = 0;
    remap_ev.exchange_order_id = 900;
    ASSERT_TRUE(hy::detail::needs_ambiguous_remap_frame(remap_ev));

    // Subcase A: remap append fails -> next_acked returns false, stays blocked (kills L980 true_false).
    {
        hy::ReconcileEventRing ring;
        ASSERT_TRUE(ring.try_push(remap_ev));
        ScriptedDurableSink sink{};
        sink.results = {false};
        hy::ReconcileDurablePublisher pub(sink.port());

        hy::ReconcileEvent out_ev{};
        hy::AuditRecord out_ar{};
        EXPECT_FALSE(pub.next_acked(ring, 1'000, out_ev, out_ar));
        EXPECT_TRUE(pub.blocked());
        EXPECT_EQ(pub.acked_frames(), 0u);
        EXPECT_EQ(pub.failed_appends(), 1u);
    }

    // Subcase B: remap succeeds, resolution fails, then retry succeeds -> remap written ONLY ONCE (kills L981 & L984 true_false).
    {
        hy::ReconcileEventRing ring;
        ASSERT_TRUE(ring.try_push(remap_ev));
        ScriptedDurableSink sink{};
        sink.results = {true, false, true};
        hy::ReconcileDurablePublisher pub(sink.port());

        hy::ReconcileEvent out_ev{};
        hy::AuditRecord out_ar{};
        EXPECT_FALSE(pub.next_acked(ring, 1'000, out_ev, out_ar));
        EXPECT_TRUE(pub.blocked());
        EXPECT_EQ(pub.acked_frames(), 1u);
        EXPECT_EQ(pub.failed_appends(), 1u);

        EXPECT_TRUE(pub.next_acked(ring, 1'001, out_ev, out_ar));
        EXPECT_FALSE(pub.blocked());
        EXPECT_EQ(pub.acked_frames(), 2u);  // remap once + resolution once, NOT 3!
        ASSERT_EQ(sink.written.size(), 2u);
        EXPECT_EQ(sink.written[0].resulting_state, hy::OrderState::Ambiguous);
        EXPECT_EQ(sink.written[1].resulting_state, hy::OrderState::Cancelled);
    }
}

TEST(OrderTrackerValidation, PublishPlannedEnforcesIntendedQtyBoundOfOne) {
    // Kills L1012 int_plus (`intended_qty_ticks > 1` would treat bound=1 as INT64_MAX and accept filled_qty=2).
    hy::OrderFillContext shadows;
    ASSERT_TRUE(shadows.track("bound-1", /*symbol_id=*/1, hy::OrderSide::Buy, 2, 5, 8, /*intended_qty_ticks=*/1));
    shadows.durable_acked("bound-1", hy::OrderState::Ambiguous, 0);

    hy::ReconcileEvent ev{};
    ev.kind = hy::ReconcileEventKind::Resolution;
    std::memcpy(ev.coid.id, "bound-1", 8);
    ev.prior_state = hy::OrderState::Ambiguous;
    ev.resulting_state = hy::OrderState::Filled;
    ev.filled_qty_ticks = 2;  // exceeds intended_qty_ticks == 1!
    ev.exchange_order_id = 42;

    hy::ReconcileEventRing ring;
    ASSERT_TRUE(ring.try_push(ev));

    ScriptedDurableSink sink{};
    hy::ReconcileDurablePublisher pub(sink.port());
    hy::ReconcileEvent out_ev{};
    hy::AuditRecord out_ar{};
    EXPECT_TRUE(pub.next_acked(ring, 2'000, out_ev, out_ar, &shadows));
    EXPECT_EQ(pub.refused(), 1u);
    EXPECT_EQ(pub.acked_frames(), 0u);
}

}  // namespace
