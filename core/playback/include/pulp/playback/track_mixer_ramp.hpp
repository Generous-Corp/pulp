#pragma once

#include <pulp/audio/buffer.hpp>
#include <pulp/timebase/rational_time.hpp>

#include <cstddef>

namespace pulp::playback {

/// A new renderer starts at the authored state. Later changes interpolate
/// from the last emitted multiplier across callback and transport boundaries.
class TrackMixerRamp {
  public:
    /// About 1.33 ms, rounded to the nearest frame at the program sample rate.
    static constexpr std::size_t frames_at(timebase::RationalRate sample_rate) noexcept {
        const auto frames = sample_rate.as_long_double() * (64.0L / 48'000.0L);
        return frames < 1.0L ? 1 : static_cast<std::size_t>(frames + 0.5L);
    }

    /// Advance once per output frame, even when the target changes within a block.
    float next(float target, timebase::RationalRate sample_rate) noexcept {
        if (!initialized_) {
            current_ = target;
            initialized_ = true;
        }
        if (target != target_) {
            target_ = target;
            remaining_ = current_ == target ? 0 : frames_at(sample_rate);
        }
        if (remaining_ != 0) {
            current_ += (target_ - current_) / static_cast<float>(remaining_);
            if (--remaining_ == 0)
                current_ = target_;
        }
        return current_;
    }

    void apply(float target, audio::BufferView<float> output,
               timebase::RationalRate sample_rate) noexcept {
        for (std::size_t frame = 0; frame < output.num_samples(); ++frame) {
            const auto gain = next(target, sample_rate);
            if (gain == 1.0f)
                continue;
            for (std::size_t channel = 0; channel < output.num_channels(); ++channel) {
                auto& sample = output.channel(channel)[frame];
                sample = gain == 0.0f ? 0.0f : sample * gain;
            }
        }
    }

  private:
    float current_ = 1.0f;
    float target_ = 1.0f;
    std::size_t remaining_ = 0;
    bool initialized_ = false;
};

} // namespace pulp::playback
