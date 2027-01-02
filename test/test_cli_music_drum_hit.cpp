// Focused shell-out coverage for the source-owned `pulp music drum hit` route.

#include "support/unique_temp_dir.hpp"
#include "test_cli_music_binary.hpp"

#include <catch2/catch_test_macros.hpp>
#include <choc/text/choc_JSON.h>
#include <pulp/audio/audio_file.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace pulp_test_cli;
using namespace pulp_test_cli_music;

TEST_CASE("music drum hit renders a named voice and rejects bad controls", "[cli][music]") {
    INFO("configured CLI: " << music_cli_binary());
    REQUIRE(fs::is_regular_file(music_cli_binary()));

    const auto root = unique_temp_dir("pulp-music-drum-hit");
    fs::create_directories(root);
    const auto output = root / "kick.wav";

    auto rendered =
        run_music({"music", "drum",         "hit",           "--voice",    "kick", "--tone",
                   "0.4",   "--decay",      "0.7",           "--snap",     "0.5",  "--noise",
                   "0.1",   "--pitch-drop", "0.35",          "--velocity", "0.85", "--seconds",
                   "0.02",  "-o",           output.string(), "--json"});
    REQUIRE(rendered.exit_code == 0);
    REQUIRE(rendered.stderr_output.empty());
    const auto result = choc::json::parse(rendered.stdout_output);
    REQUIRE(result.isObject());
    REQUIRE(result["engine"].isString());
    REQUIRE(result["engine"].getString() == "kick.oscillator");
    REQUIRE(result["sample_rate"].isInt());
    REQUIRE(result["sample_rate"].getInt64() == 48000);
    REQUIRE(result["frames"].isInt());
    REQUIRE(result["frames"].getInt64() == 960);
    REQUIRE(result["output"].isString());
    REQUIRE(result["output"].getString() == output.string());
    REQUIRE(result["velocity"].get<double>() == 0.85);
    REQUIRE(fs::is_regular_file(output));
    std::ifstream wav(output, std::ios::binary);
    std::string header(4, '\0');
    wav.read(header.data(), static_cast<std::streamsize>(header.size()));
    REQUIRE(header == "RIFF");

    const auto default_output = root / "default-kick.wav";
    const auto default_hit =
        run_music({"music", "drum", "hit", "--voice", "kick", "--tone", "0.4", "--seconds", "0.02",
                   "-o", default_output.string(), "--json"});
    REQUIRE(default_hit.exit_code == 0);
    REQUIRE(default_hit.stderr_output.empty());
    const auto default_result = choc::json::parse(default_hit.stdout_output);
    REQUIRE(default_result["velocity"].get<double>() == 0.85);
    const auto default_audio = pulp::audio::read_audio_file(default_output.string());
    REQUIRE(default_audio.has_value());
    REQUIRE(default_audio->sample_rate == 48000);
    REQUIRE(default_audio->num_channels() == 1);
    REQUIRE(default_audio->num_frames() == 960);
    const auto& samples = default_audio->channels.front();
    REQUIRE(std::all_of(samples.begin(), samples.end(),
                        [](float sample) { return std::isfinite(sample); }));
    const auto peak = std::max_element(samples.begin(), samples.end(), [](float left, float right) {
        return std::abs(left) < std::abs(right);
    });
    REQUIRE(peak != samples.end());
    REQUIRE(std::abs(*peak) > 0.0f);
    REQUIRE(std::abs(*peak) < 0.9f);

    const auto engine_alias = run_music({"music", "drum", "hit", "--engine", "kick", "--seconds",
                                         "0.01", "-o", (root / "engine-alias.wav").string()});
    REQUIRE(engine_alias.exit_code == 0);
    REQUIRE(fs::is_regular_file(root / "engine-alias.wav"));

    const auto unknown = run_music(
        {"music", "drum", "hit", "--engine", "missing", "-o", (root / "missing.wav").string()});
    REQUIRE(unknown.exit_code == 2);
    REQUIRE(unknown.stderr_output.find("unknown engine") != std::string::npos);

    const auto invalid = run_music({"music", "drum", "hit", "--engine", "kick.oscillator", "--tone",
                                    "1.5", "-o", (root / "invalid.wav").string()});
    REQUIRE(invalid.exit_code == 2);
    REQUIRE(invalid.stderr_output.find("--tone must be 0..1") != std::string::npos);

    const auto duplicate_json =
        run_music({"music", "drum", "hit", "--engine", "kick.oscillator", "-o",
                   (root / "duplicate.wav").string(), "--json", "--json"});
    REQUIRE(duplicate_json.exit_code == 2);
    REQUIRE(duplicate_json.stderr_output.find("duplicate option --json") != std::string::npos);

    const auto unsupported = run_music({"music", "drum", "hit", "--engine", "hat", "--pitch-drop",
                                        "0.5", "-o", (root / "unsupported.wav").string()});
    REQUIRE(unsupported.exit_code == 2);
    REQUIRE(unsupported.stderr_output.find("unsupported") != std::string::npos);

    const auto clap = run_music({"music", "drum", "hit", "--voice", "clap", "--seconds", "0.01",
                                 "-o", (root / "clap.wav").string()});
    REQUIRE(clap.exit_code == 0);
    REQUIRE(fs::is_regular_file(root / "clap.wav"));

    const auto unmapped = run_music({"music", "drum", "hit", "--engine", "fm2", "--tone", "0.5",
                                     "-o", (root / "unmapped.wav").string()});
    REQUIRE(unmapped.exit_code == 2);
    REQUIRE(unmapped.stderr_output.find("unsupported") != std::string::npos);

    const auto both_selectors = run_music({"music", "drum", "hit", "--voice", "kick", "--engine",
                                           "kick.oscillator", "-o", (root / "both.wav").string()});
    REQUIRE(both_selectors.exit_code == 2);
    REQUIRE(both_selectors.stderr_output.find("choose exactly one") != std::string::npos);

    const auto identical_selectors =
        run_music({"music", "drum", "hit", "--voice", "kick.oscillator", "--engine",
                   "kick.oscillator", "-o", (root / "identical.wav").string()});
    REQUIRE(identical_selectors.exit_code == 2);
    REQUIRE(identical_selectors.stderr_output.find("choose exactly one") != std::string::npos);

    const auto neither_selector =
        run_music({"music", "drum", "hit", "-o", (root / "neither.wav").string()});
    REQUIRE(neither_selector.exit_code == 2);
    REQUIRE(neither_selector.stderr_output.find("--engine or --voice is required") !=
            std::string::npos);

    const auto empty_output = run_music({"music", "drum", "hit", "--voice", "kick", "-o", ""});
    REQUIRE(empty_output.exit_code == 2);
    REQUIRE(empty_output.stderr_output.find("output path must not be empty") != std::string::npos);

    const auto held_output = root / "held.wav";
    write_text(held_output, "keep this output");
    const auto held =
        run_music({"music", "drum", "hit", "--engine", "dx7.msfa", "-o", held_output.string()});
    REQUIRE(held.exit_code == 2);
    REQUIRE(held.stderr_output.find("unavailable") != std::string::npos);
    REQUIRE(read_file(held_output) == "keep this output");
}

