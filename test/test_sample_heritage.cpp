#include <pulp/audio/sample_heritage.hpp>
#include <pulp/audio/analysis/audio_spectrum.hpp>

#include "harness/rt_allocation_probe.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace {

using namespace pulp::audio;

SampleHeritageProfile all_stage_profile(bool bypass) {
    return {
        .schema_version = kSampleHeritageProfileSchemaVersion,
        .profile_id = "neutral.synthetic-v1",
        .host_sample_rate = 48000.0,
        .stages = {
            {bypass, SampleHeritageMachineDomainStage{48000.0}},
            {bypass, SampleHeritageQuantizationStage{12, 0.5f, 0x12345678u}},
            {bypass, SampleHeritageClockPitchStage{1.0}},
            {bypass, SampleHeritageDacHoldStage{2}},
            {bypass, SampleHeritageReconstructionFilterStage{12000.0}},
            {bypass, SampleHeritageNoiseStage{0.01f, 0xabcdefu}},
            {bypass, SampleHeritageOutputStage{0.75f}},
        },
    };
}

std::array<float, 16> render_noise(std::uint64_t seed) {
    SampleHeritageProfile profile{
        .schema_version = kSampleHeritageProfileSchemaVersion,
        .profile_id = "neutral.seed-proof",
        .host_sample_rate = 48000.0,
        .stages = {{false, SampleHeritageNoiseStage{
            .amplitude = 0.1f,
            .seed = seed,
            .seed_policy = SampleHeritageSeedPolicy::RestartFromProfileSeed,
        }}},
    };
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare(validated.profile));
    Buffer<float> output(1, 16);
    REQUIRE(engine.process(output.view()));
    std::array<float, 16> rendered{};
    std::copy(output.channel(0).begin(), output.channel(0).end(), rendered.begin());
    return rendered;
}

std::uint64_t oracle_next_random(std::uint64_t& state) {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * UINT64_C(2685821657736338717);
}

float oracle_bipolar_random(std::uint64_t& state) {
    const auto bits = static_cast<std::uint32_t>(oracle_next_random(state) >> 40);
    return static_cast<float>(bits) * (2.0f / 16777215.0f) - 1.0f;
}

SampleHeritageProfile rate_profile(double host_rate = 48000.0,
                                   double machine_rate = 32000.0,
                                   double clock_ratio = 1.25) {
    return {
        .schema_version = kSampleHeritageProfileSchemaVersion,
        .profile_id = "neutral.rate-pipeline-v2",
        .host_sample_rate = host_rate,
        .stages = {
            {false, SampleHeritageMachineDomainStage{machine_rate}},
            {false, SampleHeritageClockPitchStage{clock_ratio}},
        },
    };
}

struct ExactRender {
    std::vector<float> output;
    std::size_t input_frames = 0;
    std::size_t machine_frames = 0;
};

struct ClockTransitionRender {
    std::vector<float> output;
    std::size_t latency = 0;
};

ExactRender render_exact(const SampleHeritagePreparedProfile& profile,
                         std::span<const std::size_t> partitions,
                         std::size_t maximum_output_frames) {
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare({profile, 1, maximum_output_frames}) ==
            SampleHeritagePrepareStatus::Ok);
    std::vector<float> input(engine.maximum_input_frames());
    std::vector<float> output(maximum_output_frames);
    ExactRender rendered;
    std::uint64_t source_cursor = 0;
    for (const auto frames : partitions) {
        const auto plan = engine.plan_exact(frames);
        REQUIRE(plan.valid());
        REQUIRE(plan.input_frames <= input.size());
        for (std::size_t frame = 0; frame < plan.input_frames; ++frame) {
            const auto position = static_cast<double>(source_cursor + frame);
            input[frame] = static_cast<float>(
                0.45 * std::sin(position * 0.031) +
                0.15 * std::cos(position * 0.007));
        }
        const float* input_pointer = input.data();
        float* output_pointer = output.data();
        const BufferView<const float> input_view(&input_pointer, 1,
                                                 plan.input_frames);
        BufferView<float> output_view(&output_pointer, 1, frames);
        REQUIRE(engine.process_exact(plan, input_view, output_view) ==
                SampleHeritageProcessStatus::Ok);
        rendered.output.insert(rendered.output.end(), output.begin(),
                               output.begin() + static_cast<std::ptrdiff_t>(frames));
        rendered.input_frames += plan.input_frames;
        rendered.machine_frames += plan.machine_frames;
        source_cursor += plan.input_frames;
    }
    return rendered;
}

SampleHeritageProfile typed_voice_profile(
    std::vector<SampleHeritageVoiceBlockSpec> voice) {
    return {
        .schema_version = kSampleHeritageProfileSchemaVersion,
        .profile_id = "neutral.typed-voice-dsp",
        .host_sample_rate = 48000.0,
        .voice = std::move(voice),
    };
}

std::vector<float> render_typed_voice(
    std::vector<SampleHeritageVoiceBlockSpec> voice,
    std::span<const float> input,
    std::span<const std::size_t> partitions = {}) {
    const auto validated = validate_sample_heritage_profile(
        typed_voice_profile(std::move(voice)));
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare(validated.profile));
    Buffer<float> buffer(1, input.size());
    std::copy(input.begin(), input.end(), buffer.channel(0).begin());
    if (partitions.empty()) {
        REQUIRE(engine.process(buffer.view()));
    } else {
        std::size_t offset = 0;
        for (const auto frames : partitions) {
            REQUIRE(engine.process(buffer.view().slice(offset, frames)));
            offset += frames;
        }
        REQUIRE(offset == input.size());
    }
    return {buffer.channel(0).begin(), buffer.channel(0).end()};
}

ClockTransitionRender render_clock_transition(
    double initial_multiplier,
    double transitioned_multiplier,
    double maximum_factor,
    bool step,
    std::span<const std::size_t> transition_partitions) {
    const auto profile = typed_voice_profile({
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoicePitchBlock{
             SampleHeritagePitchFamily::VariableClock}},
    });
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    const auto maximum_output_frames = std::max<std::size_t>(
        4096, *std::max_element(transition_partitions.begin(),
                                transition_partitions.end()));
    REQUIRE(engine.prepare({
                .profile = validated.profile,
                .channel_count = 1,
                .maximum_output_frames = maximum_output_frames,
                .maximum_runtime_clock_factor = maximum_factor,
            }) == SampleHeritagePrepareStatus::Ok);

    const auto prelude_plan = engine.plan_exact(32, initial_multiplier);
    REQUIRE(prelude_plan.valid());
    Buffer<float> prelude_input(1, prelude_plan.input_frames);
    Buffer<float> prelude_output(1, prelude_plan.output_frames);
    REQUIRE(engine.process_exact(prelude_plan,
                                 std::as_const(prelude_input).view(),
                                 prelude_output.view()) ==
            SampleHeritageProcessStatus::Ok);

    ClockTransitionRender rendered;
    rendered.latency = static_cast<std::size_t>(engine.latency_output_frames());
    bool first_input = true;
    for (const auto frames : transition_partitions) {
        const auto plan = engine.plan_exact(frames, transitioned_multiplier);
        REQUIRE(plan.valid());
        Buffer<float> input(1, plan.input_frames);
        Buffer<float> output(1, plan.output_frames);
        if (step) {
            std::fill(input.channel(0).begin(), input.channel(0).end(), 1.0f);
        } else if (first_input && input.num_samples() != 0) {
            input.channel(0)[0] = 1.0f;
        }
        first_input = first_input && input.num_samples() == 0;
        REQUIRE(engine.process_exact(plan, std::as_const(input).view(),
                                     output.view()) ==
                SampleHeritageProcessStatus::Ok);
        rendered.output.insert(rendered.output.end(), output.channel(0).begin(),
                               output.channel(0).end());
    }
    return rendered;
}

double tone_projection(std::span<const float> samples, double frequency,
                       double sample_rate) {
    double sine = 0.0;
    double cosine = 0.0;
    for (std::size_t frame = 0; frame < samples.size(); ++frame) {
        const auto phase = 2.0 * std::numbers::pi * frequency * frame /
            sample_rate;
        sine += samples[frame] * std::sin(phase);
        cosine += samples[frame] * std::cos(phase);
    }
    return 2.0 * std::hypot(sine, cosine) / samples.size();
}

}  // namespace

TEST_CASE("Heritage profile validation produces one typed fixed prepared profile",
          "[audio][sampler][heritage]") {
    const auto validated = validate_sample_heritage_profile(all_stage_profile(true));
    REQUIRE(validated.valid());
    REQUIRE(validated.profile.schema_version == kSampleHeritageProfileSchemaVersion);
    REQUIRE(validated.profile.id() == "neutral.synthetic-v1");
    REQUIRE(validated.profile.stage_count == kSampleHeritageMaximumStages);

    auto invalid = all_stage_profile(true);
    invalid.profile_id = "Brand Model 1";
    REQUIRE(validate_sample_heritage_profile(invalid).status ==
            SampleHeritageProfileStatus::InvalidProfileId);
    invalid = all_stage_profile(true);
    invalid.schema_version += 1;
    REQUIRE(validate_sample_heritage_profile(invalid).status ==
            SampleHeritageProfileStatus::UnsupportedSchemaVersion);
    invalid = all_stage_profile(true);
    invalid.profile_id = "neutral..synthetic";
    REQUIRE(validate_sample_heritage_profile(invalid).status ==
            SampleHeritageProfileStatus::InvalidProfileId);
    invalid = all_stage_profile(true);
    invalid.stages.push_back({true, SampleHeritageOutputStage{}});
    REQUIRE(validate_sample_heritage_profile(invalid).status ==
            SampleHeritageProfileStatus::TooManyStages);
}

TEST_CASE("All heritage stages bypass bit-transparently",
          "[audio][sampler][heritage][bypass]") {
    const auto validated = validate_sample_heritage_profile(all_stage_profile(true));
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare(validated.profile));
    Buffer<float> audio(2, 257);
    for (std::size_t channel = 0; channel < audio.num_channels(); ++channel)
        for (std::size_t frame = 0; frame < audio.num_samples(); ++frame)
            audio.channel(channel)[frame] =
                static_cast<float>((frame * 17 + channel * 3) % 101) / 50.0f - 1.0f;
    const Buffer<float> reference = audio;
    REQUIRE(engine.process(audio.view()));
    for (std::size_t channel = 0; channel < audio.num_channels(); ++channel)
        for (std::size_t frame = 0; frame < audio.num_samples(); ++frame)
            REQUIRE(audio.channel(channel)[frame] == reference.channel(channel)[frame]);
}

