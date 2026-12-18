#include "../core/playback/src/wide_unsigned.hpp"

#include <catch2/catch_test_macros.hpp>

using pulp::playback::detail::multiply_wide;
using pulp::playback::detail::wide_less;
using pulp::playback::detail::WideUnsigned;

TEST_CASE("continuous host clock retains wide unsigned products") {
    const auto product = multiply_wide(0xffff'ffff'ffff'ffffULL, 0x1'0000'0000ULL);
    REQUIRE(product.high == 0xffff'ffffULL);
    REQUIRE(product.low == 0xffff'ffff'0000'0000ULL);
    REQUIRE(wide_less(WideUnsigned{product.high, product.low - 1}, product));
}
