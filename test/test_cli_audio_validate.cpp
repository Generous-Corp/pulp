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
#include "support/wav_fixture_builders.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <choc/text/choc_JSON.h>
#include <pulp/audio/audio_file.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <random>
#include <span>
#include <string_view>
#include <utility>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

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

template <typename Generator>
fs::path write_generated_wav(const fs::path& path, double sample_rate, int frames,
                             Generator generator) {
    pulp::audio::AudioFileData data;
    data.sample_rate = static_cast<uint32_t>(sample_rate);
    data.channels.resize(1);
    auto& ch = data.channels[0];
    ch.resize(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i)
        ch[static_cast<std::size_t>(i)] =
            static_cast<float>(generator(i, static_cast<double>(i) / sample_rate));
    REQUIRE(pulp::audio::write_wav_file(path.string(), data, pulp::audio::WavBitDepth::Float32));
    return path;
}

fs::path write_tones_wav(const fs::path& path, double sample_rate, int frames,
                         std::span<const std::pair<double, double>> tones) {
    return write_generated_wav(path, sample_rate, frames, [&](int, double t) {
        double value = 0.0;
        for (const auto& [hz, amplitude] : tones)
            value += amplitude * std::sin(2.0 * std::numbers::pi * hz * t);
        return value;
    });
}

fs::path write_am_wav(const fs::path& path, double sample_rate, int frames, double carrier_hz,
                      double modulation_hz, double depth, double spur_hz, double spur_amplitude) {
    return write_generated_wav(path, sample_rate, frames, [&](int, double t) {
        const double am = (1.0 + depth * std::sin(2.0 * std::numbers::pi * modulation_hz * t)) *
                          std::sin(2.0 * std::numbers::pi * carrier_hz * t);
        const double spur = spur_amplitude * std::sin(2.0 * std::numbers::pi * spur_hz * t);
        return am + spur;
    });
}