TEST_CASE("Heritage noise is deterministic for explicit seeds and reset policy",
          "[audio][sampler][heritage][seed]") {
    const auto first = render_noise(0x1234u);
    const auto second = render_noise(0x1234u);
    const auto other = render_noise(0x5678u);
    REQUIRE(first == second);
    REQUIRE(first != other);
    REQUIRE(std::any_of(first.begin(), first.end(), [](float value) { return value != 0.0f; }));

    auto profile = all_stage_profile(true);
    profile.stages = {{false, SampleHeritageNoiseStage{0.1f, 0x1234u}}};
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare(validated.profile));
    Buffer<float> before(1, 8);
    REQUIRE(engine.process(before.view()));
    engine.reset();
    Buffer<float> after(1, 8);
    REQUIRE(engine.process(after.view()));
    for (std::size_t frame = 0; frame < 8; ++frame)
        REQUIRE(before.channel(0)[frame] == after.channel(0)[frame]);
}

TEST_CASE("Heritage validation accepts bounded machine and clock conversions",
          "[audio][sampler][heritage][validation]") {
    auto profile = all_stage_profile(true);
    profile.stages[0].bypass = false;
    std::get<SampleHeritageMachineDomainStage>(profile.stages[0].parameters).sample_rate =
        32000.0;
    auto result = validate_sample_heritage_profile(profile);
    REQUIRE(result.valid());

    profile = all_stage_profile(true);
    profile.stages[2].bypass = false;
    std::get<SampleHeritageClockPitchStage>(profile.stages[2].parameters).ratio = 0.99;
    result = validate_sample_heritage_profile(profile);
    REQUIRE(result.valid());

    profile = all_stage_profile(true);
    profile.stages[0].bypass = false;
    std::get<SampleHeritageMachineDomainStage>(profile.stages[0].parameters).sample_rate =
        8000.0;
    profile.stages[2].bypass = false;
    std::get<SampleHeritageClockPitchStage>(profile.stages[2].parameters).ratio = 1000.0;
    result = validate_sample_heritage_profile(profile);
    REQUIRE(result.status == SampleHeritageProfileStatus::UnsupportedRateConversion);
}

TEST_CASE("Heritage schema v2 enforces canonical topology and portable identity",
          "[audio][sampler][heritage][schema]") {
    auto reordered = rate_profile();
    std::swap(reordered.stages[0], reordered.stages[1]);
    const auto invalid = validate_sample_heritage_profile(reordered);
    REQUIRE(invalid.status == SampleHeritageProfileStatus::InvalidStageOrder);
    REQUIRE(invalid.stage_index == 1);

    auto first = rate_profile(44100.0, 32000.0, 1.0);
    auto second = first;
    second.host_sample_rate = 96000.0;
    const auto first_validated = validate_sample_heritage_profile(first);
    const auto second_validated = validate_sample_heritage_profile(second);
    REQUIRE(first_validated.valid());
    REQUIRE(second_validated.valid());
    REQUIRE(first_validated.profile.profile_digest ==
            second_validated.profile.profile_digest);

    auto clock_domain_filter = rate_profile(48000.0, 32000.0, 0.5);
    clock_domain_filter.stages.push_back(
        {false, SampleHeritageReconstructionFilterStage{9000.0}});
    const auto invalid_filter =
        validate_sample_heritage_profile(clock_domain_filter);
    REQUIRE(invalid_filter.status ==
            SampleHeritageProfileStatus::InvalidStageParameter);
    REQUIRE(invalid_filter.stage_index == 2);
}

TEST_CASE("Heritage duplicate stages and invalid deterministic seeds fail closed",
          "[audio][sampler][heritage][validation]") {
    auto profile = all_stage_profile(true);
    profile.stages[1] = {false, SampleHeritageNoiseStage{0.1f, 0x1234u}};
    auto result = validate_sample_heritage_profile(profile);
    REQUIRE(result.status == SampleHeritageProfileStatus::DuplicateStage);
    REQUIRE(result.stage_index == 5);

    profile = all_stage_profile(true);
    profile.stages[5] = {false, SampleHeritageNoiseStage{0.1f, 0}};
    result = validate_sample_heritage_profile(profile);
    REQUIRE(result.status == SampleHeritageProfileStatus::InvalidStageParameter);
    REQUIRE(result.stage_index == 5);

    profile = all_stage_profile(true);
    profile.stages[1] = {true, SampleHeritageQuantizationStage{
        12, 0.0f, 0, SampleHeritageSeedPolicy::ContinueSerializedState}};
    result = validate_sample_heritage_profile(profile);
    REQUIRE(result.status == SampleHeritageProfileStatus::InvalidStageParameter);
    REQUIRE(result.stage_index == 1);

    profile = all_stage_profile(true);
    profile.stages[5] = {true, SampleHeritageNoiseStage{
        0.0f, 0, SampleHeritageSeedPolicy::ContinueSerializedState}};
    result = validate_sample_heritage_profile(profile);
    REQUIRE(result.status == SampleHeritageProfileStatus::InvalidStageParameter);
    REQUIRE(result.stage_index == 5);
}

TEST_CASE("Heritage serialized seed state resumes the exact deterministic stream",
          "[audio][sampler][heritage][seed]") {
    SampleHeritageProfile profile{
        .schema_version = kSampleHeritageProfileSchemaVersion,
        .profile_id = "neutral.serialized-seed",
        .host_sample_rate = 48000.0,
        .stages = {{false, SampleHeritageNoiseStage{
            .amplitude = 0.1f,
            .seed = 0x123456u,
            .seed_policy = SampleHeritageSeedPolicy::ContinueSerializedState,
        }}},
    };
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());

    SampleHeritageEngine uninterrupted;
    REQUIRE(uninterrupted.prepare(validated.profile));
    Buffer<float> prefix(1, 11);
    REQUIRE(uninterrupted.process(prefix.view()));
    const auto serialized = uninterrupted.capture_runtime_state();
    REQUIRE(serialized.valid());
    REQUIRE(serialized.state.rng_state_count == 1);
    REQUIRE(serialized.state.rng_states[0].random_state != 0);
    Buffer<float> expected(1, 13);
    REQUIRE(uninterrupted.process(expected.view()));

    SampleHeritageEngine restored;
    REQUIRE(restored.prepare(validated.profile));
    REQUIRE(restored.restore_runtime_state(serialized.state) ==
            SampleHeritageRuntimeStateStatus::Ok);
    Buffer<float> actual(1, 13);
    REQUIRE(restored.process(actual.view()));
    for (std::size_t frame = 0; frame < actual.num_samples(); ++frame)
        REQUIRE(actual.channel(0)[frame] == expected.channel(0)[frame]);
}

TEST_CASE("Prepared heritage stages allocate nothing in the callback",
          "[audio][sampler][heritage][rt]") {
    const auto validated = validate_sample_heritage_profile(all_stage_profile(false));
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare(validated.profile));
    Buffer<float> audio(2, 512);
    for (std::size_t frame = 0; frame < audio.num_samples(); ++frame) {
        audio.channel(0)[frame] = std::sin(static_cast<float>(frame) * 0.1f) * 0.5f;
        audio.channel(1)[frame] = std::cos(static_cast<float>(frame) * 0.1f) * 0.5f;
    }
    bool processed = true;
    pulp::test::RtAllocationProbe probe;
    for (int callback = 0; callback < 10000; ++callback)
        processed = engine.process(audio.view()) && processed;
    REQUIRE(processed);
    REQUIRE_FALSE(probe.saw_allocation());
}

TEST_CASE("Heritage engine rejects forged prepared profiles before processing",
          "[audio][sampler][heritage][validation]") {
    auto validated = validate_sample_heritage_profile(all_stage_profile(true));
    REQUIRE(validated.valid());
    auto forged = validated.profile;
    forged.profile_id.fill('x');
    SampleHeritageEngine engine;
    REQUIRE_FALSE(engine.prepare(forged));

    forged = validated.profile;
    forged.stages[1].bypass = false;
    std::get<SampleHeritageQuantizationStage>(forged.stages[1].parameters).bit_depth = 0;
    REQUIRE_FALSE(engine.prepare(forged));
    REQUIRE_FALSE(engine.prepared());
}

TEST_CASE("Seeded heritage processing is invariant to callback partitioning",
          "[audio][sampler][heritage][seed]") {
    SampleHeritageProfile profile{
        .schema_version = kSampleHeritageProfileSchemaVersion,
        .profile_id = "neutral.partition-proof",
        .host_sample_rate = 48000.0,
        .stages = {{false, SampleHeritageQuantizationStage{
            .bit_depth = 10,
            .dither_lsb = 0.5f,
            .seed = 0x998877u,
        }}},
    };
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine whole_engine;
    SampleHeritageEngine split_engine;
    REQUIRE(whole_engine.prepare(validated.profile));
    REQUIRE(split_engine.prepare(validated.profile));
    Buffer<float> whole(2, 32);
    for (std::size_t frame = 0; frame < whole.num_samples(); ++frame) {
        whole.channel(0)[frame] = static_cast<float>(frame) / 64.0f;
        whole.channel(1)[frame] = -static_cast<float>(frame) / 64.0f;
    }
    Buffer<float> split = whole;
    REQUIRE(whole_engine.process(whole.view()));
    REQUIRE(split_engine.process(split.view().slice(0, 11)));
    REQUIRE(split_engine.process(split.view().slice(11, 21)));
    for (std::size_t channel = 0; channel < whole.num_channels(); ++channel)
        for (std::size_t frame = 0; frame < whole.num_samples(); ++frame)
            REQUIRE(whole.channel(channel)[frame] == split.channel(channel)[frame]);
}

TEST_CASE("Every synthetic heritage stage runs independently",
          "[audio][sampler][heritage][stages]") {
    const std::array<float, 4> input{0.12345f, 0.4f, -0.2f, 0.8f};
    const auto render = [&](SampleHeritageStageSpec stage) {
        SampleHeritageProfile profile{
            .schema_version = kSampleHeritageProfileSchemaVersion,
            .profile_id = "neutral.independent-stage",
            .host_sample_rate = 48000.0,
            .stages = {std::move(stage)},
        };
        const auto validated = validate_sample_heritage_profile(profile);
        REQUIRE(validated.valid());
        SampleHeritageEngine engine;
        REQUIRE(engine.prepare(validated.profile));
        Buffer<float> audio(1, input.size());
        std::copy(input.begin(), input.end(), audio.channel(0).begin());
        REQUIRE(engine.process(audio.view()));
        std::array<float, 4> output{};
        std::copy(audio.channel(0).begin(), audio.channel(0).end(), output.begin());
        return output;
    };

    REQUIRE(render({false, SampleHeritageMachineDomainStage{48000.0}}) == input);
    REQUIRE(render({false, SampleHeritageClockPitchStage{1.0}}) == input);

    const std::array<float, 4> quantized{
        16.0f / 128.0f, 51.0f / 128.0f,
        -26.0f / 128.0f, 102.0f / 128.0f,
    };
    REQUIRE(render({false, SampleHeritageQuantizationStage{8, 0.0f, 0}}) ==
            quantized);

    std::uint64_t quantizer_state = 0x1234u;
    std::array<float, 4> dithered_quantized{};
    for (std::size_t index = 0; index < input.size(); ++index) {
        const auto dither = oracle_bipolar_random(quantizer_state) * 0.5f;
        dithered_quantized[index] =
            std::round(std::clamp(input[index], -1.0f, 127.0f / 128.0f) *
                           128.0f +
                       dither) /
            128.0f;
    }
    REQUIRE(render({false, SampleHeritageQuantizationStage{8, 0.5f, 0x1234u}}) ==
            dithered_quantized);

    const std::array<float, 4> held{input[0], input[0], input[2], input[2]};
    REQUIRE(render({false, SampleHeritageDacHoldStage{2}}) == held);

    const auto pole = static_cast<float>(
        std::exp(-2.0 * std::numbers::pi * 12000.0 / 48000.0));
    std::array<float, 4> filtered{};
    float previous = 0.0f;
    for (std::size_t index = 0; index < input.size(); ++index) {
        previous = (1.0f - pole) * input[index] + pole * previous;
        filtered[index] = previous;
    }
    REQUIRE(render({false, SampleHeritageReconstructionFilterStage{12000.0}}) ==
            filtered);

    std::uint64_t noise_state = 0x1234u;
    std::array<float, 4> noisy{};
    for (std::size_t index = 0; index < input.size(); ++index) {
        noisy[index] = input[index] +
                       oracle_bipolar_random(noise_state) * 0.01f;
    }
    REQUIRE(render({false, SampleHeritageNoiseStage{0.01f, 0x1234u}}) == noisy);

    std::array<float, 4> scaled{};
    for (std::size_t index = 0; index < input.size(); ++index)
        scaled[index] = input[index] * 0.5f;
    REQUIRE(render({false, SampleHeritageOutputStage{0.5f}}) == scaled);
}

