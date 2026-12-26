// SPDX-License-Identifier: proprietary
// order_tracker.hpp — reconcile/poll loop: drives Ambiguous orders toward a
// discovered terminal (or still-live) state, and is the first real consumer of
// order_lifecycle.hpp's is_exchange_final()/determine_reconcile_action().
//
// Governance: L1 (orchestration logic, no network, no secret). The actual
// GET /api/v3/order call is injected via QueryPort, mirroring
// live_submit_orchestrator.hpp's SubmitPort exactly: mock in tests today, a
// real Binance REST client is separate, not-yet-built work.
//
// WHY THIS FILE EXISTS: orchestrate_submit() returns an OrderRecord BY VALUE.
// Nothing in native/ retained a table of outstanding Ambiguous orders, so even
// though determine_reconcile_action() has existed since early rounds, nothing
// ever had a record to call it on. InFlightRegistry tracks bare COID+active,
// not enough state to reconcile against. This is that missing table, plus the
// loop that walks it.
//
// CLOSES THE InFlightRegistry 64-SLOT EXHAUSTION (docs/SPEC_INVARIANTS.md's
// "容量 / 生命周期" entry): drain_reconcile_events() calls
// InFlightRegistry::mark_resolved_handle() the instant is_exchange_final()
// first becomes true for a tracked order, whether that happens via a direct
// POST response (live_submit_orchestrator.hpp, unchanged) or via this file's
// reconciliation path — the same predicate, the same release call, one
// authoritative decision point.
//
// THREAD OWNERSHIP (load-bearing, not a convention comment):
//   - OrderTracker is owned EXCLUSIVELY by whichever thread calls poll_once().
//     No other thread may touch it.
//   - InFlightRegistry and AuditRingSink remain owned EXCLUSIVELY by whichever
//     thread calls orchestrate_submit() (unchanged from before this file).
//   - The ONLY communication between the two is the pair of SpscRing<T,N>
//     queues below — the same decoupling pattern spsc_ring.hpp's own header
//     comment describes for hot_thread.hpp/binance_ws_session.hpp, applied
//     here instead of atomics so neither structure pays cross-thread
//     synchronization cost on its own (genuinely hot, for InFlightRegistry)
//     access path.
//   - poll_once() therefore NEVER calls InFlightRegistry::mark_resolved*() or
//     AuditRingSink::append() directly — both would be a second writer racing
//     the owning thread's own writes. drain_reconcile_events() is the only
//     place either is called on the reconcile path.
//   - The durable audit sink is single-writer too, and it belongs to the hot/submit thread: a
//     reconcile resolution is made durable by drain_reconcile_events() through that thread's
//     ReconcileDurablePublisher, never by poll_once() (SAFE-03 slice 1).
//   - The barrier sweep (private-stream migration M3b, barrier_sweep.hpp) adds NO new shared state to
//     this contract: its request arrives on a small SpscRing that poll_once() consumes, and its answer
//     leaves as a marker IN the ReconcileEventRing below, behind every resolution the sweep produced.

#pragma once

#include <hengyuan/audit_trail.hpp>
#include <hengyuan/barrier_sweep.hpp>
#include <hengyuan/durable_order_audit_port.hpp>
#include <hengyuan/order_fill_context.hpp>
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/position_truth.hpp>
#include <hengyuan/spsc_ring.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <type_traits>

namespace hy {

using ReconcileTime = std::chrono::time_point<std::chrono::steady_clock, std::chrono::milliseconds>;

[[nodiscard]] inline ReconcileTime reconcile_steady_now() noexcept {
    return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now());
}

// Wall clock in milliseconds since the Unix epoch, for poll_once()'s `wall_now_ms` (R-10).
// system_clock on purpose: the second clock earns its keep by still counting through a host
// suspend (which stops the monotonic clock) -- and by being able to step, which can only
// bring the quarantine forward, never postpone it (see UnknownQuarantinePolicy).
inline std::int64_t reconcile_wall_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// --- Reconciliation query result ---

enum class QueryOutcome : std::uint8_t {
    Found = 0,         // query positively identified the order's current state
    Inconclusive = 1,  // network/schema/timeout/validation uncertainty -- NOT
                       // "not found"; never treated as evidence of anything
    // R-10: the request never left this process -- the local rate-limit reservation was refused,
    // the signing clock was not fresh, credentials or parameters were missing, no query port was
    // wired. It is no evidence about the order, exactly like Inconclusive, but it is NOT one of the
    // "actually sent" queries the quarantine criterion counts: poll_once() does not add it to
    // OrderRecord::query_attempts (the time it burns still counts, through the hard cap).
    NotSent = 2,
};

struct QueryResult {
    QueryOutcome outcome{QueryOutcome::Inconclusive};
    // Valid only when outcome == Found. poll_once() independently validates
    // this against the legal Ambiguous-transition target set and against
    // rec.intended_qty_ticks before trusting it -- never assume an injected
    // QueryFn (mock today, network-backed later) returns something sane.
    OrderState confirmed_state{OrderState::Ambiguous};
    std::int64_t exchange_order_id{0};
    std::int64_t filled_qty_ticks{0};
    std::int64_t avg_fill_price_ticks{0};
    // L4 §6.3/§7.3: NEW fields, appended LAST -- existing 5-positional-arg
    // aggregate inits (test_order_tracker.cpp, test_reconcile_concurrency.cpp)
    // depend on trailing-only placement to keep compiling. binance_private_rest.hpp's
    // query_order() does not populate these: it reads Retry-After itself and keeps
    // the wait in RestRateLimitFreeze (rest_rate_limit_freeze.hpp), so while the
    // freeze is on every query is NotSent and poll_once() needs no deadline of its
    // own. ABI reserved for the UTC deadline of §7.3.1's durable freeze.
    bool retry_after_present{false};
    std::int64_t retry_after_deadline_ms{0};

    // The result of a query that never left this process (QueryOutcome::NotSent). A static
    // factory, not a field, so aggregate initialization of QueryResult is untouched.
    static QueryResult not_sent() noexcept {
        QueryResult r{};
        r.outcome = QueryOutcome::NotSent;
        return r;
    }
};

// --- QueryPort: same injection pattern and signature style as SubmitPort ---
// (live_submit_orchestrator.hpp) -- a null fn folds into an outcome rather than a
// dedicated error value, matching SubmitPort::call()'s own precedent; since nothing
// can have been sent through a port that is not wired, that outcome is NotSent (R-10).
// A real network implementation lives in binance_private_rest.hpp's
// query_order_adapter() (L4 §6).
//
// QueryFn takes an OrderExpectation, not a bare client_order_id: a real
// query_order() must both build a fully-specified signed GET request (symbol,
// not just the COID) AND validate the response's side/type/price/qty/
// timeInForce against what was actually submitted (L4 §6.1.2) -- a bare COID
// carries neither. expected.rules_snapshot_at_submit.symbol is the sole
// source of truth for which symbol to query, matching L4 §6.1.2's "carry the
// snapshot, don't re-derive" pattern.
struct QueryPort {
    using QueryFn = QueryResult(*)(const OrderExpectation& expected, void* user_data);

    QueryFn fn{nullptr};
    void* user_data{nullptr};

    QueryResult call(const OrderExpectation& expected) const noexcept {
        if (!fn) return QueryResult::not_sent();
        return fn(expected, user_data);
    }

    bool is_valid() const noexcept { return fn != nullptr; }
};

// --- Poll cadence / backoff policy ---
//
// Numbers are deliberately NOT hardcoded constants: SUBMITPORT spec §5 says
// reconciliation is "a single attempt per scheduled task invocation" but does
// not pin an exact cadence or backoff curve, and L4 §6.2's scheduling section
// has not had the same full-depth read Gate 8/9 got. Revisit the defaults
// below once it has; until then this is a caller-supplied policy, not spec.
struct ReconcilePollPolicy {
    std::int64_t base_interval_ms{200};
    std::uint32_t backoff_multiplier{4};      // attempt N waits base*multiplier^N
    std::int64_t max_interval_ms{5000};       // saturating cap, see backoff_delay_ms()
    std::uint32_t max_queries_per_tick{16};   // throttle: don't fire all 64 at once

    // Cadence for orders that are working on the exchange (Accepted/PartialFill/
    // CancelRequested), as opposed to Ambiguous ones. Deliberately flat rather than the
    // exponential backoff above: backoff exists to stop hammering an endpoint over an
    // *uncertainty* that is expected to resolve quickly, while a resting order is a
    // normal steady state that may last hours -- backing off toward max_interval_ms
    // and staying there is the right shape for it, and a flat interval says so
    // directly instead of arriving there by accident.
    std::int64_t live_poll_interval_ms{2000};

