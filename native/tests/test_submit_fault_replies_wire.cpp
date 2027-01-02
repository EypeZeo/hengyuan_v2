// SPDX-License-Identifier: proprietary
// test_submit_fault_replies_wire.cpp -- an order POST that gets no usable answer (fault cases FI-006: 5xx and timeout codes; FI-007: the connection is
// reset or cut), against a local TLS exchange (test_helpers/tls_routing_acceptor.hpp). The property is the whole path, not one component: the order is sent
// once, stays unknown and held, the same intent cannot leave again, and it is settled only by querying its own client order id.
//
// Real: orchestrate_submit(), the composite SubmitPort over BinancePrivateRestClient (signing, TLS, reply classification), poll_once() with
// query_order_adapter(), the durable-first reconcile publisher and drain_hot_inputs(). Scripted: the exchange's answers, the durable port (FakeAudit) and
// the reconcile loop's clock.

#include "test_helpers/never_sent_fixture.hpp"

#include <hengyuan/binance_submit_adapter.hpp>
#include <hengyuan/order_tracker.hpp>

#include "binance_private_rest_test_hooks.hpp"
#include "reconcile_test_clock.hpp"
#include "test_helpers/bound_test_credentials.hpp"
#include "test_helpers/tls_routing_acceptor.hpp"
#include "test_symbol_registry_fakes.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

using hy::BinancePrivateRestClient;
using hy::BinancePrivateRestClientTestHooks;
using hy::test_helpers::BoundTestCredentials;
using hy::test_helpers::TlsRoutingAcceptor;
using Reply = TlsRoutingAcceptor::Reply;
using Request = TlsRoutingAcceptor::Request;

constexpr std::string_view kTimeoutCode =
    R"({"code":-1007,"msg":"Timeout waiting for response from backend server. Send status unknown; execution status unknown."})";
constexpr std::string_view kNoSuchOrder = R"({"code":-2013,"msg":"Order does not exist."})";
constexpr std::int64_t kExchangeOrderId = 12345;

std::string fixture_path(const char* filename) { return std::string(HY_TEST_FIXTURE_DIR) + "/" + filename; }

struct Fault {
    const char* name;
    Reply reply;
};

// What the POST can meet. None of these says whether the exchange has the order.
const std::vector<Fault>& faults() {
    static const std::vector<Fault> all = {
        {"500 without a code", Reply::answer(500, "{}")},
        {"502 from a gateway, not JSON", Reply::answer(502, "<html>Bad Gateway</html>")},
        {"503 unknown status", Reply::answer(503, R"({"code":-1000,"msg":"Unknown error, please check your request or try again later."})")},
        {"503 with -1007", Reply::answer(503, std::string(kTimeoutCode))},
        {"504 with -1007", Reply::answer(504, std::string(kTimeoutCode))},
        {"400 with -1007, which the rejection allowlist leaves out", Reply::answer(400, std::string(kTimeoutCode))},
        {"200 that is not JSON", Reply::answer(200, "OK")},
        {"no answer before the read timeout", Reply::silent()},
        {"the connection is closed without a byte", Reply::drop()},
        {"a 200 body cut off in transit", Reply::cut_short(std::string(200, 'x'))},
        {"bytes that are not HTTP", Reply::raw("garbage\r\n\r\n")},
    };
    return all;
}

class SubmitFaultRepliesWire : public hy::test_helpers::never_sent::NeverSentOrchestratorFixture {
protected:
    // One exchange and one process per fault: every case starts from the fixture's clean state.
    void SetUp() override {
        NeverSentOrchestratorFixture::SetUp();
        rules_.quote_scale = 8;
        ctx_.fill_context = &fill_context_;
        ctx_.position_truth = &truth_;
        ctx_.to_reconcile = to_reconcile_.get();
        ctx_.reconcile_events = events_.get();
        ASSERT_TRUE(publisher_.set_port(ctx_.durable_audit));
        ctx_.reconcile_durable = &publisher_;
        ASSERT_TRUE(registry_.refresh_from_exchange_info(sink_, hy::make_single_symbol_parsed(1'700'000'000'000, 0, 8, 1000)));
        rules_.rules_version = registry_.current_rules_version();
    }