TEST_CASE("Typed heritage converters quantize fractional and companded codes",
          "[audio][sampler][heritage][converter]") {
    constexpr std::array<float, 7> input{
        -1.0f, -0.031f, -0.004f, 0.0f, 0.004f, 0.031f, 0.9f};
    const auto converter = [](SampleHeritageConverterFamily family,
                              float bit_depth,
                              float nonlinearity = 0.0f,
                              float dither = 0.0f) {
        return SampleHeritageVoiceBlockSpec{
            SampleHeritageBlockDomain::Voice, false,
            SampleHeritageVoiceConverterBlock{
                family, bit_depth, nonlinearity, dither,
                dither == 0.0f ? 0u : 0x123456u}};
    };

    const auto fractional = render_typed_voice(
        {converter(SampleHeritageConverterFamily::LinearPcm, 7.5f)}, input);
    const auto levels = std::exp2(6.5f);
    for (std::size_t index = 0; index < input.size(); ++index) {
        const auto expected = std::clamp(
            std::round(std::clamp(input[index], -1.0f, 1.0f) * levels),
            -std::floor(levels), std::floor(levels - 1.0f)) / levels;
        REQUIRE(fractional[index] == expected);
    }

    const auto linear = render_typed_voice(
        {converter(SampleHeritageConverterFamily::LinearPcm, 4.0f)}, input);
    const auto mu_law = render_typed_voice(
        {converter(SampleHeritageConverterFamily::MuLaw, 4.0f)}, input);
    const auto a_law = render_typed_voice(
        {converter(SampleHeritageConverterFamily::ALaw, 4.0f)}, input);
    REQUIRE(linear != mu_law);
    REQUIRE(mu_law != a_law);
    REQUIRE(linear[4] == 0.0f);
    REQUIRE(mu_law[4] != 0.0f);
    REQUIRE(a_law[4] != 0.0f);

    constexpr std::array partitions{std::size_t{2}, std::size_t{1},
                                    std::size_t{4}};
    const auto dithered_whole = render_typed_voice(
        {converter(SampleHeritageConverterFamily::MuLaw, 6.25f, 0.0f, 0.75f)},
        input);
    const auto dithered_split = render_typed_voice(
        {converter(SampleHeritageConverterFamily::MuLaw, 6.25f, 0.0f, 0.75f)},
        input, partitions);
    REQUIRE(dithered_whole == dithered_split);

    const auto nonlinear = render_typed_voice(
        {converter(SampleHeritageConverterFamily::LinearPcm, 16.0f, 1.0f)},
        input);
    REQUIRE(std::all_of(nonlinear.begin(), nonlinear.end(),
                        [](float sample) {
                            return std::isfinite(sample) && sample >= -1.0f &&
                                   sample <= 1.0f;
                        }));
    REQUIRE(nonlinear[5] > linear[5]);

    constexpr auto quiet_nan = std::numeric_limits<float>::quiet_NaN();
    constexpr std::array<float, 2> exceptional{-1.0e-8f, quiet_nan};
    const auto cached_companded = render_typed_voice(
        {converter(SampleHeritageConverterFamily::MuLaw, 8.0f)}, exceptional);
    REQUIRE(cached_companded[0] == 0.0f);
    REQUIRE(std::signbit(cached_companded[0]));
    REQUIRE(std::isnan(cached_companded[1]));
}

TEST_CASE("Typed heritage hold applies deterministic per-machine-sample droop",
          "[audio][sampler][heritage][hold]") {
    constexpr std::array<float, 8> input{1.0f, 0.8f, 0.6f, 0.4f,
                                         -1.0f, 0.0f, 0.0f, 0.0f};
    const auto block = SampleHeritageVoiceBlockSpec{
        SampleHeritageBlockDomain::Voice, false,
        SampleHeritageVoiceHoldDroopBlock{
            SampleHeritageHoldMode::ZeroOrder, 4, 0.25f}};
    const auto output = render_typed_voice({block}, input);
    const std::array<float, 8> expected{1.0f, 0.75f, 0.5625f, 0.421875f,
                                       -1.0f, -0.75f, -0.5625f, -0.421875f};
    REQUIRE(std::equal(output.begin(), output.end(), expected.begin()));
    constexpr std::array partitions{std::size_t{3}, std::size_t{2},
                                    std::size_t{3}};
    const auto split = render_typed_voice({block}, input, partitions);
    REQUIRE(std::equal(split.begin(), split.end(), expected.begin()));
}

TEST_CASE("Typed heritage reconstruction families have bounded stable responses",
          "[audio][sampler][heritage][filter]") {
    constexpr std::size_t frames = 16384;
    Buffer<float> impulse(1, frames);
    impulse.channel(0)[0] = 1.0f;
    constexpr std::array checkpoints{1000.0, 6000.0, 12000.0, 20000.0};
    const auto response = [&](SampleHeritageReconstructionFamily family,
                              SampleHeritageCutoffLaw law,
                              double cutoff,
                              std::uint8_t order,
                              float ripple,
                              float attenuation) {
        const auto profile = typed_voice_profile({{
            SampleHeritageBlockDomain::Voice, false,
            SampleHeritageVoiceReconstructionBlock{
                family, law, cutoff, order, ripple, attenuation}}});
        const auto validated = validate_sample_heritage_profile(profile);
        REQUIRE(validated.valid());
        SampleHeritageEngine engine;
        REQUIRE(engine.prepare(validated.profile));
        Buffer<float> output = impulse;
        REQUIRE(engine.process(output.view()));
        pulp::test::audio::ResponseOptions options;
        options.fft_length = static_cast<int>(frames);
        return pulp::test::audio::response_relative_to_input(
            std::as_const(impulse).view(), std::as_const(output).view(),
            48000.0, checkpoints, options);
    };

    const auto one_pole = response(
        SampleHeritageReconstructionFamily::OnePole,
        SampleHeritageCutoffLaw::FixedHz, 6000.0, 1, 0.0f, 0.0f);
    REQUIRE(one_pole.magnitude_db_at(1000.0) > -1.0);
    REQUIRE(one_pole.magnitude_db_at(20000.0) < -8.0);

    const auto butterworth = response(
        SampleHeritageReconstructionFamily::Butterworth,
        SampleHeritageCutoffLaw::MachineRateRatio, 0.125, 8, 0.0f, 0.0f);
    REQUIRE(butterworth.magnitude_db_at(1000.0) > -0.2);
    REQUIRE(butterworth.magnitude_db_at(12000.0) < -40.0);

    const auto chebyshev = response(
        SampleHeritageReconstructionFamily::Chebyshev,
        SampleHeritageCutoffLaw::FixedHz, 6000.0, 8, 1.0f, 0.0f);
    REQUIRE(chebyshev.magnitude_db_at(12000.0) < -45.0);
    REQUIRE(chebyshev.magnitude_db_at(6000.0) !=
            butterworth.magnitude_db_at(6000.0));

    const auto elliptic = response(
        SampleHeritageReconstructionFamily::Elliptic,
        SampleHeritageCutoffLaw::FixedHz, 6000.0, 8, 1.0f, 60.0f);
    REQUIRE(elliptic.magnitude_db_at(12000.0) <= -55.0);
    REQUIRE(elliptic.magnitude_db_at(20000.0) <= -55.0);
}

TEST_CASE("Typed heritage analog color is normalized bounded and measurable",
          "[audio][sampler][heritage][analog][thd]") {
    constexpr std::size_t frames = 16384;
    constexpr double sample_rate = 48000.0;
    constexpr double frequency = sample_rate * 127.0 / frames;
    std::vector<float> input(frames);
    for (std::size_t frame = 0; frame < frames; ++frame)
        input[frame] = static_cast<float>(
            0.65 * std::sin(2.0 * std::numbers::pi * frequency * frame /
                            sample_rate));
    const auto dry = render_typed_voice(
        {{SampleHeritageBlockDomain::Voice, false,
          SampleHeritageVoiceAnalogColorBlock{4.0f, 0.45f, 0.0f}}}, input);
    REQUIRE(std::equal(dry.begin(), dry.end(), input.begin()));
    const auto colored = render_typed_voice(
        {{SampleHeritageBlockDomain::Voice, false,
          SampleHeritageVoiceAnalogColorBlock{4.0f, 0.45f, 1.0f}}}, input);
    REQUIRE(std::all_of(colored.begin(), colored.end(), [](float sample) {
        return std::isfinite(sample) && sample >= -1.0f && sample <= 1.0f;
    }));
    Buffer<float> dry_buffer(1, frames);
    Buffer<float> colored_buffer(1, frames);
    std::copy(dry.begin(), dry.end(), dry_buffer.channel(0).begin());
    std::copy(colored.begin(), colored.end(), colored_buffer.channel(0).begin());
    pulp::test::audio::ThdOptions options;
    options.fft_length = static_cast<int>(frames);
    const auto dry_thd = pulp::test::audio::measure_thd(
        std::as_const(dry_buffer).view(), frequency, sample_rate, options);
    const auto colored_thd = pulp::test::audio::measure_thd(
        std::as_const(colored_buffer).view(), frequency, sample_rate, options);
    REQUIRE(colored_thd.thd_db() > dry_thd.thd_db() + 30.0);
    REQUIRE(colored_thd.thd_percent() > 1.0);

    constexpr std::array<float, 3> edge_input{-0.5f, 0.0f, 0.5f};
    const auto finite_edge = render_typed_voice(
        {{SampleHeritageBlockDomain::Voice, false,
          SampleHeritageVoiceAnalogColorBlock{
              std::numeric_limits<float>::denorm_min(), 1.0f, 1.0f}}},
        edge_input);
    REQUIRE(std::equal(finite_edge.begin(), finite_edge.end(),
                       edge_input.begin()));
    REQUIRE(std::all_of(finite_edge.begin(), finite_edge.end(),
                        [](float sample) { return std::isfinite(sample); }));
}

