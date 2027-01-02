// Shell-out coverage for the built-in key/tempo analysis command.

#include "test_cli_migrated_binary.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <choc/text/choc_JSON.h>
#include <pulp/audio/audio_file.hpp>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <numbers>
#include <string_view>
#include <system_error>
#include <vector>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

using namespace pulp_test_cli;
namespace fs = std::filesystem;

namespace {

std::string_view named_row(std::string_view rows, std::string_view indentation,
                           std::string_view name) {
    const std::string marker =
        "\n" + std::string(indentation) + "- name: " + std::string(name) + "\n";
    const auto start = rows.find(marker);
    if (start == std::string_view::npos)
        return {};
    const auto end =
        rows.find("\n" + std::string(indentation) + "- name: ", start + marker.size() - 1);
    return rows.substr(start + 1, end == std::string_view::npos ? end : end - start - 1);
}

bool audio_inventory_has_bound_summaries(std::string_view yaml) {
    const auto audio = named_row(yaml, "  ", "audio");
    const auto analyze = named_row(audio, "      ", "analyze");
    const auto gate = named_row(audio, "      ", "validate gate");
    return !audio.empty() &&
           analyze.find("summary: \"CLI-only key and tempo estimate") != std::string_view::npos &&
           gate.find("summary: \"CLI-only offline WAV file gate") != std::string_view::npos;
}

fs::path write_analysis_fixture() {
    auto path = unique_temp_dir("pulp-audio-analyze");
    path += ".wav";
    pulp::audio::AudioFileData data;
    data.sample_rate = 48000;
    data.channels.resize(1);
    auto& channel = data.channels.front();
    constexpr std::size_t program_frames = 12u * 48000u;
    channel.resize(16u * data.sample_rate, 0.0f);
    constexpr double pi = std::numbers::pi;
    constexpr double c = 48000.0 * 11.0 / 2048.0;
    constexpr double e = 48000.0 * 14.0 / 2048.0;
    constexpr double g = 48000.0 * 17.0 / 2048.0;
    for (std::size_t frame = 0; frame < program_frames; ++frame) {
        const auto t = static_cast<double>(frame) / data.sample_rate;
        // A periodic decay makes the scheduled 120 BPM attack audible to the
        // onset detector while keeping the C-major pitch grid in each beat.
        const auto envelope = std::exp(-8.0 * static_cast<double>(frame % 24000u) / 24000.0);
        float value = static_cast<float>(envelope * (0.15 * std::sin(2.0 * pi * c * t) +
                                                     0.15 * std::sin(2.0 * pi * e * t) +
                                                     0.15 * std::sin(2.0 * pi * g * t)));
        if (frame % 24000u == 0u)
            value += 0.8f;
        channel[frame] = value;
    }
    REQUIRE(pulp::audio::write_wav_file(path.string(), data, pulp::audio::WavBitDepth::Float32));
    return path;
}

fs::path write_silence_fixture() {
    auto path = unique_temp_dir("pulp-audio-analyze-silence");
    path += ".wav";
    fs::remove(path);
    pulp::audio::AudioFileData data;
    data.sample_rate = 48000;
    data.channels.emplace_back(48000, 0.0f);
    REQUIRE(pulp::audio::write_wav_file(path.string(), data, pulp::audio::WavBitDepth::Float32,
                                        pulp::audio::WavReplace::FailIfExists));
    return path;
}

fs::path write_truncated_fixture() {
    auto path = unique_temp_dir("pulp-audio-analyze-truncated");
    path += ".wav";
    pulp::audio::AudioFileData data;
    data.sample_rate = 48000;
    data.channels.emplace_back(48000, 0.0f);
    REQUIRE(pulp::audio::write_wav_file(path.string(), data, pulp::audio::WavBitDepth::Float32));
    fs::resize_file(path, fs::file_size(path) - sizeof(float));
    return path;
}

void extend_declared_riff(const fs::path& path) {
    const auto size = static_cast<std::uint32_t>(fs::file_size(path) - 8 + 4096);
    std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
    REQUIRE(stream.is_open());
    stream.seekp(4);
    for (unsigned shift = 0; shift < 32; shift += 8)
        stream.put(static_cast<char>((size >> shift) & 0xffu));
    REQUIRE(stream.good());
}

} // namespace

