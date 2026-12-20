// SPDX-License-Identifier: proprietary
// user_data_hold_relay.hpp -- LEDGER-01 verification aid: makes the user-data stream arrive LATE, on purpose, so the order-side check can be seen to
// run on a real exchange.
//
// Why it exists. The reconcile gate (spot_ledger_reconcile_gate.hpp) asks the exchange's order records (spot_ledger_order_side_probe.hpp) only when a
// balance comparison finds a difference, and the only ordinary cause of one is a fill the stream has not delivered yet. The stream is nearly always faster
// than the periodic account fetch, so a real run almost never produces the situation (2026-12-13: 64 comparisons, no difference, the order side was never
// asked). Waiting for it is not a plan; this makes it happen.
//
// What it does. The session factory's ring (the source) is drained by this relay instead of by the pipeline; the relay forwards every event, in order, to
// the ring the pipeline drains (the sink). Every `period`-th fill report (ExecutionReport, ExecutionType::Trade, a real trade id) starts a hold: that event
// and everything behind it stay in the relay for `hold_ms`, then all of it is forwarded in the original order. The delay is upstream of the order tracker
// and of the ledger feeder alike, so an order whose fill is held is still an active order for both of them and the exchange has already filled it: exactly
// the lag the order-side check exists for. Nothing is altered, dropped or reordered; an event is only late.
//
// What it must never be. A way to change what the process believes: no event is edited, the relay never produces one, and when the hold is not asked for
// the relay does not exist (the harness hands the one ring to both sides). The harness starts it only for a Testnet scope run; anything else that sets the
// knob is refused at startup, not ignored.
//
// Threads: one. The relay is the only consumer of the source ring and the only producer of the sink ring, called from the harness loop thread, which is
// also the thread that drains the sink (hot_tick). No heap: the held events live in a fixed array.

#pragma once

#include <hengyuan/binance_user_data_event.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace hy {

inline constexpr std::uint32_t kUserDataHoldMaxPeriod = 1000;
inline constexpr std::int64_t kUserDataHoldMaxMs = 120'000;

struct UserDataHoldConfig {
    std::uint32_t period{0};   // every period-th fill report starts a hold; 0 = never
    std::int64_t hold_ms{0};   // how long the held event and everything behind it wait

    [[nodiscard]] constexpr bool enabled() const noexcept { return period != 0 && hold_ms > 0; }
};

// "<period>:<hold_ms>", for example "4:5000". Plain decimal digits only: no sign, no space, no leading zero, and both numbers at least 1 and within
// kUserDataHoldMaxPeriod / kUserDataHoldMaxMs. Anything else is refused (false), never read as "off".
[[nodiscard]] constexpr bool parse_user_data_hold(std::string_view text, UserDataHoldConfig& out) noexcept {
    const std::size_t colon = text.find(':');
    if (colon == std::string_view::npos) return false;
    const auto read = [](std::string_view digits, std::int64_t limit, std::int64_t& value) constexpr noexcept {
        if (digits.empty() || digits.size() > 7 || digits.front() == '0') return false;
        std::int64_t v = 0;
        for (const char c : digits) {
            if (c < '0' || c > '9') return false;
            v = v * 10 + (c - '0');
        }
        if (v < 1 || v > limit) return false;
        value = v;
        return true;
    };
    std::int64_t period = 0;
    std::int64_t hold_ms = 0;
    if (!read(text.substr(0, colon), static_cast<std::int64_t>(kUserDataHoldMaxPeriod), period)) return false;
    if (!read(text.substr(colon + 1), kUserDataHoldMaxMs, hold_ms)) return false;
    out.period = static_cast<std::uint32_t>(period);
    out.hold_ms = hold_ms;
    return true;
}

enum class UserDataHoldRequest : std::uint8_t {
    Off,                  // the knob is not set
    Active,               // set, a Testnet scope run, and well formed
    RefusedWrongRun,      // set for anything but a Testnet scope run (a production run, a preflight, a drill)
    RefusedMalformed,     // set for a Testnet scope run, but not <period>:<hold_ms>
};

struct UserDataHoldDecision {
    UserDataHoldRequest request{UserDataHoldRequest::Off};
    UserDataHoldConfig config{};
};

