// SPDX-License-Identifier: proprietary
// test_tls_downgrade.cpp -- FI-024, the "handshake downgrade" part: a server that offers nothing newer than TLS 1.1 gets no request.
//
// The fixture (TlsResponseAcceptor, Protocol::Tls11Only) presents the same trusted, matching certificate as in the success-path tests and
// would answer 200, so the protocol version is the only thing left to refuse. Three things are checked per client: the call fails at the TLS
// handshake, the server's one handshake ended over the protocol version (not a certificate alert, a timeout or a reset), and the server never
// read a request. The raw read and the private stream also expose the client's own reason, which is checked too. TheFixtureServesAClientThatAcceptsTls11 is the positive control: without it a fixture that cannot speak
// TLS 1.1 at all would make every other test here pass.
//
// The WebSocket sessions do not create a TLS context, they are handed one; EveryProductionTlsContextIsATls12Client pins what they are handed.
// Synthetic credentials only; no real network access.

#include <gtest/gtest.h>
#include <hengyuan/binance_klines_rest.hpp>
#include <hengyuan/binance_private_rest.hpp>
#include <hengyuan/binance_rest_snapshot.hpp>

#include "binance_private_rest_test_hooks.hpp"
#include "test_helpers/bound_test_credentials.hpp"
#include "test_helpers/cxx_source_view.hpp"
#include "test_helpers/rest_test_seam_builder.hpp"
#include "test_helpers/server_time_body.hpp"
#include "test_helpers/tls_response_acceptor.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace net = boost::asio;
namespace http = boost::beast::http;
using hy::BinancePrivateRestClient;
using hy::EnvironmentBinding;
using hy::PrivateRestConfig;
using hy::PrivateRestError;
using hy::test_helpers::TlsResponseAcceptor;

std::string fixture_path(const char* filename) { return std::string(HY_TEST_FIXTURE_DIR) + "/" + filename; }

std::unique_ptr<TlsResponseAcceptor> make_tls11_server(std::string body) {
    return std::make_unique<TlsResponseAcceptor>(fixture_path("test_leaf_cert_testnet_host.pem"),
                                                 fixture_path("test_leaf_key_testnet_host.pem"), 200, std::move(body),
                                                 TlsResponseAcceptor::Protocol::Tls11Only);
}

hy::RestTestSeam trusted_seam() { return hy::RestTestSeamBuilder::loopback(fixture_path("test_leaf_cert_testnet_host.pem")); }

// The client returns as soon as its own side failed; the server reads the alert on its own thread a moment later.
std::vector<boost::system::error_code> wait_for_handshake(const TlsResponseAcceptor& server) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (server.handshakes().empty() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return server.handshakes();
}

// What the server makes of the refusal. The client rejects the TLS 1.1 ServerHello before it adopts that version, so its alert goes out in a
// TLS 1.2 record: OpenSSL reports the record's version, or the alert itself if it reads that far. A client that did speak TLS 1.1 and
// refused something else (the certificate, say) would send its alert in a TLS 1.1 record and end up with that alert's own reason.
bool is_version_refusal(const boost::system::error_code& error) {
    if (error.category() != net::error::get_ssl_category()) return false;
    const int reason = ERR_GET_REASON(static_cast<unsigned long>(error.value()));
    return reason == SSL_R_WRONG_VERSION_NUMBER || reason == SSL_R_TLSV1_ALERT_PROTOCOL_VERSION;
}

void expect_refused_for_the_version(const TlsResponseAcceptor& server) {
    const auto handshakes = wait_for_handshake(server);
    ASSERT_EQ(handshakes.size(), 1u) << "exactly one connection: no retry, no fallback";
    EXPECT_TRUE(handshakes[0]) << "the client completed a TLS 1.1 handshake";
    EXPECT_TRUE(is_version_refusal(handshakes[0])) << handshakes[0].message();
    EXPECT_TRUE(server.requests().empty()) << "a request was sent over the downgraded connection";
}

