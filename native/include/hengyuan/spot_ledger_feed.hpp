// SPDX-License-Identifier: proprietary
// spot_ledger_feed.hpp -- LEDGER-01: user-data fill event -> CanonicalSpotExecution -> durable WAL.
//
// The conversion trusts nothing the event does not say and guesses nothing it does not carry:
//   * scales, side and symbol id come from OrderFillContext (the values recorded locally at submit
//     time), never from the event; the event's own side is only a cross-check;
//   * the symbol name and the base/quote asset names are NOT in the event or in SymbolRules, so the
//     caller supplies them per symbol id (SpotSymbolIdentity). An unknown symbol id is refused;
//   * the event carries the cumulative quote quantity "Z" but not this fill's quote quantity: it is
//     Z minus what the ledger already holds for the order. A missed earlier fill then makes the
//     quantity delta disagree with "l" and the projection refuses the event (CumulativeGap).
// Nothing here parses with a looser rule than the exchange-format parsers already used elsewhere,
// and nothing allocates.

#pragma once

#include <hengyuan/binance_decimal.hpp>
#include <hengyuan/binance_user_data_event.hpp>
#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/order_fill_context.hpp>
#include <hengyuan/spot_ledger_projection.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace hy {

struct SpotSymbolIdentity {
    std::uint32_t symbol_id{0};
    char symbol[kSymbolNameLen]{};
    char base_asset[kLedgerAssetNameLen]{};
    char quote_asset[kLedgerAssetNameLen]{};
};

// False (out untouched) unless every name is a valid ledger symbol / asset and base != quote.
[[nodiscard]] inline bool make_spot_symbol_identity(std::uint32_t symbol_id, std::string_view symbol,
                                                    std::string_view base, std::string_view quote,
                                                    SpotSymbolIdentity& out) noexcept {
    if (symbol.size() >= kSymbolNameLen || !valid_ledger_asset(base) || !valid_ledger_asset(quote) || base == quote) {
        return false;
    }
    SpotSymbolIdentity candidate{};
    candidate.symbol_id = symbol_id;
    std::memcpy(candidate.symbol, symbol.data(), symbol.size());
    std::memcpy(candidate.base_asset, base.data(), base.size());
    std::memcpy(candidate.quote_asset, quote.data(), quote.size());
    if (!valid_ledger_symbol(candidate.symbol)) return false;
    out = candidate;
    return true;
}

enum class SpotFeedResult : std::uint8_t {
    Converted,
    NotAFill,        // not an executionReport TRADE with a trade id: nothing to post, not an error
    UnknownOrder,    // no OrderFillContext entry for the client order id
    UnknownSymbol,   // no SpotSymbolIdentity for the order's symbol id
    SideMismatch,    // the event's side contradicts the side recorded at submit
    BadNumber,       // a decimal field is empty, malformed or has more precision than its scale
    QuoteRegression, // cumulative quote quantity is below what the ledger already holds
    Overflow,        // a derived quantity does not fit in int64
    InvalidEvent,    // the converted value fails the canonical-execution validity rules
};

namespace detail {

template <std::size_t Size>
[[nodiscard]] inline std::string_view feed_text(const char (&buffer)[Size]) noexcept {
    std::size_t length = 0;
    while (length < Size && buffer[length] != '\0') ++length;
    return {buffer, length};
}

}  // namespace detail

