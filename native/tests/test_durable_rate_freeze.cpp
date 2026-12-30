// SPDX-License-Identifier: proprietary
// test_durable_rate_freeze.cpp -- durable_rate_freeze.hpp: which frames a 429/418 freeze leaves in the control-plane log and what the next process makes of
// them (docs/BINANCE_PRIVATE_REST_L4_SPEC.md 7.3.1; fault cases FI-012 and FI-013). No network. Two logs are used: FakeLog, which keeps the frames as they
// were handed over and can refuse one, and the real ControlPlaneLogSink where the question is what survives in the file.
//
// The same thing with a real client, a local exchange and processes that really end is test_rate_freeze_restart.cmake.
//
// Labelled `concurrency` for the last test: the owner of the log persists while other threads record answers.

#include <gtest/gtest.h>

#include <hengyuan/control_plane_log_sink.hpp>
#include <hengyuan/durable_rate_freeze.hpp>

#include "test_helpers/alloc_probe.hpp"
#include "test_helpers/temp_directory.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace hy;
using std::chrono::steady_clock;

constexpr std::int64_t kDefaultWaitMs = 420'000;  // 300 s, the longest IP bucket window, + 120 s
constexpr std::uint32_t kUint32Max = std::numeric_limits<std::uint32_t>::max();

struct Frame {
    bool watermark{false};
    std::uint32_t next_epoch{0};
    RateLimitFreezePayload freeze{};
    FrameTimeKind time_kind{FrameTimeKind::ServerCorrectedUtc};
};

// Acknowledges what it is told to and recovers what a test put there.
class FakeLog final : public DurableControlPlaneSink {
public:
    std::vector<Frame> frames;
    std::size_t refuse_from{std::numeric_limits<std::size_t>::max()};  // the index of the first append that is not acknowledged

    RecoveryScanStatus status{RecoveryScanStatus::Recovered};
    RateLimitFreezePayload recovered{};
    std::uint8_t uncleared{0};
    std::uint32_t next_epoch{0};
    bool has_watermark{false};

    AuditAppendResult append_rate_freeze(const RateLimitFreezePayload& freeze, FrameTimeKind kind) noexcept override {
        return take({false, 0, freeze, kind});
    }
    AuditAppendResult append_freeze_epoch_watermark(std::uint32_t next, FrameTimeKind kind) noexcept override { return take({true, next, {}, kind}); }
    RecoveryScanStatus recover_control_plane(RateLimitFreezePayload& freeze, bool& has_freeze, bool& permanent, std::uint8_t& epochs, EndpointWeightConfig&,
                                             bool&, RateLimitUsageSnapshotPayload&, bool&, GenerationBridgePayload&, bool&, std::uint32_t& next,
                                             bool& has_next, std::array<FreezeProbeAttemptPayload, 8>&, std::size_t&, FreezeClearPayload&, bool&,
                                             FreezeWaitSatisfiedPayload&, bool&, FreezeWaitArmPayload&, bool&) noexcept override {
        freeze = recovered;
        has_freeze = uncleared > 0;
        permanent = has_freeze && recovered.source == 2;
        epochs = uncleared;
        next = next_epoch;
        has_next = has_watermark;
        return status;
    }

    AuditAppendResult append_compacted_freeze_snapshot(const RateLimitFreezePayload&, FrameTimeKind, const CompactionFreezeSnapshotProof&) noexcept override {
        return {};
    }
    AuditAppendResult append_compacted_wait_evidence(const CompactedFreezeWaitEvidencePayload&, FrameTimeKind,
                                                     const CompactionWaitEvidenceProof&) noexcept override {
        return {};
    }
    AuditAppendResult append_snapshot(const SymbolRegistrySnapshotPayload&, std::span<const SymbolRules>) noexcept override { return {}; }
    AuditAppendResult append_weight_config(const EndpointWeightConfig&) noexcept override { return {}; }
    AuditAppendResult append_usage_snapshot(const RateLimitUsageSnapshotPayload&) noexcept override { return {}; }
    AuditAppendResult append_generation_bridge(const GenerationBridgePayload&) noexcept override { return {}; }
    AuditAppendResult append_operator_override(const OperatorOverridePayload&) noexcept override { return {}; }
    AuditAppendResult append_freeze_probe_attempt(const FreezeProbeAttemptPayload&, FrameTimeKind) noexcept override { return {}; }
    AuditAppendResult append_freeze_clear(const FreezeClearPayload&, FrameTimeKind) noexcept override { return {}; }
    AuditAppendResult append_freeze_wait_arm(const FreezeWaitArmPayload&, FrameTimeKind) noexcept override { return {}; }
    AuditAppendResult append_freeze_wait_satisfied(const FreezeWaitSatisfiedPayload&, FrameTimeKind) noexcept override { return {}; }
    AuditAppendResult append_seal_journal_apply(const SealJournalAppliedView&) noexcept override { return {}; }

private:
    AuditAppendResult take(const Frame& frame) {
        frames.push_back(frame);
        return {frames.size() > refuse_from ? AuditAppendResult::Status::Failed : AuditAppendResult::Status::Acked, frames.size() - 1};
    }
};

struct Reading {
    std::int64_t offset_ms{0};  // how far the exchange's clock is ahead of this machine's
    std::int64_t error_ms{100};
    std::int64_t age_ms{0};        // when it was read
    std::int64_t wall_jump_ms{0};  // how far the wall clock was set forward since
};

// An exchange clock as sync_clock() publishes it.
struct ExchangeClock : ClockOffsetPublisher {
    explicit ExchangeClock(Reading r = {}) {
        const ClockPairSample now = fetch_clock_pair();
        ClockOffsetSnapshot s{};
        s.offset_ms = r.offset_ms;
        s.error_bound_ms = r.error_ms;
        s.system_at_fetch_ms = now.system_ms() - r.age_ms - r.wall_jump_ms;
        s.steady_at_fetch_ms = now.steady_ms() - r.age_ms;
        EXPECT_TRUE(publish(s));
    }
};

std::int64_t wall_now_ms() { return fetch_clock_pair().system_ms(); }

void answer(RestRateLimitFreeze& freeze, unsigned status, std::string_view retry_after) {
    const auto now = steady_clock::now();
    freeze.record(status, parse_retry_after(status, retry_after, 0, now), now);
}

std::int64_t left_ms(const RestRateLimitFreeze& freeze) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(steady_clock::duration(freeze.observe().until_ticks) - steady_clock::now().time_since_epoch())
        .count();
}

