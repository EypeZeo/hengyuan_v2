// SPDX-License-Identifier: proprietary
// test_rest_config_surface.cpp -- fault case FI-032 (audit P1-001) and the compile-time half of the
// SAFE-01 freeze guard.
//
// FI-032: "a production build is handed an injectable host or a self-signed CA". The required outcome is
// that the production types do not expose such a field at all -- only the test-seam type can carry one.
// These tests state that as properties of the types, so re-adding either field to ANY of the three
// config structs, making the seam fillable from production code, or letting a network coroutine take a
// plain host again fails here. The scan of the source tree for the same things (and for new connection
// sites) is tests/test_rest_freeze_guard.cpp; this file needs Boost because it names the real types.

#include <gtest/gtest.h>
#include <hengyuan/binance_klines_rest.hpp>
#include <hengyuan/binance_private_rest.hpp>
#include <hengyuan/binance_rest_snapshot.hpp>
#include <hengyuan/rest_test_seam.hpp>
#include <hengyuan/spot_rate_limit_budget.hpp>

#include "test_helpers/rest_test_seam_builder.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

using hy::EndpointPermit;
using hy::EnvironmentBinding;
using hy::KlineBackfill;
using hy::PrivateRestConfig;
using hy::PublicRestConfig;
using hy::RateLimitPermit;
using hy::ResponseKind;
using hy::RestRateLimitFreeze;
using hy::RestSnapshotConfig;
using hy::RestTestSeam;
using hy::RestTestSeamBuilder;

namespace {

// Dependent on T so that an absent (or inaccessible) member makes the requirement false instead of a
// hard error.
template <class T>
constexpr bool has_connect_host_override = requires(T t) { t.connect_host_override; };
template <class T>
constexpr bool has_extra_trusted_ca_pem_path = requires(T t) { t.extra_trusted_ca_pem_path; };
template <class T>
constexpr bool has_host = requires(T t) { t.host; };

template <class T>
constexpr bool can_write_ca_field = requires(T s) { s.ca_pem_path_ = "x"; };
template <class T>
constexpr bool can_write_connect_field = requires(T s) { s.connect_host_ = "x"; };
template <class T>
constexpr bool can_write_through_ca_accessor = requires(T s) { s.extra_trusted_ca_pem_path() = "x"; };
template <class T>
constexpr bool can_write_through_connect_accessor = requires(T s) { s.connect_host_override() = "x"; };

// What a config looked like before the fix: the positive control for the two concepts above.
struct LegacyConfigShape {
    std::string host = "api.binance.com";
    std::string port = "443";
    std::string extra_trusted_ca_pem_path;
    std::string connect_host_override;
};

template <class... A>
constexpr bool server_time_coro_callable = requires(A... a) { hy::detail::fetch_server_time_coro(a...); };
template <class... A>
constexpr bool signed_body_coro_callable = requires(A... a) { hy::detail::fetch_signed_body_coro(a...); };
template <class... A>
constexpr bool signed_raw_coro_callable = requires(A... a) { hy::detail::fetch_signed_raw_coro(a...); };
template <class... A>
constexpr bool public_body_coro_callable = requires(A... a) { hy::detail::fetch_public_body_coro(a...); };
template <class... A>
constexpr bool depth_snapshot_coro_callable = requires(A... a) { hy::detail::fetch_depth_snapshot_coro(a...); };

template <class... A>
constexpr bool issue_permit_callable = requires(A... a) { hy::issue_endpoint_permit(a...); };

// The public entry points of the two market-data clients: callable only with a binding.
template <class... A>
constexpr bool fetch_depth_snapshot_callable = requires(A... a) { hy::fetch_depth_snapshot(a...); };
template <class... A>
constexpr bool default_snapshot_fetcher_callable = requires(A... a) { hy::make_default_snapshot_fetcher(a...); };
template <class... A>
constexpr bool fetch_public_body_callable = requires(A... a) { hy::fetch_public_body(a...); };
template <class... A>
constexpr bool fetch_klines_backfill_callable = requires(A... a) { hy::fetch_klines_backfill(a...); };
template <class... A>
constexpr bool fetch_klines_outcome_callable = requires(A... a) { hy::fetch_klines_backfill_outcome(a...); };

}  // namespace

