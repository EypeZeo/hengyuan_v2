// SPDX-License-Identifier: proprietary
// freeze_clear_rules.hpp -- which FreezeClear record ends a 429/418 freeze (docs/BINANCE_PRIVATE_REST_L4_SPEC.md 7.3.1 and 10, append_freeze_clear).
//
// ONE RULE, TWO PLACES. ControlPlaneLogSink asks check_freeze_clear() before it writes a clear, and again for every clear it reads back, each time against
// the freeze and the log position of that moment. A clear that fails is not a clear: it is not written, and in a log it changes nothing.
//
// WHAT IS ACCEPTED. Only OperatorAuthorized, only for one permanent freeze, and only from the place in the log it was made for:
//   * the freeze named is the one that is active, it is permanent (source exactly 2), and it is the only uncleared one. Two uncleared epochs share one
//     folded record, so no clear can name both; nothing here ends that state, nor a freeze whose record breaks its contract;
//   * bound_tip_seq and bound_tip_mac are the record directly before the clear. Any other record in between, or the same clear a second time, breaks this;
//   * bound_conservative_wait_ms and bound_wait_generation are the folded ones, bound_generation is 0 (this code base has no compaction, so no log
//     generation), and `mac` verifies under the key that signs the log record itself.
//
// STRICTER THAN THE SPEC, on purpose:
//   * ProbeVerified and ConservativeWaitCompleted are legal in the spec for a freeze that is not permanent, on evidence (a probe proof, a wait the sink
//     measured). Nothing here can check that evidence and nothing writes those records, so they are refused for every freeze.
//   * the spec does not say that OperatorAuthorized is illegal for a freeze that is not permanent; formal/freeze_episode_recovery.tla only lets it end a
//     permanent one, and so does this rule. A timed freeze ends by itself.
//
// WHAT IS NOT CHECKED HERE. The Owner's signature: the record has no field for it, owner_freeze_clear.hpp checks it before the record is written, and
// whoever holds the store's keys can write a record that passes. The store uuid: the control-plane log does not know which store it belongs to (its keys
// and its tip do that). The times: `wall_utc_ms` and `expires_utc_ms` are only compared with each other. The clock: the spec wants a published exchange
// clock for this kind; see owner_freeze_clear.hpp. And nothing here knows whether the exchange lifted the ban.
//
// Governance: L2. Pure functions, no I/O.

#pragma once

#include <hengyuan/control_plane_frame_codec.hpp>
#include <hengyuan/durable_control_plane.hpp>
#include <hengyuan/sha256.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace hy {

// The uncleared freeze of a control-plane log, folded over its frames (fold_rate_limit_freeze()). Filled frame by frame, in log order.
struct ActiveFreeze {
    RateLimitFreezePayload folded{};
    bool active{false};
    bool several_epochs{false};  // `folded` then aggregates more than one epoch

    void add(const RateLimitFreezePayload& frame) noexcept {
        if (!active) {
            *this = {frame, true, false};
            return;
        }
        if (frame.freeze_epoch != folded.freeze_epoch) several_epochs = true;
        fold_rate_limit_freeze(folded, frame);
    }
    void end() noexcept { active = false; }
};

// The last record of a control-plane log. Meaningful only for a log that holds one.
struct ControlLogTip {
    std::uint64_t sequence{0};
    std::array<std::byte, kMacLen> mac{};
};

enum class FreezeClearCheck : std::uint8_t {
    Legal = 0,
    NoFreeze = 1,
    SeveralEpochs = 2,    // more than one uncleared epoch: no clear can end it
    OtherEpoch = 3,       // not the active freeze
    NotPermanent = 4,     // it ends by itself
    NotUnderstood = 5,    // no epoch, a negative time or a source outside the table: DurableRateFreeze does not start on it either
    KindRefused = 6,      // ProbeVerified or ConservativeWaitCompleted: the evidence cannot be checked here
    OtherWait = 7,        // the bound wait or wait generation is not the folded one
    OtherGeneration = 8,  // the bound log generation is not 0
    OtherTip = 9,         // made for another place in the log
    Incomplete = 10,      // no store uuid, nonce or operator, or an expiry that is not after the time of the clear
    BadMac = 11,
};

