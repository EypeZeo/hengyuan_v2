// Real-file tests for control_plane_log_sink.hpp's ControlPlaneLogSink --
// mirrors test_durable_audit_sink.cpp's "destroy + reconstruct over the same
// path simulates a restart" idiom. Exercises append/fsync/tip-anchor/recovery
// mechanics AND the two safety-critical recovery fold rules added after the
// external review (Freeze->Clear->restart, cross-generation WaitSatisfied), and
// which FreezeClear the sink takes, on append and on recovery.
#include "durable_log_store_test_hooks.hpp"

#include <gtest/gtest.h>
#include <hengyuan/control_plane_log_sink.hpp>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

using namespace hy;

namespace {

std::array<std::byte, kKeyBlockSize> make_plaintext_key(std::uint8_t fill) {
    std::array<std::byte, kKeyBlockSize> key{};
    for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(fill + i);
    return key;
}

const char* recovery_status_name(RecoveryScanStatus s) {
    switch (s) {
        case RecoveryScanStatus::Clean: return "Clean";
        case RecoveryScanStatus::Recovered: return "Recovered";
        case RecoveryScanStatus::Corrupt: return "Corrupt";
        case RecoveryScanStatus::CapacityExceeded: return "CapacityExceeded";
        case RecoveryScanStatus::IoError: return "IoError";
        case RecoveryScanStatus::ExternalAnchorUnavailable: return "ExternalAnchorUnavailable";
    }
    return "?";
}

// Why a sink refused an append. The bool alone cannot tell an I/O failure while appending (fenced, recovery_status Clean -- on Windows
// typically a sharing violation from a scanner, see ControlPlaneLogSinkTest::use_fresh_base_path()) from a failed recovery (Corrupt / IoError):
// the two need different fixes.
std::string describe_sink(const ControlPlaneLogSink& sink) {
    return std::string(" [is_open=") + (sink.is_open() ? "1" : "0") + " fenced=" + (sink.fenced() ? "1" : "0") +
           " recovery_status=" + recovery_status_name(sink.recovery_status()) + "]";
}

void sign_clear(FreezeClearPayload& clear, KeyRing& keys, std::uint32_t key_id) {
    const auto pin = keys.pin_key(key_id);
    ASSERT_TRUE(pin.handle);
    std::memcpy(clear.mac, freeze_clear_mac(clear, pin.handle->key_bytes()).bytes.data(), sizeof(clear.mac));
}

// The clear freeze_clear_rules.hpp accepts for the freeze and the last record of `sink` as they are now -- or would, if the freeze were a permanent one.
FreezeClearPayload clear_for(const ControlPlaneLogSink& sink, KeyRing& keys, std::uint32_t key_id = 1) {
    FreezeClearPayload clear{};
    const ActiveFreeze& freeze = sink.active_freeze();
    clear.freeze_epoch = freeze.folded.freeze_epoch;
    clear.clear_kind = FreezeClearKind::OperatorAuthorized;
    clear.bound_conservative_wait_ms = freeze.folded.conservative_wait_ms;
    clear.bound_wait_generation = freeze.folded.wait_generation;
    clear.store_uuid_lo = 0x51;
    clear.store_uuid_hi = 0x52;
    const auto tip = sink.tip();
    if (tip) {
        clear.bound_tip_seq = tip->sequence;
        std::memcpy(clear.bound_tip_mac, tip->mac.data(), tip->mac.size());
    }
    clear.wall_utc_ms = 1'798'365'605'000;
    clear.expires_utc_ms = clear.wall_utc_ms + 1;
    clear.nonce = 0x53;
    clear.kek_key_id = key_id;
    std::memcpy(clear.operator_id, "owner-key-7", 11);
    sign_clear(clear, keys, key_id);
    return clear;
}

// The clear a probe that answered at `server_time_ms` leaves for the freeze as it is now.
FreezeClearPayload probed_clear_for(ControlPlaneLogSink& sink, KeyRing& keys, std::int64_t server_time_ms = 0, std::uint32_t key_id = 1) {
    FreezeClearPayload clear = clear_for(sink, keys, key_id);
    clear.clear_kind = FreezeClearKind::ProbeVerified;
    FreezeTimeProbeProof& proof = clear.time_proof;
    proof.bound_deadline_utc_ms = sink.active_freeze().folded.deadline_utc_ms;
    proof.server_time_ms = server_time_ms != 0 ? server_time_ms : proof.bound_deadline_utc_ms;
    proof.request_nonce = 0x54;
    std::memcpy(proof.tls_verified_host, "testnet.binance.vision", 22);
    EXPECT_TRUE(sink.seal_freeze_time_proof(clear.freeze_epoch, proof));
    sign_clear(clear, keys, key_id);
    return clear;
}

}  // namespace

class ControlPlaneLogSinkTest : public ::testing::Test {
protected:
    std::string base_path_;
    std::unique_ptr<KeyRing> key_ring_;
    // base_path_ minus its ".log"; use_fresh_base_path() derives its never-used names from it.
    std::string base_path_stem_;
    unsigned fresh_base_paths_used_{0};

    void SetUp() override {
        static int counter = 0;
        ++counter;
#ifdef _WIN32
        char tmp[MAX_PATH];
        GetTempPathA(MAX_PATH, tmp);
        base_path_stem_ = std::string(tmp) + "hy_cpls_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(counter);
#else
        base_path_stem_ = "/tmp/hy_cpls_" + std::to_string(getpid()) + "_" + std::to_string(counter);
#endif
        base_path_ = base_path_stem_ + ".log";
        remove_all();

        std::array<std::byte, kKekSize> kek{};
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x40 + i);
        key_ring_ = std::make_unique<KeyRing>(kek);

        WrappedKeyRecord rec{};
        ASSERT_EQ(key_ring_->add_key(1, make_plaintext_key(0x10), rec), KeyRingAddStatus::Ok);
    }

    void TearDown() override { remove_all(); }

    void remove_all() {
        std::remove(base_path_.c_str());
        std::remove((base_path_ + ".cp.lock").c_str());
        std::remove((base_path_ + ".cp.tip").c_str());
        std::remove((base_path_ + ".cp.tip.tmp").c_str());
    }

    // For a loop that runs one scenario many times (and for a test that re-creates a store it just deleted), each pass on a store of its own:
    // moves the fixture to a base path nothing has used yet and deletes the files of the one it leaves. Do not call remove_all() and re-use the
    // names: on a Windows host with real-time antivirus that races with the scanner. The sink renames <tip>.tmp over <tip>, the test deletes
    // <tip> a few milliseconds later, and the next CreateFileA(<tip>.tmp, share=0) can fail with ERROR_SHARING_VIOLATION.
    // DurableLogStore::write_tip_anchor reports that as a failed append and the sink fences -- which is how the crash-window tests below failed
    // in roughly one run in thirty (the same mechanism as DurableAuditSinkTest::use_fresh_base_path(), PR #187). A name nothing has used cannot
    // collide with a handle still held for an old one. The sink itself never deletes its tip: this is the fixture's pattern, not the sink's.
    void use_fresh_base_path() {
        remove_all();
        base_path_ = base_path_stem_ + "_" + std::to_string(++fresh_base_paths_used_) + ".log";
    }
};

TEST_F(ControlPlaneLogSinkTest, FreshSinkOpensClean) {
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    EXPECT_TRUE(sink.is_open());
    EXPECT_FALSE(sink.fenced());
    EXPECT_EQ(sink.recovery_status(), RecoveryScanStatus::Clean);
    EXPECT_FALSE(sink.supports_compaction());
}

TEST_F(ControlPlaneLogSinkTest, AppendEachSupportedMethodAcksWithIncrementingSequence) {
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);

    RateLimitFreezePayload freeze{};
    freeze.freeze_epoch = 1;
    freeze.source = kFreezeSourceTimed429;
    freeze.deadline_utc_ms = 5'000;
    auto r0 = sink.append_rate_freeze(freeze, FrameTimeKind::ServerCorrectedUtc);
    ASSERT_TRUE(r0.acked());
    EXPECT_EQ(r0.sequence, 0u);

    EndpointWeightConfig weights{};
    auto r1 = sink.append_weight_config(weights);
    ASSERT_TRUE(r1.acked());
    EXPECT_EQ(r1.sequence, 1u);

    RateLimitUsageSnapshotPayload usage{};
    auto r2 = sink.append_usage_snapshot(usage);
    ASSERT_TRUE(r2.acked());
    EXPECT_EQ(r2.sequence, 2u);

    GenerationBridgePayload bridge{};
    auto r3 = sink.append_generation_bridge(bridge);
    ASSERT_TRUE(r3.acked());
    EXPECT_EQ(r3.sequence, 3u);

    OperatorOverridePayload ov{};
    auto r4 = sink.append_operator_override(ov);
    ASSERT_TRUE(r4.acked());
    EXPECT_EQ(r4.sequence, 4u);

    FreezeProbeAttemptPayload attempt{};
    attempt.freeze_epoch = 1;
    attempt.attempt_ordinal = 1;
    attempt.not_before_utc_ms = 7'000;
    auto r5 = sink.append_freeze_probe_attempt(attempt, FrameTimeKind::ServerCorrectedUtc);
    ASSERT_TRUE(r5.acked());
    EXPECT_EQ(r5.sequence, 5u);

    auto r6 = sink.append_freeze_clear(probed_clear_for(sink, *key_ring_), FrameTimeKind::UnknownBootstrap);
    ASSERT_TRUE(r6.acked());
    EXPECT_EQ(r6.sequence, 6u);

    RateLimitFreezePayload unnamed{};
    unnamed.freeze_epoch = 2;
    unnamed.source = kFreezeSourceUnnamed429;
    unnamed.conservative_wait_ms = 1;
    unnamed.wait_generation = 1;
    auto r7 = sink.append_rate_freeze(unnamed, FrameTimeKind::UnknownBootstrap);
    ASSERT_TRUE(r7.acked());
    EXPECT_EQ(r7.sequence, 7u);

    const FreezeWaitArmPayload arm{2, 1, 1, 1};
    auto r8 = sink.append_freeze_wait_arm(arm, FrameTimeKind::UnknownBootstrap);
    ASSERT_TRUE(r8.acked());
    EXPECT_EQ(r8.sequence, 8u);

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    FreezeWaitSatisfiedPayload wait{};
    wait.freeze_epoch = 2;
    wait.bound_conservative_wait_ms = 1;
    wait.wait_generation = 1;
    wait.arm_ordinal = 1;
    wait.arm_frame_seq = r8.sequence;
    wait.elapsed_steady_ms_claimed = 1;
    auto r9 = sink.append_freeze_wait_satisfied(wait, FrameTimeKind::UnknownBootstrap);
    ASSERT_TRUE(r9.acked());
    EXPECT_EQ(r9.sequence, 9u);

    auto r10 = sink.append_freeze_epoch_watermark(3, FrameTimeKind::ServerCorrectedUtc);
    ASSERT_TRUE(r10.acked());
    EXPECT_EQ(r10.sequence, 10u);

    SymbolRegistrySnapshotPayload snap{};
    snap.symbol_count = 0;
    auto r11 = sink.append_snapshot(snap, {});
    ASSERT_TRUE(r11.acked());
    EXPECT_EQ(r11.sequence, 11u);
}

