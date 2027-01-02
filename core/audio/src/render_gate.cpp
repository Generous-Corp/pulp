#include <pulp/audio/render_gate.hpp>

#include <cmath>
#include <limits>

namespace pulp::audio {
namespace {

void add(GateVerdict& verdict, const char* code, const char* sentence, const char* next_action,
         double at_seconds) {
    verdict.pass = false;
    verdict.findings.push_back({code, sentence, next_action, at_seconds});
}

bool measured_db(double value) noexcept {
    return std::isfinite(value) || value == -std::numeric_limits<double>::infinity();
}

} // namespace

GateVerdict check(const AudioFacts& facts, const GateRules& rules) {
    GateVerdict verdict;
    if (!std::isfinite(rules.max_true_peak_dbtp) || !std::isfinite(rules.max_dc) ||
        rules.max_dc < 0.0 || !std::isfinite(rules.max_tail_growth_db) ||
        !std::isfinite(rules.max_clipped_fraction) || rules.max_clipped_fraction < 0.0 ||
        rules.max_clipped_fraction > 1.0 ||
        (rules.lufs && (std::isnan(rules.lufs->min_lufs) || std::isnan(rules.lufs->max_lufs) ||
                        rules.lufs->min_lufs > rules.lufs->max_lufs))) {
        add(verdict, "unavailable", "gate rules contain invalid limits",
            "provide finite rule ceilings and an ordered loudness range", 0.0);
        return verdict;
    }
    if (facts.channels == 0 || !(facts.sample_rate > 0.0) || !std::isfinite(facts.sample_rate))
        add(verdict, "unavailable", "audio facts have no valid input geometry",
            "provide a non-empty capture with a supported sample rate", 0.0);
    if (!std::isfinite(facts.seconds))
        add(verdict, "unavailable", "audio duration could not be measured",
            "provide a valid finite audio buffer", 0.0);
    if (!std::isfinite(facts.silent_fraction))
        add(verdict, "unavailable", "silence fraction could not be measured",
            "provide a valid finite audio buffer", 0.0);
    if (!std::isfinite(facts.clipped_fraction))
        add(verdict, "unavailable", "clipped fraction could not be measured",
            "provide a valid finite audio buffer", 0.0);
    if (!std::isfinite(facts.dc_offset))
        add(verdict, "unavailable", "DC offset could not be measured",
            "provide a valid finite audio buffer", 0.0);
    if (rules.forbid_non_finite && facts.has_non_finite)
        add(verdict, "non_finite", "audio contains a NaN or infinity",
            "repair or re-render the source", facts.non_finite_at_seconds.value_or(0.0));
    if (rules.forbid_silence && facts.silent_fraction >= 1.0)
        add(verdict, "silent", "audio is silent", "provide a non-silent render", 0.0);
    if (facts.clipped_fraction > rules.max_clipped_fraction)
        add(verdict, "clipped", "too many samples reach the clipping threshold",
            "reduce gain before rendering", 0.0);
    if (std::isfinite(facts.dc_offset) && std::abs(facts.dc_offset) > rules.max_dc)
        add(verdict, "dc_offset", "DC offset exceeds the allowed limit",
            "remove DC offset before rendering", 0.0);
    if (std::isfinite(facts.tail_growth_db) && facts.tail_growth_db > rules.max_tail_growth_db)
        add(verdict, "tail_grows", "the tail is louder than the preceding window",
            "fix the growing tail or stop the render", facts.seconds);
    if (!measured_db(facts.true_peak_dbtp)) {
        verdict.pass = false;
        add(verdict, "unavailable", "true peak could not be measured",
            "use a supported sample rate and finite audio", 0.0);
    } else if (facts.true_peak_dbtp > rules.max_true_peak_dbtp)
        add(verdict, "too_loud", "true peak exceeds the allowed ceiling",
            "lower the render true peak", 0.0);
    if (rules.lufs && !std::isfinite(facts.lufs_integrated)) {
        add(verdict, "unavailable", "integrated loudness could not be measured",
            "provide a long enough supported render", 0.0);
    } else if (rules.lufs) {
        if (facts.lufs_integrated < rules.lufs->min_lufs)
            add(verdict, "too_quiet", "integrated loudness is below the target range",
                "master to the requested loudness", 0.0);
        if (facts.lufs_integrated > rules.lufs->max_lufs)
            add(verdict, "too_loud", "integrated loudness is above the target range",
                "master to the requested loudness", 0.0);
    }
    if (!measured_db(facts.tail_growth_db))
        add(verdict, "unavailable", "tail growth could not be measured",
            "provide two non-empty analysis windows", facts.seconds);
    if (facts.channels >= 2 && std::isfinite(facts.stereo_correlation) &&
        facts.stereo_correlation >= 0.9999)
        add(verdict, "mono_collapse", "stereo channels are effectively identical",
            "check the stereo routing", 0.0);
    return verdict;
}

} // namespace pulp::audio
