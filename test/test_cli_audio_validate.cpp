// test_cli_audio_validate.cpp — shell-out tests for `pulp audio validate`.
//
// Per CLAUDE.md ("CLI behavior changes — shell out to the built binary, assert
// exit code + stderr content"): these tests write tiny known WAV fixtures with
// pulp::audio::write_wav_file, then launch the built `pulp-cpp` binary and
// assert exit codes + stdout for each validate verb. They prove the verbs
// discriminate (clean vs distorted THD, identical vs differing compare) and
// fail loudly on bad input — not just that the binary launches.
//
// They also guard the hard constraint that adding `pulp audio validate` did
// not disturb the existing `pulp audio model/excerpt-find/read-bundle` surface.

#include "test_cli_shellout_helpers.hpp"

#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <choc/text/choc_JSON.h>
#include <pulp/audio/audio_file.hpp>
#include <choc/text/choc_JSON.h>

#include <array>
#include <cmath>
#include <numbers>
#include <span>
#include <utility>

using namespace pulp_test_cli;
namespace fs = std::filesystem;

namespace {

// Write a mono sine WAV. When `clip` is set, hard-clip it so the output is rich
// in harmonics (a deterministic distortion the THD analyzer must flag).
fs::path write_sine_wav(const fs::path& path, double hz, double sample_rate,
                        int frames, float amplitude, bool clip) {
    pulp::audio::AudioFileData data;
    data.sample_rate = static_cast<uint32_t>(sample_rate);
    data.channels.resize(1);
    auto& ch = data.channels[0];
    ch.resize(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        double s = amplitude *
                   std::sin(2.0 * std::numbers::pi * hz * i / sample_rate);
        if (clip) s = std::clamp(s * 4.0, -0.3, 0.3); // hard clip → harmonics
        ch[static_cast<std::size_t>(i)] = static_cast<float>(s);
    }
    REQUIRE(pulp::audio::write_wav_file(path.string(), data));
    return path;
}

fs::path write_tones_wav(const fs::path& path, double sample_rate, int frames,
                         std::span<const std::pair<double, double>> tones) {
    pulp::audio::AudioFileData data;
    data.sample_rate = static_cast<uint32_t>(sample_rate);
    data.channels.resize(1);
    auto& ch = data.channels[0];
    ch.resize(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / sample_rate;
        double value = 0.0;
        for (const auto& [hz, amplitude] : tones)
            value += amplitude * std::sin(2.0 * std::numbers::pi * hz * t);
        ch[static_cast<std::size_t>(i)] = static_cast<float>(value);
    }
    REQUIRE(pulp::audio::write_wav_file(path.string(), data,
                                        pulp::audio::WavBitDepth::Float32));
    return path;
}

fs::path write_am_wav(const fs::path& path, double sample_rate, int frames,
                      double carrier_hz, double modulation_hz,
                      double depth, double spur_hz, double spur_amplitude) {
    pulp::audio::AudioFileData data;
    data.sample_rate = static_cast<uint32_t>(sample_rate);
    data.channels.resize(1);
    auto& ch = data.channels[0];
    ch.resize(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / sample_rate;
        const double am = (1.0 + depth * std::sin(2.0 * std::numbers::pi * modulation_hz * t)) *
                          std::sin(2.0 * std::numbers::pi * carrier_hz * t);
        const double spur = spur_amplitude *
                            std::sin(2.0 * std::numbers::pi * spur_hz * t);
        ch[static_cast<std::size_t>(i)] = static_cast<float>(am + spur);
    }
    REQUIRE(pulp::audio::write_wav_file(path.string(), data));
    return path;
}

fs::path write_nyquist_sideband_wav(const fs::path& path, double sample_rate,
                                    int frames, double carrier_hz,
                                    double nyquist_amplitude) {
    pulp::audio::AudioFileData data;
    data.sample_rate = static_cast<uint32_t>(sample_rate);
    data.channels.resize(1);
    auto& ch = data.channels[0];
    ch.resize(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / sample_rate;
        ch[static_cast<std::size_t>(i)] = static_cast<float>(
            0.5 * std::sin(2.0 * std::numbers::pi * carrier_hz * t) +
            nyquist_amplitude * ((i & 1) == 0 ? 1.0 : -1.0));
    }
    REQUIRE(pulp::audio::write_wav_file(path.string(), data,
                                        pulp::audio::WavBitDepth::Float32));
    return path;
}

fs::path temp_wav(const std::string& name) {
    return fs::temp_directory_path() / ("pulp-cli-audio-validate-" + name);
}

std::string json_escape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 4);
    constexpr char kHex[] = "0123456789abcdef";
    for (unsigned char c : value) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out += kHex[(c >> 4) & 0xf];
                    out += kHex[c & 0xf];
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

} // namespace

TEST_CASE("audio validate summarize reports pitch and level on a sine",
          "[cli][shellout][audio-validate]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    const auto wav = write_sine_wav(temp_wav("sine.wav"), 440.0, 48000.0, 24000,
                                    0.5f, /*clip=*/false);

    auto r = run_pulp({"audio", "validate", "summarize", wav.string()});
    REQUIRE(r.exit_code == 0);
    // 440 Hz fundamental and -6 dBFS peak (amplitude 0.5) must be reported.
    REQUIRE(r.stdout_output.find("440") != std::string::npos);
    REQUIRE(r.stdout_output.find("dominant pitch") != std::string::npos);
    REQUIRE(r.stdout_output.find("-6.0 dBFS") != std::string::npos);
}

