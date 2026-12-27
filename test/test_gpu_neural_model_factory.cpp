// Exercise the public factory with a consumer-owned kernel, node and transport.
// The A2 cases also use the private backend and its uncalibrated test entry.

#include "detail/a2_cpu_reference.hpp"
#include "detail/a2_streaming_backend.hpp"
#include "detail/gpu_neural_model.hpp"
#include "detail/gpu_neural_realtime_test_access.hpp"
#include "support/a2_parity_fixture.hpp"
#include "support/thread_progress.hpp"
#include "support/uncalibrated_a2_backend.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <pulp/gpu_audio/gpu_audio_transport.hpp>
#include <pulp/gpu_audio/gpu_neural_model.hpp>
#include <pulp/gpu_audio/gpu_neural_realtime_node.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

using namespace pulp;
using namespace pulp::gpu_audio;

namespace {

constexpr std::uint32_t kChannels = 2;
constexpr std::uint32_t kBlock = 64;
constexpr std::uint32_t kLead = 2;
constexpr std::string_view kSha =
    "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef";

/// A consumer's stateful model: a one-pole low-pass per channel.
struct OnePole {
    float coefficient = 0.9f;
    float memory = 0.0f;
    float step(float x) noexcept {
        memory = coefficient * memory + (1.0f - coefficient) * x;
        return memory;
    }
    static GpuNeuralCpuKernel kernel(OnePole& self) {
        return {&self,
                [](void* state) noexcept {
                    static_cast<OnePole*>(state)->memory = 0.0f;
                    return true;
                },
                [](void* state, const float* in, float* out, std::uint32_t frames) noexcept {
                    auto& pole = *static_cast<OnePole*>(state);
                    for (std::uint32_t i = 0; i < frames; ++i)
                        out[i] = pole.step(in[i]);
                },
                [](void* state) noexcept { static_cast<OnePole*>(state)->memory = 0.0f; }};
    }
};

struct A2Shadow {
    detail::A2CpuReference reference;

    explicit A2Shadow(const detail::A2ProgramSpec& spec) : reference(spec) {}

    static GpuNeuralCpuKernel kernel(A2Shadow& self) {
        return {&self,
                [](void* state) noexcept {
                    auto& shadow = *static_cast<A2Shadow*>(state);
                    shadow.reference.reset();
                    return shadow.reference.valid();
                },
                [](void* state, const float* input, float* output, std::uint32_t frames) noexcept {
                    auto& shadow = *static_cast<A2Shadow*>(state);
                    if (frames != shadow.reference_block_size()) {
                        std::fill_n(output, frames, 0.0f);
                        return;
                    }
                    (void)shadow.reference.process({input, frames}, {output, frames});
                },
                [](void* state) noexcept { static_cast<A2Shadow*>(state)->reference.reset(); }};
    }

    std::uint32_t reference_block_size() const noexcept {
        // The public kernel receives the same block size that constructed the
        // fixture. This accessor keeps the callback independent of globals.
        return block_size_;
    }

    std::uint32_t block_size_ = 64;
};

float stimulus(std::uint32_t ch, std::uint64_t frame) {
    return 0.5f * std::sin(0.01f * static_cast<float>(frame) * static_cast<float>(ch + 1));
}

bool physical_a2_required() {
    const auto* required = std::getenv("PULP_GPU_A2_REQUIRE_PHYSICAL");
    if (required == nullptr)
        required = std::getenv("PULP_REQUIRE_GPU_A2");
    return required != nullptr && required[0] != '\0' && required[0] != '0';
}

GpuNeuralModelRequest request_for(NeuralFamily family,
                                  std::span<const GpuNeuralCpuKernel> kernels) {
    GpuNeuralModelRequest request;
    request.family = family;
    request.manifest = {.model_id = "consumer.model",
                        .architecture = family == NeuralFamily::Tcn ? "tcn.causal" : "consumer",
                        .model_version = "1",
                        .artifact_id = "consumer.weights",
                        .artifact_sha256 = kSha,
                        .license = "MIT",
                        .runtime = "consumer.runtime.v1",
                        .artifact_size_bytes = 1024,
                        .sample_rate_hz = 48000,
                        .redistributable = true};
    request.shape = {
        .tcn_kernel_size = 3, .tcn_dilation = 2, .recurrent_hidden_size = 8, .ssm_state_size = 16};
    request.block_size = kBlock;
    request.channel_kernels = kernels;
    return request;
}

} // namespace

