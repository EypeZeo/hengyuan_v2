// hy_trader "strategy -> target position": constant-value rebalancing target (constant_value_target.hpp) and the way it feeds
// TargetPositionPlanner. Pure logic, no network.

#include <gtest/gtest.h>
#include <hengyuan/constant_value_target.hpp>
#include <hengyuan/target_position_planner.hpp>

#include <cstdint>
#include <limits>

using hy::ConstantValueConfig;
using hy::ConstantValueTarget;
using hy::PlannedSide;
using hy::PlanReason;
using hy::RebalanceDecision;
using hy::SymbolRules;

namespace {

constexpr std::int64_t kQuote = 100'000'000;  // 1 quote unit at kBalanceScale

// BTCUSDT-like: price in cents, quantity in 1e-5 BTC, minimum notional 5.
SymbolRules btc_rules() {
    SymbolRules rules;
    rules.price_scale = 2;
    rules.qty_scale = 5;
    rules.min_qty_ticks = 1;
    rules.step_size_ticks = 1;
    rules.min_notional_ticks = 5 * kQuote;
    return rules;
}

// Hold 1,000 quote, act at 2% (20 quote).
constexpr ConstantValueConfig kConfig{1'000 * kQuote, 200};

constexpr std::int64_t price(std::int64_t quote_units) { return quote_units * 100; }
constexpr std::int64_t kAt50k = 2'000;  // 0.02 BTC is worth 1,000 at 50,000

ConstantValueTarget target(std::int64_t at_price, std::int64_t holding) {
    return hy::constant_value_target(kConfig, btc_rules(), price(at_price), holding);
}

}  // namespace

TEST(ConstantValueTarget, BuysUpToTheTargetFromNothing) {
    const auto result = target(50'000, 0);
    EXPECT_EQ(result.decision, RebalanceDecision::Rebalance);
    EXPECT_EQ(result.qty_ticks, kAt50k);
}

TEST(ConstantValueTarget, HoldsInsideTheBandAndActsAtItsEdge) {
    // 0.02 BTC: worth 1,019.98 at 50,999 (inside), 1,020 at 51,000 (at the edge).
    EXPECT_EQ(target(50'999, kAt50k).decision, RebalanceDecision::Hold);
    EXPECT_EQ(target(50'999, kAt50k).qty_ticks, kAt50k);
    const auto sell = target(51'000, kAt50k);
    EXPECT_EQ(sell.decision, RebalanceDecision::Rebalance);
    EXPECT_EQ(sell.qty_ticks, 1'960);  // floor(1,000 / 51,000 BTC)

    EXPECT_EQ(target(49'001, kAt50k).decision, RebalanceDecision::Hold);
    const auto buy = target(49'000, kAt50k);
    EXPECT_EQ(buy.decision, RebalanceDecision::Rebalance);
    EXPECT_EQ(buy.qty_ticks, 2'040);  // floor(1,000 / 49,000 BTC)
}

TEST(ConstantValueTarget, WaitsWhenTheLotRoundedOrderWouldMissTheMinimumNotional) {
    // Band 5 = minimum notional 5: the order must also survive losing one step (0.5 at 50,000).
    const ConstantValueConfig tight{1'000 * kQuote, 50};
    const auto at = [&](std::int64_t holding) {
        return hy::constant_value_target(tight, btc_rules(), price(50'000), holding).decision;
    };
    EXPECT_EQ(at(kAt50k - 10), RebalanceDecision::Hold);       // 5.00 short
    EXPECT_EQ(at(kAt50k - 11), RebalanceDecision::Rebalance);  // 5.50 short
    EXPECT_EQ(at(kAt50k + 10), RebalanceDecision::Hold);
    EXPECT_EQ(at(kAt50k + 11), RebalanceDecision::Rebalance);
}

TEST(ConstantValueTarget, WorksWhenPriceAndQuantityCarryMoreDecimalsThanTheQuoteScale) {
    SymbolRules rules = btc_rules();
    rules.price_scale = 6;
    rules.qty_scale = 6;  // product at 12 decimals, quote thresholds at 8
    const std::int64_t at_two = 2'000'000;  // price 2.0
    const auto result = hy::constant_value_target(kConfig, rules, at_two, 0);
    EXPECT_EQ(result.decision, RebalanceDecision::Rebalance);
    EXPECT_EQ(result.qty_ticks, 500 * 1'000'000);
    EXPECT_EQ(hy::constant_value_target(kConfig, rules, at_two, result.qty_ticks).decision, RebalanceDecision::Hold);
}

TEST(ConstantValueTarget, EveryUnusableInputIsInvalidAndAsksForNoChange) {
    constexpr std::int64_t kHuge = std::numeric_limits<std::int64_t>::max() / 2;
    const auto check = [](const ConstantValueConfig& cfg, const SymbolRules& rules, std::int64_t px, std::int64_t holding) {
        const auto result = hy::constant_value_target(cfg, rules, px, holding);
        EXPECT_EQ(result.decision, RebalanceDecision::Invalid);
        EXPECT_EQ(result.qty_ticks, holding);
    };
    check(ConstantValueConfig{}, btc_rules(), price(50'000), 5);
    check({0, 200}, btc_rules(), price(50'000), 5);
    check({1'000 * kQuote, 0}, btc_rules(), price(50'000), 5);
    check({1'000 * kQuote, 10'001}, btc_rules(), price(50'000), 5);
    check({1'000 * kQuote, 49}, btc_rules(), price(50'000), 5);  // band 4.9 below the minimum notional 5
    check(kConfig, btc_rules(), 0, 5);
    check(kConfig, btc_rules(), price(50'000), -1);
    check(kConfig, btc_rules(), price(50'000), kHuge);  // price * holding overflows
    SymbolRules no_step = btc_rules();
    no_step.step_size_ticks = 0;
    check(kConfig, no_step, price(50'000), 5);
    SymbolRules too_fine = btc_rules();
    too_fine.price_scale = 18;
    too_fine.qty_scale = 18;
    check(kConfig, too_fine, price(50'000), 5);
    EXPECT_EQ(hy::constant_value_target({kHuge, 10'000}, btc_rules(), price(50'000), 0).decision,
              RebalanceDecision::Rebalance);  // a large target by itself does not overflow the band
}

// A price path driven through the planner: it buys, sells after a rise, buys after a fall, and leaves the operator's reserve alone.
TEST(ConstantValueTarget, DrivesThePlannerThroughBuysAndSells) {
    const SymbolRules rules = btc_rules();
    hy::PlannerConfig config;
    config.min_qty_ticks = rules.min_qty_ticks;
    config.step_size_ticks = rules.step_size_ticks;
    config.base_reserve_ticks = 100'000;  // 1 BTC that is not the strategy's
    hy::TargetPositionPlanner planner(config);

    std::int64_t account = config.base_reserve_ticks;
    const auto step = [&](std::int64_t at_price, std::uint64_t bar) {
        const auto wanted = hy::constant_value_target(kConfig, rules, price(at_price), planner.strategy_holding_ticks(account));
        planner.set_target_qty_ticks(wanted.qty_ticks);
        hy::PlannerInputs in;
        in.target_signal = 1.0;
        in.base_total_ticks = account;
        in.base_free_ticks = account;
        in.bar_index = bar;
        in.feed_valid = true;
        in.warmup_complete = true;
        in.order_in_flight_or_unknown = false;
        in.position_consistent = true;
        const auto intent = planner.plan(in);
        if (intent.side == PlannedSide::Buy) account += intent.qty_ticks;
        if (intent.side == PlannedSide::Sell) account -= intent.qty_ticks;
        return intent;
    };

    EXPECT_EQ(step(50'000, 1).side, PlannedSide::Buy);
    EXPECT_EQ(account, config.base_reserve_ticks + kAt50k);
    EXPECT_EQ(step(50'500, 2).reason, PlanReason::AtTarget);
    const auto sell = step(60'000, 3);
    EXPECT_EQ(sell.side, PlannedSide::Sell);
    EXPECT_EQ(sell.qty_ticks, kAt50k - 1'666);
    const auto buy = step(40'000, 4);
    EXPECT_EQ(buy.side, PlannedSide::Buy);
    EXPECT_EQ(buy.qty_ticks, 2'500 - 1'666);
    EXPECT_GE(account, config.base_reserve_ticks);

    // Below the reserve the strategy holds nothing; it buys its own position and never sells the operator's coins.
    account = config.base_reserve_ticks / 2;
    EXPECT_EQ(planner.strategy_holding_ticks(account), 0);
    EXPECT_EQ(step(50'000, 5).qty_ticks, kAt50k);
}