TEST_CASE("audio help leads to a runnable paired phase measurement",
          "[cli][shellout][audio-validate][phase-doctor]") {
    if (!binary_exists())
        SKIP("pulp not built");
    for (const auto& args :
         std::vector<std::vector<std::string>>{{"audio", "--help"},
                                               {"audio", "validate", "--help"},
                                               {"audio", "validate", "doctor", "--help"}}) {
        const auto r = run_pulp(args);
        REQUIRE(r.exit_code == 0);
        CHECK(r.stdout_output.find("--phase") != std::string::npos);
        CHECK(r.stdout_output.find("--reference") != std::string::npos);
        CHECK(r.stdout_output.find("--aliasing") != std::string::npos);
        CHECK(r.stdout_output.find("--sidebands") != std::string::npos);
        if (args.size() > 1 && args[1] == "validate") {
            CHECK(r.stdout_output.find("--harmonics 64") != std::string::npos);
            CHECK(r.stdout_output.find("--max-order 8") != std::string::npos);
            CHECK(r.stdout_output.find("no modeled fold sites") != std::string::npos);
            CHECK(r.stdout_output.find("largest power of two") != std::string::npos);
            CHECK(r.stdout_output.find("20 Hz to 20 kHz") != std::string::npos);
            CHECK(r.stdout_output.find("at least 40 kHz") != std::string::npos);
            CHECK(r.stdout_output.find("--offset 0 frames") != std::string::npos);
            CHECK(r.stdout_output.find("--length is aliasing-only") != std::string::npos);
            CHECK(r.stdout_output.find("Example: pulp audio validate doctor tone.wav --sidebands") !=
                  std::string::npos);
        }
        CHECK(r.stderr_output.find("Unknown") == std::string::npos);
    }
}

TEST_CASE("audio doctor recovers transfer phase and rejects a one-sample delay fault",
          "[cli][shellout][audio-validate][phase-doctor]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-phase");
    fs::create_directories(dir);
    const auto fixture = [&](std::string name, int onset, int rate = 48000, bool gap = false) {
        pulp::audio::AudioFileData data;
        data.sample_rate = rate;
        // A silent first channel catches accidental fallback from channel 1.
        data.channels.assign(2, std::vector<float>(1000));
        if (onset >= 0) {
            data.channels[1][onset] = 0.5f;
            if (gap)
                data.channels[1][onset + 1] = -0.5f;
        }
        const auto path = dir / name;
        REQUIRE(pulp::audio::write_wav_file(path.string(), data));
        return path.string();
    };
    const auto dry = fixture("dry.wav", 23);
    const auto wet = fixture("wet input.wav", 30);
    const auto check = [&](std::vector<std::string> args, int code) {
        args.insert(args.begin(), {"audio", "validate", "doctor", "--json"});
        const auto r = run_pulp(args);
        INFO(r.stderr_output);
        REQUIRE(r.exit_code == code);
        const auto doc = choc::json::parse(r.stdout_output);
        CHECK(doc["exit_code"].get<int>() == code);
        CHECK(doc["available"].getBool() == (code != 2));
        CHECK(doc["reason"].getString().empty() == (code == 0));
        CHECK(doc["analyzer"].getString() == "group_delay");
        return doc;
    };

    SECTION("common onset cancels and a non-power-of-two tail is retained") {
        for (int delay : {7, 8, 970}) {
            const auto result =
                check({fixture("test.wav", 23 + delay), "--channel", "1", "--reference", dry,
                       "--phase", "750,6000", "--group-delay-expect", delay == 970 ? "970" : "7",
                       "--group-delay-tolerance", "0.01"},
                      delay == 8 ? 1 : 0);
            REQUIRE(result["checkpoints"].size() == 2);
            const auto point = result["checkpoints"][1];
            CHECK(std::abs(point["phase_rad"].get<double>() +
                           2 * std::numbers::pi * delay * 6000 / 48000) < 1e-6);
            CHECK(std::abs(point["group_delay_samples"].get<double>() - delay) < 1e-7);
            CHECK(std::abs(point["group_delay_seconds"].get<double>() - delay / 48000.0) < 1e-9);
            for (const auto field : {"phase_rad", "group_delay_samples", "group_delay_seconds",
                                     "magnitude_db_rel_peak"}) {
                CHECK(point["availability"][field]["available"].getBool());
                CHECK(point["availability"][field]["reason"].getString().empty());
            }
            CHECK(result["scenario"].getString() == "test.wav");
            CHECK(result["reference"].getString() == "dry.wav");
        }

        // A fractional expectation proves the tolerance is read from the
        // command line. The same measured seven-sample delay must fail at the
        // default 0.01-sample tolerance and pass with an explicit wider one.
        CHECK(check({wet, "--channel", "1", "--reference", dry, "--phase", "750,6000",
                     "--group-delay-expect", "7.5"},
                    1)["exit_code"]
                  .get<int>() == 1);
        CHECK(check({wet, "--channel", "1", "--reference", dry, "--phase", "750,6000",
                     "--group-delay-expect", "7.5", "--group-delay-tolerance", "1"},
                    0)["exit_code"]
                  .get<int>() == 0);
    }
    SECTION("an unwrap gap can leave a valid delay") {
        const auto gapped = fixture("gap.wav", 30, 48000, true);
        const auto result =
            check({gapped, "--reference", dry, "--channel", "1", "--phase", "0,6000"}, 2);
        const auto dc = result["checkpoints"][0];
        CHECK_FALSE(dc.hasObjectMember("group_delay_samples"));
        CHECK_FALSE(dc["availability"]["group_delay_samples"]["available"].getBool());
        CHECK_FALSE(dc["availability"]["group_delay_samples"]["reason"].getString().empty());
        const auto above = result["checkpoints"][1];
        CHECK(above["defined"].getBool());
        CHECK_FALSE(above["phase_defined"].getBool());
        CHECK_FALSE(above.hasObjectMember("phase_rad"));
        CHECK_FALSE(above["availability"]["phase_rad"]["available"].getBool());
        CHECK_FALSE(above["availability"]["phase_rad"]["reason"].getString().empty());
        CHECK(above["availability"]["group_delay_samples"]["available"].getBool());
        CHECK(std::abs(above["group_delay_samples"].get<double>() - 7.5) < 1e-6);
    }
    SECTION("refuse unusable captures and invalid inputs") {
        for (const auto freq : {"", "nan", "inf", "24001", "-1", "44,", "12,,41"}) {
            check({wet, "--phase", freq, "--reference", dry, "--channel", "1"}, 2);
        }
        for (const auto ch : {"0", "2", "1.1", "nan", "-1"})
            check({wet, "--phase", "750", "--reference", dry, "--channel", ch}, 2);
        for (const auto& ref : {fixture("silence.wav", -1), fixture("wrong.wav", 23, 44100),
                                (dir / "missing.wav").string()})
            check({wet, "--phase", "750", "--reference", ref, "--channel", "1"}, 2);
        check({wet, "--phase", "750", "--channel", "1"}, 2);
        check({wet, "--phase", "750", "--reference", dry, "--channel", "1", "--thd"}, 2);
        check({wet, "--phase", "750", "--reference", dry, "--channel", "1", "--group-delay-expect",
               "nan"},
              2);
        check({wet, "--phase", "750", "--reference", dry, "--channel", "1",
               "--group-delay-tolerance", "-1"},
              2);
        check({wet, "--phase", "750", "--reference", dry, "--channel", "1",
               "--group-delay-tolerance", "0.1"},
              2);
    }
    fs::remove_all(dir);
}

