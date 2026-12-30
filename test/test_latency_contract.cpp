// test_latency_contract.cpp — measured-versus-reported latency.
//
// The bug under test: a processor tells the host it delays audio by N samples,
// the host slides the whole track back by N, and nothing ever checks that N is
// the delay the audio actually has. These tests prove the contract catches a
// dishonest report, and — just as importantly — that it refuses to certify a
// report it cannot actually verify.
//
// Analyzer Determinism Contract: the stimuli are a deterministic impulse and a
// seeded white-noise generator (explicit seed, documented PRNG); the evaluators
// are pure arithmetic over the rendered samples. Tolerances are stated per
// expectation.

#include <catch2/catch_test_macros.hpp>

#include "support/audio_contracts.hpp"

#include <pulp/format/processor.hpp>
#include <pulp/signal/spectral_frame_engine.hpp>

#include <cmath>
#include <complex>
#include <limits>
#include <string>

#include <algorithm>
#include <memory>
#include <vector>

using namespace pulp::test::audio;

namespace {

// A pure delay line whose TRUE delay and REPORTED delay are set independently,
// so a test can make the processor lie on purpose. Everything else about it is
// deliberately trivial: it is the delay, and nothing else.
//
// `gain` exists to break the pass-through property without changing the delay —
// a scaled copy is still a delayed copy, so it proves the delayed-null policy
// checks amplitude too, not just alignment.
struct DelayConfig {
    int true_delay = 0;
    int reported_delay = 0;
    float gain = 1.0f;
    /// Report `reported_delay` for the first `change_after_blocks` blocks, then
    /// switch to `changed_delay` and raise the latency-changed flag. Zero means
    /// never change.
    int change_after_blocks = 0;
    int changed_delay = 0;
};

// Set by each test before the factory runs. The factory signature is a plain
// function pointer, so the configuration has to reach it out of band.
DelayConfig g_config;

class DelayProcessor : public pulp::format::Processor {
public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "LatencyFixture",
            .manufacturer = "Pulp",
            .bundle_id = "com.pulp.test.latency-fixture",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Audio In", 2}},
            .output_buses = {{"Audio Out", 2}},
        };
    }

    void define_parameters(pulp::state::StateStore&) override {}

    void prepare(const pulp::format::PrepareContext& context) override {
        config_ = g_config;
        blocks_seen_ = 0;
        current_report_ = config_.reported_delay;
        const auto channels = static_cast<std::size_t>(context.output_channels);
        // One delay line per channel, sized to the true delay. A zero-length
        // line is a wire.
        lines_.assign(channels,
                      std::vector<float>(
                          static_cast<std::size_t>(std::max(0, config_.true_delay)),
                          0.0f));
        write_pos_.assign(channels, 0);
    }

    int latency_samples() const override { return current_report_; }

    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        const auto n = out.num_samples();
        const auto channels = std::min(out.num_channels(), in.num_channels());

        for (std::size_t ch = 0; ch < channels && ch < lines_.size(); ++ch) {
            const float* src = in.channel_ptr(ch);
            float* dst = out.channel_ptr(ch);
            auto& line = lines_[ch];

            if (line.empty()) {  // zero delay: straight through
                for (std::size_t i = 0; i < n; ++i) dst[i] = src[i] * config_.gain;
                continue;
            }
            auto& pos = write_pos_[ch];
            for (std::size_t i = 0; i < n; ++i) {
                const float delayed = line[pos];
                line[pos] = src[i];
                pos = (pos + 1) % line.size();
                dst[i] = delayed * config_.gain;
            }
        }

        // Optionally move the report mid-render and tell the host about it,
        // exactly as a real processor flipping FIR taps would.
        ++blocks_seen_;
        if (config_.change_after_blocks > 0 &&
            blocks_seen_ == config_.change_after_blocks) {
            current_report_ = config_.changed_delay;
            flag_latency_changed();
        }
    }

private:
    DelayConfig config_;
    std::vector<std::vector<float>> lines_;
    std::vector<std::size_t> write_pos_;
    int blocks_seen_ = 0;
    int current_report_ = 0;
};

std::unique_ptr<pulp::format::Processor> create_delay() {
    return std::make_unique<DelayProcessor>();
}

constexpr double kSampleRate = 48000.0;
constexpr int kFrames = 16384;

// A stimulus that is periodic BIT FOR BIT: one cell of noise, tiled.
//
// A recomputed sine is not this. Its phase is evaluated afresh at every index,
// so float rounding at large indices leaves samples one period apart differing
// by ~1e-4 — enough for the true delay (which nulls to exactly zero) to win by
// 100+ dB. Tiling is what genuinely erases the delay information: samples one
// period apart are the same bits, so delays one period apart are indistinguishable.
pulp::audio::Buffer<float> make_periodic(int channels, int frames, int period,
                                         std::uint64_t seed) {
    const auto cell = make_white_noise(channels, period, seed, 0.5f);
    pulp::audio::Buffer<float> buffer(static_cast<std::size_t>(channels),
                                      static_cast<std::size_t>(frames));
    for (int ch = 0; ch < channels; ++ch) {
        const auto src = cell.channel(static_cast<std::size_t>(ch));
        auto dst = buffer.channel(static_cast<std::size_t>(ch));
        for (int i = 0; i < frames; ++i)
            dst[static_cast<std::size_t>(i)] =
                src[static_cast<std::size_t>(i % period)];
    }
    return buffer;
}

// Broadband, aperiodic, deterministic: the stimulus the delayed-null policy
// needs to pin a delay down unambiguously.
RenderScenario delay_scenario(const char* name, int block_size = 256) {
    return RenderScenario(create_delay)
        .name(name)
        .sample_rate(kSampleRate)
        .block_size(block_size)
        .input(make_white_noise(2, kFrames, /*seed=*/0x51EED, 0.5f));
}

} // namespace

// ── The contract holds when the report is honest ────────────────────────────

TEST_CASE("Latency contract: an honest report is proven",
          "[audio][contract][latency]") {
    g_config = {.true_delay = 512, .reported_delay = 512};

    AudioContract contract("delay reports its true latency",
                           delay_scenario("latency.honest"));
    const auto evidence = evaluate_reported_latency(contract.result());

    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.report_status == LatencyReportStatus::available);
    REQUIRE(evidence.reported_samples == 512);
    REQUIRE(evidence.measured_samples == 512);
    REQUIRE(evidence.delta_samples == 0);
    REQUIRE(evidence.measurement_status == LatencyMeasurementStatus::match);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);
    REQUIRE_FALSE(evidence.gates_failure());

    contract.expect(expect_reported_latency(contract.result()));
    const auto verdict = contract.verify();
    INFO(verdict.message);
    CHECK(verdict.passed);
}