TEST_CASE("a consumer builds and runs a neural model through the public factory",
          "[gpu_audio][neural][factory][public]") {
    const auto family = GENERATE(NeuralFamily::Tcn, NeuralFamily::Ssm, NeuralFamily::Lstm,
                                 NeuralFamily::Gru, NeuralFamily::WaveNet, NeuralFamily::Custom);
    CAPTURE(static_cast<int>(family));
    std::array<OnePole, kChannels> poles;
    std::array<GpuNeuralCpuKernel, kChannels> kernels{OnePole::kernel(poles[0]),
                                                      OnePole::kernel(poles[1])};
    auto result = make_gpu_neural_model(request_for(family, kernels));
    REQUIRE(result);
    GpuNeuralRealtimeNode node({.family = family,
                                .model = result.model,
                                .channels = kChannels,
                                .lead_blocks = kLead,
                                .capacity = kLead + 3});
    REQUIRE(node.prepare());
    GpuAudioTransport transport;
    REQUIRE(transport.prepare(&node, {}));

    // The node's output is the consumer's model, delayed by the lead.
    std::array<OnePole, kChannels> reference;
    std::array<std::vector<float>, kChannels> expected;
    float worst = 0.0f;
    std::uint64_t frame = 0;
    for (int b = 0; b < 32; ++b) {
        std::array<std::vector<float>, kChannels> in, out;
        std::array<const float*, kChannels> in_ptrs{};
        std::array<float*, kChannels> out_ptrs{};
        for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
            in[ch].resize(kBlock);
            out[ch].assign(kBlock, 0.0f);
            for (std::uint32_t i = 0; i < kBlock; ++i) {
                in[ch][i] = stimulus(ch, frame + i);
                expected[ch].push_back(reference[ch].step(in[ch][i]));
            }
            in_ptrs[ch] = in[ch].data();
            out_ptrs[ch] = out[ch].data();
        }
        audio::BufferView<const float> input(in_ptrs.data(), kChannels, kBlock);
        audio::BufferView<float> output(out_ptrs.data(), kChannels, kBlock);
        transport.process(input, output, kBlock);
        transport.pump();
        for (std::uint32_t ch = 0; ch < kChannels; ++ch)
            for (std::uint32_t i = 0; i < kBlock; ++i) {
                const auto at = frame + i;
                const float want = at < kLead * kBlock ? 0.0f : expected[ch][at - kLead * kBlock];
                worst = std::max(worst, std::abs(out[ch][i] - want));
            }
        frame += kBlock;
    }
    CHECK(worst == 0.0f);
    const auto status = transport.status_snapshot();
    CHECK(validate_gpu_audio_status(status).accepted());
    CHECK(validate_gpu_audio_status(node.status_snapshot()).accepted());
    CHECK(status.provider == GpuAudioProvider::Cpu);
    CHECK(status.provider_state == GpuAudioProviderState::Ready);
}

TEST_CASE("the public factory reports why it refused a model",
          "[gpu_audio][neural][factory][public]") {
    std::array<OnePole, kChannels> poles;
    std::array<GpuNeuralCpuKernel, kChannels> kernels{OnePole::kernel(poles[0]),
                                                      OnePole::kernel(poles[1])};
    GpuWaveNetLayerDescriptor layer{.input_size = 1,
                                    .condition_size = 1,
                                    .channels = 1,
                                    .kernel = 2,
                                    .head_size = 1,
                                    .dilation = 1,
                                    .tanh_activation = true};
    std::array<float, 9> weights{};
    const GpuWaveNetSession::Config session{.descriptor = {.block_size = kBlock,
                                                           .sample_rate = 48000,
                                                           .stream_instances = 1,
                                                           .layers = {&layer, 1},
                                                           .weight_count = weights.size()},
                                            .weights = weights};
    const auto mode = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
    CAPTURE(mode);
    auto request = request_for(NeuralFamily::Lstm, kernels);
    auto expected = GpuNeuralModelError::None;
    std::array<GpuNeuralCpuKernel, kChannels> broken = kernels;
    switch (mode) {
    case 0: // positive control
        break;
    case 1:
        request.manifest.artifact_sha256 = "not-a-hash";
        expected = GpuNeuralModelError::InvalidManifest;
        break;
    case 2:
        request.manifest.redistributable = false; // shipped, so refused
        expected = GpuNeuralModelError::InvalidManifest;
        break;
    case 3:
        request.shape.recurrent_hidden_size = 0;
        expected = GpuNeuralModelError::ShapeMismatch;
        break;
    case 4:
        broken[1].process = nullptr;
        request.channel_kernels = broken;
        expected = GpuNeuralModelError::MissingKernels;
        break;
    case 5:
        request.wavenet_gpu = &session; // LSTM has no GPU kernel
        expected = GpuNeuralModelError::UnsupportedBackend;
        break;
    case 6:
        request.family = NeuralFamily::Unknown;
        expected = GpuNeuralModelError::UnsupportedFamily;
        break;
    case 7:
        request.block_size = 0;
        expected = GpuNeuralModelError::InvalidBlockSize;
        break;
    }
    const auto result = make_gpu_neural_model(request);
    CHECK(result.error == expected);
    CHECK(static_cast<bool>(result) == (mode == 0));
}

