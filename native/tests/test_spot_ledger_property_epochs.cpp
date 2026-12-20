// SPDX-License-Identifier: proprietary
// LEDGER-01 property tests (docs/LEDGER_PROPERTY_TESTS_PROGRESS.md), milestone 3: epoch rotation x crashes (invariant I4).
//
// Long random sequences like milestone 2, but biased toward the epoch boundary. A rotation is attempted cleanly, with a crash before the next epoch's
// seed is committed, with a crash right after it, immediately after a restart (the rotation a process makes first thing after it started), and on an
// epoch that holds nothing. The model decides what must have happened: a rotation that crashed before the seed commit left the old epoch exactly as it
// was (and the same rotation then succeeds); one that crashed after it is completed by recover(), with the balances carried, the live orders keeping
// their progress, every other order fenced, and the events of the new epoch starting from zero. Closed epochs are never touched again: their WAL bytes,
// captured the moment they were closed, must be identical at the end.
//
// Deterministic: a seed fixes the whole sequence; a failure prints the seed and every step. HY_PROP_SEEDS scales the number of sequences (4 per unit,
// default 3 -> 12), HY_PROP_STEPS the length (default 50), HY_PROP_SEED_BASE the first seed (default 0).
#include <hengyuan/durable_spot_ledger.hpp>
#include "test_helpers/ledger_property_rig.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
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

struct Coverage {
    std::uint64_t appends{0};
    std::uint64_t appends_after_rotation{0};  // appends made in an epoch above 0
    std::uint64_t clean_rotations{0};
    std::uint64_t crash_before_seed{0};
    std::uint64_t crash_after_seed{0};
    std::uint64_t startup_rotations{0};
    std::uint64_t empty_epoch_refusals{0};
    std::uint64_t append_crashes{0};
    std::uint64_t torn_tails_after_rotation{0};
    std::uint64_t redeliveries_refused{0};
    std::uint64_t plain_restarts{0};
    std::uint64_t closed_epoch_checks{0};
    std::uint64_t highest_epoch{0};
};

