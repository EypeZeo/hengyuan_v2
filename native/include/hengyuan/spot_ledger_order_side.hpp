// SPDX-License-Identifier: proprietary
// spot_ledger_order_side.hpp -- LEDGER-01: what the exchange's own record of an order says next to what the ledger posted for it, and the question
// "is this balance difference a fill the ledger has not received yet?".
//
// The reconcile gate compares balances. A difference has causes that look alike from there: a fill the exchange has booked and the ledger has not
// received (the user-data stream is late, or lost the fill), and something no fill explains (a deposit, a withdrawal, a fee asset the account scope does
// not carry). spot_ledger_inflight_bounds.hpp could only say "could be an in-flight fill", from the quantity an order was SENT with. This header is the
// order side: for every order that may still fill, the exchange is asked what it has filled (REST order query, independent of the user-data stream) and
// that is set against what the ledger posted. Then:
//   * every order agrees           -> no unposted fill exists; the difference is something else (OrdersAgree);
//   * some order has more on the exchange than in the ledger, and the difference fits those quantities (LedgerBehind): the ledger is behind. Expected
//     to end by itself when the stream delivers; if it does not, a fill was lost -- the gate tells the two apart by time;
//   * some order has MORE in the ledger than on the exchange (LedgerAhead): never explained, always a standing difference;
//   * the answer is incomplete (an order could not be asked, a query was not answered) -> NoEvidence. The gate treats it as unexplained.
//
// It is a classification, not an exemption: the gate stays closed whatever the verdict. The ledger is never written from it.
//
// What a difference may be, per asset (diff = snapshot total - (opening total + ledger delta)), given the unposted quantities U (exchange filled
// minus ledger posted, balance ticks):
//   * the base asset of orders with U > 0: a BUY adds at most its U, a SELL removes at most its U (a commission in the base asset only moves it toward
//     zero, so the same interval holds);
//   * the quote asset of such an order: a BUY can only lower it, a SELL can only raise it, no magnitude (the order's price is not in this evidence);
//   * any other asset: only lower (a commission paid in it);
//   * and at least one difference is on the base asset of an order with U > 0.
//
// Fixed capacity, no heap.

#pragma once

#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/spot_ledger_projection.hpp>
#include <hengyuan/spot_ledger_reconciler.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace hy {

struct OrderSideEntry {
    char base[kLedgerAssetNameLen]{};
    char quote[kLedgerAssetNameLen]{};
    OrderSide side{OrderSide::Buy};
    std::int64_t exchange_filled_ticks{0};  // what the exchange's order record says was filled, in balance ticks (kBalanceScale)
    std::int64_t ledger_filled_ticks{0};    // what the ledger's current epoch holds for the order, in balance ticks
};

struct OrderSideEvidence {
    std::array<OrderSideEntry, kMaxInFlight> orders{};
    std::size_t count{0};
    bool complete{true};  // false when some order that may still fill was not answered
};

// Where the gate asks for the evidence. Called only when a comparison found a difference. A non-owning context, like the other taps of this codebase.
// A source may block (a REST query); the caller is the one thread that also runs the reconcile half.
struct OrderSideSource {
    using Fn = bool (*)(const void*, OrderSideEvidence&) noexcept;
    const void* context{nullptr};
    Fn fn{nullptr};

    [[nodiscard]] bool valid() const noexcept { return context != nullptr && fn != nullptr; }
    [[nodiscard]] bool fill(OrderSideEvidence& out) const noexcept { return valid() && fn(context, out); }
};

enum class OrderSideVerdict : std::uint8_t {
    NoEvidence,           // no source, an unanswered order, nothing in flight, or a report that cannot be bounded
    OrdersAgree,          // every order's exchange record equals the ledger: the difference is not an unposted fill
    LedgerAheadOfOrders,  // some order has more in the ledger than the exchange says it filled
    LedgerBehindFits,     // the exchange shows fills the ledger lacks, and the difference fits them
    LedgerBehindNoFit,    // the exchange shows fills the ledger lacks, but the difference is not only that
};

[[nodiscard]] constexpr const char* order_side_verdict_name(OrderSideVerdict verdict) noexcept {
    switch (verdict) {
        case OrderSideVerdict::NoEvidence: return "no_evidence";
        case OrderSideVerdict::OrdersAgree: return "orders_agree";
        case OrderSideVerdict::LedgerAheadOfOrders: return "ledger_ahead_of_orders";
        case OrderSideVerdict::LedgerBehindFits: return "ledger_behind_fits";
        case OrderSideVerdict::LedgerBehindNoFit: return "ledger_behind_no_fit";
    }
    return "?";
}

[[nodiscard]] inline OrderSideVerdict classify_against_order_side(const LedgerReconciliationReport& report, const OrderSideEvidence& evidence) noexcept {
    if (!evidence.complete || evidence.count == 0 || evidence.count > evidence.orders.size() || report.count == 0 || report.truncated()) {
        return OrderSideVerdict::NoEvidence;
    }
    bool any_behind = false;
    for (std::size_t i = 0; i < evidence.count; ++i) {
        const OrderSideEntry& order = evidence.orders[i];
        if (order.exchange_filled_ticks < 0 || order.ledger_filled_ticks < 0) return OrderSideVerdict::NoEvidence;
        if (order.exchange_filled_ticks < order.ledger_filled_ticks) return OrderSideVerdict::LedgerAheadOfOrders;
        if (order.exchange_filled_ticks > order.ledger_filled_ticks) any_behind = true;
    }
    if (!any_behind) return OrderSideVerdict::OrdersAgree;

    bool on_a_base_asset = false;
    for (std::size_t d = 0; d < report.count; ++d) {
        const LedgerDiscrepancy& entry = report.discrepancies[d];
        if (entry.kind != LedgerDiscrepancyKind::BalanceMismatch) return OrderSideVerdict::LedgerBehindNoFit;
        std::int64_t diff = 0;
        if (entry.expected == std::numeric_limits<std::int64_t>::min() || !ledger_checked_add(entry.actual, -entry.expected, diff) ||
            diff == std::numeric_limits<std::int64_t>::min()) {
            return OrderSideVerdict::NoEvidence;
        }
        const std::string_view asset(entry.subject);

        std::int64_t buy_room = 0;   // the most the asset can rise (unposted quantity of buys on it as base)
        std::int64_t sell_room = 0;  // the most the asset can fall
        bool is_base = false, buy_quote = false, sell_quote = false;
        for (std::size_t i = 0; i < evidence.count; ++i) {
            const OrderSideEntry& order = evidence.orders[i];
            if (asset == std::string_view(order.base)) {
                is_base = true;
                std::int64_t& room = order.side == OrderSide::Buy ? buy_room : sell_room;
                if (!ledger_checked_add(room, order.exchange_filled_ticks - order.ledger_filled_ticks, room)) return OrderSideVerdict::NoEvidence;
            }
            if (asset == std::string_view(order.quote)) (order.side == OrderSide::Buy ? buy_quote : sell_quote) = true;
        }
        if (is_base) {
            if (diff > buy_room || diff < -sell_room) return OrderSideVerdict::LedgerBehindNoFit;
            on_a_base_asset = true;
        } else if (buy_quote || sell_quote) {
            if ((diff < 0 && !buy_quote) || (diff > 0 && !sell_quote)) return OrderSideVerdict::LedgerBehindNoFit;
        } else if (diff > 0) {
            return OrderSideVerdict::LedgerBehindNoFit;
        }
    }
    return on_a_base_asset ? OrderSideVerdict::LedgerBehindFits : OrderSideVerdict::LedgerBehindNoFit;
}

}  // namespace hy
