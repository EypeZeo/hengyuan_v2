// L4 §3/§4 (docs/BINANCE_PRIVATE_REST_L4_SPEC.md rev 72): binance_private_rest.hpp unit tests.
//
// Pure-logic pieces (parse_balance_decimal_to_ticks/parse_server_time_response/
// parse_account_response) are tested directly against hand-crafted strings/JSON bodies --
// no network involved, same split test_binance_rest_snapshot.cpp already establishes between
// its codec layer and its transport layer.
//
// Network-layer tests use two local TLS fixtures: blackhole_acceptor.hpp's TlsBlackholeAcceptor
// (handshake-then-silent, for timeout-stage tests, same as test_binance_rest_snapshot.cpp) and
// this file's own test_helpers/tls_response_acceptor.hpp's TlsResponseAcceptor (a real minimal
// HTTP responder, needed here because -- unlike the depth-snapshot fetcher's tests -- this file
// also needs to exercise the FULL success path: a real round trip whose response actually
// drives compute_clock_offset()/ClockOffsetPublisher::publish() and
// parse_account_response()/AccountSnapshot end-to-end).
//
// Synthetic test credentials only (written to a temp .env file, matching
// test_binance_environment.cpp's own convention) -- no real API keys, no real network access.
//
// TLS fixture note: EnvironmentBinding::testnet()'s base_host() is hardcoded to
// "testnet.binance.vision" (by design -- see that header's own comment on why host is not a
// runtime parameter), so hostname verification needs a certificate whose SAN actually says
// that, unlike test_binance_rest_snapshot.cpp's tests (which bind a free host name with
// EnvironmentBindingTestHooks::with_host and can just point it at the existing
// wrong-san.test.invalid fixture cert). test_leaf_cert_testnet_host.pem/
// test_leaf_key_testnet_host.pem are a dedicated self-signed cert+key pair
// (CN/SAN=testnet.binance.vision) generated for exactly this reason -- not sharing the
// existing wrong-san fixture, which would fail hostname verification here on purpose.

#include <gtest/gtest.h>
#include <hengyuan/binance_private_rest.hpp>
#include <hengyuan/durable_audit_sink.hpp>
#include <hengyuan/owner_cancel_approval.hpp>
#include <hengyuan/spot_ledger_projection.hpp>
#include <hengyuan/spot_ledger_reconciler.hpp>
#include <hengyuan/startup_recovery.hpp>
#include <hengyuan/store_binding_writer.hpp>

#include "binance_environment_test_hooks.hpp"
#include "binance_private_rest_test_hooks.hpp"
#include "reconcile_test_clock.hpp"
#include "test_helpers/blackhole_acceptor.hpp"
#include "test_helpers/server_time_body.hpp"
#include "test_helpers/tls_routing_acceptor.hpp"
#include "test_helpers/tls_response_acceptor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using hy::AccountSnapshot;
using hy::AssetBalance;
using hy::AutomaticCancelRequest;
using hy::ClockOffsetPublisher;
using hy::InFlightHandle;
using hy::KillSwitch;
using hy::OwnerCancelInstallResult;
using hy::StoreBindingStatus;
using hy::AuditEventType;
using hy::AuditRecord;
using hy::BinancePrivateRestClient;
using hy::BoundHmacCredentials;
using hy::ClientOrderId;
using hy::ClockOffsetSnapshot;
using hy::DurableAuditSink;
using hy::EnvAllowlist;
using hy::EnvironmentBinding;
using hy::ExecutionMode;
using hy::AuditSinkOpenMode;
using hy::EnsureBindingStatus;
using hy::KeyRing;
using hy::KeyRingAddStatus;
using hy::NeverSentWrites;
using hy::OrderExpectation;
using hy::OrderSide;
using hy::OrderState;
using hy::OrderType;
using hy::PrivateRestConfig;
using hy::PrivateRestError;
using hy::QueryOutcome;
using hy::QueryResult;
using hy::QuerySigningError;
using hy::SecureEnvLoader;
using hy::SpotCancelIdentity;
using hy::SpotCancelResult;
using hy::StoreEnvironment;
using hy::WrappedKeyRecord;
using hy::RecoveryScanStatus;
using hy::RestRateLimitFreeze;
using hy::SymbolRules;
using hy::build_spot_cancel_query;
using hy::classify_submit_http_failure;
using hy::is_pre_engine_rejection_code;
using hy::leading_error_code;
using hy::build_exchange_info_target;
using hy::fetch_clock_pair;
using hy::is_snapshot_fresh;
using hy::kBalanceScale;
using hy::map_binance_order_status;
using hy::parse_account_response;
using hy::parse_balance_decimal_to_ticks;
using hy::parse_exchange_info_response;
using hy::format_ticks_to_decimal;
using hy::kKeyBlockSize;
using hy::kKekSize;
using hy::kMaxDurableLogBytes;
using hy::kMaxIntentOrphans;
using hy::kOrderEventFrameSize;
using hy::ensure_store_binding;
using hy::parse_order_query_response;
using hy::parse_spot_cancel_response;
using hy::parse_server_time_response;
using hy::parse_submit_order_response;
using hy::query_order_adapter;
using hy::SubmitOutcome;
using hy::SubmitResponse;
using hy::submit_order_adapter;

namespace {

std::string fixture_path(const char* filename) {
    return std::string(HY_TEST_FIXTURE_DIR) + "/" + filename;
}

// Points `client` at the local fixtures: every network call it makes resolves and connects to 127.0.0.1
// (the logical host is still the testnet host, for SNI, hostname verification and the policy check), and
// the fixtures' leaf certificate is trusted. Without a seam the call would go to the real testnet host.
void use_fixtures(BinancePrivateRestClient& client) {
    hy::BinancePrivateRestClientTestHooks::use_loopback(client,
                                                        fixture_path("test_leaf_cert_testnet_host.pem"));
}

// The same routing for a fixture that never completes a TLS handshake: nothing to trust.
void use_plain_fixtures(BinancePrivateRestClient& client) {
    hy::BinancePrivateRestClientTestHooks::use_loopback(client);
}

constexpr std::string_view kSyntheticApiKey =
    "TESTKEYabcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ01234";
constexpr std::string_view kSyntheticSecret = "synthetic-test-secret-not-real";

constexpr std::string_view kTestnetAllowedKeys[] = {
    "HENGYUAN_BINANCE_TESTNET_API_KEY",
    "HENGYUAN_BINANCE_TESTNET_SECRET",
};
constexpr EnvAllowlist kTestnetAllowlist{kTestnetAllowedKeys, 2};

// L4 §6: a Binance-realistic (not the intentionally-degenerate 0/8 pair
// test_account_truth.cpp uses) price_scale/qty_scale/quote_scale triple, chosen so exponent =
// price_scale + qty_scale - quote_scale == 0 for the worked success-path example below (keeps
// the hand-verified avg_fill_price_ticks arithmetic simple: a plain integer division, no
// scale-shift to also verify by hand).
OrderExpectation make_btcusdt_expectation(std::string_view coid) {
    SymbolRules rules{};
    std::strncpy(rules.symbol, "BTCUSDT", sizeof(rules.symbol) - 1);
    rules.is_trading = true;
    rules.price_scale = 2;
    rules.qty_scale = 6;
    rules.quote_scale = 8;

    OrderExpectation exp{};
    if (!coid.empty()) {
        std::memcpy(exp.client_order_id.id, coid.data(),
                    std::min(coid.size(), sizeof(exp.client_order_id.id) - 1));
    }
    exp.symbol_id = 1;
    exp.side = OrderSide::Buy;
    exp.order_type = OrderType::Limit;
    exp.intended_price_ticks = 5'000'012;  // "50000.12" at price_scale=2
    exp.intended_qty_ticks = 100'000;      // "0.100000" at qty_scale=6
    exp.rules_snapshot_at_submit = rules;
    return exp;
}

constexpr std::string_view kSpotCancelOriginalClientId = "spot-cancel-original";
constexpr std::string_view kSpotCancelAliasClientId = "spot-cancel-alias";
constexpr std::int64_t kSpotCancelExchangeOrderId = 12345;

SpotCancelIdentity make_spot_cancel_identity(std::string_view alias = kSpotCancelAliasClientId,
                                             std::int64_t order_id = kSpotCancelExchangeOrderId) {
    SpotCancelIdentity cancel{};
    cancel.exchange_order_id = order_id;
    if (!alias.empty()) {
        std::memcpy(cancel.cancel_client_order_id.id, alias.data(),
                    std::min(alias.size(), sizeof(cancel.cancel_client_order_id.id) - 1));
    }
    return cancel;
}

std::string make_spot_cancel_response(std::string_view executed_qty = "0.000000",
                                     std::string_view cumulative_quote_qty = "0.00000000",
                                     std::string_view status = "CANCELED",
                                     std::string_view symbol = "BTCUSDT",
                                     std::int64_t order_id = kSpotCancelExchangeOrderId,
                                     std::string_view client_order_id = kSpotCancelAliasClientId,
                                     std::string_view orig_client_order_id = kSpotCancelOriginalClientId,
                                     std::int64_t order_list_id = -1) {
    return std::string(R"({"symbol":")") + std::string(symbol) + R"(","orderId":)" +
           std::to_string(order_id) + R"(,"clientOrderId":")" + std::string(client_order_id) +
           R"(","price":"50000.12","origQty":"0.100000","executedQty":")" +
           std::string(executed_qty) + R"(","cummulativeQuoteQty":")" +
           std::string(cumulative_quote_qty) + R"(","status":")" + std::string(status) +
           R"(","side":"BUY","type":"LIMIT","timeInForce":"GTC","origClientOrderId":")" +
           std::string(orig_client_order_id) + R"(","orderListId":)" + std::to_string(order_list_id) + "}";
}

std::string replace_once(std::string body, std::string_view before, std::string_view after) {
    const auto position = body.find(before);
    if (position != std::string::npos) body.replace(position, before.size(), after);
    return body;
}

// Same price_scale=2/qty_scale=6/quote_scale=8 triple as make_btcusdt_expectation() above,
// for the TODO 1A.3 submit_order()/parse_submit_order_response() tests below, which take a
// SymbolRules directly rather than a captured OrderExpectation (submit_order() is the FIRST
// leg -- there is no prior OrderRecord to have built an OrderExpectation from).
SymbolRules make_btcusdt_rules() {
    SymbolRules rules{};
    std::strncpy(rules.symbol, "BTCUSDT", sizeof(rules.symbol) - 1);
    rules.is_trading = true;
    rules.price_scale = 2;
    rules.qty_scale = 6;
    rules.quote_scale = 8;
    return rules;
}

class BoundCredentialsFixture : public ::testing::Test {
protected:
    std::string tmp_path_;

    void SetUp() override {
#ifdef _WIN32
        char tmp[MAX_PATH];
        GetTempPathA(MAX_PATH, tmp);
        tmp_path_ =
            std::string(tmp) + "hy_test_privrest_" + std::to_string(GetCurrentProcessId()) + ".env";
#else
        tmp_path_ = "/tmp/hy_test_privrest_" + std::to_string(getpid()) + ".env";
#endif
        std::ofstream f(tmp_path_, std::ios::binary);
        f << "HENGYUAN_BINANCE_TESTNET_API_KEY=" << kSyntheticApiKey << "\n";
        f << "HENGYUAN_BINANCE_TESTNET_SECRET=" << kSyntheticSecret << "\n";
        f.close();
        // env_loader.hpp's Linux path rejects (PermissionTooWide) any file readable/writable
        // by group or other -- Windows has no equivalent check. A freshly created temp file's
        // mode depends on the process umask, not guaranteed to already satisfy this (matches
        // test_binance_environment.cpp's own chmod_owner_only()).
#ifdef __linux__
        chmod(tmp_path_.c_str(), 0600);
#endif
    }

    void TearDown() override { std::remove(tmp_path_.c_str()); }

    std::unique_ptr<BoundHmacCredentials> make_creds() {
        SecureEnvLoader loader;
        EXPECT_EQ(loader.load(tmp_path_.c_str(), kTestnetAllowlist).status, hy::EnvLoadStatus::Ok);
        auto [err, creds] =
            BoundHmacCredentials::load_and_bind_credentials(EnvironmentBinding::testnet(), loader);
        EXPECT_EQ(err, QuerySigningError::Ok);
        return std::move(creds);
    }
};

}  // namespace

// --- parse_balance_decimal_to_ticks() -- §4.2 lossless conversion ---

TEST(ParseBalanceDecimalToTicks, IntegerOnly) {
    std::int64_t out = 0;
    ASSERT_TRUE(parse_balance_decimal_to_ticks("5", out));
    EXPECT_EQ(out, 500'000'000);  // 5 * 10^8
}

TEST(ParseBalanceDecimalToTicks, ExactlyEightFractionalDigits) {
    std::int64_t out = 0;
    ASSERT_TRUE(parse_balance_decimal_to_ticks("1.23456789", out));
    EXPECT_EQ(out, 123'456'789);
}

TEST(ParseBalanceDecimalToTicks, FewerThanEightFractionalDigitsPadsWithZeros) {
    std::int64_t out = 0;
    ASSERT_TRUE(parse_balance_decimal_to_ticks("1.5", out));
    EXPECT_EQ(out, 150'000'000);
}

TEST(ParseBalanceDecimalToTicks, ZeroVariantsAllParseToZeroTicks) {
    for (std::string_view s : {"0", "0.0", "0.00000000"}) {
        std::int64_t out = -1;
        ASSERT_TRUE(parse_balance_decimal_to_ticks(s, out)) << s;
        EXPECT_EQ(out, 0) << s;
    }
}

TEST(ParseBalanceDecimalToTicks, MoreThanEightFractionalDigitsIsRejectedNotTruncated) {
    // AUDIT: this is the exact failure mode parse_decimal_to_fixed() (binance_json_parser.hpp)
    // has -- it silently truncates instead of rejecting. Pin the opposite (correct) behavior.
    std::int64_t out = 0;
    EXPECT_FALSE(parse_balance_decimal_to_ticks("1.123456789", out));  // 9 fractional digits
}

TEST(ParseBalanceDecimalToTicks, NegativeIsRejected) {
    std::int64_t out = 0;
    EXPECT_FALSE(parse_balance_decimal_to_ticks("-1.5", out));
}

TEST(ParseBalanceDecimalToTicks, EmptyStringIsRejected) {
    std::int64_t out = 0;
    EXPECT_FALSE(parse_balance_decimal_to_ticks("", out));
}

TEST(ParseBalanceDecimalToTicks, TrailingDotWithNoDigitsIsRejected) {
    std::int64_t out = 0;
    EXPECT_FALSE(parse_balance_decimal_to_ticks("5.", out));
}

TEST(ParseBalanceDecimalToTicks, NonDigitCharactersAreRejected) {
    std::int64_t out = 0;
    EXPECT_FALSE(parse_balance_decimal_to_ticks("1.2x", out));
    EXPECT_FALSE(parse_balance_decimal_to_ticks("abc", out));
}

TEST(ParseBalanceDecimalToTicks, MultipleDecimalPointsAreRejected) {
    std::int64_t out = 0;
    EXPECT_FALSE(parse_balance_decimal_to_ticks("1.2.3", out));
}

TEST(ParseBalanceDecimalToTicks, OverflowIsRejected) {
    std::int64_t out = 0;
    EXPECT_FALSE(parse_balance_decimal_to_ticks("99999999999999999999.0", out));
}

TEST(ParseBalanceDecimalToTicks, BalanceScaleIsEight) {
    EXPECT_EQ(kBalanceScale, 8);
}

// --- format_ticks_to_decimal() -- TODO 1A.3, the reverse of parse_decimal_to_ticks_with_scale ---

TEST(FormatTicksToDecimal, ScaleZeroFormatsAsBareInteger) {
    char buf[32];
    std::size_t len = 0;
    ASSERT_TRUE(format_ticks_to_decimal(12345, 0, buf, len));
    EXPECT_EQ(std::string_view(buf, len), "12345");
}

TEST(FormatTicksToDecimal, ExactScaleSixFormatsWithZeroPaddedFraction) {
    char buf[32];
    std::size_t len = 0;
    ASSERT_TRUE(format_ticks_to_decimal(100'000, 6, buf, len));  // "0.100000"
    EXPECT_EQ(std::string_view(buf, len), "0.100000");
}

TEST(FormatTicksToDecimal, FractionalPartIsZeroPaddedNotTruncated) {
    char buf[32];
    std::size_t len = 0;
    ASSERT_TRUE(format_ticks_to_decimal(5'000'001, 6, buf, len));  // "5.000001", not "5.1"
    EXPECT_EQ(std::string_view(buf, len), "5.000001");
}

TEST(FormatTicksToDecimal, ScaleEighteenBoundaryAccepted) {
    char buf[32];
    std::size_t len = 0;
    ASSERT_TRUE(format_ticks_to_decimal(1, 18, buf, len));
    EXPECT_EQ(std::string_view(buf, len), "0.000000000000000001");
}

TEST(FormatTicksToDecimal, ScaleNineteenRejected) {
    char buf[32];
    std::size_t len = 0;
    EXPECT_FALSE(format_ticks_to_decimal(1, 19, buf, len));  // pow10_i64's own domain, [0,18]
}

TEST(FormatTicksToDecimal, NegativeTicksRejected) {
    char buf[32];
    std::size_t len = 0;
    EXPECT_FALSE(format_ticks_to_decimal(-1, 2, buf, len));
}

TEST(FormatTicksToDecimal, BufferTooSmallRejectedNotTruncated) {
    char buf[4];  // "50000.12" needs 8 chars + NUL -- 4 is deliberately too small
    std::size_t len = 0;
    EXPECT_FALSE(format_ticks_to_decimal(5'000'012, 2, buf, len));
}

TEST(FormatTicksToDecimal, RoundTripsWithParseDecimalToTicksWithScale) {
    char buf[32];
    std::size_t len = 0;
    ASSERT_TRUE(format_ticks_to_decimal(5'000'012, 2, buf, len));
    std::int64_t round_tripped = 0;
    ASSERT_TRUE(hy::parse_decimal_to_ticks_with_scale(std::string_view(buf, len), 2, round_tripped));
    EXPECT_EQ(round_tripped, 5'000'012);
}

// --- parse_server_time_response() -- §3 ---

TEST(ParseServerTimeResponse, ValidBody) {
    std::int64_t out = 0;
    ASSERT_TRUE(parse_server_time_response(R"({"serverTime":1700000000000})", out));
    EXPECT_EQ(out, 1700000000000LL);
}

TEST(ParseServerTimeResponse, MissingFieldRejected) {
    std::int64_t out = 0;
    EXPECT_FALSE(parse_server_time_response(R"({"foo":1})", out));
}

TEST(ParseServerTimeResponse, NegativeValueRejected) {
    std::int64_t out = 0;
    EXPECT_FALSE(parse_server_time_response(R"({"serverTime":-1})", out));
}

TEST(ParseServerTimeResponse, MalformedJsonRejected) {
    std::int64_t out = 0;
    EXPECT_FALSE(parse_server_time_response("not json", out));
}

// --- parse_account_response() -- §4.1-§4.4 ---

namespace {

// What fetch_account() stamps: an exchange-calibrated epoch time in ms.
constexpr std::int64_t kAccountTs = 1'700'000'000'000LL;

// A snapshot with n assets (S0, S1, ...), can_trade set and timestamp 555: the sentinel for §4.4's "left
// completely UNCHANGED on every failure path". The fields are private (audit P1-003 / SAFE-02), so it is built
// through the factory like every other snapshot.
AccountSnapshot sentinel_snapshot(int n) {
    hy::AccountSnapshotBuilder builder;
    builder.set_can_trade(true);
    for (int i = 0; i < n; ++i) {
        const std::string name = "S" + std::to_string(i);
        if (builder.add_asset(name, i + 1, 0) != hy::AccountSnapshotError::None) {
            ADD_FAILURE() << "sentinel asset refused";
        }
    }
    AccountSnapshot out;
    if (builder.build(555, out) != hy::AccountSnapshotError::None) ADD_FAILURE() << "sentinel refused";
    return out;
}

void expect_sentinel_untouched(const AccountSnapshot& out, int n) {
    EXPECT_EQ(out.timestamp_ms(), 555);
    EXPECT_TRUE(out.can_trade());
    ASSERT_EQ(out.asset_count(), static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        const AssetBalance* a = out.find("S" + std::to_string(i));
        ASSERT_NE(a, nullptr);
        EXPECT_EQ(a->free_ticks(), i + 1);
    }
}

}  // namespace

TEST(ParseAccountResponse, ValidResponseWithMultipleAssets) {
    AccountSnapshot out{};
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[
            {"asset":"BTC","free":"1.5","locked":"0.5"},
            {"asset":"USDT","free":"1000.12345678","locked":"0"}
        ]})",
        kAccountTs, out);
    ASSERT_EQ(err, PrivateRestError::None);
    EXPECT_TRUE(out.can_trade());
    EXPECT_EQ(out.timestamp_ms(), kAccountTs);
    ASSERT_EQ(out.asset_count(), 2u);
    const AssetBalance* btc = out.find("BTC");
    ASSERT_NE(btc, nullptr);
    EXPECT_EQ(btc->free_ticks(), 150'000'000);
    EXPECT_EQ(btc->locked_ticks(), 50'000'000);
    const AssetBalance* usdt = out.find("USDT");
    ASSERT_NE(usdt, nullptr);
    EXPECT_EQ(usdt->free_ticks(), 100'012'345'678LL);
    EXPECT_EQ(usdt->locked_ticks(), 0);
}

TEST(ParseAccountResponse, ZeroBalanceAssetsAreSkippedNotSlotted) {
    AccountSnapshot out{};
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[
            {"asset":"BTC","free":"0","locked":"0"},
            {"asset":"ETH","free":"1.0","locked":"0"}
        ]})",
        kAccountTs, out);
    ASSERT_EQ(err, PrivateRestError::None);
    ASSERT_EQ(out.asset_count(), 1u);
    EXPECT_NE(out.find("ETH"), nullptr);
    EXPECT_EQ(out.find("BTC"), nullptr);
}

TEST(ParseAccountResponse, MissingCanTradeLeavesOutUnchanged) {
    AccountSnapshot out = sentinel_snapshot(7);  // must survive untouched on failure (§4.4)
    const auto err = parse_account_response(R"({"balances":[]})", kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 7);
}

TEST(ParseAccountResponse, MissingBalancesArrayRejected) {
    AccountSnapshot out{};
    const auto err = parse_account_response(R"({"canTrade":true})", kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
}

TEST(ParseAccountResponse, MissingAssetFieldInBalanceEntryRejected) {
    AccountSnapshot out{};
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[{"free":"1.0","locked":"0"}]})", kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
}

TEST(ParseAccountResponse, MalformedDecimalInBalanceRejectsWholeFetch) {
    AccountSnapshot out = sentinel_snapshot(3);
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[
            {"asset":"BTC","free":"1.0","locked":"0"},
            {"asset":"ETH","free":"not-a-number","locked":"0"}
        ]})",
        kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 3);  // unchanged -- BTC's successful parse must not leak through
}

TEST(ParseAccountResponse, TooManyFractionalDigitsInBalanceRejectsWholeFetch) {
    AccountSnapshot out{};
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1.123456789","locked":"0"}]})",
        kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
}

TEST(ParseAccountResponse, MoreThanMaxAssetsRejectsWholeFetchNotTruncated) {
    std::string body = R"({"canTrade":true,"balances":[)";
    for (int i = 0; i < 33; ++i) {  // kMaxAssets == 32
        if (i > 0) body += ",";
        body += "{\"asset\":\"A" + std::to_string(i) + "\",\"free\":\"1.0\",\"locked\":\"0\"}";
    }
    body += "]}";

    AccountSnapshot out = sentinel_snapshot(5);
    const auto err = parse_account_response(body, kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::CapacityExceeded);
    expect_sentinel_untouched(out, 5);  // unchanged -- not truncated to the first 32
}

TEST(ParseAccountResponse, ExactlyMaxAssetsSucceeds) {
    std::string body = R"({"canTrade":true,"balances":[)";
    for (int i = 0; i < 32; ++i) {
        if (i > 0) body += ",";
        body += "{\"asset\":\"A" + std::to_string(i) + "\",\"free\":\"1.0\",\"locked\":\"0\"}";
    }
    body += "]}";

    AccountSnapshot out{};
    const auto err = parse_account_response(body, kAccountTs, out);
    ASSERT_EQ(err, PrivateRestError::None);
    EXPECT_EQ(out.asset_count(), 32u);
    EXPECT_NE(out.find("A31"), nullptr);
}

TEST(ParseAccountResponse, AssetNameExactlyAtCapacityFits) {
    // kAssetNameLen == 12 (11 chars + NUL) -- an 11-char symbol fits exactly.
    AccountSnapshot out{};
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[{"asset":"ELEVENCHARS","free":"1.0","locked":"0"}]})",
        kAccountTs, out);
    ASSERT_EQ(err, PrivateRestError::None);
    ASSERT_EQ(out.asset_count(), 1u);
    EXPECT_NE(out.find("ELEVENCHARS"), nullptr);
}

TEST(ParseAccountResponse, OverlongAssetNameRejectedNotTruncated) {
    AccountSnapshot out{};
    // kAssetNameLen == 12 (11 chars + NUL) -- a 12-char symbol overruns it.
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[{"asset":"TWELVELETTRS","free":"1.0","locked":"0"}]})",
        kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
}

// SAFE-02: the factory refuses what the fixed buffer used to accept silently. Each of these names is a valid JSON
// string; none may become an asset (a NUL would end the name early, a space or control byte is no asset code).
TEST(ParseAccountResponse, UnprintableOrEmbeddedNulAssetNamesRejectedWholeFetch) {
    const char* const bodies[] = {
        R"({"canTrade":true,"balances":[{"asset":"BT C","free":"1.0","locked":"0"}]})",         // space
        R"({"canTrade":true,"balances":[{"asset":"BTC\u0001","free":"1.0","locked":"0"}]})",     // control byte
        R"({"canTrade":true,"balances":[{"asset":"BTC\u0000X","free":"1.0","locked":"0"}]})",     // embedded NUL
        R"({"canTrade":true,"balances":[{"asset":"BTC\u007f","free":"1.0","locked":"0"}]})",      // DEL
        R"({"canTrade":true,"balances":[{"asset":"BTC\u00e9","free":"1.0","locked":"0"}]})",      // non-ASCII
        R"({"canTrade":true,"balances":[{"asset":"","free":"1.0","locked":"0"}]})",               // empty
    };
    for (const char* body : bodies) {
        AccountSnapshot out = sentinel_snapshot(2);
        EXPECT_EQ(parse_account_response(body, kAccountTs, out), PrivateRestError::MalformedResponse) << body;
        expect_sentinel_untouched(out, 2);
    }
}

TEST(ParseAccountResponse, DuplicateAssetNamesRejectWholeFetch) {
    // find() returns the first match, so a second BTC entry would hide its balance from the pre-trade check.
    AccountSnapshot out = sentinel_snapshot(2);
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[
            {"asset":"BTC","free":"1.0","locked":"0"},
            {"asset":"BTC","free":"2.0","locked":"0"}
        ]})",
        kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 2);
}

TEST(ParseAccountResponse, NegativeBalanceRejectedWholeFetch) {
    AccountSnapshot out = sentinel_snapshot(2);
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[{"asset":"BTC","free":"-1.0","locked":"0"}]})", kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 2);
}

TEST(ParseAccountResponse, FreePlusLockedThatOverflowsInt64RejectedWholeFetch) {
    // Each part converts (5e10 * 1e8 = 5e18 < INT64_MAX = 9.22e18); their sum does not.
    AccountSnapshot out = sentinel_snapshot(2);
    const auto err = parse_account_response(
        R"({"canTrade":true,"balances":[{"asset":"BTC","free":"50000000000","locked":"50000000000"}]})",
        kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 2);
}

TEST(ParseAccountResponse, NonPositiveTimestampRefusedBeforeAnythingIsParsed) {
    const char* const valid = R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1.0","locked":"0"}]})";
    for (const std::int64_t bad : {std::int64_t{0}, std::int64_t{-1}, std::numeric_limits<std::int64_t>::min()}) {
        AccountSnapshot out = sentinel_snapshot(2);
        EXPECT_EQ(parse_account_response(valid, bad, out), PrivateRestError::ClockNotFresh) << bad;
        expect_sentinel_untouched(out, 2);
        // the precedence is part of the contract: a bad stamp is reported even when the body is garbage too
        EXPECT_EQ(parse_account_response("not json", bad, out), PrivateRestError::ClockNotFresh) << bad;
        expect_sentinel_untouched(out, 2);
    }
}

TEST(ParseAccountResponse, EmptyBodyRejectedAtTheIterateStage) {
    // simdjson::ondemand is lazy: iterate() itself only fails on a genuinely empty document --
    // verified directly (an empty string is the only input among several malformed candidates
    // tried that reaches this path; everything else, including syntactically invalid JSON like
    // "not json" or "{", gets past iterate() and only fails later at field access, see the next
    // test). Both paths are failure returns that leave `out` untouched either way -- the
    // distinction matters for diagnostics, not for correctness.
    AccountSnapshot out{};
    const auto err = parse_account_response("", kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::JsonParse);
}

