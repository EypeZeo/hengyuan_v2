// SPDX-License-Identifier: proprietary
// LEDGER-01 property tests (docs/LEDGER_PROPERTY_TESTS_PROGRESS.md), milestone 4: the reconcile gate (spot_ledger_reconcile_gate.hpp).
//
// Invariant I6, from the header's own words: "The ledger is never touched. A snapshot is only ever compared with what the ledger already holds -- no balance
// is read back into it, and no difference is absorbed", and "Fail closed ... Only a comparison that came out consistent opens it". So, for a random
// interleaving of fills the ledger books, snapshots the exchange would answer (some of them off the ledger by a deposit, a missed fill, a rounding tick),
// clock jumps and calls to update(), with and without a source for the order side:
//  - the gate is Verified only through a comparison that found every asset within one tick of "opening + what the ledger holds" -- the model works that
//    figure out itself (its own sums, not the reconciler's), and a comparison that finds a difference leaves the gate Blocked, never Verified;
//  - a snapshot that was fetched before the ledger last changed is never compared (the model checks that the ledger had the very event count it had when the
//    snapshot was fetched), is counted once as a deferral, and a change no snapshot has answered for kReconcileMaxDeferMs closes the gate;
//  - an unhealthy ledger closes the gate at once; no snapshot at all verifies nothing;
//  - the ledger is untouched by the gate: after every update() its WAL sequence, event count, balances, order progress and state hash are those of the model
//    (Rig::matches()), whatever the snapshots and the order-side evidence said.
// Without an order-side source the whole state machine (state, reason, return value, comparison and deferral counters) is held to a model of the documented
// rules; with one, the reason of a block may be any of the three the header lists for a difference, and the rest is held as above.
//
// Deterministic: a seed fixes the whole sequence; a failure prints the seed and every step. HY_PROP_SEEDS scales the number of sequences (4 per unit, default
// 3 -> 12), HY_PROP_STEPS the length (default 80), HY_PROP_SEED_BASE the first seed (default 0).
#include <hengyuan/spot_ledger_reconcile_gate.hpp>
#include "test_helpers/ledger_property_rig.hpp"

#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

using namespace ledger_prop;

constexpr std::size_t kMaxHeldOrders = 14;

// The opening snapshot of the rig (ledger_property_rig.hpp): USDT 10000, BNB 1 free and 5 ticks locked.
std::int64_t opening_total(const std::string& asset) {
    if (asset == "USDT") return 10'000 * kOne;
    if (asset == "BNB") return kOne + 5;
    return 0;
}

struct Coverage {
    std::uint64_t updates{0};
    std::uint64_t compared_consistent{0};
    std::uint64_t compared_difference{0};
    std::uint64_t within_tick_noise{0};
    std::uint64_t deferred{0};
    std::uint64_t same_stamp_skips{0};
    std::uint64_t unhealthy{0};
    std::uint64_t no_snapshot{0};
    std::uint64_t behind_ledger{0};
    std::uint64_t order_side_queries{0};
    std::uint64_t reopened_after_block{0};
};

// The evidence an order-side source answers with: random, because the property says what the gate may never do with it, not what it does.
struct RandomEvidence {
    Rng* rng{nullptr};
    static bool answer(const void* self, hy::OrderSideEvidence& out) noexcept {
        auto* me = const_cast<RandomEvidence*>(static_cast<const RandomEvidence*>(self));
        if (me->rng->chance(15)) return false;
        out = hy::OrderSideEvidence{};
        out.count = static_cast<std::size_t>(me->rng->range(0, 3));
        out.complete = me->rng->chance(80);
        for (std::size_t i = 0; i < out.count; ++i) {
            const SymbolSpec& spec = kSymbols[me->rng->pick(kSymbolCount)];
            set_text(out.orders[i].base, spec.base);
            set_text(out.orders[i].quote, spec.quote);
            out.orders[i].side = me->rng->chance(50) ? hy::OrderSide::Buy : hy::OrderSide::Sell;
            out.orders[i].ledger_filled_ticks = me->rng->range(0, 5) * kOne;
            out.orders[i].exchange_filled_ticks = out.orders[i].ledger_filled_ticks + me->rng->range(-1, 4) * kOne;
        }
        return true;
    }
};