TEST_CASE("Latency contract: a zero-latency processor reporting zero is proven",
          "[audio][contract][latency]") {
    // A supported zero is a real, provable claim -- not an absence of one.
    g_config = {.true_delay = 0, .reported_delay = 0};

    const auto evidence =
        evaluate_reported_latency(delay_scenario("latency.zero").render());
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.report_status == LatencyReportStatus::available);
    REQUIRE(evidence.reported_samples == 0);
    REQUIRE(evidence.measured_samples == 0);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);
}

// ── The contract catches a dishonest report ─────────────────────────────────

TEST_CASE("Latency contract: a one-sample misreport is caught",
          "[audio][contract][latency]") {
    // The whole point. One sample of drift is inaudible in isolation and
    // catastrophic when the DAW aligns a parallel track against it.
    g_config = {.true_delay = 512, .reported_delay = 511};

    const auto evidence =
        evaluate_reported_latency(delay_scenario("latency.off-by-one").render());
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.measured_samples == 512);
    REQUIRE(evidence.reported_samples == 511);
    REQUIRE(evidence.delta_samples == 1);
    REQUIRE(evidence.measurement_status == LatencyMeasurementStatus::mismatch);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::violated);
    REQUIRE(evidence.gates_failure());
}

TEST_CASE("Latency contract: a processor that under-reports badly is caught",
          "[audio][contract][latency]") {
    // The classic: an FFT stage was added and nobody updated latency_samples().
    g_config = {.true_delay = 1024, .reported_delay = 0};

    const auto evidence =
        evaluate_reported_latency(delay_scenario("latency.unreported").render());
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.measured_samples == 1024);
    REQUIRE(evidence.delta_samples == 1024);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::violated);
}

TEST_CASE("Latency contract: a tolerance admits only the drift it is given",
          "[audio][contract][latency]") {
    g_config = {.true_delay = 300, .reported_delay = 298};

    auto result = delay_scenario("latency.tolerance").render();

    DelayedNullOptions strict;  // tolerance_samples = 0
    REQUIRE(evaluate_reported_latency(result, strict).contract_outcome ==
            LatencyContractOutcome::violated);

    DelayedNullOptions loose;
    loose.tolerance_samples = 2;
    REQUIRE(evaluate_reported_latency(result, loose).contract_outcome ==
            LatencyContractOutcome::satisfied);

    DelayedNullOptions still_too_tight;
    still_too_tight.tolerance_samples = 1;
    REQUIRE(evaluate_reported_latency(result, still_too_tight).contract_outcome ==
            LatencyContractOutcome::violated);
}

// ── The contract refuses to certify what it cannot verify ───────────────────

TEST_CASE("Latency contract: a periodic stimulus is ambiguous, not a pass",
          "[audio][contract][latency]") {
    // The single most important refusal in the contract -- the one that stops it
    // from reporting a confident, WRONG latency.
    //
    // With a stimulus of period 100, a delay of 512 and a delay of 12 produce
    // bit-identical output (512 - 12 = 5 periods). The sweep's argmin walks
    // upward, so WITHOUT this guard it would settle on 12, and the contract
    // would loudly and falsely accuse an honest processor of misreporting by
    // 500 samples. The delay is not merely hard to measure here; it is genuinely
    // absent from the audio. Refusing is the only correct answer.
    g_config = {.true_delay = 512, .reported_delay = 512};

    auto scenario = RenderScenario(create_delay)
        .name("latency.ambiguous-periodic")
        .sample_rate(kSampleRate)
        .block_size(256)
        .input(make_periodic(2, kFrames, /*period=*/100, /*seed=*/0xBEEF));

    const auto evidence = evaluate_reported_latency(scenario.render());
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.measurement_status ==
            LatencyMeasurementStatus::not_measurable);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(evidence.reason.find("ambiguous") != std::string::npos);
    // Crucially, it did NOT report the bogus 12 as a mismatch.
    REQUIRE_FALSE(evidence.measurement_status ==
                  LatencyMeasurementStatus::mismatch);
    // An inconclusive result that was ASKED for must fail a gate. An unprovable
    // claim is a failed claim, not a silent pass.
    REQUIRE(evidence.gates_failure());
    REQUIRE_FALSE(expect_reported_latency(scenario.render()).passed);
}

TEST_CASE("Latency contract: the ambiguity guard is not blanket paranoia",
          "[audio][contract][latency]") {
    // The guard must reject what is genuinely unknowable without rejecting
    // everything. A 440 Hz sine at 48 kHz has a 109.09-sample period -- not a
    // whole number -- so no other integer delay reproduces it and the delay IS
    // recoverable. The contract should prove it rather than throwing up its
    // hands at anything that looks tonal.
    g_config = {.true_delay = 512, .reported_delay = 512};

    auto scenario = RenderScenario(create_delay)
        .name("latency.non-integer-period-sine")
        .sample_rate(kSampleRate)
        .block_size(256)
        .input(make_sine(2, kFrames, 440.0f, kSampleRate, 0.5f));

    const auto evidence = evaluate_reported_latency(scenario.render());
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.measured_samples == 512);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);
}

TEST_CASE("Latency contract: a silent comparison window cannot prove zero delay",
          "[audio][contract][latency][latency-window]") {
    // A pulse just before the common scoring interval is invisible at zero
    // delay but moves into the window at every nonzero delay. Silence would
    // otherwise win the search with a perfect null and a large margin.
    auto input = make_silence(1, 128);
    input.channel(0)[63] = 0.5f;
    const auto silent = make_silence(1, 128);
    DelayedNullOptions options;
    options.max_delay_samples = 64;
    const auto missing = measure_delayed_passthrough(input, silent, 0, options);
    CHECK(missing.contract_outcome == LatencyContractOutcome::inconclusive);
    CHECK_FALSE(missing.measured_samples.has_value());
    CHECK(missing.reason.find("window") != std::string::npos);
    CHECK(measure_delayed_passthrough(input, input, 0, options).gates_failure());

    // A nonzero tail can match exactly while its RMS is still below -90 dBFS.
    // This isolates the level guard from the zero-energy denominator check.
    input.channel(0)[64] = 0.0001f;
    const auto faint = measure_delayed_passthrough(input, input, 0, options);
    CHECK(faint.contract_outcome == LatencyContractOutcome::inconclusive);
    CHECK_FALSE(faint.measured_samples);
    CHECK(faint.reason.find("window is silent") != std::string::npos);

    input.channel(0)[63] = 0.0f;
    input.channel(0)[64] = 0.5f;
    const auto observed = measure_delayed_passthrough(input, input, 0, options);
    REQUIRE(observed.contract_outcome == LatencyContractOutcome::satisfied);
    CHECK(observed.measured_samples == 0);
}

