// SPDX-License-Identifier: proprietary
// LEDGER-01 property tests (docs/LEDGER_PROPERTY_TESTS_PROGRESS.md), milestone 1: the single-crash matrix.
//
// The matrix is every LedgerCrashPoint (and "no crash" as the control) against every write operation the store has: a first fill of a new order, a later
// fill of an order already posted, a redelivery, a refused (gapped) fill, the opening snapshot, and an epoch rotation. Each cell runs on a history the
// seed generates (orders, partial fills, three symbols, fees in four different assets), arms the crash, runs the operation, throws the store away as a
// dead process would leave it, recovers, and then holds the store to a model written separately from the code under test (test_helpers/ledger_property_rig.hpp):
//   * what recovered is exactly what the model says is durable -- balances per asset, the posted orders' progress, the event count, the WAL sequence, the
//     fences; recovering again changes nothing (idempotent);
//   * an operation whose crash point it never reaches is not changed by the armed point: it completes as it would with no crash;
//   * after recovery everything delivered again is no-op or refused, never posted twice, and the store still takes the next fill.
//
// Deterministic: a seed fixes the history, the operation and its arguments; a failure prints the seed and the steps. HY_PROP_SEEDS (seeds per cell,
// default 3) and HY_PROP_SEED_BASE (first seed, default 0) scale it up for a soak run; CI runs the default.
#include <hengyuan/durable_spot_ledger.hpp>
#include "test_helpers/ledger_property_rig.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace {

using namespace ledger_prop;

enum class Op : std::uint8_t { AppendNewOrder, AppendNextFill, AppendRedelivery, AppendGapped, RecordOpening, RotateEpoch };
constexpr Op kOps[] = {Op::AppendNewOrder, Op::AppendNextFill, Op::AppendRedelivery, Op::AppendGapped, Op::RecordOpening, Op::RotateEpoch};
constexpr hy::LedgerCrashPoint kPoints[] = {
    hy::LedgerCrashPoint::None,
    hy::LedgerCrashPoint::BeforeWalAppend,
    hy::LedgerCrashPoint::AfterWalAppendBeforeTip,
    hy::LedgerCrashPoint::AfterWalTipBeforeProjection,
    hy::LedgerCrashPoint::AfterProjectionBeforeCheckpoint,
    hy::LedgerCrashPoint::AfterCheckpoint,
    hy::LedgerCrashPoint::BeforeSeedCommit,
    hy::LedgerCrashPoint::AfterSeedCommit,
};

const char* op_name(Op op) {
    switch (op) {
        case Op::AppendNewOrder: return "append_new_order";
        case Op::AppendNextFill: return "append_next_fill";
        case Op::AppendRedelivery: return "append_redelivery";
        case Op::AppendGapped: return "append_gapped";
        case Op::RecordOpening: return "record_opening";
        case Op::RotateEpoch: return "rotate_epoch";
    }
    return "?";
}

const char* point_name(hy::LedgerCrashPoint point) {
    switch (point) {
        case hy::LedgerCrashPoint::None: return "none";
        case hy::LedgerCrashPoint::BeforeWalAppend: return "before_wal_append";
        case hy::LedgerCrashPoint::AfterWalAppendBeforeTip: return "after_wal_append_before_tip";
        case hy::LedgerCrashPoint::AfterWalTipBeforeProjection: return "after_wal_tip_before_projection";
        case hy::LedgerCrashPoint::AfterProjectionBeforeCheckpoint: return "after_projection_before_checkpoint";
        case hy::LedgerCrashPoint::AfterCheckpoint: return "after_checkpoint";
        case hy::LedgerCrashPoint::BeforeSeedCommit: return "before_seed_commit";
        case hy::LedgerCrashPoint::AfterSeedCommit: return "after_seed_commit";
    }
    return "?";
}

bool is_append_point(hy::LedgerCrashPoint point) {
    return point == hy::LedgerCrashPoint::BeforeWalAppend || point == hy::LedgerCrashPoint::AfterWalAppendBeforeTip ||
           point == hy::LedgerCrashPoint::AfterWalTipBeforeProjection || point == hy::LedgerCrashPoint::AfterProjectionBeforeCheckpoint ||
           point == hy::LedgerCrashPoint::AfterCheckpoint;
}
bool is_seed_point(hy::LedgerCrashPoint point) {
    return point == hy::LedgerCrashPoint::BeforeSeedCommit || point == hy::LedgerCrashPoint::AfterSeedCommit;
}

// Which crash points an operation can reach. A redelivery and a refused fill return before the first one; recording an opening has none; a rotation has only
// the two around the seed's commit; an append has the five between "before the frame" and "after the checkpoint".
bool reachable(hy::LedgerCrashPoint point, Op op) {
    switch (op) {
        case Op::AppendNewOrder:
        case Op::AppendNextFill: return is_append_point(point);
        case Op::RotateEpoch: return is_seed_point(point);
        case Op::AppendRedelivery:
        case Op::AppendGapped:
        case Op::RecordOpening: return false;
    }
    return false;
}