struct Fetched {
    hy::AccountSnapshot snapshot{};
    std::int64_t stamp{0};
    std::uint64_t events_at_fetch{0};
};

class GateRun : public Rig {
public:
    GateRun(hy::KeyRing& keys, std::filesystem::path directory, std::uint64_t seed, std::uint64_t steps, bool with_order_side, Coverage& coverage)
        : Rig(keys, std::move(directory), seed, with_order_side ? "gate+order-side" : "gate"), steps_(steps), with_order_side_(with_order_side), coverage_(coverage) {}

    bool run() {
        auto& rng = generator.rng;
        evidence_.rng = &rng;
        if (!open_store()) return fail("the first recover() failed");
        if (store->record_opening_snapshot(opening_snapshot()) != hy::OpeningRecordResult::Recorded) return fail("the opening snapshot was not recorded");
        model.opening_recorded = true;

        // The gate's first look: it only records the ledger it finds, and a gate that compared nothing blocks.
        if (!update_step(false, true)) return false;
        if (!gate_.blocks_risk_increase() || gate_.state() != hy::ReconcileGateState::Unverified) return fail("a gate that compared nothing does not block");

        for (std::uint64_t i = 0; i < steps_; ++i) {
            step("step " + std::to_string(i) + " now=" + std::to_string(now_));
            if (rng.chance(35)) {
                const std::int64_t fills = rng.range(1, 2);
                for (std::int64_t k = 0; k < fills; ++k) {
                    if (!post_fill()) return false;
                }
            }
            if (rng.chance(8)) world_drifts();
            if (rng.chance(50)) fetch();
            advance_clock();
            if (rng.chance(85)) {
                const bool give_snapshot = have_fetched_ && rng.chance(88);
                if (!update_step(give_snapshot, !rng.chance(8))) return false;
            }
            advance_clock();
        }
        return matches("at the end");
    }

private:
    void advance_clock() {
        auto& rng = generator.rng;
        now_ += rng.chance(6) ? rng.range(25'000, 45'000) : rng.range(1, 400);
    }

    bool post_fill() {
        auto& rng = generator.rng;
        const auto held = model.held_ids();
        OrderGen gen{};
        if (held.empty() || (held.size() < kMaxHeldOrders && rng.chance(30))) {
            gen = generator.new_order();
        } else {
            const std::int64_t id = held[rng.pick(held.size())];
            for (const auto& g : generator.orders) {
                if (g.order_id == id) gen = g;
            }
        }
        const auto e = generator.next_event(gen);
        if (!append_expect(e, hy::LedgerAppendResult::Applied, "fill")) return false;
        durable(e);
        return true;
    }

