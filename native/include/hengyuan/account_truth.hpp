// SPDX-License-Identifier: proprietary
// account_truth.hpp — Binance account truth data model + freshness + pre-trade validation.
//
// Governance: L1 (data structures + validation logic, no network, no secret).
// Network fetch is in binance_private_rest.hpp (L4). This file is pure logic.
//
// ADR-019 D6 + D7: account truth + order legality / pre-trade risk input.
//   ✅ Balance / available / locked per asset
//   ✅ Freshness window (stale → fail-closed)
//   ✅ Symbol trading status check
//   ✅ Price / quantity step size validation (tickSize, stepSize)
//   ✅ Min notional check
//   ✅ Single-order notional cap
//   ✅ Total exposure cap
//   ✅ Single frozen order type for first path

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace hy {

// --- Account balance snapshot ---

static constexpr std::size_t kMaxAssets = 32;
static constexpr std::size_t kAssetNameLen = 12;

// L4 spec §4.2: Binance's GET /api/v3/account response reports every asset's free/locked
// balance as a decimal string at up to 8 fractional digits, regardless of that asset's own
// native precision -- unlike price/qty, which are symbol-specific (SymbolRules::price_scale/
// qty_scale below). AssetBalance::free_ticks()/locked_ticks() are always at this fixed scale;
// binance_private_rest.hpp's account-fetch parser is the sole production caller of
// AccountSnapshotBuilder (below, the only way to make an AssetBalance) and enforces this by
// construction (rejects, rather than truncates, an input with more than 8 fractional digits). See also §5.1.1's rescale_notional_ceil(), which normalizes a
// price*qty product to this same scale before comparing it against a balance.
static constexpr int kBalanceScale = 8;

// Why the safe factory below refused an asset or a snapshot (audit P1-003 / SAFE-02). A refusal leaves the
// builder and the output exactly as they were -- there is no half-built snapshot to use by accident.
enum class AccountSnapshotError : std::uint8_t {
    None = 0,
    AssetNameEmpty = 1,
    AssetNameTooLong = 2,      // longer than kAssetNameLen - 1: refused, never truncated into the fixed buffer
    AssetNameInvalid = 3,      // a byte outside printable ASCII (NUL, space, control, non-ASCII)
    DuplicateAsset = 4,        // find() returns the first match, so a second entry would hide a balance
    NegativeBalance = 5,
    BalanceOverflow = 6,       // free + locked does not fit std::int64_t
    CapacityExceeded = 7,      // more than kMaxAssets assets
    TimestampNotPositive = 8,  // 0 means "never fetched" and only a default-constructed snapshot has it
};

inline const char* account_snapshot_error_name(AccountSnapshotError e) noexcept {
    switch (e) {
        case AccountSnapshotError::None: return "None";
        case AccountSnapshotError::AssetNameEmpty: return "AssetNameEmpty";
        case AccountSnapshotError::AssetNameTooLong: return "AssetNameTooLong";
        case AccountSnapshotError::AssetNameInvalid: return "AssetNameInvalid";
        case AccountSnapshotError::DuplicateAsset: return "DuplicateAsset";
        case AccountSnapshotError::NegativeBalance: return "NegativeBalance";
        case AccountSnapshotError::BalanceOverflow: return "BalanceOverflow";
        case AccountSnapshotError::CapacityExceeded: return "CapacityExceeded";
        case AccountSnapshotError::TimestampNotPositive: return "TimestampNotPositive";
    }
    return "Unknown";
}

class AccountSnapshotBuilder;

// One asset's balance. Every field is private: the only way to fill one is AccountSnapshotBuilder::add_asset(),
// which guarantees a non-empty printable-ASCII name of at most kAssetNameLen - 1 characters, non-negative
// balances and a free + locked that fits std::int64_t. The accessors do not trust those guarantees blindly --
// the name is read by its stored length (never strlen) and clamped to the buffer, and total() is checked.
class AssetBalance {
public:
    AssetBalance() noexcept = default;

    std::string_view asset_name() const noexcept {
        const std::size_t n = name_len_ < kAssetNameLen ? name_len_ : kAssetNameLen - 1;
        return {asset_, n};
    }
    std::int64_t free_ticks() const noexcept { return free_ticks_; }
    std::int64_t locked_ticks() const noexcept { return locked_ticks_; }

    // free + locked. False (out untouched) if either part is negative or the sum would overflow; the builder
    // refuses such balances, so for a built value this always succeeds -- it reports instead of wrapping.
    bool total(std::int64_t& out) const noexcept {
        if (free_ticks_ < 0 || locked_ticks_ < 0) return false;
        if (free_ticks_ > std::numeric_limits<std::int64_t>::max() - locked_ticks_) return false;
        out = free_ticks_ + locked_ticks_;
        return true;
    }

private:
    friend class AccountSnapshotBuilder;
    friend class AccountSnapshotTestHooks;  // defined only under native/tests/ (corrupts a value to test the clamps)

    char asset_[kAssetNameLen]{};
    std::uint8_t name_len_{0};
    std::int64_t free_ticks_{0};
    std::int64_t locked_ticks_{0};
};

// The account as last read from the exchange. A default-constructed snapshot is "never fetched" (timestamp 0,
// cannot trade, no assets); every other one comes out of AccountSnapshotBuilder::build(), so asset_count() <=
// kMaxAssets holds by construction and find() cannot walk past the array. Copying preserves the invariants.
class AccountSnapshot {
public:
    AccountSnapshot() noexcept = default;

    std::int64_t timestamp_ms() const noexcept { return timestamp_ms_; }
    bool can_trade() const noexcept { return can_trade_; }

    // Clamped to the capacity again here: a find() or a span built from a count that somehow exceeded the
    // array would read out of bounds (the same-shape bug the audit named for find()).
    std::size_t asset_count() const noexcept { return count_ < kMaxAssets ? count_ : kMaxAssets; }
    std::span<const AssetBalance> assets() const noexcept { return {assets_.data(), asset_count()}; }

    const AssetBalance* find(std::string_view name) const noexcept {
        const std::size_t n = asset_count();
        for (std::size_t i = 0; i < n; ++i) {
            if (assets_[i].asset_name() == name) return &assets_[i];
        }
        return nullptr;
    }

private:
    friend class AccountSnapshotBuilder;
    friend class AccountSnapshotTestHooks;  // defined only under native/tests/

    std::int64_t timestamp_ms_{0};
    std::size_t count_{0};
    std::array<AssetBalance, kMaxAssets> assets_{};
    bool can_trade_{false};
};

// The only way to make a non-empty AccountSnapshot (audit P1-003 / SAFE-02). Assets are validated one by one as
// they are added; build() stamps the result. Every refusal is reported and changes nothing.
class AccountSnapshotBuilder {
public:
    AccountSnapshotBuilder() noexcept = default;

    // Starts from another snapshot's assets and can_trade flag, WITHOUT its timestamp: a snapshot that has to be
    // re-stamped into another time base (the preflight harness's steady clock) goes through build() and its
    // validation again; there is no setter on AccountSnapshot.
    explicit AccountSnapshotBuilder(const AccountSnapshot& base) noexcept : staged_(base) {
        staged_.count_ = base.asset_count();
        staged_.timestamp_ms_ = 0;
    }

    void set_can_trade(bool can_trade) noexcept { staged_.can_trade_ = can_trade; }
    std::size_t asset_count() const noexcept { return staged_.count_; }

    [[nodiscard]] AccountSnapshotError add_asset(std::string_view name, std::int64_t free_ticks,
                                                 std::int64_t locked_ticks = 0) noexcept {
        if (name.empty()) return AccountSnapshotError::AssetNameEmpty;
        // Truncating into the fixed buffer would credit the balance to a different, shorter asset name.
        if (name.size() >= kAssetNameLen) return AccountSnapshotError::AssetNameTooLong;
        for (const char c : name) {
            const auto b = static_cast<unsigned char>(c);
            if (b < 0x21 || b > 0x7E) return AccountSnapshotError::AssetNameInvalid;
        }
        if (free_ticks < 0 || locked_ticks < 0) return AccountSnapshotError::NegativeBalance;
        if (free_ticks > std::numeric_limits<std::int64_t>::max() - locked_ticks) {
            return AccountSnapshotError::BalanceOverflow;
        }
        for (std::size_t i = 0; i < staged_.count_; ++i) {
            if (staged_.assets_[i].asset_name() == name) return AccountSnapshotError::DuplicateAsset;
        }
        if (staged_.count_ >= kMaxAssets) return AccountSnapshotError::CapacityExceeded;

        AssetBalance& slot = staged_.assets_[staged_.count_];
        std::memcpy(slot.asset_, name.data(), name.size());
        slot.asset_[name.size()] = '\0';
        slot.name_len_ = static_cast<std::uint8_t>(name.size());
        slot.free_ticks_ = free_ticks;
        slot.locked_ticks_ = locked_ticks;
        ++staged_.count_;
        return AccountSnapshotError::None;
    }

    // `out` is assigned only on success. `timestamp_ms` is the time the data was read, in the same time base the
    // freshness check will later be given (check_freshness()); it must be positive.
    [[nodiscard]] AccountSnapshotError build(std::int64_t timestamp_ms, AccountSnapshot& out) const noexcept {
        if (timestamp_ms <= 0) return AccountSnapshotError::TimestampNotPositive;
        AccountSnapshot built = staged_;
        built.timestamp_ms_ = timestamp_ms;
        out = built;
        return AccountSnapshotError::None;
    }

private:
    AccountSnapshot staged_{};
};

// A short asset list for callers that know their data up front (fixtures, drills, harnesses).
struct AssetBalanceInput {
    std::string_view name;
    std::int64_t free_ticks{0};
    std::int64_t locked_ticks{0};
};

[[nodiscard]] inline AccountSnapshotError make_account_snapshot(std::int64_t timestamp_ms, bool can_trade,
                                                                std::span<const AssetBalanceInput> assets,
                                                                AccountSnapshot& out) noexcept {
    AccountSnapshotBuilder builder;
    builder.set_can_trade(can_trade);
    for (const AssetBalanceInput& a : assets) {
        const AccountSnapshotError e = builder.add_asset(a.name, a.free_ticks, a.locked_ticks);
        if (e != AccountSnapshotError::None) return e;
    }
    return builder.build(timestamp_ms, out);
}

// --- Account asset scope (joint-run finding, 2026-11-06; L4 spec 4.3) ---
//
// The assets a process DECLARES it needs balances of: the base and quote asset of every symbol it trades. validate_pre_trade() below reads exactly
// two of them (the quote asset of a Buy, the base asset of a Sell); nothing else in the snapshot is consulted by any gate.
//
// Why it exists: GET /api/v3/account lists every asset the account holds, and the Spot Testnet funds a new account in ALL of them (517 non-zero
// balances on the first joint run, a few with non-ASCII names). A snapshot holds kMaxAssets (32) assets whose names are kAssetNameLen - 1 printable
// ASCII bytes at most, and the original contract (spec 4.3) was all-or-fail: more non-zero assets than that, or one name the snapshot cannot hold,
// failed the whole fetch -- so such an account could never be read at all. With a scope the parser converts, name-checks and stores ONLY the declared
// assets (every one of them with the full strictness of before) and COUNTS the rest (AccountParseReport, binance_private_rest.hpp) instead of
// converting them: nothing is dropped silently, and a declared asset can never be skipped, because skipping is decided by the declared name alone.
//
// An EMPTY scope is "no scope declared": the parser keeps the original contract. The scope is fixed-capacity (no heap), stores its names by value and
// is trivially copyable. Names are validated like AccountSnapshotBuilder::add_asset() validates them, so a declared name can always be stored.
class AccountAssetScope {
public:
    static constexpr std::size_t kCapacity = 16;

    constexpr AccountAssetScope() noexcept = default;

    // Declares one asset. False -- and the scope is unchanged -- for a name that is empty, not shorter than kAssetNameLen bytes, not printable ASCII
    // (0x21..0x7E), already declared, or when kCapacity names are declared already. Never truncates.
    [[nodiscard]] constexpr bool add(std::string_view name) noexcept {
        if (name.empty() || name.size() >= kAssetNameLen) return false;
        for (const char c : name) {
            const auto b = static_cast<unsigned char>(c);
            if (b < 0x21 || b > 0x7E) return false;
        }
        if (contains(name)) return false;
        if (count_ >= kCapacity) return false;
        for (std::size_t i = 0; i < name.size(); ++i) names_[count_][i] = name[i];
        lens_[count_] = static_cast<std::uint8_t>(name.size());
        ++count_;
        return true;
    }

    [[nodiscard]] constexpr bool active() const noexcept { return count_ > 0; }
    [[nodiscard]] constexpr std::size_t size() const noexcept { return count_ < kCapacity ? count_ : kCapacity; }

    // The whole name, exactly (case-sensitive; a prefix or an extension is not a match).
    [[nodiscard]] constexpr bool contains(std::string_view name) const noexcept {
        const std::size_t n = size();
        for (std::size_t i = 0; i < n; ++i) {
            if (name_at(i) == name) return true;
        }
        return false;
    }

    [[nodiscard]] constexpr std::string_view name_at(std::size_t i) const noexcept {
        if (i >= size()) return {};
        const std::size_t len = lens_[i] < kAssetNameLen ? lens_[i] : kAssetNameLen - 1;
        return {names_[i].data(), len};
    }

private:
    std::array<std::array<char, kAssetNameLen>, kCapacity> names_{};
    std::array<std::uint8_t, kCapacity> lens_{};
    std::size_t count_{0};
};

// What the account parser saw in one accepted answer (binance_private_rest.hpp). Every balances[] entry of an accepted answer passed the schema check,
// so entries == represented + zero_balances + out_of_scope.
struct AccountParseReport {
    std::uint32_t entries{0};        // balances[] entries in the answer
    std::uint32_t represented{0};    // non-zero assets stored in the snapshot
    std::uint32_t zero_balances{0};  // converted entries whose free and locked are both zero (they take no slot)
    std::uint32_t out_of_scope{0};   // entries outside the declared scope: counted, not converted, not name-checked, not stored (0 without a scope)
    bool scoped{false};              // a scope was declared for this parse
};

// --- Freshness gate ---

enum class FreshnessStatus : std::uint8_t {
    Fresh = 0,
    Stale = 1,
    NeverFetched = 2,
    FromTheFuture = 3,  // dated further ahead of the caller's clock than any clock error can explain
};

// How far AHEAD of the caller's clock a snapshot's timestamp may be before it is refused (audit P1-003: a
// future-dated snapshot used to be judged fresh, for as long as the clock needed to catch up). Both stamps come
// from exchange-calibrated clocks (binance_clock_sync.hpp), each within error_bound_ms (<= kMaxUsableRttMs / 2 +
// kClockSlopMs = 1100 ms) of the exchange, so two honest readings can differ by up to 2200 ms; 2500 ms is that
// plus a margin. A caller holding a live ClockOffsetSnapshot sets ExposureLimits::max_future_skew_ms from it
// (about 2 * error_bound_ms); whatever it passes is clamped to [0, kMaxFutureSkewCapMs], so a misconfiguration
// cannot reopen the hole.
static constexpr std::int64_t kDefaultMaxFutureSkewMs = 2'500;
static constexpr std::int64_t kMaxFutureSkewCapMs = 10'000;

inline FreshnessStatus check_freshness(
    std::int64_t snapshot_ts_ms,
    std::int64_t now_ms,
    std::int64_t max_age_ms,
    std::int64_t max_future_skew_ms = kDefaultMaxFutureSkewMs) noexcept {

    if (snapshot_ts_ms <= 0) return FreshnessStatus::NeverFetched;

    if (now_ms >= snapshot_ts_ms) {
        // snapshot_ts_ms >= 1 here, so now_ms - snapshot_ts_ms <= INT64_MAX - 1: no overflow.
        if (now_ms - snapshot_ts_ms > max_age_ms) return FreshnessStatus::Stale;
        return FreshnessStatus::Fresh;
    }

    // The snapshot is dated after the caller's clock. Within the (clamped) tolerance that is clock error; beyond
    // it, it is not a fresh reading from anywhere, and "negative age" must not be read as "very fresh".
    const std::int64_t skew = max_future_skew_ms < 0
                                  ? 0
                                  : (max_future_skew_ms > kMaxFutureSkewCapMs ? kMaxFutureSkewCapMs
                                                                              : max_future_skew_ms);
    // lead = snapshot_ts_ms - now_ms > 0 overflows only when now_ms is negative enough: certainly "from the future".
    if (now_ms < 0 && snapshot_ts_ms > std::numeric_limits<std::int64_t>::max() + now_ms) {
        return FreshnessStatus::FromTheFuture;
    }
    return (snapshot_ts_ms - now_ms) > skew ? FreshnessStatus::FromTheFuture : FreshnessStatus::Fresh;
}

// --- Symbol trading rules (from exchangeInfo) ---

static constexpr std::size_t kSymbolNameLen = 20;

// L4 §5: the fixed capacity of a symbol registry snapshot -- how many distinct SymbolRules
// entries SymbolRegistry (symbol_registry.hpp) can hold, and the array bound
// ParsedExchangeInfo::symbols (binance_private_rest.hpp) fills from a real exchangeInfo
// response. This is this system's own design capacity, not a Binance-imposed limit (Binance's
// unfiltered GET /api/v3/exchangeInfo returns 2000+ symbols; callers are expected to pass a
// `symbols` filter naming only what they actually trade). The single authoritative definition:
// control_plane_frame_codec.hpp's kMaxSnapshotSymbols (wire-format capacity) is defined in
// terms of this constant rather than as an independent literal, so the in-memory and
// persisted-wire capacities cannot silently drift apart -- the exact class of bug this file's
// own rescale_notional_ceil() work (§5.1.1) already had to close once for a hardcoded wire
// size. Two unrelated `kMaxSymbols = 64` constants also exist in this codebase
// (binance_json_parser.hpp, input_validator.hpp) for different arrays entirely; do not conflate
// them with this one.
static constexpr std::size_t kMaxSymbols = 64;

struct SymbolRules {
    char symbol[kSymbolNameLen]{};
    bool is_trading{false};

    // LOT_SIZE filter
    std::int64_t min_qty_ticks{0};
    std::int64_t max_qty_ticks{0};
    std::int64_t step_size_ticks{0};

    // PRICE_FILTER
    std::int64_t min_price_ticks{0};
    std::int64_t max_price_ticks{0};
    std::int64_t tick_size_ticks{0};

    // MIN_NOTIONAL / NOTIONAL filter
    std::int64_t min_notional_ticks{0};

    // SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md §2.1/§2.2/L4 §5.3: the version this
    // particular snapshot was read from a symbol registry at. 0 is reserved for
    // "unknown/unavailable" and never matches a real registry version (L4 §5.1's
    // registry versions start at 1) — a caller with no registry wired up
    // therefore fails closed by construction against live_submit_orchestrator's
    // Gate 1 stale-version check, not by an extra null check anyone has to
    // remember. SymbolRegistry (native/include/hengyuan/symbol_registry.hpp) is
    // the data-model's registry-side integration.
    std::uint32_t rules_version{0};

    // L4 §5.1: decimal places implied by tick_size_ticks/step_size_ticks respectively --
    // i.e. price_ticks/qty_ticks for THIS symbol are expressed at these scales, not at
    // kBalanceScale. Symbol-dependent (unlike AssetBalance, which is always kBalanceScale
    // per §4.2). See rescale_notional_ceil() below for why this matters and
    // symbol_registry.hpp for how a real fetch populates these from exchangeInfo's
    // PRICE_FILTER.tickSize / LOT_SIZE.stepSize.
    std::uint8_t price_scale{0};
    std::uint8_t qty_scale{0};
    // L4 §5.1 (round-6 P0 fix): exchangeInfo's quoteAssetPrecision, populated directly (an
    // integer field Binance already reports, not derived like price_scale/qty_scale above).
    // Explicitly NOT guaranteed to equal kBalanceScale(8) -- conflating the two was
    // "round-5's avg_fill_price_ticks bug" the spec names when scaling cummulativeQuoteQty.
    // Unused by validate_pre_trade() below (that function only needs price_scale/qty_scale);
    // carried here because it's part of the same per-symbol registry snapshot and has
    // nowhere else to live.
    std::uint8_t quote_scale{0};

    std::string_view symbol_name() const noexcept {
        return {symbol, std::strlen(symbol)};
    }
};

// L4 §5: the caller-owned result of BinancePrivateRestClient::fetch_exchange_info()
// (binance_private_rest.hpp) -- same "fetch fills a result type the caller passed in, the
// fetcher itself owns nothing" shape as fetch_account()/AccountSnapshot above. Lives here
// rather than in binance_private_rest.hpp for the same reason AccountSnapshot does: it's a
// pure data struct with zero dependency on the network stack, and symbol_registry.hpp's
// refresh_from_exchange_info() needs this type too -- putting it in binance_private_rest.hpp
// would force symbol_registry.hpp to pull in that file's Boost/Beast/OpenSSL dependency just
// to name a parameter type, exactly the coupling this whole L4 §5 split is designed to avoid.
struct ParsedExchangeInfo {
    // exchangeInfo's top-level "serverTime" field (Binance server time, milliseconds) -- not
    // the local system clock. SymbolRegistry::refresh_from_exchange_info() (symbol_registry.hpp)
    // uses this as the durable snapshot's timestamp_ms, so the persisted record's timestamp is
    // the exchange's own clock, not an uncalibrated local read -- the same posture this L4
    // spec's clock-sync work (§2.2) takes everywhere else.
    std::int64_t server_time_ms{0};
    // rules_version is left 0 on every entry here -- that's a value SymbolRegistry assigns at
    // publish time (§5.1), not something exchangeInfo itself reports.
    std::array<SymbolRules, kMaxSymbols> symbols{};
    std::size_t symbol_count{0};
};

// --- Order side / type (ADR-019 D7 M7; first path frozen to LIMIT per spec 6.8) ---

enum class OrderSide : std::uint8_t {
    Buy = 0,
    Sell = 1,
};

// A limit order, in one of two lifetimes (spec 6.8 / ADR-019 D7 M7, amended for IOC). Adding a member requires an ADR change, and
// every gate names the members it lets through, so a new one is refused until a gate is widened on purpose.
enum class OrderType : std::uint8_t {
    Limit = 0,     // timeInForce=GTC: rests until filled or cancelled
    LimitIoc = 1,  // timeInForce=IOC: what does not match at once is expired, so it never rests
};

// The wire value, and what every answer about the order must repeat.
inline constexpr const char* order_time_in_force(OrderType type) noexcept {
    return type == OrderType::LimitIoc ? "IOC" : "GTC";
}

// How the OrderIntentCreated record names the type, in its detail_code (unused there before IOC, so older records read as Limit).
// A value this build does not know reads as Limit too: asking the exchange about such an order then fails the timeInForce match, and
// it stays unresolved instead of being guessed at.
inline constexpr std::int64_t order_type_intent_code(OrderType type) noexcept { return type == OrderType::LimitIoc ? 1 : 0; }
inline constexpr OrderType order_type_from_intent_code(std::int64_t code) noexcept {
    return code == 1 ? OrderType::LimitIoc : OrderType::Limit;
}

inline const char* order_side_name(OrderSide s) noexcept {
    return s == OrderSide::Buy ? "BUY" : "SELL";
}

// TODO 1A.4 batch 2: the reverse of order_side_name() -- Binance executionReport's "S" field is
// a string this codebase only ever uses defensively (cross-check against a locally-known,
// submit-time-captured side, never as the operational value -- see order_fill_context.hpp's own
// header comment), so a real parser is needed where every prior REST call site only ever did an
// inline equality check against an already-known expected value. Returns false (out untouched)
// for anything unrecognized, same "not a guess" discipline as map_binance_order_status()
// (order_lifecycle.hpp).
inline bool parse_binance_order_side(std::string_view s, OrderSide& out) noexcept {
    if (s == "BUY") { out = OrderSide::Buy; return true; }
    if (s == "SELL") { out = OrderSide::Sell; return true; }
    return false;
}

// --- Pre-trade validation (ADR-019 D7) ---

enum class PreTradeCheck : std::uint8_t {
    Ok = 0,
    SymbolNotTrading = 1,
    PriceBelowMin = 2,
    PriceAboveMax = 3,
    PriceStepViolation = 4,
    QtyBelowMin = 5,
    QtyAboveMax = 6,
    QtyStepViolation = 7,
    BelowMinNotional = 8,
    ExceedsSingleOrderCap = 9,
    ExceedsTotalExposureCap = 10,
    InsufficientBalance = 11,
    BalanceStale = 12,
    AccountCannotTrade = 13,
    InvalidInput = 14,      // negative/zero price or qty
    NotionalOverflow = 15,  // price*qty or exposure sum would overflow int64 (fail-closed)
    BalanceFromFuture = 16, // account snapshot dated further ahead of the clock than the skew bound allows
};

// Overflow-safe multiply for notional = price_ticks * qty_ticks.
// Both operands are expected non-negative (validated by caller). Returns false
// on negative input or when the product would exceed INT64_MAX — caller must
// fail-closed. Portable (no __builtin_mul_overflow: MSVC lacks it).
inline bool checked_notional(std::int64_t price_ticks,
                             std::int64_t qty_ticks,
                             std::int64_t& out) noexcept {
    if (price_ticks < 0 || qty_ticks < 0) return false;
    if (price_ticks != 0 &&
        qty_ticks > (std::numeric_limits<std::int64_t>::max() / price_ticks)) {
        return false;  // would overflow
    }
    out = price_ticks * qty_ticks;
    return true;
}

// Overflow-safe addition for exposure accumulation.
inline bool checked_add(std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
    if (a < 0 || b < 0) return false;
    if (a > std::numeric_limits<std::int64_t>::max() - b) return false;
    out = a + b;
    return true;
}

// L4 §5.1.1: 10^exp for exp in [0,18] -- 10^19 overflows int64
// (9,223,372,036,854,775,807 < 10,000,000,000,000,000,000), so exp>=19 fails closed rather
// than computing a wrapped value. A plain lookup table, not a loop: the valid domain is
// small and fixed, and a table makes the exp==19 boundary a simple array-length check
// instead of a runtime multiply-and-compare that would itself need overflow checking.
inline bool pow10_i64(std::uint8_t exp, std::int64_t& out) noexcept {
    static constexpr std::int64_t kPow10[] = {
        1LL,
        10LL,
        100LL,
        1'000LL,
        10'000LL,
        100'000LL,
        1'000'000LL,
        10'000'000LL,
        100'000'000LL,
        1'000'000'000LL,
        10'000'000'000LL,
        100'000'000'000LL,
        1'000'000'000'000LL,
        10'000'000'000'000LL,
        100'000'000'000'000LL,
        1'000'000'000'000'000LL,
        10'000'000'000'000'000LL,
        100'000'000'000'000'000LL,
        1'000'000'000'000'000'000LL,  // 10^18
    };
    if (exp >= sizeof(kPow10) / sizeof(kPow10[0])) return false;
    out = kPow10[exp];
    return true;
}

// L4 §5.1.1 (a real, previously-shipped bug this closes): checked_notional()'s raw
// price*qty product is at (price_scale + qty_scale) decimal places -- a symbol-dependent
// scale -- but every threshold it used to be compared against directly
// (SymbolRules::min_notional_ticks, ExposureLimits::single_order_notional_cap/
// total_exposure_notional_cap/current_exposure_notional, and AssetBalance::free_ticks
// per §4.2) is fixed at kBalanceScale (8). For any symbol where
// price_scale+qty_scale != 8 that was comparing across two different scales. This
// normalizes a value at native_scale to target_scale (always kBalanceScale in this
// file's own callers) via lossless integer arithmetic.
//
// native_scale/target_scale are `int`, not `std::uint8_t`, deliberately: the spec's own
// concrete attack scenario is a caller summing two out-of-range SymbolRules::price_scale/
// qty_scale values (e.g. 200 each, themselves already invalid but not caught before this
// call) -- 200+200 is 400 in `int` (correctly rejected by the [0,18] check below), but
// summing them AS uint8_t first would wrap to 144 before this function ever saw the
// input. Taking `int` parameters removes that narrowing step from existing entirely on
// the caller's side.
//
// Rounds UP (ceiling) when scaling down (target_scale < native_scale): every caller uses
// the result in a "must not exceed" or "must cover" comparison, so rounding up is the
// conservative, fail-closed direction -- it can only make a real notional look larger
// than it is, never smaller, so it can only make this function MORE likely to reject a
// borderline order, never less.
inline bool rescale_notional_ceil(std::int64_t raw_notional_native_scale,
                                   int native_scale, int target_scale,
                                   std::int64_t& out) noexcept {
    if (raw_notional_native_scale < 0) return false;
    if (native_scale < 0 || native_scale > 18) return false;
    if (target_scale < 0 || target_scale > 18) return false;

    if (target_scale >= native_scale) {
        std::int64_t factor = 0;
        if (!pow10_i64(static_cast<std::uint8_t>(target_scale - native_scale), factor)) {
            return false;
        }
        if (raw_notional_native_scale > std::numeric_limits<std::int64_t>::max() / factor) {
            return false;  // would overflow
        }
        out = raw_notional_native_scale * factor;
        return true;
    }

    // Scaling down: ceiling division by 10^(native_scale - target_scale). divisor is
    // always >= 1 (pow10_i64(0) == 1), so no divide-by-zero; the "+ divisor - 1" ceiling
    // trick is valid because both operands are non-negative (checked above).
    std::int64_t divisor = 0;
    if (!pow10_i64(static_cast<std::uint8_t>(native_scale - target_scale), divisor)) {
        return false;
    }
    if (raw_notional_native_scale > std::numeric_limits<std::int64_t>::max() - (divisor - 1)) {
        return false;  // the ceiling adjustment itself would overflow
    }
    out = (raw_notional_native_scale + divisor - 1) / divisor;
    return true;
}

// The floor counterpart of rescale_notional_ceil(): the same domain and the same refusals, but when scaling DOWN it rounds
// toward zero instead of up. Scaling up (target_scale >= native_scale) is exact, so there it IS rescale_notional_ceil().
//
// Which of the two a comparison needs follows from which way it must fail. Every CAP and every BALANCE check asks "could this
// order exceed what is allowed / covered?", and rounding up can only answer yes more often: the fail-closed side. A LOWER bound
// asks the opposite -- "does the true notional reach the minimum?" -- and rounding up answers yes too often: a notional of
// 4.999999991 rounded up to 5.00000000 would pass a minimum of 5.0 that it does not reach (audit F-A-001; it needs a symbol whose
// price_scale + qty_scale exceeds kBalanceScale, so the product has digits the 8-digit scale cannot hold). For an integer
// minimum m and a product n / d, "n / d >= m" holds exactly when floor(n / d) >= m, which is what this returns.
inline bool rescale_notional_floor(std::int64_t raw_notional_native_scale,
                                    int native_scale, int target_scale,
                                    std::int64_t& out) noexcept {
    if (raw_notional_native_scale < 0) return false;
    if (native_scale < 0 || native_scale > 18) return false;
    if (target_scale < 0 || target_scale > 18) return false;
    if (target_scale >= native_scale) return rescale_notional_ceil(raw_notional_native_scale, native_scale, target_scale, out);

    std::int64_t divisor = 0;
    if (!pow10_i64(static_cast<std::uint8_t>(native_scale - target_scale), divisor)) return false;
    out = raw_notional_native_scale / divisor;  // divisor >= 10 here; both operands non-negative, so this is the floor
    return true;
}

// L4 §6.1.1: computes (value * 10^exponent) / divisor as a single checked
// operation, where `exponent` may be negative (meaning "divide by 10^|exponent|
// first," pure integer arithmetic throughout, never a floating-point
// intermediate). Needed to derive avg_fill_price_ticks from a GET
// /api/v3/order response: price_scale + qty_scale - quote_scale can be
// positive, negative, or zero depending on the symbol, so a plain
// rescale_notional_ceil()-style single-direction rescale isn't enough here —
// this fuses a multiply against one value with a divide against a SEPARATE
// value, which rescale_notional_ceil() never needs to do.
//
// value must be non-negative (a quote-asset notional, never negative by
// construction), divisor must be strictly positive (an executed quantity),
// exponent is bounded to [-18,18] (pow10_i64()'s own domain — each of
// price_scale/qty_scale/quote_scale is independently bounded to [0,18], so
// the combined exponent can in principle reach 36; that is deliberately
// rejected here, not clamped, as an unsupported/extreme symbol configuration
// — matching this file's existing fail-closed convention for out-of-range
// scale inputs). Any rejection or overflow returns false with `out`
// untouched — callers fold this into their own fail-closed outcome (in this
// codebase's only caller so far, an Inconclusive reconciliation result;
// never a fabricated or silently-truncated average price).
//
// Two code paths, deliberately never doing a full 128÷128 division:
//   - GCC/Clang: a single widen-then-divide in __int128 (widening cannot
//     overflow 128 bits; the result is range-checked back into int64_t).
//   - MSVC (no __int128): _umul128() for the one widening multiply that's
//     actually needed, never both operands at once —
//       * exponent >= 0: only `value` is widened (by 10^exponent); `divisor`
//         stays a plain int64_t. The pre-check `high < divisor` is REQUIRED
//         before calling _udiv128() — that intrinsic's behavior when the
//         quotient would not fit in 64 bits is a hardware #DE (divide error)
//         fault, not a catchable C++ error, so skipping this check would
//         turn a "should return false" case into a process crash.
//       * exponent < 0: only `divisor` is widened (by 10^|exponent|); if
//         that widened denominator doesn't fit in 64 bits (`high != 0`) the
//         true quotient is 0 (value <= INT64_MAX < 2^63 < denominator) —
//         returned directly, never divided. Otherwise this is a plain
//         int64/int64 division; _udiv128() is never called in this branch.
inline bool checked_scaled_mul_div(std::int64_t value, int exponent,
                                    std::int64_t divisor, std::int64_t& out) noexcept {
    if (value < 0 || divisor <= 0 || exponent < -18 || exponent > 18) [[unlikely]] {
        return false;
    }
    if (value == 0) [[unlikely]] {
        out = 0;
        return true;
    }

    if (exponent >= 0) {
        std::int64_t scale_mult = 0;
        if (!pow10_i64(static_cast<std::uint8_t>(exponent), scale_mult)) [[unlikely]] {
            return false;
        }
#if defined(_MSC_VER) && !defined(__clang__)
        unsigned __int64 high = 0;
        const unsigned __int64 low = _umul128(static_cast<unsigned __int64>(value),
                                               static_cast<unsigned __int64>(scale_mult), &high);
        const auto u_div = static_cast<unsigned __int64>(divisor);
        if (high >= u_div) [[unlikely]] {
            return false;  // quotient would not fit in 64 bits -- _udiv128() would #DE
        }
        unsigned __int64 rem = 0;
        const unsigned __int64 q = _udiv128(high, low, u_div, &rem);
        if (q > static_cast<unsigned __int64>(std::numeric_limits<std::int64_t>::max())) [[unlikely]] {
            return false;
        }
        out = static_cast<std::int64_t>(q);
        return true;
#else
        // __int128 is a GCC/Clang extension, not ISO C++ -- this repo's WSL2/GCC tier builds
        // with -Wpedantic -Werror (native/cmake/CompilerWarnings.cmake), which flags its use
        // even though the extension itself is fully supported and portable across both
        // compilers this branch actually targets. Scoped suppression, not a blanket one.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
        const unsigned __int128 num = static_cast<unsigned __int128>(value) *
                                       static_cast<unsigned __int128>(scale_mult);
        const unsigned __int128 q = num / static_cast<unsigned __int128>(divisor);
        const bool overflows =
            q > static_cast<unsigned __int128>(std::numeric_limits<std::int64_t>::max());
#pragma GCC diagnostic pop
        if (overflows) [[unlikely]] {
            return false;
        }
        out = static_cast<std::int64_t>(q);
        return true;
#endif
    }

    // exponent < 0: value / (divisor * 10^|exponent|).
    const std::uint8_t neg_exp = static_cast<std::uint8_t>(-exponent);
    std::int64_t scale_mult = 0;
    if (!pow10_i64(neg_exp, scale_mult)) [[unlikely]] {
        return false;
    }
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned __int64 high = 0;
    const unsigned __int64 low = _umul128(static_cast<unsigned __int64>(divisor),
                                           static_cast<unsigned __int64>(scale_mult), &high);
    if (high > 0) [[unlikely]] {
        out = 0;  // denominator > 2^64 > INT64_MAX >= value -- quotient is 0
        return true;
    }
    if (low > static_cast<unsigned __int64>(value)) {
        out = 0;
        return true;
    }
    out = value / static_cast<std::int64_t>(low);
    return true;
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
    const unsigned __int128 denom = static_cast<unsigned __int128>(divisor) *
                                     static_cast<unsigned __int128>(scale_mult);
    const bool denom_exceeds_value = denom > static_cast<unsigned __int128>(value);
    const unsigned __int128 wide_value = static_cast<unsigned __int128>(value);
#pragma GCC diagnostic pop
    if (denom_exceeds_value) {
        out = 0;
        return true;
    }
    out = static_cast<std::int64_t>(wide_value / denom);
    return true;
#endif
}

struct ExposureLimits {
    std::int64_t single_order_notional_cap{0};
    std::int64_t total_exposure_notional_cap{0};
    std::int64_t current_exposure_notional{0};
    std::int64_t freshness_max_age_ms{30000};  // 30 seconds default
    // How far ahead of now_ms the account snapshot's own timestamp may be (clamped to
    // [0, kMaxFutureSkewCapMs]); set it from the live clock error bound when one is at hand.
    std::int64_t max_future_skew_ms{kDefaultMaxFutureSkewMs};
};

// Side-aware pre-trade validation (ADR-019 D6 + D7).
//   Buy  → settles in quote asset: require quote.free >= notional.
//   Sell → delivers base asset:    require base.free  >= qty_ticks.
inline PreTradeCheck validate_pre_trade(
    const SymbolRules& rules,
    OrderSide side,
    std::int64_t price_ticks,
    std::int64_t qty_ticks,
    const AccountSnapshot& account,
    std::string_view base_asset,
    std::string_view quote_asset,
    std::int64_t now_ms,
    const ExposureLimits& limits) noexcept {

    // Reject non-positive price/qty up front (defends the overflow math below
    // and prevents a zero/negative order from silently passing later checks).
    if (price_ticks <= 0 || qty_ticks <= 0) return PreTradeCheck::InvalidInput;

    // Account must be trade-enabled
    if (!account.can_trade()) return PreTradeCheck::AccountCannotTrade;

    // Freshness check (a snapshot dated in the future is its own verdict, not "very fresh")
    const auto freshness = check_freshness(account.timestamp_ms(), now_ms, limits.freshness_max_age_ms,
                                           limits.max_future_skew_ms);
    if (freshness == FreshnessStatus::FromTheFuture) return PreTradeCheck::BalanceFromFuture;
    if (freshness != FreshnessStatus::Fresh) return PreTradeCheck::BalanceStale;

    // Symbol must be TRADING
    if (!rules.is_trading) return PreTradeCheck::SymbolNotTrading;

    // Price filter
    if (rules.tick_size_ticks > 0) {
        if (price_ticks < rules.min_price_ticks) return PreTradeCheck::PriceBelowMin;
        if (rules.max_price_ticks > 0 && price_ticks > rules.max_price_ticks) {
            return PreTradeCheck::PriceAboveMax;
        }
        if ((price_ticks - rules.min_price_ticks) % rules.tick_size_ticks != 0) {
            return PreTradeCheck::PriceStepViolation;
        }
    }

    // LOT_SIZE filter
    if (rules.step_size_ticks > 0) {
        if (qty_ticks < rules.min_qty_ticks) return PreTradeCheck::QtyBelowMin;
        if (rules.max_qty_ticks > 0 && qty_ticks > rules.max_qty_ticks) {
            return PreTradeCheck::QtyAboveMax;
        }
        if ((qty_ticks - rules.min_qty_ticks) % rules.step_size_ticks != 0) {
            return PreTradeCheck::QtyStepViolation;
        }
    }

    // L4 §5.1.1's own documented precondition risk (not defended against with new code
    // here, per the spec's own framing of it as "worth stating explicitly" rather than
    // requiring one): a default-constructed SymbolRules{} has price_scale=qty_scale=0,
    // which rescale_notional_ceil() below will treat as a genuine native_scale=0 and
    // scale UP by 10^8 -- silently inflating notional_native rather than failing. In
    // practice `is_trading` also defaults false on such a struct, so the
    // SymbolNotTrading check above already rejects an unpopulated `rules` before this
    // point is reached; this rescale step still assumes a real registry entry, not an
    // independent defense against one that was never populated.

    // Notional = price * qty, at this symbol's NATIVE scale (price_scale + qty_scale).
    // Overflow → fail-closed: a wrapped product must never pass the caps below.
    std::int64_t notional_native = 0;
    if (!checked_notional(price_ticks, qty_ticks, notional_native)) {
        return PreTradeCheck::NotionalOverflow;
    }

    // L4 §5.1.1: notional_native is symbol-dependent scale; min_notional_ticks/the two
    // ExposureLimits caps/AssetBalance::free_ticks (§4.2) are all fixed at kBalanceScale.
    // Rescale here (rounding UP) and use ONLY `notional` (never notional_native again)
    // for every cap and balance comparison below -- including the Buy-side balance check further down,
    // which also compares against a kBalanceScale-denominated AssetBalance::free_ticks.
    // The one exception is MIN_NOTIONAL, a lower bound, which is judged on the rounded-DOWN value.
    std::int64_t notional = 0;
    if (!rescale_notional_ceil(notional_native,
                               static_cast<int>(rules.price_scale) + static_cast<int>(rules.qty_scale),
                               kBalanceScale, notional)) {
        return PreTradeCheck::NotionalOverflow;
    }

    // MIN_NOTIONAL -- a LOWER bound, so it is judged on the notional rounded DOWN (rescale_notional_floor()): `notional` above is
    // rounded up, the right direction for the caps and the balance but one that would let a product just under the minimum
    // through (audit F-A-001). The ceiling call above has already succeeded for these inputs, and the floor cannot fail where
    // the ceiling did not, so a refusal here is the same NotionalOverflow.
    if (rules.min_notional_ticks > 0) {
        std::int64_t notional_floor = 0;
        if (!rescale_notional_floor(notional_native,
                                    static_cast<int>(rules.price_scale) + static_cast<int>(rules.qty_scale),
                                    kBalanceScale, notional_floor)) {
            return PreTradeCheck::NotionalOverflow;
        }
        if (notional_floor < rules.min_notional_ticks) return PreTradeCheck::BelowMinNotional;
    }

    // Single order cap
    if (limits.single_order_notional_cap > 0 && notional > limits.single_order_notional_cap) {
        return PreTradeCheck::ExceedsSingleOrderCap;
    }

    // Total exposure cap (overflow in the sum also fails closed)
    if (limits.total_exposure_notional_cap > 0) {
        std::int64_t projected = 0;
        if (!checked_add(limits.current_exposure_notional, notional, projected)) {
            return PreTradeCheck::NotionalOverflow;
        }
        if (projected > limits.total_exposure_notional_cap) {
            return PreTradeCheck::ExceedsTotalExposureCap;
        }
    }

    // Balance sufficiency — side-aware. AssetBalance::free_ticks is always at
    // kBalanceScale regardless of asset (§4.2) — Buy already has `notional` rescaled to
    // that above; Sell's qty_ticks is still at this symbol's native qty_scale and needs
    // its own rescale before comparing against the base asset's balance (same scale
    // mismatch as the notional one above, just for a plain quantity instead of a
    // price*qty product — found while implementing §5.1.1's fix, not called out by name
    // in the spec text, but the identical class of bug against the same §4.2 invariant).
    if (side == OrderSide::Buy) {
        const auto* bal = account.find(quote_asset);
        if (!bal || bal->free_ticks() < notional) {
            return PreTradeCheck::InsufficientBalance;
        }
    } else {  // Sell: must hold enough base asset to deliver
        std::int64_t qty_at_balance_scale = 0;
        if (!rescale_notional_ceil(qty_ticks, static_cast<int>(rules.qty_scale), kBalanceScale,
                                   qty_at_balance_scale)) {
            return PreTradeCheck::NotionalOverflow;
        }
        const auto* bal = account.find(base_asset);
        if (!bal || bal->free_ticks() < qty_at_balance_scale) {
            return PreTradeCheck::InsufficientBalance;
        }
    }

    return PreTradeCheck::Ok;
}

// Backward-compatible buy-side overload (quote-settled). Preserves the original
// 7-arg call shape used across existing call sites and tests: it is exactly a
// BUY with no base-asset check needed.
inline PreTradeCheck validate_pre_trade(
    const SymbolRules& rules,
    std::int64_t price_ticks,
    std::int64_t qty_ticks,
    const AccountSnapshot& account,
    std::string_view quote_asset,
    std::int64_t now_ms,
    const ExposureLimits& limits) noexcept {
    return validate_pre_trade(rules, OrderSide::Buy, price_ticks, qty_ticks,
                              account, /*base_asset=*/std::string_view{},
                              quote_asset, now_ms, limits);
}

}  // namespace hy
