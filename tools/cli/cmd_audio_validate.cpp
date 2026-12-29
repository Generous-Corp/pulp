// cmd_audio_validate.cpp — `pulp audio validate <verb>` implementation.
// See cmd_audio_validate.hpp for the verb surface and the hard constraint that
// the existing `pulp audio` verbs are untouched.

#include "cmd_audio_validate.hpp"
#include "cli_fs_util.hpp"

#include <pulp/audio/analysis/audio_aliasing_artifacts.hpp>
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
#include <cerrno>
#include <cmath>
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
constexpr int kMaxAliasHarmonics = 1024;
constexpr int kMaxSidebandOrder = 256;
constexpr int kMaxSidebandFftLength = 1 << 20;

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
    std::cout << "  pulp audio validate doctor <file.wav> --aliasing --fundamental <hz> "
                 "[--harmonics <n>] [--max-alias-hz <hz>] [--max-alias-db <dBc>] "
                 "[--channel <n>] [--offset <frames>] [--length <frames>] [--json]\n";
    std::cout << "  pulp audio validate doctor <file.wav> --sidebands --carrier <hz> "
                 "--modulation <hz> [--max-order <n>] [--fft-length <n>] "
                 "[--max-residual-db <dBc>] [--channel <n>] [--offset <frames>] [--json]\n";
    std::cout << "  pulp audio validate compare <a.wav> <b.wav> "
                 "[--mode null|spectral] [--tolerance <dbfs>]\n";
    std::cout << "  pulp audio validate assert <dir-or-assertions.json>\n";
    std::cout << "\nAliasing operation guidance:\n"
                 "  Defaults are --harmonics 64, --max-alias-hz 20000 Hz, "
                 "--max-alias-db -80 dBc, --channel 0, --offset 0 frames, "
                 "and --length 0 (the remaining capture). --length is aliasing-only.\n"
                 "  Only modeled harmonic orders are gated. If the selected band has "
                 "no modeled fold sites, raise --max-alias-hz or --harmonics. If a "
                 "landing is unresolved, use a longer capture or increase --length, "
                 "then rerun. Residual noise and the detection floor stay separate. "
                 "For low-level renders, use --wav-format float32 so file quantization "
                 "does not become the residual-noise floor.\n"
                 "  Example: pulp audio validate doctor tone.wav --aliasing "
                 "--fundamental 4100 --harmonics 20 --max-alias-db -80 --json\n"
                 "Sidebands operation guidance:\n"
                 "  Defaults are --max-order 8, --fft-length auto (the largest power "
                 "of two fitting the capture, capped at 16384 and floored at 64), "
                 "--max-residual-db -60 dBc, --channel 0, and --offset 0 frames. "
                 "The measured band is fixed at 20 Hz to 20 kHz and requires a "
                 "sample rate of at least 40 kHz. "
                 "--modulation 0 is an explicit unmodulated control.\n"
                 "  Carrier and modeled sideband lines must be resolvable, and at least "
                 "one in-band bin must remain residual. For unresolved lines, increase "
                 "the capture length or set a larger --fft-length. If every bin is "
                 "claimed, lower --max-order or use a larger FFT.\n"
                 "  Example: pulp audio validate doctor tone.wav --sidebands --carrier "
                 "1000 --modulation 64 --max-residual-db -60 --json\n";
    std::cout << "\nExit codes: 0 = success / pass; 1 = error or a check that "
                 "ran and failed;\n"
                 "  2 = could not measure (the message on stderr names the "
                 "input problem)\n";
    std::cout << "  Analysis refusals preserve partial evidence in JSON and never label an "
                 "unresolved or model-limited result clean.\n";
}

// Owning decoded audio plus a stable channel-pointer array, so we can hand a
// BufferView<const float> to the analyzers. Returns nullopt with a written
// error message on any decode failure (missing file, unsupported format,
// empty buffer). It never crashes.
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

