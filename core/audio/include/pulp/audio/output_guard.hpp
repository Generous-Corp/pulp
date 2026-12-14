#pragma once

#include <pulp/audio/buffer.hpp>

#include <cstdint>

namespace pulp::audio {

struct OutputGuardSettings {
    float ceiling = 4.0f;
    float runaway_level = 32.0f;
    double runaway_hold_seconds = 0.25;
    double pinned_hold_seconds = 2.0;
    double clean_hold_seconds = 1.0;
    double duck_seconds = 0.010;
    double recovery_seconds = 0.100;
};

struct OutputGuardStats {
    std::uint64_t nonfinite_samples = 0;
    std::uint64_t clipped_samples = 0;
    std::uint64_t duck_engagements = 0;
    float peak = 0;
    bool ducking = false;
};

/// Optional in-place output protection for an experimental signal path.
/// Prepare and reset on the owning thread. Process and inspect stats on one
/// thread. Publish a snapshot separately for a cross-thread reader.
class OutputGuard {
  public:
    bool prepare(double sample_rate, OutputGuardSettings settings = {}) noexcept;

    /// Apply a plain-domain ceiling value from an existing processor parameter.
    /// Like process(), this call belongs to the audio owner after prepare().
    bool set_ceiling(float ceiling) noexcept;

    void reset() noexcept;

    OutputGuardStats stats() const noexcept {
        return stats_;
    }

    /// Scrub non-finite samples and bound finite peaks immediately. Overload
    /// and recovery are measured in frames, independently of callback size.
    /// The same fade applies to every channel.
    void process(BufferView<float> output) noexcept;

  private:
    void start_ramp(double target, std::uint32_t frames) noexcept;

    OutputGuardSettings settings_{};
    OutputGuardStats stats_{};
    std::uint32_t runaway_limit_ = 0, pinned_limit_ = 0, clean_limit_ = 0;
    std::uint32_t runaway_frames_ = 0, pinned_frames_ = 0, clean_frames_ = 0;
    std::uint32_t duck_duration_ = 0, recovery_duration_ = 0, ramp_left_ = 0;
    double gain_ = 1, ramp_origin_ = 1, ramp_reciprocal_ = 0, ramp_target_ = 1;
};

} // namespace pulp::audio
