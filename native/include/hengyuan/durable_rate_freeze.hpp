// SPDX-License-Identifier: proprietary
// durable_rate_freeze.hpp -- carries the process's 429/418 freeze (rest_rate_limit_freeze.hpp) across a restart: writes it to the store's control-plane
// log when it became longer or worse in kind, and puts it back before the next process signs anything (docs/BINANCE_PRIVATE_REST_L4_SPEC.md 7.3.1). THE RULE: the wait
// after a restart is never shorter than it was before it.
//
// ONE THREAD. Every method runs on the thread that owns the control-plane log. RestRateLimitFreeze::record() may run anywhere: persist() learns of it
// through observe(), an acquire load that pairs with the release of record(). There is no other shared state, and nothing is added to the send path.
// persist() is two loads and two compares when there is nothing new, so call it after every step that can send a signed request, and before the process ends.
//
// WHAT IS WRITTEN, for a freeze that is longer than what the log already covers, or of a worse kind (a 418 whose wait ends before that of an earlier 429
// lengthens nothing, and the record must still say 418). A kind raised without a longer wait has no release store to pair with: this or a later call sees it.
//   * no episode in the log: FreezeEpochWatermark{E+1}, and only once that is acknowledged RateLimitFreeze{epoch E};
//   * an episode is there and nothing cleared it (even if its time has passed): RateLimitFreeze with the same epoch, no watermark. The source is the worse
//     of the two, a recorded UTC deadline is never replaced by 0, and wait_generation goes up by one exactly when this frame carries a wait.
// The sink checks none of this (control_plane_log_sink.hpp, "MECHANICS ONLY"; its one exception is FreezeClear); the rules are kept here.
//
// TIME. The in-process freeze is an instant of the steady clock, which means nothing to another process.
//   * With a fresh exchange clock the frame holds an exchange-time deadline: the UPPER bound of the exchange's time now plus the rest of the wait.
//     restore() subtracts the LOWER bound of the exchange's time then. Both only lengthen the wait, together by two seconds plus twice the clock error.
//   * Without one (never synchronized, older than its time to live, or the wall clock jumped) no UTC is made up: the frame is UnknownBootstrap and holds a
//     duration, never less than the default wait. A record that says "for so long" cannot tell how much of it has passed, so restore() waits all of it,
//     writes FreezeWaitArm when it begins, and record_wait_served() writes FreezeWaitSatisfied when it is over. A later start does not wait it again. A
//     process that ends before that leaves only the Arm, which counts for nothing: the next one waits all of it (7.3.1 item 2).
//   * The local wall clock alone never becomes a deadline.
//
// WHAT ENDS AN EPISODE. One that holds no exchange-time deadline is closed with FreezeClear{ConservativeWaitCompleted} once its wait is satisfied. One
// that holds a deadline is closed with FreezeClear{ProbeVerified} by close_expired_deadline(), after the deadline has passed and any wait is satisfied:
// FreezeProbeAttempt, then GET /api/v3/time, then the clear with its answer. While that does not succeed the episode stays open, delays nothing any more
// (restore() sees from the exchange clock that the deadline has passed) and is probed again by a later start, at most kMaxFreezeProbeAttempts times.
// A permanent freeze stays permanent until the operator's offline tool ends it (owner_freeze_clear.hpp, src/hy_freeze_clear.cpp). After a clear the next
// freeze of that log gets a new epoch.
//
// IF THE LOG DOES NOT TAKE THE FRAME, this process holds the only copy of the freeze. persist() makes it permanent in memory and answers Failed once;
// failed() stays true. Ending the process would lose the freeze, so the caller should keep it until unrecorded_wait_over().
//
// Governance: L4, no network, no secret.

#pragma once

#include <hengyuan/binance_clock_sync.hpp>
#include <hengyuan/durable_control_plane.hpp>
#include <hengyuan/freeze_clear_rules.hpp>
#include <hengyuan/rest_rate_limit_freeze.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>

