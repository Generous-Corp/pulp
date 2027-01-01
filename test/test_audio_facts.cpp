#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <numbers>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <pulp/audio/audio_facts.hpp>
#include <pulp/audio/audio_file.hpp>
#include <pulp/audio/buffer.hpp>
#include <pulp/audio/render_gate.hpp>

namespace {

std::filesystem::path fixture(const char* name) {
#ifdef PULP_SOURCE_DIR
    return std::filesystem::path(PULP_SOURCE_DIR) / "test/fixtures/audio_gate" / name;
#else
    return std::filesystem::path("test/fixtures/audio_gate") / name;
#endif
}

pulp::audio::AudioFacts facts_for(const char* name) {
    const auto data = pulp::audio::read_audio_file(fixture(name).string());
    REQUIRE(data.has_value());
    std::vector<const float*> pointers;
    for (const auto& channel : data->channels)
        pointers.push_back(channel.data());
    return pulp::audio::analyze(
        {pointers.data(), pointers.size(), static_cast<std::size_t>(data->num_frames())},
        static_cast<double>(data->sample_rate));
}

bool has_finding(const pulp::audio::GateVerdict& verdict, std::string_view code) {
    return !verdict.pass && std::any_of(verdict.findings.begin(), verdict.findings.end(),
                                        [&](const auto& row) { return row.code == code; });
}

} // namespace

TEST_CASE("audio facts describe a clean sine", "[audio][facts]") {
    const auto facts = facts_for("clean_sine.wav");
    CHECK_FALSE(facts.has_non_finite);
    CHECK(facts.channels == 2);
    CHECK(facts.seconds == Catch::Approx(1.0));
    CHECK(facts.peak_dbfs == Catch::Approx(-12.0412).margin(0.1));
    CHECK(facts.silent_fraction < 0.01);
    CHECK(std::abs(facts.stereo_correlation) < 0.01);
}

TEST_CASE("render gate refuses the four bad fixtures and passes clean sine", "[audio][gate]") {
    const auto clean = facts_for("clean_sine.wav");
    CHECK(pulp::audio::check(clean).pass);

    for (const auto& [name, code] : {std::pair{"silence.wav", "silent"},
                                     {"non_finite.wav", "non_finite"},
                                     {"rising_tail.wav", "tail_grows"},
                                     {"click_track.wav", "clipped"}}) {
        INFO(name);
        CHECK(has_finding(pulp::audio::check(facts_for(name)), code));
    }
}

TEST_CASE("tail growth allows steady ripple and silence after a signal", "[audio][gate][tail]") {
    std::vector<float> tone(48000), noise(48000), hit(48000, 0.0f), rising(48000);
    std::uint32_t state = 1;
    double low = 0.0;
    for (std::size_t i = 0; i < tone.size(); ++i) {
        tone[i] = static_cast<float>(0.1 * std::sin(2.0 * std::numbers::pi * 441.25 * i / 48000.0));
        state = state * 1664525u + 1013904223u;
        low += 0.1 * (static_cast<double>(state) / 4294967296.0 - 0.5 - low);
        noise[i] = static_cast<float>(low);
        if (i < 4800)
            hit[i] = tone[i];
        rising[i] = i < 43200 ? tone[i] : 1.6f * tone[i]; // +4.1 dB
    }
    const auto facts = [](const std::vector<float>& samples) {
        const float* channels[] = {samples.data()};
        return pulp::audio::analyze({channels, 1, samples.size()}, 48000.0);
    };
    CHECK(facts(tone).tail_growth_db > 0.0);
    CHECK(pulp::audio::check(facts(tone)).pass);
    for (std::size_t end = 9600; end <= noise.size(); end += 4800) {
        const std::vector<float> part(noise.begin(), noise.begin() + end);
        CHECK_FALSE(has_finding(pulp::audio::check(facts(part)), "tail_grows"));
    }
    CHECK(facts(hit).tail_growth_db == 0.0);
    CHECK(pulp::audio::check(facts(hit)).pass);
    CHECK(has_finding(pulp::audio::check(facts(rising)), "tail_grows"));
}

