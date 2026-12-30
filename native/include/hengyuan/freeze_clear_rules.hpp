// SPDX-License-Identifier: proprietary
// freeze_clear_rules.hpp -- which records end a 429/418 freeze, or a part of its wait (docs/BINANCE_PRIVATE_REST_L4_SPEC.md 7.3.1 and 10,
// append_freeze_wait_arm, append_freeze_wait_satisfied, append_freeze_clear).
//
// ONE RULE, TWO PLACES. ControlPlaneLogSink asks these functions before it writes one of the four records (FreezeProbeAttempt is the fourth), and again for every one it reads back, each
// time against the freeze and the log position of that moment. A record that fails is not evidence: it is not written, and in a log it changes nothing.
//
// A SERVED WAIT. A freeze recorded without exchange time holds a duration. FreezeWaitArm says its wait has begun, FreezeWaitSatisfied that the whole of it
// has passed since that Arm; both name the episode, the wait and the wait generation, and count for nothing else. A newer wait-bearing answer advances the
// generation, a new episode starts with no evidence, and two uncleared epochs take none. That the time really passed is NOT in these functions: the sink
// measures it on the steady clock from its own Arm (a record read back was measured by the process that wrote it).
//
// A PROBED DEADLINE. A freeze recorded with an exchange-time deadline ends when GET /api/v3/time shows that time. FreezeProbeAttempt is written before the
// request (numbered from 1 per episode, at most kMaxFreezeProbeAttempts, only once any conservative wait is satisfied); FreezeClear{ProbeVerified} carries
// what the request answered, sealed with the log's key. The seal says the record was not altered, not that the exchange sent that time.
//
// WHICH CLEARS ARE ACCEPTED. ProbeVerified: one freeze that is not permanent, holds a deadline, has a recorded attempt and a satisfied wait, and a proof
// for that very deadline whose server time has reached it. ConservativeWaitCompleted: one freeze that is not permanent, holds no exchange-time deadline, and whose wait is satisfied.
// OperatorAuthorized: only for one permanent freeze, and only from the place in the log it was made for:
//   * the freeze named is the one that is active, it is permanent (source exactly 2), and it is the only uncleared one. Two uncleared epochs share one
//     folded record, so no clear can name both; nothing here ends that state, nor a freeze whose record breaks its contract;
//   * bound_tip_seq and bound_tip_mac are the record directly before the clear. Any other record in between, or the same clear a second time, breaks this;
//   * bound_conservative_wait_ms and bound_wait_generation are the folded ones, bound_generation is 0 (this code base has no compaction, so no log
//     generation), and `mac` verifies under the key that signs the log record itself.
//
// STRICTER THAN THE SPEC, on purpose:
//   * an attempt is taken only for a freeze with a deadline: without one there is nothing a probe could show.
//   * the spec does not say that OperatorAuthorized is illegal for a freeze that is not permanent; formal/freeze_episode_recovery.tla only lets it end a
//     permanent one, and so does this rule. A timed freeze ends by itself.
//
// WEAKER THAN THE SPEC. The proof's host is only required to be a terminated, non-empty name (the log does not know the environment), and its server time is
// not recomputed from the clock offset (the record does not hold the local time). FreezeProbeCredit does not yet cover the process's other /time requests.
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
#include <limits>
#include <span>

namespace hy {

// FreezeProbeCredit (7.3.1): probes per episode, and how long to leave the exchange alone after the n-th.
inline constexpr std::uint32_t kMaxFreezeProbeAttempts = 8;
inline constexpr std::array<std::int64_t, kMaxFreezeProbeAttempts> kFreezeProbeBackoffMs{2000, 4000, 8000, 16000, 32000, 64000, 128000, 300000};

// The uncleared freeze of a control-plane log, folded over its frames (fold_rate_limit_freeze()). Filled frame by frame, in log order.
struct ActiveFreeze {
    RateLimitFreezePayload folded{};
    bool active{false};
    bool several_epochs{false};  // `folded` then aggregates more than one epoch

    // The wait evidence of this episode. A generation of 0 is no evidence: a frame with a wait has a generation of at least 1.
    std::uint64_t arm_sequence{0};          // the log sequence of the latest legal FreezeWaitArm
    std::uint32_t arm_ordinal{0};           // and its ordinal
    std::uint32_t armed_generation{0};      // and the wait generation it armed
    std::uint32_t satisfied_generation{0};  // of the latest legal FreezeWaitSatisfied
    std::int64_t satisfied_wait_ms{0};      // and the wait it was for

