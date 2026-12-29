// cmd_audio_validate.cpp — `pulp audio validate <verb>` implementation.
// See cmd_audio_validate.hpp for the verb surface and the hard constraint that
// the existing `pulp audio` verbs are untouched.

#include "cmd_audio_validate.hpp"
#include "audio_loudness.hpp"
#include "cli_fs_util.hpp"

#include <pulp/audio/analysis/audio_artifacts.hpp>
#include <pulp/audio/analysis/audio_assertions.hpp>
#include <pulp/audio/analysis/audio_doctor_artifacts.hpp>
#include <pulp/audio/analysis/audio_metrics.hpp>
#include <pulp/audio/analysis/audio_spectrum.hpp>
#include <pulp/audio/audio_file.hpp>
#include <pulp/audio/audio_file_layout.hpp>
#include <pulp/audio/format_registry.hpp>
#include <pulp/audio/buffer.hpp>

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace audio = pulp::test::audio;

// Exit code for "the analyzer refused to measure this input" — silence at the
// requested fundamental, a fundamental past Nyquist, a capture shorter than
// the analysis window. Distinct from 1 (error, or a check that ran and
// FAILED) so a script can tell "your audio is bad" from "I could not measure
// your audio" — the same could-not-measure convention `audio compare` uses.
constexpr int kExitCannotMeasure = 2;

void print_validate_usage() {
    std::cout << "pulp audio validate — offline analysis of captured audio\n\n";
    std::cout << "Usage:\n";
    std::cout << "  pulp audio validate summarize <file.wav> [--json] [--absolute-paths]\n";
    std::cout << "  pulp audio validate doctor <file.wav> [--thd] "
                 "[--response f1,f2,...] [--fundamental <hz>] [--channel <n>]\n";
    std::cout
        << "  pulp audio validate doctor <wet.wav> --reference <dry.wav> --phase Hz[,Hz...]\n"
           "      [--channel 0] [--group-delay-expect samples [--group-delay-tolerance 0.01]] "
           "[--json]\n"
           "  Example: pulp audio validate doctor wet.wav --reference dry.wav --phase 750,6000"
           " --group-delay-expect 7 --json\n"
           "  Use matched rate, channels and length (2..524288 frames), the same source and\n"
           "  a complete response. An impulse works well. Channel is zero-based. Pass 1..128\n"
           "  frequencies from DC through Nyquist. Rectangular FFT, padded to a power of two\n"
           "  at least twice the length. Each checkpoint reports its nearest bin, unwrapped\n"
           "  output/input phase (rad) and group delay (positive for lag, samples and seconds).\n"
           "  Keep absolute delay below half the FFT size. Weak bins, including those more than\n"
           "  60 dB below peak transfer, can break the phase unwrap from DC. Check availability\n"
           "  per reading, even on exit 2. Delay can remain usable above a gap.\n";
    std::cout << "  pulp audio validate doctor <file.wav> --loudness [--json] "
                 "[--integrated-lufs-min <lufs>] [--integrated-lufs-max <lufs>] "
                 "[--lra-max <lu>] [--true-peak-max <dbtp>]\n";
    std::cout << "      Example: pulp audio validate doctor capture.wav --loudness --json "
                 "--integrated-lufs-max -14\n"
                 "      Reports integrated LUFS, LRA in LU, sample peak in dBFS and true peak in dBTP.\n"
                 "      Integrated LUFS needs at least 0.4 s and four rounded 100 ms hops of real audio.\n"
                 "      LRA needs at least 3.0 s and thirty rounded hops. A final partial hop may be zero-padded,\n"
                 "      but padding never grants eligibility. Read availability and the reason for each reading.\n"
                 "      Default channel order is L/R/C/LFE/Ls/Rs/Lrs/Rrs; LFE is excluded from loudness.\n"
                 "      A measured limit failure exits 1. An unavailable or short reading exits 2 with a remedy.\n";
    std::cout << "  pulp audio validate compare <a.wav> <b.wav> "
                 "[--mode null|spectral] [--tolerance <dbfs>]\n";
    std::cout << "  pulp audio validate assert <dir-or-assertions.json>\n";
    std::cout << "\nExit codes: 0 = success / pass; 1 = error or a check that "
                 "ran and failed;\n"
                 "  2 = could not measure (the message on stderr names the "
                 "input problem)\n";
}

// Owning decoded audio plus a stable channel-pointer array, so we can hand a
// BufferView<const float> to the analyzers. Returns nullopt with a written
// error message on any decode failure (missing file, unsupported format,
// empty buffer) — never crashes.
struct DecodedAudio {
    pulp::audio::AudioFileData data;
    std::vector<const float*> ptrs;
    double sample_rate = 0.0;

    pulp::audio::BufferView<const float> view() const {
        return pulp::audio::BufferView<const float>(
            ptrs.data(), ptrs.size(),
            data.channels.empty() ? 0 : data.channels[0].size());
    }
};

