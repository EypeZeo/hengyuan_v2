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
//   * A comparison is made only at a quiet point -- no order of this process is still in flight -- and only for a snapshot not yet compared. A
//     fill can reach the ledger a moment before or after the balance it changed reaches the snapshot; with an order in flight that gap would read
//     as a mismatch. Between quiet points the previous verdict stands. A gap that does slip through (a fill between the snapshot and the
//     comparison) only closes the gate until the next snapshot: the failure is in the safe direction.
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
#include <hengyuan/spot_ledger_reconciler.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace hy {

// One asset quantum: the exchange reports balances at 8 decimals (kBalanceScale), so one tick.
inline constexpr std::int64_t kLedgerReconcileToleranceTicks = 1;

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
    // The first difference of the last comparison, for the operator to read (meaningful when last_differences() > 0). A ledger asset the account
    // scope does not carry (a commission paid in BNB when the scope is BTC and USDT) shows up here as that asset with actual 0.
    [[nodiscard]] LedgerDiscrepancyKind first_kind() const noexcept { return first_kind_; }
    [[nodiscard]] const char* first_subject() const noexcept { return first_subject_; }
    [[nodiscard]] std::int64_t first_expected() const noexcept { return first_expected_; }
    [[nodiscard]] std::int64_t first_actual() const noexcept { return first_actual_; }

    // `current` is the latest authoritative account snapshot (nullptr until there is one); `ledger_healthy` is the feeder's healthy();
    // `no_order_in_flight` is the order tracker being empty. Returns true when the state or the reason changed (the caller prints that).
    bool update(DurableSpotLedgerStore& store, const AccountSnapshot* current, bool ledger_healthy, bool no_order_in_flight) noexcept {
        const ReconcileGateState before_state = state_;
        const ReconcileGateReason before_reason = reason_;
        step(store, current, ledger_healthy, no_order_in_flight);
        return state_ != before_state || reason_ != before_reason;
    }

private:
    void set(ReconcileGateState state, ReconcileGateReason reason) noexcept {
        state_ = state;
        reason_ = reason;
    }

    void step(DurableSpotLedgerStore& store, const AccountSnapshot* current, bool ledger_healthy, bool no_order_in_flight) noexcept {
        if (!ledger_healthy || store.status() != DurableLedgerStatus::Ready) {
            set(ReconcileGateState::Blocked, ReconcileGateReason::LedgerUnhealthy);
            return;
        }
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
        if (current == nullptr) return;
        const std::int64_t stamp = current->timestamp_ms();
        if (compared_any_ && stamp == last_stamp_) return;  // this snapshot has been compared
        if (!no_order_in_flight) return;                    // compare at a quiet point
        compared_any_ = true;
        last_stamp_ = stamp;
        ++comparisons_;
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
            set(ReconcileGateState::Blocked, ReconcileGateReason::BalanceMismatch);
        } else {
            set(ReconcileGateState::Verified, ReconcileGateReason::None);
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
    std::uint64_t comparisons_{0};
    std::size_t last_differences_{0};
    LedgerDiscrepancyKind first_kind_{LedgerDiscrepancyKind::BalanceMismatch};
    char first_subject_[kReconSubjectLen]{};
    std::int64_t first_expected_{0};
    std::int64_t first_actual_{0};
};

}  // namespace hy
