#pragma once

#include <cstdint>
#include <limits>

namespace pulp::playback::detail {

struct WideUnsigned {
    std::uint64_t high = 0;
    std::uint64_t low = 0;
};

inline WideUnsigned multiply_wide(std::uint64_t lhs, std::uint64_t rhs) noexcept {
    constexpr std::uint64_t mask = std::numeric_limits<std::uint32_t>::max();
    const auto lhs_low = lhs & mask;
    const auto lhs_high = lhs >> 32u;
    const auto rhs_low = rhs & mask;
    const auto rhs_high = rhs >> 32u;
    const auto low_product = lhs_low * rhs_low;
    const auto middle = lhs_high * rhs_low + (low_product >> 32u);
    const auto middle_low = (middle & mask) + lhs_low * rhs_high;
    return {lhs_high * rhs_high + (middle >> 32u) + (middle_low >> 32u),
            (middle_low << 32u) | (low_product & mask)};
}

inline bool wide_less(WideUnsigned lhs, WideUnsigned rhs) noexcept {
    return lhs.high < rhs.high || (lhs.high == rhs.high && lhs.low < rhs.low);
}

inline WideUnsigned subtract_wide(WideUnsigned lhs, WideUnsigned rhs) noexcept {
    return {lhs.high - rhs.high - (lhs.low < rhs.low), lhs.low - rhs.low};
}

} // namespace pulp::playback::detail