TEST(ParseAccountResponse, SyntacticallyInvalidJsonRejectedAtFieldAccess) {
    AccountSnapshot out{};
    const auto err = parse_account_response("not json", kAccountTs, out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
}

// --- parse_account_response() with the account's uid (private-stream migration M5a-2a) ---
//
// The uid is what the store binding records (store_binding_writer.hpp): it must be the number the EXCHANGE reports for the key in use, so the overload that
// returns it requires the field, and neither output moves unless the whole answer was good.

namespace {

constexpr const char* kUidBody = R"({"uid":354937868,"canTrade":true,"balances":[{"asset":"BTC","free":"1.5","locked":"0.5"}]})";

std::string account_body_with_uid_field(const std::string& uid_field) {
    return R"({"canTrade":true,)" + uid_field + R"("balances":[{"asset":"BTC","free":"1.5","locked":"0.5"}]})";
}

}  // namespace

TEST(ParseAccountResponseUid, TheUidIsReturnedWithTheSnapshot) {
    AccountSnapshot out{};
    std::uint64_t uid = 0;
    ASSERT_EQ(parse_account_response(kUidBody, kAccountTs, out, uid), PrivateRestError::None);
    EXPECT_EQ(uid, 354'937'868U);
    EXPECT_EQ(out.timestamp_ms(), kAccountTs);
    ASSERT_NE(out.find("BTC"), nullptr);
    EXPECT_EQ(out.find("BTC")->free_ticks(), 150'000'000);
}

TEST(ParseAccountResponseUid, ALongUidSurvivesWithoutLoss) {
    // The Testnet account measured by the R6 probe has a 19-digit uid; the largest uint64 must come back exactly as well.
    for (const auto& [text, expected] : std::vector<std::pair<std::string, std::uint64_t>>{
             {"1234567890123456789", 1'234'567'890'123'456'789ULL}, {"9223372036854775808", 9'223'372'036'854'775'808ULL},
             {"18446744073709551615", 18'446'744'073'709'551'615ULL}, {"1", 1U}}) {
        AccountSnapshot out{};
        std::uint64_t uid = 0;
        ASSERT_EQ(parse_account_response(account_body_with_uid_field(R"("uid":)" + text + ","), kAccountTs, out, uid), PrivateRestError::None) << text;
        EXPECT_EQ(uid, expected) << text;
    }
}

TEST(ParseAccountResponseUid, TheUidMayComeAfterTheBalancesToo) {
    AccountSnapshot out{};
    std::uint64_t uid = 0;
    ASSERT_EQ(parse_account_response(R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1","locked":"0"}],"uid":77})", kAccountTs, out, uid),
              PrivateRestError::None);
    EXPECT_EQ(uid, 77U);
    ASSERT_NE(out.find("BTC"), nullptr);
}

TEST(ParseAccountResponseUid, AnAnswerWithoutAUsableUidIsRefusedAndNothingMoves) {
    for (const std::string& field : std::vector<std::string>{"", R"("uid":0,)", R"("uid":-5,)", R"("uid":1.5,)", R"("uid":"354937868",)", R"("uid":null,)",
                                                           R"("uid":true,)", R"("uid":18446744073709551616,)", R"("uid":[1],)"}) {
        SCOPED_TRACE(field);
        AccountSnapshot out = sentinel_snapshot(2);
        std::uint64_t uid = 4242;
        EXPECT_EQ(parse_account_response(account_body_with_uid_field(field), kAccountTs, out, uid), PrivateRestError::MalformedResponse);
        expect_sentinel_untouched(out, 2);
        EXPECT_EQ(uid, 4242U);
    }
}

TEST(ParseAccountResponseUid, AGoodUidDoesNotRescueABadAnswer) {
    // The uid is only handed out with a snapshot that was accepted whole.
    AccountSnapshot out = sentinel_snapshot(2);
    std::uint64_t uid = 4242;
    EXPECT_EQ(parse_account_response(R"({"uid":9,"canTrade":true,"balances":[{"asset":"BTC","free":"-1","locked":"0"}]})", kAccountTs, out, uid),
              PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 2);
    EXPECT_EQ(uid, 4242U);
    EXPECT_EQ(parse_account_response(kUidBody, 0, out, uid), PrivateRestError::ClockNotFresh);
    expect_sentinel_untouched(out, 2);
    EXPECT_EQ(uid, 4242U);
}

TEST(ParseAccountResponseUid, TheOverloadWithoutAUidDoesNotCareAboutTheField) {
    for (const std::string& field : std::vector<std::string>{"", R"("uid":0,)", R"("uid":"x",)", R"("uid":-1,)"}) {
        SCOPED_TRACE(field);
        AccountSnapshot out{};
        EXPECT_EQ(parse_account_response(account_body_with_uid_field(field), kAccountTs, out), PrivateRestError::None);
    }
}

// --- FI-033: malformed account data never becomes a malformed snapshot (audit P1-003) ---
//
// Deterministic (fixed seed) fuzz over the whole parse path: random asset names (empty, overlong, spaces, NUL and
// control bytes, invalid UTF-8, repeats), random balances (zero, huge, negative, too many digits, not a number)
// and random entry counts around the capacity. Whatever comes in, either the snapshot is exactly what the factory
// promises or the fetch failed with one of the documented errors and `out` is the sentinel it started as.

namespace {

struct Xorshift64 {
    std::uint64_t s;
    std::uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    std::uint64_t below(std::uint64_t n) { return next() % n; }
};

void append_json_string(std::string& out, std::string_view bytes) {
    out.push_back('"');
    for (const char ch : bytes) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == '"' || c == '\\') {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
}

std::string random_decimal(Xorshift64& r) {
    switch (r.below(9)) {
        case 0: return "0";
        case 1: return "0.00000000";
        case 2: return std::to_string(r.below(1'000'000)) + "." + std::string(r.below(10), '7');  // 0..9 fraction digits
        case 3: return std::to_string(r.next());                                                  // overflows at scale 8
        case 4: return "-" + std::to_string(r.below(1000));
        case 5: return "1e5";
        case 6: return "";
        case 7: return std::to_string(r.below(60'000'000'000ULL));  // free + locked can overflow int64 once scaled
        default: return std::to_string(r.below(10'000'000'000ULL));
    }
}

std::string random_name(Xorshift64& r, const std::vector<std::string>& earlier) {
    if (!earlier.empty() && r.below(6) == 0) return earlier[r.below(earlier.size())];  // a repeat
    static constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::string name;
    const std::uint64_t len = r.below(16);  // 0..15: empty, fits (<= 11), too long
    for (std::uint64_t i = 0; i < len; ++i) {
        const std::uint64_t k = r.below(60);
        if (k < 52) {
            name.push_back(kAlphabet[r.below(kAlphabet.size())]);
        } else if (k == 52) {
            name.push_back(' ');
        } else if (k == 53) {
            name.push_back('\0');
        } else if (k == 54) {
            name.push_back(static_cast<char>(1 + r.below(31)));
        } else if (k == 55) {
            name.push_back(static_cast<char>(0x7f));
        } else {
            name.push_back(static_cast<char>(0x80 | r.below(0x80)));  // not valid UTF-8 on its own
        }
    }
    return name;
}

// Every promise an AccountSnapshot carries whatever produced it, plus what the parser adds (no all-zero entries).
bool parsed_snapshot_is_well_formed(const AccountSnapshot& s, std::int64_t expected_ts) {
    if (s.timestamp_ms() != expected_ts) return false;
    const auto assets = s.assets();
    if (assets.size() != s.asset_count() || assets.size() > hy::kMaxAssets) return false;
    for (std::size_t i = 0; i < assets.size(); ++i) {
        const std::string_view name = assets[i].asset_name();
        if (name.empty() || name.size() >= hy::kAssetNameLen) return false;
        for (const char ch : name) {
            const auto c = static_cast<unsigned char>(ch);
            if (c < 0x21 || c > 0x7E) return false;
        }
        std::int64_t total = 0;
        if (assets[i].free_ticks() < 0 || assets[i].locked_ticks() < 0 || !assets[i].total(total)) return false;
        if (assets[i].free_ticks() == 0 && assets[i].locked_ticks() == 0) return false;
        for (std::size_t j = 0; j < i; ++j) {
            if (assets[j].asset_name() == name) return false;
        }
        if (s.find(name) != &assets[i]) return false;
    }
    return true;
}

}  // namespace

TEST(AccountSnapshotFuzz, FI033MalformedAccountDataNeverBecomesAMalformedSnapshot) {
    Xorshift64 rng{0x9E3779B97F4A7C15ULL};
    std::size_t ok = 0, malformed = 0, json_error = 0, capacity = 0;
    for (int iter = 0; iter < 30'000; ++iter) {
        std::string body = R"({"canTrade":)";
        body += rng.below(8) == 0 ? "false" : "true";
        body += R"(,"balances":[)";
        // Half the bodies are adversarial throughout; the other half are mostly valid (and run past kMaxAssets)
        // with an occasional nasty entry, so a body that parses and one that overruns the capacity both occur.
        const bool adversarial = rng.below(2) == 0;
        const std::uint64_t entries = adversarial ? rng.below(8) : 26 + rng.below(14);
        std::vector<std::string> names;
        for (std::uint64_t e = 0; e < entries; ++e) {
            if (e > 0) body += ",";
            const bool nasty = adversarial || rng.below(60) == 0;
            names.push_back(nasty ? random_name(rng, names) : "Q" + std::to_string(rng.below(1'000'000)));
            body += R"({"asset":)";
            append_json_string(body, names.back());
            body += R"(,"free":)";
            append_json_string(body, nasty ? random_decimal(rng) : std::string("1.5"));
            body += R"(,"locked":)";
            append_json_string(body, nasty ? random_decimal(rng) : std::string("0"));
            body += "}";
        }
        body += "]}";

        AccountSnapshot out = sentinel_snapshot(2);
        const PrivateRestError err = parse_account_response(body, kAccountTs, out);
        switch (err) {
            case PrivateRestError::None:
                ++ok;
                ASSERT_TRUE(parsed_snapshot_is_well_formed(out, kAccountTs)) << body;
                break;
            case PrivateRestError::MalformedResponse:
                ++malformed;
                expect_sentinel_untouched(out, 2);
                break;
            case PrivateRestError::JsonParse:
                ++json_error;
                expect_sentinel_untouched(out, 2);
                break;
            case PrivateRestError::CapacityExceeded:
                ++capacity;
                expect_sentinel_untouched(out, 2);
                break;
            case PrivateRestError::Resolve:
            case PrivateRestError::Connect:
            case PrivateRestError::TlsHandshake:
            case PrivateRestError::Write:
            case PrivateRestError::Read:
            case PrivateRestError::HttpStatus:
            case PrivateRestError::ClockSkewTooLarge:
            case PrivateRestError::RateLimitExhausted:
            case PrivateRestError::CancelNotAuthorized:
            case PrivateRestError::RateLimitFrozen:
            case PrivateRestError::InvalidConfig:
            case PrivateRestError::ClockNotFresh:
            case PrivateRestError::SigningFailed:
            default:
                FAIL() << "unexpected error " << static_cast<int>(err) << " for: " << body;
        }
        if (::testing::Test::HasFailure()) return;
    }
    // The generator must reach every outcome, or the invariants above were checked on nothing.
    EXPECT_GT(ok, 1000u);
    EXPECT_GT(malformed, 1000u);
    EXPECT_GT(json_error, 100u);
    EXPECT_GT(capacity, 100u);
}

// --- parse_account_response() with a declared asset scope (the first Testnet joint run, 2026-11-06; L4 spec 4.3) ---
//
// GET /api/v3/account on the Spot Testnet listed 517 balances, every one of them non-zero (the Testnet funds an account in all assets), and a few
// asset names no snapshot can hold. The original contract -- every non-zero asset represented, or the whole fetch fails -- could never read such an
// account, and the process (the uid read at startup, then the account refresher behind the reconnect barrier) never got past it. With a declared
// scope only the declared assets are converted and stored, each exactly as before; every other entry is counted. These tests pin that.

namespace {

using hy::AccountAssetScope;
using hy::AccountParseReport;

AccountAssetScope scope_of(std::initializer_list<std::string_view> names) {
    AccountAssetScope s;
    for (const std::string_view n : names) {
        if (!s.add(n)) ADD_FAILURE() << "the scope refused " << n;
    }
    return s;
}

// A report that no parse wrote: every field is something a parse would never leave (the sentinel of "assigned only on total success").
AccountParseReport sentinel_report() {
    AccountParseReport r;
    r.entries = 7;
    r.represented = 6;
    r.zero_balances = 5;
    r.out_of_scope = 4;
    r.scoped = true;
    return r;
}

void expect_report_untouched(const AccountParseReport& r) {
    const AccountParseReport s = sentinel_report();
    EXPECT_EQ(r.entries, s.entries);
    EXPECT_EQ(r.represented, s.represented);
    EXPECT_EQ(r.zero_balances, s.zero_balances);
    EXPECT_EQ(r.out_of_scope, s.out_of_scope);
    EXPECT_EQ(r.scoped, s.scoped);
}

// The answer the first joint run read, in shape and field order: the commission block first, uid LAST (after the balances and the permissions), and
// balances in the order the exchange gave them -- two names no snapshot can hold at the very front (5 characters = 15 UTF-8 bytes, and 2 characters =
// 6 bytes, neither ASCII), a digit-only name, BNB, BTC, USDT, and `filler` more assets that each hold a few thousand units. Every entry is non-zero.
// `odd_names` false leaves the two non-ASCII names out: an answer that is only too long.
std::string testnet_shaped_account_body(std::size_t filler, bool odd_names = true) {
    std::string body =
        R"({"makerCommission":0,"takerCommission":0,"buyerCommission":0,"sellerCommission":0,)"
        R"("commissionRates":{"maker":"0.00000000","taker":"0.00000000","buyer":"0.00000000","seller":"0.00000000"},)"
        R"("canTrade":true,"canWithdraw":true,"canDeposit":true,"brokered":false,"requireSelfTradePrevention":false,"preventSor":false,)"
        R"("updateTime":1762400000000,"accountType":"SPOT","balances":[)";
    const auto entry = [&body](std::string_view asset_json, std::string_view free_text) {
        if (body.back() != '[') body += ",";
        body += R"({"asset":)";
        body += asset_json;
        body += R"(,"free":")";
        body += free_text;
        body += R"(","locked":"0.00000000"})";
    };
    if (odd_names) {
        entry(R"("测试币种字")", "10000.00000000");
        entry(R"("测试")", "10000.00000000");
    }
    entry(R"("456")", "10000.00000000");
    entry(R"("BNB")", "1000.00000000");
    entry(R"("BTC")", "1.50000000");
    entry(R"("USDT")", "10000.12345678");
    for (std::size_t i = 0; i < filler; ++i) entry("\"X" + std::to_string(i) + "\"", "12345.00000000");
    body += R"(],"permissions":["SPOT"],"uid":1234567890123456789})";
    return body;
}

constexpr std::uint64_t kTestnetShapedUid = 1'234'567'890'123'456'789ULL;
constexpr std::size_t kTestnetShapedFiller = 511;  // 6 + 511 = the 517 entries of the first joint run

}  // namespace

TEST(ParseAccountResponseScope, TheTestnetShapedAnswerIsRefusedWholeWithoutAScope) {
    // the original contract, which a scope is the explicit way out of: the first entry's name cannot be held ...
    AccountSnapshot out = sentinel_snapshot(3);
    EXPECT_EQ(parse_account_response(testnet_shaped_account_body(kTestnetShapedFiller), kAccountTs, out), PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 3);
    // ... and with every name ASCII it is the 33rd non-zero asset
    EXPECT_EQ(parse_account_response(testnet_shaped_account_body(kTestnetShapedFiller, /*odd_names=*/false), kAccountTs, out), PrivateRestError::CapacityExceeded);
    expect_sentinel_untouched(out, 3);
    // an EMPTY scope declares nothing: the same refusal
    AccountParseReport report = sentinel_report();
    EXPECT_EQ(parse_account_response(testnet_shaped_account_body(kTestnetShapedFiller), kAccountTs, out, AccountAssetScope{}, &report),
              PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 3);
    expect_report_untouched(report);
}

TEST(ParseAccountResponseScope, TheTestnetShapedAnswerIsReadWithTheDeclaredScopeAndTheRestIsCounted) {
    const std::string body = testnet_shaped_account_body(kTestnetShapedFiller);
    AccountSnapshot out{};
    std::uint64_t uid = 0;
    AccountParseReport report{};
    ASSERT_EQ(parse_account_response(body, kAccountTs, out, uid, scope_of({"BTC", "USDT"}), &report), PrivateRestError::None);
    EXPECT_EQ(uid, kTestnetShapedUid);
    EXPECT_TRUE(out.can_trade());
    EXPECT_EQ(out.timestamp_ms(), kAccountTs);
    ASSERT_EQ(out.asset_count(), 2u);
    ASSERT_NE(out.find("BTC"), nullptr);
    ASSERT_NE(out.find("USDT"), nullptr);
    EXPECT_EQ(out.find("BTC")->free_ticks(), 150'000'000);
    EXPECT_EQ(out.find("BTC")->locked_ticks(), 0);
    EXPECT_EQ(out.find("USDT")->free_ticks(), 1'000'012'345'678LL);
    for (const char* other : {"BNB", "456", "X0", "X510"}) EXPECT_EQ(out.find(other), nullptr) << other << " is not in the scope: never stored";
    EXPECT_EQ(report.entries, 517u);
    EXPECT_EQ(report.represented, 2u);
    EXPECT_EQ(report.zero_balances, 0u);
    EXPECT_EQ(report.out_of_scope, 515u);
    EXPECT_TRUE(report.scoped);

    // the overload without a uid takes the same answer, and the report is optional
    AccountSnapshot plain{};
    ASSERT_EQ(parse_account_response(body, kAccountTs, plain, scope_of({"BTC", "USDT"})), PrivateRestError::None);
    EXPECT_EQ(plain.asset_count(), 2u);
}

TEST(ParseAccountResponseScope, EntriesOutsideTheScopeAreNeverConvertedNorNameChecked) {
    // Every one of these entries would fail an unscoped fetch (or take the 33rd slot); none of them is declared.
    const std::string body = R"({"canTrade":true,"balances":[
        {"asset":"BTC","free":"1.5","locked":"0"},
        {"asset":"NEG","free":"-5","locked":"0"},
        {"asset":"FRAC","free":"1.123456789","locked":"0"},
        {"asset":"EXP","free":"1e5","locked":"0"},
        {"asset":"HUGE","free":"99999999999999999999","locked":"0"},
        {"asset":"OVERFLOW","free":"92233720368.54775807","locked":"0.00000001"},
        {"asset":"AVERYLONGASSETNAMEOFFORTYBYTES0123456789","free":"1","locked":"0"},
        {"asset":"A B","free":"1","locked":"0"},
        {"asset":"NUL\u0000X","free":"1","locked":"0"},
        {"asset":"","free":"1","locked":"0"},
        {"asset":"DUP","free":"1","locked":"0"},
        {"asset":"DUP","free":"2","locked":"0"}
    ]})";
    AccountSnapshot unscoped{};
    EXPECT_EQ(parse_account_response(body, kAccountTs, unscoped), PrivateRestError::MalformedResponse) << "the positive control: unscoped, this answer is refused";

    AccountSnapshot out{};
    AccountParseReport report{};
    ASSERT_EQ(parse_account_response(body, kAccountTs, out, scope_of({"BTC"}), &report), PrivateRestError::None);
    ASSERT_EQ(out.asset_count(), 1u);
    EXPECT_EQ(out.find("BTC")->free_ticks(), 150'000'000);
    EXPECT_EQ(report.entries, 12u);
    EXPECT_EQ(report.represented, 1u);
    EXPECT_EQ(report.out_of_scope, 11u);
}

TEST(ParseAccountResponseScope, TheShapeOfEveryEntryIsStillJudgedWholeInScopeOrNot) {
    // 4.1 does not bend: the answer's shape is judged whole, so an entry that is not an object with the three string fields fails the fetch even when
    // its asset (if it has one) is outside the scope.
    for (const std::string& entry : std::vector<std::string>{R"(42)", R"(null)", R"("ZZZ")", R"({"asset":"ZZZ","free":5,"locked":"0"})",
                                                             R"({"asset":"ZZZ","free":"1"})", R"({"free":"1","locked":"0"})",
                                                             R"({"asset":7,"free":"1","locked":"0"})", R"({"asset":"ZZZ","free":null,"locked":"0"})"}) {
        SCOPED_TRACE(entry);
        const std::string body = R"({"canTrade":true,"uid":9,"balances":[{"asset":"BTC","free":"1","locked":"0"},)" + entry + "]}";
        AccountSnapshot out = sentinel_snapshot(2);
        std::uint64_t uid = 4242;
        AccountParseReport report = sentinel_report();
        EXPECT_EQ(parse_account_response(body, kAccountTs, out, uid, scope_of({"BTC"}), &report), PrivateRestError::MalformedResponse);
        expect_sentinel_untouched(out, 2);
        EXPECT_EQ(uid, 4242U);
        expect_report_untouched(report);
    }
}

TEST(ParseAccountResponseScope, ADeclaredAssetIsJudgedExactlyAsBefore) {
    // Each of these entries is IN the scope: the full strictness of an unscoped fetch applies, and the answer is refused whole.
    for (const std::string& entry : std::vector<std::string>{R"({"asset":"BTC","free":"-1","locked":"0"})", R"({"asset":"BTC","free":"1","locked":"-0.1"})",
                                                             R"({"asset":"BTC","free":"1.123456789","locked":"0"})", R"({"asset":"BTC","free":"1e5","locked":"0"})",
                                                             R"({"asset":"BTC","free":"not-a-number","locked":"0"})",
                                                             R"({"asset":"BTC","free":"92233720368.54775808","locked":"0"})",
                                                             R"({"asset":"BTC","free":"92233720368.54775807","locked":"0.00000001"})",
                                                             R"({"asset":"BTC","free":"","locked":"0"})"}) {
        SCOPED_TRACE(entry);
        const std::string body = R"({"canTrade":true,"balances":[{"asset":"ETH","free":"3","locked":"0"},)" + entry + "]}";
        AccountSnapshot out = sentinel_snapshot(2);
        AccountParseReport report = sentinel_report();
        EXPECT_EQ(parse_account_response(body, kAccountTs, out, scope_of({"BTC", "ETH"}), &report), PrivateRestError::MalformedResponse);
        expect_sentinel_untouched(out, 2);
        expect_report_untouched(report);
    }
    // a declared asset that appears twice is a duplicate, however many other entries are skipped
    {
        AccountSnapshot out = sentinel_snapshot(2);
        EXPECT_EQ(parse_account_response(R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1","locked":"0"},{"asset":"X","free":"1","locked":"0"},)"
                                         R"({"asset":"BTC","free":"2","locked":"0"}]})",
                                         kAccountTs, out, scope_of({"BTC"})),
                  PrivateRestError::MalformedResponse);
        expect_sentinel_untouched(out, 2);
    }
    // a declared asset whose balance is zero takes no slot (and is counted as zero), exactly as without a scope
    {
        AccountSnapshot out{};
        AccountParseReport report{};
        ASSERT_EQ(parse_account_response(R"({"canTrade":true,"balances":[{"asset":"BTC","free":"0","locked":"0.00000000"},{"asset":"USDT","free":"5","locked":"0"},)"
                                         R"({"asset":"OTHER","free":"9","locked":"0"}]})",
                                         kAccountTs, out, scope_of({"BTC", "USDT"}), &report),
                  PrivateRestError::None);
        EXPECT_EQ(out.asset_count(), 1u);
        EXPECT_EQ(out.find("BTC"), nullptr);
        EXPECT_NE(out.find("USDT"), nullptr);
        EXPECT_EQ(report.entries, 3u);
        EXPECT_EQ(report.represented, 1u);
        EXPECT_EQ(report.zero_balances, 1u);
        EXPECT_EQ(report.out_of_scope, 1u);
    }
    // a declared asset the answer does not list is simply absent (a balance that is not there is not an error; the pre-trade check then finds none)
    {
        AccountSnapshot out{};
        ASSERT_EQ(parse_account_response(R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1","locked":"0"}]})", kAccountTs, out,
                                         scope_of({"BTC", "USDT", "ETH"})),
                  PrivateRestError::None);
        EXPECT_EQ(out.asset_count(), 1u);
        EXPECT_EQ(out.find("USDT"), nullptr);
        EXPECT_EQ(out.find("ETH"), nullptr);
    }
}

TEST(ParseAccountResponseScope, TheScopeDecidesByTheWholeNameAlone) {
    // Nothing but the name decides whether an entry is kept: a look-alike is out of scope and a declared name is never skipped.
    AccountSnapshot out{};
    AccountParseReport report{};
    ASSERT_EQ(parse_account_response(R"({"canTrade":true,"balances":[
                  {"asset":"BTCX","free":"1","locked":"0"}, {"asset":"BT","free":"1","locked":"0"}, {"asset":"btc","free":"1","locked":"0"},
                  {"asset":"XBTC","free":"1","locked":"0"}, {"asset":"BTC ","free":"1","locked":"0"}, {"asset":"BTC","free":"2","locked":"1"}]})",
                                     kAccountTs, out, scope_of({"BTC"}), &report),
              PrivateRestError::None);
    ASSERT_EQ(out.asset_count(), 1u);
    EXPECT_EQ(out.find("BTC")->free_ticks(), 200'000'000);
    EXPECT_EQ(out.find("BTC")->locked_ticks(), 100'000'000);
    EXPECT_EQ(report.represented, 1u);
    EXPECT_EQ(report.out_of_scope, 5u);
}

TEST(ParseAccountResponseScope, TheUidStaysRequiredAndNothingMovesOnAFailure) {
    const AccountAssetScope scope = scope_of({"BTC"});
    for (const std::string& field : std::vector<std::string>{"", R"("uid":0,)", R"("uid":-5,)", R"("uid":"354937868",)", R"("uid":1.5,)"}) {
        SCOPED_TRACE(field);
        AccountSnapshot out = sentinel_snapshot(2);
        std::uint64_t uid = 4242;
        AccountParseReport report = sentinel_report();
        EXPECT_EQ(parse_account_response(account_body_with_uid_field(field), kAccountTs, out, uid, scope, &report), PrivateRestError::MalformedResponse);
        expect_sentinel_untouched(out, 2);
        EXPECT_EQ(uid, 4242U);
        expect_report_untouched(report);
    }
    // a clock that was never calibrated is refused before anything is read, scope or not
    AccountSnapshot out = sentinel_snapshot(2);
    AccountParseReport report = sentinel_report();
    EXPECT_EQ(parse_account_response(kUidBody, 0, out, scope, &report), PrivateRestError::ClockNotFresh);
    expect_sentinel_untouched(out, 2);
    expect_report_untouched(report);
}

TEST(ParseAccountResponseScope, TheReportAddsUpAndSaysWhetherAScopeWasDeclared) {
    {
        AccountSnapshot out{};
        AccountParseReport report = sentinel_report();
        ASSERT_EQ(parse_account_response(R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1","locked":"0"},{"asset":"ETH","free":"0","locked":"0"},)"
                                         R"({"asset":"USDT","free":"2","locked":"0"}]})",
                                         kAccountTs, out, AccountAssetScope{}, &report),
                  PrivateRestError::None);
        EXPECT_FALSE(report.scoped) << "an empty scope declares nothing";
        EXPECT_EQ(report.entries, 3u);
        EXPECT_EQ(report.represented, 2u);
        EXPECT_EQ(report.zero_balances, 1u);
        EXPECT_EQ(report.out_of_scope, 0u);
        EXPECT_EQ(report.entries, report.represented + report.zero_balances + report.out_of_scope);
    }
    {
        AccountSnapshot out{};
        AccountParseReport report{};
        const std::string body = testnet_shaped_account_body(40);
        ASSERT_EQ(parse_account_response(body, kAccountTs, out, scope_of({"BTC", "USDT", "BNB", "X7"}), &report), PrivateRestError::None);
        EXPECT_TRUE(report.scoped);
        EXPECT_EQ(report.entries, 46u);
        EXPECT_EQ(report.represented, 4u);
        EXPECT_EQ(report.entries, report.represented + report.zero_balances + report.out_of_scope);
        EXPECT_EQ(report.represented, out.asset_count());
    }
}

TEST(ParseAccountResponseScope, SixteenDeclaredAssetsAmongHundredsAreAllKept) {
    // the scope's capacity (16) is within a snapshot's (32): a scoped parse can never be refused for capacity
    std::string body = R"({"canTrade":true,"balances":[)";
    AccountAssetScope scope;
    for (int i = 0; i < 600; ++i) {
        if (i > 0) body += ",";
        body += "{\"asset\":\"Z" + std::to_string(i) + "\",\"free\":\"" + std::to_string(i + 1) + "\",\"locked\":\"0\"}";
        if (i % 37 == 0 && scope.size() < AccountAssetScope::kCapacity) {
            ASSERT_TRUE(scope.add("Z" + std::to_string(i)));
        }
    }
    body += "]}";
    ASSERT_EQ(scope.size(), AccountAssetScope::kCapacity);
    AccountSnapshot out{};
    AccountParseReport report{};
    ASSERT_EQ(parse_account_response(body, kAccountTs, out, scope, &report), PrivateRestError::None);
    EXPECT_EQ(out.asset_count(), AccountAssetScope::kCapacity);
    EXPECT_EQ(report.out_of_scope, 600u - AccountAssetScope::kCapacity);
    for (int i = 0; i < 592; i += 37) {  // 16 declared names: 0, 37, ... 555 (592 would be the 17th, which the scope refused)
        const AssetBalance* a = out.find("Z" + std::to_string(i));
        ASSERT_NE(a, nullptr) << i;
        EXPECT_EQ(a->free_ticks(), static_cast<std::int64_t>(i + 1) * 100'000'000);
    }
}

// The property that makes a scope safe to add: it can only ever REMOVE failures, never add one, and what it keeps is exactly what the unscoped parse
// holds for those names. Deterministic (fixed seed), over the same adversarial bodies as FI-033 plus long, mostly valid ones.
TEST(ParseAccountResponseScope, FuzzAScopeOnlyRemovesFailuresAndNeverChangesWhatItKeeps) {
    Xorshift64 rng{0xBB67AE8584CAA73BULL};
    std::size_t both_ok = 0, rescued = 0, both_failed = 0;
    for (int iter = 0; iter < 30'000; ++iter) {
        std::string body = R"({"canTrade":true,"balances":[)";
        const bool adversarial = rng.below(2) == 0;
        const std::uint64_t entries = adversarial ? 1 + rng.below(8) : 20 + rng.below(20);  // the long ones overrun the 32 slots
        std::vector<std::string> names;
        for (std::uint64_t e = 0; e < entries; ++e) {
            if (e > 0) body += ",";
            const bool nasty = adversarial || rng.below(25) == 0;
            names.push_back(nasty ? random_name(rng, names) : "Q" + std::to_string(rng.below(1'000'000)));
            body += R"({"asset":)";
            append_json_string(body, names.back());
            body += R"(,"free":)";
            append_json_string(body, nasty ? random_decimal(rng) : std::string("1.5"));
            body += R"(,"locked":)";
            append_json_string(body, nasty ? random_decimal(rng) : std::string("0"));
            body += "}";
        }
        body += "]}";

        AccountAssetScope scope;
        for (std::uint64_t picks = 1 + rng.below(4); picks > 0; --picks) {
            (void)scope.add(rng.below(8) == 0 ? std::string("ABSENT") : names[rng.below(names.size())]);  // a nasty name is simply refused
        }
        if (!scope.active()) {
            ASSERT_TRUE(scope.add("ABSENT"));
        }

        AccountSnapshot full = sentinel_snapshot(2);
        AccountSnapshot part = sentinel_snapshot(2);
        AccountParseReport report = sentinel_report();
        const PrivateRestError err_full = parse_account_response(body, kAccountTs, full);
        const PrivateRestError err_part = parse_account_response(body, kAccountTs, part, scope, &report);

        if (err_full == PrivateRestError::None) {
            ASSERT_EQ(err_part, PrivateRestError::None) << "a scope must never add a failure: " << body;
        }
        if (err_part == PrivateRestError::None) {
            ASSERT_TRUE(parsed_snapshot_is_well_formed(part, kAccountTs)) << body;
            for (const AssetBalance& a : part.assets()) ASSERT_TRUE(scope.contains(a.asset_name())) << "an asset outside the scope was stored: " << body;
            ASSERT_TRUE(report.scoped);
            ASSERT_EQ(report.entries, entries) << body;
            ASSERT_EQ(report.entries, report.represented + report.zero_balances + report.out_of_scope) << body;
            ASSERT_EQ(report.represented, part.asset_count()) << body;
            if (err_full == PrivateRestError::None) {
                ++both_ok;
                std::size_t kept = 0;
                for (const AssetBalance& a : full.assets()) {
                    if (!scope.contains(a.asset_name())) continue;
                    ++kept;
                    const AssetBalance* b = part.find(a.asset_name());
                    ASSERT_NE(b, nullptr) << "a declared asset was skipped: " << body;
                    ASSERT_EQ(b->free_ticks(), a.free_ticks()) << body;
                    ASSERT_EQ(b->locked_ticks(), a.locked_ticks()) << body;
                }
                ASSERT_EQ(part.asset_count(), kept) << body;
            } else {
                ++rescued;
            }
        } else {
            ++both_failed;
            expect_sentinel_untouched(part, 2);
            expect_report_untouched(report);
        }
        if (::testing::Test::HasFailure()) return;
    }
    // The generator must reach every outcome, or the properties above were checked on nothing.
    EXPECT_GT(both_ok, 500u);
    EXPECT_GT(rescued, 5000u) << "answers the scope reads and the original contract refuses (the whole point)";
    EXPECT_GT(both_failed, 500u);
}

// --- map_binance_order_status() -- L4 §6.5's status-string table ---

TEST(MapBinanceOrderStatus, EveryKnownStatusMapsToItsDocumentedState) {
    const std::pair<std::string_view, OrderState> kTable[] = {
        {"NEW", OrderState::Accepted},
        {"PARTIALLY_FILLED", OrderState::PartialFill},
        {"FILLED", OrderState::Filled},
        {"PENDING_CANCEL", OrderState::CancelRequested},
        {"CANCELED", OrderState::Cancelled},
        {"REJECTED", OrderState::Rejected},
        {"EXPIRED", OrderState::Expired},
        {"EXPIRED_IN_MATCH", OrderState::Expired},
    };
    for (const auto& [status, expected] : kTable) {
        OrderState out{};
        ASSERT_TRUE(map_binance_order_status(status, out)) << status;
        EXPECT_EQ(out, expected) << status;
    }
}

TEST(MapBinanceOrderStatus, UnrecognizedStatusIsRejectedNotGuessed) {
    OrderState out = OrderState::Filled;  // sentinel
    EXPECT_FALSE(map_binance_order_status("SOME_FUTURE_STATUS", out));
    EXPECT_EQ(out, OrderState::Filled);  // untouched
}

// --- parse_order_query_response() -- L4 §6.1.2 schema + field-match, §6.1.1 fill derivation ---

TEST(ParseOrderQueryResponse, FullSuccessPathFindsAndDerivesAvgFillPrice) {
    const auto expected = make_btcusdt_expectation("test-coid-001");
    const auto result = parse_order_query_response(
        R"({"symbol":"BTCUSDT","orderId":12345,"clientOrderId":"test-coid-001",)"
        R"("price":"50000.12","origQty":"0.100000","executedQty":"0.050000",)"
        R"("cummulativeQuoteQty":"2500.00000000","status":"PARTIALLY_FILLED",)"
        R"("side":"BUY","type":"LIMIT","timeInForce":"GTC"})",
        expected);
    ASSERT_EQ(result.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.confirmed_state, OrderState::PartialFill);
    EXPECT_EQ(result.exchange_order_id, 12345);
    EXPECT_EQ(result.filled_qty_ticks, 50'000);          // "0.050000" at qty_scale=6
    EXPECT_EQ(result.avg_fill_price_ticks, 5'000'000);   // 2500.00000000/0.050000 = 50000.00
}

TEST(ParseOrderQueryResponse, UnfilledOrderReportsZeroFillFieldsNotDivideByZero) {
    const auto expected = make_btcusdt_expectation("test-coid-002");
    const auto result = parse_order_query_response(
        R"({"symbol":"BTCUSDT","orderId":1,"clientOrderId":"test-coid-002",)"
        R"("price":"50000.12","origQty":"0.100000","executedQty":"0.000000",)"
        R"("cummulativeQuoteQty":"0.00000000","status":"NEW",)"
        R"("side":"BUY","type":"LIMIT","timeInForce":"GTC"})",
        expected);
    ASSERT_EQ(result.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.confirmed_state, OrderState::Accepted);
    EXPECT_EQ(result.filled_qty_ticks, 0);
    EXPECT_EQ(result.avg_fill_price_ticks, 0);
}

TEST(ParseOrderQueryResponse, MalformedJsonIsInconclusive) {
    const auto expected = make_btcusdt_expectation("test-coid-003");
    EXPECT_EQ(parse_order_query_response("not json", expected).outcome, QueryOutcome::Inconclusive);
}

TEST(ParseOrderQueryResponse, EachMissingRequiredFieldIsInconclusive) {
    const auto expected = make_btcusdt_expectation("test-coid-004");
    // One full valid body, then each required field independently removed.
    const std::string_view kFields[] = {
        "symbol", "orderId", "clientOrderId", "price", "origQty", "executedQty",
        "cummulativeQuoteQty", "status", "side", "type", "timeInForce",
    };
    for (auto field : kFields) {
        std::string body =
            R"({"symbol":"BTCUSDT","orderId":1,"clientOrderId":"test-coid-004",)"
            R"("price":"50000.12","origQty":"0.100000","executedQty":"0.000000",)"
            R"("cummulativeQuoteQty":"0.00000000","status":"NEW",)"
            R"("side":"BUY","type":"LIMIT","timeInForce":"GTC"})";
        // Rename the target field's key so it's absent under its expected name (cheaper than
        // building 11 bespoke bodies, and just as precise -- the parser looks up by name).
        const std::string needle = "\"" + std::string(field) + "\":";
        const auto pos = body.find(needle);
        ASSERT_NE(pos, std::string::npos) << field;
        body.replace(pos, needle.size(), "\"_absent_\":");
        EXPECT_EQ(parse_order_query_response(body, expected).outcome, QueryOutcome::Inconclusive)
            << "field=" << field;
    }
}

TEST(ParseOrderQueryResponse, EachFieldMismatchIsInconclusive) {
    const auto expected = make_btcusdt_expectation("test-coid-005");
    auto body_with = [](std::string_view coid, std::string_view symbol, std::string_view side,
                         std::string_view type, std::string_view tif, std::string_view price,
                         std::string_view qty) {
        return std::string(R"({"symbol":")") + std::string(symbol) +
               R"(","orderId":1,"clientOrderId":")" + std::string(coid) + R"(",)" + R"("price":")" +
               std::string(price) + R"(","origQty":")" + std::string(qty) +
               R"(","executedQty":"0.000000","cummulativeQuoteQty":"0.00000000",)" +
               R"("status":"NEW","side":")" + std::string(side) + R"(","type":")" +
               std::string(type) + R"(","timeInForce":")" + std::string(tif) + R"("})";
    };
    EXPECT_EQ(parse_order_query_response(
                  body_with("WRONG-COID", "BTCUSDT", "BUY", "LIMIT", "GTC", "50000.12", "0.100000"),
                  expected)
                  .outcome,
              QueryOutcome::Inconclusive)
        << "coid mismatch";
    EXPECT_EQ(parse_order_query_response(
                  body_with("test-coid-005", "ETHUSDT", "BUY", "LIMIT", "GTC", "50000.12",
                            "0.100000"),
                  expected)
                  .outcome,
              QueryOutcome::Inconclusive)
        << "symbol mismatch";
    EXPECT_EQ(parse_order_query_response(
                  body_with("test-coid-005", "BTCUSDT", "SELL", "LIMIT", "GTC", "50000.12",
                            "0.100000"),
                  expected)
                  .outcome,
              QueryOutcome::Inconclusive)
        << "side mismatch";
    EXPECT_EQ(parse_order_query_response(
                  body_with("test-coid-005", "BTCUSDT", "BUY", "MARKET", "GTC", "50000.12",
                            "0.100000"),
                  expected)
                  .outcome,
              QueryOutcome::Inconclusive)
        << "type mismatch";
    EXPECT_EQ(parse_order_query_response(
                  body_with("test-coid-005", "BTCUSDT", "BUY", "LIMIT", "IOC", "50000.12",
                            "0.100000"),
                  expected)
                  .outcome,
              QueryOutcome::Inconclusive)
        << "timeInForce mismatch";
    EXPECT_EQ(parse_order_query_response(
                  body_with("test-coid-005", "BTCUSDT", "BUY", "LIMIT", "GTC", "1.00", "0.100000"),
                  expected)
                  .outcome,
              QueryOutcome::Inconclusive)
        << "price mismatch";
    EXPECT_EQ(parse_order_query_response(
                  body_with("test-coid-005", "BTCUSDT", "BUY", "LIMIT", "GTC", "50000.12",
                            "9.000000"),
                  expected)
                  .outcome,
              QueryOutcome::Inconclusive)
        << "qty mismatch";
}