TEST_CASE("Latency contract: adjacent integer delays can tie on a steady tail",
          "[audio][contract][latency][latency-adjacent]") {
    // The actual delay is one sample. Zero also nulls in the flat second
    // half, and the ramp's one-sample error clears the full-record floor.
    auto dry = make_silence(1, 4096);
    auto wet = make_silence(1, 4096);
    DelayedNullOptions options;
    options.max_delay_samples = 2048;
    for (int i = 0; i < 4096; ++i)
        dry.channel(0)[i] = static_cast<float>(std::min(i, 2047)) / 4096.0f;
    std::copy_n(dry.channel(0).begin(), 4095, wet.channel(0).begin() + 1);
    const auto measure = [&](int report) {
        return measure_delayed_passthrough(dry, wet, report, options);
    };
    const auto tie = measure(0);
    CHECK(tie.contract_outcome == LatencyContractOutcome::inconclusive);
    CHECK_FALSE(tie.measured_samples);
    CHECK(tie.ambiguity_margin_db == 0.0);
    CHECK(measure(1).contract_outcome == LatencyContractOutcome::inconclusive);

    // One distinct sample in the scored interval separates the two delays.
    dry.channel(0)[3072] = wet.channel(0)[3073] = 0.0f;
    CHECK(measure(1).contract_outcome == LatencyContractOutcome::satisfied);
    CHECK(measure(0).contract_outcome == LatencyContractOutcome::violated);
}

TEST_CASE("Latency contract: an uncaptured loud tail cannot conceal a bad delay match",
          "[audio][contract][latency][latency-overlap]") {
    // Only the quiet half reaches the recorder. Changing the other half
    // must not change the meaning of a -60 dB limit.
    auto input = make_silence(1, 128);
    auto output = make_silence(1, 128);
    DelayedNullOptions options;
    options.max_delay_samples = 64;
    options.require_full_capture = true;
    for (int i = 0; i < 64; ++i) {
        input.channel(0)[i] = (i % 7 < 3 ? 0.0001f : -0.0001f);
        input.channel(0)[i + 64] = 0.875f;
        output.channel(0)[i + 64] = input.channel(0)[i];
    }
    const auto measure = [&] { return measure_delayed_passthrough(input, output, 64, options); };
    CHECK(measure().contract_outcome == LatencyContractOutcome::satisfied);
    output.channel(0)[0] = 0.0001f;
    CHECK(measure().contract_outcome == LatencyContractOutcome::inconclusive);
    output.channel(0)[0] = 0.0f;
    for (auto& value : output.channel(0))
        value *= -1;
    const auto inverted = measure();
    CHECK(inverted.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(inverted.null_depth_db);
    CHECK(std::abs(*inverted.null_depth_db - 20.0 * std::log10(2.0)) < 1e-6);
    std::fill_n(input.channel(0).begin(), 64, 0.0f);
    const auto silent = measure();
    CHECK(silent.contract_outcome == LatencyContractOutcome::inconclusive);
    CHECK_FALSE(silent.null_depth_db);

    // At zero delay a matching loud attack could hide the same inversion
    // in the search window if only the full capture were normalized.
    std::copy_n(input.channel(0).begin() + 64, 64, input.channel(0).begin());
    std::copy_n(input.channel(0).begin(), 64, output.channel(0).begin());
    for (int i = 64; i < 128; ++i)
        input.channel(0)[i] = -output.channel(0)[i];
    const auto attack = measure_delayed_passthrough(input, output, 0, options);
    CHECK(attack.contract_outcome == LatencyContractOutcome::inconclusive);
}

TEST_CASE("Strict latency policies require matching capture dimensions",
          "[audio][contract][latency][latency-shape]") {
    // Put the impulse inside the common scoring window. Both policies would
    // otherwise accept the matching overlap and miss the second impulse.
    auto small = make_silence(1, 128);
    small.channel(0)[80] = 1.0f;
    for (bool extra_channel : {false, true}) {
        auto large = make_silence(extra_channel ? 2 : 1, extra_channel ? 128 : 256);
        large.channel(0)[80] = 1.0f;
        large.channel(extra_channel ? 1 : 0)[extra_channel ? 90 : 200] = 0.75f;
        for (bool extra_input : {false, true}) {
            CAPTURE(extra_channel, extra_input);
            const auto& input = extra_input ? large : small;
            const auto& output = extra_input ? small : large;
            DelayedNullOptions delay;
            delay.max_delay_samples = 64;
            MarkerOffsetOptions marker;
            marker.input_marker_frame = 80;
            CHECK(measure_delayed_passthrough(input, output, 0, delay).contract_outcome ==
                  LatencyContractOutcome::satisfied);
            CHECK(measure_marker_offset(input, output, 0, marker).contract_outcome ==
                  LatencyContractOutcome::satisfied);
            delay.require_full_capture = true;
            marker.require_unique_output_onset = true;
            for (const auto& result : {measure_delayed_passthrough(input, output, 0, delay),
                                       measure_marker_offset(input, output, 0, marker)}) {
                CAPTURE(to_string(result.policy));
                CHECK(result.contract_outcome == LatencyContractOutcome::inconclusive);
                CHECK(result.measurement_status == LatencyMeasurementStatus::not_measurable);
                CHECK_FALSE(result.measured_samples);
                CHECK_FALSE(result.delta_samples);
                CHECK(result.reported_samples == 0);
                CHECK_FALSE(result.reason.empty());
            }
        }
    }
}

TEST_CASE("Latency contract: a full capture must also explain the beginning",
          "[audio][contract][latency][latency-prefix]") {
    auto input = make_white_noise(1, 128, 1792, 0.25f);
    input.channel(0)[0] = 0.75f;
    input.channel(0)[1] = input.channel(0)[2] = 0.0f;
    auto output = make_silence(1, 128);
    std::copy(input.channel(0).begin(), input.channel(0).end(), output.channel(0).begin());
    DelayedNullOptions options;
    options.max_delay_samples = 3;
    const auto settled = options;
    options.require_full_capture = true;
    REQUIRE(measure_delayed_passthrough(input, output, 0, options).contract_outcome ==
            LatencyContractOutcome::satisfied);

    // A small error before the search window still belongs in the evidence.
    output.channel(0)[1] = 0.0005f;
    const auto quiet = measure_delayed_passthrough(input, output, 0, options);
    REQUIRE(quiet.contract_outcome == LatencyContractOutcome::satisfied);
    REQUIRE(quiet.null_depth_db);
    double energy = 0.0;
    for (const double value : input.channel(0))
        energy += value * value;
    const double residual = 20.0 * std::log10(output.channel(0)[1] / std::sqrt(energy));
    CHECK(std::abs(*quiet.null_depth_db - residual) < 1e-6);

    // The noise still matches exactly over the whole search interval.
    // Only the leading transient is one sample late.
    output.channel(0)[0] = 0.0f;
    output.channel(0)[1] = 0.75f;
    const auto moved = measure_delayed_passthrough(input, output, 0, options);
    CHECK(moved.contract_outcome == LatencyContractOutcome::inconclusive);
    CHECK_FALSE(moved.measured_samples.has_value());
    CHECK_FALSE(moved.reason.empty());
    // A controlled render can allow settling before the common window.
    const auto stable = measure_delayed_passthrough(input, output, 0, settled);
    CHECK(stable.contract_outcome == LatencyContractOutcome::satisfied);
    CHECK(stable.measured_samples == 0);
    REQUIRE(stable.ambiguity_margin_db);
    CHECK(moved.ambiguity_margin_db == stable.ambiguity_margin_db);
    CHECK(measure_delayed_passthrough(input, output, 1, settled).contract_outcome ==
          LatencyContractOutcome::violated);

    // The first D samples of a D-sample delayed capture must be quiet.
    std::copy_n(input.channel(0).begin(), 126, output.channel(0).begin() + 2);
    output.channel(0)[1] = 0.0f;
    REQUIRE(measure_delayed_passthrough(input, output, 2, options).contract_outcome ==
            LatencyContractOutcome::satisfied);
    output.channel(0)[0] = 0.75f;
    CHECK(measure_delayed_passthrough(input, output, 2, options).gates_failure());
}

TEST_CASE("Latency contract: a silent stimulus cannot reveal a delay",
          "[audio][contract][latency]") {
    g_config = {.true_delay = 512, .reported_delay = 512};

    auto scenario = RenderScenario(create_delay)
        .name("latency.silent")
        .sample_rate(kSampleRate)
        .block_size(256)
        .input(make_silence(2, kFrames));

    const auto evidence = evaluate_reported_latency(scenario.render());
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.measurement_status ==
            LatencyMeasurementStatus::not_measurable);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(evidence.reason.find("silent") != std::string::npos);
    REQUIRE(evidence.gates_failure());
}

