// SPDX-License-Identifier: proprietary
// binance_private_rest.hpp — Binance L4 read-only private REST client (§3/§4 of
// docs/BINANCE_PRIVATE_REST_L4_SPEC.md rev 72).
//
// Two GET endpoints, built on the already-shipped L4 signing foundation
// (binance_signer.hpp/binance_environment.hpp/binance_query_signing.hpp/
// binance_clock_sync.hpp — all landed separately, this file is their first real
// network consumer):
//
//   - GET /api/v3/time (§3, public, unauthenticated): closes the loop
//     binance_clock_sync.hpp's own header comment describes as "out of scope" —
//     that file has offline-only ClockOffsetSnapshot/compute_clock_offset()/
//     ClockOffsetPublisher machinery that nothing has ever actually driven with a
//     real round trip until this file's sync_clock().
//   - GET /api/v3/account (§4, signed, USER_DATA): backs account_truth.hpp's
//     AccountSnapshot. Fails closed on every one of §4.1-4.4's schema/precision/
//     capacity conditions — the fetch either produces a complete, correctly-scaled
//     snapshot or it changes nothing.
//   - GET /api/v3/exchangeInfo (§5, public, unauthenticated): fetch_exchange_info()
//     below. Symbol-registry durability/hot-swap (SymbolRegistry, §5.3/§5.3.1) is
//     symbol_registry.hpp's job, not this file's — this function only fetches and
//     parses the HTTP response into a caller-owned ParsedExchangeInfo, the same
//     "write into what the caller passed in, own nothing" shape as fetch_account().
//
// Explicit non-goals for this slice (see docs/SPEC_INVARIANTS.md's L4 entries and
// the spec's own §6/§7/§9/§10 sections): GET /api/v3/order (§6, reconciliation),
// rate-limit header accounting (§7), the single-owner actor/scheduler thread model
// (§9), and a concrete durable_control_plane.hpp-backed persistence implementation
// (§10, whose ABI surface already exists per docs/SPEC_INVARIANTS.md but has no
// durability requirement from §3/§4 specifically — §5.3.1's registry snapshot is
// the first place the spec actually mandates a durable ACK-before-publish write,
// implemented in symbol_registry.hpp, not here). This client also does not itself
// enforce the single-owner-thread discipline BoundHmacCredentials/§9 require — same
// contract BoundHmacCredentials already has (construct + every sign()/copy_api_key()
// call from one thread), the caller's responsibility, not this class's.
//
// Structurally mirrors binance_rest_snapshot.hpp's coroutine skeleton (resolve ->
// connect -> TLS handshake -> write -> read, each with its own bounded deadline) —
// per spec §8, reusing that PLUMBING is correct, but the SECURITY posture is
// independently specified here: header_limit()+body_limit() both configured before
// reading (not just the latter), no Accept-Encoding is ever sent (never negotiates
// compression), the connection is always force-closed after use (single-shot calls,
// like the existing depth-snapshot fetcher), and every coroutine catches `...`
// (broader than binance_rest_snapshot.hpp's own `boost::system::system_error`-only
// catch — spec §8 explicitly requires converting ANY exception, not just Boost's).
//
// Governance: L4 (real network I/O + real HMAC signing via already-bound
// credentials; no order submission — every request here is a GET).

#pragma once

#include <hengyuan/account_truth.hpp>
#include <hengyuan/binance_clock_sync.hpp>
#include <hengyuan/binance_decimal.hpp>
#include <hengyuan/binance_environment.hpp>
#include <hengyuan/binance_query_signing.hpp>
#include <hengyuan/binance_tls.hpp>
#include <hengyuan/live_submit_orchestrator.hpp>
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/order_tracker.hpp>
#include <hengyuan/owner_cancel_approval.hpp>
#include <hengyuan/rest_rate_limit_freeze.hpp>
#include <hengyuan/rest_test_seam.hpp>
#include <hengyuan/spot_rate_limit_budget.hpp>

#include <boost/asio.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>

#include <openssl/err.h>
#include <openssl/sslerr.h>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100)
#endif
#include <simdjson.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace hy {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

// host is NOT part of this config — it comes from the bound EnvironmentBinding, so there is
// exactly one source of truth for "which environment am I talking to" (the same reasoning
// EnvironmentBinding's own header comment gives for hardcoding host/credential-env-var-name
// per factory: no parameter a caller could pass to accidentally cross environments).
struct PrivateRestConfig {
    std::string port = "443";
    // Binance's own recvWindow business parameter (§2.1) — how long, from `timestamp`, the
    // server accepts this request as still fresh. Not related to this client's own network
    // timeouts below (which bound how long WE wait for the network) -- but the two interact
    // operationally: if the sum of the timeout fields below (resolve+connect+handshake+write)
    // approaches or exceeds recv_window_ms, a request that's slow to actually leave this
    // process can arrive with an already-stale signed timestamp and get rejected by Binance
    // with -1021 ("Timestamp for this request was outside of the recvWindow"). Keep that sum
    // comfortably under recv_window_ms; this is a documentation reminder, not a checked
    // invariant -- validating it would need its own design (e.g. what to do when violated).
    std::int64_t recv_window_ms = 5000;

    // Deliberately no connect-target override and no extra trust anchor in here (audit P1-001, fault
    // case FI-032): a configuration must not be able to redirect a signed request or add a CA. A test
    // that has to point the client at a loopback fixture does it through a RestTestSeam
    // (rest_test_seam.hpp), which no *Config can carry.

    // Batch H, H2: per-stage network timeouts for the three coroutines below
    // (fetch_server_time_coro/fetch_signed_body_coro/fetch_public_body_coro), one field per
    // PrivateRestError stage (Resolve/Connect/TlsHandshake/Write/Read) they can each fail
    // with. Defaults match this file's long-standing hardcoded values exactly, so a
    // default-constructed PrivateRestConfig{} preserves prior behavior byte-for-byte.
    // <= 0 is treated as "unset" and falls back to the default via the effective_*() accessors
    // below, rather than being passed straight to Asio's expires_after() (which would fire
    // immediately on a non-positive duration).
    std::int64_t resolve_timeout_ms{5000};
    std::int64_t connect_timeout_ms{5000};
    std::int64_t handshake_timeout_ms{5000};
    std::int64_t write_timeout_ms{5000};
    std::int64_t read_timeout_ms{10000};

    std::int64_t effective_resolve_timeout_ms() const noexcept {
        return resolve_timeout_ms > 0 ? resolve_timeout_ms : 5000;
    }
    std::int64_t effective_connect_timeout_ms() const noexcept {
        return connect_timeout_ms > 0 ? connect_timeout_ms : 5000;
    }
    std::int64_t effective_handshake_timeout_ms() const noexcept {
        return handshake_timeout_ms > 0 ? handshake_timeout_ms : 5000;
    }
    std::int64_t effective_write_timeout_ms() const noexcept {
        return write_timeout_ms > 0 ? write_timeout_ms : 5000;
    }
    std::int64_t effective_read_timeout_ms() const noexcept {
        return read_timeout_ms > 0 ? read_timeout_ms : 10000;
    }
};

enum class PrivateRestError : std::uint8_t {
    None = 0,
    InvalidConfig = 1,
    Resolve = 2,
    Connect = 3,
    TlsHandshake = 4,
    Write = 5,
    Read = 6,
    HttpStatus = 7,
    JsonParse = 8,
    MalformedResponse = 9,   // §4.1 schema failure or §4.2 conversion failure
    CapacityExceeded = 10,   // §4.3: more nonzero-balance assets than kMaxAssets
    ClockNotFresh = 11,      // §2.2: no fresh clock-offset snapshot -- fail closed, never signs
                              // with uncalibrated local system time
    SigningFailed = 12,      // build_canonical_query()/build_signed_query()/copy_api_key()
    ClockSkewTooLarge = 13,  // §2.2: the fetched offset exceeds the transport policy's recv window --
                              // not published (a broken local clock or a wrong serverTime)
    RateLimitExhausted = 14, // the local rate-limit budget refused this request: nothing was sent (L4 §7.4)
    CancelNotAuthorized = 15,
    RateLimitFrozen = 16,    // the exchange answered 429/418 and the wait is not over (L4 §7.3): nothing was sent
};

enum class TlsHandshakeFailure : std::uint8_t {
    None,
    Timeout,
    Interrupted,
    CertificateRejected,
    Other,
};

struct RestReadDiagnostics {
    std::uint16_t http_status{0};  // populated when a response has a non-200 status
    TlsHandshakeFailure tls_failure{TlsHandshakeFailure::None};
    boost::system::error_code tls_error;
    long tls_verify_result{X509_V_OK};
};

struct ServerTimeReadDiagnostics : RestReadDiagnostics {
    bool malformed_http{false};
    std::optional<std::int64_t> rejected_round_trip_ms;
};

// §4.2's parse_balance_decimal_to_ticks() moved to binance_decimal.hpp (L4 §5 / PR 5b): the
// exchangeInfo parser below (fetch_exchange_info()) needs the same function for the
// MIN_NOTIONAL/NOTIONAL filter, but symbol_registry.hpp — which also needs it — must not pull in
// this file's Boost/Beast/OpenSSL network dependency just to reuse a pure decimal parser. See
// binance_decimal.hpp's header comment for the full three-function split. Signature and behavior
// are unchanged; every call site in this file is unaffected.

// §3: `{"serverTime": <ms>}`. A negative value is rejected outright (Binance never returns
// one; a negative "server time" would corrupt every downstream RTT/offset computation that
// assumes a monotonically-sane epoch millisecond count).
inline bool parse_server_time_response(std::string_view body,
                                        std::int64_t& out_server_time_ms) {
    auto padded = simdjson::padded_string(body);
    simdjson::ondemand::parser parser;
    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc)) return false;

    std::int64_t v = 0;
    if (doc["serverTime"].get_int64().get(v) != simdjson::SUCCESS) return false;
    if (v < 0) return false;
    out_server_time_ms = v;
    return true;
}

// §4.1-§4.3: schema validation + lossless conversion + capacity, collapsed to the single
// §4.4 outcome contract -- `out` is left completely UNCHANGED on any failure path (this
// function builds through an AccountSnapshotBuilder -- the only way to make an AssetBalance,
// which also refuses empty/overlong/unprintable/duplicate names and negative or overflowing
// balances -- and only assigns to `out` once, at the very end, on total success).
// `timestamp_ms` is the server-calibrated time the request was signed with: fetch_account()
// passes the same timestamp (the clock token's server_ms()) already issued for this request's signature, so the
// snapshot's timestamp and its own HTTP request's timestamp are the same value, not two
// independent clock reads. A non-positive timestamp is refused as ClockNotFresh before
// anything is parsed (0 is the "never fetched" value, only a default snapshot has it).
namespace detail {

// The body of every parse_account_response() overload. `uid_out`, when given, makes the "uid" field REQUIRED (a positive integer; 0 is "no
// account" for the store binding) and is assigned only on total success, like `out`.
//
// `scope`, when given and non-empty (account_truth.hpp::AccountAssetScope, spec 4.3 "declared scope"): a balances[] entry whose asset is NOT in it
// is counted and otherwise left alone -- no decimal conversion, no name check, no slot -- while every entry, in scope or not, still has to be an
// object with the three string fields (4.1: the shape of the answer is judged whole). Every in-scope entry is judged exactly as before. Without a
// scope (nullptr or empty) the original all-or-fail contract holds: every non-zero asset must be representable. `report`, when given, is assigned
// only on total success, like `out`.
inline PrivateRestError parse_account_response_impl(std::string_view body, std::int64_t timestamp_ms, AccountSnapshot& out,
                                                    std::uint64_t* uid_out, const AccountAssetScope* scope = nullptr,
                                                    AccountParseReport* report = nullptr) {
    if (timestamp_ms <= 0) return PrivateRestError::ClockNotFresh;
    const bool scoped = scope != nullptr && scope->active();

    auto padded = simdjson::padded_string(body);
    simdjson::ondemand::parser parser;
    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc)) return PrivateRestError::JsonParse;

    bool can_trade = false;
    if (doc["canTrade"].get_bool().get(can_trade) != simdjson::SUCCESS) {
        return PrivateRestError::MalformedResponse;
    }

    // Read before the balances array is walked: the document is consumed front to back, and "uid" is one field of the same object.
    std::uint64_t uid = 0;
    if (uid_out != nullptr) {
        if (doc["uid"].get_uint64().get(uid) != simdjson::SUCCESS || uid == 0) return PrivateRestError::MalformedResponse;
    }

    simdjson::ondemand::array balances;
    if (doc["balances"].get_array().get(balances) != simdjson::SUCCESS) {
        return PrivateRestError::MalformedResponse;
    }

    AccountSnapshotBuilder builder;
    builder.set_can_trade(can_trade);

    // The answer is bounded by the SignedJson response cap (256 KiB, transport_policy.hpp), a few thousand entries at most: 32 bits cannot wrap.
    AccountParseReport counts{};
    counts.scoped = scoped;

    for (auto entry_result : balances) {
        simdjson::ondemand::object entry;
        if (entry_result.get_object().get(entry) != simdjson::SUCCESS) {
            return PrivateRestError::MalformedResponse;
        }

        std::string_view asset_sv, free_sv, locked_sv;
        if (entry["asset"].get_string().get(asset_sv) != simdjson::SUCCESS) {
            return PrivateRestError::MalformedResponse;
        }
        if (entry["free"].get_string().get(free_sv) != simdjson::SUCCESS) {
            return PrivateRestError::MalformedResponse;
        }
        if (entry["locked"].get_string().get(locked_sv) != simdjson::SUCCESS) {
            return PrivateRestError::MalformedResponse;
        }
        ++counts.entries;

        // An asset the caller did not declare (AccountAssetScope): counted, never converted, name-checked or stored. The decision is made on the
        // name alone, so a declared asset cannot be skipped by anything else about its entry, and an undeclared one cannot fail the fetch by being
        // unrepresentable (a name the snapshot cannot hold, a balance past int64, a 33rd slot) -- which is the whole point.
        if (scoped && !scope->contains(asset_sv)) {
            ++counts.out_of_scope;
            continue;
        }

        std::int64_t free_ticks = 0, locked_ticks = 0;
        if (!parse_balance_decimal_to_ticks(free_sv, free_ticks)) {
            return PrivateRestError::MalformedResponse;
        }
        if (!parse_balance_decimal_to_ticks(locked_sv, locked_ticks)) {
            return PrivateRestError::MalformedResponse;
        }

        // §4.3: zero-balance assets don't consume a slot. Comparing the PARSED value (not the
        // raw string) so this is correct regardless of which zero spelling Binance sends
        // ("0", "0.0", "0.00000000", ...), not just the one example spelling the spec text
        // happens to use.
        if (free_ticks == 0 && locked_ticks == 0) {
            ++counts.zero_balances;
            continue;
        }

        // The builder refuses an empty, overlong (it never truncates into the fixed buffer: that
        // would misattribute this balance to an ambiguous/wrong asset), unprintable or duplicate
        // name and a negative or overflowing balance -- all of them MalformedResponse, same
        // philosophy as every other check in this function. §4.3: more nonzero-balance assets than
        // kMaxAssets -> reject the whole fetch (CapacityExceeded), never silently truncate to the
        // first kMaxAssets entries. (With a declared scope only the declared assets get here: at most
        // AccountAssetScope::kCapacity of them, so the capacity cannot be the reason any more.)
        const AccountSnapshotError add_err = builder.add_asset(asset_sv, free_ticks, locked_ticks);
        if (add_err == AccountSnapshotError::CapacityExceeded) return PrivateRestError::CapacityExceeded;
        if (add_err != AccountSnapshotError::None) return PrivateRestError::MalformedResponse;
        ++counts.represented;
    }

    AccountSnapshot built{};
    if (builder.build(timestamp_ms, built) != AccountSnapshotError::None) {
        return PrivateRestError::ClockNotFresh;  // unreachable past the check above; a refusal is never ignored
    }
    out = built;
    if (uid_out != nullptr) *uid_out = uid;
    if (report != nullptr) *report = counts;
    return PrivateRestError::None;
}

}  // namespace detail

inline PrivateRestError parse_account_response(std::string_view body, std::int64_t timestamp_ms, AccountSnapshot& out) {
    return detail::parse_account_response_impl(body, timestamp_ms, out, nullptr);
}

// The same, and the account's uid as well (the "uid" field is required here). Both outputs are left UNCHANGED on every failure path.
inline PrivateRestError parse_account_response(std::string_view body, std::int64_t timestamp_ms, AccountSnapshot& out, std::uint64_t& uid_out) {
    return detail::parse_account_response_impl(body, timestamp_ms, out, &uid_out);
}

// The same with a declared asset scope (account_truth.hpp::AccountAssetScope; an empty scope is "none declared"): only the declared assets are
// converted and stored, the others are counted into `report` (when given). `out` and `report` are left UNCHANGED on every failure path.
inline PrivateRestError parse_account_response(std::string_view body, std::int64_t timestamp_ms, AccountSnapshot& out, const AccountAssetScope& scope,
                                               AccountParseReport* report = nullptr) {
    return detail::parse_account_response_impl(body, timestamp_ms, out, nullptr, &scope, report);
}

// Scope and uid together. `out`, `uid_out` and `report` are left UNCHANGED on every failure path.
inline PrivateRestError parse_account_response(std::string_view body, std::int64_t timestamp_ms, AccountSnapshot& out, std::uint64_t& uid_out,
                                               const AccountAssetScope& scope, AccountParseReport* report = nullptr) {
    return detail::parse_account_response_impl(body, timestamp_ms, out, &uid_out, &scope, report);
}