// Can this freeze be ended by an operator at all? The part of the rule that needs no clear.
constexpr FreezeClearCheck check_clearable(const ActiveFreeze& freeze) noexcept {
    if (!freeze.active) return FreezeClearCheck::NoFreeze;
    if (freeze.several_epochs) return FreezeClearCheck::SeveralEpochs;
    const auto& folded = freeze.folded;
    if (folded.freeze_epoch == 0 || folded.deadline_utc_ms < 0 || folded.conservative_wait_ms < 0 || folded.source > kFreezeSourceUnnamed429) {
        return FreezeClearCheck::NotUnderstood;
    }
    return folded.source == kFreezeSourcePermanent ? FreezeClearCheck::Legal : FreezeClearCheck::NotPermanent;
}

// HMAC-SHA256 over the wire form of the whole payload with `mac` zero, behind a domain string (with its NUL) that no log record starts with. The spec asks
// for a "KEK MAC" and names no canonical input; as elsewhere in this code base, KEK[kek_key_id] is the key ring's key with that id.
inline constexpr char kFreezeClearMacDomain[] = "HY-FREEZE-CLEAR-v1";

inline crypto::Sha256Digest freeze_clear_mac(FreezeClearPayload clear, std::span<const std::byte> key) noexcept {
    std::memset(clear.mac, 0, sizeof(clear.mac));
    std::array<std::byte, sizeof(kFreezeClearMacDomain) + kFreezeClearPayloadWireSize> input{};
    std::memcpy(input.data(), kFreezeClearMacDomain, sizeof(kFreezeClearMacDomain));
    encode_freeze_clear_payload(
        std::span<std::byte, kFreezeClearPayloadWireSize>(input.data() + sizeof(kFreezeClearMacDomain), kFreezeClearPayloadWireSize), clear);
    return crypto::hmac_sha256(key, input);
}

// `before` is the record directly before the clear; `key_id` and `key` sign the log record that carries it.
inline FreezeClearCheck check_freeze_clear(const ActiveFreeze& freeze, const FreezeClearPayload& clear, const ControlLogTip& before, std::uint32_t key_id,
                                           std::span<const std::byte> key) noexcept {
    if (const auto clearable = check_clearable(freeze); clearable != FreezeClearCheck::Legal) return clearable;
    if (clear.freeze_epoch != freeze.folded.freeze_epoch) return FreezeClearCheck::OtherEpoch;
    if (clear.clear_kind != FreezeClearKind::OperatorAuthorized) return FreezeClearCheck::KindRefused;
    if (clear.bound_conservative_wait_ms != freeze.folded.conservative_wait_ms || clear.bound_wait_generation != freeze.folded.wait_generation) {
        return FreezeClearCheck::OtherWait;
    }
    if (clear.bound_generation != 0) return FreezeClearCheck::OtherGeneration;
    if (clear.bound_tip_seq != before.sequence || std::memcmp(clear.bound_tip_mac, before.mac.data(), before.mac.size()) != 0) {
        return FreezeClearCheck::OtherTip;
    }
    if ((clear.store_uuid_lo | clear.store_uuid_hi) == 0 || clear.nonce == 0 || clear.operator_id[0] == '\0' || clear.wall_utc_ms <= 0 ||
        clear.expires_utc_ms <= clear.wall_utc_ms) {
        return FreezeClearCheck::Incomplete;
    }
    if (clear.kek_key_id != key_id || !crypto::constant_time_equal(freeze_clear_mac(clear, key), std::as_bytes(std::span(clear.mac)))) {
        return FreezeClearCheck::BadMac;
    }
    return FreezeClearCheck::Legal;
}

static_assert(sizeof(FreezeClearPayload{}.bound_tip_mac) == kMacLen);

}  // namespace hy