TEST_CASE("audio validate doctor --thd discriminates clean from distorted",
          "[cli][shellout][audio-validate]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    const auto clean = write_sine_wav(temp_wav("clean.wav"), 440.0, 48000.0,
                                      24000, 0.5f, /*clip=*/false);
    const auto dirty = write_sine_wav(temp_wav("dirty.wav"), 440.0, 48000.0,
                                      24000, 0.5f, /*clip=*/true);

    auto a = run_pulp(
        {"audio", "validate", "doctor", clean.string(), "--thd", "--fundamental", "440"});
    auto b = run_pulp(
        {"audio", "validate", "doctor", dirty.string(), "--thd", "--fundamental", "440"});
    REQUIRE(a.exit_code == 0);
    REQUIRE(b.exit_code == 0);
    REQUIRE(a.stdout_output.find("THD") != std::string::npos);
    REQUIRE(b.stdout_output.find("THD") != std::string::npos);

    // Parse the leading THD percentage off each line ("THD @ 440 Hz: X%...").
    auto thd_percent = [](const std::string& out) -> double {
        auto pos = out.find(": ");
        REQUIRE(pos != std::string::npos);
        return std::strtod(out.c_str() + pos + 2, nullptr);
    };
    const double clean_thd = thd_percent(a.stdout_output);
    const double dirty_thd = thd_percent(b.stdout_output);
    // The hard-clipped tone must read dramatically higher distortion.
    REQUIRE(clean_thd < 0.1);
    REQUIRE(dirty_thd > 1.0);
    REQUIRE(dirty_thd > clean_thd * 10.0);
}

TEST_CASE("audio validate compare passes identical, fails differing files",
          "[cli][shellout][audio-validate]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    const auto a = write_sine_wav(temp_wav("a.wav"), 440.0, 48000.0, 24000,
                                  0.5f, false);
    const auto b = write_sine_wav(temp_wav("b.wav"), 440.0, 48000.0, 24000,
                                  0.5f, false); // identical to a
    const auto c = write_sine_wav(temp_wav("c.wav"), 660.0, 48000.0, 24000,
                                  0.5f, false); // different pitch

    auto same = run_pulp({"audio", "validate", "compare", a.string(), b.string()});
    auto diff = run_pulp({"audio", "validate", "compare", a.string(), c.string()});
    REQUIRE(same.exit_code == 0);
    REQUIRE(same.stdout_output.find("PASS") != std::string::npos);
    REQUIRE(diff.exit_code == 1);
    REQUIRE(diff.stdout_output.find("FAIL") != std::string::npos);
}

