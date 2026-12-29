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

#include <choc/text/choc_JSON.h>
#include <pulp/audio/audio_file.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <numbers>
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

std::string write_comparison_wav(const fs::path& path, std::vector<std::vector<float>> channels,
                                 unsigned rate = 48000) {
    pulp::audio::AudioFileData data;
    data.sample_rate = rate;
    data.channels = std::move(channels);
    REQUIRE(pulp::audio::write_wav_file(path.string(), data, pulp::audio::WavBitDepth::Float32));
    return path.string();
}

choc::value::Value compare_json(std::vector<std::string> args, int code) {
    args.insert(args.begin(), {"audio", "validate", "compare"});
    args.emplace_back("--json");
    const auto r = run_pulp(args);
    INFO(r.stderr_output);
    INFO(r.stdout_output);
    REQUIRE(r.exit_code == code);
    const auto report = choc::json::parse(r.stdout_output);
    CHECK(report["exit_code"].get<int>() == code);
    CHECK(report["available"].getBool() == (code != 2));
    CHECK(report["reason"].getString().empty() == (code == 0));
    CHECK(report.hasObjectMember("residual_dbfs") == (code != 2));
    CHECK(report.hasObjectMember("worst_channel") == (code != 2));
    const auto status = report["availability"]["residual_dbfs"];
    CHECK(status["available"].getBool() == (code != 2));
    CHECK(status["reason"].getString().empty() == (code != 2));
    if (code != 2)
        CHECK(report["passed"].getBool() == (code == 0));
    else
        CHECK(r.stderr_output.find("Cannot measure") != std::string::npos);
    return report;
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

TEST_CASE("audio help leads to a spectral comparison example",
          "[cli][shellout][audio-validate][spectral]") {
    if (!binary_exists())
        SKIP("pulp not built");
    for (const auto& args :
         std::vector<std::vector<std::string>>{{"--help"},
                                               {"audio", "--help"},
                                               {"audio", "validate", "--help"},
                                               {"audio", "validate", "compare", "--help"}}) {
        const auto r = run_pulp(args);
        REQUIRE(r.exit_code == 0);
        CHECK(r.stdout_output.find("spectral") != std::string::npos);
        if (args.size() > 1)
            CHECK(r.stdout_output.find("compare reference.wav candidate.wav --mode spectral "
                                       "--tolerance -60 --json") != std::string::npos);
    }
}

TEST_CASE("audio validate compare distinguishes whole-record magnitudes from a null",
          "[cli][shellout][audio-validate][spectral]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-compare-shifts");
    fs::create_directories(dir);
    for (const bool impulse : {true, false}) {
        // A single impulse moved between edges, or a quarter-cycle shift at Fs/4.
        std::vector<float> a(impulse ? 1000 : 1024), b(a.size());
        if (impulse) {
            a.front() = b.back() = 0.5f;
        } else {
            for (std::size_t i = 0; i < a.size(); i += 4) {
                a[i] = b[i + 1] = 0.5f;
                a[i + 2] = b[i + 3] = -0.5f;
            }
        }
        const auto ref = write_comparison_wav(dir / "reference.wav", {a});
        const auto file = write_comparison_wav(dir / "shifted take.wav", {b});
        const auto spectrum = compare_json({ref, file, "--mode", "spectral"}, 0);
        CHECK(spectrum["method"].getString() == "spectral");
        CHECK(spectrum["tolerance_dbfs"].get<double>() == -60.0);
        CHECK(spectrum["residual_dbfs"].get<double>() < -180);
        CHECK(spectrum["fft_length"].get<int>() == 1024);
        CHECK(spectrum["channels"][0]["reason"].getString().empty());
        const auto null = compare_json({ref, file}, 1);
        CHECK(null["method"].getString() == "null");
        CHECK(null["tolerance_dbfs"].get<double>() == -120.0);
        CHECK(std::abs(null["residual_dbfs"].get<double>() + 6.020599913279624) < 1e-10);
        const auto human = run_pulp({"audio", "validate", "compare", ref, file});
        CHECK(human.exit_code == 1);
        CHECK(human.stdout_output.find("FAIL: " + ref + " differs from " + file + ".\n") !=
              std::string::npos);
    }
    fs::remove_all(dir);
}