    // R-10: when an Ambiguous order stops being retried and goes to the operator (see
    // UnknownQuarantinePolicy in order_lifecycle.hpp). Defaults are the Owner's 2026-09-29 numbers:
    // 5 sent queries AND 5000 ms, or a 15000 ms absolute cap.
    UnknownQuarantinePolicy quarantine{};

    // M3b (barrier_sweep.hpp): while a sweep is running, an order that has no definite answer under it yet is asked again after AT MOST this long
    // (and never slower than its normal cadence above). An order whose last query predates the sweep, or that was never queried, is asked at once:
    // that earlier answer is exactly what the sweep exists to replace. The per-tick budget max_queries_per_tick still applies to a sweep.
    std::int64_t sweep_retry_interval_ms{500};
};

// base * multiplier^attempt, saturating at max_interval_ms and never
// overflowing/wrapping past it. Config is expected to satisfy base>0,
// multiplier>=1, max>=base; degenerate configs fail closed to max_interval_ms
// (never to 0 / immediate retry -- an unrepresentable backoff must delay, not
// skip, the next attempt).
inline std::int64_t reconcile_backoff_delay_ms(const ReconcilePollPolicy& policy,
                                                std::uint8_t attempt) noexcept {
    if (policy.base_interval_ms <= 0 || policy.max_interval_ms <= 0) {
        return policy.max_interval_ms > 0 ? policy.max_interval_ms : 0;
    }
    std::int64_t interval = policy.base_interval_ms;
    if (interval > policy.max_interval_ms) return policy.max_interval_ms;
    const std::int64_t multiplier =
        policy.backoff_multiplier == 0 ? 1 : static_cast<std::int64_t>(policy.backoff_multiplier);
    for (std::uint8_t i = 0; i < attempt; ++i) {
        if (interval > policy.max_interval_ms / multiplier) {
            // Next multiply would exceed (or overflow toward) max_interval_ms --
            // saturate now instead of computing the product.
            return policy.max_interval_ms;
        }
        interval *= multiplier;
    }
    return interval > policy.max_interval_ms ? policy.max_interval_ms : interval;
}

// --- Tracked order table ---
//
// Owned exclusively by the reconcile thread (see file header). Linear scan
// over a fixed kMaxInFlight-sized array is deliberate, not an oversight: this
// runs on a coarse-interval background loop, not the hot path CLAUDE.md's
// five performance mandates are scoped to -- a few dozen nanoseconds of
// scanning, a handful of times per second, is not worth the complexity of a
// bitmask index kept in sync as a second source of truth.

enum class OrderTrackStatus : std::uint8_t {
    Tracked = 0,
    EmptyClientOrderId = 1,
    DuplicateClientOrderId = 2,
    CapacityExhausted = 3,
};

// Reconcile-thread-owned observability counters for inbound ReconcileIngress
// items that poll_once() could not admit into OrderTracker (Task 1A.5).
// All counters saturate at UINT32_MAX; zero heap allocation, noexcept.
struct OrderTrackerIngressStats {
    std::uint32_t dropped_empty_coid{0};
    std::uint32_t dropped_duplicate_coid{0};
    std::uint32_t dropped_capacity_exhausted{0};
    OrderTrackStatus last_dropped_status{OrderTrackStatus::Tracked};
    ClientOrderId last_dropped_coid{};

    [[nodiscard]] std::uint64_t dropped_total() const noexcept {
        return static_cast<std::uint64_t>(dropped_empty_coid) +
               static_cast<std::uint64_t>(dropped_duplicate_coid) +
               static_cast<std::uint64_t>(dropped_capacity_exhausted);
    }

    // Dropped inbound items representing orders that are NOT tracked in the
    // table (CapacityExhausted and EmptyClientOrderId). DuplicateClientOrderId
    // is excluded because an active slot for that COID is already tracked and
    // polled.
    [[nodiscard]] std::uint64_t dropped_untracked_orders() const noexcept {
        return static_cast<std::uint64_t>(dropped_empty_coid) +
               static_cast<std::uint64_t>(dropped_capacity_exhausted);
    }
};

// CANCEL_UNKNOWN (task 1A.7, blueprint 5.9.5): a cancel was made durable (pending_cancel present) and the exchange has not reported an
// exchange-final state. `overdue` is set once the same two-part criterion the Ambiguous quarantine uses is met (UnknownQuarantinePolicy:
// enough SENT queries AND enough time, or the hard cap). Unlike quarantine nothing is escalated or released: the order stays
// CancelRequested, keeps its slot and keeps being polled, and counts in count_unknown_fate() until an exchange-final answer untracks it.
// Reconcile-thread memory only -- no OrderState, no durable frame, so a restart starts the window again.
struct CancelUnknown {
    std::int64_t watched_since_mono_ms{0};
    std::uint8_t sent_queries{0};
    bool overdue{false};
};

class OrderTracker {
public:
    // Sentinel for "never polled yet" -- distinct from any real timestamp
    // (including 0, which callers may legitimately pass as now_ms) so a
    // freshly tracked order's first poll_once() call is never backoff-gated
    // against its own tracking time.
    static constexpr std::int64_t kNeverPolled = std::numeric_limits<std::int64_t>::min();

    // Typed tracking API distinguishing empty COID, duplicate COID, and
    // capacity exhaustion (mirrors InFlightRegistry::register_submit_detailed).
    //
    // R-10: an Ambiguous record is stamped here with the moment the reconcile loop first sees
    // it, on `now` (the monotonic clock this loop runs its backoff on) and `wall_now_ms` (the
    // wall clock; OrderRecord::kClockUnset when the caller has none). This is the single choke
    // point every Ambiguous record passes through, on the reconcile thread and in that thread's
    // own clock domain by construction, so the elapsed time the quarantine criterion compares is
    // always measured against readings of the same clocks (stamping on the hot thread would
    // trust its clock to share a domain with this loop's). The price is a lag: the stamp is
    // later than the moment the hot thread saw the timeout by however long the loop took to get
    // back to draining its ring -- one poll_once() iteration, which can include blocking
    // queries (up to max_queries_per_tick times the REST timeout in the worst case). The lag can
    // only postpone escalation, never advance it. An anchor already set on the record is kept.
    [[nodiscard]] OrderTrackStatus track_detailed(InFlightHandle handle, const OrderRecord& record, ReconcileTime now,
                                                  std::int64_t wall_now_ms = OrderRecord::kClockUnset) noexcept {
        auto coid = record.client_order_id.view();
        if (coid.empty()) return OrderTrackStatus::EmptyClientOrderId;
        if (find_index(coid) != kNotFound) return OrderTrackStatus::DuplicateClientOrderId;
        for (std::size_t i = 0; i < kMaxInFlight; ++i) {
            if (!slots_[i].active) {
                slots_[i].active = true;
                slots_[i].handle = handle;
                slots_[i].record = record;
                if (record.state == OrderState::Ambiguous) {
                    stamp_unknown_since(slots_[i].record, now.time_since_epoch().count(), wall_now_ms);
                }
                slots_[i].last_poll_ms = kNeverPolled;
                slots_[i].answered_epoch = 0;
                slots_[i].cancel = CancelUnknown{now.time_since_epoch().count(), 0, false};
                ++count_;
                return OrderTrackStatus::Tracked;
            }
        }
        return OrderTrackStatus::CapacityExhausted;  // capacity exhausted -> fail-closed
    }

    // Begin tracking a record for reconciliation. Returns false (fail-closed)
    // if the table is full or this coid is already tracked -- mirrors
    // InFlightRegistry::register_submit_handle()'s own contract deliberately.
    bool track(InFlightHandle handle, const OrderRecord& record, ReconcileTime now,
               std::int64_t wall_now_ms = OrderRecord::kClockUnset) noexcept {
        return track_detailed(handle, record, now, wall_now_ms) == OrderTrackStatus::Tracked;
    }

    void untrack(std::string_view coid) noexcept {
        auto idx = find_index(coid);
        if (idx != kNotFound) {
            slots_[idx] = Slot{};
            if (count_ > 0) --count_;
        }
    }

    std::size_t count() const noexcept { return count_; }
    static constexpr std::size_t capacity() noexcept { return kMaxInFlight; }

