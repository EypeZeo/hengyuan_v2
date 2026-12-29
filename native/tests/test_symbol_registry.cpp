// L4 §5.3/§5.3.1 (PR 5b): SymbolRegistry unit tests. Plain, single-threaded -- the
// multi-reader/single-writer concurrency test lives separately in
// test_symbol_registry_concurrency.cpp (same split-by-concurrency-label pattern as
// test_spsc_ring.cpp/test_spsc_concurrency.cpp), sharing this file's fixtures via
// test_symbol_registry_fakes.hpp.
#include <gtest/gtest.h>
#include "test_symbol_registry_fakes.hpp"

#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

using hy::FakeSymbolRegistrySink;
using hy::ParsedExchangeInfo;
using hy::SymbolRefreshRefusal;
using hy::SymbolRegistry;
using hy::SymbolRules;
using hy::kMaxSymbols;
using hy::make_single_symbol_parsed;

// --- current_rules() / current_rules_version() on an empty registry ---

TEST(SymbolRegistry, UnregisteredSymbolIdReturnsDefaultConstructedRules) {
    SymbolRegistry registry;
    const SymbolRules r = registry.current_rules(0);
    EXPECT_EQ(r.rules_version, 0u);
    EXPECT_FALSE(r.is_trading);
}

TEST(SymbolRegistry, OutOfBoundsSymbolIdReturnsDefaultConstructedRules) {
    SymbolRegistry registry;
    const SymbolRules r = registry.current_rules(static_cast<std::uint32_t>(kMaxSymbols) + 100);
    EXPECT_EQ(r.rules_version, 0u);
}

TEST(SymbolRegistry, EmptyRegistryVersionIsZero) {
    SymbolRegistry registry;
    EXPECT_EQ(registry.current_rules_version(), 0u);
}

// --- refresh_from_exchange_info(): success path ---

TEST(SymbolRegistry, SuccessfulRefreshPublishesVersionOneAndStampsEveryEntry) {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;

    const auto parsed = make_single_symbol_parsed(/*server_time_ms=*/123456, 4, 8, 1000);
    ASSERT_TRUE(registry.refresh_from_exchange_info(sink, parsed));

    EXPECT_EQ(registry.current_rules_version(), 1u);
    const SymbolRules r = registry.current_rules(0);
    EXPECT_EQ(r.rules_version, 1u);
    EXPECT_TRUE(r.is_trading);
    EXPECT_EQ(r.price_scale, 4);
    EXPECT_EQ(r.qty_scale, 8);
    EXPECT_EQ(r.min_notional_ticks, 1000);
}

TEST(SymbolRegistry, RefreshUsesParsedServerTimeAsSnapshotTimestamp) {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;

    const auto parsed = make_single_symbol_parsed(/*server_time_ms=*/987654321, 0, 0, 0);
    ASSERT_TRUE(registry.refresh_from_exchange_info(sink, parsed));

    EXPECT_EQ(sink.last_payload().timestamp_ms, 987654321);
}

TEST(SymbolRegistry, SecondSuccessfulRefreshIncrementsVersionAndReplacesTable) {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;

    ASSERT_TRUE(registry.refresh_from_exchange_info(
        sink, make_single_symbol_parsed(1000, 1, 1, 100)));
    ASSERT_TRUE(registry.refresh_from_exchange_info(
        sink, make_single_symbol_parsed(2000, 2, 2, 200)));

    EXPECT_EQ(registry.current_rules_version(), 2u);
    const SymbolRules r = registry.current_rules(0);
    EXPECT_EQ(r.rules_version, 2u);
    EXPECT_EQ(r.price_scale, 2);
    EXPECT_EQ(r.qty_scale, 2);
    EXPECT_EQ(r.min_notional_ticks, 200);
}

// --- refresh_from_exchange_info(): Ack failure (§5.3.1's core invariant) ---