TEST_CASE("Latency contract: an output that is not a delayed copy is not measurable",
          "[audio][contract][latency]") {
    // The delayed-null policy states its precondition: the processor must be in
    // a declared identity / bypass / fully-dry mode. A processor that alters the
    // signal (here: halves it) does not satisfy that, and the policy must say so
    // rather than reporting the least-bad delay as if it were the answer.
    g_config = {.true_delay = 512, .reported_delay = 512, .gain = 0.5f};

    const auto evidence =
        evaluate_reported_latency(delay_scenario("latency.not-passthrough").render());
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.measurement_status ==
            LatencyMeasurementStatus::not_measurable);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(evidence.reason.find("not a delayed copy") != std::string::npos);
}

TEST_CASE("Latency contract: a report that moves mid-render is inconclusive",
          "[audio][contract][latency]") {
    // There is no single "the" latency to prove over a moving report, so the
    // fixed-latency contract must not stand -- even though the audio's delay
    // never actually changed and the measurement would otherwise agree.
    g_config = {.true_delay = 512,
                .reported_delay = 512,
                .change_after_blocks = 8,
                .changed_delay = 256};

    const auto evidence =
        evaluate_reported_latency(delay_scenario("latency.changed").render());
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.report_observation == LatencyReportObservation::changed);
    REQUIRE(evidence.final_reported_samples == 256);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(evidence.reason.find("changed during the render") != std::string::npos);
    REQUIRE(evidence.gates_failure());
}

TEST_CASE("Latency contract: a report that changes and changes back is still inconclusive",
          "[audio][contract][latency]") {
    // The subtle one. Polling alone would see 512 at the start and 512 at the
    // end and call it stable. The latency-changed FLAG is what catches it -- and
    // it must, because a host that was notified mid-render has already acted on
    // the intermediate value.
    g_config = {.true_delay = 512,
                .reported_delay = 512,
                .change_after_blocks = 8,
                .changed_delay = 512};  // "changes" to the same value, but flags

    const auto evidence =
        evaluate_reported_latency(delay_scenario("latency.reverted").render());
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.reported_samples == 512);
    REQUIRE(evidence.final_reported_samples == 512);
    REQUIRE(evidence.report_observation == LatencyReportObservation::changed);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(evidence.gates_failure());
}

// ── Robustness across the render grid ───────────────────────────────────────

TEST_CASE("Latency contract: the proof holds across block partitions",
          "[audio][contract][latency]") {
    // The measured delay is a property of the processor, not of how the host
    // happens to chop the stream. A ragged final block must not shift it.
    g_config = {.true_delay = 512, .reported_delay = 512};

    for (int block : {1, 64, 128, 333, 1024}) {
        const auto evidence = evaluate_reported_latency(
            delay_scenario("latency.partitions", block).render());
        INFO("block_size = " << block << " -- "
                             << latency_evidence_summary(evidence));
        REQUIRE(evidence.measured_samples == 512);
        REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);
    }
}

TEST_CASE("Latency contract: the proof holds across sample rates",
          "[audio][contract][latency]") {
    // Latency is declared in SAMPLES, so the same processor must measure the
    // same number at every rate.
    g_config = {.true_delay = 512, .reported_delay = 512};

    for (double rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        auto scenario = RenderScenario(create_delay)
            .name("latency.rates")
            .sample_rate(rate)
            .block_size(256)
            .input(make_white_noise(2, kFrames, /*seed=*/0x51EED, 0.5f));

        const auto evidence = evaluate_reported_latency(scenario.render());
        INFO("sample_rate = " << rate << " -- "
                              << latency_evidence_summary(evidence));
        REQUIRE(evidence.measured_samples == 512);
        REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);
    }
}

// ── The marker policy ───────────────────────────────────────────────────────