fs::path write_nyquist_sideband_wav(const fs::path& path, double sample_rate, int frames,
                                    double carrier_hz, double nyquist_amplitude) {
    return write_generated_wav(path, sample_rate, frames, [&](int i, double t) {
        return 0.5 * std::sin(2.0 * std::numbers::pi * carrier_hz * t) +
               nyquist_amplitude * ((i & 1) == 0 ? 1.0 : -1.0);
    });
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

void set_riff_size(const fs::path& path, std::uint32_t size) {
    std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
    REQUIRE(stream.is_open());
    stream.seekp(4);
    for (unsigned shift = 0; shift < 32; shift += 8)
        stream.put(static_cast<char>((size >> shift) & 0xffu));
    REQUIRE(stream.good());
}

void append_chunk_bytes(const fs::path& path, const char* bytes, std::size_t size) {
    std::ofstream stream(path, std::ios::binary | std::ios::app);
    stream.write(bytes, static_cast<std::streamsize>(size));
    REQUIRE(stream.good());
    stream.close();
    set_riff_size(path, static_cast<std::uint32_t>(fs::file_size(path) - 8));
}

choc::value::Value gate_report(const fs::path& path, int expected_exit) {
    const auto result = run_pulp({"audio", "validate", "gate", path.string(), "--json"});
    INFO(result.stderr_output);
    REQUIRE(result.exit_code == expected_exit);
    REQUIRE(result.stderr_output.empty());
    return choc::json::parse(result.stdout_output);
}

pulp_test_cli::ProcessResult run_doctor(const fs::path& file,
                                        const std::vector<std::string>& options) {
    std::vector<std::string> args{"audio", "validate", "doctor", file.string()};
    args.insert(args.end(), options.begin(), options.end());
    return run_pulp(args);
}

pulp_test_cli::ProcessResult run_doctor(const fs::path& file,
                                        std::initializer_list<std::string> options) {
    return run_doctor(file, std::vector<std::string>(options));
}

pulp_test_cli::ProcessResult run_operation(const fs::path& file, const char* operation,
                                           const char* first_flag, const char* first_value,
                                           const char* second_flag, const char* second_value,
                                           std::initializer_list<std::string> extra = {}) {
    std::vector<std::string> options{operation, first_flag, first_value, second_flag, second_value};
    options.insert(options.end(), extra.begin(), extra.end());
    options.emplace_back("--json");
    return run_doctor(file, options);
}

pulp_test_cli::ProcessResult run_aliasing(const fs::path& file, const char* fundamental,
                                          const char* harmonics,
                                          std::initializer_list<std::string> extra = {}) {
    return run_operation(file, "--aliasing", "--fundamental", fundamental, "--harmonics", harmonics,
                         extra);
}

pulp_test_cli::ProcessResult run_sidebands(const fs::path& file, const char* carrier,
                                           const char* modulation,
                                           std::initializer_list<std::string> extra = {}) {
    return run_operation(file, "--sidebands", "--carrier", carrier, "--modulation", modulation,
                         extra);
}

choc::value::Value expect_refusal(const pulp_test_cli::ProcessResult& result) {
    REQUIRE(result.exit_code == 2);
    const auto json = choc::json::parse(result.stdout_output);
    CHECK(json["exit_code"].getWithDefault<int64_t>(-1) == 2);
    CHECK_FALSE(json["available"].getWithDefault<bool>(true));
    return json;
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

fs::path write_channels_wav(const fs::path& path, double sample_rate,
                            const std::vector<std::vector<float>>& channels) {
    REQUIRE(!channels.empty());
    const auto frames = channels.front().size();
    for (const auto& channel : channels)
        REQUIRE(channel.size() == frames);
    pulp::audio::AudioFileData data;
    data.sample_rate = static_cast<std::uint32_t>(sample_rate);
    data.channels = channels;
    REQUIRE(pulp::audio::write_wav_file(path.string(), data));
    return path;
}

fs::path write_float_wav(const fs::path& path, double sample_rate,
                         const std::vector<float>& samples) {
    pulp_test::wav::Bytes bytes;
    bytes.reserve(samples.size() * sizeof(float));
    for (const auto sample : samples)
        pulp_test::wav::append_sample(bytes, sample);
    const auto wav = pulp_test::wav::make_wav(
        pulp_test::wav::make_format(3u, 1u, static_cast<std::uint32_t>(sample_rate), 32u), bytes);
    std::ofstream out(path, std::ios::binary);
    REQUIRE(out.good());
    out.write(reinterpret_cast<const char*>(wav.data()), static_cast<std::streamsize>(wav.size()));
    REQUIRE(out.good());
    out.close();
    return path;
}

std::vector<float> sine_samples(double hz, double sample_rate, std::size_t frames, double amplitude,
                                double phase = 0.0) {
    std::vector<float> samples(frames);
    for (std::size_t i = 0; i < frames; ++i)
        samples[i] = static_cast<float>(
            amplitude *
            std::sin(2.0 * std::numbers::pi * hz * static_cast<double>(i) / sample_rate + phase));
    return samples;
}

choc::value::Value loudness_json(const ProcessResult& result) {
    INFO("stdout: " << result.stdout_output);
    INFO("stderr: " << result.stderr_output);
    return choc::json::parse(result.stdout_output);
}

} // namespace

TEST_CASE("audio validate list agrees across formats and rejects unknown flags",
          "[cli][shellout][audio-validate][discovery]") {
    if (!binary_exists())
        SKIP("pulp not built");

    auto plain = run_pulp({"audio", "validate", "list"});
    REQUIRE(plain.exit_code == 0);
    auto result = run_pulp({"audio", "validate", "list", "--json"});
    REQUIRE_FALSE(result.timed_out);
    REQUIRE(result.exit_code == 0);
    REQUIRE(result.stderr_output.empty());
    const auto json = choc::json::parse(result.stdout_output);
    REQUIRE(json["schema"].getString() == "pulp.audio.validate-discovery.v1");
    REQUIRE(json["available"].getBool());
    REQUIRE(json["operations"].size() == 11);
    int paired = 0;
    int cli_only = 0;
    bool found_gate = false;
    for (const auto row : json["operations"]) {
        if (row["mcp"].getBool())
            ++paired;
        else
            ++cli_only;
        if (row["id"].getString() == "gate") {
            found_gate = true;
            CHECK_FALSE(row["mcp"].getBool());
            CHECK(row["next_step"].getString() == "pulp audio validate gate FILE --json");
        }
        const auto label =
            std::string(row["id"].getString()) +
            (row["mcp"].getBool() ? " (MCP " + std::string(row["mcp_operation"].getString()) + ")"
                                  : " (CLI only)");
        CHECK(plain.stdout_output.find(label) != std::string::npos);
        CHECK(plain.stdout_output.find(row["next_step"].getString()) != std::string::npos);
    }
    CHECK(paired == 6);
    CHECK(cli_only == 5);
    CHECK(found_gate);
    const auto bad = run_pulp({"audio", "validate", "list", "--bogus"});
    CHECK(bad.exit_code == 1);
    CHECK(bad.stderr_output.find("--bogus") != std::string::npos);
    CHECK(bad.stderr_output.find("--json") != std::string::npos);
}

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

TEST_CASE("audio validate gate keeps text and JSON exit classes distinct",
          "[cli][shellout][audio-validate][gate]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto clean =
        write_sine_wav(temp_wav("gate-clean.wav"), 440.0, 48000.0, 48000, 0.1f, false);
    const auto passed = run_pulp({"audio", "validate", "gate", clean.string()});
    REQUIRE(passed.exit_code == 0);
    CHECK(passed.stdout_output.find("Audio gate: PASS") != std::string::npos);
    const auto passed_report = gate_report(clean, 0);
    CHECK(passed_report["schema"].getString() == "pulp.audio.render-gate.v1");
    CHECK(passed_report["available"].getBool());
    CHECK(passed_report["passed"].getBool());
    CHECK(passed_report["rules"]["max_tail_growth_db"].get<double>() == 3.0);
    CHECK(passed_report["rules"]["max_dc"].get<double>() == 0.01);
    CHECK(passed_report["exit_code"].get<int>() == 0);

    const auto failed = write_generated_wav(temp_wav("gate-dc.wav"), 48000.0, 48000,
                                            [](int, double) { return 0.1; });
    const auto measured = run_pulp({"audio", "validate", "gate", failed.string()});
    REQUIRE(measured.exit_code == 1);
    CHECK(measured.stdout_output.find("dc_offset") != std::string::npos);
    const auto measured_report = gate_report(failed, 1);
    CHECK(measured_report["available"].getBool());
    CHECK_FALSE(measured_report["passed"].getBool());
    CHECK(measured_report["exit_code"].get<int>() == 1);
    CHECK(measured_report["outcome"]["status"].getString() == "failed");

    const auto unavailable =
        write_generated_wav(temp_wav("gate-rate.wav"), 7000.0, 7000,
                            [](int i, double) { return 0.1 * std::sin(i * 0.1); });
    const auto report = gate_report(unavailable, 2);
    CHECK(report["schema"].getString() == "pulp.audio.render-gate.v1");
    CHECK(report["schema_version"].get<int>() == 1);
    CHECK(report["input"]["sha256"].getString().size() == 64);
    CHECK(report["facts"]["availability"]["true_peak_dbtp"]["available"].getBool() == false);
    CHECK_FALSE(report["facts"].hasObjectMember("true_peak_dbtp"));
    CHECK(report["passed"].getBool() == false);
    CHECK(report["available"].getBool() == false);
    CHECK(report["exit_code"].get<int>() == 2);
    CHECK(report["reason"].getString().find("unavailable") != std::string::npos);
    CHECK(report["outcome"]["status"].getString() == "refused");
    CHECK(report["outcome"]["available"].getBool() == false);
    CHECK(report["outcome"]["exit_code"].get<int>() == 2);
    CHECK(report["outcome"]["passed"].getBool() == false);

    const auto unavailable_text = run_pulp({"audio", "validate", "gate", unavailable.string()});
    CHECK(unavailable_text.exit_code == 2);
    CHECK(unavailable_text.stdout_output.find("Audio gate: UNAVAILABLE") != std::string::npos);
    CHECK(unavailable_text.stdout_output.find("Audio gate: FAIL") == std::string::npos);

    const auto bad_extra = run_pulp({"audio", "validate", "gate", clean.string(), "extra"});
    // This is a usage error, not a measurement refusal; validate documents
    // usage errors as exit 1 separately from unavailable exit 2.
    CHECK(bad_extra.exit_code == 1);
    CHECK(bad_extra.stderr_output.find("unknown gate argument") != std::string::npos);
    CHECK(run_pulp({"audio", "validate", "gate", "--bogus"}).exit_code == 1);
    CHECK(run_pulp({"audio", "validate", "gate", "--json"}).exit_code == 1);

#if !defined(_WIN32) // Windows refuses control characters in file names.
    const auto escaped = write_sine_wav(temp_wav(std::string("gate-escape-\x01\t.wav")), 440.0,
                                        48000.0, 48000, 0.1f, false);
    const auto escaped_report = gate_report(escaped, 0);
    CHECK(escaped_report["input"]["path"].getString() == escaped.filename().string());
#endif
}

TEST_CASE("audio validate gate reads regular targets and refuses pipes through links",
          "[cli][shellout][audio-validate][gate][acquisition]") {
    if (!binary_exists())
        SKIP("pulp not built");
#if !defined(_WIN32)
    const auto directory = unique_temp_dir("pulp-audio-gate-acquisition");
    fs::create_directories(directory);
    const auto pipe = directory / "unwritten.wav";
    REQUIRE(::mkfifo(pipe.c_str(), 0600) == 0);
    const auto refused = run_pulp({"audio", "validate", "gate", pipe.string(), "--json"}, 2000);
    INFO(refused.stderr_output);
    INFO(refused.stdout_output);
    REQUIRE_FALSE(refused.timed_out);
    REQUIRE(refused.exit_code == 2);
    const auto report = choc::json::parse(refused.stdout_output);
    CHECK(report["schema"].getString() == "pulp.audio.render-gate.v1");
    CHECK_FALSE(report["available"].getBool());
    CHECK(report["outcome"]["status"].getString() == "refused");

    const auto regular =
        write_sine_wav(directory / "regular.wav", 440.0, 48000.0, 48000, 0.1f, false);
    const auto passed = gate_report(regular, 0);
    CHECK(passed["input"]["sha256"].getString().size() == 64u);
    CHECK(passed["passed"].getBool());

    const auto regular_link = directory / "latest.wav";
    fs::create_symlink(regular.filename(), regular_link);
    const auto linked = gate_report(regular_link, 0);
    CHECK(linked["input"]["sha256"].getString() == passed["input"]["sha256"].getString());
    CHECK(linked["input"]["path"].getString() == regular_link.filename().string());

    const auto pipe_link = directory / "pipe-link.wav";
    fs::create_symlink(pipe.filename(), pipe_link);
    const auto linked_pipe =
        run_pulp({"audio", "validate", "gate", pipe_link.string(), "--json"}, 2000);
    REQUIRE_FALSE(linked_pipe.timed_out);
    REQUIRE(linked_pipe.exit_code == 2);
    const auto linked_report = choc::json::parse(linked_pipe.stdout_output);
    CHECK_FALSE(linked_report["available"].getBool());
    CHECK(linked_report["outcome"]["status"].getString() == "refused");
    fs::remove_all(directory);
#endif
}

TEST_CASE("audio validate gate hashes the complete WAV snapshot and refuses a partial payload",
          "[cli][shellout][audio-validate][gate][snapshot]") {
    if (!binary_exists())
        SKIP("pulp not built");

    // This fixture is an exact 44-byte IEEE float WAV header followed by
    // 9,600 zero float32 samples. The digest covers the whole original file.
    const auto complete =
        write_float_wav(temp_wav("gate-snapshot.wav"), 48000.0, std::vector<float>(9600, 0.0f));
    REQUIRE(fs::file_size(complete) == 38444u);
    const auto whole_report = gate_report(complete, 2);
    CHECK(whole_report["input"]["sha256"].getString() ==
          "55d9e8d914a2a23c8ece747e41797f3f5698a55738461b7dd89af870c44ae9ec");

    const auto partial = temp_wav("gate-snapshot-partial.wav");
    fs::copy_file(complete, partial, fs::copy_options::overwrite_existing);
    fs::resize_file(partial, fs::file_size(partial) - sizeof(float));
    for (const auto& args :
         {std::vector<std::string>{"audio", "validate", "gate", partial.string()},
          std::vector<std::string>{"audio", "validate", "gate", partial.string(), "--json"}}) {
        const auto result = run_pulp(args);
        REQUIRE(result.exit_code == 2);
        if (args.back() == "--json") {
            REQUIRE(result.stderr_output.empty());
            const auto report = choc::json::parse(result.stdout_output);
            CHECK(report["schema"].getString() == "pulp.audio.render-gate.v1");
            CHECK_FALSE(report["available"].getBool());
            CHECK_FALSE(report["passed"].getBool());
            CHECK(report["outcome"]["status"].getString() == "refused");
            CHECK(report["input"]["sha256"].getString().size() == 64u);
            CHECK_FALSE(report["facts"]["availability"]["true_peak_dbtp"]["available"].getBool());
        } else {
            CHECK(result.stdout_output.empty());
            CHECK(result.stderr_output.find("complete WAV") != std::string::npos);
        }
    }
    const auto malformed = temp_wav("gate-malformed.wav");
    write_text(malformed, "not a WAV");
    const auto bad_report = gate_report(malformed, 2);
    CHECK(bad_report["schema"].getString() == "pulp.audio.render-gate.v1");
    CHECK(bad_report["exit_code"].get<int>() == 2);
    CHECK_FALSE(bad_report["available"].getBool());
    CHECK(bad_report["reason"].getString().find("decode complete WAV") != std::string_view::npos);

    const auto missing = temp_wav("gate-missing.wav");
    fs::remove(missing);
    const auto absent_report = gate_report(missing, 2);
    CHECK_FALSE(absent_report["available"].getBool());
    CHECK(absent_report["outcome"]["status"].getString() == "refused");
    CHECK_FALSE(absent_report["input"].hasObjectMember("sha256"));

#if !defined(_WIN32)
    const auto invalid_name =
        temp_wav(std::string("gate-byte-") + static_cast<char>(0xff) + ".wav");
    const auto invalid = run_pulp({"audio", "validate", "gate", invalid_name.string(), "--json"});
    REQUIRE(invalid.exit_code == 2);
    CHECK(invalid.stdout_output.find("\\u00ff") != std::string::npos);
    const auto invalid_report = choc::json::parse(invalid.stdout_output);
    CHECK(invalid_report["outcome"]["status"].getString() == "refused");
#endif

    const auto envelope = temp_wav("gate-outer-envelope.wav");
    fs::copy_file(complete, envelope, fs::copy_options::overwrite_existing);
    set_riff_size(envelope, static_cast<std::uint32_t>(fs::file_size(envelope) - 8 + 4096));
    const auto outer_report = gate_report(envelope, 2);
    CHECK_FALSE(outer_report["available"].getBool());
    CHECK(outer_report["reason"].getString().find("envelope") != std::string_view::npos);

    const auto clean_trailer =
        write_sine_wav(temp_wav("gate-trailer-clean.wav"), 440.0, 48000.0, 48000, 0.1f, false);
    const auto chunk = temp_wav("gate-incomplete-list.wav");
    fs::copy_file(clean_trailer, chunk, fs::copy_options::overwrite_existing);
    constexpr char incomplete_list[] = {'L', 'I', 'S', 'T', 16, 0, 0, 0, 'I', 'N', 'F', 'O'};
    append_chunk_bytes(chunk, incomplete_list, sizeof(incomplete_list));
    const auto incomplete_report = gate_report(chunk, 2);
    CHECK_FALSE(incomplete_report["available"].getBool());
    CHECK(incomplete_report["reason"].getString().find("chunk") != std::string_view::npos);

    for (std::size_t count = 1; count < 8; ++count) {
        const auto short_header = temp_wav("gate-short-header-" + std::to_string(count) + ".wav");
        fs::copy_file(clean_trailer, short_header, fs::copy_options::overwrite_existing);
        append_chunk_bytes(short_header, incomplete_list, count);
        const auto report = gate_report(short_header, 2);
        CHECK_FALSE(report["available"].getBool());
        CHECK(report["reason"].getString().find("chunk") != std::string_view::npos);
    }

    constexpr char second_data[] = {'d', 'a', 't', 'a', 32, 0, 0, 0, 0, 0};
    const auto second = temp_wav("gate-second-data-short.wav");
    fs::copy_file(clean_trailer, second, fs::copy_options::overwrite_existing);
    append_chunk_bytes(second, second_data, sizeof(second_data));
    const auto second_report = gate_report(second, 2);
    CHECK_FALSE(second_report["available"].getBool());

    constexpr char complete_list[] = {'L', 'I', 'S', 'T', 4, 0, 0, 0, 'I', 'N', 'F', 'O'};
    const auto metadata = temp_wav("gate-complete-list.wav");
    fs::copy_file(clean_trailer, metadata, fs::copy_options::overwrite_existing);
    append_chunk_bytes(metadata, complete_list, sizeof(complete_list));
    CHECK(gate_report(metadata, 0)["passed"].getBool());
}

TEST_CASE("audio validate gate preserves typed reasons and non-finite timing in JSON",
          "[cli][shellout][audio-validate][gate][reasons]") {
    if (!binary_exists())
        SKIP("pulp not built");

    const auto silent = write_generated_wav(temp_wav("gate-silent-reason.wav"), 48000.0, 48000,
                                            [](int, double) { return 0.0; });
    const auto silent_report = gate_report(silent, 2);
    CHECK(silent_report["facts"]["availability"]["true_peak_dbtp"]["available"].getBool());
    CHECK(silent_report["facts"]["availability"]["true_peak_dbtp"]["reason"].getString() ==
          "measured digital zero");
    CHECK_FALSE(silent_report["facts"]["availability"]["tail_growth_db"]["available"].getBool());
    CHECK(silent_report["facts"]["availability"]["lufs_integrated"]["reason"].getString() ==
          "capture is too short or has no gated loudness");

    std::vector<float> falling(48000, 0.0f);
    for (std::size_t i = 0; i < 43200; ++i)
        falling[i] =
            static_cast<float>(0.1 * std::sin(2.0 * std::numbers::pi * 440.0 * i / 48000.0));
    const auto falling_path = write_float_wav(temp_wav("gate-falling-tail.wav"), 48000.0, falling);
    const auto falling_report = gate_report(falling_path, 0);
    CHECK(falling_report["passed"].getBool());
    CHECK(falling_report["facts"]["availability"]["tail_growth_db"]["available"].getBool());
    CHECK(falling_report["facts"]["availability"]["tail_growth_db"]["reason"].getString() ==
          "tail falls to silence");

    std::vector<float> nonfinite(48000, 0.1f);
    nonfinite[24000] = std::numeric_limits<float>::quiet_NaN();
    const auto nonfinite_path =
        write_float_wav(temp_wav("gate-nonfinite-timing.wav"), 48000.0, nonfinite);
    const auto nonfinite_report = gate_report(nonfinite_path, 2);
    bool found_timed_nonfinite = false;
    for (const auto& finding : nonfinite_report["findings"]) {
        if (finding["code"].getString() == "non_finite") {
            found_timed_nonfinite = true;
            CHECK(finding["at_seconds"].get<double>() == Catch::Approx(0.5));
        }
    }
    CHECK(found_timed_nonfinite);

    // Distinct first channels avoid mono collapse. Two identical nonzero
    // windows give a measured 0 dB tail change, including for wide layouts.
    const auto left_window = sine_samples(440.0, 48000.0, 4800, 0.1);
    const auto right_window = sine_samples(660.0, 48000.0, 4800, 0.1);
    auto left = left_window;
    auto right = right_window;
    left.insert(left.end(), left_window.begin(), left_window.end());
    right.insert(right.end(), right_window.begin(), right_window.end());
    const auto has_code = [](const auto& report, std::string_view code) {
        for (const auto& finding : report["findings"])
            if (finding["code"].getString() == code)
                return true;
        return false;
    };
    for (const std::size_t channel_count : {7u, 9u, 17u}) {
        std::vector<std::vector<float>> channels(channel_count, left);
        channels[1] = right;
        const auto path = write_channels_wav(
            temp_wav("gate-layout-" + std::to_string(channel_count) + ".wav"), 48000.0, channels);
        const auto report = gate_report(path, 0);
        CHECK(report["passed"].getBool());
        CHECK(report["facts"]["tail_growth_db"].get<double>() == Catch::Approx(0.0));
        CHECK(report["facts"]["availability"]["lufs_integrated"]["reason"].getString() ==
              (channel_count == 17 ? "unsupported channel count" : "unsupported channel layout"));
    }

    const auto identical_path =
        write_channels_wav(temp_wav("gate-identical-stereo.wav"), 48000.0, {left, left});
    const auto identical_report = gate_report(identical_path, 1);
    CHECK(has_code(identical_report, "mono_collapse"));
    CHECK_FALSE(has_code(identical_report, "unavailable"));

    const auto one_window_path =
        write_channels_wav(temp_wav("gate-one-window.wav"), 48000.0, {left_window, right_window});
    const auto one_window_report = gate_report(one_window_path, 2);
    CHECK(has_code(one_window_report, "unavailable"));
    CHECK_FALSE(has_code(one_window_report, "mono_collapse"));
    CHECK(one_window_report["facts"]["availability"]["tail_growth_db"]["reason"].getString() ==
          "missing non-zero prior analysis window");
    CHECK(one_window_report["input"]["sha256"].getString().size() == 64u);

    const auto short_identical_path = write_channels_wav(temp_wav("gate-short-identical.wav"),
                                                         48000.0, {left_window, left_window});
    const auto short_identical_report = gate_report(short_identical_path, 2);
    CHECK(has_code(short_identical_report, "unavailable"));
    CHECK(has_code(short_identical_report, "mono_collapse"));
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
        CHECK(r.stdout_output.find("--loudness") != std::string::npos);
        if (args.size() > 1 && args[1] == "validate") {
            CHECK(r.stdout_output.find("--harmonics 64") != std::string::npos);
            CHECK(r.stdout_output.find("--max-order 8") != std::string::npos);
            CHECK(r.stdout_output.find("no modeled fold sites") != std::string::npos);
            CHECK(r.stdout_output.find("largest power of two") != std::string::npos);
            CHECK(r.stdout_output.find("20 Hz to 20 kHz") != std::string::npos);
            CHECK(r.stdout_output.find("at least 40 kHz") != std::string::npos);
            CHECK(r.stdout_output.find("--offset 0 frames") != std::string::npos);
            CHECK(r.stdout_output.find("--length is aliasing-only") != std::string::npos);
            CHECK(r.stdout_output.find("--wav-format float32") != std::string::npos);
            CHECK(
                r.stdout_output.find("Example: pulp audio validate doctor tone.wav --sidebands") !=
                std::string::npos);
        }
        CHECK(r.stderr_output.find("Unknown") == std::string::npos);
    }
    const auto doctor_help = run_pulp({"audio", "validate", "doctor", "--help"});
    REQUIRE(doctor_help.exit_code == 0);
    CHECK(doctor_help.stdout_output.find("LUFS") != std::string::npos);
    CHECK(doctor_help.stdout_output.find("LRA") != std::string::npos);
    CHECK(doctor_help.stdout_output.find("--lra-max 15") != std::string::npos);
    CHECK(doctor_help.stdout_output.find("-70 LUFS") != std::string::npos);
    CHECK(doctor_help.stdout_output.find("dBTP") != std::string::npos);
    CHECK(doctor_help.stdout_output.find("0.4 s") != std::string::npos);
    CHECK(doctor_help.stdout_output.find("3.0 s") != std::string::npos);
    CHECK(doctor_help.stdout_output.find("channel order") != std::string::npos);
    CHECK(doctor_help.stdout_output.find("LFE") != std::string::npos);
    CHECK(doctor_help.stdout_output.find("exits 1") != std::string::npos);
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
        for (const auto freq :
             {"", "nan", "inf", "1e-400", "-1e-400", "24001", "-1", "44,", "12,,41"}) {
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
        const auto mixed = run_pulp({"audio", "validate", "doctor", "--json", wet, "--phase", "750",
                                     "--reference", dry, "--channel", "1", "--loudness"});
        CHECK(mixed.exit_code == 2);
    }
    fs::remove_all(dir);
}