TEST(SymbolRegistry, AckFailureLeavesRegistryCompletelyUnchanged) {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;

    ASSERT_TRUE(registry.refresh_from_exchange_info(
        sink, make_single_symbol_parsed(1000, 1, 1, 100)));
    const SymbolRules before = registry.current_rules(0);
    const std::uint32_t version_before = registry.current_rules_version();

    sink.set_next_append_acked(false);
    EXPECT_FALSE(registry.refresh_from_exchange_info(
        sink, make_single_symbol_parsed(2000, 9, 9, 900)));

    const SymbolRules after = registry.current_rules(0);
    EXPECT_EQ(registry.current_rules_version(), version_before);
    EXPECT_EQ(after.rules_version, before.rules_version);
    EXPECT_EQ(after.price_scale, before.price_scale);
    EXPECT_EQ(after.qty_scale, before.qty_scale);
    EXPECT_EQ(after.min_notional_ticks, before.min_notional_ticks);
}

TEST(SymbolRegistry, AckFailureOnFirstEverRefreshLeavesRegistryEmpty) {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;
    sink.set_next_append_acked(false);

    EXPECT_FALSE(registry.refresh_from_exchange_info(
        sink, make_single_symbol_parsed(1000, 1, 1, 100)));
    EXPECT_EQ(registry.current_rules_version(), 0u);
    EXPECT_EQ(registry.current_rules(0).rules_version, 0u);
}

// --- Capacity defense-in-depth (fetch_exchange_info() should already have rejected this) ---

TEST(SymbolRegistry, SymbolCountAboveCapacityIsRejectedWithoutTouchingSink) {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;

    ParsedExchangeInfo parsed{};
    parsed.symbol_count = kMaxSymbols + 1;  // ParsedExchangeInfo::symbols itself can't hold this
                                             // many real entries, but symbol_count is an
                                             // independently-set field -- the defensive check
                                             // must catch a caller passing a bad count directly.

    SymbolRefreshRefusal why = SymbolRefreshRefusal::None;
    EXPECT_FALSE(registry.refresh_from_exchange_info(sink, parsed, &why));
    EXPECT_EQ(why, SymbolRefreshRefusal::CapacityExceeded);
    EXPECT_EQ(sink.append_snapshot_call_count(), 0u);
}

// --- FI-039: a published symbol_id keeps its symbol, or nothing is published ---

namespace {

// min_notional_ticks = base + position, so a test can tell which refresh a published entry came from.
ParsedExchangeInfo make_named(std::initializer_list<std::string_view> names, std::int64_t base = 100) {
    ParsedExchangeInfo parsed{};
    parsed.server_time_ms = 1000;
    for (const std::string_view name : names) {
        SymbolRules& r = parsed.symbols[parsed.symbol_count];
        std::memcpy(r.symbol, name.data(), name.size());
        r.is_trading = true;
        r.min_notional_ticks = base + static_cast<std::int64_t>(parsed.symbol_count);
        ++parsed.symbol_count;
    }
    return parsed;
}

// A registry that has published BTCUSDT, ETHUSDT, BNBUSDT as ids 0, 1, 2 (version 1).
struct PublishedThree {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;

    PublishedThree() {
        EXPECT_TRUE(registry.refresh_from_exchange_info(sink, make_named({"BTCUSDT", "ETHUSDT", "BNBUSDT"})));
    }

    // Refused for `expected`: nothing written, and the version 1 snapshot is still what readers get.
    void expect_refused(const ParsedExchangeInfo& parsed, SymbolRefreshRefusal expected) {
        SymbolRefreshRefusal why = SymbolRefreshRefusal::None;
        EXPECT_FALSE(registry.refresh_from_exchange_info(sink, parsed, &why));
        EXPECT_EQ(why, expected) << hy::symbol_refresh_refusal_name(why);
        EXPECT_EQ(sink.append_snapshot_call_count(), 1u);
        EXPECT_EQ(registry.current_rules_version(), 1u);
        const char* const names[] = {"BTCUSDT", "ETHUSDT", "BNBUSDT"};
        for (std::uint32_t id = 0; id < 3; ++id) {
            const SymbolRules r = registry.current_rules(id);
            EXPECT_EQ(r.symbol_name(), names[id]) << "id " << id;
            EXPECT_EQ(r.rules_version, 1u) << "id " << id;
            EXPECT_EQ(r.min_notional_ticks, 100 + static_cast<std::int64_t>(id)) << "id " << id;
        }
        EXPECT_EQ(registry.current_rules(3).rules_version, 0u);
    }
};

}  // namespace