TEST_F(ControlPlaneLogSinkTest, UnsupportedMethodsReturnFailedWithoutFencing) {
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);

    RateLimitFreezePayload snapshot_payload{};
    DurableControlPlaneSink::CompactionFreezeSnapshotProof proof1{};
    auto r0 = sink.append_compacted_freeze_snapshot(snapshot_payload, FrameTimeKind::ServerCorrectedUtc, proof1);
    EXPECT_FALSE(r0.acked());
    EXPECT_FALSE(sink.fenced());

    CompactedFreezeWaitEvidencePayload evidence{};
    DurableControlPlaneSink::CompactionWaitEvidenceProof proof2{};
    auto r1 = sink.append_compacted_wait_evidence(evidence, FrameTimeKind::ServerCorrectedUtc, proof2);
    EXPECT_FALSE(r1.acked());
    EXPECT_FALSE(sink.fenced());

    SealJournalAppliedView view{};
    auto r2 = sink.append_seal_journal_apply(view);
    EXPECT_FALSE(r2.acked());
    EXPECT_FALSE(sink.fenced());

    // A normal append still works after all three unsupported calls.
    EndpointWeightConfig cfg{};
    auto r3 = sink.append_weight_config(cfg);
    EXPECT_TRUE(r3.acked());
}

TEST_F(ControlPlaneLogSinkTest, RestartRoundTripsBasicLatestWinsFields) {
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EndpointWeightConfig weights{};
        weights.config_version = 9;
        ASSERT_TRUE(sink.append_weight_config(weights).acked());

        GenerationBridgePayload bridge{};
        bridge.prev_generation = 3;
        ASSERT_TRUE(sink.append_generation_bridge(bridge).acked());

        ASSERT_TRUE(sink.append_freeze_epoch_watermark(5, FrameTimeKind::ServerCorrectedUtc).acked());
    }
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);

        RateLimitFreezePayload out_freeze{};
        bool out_has_freeze = false, out_permanent_latch = false;
        std::uint8_t out_uncleared = 0;
        EndpointWeightConfig out_weights{};
        bool out_has_weights = false;
        RateLimitUsageSnapshotPayload out_usage{};
        bool out_has_usage = false;
        GenerationBridgePayload out_bridge{};
        bool out_has_bridge = false;
        std::uint32_t out_next_epoch = 0;
        bool out_has_watermark = false;
        std::array<FreezeProbeAttemptPayload, 8> out_attempts{};
        std::size_t out_attempt_count = 0;
        FreezeClearPayload out_clear{};
        bool out_has_clear = false;
        FreezeWaitSatisfiedPayload out_wait_sat{};
        bool out_has_wait_sat = false;
        FreezeWaitArmPayload out_wait_arm{};
        bool out_has_wait_arm = false;

        auto status = sink.recover_control_plane(out_freeze, out_has_freeze, out_permanent_latch, out_uncleared,
                                                  out_weights, out_has_weights, out_usage, out_has_usage, out_bridge,
                                                  out_has_bridge, out_next_epoch, out_has_watermark, out_attempts,
                                                  out_attempt_count, out_clear, out_has_clear, out_wait_sat,
                                                  out_has_wait_sat, out_wait_arm, out_has_wait_arm);
        EXPECT_EQ(status, RecoveryScanStatus::Recovered);
        EXPECT_TRUE(out_has_weights);
        EXPECT_EQ(out_weights.config_version, 9u);
        EXPECT_TRUE(out_has_bridge);
        EXPECT_EQ(out_bridge.prev_generation, 3u);
        EXPECT_TRUE(out_has_watermark);
        EXPECT_EQ(out_next_epoch, 5u);
        EXPECT_FALSE(out_has_freeze);
    }
}

TEST_F(ControlPlaneLogSinkTest, FreezeThenClearThenRestartReportsNoActiveFreeze) {
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        RateLimitFreezePayload freeze{};
        freeze.freeze_epoch = 42;
        freeze.source = kFreezeSourcePermanent;
        ASSERT_TRUE(sink.append_rate_freeze(freeze, FrameTimeKind::ServerCorrectedUtc).acked());
        ASSERT_TRUE(sink.append_freeze_clear(clear_for(sink, *key_ring_), FrameTimeKind::UnknownBootstrap).acked());
    }
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);

        RateLimitFreezePayload out_freeze{};
        bool out_has_freeze = false, out_permanent_latch = false;
        std::uint8_t out_uncleared = 0;
        EndpointWeightConfig out_weights{};
        bool out_has_weights = false;
        RateLimitUsageSnapshotPayload out_usage{};
        bool out_has_usage = false;
        GenerationBridgePayload out_bridge{};
        bool out_has_bridge = false;
        std::uint32_t out_next_epoch = 0;
        bool out_has_watermark = false;
        std::array<FreezeProbeAttemptPayload, 8> out_attempts{};
        std::size_t out_attempt_count = 0;
        FreezeClearPayload out_clear{};
        bool out_has_clear = false;
        FreezeWaitSatisfiedPayload out_wait_sat{};
        bool out_has_wait_sat = false;
        FreezeWaitArmPayload out_wait_arm{};
        bool out_has_wait_arm = false;

        sink.recover_control_plane(out_freeze, out_has_freeze, out_permanent_latch, out_uncleared, out_weights,
                                    out_has_weights, out_usage, out_has_usage, out_bridge, out_has_bridge,
                                    out_next_epoch, out_has_watermark, out_attempts, out_attempt_count, out_clear,
                                    out_has_clear, out_wait_sat, out_has_wait_sat, out_wait_arm, out_has_wait_arm);

        // This is the direct verification of safety-critical rule 1: a
        // FreezeClear for the same epoch must retract out_has_freeze, not
        // leave a naive latest-frame-wins fold reporting a cleared freeze as
        // still active.
        EXPECT_FALSE(out_has_freeze);
        EXPECT_TRUE(out_has_clear);
        EXPECT_EQ(out_clear.freeze_epoch, 42u);
    }
}

TEST_F(ControlPlaneLogSinkTest, StaleGenerationWaitSatisfiedIsNotReportedAsCurrentEvidence) {
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        // WaitSatisfied for generation 1 lands first...
        RateLimitFreezePayload freeze{};
        freeze.freeze_epoch = 1;
        freeze.source = kFreezeSourceUnnamed429;
        freeze.conservative_wait_ms = 1;
        freeze.wait_generation = 1;
        ASSERT_TRUE(sink.append_rate_freeze(freeze, FrameTimeKind::UnknownBootstrap).acked());
        const auto armed = sink.append_freeze_wait_arm(FreezeWaitArmPayload{1, 1, 1, 1}, FrameTimeKind::UnknownBootstrap);
        ASSERT_TRUE(armed.acked());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        FreezeWaitSatisfiedPayload wait{};
        wait.freeze_epoch = 1;
        wait.bound_conservative_wait_ms = 1;
        wait.wait_generation = 1;
        wait.arm_ordinal = 1;
        wait.arm_frame_seq = armed.sequence;
        wait.elapsed_steady_ms_claimed = 1;
        ASSERT_TRUE(sink.append_freeze_wait_satisfied(wait, FrameTimeKind::UnknownBootstrap).acked());

        // ...then the freeze is (re)folded at generation 2 (a new episode's
        // wait_generation advance) with no matching Satisfy for gen 2 yet.
        freeze.wait_generation = 2;
        ASSERT_TRUE(sink.append_rate_freeze(freeze, FrameTimeKind::ServerCorrectedUtc).acked());
    }
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);

        RateLimitFreezePayload out_freeze{};
        bool out_has_freeze = false, out_permanent_latch = false;
        std::uint8_t out_uncleared = 0;
        EndpointWeightConfig out_weights{};
        bool out_has_weights = false;
        RateLimitUsageSnapshotPayload out_usage{};
        bool out_has_usage = false;
        GenerationBridgePayload out_bridge{};
        bool out_has_bridge = false;
        std::uint32_t out_next_epoch = 0;
        bool out_has_watermark = false;
        std::array<FreezeProbeAttemptPayload, 8> out_attempts{};
        std::size_t out_attempt_count = 0;
        FreezeClearPayload out_clear{};
        bool out_has_clear = false;
        FreezeWaitSatisfiedPayload out_wait_sat{};
        bool out_has_wait_sat = true;  // poison -- must become false
        FreezeWaitArmPayload out_wait_arm{};
        bool out_has_wait_arm = false;

        sink.recover_control_plane(out_freeze, out_has_freeze, out_permanent_latch, out_uncleared, out_weights,
                                    out_has_weights, out_usage, out_has_usage, out_bridge, out_has_bridge,
                                    out_next_epoch, out_has_watermark, out_attempts, out_attempt_count, out_clear,
                                    out_has_clear, out_wait_sat, out_has_wait_sat, out_wait_arm, out_has_wait_arm);

        // Safety-critical rule 2: wait_generation mismatch (1 vs folded 2)
        // must NOT be reported as current evidence.
        EXPECT_TRUE(out_has_freeze);
        EXPECT_EQ(out_freeze.wait_generation, 2u);
        EXPECT_FALSE(out_has_wait_sat);
    }
}

// Safety-critical rule 3: what a restart reads of a freeze is the fold over all frames of the uncleared episode (L4 7.3.1), never the latest one alone.
class ControlPlaneFreezeFoldTest : public ControlPlaneLogSinkTest {
protected:
    struct Recovered {
        RateLimitFreezePayload freeze{};
        bool has_freeze{false};
        bool permanent{false};
        std::uint8_t uncleared{0};
        bool wait_satisfied{false};
        bool has_clear{false};
        std::uint64_t refused_clears{0};
    };

    static RateLimitFreezePayload freeze(std::uint32_t epoch, std::uint8_t source, std::int64_t deadline_ms, std::int64_t wait_ms, std::uint32_t generation) {
        RateLimitFreezePayload p{};
        p.freeze_epoch = epoch;
        p.source = source;
        p.deadline_utc_ms = deadline_ms;
        p.conservative_wait_ms = wait_ms;
        p.wait_generation = generation;
        return p;
    }

