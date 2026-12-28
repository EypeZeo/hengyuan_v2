// SPDX-License-Identifier: proprietary
// owner_freeze_clear.hpp -- ends a PERMANENT 429/418 freeze of an order store on the Owner's signature, offline (docs/BINANCE_PRIVATE_REST_L4_SPEC.md
// 7.3.1, FreezeClear{OperatorAuthorized}). The commands are in src/hy_freeze_clear.cpp.
//
// HOW IT WORKS. make_request() describes the freeze that is in the store's control-plane log, in plain text. The Owner reads that text and signs exactly
// those bytes with a P-256 key that is enrolled for this one purpose (its own file and format tag: a cancel, reset or scope key is not taken).
// apply_request() checks text and signature against the store as it is then, and appends one FreezeClear.
//
// WHAT A SIGNATURE IS GOOD FOR. One freeze, of one store, once, for an hour. The text names the environment, account and store uuid, the key id, the freeze
// epoch, and the last record of the log by number and MAC. The clear is itself a record, so after it (or after anything else is written) the signature
// fits nothing any more.
//
// WHAT ENDS. The whole episode, also a wait with an end that an earlier or later answer added to it. The text shows both.
//
// WHAT IT DOES NOT KNOW. Whether the exchange lifted the ban. No request is sent and the exchange is not asked: the text says so, and signing it is the
// Owner's word for it. If the ban is still there, the next process is answered 418 again and freezes again.
//
// WHERE THE SPEC IS NOT MET. L4 10 and docs/SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md want a published exchange clock for OperatorAuthorized
// (ServerCorrectedUtc). An offline command has none and does not pretend to: the record is written as UnknownBootstrap, and the hour of validity is
// counted on the local clock, which whoever runs the command controls. What keeps an old signature from being used is the log position, not the time.
// The record has no field for the signature either, so a later reader of the log can tell that the store's keys wrote the clear, not that the Owner
// signed it. Keep the request and the signature file.
//
// ONE WRITER. FreezeClearStore holds the audit log's lock and the control-plane log's lock, taken in that order and never waited for, as the harness does:
// neither can run while the other has the store.
//
// Governance: L4, no network, no exchange credential.

#pragma once

#include <hengyuan/durable_rate_freeze.hpp>
#include <hengyuan/freeze_clear_rules.hpp>
#include <hengyuan/operator_reset.hpp>
#include <hengyuan/owner_p256_signature.hpp>
#include <hengyuan/spot_owner_key_store.hpp>
#include <hengyuan/store_control_log.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace hy::freeze_clear {

inline constexpr std::string_view kEnrollmentFormatTag = "HYFRZPK1";
inline constexpr std::int64_t kRequestLifeMs = 3'600'000;
inline constexpr std::size_t kMaxRequestBytes = 4096;
inline constexpr std::int64_t kEarliestClockMs = 1'577'836'800'000;  // 2020-01-01 UTC
inline constexpr std::int64_t kLatestClockMs = 4'102'444'800'000;    // 2100-01-01 UTC

inline std::string enrollment_path(const std::string& audit_log_path) { return audit_log_path + ".owner-freeze.pub"; }

inline ExportStatus enroll(const spot_owner_key_store::StoreFiles& files, StoreEnvironment environment, std::uint64_t owner_key_id,
                           const std::string& public_key_der_path) {
    return spot_owner_key_store::enroll(files, environment, owner_key_id, public_key_der_path, enrollment_path(files.log), kEnrollmentFormatTag);
}

enum class Status : std::uint8_t {
    Done = 0,
    StoreNotOpened = 1,
    ControlLogNotOpened = 2,
    NoOwnerKey = 3,
    BadClock = 4,            // the local clock is not a plausible time
    NoFreeze = 5,
    SeveralEpochs = 6,       // more than one uncleared freeze: nothing in this code base ends that
    NotPermanent = 7,
    NoNonce = 8,
    NotARequest = 9,         // not, byte for byte, a text make_request() writes
    OtherStore = 10,
    OtherOwnerKey = 11,
    BadSignature = 12,
    OtherFreeze = 13,        // names another epoch than the active one
    LogChanged = 14,         // something was written to the control-plane log since the request was made
    Expired = 15,
    FromTheFuture = 16,      // the local clock is behind the time of the request
    NotWritten = 17,         // the log refused the record; nothing was written
    OutcomeUnknown = 18,     // the log did not acknowledge it: whether it is there is known only after the next open
    NotUnderstood = 19,      // the record of the freeze breaks its contract
};

