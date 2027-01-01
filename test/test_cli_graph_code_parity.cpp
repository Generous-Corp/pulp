// The CLI `graph --json` code for a graph or notation file is the C++
// GraphPatchDiagnostic code name for the same file. Each row feeds one input to
// the C++ loader and to the shipped CLI and requires the same spelling, so a
// renamed or rewritten code in either place fails here.

#include "../tools/cli/graph_stem_publish.hpp"
#include "test_cli_shellout_helpers.hpp"

#include <catch2/catch_test_macros.hpp>
#include <choc/text/choc_JSON.h>
#include <pulp/audio/audio_file.hpp>
#include <pulp/host/graph_history.hpp>
#include <pulp/host/graph_patch.hpp>
#include <pulp/host/graph_serializer.hpp>
#include <pulp/host/signal_graph_runtime.hpp>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace pulp_test_cli;
using Code = pulp::host::GraphPatchDiagnostic::Code;

namespace {

struct Row {
    const char* name;
    const char* file; // file name, extension selects notation vs saved graph
    const char* text; // nullptr: the file is not created
    Code expected;
};

constexpr const char* kGoodPat = "# flow 1\n"
                                 "input : pulp/audio_in\n"
                                 "out : pulp/audio_out\n"
                                 "input.audio >> out.audio\n";

constexpr const char* kFlow2Pat =
    "# flow 2\n"
    "analysis : pulp/spectral_analysis (fft 256, hop 64, channels 1, rate 48000)\n"
    "in : pulp/audio_in (channels 1)\n"
    "out : pulp/audio_out (channels 1)\n"
    "pass : pulp/spectral_stage (fft 256, hop 64, channels 1, rate 48000, kind identity)\n"
    "synthesis : pulp/spectral_synthesis (fft 256, hop 64, channels 1, rate 48000)\n"
    "analysis.frames >> pass.frames_in\n"
    "in.audio >> analysis.audio\n"
    "pass.frames_out >> synthesis.frames\n"
    "synthesis.audio >> out.audio\n";

const std::vector<Row>& rows() {
    static const std::vector<Row> table{
        {"valid notation", "ok.pat", kGoodPat, Code::Ok},
        {"malformed notation", "syntax.pat", "this is not notation\n", Code::SyntaxError},
        {"unknown port", "port.pat",
         "# flow 1\ninput : pulp/audio_in\nout : pulp/audio_out\ninput.typo >> out.audio\n",
         Code::UnknownPort},
        {"midi port alias", "midi-alias.pat",
         "# flow 1\nkeys : pulp/midi_in\nsink : pulp/midi_out\nkeys.midi >> sink.midi\n", Code::Ok},
        {"midi alias without a midi port", "midi-alias-refused.pat",
         "# flow 1\ninput : pulp/audio_in\nout : pulp/audio_out\ninput.midi >> out.audio\n",
         Code::UnknownPort},
        {"unsupported contract", "contract.pat",
         "# flow 1\ninput : pulp/audio_in\nx : pulp/does_not_exist\ninput.audio >> x.audio\n",
         Code::UnsupportedContract},
        {"flow 2 spectral notation", "flow2.pat", kFlow2Pat, Code::Ok},
        {"flow 2 missing sample rate", "flow2-rate.pat",
         "# flow 2\na : pulp/spectral_analysis (fft 256, hop 64, channels 1)\n", Code::SyntaxError},
        {"flow 2 mismatched sample rate", "flow2-mismatch.pat",
         "# flow 2\na : pulp/spectral_analysis (fft 256, hop 64, channels 1, rate 48000)\n"
         "s : pulp/spectral_synthesis (fft 256, hop 64, channels 1, rate 44100)\n",
         Code::SampleRateMismatch},
        {"flow 2 unsupported channel layout", "flow2-layout.pat",
         "# flow 2\nin : pulp/audio_in (channels 17)\n", Code::UnsupportedChannelLayout},
        {"flow 2 mask payload", "flow2-mask.pat",
         "# flow 2\np : pulp/spectral_stage (fft 256, hop 64, channels 1, rate 48000, kind mask)\n",
         Code::UnsupportedContract},
        {"bad json", "bad.pulpgraph", "{broken", Code::InvalidDocument},
        {"invalid document", "doc.pulpgraph", R"({"format_version":1,"nodes":5})",
         Code::InvalidDocument},
        {"missing file", "missing.pulpgraph", nullptr, Code::FileUnreadable},
        {"missing notation file", "missing.pat", nullptr, Code::FileUnreadable},
    };
    return table;
}

std::string cli_code(const ProcessResult& result) {
    return std::string(choc::json::parse(result.stdout_output)["code"].getString());
}

} // namespace

TEST_CASE("graph CLI --json codes equal the C++ diagnostic code names",
          "[cli][shellout][graph][parity]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-code-parity");
    fs::create_directories(dir);
    for (const auto& row : rows()) {
        DYNAMIC_SECTION(row.name) {
            const auto path = dir / row.file;
            if (row.text) {
                std::ofstream(path, std::ios::binary) << row.text;
            }
            const auto cpp = pulp::host::load_graph_patch_file(path);
            REQUIRE(cpp.diagnostic.code == row.expected);
            const std::string name = pulp::host::graph_patch_code_name(cpp.diagnostic.code);

            for (const std::string op : {"validate", "inspect"}) {
                const auto cli = run_pulp({"graph", op, path.string(), "--json"});
                INFO(op << ": " << cli.stdout_output << cli.stderr_output);
                // Notation files are strict for every operation. Saved graphs
                // are strict for validate only; inspect uses the tolerant
                // loader, which accepts documents the strict loader refuses
                // for contract reasons, so only the shared failure classes
                // below are compared there.
                const bool notation = path.extension() == ".pat";
                if (op == "inspect" && !notation && row.expected != Code::InvalidDocument &&
                    row.expected != Code::FileUnreadable)
                    continue;
                if (row.expected == Code::Ok) {
                    REQUIRE(cli.exit_code == 0);
                    if (op == "validate")
                        REQUIRE(cli_code(cli) == name);
                    continue;
                }
                REQUIRE(cli.exit_code == 1);
                REQUIRE(cli_code(cli) == name);
            }
        }
    }
}

TEST_CASE("graph CLI success code and fmt use the C++ spelling", "[cli][shellout][graph][parity]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-code-parity-ok");
    fs::create_directories(dir);
    const auto path = dir / "ok.pat";
    std::ofstream(path, std::ios::binary) << kGoodPat;
    const std::string ok = pulp::host::graph_patch_code_name(Code::Ok);
    REQUIRE(ok == "Ok");
    const auto validate = run_pulp({"graph", "validate", path.string(), "--json"});
    REQUIRE(validate.exit_code == 0);
    REQUIRE(cli_code(validate) == ok);
    const auto fmt = run_pulp({"graph", "fmt", path.string(), "--json"});
    REQUIRE(fmt.exit_code == 0);
    REQUIRE(cli_code(fmt) == ok);

    // fmt on a saved document prints the same typed result.
    const auto saved = dir / "ok.pulpgraph";
    pulp::host::SignalGraph graph;
    const auto in = graph.add_input_node(1, "Input");
    const auto gain = graph.add_gain_node("Gain");
    const auto out = graph.add_output_node(1, "Output");
    REQUIRE(graph.connect(in, 0, gain, 0));
    REQUIRE(graph.connect(gain, 0, out, 0));
    std::ofstream(saved, std::ios::binary) << pulp::host::GraphSerializer::to_saved_document(graph);
    const auto fmt_doc = run_pulp({"graph", "fmt", saved.string(), "--json"});
    REQUIRE(fmt_doc.exit_code == 0);
    REQUIRE(cli_code(fmt_doc) == ok);
}

