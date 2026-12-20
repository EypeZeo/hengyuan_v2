// SPDX-License-Identifier: proprietary
// LEDGER-01 verification aid: the user-data hold relay (user_data_hold_relay.hpp). What these tests pin: the knob is read strictly and anything else is refused
// rather than read as "off"; with the hold off every event passes in order and at once; every period-th FILL report (and only a fill) starts a hold in
// which that event and everything behind it wait, and they leave in the original order when the time is up; nothing is ever dropped, edited or reordered,
// whether the hold runs out of room, the sink is full, or the run ends first.
#include <gtest/gtest.h>
#include <hengyuan/binance_user_data_event.hpp>
#include <hengyuan/user_data_hold_relay.hpp>

#include <cstdint>
#include <string_view>
#include <vector>

namespace {

using hy::ExecutionType;
using hy::UserDataEventKind;
using hy::UserDataHoldConfig;
using hy::UserDataHoldRelay;
using hy::UserDataWsEvent;
using hy::UserDataWsEventRing;

constexpr UserDataHoldConfig parsed(std::string_view text) {
    UserDataHoldConfig config{};
    return hy::parse_user_data_hold(text, config) ? config : UserDataHoldConfig{0, -1};
}

static_assert(parsed("4:5000").period == 4 && parsed("4:5000").hold_ms == 5000 && parsed("4:5000").enabled());
static_assert(parsed("1:1").enabled() && parsed("1000:120000").enabled());
static_assert(parsed("").hold_ms == -1 && parsed("4").hold_ms == -1 && parsed(":5").hold_ms == -1 && parsed("4:").hold_ms == -1);
static_assert(parsed("0:5").hold_ms == -1 && parsed("4:0").hold_ms == -1 && parsed("04:5").hold_ms == -1 && parsed("4:05").hold_ms == -1);
static_assert(parsed("-4:5").hold_ms == -1 && parsed("+4:5").hold_ms == -1 && parsed("4:-5").hold_ms == -1 && parsed(" 4:5").hold_ms == -1 &&
              parsed("4:5 ").hold_ms == -1 && parsed("4:5:6").hold_ms == -1 && parsed("a:b").hold_ms == -1 && parsed("4.0:5").hold_ms == -1);
static_assert(parsed("1001:5").hold_ms == -1 && parsed("1000:120001").hold_ms == -1 && parsed("99999999:5").hold_ms == -1);
static_assert(!UserDataHoldConfig{}.enabled() && !UserDataHoldConfig{4, 0}.enabled() && !UserDataHoldConfig{0, 5}.enabled());

// The guard: the hold is for a Testnet scope run and nothing else, and a text that is not understood is a refusal, not "off".
using hy::decide_user_data_hold;
using hy::UserDataHoldRequest;
static_assert(decide_user_data_hold(false, "", true).request == UserDataHoldRequest::Off);
static_assert(decide_user_data_hold(false, "4:5000", false).request == UserDataHoldRequest::Off);
static_assert(decide_user_data_hold(true, "4:5000", true).request == UserDataHoldRequest::Active);
static_assert(decide_user_data_hold(true, "4:5000", true).config.period == 4 && decide_user_data_hold(true, "4:5000", true).config.hold_ms == 5000);
static_assert(decide_user_data_hold(true, "4:5000", false).request == UserDataHoldRequest::RefusedWrongRun);
static_assert(decide_user_data_hold(true, "garbage", false).request == UserDataHoldRequest::RefusedWrongRun);
static_assert(decide_user_data_hold(true, "", false).request == UserDataHoldRequest::RefusedWrongRun);
static_assert(decide_user_data_hold(true, "", true).request == UserDataHoldRequest::RefusedMalformed);
static_assert(decide_user_data_hold(true, "4", true).request == UserDataHoldRequest::RefusedMalformed);
static_assert(decide_user_data_hold(true, "0:0", true).request == UserDataHoldRequest::RefusedMalformed);
static_assert(!decide_user_data_hold(true, "4:x", true).config.enabled());
static_assert(!decide_user_data_hold(true, "4:5000", false).config.enabled());

UserDataWsEvent fill(std::int64_t seq) {
    UserDataWsEvent event{};
    event.kind = UserDataEventKind::ExecutionReport;
    event.exec_type = ExecutionType::Trade;
    event.trade_id = 1000 + seq;
    event.exchange_order_id = seq;
    return event;
}

UserDataWsEvent not_a_fill(std::int64_t seq) {
    UserDataWsEvent event{};
    event.kind = UserDataEventKind::ExecutionReport;
    event.exec_type = ExecutionType::New;
    event.exchange_order_id = seq;
    return event;
}

UserDataWsEvent account_position(std::int64_t seq) {
    UserDataWsEvent event{};
    event.kind = UserDataEventKind::OutboundAccountPosition;
    event.exchange_order_id = seq;
    return event;
}

class HoldRelayTest : public ::testing::Test {
protected:
    void feed(const UserDataWsEvent& event) { ASSERT_TRUE(source_.try_push(event)); }

