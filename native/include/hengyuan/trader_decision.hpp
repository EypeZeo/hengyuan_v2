// SPDX-License-Identifier: proprietary
// trader_decision.hpp — hy_trader 的单步决策：一根已收盘 K 线加一份账户快照，得出“现在应该下什么单”。
//
// It composes constant_value_target() and TargetPositionPlanner and adds the two conversions they need: the bar's close (a
// double, as the kline codec delivers it) into price ticks, and the account's balances into a strategy holding. Pure logic --
// no I/O, no clock, no order type. Anything it cannot read gives a status other than Decided and no intent.
//
// NOT checked here: that the account balance agrees with a ledger of our own fills (the planner's position_consistent). There
// is no ledger wired to hy_trader yet; it is passed as true and has to become a real check before an order is sent.

#pragma once

#include <hengyuan/constant_value_target.hpp>
#include <hengyuan/target_position_planner.hpp>

#include <cmath>
#include <cstdint>
#include <string_view>

namespace hy {

struct TraderConfig {
    ConstantValueConfig vehicle;
    // Base asset the operator declares is not the strategy's, at kBalanceScale.
    std::int64_t base_reserve_balance_ticks{0};
};

enum class TraderStatus : std::uint8_t {
    Decided = 0,
    BadRules = 1,    // the symbol is not trading, or its filters cannot be used
    BadPrice = 2,
    BadBalance = 3,  // a balance is negative, overflows, or cannot be expressed at the quantity scale
    CannotTrade = 4,
};

inline constexpr const char* trader_status_name(TraderStatus status) noexcept {
    switch (status) {
        case TraderStatus::Decided: return "Decided";
        case TraderStatus::BadRules: return "BadRules";
        case TraderStatus::BadPrice: return "BadPrice";
        case TraderStatus::BadBalance: return "BadBalance";
        case TraderStatus::CannotTrade: return "CannotTrade";
    }
    return "?";
}

struct TraderDecision {
    TraderStatus status{TraderStatus::BadRules};
    std::int64_t price_ticks{0};
    std::int64_t holding_qty_ticks{0};
    ConstantValueTarget target{};
    PlannedIntent intent{};
};

// The nearest tick. A closed bar's price lies on the exchange's tick grid, so this recovers it from the double.
inline bool close_to_price_ticks(double close, std::uint8_t price_scale, std::int64_t& out) noexcept {
    std::int64_t scale = 0;
    if (!std::isfinite(close) || close <= 0.0 || !pow10_i64(price_scale, scale)) return false;
    const double scaled = close * static_cast<double>(scale);
    if (!(scaled < 9.0e18)) return false;
    const std::int64_t ticks = static_cast<std::int64_t>(std::llround(scaled));
    if (ticks <= 0) return false;
    out = ticks;
    return true;
}

inline TraderDecision decide_trader_step(const TraderConfig& cfg, const SymbolRules& rules, const AccountSnapshot& account,
                                         std::string_view base_asset, std::string_view quote_asset, double close,
                                         std::uint64_t bar_index) noexcept {
    TraderDecision out;
    if (!rules.is_trading || rules.min_qty_ticks <= 0 || rules.step_size_ticks <= 0 || rules.qty_scale > kBalanceScale) return out;
    if (!close_to_price_ticks(close, rules.price_scale, out.price_ticks)) {
        out.status = TraderStatus::BadPrice;
        return out;
    }
    if (!account.can_trade()) {
        out.status = TraderStatus::CannotTrade;
        return out;
    }

    // An asset the exchange does not list holds nothing.
    const AssetBalance* base = account.find(base_asset);
    const AssetBalance* quote = account.find(quote_asset);
    const std::int64_t base_free = base != nullptr ? base->free_ticks() : 0;
    const std::int64_t base_locked = base != nullptr ? base->locked_ticks() : 0;
    const std::int64_t quote_locked = quote != nullptr ? quote->locked_ticks() : 0;
    std::int64_t base_total = 0;
    std::int64_t total_qty = 0;
    std::int64_t free_qty = 0;
    std::int64_t reserve_qty = 0;
    if (base_locked < 0 || quote_locked < 0 || !checked_add(base_free, base_locked, base_total) ||
        !balance_to_qty_ticks(base_total, rules.qty_scale, total_qty) ||
        !balance_to_qty_ticks(base_free, rules.qty_scale, free_qty) ||
        !balance_to_qty_ticks(cfg.base_reserve_balance_ticks, rules.qty_scale, reserve_qty)) {
        out.status = TraderStatus::BadBalance;
        return out;
    }

    PlannerConfig planner_config;
    planner_config.min_qty_ticks = rules.min_qty_ticks;
    planner_config.step_size_ticks = rules.step_size_ticks;
    planner_config.max_qty_ticks = rules.max_qty_ticks;
    planner_config.base_reserve_ticks = reserve_qty;
    TargetPositionPlanner planner(planner_config);
    out.holding_qty_ticks = planner.strategy_holding_ticks(total_qty);
    out.target = constant_value_target(cfg.vehicle, rules, out.price_ticks, out.holding_qty_ticks);
    planner.set_target_qty_ticks(out.target.qty_ticks);

    PlannerInputs inputs;
    inputs.target_signal = 1.0;
    inputs.base_total_ticks = total_qty;
    inputs.base_free_ticks = free_qty;
    inputs.bar_index = bar_index;
    inputs.feed_valid = out.target.decision != RebalanceDecision::Invalid;
    inputs.warmup_complete = true;  // the rule has no history
    // Funds locked in either asset mean an order is resting on the account, whoever placed it.
    inputs.order_in_flight_or_unknown = base_locked > 0 || quote_locked > 0;
    inputs.position_consistent = true;  // see the file comment
    out.intent = planner.plan(inputs);
    out.status = TraderStatus::Decided;
    return out;
}

}  // namespace hy
