// `pulp graph render` and `pulp graph report`: the two offline execution
// commands that prepare a graph and drive it without a device.

#include "cmd_graph_internal.hpp"
#include "graph_stem_publish.hpp"

#include <algorithm>
#include <charconv>
#include <choc/text/choc_JSON.h>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <pulp/audio/audio_file.hpp>
#include <pulp/host/graph_rt_report.hpp>
#include <pulp/host/offline_signal_graph_host.hpp>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace pulp_cli::graph_detail {
namespace {

bool parse_report_int(const std::string& text, int min, int max, int& out) {
    int value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || value < min ||
        value > max)
        return false;
    out = value;
    return true;
}

// Render admission: the input decodes once, through the same bounded probe
// as `graph probe`, and its length bounds the output allocation as well.
constexpr std::uint64_t kRenderMaxFrames = 28800000;       // 10 minutes at 48 kHz
constexpr std::uint64_t kRenderMaxInputSamples = 57600000; // frames x channels
constexpr std::uint64_t kRenderDefaultFrames = 48000;

struct StagedGraphWavs {
    std::filesystem::path directory;
    std::vector<std::filesystem::path> files;

    ~StagedGraphWavs() {
        for (const auto& file : files) {
            std::error_code ignored;
            std::filesystem::remove(file, ignored);
        }
        if (!directory.empty()) {
            std::error_code ignored;
            std::filesystem::remove(directory, ignored);
        }
    }
};

} // namespace

// `pulp graph report`: prepare the graph offline and print the static realtime
// report (declared contracts, latency semantics, and a measured pass) as JSON.
int report_graph(const std::vector<std::string>& args) {
    int sample_rate = 48000;
    int max_block = 512;
    int block = 0;
    int measure_blocks = 16;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const auto& key = args[i];
        if (key == "--json")
            continue;
        int* target = key == "--sample-rate"      ? &sample_rate
                      : key == "--max-block-size" ? &max_block
                      : key == "--block-size"     ? &block
                      : key == "--measure-blocks" ? &measure_blocks
                                                  : nullptr;
        if (target == nullptr) {
            json_error("invalid_option", "unknown report option: " + key);
            return 2;
        }
        const int min = target == &measure_blocks ? 0 : 1;
        const int max = target == &sample_rate ? 768000 : target == &measure_blocks ? 4096 : 16384;
        if (++i == args.size() || !parse_report_int(args[i], min, max, *target)) {
            json_error("invalid_option", key + " requires an integer from " + std::to_string(min) +
                                             " to " + std::to_string(max));
            return 2;
        }
    }
    if (block > max_block) {
        json_error("invalid_option", "--block-size must not exceed --max-block-size");
        return 2;
    }
    pulp::host::SignalGraph graph;
    pulp::host::GraphLoadOptions load_options;
    load_options.load_plugins = false;
    const auto loaded = pulp::host::GraphSerializer::from_file(graph, args[1], load_options);
    if (!loaded.ok) {
        json_error(patch_code(file_load_code(loaded)), loaded.error);
        return 1;
    }
    if (!graph.prepare(static_cast<double>(sample_rate), max_block)) {
        json_error("prepare_failed", "graph preparation failed");
        return 1;
    }
    pulp::host::GraphRtReportOptions report_options;
    report_options.block_size = block;
    auto report = pulp::host::build_graph_rt_report(graph, report_options);
    if (measure_blocks > 0) {
        pulp::host::GraphRtMeasureOptions measure;
        measure.blocks = measure_blocks;
        measure.block_size = report.block_size;
        if (const auto measured = pulp::host::measure_graph_rt_work(graph, measure))
            pulp::host::apply_graph_rt_measurement(report, *measured, report_options);
    }
    std::cout << pulp::host::graph_rt_report_to_json(report) << '\n';
    return 0;
}

