// SPDX-License-Identifier: proprietary
// LEDGER-01 property tests (docs/LEDGER_PROPERTY_TESTS_PROGRESS.md), milestone 1: a reference model and an event generator, and the single-crash matrix.
//
// The matrix is every LedgerCrashPoint (and "no crash" as the control) against every write operation the store has: a first fill of a new order, a later
// fill of an order already posted, a redelivery, a refused (gapped) fill, the opening snapshot, and an epoch rotation. Each cell runs on a history the
// seed generates (orders, partial fills, three symbols, fees in four different assets), arms the crash, runs the operation, throws the store away as a
// dead process would leave it, recovers, and then holds the store to a model written separately from the code under test:
//   * what recovered is exactly what the model says is durable -- balances per asset, the posted orders' progress, the event count, the WAL sequence, the
//     fences; recovering again changes nothing (idempotent);
//   * an operation whose crash point it never reaches is not changed by the armed point: it completes as it would with no crash;
//   * after recovery everything delivered again is no-op or refused, never posted twice, and the store still takes the next fill.
// The model's arithmetic is its own (plain int64 on small values, its own powers of ten); only the posting rules are shared in the sense that both
// follow the specification text: a fill is admitted when its cumulative figures advance by exactly this fill.
//
// Deterministic: a seed fixes the history, the operation and its arguments; a failure prints the seed and the steps. HY_PROP_SEEDS (seeds per cell,
// default 3) and HY_PROP_SEED_BASE (first seed, default 0) scale it up for a soak run; CI runs the default.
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
#include <string_view>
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