TEST_CASE("graph render writes two stereo stems whose sum is the mix",
          "[cli][shellout][graph][stems]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-stems");
    fs::create_directories(dir);
    pulp::host::SignalGraph graph;
    const auto input = graph.add_input_node(4, "tracks");
    const auto output = graph.add_output_node(4, "stereo pairs");
    REQUIRE(input != 0);
    REQUIRE(output != 0);
    for (int channel = 0; channel < 4; ++channel)
        REQUIRE(graph.connect(input, channel, output, channel));
    const auto patch = dir / "two-tracks.pulpgraph";
    std::ofstream(patch, std::ios::binary) << pulp::host::GraphSerializer::to_json(graph);

    pulp::audio::AudioFileData source;
    source.sample_rate = 48000;
    source.channels.resize(4, std::vector<float>(128));
    for (std::size_t frame = 0; frame < 128; ++frame) {
        source.channels[0][frame] = 0.10f + static_cast<float>(frame) * 0.0001f;
        source.channels[1][frame] = -0.08f;
        source.channels[2][frame] = -0.03f;
        source.channels[3][frame] = 0.05f + static_cast<float>(frame) * 0.0002f;
    }
    const auto input_wav = dir / "tracks.wav";
    REQUIRE(
        pulp::audio::write_wav_file(input_wav.string(), source, pulp::audio::WavBitDepth::Float32));
    const auto mix_path = dir / "mix.wav";
    const auto rendered =
        run_pulp({"graph", "render", patch.string(), "--input", input_wav.string(), "--output",
                  mix_path.string(), "--stems", "--json"});
    INFO(rendered.stdout_output << rendered.stderr_output);
    REQUIRE(rendered.exit_code == 0);
    REQUIRE(rendered.stderr_output.empty());
    const auto report = choc::json::parse(rendered.stdout_output);
    REQUIRE(report["complete"].getBool());
    REQUIRE(report["output"].getString() == mix_path.string());
    REQUIRE(report["channels"].getInt64() == 2);
    REQUIRE(report["raw_channels"].getInt64() == 4);
    REQUIRE(report["stems"].size() == 2);
    const auto first_path = std::string(report["stems"][std::uint32_t{0}].getString());
    const auto second_path = std::string(report["stems"][std::uint32_t{1}].getString());
    REQUIRE(first_path == (dir / "mix.stem-1.wav").string());
    REQUIRE(second_path == (dir / "mix.stem-2.wav").string());
    const auto mix = pulp::audio::read_audio_file(mix_path.string());
    const auto first = pulp::audio::read_audio_file(first_path);
    const auto second = pulp::audio::read_audio_file(second_path);
    REQUIRE(mix);
    REQUIRE(first);
    REQUIRE(second);
    REQUIRE(mix->num_channels() == 2);
    REQUIRE(report["channels"].getInt64() == static_cast<std::int64_t>(mix->num_channels()));
    REQUIRE(first->num_channels() == 2);
    REQUIRE(second->num_channels() == 2);
    REQUIRE(mix->num_frames() == 128);
    REQUIRE(first->num_frames() == 128);
    REQUIRE(second->num_frames() == 128);
    for (std::size_t frame = 0; frame < 128; ++frame)
        for (std::size_t channel = 0; channel < 2; ++channel) {
            REQUIRE(std::abs(first->channels[channel][frame] - source.channels[channel][frame]) <
                    1.0e-6f);
            REQUIRE(std::abs(second->channels[channel][frame] -
                             source.channels[channel + 2][frame]) < 1.0e-6f);
            REQUIRE(std::abs(mix->channels[channel][frame] - first->channels[channel][frame] -
                             second->channels[channel][frame]) < 1.0e-6f);
        }
    // Negative controls: omitting track two or swapping the two track names
    // cannot satisfy the expected track identity and sum.
    REQUIRE(std::abs(mix->channels[0][0] - first->channels[0][0]) > 0.01f);
    REQUIRE(std::abs(first->channels[0][0] - source.channels[2][0]) > 0.01f);

    const auto exists = run_pulp({"graph", "render", patch.string(), "--input", input_wav.string(),
                                  "--output", mix_path.string(), "--stems", "--json"});
    REQUIRE(exists.exit_code == 2);
    REQUIRE(cli_code(exists) == "output_exists");
    const auto kept_mix = pulp::audio::read_audio_file(mix_path.string());
    REQUIRE(kept_mix);
    REQUIRE(kept_mix->channels[0] == mix->channels[0]);
    REQUIRE(kept_mix->channels[1] == mix->channels[1]);

    const auto omitted = run_pulp(
        {"graph", "render", patch.string(), "--input", input_wav.string(), "--stems", "--json"});
    REQUIRE(omitted.exit_code == 2);
    REQUIRE(cli_code(omitted) == "missing_output");
    pulp::host::SignalGraph wrong;
    REQUIRE(wrong.add_output_node(3, "odd channels") != 0);
    const auto wrong_patch = dir / "wrong.pulpgraph";
    std::ofstream(wrong_patch, std::ios::binary) << pulp::host::GraphSerializer::to_json(wrong);
    const auto held_path = dir / "held.wav";
    std::ofstream(held_path, std::ios::binary) << "preserve this file";
    const auto refused = run_pulp({"graph", "render", wrong_patch.string(), "--output",
                                   held_path.string(), "--stems", "--json"});
    REQUIRE(refused.exit_code == 2);
    REQUIRE(cli_code(refused) == "invalid_stem_layout");
    std::ifstream held(held_path, std::ios::binary);
    std::string held_text;
    std::getline(held, held_text);
    REQUIRE(held_text == "preserve this file");
    REQUIRE_FALSE(fs::exists(dir / "held.stem-1.wav"));
}