// --- FI-032: no production config can carry the two abilities -------------------------------------------

TEST(RestConfigSurface, ThePositiveControlSeesTheOldShape) {
    EXPECT_TRUE(has_connect_host_override<LegacyConfigShape>);
    EXPECT_TRUE(has_extra_trusted_ca_pem_path<LegacyConfigShape>);
}

TEST(RestConfigSurface, NoRestConfigTypeCanNameAConnectTargetOverride) {
    EXPECT_FALSE(has_connect_host_override<PrivateRestConfig>);
    EXPECT_FALSE(has_connect_host_override<RestSnapshotConfig>);
    EXPECT_FALSE(has_connect_host_override<PublicRestConfig>);
}

TEST(RestConfigSurface, NoRestConfigTypeCanNameAnExtraTrustAnchor) {
    EXPECT_FALSE(has_extra_trusted_ca_pem_path<PrivateRestConfig>);
    EXPECT_FALSE(has_extra_trusted_ca_pem_path<RestSnapshotConfig>);
    EXPECT_FALSE(has_extra_trusted_ca_pem_path<PublicRestConfig>);
}

// SAFE-01 slice 3: the host is the bound environment's, so no REST config can name one either (the two
// market-data configs used to carry `host`, one of them defaulting to production).
TEST(RestConfigSurface, ThePositiveControlSeesTheOldHostField) {
    EXPECT_TRUE(has_host<LegacyConfigShape>);
}

TEST(RestConfigSurface, NoRestConfigTypeCanNameAHost) {
    EXPECT_FALSE(has_host<PrivateRestConfig>);
    EXPECT_FALSE(has_host<RestSnapshotConfig>);
    EXPECT_FALSE(has_host<PublicRestConfig>);
}

// --- the seam is the only carrier, and production code cannot fill it ---------------------------------

TEST(RestTestSeamSurface, TheEmptySeamIsWhatProductionPasses) {
    const RestTestSeam seam;
    EXPECT_TRUE(seam.extra_trusted_ca_pem_path().empty());
    EXPECT_TRUE(seam.connect_host_override().empty());
}

TEST(RestTestSeamSurface, OnlyTheBuilderCanFillIt) {
    EXPECT_TRUE(std::is_default_constructible_v<RestTestSeam>);
    EXPECT_FALSE((std::is_constructible_v<RestTestSeam, std::string, std::string>));
    EXPECT_FALSE(std::is_aggregate_v<RestTestSeam>) << "a brace-initialiser would fill it from anywhere";
    EXPECT_FALSE(can_write_ca_field<RestTestSeam>);
    EXPECT_FALSE(can_write_connect_field<RestTestSeam>);
    EXPECT_FALSE(can_write_through_ca_accessor<RestTestSeam>);
    EXPECT_FALSE(can_write_through_connect_accessor<RestTestSeam>);
}

TEST(RestTestSeamSurface, TheBuilderStillWorksSoTheChecksAboveAreNotVacuous) {
    const RestTestSeam loop = RestTestSeamBuilder::loopback("ca.pem");
    EXPECT_EQ(loop.extra_trusted_ca_pem_path(), "ca.pem");
    EXPECT_EQ(loop.connect_host_override(), "127.0.0.1");
    const RestTestSeam plain = RestTestSeamBuilder::loopback();
    EXPECT_TRUE(plain.extra_trusted_ca_pem_path().empty());
    EXPECT_EQ(plain.connect_host_override(), "127.0.0.1");
    const RestTestSeam custom = RestTestSeamBuilder::with("c.pem", "fixture.invalid");
    EXPECT_EQ(custom.extra_trusted_ca_pem_path(), "c.pem");
    EXPECT_EQ(custom.connect_host_override(), "fixture.invalid");
}