    // Per-slot state poll_once() needs to read/mutate. Deliberately NOT exposed
    // as a public accessor (no at()/raw pointer) -- see file header's thread-
    // ownership note. fn is invoked once per active slot, in slot-index order;
    // fn may call untrack() for the coid it was just given (poll_once() does,
    // on every resolution/escalation path) -- safe because untrack() only
    // clears the slot in place, it never moves or reindexes the others.
    template <typename Fn>
    void for_each_active(Fn&& fn) {
        for (std::size_t i = 0; i < kMaxInFlight; ++i) {
            if (slots_[i].active) {
                fn(slots_[i].handle, slots_[i].record, slots_[i].last_poll_ms);
                // fn may have untracked this exact slot (index i); slots_[i] is
                // now default-constructed/inactive in that case, which is fine
                // -- the loop simply moves on to i+1.
            }
        }
    }

    // Read-only walk over the tracked records, for a caller that only needs to look (LEDGER-01's order-side probe builds its expectations from them).
    // Same thread rule as the rest of the table: the thread that owns it, which in the preflight harness is the one loop that runs both halves.
    template <typename Fn>
    void for_each_active_record(Fn&& fn) const {
        for (std::size_t i = 0; i < kMaxInFlight; ++i) {
            if (slots_[i].active) fn(slots_[i].record);
        }
    }

    // Lets poll_once() record that a query was just attempted for a still-
    // tracked (not untracked) order, without exposing a general-purpose mutator.
    void note_polled(std::string_view coid, ReconcileTime now) noexcept {
        auto idx = find_index(coid);
        if (idx != kNotFound) slots_[idx].last_poll_ms = now.time_since_epoch().count();
    }

    // One query attempt for a pending cancel that did not get an exchange-final answer (see CancelUnknown). `sent` is false for a query that
    // never left the process: it does not count, but the time it burns still runs into the hard cap.
    void note_cancel_unanswered(std::string_view coid, bool sent, ReconcileTime now, const UnknownQuarantinePolicy& policy) noexcept {
        auto idx = find_index(coid);
        if (idx == kNotFound || slots_[idx].cancel.overdue) return;
        CancelUnknown& watch = slots_[idx].cancel;
        if (sent && watch.sent_queries < std::numeric_limits<std::uint8_t>::max()) ++watch.sent_queries;
        const std::int64_t elapsed = elapsed_since_ms(now.time_since_epoch().count(), watch.watched_since_mono_ms);
        watch.overdue = elapsed >= policy.hard_cap_ms ||
                        (watch.sent_queries >= policy.min_sent_queries && elapsed >= policy.min_elapsed_ms);
    }

    // The tracked orders whose cancel is overdue, for the operator: nothing resends their DELETE on its own. Owning thread only.
    template <typename Fn>
    void for_each_cancel_unknown(Fn&& fn) const {
        for (std::size_t i = 0; i < kMaxInFlight; ++i) {
            if (slots_[i].active && slots_[i].cancel.overdue) fn(slots_[i].record);
        }
    }

    // --- the barrier sweep's bookkeeping (M3b, barrier_sweep.hpp) ------------------------------------------------
    //
    // An order has been ANSWERED under sweep epoch E when a query after the sweep began identified its state and, if the state changed, the resolution
    // was handed to the hot thread. An answer is a fact about one epoch: a newer sweep starts with every order unanswered again.

    void note_answered(std::string_view coid, std::uint64_t epoch) noexcept {
        auto idx = find_index(coid);
        if (idx != kNotFound) slots_[idx].answered_epoch = epoch;
    }

    // 0 = never answered (or not tracked).
    std::uint64_t answered_epoch(std::string_view coid) const noexcept {
        auto idx = find_index(coid);
        return idx == kNotFound ? std::uint64_t{0} : slots_[idx].answered_epoch;
    }

    // Record an inbound ReconcileIngress item that track_detailed() could not
    // admit (Task 1A.5). CapacityExhausted and EmptyClientOrderId drops represent
    // orders whose fate this loop will never poll, so they stay in
    // count_unknown_fate() for the life of the process (matching note_escalated).
    void note_inbound_dropped(OrderTrackStatus status, const ClientOrderId& coid) noexcept {
        constexpr auto kMax32 = std::numeric_limits<std::uint32_t>::max();
        switch (status) {
            case OrderTrackStatus::Tracked:
                return;
            case OrderTrackStatus::EmptyClientOrderId:
                if (ingress_stats_.dropped_empty_coid < kMax32) ++ingress_stats_.dropped_empty_coid;
                break;
            case OrderTrackStatus::DuplicateClientOrderId:
                if (ingress_stats_.dropped_duplicate_coid < kMax32) ++ingress_stats_.dropped_duplicate_coid;
                break;
            case OrderTrackStatus::CapacityExhausted:
                if (ingress_stats_.dropped_capacity_exhausted < kMax32) ++ingress_stats_.dropped_capacity_exhausted;
                break;
        }
        ingress_stats_.last_dropped_status = status;
        ingress_stats_.last_dropped_coid = coid;
    }

    [[nodiscard]] const OrderTrackerIngressStats& ingress_stats() const noexcept { return ingress_stats_; }

    // An order left this table for the operator (R-10 escalation) with its fate unknown. It is no longer polled and nothing in the tree resolves it
    // yet, so a sweep must never forget it: it stays in count_unknown_fate() for the life of the process.
    void note_escalated() noexcept {
        if (escalated_open_ < std::numeric_limits<std::uint32_t>::max()) ++escalated_open_;
    }

    // Tracked orders poll_once() can ask about -- Ambiguous or live, not exchange-final -- that sweep `epoch` has not answered yet.
    std::uint32_t count_unanswered(std::uint64_t epoch) const noexcept {
        std::uint32_t n = 0;
        for (std::size_t i = 0; i < kMaxInFlight; ++i) {
            if (!slots_[i].active || is_exchange_final(slots_[i].record.state)) continue;
            if (is_pollable(slots_[i].record.state) && slots_[i].answered_epoch != epoch) ++n;
        }
        return n;
    }

    // Orders whose fate is unknown: the ones escalated to the operator (no longer tracked), any inbound order dropped untracked (capacity
    // exhaustion / empty COID), any tracked, non-final order in a state poll_once() skips, and any overdue pending cancel (CancelUnknown).
    // A sweep reports them as unresolved, whatever else it learned.
    std::uint32_t count_unknown_fate() const noexcept {
        std::uint64_t n = static_cast<std::uint64_t>(escalated_open_) + ingress_stats_.dropped_untracked_orders();
        for (std::size_t i = 0; i < kMaxInFlight; ++i) {
            if (!slots_[i].active || is_exchange_final(slots_[i].record.state)) continue;
            if (!is_pollable(slots_[i].record.state) || slots_[i].cancel.overdue) ++n;
        }
        return n > std::numeric_limits<std::uint32_t>::max() ? std::numeric_limits<std::uint32_t>::max() : static_cast<std::uint32_t>(n);
    }

private:
    static constexpr bool is_pollable(OrderState s) noexcept {
        return s == OrderState::Ambiguous || s == OrderState::Accepted || s == OrderState::PartialFill ||
               s == OrderState::CancelRequested;
    }

    static constexpr std::size_t kNotFound = static_cast<std::size_t>(-1);

    struct Slot {
        bool active{false};
        InFlightHandle handle{};
        OrderRecord record{};
        std::int64_t last_poll_ms{0};
        std::uint64_t answered_epoch{0};  // M3b: the sweep epoch that last answered this order; 0 = none
        CancelUnknown cancel{};           // meaningful only while record.pending_cancel is present
    };

    std::size_t find_index(std::string_view coid) const noexcept {
        if (coid.empty()) return kNotFound;
        for (std::size_t i = 0; i < kMaxInFlight; ++i) {
            if (slots_[i].active && slots_[i].record.client_order_id.view() == coid) return i;
        }
        return kNotFound;
    }

    std::array<Slot, kMaxInFlight> slots_{};
    std::size_t count_{0};
    std::uint32_t escalated_open_{0};  // M3b: escalated to the operator and never resolved; see note_escalated()
    OrderTrackerIngressStats ingress_stats_{};
};

// --- Cross-thread messages ---

struct ReconcileIngress {   // hot thread -> reconcile thread: newly-Ambiguous order
    InFlightHandle handle;
    OrderRecord record;
};

// M3b (barrier_sweep.hpp): what a ReconcileEvent is. A Resolution is what this ring has always carried. A SweepDone marker rides the SAME ring so
// that its FIFO order puts it behind every resolution the sweep produced: when the hot thread pops it, those are already durable and published.
enum class ReconcileEventKind : std::uint8_t {
    Resolution = 0,
    SweepDone = 1,
};

