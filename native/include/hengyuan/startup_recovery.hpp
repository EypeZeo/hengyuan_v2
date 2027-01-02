// SPDX-License-Identifier: proprietary
// startup_recovery.hpp — 批次 6 6b-0d: the process may not submit an order until it has recovered
// what the previous run left behind (外部复核 P0-06, verified: repopulate_in_flight_registry()/
// seed_position_truth() were referenced only from durable_audit_sink.hpp and its tests -- no
// process start path ever called them, and the 6b-1 harness ran on a fresh temp audit file every
// time, so it could not have recovered anything).
//
// After a crash the durable log can hold orders whose exchange state this process does not know
// (Submitting/Ambiguous) or knows only as of the crash (Accepted/PartialFill). Accepting a new
// intent before those are reconciled risks a duplicate order, an over-target position, or a wrong
// close. This header provides:
//
//   * StartupRecovery -- a small state machine, Bootstrapping -> Recovering -> Reconciling ->
//     Ready, with a sticky Degraded. It is driven by observations the caller gathers; it owns no
//     I/O. Degraded has NO way out on purpose: only a process restart (which re-runs the whole
//     recovery) clears it, and no confirmation prompt can override it.
//   * apply_recovery() -- registers every recovered order in the InFlightRegistry (keeping the
//     handle), queues it for the existing same-clientOrderId reconciliation (poll_once()), and
//     seeds PositionTruth WITHOUT double counting (see below).
//   * tally_recovered_orders() -- how many recovered orders are still unknown to this process.
//
// Double-count hazard, found by reading drain_reconcile_events(): fill deltas are measured against
// the shared OrderFillContext baseline. seed_position_truth() adds a recovered order's cumulative
// fill X to PositionTruth; if that order's baseline were left at 0, a later reconcile result
// "cumulative Y" would add all of Y on top -- X counted twice. apply_recovery() therefore aligns
// the baseline to X right after seeding (consume_delta(coid, X)), so only fills observed AFTER
// the crash are added.
//
// An order whose last durable frame is Intent was never sent (OrderSubmitPrepared is durable before the
// send), so the scan does not hand it over at all (DurableAuditSink::recovered_intent_orphans(), SUBMITPORT
// spec round 9): it is not registered in flight, not reconciled, and StartupRecovery never waits for it.
//
// What "Ready" does and does not mean: every recovered order is either finished or positively
// known to be live. A known-live resting order does NOT block Ready but does still count as in
// flight, so the planner's one-order-at-a-time rule keeps new intents suppressed while it rests.
// An order that stays unknown (or escalates to the operator) never reaches Ready -- it times out
// into Degraded.
//
// NOT here: how the audit HMAC key is provisioned for a persistent store. That is a keying
// decision (no production key ceremony exists in this codebase yet -- every existing tool uses
// fixture key material) and is deliberately left for the owner, see the plan's 6b-2 prerequisites.

#pragma once

#include <hengyuan/account_truth.hpp>
#include <hengyuan/durable_audit_sink.hpp>
#include <hengyuan/order_fill_context.hpp>
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/order_tracker.hpp>
#include <hengyuan/position_truth.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace hy {

enum class RunState : std::uint8_t {
    Bootstrapping = 0,  // waiting for clock sync + exchangeInfo (needed to scale recovered orders)
    Recovering = 1,     // durable log is healthy; recovered orders not yet applied
    Reconciling = 2,    // recovered orders applied; waiting for every one to be known
    Ready = 3,
    Degraded = 4,       // sticky; only a process restart clears it
};

enum class DegradedReason : std::uint8_t {
    None = 0,
    SinkNotOpen = 1,
    SinkFenced = 2,
    RecoveryScanFailed = 3,
    RepopulateIncomplete = 4,
    ReconcileTimeout = 5,
};

inline constexpr const char* run_state_name(RunState s) noexcept {
    switch (s) {
        case RunState::Bootstrapping: return "Bootstrapping";
        case RunState::Recovering: return "Recovering";
        case RunState::Reconciling: return "Reconciling";
        case RunState::Ready: return "Ready";
        case RunState::Degraded: return "Degraded";
    }
    return "?";
}

