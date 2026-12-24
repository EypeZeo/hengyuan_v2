// SPDX-License-Identifier: proprietary
// Fuzz target: binance_ws_api_codec.hpp WsApiCodec::parse(), the response/event side of the spot WebSocket API, fed the bytes of one frame.
//
// Properties, all taken from the header's own contract:
//  - a frame above kWsApiMaxMessageBytes is FrameTooLarge and nothing else is; every other result is one of the six listed;
//  - on every failure `out` is left empty (kind Unknown, never partially filled); on Ok the kind is Response or Event;
//  - the codec is reusable: parsing the same frame twice, with an unrelated frame between, gives the same result and the same frame (no state leaks from one
//    frame into the next);
//  - an Ok response has a status in 100..599 and at most kMaxListedSubscriptions listed subscriptions;
//  - an Ok executionReport has a client order id of 1..36 characters from [A-Za-z0-9._:/-] and a non-empty cumulative filled quantity (anything else must have
//    been ExecutionReportIncomplete, never a half-filled report); every text field of an Ok event is NUL-terminated inside its buffer.
#include <hengyuan/binance_ws_api_codec.hpp>

#include "fuzz_check.hpp"

#include <cstdint>
#include <cstring>
#include <string_view>

namespace {

template <std::size_t N>
bool terminated(const char (&buffer)[N]) {
    return std::memchr(buffer, '\0', N) != nullptr;
}

bool valid_client_order_id(const hy::ClientOrderId& coid) {
    if (!terminated(coid.id)) return false;
    const std::size_t length = std::strlen(coid.id);
    if (length == 0 || length > hy::kClientOrderIdLen) return false;
    for (std::size_t i = 0; i < length; ++i) {
        const char c = coid.id[i];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == ':' || c == '/' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// Field by field: the frame is a trivially copyable struct with padding, and two parses need not leave the same padding bytes.
template <std::size_t N>
bool same_text(const char (&a)[N], const char (&b)[N]) {
    return std::memcmp(a, b, N) == 0;  // the buffers are zero-filled by the parser's value-initialisation
}

bool same_event(const hy::UserDataWsEvent& a, const hy::UserDataWsEvent& b) {
    return a.event_time_ms == b.event_time_ms && a.exchange_order_id == b.exchange_order_id && a.transaction_time_ms == b.transaction_time_ms &&
           a.generation == b.generation && a.subscription_id == b.subscription_id && a.trade_id == b.trade_id && a.order_list_id == b.order_list_id &&
           same_text(a.coid.id, b.coid.id) && same_text(a.last_qty_raw, b.last_qty_raw) && same_text(a.cumulative_filled_qty_raw, b.cumulative_filled_qty_raw) &&
           same_text(a.cumulative_quote_qty_raw, b.cumulative_quote_qty_raw) && same_text(a.last_price_raw, b.last_price_raw) &&
           same_text(a.order_qty_raw, b.order_qty_raw) && same_text(a.order_price_raw, b.order_price_raw) && same_text(a.commission_raw, b.commission_raw) &&
           same_text(a.commission_asset, b.commission_asset) && same_text(a.asset, b.asset) && same_text(a.delta_raw, b.delta_raw) && a.kind == b.kind &&
           a.side == b.side && a.side_known == b.side_known && a.order_status == b.order_status && a.order_status_known == b.order_status_known &&
           a.exec_type == b.exec_type && a.tif_is_gtc == b.tif_is_gtc && a.list_order_status == b.list_order_status;
}

bool same_response(const hy::WsApiResponse& a, const hy::WsApiResponse& b) {
    return a.id_known == b.id_known && a.id == b.id && a.status == b.status && a.has_result == b.has_result && a.has_error == b.has_error &&
           a.error_code == b.error_code && a.retry_after_ms == b.retry_after_ms && a.has_subscription_id == b.has_subscription_id &&
           a.subscription_id == b.subscription_id && a.has_subscription_list == b.has_subscription_list &&
           a.subscription_list_truncated == b.subscription_list_truncated && a.subscription_list_malformed == b.subscription_list_malformed &&
           a.subscription_count == b.subscription_count && a.subscription_ids == b.subscription_ids;
}

bool same_frame(const hy::WsApiFrame& a, const hy::WsApiFrame& b) { return a.kind == b.kind && same_response(a.response, b.response) && same_event(a.event, b.event); }

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static hy::WsApiCodec codec;  // 0.6 MiB of parser memory, allocated once like in production
    const std::string_view body(reinterpret_cast<const char*>(data), size);

    hy::WsApiFrame frame{};
    const hy::WsApiParseResult result = codec.parse(body, frame);
    FUZZ_CHECK(static_cast<std::uint8_t>(result) <= static_cast<std::uint8_t>(hy::WsApiParseResult::ExecutionReportIncomplete));
    FUZZ_CHECK((result == hy::WsApiParseResult::FrameTooLarge) == (size > hy::kWsApiMaxMessageBytes));

    if (result != hy::WsApiParseResult::Ok) {
        FUZZ_CHECK(frame.kind == hy::WsApiFrameKind::Unknown);
        hy::WsApiFrame empty{};
        FUZZ_CHECK(same_frame(frame, empty));
    } else if (frame.kind == hy::WsApiFrameKind::Response) {
        const auto& r = frame.response;
        FUZZ_CHECK(r.status >= 100 && r.status <= 599);
        FUZZ_CHECK(r.subscription_count <= hy::kMaxListedSubscriptions);
        FUZZ_CHECK(!r.subscription_list_truncated || r.subscription_count == hy::kMaxListedSubscriptions);
        FUZZ_CHECK(r.retry_after_ms >= 0);
        FUZZ_CHECK(!r.has_subscription_list || !r.has_subscription_id);
    } else {
        FUZZ_CHECK(frame.kind == hy::WsApiFrameKind::Event);
        const auto& e = frame.event;
        FUZZ_CHECK(e.subscription_id >= -1);
        FUZZ_CHECK(terminated(e.last_qty_raw) && terminated(e.cumulative_filled_qty_raw) && terminated(e.cumulative_quote_qty_raw));
        FUZZ_CHECK(terminated(e.last_price_raw) && terminated(e.order_qty_raw) && terminated(e.order_price_raw) && terminated(e.commission_raw));
        FUZZ_CHECK(terminated(e.commission_asset) && terminated(e.asset) && terminated(e.delta_raw));
        if (e.kind == hy::UserDataEventKind::ExecutionReport) {
            FUZZ_CHECK(valid_client_order_id(e.coid));
            FUZZ_CHECK(e.cumulative_filled_qty_raw[0] != '\0');
        }
    }

    // Reusable: an unrelated frame in between must not change what the same frame parses to.
    hy::WsApiFrame between{};
    (void)codec.parse(R"({"id":9,"status":200,"result":{"subscriptionId":3}})", between);
    hy::WsApiFrame again{};
    const hy::WsApiParseResult second = codec.parse(body, again);
    FUZZ_CHECK(second == result);
    FUZZ_CHECK(same_frame(frame, again));
    return 0;
}