TEST_CASE("decoded fixtures exercise each intended negative control", "[audio][facts][gate]") {
    const auto non_finite = facts_for("non_finite.wav");
    CHECK(non_finite.has_non_finite);
    const auto non_finite_verdict = pulp::audio::check(non_finite);
    CHECK(std::any_of(non_finite_verdict.findings.begin(), non_finite_verdict.findings.end(),
                      [](const auto& finding) { return finding.code == "non_finite"; }));

    const auto rising_tail = facts_for("rising_tail.wav");
    REQUIRE(std::isfinite(rising_tail.tail_growth_db));
    CHECK(rising_tail.tail_growth_db > 0.0);
    const auto rising_tail_verdict = pulp::audio::check(rising_tail);
    CHECK(std::any_of(rising_tail_verdict.findings.begin(), rising_tail_verdict.findings.end(),
                      [](const auto& finding) { return finding.code == "tail_grows"; }));

    const auto clipped = facts_for("click_track.wav");
    CHECK(clipped.clipped_fraction > 0.0);
    const auto clipped_verdict = pulp::audio::check(clipped);
    CHECK(std::any_of(clipped_verdict.findings.begin(), clipped_verdict.findings.end(),
                      [](const auto& finding) { return finding.code == "clipped"; }));
}

TEST_CASE("facts retain the largest per-channel DC offset", "[audio][facts]") {
    std::vector<float> left(4800, 0.1f);
    std::vector<float> right(4800, -0.1f);
    const float* channels[] = {left.data(), right.data()};
    const auto facts = pulp::audio::analyze({channels, 2, left.size()}, 48000.0);
    CHECK(facts.dc_offset == Catch::Approx(0.1).margin(1.0e-6));
    CHECK_FALSE(pulp::audio::check(facts).pass);
}

TEST_CASE("facts use K weighted gated loudness instead of RMS", "[audio][facts]") {
    constexpr std::size_t frames = 48000;
    std::vector<float> low(frames), mid(frames);
    for (std::size_t i = 0; i < frames; ++i) {
        low[i] = 0.2f * std::sin(2.0 * std::numbers::pi * 60.0 * static_cast<double>(i) / 48000.0);
        mid[i] =
            0.2f * std::sin(2.0 * std::numbers::pi * 1000.0 * static_cast<double>(i) / 48000.0);
    }
    const float* low_channels[] = {low.data()};
    const float* mid_channels[] = {mid.data()};
    const auto low_facts = pulp::audio::analyze({low_channels, 1, frames}, 48000.0);
    const auto mid_facts = pulp::audio::analyze({mid_channels, 1, frames}, 48000.0);
    REQUIRE(std::isfinite(low_facts.lufs_integrated));
    REQUIRE(std::isfinite(mid_facts.lufs_integrated));
    CHECK(std::abs(low_facts.lufs_integrated - mid_facts.lufs_integrated) > 1.0);
}

TEST_CASE("facts measure intersample true peak above sample peak", "[audio][facts]") {
    std::vector<float> samples(4800);
    for (std::size_t i = 0; i < samples.size(); ++i)
        samples[i] = (i & 1u) == 0u ? 0.9f : -0.9f;
    const float* channels[] = {samples.data()};
    const auto facts = pulp::audio::analyze({channels, 1, samples.size()}, 48000.0);
    REQUIRE(std::isfinite(facts.true_peak_dbtp));
    CHECK(facts.true_peak_dbtp > facts.peak_dbfs + 0.01);
}

TEST_CASE("gate refuses facts whose required measurements are unavailable", "[audio][gate]") {
    std::vector<float> samples(4800, 0.1f);
    std::vector<const float*> channels(17, samples.data());
    const auto facts =
        pulp::audio::analyze({channels.data(), channels.size(), samples.size()}, 7000.0);
    const auto verdict = pulp::audio::check(facts);
    REQUIRE_FALSE(verdict.pass);
    CHECK(std::any_of(verdict.findings.begin(), verdict.findings.end(),
                      [](const auto& finding) { return finding.code == "unavailable"; }));
}

TEST_CASE("an empty facts snapshot is unavailable", "[audio][gate][negative]") {
    const auto verdict = pulp::audio::check(pulp::audio::AudioFacts{});
    REQUIRE_FALSE(verdict.pass);
    CHECK(std::any_of(verdict.findings.begin(), verdict.findings.end(),
                      [](const auto& finding) { return finding.code == "unavailable"; }));
}