inline constexpr const char* degraded_reason_name(DegradedReason r) noexcept {
    switch (r) {
        case DegradedReason::None: return "None";
        case DegradedReason::SinkNotOpen: return "SinkNotOpen";
        case DegradedReason::SinkFenced: return "SinkFenced";
        case DegradedReason::RecoveryScanFailed: return "RecoveryScanFailed";
        case DegradedReason::RepopulateIncomplete: return "RepopulateIncomplete";
        case DegradedReason::ReconcileTimeout: return "ReconcileTimeout";
    }
    return "?";
}

// Everything the state machine looks at. Every default is fail-closed.
struct RecoveryObservation {
    // Environment (needed before recovered orders can be scaled / queried).
    bool clock_synced{false};
    bool exchange_info_loaded{false};
    // Durable log, as reported by the DurableAuditSink the caller constructed (construction runs
    // the recovery scan).
    bool sink_open{false};
    bool sink_fenced{true};
    RecoveryScanStatus scan_status{RecoveryScanStatus::IoError};
    // Result of apply_recovery().
    bool recovery_applied{false};
    std::size_t recovered_orders{0};
    std::size_t applied_orders{0};
    // From tally_recovered_orders(): recovered orders still unknown to this process.
    std::size_t unconfirmed_orders{0};
    // Live prerequisites for accepting intents.
    bool account_fresh{false};
    bool user_data_connected{false};
};

class StartupRecovery {
public:
    explicit StartupRecovery(std::int64_t reconcile_deadline_ms) noexcept
        : reconcile_deadline_ms_(reconcile_deadline_ms) {}

    RunState state() const noexcept { return state_; }
    DegradedReason degraded_reason() const noexcept { return reason_; }

    RunState update(const RecoveryObservation& obs, std::int64_t now_ms) noexcept {
        if (state_ == RunState::Degraded) return state_;  // sticky, by design

        // The durable log's health is checked in EVERY state, before anything else: nothing below
        // means anything if the log cannot be trusted or written.
        if (!obs.sink_open) return degrade(DegradedReason::SinkNotOpen);
        if (obs.sink_fenced) return degrade(DegradedReason::SinkFenced);
        if (obs.scan_status != RecoveryScanStatus::Clean &&
            obs.scan_status != RecoveryScanStatus::Recovered) {
            return degrade(DegradedReason::RecoveryScanFailed);
        }

        if (state_ == RunState::Bootstrapping) {
            if (!obs.clock_synced || !obs.exchange_info_loaded) return state_;
            state_ = RunState::Recovering;
        }
        if (state_ == RunState::Recovering) {
            if (!obs.recovery_applied) return state_;
            if (obs.applied_orders < obs.recovered_orders) {
                return degrade(DegradedReason::RepopulateIncomplete);
            }
            state_ = RunState::Reconciling;
            reconciling_since_ms_ = now_ms;
        }
        if (state_ == RunState::Reconciling) {
            if (obs.unconfirmed_orders > 0) {
                if (now_ms - reconciling_since_ms_ > reconcile_deadline_ms_) {
                    return degrade(DegradedReason::ReconcileTimeout);
                }
                return state_;
            }
            if (!obs.account_fresh || !obs.user_data_connected) return state_;
            state_ = RunState::Ready;
        }
        return state_;
    }

    // Ready is necessary, not sufficient: the live prerequisites must also hold RIGHT NOW, so a
    // dropped user-data stream or a stale account snapshot switches submission off again without
    // any state transition.
    bool submit_enabled(const RecoveryObservation& latest) const noexcept {
        return state_ == RunState::Ready && latest.sink_open && !latest.sink_fenced &&
               latest.clock_synced && latest.account_fresh && latest.user_data_connected;
    }

private:
    RunState degrade(DegradedReason r) noexcept {
        state_ = RunState::Degraded;
        reason_ = r;
        return state_;
    }

    RunState state_{RunState::Bootstrapping};
    DegradedReason reason_{DegradedReason::None};
    std::int64_t reconcile_deadline_ms_;
    std::int64_t reconciling_since_ms_{0};
};

struct RecoveryApplyResult {
    std::size_t recovered{0};  // checkpoints found in the durable log
    std::size_t applied{0};    // registered + baseline-aligned + queued for reconciliation
    bool ok() const noexcept { return applied == recovered; }
};