TEST_CASE("Latency contract: the marker policy proves a report from one onset",
          "[audio][contract][latency]") {
    g_config = {.true_delay = 777, .reported_delay = 777};

    auto scenario = RenderScenario(create_delay)
        .name("latency.marker")
        .sample_rate(kSampleRate)
        .block_size(256)
        .input(make_impulse(2, kFrames, 1.0f, /*position=*/64));

    MarkerOffsetOptions options;
    options.input_marker_frame = 64;

    const auto evidence =
        evaluate_reported_latency_from_marker(scenario.render(), options);
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.policy == LatencyPolicy::marker_offset);
    REQUIRE(evidence.measured_samples == 777);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);
}

TEST_CASE("Latency contract: the marker policy catches a misreport",
          "[audio][contract][latency]") {
    g_config = {.true_delay = 777, .reported_delay = 700};

    auto scenario = RenderScenario(create_delay)
        .name("latency.marker-mismatch")
        .sample_rate(kSampleRate)
        .block_size(256)
        .input(make_impulse(2, kFrames, 1.0f, /*position=*/64));

    MarkerOffsetOptions options;
    options.input_marker_frame = 64;

    const auto evidence =
        evaluate_reported_latency_from_marker(scenario.render(), options);
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.delta_samples == 77);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::violated);
}

TEST_CASE("Latency contract: the marker policy refuses a non-unique marker",
          "[audio][contract][latency]") {
    // Two onsets and the output onset cannot be attributed to either. Refuse.
    g_config = {.true_delay = 512, .reported_delay = 512};

    auto scenario = RenderScenario(create_delay)
        .name("latency.marker-ambiguous")
        .sample_rate(kSampleRate)
        .block_size(256)
        .input(make_impulse_train(2, kFrames, /*period_frames=*/2048,
                                  /*amplitude=*/1.0f));

    MarkerOffsetOptions options;
    options.input_marker_frame = 0;

    const auto evidence =
        evaluate_reported_latency_from_marker(scenario.render(), options);
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.measurement_status ==
            LatencyMeasurementStatus::not_measurable);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(evidence.reason.find("not unique") != std::string::npos);
    REQUIRE(evidence.gates_failure());
}

TEST_CASE("Latency contract: the marker policy subtracts a declared intrinsic offset",
          "[audio][contract][latency]") {
    // A convolver whose IR begins with 100 samples of silence responds 100
    // samples late for a reason that is NOT latency. The author declares that,
    // and the contract must not charge it to the latency report.
    constexpr int kIntrinsic = 100;
    g_config = {.true_delay = 256 + kIntrinsic, .reported_delay = 256};

    auto scenario = RenderScenario(create_delay)
        .name("latency.marker-intrinsic")
        .sample_rate(kSampleRate)
        .block_size(256)
        .input(make_impulse(2, kFrames, 1.0f, /*position=*/32));

    MarkerOffsetOptions options;
    options.input_marker_frame = 32;
    options.intrinsic_response_offset = kIntrinsic;

    const auto evidence =
        evaluate_reported_latency_from_marker(scenario.render(), options);
    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.measured_samples == 256);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);

    // Without the declaration, the same render reads as a 100-sample misreport.
    MarkerOffsetOptions undeclared;
    undeclared.input_marker_frame = 32;
    const auto naive =
        evaluate_reported_latency_from_marker(scenario.render(), undeclared);
    REQUIRE(naive.delta_samples == kIntrinsic);
    REQUIRE(naive.contract_outcome == LatencyContractOutcome::violated);
}

// ── Evidence is serializable, and says the same thing everywhere ────────────

TEST_CASE("Latency contract: evidence serializes with a stable schema",
          "[audio][contract][latency]") {
    g_config = {.true_delay = 512, .reported_delay = 511};

    const auto evidence =
        evaluate_reported_latency(delay_scenario("latency.json").render());
    const auto json = latency_evidence_to_json(evidence);

    INFO(json);
    REQUIRE(json.find("\"schema_version\": 1") != std::string::npos);
    REQUIRE(json.find("\"report_status\": \"available\"") != std::string::npos);
    REQUIRE(json.find("\"reported_samples\": 511") != std::string::npos);
    REQUIRE(json.find("\"measured_samples\": 512") != std::string::npos);
    REQUIRE(json.find("\"delta_samples\": 1") != std::string::npos);
    REQUIRE(json.find("\"contract_outcome\": \"violated\"") != std::string::npos);
    REQUIRE(json.find("\"gates_failure\": true") != std::string::npos);
}

// ── Dogfood: the contract against REAL DSP, not just the fixture above ──────
//
// The delay-line fixture proves the evaluators are correct. It does not prove
// they work on DSP that genuinely buffers, reshapes, and reconstructs a signal.
// SpectralFrameEngine does: it is Pulp's STFT analysis→resynthesis engine, and
// its latency is fft_size + analysis_hop — a real, nontrivial, easy-to-get-wrong
// number (2560 samples here, 53 ms at 48 kHz).
//
// This is also the archetype the whole contract exists for. Bump the FFT size
// from 2048 to 4096 and the true latency moves by 2048 samples; if the reported
// constant does not move with it, the plugin misaligns against every other track
// in the session and nothing errors.

namespace {

constexpr int kFftSize = 2048;
constexpr int kAnalysisHop = 512;
constexpr int kSpectralLatency = kFftSize + kAnalysisHop;  // 2560

// Report `kSpectralLatency + g_spectral_latency_error` so a test can make this
// processor misreport by a known amount without touching the DSP.
int g_spectral_latency_error = 0;

// An identity spectral processor: analyze → (touch nothing) → resynthesize.
// The output is the input, delayed by the engine's latency and reconstructed
// through the STFT. Not bit-exact — overlap-add reconstruction is exact only up
// to float rounding, which is exactly why the contract has a null FLOOR rather
// than demanding a perfect null.
class SpectralIdentityProcessor : public pulp::format::Processor {
public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "SpectralIdentity",
            .manufacturer = "Pulp",
            .bundle_id = "com.pulp.test.spectral-identity",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Audio In", 2}},
            .output_buses = {{"Audio Out", 2}},
        };
    }

    void define_parameters(pulp::state::StateStore&) override {}

    void prepare(const pulp::format::PrepareContext& context) override {
        pulp::signal::SpectralFrameEngineConfig config;
        config.fft_size = kFftSize;
        config.analysis_hop = kAnalysisHop;
        config.channels = static_cast<int>(context.output_channels);
        config.max_block = std::max(context.max_buffer_size, 4096);
        engine_.prepare(config);
        reported_ = engine_.latency_samples() + g_spectral_latency_error;
    }

    int latency_samples() const override { return reported_; }

    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        const auto n = static_cast<int>(out.num_samples());
        const auto channels = std::min(out.num_channels(), in.num_channels());

        in_ptrs_.resize(channels);
        out_ptrs_.resize(channels);
        for (std::size_t ch = 0; ch < channels; ++ch) {
            in_ptrs_[ch] = in.channel_ptr(ch);
            out_ptrs_[ch] = out.channel_ptr(ch);
        }
        // Identity: hand every frame straight back untouched.
        engine_.process(in_ptrs_.data(), out_ptrs_.data(), n,
                        [](std::complex<float>* const*, int) {});
    }

