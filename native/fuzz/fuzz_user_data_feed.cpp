// SPDX-License-Identifier: proprietary
// Fuzz target: the conversion of a parsed user-data execution report into a ledger fill, spot_ledger_feed.hpp convert_user_data_fill(), and the two small
// enum parsers of binance_user_data_event.hpp that classify the same event (parse_binance_execution_type, parse_binance_list_order_status).
//
// Input: 12 header bytes, then six text fields separated by '\n': last price, last quantity, cumulative filled quantity, cumulative quote quantity, commission,
// commission asset. The header chooses the three scales (taken modulo 21, so 19 and 20 are reached: the converter must refuse them), the event kind and
// execution type, the trade id (7 is the one the second ledger already holds; 254 is trade id 0, 255 is -1), the side flags, the symbol id of the order, and which of two ledgers is
// used (an empty one; one that already holds a fill of the same order). A field of 24 or more bytes is copied WITHOUT a terminator: the buffer is full,
// as a frame that filled it would leave it.
//
// Properties:
//  - `out` is written only when the result is Converted (the header's promise): every other result leaves a sentinel pattern untouched;
//  - a Converted fill passes valid_canonical_execution(), carries the event's trade id and order id and the order's side, and its four decimal fields equal what
//    the independent decimal oracle (fuzz_decimal_oracle.hpp) reads from the same text at the same scale; the commission, when present, is the balance-scale
//    reading of its text;
//  - a fill whose price, quantity, cumulative quantity or cumulative quote text the oracle refuses is never Converted;
//  - the enum parsers accept exactly the documented words.
#include <hengyuan/binance_user_data_event.hpp>
#include <hengyuan/spot_ledger_feed.hpp>

#include "fuzz_check.hpp"
#include "fuzz_decimal_oracle.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace {

constexpr std::size_t kHeader = 12;

struct Fixture {
    hy::SpotLedgerProjection empty;
    hy::SpotLedgerProjection with_prior;
    std::array<hy::SpotSymbolIdentity, 1> symbols{};
    Fixture() {
        FUZZ_CHECK(hy::make_spot_symbol_identity(0, "BTCUSDT", "BTC", "USDT", symbols[0]));
        hy::CanonicalSpotExecution prior{};
        prior.event_time_ms = 1'700'000'000'000;
        prior.trade_id = 7;
        prior.exchange_order_id = 42;
        prior.symbol_id = 0;
        prior.side = hy::OrderSide::Buy;
        prior.price_scale = 2;
        prior.qty_scale = 3;
        prior.quote_scale = 5;
        prior.last_price_ticks = 10'000;
        prior.last_fill_qty_ticks = 1'000;
        prior.last_quote_qty_ticks = 10'000'000;  // 100.00 x 1.000 = 100.00000 at quote scale 5
        prior.cumulative_filled_qty_ticks = 1'000;
        prior.cumulative_quote_qty_ticks = 10'000'000;
        std::memcpy(prior.symbol, "BTCUSDT", 7);
        std::memcpy(prior.base_asset, "BTC", 3);
        std::memcpy(prior.quote_asset, "USDT", 4);
        prior.client_order_id = hy::make_client_order_id(1'700'000'000'000, 1, 0);
        FUZZ_CHECK(with_prior.apply(prior) == hy::LedgerApplyResult::Applied);
    }
};

template <std::size_t N>
void put(char (&buffer)[N], std::string_view text) {
    std::memset(buffer, 0, N);
    if (text.empty()) return;  // an empty view may carry a null pointer, which memcpy must never see
    std::memcpy(buffer, text.data(), text.size() < N ? text.size() : N);  // 24 or more bytes: full, unterminated
}

std::string_view text_of(const char* buffer, std::size_t size) {
    const void* end = std::memchr(buffer, '\0', size);
    return {buffer, end == nullptr ? size : static_cast<std::size_t>(static_cast<const char*>(end) - buffer)};
}