// D5 R3b-1 (the offline operator tool, docs/OPERATOR_RESOLUTION_DESIGN.md 6): the two reads that have no PrivateRestEndpoint slot -- the enum
// is the L4 spec's transcription and stays closed -- are charged explicitly (reserve_budget_explicit(), the Reconciliation lane). Binance's documented IP weights
// for GET /api/v3/allOrders and for GET /api/v3/openOrders without a symbol.
inline constexpr std::uint32_t kAllOrdersCallWeight = 20;
inline constexpr std::uint32_t kOpenOrdersAllSymbolsCallWeight = 80;

// What a GET of the operator tool got back, exactly as the exchange sent it. fetch_signed_body_coro() turns every status but 200 into
// PrivateRestError::HttpStatus and drops the body; the tool needs the body of a 400, because the one error code it relies on (-2013, "order
// does not exist") is in it. `http_status` 0 = nothing was received.
struct RawHttpAnswer {
    std::uint16_t http_status{0};
    std::string body;
};

// What a POST /api/v3/order said when it did NOT come back HTTP 200: the status and the exchange's own error code, for display only. The
// classification is untouched by it (spec §4.4: every one of these is NetworkError -> Ambiguous, and only the GET reconciliation decides); it
// exists because that path used to drop everything, and the reason (a key without trading permission is 401 / -2015) was invisible. The message
// text is deliberately not kept: it can carry the caller's own address (-2015 says "request ip: ..."). `exchange_code` 0 = no code found. It plays
// no part in the classification: classify_submit_http_failure() reads the captured body itself, strictly (spec §4.4.1).
struct SubmitErrorDetail {
    std::uint16_t http_status{0};
    std::int32_t exchange_code{0};
};

// Where fetch_signed_body_coro() leaves the first bytes of a non-200 answer when a caller asks (nullptr = nobody asked: nothing is copied and the
// behaviour is exactly what it was). Bounded and heap-free; a body longer than the buffer is cut, which for an error body ({"code":..,"msg":..})
// only ever loses the end of the message.
struct HttpFailureCapture {
    static constexpr std::size_t kBodyCapacity = 512;
    std::uint16_t http_status{0};
    std::size_t body_len{0};
    char body[kBodyCapacity]{};
};

// SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md §4.4.1: the ONLY exchange error codes a POST /api/v3/order answer may be classified Rejected by, and only
// together with HTTP 400 (§4.4). Every one is an input-validation answer: the order was refused before it could exist. The list is closed and is
// the spec's, not a range: -2010 (it also answers a duplicate clientOrderId, where the order may already be live), -1021, -1003 and every code
// the spec does not name are NOT here and stay NetworkError -> Ambiguous. Misclassifying one of these as Ambiguous costs a GET; the other way
// round releases the in-flight slot of an order that may be resting, so this list is only ever shortened with the spec's own review.
[[nodiscard]] constexpr bool is_pre_engine_rejection_code(std::int32_t code) noexcept {
    switch (code) {
        case -1013:  // filter failure (LOT_SIZE / PRICE_FILTER / MIN_NOTIONAL ...)
        case -1100:  // illegal characters in a parameter
        case -1101:  // too many parameters
        case -1102:  // mandatory parameter missing or malformed
        case -1103:  // unknown parameter
        case -1104:  // not all sent parameters were read
        case -1105:  // a parameter was empty
        case -1106:  // a parameter was sent when not required
        case -1111:  // precision beyond what the symbol allows
        case -1116:  // invalid order type
        case -1117:  // invalid side
        case -1118:  // empty newClientOrderId
        case -1121:  // invalid symbol
            return true;
        default:
            return false;
    }
}

// The exchange's error code, read STRICTLY: the body must start with {"code": (Binance's error documents are compact and put the code first), then a
// plain integer of at most six digits without a leading zero or a '+', ended by ',' or '}'. Anything else -- a code after the message, whitespace
// before it, a fraction, a nested or quoted code, an empty body, HTML -- gives 0, which is on no list. This is deliberately stricter than the display
// reader sanitize_error() (which finds "code": anywhere): a classification must not be steerable by text inside the message.
[[nodiscard]] constexpr std::int32_t leading_error_code(std::string_view body) noexcept {
    constexpr std::string_view kPrefix = R"({"code":)";
    if (body.size() < kPrefix.size() || body.substr(0, kPrefix.size()) != kPrefix) return 0;
    std::size_t i = kPrefix.size();
    bool negative = false;
    if (i < body.size() && body[i] == '-') {
        negative = true;
        ++i;
    }
    const std::size_t first_digit = i;
    std::int32_t value = 0;
    while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
        if (i - first_digit >= 6) return 0;
        value = value * 10 + static_cast<std::int32_t>(body[i] - '0');
        ++i;
    }
    const std::size_t digits = i - first_digit;
    if (digits == 0) return 0;
    if (digits > 1 && body[first_digit] == '0') return 0;
    if (i >= body.size() || (body[i] != ',' && body[i] != '}')) return 0;
    return negative ? -value : value;
}

// §4.4 / §4.4.1 for an answer that was not HTTP 200: Rejected only for HTTP 400 carrying an allowlisted code; every other status and every other
// code (401, 403, 404, 405, 409, 429, the other 4xx, 5xx, -2010, -1021, an unreadable body ...) is NetworkError, which the orchestrator routes to Ambiguous.
[[nodiscard]] constexpr SubmitOutcome classify_submit_http_failure(std::uint16_t http_status, std::string_view body) noexcept {
    return (http_status == 400 && is_pre_engine_rejection_code(leading_error_code(body))) ? SubmitOutcome::Rejected : SubmitOutcome::NetworkError;
}

// L4 §5: real Binance symbols are uppercase alphanumeric only (e.g. "BTCUSDT") -- rejecting
// anything else here means build_exchange_info_target() never has to build a request target
// from unvalidated caller input.
inline bool is_valid_exchange_info_symbol(std::string_view s) noexcept {
    if (s.empty() || s.size() >= kSymbolNameLen) return false;
    for (char c : s) {
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return false;
    }
    return true;
}

struct SpotCancelIdentity {
    std::int64_t exchange_order_id{0};
    ClientOrderId cancel_client_order_id{};
};

struct SpotCancelResult {
    QueryResult observation;
    PrivateRestError error{PrivateRestError::None};
};

struct DurableSpotCancelResult {
    AuditAppendResult prepared;
    AuditAppendResult terminal;
    SpotCancelResult exchange{QueryResult::not_sent(), PrivateRestError::None};
    AuditAppendResult not_sent;
};

// Reserve the advertised weight before transport, including when the outcome is unknown.
inline constexpr std::uint32_t kSpotCancelCallWeight = 1;

namespace detail {

inline bool valid_spot_cancel_identity(const OrderExpectation& expected, const SpotCancelIdentity& cancel) noexcept {
    const auto& original = expected.client_order_id;
    const auto& alias = cancel.cancel_client_order_id;
    const auto& rules = expected.rules_snapshot_at_submit;
    return cancel.exchange_order_id > 0 && !original.empty() && !alias.empty() &&
           original.id[kClientOrderIdLen] == '\0' && alias.id[kClientOrderIdLen] == '\0' &&
           original.view() != alias.view() && rules.symbol[kSymbolNameLen - 1] == '\0' &&
           is_valid_exchange_info_symbol(rules.symbol_name()) && expected.order_type == OrderType::Limit &&
           expected.intended_qty_ticks > 0 && expected.intended_price_ticks > 0 &&
           (expected.side == OrderSide::Buy || expected.side == OrderSide::Sell);
}

}  // namespace detail

// The signed DELETE uses both order identifiers and supplies a distinct, caller-owned alias.
inline std::optional<CanonicalUnsignedQuery> build_spot_cancel_query(
    const OrderExpectation& expected, const SpotCancelIdentity& cancel, std::int64_t recv_window_ms) noexcept {
    if (!detail::valid_spot_cancel_identity(expected, cancel) || recv_window_ms <= 0 || recv_window_ms > 60'000) {
        return std::nullopt;
    }
    std::array<char, 24> order_id{};
    std::array<char, 8> window{};
    const auto order_text = std::to_chars(order_id.data(), order_id.data() + order_id.size(), cancel.exchange_order_id);
    const auto window_text = std::to_chars(window.data(), window.data() + window.size(), recv_window_ms);
    if (order_text.ec != std::errc{} || window_text.ec != std::errc{}) return std::nullopt;
    const std::pair<std::string_view, std::string_view> params[] = {
        {"symbol", expected.rules_snapshot_at_submit.symbol_name()},
        {"orderId", {order_id.data(), static_cast<std::size_t>(order_text.ptr - order_id.data())}},
        {"origClientOrderId", expected.client_order_id.view()},
        {"newClientOrderId", cancel.cancel_client_order_id.view()},
        {"recvWindow", {window.data(), static_cast<std::size_t>(window_text.ptr - window.data())}},
    };
    auto [error, query] = build_canonical_query(params);
    if (error != QuerySigningError::Ok) return std::nullopt;
    return query;
}

// RFC 3986 percent-encoding, used only for the `symbols` JSON-array query parameter below --
// see build_exchange_info_target()'s own comment for why this is needed at all.
inline void percent_encode_append(std::string_view s, std::string& out) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);  // explicit, not an implicit
                                                         // sign-changing conversion in the loop
                                                         // variable itself (GCC -Wsign-conversion)
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                 (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                                 c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
}

// L4 §5: builds the GET /api/v3/exchangeInfo request target, with an optional `symbols`
// filter -- see fetch_exchange_info()'s own doc comment for why this filter exists at all
// (this system's own kMaxSymbols design capacity vs. Binance's 2000+-symbol unfiltered
// response). Returns false (out_target left untouched) if any symbol fails
// is_valid_exchange_info_symbol() -- fails closed rather than building a request target out of
// unvalidated caller input.
//
//   - empty            -> "/api/v3/exchangeInfo" (no filter -- local testing / one-off use
//                          only, see fetch_exchange_info()'s own warning against this in
//                          production).
//   - one symbol       -> "/api/v3/exchangeInfo?symbol=BTCUSDT" (Binance's short form; the
//                          value itself is already known URI-safe by
//                          is_valid_exchange_info_symbol()'s own alphabet, so no encoding is
//                          needed here).
//   - multiple symbols -> Binance's required JSON-array-string syntax, e.g.
//                          ["BTCUSDT","ETHUSDT"] -- but '[' ']' '"' ',' are all reserved/illegal
//                          characters in a raw HTTP request target. Building that string
//                          unencoded and sending it as-is would be malformed on the wire (Beast's
//                          own parser, or any reverse proxy in front of the real endpoint, can
//                          reject it as a bad request). The percent-encoded form actually sent
//                          is: "/api/v3/exchangeInfo?symbols=%5B%22BTCUSDT%22%2C%22ETHUSDT%22%5D"
//                          (%5B='[', %22='"', %2C=',', %5D=']').
inline bool build_exchange_info_target(std::span<const std::string_view> symbols,
                                        std::string& out_target) {
    for (const auto& s : symbols) {
        if (!is_valid_exchange_info_symbol(s)) return false;
    }

    if (symbols.empty()) {
        out_target = "/api/v3/exchangeInfo";
        return true;
    }
    if (symbols.size() == 1) {
        out_target = "/api/v3/exchangeInfo?symbol=";
        out_target += symbols[0];
        return true;
    }

    std::string json;
    json += '[';
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        if (i > 0) json += ',';
        json += '"';
        json += symbols[i];
        json += '"';
    }
    json += ']';

    out_target = "/api/v3/exchangeInfo?symbols=";
    percent_encode_append(json, out_target);
    return true;
}

// L4 §5: schema validation + per-symbol scale derivation, collapsed to a single outcome --
// `out` is left completely UNCHANGED on any failure path, exactly mirroring
// parse_account_response()'s own build-then-assign discipline.
//
// JSON parsing scope (deliberately narrower than the full exchangeInfo schema): only
// symbols[].symbol/status/quoteAssetPrecision and three filters[] entries
// (PRICE_FILTER/LOT_SIZE/MIN_NOTIONAL-or-NOTIONAL) are read. Every other filterType Binance may
// send (PERCENT_PRICE_BY_SIDE, MARKET_LOT_SIZE, MAX_NUM_ORDERS, ICEBERG_PARTS, TRAILING_DELTA,
// ...) is skipped silently, not rejected -- SymbolRules has no field for them, and Binance adds
// new filter types over time; treating an unrecognized filterType as fatal would make this
// parser brittle against Binance's own forward evolution.
inline PrivateRestError parse_exchange_info_response(std::string_view body,
                                                      ParsedExchangeInfo& out) {
    auto padded = simdjson::padded_string(body);
    simdjson::ondemand::parser parser;
    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc)) return PrivateRestError::JsonParse;

    std::int64_t server_time_ms = 0;
    if (doc["serverTime"].get_int64().get(server_time_ms) != simdjson::SUCCESS) {
        return PrivateRestError::MalformedResponse;
    }
    if (server_time_ms < 0) return PrivateRestError::MalformedResponse;

    simdjson::ondemand::array symbols_arr;
    if (doc["symbols"].get_array().get(symbols_arr) != simdjson::SUCCESS) {
        return PrivateRestError::MalformedResponse;
    }

    ParsedExchangeInfo built{};
    built.server_time_ms = server_time_ms;

    for (auto sym_result : symbols_arr) {
        simdjson::ondemand::object sym_obj;
        if (sym_result.get_object().get(sym_obj) != simdjson::SUCCESS) {
            return PrivateRestError::MalformedResponse;
        }

        // L4 §5's own capacity guard -- checked BEFORE writing this entry, never after (a
        // check-after-write would already be the out-of-bounds write it exists to prevent).
        // Rejects the WHOLE fetch rather than silently truncating to the first kMaxSymbols
        // entries, same posture as parse_account_response()'s own §4.3 capacity check.
        if (built.symbol_count >= kMaxSymbols) {
            return PrivateRestError::CapacityExceeded;
        }

        std::string_view symbol_sv, status_sv;
        if (sym_obj["symbol"].get_string().get(symbol_sv) != simdjson::SUCCESS) {
            return PrivateRestError::MalformedResponse;
        }
        if (sym_obj["status"].get_string().get(status_sv) != simdjson::SUCCESS) {
            return PrivateRestError::MalformedResponse;
        }
        std::int64_t quote_precision = 0;
        if (sym_obj["quoteAssetPrecision"].get_int64().get(quote_precision) !=
            simdjson::SUCCESS) {
            return PrivateRestError::MalformedResponse;
        }
        // [0,18] mirrors every other scale's valid domain in this file (rescale_notional_ceil(),
        // pow10_i64() -- account_truth.hpp).
        if (quote_precision < 0 || quote_precision > 18) {
            return PrivateRestError::MalformedResponse;
        }

        // Truncating an oversized symbol name into SymbolRules::symbol's fixed buffer would
        // silently misattribute these rules to an ambiguous/wrong symbol -- reject, don't
        // truncate, same philosophy as every other check in this file.
        if (symbol_sv.empty() || symbol_sv.size() >= kSymbolNameLen) {
            return PrivateRestError::MalformedResponse;
        }

        SymbolRules rules{};
        std::memcpy(rules.symbol, symbol_sv.data(), symbol_sv.size());
        rules.symbol[symbol_sv.size()] = '\0';
        rules.is_trading = (status_sv == "TRADING");  // any other status -> false, per this
                                                       // file's own documented JSON-parsing scope
        rules.quote_scale = static_cast<std::uint8_t>(quote_precision);

        simdjson::ondemand::array filters_arr;
        if (sym_obj["filters"].get_array().get(filters_arr) != simdjson::SUCCESS) {
            return PrivateRestError::MalformedResponse;
        }

        for (auto filter_result : filters_arr) {
            simdjson::ondemand::object filter_obj;
            if (filter_result.get_object().get(filter_obj) != simdjson::SUCCESS) {
                return PrivateRestError::MalformedResponse;
            }
            std::string_view filter_type;
            if (filter_obj["filterType"].get_string().get(filter_type) != simdjson::SUCCESS) {
                return PrivateRestError::MalformedResponse;
            }

            if (filter_type == "PRICE_FILTER") {
                std::string_view tick_sv, min_sv, max_sv;
                if (filter_obj["tickSize"].get_string().get(tick_sv) != simdjson::SUCCESS ||
                    filter_obj["minPrice"].get_string().get(min_sv) != simdjson::SUCCESS ||
                    filter_obj["maxPrice"].get_string().get(max_sv) != simdjson::SUCCESS) {
                    return PrivateRestError::MalformedResponse;
                }
                std::uint8_t price_scale = 0;
                if (!derive_scale_from_decimal_string(tick_sv, price_scale)) {
                    return PrivateRestError::MalformedResponse;
                }
                std::int64_t tick_ticks = 0, min_ticks = 0, max_ticks = 0;
                if (!parse_decimal_to_ticks_with_scale(tick_sv, price_scale, tick_ticks) ||
                    !parse_decimal_to_ticks_with_scale(min_sv, price_scale, min_ticks) ||
                    !parse_decimal_to_ticks_with_scale(max_sv, price_scale, max_ticks)) {
                    return PrivateRestError::MalformedResponse;
                }
                rules.price_scale = price_scale;
                rules.tick_size_ticks = tick_ticks;
                rules.min_price_ticks = min_ticks;
                rules.max_price_ticks = max_ticks;
            } else if (filter_type == "LOT_SIZE") {
                std::string_view step_sv, minq_sv, maxq_sv;
                if (filter_obj["stepSize"].get_string().get(step_sv) != simdjson::SUCCESS ||
                    filter_obj["minQty"].get_string().get(minq_sv) != simdjson::SUCCESS ||
                    filter_obj["maxQty"].get_string().get(maxq_sv) != simdjson::SUCCESS) {
                    return PrivateRestError::MalformedResponse;
                }
                std::uint8_t qty_scale = 0;
                if (!derive_scale_from_decimal_string(step_sv, qty_scale)) {
                    return PrivateRestError::MalformedResponse;
                }
                std::int64_t step_ticks = 0, minq_ticks = 0, maxq_ticks = 0;
                if (!parse_decimal_to_ticks_with_scale(step_sv, qty_scale, step_ticks) ||
                    !parse_decimal_to_ticks_with_scale(minq_sv, qty_scale, minq_ticks) ||
                    !parse_decimal_to_ticks_with_scale(maxq_sv, qty_scale, maxq_ticks)) {
                    return PrivateRestError::MalformedResponse;
                }
                rules.qty_scale = qty_scale;
                rules.step_size_ticks = step_ticks;
                rules.min_qty_ticks = minq_ticks;
                rules.max_qty_ticks = maxq_ticks;
            } else if (filter_type == "MIN_NOTIONAL" || filter_type == "NOTIONAL") {
                // Both names accepted -- spec text itself notes Binance renamed this filter
                // across API versions; the field carrying the value (minNotional) is unchanged.
                std::string_view min_notional_sv;
                if (filter_obj["minNotional"].get_string().get(min_notional_sv) !=
                    simdjson::SUCCESS) {
                    return PrivateRestError::MalformedResponse;
                }
                std::int64_t min_notional_ticks = 0;
                if (!parse_balance_decimal_to_ticks(min_notional_sv, min_notional_ticks)) {
                    return PrivateRestError::MalformedResponse;
                }
                rules.min_notional_ticks = min_notional_ticks;
            }
            // Else: unrecognized filterType -- skip silently, see this function's own scope
            // comment above.
        }

        built.symbols[built.symbol_count] = rules;
        ++built.symbol_count;
    }

    out = built;
    return PrivateRestError::None;
}

