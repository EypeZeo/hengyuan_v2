// SPDX-License-Identifier: proprietary
// spot_ledger_reconciler.hpp -- LEDGER-01 post-restart consistency report.
//
// Read-only. Compares three views of one account and lists every difference with a reason code:
//   * the ledger projection (what the durable WAL says was filled and paid),
//   * the order lifecycle records (what the order state machine says was filled),
//   * two authoritative account snapshots (the opening one taken when the ledger was empty, and the
//     current one).
// A balance is checked as  current_total == opening_total + ledger_delta  per asset. The ledger never
// reads a balance back to post anything: a difference only ever produces a report line and the
// block_risk_increase flag. Deposits, withdrawals and fees the ledger does not carry show up as
// BalanceMismatch lines -- they are explained by the operator, never silently absorbed.
//
// No heap allocation: the report is a fixed-capacity value.

#pragma once

#include <hengyuan/account_truth.hpp>
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/spot_ledger_projection.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>

namespace hy {

inline constexpr std::size_t kReconMaxDiscrepancies = 64;
inline constexpr std::size_t kReconSubjectLen = kClientOrderIdLen + 1;

enum class LedgerDiscrepancyKind : std::uint8_t {
    OrderUnknownToLifecycle = 1,  // ledger holds fills for an order the lifecycle never recorded
    OrderUnknownToLedger,         // lifecycle shows fills for an order the ledger never posted
    LedgerBehindLifecycle,        // ledger cumulative quantity < lifecycle filled quantity
    LedgerAheadOfLifecycle,       // ledger cumulative quantity > lifecycle filled quantity
    OrderIdMismatch,              // same client order id, different exchange order id
    BaselineMissing,              // no opening snapshot: balances cannot be compared
    SnapshotMissing,              // no current snapshot: balances cannot be compared
    SnapshotNotNewer,             // current snapshot is not newer than the opening one
    BalanceMismatch,              // current_total != opening_total + ledger_delta beyond tolerance
    ArithmeticOverflow,           // a balance comparison could not be computed without overflowing
};

struct LedgerDiscrepancy {
    LedgerDiscrepancyKind kind{LedgerDiscrepancyKind::BalanceMismatch};
    char subject[kReconSubjectLen]{};  // asset name or client order id, NUL-terminated
    std::int64_t expected{0};          // what the other views imply (see the kind)
    std::int64_t actual{0};            // what the ledger or the current snapshot holds
};

struct LedgerReconciliationReport {
    std::array<LedgerDiscrepancy, kReconMaxDiscrepancies> discrepancies{};
    std::size_t count{0};            // entries stored in `discrepancies`
    std::size_t total{0};            // every difference found, including ones that did not fit
    std::uint64_t ledger_state_hash{0};
    std::size_t ledger_event_count{0};
    bool balances_checked{false};

