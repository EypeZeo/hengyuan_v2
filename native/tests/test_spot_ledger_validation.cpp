// LEDGER-01 mutation sweep (docs/MUTATION_SWEEP.md): the boundaries of the canonical execution's validation and of the exact rescale. The sequence tests feed only
// valid events, so a guard that is loosened or tightened by one tick, one character or one scale step is not noticed by them; here every guard is pinned from both
// sides, one field at a time.
#include <gtest/gtest.h>
#include <hengyuan/spot_ledger_projection.hpp>

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace {

template <std::size_t N>
void set_text(char (&dst)[N], std::string_view text) {
    std::memset(dst, 0, N);
    std::memcpy(dst, text.data(), text.size() < N ? text.size() : N);
}

hy::CanonicalSpotExecution good() {
    hy::CanonicalSpotExecution e{};
    e.event_time_ms = 1'700'000'000'000;
    e.trade_id = 1;
    e.exchange_order_id = 9001;
    e.symbol_id = 0;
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
    e.commission_ticks = 100;
    e.client_order_id = hy::make_client_order_id(1'700'000'000'000, 1, 0);
    set_text(e.symbol, "BTCUSDT");
    set_text(e.base_asset, "BTC");
    set_text(e.quote_asset, "USDT");
    set_text(e.commission_asset, "BNB");
    return e;
}

template <class Mutate>
bool valid_after(Mutate&& mutate) {
    auto e = good();
    mutate(e);
    return hy::valid_canonical_execution(e);
}

template <std::size_t N>
void fill_chars(char (&dst)[N], char c, std::size_t count) {
    std::memset(dst, 0, N);
    for (std::size_t i = 0; i < count && i < N; ++i) dst[i] = c;
}

TEST(SpotLedgerValidation, TheBaselineEventsAreValid) {
    EXPECT_TRUE(hy::valid_canonical_execution(good()));
    EXPECT_TRUE(valid_after([](auto& e) { e.side = hy::OrderSide::Sell; }));
    EXPECT_TRUE(valid_after([](auto& e) {
        e.commission_ticks = 0;
        e.commission_scale = 0;
        std::memset(e.commission_asset, 0, sizeof(e.commission_asset));
    }));
}

TEST(SpotLedgerValidation, ScalarFieldsAreCheckedAtTheirBoundaries) {
    EXPECT_FALSE(valid_after([](auto& e) { e.event_time_ms = 0; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.event_time_ms = -1; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.event_time_ms = 1; }));

    EXPECT_FALSE(valid_after([](auto& e) { e.trade_id = -1; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.trade_id = 0; }));

    EXPECT_FALSE(valid_after([](auto& e) { e.exchange_order_id = 0; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.exchange_order_id = -1; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.exchange_order_id = 1; }));

    EXPECT_FALSE(valid_after([](auto& e) { e.side = static_cast<hy::OrderSide>(7); }));

    EXPECT_FALSE(valid_after([](auto& e) { e.last_price_ticks = 0; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.last_price_ticks = -1; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.last_price_ticks = 1; }));

    EXPECT_FALSE(valid_after([](auto& e) { e.last_fill_qty_ticks = 0; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.last_fill_qty_ticks = -1; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.last_fill_qty_ticks = 1; e.cumulative_filled_qty_ticks = 1; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.cumulative_filled_qty_ticks = e.last_fill_qty_ticks - 1; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.cumulative_filled_qty_ticks = e.last_fill_qty_ticks; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.cumulative_filled_qty_ticks = e.last_fill_qty_ticks + 1; }));

    EXPECT_FALSE(valid_after([](auto& e) { e.last_quote_qty_ticks = 0; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.last_quote_qty_ticks = -1; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.last_quote_qty_ticks = 1; e.cumulative_quote_qty_ticks = 1; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.cumulative_quote_qty_ticks = e.last_quote_qty_ticks - 1; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.cumulative_quote_qty_ticks = e.last_quote_qty_ticks; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.cumulative_quote_qty_ticks = e.last_quote_qty_ticks + 1; }));

    EXPECT_FALSE(valid_after([](auto& e) { e.commission_ticks = -1; }));
}

TEST(SpotLedgerValidation, EveryScaleMayBeAtMostEighteen) {
    EXPECT_TRUE(valid_after([](auto& e) { e.price_scale = 18; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.price_scale = 19; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.qty_scale = 18; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.qty_scale = 19; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.quote_scale = 18; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.quote_scale = 19; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.commission_scale = 18; }));
    EXPECT_FALSE(valid_after([](auto& e) { e.commission_scale = 19; }));
    EXPECT_TRUE(valid_after([](auto& e) { e.price_scale = 0; e.qty_scale = 0; e.quote_scale = 0; }));
}

TEST(SpotLedgerValidation, ClientOrderIdAcceptsExactlyItsAlphabetAndLength) {
    const auto with_id = [](std::string_view text) {
        return valid_after([&](auto& e) { set_text(e.client_order_id.id, text); });
    };
    EXPECT_FALSE(with_id(""));
    EXPECT_TRUE(with_id("a"));
    EXPECT_TRUE(with_id(std::string(sizeof(hy::ClientOrderId{}.id) - 1, 'x')));
    EXPECT_FALSE(valid_after([](auto& e) { fill_chars(e.client_order_id.id, 'x', sizeof(e.client_order_id.id)); }));
    for (const char c : std::string_view("AZaz09-_.:/")) EXPECT_TRUE(with_id(std::string("x") + c + "y")) << "char " << c;
    for (const char c : std::string_view("@[`{;, +=^~!#")) EXPECT_FALSE(with_id(std::string("x") + c + "y")) << "char " << c;
    // the first and the last position are checked as well, and a byte after the terminator must be zero
    EXPECT_FALSE(with_id(std::string("[") + "xy"));
    EXPECT_FALSE(with_id(std::string("xy") + "["));
    EXPECT_FALSE(valid_after([](auto& e) { set_text(e.client_order_id.id, "abc"); e.client_order_id.id[5] = 'x'; }));
    EXPECT_FALSE(valid_after([](auto& e) {
        set_text(e.client_order_id.id, "abc");
        e.client_order_id.id[sizeof(e.client_order_id.id) - 1] = 'x';
    }));
}

TEST(SpotLedgerValidation, SymbolAcceptsUpperCaseLettersAndDigitsOnly) {
    const auto with_symbol = [](std::string_view text) {
        return valid_after([&](auto& e) { set_text(e.symbol, text); });
    };
    EXPECT_FALSE(with_symbol(""));
    EXPECT_TRUE(with_symbol("A"));
    EXPECT_TRUE(with_symbol(std::string(sizeof(hy::CanonicalSpotExecution{}.symbol) - 1, 'Z')));
    EXPECT_FALSE(valid_after([](auto& e) { fill_chars(e.symbol, 'Z', sizeof(e.symbol)); }));
    for (const char c : std::string_view("AZ09")) EXPECT_TRUE(with_symbol(std::string("B") + c + "C")) << "char " << c;
    for (const char c : std::string_view("@[a/:-_ ")) EXPECT_FALSE(with_symbol(std::string("B") + c + "C")) << "char " << c;
    EXPECT_FALSE(with_symbol("[BC"));
    EXPECT_FALSE(with_symbol("BC["));
    EXPECT_FALSE(valid_after([](auto& e) { set_text(e.symbol, "BTC"); e.symbol[5] = 'X'; }));
    EXPECT_FALSE(valid_after([](auto& e) { set_text(e.symbol, "BTC"); e.symbol[sizeof(e.symbol) - 1] = 'X'; }));
}

TEST(SpotLedgerValidation, AssetNamesAcceptUpperCaseDigitsAndUnderscoreUpToFifteenCharacters) {
    EXPECT_FALSE(hy::valid_ledger_asset(""));
    EXPECT_TRUE(hy::valid_ledger_asset("A"));
    EXPECT_TRUE(hy::valid_ledger_asset(std::string(hy::kLedgerAssetNameLen - 1, 'A')));
    EXPECT_FALSE(hy::valid_ledger_asset(std::string(hy::kLedgerAssetNameLen, 'A')));
    for (const char c : std::string_view("AZ09_")) EXPECT_TRUE(hy::valid_ledger_asset(std::string("B") + c + "C")) << "char " << c;
    for (const char c : std::string_view("@[a/:^` -")) EXPECT_FALSE(hy::valid_ledger_asset(std::string("B") + c + "C")) << "char " << c;
    EXPECT_FALSE(hy::valid_ledger_asset("[BC"));
    EXPECT_FALSE(hy::valid_ledger_asset("BC["));

    const auto with_base = [](std::string_view text) { return valid_after([&](auto& e) { set_text(e.base_asset, text); }); };
    const auto with_quote = [](std::string_view text) { return valid_after([&](auto& e) { set_text(e.quote_asset, text); }); };
    const auto with_fee = [](std::string_view text) { return valid_after([&](auto& e) { set_text(e.commission_asset, text); }); };
    EXPECT_FALSE(with_base(""));
    EXPECT_FALSE(with_quote(""));
    EXPECT_FALSE(with_fee(""));  // a commission was paid, so its asset must be named
    EXPECT_TRUE(with_base(std::string(hy::kLedgerAssetNameLen - 1, 'A')));
    EXPECT_TRUE(with_quote(std::string(hy::kLedgerAssetNameLen - 1, 'A')));
    EXPECT_TRUE(with_fee(std::string(hy::kLedgerAssetNameLen - 1, 'A')));
    EXPECT_FALSE(valid_after([](auto& e) { fill_chars(e.base_asset, 'A', sizeof(e.base_asset)); }));
    EXPECT_FALSE(valid_after([](auto& e) { fill_chars(e.quote_asset, 'A', sizeof(e.quote_asset)); }));
    EXPECT_FALSE(valid_after([](auto& e) { fill_chars(e.commission_asset, 'A', sizeof(e.commission_asset)); }));
    EXPECT_FALSE(with_base("btc"));
    EXPECT_FALSE(with_quote("usdt"));
    EXPECT_FALSE(with_fee("bnb"));
    EXPECT_FALSE(valid_after([](auto& e) { set_text(e.base_asset, "BTC"); e.base_asset[6] = 'X'; }));
    EXPECT_FALSE(valid_after([](auto& e) { set_text(e.quote_asset, "USDT"); e.quote_asset[sizeof(e.quote_asset) - 1] = 'X'; }));
    EXPECT_FALSE(valid_after([](auto& e) { set_text(e.commission_asset, "BNB"); e.commission_asset[sizeof(e.commission_asset) - 1] = 'X'; }));
    EXPECT_FALSE(with_quote("BTC"));  // base and quote are the same asset
}

TEST(SpotLedgerValidation, ACommissionOfZeroCarriesNeitherScaleNorAsset) {
    const auto zero_fee = [](auto&& tweak) {
        return valid_after([&](auto& e) {
            e.commission_ticks = 0;
            e.commission_scale = 0;
            std::memset(e.commission_asset, 0, sizeof(e.commission_asset));
            tweak(e);
        });
    };
    EXPECT_TRUE(zero_fee([](auto&) {}));
    EXPECT_FALSE(zero_fee([](auto& e) { e.commission_scale = 1; }));
    EXPECT_FALSE(zero_fee([](auto& e) { e.commission_asset[0] = 'B'; }));
    EXPECT_FALSE(zero_fee([](auto& e) { e.commission_asset[sizeof(e.commission_asset) - 1] = 'B'; }));
    EXPECT_FALSE(zero_fee([](auto& e) { e.commission_asset[5] = 'B'; }));
}

TEST(SpotLedgerValidation, RescaleIsExactAndRefusesWhatItWouldRoundOrOverflow) {
    std::int64_t out = -777;
    EXPECT_TRUE(hy::ledger_rescale_exact(12'345, 3, 3, out));
    EXPECT_EQ(out, 12'345);
    EXPECT_TRUE(hy::ledger_rescale_exact(12'345, 18, 18, out));
    EXPECT_EQ(out, 12'345);

    EXPECT_TRUE(hy::ledger_rescale_exact(7, 2, 5, out));
    EXPECT_EQ(out, 7'000);
    EXPECT_TRUE(hy::ledger_rescale_exact(-7, 2, 5, out));
    EXPECT_EQ(out, -7'000);
    EXPECT_TRUE(hy::ledger_rescale_exact(0, 0, 18, out));
    EXPECT_EQ(out, 0);

    EXPECT_TRUE(hy::ledger_rescale_exact(7'000, 5, 2, out));
    EXPECT_EQ(out, 7);
    EXPECT_TRUE(hy::ledger_rescale_exact(-7'000, 5, 2, out));
    EXPECT_EQ(out, -7);
    EXPECT_TRUE(hy::ledger_rescale_exact(0, 18, 0, out));
    EXPECT_EQ(out, 0);
    EXPECT_TRUE(hy::ledger_rescale_exact(1'000'000'000'000'000'000LL, 18, 0, out));
    EXPECT_EQ(out, 1);
    // never round a real fill or a fee: any remainder, of either sign, refuses
    EXPECT_FALSE(hy::ledger_rescale_exact(7'001, 5, 2, out));
    EXPECT_FALSE(hy::ledger_rescale_exact(-7'001, 5, 2, out));
    EXPECT_FALSE(hy::ledger_rescale_exact(1, 1, 0, out));
    EXPECT_FALSE(hy::ledger_rescale_exact(-1, 1, 0, out));
    EXPECT_FALSE(hy::ledger_rescale_exact(999, 18, 15, out));
    EXPECT_FALSE(hy::ledger_rescale_exact(1'000'000'000'000'000'001LL, 18, 0, out));
    EXPECT_FALSE(hy::ledger_rescale_exact(11, 1, 0, out));

    // scales beyond 18 are refused, from either side, while 18 itself is fine
    EXPECT_FALSE(hy::ledger_rescale_exact(1, 19, 0, out));
    EXPECT_FALSE(hy::ledger_rescale_exact(1, 0, 19, out));
    EXPECT_FALSE(hy::ledger_rescale_exact(1, 19, 19, out));
    EXPECT_TRUE(hy::ledger_rescale_exact(1, 0, 18, out));
    EXPECT_EQ(out, 1'000'000'000'000'000'000LL);
    EXPECT_TRUE(hy::ledger_rescale_exact(1, 18, 18, out));

    // overflow when scaling up: the last value that fits and the first that does not, on both sides
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    EXPECT_TRUE(hy::ledger_rescale_exact(kMax / 10, 0, 1, out));
    EXPECT_EQ(out, (kMax / 10) * 10);
    EXPECT_FALSE(hy::ledger_rescale_exact(kMax / 10 + 1, 0, 1, out));
    EXPECT_TRUE(hy::ledger_rescale_exact(kMin / 10, 0, 1, out));
    EXPECT_EQ(out, (kMin / 10) * 10);
    EXPECT_FALSE(hy::ledger_rescale_exact(kMin / 10 - 1, 0, 1, out));
    EXPECT_TRUE(hy::ledger_rescale_exact(9, 0, 18, out));
    EXPECT_EQ(out, 9'000'000'000'000'000'000LL);
    EXPECT_FALSE(hy::ledger_rescale_exact(10, 0, 18, out));
    EXPECT_TRUE(hy::ledger_rescale_exact(-9, 0, 18, out));
    EXPECT_EQ(out, -9'000'000'000'000'000'000LL);
    EXPECT_FALSE(hy::ledger_rescale_exact(-10, 0, 18, out));
}

using Projection = hy::SpotLedgerProjection;
using Result = hy::LedgerApplyResult;

// The nth fill (1-based) of an order: every fill is 1.000 BTC at 100.00 for 100.0000 USDT, with the 0.00000100 BNB fee of good().
hy::CanonicalSpotExecution fill(std::int64_t order_id, std::int64_t trade_id, std::int64_t nth, hy::OrderSide side = hy::OrderSide::Buy) {
    auto e = good();
    e.exchange_order_id = order_id;
    e.trade_id = trade_id;
    e.side = side;
    e.cumulative_filled_qty_ticks = nth * e.last_fill_qty_ticks;
    e.cumulative_quote_qty_ticks = nth * e.last_quote_qty_ticks;
    return e;
}

std::unique_ptr<Projection::ProjectionSeed> seed_with(std::initializer_list<std::pair<const char*, std::int64_t>> assets) {
    auto seed = std::make_unique<Projection::ProjectionSeed>();
    std::size_t i = 0;
    for (const auto& [name, balance] : assets) {
        set_text(seed->assets[i].asset, name);
        seed->assets[i].balance_ticks = balance;
        ++i;
    }
    return seed;
}

TEST(SpotLedgerValidation, SingleCharacterAssetNamesAreRealNames) {
    EXPECT_TRUE(valid_after([](auto& e) { set_text(e.base_asset, "A"); set_text(e.quote_asset, "B"); }));
    EXPECT_TRUE(valid_after([](auto& e) { set_text(e.base_asset, "A"); set_text(e.quote_asset, "B"); set_text(e.commission_asset, "C"); }));
    EXPECT_TRUE(valid_after([](auto& e) { set_text(e.symbol, "A"); }));
    EXPECT_TRUE(valid_after([](auto& e) { set_text(e.client_order_id.id, "a"); }));
    const std::int64_t big = 1'000'000'000'000;
    auto seed = seed_with({{"A", big}, {"B", -big}});
    Projection projection;
    ASSERT_TRUE(projection.load_seed(*seed));
    EXPECT_EQ(projection.balance_of("A"), big);
    EXPECT_EQ(projection.balance_of("B"), -big);
    auto e = good();
    set_text(e.base_asset, "A");
    set_text(e.quote_asset, "B");
    set_text(e.commission_asset, "C");
    ASSERT_EQ(projection.apply(e), Result::Applied);
    EXPECT_EQ(projection.balance_of("A"), big + 100'000'000);
    EXPECT_EQ(projection.balance_of("C"), -100);
}

TEST(SpotLedgerValidation, CheckedAddRefusesExactlyWhatOverflows) {
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    std::int64_t out = 0;
    EXPECT_TRUE(hy::ledger_checked_add(kMax - 1, 1, out));
    EXPECT_EQ(out, kMax);
    EXPECT_FALSE(hy::ledger_checked_add(kMax, 1, out));
    EXPECT_FALSE(hy::ledger_checked_add(kMax - 1, 2, out));
    EXPECT_TRUE(hy::ledger_checked_add(kMin + 1, -1, out));
    EXPECT_EQ(out, kMin);
    EXPECT_FALSE(hy::ledger_checked_add(kMin, -1, out));
    EXPECT_FALSE(hy::ledger_checked_add(kMin + 1, -2, out));
    EXPECT_TRUE(hy::ledger_checked_add(kMax, 0, out));
    EXPECT_EQ(out, kMax);
    EXPECT_TRUE(hy::ledger_checked_add(kMin, 0, out));
    EXPECT_EQ(out, kMin);
    EXPECT_TRUE(hy::ledger_checked_add(kMax, kMin, out));
    EXPECT_EQ(out, -1);
    EXPECT_TRUE(hy::ledger_checked_add(kMin, kMax, out));
    EXPECT_EQ(out, -1);
    EXPECT_TRUE(hy::ledger_checked_add(5, -7, out));
    EXPECT_EQ(out, -2);
}

// check() is the dry run the durable store consults before it writes a frame: an event that cannot be applied must be refused there, on every leg and for both sides.
TEST(SpotLedgerValidation, ADoomedFillIsRefusedByTheDryRunAndLeavesTheLedgerUntouched) {
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    struct Case {
        const char* what;
        hy::OrderSide side;
        const char* asset;
        std::int64_t balance;
    };
    const Case cases[] = {
        {"buy: the base asset would overflow upwards", hy::OrderSide::Buy, "BTC", kMax - 10},
        {"buy: the quote asset would overflow downwards", hy::OrderSide::Buy, "USDT", kMin + 10},
        {"buy: the fee would overflow downwards", hy::OrderSide::Buy, "BNB", kMin + 10},
        {"sell: the base asset would overflow downwards", hy::OrderSide::Sell, "BTC", kMin + 10},
        {"sell: the quote asset would overflow upwards", hy::OrderSide::Sell, "USDT", kMax - 10},
        {"sell: the fee would overflow downwards", hy::OrderSide::Sell, "BNB", kMin + 10},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.what);
        auto seed = seed_with({{c.asset, c.balance}});
        Projection projection;
        ASSERT_TRUE(projection.load_seed(*seed));
        const auto before = projection.state_hash();
        const auto e = fill(9001, 1, 1, c.side);
        EXPECT_EQ(projection.check(e), Result::ArithmeticOverflow);
        EXPECT_EQ(projection.apply(e), Result::ArithmeticOverflow);
        EXPECT_EQ(projection.state_hash(), before);
        EXPECT_EQ(projection.event_count(), 0u);
        EXPECT_EQ(projection.balance_of(c.asset), c.balance);
    }
    // the same fills do fit when nothing is near the limit, and the ledger then moves in the direction of the side
    for (const auto side : {hy::OrderSide::Buy, hy::OrderSide::Sell}) {
        Projection projection;
        const auto e = fill(9001, 1, 1, side);
        EXPECT_EQ(projection.check(e), Result::Applied);
        ASSERT_EQ(projection.apply(e), Result::Applied);
        const std::int64_t sign = side == hy::OrderSide::Buy ? 1 : -1;
        EXPECT_EQ(projection.balance_of("BTC"), sign * 100'000'000);
        EXPECT_EQ(projection.balance_of("USDT"), -sign * 10'000'000'000);
        EXPECT_EQ(projection.balance_of("BNB"), -100);
    }
}

TEST(SpotLedgerValidation, AnOrderIsBoundToItsClientOrderId) {
    Projection projection;
    ASSERT_EQ(projection.apply(fill(9001, 1, 1)), Result::Applied);
    auto other = fill(9001, 2, 2);
    set_text(other.client_order_id.id, "someone-else");
    EXPECT_EQ(projection.check(other), Result::DuplicateConflict);
    EXPECT_EQ(projection.apply(other), Result::DuplicateConflict);
    EXPECT_EQ(projection.event_count(), 1u);
    EXPECT_EQ(projection.apply(fill(9001, 2, 2)), Result::Applied);
}

TEST(SpotLedgerValidation, TheOrderTableAndTheEventLogHaveFixedCapacity) {
    {
        Projection projection;
        for (std::size_t i = 0; i < hy::kLedgerMaxOrders; ++i) {
            ASSERT_EQ(projection.apply(fill(100 + static_cast<std::int64_t>(i), 1, 1)), Result::Applied) << i;
        }
        EXPECT_EQ(projection.order_count(), hy::kLedgerMaxOrders);
        const auto one_more = fill(5000, 1, 1);
        EXPECT_EQ(projection.check(one_more), Result::CapacityExceeded);
        EXPECT_EQ(projection.apply(one_more), Result::CapacityExceeded);
        EXPECT_EQ(projection.order_count(), hy::kLedgerMaxOrders);
        EXPECT_FALSE(projection.has_order(5000));
        EXPECT_TRUE(projection.has_order(100));
        // an order the table already holds is not "one more"
        EXPECT_EQ(projection.apply(fill(100, 2, 2)), Result::Applied);
    }
    {
        Projection projection;
        for (std::size_t n = 1; n <= hy::kLedgerMaxEvents; ++n) {
            ASSERT_EQ(projection.apply(fill(9001, static_cast<std::int64_t>(n), static_cast<std::int64_t>(n))), Result::Applied) << n;
        }
        EXPECT_EQ(projection.event_count(), hy::kLedgerMaxEvents);
        const auto beyond = fill(9001, static_cast<std::int64_t>(hy::kLedgerMaxEvents) + 1, static_cast<std::int64_t>(hy::kLedgerMaxEvents) + 1);
        EXPECT_EQ(projection.check(beyond), Result::CapacityExceeded);
        EXPECT_EQ(projection.apply(beyond), Result::CapacityExceeded);
        EXPECT_EQ(projection.event_count(), hy::kLedgerMaxEvents);
        // a redelivery is still recognised when the log is full
        EXPECT_EQ(projection.apply(fill(9001, 1, 1)), Result::AlreadyApplied);
    }
}

TEST(SpotLedgerValidation, TheAssetTableCountsOnlyAssetsThatAreNew) {
    // full table of one-character names: nothing new fits, everything held does
    auto full = seed_with({{"A", 0}, {"B", 0}, {"C", 0}, {"D", 0}, {"E", 0}, {"F", 0}, {"G", 0}, {"H", 0}});
    {
        Projection projection;
        ASSERT_TRUE(projection.load_seed(*full));
        auto held = good();
        set_text(held.base_asset, "A");
        set_text(held.quote_asset, "B");
        set_text(held.commission_asset, "C");
        EXPECT_EQ(projection.check(held), Result::Applied);
        auto new_base = held;
        set_text(new_base.base_asset, "NEWBASE");
        EXPECT_EQ(projection.check(new_base), Result::CapacityExceeded);
        auto new_quote = held;
        set_text(new_quote.quote_asset, "NEWQUOTE");
        EXPECT_EQ(projection.check(new_quote), Result::CapacityExceeded);
        auto new_fee = held;
        set_text(new_fee.commission_asset, "NEWFEE");
        EXPECT_EQ(projection.check(new_fee), Result::CapacityExceeded);
        EXPECT_EQ(projection.apply(new_fee), Result::CapacityExceeded);
        EXPECT_EQ(projection.event_count(), 0u);
    }
    // six assets held leave room for exactly two new ones: a fee in the base or the quote asset needs no room of its own
    auto six = seed_with({{"A", 0}, {"B", 0}, {"C", 0}, {"D", 0}, {"E", 0}, {"F", 0}});
    const auto with = [&](const char* fee_asset) {
        Projection projection;
        EXPECT_TRUE(projection.load_seed(*six));
        auto e = good();
        set_text(e.base_asset, "XBASE");
        set_text(e.quote_asset, "YQUOTE");
        set_text(e.commission_asset, fee_asset);
        const auto verdict = projection.check(e);
        EXPECT_EQ(projection.apply(e), verdict);
        return verdict;
    };
    EXPECT_EQ(with("XBASE"), Result::Applied);
    EXPECT_EQ(with("YQUOTE"), Result::Applied);
    EXPECT_EQ(with("A"), Result::Applied);
    EXPECT_EQ(with("ZFEE"), Result::CapacityExceeded);
    {
        Projection projection;
        ASSERT_TRUE(projection.load_seed(*six));
        auto e = good();
        set_text(e.base_asset, "XBASE");
        set_text(e.quote_asset, "YQUOTE");
        e.commission_ticks = 0;
        e.commission_scale = 0;
        std::memset(e.commission_asset, 0, sizeof(e.commission_asset));
        EXPECT_EQ(projection.check(e), Result::Applied);
    }
}

TEST(SpotLedgerValidation, OrderAndFenceQueriesSeeOnlyWhatIsHeld) {
    Projection projection;
    EXPECT_FALSE(projection.is_fenced(0));
    EXPECT_FALSE(projection.has_order(9001));
    ASSERT_EQ(projection.apply(fill(9001, 1, 1)), Result::Applied);
    ASSERT_EQ(projection.apply(fill(9002, 1, 1)), Result::Applied);
    EXPECT_TRUE(projection.has_order(9001));
    EXPECT_FALSE(projection.has_order(9003));
    EXPECT_FALSE(projection.is_fenced(9002));
    auto seed = std::make_unique<Projection::ProjectionSeed>();
    const std::int64_t live[] = {9001};
    ASSERT_TRUE(projection.export_seed(live, 1'700'000'000'000, hy::kLedgerDefaultFenceRetentionMs, *seed));
    Projection next;
    ASSERT_TRUE(next.load_seed(*seed));
    EXPECT_EQ(next.fence_count(), 1u);
    EXPECT_TRUE(next.is_fenced(9002));
    EXPECT_FALSE(next.is_fenced(0));  // an empty slot is not a fence
    EXPECT_FALSE(next.is_fenced(9001));
    EXPECT_TRUE(next.has_order(9001));
    EXPECT_FALSE(next.has_order(9002));
    EXPECT_EQ(next.apply(fill(9002, 2, 2)), Result::RetiredOrder);
}

TEST(SpotLedgerValidation, ExportRefusesANonPositiveClockAndANegativeRetention) {
    Projection projection;
    ASSERT_EQ(projection.apply(fill(9001, 1, 1)), Result::Applied);
    auto seed = std::make_unique<Projection::ProjectionSeed>();
    const std::int64_t none[] = {0};
    const std::span<const std::int64_t> nobody(none, 0);
    EXPECT_FALSE(projection.export_seed(nobody, 0, 1000, *seed));
    EXPECT_FALSE(projection.export_seed(nobody, -1, 1000, *seed));
    EXPECT_TRUE(projection.export_seed(nobody, 1, 1000, *seed));
    EXPECT_FALSE(projection.export_seed(nobody, 5000, -1, *seed));
    EXPECT_TRUE(projection.export_seed(nobody, 5000, 0, *seed));
    EXPECT_EQ(seed->fence_count, 1u);
    EXPECT_EQ(seed->order_count, 0u);
}

TEST(SpotLedgerValidation, ASeedIsLoadedOnlyWhenItIsWellFormed) {
    const auto base_seed = [] {
        auto seed = seed_with({{"BTC", 5}, {"USDT", -5}});
        seed->order_count = 2;
        for (std::size_t i = 0; i < 2; ++i) {
            seed->orders[i].exchange_order_id = static_cast<std::int64_t>(i) + 1;  // 1 is a legal id
            set_text(seed->orders[i].client_order_id.id, i == 0 ? "first" : "second");
            seed->orders[i].cumulative_filled_qty_ticks = 0;  // 0 is legal
            seed->orders[i].cumulative_quote_qty_ticks = 0;
        }
        seed->fence_count = 2;
        seed->fences[0] = {100, 1};  // 1 is a legal retirement time
        seed->fences[1] = {101, 2};
        return seed;
    };
    const auto loads = [&](auto&& tweak) {
        auto seed = base_seed();
        tweak(*seed);
        Projection projection;
        return projection.load_seed(*seed);
    };
    EXPECT_TRUE(loads([](auto&) {}));

    EXPECT_FALSE(loads([](auto& s) { s.orders[0].exchange_order_id = 0; }));
    EXPECT_FALSE(loads([](auto& s) { s.orders[1].exchange_order_id = -3; }));
    EXPECT_FALSE(loads([](auto& s) { set_text(s.orders[0].client_order_id.id, ""); }));
    EXPECT_FALSE(loads([](auto& s) { s.orders[0].cumulative_filled_qty_ticks = -1; }));
    EXPECT_FALSE(loads([](auto& s) { s.orders[0].cumulative_quote_qty_ticks = -1; }));
    EXPECT_FALSE(loads([](auto& s) { s.orders[1].exchange_order_id = s.orders[0].exchange_order_id; }));  // the first order is compared as well
    EXPECT_FALSE(loads([](auto& s) { s.orders[0].exchange_order_id = s.orders[1].exchange_order_id; }));

    EXPECT_FALSE(loads([](auto& s) { s.fences[0].exchange_order_id = 0; }));
    EXPECT_FALSE(loads([](auto& s) { s.fences[0].exchange_order_id = -1; }));
    EXPECT_FALSE(loads([](auto& s) { s.fences[1].retired_at_ms = 0; }));
    EXPECT_FALSE(loads([](auto& s) { s.fences[1].retired_at_ms = -1; }));
    EXPECT_FALSE(loads([](auto& s) { s.fences[0].exchange_order_id = s.orders[1].exchange_order_id; }));  // a fence that is also a live order
    EXPECT_FALSE(loads([](auto& s) { s.fences[1].exchange_order_id = s.fences[0].exchange_order_id; }));  // a repeated fence

    EXPECT_FALSE(loads([](auto& s) { set_text(s.assets[0].asset, "btc"); }));
    EXPECT_FALSE(loads([](auto& s) { set_text(s.assets[1].asset, "BTC"); }));  // a repeated asset
    EXPECT_FALSE(loads([](auto& s) { s.assets[3].balance_ticks = 1; }));       // balance in an unnamed slot
    EXPECT_FALSE(loads([](auto& s) { s.assets[3].asset[4] = 'X'; }));          // garbage behind an empty name
    EXPECT_TRUE(loads([](auto& s) { set_text(s.assets[2].asset, "A"); }));      // a one-character name is a name, not an empty slot

    // counts at the limit are fine, one beyond is refused before anything is read
    {
        auto seed = std::make_unique<Projection::ProjectionSeed>();
        seed->order_count = hy::kLedgerMaxOrders;
        for (std::size_t i = 0; i < hy::kLedgerMaxOrders; ++i) {
            seed->orders[i].exchange_order_id = static_cast<std::int64_t>(i) + 1;
            set_text(seed->orders[i].client_order_id.id, "o");
        }
        Projection projection;
        EXPECT_TRUE(projection.load_seed(*seed));
        seed->order_count = hy::kLedgerMaxOrders + 1;
        Projection other;
        EXPECT_FALSE(other.load_seed(*seed));
    }
    {
        auto seed = std::make_unique<Projection::ProjectionSeed>();
        seed->fence_count = hy::kLedgerMaxFences;
        for (std::size_t i = 0; i < hy::kLedgerMaxFences; ++i) seed->fences[i] = {static_cast<std::int64_t>(i) + 1, 1};
        Projection projection;
        EXPECT_TRUE(projection.load_seed(*seed));
        EXPECT_EQ(projection.fence_count(), hy::kLedgerMaxFences);
        seed->fence_count = hy::kLedgerMaxFences + 1;
        Projection other;
        EXPECT_FALSE(other.load_seed(*seed));
    }
    // only an empty projection takes a seed
    {
        Projection projection;
        ASSERT_EQ(projection.apply(fill(9001, 1, 1)), Result::Applied);
        auto seed = base_seed();
        EXPECT_FALSE(projection.load_seed(*seed));
        Projection with_assets_only;
        auto first = seed_with({{"A", 1}});
        ASSERT_TRUE(with_assets_only.load_seed(*first));
        auto second = base_seed();
        EXPECT_FALSE(with_assets_only.load_seed(*second));
    }
}

// Golden values. The event hash is what the WAL frames carry and the state hash is what a checkpoint and a seed are checked against at recovery, so a change in
// either (the field order, a constant) must be a deliberate format change, not a side effect.
TEST(SpotLedgerValidation, TheHashesAreStableAcrossBuilds) {
    constexpr std::uint64_t kGoldenEvent = 0x83B7EED716944AA1ULL;
    constexpr std::uint64_t kGoldenState = 0xF2AA99CB9C9F476AULL;
    constexpr std::uint64_t kGoldenSeeded = 0x8561DAB80E7649E9ULL;
    EXPECT_EQ(hy::hash_canonical_execution(good()), kGoldenEvent);

    Projection projection;
    ASSERT_EQ(projection.apply(fill(9001, 1, 1)), Result::Applied);
    ASSERT_EQ(projection.apply(fill(9002, 7, 1, hy::OrderSide::Sell)), Result::Applied);
    ASSERT_EQ(projection.apply(fill(9001, 2, 2)), Result::Applied);
    EXPECT_EQ(projection.state_hash(), kGoldenState);

    auto seed = std::make_unique<Projection::ProjectionSeed>();
    const std::int64_t live[] = {9001};
    ASSERT_TRUE(projection.export_seed(live, 1'700'000'123'456, hy::kLedgerDefaultFenceRetentionMs, *seed));
    Projection next;
    ASSERT_TRUE(next.load_seed(*seed));
    ASSERT_EQ(next.apply(fill(9003, 9, 1)), Result::Applied);
    std::unique_ptr<Projection::ProjectionSeed> second = std::make_unique<Projection::ProjectionSeed>();
    const std::int64_t live2[] = {9001};
    ASSERT_TRUE(next.export_seed(live2, 1'700'000'999'999, hy::kLedgerDefaultFenceRetentionMs, *second));
    Projection last;
    ASSERT_TRUE(last.load_seed(*second));
    EXPECT_EQ(last.fence_count(), 2u);
    EXPECT_EQ(last.state_hash(), kGoldenSeeded);
}

}  // namespace
