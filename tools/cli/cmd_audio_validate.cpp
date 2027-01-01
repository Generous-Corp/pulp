// cmd_audio_validate.cpp — `pulp audio validate <verb>` implementation.
// See cmd_audio_validate.hpp for the verb surface and the hard constraint that
// the existing `pulp audio` verbs are untouched.

#include "cmd_audio_validate.hpp"
#include "audio_loudness.hpp"
#include "cli_fs_util.hpp"

#include <pulp/audio/analysis/audio_aliasing_artifacts.hpp>
#include <pulp/audio/analysis/audio_artifacts.hpp>
#include <pulp/audio/analysis/audio_assertions.hpp>
#include <pulp/audio/analysis/audio_doctor_artifacts.hpp>
#include <pulp/audio/analysis/audio_metrics.hpp>
#include <pulp/audio/analysis/audio_spectrum.hpp>
#include <pulp/audio/analysis/latency_evidence.hpp>
#include <pulp/audio/audio_file.hpp>
#include <pulp/audio/audio_file_layout.hpp>
#include <pulp/audio/audio_facts.hpp>
#include <pulp/audio/buffer.hpp>
#include <pulp/audio/format_registry.hpp>
#include <pulp/audio/render_gate.hpp>
#include <pulp/audio/wav_decoder.hpp>
#include <pulp/runtime/crypto.hpp>
#include <pulp/signal/multi_channel_meter.hpp>
#include <pulp/signal/true_peak_limiter.hpp>

#include "../audio_validation_catalog.hpp"
#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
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
    std::cout
        << "For version-mismatch, follow the exit 2 report. Retry probe-timeout. "
           "The launcher and pulp-cpp must match. Project SDK pins are separate.\n"
           "For companion-report-unavailable, check the selected engine's JSON and exit code.\n\n";
    std::cout << "Usage:\n";
    std::cout << "  pulp audio validate list [--json]\n"
                 "      List the available analyzers. This listing starts no measurement engine.\n";
    std::cout << "  pulp audio validate summarize <file.wav> [--json] [--absolute-paths]\n";
    std::cout << "  pulp audio validate gate <file.wav> [--json]\n"
                 "      Apply the offline render gate. Measurement exits 0 pass, 1 failure, 2 "
                 "unavailable.\n"
                 "      Invalid syntax exits 1 before measurement.\n";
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
    std::cout << "  pulp audio validate doctor <file.wav> --loudness [--json] "
                 "[--integrated-lufs-min <lufs>] [--integrated-lufs-max <lufs>] "
                 "[--lra-max <lu>] [--true-peak-max <dbtp>]\n";
    std::cout
        << "      Example: pulp audio validate doctor capture.wav --loudness --json "
           "--integrated-lufs-max -14 --lra-max 15\n"
           "      Reports integrated LUFS, LRA in LU, sample peak in dBFS and true peak in dBTP.\n"
           "      Integrated LUFS needs at least 0.4 s and four rounded 100 ms hops of real "
           "audio.\n"
           "      LRA estimates the 95th minus 10th percentile of gated 3 s windows.\n"
           "      The gate is 20 LU below the mean energy level of windows at or above -70 LUFS.\n"
           "      LRA needs at least 3.0 s and thirty rounded hops. A final partial hop may be "
           "zero-padded,\n"
           "      but padding never grants eligibility. Read availability and the reason for each "
           "reading.\n"
           "      Default channel order is L/R/C/LFE/Ls/Rs/Lrs/Rrs; LFE is excluded from "
           "loudness.\n"
           "      A measured limit failure exits 1. An unavailable or short reading exits 2 with a "
           "remedy.\n";
    std::cout
        << "  pulp audio validate doctor <wet.wav> --latency --reference <dry.wav>\n"
           "      [--reported-samples N] [--latency-expect N] [--latency-tolerance N] [--json]\n"
           "      [--latency-policy delayed-null|marker] [--latency-max-delay N]\n"
           "      [--latency-marker N] [--latency-intrinsic N]\n"
           "  Example: pulp audio validate doctor wet.wav --latency --reference dry.wav"
           " --reported-samples 13 --json\n"
           "  Match complete WAVs by rate, frames and channels (up to 64 MiB decoded per WAV).\n"
           "  Pass the host report in samples, including 0.\n"
           "  Omitting it preserves the measured delay but exits 2. Files cannot prove report\n"
           "  stability. Use audio render --latency-report to query a built plug-in directly.\n"
           "  Default delayed-null needs a unity-gain copy of broadband noise. Search 0..N\n"
           "  samples (N=3..65536). Leave 64 frames after N. The default starts at the\n"
           "  smaller of 8192 and half the frames and shrinks to fit both limits.\n"
           "  (frames - N) x (N + 1) x channels must fit 2^31 comparisons. Explicit N\n"
           "  never shrinks. Read max_delay_samples for the actual search limit.\n"
           "  Start from rest. Report the worse residual across search and full capture.\n"
           "  Each residual is relative to the dry samples aligned with that interval.\n"
           "  A silent scoring window, residual above -60 dB or less than 12 dB separation\n"
           "  from another integer delay gives no verdict. A pass allows small gain errors.\n"
           "  Marker uses the first output onset minus the unique input marker frame (default 0)\n"
           "  and declared intrinsic response (default 0). Threshold 0.001 across channels.\n"
           "  Require one above-threshold region per file. Echoes or ringing can make a\n"
           "  second onset and exit 2. Exclude unrelated transients.\n"
           "  Delta = measured minus reported. Expect also tests the report against an intended\n"
           "  value. Both use the same tolerance in samples (default 0). Ambiguity exits 2.\n";
    std::cout
        << "  pulp audio validate compare <reference.wav> <candidate.wav>\n"
           "      [--mode null|spectral] [--tolerance dBFS] [--json]\n"
           "  pulp audio validate compare reference.wav candidate.wav --mode spectral --tolerance "
           "-60 --json\n"
           "  Default null checks the peak sample difference (-120 dBFS). Spectral compares\n"
           "  whole-record FFT magnitudes, retaining gain and DC. Use complete WAVs with equal\n"
           "  rates, channels and lengths (1..4194304 frames). No taper. Zero padding preserves\n"
           "  the original RMS scale. A shift that clips a tail can change magnitudes.\n"
           "  The worst channel must be strictly below the limit (spectral default -60 dBFS,\n"
           "  allowed range -200 < dBFS <= 0). Equality fails. Spectral skips channel pairs\n"
           "  both at or below -200 dBFS RMS. If all are silent, supply an active capture.\n";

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