TEST(ParseOrderQueryResponse, UnrecognizedStatusIsInconclusive) {
    const auto expected = make_btcusdt_expectation("test-coid-006");
    const auto result = parse_order_query_response(
        R"({"symbol":"BTCUSDT","orderId":1,"clientOrderId":"test-coid-006",)"
        R"("price":"50000.12","origQty":"0.100000","executedQty":"0.000000",)"
        R"("cummulativeQuoteQty":"0.00000000","status":"SOME_FUTURE_STATUS",)"
        R"("side":"BUY","type":"LIMIT","timeInForce":"GTC"})",
        expected);
    EXPECT_EQ(result.outcome, QueryOutcome::Inconclusive);
}

// --- Spot cancel identity and DELETE /api/v3/order response validation ---

TEST(BuildSpotCancelQuery, CanonicalizesBothOrderIdsAliasWindowAndSymbol) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();
    const auto query = build_spot_cancel_query(expected, cancel, 5000);

    ASSERT_TRUE(query.has_value());
    EXPECT_EQ(query->bytes(),
              "newClientOrderId=spot-cancel-alias&orderId=12345&origClientOrderId=spot-cancel-original&"
              "recvWindow=5000&symbol=BTCUSDT");
}

TEST(BuildSpotCancelQuery, RejectsInvalidOrderIdentityAliasAndReceiveWindow) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto valid_cancel = make_spot_cancel_identity();

    EXPECT_FALSE(build_spot_cancel_query(expected, make_spot_cancel_identity(kSpotCancelAliasClientId, 0), 5000));
    EXPECT_FALSE(build_spot_cancel_query(expected, make_spot_cancel_identity(kSpotCancelAliasClientId, -1), 5000));
    EXPECT_FALSE(build_spot_cancel_query(expected, make_spot_cancel_identity(""), 5000));
    EXPECT_FALSE(build_spot_cancel_query(expected, make_spot_cancel_identity(kSpotCancelOriginalClientId), 5000));
    EXPECT_FALSE(build_spot_cancel_query(expected, valid_cancel, 0));
    EXPECT_FALSE(build_spot_cancel_query(expected, valid_cancel, -1));
    EXPECT_FALSE(build_spot_cancel_query(expected, valid_cancel, 60'001));
}

TEST(ParseSpotCancelResponse, AcceptsDocumentedCanceledResponseWithZeroFill) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();

    // The body is the documented HTTP 200 DELETE response for an order canceled before any fill.
    const auto result = parse_spot_cancel_response(make_spot_cancel_response(), expected, cancel);

    ASSERT_EQ(result.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.confirmed_state, OrderState::Cancelled);
    EXPECT_EQ(result.exchange_order_id, kSpotCancelExchangeOrderId);
    EXPECT_EQ(result.filled_qty_ticks, 0);
    EXPECT_EQ(result.avg_fill_price_ticks, 0);
}

TEST(ParseSpotCancelResponse, AcceptsDocumentedCanceledResponseWithPartialFill) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();

    // A 200 CANCELED reply can report fills completed before cancellation took effect.
    const auto result = parse_spot_cancel_response(
        make_spot_cancel_response("0.050000", "2500.00600000"), expected, cancel);

    ASSERT_EQ(result.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.confirmed_state, OrderState::Cancelled);
    EXPECT_EQ(result.exchange_order_id, kSpotCancelExchangeOrderId);
    EXPECT_EQ(result.filled_qty_ticks, 50'000);
    EXPECT_EQ(result.avg_fill_price_ticks, 5'000'012);
}

TEST(ParseSpotCancelResponse, RejectsSymbolOrderIdentityAliasListAndStatusMismatches) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();
    const std::string valid = make_spot_cancel_response();
    const std::pair<std::string_view, std::string> mismatches[] = {
        {"symbol", replace_once(valid, "BTCUSDT", "ETHUSDT")},
        {"original client order id", replace_once(valid, "spot-cancel-original", "other-original")},
        {"cancel alias", replace_once(valid, "spot-cancel-alias", "other-alias")},
        {"numeric order id", replace_once(valid, "\"orderId\":12345", "\"orderId\":12346")},
        {"order list id", replace_once(valid, "\"orderListId\":-1", "\"orderListId\":7")},
        {"status", replace_once(valid, "\"status\":\"CANCELED\"", "\"status\":\"PARTIALLY_FILLED\"")},
    };

    for (const auto& [field, body] : mismatches) {
        EXPECT_EQ(parse_spot_cancel_response(body, expected, cancel).outcome, QueryOutcome::Inconclusive) << field;
    }
}

TEST(ParseSpotCancelResponse, RejectsFullInvalidAndUnpricedFills) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();
    const std::pair<std::string_view, std::string_view> invalid_fills[] = {
        {"0.100000", "5000.01200000"},      // fully filled, so CANCELED cannot describe this order
        {"0.101000", "5050.01212000"},      // execution exceeds the submitted quantity
        {"-0.010000", "-500.00120000"},     // negative execution and quote amounts
        {"0.050000", "0.00000000"},         // positive execution without a positive average price
    };

    for (const auto& [executed_qty, cumulative_quote_qty] : invalid_fills) {
        EXPECT_EQ(parse_spot_cancel_response(
                      make_spot_cancel_response(executed_qty, cumulative_quote_qty), expected, cancel)
                      .outcome,
                  QueryOutcome::Inconclusive)
            << "executedQty=" << executed_qty;
    }
}

TEST(ParseSpotCancelResponse, ErrorBodyNeverBecomesSuccessfulCancellation) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();

    EXPECT_EQ(parse_spot_cancel_response(R"({"code":-2011,"msg":"Unknown order sent."})", expected, cancel).outcome,
              QueryOutcome::Inconclusive);
    EXPECT_EQ(parse_spot_cancel_response("", expected, cancel).outcome, QueryOutcome::Inconclusive);
}

// --- parse_submit_order_response() -- TODO 1A.3 / SUBMITPORT spec §4.2 ---

TEST(ParseSubmitOrderResponse, FullSuccessPathAcceptedNoFill) {
    const auto rules = make_btcusdt_rules();
    const auto resp = parse_submit_order_response(
        R"({"symbol":"BTCUSDT","orderId":777,"clientOrderId":"submit-coid-001",)"
        R"("transactTime":1700000000000,"price":"50000.12","origQty":"0.100000",)"
        R"("executedQty":"0.000000","cummulativeQuoteQty":"0.00000000","status":"NEW",)"
        R"("side":"BUY","type":"LIMIT","timeInForce":"GTC"})",
        "submit-coid-001", rules, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000);
    ASSERT_EQ(resp.outcome, SubmitOutcome::Accepted);
    EXPECT_EQ(resp.exchange_status, OrderState::Accepted);
    EXPECT_EQ(resp.exchange_order_id, 777);
    EXPECT_EQ(resp.filled_qty_ticks, 0);
    EXPECT_EQ(resp.avg_fill_price_ticks, 0);
}

TEST(ParseSubmitOrderResponse, NonPositiveExchangeOrderIdIsNetworkError) {
    const auto rules = make_btcusdt_rules();
    for (const std::int64_t order_id : {0, -1}) {
        const std::string body =
            std::string(R"({"symbol":"BTCUSDT","orderId":)") + std::to_string(order_id) +
            R"(,"clientOrderId":"submit-coid-invalid-id","transactTime":1700000000000,)"
            R"("price":"50000.12","origQty":"0.100000","executedQty":"0.000000",)"
            R"("cummulativeQuoteQty":"0.00000000","status":"NEW","side":"BUY",)"
            R"("type":"LIMIT","timeInForce":"GTC"})";
        const auto resp = parse_submit_order_response(body, "submit-coid-invalid-id", rules,
                                                       OrderSide::Buy, OrderType::Limit,
                                                       5'000'012, 100'000);
        EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError) << "orderId=" << order_id;
        EXPECT_EQ(resp.exchange_order_id, 0) << "orderId=" << order_id;
        EXPECT_EQ(resp.exchange_status, OrderState::Ambiguous) << "orderId=" << order_id;
        EXPECT_EQ(resp.filled_qty_ticks, 0) << "orderId=" << order_id;
    }
}

TEST(ParseSubmitOrderResponse, FullSuccessPathImmediatePartialFillDerivesAvgPrice) {
    const auto rules = make_btcusdt_rules();
    const auto resp = parse_submit_order_response(
        R"({"symbol":"BTCUSDT","orderId":778,"clientOrderId":"submit-coid-002",)"
        R"("transactTime":1700000000000,"price":"50000.12","origQty":"0.100000",)"
        R"("executedQty":"0.050000","cummulativeQuoteQty":"2500.00000000",)"
        R"("status":"PARTIALLY_FILLED","side":"BUY","type":"LIMIT","timeInForce":"GTC"})",
        "submit-coid-002", rules, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000);
    ASSERT_EQ(resp.outcome, SubmitOutcome::Accepted);
    EXPECT_EQ(resp.exchange_status, OrderState::PartialFill);
    EXPECT_EQ(resp.filled_qty_ticks, 50'000);
    EXPECT_EQ(resp.avg_fill_price_ticks, 5'000'000);  // 2500.00000000 / 0.050000 = 50000.00
}

TEST(ParseSubmitOrderResponse, FullSuccessPathImmediateFullFill) {
    const auto rules = make_btcusdt_rules();
    const auto resp = parse_submit_order_response(
        R"({"symbol":"BTCUSDT","orderId":779,"clientOrderId":"submit-coid-003",)"
        R"("transactTime":1700000000000,"price":"50000.12","origQty":"0.100000",)"
        R"("executedQty":"0.100000","cummulativeQuoteQty":"5000.01200000",)"
        R"("status":"FILLED","side":"BUY","type":"LIMIT","timeInForce":"GTC"})",
        "submit-coid-003", rules, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000);
    ASSERT_EQ(resp.outcome, SubmitOutcome::Accepted);
    EXPECT_EQ(resp.exchange_status, OrderState::Filled);
    EXPECT_EQ(resp.filled_qty_ticks, 100'000);
    EXPECT_EQ(resp.avg_fill_price_ticks, 5'000'012);  // 5000.012 / 0.1 = 50000.12
}

TEST(ParseSubmitOrderResponse, MalformedJsonIsNetworkError) {
    const auto rules = make_btcusdt_rules();
    const auto resp = parse_submit_order_response("not json", "submit-coid-004", rules,
                                                    OrderSide::Buy, OrderType::Limit, 5'000'012,
                                                    100'000);
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError);
}

TEST(ParseSubmitOrderResponse, EachMissingRequiredFieldIsNetworkError) {
    const auto rules = make_btcusdt_rules();
    const std::string_view kFields[] = {
        "symbol", "orderId", "clientOrderId", "transactTime", "price", "origQty",
        "executedQty", "cummulativeQuoteQty", "status", "timeInForce", "type", "side",
    };
    for (auto field : kFields) {
        std::string body =
            R"({"symbol":"BTCUSDT","orderId":1,"clientOrderId":"submit-coid-005",)"
            R"("transactTime":1700000000000,"price":"50000.12","origQty":"0.100000",)"
            R"("executedQty":"0.000000","cummulativeQuoteQty":"0.00000000","status":"NEW",)"
            R"("side":"BUY","type":"LIMIT","timeInForce":"GTC"})";
        const std::string needle = "\"" + std::string(field) + "\":";
        const auto pos = body.find(needle);
        ASSERT_NE(pos, std::string::npos) << field;
        body.replace(pos, needle.size(), "\"_absent_\":");
        const auto resp = parse_submit_order_response(body, "submit-coid-005", rules,
                                                        OrderSide::Buy, OrderType::Limit,
                                                        5'000'012, 100'000);
        EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError) << "field=" << field;
    }
}

TEST(ParseSubmitOrderResponse, EachFieldMismatchIsNetworkError) {
    const auto rules = make_btcusdt_rules();
    auto body_with = [](std::string_view coid, std::string_view symbol, std::string_view side,
                         std::string_view type, std::string_view tif, std::string_view price,
                         std::string_view qty) {
        return std::string(R"({"symbol":")") + std::string(symbol) +
               R"(","orderId":1,"clientOrderId":")" + std::string(coid) +
               R"(","transactTime":1700000000000,"price":")" + std::string(price) +
               R"(","origQty":")" + std::string(qty) +
               R"(","executedQty":"0.000000","cummulativeQuoteQty":"0.00000000",)" +
               R"("status":"NEW","side":")" + std::string(side) + R"(","type":")" +
               std::string(type) + R"(","timeInForce":")" + std::string(tif) + R"("})";
    };
    const std::pair<std::string, const char*> kCases[] = {
        {body_with("WRONG-COID", "BTCUSDT", "BUY", "LIMIT", "GTC", "50000.12", "0.100000"),
         "coid mismatch"},
        {body_with("submit-coid-006", "ETHUSDT", "BUY", "LIMIT", "GTC", "50000.12", "0.100000"),
         "symbol mismatch"},
        {body_with("submit-coid-006", "BTCUSDT", "SELL", "LIMIT", "GTC", "50000.12", "0.100000"),
         "side mismatch"},
        {body_with("submit-coid-006", "BTCUSDT", "BUY", "MARKET", "GTC", "50000.12", "0.100000"),
         "type mismatch"},
        {body_with("submit-coid-006", "BTCUSDT", "BUY", "LIMIT", "IOC", "50000.12", "0.100000"),
         "timeInForce mismatch"},
        {body_with("submit-coid-006", "BTCUSDT", "BUY", "LIMIT", "GTC", "1.00", "0.100000"),
         "price mismatch"},
        {body_with("submit-coid-006", "BTCUSDT", "BUY", "LIMIT", "GTC", "50000.12", "9.000000"),
         "qty mismatch"},
    };
    for (const auto& [body, label] : kCases) {
        const auto resp = parse_submit_order_response(body, "submit-coid-006", rules,
                                                        OrderSide::Buy, OrderType::Limit,
                                                        5'000'012, 100'000);
        EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError) << label;
    }
}

TEST(ParseSubmitOrderResponse, UnrecognizedStatusIsNetworkError) {
    const auto rules = make_btcusdt_rules();
    const auto resp = parse_submit_order_response(
        R"({"symbol":"BTCUSDT","orderId":1,"clientOrderId":"submit-coid-007",)"
        R"("transactTime":1700000000000,"price":"50000.12","origQty":"0.100000",)"
        R"("executedQty":"0.000000","cummulativeQuoteQty":"0.00000000",)"
        R"("status":"SOME_FUTURE_STATUS","side":"BUY","type":"LIMIT","timeInForce":"GTC"})",
        "submit-coid-007", rules, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000);
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError);
}

// Audit F-A-012 / L-54 (TB-1). A reply to a NEW limit order can only be NEW (nothing executed), PARTIALLY_FILLED (some, not all, of
// what was sent) or FILLED (all of it). Every other combination of status and executed quantity is a reply the caller must not act
// on as a result -- it collapses to NetworkError, i.e. "unknown result": Ambiguous, then reconcile asks the exchange. The sent quantity
// here is 0.100000 (100'000 ticks at qty scale 6). The two counterexamples of the audit report are in the table: executedQty above
// origQty with PARTIALLY_FILLED, and FILLED with nothing executed; and the status that no state-machine edge from Submitting leads
// to -- EXPIRED_IN_MATCH (self-trade prevention) first of all.
TEST(ParseSubmitOrderResponse, AReplysStatusAndExecutedQuantityMustAgreeWithEachOtherAndWithWhatWasSent) {
    const auto rules = make_btcusdt_rules();
    struct Case {
        const char* status;
        const char* executed;
        const char* quote;  // cumulative quote quantity; only read for a fill
        bool usable;
        const char* label;
    };
    const Case kCases[] = {
        // the three replies a new limit order can get
        {"NEW", "0.000000", "0.00000000", true, "NEW with nothing executed"},
        {"PARTIALLY_FILLED", "0.000001", "0.05000012", true, "the smallest partial fill"},
        {"PARTIALLY_FILLED", "0.050000", "2500.00000000", true, "half matched at once"},
        {"PARTIALLY_FILLED", "0.099999", "4999.95001200", true, "all but one tick matched"},
        {"FILLED", "0.100000", "5000.01200000", true, "all of it matched"},
        // an executed quantity the status cannot have
        {"PARTIALLY_FILLED", "0.100001", "5000.06200000", false, "PARTIALLY_FILLED above what was sent (the audit's over-position)"},
        {"FILLED", "0.100001", "5000.06200000", false, "FILLED above what was sent"},
        {"FILLED", "0.000000", "0.00000000", false, "FILLED with nothing executed (the audit's slot-release case)"},
        {"FILLED", "0.099999", "4999.95001200", false, "FILLED with less than was sent"},
        {"PARTIALLY_FILLED", "0.000000", "0.00000000", false, "PARTIALLY_FILLED with nothing executed"},
        {"PARTIALLY_FILLED", "0.100000", "5000.01200000", false, "PARTIALLY_FILLED with everything executed"},
        {"NEW", "0.000001", "0.05000012", false, "NEW with a fill"},
        {"NEW", "0.050000", "2500.00000000", false, "NEW with half executed"},
        // statuses no reply to a new order can carry, with and without a fill
        {"EXPIRED_IN_MATCH", "0.000000", "0.00000000", false, "EXPIRED_IN_MATCH: the taker order expired against the account's own order"},
        {"EXPIRED_IN_MATCH", "0.050000", "2500.00000000", false, "EXPIRED_IN_MATCH after a partial match"},
        {"EXPIRED", "0.000000", "0.00000000", false, "EXPIRED"},
        {"CANCELED", "0.000000", "0.00000000", false, "CANCELED"},
        {"CANCELED", "0.050000", "2500.00000000", false, "CANCELED after a partial match"},
        {"PENDING_CANCEL", "0.000000", "0.00000000", false, "PENDING_CANCEL"},
        {"REJECTED", "0.000000", "0.00000000", false, "REJECTED (a rejection is an HTTP error, never a 200 reply)"},
    };
    for (const Case& c : kCases) {
        const std::string body =
            std::string(R"({"symbol":"BTCUSDT","orderId":900,"clientOrderId":"submit-coid-008",)") +
            R"("transactTime":1700000000000,"price":"50000.12","origQty":"0.100000","executedQty":")" + c.executed +
            R"(","cummulativeQuoteQty":")" + c.quote + R"(","status":")" + c.status +
            R"(","side":"BUY","type":"LIMIT","timeInForce":"GTC"})";
        const auto resp = parse_submit_order_response(body, "submit-coid-008", rules, OrderSide::Buy, OrderType::Limit,
                                                        5'000'012, 100'000);
        if (c.usable) {
            EXPECT_EQ(resp.outcome, SubmitOutcome::Accepted) << c.label;
            EXPECT_EQ(resp.exchange_order_id, 900) << c.label;
        } else {
            EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError) << c.label;
            EXPECT_EQ(resp.exchange_order_id, 0) << c.label << ": nothing of an unusable reply is passed on";
            EXPECT_EQ(resp.filled_qty_ticks, 0) << c.label;
        }
    }
}

// An IOC order never rests: its reply is FILLED or EXPIRED, and every answer has to repeat the lifetime it was sent with.
TEST(ParseSubmitOrderResponse, AnIocReplyIsFilledOrExpiredAndNamesIoc) {
    const SymbolRules rules = make_btcusdt_expectation("ioc-coid").rules_snapshot_at_submit;
    struct Case {
        const char* status;
        const char* executed;
        const char* quote;
        const char* lifetime;
        OrderType sent;
        bool usable;
    };
    static constexpr Case kCases[] = {
        {"FILLED", "0.100000", "5000.01200000", "IOC", OrderType::LimitIoc, true},
        {"EXPIRED", "0.000000", "0.00000000", "IOC", OrderType::LimitIoc, true},
        {"EXPIRED", "0.050000", "2500.00000000", "IOC", OrderType::LimitIoc, true},
        {"EXPIRED_IN_MATCH", "0.000000", "0.00000000", "IOC", OrderType::LimitIoc, true},
        {"EXPIRED", "0.100000", "5000.01200000", "IOC", OrderType::LimitIoc, false},
        {"FILLED", "0.050000", "2500.00000000", "IOC", OrderType::LimitIoc, false},
        {"NEW", "0.000000", "0.00000000", "IOC", OrderType::LimitIoc, false},
        {"PARTIALLY_FILLED", "0.050000", "2500.00000000", "IOC", OrderType::LimitIoc, false},
        {"CANCELED", "0.000000", "0.00000000", "IOC", OrderType::LimitIoc, false},
        {"FILLED", "0.100000", "5000.01200000", "GTC", OrderType::LimitIoc, false},
        {"FILLED", "0.100000", "5000.01200000", "IOC", OrderType::Limit, false},
        {"EXPIRED", "0.000000", "0.00000000", "GTC", OrderType::Limit, false},
    };
    for (const Case& c : kCases) {
        const std::string label = std::string(c.status) + " " + c.executed + " " + c.lifetime;
        const std::string body =
            std::string(R"({"symbol":"BTCUSDT","orderId":900,"clientOrderId":"ioc-coid",)") +
            R"("transactTime":1700000000000,"price":"50000.12","origQty":"0.100000","executedQty":")" + c.executed +
            R"(","cummulativeQuoteQty":")" + c.quote + R"(","status":")" + c.status +
            R"(","side":"BUY","type":"LIMIT","timeInForce":")" + c.lifetime + R"("})";
        const auto resp = parse_submit_order_response(body, "ioc-coid", rules, OrderSide::Buy, c.sent, 5'000'012, 100'000);
        EXPECT_EQ(resp.outcome, c.usable ? SubmitOutcome::Accepted : SubmitOutcome::NetworkError) << label;
    }
}

TEST(ParseOrderQueryResponse, TheAnswerMustRepeatTheLifetimeTheOrderWasSentWith) {
    OrderExpectation expected = make_btcusdt_expectation("ioc-coid");
    const auto body = [](std::string_view lifetime) {
        return std::string(R"({"symbol":"BTCUSDT","orderId":900,"clientOrderId":"ioc-coid","price":"50000.12",)") +
               R"("origQty":"0.100000","executedQty":"0.000000","cummulativeQuoteQty":"0.00000000","status":"EXPIRED",)" +
               R"("side":"BUY","type":"LIMIT","timeInForce":")" + std::string(lifetime) + R"("})";
    };
    EXPECT_EQ(parse_order_query_response(body("GTC"), expected).outcome, QueryOutcome::Found);
    EXPECT_NE(parse_order_query_response(body("IOC"), expected).outcome, QueryOutcome::Found);
    expected.order_type = OrderType::LimitIoc;
    EXPECT_EQ(parse_order_query_response(body("IOC"), expected).outcome, QueryOutcome::Found);
    EXPECT_NE(parse_order_query_response(body("GTC"), expected).outcome, QueryOutcome::Found);
}

// --- build_exchange_info_target() -- L4 §5's `symbols` filter query construction ---

TEST(BuildExchangeInfoTarget, EmptyFilterReturnsUnfilteredPath) {
    std::string target;
    ASSERT_TRUE(build_exchange_info_target(std::span<const std::string_view>{}, target));
    EXPECT_EQ(target, "/api/v3/exchangeInfo");
}

TEST(BuildExchangeInfoTarget, SingleSymbolUsesShortFormNoEncoding) {
    std::string target;
    const std::string_view symbols[] = {"BTCUSDT"};
    ASSERT_TRUE(build_exchange_info_target(symbols, target));
    EXPECT_EQ(target, "/api/v3/exchangeInfo?symbol=BTCUSDT");
}

TEST(BuildExchangeInfoTarget, MultipleSymbolsArePercentEncodedExactly) {
    std::string target;
    const std::string_view symbols[] = {"BTCUSDT", "ETHUSDT"};
    ASSERT_TRUE(build_exchange_info_target(symbols, target));
    // Exact byte-for-byte target, not a "contains the encoded form" check -- a single wrong
    // hex digit or a swapped %5B/%5D would still pass a substring check but not this one.
    EXPECT_EQ(target,
              "/api/v3/exchangeInfo?symbols=%5B%22BTCUSDT%22%2C%22ETHUSDT%22%5D");
}

TEST(BuildExchangeInfoTarget, ThreeSymbolsEncodeCommasBetweenEach) {
    std::string target;
    const std::string_view symbols[] = {"BTCUSDT", "ETHUSDT", "BNBUSDT"};
    ASSERT_TRUE(build_exchange_info_target(symbols, target));
    EXPECT_EQ(target,
              "/api/v3/exchangeInfo?symbols=%5B%22BTCUSDT%22%2C%22ETHUSDT%22%2C%22BNBUSDT%22%5D");
}

TEST(BuildExchangeInfoTarget, LowercaseSymbolIsRejected) {
    std::string target;
    const std::string_view symbols[] = {"btcusdt"};
    EXPECT_FALSE(build_exchange_info_target(symbols, target));
}

TEST(BuildExchangeInfoTarget, EmptySymbolStringIsRejected) {
    std::string target;
    const std::string_view symbols[] = {""};
    EXPECT_FALSE(build_exchange_info_target(symbols, target));
}

TEST(BuildExchangeInfoTarget, OverlongSymbolIsRejected) {
    std::string target;
    const std::string_view symbols[] = {"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"};  // >= kSymbolNameLen
    EXPECT_FALSE(build_exchange_info_target(symbols, target));
}

TEST(BuildExchangeInfoTarget, SymbolWithInjectionCharactersIsRejected) {
    std::string target;
    const std::string_view symbols[] = {"BTC\"USDT"};
    EXPECT_FALSE(build_exchange_info_target(symbols, target));
}

// --- parse_exchange_info_response() -- L4 §5 schema validation + scale derivation ---

TEST(ParseExchangeInfoResponse, ValidResponseWithMultipleSymbolsAndUnknownFilterSkipped) {
    constexpr std::string_view body = R"({
        "serverTime": 1700000000000,
        "symbols": [
            {
                "symbol": "BTCUSDT",
                "status": "TRADING",
                "quoteAssetPrecision": 8,
                "filters": [
                    {"filterType": "PRICE_FILTER", "minPrice": "0.01000000",
                     "maxPrice": "1000000.00000000", "tickSize": "0.01000000"},
                    {"filterType": "LOT_SIZE", "minQty": "0.00001000",
                     "maxQty": "9000.00000000", "stepSize": "0.00001000"},
                    {"filterType": "MIN_NOTIONAL", "minNotional": "10.00000000"},
                    {"filterType": "MAX_NUM_ORDERS", "maxNumOrders": 200}
                ]
            },
            {
                "symbol": "ETHUSDT",
                "status": "BREAK",
                "quoteAssetPrecision": 8,
                "filters": [
                    {"filterType": "PRICE_FILTER", "minPrice": "0.01000000",
                     "maxPrice": "100000.00000000", "tickSize": "0.01000000"},
                    {"filterType": "LOT_SIZE", "minQty": "0.00010000",
                     "maxQty": "9000.00000000", "stepSize": "0.00010000"},
                    {"filterType": "NOTIONAL", "minNotional": "5.00000000"}
                ]
            }
        ]
    })";

    hy::ParsedExchangeInfo out{};
    ASSERT_EQ(parse_exchange_info_response(body, out), PrivateRestError::None);
    EXPECT_EQ(out.server_time_ms, 1700000000000);
    ASSERT_EQ(out.symbol_count, 2u);

    const auto& btc = out.symbols[0];
    EXPECT_EQ(std::string_view(btc.symbol), "BTCUSDT");
    EXPECT_TRUE(btc.is_trading);
    EXPECT_EQ(btc.quote_scale, 8);
    EXPECT_EQ(btc.price_scale, 2);
    EXPECT_EQ(btc.min_price_ticks, 1);
    EXPECT_EQ(btc.max_price_ticks, 100000000);
    EXPECT_EQ(btc.tick_size_ticks, 1);
    EXPECT_EQ(btc.qty_scale, 5);
    EXPECT_EQ(btc.min_qty_ticks, 1);
    EXPECT_EQ(btc.max_qty_ticks, 900000000);
    EXPECT_EQ(btc.step_size_ticks, 1);
    EXPECT_EQ(btc.min_notional_ticks, 1000000000);
    EXPECT_EQ(btc.rules_version, 0u);  // not this parser's job to assign -- SymbolRegistry's

    const auto& eth = out.symbols[1];
    EXPECT_EQ(std::string_view(eth.symbol), "ETHUSDT");
    EXPECT_FALSE(eth.is_trading);  // "BREAK", not "TRADING"
    EXPECT_EQ(eth.qty_scale, 4);
    EXPECT_EQ(eth.min_qty_ticks, 1);
    EXPECT_EQ(eth.max_qty_ticks, 90000000);
    EXPECT_EQ(eth.min_notional_ticks, 500000000);  // "NOTIONAL", not "MIN_NOTIONAL" -- same field
}

TEST(ParseExchangeInfoResponse, MissingServerTimeRejected) {
    hy::ParsedExchangeInfo out{};
    const auto err = parse_exchange_info_response(R"({"symbols":[]})", out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
}

TEST(ParseExchangeInfoResponse, MissingSymbolsArrayRejected) {
    hy::ParsedExchangeInfo out{};
    const auto err = parse_exchange_info_response(R"({"serverTime":1700000000000})", out);
    EXPECT_EQ(err, PrivateRestError::MalformedResponse);
}

TEST(ParseExchangeInfoResponse, EmptySymbolsArraySucceedsWithZeroCount) {
    hy::ParsedExchangeInfo out{};
    ASSERT_EQ(parse_exchange_info_response(R"({"serverTime":1700000000000,"symbols":[]})", out),
              PrivateRestError::None);
    EXPECT_EQ(out.symbol_count, 0u);
}

TEST(ParseExchangeInfoResponse, MissingFiltersArrayRejected) {
    constexpr std::string_view body = R"({
        "serverTime": 1700000000000,
        "symbols": [{"symbol": "BTCUSDT", "status": "TRADING", "quoteAssetPrecision": 8}]
    })";
    hy::ParsedExchangeInfo out{};
    EXPECT_EQ(parse_exchange_info_response(body, out), PrivateRestError::MalformedResponse);
}

TEST(ParseExchangeInfoResponse, OverlongSymbolNameRejectedNotTruncated) {
    const std::string body =
        R"({"serverTime":1700000000000,"symbols":[{"symbol":")" +
        std::string(30, 'A') +  // >= kSymbolNameLen
        R"(","status":"TRADING","quoteAssetPrecision":8,"filters":[]}]})";
    hy::ParsedExchangeInfo out{};
    EXPECT_EQ(parse_exchange_info_response(body, out), PrivateRestError::MalformedResponse);
}

TEST(ParseExchangeInfoResponse, MalformedPriceFilterDecimalRejectsWholeFetch) {
    constexpr std::string_view body = R"({
        "serverTime": 1700000000000,
        "symbols": [{
            "symbol": "BTCUSDT", "status": "TRADING", "quoteAssetPrecision": 8,
            "filters": [{"filterType": "PRICE_FILTER", "minPrice": "not-a-number",
                         "maxPrice": "1.0", "tickSize": "0.01"}]
        }]
    })";
    hy::ParsedExchangeInfo out{};
    EXPECT_EQ(parse_exchange_info_response(body, out), PrivateRestError::MalformedResponse);
}

TEST(ParseExchangeInfoResponse, MoreThanMaxSymbolsRejectsWholeFetchNotTruncated) {
    std::string body = R"({"serverTime":1700000000000,"symbols":[)";
    for (std::size_t i = 0; i < hy::kMaxSymbols + 1; ++i) {
        if (i > 0) body += ',';
        char sym[16];
        std::snprintf(sym, sizeof(sym), "SYM%zuUSDT", i);
        body += R"({"symbol":")";
        body += sym;
        body += R"(","status":"TRADING","quoteAssetPrecision":8,"filters":[]})";
    }
    body += "]}";

    hy::ParsedExchangeInfo out{};
    out.symbol_count = 999;  // sentinel -- must be left untouched on this failure path
    EXPECT_EQ(parse_exchange_info_response(body, out), PrivateRestError::CapacityExceeded);
    EXPECT_EQ(out.symbol_count, 999u);
}