TEST_CASE("audio validate assert exits nonzero on a failing assertions.json",
          "[cli][shellout][audio-validate]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    const auto wav = write_sine_wav(temp_wav("assert.wav"), 440.0, 48000.0,
                                    24000, 0.5f, false);
    REQUIRE(json_escape("C:\\tmp\\pulp\\assert.wav") ==
            "C:\\\\tmp\\\\pulp\\\\assert.wav");

    const auto pass_json = temp_wav("pass.json");
    write_text(pass_json,
               "{\"schema_version\":1,\"assertions\":[{\"name\":\"signal\","
               "\"file\":\"" + json_escape(wav.string()) +
                   "\",\"check\":\"not_silent\",\"min_rms_dbfs\":-60.0}]}");
    const auto fail_json = temp_wav("fail.json");
    write_text(fail_json,
               "{\"schema_version\":1,\"assertions\":[{\"name\":\"pitch\","
               "\"file\":\"" + json_escape(wav.string()) +
                   "\",\"check\":\"frequency_near\",\"expected_hz\":660.0,"
                   "\"tolerance_cents\":5.0}]}");

    auto pass = run_pulp({"audio", "validate", "assert", pass_json.string()});
    auto fail = run_pulp({"audio", "validate", "assert", fail_json.string()});
    REQUIRE(pass.exit_code == 0);
    REQUIRE(pass.stdout_output.find("1/1 passed") != std::string::npos);
    REQUIRE(fail.exit_code == 1);
    REQUIRE(fail.stdout_output.find("0/1 passed") != std::string::npos);
}

TEST_CASE("audio validate doctor --response is a peak-normalized self-spectrum",
          "[cli][shellout][audio-validate]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    // A 1 kHz tone: its own magnitude spectrum, normalized to the peak bin,
    // must read ~0 dB at 1000 Hz (the loudest frequency) and well below at an
    // off-tone frequency. This guards the prior bug where dividing by a flat
    // unit "reference" (a DC delta in frequency) produced absurd ~+240 dB,
    // backend-dependent magnitudes instead of a real spectrum.
    const auto wav = write_sine_wav(temp_wav("resp.wav"), 1000.0, 48000.0,
                                    48000, 0.5f, /*clip=*/false);
    auto r = run_pulp({"audio", "validate", "doctor", wav.string(),
                       "--response", "1000,5000"});
    REQUIRE(r.exit_code == 0);
    REQUIRE(r.stdout_output.find("Magnitude spectrum") != std::string::npos);

    // Parse "  <hz> Hz: <db> dB" lines into hz -> db.
    auto db_at = [&](const std::string& hz) -> double {
        auto p = r.stdout_output.find("  " + hz + " Hz: ");
        REQUIRE(p != std::string::npos);
        return std::strtod(r.stdout_output.c_str() + p + 2 + hz.size() + 5, nullptr);
    };
    const double db1000 = db_at("1000");
    const double db5000 = db_at("5000");
    // Peak frequency ~0 dB; never a large positive value (the old bug).
    REQUIRE(db1000 > -1.0);
    REQUIRE(db1000 < 1.0);
    // Off-tone frequency is far below the peak.
    REQUIRE(db5000 < -40.0);
}

TEST_CASE("audio validate doctor refuses cleanly when it cannot measure",
          "[cli][shellout][audio-validate]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    // The analyzers throw std::invalid_argument for inputs they would
    // otherwise misread as clean (silence, a fundamental past Nyquist, a
    // capture shorter than the analysis window). The CLI must surface that as
    // a REFUSAL — the analyzer's own message on stderr and exit code 2
    // ("could not measure", the same convention `audio compare` uses) — so a
    // script can tell "your audio is bad" (1) from "I could not measure your
    // audio" (2). Exit code 2 exactly is the load-bearing assertion: an
    // UNCAUGHT exception aborts the process, which ProcessResult reports as
    // exit_code -1 with libc++abi's "terminating" banner on stderr — a naive
    // "nonzero exit" check cannot tell that crash from a clean refusal.
    const auto silent = write_sine_wav(temp_wav("silent.wav"), 440.0, 48000.0,
                                       24000, 0.0f, /*clip=*/false);
    const auto clean = write_sine_wav(temp_wav("refuse-clean.wav"), 440.0,
                                      48000.0, 24000, 0.5f, /*clip=*/false);
    const auto tiny = write_sine_wav(temp_wav("tiny.wav"), 440.0, 48000.0,
                                     48, 0.5f, /*clip=*/false);

    SECTION("silence: THD would read 0 and pass a gate — refuse instead") {
        auto r = run_pulp({"audio", "validate", "doctor", silent.string(),
                           "--thd", "--fundamental", "1000"});
        INFO("stderr: " << r.stderr_output);
        REQUIRE(r.exit_code == 2);
        REQUIRE(r.stderr_output.find("no energy at the fundamental") !=
                std::string::npos);
        REQUIRE(r.stderr_output.find("terminating") == std::string::npos);
    }

    SECTION("fundamental at/past Nyquist: nothing there to measure") {
        auto r = run_pulp({"audio", "validate", "doctor", clean.string(),
                           "--thd", "--fundamental", "30000"});
        INFO("stderr: " << r.stderr_output);
        REQUIRE(r.exit_code == 2);
        REQUIRE(r.stderr_output.find("below Nyquist") != std::string::npos);
        REQUIRE(r.stderr_output.find("terminating") == std::string::npos);
    }

    SECTION("capture shorter than the smallest analysis window") {
        // 48 frames: the doctor's fft_length floors at 64, which no longer
        // fits, and zero-padding would measure the truncation edge.
        auto r = run_pulp({"audio", "validate", "doctor", tiny.string(),
                           "--response", "1000"});
        INFO("stderr: " << r.stderr_output);
        REQUIRE(r.exit_code == 2);
        REQUIRE(r.stderr_output.find("must lie within the signal") !=
                std::string::npos);
        REQUIRE(r.stderr_output.find("terminating") == std::string::npos);
    }

    SECTION("a fundamental that resolves to the DC bin") {
        auto r = run_pulp({"audio", "validate", "doctor", clean.string(),
                           "--thd", "--fundamental", "1"});
        INFO("stderr: " << r.stderr_output);
        REQUIRE(r.exit_code == 2);
        REQUIRE(r.stderr_output.find("non-DC bin") != std::string::npos);
        REQUIRE(r.stderr_output.find("terminating") == std::string::npos);
    }
}

