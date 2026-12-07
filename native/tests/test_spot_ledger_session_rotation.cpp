// SPDX-License-Identifier: proprietary
// LEDGER-01: keeping the ledger and the feeder inside their bounds during a session (spot_ledger_session_rotation.hpp). What these tests pin: nothing
// happens while neither table is short of room; closed orders the ledger never held are released without a rotation; at 3/4 of the ledger's orders the
// epoch rotates, closed orders are fenced and released, an order no report has closed keeps its progress and goes on posting; a fill of a released,
// fenced order is counted as retired_refused and not as an anomaly, while an order nobody knows still is one; a live order that cannot be named defers
// the rotation; a due rotation that cannot be done is reported as failed and changes nothing.
#include <gtest/gtest.h>
#include <hengyuan/durable_spot_ledger.hpp>
#include <hengyuan/order_fill_context.hpp>
#include <hengyuan/spot_ledger_feeder.hpp>
#include <hengyuan/spot_ledger_session_rotation.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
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

constexpr std::int64_t kOne = 100'000'000;
constexpr std::int64_t kNow = 1'800'000'000'000;

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

template <std::size_t N>
void put(char (&dst)[N], std::string_view text) {
    std::memset(dst, 0, N);
    std::memcpy(dst, text.data(), text.size());
}

hy::ClientOrderId coid(std::uint32_t seq) { return hy::make_client_order_id(1'700'000'000'000, seq, 0); }
std::int64_t exchange_id(std::uint32_t seq) { return 9000 + static_cast<std::int64_t>(seq); }

// Fill number `fills_so_far` of order `seq`: 1.000 at 100.00 each, reported with `status`.
hy::UserDataWsEvent trade(std::uint32_t seq, std::int64_t trade_id, hy::OrderState status, std::int64_t fills_so_far = 1) {
    hy::UserDataWsEvent ev{};
    ev.kind = hy::UserDataEventKind::ExecutionReport;
    ev.exec_type = hy::ExecutionType::Trade;
    ev.event_time_ms = 1'700'000'000'000 + trade_id;
    ev.exchange_order_id = exchange_id(seq);
    ev.trade_id = trade_id;
    ev.coid = coid(seq);
    ev.side = hy::OrderSide::Buy;
    ev.side_known = true;
    ev.order_status_known = true;
    ev.order_status = status;
    put(ev.last_qty_raw, "1.000");
    put(ev.cumulative_filled_qty_raw, std::to_string(fills_so_far) + ".000");
    put(ev.cumulative_quote_qty_raw, std::to_string(fills_so_far * 100) + ".0000");
    put(ev.last_price_raw, "100.00");
    put(ev.commission_raw, "0.00000100");
    put(ev.commission_asset, "BNB");
    return ev;
}

// An execution report that carries no fill: the order is new, or it ended without one.
hy::UserDataWsEvent status_only(std::uint32_t seq, hy::OrderState status) {
    hy::UserDataWsEvent ev = trade(seq, 0, status);
    ev.exec_type = hy::ExecutionType::New;
    ev.trade_id = -1;
    return ev;
}

