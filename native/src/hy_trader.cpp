// SPDX-License-Identifier: proprietary
// hy_trader.cpp — the resident Spot TESTNET trading program (roadmap stage B). THIS STEP ONLY LOGS: it reads the market and the
// account and prints what it would order. It builds no submit port and sends nothing that changes anything at the exchange
// (test_trader_decision.cpp pins that in the source).
//
// The environment is Testnet and there is no option to choose another.
//
// A rule that looks only at closed 4 h bars needs no stream: it polls the public klines over REST, keeps no state between polls
// beyond "which bar was last decided", and a restart or a network gap needs no recovery of its own.
//
// Not yet: the persistent rate-limit freeze across restarts (it needs the durable store the submitting version will open), the
// private stream, a ledger, and any order.
//
// usage: hy_trader <testnet-credentials-file> <target-usdt> <band-bps> <reserve-btc> [duration-seconds]

#include <hengyuan/binance_decimal.hpp>
#include <hengyuan/binance_environment.hpp>
#include <hengyuan/binance_klines_rest.hpp>
#include <hengyuan/binance_private_rest.hpp>
#include <hengyuan/binance_tls.hpp>
#include <hengyuan/env_loader.hpp>
#include <hengyuan/trader_decision.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>
#include <thread>

namespace {

constexpr std::string_view kSymbol = "BTCUSDT";
constexpr std::string_view kBaseAsset = "BTC";
constexpr std::string_view kQuoteAsset = "USDT";
constexpr std::string_view kInterval = "4h";
constexpr std::int64_t kPollSeconds = 60;

std::atomic<bool> g_stop{false};
void signal_handler(int) { g_stop.store(true); }

template <typename T>
bool parse_number(std::string_view text, T& out) noexcept {
    const auto result = std::from_chars(text.data(), text.data() + text.size(), out);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

// Sleeps in short slices so that Ctrl+C and the run's deadline are seen.
void wait_seconds(std::int64_t seconds, std::chrono::steady_clock::time_point deadline) {
    const auto until = std::min(std::chrono::steady_clock::now() + std::chrono::seconds(seconds), deadline);
    while (!g_stop.load() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

double as_units(std::int64_t ticks, std::uint8_t scale) noexcept {  // for printing only
    std::int64_t divisor = 1;
    if (!hy::pow10_i64(scale, divisor)) return 0.0;
    return static_cast<double>(ticks) / static_cast<double>(divisor);
}

void print_decision(std::int64_t bar_close_ms, const hy::SymbolRules& rules, const hy::TraderDecision& decision) {
    if (decision.status != hy::TraderStatus::Decided) {
        std::printf("bar=%" PRId64 " no decision: %s\n", bar_close_ms, hy::trader_status_name(decision.status));
        return;
    }
    const char* side = decision.intent.side == hy::PlannedSide::Buy    ? "BUY"
                       : decision.intent.side == hy::PlannedSide::Sell ? "SELL"
                                                                       : "NONE";
    std::printf("bar=%" PRId64 " close=%.2f holding=%.8f target=%.8f side=%s qty=%.8f reason=%s (log only, nothing sent)\n",
                bar_close_ms, as_units(decision.price_ticks, rules.price_scale),
                as_units(decision.holding_qty_ticks, rules.qty_scale), as_units(decision.target.qty_ticks, rules.qty_scale), side,
                as_units(decision.intent.qty_ticks, rules.qty_scale), hy::plan_reason_name(decision.intent.reason));
}

}  // namespace

int main(int argc, char* argv[]) {
    hy::TraderConfig config;
    std::int64_t duration_seconds = 0;  // 0 = until stopped
    if (argc < 5 || argc > 6 || !hy::parse_balance_decimal_to_ticks(argv[2], config.vehicle.target_value_ticks) ||
        !parse_number(argv[3], config.vehicle.band_bps) ||
        !hy::parse_balance_decimal_to_ticks(argv[4], config.base_reserve_balance_ticks) ||
        (argc == 6 && (!parse_number(argv[5], duration_seconds) || duration_seconds <= 0 || duration_seconds > 31'536'000)) ||
        config.vehicle.target_value_ticks <= 0 || config.vehicle.band_bps == 0 || config.vehicle.band_bps > 10'000) {
        std::fprintf(stderr, "usage: %s <testnet-credentials-file> <target-usdt> <band-bps> <reserve-btc> [duration-seconds]\n",
                     argv[0]);
        return 1;
    }
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // a log that is redirected to a file must not lag

    {  // An empty trust store fails every handshake, which reads like a network fault (NATIVE_EXIT_SAFETY_RUNBOOK.md).
        boost::asio::ssl::context tls(boost::asio::ssl::context::tlsv12_client);
        hy::configure_binance_ssl_context(tls);
        if (!hy::binance_tls_trust_store_populated(tls)) {
            std::fputs("FATAL: no trusted CA certificates. Set SSL_CERT_FILE to a CA bundle and start again.\n", stderr);
            return 1;
        }
    }

    const auto binding = hy::EnvironmentBinding::scope_testnet();
    hy::SecureEnvLoader loader;
    std::array<std::string_view, 2> allowed_keys{binding.api_key_env_key(), binding.secret_env_key()};
    const auto loaded = loader.load(argv[1], hy::EnvAllowlist{allowed_keys.data(), allowed_keys.size()});
    if (loaded.status != hy::EnvLoadStatus::Ok) {
        std::fprintf(stderr, "FATAL: could not load the credentials file (status=%d).\n", static_cast<int>(loaded.status));
        return 1;
    }
    auto [bind_error, credentials] = hy::BoundHmacCredentials::load_and_bind_credentials(binding, loader);
    if (bind_error != hy::QuerySigningError::Ok) {
        std::fprintf(stderr, "FATAL: could not bind the Testnet credentials (QuerySigningError=%d).\n",
                     static_cast<int>(bind_error));
        return 1;
    }

    hy::RestRateLimitFreeze rest_freeze;
    hy::SpotRateLimitTracker rate_limiter;
    rate_limiter.configure(/*weight*/ 6000, 500, /*raw*/ 60000, 5000, /*orders*/ 100, 10);
    // The client, the account snapshot and the bar buffer are large and live as long as the process.
    const auto client = std::make_unique<hy::BinancePrivateRestClient>(binding, std::move(credentials), rest_freeze, &rate_limiter);
    hy::AccountAssetScope scope;
    if (!scope.add(kBaseAsset) || !scope.add(kQuoteAsset) || !client->set_account_scope(scope)) {
        std::fputs("FATAL: the account asset scope could not be declared.\n", stderr);
        return 1;
    }

    std::printf("hy_trader TESTNET, log only: %.*s %.*s target=%s USDT band=%u bps reserve=%s BTC\n",
                static_cast<int>(kSymbol.size()), kSymbol.data(), static_cast<int>(kInterval.size()), kInterval.data(), argv[2],
                config.vehicle.band_bps, argv[4]);

    const auto deadline = duration_seconds > 0
                              ? std::chrono::steady_clock::now() + std::chrono::seconds(duration_seconds)
                              : std::chrono::steady_clock::time_point::max();
    const auto bars = std::make_unique<hy::KlineBackfill>();
    const std::int64_t interval_ms = hy::kline_interval_span_ms(kInterval);
    std::int64_t decided_bar_ms = 0;
    std::uint64_t bar_index = 0;

    while (!g_stop.load() && std::chrono::steady_clock::now() < deadline) {
        std::int64_t wait = kPollSeconds;
        try {
            // The public request does not go through the client, so the exchange's "stop" is honoured here too.
            std::int64_t now_ms = 0;
            if (rest_freeze.frozen()) {
                std::fputs("WARN: frozen after a rate limit answer; not asking.\n", stderr);
            } else if (const auto clock_error = client->sync_clock(); clock_error != hy::PrivateRestError::None) {
                std::fprintf(stderr, "WARN: clock not synced (error=%d); trying again.\n", static_cast<int>(clock_error));
            } else if (!hy::try_get_pessimistic_server_now_ms(client->clock_publisher(), hy::fetch_clock_pair(), now_ms)) {
                std::fputs("WARN: no usable exchange time; trying again.\n", stderr);
            } else {
                const auto fetched = hy::fetch_klines_backfill(binding, kSymbol, kInterval, 2, 0, hy::PublicRestConfig{},
                                                               [now_ms] { return now_ms; }, *bars);
                if (!fetched.ok() || bars->count == 0) {
                    std::fprintf(stderr, "WARN: klines not read (transport=%d parse=%d http=%d).\n",
                                 static_cast<int>(fetched.transport), static_cast<int>(fetched.parse), fetched.http_status);
                    if (fetched.http_status == 418) wait = hy::kKlinesBackfillBanCooldownMs / 1000;
                } else if (const hy::KlineWsEvent& bar = bars->bars[bars->count - 1]; bar.close_time_ms != decided_bar_ms) {
                    if (now_ms - bar.close_time_ms > interval_ms + kPollSeconds * 1000) {
                        std::fprintf(stderr, "WARN: the newest closed bar is %" PRId64 " s old; not deciding on it.\n",
                                     (now_ms - bar.close_time_ms) / 1000);
                    } else {
                        std::array<std::string_view, 1> symbols{kSymbol};
                        const auto info = std::make_unique<hy::ParsedExchangeInfo>();
                        const auto account = std::make_unique<hy::AccountSnapshot>();
                        const auto info_error = client->fetch_exchange_info(*info, symbols);
                        const auto account_error = info_error == hy::PrivateRestError::None ? client->fetch_account(*account)
                                                                                           : info_error;
                        if (account_error != hy::PrivateRestError::None || info->symbol_count != 1 ||
                            info->symbols[0].symbol_name() != kSymbol) {
                            std::fprintf(stderr, "WARN: rules or account not read (error=%d); trying again.\n",
                                         static_cast<int>(account_error));
                        } else {
                            const auto decision = hy::decide_trader_step(config, info->symbols[0], *account, kBaseAsset,
                                                                         kQuoteAsset, bar.close, ++bar_index);
                            print_decision(bar.close_time_ms, info->symbols[0], decision);
                            decided_bar_ms = bar.close_time_ms;
                        }
                    }
                }
            }
        } catch (const std::exception& error) {
            std::fprintf(stderr, "WARN: poll failed: %s\n", error.what());
        }
        wait_seconds(wait, deadline);
    }
    std::printf("hy_trader stopped after %" PRIu64 " decisions.\n", bar_index);
    return 0;
}