TEST_CASE("audio analyze help and route are discoverable without a WAV",
          "[cli][shellout][audio-analyze]") {
    require_migrated_cli();
    const auto parent_help = run_migrated_cli({"audio", "--help"});
    REQUIRE(parent_help.exit_code == 0);
    CHECK(parent_help.stdout_output.find("pulp audio analyze <file> [--json]") !=
          std::string::npos);

    const auto help = run_migrated_cli({"audio", "analyze", "--help"});
    REQUIRE(help.exit_code == 0);
    CHECK(help.stdout_output.find("pulp audio analyze <file.wav> [--json]") != std::string::npos);
    CHECK(help.stdout_output.find("pulp.audio.analysis.v1") != std::string::npos);
    CHECK(help.stdout_output.find("Exit 0: complete; 2: unavailable") != std::string::npos);

    const auto unknown = run_migrated_cli({"audio", "analyz", "--help"});
    CHECK(unknown.exit_code == 1);
    CHECK(unknown.stderr_output.find("Unknown audio subcommand") != std::string::npos);
}

TEST_CASE("audio inventory names analyze and gate as CLI-only entries",
          "[cli][audio-analyze][inventory]") {
    const auto yaml = read_file(fs::path(PULP_SOURCE_DIR) / "docs/status/cli-commands.yaml");
    REQUIRE_FALSE(yaml.empty());
    REQUIRE(audio_inventory_has_bound_summaries(yaml));
    CHECK(named_row("\n  - name: audio\n  - name: sdk\n", "  ", "audio") == "  - name: audio");

    auto moved_to_sdk = yaml;
    const std::string analyze_summary = "CLI-only key and tempo estimate";
    const std::string gate_summary = "CLI-only offline WAV file gate";
    const auto analyze_at = moved_to_sdk.find(analyze_summary);
    REQUIRE(analyze_at != std::string::npos);
    const auto analyze_line_at = moved_to_sdk.rfind("        summary:", analyze_at);
    REQUIRE(analyze_line_at != std::string::npos);
    const auto analyze_line_end = moved_to_sdk.find('\n', analyze_line_at);
    REQUIRE(analyze_line_end != std::string::npos);
    const auto moved_summary =
        moved_to_sdk.substr(analyze_line_at, analyze_line_end - analyze_line_at);
    moved_to_sdk.erase(analyze_line_at, analyze_line_end - analyze_line_at + 1);
    const auto sdk_at = moved_to_sdk.find("\n  - name: sdk\n");
    REQUIRE(sdk_at != std::string::npos);
    const auto sdk_summary_at = moved_to_sdk.find("\n    summary:", sdk_at);
    REQUIRE(sdk_summary_at != std::string::npos);
    const auto sdk_summary_end = moved_to_sdk.find('\n', sdk_summary_at + 1);
    REQUIRE(sdk_summary_end != std::string::npos);
    moved_to_sdk.replace(sdk_summary_at + 1, sdk_summary_end - sdk_summary_at - 1,
                         "    " + moved_summary.substr(8));
    CHECK_FALSE(audio_inventory_has_bound_summaries(moved_to_sdk));

    auto swapped = yaml;
    const auto first = swapped.find(analyze_summary);
    const auto second = swapped.find(gate_summary);
    REQUIRE(first != std::string::npos);
    REQUIRE(second != std::string::npos);
    swapped.replace(first, analyze_summary.size(), gate_summary);
    swapped.replace(second, gate_summary.size(), analyze_summary);
    CHECK_FALSE(audio_inventory_has_bound_summaries(swapped));
}

