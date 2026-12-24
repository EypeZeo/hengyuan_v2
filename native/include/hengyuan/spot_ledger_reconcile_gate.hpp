// SPDX-License-Identifier: proprietary
// spot_ledger_reconcile_gate.hpp -- LEDGER-01: the ledger-versus-exchange balance check, as a gate on increasing risk.
//
// The task text says: the ledger's quantities are compared with the exchange's authoritative balance snapshot, within one asset quantum, and a
// difference raises an alarm AND blocks operations that increase risk. reconcile_spot_ledger_balances() (spot_ledger_reconciler.hpp) does the
// comparison; this gate decides WHEN to compare and what a result means:
//   * The ledger is never touched. A snapshot is only ever compared with what the ledger already holds -- no balance is read back into it, and
//     no difference is absorbed (deposits, withdrawals and anything else the ledger does not carry stay a mismatch until an operator explains it).
//   * Fail closed. The gate starts Unverified. Only a comparison that came out consistent opens it; an unreadable opening snapshot, an
//     unhealthy ledger store or an unconfirmed append closes it at once; a mismatch closes it. It opens again only through a later consistent
//     comparison, so a mismatch that does not go away (a deposit, say) keeps it closed for the life of the process.
//   * Every snapshot is compared once, whether or not an order of this process is still in flight. The comparison is on totals (free plus
//     locked), so an order resting on the exchange moves balance between free and locked and changes no total: it cannot read as a mismatch. The
//     comparison used to wait for a quiet point (no order in flight); a resting order can keep that from ever coming, and the previous verdict
//     then stood unchecked for as long as the order rested. Now the first difference closes the gate at once, with no second snapshot as grace;
//     the next consistent snapshot opens it again. The cost is the gap described in the last point but one.
//   * A snapshot is compared only if its fetch began after the ledger last changed. The user-data stream is faster than the periodic account
//     fetch, so a snapshot requested before a fill was booked still shows the balances from before it, and compared with a ledger that has the
//     fill it reads as a mismatch (seen on Testnet, 2026-12-06: one transient block after a SELL, cleared by the next snapshot). The gate watches
//     the ledger's event count, notes the steady-clock reading at which it changed, and defers a snapshot whose own stamp (the steady-clock reading
//     its fetch started at, the same clock) is not later: a request that started after the ledger booked the fill is answered by an exchange that
//     has already processed it. The exchange's event times are a different clock and are not used. The ledger's state when the gate first looks
//     (a restart recovered it) counts as already seen. While deferring, the previous verdict stands, but not for long: a ledger change that no
//     snapshot has answered for kReconcileMaxDeferMs closes the gate (SnapshotBehindLedger) until one does. The bound is looked at on every call.
//   * The opposite gap (the snapshot already holds a fill the ledger has not received yet) is not told apart from a real difference here: it
//     needs the order side's completion, which this gate does not have. It closes the gate (BalanceMismatch) until the next snapshot, the safe
//     direction; with an order in flight this can happen after any fill, and costs a short block, not a missed difference.
//   * When a comparison closes the gate on a difference, the gate can also say whether the difference could be fill(s) of orders still in flight that the
//     ledger has not received (spot_ledger_inflight_bounds.hpp: a label for the operator, in the status line and in a counter). It never changes what
//     the gate does: the gate is closed either way, and a deposit of the right size and sign carries the same label.
//   * The order side (spot_ledger_order_side.hpp), when a source is given: on a difference the gate asks the exchange what each order that may still fill
//     has filled and sets it against what the ledger posted. If the exchange shows fills the ledger lacks and the difference fits them, the reason is
//     LedgerBehindOrders (a ledger that is behind, expected to end when the stream delivers); if that is still so after kReconcileMaxDeferMs, it is
//     FillNotDelivered (a fill the stream never delivered). Every other outcome -- the orders agree, the ledger is ahead of them, the difference does
//     not fit, no answer -- is BalanceMismatch, as before. All of them block; none lets anything through, and the ledger is not written from them.
//   * The one snapshot that equals the opening snapshot, with nothing in the ledger, is the baseline itself and counts as consistent: without
//     this the first order would wait for the second account snapshot.
//   * The order side of reconcile_spot_ledger() is not used: the order tracker holds in-flight orders only (a completed order is released), so
//     a complete lifecycle view does not exist and every completed order would read as unknown. A fill the ledger missed changes a balance, and the
//     balance comparison sees it.
//
// Single-threaded: the harness loop thread calls update() and reads blocks_risk_increase().

#pragma once