class Cell : public Rig {
public:
    Cell(hy::KeyRing& keys, std::filesystem::path directory, std::uint64_t seed, hy::LedgerCrashPoint point, Op op)
        : Rig(keys, std::move(directory), seed, std::string("point=") + point_name(point) + " op=" + op_name(op)), point_(point), op_(op) {}

    // True when every check held (a failure has been reported with the seed and the steps).
    bool run() {
        auto& rng = generator.rng;
        if (!open_store()) return fail("the first recover() failed");
        step(std::string("cell point=") + point_name(point_) + " op=" + op_name(op_));

        if (op_ != Op::RecordOpening) {
            if (store->record_opening_snapshot(opening_snapshot()) != hy::OpeningRecordResult::Recorded) return fail("the opening snapshot was not recorded");
            model.opening_recorded = true;
            const std::int64_t fills = rng.range(1, 12);
            for (std::int64_t i = 0; i < fills; ++i) {
                const bool fresh = generator.orders.empty() || (generator.orders.size() < 10 && rng.chance(45));
                const hy::CanonicalSpotExecution event =
                    fresh ? generator.next_event(generator.new_order()) : generator.next_event(generator.orders[rng.pick(generator.orders.size())]);
                if (!append_expect(event, hy::LedgerAppendResult::Applied, "prefix")) return false;
                durable(event);
            }
        }
        if (!matches("before the operation")) return false;

        hy::CanonicalSpotExecution pending{};
        std::vector<std::int64_t> live;
        prepare(pending, live);

        const bool crash = reachable(point_, op_);
        hy::DurableSpotLedgerTestHooks::crash_at(point_);
        const bool performed = perform(pending, live, crash);
        hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::None);
        if (!performed) return false;

        if (!crash && !matches("live, after an operation no crash point touched")) return false;
        const std::uint64_t live_hash = store->projection().state_hash();
        if (!restart("after the operation")) return false;
        if (!crash && store->projection().state_hash() != live_hash) return fail("recovery changed the state of a store that had not crashed");

        // Recovery is idempotent.
        const std::uint64_t first_hash = store->projection().state_hash();
        const std::uint64_t first_sequence = store->wal_sequence();
        if (!restart("a second recovery")) return false;
        if (store->projection().state_hash() != first_hash || store->wal_sequence() != first_sequence) return fail("a second recover() changed the state");

        return continue_after_recovery(pending);
    }