hy::AccountSnapshot opening() {
    hy::AccountSnapshot out{};
    const std::vector<hy::AssetBalanceInput> assets{{"USDT", 10'000 * kOne}, {"BNB", kOne, 5}};
    EXPECT_EQ(hy::make_account_snapshot(1'000, true, assets, out), hy::AccountSnapshotError::None);
    return out;
}

class SessionRotationTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-spot-sessrot-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
        std::filesystem::create_directories(directory_);
        std::array<std::byte, hy::kKekSize> kek{};
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x20 + i);
        keys_ = std::make_unique<hy::KeyRing>(kek);
        std::array<std::byte, hy::kKeyBlockSize> key{};
        for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(0x41 + i);
        hy::WrappedKeyRecord wrapped{};
        ASSERT_EQ(keys_->add_key(1, key, wrapped), hy::KeyRingAddStatus::Ok);
        store_ = std::make_unique<hy::DurableSpotLedgerStore>(
            hy::DurableSpotLedgerConfig{(directory_ / "audit.log").string(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, *keys_);
        ASSERT_TRUE(store_->recover());
        ASSERT_EQ(store_->record_opening_snapshot(opening()), hy::OpeningRecordResult::Recorded);
        symbols_.resize(1);
        ASSERT_TRUE(hy::make_spot_symbol_identity(0, "BTCUSDT", "BTC", "USDT", symbols_[0]));
        feeder_ = std::make_unique<hy::SpotLedgerFeeder>(*store_, live_, symbols_);
        live_.set_track_tap(feeder_->track_tap());
    }
    void TearDown() override {
        feeder_.reset();
        store_.reset();
        keys_.reset();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    // The order is registered (the feeder retains its context), then it leaves the live table: what an order that was resolved looks like.
    void register_order(std::uint32_t seq) {
        ASSERT_TRUE(live_.track(coid(seq).view(), 0, hy::OrderSide::Buy, 2, 3, 4));
    }
    void resolve_order(std::uint32_t seq) { live_.remove(coid(seq).view()); }

    // `n` orders, each one fill that closes it (FILLED), posted and resolved.
    void fill_orders(std::uint32_t first, std::uint32_t n) {
        for (std::uint32_t seq = first; seq < first + n; ++seq) {
            register_order(seq);
            feeder_->on_report(trade(seq, static_cast<std::int64_t>(seq), hy::OrderState::Filled));
            resolve_order(seq);
        }
    }

    std::string seed_file(std::uint64_t epoch) const { return hy::DurableSpotLedgerStore::seed_path((directory_ / "audit.log").string(), epoch); }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
    std::unique_ptr<hy::DurableSpotLedgerStore> store_;
    std::vector<hy::SpotSymbolIdentity> symbols_;
    hy::OrderFillContext live_;
    std::unique_ptr<hy::SpotLedgerFeeder> feeder_;
};

TEST_F(SessionRotationTest, TheFeederThresholdIsThreeQuartersOfItsTable) {
    EXPECT_EQ(hy::kFeederEvictionThreshold, 48u);
}

TEST_F(SessionRotationTest, NothingHappensWhileNeitherTableIsShortOfRoom) {
    fill_orders(1, 10);
    const auto report = hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow);
    EXPECT_EQ(report.outcome, hy::SessionRotationOutcome::NotDue);
    EXPECT_EQ(store_->epoch(), 0u);
    EXPECT_EQ(feeder_->retained(), 10u);
    EXPECT_EQ(feeder_->stats().evicted, 0u);
}

TEST_F(SessionRotationTest, ClosedOrdersThatNeverPostedAreReleasedWithoutARotation) {
    // 48 orders that were cancelled without a fill: they fill the feeder's table and the ledger holds nothing of them.
    for (std::uint32_t seq = 1; seq <= hy::kFeederEvictionThreshold; ++seq) {
        register_order(seq);
        feeder_->on_report(status_only(seq, hy::OrderState::Cancelled));
        resolve_order(seq);
    }
    ASSERT_EQ(feeder_->retained(), hy::kFeederEvictionThreshold);
    const auto report = hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow);
    EXPECT_EQ(report.outcome, hy::SessionRotationOutcome::Evicted);
    EXPECT_EQ(report.released, hy::kFeederEvictionThreshold);
    EXPECT_EQ(feeder_->retained(), 0u);
    EXPECT_EQ(feeder_->stats().evicted, hy::kFeederEvictionThreshold);
    EXPECT_EQ(store_->epoch(), 0u) << "no rotation was needed";
    EXPECT_TRUE(feeder_->clean());
}

TEST_F(SessionRotationTest, AtTheOrderThresholdTheEpochRotatesAndTheClosedOrdersAreFencedAndReleased) {
    fill_orders(1, static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold));
    ASSERT_EQ(store_->projection().order_count(), hy::kLedgerRotationOrderThreshold);
    ASSERT_EQ(feeder_->retained(), hy::kLedgerRotationOrderThreshold);
    const auto before_btc = store_->projection().balance_of("BTC");

    const auto report = hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow);
    ASSERT_EQ(report.outcome, hy::SessionRotationOutcome::Rotated);
    EXPECT_EQ(report.result, hy::RotationResult::Rotated);
    EXPECT_EQ(report.live_orders, 0u);
    EXPECT_EQ(report.released, hy::kLedgerRotationOrderThreshold);
    EXPECT_EQ(store_->epoch(), 1u);
    EXPECT_EQ(store_->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_EQ(store_->projection().order_count(), 0u);
    EXPECT_EQ(store_->projection().fence_count(), hy::kLedgerRotationOrderThreshold);
    EXPECT_EQ(store_->projection().balance_of("BTC"), before_btc) << "the balances carry over from the ledger's own state";
    EXPECT_EQ(feeder_->retained(), 0u);
    EXPECT_EQ(feeder_->stats().evicted, hy::kLedgerRotationOrderThreshold);
    EXPECT_TRUE(feeder_->clean());
    EXPECT_TRUE(feeder_->healthy());
    // Room again: a new order posts.
    const std::uint32_t next = static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold) + 1;
    register_order(next);
    feeder_->on_report(trade(next, 1000, hy::OrderState::Filled));
    EXPECT_EQ(feeder_->stats().posted, hy::kLedgerRotationOrderThreshold + 1);
    EXPECT_TRUE(feeder_->clean());
}

