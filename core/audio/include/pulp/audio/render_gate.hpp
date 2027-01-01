#pragma once

#include <limits>
#include <optional>
#include <string>
#include <vector>

#include <pulp/audio/audio_facts.hpp>

namespace pulp::audio {

struct LoudnessRange {
    double min_lufs = -std::numeric_limits<double>::infinity();
    double max_lufs = std::numeric_limits<double>::infinity();
};

struct GateRules {
    bool forbid_non_finite = true;
    bool forbid_silence = true;
    double max_true_peak_dbtp = 0.0;
    double max_dc = 0.01;
    /// Steady material varies between two short windows; 3 dB covers that ripple.
    double max_tail_growth_db = 3.0;
    double max_clipped_fraction = 0.001;
    std::optional<LoudnessRange> lufs;
};

struct GateFinding {
    std::string code;
    std::string sentence;
    std::string next_action;
    double at_seconds = 0.0;
};

struct GateVerdict {
    bool pass = true;
    std::vector<GateFinding> findings;
};

/// Apply stable, machine-readable render rules to a facts snapshot.
GateVerdict check(const AudioFacts& facts, const GateRules& rules = {});

} // namespace pulp::audio