TEST_CASE("audio validate doctor aliasing reports clean bounds and injected folds",
          "[cli][shellout][audio-validate][aliasing]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    constexpr double sample_rate = 48000.0;
    constexpr int frames = 48000; // 4.1 kHz is exactly coherent for this length
    const std::vector<std::pair<double, double>> clean_tones{
        // Keep the composite below full scale because WAV writing may clamp
        // integer encodings. Ratios still prove the harmonic fit.
        {4100.0, 0.25}, {8200.0, 0.125}, {12300.0, 1.0 / 12.0},
        {16400.0, 0.0625}, {20500.0, 0.05}};
    const auto clean = write_tones_wav(temp_wav("alias-clean.wav"), sample_rate,
                                       frames, clean_tones);
    auto clean_result = run_pulp({"audio", "validate", "doctor", clean.string(),
                                  "--aliasing", "--fundamental", "4100",
                                  "--harmonics", "20", "--json"});
    REQUIRE(clean_result.exit_code == 0);
    const auto clean_json = choc::json::parse(clean_result.stdout_output);
    CHECK(clean_json["passed"].getWithDefault<bool>(false));
    CHECK(clean_json["num_harmonics"].getWithDefault<int64_t>(0) == 20);
    CHECK_FALSE(clean_json.hasObjectMember("worst_alias_db"));
    CHECK_FALSE(clean_json.hasObjectMember("worst_alias_hz"));
    CHECK_FALSE(clean_json.hasObjectMember("worst_alias_index"));
    CHECK_FALSE(clean_json["availability"]["worst_alias_db"]["available"]
                    .getWithDefault<bool>(true));
    CHECK(clean_json.hasObjectMember("max_alias_frequency_hz"));
    CHECK(clean_json.hasObjectMember("detection_floor_db"));
    CHECK(clean_json["availability"]["num_harmonics"]["available"]
              .getWithDefault<bool>(false));

    // A WAV whose data chunk declares one more Float32 frame than the bytes
    // contain is a partial capture. The analyzer must refuse it before any
    // harmonic result can be labelled clean, while the complete control above
    // remains a successful measurement.
    const auto partial = write_tones_wav(temp_wav("alias-partial.wav"), sample_rate,
                                         frames, clean_tones);
    const auto partial_size = fs::file_size(partial);
    REQUIRE(partial_size > 4u);
    fs::resize_file(partial, partial_size - 4u);
    const auto partial_result = run_pulp(
        {"audio", "validate", "doctor", partial.string(), "--aliasing",
         "--fundamental", "4100", "--harmonics", "20", "--json"});
    REQUIRE(partial_result.exit_code == 2);
    const auto partial_json = choc::json::parse(partial_result.stdout_output);
    CHECK_FALSE(partial_json["available"].getWithDefault<bool>(true));
    CHECK(partial_json["reason"].getWithDefault<std::string>("").find("truncated") !=
          std::string::npos);
    CHECK(partial_result.stderr_output.find("partial WAV") != std::string::npos);

    auto tones_with_fold = clean_tones;
    tones_with_fold.emplace_back(19300.0, 0.025); // h=7 of 4.1 kHz folds here
    const auto folded = write_tones_wav(temp_wav("alias-folded.wav"), sample_rate,
                                        frames, tones_with_fold);
    auto folded_result = run_pulp({"audio", "validate", "doctor", folded.string(),
                                   "--aliasing", "--fundamental", "4100",
                                   "--harmonics", "20", "--max-alias-db", "-40",
                                   "--json"});
    REQUIRE(folded_result.exit_code == 1);
    const auto folded_json = choc::json::parse(folded_result.stdout_output);
    CHECK_FALSE(folded_json["passed"].getWithDefault<bool>(true));
    CHECK(folded_json.hasObjectMember("worst_alias_db"));
    CHECK(folded_json.hasObjectMember("worst_alias_hz"));
    CHECK(folded_json["availability"]["worst_alias_db"]["reason"]
              .getWithDefault<std::string>("x").empty());

    const auto no_sites = run_pulp({"audio", "validate", "doctor", clean.string(),
                                    "--aliasing", "--fundamental", "4100",
                                    "--harmonics", "20", "--max-alias-hz", "1000",
                                    "--json"});
    REQUIRE(no_sites.exit_code == 2);
    CHECK(no_sites.stderr_output.find("no modeled fold sites") != std::string::npos);

    const auto windowed = write_tones_wav(temp_wav("alias-window.wav"), sample_rate,
                                          20019, clean_tones);
    const auto exact_window = run_pulp(
        {"audio", "validate", "doctor", windowed.string(), "--aliasing",
         "--fundamental", "4100", "--harmonics", "20", "--offset", "10019",
         "--length", "10000", "--json"});
    REQUIRE(exact_window.exit_code == 0);
    const auto exact_window_json = choc::json::parse(exact_window.stdout_output);
    CHECK(exact_window_json["analysis_offset"].getWithDefault<int64_t>(-1) == 10019);
    CHECK(exact_window_json["analysis_length"].getWithDefault<int64_t>(-1) == 10000);

    const auto overrun_window = run_pulp(
        {"audio", "validate", "doctor", windowed.string(), "--aliasing",
         "--fundamental", "4100", "--harmonics", "20", "--offset", "10020",
         "--length", "10000", "--json"});
    REQUIRE(overrun_window.exit_code == 2);
    CHECK(overrun_window.stderr_output.find("analysis_length exceeds") != std::string::npos);

    const auto to_end_window = run_pulp(
        {"audio", "validate", "doctor", windowed.string(), "--aliasing",
         "--fundamental", "4100", "--harmonics", "20", "--offset", "10019",
         "--length", "0", "--json"});
    REQUIRE(to_end_window.exit_code == 0);
    const auto to_end_json = choc::json::parse(to_end_window.stdout_output);
    CHECK(to_end_json["analysis_length"].getWithDefault<int64_t>(-1) == 10000);

    const auto below_floor = run_pulp({"audio", "validate", "doctor", clean.string(),
                                       "--aliasing", "--fundamental", "4100",
                                       "--harmonics", "20", "--max-alias-db", "-201",
                                       "--json"});
    REQUIRE(below_floor.exit_code == 2);
    const auto below_floor_json = choc::json::parse(below_floor.stdout_output);
    CHECK_FALSE(below_floor_json["available"].getWithDefault<bool>(true));
    CHECK(below_floor_json["reason"].getWithDefault<std::string>("")
          .find("below the supported detection floor") != std::string::npos);

    auto unmodeled_fold = clean_tones;
    unmodeled_fold.emplace_back(15200.0, 0.025); // H8 of 4.1 kHz, omitted by --harmonics 7
    const auto model_limited = write_tones_wav(
        temp_wav("alias-model-limited.wav"), sample_rate, frames, unmodeled_fold);
    const auto model_limited_result = run_pulp(
        {"audio", "validate", "doctor", model_limited.string(), "--aliasing",
         "--fundamental", "4100", "--harmonics", "7", "--max-alias-db", "-40",
         "--json"});
    REQUIRE(model_limited_result.exit_code == 2);
    const auto model_limited_json = choc::json::parse(model_limited_result.stdout_output);
    CHECK(model_limited_json["model_limited"].getWithDefault<bool>(false));
    CHECK_FALSE(model_limited_json["passed"].getWithDefault<bool>(true));
    CHECK(model_limited_json["reason"].getWithDefault<std::string>("")
              .find("increase --harmonics") != std::string::npos);

    const auto foreign_alias = run_pulp(
        {"audio", "validate", "doctor", clean.string(), "--max-residual-db", "-200",
         "--aliasing", "--fundamental", "4100", "--harmonics", "20", "--json"});
    REQUIRE(foreign_alias.exit_code == 2);
    const auto foreign_alias_json = choc::json::parse(foreign_alias.stdout_output);
    CHECK_FALSE(foreign_alias_json["available"].getWithDefault<bool>(true));
    CHECK(foreign_alias_json["reason"].getWithDefault<std::string>("").find("not valid") !=
          std::string::npos);

    const auto empty_argument = run_pulp(
        {"audio", "validate", "doctor", clean.string(), "", "--aliasing",
         "--fundamental", "4100", "--json"});
    REQUIRE(empty_argument.exit_code == 2);
    const auto empty_json = choc::json::parse(empty_argument.stdout_output);
    CHECK_FALSE(empty_json["available"].getWithDefault<bool>(true));

    for (const auto& invalid_limit : {std::string{}, std::string{"1e-400"},
                                      std::string{"-1e-400"}}) {
        const auto invalid = run_pulp(
            {"audio", "validate", "doctor", clean.string(), "--aliasing",
             "--fundamental", "4100", "--max-alias-db", invalid_limit, "--json"});
        REQUIRE(invalid.exit_code == 2);
        const auto invalid_json = choc::json::parse(invalid.stdout_output);
        CHECK(invalid_json["exit_code"].getWithDefault<int64_t>(-1) == 2);
        CHECK_FALSE(invalid_json["available"].getWithDefault<bool>(true));
    }

    const auto valid_limit = run_pulp(
        {"audio", "validate", "doctor", folded.string(), "--aliasing",
         "--fundamental", "4100", "--max-alias-db", "-10", "--json"});
    REQUIRE(valid_limit.exit_code == 0);
    const auto valid_json = choc::json::parse(valid_limit.stdout_output);
    CHECK(valid_json["passed"].getWithDefault<bool>(false));
    CHECK(valid_json["threshold_db"].getWithDefault<double>(0.0) == -10.0);
}

