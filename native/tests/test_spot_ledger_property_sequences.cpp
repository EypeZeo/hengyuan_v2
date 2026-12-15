// SPDX-License-Identifier: proprietary
// LEDGER-01 property tests (docs/LEDGER_PROPERTY_TESTS_PROGRESS.md), milestone 2: long random sequences with many crashes.
//
// One sequence is one process life story: a seed generates tens of steps -- fills of new and existing orders, redeliveries, refused fills, plain restarts,
// epoch rotations, and crashes at a random append point -- and after every restart the store is held to the model (test_helpers/ledger_property_rig.hpp):
// what recovered is exactly what was durable, recovery is idempotent, and nothing delivered again is posted twice. A crash at AfterWalAppendBeforeTip
// is sometimes followed by a torn write: the WAL's last frame is cut short, as a crash in the middle of the write would leave it. That frame was never
// confirmed, so recovery discards its bytes (they are counted in recovered_torn_bytes()) and the fill is not durable; delivering it again posts it once.
//
// Deterministic: a seed fixes the whole sequence; a failure prints the seed and every step. HY_PROP_SEEDS scales the number of sequences (4 per unit,
// default 3 -> 12), HY_PROP_STEPS the length (default 40), HY_PROP_SEED_BASE the first seed (default 0).
#include <hengyuan/durable_spot_ledger.hpp>
#include "test_helpers/ledger_property_rig.hpp"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace ledger_prop;

constexpr std::size_t kMaxHeldOrders = 14;
constexpr hy::LedgerCrashPoint kAppendPoints[] = {
    hy::LedgerCrashPoint::BeforeWalAppend,
    hy::LedgerCrashPoint::AfterWalAppendBeforeTip,
    hy::LedgerCrashPoint::AfterWalTipBeforeProjection,
    hy::LedgerCrashPoint::AfterProjectionBeforeCheckpoint,
    hy::LedgerCrashPoint::AfterCheckpoint,
};

// What a batch of sequences actually did, so that a test which passes by never reaching the interesting cases cannot go unnoticed.
struct Coverage {
    std::uint64_t appends{0};
    std::uint64_t redeliveries_noop{0};
    std::uint64_t redeliveries_refused{0};
    std::uint64_t gapped_refused{0};
    std::uint64_t plain_restarts{0};
    std::uint64_t rotations{0};
    std::uint64_t crashes_by_point[5]{};
    std::uint64_t torn_tails{0};
    std::uint64_t crashed_fill_lost{0};
    std::uint64_t crashed_fill_kept{0};
    std::uint64_t second_restarts{0};
};

class SequenceRun : public Rig {
public:
    SequenceRun(hy::KeyRing& keys, std::filesystem::path directory, std::uint64_t seed, std::uint64_t steps, Coverage& coverage)
        : Rig(keys, std::move(directory), seed, "sequence"), steps_(steps), coverage_(coverage) {}

    bool run() {
        auto& rng = generator.rng;
        if (!open_store()) return fail("the first recover() failed");
        if (store->record_opening_snapshot(opening_snapshot()) != hy::OpeningRecordResult::Recorded) return fail("the opening snapshot was not recorded");
        model.opening_recorded = true;

        for (std::uint64_t i = 0; i < steps_; ++i) {
            const std::int64_t roll = rng.range(0, 99);
            step("step " + std::to_string(i) + " roll=" + std::to_string(roll));
            bool ok = true;
            if (roll < 55) {
                ok = ordinary_append();
            } else if (roll < 63) {
                ok = redelivery();
            } else if (roll < 68) {
                ok = gapped();
            } else if (roll < 73) {
                ++coverage_.plain_restarts;
                ok = restart("after a plain restart") && second_restart_is_idempotent();
            } else if (roll < 78) {
                ok = rotate();
            } else {
                ok = crashing_append();
            }
            if (!ok) return false;
            if (i % 8 == 7 && !matches("live, between restarts")) return false;
        }

        // The end: everything ever delivered, delivered again; then one last restart.
        for (const auto& old : std::vector<hy::CanonicalSpotExecution>(model.all_events)) {
            if (!append_expect(old, expected_for_old_report(old), "final redelivery")) return false;
        }
        if (!matches("after the final redeliveries")) return false;
        return restart("after the final restart");
    }

private:
    // A valid next fill: of a new order, or of one the current epoch holds.
    hy::CanonicalSpotExecution fresh_event() {
        auto& rng = generator.rng;
        const auto held = model.held_ids();
        if (held.empty() || (held.size() < kMaxHeldOrders && rng.chance(35))) return generator.next_event(generator.new_order());
        const std::int64_t id = held[rng.pick(held.size())];
        for (const auto& gen : generator.orders) {
            if (gen.order_id == id) return generator.next_event(gen);
        }
        return generator.next_event(generator.new_order());
    }

