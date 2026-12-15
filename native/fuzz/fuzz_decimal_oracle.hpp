// SPDX-License-Identifier: proprietary
// The independent decimal oracle of the parser fuzz targets (see fuzz_decimal.cpp for the rules it encodes). Shares no code with binance_decimal.hpp.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace fuzz_oracle {

inline constexpr std::string_view kInt64MaxDigits = "9223372036854775807";

// 0 = refuse, 1 = accept (value in `out`).
inline bool decimal_oracle(std::string_view s, unsigned scale, bool balance, std::int64_t& out) {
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

}  // namespace fuzz_oracle