struct ReconcileEvent {     // reconcile thread -> hot thread: a discovered result.
    InFlightHandle handle;
    ClientOrderId coid;
    // May be any legal Ambiguous-transition target, INCLUDING EscalatedToOperator
    // and the still-live Accepted/PartialFill -- drain_reconcile_events() audits
    // all of them but releases the InFlightRegistry slot only when
    // is_exchange_final(resulting_state) is true.
    OrderState resulting_state{OrderState::Ambiguous};
    std::int64_t exchange_order_id{0};
    std::int64_t filled_qty_ticks{0};
    std::int64_t avg_fill_price_ticks{0};

    // TODO 1A.3 follow-up (PositionTruth). Appended at the end, not inserted
    // earlier -- matches this struct's own field-ordering convention.
    // symbol_id/side: fixed at order-intent time, carried through so
    // drain_reconcile_events() can both fix a pre-existing bug (see that
    // function's own comment: OrderReconciled/OrderEscalated AuditRecords
    // never set symbol_id) and fold a fill into PositionTruth.
    // fill_delta_qty_ticks: the INCREMENTAL amount filled since the last
    // observation (resolved.filled_qty_ticks - attempted.filled_qty_ticks at
    // push time in poll_once()), not the cumulative total -- PositionTruth::
    // apply_fill() needs a delta, and InFlightRegistry retains no history to
    // derive one from on the consuming side.
    std::uint32_t symbol_id{0};
    OrderSide side{OrderSide::Buy};
    std::int64_t fill_delta_qty_ticks{0};

    // SAFE-03 slice 1 (audit P1-002). The state the reconcile thread's record held BEFORE this event --
    // Ambiguous for a resolution or escalation of an unresolved order, Accepted / PartialFill / CancelRequested
    // for the next observation of a working one. ReconcileDurablePublisher uses it to write a frame the durable log can replay (a
    // resolution of an order that was Ambiguous may need an Ambiguous frame in front of it, see there).
    // Appended at the end like the two blocks above. Intent = "not provided": no event poll_once() emits
    // carries it, and a hand-built event that leaves it gets no extra frame.
    OrderState prior_state{OrderState::Intent};

    // M3b. Appended last like the blocks above; the default is the only kind poll_once() emitted before sweeps existed. For kind == SweepDone just
    // these two fields mean anything -- the epoch of the request that was answered and how many orders still have no definite answer -- and every
    // field above is value-initialised and ignored. A marker is never made durable and never touches PositionTruth or the in-flight registry.
    ReconcileEventKind kind{ReconcileEventKind::Resolution};
    std::uint64_t sweep_epoch{0};
    std::uint32_t sweep_unresolved{0};
};

static_assert(std::is_trivially_copyable_v<OrderRecord>,
              "OrderRecord crosses the SpscRing producer/consumer boundary via ReconcileIngress");
static_assert(std::is_trivially_copyable_v<ReconcileIngress>);
static_assert(std::is_trivially_copyable_v<ReconcileEvent>);

using ToReconcileRing = SpscRing<ReconcileIngress, kMaxInFlight>;
using ReconcileEventRing = SpscRing<ReconcileEvent, kMaxInFlight>;

namespace detail {

// Legal Found targets from Ambiguous -- deliberately re-derived here rather
// than calling validate_transition() speculatively, so an invalid QueryResult
// is rejected as Inconclusive BEFORE any state mutation is attempted, with one
// clear reason, instead of relying on transition_to()'s return value as the
// only signal after the fact.
inline bool is_legal_ambiguous_target(OrderState s) noexcept {
    return s == OrderState::Accepted || s == OrderState::PartialFill ||
           s == OrderState::Filled || s == OrderState::Cancelled ||
           s == OrderState::Rejected || s == OrderState::Expired ||
           s == OrderState::CancelRequested;  // L4 §6.5: confirmed PENDING_CANCEL
}

// True iff a query on an order currently in `from` may legitimately report `to`.
//
// Generalizes is_legal_ambiguous_target() to the live states this loop now also
// polls (audit EXEC-INFLIGHT-003). Two things differ from the Ambiguous case:
//
//   * `to == from` is a legal, expected answer for a LIVE order -- "still resting,
//     nothing changed" is the most common poll result there is, and must be a
//     no-op rather than a rejected result. It is NOT legal for Ambiguous: a Found
//     outcome means the query positively identified the order's state, and
//     "positively identified it as uncertain" is not a thing an exchange reports.
//   * a live order can only move forward into the fill/cancel/expire set; it can
//     never become Ambiguous or Rejected (see validate_transition()'s own note on
//     why Binance's REJECTED is submit-time only).
inline bool is_legal_query_target(OrderState from, OrderState to) noexcept {
    if (to == from) {
        return from == OrderState::Accepted || from == OrderState::PartialFill ||
               from == OrderState::CancelRequested;
    }
// Enum exhaustiveness is off for this one switch on purpose: the default is `false` (an illegal edge), so a new OrderState
// fails closed, and test_never_sent_guard.cpp pins that this live-path file does not name OrderState::NeverSent.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4061 4062)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wswitch-enum"
#endif
    switch (from) {
        case OrderState::Ambiguous:
            return is_legal_ambiguous_target(to);
        case OrderState::Accepted:
            // CancelRequested (L4 §6.6): the exchange can report PENDING_CANCEL for
            // an already-live order during a normal live-poll, not only via
            // Ambiguous reconciliation -- without this arm, a real cancel-in-
            // progress observation on a resting order would be silently discarded
            // here as an "illegal" result rather than tracked.
            return to == OrderState::PartialFill || to == OrderState::Filled ||
                   to == OrderState::Cancelled || to == OrderState::Expired ||
                   to == OrderState::CancelRequested;
        case OrderState::PartialFill:
            return to == OrderState::Filled || to == OrderState::Cancelled ||
                   to == OrderState::Expired || to == OrderState::CancelRequested;
        case OrderState::CancelRequested:
            // L4 §6.6: PENDING_CANCEL can be followed by NEW or
            // PARTIALLY_FILLED when the cancel did not win. Keep polling until
            // an exchange-final state; never release resources on the request.
            return to == OrderState::Accepted || to == OrderState::PartialFill ||
                   to == OrderState::Filled || to == OrderState::Cancelled ||
                   to == OrderState::Expired;
        default:
            return false;
    }
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
}

// Never trust an injected QueryFn (mock today, network-backed later) to return
// internally-consistent data -- same "decode-time range/bounds check" discipline
// docs/SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md applies throughout to untrusted
// exchange input. Numeric sanity only; state-transition legality is
// is_legal_query_target()'s job, because it depends on the order's current state.
inline bool is_valid_query_result(const QueryResult& r, const OrderRecord& rec) noexcept {
    if (r.filled_qty_ticks < 0 || r.filled_qty_ticks > rec.intended_qty_ticks) return false;
    // Binance's executedQty is cumulative for the order, not a per-message
    // delta. A decrease is a stale/contradictory snapshot, never negative fill
    // flow; in particular it must not turn a cancel/fill race into a negative
    // ReconcileEvent::fill_delta_qty_ticks.
    if (r.filled_qty_ticks < rec.filled_qty_ticks) return false;
    if (r.avg_fill_price_ticks < 0) return false;
    if (r.filled_qty_ticks == 0 && r.avg_fill_price_ticks != 0) return false;  // inconsistent
    if (r.exchange_order_id < 0) return false;
    // A Filled order must actually be fully filled -- an exchange (or a buggy
    // adapter) reporting FILLED with a short filled_qty would otherwise release the
    // in-flight slot on an order that still has quantity resting.
    if (r.confirmed_state == OrderState::Filled && r.filled_qty_ticks != rec.intended_qty_ticks) {
        return false;
    }
    return true;
}

// The AuditRecord a reconcile resolution is published as -- to the durable log first (when a
// ReconcileDurablePublisher is wired) and then to the in-memory audit ring. Built in exactly one place, so the
// two always carry the same content.
inline AuditRecord make_reconcile_audit_record(const ReconcileEvent& ev, std::int64_t now_ms) noexcept {
    AuditRecord ar{};
    ar.timestamp_ms = now_ms;
    ar.event_type = (ev.resulting_state == OrderState::EscalatedToOperator)
                         ? AuditEventType::OrderEscalated
                         : AuditEventType::OrderReconciled;
    // AUDIT ORDER-RECONCILED-SYMBOL-014: symbol_id was never assigned
    // here since OrderReconciled/OrderEscalated were first introduced
    // (this is the only place either is ever emitted) -- every such
    // AuditRecord's symbol_id has been the struct's default (0) since
    // this function landed, unlike orchestrate_submit()'s own
    // AuditRecord constructions, which do assign ctx.symbol_id. Found
    // and fixed as part of adding ReconcileEvent::symbol_id/side for
    // PositionTruth -- not a design change, a historical bug fix.
    ar.symbol_id = ev.symbol_id;
    ar.exchange_order_id = ev.exchange_order_id;
    ar.set_client_order_id(ev.coid.view());
    ar.resulting_state = ev.resulting_state;
    ar.filled_qty_ticks = ev.filled_qty_ticks;
    ar.avg_fill_price_ticks = ev.avg_fill_price_ticks;
    ar.side = ev.side;
    return ar;
}

// True iff the durable log may hold this order's last frame as Submitting while the reconcile thread already
// knows it as Ambiguous (the recovery scan remaps a last-frame-Submitting order to an Ambiguous checkpoint, which
// apply_recovery() registers in memory; nothing writes that remap down), AND the
// resolution is not reachable from Submitting -- so the resolution frame alone would be an illegal transition
// for DurableAuditSink::run_recovery_scan() and make the whole log Corrupt on the next start. Derived from
// validate_transition() itself rather than a list of states, so a change to the state machine cannot leave
// this one behind.
inline bool needs_ambiguous_remap_frame(const ReconcileEvent& ev) noexcept {
    return ev.prior_state == OrderState::Ambiguous &&
           validate_transition(OrderState::Submitting, ev.resulting_state) != TransitionResult::Ok;
}

// The frame that makes the remap durable: "this order is Ambiguous", nothing observed yet (no fill, no
// exchange id), written right before its resolution.
inline AuditRecord make_ambiguous_remap_record(const ReconcileEvent& ev, std::int64_t now_ms) noexcept {
    AuditRecord ar{};
    ar.timestamp_ms = now_ms;
    ar.event_type = AuditEventType::OrderAmbiguous;
    ar.symbol_id = ev.symbol_id;
    ar.set_client_order_id(ev.coid.view());
    ar.resulting_state = OrderState::Ambiguous;
    ar.side = ev.side;
    ar.set_detail("reconcile: Ambiguous re-recorded before its resolution");
    return ar;
}

// drain_reconcile_events() without a durable publisher: pop and describe, nothing is made durable. A control entry (a SweepDone marker) has nothing
// to describe: record_out is left empty and the caller tells it apart by ev_out.kind.
inline bool next_memory_only(ReconcileEventRing& events, std::int64_t now_ms, ReconcileEvent& ev_out,
                              AuditRecord& record_out) noexcept {
    if (!events.try_pop(ev_out)) return false;
    record_out = ev_out.kind == ReconcileEventKind::Resolution ? make_reconcile_audit_record(ev_out, now_ms) : AuditRecord{};
    return true;
}

// True while an order must NOT be queried yet. For an ordinary poll that is the cadence it always had: `normal_gap_ms` since its last query. For an
// order a running sweep is still waiting on, two differences: a query that predates the sweep does not make it wait (that answer is what the sweep
// replaces), and the wait never exceeds `sweep_retry_ms`. A first query (kNeverPolled) is never gated.
inline bool poll_gate_closed(std::int64_t now_ms, std::int64_t last_poll_ms, std::int64_t normal_gap_ms, bool sweep_due,
                              std::int64_t sweep_started_ms, std::int64_t sweep_retry_ms) noexcept {
    if (last_poll_ms == OrderTracker::kNeverPolled) return false;
    if (sweep_due && last_poll_ms < sweep_started_ms) return false;
    const std::int64_t gap_ms = sweep_due && sweep_retry_ms < normal_gap_ms ? sweep_retry_ms : normal_gap_ms;
    return elapsed_since_ms(now_ms, last_poll_ms) < gap_ms;
}

}  // namespace detail

