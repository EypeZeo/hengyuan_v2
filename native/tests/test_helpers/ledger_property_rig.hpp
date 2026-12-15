// SPDX-License-Identifier: proprietary
// ledger_property_rig.hpp -- the shared parts of the LEDGER-01 property tests (docs/LEDGER_PROPERTY_TESTS_PROGRESS.md): a deterministic generator of fills, a
// reference model of the ledger written separately from the code under test, and a rig that owns a store in a directory, restarts it as a dead process would
// leave it, and holds it to the model.
//
// The model's arithmetic is its own (plain int64 on small values, its own powers of ten); it shares with the code under test only the posting rules, which
// both follow from the specification text: a fill is admitted when its cumulative figures advance by exactly this fill.
//
// Include from one translation unit per test executable (it defines hy::DurableSpotLedgerTestHooks, the friend of the store's crash switch).
#pragma once

#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace hy {
class DurableSpotLedgerTestHooks {
public:
    static void crash_at(LedgerCrashPoint point) noexcept {
        DurableSpotLedgerStore::test_crash_point_.store(point, std::memory_order_relaxed);
    }
};
}  // namespace hy

namespace ledger_prop {

inline constexpr std::int64_t kOne = 100'000'000;
inline constexpr std::int64_t kNow = 1'800'000'000'000;  // the caller's clock for a rotation: never read by the store
inline constexpr std::int64_t kFirstOrderId = 9'000;
inline constexpr std::int64_t kFirstEventTimeMs = 1'700'000'000'000;

inline std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

inline std::uint64_t env_u64(const char* name, std::uint64_t fallback) {
#ifdef _WIN32
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) return fallback;
    const std::string text(value);
    std::free(value);
#else
    const char* raw = std::getenv(name);
    if (raw == nullptr) return fallback;
    const std::string text(raw);
#endif
    if (text.empty() || text.size() > 12) return fallback;
    std::uint64_t result = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return fallback;
        result = result * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return result;
}

// SplitMix64: small, fixed, the same on every compiler.
class Rng {
public:
    explicit Rng(std::uint64_t seed) noexcept : state_(seed) {}
    std::uint64_t next() noexcept {
        state_ += 0x9E3779B97F4A7C15ULL;
        std::uint64_t z = state_;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    // Inclusive on both ends.
    std::int64_t range(std::int64_t low, std::int64_t high) noexcept {
        return low + static_cast<std::int64_t>(next() % static_cast<std::uint64_t>(high - low + 1));
    }
    bool chance(std::int64_t percent) noexcept { return range(0, 99) < percent; }
    std::size_t pick(std::size_t count) noexcept { return static_cast<std::size_t>(range(0, static_cast<std::int64_t>(count) - 1)); }

private:
    std::uint64_t state_;
};

// --- the instruments the generator trades ---------------------------------------------------------------------------------------------------------------
// The quote scale is chosen so that a fill's notional is a whole number of quote ticks only because the quantity is a multiple of qty_unit: the exact
// rescale of the projection (never round a real fill) is exercised by two of the three symbols.
struct SymbolSpec {
    const char* symbol;
    const char* base;
    const char* quote;
    std::uint32_t id;
    std::uint8_t price_scale;
    std::uint8_t qty_scale;
    std::uint8_t quote_scale;
    std::int64_t qty_unit;
    std::int64_t price_low;
    std::int64_t price_high;
};
inline constexpr SymbolSpec kSymbols[] = {
    {"BTCUSDT", "BTC", "USDT", 0, 2, 3, 5, 1, 10'000, 20'000},    // notional scale 5 = quote scale
    {"ETHUSDT", "ETH", "USDT", 1, 2, 4, 5, 10, 10'000, 20'000},   // notional scale 6 -> 5: exact only for a multiple of 10 quantity ticks
    {"ETHBTC", "ETH", "BTC", 2, 6, 4, 8, 100, 40'000, 60'000},    // notional scale 10 -> 8: exact only for a multiple of 100
};
inline constexpr std::size_t kSymbolCount = sizeof(kSymbols) / sizeof(kSymbols[0]);
inline constexpr const char* kAllAssets[] = {"BTC", "ETH", "USDT", "BNB"};

template <std::size_t N>
void set_text(char (&destination)[N], const char* text) {
    std::memset(destination, 0, N);
    std::memcpy(destination, text, std::strlen(text));
}

inline std::int64_t pow10_small(unsigned exponent) {
    std::int64_t value = 1;
    for (unsigned i = 0; i < exponent; ++i) value *= 10;
    return value;
}

// The model's own conversion to balance ticks (scale 8): scales here are at most 8, so a plain multiplication of small numbers is exact.
inline std::int64_t to_balance_ticks(std::int64_t ticks, unsigned scale) { return ticks * pow10_small(8 - scale); }

struct OrderGen {
    std::int64_t order_id{0};
    hy::ClientOrderId coid{};
    std::size_t symbol{0};
    hy::OrderSide side{hy::OrderSide::Buy};
    std::int64_t cumulative_qty{0};
    std::int64_t cumulative_quote{0};
};

// The deterministic source of orders and fills. It tracks, per order, what the next valid fill has to advance from; `commit` records a fill as posted.
class EventGenerator {
public:
    explicit EventGenerator(std::uint64_t seed) : rng(seed) {}

