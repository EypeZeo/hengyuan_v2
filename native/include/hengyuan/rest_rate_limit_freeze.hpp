// SPDX-License-Identifier: proprietary
// rest_rate_limit_freeze.hpp -- what the process does after HTTP 429/418 (docs/BINANCE_PRIVATE_REST_L4_SPEC.md 7.3): parse_retry_after(), the one
// parser of a Retry-After value, and RestRateLimitFreeze, the in-process state that stops every signed REST request until the wait is over.
//
// ONE INSTANCE PER PROCESS, INJECTED. The exchange counts 429/418 per IP, so every private REST client of a process must share one freeze object.
// There is no global: the object is created next to the rate-limit tracker and handed to the client, whose constructor takes it by reference without a
// default, and the two signed network coroutines (binance_private_rest.hpp) take it as well -- a client or a signed request path without a freeze does
// not compile. test_rest_freeze_guard.cpp pins the production places that create one.
//
// THE STATE A SEND LOOKS AT IS ONE WORD: the steady-clock instant (in clock ticks) until which nothing may be sent.
//   * record() only ever raises it (a compare-exchange "max"), so a freeze can be extended and never shortened, whatever the order in which several
//     threads record their answers. The largest value is reserved for "permanent": nothing in this process clears it.
//   * frozen() is one load, plus one clock read once a freeze was ever recorded. No lock, no allocation.
//
// MEMORY ORDERING. record() publishes with release, frozen() loads with acquire. The word is the whole message and it is monotonic, so its own
// coherence order is all the check needs; acquire/release costs nothing on x86 and also makes whatever the recording thread did before the
// record visible to the thread that sees the freeze. What no ordering can give: a request whose check ran before another thread recorded the freeze is
// already on its way. The check therefore sits directly in front of the write, with no suspension point in between, and such a request is classified by
// the answer it gets, like any other request that was sent.
//
// A second atomic, the kind of answer behind the freeze, is for the durable record only (observe()); no send path reads it. record() raises it before the
// release that raises the word, and observe() loads it after its acquire load of the word, so whoever sees an instant sees at least the kind recorded
// with it (or a worse one that arrived since).
//
// ACROSS A RESTART: this object is memory only. durable_rate_freeze.hpp writes what it holds to the store's control-plane log and puts it back through
// extend() / extend_forever(). A process without such a log forgets its freeze when it ends. No UTC deadline is made up here: the in-process wait uses the
// steady clock alone.
//
// Governance: L4, no network, no secret.

#pragma once

#include <hengyuan/spot_rate_limit_budget.hpp>  // the configured IP bucket windows
#include <hengyuan/spsc_ring.hpp>               // hy::kCacheLine

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <limits>
#include <string_view>
#include <system_error>

namespace hy {

// L4 7.3: a 429 that does not say how long to wait stops everything for the longest IP bucket this code base accounts for, plus a pad. Never 60 s.
inline constexpr std::int64_t kLongestIpBucketWindowSeconds =
    kRequestWeightWindowSeconds > kRawRequestsWindowSeconds ? kRequestWeightWindowSeconds : kRawRequestsWindowSeconds;
inline constexpr std::int64_t kMissingRetryAfterPadSeconds = 120;

constexpr bool is_rate_limit_status(unsigned http_status) noexcept { return http_status == 429 || http_status == 418; }

// The kind of answer behind a freeze, mildest first (the order in which L4 7.3.1 lets one episode's answers outrank each other). That a freeze has no end
// is not a kind: the instant says so.
enum class RateLimitAnswerKind : std::uint8_t {
    None = 0,
    Unnamed429 = 1,  // no usable Retry-After: the default wait
    Timed429 = 2,
    Timed418 = 3,    // and a 418 without a usable Retry-After, whose freeze is permanent
};

// L4 7.3, field for field.
struct RetryAfterResult {
    using TimePoint = std::chrono::steady_clock::time_point;

