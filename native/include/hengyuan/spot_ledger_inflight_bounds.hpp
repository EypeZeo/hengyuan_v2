// SPDX-License-Identifier: proprietary
// spot_ledger_inflight_bounds.hpp -- LEDGER-01: what an order that may still receive fills could account for, and the question "could this balance
// difference be one of those fills?".
//
// The reconcile gate compares the exchange's balances with the ledger's. A difference has two very different causes: an order's fill that the exchange
// has already booked and the user-data stream has not delivered yet (the snapshot is ahead of the ledger: it passes by itself on the next snapshot), or
// something the ledger can never explain (a deposit, a withdrawal, a fill that was lost). The gate cannot tell them apart and closes on both. This header
// is the diagnostic half: it describes the orders that could still be filled and decides whether a difference fits inside what they could account for.
//
// It is a LABEL, not an exemption. Nothing here lets a difference through: the gate stays closed whatever the answer, and the answer only tells the
// operator which kind of block it is looking at ("could be an in-flight fill" is not "is": a deposit of the right size and sign would carry the same label).
//
// What a difference may be, per asset (diff = snapshot total - (opening total + ledger delta)):
//   * the base asset of an order that can still fill: a BUY adds up to its unposted quantity, a SELL removes up to that (the commission in the base
//     asset only moves it toward zero, so the same interval holds);
//   * the quote asset of such an order: a BUY can only lower it, a SELL can only raise it; no magnitude is bounded, because the order's limit price is not
//     in the fill context and a number made up here would be a guess;
//   * any other asset: only lower (a commission paid in it), no magnitude bound, for the same reason.
// And at least one difference must be on the base asset of such an order: otherwise nothing in it is about a fill's quantity.
//
// Fail closed in the label's own direction: an order whose bound cannot be named (quantity unknown, scale beyond the balance scale, symbol unknown, not
// retained by the feeder) makes the whole answer "no".
//
// Fixed capacity, no heap.

#pragma once

#include <hengyuan/account_truth.hpp>
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/spot_ledger_projection.hpp>
#include <hengyuan/spot_ledger_reconciler.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>

namespace hy {

struct InFlightFillBound {
    char base[kLedgerAssetNameLen]{};
    char quote[kLedgerAssetNameLen]{};
    OrderSide side{OrderSide::Buy};
    std::int64_t max_base_ticks{0};  // the unposted quantity, in balance ticks (kBalanceScale): intended quantity less what the ledger holds for the order
};

struct InFlightFillBounds {
    std::array<InFlightFillBound, kMaxInFlight> orders{};
    std::size_t count{0};
    bool complete{true};  // false when some order that may still fill could not be bounded
};

// Where the gate asks for the bounds. Called only when a comparison found a difference, never on the quiet path. A non-owning context, like the other
// taps of this codebase.
struct InFlightBoundsSource {
    using Fn = bool (*)(const void*, InFlightFillBounds&) noexcept;
    const void* context{nullptr};
    Fn fn{nullptr};

    [[nodiscard]] bool valid() const noexcept { return context != nullptr && fn != nullptr; }
    [[nodiscard]] bool fill(InFlightFillBounds& out) const noexcept { return valid() && fn(context, out); }
};

// Quantity ticks of an order (qty_scale decimals) to balance ticks (kBalanceScale decimals). False when the scale is beyond the balance scale or the
// product does not fit.
[[nodiscard]] constexpr bool inflight_qty_to_balance_ticks(std::int64_t qty_ticks, std::uint8_t qty_scale, std::int64_t& out) noexcept {
    if (qty_ticks < 0 || qty_scale > static_cast<std::uint8_t>(kBalanceScale)) return false;
    std::int64_t factor = 1;
    for (int i = qty_scale; i < kBalanceScale; ++i) factor *= 10;
    if (qty_ticks > std::numeric_limits<std::int64_t>::max() / factor) return false;
    out = qty_ticks * factor;
    return true;
}

// True when every difference of the report fits what the bounded orders could account for, and at least one is on the base asset of one of them.
[[nodiscard]] inline bool mismatch_could_be_in_flight_fill(const LedgerReconciliationReport& report, const InFlightFillBounds& bounds) noexcept {
    if (!bounds.complete || bounds.count == 0 || report.count == 0 || report.truncated()) return false;
    bool on_a_base_asset = false;
    for (std::size_t d = 0; d < report.count; ++d) {
        const LedgerDiscrepancy& diff_entry = report.discrepancies[d];
        if (diff_entry.kind != LedgerDiscrepancyKind::BalanceMismatch) return false;
        std::int64_t diff = 0;
        if (diff_entry.expected == std::numeric_limits<std::int64_t>::min() ||
            !ledger_checked_add(diff_entry.actual, -diff_entry.expected, diff) || diff == std::numeric_limits<std::int64_t>::min()) return false;
        const std::string_view asset(diff_entry.subject);

        std::int64_t buy_room = 0;   // the most a base asset can rise
        std::int64_t sell_room = 0;  // the most a base asset can fall
        bool is_base = false, buy_quote = false, sell_quote = false;
        for (std::size_t i = 0; i < bounds.count; ++i) {
            const InFlightFillBound& b = bounds.orders[i];
            if (asset == std::string_view(b.base)) {
                is_base = true;
                std::int64_t& room = b.side == OrderSide::Buy ? buy_room : sell_room;
                if (!ledger_checked_add(room, b.max_base_ticks, room)) return false;
            }
            if (asset == std::string_view(b.quote)) (b.side == OrderSide::Buy ? buy_quote : sell_quote) = true;
        }
        if (is_base) {
            if (diff > buy_room || diff < -sell_room) return false;
            on_a_base_asset = true;
        } else if (buy_quote || sell_quote) {
            if ((diff < 0 && !buy_quote) || (diff > 0 && !sell_quote)) return false;
        } else if (diff > 0) {
            return false;  // nothing in flight could raise an asset that is neither the base nor the quote of an order
        }
    }
    return on_a_base_asset;
}

}  // namespace hy