class PrivateRestTlsDowngrade : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(creds_.ok());
        ASSERT_TRUE(tracker_.configure(6000, 0, 6000, 0, 100, 0));
    }

    // A client whose clock is fresh, so that a signed call gets as far as the handshake.
    void connect_to(const TlsResponseAcceptor& server) {
        cfg_.port = std::to_string(server.port());
        client_ = std::make_unique<BinancePrivateRestClient>(EnvironmentBinding::testnet(), creds_.release(), freeze_, &tracker_,
                                                             hy::EndpointWeightTable{}, cfg_);
        hy::BinancePrivateRestClientTestHooks::use_loopback(*client_, fixture_path("test_leaf_cert_testnet_host.pem"));
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(*client_);
    }

    static hy::SymbolRules rules() {
        hy::SymbolRules r{};
        std::memcpy(r.symbol, "BTCUSDT", 7);
        r.is_trading = true;
        r.price_scale = 2;
        r.qty_scale = 6;
        r.quote_scale = 8;
        return r;
    }

    hy::test_helpers::BoundTestCredentials creds_{"tlsdowngrade"};
    hy::RestRateLimitFreeze freeze_;
    hy::SpotRateLimitTracker tracker_;
    PrivateRestConfig cfg_;
    std::unique_ptr<BinancePrivateRestClient> client_;
};

}  // namespace

TEST(TlsDowngradeFixture, TheFixtureServesAClientThatAcceptsTls11) {
    auto server = make_tls11_server("{}");
    net::io_context ioc;
    net::ssl::context ctx(net::ssl::context::tlsv11_client);
    SSL_CTX_set_security_level(ctx.native_handle(), 0);
    ctx.set_verify_mode(net::ssl::verify_peer);
    ctx.load_verify_file(fixture_path("test_leaf_cert_testnet_host.pem"));
    net::ssl::stream<net::ip::tcp::socket> stream(ioc, ctx);
    stream.lowest_layer().connect({net::ip::make_address("127.0.0.1"), server->port()});
    boost::system::error_code error;
    stream.handshake(net::ssl::stream_base::client, error);
    ASSERT_FALSE(error) << error.message();
    EXPECT_STREQ(SSL_get_version(stream.native_handle()), "TLSv1.1");

    http::write(stream, http::request<http::empty_body>{http::verb::get, "/probe", 11});
    boost::beast::flat_buffer buffer;
    http::response<http::string_body> answer;
    http::read(stream, buffer, answer);
    EXPECT_EQ(answer.result_int(), 200u);
    ASSERT_EQ(server->requests().size(), 1u);
    EXPECT_EQ(server->requests()[0].target, "/probe");
}

TEST_F(PrivateRestTlsDowngrade, TheServerTimeReadIsRefusedAndPublishesNoClock) {
    auto server = make_tls11_server(hy::test_helpers::current_server_time_body());
    connect_to(*server);
    const auto before = client_->clock_publisher().load().seq;
    EXPECT_EQ(client_->sync_clock(cfg_), PrivateRestError::TlsHandshake);
    EXPECT_EQ(client_->clock_publisher().load().seq, before);
    expect_refused_for_the_version(*server);
}

TEST_F(PrivateRestTlsDowngrade, TheSignedAccountReadIsRefused) {
    auto server = make_tls11_server(R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1.5","locked":"0.5"}]})");
    connect_to(*server);
    hy::AccountSnapshot out{};
    EXPECT_EQ(client_->fetch_account(out, cfg_), PrivateRestError::TlsHandshake);
    expect_refused_for_the_version(*server);
}

