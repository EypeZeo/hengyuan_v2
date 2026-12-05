// SPDX-License-Identifier: proprietary
// spot_ledger_startup_rotation.hpp -- LEDGER-01: the one place that decides to rotate the spot ledger's epoch, at startup.
//
// A ledger epoch is bounded (kLedgerMaxEvents events, kLedgerMaxOrders orders); a full one stops posting. rotate_epoch() (durable_spot_ledger.hpp)
// closes it and starts the next from the ledger's own state. This header says WHEN and for WHICH orders:
//   * only when capacity is running short -- 3/4 of the events or of the orders. Every rotation spends fence room (kLedgerMaxFences) on the
//     orders it retires, so one that is not needed is not made;
//   * only once startup recovery has handed the order table back, once per process. It runs on the loop thread that also drains the reports, so it
//     cannot race one, and the stream is then a fresh connection: nothing the old epoch had already posted is redelivered into the new one. A
//     report drained earlier in the same tick is simply part of the closed epoch, and a live order carries its progress across;
//   * the orders that keep their progress are those the OrderFillContext still tracks -- the only orders a fill can be converted for after a
//     restart (an order outside the table has no scales to post with). Every other order of the epoch is retired and fenced;
//   * only when startup recovery registered EVERY recovered order (RecoveryApplyResult::ok()). recovery_applied() only says recovery was attempted:
//     apply_recovery() stops at the first order it cannot register (no trading rules for its symbol, a full table), and the orders after it are
//     then missing from the table even though they may still be filling. A rotation would retire them -- a durable fence -- and a restart with the
//     rules fixed would refuse their next valid fill. So an incomplete recovery defers the rotation to the next start;
//   * if a tracked order has no exchange order id yet, the ledger cannot say whether it is one of its own, so the rotation is deferred to the next
//     start rather than guessed: retiring an order that is still filling would make the ledger refuse its fills;
//   * a rotation that was due and did not happen for any other reason is a failure the caller must treat as fatal: the ledger is close to full and
//     would otherwise run into the limit mid-session.
//
// The clock is the caller's (never read here), so the decision and its fence times are reproducible in a test.

#pragma once

#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/order_fill_context.hpp>
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/spot_ledger_projection.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace hy {

// 3/4 of a bound: what is left is room for the session that follows.
inline constexpr std::size_t kLedgerRotationEventThreshold = kLedgerMaxEvents / 4 * 3;
inline constexpr std::size_t kLedgerRotationOrderThreshold = kLedgerMaxOrders / 4 * 3;

enum class StartupRotationOutcome : std::uint8_t {
    NotDue,                // capacity is not short: nothing to do
    Rotated,               // the epoch was closed and the next one started
    DeferredRecoveryIncomplete,  // startup recovery did not register every recovered order: not rotated this start
    DeferredUnknownOrder,        // a tracked order has no exchange order id yet: not rotated this start
    Failed,                // due, and not done (see result): the caller must not go on
};

struct StartupRotationReport {
    StartupRotationOutcome outcome{StartupRotationOutcome::NotDue};
    RotationResult result{RotationResult::Rotated};  // meaningful for Rotated and Failed
    std::size_t events_before{0};
    std::size_t orders_before{0};
    std::size_t live_orders{0};       // exchange order ids passed as still live
    std::uint64_t epoch_after{0};
    std::size_t fences_after{0};
};

[[nodiscard]] inline bool spot_ledger_rotation_due(const SpotLedgerProjection& projection) noexcept {
    return projection.event_count() >= kLedgerRotationEventThreshold || projection.order_count() >= kLedgerRotationOrderThreshold;
}

// `now_ms` is wall-clock milliseconds (reconcile_wall_now_ms()); a non-positive value is a Failed rotation, never a skipped one, once it is due.
// `recovery_complete` is the pipeline's recovery_result().ok(): every recovered order is in `fill_context`.
[[nodiscard]] inline StartupRotationReport rotate_spot_ledger_at_startup(DurableSpotLedgerStore& store, const OrderFillContext& fill_context,
                                                                       std::int64_t now_ms, bool recovery_complete) noexcept {
    StartupRotationReport report{};
    report.events_before = store.projection().event_count();
    report.orders_before = store.projection().order_count();
    report.epoch_after = store.epoch();
    report.fences_after = store.projection().fence_count();
    if (!spot_ledger_rotation_due(store.projection())) return report;
    if (!recovery_complete) {
        report.outcome = StartupRotationOutcome::DeferredRecoveryIncomplete;
        return report;
    }

    std::array<std::int64_t, kMaxInFlight> live{};
    std::size_t live_count = 0;
    bool unknown_id = false;
    fill_context.for_each([&](std::string_view, const OrderFillContextEntry& entry) {
        if (entry.exchange_order_id <= 0) {
            unknown_id = true;
        } else if (live_count < live.size()) {
            live[live_count++] = entry.exchange_order_id;
        } else {
            unknown_id = true;  // more tracked orders than the table holds cannot happen; if it does, do not rotate on a partial list
        }
    });
    report.live_orders = live_count;
    if (unknown_id) {
        report.outcome = StartupRotationOutcome::DeferredUnknownOrder;
        return report;
    }
    report.result = store.rotate_epoch(std::span<const std::int64_t>(live.data(), live_count), now_ms);
    report.outcome = report.result == RotationResult::Rotated ? StartupRotationOutcome::Rotated : StartupRotationOutcome::Failed;
    report.epoch_after = store.epoch();
    report.fences_after = store.projection().fence_count();
    return report;
}

}  // namespace hy
