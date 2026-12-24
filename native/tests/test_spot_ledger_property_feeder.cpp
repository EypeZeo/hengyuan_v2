// SPDX-License-Identifier: proprietary
// LEDGER-01 property tests (docs/LEDGER_PROPERTY_TESTS_PROGRESS.md), milestone 4: the feeder (spot_ledger_feeder.hpp), driven through the real
// drain_user_data_events() path with a UserDataFillTap and nothing else.
//
// Invariant I5, from the header's own words: "every counter that is not 'posted' or 'already applied' is an anomaly the operator must be able to see: a report
// that could not be converted, one the projection refused, one whose append was not confirmed. Nothing is retried or guessed." So, for a random stream of
// reports, the model knows for each one which bucket it belongs to, and after every drain
//  - every counter of SpotLedgerFeederStats equals the model's, field by field, so every TRADE report is in exactly one bucket and none is swallowed;
//  - clean() is false exactly when a report was not converted, was refused by the projection, was not confirmed, or lost its context;
//  - healthy() is false exactly when an append was not confirmed or the store left Ready;
//  - the ledger holds exactly what the model says (the rig's matches(): balances, order progress, event count, WAL sequence, state hash), so nothing was posted
//    that should not have been, and nothing posted twice.
// The reports: the valid next fill of a tracked order (the order is registered on the live OrderFillContext, which the feeder observes), a redelivery of a posted
// fill, a fill with a gap, a fill of an order nobody registered, a fill with an unreadable number, one whose side contradicts the order, reports that are not
// fills at all (a NEW, a trade id of -1, a balance update), and an append that crashes at a random point (the process then restarts: a new store, a new feeder).
//
// A second property covers the feeder's table (capacity, closing, release): see TableRun below. Its invariants: a registration the table has no room for is one
// context_dropped and makes clean() false; a fill of an order the feeder does not retain is counted as not converted, never posted; a final-status report
// closes an order; evict_closed() releases exactly the closed orders that live no longer tracks and the ledger does not hold.
//
// Deterministic: a seed fixes the whole sequence; a failure prints the seed and every step. HY_PROP_SEEDS scales the number of sequences (4 per unit, default 3
// -> 12; the table property 2 per unit), HY_PROP_STEPS the length (default 40; HY_PROP_TABLE_STEPS for the table property, default 260), HY_PROP_SEED_BASE the
// first seed (default 0).
#include <hengyuan/binance_user_data_event.hpp>
#include <hengyuan/order_fill_context.hpp>
#include <hengyuan/order_lifecycle.hpp>
#include <hengyuan/spot_ledger_feeder.hpp>
#include "test_helpers/ledger_property_rig.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace ledger_prop;

constexpr std::size_t kMaxRegistered = 48;  // below hy::kMaxInFlight (64): no order is dropped for want of room in this property
constexpr hy::LedgerCrashPoint kAppendPoints[] = {
    hy::LedgerCrashPoint::BeforeWalAppend,
    hy::LedgerCrashPoint::AfterWalAppendBeforeTip,
    hy::LedgerCrashPoint::AfterWalTipBeforeProjection,
    hy::LedgerCrashPoint::AfterProjectionBeforeCheckpoint,
    hy::LedgerCrashPoint::AfterCheckpoint,
};

// The model's own decimal text: a whole number of ticks at a scale, written as the exchange writes it (a fixed number of fractional digits).
std::string decimal_text(std::int64_t ticks, unsigned scale) {
    const std::int64_t unit = pow10_small(scale);
    std::string text = std::to_string(ticks / unit);
    if (scale > 0) {
        std::string fraction = std::to_string(ticks % unit);
        text += "." + std::string(scale - fraction.size(), '0') + fraction;
    }
    return text;
}

template <std::size_t N>
void put_text(char (&destination)[N], const std::string& text) {
    std::memset(destination, 0, N);
    std::memcpy(destination, text.data(), text.size() < N ? text.size() : N - 1);
}

// The report the exchange sends for one fill, written from the model's own figures (the text of every number is the model's, not the code under test's).
hy::UserDataWsEvent event_of(const hy::CanonicalSpotExecution& e, bool terminal) {
    hy::UserDataWsEvent ev{};
    ev.kind = hy::UserDataEventKind::ExecutionReport;
    ev.exec_type = hy::ExecutionType::Trade;
    ev.event_time_ms = e.event_time_ms;
    ev.exchange_order_id = e.exchange_order_id;
    ev.trade_id = e.trade_id;
    ev.coid = e.client_order_id;
    ev.side = e.side;
    ev.side_known = true;
    ev.order_status_known = true;
    ev.order_status = terminal ? hy::OrderState::Filled : hy::OrderState::PartialFill;
    put_text(ev.last_qty_raw, decimal_text(e.last_fill_qty_ticks, e.qty_scale));
    put_text(ev.cumulative_filled_qty_raw, decimal_text(e.cumulative_filled_qty_ticks, e.qty_scale));
    put_text(ev.cumulative_quote_qty_raw, decimal_text(e.cumulative_quote_qty_ticks, e.quote_scale));
    put_text(ev.last_price_raw, decimal_text(e.last_price_ticks, e.price_scale));
    if (e.commission_asset[0] != '\0') {
        put_text(ev.commission_raw, decimal_text(e.commission_ticks, e.commission_scale));
        put_text(ev.commission_asset, e.commission_asset);
    }
    return ev;
}