TEST_CASE("audio help explains how to check a reported latency against two files",
          "[cli][shellout][audio-validate][file-latency][latency-help]") {
    if (!binary_exists())
        SKIP("pulp not built");
    for (const auto& args :
         std::vector<std::vector<std::string>>{{"--help"},
                                               {"audio", "--help"},
                                               {"audio", "validate", "--help"},
                                               {"audio", "validate", "doctor", "--help"}}) {
        const auto r = run_pulp(args);
        REQUIRE(r.exit_code == 0);
        if (args.size() == 1) {
            CHECK(r.stdout_output.find("group delay, latency") != std::string::npos);
            continue;
        }
        CHECK(r.stdout_output.find("wet.wav --latency --reference dry.wav "
                                   "--reported-samples 13 --json") != std::string::npos);
        if (args.size() == 2) {
            CHECK(r.stdout_output.find("--input-signal impulse:0 --latency-report latency.json") !=
                  std::string::npos);
            CHECK(r.stdout_output.find("audio render --help") != std::string::npos);
        } else {
            // The example must not mask a broken option in the usage line.
            CHECK(r.stdout_output.find("<wet.wav> --latency --reference <dry.wav>") !=
                  std::string::npos);
            CHECK(r.stdout_output.find("--latency-policy delayed-null|marker") !=
                  std::string::npos);
        }
        CHECK(r.stderr_output.find("Unknown") == std::string::npos);
    }
}

