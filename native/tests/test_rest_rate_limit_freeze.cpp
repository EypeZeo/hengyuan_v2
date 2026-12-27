// SPDX-License-Identifier: proprietary
// test_rest_rate_limit_freeze.cpp -- parse_retry_after() and RestRateLimitFreeze (docs/BINANCE_PRIVATE_REST_L4_SPEC.md 7.3; fault cases FI-012 and
// FI-013), without a network: the value table, the "extended, never shortened" rule, and the state shared between threads. What the private REST client
// does with it is tests/test_rest_rate_limit_freeze_wire.cpp.
//
// Labelled `concurrency`: the last three tests are the ones TSan and the ARM64 run are for.

#include <gtest/gtest.h>
#include <hengyuan/rest_rate_limit_freeze.hpp>

#include "test_helpers/alloc_probe.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using hy::parse_retry_after;
using hy::RestRateLimitFreeze;
using hy::RetryAfterResult;
using TimePoint = RetryAfterResult::TimePoint;
using std::chrono::seconds;

constexpr std::int64_t kUtcNow = 1'800'000'000'000;
constexpr std::int64_t kInt64Max = std::numeric_limits<std::int64_t>::max();

TimePoint at(std::int64_t s) { return TimePoint(seconds(s)); }

RetryAfterResult parsed(unsigned status, std::string_view value, TimePoint now) { return parse_retry_after(status, value, 0, now); }

// The freeze after one answer, seen from `now`: how long it lasts (-1 = not at all, -2 = for the life of the process).
std::int64_t frozen_seconds(unsigned status, std::string_view value) {
    RestRateLimitFreeze freeze;
    const TimePoint now = at(1000);
    freeze.record(status, parsed(status, value, now), now);
    if (freeze.permanent()) return -2;
    if (!freeze.frozen(now)) return -1;
    std::int64_t s = 0;
    while (freeze.frozen(now + seconds(s))) ++s;
    return s;
}

}  // namespace

// --- parse_retry_after ----------------------------------------------------------------------------------------------------------------------

