#pragma once

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <limits>

namespace pulp::test {

template <typename Float, typename CheckPair> void check_note_velocity_cases(CheckPair check_pair) {
    SECTION("Normalized velocities") {
        check_pair(Float{0.8}, 102, 102);
        check_pair(Float{0.5}, 64, 64);
        check_pair(Float{0.0001}, 1, 0);
        for (int n = 0; n <= 127; ++n) {
            const auto velocity = static_cast<std::uint8_t>(n);
            check_pair(static_cast<Float>(n) / Float{127}, n == 0 ? 1 : velocity, velocity);
        }
    }
    SECTION("Out-of-range and non-finite velocities") {
        check_pair(Float{-0.5}, 1, 0);
        check_pair(Float{1.5}, 127, 127);
        check_pair(std::numeric_limits<Float>::max(), 127, 127);
        check_pair(std::numeric_limits<Float>::quiet_NaN(), 1, 0);
        check_pair(std::numeric_limits<Float>::infinity(), 1, 0);
        check_pair(-std::numeric_limits<Float>::infinity(), 1, 0);
    }
}

} // namespace pulp::test