TEST_CASE("a WaveNet model with a GPU session reports its real path",
          "[gpu_audio][neural][factory][public]") {
    std::array<OnePole, kChannels> poles;
    std::array<GpuNeuralCpuKernel, kChannels> kernels{OnePole::kernel(poles[0]),
                                                      OnePole::kernel(poles[1])};
    GpuWaveNetLayerDescriptor layer{.input_size = 1,
                                    .condition_size = 1,
                                    .channels = 1,
                                    .kernel = 2,
                                    .head_size = 1,
                                    .dilation = 1,
                                    .tanh_activation = true};
    std::array<float, 9> weights{};
    // The serialized blob ends with the head scale, which the provider checks
    // against the descriptor's (1.0). An all-zero blob is refused on every
    // host, which would leave the probe below proving nothing.
    weights.back() = 1.0f;
    const GpuWaveNetSession::Config session{.descriptor = {.block_size = kBlock,
                                                           .sample_rate = 48000,
                                                           .stream_instances = 1,
                                                           .layers = {&layer, 1},
                                                           .weight_count = weights.size()},
                                            .weights = weights};
    INFO("descriptor error " << static_cast<int>(
             validate_gpu_wavenet_descriptor(session.descriptor).error));
    REQUIRE(validate_gpu_wavenet_descriptor(session.descriptor).accepted());
    // The descriptor check counts weights but does not read them, and a
    // build without a provider refuses create() before it would; so check
    // the blob's trailing head scale here, on every host.
    REQUIRE(session.weights.size() == session.descriptor.weight_count);
    REQUIRE(session.weights.back() == session.descriptor.head_scale);
    auto request = request_for(NeuralFamily::WaveNet, kernels);
    request.wavenet_gpu = &session;
    auto result = make_gpu_neural_model(request);
    REQUIRE(result);
    GpuNeuralRealtimeNode node({.family = NeuralFamily::WaveNet,
                                .model = result.model,
                                .channels = kChannels,
                                .lead_blocks = kLead,
                                .capacity = kLead + 3});
    REQUIRE(node.prepare());
    const auto status = node.status_snapshot();
    CHECK(validate_gpu_audio_status(status).accepted());
    CHECK(status.requested_engine == GpuAudioEngine::Gpu);
    if (node.gpu_kernel_available()) {
        // An authenticated provider on this host: the GPU path is live.
        CHECK(status.provider == GpuAudioProvider::Dawn);
        CHECK(status.provider_state == GpuAudioProviderState::Ready);
    } else {
        // Degraded is right only on a host that cannot create the session. If
        // the session creates here, the factory's GPU path is broken and this
        // branch must not pass on its own.
        const auto probe = GpuWaveNetSession::create(session);
        CHECK_FALSE(static_cast<bool>(probe));
        // ...and it must fail for want of a provider, not because this test's
        // session is malformed, or the probe would prove nothing.
        INFO("GpuWaveNetSession::create error " << static_cast<int>(probe.error));
        CHECK((probe.error == GpuWaveNetSessionError::ProviderUnavailable ||
               probe.error == GpuWaveNetSessionError::ProgramUnavailable ||
               probe.error == GpuWaveNetSessionError::PreparationFailed));
        // No provider here: the CPU model plays, reported Degraded with why.
        CHECK(status.provider == GpuAudioProvider::Cpu);
        CHECK(status.provider_state == GpuAudioProviderState::Degraded);
        CHECK(status.recovery_reason == GpuAudioRecoveryReason::ProviderFailure);
    }
}

TEST_CASE("a positional model request from before A2 keeps its meaning",
          "[gpu_audio][neural][factory][public]") {
    // The request is a public aggregate, so new members belong at its end.
    std::array<OnePole, 1> poles;
    std::array<GpuNeuralCpuKernel, 1> kernels{OnePole::kernel(poles[0])};
    const GpuWaveNetSession::Config session{};
    const auto base = request_for(NeuralFamily::WaveNet, kernels);
    const GpuNeuralModelRequest request{
        NeuralFamily::WaveNet, base.manifest, base.shape, kBlock, kernels, &session, 2};
    CHECK(request.wavenet_gpu == &session);
    CHECK(request.gpu_max_inflight == 2);
    CHECK(request.a2_gpu == nullptr);
}