    bool present{false};              // the header existed and is a non-negative integer
    bool utc_representable{true};     // now_utc_ms + seconds * 1000 fits int64
    bool steady_representable{true};  // steady_now + seconds fits TimePoint
    bool representable() const noexcept { return utc_representable && steady_representable; }
    std::int64_t retry_after_seconds{0};  // 0 is a valid value ("now"), not "missing"
    std::int64_t deadline_utc_ms{0};      // absolute UTC; 0 when the caller has no trustworthy UTC (never derived from the local wall clock)
    TimePoint deadline_steady{};          // valid iff present && steady_representable; never persisted, never compared with UTC
};

// `header_value` is the value of one Retry-After header, empty when there is none. Only a plain run of digits is a value: a sign, a decimal point, an
// HTTP date or a list is malformed, which is the same as missing (present == false). A run of digits too long for int64 is present and unrepresentable.
// Nothing is clamped. `now_utc_ms` <= 0 means "no trustworthy UTC": deadline_utc_ms then stays 0.
inline RetryAfterResult parse_retry_after(unsigned http_status, std::string_view header_value, std::int64_t now_utc_ms,
                                          RetryAfterResult::TimePoint steady_now = std::chrono::steady_clock::now()) noexcept {
    using Clock = std::chrono::steady_clock;
    static_assert(Clock::period::num == 1, "whole ticks per second");
    constexpr std::int64_t kTicksPerSecond = Clock::period::den;
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();

    RetryAfterResult out{};
    if (!is_rate_limit_status(http_status) || header_value.empty()) return out;
    for (const char c : header_value) {
        if (c < '0' || c > '9') return out;
    }
    out.present = true;

    std::int64_t seconds = 0;
    if (std::from_chars(header_value.data(), header_value.data() + header_value.size(), seconds).ec != std::errc{}) {
        out.utc_representable = false;
        out.steady_representable = false;
        return out;
    }
    out.retry_after_seconds = seconds;

    const std::int64_t utc_base = now_utc_ms > 0 ? now_utc_ms : 0;
    if (seconds > kMax / 1000 || seconds * 1000 > kMax - utc_base) {
        out.utc_representable = false;
    } else if (now_utc_ms > 0) {
        out.deadline_utc_ms = now_utc_ms + seconds * 1000;
    }

    const std::int64_t now_ticks = steady_now.time_since_epoch().count();
    if (seconds > kMax / kTicksPerSecond || (now_ticks > 0 && seconds * kTicksPerSecond > kMax - now_ticks)) {
        out.steady_representable = false;
    } else {
        out.deadline_steady = RetryAfterResult::TimePoint(Clock::duration(now_ticks + seconds * kTicksPerSecond));
    }
    return out;
}

class alignas(kCacheLine) RestRateLimitFreeze {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    RestRateLimitFreeze() noexcept = default;
    RestRateLimitFreeze(const RestRateLimitFreeze&) = delete;  // a copy would be a second opinion about the same IP
    RestRateLimitFreeze& operator=(const RestRateLimitFreeze&) = delete;

    // May no signed request leave this process right now?
    [[nodiscard]] bool frozen() const noexcept {
        const std::int64_t until = until_ticks_.load(std::memory_order_acquire);
        if (until == kNeverFrozen) [[likely]] return false;
        return ticks(Clock::now()) < until;
    }
    [[nodiscard]] bool frozen(TimePoint now) const noexcept { return ticks(now) < until_ticks_.load(std::memory_order_acquire); }

    // A wait nobody can name (418 without a usable header, or a value no deadline can hold): it ends with the process.
    [[nodiscard]] bool permanent() const noexcept { return until_ticks_.load(std::memory_order_acquire) == kPermanent; }

    // One 429/418 answer, by the table of L4 7.3. Any other status is ignored. Safe to call from any thread.
    void record(unsigned http_status, const RetryAfterResult& retry_after, TimePoint now = Clock::now()) noexcept {
        if (!is_rate_limit_status(http_status)) return;
        if (retry_after.present) {
            raise_kind(http_status == 418 ? RateLimitAnswerKind::Timed418 : RateLimitAnswerKind::Timed429);
            extend_to(retry_after.representable() ? ticks(retry_after.deadline_steady) : kPermanent);
        } else if (http_status == 418) {
            raise_kind(RateLimitAnswerKind::Timed418);
            extend_to(kPermanent);
        } else {
            constexpr std::int64_t kWait = (kLongestIpBucketWindowSeconds + kMissingRetryAfterPadSeconds) * Clock::period::den;
            const std::int64_t now_ticks = ticks(now);
            raise_kind(RateLimitAnswerKind::Unnamed429);
            extend_to(now_ticks > kPermanent - kWait ? kPermanent : now_ticks + kWait);
        }
    }

    // --- for durable_rate_freeze.hpp: read the freeze out, put a recorded one back ---

    static constexpr std::int64_t kNeverFrozen = std::numeric_limits<std::int64_t>::min();
    static constexpr std::int64_t kPermanent = std::numeric_limits<std::int64_t>::max();

    struct Observed {
        std::int64_t until_ticks;  // steady-clock ticks of this process, kNeverFrozen or kPermanent
        RateLimitAnswerKind kind;
    };
    [[nodiscard]] Observed observe() const noexcept {
        const std::int64_t until = until_ticks_.load(std::memory_order_acquire);
        return {until, static_cast<RateLimitAnswerKind>(kind_.load(std::memory_order_relaxed))};
    }

    // Like record(), these only ever make the freeze longer.
    void extend(TimePoint until) noexcept { extend_to(ticks(until)); }
    void extend_forever() noexcept { extend_to(kPermanent); }

private:
    static std::int64_t ticks(TimePoint t) noexcept { return t.time_since_epoch().count(); }

    void raise_kind(RateLimitAnswerKind kind) noexcept {
        const auto wanted = static_cast<std::uint8_t>(kind);
        std::uint8_t current = kind_.load(std::memory_order_relaxed);
        while (current < wanted && !kind_.compare_exchange_weak(current, wanted, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    void extend_to(std::int64_t until) noexcept {
        std::int64_t current = until_ticks_.load(std::memory_order_relaxed);
        while (current < until &&
               !until_ticks_.compare_exchange_weak(current, until, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    static_assert(std::atomic<std::int64_t>::is_always_lock_free);
    static_assert(std::atomic<std::uint8_t>::is_always_lock_free);
    std::atomic<std::int64_t> until_ticks_{kNeverFrozen};
    std::atomic<std::uint8_t> kind_{static_cast<std::uint8_t>(RateLimitAnswerKind::None)};
};

}  // namespace hy