TEST_CASE("Typed heritage analog color delegates filtering to the four-pole module",
          "[audio][sampler][heritage][analog][filter]") {
    constexpr std::size_t frames = 8192;
    constexpr double sample_rate = 48000.0;
    const auto render_tone = [&](double frequency, float mix) {
        std::vector<float> input(frames);
        for (std::size_t frame = 0; frame < frames; ++frame)
            input[frame] = static_cast<float>(
                0.05 * std::sin(2.0 * std::numbers::pi * frequency * frame /
                                sample_rate));
        const auto output = render_typed_voice(
            {{SampleHeritageBlockDomain::Voice, false,
              SampleHeritageVoiceAnalogColorBlock{
                  .drive = 1.0f,
                  .asymmetry = 0.0f,
                  .mix = mix,
                  .filter_family =
                      SampleHeritageAnalogFilterFamily::Ladder4Pole,
                  .cutoff_law = SampleHeritageCutoffLaw::FixedHz,
                  .cutoff_value = 4000.0,
                  .resonance = 0.0f}}},
            input);
        double sum_squares = 0.0;
        for (std::size_t frame = frames / 2; frame < frames; ++frame)
            sum_squares += static_cast<double>(output[frame]) * output[frame];
        return std::pair{input, std::sqrt(sum_squares / (frames / 2))};
    };

    const auto [low_input, low_rms] = render_tone(1000.0, 1.0f);
    const auto [high_input, high_rms] = render_tone(16000.0, 1.0f);
    REQUIRE(low_rms > high_rms * 8.0);

    const auto bypassed = render_typed_voice(
        {{SampleHeritageBlockDomain::Voice, false,
          SampleHeritageVoiceAnalogColorBlock{
              .drive = 4.0f,
              .asymmetry = 0.5f,
              .mix = 0.0f,
              .filter_family = SampleHeritageAnalogFilterFamily::Ladder4Pole,
              .cutoff_law = SampleHeritageCutoffLaw::FixedHz,
              .cutoff_value = 4000.0,
              .resonance = 0.3f}}},
        low_input);
    REQUIRE(bypassed == low_input);
}

TEST_CASE("Typed heritage ladder accepts only its bounded stable envelope",
          "[audio][sampler][heritage][analog][filter][validation]") {
    const auto profile_for = [](double cutoff, float resonance,
                                SampleHeritageCutoffLaw law =
                                    SampleHeritageCutoffLaw::FixedHz) {
        return typed_voice_profile({{
            SampleHeritageBlockDomain::Voice, false,
            SampleHeritageVoiceAnalogColorBlock{
                .drive = 1.0f,
                .asymmetry = 0.0f,
                .mix = 1.0f,
                .filter_family = SampleHeritageAnalogFilterFamily::Ladder4Pole,
                .cutoff_law = law,
                .cutoff_value = cutoff,
                .resonance = resonance}}});
    };

    REQUIRE(validate_sample_heritage_profile(profile_for(23520.0, 0.3f)).valid());
    REQUIRE(validate_sample_heritage_profile(
                profile_for(0.49, 0.3f,
                            SampleHeritageCutoffLaw::MachineRateRatio))
                .valid());
    REQUIRE_FALSE(
        validate_sample_heritage_profile(profile_for(23520.01, 0.3f)).valid());
    REQUIRE_FALSE(validate_sample_heritage_profile(profile_for(23000.0, 0.5f))
                      .valid());
}

TEST_CASE("Typed heritage fixed-frame filters respect host-rate Nyquist",
          "[audio][sampler][heritage][filter][validation]") {
    auto reconstruction = typed_voice_profile({
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceMachineDomainBlock{96000.0}},
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceReconstructionBlock{
             SampleHeritageReconstructionFamily::Butterworth,
             SampleHeritageCutoffLaw::MachineRateRatio, 0.4, 4, 0.0f, 0.0f}}});
    REQUIRE_FALSE(validate_sample_heritage_profile(reconstruction).valid());

    auto analog = typed_voice_profile({
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceMachineDomainBlock{96000.0}},
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceAnalogColorBlock{
             .drive = 1.0f,
             .asymmetry = 0.0f,
             .mix = 1.0f,
             .filter_family = SampleHeritageAnalogFilterFamily::Ladder4Pole,
             .cutoff_law = SampleHeritageCutoffLaw::MachineRateRatio,
             .cutoff_value = 0.3,
             .resonance = 0.1f}}});
    REQUIRE_FALSE(validate_sample_heritage_profile(analog).valid());
}

TEST_CASE("Typed heritage analog tail bound covers impulse and saturated release",
          "[audio][sampler][heritage][analog][filter][tail]") {
    constexpr double sample_rate = 48000.0;
    constexpr std::array cutoffs{1.0, 539.695, 768.832, 1184.860, 1899.232,
                                 3425.444, 4879.780, 21741.298, 23520.0};
    constexpr std::array resonances{0.0f, 0.05f, 0.1f, 0.2f, 0.3f};
    constexpr std::size_t guard_frames = 256;

    for (const auto cutoff : cutoffs) {
        for (const auto resonance : resonances) {
            for (const bool saturated_step : {false, true}) {
                CAPTURE(cutoff, resonance, saturated_step);
                const auto profile = typed_voice_profile({{
                    SampleHeritageBlockDomain::Voice, false,
                    SampleHeritageVoiceAnalogColorBlock{
                        .drive = 1.0f,
                        .asymmetry = 0.0f,
                        .mix = 1.0f,
                        .filter_family =
                            SampleHeritageAnalogFilterFamily::Ladder4Pole,
                        .cutoff_law = SampleHeritageCutoffLaw::FixedHz,
                        .cutoff_value = cutoff,
                        .resonance = resonance}}});
                const auto validated = validate_sample_heritage_profile(profile);
                REQUIRE(validated.valid());

                SampleHeritageVoiceDsp dsp;
                REQUIRE(dsp.prepare(validated.profile, sample_rate));
                Buffer<float> excitation(1, saturated_step ? 4096 : 1);
                std::fill(excitation.channel(0).begin(),
                          excitation.channel(0).end(), 16.0f);
                dsp.process(excitation.view());

                const auto tail_frames = dsp.tail_machine_frames();
                REQUIRE(tail_frames > 0);
                REQUIRE(tail_frames <= static_cast<std::uint64_t>(
                                           sample_rate *
                                           SampleHeritageVoiceDsp::
                                               kMaximumTailSeconds));
                Buffer<float> tail(1, static_cast<std::size_t>(tail_frames));
                dsp.process_tail(tail.view());
                Buffer<float> guard(1, guard_frames);
                dsp.process_tail(guard.view());
                REQUIRE(std::all_of(
                    guard.channel(0).begin(), guard.channel(0).end(),
                    [](float sample) {
                        return std::abs(sample) <=
                               SampleHeritageVoiceDsp::kTailSilenceThreshold;
                    }));
            }
        }
    }
}

TEST_CASE("Active typed live cyclic stretch prepares in the exact engine",
          "[audio][sampler][heritage][validation]") {
    const auto profile = typed_voice_profile({{
        SampleHeritageBlockDomain::Voice, false,
        SampleHeritageVoiceLiveCyclicStretchBlock{
            1.5, 12.0, 2.0, true, 0, 0}}});
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare({validated.profile, 1, 128}) ==
            SampleHeritagePrepareStatus::Ok);
    const auto plan = engine.plan_exact(128);
    REQUIRE(plan.valid());
    REQUIRE(plan.pre_live_machine_frames > plan.machine_frames);
    Buffer<float> input(1, plan.input_frames);
    Buffer<float> output(1, plan.output_frames);
    for (std::size_t frame = 0; frame < input.num_samples(); ++frame)
        input.channel(0)[frame] = static_cast<float>(std::sin(frame * 0.1));
    const auto& const_input = input;
    REQUIRE(engine.process_exact(plan, const_input.view(), output.view()) ==
            SampleHeritageProcessStatus::Ok);
    REQUIRE(std::all_of(output.channel(0).begin(), output.channel(0).end(),
                        [](float sample) { return std::isfinite(sample); }));
}

TEST_CASE("Exact engine live cyclic sizing remains valid across fast cycle boundaries",
          "[audio][sampler][heritage][validation][live-cyclic]") {
    for (const auto factor : {0.5, 0.25}) {
        const auto profile = typed_voice_profile({{
            SampleHeritageBlockDomain::Voice, false,
            SampleHeritageVoiceLiveCyclicStretchBlock{
                factor, 10.0, 1.0, true, 0, 0}}});
        const auto validated = validate_sample_heritage_profile(profile);
        REQUIRE(validated.valid());
        SampleHeritageEngine engine;
        REQUIRE(engine.prepare({validated.profile, 1, 64}) ==
                SampleHeritagePrepareStatus::Ok);

        std::size_t source_cursor = 0;
        for (std::size_t block = 0; block < 48; ++block) {
            const auto plan = engine.plan_exact(64);
            REQUIRE(plan.valid());
            REQUIRE(plan.pre_live_machine_frames <=
                    engine.maximum_pre_live_machine_frames());
            Buffer<float> input(1, plan.input_frames);
            Buffer<float> output(1, plan.output_frames);
            for (std::size_t frame = 0; frame < plan.input_frames; ++frame)
                input.channel(0)[frame] = static_cast<float>(
                    std::sin(static_cast<double>(source_cursor + frame) * 0.01));
            REQUIRE(engine.process_exact(plan, std::as_const(input).view(),
                                         output.view()) ==
                    SampleHeritageProcessStatus::Ok);
            source_cursor += plan.input_frames;
        }
    }
}

