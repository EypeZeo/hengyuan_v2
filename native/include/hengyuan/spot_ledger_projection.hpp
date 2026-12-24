// SPDX-License-Identifier: proprietary
// spot_ledger_projection.hpp -- LEDGER-01's first, deliberately small, spot projection.
//
// One execution report is admitted only when its native trade id is new AND its order-local
// cumulative quantity/quote advance by exactly this fill. There is no inference from balances,
// fees or exchange order history. Replaying the same event is a no-op; reusing a trade id with
// different content is a conflict. Missing earlier fills and late out-of-order fills fail closed.

#pragma once

#include <hengyuan/account_truth.hpp>
#include <hengyuan/order_lifecycle.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace hy {

inline constexpr std::size_t kLedgerAssetNameLen = 16;
inline constexpr std::size_t kLedgerMaxAssets = 8;
inline constexpr std::size_t kLedgerMaxOrders = kMaxInFlight;
inline constexpr std::size_t kLedgerMaxEvents = 4096;
// Retired-order fences a projection may carry across epochs (see ProjectionSeed). An epoch that would need more is refused, never truncated.
// 4096 (Owner decision, 2026-12-12; it was 256, which a strategy placing ~40 orders a day fills inside the 7-day retention below). Cost: the seed file
// (durable_spot_ledger.hpp) is fixed-size and holds every slot, 16 bytes each, so it is ~64 KB per rotation instead of ~4 KB; a fence lookup is a linear
// scan of at most this many ids. The seed stores the count in 16 bits.
inline constexpr std::size_t kLedgerMaxFences = 4096;
static_assert(kLedgerMaxFences <= 0xFFFFU, "the seed file stores the fence count in 16 bits");
// How long a fence is carried by default: 7 days (Owner decision, 2026-12-04). The exchange does not re-deliver the fills of an order days after it
// closed (a reconnected stream does not replay; what was missed is recovered by REST reconciliation, whose window is minutes), so a fence older than this
// has outlived anything it guards against. Past it, a redelivered first fill of that order would be treated as a new order's first fill.
inline constexpr std::int64_t kLedgerDefaultFenceRetentionMs = 7LL * 24 * 60 * 60 * 1000;

enum class LedgerTree : std::uint8_t { Trade = 1, NonTrade = 2 };

struct CanonicalSpotExecution {
    std::int64_t event_time_ms{0};
    std::int64_t trade_id{-1};
    std::int64_t exchange_order_id{0};
    std::uint32_t symbol_id{0};
    OrderSide side{OrderSide::Buy};
    std::uint8_t price_scale{0};
    std::uint8_t qty_scale{0};
    std::uint8_t quote_scale{0};
    std::uint8_t commission_scale{0};
    std::int64_t last_price_ticks{0};
    std::int64_t last_fill_qty_ticks{0};
    std::int64_t cumulative_filled_qty_ticks{0};
    std::int64_t last_quote_qty_ticks{0};
    std::int64_t cumulative_quote_qty_ticks{0};
    std::int64_t commission_ticks{0};
    ClientOrderId client_order_id{};
    char symbol[kSymbolNameLen]{};
    char base_asset[kLedgerAssetNameLen]{};
    char quote_asset[kLedgerAssetNameLen]{};
    char commission_asset[kLedgerAssetNameLen]{};

    bool operator==(const CanonicalSpotExecution& other) const noexcept {
        return event_time_ms == other.event_time_ms && trade_id == other.trade_id &&
               exchange_order_id == other.exchange_order_id && symbol_id == other.symbol_id && side == other.side &&
               price_scale == other.price_scale && qty_scale == other.qty_scale && quote_scale == other.quote_scale &&
               commission_scale == other.commission_scale && last_price_ticks == other.last_price_ticks &&
               last_fill_qty_ticks == other.last_fill_qty_ticks &&
               cumulative_filled_qty_ticks == other.cumulative_filled_qty_ticks &&
               last_quote_qty_ticks == other.last_quote_qty_ticks &&
               cumulative_quote_qty_ticks == other.cumulative_quote_qty_ticks &&
               commission_ticks == other.commission_ticks &&
               std::memcmp(client_order_id.id, other.client_order_id.id, sizeof(client_order_id.id)) == 0 &&
               std::memcmp(symbol, other.symbol, sizeof(symbol)) == 0 &&
               std::memcmp(base_asset, other.base_asset, sizeof(base_asset)) == 0 &&
               std::memcmp(quote_asset, other.quote_asset, sizeof(quote_asset)) == 0 &&
               std::memcmp(commission_asset, other.commission_asset, sizeof(commission_asset)) == 0;
    }
};