namespace hy {

enum class RateFreezeRestore : std::uint8_t {
    NoFreeze = 0,           // the log holds no freeze that was not cleared
    Served = 1,             // it holds one with nothing left to wait for: its deadline has passed, or its wait was served before
    Frozen = 2,             // the freeze object now holds the rest of the wait
    Permanent = 3,          // only an operator's clear could end it; the freeze object is permanent
    NeedsExchangeTime = 4,  // it ends at an exchange time and there is no fresh exchange clock. Synchronize the clock (an unsigned request) and call
                            // restore() again; until that has answered otherwise, nothing signed may be sent
    NotUnderstood = 5,      // the record breaks its contract; the freeze object is permanent. Do not start.
};

enum class RateFreezePersist : std::uint8_t { NothingNew = 0, Recorded = 1, Failed = 2 };

enum class RateFreezeWaitRecord : std::uint8_t {
    Nothing = 0,   // there was no wait to record, or it is not over
    Served = 1,    // FreezeWaitSatisfied is written; the exchange-time deadline of the episode stays
    Cleared = 2,   // FreezeWaitSatisfied and FreezeClear are written: the log holds no freeze any more
    Failed = 3,    // the log did not take it. The next start waits again.
};

// What GET /api/v3/time answered to a probe.
struct ServerTimeProbe {
    bool answered{false};      // server_time_ms is from a usable answer
    bool rate_limited{false};  // the request itself was answered HTTP 429 or 418
    std::int64_t server_time_ms{0};
};

enum class RateFreezeClose : std::uint8_t {
    Nothing = 0,      // no episode with a passed deadline that a probe could end
    Closed = 1,       // FreezeClear{ProbeVerified} is written
    NotDue = 2,       // the pause after the last probe is still running
    Exhausted = 3,    // the episode has had all its probes
    Unverified = 4,   // no usable answer
    RateLimited = 5,  // the probe was answered 429/418: the exchange is still refusing, send nothing signed
    NotOver = 6,      // the exchange's time is before the deadline after all: the freeze holds, send nothing signed
    Failed = 7,       // the log did not take a record
};

class DurableRateFreeze {
public:
    // `freeze` and `log` must outlive this object. Reads what the log recovered; restore() puts it into force.
    DurableRateFreeze(RestRateLimitFreeze& freeze, DurableControlPlaneSink& log) noexcept : freeze_(freeze), log_(log) { read_log(); }

    DurableRateFreeze(const DurableRateFreeze&) = delete;
    DurableRateFreeze& operator=(const DurableRateFreeze&) = delete;

    // Without an exchange clock: what can be decided before the first byte is sent.
    [[nodiscard]] RateFreezeRestore restore() noexcept { return restore(ClockOffsetPublisher{}); }

    [[nodiscard]] RateFreezeRestore restore(const ClockOffsetPublisher& clock) noexcept {
        if (!understood_ || (has_episode_ && known_.source == kFreezeSourcePermanent)) {
            hold_forever();
            return understood_ ? RateFreezeRestore::Permanent : RateFreezeRestore::NotUnderstood;
        }
        if (!has_episode_) return closed_here_ ? RateFreezeRestore::Served : RateFreezeRestore::NoFreeze;
        if (known_.conservative_wait_ms > 0 && !wait_begun_) {
            wait_begun_ = true;  // once per process: a second call must not start it again
            if (satisfied_) {
                // Served by an earlier process. If it ended between the two records, the clear is still to be written.
                if (close_waited_episode() == RateFreezeWaitRecord::Cleared) return RateFreezeRestore::Served;
            } else {
                arm_wait();  // before the hold below, so that the log's measurement is never longer than the wait
                hold_for(known_.conservative_wait_ms);
            }
        }
        if (known_.deadline_utc_ms > 0) {
            // The exchange time first, the steady clock after it (in hold_for): time that passes in between lengthens the wait.
            std::int64_t exchange_ms = 0;
            if (!exchange_time_lower_bound(clock, exchange_ms)) return RateFreezeRestore::NeedsExchangeTime;
            std::int64_t left_ms = 0;
            if (!checked_sub_i64(known_.deadline_utc_ms, exchange_ms, left_ms)) {
                hold_forever();
            } else if (left_ms > 0) {
                hold_for(left_ms);
            }
        }
        if (freeze_.permanent()) return RateFreezeRestore::Permanent;
        return freeze_.frozen() ? RateFreezeRestore::Frozen : RateFreezeRestore::Served;
    }