TEST_CASE("audio analyze rejects empty operands before opening a WAV",
          "[cli][shellout][audio-analyze]") {
    require_migrated_cli();
    const auto path = write_analysis_fixture();
    for (const auto& args :
         {std::vector<std::string>{"audio", "analyze", "", path.string(), "--json"},
          std::vector<std::string>{"audio", "analyze", path.string(), "", "--json"}}) {
        const auto run = run_migrated_cli(args);
        REQUIRE(run.exit_code == 2);
        const auto report = choc::json::parse(run.stdout_output);
        CHECK(report["schema"].getString() == "pulp.audio.analysis.v1");
        CHECK_FALSE(report["available"].getBool());
        CHECK_FALSE(report["ok"].getBool());
        CHECK(report["exit_code"].get<int>() == 2);
        CHECK(report["reason"].getString() == "empty input file argument");
        CHECK_FALSE(report.hasObjectMember("frames"));
    }
    fs::remove(path);
}

TEST_CASE("audio analyze reports the typed built-in analysis result",
          "[cli][shellout][audio-analyze]") {
    require_migrated_cli();
    const auto path = write_analysis_fixture();
    const auto run = run_migrated_cli({"audio", "analyze", path.string(), "--json"});
    REQUIRE(run.exit_code == 0);
    const auto report = choc::json::parse(run.stdout_output);
    CHECK(report["schema"].getString() == "pulp.audio.analysis.v1");
    CHECK(report["available"].getBool());
    CHECK(report["ok"].getBool());
    CHECK(report["exit_code"].get<int>() == 0);
    CHECK(report["channels"].get<int>() == 1);
    CHECK(report["sample_rate"].get<int>() == 48000);
    CHECK(report["frames"].get<int>() == 768000);
    CHECK(report["tempo_bpm"].get<double>() == Catch::Approx(120.0).margin(2.0));
    CHECK(report["key_root"].get<int>() == 0);
    CHECK(report["key_mode"].getString() == "major");
    CHECK(report["tempo_confidence"].get<double>() > 0.0);
    CHECK(report["key_confidence"].get<double>() > 0.0);
    CHECK(report["provenance"]["provider_id"].getString() == "builtin.key-tempo-analyzer");
    CHECK(report["provenance"]["package_id"].getString().empty());
    CHECK(report["provenance"]["version"].getString() == "builtin");
    CHECK(report["provenance"]["analysis_id"].getString() == "builtin-key-tempo");
    CHECK(report["provenance"]["backend"].getString() == "builtin");
    fs::remove(path);
}

TEST_CASE("audio analyze refuses missing input with exit 2 and JSON diagnostics",
          "[cli][shellout][audio-analyze]") {
    require_migrated_cli();
    const auto missing = fs::temp_directory_path() / "pulp-audio-analyze-missing.wav";
    const auto run = run_migrated_cli({"audio", "analyze", missing.string(), "--json"});
    CHECK(run.exit_code == 2);
    const auto report = choc::json::parse(run.stdout_output);
    CHECK(report["schema"].getString() == "pulp.audio.analysis.v1");
    CHECK_FALSE(report["available"].getBool());
    CHECK(report["exit_code"].get<int>() == 2);
    CHECK_FALSE(report["reason"].getString().empty());

    const auto bad_option = run_migrated_cli({"audio", "analyze", "--bad", "--json"});
    CHECK(bad_option.exit_code == 2);
    const auto bad_report = choc::json::parse(bad_option.stdout_output);
    CHECK(bad_report["schema"].getString() == "pulp.audio.analysis.v1");
    CHECK_FALSE(bad_report["available"].getBool());
}