TEST_CASE("audio validate doctor aliasing marks the 3 kHz collision inconclusive",
          "[cli][shellout][audio-validate][aliasing]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    const auto wav = write_sine_wav(temp_wav("alias-collision-3000.wav"),
                                    3000.0, 48000.0, 48000, 1.0f, false);
    auto result = run_pulp({"audio", "validate", "doctor", wav.string(),
                            "--aliasing", "--fundamental", "3000",
                            "--harmonics", "20", "--json"});
    REQUIRE(result.exit_code == 2);
    const auto json = choc::json::parse(result.stdout_output);
    CHECK_FALSE(json["available"].getWithDefault<bool>(true));
    CHECK(json["has_unresolved_in_band_alias"].getWithDefault<bool>(false));
    CHECK(json["reason"].getWithDefault<std::string>("").find("unresolved") !=
          std::string::npos);
    CHECK_FALSE(json.hasObjectMember("worst_alias_hz"));

    auto human = run_pulp({"audio", "validate", "doctor", wav.string(),
                           "--aliasing", "--fundamental", "3000",
                           "--harmonics", "20"});
    REQUIRE(human.exit_code == 2);
    CHECK(human.stdout_output.find("inconclusive") != std::string::npos);
    CHECK(human.stdout_output.find("clean") == std::string::npos);
}