    bool ordinary_append() {
        const auto event = fresh_event();
        if (!append_expect(event, hy::LedgerAppendResult::Applied, "append")) return false;
        durable(event);
        ++coverage_.appends;
        return true;
    }

    bool redelivery() {
        if (model.all_events.empty()) return true;
        const auto old = model.all_events[generator.rng.pick(model.all_events.size())];
        ++(model.contains(old) ? coverage_.redeliveries_noop : coverage_.redeliveries_refused);
        return append_expect(old, expected_for_old_report(old), "redelivery");
    }

    bool gapped() {
        const auto held = model.held_ids();
        if (held.empty()) return true;
        const std::int64_t id = held[generator.rng.pick(held.size())];
        for (const auto& gen : generator.orders) {
            if (gen.order_id != id) continue;
            auto event = generator.next_event(gen);
            event.cumulative_filled_qty_ticks += event.last_fill_qty_ticks;  // the report skipped a fill
            ++coverage_.gapped_refused;
            return append_expect(event, hy::LedgerAppendResult::Rejected, "gapped fill");
        }
        return true;
    }

    bool second_restart_is_idempotent() {
        const std::uint64_t hash = store->projection().state_hash();
        const std::uint64_t sequence = store->wal_sequence();
        ++coverage_.second_restarts;
        if (!restart("a second recovery")) return false;
        return (store->projection().state_hash() == hash && store->wal_sequence() == sequence) || fail("a second recover() changed the state");
    }

    bool rotate() {
        if (model.events.empty()) return true;  // an epoch with nothing posted has nothing to close
        std::vector<std::int64_t> live;
        for (const auto id : model.held_ids()) {
            if (generator.rng.chance(30)) live.push_back(id);
        }
        const std::span<const std::int64_t> ids(live.data(), live.size());
        const auto result = store->rotate_epoch(ids, kNow);
        step("rotate -> " + std::to_string(static_cast<unsigned>(result)));
        if (result != hy::RotationResult::Rotated) return fail("a rotation with nothing in the way was not Rotated");
        model.rotate(live);
        ++coverage_.rotations;
        return matches("after a rotation");
    }

    bool crashing_append() {
        auto& rng = generator.rng;
        const std::size_t point_index = rng.pick(sizeof(kAppendPoints) / sizeof(kAppendPoints[0]));
        const hy::LedgerCrashPoint point = kAppendPoints[point_index];
        ++coverage_.crashes_by_point[point_index];
        const auto event = fresh_event();
        step(std::string("crash at point ") + std::to_string(static_cast<unsigned>(point)));
        hy::DurableSpotLedgerTestHooks::crash_at(point);
        const auto result = store->append_execution(event);
        hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::None);
        if (result != hy::LedgerAppendResult::CrashInjected) return fail("an append that reaches the armed crash point did not crash");

        // The frame was fsynced before every point but the first. A crash before the tip is written may instead have torn the frame.
        const bool torn = point == hy::LedgerCrashPoint::AfterWalAppendBeforeTip && rng.chance(40);
        std::uint64_t torn_bytes = 0;
        if (torn) {
            store.reset();
            const std::string wal = hy::DurableSpotLedgerStore::wal_path(audit_path(), model.epoch);
            const std::uintmax_t size = std::filesystem::file_size(wal);
            const std::uintmax_t cut = static_cast<std::uintmax_t>(rng.range(1, static_cast<std::int64_t>(hy::kSpotLedgerFrameSize) - 1));
            std::filesystem::resize_file(wal, size - cut);
            torn_bytes = hy::kSpotLedgerFrameSize - static_cast<std::uint64_t>(cut);
            ++coverage_.torn_tails;
            step("torn: the last frame loses " + std::to_string(cut) + " bytes");
        } else if (point != hy::LedgerCrashPoint::BeforeWalAppend) {
            durable(event);
        }