std::optional<DecodedAudio> decode(const std::string& path, std::string* error = nullptr) {
    const auto refuse = [&](const std::string& message) {
        if (error != nullptr)
            *error = message;
        std::cerr << "Error: " << message << "\n";
    };
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        refuse("audio file not found: " + path);
        return std::nullopt;
    }
    // Preflight the header before any decoder touches the file. A header
    // that holds more than the in-memory decoder admits is a limit, not
    // corruption, and the whole-file read would allocate all of it. The
    // bounded layout read costs a
    // few hundred bytes and names the ceiling the caller would have hit, so
    // the caller can reach for `pulp audio inspect` instead of debugging the
    // file. The ceilings are the format registry's DecodeLimits, which the
    // registry readers enforce, not the smaller in-memory WavDecodeLimits
    // that `pulp audio inspect` reports.
    pulp::audio::LayoutInspectOptions layout_options;
    layout_options.decode_limits = pulp::audio::as_wav_decode_limits(pulp::audio::DecodeLimits{});
    const auto layout = pulp::audio::inspect_audio_file_layout(fs::path(path), layout_options);
    if (layout.decode && layout.decode->truncated) {
        refuse("audio file is truncated: " + path + " declares more frames than are present; "
               "loudness validation requires the complete WAV");
        return std::nullopt;
    }
    if (layout.decode_limits && layout.decode_limits->exceeds() && layout.stream) {
        refuse("audio file exceeds the in-memory decode limit: " + path + " holds "
               + std::to_string(layout.stream->frames) + " frames x "
               + std::to_string(layout.stream->channels) + " channels; "
               + layout.decode_limits->describe()
               + ". `pulp audio inspect` reports the header without decoding.");
        return std::nullopt;
    }
    auto file = pulp::audio::read_audio_file(path);
    if (!file) {
        // The layout read already ran the decoder's own acceptance check, so
        // when it names why the file cannot decode, say that instead of a
        // generic guess.
        if (layout.decode && !layout.decode->decodable && !layout.decode->reason.empty()) {
            refuse("audio file cannot be decoded: " + path + ": " + layout.decode->reason
                   + ". `pulp audio inspect` reports the header without decoding.");
            return std::nullopt;
        }
        refuse("could not decode audio file (unsupported format or corrupt): " + path);
        return std::nullopt;
    }
    if (file->empty()) {
        refuse("audio file decoded to an empty buffer: " + path);
        return std::nullopt;
    }
    DecodedAudio out;
    out.data = std::move(*file);
    out.sample_rate = static_cast<double>(out.data.sample_rate);
    out.ptrs.reserve(out.data.channels.size());
    for (const auto& ch : out.data.channels)
        out.ptrs.push_back(ch.data());
    return out;
}

// ── summarize ──────────────────────────────────────────────────────────────

int run_summarize(const std::vector<std::string>& args) {
    std::string file;
    bool json_output = false;
    bool absolute_paths = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--json") json_output = true;
        else if (args[i] == "--absolute-paths")
            absolute_paths = true;
        else if (file.empty() && !args[i].empty() && args[i][0] != '-')
            file = args[i];
        else {
            std::cerr << "Unknown option: " << args[i] << "\n";
            return 1;
        }
    }
    if (file.empty()) {
        std::cerr << "Error: summarize requires a WAV file.\n";
        return 1;
    }

    auto decoded = decode(file);
    if (!decoded) return 1;

    const auto view = decoded->view();
    const auto metrics = audio::analyze(view, decoded->sample_rate);
    // Dominant-pitch estimate from channel 0 (zero-crossing estimator).
    const auto freq =
        audio::estimate_frequency(view.channel(0), decoded->sample_rate);

    if (json_output) {
        // The document names its input by basename unless asked otherwise, so
        // a report attached to a shared artifact does not carry a local path.
        const auto name = pulp::cli::fsutil::display_input_name(file, absolute_paths);
        std::cout << audio::metrics_to_json(metrics, name) << "\n";
        return 0;
    }

    std::cout << "Signal summary: " << file << "\n";
    std::cout << audio::summarize(metrics, freq) << "\n";
    return 0;
}

// ── doctor ───────────────────────────────────────────────────────────────

bool parse_double(const std::string& s, double& out) {
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end != s.c_str() + s.size()) return false;
    out = v;
    return true;
}

// Loudness limits are a new numeric surface. Keep the legacy parser above
// unchanged for the older doctor verbs, but reject empty tokens and ERANGE
// underflow here instead of silently turning them into zero.
bool parse_strict_finite_double(const std::string& s, double& out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(s.c_str(), &end);
    if (end != s.c_str() + s.size() || errno == ERANGE || !std::isfinite(value))
        return false;
    out = value;
    return true;
}

choc::value::Value reading_status(bool available, const std::string& reason) {
    auto status = choc::value::createObject("ReadingStatus");
    status.setMember("available", available);
    status.setMember("reason", available ? std::string{} : reason);
    return status;
}

// A failed assertion still has evidence. A refusal can carry partial readings.
int finish_measurement(choc::value::Value& root, int code, const std::string& reason,
                       bool json_output) {
    root.setMember("exit_code", code);
    root.setMember("available", code != kExitCannotMeasure);
    root.setMember("reason", reason);
    if (json_output)
        std::cout << choc::json::toString(root, false) << "\n";
    if (!reason.empty())
        std::cerr << (code == kExitCannotMeasure ? "Cannot measure: " : "FAIL: ") << reason << "\n";
    return code;
}