constexpr const char* status_text(Status s) noexcept {
    switch (s) {
        case Status::Done: return "done";
        case Status::StoreNotOpened: return "the order store could not be opened: wrong files, key id or environment, or another process is using it";
        case Status::ControlLogNotOpened: return "the control-plane log of the store could not be opened";
        case Status::NoOwnerKey: return "no owner key for clearing a freeze is enrolled for this store";
        case Status::BadClock: return "this machine's clock is not set to a plausible time";
        case Status::NoFreeze: return "the store has no freeze to clear";
        case Status::SeveralEpochs: return "the log holds more than one uncleared freeze, and no clear can end those";
        case Status::NotPermanent: return "the freeze is not permanent: it ends by itself, and an operator cannot end it earlier";
        case Status::NoNonce: return "no random number could be drawn";
        case Status::NotARequest: return "the request file is not one this tool wrote, or it was changed";
        case Status::OtherStore: return "the request was made for another store, account or environment";
        case Status::OtherOwnerKey: return "the request names another owner key than the one enrolled for this store";
        case Status::BadSignature: return "the signature is not the enrolled owner key's signature of this request";
        case Status::OtherFreeze: return "the request names another freeze than the one that is in force";
        case Status::LogChanged: return "the control-plane log changed after the request was made";
        case Status::Expired: return "the request is older than one hour";
        case Status::FromTheFuture: return "the request is later than this machine's clock";
        case Status::NotWritten: return "the control-plane log refused the record";
        case Status::OutcomeUnknown: return "the control-plane log did not acknowledge the record";
        case Status::NotUnderstood: return "the record of the freeze is not one this program understands, and no clear can end it";
    }
    return "?";
}

struct FreezeClearStore {
    spot_owner_key_store::OpenStore order;  // first: its key ring outlives the control-plane log
    StoreControlLog control;
    std::optional<spot_owner_key_store::EnrollmentRecord> owner;
};

// Opens both logs (and holds their locks) and reads the enrolled key. `store` is usable only when this answers Done.
inline Status open(const spot_owner_key_store::StoreFiles& files, StoreEnvironment environment, FreezeClearStore& store) {
    store.order = spot_owner_key_store::open_existing_store(files, environment);
    if (!store.order.sink) return Status::StoreNotOpened;
    store.control = open_store_control_log(files.log, *store.order.keys, files.audit_key_id);
    if (!store.control.sink) return Status::ControlLogNotOpened;
    store.owner = spot_owner_key_store::read_enrollment(enrollment_path(files.log), kEnrollmentFormatTag, *store.order.sink);
    return store.owner ? Status::Done : Status::NoOwnerKey;
}

struct Request {
    OperatorResetScope store{};
    std::uint64_t owner_key_id{0};
    std::uint32_t freeze_epoch{0};
    std::int64_t frozen_at_exchange_ms{0};  // the latest answer that is part of the freeze; 0 = recorded without exchange time
    std::int64_t timed_end_exchange_ms{0};  // the end another answer of the same freeze named; 0 = none
    std::int64_t timed_wait_ms{0};          // and the wait one was recorded with, without exchange time; 0 = none
    std::uint64_t tip_sequence{0};
    std::string tip_mac;  // lower-case hex
    std::uint64_t nonce{0};
    std::int64_t requested_at_local_ms{0};
    std::int64_t expires_at_local_ms{0};
};

inline std::string hex(std::span<const std::byte> bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string text;
    text.reserve(2 * bytes.size());
    for (const auto byte : bytes) {
        const auto value = std::to_integer<unsigned>(byte);
        text.push_back(digits[value >> 4]);
        text.push_back(digits[value & 15]);
    }
    return text;
}

