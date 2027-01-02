// SPDX-License-Identifier: proprietary
// live_submit_orchestrator.hpp — D12-9 minimal live submit path orchestrator.
//
// Governance: L1 (orchestration logic + gate chain, no network).
// Actual HTTP POST is injected via SubmitPort (L5 runtime provides real impl).
//
// ADR-019 D1–D12 gate chain enforced in sequence:
//   1. Audit sink available (D10)
//   2. Kill switch Normal (D3 清单 B-1, D9)
//  2b. SubmitReadyToken (private-stream migration M3a, submit_readiness.hpp): the startup recovery is Ready, the private user-data stream is a
//      connected, verified subscription that has been swept (ReconnectBarrier Reconciled), a signing timestamp can be issued. Unwired = refused.
//      Placed after 1 and 2 so the audit sink can record a refusal and the kill-switch gate keeps its own observable value.
//   3. Dry-run evidence 4/4 + consistent build (D11)
//   4. Signer ready (D3 清单 B-5)
//   5. Depth synced (D3 清单 B-3)
//   6. Pre-trade validation: symbol + price/qty/step + notional + exposure (D7)
//   7. Account truth fresh (D6)
//   8. Rate limit pre-check, non-consuming (D5)
//   9. Generate idempotent clientOrderId (D8)
//  10. Audit: OrderIntentCreated
//  11. Operator CONFIRM with bound summary (D3 M3)
//  12. Submit port valid
//  12b. In-flight / idempotency guard (D8 M6, no blind retry)
//  12c. Rate limit actual charge, right before the network call (D5)
//  12d. Durable Prepared acknowledgement and transition to Submitting
//  12e. Final readiness, order and resource checks, followed by one atomic send claim
//  13. Audit: OrderSubmitted → SubmitPort::submit() → handle result
//  14. Result routing: Accepted/Rejected/Ambiguous→reconcile/escalate (D8 M6)
//
// Any gate FAIL → fail-closed, no submit, audit the rejection.

#pragma once

#include <hengyuan/account_truth.hpp>
#include <hengyuan/audit_trail.hpp>
#include <hengyuan/binance_user_data_event.hpp>
#include <hengyuan/dry_run_evidence.hpp>
#include <hengyuan/durable_audit_sink.hpp>
#include <hengyuan/durable_order_audit_port.hpp>
#include <hengyuan/exit_safety.hpp>
#include <hengyuan/kill_switch.hpp>
#include <hengyuan/late_fill_alarm.hpp>
#include <hengyuan/never_sent_runtime_budget.hpp>
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/order_tracker.hpp>
#include <hengyuan/spot_rate_limit_budget.hpp>
#include <hengyuan/submit_readiness.hpp>
#include <hengyuan/sweep_pump.hpp>
#include <hengyuan/trade_scope_execution.hpp>
#include <hengyuan/transport_policy.hpp>

#include <chrono>
#include <limits>
#include <cstdint>
#include <cstdio>

namespace hy {

// --- Submit port (dependency injection for L5 runtime) ---

enum class SubmitOutcome : std::uint8_t {
    Accepted = 0,
    Rejected = 1,
    Timeout = 2,    // → Ambiguous (M6)
    NetworkError = 3,
    // SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md §4.1: exists for ABI/logging
    // symmetry with OrchestratorGate::SubmitStaleRulesVersion below. Gate 1 (top
    // of orchestrate_submit()) catches a stale rules_version BEFORE
    // SubmitPort::call() is ever invoked, so no SubmitFn implementation can
    // actually produce this value — see the defensive-only case in
    // orchestrate_submit()'s result-routing switch.
    //
    // = 5, not 4: matches the spec's own numbering exactly (spec line 780/789 —
    // RateLimited = 4 sits between NetworkError and this value there). Value 4
    // is deliberately left unclaimed here rather than "helpfully" renumbered to
    // the next free slot — RateLimited is out of scope for this round
    // (tools/spec_enum_diff.py tracks it as MISSING_IN_CODE, not a conflict).
    StaleRulesVersion = 5,
    // The port PROVES that no byte of this order was written: today only the 429/418 freeze says so (rest_rate_limit_freeze.hpp), checked right
    // before the write. The orchestrator closes the order as never sent on this answer, so a port that returns it for anything it is not sure of
    // turns an order that may exist into one nobody looks for. A failure that is merely "probably before the send" is NetworkError.
    // test_never_sent_guard.cpp pins who may return it.
    NotSent = 6,
};

struct SubmitResponse {
    SubmitOutcome outcome{SubmitOutcome::NetworkError};
    std::int64_t exchange_order_id{0};
    std::int32_t error_code{0};
    // TODO 1A.3: appended AFTER the three original fields, never inserted
    // earlier or reordered -- test_live_submit_orchestrator.cpp has 15+
    // existing `g_mock_response = {SubmitOutcome::X, id, code};` 3-arg
    // positional aggregate inits that must keep compiling unchanged (trailing
    // members default-init). Same discipline as QueryResult (§6 batch) and
    // OrderRecord (1A.2 batch).
    OrderState exchange_status{OrderState::Ambiguous};  // valid only when a
                                                          // real response body
                                                          // was parsed (§4.2)
    std::int64_t filled_qty_ticks{0};
    std::int64_t avg_fill_price_ticks{0};
    // Not populated: the private REST client reads Retry-After itself and keeps the
    // wait in RestRateLimitFreeze (rest_rate_limit_freeze.hpp, steady clock), and it
    // makes no UTC deadline up -- ABI reserved, like the identically-shaped
    // QueryResult::retry_after_* fields. retry_after_deadline_ms is ABSOLUTE
    // UTC wall-clock ms, never a steady-clock value, per spec §4.1.
    bool retry_after_present{false};
    std::int64_t retry_after_deadline_ms{0};
};

struct SubmitPort {
    // side + type are part of the ABI: a Binance POST /order is meaningless without
    // BUY/SELL and an order type. type is frozen to LIMIT for the first path but is
    // passed explicitly so the real runtime constructs the correct request.
    //
    // rules_snapshot (spec §2.1, round-5 P0): the caller's OWN captured
    // SymbolRules copy, not a fresh lookup — this is what actually closes the
    // TOCTOU window Gate 1 below only narrows. A real implementation must format
    // the wire request from THIS parameter alone, never from a second registry
    // read at send time.
    using SubmitFn = SubmitResponse(*)(
        const char* client_order_id,
        std::uint32_t symbol_id,
        OrderSide side,
        OrderType type,
        std::int64_t price_ticks,
        std::int64_t qty_ticks,
        const SymbolRules& rules_snapshot,
        void* user_data);

    // Lightweight, side-effect-free query (spec §2.1), deliberately separate
    // from SubmitFn so Gate 1 can call it before any audit write, CONFIRM
    // check, or in-flight registration. Never used for wire formatting.
    using CurrentRulesVersionFn = std::uint32_t(*)(void* user_data);

    // "Would fn refuse right now because the exchange answered 429/418 earlier?" Same kind of query: no side effect, no network.
    using SendsFrozenFn = bool(*)(void* user_data);

    SubmitFn fn{nullptr};
    void* user_data{nullptr};
    // Placed after the two original fields (not between them) so existing
    // 2-value aggregate-inits (`{fn, user_data}`) keep compiling unchanged and
    // keep defaulting to nullptr here -- a real implementation must supply this
    // explicitly to get real version-fencing instead of the fail-closed default.
    CurrentRulesVersionFn current_rules_version_fn{nullptr};
    // Appended last for the same reason. It only lets the orchestrator refuse an order before it writes frames for it; the refusal itself is fn's
    // (SubmitOutcome::NotSent), so a port without it (a mock) loses no protection. make_binance_submit_port() always sets it.
    SendsFrozenFn sends_frozen_fn{nullptr};

    SubmitResponse call(const char* coid, std::uint32_t sym,
                        OrderSide side, OrderType type,
                        std::int64_t price, std::int64_t qty,
                        const SymbolRules& rules_snapshot) const noexcept {
        if (!fn) return {SubmitOutcome::NetworkError, 0, -1};
        return fn(coid, sym, side, type, price, qty, rules_snapshot, user_data);
    }

    // 0 is reserved as "unknown/unavailable" and never matches a real
    // rules_version (account_truth.hpp's SymbolRules comment) -- a missing
    // function pointer therefore fails closed by construction: Gate 1 below
    // will see a mismatch against any real (non-zero) snapshot version.
    std::uint32_t current_rules_version() const noexcept {
        if (!current_rules_version_fn) return 0;
        return current_rules_version_fn(user_data);
    }

    bool sends_frozen() const noexcept { return sends_frozen_fn != nullptr && sends_frozen_fn(user_data); }