// Runs on the reconcile thread. Drains `inbound` into `tracker`, walks every
// tracked non-exchange-final order, and for each state change OR cumulative-fill
// increase pushes one ReconcileEvent onto `outbound`. NEVER touches InFlightRegistry or AuditRingSink
// (see file header).
//
// TWO KINDS OF TRACKED ORDER (audit EXEC-INFLIGHT-003):
//   * Ambiguous -- an unresolved uncertainty. Driven by
//     determine_reconcile_action() with exponential backoff, and escalated to the
//     operator by the R-10 quarantine criterion (policy.quarantine: enough SENT
//     queries AND enough time since it first became Ambiguous, or an absolute
//     time cap -- see UnknownQuarantinePolicy in order_lifecycle.hpp).
//   * Accepted / PartialFill / CancelRequested -- working on the exchange. Polled at a flat
//     live_poll_interval_ms cadence and NEVER escalated: a resting order is a
//     normal steady state, not an anomaly, and its query_attempts must not count
//     toward the Ambiguous escalation cap.
//
// This loop previously handled only the first kind, and untracked an order the
// moment reconciliation discovered it was actually still live. Because
// drain_reconcile_events() correctly refuses to release a non-exchange-final
// InFlightRegistry slot, that left such orders with a held slot and nothing left
// tracking them -- unreleasable for the life of the process, 64 of them enough to
// fail-closed every subsequent submit. Giving live orders a polling path is what
// closes that: every accepted order now has a route to a terminal state.
//
// Backpressure: a slot is only untracked AFTER its ReconcileEvent is
// successfully pushed. If `outbound` is momentarily full, the record keeps its
// pre-transition state and stays tracked -- retried on a later call -- rather than
// silently dropping a resolution that already cost a real query.
//
// THE BARRIER SWEEP (M3b, barrier_sweep.hpp; `sweep` is null for every caller that has no barrier). A request for a sweep epoch is taken FIRST in the
// call -- before `inbound` is drained, so that every order the hot thread sent before it asked is tracked by the time the sweep looks. While the sweep
// runs, each tracked order it has not yet answered is queried now instead of on its own schedule (see ReconcilePollPolicy::sweep_retry_interval_ms),
// and a definite answer -- the state identified, and its resolution pushed if it changed -- marks it answered for that epoch. When no tracked order is
// left unanswered, one SweepDone marker is pushed to `outbound` AFTER everything the sweep resolved: the ring is FIFO, so the hot thread only sees the
// marker once it has published those resolutions. A full `outbound` delays the marker, never loses it. The marker's `unresolved` counts the orders
// this loop will never ask about again (escalated to the operator) -- they keep the barrier from completing. Just before the marker is made, the
// sweep's account step (SweepAccountStep, account_refresh.hpp, M5a) runs once per epoch: the account update it publishes is then in front of the marker
// in time, and the hot thread, having popped the marker, finds it. A step that delivers nothing (a refused or failed fetch) does not hold the marker
// back: the hot thread finds no update for this epoch and the barrier asks again.
//
// CLOCKS (R-10): `now` is the steady-clock reading used for polling and backoff.
// `wall_now_ms` is the wall clock in milliseconds, or OrderRecord::kClockUnset when the
// caller has none (every pre-R-10 call site keeps compiling and then decides on the
// monotonic reading alone). The two anchors stamped at first sight of an Ambiguous
// order are compared against these two readings; the larger elapsed time counts, so
// the wall clock can only bring escalation forward (see UnknownQuarantinePolicy).
inline void poll_once(OrderTracker& tracker,
                       ToReconcileRing& inbound,
                       ReconcileEventRing& outbound,
                       const QueryPort& query_port,
                       const ReconcilePollPolicy& policy,
                       ReconcileTime now,
                       std::int64_t wall_now_ms = OrderRecord::kClockUnset,
                       SweepJob* sweep = nullptr) noexcept {
    const std::int64_t now_ms = now.time_since_epoch().count();
    if (sweep != nullptr) (void)sweep->take_requests(now_ms);

    ReconcileIngress in{};
    while (inbound.try_pop(in)) {
        const OrderTrackStatus track_status = tracker.track_detailed(in.handle, in.record, now, wall_now_ms);
        if (track_status != OrderTrackStatus::Tracked) {
            // Task 1A.5: never silently drop an unadmitted inbound order. Record the
            // exact failure reason and last COID in reconcile-thread-owned stats;
            // CapacityExhausted and EmptyClientOrderId also increment
            // count_unknown_fate() so barrier sweeps fail closed.
            tracker.note_inbound_dropped(track_status, in.record.client_order_id);
        }
    }

    std::uint32_t queries_this_tick = 0;
    // The sweep in progress, 0 = none. It cannot change inside this call: requests were taken above.
    const std::uint64_t sweep_epoch = (sweep != nullptr && sweep->running()) ? sweep->epoch() : std::uint64_t{0};
    const std::int64_t sweep_started_ms = sweep != nullptr ? sweep->started_ms() : std::int64_t{0};

    tracker.for_each_active([&](InFlightHandle handle, OrderRecord& record, std::int64_t last_poll_ms) {
        // An exchange-final order has nothing left to discover and should already
        // have been untracked; anything else is either Ambiguous or live.
        if (is_exchange_final(record.state)) return;

        const bool ambiguous = (record.state == OrderState::Ambiguous);
        const bool live = (record.state == OrderState::Accepted ||
                            record.state == OrderState::PartialFill ||
                            record.state == OrderState::CancelRequested);
        if (!ambiguous && !live) return;  // e.g. EscalatedToOperator: operator owns it now

        auto coid = record.client_order_id.view();
        // Waiting on a running sweep: this order has no answer under its epoch yet.
        const bool sweep_due = sweep_epoch != 0 && tracker.answered_epoch(coid) != sweep_epoch;

        if (ambiguous) {
            // Every Ambiguous record was stamped by track(); stamping again here is a no-op
            // for those and closes the door on an unstamped one (which would read as "no time
            // has passed" and could never escalate).
            stamp_unknown_since(record, now_ms, wall_now_ms);
            const ReconcileAction action =
                determine_reconcile_action(record, now_ms, wall_now_ms, policy.quarantine);
            if (action == ReconcileAction::NoAction) return;

            if (action == ReconcileAction::EscalateToOperator) {
                OrderRecord escalated = record;
                if (escalated.transition_to(OrderState::EscalatedToOperator) != TransitionResult::Ok) return;
                ReconcileEvent ev{};
                ev.handle = handle;
                ev.coid = escalated.client_order_id;
                ev.resulting_state = OrderState::EscalatedToOperator;
                // Identity only, like the resolution branch below. drain_reconcile_events() writes the
                // OrderEscalated audit record -- and through it the durable recovery checkpoint --
                // from these fields; left at their defaults they recorded symbol 0 / Buy for exactly
                // the orders a human has to resolve by hand. No fill fields: nothing new was observed
                // here, and filled_qty_ticks would be fed to OrderFillContext::consume_delta().
                ev.symbol_id = escalated.symbol_id;
                ev.side = escalated.side;
                ev.exchange_order_id = escalated.exchange_order_id;
                ev.prior_state = record.state;  // Ambiguous: only an unresolved order is ever escalated
                if (outbound.try_push(ev)) {
                    tracker.note_escalated();  // its fate stays unknown to this process: a sweep keeps counting it
                    tracker.untrack(coid);
                }
                // else: leave tracked, retried next call (see backpressure note above)
                return;
            }

            // action == QueryOrder
            if (queries_this_tick >= policy.max_queries_per_tick) return;
            if (last_poll_ms != OrderTracker::kNeverPolled) {
                // last_poll_ms != kNeverPolled means a poll was already made -- but since R-10 a
                // poll that never left the process (QueryOutcome::NotSent) is not counted in
                // query_attempts, so query_attempts may still be 0 here. The delay before the
                // NEXT attempt is indexed by retries already elapsed (query_attempts - 1: 0
                // after the first counted attempt, 1 after the second, ...), not by
                // query_attempts itself -- reconcile_backoff_delay_ms's attempt=0 case is the
                // base interval, meant for the first retry; with nothing counted yet the base
                // interval applies too.
                const std::uint8_t retries_elapsed =
                    record.query_attempts == 0
                        ? std::uint8_t{0}
                        : static_cast<std::uint8_t>(record.query_attempts - 1);
                if (detail::poll_gate_closed(now_ms, last_poll_ms, reconcile_backoff_delay_ms(policy, retries_elapsed), sweep_due,
                                              sweep_started_ms, policy.sweep_retry_interval_ms)) {
                    return;
                }
            }
        } else {
            // Live on the exchange: flat cadence, no escalation cap. See
            // ReconcilePollPolicy::live_poll_interval_ms for why not backoff.
            if (queries_this_tick >= policy.max_queries_per_tick) return;
            if (detail::poll_gate_closed(now_ms, last_poll_ms, policy.live_poll_interval_ms, sweep_due, sweep_started_ms,
                                          policy.sweep_retry_interval_ms)) {
                return;
            }
        }

        tracker.note_polled(coid, now);
        ++queries_this_tick;

        QueryResult result = query_port.call(OrderExpectation::from(record));
        if (record.pending_cancel.present() && result.outcome == QueryOutcome::Found) {
            if (result.exchange_order_id != record.exchange_order_id) {
                result = {};
            } else if (result.confirmed_state == OrderState::Accepted ||
                       result.confirmed_state == OrderState::PartialFill) {
                // A working order can still be affected by the recorded cancel.
                result.confirmed_state = OrderState::CancelRequested;
            }
        }

        // query_attempts is incremented on every query that was actually SENT (Inconclusive
        // included) -- this must happen whether or not the result turns out usable below,
        // because an unusable answer is exactly what the quarantine criterion counts. A query
        // that never left the process (QueryOutcome::NotSent: the local rate-limit reservation
        // was refused, the signing clock was not fresh, nothing was wired) is NOT counted: R-10
        // requires that a throttled reconcile loop must not talk itself into quarantining an
        // order it never even asked about. The time such polls burn still counts, through the
        // hard cap. ONLY for Ambiguous orders: a live order polled every
        // live_poll_interval_ms is a normal steady state and must never accumulate toward
        // quarantine. Saturating, not wrapping: at 255 the count stays 255.
        OrderRecord attempted = record;
        if (ambiguous && result.outcome != QueryOutcome::NotSent &&
            attempted.query_attempts < std::numeric_limits<std::uint8_t>::max()) {
            ++attempted.query_attempts;
        }

        const bool usable = result.outcome == QueryOutcome::Found && detail::is_valid_query_result(result, attempted) &&
                            detail::is_legal_query_target(attempted.state, result.confirmed_state);
        if (record.pending_cancel.present() && !(usable && is_exchange_final(result.confirmed_state))) {
            tracker.note_cancel_unanswered(coid, result.outcome != QueryOutcome::NotSent, now, policy.quarantine);
        }

        if (!usable) {
            record = attempted;  // Inconclusive (or rejected as invalid): keep state, try again later
            return;
        }

        // An unchanged state with an unchanged cumulative fill is the ordinary
        // answer for a live resting order: no transition, no event, no slot
        // release. The same state with a LARGER cumulative fill is not a no-op:
        // PARTIALLY_FILLED can progress without changing status, and so can a
        // PENDING_CANCEL observation. Fall through to the common event path so
        // that delta reaches the durable log and PositionTruth exactly once.
        const bool same_state = result.confirmed_state == attempted.state;
        if (same_state && result.filled_qty_ticks == attempted.filled_qty_ticks) {
            attempted.exchange_order_id = result.exchange_order_id;
            attempted.filled_qty_ticks = result.filled_qty_ticks;
            attempted.avg_fill_price_ticks = result.avg_fill_price_ticks;
            record = attempted;
            if (sweep_epoch != 0) tracker.note_answered(coid, sweep_epoch);  // identified, unchanged: a definite answer
            return;
        }

        OrderRecord resolved = attempted;
        if (!same_state && resolved.transition_to(result.confirmed_state) != TransitionResult::Ok) {
            record = attempted;  // should be unreachable given is_legal_query_target(); fail safe
            return;
        }
        resolved.exchange_order_id = result.exchange_order_id;
        resolved.filled_qty_ticks = result.filled_qty_ticks;
        resolved.avg_fill_price_ticks = result.avg_fill_price_ticks;

        ReconcileEvent ev{};
        ev.handle = handle;
        ev.coid = resolved.client_order_id;
        ev.resulting_state = resolved.state;
        ev.exchange_order_id = resolved.exchange_order_id;
        ev.filled_qty_ticks = resolved.filled_qty_ticks;
        ev.avg_fill_price_ticks = resolved.avg_fill_price_ticks;
        ev.symbol_id = resolved.symbol_id;
        ev.side = resolved.side;
        ev.prior_state = attempted.state;  // the state this poll started from (resolved is the one after it)
        // Incremental amount filled since the last observation, not the
        // cumulative total -- attempted.filled_qty_ticks is the pre-transition
        // baseline this same poll_once() call started from (either the last
        // successfully-polled figure, or 0 for a never-before-resolved order).
        // Never negative: attempted/resolved.filled_qty_ticks only ever grows
        // (is_valid_query_result() already rejects a response reporting less
        // filled than previously observed), but guard with the same
        // non-negative floor apply_fill() itself enforces, defensively.
        ev.fill_delta_qty_ticks = resolved.filled_qty_ticks - attempted.filled_qty_ticks;

        if (outbound.try_push(ev)) {
            if (is_exchange_final(resolved.state)) {
                tracker.untrack(coid);
            } else {
                // Still live (including a same-state cumulative-fill update or
                // a CancelRequested -> Accepted/PartialFill observation). Keep
                // tracking so this order still has a route to a terminal state --
                // untracking here is precisely what stranded its InFlightRegistry
                // slot forever (audit EXEC-INFLIGHT-003). Reset the poll clock so
                // the live cadence starts from now rather than inheriting an
                // Ambiguous backoff position.
                record = resolved;
                tracker.note_polled(coid, now);
                if (sweep_epoch != 0) tracker.note_answered(coid, sweep_epoch);  // identified, changed, and handed to the hot thread
            }
        } else {
            record = attempted;  // publish failed: keep prior state, retry later (backpressure note above)
        }
    });

    // The sweep is complete when no tracked order is waiting for a query. The marker goes out AFTER everything pushed above (FIFO), or on a later
    // tick if `outbound` is full.
    if (sweep_epoch != 0 && tracker.count_unanswered(sweep_epoch) == 0) {
        // M5a: the sweep's account step (barrier_sweep.hpp SweepAccountStep), once per epoch and BEFORE the marker is made, so that the account
        // update it puts on the account ring is in front of the marker: the hot thread pops the marker and then finds the update.
        sweep->before_marker(now_ms);
        ReconcileEvent marker{};
        marker.kind = ReconcileEventKind::SweepDone;
        marker.sweep_epoch = sweep_epoch;
        marker.sweep_unresolved = tracker.count_unknown_fate();
        if (outbound.try_push(marker)) {
            sweep->finished();
        } else {
            sweep->marker_push_failed();
        }
    }
}