TEST_CASE("gate refuses non-finite public rule ceilings", "[audio][gate][negative]") {
    const auto clean = facts_for("clean_sine.wav");
    const auto refuses = [&](const pulp::audio::GateRules& rules) {
        const auto verdict = pulp::audio::check(clean, rules);
        CHECK_FALSE(verdict.pass);
        CHECK(std::any_of(verdict.findings.begin(), verdict.findings.end(),
                          [](const auto& finding) { return finding.code == "unavailable"; }));
    };
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    pulp::audio::GateRules rules;
    rules.max_dc = nan;
    refuses(rules);
    rules = {};
    rules.max_true_peak_dbtp = inf;
    refuses(rules);
    rules = {};
    rules.max_tail_growth_db = nan;
    refuses(rules);
    rules = {};
    rules.max_clipped_fraction = inf;
    refuses(rules);
    rules = {};
    rules.lufs = pulp::audio::LoudnessRange{nan, 0.0};
    refuses(rules);
    rules = {};
    rules.lufs = pulp::audio::LoudnessRange{0.0, -1.0};
    refuses(rules);
}

TEST_CASE("tail growth refuses a non-zero tail with a silent prior window",
          "[audio][facts][gate][negative]") {
    std::vector<float> samples(9600, 0.0f);
    std::fill(samples.begin() + 4800, samples.end(), 0.1f);
    const float* channels[] = {samples.data()};
    const auto facts = pulp::audio::analyze({channels, 1, samples.size()}, 48000.0);
    CHECK(std::isnan(facts.tail_growth_db));
    const auto verdict = pulp::audio::check(facts);
    REQUIRE_FALSE(verdict.pass);
    CHECK(std::any_of(verdict.findings.begin(), verdict.findings.end(),
                      [](const auto& finding) { return finding.code == "unavailable"; }));
}