// False when the file cannot be opened (on Windows a file the store holds open cannot be read).
bool read_file(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

class EpochRun : public Rig {
public:
    EpochRun(hy::KeyRing& keys, std::filesystem::path directory, std::uint64_t seed, std::uint64_t steps, Coverage& coverage)
        : Rig(keys, std::move(directory), seed, "epochs"), steps_(steps), coverage_(coverage) {}

    bool run() {
        auto& rng = generator.rng;
        if (!open_store()) return fail("the first recover() failed");
        if (store->record_opening_snapshot(opening_snapshot()) != hy::OpeningRecordResult::Recorded) return fail("the opening snapshot was not recorded");
        model.opening_recorded = true;

        for (std::uint64_t i = 0; i < steps_; ++i) {
            const std::int64_t roll = rng.range(0, 99);
            step("step " + std::to_string(i) + " roll=" + std::to_string(roll) + " epoch=" + std::to_string(model.epoch));
            bool ok = true;
            if (roll < 40) {
                ok = ordinary_append();
            } else if (roll < 46) {
                ok = redelivery();
            } else if (roll < 50) {
                ok = gapped();
            } else if (roll < 54) {
                ++coverage_.plain_restarts;
                ok = restart("after a plain restart");
            } else if (roll < 66) {
                ok = clean_rotation();
            } else if (roll < 78) {
                ok = crashing_rotation();
            } else if (roll < 84) {
                ok = startup_rotation();
            } else {
                ok = crashing_append();
            }
            if (!ok) return false;
            if (!closed_epochs_unchanged()) return false;
        }

        for (const auto& old : std::vector<hy::CanonicalSpotExecution>(model.all_events)) {
            if (!append_expect(old, expected_for_old_report(old), "final redelivery")) return false;
        }
        if (!matches("after the final redeliveries")) return false;
        if (!restart("after the final restart")) return false;
        coverage_.highest_epoch = std::max(coverage_.highest_epoch, model.epoch);
        return closed_epochs_unchanged();
    }

private:
    struct Closed {
        std::uint64_t epoch;
        std::string wal_bytes;
    };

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

    std::vector<std::int64_t> random_live_set() {
        std::vector<std::int64_t> live;
        for (const auto id : model.held_ids()) {
            if (generator.rng.chance(35)) live.push_back(id);
        }
        return live;
    }

    std::string current_wal() const { return hy::DurableSpotLedgerStore::wal_path(audit_path(), model.epoch); }

    // The WAL of the current epoch as it stands before a rotation. The store holds the file open (a platform may not let it be read), so half the time the
    // store is dropped and recovered first, which a restart before a rotation is anyway; otherwise the bytes are read after the rotation, when the epoch
    // is closed and released (that variant cannot see what the rotation itself did to the old WAL).
    bool capture_before(bool& have, std::string& bytes) {
        have = generator.rng.chance(50);
        if (!have) return true;
        store.reset();
        if (!read_file(current_wal(), bytes)) return fail("the WAL of the epoch about to be closed cannot be read");
        return restart("after reading the WAL before a rotation");
    }

    // Called once a rotation is known to have committed: the epoch just closed must stay as it is from here on.
    bool close_current_epoch(bool have, std::string bytes) {
        if (!have && !read_file(current_wal(), bytes)) return fail("the WAL of the closed epoch cannot be read");
        closed_.push_back({model.epoch, std::move(bytes)});
        return true;
    }

    bool closed_epochs_unchanged() {
        for (const auto& closed : closed_) {
            ++coverage_.closed_epoch_checks;
            std::string now;
            if (!read_file(hy::DurableSpotLedgerStore::wal_path(audit_path(), closed.epoch), now)) {
                return fail("the WAL of the closed epoch " + std::to_string(closed.epoch) + " cannot be read");
            }
            if (now != closed.wal_bytes) return fail("the WAL of the closed epoch " + std::to_string(closed.epoch) + " changed after its rotation");
        }
        return true;
    }

    bool ordinary_append() {
        const auto event = fresh_event();
        if (!append_expect(event, hy::LedgerAppendResult::Applied, "append")) return false;
        durable(event);
        ++coverage_.appends;
        if (model.epoch > 0) ++coverage_.appends_after_rotation;
        return true;
    }

    bool redelivery() {
        if (model.all_events.empty()) return true;
        const auto old = model.all_events[generator.rng.pick(model.all_events.size())];
        if (!model.contains(old)) ++coverage_.redeliveries_refused;
        return append_expect(old, expected_for_old_report(old), "redelivery");
    }

    bool gapped() {
        const auto held = model.held_ids();
        if (held.empty()) return true;
        const std::int64_t id = held[generator.rng.pick(held.size())];
        for (const auto& gen : generator.orders) {
            if (gen.order_id != id) continue;
            auto event = generator.next_event(gen);
            event.cumulative_filled_qty_ticks += event.last_fill_qty_ticks;
            return append_expect(event, hy::LedgerAppendResult::Rejected, "gapped fill");
        }
        return true;
    }

    // A rotation of an epoch that holds nothing is refused and changes nothing.
    bool empty_epoch_is_refused() {
        const std::uint64_t hash = store->projection().state_hash();
        const auto result = store->rotate_epoch(std::span<const std::int64_t>{}, kNow);
        step("rotate on an empty epoch -> " + std::to_string(static_cast<unsigned>(result)));
        if (result != hy::RotationResult::EmptyEpoch) return fail("a rotation of an empty epoch was not refused as EmptyEpoch");
        ++coverage_.empty_epoch_refusals;
        if (store->projection().state_hash() != hash) return fail("a refused rotation changed the state");
        return matches("after a refused rotation");
    }

    bool clean_rotation() {
        if (model.events.empty()) return empty_epoch_is_refused();
        const auto live = random_live_set();
        bool have = false;
        std::string before;
        if (!capture_before(have, before)) return false;
        const std::span<const std::int64_t> ids(live.data(), live.size());
        const auto result = store->rotate_epoch(ids, kNow);
        step("rotate -> " + std::to_string(static_cast<unsigned>(result)));
        if (result != hy::RotationResult::Rotated) return fail("a rotation with nothing in the way was not Rotated");
        if (!close_current_epoch(have, std::move(before))) return false;
        model.rotate(live);
        ++coverage_.clean_rotations;
        if (!matches("after a rotation")) return false;
        return generator.rng.chance(50) ? restart("after a rotation and a restart") : true;
    }

    // The process starts, and the first thing it does is rotate.
    bool startup_rotation() {
        ++coverage_.plain_restarts;
        if (!restart("before a startup rotation")) return false;
        if (model.events.empty()) return empty_epoch_is_refused();
        ++coverage_.startup_rotations;
        return clean_rotation();
    }

    bool crashing_rotation() {
        if (model.events.empty()) return empty_epoch_is_refused();
        auto& rng = generator.rng;
        const bool after_commit = rng.chance(50);
        const auto live = random_live_set();
        const std::span<const std::int64_t> ids(live.data(), live.size());
        bool have = false;
        std::string before;
        if (!capture_before(have, before)) return false;
        const auto point = after_commit ? hy::LedgerCrashPoint::AfterSeedCommit : hy::LedgerCrashPoint::BeforeSeedCommit;
        step(std::string("rotation crashes ") + (after_commit ? "after" : "before") + " the seed commit");
        hy::DurableSpotLedgerTestHooks::crash_at(point);
        const auto result = store->rotate_epoch(ids, kNow);
        hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::None);
        if (result != hy::RotationResult::CrashInjected) return fail("a rotation that reaches the armed crash point did not crash");

        if (after_commit) {
            ++coverage_.crash_after_seed;
            const std::uint64_t closing = model.epoch;
            model.rotate(live);  // the seed is the commit point: recover() finds the new epoch
            if (!restart("after a crash following the seed commit")) return false;
            std::string closed_bytes = std::move(before);
            if (!have && !read_file(hy::DurableSpotLedgerStore::wal_path(audit_path(), closing), closed_bytes)) return fail("the WAL of the closed epoch cannot be read");
            closed_.push_back({closing, std::move(closed_bytes)});
            if (generator.rng.chance(40) && !restart("a second recovery of the new epoch")) return false;
            // The new epoch holds nothing yet, so rotating it again is refused.
            return empty_epoch_is_refused();
        }
        ++coverage_.crash_before_seed;
        if (!restart("after a crash before the seed commit")) return false;  // still the old epoch, whole
        // The same rotation, tried again, goes through.
        const auto retry = store->rotate_epoch(ids, kNow);
        step("the same rotation again -> " + std::to_string(static_cast<unsigned>(retry)));
        if (retry != hy::RotationResult::Rotated) return fail("the rotation tried again after an uncommitted crash was not Rotated");
        if (!close_current_epoch(have, std::move(before))) return false;
        model.rotate(live);
        return matches("after the rotation tried again");
    }

    bool crashing_append() {
        auto& rng = generator.rng;
        const hy::LedgerCrashPoint point = kAppendPoints[rng.pick(sizeof(kAppendPoints) / sizeof(kAppendPoints[0]))];
        const auto event = fresh_event();
        step(std::string("append crashes at point ") + std::to_string(static_cast<unsigned>(point)));
        hy::DurableSpotLedgerTestHooks::crash_at(point);
        const auto result = store->append_execution(event);
        hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::None);
        if (result != hy::LedgerAppendResult::CrashInjected) return fail("an append that reaches the armed crash point did not crash");
        ++coverage_.append_crashes;

        const bool torn = point == hy::LedgerCrashPoint::AfterWalAppendBeforeTip && rng.chance(40);
        std::uint64_t torn_bytes = 0;
        if (torn) {
            store.reset();
            const std::string wal = current_wal();
            const std::uintmax_t size = std::filesystem::file_size(wal);
            const std::uintmax_t cut = static_cast<std::uintmax_t>(rng.range(1, static_cast<std::int64_t>(hy::kSpotLedgerFrameSize) - 1));
            std::filesystem::resize_file(wal, size - cut);
            torn_bytes = hy::kSpotLedgerFrameSize - static_cast<std::uint64_t>(cut);
            if (model.epoch > 0) ++coverage_.torn_tails_after_rotation;
            step("torn: the last frame loses " + std::to_string(cut) + " bytes");
        } else if (point != hy::LedgerCrashPoint::BeforeWalAppend) {
            durable(event);
        }

        if (!restart("after a crash")) return false;
        if (torn && store->recovered_torn_bytes() != torn_bytes) {
            return fail("recovery discarded " + std::to_string(store->recovered_torn_bytes()) + " torn bytes, expected " + std::to_string(torn_bytes));
        }
        if (!torn && store->recovered_torn_bytes() != 0) return fail("recovery found torn bytes after a crash that tore nothing");

        const bool was_durable = model.contains(event);
        if (!append_expect(event, was_durable ? hy::LedgerAppendResult::AlreadyApplied : hy::LedgerAppendResult::Applied, "the crashed fill delivered again")) return false;
        if (!was_durable) durable(event);
        return true;
    }

    std::uint64_t steps_;
    Coverage& coverage_;
    std::vector<Closed> closed_;
};