TEST_CASE("an A2 model runs on the CPU unless a test allows uncalibrated GPU work",
          "[gpu_audio][neural][factory][a2]") {
    const bool uncalibrated = GENERATE(false, true);
    CAPTURE(uncalibrated);
    OnePole pole;
    const auto kernel = OnePole::kernel(pole);
    const auto weights_count = gpu_a2_weight_count(GpuA2Kind::Lite);
    std::vector<float> weights(weights_count);
    for (std::size_t i = 0; i < weights.size(); ++i)
        weights[i] = 0.0025f * static_cast<float>((i % 19) + 1);
    const GpuA2Session::Config a2{.kind = GpuA2Kind::Lite,
                                  .sample_rate = 48000,
                                  .block_size = kBlock,
                                  .weights = weights,
                                  .slots = 2};
    auto request = request_for(NeuralFamily::Custom, std::span(&kernel, 1));
    request.a2_gpu = &a2;
    auto result = uncalibrated ? pulp::test::make_uncalibrated_a2_model(request)
                               : make_gpu_neural_model(request);
    REQUIRE(result);

    GpuNeuralRealtimeNode node({.family = NeuralFamily::Custom,
                                .model = result.model,
                                .channels = 1,
                                .lead_blocks = kLead,
                                .capacity = kLead + 3});
    REQUIRE(node.prepare());
    GpuAudioTransport transport;
    REQUIRE(transport.prepare(&node, {}));
    if (!uncalibrated) {
        REQUIRE_FALSE(node.gpu_kernel_available());
        CHECK(node.status_snapshot().requested_engine == GpuAudioEngine::Gpu);
        CHECK(node.status_snapshot().selected_engine == GpuAudioEngine::Cpu);
        CHECK(node.status_snapshot().provider == GpuAudioProvider::Cpu);
    }
    if (node.gpu_kernel_available()) {
        CHECK(node.status_snapshot().requested_engine == GpuAudioEngine::Gpu);
        CHECK(node.status_snapshot().provider == GpuAudioProvider::Dawn);
        return;
    }

    if (uncalibrated && physical_a2_required())
        FAIL("physical A2 was requested but the factory fell back to CPU");

    CHECK(node.status_snapshot().provider_state == GpuAudioProviderState::Degraded);
    std::array<float, kBlock> input{}, output{};
    std::array<const float*, 1> in_ptr{input.data()};
    std::array<float*, 1> out_ptr{output.data()};
    audio::BufferView<const float> in(in_ptr.data(), 1, kBlock);
    audio::BufferView<float> out(out_ptr.data(), 1, kBlock);
    OnePole reference;
    std::vector<float> expected;
    for (int block = 0; block < 8; ++block) {
        for (std::uint32_t i = 0; i < kBlock; ++i) {
            input[i] = 0.25f * std::sin(static_cast<float>(block * kBlock + i) * 0.07f);
            expected.push_back(reference.step(input[i]));
        }
        output.fill(0.0f);
        transport.process(in, out, kBlock);
        transport.pump();
        for (std::uint32_t i = 0; i < kBlock; ++i) {
            const auto at = static_cast<std::size_t>(block * kBlock + i);
            const auto want = at < kLead * kBlock ? 0.0f : expected[at - kLead * kBlock];
            CHECK(out_ptr[0][i] == want);
        }
    }
}

TEST_CASE("A2 model admission rejects non-dense templates and grouped channels",
          "[gpu_audio][neural][factory][a2]") {
    std::array<OnePole, 2> poles;
    std::array<GpuNeuralCpuKernel, 2> kernels{OnePole::kernel(poles[0]), OnePole::kernel(poles[1])};
    std::vector<float> lite(gpu_a2_weight_count(GpuA2Kind::Lite), 0.0f);
    GpuA2Session::Config malformed{.kind = GpuA2Kind::Lite,
                                   .sample_rate = 48000,
                                   .block_size = kBlock,
                                   .weights = lite,
                                   .slots = 2};
    auto request = request_for(NeuralFamily::Custom, kernels);
    request.a2_gpu = &malformed;
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);

    request.channel_kernels = std::span(kernels).first(1);
    REQUIRE(make_gpu_neural_model(request));
    // A nonempty span must already have valid storage. Exercise the raw
    // pointer predicate without constructing a span that violates its contract.
    CHECK_FALSE(pulp::gpu_audio::detail::GpuA2SessionAccess::valid_weight_storage(
        malformed.kind, nullptr, lite.size()));
    malformed.weights = {};
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);
    malformed.weights = std::span(lite).first(lite.size() - 1);
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);
    std::vector<float> full(gpu_a2_weight_count(GpuA2Kind::Full), 0.0f);
    malformed.weights = full;
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);
    malformed.weights = lite;
    malformed.kind = static_cast<GpuA2Kind>(255);
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);
    malformed.kind = GpuA2Kind::Lite;
    malformed.sample_rate = 44'100;
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);
    malformed.sample_rate = 48'000;
    malformed.block_size = kBlock - 1;
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);
    malformed.block_size = kBlock;
    malformed.slots = 1;
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);
    malformed.slots = 65;
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);
    malformed.slots = 2;
    std::vector<float> nonfinite(gpu_a2_weight_count(GpuA2Kind::Lite), 0.0f);
    nonfinite.front() = std::numeric_limits<float>::infinity();
    malformed.weights = nonfinite;
    CHECK(make_gpu_neural_model(request).error == GpuNeuralModelError::UnsupportedBackend);
}

