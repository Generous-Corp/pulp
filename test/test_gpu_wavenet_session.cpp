#include <pulp/gpu_audio/gpu_audio_provider_pool.hpp>
#include <pulp/gpu_audio/gpu_wavenet.hpp>
#include <pulp/gpu_audio/gpu_wavenet_realtime_node.hpp>
#include "detail/a1_wavenet_wgsl.hpp"
#include "detail/gpu_audio_provider_pool_test_access.hpp"
#include "detail/nam_tcn_artifact.hpp"
#include "detail/realtime_gpu_audio_path.hpp"
#include "detail/wavenet_realtime_channel.hpp"
#include "detail/wavenet_streaming_backend.hpp"
#include "detail/shared_io_trace.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>

using namespace pulp::gpu_audio;

namespace {
struct Fixture {
    std::uint32_t dilation = 1;
    GpuWaveNetLayerDescriptor layer{
        .input_size = 1,
        .condition_size = 1,
        .channels = 1,
        .kernel = 2,
        .head_size = 1,
        .dilation = dilation,
        .gated = false,
        .head_bias = false,
        .tanh_activation = true,
    };
    std::array<float, 9> weights{1.0f, 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f};

    GpuWaveNetDescriptor descriptor() const noexcept {
        return {.block_size = 2,
                .sample_rate = 48'000,
                .stream_instances = 1,
                .head_scale = 1.0f,
                .layers = {&layer, 1},
                .weight_count = weights.size()};
    }
};
} // namespace

TEST_CASE("public WaveNet session rejects a weight span that disagrees with the descriptor",
          "[gpu_audio][wavenet][session]") {
    Fixture fixture;
    const auto descriptor = fixture.descriptor();
    const auto result = GpuWaveNetSession::create(
        {.descriptor = descriptor,
         .weights = std::span<const float>(fixture.weights.data(), fixture.weights.size() - 1),
         .slots = 2});
    CHECK_FALSE(result);
    CHECK(result.error == GpuWaveNetSessionError::InvalidWeights);
}

TEST_CASE("public WaveNet session reports provider capability without exposing detail types",
          "[gpu_audio][wavenet][session]") {
    Fixture fixture;
    const auto result = GpuWaveNetSession::create(
        {.descriptor = fixture.descriptor(), .weights = fixture.weights, .slots = 2});

    if (!result.session) {
        CHECK(result.error == GpuWaveNetSessionError::ProviderUnavailable);
        return;
    }
    REQUIRE(result);
    auto& session = *result.session;
    CHECK(session.prepared());
    CHECK(session.block_size() == fixture.descriptor().block_size);
    CHECK(session.completion_policy() == GpuWaveNetCompletionPolicy::ProcessEvents);
    CHECK(session.completion_policy_supported());

    const std::array<float, 2> input{1.0f, 2.0f};
    std::array<float, 2> output{0.0f, 0.0f};
    REQUIRE(session.submit_block(input, 1));

    std::optional<GpuWaveNetBlockResult> completion;
    for (int attempt = 0; attempt < 200 && !completion; ++attempt) {
        session.service(
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count()));
        completion = session.receive(output);
        if (!completion)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(completion);
    REQUIRE(completion->status == GpuWaveNetBlockStatus::GpuDelivered);
    CHECK(completion->sequence == 1);
    CHECK(output[0] == Catch::Approx(0.0f).margin(1.0e-5));
    CHECK(output[1] == Catch::Approx(std::tanh(0.5f)).margin(1.0e-5));
    REQUIRE(session.release());
}

TEST_CASE("WaveNet session preserves small activation values",
          "[gpu_audio][wavenet][session][small-activation]") {
    const bool gated = GENERATE(false, true);
    Fixture fixture;
    fixture.layer.gated = gated;
    // The raw input feeds the tanh preactivation directly. The gated case
    // adds a separate zero preactivation, so sigmoid contributes exactly 0.5.
    const std::vector<float> weights =
        gated ? std::vector<float>{1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 1}
              : std::vector<float>{1, 0, 0, 0, 1, 0, 0, 1, 1};
    constexpr std::size_t frames = 256;
    auto descriptor = fixture.descriptor();
    descriptor.block_size = frames;
    descriptor.weight_count = weights.size();
    auto result =
        GpuWaveNetSession::create({.descriptor = descriptor, .weights = weights, .slots = 2});
    if (result.error == GpuWaveNetSessionError::ProviderUnavailable)
        SKIP("physical WaveNet provider unavailable");
    REQUIRE(result);

    std::array<float, frames> input{}, output{};
    constexpr int sweepFrames = 247;
    for (int i = 0; i < sweepFrames; ++i)
        input[i] = static_cast<float>(i - sweepFrames / 2) / 512.0f;
    constexpr float cutoff = 0.25f;
    const float inside = std::nextafter(cutoff, 0.0f);
    const float outside = std::nextafter(cutoff, 1.0f);
    const std::array boundary{-outside, -cutoff, -inside, inside, cutoff, outside};
    std::copy(boundary.begin(), boundary.end(), input.begin() + sweepFrames);
    input[253] = -30.0f;
    input[254] = 30.0f;
    input[255] = 0x1p-20f;

    auto& session = *result.session;
    REQUIRE(session.submit_block(input, 1));
    const auto now = [] {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    };
    const auto stop = now() + 1'000'000'000;
    std::optional<GpuWaveNetBlockResult> completion;
    while (!completion && now() < stop) {
        (void)session.service_until(std::min<std::uint64_t>(stop, now() + 1'000'000));
        completion = session.receive(output);
    }
    REQUIRE(completion);
    REQUIRE(completion->status == GpuWaveNetBlockStatus::GpuDelivered);
    REQUIRE(completion->sequence == 1);
    REQUIRE(session.release());

    const double scale = gated ? 0.5 : 1.0;
    for (std::size_t i = 0; i < frames; ++i) {
        CAPTURE(gated, i, input[i]);
        const double expected = scale * std::tanh(static_cast<double>(input[i]));
        const double margin = std::abs(input[i]) < 0.25f ? 2e-8 : 2e-7;
        CHECK(std::abs(output[i] - expected) < scale * margin);
    }
    // An ULP-sized reversal can occur when the native branch rounds
    // differently. Still bound the jump as the input crosses either cutoff.
    for (int start : {sweepFrames, sweepFrames + 3}) {
        for (int i = start; i < start + 2; ++i)
            CHECK(output[i] <= output[i + 1] + scale * 4e-8);
    }
}

