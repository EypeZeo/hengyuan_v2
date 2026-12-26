// SPDX-License-Identifier: proprietary
// test_rest_rate_limit_freeze_wire.cpp -- what the private REST client and the submit path do after HTTP 429/418 (L4 7.3; fault cases FI-012 and
// FI-013), against a local TLS exchange (test_helpers/tls_routing_acceptor.hpp): the client has to read Retry-After from what the exchange sent and
// put no further signed request on the wire until the wait is over. "On the wire" is checked at the exchange: request_count() and connection_count().
//
// The durable side of a refused cancel is in test_binance_private_rest.cpp (DurableCancelFixture), the raw reads in test_binance_private_rest_raw.cpp,
// the refusals inside the orchestrator with a scripted port in test_submit_final_gate.cpp.

#include "test_helpers/never_sent_fixture.hpp"

#include <hengyuan/binance_submit_adapter.hpp>
#include <hengyuan/order_tracker.hpp>

#include "binance_private_rest_test_hooks.hpp"
#include "reconcile_test_clock.hpp"
#include "test_helpers/bound_test_credentials.hpp"
#include "test_helpers/tls_routing_acceptor.hpp"
#include "test_symbol_registry_fakes.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using hy::AccountSnapshot;
using hy::BinancePrivateRestClient;
using hy::BinancePrivateRestClientTestHooks;
using hy::EnvironmentBinding;
using hy::OrderExpectation;
using hy::PrivateRestConfig;
using hy::PrivateRestError;
using hy::QueryOutcome;
using hy::RawHttpAnswer;
using hy::RestRateLimitFreeze;
using hy::SpotCancelIdentity;
using hy::SubmitOutcome;
using hy::SymbolRules;
using hy::test_helpers::BoundTestCredentials;
using hy::test_helpers::TlsRoutingAcceptor;
using Reply = TlsRoutingAcceptor::Reply;
using Request = TlsRoutingAcceptor::Request;
using std::chrono::seconds;
using std::chrono::steady_clock;

constexpr std::string_view kTooManyRequests = R"({"code":-1003,"msg":"Too many requests."})";
constexpr std::int64_t kNamelessWaitSeconds = 420;  // 300 s, the longest IP bucket window, + 120 s

std::string fixture_path(const char* filename) { return std::string(HY_TEST_FIXTURE_DIR) + "/" + filename; }

// A whole HTTP answer whose header lines the test writes itself (each ending in \r\n).
Reply answer_with_headers(int status, std::string_view header_lines, std::string_view body = kTooManyRequests) {
    return Reply::raw("HTTP/1.1 " + std::to_string(status) + " Status\r\n" + std::string(header_lines) +
                      "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" +
                      std::string(body));
}

SymbolRules btcusdt_rules() {
    SymbolRules rules{};
    std::memcpy(rules.symbol, "BTCUSDT", 7);
    rules.is_trading = true;
    rules.price_scale = 2;
    rules.qty_scale = 6;
    rules.quote_scale = 8;
    return rules;
}

hy::ClientOrderId client_order_id(std::string_view text) {
    hy::ClientOrderId id{};
    std::memcpy(id.id, text.data(), text.size());
    return id;
}

OrderExpectation expectation() {
    OrderExpectation e{};
    e.client_order_id = client_order_id("freeze-order");
    e.symbol_id = 1;
    e.side = hy::OrderSide::Buy;
    e.order_type = hy::OrderType::Limit;
    e.intended_price_ticks = 5'000'012;
    e.intended_qty_ticks = 100'000;
    e.rules_snapshot_at_submit = btcusdt_rules();
    return e;
}

SpotCancelIdentity cancel_identity() { return SpotCancelIdentity{12345, client_order_id("freeze-alias")}; }