TEST_F(SessionRotationTest, AFillOfAReleasedFencedOrderIsRetiredRefusedNotAnAnomaly) {
    fill_orders(1, static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold));
    ASSERT_EQ(hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow).outcome, hy::SessionRotationOutcome::Rotated);
    const auto posted = feeder_->stats().posted;
    const auto wal = store_->wal_sequence();

    feeder_->on_report(trade(3, 3, hy::OrderState::Filled));  // the same fill, delivered again
    EXPECT_EQ(feeder_->stats().retired_refused, 1u);
    EXPECT_EQ(feeder_->stats().not_converted, 0u);
    EXPECT_EQ(feeder_->stats().posted, posted);
    EXPECT_EQ(store_->wal_sequence(), wal) << "nothing was written";
    EXPECT_TRUE(feeder_->clean());

    // An order nobody registered and the ledger never retired is still an anomaly.
    feeder_->on_report(trade(900, 900, hy::OrderState::Filled));
    EXPECT_EQ(feeder_->stats().not_converted, 1u);
    EXPECT_EQ(feeder_->stats().retired_refused, 1u);
    EXPECT_FALSE(feeder_->clean());
}

TEST_F(SessionRotationTest, AnOrderNoReportHasClosedKeepsItsProgressAndGoesOnPosting) {
    const std::uint32_t open_order = 1;
    register_order(open_order);
    feeder_->on_report(trade(open_order, 1, hy::OrderState::PartialFill, 1));
    resolve_order(open_order);  // it left the live table; the exchange still has it working
    fill_orders(2, static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold) - 1);
    ASSERT_EQ(store_->projection().order_count(), hy::kLedgerRotationOrderThreshold);

    const auto report = hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow);
    ASSERT_EQ(report.outcome, hy::SessionRotationOutcome::Rotated);
    EXPECT_EQ(report.live_orders, 1u);
    EXPECT_EQ(report.released, hy::kLedgerRotationOrderThreshold - 1);
    EXPECT_EQ(store_->projection().order_count(), 1u);
    EXPECT_TRUE(store_->projection().has_order(exchange_id(open_order)));
    EXPECT_FALSE(store_->projection().is_fenced(exchange_id(open_order)));
    EXPECT_EQ(feeder_->retained(), 1u);

    feeder_->on_report(trade(open_order, 2000, hy::OrderState::Filled, 2));
    EXPECT_EQ(feeder_->stats().posted, hy::kLedgerRotationOrderThreshold + 1) << "its second fill posts on the carried progress";
    EXPECT_TRUE(feeder_->clean());
}