// Applies every recovered checkpoint. `rules_for(symbol_id)` must return that symbol's current
// SymbolRules (SymbolRegistry::current_rules()); rules_version == 0 means "unknown symbol" and
// stops the application (fail-closed: the order cannot be scaled). Stops at the first failure;
// the caller's StartupRecovery then degrades on applied < recovered.
//
// `now_wall_ms` (R-10 / L-30) is the wall clock in ms, or OrderRecord::kClockUnset when the caller has
// none. It lets an Ambiguous order keep the durable time it first became uncertain as its wall anchor
// (see checkpoint_to_order_record()), so the restart does not reset the unresolved time.
template <typename RulesLookup>
inline RecoveryApplyResult apply_recovery(std::span<const OrderRecoveryCheckpoint> checkpoints,
                                           InFlightRegistry& in_flight, ToReconcileRing& to_reconcile,
                                           PositionTruth& position_truth, OrderFillContext& fill_context,
                                           RulesLookup&& rules_for,
                                           std::int64_t now_wall_ms = OrderRecord::kClockUnset) noexcept {
    RecoveryApplyResult r;
    r.recovered = checkpoints.size();
    for (const OrderRecoveryCheckpoint& cp : checkpoints) {
        const std::string_view coid = cp.client_order_id.view();

        SymbolRules rules = rules_for(cp.symbol_id);
        if (rules.rules_version == 0) break;
        if (cp.pending_cancel.present()) {
            if (rules.symbol[kSymbolNameLen - 1] != '\0' ||
                rules.symbol_name() != std::string_view(cp.pending_cancel.symbol)) break;
            cp.pending_cancel.apply_rules(rules);
        }

        // A Live order with no pending cancel and a trustworthy exchange id may be asked about by symbol.
        // The audit log records only symbol_id, so the exchange symbol and the scales used to parse the
        // answer come from `rules` (the registry's current rules -- the same assumption fill_context.track()
        // below makes). Without them the recovered OrderRecord has an empty rules_snapshot_at_submit.symbol,
        // query_order_impl() answers NotSent forever and the order can never be resolved. A DryRun order
        // never reached an exchange and a conflicting exchange id cannot be trusted: both stay without a
        // symbol, hence never queried. A pending-cancel order already carries its own submit-time symbol and
        // scales (checkpoint_to_order_record() applies them), which must not be overwritten.
        const bool queryable_live = cp.mode == ExecutionMode::Live && !cp.pending_cancel.present() &&
                                    !cp.exchange_order_id_conflict && rules.symbol[kSymbolNameLen - 1] == '\0';

        // register_submit_handle(), not repopulate_in_flight_registry(): the reconcile ring needs
        // the handle so drain_reconcile_events() can release the slot when the order finishes.
        const InFlightHandle handle = in_flight.register_submit_handle(coid);
        if (!handle.valid()) break;

        if (!fill_context.track(coid, cp.symbol_id, cp.side, rules.price_scale, rules.qty_scale,
                                 rules.quote_scale, cp.intended_qty_ticks,
                                 queryable_live ? rules.symbol_name() : std::string_view{},
                                 cp.intended_price_ticks, cp.order_type)) {
            break;
        }
        // M4 (order_durable_path.hpp): what the durable log holds for this order is exactly what the scan just reported -- except that an Ambiguous
        // checkpoint may be a last frame of Submitting (the scan remaps it), which the ABI-pinned checkpoint cannot say. shadow_of_recovered() keeps
        // that doubt, and the first frame any writer makes durable for the order resolves it.
        (void)fill_context.seed_shadow(coid, shadow_of_recovered(cp.resulting_state, cp.filled_qty_ticks), cp.exchange_order_id);

        // Seed, then align the shared baseline to what was just seeded (see this file's header
        // comment on the double-count hazard). consume_delta()'s return value is the amount just
        // seeded -- deliberately discarded, it must not be applied a second time.
        seed_position_truth(position_truth, std::span<const OrderRecoveryCheckpoint>(&cp, 1));
        if (cp.filled_qty_ticks > 0) (void)fill_context.consume_delta(coid, cp.filled_qty_ticks);

        OrderRecord recovered_record = checkpoint_to_order_record(cp, now_wall_ms);
        if (queryable_live) recovered_record.rules_snapshot_at_submit = rules;
        if (!to_reconcile.try_push(ReconcileIngress{handle, recovered_record})) break;
        ++r.applied;
    }
    return r;
}

