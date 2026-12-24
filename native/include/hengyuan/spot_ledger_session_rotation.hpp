// SPDX-License-Identifier: proprietary
// spot_ledger_session_rotation.hpp -- LEDGER-01: keeping the spot ledger and the feeder inside their bounds for a session that outlives them.
//
// Two tables hold one entry per order and both stop at kMaxInFlight (64): the ledger projection (kLedgerMaxOrders) and the feeder's context table.
// Startup rotation (spot_ledger_startup_rotation.hpp) makes room once per process; this makes room while the process runs:
//   * the feeder releases an order only when a report with a final status has closed it, no live table tracks it, and the ledger's current epoch
//     holds nothing of it -- either it never posted a fill, or a rotation retired it. A closed order the ledger still holds stays, so a redelivery of
//     one of its fills still converts and is recognised as applied;
//   * the epoch rotates when the ledger is short of room (3/4 of its events or orders, the same threshold as at startup), or when the feeder's table is
//     3/4 full and a rotation would free closed orders. The orders that keep their progress are those `live` still tracks and those the feeder holds
//     that no report has closed; every other order of the epoch is fenced. A fenced order's later fill is refused by the ledger (RetiredOrder) and,
//     the feeder having released the order, counted as retired_refused rather than as an unknown order;
//   * a rotation that cannot name every live order is deferred, never guessed: retiring an order that is still filling makes the ledger refuse its fills.
//     A rotation that fails leaves the ledger as rotate_epoch() leaves it (unchanged, or Degraded, which closes the reconcile gate); the caller does not
//     retry a failed one.
//
// The caller picks the moment: after startup rotation has run, on the thread that drains the reports -- so no report can arrive between the decision
// and the rotation. It does not have to be a quiet point: an order still resting on the exchange is one of the live orders carried into the new epoch
// (or, when it cannot be named yet, the reason to defer), so a session that always has an order working is maintained too. The clock is the caller's,
// as for startup rotation.

#pragma once

#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/spot_ledger_feeder.hpp>
#include <hengyuan/spot_ledger_startup_rotation.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace hy {

// 3/4 of the feeder's table: what is left is room for the orders that follow.
inline constexpr std::size_t kFeederEvictionThreshold = kMaxInFlight / 4 * 3;

enum class SessionRotationOutcome : std::uint8_t {
    NotDue,                // neither table is short of room
    Evicted,               // closed orders the ledger does not hold were released; no rotation was needed
    Rotated,               // the epoch was closed and the next one started; closed orders were released
    DeferredUnknownOrder,  // a live order could not be named: nothing was rotated this time
    Pressure,              // the feeder's table is 3/4 full and no closed order can be released: nothing a rotation could free
    Failed,                // a rotation was due and was not done (see result): the caller does not retry
};

struct SessionRotationReport {
    SessionRotationOutcome outcome{SessionRotationOutcome::NotDue};
    RotationResult result{RotationResult::Rotated};  // meaningful for Rotated and Failed
    std::size_t events_before{0};
    std::size_t orders_before{0};
    std::size_t retained_before{0};  // the feeder's table before this call
    std::size_t live_orders{0};      // exchange order ids passed as still live
    std::size_t released{0};         // feeder entries released by this call
    std::uint64_t epoch_after{0};
    std::size_t fences_after{0};
};

[[nodiscard]] inline SessionRotationReport maintain_spot_ledger_in_session(DurableSpotLedgerStore& store, SpotLedgerFeeder& feeder,
                                                                           std::int64_t now_ms) noexcept {
    SessionRotationReport report{};
    report.events_before = store.projection().event_count();
    report.orders_before = store.projection().order_count();
    report.retained_before = feeder.retained();
    report.epoch_after = store.epoch();
    report.fences_after = store.projection().fence_count();

    const bool ledger_due = spot_ledger_rotation_due(store.projection());
    if (!ledger_due && report.retained_before < kFeederEvictionThreshold) return report;

    report.released = feeder.evict_closed();  // what needs no rotation: closed orders the ledger does not hold
    const bool feeder_short = feeder.retained() >= kFeederEvictionThreshold;
    if (!ledger_due && !feeder_short) {
        report.outcome = SessionRotationOutcome::Evicted;
        return report;
    }
    if (!ledger_due && feeder.closed_untracked() == 0) {
        report.outcome = report.released > 0 ? SessionRotationOutcome::Evicted : SessionRotationOutcome::Pressure;
        return report;
    }

    std::array<std::int64_t, kMaxInFlight> live{};
    std::size_t live_count = 0;
    if (!feeder.collect_live_orders(live, live_count)) {
        report.outcome = SessionRotationOutcome::DeferredUnknownOrder;
        return report;
    }
    report.live_orders = live_count;
    report.result = store.rotate_epoch(std::span<const std::int64_t>(live.data(), live_count), now_ms);
    report.epoch_after = store.epoch();
    report.fences_after = store.projection().fence_count();
    if (report.result == RotationResult::Rotated) {
        report.released += feeder.evict_closed();
        report.outcome = SessionRotationOutcome::Rotated;
    } else if (report.result == RotationResult::EmptyEpoch) {
        // This epoch posted nothing, so there is nothing to close and nothing a rotation could retire: the room is not there to be made.
        report.outcome = SessionRotationOutcome::Pressure;
    } else {
        report.outcome = SessionRotationOutcome::Failed;
    }
    return report;
}

}  // namespace hy