// map_binance_order_status() moved to order_lifecycle.hpp (TODO 1A.4 batch 2) so
// the user-data codec (binance_ws_api_codec.hpp) can reuse it without depending on this heavy L4 file --
// still inline, still reachable here transparently since order_lifecycle.hpp is already
// included above.

// L4 §6.1.2: schema + field-match validation for a GET /api/v3/order response, checked
// against the OrderExpectation captured at submit time -- never a live re-lookup that could
// have moved on. Returns QueryResult directly (not a PrivateRestError like
// parse_account_response/parse_exchange_info_response) because every failure mode here --
// missing/malformed field, a field that disagrees with `expected`, an unrecognized status, an
// overflow in checked_scaled_mul_div() -- collapses to the exact same caller-visible outcome:
// QueryOutcome::Inconclusive. A richer error channel would be dead code; the caller
// (query_order() below) never distinguishes any of these cases from one another, matching
// §6.1.2's own "every one of the following collapses to Inconclusive" framing.
namespace detail {

inline QueryResult parse_spot_order_observation(std::string_view body, const OrderExpectation& expected,
                                                const SpotCancelIdentity* cancel,
                                                bool cancel_response = false) noexcept {
    auto padded = simdjson::padded_string(body);
    simdjson::ondemand::parser parser;
    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc)) return {};  // Inconclusive: JSON parse failure

    // §6.1.2 step 1 -- schema: all 11 required fields must be present.
    std::string_view symbol_sv, client_order_id_sv, price_sv, orig_qty_sv, executed_qty_sv,
        cumulative_quote_qty_sv, status_sv, side_sv, type_sv, time_in_force_sv;
    std::int64_t order_id = 0;
    if (doc["symbol"].get_string().get(symbol_sv) != simdjson::SUCCESS) return {};
    if (doc["orderId"].get_int64().get(order_id) != simdjson::SUCCESS) return {};
    if (doc["clientOrderId"].get_string().get(client_order_id_sv) != simdjson::SUCCESS) return {};
    if (doc["price"].get_string().get(price_sv) != simdjson::SUCCESS) return {};
    if (doc["origQty"].get_string().get(orig_qty_sv) != simdjson::SUCCESS) return {};
    if (doc["executedQty"].get_string().get(executed_qty_sv) != simdjson::SUCCESS) return {};
    if (doc["cummulativeQuoteQty"].get_string().get(cumulative_quote_qty_sv) != simdjson::SUCCESS) {
        return {};
    }
    if (doc["status"].get_string().get(status_sv) != simdjson::SUCCESS) return {};
    if (doc["side"].get_string().get(side_sv) != simdjson::SUCCESS) return {};
    if (doc["type"].get_string().get(type_sv) != simdjson::SUCCESS) return {};
    if (doc["timeInForce"].get_string().get(time_in_force_sv) != simdjson::SUCCESS) return {};

    if (order_id < 0) return {};

    // §6.1.2 step 2 -- field-match against `expected`, the captured snapshot, never a live
    // lookup. Any mismatch is exactly as untrustworthy as a schema failure -- a response that
    // identifies itself by clientOrderId but disagrees on symbol/side/price/qty/timeInForce is
    // not evidence about THIS order.
    if (cancel) {
        std::int64_t order_list_id = 0;
        if (doc["orderListId"].get_int64().get(order_list_id) != simdjson::SUCCESS ||
            order_list_id != -1 || order_id != cancel->exchange_order_id) {
            return {};
        }
        const bool original_match = client_order_id_sv == expected.client_order_id.view();
        const bool canceled_with_alias = client_order_id_sv == cancel->cancel_client_order_id.view() &&
                                         status_sv == "CANCELED";
        if (cancel_response) {
            std::string_view original_id;
            if (!canceled_with_alias ||
                doc["origClientOrderId"].get_string().get(original_id) != simdjson::SUCCESS ||
                original_id != expected.client_order_id.view()) {
                return {};
            }
        } else if (!original_match && !canceled_with_alias) {
            return {};
        }
    } else if (client_order_id_sv != expected.client_order_id.view()) {
        return {};
    }
    if (symbol_sv != expected.rules_snapshot_at_submit.symbol_name()) return {};
    if (side_sv != std::string_view(order_side_name(expected.side))) return {};
    // OrderType is frozen to exactly one member (Limit, ADR-019 D7 M7) -- no parser needed,
    // a literal comparison is the whole check.
    if (type_sv != "LIMIT") return {};
    // The answer must repeat the lifetime the order was sent with (L5 §1) -- any other value is not
    // evidence of *this* order, exactly like a mismatched symbol/side (fixes the gap §6.1.2 itself calls
    // out: the field's presence was always required, but no earlier revision checked its value).
    if (time_in_force_sv != order_time_in_force(expected.order_type)) return {};

    std::int64_t price_ticks = 0, orig_qty_ticks = 0;
    if (!parse_decimal_to_ticks_with_scale(price_sv, expected.rules_snapshot_at_submit.price_scale,
                                            price_ticks)) {
        return {};
    }
    if (price_ticks != expected.intended_price_ticks) return {};
    if (!parse_decimal_to_ticks_with_scale(orig_qty_sv, expected.rules_snapshot_at_submit.qty_scale,
                                            orig_qty_ticks)) {
        return {};
    }
    if (orig_qty_ticks != expected.intended_qty_ticks) return {};

    OrderState confirmed_state{};
    if (!map_binance_order_status(status_sv, confirmed_state)) return {};

    // §6.1.1 -- avg_fill_price_ticks, only when executed_qty_ticks > 0 (never divide by zero,
    // never fabricate a price for a fill that didn't happen).
    std::int64_t executed_qty_ticks = 0;
    if (!parse_decimal_to_ticks_with_scale(executed_qty_sv,
                                            expected.rules_snapshot_at_submit.qty_scale,
                                            executed_qty_ticks)) {
        return {};
    }
    if (cancel) {
        if (executed_qty_ticks < 0 || executed_qty_ticks > expected.intended_qty_ticks) return {};
        if ((confirmed_state == OrderState::Filled) != (executed_qty_ticks == expected.intended_qty_ticks)) return {};
        if (confirmed_state == OrderState::Accepted && executed_qty_ticks != 0) return {};
        if (confirmed_state == OrderState::PartialFill && executed_qty_ticks == 0) return {};
    }

    QueryResult result{};
    result.outcome = QueryOutcome::Found;
    result.confirmed_state = confirmed_state;
    result.exchange_order_id = order_id;

    if (executed_qty_ticks == 0) {
        std::int64_t quote_ticks = 0;
        if (cancel && (!parse_decimal_to_ticks_with_scale(cumulative_quote_qty_sv,
                              expected.rules_snapshot_at_submit.quote_scale, quote_ticks) || quote_ticks != 0)) {
            return {};
        }
        result.filled_qty_ticks = 0;
        result.avg_fill_price_ticks = 0;
        return result;
    }

    std::int64_t cumulative_quote_qty_ticks = 0;
    if (!parse_decimal_to_ticks_with_scale(cumulative_quote_qty_sv,
                                            expected.rules_snapshot_at_submit.quote_scale,
                                            cumulative_quote_qty_ticks)) {
        return {};
    }
    const int exponent = static_cast<int>(expected.rules_snapshot_at_submit.price_scale) +
                          static_cast<int>(expected.rules_snapshot_at_submit.qty_scale) -
                          static_cast<int>(expected.rules_snapshot_at_submit.quote_scale);
    std::int64_t avg_fill_price_ticks = 0;
    if (!checked_scaled_mul_div(cumulative_quote_qty_ticks, exponent, executed_qty_ticks,
                                 avg_fill_price_ticks)) {
        return {};  // overflow, or a scale combination too extreme to represent -- Inconclusive
    }
    if (cancel && avg_fill_price_ticks <= 0) return {};

    result.filled_qty_ticks = executed_qty_ticks;
    result.avg_fill_price_ticks = avg_fill_price_ticks;
    return result;
}

}  // namespace detail

inline QueryResult parse_order_query_response(std::string_view body, const OrderExpectation& expected) noexcept {
    return detail::parse_spot_order_observation(body, expected, nullptr);
}

// Only the success body of a single ordinary order cancel can become a Canceled observation.
inline QueryResult parse_spot_cancel_response(std::string_view body, const OrderExpectation& expected,
                                               const SpotCancelIdentity& cancel) noexcept {
    if (!detail::valid_spot_cancel_identity(expected, cancel)) return {};
    return detail::parse_spot_order_observation(body, expected, &cancel, true);
}

// SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md §4.2: schema + field-match validation for a
// POST /api/v3/order response, checked against what THIS call actually sent -- there is
// no captured OrderExpectation here (submit_order() is the FIRST leg; OrderExpectation is
// built from an OrderRecord only after a submission already exists), so the caller-supplied
// parameters below play the same "never a live re-lookup" role §6.1.2 requires for the
// GET-side reconciliation path. Any schema or cross-check failure collapses to
// SubmitOutcome::NetworkError (routing into the orchestrator's existing Ambiguous path,
// same as any other network-layer failure) -- a 2xx response whose content disagrees with
// what was sent is not trustworthy evidence about whether the order actually went through;
// never fabricate Accepted or Rejected from it. That includes a reply whose status or executed
// quantity cannot be what a NEW limit order's reply says (only NEW / PARTIALLY_FILLED / FILLED, each
// with the executed quantity it implies: see reply_is_possible below -- audit F-A-012, L-54).
// avg_fill_price_ticks reuses the exact same
// checked_scaled_mul_div() formula §6.1.1/parse_order_query_response() already establish --
// one formula, one implementation, for both code paths that compute a fill's average price
// (spec §4.2's own requirement).
inline SubmitResponse parse_submit_order_response(std::string_view body,
                                                    std::string_view expected_client_order_id,
                                                    const SymbolRules& rules_snapshot,
                                                    OrderSide expected_side,
                                                    OrderType expected_type,
                                                    std::int64_t expected_price_ticks,
                                                    std::int64_t expected_qty_ticks) noexcept {
    auto padded = simdjson::padded_string(body);
    simdjson::ondemand::parser parser;
    simdjson::ondemand::document doc;
    if (parser.iterate(padded).get(doc)) {
        return {SubmitOutcome::NetworkError, 0, -1};  // JSON parse failure
    }

    // §4.2 -- 12 required fields.
    std::string_view symbol_sv, client_order_id_sv, price_sv, orig_qty_sv, executed_qty_sv,
        cumulative_quote_qty_sv, status_sv, side_sv, type_sv, time_in_force_sv;
    std::int64_t order_id = 0, transact_time_ms = 0;
    if (doc["symbol"].get_string().get(symbol_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["orderId"].get_int64().get(order_id) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["clientOrderId"].get_string().get(client_order_id_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["transactTime"].get_int64().get(transact_time_ms) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["price"].get_string().get(price_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["origQty"].get_string().get(orig_qty_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["executedQty"].get_string().get(executed_qty_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["cummulativeQuoteQty"].get_string().get(cumulative_quote_qty_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["status"].get_string().get(status_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["timeInForce"].get_string().get(time_in_force_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["type"].get_string().get(type_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (doc["side"].get_string().get(side_sv) != simdjson::SUCCESS) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (order_id <= 0 || transact_time_ms < 0) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }

    // §4.2 -- 7-field cross-check against what THIS call actually sent, never a live lookup.
    if (client_order_id_sv != expected_client_order_id) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (symbol_sv != rules_snapshot.symbol_name()) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (side_sv != std::string_view(order_side_name(expected_side))) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    // Both members of OrderType are LIMIT orders; they differ in timeInForce.
    if (type_sv != "LIMIT") {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (time_in_force_sv != order_time_in_force(expected_type)) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }

    std::int64_t price_ticks = 0, orig_qty_ticks = 0;
    if (!parse_decimal_to_ticks_with_scale(price_sv, rules_snapshot.price_scale, price_ticks)) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (price_ticks != expected_price_ticks) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (!parse_decimal_to_ticks_with_scale(orig_qty_sv, rules_snapshot.qty_scale, orig_qty_ticks)) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    if (orig_qty_ticks != expected_qty_ticks) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }

    OrderState exchange_status{};
    if (!map_binance_order_status(status_sv, exchange_status)) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }

    // §4.2/§6.1.1 -- avg_fill_price_ticks, only when executed_qty_ticks > 0 (never divide by
    // zero, never fabricate a price for a fill that didn't happen).
    std::int64_t executed_qty_ticks = 0;
    if (!parse_decimal_to_ticks_with_scale(executed_qty_sv, rules_snapshot.qty_scale,
                                            executed_qty_ticks)) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }

    // Audit F-A-012 / L-54 (TB-1). The reply to a NEW limit order can say exactly three things, and each
    // fixes the executed quantity against the quantity that was sent (== orig_qty_ticks, checked above):
    //   NEW              nothing executed yet                 executed == 0
    //   PARTIALLY_FILLED part of it matched at once           0 < executed < sent
    //   FILLED           all of it matched at once            executed == sent
    // Anything else is a reply this function cannot vouch for, and the caller must not act on it as a
    // result: an executed quantity above what was sent (an over-position), FILLED with nothing or too
    // little executed (a slot released for an order that may still rest), NEW with a fill, and every
    // other status map_binance_order_status() knows -- CANCELED, EXPIRED, EXPIRED_IN_MATCH,
    // PENDING_CANCEL, REJECTED -- which no state-machine edge from Submitting leads to (an
    // EXPIRED_IN_MATCH reply, which self-trade prevention produces for the taker, used to become a
    // Submitting -> Expired frame that the recovery scan calls Corrupt for the whole log). They all
    // collapse to NetworkError like every other disagreement: unknown result, Ambiguous, and the
    // reconcile loop asks the exchange, whose answer takes the legal edges (Ambiguous -> Expired ...).
    //
    // An IOC order never rests, so its reply says one of two other things: FILLED, or EXPIRED / EXPIRED_IN_MATCH with less than
    // the sent quantity executed (possibly none). The orchestrator records that one through Accepted or PartialFill.
    const bool filled = exchange_status == OrderState::Filled && executed_qty_ticks == expected_qty_ticks;
    const bool resting = (exchange_status == OrderState::Accepted && executed_qty_ticks == 0) ||
                         (exchange_status == OrderState::PartialFill && executed_qty_ticks > 0 &&
                          executed_qty_ticks < expected_qty_ticks);
    const bool expired = exchange_status == OrderState::Expired && executed_qty_ticks >= 0 &&
                         executed_qty_ticks < expected_qty_ticks;
    const bool reply_is_possible = filled || (expected_type == OrderType::LimitIoc ? expired : resting);
    if (!reply_is_possible) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }

    SubmitResponse resp{};
    resp.outcome = SubmitOutcome::Accepted;
    resp.exchange_order_id = order_id;
    resp.exchange_status = exchange_status;

    if (executed_qty_ticks == 0) {
        return resp;  // filled_qty_ticks/avg_fill_price_ticks stay at their default 0
    }

    std::int64_t cumulative_quote_qty_ticks = 0;
    if (!parse_decimal_to_ticks_with_scale(cumulative_quote_qty_sv, rules_snapshot.quote_scale,
                                            cumulative_quote_qty_ticks)) {
        return {SubmitOutcome::NetworkError, 0, -1};
    }
    const int exponent = static_cast<int>(rules_snapshot.price_scale) +
                          static_cast<int>(rules_snapshot.qty_scale) -
                          static_cast<int>(rules_snapshot.quote_scale);
    std::int64_t avg_fill_price_ticks = 0;
    if (!checked_scaled_mul_div(cumulative_quote_qty_ticks, exponent, executed_qty_ticks,
                                 avg_fill_price_ticks)) {
        return {SubmitOutcome::NetworkError, 0, -1};  // overflow -- never a fabricated price
    }

    resp.filled_qty_ticks = executed_qty_ticks;
    resp.avg_fill_price_ticks = avg_fill_price_ticks;
    return resp;
}

namespace detail {

// Everything compute_clock_offset() needs from one real §3 round trip.
struct ServerTimeFetchResult {
    std::int64_t local_send_ms{0};
    std::int64_t local_recv_ms{0};
    std::int64_t server_time_ms{0};
    ClockPairSample fetch_sample{fetch_clock_pair()};  // placeholder; always overwritten
};

// A verification error or a TLS protocol error must not enter the operator's
// retry loop. Only a timeout or a known network interruption is transient.
inline void record_tls_handshake_failure(SSL* ssl_handle, boost::system::error_code error,
                                         RestReadDiagnostics& diagnostics) noexcept {
    diagnostics.tls_error = error;
    diagnostics.tls_verify_result = SSL_get_verify_result(ssl_handle);
    if (diagnostics.tls_verify_result != X509_V_OK) {
        diagnostics.tls_failure = TlsHandshakeFailure::CertificateRejected;
        return;
    }
    if (error == beast::error::timeout || error == net::error::timed_out) {
        diagnostics.tls_failure = TlsHandshakeFailure::Timeout;
        return;
    }
    bool interrupted = error == net::error::eof || error == net::error::connection_reset ||
                       error == net::error::connection_aborted || error == net::error::broken_pipe ||
                       error == ssl::error::stream_truncated;
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
    if (!interrupted && error.category() == net::error::get_ssl_category()) {
        const auto packed_error = static_cast<unsigned long>(error.value());
        interrupted = ERR_GET_LIB(packed_error) == ERR_LIB_SSL &&
                      ERR_GET_REASON(packed_error) == SSL_R_UNEXPECTED_EOF_WHILE_READING;
    }
#endif
    diagnostics.tls_failure = interrupted ? TlsHandshakeFailure::Interrupted : TlsHandshakeFailure::Other;
}

inline std::optional<std::uint16_t> non_success_header_status(const http::response_parser<http::string_body>& parser,
                                                             boost::system::error_code error) noexcept {
    // Beast can detect an oversized body from Content-Length while parsing the header.
    if ((error && error != http::error::body_limit) || parser.get().result() == http::status::ok) return std::nullopt;
    return static_cast<std::uint16_t>(parser.get().result_int());
}

// L4 §7.3: freezes every signed request of the process when the answer whose header block was just read is a 429/418. Called before the body is
// read, so an answer whose body never arrives or is over the cap still counts. Several Retry-After headers: the strictest wins (record() only extends).
// A header block that broke off or did not parse may be missing the one that matters, so what was read of it is not taken for the whole.
inline void record_rate_limit_answer(const http::response_parser<http::string_body>& parser, boost::system::error_code header_error,
                                     RestRateLimitFreeze& freeze) {
    const unsigned status = parser.get().result_int();
    if (!is_rate_limit_status(status)) [[likely]] return;
    constexpr std::int64_t kNoTrustworthyUtc = 0;  // the in-process wait is steady-clock only
    const auto now = RestRateLimitFreeze::Clock::now();
    const auto headers = parser.get().equal_range(http::field::retry_after);
    for (auto it = headers.first; it != headers.second; ++it) {
        freeze.record(status, parse_retry_after(status, std::string_view(it->value().data(), it->value().size()), kNoTrustworthyUtc, now), now);
    }
    const bool whole_header = !header_error || header_error == http::error::body_limit;
    if (headers.first == headers.second || !whole_header) freeze.record(status, RetryAfterResult{}, now);
}

inline net::awaitable<std::variant<ServerTimeFetchResult, PrivateRestError>>
fetch_server_time_coro(EndpointPermit permit, RateLimitPermit budget, PrivateRestConfig cfg,
                       RestTestSeam seam, ServerTimeReadDiagnostics* diagnostics = nullptr) {
    static_cast<void>(budget);  // the proof is the parameter itself: see RateLimitPermit
    using namespace boost::asio::experimental::awaitable_operators;

    PrivateRestError current_stage = PrivateRestError::Resolve;
    try {
        // The host is the permit's and nobody else's: SNI, hostname verification, the Host header and
        // (unless a test seam redirects the TCP connection) the connect target all use it.
        const std::string host(permit.host());
        auto executor = co_await net::this_coro::executor;

        if (diagnostics) current_stage = PrivateRestError::TlsHandshake;
        ssl::context ssl_ctx(ssl::context::tlsv12_client);
        hy::configure_binance_ssl_context(ssl_ctx);
        if (!seam.extra_trusted_ca_pem_path().empty()) {
            ssl_ctx.load_verify_file(seam.extra_trusted_ca_pem_path());
        }

        tcp::resolver resolver(executor);
        beast::ssl_stream<beast::tcp_stream> stream(executor, ssl_ctx);

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
        if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) {
            co_return PrivateRestError::TlsHandshake;
        }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
        hy::configure_binance_hostname_verification(stream, host);

        current_stage = PrivateRestError::Resolve;
        const std::string& connect_host =
            seam.connect_host_override().empty() ? host : seam.connect_host_override();
        net::steady_timer resolve_timer(executor);
        resolve_timer.expires_after(std::chrono::milliseconds(cfg.effective_resolve_timeout_ms()));
        auto resolve_result =
            co_await (resolver.async_resolve(connect_host, cfg.port, net::use_awaitable) ||
                      resolve_timer.async_wait(net::use_awaitable));
        if (resolve_result.index() == 1) {
            co_return PrivateRestError::Resolve;  // timer won the race
        }
        auto results = std::get<0>(resolve_result);

        current_stage = PrivateRestError::Connect;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_connect_timeout_ms()));
        co_await beast::get_lowest_layer(stream).async_connect(results, net::use_awaitable);

        current_stage = PrivateRestError::TlsHandshake;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_handshake_timeout_ms()));
        boost::system::error_code handshake_error;
        co_await stream.async_handshake(ssl::stream_base::client, net::redirect_error(net::use_awaitable, handshake_error));
        if (handshake_error) {
            if (diagnostics) record_tls_handshake_failure(stream.native_handle(), handshake_error, *diagnostics);
            co_return PrivateRestError::TlsHandshake;
        }

        http::request<http::empty_body> req{http::verb::get, "/api/v3/time", 11};
        req.set(http::field::host, host);
        req.set(http::field::user_agent, "HengYuan/0.1");

        // Sampled immediately before the write -- "local_send_ms" for
        // compute_clock_offset()'s RTT calculation (spec §2.2).
        ClockPairSample t0 = fetch_clock_pair();

        current_stage = PrivateRestError::Write;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_write_timeout_ms()));
        co_await http::async_write(stream, req, net::use_awaitable);

        current_stage = PrivateRestError::Read;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_read_timeout_ms()));
        beast::flat_buffer buffer;
        http::response_parser<http::string_body> parser;
        parser.header_limit(permit.max_header_bytes());
        parser.body_limit(permit.max_body_bytes());
        boost::system::error_code read_error;
        co_await http::async_read_header(stream, buffer, parser, net::redirect_error(net::use_awaitable, read_error));
        // A non-200 status is sufficient to reject the sample, even if its body never arrives.
        if (const auto http_status = non_success_header_status(parser, read_error)) {
            if (diagnostics) diagnostics->http_status = *http_status;
            co_return PrivateRestError::HttpStatus;
        }
        if (!read_error) {
            co_await http::async_read(stream, buffer, parser, net::redirect_error(net::use_awaitable, read_error));
        }
        if (read_error) {
            if (diagnostics) {
                diagnostics->malformed_http = read_error.category() == make_error_code(http::error::bad_status).category() &&
                    read_error != http::error::end_of_stream && read_error != http::error::partial_message;
            }
            co_return PrivateRestError::Read;
        }
        auto res = parser.release();

        // Sampled immediately after the read completes -- "local_recv_ms", and also the
        // joint (system, steady) instant this snapshot's later TTL/wall-clock-jump judgment
        // (is_snapshot_fresh()) is anchored to.
        ClockPairSample t1 = fetch_clock_pair();

        beast::get_lowest_layer(stream).close();

        current_stage = PrivateRestError::JsonParse;
        std::int64_t server_time_ms = 0;
        if (!parse_server_time_response(res.body(), server_time_ms)) {
            co_return PrivateRestError::JsonParse;
        }

        ServerTimeFetchResult out{};
        out.local_send_ms = t0.system_ms();
        out.local_recv_ms = t1.system_ms();
        out.server_time_ms = server_time_ms;
        out.fetch_sample = t1;
        co_return out;

    } catch (...) {
        // Spec §8: any exception, of any type, caught and converted -- never propagated.
        co_return current_stage;
    }
}

// verb: trailing default (http::verb::get, matching every existing call site's actual
// behavior) so fetch_account()/query_order() need zero changes. TODO 1A.3's submit_order()
// passes http::verb::post -- Binance's POST /api/v3/order accepts the fully-signed query
// string exactly like GET does (no request body needed), so this is the only change a POST
// caller needs; the body stays http::empty_body for both verbs.
struct CancelWriteCheck {
    bool (*permits)(const void*) noexcept{nullptr};
    const void* context{nullptr};
};

// `freeze` (here and in fetch_signed_raw_coro) is a reference without a default on purpose: a signed request path that knows no freeze does not
// compile. It is read right before the write and written right after the answer's headers.
inline net::awaitable<std::variant<std::string, PrivateRestError>> fetch_signed_body_coro(
    EndpointPermit permit, RateLimitPermit budget, RestRateLimitFreeze& freeze, std::string target, std::string api_key,
    PrivateRestConfig cfg, RestTestSeam seam, http::verb verb = http::verb::get,
    CancelWriteCheck cancel_check = {}, HttpFailureCapture* failure = nullptr) {
    static_cast<void>(budget);  // the proof is the parameter itself: see RateLimitPermit
    using namespace boost::asio::experimental::awaitable_operators;

    PrivateRestError current_stage = PrivateRestError::Resolve;
    try {
        // The host is the permit's and nobody else's: SNI, hostname verification, the Host header and
        // (unless a test seam redirects the TCP connection) the connect target all use it.
        const std::string host(permit.host());
        auto executor = co_await net::this_coro::executor;

        ssl::context ssl_ctx(ssl::context::tlsv12_client);
        hy::configure_binance_ssl_context(ssl_ctx);
        if (!seam.extra_trusted_ca_pem_path().empty()) {
            ssl_ctx.load_verify_file(seam.extra_trusted_ca_pem_path());
        }

        tcp::resolver resolver(executor);
        beast::ssl_stream<beast::tcp_stream> stream(executor, ssl_ctx);

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
        if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) {
            co_return PrivateRestError::TlsHandshake;
        }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
        hy::configure_binance_hostname_verification(stream, host);

        const std::string& connect_host =
            seam.connect_host_override().empty() ? host : seam.connect_host_override();
        net::steady_timer resolve_timer(executor);
        resolve_timer.expires_after(std::chrono::milliseconds(cfg.effective_resolve_timeout_ms()));
        auto resolve_result =
            co_await (resolver.async_resolve(connect_host, cfg.port, net::use_awaitable) ||
                      resolve_timer.async_wait(net::use_awaitable));
        if (resolve_result.index() == 1) {
            co_return PrivateRestError::Resolve;
        }
        auto results = std::get<0>(resolve_result);

        current_stage = PrivateRestError::Connect;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_connect_timeout_ms()));
        co_await beast::get_lowest_layer(stream).async_connect(results, net::use_awaitable);

        current_stage = PrivateRestError::TlsHandshake;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_handshake_timeout_ms()));
        co_await stream.async_handshake(ssl::stream_base::client, net::use_awaitable);

        http::request<http::empty_body> req{verb, target, 11};
        req.set(http::field::host, host);
        req.set(http::field::user_agent, "HengYuan/0.1");
        // Never negotiates compression (spec §8): no Accept-Encoding header is ever sent, so
        // there is no decompression-bomb surface to bound in the first place.
        req.set("X-MBX-APIKEY", api_key);

        if (cancel_check.permits && !cancel_check.permits(cancel_check.context)) {
            co_return PrivateRestError::CancelNotAuthorized;
        }
        // The last thing before the write, with no suspension point in between: RateLimitFrozen is proof that no byte of this request left.
        if (freeze.frozen()) [[unlikely]] co_return PrivateRestError::RateLimitFrozen;
        current_stage = PrivateRestError::Write;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_write_timeout_ms()));
        co_await http::async_write(stream, req, net::use_awaitable);

        current_stage = PrivateRestError::Read;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_read_timeout_ms()));
        beast::flat_buffer buffer;
        http::response_parser<http::string_body> parser;
        parser.header_limit(permit.max_header_bytes());
        // The cap of the SignedJson kind (transport_policy.hpp::response_cap_bytes): §4.3's 32-asset cap keeps
        // a real response tiny; the figure is headroom, not a reflection of an expected size.
        parser.body_limit(permit.max_body_bytes());
        boost::system::error_code header_error;
        co_await http::async_read_header(stream, buffer, parser, net::redirect_error(net::use_awaitable, header_error));
        record_rate_limit_answer(parser, header_error, freeze);
        if (header_error) co_return PrivateRestError::Read;
        co_await http::async_read(stream, buffer, parser, net::use_awaitable);
        auto res = parser.release();

        beast::get_lowest_layer(stream).close();

        if (res.result() != http::status::ok) {
            if (failure != nullptr) {
                failure->http_status = static_cast<std::uint16_t>(res.result_int());
                failure->body_len = std::min(res.body().size(), sizeof(failure->body));
                std::memcpy(failure->body, res.body().data(), failure->body_len);
            }
            co_return PrivateRestError::HttpStatus;
        }
        co_return res.body();

    } catch (...) {
        co_return current_stage;
    }
}

// D5 R3b-1: fetch_signed_body_coro()'s twin for the offline operator tool. GET only (the verb is not a parameter), and the answer is whatever the
// exchange sent: ANY HTTP status within the permit's header and body caps is returned as {status, body}, not turned into HttpStatus -- the tool's
// evidence is the body of a 400 (-2013 "order does not exist"). Everything else is as strict as its twin: the permit's host and caps, the budget
// permit, the per-stage timeouts, the connection closed after use, no Accept-Encoding, and every exception folded into the stage that was running
// (a body over the cap is a Read failure, not a truncated answer). A separate coroutine rather than a flag on the trading path's: nothing the
// order orchestrator and the reconciler run changes.
inline net::awaitable<std::variant<RawHttpAnswer, PrivateRestError>> fetch_signed_raw_coro(
    EndpointPermit permit, RateLimitPermit budget, RestRateLimitFreeze& freeze, std::string target, std::string api_key,
    PrivateRestConfig cfg, RestTestSeam seam, RestReadDiagnostics* diagnostics) {
    static_cast<void>(budget);  // the proof is the parameter itself: see RateLimitPermit
    using namespace boost::asio::experimental::awaitable_operators;

    PrivateRestError current_stage = PrivateRestError::TlsHandshake;
    try {
        const std::string host(permit.host());
        auto executor = co_await net::this_coro::executor;

        ssl::context ssl_ctx(ssl::context::tlsv12_client);
        hy::configure_binance_ssl_context(ssl_ctx);
        if (!seam.extra_trusted_ca_pem_path().empty()) {
            ssl_ctx.load_verify_file(seam.extra_trusted_ca_pem_path());
        }

        tcp::resolver resolver(executor);
        beast::ssl_stream<beast::tcp_stream> stream(executor, ssl_ctx);

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
        if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) {
            co_return PrivateRestError::TlsHandshake;
        }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
        hy::configure_binance_hostname_verification(stream, host);

        current_stage = PrivateRestError::Resolve;
        const std::string& connect_host =
            seam.connect_host_override().empty() ? host : seam.connect_host_override();
        net::steady_timer resolve_timer(executor);
        resolve_timer.expires_after(std::chrono::milliseconds(cfg.effective_resolve_timeout_ms()));
        auto resolve_result =
            co_await (resolver.async_resolve(connect_host, cfg.port, net::use_awaitable) ||
                      resolve_timer.async_wait(net::use_awaitable));
        if (resolve_result.index() == 1) {
            co_return PrivateRestError::Resolve;
        }
        auto results = std::get<0>(resolve_result);

        current_stage = PrivateRestError::Connect;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_connect_timeout_ms()));
        co_await beast::get_lowest_layer(stream).async_connect(results, net::use_awaitable);

        current_stage = PrivateRestError::TlsHandshake;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_handshake_timeout_ms()));
        boost::system::error_code handshake_error;
        co_await stream.async_handshake(ssl::stream_base::client, net::redirect_error(net::use_awaitable, handshake_error));
        if (handshake_error) {
            if (diagnostics) record_tls_handshake_failure(stream.native_handle(), handshake_error, *diagnostics);
            co_return PrivateRestError::TlsHandshake;
        }

        http::request<http::empty_body> req{http::verb::get, target, 11};
        req.set(http::field::host, host);
        req.set(http::field::user_agent, "HengYuan/0.1");
        req.set("X-MBX-APIKEY", api_key);

        // Same place and same meaning as in fetch_signed_body_coro().
        if (freeze.frozen()) [[unlikely]] co_return PrivateRestError::RateLimitFrozen;
        current_stage = PrivateRestError::Write;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_write_timeout_ms()));
        co_await http::async_write(stream, req, net::use_awaitable);

        current_stage = PrivateRestError::Read;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_read_timeout_ms()));
        beast::flat_buffer buffer;
        http::response_parser<http::string_body> parser;
        parser.header_limit(permit.max_header_bytes());
        parser.body_limit(permit.max_body_bytes());
        boost::system::error_code header_error;
        co_await http::async_read_header(stream, buffer, parser, net::redirect_error(net::use_awaitable, header_error));
        record_rate_limit_answer(parser, header_error, freeze);
        if (diagnostics) diagnostics->http_status = non_success_header_status(parser, header_error).value_or(0);
        if (header_error) co_return PrivateRestError::Read;
        co_await http::async_read(stream, buffer, parser, net::use_awaitable);
        auto res = parser.release();

        beast::get_lowest_layer(stream).close();

        RawHttpAnswer answer;
        answer.http_status = static_cast<std::uint16_t>(res.result_int());
        answer.body = std::move(res.body());
        co_return std::move(answer);

    } catch (...) {
        co_return current_stage;
    }
}