struct RecoveredOrderTally {
    std::size_t total{0};
    std::size_t resolved{0};    // no longer in flight: reached an exchange-final state
    std::size_t known_live{0};  // in flight, positively known live (Accepted / PartialFill)
    std::size_t unconfirmed{0}; // everything else -- still unknown to this process
};

// Classifies each recovered order from what this process can see now. "Unconfirmed" deliberately
// includes an order that is in flight but no longer tracked by `tracker`: that is either a
// not-yet-ingested reconcile request or an order poll_once() escalated to the operator, and
// neither may count as known. (The tracker's own records are reconcile-thread-owned; call this
// from the thread that runs poll_once(), as the harness main loop does.)
inline RecoveredOrderTally tally_recovered_orders(const InFlightRegistry& in_flight, OrderTracker& tracker,
                                                    std::span<const OrderRecoveryCheckpoint> checkpoints) noexcept {
    RecoveredOrderTally t;
    t.total = checkpoints.size();
    for (const OrderRecoveryCheckpoint& cp : checkpoints) {
        const std::string_view coid = cp.client_order_id.view();
        if (!in_flight.is_in_flight(coid)) {
            ++t.resolved;
            continue;
        }
        bool tracked = false;
        OrderState state = OrderState::Ambiguous;
        tracker.for_each_active([&](InFlightHandle, OrderRecord& record, std::int64_t) {
            if (record.client_order_id.view() == coid) {
                tracked = true;
                state = record.state;
            }
        });
        if (tracked && !cp.pending_cancel.present() &&
            (state == OrderState::Accepted || state == OrderState::PartialFill)) {
            ++t.known_live;
        } else {
            ++t.unconfirmed;
        }
    }
    return t;
}

// The same tally for a process with TWO threads (private-stream migration M5a). tally_recovered_orders() above needs the in-flight registry and the
// tracker at once, and they belong to different threads: the registry is plain memory of the hot thread (it has no atomics -- the reconcile thread
// must never read it), the tracker is the reconcile thread's. This variant reads only what the hot thread owns: the registry, and the order fill
// context whose DurableShadow says what the durable log holds for each order (M4) -- updated, after the durable ACK, by every writer of order frames,
// the reconcile publisher's resolutions and escalations included. So no value crosses a thread boundary and nothing new is published.
//
//   not in flight                                        -> resolved   (the slot was released: the order reached an exchange-final state)
//   in flight, shadow exchange-final                     -> resolved   (the log already says so; the slot waits for the REST confirmation)
//   in flight, shadow Accepted / PartialFill             -> known_live
//   in flight, anything else, or no context entry at all -> unconfirmed (Ambiguous, Submitting, EscalatedToOperator, ...: the fate is unknown to
//                                                           this process -- an escalated order stays unconfirmed for good, as in the tracker variant)
//
// The two differ in one place, on purpose: an order recovered as Accepted is known_live here from the start, where the tracker variant counts it
// unconfirmed until the reconcile thread has ingested it. That cannot let an order out early: the barrier's sweep (barrier_sweep.hpp) asks about every
// tracked order, the recovered ones included, before the barrier is Reconciled, and Reconciled is a separate condition of submitting.
inline RecoveredOrderTally tally_recovered_orders_by_shadow(const InFlightRegistry& in_flight, const OrderFillContext& fill_context,
                                                            std::span<const OrderRecoveryCheckpoint> checkpoints) noexcept {
    RecoveredOrderTally t;
    t.total = checkpoints.size();
    for (const OrderRecoveryCheckpoint& cp : checkpoints) {
        const std::string_view coid = cp.client_order_id.view();
        if (!in_flight.is_in_flight(coid)) {
            ++t.resolved;
            continue;
        }
        const OrderFillContextEntry* entry = fill_context.find(coid);
        if (entry == nullptr) {
            ++t.unconfirmed;
            continue;
        }
        const OrderState state = entry->shadow.state;
        if (is_exchange_final(state)) {
            ++t.resolved;
        } else if (!cp.pending_cancel.present() && (state == OrderState::Accepted || state == OrderState::PartialFill)) {
            ++t.known_live;
        } else {
            ++t.unconfirmed;
        }
    }
    return t;
}

}  // namespace hy
