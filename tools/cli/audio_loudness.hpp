#pragma once

// Offline loudness measurement used by `pulp audio validate doctor --loudness`.
// This is deliberately a CLI-side adapter around the public signal analyzers.

#include <pulp/audio/audio_file.hpp>

#include <cstddef>
#include <optional>
#include <string>

namespace pulp::cli::audio {

struct LoudnessReading {
    bool available = false;
    std::optional<double> value;
    std::string reason;
};

struct LoudnessMeasurement {
    double sample_rate = 0.0;
    std::size_t frames = 0;
    std::size_t channels = 0;
    std::size_t padded_frames = 0;
    double duration_seconds = 0.0;
    double sample_peak_dbfs = 0.0;
    bool sample_peak_finite = false;
    std::string padding_policy;
    LoudnessReading sample_peak_reading;
    LoudnessReading integrated_lufs;
    LoudnessReading lra_lu;
    LoudnessReading true_peak_dbtp;
};

LoudnessMeasurement measure_loudness(const pulp::audio::AudioFileData& audio);

} // namespace pulp::cli::audio