int run_phase(const std::vector<std::string>& args) {
    const bool json = std::find(args.begin(), args.end(), "--json") != args.end();
    auto result = choc::value::createObject("AudioDoctorPhaseCurve");
    result.setMember("schema_version", audio::kDoctorCurveSchemaVersion);
    result.setMember("analyzer", "group_delay");
    const auto refuse = [&](const std::string& why) {
        return finish_measurement(result, kExitCannotMeasure, why, json);
    };
    std::string file, reference;
    std::vector<double> frequencies;
    int channel = 0;
    std::optional<double> expected, tolerance;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& flag = args[i];
        if (!flag.empty() && flag.front() != '-' && file.empty()) {
            file = flag;
            continue;
        }
        if (!seen.insert(flag).second)
            return refuse("Duplicate option: " + flag);
        if (flag == "--json")
            continue;
        if (i + 1 == args.size())
            return refuse("Unknown or incomplete phase option: " + flag);
        const auto& value = args[++i];
        if (flag == "--reference") {
            reference = value;
        } else if (flag == "--phase") {
            if (value.empty() || value.back() == ',')
                return refuse("Pass --phase Hz[,Hz...]");
            std::istringstream list(value);
            for (std::string token; std::getline(list, token, ',');) {
                double hz = 0;
                if (token.empty() || !parse_double(token, hz) || !std::isfinite(hz) || hz < 0)
                    return refuse("Pass finite nonnegative frequencies in Hz to --phase");
                if (frequencies.size() >= 128)
                    return refuse("Pass at most 128 phase checkpoints");
                frequencies.push_back(hz);
            }
        } else if (flag == "--channel") {
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, channel);
            if (parsed.ec != std::errc{} || parsed.ptr != end || channel < 0)
                return refuse("--channel must be a nonnegative integer");
        } else if (flag == "--group-delay-expect" || flag == "--group-delay-tolerance") {
            double samples = 0;
            if (value.empty() || !parse_double(value, samples) || !std::isfinite(samples))
                return refuse(flag + " needs a finite number of samples");
            (flag == "--group-delay-expect" ? expected : tolerance) = samples;
        } else {
            return refuse("Unexpected phase argument: " + flag + ". See doctor --help");
        }
    }
    if (file.empty() || reference.empty() || frequencies.empty())
        return refuse("Pass the output file, --reference dry.wav and --phase Hz[,Hz...]");
    if (tolerance && (*tolerance < 0 || !expected))
        return refuse("Use a nonnegative --group-delay-tolerance with --group-delay-expect");

    auto dry = decode(reference);
    if (!dry)
        return refuse("Cannot decode --reference. Check the dry file with audio inspect");
    auto wet = decode(file);
    if (!wet)
        return refuse("Cannot decode the output. Check it with audio inspect");
    const auto frames = wet->view().num_samples();
    const auto rate = wet->sample_rate;
    if (rate <= 0 || rate != dry->sample_rate || frames != dry->view().num_samples() ||
        wet->ptrs.size() != dry->ptrs.size())
        return refuse("Match the reference and output sample rates, channels and frame counts");
    if (static_cast<std::size_t>(channel) >= wet->ptrs.size())
        return refuse("Choose a zero-based --channel present in both files");
    if (*std::max_element(frequencies.begin(), frequencies.end()) > rate / 2)
        return refuse("Choose --phase frequencies at or below Nyquist (sample rate / 2)");
    if (frames < 2 || frames > 524288)
        return refuse("Use matched captures of 2 to 524288 frames including the complete response");

    // Padding to twice the capture lets even a delay to its final sample
    // satisfy the unwrap bound |delay| < N/2. Never discard a non-power-of-two tail.
    const auto n = std::bit_ceil(2 * frames);
    for (auto* capture : {&*dry, &*wet}) {
        auto& samples = capture->data.channels[channel];
        if (std::any_of(samples.begin(), samples.end(), [](float s) { return !std::isfinite(s); }))
            return refuse("Use finite samples in both captures");
        samples.resize(n);
        capture->ptrs[channel] = samples.data();
    }
    const auto selected = [&](const DecodedAudio& capture) {
        return pulp::audio::BufferView<const float>(&capture.ptrs[channel], 1, n);
    };
    audio::GroupDelayOptions options;
    options.fft_length = static_cast<int>(n);
    audio::PhaseCurve curve;
    try {
        curve =
            audio::measure_group_delay(selected(*dry), selected(*wet), rate, frequencies, options);
    } catch (const std::invalid_argument& ex) {
        return refuse(ex.what());
    }
    curve.stimulus = "reference";
    // The CLI returns requested points only. Keep the existing Doctor fields
    // without sending every FFT bin through an agent's context.
    curve.full.clear();
    result = choc::json::parse(
        audio::phase_curve_to_json(curve, pulp::cli::fsutil::display_input_name(file, false)));
    result.setMember("reference", pulp::cli::fsutil::display_input_name(reference, false));
    result.setMember("channel", channel);
    result.setMember("input_frames", static_cast<std::int64_t>(frames));
    result.setMember("checkpoints_only", true);
    if (expected) {
        result.setMember("group_delay_expect", *expected);
        result.setMember("group_delay_tolerance", tolerance.value_or(0.01));
    }

    auto points = choc::value::createEmptyArray();
    bool unavailable = false, failed = false;
    for (std::uint32_t i = 0; i < curve.checkpoints.size(); ++i) {
        const auto& p = curve.checkpoints[i];
        auto point = choc::value::createObject("PhasePoint");
        result["checkpoints"][i].visitObjectMembers([&](std::string_view key, const auto& value) {
            if (p.defined || key != "magnitude_db_rel_peak")
                point.setMember(key, value);
        });
        point.setMember("measured_hz", std::round(p.hz / curve.bin_hz) * curve.bin_hz);
        auto status = choc::value::createObject("Availability");
        const std::string weak = "Insufficient reference, output or transfer energy at this bin";
        const auto local = reading_status(p.defined, weak);
        status.setMember("magnitude_db_rel_peak", local);
        status.setMember("group_delay_samples", local);
        status.setMember("group_delay_seconds", local);
        status.setMember("phase_rad",
                         reading_status(p.phase_defined,
                                        p.defined
                                            ? "An earlier spectral gap prevents unwrapping from DC"
                                            : weak));
        point.setMember("availability", status);
        unavailable |= !p.phase_defined;
        if (expected && p.defined) {
            const bool pass =
                std::abs(p.group_delay_samples - *expected) <= tolerance.value_or(0.01);
            point.setMember("passed", pass);
            failed |= !pass;
        }
        points.addArrayElement(point);
        if (!json) {
            std::cout << p.hz << " Hz: phase ";
            if (p.phase_defined)
                std::cout << p.phase_rad << " rad";
            else
                std::cout << "unavailable";
            std::cout << ", group delay ";
            if (p.defined)
                std::cout << p.group_delay_samples << " samples";
            else
                std::cout << "unavailable";
            std::cout << "\n";
        }
    }
    result.setMember("checkpoints", points);
    if (unavailable)
        return refuse("Use a broadband reference and check --json for gaps or weak bins");
    return finish_measurement(result, failed ? 1 : 0,
                              failed ? "Group delay outside the requested tolerance" : "", json);
}