TEST_CASE("WaveNet session never delivers a non-finite block from finite weights",
          "[gpu_audio][wavenet][session][nonfinite]") {
    // The head weight decides: tanh(0.5) keeps the largest finite scale in
    // range, four times that does not.
    const auto [head, finite] = GENERATE(std::pair{1.0f, true}, std::pair{4.0f, false});
    CAPTURE(head);
    Fixture fixture;
    fixture.weights[7] = head;
    fixture.weights[8] = std::numeric_limits<float>::max(); // the scale, stored twice
    auto descriptor = fixture.descriptor();
    descriptor.head_scale = std::numeric_limits<float>::max();
    const auto result = GpuWaveNetSession::create(
        {.descriptor = descriptor, .weights = fixture.weights, .slots = 2});
    if (!result.session) {
        CHECK(result.error == GpuWaveNetSessionError::ProviderUnavailable);
        return;
    }
    REQUIRE(result);
    auto& session = *result.session;
    const std::array<float, 2> input{1.0f, 2.0f};
    std::array<float, 2> output{42.0f, 42.0f};
    REQUIRE(session.submit_block(input, 1));
    std::optional<GpuWaveNetBlockResult> completion;
    for (int attempt = 0; attempt < 2'000 && !completion; ++attempt) {
        session.service(
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count()));
        completion = session.receive(output);
        if (!completion)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(completion);
    INFO("output " << output[0] << " " << output[1]);
    CHECK(std::isfinite(output[0]));
    CHECK(std::isfinite(output[1]));
    CHECK(completion->status ==
          (finite ? GpuWaveNetBlockStatus::GpuDelivered : GpuWaveNetBlockStatus::ProviderFailed));
    CHECK((output[1] == 42.0f) == !finite);
    REQUIRE(session.release());
}