    Rng rng;
    std::vector<OrderGen> orders;

    OrderGen new_order() {
        OrderGen gen{};
        gen.order_id = kFirstOrderId + static_cast<std::int64_t>(++order_counter_);
        gen.coid = hy::make_client_order_id(kFirstEventTimeMs, static_cast<std::uint32_t>(order_counter_), 0);
        gen.symbol = rng.pick(kSymbolCount);
        gen.side = rng.chance(50) ? hy::OrderSide::Buy : hy::OrderSide::Sell;
        orders.push_back(gen);
        return gen;
    }

    // The next fill of an order, valid against the state the generator has tracked for it.
    hy::CanonicalSpotExecution next_event(const OrderGen& gen) {
        const SymbolSpec& spec = kSymbols[gen.symbol];
        hy::CanonicalSpotExecution e{};
        e.event_time_ms = kFirstEventTimeMs + ++trade_counter_;
        e.trade_id = trade_counter_;
        e.exchange_order_id = gen.order_id;
        e.symbol_id = spec.id;
        e.side = gen.side;
        e.price_scale = spec.price_scale;
        e.qty_scale = spec.qty_scale;
        e.quote_scale = spec.quote_scale;
        e.last_price_ticks = rng.range(spec.price_low, spec.price_high);
        e.last_fill_qty_ticks = rng.range(1, 5) * spec.qty_unit;
        const std::int64_t notional = e.last_price_ticks * e.last_fill_qty_ticks;  // scale price_scale + qty_scale
        e.last_quote_qty_ticks = notional / pow10_small(static_cast<unsigned>(spec.price_scale) + spec.qty_scale - spec.quote_scale);
        e.cumulative_filled_qty_ticks = gen.cumulative_qty + e.last_fill_qty_ticks;
        e.cumulative_quote_qty_ticks = gen.cumulative_quote + e.last_quote_qty_ticks;
        e.client_order_id = gen.coid;
        set_text(e.symbol, spec.symbol);
        set_text(e.base_asset, spec.base);
        set_text(e.quote_asset, spec.quote);
        switch (rng.range(0, 3)) {  // no fee, a fee in BNB, in the base asset, in the quote asset
            case 0: break;
            case 1: set_text(e.commission_asset, "BNB"); break;
            case 2: set_text(e.commission_asset, spec.base); break;
            default: set_text(e.commission_asset, spec.quote); break;
        }
        if (e.commission_asset[0] != '\0') {
            e.commission_scale = 8;
            e.commission_ticks = rng.range(1, 999);
        }
        return e;
    }

    void commit(const hy::CanonicalSpotExecution& event) {
        for (auto& gen : orders) {
            if (gen.order_id == event.exchange_order_id) {
                gen.cumulative_qty = event.cumulative_filled_qty_ticks;
                gen.cumulative_quote = event.cumulative_quote_qty_ticks;
            }
        }
    }

private:
    std::uint64_t order_counter_{0};
    std::int64_t trade_counter_{0};
};

// ---- the reference model --------------------------------------------------------------------------------------------------------------------------------
struct ModelOrder {
    std::int64_t order_id{0};
    std::int64_t cumulative_qty{0};
    std::int64_t cumulative_quote{0};
    bool held{false};    // the current epoch holds its progress
    bool fenced{false};  // closed out in an earlier epoch: nothing more may be posted under it
};

class Model {
public:
    std::uint64_t epoch{0};
    bool opening_recorded{false};
    std::vector<hy::CanonicalSpotExecution> events;      // the current epoch's durable events, in order
    std::vector<hy::CanonicalSpotExecution> all_events;  // every durable event of the run (for redelivery)
    std::map<std::int64_t, ModelOrder> orders;
    std::map<std::string, std::int64_t> balances;