std::optional<RenderOptions> parse_render_options(const std::vector<std::string>& args,
                                                  std::string& code, std::string& message) {
    RenderOptions options;
    bool seen_input = false;
    bool seen_output = false;
    bool seen_frames = false;
    bool seen_stems = false;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const auto& key = args[i];
        if (key == "--json")
            continue;
        if (key == "--stems") {
            if (seen_stems) {
                code = "invalid_option";
                message = "--stems may be given only once";
                return std::nullopt;
            }
            seen_stems = true;
            options.stems = true;
            continue;
        }
        bool* seen = key == "--input"    ? &seen_input
                     : key == "--output" ? &seen_output
                     : key == "--frames" ? &seen_frames
                                         : nullptr;
        if (seen == nullptr) {
            code = "invalid_option";
            message = "unknown render option: " + key +
                      " (render accepts --input WAV, --output WAV, --frames N, --stems and --json)";
            return std::nullopt;
        }
        if (*seen) {
            code = "invalid_option";
            message = key + " may be given only once";
            return std::nullopt;
        }
        *seen = true;
        if (++i == args.size() || args[i].empty()) {
            code = key == "--output" ? "missing_output" : "invalid_option";
            message = key == "--output"  ? "--output requires a WAV path"
                      : key == "--input" ? "--input requires a WAV path"
                                         : "--frames requires an integer";
            return std::nullopt;
        }
        if (key == "--input") {
            options.input = args[i];
        } else if (key == "--output") {
            options.output = args[i];
        } else {
            const auto& value = args[i];
            std::uint64_t frames = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), frames);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
                frames < 1 || frames > kRenderMaxFrames) {
                code = "invalid_option";
                message =
                    "--frames requires an integer from 1 to " + std::to_string(kRenderMaxFrames);
                return std::nullopt;
            }
            options.frames = frames;
        }
    }
    if (options.stems && options.output.empty()) {
        code = "missing_output";
        message = "--stems requires --output for the stereo mix WAV";
        return std::nullopt;
    }
    return options;
}