TEST_CASE("Live cyclic preserves finite input SRC history at source exhaustion",
          "[audio][sampler][heritage][live-cyclic][src][eof]") {
    const auto profile = typed_voice_profile({
        {SampleHeritageBlockDomain::Voice, false, SampleHeritageVoiceMachineDomainBlock{32000.0}},
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceLiveCyclicStretchBlock{1.0, 10.0, 1.0, true, 0, 0}},
    });
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare({validated.profile, 1, 256}) == SampleHeritagePrepareStatus::Ok);
    const auto plan = engine.plan_exact(256);
    REQUIRE(plan.valid());
    REQUIRE(plan.input_frames > 64);
    Buffer<float> input(1, plan.input_frames);
    input.channel(0)[63] = 1.0f;
    Buffer<float> output(1, plan.output_frames);
    REQUIRE(engine.process_source_exact(plan, std::as_const(input).view(), output.view(), 64,
                                        true) == SampleHeritageProcessStatus::Ok);
    REQUIRE(engine.last_valid_output_frames() > 65);
    REQUIRE(std::any_of(output.channel(0).begin() + 65, output.channel(0).begin() + 128,
                        [](float value) { return std::abs(value) > 1.0e-5f; }));

    SampleHeritageEngine draining_engine;
    REQUIRE(draining_engine.prepare({validated.profile, 1, 32}) == SampleHeritagePrepareStatus::Ok);
    auto draining_plan = draining_engine.plan_exact(32);
    REQUIRE(draining_plan.valid());
    REQUIRE(draining_plan.input_frames > 1);
    const auto valid_input_frames = draining_plan.input_frames - 1;
    Buffer<float> draining_input(1, draining_plan.input_frames);
    draining_input.channel(0)[valid_input_frames - 1] = 1.0f;
    Buffer<float> draining_output(1, draining_plan.output_frames);
    REQUIRE(draining_engine.process_source_exact(
                draining_plan, std::as_const(draining_input).view(), draining_output.view(),
                valid_input_frames, true) == SampleHeritageProcessStatus::Ok);
    REQUIRE(draining_engine.tail_output_frames() > 0);
    bool tail_heard = false;
    for (std::size_t block = 0; block < 8; ++block) {
        draining_plan = draining_engine.plan_exact(32);
        REQUIRE(draining_plan.valid());
        Buffer<float> zero_input(1, draining_plan.input_frames);
        Buffer<float> tail_output(1, draining_plan.output_frames);
        REQUIRE(draining_engine.process_tail_exact(draining_plan, std::as_const(zero_input).view(),
                                                   tail_output.view()) ==
                SampleHeritageProcessStatus::Ok);
        tail_heard =
            tail_heard || std::any_of(tail_output.channel(0).begin(), tail_output.channel(0).end(),
                                      [](float value) { return std::abs(value) > 1.0e-5f; });
    }
    REQUIRE(tail_heard);
}

TEST_CASE("Typed heritage tails use an audible-silence bound and hard time cap",
          "[audio][sampler][heritage][tail]") {
    const auto profile = typed_voice_profile({
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceHoldDroopBlock{SampleHeritageHoldMode::ZeroOrder, 65536, 0.0f}},
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceReconstructionBlock{SampleHeritageReconstructionFamily::OnePole,
                                                SampleHeritageCutoffLaw::FixedHz, 1.0, 1, 0.0f,
                                                0.0f}},
    });
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare({validated.profile, 1, 64}) == SampleHeritagePrepareStatus::Ok);
    REQUIRE(engine.tail_output_frames() >= 65536);
    REQUIRE(engine.tail_output_frames() <= 480000);
}

TEST_CASE("Typed heritage tail processing suppresses converter excitation",
          "[audio][sampler][heritage][tail][seed]") {
    const auto profile = typed_voice_profile({
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceConverterBlock{
             SampleHeritageConverterFamily::LinearPcm, 8.0f, 0.0f, 1.0f,
             0x123456u,
             SampleHeritageSeedPolicy::ContinueSerializedState}},
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceReconstructionBlock{
             SampleHeritageReconstructionFamily::OnePole,
             SampleHeritageCutoffLaw::FixedHz, 2000.0, 1, 0.0f, 0.0f}},
    });
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare({validated.profile, 1, 64}) ==
            SampleHeritagePrepareStatus::Ok);

    auto plan = engine.plan_exact(1);
    Buffer<float> impulse(1, plan.input_frames);
    Buffer<float> first_output(1, 1);
    impulse.channel(0)[0] = 1.0f;
    REQUIRE(engine.process_exact(plan, std::as_const(impulse).view(),
                                 first_output.view()) ==
            SampleHeritageProcessStatus::Ok);
    const auto rng_before_tail = engine.capture_runtime_state();
    REQUIRE(rng_before_tail.valid());

    std::uint64_t remaining = engine.tail_output_frames();
    float final_sample = 1.0f;
    while (remaining != 0) {
        const auto frames = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, 64));
        plan = engine.plan_exact(frames);
        Buffer<float> zero_input(1, plan.input_frames);
        Buffer<float> output(1, frames);
        REQUIRE(engine.process_tail_exact(plan, std::as_const(zero_input).view(),
                                          output.view()) ==
                SampleHeritageProcessStatus::Ok);
        final_sample = output.channel(0).back();
        remaining -= frames;
    }
    REQUIRE(std::abs(final_sample) <=
            SampleHeritageVoiceDsp::kTailSilenceThreshold);
    const auto rng_after_tail = engine.capture_runtime_state();
    REQUIRE(rng_after_tail.valid());
    REQUIRE(rng_after_tail.state.rng_states[0].random_state ==
            rng_before_tail.state.rng_states[0].random_state);

    plan = engine.plan_exact(1);
    Buffer<float> nonzero(1, plan.input_frames);
    Buffer<float> rejected_output(1, 1);
    nonzero.channel(0)[0] = 0.25f;
    REQUIRE(engine.process_tail_exact(plan, std::as_const(nonzero).view(),
                                      rejected_output.view()) ==
            SampleHeritageProcessStatus::TailInputNotSilent);
}

TEST_CASE("Heritage causal two-leg SRC is bitwise partition invariant",
          "[audio][sampler][heritage][src][partition]") {
    const auto validated = validate_sample_heritage_profile(rate_profile());
    REQUIRE(validated.valid());
    constexpr std::array whole{std::size_t{1024}};
    constexpr std::array split{
        std::size_t{1}, std::size_t{7}, std::size_t{64}, std::size_t{3},
        std::size_t{257}, std::size_t{128}, std::size_t{511}, std::size_t{53},
    };
    static_assert(1 + 7 + 64 + 3 + 257 + 128 + 511 + 53 == 1024);
    const auto one = render_exact(validated.profile, whole, 1024);
    const auto many = render_exact(validated.profile, split, 1024);
    REQUIRE(one.output == many.output);
    REQUIRE(one.input_frames == many.input_frames);
    REQUIRE(one.machine_frames == many.machine_frames);
    REQUIRE(std::abs(static_cast<std::int64_t>(one.input_frames) - 1024) <= 1);
    REQUIRE(std::any_of(one.output.begin(), one.output.end(),
                        [](float sample) { return sample != 0.0f; }));
}

TEST_CASE("Runtime heritage clock has invariant latency and exact identity epoch",
          "[audio][sampler][heritage][src][clock]") {
    const auto profile = typed_voice_profile({
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoicePitchBlock{
             SampleHeritagePitchFamily::VariableClock}},
    });
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare({
                .profile = validated.profile,
                .channel_count = 1,
                .maximum_output_frames = 768,
                .maximum_runtime_clock_factor = 4.0,
            }) == SampleHeritagePrepareStatus::Ok);
    REQUIRE(engine.latency_output_frames() == 480.0);
    REQUIRE(engine.latency_output_frames(0.25) == 480.0);
    REQUIRE(engine.latency_output_frames(4.0) == 480.0);

    const auto plan = engine.plan_exact(768, 1.0);
    REQUIRE(plan.valid());
    REQUIRE(plan.input_frames == 768);
    Buffer<float> input(1, plan.input_frames);
    Buffer<float> output(1, plan.output_frames);
    for (std::size_t frame = 0; frame < input.num_samples(); ++frame)
        input.channel(0)[frame] = static_cast<float>(frame + 1) / 512.0f;
    REQUIRE(engine.process_exact(plan, std::as_const(input).view(), output.view()) ==
            SampleHeritageProcessStatus::Ok);
    for (std::size_t frame = 0; frame < 480; ++frame)
        REQUIRE(output.channel(0)[frame] == 0.0f);
    for (std::size_t frame = 480; frame < output.num_samples(); ++frame)
        REQUIRE(output.channel(0)[frame] == input.channel(0)[frame - 480]);

    const auto changed = engine.plan_exact(64, 2.0);
    REQUIRE(changed.valid());
    Buffer<float> changed_input(1, changed.input_frames);
    Buffer<float> changed_output(1, changed.output_frames);
    REQUIRE(engine.process_exact(changed, std::as_const(changed_input).view(),
                                 changed_output.view()) ==
            SampleHeritageProcessStatus::Ok);

    auto forged = engine.plan_exact(32, 1.5);
    REQUIRE(forged.valid());
    forged.runtime_clock_multiplier = 1.25;
    Buffer<float> forged_input(1, forged.input_frames);
    Buffer<float> forged_output(1, forged.output_frames);
    REQUIRE(engine.process_exact(forged, std::as_const(forged_input).view(),
                                 forged_output.view()) ==
            SampleHeritageProcessStatus::InvalidPlan);
    REQUIRE(engine.plan_exact(32, 0.249).status != SampleHeritagePlanStatus::Ok);
    REQUIRE(engine.plan_exact(32, 4.001).status != SampleHeritagePlanStatus::Ok);
}

TEST_CASE("Runtime heritage clock moves machine artifacts without moving source pitch",
          "[audio][sampler][heritage][src][clock][spectrum]") {
    const auto validated = validate_sample_heritage_profile(typed_voice_profile({
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceClockBlock{1.0}},
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoiceHoldDroopBlock{
             SampleHeritageHoldMode::ZeroOrder, 2, 0.0f}},
    }));
    REQUIRE(validated.valid());
    const auto render = [&](double clock) {
        SampleHeritageEngine engine;
        REQUIRE(engine.prepare({
                    .profile = validated.profile,
                    .channel_count = 1,
                    .maximum_output_frames = 8192,
                    .maximum_runtime_clock_factor = 4.0,
                }) == SampleHeritagePrepareStatus::Ok);
        const auto plan = engine.plan_exact(8192, clock, 1.0);
        REQUIRE(plan.valid());
        Buffer<float> input(1, plan.input_frames);
        Buffer<float> output(1, plan.output_frames);
        for (std::size_t frame = 0; frame < input.num_samples(); ++frame)
            input.channel(0)[frame] = static_cast<float>(
                0.7 * std::sin(2.0 * std::numbers::pi * 6000.0 * frame /
                               48000.0));
        REQUIRE(engine.process_exact(plan, std::as_const(input).view(),
                                     output.view()) ==
                SampleHeritageProcessStatus::Ok);
        return std::vector<float>(output.channel(0).begin(),
                                  output.channel(0).end());
    };

    const auto nominal = render(1.0);
    const auto doubled = render(2.0);
    const auto nominal_measured = std::span<const float>(nominal).subspan(1024);
    const auto doubled_measured = std::span<const float>(doubled).subspan(1024);
    const auto nominal_fundamental =
        tone_projection(nominal_measured, 6000.0, 48000.0);
    const auto doubled_fundamental =
        tone_projection(doubled_measured, 6000.0, 48000.0);
    REQUIRE(nominal_fundamental >
            tone_projection(nominal_measured, 12000.0, 48000.0) * 8.0);
    REQUIRE(doubled_fundamental >
            tone_projection(doubled_measured, 12000.0, 48000.0) * 8.0);
    REQUIRE(std::abs(doubled_fundamental - nominal_fundamental) > 0.02);
}