struct LoudnessLimits {
    std::optional<double> integrated_min;
    std::optional<double> integrated_max;
    std::optional<double> lra_max;
    std::optional<double> true_peak_max;
};

int loudness_refusal(const std::string& file, const LoudnessLimits& limits,
                     const std::string& reason, bool json_output);

struct LoudnessLimitResult {
    choc::value::Value object;
    bool failed = false;
};

LoudnessLimitResult loudness_limits_json(const pulp::cli::audio::LoudnessMeasurement& measurement,
                                         const LoudnessLimits& limits) {
    auto object = choc::value::createObject("Limits");
    bool failed = false;
    auto add = [&](const char* name, const pulp::cli::audio::LoudnessReading& reading,
                   std::optional<double> limit, bool is_min) {
        if (!limit.has_value()) return;
        const bool passed = reading.available && reading.value.has_value() &&
                            (is_min ? *reading.value >= *limit : *reading.value <= *limit);
        if (reading.available && !passed) failed = true;
        auto entry = choc::value::createObject("LimitResult");
        entry.setMember("limit", *limit);
        entry.setMember("passed", passed);
        if (!reading.available)
            entry.setMember("reason", reading.reason);
        else if (!passed)
            entry.setMember("reason", "measured value is outside the requested limit");
        else
            entry.setMember("reason", "measured value satisfies the requested limit");
        object.setMember(name, entry);
    };
    add("integrated_lufs_min", measurement.integrated_lufs, limits.integrated_min, true);
    add("integrated_lufs_max", measurement.integrated_lufs, limits.integrated_max, false);
    add("lra_max", measurement.lra_lu, limits.lra_max, false);
    add("true_peak_max", measurement.true_peak_dbtp, limits.true_peak_max, false);
    return {std::move(object), failed};
}

