// Focused shell-out coverage for the source-owned `pulp music drum hit` route.

#include "support/unique_temp_dir.hpp"
#include "test_cli_shellout_helpers.hpp"

#include <catch2/catch_test_macros.hpp>
#include <choc/text/choc_JSON.h>
#include <pulp/audio/audio_file.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using namespace pulp_test_cli;

TEST_CASE("music drum hit renders a named voice and rejects bad controls", "[cli][music]") {
    if (!binary_exists())
        SKIP("pulp binary not built for this test run; skipping");

    const auto root = unique_temp_dir("pulp-music-drum-hit");
    fs::create_directories(root);
    const auto output = root / "kick.wav";

    auto rendered =
        run_pulp({"music", "drum",         "hit",           "--voice",    "kick", "--tone",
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
        run_pulp({"music", "drum", "hit", "--voice", "kick", "--tone", "0.4", "--seconds", "0.02",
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

    const auto engine_alias = run_pulp({"music", "drum", "hit", "--engine", "kick", "--seconds",
                                        "0.01", "-o", (root / "engine-alias.wav").string()});
    REQUIRE(engine_alias.exit_code == 0);
    REQUIRE(fs::is_regular_file(root / "engine-alias.wav"));

    const auto unknown = run_pulp(
        {"music", "drum", "hit", "--engine", "missing", "-o", (root / "missing.wav").string()});
    REQUIRE(unknown.exit_code == 2);
    REQUIRE(unknown.stderr_output.find("unknown engine") != std::string::npos);

    const auto invalid = run_pulp({"music", "drum", "hit", "--engine", "kick.oscillator", "--tone",
                                   "1.5", "-o", (root / "invalid.wav").string()});
    REQUIRE(invalid.exit_code == 2);
    REQUIRE(invalid.stderr_output.find("--tone must be 0..1") != std::string::npos);

    const auto duplicate_json =
        run_pulp({"music", "drum", "hit", "--engine", "kick.oscillator", "-o",
                  (root / "duplicate.wav").string(), "--json", "--json"});
    REQUIRE(duplicate_json.exit_code == 2);
    REQUIRE(duplicate_json.stderr_output.find("duplicate option --json") != std::string::npos);

    const auto unsupported = run_pulp({"music", "drum", "hit", "--engine", "hat", "--pitch-drop",
                                       "0.5", "-o", (root / "unsupported.wav").string()});
    REQUIRE(unsupported.exit_code == 2);
    REQUIRE(unsupported.stderr_output.find("unsupported") != std::string::npos);

    const auto clap = run_pulp({"music", "drum", "hit", "--voice", "clap", "--seconds", "0.01",
                                "-o", (root / "clap.wav").string()});
    REQUIRE(clap.exit_code == 0);
    REQUIRE(fs::is_regular_file(root / "clap.wav"));

    const auto unmapped = run_pulp({"music", "drum", "hit", "--engine", "fm2", "--tone", "0.5",
                                    "-o", (root / "unmapped.wav").string()});
    REQUIRE(unmapped.exit_code == 2);
    REQUIRE(unmapped.stderr_output.find("unsupported") != std::string::npos);

    const auto both_selectors = run_pulp({"music", "drum", "hit", "--voice", "kick", "--engine",
                                          "kick.oscillator", "-o", (root / "both.wav").string()});
    REQUIRE(both_selectors.exit_code == 2);
    REQUIRE(both_selectors.stderr_output.find("choose exactly one") != std::string::npos);

    const auto identical_selectors =
        run_pulp({"music", "drum", "hit", "--voice", "kick.oscillator", "--engine",
                  "kick.oscillator", "-o", (root / "identical.wav").string()});
    REQUIRE(identical_selectors.exit_code == 2);
    REQUIRE(identical_selectors.stderr_output.find("choose exactly one") != std::string::npos);

    const auto neither_selector =
        run_pulp({"music", "drum", "hit", "-o", (root / "neither.wav").string()});
    REQUIRE(neither_selector.exit_code == 2);
    REQUIRE(neither_selector.stderr_output.find("--engine or --voice is required") !=
            std::string::npos);

    const auto empty_output = run_pulp({"music", "drum", "hit", "--voice", "kick", "-o", ""});
    REQUIRE(empty_output.exit_code == 2);
    REQUIRE(empty_output.stderr_output.find("output path must not be empty") != std::string::npos);

    const auto held_output = root / "held.wav";
    write_text(held_output, "keep this output");
    const auto held =
        run_pulp({"music", "drum", "hit", "--engine", "dx7.msfa", "-o", held_output.string()});
    REQUIRE(held.exit_code == 2);
    REQUIRE(held.stderr_output.find("unavailable") != std::string::npos);
    REQUIRE(read_file(held_output) == "keep this output");
}

TEST_CASE("music help names the drum hit command", "[cli][music]") {
    if (!binary_exists())
        SKIP("pulp binary not built for this test run; skipping");
    const auto result = run_pulp({"music", "--help"});
    REQUIRE(result.exit_code == 0);
    REQUIRE(result.stdout_output.find("drum hit") != std::string::npos);
    REQUIRE(result.stdout_output.find("--voice <id-or-alias> | --engine <id-or-alias>") !=
            std::string::npos);
}