bool in_list(std::string_view s, std::initializer_list<std::string_view> words) {
    for (const auto w : words) {
        if (s == w) return true;
    }
    return false;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const Fixture fixture;
    if (size < kHeader) return 0;

    // The enum parsers, on the text after the header.
    const std::string_view tail(reinterpret_cast<const char*>(data) + kHeader, size - kHeader);
    {
        hy::ExecutionType exec{};
        FUZZ_CHECK(hy::parse_binance_execution_type(tail, exec) == in_list(tail, {"NEW", "CANCELED", "REPLACED", "REJECTED", "TRADE", "EXPIRED", "TRADE_PREVENTION"}));
        hy::ListOrderStatus list{};
        FUZZ_CHECK(hy::parse_binance_list_order_status(tail, list) == in_list(tail, {"EXECUTING", "ALL_DONE", "REJECT"}));
    }

    // The six text fields.
    std::array<std::string_view, 6> fields{};
    {
        std::size_t index = 0;
        std::size_t start = 0;
        for (std::size_t i = 0; i <= tail.size() && index < fields.size(); ++i) {
            if (i == tail.size() || tail[i] == '\n') {
                fields[index++] = tail.substr(start, i - start);
                start = i + 1;
            }
        }
    }

    hy::UserDataWsEvent ev{};
    const unsigned price_scale = data[0] % 21;
    const unsigned qty_scale = data[1] % 21;
    const unsigned quote_scale = data[2] % 21;
    ev.kind = data[3] % 4 == 0 ? hy::UserDataEventKind::BalanceUpdate : hy::UserDataEventKind::ExecutionReport;
    ev.exec_type = data[4] % 8 == 0 ? hy::ExecutionType::New : hy::ExecutionType::Trade;
    ev.trade_id = data[5] == 255 ? -1 : (data[5] == 254 ? 0 : (data[5] % 3 == 0 ? 7 : static_cast<std::int64_t>(data[5])));
    ev.side_known = (data[6] & 1U) != 0;
    ev.side = (data[6] & 2U) != 0 ? hy::OrderSide::Sell : hy::OrderSide::Buy;
    const std::uint32_t symbol_id = (data[7] & 15U) == 0 ? 9U : 0U;  // 9: no such symbol
    const bool use_prior = (data[8] & 1U) != 0;
    const bool order_known = (data[8] & 6U) != 0;
    ev.exchange_order_id = (data[9] & 1U) != 0 ? 42 : 43;
    ev.event_time_ms = 1'700'000'000'500;
    ev.coid = hy::make_client_order_id(1'700'000'000'000, 1, 0);
    put(ev.last_price_raw, fields[0]);
    put(ev.last_qty_raw, fields[1]);
    put(ev.cumulative_filled_qty_raw, fields[2]);
    put(ev.cumulative_quote_qty_raw, fields[3]);
    put(ev.commission_raw, fields[4]);
    put(ev.commission_asset, fields[5]);

    hy::OrderFillContextEntry order{};
    order.symbol_id = symbol_id;
    order.side = hy::OrderSide::Buy;
    order.price_scale = static_cast<std::uint8_t>(price_scale);
    order.qty_scale = static_cast<std::uint8_t>(qty_scale);
    order.quote_scale = static_cast<std::uint8_t>(quote_scale);

    const hy::SpotLedgerProjection& ledger = use_prior ? fixture.with_prior : fixture.empty;
    hy::CanonicalSpotExecution out{};
    std::memset(static_cast<void*>(&out), 0xA5, sizeof(out));  // a poison pattern: the struct is plain data, the cast says so to GCC
    hy::CanonicalSpotExecution before = out;
    const hy::SpotFeedResult result = hy::convert_user_data_fill(ev, order_known ? &order : nullptr, std::span<const hy::SpotSymbolIdentity>(fixture.symbols), ledger, out);

    if (result != hy::SpotFeedResult::Converted) {
        FUZZ_CHECK(std::memcmp(&out, &before, sizeof(out)) == 0);
    } else {
        FUZZ_CHECK(hy::valid_canonical_execution(out));
        FUZZ_CHECK(out.trade_id == ev.trade_id && out.exchange_order_id == ev.exchange_order_id);
        FUZZ_CHECK(out.side == order.side && out.symbol_id == order.symbol_id);
        std::int64_t expected = 0;
        FUZZ_CHECK(fuzz_oracle::decimal_oracle(text_of(ev.last_price_raw, sizeof ev.last_price_raw), price_scale, false, expected) && expected == out.last_price_ticks);
        FUZZ_CHECK(fuzz_oracle::decimal_oracle(text_of(ev.last_qty_raw, sizeof ev.last_qty_raw), qty_scale, false, expected) && expected == out.last_fill_qty_ticks);
        FUZZ_CHECK(fuzz_oracle::decimal_oracle(text_of(ev.cumulative_filled_qty_raw, sizeof ev.cumulative_filled_qty_raw), qty_scale, false, expected) &&
                   expected == out.cumulative_filled_qty_ticks);
        FUZZ_CHECK(fuzz_oracle::decimal_oracle(text_of(ev.cumulative_quote_qty_raw, sizeof ev.cumulative_quote_qty_raw), quote_scale, false, expected) &&
                   expected == out.cumulative_quote_qty_ticks);
        const std::string_view commission = text_of(ev.commission_raw, sizeof ev.commission_raw);
        if (commission.empty()) {
            FUZZ_CHECK(out.commission_ticks == 0);
        } else {
            FUZZ_CHECK(fuzz_oracle::decimal_oracle(commission, 8, true, expected) && expected == out.commission_ticks);
        }
    }

    // The four decimals the converter needs: if the oracle refuses any, it is not Converted.
    std::int64_t ignored = 0;
    const bool all_readable = fuzz_oracle::decimal_oracle(text_of(ev.last_price_raw, sizeof ev.last_price_raw), price_scale, false, ignored) &&
                              fuzz_oracle::decimal_oracle(text_of(ev.last_qty_raw, sizeof ev.last_qty_raw), qty_scale, false, ignored) &&
                              fuzz_oracle::decimal_oracle(text_of(ev.cumulative_filled_qty_raw, sizeof ev.cumulative_filled_qty_raw), qty_scale, false, ignored) &&
                              fuzz_oracle::decimal_oracle(text_of(ev.cumulative_quote_qty_raw, sizeof ev.cumulative_quote_qty_raw), quote_scale, false, ignored);
    if (!all_readable) FUZZ_CHECK(result != hy::SpotFeedResult::Converted);
    // The commission text, when there is one, must be a balance-scale decimal; the side the event states must agree with the order's.
    const std::string_view commission_text = text_of(ev.commission_raw, sizeof ev.commission_raw);
    if (!commission_text.empty() && !fuzz_oracle::decimal_oracle(commission_text, 8, true, ignored)) FUZZ_CHECK(result != hy::SpotFeedResult::Converted);
    if (ev.side_known && ev.side != order.side) FUZZ_CHECK(result != hy::SpotFeedResult::Converted);
    const bool is_trade_fill = ev.trade_id >= 0 && ev.exec_type == hy::ExecutionType::Trade && ev.kind == hy::UserDataEventKind::ExecutionReport;
    FUZZ_CHECK((result == hy::SpotFeedResult::NotAFill) == !is_trade_fill);
    // The refusals come in the converter's order; each one must be given exactly when its own condition holds.
    const bool symbol_known = symbol_id == 0;
    const bool side_clash = ev.side_known && ev.side != order.side;
    if (is_trade_fill) {
        FUZZ_CHECK((result == hy::SpotFeedResult::UnknownOrder) == !order_known);
        if (order_known) FUZZ_CHECK((result == hy::SpotFeedResult::UnknownSymbol) == !symbol_known);
        if (order_known && symbol_known) FUZZ_CHECK((result == hy::SpotFeedResult::SideMismatch) == side_clash);
    }
    // QuoteRegression: the cumulative quote is below what the ledger already holds for the order (the one fill it holds is trade 7 of order 42).
    if (is_trade_fill && order_known && symbol_known && !side_clash && all_readable) {
        const bool posted = use_prior && ev.trade_id == 7 && ev.exchange_order_id == 42;
        std::int64_t cumulative_quote = 0;
        FUZZ_CHECK(fuzz_oracle::decimal_oracle(text_of(ev.cumulative_quote_qty_raw, sizeof ev.cumulative_quote_qty_raw), quote_scale, false, cumulative_quote));
        const std::int64_t prior_quote = (use_prior && ev.exchange_order_id == 42) ? 10'000'000 : 0;
        FUZZ_CHECK((result == hy::SpotFeedResult::QuoteRegression) == (!posted && cumulative_quote < prior_quote));
        if (commission_text.empty()) FUZZ_CHECK(result != hy::SpotFeedResult::BadNumber);
    }
    return 0;
}