std::string loudness_report_json(const std::string& file,
                                 const pulp::cli::audio::LoudnessMeasurement& measurement,
                                 const LoudnessLimits& limits, int exit_code,
                                 const std::string& reason) {
    auto root = choc::value::createObject("AudioLoudness");
    root.setMember("schema_version", audio::kDoctorCurveSchemaVersion);
    const auto display_name = pulp::cli::fsutil::display_input_name(file, false);
    root.setMember("file", display_name);
    root.setMember("scenario", display_name);
    root.setMember("analyzer", "loudness");
    const bool has_measurement = measurement.sample_rate > 0.0 || measurement.channels > 0 ||
                                 measurement.frames > 0;
    if (has_measurement) {
        root.setMember("sample_rate", measurement.sample_rate);
        root.setMember("channels", static_cast<std::int64_t>(measurement.channels));
        root.setMember("frames", static_cast<std::int64_t>(measurement.frames));
        root.setMember("duration_seconds", measurement.duration_seconds);
        root.setMember("padded_frames", static_cast<std::int64_t>(measurement.padded_frames));
    }
    root.setMember("padding_policy", measurement.padding_policy);
    root.setMember("methodology",
                   "BS.1770 gated integrated loudness and LRA via MultiChannelMeter; "
                   "8-phase 129-tap true peak; sample peak over real frames. "
                   "Default channel order is L/R/C/LFE/Ls/Rs/Lrs/Rrs for supported layouts, "
                   "with LFE excluded from BS.1770 loudness. "
                   "Only the final partial 100 ms loudness hop is zero-padded, and "
                   "padding never grants eligibility.");
    if (measurement.sample_peak_finite)
        root.setMember("sample_peak_dbfs", measurement.sample_peak_dbfs);
    if (measurement.integrated_lufs.value.has_value())
        root.setMember("integrated_lufs", *measurement.integrated_lufs.value);
    if (measurement.lra_lu.value.has_value())
        root.setMember("lra_lu", *measurement.lra_lu.value);
    if (measurement.true_peak_dbtp.value.has_value())
        root.setMember("true_peak_dbtp", *measurement.true_peak_dbtp.value);
    auto availability = choc::value::createObject("Availability");
    const auto safe_reason = [&](const std::string& value) {
        if (file.empty() || display_name == file)
            return value;
        std::string sanitized = value;
        std::size_t offset = 0;
        while ((offset = sanitized.find(file, offset)) != std::string::npos) {
            sanitized.replace(offset, file.size(), display_name);
            offset += display_name.size();
        }
        return sanitized;
    };
    availability.setMember("sample_peak_dbfs", reading_status(
        measurement.sample_peak_reading.available, safe_reason(measurement.sample_peak_reading.reason)));
    availability.setMember("integrated_lufs", reading_status(
        measurement.integrated_lufs.available, safe_reason(measurement.integrated_lufs.reason)));
    availability.setMember("lra_lu", reading_status(
        measurement.lra_lu.available, safe_reason(measurement.lra_lu.reason)));
    availability.setMember("true_peak_dbtp", reading_status(
        measurement.true_peak_dbtp.available, safe_reason(measurement.true_peak_dbtp.reason)));
    root.setMember("availability", availability);
    auto limits_json = loudness_limits_json(measurement, limits);
    root.setMember("limits", limits_json.object);
    root.setMember("available", exit_code != kExitCannotMeasure);
    root.setMember("exit_code", exit_code);
    root.setMember("reason", safe_reason(reason));
    return choc::json::toString(root, false);
}

int loudness_refusal(const std::string& file, const LoudnessLimits& limits,
                     const std::string& reason, bool json_output) {
    if (json_output) {
        pulp::cli::audio::LoudnessMeasurement refused;
        refused.padding_policy = "no padding was applied because measurement was refused";
        refused.sample_peak_reading.reason = reason;
        refused.integrated_lufs.reason = reason;
        refused.lra_lu.reason = reason;
        refused.true_peak_dbtp.reason = reason;
        std::cout << loudness_report_json(file, refused, limits, kExitCannotMeasure, reason)
                  << "\n";
    }
    if (!json_output)
        std::cerr << "Cannot measure: " << reason << "\n";
    return kExitCannotMeasure;
}

int run_loudness(const std::vector<std::string>& args) {
    std::string file;
    bool json_output = false;
    bool loudness_requested = false;
    LoudnessLimits limits;
    std::set<std::string> seen;
    auto has_json = std::find(args.begin(), args.end(), "--json") != args.end();
    json_output = has_json;
    auto refuse = [&](const std::string& reason) {
        return loudness_refusal(file, limits, reason, json_output);
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& arg = args[i];
        if (!seen.insert(arg).second)
            return refuse("duplicate option: " + arg);
        auto next = [&]() -> const std::string* {
            if (i + 1 >= args.size()) {
                return nullptr;
            }
            return &args[++i];
        };
        auto parse_limit = [&](std::optional<double>& target) -> bool {
            const auto* value = next();
            double parsed = 0.0;
            if (value == nullptr)
                return false;
            if (!parse_strict_finite_double(*value, parsed))
                return false;
            target = parsed;
            return true;
        };
        if (arg == "--loudness") {
            loudness_requested = true;
        } else if (arg == "--json") {
            json_output = true;
        } else if (arg == "--integrated-lufs-min") {
            if (!parse_limit(limits.integrated_min))
                return refuse("invalid --integrated-lufs-min value");
        } else if (arg == "--integrated-lufs-max") {
            if (!parse_limit(limits.integrated_max))
                return refuse("invalid --integrated-lufs-max value");
        } else if (arg == "--lra-max") {
            if (!parse_limit(limits.lra_max))
                return refuse("invalid --lra-max value");
        } else if (arg == "--true-peak-max") {
            if (!parse_limit(limits.true_peak_max))
                return refuse("invalid --true-peak-max value");
        } else if (file.empty() && !arg.empty() && arg[0] != '-') {
            file = arg;
        } else {
            return refuse("invalid or mixed loudness option: " + arg);
        }
    }
    if (!loudness_requested)
        return refuse("loudness limits require --loudness");
    if (file.empty()) {
        return refuse("doctor --loudness requires a WAV file");
    }
    if (limits.integrated_min && limits.integrated_max &&
        *limits.integrated_min > *limits.integrated_max) {
        return refuse("integrated LUFS minimum cannot exceed maximum");
    }

    std::string decode_error;
    const auto decoded = decode(file, &decode_error);
    if (!decoded) {
        return loudness_refusal(file, limits, decode_error, json_output);
    }

    const auto measurement = pulp::cli::audio::measure_loudness(decoded->data);
    const auto limits_result = loudness_limits_json(measurement, limits);
    const bool available = measurement.integrated_lufs.available &&
                           measurement.lra_lu.available &&
                           measurement.true_peak_dbtp.available;
    const int exit_code = available ? (limits_result.failed ? 1 : 0) : kExitCannotMeasure;
    std::string reason;
    if (!available) {
        for (const auto* reading : {&measurement.integrated_lufs,
                                    &measurement.lra_lu,
                                    &measurement.true_peak_dbtp}) {
            if (!reading->available && !reading->reason.empty()) {
                reason = reading->reason;
                break;
            }
        }
        if (reason.empty())
            reason = "one or more loudness readings are unavailable";
    } else if (limits_result.failed) {
        reason = "one or more requested loudness limits failed";
    }
    if (json_output) {
        std::cout << loudness_report_json(file, measurement, limits, exit_code, reason) << "\n";
    } else {
        std::cout << "Loudness: " << file << " (" << measurement.duration_seconds << " s)\n";
        if (measurement.integrated_lufs.value)
            std::cout << "  Integrated: " << *measurement.integrated_lufs.value << " LUFS\n";
        else
            std::cout << "  Integrated: unavailable — " << measurement.integrated_lufs.reason << "\n";
        if (measurement.lra_lu.value)
            std::cout << "  LRA: " << *measurement.lra_lu.value << " LU\n";
        else
            std::cout << "  LRA: unavailable — " << measurement.lra_lu.reason << "\n";
        if (measurement.true_peak_dbtp.value)
            std::cout << "  True peak: " << *measurement.true_peak_dbtp.value << " dBTP\n";
        else
            std::cout << "  True peak: unavailable — " << measurement.true_peak_dbtp.reason << "\n";
    }
    return exit_code;
}



