#pragma once

/// @file spatial/hrtf.hpp
/// A bounded HRTF set container with a computed spherical-head fallback.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace pulp::signal::spatial {

enum class HrtfLoadError : std::uint8_t {
    none,
    truncated,
    bad_magic,
    unsupported_version,
    invalid_sample_rate,
    invalid_direction_count,
    invalid_tap_count,
    invalid_measurement,
};

struct HrtfDirection {
    float azimuth_rad = 0.0f;
    float elevation_rad = 0.0f;
    float left_delay_samples = 0.0f;
    float right_delay_samples = 0.0f;
    std::array<float, 64> left{};
    std::array<float, 64> right{};
};

class HrtfSet;
struct HrtfSetLoadResult;

/// A compact, fixed-capacity HRTF set. `computed_spherical_head()` requires no
/// data file and is the safe default when a measured set's shipping licence is
/// not settled. The measured format is deliberately tiny and endian-stable so
/// it can be converted offline without file access in the renderer.
class HrtfSet {
  public:
    static constexpr std::size_t kMaxDirections = 64;
    static constexpr std::size_t kMaxTaps = 64;
    static constexpr std::size_t kHistorySamples = 256;
    static constexpr float kDefaultHeadRadiusMetres = 0.0875f;
    static constexpr float kDefaultSpeedOfSoundMetresPerSecond = 343.0f;
    static constexpr float kDefaultMaximumItdSeconds = 0.00063f;
    static constexpr float kHalfPi = 1.57079632679489661923f;

    enum class Kind : std::uint8_t { computed_spherical_head, measured };

    static HrtfSet computed_spherical_head(int sample_rate = 48000) noexcept {
        HrtfSet set;
        set.kind_ = Kind::computed_spherical_head;
        set.sample_rate_ = sample_rate;
        set.taps_ = 1;
        set.direction_count_ = 0;
        return set;
    }

    [[nodiscard]] static HrtfSetLoadResult load(std::span<const std::byte> bytes) noexcept;

    [[nodiscard]] Kind kind() const noexcept {
        return kind_;
    }
    [[nodiscard]] int sample_rate() const noexcept {
        return sample_rate_;
    }
    [[nodiscard]] std::size_t taps() const noexcept {
        return taps_;
    }
    [[nodiscard]] std::size_t direction_count() const noexcept {
        return direction_count_;
    }
    [[nodiscard]] float head_radius_metres() const noexcept {
        return head_radius_metres_;
    }
    [[nodiscard]] float speed_of_sound_metres_per_second() const noexcept {
        return speed_of_sound_metres_per_second_;
    }
    [[nodiscard]] float maximum_itd_seconds() const noexcept {
        return maximum_itd_seconds_;
    }
    [[nodiscard]] const HrtfDirection& direction(std::size_t index) const noexcept {
        return directions_[std::min(index, direction_count_ == 0 ? 0u : direction_count_ - 1u)];
    }

  private:
    Kind kind_ = Kind::computed_spherical_head;
    int sample_rate_ = 48000;
    std::size_t taps_ = 1;
    std::size_t direction_count_ = 0;
    float head_radius_metres_ = kDefaultHeadRadiusMetres;
    float speed_of_sound_metres_per_second_ = kDefaultSpeedOfSoundMetresPerSecond;
    float maximum_itd_seconds_ = kDefaultMaximumItdSeconds;
    std::array<HrtfDirection, kMaxDirections> directions_{};
};

struct HrtfSetLoadResult {
    HrtfSet value{};
    HrtfLoadError error = HrtfLoadError::none;

    [[nodiscard]] explicit operator bool() const noexcept {
        return error == HrtfLoadError::none;
    }
};