TEST_CASE("A2 backend revokes production identity on quiesce and device loss",
          "[gpu_audio][neural][factory][a2][physical]") {
    namespace gd = pulp::gpu_audio::detail;
    using Fault = gd::DawnSharedIoProvider::Fault;
    const auto loss = GENERATE(false, true);
    const std::vector<float> weights(gpu_a2_weight_count(GpuA2Kind::Lite), 0.0f);
    const gd::StreamingModelSpec spec{.model_id = "a2",
                                      .architecture = "nam.a2",
                                      .model_version = "1",
                                      .weights_hash = kSha,
                                      .runtime_hash = "runtime",
                                      .input_channels = 1,
                                      .output_channels = 1,
                                      .sample_rate = 48000,
                                      .block_size = kBlock};
    pulp::test::UncalibratedA2Backend backend(
        {.session = {.kind = GpuA2Kind::Lite,
                     .sample_rate = 48000,
                     .block_size = kBlock,
                     .weights = weights,
                     .slots = 2},
         .max_inflight = 2,
         .fault = loss ? Fault::ForceLossAfterCompletionRegistration : Fault::None,
         .model_id = "a2",
         .architecture = "nam.a2",
         .model_version = "1",
         .artifact_sha256 = std::string(kSha)});
    CHECK_FALSE(backend.production_provider());
    const auto prepared = backend.prepare(
        {.spec = &spec, .artifact_id = "a2", .artifact_hash = kSha, .max_frames = kBlock});
    if (!prepared) {
        CHECK_FALSE(backend.production_provider());
        CHECK_FALSE(backend.provider_identity().authenticated);
        REQUIRE(backend.release());
        if (physical_a2_required())
            FAIL("required authenticated A2 backend did not prepare");
        SKIP("no authenticated A2 provider");
    }
    REQUIRE(backend.production_provider());
    REQUIRE(gd::gate_shared_io_provider_identity(backend.provider_identity()) ==
            gd::SharedIoProviderIdentityGate::Authenticated);
    REQUIRE(backend.begin_epoch(9, gd::StreamingResetReason::TransportRestart));
    std::array<float, kBlock> input{}, output{};
    if (loss) {
        const gd::StreamingBlock block{.stamp = {9, 0},
                                       .input = input,
                                       .output = output,
                                       .input_channels = 1,
                                       .output_channels = 1,
                                       .frames = kBlock,
                                       .input_channel_stride = kBlock,
                                       .output_channel_stride = kBlock,
                                       .deadline_ns = GpuA2Session::kNoDeadline};
        REQUIRE(backend.enqueue(block) == gd::StreamingAdmission::Accepted);
        gd::StreamingTerminal terminal;
        REQUIRE(pulp::test::wait_for_condition(
            [&] {
                backend.service_until(0);
                return backend.receive(terminal);
            },
            std::chrono::seconds(2)));
        CHECK(terminal.stamp == block.stamp);
        CHECK(terminal.disposition == gd::StreamingBackendTerminalDisposition::DeviceLost);
        CHECK(backend.device_lost());
        CHECK_FALSE(backend.production_provider());
        CHECK_FALSE(backend.provider_identity().authenticated);
        CHECK_FALSE(backend.receive(terminal));
    }
    REQUIRE(backend.quiesce());
    CHECK_FALSE(backend.production_provider());
    CHECK_FALSE(backend.provider_identity().authenticated);
    REQUIRE(backend.release());
    CHECK_FALSE(backend.production_provider());
}

