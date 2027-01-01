#include <pulp/audio/audio_facts.hpp>
#include <pulp/audio/buffer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

#include <pulp/signal/multi_channel_meter.hpp>
#include <pulp/signal/true_peak_limiter.hpp>

namespace pulp::audio {
namespace {

constexpr double kNegInfinity = -std::numeric_limits<double>::infinity();

double dbfs(double linear) noexcept {
    return linear > 0.0 && std::isfinite(linear) ? 20.0 * std::log10(linear) : kNegInfinity;
}

} // namespace

AudioFacts analyze(BufferView<const float> audio, double sample_rate,
                   const AnalyzeOptions& options) {
    AudioFacts facts;
    facts.channels = audio.num_channels();
    facts.sample_rate = sample_rate;
    facts.seconds =
        sample_rate > 0.0 ? static_cast<double>(audio.num_samples()) / sample_rate : 0.0;
    facts.peak_dbfs = kNegInfinity;
    facts.rms_dbfs = kNegInfinity;

    const auto frames = audio.num_samples();
    const auto channels = audio.num_channels();
    const auto sample_count = frames * channels;
    if (frames == 0 || channels == 0 || !audio.has_valid_channels()) {
        facts.silent_fraction = sample_count == 0 ? 1.0 : 0.0;
        return facts;
    }

    double peak = 0.0;
    long double sum = 0.0;
    long double sum_sq = 0.0;
    std::size_t silent = 0;
    std::size_t clipped = 0;
    std::size_t finite_count = 0;
    double largest_dc = 0.0;
    // Scan in frame order so the timing of a non-finite sample is independent
    // of channel ordering.
    for (std::size_t i = 0; i < frames; ++i) {
        for (std::size_t ch = 0; ch < channels; ++ch) {
            if (std::isfinite(static_cast<double>(audio.channel(ch)[i])))
                continue;
            facts.has_non_finite = true;
            if (sample_rate > 0.0 && std::isfinite(sample_rate))
                facts.non_finite_at_seconds = static_cast<double>(i) / sample_rate;
            break;
        }
        if (facts.non_finite_at_seconds)
            break;
    }
    for (std::size_t ch = 0; ch < channels; ++ch) {
        const auto samples = audio.channel(ch);
        long double channel_sum = 0.0;
        std::size_t channel_finite = 0;
        for (std::size_t i = 0; i < samples.size(); ++i) {
            const float sample = samples[i];
            const double value = static_cast<double>(sample);
            if (!std::isfinite(value)) {
                facts.has_non_finite = true;
                continue;
            }
            const double magnitude = std::abs(value);
            ++finite_count;
            ++channel_finite;
            channel_sum += value;
            peak = std::max(peak, magnitude);
            sum += value;
            sum_sq += static_cast<long double>(value) * value;
            if (magnitude <= std::max(0.0, options.silence_threshold))
                ++silent;
            if (magnitude >= std::max(0.0, options.clip_threshold))
                ++clipped;
        }
        if (channel_finite > 0)
            largest_dc =
                std::max(largest_dc, std::abs(static_cast<double>(
                                         channel_sum / static_cast<long double>(channel_finite))));
    }

    const double denominator = static_cast<double>(sample_count);
    facts.silent_fraction = denominator > 0.0 ? static_cast<double>(silent) / denominator : 1.0;
    facts.clipped_fraction = denominator > 0.0 ? static_cast<double>(clipped) / denominator : 0.0;
    facts.peak_dbfs = dbfs(peak);
    if (finite_count > 0) {
        const double count = static_cast<double>(finite_count);
        const double rms = std::sqrt(static_cast<double>(sum_sq / count));
        facts.rms_dbfs = dbfs(rms);
        facts.dc_offset = largest_dc;
        if (std::isfinite(facts.rms_dbfs) && std::isfinite(facts.peak_dbfs))
            facts.crest_db = facts.peak_dbfs - facts.rms_dbfs;
    }

    if (channels > pulp::signal::kMaxMeterChannels)
        facts.lufs_unavailable_reason = "unsupported channel count";
    if (!facts.has_non_finite && std::isfinite(sample_rate) && sample_rate > 0.0 &&
        channels <= pulp::signal::kMaxMeterChannels &&
        frames <= static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        pulp::signal::MultiChannelMeter meter;
        meter.prepare(sample_rate, static_cast<int>(channels), nullptr,
                      pulp::signal::MeterFeatures::loudness);
        if (meter.loudness_supported()) {
            std::vector<const float*> pointers;
            pointers.reserve(channels);
            for (std::size_t ch = 0; ch < channels; ++ch)
                pointers.push_back(audio.channel_ptr(ch));
            meter.process(pointers.data(), static_cast<int>(channels), static_cast<int>(frames));
            facts.lufs_integrated = meter.snapshot().lufs_integrated;
        } else
            facts.lufs_unavailable_reason = "unsupported channel layout";
    }

    if (!facts.has_non_finite && sample_rate >= 8000.0 &&
        sample_rate <= pulp::signal::TruePeakLimiter64::maximum_supported_sample_rate()) {
        double true_peak = 0.0;
        std::array<double, pulp::signal::TruePeakLimiter64::interpolation_taps()> window{};
        constexpr std::size_t padding = pulp::signal::TruePeakLimiter64::interpolation_taps() - 1;
        for (std::size_t ch = 0; ch < channels; ++ch) {
            pulp::signal::TruePeakLimiter64 detector;
            if (!detector.prepare(sample_rate, 1))
                break;
            const auto samples = audio.channel(ch);
            const std::size_t end = frames + padding;
            for (std::size_t frame = 0; frame < end; ++frame) {
                for (std::size_t tap = 0; tap < window.size(); ++tap) {
                    const bool before_start = tap > frame;
                    const auto original = before_start ? 0 : frame - tap;
                    window[tap] = !before_start && original < samples.size()
                                      ? static_cast<double>(samples[original])
                                      : 0.0;
                }
                for (const double phase : detector.detector_phases(window))
                    true_peak = std::max(true_peak, std::abs(phase));
            }
        }
        // A supported finite capture with no signal has a measured -inf true
        // peak. Unsupported rates and non-finite input retain NaN (unavailable).
        if (std::isfinite(true_peak))
            facts.true_peak_dbtp = dbfs(true_peak);
    }

    if (channels >= 2 && !facts.has_non_finite) {
        long double left_sum = 0.0, right_sum = 0.0;
        for (std::size_t i = 0; i < frames; ++i) {
            left_sum += audio.channel(0)[i];
            right_sum += audio.channel(1)[i];
        }
        const long double count = static_cast<long double>(frames);
        const long double left_mean = left_sum / count;
        const long double right_mean = right_sum / count;
        long double covariance = 0.0, left_var = 0.0, right_var = 0.0;
        for (std::size_t i = 0; i < frames; ++i) {
            const long double left = audio.channel(0)[i] - left_mean;
            const long double right = audio.channel(1)[i] - right_mean;
            covariance += left * right;
            left_var += left * left;
            right_var += right * right;
        }
        const long double denominator_corr = std::sqrt(left_var * right_var);
        // Correlation is undefined when either channel has zero variance. Do
        // not turn a varying channel plus silent channel into mono collapse.
        if (denominator_corr > 0.0)
            facts.stereo_correlation = static_cast<double>(covariance / denominator_corr);
    }

    if (frames > 1 && sample_rate > 0.0 && options.tail_window_seconds > 0.0) {
        const auto window = std::max<std::size_t>(
            1, static_cast<std::size_t>(std::llround(sample_rate * options.tail_window_seconds)));
        const auto tail_start = frames > window ? frames - window : 0;
        const auto prior_end = tail_start;
        const auto prior_start = prior_end > window ? prior_end - window : 0;
        if (prior_end > prior_start && tail_start < frames) {
            long double prior_sq = 0.0, tail_sq = 0.0;
            std::size_t prior_count = 0, tail_count = 0;
            for (std::size_t ch = 0; ch < channels; ++ch) {
                const auto samples = audio.channel(ch);
                for (std::size_t i = prior_start; i < prior_end; ++i) {
                    if (std::isfinite(samples[i])) {
                        prior_sq += static_cast<long double>(samples[i]) * samples[i];
                        ++prior_count;
                    }
                }
                for (std::size_t i = tail_start; i < frames; ++i) {
                    if (std::isfinite(samples[i])) {
                        tail_sq += static_cast<long double>(samples[i]) * samples[i];
                        ++tail_count;
                    }
                }
            }
            if (prior_count > 0 && tail_count > 0) {
                const double prior_rms = std::sqrt(static_cast<double>(prior_sq / prior_count));
                const double tail_rms = std::sqrt(static_cast<double>(tail_sq / tail_count));
                if (prior_rms > 0.0 && tail_rms > 0.0)
                    facts.tail_growth_db = 20.0 * std::log10(tail_rms / prior_rms);
                else if (prior_rms > 0.0 && tail_rms == 0.0)
                    facts.tail_growth_db = kNegInfinity;
                else if (tail_rms == 0.0 && peak > 0.0)
                    facts.tail_growth_db = 0.0; // Silence padding after a signal does not grow.
                // A file without any signal has no ratio and stays unavailable.
            }
        }
    }
    return facts;
}

} // namespace pulp::audio