TEST_CASE("WaveNet session delivers nothing once its device is lost",
          "[gpu_audio][wavenet][session][lost]") {
    const bool lost = GENERATE(false, true);
    CAPTURE(lost);
    Fixture fixture;
    const auto result = GpuWaveNetSession::create(
        {.descriptor = fixture.descriptor(), .weights = fixture.weights, .slots = 2});
    if (!result.session) {
        CHECK(result.error == GpuWaveNetSessionError::ProviderUnavailable);
        return;
    }
    REQUIRE(result);
    auto& session = *result.session;
    const std::array<float, 2> input{1.0f, 2.0f};
    std::array<float, 2> output{42.0f, 42.0f};
    REQUIRE(session.submit_block(input, 1));
    // The block retires successfully first; the loss comes before it is taken.
    std::size_t retired = 0;
    for (int attempt = 0; attempt < 2'000 && retired == 0; ++attempt) {
        retired = session.service(
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count()));
        if (retired == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(retired == 1);
    if (lost)
        detail::GpuWaveNetSessionTestAccess::mark_device_lost(session);
    REQUIRE(session.device_lost() == lost);
    const auto completion = session.receive(output);
    REQUIRE(completion);
    CHECK(completion->status ==
          (lost ? GpuWaveNetBlockStatus::ProviderFailed : GpuWaveNetBlockStatus::GpuDelivered));
    CHECK((output[0] == 42.0f && output[1] == 42.0f) == lost);
    CHECK(session.outstanding_blocks() == 0);
    REQUIRE(session.release());
}

TEST_CASE("WaveNet node keeps a non-finite provider block out of the callback",
          "[gpu_audio][wavenet][session][nonfinite]") {
    const auto [head, finite] = GENERATE(std::pair{1.0f, true}, std::pair{4.0f, false});
    CAPTURE(head);
    Fixture fixture;
    fixture.weights[7] = head;
    fixture.weights[8] = std::numeric_limits<float>::max();
    GpuWaveNetRealtimeNode::Config config;
    config.session = {.descriptor = fixture.descriptor(), .weights = fixture.weights, .slots = 2};
    config.session.descriptor.head_scale = std::numeric_limits<float>::max();
    config.channels = 1;
    config.lead_blocks = 1;
    config.capacity = 4;
    GpuWaveNetRealtimeNode node(config);
    if (!node.prepare())
        SKIP("authenticated provider unavailable; node output check skipped");
    auto path = detail::realtime_gpu_node_path(&node);
    REQUIRE(path.active());
    const std::array<float, 2> input{1.0f, 2.0f};
    std::array<float, 2> output{};
    const float* ip = input.data();
    float* op = output.data();
    pulp::audio::BufferView<const float> in(&ip, 1, 2);
    pulp::audio::BufferView<float> out(&op, 1, 2);
    int delivered = 0, nonfinite = 0;
    for (std::uint64_t sequence = 0; sequence < 400 && delivered < 4 && !node.fenced();
         ++sequence) {
        output = {};
        const auto status = path.process(path.context, in, out, 2, sequence, true, 0);
        const bool gpu = status == detail::kRealtimeGpuReady;
        delivered += gpu;
        nonfinite += !std::isfinite(output[0]) || !std::isfinite(output[1]);
        path.delivered(
            path.context, sequence,
            static_cast<std::uint8_t>(gpu ? detail::SharedIoDeliveryDisposition::GpuDelivered
                                      : status == detail::kRealtimeGpuPriming
                                          ? detail::SharedIoDeliveryDisposition::Priming
                                          : detail::SharedIoDeliveryDisposition::SilenceDelivered),
            0, 0);
        for (int pump = 0; pump < 4; ++pump) {
            (void)path.service(path.context, 0);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }
    CHECK(nonfinite == 0);
    CHECK(delivered == (finite ? 4 : 0));
    CHECK(node.recovery_reason() ==
          (finite ? GpuAudioRecoveryReason::None : GpuAudioRecoveryReason::ProviderFailure));
    REQUIRE(node.release());
}

TEST_CASE("NAM A1 accepts an unspecified or exact WaveNet receptive field on mono NAM only",
          "[gpu_audio][wavenet][session][a1-arithmetic][a1-portable]") {
    detail::StreamingModelSpec model{.architecture = "nam.wavenet",
                                     .runtime_hash = "nam",
                                     .input_channels = 1,
                                     .output_channels = 1,
                                     .sample_rate = 48'000,
                                     .receptive_field_samples = 0};
    // The WaveNet factory leaves this field unspecified. Serialized dilation
    // schedules still have to match in full before any arithmetic changes.
    REQUIRE(detail::is_nam_a1_manifest(model));
    model.receptive_field_samples = 4093;
    CHECK(detail::is_nam_a1_manifest(model));
    model.receptive_field_samples = 4092;
    CHECK_FALSE(detail::is_nam_a1_manifest(model));
    model.receptive_field_samples = 0;
    model.input_channels = 2;
    CHECK_FALSE(detail::is_nam_a1_manifest(model));
    model.input_channels = 1;
    model.output_channels = 2;
    CHECK_FALSE(detail::is_nam_a1_manifest(model));
    model.output_channels = 1;
    model.sample_rate = 44'100;
    CHECK_FALSE(detail::is_nam_a1_manifest(model));
    model.sample_rate = 48'000;
    model.runtime_hash = "other";
    CHECK_FALSE(detail::is_nam_a1_manifest(model));
    model.runtime_hash = "nam";
    model.architecture = "generic";
    CHECK_FALSE(detail::is_nam_a1_manifest(model));
}

TEST_CASE("NAM A1 arithmetic requires both standard histories and the exact serialized shape",
          "[gpu_audio][wavenet][session][a1-arithmetic][a1-portable]") {
    constexpr std::array<std::uint32_t, 10> standard{1, 2, 4, 8, 16, 32, 64, 128, 256, 512};
    std::array arrays{detail::WavenetLayerSpec{1, 1, 16, 3, 8, 0, 0, standard},
                      detail::WavenetLayerSpec{16, 1, 8, 3, 1, 0, 1, standard}};
    // Each array stores the input projection, ten K3 and 1x1 layers, and
    // the output projection. Only the last array adds bias and scale.
    std::vector<float> weights(16 + 10 * 1072 + 128 + 128 + 10 * 280 + 8 + 2);
    weights.back() = 0.5f;
    detail::WavenetProgramSpec program{.block_size = 128,
                                       .head_scale = weights.back(),
                                       .stream_instances = 1,
                                       .arrays = arrays,
                                       .weights = weights};
    CHECK_FALSE(detail::is_standard_nam_a1(program));
    program.nam_manifest = true;
    REQUIRE(detail::is_standard_nam_a1(program));
    SECTION("reject a changed dilation at every position in either array") {
        for (std::size_t array = 0; array < arrays.size(); ++array) {
            for (std::size_t index = 0; index < standard.size(); ++index) {
                auto altered = standard;
                ++altered[index];
                auto layers = arrays;
                layers[array].dilations = altered;
                auto changed = program;
                changed.arrays = layers;
                CAPTURE(array, index, standard[index], changed.arrays[array].dilations[index]);
                REQUIRE(changed.arrays[array].dilations[index] == standard[index] + 1);
                REQUIRE(detail::validate_wavenet_spec(changed).accepted());
                CHECK_FALSE(detail::is_standard_nam_a1(changed));
            }
        }
    }
    SECTION("reject reordered dilations with the same receptive field") {
        auto reordered = standard;
        std::swap(reordered[4], reordered[5]);
        arrays[0].dilations = reordered;
        program.arrays = arrays;
        REQUIRE(program.arrays[0].dilations[4] == 32);
        REQUIRE(program.arrays[0].dilations[5] == 16);
        REQUIRE(detail::validate_wavenet_spec(program).accepted());
        CHECK_FALSE(detail::is_standard_nam_a1(program));
    }
    SECTION("reject other shapes and malformed weights") {
        SECTION("multiple instances") {
            program.stream_instances = 2;
        }
        SECTION("missing array") {
            program.arrays = program.arrays.first(1);
        }
        SECTION("truncated schedule") {
            arrays[1].dilations = arrays[1].dilations.first(9);
        }
        SECTION("wrong input") {
            arrays[1].input_size = 8;
        }
        SECTION("wrong condition") {
            arrays[0].condition_size = 2;
        }
        SECTION("wrong channels") {
            arrays[0].channels = 8;
        }
        SECTION("wrong kernel") {
            arrays[1].kernel = 2;
        }
        SECTION("gated") {
            arrays[1].gated = 1;
        }
        SECTION("unexpected first bias") {
            arrays[0].head_bias = 1;
        }
        SECTION("absent final bias") {
            arrays[1].head_bias = 0;
        }
        SECTION("wrong projection") {
            arrays[0].head_size = 4;
        }
        SECTION("short blob") {
            program.weights = program.weights.subspan(1);
        }
        SECTION("scale mismatch") {
            program.head_scale = 1;
        }
        SECTION("nonfinite weight") {
            weights[1] = std::numeric_limits<float>::infinity();
        }
        SECTION("nonfinite bias") {
            weights[weights.size() - 2] = std::numeric_limits<float>::quiet_NaN();
        }
        CHECK_FALSE(detail::is_standard_nam_a1(program));
    }
}

namespace {
// The preceding float below one must also lose a unit bias in the generic
// head. At 2^24 its product is 16777215, for which adding one is still exact.
constexpr float kA1HeadCancellationWeight = 0x1p26f;
} // namespace

TEST_CASE("NAM A1 head fixture distinguishes both native saturation roundings",
          "[gpu_audio][wavenet][session][a1-arithmetic][a1-portable]") {
    const auto project = [](float activation, float weight, bool bias_last) {
        const auto first = std::fma(activation, weight, bias_last ? 0.f : 1.f);
        const auto sum = std::fma(activation, -weight, first);
        return bias_last ? sum + 1.f : sum;
    };
    const auto below_one = std::nextafter(1.f, 0.f);
    // Positive control for the ambiguity in a smaller cancellation pair.
    CHECK(project(below_one, 0x1p24f, false) == 1.f);
    for (float activation : {below_one, 1.f}) {
        CAPTURE(activation);
        CHECK(project(activation, kA1HeadCancellationWeight, false) == 0.f);
        CHECK(project(activation, kA1HeadCancellationWeight, true) == 1.f);
    }
}

TEST_CASE("NAM WaveNet preserves A1 bias after cancellation",
          "[gpu_audio][wavenet][session][a1-arithmetic]") {
    // (1 + 2^24) - 2^24 rounds away the unit bias in float. Isolate the
    // three reductions so a correct head cannot hide a wrong layer.
    enum class Stage { Conv, Residual, Head, Activation };
    auto stage = Stage::Head;
    std::array<std::uint32_t, 10> first{1, 2, 4, 8, 16, 32, 64, 128, 256, 512};
    auto second = first;
    std::array layers{GpuWaveNetLayerDescriptor{.input_size = 1,
                                                .condition_size = 1,
                                                .channels = 16,
                                                .kernel = 3,
                                                .head_size = 8,
                                                .tanh_activation = true,
                                                .dilations = first},
                      GpuWaveNetLayerDescriptor{.input_size = 16,
                                                .condition_size = 1,
                                                .channels = 8,
                                                .kernel = 3,
                                                .head_size = 1,
                                                .head_bias = true,
                                                .tanh_activation = true,
                                                .dilations = second}};
    constexpr unsigned frames = 257; // partial final workgroup, then ring wrap
    detail::StreamingModelSpec spec{.model_id = "a1-test",
                                    .architecture = "nam.wavenet",
                                    .model_version = "0.5",
                                    .weights_hash = "test",
                                    .runtime_hash = "nam",
                                    .input_channels = 1,
                                    .output_channels = 1,
                                    .sample_rate = 48'000,
                                    .block_size = frames};
    bool specialized = true;
    SECTION("convolution") {
        stage = Stage::Conv;
    }
    SECTION("residual") {
        stage = Stage::Residual;
    }
    SECTION("final head") {}
    SECTION("saturation") {
        stage = Stage::Activation;
    }
    SECTION("same shape, non-NAM architecture") {
        spec.architecture = "generic";
        specialized = false;
    }
    SECTION("same shape, non-NAM runtime") {
        spec.runtime_hash = "generic";
        specialized = false;
    }
    SECTION("nonstandard model rate") {
        spec.sample_rate = 44'100;
        specialized = false;
    }
    SECTION("different first history") {
        first.back() = 511;
        specialized = false;
    }
    SECTION("different second history") {
        second.back() = 511;
        specialized = false;
    }
    CAPTURE(static_cast<int>(stage), specialized, spec.architecture, spec.runtime_hash,
            spec.sample_rate, first.back(), second.back());
    constexpr auto conv = 16u;
    constexpr auto bias = conv + 16 * 16 * 3;
    constexpr auto residual = bias + 2 * 16;
    constexpr auto first_head = conv + 10 * (16 * 16 * 4 + 3 * 16);
    constexpr auto rechannel = first_head + 8 * 16;
    constexpr auto second_conv = rechannel + 16 * 8;
    constexpr auto second_bias = second_conv + 8 * 8 * 3;
    constexpr auto head = second_conv + 10 * (8 * 8 * 4 + 3 * 8);
    constexpr float large = 0x1p24f;
    std::vector<float> w(head + 10, 0.0f);
    w.back() = 1;
    w[head] = 1;
    if (stage == Stage::Conv) {
        w[0] = w[bias] = w[first_head] = 1;
        w[conv] = large;
        w[conv + 1] = -large;
    } else if (stage == Stage::Residual) {
        w[bias] = w[bias + 1] = 15;
        w[residual] = large;
        w[residual + 1] = -large;
        w[residual + 16 * 16] = w[rechannel] = w[second_conv] = 1;
    } else if (stage == Stage::Head) {
        w[second_bias] = w[second_bias + 1] = 15;
        w[head] = kA1HeadCancellationWeight;
        w[head + 1] = -kA1HeadCancellationWeight;
        w[head + 8] = 1;
    } else {
        w[second_bias + 8] = 1; // condition to activation
        w[head] = 32;           // amplify the final ULP before native saturation
    }
    GpuWaveNetSession::Config config{.descriptor = {.block_size = frames,
                                                    .sample_rate = spec.sample_rate,
                                                    .stream_instances = 1,
                                                    .layers = layers,
                                                    .weight_count = w.size()},
                                     .weights = w};
    auto control = GpuWaveNetSession::create(config);
    if (control.error == GpuWaveNetSessionError::ProviderUnavailable)
        SKIP("physical WaveNet provider unavailable");
    REQUIRE(control);
    if (stage == Stage::Head) {
        // The same descriptor alone carries no NAM semantics.
        std::array<float, frames> zero{}, direct{};
        direct.fill(1);
        REQUIRE(control.session->submit_block(zero, 1));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        std::optional<GpuWaveNetBlockResult> received;
        while (!received && std::chrono::steady_clock::now() < deadline) {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
            control.session->service_until(static_cast<std::uint64_t>(ns) + 1'000'000);
            received = control.session->receive(direct);
        }
        REQUIRE(received);
        REQUIRE(received->status == GpuWaveNetBlockStatus::GpuDelivered);
        CHECK(std::all_of(direct.begin(), direct.end(), [](float x) { return x == 0; }));
    }
    REQUIRE(control.session->release());
    detail::WaveNetStreamingBackend backend({.session = config});
    REQUIRE(backend.prepare(
        {.spec = &spec, .artifact_id = "a1", .artifact_hash = "test", .max_frames = frames}));
    REQUIRE(backend.production_provider());
    REQUIRE(backend.provider_identity().authenticated);
    REQUIRE(backend.begin_epoch(1, detail::StreamingResetReason::TransportRestart));
    std::array<float, frames> input{}, output{};
    input.fill(1);
    if (stage == Stage::Activation) {
        unsigned i = 0;
        for (const float edge : {8.0f, 8.037959099f, 8.206194878f, 8.461607933f, 9.010913849f})
            for (const float x : {std::nextafter(edge, 0.f), edge, std::nextafter(edge, 10.f)}) {
                input[i++] = x;
                input[i++] = -x;
            }
    }
    for (std::uint64_t sequence = 1; sequence <= 2; ++sequence) {
        const detail::StreamingBlock block{.stamp = {1, sequence},
                                           .input = input,
                                           .output = output,
                                           .input_channels = 1,
                                           .output_channels = 1,
                                           .frames = frames,
                                           .input_channel_stride = frames,
                                           .output_channel_stride = frames};
        REQUIRE(backend.enqueue(block) == detail::StreamingAdmission::Accepted);
        const auto now = [] {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        };
        detail::StreamingTerminal terminal;
        const auto end = now() + 2'000'000'000;
        while (!backend.receive(terminal) && now() < end)
            backend.service_until(std::min<std::uint64_t>(end, now() + 1'000'000));
        REQUIRE(terminal.stamp == block.stamp);
        REQUIRE(terminal.disposition == detail::StreamingBackendTerminalDisposition::Completed);
        double worst = 0;
        for (unsigned i = 0; i < frames; ++i) {
            auto expected = std::tanh(1.f);
            if (stage == Stage::Head)
                expected = specialized ? 1.f : 0.f;
            else if (stage == Stage::Activation)
                expected = 32.f * std::tanh(input[i]);
            else if (sequence == 1 && i < 2)
                expected = stage == Stage::Residual ? 0.f : (i == 0 ? expected : -1.f);
            REQUIRE(std::isfinite(output[i]));
            worst = std::max(worst, std::abs(static_cast<double>(output[i]) - expected));
        }
        CAPTURE(sequence, worst);
        CHECK(worst <= 1.e-6);
    }
    REQUIRE(backend.release());
}

TEST_CASE("WaveNet completion policy is explicit non-realtime configuration",
          "[gpu_audio][wavenet][completion]") {
    Fixture fixture;
    const auto result =
        GpuWaveNetSession::create({.descriptor = fixture.descriptor(),
                                   .weights = fixture.weights,
                                   .slots = 2,
                                   .completion_policy = GpuWaveNetCompletionPolicy::TimedWaitAny,
                                   .completion_wait_ns = 500'000});
    if (!result.session) {
        CHECK(result.error == GpuWaveNetSessionError::ProviderUnavailable);
        return;
    }
    CHECK(result.session->prepared());
    CHECK(result.session->completion_policy() == GpuWaveNetCompletionPolicy::TimedWaitAny);
    CHECK(result.session->completion_policy_supported());
    const std::array<float, 2> input{1.0f, 2.0f};
    std::array<float, 2> output{0.0f, 0.0f};
    REQUIRE(result.session->submit_block(input, 1));
    // This test verifies that the explicit non-realtime policy is accepted and
    // serviced. It is not a realtime deadline test. Merge-group runners can be
    // occupied by unrelated jobs, so give the asynchronous Dawn callback a
    // bounded but deliberately generous observation window.
    const auto wait_for_completion = [&](std::uint64_t sequence) {
        const auto deadline =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count()) +
            250'000'000;
        std::optional<GpuWaveNetBlockResult> completion;
        for (int attempt = 0; attempt < 500 && !completion; ++attempt) {
            result.session->service_until(deadline);
            completion = result.session->receive(output);
        }
        CHECK(completion.has_value());
        if (completion)
            CHECK(completion->sequence == sequence);
    };
    wait_for_completion(1);
    REQUIRE(result.session->submit_block(input, 2));
    wait_for_completion(2);
    CHECK(result.session->release());
}

TEST_CASE("public WaveNet session accepts a reusable slot-depth matrix",
          "[gpu_audio][wavenet][session][slots]") {
    Fixture fixture;
    const std::array<std::uint32_t, 3> slot_depths{2, 4, 8};
    const std::array<float, 2> input{1.0f, 2.0f};

    for (const auto slots : slot_depths) {
        const auto result = GpuWaveNetSession::create(
            {.descriptor = fixture.descriptor(), .weights = fixture.weights, .slots = slots});
        if (!result.session) {
            CHECK(result.error == GpuWaveNetSessionError::ProviderUnavailable);
            return;
        }
        REQUIRE(result);
        auto& session = *result.session;
        CHECK(session.completion_policy() == GpuWaveNetCompletionPolicy::ProcessEvents);
        CHECK(session.completion_policy_supported());

        for (std::uint64_t sequence = 1; sequence <= slots; ++sequence)
            REQUIRE(session.submit_block(input, sequence));

        std::array<bool, 8> seen{};
        std::array<float, 2> output{};
        std::size_t received = 0;
        for (int attempt = 0; attempt < 500 && received < slots; ++attempt) {
            session.service(
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now().time_since_epoch())
                                               .count()));
            if (const auto completion = session.receive(output)) {
                REQUIRE(completion->status == GpuWaveNetBlockStatus::GpuDelivered);
                REQUIRE(completion->sequence >= 1);
                REQUIRE(completion->sequence <= slots);
                const auto index = static_cast<std::size_t>(completion->sequence - 1);
                CHECK_FALSE(seen[index]);
                seen[index] = true;
                ++received;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        REQUIRE(received == slots);
        for (std::size_t index = 0; index < slots; ++index)
            CHECK(seen[index]);
        REQUIRE(session.release());
    }
}

#if defined(PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
#ifndef PULP_GPU_AUDIO_NAM_FIXTURE
#define PULP_GPU_AUDIO_NAM_FIXTURE "test/fixtures/neural/example.nam"
#endif

// Hidden (`[.named-causal]`): an owner-run hardware campaign, not a CI case.
// Hiding it keeps the exact-provider proof build from adding a case to the
// gate's discovered selection; run it with "[named-causal]".
TEST_CASE("named WaveNet fixture remains causal across transport slot reuse",
          "[gpu_audio][wavenet][session][.named-causal]") {
    if (std::getenv("PULP_RUN_NAMED_CAUSAL_CAMPAIGN") == nullptr)
        SKIP("manual authenticated 100000-block campaign is disabled by default");
    pulp::gpu_audio::detail::NamTcnArtifact oracle;
    std::string oracle_error;
    REQUIRE(oracle.load(PULP_GPU_AUDIO_NAM_FIXTURE, &oracle_error));
    std::vector<GpuWaveNetLayerDescriptor> layers;
    std::vector<std::vector<std::uint32_t>> dilations;
    std::vector<float> weights;
    GpuWaveNetDescriptor descriptor;
    REQUIRE(oracle.make_gpu_wavenet_descriptor(64, descriptor, layers, dilations, weights));
    REQUIRE(descriptor.sample_rate == 48000);
    const auto input_for = [](std::uint64_t sequence) {
        std::array<float, 64> input{};
        for (std::size_t frame = 0; frame < input.size(); ++frame)
            input[frame] = 0.17f * std::sin(0.013f * static_cast<float>(sequence * 64 + frame)) +
                           0.07f * std::cos(0.031f * static_cast<float>(sequence * 64 + frame));
        return input;
    };
    const auto run = [&](std::uint32_t slots, std::uint32_t batch_size) {
        const auto result = GpuWaveNetSession::create(
            {.descriptor = descriptor, .weights = weights, .slots = slots});
        if (!result.session) {
            SKIP("authenticated provider unavailable; named causal regression skipped (error="
                 << static_cast<int>(result.error) << ")");
            return std::vector<std::array<float, 64>>{};
        }
        auto& session = *result.session;
        constexpr std::uint64_t kBlocks = 100000;
        std::vector<std::array<float, 64>> outputs(kBlocks);
        for (std::uint64_t base = 1; base <= kBlocks; base += batch_size) {
            const auto count = std::min<std::uint32_t>(
                batch_size, static_cast<std::uint32_t>(kBlocks + 1u - base));
            for (std::uint32_t offset = 0; offset < count; ++offset) {
                const auto input = input_for(base + offset);
                REQUIRE(session.submit_block(input, base + offset));
            }
            std::uint32_t retired = 0;
            for (int attempt = 0; attempt < 2000 && retired < count; ++attempt) {
                session.service(static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count()));
                std::array<float, 64> output{};
                if (const auto completion = session.receive(output)) {
                    REQUIRE(completion->status == GpuWaveNetBlockStatus::GpuDelivered);
                    REQUIRE(completion->sequence >= base);
                    REQUIRE(completion->sequence < base + count);
                    outputs[completion->sequence - 1] = output;
                    ++retired;
                } else
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            REQUIRE(retired == count);
        }
        REQUIRE(session.release());
        return outputs;
    };
    std::vector<std::array<float, 64>> expected(100000);
    for (std::uint64_t sequence = 1; sequence <= expected.size(); ++sequence) {
        const auto input = input_for(sequence);
        oracle.process(input.data(), expected[sequence - 1].data(), input.size());
    }
    const auto reference = run(2, 1);
    if (reference.empty()) {
        SKIP("authenticated provider unavailable; named causal regression skipped");
        return;
    }
    const auto batched = run(4, 4);
    REQUIRE_FALSE(batched.empty());
    double max_residual = 0.0;
    for (std::size_t block = 0; block < reference.size(); ++block)
        for (std::size_t frame = 0; frame < reference[block].size(); ++frame) {
            max_residual =
                std::max(max_residual, std::abs(static_cast<double>(reference[block][frame]) -
                                                expected[block][frame]));
            max_residual =
                std::max(max_residual, std::abs(static_cast<double>(batched[block][frame]) -
                                                expected[block][frame]));
            CHECK(reference[block][frame] == Catch::Approx(expected[block][frame]).margin(2.0e-5));
            CHECK(batched[block][frame] == Catch::Approx(expected[block][frame]).margin(2.0e-5));
        }
    std::cout
        << "{\"schema\":\"pulp.gpu-audio.wavenet.named-causal.v1\",\"status\":\"passed\",\"fixture_"
           "sha256\":\"66bda2b379289eff079c0755588bc9a92760654d9cc9af1b97cf30d0e92b167d\","
           "\"blocks\":100000,\"reference_slots\":2,\"batched_slots\":4,\"max_cpu_residual\":"
        << max_residual << "}\n";
}

#endif

TEST_CASE("provider pool keeps a WaveNet provider warm across release and prepare",
          "[gpu_audio][wavenet][session][pool]") {
    Fixture fixture;
    GpuAudioProviderPool pool;
    const auto config = [&] {
        GpuWaveNetRealtimeNode::Config c;
        c.session = {.descriptor = fixture.descriptor(), .weights = fixture.weights, .slots = 2};
        c.channels = 1;
        c.lead_blocks = 1;
        c.capacity = 4;
        c.provider_pool = &pool;
        return c;
    }();
    const auto now = [] { return std::chrono::steady_clock::now(); };
    GpuWaveNetRealtimeNode node(config);
    auto started = now();
    if (!node.prepare())
        SKIP("authenticated provider unavailable; provider pool timing skipped");
    std::vector<double> cold{std::chrono::duration<double, std::micro>(now() - started).count()};
    std::vector<double> warm, park;
    for (int round = 0; round < 5; ++round) {
        started = now();
        REQUIRE(node.release()); // parks the provider in the pool
        park.push_back(std::chrono::duration<double, std::micro>(now() - started).count());
        CHECK(pool.stats().warm_entries == 1);
        started = now();
        REQUIRE(node.prepare()); // borrows it back
        warm.push_back(std::chrono::duration<double, std::micro>(now() - started).count());
        // A fresh node with no pool pays full creation every time.
        auto cold_config = config;
        cold_config.provider_pool = nullptr;
        GpuWaveNetRealtimeNode cold_node(cold_config);
        started = now();
        REQUIRE(cold_node.prepare());
        cold.push_back(std::chrono::duration<double, std::micro>(now() - started).count());
        REQUIRE(cold_node.release());
    }
    const auto stats = pool.stats();
    CHECK(stats.hits == 5);
    CHECK(stats.returned == 5);

    // A warm provider carries the previous stream's history; the node refills
    // it before delivering, so delivered blocks match the model. Run a stream,
    // park the provider with that history, borrow it back and run again.
    const auto deliver = [&](float offset) {
        auto path = detail::realtime_gpu_node_path(&node);
        REQUIRE(path.active());
        std::array<float, 2> input{}, output{};
        const float* ip = input.data();
        float* op = output.data();
        pulp::audio::BufferView<const float> in(&ip, 1, 2);
        pulp::audio::BufferView<float> out(&op, 1, 2);
        std::uint64_t sequence = path.next_sequence(path.context);
        const auto first = sequence;
        int delivered = 0;
        for (int block = 0; block < 400 && delivered < 8; ++block, ++sequence) {
            const float base = offset + static_cast<float>(sequence - first);
            input = {base, base + 0.25f};
            const auto status = path.process(path.context, in, out, 2, sequence, true, 0);
            path.delivered(path.context, sequence,
                           static_cast<std::uint8_t>(
                               status == detail::kRealtimeGpuReady
                                   ? detail::SharedIoDeliveryDisposition::GpuDelivered
                               : status == detail::kRealtimeGpuPriming
                                   ? detail::SharedIoDeliveryDisposition::Priming
                                   : detail::SharedIoDeliveryDisposition::SilenceDelivered),
                           0, 0);
            if (status == detail::kRealtimeGpuReady) {
                ++delivered;
                const float due = base - 1.0f;
                CHECK(output[0] == Catch::Approx(std::tanh(0.5f * (due - 0.75f))).margin(2.0e-5));
                CHECK(output[1] == Catch::Approx(std::tanh(0.5f * due)).margin(2.0e-5));
            }
            for (int pump = 0; pump < 4; ++pump) {
                (void)path.service(path.context, 0);
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        CHECK(delivered == 8);
        CHECK(validate_gpu_audio_status(node.status_snapshot()).accepted());
    };
    deliver(0.0f);
    REQUIRE(node.release());
    REQUIRE(node.prepare());
    // A different signal level, so stale history would show in the output.
    deliver(-3.0f);
    REQUIRE(node.release());

    std::sort(cold.begin(), cold.end());
    std::sort(warm.begin(), warm.end());
    std::sort(park.begin(), park.end());
    const auto cold_median = cold[cold.size() / 2];
    const auto warm_median = warm[warm.size() / 2];
    const auto park_median = park[park.size() / 2];
    std::cout << "{\"schema\":\"pulp.gpu-audio.provider-pool.v1\",\"cold_prepare_us_median\":"
              << cold_median << ",\"warm_prepare_us_median\":" << warm_median
              << ",\"park_release_us_median\":" << park_median
              << ",\"cold_samples\":" << cold.size() << ",\"warm_samples\":" << warm.size()
              << "}\n";
    CHECK(warm_median < cold_median);

    // Expiry destroys warm providers.
    GpuAudioProviderPool short_lived({.keep_warm_ns = 0});
    auto short_config = config;
    short_config.provider_pool = &short_lived;
    GpuWaveNetRealtimeNode short_node(short_config);
    REQUIRE(short_node.prepare());
    REQUIRE(short_node.release());
    CHECK(short_lived.stats().warm_entries == 1);
    short_lived.evict_expired();
    CHECK(short_lived.stats().warm_entries == 0);
    CHECK(short_lived.stats().evictions == 1);
}

namespace {
// A channel whose provider never drains, as a quarantined re-acquire leaves.
class StuckChannel final : public detail::WaveNetRealtimeChannel {
  public:
    explicit StuckChannel(const bool& drained) : drained_(drained) {}
    bool submit(std::span<const float>, const detail::SharedIoSubmissionTicket&) noexcept override {
        return false;
    }
    void service(std::uint64_t) noexcept override {}
    void service_until(std::uint64_t, std::uint64_t) noexcept override {}
    std::optional<detail::WaveNetChannelCompletion> receive(std::span<float>) noexcept override {
        return std::nullopt;
    }
    bool release() noexcept override {
        return drained_;
    }

  private:
    const bool& drained_;
};
GpuWaveNetRealtimeNode::Config pooled_node_config(const Fixture& fixture,
                                                  GpuAudioProviderPool& pool) {
    GpuWaveNetRealtimeNode::Config config;
    config.session = {.descriptor = fixture.descriptor(), .weights = fixture.weights, .slots = 2};
    config.channels = 1;
    config.lead_blocks = 1;
    config.capacity = 4;
    config.provider_pool = &pool;
    return config;
}
} // namespace

TEST_CASE("WaveNet release keeps a parked session out of a channel that stays owned",
          "[gpu_audio][wavenet][session][pool]") {
    Fixture fixture;
    GpuAudioProviderPool pool;
    bool drained = false; // declared before the node, which releases it on destruction
    GpuWaveNetRealtimeNode node(pooled_node_config(fixture, pool));
    if (!node.prepare())
        SKIP("authenticated provider unavailable; provider pool release skipped");
    detail::WaveNetRealtimeTestAccess::quarantine_for_testing(
        node, std::make_unique<StuckChannel>(drained));
    // The live session parks; the quarantined channel keeps the node owned.
    CHECK_FALSE(node.release());
    CHECK(pool.stats().warm_entries == 1);
    // Releasing again must not touch the parked session.
    CHECK_FALSE(node.release());
    drained = true;
    CHECK(node.release());
}