// L4 §5: GET /api/v3/exchangeInfo is public/unauthenticated, but (unlike
// fetch_server_time_coro's fixed "/api/v3/time" target) needs a caller-supplied target string
// carrying the optional `symbols` filter -- this coroutine is fetch_server_time_coro's shape
// (no X-MBX-APIKEY header; never signs anything) crossed with fetch_signed_body_coro's shape
// (variable target, returns the raw response body for the caller to parse). Deliberately NOT a
// third mode bolted onto fetch_signed_body_coro (e.g. an empty api_key parameter meaning
// "skip the header"): keeping "always sets a real API key" as fetch_signed_body_coro's one
// invariant, with no conditional to accidentally weaken for a genuinely signed call later, is
// simpler to verify by inspection than a shared coroutine with a signed/unsigned branch.
inline net::awaitable<std::variant<std::string, PrivateRestError>> fetch_public_body_coro(
    EndpointPermit permit, RateLimitPermit budget, std::string target, PrivateRestConfig cfg,
    RestTestSeam seam) {
    static_cast<void>(budget);  // the proof is the parameter itself: see RateLimitPermit
    using namespace boost::asio::experimental::awaitable_operators;

    PrivateRestError current_stage = PrivateRestError::Resolve;
    try {
        // The host is the permit's and nobody else's: SNI, hostname verification, the Host header and
        // (unless a test seam redirects the TCP connection) the connect target all use it.
        const std::string host(permit.host());
        auto executor = co_await net::this_coro::executor;

        ssl::context ssl_ctx(ssl::context::tlsv12_client);
        hy::configure_binance_ssl_context(ssl_ctx);
        if (!seam.extra_trusted_ca_pem_path().empty()) {
            ssl_ctx.load_verify_file(seam.extra_trusted_ca_pem_path());
        }

        tcp::resolver resolver(executor);
        beast::ssl_stream<beast::tcp_stream> stream(executor, ssl_ctx);

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
        if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) {
            co_return PrivateRestError::TlsHandshake;
        }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
        hy::configure_binance_hostname_verification(stream, host);

        const std::string& connect_host =
            seam.connect_host_override().empty() ? host : seam.connect_host_override();
        net::steady_timer resolve_timer(executor);
        resolve_timer.expires_after(std::chrono::milliseconds(cfg.effective_resolve_timeout_ms()));
        auto resolve_result =
            co_await (resolver.async_resolve(connect_host, cfg.port, net::use_awaitable) ||
                      resolve_timer.async_wait(net::use_awaitable));
        if (resolve_result.index() == 1) {
            co_return PrivateRestError::Resolve;
        }
        auto results = std::get<0>(resolve_result);

        current_stage = PrivateRestError::Connect;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_connect_timeout_ms()));
        co_await beast::get_lowest_layer(stream).async_connect(results, net::use_awaitable);

        current_stage = PrivateRestError::TlsHandshake;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_handshake_timeout_ms()));
        co_await stream.async_handshake(ssl::stream_base::client, net::use_awaitable);

        http::request<http::empty_body> req{http::verb::get, target, 11};
        req.set(http::field::host, host);
        req.set(http::field::user_agent, "HengYuan/0.1");
        // Public endpoint (spec §5): deliberately no X-MBX-APIKEY header, mirroring
        // fetch_server_time_coro's own unsigned request. Never negotiates compression either
        // (spec §8) -- no Accept-Encoding header is ever sent.

        current_stage = PrivateRestError::Write;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_write_timeout_ms()));
        co_await http::async_write(stream, req, net::use_awaitable);

        current_stage = PrivateRestError::Read;
        beast::get_lowest_layer(stream).expires_after(std::chrono::milliseconds(cfg.effective_read_timeout_ms()));
        beast::flat_buffer buffer;
        http::response_parser<http::string_body> parser;
        parser.header_limit(permit.max_header_bytes());
        // The cap of the ExchangeInfo kind (transport_policy.hpp::response_cap_bytes): exchangeInfo's answer is
        // far larger than /time or /account, but the `symbols`-filtered call production code is expected to
        // make (see fetch_exchange_info()'s own doc comment on why an unfiltered call isn't a supported
        // production shape) is a few hundred KiB at most. Binance's full, unfiltered listing runs several MiB
        // and is refused here at the read stage, by design.
        parser.body_limit(permit.max_body_bytes());
        co_await http::async_read(stream, buffer, parser, net::use_awaitable);
        auto res = parser.release();

        beast::get_lowest_layer(stream).close();

        if (res.result() != http::status::ok) {
            co_return PrivateRestError::HttpStatus;
        }
        co_return res.body();

    } catch (...) {
        co_return current_stage;
    }
}

}  // namespace detail

// Owns one bound credential set + one clock-offset publisher. Not internally thread-safe: the
// same single-owning-thread discipline BoundHmacCredentials itself already requires (construct
// + every sign()/copy_api_key() call from one thread, spec §9) applies transitively to this
// whole class's public methods -- this class does not add its own synchronization on top of
// that, nor does it implement the full actor/scheduler owner-thread model spec §9 describes
// (explicit non-goal for this slice; see this file's header comment).
class BinancePrivateRestClient {
public:
    // rate_limiter/weight_table: TODO 1A.5-follow-up (Batch H, H1) -- trailing defaulted
    // parameters, not inserted earlier, so the 30+ existing call sites in
    // test_binance_private_rest.cpp constructing this with just (binding, creds) keep
    // compiling unchanged. nullptr means "no local rate-limit awareness" (this class's
    // pre-H1 behavior) -- query_order() below only reserves budget when a tracker is
    // actually supplied. spot_rate_limit_budget.hpp's own header comment already
    // anticipated this exact call site ("rate-limit awareness for query_order()... those
    // run on threads other than the one this tracker is owned by" -- true when written,
    // no longer true once a caller wires query_order()/submit_order() onto the same
    // single hot/submit thread this whole batch's design already requires; see
    // SpotRateLimitTracker's THREAD OWNERSHIP comment). Non-owning: the tracker/table
    // must outlive this client, same convention EnvironmentBinding/creds_ already follow.
    // default_cfg: Batch H, H2 -- the config every below-8-method no-cfg-arg overload
    // forwards to (see e.g. query_order(const OrderExpectation&) further down). Passed by
    // value and moved into default_cfg_ deliberately: this constructor is noexcept, and
    // PrivateRestConfig holds a std::string member (port) -- a copy-construction from a const&
    // could theoretically throw (bad_alloc), which inside a noexcept constructor would call
    // std::terminate(). Taking it by value pushes any such copy to the caller's side of this
    // function's boundary; std::string's move constructor itself never throws.
    // freeze: the process's one 429/418 state (rest_rate_limit_freeze.hpp). Required, unlike the tracker: a client that did not know of a freeze
    // would keep sending into a ban, so there is no default, no null and no setter to forget. Every client of a process gets the same object, which
    // must outlive it. All signed methods refuse while it is frozen (RateLimitFrozen / NotSent, nothing signed, nothing sent, no budget spent), and
    // each of them freezes it when the exchange answers 429/418. The unsigned ones (sync_clock(), read_server_time(), fetch_exchange_info()) do neither.
    BinancePrivateRestClient(EnvironmentBinding binding,
                              std::unique_ptr<BoundHmacCredentials> creds,
                              RestRateLimitFreeze& freeze,
                              SpotRateLimitTracker* rate_limiter = nullptr,
                              EndpointWeightTable weight_table = {},
                              PrivateRestConfig default_cfg = {}) noexcept
        : binding_(binding),
          creds_(std::move(creds)),
          freeze_(freeze),
          rate_limiter_(rate_limiter),
          weight_table_(weight_table),
          default_cfg_(std::move(default_cfg)) {}

    // Call once, before the first sync_clock()/fetch_account(), on the same thread that will
    // make those calls. Spec §8: verifies the TLS trust store this process would actually use
    // resolves to something non-empty -- never proceeds on a silently-empty trust store, which
    // would otherwise make every handshake fail closed for a reason indistinguishable from "the
    // server's certificate is bad."
    bool init() const noexcept {
        try {
            ssl::context probe(ssl::context::tlsv12_client);
            hy::configure_binance_ssl_context(probe);
            return hy::binance_tls_trust_store_populated(probe);
        } catch (...) {
            return false;
        }
    }

    // Would a signed request be refused right now because of an earlier 429/418? For a caller that wants to know before it commits to anything
    // (SubmitPort::sends_frozen()); the signed methods ask again themselves.
    [[nodiscard]] bool signed_sends_frozen() const noexcept { return freeze_.frozen(); }

    // Batch H, H2: read-only view of what every no-cfg overload below forwards to.
    const PrivateRestConfig& default_config() const noexcept { return default_cfg_; }

    // No-cfg overload -- Batch H, H2: forwards to default_cfg_ (see the constructor's own
    // comment on why). This is what every caller that omits cfg resolves to, including
    // query_order_adapter()/submit_order_adapter() below and any direct caller (H3's
    // keepalive scheduler, H6's cold-start sequence) that never had a reason to know about
    // per-call config in the first place -- they all automatically pick up whatever
    // default_cfg_ this instance was constructed with, without needing to remember to pass
    // it explicitly at every call site.
    PrivateRestError sync_clock() { return sync_clock(default_cfg_); }

    // §3: unauthenticated. On success, computes the offset (RTT > kMaxUsableRttMs is silently
    // discarded -- compute_clock_offset()'s own contract, not a bug here) and publishes it via
    // clock_publisher(), closing the previously-offline-only clock-sync loop. Never signs
    // anything and never touches creds_. An offset whose magnitude exceeds the bound environment's
    // recv window (check_clock_skew(), SAFE-01 slice 4) is NOT published and returns
    // ClockSkewTooLarge: a local clock that far off, or a serverTime that implausible, is not
    // something to calibrate against -- a previously published snapshot just ages out on its TTL.
    PrivateRestError sync_clock(const PrivateRestConfig& cfg) { return sync_clock_impl(cfg, nullptr); }

    // D5 R3b-1: the same round trip as sync_clock() (the offset is published exactly as there, the same refusals apply), and the exchange's
    // serverTime of that round trip is handed out as well -- the operator tool's fence is counted on it. `server_time_ms` is left untouched on
    // every failure. Never throws.
    PrivateRestError read_server_time(std::int64_t& server_time_ms, ServerTimeReadDiagnostics* diagnostics = nullptr) noexcept {
        if (diagnostics) *diagnostics = {};
        try {
            std::int64_t value = 0;
            const PrivateRestError e = sync_clock_impl(default_cfg_, &value, diagnostics);
            if (e == PrivateRestError::None) server_time_ms = value;
            return e;
        } catch (...) {
            return PrivateRestError::Read;
        }
    }

private:
    PrivateRestError sync_clock_impl(const PrivateRestConfig& cfg, std::int64_t* server_time_ms_out,
                                    ServerTimeReadDiagnostics* diagnostics = nullptr) {
        const auto permit = endpoint_permit(ResponseKind::ServerTime);
        if (!permit) return PrivateRestError::InvalidConfig;
        // Budget before the network (L4 §7.4): GET /api/v3/time, weight 1, Reconciliation lane. Refused
        // here, before anything is resolved or connected, when that lane is out of budget.
        const auto budget = reserve_budget(PrivateRestEndpoint::GetServerTime);
        if (!budget) return PrivateRestError::RateLimitExhausted;
        net::io_context ioc;
        std::variant<detail::ServerTimeFetchResult, PrivateRestError> outcome =
            PrivateRestError::None;
        net::co_spawn(
            ioc, detail::fetch_server_time_coro(*permit, *budget, cfg, test_seam_, diagnostics),
            [&outcome](std::exception_ptr eptr,
                       std::variant<detail::ServerTimeFetchResult, PrivateRestError> r) {
                if (eptr) {
                    // The coroutine itself catches everything (spec §8); anything that still
                    // escapes here (e.g. std::bad_alloc from Asio/Beast setup) is genuinely
                    // exceptional, matching binance_rest_snapshot.hpp's own precedent.
                    std::rethrow_exception(eptr);
                }
                outcome = std::move(r);
            });
        ioc.run();

        if (std::holds_alternative<PrivateRestError>(outcome)) {
            return std::get<PrivateRestError>(outcome);
        }
        const auto& r = std::get<detail::ServerTimeFetchResult>(outcome);
        ClockOffsetSnapshot snap{};
        if (!compute_clock_offset(r.local_send_ms, r.local_recv_ms, r.server_time_ms,
                                   r.fetch_sample, snap)) {
            std::int64_t round_trip_ms = 0;
            if (diagnostics && checked_sub_i64(r.local_recv_ms, r.local_send_ms, round_trip_ms) &&
                (round_trip_ms < 0 || round_trip_ms > kMaxUsableRttMs)) {
                diagnostics->rejected_round_trip_ms = round_trip_ms;
            }
            return PrivateRestError::JsonParse;
        }
        // The offset's magnitude, judged by the transport policy's own check: the gap between the
        // request's midpoint on the local clock (the point compute_clock_offset() measured the
        // offset from) and the exchange's serverTime. Nothing past the window is published.
        std::int64_t rtt_ms = 0;
        std::int64_t local_mid_ms = 0;
        if (!checked_sub_i64(r.local_recv_ms, r.local_send_ms, rtt_ms) ||
            !checked_add_i64(r.local_send_ms, rtt_ms / 2, local_mid_ms) ||
            check_clock_skew(local_mid_ms, r.server_time_ms, binding_.transport_policy().recv_window_ms) !=
                TransportCheck::Ok) {
            return PrivateRestError::ClockSkewTooLarge;
        }
        clock_pub_.publish(snap);
        if (server_time_ms_out != nullptr) *server_time_ms_out = r.server_time_ms;
        return PrivateRestError::None;
    }

public:
    // §4: signed. Fails closed on a stale/never-synced clock -- issue_clock_ready_token()
    // is the sole call site for that judgment, and this function never falls back to
    // uncalibrated local system time on its own failure (spec §2.2's core invariant). `out` is
    // No-cfg overload -- Batch H, H2 (see sync_clock()'s own overload comment above).
    PrivateRestError fetch_account(AccountSnapshot& out) {
        return fetch_account(out, default_cfg_);
    }

    // left COMPLETELY UNCHANGED on every failure path (§4.4) -- this function only ever
    // assigns to `out` once, on total success, exactly mirroring parse_account_response()'s own
    // build-then-assign discipline.
    PrivateRestError fetch_account(AccountSnapshot& out, const PrivateRestConfig& cfg) {
        return fetch_account_impl(out, nullptr, cfg);
    }

    // Private-stream migration M5a-2a: the same fetch, and the account's uid as the exchange reports it for this key ("uid" is required in the
    // answer). The trading process binds its store to that value (store_binding_writer.hpp::ensure_store_binding()); a configured uid must never
    // stand in for it. `out` and `uid` are both left UNCHANGED on every failure path.
    PrivateRestError fetch_account(AccountSnapshot& out, std::uint64_t& uid) {
        return fetch_account_impl(out, &uid, default_cfg_);
    }
    PrivateRestError fetch_account(AccountSnapshot& out, std::uint64_t& uid, const PrivateRestConfig& cfg) {
        return fetch_account_impl(out, &uid, cfg);
    }

    // Declares the assets balances are wanted for (account_truth.hpp::AccountAssetScope, L4 spec 4.3): the base and quote asset of every symbol this
    // process trades. Every fetch_account() from now on converts and stores only those (each with the full strictness of an unscoped fetch) and counts
    // the rest (last_account_report()); without a declaration the original all-or-fail contract holds, and an account that holds more non-zero assets
    // than a snapshot can (the Spot Testnet funds every asset) is refused whole. Call once at startup, before the first fetch_account(), on the thread
    // that owns this client (the class is not thread-safe). An EMPTY scope is refused: false, and the client stays as it was.
    [[nodiscard]] bool set_account_scope(const AccountAssetScope& scope) noexcept {
        if (!scope.active()) return false;
        account_scope_ = scope;
        return true;
    }
    [[nodiscard]] const AccountAssetScope& account_scope() const noexcept { return account_scope_; }