// The case the Testnet run of 2026-12-07 hit: an order that rests on the exchange the whole time, still in the live table (it is not resolved), while
// the ledger fills up behind it. It must not stop the maintenance: it is carried, and its later fill still posts.
TEST_F(SessionRotationTest, AnOrderRestingInTheLiveTableDoesNotStopTheRotationAndItsLaterFillStillPosts) {
    const std::uint32_t resting = 1;
    register_order(resting);
    feeder_->on_report(status_only(resting, hy::OrderState::Accepted));  // new on the book, no fill; still tracked by the live table
    fill_orders(2, static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold) - 1);
    ASSERT_NE(live_.find(coid(resting).view()), nullptr) << "it is still a live order";
    ASSERT_EQ(store_->projection().order_count(), hy::kLedgerRotationOrderThreshold - 1) << "the resting order has not posted yet";
    fill_orders(static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold) + 1, 1);
    ASSERT_EQ(store_->projection().order_count(), hy::kLedgerRotationOrderThreshold);

    const auto report = hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow);
    ASSERT_EQ(report.outcome, hy::SessionRotationOutcome::Rotated);
    EXPECT_EQ(report.live_orders, 1u);
    EXPECT_EQ(feeder_->retained(), 1u) << "only the resting order is kept";
    EXPECT_FALSE(store_->projection().is_fenced(exchange_id(resting)));

    feeder_->on_report(trade(resting, 7000, hy::OrderState::Filled));
    EXPECT_EQ(feeder_->stats().retired_refused, 0u);
    EXPECT_EQ(feeder_->stats().not_converted, 0u);
    EXPECT_TRUE(store_->projection().has_order(exchange_id(resting))) << "its fill posted into the new epoch";
    EXPECT_TRUE(feeder_->clean());
}

TEST_F(SessionRotationTest, ALiveOrderThatCannotBeNamedDefersTheRotationInsteadOfGuessing) {
    fill_orders(1, static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold));
    // Registered, no report yet, and the live table has no exchange id for it: it may be an order the ledger holds under an id this feeder never saw.
    const std::uint32_t unknown = 500;
    ASSERT_TRUE(live_.track(coid(unknown).view(), 0, hy::OrderSide::Buy, 2, 3, 4));
    const auto report = hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow);
    EXPECT_EQ(report.outcome, hy::SessionRotationOutcome::DeferredUnknownOrder);
    EXPECT_EQ(store_->epoch(), 0u);
    EXPECT_FALSE(std::filesystem::exists(seed_file(1)));
    EXPECT_EQ(store_->projection().fence_count(), 0u);
    EXPECT_EQ(feeder_->stats().evicted, 0u);
    // The order gets its id from its first report; the next attempt goes through, and the order keeps its place.
    feeder_->on_report(trade(unknown, 5000, hy::OrderState::PartialFill, 1));
    const auto again = hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow);
    ASSERT_EQ(again.outcome, hy::SessionRotationOutcome::Rotated);
    EXPECT_FALSE(store_->projection().is_fenced(exchange_id(unknown)));
    EXPECT_TRUE(store_->projection().has_order(exchange_id(unknown)));
}

TEST_F(SessionRotationTest, AFeederFullOfOrdersNoReportHasClosedIsPressureAndNothingIsRotated) {
    for (std::uint32_t seq = 1; seq <= hy::kFeederEvictionThreshold; ++seq) {
        register_order(seq);
        feeder_->on_report(status_only(seq, hy::OrderState::Accepted));
        resolve_order(seq);
    }
    const auto report = hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow);
    EXPECT_EQ(report.outcome, hy::SessionRotationOutcome::Pressure);
    EXPECT_EQ(report.released, 0u);
    EXPECT_EQ(store_->epoch(), 0u);
    EXPECT_EQ(feeder_->retained(), hy::kFeederEvictionThreshold);
}