    bool is_valid() const noexcept { return fn != nullptr; }
};

// --- Durable order-audit port (dependency injection, mirrors SubmitPort) ---
//
// DurableOrderAuditPort itself lives in durable_order_audit_port.hpp (moved there verbatim by SAFE-03
// slice 1, so that order_tracker.hpp's ReconcileDurablePublisher can name the same type). The two
// adapters below plug a real DurableAuditSink into it, for the small number of tests and harnesses
// that need real file persistence.
inline AuditAppendResult durable_audit_sink_append_adapter(void* user_data, const AuditRecord& rec,
                                                            std::int64_t now_ms) noexcept {
    return static_cast<DurableAuditSink*>(user_data)->append_durable(rec, now_ms);
}
inline bool durable_audit_sink_fenced_adapter(void* user_data) noexcept {
    return static_cast<DurableAuditSink*>(user_data)->fenced();
}
// Q23 S6: the closure writer of the port, over DurableAuditSink::append_never_sent(). The sink decides whether it may write one at all
// (NeverSentWrites, default Disabled), so a port made over a default sink answers NotEnabled and nothing changes for it.
inline ClosureAppendResult durable_audit_sink_closure_adapter(void* user_data, const never_sent::ClosureTarget& target,
                                                              const AuditRecord& rec, std::int64_t now_ms) noexcept {
    const NeverSentAppend r = static_cast<DurableAuditSink*>(user_data)->append_never_sent(target, rec, now_ms);
    switch (r.status) {
        case NeverSentAppendStatus::Appended: return {ClosureAppendStatus::Appended, r.append};
        case NeverSentAppendStatus::AppendFailed: return {ClosureAppendStatus::Failed, r.append};
        case NeverSentAppendStatus::NotEnabled:
        case NeverSentAppendStatus::NotTradingOpen: return {ClosureAppendStatus::NotEnabled, r.append};
        case NeverSentAppendStatus::NotAttempted:
        case NeverSentAppendStatus::SinkFenced:
        case NeverSentAppendStatus::EmptyClientOrderId:
        case NeverSentAppendStatus::Refused: break;
    }
    return {ClosureAppendStatus::Refused, r.append};
}
inline DurableOrderAuditPort make_durable_order_audit_port(DurableAuditSink& sink) noexcept {
    return DurableOrderAuditPort{&durable_audit_sink_append_adapter, &durable_audit_sink_fenced_adapter, &sink,
                                 &durable_audit_sink_closure_adapter};
}

// --- Operator confirmation bound to an immutable order summary (ADR-019 D3 M3) ---
//
// A bare "confirmed=true" flag binds nothing: it cannot prove the operator approved
// THIS order. This structure binds the confirmation to the exact order parameters,
// a max-notional ceiling, and an expiry. The orchestrator refuses to submit unless
// every bound field matches the concrete order and the confirmation is unexpired.
struct OrderConfirmation {
    bool confirmed{false};
    std::uint32_t symbol_id{0};
    OrderSide side{OrderSide::Buy};
    OrderType type{OrderType::Limit};
    std::int64_t price_ticks{0};
    std::int64_t qty_ticks{0};
    std::int64_t max_notional{0};    // operator-approved ceiling (must be > 0 to authorize)
    std::int64_t valid_until_ms{0};  // confirmation expiry (inclusive)