#include <hengyuan/account_truth.hpp>
#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/spot_ledger_inflight_bounds.hpp>
#include <hengyuan/spot_ledger_order_side.hpp>
#include <hengyuan/spot_ledger_reconciler.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace hy {

// One asset quantum: the exchange reports balances at 8 decimals (kBalanceScale), so one tick.
inline constexpr std::int64_t kLedgerReconcileToleranceTicks = 1;

// How long a ledger change may wait for a snapshot that was fetched after it (the account freshness window, ExposureLimits::freshness_max_age_ms).
inline constexpr std::int64_t kReconcileMaxDeferMs = 30'000;

enum class ReconcileGateState : std::uint8_t {
    Unverified,  // no comparison has come out consistent yet
    Verified,    // the last comparison was consistent
    Blocked,     // the last comparison found a difference, or the ledger cannot be trusted
};

enum class ReconcileGateReason : std::uint8_t {
    None,
    NotYetCompared,
    LedgerUnhealthy,    // the store is not Ready or an append was not confirmed durable
    OpeningUnreadable,  // the opening snapshot could not be read back
    BalanceMismatch,    // the comparison produced at least one difference
    SnapshotBehindLedger,  // a ledger change has gone kReconcileMaxDeferMs without a snapshot fetched after it
    LedgerBehindOrders,    // the exchange's order records show fills the ledger has not received, and the difference fits them
    FillNotDelivered,      // ... and it has stayed so for kReconcileMaxDeferMs: a fill the stream did not deliver
};

[[nodiscard]] constexpr const char* reconcile_gate_state_name(ReconcileGateState state) noexcept {
    switch (state) {
        case ReconcileGateState::Unverified: return "unverified";
        case ReconcileGateState::Verified: return "verified";
        case ReconcileGateState::Blocked: return "blocked";
    }
    return "?";
}

[[nodiscard]] constexpr const char* reconcile_gate_reason_name(ReconcileGateReason reason) noexcept {
    switch (reason) {
        case ReconcileGateReason::None: return "none";
        case ReconcileGateReason::NotYetCompared: return "not_yet_compared";
        case ReconcileGateReason::LedgerUnhealthy: return "ledger_unhealthy";
        case ReconcileGateReason::OpeningUnreadable: return "opening_unreadable";
        case ReconcileGateReason::BalanceMismatch: return "balance_mismatch";
        case ReconcileGateReason::SnapshotBehindLedger: return "snapshot_behind_ledger";
        case ReconcileGateReason::LedgerBehindOrders: return "ledger_behind_orders";
        case ReconcileGateReason::FillNotDelivered: return "fill_not_delivered";
    }
    return "?";
}

class SpotLedgerReconcileGate {
public:
    [[nodiscard]] bool blocks_risk_increase() const noexcept { return state_ != ReconcileGateState::Verified; }
    [[nodiscard]] ReconcileGateState state() const noexcept { return state_; }
    [[nodiscard]] ReconcileGateReason reason() const noexcept { return reason_; }
    [[nodiscard]] std::uint64_t comparisons() const noexcept { return comparisons_; }
    [[nodiscard]] std::size_t last_differences() const noexcept { return last_differences_; }
    // Snapshots that were not compared because their fetch began before the ledger last changed (each counted once).
    [[nodiscard]] std::uint64_t deferrals() const noexcept { return deferrals_; }
    // The last comparison closed the gate on a difference that could be fills of orders in flight (a label only; see above). False when the last
    // comparison was consistent, when no bounds source was given, or when the difference does not fit.
    [[nodiscard]] bool last_mismatch_fits_in_flight_fill() const noexcept { return mismatch_in_flight_; }
    // Comparisons that closed the gate on a difference carrying that label, in total.
    [[nodiscard]] std::uint64_t in_flight_labelled_mismatches() const noexcept { return in_flight_labelled_; }
    // What the order side said about the last difference (OrderSideVerdict::NoEvidence when no source was given or the last comparison was consistent),
    // and how many times a source was asked.
    [[nodiscard]] OrderSideVerdict last_order_side_verdict() const noexcept { return order_side_verdict_; }
    [[nodiscard]] std::uint64_t order_side_queries() const noexcept { return order_side_asked_; }
    // The first difference of the last comparison, for the operator to read (meaningful when last_differences() > 0). A ledger asset the account
    // scope does not carry (a commission paid in BNB when the scope is BTC and USDT) shows up here as that asset with actual 0.
    [[nodiscard]] LedgerDiscrepancyKind first_kind() const noexcept { return first_kind_; }
    [[nodiscard]] const char* first_subject() const noexcept { return first_subject_; }
    [[nodiscard]] std::int64_t first_expected() const noexcept { return first_expected_; }
    [[nodiscard]] std::int64_t first_actual() const noexcept { return first_actual_; }

