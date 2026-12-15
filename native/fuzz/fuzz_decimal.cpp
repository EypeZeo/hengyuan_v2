// SPDX-License-Identifier: proprietary
// Fuzz target: the decimal-string parsers of binance_decimal.hpp (parse_decimal_to_ticks_with_scale, parse_balance_decimal_to_ticks) and the formatter
// that is their inverse (format_ticks_to_decimal).
//
// Input: byte 0 is the scale handed to parse_decimal_to_ticks_with_scale (so scales above 18 are tried too), the rest is the text.
//
// The oracle is a second implementation written from the documented rules and sharing no code with the parser: it works on the digit strings, not on
// integers (the value is the integer digits followed by the fractional digits padded to the scale, with leading zeros dropped, compared to the digits of
// INT64_MAX). The rules it encodes, from the comments of binance_decimal.hpp: digits with at most one '.', no sign, a non-empty text, a '.' must be followed
// by a digit; digits past the scale must be '0' for the scale-parametrised parser and are refused outright past 8 for the balance parser; a value above
// INT64_MAX is refused. (An empty integer part, ".5", is accepted by the parser and by this oracle: the header does not say either way.)
#include <hengyuan/binance_decimal.hpp>

#include "fuzz_check.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace {

constexpr std::string_view kInt64MaxDigits = "9223372036854775807";

// 0 = refuse, 1 = accept (value in `out`).
bool oracle(std::string_view s, unsigned scale, bool balance, std::int64_t& out) {
    if (!balance && scale > 18) return false;
    if (balance) scale = 8;
    if (s.empty() || s[0] == '-') return false;
    const std::size_t dot = s.find('.');
    const std::string_view integer = s.substr(0, dot);
    const std::string_view fraction = dot == std::string_view::npos ? std::string_view{} : s.substr(dot + 1);
    if (dot != std::string_view::npos && fraction.empty()) return false;
    for (const char c : integer) {
        if (c < '0' || c > '9') return false;
    }
    for (const char c : fraction) {
        if (c < '0' || c > '9') return false;  // includes a second '.'
    }
    std::string digits(integer);
    for (std::size_t i = 0; i < fraction.size(); ++i) {
        if (i < scale) {
            digits.push_back(fraction[i]);
        } else if (balance || fraction[i] != '0') {
            return false;
        }
    }
    for (std::size_t i = fraction.size(); i < scale; ++i) digits.push_back('0');
    std::size_t first = 0;
    while (first < digits.size() && digits[first] == '0') ++first;
    const std::string_view significant = std::string_view(digits).substr(first);
    if (significant.size() > kInt64MaxDigits.size()) return false;
    if (significant.size() == kInt64MaxDigits.size() && significant > kInt64MaxDigits) return false;
    std::uint64_t value = 0;
    for (const char c : significant) value = value * 10 + static_cast<std::uint64_t>(c - '0');
    out = static_cast<std::int64_t>(value);
    return true;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0) return 0;
    const unsigned scale = data[0];
    const std::string_view text(reinterpret_cast<const char*>(data + 1), size - 1);

    // The scale-parametrised parser.
    std::int64_t expected = 0;
    std::int64_t ticks = 0x5A5A5A5A;  // must stay untouched on a refusal? (not promised by the header: only the result is checked)
    const bool want = oracle(text, scale, false, expected);
    const bool got = hy::parse_decimal_to_ticks_with_scale(text, static_cast<std::uint8_t>(scale), ticks);
    FUZZ_CHECK(got == want);
    if (got) {
        FUZZ_CHECK(ticks == expected);
        FUZZ_CHECK(ticks >= 0);
        // The formatter is the inverse: what it writes parses back to the same ticks.
        char buffer[64];
        std::size_t length = 0;
        FUZZ_CHECK(hy::format_ticks_to_decimal(ticks, static_cast<std::uint8_t>(scale), std::span<char>(buffer, sizeof buffer), length));
        FUZZ_CHECK(length > 0 && length < sizeof buffer);
        std::int64_t again = -1;
        FUZZ_CHECK(hy::parse_decimal_to_ticks_with_scale(std::string_view(buffer, length), static_cast<std::uint8_t>(scale), again));
        FUZZ_CHECK(again == ticks);
    }

    // The balance parser (fixed scale 8, stricter about digits past it).
    std::int64_t balance_expected = 0;
    std::int64_t balance_ticks = 0;
    const bool balance_want = oracle(text, 8, true, balance_expected);
    const bool balance_got = hy::parse_balance_decimal_to_ticks(text, balance_ticks);
    FUZZ_CHECK(balance_got == balance_want);
    if (balance_got) FUZZ_CHECK(balance_ticks == balance_expected);

    // Where the two accept the same text at scale 8 they agree.
    if (scale == 8 && got && balance_got) FUZZ_CHECK(ticks == balance_ticks);
    return 0;
}