// What the exchange sends when an order ends without a fill: a CANCELED report (not a TRADE: no trade id).
hy::UserDataWsEvent cancel_event_of(const OrderGen& gen) {
    hy::UserDataWsEvent ev{};
    ev.kind = hy::UserDataEventKind::ExecutionReport;
    ev.exec_type = hy::ExecutionType::Canceled;
    ev.exchange_order_id = gen.order_id;
    ev.coid = gen.coid;
    ev.side = gen.side;
    ev.side_known = true;
    ev.order_status_known = true;
    ev.order_status = hy::OrderState::Cancelled;
    return ev;
}

// Registers an order on a live context the way the submit path does (the feeder observes the registration through the context's tap).
bool register_order_on(hy::OrderFillContext& live, const OrderGen& gen) {
    const SymbolSpec& spec = kSymbols[gen.symbol];
    return live.track(gen.coid.view(), spec.id, gen.side, spec.price_scale, spec.qty_scale, spec.quote_scale);
}

void drain_reports(hy::SpotLedgerFeeder& feeder, const std::vector<hy::UserDataWsEvent>& events) {
    const hy::InFlightRegistry in_flight;  // empty: every order is "no longer in flight", which is the case the tap exists for
    hy::UserDataWsEventRing ring;
    for (const auto& ev : events) (void)ring.try_push(ev);
    const auto tap = feeder.tap();
    hy::drain_user_data_events(in_flight, nullptr, ring, 1'000, nullptr, nullptr, nullptr, nullptr, nullptr, &tap);
}

struct Coverage {
    std::uint64_t posted{0};
    std::uint64_t already_applied{0};
    std::uint64_t not_converted_unknown_order{0};
    std::uint64_t not_converted_bad_number{0};
    std::uint64_t not_converted_side{0};
    std::uint64_t rejected{0};
    std::uint64_t ignored_reports{0};
    std::uint64_t unconfirmed{0};
    std::uint64_t restarts{0};
    std::uint64_t batches_over_one{0};
    std::uint64_t terminal_reports{0};
    // the table property
    std::uint64_t dropped{0};
    std::uint64_t not_converted{0};
    std::uint64_t cancels{0};
    std::uint64_t evicted{0};
};

constexpr std::size_t kMaxPostedOrders = 60;  // the ledger holds kLedgerMaxOrders (64) orders per epoch: this property does not exercise that capacity

// The counters the model expects of one feeder instance (a restart makes a new feeder: these start from zero again).
struct Expected {
    std::uint64_t trades_seen{0};
    std::uint64_t posted{0};
    std::uint64_t already_applied{0};
    std::uint64_t not_converted{0};
    std::uint64_t rejected{0};
    std::uint64_t unconfirmed{0};
    hy::SpotFeedResult last_conversion_failure{hy::SpotFeedResult::Converted};
    hy::LedgerAppendResult last_append_failure{hy::LedgerAppendResult::Applied};
};

class FeederRun : public Rig {
public:
    FeederRun(hy::KeyRing& keys, std::filesystem::path directory, std::uint64_t seed, std::uint64_t steps, Coverage& coverage)
        : Rig(keys, std::move(directory), seed, "feeder"), steps_(steps), coverage_(coverage) {
        for (const auto& spec : kSymbols) {
            symbols_.emplace_back();
            (void)hy::make_spot_symbol_identity(spec.id, spec.symbol, spec.base, spec.quote, symbols_.back());
        }
    }

    bool run() {
        auto& rng = generator.rng;
        if (!open_store()) return fail("the first recover() failed");
        if (store->record_opening_snapshot(opening_snapshot()) != hy::OpeningRecordResult::Recorded) return fail("the opening snapshot was not recorded");
        model.opening_recorded = true;
        make_feeder();

        for (std::uint64_t i = 0; i < steps_; ++i) {
            const std::int64_t roll = rng.range(0, 99);
            step("step " + std::to_string(i) + " roll=" + std::to_string(roll));
            const bool ok = roll < 80 ? batch() : (roll < 92 ? crashing_fill() : restart_only());
            if (!ok) return false;
        }
        return counters_match("at the end") && matches("at the end");
    }

private:
    // One report the model has a verdict for.
    struct Planned {
        hy::UserDataWsEvent event;
        enum class Kind { Posted, AlreadyApplied, UnknownOrder, BadNumber, SideMismatch, Gap, Ignored } kind;
        hy::CanonicalSpotExecution fill{};  // for Posted: what the ledger will hold
    };

    // A new process: a new feeder with zero counters and no memory of which orders a report closed. The live context (the submit path's table) is the
    // one thing that survives in this rig, standing for orders the new feeder meets only through a report.
    void make_feeder() {
        live_.set_track_tap();
        feeder_ = std::make_unique<hy::SpotLedgerFeeder>(*store, live_, symbols_);
        live_.set_track_tap(feeder_->track_tap());
        expected_ = Expected{};
        closed_.clear();
    }

    // Registers an order on the live context (the feeder observes the registration), as the submit path does.
    bool register_order(const OrderGen& gen) { return register_order_on(live_, gen); }

    // The next valid fill of a registered order. A new order is registered while the table has room (the feeder's table and the live context both hold
    // kMaxInFlight orders and this run never closes one out of them, so the registrations are capped well below that).
    hy::CanonicalSpotExecution fresh_event(bool& registered_now) {
        auto& rng = generator.rng;
        registered_now = false;
        OrderGen gen{};
        if (registered_.empty() || (registered_.size() < kMaxRegistered && rng.chance(35))) {
            gen = generator.new_order();
            registered_now = register_order(gen);
            if (registered_now) registered_.push_back(gen.order_id);
        } else {
            const std::int64_t id = registered_[rng.pick(registered_.size())];
            for (const auto& g : generator.orders) {
                if (g.order_id == id) gen = g;
            }
        }
        return generator.next_event(gen);
    }

    bool plan_one(Planned& planned) {
        auto& rng = generator.rng;
        const std::int64_t roll = rng.range(0, 99);
        planned.kind = Planned::Kind::Posted;
        if (roll < 45) {
            bool registered = false;
            const auto e = fresh_event(registered);
            const bool terminal = rng.chance(10);
            planned.event = event_of(e, terminal);
            planned.fill = e;
            if (terminal) {
                ++coverage_.terminal_reports;
                closed_.insert(e.exchange_order_id);
            }
            return true;
        }
        if (roll < 58) {  // a redelivery of a fill the ledger holds
            if (model.events.empty()) return false;
            const auto& old = model.events[rng.pick(model.events.size())];
            planned.event = event_of(old, false);
            planned.kind = Planned::Kind::AlreadyApplied;
            return true;
        }
        if (roll < 68) {  // a gap: the report skips a fill
            const auto held = model.held_ids();
            if (held.empty()) return false;
            const std::int64_t id = held[rng.pick(held.size())];
            for (const auto& g : generator.orders) {
                if (g.order_id != id) continue;
                auto e = generator.next_event(g);
                e.cumulative_filled_qty_ticks += e.last_fill_qty_ticks;
                planned.event = event_of(e, false);
                planned.kind = Planned::Kind::Gap;
                return true;
            }
            return false;
        }
        if (roll < 76) {  // an order nobody registered
            OrderGen stranger = generator.new_order();  // generated, but never registered
            const auto e = generator.next_event(stranger);
            planned.event = event_of(e, false);
            planned.kind = Planned::Kind::UnknownOrder;
            return true;
        }
        if (roll < 84) {  // a number that does not read
            bool registered = false;
            const auto e = fresh_event(registered);
            planned.event = event_of(e, false);
            switch (rng.range(0, 3)) {
                case 0: put_text(planned.event.last_qty_raw, "abc"); break;
                case 1: put_text(planned.event.last_price_raw, "1e5"); break;
                case 2: put_text(planned.event.cumulative_filled_qty_raw, ""); break;
                default: put_text(planned.event.cumulative_quote_qty_raw, "-1"); break;
            }
            planned.kind = Planned::Kind::BadNumber;
            return true;
        }
        if (roll < 90) {  // the side contradicts the order's
            bool registered = false;
            const auto e = fresh_event(registered);
            planned.event = event_of(e, false);
            planned.event.side = e.side == hy::OrderSide::Buy ? hy::OrderSide::Sell : hy::OrderSide::Buy;
            planned.kind = Planned::Kind::SideMismatch;
            return true;
        }
        // Not a fill at all.
        bool registered = false;
        const auto e = fresh_event(registered);
        planned.event = event_of(e, false);
        planned.kind = Planned::Kind::Ignored;
        switch (rng.range(0, 2)) {
            case 0: planned.event.exec_type = hy::ExecutionType::New; break;
            case 1: planned.event.trade_id = -1; break;
            default: planned.event.kind = hy::UserDataEventKind::BalanceUpdate; break;
        }
        return true;
    }

    // The ledger and the model take a fill that is about to be posted; a state that cannot be reached by a plan that failed is not touched.
    void expect_planned(const Planned& planned) {
        switch (planned.kind) {
            case Planned::Kind::Posted:
                ++expected_.trades_seen;
                ++expected_.posted;
                ++coverage_.posted;
                break;
            case Planned::Kind::AlreadyApplied:
                ++expected_.trades_seen;
                ++expected_.already_applied;
                ++coverage_.already_applied;
                break;
            case Planned::Kind::Gap:
                ++expected_.trades_seen;
                ++expected_.rejected;
                expected_.last_append_failure = hy::LedgerAppendResult::Rejected;
                ++coverage_.rejected;
                break;
            case Planned::Kind::UnknownOrder:
                ++expected_.trades_seen;
                ++expected_.not_converted;
                expected_.last_conversion_failure = hy::SpotFeedResult::UnknownOrder;
                ++coverage_.not_converted_unknown_order;
                break;
            case Planned::Kind::BadNumber:
                ++expected_.trades_seen;
                ++expected_.not_converted;
                expected_.last_conversion_failure = hy::SpotFeedResult::BadNumber;
                ++coverage_.not_converted_bad_number;
                break;
            case Planned::Kind::SideMismatch:
                ++expected_.trades_seen;
                ++expected_.not_converted;
                expected_.last_conversion_failure = hy::SpotFeedResult::SideMismatch;
                ++coverage_.not_converted_side;
                break;
            case Planned::Kind::Ignored:
                ++coverage_.ignored_reports;
                break;
        }
    }

    void drain(const std::vector<hy::UserDataWsEvent>& events) { drain_reports(*feeder_, events); }

    bool counters_match(const char* when) {
        const auto& s = feeder_->stats();
        const auto check = [&](const char* name, std::uint64_t got, std::uint64_t want) {
            return got == want || fail(std::string("feeder counter ") + name + " is " + std::to_string(got) + ", the model says " + std::to_string(want) + " " + when);
        };
        if (!check("trades_seen", s.trades_seen, expected_.trades_seen) || !check("posted", s.posted, expected_.posted) ||
            !check("already_applied", s.already_applied, expected_.already_applied) || !check("not_converted", s.not_converted, expected_.not_converted) ||
            !check("rejected", s.rejected, expected_.rejected) || !check("unconfirmed", s.unconfirmed, expected_.unconfirmed) ||
            !check("context_dropped", s.context_dropped, 0) || !check("evicted", s.evicted, 0) || !check("retired_refused", s.retired_refused, 0)) {
            return false;
        }
        // Every TRADE report is in exactly one bucket.
        if (s.trades_seen != s.posted + s.already_applied + s.not_converted + s.rejected + s.unconfirmed + s.retired_refused) {
            return fail(std::string("a TRADE report is in no bucket or in two ") + when);
        }
        if (s.last_conversion_failure != expected_.last_conversion_failure) return fail(std::string("last_conversion_failure differs ") + when);
        if (s.last_append_failure != expected_.last_append_failure) return fail(std::string("last_append_failure differs ") + when);
        const bool want_clean = expected_.not_converted == 0 && expected_.rejected == 0 && expected_.unconfirmed == 0;
        if (feeder_->clean() != want_clean) return fail(std::string("clean() is ") + (feeder_->clean() ? "true" : "false") + " " + when);
        const bool want_healthy = expected_.unconfirmed == 0 && store->status() == hy::DurableLedgerStatus::Ready;
        if (feeder_->healthy() != want_healthy) return fail(std::string("healthy() is ") + (feeder_->healthy() ? "true" : "false") + " " + when);
        return true;
    }

    bool batch() {
        auto& rng = generator.rng;
        const std::size_t want = static_cast<std::size_t>(rng.range(1, 6));
        std::vector<Planned> plans;
        for (std::size_t tries = 0; plans.size() < want && tries < want * 3; ++tries) {
            Planned planned{};
            if (!plan_one(planned)) continue;
            // A fill is only a fill for the model once the ledger takes it: apply it to the model in order.
            if (planned.kind == Planned::Kind::Posted) {
                durable(planned.fill);
            }
            expect_planned(planned);
            plans.push_back(planned);
        }
        if (plans.empty()) return true;
        if (plans.size() > 1) ++coverage_.batches_over_one;
        std::vector<hy::UserDataWsEvent> events;
        events.reserve(plans.size());
        for (const auto& p : plans) events.push_back(p.event);
        step("drain " + std::to_string(events.size()) + " report(s)");
        drain(events);
        if (!counters_match("after a drain") || !matches("after a drain")) return false;
        // A final status closes an order for this feeder (and only for it: a restart forgets); nothing reopens it.
        for (const auto& p : plans) {
            if (p.kind != Planned::Kind::Posted) continue;
            const bool closed = closed_.count(p.fill.exchange_order_id) != 0;
            if (feeder_->may_still_fill(p.fill.client_order_id.view()) == closed) return fail("may_still_fill disagrees with the final status the reports carried");
        }
        // Closed orders the ledger still holds stay in the feeder (this ledger never rotates here, so nothing may be evicted).
        const std::size_t before = feeder_->retained();
        if (feeder_->evict_closed() != 0 || feeder_->retained() != before) return fail("evict_closed() released an order the ledger still holds");
        return true;
    }

    bool crashing_fill() {
        auto& rng = generator.rng;
        const hy::LedgerCrashPoint point = kAppendPoints[rng.pick(sizeof(kAppendPoints) / sizeof(kAppendPoints[0]))];
        bool registered = false;
        const auto e = fresh_event(registered);
        const auto ev = event_of(e, false);
        step(std::string("fill crashes at point ") + std::to_string(static_cast<unsigned>(point)));
        hy::DurableSpotLedgerTestHooks::crash_at(point);
        drain({ev});
        hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::None);
        ++expected_.trades_seen;
        ++expected_.unconfirmed;
        expected_.last_append_failure = hy::LedgerAppendResult::CrashInjected;
        ++coverage_.unconfirmed;
        if (!counters_match("after a crashing fill")) return false;  // the feeder says so, and healthy() is false
        if (point != hy::LedgerCrashPoint::BeforeWalAppend) durable(e);
        return restart_after_crash(e, point != hy::LedgerCrashPoint::BeforeWalAppend);
    }

    // The process restarts: a new store recovers from the files, a new feeder starts from zero counters. The crashed fill delivered again is posted once.
    bool restart_after_crash(const hy::CanonicalSpotExecution& crashed, bool was_durable) {
        feeder_.reset();
        if (!restart("after a crash")) return false;
        ++coverage_.restarts;
        make_feeder();
        drain({event_of(crashed, false)});
        ++expected_.trades_seen;
        ++(was_durable ? expected_.already_applied : expected_.posted);
        if (!was_durable) durable(crashed);
        return counters_match("after the crashed fill was delivered again") && matches("after the crashed fill was delivered again");
    }

    bool restart_only() {
        feeder_.reset();
        if (!restart("after a plain restart")) return false;
        ++coverage_.restarts;
        make_feeder();
        return counters_match("after a restart") && matches("after a restart");
    }

    std::uint64_t steps_;
    Coverage& coverage_;
    std::vector<hy::SpotSymbolIdentity> symbols_;
    hy::OrderFillContext live_;
    std::unique_ptr<hy::SpotLedgerFeeder> feeder_;
    Expected expected_{};
    std::vector<std::int64_t> registered_;  // exchange order ids registered on the live context, in order
    std::set<std::int64_t> closed_;         // exchange ids a final-status report closed in the current feeder
};