TEST_CASE("audio validate compare honors thresholds and reports the second channel",
          "[cli][shellout][audio-validate][spectral]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-compare-limits");
    fs::create_directories(dir);
    const std::vector<float> quiet(1000), dc(1000, 0.5f);
    auto gain = dc;
    for (auto& sample : gain)
        sample += 1.0f / 256;
    const auto ref = write_comparison_wav(dir / "ref.wav", {quiet, dc});
    const auto file = write_comparison_wav(dir / "gain.wav", {quiet, gain});
    for (const auto& [threshold, code] :
         std::vector<std::pair<int, int>>{{-40, 0}, {-70, 1}, {-200, 2}, {-201, 2}, {1, 2}}) {
        auto r = compare_json(
            {ref, file, "--tolerance", std::to_string(threshold), "--mode", "spectral"}, code);
        CHECK(r["tolerance_dbfs"].get<double>() == threshold);
        if (code == 2)
            continue;
        CHECK(r["worst_channel"].get<int>() == 1);
        CHECK(std::abs(r["residual_dbfs"].get<double>() - 20 * std::log10(1.0 / 256)) < 1e-9);
        REQUIRE(r["channels"].size() == 2);
        CHECK_FALSE(r["channels"][0].hasObjectMember("magnitude_difference_dbfs"));
        CHECK_FALSE(
            r["channels"][0]["availability"]["magnitude_difference_dbfs"]["available"].getBool());
        CHECK(r["channels"][1]["availability"]["magnitude_difference_dbfs"]["available"].getBool());
    }
    gain[37] = 0.75f;
    const auto spike = write_comparison_wav(dir / "spike.wav", {quiet, gain});
    const auto null = compare_json({ref, spike, "--mode", "null"}, 1);
    CHECK(null["worst_channel"].get<int>() == 1);
    CHECK(null["worst_frame"].get<int>() == 37);
    CHECK(std::abs(null["residual_dbfs"].get<double>() - 20 * std::log10(0.25)) < 1e-10);

    const auto empty = write_comparison_wav(dir / "empty.wav", {{0.0f}});
    const auto full = write_comparison_wav(dir / "full.wav", {{1.0f}});
    const auto equal = compare_json({empty, full, "--mode", "spectral", "--tolerance", "0"}, 1);
    CHECK(equal["residual_dbfs"].get<double>() == 0.0);
    compare_json({full, full, "--mode", "spectral", "--tolerance", "-200"}, 2);
    compare_json({full, full, "--mode", "spectral", "--tolerance", "-199.99"}, 0);
    const auto silent = compare_json({empty, empty, "--mode", "spectral"}, 2);
    CHECK_FALSE(silent["channels"][0].hasObjectMember("magnitude_difference_dbfs"));
    CHECK_FALSE(silent["channels"][0]["reason"].getString().empty());
    compare_json({empty, empty}, 0);
    fs::remove_all(dir);
}

TEST_CASE("audio validate compare refuses invalid pairs and malformed options even before json",
          "[cli][shellout][audio-validate][spectral]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-compare-invalid");
    fs::create_directories(dir);
    const auto ref = write_comparison_wav(dir / "ref.wav", {{0.5f, 0.25f}});
    const auto rate = write_comparison_wav(dir / "rate.wav", {{0.5f, 0.25f}}, 44100);
    const auto corrupt = (dir / "corrupt.wav").string();
    std::ofstream(corrupt) << "broken";
    for (const auto& file : {rate, corrupt}) {
        const auto r = compare_json({ref, file, "--mode", "spectral"}, 2);
        CHECK(r["method"].getString() == "spectral");
        const auto human =
            run_pulp({"audio", "validate", "compare", ref, file, "--mode", "spectral"});
        CHECK(human.exit_code == 2);
        CHECK_FALSE(human.stderr_output.empty());
    }
    // A permissive WAV decoder recovers two frames which exactly match ref.
    const auto cut = write_comparison_wav(dir / "cut.wav", {{0.5f, 0.25f, 0.125f}});
    fs::resize_file(cut, fs::file_size(cut) - sizeof(float));
    const auto partial = compare_json({ref, cut, "--mode", "spectral"}, 2);
    CHECK(partial["reason"].getString().find("truncated") != std::string_view::npos);
    const auto missing_tail = compare_json({cut, ref, "--mode", "null"}, 2);
    CHECK(missing_tail["reason"].getString().find("Reference is truncated") !=
          std::string_view::npos);
    const auto human = run_pulp({"audio", "validate", "compare", ref, cut, "--mode", "spectral"});
    CHECK(human.exit_code == 2);
    CHECK(human.stderr_output.find("Candidate is truncated") != std::string::npos);
    const auto short_file = write_comparison_wav(dir / "short.wav", {{0.5f}});
    const auto stereo = write_comparison_wav(dir / "stereo.wav", {{0.5f, 0.25f}, {0.0f, 0.0f}});
    const auto nan =
        write_comparison_wav(dir / "nan.wav", {{0.5f, std::numeric_limits<float>::quiet_NaN()}});
    for (const auto& file : {short_file, stereo, nan, (dir / "missing.wav").string()})
        compare_json({ref, file, "--mode", "spectral"}, 2);
    for (const auto* bad : {"abc", "NaN", "inf", "", "-30dB"})
        compare_json({ref, ref, "--mode", "spectral", "--tolerance", bad}, 2);
    for (const auto& args : std::vector<std::vector<std::string>>{
             {ref},
             {ref, ref, "--mode", "bad"},
             {ref, ref, "--mode"},
             {ref, ref, "--mode", "spectral", "--tolerance"},
             {ref, ref, "--mode", "spectral", "--mode", "null"},
             {ref, ref, "--tolerance", "-70", "--tolerance", "-40"},
             {ref, ref, "--json"},
             {ref, ref, "--unknown"}})
        compare_json(args, 2);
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