// --- freeze guard, compile-time half: the private client's coroutines take a permit, not a host ------

TEST(RestFreezeGuardTypes, ThePermitCannotBeMadeOutOfAHost) {
    EXPECT_FALSE(std::is_default_constructible_v<EndpointPermit>);
    EXPECT_FALSE((std::is_constructible_v<EndpointPermit, std::string_view>));
    EXPECT_FALSE((std::is_constructible_v<EndpointPermit, const char*>));
    EXPECT_FALSE((std::is_convertible_v<std::string_view, EndpointPermit>));
}

TEST(RestFreezeGuardTypes, TheServerTimeCoroutineTakesAPermitAndNoHostString) {
    EXPECT_TRUE((server_time_coro_callable<EndpointPermit, RateLimitPermit, PrivateRestConfig, RestTestSeam>));
    EXPECT_FALSE(
        (server_time_coro_callable<std::string, RateLimitPermit, PrivateRestConfig, RestTestSeam>));
    EXPECT_FALSE(
        (server_time_coro_callable<std::string_view, RateLimitPermit, PrivateRestConfig, RestTestSeam>));
    EXPECT_FALSE((server_time_coro_callable<std::string, PrivateRestConfig>)) << "the pre-fix shape";
}

TEST(RestFreezeGuardTypes, TheSignedBodyCoroutineTakesAPermitAndNoHostString) {
    EXPECT_TRUE((signed_body_coro_callable<EndpointPermit, RateLimitPermit, RestRateLimitFreeze&, std::string, std::string,
                                           PrivateRestConfig, RestTestSeam>));
    EXPECT_FALSE((signed_body_coro_callable<std::string, RateLimitPermit, RestRateLimitFreeze&, std::string, std::string,
                                            PrivateRestConfig, RestTestSeam>));
    EXPECT_FALSE((signed_body_coro_callable<std::string, std::string, std::string, PrivateRestConfig>))
        << "the pre-fix shape";
}

TEST(RestFreezeGuardTypes, ThePublicBodyCoroutineTakesAPermitAndNoHostString) {
    EXPECT_TRUE((public_body_coro_callable<EndpointPermit, RateLimitPermit, std::string, PrivateRestConfig,
                                           RestTestSeam>));
    EXPECT_FALSE((public_body_coro_callable<std::string, RateLimitPermit, std::string, PrivateRestConfig,
                                            RestTestSeam>));
    EXPECT_FALSE((public_body_coro_callable<std::string, std::string, PrivateRestConfig>))
        << "the pre-fix shape";
}

// --- slice 5: no permit without saying what the answer may be ----------------------------------------------

TEST(RestFreezeGuardTypes, ThePermitCannotBeIssuedWithoutTheKindOfAnswerItIsFor) {
    EXPECT_TRUE((issue_permit_callable<hy::TransportPolicy, std::string_view, ResponseKind>));
    EXPECT_FALSE((issue_permit_callable<hy::TransportPolicy, std::string_view>))
        << "the pre-slice-5 shape: a permit with no bound on what the parser may read";
    EXPECT_FALSE((issue_permit_callable<hy::TransportPolicy, std::string_view, std::size_t>))
        << "a number is not a kind of answer";
    EXPECT_FALSE((issue_permit_callable<hy::TransportPolicy, std::string_view, int>));
}

// --- slice 4: no request without a rate-limit permit --------------------------------------------------------
//
// The three private-client coroutines are the only places that put a request on the wire. Each takes a
// RateLimitPermit right after the EndpointPermit, so a new method (or a refactor) that forgets the accounting
// does not compile. The permit is trivially cheap (a lane, a weight, a basis) and cannot be made from a number.