// ---- the feeder's table: capacity, closing and release ---------------------------------------------------------------------------------------------------
// The feeder keeps its own copy of an order's context (kMaxInFlight of them) and releases one only through evict_closed(); the submit path's own table
// (`live`) frees an order when it ends. The model keeps three sets -- registered on live, retained by the feeder, closed by a report -- and the rule of each
// transition, written from the header's comments:
//  - a registration is retained when the feeder has room, else it is one context_dropped (and the order is on live only);
//  - any execution report of an order that live tracks and the feeder does not retain tries to retain it again (one context_dropped each time it fails);
//  - a fill of an order the feeder does not retain is not converted (UnknownOrder) and never posted;
//  - a final-status report closes a retained order; only that;
//  - evict_closed() releases exactly the retained orders that are closed, not on live, and not held by the ledger (a closed order the ledger holds stays,
//    so a redelivery of one of its fills is still recognised).
// After every step the counters, retained(), may_still_fill() per order, open_orders(), closed_untracked() and the ledger are held to the model.
class TableRun : public Rig {
public:
    TableRun(hy::KeyRing& keys, std::filesystem::path directory, std::uint64_t seed, std::uint64_t steps, Coverage& coverage)
        : Rig(keys, std::move(directory), seed, "feeder-table"), steps_(steps), coverage_(coverage) {
        for (const auto& spec : kSymbols) {
            symbols_.emplace_back();
            (void)hy::make_spot_symbol_identity(spec.id, spec.symbol, spec.base, spec.quote, symbols_.back());
        }
    }

