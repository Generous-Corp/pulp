#pragma once

/// @file spatial/spatial_models.hpp
/// Distance, occlusion, Doppler and first-order rectangular-room geometry.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <span>

namespace pulp::signal::spatial {

struct DistanceModel {
    enum class Curve { inverse, linear, exponential };
    float reference = 1.0f;
    float maximum = 100.0f;
    float rolloff = 1.0f;
    Curve curve = Curve::inverse;
    float air_absorption = 0.0f;

    [[nodiscard]] float gain(float distance) const noexcept {
        if (!std::isfinite(distance) || distance <= 0.0f)
            return 0.0f;
        const float d = std::max(reference, std::min(distance, maximum));
        const float normalized = d / std::max(reference, 1.0e-6f);
        switch (curve) {
        case Curve::inverse:
            return 1.0f / (1.0f + rolloff * (normalized - 1.0f));
        case Curve::linear:
            return std::max(0.0f, 1.0f - rolloff * (normalized - 1.0f));
        case Curve::exponential:
            return std::pow(normalized, -std::max(0.0f, rolloff));
        }
        return 0.0f;
    }
};

class OcclusionFilter {
  public:
    bool prepare(double sample_rate) noexcept {
        if (!std::isfinite(sample_rate) || sample_rate < 1000.0)
            return false;
        sample_rate_ = sample_rate;
        reset();
        return true;
    }

    void set_occlusion(float amount) noexcept {
        occlusion_ = std::clamp(std::isfinite(amount) ? amount : 1.0f, 0.0f, 1.0f);
        gain_ = 1.0f - 0.65f * occlusion_;
        const float cutoff = 18000.0f - 15500.0f * occlusion_;
        coefficient_ = 1.0f - std::exp(-2.0f * static_cast<float>(std::numbers::pi) * cutoff /
                                        static_cast<float>(sample_rate_));
    }

    [[nodiscard]] float process_sample(float input) noexcept {
        if (!std::isfinite(input)) {
            reset();
            return 0.0f;
        }
        state_ += coefficient_ * (input - state_);
        return state_ * gain_;
    }

    void reset() noexcept { state_ = 0.0f; }
    [[nodiscard]] float occlusion() const noexcept { return occlusion_; }
    [[nodiscard]] float gain() const noexcept { return gain_; }

  private:
    double sample_rate_ = 48000.0;
    float occlusion_ = 0.0f;
    float gain_ = 1.0f;
    float coefficient_ = 0.9f;
    float state_ = 0.0f;
};

class DopplerLine {
  public:
    bool prepare(double sample_rate, float initial_distance_metres = 1.0f) noexcept {
        if (!std::isfinite(sample_rate) || sample_rate < 1000.0 ||
            !std::isfinite(initial_distance_metres) || initial_distance_metres <= 0.0f)
            return false;
        sample_rate_ = sample_rate;
        distance_metres_ = initial_distance_metres;
        delay_samples_ = initial_distance_metres / speed_of_sound_ * static_cast<float>(sample_rate);
        reset();
        return true;
    }

    void set_radial_velocity_mps(float metres_per_second) noexcept {
        radial_velocity_mps_ = std::clamp(std::isfinite(metres_per_second) ? metres_per_second : 0.0f,
                                          -100.0f, 100.0f);
    }

    [[nodiscard]] float frequency_ratio() const noexcept {
        return speed_of_sound_ / std::max(1.0f, speed_of_sound_ + radial_velocity_mps_);
    }

    [[nodiscard]] float shifted_frequency(float source_hz) const noexcept {
        return source_hz * frequency_ratio();
    }

    [[nodiscard]] float delay_samples() const noexcept { return delay_samples_; }

    // The delay trajectory is prepared here so a future renderer can feed it
    // into FractionalDelayLine without changing the public Doppler contract.
    void advance() noexcept {
        delay_samples_ += radial_velocity_mps_ / speed_of_sound_;
        delay_samples_ = std::clamp(delay_samples_, 1.0f,
                                    static_cast<float>(sample_rate_ * 2.0));
    }

    void reset() noexcept {}

  private:
    static constexpr float speed_of_sound_ = 343.0f;
    double sample_rate_ = 48000.0;
    float distance_metres_ = 1.0f;
    float radial_velocity_mps_ = 0.0f;
    float delay_samples_ = 140.0f;
};

struct BoxRoom {
    std::array<float, 3> size{6.0f, 3.0f, 9.0f};
    // x-, x+, y-, y+, z-, z+ absorption coefficients in [0, 1].
    std::array<float, 6> absorption{0.2f, 0.2f, 0.3f, 0.3f, 0.1f, 0.5f};

    [[nodiscard]] bool valid() const noexcept {
        for (const auto value : size)
            if (!std::isfinite(value) || value <= 0.0f)
                return false;
        for (const auto value : absorption)
            if (!std::isfinite(value) || value < 0.0f || value > 1.0f)
                return false;
        return true;
    }
};

struct ReflectionTap {
    float delay_seconds = 0.0f;
    float gain = 0.0f;
    float image_position[3]{};
    int wall = -1;
};

class BoxRoomReflections {
  public:
    static constexpr float kSpeedOfSoundMetresPerSecond = 343.0f;

    [[nodiscard]] static std::size_t first_order(const BoxRoom& room, const float listener[3],
                                                 const float source[3],
                                                 std::span<ReflectionTap> output) noexcept {
        if (!room.valid() || listener == nullptr || source == nullptr || output.size() < 6)
            return 0;
        for (int wall = 0; wall < 6; ++wall) {
            auto image = std::array{source[0], source[1], source[2]};
            const int axis = wall / 2;
            const bool positive = (wall & 1) != 0;
            image[axis] = positive ? 2.0f * room.size[axis] - source[axis] : -source[axis];
            const float dx = image[0] - listener[0];
            const float dy = image[1] - listener[1];
            const float dz = image[2] - listener[2];
            const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
            output[static_cast<std::size_t>(wall)] = {
                distance / kSpeedOfSoundMetresPerSecond,
                (1.0f - room.absorption[static_cast<std::size_t>(wall)]) /
                    std::max(1.0f, distance),
                {image[0], image[1], image[2]}, wall};
        }
        return 6;
    }
};

} // namespace pulp::signal::spatial