// --- BinancePrivateRestClient::init() -- §8 trust-store check ---

// binance_tls_trust_store_populated()'s own correctness is tested deterministically here,
// independent of any particular machine's ambient default CA paths (see the diagnostic test
// below for why that ambient state cannot be asserted true/false portably).
TEST(BinanceTlsTrustStorePopulated, TrueAfterLoadingAKnownGoodCertFile) {
    boost::asio::ssl::context ctx(boost::asio::ssl::context::tlsv12_client);
    ctx.load_verify_file(fixture_path("test_leaf_cert_testnet_host.pem"));
    EXPECT_TRUE(hy::binance_tls_trust_store_populated(ctx));
}

TEST(BinanceTlsTrustStorePopulated, FalseWithNoTrustAnchorsLoadedAtAll) {
    boost::asio::ssl::context ctx(boost::asio::ssl::context::tlsv12_client);
    // Deliberately skip configure_binance_ssl_context()/set_default_verify_paths() entirely.
    EXPECT_FALSE(hy::binance_tls_trust_store_populated(ctx));
}

// AUDIT (empirically confirmed on this exact MSVC 19.51 + vcpkg OpenSSL local dev environment,
// 2026-08-29, via a throwaway diagnostic probe before writing this test): after
// set_default_verify_paths(), X509_get_default_cert_file()/_dir() resolve to
// "C:\Program Files\Common Files\SSL\cert.pem" / "...\certs" -- NEITHER of which exists on this
// machine (confirmed directly) -- so binance_tls_trust_store_populated() correctly reports
// false here. This is real production risk for a Windows-hosted deployment of this client
// without an explicitly bundled/loaded CA file -- exactly the platform gap spec §8 calls out
// ("may or may not automatically bridge to the Windows Certificate Store"), not a bug in the
// check. It cannot be asserted true/false as a portable pass/fail condition (a properly
// provisioned machine, or the GCC-14/Ubuntu production target with its usual system CA bundle,
// would legitimately see true) -- recorded here so a run has an unambiguous, actionable signal
// instead of silence either way.
TEST(BinanceTlsTrustStorePopulated, DiagnoseAmbientSystemDefaultPaths) {
    boost::asio::ssl::context ctx(boost::asio::ssl::context::tlsv12_client);
    hy::configure_binance_ssl_context(ctx);
    const bool populated = hy::binance_tls_trust_store_populated(ctx);
    std::fprintf(stderr, "[binance_tls] ambient default trust store populated: %s\n",
                 populated ? "true" : "false");
}

TEST(BinancePrivateRestClientInit, DoesNotThrowAndReturnsABool) {
    // Wiring smoke test only -- the underlying check's own true/false correctness is covered
    // deterministically above; init()'s ambient result is platform-dependent (see
    // DiagnoseAmbientSystemDefaultPaths), so this does not assert which value it returns.
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), nullptr, freeze);
    EXPECT_NO_THROW({ (void)client.init(); });
}

// --- BinancePrivateRestClient::sync_clock() -- §3, network-layer ---

TEST_F(BoundCredentialsFixture, SyncClockTlsHandshakeStageTimeout) {
    hy::test_helpers::PlainBlackholeAcceptor blackhole;
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_plain_fixtures(client);

    PrivateRestConfig cfg;
    cfg.port = std::to_string(blackhole.port());
    // No extra trust anchor / no leaf cert served -- PlainBlackholeAcceptor never
    // completes a TLS handshake at all, so this must fail at that stage regardless of trust.
    EXPECT_EQ(client.sync_clock(cfg), PrivateRestError::TlsHandshake);
}

TEST_F(BoundCredentialsFixture, SyncClockReadStageTimeoutAfterSuccessfulHandshake) {
    hy::test_helpers::TlsBlackholeAcceptor tls_blackhole(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);

    PrivateRestConfig cfg;
    cfg.port = std::to_string(tls_blackhole.port());
    // Handshake succeeds (hostname matches, CA is trusted); the fixture never sends an HTTP
    // response, so this proves the read-stage deadline actually fires rather than hanging.
    EXPECT_EQ(client.sync_clock(cfg), PrivateRestError::Read);
}

// Batch H, H2: a separate test from the one above -- SyncClockReadStageTimeoutAfterSuccessful
// Handshake is deliberately left untouched (it's the only test in this file exercising the
// true zero-config default-timeout path; changing it to a short timeout would erase that
// coverage), so custom-timeout behavior gets its own test instead.
TEST_F(BoundCredentialsFixture, SyncClockCustomShortReadTimeoutFiresFast) {
    hy::test_helpers::TlsBlackholeAcceptor tls_blackhole(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);

    PrivateRestConfig cfg;
    cfg.port = std::to_string(tls_blackhole.port());
    cfg.read_timeout_ms = 50;  // far below the 10s default -- proves the field is actually
                                // wired to the Asio deadline, not just stored and ignored

    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(client.sync_clock(cfg), PrivateRestError::Read);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::milliseconds(1000));
}

// PrivateRestConfig::effective_*_timeout_ms() -- pure in-CPU accessors, no network/timer
// involved, so the <= 0 fallback-to-default case costs nothing to test (unlike a
// end-to-end proof, which would have to actually let a real Asio timer fire).
TEST(PrivateRestConfigEffectiveTimeouts, PositiveValuesPassThroughUnchanged) {
    PrivateRestConfig cfg;
    cfg.resolve_timeout_ms = 111;
    cfg.connect_timeout_ms = 222;
    cfg.handshake_timeout_ms = 333;
    cfg.write_timeout_ms = 444;
    cfg.read_timeout_ms = 555;
    EXPECT_EQ(cfg.effective_resolve_timeout_ms(), 111);
    EXPECT_EQ(cfg.effective_connect_timeout_ms(), 222);
    EXPECT_EQ(cfg.effective_handshake_timeout_ms(), 333);
    EXPECT_EQ(cfg.effective_write_timeout_ms(), 444);
    EXPECT_EQ(cfg.effective_read_timeout_ms(), 555);
}

TEST(PrivateRestConfigEffectiveTimeouts, NonPositiveValuesFallBackToDefaults) {
    PrivateRestConfig cfg;
    cfg.resolve_timeout_ms = 0;
    cfg.connect_timeout_ms = -1;
    cfg.handshake_timeout_ms = 0;
    cfg.write_timeout_ms = -1000;
    cfg.read_timeout_ms = 0;
    EXPECT_EQ(cfg.effective_resolve_timeout_ms(), 5000);
    EXPECT_EQ(cfg.effective_connect_timeout_ms(), 5000);
    EXPECT_EQ(cfg.effective_handshake_timeout_ms(), 5000);
    EXPECT_EQ(cfg.effective_write_timeout_ms(), 5000);
    EXPECT_EQ(cfg.effective_read_timeout_ms(), 10000);  // read's own default differs from the rest
}

TEST_F(BoundCredentialsFixture, SyncClockRealSuccessPathPublishesOffset) {
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);

    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    EXPECT_EQ(client.sync_clock(cfg), PrivateRestError::None);

    const ClockOffsetSnapshot snap = client.clock_publisher().load();
    EXPECT_NE(snap.seq, 0u);  // published at least once
    EXPECT_TRUE(is_snapshot_fresh(snap, fetch_clock_pair()));

    const auto reqs = server.requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].target, "/api/v3/time");
    EXPECT_TRUE(reqs[0].api_key_header.empty());  // §3 is unauthenticated -- no signing header
}

// --- BinancePrivateRestClient::fetch_account() -- §4, network-layer ---

TEST_F(BoundCredentialsFixture, FetchAccountFailsClosedWithoutPriorClockSync) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    AccountSnapshot out = sentinel_snapshot(2);
    // No sync_clock() call at all -- clock_publisher() has never published anything (seq==0),
    // so is_snapshot_fresh() must reject it and fetch_account() must never attempt to sign or
    // send anything.
    EXPECT_EQ(client.fetch_account(out), PrivateRestError::ClockNotFresh);
    expect_sentinel_untouched(out, 2);
}

TEST_F(BoundCredentialsFixture, FetchAccountRealSuccessPathSignsAndParses) {
    // First, a real sync_clock() round trip so the clock is fresh (matches how a real caller
    // would sequence these two calls -- fetch_account() itself never falls back to
    // uncalibrated local time on a stale clock).
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor account_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1.5","locked":"0.5"}]})");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(account_server.port());

    AccountSnapshot out{};
    ASSERT_EQ(client.fetch_account(out, fetch_cfg), PrivateRestError::None);
    EXPECT_TRUE(out.can_trade());
    ASSERT_EQ(out.asset_count(), 1u);
    EXPECT_EQ(out.find("BTC")->free_ticks(), 150'000'000);
    EXPECT_GT(out.timestamp_ms(), 0);

    const auto reqs = account_server.requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].target.substr(0, 16), "/api/v3/account?");
    EXPECT_EQ(reqs[0].api_key_header, kSyntheticApiKey);
    // §2.1's fixed construction: timestamp then signature, always appended last.
    EXPECT_NE(reqs[0].target.find("&timestamp="), std::string::npos);
    EXPECT_NE(reqs[0].target.find("&signature="), std::string::npos);
}

TEST_F(BoundCredentialsFixture, FetchAccountWithUidReturnsTheExchangesUid) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor account_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, kUidBody);
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(account_server.port());

    AccountSnapshot out{};
    std::uint64_t uid = 0;
    ASSERT_EQ(client.fetch_account(out, uid, fetch_cfg), PrivateRestError::None);
    EXPECT_EQ(uid, 354'937'868U);
    ASSERT_NE(out.find("BTC"), nullptr);
    EXPECT_GT(out.timestamp_ms(), 0);
    const auto reqs = account_server.requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].target.substr(0, 16), "/api/v3/account?") << "the same request as the overload without a uid";
    EXPECT_NE(reqs[0].target.find("&signature="), std::string::npos);
}

TEST_F(BoundCredentialsFixture, FetchAccountWithUidRefusesAnAnswerWithoutOneAndMovesNothing) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor account_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1.5","locked":"0.5"}]})");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(account_server.port());

    AccountSnapshot out = sentinel_snapshot(3);
    std::uint64_t uid = 4242;
    EXPECT_EQ(client.fetch_account(out, uid, fetch_cfg), PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 3);
    EXPECT_EQ(uid, 4242U);
    // ... while the overload that does not ask for a uid takes the very same answer.
    AccountSnapshot plain{};
    ASSERT_EQ(client.fetch_account(plain, fetch_cfg), PrivateRestError::None);
    ASSERT_NE(plain.find("BTC"), nullptr);
}

TEST_F(BoundCredentialsFixture, FetchAccountWithUidFailsClosedWithoutPriorClockSync) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    AccountSnapshot out = sentinel_snapshot(2);
    std::uint64_t uid = 4242;
    EXPECT_EQ(client.fetch_account(out, uid), PrivateRestError::ClockNotFresh);
    expect_sentinel_untouched(out, 2);
    EXPECT_EQ(uid, 4242U);
}

TEST_F(BoundCredentialsFixture, FetchAccountHttpErrorStatusRejected) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor error_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 401, R"({"code":-2015,"msg":"denied"})");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(error_server.port());

    AccountSnapshot out = sentinel_snapshot(9);
    EXPECT_EQ(client.fetch_account(out, fetch_cfg), PrivateRestError::HttpStatus);
    expect_sentinel_untouched(out, 9);
}

// --- BinancePrivateRestClient::set_account_scope() / fetch_account() with a declared asset scope (the first joint run, 2026-11-06) ---

TEST_F(BoundCredentialsFixture, AnEmptyAccountScopeIsRefusedAndTheClientKeepsWhatItHad) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    EXPECT_FALSE(client.account_scope().active()) << "a client starts with no scope: the original all-or-fail contract";
    EXPECT_EQ(client.last_account_report().entries, 0u);
    EXPECT_FALSE(client.set_account_scope(AccountAssetScope{}));
    EXPECT_FALSE(client.account_scope().active());
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    EXPECT_EQ(client.account_scope().size(), 2u);
    EXPECT_TRUE(client.account_scope().contains("USDT"));
    EXPECT_FALSE(client.set_account_scope(AccountAssetScope{})) << "an empty scope never replaces a declared one";
    EXPECT_EQ(client.account_scope().size(), 2u);
    ASSERT_TRUE(client.set_account_scope(scope_of({"ETH"}))) << "a later declaration replaces it";
    EXPECT_EQ(client.account_scope().size(), 1u);
    EXPECT_FALSE(client.account_scope().contains("BTC"));
}

TEST_F(BoundCredentialsFixture, FetchAccountReadsTheTestnetShapedAnswerOnlyOnceAScopeIsDeclared) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor account_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, testnet_shaped_account_body(kTestnetShapedFiller));
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(account_server.port());

    // 1. no scope declared: the original contract refuses the answer whole, and nothing moves (not even the report)
    AccountSnapshot out = sentinel_snapshot(3);
    std::uint64_t uid = 4242;
    EXPECT_EQ(client.fetch_account(out, uid, fetch_cfg), PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(out, 3);
    EXPECT_EQ(uid, 4242U);
    EXPECT_EQ(client.last_account_report().entries, 0u);

    // 2. the scope declared: the same answer is read, the uid comes back, the rest of the account is counted
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    ASSERT_EQ(client.fetch_account(out, uid, fetch_cfg), PrivateRestError::None);
    EXPECT_EQ(uid, kTestnetShapedUid);
    ASSERT_EQ(out.asset_count(), 2u);
    EXPECT_EQ(out.find("BTC")->free_ticks(), 150'000'000);
    EXPECT_EQ(out.find("USDT")->free_ticks(), 1'000'012'345'678LL);
    EXPECT_GT(out.timestamp_ms(), 0);
    const AccountParseReport first = client.last_account_report();
    EXPECT_EQ(first.entries, 517u);
    EXPECT_EQ(first.represented, 2u);
    EXPECT_EQ(first.out_of_scope, 515u);
    EXPECT_TRUE(first.scoped);

    // the overload without a uid (the account refresher's) reads the same answer with the same scope
    AccountSnapshot refreshed{};
    ASSERT_EQ(client.fetch_account(refreshed, fetch_cfg), PrivateRestError::None);
    EXPECT_EQ(refreshed.asset_count(), 2u);

    // the request is the same one either way: the scope only decides what is KEPT of the answer
    const auto reqs = account_server.requests();
    ASSERT_EQ(reqs.size(), 3u);
    for (const auto& r : reqs) EXPECT_EQ(r.target.substr(0, 16), "/api/v3/account?");
    EXPECT_EQ(reqs[0].target.find("omitZeroBalances"), std::string::npos);
}

TEST_F(BoundCredentialsFixture, AFailedFetchLeavesTheLastAccountReportAlone) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "ZZZ"})));  // ZZZ is declared and holds nothing; ETH is not declared

    hy::test_helpers::TlsResponseAcceptor good_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1.5","locked":"0"},{"asset":"ETH","free":"2","locked":"0"},{"asset":"ZZZ","free":"0","locked":"0"}]})");
    PrivateRestConfig good_cfg;
    good_cfg.port = std::to_string(good_server.port());
    AccountSnapshot out{};
    ASSERT_EQ(client.fetch_account(out, good_cfg), PrivateRestError::None);
    const AccountParseReport before = client.last_account_report();
    EXPECT_EQ(before.entries, 3u);
    EXPECT_EQ(before.represented, 1u);
    EXPECT_EQ(before.zero_balances, 1u);
    EXPECT_EQ(before.out_of_scope, 1u);

    // an HTTP error, then an answer whose shape is wrong: neither is a read, neither moves the report
    hy::test_helpers::TlsResponseAcceptor denied_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 401, R"({"code":-2015,"msg":"denied"})");
    PrivateRestConfig denied_cfg;
    denied_cfg.port = std::to_string(denied_server.port());
    AccountSnapshot kept = sentinel_snapshot(2);
    EXPECT_EQ(client.fetch_account(kept, denied_cfg), PrivateRestError::HttpStatus);
    expect_sentinel_untouched(kept, 2);

    hy::test_helpers::TlsResponseAcceptor odd_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, R"({"canTrade":true,"balances":[7]})");
    PrivateRestConfig odd_cfg;
    odd_cfg.port = std::to_string(odd_server.port());
    EXPECT_EQ(client.fetch_account(kept, odd_cfg), PrivateRestError::MalformedResponse);
    expect_sentinel_untouched(kept, 2);

    const AccountParseReport after = client.last_account_report();
    EXPECT_EQ(after.entries, before.entries);
    EXPECT_EQ(after.represented, before.represented);
    EXPECT_EQ(after.zero_balances, before.zero_balances);
    EXPECT_EQ(after.out_of_scope, before.out_of_scope);
    EXPECT_EQ(after.scoped, before.scoped);
}

// --- BinancePrivateRestClient::query_order() -- L4 §6, network-layer ---

TEST_F(BoundCredentialsFixture, QueryOrderFailsClosedWithoutPriorClockSync) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    const auto expected = make_btcusdt_expectation("coid-no-clock");
    // No sync_clock() call -- must never attempt to sign or send anything, and (R-10) that
    // must be visible to the reconcile loop as NotSent, not as a counted inconclusive query.
    EXPECT_EQ(client.query_order(expected).outcome, QueryOutcome::NotSent);
}

TEST_F(BoundCredentialsFixture, QueryOrderRealSuccessPathSignsAndParses) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    const auto expected = make_btcusdt_expectation("coid-success-001");
    hy::test_helpers::TlsResponseAcceptor order_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        R"({"symbol":"BTCUSDT","orderId":777,"clientOrderId":"coid-success-001",)"
        R"("price":"50000.12","origQty":"0.100000","executedQty":"0.050000",)"
        R"("cummulativeQuoteQty":"2500.00000000","status":"PARTIALLY_FILLED",)"
        R"("side":"BUY","type":"LIMIT","timeInForce":"GTC"})");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(order_server.port());

    const auto result = client.query_order(expected, fetch_cfg);
    ASSERT_EQ(result.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.confirmed_state, OrderState::PartialFill);
    EXPECT_EQ(result.exchange_order_id, 777);
    EXPECT_EQ(result.filled_qty_ticks, 50'000);
    EXPECT_EQ(result.avg_fill_price_ticks, 5'000'000);

    const auto reqs = order_server.requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].target.substr(0, 14), "/api/v3/order?");
    EXPECT_EQ(reqs[0].api_key_header, kSyntheticApiKey);
    // §2.1 alphabetical order: origClientOrderId, recvWindow, symbol, then timestamp/signature
    // always appended last.
    const auto& target = reqs[0].target;
    const auto pos_coid = target.find("origClientOrderId=");
    const auto pos_recv = target.find("&recvWindow=");
    const auto pos_symbol = target.find("&symbol=");
    const auto pos_ts = target.find("&timestamp=");
    const auto pos_sig = target.find("&signature=");
    ASSERT_NE(pos_coid, std::string::npos);
    ASSERT_NE(pos_recv, std::string::npos);
    ASSERT_NE(pos_symbol, std::string::npos);
    ASSERT_NE(pos_ts, std::string::npos);
    ASSERT_NE(pos_sig, std::string::npos);
    EXPECT_LT(pos_coid, pos_recv);
    EXPECT_LT(pos_recv, pos_symbol);
    EXPECT_LT(pos_symbol, pos_ts);
    EXPECT_LT(pos_ts, pos_sig);
}

// --- Single-order cancel path: task 1A.7 C1 ---

TEST_F(BoundCredentialsFixture, CancelTestnetSpotOrderUsesEmergencyDeleteWithBothIdentities) {
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);

    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
        make_spot_cancel_response("0.000000", "0.00000000"));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    const auto result = client.cancel_testnet_spot_order(expected, cancel, cfg);
    ASSERT_EQ(result.error, PrivateRestError::None);
    ASSERT_EQ(result.observation.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.observation.confirmed_state, OrderState::Cancelled);
    const auto requests = server.requests();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].method, "DELETE");
    EXPECT_EQ(requests[0].api_key_header, kSyntheticApiKey);
    EXPECT_EQ(requests[0].target.substr(0, 14), "/api/v3/order?");
    const auto& target = requests[0].target;
    const auto p_order = target.find("orderId=12345");
    const auto p_original = target.find("origClientOrderId=spot-cancel-original");
    const auto p_alias = target.find("newClientOrderId=spot-cancel-alias");
    const auto p_window = target.find("recvWindow=");
    const auto p_timestamp = target.find("timestamp=");
    const auto p_signature = target.find("signature=");
    ASSERT_NE(p_order, std::string::npos);
    ASSERT_NE(p_original, std::string::npos);
    ASSERT_NE(p_alias, std::string::npos);
    ASSERT_NE(p_window, std::string::npos);
    ASSERT_NE(p_timestamp, std::string::npos);
    ASSERT_NE(p_signature, std::string::npos);
    EXPECT_LT(p_alias, p_order);
    EXPECT_LT(p_order, p_original);
    EXPECT_LT(p_original, p_window);
    EXPECT_LT(p_window, p_timestamp);
    EXPECT_LT(p_timestamp, p_signature);
}

TEST_F(BoundCredentialsFixture, CancelTestnetSpotOrderPreservesInconclusiveAfterHttpFailure) {
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 504,
        R"({"code":-1007,"msg":"Timeout waiting for response from backend server."})");
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    const auto result = client.cancel_testnet_spot_order(expected, cancel, cfg);
    EXPECT_EQ(result.error, PrivateRestError::HttpStatus);
    EXPECT_EQ(result.observation.outcome, QueryOutcome::Inconclusive);
    EXPECT_EQ(server.requests().size(), 1u);
}

TEST_F(BoundCredentialsFixture, QuerySpotCancelOrderUsesNumericIdAndValidatesCanceledIdentity) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
        make_spot_cancel_response("0.050000", "2500.00600000"));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    auto recovered = expected;
    recovered.pending_cancel.alias = cancel.cancel_client_order_id;
    recovered.cancel_exchange_order_id = cancel.exchange_order_id;
    const auto result = client.query_order(recovered, cfg);
    ASSERT_EQ(result.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.confirmed_state, OrderState::Cancelled);
    EXPECT_EQ(result.exchange_order_id, kSpotCancelExchangeOrderId);
    EXPECT_EQ(result.filled_qty_ticks, 50'000);
    const auto requests = server.requests();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].method, "GET");
    EXPECT_NE(requests[0].target.find("orderId=12345"), std::string::npos);
    EXPECT_NE(requests[0].target.find("symbol=BTCUSDT"), std::string::npos);
    EXPECT_EQ(requests[0].target.find("origClientOrderId="), std::string::npos);
}

TEST_F(BoundCredentialsFixture, CancelTestnetSpotOrderRequiresTrackerAndSendsNothingWithoutOne) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);

    const auto result = client.cancel_testnet_spot_order(
        make_btcusdt_expectation(kSpotCancelOriginalClientId), make_spot_cancel_identity(), PrivateRestConfig{});
    EXPECT_EQ(result.error, PrivateRestError::InvalidConfig);
    EXPECT_EQ(result.observation.outcome, QueryOutcome::NotSent);
}

TEST_F(BoundCredentialsFixture, QuerySpotCancelOrderRejectsWrongOrderIdListAndWorkingAlias) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();
    const std::pair<std::string_view, std::string> invalid_bodies[] = {
        {"wrong exchange order id", replace_once(make_spot_cancel_response(), "\"orderId\":12345", "\"orderId\":12346")},
        {"wrong order list id", replace_once(make_spot_cancel_response(), "\"orderListId\":-1", "\"orderListId\":12")},
        {"working order with cancel alias",
         replace_once(make_spot_cancel_response(), "\"status\":\"CANCELED\"", "\"status\":\"NEW\"")},
    };

    for (const auto& [label, body] : invalid_bodies) {
        hy::test_helpers::TlsResponseAcceptor server(
            fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200, body);
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
        use_fixtures(client);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());

        const auto result = client.query_spot_cancel_order(expected, cancel, cfg);
        EXPECT_EQ(result.outcome, QueryOutcome::Inconclusive) << label;
        EXPECT_EQ(server.requests().size(), 1u) << label;
    }
}

TEST_F(BoundCredentialsFixture, QuerySpotCancelOrderRecognizesOriginalClientIdStillNew) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();
    const auto body = make_spot_cancel_response("0.000000", "0.00000000", "NEW", "BTCUSDT",
                                                kSpotCancelExchangeOrderId, kSpotCancelOriginalClientId,
                                                kSpotCancelOriginalClientId);
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200, body);
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    const auto result = client.query_spot_cancel_order(expected, cancel, cfg);
    ASSERT_EQ(result.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.confirmed_state, OrderState::Accepted);
    EXPECT_EQ(result.exchange_order_id, kSpotCancelExchangeOrderId);
}

TEST_F(BoundCredentialsFixture, CancelTestnetSpotOrderConsumesOnlyEmergencyBudget) {
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(10, 0, 10, 0, 10, 0));  // one request in the 10% Emergency lane
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const auto cancel = make_spot_cancel_identity();

    hy::test_helpers::TlsResponseAcceptor first_server(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
        make_spot_cancel_response());
    PrivateRestConfig first_cfg;
    first_cfg.port = std::to_string(first_server.port());
    ASSERT_EQ(client.cancel_testnet_spot_order(expected, cancel, first_cfg).error, PrivateRestError::None);
    ASSERT_EQ(first_server.requests().size(), 1u);

    hy::test_helpers::TlsResponseAcceptor second_server(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
        make_spot_cancel_response());
    PrivateRestConfig second_cfg;
    second_cfg.port = std::to_string(second_server.port());
    const auto second = client.cancel_testnet_spot_order(expected, cancel, second_cfg);
    EXPECT_EQ(second.error, PrivateRestError::RateLimitExhausted);
    EXPECT_EQ(second.observation.outcome, QueryOutcome::NotSent);
    EXPECT_TRUE(second_server.requests().empty());
    EXPECT_TRUE(limiter.can_send_order(hy::RateLimitLane::Reconciliation, 1));
}

TEST_F(BoundCredentialsFixture, CancelTestnetSpotOrderRefusesWithoutEmergencyBudget) {
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(0, 0, 0, 0, 0, 0));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    const auto result = client.cancel_testnet_spot_order(
        make_btcusdt_expectation(kSpotCancelOriginalClientId), make_spot_cancel_identity(), PrivateRestConfig{});
    EXPECT_EQ(result.error, PrivateRestError::RateLimitExhausted);
    EXPECT_EQ(result.observation.outcome, QueryOutcome::NotSent);
}

namespace {

constexpr std::uint64_t kDurableCancelAccountUid = 7'654'321;

AuditRecord make_durable_cancel_intent() {
    AuditRecord record{};
    record.timestamp_ms = 1000;
    record.event_type = AuditEventType::OrderIntentCreated;
    record.mode = ExecutionMode::Live;
    record.symbol_id = 1;
    record.set_client_order_id(kSpotCancelOriginalClientId);
    record.price_ticks = 5'000'012;
    record.qty_ticks = 100'000;
    record.resulting_state = OrderState::Intent;
    record.side = OrderSide::Buy;
    return record;
}

std::string durable_cancel_account_body() {
    return std::string(R"({"uid":)") + std::to_string(kDurableCancelAccountUid) +
           R"(,"canTrade":true,"balances":[{"asset":"BTC","free":"1.000000","locked":"0"},{"asset":"USDT","free":"10000.00000000","locked":"0"}]})";
}

class DurableCancelFixture : public BoundCredentialsFixture {
protected:
    std::string audit_path_;
    std::unique_ptr<KeyRing> key_ring_;

    void SetUp() override {
        BoundCredentialsFixture::SetUp();
        audit_path_ = tmp_path_ + ".cancel-audit";
        remove_audit_files();

        std::array<std::byte, kKekSize> kek{};
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x20 + i);
        key_ring_ = std::make_unique<KeyRing>(kek);

        std::array<std::byte, kKeyBlockSize> key{};
        for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(0x41 + i);
        WrappedKeyRecord wrapped{};
        ASSERT_EQ(key_ring_->add_key(1, key, wrapped), KeyRingAddStatus::Ok);
    }

    void TearDown() override {
        key_ring_.reset();
        remove_audit_files();
        BoundCredentialsFixture::TearDown();
    }

    void remove_audit_files() {
        const std::string paths[] = {
            audit_path_,
            audit_path_ + ".lock",
            audit_path_ + ".tip",
            audit_path_ + ".tip.tmp",
            audit_path_ + ".keyrotations",
            audit_path_ + ".keyrotations.lock",
            audit_path_ + ".keyrotations.tip",
            audit_path_ + ".keyrotations.tip.tmp",
            audit_path_ + ".storeid",
            audit_path_ + ".storeid.lock",
            audit_path_ + ".storeid.tip",
            audit_path_ + ".storeid.tip.tmp",
            audit_path_ + ".binding.lock",
            audit_path_ + ".binding.tip",
            audit_path_ + ".binding.tip.tmp",
        };
        for (const auto& path : paths) std::remove(path.c_str());
    }

    void seed_working_order(std::uint64_t max_order_frames = kMaxDurableLogBytes / kOrderEventFrameSize) {
        DurableAuditSink sink(audit_path_, *key_ring_, 1, kMaxIntentOrphans, AuditSinkOpenMode::Trading,
                              NeverSentWrites::Disabled, max_order_frames);
        ASSERT_TRUE(sink.is_open());
        ASSERT_EQ(ensure_store_binding(sink, audit_path_, *key_ring_, StoreEnvironment::Testnet,
                                       kDurableCancelAccountUid, 1000), EnsureBindingStatus::BoundNew);

        auto record = make_durable_cancel_intent();
        ASSERT_TRUE(sink.append_durable(record, 1000).acked());
        record.timestamp_ms = 1001;
        record.event_type = AuditEventType::OrderSubmitPrepared;
        record.resulting_state = OrderState::Submitting;
        ASSERT_TRUE(sink.append_durable(record, 1001).acked());
        record.timestamp_ms = 1002;
        record.event_type = AuditEventType::OrderAccepted;
        record.resulting_state = OrderState::Accepted;
        record.exchange_order_id = kSpotCancelExchangeOrderId;
        ASSERT_TRUE(sink.append_durable(record, 1002).acked());
    }

    static std::string working_order_body() {
        return make_spot_cancel_response("0.000000", "0.00000000", "NEW", "BTCUSDT",
                                         kSpotCancelExchangeOrderId, kSpotCancelOriginalClientId,
                                         kSpotCancelOriginalClientId);
    }

    using Server = hy::test_helpers::TlsRoutingAcceptor;

    auto make_server(int delete_status, Server::BeforeHandshakeHandler before_handshake = {}) const {
        return std::make_unique<Server>(
            fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"),
            [delete_status](const auto& request) {
                if (request.method == "GET" && request.target.starts_with("/api/v3/account?")) {
                    return Server::Reply::answer(200, durable_cancel_account_body());
                }
                if (request.target.starts_with("/api/v3/order?")) {
                    if (request.method == "GET") return Server::Reply::answer(200, working_order_body());
                    if (request.method == "DELETE") {
                        return Server::Reply::answer(delete_status, delete_status == 200 ? make_spot_cancel_response() : "{}");
                    }
                }
                return Server::Reply::answer(404, "{}");
            }, std::move(before_handshake));
    }
};

struct OwnerCancelSigningFixture {
    EVP_PKEY* key{nullptr};
    std::vector<unsigned char> public_der;

    OwnerCancelSigningFixture() {
        key = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1");
        EXPECT_NE(key, nullptr);
        if (!key) return;
        unsigned char* encoded = nullptr;
        const int size = i2d_PUBKEY(key, &encoded);
        EXPECT_GT(size, 0);
        if (size <= 0 || !encoded) return;
        public_der.assign(encoded, encoded + size);
        OPENSSL_free(encoded);
    }

    ~OwnerCancelSigningFixture() {
        EVP_PKEY_free(key);
    }

    std::vector<unsigned char> sign(std::span<const std::byte> payload) const {
        EVP_MD_CTX* context = EVP_MD_CTX_new();
        EXPECT_NE(context, nullptr);
        EXPECT_EQ(EVP_DigestSignInit(context, nullptr, EVP_sha256(), nullptr, key), 1);
        std::size_t size = 0;
        EXPECT_EQ(EVP_DigestSign(context, nullptr, &size,
                                 reinterpret_cast<const unsigned char*>(payload.data()), payload.size()), 1);
        std::vector<unsigned char> signature(size);
        EXPECT_EQ(EVP_DigestSign(context, signature.data(), &size,
                                 reinterpret_cast<const unsigned char*>(payload.data()), payload.size()), 1);
        signature.resize(size);
        EVP_MD_CTX_free(context);
        return signature;
    }
};

std::unique_ptr<hy::OwnerCancelAuthority> install_owner_cancel_grant(
    DurableAuditSink& sink, OwnerCancelSigningFixture& signer, std::uint64_t key_id,
    std::int64_t deadline_ms, const ClockOffsetPublisher& clock, std::uint64_t serial = 1) {
    const auto binding = sink.read_binding();
    EXPECT_EQ(binding.status, StoreBindingStatus::Bound);
    auto authority = hy::OwnerCancelAuthority::create(
        binding.binding, sink.store_uuid_lo(), sink.store_uuid_hi(), key_id,
        std::span<const unsigned char>(signer.public_der.data(), signer.public_der.size()), 120'000);
    EXPECT_NE(authority, nullptr);
    if (!authority) return {};

    const auto payload = authority->signing_payload("BTCUSDT", serial, deadline_ms);
    EXPECT_TRUE(payload.has_value());
    if (!payload) return {};
    const auto signature = signer.sign(*payload);
    EXPECT_EQ(authority->install(*payload, signature, clock, fetch_clock_pair()),
              OwnerCancelInstallResult::Installed);
    return authority;
}

}  // namespace