TEST_CASE("Typed reconstruction stays in one host frame across machine clocks",
          "[audio][sampler][heritage][src][clock][filter][spectrum]") {
    const auto render = [&](bool filtered, double clock) {
        auto profile = typed_voice_profile({
            {SampleHeritageBlockDomain::Voice, false,
             SampleHeritageVoiceClockBlock{1.0}},
        });
        if (filtered)
            profile.voice.push_back(
                {SampleHeritageBlockDomain::Voice, false,
                 SampleHeritageVoiceReconstructionBlock{
                     SampleHeritageReconstructionFamily::OnePole,
                     SampleHeritageCutoffLaw::FixedHz, 4000.0, 1, 0.0f,
                     0.0f}});
        const auto validated = validate_sample_heritage_profile(profile);
        REQUIRE(validated.valid());
        SampleHeritageEngine engine;
        REQUIRE(engine.prepare({
                    .profile = validated.profile,
                    .channel_count = 1,
                    .maximum_output_frames = 8192,
                    .maximum_runtime_clock_factor = 4.0,
                }) == SampleHeritagePrepareStatus::Ok);
        const auto plan = engine.plan_exact(8192, clock, 1.0);
        REQUIRE(plan.valid());
        Buffer<float> input(1, plan.input_frames);
        Buffer<float> output(1, plan.output_frames);
        for (std::size_t frame = 0; frame < input.num_samples(); ++frame)
            input.channel(0)[frame] = static_cast<float>(
                0.7 * std::sin(2.0 * std::numbers::pi * 6000.0 * frame /
                               48000.0));
        REQUIRE(engine.process_exact(plan, std::as_const(input).view(),
                                     output.view()) ==
                SampleHeritageProcessStatus::Ok);
        return tone_projection(
            std::span<const float>(output.channel(0)).subspan(2048),
            6000.0, 48000.0);
    };

    const auto slow_ratio = render(true, 0.5) / render(false, 0.5);
    const auto fast_ratio = render(true, 2.0) / render(false, 2.0);
    REQUIRE(slow_ratio < 0.7);
    REQUIRE(std::abs(slow_ratio - fast_ratio) < 0.01);
}

TEST_CASE("Runtime heritage clock is bitwise partition invariant at fixed factors",
          "[audio][sampler][heritage][src][clock][partition]") {
    const auto validated = validate_sample_heritage_profile(typed_voice_profile({
        {SampleHeritageBlockDomain::Voice, false,
         SampleHeritageVoicePitchBlock{
             SampleHeritagePitchFamily::VariableClock}},
    }));
    REQUIRE(validated.valid());
    const auto render = [&](std::span<const std::size_t> partitions,
                            double multiplier) {
        SampleHeritageEngine engine;
        REQUIRE(engine.prepare({
                    .profile = validated.profile,
                    .channel_count = 1,
                    .maximum_output_frames = 512,
                    .maximum_runtime_clock_factor = 4.0,
                }) == SampleHeritagePrepareStatus::Ok);
        std::vector<float> rendered;
        std::uint64_t source_cursor = 0;
        for (const auto frames : partitions) {
            const auto plan = engine.plan_exact(frames, multiplier);
            REQUIRE(plan.valid());
            Buffer<float> input(1, plan.input_frames);
            Buffer<float> output(1, plan.output_frames);
            for (std::size_t frame = 0; frame < input.num_samples(); ++frame)
                input.channel(0)[frame] = static_cast<float>(
                    0.6 * std::sin((source_cursor + frame) * 0.071));
            source_cursor += plan.input_frames;
            REQUIRE(engine.process_exact(plan, std::as_const(input).view(),
                                         output.view()) ==
                    SampleHeritageProcessStatus::Ok);
            rendered.insert(rendered.end(), output.channel(0).begin(),
                            output.channel(0).end());
        }
        return rendered;
    };
    constexpr std::array whole{std::size_t{512}};
    constexpr std::array split{std::size_t{7}, std::size_t{31},
                               std::size_t{128}, std::size_t{3},
                               std::size_t{343}};
    REQUIRE(render(whole, 1.0) == render(split, 1.0));
    REQUIRE(render(whole, 1.75) == render(split, 1.75));
    REQUIRE(render(whole, 0.375) == render(split, 0.375));
}

TEST_CASE("Runtime clock transitions preserve invariant measured latency",
          "[audio][sampler][heritage][src][clock][latency]") {
    const auto verify_impulse = [](double from, double to, double maximum) {
        const auto half = static_cast<double>(kHighQualitySampleSincHalfWidth);
        const auto expected_latency = static_cast<std::size_t>(
            std::ceil(half * maximum * maximum) +
            std::ceil(half * maximum));
        const std::array partitions{expected_latency + 64};
        const auto rendered = render_clock_transition(
            from, to, maximum, false, partitions);
        REQUIRE(rendered.latency == expected_latency);
        const auto peak = static_cast<std::size_t>(std::distance(
            rendered.output.begin(),
            std::max_element(rendered.output.begin(), rendered.output.end(),
                             [](float left, float right) {
                                 return std::abs(left) < std::abs(right);
                             })));
        REQUIRE(peak == expected_latency);
    };

    verify_impulse(1.0, 64.0, 64.0);
    verify_impulse(64.0, 1.0, 64.0);
    verify_impulse(1.5, 0.75, 4.0);

    constexpr std::size_t expected_latency =
        kHighQualitySampleSincHalfWidth * 64 * 65;
    const std::array partitions{expected_latency + 64};
    const auto step = render_clock_transition(
        1.0, 64.0, 64.0, true, partitions);
    const auto crossing = static_cast<std::size_t>(std::distance(
        step.output.begin(),
        std::find_if(step.output.begin(), step.output.end(),
                     [](float sample) { return sample >= 0.5f; })));
    REQUIRE(crossing == expected_latency);
}

TEST_CASE("Runtime clock transition correction is partition invariant",
          "[audio][sampler][heritage][src][clock][partition]") {
    constexpr std::size_t latency =
        kHighQualitySampleSincHalfWidth * 4 * 5;
    const std::array whole{latency + 79};
    const std::array split{
        std::size_t{1}, std::size_t{7}, std::size_t{31},
        std::size_t{64}, latency + 79 - 1 - 7 - 31 - 64};
    const auto one = render_clock_transition(1.5, 0.75, 4.0, false, whole);
    const auto many = render_clock_transition(1.5, 0.75, 4.0, false, split);
    REQUIRE(one.latency == many.latency);
    REQUIRE(one.output == many.output);
}

TEST_CASE("Heritage exact plans are bounded single-use contracts",
          "[audio][sampler][heritage][src][contract]") {
    const auto validated = validate_sample_heritage_profile(rate_profile());
    REQUIRE(validated.valid());
    SampleHeritageEngine legacy;
    REQUIRE_FALSE(legacy.prepare(validated.profile));
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare({validated.profile, 1, 128}) ==
            SampleHeritagePrepareStatus::Ok);
    REQUIRE(engine.machine_sample_rate() == 32000.0);
    REQUIRE(engine.clocked_sample_rate() == 40000.0);
    REQUIRE(engine.clock_ratio() == 1.25);
    const auto reported_latency = engine.latency_output_frames();
    REQUIRE(reported_latency > 0.0);
    SampleHeritageEngine latency_engine;
    REQUIRE(latency_engine.prepare({validated.profile, 1, 128}) ==
            SampleHeritagePrepareStatus::Ok);
    const auto latency_plan = latency_engine.plan_exact(128);
    REQUIRE(latency_plan.valid());
    Buffer<float> latency_input(1, latency_plan.input_frames);
    Buffer<float> latency_output(1, latency_plan.output_frames);
    latency_input.channel(0)[0] = 1.0f;
    REQUIRE(latency_engine.process_exact(
                latency_plan, std::as_const(latency_input).view(),
                latency_output.view()) == SampleHeritageProcessStatus::Ok);
    const auto measured_latency = static_cast<double>(std::distance(
        latency_output.channel(0).begin(),
        std::max_element(latency_output.channel(0).begin(),
                         latency_output.channel(0).end(),
                         [](float left, float right) {
                             return std::abs(left) < std::abs(right);
                         })));
    REQUIRE(std::abs(measured_latency - reported_latency) <= 1.0);
    REQUIRE(engine.tail_output_frames() >= 48);
    REQUIRE(engine.tail_output_frames() <
            std::numeric_limits<std::uint64_t>::max());

    const auto plan = engine.plan_exact(64);
    REQUIRE(plan.valid());
    REQUIRE(plan.input_frames > 0);
    REQUIRE(plan.input_frames <= engine.maximum_input_frames());
    REQUIRE(plan.machine_frames <= engine.maximum_machine_frames());
    std::vector<float> input(plan.input_frames, 0.25f);
    std::vector<float> output(64, -1.0f);
    const float* input_pointer = input.data();
    float* output_pointer = output.data();
    const BufferView<const float> short_input(&input_pointer, 1,
                                              plan.input_frames - 1);
    BufferView<float> output_view(&output_pointer, 1, output.size());
    REQUIRE(engine.process_exact(plan, short_input, output_view) ==
            SampleHeritageProcessStatus::InputFrameMismatch);
    REQUIRE(std::all_of(output.begin(), output.end(),
                        [](float sample) { return sample == -1.0f; }));

    const BufferView<const float> input_view(&input_pointer, 1, input.size());
    REQUIRE(engine.process_exact(plan, input_view, output_view) ==
            SampleHeritageProcessStatus::Ok);
    REQUIRE(engine.process_exact(plan, input_view, output_view) ==
            SampleHeritageProcessStatus::InvalidPlan);

    const auto stale = engine.plan_exact(8);
    engine.reset();
    REQUIRE(engine.process_exact(stale, input_view, output_view) ==
            SampleHeritageProcessStatus::InvalidPlan);
    const auto reset_plan = engine.plan_exact(64);
    REQUIRE(reset_plan.input_frames == plan.input_frames);
    REQUIRE(reset_plan.machine_frames == plan.machine_frames);
    std::vector<float> reset_output(64, -1.0f);
    float* reset_output_pointer = reset_output.data();
    BufferView<float> reset_output_view(&reset_output_pointer, 1,
                                        reset_output.size());
    REQUIRE(engine.process_exact(reset_plan, input_view, reset_output_view) ==
            SampleHeritageProcessStatus::Ok);
    REQUIRE(reset_output == output);
    REQUIRE(engine.plan_exact(129).status ==
            SampleHeritagePlanStatus::OutputTooLarge);
}