    [[nodiscard]] bool truncated() const noexcept { return total > count; }
    [[nodiscard]] bool consistent() const noexcept { return total == 0 && balances_checked; }
    // A missing comparison is not a clean bill: an unverified ledger also blocks risk increase.
    [[nodiscard]] bool block_risk_increase() const noexcept { return !consistent(); }
};

struct LedgerReconcileInput {
    const SpotLedgerProjection& ledger;
    std::span<const OrderRecord> orders;
    const AccountSnapshot& opening;
    const AccountSnapshot& current;
    // Largest |difference| in balance ticks (kBalanceScale) still treated as equal -- one asset quantum.
    // Negative values are treated as zero.
    std::int64_t tolerance_ticks{0};
};

namespace detail {

inline void recon_add(LedgerReconciliationReport& report, LedgerDiscrepancyKind kind, std::string_view subject,
                      std::int64_t expected, std::int64_t actual) noexcept {
    ++report.total;
    if (report.count >= report.discrepancies.size()) return;
    auto& entry = report.discrepancies[report.count++];
    entry.kind = kind;
    const std::size_t n = std::min(subject.size(), kReconSubjectLen - 1);
    std::memcpy(entry.subject, subject.data(), n);
    entry.subject[n] = '\0';
    entry.expected = expected;
    entry.actual = actual;
}

inline bool recon_total_of(const AccountSnapshot& snapshot, std::string_view asset, std::int64_t& out) noexcept {
    const auto* balance = snapshot.find(asset);
    if (balance == nullptr) {
        out = 0;
        return true;
    }
    return balance->total(out);
}

inline void recon_check_asset(LedgerReconciliationReport& report, const LedgerReconcileInput& in,
                              std::string_view asset, std::int64_t ledger_delta,
                              std::int64_t tolerance) noexcept {
    std::int64_t opening = 0, current = 0, expected = 0, diff = 0;
    if (!recon_total_of(in.opening, asset, opening) || !recon_total_of(in.current, asset, current) ||
        !ledger_checked_add(opening, ledger_delta, expected) || !ledger_checked_add(current, -expected, diff)) {
        recon_add(report, LedgerDiscrepancyKind::ArithmeticOverflow, asset, 0, 0);
        return;
    }
    // diff == std::numeric_limits<int64>::min() cannot be negated; it is far beyond any tolerance.
    const bool within = diff != std::numeric_limits<std::int64_t>::min() && (diff < 0 ? -diff : diff) <= tolerance;
    if (!within) recon_add(report, LedgerDiscrepancyKind::BalanceMismatch, asset, expected, current);
}

// The balance half of the comparison: current_total == opening_total + ledger_delta per asset, plus the baseline and snapshot-order checks.
inline void recon_balances(LedgerReconciliationReport& report, const LedgerReconcileInput& in) noexcept {
    const bool have_opening = in.opening.timestamp_ms() > 0;
    const bool have_current = in.current.timestamp_ms() > 0;
    if (!have_opening) detail::recon_add(report, LedgerDiscrepancyKind::BaselineMissing, "", 0, 0);
    if (!have_current) detail::recon_add(report, LedgerDiscrepancyKind::SnapshotMissing, "", 0, 0);
    if (have_opening && have_current && in.current.timestamp_ms() <= in.opening.timestamp_ms()) {
        detail::recon_add(report, LedgerDiscrepancyKind::SnapshotNotNewer, "", in.opening.timestamp_ms(),
                          in.current.timestamp_ms());
    } else if (have_opening && have_current) {
        report.balances_checked = true;
        const std::int64_t tolerance = in.tolerance_ticks > 0 ? in.tolerance_ticks : 0;
        SpotLedgerProjection::AssetView ledger_asset{};
        // Each asset once: the ledger's, then opening-only ones, then current-only ones.
        for (std::size_t i = 0; in.ledger.asset_at(i, ledger_asset); ++i) {
            detail::recon_check_asset(report, in, ledger_asset.asset, ledger_asset.balance_ticks, tolerance);
        }
        const auto in_ledger = [&](std::string_view name) {
            SpotLedgerProjection::AssetView view{};
            for (std::size_t i = 0; in.ledger.asset_at(i, view); ++i) {
                if (view.asset == name) return true;
            }
            return false;
        };
        for (const auto& balance : in.opening.assets()) {
            if (!in_ledger(balance.asset_name())) detail::recon_check_asset(report, in, balance.asset_name(), 0, tolerance);
        }
        for (const auto& balance : in.current.assets()) {
            if (!in_ledger(balance.asset_name()) && in.opening.find(balance.asset_name()) == nullptr) {
                detail::recon_check_asset(report, in, balance.asset_name(), 0, tolerance);
            }
        }
    }
}

}  // namespace detail

[[nodiscard]] inline LedgerReconciliationReport reconcile_spot_ledger(const LedgerReconcileInput& in) noexcept {
    LedgerReconciliationReport report{};
    report.ledger_state_hash = in.ledger.state_hash();
    report.ledger_event_count = in.ledger.event_count();

    // --- orders: ledger side ---
    SpotLedgerProjection::OrderView order{};
    for (std::size_t i = 0; in.ledger.order_at(i, order); ++i) {
        const OrderRecord* record = nullptr;
        for (const auto& candidate : in.orders) {
            if (candidate.client_order_id.view() == order.client_order_id) {
                record = &candidate;
                break;
            }
        }
        if (record == nullptr) {
            detail::recon_add(report, LedgerDiscrepancyKind::OrderUnknownToLifecycle, order.client_order_id, 0,
                              order.cumulative_filled_qty_ticks);
            continue;
        }
        if (record->exchange_order_id != 0 && record->exchange_order_id != order.exchange_order_id) {
            detail::recon_add(report, LedgerDiscrepancyKind::OrderIdMismatch, order.client_order_id,
                              record->exchange_order_id, order.exchange_order_id);
        }
        if (order.cumulative_filled_qty_ticks < record->filled_qty_ticks) {
            detail::recon_add(report, LedgerDiscrepancyKind::LedgerBehindLifecycle, order.client_order_id,
                              record->filled_qty_ticks, order.cumulative_filled_qty_ticks);
        } else if (order.cumulative_filled_qty_ticks > record->filled_qty_ticks) {
            detail::recon_add(report, LedgerDiscrepancyKind::LedgerAheadOfLifecycle, order.client_order_id,
                              record->filled_qty_ticks, order.cumulative_filled_qty_ticks);
        }
    }

    // --- orders: lifecycle side (fills the ledger never saw) ---
    for (const auto& record : in.orders) {
        if (record.filled_qty_ticks <= 0) continue;
        bool posted = false;
        for (std::size_t i = 0; in.ledger.order_at(i, order); ++i) {
            if (order.client_order_id == record.client_order_id.view()) {
                posted = true;
                break;
            }
        }
        // An order closed out in an earlier ledger epoch had all its fills posted; the ledger keeps only its fence, not its figures.
        if (!posted && record.exchange_order_id != 0 && in.ledger.is_fenced(record.exchange_order_id)) posted = true;
        if (!posted) {
            detail::recon_add(report, LedgerDiscrepancyKind::OrderUnknownToLedger, record.client_order_id.view(),
                              record.filled_qty_ticks, 0);
        }
    }

    // --- balances ---
    detail::recon_balances(report, in);
    return report;
}

// The balances half on its own, for a caller that has no complete order-lifecycle view (the order tracker keeps in-flight orders only, so every
// completed order would read as OrderUnknownToLifecycle). Same rules, same report type; block_risk_increase() means what it does above.
[[nodiscard]] inline LedgerReconciliationReport reconcile_spot_ledger_balances(const SpotLedgerProjection& ledger,
                                                                             const AccountSnapshot& opening,
                                                                             const AccountSnapshot& current,
                                                                             std::int64_t tolerance_ticks) noexcept {
    LedgerReconciliationReport report{};
    report.ledger_state_hash = ledger.state_hash();
    report.ledger_event_count = ledger.event_count();
    detail::recon_balances(report, LedgerReconcileInput{ledger, {}, opening, current, tolerance_ticks});
    return report;
}

}  // namespace hy