int run_doctor(const std::vector<std::string>& args) {
    const auto loudness_option = [](const std::string& value) {
        return value == "--loudness" || value == "--integrated-lufs-min" ||
               value == "--integrated-lufs-max" || value == "--lra-max" ||
               value == "--true-peak-max";
    };
    if (std::any_of(args.begin(), args.end(), loudness_option))
        return run_loudness(args);
    if (std::find(args.begin(), args.end(), "--phase") != args.end())
        return run_phase(args);
    std::string file;
    bool do_thd = false;
    std::vector<double> response_hz;
    double fundamental = 0.0;
    int channel = 0;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        auto next = [&](const char* flag) -> const std::string* {
            if (i + 1 >= args.size()) {
                std::cerr << "Error: " << flag << " requires a value.\n";
                return nullptr;
            }
            return &args[++i];
        };
        if (a == "--thd") {
            do_thd = true;
        } else if (a == "--response") {
            auto* v = next("--response");
            if (!v) return 1;
            std::stringstream ss(*v);
            std::string tok;
            while (std::getline(ss, tok, ',')) {
                double hz = 0.0;
                if (!parse_double(tok, hz)) {
                    std::cerr << "Error: invalid --response frequency: " << tok
                              << "\n";
                    return 1;
                }
                response_hz.push_back(hz);
            }
        } else if (a == "--fundamental") {
            auto* v = next("--fundamental");
            if (!v) return 1;
            if (!parse_double(*v, fundamental)) {
                std::cerr << "Error: invalid --fundamental: " << *v << "\n";
                return 1;
            }
        } else if (a == "--channel") {
            auto* v = next("--channel");
            if (!v) return 1;
            double c = 0.0;
            if (!parse_double(*v, c) || c < 0) {
                std::cerr << "Error: invalid --channel: " << *v << "\n";
                return 1;
            }
            channel = static_cast<int>(c);
        } else if (file.empty() && !a.empty() && a[0] != '-') {
            file = a;
        } else {
            std::cerr << "Unknown option: " << a << "\n";
            return 1;
        }
    }

    if (file.empty()) {
        std::cerr << "Error: doctor requires a WAV file.\n";
        return 1;
    }
    if (!do_thd && response_hz.empty()) {
        // Default to THD if nothing requested, so a bare `doctor file.wav`
        // does something useful rather than nothing.
        do_thd = true;
    }

    auto decoded = decode(file);
    if (!decoded) return 1;
    const auto view = decoded->view();

    // FFT length: largest power of two that fits the available frames, capped
    // at 16384 (the analyzer default), so short captures still analyze.
    int fft_length = 16384;
    const auto frames = view.num_samples();
    while (fft_length > 64 && static_cast<std::size_t>(fft_length) > frames)
        fft_length /= 2;

    if (do_thd) {
        double f0 = fundamental;
        if (f0 <= 0.0) {
            // Estimate the fundamental from the signal when not supplied.
            const auto est = audio::estimate_frequency(
                view.channel(static_cast<std::size_t>(channel) <
                                     view.num_channels()
                                 ? channel
                                 : 0),
                decoded->sample_rate);
            f0 = est.hz;
        }
        if (f0 <= 0.0) {
            std::cerr << "Error: doctor --thd needs a fundamental frequency; "
                         "none supplied and none could be estimated. Pass "
                         "--fundamental <hz>.\n";
            return 1;
        }
        audio::ThdOptions opts;
        opts.fft_length = fft_length;
        opts.channel = channel;
        // The analyzer throws std::invalid_argument for inputs it would
        // otherwise misread as clean (silence, a fundamental at/past Nyquist,
        // a segment the capture cannot cover). Its message names the problem
        // and the fix — surface it verbatim and exit "could not measure".
        audio::ThdResult thd;
        try {
            thd = audio::measure_thd(view, f0, decoded->sample_rate, opts);
        } catch (const std::invalid_argument& e) {
            std::cerr << "Error: cannot measure: " << e.what() << "\n";
            return kExitCannotMeasure;
        }
        const auto path = audio::write_thd_artifact(thd, file);
        std::cout << "THD @ " << thd.fundamental_hz << " Hz: "
                  << thd.thd_percent() << "% (" << thd.thd_db() << " dB), "
                  << "THD+N " << thd.thd_plus_n_db() << " dB"
                  << (thd.coherent ? "" : " [non-coherent: advisory]") << "\n";
        if (!path.empty())

            std::cout << "Artifact: " << path.string() << "\n";

        else

            std::cerr << "Warning: failed to write doctor artifact.\n";
    }

    if (!response_hz.empty()) {
        // A true transfer response needs a known stimulus the generic CLI
        // doesn't have (no Processor, no impulse render). So the file-based
        // doctor reports the signal's OWN magnitude spectrum, peak-normalized
        // (loudest frequency = 0 dB, everything else negative). A Hann window
        // keeps leakage low for arbitrary, non-bin-coherent file content. The
        // artifact records window/length/sample-rate for the reader.
        audio::ResponseOptions opts;
        opts.fft_length = fft_length;
        opts.channel = channel;
        opts.window = audio::Window::hann;
        audio::ResponseCurve curve;
        try {
            curve = audio::magnitude_spectrum_curve(
                view, decoded->sample_rate, response_hz, opts);
        } catch (const std::invalid_argument& e) {
            std::cerr << "Error: cannot measure: " << e.what() << "\n";
            return kExitCannotMeasure;
        }
        const auto path = audio::write_response_artifact(curve, file);
        std::cout << "Magnitude spectrum (dB relative to peak frequency):\n";
        for (const auto& cp : curve.checkpoints)
            std::cout << "  " << cp.hz << " Hz: " << cp.magnitude_db << " dB\n";
        if (!path.empty())

            std::cout << "Artifact: " << path.string() << "\n";

        else

            std::cerr << "Warning: failed to write doctor artifact.\n";
    }

    return 0;
}