// The local exchange and the clients of one process: they share one freeze, as the clients of a real process do.
class Exchange {
public:
    explicit Exchange(TlsRoutingAcceptor::Handler handler, TlsRoutingAcceptor::BeforeHandshakeHandler before_handshake = {})
        : server_(fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), std::move(handler),
                  std::move(before_handshake)) {}

    std::unique_ptr<BinancePrivateRestClient> client(RestRateLimitFreeze& freeze, hy::SpotRateLimitTracker* tracker = nullptr) const {
        BoundTestCredentials creds{"frzwire"};
        EXPECT_TRUE(creds.ok());
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server_.port());
        auto c = std::make_unique<BinancePrivateRestClient>(EnvironmentBinding::testnet(), creds.release(), freeze, tracker,
                                                            hy::EndpointWeightTable{}, cfg);
        BinancePrivateRestClientTestHooks::use_loopback(*c, fixture_path("test_leaf_cert_testnet_host.pem"));
        BinancePrivateRestClientTestHooks::publish_fresh_clock(*c);
        return c;
    }

    std::size_t requests() const { return server_.request_count(); }
    std::size_t connections() const { return server_.connection_count(); }
    std::vector<Request> seen() const { return server_.requests(); }

private:
    TlsRoutingAcceptor server_;
};

TlsRoutingAcceptor::Handler always(Reply reply) {
    return [reply](const Request&) { return reply; };
}

// Every signed call of the client, by name. `refused` calls it and says whether the answer is the one that means "the freeze refused it, nothing was
// sent" -- which is a different value in each method, and never the value of a request that went out.
struct SignedCall {
    const char* name;
    bool (*refused)(BinancePrivateRestClient&);
};