// --- Durable-first publication of reconcile resolutions (SAFE-03 slice 1, audit P1-002) ---
//
// A reconcile resolution (an order found Filled / Cancelled / Rejected / Expired / still live / escalated)
// is information the rest of the process ACTS on the moment it is published to memory: PositionTruth moves,
// the InFlightRegistry slot is released and the next intent may go out. If the process dies between that
// publication and a durable record of it, the restart replays a log that still says "Ambiguous" for an
// order whose consequences already left the process. The required order is therefore
//
//     authoritative remote state -> durable ACK -> publish to memory -> release the in-flight slot
//
// and the durable append is deliberately synchronous (blueprint 6.0.3: it must not be moved off the path to
// shave latency -- this is the reconcile path, not the market-data hot path).
//
// If the append is not acknowledged the resolution is NOT lost and NOT published: the publisher keeps it as
// its one pending event, the audit ring / PositionTruth / OrderFillContext / InFlightRegistry are untouched
// (the slot stays held, so the order keeps counting as in flight), and the next drain tries the very same
// append again. Everything queued behind it waits -- head-of-line blocking on purpose: a durable failure is a
// property of the sink (DurableAuditSink fences itself for good on the first I/O failure), not of one record,
// and publishing later resolutions past a stuck one would let the log and memory diverge in a different order
// than the exchange reported. A crash while it waits is the case the durable log already covers: the order's
// last durable state is still Ambiguous / Accepted / PartialFill, so the restart recovers it as unknown and
// reconciles it again (startup_recovery.hpp).
//
// REPLAY LEGALITY. DurableAuditSink::run_recovery_scan() accepts a frame only if it repeats the order's state
// or is a legal validate_transition() from it; anything else makes the WHOLE log Corrupt. The reconcile thread
// knows an order only as Ambiguous after a restart, but the log may still hold its last frame as Submitting
// (the recovery scan remaps such an order to an Ambiguous checkpoint, apply_recovery() registers that in memory,
// and nothing writes the remap down). From Submitting only Accepted /
// Rejected / Filled / PartialFill are legal, so a resolution of Cancelled / Expired / CancelRequested /
// EscalatedToOperator would be an illegal frame. The publisher therefore writes an OrderAmbiguous frame
// first for exactly those resolutions of an order whose prior_state was Ambiguous (a repeat of Ambiguous
// after Ambiguous is a legal same-state frame, so it is harmless when the log already said so). It never does
// this for a live order (prior Accepted / PartialFill): Ambiguous after Accepted would itself be illegal.
//
// Owned by the thread that owns InFlightRegistry and the durable sink (the hot/submit thread) -- the
// DurableAuditSink is single-writer, so the append MUST come from there. Nothing here is shared between
// threads (so, unlike the SPSC rings, it is deliberately not cacheline-aligned). It must outlive every drain
// call that uses it -- it holds the pending resolution between calls -- and so must whatever its port points
// at (the sink).
class ReconcileDurablePublisher {
public:
    ReconcileDurablePublisher() = default;
    explicit ReconcileDurablePublisher(const DurableOrderAuditPort& port) noexcept : port_(port) {}