TEST_CASE("A2 backend revokes identity on terminal submit failure but preserves backpressure",
          "[gpu_audio][neural][factory][a2][physical]") {
    namespace gd = pulp::gpu_audio::detail;
    using Fault = gd::DawnSharedIoProvider::Fault;
    const std::vector<float> weights(gpu_a2_weight_count(GpuA2Kind::Lite), 0.0f);
    const gd::StreamingModelSpec spec{.model_id = "a2",
                                      .architecture = "nam.a2",
                                      .model_version = "1",
                                      .weights_hash = kSha,
                                      .runtime_hash = "runtime",
                                      .input_channels = 1,
                                      .output_channels = 1,
                                      .sample_rate = 48000,
                                      .block_size = kBlock};
    const auto make_backend = [&](Fault fault) {
        return pulp::test::UncalibratedA2Backend({.session = {.kind = GpuA2Kind::Lite,
                                                              .sample_rate = 48000,
                                                              .block_size = kBlock,
                                                              .weights = weights,
                                                              .slots = 2},
                                                  .max_inflight = 2,
                                                  .fault = fault,
                                                  .model_id = "a2",
                                                  .architecture = "nam.a2",
                                                  .model_version = "1",
                                                  .artifact_sha256 = std::string(kSha)});
    };

    auto rejected = make_backend(Fault::RejectBeforeSubmit);
    const auto rejected_prepared = rejected.prepare(
        {.spec = &spec, .artifact_id = "a2", .artifact_hash = kSha, .max_frames = kBlock});
    if (!rejected_prepared) {
        REQUIRE(rejected.release());
        if (physical_a2_required())
            FAIL("required authenticated A2 backend did not prepare");
        SKIP("no authenticated A2 provider");
    }
    REQUIRE(rejected.production_provider());
    REQUIRE(rejected.begin_epoch(9, gd::StreamingResetReason::TransportRestart));
    std::array<float, kBlock> input{}, output{};
    const gd::StreamingBlock block{.stamp = {9, 0},
                                   .input = input,
                                   .output = output,
                                   .input_channels = 1,
                                   .output_channels = 1,
                                   .frames = kBlock,
                                   .input_channel_stride = kBlock,
                                   .output_channel_stride = kBlock,
                                   .deadline_ns = GpuA2Session::kNoDeadline};
    CHECK(rejected.enqueue(block) == gd::StreamingAdmission::Rejected);
    CHECK_FALSE(rejected.production_provider());
    CHECK_FALSE(rejected.provider_identity().authenticated);
    REQUIRE(rejected.release());

    auto received_failure = make_backend(Fault::SyntheticQueueError);
    REQUIRE(received_failure.prepare(
        {.spec = &spec, .artifact_id = "a2", .artifact_hash = kSha, .max_frames = kBlock}));
    REQUIRE(received_failure.production_provider());
    REQUIRE(received_failure.begin_epoch(9, gd::StreamingResetReason::TransportRestart));
    std::array<float, kBlock> received_input{}, received_output{};
    const gd::StreamingBlock received_block{.stamp = {9, 0},
                                            .input = received_input,
                                            .output = received_output,
                                            .input_channels = 1,
                                            .output_channels = 1,
                                            .frames = kBlock,
                                            .input_channel_stride = kBlock,
                                            .output_channel_stride = kBlock,
                                            .deadline_ns = GpuA2Session::kNoDeadline};
    REQUIRE(received_failure.enqueue(received_block) == gd::StreamingAdmission::Accepted);
    gd::StreamingTerminal failed_terminal;
    REQUIRE(pulp::test::wait_for_condition(
        [&] {
            received_failure.service_until(0);
            return received_failure.receive(failed_terminal);
        },
        std::chrono::seconds(2)));
    CHECK(failed_terminal.disposition == gd::StreamingBackendTerminalDisposition::ProviderFailed);
    CHECK_FALSE(received_failure.production_provider());
    CHECK_FALSE(received_failure.provider_identity().authenticated);
    REQUIRE(received_failure.release());

    auto backpressured = make_backend(Fault::None);
    const auto backpressured_prepared = backpressured.prepare(
        {.spec = &spec, .artifact_id = "a2", .artifact_hash = kSha, .max_frames = kBlock});
    if (!backpressured_prepared) {
        REQUIRE(backpressured.release());
        if (physical_a2_required())
            FAIL("required authenticated A2 backend did not prepare");
        SKIP("no authenticated A2 provider");
    }
    REQUIRE(backpressured.production_provider());
    REQUIRE(backpressured.begin_epoch(9, gd::StreamingResetReason::TransportRestart));
    std::array<float, kBlock> input_1{}, input_2{}, output_1{}, output_2{};
    const gd::StreamingBlock block_1{.stamp = {9, 0},
                                     .input = input_1,
                                     .output = output_1,
                                     .input_channels = 1,
                                     .output_channels = 1,
                                     .frames = kBlock,
                                     .input_channel_stride = kBlock,
                                     .output_channel_stride = kBlock,
                                     .deadline_ns = GpuA2Session::kNoDeadline};
    const gd::StreamingBlock block_2{.stamp = {9, 1},
                                     .input = input_2,
                                     .output = output_2,
                                     .input_channels = 1,
                                     .output_channels = 1,
                                     .frames = kBlock,
                                     .input_channel_stride = kBlock,
                                     .output_channel_stride = kBlock,
                                     .deadline_ns = GpuA2Session::kNoDeadline};
    const gd::StreamingBlock block_3{.stamp = {9, 2},
                                     .input = input,
                                     .output = output,
                                     .input_channels = 1,
                                     .output_channels = 1,
                                     .frames = kBlock,
                                     .input_channel_stride = kBlock,
                                     .output_channel_stride = kBlock,
                                     .deadline_ns = GpuA2Session::kNoDeadline};
    REQUIRE(backpressured.enqueue(block_1) == gd::StreamingAdmission::Accepted);
    REQUIRE(backpressured.enqueue(block_2) == gd::StreamingAdmission::Accepted);
    CHECK(backpressured.enqueue(block_3) == gd::StreamingAdmission::Rejected);
    CHECK(backpressured.production_provider());
    CHECK(backpressured.provider_identity().authenticated);
    gd::StreamingTerminal terminal;
    REQUIRE(pulp::test::wait_for_condition(
        [&] {
            backpressured.service_until(0);
            return backpressured.receive(terminal);
        },
        std::chrono::seconds(2)));
    REQUIRE(pulp::test::wait_for_condition(
        [&] {
            backpressured.service_until(0);
            return backpressured.receive(terminal);
        },
        std::chrono::seconds(2)));
    REQUIRE(backpressured.quiesce());
    REQUIRE(backpressured.release());
}