std::optional<DecodedAudio> decode(const std::string& path, std::string* failure_reason = nullptr,
                                   bool refuse_truncated = false) {
    if (failure_reason)
        failure_reason->clear();
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        std::cerr << "Error: audio file not found: " << path << "\n";
        if (failure_reason)
            *failure_reason = "Audio file not found: " + path;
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
    if (layout.decode_limits && layout.decode_limits->exceeds() && layout.stream) {
        std::cerr << "Error: audio file exceeds the in-memory decode limit: " << path << " holds "
                  << layout.stream->frames << " frames x " << layout.stream->channels
                  << " channels; " << layout.decode_limits->describe()
                  << ". `pulp audio inspect` reports the header without decoding.\n";
        if (failure_reason)
            *failure_reason = "Audio file exceeds the in-memory decode limit; inspect the WAV header";
        return std::nullopt;
    }
    auto strict_limits = pulp::audio::as_wav_decode_limits(pulp::audio::DecodeLimits{});
    strict_limits.refuse_truncated = refuse_truncated;
    bool truncated = false;
    std::uint64_t declared_frames = 0u;
    std::uint64_t present_frames = 0u;
    auto file = pulp::audio::read_audio_file(path, [&](const pulp::audio::AudioFileInfo& info) {
        if (refuse_truncated && info.truncated) {
            truncated = true;
            declared_frames = info.declared_frames;
            present_frames = info.num_frames;
            return false;
        }
        return pulp::audio::wav_decode_admits(info, strict_limits);
    });
    if (!file) {
        if (truncated) {
            const auto reason = "Audio file is truncated: WAV declares " +
                                std::to_string(declared_frames) + " frames but contains " +
                                std::to_string(present_frames) +
                                "; refusing a partial WAV capture";
            std::cerr << "Error: " << reason << ": " << path << "\n";
            if (failure_reason)
                *failure_reason = reason;
            return std::nullopt;
        }
        // The layout read already ran the decoder's own acceptance check, so
        // when it names why the file cannot decode, say that instead of a
        // generic guess.
        if (layout.decode && !layout.decode->decodable && !layout.decode->reason.empty()) {
            std::cerr << "Error: audio file cannot be decoded: " << path << ": "
                      << layout.decode->reason
                      << ". `pulp audio inspect` reports the header without decoding.\n";
            if (failure_reason)
                *failure_reason = "Audio file cannot be decoded: " + layout.decode->reason;
            return std::nullopt;
        }
        std::cerr << "Error: could not decode audio file (unsupported format "
                     "or corrupt): "
                  << path << "\n";
        if (failure_reason)
            *failure_reason = "Cannot decode the WAV. Check it with audio inspect";
        return std::nullopt;
    }
    if (file->empty()) {
        std::cerr << "Error: audio file decoded to an empty buffer: " << path
                  << "\n";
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

// New measurement controls must distinguish a real zero from an empty or
// underflowed value. strtod reports both "" and tiny ERANGE values as zero,
// which could otherwise turn an invalid threshold into a clean measurement.
bool parse_strict_finite_double(const std::string& s, double& out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end != s.c_str() + s.size() || errno == ERANGE || !std::isfinite(v))
        return false;
    out = v;
    return true;
}

bool parse_nonnegative_int(const std::string& value, int& out) {
    const auto* first = value.data();
    const auto* last = first + value.size();
    const auto parsed = std::from_chars(first, last, out);
    return parsed.ec == std::errc{} && parsed.ptr == last && out >= 0;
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

int run_aliasing_or_sidebands(const std::vector<std::string>& args) {
    bool do_aliasing = false;
    bool do_sidebands = false;
    // Recognize JSON before parsing so a malformed option that precedes
    // --json still returns the typed exit-2 envelope.
    bool json_output = std::find(args.begin(), args.end(), "--json") != args.end();
    const bool requested_aliasing =
        std::find(args.begin(), args.end(), "--aliasing") != args.end();
    const bool requested_sidebands =
        std::find(args.begin(), args.end(), "--sidebands") != args.end();
    std::string file;
    double fundamental = 0.0;
    double carrier = 0.0;
    double modulation = 0.0;
    double max_alias_hz = 20000.0;
    double max_alias_db = -80.0;
    double max_residual_db = -60.0;
    int harmonics = 64;
    int max_order = 8;
    int fft_length = 0;
    int analysis_offset = 0;
    int analysis_length = 0;
    int channel = 0;
    std::set<std::string> seen;

    const auto refuse = [&](const std::string& reason) {
        if (!json_output) {
            std::cerr << "Cannot measure: " << reason << "\n";
            return kExitCannotMeasure;
        }
        const bool sideband_family = (do_sidebands || requested_sidebands) &&
                                     !(do_aliasing || requested_aliasing);
        if (sideband_family) {
            pulp::test::audio::ModulationSidebandReport empty;
            auto root = choc::json::parse(pulp::test::audio::sideband_report_to_json(
                empty, file, kExitCannotMeasure, false, reason));
            return finish_measurement(root, kExitCannotMeasure, reason, true);
        }
        pulp::test::audio::AliasReport empty;
        auto root = choc::json::parse(pulp::test::audio::alias_report_to_json(
            empty, file, kExitCannotMeasure, false, reason));
        return finish_measurement(root, kExitCannotMeasure, reason, true);
    };

    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& flag = args[i];
        if (flag.empty())
            return refuse("Options and file paths must not be empty");
        if (!flag.empty() && flag.front() != '-') {
            if (file.empty()) {
                file = flag;
                continue;
            }
            return refuse("Only one WAV file may be supplied");
        }
        if (!seen.insert(flag).second && flag != "--json")
            return refuse("Duplicate option: " + flag);
        if (flag == "--json") {
            json_output = true;
            continue;
        }
        if (flag == "--aliasing") {
            do_aliasing = true;
            continue;
        }
        if (flag == "--sidebands") {
            do_sidebands = true;
            continue;
        }
        if (i + 1 >= args.size())
            return refuse("Option " + flag + " requires a value");
        const auto& value = args[++i];
        int parsed_int = 0;
        if (flag == "--fundamental") {
            if (!parse_strict_finite_double(value, fundamental) ||
                fundamental <= 0.0)
                return refuse("--fundamental must be a finite positive frequency in Hz");
        } else if (flag == "--carrier") {
            if (!parse_strict_finite_double(value, carrier) || carrier <= 0.0)
                return refuse("--carrier must be a finite positive frequency in Hz");
        } else if (flag == "--modulation") {
            if (!parse_strict_finite_double(value, modulation) || modulation < 0.0)
                return refuse("--modulation must be a finite nonnegative frequency in Hz");
        } else if (flag == "--max-alias-hz") {
            if (!parse_strict_finite_double(value, max_alias_hz) ||
                max_alias_hz <= 0.0)
                return refuse("--max-alias-hz must be a finite positive frequency in Hz");
        } else if (flag == "--max-alias-db") {
            if (!parse_strict_finite_double(value, max_alias_db))
                return refuse("--max-alias-db must be finite dBc");
        } else if (flag == "--max-residual-db") {
            if (!parse_strict_finite_double(value, max_residual_db))
                return refuse("--max-residual-db must be finite dBc");
        } else if (flag == "--harmonics") {
            if (!parse_nonnegative_int(value, parsed_int) || parsed_int < 1)
                return refuse("--harmonics must be a positive integer");
            if (parsed_int > kMaxAliasHarmonics)
                return refuse("--harmonics exceeds the supported analysis limit");
            harmonics = parsed_int;
        } else if (flag == "--max-order") {
            if (!parse_nonnegative_int(value, parsed_int))
                return refuse("--max-order must be a nonnegative integer");
            if (parsed_int > kMaxSidebandOrder)
                return refuse("--max-order exceeds the supported analysis limit");
            max_order = parsed_int;
        } else if (flag == "--fft-length") {
            if (!parse_nonnegative_int(value, parsed_int) || parsed_int < 16)
                return refuse("--fft-length must be an integer >= 16");
            if (parsed_int > kMaxSidebandFftLength)
                return refuse("--fft-length exceeds the supported analysis limit");
            fft_length = parsed_int;
        } else if (flag == "--offset") {
            if (!parse_nonnegative_int(value, parsed_int))
                return refuse("--offset must be a nonnegative integer");
            analysis_offset = parsed_int;
        } else if (flag == "--length") {
            if (!parse_nonnegative_int(value, parsed_int))
                return refuse("--length must be a nonnegative integer");
            analysis_length = parsed_int;
        } else if (flag == "--channel") {
            if (!parse_nonnegative_int(value, parsed_int))
                return refuse("--channel must be a nonnegative integer");
            channel = parsed_int;
        } else {
            return refuse("Unexpected option: " + flag + ". See doctor --help");
        }
    }

    if (do_aliasing == do_sidebands)
        return refuse("Choose exactly one of --aliasing or --sidebands");
    const std::set<std::string> aliasing_options{
        "--fundamental", "--harmonics", "--max-alias-hz", "--max-alias-db",
        "--channel", "--offset", "--length"};
    const std::set<std::string> sideband_options{
        "--carrier", "--modulation", "--max-order", "--fft-length",
        "--max-residual-db", "--channel", "--offset"};
    const auto& allowed_options = do_aliasing ? aliasing_options : sideband_options;
    for (const auto& option : seen) {
        if (option == "--json" || option == "--aliasing" || option == "--sidebands")
            continue;
        if (!allowed_options.contains(option))
            return refuse(option + " is not valid for this operation");
    }
    if (file.empty())
        return refuse("Pass a WAV file to doctor");
    if (do_aliasing && !seen.contains("--fundamental"))
        return refuse("--aliasing requires --fundamental <hz>");
    if (do_sidebands && (!seen.contains("--carrier") || !seen.contains("--modulation")))
        return refuse("--sidebands requires --carrier <hz> and --modulation <hz>");

    std::string decode_reason;
    auto decoded = decode(file, &decode_reason, true);
    if (!decoded)
        return refuse(decode_reason.empty() ? "Cannot decode the WAV. Check it with audio inspect"
                                            : decode_reason);
    const auto view = decoded->view();
    if (channel < 0 || static_cast<std::size_t>(channel) >= view.num_channels())
        return refuse("Choose a zero-based --channel present in the WAV");

    int default_fft = 16384;
    if (do_aliasing || do_sidebands) {
        const auto offset = static_cast<std::size_t>(analysis_offset);
        if (offset >= view.num_samples())
            return refuse("--offset is past the end of the capture");
        const auto remaining = view.num_samples() - offset;
        if (do_aliasing && analysis_length > 0 &&
            static_cast<std::size_t>(analysis_length) > remaining)
            return refuse("analysis_length exceeds the captured frames after --offset");
        if (do_sidebands)
            while (default_fft > 64 && static_cast<std::size_t>(default_fft) > remaining)
                default_fft /= 2;
    }

    if (do_aliasing) {
        pulp::test::audio::AliasOptions options;
        options.max_alias_frequency_hz = max_alias_hz;
        options.num_harmonics = harmonics;
        options.analysis_offset = analysis_offset;
        options.analysis_length = analysis_length;
        options.channel = channel;
        pulp::test::audio::AliasReport report;
        try {
            report = pulp::test::audio::measure_aliasing(view, fundamental,
                                                         decoded->sample_rate, options);
        } catch (const std::invalid_argument& ex) {
            return refuse(ex.what());
        }
        const bool unresolved = report.has_unresolved_in_band_alias;
        const bool threshold_below_floor = max_alias_db < report.detection_floor_db;
        const bool model_limited = report.noise_db > max_alias_db;
        const bool has_resolved_peak = report.worst_alias_index > 0 &&
                                       report.worst_alias_hz > 0.0 &&
                                       report.worst_alias_db > report.noise_db;
        const bool passed = !unresolved && !threshold_below_floor && !model_limited &&
                            report.worst_alias_db <= max_alias_db;
        const int code = (unresolved || threshold_below_floor || model_limited)
                             ? kExitCannotMeasure
                             : (passed ? 0 : 1);
        const std::string reason = unresolved
                                       ? "An in-band alias landing is unresolved; inspect components"
                                       : (threshold_below_floor
                                              ? "--max-alias-db is below the supported detection floor"
                                              : (model_limited
                                                     ? "Residual noise exceeds the modeled alias limit; increase --harmonics "
                                                       "or render with --wav-format float32"
                                                     : (passed ? "" : "Worst in-band alias exceeds --max-alias-db")));
        auto root = choc::json::parse(pulp::test::audio::alias_report_to_json(
            report, pulp::cli::fsutil::display_input_name(file, false), code,
            code != kExitCannotMeasure, reason));
        root.setMember("threshold_db", max_alias_db);
        root.setMember("threshold_units", "dBc");
        root.setMember("threshold_direction", "maximum");
        root.setMember("model_limited", model_limited);
        root.setMember("passed", passed);
        auto availability = choc::value::Value(root["availability"]);
        availability.setMember("threshold_db", reading_status(true, ""));
        availability.setMember("model_limited", reading_status(true, ""));
        root.setMember("availability", availability);
        if (!json_output) {
            if (unresolved) {
                std::cout << "Aliasing @ " << report.fundamental_hz
                          << " Hz: inconclusive, an in-band alias landing is unresolved\n";
            } else if (threshold_below_floor) {
                std::cout << "Aliasing @ " << report.fundamental_hz
                          << " Hz: inconclusive, --max-alias-db is below the supported "
                             "detection floor ("
                          << report.detection_floor_db << " dBc)\n";
            } else if (model_limited) {
                std::cout << "Aliasing @ " << report.fundamental_hz
                          << " Hz: inconclusive, residual noise " << report.noise_db
                          << " dBc exceeds the modeled alias limit; increase --harmonics "
                             "or render with --wav-format float32\n";
            } else if (!has_resolved_peak) {
                std::cout << "Aliasing @ " << report.fundamental_hz
                          << " Hz: no resolved in-band alias peak (residual "
                          << report.noise_db << " dBc, detection floor "
                          << report.detection_floor_db << " dBc)\n";
            } else {
                std::cout << "Aliasing @ " << report.fundamental_hz
                          << " Hz: worst in-band " << report.worst_alias_db << " dBc at "
                          << report.worst_alias_hz << " Hz (limit " << max_alias_db
                          << " dBc)\n";
            }
        }
        return finish_measurement(root, code, reason, json_output);
    }

    pulp::test::audio::ModulationSidebandOptions options;
    options.max_order = max_order;
    options.fft_length = fft_length > 0 ? fft_length : default_fft;
    options.analysis_offset = analysis_offset;
    options.channel = channel;
    pulp::test::audio::ModulationSidebandReport report;
    try {
        report = pulp::test::audio::measure_modulation_sidebands(
            view, carrier, modulation, decoded->sample_rate, options);
    } catch (const std::invalid_argument& ex) {
        return refuse(ex.what());
    }
    const bool passed = report.residual_db <= max_residual_db;
    const int code = passed ? 0 : 1;
    const std::string reason = passed ? "" : "Residual sideband energy exceeds --max-residual-db";
    auto root = choc::json::parse(pulp::test::audio::sideband_report_to_json(
        report, pulp::cli::fsutil::display_input_name(file, false), code, true, reason));
    root.setMember("threshold_db", max_residual_db);
    root.setMember("threshold_units", "dBc");
    root.setMember("threshold_direction", "maximum");
    root.setMember("passed", passed);
    auto availability = choc::value::Value(root["availability"]);
    availability.setMember("threshold_db", reading_status(true, ""));
    root.setMember("availability", availability);
    if (!json_output) {
        std::cout << "Sidebands @ carrier " << report.carrier_hz << " Hz, modulation "
                  << report.modulation_hz << " Hz: sidebands " << report.sideband_db
                  << " dBc, residual " << report.residual_db << " dBc (limit "
                  << max_residual_db << " dBc)\n";
    }
    return finish_measurement(root, code, reason, json_output);
}


int run_doctor(const std::vector<std::string>& args) {
    if (std::find(args.begin(), args.end(), "--phase") != args.end())
        return run_phase(args);
    if (std::find(args.begin(), args.end(), "--aliasing") != args.end() ||
        std::find(args.begin(), args.end(), "--sidebands") != args.end())
        return run_aliasing_or_sidebands(args);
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