TEST_CASE("audio analyze distinguishes decoded silence from invalid input",
          "[cli][shellout][audio-analyze]") {
    require_migrated_cli();
    const auto silence = write_silence_fixture();
    const auto silent_run = run_migrated_cli({"audio", "analyze", silence.string(), "--json"});
    REQUIRE(silent_run.exit_code == 2);
    const auto silent_report = choc::json::parse(silent_run.stdout_output);
    CHECK_FALSE(silent_report["available"].getBool());
    CHECK_FALSE(silent_report["ok"].getBool());
    CHECK(silent_report["exit_code"].get<int>() == 2);
    CHECK(silent_report["sample_rate"].get<int>() == 48000);
    CHECK(silent_report["channels"].get<int>() == 1);
    CHECK(silent_report["frames"].get<int>() == 48000);
    CHECK(silent_report["reason"].getString() ==
          "key or tempo could not be estimated from this file");
    fs::remove(silence);

    const auto truncated = write_truncated_fixture();
    const auto invalid_run = run_migrated_cli({"audio", "analyze", truncated.string(), "--json"});
    REQUIRE(invalid_run.exit_code == 2);
    const auto invalid_report = choc::json::parse(invalid_run.stdout_output);
    CHECK_FALSE(invalid_report["available"].getBool());
    CHECK_FALSE(invalid_report["ok"].getBool());
    CHECK(invalid_report["exit_code"].get<int>() == 2);
    CHECK_FALSE(invalid_report.hasObjectMember("sample_rate"));
    CHECK_FALSE(invalid_report.hasObjectMember("channels"));
    CHECK_FALSE(invalid_report.hasObjectMember("frames"));
    CHECK(invalid_report["reason"].getString().find("could not decode") != std::string::npos);
    fs::remove(truncated);
}

TEST_CASE("audio analyze refuses non-finite samples and incomplete declared envelopes",
          "[cli][shellout][audio-analyze]") {
    require_migrated_cli();
    auto path = write_analysis_fixture();
    auto data = pulp::audio::read_audio_file(path.string());
    REQUIRE(data.has_value());
    data->channels[0].back() = std::numeric_limits<float>::quiet_NaN();
    fs::remove(path);
    REQUIRE(pulp::audio::write_wav_file(path.string(), *data, pulp::audio::WavBitDepth::Float32));
    const auto bad = run_migrated_cli({"audio", "analyze", path.string(), "--json"});
    REQUIRE(bad.exit_code == 2);
    const auto bad_report = choc::json::parse(bad.stdout_output);
    CHECK_FALSE(bad_report["available"].getBool());
    CHECK(bad_report["reason"].getString().find("non-finite") != std::string::npos);
    fs::remove(path);

    path = write_silence_fixture();
    extend_declared_riff(path);
    const auto outer = run_migrated_cli({"audio", "analyze", path.string(), "--json"});
    REQUIRE(outer.exit_code == 2);
    const auto outer_report = choc::json::parse(outer.stdout_output);
    CHECK(outer_report["reason"].getString().find("envelope") != std::string::npos);
    fs::remove(path);
}

