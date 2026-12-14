#include <pulp/audio/output_guard.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

namespace pulp::audio {
namespace {

std::uint32_t frames(double sample_rate, double seconds) noexcept {
    const double value = sample_rate * seconds;
    if (!std::isfinite(seconds) || !std::isfinite(value) || value <= 0 ||
        value > std::numeric_limits<std::uint32_t>::max())
        return 0;
    return static_cast<std::uint32_t>(std::ceil(value));
}

void advance(std::uint32_t& count, std::uint32_t limit, bool active) noexcept {
    count = active ? count + (count < limit) : 0;
}

} // namespace

bool OutputGuard::prepare(double sample_rate, OutputGuardSettings settings) noexcept {
    if (!std::isfinite(sample_rate) || sample_rate <= 0 || !std::isfinite(settings.ceiling) ||
        settings.ceiling <= 0 || !std::isfinite(settings.runaway_level) ||
        settings.runaway_level < settings.ceiling)
        return false;

    const auto runaway = frames(sample_rate, settings.runaway_hold_seconds);
    const auto pinned = frames(sample_rate, settings.pinned_hold_seconds);
    const auto clean = frames(sample_rate, settings.clean_hold_seconds);
    const auto duck = frames(sample_rate, settings.duck_seconds);
    const auto recovery = frames(sample_rate, settings.recovery_seconds);
    if (runaway == 0 || pinned == 0 || clean == 0 || duck == 0 || recovery == 0)
        return false;

    settings_ = settings;
    runaway_limit_ = runaway;
    pinned_limit_ = pinned;
    clean_limit_ = clean;
    duck_duration_ = duck;
    recovery_duration_ = recovery;
    reset();
    return true;
}

bool OutputGuard::set_ceiling(float ceiling) noexcept {
    if (runaway_limit_ == 0 || !std::isfinite(ceiling) || ceiling <= 0 ||
        ceiling > settings_.runaway_level)
        return false;
    settings_.ceiling = ceiling;
    return true;
}

void OutputGuard::reset() noexcept {
    runaway_frames_ = pinned_frames_ = clean_frames_ = 0;
    gain_ = 1;
    ramp_left_ = 0;
    stats_ = {};
}

void OutputGuard::process(BufferView<float> output) noexcept {
    const auto channels = output.num_channels();
    if (runaway_limit_ == 0 || channels == 0)
        return;

    for (std::size_t frame = 0; frame < output.num_samples(); ++frame) {
        std::size_t affected = 0;
        float peak = 0;
        for (std::size_t channel = 0; channel < channels; ++channel) {
            auto& sample = output.channel_ptr(channel)[frame];
            if (!std::isfinite(sample)) {
                sample = 0;
                ++stats_.nonfinite_samples;
                ++affected;
                continue;
            }
            const auto magnitude = std::abs(sample);
            peak = std::max(peak, magnitude);
            if (magnitude > settings_.ceiling) {
                sample = std::clamp(sample, -settings_.ceiling, settings_.ceiling);
                ++stats_.clipped_samples;
                ++affected;
            }
        }
        stats_.peak = std::max(stats_.peak, peak);
        advance(runaway_frames_, runaway_limit_, peak > settings_.runaway_level);
        advance(pinned_frames_, pinned_limit_, affected >= channels / 2 + channels % 2);
        advance(clean_frames_, clean_limit_, affected == 0 && peak <= settings_.runaway_level);
        if (!stats_.ducking &&
            (runaway_frames_ == runaway_limit_ || pinned_frames_ == pinned_limit_)) {
            stats_.ducking = true;
            ++stats_.duck_engagements;
            start_ramp(0, duck_duration_);
        } else if (stats_.ducking && clean_frames_ == clean_limit_) {
            stats_.ducking = false;
            start_ramp(1, recovery_duration_);
        }

        if (ramp_left_ > 0) {
            --ramp_left_;
            gain_ = std::lerp(ramp_target_, ramp_origin_, ramp_left_ * ramp_reciprocal_);
        }
        if (gain_ != 1) {
            for (std::size_t channel = 0; channel < channels; ++channel)
                output.channel_ptr(channel)[frame] *= static_cast<float>(gain_);
        }
    }
}

void OutputGuard::start_ramp(double target, std::uint32_t frames) noexcept {
    ramp_left_ = frames;
    ramp_target_ = target;
    ramp_origin_ = gain_;
    ramp_reciprocal_ = 1.0 / frames;
}

} // namespace pulp::audio