// The exact bytes the Owner signs. The first line keeps them apart from every other payload an owner key signs.
inline std::string request_text(const Request& r) {
    std::string text = "HY-OWNER-FREEZE-CLEAR-v1\n"
                       "purpose=Let this order store send signed requests again after a permanent HTTP 418 freeze.\n"
                       "warning=This does not lift a ban, and nothing here can tell whether the exchange did. A request during a ban can make it longer.\n"
                       "statement=By signing, the Owner states that the ban was checked with the exchange and is over.\n";
    const auto line = [&text](std::string_view name, const std::string& value) { text.append(name).append("=").append(value).append("\n"); };
    line("environment", r.store.environment == StoreEnvironment::Production ? "PRODUCTION" : "TESTNET");
    line("account_uid", std::to_string(r.store.account_uid));
    line("store_uuid_lo", std::to_string(r.store.store_uuid_lo));
    line("store_uuid_hi", std::to_string(r.store.store_uuid_hi));
    line("owner_key_id", std::to_string(r.owner_key_id));
    line("freeze_epoch", std::to_string(r.freeze_epoch));
    line("freeze_cause", "HTTP 418 without a usable Retry-After, or a wait too long to be written down");
    line("frozen_at_exchange_ms", std::to_string(r.frozen_at_exchange_ms));
    line("frozen_at", r.frozen_at_exchange_ms > 0 ? exchange_time_text(r.frozen_at_exchange_ms) + " (exchange time)" : "unknown (recorded without exchange time)");
    line("timed_end_exchange_ms", std::to_string(r.timed_end_exchange_ms));
    line("timed_end", r.timed_end_exchange_ms > 0
                          ? exchange_time_text(r.timed_end_exchange_ms) + " (exchange time; another answer of this freeze named it, and the clear ends that wait too)"
                          : "none");
    line("timed_wait_ms", std::to_string(r.timed_wait_ms));
    line("control_log_last_record", std::to_string(r.tip_sequence));
    line("control_log_last_mac", r.tip_mac);
    line("nonce", std::to_string(r.nonce));
    line("requested_at_local_ms", std::to_string(r.requested_at_local_ms));
    line("requested_at", exchange_time_text(r.requested_at_local_ms) + " (this machine's clock)");
    line("expires_at_local_ms", std::to_string(r.expires_at_local_ms));
    line("expires_at", exchange_time_text(r.expires_at_local_ms) + " (this machine's clock)");
    return text;
}

// Only a text that request_text() writes for a request of make_request(): the fields are read, written again, and the result has to be the same bytes.
inline std::optional<Request> parse_request(std::string_view text) {
    if (text.size() > kMaxRequestBytes) return std::nullopt;
    const auto field = [text](std::string_view name) -> std::string_view {
        const std::string key = "\n" + std::string(name) + "=";
        const auto at = text.find(key);
        if (at == std::string_view::npos) return {};
        const auto rest = text.substr(at + key.size());
        return rest.substr(0, rest.find('\n'));
    };
    const auto number = [&field](std::string_view name, auto& value) {
        const auto digits = field(name);
        const auto end = digits.data() + digits.size();
        const auto read = std::from_chars(digits.data(), end, value);
        return !digits.empty() && read.ec == std::errc{} && read.ptr == end;
    };
    Request r{};
    r.store.environment = field("environment") == "PRODUCTION" ? StoreEnvironment::Production : StoreEnvironment::Testnet;
    r.tip_mac = field("control_log_last_mac");
    if (!number("account_uid", r.store.account_uid) || !number("store_uuid_lo", r.store.store_uuid_lo) ||
        !number("store_uuid_hi", r.store.store_uuid_hi) || !number("owner_key_id", r.owner_key_id) || !number("freeze_epoch", r.freeze_epoch) ||
        !number("frozen_at_exchange_ms", r.frozen_at_exchange_ms) || !number("timed_end_exchange_ms", r.timed_end_exchange_ms) ||
        !number("timed_wait_ms", r.timed_wait_ms) || !number("control_log_last_record", r.tip_sequence) || !number("nonce", r.nonce) ||
        !number("requested_at_local_ms", r.requested_at_local_ms) || !number("expires_at_local_ms", r.expires_at_local_ms)) {
        return std::nullopt;
    }
    if (r.nonce == 0 || r.requested_at_local_ms < kEarliestClockMs || r.requested_at_local_ms > kLatestClockMs ||
        r.expires_at_local_ms != r.requested_at_local_ms + kRequestLifeMs || request_text(r) != text) {
        return std::nullopt;
    }
    return r;
}

// What `store` allows right now. Done: there is one permanent freeze, and only that.
inline Status check_freeze(const FreezeClearStore& store) noexcept {
    const auto check = check_clearable(store.control.sink->active_freeze());
    if (check == FreezeClearCheck::NoFreeze) return Status::NoFreeze;
    if (check == FreezeClearCheck::SeveralEpochs) return Status::SeveralEpochs;
    if (check == FreezeClearCheck::NotUnderstood) return Status::NotUnderstood;
    if (check != FreezeClearCheck::Legal) return Status::NotPermanent;
    return store.control.sink->tip() ? Status::Done : Status::NotWritten;  // no tip: an earlier append on this very sink failed
}

inline OperatorResetScope scope_of(const FreezeClearStore& store) noexcept {
    return {store.owner->binding.environment, store.owner->binding.account_uid, store.owner->uuid_lo, store.owner->uuid_hi};
}