namespace {

constexpr std::int64_t kOne = 100'000'000;
constexpr std::int64_t kNow = 1'800'000'000'000;  // the caller's clock for a rotation: never read by the store
constexpr std::int64_t kFirstOrderId = 9'000;
constexpr std::int64_t kFirstEventTimeMs = 1'700'000'000'000;

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

std::uint64_t env_u64(const char* name, std::uint64_t fallback) {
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
constexpr SymbolSpec kSymbols[] = {
    {"BTCUSDT", "BTC", "USDT", 0, 2, 3, 5, 1, 10'000, 20'000},    // notional scale 5 = quote scale
    {"ETHUSDT", "ETH", "USDT", 1, 2, 4, 5, 10, 10'000, 20'000},   // notional scale 6 -> 5: exact only for a multiple of 10 quantity ticks
    {"ETHBTC", "ETH", "BTC", 2, 6, 4, 8, 100, 40'000, 60'000},    // notional scale 10 -> 8: exact only for a multiple of 100
};
constexpr std::size_t kSymbolCount = sizeof(kSymbols) / sizeof(kSymbols[0]);
constexpr const char* kAllAssets[] = {"BTC", "ETH", "USDT", "BNB"};

template <std::size_t N>
void set_text(char (&destination)[N], const char* text) {
    std::memset(destination, 0, N);
    std::memcpy(destination, text, std::strlen(text));
}

std::int64_t pow10_small(unsigned exponent) {
    std::int64_t value = 1;
    for (unsigned i = 0; i < exponent; ++i) value *= 10;
    return value;
}

// The model's own conversion to balance ticks (scale 8): scales here are at most 8, so a plain multiplication of small numbers is exact.
std::int64_t to_balance_ticks(std::int64_t ticks, unsigned scale) { return ticks * pow10_small(8 - scale); }

struct OrderGen {
    std::int64_t order_id{0};
    hy::ClientOrderId coid{};
    std::size_t symbol{0};
    hy::OrderSide side{hy::OrderSide::Buy};
    std::int64_t cumulative_qty{0};
    std::int64_t cumulative_quote{0};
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
};

// ---- the operations ------------------------------------------------------------------------------------------------------------------------------------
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

// ---- one cell ---------------------------------------------------------------------------------------------------------------------------------------
class Cell {
public:
    Cell(hy::KeyRing& keys, std::filesystem::path directory, std::uint64_t seed, hy::LedgerCrashPoint point, Op op)
        : keys_(keys), directory_(std::move(directory)), seed_(seed), point_(point), op_(op), rng_(seed) {}

    // True when every check held (a failure has been reported with the seed and the steps).
    bool run() {
        std::filesystem::create_directories(directory_);
        if (!open_store()) return fail("the first recover() failed");
        step(std::string("cell seed=") + std::to_string(seed_) + " point=" + point_name(point_) + " op=" + op_name(op_));

        if (op_ != Op::RecordOpening) {
            if (store_->record_opening_snapshot(opening_snapshot()) != hy::OpeningRecordResult::Recorded) return fail("the opening snapshot was not recorded");
            model_.opening_recorded = true;
            const std::int64_t fills = rng_.range(1, 12);
            for (std::int64_t i = 0; i < fills; ++i) {
                const bool fresh = gens_.empty() || (gens_.size() < 10 && rng_.chance(45));
                const hy::CanonicalSpotExecution event = fresh ? next_event(new_order()) : next_event(gens_[pick(gens_.size())]);
                if (!append_expect(event, hy::LedgerAppendResult::Applied, "prefix")) return false;
                model_.post(event);
                commit_generator(event);
            }
        }
        if (!matches("before the operation")) return false;

        hy::CanonicalSpotExecution pending{};
        std::vector<std::int64_t> live;
        if (!prepare(pending, live)) return false;

        const bool crash = reachable(point_, op_);
        hy::DurableSpotLedgerTestHooks::crash_at(point_);
        if (!perform(pending, live, crash)) {
            hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::None);
            return false;
        }
        hy::DurableSpotLedgerTestHooks::crash_at(hy::LedgerCrashPoint::None);

        if (!crash && !matches("live, after an operation no crash point touched")) return false;
        const std::uint64_t live_hash = store_->projection().state_hash();
        if (!restart("after the operation")) return false;
        if (!crash && store_->projection().state_hash() != live_hash) return fail("recovery changed the state of a store that had not crashed");

        // Recovery is idempotent.
        const std::uint64_t first_hash = store_->projection().state_hash();
        const std::uint64_t first_sequence = store_->wal_sequence();
        if (!restart("a second recovery")) return false;
        if (store_->projection().state_hash() != first_hash || store_->wal_sequence() != first_sequence) return fail("a second recover() changed the state");

        return continue_after_recovery(pending);
    }

private:
    // ---- construction of events -------------------------------------------------------------------------------------------------------------------------
    std::size_t pick(std::size_t count) { return static_cast<std::size_t>(rng_.range(0, static_cast<std::int64_t>(count) - 1)); }

    OrderGen new_order() {
        OrderGen gen{};
        gen.order_id = kFirstOrderId + static_cast<std::int64_t>(++order_counter_);
        gen.coid = hy::make_client_order_id(kFirstEventTimeMs, static_cast<std::uint32_t>(order_counter_), 0);
        gen.symbol = pick(kSymbolCount);
        gen.side = rng_.chance(50) ? hy::OrderSide::Buy : hy::OrderSide::Sell;
        gens_.push_back(gen);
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
        e.last_price_ticks = rng_.range(spec.price_low, spec.price_high);
        e.last_fill_qty_ticks = rng_.range(1, 5) * spec.qty_unit;
        const std::int64_t notional = e.last_price_ticks * e.last_fill_qty_ticks;  // scale price_scale + qty_scale
        e.last_quote_qty_ticks = notional / pow10_small(static_cast<unsigned>(spec.price_scale) + spec.qty_scale - spec.quote_scale);
        e.cumulative_filled_qty_ticks = gen.cumulative_qty + e.last_fill_qty_ticks;
        e.cumulative_quote_qty_ticks = gen.cumulative_quote + e.last_quote_qty_ticks;
        e.client_order_id = gen.coid;
        set_text(e.symbol, spec.symbol);
        set_text(e.base_asset, spec.base);
        set_text(e.quote_asset, spec.quote);
        switch (rng_.range(0, 3)) {  // no fee, a fee in BNB, in the base asset, in the quote asset
            case 0: break;
            case 1: set_text(e.commission_asset, "BNB"); break;
            case 2: set_text(e.commission_asset, spec.base); break;
            default: set_text(e.commission_asset, spec.quote); break;
        }
        if (e.commission_asset[0] != '\0') {
            e.commission_scale = 8;
            e.commission_ticks = rng_.range(1, 999);
        }
        return e;
    }

    void commit_generator(const hy::CanonicalSpotExecution& event) {
        for (auto& gen : gens_) {
            if (gen.order_id == event.exchange_order_id) {
                gen.cumulative_qty = event.cumulative_filled_qty_ticks;
                gen.cumulative_quote = event.cumulative_quote_qty_ticks;
            }
        }
    }

    static hy::AccountSnapshot opening_snapshot() {
        hy::AccountSnapshot out{};
        const std::vector<hy::AssetBalanceInput> assets = {{"USDT", 10'000 * kOne}, {"BNB", kOne, 5}};
        EXPECT_EQ(hy::make_account_snapshot(1'000, true, assets, out), hy::AccountSnapshotError::None);
        return out;
    }

    // ---- the operation -----------------------------------------------------------------------------------------------------------------------------------
    // Builds the operation's argument from the model's state (nothing is posted yet).
    bool prepare(hy::CanonicalSpotExecution& pending, std::vector<std::int64_t>& live) {
        switch (op_) {
            case Op::AppendNewOrder: pending = next_event(new_order()); break;
            case Op::AppendNextFill: pending = next_event(gens_[pick(gens_.size())]); break;
            case Op::AppendRedelivery: pending = model_.all_events[pick(model_.all_events.size())]; break;
            case Op::AppendGapped: {
                const OrderGen& gen = gens_[pick(gens_.size())];
                pending = next_event(gen);
                if (rng_.chance(50)) {
                    pending.cumulative_filled_qty_ticks += pending.last_fill_qty_ticks;  // the report skipped a fill: its cumulative does not advance by exactly this one
                } else {
                    // The same trade id as one already posted, with different content.
                    const hy::CanonicalSpotExecution& posted = model_.all_events[pick(model_.all_events.size())];
                    pending = posted;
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
                for (const auto& entry : model_.orders) {
                    if (entry.second.held && rng_.chance(30)) live.push_back(entry.first);
                }
                break;
            }
        }
        return true;
    }

    // Runs it, with the crash armed, and applies to the model what the store durably did.
    bool perform(const hy::CanonicalSpotExecution& pending, const std::vector<std::int64_t>& live, bool crash) {
        switch (op_) {
            case Op::AppendNewOrder:
            case Op::AppendNextFill: {
                const auto result = store_->append_execution(pending);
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
                const auto result = store_->append_execution(pending);
                step(std::string("redelivery -> ") + std::to_string(static_cast<unsigned>(result)));
                return result == hy::LedgerAppendResult::AlreadyApplied || fail("a redelivered fill was not AlreadyApplied");
            }
            case Op::AppendGapped: {
                const auto result = store_->append_execution(pending);
                step(std::string("gapped -> ") + std::to_string(static_cast<unsigned>(result)));
                return result == hy::LedgerAppendResult::Rejected || fail("a gapped or conflicting fill was not Rejected");
            }
            case Op::RecordOpening: {
                const auto result = store_->record_opening_snapshot(opening_snapshot());
                step(std::string("record_opening -> ") + std::to_string(static_cast<unsigned>(result)));
                if (result != hy::OpeningRecordResult::Recorded) return fail("the opening snapshot was not recorded");
                model_.opening_recorded = true;
                return true;
            }
            case Op::RotateEpoch: {
                const std::span<const std::int64_t> ids(live.data(), live.size());
                const auto result = store_->rotate_epoch(ids, kNow);
                step(std::string("rotate -> ") + std::to_string(static_cast<unsigned>(result)));
                if (crash) {
                    if (result != hy::RotationResult::CrashInjected) return fail("a rotation that reaches the armed crash point did not crash");
                    if (point_ == hy::LedgerCrashPoint::AfterSeedCommit) model_.rotate(live);  // the seed is the commit point
                } else {
                    if (result != hy::RotationResult::Rotated) return fail("a rotation no crash point touched was not Rotated");
                    model_.rotate(live);
                }
                return true;
            }
        }
        return false;
    }

    void durable(const hy::CanonicalSpotExecution& event) {
        model_.post(event);
        commit_generator(event);
    }

    // After recovery: the crashed operation delivered again, old reports delivered again, and one more fill.
    bool continue_after_recovery(const hy::CanonicalSpotExecution& pending) {
        const bool is_append = op_ == Op::AppendNewOrder || op_ == Op::AppendNextFill;
        if (is_append) {
            const bool was_durable = model_.contains(pending);
            if (!append_expect(pending, was_durable ? hy::LedgerAppendResult::AlreadyApplied : hy::LedgerAppendResult::Applied, "the crashed fill delivered again")) return false;
            if (!was_durable) durable(pending);
        }
        for (int i = 0; i < 3 && !model_.all_events.empty(); ++i) {
            const hy::CanonicalSpotExecution& old = model_.all_events[pick(model_.all_events.size())];
            const auto expected = model_.contains(old) ? hy::LedgerAppendResult::AlreadyApplied : hy::LedgerAppendResult::Rejected;
            if (!append_expect(old, expected, "an old report delivered again")) return false;
        }
        if (!matches("after the redeliveries")) return false;

        std::vector<const OrderGen*> open;
        for (const auto& gen : gens_) {
            const auto found = model_.orders.find(gen.order_id);
            if (found != model_.orders.end() && found->second.held) open.push_back(&gen);
        }
        const hy::CanonicalSpotExecution fresh = (!open.empty() && rng_.chance(60)) ? next_event(*open[pick(open.size())]) : next_event(new_order());
        if (!append_expect(fresh, hy::LedgerAppendResult::Applied, "one more fill")) return false;
        durable(fresh);
        if (!restart("after one more fill")) return false;
        return true;
    }

    // ---- the store ---------------------------------------------------------------------------------------------------------------------------------------
    bool open_store() {
        store_ = std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{(directory_ / "audit.log").string(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, keys_);
        return store_->recover();
    }

    // A dead process: the store is dropped as it stands (its locks released), a new one recovers from the files.
    bool restart(const char* label) {
        store_.reset();
        if (!open_store()) return fail(std::string("recover() failed ") + label + ", status=" + std::to_string(static_cast<unsigned>(store_->status())));
        return matches(label);
    }

    bool append_expect(const hy::CanonicalSpotExecution& event, hy::LedgerAppendResult expected, const char* what) {
        const auto result = store_->append_execution(event);
        step(std::string(what) + " -> " + std::to_string(static_cast<unsigned>(result)));
        if (result != expected) {
            return fail(std::string(what) + ": expected result " + std::to_string(static_cast<unsigned>(expected)) + ", got " + std::to_string(static_cast<unsigned>(result)));
        }
        return true;
    }

    // The store's observable state against the model's.
    bool matches(const char* when) {
        const auto& projection = store_->projection();
        if (store_->status() != hy::DurableLedgerStatus::Ready) return fail(std::string("the store is not Ready ") + when);
        if (store_->epoch() != model_.epoch) return fail(std::string("epoch ") + std::to_string(store_->epoch()) + " != model " + std::to_string(model_.epoch) + " " + when);
        if (store_->wal_sequence() != model_.events.size()) {
            return fail(std::string("wal_sequence ") + std::to_string(store_->wal_sequence()) + " != model " + std::to_string(model_.events.size()) + " " + when);
        }
        if (projection.event_count() != model_.events.size()) return fail(std::string("event_count differs ") + when);
        for (const char* asset : kAllAssets) {
            if (projection.balance_of(asset) != model_.balance(asset)) {
                return fail(std::string("balance of ") + asset + " is " + std::to_string(projection.balance_of(asset)) + ", the model says " +
                            std::to_string(model_.balance(asset)) + " " + when);
            }
        }
        if (projection.order_count() != model_.held_count()) return fail(std::string("order_count differs ") + when);
        std::set<std::int64_t> seen;
        for (std::size_t i = 0; i < projection.order_count(); ++i) {
            hy::SpotLedgerProjection::OrderView view{};
            if (!projection.order_at(i, view)) return fail(std::string("order_at failed ") + when);
            const auto found = model_.orders.find(view.exchange_order_id);
            if (found == model_.orders.end() || !found->second.held || found->second.cumulative_qty != view.cumulative_filled_qty_ticks ||
                found->second.cumulative_quote != view.cumulative_quote_qty_ticks || !seen.insert(view.exchange_order_id).second) {
                return fail(std::string("the progress of order ") + std::to_string(view.exchange_order_id) + " differs " + when);
            }
        }
        if (projection.fence_count() != model_.fenced_count()) return fail(std::string("fence_count differs ") + when);
        for (const auto& entry : model_.orders) {
            if (entry.second.fenced != projection.is_fenced(entry.first)) return fail(std::string("the fence of order ") + std::to_string(entry.first) + " differs " + when);
        }
        // Epoch 0 is a pure replay of the events: the state hash must be the one a fresh projection reaches from the same events.
        if (model_.epoch == 0) {
            hy::SpotLedgerProjection replay;
            for (const auto& event : model_.events) {
                if (replay.apply(event) != hy::LedgerApplyResult::Applied) return fail(std::string("the model's own events do not replay ") + when);
            }
            if (replay.state_hash() != projection.state_hash()) return fail(std::string("the state hash is not that of a replay of the durable events ") + when);
        }
        hy::AccountSnapshot opening{};
        const auto opening_result = store_->opening_snapshot(opening);
        if (model_.opening_recorded ? opening_result != hy::OpeningReadResult::Ok : opening_result != hy::OpeningReadResult::Missing) {
            return fail(std::string("the opening snapshot is not as the model says ") + when);
        }
        if (opening_result == hy::OpeningReadResult::Ok && (opening.timestamp_ms() != 1'000 || opening.asset_count() != 2)) {
            return fail(std::string("the opening snapshot reads back differently ") + when);
        }
        return true;
    }

    void step(const std::string& text) { trace_ += "  " + text + "\n"; }

    bool fail(const std::string& message) {
        ADD_FAILURE() << "property violated: " << message << "\nseed=" << seed_ << " point=" << point_name(point_) << " op=" << op_name(op_)
                      << "\nsteps:\n" << trace_;
        return false;
    }

    hy::KeyRing& keys_;
    std::filesystem::path directory_;
    std::uint64_t seed_;
    hy::LedgerCrashPoint point_;
    Op op_;
    Rng rng_;
    std::unique_ptr<hy::DurableSpotLedgerStore> store_;
    Model model_;
    std::vector<OrderGen> gens_;
    std::uint64_t order_counter_{0};
    std::int64_t trade_counter_{0};
    std::string trace_;
};

class LedgerPropertyTest : public ::testing::Test {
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

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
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
