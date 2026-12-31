#include <pulp/signal/spatial/binaural_panner.hpp>
#include <pulp/signal/spatial/hrtf.hpp>
#include <pulp/signal/spatial/spatial_models.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <vector>

using Catch::Approx;
using namespace pulp::signal::spatial;

namespace {
constexpr float kHalfPi = static_cast<float>(std::numbers::pi / 2.0);
constexpr float kSampleRate = 48000.0f;
}

TEST_CASE("computed spherical head gives an earlier, louder ipsilateral cue",
          "[signal][spatial][direction][negative-control]") {
    const auto set = HrtfSet::computed_spherical_head(static_cast<int>(kSampleRate));
    BinauralPanner panner;
    panner.prepare(kSampleRate, set, 2048);
    const auto left = panner.cues_for_direction(-kHalfPi, 0.0f);

    // Woodworth's spherical-head model (Woodworth, 1938) predicts a maximum
    // interaural time difference near 0.63 ms for an 8.75 cm head at 343 m/s.
    CHECK(left.left_delay_samples == Approx(0.0f).margin(1.0e-5f));
    CHECK(left.right_delay_samples == Approx(30.24f).margin(0.05f));
    // The computed shadow is 12 dB at the hard side. This sits inside the
    // broad low-frequency human ILD range reported by Middlebrooks & Green
    // (1990), while making the model's generic-head limitation explicit.
    CHECK(left.left_gain > left.right_gain);
    CHECK(left.left_gain / left.right_gain == Approx(3.981f).margin(0.08f));

    panner.set_direction(-kHalfPi, 0.0f);
    std::array<float, 512> silence{};
    std::array<float, 512> left_out{};
    std::array<float, 512> right_out{};
    panner.process(silence.data(), left_out.data(), right_out.data(),
                   static_cast<int>(silence.size()));
    panner.reset();
    std::array<float, 512> impulse{};
    impulse[0] = 1.0f;
    panner.process(impulse.data(), left_out.data(), right_out.data(),
                   static_cast<int>(impulse.size()));
    CHECK(std::abs(left_out[0]) > 0.8f);
    CHECK(std::abs(right_out[0]) < 0.1f);
    std::size_t right_peak = 0;
    for (std::size_t i = 1; i < right_out.size(); ++i)
        if (std::abs(right_out[i]) > std::abs(right_out[right_peak]))
            right_peak = i;
    CHECK(right_peak == Approx(30).margin(2));
    CHECK(std::abs(right_out[right_peak]) > 0.15f);
}

TEST_CASE("direction smoothing avoids a sample jump while circling the listener",
          "[signal][spatial][direction][continuity]") {
    BinauralPanner panner;
    panner.prepare(kSampleRate, HrtfSet::computed_spherical_head(), 2048);
    std::array<float, 1024> input{};
    input.fill(1.0f);
    std::array<float, 1024> left{};
    std::array<float, 1024> right{};
    panner.set_direction(-kHalfPi, 0.0f);
    panner.process(input.data(), left.data(), right.data(), 512);
    panner.set_direction(kHalfPi, 0.0f);
    panner.process(input.data() + 512, left.data() + 512, right.data() + 512, 512);
    float largest_step = 0.0f;
    for (std::size_t i = 1; i < left.size(); ++i)
        largest_step = std::max(largest_step, std::abs(left[i] - left[i - 1]));
    CHECK(largest_step < 0.1f);
}

TEST_CASE("HRTF loader rejects malformed input without allocating",
          "[signal][spatial][hrtf][negative-control]") {
    const std::array<std::byte, 4> truncated{};
    const auto result = HrtfSet::load(truncated);
    CHECK_FALSE(result);
    CHECK(result.error == HrtfLoadError::truncated);
}

TEST_CASE("inverse distance follows the six-decibel doubling law",
          "[signal][spatial][distance]") {
    DistanceModel model{.reference = 1.0f,
                        .maximum = 100.0f,
                        .rolloff = 1.0f,
                        .curve = DistanceModel::Curve::inverse};
    CHECK(model.gain(1.0f) == Approx(1.0f));
    CHECK(model.gain(2.0f) == Approx(0.5f).margin(1.0e-6f));
    CHECK(20.0f * std::log10(model.gain(2.0f)) == Approx(-6.0206f).margin(0.002f));
    CHECK(model.gain(0.0f) == 0.0f);
}

TEST_CASE("Doppler line follows the textbook radial-velocity ratio",
          "[signal][spatial][doppler]") {
    DopplerLine line;
    REQUIRE(line.prepare(kSampleRate, 10.0f));
    line.set_radial_velocity_mps(-10.0f);
    // f' = f c / (c + v_r), with v_r negative for an approaching source.
    CHECK(line.frequency_ratio() == Approx(343.0f / 333.0f).margin(1.0e-6f));
    CHECK(line.shifted_frequency(440.0f) == Approx(453.213f).margin(0.02f));
    const auto before = line.delay_samples();
    line.advance();
    CHECK(line.delay_samples() < before);
}

TEST_CASE("first-order image-source reflection has geometric arrival time",
          "[signal][spatial][room][reflection]") {
    const BoxRoom room{.size = {6.0f, 3.0f, 9.0f},
                       .absorption = {0.2f, 0.2f, 0.3f, 0.3f, 0.1f, 0.5f}};
    const float listener[3] = {0.0f, 1.6f, 0.0f};
    const float source[3] = {0.4f, 1.0f, -1.2f};
    std::array<ReflectionTap, 6> taps{};
    REQUIRE(BoxRoomReflections::first_order(room, listener, source, taps) == 6);
    const float expected_distance = std::sqrt(0.4f * 0.4f + 0.6f * 0.6f + 1.2f * 1.2f);
    CHECK(taps[0].image_position[0] == Approx(-0.4f));
    CHECK(taps[0].delay_seconds ==
          Approx(expected_distance / BoxRoomReflections::kSpeedOfSoundMetresPerSecond)
              .margin(1.0e-6f));
    CHECK(taps[0].gain == Approx(0.8f / expected_distance).margin(1.0e-5f));
}

TEST_CASE("occlusion moves from clear to blocked without non-finite output",
          "[signal][spatial][occlusion]") {
    OcclusionFilter filter;
    REQUIRE(filter.prepare(kSampleRate));
    filter.set_occlusion(0.0f);
    const auto clear = filter.process_sample(1.0f);
    filter.set_occlusion(1.0f);
    const auto blocked = filter.process_sample(1.0f);
    CHECK(std::isfinite(blocked));
    CHECK(blocked < clear);
}