TEST(SymbolRegistry, ReorderedSymbolsAreRefused) {
    PublishedThree p;
    p.expect_refused(make_named({"ETHUSDT", "BTCUSDT", "BNBUSDT"}, 900), SymbolRefreshRefusal::BoundIdRenamed);
}

TEST(SymbolRegistry, ReplacedSymbolAtAPublishedIdIsRefused) {
    PublishedThree p;
    p.expect_refused(make_named({"BTCUSDT", "ETHUSDT", "SOLUSDT"}, 900), SymbolRefreshRefusal::BoundIdRenamed);
}

TEST(SymbolRegistry, SymbolInsertedBeforePublishedIdsIsRefused) {
    PublishedThree p;
    p.expect_refused(make_named({"SOLUSDT", "BTCUSDT", "ETHUSDT", "BNBUSDT"}, 900),
                     SymbolRefreshRefusal::BoundIdRenamed);
}

TEST(SymbolRegistry, RemovedSymbolInTheMiddleIsRefused) {
    PublishedThree p;
    p.expect_refused(make_named({"BTCUSDT", "BNBUSDT"}, 900), SymbolRefreshRefusal::BoundIdRemoved);
}

// Accepting a shorter list would free id 2, and a later list could then give it to another symbol.
TEST(SymbolRegistry, RemovedTrailingSymbolIsRefusedSoItsIdCannotBeReused) {
    PublishedThree p;
    p.expect_refused(make_named({"BTCUSDT", "ETHUSDT"}, 900), SymbolRefreshRefusal::BoundIdRemoved);
    p.expect_refused(make_named({"BTCUSDT", "ETHUSDT", "SOLUSDT"}, 900), SymbolRefreshRefusal::BoundIdRenamed);
}

TEST(SymbolRegistry, EmptyListAfterAPublishIsRefused) {
    PublishedThree p;
    p.expect_refused(make_named({}), SymbolRefreshRefusal::BoundIdRemoved);
}

TEST(SymbolRegistry, AppendedSymbolIsPublishedAndPublishedIdsKeepTheirNames) {
    PublishedThree p;
    SymbolRefreshRefusal why = SymbolRefreshRefusal::DurableWriteNotAcked;
    ASSERT_TRUE(p.registry.refresh_from_exchange_info(
        p.sink, make_named({"BTCUSDT", "ETHUSDT", "BNBUSDT", "SOLUSDT"}, 900), &why));
    EXPECT_EQ(why, SymbolRefreshRefusal::None);
    EXPECT_EQ(p.registry.current_rules_version(), 2u);
    EXPECT_EQ(p.registry.current_rules(1).symbol_name(), "ETHUSDT");
    EXPECT_EQ(p.registry.current_rules(1).min_notional_ticks, 901);
    EXPECT_EQ(p.registry.current_rules(3).symbol_name(), "SOLUSDT");

    // The appended id is bound from now on, like the others.
    EXPECT_FALSE(p.registry.refresh_from_exchange_info(
        p.sink, make_named({"BTCUSDT", "ETHUSDT", "BNBUSDT", "XRPUSDT"}), &why));
    EXPECT_EQ(why, SymbolRefreshRefusal::BoundIdRenamed);
    EXPECT_EQ(p.registry.current_rules(3).symbol_name(), "SOLUSDT");
}

TEST(SymbolRegistry, DuplicateNameIsRefused) {
    PublishedThree p;
    p.expect_refused(make_named({"BTCUSDT", "ETHUSDT", "BNBUSDT", "BTCUSDT"}, 900),
                     SymbolRefreshRefusal::DuplicateName);
}