    // The pending resolution has exactly one owner: a copy would be a second holder of the same unacknowledged
    // resolution, and with it a second way to publish it.
    ReconcileDurablePublisher(const ReconcileDurablePublisher&) = delete;
    ReconcileDurablePublisher& operator=(const ReconcileDurablePublisher&) = delete;
    ReconcileDurablePublisher(ReconcileDurablePublisher&&) = delete;
    ReconcileDurablePublisher& operator=(ReconcileDurablePublisher&&) = delete;

    // Points an idle publisher at a port, for an owner that has to construct it before its sink exists. Refused
    // (false, nothing changed) while a resolution is pending: part of that resolution (the Ambiguous re-record)
    // may already be in the log behind the old port, and the rest must follow it there.
    bool set_port(const DurableOrderAuditPort& port) noexcept {
        if (has_pending_) return false;
        port_ = port;
        return true;
    }

    // The oldest unpublished resolution, handed back ONLY once its durable ACK is in hand: `ev_out` is the
    // event and `record_out` the AuditRecord that was just made durable (the caller publishes the same record
    // to its in-memory audit ring). Returns false when there is nothing to publish -- the ring is empty, or
    // the durable append was not acknowledged. In the second case blocked() is true and the next call retries
    // the same append; nothing behind the pending event is popped meanwhile. An unwired port reads as
    // "not acknowledged" (DurableOrderAuditPort::append_durable() fails when no function is injected).
    //
    // `shadows` (private-stream migration M4, trailing default nullptr -- omitted, nothing below changes): the OrderFillContext whose entries hold each
    // order's DurableShadow (order_durable_path.hpp), i.e. what the log really holds for it. With it, a resolution for a TRACKED order is planned against that
    // shadow instead of against the reconcile thread's prior_state -- the user-data publisher (a second writer of the same orders' frames) can have moved the
    // log past what the reconcile thread knows, and a resolution written from a stale prior_state (a REST answer older than a FILLED the stream already
    // delivered) would make the whole log Corrupt at the next start. Write: the frames the plan names, shadow advanced after each ACK. Stale (the log already
    // says this or more): no frame, the event is still handed back and applied (a final one still releases its slot). Unreachable (it contradicts the log):
    // no frame either, counted (refused()), the event applied all the same -- the log stays replayable and the exchange stays the truth. An untracked order
    // takes the prior_state path as before.
    bool next_acked(ReconcileEventRing& events, std::int64_t now_ms, ReconcileEvent& ev_out,
                    AuditRecord& record_out, OrderFillContext* shadows = nullptr) noexcept {
        if (!has_pending_) {
            if (!events.try_pop(pending_)) return false;
            if (pending_.kind != ReconcileEventKind::Resolution) {
                // A control entry (a SweepDone marker, M3b): nothing to make durable and nothing to retry. It was popped only after every
                // resolution in front of it was handed back, so the caller sees it exactly when those are published.
                ev_out = pending_;
                record_out = AuditRecord{};
                return true;
            }
            has_pending_ = true;
            remap_acked_ = false;
        }
        if (shadows != nullptr && shadows->find(pending_.coid.view()) != nullptr) return publish_planned(*shadows, now_ms, ev_out, record_out);
        if (!remap_acked_ && detail::needs_ambiguous_remap_frame(pending_)) {
            if (!append(detail::make_ambiguous_remap_record(pending_, now_ms), now_ms)) return false;
            remap_acked_ = true;  // a retry of the resolution below must not write this frame a second time
        }
        const AuditRecord record = detail::make_reconcile_audit_record(pending_, now_ms);
        if (!append(record, now_ms)) return false;
        ev_out = pending_;
        record_out = record;
        has_pending_ = false;
        return true;
    }