TEST_F(DurableCancelFixture, NotSentClosureRestoresWorkingCheckpointAndAllowsRestartRetry) {
    seed_working_order();

    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    ASSERT_TRUE(limiter.try_reserve_weight_only_explicit(hy::RateLimitLane::Emergency, 100));
    EXPECT_FALSE(limiter.can_send_order(hy::RateLimitLane::Emergency, 1));
    EXPECT_TRUE(limiter.can_send_order(hy::RateLimitLane::Reconciliation, 1));

    const auto server = make_server(200);

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        const auto result = client.cancel_recovered_testnet_order(
            sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), 2000, cfg);
        ASSERT_TRUE(result.prepared.acked());
        EXPECT_TRUE(result.not_sent.acked());
        EXPECT_FALSE(result.terminal.acked());
        EXPECT_EQ(result.exchange.error, PrivateRestError::RateLimitExhausted);
        EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::NotSent);
        const auto checkpoints = sink.recovered_checkpoints();
        ASSERT_EQ(checkpoints.size(), 1u);
        EXPECT_EQ(checkpoints[0].resulting_state, OrderState::Accepted);
        EXPECT_FALSE(checkpoints[0].pending_cancel.present());
    }

    {
        DurableAuditSink restarted(audit_path_, *key_ring_, 1);
        ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
        const auto checkpoints = restarted.recovered_checkpoints();
        ASSERT_EQ(checkpoints.size(), 1u);
        EXPECT_EQ(checkpoints[0].resulting_state, OrderState::Accepted);
        EXPECT_FALSE(checkpoints[0].pending_cancel.present());
    }
    EXPECT_EQ(server->request_count(), 2u) << "account and working-order reads only; no DELETE crossed the transport";

    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    {
        DurableAuditSink retry(audit_path_, *key_ring_, 1);
        ASSERT_EQ(retry.recovery_status(), RecoveryScanStatus::Recovered);
        const auto result = client.cancel_recovered_testnet_order(
            retry, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), 3000, cfg);
        ASSERT_TRUE(result.prepared.acked());
        EXPECT_TRUE(result.terminal.acked());
        EXPECT_FALSE(result.not_sent.acked());
        EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::Found);
        EXPECT_EQ(result.exchange.observation.confirmed_state, OrderState::Cancelled);
    }
    EXPECT_EQ(server->request_count(), 5u) << "a restart may prepare a separate cancel retry";
}

TEST_F(DurableCancelFixture, InconclusiveDeletePersistsPreparationAndRerunSendsNoDelete) {
    seed_working_order();

    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_server(504);

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        const auto result = client.cancel_recovered_testnet_order(
            sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), 2000, cfg);
        ASSERT_TRUE(result.prepared.acked());
        EXPECT_FALSE(result.not_sent.acked());
        EXPECT_FALSE(result.terminal.acked());
        EXPECT_EQ(result.exchange.error, PrivateRestError::HttpStatus);
        EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::Inconclusive);
        const auto checkpoints = sink.recovered_checkpoints();
        ASSERT_EQ(checkpoints.size(), 1u);
        EXPECT_EQ(checkpoints[0].resulting_state, OrderState::CancelRequested);
        EXPECT_TRUE(checkpoints[0].pending_cancel.present());
    }

    {
        DurableAuditSink restarted(audit_path_, *key_ring_, 1);
        ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
        const auto checkpoints = restarted.recovered_checkpoints();
        ASSERT_EQ(checkpoints.size(), 1u);
        EXPECT_EQ(checkpoints[0].resulting_state, OrderState::CancelRequested);
        EXPECT_TRUE(checkpoints[0].pending_cancel.present());

        const auto retry = client.cancel_recovered_testnet_order(
            restarted, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), 3000, cfg);
        EXPECT_FALSE(retry.prepared.acked());
        EXPECT_FALSE(retry.not_sent.acked());
        EXPECT_FALSE(retry.terminal.acked());
        EXPECT_EQ(retry.exchange.error, PrivateRestError::InvalidConfig);
    }
    EXPECT_EQ(server->request_count(), 3u) << "rerunning a prepared cancel does not send another DELETE";
}

TEST_F(DurableCancelFixture, NotSentClosureWriteFailureKeepsPreparedCancelAcrossRestart) {
    seed_working_order(4);

    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    ASSERT_TRUE(limiter.try_reserve_weight_only_explicit(hy::RateLimitLane::Emergency, 100));

    const auto server = make_server(200);

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1, kMaxIntentOrphans, AuditSinkOpenMode::Trading,
                              NeverSentWrites::Disabled, 4);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        const auto result = client.cancel_recovered_testnet_order(
            sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), 2000, cfg);
        ASSERT_TRUE(result.prepared.acked());
        EXPECT_FALSE(result.not_sent.acked()) << "the bounded log refused the v6 closure";
        EXPECT_FALSE(result.terminal.acked());
        EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::NotSent);
        const auto checkpoints = sink.recovered_checkpoints();
        ASSERT_EQ(checkpoints.size(), 1u);
        EXPECT_EQ(checkpoints[0].resulting_state, OrderState::CancelRequested);
        EXPECT_TRUE(checkpoints[0].pending_cancel.present());
    }

    {
        DurableAuditSink restarted(audit_path_, *key_ring_, 1, kMaxIntentOrphans, AuditSinkOpenMode::Trading,
                                   NeverSentWrites::Disabled, 4);
        ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
        const auto checkpoints = restarted.recovered_checkpoints();
        ASSERT_EQ(checkpoints.size(), 1u);
        EXPECT_EQ(checkpoints[0].resulting_state, OrderState::CancelRequested);
        EXPECT_TRUE(checkpoints[0].pending_cancel.present());
    }
    EXPECT_EQ(server->request_count(), 2u) << "the proven pre-write refusal sent no DELETE";
}

TEST_F(DurableCancelFixture, OwnerAuthorizedRecoveredCancelPersistsBeforeOneDelete) {
    seed_working_order();
    OwnerCancelSigningFixture signer;
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_server(200);

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    DurableAuditSink sink(audit_path_, *key_ring_, 1);
    ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
    const auto now_ms = fetch_clock_pair().system_ms();
    const auto authority = install_owner_cancel_grant(sink, signer, 41, now_ms + 60'000, client.clock_publisher());
    ASSERT_NE(authority, nullptr);

    AutomaticCancelRequest request{};
    request.handle = InFlightHandle{0, 1};
    request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
    request.exchange_order_id = kSpotCancelExchangeOrderId;
    request.symbol_id = sink.recovered_checkpoints().front().symbol_id;
    request.approval_serial = 1;
    request.subject = authority->subject();
    std::memcpy(request.symbol, "BTCUSDT", 7);

    KillSwitch kill;
    kill.trigger();
    request.kill_revision = kill.revision();
    request.approval_not_after_ms = now_ms + 60'000;
    const auto result = client.cancel_authorized_recovered_order(
        sink, request, *authority, kill, make_spot_cancel_identity().cancel_client_order_id,
        make_btcusdt_rules(), now_ms, cfg);
    EXPECT_TRUE(result.prepared.acked());
    EXPECT_TRUE(result.terminal.acked());
    EXPECT_FALSE(result.not_sent.acked());
    EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.exchange.observation.confirmed_state, OrderState::Cancelled);
    const auto requests = server->requests();
    ASSERT_EQ(requests.size(), 3u);
    EXPECT_EQ(requests[0].method, "GET");
    EXPECT_EQ(requests[1].method, "GET");
    EXPECT_EQ(requests[2].method, "DELETE");
}

TEST_F(DurableCancelFixture, OwnerAuthorizedRecoveredCancelRejectsIdentityBeforeNetwork) {
    seed_working_order();
    OwnerCancelSigningFixture signer;
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_server(200);

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    DurableAuditSink sink(audit_path_, *key_ring_, 1);
    ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
    const auto now_ms = fetch_clock_pair().system_ms();
    const auto authority = install_owner_cancel_grant(sink, signer, 41, now_ms + 60'000, client.clock_publisher());
    ASSERT_NE(authority, nullptr);

    AutomaticCancelRequest request{};
    request.handle = InFlightHandle{0, 1};
    request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
    request.exchange_order_id = kSpotCancelExchangeOrderId + 1;
    request.symbol_id = sink.recovered_checkpoints().front().symbol_id;
    request.approval_serial = 1;
    request.subject = authority->subject();
    std::memcpy(request.symbol, "BTCUSDT", 7);

    KillSwitch kill;
    kill.trigger();
    request.kill_revision = kill.revision();
    request.approval_not_after_ms = now_ms + 60'000;
    const auto result = client.cancel_authorized_recovered_order(
        sink, request, *authority, kill, make_spot_cancel_identity().cancel_client_order_id,
        make_btcusdt_rules(), now_ms, cfg);
    EXPECT_FALSE(result.prepared.acked());
    EXPECT_FALSE(result.terminal.acked());
    EXPECT_EQ(result.exchange.error, PrivateRestError::InvalidConfig);
    EXPECT_EQ(server->request_count(), 0u);
}

TEST_F(DurableCancelFixture, OwnerRevocationStopsRecoveredCancelBeforeNetwork) {
    seed_working_order();
    OwnerCancelSigningFixture signer;
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_server(200);

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    DurableAuditSink sink(audit_path_, *key_ring_, 1);
    ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
    const auto now_ms = fetch_clock_pair().system_ms();
    const auto authority = install_owner_cancel_grant(sink, signer, 41, now_ms + 60'000, client.clock_publisher());
    ASSERT_NE(authority, nullptr);
    authority->revoke(1);

    AutomaticCancelRequest request{};
    request.handle = InFlightHandle{0, 1};
    request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
    request.exchange_order_id = kSpotCancelExchangeOrderId;
    request.symbol_id = sink.recovered_checkpoints().front().symbol_id;
    request.approval_serial = 1;
    request.subject = authority->subject();
    std::memcpy(request.symbol, "BTCUSDT", 7);

    KillSwitch kill;
    kill.trigger();
    request.kill_revision = kill.revision();
    request.approval_not_after_ms = now_ms + 60'000;
    const auto result = client.cancel_authorized_recovered_order(
        sink, request, *authority, kill, make_spot_cancel_identity().cancel_client_order_id,
        make_btcusdt_rules(), now_ms, cfg);
    EXPECT_FALSE(result.prepared.acked());
    EXPECT_FALSE(result.terminal.acked());
    EXPECT_EQ(result.exchange.error, PrivateRestError::CancelNotAuthorized);
    EXPECT_EQ(server->request_count(), 0u);
}

TEST_F(DurableCancelFixture, AuthorizationExpiresAfterPreparationAndTlsWritesNoDelete) {
    seed_working_order();
    OwnerCancelSigningFixture signer;
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    const auto server = make_server(200, [&client](std::size_t connection) {
        if (connection == 3) {
            // Publish a fresh sample ahead of the grant deadline while DELETE waits for TLS.
            hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client, 61'000);
        }
        return Server::BeforeHandshakeAction::Continue;
    });

    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());
    const auto now_ms = fetch_clock_pair().system_ms();
    const auto deadline_ms = now_ms + 60'000;
    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        const auto authority = install_owner_cancel_grant(sink, signer, 41, deadline_ms, client.clock_publisher());
        ASSERT_NE(authority, nullptr);
        KillSwitch kill;
        kill.trigger();
        AutomaticCancelRequest request{};
        request.handle = InFlightHandle{0, 1};
        request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
        request.exchange_order_id = kSpotCancelExchangeOrderId;
        request.symbol_id = sink.recovered_checkpoints().front().symbol_id;
        request.kill_revision = kill.revision();
        request.approval_serial = 1;
        request.subject = authority->subject();
        std::memcpy(request.symbol, "BTCUSDT", 7);
        request.approval_not_after_ms = deadline_ms;

        const auto result = client.cancel_authorized_recovered_order(
            sink, request, *authority, kill, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), now_ms, cfg);
        EXPECT_TRUE(result.prepared.acked());
        EXPECT_TRUE(result.not_sent.acked());
        EXPECT_FALSE(result.terminal.acked());
        EXPECT_EQ(result.exchange.error, PrivateRestError::CancelNotAuthorized);
        EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::NotSent);
        EXPECT_EQ(server->connection_count(), 3u);
        EXPECT_EQ(server->request_count(), 2u);
    }
    const DurableAuditSink recovered(audit_path_, *key_ring_, 1);
    ASSERT_EQ(recovered.recovered_checkpoints().size(), 1u);
    EXPECT_EQ(recovered.recovered_checkpoints().front().resulting_state, OrderState::Accepted);
    EXPECT_FALSE(recovered.recovered_checkpoints().front().pending_cancel.present());
}

TEST_F(DurableCancelFixture, HandedOffCancelRefreshesAfterAppendAndKeepsExclusiveLock) {
    seed_working_order();
    OwnerCancelSigningFixture signer;
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));

    std::atomic<bool> callback_seen{false};
    std::atomic<bool> second_sink_open{true};
    const auto server = make_server(200, [this, &callback_seen, &second_sink_open](std::size_t connection) {
        if (connection == 1) {
            DurableAuditSink contender(audit_path_, *key_ring_, 1);
            second_sink_open.store(contender.is_open(), std::memory_order_release);
            callback_seen.store(true, std::memory_order_release);
        }
        return Server::BeforeHandshakeAction::Continue;
    });

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    auto sink = std::make_unique<DurableAuditSink>(audit_path_, *key_ring_, 1);
    ASSERT_TRUE(sink->is_open());
    ASSERT_EQ(sink->recovery_status(), RecoveryScanStatus::Recovered);

    // Simulate a final producer append after the initial scan. The repeated accepted
    // frame is a legal same-state observation and leaves the order working.
    auto observed = make_durable_cancel_intent();
    observed.timestamp_ms = 1003;
    observed.event_type = AuditEventType::OrderAccepted;
    observed.resulting_state = OrderState::Accepted;
    observed.exchange_order_id = kSpotCancelExchangeOrderId;
    ASSERT_TRUE(sink->append_durable(observed, observed.timestamp_ms).acked());

    const auto now_ms = fetch_clock_pair().system_ms();
    const auto authority = install_owner_cancel_grant(
        *sink, signer, 41, now_ms + 60'000, client.clock_publisher());
    ASSERT_NE(authority, nullptr);

    AutomaticCancelRequest request{};
    request.handle = InFlightHandle{0, 1};
    request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
    request.exchange_order_id = kSpotCancelExchangeOrderId;
    request.symbol_id = sink->recovered_checkpoints().front().symbol_id;
    request.approval_serial = 1;
    request.subject = authority->subject();
    std::memcpy(request.symbol, "BTCUSDT", 7);

    KillSwitch kill;
    kill.trigger();
    request.kill_revision = kill.revision();
    request.approval_not_after_ms = now_ms + 60'000;

    const auto result = client.cancel_handed_off_order(
        std::move(sink), request, *authority, kill, make_spot_cancel_identity().cancel_client_order_id,
        make_btcusdt_rules(), now_ms, cfg);
    EXPECT_TRUE(result.prepared.acked());
    EXPECT_TRUE(result.terminal.acked());
    EXPECT_FALSE(result.not_sent.acked());
    EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.exchange.observation.confirmed_state, OrderState::Cancelled);
    EXPECT_TRUE(callback_seen.load(std::memory_order_acquire));
    EXPECT_FALSE(second_sink_open.load(std::memory_order_acquire));

    const auto requests = server->requests();
    ASSERT_EQ(requests.size(), 3u);
    EXPECT_EQ(requests[0].method, "GET");
    EXPECT_EQ(requests[1].method, "GET");
    EXPECT_EQ(requests[2].method, "DELETE");
}

TEST_F(DurableCancelFixture, HandedOffTerminalRefreshNeverCancelsTheStaleWorkingCheckpoint) {
    seed_working_order();
    OwnerCancelSigningFixture signer;
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_server(200);

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    auto sink = std::make_unique<DurableAuditSink>(audit_path_, *key_ring_, 1);
    ASSERT_TRUE(sink->is_open());
    ASSERT_EQ(sink->recovery_status(), RecoveryScanStatus::Recovered);

    // The last producer made the order exchange-final before the handoff. The
    // executor must use this new scan, not the working checkpoint it inherited.
    auto observed = make_durable_cancel_intent();
    observed.timestamp_ms = 1003;
    observed.event_type = AuditEventType::OrderFilled;
    observed.resulting_state = OrderState::Filled;
    observed.exchange_order_id = kSpotCancelExchangeOrderId;
    observed.filled_qty_ticks = observed.qty_ticks;
    observed.avg_fill_price_ticks = observed.price_ticks;
    ASSERT_TRUE(sink->append_durable(observed, observed.timestamp_ms).acked());

    const auto now_ms = fetch_clock_pair().system_ms();
    const auto authority = install_owner_cancel_grant(
        *sink, signer, 41, now_ms + 60'000, client.clock_publisher());
    ASSERT_NE(authority, nullptr);

    AutomaticCancelRequest request{};
    request.handle = InFlightHandle{0, 1};
    request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
    request.exchange_order_id = kSpotCancelExchangeOrderId;
    request.symbol_id = 1;
    request.approval_serial = 1;
    request.subject = authority->subject();
    std::memcpy(request.symbol, "BTCUSDT", 7);

    KillSwitch kill;
    kill.trigger();
    request.kill_revision = kill.revision();
    request.approval_not_after_ms = now_ms + 60'000;

    const auto result = client.cancel_handed_off_order(
        std::move(sink), request, *authority, kill, make_spot_cancel_identity().cancel_client_order_id,
        make_btcusdt_rules(), now_ms, cfg);
    EXPECT_FALSE(result.prepared.acked());
    EXPECT_FALSE(result.terminal.acked());
    EXPECT_FALSE(result.not_sent.acked());
    EXPECT_EQ(result.exchange.error, PrivateRestError::InvalidConfig);
    EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::NotSent);
    EXPECT_EQ(server->request_count(), 0u) << "a terminal order in the refreshed log needs no account query and no DELETE";

    const DurableAuditSink recovered(audit_path_, *key_ring_, 1);
    EXPECT_EQ(recovered.recovery_status(), RecoveryScanStatus::Clean);
    EXPECT_TRUE(recovered.recovered_checkpoints().empty());
}

TEST_F(DurableCancelFixture, HandedOffUncertainDeleteReopensByNumericIdWithoutSecondDelete) {
    seed_working_order();
    OwnerCancelSigningFixture signer;
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_server(504);

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    auto sink = std::make_unique<DurableAuditSink>(audit_path_, *key_ring_, 1);
    ASSERT_TRUE(sink->is_open());
    ASSERT_EQ(sink->recovery_status(), RecoveryScanStatus::Recovered);
    const auto now_ms = fetch_clock_pair().system_ms();
    const auto authority = install_owner_cancel_grant(
        *sink, signer, 41, now_ms + 60'000, client.clock_publisher());
    ASSERT_NE(authority, nullptr);

    AutomaticCancelRequest request{};
    request.handle = InFlightHandle{0, 1};
    request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
    request.exchange_order_id = kSpotCancelExchangeOrderId;
    request.symbol_id = sink->recovered_checkpoints().front().symbol_id;
    request.approval_serial = 1;
    request.subject = authority->subject();
    std::memcpy(request.symbol, "BTCUSDT", 7);

    KillSwitch kill;
    kill.trigger();
    request.kill_revision = kill.revision();
    request.approval_not_after_ms = now_ms + 60'000;

    const auto result = client.cancel_handed_off_order(
        std::move(sink), request, *authority, kill, make_spot_cancel_identity().cancel_client_order_id,
        make_btcusdt_rules(), now_ms, cfg);
    EXPECT_TRUE(result.prepared.acked());
    EXPECT_FALSE(result.not_sent.acked());
    EXPECT_FALSE(result.terminal.acked());
    EXPECT_EQ(result.exchange.error, PrivateRestError::HttpStatus);
    EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::Inconclusive);
    ASSERT_EQ(server->request_count(), 3u);

    DurableAuditSink restarted(audit_path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
    const auto checkpoints = restarted.recovered_checkpoints();
    ASSERT_EQ(checkpoints.size(), 1u);
    EXPECT_EQ(checkpoints.front().resulting_state, OrderState::CancelRequested);
    ASSERT_TRUE(checkpoints.front().pending_cancel.present());

    auto expected = OrderExpectation::from(hy::checkpoint_to_order_record(checkpoints.front()));
    expected.rules_snapshot_at_submit = make_btcusdt_rules();
    const auto identity = make_spot_cancel_identity();
    const auto reconciled = client.query_spot_cancel_order(expected, identity, cfg);
    EXPECT_EQ(reconciled.outcome, QueryOutcome::Found);
    EXPECT_EQ(reconciled.confirmed_state, OrderState::Accepted);
    const auto requests_after_reconcile = server->requests();
    ASSERT_EQ(requests_after_reconcile.size(), 4u);
    EXPECT_EQ(requests_after_reconcile.back().method, "GET");
    EXPECT_NE(requests_after_reconcile.back().target.find("orderId=12345"), std::string::npos);

    const auto before_retry = server->request_count();
    const auto retry = client.cancel_recovered_testnet_order(
        restarted, kSpotCancelOriginalClientId, identity.cancel_client_order_id,
        make_btcusdt_rules(), now_ms + 1'000, cfg);
    EXPECT_FALSE(retry.prepared.acked());
    EXPECT_FALSE(retry.not_sent.acked());
    EXPECT_FALSE(retry.terminal.acked());
    EXPECT_EQ(retry.exchange.error, PrivateRestError::InvalidConfig);
    EXPECT_EQ(server->request_count(), before_retry);

    const auto final_requests = server->requests();
    EXPECT_EQ(std::count_if(final_requests.begin(), final_requests.end(),
                            [](const auto& request_record) { return request_record.method == "DELETE"; }),
             1u);
}

// --- The DELETE arrives after the order is already over (cancel/fill race, injected) ---
//
// A real race cannot be produced on demand (docs/drills/2026-12-22-cancel-fill-race-feasibility.md), so the scripted
// server ends the order when the DELETE arrives. The answers are the shapes Spot Testnet gave on 2026-12-22 for a DELETE
// of an order that was already FILLED or EXPIRED: HTTP 400 {"code":-2011,"msg":"Unknown order sent."}, and then a GET by
// orderId that reports the terminal status under the original clientOrderId.

namespace {

std::string testnet_shaped_order_body(std::string_view status, std::string_view executed_qty,
                                      std::string_view cumulative_quote_qty) {
    return std::string(R"({"symbol":"BTCUSDT","orderId":)") + std::to_string(kSpotCancelExchangeOrderId) +
           R"(,"orderListId":-1,"clientOrderId":")" + std::string(kSpotCancelOriginalClientId) +
           R"(","price":"50000.12000000","origQty":"0.10000000","executedQty":")" + std::string(executed_qty) +
           R"(","cummulativeQuoteQty":")" + std::string(cumulative_quote_qty) + R"(","status":")" + std::string(status) +
           R"(","timeInForce":"GTC","type":"LIMIT","side":"BUY","stopPrice":"0.00000000","icebergQty":"0.00000000",)" +
           R"("time":1797948241043,"updateTime":1797948241043,"isWorking":true,"workingTime":1797948241043,)" +
           R"("origQuoteOrderQty":"0.00000000","selfTradePreventionMode":"EXPIRE_MAKER"})";
}

hy::AuditAppendResult append_to_sink(void* sink, const AuditRecord& record, std::int64_t now_ms) noexcept {
    return static_cast<DurableAuditSink*>(sink)->append_durable(record, now_ms);
}
bool sink_is_fenced(void* sink) noexcept { return static_cast<DurableAuditSink*>(sink)->fenced(); }

struct CfgQueryPort {
    BinancePrivateRestClient* client;
    PrivateRestConfig cfg;
};
hy::QueryResult query_with_cfg(const OrderExpectation& expected, void* user_data) noexcept {
    auto& port = *static_cast<CfgQueryPort*>(user_data);
    return port.client->query_order(expected, port.cfg);
}

// What a restarted process holds between the recovery scan and the released slot.
struct RestartedLife {
    hy::InFlightRegistry in_flight;
    hy::OrderTracker tracker;
    hy::ToReconcileRing to_reconcile;
    hy::ReconcileEventRing events;
    hy::PositionTruth truth;
    hy::OrderFillContext fill_context;
};

}  // namespace

class CancelAfterTerminalFixture : public DurableCancelFixture {
protected:
    // The order is working until the DELETE arrives; from then on the exchange reports it over.
    void run(std::string_view terminal_status, std::string_view executed_qty, std::string_view cumulative_quote_qty,
             std::int64_t expected_net_qty_ticks) {
        seed_working_order();
        OwnerCancelSigningFixture signer;
        hy::SpotRateLimitTracker limiter;
        ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));

        const std::string terminal_body = testnet_shaped_order_body(terminal_status, executed_qty, cumulative_quote_qty);
        const auto over = std::make_shared<std::atomic<bool>>(false);
        const auto server = std::make_unique<Server>(
            fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"),
            [terminal_body, over](const auto& request) {
                if (request.method == "GET" && request.target.starts_with("/api/v3/account?")) {
                    return Server::Reply::answer(200, durable_cancel_account_body());
                }
                if (request.method == "GET" && request.target.starts_with("/api/v3/order?")) {
                    return Server::Reply::answer(200, over->load() ? terminal_body : working_order_body());
                }
                if (request.method == "DELETE" && request.target.starts_with("/api/v3/order?")) {
                    over->store(true);
                    return Server::Reply::answer(400, R"({"code":-2011,"msg":"Unknown order sent."})");
                }
                return Server::Reply::answer(404, "{}");
            });

        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
        use_fixtures(client);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
        ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server->port());
        const auto now_ms = fetch_clock_pair().system_ms();

        // Life 1: the offline executor. It cannot tell from -2011 what happened, so it records no terminal state.
        {
            auto sink = std::make_unique<DurableAuditSink>(audit_path_, *key_ring_, 1);
            ASSERT_EQ(sink->recovery_status(), RecoveryScanStatus::Recovered);
            const auto authority =
                install_owner_cancel_grant(*sink, signer, 41, now_ms + 60'000, client.clock_publisher());
            ASSERT_NE(authority, nullptr);
            KillSwitch kill;
            kill.trigger();
            AutomaticCancelRequest request{};
            request.handle = InFlightHandle{0, 1};
            request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
            request.exchange_order_id = kSpotCancelExchangeOrderId;
            request.symbol_id = sink->recovered_checkpoints().front().symbol_id;
            request.kill_revision = kill.revision();
            request.approval_serial = 1;
            request.subject = authority->subject();
            std::memcpy(request.symbol, "BTCUSDT", 7);
            request.approval_not_after_ms = now_ms + 60'000;

            const auto result = client.cancel_handed_off_order(
                std::move(sink), request, *authority, kill, make_spot_cancel_identity().cancel_client_order_id,
                make_btcusdt_rules(), now_ms, cfg);
            EXPECT_TRUE(result.prepared.acked());
            EXPECT_FALSE(result.terminal.acked());
            EXPECT_FALSE(result.not_sent.acked()) << "the DELETE crossed the transport";
            EXPECT_EQ(result.exchange.error, PrivateRestError::HttpStatus);
            EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::Inconclusive);
        }

        // Life 2: startup recovery and the real reconcile path, asking the exchange by orderId.
        {
            DurableAuditSink sink(audit_path_, *key_ring_, 1);
            ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
            ASSERT_EQ(sink.recovered_checkpoints().size(), 1u);
            ASSERT_EQ(sink.recovered_checkpoints().front().resulting_state, OrderState::CancelRequested);

            const auto life = std::make_unique<RestartedLife>();
            const auto applied = hy::apply_recovery(
                sink.recovered_checkpoints(), life->in_flight, life->to_reconcile, life->truth, life->fill_context,
                [](std::uint32_t) {
                    SymbolRules rules = make_btcusdt_rules();
                    rules.rules_version = 1;
                    return rules;
                });
            ASSERT_TRUE(applied.ok());
            ASSERT_EQ(applied.applied, 1u);

            CfgQueryPort query{&client, cfg};
            hy::ReconcileDurablePublisher publisher(
                hy::DurableOrderAuditPort{&append_to_sink, &sink_is_fenced, &sink});
            const hy::ReconcilePollPolicy policy{};
            hy::poll_once(life->tracker, life->to_reconcile, life->events, hy::QueryPort{&query_with_cfg, &query},
                          policy, hy::test::reconcile_at_ms(0));
            hy::drain_reconcile_events(life->in_flight, nullptr, life->events, now_ms, &life->truth,
                                       &life->fill_context, &publisher);

            EXPECT_FALSE(life->in_flight.is_in_flight(kSpotCancelOriginalClientId));
            EXPECT_EQ(life->tracker.count(), 0u);
            EXPECT_EQ(life->truth.net_qty_ticks(1), expected_net_qty_ticks);
            EXPECT_EQ(publisher.acked_frames(), 1u);
            EXPECT_EQ(publisher.failed_appends(), 0u);
        }

        // Life 3: nothing is left to recover or to cancel.
        {
            DurableAuditSink sink(audit_path_, *key_ring_, 1);
            EXPECT_EQ(sink.recovery_status(), RecoveryScanStatus::Clean);
            EXPECT_TRUE(sink.recovered_checkpoints().empty());
            const auto before = server->request_count();
            const auto retry = client.cancel_recovered_testnet_order(
                sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
                make_btcusdt_rules(), now_ms + 1'000, cfg);
            EXPECT_FALSE(retry.prepared.acked());
            EXPECT_EQ(server->request_count(), before);
        }

        const auto requests = server->requests();
        ASSERT_EQ(requests.size(), 4u) << "account, working order, DELETE, order by id";
        EXPECT_EQ(requests[2].method, "DELETE");
        EXPECT_EQ(requests[3].method, "GET");
        EXPECT_NE(requests[3].target.find("orderId=12345"), std::string::npos);
    }
};

TEST_F(CancelAfterTerminalFixture, DeleteAfterFullFillResolvesToFilledOnRestartAndCountsTheFillOnce) {
    run("FILLED", "0.10000000", "5000.01200000", 100'000);
}

TEST_F(CancelAfterTerminalFixture, DeleteAfterExpiryResolvesToExpiredOnRestartWithNoPosition) {
    run("EXPIRED", "0.00000000", "0.00000000", 0);
}

TEST_F(DurableCancelFixture, PartialFillBetweenReadAndDeleteIsRecordedWithTheCancel) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = std::make_unique<Server>(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"),
        [](const auto& request) {
            if (request.method == "GET" && request.target.starts_with("/api/v3/account?")) {
                return Server::Reply::answer(200, durable_cancel_account_body());
            }
            if (request.method == "GET" && request.target.starts_with("/api/v3/order?")) {
                return Server::Reply::answer(200, working_order_body());
            }
            if (request.method == "DELETE" && request.target.starts_with("/api/v3/order?")) {
                return Server::Reply::answer(200, make_spot_cancel_response("0.050000", "2500.00600000"));
            }
            return Server::Reply::answer(404, "{}");
        });

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        const auto result = client.cancel_recovered_testnet_order(
            sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), 2000, cfg);
        EXPECT_TRUE(result.prepared.acked());
        EXPECT_TRUE(result.terminal.acked());
        EXPECT_EQ(result.exchange.observation.confirmed_state, OrderState::Cancelled);
        EXPECT_EQ(result.exchange.observation.filled_qty_ticks, 50'000);
        EXPECT_EQ(result.exchange.observation.avg_fill_price_ticks, 5'000'012);
    }
    const DurableAuditSink recovered(audit_path_, *key_ring_, 1);
    EXPECT_EQ(recovered.recovery_status(), RecoveryScanStatus::Clean);
    EXPECT_TRUE(recovered.recovered_checkpoints().empty());
}

// The DELETE is answered with a server timeout and never applied: the order keeps resting. The restarted process must say the cancel is unknown,
// must not send a second DELETE, and must converge when the order is later cancelled on the exchange by hand.
TEST_F(DurableCancelFixture, UnappliedDeleteIsReportedCancelUnknownUntilTheExchangeSaysFinal) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const std::string canceled_body = testnet_shaped_order_body("CANCELED", "0.00000000", "0.00000000");
    const auto cancelled_by_hand = std::make_shared<std::atomic<bool>>(false);
    const auto server = std::make_unique<Server>(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"),
        [canceled_body, cancelled_by_hand](const auto& request) {
            if (request.method == "GET" && request.target.starts_with("/api/v3/account?")) {
                return Server::Reply::answer(200, durable_cancel_account_body());
            }
            if (request.method == "GET" && request.target.starts_with("/api/v3/order?")) {
                return Server::Reply::answer(200, cancelled_by_hand->load() ? canceled_body : working_order_body());
            }
            if (request.method == "DELETE" && request.target.starts_with("/api/v3/order?")) {
                return Server::Reply::answer(503, R"({"code":-1007,"msg":"Timeout waiting for response from backend server."})");
            }
            return Server::Reply::answer(404, "{}");
        });

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        const auto result = client.cancel_recovered_testnet_order(
            sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), 2000, cfg);
        EXPECT_TRUE(result.prepared.acked());
        EXPECT_FALSE(result.terminal.acked());
        EXPECT_FALSE(result.not_sent.acked());
    }
    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        const auto life = std::make_unique<RestartedLife>();
        ASSERT_TRUE(hy::apply_recovery(sink.recovered_checkpoints(), life->in_flight, life->to_reconcile, life->truth,
                                       life->fill_context, [](std::uint32_t) {
                                           SymbolRules rules = make_btcusdt_rules();
                                           rules.rules_version = 1;
                                           return rules;
                                       })
                        .ok());
        CfgQueryPort query{&client, cfg};
        hy::ReconcileDurablePublisher publisher(hy::DurableOrderAuditPort{&append_to_sink, &sink_is_fenced, &sink});
        const hy::ReconcilePollPolicy policy{};
        const auto tick = [&](std::int64_t at_ms) {
            hy::poll_once(life->tracker, life->to_reconcile, life->events, hy::QueryPort{&query_with_cfg, &query}, policy,
                          hy::test::reconcile_at_ms(at_ms));
            hy::drain_reconcile_events(life->in_flight, nullptr, life->events, 3000 + at_ms, &life->truth,
                                       &life->fill_context, &publisher);
        };
        for (std::int64_t t = 0; t <= 8000; t += policy.live_poll_interval_ms) tick(t);

        std::size_t unknown = 0;
        life->tracker.for_each_cancel_unknown([&](const hy::OrderRecord& order) {
            ++unknown;
            EXPECT_EQ(order.client_order_id.view(), kSpotCancelOriginalClientId);
            EXPECT_EQ(order.exchange_order_id, kSpotCancelExchangeOrderId);
        });
        EXPECT_EQ(unknown, 1u);
        EXPECT_EQ(life->tracker.count_unknown_fate(), 1u);
        EXPECT_TRUE(life->in_flight.is_in_flight(kSpotCancelOriginalClientId));
        EXPECT_EQ(publisher.acked_frames(), 0u) << "nothing durable is written while the answer is unchanged";
        const auto retry = client.cancel_recovered_testnet_order(
            sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), 12'000, cfg);
        EXPECT_FALSE(retry.prepared.acked());

        cancelled_by_hand->store(true);
        tick(10'000);
        EXPECT_FALSE(life->in_flight.is_in_flight(kSpotCancelOriginalClientId));
        EXPECT_EQ(life->tracker.count_unknown_fate(), 0u);
        EXPECT_EQ(publisher.acked_frames(), 1u);
    }
    const DurableAuditSink recovered(audit_path_, *key_ring_, 1);
    EXPECT_EQ(recovered.recovery_status(), RecoveryScanStatus::Clean);

    const auto requests = server->requests();
    EXPECT_EQ(std::count_if(requests.begin(), requests.end(), [](const auto& r) { return r.method == "DELETE"; }), 1);
}