    // To be called once the freeze object has left the wait restore() put into it, before anything signed is sent. Writes that the conservative wait was
    // served, and ends the episode if nothing else holds it.
    RateFreezeWaitRecord record_wait_served() noexcept {
        if (!arm_written_ || freeze_.frozen()) return RateFreezeWaitRecord::Nothing;
        arm_written_ = false;
        FreezeWaitSatisfiedPayload wait{};
        wait.freeze_epoch = known_.freeze_epoch;
        wait.bound_conservative_wait_ms = known_.conservative_wait_ms;
        wait.wait_generation = known_.wait_generation;
        wait.arm_ordinal = 1;
        wait.arm_frame_seq = arm_sequence_;
        wait.elapsed_steady_ms_claimed = known_.conservative_wait_ms;
        if (!log_.append_freeze_wait_satisfied(wait, FrameTimeKind::UnknownBootstrap).acked()) return RateFreezeWaitRecord::Failed;
        satisfied_ = true;
        return close_waited_episode();
    }

    // Closes an episode whose exchange-time deadline has passed. To be called after restore() answered Served, before anything signed is sent. `probe` sends
    // GET /api/v3/time, which synchronizes `clock`, over TLS verified for `host`; it is called at most once, and only after the attempt is in the log.
    template <class Probe>
    RateFreezeClose close_expired_deadline(const ClockOffsetPublisher& clock, std::string_view host, Probe&& probe) noexcept {
        if (!understood_ || !has_episode_ || failed_ || freeze_.frozen() || known_.source == kFreezeSourcePermanent || known_.deadline_utc_ms <= 0 ||
            (known_.conservative_wait_ms > 0 && !satisfied_) || host.empty() || host.size() >= FreezeTimeProbeProof::kTlsVerifiedHostMax) {
            return RateFreezeClose::Nothing;
        }
        std::int64_t now_ms = 0;
        if (!exchange_time_lower_bound(clock, now_ms) || now_ms < known_.deadline_utc_ms) return RateFreezeClose::Nothing;
        if (probe_attempts_ >= kMaxFreezeProbeAttempts) return RateFreezeClose::Exhausted;
        if (now_ms < probe_not_before_utc_ms_) return RateFreezeClose::NotDue;

        FreezeProbeAttemptPayload attempt{};
        attempt.freeze_epoch = known_.freeze_epoch;
        attempt.attempt_ordinal = probe_attempts_ + 1;
        attempt.purpose = FreezeProbePurpose::DeadlineOrVerify;
        if (!checked_add_i64(now_ms, kFreezeProbeBackoffMs[probe_attempts_], attempt.not_before_utc_ms)) return RateFreezeClose::Nothing;
        // Acknowledged before the request goes out (L4 7.3.1): a process that dies in between has used the attempt.
        if (!log_.append_freeze_probe_attempt(attempt, FrameTimeKind::UnknownBootstrap).acked()) return RateFreezeClose::Failed;
        probe_attempts_ = attempt.attempt_ordinal;
        probe_not_before_utc_ms_ = attempt.not_before_utc_ms;

        const ServerTimeProbe answer = probe();
        if (answer.rate_limited) return RateFreezeClose::RateLimited;
        if (!answer.answered) return RateFreezeClose::Unverified;
        if (answer.server_time_ms < known_.deadline_utc_ms) return RateFreezeClose::NotOver;

        FreezeClearPayload clear{};
        clear.freeze_epoch = known_.freeze_epoch;
        clear.clear_kind = FreezeClearKind::ProbeVerified;
        clear.bound_conservative_wait_ms = known_.conservative_wait_ms;
        clear.bound_wait_generation = known_.wait_generation;
        FreezeTimeProbeProof& proof = clear.time_proof;
        proof.server_time_ms = answer.server_time_ms;
        proof.bound_deadline_utc_ms = known_.deadline_utc_ms;
        const ClockOffsetSnapshot snapshot = clock.load();
        proof.clock_snapshot_seq = snapshot.seq;
        proof.clock_offset_ms = snapshot.offset_ms;
        proof.request_nonce = static_cast<std::uint64_t>(RestRateLimitFreeze::Clock::now().time_since_epoch().count()) | 1u;  // unique, not secret
        std::copy(host.begin(), host.end(), proof.tls_verified_host);
        if (!log_.seal_freeze_time_proof(clear.freeze_epoch, proof) || !log_.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap).acked()) {
            return RateFreezeClose::Failed;
        }
        forget_episode();
        return RateFreezeClose::Closed;
    }

