// test_cli_audio_latency.cpp — shell-out tests for `pulp audio render`'s
// latency proof.
//
// Per CLAUDE.md ("CLI behavior changes — shell out to the built binary, assert
// exit code + stderr content"). These cover the surface a caller drives: the
// probe refuses, at parse time and with a usable message, every stimulus that
// cannot reveal a delay. That refusal is the safety property — a probe that ran
// anyway would emit an inconclusive artifact and force the caller to decode it,
// and a caller who only checked "did the file appear" would read it as a pass.
//
// The stimulus checks also render through the offline half-gain CLAP
// fixture on configurations that provide it.

#ifdef PULP_STIMULUS_PLUGIN
#include <pulp/audio/audio_file.hpp>
#include <cmath>
#include <numbers>
#endif
#include "test_cli_shellout_helpers.hpp"

using namespace pulp_test_cli;

namespace {

// Args that render successfully on their own; each case adds the probe flags
// under test. No --plugin resolution happens before the parse, so these fail (or
// pass) purely on the grammar.
std::vector<std::string> base_args() {
    return {"audio", "render", "--plugin", "nonexistent.clap", "--out",
            "/dev/null", "--duration-frames", "9600"};
}

ProcessResult render_with(std::vector<std::string> extra) {
    auto args = base_args();
    args.insert(args.end(), extra.begin(), extra.end());
    return run_pulp(args);
}

} // namespace

TEST_CASE("pulp audio render --help documents the latency proof",
          "[cli][audio-render][latency]") {
    if (!binary_exists()) return;
    const auto r = run_pulp({"audio", "render", "--help"});
    REQUIRE(r.exit_code == 0);
    const auto text = r.stdout_output + r.stderr_output;
    REQUIRE(text.find("--latency-report") != std::string::npos);
    REQUIRE(text.find("--latency-policy") != std::string::npos);
    REQUIRE(text.find("--latency-tolerance") != std::string::npos);
    // The gating contract has to be discoverable, or a caller will assume the
    // artifact's existence means the plugin passed.
    REQUIRE(text.find("NONZERO") != std::string::npos);
}

TEST_CASE("pulp audio render: the latency probe refuses silence",
          "[cli][audio-render][latency]") {
    if (!binary_exists()) return;
    // Silence carries no delay information. Refuse before loading the plugin.
    const auto r = render_with({"--latency-report", "/dev/null"});
    REQUIRE(r.exit_code == 2);
    REQUIRE(r.stderr_output.find("silence") != std::string::npos);
    REQUIRE(r.stderr_output.find("noise") != std::string::npos);
}

TEST_CASE("pulp audio render: the latency probe refuses a sine for delayed-null",
          "[cli][audio-render][latency]") {
    if (!binary_exists()) return;
    // A tone whose period is a whole number of samples nulls just as well one
    // period late, so the delay is not recoverable from it.
    const auto r = render_with({"--input-signal", "sine:440", "--latency-report",
                                "/dev/null", "--latency-policy", "delayed-null"});
    REQUIRE(r.exit_code == 2);
    REQUIRE(r.stderr_output.find("sine") != std::string::npos);
}

TEST_CASE("pulp audio render: the marker policy requires exactly one onset",
          "[cli][audio-render][latency]") {
    if (!binary_exists()) return;
    const auto r = render_with({"--input-signal", "noise", "--latency-report",
                                "/dev/null", "--latency-policy", "marker"});
    REQUIRE(r.exit_code == 2);
    REQUIRE(r.stderr_output.find("impulse") != std::string::npos);
}

TEST_CASE("pulp audio render: latency flags must agree with each other",
          "[cli][audio-render][latency]") {
    if (!binary_exists()) return;

    // A policy with nowhere to write its evidence.
    const auto no_report = render_with({"--input-signal", "noise",
                                        "--latency-policy", "delayed-null"});
    REQUIRE(no_report.exit_code == 2);
    REQUIRE(no_report.stderr_output.find("--latency-report") != std::string::npos);

    // An intrinsic response offset means nothing to the delayed-null policy.
    const auto stray_intrinsic = render_with({"--input-signal", "noise",
                                              "--latency-report", "/dev/null",
                                              "--latency-intrinsic", "100"});
    REQUIRE(stray_intrinsic.exit_code == 2);
    REQUIRE(stray_intrinsic.stderr_output.find("marker") != std::string::npos);

    // An unknown policy name.
    const auto bad_policy = render_with({"--input-signal", "noise", "--latency-report",
                                         "/dev/null", "--latency-policy", "correlate"});
    REQUIRE(bad_policy.exit_code == 2);
}

