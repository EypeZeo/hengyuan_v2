// hy_trader's single decision step (trader_decision.hpp), and the guard that this step of the program can send no order.

#include <gtest/gtest.h>
#include <hengyuan/trader_decision.hpp>

#include <array>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>

#include "test_helpers/cxx_source_view.hpp"

#ifndef HY_NATIVE_SOURCE_DIR
#error "HY_NATIVE_SOURCE_DIR must name the native/ directory (see native/CMakeLists.txt)"
#endif

using hy::AccountSnapshot;
using hy::AssetBalanceInput;
using hy::PlannedSide;
using hy::PlanReason;
using hy::SymbolRules;
using hy::TraderStatus;

namespace {

constexpr std::int64_t kUnit = 100'000'000;  // 1 at kBalanceScale

SymbolRules rules() {
    SymbolRules r;
    r.is_trading = true;
    r.price_scale = 2;
    r.qty_scale = 5;
    r.min_qty_ticks = 1;
    r.max_qty_ticks = 900'000'000;
    r.step_size_ticks = 1;
    r.min_notional_ticks = 5 * kUnit;
    return r;
}

// Hold 1,000 USDT of BTC, act at 2%, leave 1 BTC alone.
constexpr hy::TraderConfig kConfig{{1'000 * kUnit, 200}, kUnit};

AccountSnapshot account(std::int64_t btc_free, std::int64_t btc_locked = 0, std::int64_t usdt_locked = 0, bool can_trade = true) {
    const std::array<AssetBalanceInput, 2> balances{{{"BTC", btc_free, btc_locked}, {"USDT", 10'000 * kUnit, usdt_locked}}};
    AccountSnapshot out;
    EXPECT_EQ(hy::make_account_snapshot(1, can_trade, balances, out), hy::AccountSnapshotError::None);
    return out;
}

hy::TraderDecision decide(const AccountSnapshot& snapshot, double close = 50'000.0, const SymbolRules& r = rules()) {
    return hy::decide_trader_step(kConfig, r, snapshot, "BTC", "USDT", close, 1);
}

}  // namespace

TEST(TraderDecision, ProposesBuyingTheTargetOnTopOfTheReserve) {
    const auto result = decide(account(kUnit));
    ASSERT_EQ(result.status, TraderStatus::Decided);
    EXPECT_EQ(result.price_ticks, 5'000'000);
    EXPECT_EQ(result.holding_qty_ticks, 0);
    EXPECT_EQ(result.intent.side, PlannedSide::Buy);
    EXPECT_EQ(result.intent.qty_ticks, 2'000);  // 0.02 BTC
}

TEST(TraderDecision, ProposesSellingTheSurplusAndNeverTheReserve) {
    const auto result = decide(account(kUnit + 3'000'000));  // 0.03 BTC above the reserve: 1,500
    ASSERT_EQ(result.status, TraderStatus::Decided);
    EXPECT_EQ(result.intent.side, PlannedSide::Sell);
    EXPECT_EQ(result.intent.qty_ticks, 1'000);
    EXPECT_EQ(decide(account(kUnit + 2'000'000)).intent.reason, PlanReason::AtTarget);
}

TEST(TraderDecision, ProposesNothingWhileFundsAreLocked) {
    EXPECT_EQ(decide(account(kUnit, 1'000)).intent.reason, PlanReason::OrderInFlight);
    const auto resting_buy = decide(account(kUnit, 0, 1));
    EXPECT_EQ(resting_buy.intent.reason, PlanReason::OrderInFlight);
    EXPECT_EQ(resting_buy.intent.side, PlannedSide::None);
}

TEST(TraderDecision, AnythingUnreadableGivesNoIntent) {
    const auto expect_none = [](const hy::TraderDecision& result, TraderStatus status) {
        EXPECT_EQ(result.status, status);
        EXPECT_EQ(result.intent.side, PlannedSide::None);
    };
    const AccountSnapshot good = account(kUnit);
    SymbolRules halted = rules();
    halted.is_trading = false;
    expect_none(decide(good, 50'000.0, halted), TraderStatus::BadRules);
    SymbolRules no_step = rules();
    no_step.step_size_ticks = 0;
    expect_none(decide(good, 50'000.0, no_step), TraderStatus::BadRules);
    for (const double close : {0.0, -1.0, 1.0e30, std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()}) {
        expect_none(decide(good, close), TraderStatus::BadPrice);
    }
    expect_none(decide(account(kUnit, 0, 0, false)), TraderStatus::CannotTrade);
    expect_none(hy::decide_trader_step({kConfig.vehicle, -1}, rules(), good, "BTC", "USDT", 50'000.0, 1), TraderStatus::BadBalance);
}

TEST(TraderDecision, AnUnusableVehicleConfigurationGivesNoIntent) {
    const auto result = hy::decide_trader_step({{1'000 * kUnit, 1}, 0}, rules(), account(kUnit), "BTC", "USDT", 50'000.0, 1);
    EXPECT_EQ(result.target.decision, hy::RebalanceDecision::Invalid);
    EXPECT_EQ(result.intent.side, PlannedSide::None);
}

// This step of the program only logs, and it names one environment. The submitting step changes this test on purpose.
TEST(TraderProgramGuard, TestnetOnlyAndBuildsNoOrderPath) {
    std::ifstream file(std::string(HY_NATIVE_SOURCE_DIR) + "/src/hy_trader.cpp", std::ios::binary);
    ASSERT_TRUE(file.is_open());
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::string code = hy::test_helpers::code_only(text);
    for (const std::string_view absent : {"production", "SubmitPort", "submit_port", "submit_order", "cancel_order",
                                          "LiveSubmit", "ScopeTradingRuntime"}) {
        EXPECT_EQ(code.find(absent), std::string::npos) << absent;
    }
    EXPECT_NE(code.find("EnvironmentBinding::scope_testnet()"), std::string::npos);
}