    bool run() {
        auto& rng = generator.rng;
        if (!open_store()) return fail("the first recover() failed");
        if (store->record_opening_snapshot(opening_snapshot()) != hy::OpeningRecordResult::Recorded) return fail("the opening snapshot was not recorded");
        model.opening_recorded = true;
        feeder_ = std::make_unique<hy::SpotLedgerFeeder>(*store, live_, symbols_);
        live_.set_track_tap(feeder_->track_tap());

        for (std::uint64_t i = 0; i < steps_; ++i) {
            const std::int64_t roll = rng.range(0, 99);
            step("step " + std::to_string(i) + " roll=" + std::to_string(roll));
            bool ok = true;
            if (roll < 34) {
                ok = register_new();
            } else if (roll < 66) {
                ok = report_fill();
            } else if (roll < 74) {
                ok = report_cancel();
            } else if (roll < 84) {
                ok = redeliver();
            } else if (roll < 92) {
                ok = leave_live();
            } else {
                ok = evict();
            }
            if (!ok || !state_matches("after a step")) return false;
        }
        return state_matches("at the end") && matches("at the end");
    }

private:
    struct Order {
        OrderGen gen;
        bool on_live{false};
        bool retained{false};
        bool closed{false};  // a report with a final status reached the feeder while it retained the order
        bool seen{false};    // a report of the order reached the feeder while it retained it (its Meta carries the exchange id)
        bool posted{false};  // the ledger holds progress for it
    };