TEST_CASE("offline latency distinguishes a false report, drift and an inconclusive capture",
          "[cli][shellout][audio-validate][file-latency]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-paired-latency");
    fs::create_directories(dir);
    const auto write = [&](const std::string& name, const std::vector<float>& input, int delay,
                           unsigned rate = 48000, int channels = 1) {
        pulp::audio::AudioFileData file;
        file.sample_rate = rate;
        file.channels.resize(channels, std::vector<float>(input.size()));
        auto& out = file.channels.back();
        std::copy_n(input.begin(), input.size() - delay, out.begin() + delay);
        const auto path = dir / name;
        REQUIRE(
            pulp::audio::write_wav_file(path.string(), file, pulp::audio::WavBitDepth::Float32));
        return path.string();
    };
    // Keep the CLI oracle independent of the renderer and its PRNG.
    std::mt19937 generator(12345);
    std::vector<float> samples(1001);
    for (float& sample : samples)
        sample = static_cast<float>(generator() >> 8) / 16777216.0f - 0.5f;
    const auto dry = write("dry.wav", samples, 0);
    const auto wet = write("delayed sample.wav", samples, 13);
    const auto check = [&](const std::string& input, const std::string& output,
                           std::vector<std::string> flags, int code) {
        flags.insert(flags.begin(), {"audio", "validate", "doctor", output, "--latency",
                                     "--reference", input, "--json"});
        const auto r = run_pulp(flags);
        INFO(r.stderr_output);
        INFO(r.stdout_output);
        REQUIRE(r.exit_code == code);
        const auto doc = choc::json::parse(r.stdout_output);
        CHECK(doc["exit_code"].get<int>() == code);
        if (code == 2)
            CHECK(r.stderr_output.find("Cannot measure") != std::string::npos);
        CHECK(doc["available"].getBool() == (code != 2));
        CHECK(doc["reason"].getString().empty() == (code == 0));
        CHECK(doc["gates_failure"].getBool() == (code != 0));
        CHECK(doc["contract_outcome"].getString() == (code == 2   ? "inconclusive"
                                                      : code == 1 ? "violated"
                                                                  : "satisfied"));
        for (const auto key :
             {"reported_samples", "final_reported_samples", "measured_samples", "delta_samples",
              "expected_samples", "null_depth_db", "ambiguity_margin_db", "tolerance_samples",
              "max_delay_samples", "input_marker_frame", "intrinsic_response_offset"}) {
            CAPTURE(key);
            const auto state = doc["availability"][key];
            CHECK(state["available"].getBool() == doc.hasObjectMember(key));
            CHECK(state["reason"].getString().empty() == doc.hasObjectMember(key));
        }
        return doc;
    };

    SECTION("timing options without a measurement selector give a usable refusal") {
        const auto missing = [&](const char* option, const char* value, const char* selector) {
            CAPTURE(option);
            const auto r = run_pulp(
                {"audio", "validate", "doctor", wet, "--reference", dry, option, value, "--json"});
            INFO(r.stderr_output);
            CHECK(r.exit_code == 2);
            if (r.exit_code != 2)
                return;
            const auto doc = choc::json::parse(r.stdout_output);
            CHECK(doc["exit_code"].get<int>() == 2);
            CHECK_FALSE(doc["available"].getBool());
            CHECK(doc["reason"].getString().find(selector) != std::string_view::npos);
        };
        missing("--reported-samples", "13", "--latency");
        missing("--latency-policy", "marker", "--latency");
    }
    SECTION("the default search fits three seconds of stereo without relaxing an explicit limit") {
        samples.resize(3 * 48000);
        for (auto& x : samples)
            x = static_cast<float>(generator() >> 8) / 16777216.0f - 0.5f;
        const auto before = write("dry-stereo.wav", samples, 0, 48000, 2);
        const auto after = write("wet-stereo.wav", samples, 13, 48000, 2);
        const auto capped =
            check(before, after, {"--reported-samples", "13", "--latency-max-delay", "8192"}, 2);
        CHECK_FALSE(capped.hasObjectMember("measured_samples"));
        const auto automatic = check(before, after, {"--reported-samples", "13"}, 0);
        CHECK(automatic["measured_samples"].get<int>() == 13);
        const auto limit = automatic["max_delay_samples"].get<int>();
        REQUIRE(limit >= 13);
        REQUIRE(limit < 8192);
        const auto cost = [&](int n) { return (samples.size() - n) * 2ULL * (n + 1); };
        CHECK(cost(limit) <= (1ULL << 31));
        CHECK(cost(limit + 1) > (1ULL << 31));
    }
    SECTION("independent latency resource limits refuse each operand") {
        // A complete PCM16 file occupies half its decoded size. Extend the
        // file after its marker so the test need not allocate the samples.
        const auto impulse = [&](std::uint16_t channels, std::uint32_t frames) {
            using namespace pulp_test::wav;
            const auto path =
                dir / (std::to_string(channels) + "-" + std::to_string(frames) + ".wav");
            const auto size = frames * channels * 2u;
            auto header = make_wav(make_format(1, channels, 48000, 16), {0, 64});
            set_u32(header, 4, 36u + size);
            set_u32(header, 40, size);
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(header.data()),
                      static_cast<std::streamsize>(header.size()));
            out.close();
            REQUIRE(out.good());
            fs::resize_file(path, 44u + size);
            return path.string();
        };
        const std::vector<std::string> flags{"--latency-policy", "marker", "--reported-samples",
                                             "0"};
        for (const bool test_size : {true, false}) {
            CAPTURE(test_size);
            const auto limit = test_size ? impulse(1, 1u << 24) : impulse(64, 128);
            const auto over = test_size ? impulse(1, (1u << 24) + 1) : impulse(65, 128);
            CHECK(check(limit, limit, flags, 0)["measured_samples"].get<int>() == 0);
            const auto input = check(over, wet, flags, 2);
            const auto output = check(dry, over, flags, 2);
            CHECK(input["reason"].getString().starts_with(
                "Reference exceeds 64 MiB decoded or 64 channels"));
            CHECK(output["reason"].getString().starts_with(
                "Output exceeds 64 MiB decoded or 64 channels"));
            CHECK_FALSE(input.hasObjectMember("measured_samples"));
            CHECK_FALSE(output.hasObjectMember("measured_samples"));
        }
    }
    SECTION("the explicit search ceiling is tested independently of the comparison budget") {
        // Even the rejected request leaves 64 scoring frames and needs
        // only 65,538 * 64 comparisons, well inside the work budget.
        samples.resize(65537 + 64);
        for (float& sample : samples)
            sample = static_cast<float>(generator() >> 8) / 16777216.0f - 0.5f;
        const auto audio = write("search.wav", samples, 0);
        const auto at =
            check(audio, audio, {"--reported-samples", "0", "--latency-max-delay", "65536"}, 0);
        CHECK(at["measured_samples"].get<int>() == 0);
        const auto over =
            check(audio, audio, {"--reported-samples", "0", "--latency-max-delay", "65537"}, 2);
        CHECK(over["reason"].getString().find("maximum 65536") != std::string_view::npos);
        CHECK_FALSE(over.hasObjectMember("measured_samples"));
    }
    SECTION("a report of zero is different from no report") {
        const auto zero = check(dry, dry, {"--reported-samples", "0"}, 0);
        CHECK(zero["measured_samples"].get<int>() == 0);
        CHECK(zero["reported_samples"].get<int>() == 0);
        CHECK(zero["report_observation"].getString() == "unobservable");
        CHECK(zero["observation_mode"].getString() == "none");
        CHECK_FALSE(zero.hasObjectMember("final_reported_samples"));
        const auto absent = check(dry, wet, {}, 2);
        CHECK_FALSE(absent.hasObjectMember("reported_samples"));
        CHECK_FALSE(absent["availability"]["reported_samples"]["available"].getBool());
        CHECK(absent["measured_samples"].get<int>() == 13);
        CHECK(absent["availability"]["measured_samples"]["available"].getBool());
    }
    SECTION("measured, reported and expected samples are independent") {
        const auto pass =
            check(dry, wet, {"--reported-samples", "13", "--latency-expect", "13"}, 0);
        CHECK(pass["policy"].getString() == "delayed_passthrough_null");
        CHECK(pass["report_source"].getString() == "caller");
        CHECK(pass["report_status"].getString() == "available");
        CHECK(pass["measured_samples"].get<int>() == 13);
        CHECK(pass["delta_samples"].get<int>() == 0);
        CHECK(pass["null_depth_db"].get<double>() < -100.0);
        CHECK(pass["ambiguity_margin_db"].get<double>() > 12.0);
        for (const auto key : {"reported_samples", "measured_samples", "delta_samples",
                               "expected_samples", "null_depth_db", "ambiguity_margin_db"}) {
            CHECK(pass["availability"][key]["available"].getBool());
            CHECK(pass["availability"][key]["reason"].getString().empty());
        }
        const auto fail = check(dry, wet, {"--reported-samples", "12"}, 1);
        CHECK(fail["delta_samples"].get<int>() == 1);
        CHECK(fail["measurement_status"].getString() == "mismatch");
        const auto drift =
            check(dry, wet, {"--reported-samples", "13", "--latency-expect", "12"}, 1);
        CHECK(drift["measurement_status"].getString() == "match");
        CHECK(drift["expected_samples"].get<int>() == 12);
        const auto pinned = check(
            dry, wet,
            {"--reported-samples", "14", "--latency-expect", "12", "--latency-tolerance", "1"}, 1);
        CHECK(pinned["measurement_status"].getString() == "match");
        CHECK(pinned["report_observation"].getString() == "unobservable");
        const auto reason = pinned["reason"].getString();
        CHECK(reason.find("measured 13") != std::string_view::npos);
        CHECK(reason.find("supplied 14") != std::string_view::npos);
        CHECK(reason.find("expected 12") != std::string_view::npos);
        CHECK(reason.find("host") == std::string_view::npos);
        CHECK(reason.find("changed") == std::string_view::npos);
        check(dry, wet, {"--reported-samples", "12", "--latency-tolerance", "1"}, 0);
        check(dry, wet, {"--reported-samples", "13", "--latency-max-delay", "8"}, 2);
    }
    SECTION("a latency assertion allows small residuals but rejects non-unity processing") {
        // Aperiodic signs keep energy constant over all search windows.
        for (auto& sample : samples)
            sample = sample < 0 ? -0.25f : 0.25f;
        const auto input = write("bipolar.wav", samples, 0);
        for (float error : {0.0005f, 0.002f}) {
            auto scaled = samples;
            for (auto& sample : scaled)
                sample *= 1.0f - error;
            const int code = error < 0.001f ? 0 : 2;
            const auto reading =
                check(input, write("scaled.wav", scaled, 0), {"--reported-samples", "0"}, code);
            CHECK(reading.hasObjectMember("measured_samples") == (code == 0));
            REQUIRE(reading.hasObjectMember("null_depth_db"));
            CHECK(std::abs(reading["null_depth_db"].get<double>() - 20.0 * std::log10(error)) <
                  0.01);
        }
    }
    SECTION("an incomplete WAV cannot pass by matching the other file's frame count") {
        check(dry, wet, {"--reported-samples", "13"}, 0);
        samples.push_back(0.0f);
        const auto partial = [&](const std::string& name, int offset) {
            const auto path = write(name, samples, offset);
            fs::resize_file(path, fs::file_size(path) - sizeof(float));
            return path;
        };
        const auto in = check(partial("partial-in.wav", 0), wet, {"--reported-samples", "13"}, 2);
        const auto out =
            check(dry, partial("partial-out.wav", 13), {"--reported-samples", "13"}, 2);
        for (const auto* result : {&in, &out}) {
            CHECK_FALSE(result->hasObjectMember("measured_samples"));
            CHECK((*result)["reason"].getString().find("truncated") != std::string_view::npos);
            CHECK((*result)["policy"].getString() == "delayed_passthrough_null");
        }
    }
    SECTION("a matching tail cannot prove a single delay for the whole capture") {
        samples[0] = samples[1] = 0.0f;
        samples[2] = 0.9f;
        const auto before = write("stable.wav", samples, 0);
        const auto clean =
            check(before, before, {"--reported-samples", "0", "--latency-max-delay", "8"}, 0);
        std::swap(samples[2], samples[3]);
        const auto after = write("drift.wav", samples, 0);
        const auto drift =
            check(before, after, {"--reported-samples", "0", "--latency-max-delay", "8"}, 2);
        CHECK_FALSE(drift.hasObjectMember("measured_samples"));
        CHECK(drift["null_depth_db"].get<double>() > -60.0);
        CHECK_FALSE(drift.hasObjectMember("delta_samples"));
        CHECK(drift["availability"]["ambiguity_margin_db"]["available"].getBool());
        REQUIRE(drift.hasObjectMember("ambiguity_margin_db"));
        CHECK(drift["ambiguity_margin_db"].get<double>() ==
              clean["ambiguity_margin_db"].get<double>());
    }
    SECTION("marker latency subtracts a declared intrinsic response") {
        std::vector<float> impulse(1001);
        impulse[20] = 0.25f;
        const auto input = write("impulse.wav", impulse, 0);
        const auto output = write("response.wav", impulse, 18);
        const std::vector<std::string> flags{
            "--latency-policy",    "marker", "--latency-marker",   "20",
            "--latency-intrinsic", "5",      "--reported-samples", "13"};
        const auto report = check(input, output, flags, 0);
        CHECK(report["policy"].getString() == "marker_offset");
        REQUIRE(report.hasObjectMember("marker_assumption"));
        CHECK(report["marker_assumption"].getString().find("first output onset") !=
              std::string_view::npos);
        CHECK(report["measured_samples"].get<int>() == 13);
        CHECK_FALSE(report.hasObjectMember("null_depth_db"));
        CHECK_FALSE(report["availability"]["null_depth_db"]["available"].getBool());
        CHECK_FALSE(report["availability"]["null_depth_db"]["reason"].getString().empty());
        check(input, write("early.wav", impulse, 17), flags, 1);
        check(input, write("premature.wav", impulse, 4), flags, 2);
        // An isolated click can coincide with the report even when the response is late.
        auto click = impulse;
        click[100] = 0.25f;
        const auto ambiguous = check(input, write("two-onsets.wav", click, 18), flags, 2);
        CHECK_FALSE(ambiguous.hasObjectMember("measured_samples"));
        CHECK_FALSE(ambiguous.hasObjectMember("delta_samples"));
        CHECK(ambiguous["reason"].getString().find("output onset") != std::string_view::npos);
        click[100] = 0.0f;
        click[21] = -0.125f;
        check(input, write("one-region.wav", click, 18), flags, 0);
        // A short final frame after the onset used to leave a perfect match.
        auto longer = impulse;
        longer.push_back(0.0f);
        const auto partial = write("partial-marker.wav", longer, 18);
        fs::resize_file(partial, fs::file_size(output));
        const auto refused = check(input, partial, flags, 2);
        CHECK(refused["policy"].getString() == "marker_offset");
        CHECK(refused["reason"].getString().find("truncated") != std::string_view::npos);
        // A corrupt sample after a valid marker must not be ignored.
        impulse.back() = std::numeric_limits<float>::quiet_NaN();
        check(write("bad-input.wav", impulse, 0), output, flags, 2);
        impulse.back() = 0.0f;
        impulse[90] = 0.25f;
        check(write("duplicate.wav", impulse, 0), output, flags, 2);
    }
    SECTION("ambiguous, silent, malformed and incompatible captures yield no verdict") {
        for (std::size_t i = 0; i < samples.size(); ++i)
            samples[i] = (i % 8 == 0) ? 0.5f : 0.0f;
        const auto periodic = write("periodic.wav", samples, 0);
        const auto ambiguous = check(periodic, periodic, {"--reported-samples", "0"}, 2);
        CHECK_FALSE(ambiguous.hasObjectMember("measured_samples"));
        CHECK_FALSE(ambiguous["availability"]["measured_samples"]["reason"].getString().empty());
        CHECK(ambiguous["availability"]["ambiguity_margin_db"]["available"].getBool());
        CHECK(ambiguous["ambiguity_margin_db"].get<double>() < 12.0);
        const auto silence = write("silent.wav", std::vector<float>(samples.size()), 0);
        check(silence, silence, {"--reported-samples", "0"}, 2);
        std::vector<float> pulse(samples.size());
        pulse[499] = 0.5f;
        const auto noEvidence =
            check(write("outside.wav", pulse, 0), silence, {"--reported-samples", "0"}, 2);
        CHECK_FALSE(noEvidence.hasObjectMember("measured_samples"));
        CHECK_FALSE(noEvidence["availability"]["null_depth_db"]["available"].getBool());
        CHECK_FALSE(noEvidence["availability"]["null_depth_db"]["reason"].getString().empty());
        const auto onEdge = check(write("near.wav", pulse, 0), write("edge.wav", pulse, 1),
                                  {"--reported-samples", "1"}, 0);
        CHECK(onEdge["measured_samples"].get<int>() == 1);
        for (const auto& bad :
             {write("rate.wav", samples, 0, 44100), write("stereo.wav", samples, 0, 48000, 2),
              write("short.wav", std::vector<float>(32), 0), (dir / "absent.wav").string()})
            check(dry, bad, {"--reported-samples", "13"}, 2);
        for (const auto value : {"-1", "2.5", "nan", "2147483648"})
            check(dry, wet, {"--reported-samples", value}, 2);
        check(dry, wet, {"--reported-samples", "13", "--latency-intrinsic", "1"}, 2);
        check(dry, wet, {"--reported-samples", "13", "--latency-max-delay", "0"}, 2);
        check(dry, wet, {"--reported-samples", "13", "--latency-policy", "other"}, 2);
        check(dry, wet, {"--reported-samples", "13", "--reported-samples", "14"}, 2);
        check(dry, wet, {"--reported-samples", "13", "--phase", "750"}, 2);
        check(dry, wet, {"--reported-samples", "13", "--latency-policy", "--json"}, 2);
        check(dry, wet, {"--reported-samples", "13", "--latency-tolerance"}, 2);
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
    const auto fault = write_comparison_wav(dir / "fault.wav", {{0.5f, 0.25f + 1.0f / 256.0f}});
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
    for (const auto* bad : {"abc", "NaN", "inf", "1e-400", "-1e-400", "", "-30dB"}) {
        compare_json({ref, ref, "--mode", "spectral", "--tolerance", bad}, 2);
        compare_json({ref, ref, "--mode", "null", "--tolerance", bad}, 2);
        compare_json({ref, ref, "--tolerance", bad}, 2);
    }
    compare_json({ref, ref, "--mode", "null", "--tolerance", "0"}, 0);
    const auto ordered = compare_json({ref, fault, "--tolerance", "-70", "--mode", "null"}, 1);
    CHECK(ordered["tolerance_dbfs"].get<double>() == -70.0);
    for (const auto& bad : {std::string{}, std::string{"1e-400"}}) {
        const auto human = run_pulp({"audio", "validate", "compare", ref, ref, "--tolerance", bad});
        CHECK(human.exit_code == 1);
        CHECK(human.stderr_output.find("finite dBFS") != std::string::npos);
    }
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

TEST_CASE("audio validate preserves prefix decoding for human null comparisons",
          "[cli][shellout][audio-validate][compare]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto dir = unique_temp_dir("pulp-compare-truncated-prefix");
    fs::create_directories(dir);
    std::vector<float> samples(4801, 0.0f);
    samples.back() = 1.0f;
    const auto reference = write_comparison_wav(dir / "reference.wav", {samples}, 48000);
    const auto candidate = dir / "candidate.wav";
    fs::copy_file(reference, candidate, fs::copy_options::overwrite_existing);
    // Keep the bytes and decoded frame count unchanged, while making the
    // candidate header claim one additional frame. The shared reader reports
    // this as truncated without changing the legacy decoded prefix.
    {
        std::fstream io(candidate, std::ios::in | std::ios::out | std::ios::binary);
        REQUIRE(io.good());
        for (const std::streamoff offset : {std::streamoff{4}, std::streamoff{40}}) {
            std::uint32_t value = 0;
            io.seekg(offset);
            io.read(reinterpret_cast<char*>(&value), sizeof(value));
            REQUIRE(io.good());
            value += static_cast<std::uint32_t>(sizeof(float));
            io.seekp(offset);
            io.write(reinterpret_cast<const char*>(&value), sizeof(value));
            REQUIRE(io.good());
        }
    }

    const auto summary = run_pulp({"audio", "validate", "summarize", candidate.string()});
    CHECK(summary.exit_code == 0);
    CHECK(summary.stderr_output.empty());

    const auto human = run_pulp({"audio", "validate", "compare", reference, candidate.string()});
    CHECK(human.exit_code == 0);
    CHECK(human.stdout_output.find("PASS: ") != std::string::npos);

    const auto strict = compare_json({reference, candidate.string()}, 2);
    CHECK(strict["reason"].getString().find("truncated") != std::string_view::npos);
    const auto loudness =
        run_pulp({"audio", "validate", "doctor", candidate.string(), "--loudness", "--json"});
    CHECK(loudness.exit_code == 2);
    CHECK(loudness_json(loudness)["reason"].getString().find("truncated") !=
          std::string_view::npos);

    const auto shorter =
        write_comparison_wav(dir / "complete-short.wav", {std::vector<float>(4800, 0.0f)}, 48000);
    const auto mismatched = run_pulp({"audio", "validate", "compare", reference, shorter});
    CHECK(mismatched.exit_code == 1);
    CHECK(mismatched.stdout_output.find("shape mismatch") != std::string::npos);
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
        {4100.0, 0.25}, {8200.0, 0.125}, {12300.0, 1.0 / 12.0}, {16400.0, 0.0625}, {20500.0, 0.05}};
    const auto clean =
        write_tones_wav(temp_wav("alias-clean.wav"), sample_rate, frames, clean_tones);
    auto clean_result = run_aliasing(clean, "4100", "20");
    REQUIRE(clean_result.exit_code == 0);
    const auto clean_json = choc::json::parse(clean_result.stdout_output);
    CHECK(clean_json["passed"].getWithDefault<bool>(false));
    CHECK(clean_json["num_harmonics"].getWithDefault<int64_t>(0) == 20);
    for (const auto* key : {"worst_alias_db", "worst_alias_hz", "worst_alias_index"})
        CHECK_FALSE(clean_json.hasObjectMember(key));
    CHECK_FALSE(
        clean_json["availability"]["worst_alias_db"]["available"].getWithDefault<bool>(true));
    CHECK(clean_json.hasObjectMember("max_alias_frequency_hz"));
    CHECK(clean_json.hasObjectMember("detection_floor_db"));
    CHECK(clean_json["availability"]["num_harmonics"]["available"].getWithDefault<bool>(false));
    const auto partial =
        write_tones_wav(temp_wav("alias-partial.wav"), sample_rate, frames, clean_tones);
    const auto partial_size = fs::file_size(partial);
    REQUIRE(partial_size > 4u);
    fs::resize_file(partial, partial_size - 4u);
    const auto partial_result = run_aliasing(partial, "4100", "20");
    REQUIRE(partial_result.exit_code == 2);
    const auto partial_json = choc::json::parse(partial_result.stdout_output);
    CHECK_FALSE(partial_json["available"].getWithDefault<bool>(true));
    CHECK(partial_json["reason"].getWithDefault<std::string>("").find("truncated") !=
          std::string::npos);
    CHECK(partial_result.stderr_output.find("partial WAV") != std::string::npos);
    auto tones_with_fold = clean_tones;
    tones_with_fold.emplace_back(19300.0, 0.025); // h=7 of 4.1 kHz folds here
    const auto folded =
        write_tones_wav(temp_wav("alias-folded.wav"), sample_rate, frames, tones_with_fold);
    auto folded_result = run_aliasing(folded, "4100", "20", {"--max-alias-db", "-40"});
    REQUIRE(folded_result.exit_code == 1);
    const auto folded_json = choc::json::parse(folded_result.stdout_output);
    CHECK_FALSE(folded_json["passed"].getWithDefault<bool>(true));
    CHECK(folded_json.hasObjectMember("worst_alias_db"));
    CHECK(folded_json.hasObjectMember("worst_alias_hz"));
    CHECK(folded_json["availability"]["worst_alias_db"]["reason"]
              .getWithDefault<std::string>("x")
              .empty());
    const auto no_sites = run_aliasing(clean, "4100", "20", {"--max-alias-hz", "1000"});
    REQUIRE(no_sites.exit_code == 2);
    CHECK(no_sites.stderr_output.find("no modeled fold sites") != std::string::npos);
    const auto windowed =
        write_tones_wav(temp_wav("alias-window.wav"), sample_rate, 20019, clean_tones);
    const auto exact_window =
        run_aliasing(windowed, "4100", "20", {"--offset", "10019", "--length", "10000"});
    REQUIRE(exact_window.exit_code == 0);
    const auto exact_window_json = choc::json::parse(exact_window.stdout_output);
    CHECK(exact_window_json["analysis_offset"].getWithDefault<int64_t>(-1) == 10019);
    CHECK(exact_window_json["analysis_length"].getWithDefault<int64_t>(-1) == 10000);
    const auto overrun_window =
        run_aliasing(windowed, "4100", "20", {"--offset", "10020", "--length", "10000"});
    REQUIRE(overrun_window.exit_code == 2);
    CHECK(overrun_window.stderr_output.find("analysis_length exceeds") != std::string::npos);
    const auto to_end_window =
        run_aliasing(windowed, "4100", "20", {"--offset", "10019", "--length", "0"});
    REQUIRE(to_end_window.exit_code == 0);
    const auto to_end_json = choc::json::parse(to_end_window.stdout_output);
    CHECK(to_end_json["analysis_length"].getWithDefault<int64_t>(-1) == 10000);
    const auto below_floor = run_aliasing(clean, "4100", "20", {"--max-alias-db", "-201"});
    REQUIRE(below_floor.exit_code == 2);
    const auto below_floor_json = choc::json::parse(below_floor.stdout_output);
    CHECK_FALSE(below_floor_json["available"].getWithDefault<bool>(true));
    CHECK(below_floor_json["reason"].getWithDefault<std::string>("").find(
              "below the supported detection floor") != std::string::npos);
    auto unmodeled_fold = clean_tones;
    unmodeled_fold.emplace_back(15200.0, 0.025);
    const auto model_limited =
        write_tones_wav(temp_wav("alias-model-limited.wav"), sample_rate, frames, unmodeled_fold);
    const auto model_limited_result =
        run_aliasing(model_limited, "4100", "7", {"--max-alias-db", "-40"});
    REQUIRE(model_limited_result.exit_code == 2);
    const auto model_limited_json = choc::json::parse(model_limited_result.stdout_output);
    CHECK(model_limited_json["model_limited"].getWithDefault<bool>(false));
    CHECK_FALSE(model_limited_json["passed"].getWithDefault<bool>(true));
    CHECK(model_limited_json["reason"].getWithDefault<std::string>("").find(
              "increase --harmonics") != std::string::npos);
    CHECK(model_limited_json["reason"].getWithDefault<std::string>("").find(
              "--wav-format float32") != std::string::npos);
    const auto foreign_alias =
        run_doctor(clean, {"--max-residual-db", "-200", "--aliasing", "--fundamental", "4100",
                           "--harmonics", "20", "--json"});
    REQUIRE(foreign_alias.exit_code == 2);
    const auto foreign_alias_json = choc::json::parse(foreign_alias.stdout_output);
    CHECK_FALSE(foreign_alias_json["available"].getWithDefault<bool>(true));
    CHECK(foreign_alias_json["reason"].getWithDefault<std::string>("").find("not valid") !=
          std::string::npos);
    const auto empty_argument =
        run_doctor(clean, {"", "--aliasing", "--fundamental", "4100", "--json"});
    REQUIRE(empty_argument.exit_code == 2);
    const auto empty_json = choc::json::parse(empty_argument.stdout_output);
    CHECK_FALSE(empty_json["available"].getWithDefault<bool>(true));
    for (const auto& invalid_limit :
         {std::string{}, std::string{"1e-400"}, std::string{"-1e-400"}}) {
        const auto invalid = run_aliasing(clean, "4100", "64", {"--max-alias-db", invalid_limit});
        REQUIRE(invalid.exit_code == 2);
        const auto invalid_json = choc::json::parse(invalid.stdout_output);
        CHECK(invalid_json["exit_code"].getWithDefault<int64_t>(-1) == 2);
        CHECK_FALSE(invalid_json["available"].getWithDefault<bool>(true));
    }
    const auto valid_limit = run_aliasing(folded, "4100", "64", {"--max-alias-db", "-10"});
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
    const auto wav =
        write_sine_wav(temp_wav("alias-collision-3000.wav"), 3000.0, 48000.0, 48000, 1.0f, false);
    const auto result = run_aliasing(wav, "3000", "20");
    const auto json = expect_refusal(result);
    CHECK(json["has_unresolved_in_band_alias"].getWithDefault<bool>(false));
    CHECK(json["reason"].getWithDefault<std::string>("").find("unresolved") != std::string::npos);
    CHECK_FALSE(json.hasObjectMember("worst_alias_hz"));
    auto human = run_doctor(wav, {"--aliasing", "--fundamental", "3000", "--harmonics", "20"});
    REQUIRE(human.exit_code == 2);
    CHECK(human.stdout_output.find("inconclusive") != std::string::npos);
    CHECK(human.stdout_output.find("clean") == std::string::npos);
}
TEST_CASE("audio validate doctor sidebands rejects missing and mixed operation flags",
          "[cli][shellout][audio-validate][sidebands]") {
    if (!binary_exists()) {
        SKIP("pulp not built");
    }
    const auto wav =
        write_am_wav(temp_wav("sidebands.wav"), 48000.0, 65536, 1000.0, 64.0, 0.5, 5000.0, 0.1);
    auto missing_modulation = run_doctor(wav, {"--sidebands", "--carrier", "1000", "--json"});
    REQUIRE(missing_modulation.exit_code == 2);
    REQUIRE(missing_modulation.stderr_output.find("--modulation") != std::string::npos);
    for (const auto& [flag, value] :
         std::array<std::pair<const char*, const char*>, 4>{{{"--channel", "bad"},
                                                             {"--max-residual-db", ""},
                                                             {"--max-residual-db", "1e-400"},
                                                             {"--max-residual-db", "-1e-400"}}}) {
        const auto malformed = run_doctor(wav, {flag, value, "--sidebands", "--carrier", "1500",
                                                "--modulation", "187.5", "--json"});
        const auto json = expect_refusal(malformed);
        CHECK(json["analyzer"].getWithDefault<std::string>("") == "modulation_sidebands");
    }
    auto mixed = run_sidebands(wav, "1000", "64", {"--aliasing", "--fundamental", "3000"});
    REQUIRE(mixed.exit_code == 2);
    REQUIRE(mixed.stderr_output.find("exactly one") != std::string::npos);
    auto fault =
        run_sidebands(wav, "1000", "64", {"--max-residual-db", "-60", "--fft-length", "65536"});
    REQUIRE(fault.exit_code == 1);
    const auto fault_json = choc::json::parse(fault.stdout_output);
    CHECK_FALSE(fault_json["passed"].getWithDefault<bool>(true));
    CHECK(fault_json["availability"]["residual_db"]["reason"]
              .getWithDefault<std::string>("x")
              .empty());
    const auto parent_example = run_sidebands(wav, "1000", "64");
    REQUIRE(parent_example.exit_code == 1);
    const auto parent_example_json = choc::json::parse(parent_example.stdout_output);
    CHECK(parent_example_json["fft_length"].getWithDefault<int64_t>(0) == 16384);
    CHECK_FALSE(parent_example_json["passed"].getWithDefault<bool>(true));
    const auto offset_fixture = write_am_wav(temp_wav("sidebands-offset.wav"), 48000.0, 8205,
                                             4100.0, 500.0, 0.5, 5000.0, 0.1);
    const auto auto_offset = run_sidebands(offset_fixture, "4100", "500",
                                           {"--offset", "4109", "--max-residual-db", "-10"});
    REQUIRE(auto_offset.exit_code == 0);
    const auto auto_offset_json = choc::json::parse(auto_offset.stdout_output);
    CHECK(auto_offset_json["fft_length"].getWithDefault<int64_t>(0) == 4096);
    const auto explicit_offset =
        run_sidebands(offset_fixture, "4100", "500",
                      {"--offset", "4109", "--fft-length", "4096", "--max-residual-db", "-10"});
    REQUIRE(explicit_offset.exit_code == 0);
    CHECK(choc::json::parse(explicit_offset.stdout_output)["fft_length"].getWithDefault<int64_t>(
              0) == 4096);
    const auto explicit_overrun =
        run_sidebands(offset_fixture, "4100", "500", {"--offset", "4109", "--fft-length", "8192"});
    REQUIRE(explicit_overrun.exit_code == 2);
    CHECK(explicit_overrun.stderr_output.find("fit inside") != std::string::npos);
    const auto unresolved_lines = run_sidebands(wav, "9000", "6000", {"--fft-length", "64"});
    REQUIRE(unresolved_lines.exit_code == 2);
    CHECK(unresolved_lines.stderr_output.find("unresolved") != std::string::npos);
    const auto no_residual_bins = run_sidebands(wav, "9000", "0", {"--fft-length", "16"});
    REQUIRE(no_residual_bins.exit_code == 2);
    CHECK(no_residual_bins.stderr_output.find("no residual bins") != std::string::npos);
    const auto off_carrier =
        write_tones_wav(temp_wav("sidebands-off-carrier.wav"), 48000.0, 65536,
                        std::array<std::pair<double, double>, 1>{{{1100.0, 1.0}}});
    const auto off_carrier_result = run_sidebands(off_carrier, "1000", "0");
    REQUIRE(off_carrier_result.exit_code == 2);
    CHECK(off_carrier_result.stderr_output.find("no resolvable energy at the carrier") !=
          std::string::npos);
    const auto explicit_zero =
        write_tones_wav(temp_wav("sidebands-unmodulated.wav"), 48000.0, 65536,
                        std::array<std::pair<double, double>, 1>{{{1000.0, 0.5}}});
    const auto explicit_zero_result = run_sidebands(explicit_zero, "1000", "0");
    REQUIRE(explicit_zero_result.exit_code == 0);
    const auto explicit_zero_json = choc::json::parse(explicit_zero_result.stdout_output);
    CHECK(explicit_zero_json["modulation_hz"].getWithDefault<double>(-1.0) == 0.0);
    const auto nyquist = write_nyquist_sideband_wav(temp_wav("sidebands-nyquist-40k.wav"), 40000.0,
                                                    16384, 5000.0, 0.03125);
    const auto nyquist_result =
        run_sidebands(nyquist, "5000", "0", {"--fft-length", "16384", "--max-residual-db", "-22"});
    REQUIRE(nyquist_result.exit_code == 1);
    const auto nyquist_json = choc::json::parse(nyquist_result.stdout_output);
    CHECK_FALSE(nyquist_json["passed"].getWithDefault<bool>(true));
    CHECK_THAT(nyquist_json["residual_db"].getWithDefault<double>(0.0),
               Catch::Matchers::WithinAbs(-21.0721, 0.1));
    const auto malformed_before_json =
        run_doctor(wav, {"--sidebands", "--carrier", "1000", "--max-order", "oops", "--json"});
    expect_refusal(malformed_before_json);
    const auto oversized = run_sidebands(wav, "1000", "64", {"--fft-length", "1048577"});
    REQUIRE(oversized.exit_code == 2);
    CHECK(oversized.stderr_output.find("supported analysis limit") != std::string::npos);
    for (const auto& foreign : std::vector<std::vector<std::string>>{
             {"--max-alias-db", "-200"}, {"--length", "64"}, {"--fundamental", "10"}}) {
        std::vector<std::string> options{"--sidebands", "--carrier", "1000", "--modulation", "64"};
        options.insert(options.end(), foreign.begin(), foreign.end());
        options.push_back("--json");
        const auto foreign_json = expect_refusal(run_doctor(wav, options));
        CHECK(foreign_json["reason"].getWithDefault<std::string>("").find("not valid") !=
              std::string::npos);
    }
    for (const auto& invalid_limit :
         {std::string{}, std::string{"1e-400"}, std::string{"-1e-400"}}) {
        expect_refusal(run_sidebands(wav, "1000", "64", {"--max-residual-db", invalid_limit}));
    }
    const auto valid_limit = run_sidebands(wav, "1000", "64", {"--max-residual-db", "-10"});
    REQUIRE(valid_limit.exit_code == 0);
    const auto valid_json = choc::json::parse(valid_limit.stdout_output);
    CHECK(valid_json["passed"].getWithDefault<bool>(false));
    CHECK(valid_json["threshold_db"].getWithDefault<double>(0.0) == -10.0);
}
TEST_CASE("audio validate doctor --loudness reports calibrated LUFS, LRA and true peak",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");

    constexpr double sample_rate = 48000.0;
    const auto tone = sine_samples(997.0, sample_rate, static_cast<std::size_t>(sample_rate * 3.0),
                                   std::pow(10.0, -23.0 / 20.0));
    const auto wav =
        write_channels_wav(temp_wav("loudness-calibrated.wav"), sample_rate, {tone, tone});
    const auto result =
        run_pulp({"audio", "validate", "doctor", wav.string(), "--loudness", "--json"});
    REQUIRE(result.exit_code == 0);
    const auto report = loudness_json(result);
    REQUIRE(report["available"].getBool());
    REQUIRE(report["schema_version"].getInt64() == 1);
    REQUIRE(report["analyzer"].getString() == "loudness");
    REQUIRE(report["scenario"].getString() == wav.filename().string());
    for (const auto field : {"integrated_lufs", "lra_lu", "sample_peak_dbfs", "true_peak_dbtp"})
        REQUIRE(report["availability"][field]["available"].getBool());
    REQUIRE(report["availability"]["integrated_lufs"]["reason"].getString().empty());
    REQUIRE(report["availability"]["lra_lu"]["reason"].getString().empty());
    REQUIRE(report["integrated_lufs"].get<double>() == Catch::Approx(-23.0).margin(0.15));
    REQUIRE(report["lra_lu"].get<double>() == Catch::Approx(0.0).margin(0.05));
    REQUIRE(report["duration_seconds"].get<double>() == Catch::Approx(3.0).margin(1.0e-9));
    REQUIRE(report["padding_policy"].getString().find("eligibility uses real frames") !=
            std::string::npos);
    REQUIRE(report["methodology"].getString().find("MultiChannelMeter") != std::string::npos);
}