TEST_CASE("the node plays an A2 block only if it is finite and known to be on time",
          "[gpu_audio][neural][factory][a2][physical]") {
    // Missed: the worker does not run between the submission and the callback
    // that needs the result.
    enum class Run { Good, Late, NonFinite, Untimed, Missed };
    const auto run = GENERATE(Run::Good, Run::Late, Run::NonFinite, Run::Untimed, Run::Missed);
    CAPTURE(static_cast<int>(run));
    const auto now = [] {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    };
    // The last two weights are the head's bias and scale.
    std::vector<float> weights(gpu_a2_weight_count(GpuA2Kind::Lite), 0.0f);
    weights[weights.size() - 2] = run == Run::NonFinite ? 2.0f : 1.0f;
    weights.back() = std::numeric_limits<float>::max();
    const GpuA2Session::Config a2{.kind = GpuA2Kind::Lite,
                                  .sample_rate = 48'000,
                                  .block_size = kBlock,
                                  .weights = weights,
                                  .slots = 2};
    OnePole pole;
    const auto kernel = OnePole::kernel(pole);
    auto request = request_for(NeuralFamily::Custom, std::span(&kernel, 1));
    request.block_size = kBlock;
    request.a2_gpu = &a2;
    auto result = pulp::test::make_uncalibrated_a2_model(request);
    REQUIRE(result);
    GpuNeuralRealtimeNode node({.family = NeuralFamily::Custom,
                                .model = result.model,
                                .channels = 1,
                                .lead_blocks = kLead,
                                .capacity = kLead + 4});
    std::array<float, kBlock> input{}, output{};
    std::array<const float*, 1> input_ptr{input.data()};
    std::array<float*, 1> output_ptr{output.data()};
    const audio::BufferView<const float> in(input_ptr.data(), 1, kBlock);
    audio::BufferView<float> out(output_ptr.data(), 1, kBlock);
    // The first block's result is due at the callback `kLead` blocks later.
    const std::uint64_t gap = run == Run::Late      ? 10'000'000
                              : run == Run::Untimed ? 0
                                                    : 10'000'000'000;
    bool submitted = false;
    std::unique_ptr<GpuAudioTransport> transport;
    // On a busy machine the GPU can finish within the pump that submits the
    // block. That result is on time, so start over.
    for (int attempt = 0; attempt < 50 && !submitted; ++attempt) {
        transport = std::make_unique<GpuAudioTransport>();
        REQUIRE(node.prepare());
        if (node.status_snapshot().provider != GpuAudioProvider::Dawn) {
            if (physical_a2_required())
                FAIL("physical A2 was requested but its provider did not start");
            SKIP("no authenticated A2 provider");
        }
        REQUIRE(transport->prepare(&node, {}));
        transport->process(in, out, kBlock,
                           {.callback_start_ns = now(), .min_callback_gap_ns = gap});
        transport->pump();
        submitted =
            (run != Run::Late && run != Run::Missed) || transport->stats().produced_blocks == 0;
    }
    REQUIRE(submitted);
    // Long enough for the late block's deadline and for the GPU.
    const auto end = now() + (kLead + 1) * 10'000'000 + 200'000'000;
    while (run != Run::Missed && now() < end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        transport->pump();
    }
    for (std::uint32_t block = 0; block < kLead; ++block)
        transport->process(in, out, kBlock);
    CHECK((node.recovery_sequence() == 0) == (run != Run::Good));
    if (run == Run::Missed) {
        transport->pump();
        transport->process(in, out, kBlock);
    }
    CHECK(transport->delivery_snapshot().gpu_blocks == (run == Run::Good ? 1 : 0));
    CHECK(node.recovery_reason() == (run == Run::Good ? GpuAudioRecoveryReason::None
                                                      : GpuAudioRecoveryReason::ProviderFailure));
    CHECK(std::ranges::all_of(output, [&](float x) {
        return x == (run == Run::Good ? std::numeric_limits<float>::max() : 0.0f);
    }));
}