    std::uint32_t probe_attempts{0};          // legal FreezeProbeAttempt records of this episode
    std::int64_t probe_not_before_utc_ms{0};  // the latest of their not_before

    // The whole conservative wait of the freeze as it stands now has been served.
    [[nodiscard]] bool wait_satisfied() const noexcept {
        // The wait is compared as well: a longer one under the same generation has not been served.
        return active && !several_epochs && satisfied_generation != 0 && satisfied_generation == folded.wait_generation &&
               satisfied_wait_ms == folded.conservative_wait_ms;
    }

    void add(const RateLimitFreezePayload& frame) noexcept {
        if (!active) {
            *this = ActiveFreeze{};  // a new episode starts with no wait evidence
            folded = frame;
            active = true;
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
    NotWaited = 12,       // ConservativeWaitCompleted or ProbeVerified without a satisfied wait, for this generation
    NotProbed = 13,       // ProbeVerified without a recorded probe attempt
    NotPassed = 14,       // ProbeVerified whose proof is for another deadline, or shows a time before it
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

// Whether this freeze has a conservative wait that records can speak of, and these name it.
constexpr bool names_the_wait(const ActiveFreeze& freeze, std::uint32_t epoch, std::int64_t wait_ms, std::uint32_t generation) noexcept {
    const auto& folded = freeze.folded;
    return freeze.active && !freeze.several_epochs && folded.freeze_epoch != 0 && folded.source != kFreezeSourcePermanent &&
           folded.source <= kFreezeSourceUnnamed429 && folded.deadline_utc_ms >= 0 && folded.conservative_wait_ms > 0 && folded.wait_generation != 0 &&
           epoch == folded.freeze_epoch && wait_ms == folded.conservative_wait_ms && generation == folded.wait_generation;
}

constexpr bool check_wait_arm(const ActiveFreeze& freeze, const FreezeWaitArmPayload& arm) noexcept {
    return names_the_wait(freeze, arm.freeze_epoch, arm.bound_conservative_wait_ms, arm.wait_generation) && arm.arm_ordinal != 0;
}

constexpr bool check_wait_satisfied(const ActiveFreeze& freeze, const FreezeWaitSatisfiedPayload& wait) noexcept {
    return names_the_wait(freeze, wait.freeze_epoch, wait.bound_conservative_wait_ms, wait.wait_generation) &&
           freeze.armed_generation == wait.wait_generation && wait.arm_frame_seq == freeze.arm_sequence && wait.arm_ordinal == freeze.arm_ordinal &&
           wait.elapsed_steady_ms_claimed >= wait.bound_conservative_wait_ms;
}

// Whether this episode ends at an exchange time, so that a probe of that clock can be recorded for it and can end it.
constexpr bool has_probeable_deadline(const ActiveFreeze& freeze) noexcept {
    const auto& folded = freeze.folded;
    return freeze.active && !freeze.several_epochs && folded.freeze_epoch != 0 && folded.source != kFreezeSourcePermanent &&
           folded.source <= kFreezeSourceUnnamed429 && folded.deadline_utc_ms > 0 && folded.conservative_wait_ms >= 0;
}

constexpr bool check_probe_attempt(const ActiveFreeze& freeze, const FreezeProbeAttemptPayload& attempt) noexcept {
    return has_probeable_deadline(freeze) && (freeze.folded.conservative_wait_ms == 0 || freeze.wait_satisfied()) &&
           attempt.freeze_epoch == freeze.folded.freeze_epoch && !attempt.cleared && attempt.attempt_ordinal == freeze.probe_attempts + 1 &&
           attempt.attempt_ordinal <= kMaxFreezeProbeAttempts && attempt.not_before_utc_ms >= freeze.folded.deadline_utc_ms;
}

// HMAC-SHA256 over the canonical input of 7.3.1: the domain (with its NUL), the episode and every field of the proof but the MAC.
inline constexpr char kFreezeTimeProofMacDomain[] = "HY-FREEZE-TIME-PROOF-v1";

inline crypto::Sha256Digest freeze_time_proof_mac(std::uint32_t freeze_epoch, const FreezeTimeProbeProof& proof, std::span<const std::byte> key) noexcept {
    std::array<std::byte, sizeof(kFreezeTimeProofMacDomain) + 4 + 8 + 8 + 8 + 4 + 8 + FreezeTimeProbeProof::kTlsVerifiedHostMax> input{};
    std::memcpy(input.data(), kFreezeTimeProofMacDomain, sizeof(kFreezeTimeProofMacDomain));
    std::byte* p = input.data() + sizeof(kFreezeTimeProofMacDomain);
    detail::write_u32_le(p, freeze_epoch);
    detail::write_i64_le(p, proof.bound_deadline_utc_ms);
    detail::write_u64_le(p, proof.request_nonce);
    detail::write_i64_le(p, proof.server_time_ms);
    detail::write_u32_le(p, proof.clock_snapshot_seq);
    detail::write_i64_le(p, proof.clock_offset_ms);
    detail::write_bytes(p, proof.tls_verified_host, sizeof(proof.tls_verified_host));
    return crypto::hmac_sha256(key, input);
}

// The ProbeVerified part of check_freeze_clear(). `key` signs the log record that carries the clear.
inline FreezeClearCheck check_probe_clear(const ActiveFreeze& freeze, const FreezeClearPayload& clear, std::span<const std::byte> key) noexcept {
    if (!freeze.active) return FreezeClearCheck::NoFreeze;
    if (freeze.several_epochs) return FreezeClearCheck::SeveralEpochs;
    const auto& folded = freeze.folded;
    // A permanent freeze is the operator's; one without a deadline has nothing for a probe to show.
    if (folded.source == kFreezeSourcePermanent || folded.deadline_utc_ms == 0) return FreezeClearCheck::KindRefused;
    if (!has_probeable_deadline(freeze)) return FreezeClearCheck::NotUnderstood;
    if (clear.freeze_epoch != folded.freeze_epoch) return FreezeClearCheck::OtherEpoch;
    if (clear.bound_conservative_wait_ms != folded.conservative_wait_ms || clear.bound_wait_generation != folded.wait_generation) {
        return FreezeClearCheck::OtherWait;
    }
    if (clear.bound_generation != 0) return FreezeClearCheck::OtherGeneration;
    if (folded.conservative_wait_ms > 0 && !freeze.wait_satisfied()) return FreezeClearCheck::NotWaited;
    if (freeze.probe_attempts == 0) return FreezeClearCheck::NotProbed;
    const auto& proof = clear.time_proof;
    if (proof.bound_deadline_utc_ms != folded.deadline_utc_ms || proof.server_time_ms < folded.deadline_utc_ms) return FreezeClearCheck::NotPassed;
    if (proof.request_nonce == 0 || proof.tls_verified_host[0] == '\0' ||
        std::memchr(proof.tls_verified_host, '\0', sizeof(proof.tls_verified_host)) == nullptr ||
        !crypto::constant_time_equal(freeze_time_proof_mac(clear.freeze_epoch, proof, key), std::as_bytes(std::span(proof.time_response_mac)))) {
        return FreezeClearCheck::BadMac;
    }
    return FreezeClearCheck::Legal;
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
    if (clear.clear_kind == FreezeClearKind::ProbeVerified) return check_probe_clear(freeze, clear, key);
    if (clear.clear_kind == FreezeClearKind::ConservativeWaitCompleted) {
        if (!freeze.active) return FreezeClearCheck::NoFreeze;
        if (freeze.several_epochs) return FreezeClearCheck::SeveralEpochs;
        const auto& folded = freeze.folded;
        if (folded.freeze_epoch == 0 || folded.deadline_utc_ms < 0 || folded.conservative_wait_ms < 0 || folded.source > kFreezeSourceUnnamed429) {
            return FreezeClearCheck::NotUnderstood;
        }
        // A permanent freeze is the operator's, and an exchange-time deadline is judged against the exchange's clock, not against a wait.
        if (folded.source == kFreezeSourcePermanent || folded.deadline_utc_ms != 0) return FreezeClearCheck::KindRefused;
        if (clear.freeze_epoch != folded.freeze_epoch) return FreezeClearCheck::OtherEpoch;
        if (clear.bound_conservative_wait_ms != folded.conservative_wait_ms || clear.bound_wait_generation != folded.wait_generation) {
            return FreezeClearCheck::OtherWait;
        }
        if (clear.bound_generation != 0) return FreezeClearCheck::OtherGeneration;
        return folded.conservative_wait_ms > 0 && freeze.wait_satisfied() ? FreezeClearCheck::Legal : FreezeClearCheck::NotWaited;
    }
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
