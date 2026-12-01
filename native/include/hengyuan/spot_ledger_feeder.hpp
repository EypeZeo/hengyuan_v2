// SPDX-License-Identifier: proprietary
// spot_ledger_feeder.hpp -- LEDGER-01: the observer that feeds execution reports into the durable spot ledger.
//
// It plugs into drain_user_data_events() as a UserDataFillTap and so sees every execution report before
// any filter. Three facts shape it:
//   * the order context (scales, side, symbol id) lives in the live OrderFillContext only while the order
//     is in flight, but a fill can arrive after that. The feeder therefore copies an order's context into
//     its own table the first time it sees a report for the order, and keeps it;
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

    [[nodiscard]] const SpotLedgerFeederStats& stats() const noexcept { return stats_; }
    // Every fill seen so far is either posted or a recognised redelivery.
    [[nodiscard]] bool clean() const noexcept {
        return stats_.not_converted == 0 && stats_.rejected == 0 && stats_.unconfirmed == 0;
    }
    // The store can still take appends.
    [[nodiscard]] bool healthy() const noexcept {
        return stats_.unconfirmed == 0 && store_.status() == DurableLedgerStatus::Ready;
    }

    void on_report(const UserDataWsEvent& ev) noexcept {
        if (ev.kind != UserDataEventKind::ExecutionReport) return;
        if (cache_.find(ev.coid.view()) == nullptr) {
            if (const auto* live = live_.find(ev.coid.view()); live != nullptr) {
                (void)cache_.track(ev.coid.view(), live->symbol_id, live->side, live->price_scale, live->qty_scale,
                                   live->quote_scale, live->intended_qty_ticks, std::string_view(live->cancel_symbol));
            }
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