TEST_CASE("audio validate doctor --loudness measures a non-zero loudness range",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");

    constexpr double sample_rate = 48000.0;
    constexpr std::size_t segment = static_cast<std::size_t>(sample_rate * 5.0);
    auto loud = sine_samples(997.0, sample_rate, segment, 0.2);
    auto quiet = sine_samples(997.0, sample_rate, segment, 0.02);
    loud.insert(loud.end(), quiet.begin(), quiet.end());
    const auto wav = write_channels_wav(temp_wav("loudness-step.wav"), sample_rate, {loud});
    const auto result =
        run_pulp({"audio", "validate", "doctor", wav.string(), "--loudness", "--json"});
    REQUIRE(result.exit_code == 0);
    const auto report = loudness_json(result);
    REQUIRE(report["lra_lu"].get<double>() > 10.0);
    REQUIRE(report["integrated_lufs"].get<double>() > -30.0);
}

TEST_CASE("audio validate doctor --loudness retains the quiet shelf in a 21 LU step",
          "[cli][shellout][audio-validate][loudness][lra]") {
    if (!binary_exists())
        SKIP("pulp not built");

    constexpr int rate = 48000;
    auto samples = sine_samples(1000.0, rate, 6 * rate, std::pow(10.0, -12.0 / 20.0));
    const auto quiet = sine_samples(1000.0, rate, 12 * rate, std::pow(10.0, -33.0 / 20.0));
    samples.insert(samples.end(), quiet.begin(), quiet.end());
    const auto wav = write_float_wav(temp_wav("loudness-21-lu.wav"), rate, samples);
    for (const int limit : {15, 22}) {
        CAPTURE(limit);
        const auto result = run_pulp({"audio", "validate", "doctor", wav.string(), "--loudness",
                                      "--lra-max", std::to_string(limit), "--json"});
        const auto report = loudness_json(result);
        REQUIRE(result.exit_code == (limit == 15 ? 1 : 0));
        CHECK(report["exit_code"].get<int>() == result.exit_code);
        CHECK(report["available"].getBool());
        CHECK(report["limits"]["lra_max"]["passed"].getBool() == (limit == 22));
        CHECK(report["lra_lu"].get<double>() == Catch::Approx(21.0).margin(0.02));
        CHECK(report["integrated_lufs"].get<double>() == Catch::Approx(-15.113).margin(0.01));
        CHECK(report["true_peak_dbtp"].get<double>() == Catch::Approx(-12.0).margin(0.01));
        CHECK(report["frames"].getInt64() == 864000);
        CHECK(report["padded_frames"].getInt64() == 0);
        CHECK(report["methodology"].getString().find("mean linear energy") != std::string::npos);
    }
}