TEST_CASE("required gate facts reject both infinities", "[audio][gate][negative]") {
    pulp::audio::AudioFacts baseline;
    baseline.seconds = 1.0;
    baseline.channels = 1;
    baseline.sample_rate = 48000.0;
    baseline.peak_dbfs = -12.0;
    baseline.true_peak_dbtp = -12.0;
    baseline.rms_dbfs = -15.0;
    baseline.lufs_integrated = -15.0;
    baseline.dc_offset = 0.0;
    baseline.crest_db = 3.0;
    baseline.silent_fraction = 0.0;
    baseline.clipped_fraction = 0.0;
    baseline.tail_growth_db = 0.0;
    const auto unavailable = [](const auto& finding) { return finding.code == "unavailable"; };
    using Setter = void (*)(pulp::audio::AudioFacts&, double);
    const Setter setters[] = {
        [](pulp::audio::AudioFacts& f, double v) { f.seconds = v; },
        [](pulp::audio::AudioFacts& f, double v) { f.silent_fraction = v; },
        [](pulp::audio::AudioFacts& f, double v) { f.clipped_fraction = v; },
        [](pulp::audio::AudioFacts& f, double v) { f.dc_offset = v; },
    };
    for (const double infinity :
         {std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
        for (const auto set : setters) {
            auto facts = baseline;
            set(facts, infinity);
            const auto verdict = pulp::audio::check(facts);
            CHECK_FALSE(verdict.pass);
            CHECK(std::any_of(verdict.findings.begin(), verdict.findings.end(), unavailable));
        }
    }
}

TEST_CASE("a finite signal falling to silence has measured tail decay",
          "[audio][facts][gate][negative]") {
    std::vector<float> samples(9600, 0.0f);
    for (std::size_t i = 0; i < 4800; ++i)
        samples[i] =
            static_cast<float>(0.1 * std::sin(2.0 * std::numbers::pi * 440.0 * i / 48000.0));
    const float* channels[] = {samples.data()};
    const auto facts = pulp::audio::analyze({channels, 1, samples.size()}, 48000.0);
    CHECK(std::isinf(facts.tail_growth_db));
    CHECK(facts.tail_growth_db < 0.0);
    const auto verdict = pulp::audio::check(facts);
    CHECK(verdict.pass);
    CHECK_FALSE(std::any_of(verdict.findings.begin(), verdict.findings.end(),
                            [](const auto& finding) { return finding.code == "unavailable"; }));
}

TEST_CASE("tail growth distinguishes zero over zero from equal nonzero windows",
          "[audio][facts][negative]") {
    std::vector<float> zero(9600, 0.0f);
    const float* zero_channels[] = {zero.data()};
    const auto zero_facts = pulp::audio::analyze({zero_channels, 1, zero.size()}, 48000.0);
    CHECK_FALSE(std::isfinite(zero_facts.tail_growth_db));

    std::vector<float> equal(9600, 0.1f);
    const float* equal_channels[] = {equal.data()};
    const auto equal_facts = pulp::audio::analyze({equal_channels, 1, equal.size()}, 48000.0);
    REQUIRE(std::isfinite(equal_facts.tail_growth_db));
    CHECK(equal_facts.tail_growth_db == Catch::Approx(0.0));
}

TEST_CASE("correlation is unavailable for zero variance and detects identical varying stereo",
          "[audio][facts][gate][negative]") {
    constexpr std::size_t frames = 4800;
    std::vector<float> varying(frames), silent(frames, 0.0f);
    for (std::size_t i = 0; i < frames; ++i)
        varying[i] =
            static_cast<float>(0.2 * std::sin(2.0 * std::numbers::pi * 440.0 * i / 48000.0));
    const float* split[] = {varying.data(), silent.data()};
    const auto split_facts = pulp::audio::analyze({split, 2, frames}, 48000.0);
    CHECK_FALSE(std::isfinite(split_facts.stereo_correlation));
    const auto split_verdict = pulp::audio::check(split_facts);
    CHECK_FALSE(std::any_of(split_verdict.findings.begin(), split_verdict.findings.end(),
                            [](const auto& finding) { return finding.code == "mono_collapse"; }));

    const float* identical[] = {varying.data(), varying.data()};
    const auto identical_facts = pulp::audio::analyze({identical, 2, frames}, 48000.0);
    REQUIRE(std::isfinite(identical_facts.stereo_correlation));
    CHECK(identical_facts.stereo_correlation > 0.9999);
    const auto identical_verdict = pulp::audio::check(identical_facts);
    CHECK(std::any_of(identical_verdict.findings.begin(), identical_verdict.findings.end(),
                      [](const auto& finding) { return finding.code == "mono_collapse"; }));
}

TEST_CASE("silent audio leaves crest unavailable", "[audio][facts][negative]") {
    const auto facts = facts_for("silence.wav");
    CHECK_FALSE(std::isfinite(facts.crest_db));
}

TEST_CASE("non-finite finding reports the sample time", "[audio][gate][timing]") {
    const auto facts = facts_for("non_finite.wav");
    REQUIRE(facts.non_finite_at_seconds.has_value());
    CHECK(*facts.non_finite_at_seconds > 0.0);
    const auto verdict = pulp::audio::check(facts);
    const auto finding = std::find_if(verdict.findings.begin(), verdict.findings.end(),
                                      [](const auto& row) { return row.code == "non_finite"; });
    REQUIRE(finding != verdict.findings.end());
    CHECK(finding->at_seconds == Catch::Approx(*facts.non_finite_at_seconds));

    std::vector<float> early(48000, 0.1f), late(48000, 0.1f);
    early[24000] = std::numeric_limits<float>::quiet_NaN();
    late[12000] = std::numeric_limits<float>::quiet_NaN();
    const float* reversed[] = {early.data(), late.data()};
    const auto reversed_facts = pulp::audio::analyze({reversed, 2, early.size()}, 48000.0);
    REQUIRE(reversed_facts.non_finite_at_seconds.has_value());
    CHECK(*reversed_facts.non_finite_at_seconds == Catch::Approx(0.25));
}

TEST_CASE("unsupported loudness layouts retain their measurement reason",
          "[audio][facts][negative]") {
    for (const std::size_t channel_count :
         {std::size_t{7}, std::size_t{9}, std::size_t{10}, std::size_t{11}, std::size_t{12},
          std::size_t{13}, std::size_t{14}, std::size_t{15}, std::size_t{16}}) {
        std::vector<std::vector<float>> channels(channel_count, std::vector<float>(4800, 0.1f));
        std::vector<const float*> pointers;
        for (const auto& channel : channels)
            pointers.push_back(channel.data());
        const auto facts =
            pulp::audio::analyze({pointers.data(), pointers.size(), channels[0].size()}, 48000.0);
        CHECK(facts.lufs_unavailable_reason == "unsupported channel layout");
    }

    std::vector<std::vector<float>> over_capacity(17, std::vector<float>(4800, 0.1f));
    std::vector<const float*> pointers;
    for (const auto& channel : over_capacity)
        pointers.push_back(channel.data());
    const auto facts =
        pulp::audio::analyze({pointers.data(), pointers.size(), over_capacity[0].size()}, 48000.0);
    CHECK(facts.lufs_unavailable_reason == "unsupported channel count");
}
