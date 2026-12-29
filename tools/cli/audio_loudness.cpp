#include "audio_loudness.hpp"

#include <pulp/signal/multi_channel_meter.hpp>
#include <pulp/signal/true_peak_limiter.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

namespace pulp::cli::audio {
namespace {

constexpr std::size_t kTruePeakPadding = pulp::signal::TruePeakLimiter64::interpolation_taps() - 1;
constexpr double kIntegratedSeconds = 0.4;
constexpr double kLraSeconds = 3.0;

LoudnessReading unavailable(std::string reason) {
    LoudnessReading reading;
    reading.reason = std::move(reason);
    return reading;
}

LoudnessReading available(double value, std::string reason) {
    LoudnessReading reading;
    reading.available = true;
    reading.value = value;
    reading.reason = std::move(reason);
    return reading;
}

std::string duration_message(double actual, double required, std::size_t frames,
                             std::size_t minimum_frames, std::size_t hop_count) {
    std::string message = "actual duration " + std::to_string(actual) + " s";
    if (actual < required)
        message += " is shorter than the " + std::to_string(required) + " s minimum";
    else
        message += " provides " + std::to_string(frames) + " real frames, fewer than the " +
                   std::to_string(hop_count) + " rounded 100 ms hops (" +
                   std::to_string(minimum_frames) + " frames)";
    return message;
}

} // namespace

LoudnessMeasurement measure_loudness(const pulp::audio::AudioFileData& audio) {
    LoudnessMeasurement result;
    result.sample_rate = static_cast<double>(audio.sample_rate);
    result.frames = static_cast<std::size_t>(audio.num_frames());
    result.channels = audio.channels.size();
    result.duration_seconds =
        result.sample_rate > 0.0 ? static_cast<double>(result.frames) / result.sample_rate : 0.0;
    result.padding_policy =
        "zero-pad only the final partial 100 ms loudness hop; eligibility uses real frames";

    double sample_peak = 0.0;
    bool finite_samples = true;
    bool bounded_samples = true;
    for (const auto& channel : audio.channels) {
        for (const float sample : channel) {
            if (!std::isfinite(static_cast<double>(sample))) {
                finite_samples = false;
                continue;
            }
            const auto magnitude = std::abs(static_cast<double>(sample));
            if (magnitude > pulp::signal::kMaxMeterInputMagnitude)
                bounded_samples = false;
            sample_peak = std::max(sample_peak, magnitude);
        }
    }
    result.sample_peak_finite = finite_samples && bounded_samples && sample_peak > 0.0;
    if (result.sample_peak_finite) {
        result.sample_peak_dbfs = 20.0 * std::log10(sample_peak);
        result.sample_peak_reading =
            available(result.sample_peak_dbfs, "finite sample peak across the real programme");
    } else if (!finite_samples) {
        result.sample_peak_reading = unavailable("input contains non-finite samples");
    } else if (!bounded_samples) {
        result.sample_peak_reading =
            unavailable("input sample magnitude exceeds the finite analyzer limit of 1e6");
    } else {
        result.sample_peak_reading =
            unavailable("input is silent, so sample peak has no finite dBFS value");
    }

    if (result.frames == 0 || result.channels == 0) {
        result.sample_peak_reading = unavailable("audio has no samples or channels");
        result.integrated_lufs = unavailable("audio has no samples or channels");
        result.lra_lu = unavailable("audio has no samples or channels");
        result.true_peak_dbtp = unavailable("audio has no samples or channels");
        return result;
    }
    if (!finite_samples || !bounded_samples) {
        const auto reason =
            finite_samples
                ? std::string("input sample magnitude exceeds the finite analyzer limit of 1e6")
                : std::string("input contains non-finite samples");
        result.integrated_lufs = unavailable(reason);
        result.lra_lu = unavailable(reason);
        result.true_peak_dbtp = unavailable(reason);
        return result;
    }

    const auto sample_rate = result.sample_rate;
    const bool meter_rate_supported = std::isfinite(sample_rate) && sample_rate > 0.0 &&
                                      sample_rate <= std::numeric_limits<int>::max();
    const auto hop_samples =
        meter_rate_supported
            ? static_cast<std::size_t>(std::max<long long>(1, std::llround(sample_rate * 0.1)))
            : 0;
    const auto frames_for_seconds = [&](double seconds) {
        if (!meter_rate_supported)
            return std::size_t{0};
        return static_cast<std::size_t>(std::ceil(sample_rate * seconds));
    };
    // Eligibility must cover both the analyzer's rounded 100 ms hop count and
    // the stated real-time duration. At odd rates those bounds differ.
    const auto integrated_min_frames =
        std::max(hop_samples * 4, frames_for_seconds(kIntegratedSeconds));
    const auto lra_min_frames = std::max(hop_samples * 30, frames_for_seconds(kLraSeconds));

    pulp::signal::MultiChannelMeter meter;
    bool meter_supported = false;
    if (meter_rate_supported && result.channels <= pulp::signal::kMaxMeterChannels) {
        meter.prepare(sample_rate, static_cast<int>(result.channels));
        meter_supported = meter.loudness_supported();
    }

    if (!meter_supported) {
        result.integrated_lufs =
            unavailable("sample rate or channel layout has no supported BS.1770 mapping");
        result.lra_lu =
            unavailable("sample rate or channel layout has no supported BS.1770 mapping");
    } else {
        std::vector<const float*> pointers;
        pointers.reserve(result.channels);
        for (const auto& channel : audio.channels)
            pointers.push_back(channel.data());
        if (result.frames > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            result.integrated_lufs = unavailable("frame count exceeds the analyzer limit");
            result.lra_lu = unavailable("frame count exceeds the analyzer limit");
        } else {
            meter.process(pointers.data(), static_cast<int>(result.channels),
                          static_cast<int>(result.frames));
            result.padded_frames =
                hop_samples > 0 ? (hop_samples - (result.frames % hop_samples)) % hop_samples : 0;
            if (result.padded_frames != 0) {
                std::vector<std::vector<float>> padding(
                    result.channels, std::vector<float>(result.padded_frames, 0.0f));
                std::vector<const float*> padding_pointers;
                padding_pointers.reserve(result.channels);
                for (const auto& channel : padding)
                    padding_pointers.push_back(channel.data());
                meter.process(padding_pointers.data(), static_cast<int>(result.channels),
                              static_cast<int>(result.padded_frames));
            }

            const auto& snapshot = meter.snapshot();
            if (result.frames < integrated_min_frames) {
                result.integrated_lufs =
                    unavailable(duration_message(result.duration_seconds, kIntegratedSeconds,
                                                 result.frames, integrated_min_frames, 4));
            } else if (std::isfinite(snapshot.lufs_integrated)) {
                result.integrated_lufs =
                    available(static_cast<double>(snapshot.lufs_integrated),
                              "BS.1770 gated integrated loudness over the real programme");
            } else {
                result.integrated_lufs = unavailable(
                    "no finite integrated loudness after the absolute gate; input may be silent");
            }

            if (result.frames < lra_min_frames) {
                result.lra_lu = unavailable(duration_message(result.duration_seconds, kLraSeconds,
                                                             result.frames, lra_min_frames, 30));
            } else if (snapshot.loudness_range_valid && std::isfinite(snapshot.loudness_range_lu)) {
                result.lra_lu = available(static_cast<double>(snapshot.loudness_range_lu),
                                          "EBU 3 s short-term loudness distribution in LU");
            } else {
                result.lra_lu =
                    unavailable("no finite loudness range after gating; input may be silent");
            }
        }
    }

    if (!std::isfinite(sample_rate) || sample_rate < 8000.0 ||
        sample_rate > pulp::signal::TruePeakLimiter64::maximum_supported_sample_rate()) {
        result.true_peak_dbtp =
            unavailable("sample rate is outside the true-peak detector range of 8000..384000 Hz");
        return result;
    }

    double true_peak = 0.0;
    std::array<double, pulp::signal::TruePeakLimiter64::interpolation_taps()> window{};
    for (const auto& channel : audio.channels) {
        pulp::signal::TruePeakLimiter64 detector;
        if (!detector.prepare(sample_rate, 1)) {
            result.true_peak_dbtp = unavailable("true-peak detector preparation was rejected");
            return result;
        }
        // detector_phases() reconstructs a centred 129-sample window. Walk
        // through the real programme and flush the 64-sample future side with
        // zeros so a peak in the final partial block is included. The leading
        // underflow guard supplies the matching zero-padded history.
        const std::size_t end = result.frames + kTruePeakPadding;
        for (std::size_t frame = 0; frame < end; ++frame) {
            for (std::size_t tap = 0; tap < window.size(); ++tap) {
                const bool before_start = tap > frame;
                const auto original = before_start ? 0 : frame - tap;
                window[tap] = !before_start && original < channel.size()
                                  ? static_cast<double>(channel[original])
                                  : 0.0;
            }
            const auto phases = detector.detector_phases(window);
            for (const double phase : phases)
                true_peak = std::max(true_peak, std::abs(phase));
        }
    }
    if (!(true_peak > 0.0) || !std::isfinite(true_peak)) {
        result.true_peak_dbtp =
            unavailable("input is silent, so true peak has no finite dBTP value");
    } else {
        result.true_peak_dbtp =
            available(20.0 * std::log10(true_peak),
                      "8-phase 129-tap true-peak detector with zero-padded start and tail");
    }
    return result;
}

} // namespace pulp::cli::audio