TEST_CASE("music help names the drum hit command", "[cli][music]") {
    INFO("configured CLI: " << music_cli_binary());
    REQUIRE(fs::is_regular_file(music_cli_binary()));
    const auto result = run_music({"music", "--help"});
    REQUIRE(result.exit_code == 0);
    REQUIRE(result.stdout_output.find("drum hit") != std::string::npos);
    REQUIRE(result.stdout_output.find("--voice <id-or-alias> | --engine <id-or-alias>") !=
            std::string::npos);
}

TEST_CASE("music drum hit controls match engine support", "[cli][music]") {
    INFO("configured CLI: " << music_cli_binary());
    REQUIRE(fs::is_regular_file(music_cli_binary()));

    static constexpr std::array flags{"--tone", "--decay", "--snap", "--noise", "--pitch-drop"};
    constexpr std::array all{true, true, true, true, true};
    constexpr std::array without_pitch_drop{true, true, true, true, false};
    constexpr std::array none{false, false, false, false, false};
    struct Engine {
        const char* id;
        std::array<bool, flags.size()> supports;
    };
    constexpr Engine engines[]{
        {"kick.oscillator", all},
        {"kick.resonant", without_pitch_drop},
        {"kick.circuit", without_pitch_drop},
        {"snare", all},
        {"hat", without_pitch_drop},
        {"clap", without_pitch_drop},
        {"tom.generic", all},
        {"tom.simmons", all},
        {"cymbal.comb", none},
        {"membrane.modal", none},
        {"string.karplus-strong", none},
        {"zap.cz", none},
        {"fm2", none},
        {"fm6", none},
        {"fm8", none},
    };

    for (const auto& engine : engines) {
        DYNAMIC_SECTION(engine.id << " with no named controls") {
            const pulp::test::ScopedTempDir root("pulp-drum-default");
            const auto output = (root.path / "hit.wav").string();
            const auto result = run_music(
                {"music", "drum", "hit", "--engine", engine.id, "--seconds", "0.01", "-o", output});
            REQUIRE(result.exit_code == 0);
            CHECK(fs::is_regular_file(output));
        }
        for (std::size_t i = 0; i < flags.size(); ++i) {
            DYNAMIC_SECTION(engine.id << ' ' << flags[i]) {
                const pulp::test::ScopedTempDir root("pulp-drum-control");
                const auto output = (root.path / "hit.wav").string();
                const auto run = [&](const char* value) {
                    return run_music({"music", "drum", "hit", "--engine", engine.id, flags[i],
                                      value, "--seconds", "0.12", "-o", output});
                };
                if (engine.supports[i]) {
                    const auto render = [&](const char* value) {
                        const auto result = run(value);
                        INFO(result.stderr_output);
                        REQUIRE(result.exit_code == 0);
                        auto audio = pulp::audio::read_audio_file(output);
                        REQUIRE(audio.has_value());
                        REQUIRE(audio->num_channels() == 1);
                        REQUIRE(audio->num_frames() == 5760);
                        return std::move(audio->channels.front());
                    };
                    const auto lower = render("0");
                    const auto upper = render("0.8");
                    const auto maximum = render("1");
                    CHECK_FALSE(std::equal(lower.begin(), lower.end(), upper.begin(), upper.end()));
                    CHECK_FALSE(
                        std::equal(upper.begin(), upper.end(), maximum.begin(), maximum.end()));
                } else {
                    write_text(output, "keep this output");
                    const auto refused = run("0");
                    CHECK(refused.exit_code == 2);
                    CHECK(refused.stderr_output.find("unsupported") != std::string::npos);
                    const bool preserved = read_file(output) == "keep this output";
                    CHECK(preserved);
                }
            }
        }
    }
}