    Order* find(std::int64_t order_id) {
        for (auto& o : orders_) {
            if (o.gen.order_id == order_id) return &o;
        }
        return nullptr;
    }
    std::size_t retained_count() const {
        std::size_t n = 0;
        for (const auto& o : orders_) n += o.retained ? 1 : 0;
        return n;
    }
    std::size_t live_count() const {
        std::size_t n = 0;
        for (const auto& o : orders_) n += o.on_live ? 1 : 0;
        return n;
    }

    bool register_new() {
        if (live_count() >= hy::kMaxInFlight) return true;  // the submit path's own table is full: nothing is registered
        Order order{};
        order.gen = generator.new_order();
        step("register order " + std::to_string(order.gen.order_id));
        if (!register_order_on(live_, order.gen)) return fail("the live context refused a registration it has room for");
        order.on_live = true;
        if (retained_count() < hy::kMaxInFlight) {
            order.retained = true;
        } else {
            ++dropped_;
            ++coverage_.dropped;
        }
        orders_.push_back(order);
        return true;
    }

    // What the feeder does at the top of a report of `o`: tries once more to retain an order that live tracks and it does not hold.
    void model_report_arrives(Order& o) {
        if (!o.retained && o.on_live) {
            if (retained_count() < hy::kMaxInFlight) {
                o.retained = true;
            } else {
                ++dropped_;
                ++coverage_.dropped;
            }
        }
        if (o.retained) o.seen = true;
    }