TEST_CASE("Heritage engines can share one immutable sinc kernel bank",
          "[audio][sampler][heritage][src]") {
    const auto validated = validate_sample_heritage_profile(rate_profile());
    REQUIRE(validated.valid());
    SampleSincKernelBank shared_bank;
    REQUIRE(shared_bank.build_dense_for_maximum_consumption(1.5));
    const auto shared_view = shared_bank.view();

    SampleHeritageEngine first;
    SampleHeritageEngine second;
    const SampleHeritagePrepareConfig config{
        validated.profile, 1, 128, &shared_view};
    REQUIRE(first.prepare(config) == SampleHeritagePrepareStatus::Ok);
    REQUIRE(second.prepare(config) == SampleHeritagePrepareStatus::Ok);

    const auto render = [](SampleHeritageEngine& engine) {
        const auto plan = engine.plan_exact(128);
        REQUIRE(plan.valid());
        std::vector<float> input(plan.input_frames);
        std::vector<float> output(plan.output_frames);
        for (std::size_t frame = 0; frame < input.size(); ++frame)
            input[frame] = static_cast<float>(
                0.4 * std::sin(static_cast<double>(frame) * 0.037));
        const float* input_pointer = input.data();
        float* output_pointer = output.data();
        const BufferView<const float> input_view(&input_pointer, 1, input.size());
        BufferView<float> output_view(&output_pointer, 1, output.size());
        REQUIRE(engine.process_exact(plan, input_view, output_view) ==
                SampleHeritageProcessStatus::Ok);
        return std::pair{plan, output};
    };

    const auto first_render = render(first);
    const auto second_render = render(second);
    REQUIRE(first_render.first.status == second_render.first.status);
    REQUIRE(first_render.first.output_frames ==
            second_render.first.output_frames);
    REQUIRE(first_render.first.input_frames ==
            second_render.first.input_frames);
    REQUIRE(first_render.first.machine_frames ==
            second_render.first.machine_frames);
    REQUIRE(first_render.second == second_render.second);

    first.reset();
    second.reset();
    const auto first_reset = render(first);
    const auto second_reset = render(second);
    REQUIRE(first_reset.first.input_frames ==
            first_render.first.input_frames);
    REQUIRE(first_reset.first.machine_frames ==
            first_render.first.machine_frames);
    REQUIRE(first_reset.second == first_render.second);
    REQUIRE(second_reset.second == second_render.second);

    first.release();
    second.reset();
    const auto second_after_peer_release = render(second);
    REQUIRE(second_after_peer_release.second == second_render.second);
    REQUIRE(shared_view.select(1.5).valid());
}

TEST_CASE("External heritage sinc banks fail closed when invalid or undersized",
          "[audio][sampler][heritage][src]") {
    const auto validated = validate_sample_heritage_profile(rate_profile());
    REQUIRE(validated.valid());

    const SampleSincKernelBankView invalid_view;
    SampleHeritageEngine invalid_engine;
    REQUIRE(invalid_engine.prepare(
                {validated.profile, 1, 64, &invalid_view}) ==
            SampleHeritagePrepareStatus::KernelBuildFailed);
    REQUIRE_FALSE(invalid_engine.prepared());

    SampleSincKernelBank undersized_bank;
    REQUIRE(undersized_bank.build_dense_for_maximum_consumption(1.0));
    const auto undersized_view = undersized_bank.view();
    SampleHeritageEngine undersized_engine;
    REQUIRE(undersized_engine.prepare(
                {validated.profile, 1, 64, &undersized_view}) ==
            SampleHeritagePrepareStatus::KernelBuildFailed);
    REQUIRE_FALSE(undersized_engine.prepared());
}

TEST_CASE("All-bypass exact heritage processing is direct and bit transparent",
          "[audio][sampler][heritage][src][bypass]") {
    auto profile = rate_profile();
    for (auto& stage : profile.stages) stage.bypass = true;
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare({validated.profile, 2, 257}) ==
            SampleHeritagePrepareStatus::Ok);
    REQUIRE(engine.latency_output_frames() == 0.0);
    REQUIRE(engine.tail_output_frames() == 0);
    const auto plan = engine.plan_exact(257);
    REQUIRE(plan.valid());
    REQUIRE(plan.input_frames == 257);
    REQUIRE(plan.machine_frames == 0);
    Buffer<float> input(2, 257);
    Buffer<float> output(2, 257);
    for (std::size_t channel = 0; channel < 2; ++channel)
        for (std::size_t frame = 0; frame < 257; ++frame)
            input.channel(channel)[frame] =
                static_cast<float>(channel * 257 + frame) * 0.001f - 0.2f;
    const auto input_view = static_cast<const Buffer<float>&>(input).view();
    REQUIRE(engine.process_exact(plan, input_view, output.view()) ==
            SampleHeritageProcessStatus::Ok);
    REQUIRE(std::equal(input.channel(0).begin(), input.channel(0).end(),
                       output.channel(0).begin()));
    REQUIRE(std::equal(input.channel(1).begin(), input.channel(1).end(),
                       output.channel(1).begin()));
}

TEST_CASE("Prepared exact heritage SRC allocates nothing in process calls",
          "[audio][sampler][heritage][src][rt]") {
    const auto validated = validate_sample_heritage_profile(rate_profile());
    REQUIRE(validated.valid());
    SampleHeritageEngine engine;
    REQUIRE(engine.prepare({validated.profile, 1, 64}) ==
            SampleHeritagePrepareStatus::Ok);
    std::vector<float> input(engine.maximum_input_frames(), 0.1f);
    std::array<float, 64> output{};
    const float* input_pointer = input.data();
    float* output_pointer = output.data();
    bool processed = true;
    pulp::test::RtAllocationProbe probe;
    for (int callback = 0; callback < 10000; ++callback) {
        const auto plan = engine.plan_exact(output.size());
        const BufferView<const float> input_view(&input_pointer, 1,
                                                 plan.input_frames);
        BufferView<float> output_view(&output_pointer, 1, output.size());
        processed = plan.valid() &&
            engine.process_exact(plan, input_view, output_view) ==
                SampleHeritageProcessStatus::Ok && processed;
    }
    REQUIRE(processed);
    REQUIRE_FALSE(probe.saw_allocation());
}

namespace {

SampleHeritagePreparedProfile prepared_bus_profile(
    SampleHeritageBusNoiseIdleBlock noise,
    std::optional<SampleHeritageBusOutputDriveBlock> output = std::nullopt) {
    SampleHeritageProfile profile{
        .schema_version = kSampleHeritageProfileSchemaVersion,
        .profile_id = "neutral.bus-dsp-v3",
        .host_sample_rate = 48000.0,
        .bus = {{SampleHeritageBlockDomain::Bus, false, noise}},
    };
    if (output.has_value())
        profile.bus.push_back(
            {SampleHeritageBlockDomain::Bus, false, *output});
    const auto validated = validate_sample_heritage_profile(profile);
    REQUIRE(validated.valid());
    return validated.profile;
}

std::vector<float> render_bus(SampleHeritageBusDsp& dsp,
                              std::size_t frames,
                              bool any_voice_active,
                              float input = 0.0f) {
    std::vector<float> output(frames, input);
    float* pointer = output.data();
    BufferView<float> view(&pointer, 1, output.size());
    REQUIRE(dsp.process(view, any_voice_active) ==
            SampleHeritageBusDspStatus::Ok);
    return output;
}

}  // namespace

TEST_CASE("Typed heritage bus noise and idle obey the voice-active gate",
          "[audio][sampler][heritage][bus][gate]") {
    const auto make = [](float noise, float idle,
                         SampleHeritageNoiseGate gate) {
        return prepared_bus_profile({
            .noise_amplitude = noise,
            .idle_amplitude = idle,
            .tilt_db_per_octave = 0.0f,
            .gate = gate,
            .seed = 0x12345678u,
            .seed_policy = SampleHeritageSeedPolicy::RestartFromProfileSeed,
            .tilt_reference_hz = 1000.0,
            .tilt_floor_hz = 20.0,
        });
    };

    SampleHeritageBusDsp gated_noise;
    REQUIRE(gated_noise.prepare(
                make(0.1f, 0.0f, SampleHeritageNoiseGate::VoiceActive),
                48000.0, 1) == SampleHeritageBusDspStatus::Ok);
    REQUIRE(render_bus(gated_noise, 128, false) ==
            std::vector<float>(128, 0.0f));
    REQUIRE(render_bus(gated_noise, 128, true) !=
            std::vector<float>(128, 0.0f));

    SampleHeritageBusDsp idle;
    REQUIRE(idle.prepare(
                make(0.0f, 0.1f, SampleHeritageNoiseGate::VoiceActive),
                48000.0, 1) == SampleHeritageBusDspStatus::Ok);
    REQUIRE(render_bus(idle, 128, false) != std::vector<float>(128, 0.0f));

    SampleHeritageBusDsp simultaneous;
    REQUIRE(simultaneous.prepare(
                make(0.1f, 0.1f, SampleHeritageNoiseGate::VoiceActive),
                48000.0, 1) == SampleHeritageBusDspStatus::Ok);
    const auto active = render_bus(simultaneous, 128, true);
    simultaneous.reset();
    const auto inactive = render_bus(simultaneous, 128, false);
    REQUIRE(active != inactive);

    SampleHeritageBusDsp always;
    REQUIRE(always.prepare(
                make(0.1f, 0.0f, SampleHeritageNoiseGate::AlwaysOn),
                48000.0, 1) == SampleHeritageBusDspStatus::Ok);
    REQUIRE(render_bus(always, 128, false) != std::vector<float>(128, 0.0f));
}

TEST_CASE("Typed heritage bus tilt follows its versioned shelf cascade",
          "[audio][sampler][heritage][bus][response]") {
    REQUIRE(kSampleHeritageSpectralTiltLawVersion == 1);
    const auto profile = prepared_bus_profile({
        .noise_amplitude = 0.1f,
        .idle_amplitude = 0.0f,
        .tilt_db_per_octave = -3.0f,
        .gate = SampleHeritageNoiseGate::AlwaysOn,
        .seed = 0x1234u,
        .seed_policy = SampleHeritageSeedPolicy::RestartFromProfileSeed,
        .tilt_reference_hz = 1000.0,
        .tilt_floor_hz = 20.0,
    });
    SampleHeritageBusDsp dsp;
    REQUIRE(dsp.prepare(profile, 48000.0, 1) ==
            SampleHeritageBusDspStatus::Ok);
    REQUIRE(std::abs(dsp.tilt_response_db(0, 1000.0)) < 1.0e-9);
    for (const auto frequency : {125.0, 250.0, 500.0, 2000.0, 4000.0,
                                 8000.0}) {
        const auto expected = -3.0 * std::log2(frequency / 1000.0);
        INFO("frequency: " << frequency);
        INFO("measured dB: " << dsp.tilt_response_db(0, frequency));
        INFO("expected dB: " << expected);
        REQUIRE(std::abs(dsp.tilt_response_db(0, frequency) - expected) < 1.5);
    }
    const auto below_floor = dsp.tilt_response_db(0, 1.0);
    const auto near_asymptote = dsp.tilt_response_db(0, 5.0);
    const auto at_floor = dsp.tilt_response_db(0, 20.0);
    REQUIRE(std::abs(below_floor - near_asymptote) < 0.01);
    REQUIRE(std::abs(below_floor - at_floor) > 0.5);
}