TEST_CASE("the A2 factory binds a live CPU oracle shadow to Lite and Full GPU topology",
          "[gpu_audio][neural][factory][a2][parity]") {
    using Policy = GpuNeuralRealtimeNode::ShadowPolicy;
    const bool starve_gpu = GENERATE(false, true);
    const bool isolated = GENERATE(false, true);
    CAPTURE(starve_gpu, isolated);
    constexpr std::uint32_t block_size = test::a2_parity::kFrames;
    const auto kind = GENERATE(GpuA2Kind::Lite, GpuA2Kind::Full);
    DYNAMIC_SECTION((kind == GpuA2Kind::Lite ? "Lite" : "Full")) {
        test::a2_parity::Fixture<8> fixture;
        const auto spec = fixture.prepare(kind, isolated);
        REQUIRE(detail::validate_a2_spec(spec).accepted());
        A2Shadow shadow(spec);
        shadow.block_size_ = block_size;
        const auto kernel = A2Shadow::kernel(shadow);
        const GpuA2Session::Config a2{.kind = kind,
                                      .sample_rate = 48'000,
                                      .block_size = block_size,
                                      .weights = fixture.weights,
                                      .slots = 3};
        auto request = request_for(NeuralFamily::Custom, std::span(&kernel, 1));
        request.block_size = block_size;
        request.a2_gpu = &a2;
        request.gpu_max_inflight = 3;
        auto result = pulp::test::make_uncalibrated_a2_model(request);
        REQUIRE(result);
        OnePole mismatch_pole;
        const auto mismatch_kernel = OnePole::kernel(mismatch_pole);
        auto mismatch_request = request_for(NeuralFamily::Custom, std::span(&mismatch_kernel, 1));
        mismatch_request.block_size = block_size - 1;
        auto mismatch = make_gpu_neural_model(mismatch_request);
        REQUIRE(mismatch);
        GpuNeuralRealtimeNode mismatched_shadow_node({.family = NeuralFamily::Custom,
                                                      .model = result.model,
                                                      .channels = 1,
                                                      .lead_blocks = kLead,
                                                      .capacity = kLead + 4,
                                                      .max_inflight = 3,
                                                      .shadow_model = mismatch.model});
        CHECK_FALSE(mismatched_shadow_node.prepare());
        CHECK(mismatched_shadow_node.last_prepare_error() ==
              GpuNeuralRealtimeNode::PrepareError::ShadowModelMismatch);
        GpuNeuralRealtimeNode node({.family = NeuralFamily::Custom,
                                    .model = result.model,
                                    .channels = 1,
                                    .lead_blocks = kLead,
                                    .capacity = kLead + 4,
                                    .max_inflight = 3,
                                    .shadow_policy = Policy::Worker});
        // Drive the same shadow path deterministically. Running callbacks
        // back to back can otherwise outrun both the GPU and a real worker.
        detail::NeuralRealtimeTestAccess::manual_shadow(node, true);
        REQUIRE(node.prepare());
        REQUIRE(node.cpu_fallback_prepared());
        CHECK(node.status_snapshot().requested_engine == GpuAudioEngine::Gpu);

        const bool physical = node.status_snapshot().provider == GpuAudioProvider::Dawn;
        if (physical_a2_required())
            REQUIRE(physical);
        using test::a2_parity::Block;
        bool restart = false;
        fixture.check_parity(spec, 1.0e-6f, [&](std::span<const Block> inputs) {
            if (restart) {
                REQUIRE(node.prepare());
                REQUIRE((node.status_snapshot().provider == GpuAudioProvider::Dawn) == physical);
            }
            restart = true;
            GpuAudioTransport transport;
            std::vector<Block> outputs;
            REQUIRE(transport.prepare(&node, {}));
            Block input{}, output{};
            std::array<const float*, 1> input_ptr{input.data()};
            std::array<float*, 1> output_ptr{output.data()};
            audio::BufferView<const float> in(input_ptr.data(), 1, block_size);
            audio::BufferView<float> out(output_ptr.data(), 1, block_size);
            for (std::size_t block = 0; block < inputs.size(); ++block) {
                input = inputs[block];
                transport.process(in, out, block_size, pulp::test::unhurried_callback());
                CAPTURE(block);
                if (physical) {
                    // Only this non-callback test driver services completions.
                    // This proves ownership and parity, not real-time throughput.
                    REQUIRE(detail::NeuralRealtimeTestAccess::pump_shadow(node) == 1);
                    if (!starve_gpu) {
                        const auto deadline =
                            std::chrono::steady_clock::now() + std::chrono::seconds(2);
                        do {
                            transport.pump();
                            if (transport.stats().produced_blocks > block)
                                break;
                            std::this_thread::sleep_for(std::chrono::microseconds(100));
                        } while (std::chrono::steady_clock::now() < deadline);
                        REQUIRE(transport.stats().produced_blocks == block + 1);
                    }
                } else {
                    transport.pump();
                }
                if (block >= kLead) {
                    outputs.push_back(output);
                } else {
                    CHECK(std::all_of(output.begin(), output.end(),
                                      [](float sample) { return sample == 0.0f; }));
                }
            }
            const auto priming = std::min<std::size_t>(kLead, inputs.size());
            REQUIRE(outputs.size() == inputs.size() - priming);
            const auto delivery = transport.delivery_snapshot();
            CHECK(delivery.silence_blocks == 0);
            CHECK(node.status_snapshot().shadow_double_miss_blocks == 0);
            if (physical) {
                CHECK(delivery.priming_blocks == priming);
                CHECK(delivery.gpu_blocks == (starve_gpu ? 0u : inputs.size() - priming));
                CHECK(delivery.cpu_fallback_blocks == (starve_gpu ? inputs.size() - priming : 0u));
            } else {
                CHECK(delivery.gpu_blocks == 0);
                CHECK(delivery.cpu_fallback_blocks == inputs.size());
            }
            CHECK(node.cpu_fallback_prepared());
            return outputs;
        });
    }
}

#include "gpu_a2_calibrated_node_cases.inc"