TEST_CASE("music drum hit hat tone remains adjustable at 8000 Hz", "[cli][music]") {
    INFO("configured CLI: " << music_cli_binary());
    REQUIRE(fs::is_regular_file(music_cli_binary()));

    const pulp::test::ScopedTempDir root("pulp-drum-hat-tone");
    const auto output = (root.path / "hit.wav").string();
    const auto render = [&](const char* tone) {
        const auto result = run_music({"music", "drum", "hit", "--engine", "hat", "--tone", tone,
                                       "--sample-rate", "8000", "--seconds", "0.05", "-o", output});
        INFO(result.stderr_output);
        REQUIRE(result.exit_code == 0);
        auto audio = pulp::audio::read_audio_file(output);
        REQUIRE(audio.has_value());
        REQUIRE(audio->num_channels() == 1);
        return std::move(audio->channels.front());
    };
    const auto upper = render("0.99");
    const auto maximum = render("1");
    CHECK_FALSE(std::equal(upper.begin(), upper.end(), maximum.begin(), maximum.end()));
}

TEST_CASE("music drum hit help works without an output path", "[cli][music]") {
    INFO("configured CLI: " << music_cli_binary());
    REQUIRE(fs::is_regular_file(music_cli_binary()));

    for (const auto* flag : {"--help", "-h"}) {
        CAPTURE(flag);
        const auto result = run_music({"music", "drum", "hit", flag});
        CHECK(result.exit_code == 0);
        CHECK(result.stdout_output.find("pulp music drum hit") != std::string::npos);
        CHECK(result.stderr_output.empty());
    }

    const auto missing = run_music({"music", "drum", "hit", "--voice", "kick"});
    CHECK(missing.exit_code == 2);
    CHECK(missing.stderr_output.find("missing -o") != std::string::npos);
}

TEST_CASE("music drum hit reports range and WAV write failures", "[cli][music]") {
    INFO("configured CLI: " << music_cli_binary());
    REQUIRE(fs::is_regular_file(music_cli_binary()));

    const pulp::test::ScopedTempDir root("pulp-drum-failures");
    const auto output = root.path / "hit.wav";
    struct InvalidOption {
        const char* flag;
        const char* value;
        const char* diagnostic;
    };
    constexpr InvalidOption invalid_options[]{
        {"--seconds", "0", "--seconds must be >0 and <=30"},
        {"--seconds", "30.01", "--seconds must be >0 and <=30"},
        {"--sample-rate", "7999", "--sample-rate must be 8000..192000"},
        {"--sample-rate", "192001", "--sample-rate must be 8000..192000"},
    };
    for (const auto& invalid : invalid_options) {
        DYNAMIC_SECTION(invalid.flag << ' ' << invalid.value) {
            std::vector<std::string> args{"music",       "drum", "hit",
                                          "--voice",     "kick", invalid.flag,
                                          invalid.value, "-o",   output.string()};
            if (std::string_view(invalid.flag) == "--sample-rate")
                args.insert(args.end(), {"--seconds", "0.01"});
            const auto result = run_music(args);
            CHECK(result.exit_code == 2);
            CHECK(result.stderr_output.find(invalid.diagnostic) != std::string::npos);
            CHECK_FALSE(fs::exists(output));
        }
    }

    SECTION("WAV target is an existing directory") {
        REQUIRE(fs::create_directory(output));
        const auto result = run_music({"music", "drum", "hit", "--voice", "kick", "--seconds",
                                       "0.01", "-o", output.string(), "--json"});
        CHECK(result.exit_code == 1);
        CHECK(result.stderr_output.find("cannot write") != std::string::npos);
        CHECK(result.stdout_output.empty());
        CHECK(fs::is_directory(output));
    }
}