// --- query_order() rate-limit gate (Batch H, H1) ---
//
// rate_limiter_ defaults to nullptr on every constructor call in this file that doesn't
// pass one explicitly (all 30+ of them, including every test above this point) -- these
// two tests are the ones that first wired a SpotRateLimitTracker in, covering both
// directions of the guard on query_order(). The budget of every other method (SAFE-01
// slice 4) is covered by the section at the end of this file.

// ── Sending the same DELETE again, for a cancel the exchange has not applied ────────────────────────────────────────────

class DurableCancelResendTest : public DurableCancelFixture {
protected:
    struct Exchange {
        std::mutex mutex;
        std::vector<std::string> deletes;  // request targets, in order
        bool cancelled_by_hand{false};
    };

    // The order stays NEW until a DELETE is answered 200 or the test says otherwise. The first DELETE times out at the exchange;
    // every later one gets `later_status` and `later_body`.
    auto make_resend_server(int later_status, std::string later_body) {
        const std::string canceled = testnet_shaped_order_body("CANCELED", "0.00000000", "0.00000000");
        return std::make_unique<Server>(
            fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"),
            [exchange = exchange_, canceled, later_status, later_body = std::move(later_body)](const auto& request) {
                const std::lock_guard lock(exchange->mutex);
                if (request.method == "GET" && request.target.starts_with("/api/v3/account?")) {
                    return Server::Reply::answer(200, durable_cancel_account_body());
                }
                if (request.method == "GET" && request.target.starts_with("/api/v3/order?")) {
                    return Server::Reply::answer(200, exchange->cancelled_by_hand ? canceled : working_order_body());
                }
                if (request.method == "DELETE" && request.target.starts_with("/api/v3/order?")) {
                    exchange->deletes.emplace_back(request.target);
                    if (exchange->deletes.size() == 1) {
                        return Server::Reply::answer(
                            503, R"({"code":-1007,"msg":"Timeout waiting for response from backend server."})");
                    }
                    return Server::Reply::answer(later_status, later_body);
                }
                return Server::Reply::answer(404, "{}");
            });
    }

    std::size_t delete_count() const {
        const std::lock_guard lock(exchange_->mutex);
        return exchange_->deletes.size();
    }

    // The parameters that name what a DELETE cancels, without the timestamp and signature that differ per send.
    std::string delete_parameter(std::size_t index, std::string_view name) const {
        const std::lock_guard lock(exchange_->mutex);
        const std::string& target = exchange_->deletes.at(index);
        const auto at = target.find(std::string(name) + "=");
        if (at == std::string::npos) return {};
        return target.substr(at, target.find('&', at) - at);
    }

    std::shared_ptr<Exchange> exchange_{std::make_shared<Exchange>()};
};

TEST_F(DurableCancelResendTest, TheSameDeleteGoesOutOncePerOpenAndClosesTheOrder) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_resend_server(200, make_spot_cancel_response());

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        const auto early = client.resend_recovered_testnet_cancel(
            sink, kSpotCancelOriginalClientId, make_btcusdt_rules(), 1900, cfg);
        EXPECT_FALSE(early.prepared.acked()) << "there is nothing pending to send again";
        const auto first = client.cancel_recovered_testnet_order(
            sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
            make_btcusdt_rules(), 2000, cfg);
        ASSERT_TRUE(first.prepared.acked());
        EXPECT_FALSE(first.terminal.acked());
        const auto same_open = client.resend_recovered_testnet_cancel(
            sink, kSpotCancelOriginalClientId, make_btcusdt_rules(), 2001, cfg);
        EXPECT_FALSE(same_open.prepared.acked()) << "a resend needs a fresh open of the log";
    }
    ASSERT_EQ(delete_count(), 1u);

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        const auto resent = client.resend_recovered_testnet_cancel(
            sink, kSpotCancelOriginalClientId, make_btcusdt_rules(), 3000, cfg);
        ASSERT_TRUE(resent.prepared.acked());
        EXPECT_FALSE(resent.not_sent.acked());
        EXPECT_TRUE(resent.terminal.acked());
        EXPECT_EQ(resent.exchange.observation.confirmed_state, OrderState::Cancelled);
    }
    ASSERT_EQ(delete_count(), 2u);
    for (const std::string_view name : {"symbol", "orderId", "newClientOrderId"}) {
        EXPECT_FALSE(delete_parameter(0, name).empty()) << name;
        EXPECT_EQ(delete_parameter(1, name), delete_parameter(0, name));
    }

    DurableAuditSink closed(audit_path_, *key_ring_, 1);
    ASSERT_TRUE(closed.is_open());
    EXPECT_EQ(closed.recovery_status(), RecoveryScanStatus::Clean);
    const auto again = client.resend_recovered_testnet_cancel(
        closed, kSpotCancelOriginalClientId, make_btcusdt_rules(), 4000, cfg);
    EXPECT_FALSE(again.prepared.acked());
    EXPECT_EQ(delete_count(), 2u);
}

// The Owner-authorized form the cancellation-only mode uses: the same checks as a new cancel, and the recorded alias.
TEST_F(DurableCancelResendTest, TheOwnerAuthorizedResendNeedsALiveGrantAndReusesTheRecordedAlias) {
    seed_working_order();
    OwnerCancelSigningFixture signer;
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_resend_server(200, make_spot_cancel_response());

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_TRUE(client.cancel_recovered_testnet_order(
                              sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
                              make_btcusdt_rules(), 2000, cfg)
                        .prepared.acked());
    }

    const auto resend = [&](const KillSwitch& kill, std::uint64_t kill_revision) {
        auto sink = std::make_unique<DurableAuditSink>(audit_path_, *key_ring_, 1);
        const auto now_ms = fetch_clock_pair().system_ms();
        const auto authority = install_owner_cancel_grant(*sink, signer, 41, now_ms + 60'000, client.clock_publisher());
        AutomaticCancelRequest request{};
        request.handle = InFlightHandle{0, 1};
        request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
        request.exchange_order_id = kSpotCancelExchangeOrderId;
        request.symbol_id = sink->recovered_checkpoints().front().symbol_id;
        request.approval_serial = 1;
        request.subject = authority->subject();
        std::memcpy(request.symbol, "BTCUSDT", 7);
        request.kill_revision = kill_revision;
        request.approval_not_after_ms = now_ms + 60'000;
        return client.resend_handed_off_cancel(std::move(sink), request, *authority, kill, make_btcusdt_rules(), now_ms, cfg);
    };

    KillSwitch quiet;
    const auto refused = resend(quiet, quiet.revision());
    EXPECT_FALSE(refused.prepared.acked());
    EXPECT_EQ(refused.exchange.error, PrivateRestError::CancelNotAuthorized);
    ASSERT_EQ(delete_count(), 1u);

    KillSwitch kill;
    kill.trigger();
    const auto resent = resend(kill, kill.revision());
    EXPECT_TRUE(resent.prepared.acked());
    EXPECT_TRUE(resent.terminal.acked());
    EXPECT_FALSE(resent.not_sent.acked());
    ASSERT_EQ(delete_count(), 2u);
    EXPECT_EQ(delete_parameter(1, "newClientOrderId"), delete_parameter(0, "newClientOrderId"));
    EXPECT_EQ(delete_parameter(1, "orderId"), delete_parameter(0, "orderId"));
}

// The first DELETE applies after the order was read as working: the second is told the order is unknown, which decides
// nothing. The cancel stays pending for a query to close.
TEST_F(DurableCancelResendTest, AResendThatLosesToTheFirstDeleteLeavesTheCancelPending) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_resend_server(400, R"({"code":-2011,"msg":"Unknown order sent."})");

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_TRUE(client.cancel_recovered_testnet_order(
                              sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
                              make_btcusdt_rules(), 2000, cfg)
                        .prepared.acked());
    }
    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        const auto resent = client.resend_recovered_testnet_cancel(
            sink, kSpotCancelOriginalClientId, make_btcusdt_rules(), 3000, cfg);
        ASSERT_TRUE(resent.prepared.acked());
        EXPECT_FALSE(resent.not_sent.acked());
        EXPECT_FALSE(resent.terminal.acked());
        EXPECT_NE(resent.exchange.observation.outcome, QueryOutcome::Found);
    }
    EXPECT_EQ(delete_count(), 2u);

    DurableAuditSink restarted(audit_path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    EXPECT_EQ(restarted.recovered_checkpoints()[0].resulting_state, OrderState::CancelRequested);
}

TEST_F(DurableCancelResendTest, NothingIsResentOnceTheOrderNoLongerShowsAsWorking) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_resend_server(200, make_spot_cancel_response());

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_TRUE(client.cancel_recovered_testnet_order(
                              sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
                              make_btcusdt_rules(), 2000, cfg)
                        .prepared.acked());
    }
    {
        const std::lock_guard lock(exchange_->mutex);
        exchange_->cancelled_by_hand = true;
    }
    const auto log_before = std::filesystem::file_size(audit_path_);
    DurableAuditSink sink(audit_path_, *key_ring_, 1);
    const auto resent = client.resend_recovered_testnet_cancel(
        sink, kSpotCancelOriginalClientId, make_btcusdt_rules(), 3000, cfg);
    EXPECT_FALSE(resent.prepared.acked());
    EXPECT_EQ(delete_count(), 1u);
    EXPECT_EQ(std::filesystem::file_size(audit_path_), log_before);
}

// A resend refused locally says nothing about the first DELETE, so no OrderCancelNotSent may be written for it.
TEST_F(DurableCancelResendTest, AResendThatIsNotSentLeavesTheCancelPending) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_resend_server(200, make_spot_cancel_response());

    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_TRUE(client.cancel_recovered_testnet_order(
                              sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
                              make_btcusdt_rules(), 2000, cfg)
                        .prepared.acked());
    }
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    ASSERT_TRUE(limiter.try_reserve_weight_only_explicit(hy::RateLimitLane::Emergency, 100));
    ASSERT_FALSE(limiter.can_send_order(hy::RateLimitLane::Emergency, 1));
    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        const auto resent = client.resend_recovered_testnet_cancel(
            sink, kSpotCancelOriginalClientId, make_btcusdt_rules(), 3000, cfg);
        ASSERT_TRUE(resent.prepared.acked());
        EXPECT_EQ(resent.exchange.observation.outcome, QueryOutcome::NotSent);
        EXPECT_FALSE(resent.not_sent.acked());
    }
    EXPECT_EQ(delete_count(), 1u);

    DurableAuditSink restarted(audit_path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovery_status(), RecoveryScanStatus::Recovered);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    EXPECT_TRUE(restarted.recovered_checkpoints()[0].pending_cancel.present());
}

// ── The 429/418 freeze and the durable cancel (L4 7.3) ──────────────────────────────────────────────────────────────────────

// The freeze as the first 429 of another request would leave it: an hour from now.
void freeze_for_an_hour(RestRateLimitFreeze& freeze) { freeze.record(429, hy::parse_retry_after(429, "3600", 0)); }

TEST_F(DurableCancelFixture, AFreezeKnownBeforehandPreparesNoCancelAndSendsNothing) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_server(200);
    RestRateLimitFreeze freeze;
    freeze_for_an_hour(freeze);
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());

    DurableAuditSink sink(audit_path_, *key_ring_, 1);
    const auto frames = sink.frame_count();
    const auto result = client.cancel_recovered_testnet_order(
        sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id, make_btcusdt_rules(), 2000, cfg);
    EXPECT_EQ(result.exchange.error, PrivateRestError::RateLimitFrozen);
    EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::NotSent);
    EXPECT_FALSE(result.prepared.acked());
    EXPECT_FALSE(result.not_sent.acked());
    EXPECT_EQ(sink.frame_count(), frames);
    EXPECT_EQ(server->connection_count(), 0u);
}

TEST_F(DurableCancelFixture, AFreezeThatArrivesDuringTheReadsPreparesNoCancel) {
    // The working-order read is answered normally, but another request of the process has met a 429 by then: a preparation written now would only have to
    // be closed again.
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    RestRateLimitFreeze freeze;
    Server server(fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), [&freeze](const auto& request) {
        if (request.target.starts_with("/api/v3/account?")) return Server::Reply::answer(200, durable_cancel_account_body());
        freeze_for_an_hour(freeze);
        return Server::Reply::answer(200, working_order_body());
    });
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    DurableAuditSink sink(audit_path_, *key_ring_, 1);
    const auto frames = sink.frame_count();
    const auto result = client.cancel_recovered_testnet_order(
        sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id, make_btcusdt_rules(), 2000, cfg);
    EXPECT_EQ(result.exchange.error, PrivateRestError::RateLimitFrozen);
    EXPECT_FALSE(result.prepared.acked());
    EXPECT_EQ(sink.frame_count(), frames);
    EXPECT_EQ(server.request_count(), 2u) << "the account and the working order; no DELETE";
}

TEST_F(DurableCancelFixture, AFreezeThatArrivesAfterThePreparationClosesTheFreshCancelAsNotSent) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    RestRateLimitFreeze freeze;
    const auto server = make_server(200, [&freeze](std::size_t connection) {
        if (connection == 3) freeze_for_an_hour(freeze);  // the DELETE is prepared and connecting
        return Server::BeforeHandshakeAction::Continue;
    });
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());
    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        const auto result = client.cancel_recovered_testnet_order(
            sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id, make_btcusdt_rules(), 2000, cfg);
        ASSERT_TRUE(result.prepared.acked());
        EXPECT_TRUE(result.not_sent.acked());
        EXPECT_FALSE(result.terminal.acked());
        EXPECT_EQ(result.exchange.error, PrivateRestError::RateLimitFrozen);
        EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::NotSent);
    }
    EXPECT_EQ(server->connection_count(), 3u);
    EXPECT_EQ(server->request_count(), 2u) << "no byte of the DELETE was written";
    const DurableAuditSink restarted(audit_path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    EXPECT_EQ(restarted.recovered_checkpoints()[0].resulting_state, OrderState::Accepted);
    EXPECT_FALSE(restarted.recovered_checkpoints()[0].pending_cancel.present());
}

TEST_F(DurableCancelFixture, ADeleteAnswered429StaysUnknownAndFreezesTheProcess) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_server(429);
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());
    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        const auto result = client.cancel_recovered_testnet_order(
            sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id, make_btcusdt_rules(), 2000, cfg);
        ASSERT_TRUE(result.prepared.acked());
        EXPECT_FALSE(result.not_sent.acked()) << "it was sent";
        EXPECT_FALSE(result.terminal.acked());
        EXPECT_EQ(result.exchange.error, PrivateRestError::HttpStatus);
        EXPECT_EQ(result.exchange.observation.outcome, QueryOutcome::Inconclusive);
    }
    EXPECT_TRUE(client.signed_sends_frozen());
    AccountSnapshot account;
    EXPECT_EQ(client.fetch_account(account, cfg), PrivateRestError::RateLimitFrozen);
    EXPECT_EQ(server->request_count(), 3u);
    const DurableAuditSink restarted(audit_path_, *key_ring_, 1);
    ASSERT_EQ(restarted.recovered_checkpoints().size(), 1u);
    EXPECT_TRUE(restarted.recovered_checkpoints()[0].pending_cancel.present());
}

// Nothing may follow a resend with OrderCancelNotSent: the first DELETE may have arrived. And a freeze known in time does not cost the one resend an
// open of the log allows.
TEST_F(DurableCancelResendTest, AFreezeNeverClosesAResendAndDoesNotSpendItWhenKnownInTime) {
    seed_working_order();
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
    const auto server = make_resend_server(200, make_spot_cancel_response());
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server->port());
    {
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
        use_fixtures(client);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
        ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_TRUE(client.cancel_recovered_testnet_order(
                              sink, kSpotCancelOriginalClientId, make_spot_cancel_identity().cancel_client_order_id,
                              make_btcusdt_rules(), 2000, cfg)
                        .prepared.acked());
    }
    ASSERT_EQ(delete_count(), 1u);

    // The freeze arrives while the resent DELETE is connecting.
    {
        RestRateLimitFreeze freeze;
        const auto proxy = make_server(200, [&freeze](std::size_t connection) {
            if (connection == 3) freeze_for_an_hour(freeze);
            return Server::BeforeHandshakeAction::Continue;
        });
        PrivateRestConfig proxy_cfg;
        proxy_cfg.port = std::to_string(proxy->port());
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
        use_fixtures(client);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
        ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        const auto resent = client.resend_recovered_testnet_cancel(sink, kSpotCancelOriginalClientId, make_btcusdt_rules(), 3000, proxy_cfg);
        EXPECT_TRUE(resent.prepared.acked());
        EXPECT_EQ(resent.exchange.error, PrivateRestError::RateLimitFrozen);
        EXPECT_EQ(resent.exchange.observation.outcome, QueryOutcome::NotSent);
        EXPECT_FALSE(resent.not_sent.acked()) << "it says nothing about the first DELETE";
        EXPECT_EQ(proxy->connection_count(), 3u);
        EXPECT_EQ(proxy->request_count(), 2u);
    }

    // Known before the resend is recorded: nothing is written, and the same open can still resend once the wait is over (a new freeze stands for that).
    {
        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        ASSERT_EQ(sink.recovered_checkpoints().size(), 1u);
        ASSERT_TRUE(sink.recovered_checkpoints()[0].pending_cancel.present());
        const auto frames = sink.frame_count();
        RestRateLimitFreeze frozen;
        freeze_for_an_hour(frozen);
        BinancePrivateRestClient refused(EnvironmentBinding::testnet(), make_creds(), frozen, &limiter);
        use_fixtures(refused);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(refused);
        ASSERT_TRUE(refused.set_account_scope(scope_of({"BTC", "USDT"})));
        const auto held = refused.resend_recovered_testnet_cancel(sink, kSpotCancelOriginalClientId, make_btcusdt_rules(), 4000, cfg);
        EXPECT_FALSE(held.prepared.acked());
        EXPECT_EQ(held.exchange.error, PrivateRestError::RateLimitFrozen);
        EXPECT_EQ(sink.frame_count(), frames);
        EXPECT_EQ(delete_count(), 1u);

        RestRateLimitFreeze over;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), over, &limiter);
        use_fixtures(client);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
        ASSERT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
        const auto resent = client.resend_recovered_testnet_cancel(sink, kSpotCancelOriginalClientId, make_btcusdt_rules(), 5000, cfg);
        EXPECT_TRUE(resent.prepared.acked());
        EXPECT_TRUE(resent.terminal.acked());
        EXPECT_EQ(delete_count(), 2u);
    }
}

// R-10: a locally refused reservation is NotSent, not Inconclusive. poll_once() counts every
// non-NotSent answer toward the UNKNOWN quarantine criterion, so under the old behaviour a
// throttled reconcile loop could quarantine an order it never even asked about.
TEST_F(BoundCredentialsFixture, QueryOrderExhaustedRateLimiterReturnsNotSentWithoutNetworkAttempt) {
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(0, 0, 0, 0, 0, 0));  // zero budget in every lane -- exhausted
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    // The clock is made fresh through the test hook, not by sync_clock(): sync_clock() is budgeted too now
    // (SAFE-01 slice 4), so against an exhausted tracker it would be refused before it could set the scene.
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);

    // No order-endpoint server is even started -- if query_order() attempted a network
    // call despite the exhausted budget, it would have nothing to connect to and this
    // test's own setup would be wrong, not just the assertion below.
    const auto expected = make_btcusdt_expectation("coid-rate-limited");
    EXPECT_EQ(client.query_order(expected).outcome, QueryOutcome::NotSent);
}

TEST_F(BoundCredentialsFixture, QueryOrderRateLimiterWithBudgetStillSendsRealRequest) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    hy::SpotRateLimitTracker limiter;
    ASSERT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));  // ample budget every lane
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    const auto expected = make_btcusdt_expectation("coid-rate-ok");
    hy::test_helpers::TlsResponseAcceptor order_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        R"({"symbol":"BTCUSDT","orderId":777,"clientOrderId":"coid-rate-ok",)"
        R"("price":"50000.12","origQty":"0.100000","executedQty":"0.050000",)"
        R"("cummulativeQuoteQty":"2500.00000000","status":"PARTIALLY_FILLED",)"
        R"("side":"BUY","type":"LIMIT","timeInForce":"GTC"})");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(order_server.port());

    EXPECT_EQ(client.query_order(expected, fetch_cfg).outcome, QueryOutcome::Found);
    EXPECT_EQ(order_server.requests().size(), 1u);  // budget was available -- real request sent
}

TEST_F(BoundCredentialsFixture, QueryOrderHttpErrorStatusIsInconclusiveNotFailure) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor error_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 429,
        R"({"code":-1003,"msg":"Too many requests"})");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(error_server.port());

    const auto expected = make_btcusdt_expectation("coid-http-error");
    // Never Rejected/"does not exist" -- collapses to the same Inconclusive as every other
    // untrustworthy outcome (L4 §6.1.2's exhaustive list). The request WAS sent (R-10): an
    // Inconclusive answer, unlike NotSent, counts toward the UNKNOWN quarantine criterion.
    EXPECT_EQ(client.query_order(expected, fetch_cfg).outcome, QueryOutcome::Inconclusive);
}

TEST_F(BoundCredentialsFixture, QueryOrderMalformedJsonIsInconclusive) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor bad_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, "not json");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(bad_server.port());

    const auto expected = make_btcusdt_expectation("coid-bad-json");
    EXPECT_EQ(client.query_order(expected, fetch_cfg).outcome, QueryOutcome::Inconclusive);
}

TEST(QueryOrderEntryGuards, NullCredentialsFoldsIntoNotSentWithoutNetworkAttempt) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), nullptr, freeze);
    const auto expected = make_btcusdt_expectation("coid-null-creds");
    EXPECT_EQ(client.query_order(expected).outcome, QueryOutcome::NotSent);
}

TEST_F(BoundCredentialsFixture, QueryOrderEmptyClientOrderIdAndEmptySymbolAreNotSentEither) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    auto no_coid = make_btcusdt_expectation("x");
    no_coid.client_order_id = {};
    EXPECT_EQ(client.query_order(no_coid).outcome, QueryOutcome::NotSent);
    auto no_symbol = make_btcusdt_expectation("coid-no-symbol");
    no_symbol.rules_snapshot_at_submit.symbol[0] = '\0';
    EXPECT_EQ(client.query_order(no_symbol).outcome, QueryOutcome::NotSent);
}

// --- query_order_adapter() -- production QueryPort::QueryFn wiring ---

TEST(QueryOrderAdapter, NullUserDataFoldsIntoNotSent) {
    OrderExpectation expected{};
    EXPECT_EQ(query_order_adapter(expected, nullptr).outcome, QueryOutcome::NotSent);
}

// --- BinancePrivateRestClient::submit_order() -- TODO 1A.3, network-layer ---

TEST_F(BoundCredentialsFixture, SubmitOrderFailsClosedWithoutPriorClockSync) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    const auto rules = make_btcusdt_rules();
    // No sync_clock() call -- must never attempt to sign or send anything.
    const auto resp = client.submit_order("coid-no-clock", 1, OrderSide::Buy, OrderType::Limit,
                                           5'000'012, 100'000, rules);
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError);
}

TEST_F(BoundCredentialsFixture, SubmitOrderRealSuccessPathSignsAndParses) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    const auto rules = make_btcusdt_rules();
    hy::test_helpers::TlsResponseAcceptor order_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        R"({"symbol":"BTCUSDT","orderId":888,"clientOrderId":"submit-net-001",)"
        R"("transactTime":1700000000000,"price":"50000.12","origQty":"0.100000",)"
        R"("executedQty":"0.050000","cummulativeQuoteQty":"2500.00000000",)"
        R"("status":"PARTIALLY_FILLED","side":"BUY","type":"LIMIT","timeInForce":"GTC"})");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(order_server.port());

    const auto resp = client.submit_order("submit-net-001", 1, OrderSide::Buy, OrderType::Limit,
                                           5'000'012, 100'000, rules, fetch_cfg);
    ASSERT_EQ(resp.outcome, SubmitOutcome::Accepted);
    EXPECT_EQ(resp.exchange_status, OrderState::PartialFill);
    EXPECT_EQ(resp.exchange_order_id, 888);
    EXPECT_EQ(resp.filled_qty_ticks, 50'000);
    EXPECT_EQ(resp.avg_fill_price_ticks, 5'000'000);

    const auto reqs = order_server.requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].target.substr(0, 14), "/api/v3/order?");
    EXPECT_EQ(reqs[0].api_key_header, kSyntheticApiKey);
    // §2.1's fixed construction: newClientOrderId/price/quantity/etc all present, timestamp
    // then signature always appended last, same shape query_order()'s own request-shape test
    // already pins for the GET side.
    EXPECT_NE(reqs[0].target.find("newClientOrderId=submit-net-001"), std::string::npos);
    EXPECT_NE(reqs[0].target.find("&timestamp="), std::string::npos);
    EXPECT_NE(reqs[0].target.find("&signature="), std::string::npos);
}

TEST_F(BoundCredentialsFixture, SubmitOrderHttpErrorStatusIsNetworkErrorNotRejected) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor error_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 400,
        R"({"code":-2010,"msg":"Account has insufficient balance"})");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(error_server.port());

    const auto rules = make_btcusdt_rules();
    // -2010 is NOT on spec §4.4.1's allowlist (it also answers a duplicate clientOrderId, where the order
    // may be live): it collapses to the same NetworkError every other untrustworthy outcome does, and the
    // orchestrator's Ambiguous->reconcile path resolves it via the GET /api/v3/order query_order().
    const auto resp = client.submit_order("coid-http-error", 1, OrderSide::Buy, OrderType::Limit,
                                           5'000'012, 100'000, rules, fetch_cfg);
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError);
}

TEST_F(BoundCredentialsFixture, SubmitOrderKeepsTheStatusAndTheExchangeCodeOfAnErrorAnswerForDisplayOnly) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);
    const auto rules = make_btcusdt_rules();

    EXPECT_EQ(client.last_submit_error().http_status, 0) << "nothing has been submitted yet";
    EXPECT_EQ(client.last_submit_error().exchange_code, 0);

    struct Case {
        int status;
        std::string body;
        std::int32_t code;
        const char* why;
        SubmitOutcome outcome;  // what the CLASSIFICATION says (spec §4.4.1), independent of the display fields
    };
    const std::string long_before_code = std::string(R"({"msg":")") + std::string(700, 'x') + R"(","code":-1013})";
    const Case cases[] = {
        {401, R"({"code":-2015,"msg":"Invalid API-key, IP, or permissions for action, request ip: 203.0.113.9"})", -2015, "no trading permission",
         SubmitOutcome::NetworkError},
        {400, R"({"code":-1013,"msg":"Filter failure: LOT_SIZE"})", -1013, "an allowlisted code on HTTP 400 is the one definite Rejected",
         SubmitOutcome::Rejected},
        {400, R"({"code":-2010,"msg":"Account has insufficient balance"})", -2010, "-2010 is the one the spec removed from the allowlist",
         SubmitOutcome::NetworkError},
        {400, R"({"msg":"order rejected","code":-1021})", -1021, "the code may come after the message", SubmitOutcome::NetworkError},
        {400, R"({"msg":"Filter failure","code":-1013})", -1013, "an allowlisted code that is NOT first is displayed but never classified by",
         SubmitOutcome::NetworkError},
        {403, "<html>blocked</html>", 0, "a body that is no JSON gives a status and no code", SubmitOutcome::NetworkError},
        {503, "", 0, "an empty body", SubmitOutcome::NetworkError},
        {418, R"({"code":-1003,"msg":"Way too many requests"})", -1003, "a ban", SubmitOutcome::NetworkError},
        {400, long_before_code, 0, "a code beyond the bounded capture is not read", SubmitOutcome::NetworkError},
    };
    // The ban gets a client of its own: it freezes the one it answers (L4 7.3), and no case after it would be sent.
    RestRateLimitFreeze banned_freeze;
    BinancePrivateRestClient banned_client(EnvironmentBinding::testnet(), make_creds(), banned_freeze);
    use_fixtures(banned_client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(banned_client);
    for (const auto& c : cases) {
        BinancePrivateRestClient& submitter = c.status == 418 ? banned_client : client;
        hy::test_helpers::TlsResponseAcceptor server(fixture_path("test_leaf_cert_testnet_host.pem"),
                                                     fixture_path("test_leaf_key_testnet_host.pem"), c.status, c.body);
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());
        const auto resp = submitter.submit_order("coid-detail", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000, rules, cfg);
        EXPECT_EQ(resp.outcome, c.outcome) << c.why;
        EXPECT_EQ(submitter.last_submit_error().http_status, c.status) << c.why;
        EXPECT_EQ(submitter.last_submit_error().exchange_code, c.code) << c.why;
    }

    // The detail describes the latest call only: one refused before anything is sent clears it.
    const auto refused = client.submit_order("coid-detail", 1, OrderSide::Buy, OrderType::Limit, 0, 100'000, rules);
    EXPECT_EQ(refused.outcome, SubmitOutcome::NetworkError);
    EXPECT_EQ(client.last_submit_error().http_status, 0);
    EXPECT_EQ(client.last_submit_error().exchange_code, 0);

    // And an accepted order leaves nothing behind.
    hy::test_helpers::TlsResponseAcceptor failing(fixture_path("test_leaf_cert_testnet_host.pem"),
                                                  fixture_path("test_leaf_key_testnet_host.pem"), 401, R"({"code":-2015})");
    PrivateRestConfig fail_cfg;
    fail_cfg.port = std::to_string(failing.port());
    ASSERT_EQ(client.submit_order("coid-detail", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000, rules, fail_cfg).outcome,
              SubmitOutcome::NetworkError);
    ASSERT_EQ(client.last_submit_error().http_status, 401);
    hy::test_helpers::TlsResponseAcceptor ok_server(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
        R"({"symbol":"BTCUSDT","orderId":888,"clientOrderId":"coid-detail","transactTime":1700000000000,"price":"50000.12",)"
        R"("origQty":"0.100000","executedQty":"0.000000","cummulativeQuoteQty":"0.00000000","status":"NEW","side":"BUY","type":"LIMIT","timeInForce":"GTC"})");
    PrivateRestConfig ok_cfg;
    ok_cfg.port = std::to_string(ok_server.port());
    EXPECT_EQ(client.submit_order("coid-detail", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000, rules, ok_cfg).outcome,
              SubmitOutcome::Accepted);
    EXPECT_EQ(client.last_submit_error().http_status, 0);
    EXPECT_EQ(client.last_submit_error().exchange_code, 0);
}

// --- Spec §4.4.1: the closed 400 allowlist, as pure functions and over the wire --------------------------------------------------------------

namespace {
constexpr std::int32_t kSpecAllowlist[] = {-1013, -1100, -1101, -1102, -1103, -1104, -1105, -1106, -1111, -1116, -1117, -1118, -1121};

static_assert(is_pre_engine_rejection_code(-1013) && is_pre_engine_rejection_code(-1121));
static_assert(!is_pre_engine_rejection_code(-2010) && !is_pre_engine_rejection_code(-1021) && !is_pre_engine_rejection_code(0));
static_assert(leading_error_code(R"({"code":-1013,"msg":"x"})") == -1013);
static_assert(classify_submit_http_failure(400, R"({"code":-1013})") == SubmitOutcome::Rejected);
static_assert(classify_submit_http_failure(401, R"({"code":-1013})") == SubmitOutcome::NetworkError);
}  // namespace

TEST(SubmitFailureClassification, TheAllowlistIsExactlyTheSpecsThirteenCodesAndNothingNear) {
    for (std::int32_t code = -3000; code <= 3000; ++code) {
        bool in_spec = false;
        for (const auto c : kSpecAllowlist) in_spec = in_spec || c == code;
        EXPECT_EQ(is_pre_engine_rejection_code(code), in_spec) << "code " << code;
    }
    EXPECT_FALSE(is_pre_engine_rejection_code(std::numeric_limits<std::int32_t>::min()));
    EXPECT_FALSE(is_pre_engine_rejection_code(std::numeric_limits<std::int32_t>::max()));
}

TEST(SubmitFailureClassification, TheCodeIsReadOnlyFromTheFrontOfACompactBodyAndOtherwiseNotAtAll) {
    struct Case {
        std::string body;
        std::int32_t code;
    };
    const Case cases[] = {
        {R"({"code":-1013,"msg":"Filter failure: LOT_SIZE"})", -1013},
        {R"({"code":-1013})", -1013},
        {R"({"code":-2010,"msg":"x"})", -2010},
        {R"({"code":0,"msg":"x"})", 0},
        {R"({"code":-0,"msg":"x"})", 0},
        {R"({"code":1013,"msg":"x"})", 1013},
        {R"({"code":-999999,"msg":"x"})", -999999},
        {R"({"msg":"x","code":-1013})", 0},                  // not first
        {R"( {"code":-1013})", 0},                           // whitespace before
        {R"({"code": -1013})", 0},                           // whitespace inside
        {R"({"code":"-1013"})", 0},                          // quoted
        {R"({"code":-1013.5})", 0},                          // fraction
        {R"({"code":-1013x})", 0},                           // trailing junk
        {R"({"code":-01013})", 0},                           // leading zero
        {R"({"code":-1000000})", 0},                         // seven digits
        {R"({"code":--1013})", 0},
        {R"({"code":+1013})", 0},
        {R"({"code":})", 0},
        {R"({"code":-})", 0},
        {R"({"code":-1013)", 0},                             // ends inside the number
        {R"({"msg":"{\"code\":-1013}"})", 0},              // a code quoted inside the message
        {R"({"data":{"code":-1013}})", 0},                   // nested
        {R"([{"code":-1013}])", 0},
        {"", 0},
        {"<html>400</html>", 0},
    };
    for (const auto& c : cases) EXPECT_EQ(leading_error_code(c.body), c.code) << c.body;
}

TEST(SubmitFailureClassification, OnlyHttp400WithAnAllowlistedCodeIsRejectedWhateverTheStatusOrTheBody) {
    for (unsigned status = 0; status <= 700; ++status) {
        for (const auto code : kSpecAllowlist) {
            const std::string body = R"({"code":)" + std::to_string(code) + R"(,"msg":"x"})";
            EXPECT_EQ(classify_submit_http_failure(static_cast<std::uint16_t>(status), body),
                      status == 400 ? SubmitOutcome::Rejected : SubmitOutcome::NetworkError)
                << "status " << status << " code " << code;
        }
    }
    const char* const not_allowlisted[] = {R"({"code":-2010,"msg":"x"})", R"({"code":-1021,"msg":"x"})", R"({"code":-1003,"msg":"x"})",
                                           R"({"code":-1000,"msg":"x"})", R"({"code":-1112,"msg":"x"})", R"({"code":-1120,"msg":"x"})",
                                           R"({"code":-1122,"msg":"x"})", R"({"code":-2011,"msg":"x"})", R"({"msg":"x"})", "", "{}"};
    for (const auto* body : not_allowlisted) {
        EXPECT_EQ(classify_submit_http_failure(400, body), SubmitOutcome::NetworkError) << body;
    }
}

TEST_F(BoundCredentialsFixture, SubmitOrderIsRejectedOnlyForHttp400WithAnAllowlistedCodeFirstInTheBody) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);
    const auto rules = make_btcusdt_rules();

    const auto submit_with = [&rules](BinancePrivateRestClient& submitter, int status, const std::string& body) {
        hy::test_helpers::TlsResponseAcceptor server(fixture_path("test_leaf_cert_testnet_host.pem"),
                                                     fixture_path("test_leaf_key_testnet_host.pem"), status, body);
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());
        return submitter.submit_order("coid-allowlist", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000, rules, cfg);
    };
    const auto submit = [&](int status, const std::string& body) { return submit_with(client, status, body); };

    for (const auto code : kSpecAllowlist) {
        const auto resp = submit(400, R"({"code":)" + std::to_string(code) + R"(,"msg":"rejected before the engine"})");
        EXPECT_EQ(resp.outcome, SubmitOutcome::Rejected) << "code " << code;
        EXPECT_EQ(resp.error_code, code) << "the exchange's code is what the audit frame records";
        EXPECT_EQ(resp.exchange_order_id, 0);
        EXPECT_EQ(client.last_submit_error().http_status, 400);
        EXPECT_EQ(client.last_submit_error().exchange_code, code);
    }

    // The same allowlisted body on any other status is NOT a definite rejection. A client per status: 418 and 429 freeze the one they answer (L4 7.3).
    for (const int status : {401, 403, 404, 405, 409, 418, 429, 500, 502, 503, 504}) {
        RestRateLimitFreeze own_freeze;
        BinancePrivateRestClient own_client(EnvironmentBinding::testnet(), make_creds(), own_freeze);
        use_fixtures(own_client);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(own_client);
        EXPECT_EQ(submit_with(own_client, status, R"({"code":-1013,"msg":"Filter failure"})").outcome, SubmitOutcome::NetworkError)
            << "status " << status;
    }
    // HTTP 400 with a code that is not on the list, or that is not readable as the leading code, stays Ambiguous.
    const std::string bodies[] = {
        R"({"code":-2010,"msg":"Account has insufficient balance"})",
        R"({"code":-1021,"msg":"Timestamp outside of the recvWindow"})",
        R"({"code":-1003,"msg":"Too many requests"})",
        R"({"code":-1112,"msg":"No orders on book for symbol"})",
        R"({"msg":"Filter failure","code":-1013})",
        R"({"code":"-1013","msg":"x"})",
        R"({"msg":"{\"code\":-1013}"})",
        R"( {"code":-1013})",
        "<html>400 Bad Request</html>",
        "",
    };
    for (const auto& body : bodies) {
        EXPECT_EQ(submit(400, body).outcome, SubmitOutcome::NetworkError) << body;
    }
}