    void connect(TlsRoutingAcceptor::Handler handler) {
        server_ = std::make_unique<TlsRoutingAcceptor>(fixture_path("test_leaf_cert_testnet_host.pem"),
                                                       fixture_path("test_leaf_key_testnet_host.pem"), std::move(handler));
        BoundTestCredentials creds{"faultwire"};
        ASSERT_TRUE(creds.ok());
        hy::PrivateRestConfig cfg;
        cfg.port = std::to_string(server_->port());
        cfg.read_timeout_ms = 2'000;  // long enough that a loaded test machine does not turn an answered query into a timeout
        client_ = std::make_unique<BinancePrivateRestClient>(hy::EnvironmentBinding::testnet(), creds.release(), freeze_, nullptr,
                                                             hy::EndpointWeightTable{}, cfg);
        BinancePrivateRestClientTestHooks::use_loopback(*client_, fixture_path("test_leaf_cert_testnet_host.pem"));
        BinancePrivateRestClientTestHooks::publish_fresh_clock(*client_);
        submit_ctx_ = {client_.get(), &registry_};
        ctx_.submit_port = hy::make_binance_submit_port(submit_ctx_);
    }

    // The reconcile loop for `ms` of its own time, ticking every 10 ms, with the hot thread draining behind it.
    void reconcile_for(std::int64_t ms) {
        const hy::QueryPort port{[](const hy::OrderExpectation& expected, void* client) noexcept {
                                     return hy::query_order_adapter(expected, client);
                                 },
                                 client_.get()};
        for (const std::int64_t end = clock_ms_ + ms; clock_ms_ < end; clock_ms_ += 10) {
            hy::poll_once(*tracker_, *to_reconcile_, *events_, port, hy::ReconcilePollPolicy{}, hy::test::reconcile_at_ms(clock_ms_));
            hy::drain_hot_inputs(ctx_);
        }
    }

    std::size_t sent(std::string_view method) const {
        std::size_t n = 0;
        for (const Request& r : server_->requests()) n += r.method == method ? 1U : 0U;
        return n;
    }

    std::string filled_order() const {
        const std::string coid(expected_coid().view());
        return R"({"symbol":"BTCUSDT","orderId":)" + std::to_string(kExchangeOrderId) + R"(,"clientOrderId":")" + coid +
               R"(","price":"1000.00000000","origQty":"0.00000010","executedQty":"0.00000010","cummulativeQuoteQty":"0.00010000",)" +
               R"("status":"FILLED","side":"BUY","type":"LIMIT","timeInForce":"GTC"})";
    }

    hy::RestRateLimitFreeze freeze_;
    std::unique_ptr<TlsRoutingAcceptor> server_;
    std::unique_ptr<BinancePrivateRestClient> client_;
    hy::SymbolRegistry registry_;
    hy::FakeSymbolRegistrySink sink_;
    hy::SubmitAdapterContext submit_ctx_{};
    hy::OrderFillContext fill_context_{};
    hy::PositionTruth truth_{};
    hy::ReconcileDurablePublisher publisher_{};
    std::unique_ptr<hy::OrderTracker> tracker_{std::make_unique<hy::OrderTracker>()};
    std::unique_ptr<hy::ToReconcileRing> to_reconcile_{std::make_unique<hy::ToReconcileRing>()};
    std::unique_ptr<hy::ReconcileEventRing> events_{std::make_unique<hy::ReconcileEventRing>()};
    std::int64_t clock_ms_{0};

    // The whole story for one answer to the POST.
    void run_one(const Fault& fault) {
        // The queries, in order: not visible yet, then a failing exchange, then the truth.
        std::string truth_body;
        int queries = 0;
        connect([&](const Request& request) {
            if (request.method == "POST") return fault.reply;
            ++queries;
            if (queries == 1) return Reply::answer(400, std::string(kNoSuchOrder));
            if (queries == 2) return Reply::answer(503, std::string(kTimeoutCode));
            return Reply::answer(200, truth_body);
        });
        truth_body = filled_order();
        const std::string coid(expected_coid().view());

        const hy::OrchestratorResult first = hy::orchestrate_submit(ctx_);
        EXPECT_EQ(first.gate, hy::OrchestratorGate::SubmitNetworkError);
        EXPECT_EQ(first.order.state, hy::OrderState::Ambiguous);
        EXPECT_EQ(sent("POST"), 1u);
        EXPECT_EQ(in_flight_.count(), 1u);
        ASSERT_EQ(fake_audit_.trace_count, 3u);
        EXPECT_EQ(fake_audit_.trace[2].record.resulting_state, hy::OrderState::Ambiguous);

        // The same intent again: refused on the held slot, before anything is written or sent.
        const hy::OrchestratorResult again = hy::orchestrate_submit(ctx_);
        EXPECT_EQ(again.gate, hy::OrchestratorGate::DuplicateInFlight);
        EXPECT_EQ(sent("POST"), 1u);
        EXPECT_EQ(fake_audit_.trace_count, 3u);

        // Two useless answers to the query prove nothing: still held, nothing written, nothing sent again.
        reconcile_for(300);
        EXPECT_EQ(queries, 2);
        EXPECT_EQ(in_flight_.count(), 1u);
        EXPECT_EQ(truth_.net_qty_ticks(ctx_.symbol_id), 0);
        EXPECT_EQ(fake_audit_.trace_count, 3u);

        reconcile_for(2'000);
        EXPECT_EQ(queries, 3) << "a settled order is not asked about again";
        EXPECT_EQ(in_flight_.count(), 0u);
        EXPECT_EQ(fill_context_.count(), 0u);
        EXPECT_EQ(truth_.net_qty_ticks(ctx_.symbol_id), 10) << "counted once";
        ASSERT_EQ(fake_audit_.trace_count, 4u);
        EXPECT_EQ(fake_audit_.trace[3].record.resulting_state, hy::OrderState::Filled);
        EXPECT_EQ(fake_audit_.trace[3].record.filled_qty_ticks, 10);
        EXPECT_EQ(fake_audit_.trace[3].record.exchange_order_id, kExchangeOrderId);

        EXPECT_EQ(sent("POST"), 1u);
        EXPECT_EQ(sent("GET"), 3u);
        for (const Request& r : server_->requests()) {
            const std::string_view key = r.method == "POST" ? "newClientOrderId=" : "origClientOrderId=";
            EXPECT_NE(r.target.find(std::string(key) + coid), std::string::npos) << r.method << " " << r.target;
        }
    }
};