TEST_CASE("audio analyze JSON safely represents file bytes and refuses special inputs",
          "[cli][shellout][audio-analyze]") {
    require_migrated_cli();
#if !defined(_WIN32)
    const auto original = write_analysis_fixture();
    const auto named = original.parent_path() / (original.stem().string() + '\a' + ".wav");
    fs::rename(original, named);
    const auto success = run_migrated_cli({"audio", "analyze", named.string(), "--json"});
    REQUIRE(success.exit_code == 0);
    const auto report = choc::json::parse(success.stdout_output);
    CHECK(report["input"].getString().find("<0x07>") != std::string::npos);
    fs::remove(named);
    const auto missing = run_migrated_cli({"audio", "analyze", named.string(), "--json"});
    REQUIRE(missing.exit_code == 2);
    const auto missing_report = choc::json::parse(missing.stdout_output);
    CHECK(missing_report["input"].getString().find("<0x07>") != std::string::npos);

    const auto raw_original = write_analysis_fixture();
    const auto raw_named = raw_original.parent_path() /
                           (raw_original.stem().string() + static_cast<char>(0xff) + ".wav");
    std::error_code rename_error;
    fs::rename(raw_original, raw_named, rename_error);
    if (rename_error) {
        std::cout << "A3_RAW_FILENAME_REFUSED: " << rename_error.message() << '\n';
        fs::remove(raw_original);
        REQUIRE(rename_error == std::errc::illegal_byte_sequence);
    } else {
        std::cout << "A3_RAW_FILENAME_ACCEPTED\n";
        const auto raw_success =
            run_migrated_cli({"audio", "analyze", raw_named.string(), "--json"});
        REQUIRE(raw_success.exit_code == 0);
        const auto raw_report = choc::json::parse(raw_success.stdout_output);
        CHECK(raw_report["input"].getString().find("<0xff>") != std::string::npos);
        fs::remove(raw_named);
        const auto raw_missing =
            run_migrated_cli({"audio", "analyze", raw_named.string(), "--json"});
        REQUIRE(raw_missing.exit_code == 2);
        const auto raw_missing_report = choc::json::parse(raw_missing.stdout_output);
        CHECK(raw_missing_report["input"].getString().find("<0xff>") != std::string::npos);
    }
#endif
}

TEST_CASE("audio analyze refuses a FIFO without waiting", "[cli][shellout][audio-analyze]") {
    require_migrated_cli();
#if !defined(_WIN32)
    const auto fifo = unique_temp_dir("pulp-audio-analyze-fifo");
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    const auto blocked = run_migrated_cli({"audio", "analyze", fifo.string(), "--json"}, 2000);
    CHECK_FALSE(blocked.timed_out);
    CHECK(blocked.exit_code == 2);
    const auto blocked_report = choc::json::parse(blocked.stdout_output);
    CHECK(blocked_report["reason"].getString().find("regular") != std::string::npos);
    fs::remove(fifo);
#endif
}

TEST_CASE("audio analyze refuses a foreign CLI override without launching it",
          "[cli][shellout][audio-analyze][binding]") {
    require_migrated_cli();
    const auto directory = unique_temp_dir("pulp-cli-analyze-foreign");
    fs::create_directories(directory);
    const auto sentinel = directory / "launched.txt";
#if defined(_WIN32)
    const auto marker = directory / "foreign-pulp.cmd";
    write_text(marker, "@echo launched > \"" + sentinel.string() + "\"\r\n");
#else
    const auto marker = directory / "foreign-pulp";
    write_text(marker, "#!/bin/sh\nprintf launched > \"" + sentinel.string() + "\"\n");
    fs::permissions(marker, fs::perms::owner_exec, fs::perm_options::add);
#endif
    {
        ScopedEnvVar override("PULP_CLI_PATH");
        override.set(marker.string());
        const auto result = run_migrated_cli({"audio", "analyze", "--help"});
        REQUIRE(result.exit_code == -1);
        REQUIRE(result.stderr_output.find("PULP_CLI_PATH does not match") != std::string::npos);
    }
    CHECK_FALSE(fs::exists(sentinel));
    fs::remove_all(directory);
}

TEST_CASE("audio analyze refuses a missing configured CLI",
          "[cli][shellout][audio-analyze][binding]") {
    require_migrated_cli();
#if defined(PULP_CLI_BINARY)
    const auto absent = unique_temp_dir("pulp-cli-analyze-absent") / "pulp-cpp";
    const auto binding = inspect_migrated_cli(absent, PULP_CLI_BINARY);
    REQUIRE_FALSE(binding.ready);
    REQUIRE(binding.diagnostic.find("configured pulp CLI is missing") != std::string::npos);
    if (std::getenv("PULP_TEST_MIGRATED_CLI_MISSING_PROBE")) {
        INFO(binding.diagnostic);
        REQUIRE(binding.ready);
    }
#else
    FAIL("PULP_CLI_BINARY is required for this target");
#endif
}