// What the harness does with HY_TESTNET_USER_DATA_HOLD. `requested`: the variable is set at all (empty counts); `testnet_scope_run`: this process is a
// --scope-run against the Testnet. Anything that delays the stream is refused outright for every other kind of run, whatever the text says, and a
// malformed text is never read as "off": a verification run that silently runs without the hold would be read as a pass.
[[nodiscard]] constexpr UserDataHoldDecision decide_user_data_hold(bool requested, std::string_view text, bool testnet_scope_run) noexcept {
    UserDataHoldDecision decision{};
    if (!requested) return decision;
    if (!testnet_scope_run) {
        decision.request = UserDataHoldRequest::RefusedWrongRun;
        return decision;
    }
    if (!parse_user_data_hold(text, decision.config)) {
        decision.request = UserDataHoldRequest::RefusedMalformed;
        decision.config = UserDataHoldConfig{};
        return decision;
    }
    decision.request = UserDataHoldRequest::Active;
    return decision;
}

class UserDataHoldRelay {
public:
    static constexpr std::size_t kCapacity = UserDataWsEventRing::capacity();

    UserDataHoldRelay(UserDataWsEventRing& source, UserDataWsEventRing& sink, UserDataHoldConfig config) noexcept
        : source_(source), sink_(sink), config_(config) {}

    UserDataHoldRelay(const UserDataHoldRelay&) = delete;
    UserDataHoldRelay& operator=(const UserDataHoldRelay&) = delete;

    [[nodiscard]] bool holding() const noexcept { return holding_; }
    [[nodiscard]] std::uint64_t holds_started() const noexcept { return holds_started_; }
    [[nodiscard]] std::uint64_t fills_seen() const noexcept { return fills_seen_; }
    [[nodiscard]] std::uint64_t forwarded() const noexcept { return forwarded_; }
    // A hold that ended before its time because the relay ran out of room for the events behind it (never a drop: they were forwarded, late by less).
    [[nodiscard]] std::uint64_t early_releases() const noexcept { return early_releases_; }
    [[nodiscard]] std::size_t pending() const noexcept { return count_; }

    // One pass: end a hold whose time has come, take what the source holds, forward what may go. `now_ms` is the loop's steady-clock reading.
    void pump(std::int64_t now_ms) noexcept {
        if (holding_ && now_ms >= release_at_ms_) holding_ = false;
        for (;;) {
            flush();
            if (count_ == kCapacity) {
                if (!holding_) break;  // the sink is full and nothing is held back: the sink's own consumer has to make room first
                holding_ = false;
                ++early_releases_;
                flush();
                if (count_ == kCapacity) break;
            }
            UserDataWsEvent event{};
            if (!source_.try_pop(event)) break;
            if (!holding_ && config_.enabled() && is_fill(event)) {
                ++fills_seen_;
                if (fills_seen_ % config_.period == 0) {
                    holding_ = true;
                    release_at_ms_ = now_ms + config_.hold_ms;
                    ++holds_started_;
                }
            }
            queue_[(first_ + count_) % kCapacity] = event;
            ++count_;
        }
        flush();
    }

    // The end of the run: every held event goes on, whatever the clock says. Whatever the sink cannot take stays (a full sink at shutdown is the sink
    // owner's to drain), and nothing is ever dropped here.
    void release_all() noexcept {
        holding_ = false;
        flush();
    }

private:
    [[nodiscard]] static constexpr bool is_fill(const UserDataWsEvent& event) noexcept {
        return event.kind == UserDataEventKind::ExecutionReport && event.exec_type == ExecutionType::Trade && event.trade_id >= 0;
    }

    void flush() noexcept {
        while (!holding_ && count_ > 0) {
            if (!sink_.try_push(queue_[first_])) return;
            first_ = (first_ + 1) % kCapacity;
            --count_;
            ++forwarded_;
        }
    }

    UserDataWsEventRing& source_;
    UserDataWsEventRing& sink_;
    UserDataHoldConfig config_;
    std::array<UserDataWsEvent, kCapacity> queue_{};
    std::size_t first_{0};
    std::size_t count_{0};
    bool holding_{false};
    std::int64_t release_at_ms_{0};
    std::uint64_t fills_seen_{0};
    std::uint64_t holds_started_{0};
    std::uint64_t forwarded_{0};
    std::uint64_t early_releases_{0};
};

}  // namespace hy