// One TEST per answer, so that each starts from a clean fixture and a failure names the answer.
#define HY_FAULT_CASE(test_name, index)                 \
    TEST_F(SubmitFaultRepliesWire, test_name) {     \
        SCOPED_TRACE(faults().at(index).name);      \
        run_one(faults().at(index));                \
    }

HY_FAULT_CASE(Http500WithoutACodeIsSettledByQuery, 0)
HY_FAULT_CASE(Http502GatewayPageIsSettledByQuery, 1)
HY_FAULT_CASE(Http503UnknownStatusIsSettledByQuery, 2)
HY_FAULT_CASE(Http503TimeoutCodeIsSettledByQuery, 3)
HY_FAULT_CASE(Http504TimeoutCodeIsSettledByQuery, 4)
HY_FAULT_CASE(Http400TimeoutCodeIsNotARejection, 5)
HY_FAULT_CASE(Http200ThatIsNotJsonIsSettledByQuery, 6)
HY_FAULT_CASE(NoAnswerBeforeTheReadTimeoutIsSettledByQuery, 7)
HY_FAULT_CASE(ADroppedConnectionIsSettledByQuery, 8)
HY_FAULT_CASE(ACutBodyIsSettledByQuery, 9)
HY_FAULT_CASE(BytesThatAreNotHttpAreSettledByQuery, 10)
#undef HY_FAULT_CASE

// --- IOC: the reply normally says EXPIRED, and the order is closed by it -------------------------------------------

class IocRepliesWire : public SubmitFaultRepliesWire {
protected:
    void SetUp() override {
        SubmitFaultRepliesWire::SetUp();
        ctx_.order_type = hy::OrderType::LimitIoc;
        ctx_.qty_ticks = 20;
        bind_confirmation();
    }