    bool report_fill() {
        auto& rng = generator.rng;
        if (orders_.empty()) return true;
        Order& o = orders_[rng.pick(orders_.size())];
        std::size_t posted_orders = 0;
        for (const auto& other : orders_) posted_orders += other.posted ? 1 : 0;
        if (!o.posted && posted_orders >= kMaxPostedOrders) return true;
        const auto e = generator.next_event(o.gen);
        const bool terminal = rng.chance(30);
        step("fill of order " + std::to_string(o.gen.order_id) + (terminal ? " (final)" : ""));
        model_report_arrives(o);
        ++expected_trades_;
        if (o.retained) {
            ++expected_posted_;
            durable(e);
            o.posted = true;
            for (const auto& g : generator.orders) {  // the generator has committed the fill: what it tracks for the order moved on
                if (g.order_id == o.gen.order_id) o.gen = g;
            }
            if (terminal) o.closed = true;
            ++coverage_.posted;
        } else {
            ++expected_not_converted_;
            expected_last_failure_ = hy::SpotFeedResult::UnknownOrder;
            ++coverage_.not_converted;
        }
        drain_reports(*feeder_, {event_of(e, terminal)});
        return true;
    }

    bool report_cancel() {
        auto& rng = generator.rng;
        if (orders_.empty()) return true;
        Order& o = orders_[rng.pick(orders_.size())];
        step("cancel of order " + std::to_string(o.gen.order_id));
        model_report_arrives(o);
        if (o.retained) o.closed = true;
        ++coverage_.cancels;
        drain_reports(*feeder_, {cancel_event_of(o.gen)});
        return true;
    }

    // A fill the ledger holds, delivered again: recognised whether or not the order is still on live, because the feeder keeps what the ledger holds.
    bool redeliver() {
        auto& rng = generator.rng;
        if (model.events.empty()) return true;
        const auto& old = model.events[rng.pick(model.events.size())];
        Order* o = find(old.exchange_order_id);
        if (o == nullptr) return fail("the model holds a fill of an order it never registered");
        step("redelivery of a fill of order " + std::to_string(o->gen.order_id));
        model_report_arrives(*o);
        ++expected_trades_;
        if (o->retained) {
            ++expected_already_;
            ++coverage_.already_applied;
        } else {
            ++expected_not_converted_;
            expected_last_failure_ = hy::SpotFeedResult::UnknownOrder;
            ++coverage_.not_converted;
        }
        drain_reports(*feeder_, {event_of(old, false)});
        return true;
    }

    // The submit path forgets an order that is resolved on its side (a REST answer, a cancel): the feeder may not have been told yet, so any order can
    // leave live, closed or not. An open order that has left live stays in the feeder -- a fill of it may still come.
    bool leave_live() {
        auto& rng = generator.rng;
        std::vector<Order*> ended;
        for (auto& o : orders_) {
            if (o.on_live) ended.push_back(&o);
        }
        if (ended.empty()) return true;
        Order& o = *ended[rng.pick(ended.size())];
        step("order " + std::to_string(o.gen.order_id) + " leaves live");
        live_.remove(o.gen.coid.view());
        o.on_live = false;
        return true;
    }

