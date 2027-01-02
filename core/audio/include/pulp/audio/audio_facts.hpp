#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>

namespace pulp::audio {

template <typename SampleType> class BufferView;

/// Options controlling the offline, deterministic facts pass.
struct AnalyzeOptions {
    /// Samples at or below this magnitude count as silent.
    double silence_threshold = 1.0e-5;
    /// Samples at or above this magnitude count as clipped.
    double clip_threshold = 1.0;
    /// Width of each tail window used to measure tail growth.
    double tail_window_seconds = 0.1;
};

/// Scalar facts shared by CLI, agent controls and product render gates.
/// Values that cannot be measured are represented by a non-finite value or an
/// empty optional; callers must not silently substitute a guessed value.
struct AudioFacts {
    double seconds = 0.0;
    std::size_t channels = 0;
    double sample_rate = 0.0;
    // A NaN means that the analyzer could not measure this fact.  Zero is a
    // valid measured value and must never be used as the unavailable sentinel.
    double peak_dbfs = std::numeric_limits<double>::quiet_NaN();
    double true_peak_dbtp = std::numeric_limits<double>::quiet_NaN();
    double rms_dbfs = std::numeric_limits<double>::quiet_NaN();
    double lufs_integrated = std::numeric_limits<double>::quiet_NaN();
    /// Non-empty when loudness was refused before measurement by the layout.
    std::string lufs_unavailable_reason;
    double dc_offset = std::numeric_limits<double>::quiet_NaN();
    double crest_db = std::numeric_limits<double>::quiet_NaN();
    bool has_non_finite = false;
    /// Frame time of the first non-finite sample, when one was observed.
    std::optional<double> non_finite_at_seconds;
    double silent_fraction = std::numeric_limits<double>::quiet_NaN();
    double clipped_fraction = std::numeric_limits<double>::quiet_NaN();
    double stereo_correlation = std::numeric_limits<double>::quiet_NaN();
    double tail_growth_db = std::numeric_limits<double>::quiet_NaN();
    std::optional<double> bpm;
    std::optional<double> key_confidence;
    std::string key;
};

/// Analyze a decoded, deinterleaved buffer. The function is offline-only and
/// may allocate for its result; it never mutates the input view.
AudioFacts analyze(BufferView<const float> audio, double sample_rate,
                   const AnalyzeOptions& options = {});

} // namespace pulp::audio