// Converts one event. `out` is written only when Converted is returned.
[[nodiscard]] inline SpotFeedResult convert_user_data_fill(const UserDataWsEvent& ev,
                                                           const OrderFillContextEntry* order,
                                                           std::span<const SpotSymbolIdentity> symbols,
                                                           const SpotLedgerProjection& ledger,
                                                           CanonicalSpotExecution& out) noexcept {
    if (ev.kind != UserDataEventKind::ExecutionReport || ev.exec_type != ExecutionType::Trade || ev.trade_id < 0) {
        return SpotFeedResult::NotAFill;
    }
    if (order == nullptr) return SpotFeedResult::UnknownOrder;
    const SpotSymbolIdentity* identity = nullptr;
    for (const auto& candidate : symbols) {
        if (candidate.symbol_id == order->symbol_id) {
            identity = &candidate;
            break;
        }
    }
    if (identity == nullptr) return SpotFeedResult::UnknownSymbol;
    if (ev.side_known && ev.side != order->side) return SpotFeedResult::SideMismatch;

    CanonicalSpotExecution e{};
    e.event_time_ms = ev.event_time_ms;
    e.trade_id = ev.trade_id;
    e.exchange_order_id = ev.exchange_order_id;
    e.symbol_id = order->symbol_id;
    e.side = order->side;
    e.price_scale = order->price_scale;
    e.qty_scale = order->qty_scale;
    e.quote_scale = order->quote_scale;
    e.client_order_id = ev.coid;
    std::memcpy(e.symbol, identity->symbol, sizeof(e.symbol));
    std::memcpy(e.base_asset, identity->base_asset, sizeof(e.base_asset));
    std::memcpy(e.quote_asset, identity->quote_asset, sizeof(e.quote_asset));

    std::int64_t cumulative_quote = 0;
    if (!parse_decimal_to_ticks_with_scale(detail::feed_text(ev.last_price_raw), e.price_scale, e.last_price_ticks) ||
        !parse_decimal_to_ticks_with_scale(detail::feed_text(ev.last_qty_raw), e.qty_scale, e.last_fill_qty_ticks) ||
        !parse_decimal_to_ticks_with_scale(detail::feed_text(ev.cumulative_filled_qty_raw), e.qty_scale,
                                           e.cumulative_filled_qty_ticks) ||
        !parse_decimal_to_ticks_with_scale(detail::feed_text(ev.cumulative_quote_qty_raw), e.quote_scale,
                                           cumulative_quote)) {
        return SpotFeedResult::BadNumber;
    }
    e.cumulative_quote_qty_ticks = cumulative_quote;

    // This fill's quote quantity. A redelivery of a trade the ledger already holds reuses the figure
    // it was posted with (Z minus the order's cumulative would now be zero), so the projection sees the
    // same event again -- AlreadyApplied if identical, DuplicateConflict if anything differs.
    if (const auto* posted = ledger.find_execution(posting_key_of(e)); posted != nullptr) {
        e.last_quote_qty_ticks = posted->last_quote_qty_ticks;
    } else {
        std::int64_t prior_quote = 0;
        SpotLedgerProjection::OrderView known{};
        for (std::size_t i = 0; ledger.order_at(i, known); ++i) {
            if (known.exchange_order_id == ev.exchange_order_id) {
                prior_quote = known.cumulative_quote_qty_ticks;
                break;
            }
        }
        if (cumulative_quote < prior_quote) return SpotFeedResult::QuoteRegression;
        if (!ledger_checked_add(cumulative_quote, -prior_quote, e.last_quote_qty_ticks)) return SpotFeedResult::Overflow;
    }

    // Commission: the fill's own figure and asset, at the fixed balance scale. An absent or zero
    // commission is stored as scale 0 with no asset -- the only form a canonical zero fee may take.
    const auto commission_text = detail::feed_text(ev.commission_raw);
    if (!commission_text.empty()) {
        if (!parse_balance_decimal_to_ticks(commission_text, e.commission_ticks)) return SpotFeedResult::BadNumber;
    }
    if (e.commission_ticks != 0) {
        const auto asset = detail::feed_text(ev.commission_asset);
        if (!valid_ledger_asset(asset)) return SpotFeedResult::BadNumber;
        e.commission_scale = static_cast<std::uint8_t>(kBalanceScale);
        std::memcpy(e.commission_asset, asset.data(), asset.size());
    }

    if (!valid_canonical_execution(e)) return SpotFeedResult::InvalidEvent;
    out = e;
    return SpotFeedResult::Converted;
}

struct SpotFeedOutcome {
    SpotFeedResult conversion{SpotFeedResult::NotAFill};
    LedgerAppendResult append{LedgerAppendResult::Rejected};  // meaningful only when conversion == Converted
    [[nodiscard]] bool posted() const noexcept {
        return conversion == SpotFeedResult::Converted && append == LedgerAppendResult::Applied;
    }
};

// Convert and append in one step. An event that does not convert is never appended.
[[nodiscard]] inline SpotFeedOutcome feed_user_data_fill(DurableSpotLedgerStore& store, const OrderFillContext& orders,
                                                         std::span<const SpotSymbolIdentity> symbols,
                                                         const UserDataWsEvent& ev) noexcept {
    SpotFeedOutcome outcome{};
    CanonicalSpotExecution execution{};
    outcome.conversion = convert_user_data_fill(ev, orders.find(ev.coid.view()), symbols, store.projection(), execution);
    if (outcome.conversion == SpotFeedResult::Converted) outcome.append = store.append_execution(execution);
    return outcome;
}

}  // namespace hy