    // The exchange's balances move off the ledger: a deposit, a withdrawal, a fill the ledger never got. Sometimes an operator explains it.
    void world_drifts() {
        auto& rng = generator.rng;
        if (rng.chance(30)) {
            for (auto& d : drift_) d = 0;
            step("the difference is explained");
            return;
        }
        static constexpr std::int64_t kSizes[] = {2, -2, 7, -7, 12'345'678, -12'345'678, 1'000'000'000};
        drift_[rng.pick(kAssetCount)] += kSizes[rng.pick(sizeof(kSizes) / sizeof(kSizes[0]))];
        step("the exchange's balances drift off the ledger");
    }

    // What the exchange answers at this moment: opening + what the ledger holds + any drift + at most a tick of noise, never negative. The model's own sums.
    void fetch() {
        auto& rng = generator.rng;
        std::vector<hy::AssetBalanceInput> inputs;
        std::vector<std::string> names;
        bool noise_used = false;
        for (std::size_t a = 0; a < kAssetCount; ++a) {
            const std::string asset = kAllAssets[a];
            std::int64_t total = opening_total(asset) + model.balance(asset) + drift_[a];
            if (rng.chance(30)) {
                total += rng.chance(50) ? 1 : -1;
                noise_used = true;
            }
            if (total < 0) total = 0;
            if (total == 0 && rng.chance(60)) continue;  // an asset the exchange does not list is zero
            names.push_back(asset);
            inputs.push_back(hy::AssetBalanceInput{names.back(), 0, 0});
            const std::int64_t locked = total > 10 && rng.chance(30) ? rng.range(1, 10) : 0;
            inputs.back().free_ticks = total - locked;
            inputs.back().locked_ticks = locked;
        }
        // The names must outlive the inputs: rebuild the views over the stable strings.
        for (std::size_t i = 0; i < inputs.size(); ++i) inputs[i].name = names[i];
        latest_ = Fetched{};
        latest_.stamp = now_;
        latest_.events_at_fetch = model.events.size();
        if (hy::make_account_snapshot(now_, true, inputs, latest_.snapshot) != hy::AccountSnapshotError::None) {
            fail("the model could not build its own snapshot");
            have_fetched_ = false;
            return;
        }
        have_fetched_ = true;
        if (noise_used) ++coverage_.within_tick_noise;
        step("fetch a snapshot stamped " + std::to_string(now_));
        advance_clock();
    }

    // The model's verdict on a snapshot against the ledger now: every asset within one tick of opening + ledger.
    bool consistent(const hy::AccountSnapshot& snapshot) const {
        for (const char* asset : kAllAssets) {
            std::int64_t have = 0;
            if (const auto* balance = snapshot.find(asset); balance != nullptr) (void)balance->total(have);
            const std::int64_t want = opening_total(asset) + model.balance(asset);
            const std::int64_t diff = have - want;
            if (diff > 1 || diff < -1) return false;
        }
        return true;
    }

    bool update_step(bool give_snapshot, bool healthy) {
        ++coverage_.updates;
        const hy::AccountSnapshot* snapshot = give_snapshot ? &latest_.snapshot : nullptr;
        const hy::ReconcileGateState before_state = gate_.state();
        const hy::ReconcileGateReason before_reason = gate_.reason();
        const std::uint64_t before_comparisons = gate_.comparisons();
        const std::uint64_t before_deferrals = gate_.deferrals();
        const std::uint64_t before_queries = gate_.order_side_queries();
        const std::uint64_t wal_before = store->wal_sequence();
        const std::uint64_t hash_before = store->projection().state_hash();
        const std::size_t events_before = store->projection().event_count();

        // ---- the model's expectation (strict mode) ----
        hy::ReconcileGateState want_state = before_state;
        hy::ReconcileGateReason want_reason = before_reason;
        bool want_compare = false;
        bool want_deferral = false;
        bool want_behind = false;
        if (!healthy) {
            want_state = hy::ReconcileGateState::Blocked;
            want_reason = hy::ReconcileGateReason::LedgerUnhealthy;
            ++coverage_.unhealthy;
        } else {
            const std::uint64_t events = model.events.size();
            if (!events_known_) {
                events_known_ = true;
                events_seen_ = events;
            } else if (events != events_seen_) {
                events_seen_ = events;
                last_change_ = now_;
                if (!pending_) {
                    pending_ = true;
                    pending_since_ = now_;
                }
            }
            if (snapshot != nullptr) {
                const std::int64_t stamp = latest_.stamp;
                const bool already = compared_any_ && stamp == last_stamp_;
                if (!already && stamp <= last_change_ && stamp != last_deferred_stamp_) {
                    last_deferred_stamp_ = stamp;
                    want_deferral = true;
                }
                if (already || stamp <= last_change_) {
                    if (!already) ++coverage_.deferred;
                    if (already) ++coverage_.same_stamp_skips;
                    if (pending_ && now_ - pending_since_ > hy::kReconcileMaxDeferMs) {
                        want_state = hy::ReconcileGateState::Blocked;
                        want_reason = hy::ReconcileGateReason::SnapshotBehindLedger;
                        want_behind = true;
                    }
                } else {
                    want_compare = true;
                    compared_any_ = true;
                    last_stamp_ = stamp;
                    pending_ = false;
                    want_consistent_ = consistent(*snapshot);
                    if (want_consistent_) {
                        want_state = hy::ReconcileGateState::Verified;
                        want_reason = hy::ReconcileGateReason::None;
                    } else {
                        want_state = hy::ReconcileGateState::Blocked;
                        want_reason = hy::ReconcileGateReason::BalanceMismatch;
                    }
                }
            } else {
                ++coverage_.no_snapshot;
            }
        }
        if (want_compare && latest_.events_at_fetch != model.events.size()) {
            return fail("a snapshot fetched before the ledger changed was compared (the model's own bookkeeping says it had " +
                        std::to_string(latest_.events_at_fetch) + " events when fetched, the ledger has " + std::to_string(model.events.size()) + ")");
        }
        (void)want_behind;

        step(std::string("update: snapshot=") + (give_snapshot ? std::to_string(latest_.stamp) : std::string("none")) + " healthy=" + (healthy ? "yes" : "no"));
        const bool changed = gate_.update(*store, snapshot, healthy, now_, hy::InFlightBoundsSource{}, with_order_side_ ? source_ : hy::OrderSideSource{});

        // ---- the gate's answer against it ----
        const bool compared = gate_.comparisons() != before_comparisons;
        if (compared != want_compare) {
            return fail(std::string("the gate ") + (compared ? "compared" : "did not compare") + " a snapshot, the model says it " + (want_compare ? "does" : "does not"));
        }
        if (gate_.deferrals() - before_deferrals != (want_deferral ? 1U : 0U)) return fail("the deferral count differs from the model's");
        if (gate_.blocks_risk_increase() != (gate_.state() != hy::ReconcileGateState::Verified)) return fail("blocks_risk_increase() disagrees with the state");
        if (gate_.state() == hy::ReconcileGateState::Verified && gate_.reason() != hy::ReconcileGateReason::None) return fail("Verified with a reason");
        if (changed != (gate_.state() != before_state || gate_.reason() != before_reason)) return fail("update() does not report a change of state or reason correctly");
        if (gate_.state() == hy::ReconcileGateState::Verified && !compared && before_state != hy::ReconcileGateState::Verified) {
            return fail("the gate opened without a comparison");
        }
        if (compared && want_consistent_ != (gate_.state() == hy::ReconcileGateState::Verified)) {
            return fail(std::string("a comparison that found ") + (want_consistent_ ? "no difference" : "a difference") + " left the gate " +
                        hy::reconcile_gate_state_name(gate_.state()));
        }
        if (compared) {
            ++(want_consistent_ ? coverage_.compared_consistent : coverage_.compared_difference);
            if (want_consistent_ && (before_state == hy::ReconcileGateState::Blocked)) ++coverage_.reopened_after_block;
        }
        const std::uint64_t queries = gate_.order_side_queries() - before_queries;
        if (compared && !want_consistent_ && with_order_side_) {
            if (queries != 1) return fail("a difference was not put to the order side exactly once");
            coverage_.order_side_queries += queries;
        } else if (queries != 0) {
            return fail("the order side was asked although no comparison found a difference");
        }
        if (!with_order_side_) {
            if (gate_.state() != want_state || gate_.reason() != want_reason) {
                return fail(std::string("the gate is ") + hy::reconcile_gate_state_name(gate_.state()) + "/" + hy::reconcile_gate_reason_name(gate_.reason()) +
                            ", the model says " + hy::reconcile_gate_state_name(want_state) + "/" + hy::reconcile_gate_reason_name(want_reason));
            }
            if (want_behind) ++coverage_.behind_ledger;
        } else {
            // With an order side the reason of a block on a difference is one of three; everything else still follows the model.
            if (!healthy && gate_.reason() != hy::ReconcileGateReason::LedgerUnhealthy) return fail("an unhealthy ledger did not close the gate as unhealthy");
            if (compared && !want_consistent_) {
                const auto r = gate_.reason();
                if (gate_.state() != hy::ReconcileGateState::Blocked ||
                    (r != hy::ReconcileGateReason::BalanceMismatch && r != hy::ReconcileGateReason::LedgerBehindOrders && r != hy::ReconcileGateReason::FillNotDelivered)) {
                    return fail("a difference closed the gate with a reason the header does not list for it");
                }
            }
            if (!compared && healthy && before_state != hy::ReconcileGateState::Verified && gate_.state() == hy::ReconcileGateState::Verified) {
                return fail("the gate opened without a comparison");
            }
            if (want_behind && !compared && before_state == hy::ReconcileGateState::Verified && gate_.state() == hy::ReconcileGateState::Verified) {
                return fail("a ledger change no snapshot answered for kReconcileMaxDeferMs did not close the gate");
            }
        }

        // The ledger is never written by the gate.
        if (store->wal_sequence() != wal_before || store->projection().state_hash() != hash_before || store->projection().event_count() != events_before) {
            return fail("update() changed the ledger");
        }
        return matches("after an update");
    }

    static constexpr std::size_t kAssetCount = sizeof(kAllAssets) / sizeof(kAllAssets[0]);

    std::uint64_t steps_;
    bool with_order_side_;
    Coverage& coverage_;
    hy::SpotLedgerReconcileGate gate_;
    RandomEvidence evidence_{};
    hy::OrderSideSource source_{&evidence_, &RandomEvidence::answer};
    std::int64_t now_{100'000};
    std::int64_t drift_[kAssetCount]{};
    Fetched latest_{};
    bool have_fetched_{false};

    // The model of the documented rules (strict mode).
    bool events_known_{false};
    std::uint64_t events_seen_{0};
    std::int64_t last_change_{std::numeric_limits<std::int64_t>::min()};
    bool pending_{false};
    std::int64_t pending_since_{0};
    bool compared_any_{false};
    std::int64_t last_stamp_{0};
    std::int64_t last_deferred_stamp_{0};
    bool want_consistent_{false};
};

class LedgerPropertyGateTest : public RigFixture {
protected:
    bool run_sequence(std::uint64_t seed, std::uint64_t steps, bool with_order_side, Coverage& coverage) {
        const auto directory = directory_ / ("gate-" + std::to_string(seed) + (with_order_side ? "-os" : ""));
        bool ok = false;
        {
            GateRun run(*keys_, directory, seed, steps, with_order_side, coverage);
            ok = run.run();
        }
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        return ok;
    }

    void run_all(bool with_order_side) {
        const std::uint64_t sequences = env_u64("HY_PROP_SEEDS", 3) * 4;
        const std::uint64_t steps = env_u64("HY_PROP_STEPS", 80);
        const std::uint64_t base = env_u64("HY_PROP_SEED_BASE", 0);
        Coverage coverage;
        for (std::uint64_t s = 0; s < sequences; ++s) {
            const std::uint64_t seed = (base + s) * 67'867'967ULL + 122'949'829ULL;
            ASSERT_TRUE(run_sequence(seed, steps, with_order_side, coverage)) << "stopping at the first violation";
        }
        std::cout << "coverage (" << (with_order_side ? "with order side" : "no order side") << "): sequences=" << sequences << " updates=" << coverage.updates
                  << " compared_consistent=" << coverage.compared_consistent << " compared_difference=" << coverage.compared_difference
                  << " within_tick_noise=" << coverage.within_tick_noise << " deferred=" << coverage.deferred << " same_stamp=" << coverage.same_stamp_skips
                  << " unhealthy=" << coverage.unhealthy << " no_snapshot=" << coverage.no_snapshot << " behind_ledger=" << coverage.behind_ledger
                  << " order_side_queries=" << coverage.order_side_queries << " reopened_after_block=" << coverage.reopened_after_block << '\n';
        if (sequences >= 12 && steps >= 80) {
            EXPECT_GT(coverage.compared_consistent, 0U);
            EXPECT_GT(coverage.compared_difference, 0U);
            EXPECT_GT(coverage.within_tick_noise, 0U);
            EXPECT_GT(coverage.deferred, 0U);
            EXPECT_GT(coverage.same_stamp_skips, 0U);
            EXPECT_GT(coverage.unhealthy, 0U);
            EXPECT_GT(coverage.no_snapshot, 0U);
            EXPECT_GT(coverage.reopened_after_block, 0U);
            if (with_order_side) {
                EXPECT_GT(coverage.order_side_queries, 0U);
            } else {
                EXPECT_GT(coverage.behind_ledger, 0U);
            }
        }
    }
};

TEST_F(LedgerPropertyGateTest, TheGateIsVerifiedOnlyThroughAConsistentComparisonAndNeverTouchesTheLedger) { run_all(false); }

TEST_F(LedgerPropertyGateTest, WhateverTheOrderSideSaysADifferenceNeverVerifiesAndTheLedgerIsNeverRewritten) { run_all(true); }

}  // namespace