    void append(const RateLimitFreezePayload& p) {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_rate_freeze(p, FrameTimeKind::ServerCorrectedUtc).acked()) << describe_sink(sink);
    }
    void clear() {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_freeze_clear(clear_for(sink, *key_ring_), FrameTimeKind::UnknownBootstrap).acked()) << describe_sink(sink);
    }
    FreezeClearPayload clear_for_the_log() {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        return clear_for(sink, *key_ring_);
    }

    std::string log_bytes() const {
        std::ifstream in(base_path_, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    // Behind the sink's back: an authentic, correctly chained frame, signed with the log's key. Its tip anchor is not written, which recovery accepts for the
    // one frame a crash can leave without it. `cut` leaves that many bytes of the frame out.
    void put_clear_into_the_file(const FreezeClearPayload& clear, std::size_t cut = 0) {
        ControlLogTip tip{};
        {
            ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
            ASSERT_TRUE(sink.tip()) << describe_sink(sink);
            tip = *sink.tip();
        }
        const auto pin = key_ring_->pin_key(1);
        ASSERT_TRUE(pin.handle);
        std::array<std::byte, kFreezeClearFrameSize> frame{};
        ASSERT_EQ(encode_freeze_clear_frame(frame, 1, tip.sequence + 1, FrameTimeKind::UnknownBootstrap, 0, clear, tip.mac, pin.handle->key_bytes()), frame.size());
        std::ofstream out(base_path_, std::ios::binary | std::ios::app);
        out.write(reinterpret_cast<const char*>(frame.data()), static_cast<std::streamsize>(frame.size() - cut));
        ASSERT_TRUE(out.good());
    }

    Recovered recover() {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EXPECT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        Recovered r;
        EndpointWeightConfig weights{};
        RateLimitUsageSnapshotPayload usage{};
        GenerationBridgePayload bridge{};
        std::uint32_t next_epoch = 0;
        std::array<FreezeProbeAttemptPayload, 8> attempts{};
        std::size_t attempt_count = 0;
        FreezeClearPayload last_clear{};
        FreezeWaitSatisfiedPayload satisfied{};
        FreezeWaitArmPayload arm{};
        bool has_weights = false, has_usage = false, has_bridge = false, has_watermark = false, has_arm = false;
        (void)sink.recover_control_plane(r.freeze, r.has_freeze, r.permanent, r.uncleared, weights, has_weights, usage, has_usage, bridge, has_bridge,
                                         next_epoch, has_watermark, attempts, attempt_count, last_clear, r.has_clear, satisfied, r.wait_satisfied, arm, has_arm);
        r.refused_clears = sink.recovered_refused_clears();
        EXPECT_EQ(sink.active_freeze().active, r.has_freeze) << "what the next append is judged by is what the restart reports";
        return r;
    }
};

TEST_F(ControlPlaneFreezeFoldTest, EveryFrameOfAnEpisodeCounts) {
    append(freeze(3, 1, 5'000'000, 0, 0));
    append(freeze(3, 3, 5'000'000, 900'000, 1));
    append(freeze(3, 0, 4'000'000, 420'000, 2));
    const Recovered r = recover();
    EXPECT_TRUE(r.has_freeze);
    EXPECT_FALSE(r.permanent);
    EXPECT_EQ(r.uncleared, 1);
    EXPECT_EQ(r.freeze.freeze_epoch, 3u);
    EXPECT_EQ(r.freeze.source, 1) << "418 outranks 429";
    EXPECT_EQ(r.freeze.deadline_utc_ms, 5'000'000) << "a later frame with an earlier deadline shortens nothing";
    EXPECT_EQ(r.freeze.conservative_wait_ms, 900'000) << "nor does one with a shorter wait";
    EXPECT_EQ(r.freeze.wait_generation, 2u);
}

TEST_F(ControlPlaneFreezeFoldTest, APermanentFreezeSurvivesALaterTimedFrame) {
    append(freeze(1, 2, 0, 0, 0));
    append(freeze(1, 0, 5'000'000, 0, 0));
    const Recovered r = recover();
    EXPECT_TRUE(r.permanent);
    EXPECT_EQ(r.freeze.source, 2);
}

TEST_F(ControlPlaneFreezeFoldTest, AValueOutsideTheContractIsNotHiddenByALaterFrame) {
    append(freeze(1, 7, -5, -6, 0));
    append(freeze(1, 0, 5'000'000, 420'000, 1));
    const Recovered r = recover();
    EXPECT_TRUE(r.permanent) << "whatever source 7 means, it is not a freeze that ends by itself";
    EXPECT_EQ(r.freeze.source, 7);
    EXPECT_EQ(r.freeze.deadline_utc_ms, -5);
    EXPECT_EQ(r.freeze.conservative_wait_ms, -6);
}

TEST_F(ControlPlaneFreezeFoldTest, AClearedEpisodeLeavesNothingToTheNextOne) {
    append(freeze(1, 2, 5'000'000, 900'000, 4));
    clear();
    EXPECT_FALSE(recover().has_freeze);
    EXPECT_EQ(recover().uncleared, 0);
    append(freeze(2, 0, 4'000'000, 0, 0));
    const Recovered r = recover();
    EXPECT_FALSE(r.permanent);
    EXPECT_EQ(r.freeze.freeze_epoch, 2u);
    EXPECT_EQ(r.freeze.deadline_utc_ms, 4'000'000);
    EXPECT_EQ(r.freeze.conservative_wait_ms, 0);
    EXPECT_EQ(r.freeze.wait_generation, 0u);
}

TEST_F(ControlPlaneFreezeFoldTest, ASecondUnclearedEpochHidesNothingAndNoClearEndsTheTwoTogether) {
    append(freeze(1, 2, 0, 0, 0));
    append(freeze(2, 0, 5'000'000, 420'000, 1));
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        FreezeWaitSatisfiedPayload satisfied{};
        satisfied.freeze_epoch = 2;
        satisfied.wait_generation = 1;
        EXPECT_FALSE(sink.append_freeze_wait_arm(FreezeWaitArmPayload{2, 420'000, 1, 1}, FrameTimeKind::UnknownBootstrap).acked());
        EXPECT_FALSE(sink.append_freeze_wait_satisfied(satisfied, FrameTimeKind::ServerCorrectedUtc).acked());
    }
    Recovered r = recover();
    EXPECT_EQ(r.uncleared, 2) << "more than one: the reader has to know";
    EXPECT_TRUE(r.permanent) << "the older, permanent one is not hidden by the newer";
    EXPECT_EQ(r.freeze.deadline_utc_ms, 5'000'000);
    EXPECT_FALSE(r.wait_satisfied) << "evidence for one epoch says nothing about the two";
    for (const std::uint32_t epoch : {2u, 1u}) {
        FreezeClearPayload clear = clear_for_the_log();
        clear.freeze_epoch = epoch;
        sign_clear(clear, *key_ring_, 1);
        {
            ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
            EXPECT_FALSE(sink.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap).acked()) << epoch;
        }
        put_clear_into_the_file(clear);
        r = recover();
        EXPECT_TRUE(r.has_freeze) << epoch;
        EXPECT_TRUE(r.permanent) << epoch;
        EXPECT_EQ(r.uncleared, 2) << epoch;
        EXPECT_FALSE(r.has_clear) << epoch;
        append(freeze(2, 0, 5'000'000, 420'000, 1));  // re-anchors the log: only one frame may be without an anchor
    }
}

// --- FreezeWaitArm, FreezeWaitSatisfied and the clear of a served wait (freeze_clear_rules.hpp) --------------------------------------------------

class ControlPlaneWaitEvidenceTest : public ControlPlaneFreezeFoldTest {
protected:
    static constexpr std::int64_t kWaitMs = 200;  // long enough that nothing here passes it by accident

    static RateLimitFreezePayload unnamed(std::uint32_t epoch = 1, std::int64_t deadline_ms = 0, std::uint32_t generation = 1) {
        return freeze(epoch, kFreezeSourceUnnamed429, deadline_ms, kWaitMs, generation);
    }
    static FreezeWaitArmPayload arm_of(const RateLimitFreezePayload& f) { return {f.freeze_epoch, f.conservative_wait_ms, f.wait_generation, 1}; }
    static FreezeWaitSatisfiedPayload satisfied_of(const RateLimitFreezePayload& f, std::uint64_t arm_sequence) {
        FreezeWaitSatisfiedPayload w{};
        w.freeze_epoch = f.freeze_epoch;
        w.bound_conservative_wait_ms = f.conservative_wait_ms;
        w.wait_generation = f.wait_generation;
        w.arm_ordinal = 1;
        w.arm_frame_seq = arm_sequence;
        w.elapsed_steady_ms_claimed = f.conservative_wait_ms;
        return w;
    }
    static FreezeClearPayload waited_clear_of(const RateLimitFreezePayload& f) {
        FreezeClearPayload c{};
        c.freeze_epoch = f.freeze_epoch;
        c.clear_kind = FreezeClearKind::ConservativeWaitCompleted;
        c.bound_conservative_wait_ms = f.conservative_wait_ms;
        c.bound_wait_generation = f.wait_generation;
        return c;
    }
    static void sit_out() { std::this_thread::sleep_for(std::chrono::milliseconds(kWaitMs + 20)); }

    static bool arm_and_satisfy(ControlPlaneLogSink& sink, const RateLimitFreezePayload& f) {
        const auto armed = sink.append_freeze_wait_arm(arm_of(f), FrameTimeKind::UnknownBootstrap);
        sit_out();
        return armed.acked() && sink.append_freeze_wait_satisfied(satisfied_of(f, armed.sequence), FrameTimeKind::UnknownBootstrap).acked();
    }
    static bool clear_waited(ControlPlaneLogSink& sink, const RateLimitFreezePayload& f) {
        return sink.append_freeze_clear(waited_clear_of(f), FrameTimeKind::UnknownBootstrap).acked();
    }

    // Behind the sink's back, like put_clear_into_the_file(): an authentic frame whose content the sink would have refused.
    void put_satisfied_into_the_file(const FreezeWaitSatisfiedPayload& wait) {
        ControlLogTip tip{};
        {
            ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
            ASSERT_TRUE(sink.tip()) << describe_sink(sink);
            tip = *sink.tip();
        }
        const auto pin = key_ring_->pin_key(1);
        ASSERT_TRUE(pin.handle);
        std::array<std::byte, kFreezeWaitSatisfiedFrameSize> frame{};
        ASSERT_EQ(encode_freeze_wait_satisfied_frame(frame, 1, tip.sequence + 1, FrameTimeKind::UnknownBootstrap, 0, wait, tip.mac, pin.handle->key_bytes()),
                  frame.size());
        std::ofstream out(base_path_, std::ios::binary | std::ios::app);
        out.write(reinterpret_cast<const char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
        ASSERT_TRUE(out.good());
    }
};

TEST_F(ControlPlaneWaitEvidenceTest, AServedWaitIsRecordedOnlyAfterTheSinkHasSeenItPassAndThenClearsTheFreeze) {
    const auto f = unnamed();
    append(f);
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        const auto armed = sink.append_freeze_wait_arm(arm_of(f), FrameTimeKind::UnknownBootstrap);
        ASSERT_TRUE(armed.acked());
        EXPECT_FALSE(sink.append_freeze_wait_satisfied(satisfied_of(f, armed.sequence), FrameTimeKind::UnknownBootstrap).acked()) << "too early";
        EXPECT_FALSE(clear_waited(sink, f)) << "nothing is satisfied yet";
        sit_out();
        ASSERT_TRUE(sink.append_freeze_wait_satisfied(satisfied_of(f, armed.sequence), FrameTimeKind::UnknownBootstrap).acked());
        EXPECT_FALSE(sink.fenced()) << "a refusal is not a fault";
        ASSERT_TRUE(clear_waited(sink, f));
        EXPECT_FALSE(sink.active_freeze().active);
    }
    const Recovered r = recover();
    EXPECT_FALSE(r.has_freeze);
    EXPECT_TRUE(r.has_clear);
    EXPECT_EQ(r.refused_clears, 0u);
}

TEST_F(ControlPlaneWaitEvidenceTest, AnArmOfAnEarlierProcessMeasuresNothing) {
    const auto f = unnamed();
    append(f);
    std::uint64_t earlier_arm = 0;
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        const auto armed = sink.append_freeze_wait_arm(arm_of(f), FrameTimeKind::UnknownBootstrap);
        ASSERT_TRUE(armed.acked());
        earlier_arm = armed.sequence;
    }
    sit_out();
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    EXPECT_FALSE(sink.append_freeze_wait_satisfied(satisfied_of(f, earlier_arm), FrameTimeKind::UnknownBootstrap).acked());
    EXPECT_TRUE(arm_and_satisfy(sink, f)) << "with an Arm of its own, and the whole wait again";
}

TEST_F(ControlPlaneWaitEvidenceTest, OnlyRecordsThatNameTheFreezeAsItStandsAreTaken) {
    const auto f = unnamed();
    append(f);
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    for (const auto change : {+[](FreezeWaitArmPayload& a) { ++a.freeze_epoch; }, +[](FreezeWaitArmPayload& a) { --a.bound_conservative_wait_ms; },
                              +[](FreezeWaitArmPayload& a) { ++a.wait_generation; }, +[](FreezeWaitArmPayload& a) { a.arm_ordinal = 0; }}) {
        FreezeWaitArmPayload arm = arm_of(f);
        change(arm);
        EXPECT_FALSE(sink.append_freeze_wait_arm(arm, FrameTimeKind::UnknownBootstrap).acked());
    }
    const auto armed = sink.append_freeze_wait_arm(arm_of(f), FrameTimeKind::UnknownBootstrap);
    ASSERT_TRUE(armed.acked());
    sit_out();
    int which = 0;
    for (const auto change : {+[](FreezeWaitSatisfiedPayload& w) { ++w.freeze_epoch; }, +[](FreezeWaitSatisfiedPayload& w) { --w.bound_conservative_wait_ms; },
                              +[](FreezeWaitSatisfiedPayload& w) { ++w.wait_generation; }, +[](FreezeWaitSatisfiedPayload& w) { ++w.arm_ordinal; },
                              +[](FreezeWaitSatisfiedPayload& w) { ++w.arm_frame_seq; }, +[](FreezeWaitSatisfiedPayload& w) { --w.elapsed_steady_ms_claimed; }}) {
        FreezeWaitSatisfiedPayload wait = satisfied_of(f, armed.sequence);
        change(wait);
        EXPECT_FALSE(sink.append_freeze_wait_satisfied(wait, FrameTimeKind::UnknownBootstrap).acked()) << which++;
    }
    EXPECT_TRUE(sink.append_freeze_wait_satisfied(satisfied_of(f, armed.sequence), FrameTimeKind::UnknownBootstrap).acked()) << "the control";
}

TEST_F(ControlPlaneWaitEvidenceTest, ANewerAnswerWithAWaitMakesTheEvidenceWorthless) {
    const auto f = unnamed();
    append(f);
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    ASSERT_TRUE(arm_and_satisfy(sink, f));
    const auto again = unnamed(1, 0, 2);
    ASSERT_TRUE(sink.append_rate_freeze(again, FrameTimeKind::UnknownBootstrap).acked());
    EXPECT_FALSE(sink.active_freeze().wait_satisfied());
    EXPECT_FALSE(clear_waited(sink, f)) << "the old clear";
    EXPECT_FALSE(clear_waited(sink, again)) << "nor one that names the new generation";
}

// The writer in this tree advances the generation with every wait; a frame that does not must not borrow the evidence of the shorter wait.
TEST_F(ControlPlaneWaitEvidenceTest, ALongerWaitUnderTheSameGenerationHasNotBeenServed) {
    const auto f = unnamed();
    append(f);
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    ASSERT_TRUE(arm_and_satisfy(sink, f));
    auto longer = f;
    longer.conservative_wait_ms = kWaitMs * 10;
    ASSERT_TRUE(sink.append_rate_freeze(longer, FrameTimeKind::UnknownBootstrap).acked());
    EXPECT_FALSE(sink.active_freeze().wait_satisfied());
    EXPECT_FALSE(clear_waited(sink, longer));
}

TEST_F(ControlPlaneWaitEvidenceTest, TheEvidenceOfAClearedEpisodeSaysNothingAboutTheNextOne) {
    append(unnamed());
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_TRUE(arm_and_satisfy(sink, unnamed()));
        ASSERT_TRUE(clear_waited(sink, unnamed()));
    }
    append(unnamed(2));  // the next episode starts again at generation 1
    const Recovered r = recover();
    EXPECT_TRUE(r.has_freeze);
    EXPECT_FALSE(r.wait_satisfied);
}

TEST_F(ControlPlaneWaitEvidenceTest, AServedWaitDoesNotEndAFreezeThatAlsoHasADeadline) {
    const auto f = unnamed(1, 5'000'000);
    append(f);
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_TRUE(arm_and_satisfy(sink, f));
        EXPECT_FALSE(clear_waited(sink, f));
    }
    const Recovered r = recover();
    EXPECT_TRUE(r.has_freeze);
    EXPECT_TRUE(r.wait_satisfied);
    EXPECT_EQ(r.freeze.deadline_utc_ms, 5'000'000);
}

TEST_F(ControlPlaneWaitEvidenceTest, APermanentFreezeTakesNoWaitRecord) {
    append(freeze(1, kFreezeSourcePermanent, 0, kWaitMs, 1));
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    EXPECT_FALSE(sink.append_freeze_wait_arm(FreezeWaitArmPayload{1, kWaitMs, 1, 1}, FrameTimeKind::UnknownBootstrap).acked());
    EXPECT_FALSE(sink.append_freeze_clear(waited_clear_of(unnamed()), FrameTimeKind::UnknownBootstrap).acked());
    EXPECT_TRUE(sink.active_freeze().active);
}

// What a log holds is judged by the same rule as an append: an authentic record that is not legal where it stands changes nothing.
TEST_F(ControlPlaneWaitEvidenceTest, RecoveryCreditsNoRecordThatTheSinkWouldHaveRefused) {
    const auto f = unnamed();
    append(f);
    put_satisfied_into_the_file(satisfied_of(f, 1));  // no Arm before it
    Recovered r = recover();
    EXPECT_FALSE(r.wait_satisfied);
    append(f);  // re-anchors the log: only one frame may be without an anchor
    put_clear_into_the_file(waited_clear_of(f));
    r = recover();
    EXPECT_TRUE(r.has_freeze);
    EXPECT_FALSE(r.has_clear);
    EXPECT_EQ(r.refused_clears, 1u);
}

// --- FreezeProbeAttempt and the clear of a probed deadline (freeze_clear_rules.hpp) -------------------------------------------------------------

class ControlPlaneProbeTest : public ControlPlaneWaitEvidenceTest {
protected:
    static constexpr std::int64_t kDeadlineMs = 5'000'000;
    static RateLimitFreezePayload timed(std::uint32_t epoch = 1) { return freeze(epoch, kFreezeSourceTimed429, kDeadlineMs, 0, 0); }
    static FreezeProbeAttemptPayload attempt(std::uint32_t ordinal = 1, std::uint32_t epoch = 1) {
        FreezeProbeAttemptPayload a{};
        a.freeze_epoch = epoch;
        a.attempt_ordinal = ordinal;
        a.not_before_utc_ms = kDeadlineMs + 2'000;
        return a;
    }
    static bool probe(ControlPlaneLogSink& sink, const FreezeProbeAttemptPayload& a) {
        return sink.append_freeze_probe_attempt(a, FrameTimeKind::UnknownBootstrap).acked();
    }
    static bool take(ControlPlaneLogSink& sink, const FreezeClearPayload& clear) {
        return sink.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap).acked();
    }
    void put_attempt_into_the_file(const FreezeProbeAttemptPayload& a) {
        ControlLogTip tip{};
        {
            ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
            ASSERT_TRUE(sink.tip()) << describe_sink(sink);
            tip = *sink.tip();
        }
        const auto pin = key_ring_->pin_key(1);
        ASSERT_TRUE(pin.handle);
        std::array<std::byte, kFreezeProbeAttemptFrameSize> frame{};
        ASSERT_EQ(encode_freeze_probe_attempt_frame(frame, 1, tip.sequence + 1, FrameTimeKind::UnknownBootstrap, 0, a, tip.mac, pin.handle->key_bytes()),
                  frame.size());
        std::ofstream out(base_path_, std::ios::binary | std::ios::app);
        out.write(reinterpret_cast<const char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
        ASSERT_TRUE(out.good());
    }
};

TEST_F(ControlPlaneProbeTest, AProbedDeadlineEndsTheFreeze) {
    append(timed());
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_TRUE(probe(sink, attempt()));
        ASSERT_TRUE(take(sink, probed_clear_for(sink, *key_ring_)));
        EXPECT_FALSE(sink.active_freeze().active);
    }
    const Recovered r = recover();
    EXPECT_FALSE(r.has_freeze);
    EXPECT_TRUE(r.has_clear);
    EXPECT_EQ(r.refused_clears, 0u);
}

TEST_F(ControlPlaneProbeTest, AClearNeedsAnAttemptOfTheProcessThatWritesIt) {
    append(timed());
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EXPECT_FALSE(take(sink, probed_clear_for(sink, *key_ring_))) << "nothing was probed";
        ASSERT_TRUE(probe(sink, attempt(1)));
    }
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    EXPECT_FALSE(take(sink, probed_clear_for(sink, *key_ring_))) << "the attempt of a process that ended measures nothing";
    ASSERT_TRUE(probe(sink, attempt(2)));
    EXPECT_TRUE(take(sink, probed_clear_for(sink, *key_ring_)));
}

TEST_F(ControlPlaneProbeTest, OnlyTheNextAttemptOfAFreezeWithAPassableEndIsTaken) {
    struct Case {
        const char* what;
        RateLimitFreezePayload frozen;
        FreezeProbeAttemptPayload tried;
    };
    FreezeProbeAttemptPayload early = attempt();
    early.not_before_utc_ms = kDeadlineMs - 1;
    FreezeProbeAttemptPayload cleared = attempt();
    cleared.cleared = true;
    const Case cases[] = {
        {"a permanent freeze", freeze(1, kFreezeSourcePermanent, 0, 0, 0), attempt()},
        {"no end to show", freeze(1, kFreezeSourceUnnamed429, 0, kWaitMs, 1), attempt()},
        {"a wait not yet served", freeze(1, kFreezeSourceUnnamed429, kDeadlineMs, kWaitMs, 1), attempt()},
        {"an unknown source", freeze(1, 7, kDeadlineMs, 0, 0), attempt()},
        {"number zero", timed(), attempt(0)},
        {"a number skipped", timed(), attempt(2)},
        {"another episode", timed(), attempt(1, 2)},
        {"allowed before the end", timed(), early},
        {"already used up", timed(), cleared},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.what);
        use_fresh_base_path();
        append(c.frozen);
        const std::string before = log_bytes();
        {
            ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
            EXPECT_FALSE(probe(sink, c.tried));
            EXPECT_FALSE(sink.fenced());
        }
        EXPECT_EQ(log_bytes(), before);  // read with the sink closed: Windows lets nobody else read an open log
    }
}

TEST_F(ControlPlaneProbeTest, AnEpisodeHasEightAttempts) {
    append(timed());
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    for (std::uint32_t i = 1; i <= kMaxFreezeProbeAttempts; ++i) ASSERT_TRUE(probe(sink, attempt(i))) << i;
    EXPECT_FALSE(probe(sink, attempt(kMaxFreezeProbeAttempts + 1)));
}

TEST_F(ControlPlaneProbeTest, AProbeWaitsForTheWaitToBeServed) {
    const auto f = unnamed(1, kDeadlineMs);
    append(f);
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    EXPECT_FALSE(probe(sink, attempt()));
    ASSERT_TRUE(arm_and_satisfy(sink, f));
    ASSERT_TRUE(probe(sink, attempt()));
    EXPECT_TRUE(take(sink, probed_clear_for(sink, *key_ring_)));
}

struct IllegalProbeClear {
    const char* what;
    FreezeClearCheck expected;
    void (*change)(FreezeClearPayload&);
    bool seal_again{true};  // the proof's MAC is made again, so only the change itself is wrong
};

constexpr IllegalProbeClear kIllegalProbeClears[] = {
    {"a proof for another end", FreezeClearCheck::NotPassed, [](FreezeClearPayload& c) { --c.time_proof.bound_deadline_utc_ms; }},
    {"a time before the end", FreezeClearCheck::NotPassed, [](FreezeClearPayload& c) { c.time_proof.server_time_ms = c.time_proof.bound_deadline_utc_ms - 1; }},
    {"no request nonce", FreezeClearCheck::BadMac, [](FreezeClearPayload& c) { c.time_proof.request_nonce = 0; }},
    {"no host", FreezeClearCheck::BadMac, [](FreezeClearPayload& c) { c.time_proof.tls_verified_host[0] = '\0'; }},
    {"a host without an end", FreezeClearCheck::BadMac,
     [](FreezeClearPayload& c) { std::memset(c.time_proof.tls_verified_host, 'a', sizeof(c.time_proof.tls_verified_host)); }},
    {"an altered time", FreezeClearCheck::BadMac, [](FreezeClearPayload& c) { ++c.time_proof.server_time_ms; }, false},
    {"an altered offset", FreezeClearCheck::BadMac, [](FreezeClearPayload& c) { ++c.time_proof.clock_offset_ms; }, false},
    {"another episode", FreezeClearCheck::OtherEpoch, [](FreezeClearPayload& c) { ++c.freeze_epoch; }},
    {"another wait", FreezeClearCheck::OtherWait, [](FreezeClearPayload& c) { ++c.bound_conservative_wait_ms; }},
    {"a log generation", FreezeClearCheck::OtherGeneration, [](FreezeClearPayload& c) { c.bound_generation = 1; }},
};

TEST_F(ControlPlaneProbeTest, AnIllegalProbeClearIsNeitherWrittenNorBelieved) {
    for (const IllegalProbeClear& illegal : kIllegalProbeClears) {
        SCOPED_TRACE(illegal.what);
        use_fresh_base_path();
        append(timed());
        FreezeClearPayload clear{};
        {
            ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
            ASSERT_TRUE(probe(sink, attempt()));
            clear = probed_clear_for(sink, *key_ring_);
            illegal.change(clear);
            ASSERT_TRUE(sink.tip().has_value());
            if (illegal.seal_again) {
                ASSERT_TRUE(sink.seal_freeze_time_proof(clear.freeze_epoch, clear.time_proof));
            }
            const auto pin = key_ring_->pin_key(1);
            ASSERT_TRUE(pin.handle);
            EXPECT_EQ(check_freeze_clear(sink.active_freeze(), clear, *sink.tip(), 1, pin.handle->key_bytes()), illegal.expected);
            EXPECT_FALSE(take(sink, clear));
            EXPECT_FALSE(sink.fenced());
        }
        put_clear_into_the_file(clear);
        const Recovered r = recover();
        EXPECT_TRUE(r.has_freeze);
        EXPECT_FALSE(r.has_clear);
        EXPECT_EQ(r.refused_clears, 1u);
    }
}

TEST_F(ControlPlaneProbeTest, RecoveryCountsNoAttemptTheSinkWouldHaveRefused) {
    append(timed());
    put_attempt_into_the_file(attempt(5));  // a number skipped
    append(timed());                        // re-anchors the log: only one frame may be without an anchor
    FreezeClearPayload clear{};
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EXPECT_EQ(sink.active_freeze().probe_attempts, 0u);
        clear = probed_clear_for(sink, *key_ring_);
    }
    put_clear_into_the_file(clear);
    const Recovered r = recover();
    EXPECT_TRUE(r.has_freeze);
    EXPECT_EQ(r.refused_clears, 1u);
}

// --- which FreezeClear the sink takes (freeze_clear_rules.hpp) ----------------------------------------------------------------------------------

struct IllegalClear {
    const char* what;
    FreezeClearCheck expected;
    void (*change)(FreezeClearPayload&);
    bool sign_again{true};
};

// Each one is the legal clear with one thing wrong, signed again so that nothing else is wrong with it.
constexpr IllegalClear kIllegalClears[] = {
    {"a probe answer", FreezeClearCheck::KindRefused, [](FreezeClearPayload& c) { c.clear_kind = FreezeClearKind::ProbeVerified; }},
    {"a completed wait", FreezeClearCheck::KindRefused, [](FreezeClearPayload& c) { c.clear_kind = FreezeClearKind::ConservativeWaitCompleted; }},
    {"the epoch before", FreezeClearCheck::OtherEpoch, [](FreezeClearPayload& c) { --c.freeze_epoch; }},
    {"the epoch after", FreezeClearCheck::OtherEpoch, [](FreezeClearPayload& c) { ++c.freeze_epoch; }},
    {"no epoch", FreezeClearCheck::OtherEpoch, [](FreezeClearPayload& c) { c.freeze_epoch = 0; }},
    {"another wait", FreezeClearCheck::OtherWait, [](FreezeClearPayload& c) { ++c.bound_conservative_wait_ms; }},
    {"another wait generation", FreezeClearCheck::OtherWait, [](FreezeClearPayload& c) { ++c.bound_wait_generation; }},
    {"a log generation", FreezeClearCheck::OtherGeneration, [](FreezeClearPayload& c) { c.bound_generation = 1; }},
    {"an earlier place in the log", FreezeClearCheck::OtherTip, [](FreezeClearPayload& c) { --c.bound_tip_seq; }},
    {"another log's record", FreezeClearCheck::OtherTip, [](FreezeClearPayload& c) { c.bound_tip_mac[31] = static_cast<std::uint8_t>(c.bound_tip_mac[31] + 1u); }},
    {"no store", FreezeClearCheck::Incomplete, [](FreezeClearPayload& c) { c.store_uuid_lo = c.store_uuid_hi = 0; }},
    {"no nonce", FreezeClearCheck::Incomplete, [](FreezeClearPayload& c) { c.nonce = 0; }},
    {"no operator", FreezeClearCheck::Incomplete, [](FreezeClearPayload& c) { c.operator_id[0] = '\0'; }},
    {"no time", FreezeClearCheck::Incomplete, [](FreezeClearPayload& c) { c.wall_utc_ms = 0; }},
    {"written when it had expired", FreezeClearCheck::Incomplete, [](FreezeClearPayload& c) { c.expires_utc_ms = c.wall_utc_ms; }},
    {"another key id", FreezeClearCheck::BadMac, [](FreezeClearPayload& c) { c.kek_key_id = 2; }},
    {"no MAC", FreezeClearCheck::BadMac, [](FreezeClearPayload& c) { std::memset(c.mac, 0, sizeof(c.mac)); }, false},
    {"a field changed after signing", FreezeClearCheck::BadMac, [](FreezeClearPayload& c) { ++c.nonce; }, false},
};

TEST_F(ControlPlaneFreezeFoldTest, AnIllegalClearIsNotWritten) {
    append(freeze(8, 2, 5'000'000, 900'000, 4));
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    const std::string before = log_bytes();
    const auto pin = key_ring_->pin_key(1);
    ASSERT_TRUE(pin.handle);
    for (const IllegalClear& illegal : kIllegalClears) {
        SCOPED_TRACE(illegal.what);
        FreezeClearPayload clear = clear_for(sink, *key_ring_);
        illegal.change(clear);
        if (illegal.sign_again) sign_clear(clear, *key_ring_, 1);
        EXPECT_EQ(check_freeze_clear(sink.active_freeze(), clear, *sink.tip(), 1, pin.handle->key_bytes()), illegal.expected);
        EXPECT_FALSE(sink.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap).acked());
        EXPECT_FALSE(sink.fenced()) << "nothing was written, so nothing is in doubt";
        EXPECT_TRUE(sink.active_freeze().active);
    }
    EXPECT_EQ(log_bytes(), before);
    EXPECT_TRUE(sink.append_freeze_clear(clear_for(sink, *key_ring_), FrameTimeKind::UnknownBootstrap).acked()) << "the control: without a fault it is taken";
    EXPECT_FALSE(sink.active_freeze().active);
}

TEST_F(ControlPlaneFreezeFoldTest, AnIllegalClearInTheLogLeavesTheFreezeInForce) {
    for (const IllegalClear& illegal : kIllegalClears) {
        SCOPED_TRACE(illegal.what);
        use_fresh_base_path();
        append(freeze(8, 2, 5'000'000, 900'000, 4));
        FreezeClearPayload clear = clear_for_the_log();
        illegal.change(clear);
        if (illegal.sign_again) sign_clear(clear, *key_ring_, 1);
        put_clear_into_the_file(clear);

        const Recovered r = recover();
        EXPECT_TRUE(r.has_freeze);
        EXPECT_TRUE(r.permanent);
        EXPECT_EQ(r.uncleared, 1);
        EXPECT_FALSE(r.has_clear) << "an illegal clear is not reported as one";
        EXPECT_EQ(r.refused_clears, 1u);
        // It does not get in the way of the log either: a legal clear, made for the log as it now is, ends the freeze.
        ASSERT_NO_FATAL_FAILURE(this->clear());
        EXPECT_FALSE(recover().has_freeze);
    }
}

TEST_F(ControlPlaneFreezeFoldTest, OnlyAPermanentFreezeCanBeCleared) {
    struct Case {
        const char* what;
        RateLimitFreezePayload frozen;
        FreezeClearCheck expected;
    };
    const Case cases[] = {
        {"a timed 429", freeze(1, kFreezeSourceTimed429, 5'000'000, 420'000, 1), FreezeClearCheck::NotPermanent},
        {"a timed 418", freeze(1, kFreezeSourceTimed418, 5'000'000, 420'000, 1), FreezeClearCheck::NotPermanent},
        {"a 429 without a time", freeze(1, kFreezeSourceUnnamed429, 5'000'000, 420'000, 1), FreezeClearCheck::NotPermanent},
        {"an unknown source", freeze(1, 7, 5'000'000, 420'000, 1), FreezeClearCheck::NotUnderstood},
        {"no epoch", freeze(0, kFreezeSourcePermanent, 0, 0, 0), FreezeClearCheck::NotUnderstood},
        {"a negative end", freeze(1, kFreezeSourcePermanent, -1, 0, 0), FreezeClearCheck::NotUnderstood},
        {"a negative wait", freeze(1, kFreezeSourcePermanent, 0, -1, 1), FreezeClearCheck::NotUnderstood},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.what);
        use_fresh_base_path();
        append(c.frozen);
        const FreezeClearPayload clear = clear_for_the_log();
        {
            ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
            EXPECT_EQ(check_clearable(sink.active_freeze()), c.expected);
            EXPECT_FALSE(sink.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap).acked());
            EXPECT_FALSE(sink.fenced());
        }
        put_clear_into_the_file(clear);
        const Recovered r = recover();
        EXPECT_TRUE(r.has_freeze);
        EXPECT_EQ(r.refused_clears, 1u);
    }
}

TEST_F(ControlPlaneFreezeFoldTest, AClearFitsOnePlaceInTheLogAndOneFreeze) {
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    ASSERT_FALSE(sink.tip());
    EXPECT_FALSE(sink.append_freeze_clear(clear_for(sink, *key_ring_), FrameTimeKind::UnknownBootstrap).acked()) << "an empty log has no freeze";

    ASSERT_TRUE(sink.append_rate_freeze(freeze(1, 2, 0, 0, 0), FrameTimeKind::ServerCorrectedUtc).acked());
    const FreezeClearPayload early = clear_for(sink, *key_ring_);
    ASSERT_TRUE(sink.append_usage_snapshot({}).acked());
    EXPECT_FALSE(sink.append_freeze_clear(early, FrameTimeKind::UnknownBootstrap).acked()) << "a record was written since";
    // A freeze that got worse since: same epoch, one more answer.
    const FreezeClearPayload before_the_answer = clear_for(sink, *key_ring_);
    ASSERT_TRUE(sink.append_rate_freeze(freeze(1, 2, 0, 0, 0), FrameTimeKind::ServerCorrectedUtc).acked());
    EXPECT_FALSE(sink.append_freeze_clear(before_the_answer, FrameTimeKind::UnknownBootstrap).acked());

    const FreezeClearPayload clear = clear_for(sink, *key_ring_);
    ASSERT_TRUE(sink.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap).acked()) << describe_sink(sink);
    EXPECT_FALSE(sink.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap).acked()) << "there is no freeze any more";
    ASSERT_TRUE(sink.append_rate_freeze(freeze(2, 2, 0, 0, 0), FrameTimeKind::ServerCorrectedUtc).acked());
    EXPECT_TRUE(sink.active_freeze().active) << "the next freeze is a new one";
    EXPECT_FALSE(sink.append_freeze_clear(clear, FrameTimeKind::UnknownBootstrap).acked());
    FreezeClearPayload renamed = clear;
    renamed.freeze_epoch = 2;
    sign_clear(renamed, *key_ring_, 1);
    EXPECT_FALSE(sink.append_freeze_clear(renamed, FrameTimeKind::UnknownBootstrap).acked()) << "still the old place in the log";
}

// The clear is a whole record or nothing: a crash in the middle of writing it leaves the freeze, a crash right after it (before its anchor) the clear.
TEST_F(ControlPlaneFreezeFoldTest, ATornClearIsNoClearAndAWholeOneWithoutItsAnchorIs) {
    append(freeze(1, 2, 0, 0, 0));
    const FreezeClearPayload clear = clear_for_the_log();
    put_clear_into_the_file(clear, 1);
    EXPECT_TRUE(recover().has_freeze);
    put_clear_into_the_file(clear);
    const Recovered r = recover();
    EXPECT_FALSE(r.has_freeze);
    EXPECT_TRUE(r.has_clear);
}

TEST_F(ControlPlaneFreezeFoldTest, AfterAKeyRotationAClearIsSignedWithTheNewKey) {
    WrappedKeyRecord record{};
    ASSERT_EQ(key_ring_->add_key(2, make_plaintext_key(0x60), record), KeyRingAddStatus::Ok);
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_TRUE(sink.append_rate_freeze(freeze(1, 2, 0, 0, 0), FrameTimeKind::ServerCorrectedUtc).acked());
        ASSERT_TRUE(sink.rotate_active_key(2, 1'000));
        EXPECT_FALSE(sink.append_freeze_clear(clear_for(sink, *key_ring_, 1), FrameTimeKind::UnknownBootstrap).acked());
        ASSERT_TRUE(sink.append_freeze_clear(clear_for(sink, *key_ring_, 2), FrameTimeKind::UnknownBootstrap).acked());
    }
    ControlPlaneLogSink sink(base_path_, *key_ring_, 2);
    ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
    EXPECT_FALSE(sink.active_freeze().active);
    EXPECT_EQ(sink.recovered_refused_clears(), 0u);
}

TEST_F(ControlPlaneLogSinkTest, EightSlotProbeRingKeepsOnlyLastEightOldestFirst) {
    {
        // Two episodes, five attempts each: a sink takes at most eight of one.
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        for (std::uint32_t epoch = 1; epoch <= 2; ++epoch) {
            RateLimitFreezePayload freeze{};
            freeze.freeze_epoch = epoch;
            freeze.source = kFreezeSourceTimed429;
            freeze.deadline_utc_ms = 5'000;
            ASSERT_TRUE(sink.append_rate_freeze(freeze, FrameTimeKind::ServerCorrectedUtc).acked());
            for (std::uint32_t i = 1; i <= 5; ++i) {
                FreezeProbeAttemptPayload attempt{};
                attempt.freeze_epoch = epoch;
                attempt.attempt_ordinal = i;
                attempt.not_before_utc_ms = 5'000 + i;
                ASSERT_TRUE(sink.append_freeze_probe_attempt(attempt, FrameTimeKind::ServerCorrectedUtc).acked());
            }
            ASSERT_TRUE(sink.append_freeze_clear(probed_clear_for(sink, *key_ring_), FrameTimeKind::UnknownBootstrap).acked());
        }
    }
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        RateLimitFreezePayload out_freeze{};
        bool out_has_freeze = false, out_permanent_latch = false;
        std::uint8_t out_uncleared = 0;
        EndpointWeightConfig out_weights{};
        bool out_has_weights = false;
        RateLimitUsageSnapshotPayload out_usage{};
        bool out_has_usage = false;
        GenerationBridgePayload out_bridge{};
        bool out_has_bridge = false;
        std::uint32_t out_next_epoch = 0;
        bool out_has_watermark = false;
        std::array<FreezeProbeAttemptPayload, 8> out_attempts{};
        std::size_t out_attempt_count = 0;
        FreezeClearPayload out_clear{};
        bool out_has_clear = false;
        FreezeWaitSatisfiedPayload out_wait_sat{};
        bool out_has_wait_sat = false;
        FreezeWaitArmPayload out_wait_arm{};
        bool out_has_wait_arm = false;

        sink.recover_control_plane(out_freeze, out_has_freeze, out_permanent_latch, out_uncleared, out_weights,
                                    out_has_weights, out_usage, out_has_usage, out_bridge, out_has_bridge,
                                    out_next_epoch, out_has_watermark, out_attempts, out_attempt_count, out_clear,
                                    out_has_clear, out_wait_sat, out_has_wait_sat, out_wait_arm, out_has_wait_arm);

        ASSERT_EQ(out_attempt_count, 8u);
        // Oldest-first: attempts 3..5 of the first episode and 1..5 of the second (the two oldest evicted).
        for (std::size_t i = 0; i < 8; ++i) {
            EXPECT_EQ(out_attempts[i].freeze_epoch, i < 3 ? 1u : 2u);
            EXPECT_EQ(out_attempts[i].attempt_ordinal, static_cast<std::uint32_t>(i < 3 ? i + 3 : i - 2));
        }
    }
}

TEST_F(ControlPlaneLogSinkTest, UnknownActiveKeyIdFailsAppendWithoutFencing) {
    ControlPlaneLogSink sink(base_path_, *key_ring_, /*active_key_id=*/999);
    EndpointWeightConfig cfg{};
    auto r0 = sink.append_weight_config(cfg);
    EXPECT_FALSE(r0.acked());
    EXPECT_FALSE(sink.fenced());
}

TEST_F(ControlPlaneLogSinkTest, SecondSinkOverSamePathFailsToOpen) {
    ControlPlaneLogSink sink_a(base_path_, *key_ring_, 1);
    ASSERT_TRUE(sink_a.is_open());

    ControlPlaneLogSink sink_b(base_path_, *key_ring_, 1);
    EXPECT_FALSE(sink_b.is_open());
}

TEST_F(ControlPlaneLogSinkTest, RecoveryWithUnresolvableFrameKeyIsCorrupt) {
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EndpointWeightConfig cfg{};
        ASSERT_TRUE(sink.append_weight_config(cfg).acked());
    }
    // A fresh KeyRing that never loaded key_id 1 -- simulates an environment
    // mismatch (the key this log was signed under isn't available).
    std::array<std::byte, kKekSize> other_kek{};
    for (std::size_t i = 0; i < other_kek.size(); ++i) other_kek[i] = static_cast<std::byte>(0x99 + i);
    KeyRing empty_ring(other_kek);

    ControlPlaneLogSink sink(base_path_, empty_ring, 1);
    EXPECT_EQ(sink.recovery_status(), RecoveryScanStatus::Corrupt);
    EXPECT_TRUE(sink.fenced());
}

// --- Phase 4: rotate_active_key() ---

TEST_F(ControlPlaneLogSinkTest, RotateActiveKeyRequiresNewKeyAlreadyLoaded) {
    ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
    ASSERT_TRUE(sink.is_open());
    EXPECT_FALSE(sink.rotate_active_key(2, 2000));  // key 2 never loaded into key_ring_
    EXPECT_EQ(sink.active_key_id(), 1u);
}

TEST_F(ControlPlaneLogSinkTest, RotateActiveKeySucceedsAndSubsequentAppendUsesNewKey) {
    WrappedKeyRecord rec2{};
    ASSERT_EQ(key_ring_->add_key(2, make_plaintext_key(0x20), rec2), KeyRingAddStatus::Ok);

    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EndpointWeightConfig cfg{};
        ASSERT_TRUE(sink.append_weight_config(cfg).acked());
        ASSERT_TRUE(sink.rotate_active_key(2, 1500));
        EXPECT_EQ(sink.active_key_id(), 2u);
        RateLimitUsageSnapshotPayload usage{};
        ASSERT_TRUE(sink.append_usage_snapshot(usage).acked());
    }

    // Restart with active_key_id=2 (what a real operator would configure
    // after a completed rotation) -- both key 1 (for the pre-rotation frame)
    // and key 2 (for the KeyRotated frame, the post-rotation frame, and the
    // tip anchor) must still be loaded.
    ControlPlaneLogSink restarted(base_path_, *key_ring_, 2);
    ASSERT_TRUE(restarted.is_open());
    EXPECT_FALSE(restarted.fenced());
    EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
}

TEST_F(ControlPlaneLogSinkTest, CrashImmediatelyAfterRotateStillRecoversCleanly) {
    WrappedKeyRecord rec2{};
    ASSERT_EQ(key_ring_->add_key(2, make_plaintext_key(0x20), rec2), KeyRingAddStatus::Ok);

    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EndpointWeightConfig cfg{};
        ASSERT_TRUE(sink.append_weight_config(cfg).acked());
        ASSERT_TRUE(sink.rotate_active_key(2, 1500));
        // Simulate a crash right here -- no further appends after rotation.
        // Unlike DurableAuditSink, this class's rotate_active_key() writes
        // the KeyRotated frame through the SAME finish_append() path every
        // other append uses, which already re-anchors the tip on every
        // single call -- there is no separate "re-anchor" step and therefore
        // no extra crash window to close here.
    }

    ControlPlaneLogSink restarted(base_path_, *key_ring_, 2);
    ASSERT_TRUE(restarted.is_open());
    EXPECT_NE(restarted.recovery_status(), RecoveryScanStatus::Corrupt);
    EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
}

TEST_F(ControlPlaneLogSinkTest, RotateActiveKeyFailsClosedWhenFenced) {
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EndpointWeightConfig cfg{};
        ASSERT_TRUE(sink.append_weight_config(cfg).acked());
    }
    // A fresh KeyRing that never loaded key_id 1 -- same fencing precedent as
    // RecoveryWithUnresolvableFrameKeyIsCorrupt above.
    std::array<std::byte, kKekSize> other_kek{};
    for (std::size_t i = 0; i < other_kek.size(); ++i) other_kek[i] = static_cast<std::byte>(0x99 + i);
    KeyRing empty_ring(other_kek);

    ControlPlaneLogSink sink(base_path_, empty_ring, 1);
    ASSERT_TRUE(sink.fenced());
    EXPECT_FALSE(sink.rotate_active_key(2, 2000));
    EXPECT_EQ(sink.active_key_id(), 1u);
}

TEST_F(ControlPlaneLogSinkTest, RecoveryScanAcceptsKeyRotatedFrameWithoutCorrupting) {
    WrappedKeyRecord rec2{};
    ASSERT_EQ(key_ring_->add_key(2, make_plaintext_key(0x20), rec2), KeyRingAddStatus::Ok);

    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EndpointWeightConfig cfg{};
        ASSERT_TRUE(sink.append_weight_config(cfg).acked());  // seq 0, key 1
        ASSERT_TRUE(sink.rotate_active_key(2, 1500));          // seq 1, key 2 (KeyRotated)
        RateLimitUsageSnapshotPayload usage{};
        ASSERT_TRUE(sink.append_usage_snapshot(usage).acked());  // seq 2, key 2
        GenerationBridgePayload bridge{};
        ASSERT_TRUE(sink.append_generation_bridge(bridge).acked());  // seq 3, key 2
    }

    // If the new `case DurableRecordType::KeyRotated:` were missing, this
    // frame would fall into the existing `default: return Corrupt` -- this
    // switch already has a default case, so a missing case here is NOT a
    // compile-time -Wswitch error, only a runtime Corrupt at restart.
    ControlPlaneLogSink restarted(base_path_, *key_ring_, 2);
    ASSERT_TRUE(restarted.is_open());
    ASSERT_FALSE(restarted.fenced());
    EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
}


// --- SAFE-03 crash-window slice (blueprint L-36): a torn tail is CUT, and the late-fsync window is accepted ---
//
// Two defects, both found by probing the real sink (2026-10-13):
//  * the same one DurableAuditSink had -- finish_append() appends at the PHYSICAL end of the log, recovery only
//    skipped a torn tail logically, so the first append after a crash-torn restart landed behind it and the NEXT
//    start was Corrupt (fenced);
//  * finish_append() fsyncs the frame and THEN writes the anchor, so a crash between the two leaves the anchor one
//    frame behind a perfectly good frame. DurableAuditSink accepted that window; this sink compared the anchor with
//    the LAST frame only and called it Corrupt, although its comment said the two checks were "structurally
//    identical".

namespace {

std::string slurp_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void spit_file(const std::string& path, const std::string& bytes) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

}  // namespace

class ControlPlaneCrashWindowTest : public ControlPlaneLogSinkTest {
protected:
    // Frame 0 is a RateLimitFreeze, every later frame an EndpointWeightConfig. Each frame is appended by a sink
    // instance of its own, so the file size and the anchor right after it can be captured while the log is not held
    // open. anchor_[i] / end_[i] = the anchor file and the log size once frame i is durable.
    std::string anchor_[4];
    std::size_t end_[4]{};

    void build_log(int frames) {
        use_fresh_base_path();
        for (int i = 0; i < frames; ++i) {
            {
                ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
                ASSERT_TRUE(sink.is_open()) << "frame " << i;
                ASSERT_FALSE(sink.fenced()) << "frame " << i;
                if (i == 0) {
                    RateLimitFreezePayload freeze{};
                    freeze.freeze_epoch = 1;
                    ASSERT_TRUE(sink.append_rate_freeze(freeze, FrameTimeKind::ServerCorrectedUtc).acked());
                } else {
                    EndpointWeightConfig weights{};
                    ASSERT_TRUE(sink.append_weight_config(weights).acked()) << "frame " << i;
                }
            }
            anchor_[i] = slurp_file(base_path_ + ".cp.tip");
            end_[i] = slurp_file(base_path_).size();
        }
    }

    void append_weight_config_and_close() {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        ASSERT_FALSE(sink.fenced());
        EndpointWeightConfig weights{};
        ASSERT_TRUE(sink.append_weight_config(weights).acked());
    }
};

TEST_F(ControlPlaneCrashWindowTest, EveryTornPrefixLengthIsCutAndTheLogKeepsGrowing) {
    ASSERT_NO_FATAL_FAILURE(build_log(2));
    const std::string full = slurp_file(base_path_);
    const std::size_t frame1_len = end_[1] - end_[0];
    ASSERT_GT(frame1_len, 30u);

    for (std::size_t len = 1; len < frame1_len; ++len) {
        use_fresh_base_path();  // not remove_all(): see its comment (Windows: re-using names just deleted flakes)
        spit_file(base_path_, full.substr(0, end_[0] + len));  // a crash in the middle of the second append
        spit_file(base_path_ + ".cp.tip", anchor_[0]);
        {
            ControlPlaneLogSink restarted(base_path_, *key_ring_, 1);
            ASSERT_TRUE(restarted.is_open()) << "len=" << len;
            EXPECT_FALSE(restarted.fenced()) << "len=" << len;
            EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered) << "len=" << len;
            EXPECT_EQ(restarted.recovered_torn_tail_bytes(), len) << "len=" << len;
            EndpointWeightConfig weights{};
            ASSERT_TRUE(restarted.append_weight_config(weights).acked()) << "len=" << len << describe_sink(restarted);
        }
        EXPECT_EQ(slurp_file(base_path_).size(), end_[1]) << "len=" << len << ": no debris between the frames";
        {
            ControlPlaneLogSink again(base_path_, *key_ring_, 1);
            ASSERT_TRUE(again.is_open()) << "len=" << len;
            EXPECT_FALSE(again.fenced()) << "len=" << len << ": the log the cut tail left must replay";
            EXPECT_EQ(again.recovery_status(), RecoveryScanStatus::Recovered) << "len=" << len;
            EXPECT_EQ(again.recovered_torn_tail_bytes(), 0u) << "len=" << len;
        }
    }
}

TEST_F(ControlPlaneCrashWindowTest, AFirstFrameThatNeverCompletedIsCutAndTheLogStartsAfresh) {
    ASSERT_NO_FATAL_FAILURE(build_log(1));
    const std::string first = slurp_file(base_path_);
    for (const std::size_t len : {std::size_t{1}, std::size_t{5}, std::size_t{20}, std::size_t{40}, end_[0] - 1}) {
        use_fresh_base_path();
        spit_file(base_path_, first.substr(0, len));  // no complete frame, no anchor
        {
            ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
            ASSERT_TRUE(sink.is_open()) << "len=" << len;
            EXPECT_FALSE(sink.fenced()) << "len=" << len;
            EXPECT_EQ(sink.recovery_status(), RecoveryScanStatus::Clean) << "len=" << len;
            EXPECT_EQ(sink.recovered_torn_tail_bytes(), len) << "len=" << len;
            RateLimitFreezePayload freeze{};
            freeze.freeze_epoch = 1;
            ASSERT_TRUE(sink.append_rate_freeze(freeze, FrameTimeKind::ServerCorrectedUtc).acked())
                << "len=" << len << describe_sink(sink);
        }
        EXPECT_EQ(slurp_file(base_path_).size(), end_[0]) << "len=" << len << ": the first frame starts the file";
        ControlPlaneLogSink again(base_path_, *key_ring_, 1);
        EXPECT_FALSE(again.fenced()) << "len=" << len;
        EXPECT_EQ(again.recovery_status(), RecoveryScanStatus::Recovered) << "len=" << len;
    }
}

TEST_F(ControlPlaneCrashWindowTest, ATornTailAfterAKeyRotatedFrameIsCutToo) {
    WrappedKeyRecord rec2{};
    ASSERT_EQ(key_ring_->add_key(2, make_plaintext_key(0x20), rec2), KeyRingAddStatus::Ok);
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EndpointWeightConfig cfg{};
        ASSERT_TRUE(sink.append_weight_config(cfg).acked());
        ASSERT_TRUE(sink.rotate_active_key(2, 1500));
    }
    const std::string anchor_after_rotation = slurp_file(base_path_ + ".cp.tip");
    const std::size_t size_after_rotation = slurp_file(base_path_).size();
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 2);
        RateLimitUsageSnapshotPayload usage{};
        ASSERT_TRUE(sink.append_usage_snapshot(usage).acked());
    }
    const std::string full = slurp_file(base_path_);
    const std::size_t next_len = full.size() - size_after_rotation;
    ASSERT_GT(next_len, 25u);

    spit_file(base_path_, full.substr(0, size_after_rotation + 25));
    spit_file(base_path_ + ".cp.tip", anchor_after_rotation);
    {
        ControlPlaneLogSink restarted(base_path_, *key_ring_, 2);
        EXPECT_FALSE(restarted.fenced());
        EXPECT_EQ(restarted.recovered_torn_tail_bytes(), 25u);
        RateLimitUsageSnapshotPayload usage{};
        ASSERT_TRUE(restarted.append_usage_snapshot(usage).acked());
    }
    EXPECT_EQ(slurp_file(base_path_).size(), full.size());
    ControlPlaneLogSink again(base_path_, *key_ring_, 2);
    EXPECT_FALSE(again.fenced());
    EXPECT_EQ(again.recovery_status(), RecoveryScanStatus::Recovered);
}

TEST_F(ControlPlaneCrashWindowTest, AnAnchorOneFrameBehindTheLogIsTheLateFsyncWindowAndHeals) {
    ASSERT_NO_FATAL_FAILURE(build_log(2));
    spit_file(base_path_ + ".cp.tip", anchor_[0]);  // frame 1 is durable, its anchor never was
    {
        ControlPlaneLogSink restarted(base_path_, *key_ring_, 1);
        EXPECT_FALSE(restarted.fenced());
        EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
        EXPECT_EQ(restarted.recovered_torn_tail_bytes(), 0u);
        EndpointWeightConfig weights{};
        ASSERT_TRUE(restarted.append_weight_config(weights).acked()) << "the anchor catches up with this append";
    }
    ControlPlaneLogSink again(base_path_, *key_ring_, 1);
    EXPECT_FALSE(again.fenced());
    EXPECT_EQ(again.recovery_status(), RecoveryScanStatus::Recovered);
}

TEST_F(ControlPlaneCrashWindowTest, AnAnchorTwoFramesBehindTheLogIsStillCorrupt) {
    ASSERT_NO_FATAL_FAILURE(build_log(3));
    spit_file(base_path_ + ".cp.tip", anchor_[0]);  // a rolled-back anchor, not a crash: only ONE frame is allowed
    ControlPlaneLogSink restarted(base_path_, *key_ring_, 1);
    EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Corrupt);
    EXPECT_TRUE(restarted.fenced());
}

TEST_F(ControlPlaneCrashWindowTest, AnAnchorOneFrameBehindWhoseMacIsNotTheLogsIsStillCorrupt) {
    ASSERT_NO_FATAL_FAILURE(build_log(2));
    const std::string log = slurp_file(base_path_);

    use_fresh_base_path();
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        RateLimitFreezePayload other{};
        other.freeze_epoch = 7;  // a different history: its frame 0 has a different MAC
        ASSERT_TRUE(sink.append_rate_freeze(other, FrameTimeKind::ServerCorrectedUtc).acked()) << describe_sink(sink);
    }
    const std::string foreign_anchor = slurp_file(base_path_ + ".cp.tip");

    use_fresh_base_path();
    spit_file(base_path_, log);
    spit_file(base_path_ + ".cp.tip", foreign_anchor);  // sequence 0, but not THIS log's frame 0
    ControlPlaneLogSink restarted(base_path_, *key_ring_, 1);
    EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Corrupt);
    EXPECT_TRUE(restarted.fenced());
}

TEST_F(ControlPlaneCrashWindowTest, AnAnchorOneFrameBehindTogetherWithATornTailIsBothHandled) {
    ASSERT_NO_FATAL_FAILURE(build_log(3));
    const std::string full = slurp_file(base_path_);
    spit_file(base_path_, full.substr(0, end_[1] + 20));  // frame 2 torn, frame 1 durable
    spit_file(base_path_ + ".cp.tip", anchor_[0]);          // frame 1's anchor never written
    {
        ControlPlaneLogSink restarted(base_path_, *key_ring_, 1);
        EXPECT_FALSE(restarted.fenced());
        EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
        EXPECT_EQ(restarted.recovered_torn_tail_bytes(), 20u);
        EndpointWeightConfig weights{};
        ASSERT_TRUE(restarted.append_weight_config(weights).acked());
    }
    EXPECT_EQ(slurp_file(base_path_).size(), end_[2]);
    ControlPlaneLogSink again(base_path_, *key_ring_, 1);
    EXPECT_FALSE(again.fenced());
    EXPECT_EQ(again.recovery_status(), RecoveryScanStatus::Recovered);
}

TEST_F(ControlPlaneCrashWindowTest, ATornFirstFrameBehindAnAnchorThatClaimsAFrameIsCorruptAndTheFileIsLeftAlone) {
    ASSERT_NO_FATAL_FAILURE(build_log(1));
    const std::string first = slurp_file(base_path_);
    spit_file(base_path_, first.substr(0, 30));  // the anchor still claims sequence 0
    {
        ControlPlaneLogSink restarted(base_path_, *key_ring_, 1);
        EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Corrupt);
        EXPECT_TRUE(restarted.fenced());
        EXPECT_EQ(restarted.recovered_torn_tail_bytes(), 0u);
    }
    EXPECT_EQ(slurp_file(base_path_).size(), 30u) << "a log that fails the anchor check is evidence: not one byte is cut";
}

TEST_F(ControlPlaneCrashWindowTest, ACompleteButWrongFrameIsCorruptAndNothingBehindItIsCut) {
    ASSERT_NO_FATAL_FAILURE(build_log(2));
    std::string log = slurp_file(base_path_);
    log[end_[1] - 5] = static_cast<char>(log[end_[1] - 5] ^ 0x01);  // inside frame 1's MAC
    log += log.substr(end_[0], 20);                                  // and a torn-looking tail behind it
    spit_file(base_path_, log);
    {
        ControlPlaneLogSink restarted(base_path_, *key_ring_, 1);
        EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Corrupt);
        EXPECT_TRUE(restarted.fenced());
        EXPECT_EQ(restarted.recovered_torn_tail_bytes(), 0u);
    }
    EXPECT_EQ(slurp_file(base_path_).size(), end_[1] + 20) << "Corrupt: the file is left byte-for-byte alone";
}

TEST_F(ControlPlaneCrashWindowTest, ATruncateTheOsRefusesFencesTheSinkAndLeavesTheTailOnDisk) {
    ASSERT_NO_FATAL_FAILURE(build_log(2));
    const std::string full = slurp_file(base_path_);
    spit_file(base_path_, full.substr(0, end_[0] + 30));
    spit_file(base_path_ + ".cp.tip", anchor_[0]);
    {
        TruncateFailureSeamGuard seam(1);
        ControlPlaneLogSink refused(base_path_, *key_ring_, 1);
        ASSERT_TRUE(refused.is_open());
        EXPECT_EQ(refused.recovery_status(), RecoveryScanStatus::IoError);
        EXPECT_TRUE(refused.fenced()) << "the tail is still on disk: an append would land behind it";
        EndpointWeightConfig weights{};
        EXPECT_FALSE(refused.append_weight_config(weights).acked());
        EXPECT_EQ(refused.recovered_torn_tail_bytes(), 0u);
        EXPECT_EQ(DurableLogStoreTestHooks::pending_truncate_failures(), 0u) << "the scan really tried to cut";
    }
    EXPECT_EQ(slurp_file(base_path_).size(), end_[0] + 30);

    ControlPlaneLogSink healed(base_path_, *key_ring_, 1);  // the seam is spent: a start with a working truncate cuts it
    EXPECT_FALSE(healed.fenced());
    EXPECT_EQ(healed.recovered_torn_tail_bytes(), 30u);
}

TEST_F(ControlPlaneCrashWindowTest, AnAnchorAheadOfTheLogTogetherWithATornTailIsCorruptAndNothingIsCut) {
    ASSERT_NO_FATAL_FAILURE(build_log(2));
    const std::string full = slurp_file(base_path_);
    spit_file(base_path_, full.substr(0, end_[0] + 20));  // the anchor claims frame 1, only a piece of it is left
    {
        ControlPlaneLogSink restarted(base_path_, *key_ring_, 1);
        EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Corrupt) << "tail deletion";
        EXPECT_TRUE(restarted.fenced());
        EXPECT_EQ(restarted.recovered_torn_tail_bytes(), 0u);
    }
    EXPECT_EQ(slurp_file(base_path_).size(), end_[0] + 20) << "the anchor check failed first: the bytes are evidence";
}

