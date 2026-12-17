// PLAN-07: cross-language Research (Python) <-> Execution (C++) full-chain replay parity test
// (docs/RESEARCH_EXECUTION_PLAN.md §11).
//
// Zero Python runtime dependency: reads the offline machine-generated golden fixture
// native/tests/fixtures/plan07/spot_replay_parity.golden.json via simdjson's DOM API,
// drives real C++ StreamingEvaluator -> TargetPositionPlanner -> SpotLedgerProjection /
// DurableSpotLedgerStore bar-by-bar, and asserts exact tick-for-tick agreement across:
//   1. Window warmup and per-bar signal outputs;
//   2. Level-triggered TargetPositionPlanner side, reason, and qty_ticks (incl. cooldown,
//      feed/divergence/in-flight gates, operator reserve, max qty cap, lot lattice, dust);
//   3. CanonicalSpotExecution fills (partial fills, base/third-asset/quote fees, exact
//      duplicate redeliveries) and signed 10^-8 balance deltas against Python TradingAssetAccount;
//   4. Mid-stream process restart via DurableSpotLedgerStore::recover() + cold TargetPositionPlanner.

#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/strategy_spec_evaluator.hpp>
#include <hengyuan/strategy_spec_toml_parser.hpp>
#include <hengyuan/target_position_planner.hpp>

#include <simdjson.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

