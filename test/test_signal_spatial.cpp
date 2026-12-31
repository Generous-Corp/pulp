#include <pulp/signal/spatial/binaural_panner.hpp>
#include <pulp/signal/spatial/hrtf.hpp>
#include <pulp/signal/spatial/spatial_models.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <string_view>
#include <vector>

using Catch::Approx;
using namespace pulp::signal::spatial;

namespace {
constexpr float kHalfPi = static_cast<float>(std::numbers::pi / 2.0);
constexpr float kSampleRate = 48000.0f;

void write_u16(std::vector<std::byte>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::byte>(value & 0xffu));
    bytes.push_back(static_cast<std::byte>((value >> 8u) & 0xffu));
}

void write_u32(std::vector<std::byte>& bytes, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8)
        bytes.push_back(static_cast<std::byte>((value >> shift) & 0xffu));
}

void write_f32(std::vector<std::byte>& bytes, float value) {
    write_u32(bytes, std::bit_cast<std::uint32_t>(value));
}

std::vector<std::byte> make_hrtf(float left_delay = 4.0f,
                                 float right_delay = 6.0f,
                                 float coefficient = 1.0f) {
    std::vector<std::byte> bytes;
    for (const char c : std::string_view{"PULPHRTF"})
        bytes.push_back(static_cast<std::byte>(c));
    write_u16(bytes, 1);
    write_u16(bytes, 1);
    write_u16(bytes, 2);
    write_u32(bytes, 48000);
    write_f32(bytes, 0.0f);
    write_f32(bytes, 0.0f);
    write_f32(bytes, left_delay);
    write_f32(bytes, right_delay);
    write_f32(bytes, coefficient);
    write_f32(bytes, 0.0f);
    write_f32(bytes, coefficient * 0.5f);
    write_f32(bytes, 0.0f);
    return bytes;
}
} // namespace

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

TEST_CASE("non-finite direction controls are sanitized", "[signal][spatial][direction][negative-control]") {
    BinauralPanner panner;
    panner.prepare(kSampleRate, HrtfSet::computed_spherical_head(), 8);
    const auto cues = panner.cues_for_direction(std::numeric_limits<float>::quiet_NaN(),
                                               std::numeric_limits<float>::infinity());
    CHECK(std::isfinite(cues.left_gain));
    CHECK(std::isfinite(cues.right_gain));
    CHECK(std::isfinite(cues.left_delay_samples));
    CHECK(std::isfinite(cues.right_delay_samples));
    panner.set_direction(std::numeric_limits<float>::quiet_NaN(),
                         std::numeric_limits<float>::infinity());
    std::array<float, 8> input{};
    input.fill(1.0f);
    std::array<float, 8> left{};
    std::array<float, 8> right{};
    panner.process(input.data(), left.data(), right.data(), static_cast<int>(input.size()));
    for (std::size_t i = 0; i < input.size(); ++i) {
        CHECK(std::isfinite(left[i]));
        CHECK(std::isfinite(right[i]));
    }
}

TEST_CASE("HRTF loader rejects malformed input without allocating",
          "[signal][spatial][hrtf][negative-control]") {
    const std::array<std::byte, 4> truncated{};
    const auto result = HrtfSet::load(truncated);
    CHECK_FALSE(result);
    CHECK(result.error == HrtfLoadError::truncated);
}

TEST_CASE("measured HRTF data round-trips and renders its FIR cues", "[signal][spatial][hrtf]") {
    const auto bytes = make_hrtf();
    const auto result = HrtfSet::load(bytes);
    REQUIRE(result);
    CHECK(result.value.kind() == HrtfSet::Kind::measured);
    CHECK(result.value.sample_rate() == 48000);
    CHECK(result.value.direction_count() == 1);
    CHECK(result.value.taps() == 2);

    BinauralPanner panner;
    panner.prepare(kSampleRate, result.value, 32);
    const auto cues = panner.cues_for_direction(0.0f, 0.0f);
    CHECK(cues.left_delay_samples == Approx(4.0f));
    CHECK(cues.right_delay_samples == Approx(6.0f));
    CHECK(cues.left_gain == Approx(1.0f));
    CHECK(cues.right_gain == Approx(0.5f));

    std::array<float, 16> input{};
    input[0] = 1.0f;
    std::array<float, 16> left{};
    std::array<float, 16> right{};
    panner.process(input.data(), left.data(), right.data(), static_cast<int>(input.size()));
    CHECK(left[4] == Approx(1.0f));
    CHECK(right[6] == Approx(0.5f));
}

TEST_CASE("HRTF loader reports each malformed header and measurement error",
          "[signal][spatial][hrtf][negative-control]") {
    const auto valid = make_hrtf();
    auto bad_magic = valid;
    bad_magic[0] = static_cast<std::byte>('X');
    CHECK(HrtfSet::load(bad_magic).error == HrtfLoadError::bad_magic);

    auto bad_version = valid;
    bad_version[8] = static_cast<std::byte>(2);
    CHECK(HrtfSet::load(bad_version).error == HrtfLoadError::unsupported_version);

    auto bad_rate = valid;
    bad_rate[14] = std::byte{0};
    bad_rate[15] = std::byte{0};
    bad_rate[16] = std::byte{0};
    bad_rate[17] = std::byte{0};
    CHECK(HrtfSet::load(bad_rate).error == HrtfLoadError::invalid_sample_rate);

    auto bad_directions = valid;
    bad_directions[10] = std::byte{0};
    bad_directions[11] = std::byte{0};
    CHECK(HrtfSet::load(bad_directions).error == HrtfLoadError::invalid_direction_count);

    auto bad_taps = valid;
    bad_taps[12] = std::byte{0};
    bad_taps[13] = std::byte{0};
    CHECK(HrtfSet::load(bad_taps).error == HrtfLoadError::invalid_tap_count);

    auto truncated_body = valid;
    truncated_body.resize(18);
    CHECK(HrtfSet::load(truncated_body).error == HrtfLoadError::truncated);

    CHECK(HrtfSet::load(make_hrtf(std::numeric_limits<float>::quiet_NaN())).error ==
          HrtfLoadError::invalid_measurement);
    CHECK(HrtfSet::load(make_hrtf(std::numeric_limits<float>::infinity())).error ==
          HrtfLoadError::invalid_measurement);
    CHECK(HrtfSet::load(make_hrtf(256.0f)).error == HrtfLoadError::invalid_measurement);

    auto bad_angle = valid;
    const auto angle_bits = std::bit_cast<std::uint32_t>(2.0f);
    for (unsigned shift = 0; shift < 32; shift += 8)
        bad_angle[18u + shift / 8u] = static_cast<std::byte>((angle_bits >> shift) & 0xffu);
    CHECK(HrtfSet::load(bad_angle).error == HrtfLoadError::invalid_measurement);
}

TEST_CASE("inverse distance follows the six-decibel doubling law", "[signal][spatial][distance]") {
    DistanceModel model{.reference = 1.0f,
                        .maximum = 100.0f,
                        .rolloff = 1.0f,
                        .curve = DistanceModel::Curve::inverse};
    CHECK(model.gain(1.0f) == Approx(1.0f));
    CHECK(model.gain(2.0f) == Approx(0.5f).margin(1.0e-6f));
    CHECK(20.0f * std::log10(model.gain(2.0f)) == Approx(-6.0206f).margin(0.002f));
    CHECK(model.gain(0.0f) == 0.0f);
}

TEST_CASE("Doppler line follows the textbook radial-velocity ratio", "[signal][spatial][doppler]") {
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