// Describes the freeze that `store` is in. Writes nothing.
inline Status make_request(const FreezeClearStore& store, std::int64_t local_now_ms, Request& out) {
    if (const Status freeze = check_freeze(store); freeze != Status::Done) return freeze;
    if (local_now_ms < kEarliestClockMs || local_now_ms > kLatestClockMs) return Status::BadClock;
    std::uint64_t nonce = 0;
    if (!detail::fill_random_bytes(std::as_writable_bytes(std::span(&nonce, 1))) || nonce == 0) return Status::NoNonce;
    const auto& frozen = store.control.sink->active_freeze().folded;
    const auto tip = *store.control.sink->tip();
    out = {scope_of(store), store.owner->key_id, frozen.freeze_epoch, frozen.recorded_utc_ms, frozen.deadline_utc_ms, frozen.conservative_wait_ms,
           tip.sequence, hex(tip.mac), nonce, local_now_ms, local_now_ms + kRequestLifeMs};
    return Status::Done;
}

// Checks the signed request against the store as it is now and appends the clear. Everything but Done and OutcomeUnknown leaves the log as it was.
// `sequence` is the record's number in the control-plane log, set only by Done.
inline Status apply_request(FreezeClearStore& store, std::span<const std::byte> request, std::span<const std::byte> signature,
                            std::int64_t local_now_ms, std::uint64_t& sequence) {
    const auto r = parse_request({reinterpret_cast<const char*>(request.data()), request.size()});
    if (!r) return Status::NotARequest;
    if (r->store != scope_of(store)) return Status::OtherStore;
    if (r->owner_key_id != store.owner->key_id) return Status::OtherOwnerKey;
    const auto key = owner_signature::decode_p256(spot_owner_key_store::unsigned_bytes(store.owner->der));
    if (!key || !owner_signature::verify_p256(*key, request, spot_owner_key_store::unsigned_bytes(signature))) return Status::BadSignature;

    if (const Status freeze = check_freeze(store); freeze != Status::Done) return freeze;
    auto& log = *store.control.sink;
    const auto& frozen = log.active_freeze().folded;
    const auto tip = *log.tip();
    if (r->freeze_epoch != frozen.freeze_epoch) return Status::OtherFreeze;
    if (r->tip_sequence != tip.sequence || r->tip_mac != hex(tip.mac)) return Status::LogChanged;
    if (r->frozen_at_exchange_ms != frozen.recorded_utc_ms || r->timed_end_exchange_ms != frozen.deadline_utc_ms ||
        r->timed_wait_ms != frozen.conservative_wait_ms) {
        return Status::NotARequest;  // it tells the Owner something else than the log does
    }
    if (local_now_ms < kEarliestClockMs || local_now_ms > kLatestClockMs) return Status::BadClock;
    if (local_now_ms < r->requested_at_local_ms) return Status::FromTheFuture;
    if (local_now_ms >= r->expires_at_local_ms) return Status::Expired;

    FreezeClearPayload clear{};
    clear.freeze_epoch = frozen.freeze_epoch;
    clear.clear_kind = FreezeClearKind::OperatorAuthorized;
    clear.bound_conservative_wait_ms = frozen.conservative_wait_ms;
    clear.bound_wait_generation = frozen.wait_generation;
    clear.store_uuid_lo = r->store.store_uuid_lo;
    clear.store_uuid_hi = r->store.store_uuid_hi;
    clear.bound_tip_seq = tip.sequence;
    std::memcpy(clear.bound_tip_mac, tip.mac.data(), tip.mac.size());
    clear.wall_utc_ms = local_now_ms;
    clear.expires_utc_ms = r->expires_at_local_ms;
    clear.nonce = r->nonce;
    const std::string who = "owner-key-" + std::to_string(r->owner_key_id);
    static_assert(sizeof("owner-key-18446744073709551615") <= sizeof(clear.operator_id));
    std::copy(who.begin(), who.end(), clear.operator_id);
    clear.kek_key_id = log.active_key_id();
    {
        const auto pin = store.order.keys->pin_key(clear.kek_key_id);
        if (!pin.handle) return Status::NotWritten;
        const auto mac = freeze_clear_mac(clear, pin.handle->key_bytes());
        std::memcpy(clear.mac, mac.bytes.data(), mac.bytes.size());
    }
    const auto result = log.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap);
    if (!result.acked()) return log.fenced() ? Status::OutcomeUnknown : Status::NotWritten;
    sequence = result.sequence;
    return Status::Done;
}

}  // namespace hy::freeze_clear