    // Writes the freeze if it became longer, or worse in kind, than what the log covers.
    RateFreezePersist persist(const ClockOffsetPublisher& clock) noexcept {
        const RestRateLimitFreeze::Observed seen = freeze_.observe();
        if (seen.until_ticks <= covered_until_ && seen.kind <= covered_kind_) [[likely]] return RateFreezePersist::NothingNew;

        const bool forever = seen.until_ticks == RestRateLimitFreeze::kPermanent;
        // The steady clock first, the exchange time after it: the deadline can only come out later.
        const std::int64_t now_ticks = RestRateLimitFreeze::Clock::now().time_since_epoch().count();
        if (!forever && seen.until_ticks <= now_ticks) {  // over before it could be written: a restart has nothing to wait for
            covered_until_ = std::max(covered_until_, seen.until_ticks);
            covered_kind_ = seen.kind;
            return RateFreezePersist::NothingNew;
        }

        RateLimitFreezePayload event{};
        FrameTimeKind time_kind = FrameTimeKind::UnknownBootstrap;
        describe(seen, forever ? 0 : milliseconds_left(seen.until_ticks - now_ticks), clock, event, time_kind);
        const bool acked = append(event, time_kind);
        if (event.conservative_wait_ms > 0) satisfied_ = false;  // a new wait generation: nothing of it has been served
        if (has_episode_) {
            fold_rate_limit_freeze(known_, event);
        } else {
            known_ = event;
            has_episode_ = true;
        }
        covered_kind_ = seen.kind;
        if (!acked) {
            failed_ = true;
            unrecorded_until_ = seen.until_ticks;
            hold_forever();
            return RateFreezePersist::Failed;
        }
        covered_until_ = std::max(covered_until_, seen.until_ticks);
        return RateFreezePersist::Recorded;
    }

    // An append was not acknowledged: the freeze is permanent in this process, and the log does not have all of it.
    [[nodiscard]] bool failed() const noexcept { return failed_; }
    // After a failure: the wait the log does not have is over, so ending the process no longer loses anything.
    [[nodiscard]] bool unrecorded_wait_over(RestRateLimitFreeze::TimePoint now = RestRateLimitFreeze::Clock::now()) const noexcept {
        return failed_ && now.time_since_epoch().count() >= unrecorded_until_;
    }

    // The episode as the log has it, folded over its frames, plus the frame that could not be written if failed(). For messages. All zero when there is none.
    [[nodiscard]] const RateLimitFreezePayload& known() const noexcept { return known_; }

    // known() without a wait that has been served: what a start still has to sit out.
    [[nodiscard]] RateLimitFreezePayload outstanding() const noexcept {
        RateLimitFreezePayload rest = known_;
        if (satisfied_) rest.conservative_wait_ms = 0;
        return rest;
    }

private:
    static constexpr std::int64_t kTicksPerMs = RestRateLimitFreeze::Clock::period::den / 1000;
    static_assert(RestRateLimitFreeze::Clock::period::num == 1 && RestRateLimitFreeze::Clock::period::den % 1000 == 0, "whole ticks per millisecond");
    // L4 7.3: a wait that is written without an exchange time is never shorter than the default one.
    static constexpr std::int64_t kShortestUnanchoredWaitMs = (kLongestIpBucketWindowSeconds + kMissingRetryAfterPadSeconds) * 1000;

    static std::int64_t milliseconds_left(std::int64_t ticks) noexcept { return ticks / kTicksPerMs + (ticks % kTicksPerMs != 0 ? 1 : 0); }

    // is_snapshot_fresh() lets the wall clock drift by up to kMaxClockDriftMs since the synchronization; the pessimistic time does not count that.
    static bool exchange_time_lower_bound(const ClockOffsetPublisher& clock, std::int64_t& out) noexcept {
        std::int64_t pessimistic = 0;
        return try_get_pessimistic_server_now_ms(clock, fetch_clock_pair(), pessimistic) && pessimistic > 0 &&
               checked_sub_i64(pessimistic, kMaxClockDriftMs, out);
    }