TEST(RestFreezeGuardTypes, ThePrivateClientCoroutinesCannotBeCalledWithoutABudgetPermit) {
    EXPECT_FALSE((server_time_coro_callable<EndpointPermit, PrivateRestConfig, RestTestSeam>))
        << "the pre-slice-4 shape: a request nobody counted";
    EXPECT_FALSE((signed_body_coro_callable<EndpointPermit, RestRateLimitFreeze&, std::string, std::string, PrivateRestConfig,
                                            RestTestSeam>))
        << "the pre-slice-4 shape: a request nobody counted";
    EXPECT_FALSE(
        (public_body_coro_callable<EndpointPermit, std::string, PrivateRestConfig, RestTestSeam>))
        << "the pre-slice-4 shape: a request nobody counted";
}

TEST(RestFreezeGuardTypes, ThePrivateClientCoroutinesCannotBeHandedANumberAsABudget) {
    EXPECT_FALSE((server_time_coro_callable<EndpointPermit, std::uint32_t, PrivateRestConfig, RestTestSeam>));
    EXPECT_FALSE((server_time_coro_callable<EndpointPermit, bool, PrivateRestConfig, RestTestSeam>));
    EXPECT_FALSE((signed_body_coro_callable<EndpointPermit, std::uint32_t, RestRateLimitFreeze&, std::string, std::string,
                                            PrivateRestConfig, RestTestSeam>));
    EXPECT_FALSE((public_body_coro_callable<EndpointPermit, std::uint32_t, std::string, PrivateRestConfig,
                                            RestTestSeam>));
}

// --- FI-012 / FI-013: no signed request without the 429/418 freeze ------------------------------------------
//
// The client and both signed coroutines take the process's RestRateLimitFreeze by non-const reference, without a default: leaving it out, handing
// over a null, or handing over a temporary (a private freeze nobody else sees) does not compile.

TEST(RestFreezeGuardTypes, TheSignedCoroutinesCannotBeCalledWithoutTheRateLimitFreeze) {
    EXPECT_TRUE((signed_raw_coro_callable<EndpointPermit, RateLimitPermit, RestRateLimitFreeze&, std::string, std::string, PrivateRestConfig,
                                          RestTestSeam, hy::RestReadDiagnostics*>));
    EXPECT_FALSE((signed_raw_coro_callable<EndpointPermit, RateLimitPermit, std::string, std::string, PrivateRestConfig, RestTestSeam,
                                           hy::RestReadDiagnostics*>));
    EXPECT_FALSE((signed_body_coro_callable<EndpointPermit, RateLimitPermit, std::string, std::string, PrivateRestConfig, RestTestSeam>));
}

TEST(RestFreezeGuardTypes, ThePrivateClientCannotBeMadeWithoutTheRateLimitFreeze) {
    using Client = hy::BinancePrivateRestClient;
    using Creds = std::unique_ptr<hy::BoundHmacCredentials>;
    EXPECT_TRUE((std::is_constructible_v<Client, EnvironmentBinding, Creds, RestRateLimitFreeze&>));
    EXPECT_TRUE((std::is_constructible_v<Client, EnvironmentBinding, Creds, RestRateLimitFreeze&, hy::SpotRateLimitTracker*>));
    EXPECT_FALSE((std::is_constructible_v<Client, EnvironmentBinding, Creds>)) << "the shape before the freeze existed";
    EXPECT_FALSE((std::is_constructible_v<Client, EnvironmentBinding, Creds, hy::SpotRateLimitTracker*>));
    EXPECT_FALSE((std::is_constructible_v<Client, EnvironmentBinding, Creds, std::nullptr_t>));
    EXPECT_FALSE((std::is_constructible_v<Client, EnvironmentBinding, Creds, RestRateLimitFreeze>)) << "a temporary would dangle";
    EXPECT_FALSE(std::is_copy_constructible_v<RestRateLimitFreeze>);
    EXPECT_FALSE(std::is_move_constructible_v<RestRateLimitFreeze>);
    EXPECT_FALSE(std::is_copy_assignable_v<RestRateLimitFreeze>);
}