// ── compare ──────────────────────────────────────────────────────────────

int run_compare(const std::vector<std::string>& args) {
    std::string a_path, b_path;
    std::string mode = "null";
    double tolerance_dbfs = -120.0;
    bool tolerance_set = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        auto next = [&](const char* flag) -> const std::string* {
            if (i + 1 >= args.size()) {
                std::cerr << "Error: " << flag << " requires a value.\n";
                return nullptr;
            }
            return &args[++i];
        };
        if (a == "--mode") {
            auto* v = next("--mode");
            if (!v) return 1;
            mode = *v;
            if (mode != "null" && mode != "spectral") {
                std::cerr << "Error: --mode must be null or spectral.\n";
                return 1;
            }
        } else if (a == "--tolerance") {
            auto* v = next("--tolerance");
            if (!v) return 1;
            if (!parse_double(*v, tolerance_dbfs)) {
                std::cerr << "Error: invalid --tolerance: " << *v << "\n";
                return 1;
            }
            tolerance_set = true;
        } else if (!a.empty() && a[0] != '-') {
            if (a_path.empty()) a_path = a;
            else if (b_path.empty()) b_path = a;
            else {
                std::cerr << "Unknown argument: " << a << "\n";
                return 1;
            }
        } else {
            std::cerr << "Unknown option: " << a << "\n";
            return 1;
        }
    }

    if (a_path.empty() || b_path.empty()) {
        std::cerr << "Error: compare requires two WAV files.\n";
        return 1;
    }

    auto da = decode(a_path);
    if (!da) return 1;
    auto db = decode(b_path);
    if (!db) return 1;

    if (mode == "spectral" && !tolerance_set)
        tolerance_dbfs = -60.0; // spectral diffs tolerate more than a null

    // Both modes use the null-residual check; spectral mode just applies a
    // looser default tolerance (a full spectral-distance metric is a later
    // slice — the null residual is the deterministic, shared primitive today).
    const auto result =
        audio::assert_null_near(da->view(), db->view(), tolerance_dbfs);
    std::cout << "compare (" << mode << "): " << result.message << "\n";
    if (result.passed) {
        std::cout << "PASS: " << a_path << " matches " << b_path
                  << " within tolerance.\n";
        return 0;
    }
    std::cout << "FAIL: " << a_path << " differs from " << b_path << ".\n";
    return 1;
}

// ── assert ───────────────────────────────────────────────────────────────

double member_double(const choc::value::ValueView& v, std::string_view key,
                     double fallback) {
    if (!v.isObject() || !v.hasObjectMember(key)) return fallback;
    return v[key].getWithDefault<double>(fallback);
}