struct SpotPostingKey {
    LedgerTree tree{LedgerTree::Trade};
    std::uint32_t symbol_id{0};
    std::int64_t exchange_order_id{0};
    std::int64_t trade_id{-1};
    char symbol[kSymbolNameLen]{};

    bool operator==(const SpotPostingKey&) const noexcept = default;
};

inline SpotPostingKey posting_key_of(const CanonicalSpotExecution& event) noexcept {
    SpotPostingKey key{};
    key.symbol_id = event.symbol_id;
    key.exchange_order_id = event.exchange_order_id;
    key.trade_id = event.trade_id;
    std::memcpy(key.symbol, event.symbol, sizeof(key.symbol));
    return key;
}

enum class LedgerApplyResult : std::uint8_t {
    Applied,
    AlreadyApplied,
    InvalidEvent,
    DuplicateConflict,
    CumulativeGap,
    CapacityExceeded,
    ArithmeticOverflow,
    RetiredOrder,  // the order was closed out in an earlier epoch; nothing more may be posted under it
};

inline bool valid_ledger_asset(std::string_view asset) noexcept {
    if (asset.empty() || asset.size() >= kLedgerAssetNameLen) return false;
    for (const char c : asset) {
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return true;
}

template <std::size_t Size>
inline bool valid_ledger_fixed_asset(const char (&name)[Size]) noexcept {
    std::size_t length = 0;
    while (length < Size && name[length] != '\0') ++length;
    if (length == 0 || length == Size || !valid_ledger_asset(std::string_view(name, length))) return false;
    for (std::size_t i = length; i < Size; ++i) if (name[i] != '\0') return false;
    return true;
}

inline bool valid_ledger_coid(const ClientOrderId& coid) noexcept {
    std::size_t length = 0;
    while (length < sizeof(coid.id) && coid.id[length] != '\0') ++length;
    if (length == 0 || length == sizeof(coid.id)) return false;
    for (std::size_t i = 0; i < length; ++i) {
        const char c = coid.id[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_' || c == '.' || c == ':' || c == '/')) return false;
    }
    for (std::size_t i = length; i < sizeof(coid.id); ++i) if (coid.id[i] != '\0') return false;
    return true;
}

template <std::size_t Size>
inline bool valid_ledger_symbol(const char (&symbol)[Size]) noexcept {
    std::size_t length = 0;
    while (length < Size && symbol[length] != '\0') ++length;
    if (length == 0 || length == Size) return false;
    for (std::size_t i = 0; i < length; ++i) {
        const char c = symbol[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return false;
    }
    for (std::size_t i = length; i < Size; ++i) if (symbol[i] != '\0') return false;
    return true;
}

inline bool valid_canonical_execution(const CanonicalSpotExecution& e) noexcept {
    if (e.event_time_ms <= 0 || e.trade_id < 0 || e.exchange_order_id <= 0 ||
        !valid_ledger_coid(e.client_order_id) || !valid_ledger_symbol(e.symbol) ||
        !valid_ledger_fixed_asset(e.base_asset) || !valid_ledger_fixed_asset(e.quote_asset) ||
        std::string_view(e.base_asset) == std::string_view(e.quote_asset) ||
        (e.side != OrderSide::Buy && e.side != OrderSide::Sell) ||
        e.price_scale > 18 || e.qty_scale > 18 || e.quote_scale > 18 || e.commission_scale > 18 ||
        e.last_price_ticks <= 0 || e.last_fill_qty_ticks <= 0 ||
        e.cumulative_filled_qty_ticks < e.last_fill_qty_ticks ||
        e.last_quote_qty_ticks <= 0 || e.cumulative_quote_qty_ticks < e.last_quote_qty_ticks ||
        e.commission_ticks < 0) return false;
    if (e.commission_ticks == 0) {
        return e.commission_scale == 0 &&
               std::all_of(std::begin(e.commission_asset), std::end(e.commission_asset),
                           [](char c) { return c == '\0'; });
    }
    return valid_ledger_fixed_asset(e.commission_asset);
}

inline bool ledger_rescale_exact(std::int64_t value, unsigned from_scale, unsigned to_scale,
                                 std::int64_t& out) noexcept {
    if (from_scale > 18 || to_scale > 18) return false;
    if (from_scale == to_scale) {
        out = value;
        return true;
    }
    const unsigned distance = from_scale > to_scale ? from_scale - to_scale : to_scale - from_scale;
    std::int64_t factor = 0;
    if (!pow10_i64(static_cast<std::uint8_t>(distance), factor)) return false;
    if (from_scale < to_scale) {
        if (value > 0 && value > std::numeric_limits<std::int64_t>::max() / static_cast<std::int64_t>(factor)) return false;
        if (value < 0 && value < std::numeric_limits<std::int64_t>::min() / static_cast<std::int64_t>(factor)) return false;
        out = value * static_cast<std::int64_t>(factor);
        return true;
    }
    const auto divisor = static_cast<std::int64_t>(factor);
    if (value % divisor != 0) return false;  // never round a real fill or fee
    out = value / divisor;
    return true;
}

inline bool ledger_checked_add(std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
    if ((b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) ||
        (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b)) return false;
    out = a + b;
    return true;
}

inline std::uint64_t ledger_hash_bytes(std::uint64_t hash, const void* data, std::size_t size) noexcept {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1'099'511'628'211ULL;
    }
    return hash;
}

inline std::uint64_t ledger_hash_u64(std::uint64_t hash, std::uint64_t value) noexcept {
    return ledger_hash_bytes(hash, &value, sizeof(value));
}

inline std::uint64_t hash_canonical_execution(const CanonicalSpotExecution& e) noexcept {
    std::uint64_t h = 14'695'981'039'466'960'37ULL;
    for (const auto value : {static_cast<std::uint64_t>(e.event_time_ms), static_cast<std::uint64_t>(e.trade_id),
                             static_cast<std::uint64_t>(e.exchange_order_id), static_cast<std::uint64_t>(e.symbol_id),
                             static_cast<std::uint64_t>(e.side), static_cast<std::uint64_t>(e.price_scale),
                             static_cast<std::uint64_t>(e.qty_scale), static_cast<std::uint64_t>(e.quote_scale),
                             static_cast<std::uint64_t>(e.commission_scale), static_cast<std::uint64_t>(e.last_price_ticks),
                             static_cast<std::uint64_t>(e.last_fill_qty_ticks),
                             static_cast<std::uint64_t>(e.cumulative_filled_qty_ticks),
                             static_cast<std::uint64_t>(e.last_quote_qty_ticks),
                             static_cast<std::uint64_t>(e.cumulative_quote_qty_ticks),
                             static_cast<std::uint64_t>(e.commission_ticks)}) {
        h = ledger_hash_u64(h, value);
    }
    h = ledger_hash_bytes(h, e.client_order_id.id, sizeof(e.client_order_id.id));
    h = ledger_hash_bytes(h, e.symbol, sizeof(e.symbol));
    h = ledger_hash_bytes(h, e.base_asset, sizeof(e.base_asset));
    h = ledger_hash_bytes(h, e.quote_asset, sizeof(e.quote_asset));
    h = ledger_hash_bytes(h, e.commission_asset, sizeof(e.commission_asset));
    return h;
}

class SpotLedgerProjection {
public:
    SpotLedgerProjection() { seen_.reserve(kLedgerMaxEvents); }

    [[nodiscard]] LedgerApplyResult check(const CanonicalSpotExecution& event) const noexcept {
        if (!valid_canonical_execution(event)) return LedgerApplyResult::InvalidEvent;
        const auto* previous = find_seen(posting_key_of(event));
        if (previous != nullptr) {
            if (*previous == event) return LedgerApplyResult::AlreadyApplied;
            return LedgerApplyResult::DuplicateConflict;
        }
        if (is_fenced(event.exchange_order_id)) return LedgerApplyResult::RetiredOrder;
        if (seen_count_ >= kLedgerMaxEvents ||
            (order_count_ >= orders_.size() && find_order(event.exchange_order_id) == nullptr)) {
            return LedgerApplyResult::CapacityExceeded;
        }

        const auto* order = find_order(event.exchange_order_id);
        if (order != nullptr && order->client_order_id.view() != event.client_order_id.view()) {
            return LedgerApplyResult::DuplicateConflict;
        }
        const std::int64_t prior_qty = order ? order->cumulative_filled_qty_ticks : 0;
        const std::int64_t prior_quote = order ? order->cumulative_quote_qty_ticks : 0;
        if (event.cumulative_filled_qty_ticks - prior_qty != event.last_fill_qty_ticks ||
            event.cumulative_quote_qty_ticks - prior_quote != event.last_quote_qty_ticks) {
            return LedgerApplyResult::CumulativeGap;
        }
        std::int64_t expected_native_quote = 0;
        if (!checked_notional(event.last_price_ticks, event.last_fill_qty_ticks, expected_native_quote)) {
            return LedgerApplyResult::ArithmeticOverflow;
        }
        std::int64_t expected_quote = 0;
        if (!ledger_rescale_exact(expected_native_quote,
                                  static_cast<unsigned>(event.price_scale) + event.qty_scale,
                                  event.quote_scale, expected_quote) ||
            expected_quote != event.last_quote_qty_ticks) {
            return LedgerApplyResult::CumulativeGap;
        }
        if (assets_required(event) > kLedgerMaxAssets) return LedgerApplyResult::CapacityExceeded;

        std::int64_t base = 0, quote = 0, fee = 0;
        if (!ledger_rescale_exact(event.last_fill_qty_ticks, event.qty_scale, kBalanceScale, base) ||
            !ledger_rescale_exact(event.last_quote_qty_ticks, event.quote_scale, kBalanceScale, quote) ||
            !ledger_rescale_exact(event.commission_ticks, event.commission_scale, kBalanceScale, fee)) {
            return LedgerApplyResult::ArithmeticOverflow;
        }
        auto candidate = assets_;
        const bool buy = event.side == OrderSide::Buy;
        if (!apply_delta_to(candidate, event.base_asset, buy ? base : -base) ||
            !apply_delta_to(candidate, event.quote_asset, buy ? -quote : quote) ||
            (fee != 0 && !apply_delta_to(candidate, event.commission_asset, -fee))) {
            return LedgerApplyResult::ArithmeticOverflow;
        }
        return LedgerApplyResult::Applied;
    }

    [[nodiscard]] LedgerApplyResult apply(const CanonicalSpotExecution& event) noexcept {
        const auto verdict = check(event);
        if (verdict != LedgerApplyResult::Applied) return verdict;

        const auto before_assets = assets_;
        const auto before_orders = orders_;
        const auto before_order_count = order_count_;
        auto* order = find_order(event.exchange_order_id);
        if (order == nullptr) {
            order = &orders_[order_count_++];
            order->exchange_order_id = event.exchange_order_id;
            order->client_order_id = event.client_order_id;
            order->symbol_id = event.symbol_id;
        }
        order->cumulative_filled_qty_ticks = event.cumulative_filled_qty_ticks;
        order->cumulative_quote_qty_ticks = event.cumulative_quote_qty_ticks;

        const bool buy = event.side == OrderSide::Buy;
        std::int64_t base = 0, quote = 0, fee = 0;
        if (!ledger_rescale_exact(event.last_fill_qty_ticks, event.qty_scale, kBalanceScale, base) ||
            !ledger_rescale_exact(event.last_quote_qty_ticks, event.quote_scale, kBalanceScale, quote) ||
            !ledger_rescale_exact(event.commission_ticks, event.commission_scale, kBalanceScale, fee) ||
            !apply_delta_to(assets_, event.base_asset, buy ? base : -base) ||
            !apply_delta_to(assets_, event.quote_asset, buy ? -quote : quote) ||
            (fee != 0 && !apply_delta_to(assets_, event.commission_asset, -fee))) {
            assets_ = before_assets;
            orders_ = before_orders;
            order_count_ = before_order_count;
            return LedgerApplyResult::ArithmeticOverflow;
        }

        seen_.push_back(event);
        ++seen_count_;
        return LedgerApplyResult::Applied;
    }

    [[nodiscard]] std::int64_t balance_of(std::string_view asset) const noexcept {
        const auto* found = find_asset(asset);
        return found ? found->balance_ticks : 0;
    }

    [[nodiscard]] std::size_t event_count() const noexcept { return seen_count_; }
    [[nodiscard]] std::size_t order_count() const noexcept { return order_count_; }

    // Read-only views for reconciliation. They expose what the projection already holds and change nothing.
    struct AssetView {
        std::string_view asset;
        std::int64_t balance_ticks{0};  // kBalanceScale, net of posted fills and fees only
    };
    struct OrderView {
        std::int64_t exchange_order_id{0};
        std::uint32_t symbol_id{0};
        std::string_view client_order_id;
        std::int64_t cumulative_filled_qty_ticks{0};
        std::int64_t cumulative_quote_qty_ticks{0};
    };
    [[nodiscard]] std::size_t asset_count() const noexcept {
        return static_cast<std::size_t>(std::count_if(assets_.begin(), assets_.end(),
            [](const AssetBalance& asset) { return asset.asset[0] != '\0'; }));
    }
    // The execution already posted under this key, or null. Lets a feed recognise a redelivery.
    [[nodiscard]] const CanonicalSpotExecution* find_execution(const SpotPostingKey& key) const noexcept {
        return find_seen(key);
    }
    [[nodiscard]] bool asset_at(std::size_t index, AssetView& out) const noexcept {
        std::size_t seen = 0;
        for (const auto& asset : assets_) {
            if (asset.asset[0] == '\0') continue;
            if (seen++ == index) {
                out = AssetView{std::string_view(asset.asset), asset.balance_ticks};
                return true;
            }
        }
        return false;
    }
    [[nodiscard]] bool order_at(std::size_t index, OrderView& out) const noexcept {
        if (index >= order_count_) return false;
        const auto& order = orders_[index];
        out = OrderView{order.exchange_order_id, order.symbol_id, order.client_order_id.view(),
                        order.cumulative_filled_qty_ticks, order.cumulative_quote_qty_ticks};
        return true;
    }

    // --- Epoch carry-forward -------------------------------------------------------------------------------------------
    // A projection is bounded (orders, events, assets). To keep running past those bounds a store closes an epoch and starts
    // the next one from the ledger's OWN state, never from an exchange snapshot: the balances posted so far, the progress of
    // the orders that are still live, and a fence for every order that is not. A fence makes any later report under that
    // exchange order id a refusal (RetiredOrder), so a redelivered first fill of a closed order cannot be posted a second time.
    struct AssetBalance {
        char asset[kLedgerAssetNameLen]{};
        std::int64_t balance_ticks{0};
    };
    struct OrderProgress {
        std::int64_t exchange_order_id{0};
        std::uint32_t symbol_id{0};
        ClientOrderId client_order_id{};
        std::int64_t cumulative_filled_qty_ticks{0};
        std::int64_t cumulative_quote_qty_ticks{0};
    };
    struct RetiredFence {
        std::int64_t exchange_order_id{0};
        std::int64_t retired_at_ms{0};  // the caller's clock at the rotation that retired the order; never read from a fill
    };
    struct ProjectionSeed {
        std::array<AssetBalance, kLedgerMaxAssets> assets{};
        std::size_t order_count{0};
        std::array<OrderProgress, kLedgerMaxOrders> orders{};
        std::size_t fence_count{0};
        std::array<RetiredFence, kLedgerMaxFences> fences{};
    };

    [[nodiscard]] std::size_t fence_count() const noexcept { return fence_count_; }
    // True while this epoch holds progress for the exchange order (a fenced or never-posted order is not held).
    [[nodiscard]] bool has_order(std::int64_t exchange_order_id) const noexcept { return find_order(exchange_order_id) != nullptr; }
    [[nodiscard]] bool is_fenced(std::int64_t exchange_order_id) const noexcept {
        for (std::size_t i = 0; i < fence_count_; ++i) {
            if (fences_[i].exchange_order_id == exchange_order_id) return true;
        }
        return false;
    }

    // The state the next epoch starts from. `live_order_ids` are the exchange order ids that may still receive fills; they keep
    // their progress. Every other order of this epoch is fenced, retired at `now_ms`, on top of the fences already carried. A carried
    // fence lives for strictly less than `retention_ms`: one retired at or before now_ms - retention_ms is dropped here, which frees room under
    // kLedgerMaxFences. False (nothing written to `out`) for a non-positive `now_ms`, a negative `retention_ms`, or when the fences that
    // remain would not fit: the epoch is not rotated, never truncated. `out` is filled in place (a seed is ~64 KB: no second copy on the stack).
    [[nodiscard]] bool export_seed(std::span<const std::int64_t> live_order_ids, std::int64_t now_ms, std::int64_t retention_ms,
                                   ProjectionSeed& out) const noexcept {
        if (now_ms <= 0 || retention_ms < 0) return false;
        const std::int64_t cutoff = now_ms - retention_ms;  // both non-negative: no overflow
        const auto is_live = [&](std::int64_t id) { return std::find(live_order_ids.begin(), live_order_ids.end(), id) != live_order_ids.end(); };
        // Count first: a refusal must leave `out` as it was, and `out` is filled in place.
        std::size_t needed = 0;
        for (std::size_t i = 0; i < fence_count_; ++i) {
            if (fences_[i].retired_at_ms > cutoff) ++needed;
        }
        for (std::size_t i = 0; i < order_count_; ++i) {
            if (!is_live(orders_[i].exchange_order_id)) ++needed;
        }
        if (needed > kLedgerMaxFences) return false;
        out.assets = assets_;
        out.orders.fill(OrderProgress{});
        out.fences.fill(RetiredFence{});
        out.order_count = 0;
        out.fence_count = 0;
        for (std::size_t i = 0; i < fence_count_; ++i) {
            if (fences_[i].retired_at_ms > cutoff) out.fences[out.fence_count++] = fences_[i];
        }
        for (std::size_t i = 0; i < order_count_; ++i) {
            const auto& order = orders_[i];
            if (is_live(order.exchange_order_id)) {
                out.orders[out.order_count++] = order;
            } else {
                out.fences[out.fence_count++] = RetiredFence{order.exchange_order_id, now_ms};
            }
        }
        return true;
    }

    // Starts an EMPTY projection from a seed. False (nothing changed) when this projection is not empty or the seed is not well formed:
    // an asset name that is not valid or repeats, an order or fence id that repeats or is not positive, a fence that is also a live order.
    [[nodiscard]] bool load_seed(const ProjectionSeed& seed) noexcept {
        if (seen_count_ != 0 || order_count_ != 0 || fence_count_ != 0 || asset_count() != 0) return false;
        if (seed.order_count > kLedgerMaxOrders || seed.fence_count > kLedgerMaxFences) return false;
        for (std::size_t i = 0; i < seed.assets.size(); ++i) {
            const auto& a = seed.assets[i];
            if (a.asset[0] == '\0') {
                if (a.balance_ticks != 0 || !std::all_of(std::begin(a.asset), std::end(a.asset), [](char c) { return c == '\0'; })) return false;
                continue;
            }
            if (!valid_ledger_fixed_asset(a.asset)) return false;
            for (std::size_t j = 0; j < i; ++j) {
                if (std::memcmp(seed.assets[j].asset, a.asset, sizeof(a.asset)) == 0) return false;
            }
        }
        for (std::size_t i = 0; i < seed.order_count; ++i) {
            const auto& o = seed.orders[i];
            if (o.exchange_order_id <= 0 || !valid_ledger_coid(o.client_order_id) || o.cumulative_filled_qty_ticks < 0 ||
                o.cumulative_quote_qty_ticks < 0) return false;
            for (std::size_t j = 0; j < i; ++j) {
                if (seed.orders[j].exchange_order_id == o.exchange_order_id) return false;
            }
        }
        for (std::size_t i = 0; i < seed.fence_count; ++i) {
            const auto id = seed.fences[i].exchange_order_id;
            if (id <= 0 || seed.fences[i].retired_at_ms <= 0) return false;
            for (std::size_t j = 0; j < seed.order_count; ++j) {
                if (seed.orders[j].exchange_order_id == id) return false;
            }
        }
        // A fence id may appear once. Sorted copy and an adjacent compare: n log n, where the pairwise scan this replaced was ~8.4 million compares (~9 ms)
        // on a full table. 32 KB on the stack, no allocation.
        if (seed.fence_count > 1) {
            std::array<std::int64_t, kLedgerMaxFences> ids{};
            for (std::size_t i = 0; i < seed.fence_count; ++i) ids[i] = seed.fences[i].exchange_order_id;
            const auto last = ids.begin() + static_cast<std::ptrdiff_t>(seed.fence_count);
            std::sort(ids.begin(), last);
            if (std::adjacent_find(ids.begin(), last) != last) return false;
        }
        assets_ = seed.assets;
        order_count_ = seed.order_count;
        for (std::size_t i = 0; i < seed.order_count; ++i) orders_[i] = seed.orders[i];
        fence_count_ = seed.fence_count;
        for (std::size_t i = 0; i < seed.fence_count; ++i) fences_[i] = seed.fences[i];
        return true;
    }

    [[nodiscard]] std::uint64_t state_hash() const noexcept {
        std::uint64_t h = 14'695'981'039'466'960'37ULL;
        h = ledger_hash_u64(h, seen_count_);
        for (std::size_t i = 0; i < seen_count_; ++i) h = ledger_hash_u64(h, hash_canonical_execution(seen_[i]));
        h = ledger_hash_u64(h, order_count_);
        for (const auto& order : orders_) {
            h = ledger_hash_u64(h, std::bit_cast<std::uint64_t>(order.exchange_order_id));
            h = ledger_hash_u64(h, order.symbol_id);
            h = ledger_hash_bytes(h, order.client_order_id.id, sizeof(order.client_order_id.id));
            h = ledger_hash_u64(h, std::bit_cast<std::uint64_t>(order.cumulative_filled_qty_ticks));
            h = ledger_hash_u64(h, std::bit_cast<std::uint64_t>(order.cumulative_quote_qty_ticks));
        }
        for (const auto& asset : assets_) {
            h = ledger_hash_bytes(h, asset.asset, sizeof(asset.asset));
            h = ledger_hash_u64(h, std::bit_cast<std::uint64_t>(asset.balance_ticks));
        }
        h = ledger_hash_u64(h, fence_count_);
        for (std::size_t i = 0; i < fence_count_; ++i) {
            h = ledger_hash_u64(h, std::bit_cast<std::uint64_t>(fences_[i].exchange_order_id));
            h = ledger_hash_u64(h, std::bit_cast<std::uint64_t>(fences_[i].retired_at_ms));
        }
        return h;
    }

private:
    [[nodiscard]] const CanonicalSpotExecution* find_seen(const SpotPostingKey& key) const noexcept {
        for (std::size_t i = 0; i < seen_count_; ++i) {
            if (posting_key_of(seen_[i]) == key) return &seen_[i];
        }
        return nullptr;
    }

    [[nodiscard]] const OrderProgress* find_order(std::int64_t exchange_order_id) const noexcept {
        for (std::size_t i = 0; i < order_count_; ++i) {
            if (orders_[i].exchange_order_id == exchange_order_id) return &orders_[i];
        }
        return nullptr;
    }
    [[nodiscard]] OrderProgress* find_order(std::int64_t exchange_order_id) noexcept {
        return const_cast<OrderProgress*>(static_cast<const SpotLedgerProjection*>(this)->find_order(exchange_order_id));
    }

    [[nodiscard]] const AssetBalance* find_asset(std::string_view name) const noexcept {
        for (const auto& asset : assets_) {
            if (std::string_view(asset.asset) == name) return &asset;
        }
        return nullptr;
    }

    [[nodiscard]] std::size_t assets_required(const CanonicalSpotExecution& event) const noexcept {
        const auto occupied = static_cast<std::size_t>(std::count_if(assets_.begin(), assets_.end(),
            [](const AssetBalance& asset) { return asset.asset[0] != '\0'; }));
        std::size_t required = 0;
        if (!find_asset(event.base_asset)) ++required;
        if (!find_asset(event.quote_asset)) ++required;
        if (event.commission_ticks != 0 && !find_asset(event.commission_asset) &&
            std::string_view(event.commission_asset) != std::string_view(event.base_asset) &&
            std::string_view(event.commission_asset) != std::string_view(event.quote_asset)) ++required;
        return occupied + required;
    }

    [[nodiscard]] static bool apply_delta_to(std::array<AssetBalance, kLedgerMaxAssets>& balances,
                                             std::string_view name, std::int64_t delta) noexcept {
        if (delta == 0) return true;
        for (auto& asset : balances) {
            if (std::string_view(asset.asset) == name) return ledger_checked_add(asset.balance_ticks, delta, asset.balance_ticks);
        }
        for (auto& asset : balances) {
            if (asset.asset[0] != '\0') continue;
            if (name.size() >= sizeof(asset.asset)) return false;
            std::memcpy(asset.asset, name.data(), name.size());
            asset.balance_ticks = delta;
            return true;
        }
        return false;
    }

    std::vector<CanonicalSpotExecution> seen_{};
    std::size_t seen_count_{0};
    std::array<OrderProgress, kLedgerMaxOrders> orders_{};
    std::size_t order_count_{0};
    std::array<AssetBalance, kLedgerMaxAssets> assets_{};
    std::array<RetiredFence, kLedgerMaxFences> fences_{};
    std::size_t fence_count_{0};
};

}  // namespace hy