    // Does this confirmation authorize the given concrete order at time now_ms?
    bool authorizes(std::uint32_t sym, OrderSide s, OrderType t,
                    std::int64_t price, std::int64_t qty,
                    std::int64_t notional, std::int64_t now_ms) const noexcept {
        return confirmed
            && symbol_id == sym
            && side == s
            && type == t
            && price_ticks == price
            && qty_ticks == qty
            && max_notional > 0
            && notional <= max_notional
            && now_ms <= valid_until_ms;
    }
};

// --- Orchestrator gate results ---

enum class OrchestratorGate : std::uint8_t {
    Passed = 0,
    AuditUnavailable = 1,
    KillSwitchNotNormal = 2,
    DryRunEvidenceIncomplete = 3,
    SignerNotReady = 4,
    DepthNotSynced = 5,
    PreTradeFailed = 6,
    AccountTruthStale = 7,
    RateLimitExhausted = 8,
    OperatorNotConfirmed = 9,
    SubmitPortInvalid = 10,
    SubmitRejected = 11,
    SubmitAmbiguous = 12,
    SubmitNetworkError = 13,
    SubmitAccepted = 14,  // success — not a failure gate
    ConfirmationMismatch = 15,       // confirmed=true but bound summary/expiry mismatch (F3)
    DuplicateInFlight = 16,          // client_order_id already submitted, no blind retry (F4)
    InFlightRegistryUnavailable = 17,  // no registry wired → fail-closed (F4)
    // SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md §2.2/§3 Gate 1: symbol registry
    // version fast-reject. Pure local comparison, no network, no audit write, no
    // state mutation. Deliberately positioned where the existing pre-trade
    // block already dereferences ctx.symbol_rules, NOT moved to literally the
    // top of orchestrate_submit() ahead of Audit/KillSwitch/DryRun/Signer/Depth
    // -- the spec's full gate-chain renumbering (transport-policy/
    // clock-freshness gates, audit-intent-before-CONFIRM reordering) is
    // separate, larger, not-yet-scoped follow-up work; this round is deliberately
    // limited to the fast-reject + snapshot-carrying mechanism only, so every
    // gate that runs before the pre-trade block is completely unaffected.
    //
    // TODO 1A.3: claimed now that submit_order()'s real response can actually
    // distinguish an immediate partial fill from an immediate full fill at
    // submit time (previously only ever reachable via reconciliation).
    // Assigned by target_state, not by "is_exchange_final() == true" blanket
    // logic -- SubmitFilled specifically means Filled, never a stand-in label
    // for "any terminal state reached from this branch."
    SubmitPartialFill = 18,
    SubmitFilled = 19,
    // = 31, appended below: SubmitExpired.
    // = 20 (SubmitRateLimited) remains deliberately unclaimed -- matches
    // SubmitOutcome::RateLimited's own still-unclaimed status (see above): a 429/418
    // answer to an order that was sent is a SubmitNetworkError (Ambiguous) like any
    // other non-200, and freezes the next requests inside the REST client.
    //
    // = 21, not 18: matches the spec's own numbering exactly (spec line
    // 835-842 — SubmitPartialFill=18, SubmitFilled=19, SubmitRateLimited=20 sit
    // between this file's existing values and this one there).
    SubmitStaleRulesVersion = 21,
    // SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md §3 (spec line 845): real durable
    // append to ctx.durable_audit was not Acked. Gate 5/9/13 (Intent/Prepared/
    // Outcome) all route here rather than getting distinct gate values -- the
    // spec's own design deliberately treats every durable-write failure the
    // same way (fail closed, no transition, no release), so a single value is
    // enough; docs/SPEC_INVARIANTS.md's Phase 3 section has the full reasoning.
    AuditWriteNotAcked = 22,
    // Private-stream migration M3a (design 5.4), appended after the spec's last value: Gate 2b found no SubmitReadyToken -- the readiness is not
    // wired, or the stream / startup recovery / clock / kill switch does not allow an order right now. OrchestratorResult::not_ready_reason says
    // which. Nothing was written to the durable log and nothing was sent.
    NotReady = 23,
    FinalAuthorizationRefused = 24,
    InFlightCapacityExceeded = 25,
    IntentOrphanBudgetExceeded = 26,
    TradeScopeNotAuthorized = 27,
    TradeScopeBudgetExhausted = 28,
    AccountPeriodNotAuthorized = 29,
    RestrictedExitNotAuthorized = 30,
    // An IOC order the exchange expired at once, with some of it filled or none. It is closed: nothing rests.
    SubmitExpired = 31,
};

struct OrchestratorResult {
    OrchestratorGate gate{OrchestratorGate::Passed};
    OrderRecord order{};
    PreTradeCheck pre_trade_detail{PreTradeCheck::Ok};
    // Readiness refusal at initial authorization or final claim; None otherwise.
    NotReadyReason not_ready_reason{NotReadyReason::None};
    // Appended (M3a). The stream generation the SubmitReadyToken rested on; 0 when no token was obtained (a call that stopped before Gate 2b).
    std::uint64_t ready_generation{0};
    // Appended acknowledges a durable NeverSent closure. Other statuses preserve
    // Intent (class A) or Submitting (class B). Failed may have reached disk.
    // NotAttempted means no closure was requested; gate retains the refusal cause.
    ClosureAppendStatus closure{ClosureAppendStatus::NotAttempted};
    std::optional<never_sent::Reason> final_refusal{};
    // SAFE-07a: the current cumulative in-memory alert mask, not a durable event. Zero when no budget is wired.
    std::uint8_t orphan_alert_mask{0};
};

// --- Orchestrator context (all dependencies injected) ---

inline std::int64_t submit_steady_now_ms(void*) noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct OrchestratorContext {
    using MonotonicNow = std::int64_t (*)(void*) noexcept;
    MonotonicNow monotonic_now{&submit_steady_now_ms};
    void* monotonic_clock{nullptr};
    std::int64_t authorization_ttl_ms{5000};
    // Gate inputs
    AuditRingSink* audit{nullptr};
    const KillSwitch* kill_switch{nullptr};
    const DryRunEvidenceChain* evidence{nullptr};
    bool signer_ready{false};
    bool depth_synced{false};
    SpotRateLimitTracker* rate_limiter{nullptr};
    OrderConfirmation confirmation{};       // F3: bound operator CONFIRM
    InFlightRegistry* in_flight{nullptr};   // F4: idempotency / no-blind-retry guard
    // Real durable-audit gate (spec §3/§6.2/§6.4). Value type, same injection
    // style as submit_port; unwired defaults to is_valid()==false, which fails
    // Gate 5 closed rather than silently skipping the durable-before-send check.
    DurableOrderAuditPort durable_audit{};
    // Q23 S6: the client order ids this context closed as never sent (the last few). Gate 9b refuses an id on this list BEFORE it writes an
    // Intent frame: a frame after a closure is Corrupt at the next start, and a refused order has no in-flight slot to keep that from
    // happening. Owned by the thread that owns the context; empty (so it changes nothing) until a closure has been tried.
    never_sent::RecentlyClosedIds recently_closed{};
    // SAFE-07a: optional for legacy/synthetic callers; a live PrivateStreamPipeline always wires its hot-side object.
    // The pointee belongs to the submit hot thread and outlives every context copy. It is never copied into the context.
    never_sent::IntentOrphanBudget* intent_orphan_budget{nullptr};

    // Reconcile/poll loop wiring (order_tracker.hpp). Both nullable and default
    // to nullptr for backward compatibility with existing callers/tests that
    // don't yet run a reconcile thread -- orchestrate_submit() behaves exactly
    // as before when either is unset. reconcile_events is drained at the top of
    // every call (piggy-backing on the hot thread's own cadence, not a separate
    // timer); to_reconcile receives {handle, order} for every order that leaves
    // this function Ambiguous, so the reconcile thread has something to poll.
    ToReconcileRing* to_reconcile{nullptr};
    ReconcileEventRing* reconcile_events{nullptr};
    // SAFE-03 slice 1 (audit P1-002): the durable-first publication state for reconcile_events. Owned by the
    // same thread that owns in_flight and OUTLIVING every call (it holds the one resolution that was popped
    // from the ring but not yet durably acknowledged, so it cannot be a per-call object: a caller that builds
    // a fresh OrchestratorContext per order must still point at one long-lived publisher). A resolution
    // reaches the audit ring, PositionTruth and the in-flight slot only after this publisher got its durable
    // ACK -- see ReconcileDurablePublisher (order_tracker.hpp). Bind it to the same sink as durable_audit: two
    // different sinks would split one order's frames across two logs, and neither would replay.
    //
    // Wiring reconcile_events WITHOUT this publisher is fail-closed: orchestrate_submit() does not drain the
    // ring at all (the resolutions wait in it, their slots stay held), because the only other choice is to
    // publish them to memory with no durable record -- exactly the ordering this field exists to forbid.
    ReconcileDurablePublisher* reconcile_durable{nullptr};

    // TODO 1A.4: WS user-data-stream event drain, same nullable/backward-compatible-default
    // convention as reconcile_events above -- unset means orchestrate_submit() behaves exactly
    // as before (no WS event draining).
    UserDataWsEventRing* user_data_events{nullptr};
    // Private-stream migration M4 (binance_user_data_event.hpp, design 6): the durable-first publisher of the execution reports drained from
    // user_data_events. Set, a report reaches PositionTruth and the audit ring only after its frame -- planned against the order's DurableShadow in
    // fill_context, which must then be wired too -- is durable, and what the log cannot take is refused and tells the barrier. Unset, the drain is the
    // memory-first one it always was: acceptable only where no durable sink exists (the sink-less demo harnesses, a test of the memory half). A process
    // that wires user_data_events and has a durable sink MUST wire this too -- test_order_durable_path_guard.cpp pins that for every production
    // construction. Owned by the hot/submit thread and outliving every call (it holds the observations that are not durable yet); bind it to the same sink
    // as durable_audit and reconcile_durable: one order's frames must not be split across two logs.
    UserDataDurablePublisher* user_data_durable{nullptr};

    // LEDGER-01: an optional, non-owning per-report observer (the spot ledger feeder). Unset, the drain behaves exactly as before. It runs on the draining
    // thread before any filter, so what it does is on this thread's latency; it must outlive every call.
    const UserDataFillTap* user_data_tap{nullptr};

    // D5 slice R4 (late_fill_alarm.hpp): the alarm for an execution report about an order an operator wrote off, built from the recovered store's
    // recovered_operator_resolved() list. Nullable, and unset means the drain above ignores such a report as it always did -- so a process that
    // recovered a non-empty list must wire it (nothing does yet: no process runs the live drain loop, M5; test_submit_readiness_guard.cpp pins
    // that nothing constructs one). Owned by the hot/submit thread and outliving every call. It must name the SAME KillSwitch as `kill_switch`
    // above (it trips that switch; Gate 2 then refuses the very call that drained the report).
    LateFillAlarm* late_fill{nullptr};

    // Private-stream migration M3a (submit_readiness.hpp). UNLIKE the nullable fields around it, an unset readiness does NOT mean "behave as before":
    // Gate 2b refuses every order (OrchestratorGate::NotReady, NotReadyReason::Unwired). Owned by the hot/submit thread and outliving every call (it
    // owns the ReconnectBarrier, whose state spans calls). The same barrier filters the user-data events drained above: once Reconciled(G), an event of
    // an older generation is dropped. test_submit_readiness_guard.cpp pins that every OrchestratorContext built under include/ and src/ sets it.
    SubmitReadiness* readiness{nullptr};

    // Scope mode requires the current grant from the pipeline's execution owner.
    std::optional<TradeScopeEpoch> trade_scope_epoch{};
    TradeScopeExecution* trade_scope{nullptr};
    bool trade_scope_required{false};
    bool restricted_exit{false};
    std::int64_t scope_reference_price_ticks{0};
    std::int64_t order_wall_ms{0};

    // Private-stream migration M3b (sweep_pump.hpp): the hot thread's side of the barrier sweep. Nullable like the fields around it: unset means
    // orchestrate_submit() does not move the sweep, and the barrier completes only if somebody else drives it (the synthetic readiness scripts the
    // whole exchange; a live process wires the pump, M5). Set, every call first refreshes the barrier and posts the sweep request if one is due, and
    // hands the reconcile drain a sink so a SweepDone marker reaches the barrier at the point the ring's order puts it. Owned by the hot/submit
    // thread, outliving every call, and built over the same SubmitReadiness as `readiness`.
    SweepPump* sweep{nullptr};

    // TODO 1A.3 follow-up (minimal PositionTruth). Nullable, defaults to
    // nullptr for the same backward-compatibility reason as to_reconcile/
    // reconcile_events above -- unset means orchestrate_submit() behaves
    // exactly as before (no PositionTruth updates). Owned by the same thread
    // that owns in_flight (position_truth.hpp's own THREAD OWNERSHIP note).
    PositionTruth* position_truth{nullptr};

    // TODO 1A.4 batch 2 (order_fill_context.hpp). Nullable, same backward-compatible-default
    // convention as position_truth above -- unset means this function's fill-application
    // behaves exactly as it did before this batch (direct apply_fill() with the "baseline is
    // always 0" assumption, unaware of any WS-observed partial fill for the same order). When
    // set, this is the SAME table drain_reconcile_events()/drain_user_data_events() also route
    // through, closing the cross-mechanism double-count hazard those functions' own comments
    // describe. track()/remove() are called at the exact same call sites as
    // ctx.in_flight->register_submit_handle()/mark_resolved() below -- see
    // order_fill_context.hpp's own header comment for the verified-exhaustive 3-call-site list.
    OrderFillContext* fill_context{nullptr};

    // Order parameters
    const SymbolRules* symbol_rules{nullptr};
    // Captured by value from *symbol_rules at the top of orchestrate_submit(),
    // before Gate 1's version fast-reject even runs -- see spec §2.2. This is
    // the ONE copy that travels all the way to SubmitPort::call(); nothing after
    // capture re-reads *symbol_rules. Caller-visible so tests/callers can
    // inspect what was actually captured, but callers should treat this as
    // orchestrate_submit()'s own working copy, not an input to set themselves.
    SymbolRules pre_trade_rules_snapshot{};
    const AccountSnapshot* account{nullptr};
    OrderSide side{OrderSide::Buy};
    OrderType order_type{OrderType::Limit};  // frozen (spec 6.8)
    std::string_view base_asset{};           // for sell-side balance check
    std::string_view quote_asset{};
    std::int64_t now_ms{0};
    ExposureLimits exposure_limits{};

    std::int64_t price_ticks{0};
    std::int64_t qty_ticks{0};
    std::uint32_t symbol_id{0};
    std::uint32_t sequence{0};

    // Runtime
    SubmitPort submit_port{};
    ExecutionMode mode{ExecutionMode::Live};

    // Binance request weight for POST /order
    std::uint32_t order_weight{1};
};

namespace detail {

[[nodiscard]] inline bool exit_orders_known(const OrchestratorContext& ctx, std::string_view submitting = {}) noexcept {
    if (!ctx.in_flight || !ctx.fill_context) return false;
    bool known = true;
    ctx.in_flight->visit_active([&](InFlightHandle, std::string_view id) noexcept {
        if (id == submitting) return true;
        const auto* entry = ctx.fill_context->find(id);
        known = entry && entry->exchange_order_id > 0 &&
                (entry->shadow.state == OrderState::Accepted || entry->shadow.state == OrderState::PartialFill);
        return known;
    });
    return known;
}

// The ONE place this file appends a frame of an order's life to the durable log (private-stream migration M4): the append and -- only after its ACK --
// the shadow of the order it belongs to (OrderFillContext::durable_acked()). What the planner of a LATER frame for the same order (order_durable_path.hpp,
// used by the WebSocket and the reconcile publishers) judges legality against has to be what the log holds, so a frame that does not go through here is a
// frame the shadow never hears about, and the next one planned from it can be illegal. Same condition as the six call sites had before it existed: no
// valid port, or an append that was not acknowledged, is a failure and moves nothing. test_order_durable_path_guard.cpp pins that no other append_durable()
// call is left in this file. The Intent frame (Gate 10b) is acknowledged before the order is tracked, so its shadow update is a no-op: track() starts the
// shadow at Intent, which is what that frame says.
[[nodiscard]] inline bool append_order_frame(OrchestratorContext& ctx, const AuditRecord& ar) noexcept {
    if (!ctx.durable_audit.is_valid()) [[unlikely]] return false;
    const auto time = account_risk_audit::is_account_prepared(ar.event_type)
                          ? ar.timestamp_ms : (ctx.order_wall_ms > 0 ? ctx.order_wall_ms : ctx.now_ms);
    if (!ctx.durable_audit.append_durable(ar, time).acked()) [[unlikely]] return false;
    if (ctx.fill_context != nullptr) {
        ctx.fill_context->durable_acked(std::string_view(ar.client_order_id), ar.resulting_state, ar.filled_qty_ticks,
                                        ar.exchange_order_id);
    }
    return true;
}

// The owner closes an Intent or Prepared attempt only before claiming send authority.
// Acknowledgement permits the state transition; failure may have reached disk and
// preserves resources. Generated identities remain protected in the durable sink.
[[nodiscard]] inline ClosureAppendStatus close_never_sent(OrchestratorContext& ctx, const AuditRecord& intent,
                                                           never_sent::Reason reason, OrderRecord& order) noexcept {
    auto target = never_sent::class_a_target_of(intent);
    target.state = order.state;
    const auto time = ctx.order_wall_ms > 0 ? ctx.order_wall_ms : ctx.now_ms;
    const ClosureAppendResult r = ctx.durable_audit.append_never_sent(
        target, never_sent::class_a_closure_of(intent, reason, time), time);
    if (r.status == ClosureAppendStatus::Appended || r.status == ClosureAppendStatus::Failed) {
        ctx.recently_closed.remember(std::string_view(intent.client_order_id));
    }
    if (r.status == ClosureAppendStatus::Appended) order.transition_to(OrderState::NeverSent);
    return r.status;
}

// Class A alone can leave an Intent orphan. Keeping the counter in this separate wrapper makes it impossible for the class-B
// final-authorization path to increment the Intent budget by calling the generic closure helper above.
[[nodiscard]] inline ClosureAppendStatus close_class_a_never_sent(OrchestratorContext& ctx, const AuditRecord& intent,
                                                                  never_sent::Reason reason,
                                                                  OrchestratorResult& result) noexcept {
    const ClosureAppendStatus status = close_never_sent(ctx, intent, reason, result.order);
    if (ctx.intent_orphan_budget != nullptr) {
        ctx.intent_orphan_budget->observe_class_a(reason, status);
        result.orphan_alert_mask = ctx.intent_orphan_budget->alert_mask();
    }
    return status;
}

}  // namespace detail

// --- Core orchestration function ---

// The hot thread's input drains, in the order every decision needs them: the sweep pump first (the barrier is brought up to date and the sweep request posted),
// then the reconcile thread's resolutions (a SweepDone marker reaches the barrier at the point the ring puts it), then the WebSocket user-data events. They run
// ahead of every gate and are the same whether an order is being sent or not, which is why they live here and are called both by orchestrate_submit() and by
// the private-stream pipeline's hot tick (private_stream_pipeline.hpp): one definition, so the two cannot drift. Each part runs only when its wiring is
// present in `ctx`; none of them reads an order field.
inline void drain_hot_inputs(OrchestratorContext& ctx) noexcept {
    // Drain any reconcile-thread resolutions before processing this new order.
    // Unconditional on gates below (even a KillSwitch-halted or audit-unavailable
    // call still owns the only writer access to ctx.in_flight/ctx.audit on this
    // thread, per order_tracker.hpp's thread-ownership contract) -- deferring
    // this would let resolved slots sit unreleased for an arbitrarily long time
    // if this thread's gates keep failing closed. Both ctx.in_flight and
    // ctx.reconcile_events must be wired for there to be anything to drain into -- and so must
    // ctx.reconcile_durable (SAFE-03 slice 1): without a durable publisher the ring is left alone rather
    // than drained memory-first (see that field's comment).
    // M3b: first bring the barrier up to date and post the sweep request if one is due, so that the drain below hands a SweepDone marker to a barrier
    // that has already looked at the feed.
    if (ctx.sweep != nullptr) ctx.sweep->service();
    if (ctx.in_flight && ctx.reconcile_events && ctx.reconcile_durable) {
        const SweepSink sweep_sink = ctx.sweep != nullptr ? ctx.sweep->sink() : SweepSink{};
        drain_reconcile_events(*ctx.in_flight, ctx.audit, *ctx.reconcile_events, ctx.now_ms,
                                ctx.position_truth, ctx.fill_context, ctx.reconcile_durable,
                                sweep_sink.is_valid() ? &sweep_sink : nullptr);
    }
    // TODO 1A.4: same unconditional-before-gates placement and reasoning as the reconcile drain
    // above -- even a KillSwitch-halted or audit-unavailable call still owns the only writer
    // access to ctx.in_flight/ctx.audit on this thread, so draining WS-observed events here
    // rather than deferring keeps them from piling up for an arbitrarily long time. Now also
    // "before gates" for a second reason (TODO 1A.4 batch 2): if a downstream risk gate ever
    // reads PositionTruth::net_qty_ticks(), this drain must run before it for the WS-observed
    // fold-in to be visible to that gate in the SAME call -- not just a style convention anymore. And for a third (D5 slice R4): a late-fill
    // alarm (ctx.late_fill) trips the kill switch inside this drain, so Gate 2 below refuses the very call that drained the report -- no order
    // can slip out between "the exchange told us about a written-off order" and the next call.
    if (ctx.in_flight && ctx.user_data_events) {
        drain_user_data_events(*ctx.in_flight, ctx.audit, *ctx.user_data_events, ctx.now_ms,
                                ctx.position_truth, ctx.fill_context,
                                ctx.readiness != nullptr ? &ctx.readiness->barrier() : nullptr,
                                ctx.late_fill, ctx.user_data_durable, ctx.user_data_tap);
    }
}

inline OrchestratorResult orchestrate_submit(OrchestratorContext& ctx) noexcept {
    OrchestratorResult result{};
    if (ctx.intent_orphan_budget != nullptr) result.orphan_alert_mask = ctx.intent_orphan_budget->alert_mask();

    // Everything the hot thread has to drain before it looks at a gate -- unconditional on the gates, see drain_hot_inputs() above for what and why.
    drain_hot_inputs(ctx);

    // Gate 1: Audit available
    if (!ctx.audit || !can_submit_order(*ctx.audit)) {
        result.gate = OrchestratorGate::AuditUnavailable;
        return result;
    }

    // Gate 2: Kill switch Normal
    const auto kill_revision = ctx.kill_switch ? ctx.kill_switch->open_revision() : std::nullopt;
    if (!kill_revision) {
        result.gate = OrchestratorGate::KillSwitchNotNormal;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreflightFailed;
        ar.mode = ctx.mode;
        ar.set_detail("kill switch not Normal");
        ctx.audit->append(ar);
        return result;
    }

    // Gate 2b (private-stream migration M3a, design 5.4): a SubmitReadyToken, or no order. After the two gates above on purpose: the audit sink must
    // be able to record the refusal, and a tripped kill switch keeps reporting itself as KillSwitchNotNormal. The token is the proof that this ran;
    // its generation travels back in the result. Unwired is a refusal, not a pass-through (the reverse of the nullable fields above).
    const auto authorization_started = ctx.monotonic_now ? ctx.monotonic_now(ctx.monotonic_clock) : -1;
    const auto authorization_wall_ms = ctx.now_ms;
    const KillSwitch* const authorized_kill_switch = ctx.kill_switch;
    const auto* const scope = ctx.trade_scope_required ? ctx.trade_scope : nullptr;
    const bool restricted_exit = ctx.restricted_exit;
    const auto* const grant = scope && !restricted_exit ? scope->active() : nullptr;
    const auto account_policy_version = scope ? scope->account_policy_version() : 0;
    if (restricted_exit && (!scope || account_policy_version == 0 ||
                            ctx.side != OrderSide::Sell || ctx.order_type != OrderType::Limit ||
                            ctx.base_asset != kAccountRiskBaseAsset || ctx.quote_asset != kAccountRiskQuoteAsset ||
                            !detail::exit_orders_known(ctx))) {
        result.gate = OrchestratorGate::RestrictedExitNotAuthorized;
        return result;
    }
    if (ctx.trade_scope_required &&
        ((!restricted_exit && !grant) || !ctx.readiness ||
         !scope->matches(ctx.readiness->authority(), ctx.durable_audit.user_data) ||
         ctx.durable_audit.closure_fn == nullptr || ctx.mode != ExecutionMode::Live || ctx.order_wall_ms <= 0)) {
        result.gate = OrchestratorGate::TradeScopeNotAuthorized;
        return result;
    }
    const auto scope_serial = grant ? grant->serial : 0;
    const auto authorized_scope_epoch = grant ? std::optional(grant->binding.scope_epoch) : ctx.trade_scope_epoch;
    std::optional<SubmitReadyToken> ready_token;
    {
        NotReadyReason why = NotReadyReason::Unwired;
        if (ctx.readiness != nullptr) {
            ReadinessResult readiness_result = ctx.readiness->authorize(ctx.now_ms, authorized_scope_epoch);
            ready_token = std::move(readiness_result.token);
            why = readiness_result.reason;
        }
        if (!ready_token) {
            result.gate = OrchestratorGate::NotReady;
            result.not_ready_reason = why;
            AuditRecord ar{};
            ar.timestamp_ms = ctx.now_ms;
            ar.event_type = AuditEventType::PreflightFailed;
            ar.mode = ctx.mode;
            ar.detail_code = static_cast<std::int64_t>(why);
            ar.set_detail(not_ready_reason_name(why));  // a string literal: no formatting, no allocation
            ctx.audit->append(ar);
            return result;
        }
        result.ready_generation = ready_token->generation();
    }

    // Gate 3: Dry-run evidence 4/4 + consistent build
    if (!ctx.evidence || !ctx.evidence->live_ready()) {
        result.gate = OrchestratorGate::DryRunEvidenceIncomplete;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreflightFailed;
        ar.mode = ctx.mode;
        ar.set_detail("dry-run evidence incomplete");
        ctx.audit->append(ar);
        return result;
    }

    // Gate 4: Signer ready
    if (!ctx.signer_ready) {
        result.gate = OrchestratorGate::SignerNotReady;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreflightFailed;
        ar.mode = ctx.mode;
        ar.set_detail("signer not ready");
        ctx.audit->append(ar);
        return result;
    }

    // Gate 5: Depth synced
    if (!ctx.depth_synced) {
        result.gate = OrchestratorGate::DepthNotSynced;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreflightFailed;
        ar.mode = ctx.mode;
        ar.set_detail("depth not synced");
        ctx.audit->append(ar);
        return result;
    }

    // Gate 6+7: Pre-trade validation (includes account freshness, symbol, limits)
    if (!ctx.symbol_rules || !ctx.account) {
        result.gate = OrchestratorGate::PreTradeFailed;
        return result;
    }

    // Capture the snapshot BEFORE the version fast-reject and before validation
    // reads any of its fields (spec §2.2): this is the ONE copy that travels
    // unchanged all the way to SubmitPort::call() below. validate_pre_trade()
    // and every gate after this point read ctx.pre_trade_rules_snapshot, never
    // *ctx.symbol_rules again -- that is what actually closes the TOCTOU window;
    // the version comparison right below only narrows it (see SubmitPort::
    // current_rules_version()'s doc comment for the fail-closed default).
    ctx.pre_trade_rules_snapshot = *ctx.symbol_rules;
    const auto order_base_asset = ctx.base_asset;
    const auto order_quote_asset = ctx.quote_asset;

    // Gate "1" (spec §2.1/§2.2/§3) -- named SubmitStaleRulesVersion, not
    // renumbered into this function's own gate sequence; see that enumerator's
    // doc comment for why it sits here rather than ahead of Audit/KillSwitch/
    // DryRun/Signer/Depth. Pure local comparison: no network, no audit write, no
    // state mutation has happened yet at this point.
    if (ctx.submit_port.current_rules_version() != ctx.pre_trade_rules_snapshot.rules_version) {
        result.gate = OrchestratorGate::SubmitStaleRulesVersion;
        return result;
    }

    const auto pre_trade_limits = [&]() noexcept {
        auto limits = ctx.exposure_limits;
        if (restricted_exit) limits.total_exposure_notional_cap = 0;
        return limits;
    };
    auto ptc = validate_pre_trade(
        ctx.pre_trade_rules_snapshot, ctx.side, ctx.price_ticks, ctx.qty_ticks,
        *ctx.account, ctx.base_asset, ctx.quote_asset, ctx.now_ms, pre_trade_limits());
    if (ptc != PreTradeCheck::Ok) {
        result.gate = OrchestratorGate::PreTradeFailed;
        result.pre_trade_detail = ptc;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreTradeRejected;
        ar.mode = ctx.mode;
        ar.symbol_id = ctx.symbol_id;
        ar.detail_code = static_cast<std::int64_t>(ptc);
        ctx.audit->append(ar);
        return result;
    }

    // Gate 8: Rate limit — non-consuming pre-check (F11). Fails fast if we're
    // already out of budget, without charging weight for an attempt that may
    // still be rejected by CONFIRM/port-validity below. The real charge
    // happens at Gate 12c, right before the network call is actually made.
    // The 429/418 freeze stops the order here as well: it can last days, and every
    // attempt that got further would write an Intent frame and its closure.
    const bool sends_frozen = ctx.submit_port.sends_frozen();
    if (sends_frozen || !ctx.rate_limiter ||
        !ctx.rate_limiter->can_send_order(RateLimitLane::Strategy, ctx.order_weight)) {
        result.gate = OrchestratorGate::RateLimitExhausted;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::RateLimitApproaching;
        ar.mode = ctx.mode;
        if (sends_frozen) ar.set_detail("HTTP 429/418 freeze - no signed request leaves");
        ctx.audit->append(ar);
        return result;
    }

    // Gate 9: Generate idempotent clientOrderId
    const auto order_time = ctx.order_wall_ms > 0 ? ctx.order_wall_ms : ctx.now_ms;
    auto coid = make_client_order_id(order_time, ctx.sequence, ctx.symbol_id);
    result.order.client_order_id = coid;
    result.order.symbol_id = ctx.symbol_id;
    result.order.intended_price_ticks = ctx.price_ticks;
    result.order.intended_qty_ticks = ctx.qty_ticks;
    result.order.submit_timestamp_ms = ctx.now_ms;
    // L4 §6.1.2: without these, OrderExpectation::from(result.order) would carry
    // a fabricated Buy/Limit/empty-SymbolRules triple regardless of what was
    // actually submitted, and every genuine reconciliation Found response would
    // fail field-match validation against it. ctx.pre_trade_rules_snapshot is
    // the same L4 §5.3 snapshot this order was actually validated/formatted
    // against (see the ctx.pre_trade_rules_snapshot assignment above, Gate 1).
    result.order.side = ctx.side;
    result.order.order_type = ctx.order_type;
    result.order.rules_snapshot_at_submit = ctx.pre_trade_rules_snapshot;

    // Gate 9b (SAFE-03 slice 2): the in-flight duplicate guard, read-only, BEFORE the durable Intent frame. An
    // Intent frame may open a COID's history or repeat an earlier one that never got further; for a COID that has
    // already moved on (Submitting, Accepted, ...) it is an illegal transition for the recovery scan, and it made
    // the whole log Corrupt on the next start while the duplicate was refused only at Gate 12b -- after the frame
    // was written. The registration at Gate 12b stays (it is also the capacity check, and the only thing that
    // claims the slot).
    // Q23 S6: the same refusal for an id this context already CLOSED as never sent (ctx.recently_closed): a client order id is one attempt, and an
    // Intent frame after the closure would make the next start Corrupt. Nothing is written for it, so there is nothing to close.
    if ((ctx.in_flight && ctx.in_flight->is_in_flight(coid.view())) || ctx.recently_closed.contains(coid.view())) {
        result.gate = OrchestratorGate::DuplicateInFlight;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreflightFailed;
        ar.mode = ctx.mode;
        ar.symbol_id = ctx.symbol_id;
        ar.set_client_order_id(coid.view());
        ar.resulting_state = result.order.state;
        ar.side = ctx.side;
        ar.set_detail("duplicate in-flight - reconcile, do NOT resubmit");
        ctx.audit->append(ar);
        return result;
    }

    // SAFE-07a: at 90% of the Intent-orphan budget, stop before another Intent can be written. This is an in-memory
    // admission refusal only: no closure is applicable before an Intent ACK, and no alert is appended to the durable log.
    if (ctx.intent_orphan_budget != nullptr && !ctx.intent_orphan_budget->allows_new_intent()) {
        result.gate = OrchestratorGate::IntentOrphanBudgetExceeded;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreflightFailed;
        ar.mode = ctx.mode;
        ar.symbol_id = ctx.symbol_id;
        ar.set_client_order_id(coid.view());
        ar.resulting_state = result.order.state;
        ar.side = ctx.side;
        ar.detail_code = 90;
        ar.set_detail("Intent orphan budget reached 90 percent");
        ctx.audit->append(ar);
        return result;
    }

    // Gate 10: Audit intent
    AuditRecord intent_frame{};  // Q23 S6: kept for the class A closure -- what the log holds of this order, if a local gate refuses it below
    {
        AuditRecord& ar = intent_frame;
        ar.timestamp_ms = order_time;
        ar.event_type = AuditEventType::OrderIntentCreated;
        ar.mode = ctx.mode;
        ar.symbol_id = ctx.symbol_id;
        ar.price_ticks = ctx.price_ticks;
        ar.qty_ticks = ctx.qty_ticks;
        ar.set_client_order_id(coid.view());
        ar.resulting_state = result.order.state;
        ar.detail_code = order_type_intent_code(result.order.order_type);
        // The first durable frame ever written for this coid (resulting_state
        // == Intent) -- run_recovery_scan_impl() reads .side from exactly this
        // frame on a fresh COID's first appearance (durable_audit_sink.hpp),
        // so this is the load-bearing site for PositionTruth's recovery path,
        // not just completeness.
        ar.side = ctx.side;
        ctx.audit->append(ar);

        // Gate 10b (spec §3/§6.2): real durable Ack, fail closed, before
        // CONFIRM/port-validity/in-flight registration.
        if (!detail::append_order_frame(ctx, ar)) {
            result.gate = OrchestratorGate::AuditWriteNotAcked;
            return result;
        }
    }

    // Gate 11: Operator CONFIRM, bound to the immutable order summary (D3 M3).
    // notional is recomputed here for the max-notional binding; pre-trade already
    // proved it does not overflow.
    const OrderConfirmation confirmed_order = ctx.confirmation;
    std::int64_t confirm_notional = 0;
    (void)checked_notional(intent_frame.price_ticks, intent_frame.qty_ticks, confirm_notional);
    AuditRecord prepared = intent_frame;
    prepared.event_type = AuditEventType::OrderSubmitPrepared;
    prepared.resulting_state = OrderState::Submitting;
    const auto& rules = result.order.rules_snapshot_at_submit;
    const auto scope_authorizes = [&]() noexcept {
        if (!scope || ctx.trade_scope != scope || ctx.restricted_exit != restricted_exit) return false;
        if (restricted_exit) {
            return scope->authorizes_exit(account_policy_version, rules, intent_frame.side, result.order.order_type,
                                          intent_frame.price_ticks, ctx.scope_reference_price_ticks);
        }
        return scope->authorizes(scope_serial, rules, intent_frame.side, result.order.order_type,
                                 intent_frame.price_ticks, intent_frame.qty_ticks,
                                 ctx.scope_reference_price_ticks, ctx.exposure_limits);
    };
    if (scope) {
        if (!scope_authorizes()) {
            result.gate = restricted_exit ? OrchestratorGate::RestrictedExitNotAuthorized
                                          : OrchestratorGate::TradeScopeNotAuthorized;
            const auto reason = restricted_exit ? never_sent::Reason::RestrictedExitRefused
                                                : never_sent::Reason::TradeScopeRefused;
            result.closure = detail::close_class_a_never_sent(ctx, intent_frame, reason, result);
            return result;
        }
        // This thread owns both installation and submission. No other order
        // can spend this allowance before its Prepared append is attempted.
        if (!restricted_exit && !scope->can_reserve(scope_serial, rules, intent_frame.price_ticks, intent_frame.qty_ticks)) {
            result.gate = OrchestratorGate::TradeScopeBudgetExhausted;
            result.closure = detail::close_class_a_never_sent(ctx, intent_frame, never_sent::Reason::TradeScopeBudgetExhausted, result);
            return result;
        }
        if (account_policy_version != 0) {
            const auto time = scope->account_time();
            if (time) {
                account_risk_audit::tag_prepared(prepared, restricted_exit,
                    restricted_exit ? account_policy_version : scope_serial, rules, *time);
            }
            if (!time || !scope->can_reserve_account_order(prepared)) {
                result.gate = restricted_exit ? OrchestratorGate::RestrictedExitNotAuthorized
                                              : OrchestratorGate::AccountPeriodNotAuthorized;
                const auto reason = restricted_exit ? never_sent::Reason::RestrictedExitRefused
                                                    : never_sent::Reason::AccountPeriodRefused;
                result.closure = detail::close_class_a_never_sent(ctx, intent_frame, reason, result);
                return result;
            }
        } else {
            trade_scope_audit::tag_prepared(prepared, scope_serial, static_cast<int>(rules.price_scale) + rules.qty_scale);
        }
    } else if (!confirmed_order.confirmed) {
        result.gate = OrchestratorGate::OperatorNotConfirmed;
        result.closure = detail::close_class_a_never_sent(ctx, intent_frame, never_sent::Reason::ConfirmationMissing, result);
        return result;
    }
    if (!scope && !confirmed_order.authorizes(intent_frame.symbol_id, intent_frame.side, result.order.order_type,
                                              intent_frame.price_ticks, intent_frame.qty_ticks,
                                              confirm_notional, authorization_wall_ms)) {
        result.gate = OrchestratorGate::ConfirmationMismatch;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreflightFailed;
        ar.mode = ctx.mode;
        ar.symbol_id = ctx.symbol_id;
        ar.set_client_order_id(coid.view());
        ar.resulting_state = result.order.state;
        ar.side = ctx.side;
        ar.set_detail("confirmation does not authorize this order");
        ctx.audit->append(ar);
        result.closure = detail::close_class_a_never_sent(ctx, intent_frame, never_sent::Reason::ConfirmationMismatch, result);
        return result;
    }

    // Gate 12: Submit port valid
    if (!ctx.submit_port.is_valid()) {
        result.gate = OrchestratorGate::SubmitPortInvalid;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreflightFailed;
        ar.mode = ctx.mode;
        ar.set_client_order_id(coid.view());
        ar.resulting_state = result.order.state;
        ar.side = ctx.side;
        ar.set_detail("submit port invalid");
        ctx.audit->append(ar);
        result.closure = detail::close_class_a_never_sent(ctx, intent_frame, never_sent::Reason::SubmitPortInvalid, result);
        return result;
    }

    // Gate 12b: Idempotency / no-blind-retry guard (F4, D8 M6).
    // A missing registry fails closed — live submit must never run un-guarded.
    if (!ctx.in_flight) {
        result.gate = OrchestratorGate::InFlightRegistryUnavailable;
        result.closure = detail::close_class_a_never_sent(ctx, intent_frame, never_sent::Reason::InFlightRegistryUnavailable, result);
        return result;
    }

    // Gate 12c: Rate limit — actual charge (F11), right before the network
    // call. Re-checked here (not just at Gate 8) because time may have passed
    // since the pre-check and the window may have rotated unfavorably.
    // try_reserve_order() atomically reserves REQUEST_WEIGHT, RAW_REQUESTS, and
    // ORDERS together (weight -> raw -> orders, rolling back on partial failure) —
    // Gate 8's can_send_order() already null-checked ctx.rate_limiter above.
    SpotRateLimitTracker* const reservation_owner = ctx.rate_limiter;
    auto reservation = reservation_owner->reserve_order(RateLimitLane::Strategy, ctx.order_weight);
    if (!reservation) {
        result.gate = OrchestratorGate::RateLimitExhausted;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::RateLimitApproaching;
        ar.mode = ctx.mode;
        ar.set_client_order_id(coid.view());
        ar.resulting_state = result.order.state;
        ar.side = ctx.side;
        ctx.audit->append(ar);
        result.closure = detail::close_class_a_never_sent(ctx, intent_frame, never_sent::Reason::RateLimitExhausted, result);
        return result;
    }

    // The typed registration keeps the reconcile-bound {slot_index, generation} handle and distinguishes a duplicate COID
    // from a different COID that found no free slot. The legacy bool/invalid-handle APIs delegate to this same operation.
    InFlightRegistry* const slot_owner = ctx.in_flight;
    OrderFillContext* const fill_owner = ctx.fill_context;
    const InFlightRegistration registration = slot_owner->register_submit_detailed(coid.view());
    const InFlightHandle in_flight_handle = registration.handle;
    if (!registration.registered()) {
        const bool capacity = registration.status == InFlightRegistrationStatus::CapacityExhausted;
        result.gate = capacity ? OrchestratorGate::InFlightCapacityExceeded : OrchestratorGate::DuplicateInFlight;
        AuditRecord ar{};
        ar.timestamp_ms = ctx.now_ms;
        ar.event_type = AuditEventType::PreflightFailed;
        ar.mode = ctx.mode;
        ar.set_client_order_id(coid.view());
        ar.resulting_state = result.order.state;
        ar.side = ctx.side;
        ar.set_detail(capacity ? "in-flight capacity exhausted" : "duplicate in-flight - reconcile, do NOT resubmit");
        ctx.audit->append(ar);
        const auto reason = capacity ? never_sent::Reason::InFlightCapacityExceeded : never_sent::Reason::DuplicateInFlight;
        result.closure = detail::close_class_a_never_sent(ctx, intent_frame, reason, result);
        if (result.closure == ClosureAppendStatus::Appended) ctx.rate_limiter->release_order(*reservation);
        return result;
    }

    // TODO 1A.4 batch 2: OrderFillContext::track(), at the exact same call site as the
    // register_submit_handle() success just above -- the fresh baseline (0) is correct here
    // because this coid was just registered in-flight moments ago, it cannot have any prior
    // fold-in. A false return (already tracked/capacity exhausted) is intentionally not
    // checked here -- symmetrically with the untracked-coid case drain_user_data_events()/
    // drain_reconcile_events() already treat as a normal, silently-skipped miss (see
    // order_fill_context.hpp's own header comment), a failed track() just means this order's
    // fills won't get the shared-baseline dedup safety net, not a reason to fail the submit
    // itself -- ctx.in_flight's own kMaxInFlight bound already governs real capacity.
    if (ctx.fill_context) {
        (void)ctx.fill_context->track(coid.view(), ctx.symbol_id, ctx.side,
                                       ctx.pre_trade_rules_snapshot.price_scale,
                                       ctx.pre_trade_rules_snapshot.qty_scale,
                                       ctx.pre_trade_rules_snapshot.quote_scale,
                                       ctx.qty_ticks,
                                       ctx.mode == ExecutionMode::Live &&
                                               ctx.pre_trade_rules_snapshot.symbol[kSymbolNameLen - 1] == '\0'
                                           ? ctx.pre_trade_rules_snapshot.symbol_name() : std::string_view{},
                                       ctx.price_ticks, ctx.order_type);
    }

    // Gate 12d (spec §3/§6.2): real durable Ack for OrderSubmitPrepared, before
    // the Submitting transition -- this moved the transition itself off of
    // in-flight registration and onto this Ack (see AuditWriteNotAcked's doc
    // comment and docs/SPEC_INVARIANTS.md's Phase 3 section for why: the old
    // "transition right after in-flight registration" timing is the P0 that
    // OrderState::AbortedPreSend used to paper over before it was removed).
    if (!detail::append_order_frame(ctx, prepared)) {
        // A failed append may still have reached the medium. Retain the
        // in-flight slot and leave the order in Intent until recovery.
        result.gate = OrchestratorGate::AuditWriteNotAcked;
        return result;
    }

    // Transition to Submitting -- the one and only transition site, and only
    // after the Prepared Ack above actually succeeded.
    result.order.transition_to(OrderState::Submitting);
    // S5: no blocking operation follows the successful claim before the submit port.
    // Intent and Prepared are acknowledged here; the original slot and reservation
    // remain held until a durable closing frame permits their release.
    std::optional<never_sent::Reason> final_refusal;
    auto final_check = [&]() noexcept {
        const auto final_steady = ctx.monotonic_now ? ctx.monotonic_now(ctx.monotonic_clock) : -1;
        std::int64_t final_wall = authorization_wall_ms;
        if (authorization_started < 0 || final_steady < authorization_started || ctx.authorization_ttl_ms <= 0 ||
            final_steady - authorization_started >= ctx.authorization_ttl_ms ||
            authorization_wall_ms > std::numeric_limits<std::int64_t>::max() - (final_steady - authorization_started)) {
            final_refusal = never_sent::Reason::AuthorizationExpired;
        } else {
            final_wall += final_steady - authorization_started;
            if (scope && !scope_authorizes()) {
                final_refusal = never_sent::Reason::TradeScopeInvalidated;
            } else if (!scope && !confirmed_order.authorizes(
                           intent_frame.symbol_id, intent_frame.side, result.order.order_type,
                           intent_frame.price_ticks, intent_frame.qty_ticks, confirm_notional, final_wall)) {
                final_refusal = never_sent::Reason::ConfirmationExpired;
            } else if (ctx.in_flight != slot_owner || !slot_owner->owns(in_flight_handle, coid.view())) {
                final_refusal = never_sent::Reason::SlotOwnershipLost;
            } else if (!ctx.rate_limiter || !ctx.rate_limiter->reservation_valid(*reservation)) {
                final_refusal = never_sent::Reason::ReservationLost;
            } else if ((!scope && ctx.trade_scope_epoch != authorized_scope_epoch) ||
                       ctx.kill_switch != authorized_kill_switch || ctx.kill_switch->open_revision() != kill_revision) {
                final_refusal = never_sent::Reason::ReadinessRevoked;
            } else if (!ctx.account || (restricted_exit && !detail::exit_orders_known(ctx, coid.view())) ||
                       validate_pre_trade(result.order.rules_snapshot_at_submit, intent_frame.side,
                                          intent_frame.price_ticks, intent_frame.qty_ticks, *ctx.account,
                                          order_base_asset, order_quote_asset, final_wall, pre_trade_limits()) != PreTradeCheck::Ok) {
                final_refusal = never_sent::Reason::AccountChanged;
            } else if (!ctx.audit || !can_submit_order(*ctx.audit) || !ctx.signer_ready || !ctx.depth_synced ||
                       !ctx.durable_audit.is_valid() || ctx.durable_audit.fenced() || !ctx.submit_port.is_valid() ||
                       ctx.submit_port.current_rules_version() != result.order.rules_snapshot_at_submit.rules_version) {
                final_refusal = never_sent::Reason::PreconditionsChanged;
            } else if (ctx.submit_port.sends_frozen()) {
                final_refusal = never_sent::Reason::SendsFrozen;
            }
        }
        return !final_refusal.has_value();
    };
    const auto at_claim = [&]() noexcept {
        if (!scope) return true;
        if (!restricted_exit && !scope->permits_claim(scope_serial)) {
            final_refusal = never_sent::Reason::TradeScopeInvalidated;
            return false;
        }
        if (account_policy_version != 0 && !scope->permits_account_claim(account_policy_version, prepared.timestamp_ms)) {
            final_refusal = never_sent::Reason::AccountPeriodChanged;
            return false;
        }
        return true;
    };
    result.not_ready_reason = ctx.readiness
                                  ? ctx.readiness->claim(*ready_token, authorization_wall_ms, final_check, at_claim)
                                  : NotReadyReason::Unwired;
    if (result.not_ready_reason != NotReadyReason::None && !final_refusal) {
        final_refusal = never_sent::Reason::ReadinessRevoked;
    }
    // A prepared order nothing was written of: close it durably, and only an acknowledged closure gives back the slot, the fill context and the
    // reservation. Two callers: the refusals above, before the claim, and the port's own proof after it (SubmitOutcome::NotSent below).
    const auto close_unsent_prepared = [&](never_sent::Reason reason) noexcept {
        result.gate = OrchestratorGate::FinalAuthorizationRefused;
        result.final_refusal = reason;
        result.closure = detail::close_never_sent(ctx, intent_frame, reason, result.order);
        if (result.closure == ClosureAppendStatus::Appended) {
            const bool released = slot_owner->mark_resolved_handle(in_flight_handle, coid.view());
            if (fill_owner && (released || !slot_owner->is_in_flight(coid.view()))) {
                fill_owner->remove(coid.view());
            }
            reservation_owner->release_order(*reservation);
        }
    };
    if (final_refusal) {
        close_unsent_prepared(*final_refusal);
        return result;
    }
    {
        AuditRecord ar = intent_frame;
        ar.event_type = AuditEventType::OrderSubmitted;
        ar.resulting_state = result.order.state;
        ctx.audit->append(ar);
    }

    // Execute submit. Passes the captured snapshot, not *ctx.symbol_rules --
    // see the capture site above for why (TOCTOU).
    auto resp = ctx.submit_port.call(
        coid.id, intent_frame.symbol_id, intent_frame.side, result.order.order_type,
        intent_frame.price_ticks, intent_frame.qty_ticks, result.order.rules_snapshot_at_submit);

    // Gate 13: Result routing. Every branch durably Acks BEFORE transitioning
    // state, releasing the in-flight slot, or pushing to reconcile (spec
    // §3/§6.4) -- on Ack failure, result.gate is set to AuditWriteNotAcked and
    // the function returns without touching result.order.state at all, which
    // leaves it exactly where Gate 12d's transition left it: Submitting. That
    // is the spec-required "stay in Submitting" outcome, reached by construction
    // rather than an explicit rollback.
    //
    // An outcome-Ack failure here means the order is now silently stuck in
    // Submitting -- in-flight slot held, NOT pushed to ctx.to_reconcile -- until
    // this process restarts and DurableAuditSink::run_recovery_scan() reclassifies
    // it as Ambiguous. This is spec's own deliberate choice (§6.4: "do NOT
    // transition to Ambiguous in the hope of reconciling in THIS process -- that
    // path is unreachable under a fenced sink"), not an oversight of this round.
    //
    // An unspecified status is the original Accepted response used by
    // SubmitPorts that supply only the outcome and exchange order ID.
    const OrderState target_state = resp.exchange_status == OrderState::Ambiguous
                                        ? OrderState::Accepted : resp.exchange_status;
    static_assert(validate_transition(OrderState::Submitting, OrderState::Accepted) == TransitionResult::Ok);
    static_assert(validate_transition(OrderState::Submitting, OrderState::PartialFill) == TransitionResult::Ok);
    static_assert(validate_transition(OrderState::Submitting, OrderState::Filled) == TransitionResult::Ok);
    static_assert(validate_transition(OrderState::Accepted, OrderState::Expired) == TransitionResult::Ok);
    static_assert(validate_transition(OrderState::PartialFill, OrderState::Expired) == TransitionResult::Ok);
    const char* reply_problem = nullptr;
    if (resp.outcome == SubmitOutcome::Accepted) {
        if (resp.exchange_order_id <= 0) {
            reply_problem = "POST reply has a nonpositive order ID - ambiguous";
        } else if (target_state != OrderState::Filled &&
                   (result.order.order_type == OrderType::LimitIoc
                        ? target_state != OrderState::Expired
                        : target_state != OrderState::Accepted && target_state != OrderState::PartialFill)) {
            reply_problem = "POST reply named a state no new order can be in - ambiguous";
        }
        if (reply_problem) {
            resp = SubmitResponse{SubmitOutcome::NetworkError, 0, -1};
        }
    }

    // Keep a runtime fallback for unknown values and require explicit handling
    // when a named SubmitOutcome is added.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(error : 4061)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch-enum"
#endif
    switch (resp.outcome) {
        case SubmitOutcome::Accepted: {
            // An expired IOC order is recorded along the edges the state machine has: taken by the exchange with whatever it
            // filled, then expired. A crash between the two records leaves a working order that recovery asks about.
            const bool expired = target_state == OrderState::Expired;
            const OrderState taken_state = !expired ? target_state
                                           : resp.filled_qty_ticks > 0 ? OrderState::PartialFill
                                                                       : OrderState::Accepted;
            AuditRecord ar{};
            ar.timestamp_ms = ctx.now_ms;
            ar.event_type = (taken_state == OrderState::Filled)     ? AuditEventType::OrderFilled
                             : (taken_state == OrderState::PartialFill)
                                 ? AuditEventType::OrderPartialFill
                                 : AuditEventType::OrderAccepted;
            ar.mode = intent_frame.mode;
            ar.symbol_id = result.order.symbol_id;
            ar.exchange_order_id = resp.exchange_order_id;
            ar.set_client_order_id(coid.view());
            ar.resulting_state = taken_state;
            ar.filled_qty_ticks = resp.filled_qty_ticks;
            ar.avg_fill_price_ticks = resp.avg_fill_price_ticks;
            ar.side = result.order.side;

            if (!detail::append_order_frame(ctx, ar)) {
                result.gate = OrchestratorGate::AuditWriteNotAcked;
                return result;
            }

            result.order.exchange_order_id = resp.exchange_order_id;
            result.order.filled_qty_ticks = resp.filled_qty_ticks;
            result.order.avg_fill_price_ticks = resp.avg_fill_price_ticks;
            result.order.transition_to(taken_state);
            // Gate value chosen by which state was actually reached, not by finality alone
            // -- an audit log entry should say what happened, not just whether the order is
            // now trackable via reconciliation or not.
            result.gate = (taken_state == OrderState::Filled)     ? OrchestratorGate::SubmitFilled
                           : (taken_state == OrderState::PartialFill)
                               ? OrchestratorGate::SubmitPartialFill
                               : OrchestratorGate::SubmitAccepted;
            ctx.audit->append(ar);

            // TODO 1A.3 follow-up (PositionTruth), TODO 1A.4 batch 2 (cross-mechanism dedup):
            // this WAS "baseline is always 0 here, so the full amount IS the delta" -- true
            // only when direct-POST-fill is the sole fill source. Once WS is a second,
            // independently-timed source for the SAME coid (drain_user_data_events() ran just
            // above, on this same call, before this branch), that assumption no longer holds:
            // WS may have already observed and folded in part of this fill via its own
            // consume_delta() call before this POST response was even parsed. Route through
            // the SAME OrderFillContext table when configured -- consume_delta() re-derives
            // the correct incremental amount against the SHARED baseline; falls back to the
            // raw resp.filled_qty_ticks (the original behavior) when fill_context is unset.
            // apply_fill() itself no-ops on a non-positive delta, so no extra branch is needed
            // for the plain Accepted-with-no-fill-yet case either way.
            const std::int64_t safe_fill_delta_ticks =
                ctx.fill_context
                    ? ctx.fill_context->consume_delta(coid.view(), resp.filled_qty_ticks)
                    : resp.filled_qty_ticks;
            if (ctx.position_truth) {
                ctx.position_truth->apply_fill(result.order.symbol_id, result.order.side, safe_fill_delta_ticks);
            }

            if (expired) {
                AuditRecord closed = ar;
                closed.event_type = AuditEventType::OrderExpired;
                closed.resulting_state = OrderState::Expired;
                if (!detail::append_order_frame(ctx, closed)) {
                    result.gate = OrchestratorGate::AuditWriteNotAcked;
                    return result;
                }
                result.order.transition_to(OrderState::Expired);
                result.gate = OrchestratorGate::SubmitExpired;
                ctx.audit->append(closed);
            }

            if (is_exchange_final(result.order.state)) {
                // Filled or expired: nothing left to discover. Release the in-flight slot now, same as
                // the Rejected branch below -- no reconcile push, is_exchange_final() already
                // true, drain_reconcile_events() would never have had anything to do with it.
                // ctx.in_flight is already guaranteed non-null here (Gate
                // InFlightRegistryUnavailable returned early otherwise), matching the
                // Rejected branch's own unguarded call below.
                ctx.in_flight->mark_resolved(coid.view());
                // TODO 1A.4 batch 2: OrderFillContext::remove(), exactly paired with the
                // mark_resolved() call directly above -- one of the verified-exhaustive 3 real
                // call sites (order_fill_context.hpp's own header comment).
                if (ctx.fill_context) ctx.fill_context->remove(coid.view());
            } else if (ctx.to_reconcile) {
                // AUDIT EXEC-INFLIGHT-003: an order that's still live (Accepted or
                // PartialFill) keeps its in-flight slot (correctly -- it is resting on the
                // exchange and must stay blocked against a blind resubmit), but nothing used
                // to hand it to anyone who could ever discover its terminal state.
                // drain_reconcile_events() releases a slot only on is_exchange_final(),
                // so without this push the slot was unreleasable for the life of the
                // process and 64 accepted orders fail-closed every subsequent submit. Same
                // capacity argument as the Timeout branch below: this push only ever happens
                // for an order that just consumed one of ctx.in_flight's <= kMaxInFlight
                // slots, and ToReconcileRing's capacity equals kMaxInFlight, so unconsumed
                // pushes can never outnumber ring capacity.
                (void)ctx.to_reconcile->try_push(ReconcileIngress{in_flight_handle, result.order});
            }
            break;
        }

        case SubmitOutcome::Rejected: {
            AuditRecord ar{};
            ar.timestamp_ms = ctx.now_ms;
            ar.event_type = AuditEventType::OrderRejected;
            ar.mode = intent_frame.mode;
            ar.symbol_id = result.order.symbol_id;
            ar.detail_code = resp.error_code;
            ar.set_client_order_id(coid.view());
            ar.resulting_state = OrderState::Rejected;
            ar.side = result.order.side;
            ar.set_detail("exchange rejected");

            if (!detail::append_order_frame(ctx, ar)) {
                result.gate = OrchestratorGate::AuditWriteNotAcked;
                return result;  // in-flight slot NOT released, unlike an Acked reject
            }

            result.order.transition_to(OrderState::Rejected);
            result.gate = OrchestratorGate::SubmitRejected;
            // Rejected is terminal — release the in-flight slot so the id can be
            // retired. Accepted/Ambiguous stay registered (order may exist on the
            // exchange; blind resubmit must remain blocked until reconciled).
            ctx.in_flight->mark_resolved(coid.view());
            // TODO 1A.4 batch 2: OrderFillContext::remove(), exactly paired with mark_resolved()
            // directly above -- the second of the verified-exhaustive 3 real call sites
            // (order_fill_context.hpp's own header comment). A rejected order has no fill to
            // ever be observed for; nothing depends on this beyond keeping the two tables'
            // lifecycles symmetric.
            if (ctx.fill_context) ctx.fill_context->remove(coid.view());
            ctx.audit->append(ar);
            break;
        }

        case SubmitOutcome::Timeout: {
            // M6: timeout → Ambiguous, NOT "stop and discard"
            AuditRecord ar{};
            ar.timestamp_ms = ctx.now_ms;
            ar.event_type = AuditEventType::OrderAmbiguous;
            ar.mode = intent_frame.mode;
            ar.symbol_id = result.order.symbol_id;
            ar.set_client_order_id(coid.view());
            ar.resulting_state = OrderState::Ambiguous;
            ar.side = result.order.side;
            ar.set_detail("POST timeout - ambiguous, do NOT retry");

            if (!detail::append_order_frame(ctx, ar)) {
                result.gate = OrchestratorGate::AuditWriteNotAcked;
                return result;
            }

            result.order.transition_to(OrderState::Ambiguous);
            result.gate = OrchestratorGate::SubmitAmbiguous;
            ctx.audit->append(ar);
            if (ctx.to_reconcile) {
                // Cannot genuinely fail under correct wiring: ToReconcileRing's
                // capacity equals kMaxInFlight (order_tracker.hpp), and this
                // push only ever happens for an order that just consumed one of
                // ctx.in_flight's <= kMaxInFlight slots, so unconsumed pushes
                // can never outnumber ring capacity. The check is kept anyway
                // (not asserted) because this function is noexcept and has no
                // error-reporting channel back to the caller.
                (void)ctx.to_reconcile->try_push(ReconcileIngress{in_flight_handle, result.order});
            }
            break;
        }

        case SubmitOutcome::NotSent: {
            // The 429/418 freeze arrived after the claim, while the port was still connecting, and the port refused before the first byte
            // (docs/NOTSENT_CLOSURE_DESIGN.md 4.7). Never Ambiguous: there is nothing at the exchange to ask about.
            close_unsent_prepared(never_sent::Reason::SendsFrozenAfterClaim);
            break;
        }

        case SubmitOutcome::NetworkError:
        default: {
            AuditRecord ar{};
            ar.timestamp_ms = ctx.now_ms;
            ar.event_type = AuditEventType::OrderAmbiguous;
            ar.mode = intent_frame.mode;
            ar.symbol_id = result.order.symbol_id;
            ar.set_client_order_id(coid.view());
            ar.resulting_state = OrderState::Ambiguous;
            ar.side = result.order.side;
            if (resp.outcome == SubmitOutcome::NetworkError) {
                ar.set_detail(reply_problem ? reply_problem : "network error - ambiguous");
            } else {
                ar.detail_code = static_cast<std::int64_t>(resp.outcome);
                ar.set_detail("POST reply has an unknown outcome - ambiguous");
            }

            if (!detail::append_order_frame(ctx, ar)) {
                result.gate = OrchestratorGate::AuditWriteNotAcked;
                return result;
            }

            result.order.transition_to(OrderState::Ambiguous);
            result.gate = OrchestratorGate::SubmitNetworkError;
            ctx.audit->append(ar);
            if (ctx.to_reconcile) {
                (void)ctx.to_reconcile->try_push(ReconcileIngress{in_flight_handle, result.order});
            }
            break;
        }

        case SubmitOutcome::StaleRulesVersion: {
            // UNREACHABLE by construction under this file's own gate ordering:
            // the top-of-block check above catches a stale version before
            // SubmitPort::call() is ever invoked (see SubmitOutcome::
            // StaleRulesVersion's doc comment -- this value exists only for ABI/
            // logging symmetry with OrchestratorGate::SubmitStaleRulesVersion).
            // Defensive fallback, not dead code with undefined behaviour: if a
            // SubmitFn implementation ever returns this anyway, treat it the
            // same as every other "uncertain, already sent" outcome in this
            // switch rather than silently miscounting it as success -- matching
            // spec §4's "default to Ambiguous unless positively proven otherwise"
            // principle.
            AuditRecord ar{};
            ar.timestamp_ms = ctx.now_ms;
            ar.event_type = AuditEventType::OrderAmbiguous;
            ar.mode = intent_frame.mode;
            ar.symbol_id = result.order.symbol_id;
            ar.set_client_order_id(coid.view());
            ar.resulting_state = OrderState::Ambiguous;
            ar.side = result.order.side;
            ar.set_detail("StaleRulesVersion returned by SubmitFn post-send (should be unreachable) - ambiguous");

            if (!detail::append_order_frame(ctx, ar)) {
                result.gate = OrchestratorGate::AuditWriteNotAcked;
                return result;
            }

            result.order.transition_to(OrderState::Ambiguous);
            result.gate = OrchestratorGate::SubmitAmbiguous;
            ctx.audit->append(ar);
            if (ctx.to_reconcile) {
                (void)ctx.to_reconcile->try_push(ReconcileIngress{in_flight_handle, result.order});
            }
            break;
        }
    }
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

    return result;
}

}  // namespace hy