private:
    pulp::signal::SpectralFrameEngine engine_;
    std::vector<const float*> in_ptrs_;
    std::vector<float*> out_ptrs_;
    int reported_ = 0;
};

std::unique_ptr<pulp::format::Processor> create_spectral_identity() {
    return std::make_unique<SpectralIdentityProcessor>();
}

RenderScenario spectral_scenario(const char* name) {
    return RenderScenario(create_spectral_identity)
        .name(name)
        .sample_rate(kSampleRate)
        .block_size(512)
        // Long enough to clear the 2560-sample latency AND leave a comfortable
        // window past the delay search. A too-short render is refused, not
        // silently mismeasured.
        .duration_frames(32768)
        .input(make_white_noise(2, 32768, /*seed=*/0x5EC7A, 0.5f));
}

// The engine's WOLA reconstruction is exact only up to float rounding, so the
// residual at the true delay does not reach zero. Measured: it nulls to
// -137.1 dB and beats its nearest competing delay by 140.0 dB (a pure delay
// line, for contrast, nulls to the -200 dB floor with a 202.9 dB margin). Both
// clear the default -60 dB null floor and 12 dB ambiguity margin with room to
// spare, which is the point: the thresholds are set for real DSP, not for
// bit-exact wires.
DelayedNullOptions spectral_options() {
    DelayedNullOptions options;
    options.max_delay_samples = 4096;  // must exceed the 2560 we expect
    return options;
}

} // namespace

TEST_CASE("Latency contract: real spectral DSP proves its own reported latency",
          "[audio][contract][latency][spectral]") {
    g_spectral_latency_error = 0;

    const auto evidence = evaluate_reported_latency(
        spectral_scenario("latency.spectral-identity").render(), spectral_options());

    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.reported_samples == kSpectralLatency);   // 2560
    REQUIRE(evidence.measured_samples == kSpectralLatency);   // and the audio agrees
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);

    // Guard the confidence figures the docs quote. Real STFT DSP nulls nowhere
    // near the -60 dB floor -- it nulls into the float noise floor -- and it is
    // not a close call between candidate delays. If a change to the engine's
    // reconstruction ever makes this a near-miss, that is a finding, and this
    // test is where it surfaces.
    REQUIRE(evidence.null_depth_db);
    REQUIRE(*evidence.null_depth_db < -100.0);
    REQUIRE(evidence.ambiguity_margin_db);
    REQUIRE(*evidence.ambiguity_margin_db > 50.0);
}

TEST_CASE("Latency contract: a spectral processor that misreports is caught",
          "[audio][contract][latency][spectral]") {
    // The bug this whole contract exists for: someone changed the FFT geometry
    // and the reported constant did not follow. Simulate the report lagging the
    // true delay by one analysis hop.
    g_spectral_latency_error = -kAnalysisHop;

    const auto evidence = evaluate_reported_latency(
        spectral_scenario("latency.spectral-misreport").render(), spectral_options());
    g_spectral_latency_error = 0;

    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.reported_samples == kSpectralLatency - kAnalysisHop);
    REQUIRE(evidence.measured_samples == kSpectralLatency);
    REQUIRE(evidence.delta_samples == kAnalysisHop);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::violated);
}

// ── Pinning the intended VALUE, not just self-consistency ───────────────────

TEST_CASE("Latency contract: expected_samples catches a delay that grew honestly",
          "[audio][contract][latency]") {
    // The gap self-consistency cannot see. A processor whose true delay AND
    // whose report both moved together is still perfectly compensated by the
    // host -- it SOUNDS right -- but the plugin quietly got slower. Only a
    // pinned expectation catches that.
    g_config = {.true_delay = 1024, .reported_delay = 1024};
    auto result = delay_scenario("latency.grew").render();

    auto honest = evaluate_reported_latency(result);
    REQUIRE(honest.contract_outcome == LatencyContractOutcome::satisfied);

    // Same evidence, now pinned to the latency this processor is SUPPOSED to have.
    apply_expected_samples(honest, /*expected=*/512);
    INFO(latency_evidence_summary(honest));
    REQUIRE(honest.expected_samples == 512);
    REQUIRE(honest.contract_outcome == LatencyContractOutcome::violated);
    REQUIRE(honest.reason.find("self-consistent") != std::string::npos);

    // And it does not fire when the value is what it should be.
    auto pinned_ok = evaluate_reported_latency(result);
    apply_expected_samples(pinned_ok, /*expected=*/1024);
    REQUIRE(pinned_ok.contract_outcome == LatencyContractOutcome::satisfied);
}

TEST_CASE("Latency contract: a pinned expectation does not mask a real mismatch",
          "[audio][contract][latency]") {
    // If the audio and the report already disagree, THAT is the more fundamental
    // finding. Pinning a value must not overwrite it with a value complaint.
    g_config = {.true_delay = 512, .reported_delay = 256};

    auto evidence = evaluate_reported_latency(delay_scenario("latency.pin-vs-mismatch").render());
    apply_expected_samples(evidence, /*expected=*/256);  // matches the (wrong) report

    INFO(latency_evidence_summary(evidence));
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::violated);
    // The reason must still name the audio-vs-report mismatch, not the pin.
    REQUIRE(evidence.reason.find("delayed by 512") != std::string::npos);
}

// ── The refusals, tested directly ───────────────────────────────────────────
//
// "It refuses rather than guesses" is the load-bearing claim of this whole
// contract, and every branch below is one of those refusals. They are pure
// functions over buffers, so they are exercised here directly rather than
// through a render: hand-built inputs make the degenerate cases (NaN, an empty
// buffer, a too-short render) expressible at all.
//
// Each asserts the OUTCOME and that the reason names the actual problem — a
// refusal whose message does not tell you what to fix is barely better than a
// wrong answer.