const std::vector<SignedCall>& signed_calls() {
    static const std::vector<SignedCall> all = {
        {"fetch_account",
         [](BinancePrivateRestClient& c) {
             AccountSnapshot out;
             return c.fetch_account(out) == PrivateRestError::RateLimitFrozen;
         }},
        {"query_order", [](BinancePrivateRestClient& c) { return c.query_order(expectation()).outcome == QueryOutcome::NotSent; }},
        {"query_spot_cancel_order",
         [](BinancePrivateRestClient& c) {
             return c.query_spot_cancel_order(expectation(), cancel_identity(), c.default_config()).outcome == QueryOutcome::NotSent;
         }},
        {"cancel_testnet_spot_order",
         [](BinancePrivateRestClient& c) {
             const auto r = c.cancel_testnet_spot_order(expectation(), cancel_identity(), c.default_config());
             return r.observation.outcome == QueryOutcome::NotSent && r.error == PrivateRestError::RateLimitFrozen;
         }},
        {"submit_order",
         [](BinancePrivateRestClient& c) {
             return c.submit_order("freeze-order", 1, hy::OrderSide::Buy, hy::OrderType::Limit, 5'000'012, 100'000, btcusdt_rules()).outcome ==
                    SubmitOutcome::NotSent;
         }},
        {"fetch_order_raw",
         [](BinancePrivateRestClient& c) {
             RawHttpAnswer out;
             return c.fetch_order_raw("BTCUSDT", "freeze-order", out) == PrivateRestError::RateLimitFrozen;
         }},
        {"fetch_account_raw",
         [](BinancePrivateRestClient& c) {
             RawHttpAnswer out;
             return c.fetch_account_raw(out) == PrivateRestError::RateLimitFrozen;
         }},
    };
    return all;
}

void configure(hy::SpotRateLimitTracker& tracker) { ASSERT_TRUE(tracker.configure(10'000, 0, 10'000, 0, 10'000, 0)); }

}  // namespace

// --- one 429/418 stops every signed request of the process -----------------------------------------------------------------------------------------

TEST(RateLimitFreezeWire, AfterOneRateLimitAnswerNoSignedCallReachesTheExchangeWhateverCallGotIt) {
    for (const int status : {429, 418}) {
        for (const SignedCall& first : signed_calls()) {
            Exchange exchange(always(answer_with_headers(status, "Retry-After: 3600\r\n")));
            RestRateLimitFreeze freeze;
            hy::SpotRateLimitTracker tracker;
            configure(tracker);
            const auto client = exchange.client(freeze, &tracker);
            const auto other_client = exchange.client(freeze, &tracker);

            EXPECT_FALSE(client->signed_sends_frozen());
            EXPECT_FALSE(first.refused(*client)) << first.name << ": this one went out, and its answer is not 'not sent'";
            ASSERT_EQ(exchange.requests(), 1u) << first.name << " " << status;
            EXPECT_TRUE(client->signed_sends_frozen()) << first.name << " " << status;
            EXPECT_TRUE(other_client->signed_sends_frozen()) << "one IP, one freeze";

            for (const SignedCall& next : signed_calls()) {
                EXPECT_TRUE(next.refused(*client)) << status << ": " << next.name << " after " << first.name;
                EXPECT_TRUE(next.refused(*other_client)) << status << ": " << next.name << " of a second client after " << first.name;
            }
            EXPECT_EQ(exchange.requests(), 1u) << status << " to " << first.name << ": nothing more was sent";
            EXPECT_EQ(exchange.connections(), 1u) << status << " to " << first.name << ": nor was a connection opened";
        }
    }
}

TEST(RateLimitFreezeWire, ARefusedCallSpendsNoBudget) {
    Exchange exchange(always(answer_with_headers(429, "Retry-After: 3600\r\n")));
    RestRateLimitFreeze freeze;
    freeze.record(418, hy::RetryAfterResult{});
    // A few requests' worth of budget in every lane: charged calls would have emptied it long before the end of the loop.
    hy::SpotRateLimitTracker tracker;
    ASSERT_TRUE(tracker.configure(1'000, 0, 30, 0, 30, 0));
    const auto client = exchange.client(freeze, &tracker);
    for (int i = 0; i < 50; ++i) {
        for (const SignedCall& call : signed_calls()) EXPECT_TRUE(call.refused(*client)) << call.name;
    }
    for (const auto lane : {hy::RateLimitLane::Strategy, hy::RateLimitLane::Reconciliation, hy::RateLimitLane::Emergency}) {
        EXPECT_TRUE(tracker.can_send_order(lane, 1));
    }
    EXPECT_EQ(exchange.connections(), 0u);
}

// --- what the answer says ----------------------------------------------------------------------------------------------------------------------------

TEST(RateLimitFreezeWire, TheWaitIsReadFromTheHeadersOfTheAnswer) {
    constexpr std::int64_t kOpen = 0;
    constexpr std::int64_t kForever = -1;
    struct Row {
        int status;
        const char* headers;
        std::int64_t wait_seconds;  // kOpen = no freeze, kForever = until the process ends
    };
    const std::vector<Row> rows = {
        {429, "Retry-After: 3600\r\n", 3600},
        {429, "retry-after:   3600  \r\n", 3600},  // names are case-insensitive, and the parser strips the blanks around a value
        {418, "Retry-After: 259200\r\n", 259200},
        {429, "Retry-After: 0\r\n", kOpen},
        {418, "Retry-After: 0\r\n", kOpen},
        {429, "", kNamelessWaitSeconds},
        {429, "Retry-After: -5\r\n", kNamelessWaitSeconds},
        {429, "Retry-After: soon\r\n", kNamelessWaitSeconds},
        {429, "Retry-After: Wed, 21 Oct 2026 07:28:00 GMT\r\n", kNamelessWaitSeconds},
        {429, "Retry-After: 10, 20\r\n", kNamelessWaitSeconds},
        {429, "Retry-After: 99999999999999999999\r\n", kForever},
        {418, "", kForever},
        {418, "Retry-After: soon\r\n", kForever},
        // several headers: the strictest reading wins, in whichever order they come
        {429, "Retry-After: 3600\r\nRetry-After: 10\r\n", 3600},
        {429, "Retry-After: 10\r\nRetry-After: 3600\r\n", 3600},
        {429, "Retry-After: 10\r\nRetry-After: soon\r\n", kNamelessWaitSeconds},
        {418, "Retry-After: 10\r\nRetry-After: soon\r\n", kForever},
        // no other status freezes anything, header or not
        {200, "Retry-After: 3600\r\n", kOpen},
        {400, "Retry-After: 3600\r\n", kOpen},
        {403, "Retry-After: 3600\r\n", kOpen},
        {503, "Retry-After: 3600\r\n", kOpen},
        {503, "", kOpen},
    };
    // The two signed coroutines read the headers separately, so both are asked.
    for (const bool raw : {false, true}) {
        for (const Row& row : rows) {
            Exchange exchange(always(answer_with_headers(row.status, row.headers)));
            RestRateLimitFreeze freeze;
            const auto client = exchange.client(freeze);
            const auto before = steady_clock::now();
            if (raw) {
                RawHttpAnswer out;
                EXPECT_EQ(client->fetch_account_raw(out), PrivateRestError::None);
                EXPECT_EQ(out.http_status, row.status);
            } else {
                AccountSnapshot out;
                const auto error = client->fetch_account(out);
                if (row.status != 200) {
                    EXPECT_EQ(error, PrivateRestError::HttpStatus) << row.status;
                }
            }
            const auto after = steady_clock::now();
            ASSERT_EQ(exchange.requests(), 1u);
            const std::string what = std::to_string(row.status) + " [" + row.headers + "] raw=" + std::to_string(raw);
            EXPECT_EQ(freeze.permanent(), row.wait_seconds == kForever) << what;
            if (row.wait_seconds == kForever) continue;
            if (row.wait_seconds == kOpen) {
                EXPECT_FALSE(freeze.frozen()) << what;
                continue;
            }
            EXPECT_TRUE(freeze.frozen(before + seconds(row.wait_seconds) - std::chrono::milliseconds(1))) << what << ": not a second less";
            EXPECT_FALSE(freeze.frozen(after + seconds(row.wait_seconds))) << what << ": and not more";
        }
    }
}

TEST(RateLimitFreezeWire, AnAnswerWhoseBodyNeverArrivesOrIsTooLongStillCounts) {
    const std::string promised(1000, 'x');
    const std::string over_the_cap = std::to_string(hy::response_cap_bytes(hy::ResponseKind::SignedJson) + 1);
    const std::vector<std::pair<const char*, Reply>> answers = {
        {"no header, the body is cut short", Reply::cut_short(429, promised)},
        {"the wait is named, the body never comes",
         Reply::raw("HTTP/1.1 429 Too Many Requests\r\nRetry-After: 3600\r\nContent-Length: 1000\r\n\r\n")},
        {"a body over the response cap",
         Reply::raw("HTTP/1.1 429 Too Many Requests\r\nRetry-After: 3600\r\nContent-Length: " + over_the_cap + "\r\n\r\n")},
        {"a header line that does not parse, after the wait",
         Reply::raw("HTTP/1.1 429 Too Many Requests\r\nRetry-After: 5\r\nthis is no header\r\nContent-Length: 0\r\n\r\n")},
    };
    for (const auto& [name, reply] : answers) {
        for (const bool raw : {false, true}) {
            Exchange exchange(always(reply));
            RestRateLimitFreeze freeze;
            hy::SpotRateLimitTracker tracker;
            configure(tracker);
            const auto client = exchange.client(freeze, &tracker);
            const auto before = steady_clock::now();
            if (raw) {
                RawHttpAnswer out;
                EXPECT_EQ(client->fetch_account_raw(out), PrivateRestError::Read) << name;
            } else {
                AccountSnapshot out;
                EXPECT_EQ(client->fetch_account(out), PrivateRestError::Read) << name;
            }
            ASSERT_EQ(exchange.requests(), 1u) << name;
            EXPECT_TRUE(freeze.frozen(before + seconds(kNamelessWaitSeconds - 1))) << name << " raw=" << raw;
            EXPECT_FALSE(freeze.permanent()) << name;
            for (const SignedCall& call : signed_calls()) EXPECT_TRUE(call.refused(*client)) << name << ": " << call.name;
            EXPECT_EQ(exchange.requests(), 1u) << name;
        }
    }
}

TEST(RateLimitFreezeWire, ALaterAnswerCannotShortenTheWait) {
    // Two requests are on their way. The other one is answered first ("wait an hour"), this one second, with a shorter wait or with none.
    for (const char* headers : {"Retry-After: 1\r\n", "Retry-After: 0\r\n", ""}) {
        RestRateLimitFreeze freeze;
        Exchange exchange([&freeze, headers](const Request&) {
            freeze.record(429, hy::parse_retry_after(429, "3600", 0));
            return answer_with_headers(429, headers);
        });
        const auto client = exchange.client(freeze);
        RawHttpAnswer out;
        ASSERT_EQ(client->fetch_account_raw(out), PrivateRestError::None);
        ASSERT_EQ(out.http_status, 429);
        EXPECT_TRUE(freeze.frozen(steady_clock::now() + seconds(3500))) << "'" << headers << "'";
    }
}

// --- the freeze arrives while a request is connecting -----------------------------------------------------------------------------------------------

TEST(RateLimitFreezeWire, AFreezeThatArrivesWhileConnectingStopsTheRequestBeforeItsFirstByte) {
    for (const SignedCall& call : signed_calls()) {
        RestRateLimitFreeze freeze;
        // The entry checks have passed: the TCP connection stands. Another request of the process is answered 429 now.
        Exchange exchange(always(answer_with_headers(200, "", "{}")), [&freeze](std::size_t) {
            freeze.record(429, hy::parse_retry_after(429, "3600", 0));
            return TlsRoutingAcceptor::BeforeHandshakeAction::Continue;
        });
        hy::SpotRateLimitTracker tracker;
        configure(tracker);
        const auto client = exchange.client(freeze, &tracker);
        EXPECT_TRUE(call.refused(*client)) << call.name;
        EXPECT_EQ(exchange.connections(), 1u) << call.name << ": it had got as far as connecting";
        EXPECT_EQ(exchange.requests(), 0u) << call.name << ": and nothing of it was written";
    }
}

// --- the wait ends -----------------------------------------------------------------------------------------------------------------------------------

TEST(RateLimitFreezeWire, WhenTheWaitIsOverRequestsGoOutAgain) {
    std::atomic<int> answered{0};
    Exchange exchange([&answered](const Request&) {
        return answered.fetch_add(1) == 0 ? answer_with_headers(429, "Retry-After: 1\r\n") : answer_with_headers(200, "", "{}");
    });
    RestRateLimitFreeze freeze;
    const auto client = exchange.client(freeze);
    RawHttpAnswer out;
    ASSERT_EQ(client->fetch_account_raw(out), PrivateRestError::None);
    ASSERT_EQ(out.http_status, 429);
    const auto frozen_at = steady_clock::now();
    ASSERT_EQ(client->fetch_account_raw(out), PrivateRestError::RateLimitFrozen);
    PrivateRestError error = PrivateRestError::RateLimitFrozen;
    while (error == PrivateRestError::RateLimitFrozen && steady_clock::now() < frozen_at + seconds(20)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        error = client->fetch_account_raw(out);
    }
    EXPECT_EQ(error, PrivateRestError::None);
    EXPECT_EQ(out.http_status, 200);
    EXPECT_GE(steady_clock::now() - frozen_at, std::chrono::milliseconds(900)) << "the second the exchange asked for was waited out";
    EXPECT_EQ(exchange.requests(), 2u);
}

// --- reconciliation -----------------------------------------------------------------------------------------------------------------------------------

TEST(RateLimitFreezeWire, AFrozenReconcileLoopNeitherAsksNorCountsNorConcludesAnything) {
    Exchange exchange(always(answer_with_headers(429, "Retry-After: 3600\r\n")));
    RestRateLimitFreeze freeze;
    const auto client = exchange.client(freeze);

    std::size_t calls = 0;
    struct Counted {
        BinancePrivateRestClient* client;
        std::size_t* calls;
    } counted{client.get(), &calls};
    const hy::QueryPort port{[](const OrderExpectation& expected, void* user_data) noexcept {
                                 const auto& c = *static_cast<Counted*>(user_data);
                                 ++*c.calls;
                                 return hy::query_order_adapter(expected, c.client);
                             },
                             &counted};

    const auto tracker = std::make_unique<hy::OrderTracker>();
    const auto to_reconcile = std::make_unique<hy::ToReconcileRing>();
    const auto events = std::make_unique<hy::ReconcileEventRing>();
    hy::OrderRecord order{};
    order.client_order_id = client_order_id("freeze-order");
    order.symbol_id = 1;
    order.side = hy::OrderSide::Buy;
    order.order_type = hy::OrderType::Limit;
    order.state = hy::OrderState::Ambiguous;
    order.intended_price_ticks = 5'000'012;
    order.intended_qty_ticks = 100'000;
    order.rules_snapshot_at_submit = btcusdt_rules();
    ASSERT_TRUE(to_reconcile->try_push(hy::ReconcileIngress{hy::InFlightHandle{0, 1}, order}));

    const hy::ReconcilePollPolicy policy{};
    // 6 s of a loop that ticks every 10 ms: past the sent-query criterion (5 queries and 5000 ms), short of the 15 s cap.
    for (std::int64_t t = 0; t <= 6'000; t += 10) {
        hy::poll_once(*tracker, *to_reconcile, *events, port, policy, hy::test::reconcile_at_ms(t));
    }
    EXPECT_EQ(exchange.requests(), 1u) << "the first query met the 429; no other left";
    EXPECT_EQ(calls, 31u) << "the loop asks at its base interval of 200 ms, not on every tick";
    std::size_t active = 0;
    tracker->for_each_active([&](hy::InFlightHandle, const hy::OrderRecord& record, std::int64_t) {
        ++active;
        EXPECT_EQ(record.state, hy::OrderState::Ambiguous) << "nothing was learned about it";
        EXPECT_EQ(record.query_attempts, 1) << "only the query that was sent counts";
    });
    EXPECT_EQ(active, 1u);
    hy::ReconcileEvent event{};
    EXPECT_FALSE(events->try_pop(event)) << "no verdict, no escalation";
}

// --- the order submit path, end to end ----------------------------------------------------------------------------------------------------------------

class RateLimitFreezeSubmit : public hy::test_helpers::never_sent::NeverSentOrchestratorFixture {
protected:
    void SetUp() override {
        NeverSentOrchestratorFixture::SetUp();
        ctx_.fill_context = &fill_context_;
        ctx_.to_reconcile = to_reconcile_.get();
        ASSERT_TRUE(registry_.refresh_from_exchange_info(sink_, hy::make_single_symbol_parsed(1'700'000'000'000, 0, 8, 1000)));
        rules_.rules_version = registry_.current_rules_version();
        // One order's worth of budget, so a reservation that is not given back shows.
        ASSERT_TRUE(rate_limiter_.configure(1, 0, 1, 0, 1, 0, hy::RateLimitBudgetSplit{100, 0, 0}));
    }

    void connect(TlsRoutingAcceptor::Handler handler, TlsRoutingAcceptor::BeforeHandshakeHandler before_handshake = {}) {
        exchange_ = std::make_unique<Exchange>(std::move(handler), std::move(before_handshake));
        client_ = exchange_->client(freeze_);
        submit_ctx_ = {client_.get(), &registry_};
        ctx_.submit_port = hy::make_binance_submit_port(submit_ctx_);
    }

    RestRateLimitFreeze freeze_;
    std::unique_ptr<Exchange> exchange_;
    std::unique_ptr<BinancePrivateRestClient> client_;
    hy::SymbolRegistry registry_;
    hy::FakeSymbolRegistrySink sink_;
    hy::SubmitAdapterContext submit_ctx_{};
    hy::OrderFillContext fill_context_{};
    std::unique_ptr<hy::ToReconcileRing> to_reconcile_{std::make_unique<hy::ToReconcileRing>()};
};

TEST_F(RateLimitFreezeSubmit, WhileFrozenAnOrderIsRefusedBeforeAnythingIsWrittenForIt) {
    connect(always(answer_with_headers(200, "", "{}")));
    freeze_.record(429, hy::parse_retry_after(429, "3600", 0));
    const auto result = hy::orchestrate_submit(ctx_);
    EXPECT_EQ(result.gate, hy::OrchestratorGate::RateLimitExhausted);
    EXPECT_EQ(result.order.state, hy::OrderState::Intent);
    EXPECT_FALSE(result.final_refusal.has_value());
    EXPECT_EQ(fake_audit_.durable_append_calls, 0u) << "a freeze can last days: no Intent frame per attempt";
    EXPECT_EQ(in_flight_.count(), 0u);
    EXPECT_TRUE(rate_limiter_.can_send_order(hy::RateLimitLane::Strategy, 1));
    EXPECT_EQ(exchange_->connections(), 0u);
}

TEST_F(RateLimitFreezeSubmit, AFreezeThatArrivesAfterTheClaimClosesTheOrderAsNeverSent) {
    connect(always(answer_with_headers(200, "", "{}")), [this](std::size_t) {
        freeze_.record(418, hy::RetryAfterResult{});
        return TlsRoutingAcceptor::BeforeHandshakeAction::Continue;
    });
    const auto result = hy::orchestrate_submit(ctx_);
    EXPECT_EQ(exchange_->connections(), 1u) << "the claim was won and the port was connecting";
    EXPECT_EQ(exchange_->requests(), 0u) << "no byte of the order left";
    EXPECT_EQ(result.gate, hy::OrchestratorGate::FinalAuthorizationRefused);
    EXPECT_EQ(result.final_refusal, hy::never_sent::Reason::SendsFrozenAfterClaim);
    EXPECT_EQ(result.closure, hy::ClosureAppendStatus::Appended);
    EXPECT_EQ(result.order.state, hy::OrderState::NeverSent);
    ASSERT_EQ(fake_audit_.trace_count, 3u);
    EXPECT_EQ(fake_audit_.trace[0].record.event_type, hy::AuditEventType::OrderIntentCreated);
    EXPECT_EQ(fake_audit_.trace[1].record.event_type, hy::AuditEventType::OrderSubmitPrepared);
    EXPECT_EQ(fake_audit_.trace[2].kind, hy::test_helpers::never_sent::TraceKind::ClosureAppend) << "and no Ambiguous frame";
    EXPECT_EQ(in_flight_.count(), 0u);
    EXPECT_EQ(fill_context_.count(), 0u);
    EXPECT_TRUE(rate_limiter_.can_send_order(hy::RateLimitLane::Strategy, 1)) << "the reservation came back";
    hy::ReconcileIngress ingress{};
    EXPECT_FALSE(to_reconcile_->try_pop(ingress)) << "there is nothing to ask the exchange about";
}

TEST_F(RateLimitFreezeSubmit, AnOrderAnsweredWith429StaysAmbiguousAndTheNextOneDoesNotLeave) {
    connect(always(answer_with_headers(429, "Retry-After: 3600\r\n")));
    const auto first = hy::orchestrate_submit(ctx_);
    EXPECT_EQ(exchange_->requests(), 1u);
    EXPECT_EQ(first.gate, hy::OrchestratorGate::SubmitNetworkError);
    EXPECT_EQ(first.order.state, hy::OrderState::Ambiguous) << "it was sent: the answer is no proof that it does not exist";
    EXPECT_EQ(in_flight_.count(), 1u);
    hy::ReconcileIngress ingress{};
    EXPECT_TRUE(to_reconcile_->try_pop(ingress));

    ASSERT_TRUE(rate_limiter_.configure(6000, 0, 6000, 0, 100, 0));  // budget is not what stops the next one
    const std::size_t frames = fake_audit_.durable_append_calls;
    ctx_.sequence = 2;
    const auto second = hy::orchestrate_submit(ctx_);
    EXPECT_EQ(second.gate, hy::OrchestratorGate::RateLimitExhausted);
    EXPECT_EQ(fake_audit_.durable_append_calls, frames);
    EXPECT_EQ(exchange_->requests(), 1u);
    EXPECT_EQ(in_flight_.count(), 1u) << "the first one is still held";
}
