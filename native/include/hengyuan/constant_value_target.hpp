// SPDX-License-Identifier: proprietary
// constant_value_target.hpp — hy_trader 的“策略 → 目标仓位”段：恒定市值再平衡的目标数量。
//
// This is the VERIFICATION VEHICLE chosen after stage B round 1 ended with "stop" (docs/STAGE_B_RESULT.md): no candidate strategy
// passed, so the trading process is exercised with a rule that claims no excess return. It holds a fixed quote VALUE of the base
// asset: when the holding is worth more than the target by at least the band it sells back to the target, when it is worth less it
// buys back to it. It therefore both buys and sells, needs no strategy cash account, and keeps no state -- after a restart the same
// balance and price give the same answer.
//
// It keeps buying while the price keeps falling. What bounds the total spent is the Owner-signed scope budget and the account,
// not this file.
//
// Pure integer logic. The result feeds TargetPositionPlanner::set_target_qty_ticks() with a target signal of 1.0; every gate,
// price filter and authorization stays where it is.

#pragma once

#include <hengyuan/account_truth.hpp>  // SymbolRules, checked_notional(), rescale_notional_*(), kBalanceScale

#include <cstdint>

namespace hy {

struct ConstantValueConfig {
    std::int64_t target_value_ticks{0};  // quote value to hold, at kBalanceScale
    std::uint32_t band_bps{0};           // act once the value is this far from the target, in basis points of the target
};

enum class RebalanceDecision : std::uint8_t {
    Invalid = 0,    // a fail-closed answer: the configuration, rules, price or holding cannot be used
    Hold = 1,       // inside the band, or the correction would be too small to place
    Rebalance = 2,  // qty_ticks differs from the holding
};

struct ConstantValueTarget {
    RebalanceDecision decision{RebalanceDecision::Invalid};
    // The quantity to hold. Equal to the holding unless the decision is Rebalance, so that a caller who plans anyway trades nothing.
    std::int64_t qty_ticks{0};
};

// `holding_qty_ticks` is the strategy's own holding (TargetPositionPlanner::strategy_holding_ticks()), at the symbol's qty scale;
// `price_ticks` is the last closed bar's close at the symbol's price scale.
inline ConstantValueTarget constant_value_target(const ConstantValueConfig& cfg, const SymbolRules& rules,
                                                 std::int64_t price_ticks, std::int64_t holding_qty_ticks) noexcept {
    const ConstantValueTarget invalid{RebalanceDecision::Invalid, holding_qty_ticks};
    const ConstantValueTarget hold{RebalanceDecision::Hold, holding_qty_ticks};
    if (cfg.target_value_ticks <= 0 || cfg.band_bps == 0 || cfg.band_bps > 10'000 || price_ticks <= 0 ||
        holding_qty_ticks < 0 || rules.step_size_ticks <= 0 || rules.min_notional_ticks < 0) {
        return invalid;
    }
    const int native_scale = static_cast<int>(rules.price_scale) + static_cast<int>(rules.qty_scale);
    const int quote_scale = static_cast<int>(kBalanceScale);

    // floor(target * bps / 10000), split so that the product cannot overflow.
    const std::int64_t bps = static_cast<std::int64_t>(cfg.band_bps);
    const std::int64_t band = cfg.target_value_ticks / 10'000 * bps + cfg.target_value_ticks % 10'000 * bps / 10'000;
    // A band below the exchange minimum would only ever propose orders that are refused.
    if (band <= 0 || band < rules.min_notional_ticks) return invalid;

    std::int64_t holding_native = 0;
    std::int64_t holding_value = 0;
    std::int64_t step_native = 0;
    std::int64_t step_value = 0;
    std::int64_t target_native = 0;
    if (!checked_notional(price_ticks, holding_qty_ticks, holding_native) ||
        !rescale_notional_floor(holding_native, native_scale, quote_scale, holding_value) ||
        !checked_notional(price_ticks, rules.step_size_ticks, step_native) ||
        !rescale_notional_ceil(step_native, native_scale, quote_scale, step_value) ||
        !rescale_notional_floor(cfg.target_value_ticks, quote_scale, native_scale, target_native)) {
        return invalid;
    }

    const std::int64_t deviation = holding_value >= cfg.target_value_ticks ? holding_value - cfg.target_value_ticks
                                                                          : cfg.target_value_ticks - holding_value;
    if (deviation < band) return hold;
    // The planner rounds the order down to whole lots, which can take up to one step off it. Below the minimum notional that
    // order would be refused on every bar, so wait until the price has moved far enough.
    std::int64_t smallest_placeable = 0;
    if (!checked_add(rules.min_notional_ticks, step_value, smallest_placeable)) return invalid;
    if (deviation < smallest_placeable) return hold;

    const std::int64_t target_qty = target_native / price_ticks;
    if (target_qty == holding_qty_ticks) return hold;
    return {RebalanceDecision::Rebalance, target_qty};
}

}  // namespace hy
