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
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/spot_ledger_feed.hpp>
#include <hengyuan/spot_ledger_inflight_bounds.hpp>
#include <hengyuan/spot_ledger_order_side.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
    std::uint64_t evicted{0};            // orders released from the table: closed, nothing of them held by the ledger any more
    std::uint64_t retired_refused{0};    // a fill of an order the ledger retired and the table released (a redelivery): not posted, not an anomaly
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

    // Orders whose context the feeder holds (never more than kMaxInFlight).
    [[nodiscard]] std::size_t retained() const noexcept { return cache_.count(); }

    // The exchange order ids that may still receive fills, for closing a ledger epoch: every order `live` still tracks, and every retained order
    // no report has closed yet. False (`count` and `out` not to be used) when one of those cannot be named -- an order `live` tracks that neither
    // `live` nor a report gave an exchange id for (it may be one the ledger holds under an id this feeder never saw), or more ids than `out` holds.
    // Orders `live` tracks that the feeder does not retain are resolved from `live` alone.
    [[nodiscard]] bool collect_live_orders(std::span<std::int64_t> out, std::size_t& count) const noexcept {
        count = 0;
        bool complete = true;
        live_.for_each([&](std::string_view coid, const OrderFillContextEntry& entry) {
            std::int64_t id = entry.exchange_order_id;
            if (id <= 0) {
                if (const Meta* m = find_meta(coid); m != nullptr) id = m->exchange_order_id;
            }
            if (id <= 0 || !add_id(out, count, id)) complete = false;
        });
        for (std::size_t i = 0; i < meta_count_; ++i) {
            if (!meta_[i].closed && meta_[i].exchange_order_id > 0 && !add_id(out, count, meta_[i].exchange_order_id)) complete = false;
        }
        return complete;
    }

    // The reconcile gate's way to ask what the orders that may still fill could account for (spot_ledger_inflight_bounds.hpp). The feeder must outlive it.
    [[nodiscard]] InFlightBoundsSource bounds_source() const noexcept {
        return InFlightBoundsSource{this, &SpotLedgerFeeder::bounds_trampoline};
    }

    // One bound per retained order no report has closed yet: its sides, assets and the quantity the ledger has not posted for it yet. `complete` is
    // false when some order that may still fill cannot be bounded: one `live` tracks that the feeder does not retain, a quantity of 0 (unknown), a symbol
    // the feeder has no identity for, or a scale beyond the balance scale. The return value is always true (the source contract); a caller reads `complete`.
    bool collect_in_flight_bounds(InFlightFillBounds& out) const noexcept {
        out = InFlightFillBounds{};
        live_.for_each([&](std::string_view coid, const OrderFillContextEntry&) {
            if (find_meta(coid) == nullptr) out.complete = false;
        });
        for (std::size_t i = 0; i < meta_count_; ++i) {
            const Meta& m = meta_[i];
            if (m.closed) continue;
            const OrderFillContextEntry* entry = cache_.find(std::string_view(m.coid));
            const SpotSymbolIdentity* identity = entry != nullptr ? find_identity(entry->symbol_id) : nullptr;
            std::int64_t intended = 0;
            if (entry == nullptr || identity == nullptr || entry->intended_qty_ticks <= 0 ||
                !inflight_qty_to_balance_ticks(entry->intended_qty_ticks, entry->qty_scale, intended) || out.count >= out.orders.size()) {
                out.complete = false;
                continue;
            }
            std::int64_t posted = 0;
            if (m.exchange_order_id > 0 && !posted_qty_balance_ticks(m.exchange_order_id, entry->qty_scale, posted)) {
                out.complete = false;
                continue;
            }
            InFlightFillBound& b = out.orders[out.count++];
            std::memcpy(b.base, identity->base_asset, sizeof(b.base));
            std::memcpy(b.quote, identity->quote_asset, sizeof(b.quote));
            b.side = entry->side;
            b.max_base_ticks = intended > posted ? intended - posted : 0;
        }
        return true;
    }

    // The order side (spot_ledger_order_side.hpp). The orders that may still fill, as a source of evidence has to cover them: retained and not closed by
    // a report. `complete` is false when `live` tracks an order the feeder does not retain (that one cannot be covered either).
    [[nodiscard]] std::size_t open_orders(bool& complete) const noexcept {
        complete = true;
        live_.for_each([&](std::string_view coid, const OrderFillContextEntry&) {
            if (find_meta(coid) == nullptr) complete = false;
        });
        std::size_t open = 0;
        for (std::size_t i = 0; i < meta_count_; ++i) {
            if (!meta_[i].closed) ++open;
        }
        return open;
    }
    [[nodiscard]] bool may_still_fill(std::string_view coid) const noexcept {
        const Meta* m = find_meta(coid);
        return m != nullptr && !m->closed;
    }

    // The retained orders no report has closed, by client order id, in table order. `fn` must not call back into the feeder's mutating members.
    template <typename Fn>
    void for_each_open_order(Fn&& fn) const {
        for (std::size_t i = 0; i < meta_count_; ++i) {
            if (!meta_[i].closed) fn(std::string_view(meta_[i].coid));
        }
    }

    // What the exchange can be asked about an order the reconcile table does not hold (its submit response was already FILLED, so it never entered
    // the table; the retained context is all that is left of it). Built only from what the order was sent with: client order id, the symbol's name
    // (from the identity), side, the three scales, and the price and quantity sent -- the same fields the REST answer is matched against
    // (binance_private_rest.hpp parse_spot_order_observation), which is not relaxed for this caller. False (`out` untouched) when any of them is
    // unknown: no identity for the symbol, a price or quantity of 0. A query that could not be matched would only be
    // Inconclusive; this refuses it before it is sent. `exchange_order_id` is the id a report gave the order, 0 when none did.
    [[nodiscard]] bool expectation_for(std::string_view coid, OrderExpectation& out, std::int64_t& exchange_order_id) const noexcept {
        const Meta* m = find_meta(coid);
        const OrderFillContextEntry* entry = m != nullptr ? cache_.find(coid) : nullptr;
        const SpotSymbolIdentity* identity = entry != nullptr ? find_identity(entry->symbol_id) : nullptr;
        if (entry == nullptr || identity == nullptr || coid.empty() || coid.size() > kClientOrderIdLen) return false;
        if (entry->intended_price_ticks <= 0 || entry->intended_qty_ticks <= 0) return false;
        if (identity->symbol[0] == '\0' || identity->symbol[kSymbolNameLen - 1] != '\0') return false;
        OrderExpectation expectation{};
        std::memcpy(expectation.client_order_id.id, coid.data(), coid.size());
        expectation.symbol_id = entry->symbol_id;
        expectation.side = entry->side;
        expectation.order_type = entry->order_type;
        expectation.intended_price_ticks = entry->intended_price_ticks;
        expectation.intended_qty_ticks = entry->intended_qty_ticks;
        std::memcpy(expectation.rules_snapshot_at_submit.symbol, identity->symbol, sizeof(identity->symbol));
        expectation.rules_snapshot_at_submit.price_scale = entry->price_scale;
        expectation.rules_snapshot_at_submit.qty_scale = entry->qty_scale;
        expectation.rules_snapshot_at_submit.quote_scale = entry->quote_scale;
        out = expectation;
        exchange_order_id = m->exchange_order_id;
        return true;
    }

    // One order's line of the evidence: what the exchange's own record says it filled (`exchange_filled_qty_ticks`, in `qty_scale`; the exchange order id
    // is the one that record carries) next to what the ledger's current epoch holds for it, both in balance ticks. False when the feeder does not retain
    // the order, has no identity for its symbol, the scales disagree with the ones it retained, or a quantity does not convert.
    [[nodiscard]] bool order_side_entry(std::string_view coid, std::int64_t exchange_order_id, std::int64_t exchange_filled_qty_ticks,
                                        std::uint8_t qty_scale, OrderSideEntry& out) const noexcept {
        out = OrderSideEntry{};
        const OrderFillContextEntry* entry = cache_.find(coid);
        const SpotSymbolIdentity* identity = entry != nullptr ? find_identity(entry->symbol_id) : nullptr;
        if (entry == nullptr || identity == nullptr || exchange_order_id <= 0 || entry->qty_scale != qty_scale) return false;
        std::int64_t exchange_ticks = 0;
        std::int64_t posted_ticks = 0;
        if (!inflight_qty_to_balance_ticks(exchange_filled_qty_ticks, qty_scale, exchange_ticks) ||
            !posted_qty_balance_ticks(exchange_order_id, qty_scale, posted_ticks)) {
            return false;
        }
        std::memcpy(out.base, identity->base_asset, sizeof(out.base));
        std::memcpy(out.quote, identity->quote_asset, sizeof(out.quote));
        out.side = entry->side;
        out.exchange_filled_ticks = exchange_ticks;
        out.ledger_filled_ticks = posted_ticks;
        return true;
    }

    // Closed orders `live` does not track: what a rotation can still turn into room.
    [[nodiscard]] std::size_t closed_untracked() const noexcept {
        std::size_t n = 0;
        for (std::size_t i = 0; i < meta_count_; ++i) {
            if (meta_[i].closed && live_.find(std::string_view(meta_[i].coid)) == nullptr) ++n;
        }
        return n;
    }

    // Releases every retained order that is closed, is not tracked by `live`, and is not held by the ledger's current epoch (never posted, or
    // retired by a rotation). A closed order the ledger still holds stays: a redelivery of one of its fills must still convert and be recognised.
    // Returns how many were released.
    std::size_t evict_closed() noexcept {
        std::size_t released = 0;
        for (std::size_t i = meta_count_; i-- > 0;) {
            const Meta& m = meta_[i];
            if (!m.closed) continue;
            const std::string_view coid(m.coid);
            if (live_.find(coid) != nullptr) continue;
            if (m.exchange_order_id > 0 && store_.projection().has_order(m.exchange_order_id)) continue;
            cache_.remove(coid);
            meta_[i] = meta_[meta_count_ - 1];
            meta_[meta_count_ - 1] = Meta{};
            --meta_count_;
            ++stats_.evicted;
            ++released;
        }
        return released;
    }

    void on_report(const UserDataWsEvent& ev) noexcept {
        if (ev.kind != UserDataEventKind::ExecutionReport) return;
        if (cache_.find(ev.coid.view()) == nullptr) {
            if (const auto* live = live_.find(ev.coid.view()); live != nullptr) retain(ev.coid.view(), *live);
        }
        note_report(ev);
        if (ev.exec_type != ExecutionType::Trade || ev.trade_id < 0) return;
        ++stats_.trades_seen;
        const auto outcome = feed_user_data_fill(store_, cache_, symbols_, ev);
        if (outcome.conversion != SpotFeedResult::Converted) {
            if (outcome.conversion == SpotFeedResult::UnknownOrder && ev.exchange_order_id > 0 &&
                store_.projection().is_fenced(ev.exchange_order_id)) {
                ++stats_.retired_refused;  // the order was closed and retired; this is a fill it already had, delivered again
                return;
            }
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
        // The table holds kMaxInFlight orders and releases one only through evict_closed() (spot_ledger_session_rotation.hpp calls it): a run that
        // registers more orders than that, with none closed and released, loses the context of the rest. That is counted, never silent, and makes
        // clean() false; an order already retained is not a drop.
        const bool kept = cache_.track(coid, order.symbol_id, order.side, order.price_scale, order.qty_scale,
                                       order.quote_scale, order.intended_qty_ticks, std::string_view(order.cancel_symbol),
                                       order.intended_price_ticks, order.order_type);
        if (!kept && cache_.find(coid) == nullptr) {
            ++stats_.context_dropped;
        } else if (kept && meta_count_ < meta_.size()) {
            Meta& m = meta_[meta_count_++];
            m = Meta{};
            std::memcpy(m.coid, coid.data(), coid.size());
        }
    }

    // What the reports say about an order: its exchange id, and that it is closed (a final status). Nothing else is inferred.
    void note_report(const UserDataWsEvent& ev) noexcept {
        Meta* m = find_meta(ev.coid.view());
        if (m == nullptr) return;
        if (ev.exchange_order_id > 0) m->exchange_order_id = ev.exchange_order_id;
        if (ev.order_status_known && is_terminal(ev.order_status)) m->closed = true;
    }

    [[nodiscard]] const SpotSymbolIdentity* find_identity(std::uint32_t symbol_id) const noexcept {
        for (const SpotSymbolIdentity& identity : symbols_) {
            if (identity.symbol_id == symbol_id) return &identity;
        }
        return nullptr;
    }

    // What the ledger's current epoch holds for an order, in balance ticks; 0 for one it does not hold (never posted, or retired).
    [[nodiscard]] bool posted_qty_balance_ticks(std::int64_t exchange_order_id, std::uint8_t qty_scale, std::int64_t& out) const noexcept {
        out = 0;
        const auto& projection = store_.projection();
        for (std::size_t i = 0; i < projection.order_count(); ++i) {
            SpotLedgerProjection::OrderView view{};
            if (!projection.order_at(i, view) || view.exchange_order_id != exchange_order_id) continue;
            return inflight_qty_to_balance_ticks(view.cumulative_filled_qty_ticks, qty_scale, out);
        }
        return true;
    }

    static bool bounds_trampoline(const void* self, InFlightFillBounds& out) noexcept {
        return static_cast<const SpotLedgerFeeder*>(self)->collect_in_flight_bounds(out);
    }

    struct Meta {
        char coid[kClientOrderIdLen + 1]{};
        std::int64_t exchange_order_id{0};  // from the first report that carried one
        bool closed{false};                 // a report with a final status was seen: no further fill is expected
    };

    [[nodiscard]] const Meta* find_meta(std::string_view coid) const noexcept {
        for (std::size_t i = 0; i < meta_count_; ++i) {
            if (std::string_view(meta_[i].coid) == coid) return &meta_[i];
        }
        return nullptr;
    }
    [[nodiscard]] Meta* find_meta(std::string_view coid) noexcept {
        return const_cast<Meta*>(static_cast<const SpotLedgerFeeder*>(this)->find_meta(coid));
    }

    [[nodiscard]] static bool add_id(std::span<std::int64_t> out, std::size_t& count, std::int64_t id) noexcept {
        for (std::size_t i = 0; i < count; ++i) {
            if (out[i] == id) return true;
        }
        if (count >= out.size()) return false;
        out[count++] = id;
        return true;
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
    std::array<Meta, kMaxInFlight> meta_{};  // one per order in cache_, same life
    std::size_t meta_count_{0};
    SpotLedgerFeederStats stats_{};
};

}  // namespace hy