TEST(SymbolRegistry, DuplicateNameOnTheFirstRefreshLeavesRegistryEmpty) {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;
    SymbolRefreshRefusal why = SymbolRefreshRefusal::None;

    EXPECT_FALSE(registry.refresh_from_exchange_info(sink, make_named({"BTCUSDT", "BTCUSDT"}), &why));
    EXPECT_EQ(why, SymbolRefreshRefusal::DuplicateName);
    EXPECT_EQ(sink.append_snapshot_call_count(), 0u);
    EXPECT_EQ(registry.current_rules_version(), 0u);
    EXPECT_EQ(registry.current_rules(0).rules_version, 0u);
}

TEST(SymbolRegistry, EmptyOrUnterminatedNameIsRefused) {
    PublishedThree p;

    ParsedExchangeInfo empty = make_named({"BTCUSDT", "ETHUSDT", "BNBUSDT", "SOLUSDT"}, 900);
    empty.symbols[3].symbol[0] = '\0';
    p.expect_refused(empty, SymbolRefreshRefusal::InvalidName);

    ParsedExchangeInfo unterminated = make_named({"BTCUSDT", "ETHUSDT", "BNBUSDT", "SOLUSDT"}, 900);
    std::memset(unterminated.symbols[3].symbol, 'A', sizeof(unterminated.symbols[3].symbol));
    p.expect_refused(unterminated, SymbolRefreshRefusal::InvalidName);
}

TEST(SymbolRegistry, RefusalDoesNotConsumeAVersion) {
    PublishedThree p;
    p.expect_refused(make_named({"ETHUSDT", "BTCUSDT", "BNBUSDT"}, 900), SymbolRefreshRefusal::BoundIdRenamed);

    ASSERT_TRUE(p.registry.refresh_from_exchange_info(p.sink, make_named({"BTCUSDT", "ETHUSDT", "BNBUSDT"}, 200)));
    EXPECT_EQ(p.registry.current_rules_version(), 2u);
    EXPECT_EQ(p.registry.current_rules(0).min_notional_ticks, 200);
}

TEST(SymbolRegistry, UnackedAppendIsReportedAsSuch) {
    PublishedThree p;
    p.sink.set_next_append_acked(false);
    SymbolRefreshRefusal why = SymbolRefreshRefusal::None;

    EXPECT_FALSE(p.registry.refresh_from_exchange_info(
        p.sink, make_named({"BTCUSDT", "ETHUSDT", "BNBUSDT"}, 900), &why));
    EXPECT_EQ(why, SymbolRefreshRefusal::DurableWriteNotAcked);
    EXPECT_EQ(p.registry.current_rules_version(), 1u);
}

// --- FI-039 across restarts: the names an earlier run recorded hold the first refresh ---

namespace {

// A new process over a store whose log records BTCUSDT, ETHUSDT as ids 0, 1.
struct RecordedTwo {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;

    RecordedTwo() {
        const std::string_view names[] = {"BTCUSDT", "ETHUSDT"};
        EXPECT_TRUE(registry.require_recorded_names(names));
    }

    void expect_first_refresh_refused(const ParsedExchangeInfo& parsed, SymbolRefreshRefusal expected) {
        SymbolRefreshRefusal why = SymbolRefreshRefusal::None;
        EXPECT_FALSE(registry.refresh_from_exchange_info(sink, parsed, &why));
        EXPECT_EQ(why, expected) << hy::symbol_refresh_refusal_name(why);
        EXPECT_EQ(sink.append_snapshot_call_count(), 0u) << "a refused list must not reach the log";
        EXPECT_EQ(registry.current_rules_version(), 0u);
    }
};

}  // namespace

TEST(SymbolRegistry, RecordedNamesPublishNothingByThemselves) {
    RecordedTwo r;
    EXPECT_EQ(r.registry.current_rules_version(), 0u);
    for (std::uint32_t id = 0; id < 2; ++id) {
        const SymbolRules rules = r.registry.current_rules(id);
        EXPECT_EQ(rules.rules_version, 0u) << "id " << id;
        EXPECT_TRUE(rules.symbol_name().empty()) << "id " << id;
    }
}