inline HrtfSetLoadResult HrtfSet::load(std::span<const std::byte> bytes) noexcept {
    // Header: "PULPHRTF", u16 version, u16 directions, u16 taps, u32 rate.
    constexpr std::size_t kHeaderSize = 8u + 2u + 2u + 2u + 4u;
    if (bytes.size() < kHeaderSize)
        return {{}, HrtfLoadError::truncated};
    constexpr char magic[] = "PULPHRTF";
    if (std::memcmp(bytes.data(), magic, 8) != 0)
        return {{}, HrtfLoadError::bad_magic};
    const auto byte = [&](std::size_t offset) {
        return std::to_integer<std::uint8_t>(bytes[offset]);
    };
    const auto read_u16 = [&](std::size_t offset) {
        return static_cast<std::uint16_t>(byte(offset)) |
               (static_cast<std::uint16_t>(byte(offset + 1u)) << 8u);
    };
    const auto read_u32 = [&](std::size_t offset) {
        return static_cast<std::uint32_t>(byte(offset)) |
               (static_cast<std::uint32_t>(byte(offset + 1u)) << 8u) |
               (static_cast<std::uint32_t>(byte(offset + 2u)) << 16u) |
               (static_cast<std::uint32_t>(byte(offset + 3u)) << 24u);
    };
    const auto read_f32 = [&](std::size_t offset) {
        return std::bit_cast<float>(read_u32(offset));
    };
    if (read_u16(8) != 1u)
        return {{}, HrtfLoadError::unsupported_version};
    const auto directions = read_u16(10);
    const auto taps = read_u16(12);
    const auto sample_rate = read_u32(14);
    if (sample_rate < 1000u || sample_rate > 768000u)
        return {{}, HrtfLoadError::invalid_sample_rate};
    if (directions == 0 || directions > kMaxDirections)
        return {{}, HrtfLoadError::invalid_direction_count};
    if (taps == 0 || taps > kMaxTaps)
        return {{}, HrtfLoadError::invalid_tap_count};

    // Direction record: azimuth, elevation, left delay, right delay, then
    // `taps` left and `taps` right little-endian float32 coefficients.
    const std::size_t record_size = 16u + static_cast<std::size_t>(taps) * 8u;
    if (bytes.size() < kHeaderSize + static_cast<std::size_t>(directions) * record_size)
        return {{}, HrtfLoadError::truncated};
    HrtfSet result = HrtfSet::computed_spherical_head(static_cast<int>(sample_rate));
    result.kind_ = Kind::measured;
    result.taps_ = taps;
    result.direction_count_ = directions;
    std::size_t offset = kHeaderSize;
    for (std::size_t d = 0; d < directions; ++d) {
        auto& direction = result.directions_[d];
        direction.azimuth_rad = read_f32(offset);
        direction.elevation_rad = read_f32(offset + 4u);
        direction.left_delay_samples = read_f32(offset + 8u);
        direction.right_delay_samples = read_f32(offset + 12u);
        offset += 16;
        for (std::size_t tap = 0; tap < taps; ++tap) {
            direction.left[tap] = read_f32(offset);
            offset += 4;
        }
        for (std::size_t tap = 0; tap < taps; ++tap) {
            direction.right[tap] = read_f32(offset);
            offset += 4;
        }
        const float max_delay = static_cast<float>(kHistorySamples - taps - 2u);
        if (!std::isfinite(direction.azimuth_rad) ||
            !std::isfinite(direction.elevation_rad) ||
            !std::isfinite(direction.left_delay_samples) ||
            !std::isfinite(direction.right_delay_samples) ||
            direction.left_delay_samples < 0.0f || direction.left_delay_samples > max_delay ||
            direction.right_delay_samples < 0.0f || direction.right_delay_samples > max_delay ||
            std::abs(direction.azimuth_rad) > kHalfPi ||
            std::abs(direction.elevation_rad) > kHalfPi)
            return {{}, HrtfLoadError::invalid_measurement};
        for (std::size_t tap = 0; tap < taps; ++tap) {
            if (!std::isfinite(direction.left[tap]) || !std::isfinite(direction.right[tap]))
                return {{}, HrtfLoadError::invalid_measurement};
        }
    }
    return {result, HrtfLoadError::none};
}

} // namespace pulp::signal::spatial
