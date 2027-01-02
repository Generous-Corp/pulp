#include "cmd_audio_analyze.hpp"

#include "audio_cli_wav_input.hpp"
#include "cli_common.hpp"

#include <choc/text/choc_JSON.h>
#include <pulp/audio/audio_file.hpp>
#include <pulp/audio/built_in_key_tempo_analyzer.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr int kUnavailable = 2;

using pulp_cli_audio::display_name;

std::string key_mode_name(pulp::audio::MusicalKeyMode mode) {
    switch (mode) {
    case pulp::audio::MusicalKeyMode::Major:
        return "major";
    case pulp::audio::MusicalKeyMode::Minor:
        return "minor";
    case pulp::audio::MusicalKeyMode::Unknown:
        return "unknown";
    }
    return "unknown";
}

std::string analysis_json(const std::string& file, bool available, bool ok, int exit_code,
                          const std::string& reason, const pulp::audio::AudioFileData* data,
                          const pulp::audio::KeyTempoAnalysisResult* result) {
    auto root = choc::value::createObject("AudioAnalysis");
    root.setMember("schema", "pulp.audio.analysis.v1");
    root.setMember("input", display_name(file));
    root.setMember("available", available);
    root.setMember("ok", ok);
    root.setMember("exit_code", exit_code);
    root.setMember("reason", pulp_cli_audio::safe_text(reason));
    if (data != nullptr) {
        root.setMember("sample_rate", static_cast<std::int64_t>(data->sample_rate));
        root.setMember("channels", static_cast<std::int64_t>(data->num_channels()));
        root.setMember("frames", static_cast<std::int64_t>(data->num_frames()));
    }
    if (result != nullptr) {
        root.setMember("tempo_bpm", result->tempo_bpm);
        root.setMember("tempo_confidence", result->tempo_confidence);
        root.setMember("key_root", result->key_root);
        root.setMember("key_mode", key_mode_name(result->key_mode));
        root.setMember("key_confidence", result->key_confidence);
        auto provenance = choc::value::createObject("AnalyzerProvenance");
        provenance.setMember("provider_id", result->provenance.provider_id);
        provenance.setMember("package_id", result->provenance.package_id);
        provenance.setMember("version", result->provenance.version);
        provenance.setMember("analysis_id", result->provenance.analysis_id);
        provenance.setMember("backend", "builtin");
        root.setMember("provenance", provenance);
    }
    return choc::json::toString(root, false);
}

int refuse(const std::string& file, const std::string& reason, bool json_output) {
    if (json_output)
        std::cout << analysis_json(file, false, false, kUnavailable, reason, nullptr, nullptr)
                  << "\n";
    else
        std::cerr << "Cannot analyze: " << reason << "\n";
    return kUnavailable;
}

} // namespace

int cmd_audio_analyze(const std::vector<std::string>& args) {
    if (args.size() == 1 && (args[0] == "--help" || args[0] == "-h")) {
        std::cout << "Usage: pulp audio analyze <file.wav> [--json]\n"
                     "Estimate key and tempo from one complete finite WAV.\n"
                     "JSON schema: pulp.audio.analysis.v1. Exit 0: complete; 2: unavailable.\n";
        return 0;
    }
    const bool json_output = std::find(args.begin(), args.end(), "--json") != args.end();
    std::string file;
    for (const auto& arg : args) {
        if (arg == "--json") {
            continue;
        }
        if (arg.empty())
            return refuse(file, "empty input file argument", json_output);
        if (!arg.empty() && arg.front() == '-')
            return refuse(file, "unknown option: " + arg, json_output);
        if (file.empty()) {
            file = arg;
            continue;
        }
        return refuse(file, "only one input file is supported", json_output);
    }
    if (file.empty())
        return refuse(file, "an input file is required", json_output);

    std::string read_reason;
    const auto data = pulp_cli_audio::read_wav(file, read_reason);
    if (!data)
        return refuse(file, read_reason, json_output);

    std::vector<const float*> pointers;
    pointers.reserve(data->num_channels());
    for (const auto& channel : data->channels)
        pointers.push_back(channel.data());

    pulp::audio::KeyTempoAnalysisConfig config;
    config.source_sample_rate = static_cast<double>(data->sample_rate);
    config.channels = data->num_channels();
    const auto result = pulp::audio::BuiltInKeyTempoAnalyzer{}.analyze(
        {pointers.data(), pointers.size(), static_cast<std::size_t>(data->num_frames())}, config);
    const int exit_code = result.ok ? 0 : kUnavailable;
    const std::string reason =
        result.ok ? "analysis completed" : "key or tempo could not be estimated from this file";

    if (json_output) {
        std::cout << analysis_json(file, result.ok, result.ok, exit_code, reason, &*data, &result)
                  << "\n";
    } else {
        std::cout << "Audio analysis: " << display_name(file) << "\n"
                  << "  Sample rate: " << data->sample_rate << " Hz\n"
                  << "  Channels: " << data->num_channels() << "\n"
                  << "  Frames: " << data->num_frames() << "\n"
                  << "  Tempo: " << result.tempo_bpm << " BPM\n"
                  << "  Key root: " << result.key_root << " (" << key_mode_name(result.key_mode)
                  << ")\n";
        if (!result.ok)
            std::cerr << "Cannot analyze: " << reason << "\n";
    }
    return exit_code;
}