    // What the most recent SUCCESSFUL fetch_account() saw: entries, stored, zero and out-of-scope counts. All zero until one succeeded; a failed fetch
    // leaves it untouched, like it leaves `out`.
    [[nodiscard]] const AccountParseReport& last_account_report() const noexcept { return last_account_report_; }

private:
    PrivateRestError fetch_account_impl(AccountSnapshot& out, std::uint64_t* uid_out, const PrivateRestConfig& cfg) {
        // The same entry guards as every sibling method. fetch_account() used to be the one public
        // method that went straight to `*creds_` (audit P2-002); the endpoint policy is checked
        // before anything is signed (audit P2-001).
        if (!creds_) return PrivateRestError::SigningFailed;
        const auto permit = endpoint_permit(ResponseKind::SignedJson);
        if (!permit) return PrivateRestError::InvalidConfig;
        if (freeze_.frozen()) [[unlikely]] return PrivateRestError::RateLimitFrozen;

        const auto clock_token = issue_clock_ready_token(clock_pub_, fetch_clock_pair());
        if (!clock_token) {
            return PrivateRestError::ClockNotFresh;
        }

        // Budget after the clock gate (a stale clock must not burn budget) and before anything is signed:
        // GET /api/v3/account, weight 20, Reconciliation lane (L4 §7.4).
        const auto budget = reserve_budget(PrivateRestEndpoint::GetAccount);
        if (!budget) return PrivateRestError::RateLimitExhausted;

        char recv_window_buf[24];
        const int n = std::snprintf(recv_window_buf, sizeof(recv_window_buf), "%lld",
                                     static_cast<long long>(cfg.recv_window_ms));
        if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(recv_window_buf)) {
            return PrivateRestError::InvalidConfig;
        }
        const std::pair<std::string_view, std::string_view> params[] = {
            {"recvWindow", std::string_view(recv_window_buf, static_cast<std::size_t>(n))},
        };
        auto [qerr, unsigned_query] = build_canonical_query(params);
        if (qerr != QuerySigningError::Ok) return PrivateRestError::SigningFailed;

        auto [serr, signed_query] = build_signed_query(*creds_, unsigned_query, *clock_token);
        if (serr != QuerySigningError::Ok) return PrivateRestError::SigningFailed;

        std::array<char, kApiKeyLen> key_buf{};
        std::size_t key_len = 0;
        if (!creds_->copy_api_key(key_buf, key_len) || key_len == 0) {
            return PrivateRestError::SigningFailed;
        }

        const std::string target = "/api/v3/account?" + std::string(signed_query.wire_bytes());

        net::io_context ioc;
        std::variant<std::string, PrivateRestError> outcome = PrivateRestError::None;
        net::co_spawn(
            ioc,
            detail::fetch_signed_body_coro(*permit, *budget, freeze_, target,
                                            std::string(key_buf.data(), key_len), cfg, test_seam_),
            [&outcome](std::exception_ptr eptr, std::variant<std::string, PrivateRestError> r) {
                if (eptr) std::rethrow_exception(eptr);
                outcome = std::move(r);
            });
        ioc.run();

        if (std::holds_alternative<PrivateRestError>(outcome)) {
            return std::get<PrivateRestError>(outcome);
        }

        AccountSnapshot parsed{};
        std::uint64_t parsed_uid = 0;
        AccountParseReport report{};
        const PrivateRestError perr = detail::parse_account_response_impl(std::get<std::string>(outcome), clock_token->server_ms(), parsed,
                                                                          uid_out != nullptr ? &parsed_uid : nullptr,
                                                                          account_scope_.active() ? &account_scope_ : nullptr, &report);
        if (perr != PrivateRestError::None) return perr;
        out = parsed;
        if (uid_out != nullptr) *uid_out = parsed_uid;
        last_account_report_ = report;
        return PrivateRestError::None;
    }

public:

    // §5: unauthenticated, like sync_clock() -- never signs anything, never touches creds_.
    //
    // `symbols` should almost always be non-empty in production: Binance's unfiltered
    // GET /api/v3/exchangeInfo returns 2000+ symbols, while kMaxSymbols is this system's own
    // fixed design capacity (account_truth.hpp) -- callers are expected to name only the
    // symbols they actually trade (e.g. {"BTCUSDT", "ETHUSDT"}), not fetch everything. An empty
    // `symbols` is only meant for local testing / one-off inspection, not a production calling
    // pattern; parse_exchange_info_response()'s own CapacityExceeded check is the fail-closed
    // depth-of-defense backstop if a caller (or a future Binance response shape) violates that
    // expectation, but it is a backstop, not the intended primary control.
    //
    // No-cfg overload -- Batch H, H2 (see sync_clock()'s own overload comment above).
    PrivateRestError fetch_exchange_info(ParsedExchangeInfo& out,
                                          std::span<const std::string_view> symbols) {
        return fetch_exchange_info(out, symbols, default_cfg_);
    }

    // `out` is left COMPLETELY UNCHANGED on every failure path, exactly mirroring
    // fetch_account()'s own build-then-assign discipline.
    PrivateRestError fetch_exchange_info(ParsedExchangeInfo& out,
                                          std::span<const std::string_view> symbols,
                                          const PrivateRestConfig& cfg) {
        const auto permit = endpoint_permit(ResponseKind::ExchangeInfo);
        if (!permit) return PrivateRestError::InvalidConfig;

        std::string target;
        if (!build_exchange_info_target(symbols, target)) {
            return PrivateRestError::InvalidConfig;
        }

        // GET /api/v3/exchangeInfo, weight 20, Reconciliation lane (L4 §7.4).
        const auto budget = reserve_budget(PrivateRestEndpoint::GetExchangeInfo);
        if (!budget) return PrivateRestError::RateLimitExhausted;

        net::io_context ioc;
        std::variant<std::string, PrivateRestError> outcome = PrivateRestError::None;
        net::co_spawn(
            ioc, detail::fetch_public_body_coro(*permit, *budget, target, cfg, test_seam_),
            [&outcome](std::exception_ptr eptr, std::variant<std::string, PrivateRestError> r) {
                if (eptr) std::rethrow_exception(eptr);
                outcome = std::move(r);
            });
        ioc.run();

        if (std::holds_alternative<PrivateRestError>(outcome)) {
            return std::get<PrivateRestError>(outcome);
        }

        return parse_exchange_info_response(std::get<std::string>(outcome), out);
    }

    // L4 §6: signed, single attempt -- the retry loop (§6.2) lives in the orchestrator/
    // order_tracker.hpp's poll_once(), which already owns query_attempts and backoff; this
    // method never loops or sleeps internally. Structurally mirrors fetch_account() (same
    // clock-freshness gate, same build_canonical_query/build_signed_query/copy_api_key
    // sequence, same detail::fetch_signed_body_coro reuse) with two deliberate additions
    // fetch_account() itself does not need:
    //
    //   1. Explicit `noexcept` -- required by QueryPort::QueryFn's ABI (order_tracker.hpp),
    //      a plain C-style function pointer with no exception-propagation path. fetch_account()
    //      is NOT noexcept and can let an exceptional (should-never-happen) exception from the
    //      coroutine's completion handler propagate to its caller; this method has no such
    //      freedom -- the same rethrow would call std::terminate() here, taking down whichever
    //      thread poll_once() runs on along with every other order it was tracking. The
    //      try/catch below folds that into Inconclusive instead, which is strictly safer: it
    //      routes even a genuinely unexpected internal fault through the same retry/backoff/
    //      eventual-EscalateToOperator path every other Inconclusive already uses, rather than
    //      crashing the reconcile thread.
    //   2. Explicit entry guards (`creds_`/`expected` non-empty). fetch_account() used to lack
    //      the `creds_` one (audit P2-002, closed in SAFE-01 slice 1) -- no reason for this
    //      method to repeat that gap.
    // No-cfg overload -- Batch H, H2 (see sync_clock()'s own overload comment above).
    // query_order_adapter() below is the intended real caller: QueryPort::QueryFn's fixed
    // C-ABI signature (order_tracker.hpp) has no PrivateRestConfig parameter at all, so
    // there was previously no way for a caller to inject a custom timeout into the one
    // production path that actually triggers this call -- this overload is what makes
    // default_cfg_ reachable from there.
    QueryResult query_order(const OrderExpectation& expected) noexcept {
        return query_order(expected, default_cfg_);
    }

    // R-10: every early return BEFORE the network section below returns QueryResult::not_sent()
    // (QueryOutcome::NotSent), not a bare Inconclusive: nothing was sent, so poll_once() must not
    // count it toward the UNKNOWN quarantine criterion. So does the 429/418 freeze, here and in the
    // coroutine's check right before the write. From the network section on -- a
    // transport failure, an HTTP error status, an unparseable or non-matching body -- the query
    // WAS sent, and those stay Inconclusive (and counted), exactly as before. An exception caught
    // at the end is ambiguous about whether the request went out, so it also stays Inconclusive:
    // the fail-closed direction is the one that counts.
    QueryResult query_order(const OrderExpectation& expected,
                             const PrivateRestConfig& cfg) noexcept {
        if (expected.pending_cancel.present()) {
            return query_spot_cancel_order(
                expected, {expected.cancel_exchange_order_id, expected.pending_cancel.alias}, cfg);
        }
        return query_order_impl(expected, cfg, nullptr);
    }

    // Query by the immutable exchange ID after a cancel might have replaced the original client ID.
    QueryResult query_spot_cancel_order(const OrderExpectation& expected, const SpotCancelIdentity& cancel,
                                       const PrivateRestConfig& cfg) noexcept {
        if (!detail::valid_spot_cancel_identity(expected, cancel)) return QueryResult::not_sent();
        return query_order_impl(expected, cfg, &cancel);
    }

private:
    QueryResult query_order_impl(const OrderExpectation& expected, const PrivateRestConfig& cfg,
                                 const SpotCancelIdentity* cancel) noexcept {
        if (!creds_) return QueryResult::not_sent();
        const auto permit = endpoint_permit(ResponseKind::SignedJson);
        if (!permit) return QueryResult::not_sent();  // nothing sent (R-10)
        if (freeze_.frozen()) [[unlikely]] return QueryResult::not_sent();
        if (expected.client_order_id.empty()) return QueryResult::not_sent();
        if (expected.rules_snapshot_at_submit.symbol[0] == '\0') return QueryResult::not_sent();

        try {
            const auto clock_token = issue_clock_ready_token(clock_pub_, fetch_clock_pair());
            if (!clock_token) {
                return QueryResult::not_sent();  // ClockNotFresh: nothing signed, nothing sent
            }

            // docs/BINANCE_PRIVATE_REST_L4_SPEC.md §7.4 (P0): every signed/public REST send
            // path must reserve budget (reserve_budget()) before sending --
            // GetOrder was the one confirmed-missing call site (Batch H, H1). rate_limiter_
            // == nullptr means no tracker was wired in (this class's pre-H1 default,
            // preserved for every existing caller/test) -- skip the check entirely rather
            // than fail closed on an absent tracker; a caller that wants the limit enforced
            // must opt in by supplying one.
            //
            // A refused reservation returns NotSent (R-10). It used to look exactly like a
            // real Inconclusive query, so poll_once() counted it toward the old three-attempt
            // cap and three ticks blocked by local rate limiting could quarantine an order
            // that was never even asked about -- an EscalatedToOperator that never releases
            // its InFlightRegistry slot. Now the refused call costs no attempt; the time it
            // burns still counts toward the quarantine hard cap, so a permanently throttled
            // order is still bounded.
            const auto budget = reserve_budget(PrivateRestEndpoint::GetOrder);
            if (!budget) return QueryResult::not_sent();

            char recv_window_buf[24];
            const int n = std::snprintf(recv_window_buf, sizeof(recv_window_buf), "%lld",
                                         static_cast<long long>(cfg.recv_window_ms));
            if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(recv_window_buf)) {
                return QueryResult::not_sent();
            }
            std::array<char, 24> order_id{};
            std::pair<std::string_view, std::string_view> order_param{
                "origClientOrderId", expected.client_order_id.view()};
            if (cancel) {
                const auto id = std::to_chars(order_id.data(), order_id.data() + order_id.size(),
                                              cancel->exchange_order_id);
                if (id.ec != std::errc{}) return QueryResult::not_sent();
                order_param = {"orderId", {order_id.data(), static_cast<std::size_t>(id.ptr - order_id.data())}};
            }
            const std::pair<std::string_view, std::string_view> params[] = {
                order_param,
                {"recvWindow", std::string_view(recv_window_buf, static_cast<std::size_t>(n))},
                {"symbol", expected.rules_snapshot_at_submit.symbol_name()},
            };
            auto [qerr, unsigned_query] = build_canonical_query(params);
            if (qerr != QuerySigningError::Ok) return QueryResult::not_sent();

            auto [serr, signed_query] = build_signed_query(*creds_, unsigned_query, *clock_token);
            if (serr != QuerySigningError::Ok) return QueryResult::not_sent();

            std::array<char, kApiKeyLen> key_buf{};
            std::size_t key_len = 0;
            if (!creds_->copy_api_key(key_buf, key_len) || key_len == 0) {
                return QueryResult::not_sent();
            }

            const std::string target = "/api/v3/order?" + std::string(signed_query.wire_bytes());

            net::io_context ioc;
            std::variant<std::string, PrivateRestError> outcome = PrivateRestError::None;
            net::co_spawn(
                ioc,
                detail::fetch_signed_body_coro(*permit, *budget, freeze_, target,
                                                std::string(key_buf.data(), key_len), cfg,
                                                test_seam_),
                [&outcome](std::exception_ptr eptr, std::variant<std::string, PrivateRestError> r) {
                    if (eptr) std::rethrow_exception(eptr);
                    outcome = std::move(r);
                });
            ioc.run();

            if (const auto* error = std::get_if<PrivateRestError>(&outcome)) {
                // A freeze that arrived while this query was connecting: refused before the write, so still NotSent.
                if (*error == PrivateRestError::RateLimitFrozen) return QueryResult::not_sent();
                return {};  // network/HTTP-status/JSON-transport failure -> Inconclusive
            }

            return detail::parse_spot_order_observation(std::get<std::string>(outcome), expected, cancel);
        } catch (...) {
            return {};  // see the noexcept note above -- never let this method throw
        }
    }

public:
    // One Testnet attempt. The caller retains the immutable order identity and alias for reconciliation.
    SpotCancelResult cancel_testnet_spot_order(const OrderExpectation& expected, const SpotCancelIdentity& cancel,
                                              const PrivateRestConfig& cfg) noexcept {
        return cancel_spot_order_once(expected, cancel, cfg, nullptr);
    }

    DurableSpotCancelResult cancel_recovered_testnet_order(
        DurableAuditSink& sink, std::string_view coid, const ClientOrderId& alias, const SymbolRules& rules,
        std::int64_t now_ms, const PrivateRestConfig& cfg) noexcept {
        return cancel_recovered_order(sink, coid, &alias, rules, now_ms, cfg, nullptr);
    }

    // For a recovered cancel that is still pending while the exchange still shows the order working: sends the SAME DELETE again
    // (same order id, same recorded alias), once per exclusive open, after recording that durably. Never writes
    // OrderCancelNotSent: the first DELETE may have been sent. No program calls it yet.
    DurableSpotCancelResult resend_recovered_testnet_cancel(
        DurableAuditSink& sink, std::string_view coid, const SymbolRules& rules, std::int64_t now_ms,
        const PrivateRestConfig& cfg) noexcept {
        return cancel_recovered_order(sink, coid, nullptr, rules, now_ms, cfg, nullptr);
    }

    // Runs on the execution owner after it obtains a fresh, exclusive open of the order log.
    // The authority and kill switch are owned by that same caller for the duration of the send.
    DurableSpotCancelResult cancel_authorized_recovered_order(
        DurableAuditSink& sink, const AutomaticCancelRequest& request, const OwnerCancelAuthority& authority,
        const KillSwitch& kill_switch, const ClientOrderId& alias, const SymbolRules& rules,
        std::int64_t now_ms, const PrivateRestConfig& cfg) noexcept {
        return authorized_cancel(sink, request, authority, kill_switch, &alias, rules, now_ms, cfg);
    }

    // Ownership transfers only after the trading loop and its producers have stopped.
    DurableSpotCancelResult cancel_handed_off_order(
        std::unique_ptr<DurableAuditSink> sink, const AutomaticCancelRequest& request, const OwnerCancelAuthority& authority,
        const KillSwitch& kill_switch, const ClientOrderId& alias, const SymbolRules& rules,
        std::int64_t now_ms, const PrivateRestConfig& cfg) noexcept {
        if (!sink || !sink->prepare_cancel_handoff()) {
            return {{}, {}, {QueryResult::not_sent(), PrivateRestError::InvalidConfig}, {}};
        }
        return cancel_authorized_recovered_order(*sink, request, authority, kill_switch, alias, rules, now_ms, cfg);
    }

    // The Owner-authorized resend: the handed-off form of resend_recovered_testnet_cancel(), for either environment. The request
    // names a pending cancel (PrivateStreamPipeline::take_cancel_resend()); the recorded alias is reused.
    DurableSpotCancelResult resend_handed_off_cancel(
        std::unique_ptr<DurableAuditSink> sink, const AutomaticCancelRequest& request, const OwnerCancelAuthority& authority,
        const KillSwitch& kill_switch, const SymbolRules& rules, std::int64_t now_ms, const PrivateRestConfig& cfg) noexcept {
        if (!sink || !sink->prepare_cancel_handoff()) {
            return {{}, {}, {QueryResult::not_sent(), PrivateRestError::InvalidConfig}, {}};
        }
        return authorized_cancel(*sink, request, authority, kill_switch, nullptr, rules, now_ms, cfg);
    }

