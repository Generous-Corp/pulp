#include <catch2/catch_test_macros.hpp>

#include <pulp/audio/output_guard.hpp>

#include <bit>
#include <cstdint>
#include <limits>

#if !defined(__FAST_MATH__) && !defined(_M_FP_FAST)
#error "This fixture must compile with fast floating-point math enabled"
#endif

namespace {
std::uint32_t bits(float value) {
    return std::bit_cast<std::uint32_t>(value);
}
} // namespace

TEST_CASE("compiled output guard scrubs nonfinite input across a fast-math consumer",
          "[audio][output-guard][fast-math]") {
    volatile std::uint32_t nan_bits = 0x7fc02001u;
    volatile std::uint32_t inf_bits = 0x7f800000u;
    float samples[] = {std::bit_cast<float>(nan_bits), std::bit_cast<float>(inf_bits), 7.0f, 0.5f};
    float* channels[] = {samples};

    pulp::audio::OutputGuard guard;
    REQUIRE(guard.prepare(48000.0));
    guard.process({channels, 1, 4});

    CHECK(bits(samples[0]) == 0u);
    CHECK(bits(samples[1]) == 0u);
    CHECK(samples[2] == 4.0f);
    CHECK(samples[3] == 0.5f);
    CHECK(guard.stats().nonfinite_samples == 2);
    CHECK(guard.stats().clipped_samples == 1);
}