    [[nodiscard]] bool contains(const hy::CanonicalSpotExecution& event) const {
        for (const auto& seen : events) {
            if (seen.symbol_id == event.symbol_id && seen.exchange_order_id == event.exchange_order_id && seen.trade_id == event.trade_id) return true;
        }
        return false;
    }

    [[nodiscard]] std::int64_t balance(const std::string& asset) const {
        const auto found = balances.find(asset);
        return found == balances.end() ? 0 : found->second;
    }

    void post(const hy::CanonicalSpotExecution& event) {
        const std::int64_t base = to_balance_ticks(event.last_fill_qty_ticks, event.qty_scale);
        const std::int64_t quote = to_balance_ticks(event.last_quote_qty_ticks, event.quote_scale);
        const std::int64_t fee = to_balance_ticks(event.commission_ticks, event.commission_scale);
        const bool buy = event.side == hy::OrderSide::Buy;
        balances[event.base_asset] += buy ? base : -base;
        balances[event.quote_asset] += buy ? -quote : quote;
        if (fee != 0) balances[event.commission_asset] -= fee;
        auto& order = orders[event.exchange_order_id];
        order.order_id = event.exchange_order_id;
        order.cumulative_qty = event.cumulative_filled_qty_ticks;
        order.cumulative_quote = event.cumulative_quote_qty_ticks;
        order.held = true;
        events.push_back(event);
        all_events.push_back(event);
    }

    // The next epoch: the live orders keep their progress, every other order of this epoch is fenced, the balances carry, the events do not.
    void rotate(const std::vector<std::int64_t>& live) {
        for (auto& entry : orders) {
            if (!entry.second.held) continue;
            if (std::find(live.begin(), live.end(), entry.first) == live.end()) {
                entry.second.held = false;
                entry.second.fenced = true;
            }
        }
        events.clear();
        ++epoch;
    }

