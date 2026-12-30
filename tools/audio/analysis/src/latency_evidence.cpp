// latency_evidence.cpp — pure measured-versus-reported latency evaluators.
// See latency_evidence.hpp for the contract. The rule that shapes every branch
// here: a delay this code is not sure of is `not_measurable`, never a match.

#include <pulp/audio/analysis/latency_evidence.hpp>

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <iomanip>
#include <sstream>
#include <vector>

namespace pulp::test::audio {

namespace {

bool same_shape(const pulp::audio::Buffer<float>& a, const pulp::audio::Buffer<float>& b) {
    return a.num_channels() == b.num_channels() && a.num_samples() == b.num_samples();
}

// Shortest common shape of two buffers — the region where a comparison is
// meaningful at all.
struct CommonShape {
    std::size_t channels = 0;
    std::int64_t frames = 0;
};

CommonShape common_shape(const pulp::audio::Buffer<float>& a,
                         const pulp::audio::Buffer<float>& b) {
    CommonShape s;
    s.channels = std::min(a.num_channels(), b.num_channels());
    s.frames = static_cast<std::int64_t>(
        std::min(a.num_samples(), b.num_samples()));
    return s;
}

// L2 norm across all channels over [start, start + frames).
double buffer_norm(const pulp::audio::Buffer<float>& buffer, std::size_t channels,
                   std::int64_t frames, std::int64_t start = 0) {
    if (channels == 0 || frames <= 0) return 0.0;
    double acc = 0.0;
    for (std::size_t ch = 0; ch < channels; ++ch) {
        const auto samples = buffer.channel(ch);
        for (std::int64_t n = 0; n < frames; ++n) {
            const double v = static_cast<double>(samples[static_cast<std::size_t>(start + n)]);
            acc += v * v;
        }
    }
    return std::sqrt(acc);
}

double buffer_rms(const pulp::audio::Buffer<float>& buffer, std::size_t channels,
                  std::int64_t frames, std::int64_t start = 0) {
    return buffer_norm(buffer, channels, frames, start) /
           std::sqrt(static_cast<double>(frames) * static_cast<double>(channels));
}

// Any NaN/Inf makes every downstream number meaningless.
bool has_non_finite(const pulp::audio::Buffer<float>& buffer,
                    std::size_t channels, std::int64_t frames) {
    for (std::size_t ch = 0; ch < channels; ++ch) {
        const auto samples = buffer.channel(ch);
        for (std::int64_t n = 0; n < frames; ++n)
            if (!std::isfinite(samples[static_cast<std::size_t>(n)])) return true;
    }
    return false;
}

LatencyEvidence not_measurable(LatencyPolicy policy, std::string reason,
                               std::optional<int> reported) {
    LatencyEvidence e;
    e.policy = policy;
    e.reported_samples = reported;
    e.measurement_status = LatencyMeasurementStatus::not_measurable;
    e.contract_outcome = LatencyContractOutcome::inconclusive;
    e.reason = std::move(reason);
    return e;
}

// Compare a measured delay against the report and settle the verdict. Shared by
// both policies so `match` can never mean two different things.
void settle_verdict(LatencyEvidence& e, std::int64_t measured,
                    std::optional<int> reported, std::int64_t tolerance) {
    e.measured_samples = measured;
    e.reported_samples = reported;
    e.tolerance_samples = tolerance;

    if (!reported.has_value()) {
        e.measurement_status = LatencyMeasurementStatus::not_measurable;
        e.contract_outcome = LatencyContractOutcome::inconclusive;
        e.reason = "the delay was measured but there is no latency report to "
                   "check it against";
        return;
    }
    if (*reported < 0) {
        e.measurement_status = LatencyMeasurementStatus::not_measurable;
        e.contract_outcome = LatencyContractOutcome::inconclusive;
        e.reason = "latency report is negative (" + std::to_string(*reported) +
                   "), which is not a valid delay";
        return;
    }

    const std::int64_t delta = measured - static_cast<std::int64_t>(*reported);
    e.delta_samples = delta;
    if (std::llabs(static_cast<long long>(delta)) <= tolerance) {
        e.measurement_status = LatencyMeasurementStatus::match;
        e.contract_outcome = LatencyContractOutcome::satisfied;
        return;
    }
    e.measurement_status = LatencyMeasurementStatus::mismatch;
    e.contract_outcome = LatencyContractOutcome::violated;
    std::ostringstream why;
    why << "reported " << *reported << " samples of latency but the audio is "
        << "delayed by " << measured << " (delta " << (delta > 0 ? "+" : "")
        << delta << ", tolerance " << tolerance << ")";
    e.reason = why.str();
}

} // namespace

LatencyEvidence measure_delayed_passthrough(const pulp::audio::Buffer<float>& input,
                                            const pulp::audio::Buffer<float>& output,
                                            std::optional<int> reported_samples,
                                            const DelayedNullOptions& options) {
    constexpr auto kPolicy = LatencyPolicy::delayed_passthrough_null;
    if (options.require_full_capture && !same_shape(input, output))
        return not_measurable(kPolicy, "a full capture requires matching frame and channel counts",
                              reported_samples);
    const auto shape = common_shape(input, output);

    if (shape.channels == 0 || shape.frames <= 0)
        return not_measurable(kPolicy, "input or output buffer is empty",
                              reported_samples);

    if (has_non_finite(input, shape.channels, shape.frames))
        return not_measurable(kPolicy, "input contains NaN or Inf. Use finite samples.",
                              reported_samples);
    if (has_non_finite(output, shape.channels, shape.frames))
        return not_measurable(kPolicy,
                              "output contains NaN or Inf; no delay can be "
                              "measured from it",
                              reported_samples);

    // The search window must be IDENTICAL for every candidate delay, or a large
    // delay would be scored over fewer (or easier) samples than a small one and
    // the comparison would be biased. Start every candidate's window at
    // max_delay so all of them read `input[n - D]` from valid frames.
    const std::int64_t max_delay =
        std::min(options.max_delay_samples, shape.frames - 1);
    if (max_delay < 0)
        return not_measurable(kPolicy, "render is too short to measure a delay",
                              reported_samples);

    const std::int64_t window_start = max_delay;
    const std::int64_t window_frames = shape.frames - window_start;
    constexpr std::int64_t kMinWindowFrames = 64;
    if (window_frames < kMinWindowFrames) {
        std::ostringstream why;
        why << "render is too short for the delay search: " << window_frames
            << " frames remain after reserving " << max_delay
            << " for the search window (need at least " << kMinWindowFrames
            << "). Render longer, or lower max_delay_samples.";
        return not_measurable(kPolicy, why.str(), reported_samples);
    }

    const double input_rms = buffer_rms(input, shape.channels, shape.frames);
    if (to_dbfs(input_rms) <= -90.0)
        return not_measurable(kPolicy,
                              "input stimulus is silent; a silent input cannot "
                              "reveal a delay",
                              reported_samples);

    // A transient outside the scoring interval can make a silent window
    // null perfectly at one delay. No output in the interval means no proof.
    if (to_dbfs(buffer_rms(output, shape.channels, window_frames, window_start)) <= -90.0)
        return not_measurable(kPolicy,
                              "the output comparison window is silent. Use broadband "
                              "noise, a shorter search or the marker policy.",
                              reported_samples);

    // Compare unscaled errors over the same interval for every candidate.
    const auto residual_norm_at = [&](std::int64_t delay, std::int64_t start) {
        double acc = 0.0;
        for (std::size_t ch = 0; ch < shape.channels; ++ch) {
            const auto in_ch = input.channel(ch);
            const auto out_ch = output.channel(ch);
            // A complete capture starts from rest. Only the final verification
            // reaches the D samples before the delayed input starts.
            for (std::int64_t n = start; n < delay; ++n) {
                const double value = out_ch[static_cast<std::size_t>(n)];
                acc += value * value;
            }
            for (std::int64_t n = std::max(start, delay); n < shape.frames; ++n) {
                const double d =
                    static_cast<double>(out_ch[static_cast<std::size_t>(n)]) -
                    static_cast<double>(in_ch[static_cast<std::size_t>(n - delay)]);
                acc += d * d;
            }
        }
        return std::sqrt(acc);
    };

    std::int64_t best_delay = 0;
    double best = std::numeric_limits<double>::infinity();
    std::vector<double> residuals(static_cast<std::size_t>(max_delay) + 1);
    for (std::int64_t d = 0; d <= max_delay; ++d) {
        const double error = residual_norm_at(d, window_start);
        residuals[static_cast<std::size_t>(d)] = error;
        if (error < best) {
            best = error;
            best_delay = d;
        }
    }

    // A loud tail beyond the capture cannot mask a bad match. Scale every
    // candidate by the same input segment aligned to the winning delay.
    const double reference =
        buffer_norm(input, shape.channels, window_frames, window_start - best_delay);
    if (!(reference > 0.0))
        return not_measurable(kPolicy, "no input energy aligned with the comparison window",
                              reported_samples);
    const double best_db = to_dbfs(best / reference);

    // Is the output a delayed copy of the input AT ALL? If the best delay still
    // leaves a large residual, this processor is not passing audio through and
    // the policy does not apply. Say so rather than reporting the least-bad
    // delay as if it were the answer.
    if (best_db > options.null_floor_db) {
        std::ostringstream why;
        why << "output is not a delayed copy of the input (best residual "
            << best_db << " dB at delay " << best_delay << ", needs <= "
            << options.null_floor_db
            << " dB). The delayed-null policy requires the processor to be in a "
               "declared identity / bypass / fully-dry mode.";
        auto e = not_measurable(kPolicy, why.str(), reported_samples);
        e.null_depth_db = best_db;
        return e;
    }

    // Could a DIFFERENT delay explain the output just as well? A periodic
    // stimulus (a pure sine nulls just as cleanly one period late) makes the
    // delay genuinely unknowable, and a confident wrong answer here is worse
    // than no answer. Include adjacent delays. Even a one-sample tie
    // can make the search certify the wrong integer report.
    double competitor_db = std::numeric_limits<double>::infinity();
    std::int64_t competitor_delay = -1;
    for (std::int64_t d = 0; d <= max_delay; ++d) {
        if (d == best_delay)
            continue;
        const double db = to_dbfs(residuals[static_cast<std::size_t>(d)] / reference);
        if (db < competitor_db) {
            competitor_db = db;
            competitor_delay = d;
        }
    }
    if (competitor_delay >= 0 &&
        competitor_db - best_db < options.ambiguity_margin_db) {
        std::ostringstream why;
        why << "delay is ambiguous: " << best_delay << " nulls to " << best_db << " dB but "
            << competitor_delay << " nulls to " << competitor_db << " dB, within the "
            << options.ambiguity_margin_db
            << " dB margin. Use broadband noise throughout the comparison window.";
        auto e = not_measurable(kPolicy, why.str(), reported_samples);
        e.null_depth_db = best_db;
        e.ambiguity_margin_db = competitor_db - best_db;
        return e;
    }

    LatencyEvidence e;
    e.policy = kPolicy;
    e.null_depth_db = best_db;
    // This margin describes the common window even if startup fails the
    // independent whole-capture check.
    if (competitor_delay >= 0)
        e.ambiguity_margin_db = competitor_db - best_db;
    // An independent capture can hide a shifted attack before the scoring
    // window. A controlled passband probe can legitimately need filter settling.
    if (options.require_full_capture) {
        const double full_db =
            to_dbfs(residual_norm_at(best_delay, 0) /
                    buffer_norm(input, shape.channels, shape.frames - best_delay));
        if (full_db > options.null_floor_db) {
            auto failure = not_measurable(kPolicy,
                                          "the winning delay does not explain the full "
                                          "capture. Check the leading audio.",
                                          reported_samples);
            failure.null_depth_db = full_db;
            failure.ambiguity_margin_db = e.ambiguity_margin_db;
            return failure;
        }
        e.null_depth_db = std::max(best_db, full_db);
    }
    settle_verdict(e, best_delay, reported_samples, options.tolerance_samples);
    return e;
}

LatencyEvidence measure_marker_offset(const pulp::audio::Buffer<float>& input,
                                      const pulp::audio::Buffer<float>& output,
                                      std::optional<int> reported_samples,
                                      const MarkerOffsetOptions& options) {
    constexpr auto kPolicy = LatencyPolicy::marker_offset;
    if (options.require_unique_output_onset && !same_shape(input, output))
        return not_measurable(kPolicy, "a unique marker requires matching frame and channel counts",
                              reported_samples);
    const auto shape = common_shape(input, output);

    if (shape.channels == 0 || shape.frames <= 0)
        return not_measurable(kPolicy, "input or output buffer is empty",
                              reported_samples);

    if (has_non_finite(input, shape.channels, shape.frames))
        return not_measurable(kPolicy, "input contains NaN or Inf. Use finite samples.",
                              reported_samples);
    if (has_non_finite(output, shape.channels, shape.frames))
        return not_measurable(kPolicy,
                              "output contains NaN or Inf; no onset can be "
                              "located in it",
                              reported_samples);

    const float threshold = static_cast<float>(options.onset_threshold);

    // Peak across channels at frame n — the marker may live on any channel.
    const auto peak_at = [&](const pulp::audio::Buffer<float>& buffer,
                             std::int64_t n) {
        float peak = 0.0f;
        for (std::size_t ch = 0; ch < shape.channels; ++ch)
            peak = std::max(peak, std::fabs(
                buffer.channel(ch)[static_cast<std::size_t>(n)]));
        return peak;
    };

    // Count rising edges through the threshold. Exactly one is required: a
    // second marker makes "which onset is the response?" unanswerable.
    std::int64_t input_onsets = 0;
    std::int64_t first_input_onset = -1;
    bool above = false;
    for (std::int64_t n = 0; n < shape.frames; ++n) {
        const bool now_above = peak_at(input, n) >= threshold;
        if (now_above && !above) {
            ++input_onsets;
            if (first_input_onset < 0) first_input_onset = n;
        }
        above = now_above;
    }

    if (input_onsets == 0)
        return not_measurable(kPolicy,
                              "no marker found in the input above the onset "
                              "threshold",
                              reported_samples);
    if (input_onsets > 1) {
        std::ostringstream why;
        why << "input marker is not unique: " << input_onsets
            << " onsets cross the threshold, so the output onset cannot be "
               "attributed to one of them. Use a single-marker stimulus.";
        return not_measurable(kPolicy, why.str(), reported_samples);
    }

    // The author DECLARED where the marker is. If the stimulus disagrees, the
    // scenario is misconfigured and every number downstream would be wrong.
    if (first_input_onset != options.input_marker_frame) {
        std::ostringstream why;
        why << "declared input_marker_frame is " << options.input_marker_frame
            << " but the input's only onset is at frame " << first_input_onset
            << "; the scenario and the stimulus disagree";
        return not_measurable(kPolicy, why.str(), reported_samples);
    }

    // A click followed by the real response can agree with a false report.
    // A saved pair has no independent way to identify which onset was intended.
    std::int64_t output_onset = -1;
    above = false;
    for (std::int64_t n = 0; n < shape.frames; ++n) {
        const bool now_above = peak_at(output, n) >= threshold;
        if (now_above && !above) {
            if (output_onset >= 0)
                return not_measurable(kPolicy,
                                      "output onset is not unique. Use a single response or "
                                      "a unity-gain noise capture with delayed-null.",
                                      reported_samples);
            output_onset = n;
            if (!options.require_unique_output_onset)
                break;
        }
        above = now_above;
    }
    if (output_onset < 0)
        return not_measurable(kPolicy,
                              "output has no onset above the threshold — the "
                              "processor may be silent, or it suppressed the "
                              "marker (a nonlinear or gating processor cannot "
                              "be measured this way)",
                              reported_samples);

    const std::int64_t measured = output_onset - options.input_marker_frame -
                                  options.intrinsic_response_offset;
    if (measured < 0) {
        std::ostringstream why;
        why << "measured a negative delay (" << measured
            << "): the output onset at frame " << output_onset
            << " arrives before the declared marker at "
            << options.input_marker_frame << " plus intrinsic offset "
            << options.intrinsic_response_offset
            << ". A causal processor cannot do this — check "
               "intrinsic_response_offset.";
        return not_measurable(kPolicy, why.str(), reported_samples);
    }

    LatencyEvidence e;
    e.policy = kPolicy;
    settle_verdict(e, measured, reported_samples, options.tolerance_samples);
    return e;
}

LatencyEvidence& apply_report_observation(LatencyEvidence& evidence) {
    if (evidence.report_observation != LatencyReportObservation::changed)
        return evidence;

    // The report moved mid-render, so there is no single "the" latency to prove.
    // This holds even when the value returns to where it started and even when
    // the measurement happened to agree: a fixed-latency proof cannot stand over
    // a moving report.
    evidence.contract_outcome = LatencyContractOutcome::inconclusive;
    std::ostringstream why;
    why << "the latency report changed during the render";
    if (evidence.reported_samples && evidence.final_reported_samples)
        why << " (" << *evidence.reported_samples << " -> "
            << *evidence.final_reported_samples << ")";
    why << ", so a fixed-latency proof does not apply. Verifying an intentional "
           "latency change is a separate contract.";
    if (!evidence.reason.empty()) why << " Prior finding: " << evidence.reason;
    evidence.reason = why.str();
    return evidence;
}

LatencyEvidence& apply_expected_samples(LatencyEvidence& evidence, int expected,
                                        std::int64_t tolerance_samples) {
    evidence.expected_samples = expected;

    // Only meaningful once the report itself is trustworthy. If the audio and
    // the report already disagree (or could not be compared), that finding is
    // the more fundamental one — do not overwrite it with a value complaint.
    if (evidence.contract_outcome != LatencyContractOutcome::satisfied)
        return evidence;

    // Compare against the REPORTED value, not the measured one: at this point
    // they agree within tolerance, and the report is what the host acts on.
    if (!evidence.reported_samples.has_value()) return evidence;

    const std::int64_t drift = static_cast<std::int64_t>(*evidence.reported_samples) -
                               static_cast<std::int64_t>(expected);
    if (std::llabs(static_cast<long long>(drift)) <= tolerance_samples)
        return evidence;

    evidence.contract_outcome = LatencyContractOutcome::violated;
    std::ostringstream why;
    why << "latency is self-consistent at " << *evidence.reported_samples
        << " samples, but the expected value is " << expected << " (drift "
        << (drift > 0 ? "+" : "") << drift
        << "). The processor and the host agree with each other — the delay "
           "itself changed.";
    evidence.reason = why.str();
    return evidence;
}

// ── Serialization ───────────────────────────────────────────────────────────

const char* to_string(LatencyReportStatus status) {
    switch (status) {
        case LatencyReportStatus::available:    return "available";
        case LatencyReportStatus::unsupported:  return "unsupported";
        case LatencyReportStatus::query_failed: return "query_failed";
        case LatencyReportStatus::invalid:      return "invalid";
    }
    return "unsupported";
}

const char* to_string(LatencyReportObservation observation) {
    switch (observation) {
        case LatencyReportObservation::stable:       return "stable";
        case LatencyReportObservation::changed:      return "changed";
        case LatencyReportObservation::unobservable: return "unobservable";
    }
    return "unobservable";
}

const char* to_string(LatencyObservationMode mode) {
    switch (mode) {
        case LatencyObservationMode::processor_flag_and_poll:
            return "processor_flag_and_poll";
        case LatencyObservationMode::per_block_poll: return "per_block_poll";
        case LatencyObservationMode::none:           return "none";
    }
    return "none";
}

const char* to_string(LatencyPolicy policy) {
    switch (policy) {
        case LatencyPolicy::none: return "none";
        case LatencyPolicy::delayed_passthrough_null:
            return "delayed_passthrough_null";
        case LatencyPolicy::marker_offset: return "marker_offset";
    }
    return "none";
}

const char* to_string(LatencyMeasurementStatus status) {
    switch (status) {
        case LatencyMeasurementStatus::match:          return "match";
        case LatencyMeasurementStatus::mismatch:       return "mismatch";
        case LatencyMeasurementStatus::not_measurable: return "not_measurable";
        case LatencyMeasurementStatus::not_requested:  return "not_requested";
    }
    return "not_requested";
}

const char* to_string(LatencyContractOutcome outcome) {
    switch (outcome) {
        case LatencyContractOutcome::satisfied:     return "satisfied";
        case LatencyContractOutcome::violated:      return "violated";
        case LatencyContractOutcome::inconclusive:  return "inconclusive";
        case LatencyContractOutcome::not_requested: return "not_requested";
    }
    return "not_requested";
}

std::string latency_evidence_to_json(const LatencyEvidence& evidence) {
    auto root = choc::value::createObject("LatencyEvidence");
    root.setMember("schema_version", kLatencyEvidenceSchemaVersion);

    root.setMember("report_status", to_string(evidence.report_status));
    if (evidence.reported_samples)
        root.setMember("reported_samples",
                       static_cast<std::int64_t>(*evidence.reported_samples));
    if (evidence.final_reported_samples)
        root.setMember("final_reported_samples",
                       static_cast<std::int64_t>(*evidence.final_reported_samples));
    root.setMember("report_observation", to_string(evidence.report_observation));
    root.setMember("observation_mode", to_string(evidence.observation_mode));

    root.setMember("policy", to_string(evidence.policy));
    root.setMember("measurement_status", to_string(evidence.measurement_status));
    if (evidence.measured_samples)
        root.setMember("measured_samples", *evidence.measured_samples);
    if (evidence.delta_samples)
        root.setMember("delta_samples", *evidence.delta_samples);
    root.setMember("tolerance_samples", evidence.tolerance_samples);
    if (evidence.null_depth_db)
        root.setMember("null_depth_db", *evidence.null_depth_db);
    if (evidence.ambiguity_margin_db)
        root.setMember("ambiguity_margin_db", *evidence.ambiguity_margin_db);
    if (evidence.expected_samples)
        root.setMember("expected_samples",
                       static_cast<std::int64_t>(*evidence.expected_samples));

    root.setMember("contract_outcome", to_string(evidence.contract_outcome));
    root.setMember("gates_failure", evidence.gates_failure());
    root.setMember("reason", evidence.reason);

    return choc::json::toString(root, /*multiLine=*/true);
}

std::string latency_evidence_summary(const LatencyEvidence& evidence) {
    std::ostringstream s;
    s << "latency: ";

    if (evidence.reported_samples)
        s << "reported " << *evidence.reported_samples;
    else
        s << "reported " << to_string(evidence.report_status);

    if (evidence.measured_samples) {
        s << ", measured " << *evidence.measured_samples;
        if (evidence.delta_samples)
            s << " (delta " << (*evidence.delta_samples > 0 ? "+" : "")
              << *evidence.delta_samples << ")";
    }

    if (evidence.null_depth_db) {
        s << " [null " << std::fixed << std::setprecision(1)
          << *evidence.null_depth_db << " dB";
        if (evidence.ambiguity_margin_db)
            s << ", margin " << *evidence.ambiguity_margin_db << " dB";
        s << "]";
    }

    s << " — " << to_string(evidence.contract_outcome);
    if (!evidence.reason.empty()) s << ": " << evidence.reason;
    return s.str();
}

} // namespace pulp::test::audio
