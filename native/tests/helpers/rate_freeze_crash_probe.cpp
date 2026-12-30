// Subprocess helper for the 429/418 restart tests (FI-012, FI-013), driven by test_rate_freeze_restart.cmake: one process signs a request, is answered
// 429 or 418 and leaves through std::_Exit; further processes open the same store and must not sign anything until the wait is over.
//
// Real: the store hy_r6_prepare_drill made, opened the way the harness opens it (open_existing_store(), open_store_control_log()), DurableRateFreeze, and
// BinancePrivateRestClient with its clock synchronization and signing over TLS. Local: the exchange (TlsRoutingAcceptor on 127.0.0.1), whose clock runs
// ahead of this machine's by almost as much as sync_clock() accepts. Hours of difference are in test_durable_rate_freeze.cpp. The credentials are
// synthetic (bound_test_credentials.hpp).
//
// `operator-tool` is hy_operator_resolve over the store: run_operator_tool() with the real provider, credentials loader and client, whose connection goes
// to the local exchange. (The binary itself is never run in resolve mode here: it would connect to the real exchange if it did not stop in time.)
//
// It is also the Owner's signer for the store of the hy_freeze_clear scenario: a throwaway P-256 key in the scratch directory.
//
// std::_Exit ends the process without destructors. It is not a forced kill from outside and says nothing about power loss.
#include <hengyuan/binance_private_rest.hpp>
#include <hengyuan/durable_rate_freeze.hpp>
#include <hengyuan/operator_resolution_real_exchange.hpp>
#include <hengyuan/spot_owner_key_store.hpp>
#include <hengyuan/store_binding_writer.hpp>
#include <hengyuan/store_control_log.hpp>

#include "../binance_private_rest_test_hooks.hpp"
#include "../test_helpers/bound_test_credentials.hpp"
#include "../test_helpers/tls_routing_acceptor.hpp"

#include <openssl/evp.h>
#include <openssl/x509.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace hy;
namespace fs = std::filesystem;
using test_helpers::TlsRoutingAcceptor;