TEST_CASE("pulp audio render: --latency-expect needs a proof to pin",
          "[cli][audio-render][latency]") {
    if (!binary_exists()) return;

    // Pinning an intended latency is meaningless without a measurement to pin.
    const auto orphan = render_with({"--input-signal", "noise",
                                     "--latency-expect", "512"});
    REQUIRE(orphan.exit_code == 2);
    REQUIRE(orphan.stderr_output.find("--latency-report") != std::string::npos);
}

TEST_CASE("render rejects unusable measurement stimuli before loading a bundle",
          "[cli][audio-render][stimuli]") {
    if (!binary_exists())
        return;
    for (const auto* bad :
         {"step:9600,-6", "burst:1000,9590,11,-6", "stepped-levels:440,-1,-2,-3,-4,-5,-6,-7",
          "log-sweep:10,24000,-6", "multitone:200,-6,400", "twin-tone:440,-18,440,-6",
          "pink-noise:", "pink-noise:-1", "burst:440,0,20,nan", "step:0,1"}) {
        CAPTURE(bad);
        const auto result = render_with({"--input-signal", bad});
        REQUIRE(result.exit_code == 2);
        CHECK(result.stderr_output.find("--input-signal") != std::string::npos);
    }
}

#ifdef PULP_STIMULUS_PLUGIN
TEST_CASE("render measurement stimuli survive an offline half-gain fixture",
          "[cli][audio-render][stimuli]") {
    if (pulp_binary().empty()) {
        SKIP("pulp CLI is not built in this configuration");
    }
    REQUIRE(binary_exists());
    const auto dir = unique_temp_dir("pulp-offline-stimuli");
    fs::create_directories(dir);
    const auto file = dir / "probe.wav";
    auto probe = [&](const char* spec) {
        CAPTURE(spec);
        fs::remove(file);
        const auto result =
            run_pulp({"audio", "render", "--plugin", PULP_STIMULUS_PLUGIN, "--id",
                      "dev.pulp.g9.lifecycle.healthy", "--out", file.string(), "--input-signal",
                      spec, "--sample-rate", "48000", "--duration-frames", "48", "--block", "7",
                      "--wav-format", "float32"});
        INFO(result.stderr_output);
        REQUIRE(result.exit_code == 0);
        const auto decoded = pulp::audio::read_audio_file(file.string());
        REQUIRE(decoded);
        REQUIRE(decoded->channels.size() == 2);
        REQUIRE(decoded->num_frames() == 48);
        return decoded->channels[0];
    };
    const auto step = probe("step:7,0");
    const auto reference = dir / "reference.wav";
    fs::rename(file, reference);
    const auto burst = probe("burst:12000,5,6,0");
    const auto levels = probe("stepped-levels:1000,-20,0");
    const auto sweep = probe("log-sweep:1000,8000,-20");
    const auto twin = probe("twin-tone:1000,-20,2000,-20");
    const auto multi = probe("multitone:1000,-20,2000,-20,3000,-20");
    double phase = 0;
    const double w = std::numbers::pi / 24;
    for (int i = 0; i < 48; ++i) {
        CAPTURE(i);
        CHECK(step[i] == (i < 7 ? 0.0f : 0.5f));
        CHECK(std::abs(burst[i] - (i >= 5 && i < 11 ? 0.5 * std::sin(12 * w * (i - 5)) : 0)) <
              1e-6);
        CHECK(std::abs(levels[i] - (i < 24 ? 0.05 : 0.5) * std::sin(w * i)) < 1e-6);
        CHECK(std::abs(sweep[i] - 0.05 * std::sin(phase)) < 1e-6);
        phase += w * std::exp2(3.0 * i / 47.0);
        const double pair = 0.05 * (std::sin(w * i) + std::sin(2 * w * i));
        CHECK(std::abs(twin[i] - pair) < 1e-6);
        CHECK(std::abs(multi[i] - pair - 0.05 * std::sin(3 * w * i)) < 1e-6);
    }
    const auto pink = probe("pink-noise:42");
    // Seed 42, channel 0, first white sample through the zero-state pink filter.
    CHECK(std::abs(pink.front() + 0.06244268289736353) < 1e-7);
    CHECK(pink == probe("pink-noise:42"));
    CHECK(pink != probe("pink-noise:43"));
    // Fault control: the wrong onset must fail a sample-by-sample null.
    const auto late = probe("step:8,0");
    CHECK(late[7] != step[7]);
    auto compare = [&] {
        return run_pulp({"audio", "validate", "compare", reference.string(), file.string(),
                         "--mode", "null", "--tolerance", "-100"});
    };
    CHECK(compare().exit_code == 1);
    probe("step:7,0");
    CHECK(compare().exit_code == 0);
    fs::remove(file);
    fs::remove(reference);
    fs::remove(dir);
}
#endif