TEST_CASE("graph stems refuses each unsupported limit, layout and existing mix",
          "[cli][shellout][graph][stems]") {
    INFO("configured CLI: " << pulp_binary());
    REQUIRE(fs::is_regular_file(pulp_binary()));
    const auto dir = unique_temp_dir("pulp-graph-stem-refusals");
    fs::create_directories(dir);
    pulp::host::SignalGraph graph;
    const auto input = graph.add_input_node(4, "tracks");
    const auto output = graph.add_output_node(4, "stereo pairs");
    REQUIRE(input != 0);
    REQUIRE(output != 0);
    for (int channel = 0; channel < 4; ++channel)
        REQUIRE(graph.connect(input, channel, output, channel));
    const auto patch = dir / "four-channels.pulpgraph";
    std::ofstream(patch, std::ios::binary) << pulp::host::GraphSerializer::to_json(graph);
    pulp::audio::AudioFileData source;
    source.sample_rate = 48000;
    source.channels.resize(4, std::vector<float>(1, 0.1f));
    const auto input_wav = dir / "one-frame.wav";
    REQUIRE(
        pulp::audio::write_wav_file(input_wav.string(), source, pulp::audio::WavBitDepth::Float32));

    SECTION("sample cap refuses before rendering") {
        const auto mix = dir / "limit.wav";
        const auto result =
            run_pulp({"graph", "render", patch.string(), "--input", input_wav.string(), "--output",
                      mix.string(), "--frames", "14400001", "--stems", "--json"});
        INFO(result.stdout_output << result.stderr_output);
        REQUIRE(result.exit_code == 2);
        REQUIRE(result.stderr_output.empty());
        REQUIRE(cli_code(result) == "output_limit");
        REQUIRE_FALSE(fs::exists(mix));
        REQUIRE_FALSE(fs::exists(dir / "limit.stem-1.wav"));
    }
    SECTION("two audio outputs refuse") {
        pulp::host::SignalGraph two;
        REQUIRE(two.add_output_node(4, "first") != 0);
        REQUIRE(two.add_output_node(4, "second") != 0);
        const auto file = dir / "two-outputs.pulpgraph";
        std::ofstream(file, std::ios::binary) << pulp::host::GraphSerializer::to_json(two);
        const auto result = run_pulp({"graph", "render", file.string(), "--output",
                                      (dir / "two.wav").string(), "--stems", "--json"});
        INFO(result.stdout_output << result.stderr_output);
        REQUIRE(result.exit_code == 2);
        REQUIRE(result.stderr_output.empty());
        REQUIRE(cli_code(result) == "invalid_stem_layout");
        REQUIRE_FALSE(fs::exists(dir / "two.wav"));
    }
    SECTION("stereo-only output refuses") {
        pulp::host::SignalGraph stereo;
        REQUIRE(stereo.add_output_node(2, "stereo") != 0);
        const auto file = dir / "stereo.pulpgraph";
        std::ofstream(file, std::ios::binary) << pulp::host::GraphSerializer::to_json(stereo);
        const auto result = run_pulp({"graph", "render", file.string(), "--output",
                                      (dir / "stereo.wav").string(), "--stems", "--json"});
        INFO(result.stdout_output << result.stderr_output);
        REQUIRE(result.exit_code == 2);
        REQUIRE(result.stderr_output.empty());
        REQUIRE(cli_code(result) == "invalid_stem_layout");
        REQUIRE_FALSE(fs::exists(dir / "stereo.wav"));
    }
    SECTION("existing mix alone refuses without publishing stems") {
        const auto mix = dir / "mix-only.wav";
        std::ofstream(mix, std::ios::binary) << "preserve mix";
        const auto result =
            run_pulp({"graph", "render", patch.string(), "--input", input_wav.string(), "--output",
                      mix.string(), "--frames", "1", "--stems", "--json"});
        INFO(result.stdout_output << result.stderr_output);
        REQUIRE(result.exit_code == 2);
        REQUIRE(result.stderr_output.empty());
        const auto report = choc::json::parse(result.stdout_output);
        REQUIRE(report["code"].getString() == "output_exists");
        REQUIRE_FALSE(report.hasObjectMember("published_paths"));
        REQUIRE(read_file(mix) == "preserve mix");
        REQUIRE_FALSE(fs::exists(dir / "mix-only.stem-1.wav"));
        REQUIRE_FALSE(fs::exists(dir / "mix-only.stem-2.wav"));
    }
    SECTION("duplicate stems option refuses") {
        const auto mix = dir / "duplicate.wav";
        const auto result = run_pulp({"graph", "render", patch.string(), "--output", mix.string(),
                                      "--stems", "--stems", "--json"});
        INFO(result.stdout_output << result.stderr_output);
        REQUIRE(result.exit_code == 2);
        REQUIRE(result.stderr_output.empty());
        REQUIRE(cli_code(result) == "invalid_option");
        REQUIRE_FALSE(fs::exists(mix));
    }
}

TEST_CASE("graph stems retain raw peak when the stereo mix cancels",
          "[cli][shellout][graph][stems]") {
    INFO("configured CLI: " << pulp_binary());
    REQUIRE(fs::is_regular_file(pulp_binary()));
    const auto dir = unique_temp_dir("pulp-graph-stem-cancellation");
    fs::create_directories(dir);
    pulp::host::SignalGraph graph;
    const auto input = graph.add_input_node(4, "tracks");
    const auto output = graph.add_output_node(4, "stereo pairs");
    for (int channel = 0; channel < 4; ++channel)
        REQUIRE(graph.connect(input, channel, output, channel));
    const auto patch = dir / "cancel.pulpgraph";
    std::ofstream(patch, std::ios::binary) << pulp::host::GraphSerializer::to_json(graph);
    pulp::audio::AudioFileData source;
    source.sample_rate = 48000;
    source.channels = {{0.3f}, {-0.2f}, {-0.3f}, {0.2f}};
    const auto input_wav = dir / "tracks.wav";
    REQUIRE(
        pulp::audio::write_wav_file(input_wav.string(), source, pulp::audio::WavBitDepth::Float32));
    const auto mix_path = dir / "cancel.wav";
    const auto result = run_pulp({"graph", "render", patch.string(), "--input", input_wav.string(),
                                  "--output", mix_path.string(), "--stems", "--json"});
    INFO(result.stdout_output << result.stderr_output);
    REQUIRE(result.exit_code == 0);
    REQUIRE(result.stderr_output.empty());
    const auto report = choc::json::parse(result.stdout_output);
    REQUIRE(std::abs(report["peak"].getFloat64() - 0.3) < 1.0e-6);
    REQUIRE(std::abs(report["mix_peak"].getFloat64()) < 1.0e-6);
    const auto first = pulp::audio::read_audio_file((dir / "cancel.stem-1.wav").string());
    const auto second = pulp::audio::read_audio_file((dir / "cancel.stem-2.wav").string());
    const auto mix = pulp::audio::read_audio_file(mix_path.string());
    REQUIRE(first);
    REQUIRE(second);
    REQUIRE(mix);
    REQUIRE(std::abs(first->channels[0][0]) > 0.29f);
    REQUIRE(std::abs(second->channels[0][0]) > 0.29f);
    REQUIRE(std::abs(mix->channels[0][0]) < 1.0e-6f);
    REQUIRE(std::abs(mix->channels[1][0]) < 1.0e-6f);
}

TEST_CASE("late stem publication collision preserves another writer's replacement",
          "[cli][shellout][graph][stems]") {
    const auto dir = unique_temp_dir("pulp-graph-stem-collision");
    fs::create_directories(dir);
    const auto staged_first = dir / "private-first.wav";
    const auto staged_second = dir / "private-second.wav";
    const auto first = dir / "mix.stem-1.wav";
    const auto second = dir / "mix.stem-2.wav";
    const auto replacement = dir / "replacement.wav";
    std::ofstream(staged_first, std::ios::binary) << "staged first";
    std::ofstream(staged_second, std::ios::binary) << "staged second";
    std::ofstream(replacement, std::ios::binary) << "another writer";
    const auto result = pulp_cli::graph_detail::publish_staged_graph_wavs(
        {{staged_first, first}, {staged_second, second}}, [&](std::size_t index) {
            if (index != 0)
                return;
#ifdef _WIN32
            fs::remove(first);
#endif
            fs::rename(replacement, first);
            std::ofstream(second, std::ios::binary) << "second destination held";
        });
    REQUIRE(result.error == std::errc::file_exists);
    REQUIRE(result.published_count == 1);
    REQUIRE(result.failed_destination == second);
    std::ifstream kept_first(first, std::ios::binary);
    std::ifstream kept_second(second, std::ios::binary);
    std::string first_text;
    std::string second_text;
    std::getline(kept_first, first_text);
    std::getline(kept_second, second_text);
    REQUIRE(first_text == "another writer");
    REQUIRE(second_text == "second destination held");
}