        if (!restart("after a crash")) return false;
        if (torn && store->recovered_torn_bytes() != torn_bytes) {
            return fail("recovery discarded " + std::to_string(store->recovered_torn_bytes()) + " torn bytes, expected " + std::to_string(torn_bytes));
        }
        if (!torn && store->recovered_torn_bytes() != 0) return fail("recovery found torn bytes after a crash that tore nothing");
        if (rng.chance(30) && !second_restart_is_idempotent()) return false;

        // The crashed fill delivered again: once, whether or not it was durable.
        const bool was_durable = model.contains(event);
        ++(was_durable ? coverage_.crashed_fill_kept : coverage_.crashed_fill_lost);
        if (!append_expect(event, was_durable ? hy::LedgerAppendResult::AlreadyApplied : hy::LedgerAppendResult::Applied, "the crashed fill delivered again")) return false;
        if (!was_durable) durable(event);
        return true;
    }

    std::uint64_t steps_;
    Coverage& coverage_;
};

class LedgerPropertySequenceTest : public RigFixture {
protected:
    bool run_sequence(std::uint64_t seed, std::uint64_t steps, Coverage& coverage) {
        const auto directory = directory_ / ("sequence-" + std::to_string(seed));
        bool ok = false;
        {
            SequenceRun run(*keys_, directory, seed, steps, coverage);
            ok = run.run();
        }
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        return ok;
    }
};

TEST_F(LedgerPropertySequenceTest, LongRandomSequencesWithManyCrashesAndTornWritesAlwaysRecoverToExactlyWhatWasDurable) {
    const std::uint64_t sequences = env_u64("HY_PROP_SEEDS", 3) * 4;
    const std::uint64_t steps = env_u64("HY_PROP_STEPS", 40);
    const std::uint64_t base = env_u64("HY_PROP_SEED_BASE", 0);
    Coverage coverage;
    for (std::uint64_t s = 0; s < sequences; ++s) {
        const std::uint64_t seed = (base + s) * 7'919ULL + 424'243ULL;
        ASSERT_TRUE(run_sequence(seed, steps, coverage)) << "stopping at the first violation";
    }
    std::cout << "coverage: sequences=" << sequences << " appends=" << coverage.appends << " redeliveries(noop/refused)=" << coverage.redeliveries_noop << "/"
              << coverage.redeliveries_refused << " gapped=" << coverage.gapped_refused << " plain_restarts=" << coverage.plain_restarts
              << " second_restarts=" << coverage.second_restarts << " rotations=" << coverage.rotations << " torn_tails=" << coverage.torn_tails
              << " crashed_fill(lost/kept)=" << coverage.crashed_fill_lost << "/" << coverage.crashed_fill_kept << " crashes_by_point=";
    for (const auto n : coverage.crashes_by_point) std::cout << n << ' ';
    std::cout << '\n';

    // A batch of the default size must reach every kind of step; a smaller one (HY_PROP_SEEDS=0) skips the check.
    if (sequences >= 12 && steps >= 40) {
        EXPECT_GT(coverage.appends, 0U);
        EXPECT_GT(coverage.redeliveries_noop, 0U);
        EXPECT_GT(coverage.redeliveries_refused, 0U);
        EXPECT_GT(coverage.gapped_refused, 0U);
        EXPECT_GT(coverage.plain_restarts, 0U);
        EXPECT_GT(coverage.rotations, 0U);
        EXPECT_GT(coverage.torn_tails, 0U);
        EXPECT_GT(coverage.crashed_fill_lost, 0U);
        EXPECT_GT(coverage.crashed_fill_kept, 0U);
        for (const auto n : coverage.crashes_by_point) EXPECT_GT(n, 0U);
    }
}

}  // namespace