    // `current` is the latest authoritative account snapshot (nullptr until there is one); `ledger_healthy` is the feeder's healthy();
    // `steady_now_ms` is the steady-clock reading of this loop pass -- the clock the snapshot's own stamp is read from. Returns true when the state
    // or the reason changed (the caller prints that).
    // `in_flight` (optional) is asked for the orders that may still fill, only when a comparison found a difference, to label it.
    // `order_side` (optional) is asked, in the same circumstance, what the exchange says each of them has filled; it may block (a REST query).
    bool update(DurableSpotLedgerStore& store, const AccountSnapshot* current, bool ledger_healthy, std::int64_t steady_now_ms,
                const InFlightBoundsSource& in_flight = InFlightBoundsSource{},
                const OrderSideSource& order_side = OrderSideSource{}) noexcept {
        const ReconcileGateState before_state = state_;
        const ReconcileGateReason before_reason = reason_;
        step(store, current, ledger_healthy, steady_now_ms, in_flight, order_side);
        return state_ != before_state || reason_ != before_reason;
    }

private:
    void set(ReconcileGateState state, ReconcileGateReason reason) noexcept {
        state_ = state;
        reason_ = reason;
    }

    void step(DurableSpotLedgerStore& store, const AccountSnapshot* current, bool ledger_healthy, std::int64_t steady_now_ms,
              const InFlightBoundsSource& in_flight, const OrderSideSource& order_side) noexcept {
        if (!ledger_healthy || store.status() != DurableLedgerStatus::Ready) {
            set(ReconcileGateState::Blocked, ReconcileGateReason::LedgerUnhealthy);
            return;
        }
        observe_ledger_changes(store, steady_now_ms);
        if (!opening_loaded_) {
            if (store.opening_snapshot(opening_) != OpeningReadResult::Ok) {
                set(ReconcileGateState::Blocked, ReconcileGateReason::OpeningUnreadable);
                return;
            }
            opening_loaded_ = true;
            if (state_ == ReconcileGateState::Blocked && reason_ == ReconcileGateReason::OpeningUnreadable) {
                set(ReconcileGateState::Unverified, ReconcileGateReason::NotYetCompared);
            }
        }
        // A ledger that has been behind the exchange's orders for longer than a stream needs to deliver is not waiting for the stream any more. Looked at
        // on every call, like the bound on a snapshot that is behind the ledger.
        if (reason_ == ReconcileGateReason::LedgerBehindOrders && steady_now_ms - lag_since_ms_ > kReconcileMaxDeferMs) {
            set(ReconcileGateState::Blocked, ReconcileGateReason::FillNotDelivered);
        }
        if (current == nullptr) return;
        const std::int64_t stamp = current->timestamp_ms();
        const bool already_compared = compared_any_ && stamp == last_stamp_;
        if (!already_compared && stamp <= last_change_ms_) {
            // The snapshot was requested before the ledger booked its latest change: it may still show the balances from before it.
            if (stamp != last_deferred_stamp_) {
                last_deferred_stamp_ = stamp;
                ++deferrals_;
            }
        }
        if (already_compared || stamp <= last_change_ms_) {
            if (change_pending_ && steady_now_ms - pending_since_ms_ > kReconcileMaxDeferMs) {
                set(ReconcileGateState::Blocked, ReconcileGateReason::SnapshotBehindLedger);
            }
            return;
        }
        compared_any_ = true;
        last_stamp_ = stamp;
        change_pending_ = false;
        ++comparisons_;
        mismatch_in_flight_ = false;
        order_side_verdict_ = OrderSideVerdict::NoEvidence;
        if (stamp == opening_.timestamp_ms() && store.projection().event_count() == 0) {
            last_differences_ = 0;
            first_subject_[0] = '\0';
            set(ReconcileGateState::Verified, ReconcileGateReason::None);
            return;
        }
        const LedgerReconciliationReport report =
            reconcile_spot_ledger_balances(store.projection(), opening_, *current, kLedgerReconcileToleranceTicks);
        last_differences_ = report.total;
        remember_first(report);
        if (report.block_risk_increase()) {
            label_mismatch(report, in_flight);
            block_on_difference(report, order_side, steady_now_ms);
        } else {
            set(ReconcileGateState::Verified, ReconcileGateReason::None);
        }
    }