class LedgerPropertyEpochTest : public RigFixture {
protected:
    bool run_sequence(std::uint64_t seed, std::uint64_t steps, Coverage& coverage) {
        const auto directory = directory_ / ("epochs-" + std::to_string(seed));
        bool ok = false;
        {
            EpochRun run(*keys_, directory, seed, steps, coverage);
            ok = run.run();
        }
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        return ok;
    }
};

TEST_F(LedgerPropertyEpochTest, RotationsWithCrashesBeforeAndAfterTheSeedCommitCarryEverythingOverAndNeverTouchAClosedEpoch) {
    const std::uint64_t sequences = env_u64("HY_PROP_SEEDS", 3) * 4;
    const std::uint64_t steps = env_u64("HY_PROP_STEPS", 50);
    const std::uint64_t base = env_u64("HY_PROP_SEED_BASE", 0);
    Coverage coverage;
    for (std::uint64_t s = 0; s < sequences; ++s) {
        const std::uint64_t seed = (base + s) * 104'729ULL + 1'299'709ULL;
        ASSERT_TRUE(run_sequence(seed, steps, coverage)) << "stopping at the first violation";
    }
    std::cout << "coverage: sequences=" << sequences << " appends=" << coverage.appends << " appends_after_rotation=" << coverage.appends_after_rotation
              << " clean_rotations=" << coverage.clean_rotations << " crash_before_seed=" << coverage.crash_before_seed
              << " crash_after_seed=" << coverage.crash_after_seed << " startup_rotations=" << coverage.startup_rotations
              << " empty_epoch_refusals=" << coverage.empty_epoch_refusals << " append_crashes=" << coverage.append_crashes
              << " torn_tails_after_rotation=" << coverage.torn_tails_after_rotation << " redeliveries_refused=" << coverage.redeliveries_refused
              << " plain_restarts=" << coverage.plain_restarts << " closed_epoch_checks=" << coverage.closed_epoch_checks
              << " highest_epoch=" << coverage.highest_epoch << '\n';

    if (sequences >= 12 && steps >= 50) {
        EXPECT_GT(coverage.appends_after_rotation, 0U);
        EXPECT_GT(coverage.clean_rotations, 0U);
        EXPECT_GT(coverage.crash_before_seed, 0U);
        EXPECT_GT(coverage.crash_after_seed, 0U);
        EXPECT_GT(coverage.startup_rotations, 0U);
        EXPECT_GT(coverage.empty_epoch_refusals, 0U);
        EXPECT_GT(coverage.append_crashes, 0U);
        EXPECT_GT(coverage.torn_tails_after_rotation, 0U);
        EXPECT_GT(coverage.redeliveries_refused, 0U);
        EXPECT_GT(coverage.closed_epoch_checks, 0U);
        EXPECT_GE(coverage.highest_epoch, 3U);
    }
}

}  // namespace
