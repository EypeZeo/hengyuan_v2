// SPDX-License-Identifier: proprietary
// Fuzz target: binance_private_rest.hpp leading_error_code() and the classification built on it (classify_submit_http_failure, is_pre_engine_rejection_code).
//
// Input: bytes 0..1 are an HTTP status (little endian), the rest is the response body.
//
// The oracle is the documented grammar, applied by hand: the body starts with {"code": and then a plain integer -- an optional '-', one or more digits (at most
// six, no leading zero unless the integer is exactly "0"), ended by ',' or '}' -- gives that integer; anything else gives 0. A submit answer is Rejected only for
// HTTP 400 together with one of thirteen codes the specification names (-1013, -1100..-1106, -1111, -1116, -1117, -1118, -1121); this list is written out here
// again, so the target also fails when the production list changes without the specification.
#include <hengyuan/binance_private_rest.hpp>

#include "fuzz_check.hpp"

#include <cstdint>
#include <string_view>

namespace {

std::int32_t reference_code(std::string_view body) {
    static constexpr std::string_view kPrefix = "{\"code\":";
    if (body.compare(0, kPrefix.size(), kPrefix) != 0) return 0;
    std::string_view rest = body.substr(kPrefix.size());
    bool negative = false;
    if (!rest.empty() && rest[0] == '-') {
        negative = true;
        rest.remove_prefix(1);
    }
    std::size_t digits = 0;
    while (digits < rest.size() && rest[digits] >= '0' && rest[digits] <= '9') ++digits;
    if (digits == 0 || digits > 6) return 0;
    if (digits > 1 && rest[0] == '0') return 0;
    if (digits == rest.size() || (rest[digits] != ',' && rest[digits] != '}')) return 0;
    std::int32_t value = 0;
    for (std::size_t i = 0; i < digits; ++i) value = value * 10 + (rest[i] - '0');
    return negative ? -value : value;
}

bool reference_rejection_code(std::int32_t code) {
    return code == -1013 || (code >= -1106 && code <= -1100) || code == -1111 || code == -1116 || code == -1117 || code == -1118 || code == -1121;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 2) return 0;
    const std::uint16_t status = static_cast<std::uint16_t>(data[0] | (data[1] << 8));
    const std::string_view body(reinterpret_cast<const char*>(data + 2), size - 2);

    const std::int32_t got = hy::leading_error_code(body);
    FUZZ_CHECK(got == reference_code(body));
    FUZZ_CHECK(got >= -999999 && got <= 999999);

    const bool rejected = hy::classify_submit_http_failure(status, body) == hy::SubmitOutcome::Rejected;
    FUZZ_CHECK(rejected == (status == 400 && reference_rejection_code(reference_code(body))));
    FUZZ_CHECK(hy::is_pre_engine_rejection_code(got) == reference_rejection_code(got));
    return 0;
}