private:
    struct CancelAuthorization {
        const AutomaticCancelRequest& request;
        const OwnerCancelAuthority& authority;
        const KillSwitch& kill_switch;
        const ClockOffsetPublisher& clock;

        bool permits() const noexcept {
            const auto kill = kill_switch.cancel_snapshot();
            return kill && emergency_cancel_requested(kill->state) &&
                   request.kill_revision == kill->revision &&
                   authority.permits(request, clock, fetch_clock_pair());
        }

        static bool check_write(const void* context) noexcept {
            return static_cast<const CancelAuthorization*>(context)->permits();
        }
    };

    DurableSpotCancelResult authorized_cancel(
        DurableAuditSink& sink, const AutomaticCancelRequest& request, const OwnerCancelAuthority& authority,
        const KillSwitch& kill_switch, const ClientOrderId* new_alias, const SymbolRules& rules,
        std::int64_t now_ms, const PrivateRestConfig& cfg) noexcept {
        if (!request.handle.valid() || request.handle.generation == 0 ||
            request.client_order_id.id[kClientOrderIdLen] != '\0') {
            return {{}, {}, {QueryResult::not_sent(), PrivateRestError::InvalidConfig}, {}};
        }
        const CancelAuthorization authorization{request, authority, kill_switch, clock_pub_};
        return cancel_recovered_order(sink, request.client_order_id.view(), new_alias, rules, now_ms, cfg, &authorization);
    }

    SpotCancelResult cancel_spot_order_once(const OrderExpectation& expected, const SpotCancelIdentity& cancel,
                                           const PrivateRestConfig& cfg,
                                           const CancelAuthorization* authorization) noexcept {
        const auto not_sent = [](PrivateRestError error) {
            return SpotCancelResult{QueryResult::not_sent(), error};
        };
        if (!rate_limiter_ || (!authorization && binding_.environment() != BinanceEnvironment::Testnet)) {
            return not_sent(PrivateRestError::InvalidConfig);
        }
        if (authorization && !authorization->permits()) return not_sent(PrivateRestError::CancelNotAuthorized);
        const auto permit = endpoint_permit(ResponseKind::SignedJson);
        if (!permit) return not_sent(PrivateRestError::InvalidConfig);
        if (!creds_) return not_sent(PrivateRestError::SigningFailed);
        if (freeze_.frozen()) [[unlikely]] return not_sent(PrivateRestError::RateLimitFrozen);

        bool started = false;
        try {
            const auto query = build_spot_cancel_query(expected, cancel, cfg.recv_window_ms);
            if (!query) return not_sent(PrivateRestError::InvalidConfig);
            const auto clock_token = issue_clock_ready_token(clock_pub_, fetch_clock_pair());
            if (!clock_token) return not_sent(PrivateRestError::ClockNotFresh);

            auto [sign_error, signed_query] = build_signed_query(*creds_, *query, *clock_token);
            if (sign_error != QuerySigningError::Ok) return not_sent(PrivateRestError::SigningFailed);

            std::array<char, kApiKeyLen> key_buf{};
            std::size_t key_len = 0;
            if (!creds_->copy_api_key(key_buf, key_len) || key_len == 0) {
                return not_sent(PrivateRestError::SigningFailed);
            }

            const std::string target = "/api/v3/order?" + std::string(signed_query.wire_bytes());
            const auto budget = rate_limiter_->reserve_weight_only_explicit(RateLimitLane::Emergency,
                                                                            kSpotCancelCallWeight);
            if (!budget) return not_sent(PrivateRestError::RateLimitExhausted);

            net::io_context ioc;
            std::variant<std::string, PrivateRestError> outcome = PrivateRestError::Read;
            const detail::CancelWriteCheck final_check = authorization
                ? detail::CancelWriteCheck{&CancelAuthorization::check_write, authorization} : detail::CancelWriteCheck{};
            net::co_spawn(
                ioc,
                detail::fetch_signed_body_coro(*permit, *budget, freeze_, target, std::string(key_buf.data(), key_len),
                                               cfg, test_seam_, http::verb::delete_, final_check),
                [&outcome](std::exception_ptr eptr, std::variant<std::string, PrivateRestError> answer) {
                    if (eptr) std::rethrow_exception(eptr);
                    outcome = std::move(answer);
                });
            started = true;
            ioc.run();

            if (const auto* error = std::get_if<PrivateRestError>(&outcome)) {
                if (*error == PrivateRestError::Resolve || *error == PrivateRestError::Connect ||
                    *error == PrivateRestError::TlsHandshake || *error == PrivateRestError::CancelNotAuthorized ||
                    *error == PrivateRestError::RateLimitFrozen) {
                    return not_sent(*error);
                }
                return {{}, *error};
            }

            const auto observation = parse_spot_cancel_response(std::get<std::string>(outcome), expected, cancel);
            const auto error = observation.outcome == QueryOutcome::Found
                                   ? PrivateRestError::None : PrivateRestError::MalformedResponse;
            return {observation, error};
        } catch (...) {
            return started ? SpotCancelResult{{}, PrivateRestError::Read}
                           : not_sent(PrivateRestError::InvalidConfig);
        }
    }

    // Verify the account and the recovered working order under the exclusive store open.
    // One durable preparation allows one DELETE. `new_alias` null means a resend of the pending cancel the log already holds.
    DurableSpotCancelResult cancel_recovered_order(
        DurableAuditSink& sink, std::string_view coid, const ClientOrderId* new_alias, const SymbolRules& rules,
        std::int64_t now_ms, const PrivateRestConfig& cfg, const CancelAuthorization* authorization) noexcept {
        DurableSpotCancelResult out{};
        out.exchange = {QueryResult::not_sent(), PrivateRestError::InvalidConfig};
        const auto environment = binding_.environment() == BinanceEnvironment::Testnet
                                 ? StoreEnvironment::Testnet : StoreEnvironment::Production;
        if ((!authorization && environment != StoreEnvironment::Testnet) || !rate_limiter_ || !sink.is_open() ||
            sink.open_mode() != AuditSinkOpenMode::Trading || sink.fenced() || sink.appended_since_recovery_ ||
            rules.symbol[kSymbolNameLen - 1] != '\0' || now_ms <= 0) return out;
        if (sink.recovery_status() != RecoveryScanStatus::Recovered) return out;
        const auto store_binding = sink.read_binding();
        if (store_binding.status != StoreBindingStatus::Bound ||
            store_binding.binding.environment != environment) return out;
        if (authorization) {
            const auto& request = authorization->request;
            if (request.subject.environment != environment ||
                request.subject.account_uid != store_binding.binding.account_uid ||
                request.subject.store_uuid_lo != sink.store_uuid_lo() ||
                request.subject.store_uuid_hi != sink.store_uuid_hi()) return out;
            if (!authorization->permits()) {
                out.exchange.error = PrivateRestError::CancelNotAuthorized;
                return out;
            }
            if (rules.symbol_name() != std::string_view(request.symbol)) return out;
        }
        const auto entries = sink.recovered_checkpoints();
        const auto found = std::find_if(entries.begin(), entries.end(),
                                        [coid](const auto& cp) { return cp.client_order_id.view() == coid; });
        if (found == entries.end() || found->exchange_order_id_conflict || found->mode != ExecutionMode::Live) return out;
        const bool resend = new_alias == nullptr;
        if (resend) {
            if (!found->pending_cancel.present() || found->resulting_state != OrderState::CancelRequested ||
                rules.symbol_name() != std::string_view(found->pending_cancel.symbol)) return out;
        } else if (found->pending_cancel.present() || !cancel_prepared::working(found->resulting_state)) {
            return out;
        }
        const ClientOrderId alias = resend ? found->pending_cancel.alias : *new_alias;
        // What the exchange has to show for a DELETE to go out: the order working, with the fill the log holds.
        const OrderState working_state =
            resend ? cancel_prepared::working_state_for(found->filled_qty_ticks) : found->resulting_state;

        if (authorization && (found->exchange_order_id != authorization->request.exchange_order_id ||
                              found->symbol_id != authorization->request.symbol_id)) return out;

        OrderExpectation expected = OrderExpectation::from(checkpoint_to_order_record(*found));
        expected.rules_snapshot_at_submit = rules;
        if (resend) found->pending_cancel.apply_rules(expected.rules_snapshot_at_submit);
        const SpotCancelIdentity identity{found->exchange_order_id, alias};
        if (!detail::valid_spot_cancel_identity(expected, identity) ||
            !cancel_prepared::valid_alias(alias.view())) return out;
        try {
            AccountSnapshot account;
            std::uint64_t uid = 0;
            const auto account_error = fetch_account(account, uid, cfg);
            if (account_error != PrivateRestError::None) {
                out.exchange.error = account_error;
                return out;
            }
            if (!account.can_trade() || judge_store_binding(store_binding, environment, uid) !=
                                           BindingJudgement::Match) return out;

            const auto working = query_spot_cancel_order(expected, identity, cfg);
            if (working.outcome != QueryOutcome::Found || working.confirmed_state != working_state ||
                working.filled_qty_ticks != found->filled_qty_ticks ||
                working.avg_fill_price_ticks != found->avg_fill_price_ticks) {
                if (freeze_.frozen()) out.exchange.error = PrivateRestError::RateLimitFrozen;  // refused, or answered 429/418
                return out;
            }

            if (authorization && !authorization->permits()) {
                out.exchange.error = PrivateRestError::CancelNotAuthorized;
                return out;
            }
            // Asked before anything is written: a preparation (or the one resend this open is allowed) must not be spent on a DELETE that
            // cannot go out. A freeze that arrives after this line is refused by the send itself and closed by the rules below.
            if (freeze_.frozen()) [[unlikely]] {
                out.exchange.error = PrivateRestError::RateLimitFrozen;
                return out;
            }
            out.prepared = resend ? sink.append_cancel_resend(coid, now_ms)
                                  : sink.append_cancel_prepared(coid, alias, rules, now_ms);
            if (!out.prepared.acked()) return out;

            out.exchange = cancel_spot_order_once(expected, identity, cfg, authorization);
            const auto& observation = out.exchange.observation;
            if (observation.outcome == QueryOutcome::NotSent) {
                if (!resend) out.not_sent = sink.append_cancel_not_sent(now_ms);
                return out;
            }
            if (observation.outcome != QueryOutcome::Found) return out;
            if (observation.filled_qty_ticks < working.filled_qty_ticks) {
                out.exchange = {{}, PrivateRestError::MalformedResponse};
                return out;
            }

            AuditRecord terminal{};
            terminal.timestamp_ms = now_ms;
            terminal.event_type = AuditEventType::OrderCancelled;
            terminal.mode = ExecutionMode::Live;
            terminal.symbol_id = expected.symbol_id;
            terminal.set_client_order_id(coid);
            terminal.exchange_order_id = identity.exchange_order_id;
            terminal.price_ticks = expected.intended_price_ticks;
            terminal.qty_ticks = expected.intended_qty_ticks;
            terminal.resulting_state = observation.confirmed_state;
            terminal.filled_qty_ticks = observation.filled_qty_ticks;
            terminal.avg_fill_price_ticks = observation.avg_fill_price_ticks;
            terminal.side = expected.side;
            out.terminal = sink.append_durable(terminal, now_ms);
            return out;
        } catch (...) {
            out.exchange = {out.prepared.acked() ? QueryResult{} : QueryResult::not_sent(), PrivateRestError::Read};
            return out;
        }
    }