    void read_log() noexcept {
        std::uint8_t epochs = 0;
        bool permanent = false, has_watermark = false;
        std::uint32_t next_epoch = 0;
        EndpointWeightConfig weights{};
        RateLimitUsageSnapshotPayload usage{};
        GenerationBridgePayload bridge{};
        std::array<FreezeProbeAttemptPayload, 8> attempts{};
        std::size_t attempt_count = 0;
        FreezeClearPayload clear{};
        FreezeWaitSatisfiedPayload satisfied{};
        FreezeWaitArmPayload arm{};
        bool has_weights = false, has_usage = false, has_bridge = false, has_clear = false, has_satisfied = false, has_arm = false;
        const RecoveryScanStatus status = log_.recover_control_plane(
            known_, has_episode_, permanent, epochs, weights, has_weights, usage, has_usage, bridge, has_bridge, next_epoch, has_watermark, attempts,
            attempt_count, clear, has_clear, satisfied, has_satisfied, arm, has_arm);
        next_epoch_ = has_watermark ? next_epoch : 1;
        for (std::size_t i = 0; has_episode_ && i < attempt_count && i < attempts.size(); ++i) {
            if (attempts[i].freeze_epoch != known_.freeze_epoch) continue;
            probe_attempts_ = std::max(probe_attempts_, attempts[i].attempt_ordinal);
            probe_not_before_utc_ms_ = std::max(probe_not_before_utc_ms_, attempts[i].not_before_utc_ms);
        }
        satisfied_ = has_episode_ && has_satisfied && satisfied.freeze_epoch == known_.freeze_epoch && satisfied.wait_generation == known_.wait_generation &&
                     satisfied.bound_conservative_wait_ms == known_.conservative_wait_ms;
        understood_ = status == RecoveryScanStatus::Clean || status == RecoveryScanStatus::Recovered;
        if (!has_episode_) {
            known_ = RateLimitFreezePayload{};
            return;
        }
        if (permanent && known_.source <= kFreezeSourceUnnamed429) known_.source = kFreezeSourcePermanent;
        const bool names_a_wait = known_.source == kFreezeSourcePermanent || known_.deadline_utc_ms > 0 || known_.conservative_wait_ms > 0;
        understood_ = understood_ && known_.source <= kFreezeSourceUnnamed429 && known_.freeze_epoch != 0 && known_.deadline_utc_ms >= 0 &&
                      known_.conservative_wait_ms >= 0 && names_a_wait;
    }

    void arm_wait() noexcept {
        FreezeWaitArmPayload arm{};
        arm.freeze_epoch = known_.freeze_epoch;
        arm.bound_conservative_wait_ms = known_.conservative_wait_ms;
        arm.wait_generation = known_.wait_generation;
        arm.arm_ordinal = 1;
        const AuditAppendResult result = log_.append_freeze_wait_arm(arm, FrameTimeKind::UnknownBootstrap);
        arm_written_ = result.acked();  // not written: the wait is held all the same, and the next start holds it again
        arm_sequence_ = result.sequence;
    }