TEST_CASE("graph CLI late mix collision reports partial publication without a false complete set",
          "[cli][shellout][graph][stems]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-late-mix");
    fs::create_directories(dir);
    pulp::host::SignalGraph graph;
    const auto input = graph.add_input_node(4, "tracks");
    const auto output = graph.add_output_node(4, "stereo pairs");
    for (int channel = 0; channel < 4; ++channel)
        REQUIRE(graph.connect(input, channel, output, channel));
    const auto patch = dir / "two-tracks.pulpgraph";
    std::ofstream(patch, std::ios::binary) << pulp::host::GraphSerializer::to_json(graph);
    pulp::audio::AudioFileData source;
    source.sample_rate = 48000;
    source.channels.resize(4, std::vector<float>(128, 0.1f));
    const auto input_wav = dir / "tracks.wav";
    REQUIRE(
        pulp::audio::write_wav_file(input_wav.string(), source, pulp::audio::WavBitDepth::Float32));
    pulp::audio::AudioFileData competing_mix;
    competing_mix.sample_rate = 48000;
    competing_mix.channels.resize(2, std::vector<float>(128, -0.4f));
    const auto competing_path = dir / "competing.wav";
    REQUIRE(pulp::audio::write_wav_file(competing_path.string(), competing_mix,
                                        pulp::audio::WavBitDepth::Float32));
    ScopedEnvVar collision("PULP_GRAPH_STEM_TEST_MIX_SOURCE");
    collision.set(competing_path.string());
    for (const bool json : {true, false}) {
        const auto mix_path = dir / (json ? "json-mix.wav" : "text-mix.wav");
        std::vector<std::string> args{"graph",           "render",           patch.string(),
                                      "--input",         input_wav.string(), "--output",
                                      mix_path.string(), "--stems"};
        if (json)
            args.push_back("--json");
        const auto result = run_pulp(args);
        INFO(result.stdout_output << result.stderr_output);
        REQUIRE(result.exit_code == 2);
        const auto first = dir / (json ? "json-mix.stem-1.wav" : "text-mix.stem-1.wav");
        const auto second = dir / (json ? "json-mix.stem-2.wav" : "text-mix.stem-2.wav");
        if (json) {
            REQUIRE(result.stderr_output.empty());
            const auto report = choc::json::parse(result.stdout_output);
            REQUIRE_FALSE(report["valid"].getBool());
            REQUIRE_FALSE(report["complete"].getBool());
            REQUIRE(report["code"].getString() == "output_exists");
            REQUIRE(report["published_paths"].size() == 2);
            REQUIRE(report["published_paths"][std::uint32_t{0}].getString() == first.string());
            REQUIRE(report["published_paths"][std::uint32_t{1}].getString() == second.string());
            REQUIRE(report["failed_destination"].getString() == mix_path.string());
        } else {
            REQUIRE(result.stdout_output.empty());
            REQUIRE(result.stderr_output.find(first.string()) != std::string::npos);
            REQUIRE(result.stderr_output.find(second.string()) != std::string::npos);
            REQUIRE(result.stderr_output.find(mix_path.string()) != std::string::npos);
            REQUIRE(result.stderr_output.find("failed destination") != std::string::npos);
        }
        REQUIRE(fs::exists(first));
        REQUIRE(fs::exists(second));
        REQUIRE(read_file(mix_path) == read_file(competing_path));
    }
}

TEST_CASE("graph CLI fmt prints the C++ canonical notation for flow 1 and flow 2",
          "[cli][shellout][graph][parity][flow-2]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-fmt-flow2");
    fs::create_directories(dir);
    for (const std::string text : {std::string(kGoodPat), std::string(kFlow2Pat)}) {
        INFO(text);
        const auto path = dir / "doc.pat";
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        const auto cpp = pulp::host::load_graph_patch_file(path);
        REQUIRE(cpp);
        const auto formatted = pulp::host::format_graph_patch(*cpp.graph);
        REQUIRE(formatted);
        REQUIRE(formatted.text.substr(0, 8) == text.substr(0, 8));
        const auto cli = run_pulp({"graph", "fmt", path.string(), "--json"});
        INFO(cli.stdout_output << cli.stderr_output);
        REQUIRE(cli.exit_code == 0);
        const auto result = choc::json::parse(cli.stdout_output);
        REQUIRE(std::string(result["notation"].getString()) == formatted.text);
        const auto plain = run_pulp({"graph", "fmt", path.string()});
        REQUIRE(plain.exit_code == 0);
        REQUIRE(plain.stdout_output == formatted.text);
    }
    // A refused flow 2 document reports the same diagnostic through fmt.
    const auto path = dir / "mismatch.pat";
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        << "# flow 2\na : pulp/spectral_analysis (fft 256, hop 64, channels 1, rate 48000)\n"
           "s : pulp/spectral_synthesis (fft 256, hop 64, channels 1, rate 44100)\n";
    const auto cpp = pulp::host::load_graph_patch_file(path);
    REQUIRE(cpp.diagnostic.code == Code::SampleRateMismatch);
    const auto cli = run_pulp({"graph", "fmt", path.string(), "--json"});
    REQUIRE(cli.exit_code == 1);
    REQUIRE(cli.stdout_output == pulp::host::graph_patch_diagnostic_json(cpp.diagnostic) + "\n");
}