TEST_F(SessionRotationTest, ADueRotationThatCannotBeDoneIsFailedAndChangesNothing) {
    fill_orders(1, static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold));
    const auto report = hy::maintain_spot_ledger_in_session(*store_, *feeder_, 0);  // no usable clock
    EXPECT_EQ(report.outcome, hy::SessionRotationOutcome::Failed);
    EXPECT_EQ(report.result, hy::RotationResult::BadArguments);
    EXPECT_EQ(store_->epoch(), 0u);
    EXPECT_EQ(store_->status(), hy::DurableLedgerStatus::Ready);
    EXPECT_EQ(feeder_->retained(), hy::kLedgerRotationOrderThreshold);
    EXPECT_EQ(feeder_->stats().evicted, 0u);
    EXPECT_EQ(hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow).outcome, hy::SessionRotationOutcome::Rotated) << "nothing was half done";
}

TEST_F(SessionRotationTest, ARestartRecoversTheRotatedEpochAndTheLedgerStillBalances) {
    fill_orders(1, static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold));
    const auto btc = store_->projection().balance_of("BTC");
    const auto usdt = store_->projection().balance_of("USDT");
    ASSERT_EQ(hy::maintain_spot_ledger_in_session(*store_, *feeder_, kNow).outcome, hy::SessionRotationOutcome::Rotated);
    const std::uint32_t next = static_cast<std::uint32_t>(hy::kLedgerRotationOrderThreshold) + 1;
    register_order(next);
    feeder_->on_report(trade(next, 1000, hy::OrderState::Filled));

    feeder_.reset();
    store_ = std::make_unique<hy::DurableSpotLedgerStore>(
        hy::DurableSpotLedgerConfig{(directory_ / "audit.log").string(), hy::StoreEnvironment::Testnet, 42, 11, 31, 1}, *keys_);
    ASSERT_TRUE(store_->recover());
    EXPECT_EQ(store_->epoch(), 1u);
    EXPECT_EQ(store_->projection().balance_of("BTC"), btc + kOne);
    EXPECT_EQ(store_->projection().balance_of("USDT"), usdt - 100 * kOne);
    EXPECT_TRUE(store_->projection().is_fenced(exchange_id(1)));
}

// The harness is the only caller. The decision above is tested in isolation; this pins that the harness asks after startup
// rotation, with recovery complete, and does not retry a failed rotation. A textual guard, like the other source guards of this repo.
TEST(SessionRotationWiring, TheHarnessMaintainsAfterStartupRotationEvenWithAnOrderWorkingAndDoesNotRetryAFailure) {
    const std::filesystem::path path = std::filesystem::path(HY_NATIVE_SOURCE_DIR) / "src" / "live_submit_preflight_harness.cpp";
    std::ifstream in(path, std::ios::binary);
    ASSERT_TRUE(in.good()) << path.string();
    const std::string src{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const std::string call = "maintain_spot_ledger_in_session(";
    const auto at = src.find(call);
    ASSERT_NE(at, std::string::npos);
    EXPECT_EQ(src.find(call, at + 1), std::string::npos) << "exactly one call site";
    const std::string before = src.substr(at > 700 ? at - 700 : 0, at > 700 ? 700 : at);
    const std::string after = src.substr(at, 900);
    EXPECT_NE(before.find("spot_ledger_rotation_checked"), std::string::npos) << "after startup rotation";
    EXPECT_NE(before.find("!spot_ledger_session_rotation_failed"), std::string::npos);
    EXPECT_NE(before.find("recovery_result().ok()"), std::string::npos) << "only when startup recovery registered every recovered order";
    EXPECT_EQ(before.find("tracker().count() == 0"), std::string::npos) << "not only at a quiet point: a resting order must not stop the maintenance";
    EXPECT_NE(after.find("SessionRotationOutcome::Failed"), std::string::npos);
    EXPECT_NE(after.find("spot_ledger_session_rotation_failed = true"), std::string::npos);
    // It runs before the gate looks at the ledger, so the gate sees a rotation in the same pass.
    EXPECT_LT(at, src.find("spot_ledger_reconcile_gate.update("));
}

}  // namespace