TEST_CASE("audio validate doctor sidebands rejects missing and mixed operation flags",
          "[cli][shellout][audio-validate][sidebands]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    const auto wav = write_am_wav(temp_wav("sidebands.wav"), 48000.0, 65536,
                                  1000.0, 64.0, 0.5, 5000.0, 0.1);
    auto missing_modulation = run_pulp({"audio", "validate", "doctor", wav.string(),
                                        "--sidebands", "--carrier", "1000", "--json"});
    REQUIRE(missing_modulation.exit_code == 2);
    REQUIRE(missing_modulation.stderr_output.find("--modulation") != std::string::npos);

    auto mixed = run_pulp({"audio", "validate", "doctor", wav.string(), "--aliasing",
                           "--sidebands", "--fundamental", "3000", "--carrier", "1000",
                           "--modulation", "64", "--json"});
    REQUIRE(mixed.exit_code == 2);
    REQUIRE(mixed.stderr_output.find("exactly one") != std::string::npos);

    auto fault = run_pulp({"audio", "validate", "doctor", wav.string(), "--sidebands",
                           "--carrier", "1000", "--modulation", "64",
                           "--max-residual-db", "-60", "--fft-length", "65536", "--json"});
    REQUIRE(fault.exit_code == 1);
    const auto fault_json = choc::json::parse(fault.stdout_output);
    CHECK_FALSE(fault_json["passed"].getWithDefault<bool>(true));
    CHECK(fault_json["availability"]["residual_db"]["reason"]
              .getWithDefault<std::string>("x").empty());

    const auto parent_example = run_pulp(
        {"audio", "validate", "doctor", wav.string(), "--sidebands", "--carrier", "1000",
         "--modulation", "64", "--json"});
    REQUIRE(parent_example.exit_code == 1);
    const auto parent_example_json = choc::json::parse(parent_example.stdout_output);
    CHECK(parent_example_json["fft_length"].getWithDefault<int64_t>(0) == 16384);
    CHECK_FALSE(parent_example_json["passed"].getWithDefault<bool>(true));

    const auto offset_fixture = write_am_wav(temp_wav("sidebands-offset.wav"), 48000.0,
                                             8205, 4100.0, 500.0, 0.5, 5000.0, 0.1);
    const auto auto_offset = run_pulp(
        {"audio", "validate", "doctor", offset_fixture.string(), "--sidebands",
         "--carrier", "4100", "--modulation", "500", "--offset", "4109",
         "--max-residual-db", "-10", "--json"});
    REQUIRE(auto_offset.exit_code == 0);
    const auto auto_offset_json = choc::json::parse(auto_offset.stdout_output);
    CHECK(auto_offset_json["fft_length"].getWithDefault<int64_t>(0) == 4096);

    const auto explicit_offset = run_pulp(
        {"audio", "validate", "doctor", offset_fixture.string(), "--sidebands",
         "--carrier", "4100", "--modulation", "500", "--offset", "4109",
         "--fft-length", "4096", "--max-residual-db", "-10", "--json"});
    REQUIRE(explicit_offset.exit_code == 0);
    CHECK(choc::json::parse(explicit_offset.stdout_output)["fft_length"]
              .getWithDefault<int64_t>(0) == 4096);

    const auto explicit_overrun = run_pulp(
        {"audio", "validate", "doctor", offset_fixture.string(), "--sidebands",
         "--carrier", "4100", "--modulation", "500", "--offset", "4109",
         "--fft-length", "8192", "--json"});
    REQUIRE(explicit_overrun.exit_code == 2);
    CHECK(explicit_overrun.stderr_output.find("fit inside") != std::string::npos);

    const auto unresolved_lines = run_pulp(
        {"audio", "validate", "doctor", wav.string(), "--sidebands", "--carrier", "9000",
         "--modulation", "6000", "--fft-length", "64", "--json"});
    REQUIRE(unresolved_lines.exit_code == 2);
    CHECK(unresolved_lines.stderr_output.find("unresolved") != std::string::npos);

    const auto no_residual_bins = run_pulp(
        {"audio", "validate", "doctor", wav.string(), "--sidebands", "--carrier", "9000",
         "--modulation", "0", "--fft-length", "16", "--json"});
    REQUIRE(no_residual_bins.exit_code == 2);
    CHECK(no_residual_bins.stderr_output.find("no residual bins") != std::string::npos);

    const auto off_carrier = write_tones_wav(
        temp_wav("sidebands-off-carrier.wav"), 48000.0, 65536,
        std::array<std::pair<double, double>, 1>{{{1100.0, 1.0}}});
    const auto off_carrier_result = run_pulp(
        {"audio", "validate", "doctor", off_carrier.string(), "--sidebands",
         "--carrier", "1000", "--modulation", "0", "--json"});
    REQUIRE(off_carrier_result.exit_code == 2);
    CHECK(off_carrier_result.stderr_output.find("no resolvable energy at the carrier") !=
          std::string::npos);

    const auto explicit_zero = write_tones_wav(
        temp_wav("sidebands-unmodulated.wav"), 48000.0, 65536,
        std::array<std::pair<double, double>, 1>{{{1000.0, 0.5}}});
    const auto explicit_zero_result = run_pulp(
        {"audio", "validate", "doctor", explicit_zero.string(), "--sidebands",
         "--carrier", "1000", "--modulation", "0", "--json"});
    REQUIRE(explicit_zero_result.exit_code == 0);
    const auto explicit_zero_json = choc::json::parse(explicit_zero_result.stdout_output);
    CHECK(explicit_zero_json["modulation_hz"].getWithDefault<double>(-1.0) == 0.0);

    const auto nyquist = write_nyquist_sideband_wav(
        temp_wav("sidebands-nyquist-40k.wav"), 40000.0, 16384, 5000.0, 0.03125);
    const auto nyquist_result = run_pulp(
        {"audio", "validate", "doctor", nyquist.string(), "--sidebands",
         "--carrier", "5000", "--modulation", "0", "--fft-length", "16384",
         "--max-residual-db", "-22", "--json"});
    REQUIRE(nyquist_result.exit_code == 1);
    const auto nyquist_json = choc::json::parse(nyquist_result.stdout_output);
    CHECK_FALSE(nyquist_json["passed"].getWithDefault<bool>(true));
    CHECK_THAT(nyquist_json["residual_db"].getWithDefault<double>(0.0),
               Catch::Matchers::WithinAbs(-21.0721, 0.1));

    const auto malformed_before_json = run_pulp(
        {"audio", "validate", "doctor", wav.string(), "--sidebands", "--carrier", "1000",
         "--max-order", "oops", "--json"});
    REQUIRE(malformed_before_json.exit_code == 2);
    const auto malformed_json = choc::json::parse(malformed_before_json.stdout_output);
    CHECK(malformed_json["exit_code"].getWithDefault<int64_t>(-1) == 2);
    CHECK_FALSE(malformed_json["available"].getWithDefault<bool>(true));

    const auto oversized = run_pulp(
        {"audio", "validate", "doctor", wav.string(), "--sidebands", "--carrier", "1000",
         "--modulation", "64", "--fft-length", "1048577", "--json"});
    REQUIRE(oversized.exit_code == 2);
    CHECK(oversized.stderr_output.find("supported analysis limit") != std::string::npos);

    for (const auto& foreign : std::vector<std::vector<std::string>>{
             {"--max-alias-db", "-200"}, {"--length", "64"}, {"--fundamental", "10"}}) {
        auto args = std::vector<std::string>{"audio", "validate", "doctor", wav.string()};
        args.insert(args.end(), {"--sidebands", "--carrier", "1000", "--modulation", "64"});
        args.insert(args.end(), foreign.begin(), foreign.end());
        args.push_back("--json");
        const auto foreign_result = run_pulp(args);
        REQUIRE(foreign_result.exit_code == 2);
        const auto foreign_json = choc::json::parse(foreign_result.stdout_output);
        CHECK_FALSE(foreign_json["available"].getWithDefault<bool>(true));
        CHECK(foreign_json["reason"].getWithDefault<std::string>("").find("not valid") !=
              std::string::npos);
    }

    for (const auto& invalid_limit : {std::string{}, std::string{"1e-400"},
                                      std::string{"-1e-400"}}) {
        const auto invalid = run_pulp(
            {"audio", "validate", "doctor", wav.string(), "--sidebands",
             "--carrier", "1000", "--modulation", "64", "--max-residual-db",
             invalid_limit, "--json"});
        REQUIRE(invalid.exit_code == 2);
        const auto invalid_json = choc::json::parse(invalid.stdout_output);
        CHECK(invalid_json["exit_code"].getWithDefault<int64_t>(-1) == 2);
        CHECK_FALSE(invalid_json["available"].getWithDefault<bool>(true));
    }

    const auto valid_limit = run_pulp(
        {"audio", "validate", "doctor", wav.string(), "--sidebands",
         "--carrier", "1000", "--modulation", "64", "--max-residual-db",
         "-10", "--json"});
    REQUIRE(valid_limit.exit_code == 0);
    const auto valid_json = choc::json::parse(valid_limit.stdout_output);
    CHECK(valid_json["passed"].getWithDefault<bool>(false));
    CHECK(valid_json["threshold_db"].getWithDefault<double>(0.0) == -10.0);
}

TEST_CASE("audio validate reports errors and exits nonzero on bad input",
          "[cli][shellout][audio-validate]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    // Missing file: clear error, nonzero exit, no crash.
    auto missing = run_pulp(
        {"audio", "validate", "summarize", "/nonexistent/none.wav"});
    REQUIRE(missing.exit_code == 1);
    REQUIRE(missing.stderr_output.find("not found") != std::string::npos);
    // Unknown verb: usage + nonzero.
    auto bad = run_pulp({"audio", "validate", "bogus"});
    REQUIRE(bad.exit_code == 1);
}

TEST_CASE("adding validate did not disturb the existing pulp audio surface",
          "[cli][shellout][audio-validate]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    // The existing model/read-bundle verbs still work; bare `pulp audio`
    // prints usage and exits 0.
    auto bare = run_pulp({"audio"});
    REQUIRE(bare.exit_code == 0);
    REQUIRE(bare.stdout_output.find("model list") != std::string::npos);
    auto model = run_pulp({"audio", "model", "list"});
    REQUIRE(model.exit_code == 0);
}