TEST_CASE("graph CLI file size and readability codes agree across subcommands",
          "[cli][shellout][graph][parity]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-code-parity-files");
    fs::create_directories(dir);

    // One byte over the serializer limit, sparse so the test writes nothing.
    const auto oversize = dir / "oversize.pulpgraph";
    std::ofstream(oversize, std::ios::binary).close();
    fs::resize_file(oversize, pulp::host::GraphSerializer::max_file_bytes + 1);
    REQUIRE(pulp::host::load_graph_patch_file(oversize).diagnostic.code == Code::ResourceLimit);
    const std::string limit = pulp::host::graph_patch_code_name(Code::ResourceLimit);
    for (const std::string op : {"validate", "inspect", "report"}) {
        const auto cli = run_pulp({"graph", op, oversize.string(), "--json"});
        INFO(op << ": " << cli.stdout_output << cli.stderr_output);
        REQUIRE(cli.exit_code == 1);
        REQUIRE(cli_code(cli) == limit);
    }

    // A path that exists but is not a readable regular file.
    const auto directory = dir / "directory.pulpgraph";
    fs::create_directories(directory);
    REQUIRE(pulp::host::load_graph_patch_file(directory).diagnostic.code == Code::FileUnreadable);
    const std::string unreadable = pulp::host::graph_patch_code_name(Code::FileUnreadable);
    for (const std::string op : {"validate", "inspect"}) {
        const auto cli = run_pulp({"graph", op, directory.string(), "--json"});
        INFO(op << ": " << cli.stdout_output << cli.stderr_output);
        REQUIRE(cli.exit_code == 1);
        REQUIRE(cli_code(cli) == unreadable);
    }

    // The probe names a missing file the same way, keeping graph_file_limit
    // for its own 1 MiB size bound.
    const auto probe = [&](const fs::path& path) {
        return run_pulp({"graph", "probe", path.string(), "--json", "--input",
                         (dir / "in.wav").string(), "--source-node", "source", "--source-port",
                         "audio", "--destination-node", "out", "--destination-port", "audio"});
    };
    const auto missing = probe(dir / "absent.pulpgraph");
    INFO(missing.stdout_output << missing.stderr_output);
    REQUIRE(missing.exit_code == 2);
    REQUIRE(cli_code(missing) == unreadable);
    const auto large = dir / "large.pulpgraph";
    std::ofstream(large, std::ios::binary).close();
    fs::resize_file(large, 1024 * 1024 + 1);
    const auto too_large = probe(large);
    INFO(too_large.stdout_output << too_large.stderr_output);
    REQUIRE(too_large.exit_code == 2);
    REQUIRE(cli_code(too_large) == "graph_file_limit");
    // A file of exactly the bound is read and judged as a document instead.
    fs::resize_file(large, 1024 * 1024);
    const auto at_limit = probe(large);
    INFO(at_limit.stdout_output << at_limit.stderr_output);
    REQUIRE(at_limit.exit_code == 2);
    REQUIRE(cli_code(at_limit) != "graph_file_limit");
    REQUIRE(cli_code(at_limit) != unreadable);
}

namespace {
std::string read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}
} // namespace

TEST_CASE("every CLI graph code the source emits is documented", "[cli][graph][docs]") {
    const std::filesystem::path root = PULP_CLI_SOURCE_ROOT;
    // `pulp graph` is split across these sources; the scan reads all of them.
    std::string source;
    std::string unreadable;
    for (const char* file :
         {"cmd_graph.cpp", "cmd_graph_diff.cpp", "cmd_graph_probe.cpp", "cmd_graph_render.cpp"}) {
        const auto text = read_text(root / "tools/cli" / file);
        if (text.empty())
            unreadable += std::string(file) + " ";
        source += text;
    }
    const auto doc = read_text(root / "docs/reference/cli.md");
    INFO("unreadable graph sources: " << unreadable);
    REQUIRE(unreadable.empty());
    REQUIRE_FALSE(doc.empty());

    // Only the graph section counts: a generic code such as `saved` must not
    // pass because another command documents the same word.
    const auto section_begin = doc.find("\n### graph\n");
    REQUIRE(section_begin != std::string::npos);
    const auto section_end = doc.find("\n### ", section_begin + 1);
    REQUIRE(section_end != std::string::npos);
    const auto graph_doc = doc.substr(section_begin, section_end - section_begin);
    REQUIRE(graph_doc.find("`missing_option`") != std::string::npos);

    std::set<std::string> emitted;
    const std::regex pattern(R"re((?:fail|json_error)\("([A-Za-z_]+)"|code = "([A-Za-z_]+)")re");
    for (std::sregex_iterator it(source.begin(), source.end(), pattern), end; it != end; ++it)
        emitted.insert((*it)[1].matched ? (*it)[1].str() : (*it)[2].str());

    // Control: the scan must see codes this file is known to emit.
    CHECK(emitted.size() >= 20);
    CHECK(emitted.count("prepare_failed") == 1);
    CHECK(emitted.count("unprepared_latency") == 1);
    CHECK(emitted.count("RestoreFailed") == 1);

    // Probe refusal codes are returned from probe_refusal() as string pairs, not
    // through a literal fail("...") call, so scan them separately.
    const auto refusal_begin = source.find("probe_refusal(");
    const auto refusal_end = source.find("\n}\n", refusal_begin);
    REQUIRE(refusal_begin != std::string::npos);
    REQUIRE(refusal_end != std::string::npos);
    const auto refusals = source.substr(refusal_begin, refusal_end - refusal_begin);
    const std::regex refusal_pattern(R"re(return \{"([A-Za-z]+)",)re");
    std::set<std::string> refusal_codes;
    for (std::sregex_iterator it(refusals.begin(), refusals.end(), refusal_pattern), end; it != end;
         ++it)
        refusal_codes.insert((*it)[1].str());
    CHECK(refusal_codes.count("Busy") == 1);
    CHECK(refusal_codes.size() >= 6);
    emitted.insert(refusal_codes.begin(), refusal_codes.end());

    for (const auto& code : emitted) {
        INFO(code);
        CHECK(graph_doc.find("`" + code + "`") != std::string::npos);
    }
}

TEST_CASE("graph diff compares saved documents by logical identity",
          "[cli][shellout][graph][parity]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-diff");
    fs::create_directories(dir);

    pulp::host::SignalGraph graph;
    const auto input = graph.add_input_node(1, "Input");
    const auto gain = graph.add_gain_node("Gain");
    const auto output = graph.add_output_node(1, "Output");
    REQUIRE(graph.connect(input, 0, gain, 0));
    REQUIRE(graph.connect(gain, 0, output, 0));
    const auto before = dir / "before.pulpgraph";
    std::ofstream(before, std::ios::binary)
        << pulp::host::GraphSerializer::to_saved_document(graph);
    const auto legacy = dir / "legacy.pulpgraph";
    std::ofstream(legacy, std::ios::binary)
        << R"({"format_version":5,"nodes":[],"connections":[]})";

    REQUIRE(graph.set_node_gain(gain, 0.5f));
    const auto trim = graph.add_gain_node("Trim");
    REQUIRE(graph.connect(gain, 0, trim, 0));
    const auto after = dir / "after.pulpgraph";
    std::ofstream(after, std::ios::binary) << pulp::host::GraphSerializer::to_saved_document(graph);
    const auto trim_id = pulp::host::GraphSerializer::saved_node_identities(graph).at(trim);

    const auto changed = run_pulp({"graph", "diff", before.string(), after.string(), "--json"});
    INFO(changed.stdout_output << changed.stderr_output);
    REQUIRE(changed.exit_code == 0);
    const auto report = choc::json::parse(changed.stdout_output);
    CHECK(std::string(report["code"].getString()) == "Ok");
    CHECK_FALSE(report["equal"].getBool());
    REQUIRE(report["nodes"]["added"].size() == 1);
    CHECK(std::string(report["nodes"]["added"][0].getString()) == trim_id);
    REQUIRE(report["nodes"]["changed"].size() == 1);
    CHECK(std::string(report["nodes"]["changed"][0]["fields"][0].getString()) == "gain");
    REQUIRE(report["connections"]["added"].size() == 1);

    const auto same = run_pulp({"graph", "diff", before.string(), before.string(), "--json"});
    REQUIRE(same.exit_code == 0);
    CHECK(choc::json::parse(same.stdout_output)["equal"].getBool());

    const auto text = run_pulp({"graph", "diff", before.string(), after.string()});
    REQUIRE(text.exit_code == 0);
    CHECK(text.stdout_output.find("+ node " + trim_id) != std::string::npos);

    // A document without the identity envelope has no authored identity to
    // compare by.
    const auto refused = run_pulp({"graph", "diff", legacy.string(), after.string(), "--json"});
    REQUIRE(refused.exit_code == 1);
    const auto refusal = choc::json::parse(refused.stdout_output);
    CHECK(std::string(refusal["code"].getString()) ==
          pulp::host::graph_patch_code_name(Code::InvalidDocument));
    CHECK(std::string(refusal["refusal"].getString()) == "logical_identity_missing");
    CHECK(std::string(refusal["side"].getString()) == "before");

    const auto missing =
        run_pulp({"graph", "diff", before.string(), (dir / "absent.pulpgraph").string(), "--json"});
    REQUIRE(missing.exit_code == 1);
    CHECK(cli_code(missing) == pulp::host::graph_patch_code_name(Code::FileUnreadable));

    const auto one = run_pulp({"graph", "diff", before.string(), "--json"});
    REQUIRE(one.exit_code == 2);
    CHECK(cli_code(one) == "missing_input");
}