TEST(SymbolRegistry, FirstRefreshThatKeepsTheRecordedNamesIsPublishedAndMayAppend) {
    RecordedTwo r;
    ASSERT_TRUE(r.registry.refresh_from_exchange_info(r.sink, make_named({"BTCUSDT", "ETHUSDT", "BNBUSDT"})));
    EXPECT_EQ(r.registry.current_rules_version(), 1u);
    EXPECT_EQ(r.registry.current_rules(2).symbol_name(), "BNBUSDT");
}

TEST(SymbolRegistry, FirstRefreshThatRenamesARecordedIdIsRefused) {
    RecordedTwo r;
    r.expect_first_refresh_refused(make_named({"ETHUSDT", "BTCUSDT"}), SymbolRefreshRefusal::BoundIdRenamed);
    r.expect_first_refresh_refused(make_named({"BTCUSDT", "SOLUSDT"}), SymbolRefreshRefusal::BoundIdRenamed);
}

TEST(SymbolRegistry, FirstRefreshThatLeavesARecordedIdOutIsRefused) {
    RecordedTwo r;
    r.expect_first_refresh_refused(make_named({"BTCUSDT"}), SymbolRefreshRefusal::BoundIdRemoved);
    r.expect_first_refresh_refused(make_named({}), SymbolRefreshRefusal::BoundIdRemoved);
}

TEST(SymbolRegistry, NoRecordedNameConstrainsNothing) {
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;
    ASSERT_TRUE(registry.require_recorded_names({}));
    EXPECT_TRUE(registry.refresh_from_exchange_info(sink, make_named({"ETHUSDT"})));
}

TEST(SymbolRegistry, RecordedNamesAreTakenOnceAndOnlyBeforeTheFirstRefresh) {
    const std::string_view one[] = {"BTCUSDT"};
    const std::string_view other[] = {"ETHUSDT"};
    {
        RecordedTwo r;
        EXPECT_FALSE(r.registry.require_recorded_names(other));
        r.expect_first_refresh_refused(make_named({"ETHUSDT", "BTCUSDT"}), SymbolRefreshRefusal::BoundIdRenamed);
    }
    PublishedThree p;
    EXPECT_FALSE(p.registry.require_recorded_names(one));
    SymbolRegistry empty_published;
    FakeSymbolRegistrySink sink;
    ASSERT_TRUE(empty_published.refresh_from_exchange_info(sink, make_named({})));
    EXPECT_FALSE(empty_published.require_recorded_names(one));
}

TEST(SymbolRegistry, RecordedNamesThatAreNotOneSymbolPerIdBindNothing) {
    const std::string longest(hy::kSymbolNameLen - 1, 'A');
    const std::string too_long(hy::kSymbolNameLen, 'A');
    const std::string with_nul("BTC\0USDT", 8);
    const std::vector<std::vector<std::string_view>> bad = {
        {""}, {"BTCUSDT", ""}, {too_long}, {with_nul}, {"BTCUSDT", "ETHUSDT", "BTCUSDT"},
        std::vector<std::string_view>(kMaxSymbols + 1, "BTCUSDT")};
    for (std::size_t i = 0; i < bad.size(); ++i) {
        SymbolRegistry registry;
        FakeSymbolRegistrySink sink;
        EXPECT_FALSE(registry.require_recorded_names(bad[i])) << "case " << i;
        EXPECT_TRUE(registry.refresh_from_exchange_info(sink, make_named({"SOLUSDT"}))) << "case " << i;
    }
    SymbolRegistry registry;
    FakeSymbolRegistrySink sink;
    const std::string_view names[] = {longest};
    ASSERT_TRUE(registry.require_recorded_names(names));
    EXPECT_TRUE(registry.refresh_from_exchange_info(sink, make_named({longest})));
}