namespace {

constexpr int kCrashExit = 73;
constexpr std::int64_t kExchangeAheadMs = 4'000;  // sync_clock() refuses more than the receive window, 5 s

std::string g_phase;

[[noreturn]] void fail(const std::string& what) {
    std::cerr << g_phase << ": " << what << '\n';
    std::exit(1);
}

#define REQUIRE(condition)                                                                        \
    do {                                                                                          \
        if (!(condition)) fail("line " + std::to_string(__LINE__) + ": expected " #condition);    \
    } while (false)

std::int64_t local_wall_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// The end of the freeze in this process, on this machine's wall clock: the two processes compare it through a file.
std::int64_t freeze_end_wall_ms(const RestRateLimitFreeze& freeze) {
    const auto left = std::chrono::steady_clock::duration(freeze.observe().until_ticks) - std::chrono::steady_clock::now().time_since_epoch();
    return local_wall_ms() + std::chrono::duration_cast<std::chrono::milliseconds>(left).count();
}

void wait_until_over(const RestRateLimitFreeze& freeze) {
    REQUIRE(!freeze.permanent());
    while (freeze.frozen()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// The store as --scope-run and --cancel-only open it.
struct Store {
    explicit Store(const fs::path& directory)
        : files{(directory / "audit.log").string(), 1, (directory / "operator.kek").string(), (directory / "audit.keys").string()},
          audit(spot_owner_key_store::open_existing_store(files, StoreEnvironment::Testnet)) {
        REQUIRE(audit.sink != nullptr);
        control = open_store_control_log(files.log, *audit.keys, files.audit_key_id);
        if (!control.sink) fail(std::string("control log: ") + control_log_open_status_text(control.status));
    }
    spot_owner_key_store::StoreFiles files;
    spot_owner_key_store::OpenStore audit;
    StoreControlLog control;
};

std::string http_answer(int status, std::string_view retry_after);

class Exchange {
public:
    // Every signed request gets `signed_answer`; GET /api/v3/time tells the exchange's time, or `time_status` after refuse_time_from_now().
    explicit Exchange(std::string signed_answer, int time_status = 200)
        : server_(fixture("test_leaf_cert_testnet_host.pem"), fixture("test_leaf_key_testnet_host.pem"),
                  [this, time_status, signed_answer = std::move(signed_answer)](const TlsRoutingAcceptor::Request& request) {
                      if (request.target.starts_with("/api/v3/time")) {
                          if (refusing_time_.load() && time_status != 200) return TlsRoutingAcceptor::Reply::raw(http_answer(time_status, "-"));
                          return TlsRoutingAcceptor::Reply::answer(200, "{\"serverTime\":" + std::to_string(local_wall_ms() + kExchangeAheadMs) + "}");
                      }
                      return TlsRoutingAcceptor::Reply::raw(signed_answer);
                  }) {
        limiter_.configure(/*weight*/ 6000, 500, /*raw*/ 60000, 5000, /*orders*/ 100, 10);  // as the harness does
    }

    std::unique_ptr<BinancePrivateRestClient> client(RestRateLimitFreeze& freeze) {
        test_helpers::BoundTestCredentials credentials{"frzprobe"};
        REQUIRE(credentials.ok());
        PrivateRestConfig config;
        config.port = std::to_string(server_.port());
        auto client = std::make_unique<BinancePrivateRestClient>(EnvironmentBinding::testnet(), credentials.release(), freeze, &limiter_,
                                                                 EndpointWeightTable{}, config);
        BinancePrivateRestClientTestHooks::use_loopback(*client, fixture("test_leaf_cert_testnet_host.pem"));
        return client;
    }

    void refuse_time_from_now() { refusing_time_.store(true); }
    std::string port() const { return std::to_string(server_.port()); }
    static std::string certificate() { return fixture("test_leaf_cert_testnet_host.pem"); }

    std::size_t signed_requests() const {
        const auto all = server_.requests();
        return static_cast<std::size_t>(std::count_if(all.begin(), all.end(), [](const auto& r) { return !r.api_key_header.empty(); }));
    }

private:
    static std::string fixture(const char* name) { return std::string(HY_TEST_FIXTURE_DIR) + "/" + name; }
    std::atomic<bool> refusing_time_{false};  // before server_, whose thread reads it
    TlsRoutingAcceptor server_;
    SpotRateLimitTracker limiter_;
};

std::string http_answer(int status, std::string_view retry_after) {
    constexpr std::string_view kBody = R"({"code":-1003,"msg":"Too many requests."})";
    std::string text = "HTTP/1.1 " + std::to_string(status) + " Status\r\n";
    if (retry_after != "-") text += "Retry-After: " + std::string(retry_after) + "\r\n";
    return text + "Content-Type: application/json\r\nContent-Length: " + std::to_string(kBody.size()) + "\r\nConnection: close\r\n\r\n" + std::string(kBody);
}

OrderExpectation some_order() {
    OrderExpectation order{};
    std::memcpy(order.client_order_id.id, "freeze-order", 12);
    order.symbol_id = 0;
    order.side = OrderSide::Buy;
    order.order_type = OrderType::Limit;
    order.intended_price_ticks = 5'000'012;
    order.intended_qty_ticks = 100'000;
    std::memcpy(order.rules_snapshot_at_submit.symbol, "BTCUSDT", 7);
    order.rules_snapshot_at_submit.is_trading = true;
    order.rules_snapshot_at_submit.price_scale = 2;
    order.rules_snapshot_at_submit.qty_scale = 6;
    order.rules_snapshot_at_submit.quote_scale = 8;
    return order;
}

// An account read, a query, an order and a cancel: what a run would do.
void try_every_signed_request(BinancePrivateRestClient& client) {
    AccountSnapshot account;
    REQUIRE(client.fetch_account(account) == PrivateRestError::RateLimitFrozen);
    REQUIRE(client.query_order(some_order()).outcome == QueryOutcome::NotSent);
    REQUIRE(client.submit_order("freeze-order", 0, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000, some_order().rules_snapshot_at_submit).outcome ==
            SubmitOutcome::NotSent);
    ClientOrderId alias{};
    std::memcpy(alias.id, "freeze-alias", 12);
    REQUIRE(client.cancel_testnet_spot_order(some_order(), SpotCancelIdentity{12345, alias}, client.default_config()).error == PrivateRestError::RateLimitFrozen);
}

// answered <store> <status> <retry-after or -> <clock|no-clock> <recorded|lost>
int answered(const fs::path& directory, int status, std::string_view retry_after, bool clock, bool recorded) {
    Store store(directory);
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, *store.control.sink);
    Exchange exchange(http_answer(status, retry_after));
    const auto client = exchange.client(freeze);
    REQUIRE(client->sync_clock() == PrivateRestError::None);
    const RateFreezeRestore earlier = durable.restore(client->clock_publisher());
    REQUIRE(earlier == RateFreezeRestore::NoFreeze || earlier == RateFreezeRestore::Served || earlier == RateFreezeRestore::Frozen);
    wait_until_over(freeze);

    AccountSnapshot account;
    REQUIRE(client->fetch_account(account) == PrivateRestError::HttpStatus);
    REQUIRE(exchange.signed_requests() == 1);
    REQUIRE(freeze.frozen());
    if (!recorded) {
        std::cout << "leaving the process between the answer and the record" << std::endl;
        std::_Exit(kCrashExit);
    }
    REQUIRE((clock ? durable.persist(client->clock_publisher()) : durable.persist(ClockOffsetPublisher{})) == RateFreezePersist::Recorded);
    if (!freeze.permanent()) {
        std::ofstream out(directory.parent_path() / "freeze-end.txt", std::ios::trunc);
        out << freeze_end_wall_ms(freeze) << '\n';
        out.close();
        REQUIRE(out.good());
    }
    std::cout << "leaving the process with the freeze recorded: " << rate_freeze_end_text(durable.known()) << std::endl;
    std::_Exit(kCrashExit);
}

// recorded <store> <wait ms>: what a 429 without exchange time leaves in the log, with a wait short enough for a test to sit out.
int recorded(const fs::path& directory, std::int64_t wait_ms) {
    Store store(directory);
    RateLimitFreezePayload freeze{};
    freeze.freeze_epoch = 1;
    freeze.source = kFreezeSourceUnnamed429;
    freeze.conservative_wait_ms = wait_ms;
    freeze.wait_generation = 1;
    REQUIRE(store.control.sink->append_freeze_epoch_watermark(2, FrameTimeKind::UnknownBootstrap).acked());
    REQUIRE(store.control.sink->append_rate_freeze(freeze, FrameTimeKind::UnknownBootstrap).acked());
    std::ofstream end(directory.parent_path() / "freeze-end.txt", std::ios::trunc);
    end << local_wall_ms() + wait_ms << '\n';
    end.close();
    REQUIRE(end.good());
    return 0;
}

// bind-production <store>: binds the empty drill store to the Production environment instead, which --owner-reset requires. hy_r6_prepare_drill makes
// Testnet stores only. No credential and no account stands behind it, and `restarted` cannot open the store afterwards.
int bind_production(const fs::path& directory) {
    Store store(directory);
    const std::string binding = store.files.log + ".binding";
    for (const char* suffix : {"", ".lock", ".tip", ".tip.tmp"}) fs::remove(binding + suffix);
    REQUIRE(ensure_store_binding(*store.audit.sink, store.files.log, *store.audit.keys, StoreEnvironment::Production, 71, local_wall_ms()) ==
            EnsureBindingStatus::BoundNew);
    return 0;
}

// closed <store> <status of /api/v3/time> <result>: a start after the named end of a freeze, as the harness does it. <result> is a RateFreezeClose value.
int closed(const fs::path& directory, int time_status, int expected) {
    Store store(directory);
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, *store.control.sink);
    Exchange exchange("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}", time_status);
    RateFreezeRestore state = durable.restore();
    const auto client = exchange.client(freeze);
    REQUIRE(state == RateFreezeRestore::NeedsExchangeTime || state == RateFreezeRestore::NoFreeze);
    // The harness's own synchronization, which the probe's refusal must not be.
    REQUIRE(client->sync_clock() == PrivateRestError::None);
    if (state == RateFreezeRestore::NeedsExchangeTime) state = durable.restore(client->clock_publisher());
    if (state == RateFreezeRestore::Frozen) {
        wait_until_over(freeze);
        REQUIRE(client->sync_clock() == PrivateRestError::None);
    }
    exchange.refuse_time_from_now();
    const RateFreezeClose result = durable.close_expired_deadline(client->clock_publisher(), EnvironmentBinding::testnet().base_host(), [&client] {
        ServerTimeReadDiagnostics diagnostics{};
        std::int64_t server_ms = 0;
        const PrivateRestError error = client->read_server_time(server_ms, &diagnostics);
        return ServerTimeProbe{error == PrivateRestError::None, diagnostics.http_status == 429 || diagnostics.http_status == 418, server_ms};
    });
    std::cout << "closed: " << static_cast<int>(result) << " " << freeze_close_text(result) << std::endl;
    REQUIRE(static_cast<int>(result) == expected);
    REQUIRE(exchange.signed_requests() == 0);
    return 0;
}

// restarted <store> <frozen|permanent|waited|served|open>
int restarted(const fs::path& directory, std::string_view expected) {
    Store store(directory);
    RestRateLimitFreeze freeze;
    DurableRateFreeze durable(freeze, *store.control.sink);
    Exchange exchange("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
    // The order of the harness: what the log says, then the unsigned time request, then what is left of the wait.
    RateFreezeRestore state = durable.restore();
    const auto client = exchange.client(freeze);
    if (state != RateFreezeRestore::Permanent) {
        REQUIRE(client->sync_clock() == PrivateRestError::None);
        if (state == RateFreezeRestore::NeedsExchangeTime) state = durable.restore(client->clock_publisher());
    }
    std::cout << "restored: " << static_cast<int>(state) << ", " << rate_freeze_end_text(durable.known()) << std::endl;

    if (expected == "open") {
        REQUIRE(state == RateFreezeRestore::NoFreeze);
        AccountSnapshot account;
        (void)client->fetch_account(account);
        REQUIRE(exchange.signed_requests() == 1);
        return 0;
    }

    try_every_signed_request(*client);
    REQUIRE(exchange.signed_requests() == 0);
    if (expected == "permanent") {
        REQUIRE(state == RateFreezeRestore::Permanent);
        REQUIRE(freeze.permanent());
        return 0;
    }

    REQUIRE(state == RateFreezeRestore::Frozen);
    std::int64_t end_before = 0;
    std::ifstream in(directory.parent_path() / "freeze-end.txt");
    REQUIRE(static_cast<bool>(in >> end_before));
    if (freeze_end_wall_ms(freeze) < end_before) {
        fail("the wait got " + std::to_string(end_before - freeze_end_wall_ms(freeze)) + " ms shorter by the restart");
    }
    REQUIRE(durable.persist(client->clock_publisher()) == RateFreezePersist::NothingNew);  // what came from the log is not written to it again
    if (expected == "waited") {
        wait_until_over(freeze);
        REQUIRE(local_wall_ms() >= end_before);
        AccountSnapshot account;
        (void)client->fetch_account(account);
        REQUIRE(exchange.signed_requests() == 1);
        return 0;
    }
    if (expected == "served") {
        wait_until_over(freeze);
        REQUIRE(local_wall_ms() >= end_before);
        REQUIRE(durable.record_wait_served() == RateFreezeWaitRecord::Cleared);
        AccountSnapshot account;
        (void)client->fetch_account(account);
        REQUIRE(exchange.signed_requests() == 1);
        return 0;
    }
    REQUIRE(expected == "frozen");
    return 0;
}

namespace tool = operator_resolution;

// hy_operator_resolve's provider, connected to the local exchange.
class LocalProvider final : public tool::ExchangeProvider {
public:
    explicit LocalProvider(const Exchange& exchange) : real_(config(exchange), tool::TrustStoreCheck::Skip) {}
    tool::ExchangeReadPort* open(const tool::ToolOptions& options, tool::SleepPort& sleeper, tool::ConsolePort& err) override {
        tool::ExchangeReadPort* const port = real_.open(options, sleeper, err);
        if (port) BinancePrivateRestClientTestHooks::use_loopback(*real_.client(), Exchange::certificate());
        return port;
    }
    RestRateLimitFreeze& freeze() noexcept override { return real_.freeze(); }
    const ClockOffsetPublisher& clock() noexcept override { return real_.clock(); }
    std::string_view host() const noexcept override { return real_.host(); }

private:
    static PrivateRestConfig config(const Exchange& exchange) {
        PrivateRestConfig c;
        c.port = exchange.port();
        return c;
    }
    tool::RealExchangeProvider real_;
};

// Waits like the tool does. With `stop_in_freeze` the first step of waiting out a freeze is the end of the process, as if the operator pressed Ctrl+C.
class ToolSleeper final : public tool::SleepPort {
public:
    ToolSleeper(LocalProvider& provider, const Exchange& exchange, bool stop_in_freeze)
        : provider_(provider), exchange_(exchange), stop_in_freeze_(stop_in_freeze) {}
    void sleep_for(std::chrono::milliseconds duration) override {
        if (stop_in_freeze_ && provider_.freeze().frozen()) {
            REQUIRE(exchange_.signed_requests() == 0);
            std::cout << "leaving the tool while it waits" << std::endl;
            std::_Exit(kCrashExit);
        }
        std::this_thread::sleep_for(duration);
    }

private:
    LocalProvider& provider_;
    const Exchange& exchange_;
    bool stop_in_freeze_;
};

// operator-tool <store> <client order id> <status> <retry-after or -> <signed requests> <stop|wait>
// The exchange answers the account request, the first signed one, with `status`: 200 is another account than the store's, where the tool stops as well,
// before its own wait of 270 s. Exits with the tool's exit code.
int operator_tool(const fs::path& directory, std::string_view order, int status, std::string_view retry_after, std::size_t signed_requests,
                  bool stop_in_freeze) {
    const std::string credentials = (directory.parent_path() / "operator.env").string();
    {
        std::ofstream out(credentials, std::ios::trunc);
        out << "HENGYUAN_OPERATOR_TESTNET_API_KEY=" << std::string(64, 'k') << "\nHENGYUAN_OPERATOR_TESTNET_API_SECRET=" << std::string(64, 's') << '\n';
        out.close();
        REQUIRE(out.good());
        fs::permissions(credentials, fs::perms::owner_read | fs::perms::owner_write);
    }
    constexpr std::string_view kOtherAccount = R"({"uid":72,"balances":[],"permissions":["SPOT"]})";
    Exchange exchange(status == 200 ? "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(kOtherAccount.size()) +
                                          "\r\nConnection: close\r\n\r\n" + std::string(kOtherAccount)
                                    : http_answer(status, retry_after));
    LocalProvider provider(exchange);
    ToolSleeper sleeper(provider, exchange, stop_in_freeze);
    tool::StdConsole out(stdout);
    tool::StdConsole err(stderr);
    tool::ToolEnvironment environment{out, err, sleeper, provider};
    const std::string audit_log = (directory / "audit.log").string(), control_log = (directory / "control.log").string();
    const std::string kek = (directory / "operator.kek").string(), keys = (directory / "audit.keys").string();
    const std::vector<std::string_view> arguments{"--audit-log", audit_log, "--control-log", control_log, "--kek-file", kek, "--key-file", keys,
                                                  "--audit-key-id", "1", "--control-key-id", "1", "--coid", order, "--env", "testnet", "--uid", "71",
                                                  "--operator", "probe", "--credentials-file", credentials};
    const int code = tool::run_operator_tool(arguments, environment);
    REQUIRE(exchange.signed_requests() == signed_requests);
    if (status != 200) {  // for `restarted`, as in answered()
        std::ofstream end(directory.parent_path() / "freeze-end.txt", std::ios::trunc);
        end << freeze_end_wall_ms(provider.freeze()) << '\n';
        end.close();
        REQUIRE(end.good());
    }
    std::fflush(nullptr);
    return code;
}

std::string file_bytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_bytes(const fs::path& path, const unsigned char* data, std::size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    out.close();
    REQUIRE(out.good());
}

using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

// owner-key <directory>: writes owner.pub.der and owner.key.der.
int make_owner_key(const fs::path& directory) {
    const Key key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), EVP_PKEY_free);
    REQUIRE(key != nullptr);
    unsigned char* der = nullptr;
    int size = i2d_PUBKEY(key.get(), &der);
    REQUIRE(size > 0);
    write_bytes(directory / "owner.pub.der", der, static_cast<std::size_t>(size));
    OPENSSL_free(der);
    der = nullptr;
    size = i2d_PrivateKey(key.get(), &der);
    REQUIRE(size > 0);
    write_bytes(directory / "owner.key.der", der, static_cast<std::size_t>(size));
    OPENSSL_free(der);
    return 0;
}

// sign <directory of the key> <file> <signature file>
int sign(const fs::path& directory, const fs::path& file, const fs::path& signature_file) {
    const std::string der = file_bytes(directory / "owner.key.der");
    const auto* cursor = reinterpret_cast<const unsigned char*>(der.data());
    const Key key(d2i_AutoPrivateKey(nullptr, &cursor, static_cast<long>(der.size())), EVP_PKEY_free);
    REQUIRE(key != nullptr);
    const std::string message = file_bytes(file);
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    unsigned char signature[owner_signature::kMaxSignatureBytes]{};
    std::size_t size = sizeof(signature);
    REQUIRE(EVP_DigestSignInit(context.get(), nullptr, EVP_sha256(), nullptr, key.get()) == 1);
    REQUIRE(EVP_DigestSign(context.get(), signature, &size, reinterpret_cast<const unsigned char*>(message.data()), message.size()) == 1);
    write_bytes(signature_file, signature, size);
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc < 3) return 2;
        g_phase = argv[1];
        const fs::path store = argv[2];
        if (g_phase == "answered" && argc == 7) {
            return answered(store, std::atoi(argv[3]), argv[4], std::string_view(argv[5]) == "clock", std::string_view(argv[6]) == "recorded");
        }
        if (g_phase == "restarted" && argc == 4) return restarted(store, argv[3]);
        if (g_phase == "closed" && argc == 5) return closed(store, std::atoi(argv[3]), std::atoi(argv[4]));
        if (g_phase == "recorded" && argc == 4) return recorded(store, std::atoll(argv[3]));
        if (g_phase == "bind-production" && argc == 3) return bind_production(store);
        if (g_phase == "operator-tool" && argc == 8) {
            return operator_tool(store, argv[3], std::atoi(argv[4]), argv[5], static_cast<std::size_t>(std::atoi(argv[6])),
                                 std::string_view(argv[7]) == "stop");
        }
        if (g_phase == "owner-key" && argc == 3) return make_owner_key(argv[2]);
        if (g_phase == "sign" && argc == 5) return sign(argv[2], argv[3], argv[4]);
        std::cerr << "unknown arguments\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << g_phase << ": " << e.what() << '\n';
        return 1;
    }
}
