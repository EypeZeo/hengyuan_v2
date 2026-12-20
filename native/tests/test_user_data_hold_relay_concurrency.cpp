// SPDX-License-Identifier: proprietary
// LEDGER-01 verification aid, the threading half of user_data_hold_relay.hpp: the relay is the one consumer of the ring a session thread fills, and the
// one producer of the ring the loop thread drains. Under TSan this pins that it holds up that contract (a session thread producing, the loop thread
// pumping and draining) and that, while it holds events back for a while and lets them go, nothing is lost, repeated or reordered.
#include <gtest/gtest.h>
#include <hengyuan/binance_user_data_event.hpp>
#include <hengyuan/user_data_hold_relay.hpp>

#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

namespace {

TEST(UserDataHoldRelayConcurrency, ASessionThreadFeedingTheRelayWhileItHoldsAndReleasesLosesNothingAndKeepsTheOrder) {
    constexpr std::int64_t kEvents = 20'000;
    hy::UserDataWsEventRing source;
    hy::UserDataWsEventRing sink;
    hy::UserDataHoldRelay relay(source, sink, hy::UserDataHoldConfig{3, 4});  // every 3rd fill holds for 4 ticks of the test's own clock

    std::thread session([&] {
        for (std::int64_t seq = 1; seq <= kEvents; ++seq) {
            hy::UserDataWsEvent event{};
            event.exchange_order_id = seq;
            if (seq % 2 == 0) {  // half of them are fills
                event.kind = hy::UserDataEventKind::ExecutionReport;
                event.exec_type = hy::ExecutionType::Trade;
                event.trade_id = seq;
            } else {
                event.kind = hy::UserDataEventKind::OutboundAccountPosition;
            }
            while (!source.try_push(event)) std::this_thread::yield();  // the test wants every event: a real session drops (and revokes) instead
        }
    });

    std::vector<std::int64_t> seen;
    seen.reserve(static_cast<std::size_t>(kEvents));
    std::int64_t clock = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (static_cast<std::int64_t>(seen.size()) < kEvents && std::chrono::steady_clock::now() < deadline) {
        relay.pump(++clock);
        hy::UserDataWsEvent event{};
        while (sink.try_pop(event)) seen.push_back(event.exchange_order_id);
    }
    session.join();
    relay.release_all();
    hy::UserDataWsEvent event{};
    while (sink.try_pop(event)) seen.push_back(event.exchange_order_id);

    ASSERT_EQ(static_cast<std::int64_t>(seen.size()), kEvents);
    for (std::size_t i = 0; i < seen.size(); ++i) {
        ASSERT_EQ(seen[i], static_cast<std::int64_t>(i) + 1) << "event " << i;
    }
    EXPECT_GT(relay.holds_started(), 0u);
    EXPECT_EQ(relay.forwarded(), static_cast<std::uint64_t>(kEvents));
    EXPECT_EQ(relay.pending(), 0u);
}

}  // namespace