    // The difference closes the gate; the order side only chooses the reason. A report that is not a balance difference at all (a missing snapshot, a
    // baseline) is not put to the exchange.
    void block_on_difference(const LedgerReconciliationReport& report, const OrderSideSource& order_side, std::int64_t steady_now_ms) noexcept {
        OrderSideVerdict verdict = OrderSideVerdict::NoEvidence;
        if (order_side.valid() && report.balances_checked) {
            ++order_side_asked_;
            OrderSideEvidence evidence{};
            if (order_side.fill(evidence)) verdict = classify_against_order_side(report, evidence);
        }
        order_side_verdict_ = verdict;
        if (verdict != OrderSideVerdict::LedgerBehindFits) {
            set(ReconcileGateState::Blocked, ReconcileGateReason::BalanceMismatch);
            return;
        }
        // An episode of lag keeps the time it began at; once it has escalated it stays escalated until a comparison comes out consistent.
        if (reason_ == ReconcileGateReason::FillNotDelivered) return;
        if (reason_ != ReconcileGateReason::LedgerBehindOrders) lag_since_ms_ = steady_now_ms;
        if (steady_now_ms - lag_since_ms_ > kReconcileMaxDeferMs) {
            set(ReconcileGateState::Blocked, ReconcileGateReason::FillNotDelivered);
        } else {
            set(ReconcileGateState::Blocked, ReconcileGateReason::LedgerBehindOrders);
        }
    }

    // Only a label: asks which orders could still fill, and whether the difference fits what they could account for.
    void label_mismatch(const LedgerReconciliationReport& report, const InFlightBoundsSource& in_flight) noexcept {
        if (!in_flight.valid()) return;
        InFlightFillBounds bounds{};
        if (!in_flight.fill(bounds)) return;
        mismatch_in_flight_ = mismatch_could_be_in_flight_fill(report, bounds);
        if (mismatch_in_flight_) ++in_flight_labelled_;
    }

    // The ledger's event count is the gate's view of "the ledger changed". The first look only records it (a ledger a restart recovered is not a
    // change); every later difference stamps the steady-clock reading and starts the clock of the bound if no change is already waiting.
    void observe_ledger_changes(const DurableSpotLedgerStore& store, std::int64_t steady_now_ms) noexcept {
        const std::uint64_t events = static_cast<std::uint64_t>(store.projection().event_count());
        if (!events_known_) {
            events_known_ = true;
            events_seen_ = events;
            return;
        }
        if (events == events_seen_) return;
        events_seen_ = events;
        last_change_ms_ = steady_now_ms;
        if (!change_pending_) {
            change_pending_ = true;
            pending_since_ms_ = steady_now_ms;
        }
    }

    void remember_first(const LedgerReconciliationReport& report) noexcept {
        first_subject_[0] = '\0';
        first_expected_ = 0;
        first_actual_ = 0;
        if (report.count == 0) return;
        const LedgerDiscrepancy& first = report.discrepancies[0];
        first_kind_ = first.kind;
        std::memcpy(first_subject_, first.subject, sizeof(first_subject_));
        first_expected_ = first.expected;
        first_actual_ = first.actual;
    }

    ReconcileGateState state_{ReconcileGateState::Unverified};
    ReconcileGateReason reason_{ReconcileGateReason::NotYetCompared};
    AccountSnapshot opening_{};
    bool opening_loaded_{false};
    bool compared_any_{false};
    std::int64_t last_stamp_{0};
    bool events_known_{false};
    std::uint64_t events_seen_{0};
    std::int64_t last_change_ms_{std::numeric_limits<std::int64_t>::min()};  // steady-clock reading when the ledger last changed
    bool change_pending_{false};  // a change that no compared snapshot has answered yet
    std::int64_t pending_since_ms_{0};
    std::int64_t last_deferred_stamp_{0};
    std::uint64_t deferrals_{0};
    bool mismatch_in_flight_{false};
    std::uint64_t in_flight_labelled_{0};
    OrderSideVerdict order_side_verdict_{OrderSideVerdict::NoEvidence};
    std::uint64_t order_side_asked_{0};
    std::int64_t lag_since_ms_{0};  // steady-clock reading at which the current LedgerBehindOrders episode began
    std::uint64_t comparisons_{0};
    std::size_t last_differences_{0};
    LedgerDiscrepancyKind first_kind_{LedgerDiscrepancyKind::BalanceMismatch};
    char first_subject_[kReconSubjectLen]{};
    std::int64_t first_expected_{0};
    std::int64_t first_actual_{0};
};

}  // namespace hy