TEST_F(ControlPlaneCrashWindowTest, AFirstFrameCutTheOsRefusesFencesTheSinkAndLeavesTheDebrisOnDisk) {
    ASSERT_NO_FATAL_FAILURE(build_log(1));
    const std::string first = slurp_file(base_path_);
    use_fresh_base_path();
    spit_file(base_path_, first.substr(0, 40));  // no complete frame, no anchor
    {
        TruncateFailureSeamGuard seam(1);
        ControlPlaneLogSink refused(base_path_, *key_ring_, 1);
        ASSERT_TRUE(refused.is_open());
        EXPECT_EQ(refused.recovery_status(), RecoveryScanStatus::IoError);
        EXPECT_TRUE(refused.fenced()) << "the debris is still on disk: the first append would land behind it";
        RateLimitFreezePayload freeze{};
        freeze.freeze_epoch = 1;
        EXPECT_FALSE(refused.append_rate_freeze(freeze, FrameTimeKind::ServerCorrectedUtc).acked());
        EXPECT_EQ(refused.recovered_torn_tail_bytes(), 0u);
        EXPECT_EQ(DurableLogStoreTestHooks::pending_truncate_failures(), 0u) << "the scan really tried to cut";
    }
    EXPECT_EQ(slurp_file(base_path_).size(), 40u);

    ControlPlaneLogSink healed(base_path_, *key_ring_, 1);  // the seam is spent: a start with a working truncate cuts it
    EXPECT_FALSE(healed.fenced());
    EXPECT_EQ(healed.recovery_status(), RecoveryScanStatus::Clean);
    EXPECT_EQ(healed.recovered_torn_tail_bytes(), 40u);
}

TEST_F(ControlPlaneCrashWindowTest, AnAnchorOneFrameBehindAKeyRotatedFrameIsTheLateFsyncWindowToo) {
    // The frame before the last is the KeyRotated frame: prev_of_last_mac must be maintained at that site as well.
    WrappedKeyRecord rec2{};
    ASSERT_EQ(key_ring_->add_key(2, make_plaintext_key(0x20), rec2), KeyRingAddStatus::Ok);
    std::string anchor_after_weights;
    {
        ControlPlaneLogSink sink(base_path_, *key_ring_, 1);
        EndpointWeightConfig cfg{};
        ASSERT_TRUE(sink.append_weight_config(cfg).acked());
        anchor_after_weights = slurp_file(base_path_ + ".cp.tip");
        ASSERT_TRUE(sink.rotate_active_key(2, 1500));  // the KeyRotated frame is the LAST one; its anchor never lands
    }
    spit_file(base_path_ + ".cp.tip", anchor_after_weights);
    {
        ControlPlaneLogSink restarted(base_path_, *key_ring_, 1);  // the anchor is still signed under key 1
        EXPECT_FALSE(restarted.fenced());
        EXPECT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
    }
}