// Re-run one stored assertion entry. `base` is the assertions.json directory,
// so file paths may be relative to it. Appends a human line to `out`.
bool run_one_assertion(const choc::value::ValueView& entry, const fs::path& base,
                       std::ostringstream& out) {
    if (!entry.isObject()) {
        out << "  [skip] non-object assertion entry\n";
        return false;
    }
    const std::string name =
        entry["name"].getWithDefault<std::string>("(unnamed)");
    const std::string check = entry["check"].getWithDefault<std::string>("");
    const std::string file = entry["file"].getWithDefault<std::string>("");
    if (check.empty() || file.empty()) {
        out << "  [FAIL] " << name
            << ": entry missing required \"check\" or \"file\"\n";
        return false;
    }
    fs::path file_path = file;
    if (file_path.is_relative()) file_path = base / file_path;

    auto decoded = decode(file_path.string());
    if (!decoded) {
        out << "  [FAIL] " << name << ": could not decode " << file_path.string()
            << "\n";
        return false;
    }
    const auto view = decoded->view();
    const auto metrics = audio::analyze(view, decoded->sample_rate);

    audio::CheckResult r;
    if (check == "no_nan_inf") {
        r = audio::assert_no_nan_inf(metrics);
    } else if (check == "not_silent") {
        r = audio::assert_not_silent(metrics,
                                     member_double(entry, "min_rms_dbfs", -60.0));
    } else if (check == "silent") {
        r = audio::assert_silent(metrics,
                                 member_double(entry, "threshold_dbfs", -90.0));
    } else if (check == "peak_below") {
        r = audio::assert_not_clipped(
            metrics, member_double(entry, "ceiling_dbfs", -0.1));
    } else if (check == "frequency_near") {
        const int ch = static_cast<int>(member_double(entry, "channel", 0.0));
        const auto channel = view.channel(
            static_cast<std::size_t>(ch) < view.num_channels() ? ch : 0);
        r = audio::assert_frequency_near(
            channel, decoded->sample_rate,
            member_double(entry, "expected_hz", 0.0),
            member_double(entry, "tolerance_cents", 5.0));
    } else {
        out << "  [FAIL] " << name << ": unknown check \"" << check << "\"\n";
        return false;
    }

    out << "  [" << (r.passed ? "pass" : "FAIL") << "] " << name << " (" << check
        << "): " << r.message << "\n";
    return r.passed;
}

int run_assert(const std::vector<std::string>& args) {
    std::string target;
    for (const auto& a : args) {
        if (!a.empty() && a[0] == '-') {
            std::cerr << "Unknown option: " << a << "\n";
            return 1;
        }
        if (target.empty()) target = a;
        else {
            std::cerr << "Unknown argument: " << a << "\n";
            return 1;
        }
    }
    if (target.empty()) {
        std::cerr << "Error: assert requires an audio-run dir or "
                     "assertions.json path.\n";
        return 1;
    }

    fs::path json_path = target;
    std::error_code ec;
    if (fs::is_directory(json_path, ec))
        json_path /= "assertions.json";
    if (!fs::exists(json_path, ec)) {
        std::cerr << "Error: assertions file not found: " << json_path.string()
                  << "\n";
        return 1;
    }

    std::string text;
    {
        std::ifstream in(json_path, std::ios::binary);
        if (!in) {
            std::cerr << "Error: cannot read " << json_path.string() << "\n";
            return 1;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        text = ss.str();
    }

    choc::value::Value root;
    try {
        root = choc::json::parse(text);
    } catch (const std::exception& e) {
        std::cerr << "Error: invalid JSON in " << json_path.string() << ": "
                  << e.what() << "\n";
        return 1;
    }
    if (!root.isObject() || !root.hasObjectMember("assertions") ||
        !root["assertions"].isArray()) {
        std::cerr << "Error: " << json_path.string()
                  << " has no \"assertions\" array.\n";
        return 1;
    }

    const auto base = json_path.parent_path();
    const auto list = root["assertions"];
    std::ostringstream out;
    int total = 0, failed = 0;
    for (std::uint32_t i = 0; i < list.size(); ++i) {
        ++total;
        if (!run_one_assertion(list[i], base, out)) ++failed;
    }

    std::cout << "Audio assertions: " << json_path.string() << "\n";
    std::cout << out.str();
    std::cout << "Result: " << (total - failed) << "/" << total << " passed.\n";
    return failed == 0 ? 0 : 1;
}

} // namespace

int cmd_audio_validate(const std::vector<std::string>& args) {
    if (args.empty()) {
        print_validate_usage();
        return 0;
    }

    const std::string& verb = args[0];
    const std::vector<std::string> tail(args.begin() + 1, args.end());

    if (tail.size() == 1 && (tail[0] == "--help" || tail[0] == "-h") &&
        (verb == "summarize" || verb == "doctor" || verb == "compare" || verb == "assert")) {
        print_validate_usage();
        return 0;
    }
    if (verb == "summarize") return run_summarize(tail);
    if (verb == "doctor") return run_doctor(tail);
    if (verb == "compare") return run_compare(tail);
    if (verb == "assert") return run_assert(tail);
    if (verb == "--help" || verb == "-h" || verb == "help") {
        print_validate_usage();
        return 0;
    }

    std::cerr << "Unknown audio validate verb: " << verb << "\n";
    print_validate_usage();
    return 1;
}