    // What the pipeline would have drained, as the sequence numbers the events carry.
    std::vector<std::int64_t> drained() {
        std::vector<std::int64_t> out;
        UserDataWsEvent event{};
        while (sink_.try_pop(event)) out.push_back(event.exchange_order_id);
        return out;
    }

    UserDataWsEventRing source_;
    UserDataWsEventRing sink_;
};

TEST_F(HoldRelayTest, WithTheHoldOffEveryEventPassesAtOnceAndInOrder) {
    UserDataHoldRelay relay(source_, sink_, UserDataHoldConfig{});
    feed(not_a_fill(1));
    feed(fill(2));
    feed(fill(3));
    feed(account_position(4));
    relay.pump(0);
    EXPECT_EQ(drained(), (std::vector<std::int64_t>{1, 2, 3, 4}));
    EXPECT_FALSE(relay.holding());
    EXPECT_EQ(relay.holds_started(), 0u);
    EXPECT_EQ(relay.fills_seen(), 0u);
    EXPECT_EQ(relay.pending(), 0u);
}

TEST_F(HoldRelayTest, EveryPeriodthFillStartsAHoldAndThatEventAndEverythingBehindItWaitForTheTime) {
    UserDataHoldRelay relay(source_, sink_, UserDataHoldConfig{2, 5000});
    feed(not_a_fill(1));
    feed(fill(2));  // first fill: passes
    feed(fill(3));  // second fill: starts the hold
    feed(account_position(4));
    relay.pump(1000);
    EXPECT_EQ(drained(), (std::vector<std::int64_t>{1, 2}));
    EXPECT_TRUE(relay.holding());
    EXPECT_EQ(relay.holds_started(), 1u);
    EXPECT_EQ(relay.pending(), 2u);

    feed(fill(5));  // arrives during the hold: held behind the rest, and it does not count towards a second hold
    relay.pump(5999);
    EXPECT_TRUE(drained().empty());
    EXPECT_TRUE(relay.holding());
    EXPECT_EQ(relay.pending(), 3u);

    relay.pump(6000);  // 1000 + 5000: the hold is over
    EXPECT_EQ(drained(), (std::vector<std::int64_t>{3, 4, 5}));
    EXPECT_FALSE(relay.holding());
    EXPECT_EQ(relay.pending(), 0u);
    EXPECT_EQ(relay.holds_started(), 1u);
    EXPECT_EQ(relay.early_releases(), 0u);
}

TEST_F(HoldRelayTest, OnlyARealFillCountsTowardsAHold) {
    UserDataHoldRelay relay(source_, sink_, UserDataHoldConfig{1, 5000});
    feed(not_a_fill(1));
    feed(account_position(2));
    UserDataWsEvent no_trade_id = fill(3);
    no_trade_id.trade_id = -1;  // the exchange's own "no trade"
    feed(no_trade_id);
    UserDataWsEvent balance{};
    balance.kind = UserDataEventKind::BalanceUpdate;
    balance.exchange_order_id = 4;
    feed(balance);
    relay.pump(0);
    EXPECT_EQ(drained(), (std::vector<std::int64_t>{1, 2, 3, 4}));
    EXPECT_FALSE(relay.holding());
    EXPECT_EQ(relay.fills_seen(), 0u);

    feed(fill(5));
    relay.pump(0);
    EXPECT_TRUE(drained().empty());
    EXPECT_TRUE(relay.holding());
    EXPECT_EQ(relay.fills_seen(), 1u);
}

TEST_F(HoldRelayTest, AfterTheTimeTheNextPeriodthFillStartsTheNextHold) {
    UserDataHoldRelay relay(source_, sink_, UserDataHoldConfig{2, 1000});
    feed(fill(1));
    feed(fill(2));  // hold 1
    relay.pump(0);
    EXPECT_EQ(drained(), (std::vector<std::int64_t>{1}));
    relay.pump(1000);
    EXPECT_EQ(drained(), (std::vector<std::int64_t>{2}));
    feed(fill(3));
    feed(fill(4));  // hold 2
    relay.pump(2000);
    EXPECT_EQ(drained(), (std::vector<std::int64_t>{3}));
    EXPECT_TRUE(relay.holding());
    EXPECT_EQ(relay.holds_started(), 2u);
    relay.pump(3000);
    EXPECT_EQ(drained(), (std::vector<std::int64_t>{4}));
}

TEST_F(HoldRelayTest, ARelayThatRunsOutOfRoomEndsTheHoldEarlyAndLosesNothing) {
    UserDataHoldRelay relay(source_, sink_, UserDataHoldConfig{1, 100'000});
    constexpr std::int64_t kRoom = static_cast<std::int64_t>(UserDataWsEventRing::capacity());
    // A fill starts the hold; the events behind it fill the relay to its capacity.
    feed(fill(1));
    relay.pump(0);
    ASSERT_TRUE(relay.holding());
    for (std::int64_t i = 2; i <= kRoom; ++i) feed(account_position(i));
    relay.pump(1);
    // No room left to hold anything more: the hold ends before its time and everything leaves, in order, instead of the source ring filling up.
    EXPECT_EQ(relay.early_releases(), 1u);
    EXPECT_FALSE(relay.holding());
    EXPECT_EQ(relay.pending(), 0u);
    std::vector<std::int64_t> seen = drained();  // the sink holds exactly 64: make room before the next one
    feed(account_position(kRoom + 1));
    relay.pump(2);
    for (const std::int64_t v : drained()) seen.push_back(v);
    ASSERT_EQ(seen.size(), UserDataWsEventRing::capacity() + 1);
    for (std::size_t i = 0; i < seen.size(); ++i) EXPECT_EQ(seen[i], static_cast<std::int64_t>(i) + 1);
}

TEST_F(HoldRelayTest, AFullSinkDelaysButNeverDropsOrReorders) {
    UserDataHoldRelay relay(source_, sink_, UserDataHoldConfig{});
    for (std::int64_t i = 1; i <= static_cast<std::int64_t>(UserDataWsEventRing::capacity()); ++i) ASSERT_TRUE(sink_.try_push(account_position(i)));
    feed(account_position(101));
    feed(account_position(102));
    relay.pump(0);
    EXPECT_EQ(relay.pending(), 2u);
    EXPECT_EQ(relay.forwarded(), 0u);

    UserDataWsEvent event{};
    ASSERT_TRUE(sink_.try_pop(event));  // the consumer makes room for one
    relay.pump(1);
    EXPECT_EQ(relay.forwarded(), 1u);
    EXPECT_EQ(relay.pending(), 1u);

    std::vector<std::int64_t> seen = drained();
    relay.pump(2);
    for (const std::int64_t v : drained()) seen.push_back(v);
    ASSERT_FALSE(seen.empty());
    EXPECT_EQ(seen.back(), 102);
    EXPECT_EQ(seen[seen.size() - 2], 101);
    EXPECT_EQ(relay.pending(), 0u);
}

TEST_F(HoldRelayTest, TheEndOfTheRunReleasesWhatIsHeldWhateverTheClockSays) {
    UserDataHoldRelay relay(source_, sink_, UserDataHoldConfig{1, 120'000});
    feed(fill(1));
    feed(account_position(2));
    relay.pump(0);
    ASSERT_TRUE(relay.holding());
    EXPECT_TRUE(drained().empty());
    relay.release_all();
    EXPECT_EQ(drained(), (std::vector<std::int64_t>{1, 2}));
    EXPECT_FALSE(relay.holding());
    EXPECT_EQ(relay.pending(), 0u);
}

TEST_F(HoldRelayTest, TheEventsAreForwardedUnchanged) {
    UserDataHoldRelay relay(source_, sink_, UserDataHoldConfig{1, 10});
    UserDataWsEvent event = fill(7);
    event.generation = 3;
    event.cumulative_filled_qty_raw[0] = '1';
    event.cumulative_filled_qty_raw[1] = '5';
    event.subscription_id = 9;
    feed(event);
    relay.pump(0);
    relay.pump(10);
    UserDataWsEvent out{};
    ASSERT_TRUE(sink_.try_pop(out));
    EXPECT_EQ(out.exchange_order_id, 7);
    EXPECT_EQ(out.trade_id, event.trade_id);
    EXPECT_EQ(out.generation, 3u);
    EXPECT_EQ(out.subscription_id, 9);
    EXPECT_EQ(std::string_view(out.cumulative_filled_qty_raw), "15");
    EXPECT_EQ(out.kind, UserDataEventKind::ExecutionReport);
    EXPECT_EQ(out.exec_type, ExecutionType::Trade);
}

}  // namespace