    bool evict() {
        std::size_t want = 0;
        for (auto& o : orders_) {
            if (o.retained && o.closed && !o.on_live && !(o.seen && o.posted)) {
                o.retained = false;
                ++want;
            }
        }
        const std::size_t before = feeder_->retained();
        const std::size_t got = feeder_->evict_closed();
        step("evict_closed released " + std::to_string(got));
        expected_evicted_ += want;
        coverage_.evicted += want;
        if (got != want) return fail("evict_closed() released " + std::to_string(got) + " orders, the model says " + std::to_string(want));
        if (feeder_->retained() != before - got) return fail("retained() does not fall by what evict_closed() released");
        return true;
    }

    bool state_matches(const char* when) {
        const auto& s = feeder_->stats();
        const auto check = [&](const char* name, std::uint64_t got, std::uint64_t want) {
            return got == want || fail(std::string("feeder counter ") + name + " is " + std::to_string(got) + ", the model says " + std::to_string(want) + " " + when);
        };
        if (!check("trades_seen", s.trades_seen, expected_trades_) || !check("posted", s.posted, expected_posted_) ||
            !check("already_applied", s.already_applied, expected_already_) || !check("not_converted", s.not_converted, expected_not_converted_) ||
            !check("context_dropped", s.context_dropped, dropped_) || !check("evicted", s.evicted, expected_evicted_) || !check("rejected", s.rejected, 0) ||
            !check("unconfirmed", s.unconfirmed, 0) || !check("retired_refused", s.retired_refused, 0)) {
            return false;
        }
        if (s.trades_seen != s.posted + s.already_applied + s.not_converted + s.rejected + s.unconfirmed + s.retired_refused) {
            return fail(std::string("a TRADE report is in no bucket or in two ") + when);
        }
        if (s.last_conversion_failure != expected_last_failure_) return fail(std::string("last_conversion_failure differs ") + when);
        // A dropped context is an anomaly the operator sees: clean() is false as soon as one is dropped or one fill is not converted.
        const bool want_clean = dropped_ == 0 && expected_not_converted_ == 0;
        if (feeder_->clean() != want_clean) return fail(std::string("clean() is ") + (feeder_->clean() ? "true" : "false") + " " + when);
        if (!feeder_->healthy()) return fail(std::string("healthy() is false although no append failed ") + when);
        if (feeder_->retained() != retained_count()) {
            return fail("retained() is " + std::to_string(feeder_->retained()) + ", the model says " + std::to_string(retained_count()) + " " + when);
        }
        std::size_t open = 0;
        std::size_t closed_untracked = 0;
        bool want_complete = true;
        for (const auto& o : orders_) {
            if (o.on_live && !o.retained) want_complete = false;
            if (o.retained && !o.closed) ++open;
            if (o.retained && o.closed && !o.on_live) ++closed_untracked;
            if (o.retained && feeder_->may_still_fill(o.gen.coid.view()) == o.closed) {
                return fail("may_still_fill() of order " + std::to_string(o.gen.order_id) + " disagrees with the final status " + when);
            }
            if (!o.retained && feeder_->may_still_fill(o.gen.coid.view())) {
                return fail("may_still_fill() is true for order " + std::to_string(o.gen.order_id) + ", which the feeder does not retain " + when);
            }
        }
        bool complete = false;
        if (feeder_->open_orders(complete) != open || complete != want_complete) return fail(std::string("open_orders() differs from the model ") + when);
        if (feeder_->closed_untracked() != closed_untracked) return fail(std::string("closed_untracked() differs from the model ") + when);
        return true;
    }

    std::uint64_t steps_;
    Coverage& coverage_;
    std::vector<hy::SpotSymbolIdentity> symbols_;
    hy::OrderFillContext live_;
    std::unique_ptr<hy::SpotLedgerFeeder> feeder_;
    std::vector<Order> orders_;
    std::uint64_t expected_trades_{0};
    std::uint64_t expected_posted_{0};
    std::uint64_t expected_already_{0};
    std::uint64_t expected_not_converted_{0};
    std::uint64_t expected_evicted_{0};
    std::uint64_t dropped_{0};
    hy::SpotFeedResult expected_last_failure_{hy::SpotFeedResult::Converted};
};

class LedgerPropertyFeederTest : public RigFixture {
protected:
    bool run_sequence(std::uint64_t seed, std::uint64_t steps, Coverage& coverage) {
        const auto directory = directory_ / ("feeder-" + std::to_string(seed));
        bool ok = false;
        {
            FeederRun run(*keys_, directory, seed, steps, coverage);
            ok = run.run();
        }
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        return ok;
    }

    bool run_table_sequence(std::uint64_t seed, std::uint64_t steps, Coverage& coverage) {
        const auto directory = directory_ / ("table-" + std::to_string(seed));
        bool ok = false;
        {
            TableRun run(*keys_, directory, seed, steps, coverage);
            ok = run.run();
        }
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        return ok;
    }
};