public:
    // What the latest submit_order() call was answered when that answer was not HTTP 200 (zeros otherwise: an accepted order, a transport failure,
    // a call refused before anything was sent). DISPLAY ONLY -- the call's return value does not depend on it, and nothing may decide on it
    // (SubmitErrorDetail): the Rejected classification below reads the captured body with leading_error_code(), not this field.
    // Read it on the thread that called submit_order(): it is not synchronised, like the rest of this client's per-call state.
    [[nodiscard]] SubmitErrorDetail last_submit_error() const noexcept { return last_submit_error_; }

    // SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md §2: signed, single attempt -- no internal retry
    // (the same "retry loop lives in the caller, not here" discipline query_order() already
    // follows; SubmitPort::call() is invoked exactly once per orchestrate_submit() attempt).
    // Structurally mirrors query_order() (same clock-freshness gate, same
    // build_canonical_query/build_signed_query/copy_api_key sequence, same
    // detail::fetch_signed_body_coro reuse -- just http::verb::post instead of the default
    // GET) with the same `noexcept`+try/catch+entry-guard discipline query_order() already
    // established (required here for the identical reason: this method crosses
    // SubmitPort::SubmitFn's plain C-style function-pointer ABI, which has no exception-
    // propagation path -- an uncaught exception here would call std::terminate() on whichever
    // thread orchestrate_submit() runs on).
    //
    // price_ticks/quantity_ticks are formatted to decimal strings via the new
    // format_ticks_to_decimal() (binance_decimal.hpp) -- the reverse of the parsing this file
    // already does everywhere else.
    //
    // Any non-2xx HTTP status is NetworkError (routes into the orchestrator's existing Ambiguous handling; last_submit_error() keeps the status
    // and the exchange's code for display) EXCEPT HTTP 400 whose body starts with an error code on spec §4.4.1's closed allowlist
    // (is_pre_engine_rejection_code), which is a definite Rejected: the order was refused by input validation before it could exist, so the
    // orchestrator releases its in-flight slot. The reverse mistake -- an ambiguous answer taken for a Rejected -- is the one that risks a wrong
    // conclusion (a resting order left untracked), so the code is read strictly (leading_error_code) and anything not positively on the list,
    // including -2010 and -1021, stays Ambiguous: a misclassified Rejected only costs one GET /api/v3/order before query_order() resolves it.
    //
    // While the 429/418 freeze is on, the answer is NotSent: no byte of this order was written. It is the ONLY failure that says so -- the other
    // refusals before the write keep their NetworkError. The 429/418 answer to an order that WAS sent stays NetworkError (Ambiguous) as well: the
    // freeze it starts is about the next request, not evidence about this one.
    // No-cfg overload -- Batch H, H2 (see sync_clock()'s own overload comment above and
    // query_order()'s: submit_order_adapter() below is the intended real caller, and
    // SubmitPort::SubmitFn's fixed C-ABI signature has no PrivateRestConfig parameter
    // either).
    SubmitResponse submit_order(std::string_view client_order_id, std::uint32_t symbol_id,
                                 OrderSide side, OrderType type, std::int64_t price_ticks,
                                 std::int64_t qty_ticks,
                                 const SymbolRules& rules_snapshot) noexcept {
        return submit_order(client_order_id, symbol_id, side, type, price_ticks, qty_ticks,
                             rules_snapshot, default_cfg_);
    }

    SubmitResponse submit_order(std::string_view client_order_id, std::uint32_t symbol_id,
                                 OrderSide side, OrderType type, std::int64_t price_ticks,
                                 std::int64_t qty_ticks, const SymbolRules& rules_snapshot,
                                 const PrivateRestConfig& cfg) noexcept {
        last_submit_error_ = SubmitErrorDetail{};  // describes the latest call only
        // symbol_id is part of SubmitPort::SubmitFn's ABI (matches how the orchestrator's
        // OrchestratorContext/OrderRecord carry it), but the wire request is built from
        // rules_snapshot.symbol_name() exclusively (§5.3's "carry the snapshot, don't
        // re-derive" pattern) -- this parameter is genuinely unused by this implementation.
        (void)symbol_id;
        if (!creds_) return {SubmitOutcome::NetworkError, 0, -1};
        const auto permit = endpoint_permit(ResponseKind::SignedJson);
        if (!permit) return {SubmitOutcome::NetworkError, 0, -1};  // provably pre-send
        if (freeze_.frozen()) [[unlikely]] return {SubmitOutcome::NotSent, 0, -1};
        if (client_order_id.empty()) return {SubmitOutcome::NetworkError, 0, -1};
        if (rules_snapshot.symbol[0] == '\0') return {SubmitOutcome::NetworkError, 0, -1};
        if (price_ticks <= 0 || qty_ticks <= 0) return {SubmitOutcome::NetworkError, 0, -1};

        try {
            const auto clock_token = issue_clock_ready_token(clock_pub_, fetch_clock_pair());
            if (!clock_token) {
                return {SubmitOutcome::NetworkError, 0, -1};  // ClockNotFresh
            }

            char price_buf[32];
            std::size_t price_len = 0;
            if (!format_ticks_to_decimal(price_ticks, rules_snapshot.price_scale, price_buf,
                                          price_len)) {
                return {SubmitOutcome::NetworkError, 0, -1};
            }
            char qty_buf[32];
            std::size_t qty_len = 0;
            if (!format_ticks_to_decimal(qty_ticks, rules_snapshot.qty_scale, qty_buf, qty_len)) {
                return {SubmitOutcome::NetworkError, 0, -1};
            }
            char recv_window_buf[24];
            const int n = std::snprintf(recv_window_buf, sizeof(recv_window_buf), "%lld",
                                         static_cast<long long>(cfg.recv_window_ms));
            if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(recv_window_buf)) {
                return {SubmitOutcome::NetworkError, 0, -1};
            }

            const std::pair<std::string_view, std::string_view> params[] = {
                {"symbol", rules_snapshot.symbol_name()},
                {"side", std::string_view(order_side_name(side))},
                {"type", "LIMIT"},
                {"timeInForce", order_time_in_force(type)},
                {"quantity", std::string_view(qty_buf, qty_len)},
                {"price", std::string_view(price_buf, price_len)},
                {"newClientOrderId", client_order_id},
                {"recvWindow", std::string_view(recv_window_buf, static_cast<std::size_t>(n))},
            };
            auto [qerr, unsigned_query] = build_canonical_query(params);
            if (qerr != QuerySigningError::Ok) return {SubmitOutcome::NetworkError, 0, -1};

            auto [serr, signed_query] = build_signed_query(*creds_, unsigned_query, *clock_token);
            if (serr != QuerySigningError::Ok) return {SubmitOutcome::NetworkError, 0, -1};

            std::array<char, kApiKeyLen> key_buf{};
            std::size_t key_len = 0;
            if (!creds_->copy_api_key(key_buf, key_len) || key_len == 0) {
                return {SubmitOutcome::NetworkError, 0, -1};
            }

            const std::string target = "/api/v3/order?" + std::string(signed_query.wire_bytes());

            // POST /api/v3/order is counted by the caller, not here: the order orchestrator reserves weight,
            // raw request and ORDERS under the Strategy lane at Gate 12c before it calls the submit port
            // this method sits behind, and a second reservation would count the order twice.
            net::io_context ioc;
            std::variant<std::string, PrivateRestError> outcome = PrivateRestError::None;
            HttpFailureCapture failure;
            net::co_spawn(
                ioc,
                detail::fetch_signed_body_coro(*permit, RateLimitPermit::reserved_by_caller(), freeze_, target,
                                                std::string(key_buf.data(), key_len), cfg,
                                                test_seam_, http::verb::post, {}, &failure),
                [&outcome](std::exception_ptr eptr, std::variant<std::string, PrivateRestError> r) {
                    if (eptr) std::rethrow_exception(eptr);
                    outcome = std::move(r);
                });
            ioc.run();

            if (const auto* error = std::get_if<PrivateRestError>(&outcome)) {
                // The freeze arrived while this order was connecting; the coroutine refused it right before the write. Any other failure keeps
                // the meaning it had: the order may exist.
                if (*error == PrivateRestError::RateLimitFrozen) return {SubmitOutcome::NotSent, 0, -1};
                if (failure.http_status != 0) {
                    // Display only; the return value below is what it always was.
                    last_submit_error_.http_status = failure.http_status;
                    last_submit_error_.exchange_code =
                        sanitize_error(failure.http_status, std::string_view(failure.body, failure.body_len)).binance_code;
                    const std::string_view answer(failure.body, failure.body_len);
                    if (classify_submit_http_failure(failure.http_status, answer) == SubmitOutcome::Rejected) {
                        return {SubmitOutcome::Rejected, 0, leading_error_code(answer)};
                    }
                }
                return {SubmitOutcome::NetworkError, 0, -1};
            }

            return parse_submit_order_response(std::get<std::string>(outcome), client_order_id,
                                                rules_snapshot, side, type, price_ticks, qty_ticks);
        } catch (...) {
            return {SubmitOutcome::NetworkError, 0, -1};  // see the noexcept note above
        }
    }

    // --- D5 R3b-1: the reads of the offline operator tool (docs/OPERATOR_RESOLUTION_DESIGN.md 6) ---------------------------------------------
    // GET only, signed, and the answer comes back VERBATIM: the HTTP status and the body, whatever the status is (RawHttpAnswer). That is what
    // the tool's decision rests on -- a 400 with {"code":-2013} is its evidence that an order does not exist, which fetch_signed_body_coro()
    // (the trading path's, untouched) folds into HttpStatus and throws away. Everything else is as strict as the sibling methods: the endpoint
    // permit of the expected kind of answer (the host allowlist and the response caps), the clock gate (ClockNotFresh = nothing signed,
    // nothing sent), the local budget (explicit weights where PrivateRestEndpoint has no slot: the enum is the L4 spec's transcription and stays
    // closed), the per-stage timeouts of default_config(). Never throws. `out` is assigned only when the exchange answered
    // (PrivateRestError::None); any HTTP status is an answer, only the transport can fail.
    //
    // GET /api/v3/order?symbol=&origClientOrderId= (weight 4)
    PrivateRestError fetch_order_raw(std::string_view symbol, std::string_view client_order_id, RawHttpAnswer& out,
                                     RestReadDiagnostics* diagnostics = nullptr) noexcept {
        if (diagnostics) *diagnostics = {};
        if (!is_valid_exchange_info_symbol(symbol)) return PrivateRestError::InvalidConfig;
        if (client_order_id.empty() || client_order_id.size() > kClientOrderIdLen) return PrivateRestError::InvalidConfig;
        const std::pair<std::string_view, std::string_view> params[] = {
            {"origClientOrderId", client_order_id},
            {"symbol", symbol},
        };
        return signed_get_raw("/api/v3/order", ResponseKind::SignedJson, params,
                              RawGetBudget{true, PrivateRestEndpoint::GetOrder, 0}, out, diagnostics);
    }

    // GET /api/v3/allOrders?symbol=&startTime=&endTime=&limit= (weight 20): one page. `limit` is 1..1000 (Binance's maximum).
    PrivateRestError fetch_all_orders_raw(std::string_view symbol, std::int64_t start_ms, std::int64_t end_ms, std::size_t limit,
                                          RawHttpAnswer& out, RestReadDiagnostics* diagnostics = nullptr) noexcept {
        if (diagnostics) *diagnostics = {};
        if (!is_valid_exchange_info_symbol(symbol)) return PrivateRestError::InvalidConfig;
        if (start_ms <= 0 || end_ms < start_ms || limit == 0 || limit > 1000) return PrivateRestError::InvalidConfig;
        char start_buf[24];
        char end_buf[24];
        char limit_buf[8];
        const int ns = std::snprintf(start_buf, sizeof(start_buf), "%lld", static_cast<long long>(start_ms));
        const int ne = std::snprintf(end_buf, sizeof(end_buf), "%lld", static_cast<long long>(end_ms));
        const int nl = std::snprintf(limit_buf, sizeof(limit_buf), "%zu", limit);
        if (ns <= 0 || static_cast<std::size_t>(ns) >= sizeof(start_buf) || ne <= 0 || static_cast<std::size_t>(ne) >= sizeof(end_buf) ||
            nl <= 0 || static_cast<std::size_t>(nl) >= sizeof(limit_buf)) {
            return PrivateRestError::InvalidConfig;
        }
        const std::pair<std::string_view, std::string_view> params[] = {
            {"endTime", std::string_view(end_buf, static_cast<std::size_t>(ne))},
            {"limit", std::string_view(limit_buf, static_cast<std::size_t>(nl))},
            {"startTime", std::string_view(start_buf, static_cast<std::size_t>(ns))},
            {"symbol", symbol},
        };
        return signed_get_raw("/api/v3/allOrders", ResponseKind::OrderList, params,
                              RawGetBudget{false, PrivateRestEndpoint::GetOrder, kAllOrdersCallWeight}, out, diagnostics);
    }

    // GET /api/v3/openOrders (weight 80: no symbol, every open order of the account)
    PrivateRestError fetch_open_orders_raw(RawHttpAnswer& out, RestReadDiagnostics* diagnostics = nullptr) noexcept {
        if (diagnostics) *diagnostics = {};
        return signed_get_raw("/api/v3/openOrders", ResponseKind::OrderList, {},
                              RawGetBudget{false, PrivateRestEndpoint::GetOrder, kOpenOrdersAllSymbolsCallWeight}, out,
                              diagnostics);
    }

    // GET /api/v3/account?omitZeroBalances=true (weight 20): for the account's uid and permissions and for the summary the operator is shown.
    PrivateRestError fetch_account_raw(RawHttpAnswer& out, RestReadDiagnostics* diagnostics = nullptr) noexcept {
        if (diagnostics) *diagnostics = {};
        const std::pair<std::string_view, std::string_view> params[] = {{"omitZeroBalances", "true"}};
        return signed_get_raw("/api/v3/account", ResponseKind::SignedJson, params,
                              RawGetBudget{true, PrivateRestEndpoint::GetAccount, 0}, out, diagnostics);
    }

    const ClockOffsetPublisher& clock_publisher() const noexcept { return clock_pub_; }

private:
    // Audit P2-001 / P1-001 (SAFE-01): the bound environment's transport policy decides which host
    // this client may resolve and connect to at all. Called at the top of every network method,
    // before anything is signed, resolved or connected, and the permit it returns is what the
    // coroutines in namespace detail connect with -- they take no separate host -- so a new request
    // method that skipped the check would not compile. A refusal is a configuration error, not a
    // transport failure. The check is on the logical host (binding_.base_host()), never on a test
    // seam's connect target: the seam only redirects the TCP connection of the test fixtures, while
    // TLS still verifies the certificate against the logical host.
    //
    // SAFE-01 slice 5 (FI-037): the permit also carries the most the answer may be allowed to read, by the
    // kind of answer the method expects (transport_policy.hpp::ResponseKind) -- the coroutines take their
    // parser limits from it and have no literal of their own.
    std::optional<EndpointPermit> endpoint_permit(ResponseKind kind) const noexcept {
        return issue_endpoint_permit(binding_.transport_policy(), binding_.base_host(), kind);
    }

    // SAFE-01 slice 4 (L4 §7.4): the local rate-limit budget for one request, as the RateLimitPermit the
    // network coroutines require. Read methods here charge the Reconciliation lane used for order polling,
    // account and exchange-info refreshes, and clock synchronization. Cancellation reserves the Emergency
    // lane separately. nullopt = the lane refused: the caller returns RateLimitExhausted/NotSent and
    // nothing has been resolved or connected. With no tracker wired in (this class's pre-H1 default)
    // the permit says so explicitly: Unaccounted. The tracker has no internal synchronization and is
    // owned by the hot/submit thread (see SpotRateLimitTracker): like query_order()/submit_order(), these
    // methods must be called on that thread when a tracker is supplied.
    std::optional<RateLimitPermit> reserve_budget(PrivateRestEndpoint ep) noexcept {
        if (!rate_limiter_) return no_tracker_permit();
        return rate_limiter_->reserve_weight_only(RateLimitLane::Reconciliation, ep, weight_table_);
    }
    std::optional<RateLimitPermit> reserve_budget_explicit(std::uint32_t weight) noexcept {
        if (!rate_limiter_) return no_tracker_permit();
        return rate_limiter_->reserve_weight_only_explicit(RateLimitLane::Reconciliation, weight);
    }
    // The one place a client without a tracker says so (test_rest_freeze_guard pins the call site).
    static RateLimitPermit no_tracker_permit() noexcept { return RateLimitPermit::unaccounted(); }

    // D5 R3b-1: how the budget of one raw read is charged -- the table weight of a PrivateRestEndpoint, or an explicit weight where the enum has
    // no slot (allOrders, openOrders without a symbol). Always the Reconciliation lane, like every non-order request.
    struct RawGetBudget {
        bool by_endpoint;
        PrivateRestEndpoint endpoint;
        std::uint32_t weight;
    };

    // D5 R3b-1: the one signed GET of the operator tool, in the order of every sibling method: entry guards, the endpoint permit of the kind of
    // answer expected, the clock gate, the local budget (after the clock gate: a stale clock must not burn budget), the signing, the network.
    // `business_params` are the request's own parameters; recvWindow (the client's default_config()) is added here, timestamp and signature by
    // build_signed_query(). Never throws: anything that escapes the network section is a Read failure.
    PrivateRestError signed_get_raw(std::string_view path, ResponseKind kind,
                                    std::span<const std::pair<std::string_view, std::string_view>> business_params,
                                    RawGetBudget budget_spec, RawHttpAnswer& out, RestReadDiagnostics* diagnostics) noexcept {
        if (!creds_) return PrivateRestError::SigningFailed;
        const auto permit = endpoint_permit(kind);
        if (!permit) return PrivateRestError::InvalidConfig;
        if (freeze_.frozen()) [[unlikely]] return PrivateRestError::RateLimitFrozen;
        try {
            const auto clock_token = issue_clock_ready_token(clock_pub_, fetch_clock_pair());
            if (!clock_token) return PrivateRestError::ClockNotFresh;

            const auto budget = budget_spec.by_endpoint ? reserve_budget(budget_spec.endpoint)
                                                        : reserve_budget_explicit(budget_spec.weight);
            if (!budget) return PrivateRestError::RateLimitExhausted;

            char recv_window_buf[24];
            const int n = std::snprintf(recv_window_buf, sizeof(recv_window_buf), "%lld",
                                        static_cast<long long>(default_cfg_.recv_window_ms));
            if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(recv_window_buf)) return PrivateRestError::InvalidConfig;

            std::array<std::pair<std::string_view, std::string_view>, 8> params{};
            if (business_params.size() + 1 > params.size()) return PrivateRestError::InvalidConfig;
            std::size_t count = 0;
            for (const auto& bp : business_params) params[count++] = bp;
            params[count++] = {"recvWindow", std::string_view(recv_window_buf, static_cast<std::size_t>(n))};
            auto [qerr, unsigned_query] = build_canonical_query(
                std::span<const std::pair<std::string_view, std::string_view>>(params.data(), count));
            if (qerr != QuerySigningError::Ok) return PrivateRestError::SigningFailed;

            auto [serr, signed_query] = build_signed_query(*creds_, unsigned_query, *clock_token);
            if (serr != QuerySigningError::Ok) return PrivateRestError::SigningFailed;

            std::array<char, kApiKeyLen> key_buf{};
            std::size_t key_len = 0;
            if (!creds_->copy_api_key(key_buf, key_len) || key_len == 0) return PrivateRestError::SigningFailed;

            std::string target(path);
            target += '?';
            target += std::string(signed_query.wire_bytes());

            net::io_context ioc;
            std::variant<RawHttpAnswer, PrivateRestError> outcome = PrivateRestError::None;
            net::co_spawn(
                ioc,
                detail::fetch_signed_raw_coro(*permit, *budget, freeze_, std::move(target), std::string(key_buf.data(), key_len),
                                              default_cfg_, test_seam_, diagnostics),
                [&outcome](std::exception_ptr eptr, std::variant<RawHttpAnswer, PrivateRestError> r) {
                    if (eptr) std::rethrow_exception(eptr);
                    outcome = std::move(r);
                });
            ioc.run();

            if (std::holds_alternative<PrivateRestError>(outcome)) return std::get<PrivateRestError>(outcome);
            out = std::move(std::get<RawHttpAnswer>(outcome));
            return PrivateRestError::None;
        } catch (...) {
            return PrivateRestError::Read;
        }
    }

    // Test-only (tests/binance_private_rest_test_hooks.hpp): publishes a snapshot that is fresh right
    // now, so a test can reach the code that sits behind the clock gate without a network round trip,
    // and installs the RestTestSeam that points the client at a loopback fixture.
    friend class BinancePrivateRestClientTestHooks;

    EnvironmentBinding binding_;
    std::unique_ptr<BoundHmacCredentials> creds_;
    ClockOffsetPublisher clock_pub_;
    RestRateLimitFreeze& freeze_;
    SpotRateLimitTracker* rate_limiter_{nullptr};
    EndpointWeightTable weight_table_{};
    PrivateRestConfig default_cfg_{};
    // Empty in production: nothing but the friend hook above can fill it (rest_test_seam.hpp).
    RestTestSeam test_seam_{};
    SubmitErrorDetail last_submit_error_{};
    // The declared asset scope of fetch_account() (empty = none declared) and what the last accepted answer held.
    AccountAssetScope account_scope_{};
    AccountParseReport last_account_report_{};
};

// Bridges BinancePrivateRestClient::query_order() to QueryPort::QueryFn's plain
// function-pointer ABI (order_tracker.hpp) -- the production wiring: `QueryPort{
// &query_order_adapter, &client}`. Lives here, not in order_tracker.hpp, so that L1 file
// (explicitly no network dependency, per its own header comment) never has to #include
// Boost/Beast/OpenSSL/simdjson.
inline QueryResult query_order_adapter(const OrderExpectation& expected, void* user_data) noexcept {
    if (!user_data) return QueryResult::not_sent();  // nothing wired, nothing sent (R-10)
    return static_cast<BinancePrivateRestClient*>(user_data)->query_order(expected);
}

// Bridges BinancePrivateRestClient::submit_order() to SubmitPort::SubmitFn's plain
// function-pointer ABI (live_submit_orchestrator.hpp). This adapter alone only fills
// SubmitPort::fn with no Gate 1 version-fencing (SubmitPort::current_rules_version_fn stays
// null, which fails closed by construction -- see that struct's own comment). Production
// wiring that also needs SymbolRegistry-backed Gate 1 fencing uses the composite adapters in
// binance_submit_adapter.hpp (make_binance_submit_port()/composite_submit_order_adapter()/
// composite_current_rules_version_adapter()) instead of this one -- deliberately not
// included from this file (see that header's own comment on why: symbol_registry.hpp pulls
// in the whole durable_control_plane.hpp persistence chain, which this file stays free of).
// Mirrors query_order_adapter() exactly, including the null-guard discipline -- `client_order_id`
// guarded separately from `user_data` since orchestrate_submit() always passes a real,
// internally-generated, non-null C string, but a defensive check here costs nothing and
// matches this codebase's established "don't trust a C-ABI caller" posture at every other
// adapter boundary.
inline SubmitResponse submit_order_adapter(const char* client_order_id, std::uint32_t symbol_id,
                                            OrderSide side, OrderType type,
                                            std::int64_t price_ticks, std::int64_t qty_ticks,
                                            const SymbolRules& rules_snapshot,
                                            void* user_data) noexcept {
    if (!user_data || !client_order_id) return {SubmitOutcome::NetworkError, 0, -1};
    return static_cast<BinancePrivateRestClient*>(user_data)
        ->submit_order(client_order_id, symbol_id, side, type, price_ticks, qty_ticks,
                        rules_snapshot);
}

}  // namespace hy