int run_discovery_list(const std::vector<std::string>& args) {
    bool json = false;
    for (const auto& arg : args) {
        if (arg == "--json")
            json = true;
        else {
            std::cerr << "Unknown option: " << arg << " (use --json)\n";
            return 1;
        }
    }
    std::cout << pulp::tools::validation::catalog(true, json) << "\n";
    return 0;
}

// Owning decoded audio plus a stable channel-pointer array, so we can hand a
// BufferView<const float> to the analyzers. Returns nullopt with a written
// error message on any decode failure (missing file, unsupported format,
// empty buffer).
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

std::optional<DecodedAudio>
decode(const std::string& path, std::string* error = nullptr,
       const std::function<bool(const pulp::audio::AudioFileInfo&)>& admit = {},
       bool refuse_truncated = false) {
    if (error)
        error->clear();
    const auto refuse = [&](const std::string& message) {
        if (error)
            *error = message;
        std::cerr << "Error: " << message << "\n";
    };
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        refuse("audio file not found: " + path);
        return std::nullopt;
    }
    // Preflight the header before decoding so oversized input cannot allocate.
    pulp::audio::LayoutInspectOptions layout_options;
    layout_options.decode_limits = pulp::audio::as_wav_decode_limits(pulp::audio::DecodeLimits{});
    const auto layout = pulp::audio::inspect_audio_file_layout(fs::path(path), layout_options);
    if (!admit && layout.decode_limits && layout.decode_limits->exceeds() && layout.stream) {
        refuse("audio file exceeds the in-memory decode limit: " + path + " holds " +
               std::to_string(layout.stream->frames) + " frames x " +
               std::to_string(layout.stream->channels) + " channels; " +
               layout.decode_limits->describe() +
               ". `pulp audio inspect` reports the header without decoding.");
        return std::nullopt;
    }

    auto strict_limits = pulp::audio::as_wav_decode_limits(pulp::audio::DecodeLimits{});
    strict_limits.refuse_truncated = refuse_truncated;
    bool truncated = false;
    std::uint64_t declared_frames = 0u;
    std::uint64_t present_frames = 0u;
    const auto default_admit = [&](const pulp::audio::AudioFileInfo& info) {
        if (refuse_truncated && info.truncated) {
            truncated = true;
            declared_frames = info.declared_frames;
            present_frames = info.num_frames;
            return false;
        }
        return pulp::audio::wav_decode_admits(info, strict_limits);
    };
    auto file = admit ? pulp::audio::read_audio_file(path, admit)
                      : pulp::audio::read_audio_file(path, default_admit);
    if (!file) {
        if (truncated) {
            const auto reason = "Audio file is truncated: WAV declares " +
                                std::to_string(declared_frames) + " frames but contains " +
                                std::to_string(present_frames) + "; refusing a partial WAV capture";
            refuse(reason + ": " + path);
            return std::nullopt;
        }
        if (admit && error && !error->empty())
            return std::nullopt;
        if (layout.decode && !layout.decode->decodable && !layout.decode->reason.empty()) {
            refuse("audio file cannot be decoded: " + path + ": " + layout.decode->reason +
                   ". `pulp audio inspect` reports the header without decoding.");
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

std::string gate_json_string(std::string_view value) {
    std::string out{"\""};
    constexpr char hex[] = "0123456789abcdef";
    bool escape_high_bytes =
        !value.empty() && choc::text::findInvalidUTF8Data(value.data(), value.size());
    for (std::size_t i = 0; i + 1 < value.size(); ++i) {
        const auto ch = static_cast<unsigned char>(value[i]);
        const auto next = static_cast<unsigned char>(value[i + 1]);
        escape_high_bytes |= ch == 0xc0 || ch == 0xc1 || ch >= 0xf5 ||
                             (ch == 0xe0 && next < 0xa0) || (ch == 0xed && next >= 0xa0) ||
                             (ch == 0xf0 && next < 0x90) || (ch == 0xf4 && next >= 0x90);
    }
    for (const unsigned char ch : value) {
        if (escape_high_bytes && ch >= 0x80) {
            out += "\\u00";
            out.push_back(hex[(ch >> 4) & 0xf]);
            out.push_back(hex[ch & 0xf]);
            continue;
        }
        switch (ch) {
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        default:
            if (ch < 0x20) {
                out += "\\u00";
                out.push_back(hex[(ch >> 4) & 0xf]);
                out.push_back(hex[ch & 0xf]);
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

std::string gate_json_number(double value) {
    if (!std::isfinite(value))
        return "null";
    std::ostringstream out;
    out << std::setprecision(17) << value;
    return out.str();
}

int gate_unavailable(const fs::path& input, std::string_view digest, std::string_view reason,
                     bool json_output) {
    if (!json_output) {
        std::cerr << "Error: " << reason << "\n";
        return kExitCannotMeasure;
    }
    std::ostringstream out;
    out << "{\"schema\":\"pulp.audio.render-gate.v1\",\"schema_version\":1"
        << ",\"input\":{\"path\":" << gate_json_string(input.filename().string());
    if (!digest.empty())
        out << ",\"sha256\":" << gate_json_string(digest);
    out << ",\"sample_rate_hz\":null,\"channels\":null,\"frames\":null}"
        << ",\"facts\":{\"availability\":{";
    bool first = true;
    for (const auto name :
         {"peak_dbfs", "true_peak_dbtp", "rms_dbfs", "lufs_integrated", "dc_offset", "crest_db",
          "silent_fraction", "clipped_fraction", "stereo_correlation", "tail_growth_db"}) {
        if (!first)
            out << ',';
        first = false;
        out << gate_json_string(name)
            << ":{\"available\":false,\"reason\":" << gate_json_string(reason) << '}';
    }
    out << "}}"
        << ",\"rules\":{\"forbid_non_finite\":true,\"forbid_silence\":true"
        << ",\"max_true_peak_dbtp\":0,\"max_dc\":0.01,\"max_tail_growth_db\":0"
        << ",\"max_clipped_fraction\":0.001}"
        << ",\"findings\":[],\"available\":false,\"passed\":false,\"exit_code\":2"
        << ",\"reason\":" << gate_json_string(reason)
        << ",\"outcome\":{\"status\":\"refused\",\"available\":false,\"passed\":false"
        << ",\"exit_code\":2,\"reason\":" << gate_json_string(reason) << "}}";
    std::cout << out.str() << "\n";
    return kExitCannotMeasure;
}

int run_gate(const std::vector<std::string>& args) {
    fs::path input;
    bool json_output = false;
    for (const auto& arg : args) {
        if (arg == "--json")
            json_output = true;
        else if (input.empty())
            input = arg;
        else {
            std::cerr << "Error: unknown gate argument: " << arg << "\n";
            return 1;
        }
    }
    if (input.empty())
        return gate_unavailable(input, {}, "gate requires a WAV file", json_output);
    // Keep the exact encoded bytes used for decoding: a later path replacement
    // must not change the digest attached to this measurement. Float64 WAV can
    // use twice the decoded float storage; allow bounded container metadata.
    const auto limits = pulp::audio::as_wav_decode_limits(pulp::audio::DecodeLimits{});
    constexpr std::uint64_t kMaxContainerOverhead = 16ull * 1024u * 1024u;
    const auto max_encoded_bytes = 2u * limits.max_output_bytes + kMaxContainerOverhead;
    std::vector<std::uint8_t> encoded;
    std::optional<pulp::audio::AudioFileData> data;
    std::string input_sha256;
    try {
        std::ifstream stream(input, std::ios::binary | std::ios::ate);
        if (!stream)
            return gate_unavailable(input, {}, "gate could not read the WAV file", json_output);
        const auto size = static_cast<std::streamoff>(stream.tellg());
        if (size <= 0 || static_cast<std::uint64_t>(size) > max_encoded_bytes ||
            static_cast<std::uint64_t>(size) > std::numeric_limits<std::size_t>::max() ||
            size > std::numeric_limits<std::streamsize>::max()) {
            return gate_unavailable(
                input, {}, "gate input is empty or exceeds the encoded WAV limit", json_output);
        }
        encoded.resize(static_cast<std::size_t>(size));
        if (!stream.seekg(0) || !stream.read(reinterpret_cast<char*>(encoded.data()), size) ||
            stream.peek() != std::char_traits<char>::eof() || stream.bad()) {
            return gate_unavailable(input, {}, "gate could not read the complete WAV file",
                                    json_output);
        }
        if (json_output)
            input_sha256 = pulp::runtime::sha256_hex(encoded.data(), encoded.size());
        const auto layout = pulp::audio::walk_wave_layout(
            pulp::audio::WaveByteCursor::over(encoded.data(), encoded.size()));
        if (encoded.size() >= 8 && layout.riff_size > encoded.size() - 8)
            return gate_unavailable(input, input_sha256,
                                    "gate could not decode complete WAV envelope", json_output);
        const auto inspected = pulp::audio::inspect_audio_file_layout(
            std::span<const std::uint8_t>(encoded.data(), encoded.size()));
        const bool incomplete_chunk =
            std::any_of(inspected.regions.begin(), inspected.regions.end(), [](const auto& region) {
                return region.actual_size < region.declared_size ||
                       region.note == "shorter than a chunk header";
            });
        if (layout.has_warning(pulp::audio::LayoutWarningKind::chunk_past_eof) ||
            inspected.regions_truncated || incomplete_chunk)
            return gate_unavailable(input, input_sha256, "gate could not decode complete WAV chunk",
                                    json_output);
        auto strict_limits = limits;
        strict_limits.refuse_truncated = true;
        data = pulp::audio::decode_wav(encoded, strict_limits);
    } catch (const std::bad_alloc&) {
        return gate_unavailable(input, {}, "gate cannot allocate the WAV snapshot", json_output);
    } catch (const std::length_error&) {
        return gate_unavailable(input, {}, "gate cannot allocate the WAV snapshot", json_output);
    } catch (const std::ios_base::failure&) {
        return gate_unavailable(input, {}, "gate could not read the complete WAV file",
                                json_output);
    }
    if (!data || data->empty())
        return gate_unavailable(input, input_sha256, "gate could not decode complete WAV",
                                json_output);
    std::vector<const float*> pointers;
    pointers.reserve(data->channels.size());
    for (const auto& channel : data->channels)
        pointers.push_back(channel.data());
    const auto facts = pulp::audio::analyze(
        {pointers.data(), pointers.size(), static_cast<std::size_t>(data->num_frames())},
        static_cast<double>(data->sample_rate));
    const auto verdict = pulp::audio::check(facts);
    bool unavailable = false;
    for (const auto& finding : verdict.findings)
        unavailable = unavailable || finding.code == "unavailable";
    const int exit_code = unavailable ? kExitCannotMeasure : (verdict.pass ? 0 : 1);
    if (!json_output) {
        std::cout << "Audio gate: "
                  << (unavailable    ? "UNAVAILABLE"
                      : verdict.pass ? "PASS"
                                     : "FAIL")
                  << "\n";
        for (const auto& finding : verdict.findings)
            std::cout << "  [" << finding.code << "] " << finding.sentence << "\n";
        return exit_code;
    }

    const auto reason = unavailable    ? "one or more required facts are unavailable"
                        : verdict.pass ? ""
                                       : "one or more render rules failed";
    const auto true_peak_reason =
        facts.silent_fraction >= 1.0
            ? std::string_view{"input is silent"}
            : (facts.sample_rate < 8000.0 ||
                       facts.sample_rate >
                           pulp::signal::TruePeakLimiter64::maximum_supported_sample_rate()
                   ? std::string_view{"unsupported sample rate"}
                   : std::string_view{"non-finite input or detector failure"});
    const auto lufs_reason =
        facts.has_non_finite ? std::string_view{"input contains non-finite samples"}
        : !facts.lufs_unavailable_reason.empty()
            ? std::string_view{facts.lufs_unavailable_reason.data(),
                               facts.lufs_unavailable_reason.size()}
            : std::string_view{"capture is too short or has no gated loudness"};
    const auto tail_reason = std::isinf(facts.tail_growth_db) && facts.tail_growth_db < 0.0
                                 ? std::string_view{"tail falls to silence"}
                                 : std::string_view{"missing non-zero prior analysis window"};
    std::ostringstream out;
    out << "{\"schema\":\"pulp.audio.render-gate.v1\",\"schema_version\":1"
        << ",\"input\":{\"path\":" << gate_json_string(input.filename().string())
        << ",\"sha256\":" << gate_json_string(input_sha256)
        << ",\"sample_rate_hz\":" << data->sample_rate << ",\"channels\":" << data->channels.size()
        << ",\"frames\":" << data->num_frames() << "}"
        << ",\"facts\":{";
    bool first_fact = true;
    const auto append_fact = [&](std::string_view name, double value) {
        // Unmeasured facts are absent from the report; their typed state is
        // carried by facts.availability below. Never serialize NaN or infinity.
        if (!std::isfinite(value))
            return;
        if (!first_fact)
            out << ',';
        first_fact = false;
        out << gate_json_string(name) << ':' << gate_json_number(value);
    };
    append_fact("peak_dbfs", facts.peak_dbfs);
    append_fact("true_peak_dbtp", facts.true_peak_dbtp);
    append_fact("rms_dbfs", facts.rms_dbfs);
    append_fact("lufs_integrated", facts.lufs_integrated);
    append_fact("dc_offset", facts.dc_offset);
    append_fact("crest_db", facts.crest_db);
    append_fact("silent_fraction", facts.silent_fraction);
    append_fact("clipped_fraction", facts.clipped_fraction);
    append_fact("stereo_correlation", facts.stereo_correlation);
    append_fact("tail_growth_db", facts.tail_growth_db);
    if (!first_fact)
        out << ',';
    out << "\"has_non_finite\":" << (facts.has_non_finite ? "true" : "false")
        << ",\"availability\":{";
    first_fact = true;
    const auto append_availability = [&](std::string_view name, double value,
                                         std::string_view unavailable_reason = {}) {
        if (!first_fact)
            out << ',';
        first_fact = false;
        const bool measured_zero = value == -std::numeric_limits<double>::infinity() &&
                                   (name == "peak_dbfs" || name == "true_peak_dbtp" ||
                                    name == "rms_dbfs" || name == "tail_growth_db");
        const bool available = std::isfinite(value) || measured_zero;
        const auto report_reason =
            measured_zero ? (name == "tail_growth_db" ? std::string_view{"tail falls to silence"}
                                                      : std::string_view{"measured digital zero"})
            : available   ? std::string_view{}
            : unavailable_reason.empty() ? std::string_view{"measurement unavailable"}
                                         : unavailable_reason;
        out << gate_json_string(name) << ":{\"available\":" << (available ? "true" : "false")
            << ",\"reason\":" << gate_json_string(report_reason) << '}';
    };
    append_availability("peak_dbfs", facts.peak_dbfs);
    append_availability("true_peak_dbtp", facts.true_peak_dbtp, true_peak_reason);
    append_availability("rms_dbfs", facts.rms_dbfs);
    append_availability("lufs_integrated", facts.lufs_integrated, lufs_reason);
    append_availability("dc_offset", facts.dc_offset);
    append_availability("crest_db", facts.crest_db);
    append_availability("silent_fraction", facts.silent_fraction);
    append_availability("clipped_fraction", facts.clipped_fraction);
    append_availability("stereo_correlation", facts.stereo_correlation);
    append_availability("tail_growth_db", facts.tail_growth_db, tail_reason);
    out << "}}"
        << ",\"rules\":{\"forbid_non_finite\":"
        << (pulp::audio::GateRules{}.forbid_non_finite ? "true" : "false")
        << ",\"forbid_silence\":" << (pulp::audio::GateRules{}.forbid_silence ? "true" : "false")
        << ",\"max_true_peak_dbtp\":0,\"max_dc\":0.01,\"max_tail_growth_db\":0"
        << ",\"max_clipped_fraction\":0.001}"
        << ",\"findings\":[";
    bool first_finding = true;
    for (const auto& finding : verdict.findings) {
        if (!first_finding)
            out << ',';
        first_finding = false;
        out << "{\"code\":" << gate_json_string(finding.code)
            << ",\"sentence\":" << gate_json_string(finding.sentence)
            << ",\"next_action\":" << gate_json_string(finding.next_action)
            << ",\"at_seconds\":" << gate_json_number(finding.at_seconds) << '}';
    }
    out << "]"
        << ",\"available\":" << (unavailable ? "false" : "true")
        << ",\"passed\":" << (verdict.pass && !unavailable ? "true" : "false")
        << ",\"exit_code\":" << exit_code << ",\"reason\":" << gate_json_string(reason)
        << ",\"outcome\":{\"status\":"
        << gate_json_string(unavailable    ? "refused"
                            : verdict.pass ? "passed"
                                           : "failed")
        << ",\"available\":" << (unavailable ? "false" : "true")
        << ",\"passed\":" << (verdict.pass && !unavailable ? "true" : "false")
        << ",\"exit_code\":" << exit_code << ",\"reason\":" << gate_json_string(reason) << "}}";
    std::cout << out.str() << "\n";
    return exit_code;
}

// ── doctor ───────────────────────────────────────────────────────────────

bool parse_double(const std::string& s, double& out) {
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end != s.c_str() + s.size()) return false;
    out = v;
    return true;
}

// Strict controls distinguish a real zero from empty or underflowed values.
bool parse_strict_finite_double(const std::string& s, double& out) {
    if (s.empty())
        return false;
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
                if (token.empty() || !parse_strict_finite_double(token, hz) || hz < 0)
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
            if (!parse_strict_finite_double(value, samples))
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

int run_file_latency(const std::vector<std::string>& args) {
    const bool json = std::find(args.begin(), args.end(), "--json") != args.end();
    std::string file, reference, policy = "delayed-null";
    std::optional<int> reported, expected, maximum, marker, intrinsic;
    int tolerance = 0;

    const auto emit = [&](audio::LatencyEvidence evidence) {
        // A pair of files cannot say whether a host query was stable while rendering.
        evidence.report_status = reported ? audio::LatencyReportStatus::available
                                          : audio::LatencyReportStatus::unsupported;
        evidence.reported_samples = reported;
        evidence.tolerance_samples = tolerance;
        if (expected) {
            audio::apply_expected_samples(evidence, *expected, tolerance);
            // File pairs carry a caller's report. They cannot establish a
            // previous value or show what a host actually queried.
            if (reported && evidence.measured_samples &&
                evidence.measurement_status == audio::LatencyMeasurementStatus::match &&
                evidence.contract_outcome == audio::LatencyContractOutcome::violated) {
                evidence.reason =
                    "Latency report outside the expected range in samples (measured " +
                    std::to_string(*evidence.measured_samples) + ", supplied " +
                    std::to_string(*reported) + ", expected " + std::to_string(*expected) +
                    ", tolerance " + std::to_string(tolerance) + ")";
            }
        }
        const int code = evidence.contract_outcome == audio::LatencyContractOutcome::satisfied ? 0
                         : evidence.contract_outcome == audio::LatencyContractOutcome::violated
                             ? 1
                             : kExitCannotMeasure;
        if (!json)
            std::cout << audio::latency_evidence_summary(evidence) << "\n";
        auto root = choc::json::parse(audio::latency_evidence_to_json(evidence));
        root.setMember("report_source", reported ? "caller" : "none");
        root.setMember("file", pulp::cli::fsutil::display_input_name(file, false));
        root.setMember("reference", pulp::cli::fsutil::display_input_name(reference, false));
        if (evidence.policy == audio::LatencyPolicy::marker_offset) {
            constexpr auto assumption =
                "The first output onset must be the only one and must be the marker response. "
                "Exclude unrelated transients.";
            root.setMember("marker_assumption", assumption);
            if (!json)
                std::cout << assumption << "\n";
            root.setMember("input_marker_frame", marker.value_or(0));
            root.setMember("intrinsic_response_offset", intrinsic.value_or(0));
        } else if (maximum && evidence.policy == audio::LatencyPolicy::delayed_passthrough_null) {
            root.setMember("max_delay_samples", *maximum);
        }

        auto status = choc::value::createObject("Availability");
        const auto mark = [&](const char* key, const std::string& reason) {
            status.setMember(key, reading_status(root.hasObjectMember(key), reason));
        };
        mark("measured_samples", evidence.reason);
        mark("delta_samples", "Both a report and a measured delay are required");
        mark("reported_samples", "Supply --reported-samples from a host or plug-in");
        mark("final_reported_samples", "Offline files cannot establish the final host report");
        mark("expected_samples", "No independent --latency-expect supplied");
        mark("tolerance_samples", "");
        mark("max_delay_samples", evidence.policy == audio::LatencyPolicy::delayed_passthrough_null
                                      ? "The capture could not be sized for a search"
                                      : "Only a delayed-null search has a delay limit");
        mark("input_marker_frame", "Only marker mode uses an input marker");
        mark("intrinsic_response_offset", "Only marker mode subtracts an intrinsic response");
        const bool onset = evidence.policy == audio::LatencyPolicy::marker_offset;
        mark("null_depth_db", onset ? "Marker mode checks onset only" : evidence.reason);
        mark("ambiguity_margin_db",
             onset ? "Marker mode does not sweep delays" : "No competing delay could be scored");
        root.setMember("availability", status);
        return finish_measurement(root, code, evidence.reason, json);
    };
    const auto refuse = [&](const std::string& reason) {
        audio::LatencyEvidence evidence;
        if (policy == "marker")
            evidence.policy = audio::LatencyPolicy::marker_offset;
        else if (policy == "delayed-null")
            evidence.policy = audio::LatencyPolicy::delayed_passthrough_null;
        evidence.contract_outcome = audio::LatencyContractOutcome::inconclusive;
        evidence.measurement_status = audio::LatencyMeasurementStatus::not_measurable;
        evidence.reason = reason;
        return emit(evidence);
    };

    std::set<std::string> seen;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& flag = args[i];
        if (!flag.empty() && flag.front() != '-' && file.empty()) {
            file = flag;
            continue;
        }
        if (!seen.insert(flag).second)
            return refuse("Duplicate option: " + flag);
        if (flag == "--latency" || flag == "--json")
            continue;
        if (i + 1 == args.size() || args[i + 1].empty() || args[i + 1].starts_with("--"))
            return refuse("Missing latency option value: " + flag);
        const auto& value = args[++i];
        if (flag == "--reference")
            reference = value;
        else if (flag == "--latency-policy")
            policy = value;
        else {
            int count = 0;
            if (!parse_nonnegative_int(value, count))
                return refuse(flag + " needs a nonnegative integer sample count");
            if (flag == "--reported-samples")
                reported = count;
            else if (flag == "--latency-expect")
                expected = count;
            else if (flag == "--latency-tolerance")
                tolerance = count;
            else if (flag == "--latency-max-delay")
                maximum = count;
            else if (flag == "--latency-marker")
                marker = count;
            else if (flag == "--latency-intrinsic")
                intrinsic = count;
            else
                return refuse("Unsupported latency option: " + flag);
        }
    }
    if (!seen.contains("--latency"))
        return refuse("Use --latency with a reported delay or latency options");
    if (reference.empty() || file.empty())
        return refuse("Pass a captured output and --reference dry.wav");
    if (policy != "marker" && policy != "delayed-null")
        return refuse("Choose --latency-policy delayed-null or marker");
    if (policy == "marker" && maximum)
        return refuse("--latency-max-delay applies to delayed-null only");
    if (policy == "delayed-null" && (marker || intrinsic))
        return refuse("Use --latency-policy marker with --latency-marker or --latency-intrinsic");

    // Hold two decoded files and two contiguous buffers. Bound each file
    // before allocation, including in marker mode where no search is run.
    std::string issue;
    pulp::audio::WavDecodeLimits limits;
    limits.max_output_bytes = 64u * 1024u * 1024u;
    limits.refuse_truncated = true;
    const auto admit = [&](const pulp::audio::AudioFileInfo& info) {
        if (pulp::audio::wav_decode_admits(info, limits))
            return true;
        issue = info.truncated ? "is truncated. Supply the complete WAV"
                               : "exceeds 64 MiB decoded or 64 channels. Use a smaller WAV";
        return false;
    };
    const auto dry = decode(reference, &issue, admit);
    if (!dry)
        return refuse("Reference " + issue);
    const auto wet = decode(file, &issue, admit);
    if (!wet)
        return refuse("Output " + issue);
    const auto channels = dry->view().num_channels();
    const auto frames = dry->view().num_samples();
    if (dry->sample_rate <= 0 || dry->sample_rate != wet->sample_rate ||
        channels != wet->view().num_channels() || !channels || frames != wet->view().num_samples())
        return refuse("Match sample rates, channels and frame counts before checking latency");

    if (policy == "delayed-null") {
        // Search the widest affordable default interval. Never silently
        // narrow a range that the caller specified.
        const auto fits_budget = [&](std::size_t delay) {
            constexpr std::uint64_t kMaxComparisons = std::uint64_t{1} << 31;
            return frames - delay <= kMaxComparisons / channels / (delay + 1);
        };
        if (!maximum && frames >= 67) {
            auto limit = std::min<std::size_t>({8192, frames / 2, frames - 64});
            while (limit > 3 && !fits_budget(limit))
                --limit;
            maximum = static_cast<int>(limit);
        }
        // Keep at least four candidate delays with a common scoring interval.
        if (!maximum || *maximum < 3 || frames < static_cast<std::size_t>(*maximum) + 64)
            return refuse("Reserve at least 3 samples for the search and 64 for comparison");
        if (*maximum > 65536 || !fits_budget(*maximum))
            return refuse("Use a shorter capture or reduce --latency-max-delay (maximum 65536)");
    }
    pulp::audio::Buffer<float> input(channels, frames), output(channels, frames);
    for (std::size_t ch = 0; ch < channels; ++ch) {
        const auto& in = dry->data.channels[ch];
        const auto& out = wet->data.channels[ch];
        std::copy(in.begin(), in.end(), input.channel(ch).begin());
        std::copy(out.begin(), out.end(), output.channel(ch).begin());
    }
    if (policy == "marker") {
        audio::MarkerOffsetOptions options;
        options.input_marker_frame = marker.value_or(0);
        options.require_unique_output_onset = true;
        options.intrinsic_response_offset = intrinsic.value_or(0);
        options.tolerance_samples = tolerance;
        return emit(audio::measure_marker_offset(input, output, reported, options));
    }
    audio::DelayedNullOptions options;
    options.require_full_capture = true;
    options.max_delay_samples = *maximum;
    options.tolerance_samples = tolerance;
    return emit(audio::measure_delayed_passthrough(input, output, reported, options));
}

int run_aliasing_or_sidebands(const std::vector<std::string>& args) {
    bool do_aliasing = false;
    bool do_sidebands = false;
    // Detect JSON before parsing so malformed options still get typed output.
    bool json_output = std::find(args.begin(), args.end(), "--json") != args.end();
    const bool requested_aliasing = std::find(args.begin(), args.end(), "--aliasing") != args.end();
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
        const bool sideband_family =
            (do_sidebands || requested_sidebands) && !(do_aliasing || requested_aliasing);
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
            if (!parse_strict_finite_double(value, fundamental) || fundamental <= 0.0)
                return refuse("--fundamental must be a finite positive frequency in Hz");
        } else if (flag == "--carrier") {
            if (!parse_strict_finite_double(value, carrier) || carrier <= 0.0)
                return refuse("--carrier must be a finite positive frequency in Hz");
        } else if (flag == "--modulation") {
            if (!parse_strict_finite_double(value, modulation) || modulation < 0.0)
                return refuse("--modulation must be a finite nonnegative frequency in Hz");
        } else if (flag == "--max-alias-hz") {
            if (!parse_strict_finite_double(value, max_alias_hz) || max_alias_hz <= 0.0)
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
    const std::set<std::string> aliasing_options{"--fundamental",  "--harmonics", "--max-alias-hz",
                                                 "--max-alias-db", "--channel",   "--offset",
                                                 "--length"};
    const std::set<std::string> sideband_options{"--carrier",    "--modulation",      "--max-order",
                                                 "--fft-length", "--max-residual-db", "--channel",
                                                 "--offset"};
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
    auto decoded = decode(file, &decode_reason, {}, true);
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
            report = pulp::test::audio::measure_aliasing(view, fundamental, decoded->sample_rate,
                                                         options);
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
        const int code = (unresolved || threshold_below_floor || model_limited) ? kExitCannotMeasure
                                                                                : (passed ? 0 : 1);
        const std::string reason =
            unresolved
                ? "An in-band alias landing is unresolved; inspect components"
                : (threshold_below_floor
                       ? "--max-alias-db is below the supported detection floor"
                       : (model_limited
                              ? "Residual noise exceeds the modeled alias limit; increase "
                                "--harmonics "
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
                          << " Hz: no resolved in-band alias peak (residual " << report.noise_db
                          << " dBc, detection floor " << report.detection_floor_db << " dBc)\n";
            } else {
                std::cout << "Aliasing @ " << report.fundamental_hz << " Hz: worst in-band "
                          << report.worst_alias_db << " dBc at " << report.worst_alias_hz
                          << " Hz (limit " << max_alias_db << " dBc)\n";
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
        report = pulp::test::audio::measure_modulation_sidebands(view, carrier, modulation,
                                                                 decoded->sample_rate, options);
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
                  << " dBc, residual " << report.residual_db << " dBc (limit " << max_residual_db
                  << " dBc)\n";
    }
    return finish_measurement(root, code, reason, json_output);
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
        if (!limit.has_value())
            return;
        const bool passed = reading.available && reading.value.has_value() &&
                            (is_min ? *reading.value >= *limit : *reading.value <= *limit);
        if (reading.available && !passed)
            failed = true;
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
    const bool has_measurement =
        measurement.sample_rate > 0.0 || measurement.channels > 0 || measurement.frames > 0;
    if (has_measurement) {
        root.setMember("sample_rate", measurement.sample_rate);
        root.setMember("channels", static_cast<std::int64_t>(measurement.channels));
        root.setMember("frames", static_cast<std::int64_t>(measurement.frames));
        root.setMember("duration_seconds", measurement.duration_seconds);
        root.setMember("padded_frames", static_cast<std::int64_t>(measurement.padded_frames));
    }
    root.setMember("padding_policy", measurement.padding_policy);
    root.setMember("methodology",
                   "MultiChannelMeter measures BS.1770 gated integrated loudness. "
                   "LRA estimates the 95th minus 10th percentile in 0.01 LU bins. "
                   "Its relative gate is 20 LU below the loudness of the mean linear energy "
                   "of 3 s windows at or above -70 LUFS. "
                   "True peak uses an 8-phase 129-tap filter. Sample peak uses real frames. "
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
    availability.setMember("sample_peak_dbfs",
                           reading_status(measurement.sample_peak_reading.available,
                                          safe_reason(measurement.sample_peak_reading.reason)));
    availability.setMember("integrated_lufs",
                           reading_status(measurement.integrated_lufs.available,
                                          safe_reason(measurement.integrated_lufs.reason)));
    availability.setMember("lra_lu", reading_status(measurement.lra_lu.available,
                                                    safe_reason(measurement.lra_lu.reason)));
    availability.setMember("true_peak_dbtp",
                           reading_status(measurement.true_peak_dbtp.available,
                                          safe_reason(measurement.true_peak_dbtp.reason)));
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
    auto decode_limits = pulp::audio::as_wav_decode_limits(pulp::audio::DecodeLimits{});
    decode_limits.refuse_truncated = true;
    const auto decoded = decode(file, &decode_error, [&](const pulp::audio::AudioFileInfo& info) {
        if (pulp::audio::wav_decode_admits(info, decode_limits))
            return true;
        if (info.truncated) {
            decode_error = "audio file is truncated: " + file +
                           " declares more frames than are present; "
                           "loudness validation requires the complete WAV";
        } else if (info.num_frames > decode_limits.max_frames) {
            decode_error = "audio file exceeds " + std::to_string(decode_limits.max_frames) +
                           " frames: " + file;
        } else {
            decode_error = "audio file exceeds decode limits: " + file;
        }
        return false;
    });
    if (!decoded) {
        if (decode_error.empty())
            decode_error = "could not decode audio file: " + file;
        return loudness_refusal(file, limits, decode_error, json_output);
    }

    const auto measurement = pulp::cli::audio::measure_loudness(decoded->data);
    const auto limits_result = loudness_limits_json(measurement, limits);
    const bool available = measurement.integrated_lufs.available && measurement.lra_lu.available &&
                           measurement.true_peak_dbtp.available;
    const int exit_code = available ? (limits_result.failed ? 1 : 0) : kExitCannotMeasure;
    std::string reason;
    if (!available) {
        for (const auto* reading :
             {&measurement.integrated_lufs, &measurement.lra_lu, &measurement.true_peak_dbtp}) {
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
            std::cout << "  Integrated: unavailable — " << measurement.integrated_lufs.reason
                      << "\n";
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
    if (std::find(args.begin(), args.end(), "--latency") != args.end())
        return run_file_latency(args);
    const auto loudness_option = [](const std::string& value) {
        return value == "--loudness" || value == "--integrated-lufs-min" ||
               value == "--integrated-lufs-max" || value == "--lra-max" ||
               value == "--true-peak-max";
    };
    if (std::any_of(args.begin(), args.end(), loudness_option))
        return run_loudness(args);
    if (std::find(args.begin(), args.end(), "--phase") != args.end())
        return run_phase(args);
    if (std::find(args.begin(), args.end(), "--aliasing") != args.end() ||
        std::find(args.begin(), args.end(), "--sidebands") != args.end())
        return run_aliasing_or_sidebands(args);
    // Keep latency options without their selector on the typed refusal path.
    if (std::any_of(args.begin(), args.end(), [](const auto& arg) {
            return arg == "--reported-samples" || arg.starts_with("--latency-");
        }))
        return run_file_latency(args);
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
    // A bad argument can precede --json. Always honor the requested output format.
    const bool json = std::find(args.begin(), args.end(), "--json") != args.end();
    std::string reference, candidate, mode = "null";
    auto root = choc::value::createObject("AudioCompare");
    root.setMember("schema_version", 1);
    auto readings = choc::value::createObject("Availability");
    const auto finish = [&](int code, const std::string& reason) {
        const auto status = reading_status(code != kExitCannotMeasure, reason);
        readings.setMember("residual_dbfs", status);
        readings.setMember("worst_channel", status);
        if (mode == "null")
            readings.setMember("worst_frame", status);
        root.setMember("availability", readings);
        return finish_measurement(root, code, reason, json);
    };
    const auto refuse = [&](const std::string& why) {
        if (!json && mode == "null") {
            std::cerr << "Error: " << why << "\n";
            return 1;
        }
        return finish(kExitCannotMeasure, why);
    };
    std::set<std::string> seen;
    double tolerance = -120.0;
    std::optional<std::string> tolerance_token;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& token = args[i];
        if (!token.empty() && token.front() != '-') {
            if (reference.empty())
                reference = token;
            else if (candidate.empty())
                candidate = token;
            else
                return refuse("Pass exactly two WAV files, reference then candidate");
            continue;
        }
        if (!seen.insert(token).second)
            return refuse("Duplicate option: " + token);
        if (token == "--json")
            continue;
        if (token != "--mode" && token != "--tolerance")
            return refuse("Unknown compare option: " + token);
        if (i + 1 == args.size() || args[i + 1].starts_with("--"))
            return refuse(token + " requires a value");
        const auto& value = args[++i];
        if (token == "--mode") {
            if (value != "null" && value != "spectral")
                return refuse("--mode must be null or spectral");
            mode = value;
        } else {
            tolerance_token = value;
        }
    }
    if (tolerance_token) {
        if (!parse_strict_finite_double(*tolerance_token, tolerance))
            return refuse("--tolerance must be a finite dBFS number");
    }
    if (mode == "spectral" && !seen.contains("--tolerance"))
        tolerance = -60.0;
    root.setMember("method", mode);
    root.setMember("tolerance_dbfs", tolerance);
    if (reference.empty() || candidate.empty())
        return refuse("Pass two WAV files, reference then candidate");
    root.setMember("reference", pulp::cli::fsutil::display_input_name(reference, false));
    root.setMember("candidate", pulp::cli::fsutil::display_input_name(candidate, false));

    // Preserve the original human null test, including its shape diagnostics.
    const bool legacy_null = !json && mode == "null";
    if (!legacy_null && (tolerance <= audio::kSilenceFloorDb || tolerance > 0.0))
        return refuse("Use --tolerance greater than -200 and at most 0 dBFS");
    // Check the same open that supplies the samples. A short WAV can otherwise
    // decode to a prefix that exactly matches the other capture.
    auto limits = pulp::audio::as_wav_decode_limits(pulp::audio::DecodeLimits{});
    limits.refuse_truncated = true;
    if (mode == "spectral")
        limits.max_frames = audio::kMaxSpectralComparisonFrames;
    std::string issue = " cannot be decoded. Check it with pulp audio inspect";
    const auto read = [&](const std::string& path) {
        if (legacy_null)
            return decode(path);
        return decode(path, nullptr, [&](const pulp::audio::AudioFileInfo& info) {
            if (pulp::audio::wav_decode_admits(info, limits))
                return true;
            if (info.truncated)
                issue = " is truncated. Supply the complete WAV";
            else if (info.num_frames > limits.max_frames)
                issue = " exceeds " + std::to_string(limits.max_frames) +
                        " frames. Use a shorter capture";
            else
                issue = " exceeds decode limits. Check it with pulp audio inspect";
            return false;
        });
    };
    const auto a = read(reference);
    if (!a)
        return legacy_null ? 1 : refuse("Reference" + issue);
    const auto b = read(candidate);
    if (!b)
        return legacy_null ? 1 : refuse("Candidate" + issue);

    const auto report = [&](bool passed, const std::string& message) {
        if (!json) {
            std::cout << "compare (" << mode << "): " << message << "\n";
            if (passed)
                std::cout << "PASS: " << reference << " matches " << candidate
                          << " within tolerance.\n";
            else
                std::cout << "FAIL: " << reference << " differs from " << candidate << ".\n";
            return passed ? 0 : 1;
        }
        root.setMember("passed", passed);
        return finish(passed ? 0 : 1, passed ? std::string{} : message);
    };
    if (mode == "null") {
        if (!legacy_null && (a->sample_rate <= 0 || a->sample_rate != b->sample_rate ||
                             a->view().num_samples() != b->view().num_samples() ||
                             a->view().num_channels() != b->view().num_channels()))
            return refuse("Match the sample rates, channel counts and frame counts");
        for (const auto* capture : {&*a, &*b})
            for (const auto& channel : capture->data.channels)
                if (std::any_of(channel.begin(), channel.end(),
                                [](float sample) { return !std::isfinite(sample); }))
                    return refuse("Use finite samples in both captures");
        const auto result = audio::compare_null(a->view(), b->view(), tolerance);
        root.setMember("residual_dbfs", result.peak_dbfs);
        root.setMember("worst_channel", static_cast<int>(result.worst_channel));
        root.setMember("worst_frame", static_cast<std::int64_t>(result.worst_frame));
        return report(result.check.passed, result.check.message);
    }

    audio::SpectralComparisonResult result;
    try {
        result = audio::compare_magnitude_spectra(a->view(), b->view(), a->sample_rate,
                                                  b->sample_rate, tolerance);
    } catch (const std::invalid_argument& e) {
        return refuse(e.what());
    }
    root.setMember("frames", static_cast<std::int64_t>(a->view().num_samples()));
    root.setMember("sample_rate", a->sample_rate);
    root.setMember("fft_length", static_cast<std::int64_t>(result.fft_length));
    auto channels = choc::value::createEmptyArray();
    for (const auto& channel : result.channels) {
        auto item = reading_status(channel.available, channel.reason);
        auto status = choc::value::createObject("Availability");
        status.setMember("magnitude_difference_dbfs",
                         reading_status(channel.available, channel.reason));
        item.setMember("availability", status);
        if (channel.available)
            item.setMember("magnitude_difference_dbfs", channel.magnitude_difference_dbfs);
        channels.addArrayElement(item);
    }
    root.setMember("channels", channels);
    if (!result.available)
        return refuse(result.reason);
    root.setMember("residual_dbfs", result.worst_difference_dbfs);
    root.setMember("worst_channel", static_cast<int>(result.worst_channel));
    std::ostringstream message;
    message << "magnitude RMS difference " << result.worst_difference_dbfs << " dBFS on channel "
            << result.worst_channel << " must be below " << tolerance << " dBFS";
    return report(result.passed, message.str());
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
        (verb == "list" || verb == "summarize" || verb == "gate" || verb == "doctor" ||
         verb == "compare" || verb == "assert")) {
        print_validate_usage();
        return 0;
    }
    if (verb == "list")
        return run_discovery_list(tail);
    if (verb == "summarize") return run_summarize(tail);
    if (verb == "gate")
        return run_gate(tail);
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