TEST(ParseRetryAfter, AWholeNumberOfSecondsIsHonouredExactly) {
    for (const unsigned status : {429u, 418u}) {
        const RetryAfterResult r = parse_retry_after(status, "30", kUtcNow, at(7));
        EXPECT_TRUE(r.present) << status;
        EXPECT_TRUE(r.representable()) << status;
        EXPECT_EQ(r.retry_after_seconds, 30) << status;
        EXPECT_EQ(r.deadline_utc_ms, kUtcNow + 30'000) << status;
        EXPECT_EQ(r.deadline_steady, at(37)) << status;
    }
}

TEST(ParseRetryAfter, ZeroIsAGenuineNowAndNotAMissingHeader) {
    for (const std::string_view zero : {"0", "00"}) {
        const RetryAfterResult r = parse_retry_after(429, zero, kUtcNow, at(7));
        EXPECT_TRUE(r.present) << zero;
        EXPECT_TRUE(r.representable()) << zero;
        EXPECT_EQ(r.retry_after_seconds, 0) << zero;
        EXPECT_EQ(r.deadline_utc_ms, kUtcNow) << zero;
        EXPECT_EQ(r.deadline_steady, at(7)) << zero;
    }
}

TEST(ParseRetryAfter, ALongWaitIsNeverClamped) {
    // Three days (the longest ban Binance documents), a year, a century.
    for (const std::int64_t wait : {std::int64_t{259'200}, std::int64_t{31'536'000}, std::int64_t{3'153'600'000}}) {
        const RetryAfterResult r = parse_retry_after(418, std::to_string(wait), kUtcNow, at(7));
        EXPECT_TRUE(r.present) << wait;
        EXPECT_TRUE(r.representable()) << wait;
        EXPECT_EQ(r.retry_after_seconds, wait);
        EXPECT_EQ(r.deadline_utc_ms, kUtcNow + wait * 1000) << wait;
        EXPECT_EQ(r.deadline_steady, at(7 + wait)) << wait;
    }
}

TEST(ParseRetryAfter, ANegativeOrMalformedValueCountsAsMissing) {
    for (const std::string_view value : {"", "-1", "-0", "+5", "1.5", "1e3", "0x10", " 5", "5 ", "5,10", "abc", "5s", "Wed, 21 Oct 2026 07:28:00 GMT",
                                         "-99999999999999999999"}) {
        for (const unsigned status : {429u, 418u}) {
            const RetryAfterResult r = parse_retry_after(status, value, kUtcNow, at(7));
            EXPECT_FALSE(r.present) << status << " '" << value << "'";
            EXPECT_EQ(r.retry_after_seconds, 0) << value;
            EXPECT_EQ(r.deadline_utc_ms, 0) << value;
            EXPECT_EQ(r.deadline_steady, TimePoint{}) << value;
        }
    }
}

TEST(ParseRetryAfter, AValueNoClockCanHoldIsPresentButNotRepresentable) {
    // More digits than int64 holds; int64 itself; the first second whose milliseconds overflow; the first whose steady ticks overflow.
    const std::int64_t ticks_per_second = std::chrono::steady_clock::period::den;
    for (const std::string& value : {std::string("99999999999999999999"), std::to_string(kInt64Max), std::to_string(kInt64Max / 1000 + 1),
                                     std::to_string(kInt64Max / ticks_per_second + 1)}) {
        const RetryAfterResult r = parse_retry_after(429, value, kUtcNow, at(7));
        EXPECT_TRUE(r.present) << value << ": the exchange did say something, and it was not 'now'";
        EXPECT_FALSE(r.steady_representable) << value;
        EXPECT_FALSE(r.representable()) << value;
        EXPECT_EQ(r.deadline_steady, TimePoint{}) << value << ": no wrapped-around deadline";
    }
    // The largest wait the steady clock can hold, to the second, and one more.
    const std::int64_t most = kInt64Max / ticks_per_second - 7;
    EXPECT_TRUE(parse_retry_after(429, std::to_string(most), 0, at(7)).steady_representable);
    EXPECT_FALSE(parse_retry_after(429, std::to_string(most + 1), 0, at(7)).steady_representable);
    // The UTC half fails on its own when only the milliseconds do not fit.
    const RetryAfterResult utc = parse_retry_after(429, "1", kInt64Max - 999, at(7));
    EXPECT_FALSE(utc.utc_representable);
    EXPECT_TRUE(utc.steady_representable);
    EXPECT_FALSE(utc.representable());
    EXPECT_EQ(utc.deadline_utc_ms, 0);
}

TEST(ParseRetryAfter, NoTrustworthyUtcMeansNoUtcDeadline) {
    for (const std::int64_t no_utc : {std::int64_t{0}, std::int64_t{-1}, std::numeric_limits<std::int64_t>::min()}) {
        const RetryAfterResult r = parse_retry_after(429, "30", no_utc, at(7));
        EXPECT_TRUE(r.present);
        EXPECT_TRUE(r.representable()) << no_utc;
        EXPECT_EQ(r.deadline_utc_ms, 0) << "never made up from anything else";
        EXPECT_EQ(r.deadline_steady, at(37)) << "the in-process wait does not need UTC";
    }
}

TEST(ParseRetryAfter, OnlyTheTwoRateLimitStatusesHaveAWait) {
    for (const unsigned status : {0u, 200u, 400u, 403u, 417u, 419u, 428u, 430u, 503u}) {
        EXPECT_FALSE(parse_retry_after(status, "30", kUtcNow, at(7)).present) << status;
        EXPECT_FALSE(hy::is_rate_limit_status(status)) << status;
    }
    EXPECT_TRUE(hy::is_rate_limit_status(429));
    EXPECT_TRUE(hy::is_rate_limit_status(418));
}

// --- RestRateLimitFreeze: the table of L4 7.3 -------------------------------------------------------------------------------------------------

TEST(RestRateLimitFreeze, StartsOpen) {
    const RestRateLimitFreeze freeze;
    EXPECT_FALSE(freeze.frozen());
    EXPECT_FALSE(freeze.permanent());
    EXPECT_FALSE(freeze.frozen(TimePoint::min()));
    EXPECT_FALSE(freeze.frozen(TimePoint::max()));
}

TEST(RestRateLimitFreeze, FollowsTheTableForEveryKindOfAnswer) {
    // A 429 that names no wait costs the longest IP bucket this code base accounts for (5 minutes of raw requests) plus the pad -- not a minute.
    EXPECT_EQ(hy::kLongestIpBucketWindowSeconds, 300);
    EXPECT_EQ(hy::kMissingRetryAfterPadSeconds, 120);

    EXPECT_EQ(frozen_seconds(429, "30"), 30);
    EXPECT_EQ(frozen_seconds(418, "30"), 30) << "a ban that names its end ends then";
    EXPECT_EQ(frozen_seconds(429, "86400"), 86400) << "never clamped";
    EXPECT_EQ(frozen_seconds(429, "0"), -1) << "zero is 'now'";
    EXPECT_EQ(frozen_seconds(418, "0"), -1);
    for (const std::string_view missing : {"", "-5", "soon", "1.5", "Wed, 21 Oct 2026 07:28:00 GMT"}) {
        EXPECT_EQ(frozen_seconds(429, missing), 420) << "'" << missing << "'";
        EXPECT_EQ(frozen_seconds(418, missing), -2) << "'" << missing << "': a ban nobody named the end of ends with the process";
    }
    for (const std::string_view unrepresentable : {"99999999999999999999", "9223372036854775807"}) {
        EXPECT_EQ(frozen_seconds(429, unrepresentable), -2) << unrepresentable;
        EXPECT_EQ(frozen_seconds(418, unrepresentable), -2) << unrepresentable;
    }
    for (const unsigned other : {200u, 400u, 403u, 500u, 503u}) {
        EXPECT_EQ(frozen_seconds(other, "30"), -1) << other;
        EXPECT_EQ(frozen_seconds(other, ""), -1) << other;
    }
}

TEST(RestRateLimitFreeze, ADefaultWaitThatDoesNotFitTheClockIsPermanentAndNeverWrapsAround) {
    RestRateLimitFreeze freeze;
    freeze.record(429, RetryAfterResult{}, TimePoint::max() - seconds(1));
    EXPECT_TRUE(freeze.permanent());
}

TEST(RestRateLimitFreeze, EndsAtTheDeadlineToTheTick) {
    RestRateLimitFreeze freeze;
    const TimePoint now = at(1000);
    freeze.record(429, parsed(429, "30", now), now);
    const TimePoint end = now + seconds(30);
    EXPECT_TRUE(freeze.frozen(end - std::chrono::steady_clock::duration(1)));
    EXPECT_FALSE(freeze.frozen(end));
}

// --- a freeze can only be extended ------------------------------------------------------------------------------------------------------------

TEST(RestRateLimitFreeze, NoLaterAnswerShortensIt) {
    RestRateLimitFreeze freeze;
    const TimePoint now = at(1000);
    freeze.record(429, parsed(429, "3600", now), now);
    for (const std::string_view shorter : {"0", "1", "3599", ""}) {
        freeze.record(429, parsed(429, shorter, now), now);
        EXPECT_TRUE(freeze.frozen(now + seconds(3599))) << "'" << shorter << "'";
        EXPECT_FALSE(freeze.frozen(now + seconds(3600))) << "'" << shorter << "'";
    }
    // Longer ones extend it, and a later answer counts from its own time.
    freeze.record(429, parsed(429, "3601", now), now);
    EXPECT_TRUE(freeze.frozen(now + seconds(3600)));
    EXPECT_FALSE(freeze.frozen(now + seconds(3601)));
    freeze.record(429, parsed(429, "3600", now + seconds(100)), now + seconds(100));
    EXPECT_TRUE(freeze.frozen(now + seconds(3699)));
    EXPECT_FALSE(freeze.frozen(now + seconds(3700)));
}

TEST(RestRateLimitFreeze, NothingEndsAPermanentOne) {
    RestRateLimitFreeze freeze;
    const TimePoint now = at(1000);
    freeze.record(418, RetryAfterResult{}, now);
    ASSERT_TRUE(freeze.permanent());
    for (const unsigned status : {200u, 429u, 418u}) {
        for (const std::string_view value : {"0", "30", ""}) freeze.record(status, parsed(status, value, now), now);
    }
    EXPECT_TRUE(freeze.permanent());
    EXPECT_TRUE(freeze.frozen());
    EXPECT_TRUE(freeze.frozen(now + std::chrono::hours(24 * 365 * 100)));
}

TEST(RestRateLimitFreeze, UsesTheSteadyClockOfThisProcess) {
    RestRateLimitFreeze freeze;
    freeze.record(429, parse_retry_after(429, "3600", 0));
    EXPECT_TRUE(freeze.frozen());
    RestRateLimitFreeze over;
    const TimePoint past = std::chrono::steady_clock::now() - seconds(31);
    over.record(429, parsed(429, "30", past), past);
    EXPECT_FALSE(over.frozen()) << "it ran out a second ago";
}

TEST(RestRateLimitFreeze, NeitherTheCheckNorARecordAllocates) {
    RestRateLimitFreeze freeze;
    bool seen = false;
    const alloc_probe::Window window;
    seen = freeze.frozen();
    freeze.record(429, parse_retry_after(429, "3600", 0));
    seen = seen || !freeze.frozen();
    EXPECT_EQ(window.calls(), 0u);
    EXPECT_FALSE(seen);
}

// --- for the durable record --------------------------------------------------------------------------------------------------------------------

TEST(RestRateLimitFreeze, SaysWhichKindOfAnswerIsBehindIt) {
    using hy::RateLimitAnswerKind;
    const TimePoint now = at(1000);
    RestRateLimitFreeze freeze;
    EXPECT_EQ(freeze.observe().until_ticks, RestRateLimitFreeze::kNeverFrozen);
    EXPECT_EQ(freeze.observe().kind, RateLimitAnswerKind::None);
    freeze.record(429, RetryAfterResult{}, now);
    EXPECT_EQ(freeze.observe().kind, RateLimitAnswerKind::Unnamed429);
    EXPECT_EQ(freeze.observe().until_ticks, (now + seconds(420)).time_since_epoch().count());
    freeze.record(429, parsed(429, "3600", now), now);
    EXPECT_EQ(freeze.observe().kind, RateLimitAnswerKind::Timed429);
    EXPECT_EQ(freeze.observe().until_ticks, (now + seconds(3600)).time_since_epoch().count());
    freeze.record(418, parsed(418, "7200", now), now);
    EXPECT_EQ(freeze.observe().kind, RateLimitAnswerKind::Timed418);
    freeze.record(429, parsed(429, "9000", now), now);
    EXPECT_EQ(freeze.observe().kind, RateLimitAnswerKind::Timed418) << "the worst one counts";
    freeze.record(418, RetryAfterResult{}, now);
    EXPECT_EQ(freeze.observe().until_ticks, RestRateLimitFreeze::kPermanent);
}

TEST(RestRateLimitFreeze, ARecordedFreezePutBackOnlyEverExtendsIt) {
    const TimePoint now = at(1000);
    RestRateLimitFreeze freeze;
    freeze.extend(now + seconds(60));
    EXPECT_TRUE(freeze.frozen(now + seconds(59)));
    freeze.extend(now + seconds(30));
    EXPECT_TRUE(freeze.frozen(now + seconds(59)));
    EXPECT_FALSE(freeze.frozen(now + seconds(60)));
    freeze.record(429, parsed(429, "10", now), now);
    EXPECT_TRUE(freeze.frozen(now + seconds(59)));
    freeze.extend_forever();
    EXPECT_TRUE(freeze.permanent());
    freeze.extend(now + seconds(60));
    EXPECT_TRUE(freeze.permanent());
}

// --- between threads --------------------------------------------------------------------------------------------------------------------------

TEST(RestRateLimitFreezeConcurrency, TheLongestOfManyConcurrentAnswersWinsAndNobodySeesItShrink) {
    constexpr std::size_t kWriters = 4;
    constexpr std::int64_t kPerWriter = 4000;
    RestRateLimitFreeze freeze;
    const TimePoint now = at(1000);
    std::atomic<bool> go{false};
    std::atomic<bool> done{false};
    std::atomic<bool> shrank{false};

    std::vector<std::thread> threads;
    for (std::size_t w = 0; w < kWriters; ++w) {
        threads.emplace_back([&, w] {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            for (std::int64_t i = 0; i < kPerWriter; ++i) {
                // Up and down, a different order in every thread; each second in [1, kWriters * kPerWriter] is recorded exactly once.
                const std::int64_t index = (i % 2 == 0) ? i : kPerWriter - i;
                const std::int64_t wait = index * static_cast<std::int64_t>(kWriters) + static_cast<std::int64_t>(w) + 1;
                RetryAfterResult r{};
                r.present = true;
                r.retry_after_seconds = wait;
                r.deadline_steady = now + seconds(wait);
                freeze.record(429, r, now);
            }
        });
    }
    std::thread watcher([&] {
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        std::int64_t seen = 0;  // the largest second this thread has ever seen frozen
        while (!done.load(std::memory_order_acquire)) {
            if (seen > 0 && !freeze.frozen(now + seconds(seen))) shrank.store(true, std::memory_order_relaxed);
            while (freeze.frozen(now + seconds(seen + 1))) ++seen;
        }
    });
    go.store(true, std::memory_order_release);
    for (auto& t : threads) t.join();
    done.store(true, std::memory_order_release);
    watcher.join();

    EXPECT_FALSE(shrank.load());
    // Writer kWriters-1 records the longest wait: the largest index it reaches is kPerWriter - 1 (i = 1).
    const std::int64_t longest = kPerWriter * static_cast<std::int64_t>(kWriters);
    EXPECT_TRUE(freeze.frozen(now + seconds(longest - 1)));
    EXPECT_FALSE(freeze.frozen(now + seconds(longest)));
}

TEST(RestRateLimitFreezeConcurrency, AThreadThatSeesTheFreezeSeesWhatWasDoneBeforeItWasRecorded) {
    for (int round = 0; round < 500; ++round) {
        RestRateLimitFreeze freeze;
        std::array<std::uint64_t, 4> answer{};  // plain memory, handed over by the freeze alone
        std::thread reader([&] {
            while (!freeze.permanent()) std::this_thread::yield();
            for (const std::uint64_t word : answer) EXPECT_EQ(word, 418u);
        });
        answer.fill(418u);
        freeze.record(418, RetryAfterResult{});
        reader.join();
    }
}

TEST(RestRateLimitFreezeConcurrency, AThreadThatSeesTheInstantSeesTheKindOfAnswerBehindIt) {
    for (int round = 0; round < 500; ++round) {
        RestRateLimitFreeze freeze;
        std::thread reader([&freeze] {
            RestRateLimitFreeze::Observed seen = freeze.observe();
            while (seen.until_ticks == RestRateLimitFreeze::kNeverFrozen) {
                std::this_thread::yield();
                seen = freeze.observe();
            }
            EXPECT_EQ(seen.kind, hy::RateLimitAnswerKind::Timed418);
        });
        freeze.record(418, parse_retry_after(418, "3600", 0));
        reader.join();
    }
}