TEST_CASE("graph diff reports a graph event connection by authored identity",
          "[cli][shellout][graph][parity]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-diff-events");
    fs::create_directories(dir);

    pulp::host::SignalGraph graph;
    pulp::host::CustomNodeType type;
    type.type_id = "test.cli.graph-event";
    type.num_input_ports = type.num_output_ports = 1;
    type.process_events = [](auto&, const auto&, int, const pulp::host::CustomNodeEventBlock&) {};
    REQUIRE(graph.register_custom_node_type(type));
    const auto input = graph.add_input_node(1, "Input");
    const auto producer = graph.add_custom_node(type.type_id, 1, "Producer");
    const auto consumer = graph.add_custom_node(type.type_id, 1, "Consumer");
    REQUIRE(graph.connect(input, 0, producer, 0));
    REQUIRE(graph.connect(producer, 0, consumer, 0));
    const auto before = dir / "before.pulpgraph";
    std::ofstream(before, std::ios::binary)
        << pulp::host::GraphSerializer::to_saved_document(graph);
    REQUIRE(graph.connect_graph_event({producer, consumer}) ==
            pulp::host::GraphEventBindingResult::Accepted);
    const auto after = dir / "after.pulpgraph";
    std::ofstream(after, std::ios::binary) << pulp::host::GraphSerializer::to_saved_document(graph);
    const auto ids = pulp::host::GraphSerializer::saved_node_identities(graph);
    const auto key = ids.at(producer) + "[0] => " + ids.at(consumer) + "[0]";

    const auto changed = run_pulp({"graph", "diff", before.string(), after.string(), "--json"});
    INFO(changed.stdout_output << changed.stderr_output);
    REQUIRE(changed.exit_code == 0);
    const auto report = choc::json::parse(changed.stdout_output);
    CHECK_FALSE(report["equal"].getBool());
    REQUIRE(report["event_connections"]["added"].size() == 1);
    CHECK(std::string(report["event_connections"]["added"][0].getString()) == key);
    CHECK(report["sections_changed"].size() == 0);
    CHECK(report["connections"]["added"].size() == 0);

    const auto text = run_pulp({"graph", "diff", after.string(), before.string()});
    REQUIRE(text.exit_code == 0);
    CHECK(text.stdout_output.find("- event connection " + key) != std::string::npos);
}

TEST_CASE("graph save --saved-identity refuses a plain document that loses an edge",
          "[cli][shellout][graph][parity]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-lossy-envelope");
    fs::create_directories(dir);

    pulp::host::SignalGraph graph;
    const auto input = graph.add_input_node(1, "Input");
    const auto gain = graph.add_gain_node("Gain");
    const auto output = graph.add_output_node(1, "Output");
    REQUIRE(graph.connect(input, 0, gain, 0));
    REQUIRE(graph.connect(gain, 0, output, 0));
    const auto document = pulp::host::GraphSerializer::to_json(graph);
    const auto good = dir / "good.pulpgraph";
    std::ofstream(good, std::ios::binary) << document;

    // The tolerant loader skips an edge whose destination does not exist.
    auto lossy_text = document;
    const auto connections = lossy_text.find("\"connections\"");
    REQUIRE(connections != std::string::npos);
    const auto dest = lossy_text.find("\"dest_node\": ", connections);
    REQUIRE(dest != std::string::npos);
    const auto value_end = lossy_text.find_first_of(",\n}", dest + 13);
    lossy_text.replace(dest, value_end - dest, "\"dest_node\": 99");
    const auto lossy = dir / "lossy.pulpgraph";
    std::ofstream(lossy, std::ios::binary) << lossy_text;

    // Control: the intact plain document gains the envelope.
    const auto stamped = dir / "stamped.pulpgraph";
    const auto ok = run_pulp({"graph", "save", good.string(), "--output", stamped.string(),
                              "--saved-identity", "--json"});
    INFO(ok.stdout_output << ok.stderr_output);
    REQUIRE(ok.exit_code == 0);
    CHECK(read_text(stamped).find("identity_schema") != std::string::npos);

    // A plain save keeps its partial-load behaviour.
    const auto plain_out = dir / "plain-out.pulpgraph";
    REQUIRE(run_pulp({"graph", "save", lossy.string(), "--output", plain_out.string()}).exit_code ==
            0);

    const auto refused_out = dir / "refused.pulpgraph";
    const auto refused = run_pulp({"graph", "save", lossy.string(), "--output",
                                   refused_out.string(), "--saved-identity", "--json"});
    INFO(refused.stdout_output << refused.stderr_output);
    REQUIRE(refused.exit_code == 1);
    CHECK(cli_code(refused) == pulp::host::graph_patch_code_name(Code::InvalidDocument));
    CHECK(refused.stdout_output.find("connection_not_restored") != std::string::npos);
    CHECK_FALSE(fs::exists(refused_out));
}

