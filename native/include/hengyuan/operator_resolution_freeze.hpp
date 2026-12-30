// SPDX-License-Identifier: proprietary
// operator_resolution_freeze.hpp -- the offline operator tool and the 429/418 freeze in the store's control-plane log (durable_rate_freeze.hpp;
// docs/BINANCE_PRIVATE_REST_L4_SPEC.md 7.3.1).
//
// Governance: offline tool only, Boost-free. FreezeKeepingExchange is the exchange port the flow gets instead of the real one. It decides nothing about an
// answer; it only makes sure that
//   * nothing signed goes out while a recorded freeze holds: pass_recorded_freeze(), once, before the session begins;
//   * a freeze this run meets is in the log before anything else happens: after every signed request, and once more in the destructor, so a run that is
//     ended by a refusal or by an exception has written it as well. Only a process that dies between the answer and the record forgets it.
//
// WAIT OR REFUSE. A freeze that ends is waited out here, in the process, like --scope-run and --cancel-only do. Refusing with the time would be no
// alternative for a freeze that was recorded without exchange time: it is waited again in full by every process, so only a process that stays can serve it.
// A freeze without an end, a record that is not understood and an end that cannot be compared with the exchange's time are refusals.
//
// The log is written on the tool's one thread, which is also the thread that sends the requests.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <hengyuan/durable_rate_freeze.hpp>
#include <hengyuan/operator_resolution_ports.hpp>

namespace hy::operator_resolution {

class FreezeKeepingExchange final : public ExchangeReadPort {
public:
    // Every argument outlives this object. `freeze` is the one the signed requests of `exchange` obey, `clock` the one its server_time() sets, `host`
    // the one it connects to (empty: a passed freeze is left open in the log).
    FreezeKeepingExchange(ExchangeReadPort& exchange, RestRateLimitFreeze& freeze, const ClockOffsetPublisher& clock, std::string_view host,
                          DurableControlPlaneSink& log, SleepPort& sleeper, ConsolePort& err) noexcept
        : exchange_(exchange), freeze_(freeze), clock_(clock), host_(host), durable_(freeze, log), sleeper_(sleeper), err_(err) {}

    ~FreezeKeepingExchange() override {
        try {
            (void)save();
        } catch (...) {  // only the message can throw, and the record comes before it
        }
    }
    FreezeKeepingExchange(const FreezeKeepingExchange&) = delete;
    FreezeKeepingExchange& operator=(const FreezeKeepingExchange&) = delete;

    // Before the first signed request. True: no recorded freeze holds any more. False: the tool must not go on; why is on `err`.
    [[nodiscard]] bool pass_recorded_freeze() {
        RateFreezeRestore state = durable_.restore();
        if (state == RateFreezeRestore::NeedsExchangeTime && exchange_.server_time()) state = durable_.restore(clock_);
        if (state == RateFreezeRestore::NoFreeze) return true;
        if (state == RateFreezeRestore::Served) {
            err_.write_line("The recorded HTTP 429/418 freeze is over.");
            return close_passed_freeze();
        }
        err_.write_line(recorded_freeze_text(state, durable_.outstanding()));
        if (state != RateFreezeRestore::Frozen) {
            err_.write_line(state == RateFreezeRestore::NeedsExchangeTime
                                ? "error: the exchange's time could not be read, so nothing says whether this freeze is over. Nothing signed was sent."
                                : "error: waiting does not end this freeze. Nothing was sent.");
            return false;
        }
        const std::int64_t seconds = std::chrono::ceil<std::chrono::seconds>(RestRateLimitFreeze::Clock::duration(freeze_.observe().until_ticks) -
                                                                             RestRateLimitFreeze::Clock::now().time_since_epoch()).count();
        err_.write_line("Waiting " + std::to_string(seconds) + " s for the recorded freeze to end, with both logs locked (Ctrl+C ends the tool; the next "
                        "run waits again).");
        while (freeze_.frozen()) sleeper_.sleep_for(std::chrono::milliseconds(100));
        err_.write_line("The recorded freeze is over.");
        if (const std::string_view recorded = wait_record_text(durable_.record_wait_served()); !recorded.empty()) err_.write_line(recorded);
        return close_passed_freeze();
    }

    // Writes a freeze this run met. False: the log does not have all of it, so the tool may not end as a success.
    bool save() {
        const RateFreezePersist result = durable_.persist(clock_);
        if (result != RateFreezePersist::NothingNew) err_.write_line(met_freeze_text(durable_.known()));
        if (result == RateFreezePersist::Failed) err_.write_line(kFreezeNotRecordedText);
        return !durable_.failed();
    }

    std::optional<ExchangeMs> server_time() override { return exchange_.server_time(); }  // unsigned: it neither obeys the freeze nor starts one
    HttpRead query_order(std::string_view symbol, std::string_view client_order_id) override {
        return saved(exchange_.query_order(symbol, client_order_id));
    }
    HttpRead all_orders(std::string_view symbol, ExchangeMs start, ExchangeMs end, std::size_t limit) override {
        return saved(exchange_.all_orders(symbol, start, end, limit));
    }
    HttpRead open_orders() override { return saved(exchange_.open_orders()); }
    AccountView account() override { return saved(exchange_.account()); }

private:
    // A freeze whose named end has passed is closed by one recorded probe of the exchange's clock. False: the probe says to send nothing signed. The port
    // does not tell why a reading failed, and HTTP 429/418 is one of the reasons, so no answer counts as that.
    bool close_passed_freeze() {
        const RateFreezeClose closed = durable_.close_expired_deadline(clock_, host_, [this] {
            const std::optional<ExchangeMs> now = exchange_.server_time();
            return ServerTimeProbe{now.has_value(), false, now ? now->count() : 0};
        });
        if (const std::string_view text = freeze_close_text(closed); !text.empty()) err_.write_line(text);
        return closed != RateFreezeClose::Unverified && closed != RateFreezeClose::NotOver;
    }

    template <class Answer>
    Answer saved(Answer answer) {
        (void)save();
        return answer;
    }

    ExchangeReadPort& exchange_;
    RestRateLimitFreeze& freeze_;
    const ClockOffsetPublisher& clock_;
    std::string_view host_;
    DurableRateFreeze durable_;
    SleepPort& sleeper_;
    ConsolePort& err_;
};

}  // namespace hy::operator_resolution