    std::string ioc_order(std::string_view status, std::string_view executed, std::string_view quote,
                          std::string_view lifetime = "IOC") const {
        const std::string coid(expected_coid().view());
        return R"({"symbol":"BTCUSDT","orderId":)" + std::to_string(kExchangeOrderId) + R"(,"transactTime":1700000000000,"clientOrderId":")" +
               coid + R"(","price":"1000.00000000","origQty":"0.00000020","executedQty":")" + std::string(executed) +
               R"(","cummulativeQuoteQty":")" + std::string(quote) + R"(","status":")" + std::string(status) +
               R"(","side":"BUY","type":"LIMIT","timeInForce":")" + std::string(lifetime) + R"("})";
    }

    // The POST answers EXPIRED with `executed`: closed at once, through `taken_state`.
    void expect_closed_by_the_reply(std::string_view executed, std::string_view quote, std::int64_t filled,
                                    hy::OrderState taken_state) {
        std::string body;
        connect([&](const Request&) { return Reply::answer(200, body); });
        body = ioc_order("EXPIRED", executed, quote);

        const hy::OrchestratorResult result = hy::orchestrate_submit(ctx_);

        EXPECT_EQ(result.gate, hy::OrchestratorGate::SubmitExpired);
        EXPECT_EQ(result.order.state, hy::OrderState::Expired);
        EXPECT_EQ(result.order.filled_qty_ticks, filled);
        EXPECT_EQ(in_flight_.count(), 0u);
        EXPECT_EQ(fill_context_.count(), 0u);
        EXPECT_EQ(truth_.net_qty_ticks(ctx_.symbol_id), filled);
        EXPECT_EQ(sent("POST"), 1u);
        EXPECT_EQ(sent("GET"), 0u);
        ASSERT_EQ(server_->requests().size(), 1u);
        EXPECT_NE(server_->requests()[0].target.find("timeInForce=IOC"), std::string::npos);

        // Intent (which names the type), Prepared, taken, expired.
        ASSERT_EQ(fake_audit_.trace_count, 4u);
        EXPECT_EQ(fake_audit_.trace[0].record.detail_code, 1);
        EXPECT_EQ(fake_audit_.trace[2].record.resulting_state, taken_state);
        EXPECT_EQ(fake_audit_.trace[2].record.filled_qty_ticks, filled);
        EXPECT_EQ(fake_audit_.trace[3].record.event_type, hy::AuditEventType::OrderExpired);
        EXPECT_EQ(fake_audit_.trace[3].record.resulting_state, hy::OrderState::Expired);
        EXPECT_EQ(fake_audit_.trace[3].record.filled_qty_ticks, filled);
        EXPECT_EQ(fake_audit_.trace[3].record.exchange_order_id, kExchangeOrderId);
    }
};

TEST_F(IocRepliesWire, APartlyFilledOrderIsRecordedAsPartialThenExpired) {
    expect_closed_by_the_reply("0.00000010", "0.00010000", 10, hy::OrderState::PartialFill);
}

TEST_F(IocRepliesWire, AnUnfilledOrderIsRecordedAsAcceptedThenExpired) {
    expect_closed_by_the_reply("0.00000000", "0.00000000", 0, hy::OrderState::Accepted);
}

TEST_F(IocRepliesWire, AnExpiryThatCannotBeWrittenKeepsTheSlot) {
    std::string body;
    connect([&](const Request&) { return Reply::answer(200, body); });
    body = ioc_order("EXPIRED", "0.00000000", "0.00000000");
    fake_audit_.failing_event = hy::AuditEventType::OrderExpired;

    const hy::OrchestratorResult result = hy::orchestrate_submit(ctx_);

    EXPECT_EQ(result.gate, hy::OrchestratorGate::AuditWriteNotAcked);
    EXPECT_EQ(result.order.state, hy::OrderState::Accepted) << "the last state that reached the log";
    EXPECT_EQ(in_flight_.count(), 1u);
    EXPECT_EQ(fill_context_.count(), 1u);
}

TEST_F(IocRepliesWire, ALostReplyIsSettledByAQueryThatExpectsIoc) {
    std::string gtc_answer;
    std::string ioc_answer;
    int queries = 0;
    connect([&](const Request& request) {
        if (request.method == "POST") return Reply::answer(504, std::string(kTimeoutCode));
        return Reply::answer(200, ++queries == 1 ? gtc_answer : ioc_answer);
    });
    gtc_answer = ioc_order("EXPIRED", "0.00000000", "0.00000000", "GTC");
    ioc_answer = ioc_order("EXPIRED", "0.00000000", "0.00000000");

    const hy::OrchestratorResult first = hy::orchestrate_submit(ctx_);
    ASSERT_EQ(first.order.state, hy::OrderState::Ambiguous);
    reconcile_for(2'000);

    EXPECT_EQ(queries, 2) << "an answer naming the other lifetime is not about this order";
    EXPECT_EQ(in_flight_.count(), 0u);
    EXPECT_EQ(fill_context_.count(), 0u);
    ASSERT_EQ(fake_audit_.trace_count, 4u);
    EXPECT_EQ(fake_audit_.trace[3].record.resulting_state, hy::OrderState::Expired);
}

TEST_F(IocRepliesWire, AReplyThatSaysTheOrderRestsIsNotBelieved) {
    std::string body;
    connect([&](const Request&) { return Reply::answer(200, body); });
    body = ioc_order("NEW", "0.00000000", "0.00000000");

    const hy::OrchestratorResult result = hy::orchestrate_submit(ctx_);

    EXPECT_EQ(result.gate, hy::OrchestratorGate::SubmitNetworkError);
    EXPECT_EQ(result.order.state, hy::OrderState::Ambiguous);
    EXPECT_EQ(in_flight_.count(), 1u);
}

}  // namespace