TEST_F(LedgerPropertyFeederTest, AFeederOverAStoreThatIsNotReadyIsNotHealthyAndBecomesHealthyWhenTheStoreIs) {
    const auto directory = directory_ / "not-ready";
    std::filesystem::create_directories(directory);
    hy::DurableSpotLedgerStore store(hy::DurableSpotLedgerConfig{(directory / "audit.log").string(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, *keys_);
    std::vector<hy::SpotSymbolIdentity> symbols(1);
    ASSERT_TRUE(hy::make_spot_symbol_identity(kSymbols[0].id, kSymbols[0].symbol, kSymbols[0].base, kSymbols[0].quote, symbols[0]));
    hy::OrderFillContext live;
    hy::SpotLedgerFeeder feeder(store, live, symbols);
    // The store has not recovered: nothing was counted, yet the feeder cannot say it is healthy ("the store can still take appends").
    EXPECT_NE(store.status(), hy::DurableLedgerStatus::Ready);
    EXPECT_EQ(feeder.stats().unconfirmed, 0U);
    EXPECT_FALSE(feeder.healthy());
    EXPECT_TRUE(feeder.clean());
    ASSERT_TRUE(store.recover());
    EXPECT_TRUE(feeder.healthy());
}

TEST_F(LedgerPropertyFeederTest, TheFeedersTableDropsCountsClosesAndReleasesExactlyAsTheModelSaysWhateverOrderTheReportsComeIn) {
    const std::uint64_t sequences = env_u64("HY_PROP_SEEDS", 3) * 2;
    const std::uint64_t steps = env_u64("HY_PROP_TABLE_STEPS", 260);
    const std::uint64_t base = env_u64("HY_PROP_SEED_BASE", 0);
    Coverage coverage;
    for (std::uint64_t s = 0; s < sequences; ++s) {
        const std::uint64_t seed = (base + s) * 49'979'687ULL + 86'028'121ULL;
        ASSERT_TRUE(run_table_sequence(seed, steps, coverage)) << "stopping at the first violation";
    }
    std::cout << "coverage (table): sequences=" << sequences << " posted=" << coverage.posted << " already_applied=" << coverage.already_applied
              << " not_converted=" << coverage.not_converted << " context_dropped=" << coverage.dropped << " cancels=" << coverage.cancels
              << " evicted=" << coverage.evicted << '\n';
    if (sequences >= 6 && steps >= 260) {
        EXPECT_GT(coverage.posted, 0U);
        EXPECT_GT(coverage.already_applied, 0U);
        EXPECT_GT(coverage.not_converted, 0U);
        EXPECT_GT(coverage.dropped, 0U);
        EXPECT_GT(coverage.cancels, 0U);
        EXPECT_GT(coverage.evicted, 0U);
    }
}

TEST_F(LedgerPropertyFeederTest, EveryReportOfARandomStreamIsInExactlyTheBucketTheModelNamesAndTheLedgerHoldsExactlyWhatWasPosted) {
    const std::uint64_t sequences = env_u64("HY_PROP_SEEDS", 3) * 4;
    const std::uint64_t steps = env_u64("HY_PROP_STEPS", 40);
    const std::uint64_t base = env_u64("HY_PROP_SEED_BASE", 0);
    Coverage coverage;
    for (std::uint64_t s = 0; s < sequences; ++s) {
        const std::uint64_t seed = (base + s) * 15'485'863ULL + 32'452'843ULL;
        ASSERT_TRUE(run_sequence(seed, steps, coverage)) << "stopping at the first violation";
    }
    std::cout << "coverage: sequences=" << sequences << " posted=" << coverage.posted << " already_applied=" << coverage.already_applied
              << " unknown_order=" << coverage.not_converted_unknown_order << " bad_number=" << coverage.not_converted_bad_number
              << " side=" << coverage.not_converted_side << " rejected=" << coverage.rejected << " ignored=" << coverage.ignored_reports
              << " unconfirmed=" << coverage.unconfirmed << " restarts=" << coverage.restarts << " batches_over_one=" << coverage.batches_over_one
              << " terminal=" << coverage.terminal_reports << '\n';
    if (sequences >= 12 && steps >= 40) {
        EXPECT_GT(coverage.posted, 0U);
        EXPECT_GT(coverage.already_applied, 0U);
        EXPECT_GT(coverage.not_converted_unknown_order, 0U);
        EXPECT_GT(coverage.not_converted_bad_number, 0U);
        EXPECT_GT(coverage.not_converted_side, 0U);
        EXPECT_GT(coverage.rejected, 0U);
        EXPECT_GT(coverage.ignored_reports, 0U);
        EXPECT_GT(coverage.unconfirmed, 0U);
        EXPECT_GT(coverage.restarts, 0U);
        EXPECT_GT(coverage.batches_over_one, 0U);
        EXPECT_GT(coverage.terminal_reports, 0U);
    }
}

}  // namespace