TEST(RestFreezeGuardTypes, TheRateLimitPermitCannotBeMadeFromProductionCodeExceptByTheTwoFactories) {
    EXPECT_FALSE(std::is_default_constructible_v<RateLimitPermit>);
    EXPECT_FALSE((std::is_constructible_v<RateLimitPermit, std::uint32_t>));
    EXPECT_FALSE((std::is_constructible_v<RateLimitPermit, RateLimitPermit::Basis, hy::RateLimitLane,
                                          std::uint32_t>))
        << "the full constructor is private: only SpotRateLimitTracker may stamp a Reserved permit";
    EXPECT_FALSE((std::is_convertible_v<std::uint32_t, RateLimitPermit>));
    EXPECT_FALSE((std::is_convertible_v<bool, RateLimitPermit>));
    EXPECT_TRUE(std::is_trivially_copyable_v<RateLimitPermit>);
}

TEST(RestFreezeGuardTypes, TheKlinesBodyCoroutineTakesAPermitAndNoHostString) {
    EXPECT_TRUE((public_body_coro_callable<EndpointPermit, std::string, PublicRestConfig, RestTestSeam>));
    EXPECT_FALSE((public_body_coro_callable<std::string, std::string, PublicRestConfig, RestTestSeam>));
    EXPECT_FALSE((public_body_coro_callable<std::string, PublicRestConfig, RestTestSeam>))
        << "the pre-slice-3 shape: the host came from the config";
}

TEST(RestFreezeGuardTypes, TheDepthSnapshotCoroutineTakesAPermitAndNoHostString) {
    EXPECT_TRUE((depth_snapshot_coro_callable<EndpointPermit, std::string, std::int64_t, std::int64_t,
                                              RestSnapshotConfig, RestTestSeam>));
    EXPECT_FALSE((depth_snapshot_coro_callable<std::string, std::string, std::int64_t, std::int64_t,
                                               RestSnapshotConfig, RestTestSeam>));
    EXPECT_FALSE((depth_snapshot_coro_callable<std::string, std::int64_t, std::int64_t, RestSnapshotConfig,
                                               RestTestSeam>))
        << "the pre-slice-3 shape: the host came from the config";
}

// Slice 3: the two market-data clients cannot be called without naming the environment either; no
// convenience overload with a built-in default (the old snapshot one defaulted to production) may come back.
TEST(RestFreezeGuardTypes, TheMarketDataEntryPointsCannotBeCalledWithoutABinding) {
    EXPECT_TRUE((fetch_depth_snapshot_callable<EnvironmentBinding, std::string, std::int64_t, std::int64_t>));
    EXPECT_FALSE((fetch_depth_snapshot_callable<std::string, std::int64_t, std::int64_t>));
    EXPECT_FALSE((fetch_depth_snapshot_callable<std::string, std::int64_t, std::int64_t, RestSnapshotConfig>));
    EXPECT_TRUE((default_snapshot_fetcher_callable<EnvironmentBinding>));
    EXPECT_FALSE((default_snapshot_fetcher_callable<>));

    EXPECT_TRUE((fetch_public_body_callable<EnvironmentBinding, std::string, PublicRestConfig>));
    EXPECT_FALSE((fetch_public_body_callable<std::string, PublicRestConfig>));
    EXPECT_TRUE((fetch_klines_backfill_callable<EnvironmentBinding, std::string_view, std::string_view, int,
                                                std::uint32_t, PublicRestConfig,
                                                std::function<std::int64_t()>, KlineBackfill&>));
    EXPECT_FALSE((fetch_klines_backfill_callable<std::string_view, std::string_view, int, std::uint32_t,
                                                 PublicRestConfig, std::function<std::int64_t()>,
                                                 KlineBackfill&>));
    EXPECT_TRUE((fetch_klines_outcome_callable<EnvironmentBinding, hy::KlinesBackfillRequest, PublicRestConfig,
                                               std::function<std::int64_t()>>));
    EXPECT_FALSE((fetch_klines_outcome_callable<hy::KlinesBackfillRequest, PublicRestConfig,
                                                std::function<std::int64_t()>>));
}