RateLimitFreezePayload payload(std::uint8_t source, std::int64_t deadline_ms, std::int64_t wait_ms, std::uint32_t epoch = 1, std::uint32_t generation = 0) {
    RateLimitFreezePayload p{};
    p.source = source;
    p.deadline_utc_ms = deadline_ms;
    p.conservative_wait_ms = wait_ms;
    p.freeze_epoch = epoch;
    p.wait_generation = generation;
    return p;
}

void holds(FakeLog& log, const RateLimitFreezePayload& freeze, std::uint8_t uncleared = 1) {
    log.recovered = freeze;
    log.uncleared = uncleared;
    log.next_epoch = freeze.freeze_epoch + 1;
    log.has_watermark = true;
}

}  // namespace

// --- what is written ---------------------------------------------------------------------------------------------------------------------------------

TEST(DurableRateFreezeWrites, ANewFreezeIsAWatermarkAndThenAnExchangeTimeDeadline) {
    struct Row {
        unsigned status;
        const char* retry_after;
        std::uint8_t source;
        std::int64_t wait_ms;
    };
    constexpr std::int64_t kAhead = 7'200'000;
    for (const Row& row : {Row{429, "30", 0, 30'000}, Row{418, "259200", 1, 259'200'000}, Row{429, "", 3, kDefaultWaitMs}, Row{429, "soon", 3, kDefaultWaitMs}}) {
        FakeLog log;
        RestRateLimitFreeze freeze;
        DurableRateFreeze durable(freeze, log);
        const ExchangeClock clock({.offset_ms = kAhead});
        ASSERT_EQ(durable.restore(), RateFreezeRestore::NoFreeze);
        EXPECT_EQ(durable.persist(clock), RateFreezePersist::NothingNew) << "nothing happened yet";
        const std::int64_t before = wall_now_ms() + kAhead;
        answer(freeze, row.status, row.retry_after);
        ASSERT_EQ(durable.persist(clock), RateFreezePersist::Recorded);
        const std::int64_t after = wall_now_ms() + kAhead;

        const std::string what = std::to_string(row.status) + " '" + row.retry_after + "'";
        ASSERT_EQ(log.frames.size(), 2u) << what;
        EXPECT_TRUE(log.frames[0].watermark) << what << ": the next epoch is taken before this one is used";
        EXPECT_EQ(log.frames[0].next_epoch, 2u) << what;
        EXPECT_EQ(log.frames[0].time_kind, FrameTimeKind::ServerCorrectedUtc) << what;
        const Frame& f = log.frames[1];
        EXPECT_FALSE(f.watermark) << what;
        EXPECT_EQ(f.time_kind, FrameTimeKind::ServerCorrectedUtc) << what;
        EXPECT_EQ(f.freeze.freeze_epoch, 1u) << what;
        EXPECT_EQ(f.freeze.source, row.source) << what;
        EXPECT_EQ(f.freeze.conservative_wait_ms, 0) << what;
        EXPECT_EQ(f.freeze.wait_generation, 0u) << what << ": no wait, no generation";
        EXPECT_GE(f.freeze.recorded_utc_ms, before) << what;
        EXPECT_LE(f.freeze.recorded_utc_ms, after) << what;
        EXPECT_GE(f.freeze.deadline_utc_ms, before + row.wait_ms) << what << ": exchange time, and never early";
        EXPECT_LE(f.freeze.deadline_utc_ms, after + row.wait_ms + 100 + kMaxClockDriftMs + 1) << what;

        EXPECT_EQ(durable.persist(clock), RateFreezePersist::NothingNew) << what << ": written once";
        answer(freeze, 429, "1");
        // A shorter wait adds nothing, unless it names a worse kind than the record does: a named 429 outranks one that named no wait (L4 7.3.1).
        const bool worse_kind = row.source == 3;
        EXPECT_EQ(durable.persist(clock), worse_kind ? RateFreezePersist::Recorded : RateFreezePersist::NothingNew) << what;
        ASSERT_EQ(log.frames.size(), worse_kind ? 3u : 2u) << what;
        if (worse_kind) {
            EXPECT_EQ(log.frames[2].freeze.source, 0) << what;
        }
    }
}

TEST(DurableRateFreezeWrites, WithoutATrustworthyExchangeClockNoTimeIsMadeUp) {
    struct Row {
        unsigned status;
        const char* retry_after;
        std::uint8_t source;
        std::int64_t wait_ms;
    };
    const ExchangeClock too_old({.age_ms = kOffsetTtlMs + 1'000});
    const ExchangeClock wall_was_set({.wall_jump_ms = kMaxClockDriftMs + 1'000});
    const ClockOffsetPublisher never_read{};
    for (const ClockOffsetPublisher* clock : {&never_read, static_cast<const ClockOffsetPublisher*>(&too_old), static_cast<const ClockOffsetPublisher*>(&wall_was_set)}) {
        for (const Row& row : {Row{429, "30", 0, kDefaultWaitMs}, Row{418, "3600", 1, 3'600'000}, Row{429, "", 3, kDefaultWaitMs}}) {
            FakeLog log;
            RestRateLimitFreeze freeze;
            DurableRateFreeze durable(freeze, log);
            answer(freeze, row.status, row.retry_after);
            ASSERT_EQ(durable.persist(*clock), RateFreezePersist::Recorded);
            ASSERT_EQ(log.frames.size(), 2u);
            EXPECT_EQ(log.frames[0].time_kind, FrameTimeKind::UnknownBootstrap);
            EXPECT_EQ(log.frames[1].time_kind, FrameTimeKind::UnknownBootstrap);
            const RateLimitFreezePayload& f = log.frames[1].freeze;
            EXPECT_EQ(f.recorded_utc_ms, 0);
            EXPECT_EQ(f.deadline_utc_ms, 0);
            EXPECT_EQ(f.source, row.source) << "the missing clock does not change what the answer was";
            EXPECT_GE(f.conservative_wait_ms, row.wait_ms - 1'000);
            EXPECT_LE(f.conservative_wait_ms, row.wait_ms);
            EXPECT_GE(f.conservative_wait_ms, kDefaultWaitMs);
            EXPECT_EQ(f.wait_generation, 1u);
        }
    }
}

TEST(DurableRateFreezeWrites, APermanentFreezeHasNoTimeWithOrWithoutAClock) {
    const ExchangeClock known;
    const ClockOffsetPublisher unknown{};
    for (const ClockOffsetPublisher* clock : {static_cast<const ClockOffsetPublisher*>(&known), &unknown}) {
        for (const auto& [status, retry_after] : {std::pair{418u, ""}, std::pair{418u, "soon"}, std::pair{429u, "99999999999999999999"}}) {
            FakeLog log;
            RestRateLimitFreeze freeze;
            DurableRateFreeze durable(freeze, log);
            answer(freeze, status, retry_after);
            ASSERT_EQ(durable.persist(*clock), RateFreezePersist::Recorded);
            ASSERT_EQ(log.frames.size(), 2u);
            const RateLimitFreezePayload& f = log.frames[1].freeze;
            EXPECT_EQ(f.source, 2) << status << " " << retry_after;
            EXPECT_EQ(f.deadline_utc_ms, 0);
            EXPECT_EQ(f.conservative_wait_ms, 0);
            EXPECT_EQ(f.wait_generation, 0u);
        }
    }
}

TEST(DurableRateFreezeWrites, AWaitThatIsOverBeforeItCanBeWrittenLeavesNothing) {
    FakeLog log;
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    answer(freeze, 429, "0");
    EXPECT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::NothingNew);
    EXPECT_TRUE(log.frames.empty());
}

TEST(DurableRateFreezeWrites, A418ThatEndsBeforeTheRecorded429IsStillWritten) {
    FakeLog log;
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    const ExchangeClock clock;

    answer(freeze, 429, "1200");
    ASSERT_EQ(durable.persist(clock), RateFreezePersist::Recorded);
    answer(freeze, 418, "10");
    ASSERT_EQ(durable.persist(clock), RateFreezePersist::Recorded) << "the wait is not longer, the kind of freeze is worse";
    EXPECT_EQ(durable.persist(clock), RateFreezePersist::NothingNew);

    ASSERT_EQ(log.frames.size(), 3u);
    EXPECT_EQ(log.frames[2].freeze.source, 1);
    EXPECT_EQ(log.frames[2].freeze.freeze_epoch, 1u);
    EXPECT_GE(log.frames[2].freeze.deadline_utc_ms, log.frames[1].freeze.deadline_utc_ms) << "the wait stays the longer one";
}

TEST(DurableRateFreezeWrites, ALaterAnswerJoinsTheOpenEpisode) {
    FakeLog log;
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    const ExchangeClock clock;
    const ClockOffsetPublisher no_clock{};

    answer(freeze, 418, "600");
    ASSERT_EQ(durable.persist(clock), RateFreezePersist::Recorded);  // frames 0 and 1
    answer(freeze, 429, "1200");
    ASSERT_EQ(durable.persist(no_clock), RateFreezePersist::Recorded);
    answer(freeze, 429, "2400");
    ASSERT_EQ(durable.persist(no_clock), RateFreezePersist::Recorded);
    answer(freeze, 429, "3600");
    ASSERT_EQ(durable.persist(clock), RateFreezePersist::Recorded);
    answer(freeze, 418, "");
    ASSERT_EQ(durable.persist(no_clock), RateFreezePersist::Recorded);
    EXPECT_EQ(durable.persist(clock), RateFreezePersist::NothingNew) << "nothing is longer than forever";

    ASSERT_EQ(log.frames.size(), 6u) << "one watermark, five freezes";
    for (std::size_t i = 1; i < log.frames.size(); ++i) {
        EXPECT_FALSE(log.frames[i].watermark) << i;
        EXPECT_EQ(log.frames[i].freeze.freeze_epoch, 1u) << i;
    }
    const std::int64_t first_deadline = log.frames[1].freeze.deadline_utc_ms;
    EXPECT_EQ(log.frames[1].freeze.source, 1);
    EXPECT_EQ(log.frames[2].freeze.source, 1) << "a 429 does not make a 418 episode milder";
    EXPECT_EQ(log.frames[2].freeze.deadline_utc_ms, first_deadline) << "a known deadline is copied forward, not zeroed";
    EXPECT_EQ(log.frames[2].time_kind, FrameTimeKind::UnknownBootstrap);
    EXPECT_GT(log.frames[2].freeze.conservative_wait_ms, 1'190'000);
    EXPECT_EQ(log.frames[2].freeze.wait_generation, 1u);
    EXPECT_GT(log.frames[3].freeze.conservative_wait_ms, 2'390'000);
    EXPECT_EQ(log.frames[3].freeze.wait_generation, 2u) << "every frame with a wait is a new generation";
    EXPECT_EQ(log.frames[4].freeze.conservative_wait_ms, 0) << "a frame states its own event, not the running maximum";
    EXPECT_EQ(log.frames[4].freeze.wait_generation, 2u) << "no wait: the generation is copied";
    EXPECT_GT(log.frames[4].freeze.deadline_utc_ms, first_deadline);
    EXPECT_EQ(log.frames[5].freeze.source, 2);
    EXPECT_EQ(log.frames[5].freeze.deadline_utc_ms, log.frames[4].freeze.deadline_utc_ms);
    EXPECT_EQ(log.frames[5].freeze.wait_generation, 2u);
}

TEST(DurableRateFreezeWrites, TheEpochComesFromTheRecoveredWatermark) {
    FakeLog log;
    log.has_watermark = true;
    log.next_epoch = 8;  // epoch 7 was cleared
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    answer(freeze, 429, "60");
    ASSERT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::Recorded);
    ASSERT_EQ(log.frames.size(), 2u);
    EXPECT_EQ(log.frames[0].next_epoch, 9u);
    EXPECT_EQ(log.frames[1].freeze.freeze_epoch, 8u);
}

// --- what is not acknowledged ------------------------------------------------------------------------------------------------------------------------

TEST(DurableRateFreezeFailure, AFreezeTheLogDidNotTakeHoldsForTheLifeOfTheProcess) {
    struct Row {
        const char* name;
        void (*prepare)(FakeLog&);
        std::size_t appends;
    };
    const Row rows[] = {
        {"the watermark is refused", [](FakeLog& l) { l.refuse_from = 0; }, 1},
        {"the freeze after it is refused", [](FakeLog& l) { l.refuse_from = 1; }, 2},
        {"there is no next epoch", [](FakeLog& l) { l.has_watermark = true; l.next_epoch = kUint32Max; }, 0},
        {"a watermark of 0 names no epoch", [](FakeLog& l) { l.has_watermark = true; l.next_epoch = 0; }, 0},
    };
    for (const Row& row : rows) {
        FakeLog log;
        row.prepare(log);
        RestRateLimitFreeze freeze;
        DurableRateFreeze durable(freeze, log);
        ASSERT_EQ(durable.restore(), RateFreezeRestore::NoFreeze) << row.name;
        const auto answered_at = steady_clock::now();
        answer(freeze, 429, "60");
        EXPECT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::Failed) << row.name;
        EXPECT_EQ(log.frames.size(), row.appends) << row.name;
        EXPECT_TRUE(durable.failed()) << row.name;
        EXPECT_TRUE(freeze.permanent()) << row.name << ": this process holds the only copy";
        EXPECT_GT(durable.known().deadline_utc_ms, wall_now_ms() + 59'000) << row.name << ": the operator is told how long";
        EXPECT_FALSE(durable.unrecorded_wait_over(answered_at + std::chrono::seconds(59))) << row.name;
        EXPECT_TRUE(durable.unrecorded_wait_over(answered_at + std::chrono::seconds(61))) << row.name;
        EXPECT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::NothingNew) << row.name << ": reported once";
        EXPECT_EQ(log.frames.size(), row.appends) << row.name;
        EXPECT_TRUE(durable.failed()) << row.name;
    }
}

TEST(DurableRateFreezeFailure, AWaitGenerationThatCannotAdvanceIsNotWritten) {
    FakeLog log;
    holds(log, payload(3, 0, 1, 4, kUint32Max));
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    EXPECT_NE(durable.restore(), RateFreezeRestore::NotUnderstood);
    answer(freeze, 429, "600");
    EXPECT_EQ(durable.persist(ClockOffsetPublisher{}), RateFreezePersist::Failed);
    EXPECT_TRUE(log.frames.empty());
    EXPECT_TRUE(freeze.permanent());
}

TEST(DurableRateFreezeFailure, APermanentFreezeThatWasNotWrittenNeverEnds) {
    FakeLog log;
    log.refuse_from = 0;
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    answer(freeze, 418, "");
    EXPECT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::Failed);
    EXPECT_FALSE(durable.unrecorded_wait_over(steady_clock::now() + std::chrono::hours(24 * 365)));
}

// --- what a restart makes of a record ----------------------------------------------------------------------------------------------------------------

TEST(DurableRateFreezeRestores, AnExchangeTimeDeadlineNeedsTheExchangesClock) {
    constexpr std::int64_t kAhead = -5'400'000;
    FakeLog log;
    holds(log, payload(0, wall_now_ms() + kAhead + 60'000, 0));
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    EXPECT_EQ(durable.restore(), RateFreezeRestore::NeedsExchangeTime);
    EXPECT_EQ(durable.restore(ExchangeClock({.offset_ms = kAhead, .age_ms = kOffsetTtlMs + 1'000})), RateFreezeRestore::NeedsExchangeTime);
    EXPECT_EQ(durable.restore(ExchangeClock({.offset_ms = kAhead})), RateFreezeRestore::Frozen);
    EXPECT_GE(left_ms(freeze), 60'000);
    EXPECT_LE(left_ms(freeze), 60'000 + 100 + kMaxClockDriftMs);
    EXPECT_EQ(durable.persist(ExchangeClock({.offset_ms = kAhead})), RateFreezePersist::NothingNew) << "it came from the log";
    EXPECT_TRUE(log.frames.empty());
}

TEST(DurableRateFreezeRestores, ADeadlineThatHasPassedForCertainDelaysNothing) {
    for (const auto& [past_ms, expected] : {std::pair{std::int64_t{100 + kMaxClockDriftMs + 500}, RateFreezeRestore::Served},
                                            std::pair{std::int64_t{500}, RateFreezeRestore::Frozen}}) {  // it may not have passed: the clock is not exact
        FakeLog log;
        holds(log, payload(1, wall_now_ms() - past_ms, 0, 3));
        RestRateLimitFreeze freeze;
        DurableRateFreeze durable(freeze, log);
        EXPECT_EQ(durable.restore(ExchangeClock{}), expected) << past_ms;
        EXPECT_EQ(freeze.frozen(), expected == RateFreezeRestore::Frozen) << past_ms;
    }
    // Nothing cleared it, so the next 429 belongs to the same episode.
    FakeLog log;
    holds(log, payload(1, wall_now_ms() - 60'000, 0, 3));
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    ASSERT_EQ(durable.restore(ExchangeClock{}), RateFreezeRestore::Served);
    answer(freeze, 429, "60");
    ASSERT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::Recorded);
    ASSERT_EQ(log.frames.size(), 1u);
    EXPECT_FALSE(log.frames[0].watermark);
    EXPECT_EQ(log.frames[0].freeze.freeze_epoch, 3u);
    EXPECT_EQ(log.frames[0].freeze.source, 1);
}

TEST(DurableRateFreezeRestores, AWaitWithoutATimeIsWaitedInFullOnEveryStart) {
    FakeLog log;
    holds(log, payload(3, 0, 600'000, 1, 1));
    for (int start = 0; start < 3; ++start) {
        RestRateLimitFreeze freeze;
        DurableRateFreeze durable(freeze, log);
        EXPECT_EQ(durable.restore(), RateFreezeRestore::Frozen) << "no clock is needed for it";
        const std::int64_t until = freeze.observe().until_ticks;
        EXPECT_GE(left_ms(freeze), 599'000);
        EXPECT_LE(left_ms(freeze), 600'000);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        EXPECT_EQ(durable.restore(ExchangeClock{}), RateFreezeRestore::Frozen);
        EXPECT_EQ(freeze.observe().until_ticks, until) << "asked twice, waited once";
        EXPECT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::NothingNew);
    }
    EXPECT_TRUE(log.frames.empty());
}

TEST(DurableRateFreezeRestores, OfADeadlineAndAWaitTheLongerOneCounts) {
    for (const auto& [deadline_in_ms, wait_ms] : {std::pair{std::int64_t{60'000}, std::int64_t{900'000}}, std::pair{std::int64_t{900'000}, std::int64_t{60'000}},
                                                  std::pair{std::int64_t{-900'000}, std::int64_t{900'000}}}) {
        FakeLog log;
        holds(log, payload(0, wall_now_ms() + deadline_in_ms, wait_ms, 1, 1));
        RestRateLimitFreeze freeze;
        DurableRateFreeze durable(freeze, log);
        EXPECT_EQ(durable.restore(), RateFreezeRestore::NeedsExchangeTime);
        EXPECT_EQ(durable.restore(ExchangeClock{}), RateFreezeRestore::Frozen);
        EXPECT_GE(left_ms(freeze), 899'000) << deadline_in_ms << " " << wait_ms;
        EXPECT_LE(left_ms(freeze), 902'000) << deadline_in_ms << " " << wait_ms;
    }
}

TEST(DurableRateFreezeRestores, APermanentFreezeStaysPermanentWithoutAskingForTheTime) {
    FakeLog log;
    holds(log, payload(2, 1, 1));
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    EXPECT_EQ(durable.restore(), RateFreezeRestore::Permanent);
    EXPECT_TRUE(freeze.permanent());
    EXPECT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::NothingNew);
}

TEST(DurableRateFreezeRestores, AWaitNoClockCanHoldIsPermanent) {
    FakeLog log;
    holds(log, payload(0, 0, std::numeric_limits<std::int64_t>::max(), 1, 1));
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    EXPECT_EQ(durable.restore(), RateFreezeRestore::Permanent);
    EXPECT_TRUE(freeze.permanent());
}

TEST(DurableRateFreezeRestores, ARecordThatBreaksItsContractHoldsEverything) {
    struct Row {
        const char* name;
        RateLimitFreezePayload freeze;
        RecoveryScanStatus status;
        std::uint8_t uncleared;
    };
    const Row rows[] = {
        {"a source nobody defined", payload(4, 60'000, 0), RecoveryScanStatus::Recovered, 1},
        {"epoch 0", payload(0, 60'000, 0, 0), RecoveryScanStatus::Recovered, 1},
        {"a negative deadline", payload(0, -1, 60'000), RecoveryScanStatus::Recovered, 1},
        {"a negative wait", payload(0, 60'000, -1), RecoveryScanStatus::Recovered, 1},
        {"a timed freeze without a time", payload(0, 0, 0), RecoveryScanStatus::Recovered, 1},
        {"a log that did not recover", {}, RecoveryScanStatus::Corrupt, 0},
        {"a log that could not be read", {}, RecoveryScanStatus::IoError, 0},
    };
    for (const Row& row : rows) {
        FakeLog log;
        holds(log, row.freeze, row.uncleared);
        log.status = row.status;
        RestRateLimitFreeze freeze;
        DurableRateFreeze durable(freeze, log);
        EXPECT_EQ(durable.restore(ExchangeClock{}), RateFreezeRestore::NotUnderstood) << row.name;
        EXPECT_TRUE(freeze.permanent()) << row.name;
        EXPECT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::NothingNew) << row.name;
        EXPECT_TRUE(log.frames.empty()) << row.name;
    }
}

TEST(DurableRateFreezeRestores, SeveralUnclearedEpochsAreRestoredAndTheNextAnswerOpensNoThird) {
    FakeLog log;
    holds(log, payload(1, wall_now_ms() + 60'000, 0, 5), /*uncleared=*/2);
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    EXPECT_EQ(durable.restore(ExchangeClock{}), RateFreezeRestore::Frozen);
    answer(freeze, 429, "600");
    ASSERT_EQ(durable.persist(ExchangeClock{}), RateFreezePersist::Recorded);
    ASSERT_EQ(log.frames.size(), 1u);
    EXPECT_EQ(log.frames[0].freeze.freeze_epoch, 5u);
}

// --- through a real log --------------------------------------------------------------------------------------------------------------------------------

class DurableRateFreezeRestart : public ::testing::Test {
protected:
    test_helpers::TempDirectory dir_;
    std::string path_{dir_.file("control.log")};
    std::unique_ptr<KeyRing> keys_;

    void SetUp() override {
        std::array<std::byte, kKekSize> kek{};
        kek.fill(std::byte{0x5a});
        keys_ = std::make_unique<KeyRing>(kek);
        WrappedKeyRecord record{};
        ASSERT_EQ(keys_->add_key(1, std::vector<std::byte>(32, std::byte{0x33}), record), KeyRingAddStatus::Ok);
    }

    struct Process {
        Process(const std::string& path, KeyRing& keys) : log(path, keys, 1), durable(freeze, log) { EXPECT_FALSE(log.fenced()); }
        RestRateLimitFreeze freeze;
        ControlPlaneLogSink log;
        DurableRateFreeze durable;
    };
    std::unique_ptr<Process> start() { return std::make_unique<Process>(path_, *keys_); }

    // What a 429 without exchange time leaves in the log, with a wait short enough to sit out here.
    void record(std::int64_t wait_ms, std::int64_t deadline_ms = 0) {
        const auto p = start();
        ASSERT_TRUE(p->log.append_freeze_epoch_watermark(2, FrameTimeKind::UnknownBootstrap).acked());
        ASSERT_TRUE(p->log.append_rate_freeze(payload(3, deadline_ms, wait_ms, 1, 1), FrameTimeKind::UnknownBootstrap).acked());
    }
    static void sit_out(const RestRateLimitFreeze& freeze) {
        while (freeze.frozen()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
};

TEST_F(DurableRateFreezeRestart, AWaitThatWasServedIsNotRepeatedAndTheFreezeIsClosed) {
    record(200);
    {
        const auto p = start();
        EXPECT_EQ(p->durable.record_wait_served(), RateFreezeWaitRecord::Nothing) << "nothing was read yet";
        ASSERT_EQ(p->durable.restore(), RateFreezeRestore::Frozen);
        EXPECT_EQ(p->durable.record_wait_served(), RateFreezeWaitRecord::Nothing) << "not while it lasts";
        sit_out(p->freeze);
        EXPECT_EQ(p->durable.record_wait_served(), RateFreezeWaitRecord::Cleared);
        EXPECT_EQ(p->durable.record_wait_served(), RateFreezeWaitRecord::Nothing) << "once";
        EXPECT_EQ(p->durable.restore(), RateFreezeRestore::Served);
        EXPECT_EQ(p->durable.persist(ExchangeClock{}), RateFreezePersist::NothingNew);
    }
    const auto p = start();
    ASSERT_EQ(p->durable.restore(), RateFreezeRestore::NoFreeze);
    EXPECT_FALSE(p->freeze.frozen());
    answer(p->freeze, 429, "30");
    ASSERT_EQ(p->durable.persist(ExchangeClock{}), RateFreezePersist::Recorded);
    EXPECT_EQ(p->durable.known().freeze_epoch, 2u) << "a new episode, not the closed one again";
}

TEST_F(DurableRateFreezeRestart, AnAnswerAfterTheClearInTheSameProcessOpensANewEpisode) {
    record(100);
    {
        const auto p = start();
        ASSERT_EQ(p->durable.restore(), RateFreezeRestore::Frozen);
        sit_out(p->freeze);
        ASSERT_EQ(p->durable.record_wait_served(), RateFreezeWaitRecord::Cleared);
        answer(p->freeze, 429, "30");
        ASSERT_EQ(p->durable.persist(ExchangeClock{}), RateFreezePersist::Recorded);
        EXPECT_EQ(p->durable.known().freeze_epoch, 2u);
    }
    EXPECT_EQ(start()->durable.restore(), RateFreezeRestore::NeedsExchangeTime);
}

TEST_F(DurableRateFreezeRestart, AWaitThatWasNotServedToTheEndIsWaitedAllOverAgain) {
    record(300);
    {
        const auto p = start();
        ASSERT_EQ(p->durable.restore(), RateFreezeRestore::Frozen);  // and ends here
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(320));  // the time passes, but nobody measured it
    const auto p = start();
    ASSERT_EQ(p->durable.restore(), RateFreezeRestore::Frozen);
    EXPECT_GT(left_ms(p->freeze), 200);
}

// The process ended between the two records.
TEST_F(DurableRateFreezeRestart, AServedWaitWhoseClearIsMissingIsClosedByTheNextStart) {
    record(50);
    {
        const auto p = start();
        const auto armed = p->log.append_freeze_wait_arm(FreezeWaitArmPayload{1, 50, 1, 1}, FrameTimeKind::UnknownBootstrap);
        ASSERT_TRUE(armed.acked());
        std::this_thread::sleep_for(std::chrono::milliseconds(70));
        FreezeWaitSatisfiedPayload wait{};
        wait.freeze_epoch = 1;
        wait.bound_conservative_wait_ms = 50;
        wait.wait_generation = 1;
        wait.arm_ordinal = 1;
        wait.arm_frame_seq = armed.sequence;
        wait.elapsed_steady_ms_claimed = 50;
        ASSERT_TRUE(p->log.append_freeze_wait_satisfied(wait, FrameTimeKind::UnknownBootstrap).acked());
    }
    {
        const auto p = start();
        EXPECT_EQ(p->durable.restore(), RateFreezeRestore::Served);
        EXPECT_FALSE(p->freeze.frozen());
    }
    EXPECT_EQ(start()->durable.restore(), RateFreezeRestore::NoFreeze);
}

TEST_F(DurableRateFreezeRestart, AServedWaitLeavesTheDeadlineToTheExchangesClock) {
    record(100, wall_now_ms() + 600'000);
    {
        const auto p = start();
        ASSERT_EQ(p->durable.restore(), RateFreezeRestore::NeedsExchangeTime);
        sit_out(p->freeze);  // the wait alone; the deadline was not applied yet
        EXPECT_EQ(p->durable.record_wait_served(), RateFreezeWaitRecord::Served);
        EXPECT_EQ(p->durable.outstanding().conservative_wait_ms, 0);
    }
    const auto p = start();
    ASSERT_EQ(p->durable.restore(), RateFreezeRestore::NeedsExchangeTime);
    EXPECT_FALSE(p->freeze.frozen()) << "the wait is not held again";
    EXPECT_EQ(p->durable.outstanding().conservative_wait_ms, 0);
    EXPECT_EQ(p->durable.outstanding().deadline_utc_ms, p->durable.known().deadline_utc_ms);
    EXPECT_EQ(p->durable.restore(ExchangeClock{}), RateFreezeRestore::Frozen);
}

TEST_F(DurableRateFreezeRestart, TheWaitIsNeverShorterAfterwardsWhateverTheClockErrorsWere) {
    // The exchange's clock is `ahead` of this machine's; each process read it with an error within the bound it noted. Both instants are of the same steady
    // clock here, so they can be compared to the tick.
    for (const std::int64_t ahead : {std::int64_t{0}, std::int64_t{3'600'000}, std::int64_t{-3'600'000}}) {
        for (const std::int64_t first_error : {-100, 0, 100}) {
            for (const std::int64_t second_error : {-100, 0, 100}) {
                path_ = dir_.file("control_" + std::to_string(ahead) + "_" + std::to_string(first_error) + "_" + std::to_string(second_error) + ".log");
                std::int64_t until = 0;
                {
                    const auto first = start();
                    ASSERT_EQ(first->durable.restore(), RateFreezeRestore::NoFreeze);
                    answer(first->freeze, 429, "30");
                    ASSERT_EQ(first->durable.persist(ExchangeClock({.offset_ms = ahead + first_error})), RateFreezePersist::Recorded);
                    until = first->freeze.observe().until_ticks;
                }
                for (int restart = 0; restart < 3; ++restart) {
                    const auto next = start();
                    ASSERT_EQ(next->durable.restore(), RateFreezeRestore::NeedsExchangeTime);
                    ASSERT_EQ(next->durable.restore(ExchangeClock({.offset_ms = ahead + second_error})), RateFreezeRestore::Frozen);
                    const auto grown = steady_clock::duration(next->freeze.observe().until_ticks - until);
                    EXPECT_GE(grown.count(), 0) << "released early: " << ahead << " " << first_error << " " << second_error;
                    EXPECT_LE(grown, std::chrono::milliseconds(2 * kMaxClockDriftMs + 4 * 100 + 1'500))
                        << "restart " << restart << ": the margins of one restart must not add to those of the last";
                    EXPECT_EQ(next->durable.persist(ExchangeClock{}), RateFreezePersist::NothingNew);
                }
            }
        }
    }
}

TEST_F(DurableRateFreezeRestart, TheStrictestOfAllFramesOfAnEpisodeIsRestored) {
    const ExchangeClock clock;
    {
        const auto p = start();
        answer(p->freeze, 418, "3600");
        ASSERT_EQ(p->durable.persist(clock), RateFreezePersist::Recorded);
    }
    {
        // Another start, whose clock is unknown when it is told to wait longer: the last frame has a duration, the first has the deadline.
        const auto p = start();
        ASSERT_EQ(p->durable.restore(clock), RateFreezeRestore::Frozen);
        answer(p->freeze, 429, "7200");
        ASSERT_EQ(p->durable.persist(ClockOffsetPublisher{}), RateFreezePersist::Recorded);
    }
    {
        const auto p = start();
        EXPECT_EQ(p->durable.known().source, 1) << "the 418 is still in it";
        EXPECT_GT(p->durable.known().deadline_utc_ms, wall_now_ms() + 3'500'000);
        EXPECT_GT(p->durable.known().conservative_wait_ms, 7'100'000);
        EXPECT_EQ(p->durable.known().wait_generation, 1u);
        EXPECT_EQ(p->durable.known().freeze_epoch, 1u);
        ASSERT_EQ(p->durable.restore(clock), RateFreezeRestore::Frozen);
        EXPECT_GT(left_ms(p->freeze), 7'100'000);
        answer(p->freeze, 418, "");
        ASSERT_EQ(p->durable.persist(clock), RateFreezePersist::Recorded);
    }
    const auto p = start();
    EXPECT_EQ(p->durable.restore(), RateFreezeRestore::Permanent);
}

TEST_F(DurableRateFreezeRestart, AnAppendTheDiskRefusesFreezesTheProcessForGood) {
    const std::string blocked = path_ + ".cp.tip.tmp";  // a directory here makes the tip anchor write fail on every platform
    {
        const auto p = start();
        ASSERT_TRUE(std::filesystem::create_directory(blocked));
        answer(p->freeze, 429, "30");
        EXPECT_EQ(p->durable.persist(ExchangeClock{}), RateFreezePersist::Failed);
        EXPECT_TRUE(p->freeze.permanent());
        EXPECT_TRUE(p->durable.failed());
        ASSERT_TRUE(std::filesystem::remove(blocked));
        EXPECT_EQ(p->durable.persist(ExchangeClock{}), RateFreezePersist::NothingNew);
        EXPECT_TRUE(p->freeze.permanent()) << "the log takes no more frames from this process either way";
    }
}

// --- messages and cost ---------------------------------------------------------------------------------------------------------------------------------

// --- close_expired_deadline(): the probe of a passed deadline ---------------------------------------------------------------------------------------

class DurableRateFreezeProbe : public DurableRateFreezeRestart {
protected:
    static constexpr std::string_view kHost = "testnet.binance.vision";
    std::int64_t deadline_{wall_now_ms() - 10'000};
    int probes_{0};

    void record_passed(std::int64_t wait_ms = 0) {
        const auto p = start();
        ASSERT_TRUE(p->log.append_freeze_epoch_watermark(2, FrameTimeKind::UnknownBootstrap).acked());
        const std::uint8_t source = wait_ms == 0 ? kFreezeSourceTimed429 : kFreezeSourceUnnamed429;
        ASSERT_TRUE(p->log.append_rate_freeze(payload(source, deadline_, wait_ms, 1, wait_ms == 0 ? 0u : 1u), FrameTimeKind::UnknownBootstrap).acked());
    }
    RateFreezeClose close(Process& p, ServerTimeProbe answer) {
        return p.durable.close_expired_deadline(ExchangeClock{}, kHost, [this, answer] {
            ++probes_;
            return answer;
        });
    }
    static ServerTimeProbe on_time() { return {true, false, wall_now_ms()}; }
    static void restore_served(Process& p) {
        ASSERT_EQ(p.durable.restore(), RateFreezeRestore::NeedsExchangeTime);
        ASSERT_EQ(p.durable.restore(ExchangeClock{}), RateFreezeRestore::Served);
    }
};

TEST_F(DurableRateFreezeProbe, APassedDeadlineIsClosedByOneProbe) {
    record_passed();
    {
        const auto p = start();
        restore_served(*p);
        EXPECT_EQ(close(*p, on_time()), RateFreezeClose::Closed);
        EXPECT_EQ(close(*p, on_time()), RateFreezeClose::Nothing) << "once";
        EXPECT_EQ(probes_, 1);
    }
    const auto p = start();
    ASSERT_EQ(p->durable.restore(), RateFreezeRestore::NoFreeze);
    answer(p->freeze, 429, "30");
    ASSERT_EQ(p->durable.persist(ExchangeClock{}), RateFreezePersist::Recorded);
    EXPECT_EQ(p->durable.known().freeze_epoch, 2u) << "a new episode, not the closed one again";
}

TEST_F(DurableRateFreezeProbe, ADeadlineThatThisProcessWaitedOutIsClosedAndNotWrittenAgain) {
    deadline_ = wall_now_ms() + 300;
    record_passed();
    {
        const auto p = start();
        ASSERT_EQ(p->durable.restore(), RateFreezeRestore::NeedsExchangeTime);
        ASSERT_EQ(p->durable.restore(ExchangeClock{}), RateFreezeRestore::Frozen);
        sit_out(p->freeze);
        EXPECT_EQ(close(*p, on_time()), RateFreezeClose::Closed);
        EXPECT_EQ(p->durable.persist(ExchangeClock{}), RateFreezePersist::NothingNew);
    }
    EXPECT_EQ(start()->durable.restore(), RateFreezeRestore::NoFreeze);
}

TEST_F(DurableRateFreezeProbe, NothingIsProbedWhileTheFreezeHoldsOrTheTimeIsUnknown) {
    deadline_ = wall_now_ms() + 600'000;
    record_passed();
    const auto p = start();
    EXPECT_EQ(close(*p, on_time()), RateFreezeClose::Nothing) << "nothing was read yet";
    ASSERT_EQ(p->durable.restore(), RateFreezeRestore::NeedsExchangeTime);
    EXPECT_EQ(p->durable.close_expired_deadline(ClockOffsetPublisher{}, kHost, [] { return on_time(); }), RateFreezeClose::Nothing);
    ASSERT_EQ(p->durable.restore(ExchangeClock{}), RateFreezeRestore::Frozen);
    EXPECT_EQ(close(*p, on_time()), RateFreezeClose::Nothing);
    EXPECT_EQ(probes_, 0);
}

TEST_F(DurableRateFreezeProbe, AnAnswerThatDoesNotShowTheEndLeavesTheEpisodeAndAPause) {
    struct Case {
        ServerTimeProbe answer;
        RateFreezeClose result;
    };
    const Case cases[] = {
        {{false, false, 0}, RateFreezeClose::Unverified},
        {{false, true, 0}, RateFreezeClose::RateLimited},
        {{true, false, deadline_ - 1}, RateFreezeClose::NotOver},
    };
    int n = 0;
    for (const Case& c : cases) {
        SCOPED_TRACE(++n);
        path_ = dir_.file("control_" + std::to_string(n) + ".log");
        record_passed();
        {
            const auto p = start();
            restore_served(*p);
            EXPECT_EQ(close(*p, c.answer), c.result);
            EXPECT_EQ(close(*p, on_time()), RateFreezeClose::NotDue);
        }
        const auto p = start();
        restore_served(*p);
        EXPECT_EQ(close(*p, on_time()), RateFreezeClose::NotDue) << "the pause is read back from the log";
        EXPECT_EQ(p->log.active_freeze().probe_attempts, 1u);
        EXPECT_TRUE(p->log.active_freeze().active);
    }
    EXPECT_EQ(probes_, 3);
}

TEST_F(DurableRateFreezeProbe, AfterEightAttemptsNoneIsMadeAndTheFreezeStaysOpen) {
    record_passed();
    {
        const auto p = start();
        for (std::uint32_t i = 1; i <= kMaxFreezeProbeAttempts; ++i) {
            FreezeProbeAttemptPayload attempt{};
            attempt.freeze_epoch = 1;
            attempt.attempt_ordinal = i;
            attempt.not_before_utc_ms = deadline_;
            ASSERT_TRUE(p->log.append_freeze_probe_attempt(attempt, FrameTimeKind::UnknownBootstrap).acked());
        }
    }
    const auto p = start();
    restore_served(*p);
    EXPECT_EQ(close(*p, on_time()), RateFreezeClose::Exhausted);
    EXPECT_EQ(probes_, 0);
    EXPECT_TRUE(p->log.active_freeze().active);
}

TEST_F(DurableRateFreezeProbe, TheWaitIsServedBeforeTheDeadlineIsProbed) {
    record_passed(100);
    const auto p = start();
    ASSERT_EQ(p->durable.restore(), RateFreezeRestore::NeedsExchangeTime);
    ASSERT_EQ(p->durable.restore(ExchangeClock{}), RateFreezeRestore::Frozen);
    sit_out(p->freeze);
    EXPECT_EQ(close(*p, on_time()), RateFreezeClose::Nothing) << "the wait is not on record as served";
    ASSERT_EQ(p->durable.record_wait_served(), RateFreezeWaitRecord::Served);
    EXPECT_EQ(close(*p, on_time()), RateFreezeClose::Closed);
}

TEST(DurableRateFreezeText, TheEndIsReadableAndRoundedUp) {
    EXPECT_EQ(exchange_time_text(0), "1970-01-01 00:00:00 UTC");
    EXPECT_EQ(exchange_time_text(1'798'365'605'000), "2026-12-27 10:00:05 UTC");
    EXPECT_EQ(exchange_time_text(1'798'365'604'001), "2026-12-27 10:00:05 UTC");
    EXPECT_EQ(exchange_time_text(1'709'164'800'000), "2024-02-29 00:00:00 UTC");
    EXPECT_EQ(exchange_time_text(253'402'300'799'000), "9999-12-31 23:59:59 UTC");
    EXPECT_EQ(exchange_time_text(253'402'300'799'001), "253402300799001 ms since 1970-01-01 UTC");
    EXPECT_EQ(exchange_time_text(std::numeric_limits<std::int64_t>::max()), "9223372036854775807 ms since 1970-01-01 UTC");
    EXPECT_EQ(exchange_time_text(-1), "-1 ms since 1970-01-01 UTC");

    EXPECT_EQ(rate_freeze_end_text(payload(0, 1'798'365'605'000, 0)), "until 2026-12-27 10:00:05 UTC (exchange time)");
    EXPECT_EQ(rate_freeze_end_text(payload(3, 0, 420'000)), "for 420 s of waiting in one run (recorded without exchange time)");
    EXPECT_EQ(rate_freeze_end_text(payload(0, 1'798'365'605'000, 420'001)),
              "until 2026-12-27 10:00:05 UTC (exchange time), and for 421 s of waiting in one run (recorded without exchange time)");
    EXPECT_EQ(rate_freeze_end_text(payload(2, 1'798'365'605'000, 420'000)), "until an operator clears the freeze with hy_freeze_clear (the exchange named no end)");
}

TEST(DurableRateFreezeText, WhatARecordMeansForTheStart) {
    EXPECT_EQ(recorded_freeze_text(RateFreezeRestore::Frozen, payload(3, 0, 420'000, 7)),
              "FROZEN: the control-plane log records an HTTP 429/418 freeze (epoch 7). No signed request is sent for 420 s of waiting in one run (recorded without "
              "exchange time).");
    EXPECT_EQ(recorded_freeze_text(RateFreezeRestore::NotUnderstood, payload(9, 0, 0, 7)),
              "FROZEN: the control-plane log records an HTTP 429/418 freeze (epoch 7). No signed request is sent because this program does not understand the "
              "record.");
}

TEST(DurableRateFreezeCost, LookingForSomethingNewAllocatesNothing) {
    FakeLog log;
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    const ExchangeClock clock;
    answer(freeze, 429, "3600");
    ASSERT_EQ(durable.persist(clock), RateFreezePersist::Recorded);
    bool nothing_new = true;
    std::size_t allocations = 0;
    {
        const alloc_probe::Window window;
        for (int i = 0; i < 1'000; ++i) nothing_new = nothing_new && durable.persist(clock) == RateFreezePersist::NothingNew;
        allocations = window.calls();
    }
    EXPECT_TRUE(nothing_new);
    EXPECT_EQ(allocations, 0u);
}

// --- several threads -----------------------------------------------------------------------------------------------------------------------------------

TEST(DurableRateFreezeConcurrency, TheOwnerOfTheLogMissesNoAnswerOfAnotherThread) {
    constexpr int kThreads = 4;
    constexpr int kAnswers = 200;
    FakeLog log;
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, log);
    const ExchangeClock clock;
    std::atomic<int> running{kThreads};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&freeze, &running, t] {
            for (int i = 1; i <= kAnswers; ++i) answer(freeze, t == 0 ? 418u : 429u, std::to_string(1'000 * i + t));
            running.fetch_sub(1, std::memory_order_release);
        });
    }
    while (running.load(std::memory_order_acquire) > 0) (void)durable.persist(clock);
    for (std::thread& t : threads) t.join();
    (void)durable.persist(clock);

    ASSERT_GE(log.frames.size(), 2u);
    EXPECT_TRUE(log.frames[0].watermark);
    for (std::size_t i = 1; i < log.frames.size(); ++i) {
        EXPECT_FALSE(log.frames[i].watermark);
        EXPECT_EQ(log.frames[i].freeze.freeze_epoch, 1u);
        EXPECT_NE(log.frames[i].freeze.source, 3) << "an instant is never seen without the kind of answer behind it";
    }
    EXPECT_GE(log.frames.back().freeze.deadline_utc_ms, wall_now_ms() + (1'000 * kAnswers + kThreads - 1) * 1'000LL - 60'000);
    EXPECT_EQ(log.frames.back().freeze.source, 1);
    EXPECT_EQ(durable.persist(clock), RateFreezePersist::NothingNew);
}
