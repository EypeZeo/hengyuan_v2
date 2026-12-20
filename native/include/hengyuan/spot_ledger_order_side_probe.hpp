// SPDX-License-Identifier: proprietary
// spot_ledger_order_side_probe.hpp -- LEDGER-01: the source of order-side evidence the reconcile gate asks (spot_ledger_order_side.hpp).
//
// For every order that may still fill (the feeder's retained orders no report has closed), it takes the order's record from the reconcile tracker,
// asks the exchange for its state through the QueryPort (the read-only REST order query of the private client -- independent of the user-data stream)
// and sets the filled quantity the exchange reports next to what the ledger posted for the order. It reads; it writes nothing, the tracker and the
// ledger included.
//
// Fail closed in the evidence's own direction: any order that cannot be asked or is not answered Found, an order the tracker does not hold, more orders
// than the query budget, an order the feeder cannot convert -- each makes the evidence incomplete, and incomplete evidence classifies as NoEvidence
// (the gate's BalanceMismatch, exactly what it said before this existed).
//
// COST AND THREAD: the queries are blocking REST calls and are made only when the gate has found a difference, at most once per compared snapshot, at
// most `max_queries` of them. The caller is the thread that owns the tracker; in the preflight harness that is the one loop that runs both halves of
// the pipeline, which already makes blocking REST calls (the account fetch, the order polls). The probe keeps counters with `mutable` because the
// source contract is const; it is single-threaded like the gate.

#pragma once

#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/order_tracker.hpp>
#include <hengyuan/spot_ledger_feeder.hpp>
#include <hengyuan/spot_ledger_order_side.hpp>

#include <cstddef>
#include <cstdint>

namespace hy {

// Orders the probe will ask about in one round. A round that would need more is not started: the evidence is incomplete.
inline constexpr std::size_t kOrderSideMaxQueries = 8;

class SpotLedgerOrderSideProbe {
public:
    SpotLedgerOrderSideProbe(const SpotLedgerFeeder& feeder, const OrderTracker& tracker, QueryPort query_port,
                             std::size_t max_queries = kOrderSideMaxQueries) noexcept
        : feeder_(feeder), tracker_(tracker), query_port_(query_port), max_queries_(max_queries) {}

    SpotLedgerOrderSideProbe(const SpotLedgerOrderSideProbe&) = delete;
    SpotLedgerOrderSideProbe& operator=(const SpotLedgerOrderSideProbe&) = delete;

    [[nodiscard]] OrderSideSource source() const noexcept { return OrderSideSource{this, &SpotLedgerOrderSideProbe::trampoline}; }

    [[nodiscard]] std::uint64_t rounds() const noexcept { return rounds_; }
    [[nodiscard]] std::uint64_t queries() const noexcept { return queries_; }
    [[nodiscard]] std::uint64_t unanswered() const noexcept { return unanswered_; }
    // What the most recent round saw, for a run on a real exchange that ends in NoEvidence and has to say why.
    struct LastRound {
        std::size_t open{0};            // orders the feeder says may still fill
        std::size_t answered{0};        // of those, the ones that produced an evidence line
        std::size_t asked{0};           // queries sent in the round
        int first_unanswered_outcome{-1};  // QueryOutcome of the first query that did not produce a line (-1: none)
        bool feeder_complete{true};
        bool port_valid{true};
        bool over_capacity{false};
        bool first_coid_empty{false};     // the first order asked had no client order id (the client refuses it unsent)
        bool first_symbol_empty{false};   // ... or no symbol in its rules snapshot (likewise)
    };
    [[nodiscard]] const LastRound& last_round() const noexcept { return last_; }

    // The source contract: always true; a caller reads `complete`.
    bool collect(OrderSideEvidence& out) const noexcept {
        out = OrderSideEvidence{};
        ++rounds_;
        last_ = LastRound{};
        bool open_complete = true;
        const std::size_t open = feeder_.open_orders(open_complete);
        last_.open = open;
        last_.feeder_complete = open_complete;
        last_.port_valid = query_port_.is_valid();
        out.complete = open_complete && query_port_.is_valid();
        if (open == 0 || !out.complete) return true;
        if (open > max_queries_ || open > out.orders.size()) {
            out.complete = false;
            last_.over_capacity = true;
            return true;
        }
        std::size_t answered = 0;
        tracker_.for_each_active_record([&](const OrderRecord& record) {
            const std::string_view coid = record.client_order_id.view();
            if (!feeder_.may_still_fill(coid) || out.count >= out.orders.size()) return;
            ++queries_;
            if (last_.asked == 0) {
                last_.first_coid_empty = coid.empty();
                last_.first_symbol_empty = record.rules_snapshot_at_submit.symbol[0] == '\0';
            }
            ++last_.asked;
            const QueryResult result = query_port_.call(OrderExpectation::from(record));
            if (result.outcome != QueryOutcome::Found || result.filled_qty_ticks < 0) {
                ++unanswered_;
                if (last_.first_unanswered_outcome < 0) last_.first_unanswered_outcome = static_cast<int>(result.outcome);
                return;
            }
            const std::int64_t exchange_order_id = result.exchange_order_id > 0 ? result.exchange_order_id : record.exchange_order_id;
            if (!feeder_.order_side_entry(coid, exchange_order_id, result.filled_qty_ticks, record.rules_snapshot_at_submit.qty_scale,
                                          out.orders[out.count])) {
                ++unanswered_;
                if (last_.first_unanswered_outcome < 0) last_.first_unanswered_outcome = 100;  // no evidence line could be built from the answer
                return;
            }
            ++out.count;
            ++answered;
        });
        // An order the feeder says may still fill and the tracker does not hold, or one that was not answered, leaves the evidence incomplete.
        last_.answered = answered;
        if (answered != open) out.complete = false;
        return true;
    }

private:
    static bool trampoline(const void* self, OrderSideEvidence& out) noexcept {
        return static_cast<const SpotLedgerOrderSideProbe*>(self)->collect(out);
    }

    const SpotLedgerFeeder& feeder_;
    const OrderTracker& tracker_;
    QueryPort query_port_;
    std::size_t max_queries_;
    mutable std::uint64_t rounds_{0};
    mutable std::uint64_t queries_{0};
    mutable std::uint64_t unanswered_{0};
    mutable LastRound last_{};
};

}  // namespace hy
