#pragma once

/// @file spatial/binaural_panner.hpp
/// Fixed-capacity binaural panning over measured or computed HRTFs.

#include <pulp/signal/spatial/hrtf.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>

namespace pulp::signal::spatial {

template <typename SampleType = float> class BinauralPannerT {
  public:
    static constexpr std::size_t kHistorySamples = 256;

    struct DirectionCues {
        float left_gain = 0.70710678f;
        float right_gain = 0.70710678f;
        float left_delay_samples = 0.0f;
        float right_delay_samples = 0.0f;
    };

    void prepare(double sample_rate, const HrtfSet& set, int max_block) noexcept {
        sample_rate_ = sample_rate;
        set_ = set;
        max_block_ = std::max(1, max_block);
        azimuth_ = target_azimuth_ = 0.0f;
        elevation_ = target_elevation_ = 0.0f;
        reset();
    }

    void set_direction(float azimuth_rad, float elevation_rad) noexcept {
        if (!std::isfinite(azimuth_rad))
            azimuth_rad = 0.0f;
        if (!std::isfinite(elevation_rad))
            elevation_rad = 0.0f;
        target_azimuth_ = std::clamp(azimuth_rad, -kHalfPi, kHalfPi);
        target_elevation_ = std::clamp(elevation_rad, -kHalfPi, kHalfPi);
    }

    [[nodiscard]] DirectionCues cues_for_direction(float azimuth_rad,
                                                   float elevation_rad) const noexcept {
        if (!std::isfinite(azimuth_rad))
            azimuth_rad = 0.0f;
        if (!std::isfinite(elevation_rad))
            elevation_rad = 0.0f;
        azimuth_rad = std::clamp(azimuth_rad, -kHalfPi, kHalfPi);
        elevation_rad = std::clamp(elevation_rad, -kHalfPi, kHalfPi);
        if (set_.kind() == HrtfSet::Kind::measured && set_.direction_count() != 0)
            return measured_cues(azimuth_rad, elevation_rad);
        const float side = std::sin(std::clamp(azimuth_rad, -kHalfPi, kHalfPi));
        const float elevation_factor = 0.92f + 0.08f * std::cos(elevation_rad);
        const float far = std::pow(10.0f, -12.0f * std::abs(side) / 20.0f);
        float left = side < 0.0f ? 1.0f : far;
        float right = side > 0.0f ? 1.0f : far;
        left *= elevation_factor;
        right *= elevation_factor;
        const float norm = 1.0f / std::sqrt(std::max(1.0e-12f, left * left + right * right));
        left *= norm;
        right *= norm;
        const float itd = set_.maximum_itd_seconds() * static_cast<float>(sample_rate_) * side;
        return {left, right, std::max(0.0f, itd), std::max(0.0f, -itd)};
    }

    void process(const SampleType* mono, SampleType* left, SampleType* right, int frames) noexcept {
        if (mono == nullptr || left == nullptr || right == nullptr || frames <= 0)
            return;
        const auto count = std::min(frames, max_block_);
        for (int frame = 0; frame < count; ++frame) {
            azimuth_ += 0.01f * (target_azimuth_ - azimuth_);
            elevation_ += 0.01f * (target_elevation_ - elevation_);
            history_[write_index_] = mono[frame];
            if (set_.kind() == HrtfSet::Kind::measured && set_.direction_count() != 0) {
                const auto& direction = nearest_direction(azimuth_, elevation_);
                left[frame] = render_fir(direction.left, direction.left_delay_samples);
                right[frame] = render_fir(direction.right, direction.right_delay_samples);
            } else {
                const auto cues = cues_for_direction(azimuth_, elevation_);
                left[frame] = read_delay(cues.left_delay_samples) * cues.left_gain;
                right[frame] = read_delay(cues.right_delay_samples) * cues.right_gain;
            }
            write_index_ = (write_index_ + 1u) % kHistorySamples;
        }
        for (int frame = count; frame < frames; ++frame)
            left[frame] = right[frame] = SampleType{};
    }

    void reset() noexcept {
        history_.fill(SampleType{});
        write_index_ = 0;
    }

    [[nodiscard]] static constexpr int latency_samples() noexcept {
        return 0;
    }

  private:
    static constexpr float kHalfPi = 1.57079632679489661923f;

    [[nodiscard]] const HrtfDirection& nearest_direction(float azimuth,
                                                         float elevation) const noexcept {
        std::size_t nearest = 0;
        float best = 1.0e30f;
        for (std::size_t i = 0; i < set_.direction_count(); ++i) {
            const auto& candidate = set_.direction(i);
            const float da = candidate.azimuth_rad - azimuth;
            const float de = candidate.elevation_rad - elevation;
            const float distance = da * da + de * de;
            if (distance < best) {
                best = distance;
                nearest = i;
            }
        }
        return set_.direction(nearest);
    }

    [[nodiscard]] DirectionCues measured_cues(float azimuth, float elevation) const noexcept {
        const auto& direction = nearest_direction(azimuth, elevation);
        float left_energy = 0.0f;
        float right_energy = 0.0f;
        for (std::size_t i = 0; i < set_.taps(); ++i) {
            left_energy += direction.left[i] * direction.left[i];
            right_energy += direction.right[i] * direction.right[i];
        }
        return {std::sqrt(left_energy), std::sqrt(right_energy), direction.left_delay_samples,
                direction.right_delay_samples};
    }

    [[nodiscard]] SampleType render_fir(const std::array<float, HrtfSet::kMaxTaps>& taps,
                                        float delay) const noexcept {
        SampleType output{};
        for (std::size_t tap = 0; tap < set_.taps(); ++tap)
            output +=
                static_cast<SampleType>(taps[tap]) * read_delay(delay + static_cast<float>(tap));
        return output;
    }

    [[nodiscard]] SampleType read_delay(float delay) const noexcept {
        const float safe_delay = std::clamp(std::isfinite(delay) ? delay : 0.0f, 0.0f,
                                            static_cast<float>(kHistorySamples - 2u));
        float wrapped = std::fmod(static_cast<float>(write_index_) - safe_delay +
                                      static_cast<float>(kHistorySamples),
                                  static_cast<float>(kHistorySamples));
        if (wrapped < 0.0f)
            wrapped += static_cast<float>(kHistorySamples);
        const auto index = static_cast<std::size_t>(wrapped);
        const auto next = (index + 1u) % kHistorySamples;
        const float fraction = wrapped - static_cast<float>(index);
        return static_cast<SampleType>(history_[index] * (1.0f - fraction) +
                                       history_[next] * fraction);
    }

    HrtfSet set_ = HrtfSet::computed_spherical_head();
    double sample_rate_ = 48000.0;
    int max_block_ = 0;
    float azimuth_ = 0.0f;
    float elevation_ = 0.0f;
    float target_azimuth_ = 0.0f;
    float target_elevation_ = 0.0f;
    std::array<SampleType, kHistorySamples> history_{};
    std::size_t write_index_ = 0;
};

using BinauralPanner = BinauralPannerT<float>;
using BinauralPanner64 = BinauralPannerT<double>;

} // namespace pulp::signal::spatial