namespace {

pulp::audio::Buffer<float> filled(int channels, int frames, float value) {
    pulp::audio::Buffer<float> b(static_cast<std::size_t>(channels),
                                 static_cast<std::size_t>(frames));
    for (int ch = 0; ch < channels; ++ch) {
        auto s = b.channel(static_cast<std::size_t>(ch));
        for (int i = 0; i < frames; ++i) s[static_cast<std::size_t>(i)] = value;
    }
    return b;
}

// A buffer whose only onset sits at `frame` — the marker policy's stimulus.
pulp::audio::Buffer<float> single_marker(int channels, int frames, int frame) {
    auto b = filled(channels, frames, 0.0f);
    for (int ch = 0; ch < channels; ++ch)
        b.channel(static_cast<std::size_t>(ch))[static_cast<std::size_t>(frame)] = 1.0f;
    return b;
}

bool mentions(const LatencyEvidence& e, const char* fragment) {
    return e.reason.find(fragment) != std::string::npos;
}

} // namespace

TEST_CASE("Latency evidence: a measured delay with no report to check is inconclusive",
          "[audio][contract][latency][refusal]") {
    // Long enough to clear the default 8192-sample search window — otherwise the
    // "render too short" refusal fires first and this branch is never reached.
    const auto in = make_white_noise(1, 16384, /*seed=*/1, 0.5f);
    const auto evidence = measure_delayed_passthrough(in, in, /*reported=*/std::nullopt);

    // The delay IS measured (0) — but there is nothing to check it against, and
    // an unchecked measurement is not a passing contract.
    REQUIRE(evidence.measured_samples == 0);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(evidence.gates_failure());
    REQUIRE(mentions(evidence, "no latency report"));
}

TEST_CASE("Latency evidence: a negative report is not a valid delay",
          "[audio][contract][latency][refusal]") {
    const auto in = make_white_noise(1, 16384, /*seed=*/2, 0.5f);
    const auto evidence = measure_delayed_passthrough(in, in, /*reported=*/-64);

    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(mentions(evidence, "negative"));
}