    // The wait of the episode is satisfied in the log. With no exchange-time deadline nothing else holds the episode.
    RateFreezeWaitRecord close_waited_episode() noexcept {
        if (known_.deadline_utc_ms != 0) return RateFreezeWaitRecord::Served;
        FreezeClearPayload clear{};
        clear.freeze_epoch = known_.freeze_epoch;
        clear.clear_kind = FreezeClearKind::ConservativeWaitCompleted;
        clear.bound_conservative_wait_ms = known_.conservative_wait_ms;
        clear.bound_wait_generation = known_.wait_generation;
        if (!log_.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap).acked()) return RateFreezeWaitRecord::Failed;
        forget_episode();
        return RateFreezeWaitRecord::Cleared;
    }

    // The log holds a FreezeClear for the episode now.
    void forget_episode() noexcept {
        known_ = RateLimitFreezePayload{};
        has_episode_ = false;
        satisfied_ = false;
        closed_here_ = true;
        probe_attempts_ = 0;
        probe_not_before_utc_ms_ = 0;
    }

    // The frame for this event (L4 7.3.1 item 1): the kind of freeze from the answer, then the time it can be given.
    void describe(const RestRateLimitFreeze::Observed& seen, std::int64_t left_ms, const ClockOffsetPublisher& clock, RateLimitFreezePayload& event,
                  FrameTimeKind& time_kind) const noexcept {
        const bool forever = seen.until_ticks == RestRateLimitFreeze::kPermanent;
        event.source = forever                                              ? kFreezeSourcePermanent
                       : seen.kind == RateLimitAnswerKind::Timed418        ? kFreezeSourceTimed418
                       : seen.kind == RateLimitAnswerKind::Timed429        ? kFreezeSourceTimed429
                                                                           : kFreezeSourceUnnamed429;
        event.deadline_utc_ms = known_.deadline_utc_ms;  // 0 without an episode; copied forward with one

        const ClockPairSample now = fetch_clock_pair();
        const auto exchange_now = issue_clock_ready_token(clock, now);
        const auto exchange_latest = approval_server_time_upper_bound(clock, now);
        if (exchange_now && exchange_now->server_ms() > 0 && exchange_latest) {
            time_kind = FrameTimeKind::ServerCorrectedUtc;
            event.recorded_utc_ms = exchange_now->server_ms();
            // A deadline that no int64 holds is no deadline: permanent (7.3, "unrepresentable").
            if (!forever && !checked_add_i64(*exchange_latest, left_ms, event.deadline_utc_ms)) event.source = kFreezeSourcePermanent;
        } else if (!forever) {
            event.conservative_wait_ms = std::max(left_ms, kShortestUnanchoredWaitMs);
        }
        if (has_episode_) event.source = worse_freeze_source(known_.source, event.source);
    }

    bool append(RateLimitFreezePayload& event, FrameTimeKind time_kind) noexcept {
        const std::uint32_t generation = has_episode_ ? known_.wait_generation : 0;
        if (event.conservative_wait_ms > 0) {
            if (generation == std::numeric_limits<std::uint32_t>::max()) return false;
            event.wait_generation = generation + 1;
        } else {
            event.wait_generation = generation;
        }
        if (has_episode_) {
            event.freeze_epoch = known_.freeze_epoch;
        } else {
            const std::uint32_t epoch = next_epoch_;
            if (epoch == 0 || epoch == std::numeric_limits<std::uint32_t>::max()) return false;  // 0 is never an epoch, and there must be a next one
            if (!log_.append_freeze_epoch_watermark(epoch + 1, time_kind).acked()) return false;
            event.freeze_epoch = epoch;
            next_epoch_ = epoch + 1;
        }
        return log_.append_rate_freeze(event, time_kind).acked();
    }

    void hold_for(std::int64_t ms) noexcept {
        const std::int64_t now = RestRateLimitFreeze::Clock::now().time_since_epoch().count();
        std::int64_t until = 0;
        if (ms > RestRateLimitFreeze::kPermanent / kTicksPerMs || !checked_add_i64(now, ms * kTicksPerMs, until)) {
            hold_forever();
            return;
        }
        freeze_.extend(RestRateLimitFreeze::TimePoint(RestRateLimitFreeze::Clock::duration(until)));
        covered_until_ = std::max(covered_until_, until);
    }

    void hold_forever() noexcept {
        freeze_.extend_forever();
        covered_until_ = RestRateLimitFreeze::kPermanent;
    }

    RestRateLimitFreeze& freeze_;
    DurableControlPlaneSink& log_;
    RateLimitFreezePayload known_{};
    bool has_episode_{false};
    bool understood_{false};
    bool wait_begun_{false};
    bool failed_{false};
    bool satisfied_{false};    // the log holds FreezeWaitSatisfied for the wait of known_
    bool arm_written_{false};  // this object wrote FreezeWaitArm and has not recorded the wait yet
    bool closed_here_{false};  // this object wrote the FreezeClear of the episode it read
    std::uint64_t arm_sequence_{0};
    std::uint32_t probe_attempts_{0};  // FreezeProbeAttempt records of the episode
    std::int64_t probe_not_before_utc_ms_{0};
    std::uint32_t next_epoch_{1};
    std::int64_t covered_until_{RestRateLimitFreeze::kNeverFrozen};     // the freeze up to this instant is in the log
    std::int64_t unrecorded_until_{RestRateLimitFreeze::kNeverFrozen};  // meaningful only when failed_
    RateLimitAnswerKind covered_kind_{RateLimitAnswerKind::None};        // the worst kind of answer the log has been told of
};

// "2026-12-27 10:00:05 UTC" for an operator, rounded up to a whole second.
inline std::string exchange_time_text(std::int64_t utc_ms) {
    constexpr std::int64_t kLastPrintableMs = 253'402'300'799'000;  // 9999-12-31 23:59:59
    if (utc_ms < 0 || utc_ms > kLastPrintableMs) return std::to_string(utc_ms) + " ms since 1970-01-01 UTC";
    const auto at = std::chrono::ceil<std::chrono::seconds>(std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::milliseconds(utc_ms)));
    const auto day = std::chrono::floor<std::chrono::days>(at);
    const std::chrono::year_month_day date(day);
    const std::chrono::hh_mm_ss time(at - day);
    char text[80]{};  // room for any int in every field, which is what GCC's -Wformat-truncation counts with
    std::snprintf(text, sizeof(text), "%04d-%02u-%02u %02d:%02d:%02d UTC", static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
                  static_cast<unsigned>(date.day()), static_cast<int>(time.hours().count()), static_cast<int>(time.minutes().count()),
                  static_cast<int>(time.seconds().count()));
    return text;
}