TEST_CASE("graph rewrites refuse a plain document that loses an isolated node",
          "[cli][shellout][graph][parity]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-lossy-node");
    fs::create_directories(dir);

    pulp::host::SignalGraph graph;
    const auto input = graph.add_input_node(1, "Input");
    const auto output = graph.add_output_node(1, "Output");
    REQUIRE(graph.add_control_index_input_node("Index") != 0);
    REQUIRE(graph.connect(input, 0, output, 0));
    const auto document = pulp::host::GraphSerializer::to_json(graph);
    REQUIRE_FALSE(document.empty());
    const auto good = dir / "good.pulpgraph";
    std::ofstream(good, std::ios::binary) << document;

    // A second Control index input record, with no edge: the loader cannot add
    // it (a graph holds one), so only a node-count check can see the loss.
    const auto original = choc::json::parse(document);
    auto root = choc::json::parse(document);
    auto nodes = choc::value::createEmptyArray();
    bool copied = false;
    for (std::uint32_t i = 0; i < original["nodes"].size(); ++i) {
        const auto record = original["nodes"][i];
        nodes.addArrayElement(record);
        if (copied || !record.hasObjectMember("custom"))
            continue;
        auto node = choc::value::createObject("Node");
        for (std::uint32_t m = 0; m < record.size(); ++m) {
            const auto member = record.getObjectMemberAt(m);
            const std::string_view name = member.name;
            if (name == "id")
                node.addMember("id", int64_t{99});
            else if (name == "name")
                node.addMember("name", "Index2");
            else
                node.addMember(member.name, member.value);
        }
        nodes.addArrayElement(node);
        copied = true;
    }
    REQUIRE(copied);
    root.setMember("nodes", nodes);
    const auto lossy = dir / "lossy.pulpgraph";
    std::ofstream(lossy, std::ios::binary) << choc::json::toString(root, true);

    // Control: the intact document still gains the envelope.
    const auto stamped = dir / "stamped.pulpgraph";
    const auto ok = run_pulp({"graph", "save", good.string(), "--output", stamped.string(),
                              "--saved-identity", "--json"});
    INFO(ok.stdout_output << ok.stderr_output);
    REQUIRE(ok.exit_code == 0);
    CHECK(read_text(stamped).find("identity_schema") != std::string::npos);

    const auto refused_out = dir / "refused.pulpgraph";
    const auto refused = run_pulp({"graph", "save", lossy.string(), "--output",
                                   refused_out.string(), "--saved-identity", "--json"});
    INFO(refused.stdout_output << refused.stderr_output);
    REQUIRE(refused.exit_code == 1);
    CHECK(cli_code(refused) == pulp::host::graph_patch_code_name(Code::InvalidDocument));
    CHECK(refused.stdout_output.find("node_not_restored: node record 99") != std::string::npos);
    CHECK_FALSE(fs::exists(refused_out));

    // Every rewrite refuses it, and fmt leaves the file untouched.
    const auto plain_out = dir / "plain-out.pulpgraph";
    const auto plain =
        run_pulp({"graph", "save", lossy.string(), "--output", plain_out.string(), "--json"});
    CHECK(plain.exit_code == 1);
    CHECK(plain.stdout_output.find("node_not_restored") != std::string::npos);
    CHECK_FALSE(fs::exists(plain_out));
    const auto before = read_text(lossy);
    const auto formatted = run_pulp({"graph", "fmt", lossy.string(), "--json"});
    CHECK(formatted.exit_code == 1);
    CHECK(formatted.stdout_output.find("node_not_restored") != std::string::npos);
    CHECK(read_text(lossy) == before);
}

TEST_CASE("graph rewrites migrate a v6 document deterministically and keep v7 IDs",
          "[cli][shellout][graph][parity][identity]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-v7");
    fs::create_directories(dir);
    // A saved-identity v6 document as a pre-v7 writer produced it.
    const std::string legacy_text = R"({
  "format_version": 2,
  "nodes": [
    {"id": 1, "type": "audio_in", "name": "Input", "num_input_ports": 0,
     "num_output_ports": 1, "gain": 1.0},
    {"id": 2, "type": "gain", "name": "Gain", "num_input_ports": 2, "num_output_ports": 2,
     "gain": 0.5}
  ],
  "connections": [
    {"source_node": 1, "source_port": 0, "dest_node": 2, "dest_port": 0, "feedback": false,
     "midi": false, "automation": false}
  ],
  "identity_schema": "pulp.graph.saved-identity.v6",
  "logical_identities": {
    "profile": "pulp.graph.saved-identity.v6",
    "identities": [
      {"id": "node:audio_in:Input:0", "node_id": 1},
      {"id": "node:gain:Gain:0", "node_id": 2}
    ]
  },
  "bindings": {"node:audio_in:Input:0": 1, "node:gain:Gain:0": 2}
})";
    const auto migrated = pulp::host::GraphSerializer::migrate_saved_document(legacy_text);
    INFO(migrated.detail);
    REQUIRE(migrated.ok());

    // fmt rewrites the file as its migration: the same IDs every time.
    std::string first_rewrite;
    for (int run = 0; run < 2; ++run) {
        const auto copy = dir / ("legacy-" + std::to_string(run) + ".pulpgraph");
        std::ofstream(copy, std::ios::binary) << legacy_text;
        const auto rewritten = run_pulp({"graph", "fmt", copy.string(), "--json"});
        INFO(rewritten.stdout_output << rewritten.stderr_output);
        REQUIRE(rewritten.exit_code == 0);
        const auto text = read_text(copy);
        CHECK(text.find("pulp.graph.saved-identity.v7") != std::string::npos);
        // The rewrite normalizes record fields the hand-written fixture
        // omits, so compare which nodes and edges each side names: the IDs
        // must be the migration's.
        const auto against = pulp::host::diff_graph_documents(migrated.document, text);
        INFO(against.detail);
        REQUIRE(against.ok());
        CHECK(against.nodes_added.empty());
        CHECK(against.nodes_removed.empty());
        CHECK(against.connections_added.empty());
        CHECK(against.connections_removed.empty());
        if (run == 0)
            first_rewrite = text;
        else
            CHECK(text == first_rewrite);
    }

    // save --saved-identity stamps a plain document deterministically too.
    const auto plain = dir / "plain.pulpgraph";
    pulp::host::SignalGraph graph;
    REQUIRE(graph.add_gain_node("Gain") != 0);
    std::ofstream(plain, std::ios::binary) << pulp::host::GraphSerializer::to_json(graph);
    std::string stamped;
    for (int run = 0; run < 2; ++run) {
        const auto out = dir / ("stamped-" + std::to_string(run) + ".pulpgraph");
        REQUIRE(run_pulp(
                    {"graph", "save", plain.string(), "--output", out.string(), "--saved-identity"})
                    .exit_code == 0);
        if (run == 0)
            stamped = read_text(out);
        else
            CHECK(read_text(out) == stamped);
    }

    // A v6 and a v7 document are not compared with each other.
    const auto legacy = dir / "legacy-v6.pulpgraph";
    std::ofstream(legacy, std::ios::binary) << legacy_text;
    const auto mixed = run_pulp(
        {"graph", "diff", legacy.string(), (dir / "legacy-0.pulpgraph").string(), "--json"});
    INFO(mixed.stdout_output << mixed.stderr_output);
    CHECK(mixed.exit_code == 1);
    // Control: two v6 documents still diff.
    const auto both_v6 = run_pulp({"graph", "diff", legacy.string(), legacy.string(), "--json"});
    CHECK(both_v6.exit_code == 0);
}