    // True while one resolution has been popped from the ring but not yet durably acknowledged.
    bool blocked() const noexcept { return has_pending_; }
    // The blocked resolution; meaningful only while blocked().
    const ReconcileEvent& pending() const noexcept { return pending_; }

    // Frames the sink acknowledged / appends it did not (each retry of a blocked resolution counts again).
    std::uint64_t acked_frames() const noexcept { return acked_frames_; }
    std::uint64_t failed_appends() const noexcept { return failed_appends_; }
    // M4, shadow-planned resolutions only: ones the log already said (no frame written) and ones that contradicted it (no frame written, counted).
    std::uint64_t stale_skipped() const noexcept { return stale_skipped_; }
    std::uint64_t refused() const noexcept { return refused_; }

    const DurableOrderAuditPort& port() const noexcept { return port_; }

private:
    // The M4 path of next_acked(): the pending resolution of a tracked order, planned against its shadow. false = an append was not acknowledged (the
    // resolution stays pending; the retry plans again from what the log then holds, so an Ambiguous frame that did land is not written twice).
    bool publish_planned(OrderFillContext& shadows, std::int64_t now_ms, ReconcileEvent& ev_out, AuditRecord& record_out) noexcept {
        const std::string_view coid = pending_.coid.view();
        const OrderFillContextEntry* e = shadows.find(coid);
        // The reconcile thread already held this fill against its own record's intended quantity: a bound this table does not know is "unbounded", not 0.
        const std::int64_t bound = e->intended_qty_ticks > 0 ? e->intended_qty_ticks : std::numeric_limits<std::int64_t>::max();
        const DurablePath plan = plan_resolution(e->shadow, pending_.resulting_state, pending_.filled_qty_ticks, bound);
        const AuditRecord record = detail::make_reconcile_audit_record(pending_, now_ms);
        if (plan.status == PathStatus::Write) {
            if (plan.ambiguous_first) {
                AuditRecord remap = detail::make_ambiguous_remap_record(pending_, now_ms);
                remap.filled_qty_ticks = e->shadow.filled_qty_ticks;  // a same-state frame never lowers the fill the log holds
                if (!append(remap, now_ms)) return false;
                shadows.durable_acked(coid, OrderState::Ambiguous, e->shadow.filled_qty_ticks);
            }
            if (!append(record, now_ms)) return false;
            shadows.durable_acked(coid, pending_.resulting_state, pending_.filled_qty_ticks, record.exchange_order_id);
        } else if (plan.status == PathStatus::Stale) {
            ++stale_skipped_;
        } else {
            ++refused_;
        }
        ev_out = pending_;
        record_out = record;
        has_pending_ = false;
        return true;
    }

    bool append(const AuditRecord& record, std::int64_t now_ms) noexcept {
        const AuditAppendResult result = port_.append_durable(record, now_ms);
        if (result.acked()) [[likely]] {
            ++acked_frames_;
            return true;
        }
        ++failed_appends_;
        return false;
    }

    DurableOrderAuditPort port_{};
    ReconcileEvent pending_{};
    bool has_pending_{false};
    bool remap_acked_{false};
    std::uint64_t acked_frames_{0};
    std::uint64_t failed_appends_{0};
    std::uint64_t stale_skipped_{0};
    std::uint64_t refused_{0};
};

// Runs on the hot/submit thread. Drains `events`; for each, appends the corresponding AuditRecord to the
// in-memory audit ring (the ONLY place OrderReconciled/OrderEscalated are ever emitted, matching
// orchestrate_submit()'s own per-transition audit style), applies its fill to PositionTruth, then releases the
// InFlightRegistry slot via mark_resolved_handle() IF AND ONLY IF is_exchange_final(resulting_state) --
// EscalatedToOperator and the still-working Accepted/PartialFill/CancelRequested are audited but do not release (see
// docs/SPEC_INVARIANTS.md's InFlightRegistry entry: an order that may still be live must keep its slot).
//
// `durable` (SAFE-03 slice 1, same trailing-default-nullptr extension as the two parameters before it): when
// non-null, EVERY event -- the live and escalated ones too, not only the exchange-final ones -- is made
// durable through the publisher BEFORE any of the steps above, and the loop stops at the first event whose
// durable append is not acknowledged (see ReconcileDurablePublisher for the ordering, the retry and the
// replay-legality frame). When null the function behaves exactly as before this parameter existed: it
// publishes to memory with no durable record, which is only acceptable where there is no durable sink and
// nothing can ever arrive (the two sink-less demo harnesses) or where a test exercises the memory half on its
// own. orchestrate_submit() never takes that branch: it drains only when ctx.reconcile_durable is wired.
//
// `position_truth` is a trailing-default parameter (nullptr = no-op, same
// backward-compatible-extension pattern as RequestWeightTracker::reset()'s
// window_seconds and fetch_signed_body_coro's verb) -- every existing call
// site's behavior is unchanged.
//
// `fill_context` (TODO 1A.4 batch 2, same trailing-default-nullptr convention):
// when non-null, this is the SAME OrderFillContext table
// live_submit_orchestrator.hpp's direct-fill branch and
// binance_user_data_event.hpp's drain_user_data_events() also route through --
// the fix for the cross-mechanism double-count hazard those files' own
// comments describe (a WS executionReport crediting part of a fill via its
// own baseline, then this function separately crediting the full cumulative
// amount via ev.fill_delta_qty_ticks -- computed from OrderTracker's own
// private, WS-unaware baseline -- would double-apply the WS-observed
// portion). When configured, the safe delta is recomputed here via
// consume_delta(ev.coid.view(), ev.filled_qty_ticks) -- ev.filled_qty_ticks
// is the CUMULATIVE observed fill (poll_once()'s resolved.filled_qty_ticks),
// not ev.fill_delta_qty_ticks, precisely because the correct increment must
// be measured against the SHARED baseline, not OrderTracker::Slot's own
// private one. When fill_context is null (existing callers/tests), behavior
// is byte-identical to before: ev.fill_delta_qty_ticks is used directly.
// OrderFillContext::remove() is called at exactly the same point
// mark_resolved_handle() is -- one of this batch's own verified-exhaustive 3
// real call sites (see order_fill_context.hpp's own header comment).
// consume_delta() advances that shared baseline, so it runs only after the durable ACK: a resolution that is
// retried must not have consumed its delta on the failed attempt.
//
// `sweep` (M3b, barrier_sweep.hpp; same trailing-default-nullptr convention): receives each SweepDone marker the reconcile thread pushed. A marker is
// delivered at the point the ring's FIFO order puts it -- after every resolution in front of it went through all of the steps above -- and does none
// of them itself: no audit record, no durable frame, no PositionTruth, no slot release. Without a sink it is consumed and dropped (the barrier then
// times its request out and asks again).
inline void drain_reconcile_events(InFlightRegistry& in_flight,
                                    AuditRingSink* audit,
                                    ReconcileEventRing& events,
                                    std::int64_t now_ms,
                                    PositionTruth* position_truth = nullptr,
                                    OrderFillContext* fill_context = nullptr,
                                    ReconcileDurablePublisher* durable = nullptr,
                                    const SweepSink* sweep = nullptr) noexcept {
    ReconcileEvent ev{};
    AuditRecord ar{};
    while (durable ? durable->next_acked(events, now_ms, ev, ar, fill_context)
                   : detail::next_memory_only(events, now_ms, ev, ar)) {
        if (ev.kind == ReconcileEventKind::SweepDone) {
            if (sweep != nullptr) sweep->deliver(SweepDone{ev.sweep_epoch, ev.sweep_unresolved});
            continue;
        }
        if (audit) {
            audit->append(ar);
        }

        const std::int64_t safe_delta_qty_ticks =
            fill_context ? fill_context->consume_delta(ev.coid.view(), ev.filled_qty_ticks)
                         : ev.fill_delta_qty_ticks;
        if (position_truth && safe_delta_qty_ticks > 0) {
            position_truth->apply_fill(ev.symbol_id, ev.side, safe_delta_qty_ticks);
        }
        if (is_exchange_final(ev.resulting_state)) {
            in_flight.mark_resolved_handle(ev.handle, ev.coid.view());
            if (fill_context) fill_context->remove(ev.coid.view());
        }
    }
}

}  // namespace hy