std::uint64_t process_id() {
#ifdef _WIN32
    return static_cast<std::uint64_t>(GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

std::string read_whole_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

template <std::size_t N>
bool copy_cstr(char (&dst)[N], std::string_view src) noexcept {
    if (src.size() >= N) return false;
    std::memset(dst, 0, N);
    if (!src.empty()) std::memcpy(dst, src.data(), src.size());
    return true;
}

std::optional<hy::PlannedSide> parse_planned_side(std::string_view text) {
    if (text == "None") return hy::PlannedSide::None;
    if (text == "Buy") return hy::PlannedSide::Buy;
    if (text == "Sell") return hy::PlannedSide::Sell;
    return std::nullopt;
}

std::optional<hy::PlanReason> parse_plan_reason(std::string_view text) {
    if (text == "Intent") return hy::PlanReason::Intent;
    if (text == "AtTarget") return hy::PlanReason::AtTarget;
    if (text == "Dust") return hy::PlanReason::Dust;
    if (text == "FeedInvalid") return hy::PlanReason::FeedInvalid;
    if (text == "WarmupIncomplete") return hy::PlanReason::WarmupIncomplete;
    if (text == "OrderInFlight") return hy::PlanReason::OrderInFlight;
    if (text == "CooldownActive") return hy::PlanReason::CooldownActive;
    if (text == "InvalidConfig") return hy::PlanReason::InvalidConfig;
    if (text == "PositionDiverged") return hy::PlanReason::PositionDiverged;
    return std::nullopt;
}

struct ExpectedExec {
    hy::CanonicalSpotExecution exec{};
    bool expect_already_applied{false};
    std::int64_t expected_btc_delta{0};
    std::int64_t expected_usdt_delta{0};
    std::int64_t expected_bnb_delta{0};
};

struct ExpectedStep {
    std::uint64_t bar_index{0};
    double expected_signal{std::numeric_limits<double>::quiet_NaN()};
    bool warmup_complete{false};
    bool feed_valid{false};
    bool order_in_flight_or_unknown{true};
    bool position_consistent{false};
    std::int64_t base_total_ticks{0};
    std::int64_t base_free_ticks{0};
    hy::PlannedSide expected_side{hy::PlannedSide::None};
    std::int64_t expected_qty_ticks{0};
    hy::PlanReason expected_reason{hy::PlanReason::FeedInvalid};
    bool note_not_executed{false};
    std::vector<ExpectedExec> executions;
};

struct ParityFixture {
    std::string spec_relative_path;
    std::uint32_t effective_warmup{0};
    std::size_t restart_after_bar{0};
    std::uint8_t price_scale{0};
    std::uint8_t qty_scale{0};
    std::uint8_t quote_scale{0};
    std::uint8_t commission_scale{0};
    hy::PlannerConfig planner_cfg{};
    std::int64_t opening_btc_ticks{0};
    std::int64_t opening_usdt_ticks{0};
    std::int64_t opening_bnb_ticks{0};
    std::int64_t final_btc_delta{0};
    std::int64_t final_usdt_delta{0};
    std::int64_t final_bnb_delta{0};
    std::vector<hy::Bar> bars;
    std::vector<ExpectedStep> steps;
};

bool read_i64(simdjson::dom::element elem, const char* key, std::int64_t& out) {
    return !elem[key].get_int64().get(out);
}

bool read_bool(simdjson::dom::element elem, const char* key, bool& out) {
    return !elem[key].get_bool().get(out);
}

std::optional<ParityFixture> load_parity_fixture(const std::string& json_path) {
    simdjson::dom::parser parser;
    simdjson::dom::element doc;
    if (parser.load(json_path).get(doc)) return std::nullopt;

    ParityFixture fx;
    std::string_view spec_rel;
    if (doc["spec_relative_path"].get_string().get(spec_rel)) return std::nullopt;
    fx.spec_relative_path = std::string(spec_rel);

    std::int64_t tmp = 0;
    if (!read_i64(doc, "effective_warmup", tmp) || tmp < 0) return std::nullopt;
    fx.effective_warmup = static_cast<std::uint32_t>(tmp);

    if (!read_i64(doc, "restart_after_bar", tmp) || tmp < 0) return std::nullopt;
    fx.restart_after_bar = static_cast<std::size_t>(tmp);

    simdjson::dom::element scales;
    if (doc["scales"].get(scales)) return std::nullopt;
    if (!read_i64(scales, "price_scale", tmp)) return std::nullopt;
    fx.price_scale = static_cast<std::uint8_t>(tmp);
    if (!read_i64(scales, "qty_scale", tmp)) return std::nullopt;
    fx.qty_scale = static_cast<std::uint8_t>(tmp);
    if (!read_i64(scales, "quote_scale", tmp)) return std::nullopt;
    fx.quote_scale = static_cast<std::uint8_t>(tmp);
    if (!read_i64(scales, "commission_scale", tmp)) return std::nullopt;
    fx.commission_scale = static_cast<std::uint8_t>(tmp);

    simdjson::dom::element pcfg;
    if (doc["planner_config"].get(pcfg)) return std::nullopt;
    if (!read_i64(pcfg, "target_qty_ticks", fx.planner_cfg.target_qty_ticks) ||
        !read_i64(pcfg, "min_qty_ticks", fx.planner_cfg.min_qty_ticks) ||
        !read_i64(pcfg, "step_size_ticks", fx.planner_cfg.step_size_ticks) ||
        !read_i64(pcfg, "max_qty_ticks", fx.planner_cfg.max_qty_ticks) ||
        !read_i64(pcfg, "base_reserve_ticks", fx.planner_cfg.base_reserve_ticks) ||
        !read_i64(pcfg, "cooldown_bars", tmp)) {
        return std::nullopt;
    }
    fx.planner_cfg.cooldown_bars = static_cast<std::uint32_t>(tmp);

    simdjson::dom::element opening;
    if (doc["opening_balances_ticks"].get(opening)) return std::nullopt;
    if (!read_i64(opening, "BTC", fx.opening_btc_ticks) ||
        !read_i64(opening, "USDT", fx.opening_usdt_ticks) ||
        !read_i64(opening, "BNB", fx.opening_bnb_ticks)) {
        return std::nullopt;
    }

    simdjson::dom::element final_d;
    if (doc["final_delta_ticks"].get(final_d)) return std::nullopt;
    if (!read_i64(final_d, "BTC", fx.final_btc_delta) ||
        !read_i64(final_d, "USDT", fx.final_usdt_delta) ||
        !read_i64(final_d, "BNB", fx.final_bnb_delta)) {
        return std::nullopt;
    }

    simdjson::dom::array bars_arr;
    if (doc["bars"].get_array().get(bars_arr)) return std::nullopt;
    for (simdjson::dom::element bar_el : bars_arr) {
        hy::Bar b{};
        if (bar_el["open"].get_double().get(b.open) ||
            bar_el["high"].get_double().get(b.high) ||
            bar_el["low"].get_double().get(b.low) ||
            bar_el["close"].get_double().get(b.close) ||
            bar_el["volume"].get_double().get(b.volume)) {
            return std::nullopt;
        }
        fx.bars.push_back(b);
    }

    simdjson::dom::array steps_arr;
    if (doc["steps"].get_array().get(steps_arr)) return std::nullopt;
    for (simdjson::dom::element s_el : steps_arr) {
        ExpectedStep step{};
        if (!read_i64(s_el, "bar_index", tmp) || tmp < 0) return std::nullopt;
        step.bar_index = static_cast<std::uint64_t>(tmp);

        simdjson::dom::element sig_el;
        if (s_el["expected_signal"].get(sig_el)) return std::nullopt;
        if (sig_el.is_null()) {
            step.expected_signal = std::numeric_limits<double>::quiet_NaN();
        } else if (sig_el.get_double().get(step.expected_signal)) {
            return std::nullopt;
        }

        if (!read_bool(s_el, "warmup_complete", step.warmup_complete) ||
            !read_bool(s_el, "feed_valid", step.feed_valid) ||
            !read_bool(s_el, "order_in_flight_or_unknown", step.order_in_flight_or_unknown) ||
            !read_bool(s_el, "position_consistent", step.position_consistent) ||
            !read_i64(s_el, "base_total_ticks", step.base_total_ticks) ||
            !read_i64(s_el, "base_free_ticks", step.base_free_ticks) ||
            !read_i64(s_el, "expected_qty_ticks", step.expected_qty_ticks) ||
            !read_bool(s_el, "note_not_executed", step.note_not_executed)) {
            return std::nullopt;
        }

        std::string_view side_sv;
        std::string_view reason_sv;
        if (s_el["expected_side"].get_string().get(side_sv) ||
            s_el["expected_reason"].get_string().get(reason_sv)) {
            return std::nullopt;
        }
        const auto parsed_side = parse_planned_side(side_sv);
        const auto parsed_reason = parse_plan_reason(reason_sv);
        if (!parsed_side || !parsed_reason) return std::nullopt;
        step.expected_side = *parsed_side;
        step.expected_reason = *parsed_reason;

        simdjson::dom::array execs_arr;
        if (s_el["executions"].get_array().get(execs_arr)) return std::nullopt;
        for (simdjson::dom::element e_el : execs_arr) {
            ExpectedExec ee{};
            auto& ex = ee.exec;
            ex.price_scale = fx.price_scale;
            ex.qty_scale = fx.qty_scale;
            ex.quote_scale = fx.quote_scale;
            ex.commission_scale = fx.commission_scale;

            std::int64_t sym_id = 0;
            if (!read_i64(e_el, "event_time_ms", ex.event_time_ms) ||
                !read_i64(e_el, "trade_id", ex.trade_id) ||
                !read_i64(e_el, "exchange_order_id", ex.exchange_order_id) ||
                !read_i64(e_el, "symbol_id", sym_id) ||
                !read_i64(e_el, "last_price_ticks", ex.last_price_ticks) ||
                !read_i64(e_el, "last_fill_qty_ticks", ex.last_fill_qty_ticks) ||
                !read_i64(e_el, "cumulative_filled_qty_ticks", ex.cumulative_filled_qty_ticks) ||
                !read_i64(e_el, "last_quote_qty_ticks", ex.last_quote_qty_ticks) ||
                !read_i64(e_el, "cumulative_quote_qty_ticks", ex.cumulative_quote_qty_ticks) ||
                !read_i64(e_el, "commission_ticks", ex.commission_ticks)) {
                return std::nullopt;
            }
            ex.symbol_id = static_cast<std::uint32_t>(sym_id);

            std::string_view ex_side, coid, sym, base_a, quote_a, comm_a, verdict;
            if (e_el["side"].get_string().get(ex_side) ||
                e_el["client_order_id"].get_string().get(coid) ||
                e_el["symbol"].get_string().get(sym) ||
                e_el["base_asset"].get_string().get(base_a) ||
                e_el["quote_asset"].get_string().get(quote_a) ||
                e_el["commission_asset"].get_string().get(comm_a) ||
                e_el["expected_apply_result"].get_string().get(verdict)) {
                return std::nullopt;
            }
            ex.side = (ex_side == "Buy") ? hy::OrderSide::Buy : hy::OrderSide::Sell;
            if (!copy_cstr(ex.client_order_id.id, coid) ||
                !copy_cstr(ex.symbol, sym) ||
                !copy_cstr(ex.base_asset, base_a) ||
                !copy_cstr(ex.quote_asset, quote_a) ||
                !copy_cstr(ex.commission_asset, comm_a)) {
                return std::nullopt;
            }
            ee.expect_already_applied = (verdict == "AlreadyApplied");

            simdjson::dom::element exp_delta;
            if (e_el["expected_delta_ticks"].get(exp_delta) ||
                !read_i64(exp_delta, "BTC", ee.expected_btc_delta) ||
                !read_i64(exp_delta, "USDT", ee.expected_usdt_delta) ||
                !read_i64(exp_delta, "BNB", ee.expected_bnb_delta)) {
                return std::nullopt;
            }
            step.executions.push_back(ee);
        }

        fx.steps.push_back(std::move(step));
    }

    return fx;
}

void assert_signal_equal(double actual, double expected, std::size_t bar_idx) {
    if (std::isnan(expected)) {
        EXPECT_TRUE(std::isnan(actual)) << "bar " << bar_idx << ": expected NaN, got " << actual;
    } else {
        EXPECT_DOUBLE_EQ(actual, expected) << "bar " << bar_idx;
    }
}

std::string fixture_file(const std::string& relative) {
    return (std::filesystem::path(HY_PLAN07_FIXTURE_DIR) / relative).string();
}

}  // namespace

TEST(Plan07Parity, UninterruptedReplayMatchesPythonSignalPlannerAndLedgerTickForTick) {
    const auto fx = load_parity_fixture(fixture_file("spot_replay_parity.golden.json"));
    ASSERT_TRUE(fx.has_value());
    ASSERT_EQ(fx->bars.size(), fx->steps.size());
    ASSERT_GT(fx->bars.size(), 60u);

    const std::string toml_text = read_whole_file(fixture_file(fx->spec_relative_path));
    ASSERT_FALSE(toml_text.empty());
    const auto loaded = hy::load_strategy_spec(toml_text);
    ASSERT_TRUE(loaded.ok());

    hy::StreamingEvaluator evaluator;
    ASSERT_TRUE(evaluator.init(loaded.dag));
    EXPECT_EQ(evaluator.effective_warmup(), fx->effective_warmup);

    hy::TargetPositionPlanner planner(fx->planner_cfg);
    hy::SpotLedgerProjection ledger;

    std::size_t applied_count = 0;
    std::size_t dup_count = 0;

    for (std::size_t i = 0; i < fx->bars.size(); ++i) {
        const auto& step = fx->steps[i];
        const double sig = evaluator.step(fx->bars[i]);
        assert_signal_equal(sig, step.expected_signal, i);
        EXPECT_EQ(evaluator.warmup_complete(), step.warmup_complete) << "bar " << i;

        std::int64_t base_qty_ticks = 0;
        const std::int64_t btc_bal_ticks = fx->opening_btc_ticks + ledger.balance_of("BTC");
        ASSERT_TRUE(hy::balance_to_qty_ticks(btc_bal_ticks, fx->qty_scale, base_qty_ticks)) << "bar " << i;
        EXPECT_EQ(base_qty_ticks, step.base_total_ticks) << "bar " << i;

        hy::PlannerInputs in{};
        in.target_signal = sig;
        in.base_total_ticks = base_qty_ticks;
        in.base_free_ticks = base_qty_ticks;
        in.bar_index = step.bar_index;
        in.feed_valid = step.feed_valid;
        in.warmup_complete = evaluator.warmup_complete();
        in.order_in_flight_or_unknown = step.order_in_flight_or_unknown;
        in.position_consistent = step.position_consistent;

        const auto intent = planner.plan(in);
        EXPECT_EQ(intent.side, step.expected_side) << "bar " << i;
        EXPECT_EQ(intent.qty_ticks, step.expected_qty_ticks) << "bar " << i;
        EXPECT_EQ(intent.reason, step.expected_reason) << "bar " << i;

        if (step.note_not_executed) {
            planner.note_not_executed(step.bar_index);
        }

        for (const auto& ee : step.executions) {
            const auto verdict = ledger.apply(ee.exec);
            if (ee.expect_already_applied) {
                EXPECT_EQ(verdict, hy::LedgerApplyResult::AlreadyApplied) << "trade " << ee.exec.trade_id;
                ++dup_count;
            } else {
                EXPECT_EQ(verdict, hy::LedgerApplyResult::Applied) << "trade " << ee.exec.trade_id;
                ++applied_count;
            }
            EXPECT_EQ(ledger.balance_of("BTC"), ee.expected_btc_delta) << "trade " << ee.exec.trade_id;
            EXPECT_EQ(ledger.balance_of("USDT"), ee.expected_usdt_delta) << "trade " << ee.exec.trade_id;
            EXPECT_EQ(ledger.balance_of("BNB"), ee.expected_bnb_delta) << "trade " << ee.exec.trade_id;
        }
    }

    EXPECT_GT(applied_count, 4u);
    EXPECT_GE(dup_count, 1u);
    EXPECT_EQ(ledger.balance_of("BTC"), fx->final_btc_delta);
    EXPECT_EQ(ledger.balance_of("USDT"), fx->final_usdt_delta);
    EXPECT_EQ(ledger.balance_of("BNB"), fx->final_bnb_delta);
}

TEST(Plan07Parity, DurableLedgerRestartAtMidStreamMatchesUninterruptedRunAndPython) {
    const auto fx = load_parity_fixture(fixture_file("spot_replay_parity.golden.json"));
    ASSERT_TRUE(fx.has_value());
    ASSERT_LT(fx->restart_after_bar + 1, fx->bars.size());

    const std::string toml_text = read_whole_file(fixture_file(fx->spec_relative_path));
    ASSERT_FALSE(toml_text.empty());
    const auto loaded = hy::load_strategy_spec(toml_text);
    ASSERT_TRUE(loaded.ok());

    static std::atomic<std::uint64_t> dir_seq{0};
    const auto temp_dir = std::filesystem::temp_directory_path() /
                          ("hy-plan07-parity-" + std::to_string(process_id()) + "-" + std::to_string(++dir_seq));
    std::filesystem::create_directories(temp_dir);

    struct DirGuard {
        std::filesystem::path dir;
        ~DirGuard() {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } guard{temp_dir};

    std::array<std::byte, hy::kKekSize> kek{};
    for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x21 + i);
    hy::KeyRing keys(kek);
    std::array<std::byte, hy::kKeyBlockSize> key{};
    for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(0x51 + i);
    hy::WrappedKeyRecord wrapped{};
    ASSERT_EQ(keys.add_key(1, key, wrapped), hy::KeyRingAddStatus::Ok);

    const hy::DurableSpotLedgerConfig store_cfg{
        (temp_dir / "audit.log").string(),
        hy::StoreEnvironment::Testnet,
        77,
        101,
        202,
        1,
    };

    std::uint64_t pre_restart_hash = 0;
    std::uint64_t pre_restart_seq = 0;
    std::int64_t pre_restart_btc = 0;
    std::int64_t pre_restart_usdt = 0;
    std::int64_t pre_restart_bnb = 0;

    // --- Phase 1: run bars 0..restart_after_bar, persisting every execution into DurableSpotLedgerStore ---
    {
        auto store = std::make_unique<hy::DurableSpotLedgerStore>(store_cfg, keys);
        ASSERT_TRUE(store->recover());
        hy::StreamingEvaluator evaluator;
        ASSERT_TRUE(evaluator.init(loaded.dag));
        hy::TargetPositionPlanner planner(fx->planner_cfg);

        for (std::size_t i = 0; i <= fx->restart_after_bar; ++i) {
            const auto& step = fx->steps[i];
            const double sig = evaluator.step(fx->bars[i]);
            std::int64_t base_qty = 0;
            ASSERT_TRUE(hy::balance_to_qty_ticks(
                fx->opening_btc_ticks + store->projection().balance_of("BTC"), fx->qty_scale, base_qty));
            EXPECT_EQ(base_qty, step.base_total_ticks) << "pre-restart bar " << i;

            hy::PlannerInputs in{};
            in.target_signal = sig;
            in.base_total_ticks = base_qty;
            in.base_free_ticks = base_qty;
            in.bar_index = step.bar_index;
            in.feed_valid = step.feed_valid;
            in.warmup_complete = evaluator.warmup_complete();
            in.order_in_flight_or_unknown = step.order_in_flight_or_unknown;
            in.position_consistent = step.position_consistent;

            const auto intent = planner.plan(in);
            EXPECT_EQ(intent.side, step.expected_side) << "pre-restart bar " << i;
            EXPECT_EQ(intent.qty_ticks, step.expected_qty_ticks) << "pre-restart bar " << i;
            EXPECT_EQ(intent.reason, step.expected_reason) << "pre-restart bar " << i;
            if (step.note_not_executed) planner.note_not_executed(step.bar_index);

            for (const auto& ee : step.executions) {
                const auto res = store->append_execution(ee.exec);
                EXPECT_EQ(res, ee.expect_already_applied ? hy::LedgerAppendResult::AlreadyApplied
                                                         : hy::LedgerAppendResult::Applied);
            }
        }

        pre_restart_hash = store->projection().state_hash();
        pre_restart_seq = store->wal_sequence();
        pre_restart_btc = store->projection().balance_of("BTC");
        pre_restart_usdt = store->projection().balance_of("USDT");
        pre_restart_bnb = store->projection().balance_of("BNB");
        ASSERT_GT(pre_restart_seq, 0u);
    }

    // --- Phase 2: cold restart -> recover DurableSpotLedgerStore, fresh planner & re-warmed evaluator ---
    {
        auto recovered = std::make_unique<hy::DurableSpotLedgerStore>(store_cfg, keys);
        ASSERT_TRUE(recovered->recover());
        EXPECT_EQ(recovered->status(), hy::DurableLedgerStatus::Ready);
        EXPECT_EQ(recovered->wal_sequence(), pre_restart_seq);
        EXPECT_EQ(recovered->projection().state_hash(), pre_restart_hash);
        EXPECT_EQ(recovered->projection().balance_of("BTC"), pre_restart_btc);
        EXPECT_EQ(recovered->projection().balance_of("USDT"), pre_restart_usdt);
        EXPECT_EQ(recovered->projection().balance_of("BNB"), pre_restart_bnb);

        // Fresh evaluator catches up historical closed bars; fresh level-triggered planner has zero carried state.
        hy::StreamingEvaluator evaluator;
        ASSERT_TRUE(evaluator.init(loaded.dag));
        for (std::size_t i = 0; i <= fx->restart_after_bar; ++i) {
            (void)evaluator.step(fx->bars[i]);
        }
        hy::TargetPositionPlanner planner(fx->planner_cfg);

        for (std::size_t i = fx->restart_after_bar + 1; i < fx->bars.size(); ++i) {
            const auto& step = fx->steps[i];
            const double sig = evaluator.step(fx->bars[i]);
            assert_signal_equal(sig, step.expected_signal, i);

            std::int64_t base_qty = 0;
            ASSERT_TRUE(hy::balance_to_qty_ticks(
                fx->opening_btc_ticks + recovered->projection().balance_of("BTC"), fx->qty_scale, base_qty));
            EXPECT_EQ(base_qty, step.base_total_ticks) << "post-restart bar " << i;

            hy::PlannerInputs in{};
            in.target_signal = sig;
            in.base_total_ticks = base_qty;
            in.base_free_ticks = base_qty;
            in.bar_index = step.bar_index;
            in.feed_valid = step.feed_valid;
            in.warmup_complete = evaluator.warmup_complete();
            in.order_in_flight_or_unknown = step.order_in_flight_or_unknown;
            in.position_consistent = step.position_consistent;

            const auto intent = planner.plan(in);
            EXPECT_EQ(intent.side, step.expected_side) << "post-restart bar " << i;
            EXPECT_EQ(intent.qty_ticks, step.expected_qty_ticks) << "post-restart bar " << i;
            EXPECT_EQ(intent.reason, step.expected_reason) << "post-restart bar " << i;
            if (step.note_not_executed) planner.note_not_executed(step.bar_index);

            for (const auto& ee : step.executions) {
                const auto res = recovered->append_execution(ee.exec);
                EXPECT_EQ(res, ee.expect_already_applied ? hy::LedgerAppendResult::AlreadyApplied
                                                         : hy::LedgerAppendResult::Applied);
                EXPECT_EQ(recovered->projection().balance_of("BTC"), ee.expected_btc_delta);
                EXPECT_EQ(recovered->projection().balance_of("USDT"), ee.expected_usdt_delta);
                EXPECT_EQ(recovered->projection().balance_of("BNB"), ee.expected_bnb_delta);
            }
        }

        EXPECT_EQ(recovered->projection().balance_of("BTC"), fx->final_btc_delta);
        EXPECT_EQ(recovered->projection().balance_of("USDT"), fx->final_usdt_delta);
        EXPECT_EQ(recovered->projection().balance_of("BNB"), fx->final_bnb_delta);
    }
}
