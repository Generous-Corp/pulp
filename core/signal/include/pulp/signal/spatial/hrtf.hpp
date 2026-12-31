#pragma once

/// @file spatial/hrtf.hpp
/// A bounded HRTF set container with a computed spherical-head fallback.

#include <algorithm>
#include <array>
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
    static constexpr float kDefaultHeadRadiusMetres = 0.0875f;
    static constexpr float kDefaultSpeedOfSoundMetresPerSecond = 343.0f;
    static constexpr float kDefaultMaximumItdSeconds = 0.00063f;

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
    auto read_u16 = [&](std::size_t offset) {
        std::uint16_t value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    };
    auto read_u32 = [&](std::size_t offset) {
        std::uint32_t value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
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
        std::memcpy(&direction.azimuth_rad, bytes.data() + offset, 4);
        std::memcpy(&direction.elevation_rad, bytes.data() + offset + 4, 4);
        std::memcpy(&direction.left_delay_samples, bytes.data() + offset + 8, 4);
        std::memcpy(&direction.right_delay_samples, bytes.data() + offset + 12, 4);
        offset += 16;
        for (std::size_t tap = 0; tap < taps; ++tap) {
            std::memcpy(&direction.left[tap], bytes.data() + offset, 4);
            offset += 4;
        }
        for (std::size_t tap = 0; tap < taps; ++tap) {
            std::memcpy(&direction.right[tap], bytes.data() + offset, 4);
            offset += 4;
        }
    }
    return {result, HrtfLoadError::none};
}

} // namespace pulp::signal::spatial