// `pulp graph render`: drive the graph offline with the decoded --input (or
// with silence when the graph has no audio_in node) and report what came out.
int render_graph(pulp::host::SignalGraph& graph,
                 const pulp::host::GraphSerializer::LoadResult& loaded,
                 const RenderOptions& options, bool json) {
    const auto fail = [json](const std::string& code, const std::string& message, int status) {
        if (json)
            json_error(code, message);
        else
            std::cerr << "pulp graph: " << message << '\n';
        return status;
    };
    if (!loaded.missing_plugins.empty() || !loaded.missing_custom_node_types.empty())
        return fail("unresolved_node", "cannot render with unresolved node types", 1);
    int stem_channels = 0;
    if (options.stems) {
        for (const auto& node : graph.nodes()) {
            if (node.type != pulp::host::NodeType::AudioOutput)
                continue;
            if (stem_channels != 0)
                return fail("invalid_stem_layout", "--stems needs exactly one audio_out node", 2);
            stem_channels = node.num_input_ports;
        }
        if (stem_channels < 4 || stem_channels > 16 || (stem_channels % 2) != 0)
            return fail("invalid_stem_layout",
                        "--stems needs one audio_out with 4, 6, ... 16 channels; each stereo "
                        "pair is one track",
                        2);
    }
    const bool has_audio_in =
        std::any_of(graph.nodes().begin(), graph.nodes().end(),
                    [](const auto& node) { return node.type == pulp::host::NodeType::AudioInput; });
    // Without this refusal an audio_in graph renders the host's zero padding
    // and reports success, which reads as a working graph that outputs silence.
    if (has_audio_in && options.input.empty())
        return fail("missing_input",
                    "the graph reads audio from an audio_in node, so render needs a source: pass "
                    "--input file.wav (its sample rate, channel count and length drive the render)",
                    2);
    std::optional<pulp::audio::AudioFileData> input;
    if (!options.input.empty()) {
        input = pulp::audio::read_audio_file(options.input, [](const auto& info) {
            return info.sample_rate >= 8000 && info.sample_rate <= 192000 &&
                   info.num_channels >= 1 && info.num_channels <= 8 && info.num_frames >= 1 &&
                   info.num_frames <= kRenderMaxFrames &&
                   info.num_frames * info.num_channels <= kRenderMaxInputSamples;
        });
        if (!input || input->empty())
            return fail("input_limit",
                        "input must decode to 1..8 channels, 8000..192000 Hz, 1.." +
                            std::to_string(kRenderMaxFrames) + " frames and at most " +
                            std::to_string(kRenderMaxInputSamples) + " samples in total",
                        2);
        for (const auto& channel : input->channels)
            for (const auto sample : channel)
                if (!std::isfinite(sample))
                    return fail("non_finite_input", "input samples must be finite", 2);
    }
    pulp::host::OfflineSignalGraphConfig config;
    if (input) {
        config.sample_rate = static_cast<double>(input->sample_rate);
        config.input_channels = static_cast<int>(input->num_channels());
        config.output_channels = std::max(2, config.input_channels);
    }
    if (options.stems)
        config.output_channels = stem_channels;
    const std::uint64_t frames = options.frames != 0 ? options.frames
                                 : input             ? input->num_frames()
                                                     : kRenderDefaultFrames;
    if (options.stems && frames > kRenderMaxInputSamples / stem_channels)
        return fail("output_limit", "stem render exceeds the output sample limit", 2);
    pulp::host::OfflineSignalGraphHost host(graph);
    if (!host.prepare(config))
        return fail("prepare_failed", "graph preparation failed", 1);
    std::vector<const float*> pointers;
    pulp::host::OfflineSignalGraphOptions render_options;
    render_options.frame_count = frames;
    if (input) {
        for (const auto& channel : input->channels)
            pointers.push_back(channel.data());
        render_options.input = {pointers.data(), pointers.size(),
                                static_cast<std::size_t>(input->num_frames())};
    }
    const auto rendered = host.render(render_options);
    if (!rendered.ok)
        return fail("render_failed", "offline render failed", 1);
    float peak = 0.0f;
    for (std::size_t channel = 0; channel < rendered.audio.num_channels(); ++channel)
        for (const auto sample : rendered.audio.channel(channel)) {
            if (!std::isfinite(sample))
                return fail("non_finite_output", "the graph produced non-finite samples", 1);
            peak = std::max(peak, std::abs(sample));
        }
    const auto sample_rate = static_cast<std::int64_t>(config.sample_rate);
    std::vector<std::string> stem_paths;
    float mix_peak = 0.0f;
    if (options.stems) {
        if (rendered.audio.num_channels() != static_cast<std::size_t>(stem_channels))
            return fail("render_failed", "stem render returned the wrong channel count", 1);
        const std::filesystem::path mix_path(options.output);
        for (int track = 0; track < stem_channels / 2; ++track) {
            const auto stem_path = mix_path.parent_path() / (mix_path.stem().string() + ".stem-" +
                                                             std::to_string(track + 1) + ".wav");
            stem_paths.push_back(stem_path.string());
        }
        // Refuse existing destinations before creating any output. Each write
        // also uses FailIfExists so a late new file cannot be overwritten.
        for (const auto& path : stem_paths) {
            std::error_code error;
            const auto status = std::filesystem::symlink_status(path, error);
            if (error && error != std::errc::no_such_file_or_directory)
                return fail("output_failed", "could not inspect stem destination", 1);
            if (status.type() != std::filesystem::file_type::not_found)
                return fail("output_exists", "stem destination already exists: " + path, 2);
        }
        {
            std::error_code error;
            const auto status = std::filesystem::symlink_status(mix_path, error);
            if (error && error != std::errc::no_such_file_or_directory)
                return fail("output_failed", "could not inspect mix destination", 1);
            if (status.type() != std::filesystem::file_type::not_found)
                return fail("output_exists", "mix destination already exists", 2);
        }

        pulp::audio::AudioFileData mix;
        mix.sample_rate = static_cast<std::uint32_t>(sample_rate);
        mix.channels.resize(2, std::vector<float>(static_cast<std::size_t>(frames), 0.0f));
        for (std::size_t frame = 0; frame < static_cast<std::size_t>(frames); ++frame)
            for (int channel = 0; channel < 2; ++channel) {
                float sum = 0.0f;
                for (int track = 0; track < stem_channels / 2; ++track)
                    sum += rendered.audio.channel(
                        static_cast<std::size_t>(track * 2 + channel))[frame];
                if (!std::isfinite(sum))
                    return fail("non_finite_output", "the stem sum produced non-finite samples", 1);
                mix.channels[static_cast<std::size_t>(channel)][frame] = sum;
                mix_peak = std::max(mix_peak, std::abs(sum));
            }

        StagedGraphWavs staging;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 16; ++attempt) {
            const auto candidate =
                mix_path.parent_path() /
                (".pulp-graph-stems-" + std::to_string(stamp) + "-" + std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(candidate, error)) {
                staging.directory = candidate;
                break;
            }
            if (error && error != std::errc::file_exists)
                return fail("output_failed", "could not create private stem staging directory", 1);
        }
        if (staging.directory.empty())
            return fail("output_failed", "could not reserve private stem staging directory", 1);
        std::error_code permission_error;
        std::filesystem::permissions(staging.directory, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, permission_error);
        if (permission_error)
            return fail("output_failed", "could not protect private stem staging directory", 1);

        std::vector<std::pair<std::filesystem::path, std::filesystem::path>> publications;
        for (std::size_t track = 0; track < stem_paths.size(); ++track) {
            pulp::audio::AudioFileData stem;
            stem.sample_rate = mix.sample_rate;
            for (std::size_t channel = 0; channel < 2; ++channel) {
                const auto samples = rendered.audio.channel(track * 2 + channel);
                stem.channels.emplace_back(samples.begin(), samples.end());
            }
            const auto staged =
                staging.directory / std::filesystem::path(stem_paths[track]).filename();
            staging.files.push_back(staged);
            if (!pulp::audio::write_wav_file(staged.string(), stem,
                                             pulp::audio::WavBitDepth::Float32,
                                             pulp::audio::WavReplace::FailIfExists))
                return fail("output_failed", "could not write stem WAV output", 1);
            publications.emplace_back(staged, stem_paths[track]);
        }
        const auto staged_mix = staging.directory / mix_path.filename();
        staging.files.push_back(staged_mix);
        if (!pulp::audio::write_wav_file(staged_mix.string(), mix,
                                         pulp::audio::WavBitDepth::Float32,
                                         pulp::audio::WavReplace::FailIfExists))
            return fail("output_failed", "could not write mix WAV output", 1);
        publications.emplace_back(staged_mix, mix_path);
        const auto published = publish_staged_graph_wavs(publications, [&](std::size_t index) {
#if PULP_CLI_GRAPH_STEM_TEST_HOOKS
            // Test-only interleaving: create a valid competing mix after both stems link.
            if (index + 1 == stem_paths.size())
                if (const char* source = std::getenv("PULP_GRAPH_STEM_TEST_MIX_SOURCE")) {
                    std::error_code ignored;
                    std::filesystem::copy_file(source, mix_path,
                                               std::filesystem::copy_options::none, ignored);
                }
#else
            (void)index;
#endif
        });
        if (published.error) {
            const bool exists = published.error == std::errc::file_exists;
            const char* code = exists ? "output_exists" : "output_failed";
            const char* message = "could not publish all WAV outputs without replacement";
            if (json) {
                auto result = choc::value::createObject("GraphRenderError");
                result.addMember("valid", false);
                result.addMember("complete", false);
                result.addMember("code", code);
                result.addMember("message", message);
                auto paths = choc::value::createEmptyArray();
                for (std::size_t index = 0; index < published.published_count; ++index)
                    paths.addArrayElement(publications[index].second.string());
                result.addMember("published_paths", std::move(paths));
                result.addMember("failed_destination", published.failed_destination.string());
                std::cout << choc::json::toString(result) << '\n';
            } else {
                std::cerr << "pulp graph: " << message << "; published paths:";
                if (published.published_count == 0)
                    std::cerr << " none";
                for (std::size_t index = 0; index < published.published_count; ++index)
                    std::cerr << ' '
                              << choc::json::getEscapedQuotedString(
                                     publications[index].second.string());
                std::cerr << "; failed destination: "
                          << choc::json::getEscapedQuotedString(
                                 published.failed_destination.string())
                          << '\n';
            }
            return exists ? 2 : 1;
        }
    } else if (!options.output.empty()) {
        pulp::audio::AudioFileData file;
        file.sample_rate = static_cast<std::uint32_t>(sample_rate);
        for (std::size_t channel = 0; channel < rendered.audio.num_channels(); ++channel) {
            const auto samples = rendered.audio.channel(channel);
            file.channels.emplace_back(samples.begin(), samples.end());
        }
        if (!pulp::audio::write_wav_file(options.output, file, pulp::audio::WavBitDepth::Float32))
            return fail("output_failed", "could not write WAV output", 1);
    }
    if (json) {
        auto result = choc::value::createObject("GraphRender");
        result.addMember("valid", true);
        result.addMember("complete", true);
        result.addMember("code", patch_code(Code::Ok));
        result.addMember("frames", static_cast<std::int64_t>(frames));
        result.addMember("sample_rate", sample_rate);
        result.addMember("channels", static_cast<std::int64_t>(
                                         options.stems ? 2 : rendered.audio.num_channels()));
        result.addMember("blocks", static_cast<std::int64_t>(rendered.blocks_rendered));
        result.addMember("peak", static_cast<double>(peak));
        if (options.stems) {
            result.addMember("raw_channels",
                             static_cast<std::int64_t>(rendered.audio.num_channels()));
            result.addMember("mix_peak", static_cast<double>(mix_peak));
            result.addMember("output", options.output);
            auto paths = choc::value::createEmptyArray();
            for (const auto& path : stem_paths)
                paths.addArrayElement(path);
            result.addMember("stems", std::move(paths));
        }
        std::cout << choc::json::toString(result) << '\n';
    } else {
        std::cout << "rendered " << frames << " frames at " << sample_rate << " Hz in "
                  << rendered.blocks_rendered << " blocks (peak " << peak << ")";
        if (options.stems)
            std::cout << ", mix peak " << mix_peak << ", wrote " << stem_paths.size()
                      << " stems and mix " << options.output;
        std::cout << '\n';
    }
    return 0;
}

} // namespace pulp_cli::graph_detail