TEST_F(BoundCredentialsFixture, SubmitOrderMalformedJsonIsNetworkError) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor bad_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, "not json");
    PrivateRestConfig fetch_cfg;
    fetch_cfg.port = std::to_string(bad_server.port());

    const auto rules = make_btcusdt_rules();
    const auto resp = client.submit_order("coid-bad-json", 1, OrderSide::Buy, OrderType::Limit,
                                           5'000'012, 100'000, rules, fetch_cfg);
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError);
}

TEST(SubmitOrderEntryGuards, NullCredentialsFoldsIntoNetworkErrorWithoutNetworkAttempt) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), nullptr, freeze);
    const auto rules = make_btcusdt_rules();
    const auto resp = client.submit_order("coid-null-creds", 1, OrderSide::Buy, OrderType::Limit,
                                           5'000'012, 100'000, rules);
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError);
}

TEST(SubmitOrderEntryGuards, NonPositivePriceOrQtyRejected) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), nullptr, freeze);
    const auto rules = make_btcusdt_rules();
    EXPECT_EQ(client.submit_order("coid-a", 1, OrderSide::Buy, OrderType::Limit, 0, 100'000, rules)
                  .outcome,
              SubmitOutcome::NetworkError);
    EXPECT_EQ(client.submit_order("coid-b", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 0, rules)
                  .outcome,
              SubmitOutcome::NetworkError);
}

// --- submit_order_adapter() -- production SubmitPort::SubmitFn wiring ---

TEST(SubmitOrderAdapter, NullUserDataFoldsIntoNetworkError) {
    const auto rules = make_btcusdt_rules();
    const auto resp = submit_order_adapter("coid", 1, OrderSide::Buy, OrderType::Limit, 5'000'012,
                                            100'000, rules, nullptr);
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError);
}

TEST(SubmitOrderAdapter, NullClientOrderIdFoldsIntoNetworkError) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), nullptr, freeze);
    const auto rules = make_btcusdt_rules();
    const auto resp = submit_order_adapter(nullptr, 1, OrderSide::Buy, OrderType::Limit,
                                            5'000'012, 100'000, rules, &client);
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError);
}

// --- BinancePrivateRestClient::fetch_exchange_info() -- §5, network-layer ---

TEST_F(BoundCredentialsFixture, FetchExchangeInfoRealSuccessPathParsesAndUsesNoApiKey) {
    constexpr std::string_view body = R"({
        "serverTime": 1700000000000,
        "symbols": [
            {
                "symbol": "BTCUSDT",
                "status": "TRADING",
                "quoteAssetPrecision": 8,
                "filters": [
                    {"filterType": "PRICE_FILTER", "minPrice": "0.01000000",
                     "maxPrice": "1000000.00000000", "tickSize": "0.01000000"},
                    {"filterType": "LOT_SIZE", "minQty": "0.00001000",
                     "maxQty": "9000.00000000", "stepSize": "0.00001000"},
                    {"filterType": "MIN_NOTIONAL", "minNotional": "10.00000000"},
                    {"filterType": "MAX_NUM_ORDERS", "maxNumOrders": 200}
                ]
            },
            {
                "symbol": "ETHUSDT",
                "status": "TRADING",
                "quoteAssetPrecision": 8,
                "filters": [
                    {"filterType": "PRICE_FILTER", "minPrice": "0.01000000",
                     "maxPrice": "100000.00000000", "tickSize": "0.01000000"},
                    {"filterType": "LOT_SIZE", "minQty": "0.00010000",
                     "maxQty": "9000.00000000", "stepSize": "0.00010000"},
                    {"filterType": "NOTIONAL", "minNotional": "5.00000000"}
                ]
            }
        ]
    })";
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, std::string(body));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);

    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    hy::ParsedExchangeInfo out{};
    const std::string_view symbols[] = {"BTCUSDT", "ETHUSDT"};
    ASSERT_EQ(client.fetch_exchange_info(out, symbols, cfg), PrivateRestError::None);
    EXPECT_EQ(out.server_time_ms, 1700000000000);
    ASSERT_EQ(out.symbol_count, 2u);
    EXPECT_EQ(std::string_view(out.symbols[0].symbol), "BTCUSDT");
    EXPECT_EQ(out.symbols[0].min_notional_ticks, 1000000000);
    EXPECT_EQ(std::string_view(out.symbols[1].symbol), "ETHUSDT");
    EXPECT_EQ(out.symbols[1].min_notional_ticks, 500000000);

    const auto reqs = server.requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].target,
              "/api/v3/exchangeInfo?symbols=%5B%22BTCUSDT%22%2C%22ETHUSDT%22%5D");
    EXPECT_TRUE(reqs[0].api_key_header.empty());  // §5 is unauthenticated -- no signing header,
                                                   // same posture as §3's /time
}

TEST_F(BoundCredentialsFixture, FetchExchangeInfoSingleSymbolUsesShortFormTarget) {
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        R"({"serverTime":1700000000000,"symbols":[]})");
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);

    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    hy::ParsedExchangeInfo out{};
    const std::string_view symbols[] = {"BTCUSDT"};
    ASSERT_EQ(client.fetch_exchange_info(out, symbols, cfg), PrivateRestError::None);

    const auto reqs = server.requests();
    ASSERT_EQ(reqs.size(), 1u);
    EXPECT_EQ(reqs[0].target, "/api/v3/exchangeInfo?symbol=BTCUSDT");
}

TEST_F(BoundCredentialsFixture, FetchExchangeInfoInvalidSymbolFailsClosedWithoutNetworkAttempt) {
    // No TlsResponseAcceptor at all -- build_exchange_info_target() must reject this before any
    // connection is even attempted.
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_plain_fixtures(client);
    PrivateRestConfig cfg;

    hy::ParsedExchangeInfo out{};
    out.symbol_count = 7;  // sentinel
    const std::string_view symbols[] = {"not-a-valid-symbol"};
    EXPECT_EQ(client.fetch_exchange_info(out, symbols, cfg), PrivateRestError::InvalidConfig);
    EXPECT_EQ(out.symbol_count, 7u);  // untouched
}

TEST_F(BoundCredentialsFixture, FetchExchangeInfoHttpErrorStatusRejected) {
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 503, R"({"msg":"unavailable"})");
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);

    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    hy::ParsedExchangeInfo out{};
    out.symbol_count = 7;  // sentinel
    const std::string_view symbols[] = {"BTCUSDT"};
    EXPECT_EQ(client.fetch_exchange_info(out, symbols, cfg), PrivateRestError::HttpStatus);
    EXPECT_EQ(out.symbol_count, 7u);  // untouched
}

// --- SAFE-01 slice 1 (audit P2-001 / P2-002) ---

// P2-002: fetch_account() was the one public method that went straight to `*creds_`. With a fresh
// clock the unguarded code gets past the clock gate and dereferences the null pointer: a crash, not
// an assertion failure -- which is exactly the point of reaching it.
TEST(FetchAccountEntryGuards, NullCredentialsFailsClosedEvenWithAFreshClock) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), nullptr, freeze);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    AccountSnapshot out = sentinel_snapshot(1);
    EXPECT_EQ(client.fetch_account(out), PrivateRestError::SigningFailed);
    expect_sentinel_untouched(out, 1);  // out must be left untouched on every failure path
}

TEST(FetchAccountEntryGuards, NullCredentialsFailsClosedWithAUidToo) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), nullptr, freeze);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    AccountSnapshot out = sentinel_snapshot(1);
    std::uint64_t uid = 4242;
    EXPECT_EQ(client.fetch_account(out, uid), PrivateRestError::SigningFailed);
    expect_sentinel_untouched(out, 1);
    EXPECT_EQ(uid, 4242U) << "the uid is left untouched on every failure path too";
}

namespace {

// A binding whose allowlist does not contain the host it is bound to: the only way to show that a
// client consults the transport policy before it touches the network.
EnvironmentBinding blocked_testnet_binding() {
    hy::EndpointAllowlist al{};
    al.hosts[0] = "not-the-bound-host.example";
    al.count = 1;
    return hy::EnvironmentBindingTestHooks::with_allowlist(EnvironmentBinding::testnet(), al);
}

// A local TLS responder that records every request, plus a client with a fresh clock and real
// (synthetic) credentials: whatever the policy check lets through shows up as a recorded request,
// and the clock gate no longer hides a missing check behind a ClockNotFresh result.
class BlockedEndpointFixture : public BoundCredentialsFixture {
protected:
    hy::test_helpers::TlsResponseAcceptor server_{fixture_path("test_leaf_cert_testnet_host.pem"),
                                                  fixture_path("test_leaf_key_testnet_host.pem"),
                                                  200, hy::test_helpers::current_server_time_body()};
    PrivateRestConfig cfg_;
    RestRateLimitFreeze freeze_;
    std::unique_ptr<BinancePrivateRestClient> client_;

    void SetUp() override {
        BoundCredentialsFixture::SetUp();
        cfg_.port = std::to_string(server_.port());
        client_ = std::make_unique<BinancePrivateRestClient>(blocked_testnet_binding(), make_creds(), freeze_);
        use_fixtures(*client_);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(*client_);
    }
};

}  // namespace

TEST_F(BlockedEndpointFixture, SyncClockIsRefusedBeforeAnyNetworkAttempt) {
    EXPECT_EQ(client_->sync_clock(cfg_), PrivateRestError::InvalidConfig);
    EXPECT_TRUE(server_.requests().empty());
}

TEST_F(BlockedEndpointFixture, FetchAccountIsRefusedBeforeAnyNetworkAttempt) {
    AccountSnapshot out{};
    EXPECT_EQ(client_->fetch_account(out, cfg_), PrivateRestError::InvalidConfig);
    EXPECT_TRUE(server_.requests().empty());
}

TEST_F(BlockedEndpointFixture, FetchExchangeInfoIsRefusedBeforeAnyNetworkAttempt) {
    hy::ParsedExchangeInfo info{};
    const std::string_view symbols[] = {"BTCUSDT"};
    EXPECT_EQ(client_->fetch_exchange_info(info, symbols, cfg_), PrivateRestError::InvalidConfig);
    EXPECT_TRUE(server_.requests().empty());
}

TEST_F(BlockedEndpointFixture, QueryOrderIsNotSentAndNothingReachesTheNetwork) {
    const auto expected = make_btcusdt_expectation("coid-blocked-endpoint");
    EXPECT_EQ(client_->query_order(expected, cfg_).outcome, QueryOutcome::NotSent);
    EXPECT_TRUE(server_.requests().empty());
}

TEST_F(BlockedEndpointFixture, SubmitOrderIsRefusedAndNothingReachesTheNetwork) {
    const auto rules = make_btcusdt_rules();
    const auto resp = client_->submit_order("coid-blocked-endpoint", 1, OrderSide::Buy, OrderType::Limit,
                                             5'000'012, 100'000, rules, cfg_);
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError);
    EXPECT_TRUE(server_.requests().empty());
}

// The control: the genuine binding passes its own check, so the tests above are not passing
// because the whole client is broken.
TEST_F(BlockedEndpointFixture, TheGenuineBindingStillReachesTheNetwork) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    EXPECT_EQ(client.sync_clock(cfg_), PrivateRestError::None);
    EXPECT_EQ(server_.requests().size(), 1u);
}

// ============================================================================================================
// SAFE-01 slice 4 (blueprint SAFE-01: clock-offset magnitude check, rate-limit accounting, typed permits)
// ============================================================================================================

// --- sync_clock(): an offset beyond the bound environment's recv window is never published ---
//
// The fixture answers with serverTime = (local time when it was built) + delta, so the real offset the client
// measures is delta minus a few milliseconds of build-to-request latency and half the loopback round trip.
// The testnet and production bindings both carry recv_window_ms = 5000; every delta below keeps at least 2 s of
// margin to that boundary.

namespace {

using hy::test_helpers::server_time_body_offset_by;

}  // namespace

TEST_F(BoundCredentialsFixture, SyncClockPublishesAnOffsetInsideTheRecvWindowEvenWhenItIsLargish) {
    for (const std::int64_t delta : {std::int64_t{0}, std::int64_t{3000}, std::int64_t{-3000}}) {
        hy::test_helpers::TlsResponseAcceptor server(
            fixture_path("test_leaf_cert_testnet_host.pem"),
            fixture_path("test_leaf_key_testnet_host.pem"), 200, server_time_body_offset_by(delta));
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
        use_fixtures(client);
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());

        ASSERT_EQ(client.sync_clock(cfg), PrivateRestError::None) << "delta=" << delta;
        const ClockOffsetSnapshot snap = client.clock_publisher().load();
        EXPECT_NE(snap.seq, 0u) << delta;
        EXPECT_TRUE(is_snapshot_fresh(snap, fetch_clock_pair())) << delta;
        // the measured offset is the injected one, give or take scheduling noise
        EXPECT_GT(snap.offset_ms, delta - 1500) << delta;
        EXPECT_LT(snap.offset_ms, delta + 1500) << delta;
    }
}

TEST_F(BoundCredentialsFixture, SyncClockRefusesAnOffsetBeyondTheRecvWindowAndPublishesNothing) {
    for (const std::int64_t delta : {std::int64_t{8000}, std::int64_t{-8000}, std::int64_t{3'600'000},
                                     std::int64_t{-86'400'000}}) {
        hy::test_helpers::TlsResponseAcceptor server(
            fixture_path("test_leaf_cert_testnet_host.pem"),
            fixture_path("test_leaf_key_testnet_host.pem"), 200, server_time_body_offset_by(delta));
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
        use_fixtures(client);
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());

        EXPECT_EQ(client.sync_clock(cfg), PrivateRestError::ClockSkewTooLarge) << "delta=" << delta;
        EXPECT_EQ(server.requests().size(), 1u) << "the request itself was made: the refusal is about the answer";
        const ClockOffsetSnapshot snap = client.clock_publisher().load();
        EXPECT_EQ(snap.seq, 0u) << "nothing may be published (delta=" << delta << ")";
        EXPECT_FALSE(is_snapshot_fresh(snap, fetch_clock_pair())) << delta;
    }
}

TEST_F(BoundCredentialsFixture, ARefusedSyncLeavesThePreviouslyPublishedSnapshotInPlace) {
    hy::test_helpers::TlsResponseAcceptor good(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, server_time_body_offset_by(0));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig good_cfg;
    good_cfg.port = std::to_string(good.port());
    ASSERT_EQ(client.sync_clock(good_cfg), PrivateRestError::None);
    const ClockOffsetSnapshot before = client.clock_publisher().load();
    ASSERT_NE(before.seq, 0u);

    hy::test_helpers::TlsResponseAcceptor wild(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, server_time_body_offset_by(3'600'000));
    PrivateRestConfig wild_cfg;
    wild_cfg.port = std::to_string(wild.port());
    EXPECT_EQ(client.sync_clock(wild_cfg), PrivateRestError::ClockSkewTooLarge);

    const ClockOffsetSnapshot after = client.clock_publisher().load();
    EXPECT_EQ(after.seq, before.seq) << "a refused offset must not be published over a good one";
    EXPECT_EQ(after.offset_ms, before.offset_ms);
    EXPECT_TRUE(is_snapshot_fresh(after, fetch_clock_pair()));
}

// FI-015 / FI-040 end to end. An exchange clock an hour away from ours is refused at the source and nothing is
// published, so every signed call that follows finds no fresh clock and is not sent -- the order included. A server
// that would happily answer anything is listening the whole time; it must not see a single request.
TEST_F(BoundCredentialsFixture, ARefusedOffsetLeavesEverySignedCallFailingClosedWithoutANetworkAttempt) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, server_time_body_offset_by(3'600'000));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::ClockSkewTooLarge);

    hy::test_helpers::TlsResponseAcceptor signed_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        R"({"symbol":"BTCUSDT","orderId":999,"clientOrderId":"coid-skew","transactTime":1700000000000,)"
        R"("price":"50000.12","origQty":"0.100000","executedQty":"0.000000",)"
        R"("cummulativeQuoteQty":"0.00000000","status":"NEW","side":"BUY","type":"LIMIT",)"
        R"("timeInForce":"GTC"})");
    PrivateRestConfig cfg;
    cfg.port = std::to_string(signed_server.port());

    AccountSnapshot account;
    EXPECT_EQ(client.fetch_account(account, cfg), PrivateRestError::ClockNotFresh);
    EXPECT_EQ(client.query_order(make_btcusdt_expectation("coid-skew"), cfg).outcome, QueryOutcome::NotSent);
    const auto rules = make_btcusdt_rules();
    EXPECT_EQ(client.submit_order("coid-skew", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000, rules, cfg)
                  .outcome,
              SubmitOutcome::NetworkError);
    EXPECT_TRUE(signed_server.requests().empty()) << "not one byte may have been sent";
}

// --- the local rate-limit budget: every network method of the client is counted, on the Reconciliation lane ---
//
// The tracker's Reconciliation lane is sized so it holds exactly K calls of the method under test (the lane is
// floor(weight_limit * 10 / 100) weight; raw requests and ORDERS are ample). The method is called until the lane
// refuses it: the K successes prove the weight charged, the (K+1)-th call proves the refusal, the server's request
// count proves the refused call never reached the network, and the Strategy lane staying open proves the lane.

namespace {

class BudgetedClientFixture : public BoundCredentialsFixture {
protected:
    hy::SpotRateLimitTracker tracker_;
    std::unique_ptr<hy::test_helpers::TlsResponseAcceptor> server_;
    RestRateLimitFreeze freeze_;
    std::unique_ptr<BinancePrivateRestClient> client_;
    PrivateRestConfig cfg_;

    // The Reconciliation lane holds `lane_weight` of weight. The clock is made fresh through the test hook for
    // the signed methods (sync_clock() itself is budgeted, and is under test in its own case below).
    void wire(std::uint32_t lane_weight, std::string body) {
        EXPECT_TRUE(tracker_.configure(lane_weight * 10, 0, 100'000, 0, 100'000, 0));
        server_ = std::make_unique<hy::test_helpers::TlsResponseAcceptor>(
            fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
            std::move(body));
        cfg_.port = std::to_string(server_->port());
        client_ = std::make_unique<BinancePrivateRestClient>(EnvironmentBinding::testnet(), make_creds(), freeze_, &tracker_);
        use_fixtures(*client_);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(*client_);
    }

    bool reconciliation_lane_open() const {
        return tracker_.can_send_order(hy::RateLimitLane::Reconciliation, 1);
    }
    bool strategy_lane_open() const { return tracker_.can_send_order(hy::RateLimitLane::Strategy, 1); }
    bool emergency_lane_open() const { return tracker_.can_send_order(hy::RateLimitLane::Emergency, 1); }
};

}  // namespace

TEST_F(BudgetedClientFixture, SyncClockChargesOneWeight) {
    wire(3, hy::test_helpers::current_server_time_body());
    for (int i = 0; i < 3; ++i) EXPECT_EQ(client_->sync_clock(cfg_), PrivateRestError::None) << i;
    EXPECT_EQ(server_->requests().size(), 3u);
    EXPECT_FALSE(reconciliation_lane_open());
    EXPECT_EQ(client_->sync_clock(cfg_), PrivateRestError::RateLimitExhausted);
    EXPECT_EQ(server_->requests().size(), 3u) << "the refused call must not reach the network";
    EXPECT_TRUE(strategy_lane_open());
    EXPECT_TRUE(emergency_lane_open());
}

TEST_F(BudgetedClientFixture, FetchAccountChargesTwentyWeight) {
    wire(40, R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1.5","locked":"0.5"}]})");
    hy::AccountSnapshot out;
    for (int i = 0; i < 2; ++i) EXPECT_EQ(client_->fetch_account(out, cfg_), PrivateRestError::None) << i;
    EXPECT_EQ(server_->requests().size(), 2u);
    EXPECT_EQ(client_->fetch_account(out, cfg_), PrivateRestError::RateLimitExhausted);
    EXPECT_EQ(server_->requests().size(), 2u);
    EXPECT_TRUE(strategy_lane_open());
}

TEST_F(BudgetedClientFixture, FetchExchangeInfoChargesTwentyWeight) {
    // the body need not be a usable exchangeInfo: what is counted is the request, not what it answers
    wire(40, R"({"serverTime":1700000000000,"symbols":[]})");
    hy::ParsedExchangeInfo out;
    const std::string_view syms[] = {"BTCUSDT"};
    for (int i = 0; i < 2; ++i) {
        EXPECT_NE(client_->fetch_exchange_info(out, syms, cfg_), PrivateRestError::RateLimitExhausted) << i;
    }
    EXPECT_EQ(server_->requests().size(), 2u);
    EXPECT_EQ(client_->fetch_exchange_info(out, syms, cfg_), PrivateRestError::RateLimitExhausted);
    EXPECT_EQ(server_->requests().size(), 2u);
    EXPECT_TRUE(strategy_lane_open());
}

TEST_F(BudgetedClientFixture, QueryOrderChargesFourWeightAndIsNotSentWhenRefused) {
    wire(4, R"({"symbol":"BTCUSDT","orderId":777,"clientOrderId":"coid-budget",)"
            R"("price":"50000.12","origQty":"0.100000","executedQty":"0.050000",)"
            R"("cummulativeQuoteQty":"2500.00000000","status":"PARTIALLY_FILLED",)"
            R"("side":"BUY","type":"LIMIT","timeInForce":"GTC"})");
    const auto expected = make_btcusdt_expectation("coid-budget");
    EXPECT_EQ(client_->query_order(expected, cfg_).outcome, QueryOutcome::Found);
    EXPECT_EQ(server_->requests().size(), 1u);
    EXPECT_EQ(client_->query_order(expected, cfg_).outcome, QueryOutcome::NotSent);
    EXPECT_EQ(server_->requests().size(), 1u);
    EXPECT_TRUE(strategy_lane_open());
}

TEST_F(BudgetedClientFixture, AnExhaustedBudgetRefusesEveryMethodBeforeAnyNetworkAttempt) {
    wire(0, hy::test_helpers::current_server_time_body());  // no weight in any lane
    hy::AccountSnapshot account;
    hy::ParsedExchangeInfo info;
    const std::string_view syms[] = {"BTCUSDT"};
    EXPECT_EQ(client_->sync_clock(cfg_), PrivateRestError::RateLimitExhausted);
    EXPECT_EQ(client_->fetch_account(account, cfg_), PrivateRestError::RateLimitExhausted);
    EXPECT_EQ(client_->fetch_exchange_info(info, syms, cfg_), PrivateRestError::RateLimitExhausted);
    EXPECT_EQ(client_->query_order(make_btcusdt_expectation("coid-none"), cfg_).outcome, QueryOutcome::NotSent);
    EXPECT_TRUE(server_->requests().empty()) << "not one byte may have been sent";
}

TEST_F(BudgetedClientFixture, SubmitOrderIsCountedByTheOrchestratorNotByTheClient) {
    // POST /api/v3/order: the order orchestrator reserves weight, raw request and ORDERS under the Strategy lane at
    // Gate 12c before it calls the submit port, so the client must not charge it a second time. wire(1) lays the
    // tracker out as Strategy 8 / Reconciliation 1 / Emergency 1 of weight: any charge the client made, to any lane,
    // would show as a lane that can no longer take its full capacity.
    wire(1, R"({"symbol":"BTCUSDT","orderId":888,"clientOrderId":"coid-submit-budget",)"
            R"("transactTime":1700000000000,"price":"50000.12","origQty":"0.100000",)"
            R"("executedQty":"0.000000","cummulativeQuoteQty":"0.00000000",)"
            R"("status":"NEW","side":"BUY","type":"LIMIT","timeInForce":"GTC"})");
    const auto rules = make_btcusdt_rules();
    const auto resp = client_->submit_order("coid-submit-budget", 1, OrderSide::Buy, OrderType::Limit, 5'000'012,
                                            100'000, rules, cfg_);
    EXPECT_EQ(resp.outcome, SubmitOutcome::Accepted);
    EXPECT_EQ(server_->requests().size(), 1u);
    EXPECT_TRUE(tracker_.can_send_order(hy::RateLimitLane::Strategy, 8)) << "the Strategy lane was charged";
    EXPECT_TRUE(tracker_.can_send_order(hy::RateLimitLane::Reconciliation, 1)) << "the Reconciliation lane was charged";
    EXPECT_TRUE(tracker_.can_send_order(hy::RateLimitLane::Emergency, 1)) << "the Emergency lane was charged";
}

// The reservation comes after every local check that can still refuse the call: the endpoint check for all of
// them, the clock gate for the signed ones. A blocked host or a stale clock, retried in a loop, must not drain the
// budget of calls that would really go out.
TEST_F(BudgetedClientFixture, ACallThatFailsClosedBeforeTheNetworkCostsNothing) {
    wire(20, "{}");  // the Reconciliation lane holds exactly 20 weight; raw requests and ORDERS are ample
    {
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient blocked(blocked_testnet_binding(), make_creds(), freeze, &tracker_);
        use_fixtures(blocked);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(blocked);
        hy::AccountSnapshot account;
        hy::ParsedExchangeInfo info;
        const std::string_view syms[] = {"BTCUSDT"};
        EXPECT_EQ(blocked.sync_clock(cfg_), PrivateRestError::InvalidConfig);
        EXPECT_EQ(blocked.fetch_account(account, cfg_), PrivateRestError::InvalidConfig);
        EXPECT_EQ(blocked.fetch_exchange_info(info, syms, cfg_), PrivateRestError::InvalidConfig);
        EXPECT_EQ(blocked.query_order(make_btcusdt_expectation("coid-blocked"), cfg_).outcome,
                  QueryOutcome::NotSent);
    }
    {
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient stale(EnvironmentBinding::testnet(), make_creds(), freeze, &tracker_);
        use_fixtures(stale);  // no fresh clock was ever published for this one
        hy::AccountSnapshot account;
        EXPECT_EQ(stale.fetch_account(account, cfg_), PrivateRestError::ClockNotFresh);
        EXPECT_EQ(stale.query_order(make_btcusdt_expectation("coid-stale"), cfg_).outcome, QueryOutcome::NotSent);
    }
    EXPECT_TRUE(tracker_.can_send_order(hy::RateLimitLane::Reconciliation, 20))
        << "a call that never left the process was charged to the budget";
    EXPECT_TRUE(server_->requests().empty());
}

TEST_F(BoundCredentialsFixture, AClientWithoutATrackerIsNotCountedAndNotRefused) {
    // the pre-H1 default, unchanged: no tracker wired in means no local rate-limit awareness (explicitly
    // Unaccounted in the permit), and the existing success-path tests above are all this shape
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    for (int i = 0; i < 50; ++i) {
        // A fresh responder per call: its body carries the time of its own construction. One responder for all 50
        // calls would fall further behind the local clock with every (slow, under a sanitizer) TLS round trip and
        // end up outside the recv window, which sync_clock() now refuses.
        hy::test_helpers::TlsResponseAcceptor server(
            fixture_path("test_leaf_cert_testnet_host.pem"),
            fixture_path("test_leaf_key_testnet_host.pem"), 200, hy::test_helpers::current_server_time_body());
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());
        ASSERT_EQ(client.sync_clock(cfg), PrivateRestError::None) << i;
        EXPECT_EQ(server.requests().size(), 1u) << i;
    }
}

// ============================================================================================================
// SAFE-01 slice 5 (audit FI-037): every answer is read under the cap of its kind, and the policy ceiling bounds them all
// ============================================================================================================
//
// The parser limit comes out of the EndpointPermit (transport_policy.hpp::response_cap_bytes, clamped by
// TransportPolicy::max_response_bytes), so the number is the same wherever a request is made from. Each test serves
// an answer that is VALID JSON padded with blanks to an exact size: whatever the client makes of the padded answer,
// a refusal at the read stage can only be about its size. The over-cap answer is one byte more than the cap.

namespace {

std::string padded_to(std::string body, std::size_t total) {
    body.resize(total, ' ');  // every caller passes a body shorter than `total`
    return body;
}

constexpr const char* kPaddedAccountBody =
    R"({"canTrade":true,"balances":[{"asset":"BTC","free":"1.5","locked":"0.5"}]})";
constexpr const char* kPaddedExchangeInfoBody = R"({"serverTime":1700000000000,"symbols":[]})";

}  // namespace

TEST_F(BoundCredentialsFixture, TheServerTimeAnswerIsReadUpToItsCapAndNotOneByteMore) {
    constexpr std::size_t kCap = 64 * 1024;
    for (const std::size_t total : {kCap, kCap + 1}) {
        hy::test_helpers::TlsResponseAcceptor server(
            fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
            padded_to(hy::test_helpers::current_server_time_body(), total));
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
        use_fixtures(client);
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());
        EXPECT_EQ(client.sync_clock(cfg), total == kCap ? PrivateRestError::None : PrivateRestError::Read) << total;
    }
}

TEST_F(BoundCredentialsFixture, ASignedAnswerIsReadUpToItsCapAndNotOneByteMore) {
    constexpr std::size_t kCap = 256 * 1024;
    for (const std::size_t total : {kCap, kCap + 1}) {
        hy::test_helpers::TlsResponseAcceptor server(
            fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
            padded_to(kPaddedAccountBody, total));
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
        use_fixtures(client);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());
        AccountSnapshot out;
        EXPECT_EQ(client.fetch_account(out, cfg), total == kCap ? PrivateRestError::None : PrivateRestError::Read)
            << total;
    }
}