TEST_CASE("Latency evidence: empty buffers cannot be measured",
          "[audio][contract][latency][refusal]") {
    pulp::audio::Buffer<float> empty;
    const auto in = make_white_noise(1, 4096, /*seed=*/3, 0.5f);

    const auto null_ev = measure_delayed_passthrough(empty, empty, 0);
    REQUIRE(null_ev.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(mentions(null_ev, "empty"));

    const auto marker_ev = measure_marker_offset(empty, empty, 0);
    REQUIRE(marker_ev.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(mentions(marker_ev, "empty"));
}

TEST_CASE("Latency evidence: a NaN/Inf output is refused, not measured",
          "[audio][contract][latency][refusal]") {
    // A processor that has blown up produces numbers, and an evaluator that
    // trusts them produces a confident delay drawn from garbage.
    const auto in = make_white_noise(1, 4096, /*seed=*/4, 0.5f);

    auto nan_out = in;
    nan_out.channel(0)[100] = std::numeric_limits<float>::quiet_NaN();
    const auto nan_ev = measure_delayed_passthrough(in, nan_out, 0);
    REQUIRE(nan_ev.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(mentions(nan_ev, "NaN"));

    auto inf_out = single_marker(1, 4096, 64);
    inf_out.channel(0)[200] = std::numeric_limits<float>::infinity();
    const auto inf_ev = measure_marker_offset(single_marker(1, 4096, 64), inf_out, 0);
    REQUIRE(inf_ev.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(mentions(inf_ev, "NaN"));
}

TEST_CASE("Latency evidence refuses non-finite input outside the scoring window",
          "[audio][contract][latency][latency-finite]") {
    SECTION("an infinite prefix cannot make the full-capture residual look silent") {
        const auto wet = make_white_noise(1, 512, 4, 0.5f);
        auto dry = wet;
        dry.channel(0)[0] = std::numeric_limits<float>::infinity();
        DelayedNullOptions options;
        options.require_full_capture = true;
        options.max_delay_samples = 32;
        const auto result = measure_delayed_passthrough(dry, wet, 0, options);
        CHECK(result.contract_outcome == LatencyContractOutcome::inconclusive);
        CHECK_FALSE(result.measured_samples.has_value());
        CHECK(mentions(result, "Inf"));
    }
    SECTION("a valid onset cannot excuse a NaN in the tail") {
        const auto wet = single_marker(1, 512, 0);
        auto dry = wet;
        dry.channel(0)[511] = std::numeric_limits<float>::quiet_NaN();
        const auto result = measure_marker_offset(dry, wet, 0);
        CHECK(result.contract_outcome == LatencyContractOutcome::inconclusive);
        CHECK_FALSE(result.measured_samples.has_value());
        CHECK(mentions(result, "NaN"));
    }
}

TEST_CASE("Latency evidence: a silent stimulus cannot reveal a delay",
          "[audio][contract][latency][refusal]") {
    const auto silence = filled(1, 16384, 0.0f);
    const auto evidence = measure_delayed_passthrough(silence, silence, 0);

    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(mentions(evidence, "silent"));
}

TEST_CASE("Latency evidence: a render too short for the search window is refused",
          "[audio][contract][latency][refusal]") {
    // Reserving max_delay frames for the search leaves too few to score on.
    // Reporting a delay drawn from a handful of samples would be a guess.
    const auto in = make_white_noise(1, 300, /*seed=*/5, 0.5f);
    DelayedNullOptions options;
    options.max_delay_samples = 280;  // leaves 20 frames < the 64-frame minimum

    const auto evidence = measure_delayed_passthrough(in, in, 0, options);
    REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
    REQUIRE(mentions(evidence, "too short"));
    // The refusal must be actionable, not just a rejection.
    REQUIRE(mentions(evidence, "Render longer"));
}

TEST_CASE("Latency evidence: the marker policy refuses a non-unique or absent onset",
          "[audio][contract][latency][refusal]") {
    SECTION("no onset in the input") {
        const auto flat = filled(1, 2048, 0.0f);
        const auto evidence = measure_marker_offset(flat, flat, 0);
        REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
        REQUIRE(mentions(evidence, "no marker"));
    }

    SECTION("two onsets — the output onset cannot be attributed to one of them") {
        auto two = single_marker(1, 2048, 64);
        two.channel(0)[512] = 1.0f;
        const auto evidence = measure_marker_offset(two, two, 0);
        REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
        REQUIRE(mentions(evidence, "not unique"));
    }

    SECTION("the declared marker frame disagrees with the stimulus") {
        // The author says the marker is at 0; it is actually at 64. Every number
        // downstream would be off by 64, silently.
        const auto in = single_marker(1, 2048, 64);
        MarkerOffsetOptions options;
        options.input_marker_frame = 0;

        const auto evidence = measure_marker_offset(in, in, 0, options);
        REQUIRE(evidence.contract_outcome == LatencyContractOutcome::inconclusive);
        REQUIRE(mentions(evidence, "disagree"));
    }
}

TEST_CASE("Latency evidence: the marker policy measures an onset offset",
          "[audio][contract][latency][latency-marker]") {
    constexpr int kMarker = 64, kDelay = 300;
    const auto in = single_marker(1, 4096, kMarker);
    const auto out = single_marker(1, 4096, kMarker + kDelay);

    MarkerOffsetOptions options;
    options.input_marker_frame = kMarker;

    SECTION("an honest report is proven") {
        const auto evidence = measure_marker_offset(in, out, kDelay, options);
        INFO(latency_evidence_summary(evidence));
        REQUIRE(evidence.measured_samples == kDelay);
        REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);
    }

    SECTION("delay the processor adds that is NOT latency is declared, not charged") {
        // e.g. leading silence in a known IR: the onset moves, but the host must
        // not compensate for it. Declaring it keeps it out of the latency claim.
        constexpr int kIntrinsic = 100;
        auto opts = options;
        opts.intrinsic_response_offset = kIntrinsic;

        const auto evidence = measure_marker_offset(in, out, kDelay - kIntrinsic, opts);
        REQUIRE(evidence.measured_samples == kDelay - kIntrinsic);
        REQUIRE(evidence.contract_outcome == LatencyContractOutcome::satisfied);
    }

    SECTION("a misreport is caught") {
        const auto evidence = measure_marker_offset(in, out, kDelay + 32, options);
        REQUIRE(evidence.contract_outcome == LatencyContractOutcome::violated);
        REQUIRE(evidence.delta_samples == -32);
    }
}

TEST_CASE("An independent capture needs one unambiguous output marker",
          "[audio][contract][latency][latency-unique-output]") {
    const auto input = single_marker(2, 512, 0);
    auto output = single_marker(2, 512, 10);
    output.channel(1)[11] = -0.125f;
    MarkerOffsetOptions strict;
    strict.require_unique_output_onset = true;
    const auto good = measure_marker_offset(input, output, 10, strict);
    CHECK(good.contract_outcome == LatencyContractOutcome::satisfied);
    CHECK(good.measured_samples == 10);
    CHECK(measure_marker_offset(input, output, 11, strict).contract_outcome ==
          LatencyContractOutcome::violated);

    output.channel(1)[100] = 0.25f;
    const auto ambiguous = measure_marker_offset(input, output, 10, strict);
    CHECK(ambiguous.contract_outcome == LatencyContractOutcome::inconclusive);
    CHECK_FALSE(ambiguous.measured_samples);
    CHECK_FALSE(ambiguous.delta_samples);
    CHECK(mentions(ambiguous, "output onset is not unique"));

    // A controlled render retains its first-onset policy for known multi-tap responses.
    CHECK(measure_marker_offset(input, output, 10).contract_outcome ==
          LatencyContractOutcome::satisfied);
}

TEST_CASE("Latency evidence: the artifact serializes every field it claims",
          "[audio][contract][latency][artifact]") {
    // The JSON artifact is the agent-facing surface. A field that silently stops
    // being written is a downstream tool reading stale or absent evidence.
    g_config = {.true_delay = 512, .reported_delay = 512};
    auto evidence = evaluate_reported_latency(delay_scenario("latency.artifact").render());
    apply_expected_samples(evidence, 512);

    const auto json = latency_evidence_to_json(evidence);
    INFO(json);
    for (const char* key : {"schema_version", "report_status", "reported_samples",
                            "final_reported_samples", "report_observation",
                            "observation_mode", "policy", "measurement_status",
                            "measured_samples", "delta_samples", "tolerance_samples",
                            "null_depth_db", "ambiguity_margin_db", "expected_samples",
                            "contract_outcome", "gates_failure", "reason"})
        REQUIRE(json.find(key) != std::string::npos);

    // Every enum spells itself — a to_string() that falls through to a default
    // would make the artifact lie about what happened.
    REQUIRE(std::string(to_string(LatencyReportStatus::available)) == "available");
    REQUIRE(std::string(to_string(LatencyReportStatus::unsupported)) == "unsupported");
    REQUIRE(std::string(to_string(LatencyReportStatus::query_failed)) == "query_failed");
    REQUIRE(std::string(to_string(LatencyContractOutcome::satisfied)) == "satisfied");
    REQUIRE(std::string(to_string(LatencyContractOutcome::violated)) == "violated");
    REQUIRE(std::string(to_string(LatencyContractOutcome::inconclusive)) == "inconclusive");
    REQUIRE(std::string(to_string(LatencyContractOutcome::not_requested)) == "not_requested");
    REQUIRE(std::string(to_string(LatencyPolicy::delayed_passthrough_null)) ==
            "delayed_passthrough_null");
    REQUIRE(std::string(to_string(LatencyPolicy::marker_offset)) == "marker_offset");
    REQUIRE(std::string(to_string(LatencyPolicy::none)) == "none");
    REQUIRE(std::string(to_string(LatencyMeasurementStatus::match)) == "match");
    REQUIRE(std::string(to_string(LatencyMeasurementStatus::mismatch)) == "mismatch");
    REQUIRE(std::string(to_string(LatencyMeasurementStatus::not_measurable)) ==
            "not_measurable");
    REQUIRE(std::string(to_string(LatencyMeasurementStatus::not_requested)) ==
            "not_requested");
    REQUIRE(std::string(to_string(LatencyReportObservation::stable)) == "stable");
    REQUIRE(std::string(to_string(LatencyReportObservation::changed)) == "changed");
    REQUIRE(std::string(to_string(LatencyReportObservation::unobservable)) ==
            "unobservable");
    REQUIRE(std::string(to_string(LatencyObservationMode::per_block_poll)) ==
            "per_block_poll");
    REQUIRE(std::string(to_string(LatencyObservationMode::none)) == "none");
}

TEST_CASE("Latency evidence: an unsupported report is never shown as verified",
          "[audio][contract][latency][refusal]") {
    // "This format cannot expose latency" is a different claim from "reports
    // zero", and must never be laundered into a passing contract.
    LatencyEvidence e;
    e.report_status = LatencyReportStatus::unsupported;
    e.reported_samples.reset();
    apply_report_observation(e);

    REQUIRE_FALSE(e.reported_samples.has_value());
    const auto json = latency_evidence_to_json(e);
    REQUIRE(json.find("unsupported") != std::string::npos);
}