TEST_CASE("audio validate doctor --loudness excludes the LFE from LUFS",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");

    constexpr double sample_rate = 48000.0;
    constexpr std::size_t frames = 144'000;
    const auto programme = sine_samples(997.0, sample_rate, frames, 0.1);
    const auto lfe = sine_samples(997.0, sample_rate, frames, 1.0);
    const std::vector<float> silence(frames, 0.0f);
    const auto without_lfe =
        write_channels_wav(temp_wav("loudness-51-without-lfe.wav"), sample_rate,
                           {programme, programme, silence, silence, silence, silence});
    const auto with_lfe =
        write_channels_wav(temp_wav("loudness-51-with-lfe.wav"), sample_rate,
                           {programme, programme, silence, lfe, silence, silence});
    const auto a =
        run_pulp({"audio", "validate", "doctor", without_lfe.string(), "--loudness", "--json"});
    const auto b =
        run_pulp({"audio", "validate", "doctor", with_lfe.string(), "--loudness", "--json"});
    REQUIRE(a.exit_code == 0);
    REQUIRE(b.exit_code == 0);
    const auto report_a = loudness_json(a);
    const auto report_b = loudness_json(b);
    REQUIRE(report_a["integrated_lufs"].get<double>() ==
            Catch::Approx(report_b["integrated_lufs"].get<double>()).margin(0.1));
    REQUIRE(report_b["true_peak_dbtp"].get<double>() >
            report_a["true_peak_dbtp"].get<double>() + 10.0);
}