TEST_F(BoundCredentialsFixture, TheExchangeInfoAnswerIsReadUpToOneMiBAndNotOneByteMore) {
    // 4 MiB until slice 5; a filtered call (fewer than kMaxSymbols symbols, about 3 KiB each) never gets near it.
    constexpr std::size_t kCap = 1024 * 1024;
    const std::string_view symbols[] = {"BTCUSDT"};
    for (const std::size_t total : {kCap, kCap + 1}) {
        hy::test_helpers::TlsResponseAcceptor server(
            fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
            padded_to(kPaddedExchangeInfoBody, total));
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
        use_fixtures(client);
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());
        hy::ParsedExchangeInfo info;
        const PrivateRestError err = client.fetch_exchange_info(info, symbols, cfg);
        if (total == kCap) {
            EXPECT_NE(err, PrivateRestError::Read) << "the answer was read in full, whatever is made of an empty list";
            EXPECT_EQ(server.requests().size(), 1u);
        } else {
            EXPECT_EQ(err, PrivateRestError::Read);
        }
    }
}

TEST_F(BoundCredentialsFixture, ThePolicyCeilingBoundsTheReadBelowTheCapOfTheKind) {
    constexpr std::size_t kCeiling = 2048;  // far below the 64 KiB cap of the server-time kind
    const EnvironmentBinding tight =
        hy::EnvironmentBindingTestHooks::with_max_response_bytes(EnvironmentBinding::testnet(), kCeiling);
    for (const std::size_t total : {kCeiling, kCeiling + 1}) {
        hy::test_helpers::TlsResponseAcceptor server(
            fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
            padded_to(hy::test_helpers::current_server_time_body(), total));
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(tight, make_creds(), freeze);
        use_fixtures(client);
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());
        EXPECT_EQ(client.sync_clock(cfg), total == kCeiling ? PrivateRestError::None : PrivateRestError::Read)
            << total;
    }
    // The control: the very answer the tight policy refused is read under the untouched one -- it is the ceiling
    // that refuses it, not the kind's own cap.
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
        padded_to(hy::test_helpers::current_server_time_body(), kCeiling + 1));
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());
    EXPECT_EQ(client.sync_clock(cfg), PrivateRestError::None);
}

TEST_F(BoundCredentialsFixture, AZeroPolicyCeilingRefusesEveryNetworkMethodBeforeAnyNetworkAttempt) {
    hy::test_helpers::TlsResponseAcceptor server(
        fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(
        hy::EnvironmentBindingTestHooks::with_max_response_bytes(EnvironmentBinding::testnet(), 0), make_creds(), freeze);
    use_fixtures(client);
    hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
    PrivateRestConfig cfg;
    cfg.port = std::to_string(server.port());

    AccountSnapshot account;
    hy::ParsedExchangeInfo info;
    const std::string_view symbols[] = {"BTCUSDT"};
    EXPECT_EQ(client.sync_clock(cfg), PrivateRestError::InvalidConfig);
    EXPECT_EQ(client.fetch_account(account, cfg), PrivateRestError::InvalidConfig);
    EXPECT_EQ(client.fetch_exchange_info(info, symbols, cfg), PrivateRestError::InvalidConfig);
    EXPECT_EQ(client.query_order(make_btcusdt_expectation("coid-zero-ceiling"), cfg).outcome, QueryOutcome::NotSent);
    const auto rules = make_btcusdt_rules();
    EXPECT_EQ(client.submit_order("coid-zero-ceiling", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000, rules,
                                  cfg)
                  .outcome,
              SubmitOutcome::NetworkError);
    EXPECT_TRUE(server.requests().empty()) << "not one byte may have been sent";
}

// LEDGER-01: the ledger posts a BTCUSDT fill's commission as a balance change of the asset it was paid in. A BNB-discounted fill therefore moves a BNB
// balance, and the account scope the harness declares has to carry BNB for the balance comparison to see it. This runs the real account parser with
// and without BNB in the scope and compares the snapshots with the ledger's own figures -- the pair the harness builds with HY_SPOT_LEDGER=1 or without.
namespace {

std::string ledger_scope_account_body(std::string_view bnb, std::string_view btc, std::string_view usdt, std::string_view xrp) {
    std::string body =
        R"({"makerCommission":0,"takerCommission":0,"buyerCommission":0,"sellerCommission":0,)"
        R"("canTrade":true,"canWithdraw":true,"canDeposit":true,"brokered":false,"updateTime":1762400000000,"accountType":"SPOT","balances":[)";
    const auto entry = [&body](std::string_view asset, std::string_view free_text) {
        if (body.back() != '[') body += ",";
        body += R"({"asset":")";
        body += asset;
        body += R"(","free":")";
        body += free_text;
        body += R"(","locked":"0.00000000"})";
    };
    entry("BNB", bnb);
    entry("BTC", btc);
    entry("USDT", usdt);
    entry("XRP", xrp);
    body += R"(],"permissions":["SPOT"]})";
    return body;
}

hy::CanonicalSpotExecution bnb_discounted_buy() {
    hy::CanonicalSpotExecution e{};
    e.event_time_ms = 1'700'000'000'001;
    e.trade_id = 1;
    e.exchange_order_id = 9001;
    e.side = hy::OrderSide::Buy;
    e.price_scale = 2;
    e.qty_scale = 3;
    e.quote_scale = 4;
    e.commission_scale = 8;
    e.last_price_ticks = 10'000;
    e.last_fill_qty_ticks = 1'000;
    e.cumulative_filled_qty_ticks = 1'000;
    e.last_quote_qty_ticks = 1'000'000;
    e.cumulative_quote_qty_ticks = 1'000'000;
    e.commission_ticks = 100;  // 0.00000100 BNB
    e.client_order_id = hy::make_client_order_id(1'700'000'000'000, 1, 0);
    std::memcpy(e.symbol, "BTCUSDT", 8);
    std::memcpy(e.base_asset, "BTC", 4);
    std::memcpy(e.quote_asset, "USDT", 5);
    std::memcpy(e.commission_asset, "BNB", 4);
    return e;
}

}  // namespace

TEST(LedgerAccountScope, ABnbDiscountedFillReconcilesOnlyWhenTheScopeCarriesBnb) {
    // before the fill: 1000 BNB, 0 BTC, 10000 USDT (and 5 XRP, which no scope here keeps)
    const std::string before = ledger_scope_account_body("1000.00000000", "0.00000000", "10000.00000000", "5.00000000");
    // after a buy of 1.000 BTC for 100 USDT with 0.000001 BNB commission; the XRP balance moved too, and must not matter
    const std::string after = ledger_scope_account_body("999.99999900", "1.00000000", "9900.00000000", "7.00000000");

    hy::SpotLedgerProjection ledger;
    ASSERT_EQ(ledger.apply(bnb_discounted_buy()), hy::LedgerApplyResult::Applied);

    const auto compare = [&](const hy::AccountAssetScope& scope) {
        hy::AccountSnapshot opening{}, current{};
        EXPECT_EQ(parse_account_response(before, kAccountTs, opening, scope), PrivateRestError::None);
        EXPECT_EQ(parse_account_response(after, kAccountTs + 1'000, current, scope), PrivateRestError::None);
        return hy::reconcile_spot_ledger_balances(ledger, opening, current, 1);
    };

    hy::AccountAssetScope with_bnb;
    ASSERT_TRUE(with_bnb.add("BTC"));
    ASSERT_TRUE(with_bnb.add("USDT"));
    ASSERT_TRUE(with_bnb.add("BNB"));
    const auto kept = compare(with_bnb);
    EXPECT_TRUE(kept.consistent()) << "total differences: " << kept.total;

    hy::AccountAssetScope without_bnb;
    ASSERT_TRUE(without_bnb.add("BTC"));
    ASSERT_TRUE(without_bnb.add("USDT"));
    const auto lost = compare(without_bnb);
    EXPECT_FALSE(lost.consistent());
    ASSERT_GE(lost.count, 1u);
    EXPECT_STREQ(lost.discrepancies[0].subject, "BNB") << "the ledger moved BNB, a snapshot kept to BTC and USDT cannot show it";
    EXPECT_EQ(lost.discrepancies[0].expected, -100);
    EXPECT_EQ(lost.discrepancies[0].actual, 0);
}

// =====================================================================================================================================
// Mutation sweep of binance_private_rest.hpp (docs/MUTATION_SWEEP.md): the boundaries and the exact failure shapes the tests above left open.
// =====================================================================================================================================

TEST(PrivateRestConfigEffectiveTimeouts, ZeroItselfFallsBackToTheDefaultForEveryStage) {
    PrivateRestConfig cfg;
    cfg.resolve_timeout_ms = 0;
    cfg.connect_timeout_ms = 0;
    cfg.handshake_timeout_ms = 0;
    cfg.write_timeout_ms = 0;
    cfg.read_timeout_ms = 0;
    EXPECT_EQ(cfg.effective_resolve_timeout_ms(), 5000);
    EXPECT_EQ(cfg.effective_connect_timeout_ms(), 5000);
    EXPECT_EQ(cfg.effective_handshake_timeout_ms(), 5000);
    EXPECT_EQ(cfg.effective_write_timeout_ms(), 5000);
    EXPECT_EQ(cfg.effective_read_timeout_ms(), 10000);
}

TEST(BuildSpotCancelQuery, TheSmallestOrderIdIsAcceptedAndAZeroQuantityOrPriceIsNot) {
    const auto valid = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    EXPECT_TRUE(build_spot_cancel_query(valid, make_spot_cancel_identity(kSpotCancelAliasClientId, 1), 5000).has_value());
    EXPECT_FALSE(build_spot_cancel_query(valid, make_spot_cancel_identity(kSpotCancelAliasClientId, 0), 5000).has_value());

    auto no_quantity = valid;
    no_quantity.intended_qty_ticks = 0;
    EXPECT_FALSE(build_spot_cancel_query(no_quantity, make_spot_cancel_identity(), 5000).has_value());
    auto no_price = valid;
    no_price.intended_price_ticks = 0;
    EXPECT_FALSE(build_spot_cancel_query(no_price, make_spot_cancel_identity(), 5000).has_value());
    EXPECT_TRUE(build_spot_cancel_query(valid, make_spot_cancel_identity(), 5000).has_value());
}

TEST(PercentEncodeAppend, TheUnreservedSetEndsExactlyAtItsBoundaryCharacters) {
    for (const char keep : std::string_view("09AZaz-._~")) {
        std::string out;
        hy::percent_encode_append(std::string_view(&keep, 1), out);
        EXPECT_EQ(out, std::string(1, keep)) << "'" << keep << "' is unreserved";
    }
    const std::pair<char, std::string_view> encoded[] = {
        {'/', "%2F"}, {':', "%3A"}, {'@', "%40"}, {'[', "%5B"}, {'`', "%60"}, {'{', "%7B"}, {',', "%2C"}, {'"', "%22"},
    };
    for (const auto& [ch, expected] : encoded) {
        std::string out;
        hy::percent_encode_append(std::string_view(&ch, 1), out);
        EXPECT_EQ(out, expected) << "'" << ch << "' is next to the unreserved set and is not part of it";
    }
}

TEST(ParseOrderQueryResponse, AnExchangeOrderIdOfZeroIsStillAFoundOrder) {
    const auto expected = make_btcusdt_expectation(kSpotCancelOriginalClientId);
    const std::string body = make_spot_cancel_response("0.000000", "0.00000000", "NEW", "BTCUSDT", 0, kSpotCancelOriginalClientId,
                                                       kSpotCancelOriginalClientId);
    const auto result = parse_order_query_response(body, expected);
    ASSERT_EQ(result.outcome, QueryOutcome::Found);
    EXPECT_EQ(result.exchange_order_id, 0);
    EXPECT_EQ(result.confirmed_state, OrderState::Accepted);
}

namespace {

constexpr std::string_view kValidSubmitReply =
    R"({"symbol":"BTCUSDT","orderId":777,"clientOrderId":"submit-coid-001","transactTime":1700000000000,)"
    R"("price":"50000.12","origQty":"0.100000","executedQty":"0.000000","cummulativeQuoteQty":"0.00000000",)"
    R"("status":"NEW","side":"BUY","type":"LIMIT","timeInForce":"GTC"})";

// What every reply this function cannot vouch for becomes: exactly this, in every field.
void expect_untrusted_submit_reply(const SubmitResponse& resp, std::string_view why) {
    EXPECT_EQ(resp.outcome, SubmitOutcome::NetworkError) << why;
    EXPECT_EQ(resp.exchange_order_id, 0) << why;
    EXPECT_EQ(resp.error_code, -1) << why;
    EXPECT_EQ(resp.exchange_status, OrderState::Ambiguous) << why;
    EXPECT_EQ(resp.filled_qty_ticks, 0) << why;
    EXPECT_EQ(resp.avg_fill_price_ticks, 0) << why;
}

}  // namespace

TEST(ParseSubmitOrderResponse, EveryRefusedReplyIsTheCompleteNetworkErrorShape) {
    const auto rules = make_btcusdt_rules();
    const std::string valid(kValidSubmitReply);
    {
        const auto resp = parse_submit_order_response(valid, "submit-coid-001", rules, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000);
        ASSERT_EQ(resp.outcome, SubmitOutcome::Accepted) << "the reference body is itself acceptable";
    }

    std::vector<std::pair<std::string, std::string>> cases;
    for (const char* key : {"symbol", "orderId", "clientOrderId", "transactTime", "price", "origQty", "executedQty", "cummulativeQuoteQty",
                            "status", "timeInForce", "type", "side"}) {
        cases.emplace_back(std::string("missing ") + key, replace_once(valid, std::string("\"") + key + "\":", std::string("\"x") + key + "\":"));
    }
    cases.emplace_back("not json", "not json");
    cases.emplace_back("order id zero", replace_once(valid, "\"orderId\":777", "\"orderId\":0"));
    cases.emplace_back("negative transact time", replace_once(valid, "\"transactTime\":1700000000000", "\"transactTime\":-1"));
    cases.emplace_back("other client order id", replace_once(valid, "submit-coid-001", "other-coid"));
    cases.emplace_back("other symbol", replace_once(valid, "BTCUSDT", "ETHUSDT"));
    cases.emplace_back("other side", replace_once(valid, "\"side\":\"BUY\"", "\"side\":\"SELL\""));
    cases.emplace_back("other type", replace_once(valid, "\"type\":\"LIMIT\"", "\"type\":\"MARKET\""));
    cases.emplace_back("other time in force", replace_once(valid, "\"timeInForce\":\"GTC\"", "\"timeInForce\":\"IOC\""));
    cases.emplace_back("price that is not a number", replace_once(valid, "\"price\":\"50000.12\"", "\"price\":\"abc\""));
    cases.emplace_back("other price", replace_once(valid, "\"price\":\"50000.12\"", "\"price\":\"50000.13\""));
    cases.emplace_back("quantity that is not a number", replace_once(valid, "\"origQty\":\"0.100000\"", "\"origQty\":\"abc\""));
    cases.emplace_back("other quantity", replace_once(valid, "\"origQty\":\"0.100000\"", "\"origQty\":\"0.200000\""));
    cases.emplace_back("unknown status", replace_once(valid, "\"status\":\"NEW\"", "\"status\":\"BOGUS\""));
    cases.emplace_back("a known status no new order can have", replace_once(valid, "\"status\":\"NEW\"", "\"status\":\"CANCELED\""));
    cases.emplace_back("executed quantity that is not a number", replace_once(valid, "\"executedQty\":\"0.000000\"", "\"executedQty\":\"xyz\""));
    cases.emplace_back("NEW with an execution", replace_once(valid, "\"executedQty\":\"0.000000\"", "\"executedQty\":\"0.050000\""));
    cases.emplace_back("partial fill with no quote amount that parses",
                       replace_once(replace_once(replace_once(valid, "\"executedQty\":\"0.000000\"", "\"executedQty\":\"0.050000\""),
                                                 "\"cummulativeQuoteQty\":\"0.00000000\"", "\"cummulativeQuoteQty\":\"xyz\""),
                                    "\"status\":\"NEW\"", "\"status\":\"PARTIALLY_FILLED\""));
    for (const auto& [why, body] : cases) {
        expect_untrusted_submit_reply(
            parse_submit_order_response(body, "submit-coid-001", rules, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000), why);
    }
}

TEST(ParseSubmitOrderResponse, AnAveragePriceThatCannotBeRepresentedIsNeverFabricated) {
    SymbolRules rules = make_btcusdt_rules();
    rules.price_scale = 8;
    rules.qty_scale = 6;
    rules.quote_scale = 2;  // exponent 8 + 6 - 2: the quote amount is scaled up by 10^12 before it is divided
    const std::string body =
        R"({"symbol":"BTCUSDT","orderId":777,"clientOrderId":"submit-coid-001","transactTime":1700000000000,)"
        R"("price":"50000.12000000","origQty":"0.100000","executedQty":"0.050000","cummulativeQuoteQty":"90000000000.00",)"
        R"("status":"PARTIALLY_FILLED","side":"BUY","type":"LIMIT","timeInForce":"GTC"})";
    expect_untrusted_submit_reply(
        parse_submit_order_response(body, "submit-coid-001", rules, OrderSide::Buy, OrderType::Limit, 5'000'012'000'000, 100'000),
        "overflow in the average price");
}

TEST(RecordTlsHandshakeFailure, OnlyAnSslLibraryEofCountsAsAnInterruptedConnection) {
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    ASSERT_NE(ctx, nullptr);
    SSL* ssl = SSL_new(ctx);
    ASSERT_NE(ssl, nullptr);
    const auto classify = [&](int library) {
        const unsigned long packed = ERR_PACK(library, 0, SSL_R_UNEXPECTED_EOF_WHILE_READING);
        hy::RestReadDiagnostics diagnostics;
        const boost::system::error_code error(static_cast<int>(packed), boost::asio::error::get_ssl_category());
        hy::detail::record_tls_handshake_failure(ssl, error, diagnostics);
        return diagnostics.tls_failure;
    };
    EXPECT_EQ(classify(ERR_LIB_SSL), hy::TlsHandshakeFailure::Interrupted);
    EXPECT_EQ(classify(ERR_LIB_SYS), hy::TlsHandshakeFailure::Other)
        << "the same reason number from another library is not the TLS peer closing the connection";
    SSL_free(ssl);
    SSL_CTX_free(ctx);
#else
    GTEST_SKIP() << "this OpenSSL has no SSL_R_UNEXPECTED_EOF_WHILE_READING";
#endif
}

TEST_F(BoundCredentialsFixture, SubmitOrderRefusesLocallyBeforeAnythingIsSentAndReportsTheCompleteFailureShape) {
    hy::test_helpers::TlsResponseAcceptor time_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200,
        hy::test_helpers::current_server_time_body());
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    use_fixtures(client);
    PrivateRestConfig sync_cfg;
    sync_cfg.port = std::to_string(time_server.port());
    ASSERT_EQ(client.sync_clock(sync_cfg), PrivateRestError::None);

    hy::test_helpers::TlsResponseAcceptor order_server(
        fixture_path("test_leaf_cert_testnet_host.pem"),
        fixture_path("test_leaf_key_testnet_host.pem"), 200, std::string(kValidSubmitReply));
    PrivateRestConfig cfg;
    cfg.port = std::to_string(order_server.port());

    const auto rules = make_btcusdt_rules();
    SymbolRules empty_symbol_with_a_stray_second_byte = rules;
    empty_symbol_with_a_stray_second_byte.symbol[0] = '\0';
    empty_symbol_with_a_stray_second_byte.symbol[1] = 'X';

    const auto refused = [&](std::string_view coid, const SymbolRules& r, std::int64_t price, std::int64_t qty, std::string_view why) {
        const auto before = order_server.requests().size();
        expect_untrusted_submit_reply(client.submit_order(coid, 1, OrderSide::Buy, OrderType::Limit, price, qty, r, cfg), why);
        EXPECT_EQ(order_server.requests().size(), before) << why << ": nothing may leave the process";
    };
    refused("", rules, 5'000'012, 100'000, "an empty client order id");
    refused("coid-a", empty_symbol_with_a_stray_second_byte, 5'000'012, 100'000, "an empty symbol");
    refused("coid-b", rules, 0, 100'000, "a price of zero");
    refused("coid-c", rules, 5'000'012, 0, "a quantity of zero");
    refused("coid-d", rules, -1, 100'000, "a negative price");
    refused("coid-e", rules, 5'000'012, -1, "a negative quantity");
    SymbolRules price_scale_out_of_range = rules;
    price_scale_out_of_range.price_scale = 19;
    refused("coid-i", price_scale_out_of_range, 5'000'012, 100'000, "a price that cannot be written at its scale");
    SymbolRules qty_scale_out_of_range = rules;
    qty_scale_out_of_range.qty_scale = 19;
    refused("coid-j", qty_scale_out_of_range, 5'000'012, 100'000, "a quantity that cannot be written at its scale");
    refused(std::string(3000, 'c'), rules, 5'000'012, 100'000, "a client order id that does not fit the canonical query");

    // The smallest price and quantity are real orders: they are sent.
    (void)client.submit_order("coid-f", 1, OrderSide::Buy, OrderType::Limit, 1, 100'000, rules, cfg);
    EXPECT_EQ(order_server.requests().size(), 1u);
    (void)client.submit_order("coid-g", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 1, rules, cfg);
    EXPECT_EQ(order_server.requests().size(), 2u);

    // A one-digit recvWindow is still a recvWindow.
    PrivateRestConfig narrow = cfg;
    narrow.recv_window_ms = 5;
    (void)client.submit_order("coid-h", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000, rules, narrow);
    ASSERT_EQ(order_server.requests().size(), 3u);
    EXPECT_NE(order_server.requests()[2].target.find("recvWindow=5&"), std::string::npos);
}

TEST_F(BoundCredentialsFixture, SubmitOrderWithoutAFreshClockReportsTheCompleteFailureShape) {
    RestRateLimitFreeze freeze;
    BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze);
    expect_untrusted_submit_reply(client.submit_order("coid-no-clock", 1, OrderSide::Buy, OrderType::Limit, 5'000'012, 100'000, make_btcusdt_rules()),
                                  "no clock sync");
}

// --- the guards in front of a recovered cancel: each one must stop the call before anything is sent ----------------------------------------

namespace {

struct RecoveredCancelAttempt {
    hy::DurableSpotCancelResult result;
    std::vector<hy::test_helpers::TlsRoutingAcceptor::Request> requests;
};

}  // namespace

class DurableCancelGuardsTest : public DurableCancelFixture {
protected:
    struct Seed {
        bool bind{true};
        StoreEnvironment environment{StoreEnvironment::Testnet};
        ExecutionMode mode{ExecutionMode::Live};
        bool conflicting_exchange_ids{false};  // a later event of the order names another exchange order id
        bool stop_at_submitting{false};  // the order is still Submitting: known to the log, not a working order
        std::uint64_t max_frames{kMaxDurableLogBytes / kOrderEventFrameSize};
    };

    void seed(const Seed& s) {
        DurableAuditSink sink(audit_path_, *key_ring_, 1, kMaxIntentOrphans, AuditSinkOpenMode::Trading, NeverSentWrites::Disabled,
                              s.max_frames);
        ASSERT_TRUE(sink.is_open());
        if (s.bind) {
            ASSERT_EQ(ensure_store_binding(sink, audit_path_, *key_ring_, s.environment, kDurableCancelAccountUid, 1000),
                      EnsureBindingStatus::BoundNew);
        }
        auto record = make_durable_cancel_intent();
        record.mode = s.mode;
        ASSERT_TRUE(sink.append_durable(record, 1000).acked());
        record.timestamp_ms = 1001;
        record.event_type = AuditEventType::OrderSubmitPrepared;
        record.resulting_state = OrderState::Submitting;
        ASSERT_TRUE(sink.append_durable(record, 1001).acked());
        if (s.stop_at_submitting) return;
        record.timestamp_ms = 1002;
        record.exchange_order_id = kSpotCancelExchangeOrderId;
        record.event_type = AuditEventType::OrderAccepted;
        record.resulting_state = OrderState::Accepted;
        ASSERT_TRUE(sink.append_durable(record, 1002).acked());
        if (s.conflicting_exchange_ids) {
            record.timestamp_ms = 1003;
            record.event_type = AuditEventType::OrderPartialFill;
            record.resulting_state = OrderState::PartialFill;
            record.exchange_order_id = kSpotCancelExchangeOrderId + 1;
            record.filled_qty_ticks = 10'000;
            record.avg_fill_price_ticks = 5'000'012;
            ASSERT_TRUE(sink.append_durable(record, 1003).acked());
        }
    }

    RecoveredCancelAttempt attempt(std::string_view coid, std::int64_t now_ms,
                                   std::uint64_t max_frames = kMaxDurableLogBytes / kOrderEventFrameSize,
                                   std::string account_body = durable_cancel_account_body()) {
        RecoveredCancelAttempt out;
        hy::SpotRateLimitTracker limiter;
        EXPECT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
        Server server(fixture_path("test_leaf_cert_testnet_host.pem"), fixture_path("test_leaf_key_testnet_host.pem"),
                      [account_body](const auto& request) {
                          if (request.method == "GET" && request.target.starts_with("/api/v3/account?")) {
                              return Server::Reply::answer(200, account_body);
                          }
                          if (request.target.starts_with("/api/v3/order?")) {
                              if (request.method == "GET") return Server::Reply::answer(200, working_order_body());
                              if (request.method == "DELETE") return Server::Reply::answer(200, make_spot_cancel_response());
                          }
                          return Server::Reply::answer(404, "{}");
                      });
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
        use_fixtures(client);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
        EXPECT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server.port());
        DurableAuditSink sink(audit_path_, *key_ring_, 1, kMaxIntentOrphans, AuditSinkOpenMode::Trading, NeverSentWrites::Disabled,
                              max_frames);
        EXPECT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        out.result = client.cancel_recovered_testnet_order(sink, coid, make_spot_cancel_identity().cancel_client_order_id,
                                                           make_btcusdt_rules(), now_ms, cfg);
        out.requests = server.requests();
        return out;
    }

    static std::size_t count_method(const RecoveredCancelAttempt& a, std::string_view method) {
        std::size_t n = 0;
        for (const auto& r : a.requests) {
            if (r.method == method) ++n;
        }
        return n;
    }

    // The same call through the owner-authorized entry, with `mutate` applied to an otherwise valid request.
    template <typename Mutate>
    RecoveredCancelAttempt authorized_attempt(Mutate mutate) {
        RecoveredCancelAttempt out;
        OwnerCancelSigningFixture signer;
        hy::SpotRateLimitTracker limiter;
        EXPECT_TRUE(limiter.configure(1000, 0, 1000, 0, 1000, 0));
        const auto server = make_server(200);
        RestRateLimitFreeze freeze;
        BinancePrivateRestClient client(EnvironmentBinding::testnet(), make_creds(), freeze, &limiter);
        use_fixtures(client);
        hy::BinancePrivateRestClientTestHooks::publish_fresh_clock(client);
        EXPECT_TRUE(client.set_account_scope(scope_of({"BTC", "USDT"})));
        PrivateRestConfig cfg;
        cfg.port = std::to_string(server->port());

        DurableAuditSink sink(audit_path_, *key_ring_, 1);
        EXPECT_EQ(sink.recovery_status(), RecoveryScanStatus::Recovered);
        const auto now_ms = fetch_clock_pair().system_ms();
        const auto authority = install_owner_cancel_grant(sink, signer, 41, now_ms + 60'000, client.clock_publisher());
        EXPECT_NE(authority, nullptr);
        if (!authority) return out;

        AutomaticCancelRequest request{};
        request.handle = InFlightHandle{0, 1};
        request.client_order_id = make_btcusdt_expectation(kSpotCancelOriginalClientId).client_order_id;
        request.exchange_order_id = kSpotCancelExchangeOrderId;
        request.symbol_id = sink.recovered_checkpoints().front().symbol_id;
        request.approval_serial = 1;
        request.subject = authority->subject();
        std::memcpy(request.symbol, "BTCUSDT", 7);
        KillSwitch kill;
        kill.trigger();
        request.kill_revision = kill.revision();
        request.approval_not_after_ms = now_ms + 60'000;
        mutate(request);
        out.result = client.cancel_authorized_recovered_order(sink, request, *authority, kill,
                                                              make_spot_cancel_identity().cancel_client_order_id, make_btcusdt_rules(),
                                                              now_ms, cfg);
        out.requests = server->requests();
        return out;
    }
};

TEST_F(DurableCancelGuardsTest, ANonPositiveClockStopsTheCallButTheSmallestPositiveOneDoesNot) {
    seed({});
    const auto none = attempt(kSpotCancelOriginalClientId, 0);
    EXPECT_TRUE(none.requests.empty());
    EXPECT_FALSE(none.result.prepared.acked());
    const auto one = attempt(kSpotCancelOriginalClientId, 1);
    EXPECT_GE(one.requests.size(), 2u) << "now_ms == 1 is a valid time: the account and the order are read";
}

TEST_F(DurableCancelGuardsTest, AStoreWithNoBindingNeverReachesTheExchange) {
    seed({.bind = false});
    const auto a = attempt(kSpotCancelOriginalClientId, 2000);
    EXPECT_TRUE(a.requests.empty());
    EXPECT_FALSE(a.result.prepared.acked());
}

TEST_F(DurableCancelGuardsTest, AStoreBoundToAnotherEnvironmentNeverReachesTheExchange) {
    seed({.environment = StoreEnvironment::Production});
    const auto a = attempt(kSpotCancelOriginalClientId, 2000);
    EXPECT_TRUE(a.requests.empty());
    EXPECT_FALSE(a.result.prepared.acked());
}

TEST_F(DurableCancelGuardsTest, AnOrderThatIsNotAWorkingLiveOrderOfTheLogNeverReachesTheExchange) {
    seed({});
    const auto unknown = attempt("no-such-order", 2000);
    EXPECT_TRUE(unknown.requests.empty());
    EXPECT_FALSE(unknown.result.prepared.acked());
}

TEST_F(DurableCancelGuardsTest, AnOrderWhoseExchangeIdIsInConflictNeverReachesTheExchange) {
    seed({.conflicting_exchange_ids = true});
    const auto a = attempt(kSpotCancelOriginalClientId, 2000);
    EXPECT_TRUE(a.requests.empty());
    EXPECT_FALSE(a.result.prepared.acked());
}

TEST_F(DurableCancelGuardsTest, ADryRunOrderNeverReachesTheExchange) {
    seed({.mode = ExecutionMode::DryRun});
    const auto a = attempt(kSpotCancelOriginalClientId, 2000);
    EXPECT_TRUE(a.requests.empty());
    EXPECT_FALSE(a.result.prepared.acked());
}

TEST_F(DurableCancelGuardsTest, AnOrderThatIsNotYetWorkingNeverReachesTheExchange) {
    seed({.stop_at_submitting = true});
    const auto a = attempt(kSpotCancelOriginalClientId, 2000);
    EXPECT_TRUE(a.requests.empty());
    EXPECT_FALSE(a.result.prepared.acked());
}

TEST_F(DurableCancelGuardsTest, AnAccountThatCannotTradeStopsTheCancelAfterTheAccountRead) {
    seed({});
    const auto a = attempt(kSpotCancelOriginalClientId, 2000, kMaxDurableLogBytes / kOrderEventFrameSize,
                           replace_once(durable_cancel_account_body(), "\"canTrade\":true", "\"canTrade\":false"));
    EXPECT_EQ(a.requests.size(), 1u) << "only the account was read";
    EXPECT_FALSE(a.result.prepared.acked());
    EXPECT_EQ(count_method(a, "DELETE"), 0u);
}

TEST_F(DurableCancelGuardsTest, AnAccountOfAnotherUidStopsTheCancelAfterTheAccountRead) {
    seed({});
    const auto a = attempt(kSpotCancelOriginalClientId, 2000, kMaxDurableLogBytes / kOrderEventFrameSize,
                           replace_once(durable_cancel_account_body(), std::to_string(kDurableCancelAccountUid), "1234567"));
    EXPECT_EQ(a.requests.size(), 1u);
    EXPECT_FALSE(a.result.prepared.acked());
    EXPECT_EQ(count_method(a, "DELETE"), 0u);
}

TEST_F(DurableCancelGuardsTest, APreparationThatIsNotDurableSendsNoDelete) {
    seed({.max_frames = 3});
    const auto a = attempt(kSpotCancelOriginalClientId, 2000, 3);
    EXPECT_FALSE(a.result.prepared.acked()) << "the bounded log has no room for the preparation";
    EXPECT_EQ(count_method(a, "DELETE"), 0u) << "a cancel that could not be made durable first is never sent";
}

TEST_F(DurableCancelGuardsTest, AnOwnerAuthorizedRequestWithAnInvalidHandleIsRefusedBeforeAnything) {
    seed({});
    const auto a = authorized_attempt([](AutomaticCancelRequest& r) { r.handle = InFlightHandle{hy::kMaxInFlight, 1}; });
    EXPECT_EQ(a.result.exchange.error, PrivateRestError::InvalidConfig);
    EXPECT_FALSE(a.result.prepared.acked());
    EXPECT_TRUE(a.requests.empty());
}

TEST_F(DurableCancelGuardsTest, AnOwnerAuthorizedRequestWithGenerationZeroIsRefusedBeforeAnything) {
    seed({});
    const auto a = authorized_attempt([](AutomaticCancelRequest& r) { r.handle = InFlightHandle{0, 0}; });
    EXPECT_EQ(a.result.exchange.error, PrivateRestError::InvalidConfig);
    EXPECT_FALSE(a.result.prepared.acked());
    EXPECT_TRUE(a.requests.empty());
}

TEST_F(DurableCancelGuardsTest, AnOwnerAuthorizedRequestWithAnUnterminatedClientOrderIdIsRefusedBeforeAnything) {
    seed({});
    const auto a = authorized_attempt([](AutomaticCancelRequest& r) { r.client_order_id.id[hy::kClientOrderIdLen] = 'x'; });
    EXPECT_EQ(a.result.exchange.error, PrivateRestError::InvalidConfig);
    EXPECT_FALSE(a.result.prepared.acked());
    EXPECT_TRUE(a.requests.empty());
}