private:
    // Builds the operation's argument from the model's state (nothing is posted yet).
    void prepare(hy::CanonicalSpotExecution& pending, std::vector<std::int64_t>& live) {
        auto& rng = generator.rng;
        switch (op_) {
            case Op::AppendNewOrder: pending = generator.next_event(generator.new_order()); break;
            case Op::AppendNextFill: pending = generator.next_event(generator.orders[rng.pick(generator.orders.size())]); break;
            case Op::AppendRedelivery: pending = model.all_events[rng.pick(model.all_events.size())]; break;
            case Op::AppendGapped: {
                if (rng.chance(50)) {
                    pending = generator.next_event(generator.orders[rng.pick(generator.orders.size())]);
                    pending.cumulative_filled_qty_ticks += pending.last_fill_qty_ticks;  // the report skipped a fill: its cumulative does not advance by exactly this one
                } else {
                    // The same trade id as one already posted, with different content.
                    pending = model.all_events[rng.pick(model.all_events.size())];
                    ++pending.commission_ticks;
                    if (pending.commission_scale == 0) {
                        pending.commission_scale = 8;
                        set_text(pending.commission_asset, "BNB");
                    }
                }
                break;
            }
            case Op::RecordOpening: break;
            case Op::RotateEpoch: {
                for (const auto id : model.held_ids()) {
                    if (rng.chance(30)) live.push_back(id);
                }
                break;
            }
        }
    }

    // Runs it, with the crash armed, and applies to the model what the store durably did.
    bool perform(const hy::CanonicalSpotExecution& pending, const std::vector<std::int64_t>& live, bool crash) {
        switch (op_) {
            case Op::AppendNewOrder:
            case Op::AppendNextFill: {
                const auto result = store->append_execution(pending);
                step(std::string("append -> ") + std::to_string(static_cast<unsigned>(result)));
                if (crash) {
                    if (result != hy::LedgerAppendResult::CrashInjected) return fail("an append that reaches the armed crash point did not crash");
                    if (point_ != hy::LedgerCrashPoint::BeforeWalAppend) durable(pending);  // the frame was fsynced before every later point
                } else {
                    if (result != hy::LedgerAppendResult::Applied) return fail("an append no crash point touched was not Applied");
                    durable(pending);
                }
                return true;
            }
            case Op::AppendRedelivery: {
                const auto result = store->append_execution(pending);
                step(std::string("redelivery -> ") + std::to_string(static_cast<unsigned>(result)));
                return result == hy::LedgerAppendResult::AlreadyApplied || fail("a redelivered fill was not AlreadyApplied");
            }
            case Op::AppendGapped: {
                const auto result = store->append_execution(pending);
                step(std::string("gapped -> ") + std::to_string(static_cast<unsigned>(result)));
                return result == hy::LedgerAppendResult::Rejected || fail("a gapped or conflicting fill was not Rejected");
            }
            case Op::RecordOpening: {
                const auto result = store->record_opening_snapshot(opening_snapshot());
                step(std::string("record_opening -> ") + std::to_string(static_cast<unsigned>(result)));
                if (result != hy::OpeningRecordResult::Recorded) return fail("the opening snapshot was not recorded");
                model.opening_recorded = true;
                return true;
            }
            case Op::RotateEpoch: {
                const std::span<const std::int64_t> ids(live.data(), live.size());
                const auto result = store->rotate_epoch(ids, kNow);
                step(std::string("rotate -> ") + std::to_string(static_cast<unsigned>(result)));
                if (crash) {
                    if (result != hy::RotationResult::CrashInjected) return fail("a rotation that reaches the armed crash point did not crash");
                    if (point_ == hy::LedgerCrashPoint::AfterSeedCommit) model.rotate(live);  // the seed is the commit point
                } else {
                    if (result != hy::RotationResult::Rotated) return fail("a rotation no crash point touched was not Rotated");
                    model.rotate(live);
                }
                return true;
            }
        }
        return false;
    }

    // After recovery: the crashed operation delivered again, old reports delivered again, and one more fill.
    bool continue_after_recovery(const hy::CanonicalSpotExecution& pending) {
        auto& rng = generator.rng;
        const bool is_append = op_ == Op::AppendNewOrder || op_ == Op::AppendNextFill;
        if (is_append) {
            const bool was_durable = model.contains(pending);
            if (!append_expect(pending, was_durable ? hy::LedgerAppendResult::AlreadyApplied : hy::LedgerAppendResult::Applied, "the crashed fill delivered again")) return false;
            if (!was_durable) durable(pending);
        }
        for (int i = 0; i < 3 && !model.all_events.empty(); ++i) {
            const hy::CanonicalSpotExecution old = model.all_events[rng.pick(model.all_events.size())];
            if (!append_expect(old, expected_for_old_report(old), "an old report delivered again")) return false;
        }
        if (!matches("after the redeliveries")) return false;

        std::vector<const OrderGen*> open;
        for (const auto& gen : generator.orders) {
            const auto found = model.orders.find(gen.order_id);
            if (found != model.orders.end() && found->second.held) open.push_back(&gen);
        }
        const hy::CanonicalSpotExecution fresh =
            (!open.empty() && rng.chance(60)) ? generator.next_event(*open[rng.pick(open.size())]) : generator.next_event(generator.new_order());
        if (!append_expect(fresh, hy::LedgerAppendResult::Applied, "one more fill")) return false;
        durable(fresh);
        return restart("after one more fill");
    }

    hy::LedgerCrashPoint point_;
    Op op_;
};

class LedgerPropertyTest : public RigFixture {
protected:
    // Runs one cell in its own directory, which is removed when it is done (a soak run would otherwise fill the disk).
    bool run_cell(std::uint64_t seed, hy::LedgerCrashPoint point, Op op) {
        const auto directory = directory_ / ("cell-" + std::to_string(seed) + "-" + std::to_string(static_cast<unsigned>(point)) + "-" + std::to_string(static_cast<unsigned>(op)));
        bool ok = false;
        {
            Cell cell(*keys_, directory, seed, point, op);
            ok = cell.run();
        }
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        return ok;
    }
};

TEST_F(LedgerPropertyTest, EveryCrashPointMeetsEveryWriteOperationAndTheStoreRecoversToExactlyWhatWasDurable) {
    const std::uint64_t seeds = env_u64("HY_PROP_SEEDS", 3);
    const std::uint64_t base = env_u64("HY_PROP_SEED_BASE", 0);
    std::uint64_t cells = 0;
    std::uint64_t crashed_cells = 0;
    for (const auto point : kPoints) {
        for (const auto op : kOps) {
            for (std::uint64_t s = 0; s < seeds; ++s) {
                // One seed per (point, op, s): the same seed against another cell is a different history, on purpose.
                const std::uint64_t seed = (base + s) * 1'000'003ULL + static_cast<std::uint64_t>(point) * 101ULL + static_cast<std::uint64_t>(op) * 13ULL + 1ULL;
                ++cells;
                if (reachable(point, op)) ++crashed_cells;
                ASSERT_TRUE(run_cell(seed, point, op)) << "stopping at the first violation";
            }
        }
    }
    // The matrix really did crash things: 5 append points x 2 appending operations + 2 seed points x 1 rotation, per seed.
    EXPECT_EQ(crashed_cells, 12 * seeds);
    EXPECT_EQ(cells, 8 * 6 * seeds);
}

}  // namespace