TEST_CASE("Typed heritage bus RNG is partition invariant and restorable",
          "[audio][sampler][heritage][bus][state][partition]") {
    const auto profile = prepared_bus_profile({
        .noise_amplitude = 0.03f,
        .idle_amplitude = 0.01f,
        .tilt_db_per_octave = -3.0f,
        .gate = SampleHeritageNoiseGate::VoiceActive,
        .seed = 0xabcdefu,
        .seed_policy = SampleHeritageSeedPolicy::ContinueSerializedState,
        .tilt_reference_hz = 1000.0,
        .tilt_floor_hz = 20.0,
    });
    SampleHeritageBusDsp whole;
    SampleHeritageBusDsp split;
    REQUIRE(whole.prepare(profile, 48000.0, 1) ==
            SampleHeritageBusDspStatus::Ok);
    REQUIRE(split.prepare(profile, 48000.0, 1) ==
            SampleHeritageBusDspStatus::Ok);
    const auto contiguous = render_bus(whole, 512, true);
    std::vector<float> partitioned;
    for (const auto frames : {std::size_t{17}, std::size_t{63},
                              std::size_t{128}, std::size_t{304}}) {
        const auto block = render_bus(split, frames, true);
        partitioned.insert(partitioned.end(), block.begin(), block.end());
    }
    REQUIRE(contiguous == partitioned);

    whole.reset();
    REQUIRE(render_bus(whole, 512, true) == contiguous);

    const auto state_profile = prepared_bus_profile({
        .noise_amplitude = 0.03f,
        .idle_amplitude = 0.01f,
        .tilt_db_per_octave = 0.0f,
        .gate = SampleHeritageNoiseGate::VoiceActive,
        .seed = 0xabcdefu,
        .seed_policy = SampleHeritageSeedPolicy::ContinueSerializedState,
        .tilt_reference_hz = 1000.0,
        .tilt_floor_hz = 20.0,
    });
    SampleHeritageBusDsp state_source;
    REQUIRE(state_source.prepare(state_profile, 48000.0, 1) ==
            SampleHeritageBusDspStatus::Ok);
    (void)render_bus(state_source, 512, true);
    SampleHeritageRuntimeEngineState state;
    REQUIRE(state_source.capture_runtime_state(state) ==
            SampleHeritageRuntimeStateStatus::Ok);
    const auto continuation = render_bus(state_source, 257, false);
    SampleHeritageBusDsp restored;
    REQUIRE(restored.prepare(state_profile, 48000.0, 1) ==
            SampleHeritageBusDspStatus::Ok);
    REQUIRE(restored.restore_runtime_state(state) ==
            SampleHeritageRuntimeStateStatus::Ok);
    REQUIRE(render_bus(restored, 257, false) == continuation);

}

TEST_CASE("Typed heritage bus output drive saturates softly at its ceiling",
          "[audio][sampler][heritage][bus][drive][thd]") {
    const SampleHeritageBusNoiseIdleBlock bypassed_noise{};
    const auto unity_profile = prepared_bus_profile(
        bypassed_noise, SampleHeritageBusOutputDriveBlock{1.0f, 0.8f});
    SampleHeritageBusDsp unity;
    REQUIRE(unity.prepare(unity_profile, 48000.0, 1) ==
            SampleHeritageBusDspStatus::Ok);
    std::array<float, 7> values{-1.0f, -0.8f, -0.25f, 0.0f,
                                0.25f, 0.8f, 1.0f};
    float* values_pointer = values.data();
    BufferView<float> values_view(&values_pointer, 1, values.size());
    REQUIRE(unity.process(values_view, false) ==
            SampleHeritageBusDspStatus::Ok);
    for (std::size_t index = 0; index < values.size(); ++index) {
        constexpr std::array<float, 7> input{
            -1.0f, -0.8f, -0.25f, 0.0f, 0.25f, 0.8f, 1.0f};
        REQUIRE(values[index] == Catch::Approx(
            0.8f * input[index] / (0.8f + std::abs(input[index]))));
        REQUIRE(std::abs(values[index]) < 0.8f);
    }
    REQUIRE(values.front() < values[1]);
    REQUIRE(values[5] < values.back());

    std::array<float, 3> non_finite{
        -std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::quiet_NaN()};
    float* non_finite_pointer = non_finite.data();
    BufferView<float> non_finite_view(&non_finite_pointer, 1,
                                      non_finite.size());
    REQUIRE(unity.process(non_finite_view, false) ==
            SampleHeritageBusDspStatus::Ok);
    REQUIRE(non_finite[0] == -0.8f);
    REQUIRE(non_finite[1] == 0.8f);
    REQUIRE(std::isnan(non_finite[2]));

    constexpr std::size_t frames = 16384;
    constexpr double sample_rate = 48000.0;
    constexpr double frequency = sample_rate * 127.0 / frames;
    Buffer<float> dry(1, frames);
    Buffer<float> driven(1, frames);
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const auto sample = static_cast<float>(
            0.65 * std::sin(2.0 * std::numbers::pi * frequency * frame /
                            sample_rate));
        dry.channel(0)[frame] = sample;
        driven.channel(0)[frame] = sample;
    }
    const auto driven_profile = prepared_bus_profile(
        bypassed_noise, SampleHeritageBusOutputDriveBlock{2.0f, 0.8f});
    SampleHeritageBusDsp drive;
    REQUIRE(drive.prepare(driven_profile, sample_rate, 1) ==
            SampleHeritageBusDspStatus::Ok);
    REQUIRE(drive.process(driven.view(), true) ==
            SampleHeritageBusDspStatus::Ok);
    REQUIRE(std::all_of(driven.channel(0).begin(), driven.channel(0).end(),
                        [](float sample) { return std::abs(sample) <= 0.8f; }));
    pulp::test::audio::ThdOptions options;
    options.fft_length = static_cast<int>(frames);
    const auto dry_thd = pulp::test::audio::measure_thd(
        std::as_const(dry).view(), frequency, sample_rate, options);
    const auto driven_thd = pulp::test::audio::measure_thd(
        std::as_const(driven).view(), frequency, sample_rate, options);
    REQUIRE(driven_thd.thd_percent() > 1.0);
    REQUIRE(driven_thd.thd_db() > dry_thd.thd_db() + 30.0);
}

TEST_CASE("Prepared typed heritage bus processing allocates nothing",
          "[audio][sampler][heritage][bus][rt]") {
    const auto profile = prepared_bus_profile(
        {.noise_amplitude = 0.03f,
         .idle_amplitude = 0.01f,
         .tilt_db_per_octave = 4.0f,
         .gate = SampleHeritageNoiseGate::VoiceActive,
         .seed = 0x1234u,
         .seed_policy = SampleHeritageSeedPolicy::ContinueSerializedState,
         .tilt_reference_hz = 1000.0,
         .tilt_floor_hz = 20.0},
        SampleHeritageBusOutputDriveBlock{2.0f, 0.9f});
    SampleHeritageBusDsp dsp;
    REQUIRE(dsp.prepare(profile, 48000.0, 2) ==
            SampleHeritageBusDspStatus::Ok);
    Buffer<float> buffer(2, 128);
    bool processed = true;
    pulp::test::RtAllocationProbe probe;
    for (int callback = 0; callback < 10000; ++callback) {
        buffer.clear();
        processed = dsp.process(buffer.view(), (callback & 1) != 0) ==
                        SampleHeritageBusDspStatus::Ok &&
                    processed;
    }
    REQUIRE(processed);
    REQUIRE_FALSE(probe.saw_allocation());
}

TEST_CASE("Heritage reconstruction preserves finite history across nonfinite audio",
          "[audio][sampler][heritage][recovery]") {
    constexpr std::size_t frames = 513;
    for (const double rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        for (int kind = 0; kind != 5; ++kind) {
            SampleHeritageProfile source{
                .schema_version = kSampleHeritageProfileSchemaVersion,
                .profile_id = "neutral.reconstruction-recovery",
                .host_sample_rate = rate,
            };
            if (kind == 0) {
                source.stages = {{false, SampleHeritageReconstructionFilterStage{2000.0}}};
            } else {
                source.voice = {{SampleHeritageBlockDomain::Voice, false,
                                 SampleHeritageVoiceReconstructionBlock{
                                     static_cast<SampleHeritageReconstructionFamily>(kind - 1),
                                     SampleHeritageCutoffLaw::FixedHz, 2000.0,
                                     static_cast<std::uint8_t>(kind == 1 ? 1 : 4),
                                     kind >= 3 ? 0.5f : 0.0f, kind == 4 ? 60.0f : 0.0f}}};
            }
            const auto validated = validate_sample_heritage_profile(source);
            REQUIRE(validated.valid());
            SampleHeritageEngine actual;
            SampleHeritageEngine reference;
            REQUIRE(actual.prepare({validated.profile, 2, frames}) ==
                    SampleHeritagePrepareStatus::Ok);
            REQUIRE(reference.prepare({validated.profile, 2, frames}) ==
                    SampleHeritagePrepareStatus::Ok);
            Buffer<float> input(2, frames);
            Buffer<float> clean(2, frames);
            Buffer<float> output(2, frames);
            Buffer<float> expected(2, frames);
            for (std::size_t channel = 0; channel < 2; ++channel) {
                for (std::size_t frame = 0; frame < frames; ++frame) {
                    input.channel(channel)[frame] = static_cast<float>(
                        0.2 * std::sin(0.17 * static_cast<double>(frame + channel)));
                }
            }
            clean = input;
            input.channel(0)[31] = std::numeric_limits<float>::quiet_NaN();
            input.channel(0)[32] = std::numeric_limits<float>::infinity();
            input.channel(0)[127] = -std::numeric_limits<float>::infinity();
            for (const auto frame : {31, 32, 127})
                clean.channel(0)[frame] = 0.0f;
            REQUIRE(reference.process_exact(reference.plan_exact(frames),
                                            std::as_const(clean).view(),
                                            expected.view()) == SampleHeritageProcessStatus::Ok);
            for (int pass = 0; pass != 2; ++pass) {
                actual.reset();
                std::size_t offset = 0;
                for (const std::size_t count : {0u, 1u, 31u, 0u, 95u, 1u, 128u, 257u}) {
                    const auto plan = actual.plan_exact(count);
                    REQUIRE(plan.valid());
                    REQUIRE(actual.process_exact(plan,
                                                 std::as_const(input).view().slice(offset, count),
                                                 output.view().slice(offset, count)) ==
                            SampleHeritageProcessStatus::Ok);
                    offset += count;
                }
                REQUIRE(offset == frames);
                double error = 0.0;
                for (std::size_t channel = 0; channel < 2; ++channel) {
                    for (std::size_t frame = 0; frame < frames; ++frame) {
                        REQUIRE(std::isfinite(output.channel(channel)[frame]));
                        error = std::max(
                            error, static_cast<double>(std::abs(output.channel(channel)[frame] -
                                                                expected.channel(channel)[frame])));
                    }
                }
                INFO("rate " << rate << ", filter " << kind << ", pass " << pass);
                REQUIRE(error == 0.0);
            }
        }
    }
}