TEST_CASE("audio validate doctor --loudness distinguishes sample and true peak",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");

    constexpr double sample_rate = 48000.0;
    const auto tone =
        sine_samples(0.49 * sample_rate, sample_rate, static_cast<std::size_t>(sample_rate * 3.0),
                     0.8, std::numbers::pi / 2.0);
    const auto wav = write_channels_wav(temp_wav("loudness-intersample.wav"), sample_rate, {tone});
    const auto result =
        run_pulp({"audio", "validate", "doctor", wav.string(), "--loudness", "--json"});
    REQUIRE(result.exit_code == 0);
    const auto report = loudness_json(result);
    REQUIRE(report["true_peak_dbtp"].get<double>() >
            report["sample_peak_dbfs"].get<double>() + 0.5);
}

TEST_CASE("audio validate doctor --loudness accepts ordinary above-0 dBFS floats",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto wav = write_float_wav(temp_wav("loudness-above-zero-dbfs.wav"), 48000.0,
                                     sine_samples(997.0, 48000.0, 144'000, 2.0));
    const auto result =
        run_pulp({"audio", "validate", "doctor", wav.string(), "--loudness", "--json"});
    REQUIRE(result.exit_code == 0);
    const auto report = loudness_json(result);
    REQUIRE(report["availability"]["integrated_lufs"]["available"].getBool());
    REQUIRE(report["sample_peak_dbfs"].get<double>() > 0.0);
}

TEST_CASE("audio validate doctor --loudness refuses over-limit and non-finite float samples",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto wav = write_float_wav(temp_wav("loudness-over-limit-samples.wav"), 48000.0,
                                     sine_samples(997.0, 48000.0, 144'000, 1.0e7));
    const auto result =
        run_pulp({"audio", "validate", "doctor", wav.string(), "--loudness", "--json"});
    REQUIRE(result.exit_code == 2);
    const auto report = loudness_json(result);
    REQUIRE(!report.hasObjectMember("sample_peak_dbfs"));
    REQUIRE(!report.hasObjectMember("integrated_lufs"));
    REQUIRE(!report.hasObjectMember("true_peak_dbtp"));
    REQUIRE(!report["availability"]["sample_peak_dbfs"]["available"].getBool());
    REQUIRE(report["availability"]["sample_peak_dbfs"]["reason"].getString().find("1e6") !=
            std::string::npos);
    auto nonfinite = sine_samples(997.0, 48000.0, 144'000, 0.1);
    nonfinite[123] = std::numeric_limits<float>::quiet_NaN();
    const auto nonfinite_wav =
        write_float_wav(temp_wav("loudness-nonfinite-samples.wav"), 48000.0, nonfinite);
    const auto nonfinite_result =
        run_pulp({"audio", "validate", "doctor", nonfinite_wav.string(), "--loudness", "--json"});
    REQUIRE(nonfinite_result.exit_code == 2);
    const auto nonfinite_report = loudness_json(nonfinite_result);
    REQUIRE(!nonfinite_report.hasObjectMember("sample_peak_dbfs"));
    REQUIRE(nonfinite_report["reason"].getString().find("non-finite") != std::string::npos);
}

TEST_CASE("audio validate doctor --loudness keeps eligibility tied to real duration",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");
    constexpr double sample_rate = 48000.0;
    const auto exact_integrated = sine_samples(997.0, sample_rate, 19'200, 0.1);
    const auto short_integrated = sine_samples(997.0, sample_rate, 19'199, 0.1);
    const auto exact_lra = sine_samples(997.0, sample_rate, 144'000, 0.1);
    const auto short_lra = sine_samples(997.0, sample_rate, 143'999, 0.1);
    const auto exact_i =
        write_channels_wav(temp_wav("loudness-exact-400ms.wav"), sample_rate, {exact_integrated});
    const auto short_i =
        write_channels_wav(temp_wav("loudness-short-400ms.wav"), sample_rate, {short_integrated});
    const auto exact_l =
        write_channels_wav(temp_wav("loudness-exact-3s.wav"), sample_rate, {exact_lra});
    const auto short_l =
        write_channels_wav(temp_wav("loudness-short-3s.wav"), sample_rate, {short_lra});
    const auto exact_i_result =
        run_pulp({"audio", "validate", "doctor", exact_i.string(), "--loudness", "--json"});
    const auto short_i_result =
        run_pulp({"audio", "validate", "doctor", short_i.string(), "--loudness", "--json"});
    const auto exact_l_result =
        run_pulp({"audio", "validate", "doctor", exact_l.string(), "--loudness", "--json"});
    const auto short_l_result =
        run_pulp({"audio", "validate", "doctor", short_l.string(), "--loudness", "--json"});
    REQUIRE(exact_i_result.exit_code == 2);
    REQUIRE(
        loudness_json(exact_i_result)["availability"]["integrated_lufs"]["available"].getBool());
    const auto short_i_report = loudness_json(short_i_result);
    REQUIRE(short_i_result.exit_code == 2);
    REQUIRE(!short_i_report["availability"]["integrated_lufs"]["available"].getBool());
    REQUIRE(short_i_report["availability"]["integrated_lufs"]["reason"].getString().find(
                "0.400000 s minimum") != std::string::npos);
    REQUIRE(exact_l_result.exit_code == 0);
    REQUIRE(loudness_json(exact_l_result)["availability"]["lra_lu"]["available"].getBool());
    const auto short_l_report = loudness_json(short_l_result);
    REQUIRE(short_l_result.exit_code == 2);
    REQUIRE(!short_l_report["availability"]["lra_lu"]["available"].getBool());
    REQUIRE(short_l_report["availability"]["lra_lu"]["reason"].getString().find(
                "3.000000 s minimum") != std::string::npos);
}

TEST_CASE("audio validate doctor --loudness reports final partial-hop padding and true peak tail",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");
    constexpr double sample_rate = 48000.0;
    auto samples = sine_samples(997.0, sample_rate, 144'001, 0.1);
    samples.back() = 0.8f;
    const auto wav =
        write_channels_wav(temp_wav("loudness-final-partial.wav"), sample_rate, {samples});
    const auto result =
        run_pulp({"audio", "validate", "doctor", wav.string(), "--loudness", "--json"});
    REQUIRE(result.exit_code == 0);
    const auto report = loudness_json(result);
    REQUIRE(report["frames"].getInt64() == 144'001);
    REQUIRE(report["duration_seconds"].get<double>() ==
            Catch::Approx(144'001.0 / sample_rate).margin(1.0e-9));
    REQUIRE(report["padded_frames"].getInt64() == 4'799);
    REQUIRE(report["true_peak_dbtp"].get<double>() > -2.0);
}

TEST_CASE("audio validate doctor --loudness applies rounded-hop minima at odd rates",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");
    constexpr double sample_rate = 11025.0;
    const auto one_short = write_channels_wav(temp_wav("loudness-11025-one-short.wav"), sample_rate,
                                              {sine_samples(997.0, sample_rate, 4'411, 0.1)});
    const auto exact = write_channels_wav(temp_wav("loudness-11025-exact-hops.wav"), sample_rate,
                                          {sine_samples(997.0, sample_rate, 4'412, 0.1)});
    const auto short_result =
        run_pulp({"audio", "validate", "doctor", one_short.string(), "--loudness", "--json"});
    const auto exact_result =
        run_pulp({"audio", "validate", "doctor", exact.string(), "--loudness", "--json"});
    REQUIRE(short_result.exit_code == 2);
    const auto short_report = loudness_json(short_result);
    REQUIRE(!short_report["availability"]["integrated_lufs"]["available"].getBool());
    REQUIRE(short_report["availability"]["integrated_lufs"]["reason"].getString().find(
                "rounded 100 ms hops") != std::string::npos);
    REQUIRE(exact_result.exit_code == 2);
    REQUIRE(loudness_json(exact_result)["availability"]["integrated_lufs"]["available"].getBool());
}

TEST_CASE("audio validate doctor --loudness rejects rates outside true-peak support",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto tone = write_channels_wav(temp_wav("loudness-unsupported-rate.wav"), 4000.0,
                                         {sine_samples(440.0, 4000.0, 12'000, 0.1)});
    const auto result =
        run_pulp({"audio", "validate", "doctor", tone.string(), "--loudness", "--json"});
    REQUIRE(result.exit_code == 2);
    const auto report = loudness_json(result);
    REQUIRE(!report["availability"]["true_peak_dbtp"]["available"].getBool());
    REQUIRE(report["availability"]["true_peak_dbtp"]["reason"].getString().find(
                "outside the true-peak detector range") != std::string::npos);
}

TEST_CASE("audio validate doctor --loudness preserves failed limits on incomplete readings",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto tone = sine_samples(997.0, 48000.0, 19'200, 0.1);
    const auto wav =
        write_channels_wav(temp_wav("loudness-limit-with-unavailable-lra.wav"), 48000.0, {tone});
    const auto result = run_pulp({"audio", "validate", "doctor", wav.string(), "--loudness",
                                  "--integrated-lufs-max", "-40", "--json"});
    REQUIRE(result.exit_code == 2);
    const auto report = loudness_json(result);
    REQUIRE(!report["available"].getBool());
    REQUIRE(!report["availability"]["lra_lu"]["available"].getBool());
    REQUIRE(!report["limits"]["integrated_lufs_max"]["passed"].getBool());
    REQUIRE(report["reason"].getString().find("3.000000 s minimum") != std::string::npos);
}

TEST_CASE("audio validate doctor --loudness refuses invalid and malformed requests with JSON",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto tone = write_channels_wav(temp_wav("loudness-invalid-request.wav"), 48000.0,
                                         {sine_samples(997.0, 48000.0, 144'000, 0.1)});
    const auto check_refusal = [&](const std::vector<std::string>& args,
                                   const std::string& fragment) {
        const auto result = run_pulp(args);
        REQUIRE(result.exit_code == 2);
        const auto report = loudness_json(result);
        REQUIRE(report["exit_code"].getInt64() == 2);
        REQUIRE(!report["available"].getBool());
        REQUIRE(report["reason"].getString().find(fragment) != std::string::npos);
    };
    check_refusal({"audio", "validate", "doctor", tone.string(), "--loudness", "--json", "--thd"},
                  "invalid or mixed");
    check_refusal(
        {"audio", "validate", "doctor", tone.string(), "--loudness", "--json", "--loudness"},
        "duplicate option");
    check_refusal({"audio", "validate", "doctor", tone.string(), "--loudness", "--json",
                   "--true-peak-max", "nan"},
                  "invalid --true-peak-max");
    check_refusal({"audio", "validate", "doctor", tone.string(), "--loudness", "--json",
                   "--true-peak-max", ""},
                  "invalid --true-peak-max");
    check_refusal({"audio", "validate", "doctor", tone.string(), "--loudness", "--json",
                   "--integrated-lufs-max", "1e-400"},
                  "invalid --integrated-lufs-max");
    check_refusal({"audio", "validate", "doctor", tone.string(), "--loudness", "--json",
                   "--integrated-lufs-min", "-10", "--integrated-lufs-max", "-20"},
                  "cannot exceed");
    const auto missing = run_pulp({"audio", "validate", "doctor",
                                   "/nonexistent/loudness-request.wav", "--loudness", "--json"});
    REQUIRE(missing.exit_code == 2);
    const auto missing_report = loudness_json(missing);
    REQUIRE(missing_report["reason"].getString().find("not found") != std::string::npos);
    REQUIRE(missing_report["reason"].getString().find("/nonexistent") == std::string::npos);
    REQUIRE(missing_report["reason"].getString().find("loudness-request.wav") != std::string::npos);
    const auto malformed = temp_wav("loudness-malformed.wav");
    {
        std::ofstream out(malformed, std::ios::binary);
        REQUIRE(out.good());
        out << "not a WAV";
    }
    check_refusal({"audio", "validate", "doctor", malformed.string(), "--loudness", "--json"},
                  "decode");
}

TEST_CASE("audio validate doctor --loudness refuses a recoverable truncated WAV",
          "[cli][shellout][audio-validate][loudness]") {
    if (!binary_exists())
        SKIP("pulp not built");
    const auto samples = sine_samples(997.0, 48000.0, 144'001, 0.1);
    const auto clean = write_float_wav(temp_wav("loudness-truncated-clean.wav"), 48000.0, samples);
    const auto partial = temp_wav("loudness-truncated-partial.wav");
    std::filesystem::copy_file(clean, partial, std::filesystem::copy_options::overwrite_existing);
    const auto full_size = std::filesystem::file_size(partial);
    REQUIRE(full_size > sizeof(float));
    std::filesystem::resize_file(partial, full_size - sizeof(float));

    const auto clean_result =
        run_pulp({"audio", "validate", "doctor", clean.string(), "--loudness", "--json"});
    REQUIRE(clean_result.exit_code == 0);
    const auto partial_result =
        run_pulp({"audio", "validate", "doctor", partial.string(), "--loudness", "--json"});
    REQUIRE(partial_result.exit_code == 2);
    const auto report = loudness_json(partial_result);
    REQUIRE(report["reason"].getString().find("truncated") != std::string::npos);
    REQUIRE(!report["availability"]["sample_peak_dbfs"]["available"].getBool());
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