TEST_F(PrivateRestTlsDowngrade, TheOrderPostIsRefused) {
    auto server = make_tls11_server(
        R"({"symbol":"BTCUSDT","orderId":888,"clientOrderId":"tls-down-1","transactTime":1700000000000,"price":"50000.12",)"
        R"("origQty":"0.100000","executedQty":"0.000000","cummulativeQuoteQty":"0.00000000","status":"NEW","side":"BUY",)"
        R"("type":"LIMIT","timeInForce":"GTC"})");
    connect_to(*server);
    const auto answer = client_->submit_order("tls-down-1", 1, hy::OrderSide::Buy, hy::OrderType::Limit, 5'000'012, 100'000, rules(), cfg_);
    EXPECT_EQ(answer.outcome, hy::SubmitOutcome::NetworkError);
    expect_refused_for_the_version(*server);
}

TEST_F(PrivateRestTlsDowngrade, TheCancelDeleteIsRefusedAsNotSent) {
    auto server = make_tls11_server("{}");
    connect_to(*server);
    hy::OrderExpectation order{};
    std::memcpy(order.client_order_id.id, "tls-down-2", 10);
    order.symbol_id = 1;
    order.side = hy::OrderSide::Buy;
    order.order_type = hy::OrderType::Limit;
    order.intended_price_ticks = 5'000'012;
    order.intended_qty_ticks = 100'000;
    order.rules_snapshot_at_submit = rules();
    hy::SpotCancelIdentity cancel{};
    cancel.exchange_order_id = 12345;
    std::memcpy(cancel.cancel_client_order_id.id, "tls-down-alias", 14);
    const auto answer = client_->cancel_testnet_spot_order(order, cancel, cfg_);
    EXPECT_EQ(answer.error, PrivateRestError::TlsHandshake);
    EXPECT_EQ(answer.observation.outcome, hy::QueryOutcome::NotSent);
    expect_refused_for_the_version(*server);
}

TEST_F(PrivateRestTlsDowngrade, TheOperatorToolsRawReadIsRefused) {
    auto server = make_tls11_server("{}");
    connect_to(*server);
    hy::RawHttpAnswer out;
    hy::RestReadDiagnostics diagnostics;
    EXPECT_EQ(client_->fetch_account_raw(out, &diagnostics), PrivateRestError::TlsHandshake);
    EXPECT_EQ(ERR_GET_REASON(static_cast<unsigned long>(diagnostics.tls_error.value())), SSL_R_UNSUPPORTED_PROTOCOL)
        << diagnostics.tls_error.message();
    expect_refused_for_the_version(*server);
}

TEST_F(PrivateRestTlsDowngrade, TheExchangeInfoReadIsRefused) {
    auto server = make_tls11_server(R"({"serverTime":1700000000000,"symbols":[]})");
    connect_to(*server);
    hy::ParsedExchangeInfo out{};
    const std::string_view symbols[] = {"BTCUSDT"};
    EXPECT_EQ(client_->fetch_exchange_info(out, symbols, cfg_), PrivateRestError::TlsHandshake);
    expect_refused_for_the_version(*server);
}

TEST(PublicRestTlsDowngrade, TheKlinesReadIsRefused) {
    auto server = make_tls11_server("[]");
    hy::PublicRestConfig cfg;
    cfg.port = std::to_string(server->port());
    const auto answer = hy::fetch_public_body(EnvironmentBinding::testnet(), "/x", cfg, trusted_seam());
    EXPECT_EQ(answer.error, hy::PublicRestError::TlsHandshake);
    expect_refused_for_the_version(*server);
}

TEST(PublicRestTlsDowngrade, TheDepthSnapshotReadIsRefused) {
    auto server = make_tls11_server(R"({"lastUpdateId":1,"bids":[],"asks":[]})");
    hy::RestSnapshotConfig cfg;
    cfg.port = std::to_string(server->port());
    hy::FetchError error{};
    const auto answer = hy::fetch_depth_snapshot(EnvironmentBinding::testnet(), "BTCUSDT", 100'000'000, 100'000'000, cfg, error, trusted_seam());
    EXPECT_FALSE(answer.has_value());
    EXPECT_EQ(error, hy::FetchError::TlsHandshake);
    expect_refused_for_the_version(*server);
}

TEST(TlsDowngradeGuard, EveryProductionTlsContextIsATls12Client) {
    constexpr std::string_view kMethod = "ssl::context::";
    constexpr std::string_view kTls12Client = "tlsv12_client";
    std::size_t contexts = 0;
    for (const char* dir : {"include", "src"}) {
        for (const auto& entry : fs::recursive_directory_iterator(fs::path(HY_NATIVE_SOURCE_DIR) / dir)) {
            const std::string ext = entry.path().extension().string();
            if (!entry.is_regular_file() || (ext != ".hpp" && ext != ".cpp" && ext != ".h")) continue;
            std::ifstream in(entry.path(), std::ios::binary);
            const std::string code =
                hy::test_helpers::code_only(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
            for (std::size_t pos = code.find(kMethod); pos != std::string::npos; pos = code.find(kMethod, pos + 1)) {
                ++contexts;
                EXPECT_EQ(code.substr(pos + kMethod.size(), kTls12Client.size()), kTls12Client) << entry.path().string();
            }
            for (const char* loosens : {"set_min_proto_version", "set_max_proto_version", "set_security_level", "set_ssl_version"}) {
                EXPECT_EQ(code.find(loosens), std::string::npos) << loosens << " in " << entry.path().string();
            }
        }
    }
    EXPECT_GT(contexts, 0u) << "the scan no longer finds the contexts it is about";
}