    [[nodiscard]] std::size_t held_count() const {
        std::size_t count = 0;
        for (const auto& entry : orders) count += entry.second.held ? 1 : 0;
        return count;
    }
    [[nodiscard]] std::size_t fenced_count() const {
        std::size_t count = 0;
        for (const auto& entry : orders) count += entry.second.fenced ? 1 : 0;
        return count;
    }
    [[nodiscard]] std::vector<std::int64_t> held_ids() const {
        std::vector<std::int64_t> ids;
        for (const auto& entry : orders) {
            if (entry.second.held) ids.push_back(entry.first);
        }
        return ids;
    }
};

inline hy::AccountSnapshot opening_snapshot() {
    hy::AccountSnapshot out{};
    const std::vector<hy::AssetBalanceInput> assets = {{"USDT", 10'000 * kOne}, {"BNB", kOne, 5}};
    EXPECT_EQ(hy::make_account_snapshot(1'000, true, assets, out), hy::AccountSnapshotError::None);
    return out;
}

// ---- the rig ------------------------------------------------------------------------------------------------------------------------------------------
// Owns a store in a directory and the model it is held to; a failed check is reported once, with the label (the seed and what was being done) and the steps.
class Rig {
public:
    Rig(hy::KeyRing& keys, std::filesystem::path directory, std::uint64_t seed, std::string label)
        : generator(seed), keys_(keys), directory_(std::move(directory)), seed_(seed), label_(std::move(label)) {}
    virtual ~Rig() = default;
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    EventGenerator generator;
    Model model;
    std::unique_ptr<hy::DurableSpotLedgerStore> store;

    void step(const std::string& text) { trace_ += "  " + text + "\n"; }

    bool fail(const std::string& message) {
        ADD_FAILURE() << "property violated: " << message << "\nseed=" << seed_ << " " << label_ << "\nsteps:\n" << trace_;
        return false;
    }

    std::string audit_path() const { return (directory_ / "audit.log").string(); }

    bool open_store() {
        std::filesystem::create_directories(directory_);
        store = std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{audit_path(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, keys_);
        return store->recover();
    }

    // A dead process: the store is dropped as it stands (its locks released), a new one recovers from the files.
    bool restart(const char* label) {
        store.reset();
        if (!open_store()) return fail(std::string("recover() failed ") + label + ", status=" + std::to_string(static_cast<unsigned>(store->status())));
        return matches(label);
    }

    bool append_expect(const hy::CanonicalSpotExecution& event, hy::LedgerAppendResult expected, const char* what) {
        const auto result = store->append_execution(event);
        step(std::string(what) + " -> " + std::to_string(static_cast<unsigned>(result)));
        if (result != expected) {
            return fail(std::string(what) + ": expected result " + std::to_string(static_cast<unsigned>(expected)) + ", got " + std::to_string(static_cast<unsigned>(result)));
        }
        return true;
    }

    // What the model expects of a report delivered now: a fill already in this epoch is a no-op, anything else that is not a valid next fill is refused.
    [[nodiscard]] hy::LedgerAppendResult expected_for_old_report(const hy::CanonicalSpotExecution& event) const {
        return model.contains(event) ? hy::LedgerAppendResult::AlreadyApplied : hy::LedgerAppendResult::Rejected;
    }

    void durable(const hy::CanonicalSpotExecution& event) {
        model.post(event);
        generator.commit(event);
    }

    // The store's observable state against the model's.
    bool matches(const char* when) {
        const auto& projection = store->projection();
        if (store->status() != hy::DurableLedgerStatus::Ready) return fail(std::string("the store is not Ready ") + when);
        if (store->epoch() != model.epoch) return fail(std::string("epoch ") + std::to_string(store->epoch()) + " != model " + std::to_string(model.epoch) + " " + when);
        if (store->wal_sequence() != model.events.size()) {
            return fail(std::string("wal_sequence ") + std::to_string(store->wal_sequence()) + " != model " + std::to_string(model.events.size()) + " " + when);
        }
        if (projection.event_count() != model.events.size()) return fail(std::string("event_count differs ") + when);
        for (const char* asset : kAllAssets) {
            if (projection.balance_of(asset) != model.balance(asset)) {
                return fail(std::string("balance of ") + asset + " is " + std::to_string(projection.balance_of(asset)) + ", the model says " +
                            std::to_string(model.balance(asset)) + " " + when);
            }
        }
        if (projection.order_count() != model.held_count()) return fail(std::string("order_count differs ") + when);
        std::set<std::int64_t> seen;
        for (std::size_t i = 0; i < projection.order_count(); ++i) {
            hy::SpotLedgerProjection::OrderView view{};
            if (!projection.order_at(i, view)) return fail(std::string("order_at failed ") + when);
            const auto found = model.orders.find(view.exchange_order_id);
            if (found == model.orders.end() || !found->second.held || found->second.cumulative_qty != view.cumulative_filled_qty_ticks ||
                found->second.cumulative_quote != view.cumulative_quote_qty_ticks || !seen.insert(view.exchange_order_id).second) {
                return fail(std::string("the progress of order ") + std::to_string(view.exchange_order_id) + " differs " + when);
            }
        }
        if (projection.fence_count() != model.fenced_count()) return fail(std::string("fence_count differs ") + when);
        for (const auto& entry : model.orders) {
            if (entry.second.fenced != projection.is_fenced(entry.first)) return fail(std::string("the fence of order ") + std::to_string(entry.first) + " differs " + when);
        }
        // Epoch 0 is a pure replay of the events: the state hash must be the one a fresh projection reaches from the same events.
        if (model.epoch == 0) {
            hy::SpotLedgerProjection replay;
            for (const auto& event : model.events) {
                if (replay.apply(event) != hy::LedgerApplyResult::Applied) return fail(std::string("the model's own events do not replay ") + when);
            }
            if (replay.state_hash() != projection.state_hash()) return fail(std::string("the state hash is not that of a replay of the durable events ") + when);
        }
        hy::AccountSnapshot opening{};
        const auto opening_result = store->opening_snapshot(opening);
        if (model.opening_recorded ? opening_result != hy::OpeningReadResult::Ok : opening_result != hy::OpeningReadResult::Missing) {
            return fail(std::string("the opening snapshot is not as the model says ") + when);
        }
        if (opening_result == hy::OpeningReadResult::Ok && (opening.timestamp_ms() != 1'000 || opening.asset_count() != 2)) {
            return fail(std::string("the opening snapshot reads back differently ") + when);
        }
        return true;
    }

protected:
    hy::KeyRing& keys_;
    std::filesystem::path directory_;
    std::uint64_t seed_;
    std::string label_;
    std::string trace_;
};

// Keys and a scratch directory for a test fixture.
class RigFixture : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() / ("hy-spot-prop-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
        std::filesystem::create_directories(directory_);
        std::array<std::byte, hy::kKekSize> kek{};
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x20 + i);
        keys_ = std::make_unique<hy::KeyRing>(kek);
        std::array<std::byte, hy::kKeyBlockSize> key{};
        for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(0x41 + i);
        hy::WrappedKeyRecord wrapped{};
        ASSERT_EQ(keys_->add_key(1, key, wrapped), hy::KeyRingAddStatus::Ok);
    }
    void TearDown() override {
        hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::None);
        keys_.reset();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
};

}  // namespace ledger_prop
