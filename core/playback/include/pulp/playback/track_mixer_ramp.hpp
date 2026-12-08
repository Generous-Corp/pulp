#pragma once

#include <pulp/audio/buffer.hpp>

#include <cstddef>

namespace pulp::playback {

/// A new renderer starts at the authored state. Later changes interpolate
/// from the last emitted multiplier across callback and transport boundaries.
class TrackMixerRamp {
  public:
    static constexpr std::size_t frames = 64;

    void apply(float target, audio::BufferView<float> output) noexcept {
        if (!initialized_) {
            current_ = target;
            initialized_ = true;
        }
        if (target != target_) {
            target_ = target;
            remaining_ = current_ == target ? 0 : frames;
        }
        if (remaining_ == 0 && current_ == 1.0f)
            return;
        for (std::size_t frame = 0; frame < output.num_samples(); ++frame) {
            if (remaining_ != 0) {
                current_ += (target_ - current_) / static_cast<float>(remaining_);
                if (--remaining_ == 0)
                    current_ = target_;
            }
            for (std::size_t channel = 0; channel < output.num_channels(); ++channel) {
                auto& sample = output.channel(channel)[frame];
                sample = current_ == 0.0f ? 0.0f : sample * current_;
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
