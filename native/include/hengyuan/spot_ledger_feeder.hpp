// SPDX-License-Identifier: proprietary
// spot_ledger_feeder.hpp -- LEDGER-01: the observer that feeds execution reports into the durable spot ledger.
//
// It plugs into drain_user_data_events() as a UserDataFillTap and so sees every execution report before
// any filter. Three facts shape it:
//   * the order context (scales, side, symbol id) lives in the live OrderFillContext only while the order
//     is in flight, but a fill can arrive after that -- and a REST response can be FILLED before the first
//     WS report. The feeder therefore observes OrderFillContext registration and keeps its own copy; the
//     report-time lookup is only a fallback for an order that predates the observer;
//   * every counter that is not "posted" or "already applied" is an anomaly the operator must be able to
//     see: a report that could not be converted, one the projection refused, one whose append was not
//     confirmed. Nothing is retried or guessed;
//   * the append is synchronous (fsync) and runs on the draining thread. That is acceptable for the
//     preflight harness, which never submits a real order, and is the number P2-004 still has to budget.
//
// Not copyable or movable: the tap holds a pointer to it.

#pragma once

#include <hengyuan/binance_user_data_event.hpp>
#include <hengyuan/order_fill_context.hpp>
#include <hengyuan/spot_ledger_feed.hpp>

#include <cstdint>
#include <span>
#include <string_view>

namespace hy {

struct SpotLedgerFeederStats {
    std::uint64_t trades_seen{0};        // execution reports that were TRADE fills
    std::uint64_t posted{0};             // appended to the WAL
    std::uint64_t already_applied{0};    // redeliveries of a fill already posted
    std::uint64_t not_converted{0};      // refused by the conversion (unknown order or symbol, bad number, ...)
    std::uint64_t rejected{0};           // converted, but the projection refused it (gap, conflict, capacity of orders)
    std::uint64_t unconfirmed{0};        // the append was not confirmed durable
    std::uint64_t context_dropped{0};    // an order's context could not be retained (the feeder's table is full): its later fills cannot be converted
    SpotFeedResult last_conversion_failure{SpotFeedResult::Converted};
    LedgerAppendResult last_append_failure{LedgerAppendResult::Applied};
};

class SpotLedgerFeeder {
public:
    SpotLedgerFeeder(DurableSpotLedgerStore& store, const OrderFillContext& live_orders,
                     std::span<const SpotSymbolIdentity> symbols) noexcept
        : store_(store), live_(live_orders), symbols_(symbols) {}

    SpotLedgerFeeder(const SpotLedgerFeeder&) = delete;
    SpotLedgerFeeder& operator=(const SpotLedgerFeeder&) = delete;
    SpotLedgerFeeder(SpotLedgerFeeder&&) = delete;
    SpotLedgerFeeder& operator=(SpotLedgerFeeder&&) = delete;

    [[nodiscard]] UserDataFillTap tap() noexcept { return UserDataFillTap{&SpotLedgerFeeder::trampoline, this}; }
    // Install on the live OrderFillContext before startup recovery or any submission. In particular,
    // a REST response may already be FILLED before the first WS execution report is drained; waiting
    // for that report to copy the live entry would then be too late.
    [[nodiscard]] OrderFillTrackTap track_tap() noexcept { return OrderFillTrackTap{this, &SpotLedgerFeeder::track_trampoline}; }

    [[nodiscard]] const SpotLedgerFeederStats& stats() const noexcept { return stats_; }
    // Every fill seen so far is either posted or a recognised redelivery.
    [[nodiscard]] bool clean() const noexcept {
        return stats_.not_converted == 0 && stats_.rejected == 0 && stats_.unconfirmed == 0 && stats_.context_dropped == 0;
    }
    // The store can still take appends.
    [[nodiscard]] bool healthy() const noexcept {
        return stats_.unconfirmed == 0 && store_.status() == DurableLedgerStatus::Ready;
    }

    void on_report(const UserDataWsEvent& ev) noexcept {
        if (ev.kind != UserDataEventKind::ExecutionReport) return;
        if (cache_.find(ev.coid.view()) == nullptr) {
            if (const auto* live = live_.find(ev.coid.view()); live != nullptr) retain(ev.coid.view(), *live);
        }
        if (ev.exec_type != ExecutionType::Trade || ev.trade_id < 0) return;
        ++stats_.trades_seen;
        const auto outcome = feed_user_data_fill(store_, cache_, symbols_, ev);
        if (outcome.conversion != SpotFeedResult::Converted) {
            ++stats_.not_converted;
            stats_.last_conversion_failure = outcome.conversion;
            return;
        }
        switch (outcome.append) {
            case LedgerAppendResult::Applied: ++stats_.posted; break;
            case LedgerAppendResult::AlreadyApplied: ++stats_.already_applied; break;
            case LedgerAppendResult::Rejected:
                ++stats_.rejected;
                stats_.last_append_failure = outcome.append;
                break;
            case LedgerAppendResult::WriteUnconfirmed:
            case LedgerAppendResult::CrashInjected:
            case LedgerAppendResult::CapacityExceeded:
            case LedgerAppendResult::Corrupt:
                ++stats_.unconfirmed;
                stats_.last_append_failure = outcome.append;
                break;
        }
    }

private:
    void retain(std::string_view coid, const OrderFillContextEntry& order) noexcept {
        // The table holds kMaxInFlight orders and never evicts: a run that registers more orders than that loses the context of the rest. That is counted,
        // never silent, and makes clean() false; an order already retained is not a drop.
        const bool kept = cache_.track(coid, order.symbol_id, order.side, order.price_scale, order.qty_scale,
                                       order.quote_scale, order.intended_qty_ticks, std::string_view(order.cancel_symbol));
        if (!kept && cache_.find(coid) == nullptr) ++stats_.context_dropped;
    }

    static void track_trampoline(void* self, std::string_view coid, const OrderFillContextEntry& order) noexcept {
        static_cast<SpotLedgerFeeder*>(self)->retain(coid, order);
    }

    static void trampoline(void* self, const UserDataWsEvent& ev) noexcept {
        static_cast<SpotLedgerFeeder*>(self)->on_report(ev);
    }

    DurableSpotLedgerStore& store_;
    const OrderFillContext& live_;
    std::span<const SpotSymbolIdentity> symbols_;
    OrderFillContext cache_;
    SpotLedgerFeederStats stats_{};
};

}  // namespace hy