// When a freeze ends, in words that follow "no signed request is sent".
inline std::string rate_freeze_end_text(const RateLimitFreezePayload& freeze) {
    if (freeze.source == kFreezeSourcePermanent) return "until an operator clears the freeze with hy_freeze_clear (the exchange named no end)";
    std::string text;
    if (freeze.deadline_utc_ms > 0) text = "until " + exchange_time_text(freeze.deadline_utc_ms) + " (exchange time)";
    if (freeze.conservative_wait_ms > 0) {
        if (!text.empty()) text += ", and ";
        text += "for " + std::to_string(freeze.conservative_wait_ms / 1000 + (freeze.conservative_wait_ms % 1000 != 0 ? 1 : 0)) +
                " s of waiting in one run (recorded without exchange time)";
    }
    return text.empty() ? "until its end is known" : text;
}

// What a program says after close_expired_deadline(). Empty when there was nothing to close.
inline std::string_view freeze_close_text(RateFreezeClose result) noexcept {
    switch (result) {
        case RateFreezeClose::Nothing: break;
        case RateFreezeClose::Closed: return "Recorded in the control-plane log: the exchange's time is past the end of the freeze, and the freeze is closed.";
        case RateFreezeClose::NotDue: return "The passed freeze is still open in the control-plane log; the next probe of the exchange's time is not due yet.";
        case RateFreezeClose::Exhausted:
            return "ALERT: the passed freeze is still open in the control-plane log, and it has had all its probes of the exchange's time.";
        case RateFreezeClose::Unverified:
            return "The passed freeze is still open in the control-plane log: the probe of the exchange's time was not answered. A later start tries again.";
        case RateFreezeClose::RateLimited:
            return "ALERT: GET /api/v3/time was answered HTTP 429/418. The exchange is still refusing: no signed request is sent. Wait before the next start.";
        case RateFreezeClose::NotOver:
            return "ALERT: the exchange's time is before the end of the recorded freeze: it still holds, and no signed request is sent. Wait before the next start.";
        case RateFreezeClose::Failed: return "ALERT: the control-plane log did not take the record that the passed freeze is over; it stays open.";
    }
    return {};
}

// What a program says after record_wait_served(). Empty when there was nothing to record.
inline std::string_view wait_record_text(RateFreezeWaitRecord result) noexcept {
    switch (result) {
        case RateFreezeWaitRecord::Nothing: break;
        case RateFreezeWaitRecord::Served: return "Recorded in the control-plane log: the wait without exchange time was served. A later start does not repeat it.";
        case RateFreezeWaitRecord::Cleared: return "Recorded in the control-plane log: the wait was served, and the freeze is closed.";
        case RateFreezeWaitRecord::Failed: return "ALERT: the control-plane log did not take the record that the wait was served; the next start waits again.";
    }
    return {};
}

// What a program says before it signs anything, when restore() found a freeze that still holds (every state but NoFreeze and Served).
inline std::string recorded_freeze_text(RateFreezeRestore state, const RateLimitFreezePayload& freeze) {
    return "FROZEN: the control-plane log records an HTTP 429/418 freeze (epoch " + std::to_string(freeze.freeze_epoch) + "). No signed request is sent " +
           (state == RateFreezeRestore::NotUnderstood ? "because this program does not understand the record" : rate_freeze_end_text(freeze)) + ".";
}

// What it says when persist() found a new one, whatever became of the record.
inline std::string met_freeze_text(const RateLimitFreezePayload& freeze) {
    return "ALERT: the exchange answered HTTP 429/418. No order, cancel or signed query is sent " + rate_freeze_end_text(freeze) + ".";
}

// And, after that line, when persist() answered Failed.
inline constexpr std::string_view kFreezeNotRecordedText =
    "ALERT: the control-plane log did not take the record of that freeze, so only this process knows it. It sends nothing signed any more. "
    "Do not start any program that signs for this account before the time above, and find out why the log cannot be written.";

}  // namespace hy