TEST_CASE("graph save and fmt keep the saved-identity envelope that diff reads",
          "[cli][shellout][graph][parity]") {
    if (!fs::exists(pulp_binary()))
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-graph-envelope");
    fs::create_directories(dir);

    pulp::host::SignalGraph graph;
    const auto input = graph.add_input_node(1, "Input");
    const auto gain = graph.add_gain_node("Gain");
    const auto output = graph.add_output_node(1, "Output");
    REQUIRE(graph.connect(input, 0, gain, 0));
    REQUIRE(graph.connect(gain, 0, output, 0));
    const auto plain = dir / "plain.pulpgraph";
    std::ofstream(plain, std::ios::binary) << pulp::host::GraphSerializer::to_json(graph);
    const auto envelope = dir / "envelope.pulpgraph";
    std::ofstream(envelope, std::ios::binary)
        << pulp::host::GraphSerializer::to_saved_document(graph);

    // Two files written only by the CLI can be diffed.
    const auto first = dir / "first.pulpgraph";
    const auto from_plain = run_pulp({"graph", "save", plain.string(), "--output", first.string(),
                                      "--saved-identity", "--json"});
    INFO(from_plain.stdout_output << from_plain.stderr_output);
    REQUIRE(from_plain.exit_code == 0);
    CHECK(read_text(first).find("identity_schema") != std::string::npos);
    const auto second = dir / "second.pulpgraph";
    REQUIRE(run_pulp({"graph", "save", first.string(), "--output", second.string()}).exit_code ==
            0);
    const auto cli_diff = run_pulp({"graph", "diff", first.string(), second.string(), "--json"});
    INFO(cli_diff.stdout_output << cli_diff.stderr_output);
    REQUIRE(cli_diff.exit_code == 0);
    CHECK(choc::json::parse(cli_diff.stdout_output)["equal"].getBool());

    // Control: a plain save of a plain file stays plain, so diff refuses it
    // and names the way to write the envelope.
    const auto still_plain = dir / "still-plain.pulpgraph";
    REQUIRE(
        run_pulp({"graph", "save", plain.string(), "--output", still_plain.string()}).exit_code ==
        0);
    CHECK(read_text(still_plain).find("identity_schema") == std::string::npos);
    const auto refused =
        run_pulp({"graph", "diff", still_plain.string(), first.string(), "--json"});
    REQUIRE(refused.exit_code == 1);
    const auto refusal = choc::json::parse(refused.stdout_output);
    // A simple plain graph keeps an older format, which the inspector
    // refuses by version rather than by the missing envelope.
    const std::string reason(refusal["refusal"].getString());
    CHECK((reason == "logical_identity_missing" || reason == "invalid_format_version"));
    REQUIRE(refusal.hasObjectMember("hint"));
    CHECK(std::string(refusal["hint"].getString()).find("--saved-identity") != std::string::npos);

    // fmt and canonicalize rewrite an envelope document in place and keep it.
    for (const std::string op : {"fmt", "canonicalize"}) {
        INFO(op);
        const auto copy = dir / (op + ".pulpgraph");
        fs::copy_file(envelope, copy, fs::copy_options::overwrite_existing);
        const auto rewritten = run_pulp({"graph", op, copy.string(), "--json"});
        INFO(rewritten.stdout_output << rewritten.stderr_output);
        REQUIRE(rewritten.exit_code == 0);
        CHECK(read_text(copy).find("identity_schema") != std::string::npos);
        const auto same = run_pulp({"graph", "diff", envelope.string(), copy.string(), "--json"});
        INFO(same.stdout_output << same.stderr_output);
        REQUIRE(same.exit_code == 0);
        CHECK(choc::json::parse(same.stdout_output)["equal"].getBool());
        // Byte stable on a second run.
        const auto once = read_text(copy);
        REQUIRE(run_pulp({"graph", op, copy.string()}).exit_code == 0);
        CHECK(read_text(copy) == once);
    }

    // Subgraph records cannot be rewritten without their templates, so the
    // file is refused and left unchanged rather than stripped.
    auto with_records = read_text(envelope);
    const auto brace = with_records.find('{');
    REQUIRE(brace != std::string::npos);
    with_records.insert(brace + 1, R"("subgraphs":[],)");
    const auto records = dir / "records.pulpgraph";
    std::ofstream(records, std::ios::binary) << with_records;
    for (const std::string op : {"fmt", "canonicalize"}) {
        const auto refused_rewrite = run_pulp({"graph", op, records.string(), "--json"});
        INFO(op << ": " << refused_rewrite.stdout_output << refused_rewrite.stderr_output);
        REQUIRE(refused_rewrite.exit_code == 1);
        CHECK(cli_code(refused_rewrite) == "subgraph_records_unsupported");
        CHECK(read_text(records) == with_records);
    }
    const auto saved_records = dir / "records-out.pulpgraph";
    const auto refused_save =
        run_pulp({"graph", "save", records.string(), "--output", saved_records.string(), "--json"});
    REQUIRE(refused_save.exit_code == 1);
    CHECK(cli_code(refused_save) == "subgraph_records_unsupported");
    CHECK_FALSE(fs::exists(saved_records));

    // Subgraph records with no identity envelope are refused too: the
    // inspector reports the missing envelope first, which must not let the
    // rewrite fall through to the plain writer.
    for (const char* text :
         {R"({"format_version":4,"nodes":[],"connections":[],"subgraphs":[]})",
          R"({"format_version":5,"nodes":[],"connections":[],"subgraphs":[]})"}) {
        const auto bare = dir / "records-bare.pulpgraph";
        std::ofstream(bare, std::ios::binary) << text;
        for (const std::string op : {"fmt", "canonicalize"}) {
            const auto refused_bare = run_pulp({"graph", op, bare.string(), "--json"});
            INFO(op << ": " << refused_bare.stdout_output << refused_bare.stderr_output);
            REQUIRE(refused_bare.exit_code == 1);
            CHECK(cli_code(refused_bare) == "subgraph_records_unsupported");
            CHECK(read_text(bare) == text);
        }
        const auto bare_out = dir / "records-bare-out.pulpgraph";
        const auto refused_bare_save =
            run_pulp({"graph", "save", bare.string(), "--output", bare_out.string(), "--json"});
        REQUIRE(refused_bare_save.exit_code == 1);
        CHECK(cli_code(refused_bare_save) == "subgraph_records_unsupported");
        CHECK_FALSE(fs::exists(bare_out));
    }

    // A document the shape preflight refuses (runaway nesting) is refused by
    // the loader under the same bounds; the rewrite helper must not parse it
    // first, so it exits cleanly with the typed document code, file unchanged.
    {
        const std::string deep = R"({"format_version":5,"subgraphs":)" + std::string(200000, '[') +
                                 std::string(200000, ']') + "}";
        const auto deep_path = dir / "deep.pulpgraph";
        std::ofstream(deep_path, std::ios::binary) << deep;
        for (const std::string op : {"fmt", "canonicalize", "save"}) {
            INFO(op);
            std::vector<std::string> argv{"graph", op, deep_path.string(), "--json"};
            if (op == "save") {
                argv.push_back("--output");
                argv.push_back((dir / "deep-out.pulpgraph").string());
            }
            const auto refused_deep = run_pulp(argv);
            INFO(refused_deep.stdout_output << refused_deep.stderr_output);
            REQUIRE(refused_deep.exit_code == 1);
            CHECK(cli_code(refused_deep) != "subgraph_records_unsupported");
            CHECK(read_text(deep_path) == deep);
        }
        CHECK_FALSE(fs::exists(dir / "deep-out.pulpgraph"));
    }

    // A missing input keeps the typed file code on the rewrite path.
    const auto missing = run_pulp({"graph", "fmt", (dir / "absent.pulpgraph").string(), "--json"});
    REQUIRE(missing.exit_code == 1);
    CHECK(cli_code(missing) == pulp::host::graph_patch_code_name(Code::FileUnreadable));
}
