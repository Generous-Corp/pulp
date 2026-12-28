#include "detail/dawn_shared_io_provider.hpp"
#include "detail/dawn_shared_io_wavenet_program.hpp"
#include "detail/dawn_wavenet_factory.hpp"
#include "detail/shared_io_arena.hpp"
#include "detail/shared_io_program_session.hpp"
#include "detail/shared_io_wavenet_spec.hpp"
#include "support/destroyed_provider.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <thread>
#include <vector>

using namespace pulp::gpu_audio::detail;

namespace {
struct Fixture {
    std::array<std::uint32_t, 2> dilations{1, 2};
    WavenetLayerSpec layer{
        .input_size = 1,
        .condition_size = 1,
        .channels = 2,
        .kernel = 2,
        .head_size = 1,
        .gated = 1,
        .head_bias = 1,
        .dilations = dilations,
    };
    // rechannel 2 + 2 layers * (4*2*2 + 4 + 4 + 4 + 2) + head (2 + 1) + scale
    std::vector<float> weights = std::vector<float>(static_cast<std::size_t>(2 + 2 * 30 + 4), 0.0f);

    Fixture() {
        weights.back() = 1.0f;
    }
};

struct TinyReference {
    float a0_l0 = 0.0f;
    std::array<float, 2> a0_l1{};
    std::size_t a0_l1_head = 0;
    float a1_l0 = 0.0f;

    float process(float input) {
        const float a0_input = input;
        const float z0 = 0.2f * a0_l0 + 0.4f * a0_input + 0.1f + 0.05f * input;
        a0_l0 = a0_input;
        const float h0 = std::tanh(z0);
        const float r0 = a0_input + 0.3f * h0 - 0.02f;

        const float z1 = -0.1f * a0_l1[a0_l1_head] + 0.25f * r0 - 0.03f + 0.04f * input;
        a0_l1[a0_l1_head] = r0;
        a0_l1_head = (a0_l1_head + 1u) % a0_l1.size();
        const float h1 = std::tanh(z1);
        const float r1 = r0 + 0.2f * h1 + 0.01f;
        const float array0_head = 0.7f * (h0 + h1);

        const float a1_input = 0.8f * r1;
        const float z2 = 0.15f * a1_l0 + 0.35f * a1_input + 0.02f - 0.05f * input;
        a1_l0 = a1_input;
        const float h2 = std::tanh(z2);
        const float array1_head = 0.6f * (array0_head + h2) - 0.04f;
        return 0.5f * array1_head;
    }
};
} // namespace

TEST_CASE("WaveNet causal pad is the per-layer history span", "[gpu_audio][shared_io][wavenet]") {
    CHECK(wavenet_causal_pad(0, 17) == 0);
    CHECK(wavenet_causal_pad(1, 17) == 0);
    CHECK(wavenet_causal_pad(3, 1) == 2);
    CHECK(wavenet_causal_pad(3, 8) == 16);
}

#if defined(PULP_GPU_AUDIO_WAVENET_RUNTIME)
TEST_CASE("WaveNet program history sums each activation's causal pad",
          "[gpu_audio][shared_io][wavenet]") {
    const std::array<std::uint32_t, 2> dilations{1, 2};
    const WavenetLayerSpec layer{
        .input_size = 1,
        .condition_size = 1,
        .channels = 3,
        .kernel = 3,
        .head_size = 1,
        .gated = 0,
        .head_bias = 0,
        .dilations = dilations,
    };
    // Per-layer pads are 2 and 4. The final pointwise activation has no
    // history: (2 + 4) * 3 channels * 2 streams * sizeof(float).
    std::vector<float> weights(3 + 2 * (3 * 3 * 3 + 3 + 3 + 3 * 3 + 3) + 3 + 1, 0.0f);
    weights.back() = 1.0f;
    const WavenetProgramSpec spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 2,
        .arrays = std::span<const WavenetLayerSpec>(&layer, 1),
        .weights = weights,
    };
    REQUIRE(validate_wavenet_spec(spec).accepted());
    const auto program = DawnSharedIoWavenetProgram::create(spec);
    REQUIRE(program);
    CHECK(program->history_bytes() == static_cast<std::size_t>((2 + 4) * 3 * 2 * sizeof(float)));
}
#endif

TEST_CASE("WaveNet shared spec accepts the authenticated flat-weight shape",
          "[gpu_audio][shared_io][wavenet]") {
    Fixture fixture;
    const WavenetProgramSpec spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 2,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    CHECK(validate_wavenet_spec(spec).accepted());
#if defined(PULP_GPU_AUDIO_WAVENET_RUNTIME)
    auto program = DawnSharedIoWavenetProgram::create(spec);
    REQUIRE(program);
    CHECK(program->weight_count() == fixture.weights.size());
    CHECK(program->history_bytes() != 0);
#endif
}

TEST_CASE("WaveNet shared spec rejects mismatched flat weights before allocation",
          "[gpu_audio][shared_io][wavenet]") {
    Fixture fixture;
    fixture.weights.pop_back();
    const WavenetProgramSpec spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 2,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    CHECK(validate_wavenet_spec(spec).error == WavenetSpecError::WeightBlobMismatch);
}

TEST_CASE("WaveNet shared spec authenticates the serialized head scale",
          "[gpu_audio][shared_io][wavenet]") {
    Fixture fixture;
    fixture.weights.back() = 0.5f;
    WavenetProgramSpec spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 1,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    CHECK(validate_wavenet_spec(spec).error == WavenetSpecError::InvalidScale);

    spec.head_scale = std::numeric_limits<float>::quiet_NaN();
    fixture.weights.back() = spec.head_scale;
    CHECK(validate_wavenet_spec(spec).error == WavenetSpecError::InvalidScale);
}

#if defined(PULP_GPU_AUDIO_WAVENET_RUNTIME)
namespace {
// Route one activation through both heads unchanged so the output isolates
// the selected operation.
struct A1Device {
    static constexpr unsigned frames = 128;
    using Block = std::array<float, frames>;
    SharedIoProgramSession session;

    enum class Path { Activation, History, TapReduction };

    void prepare(Path path) {
        constexpr std::array<std::uint32_t, 10> dilations{1, 2, 4, 8, 16, 32, 64, 128, 256, 512};
        const std::array layers{WavenetLayerSpec{1, 1, 16, 3, 8, 0, 0, dilations},
                                WavenetLayerSpec{16, 1, 8, 3, 1, 0, 1, dilations}};
        constexpr unsigned first_head = 16 + 10 * 1072;
        constexpr unsigned second_conv = first_head + 128 + 128;
        constexpr unsigned head = second_conv + 10 * 280;
        std::vector<float> weights(head + 10);
        weights.back() = weights[head] = 1.0f;
        if (path == Path::History) {
            weights[0] = weights[16 + 9 * 1072] = weights[first_head] = 1.0f;
        } else if (path == Path::TapReduction) {
            // Feed two identical channels into output 0 of the dilation-1 layer.
            // Conv1d stores all three taps of each input channel together.
            weights[0] = weights[1] = weights[first_head] = 1.0f;
            constexpr unsigned conv = 16;
            weights[conv] = weights[conv + 3] = 0.125f;
            weights[conv + 1] = 0x1p24f;
            weights[conv + 4] = -0x1p24f;
            weights[conv + 2] = weights[conv + 5] = 0.0625f;
        } else {
            weights[second_conv + 8 * 8 * 3 + 8] = 1.0f;
        }
        const WavenetProgramSpec spec{.block_size = frames,
                                      .stream_instances = 1,
                                      .arrays = layers,
                                      .weights = weights,
                                      .nam_manifest = true};
        auto created = create_dawn_wavenet(spec, {});
        REQUIRE(created.provider_identity.authenticated);
        REQUIRE(session.prepare(created.take_provider_pair(),
                                {.slots = 2,
                                 .input_bytes_per_slot = sizeof(Block),
                                 .output_bytes_per_slot = sizeof(Block)}));
    }

    Block run(std::uint64_t sequence, const Block& input) {
        const auto lease = session.acquire_input(sequence, 0);
        REQUIRE(lease);
        REQUIRE(lease->bytes.size() == sizeof(Block));
        std::memcpy(lease->bytes.data(), input.data(), sizeof(Block));
        REQUIRE(session.submit(SharedIoProgramSession::SubmitToken::admit(lease->token)));
        std::optional<SharedIoProgramSession::Completion> done;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
            session.service_until(now, now + 1'000'000);
            done = session.pop_completion();
        }
        REQUIRE(done);
        REQUIRE(done->token.slot.stream_sequence == sequence);
        REQUIRE(done->token.slot.preparation_epoch == session.preparation_epoch());
        REQUIRE(done->status == SharedIoArena::CompletionStatus::RetiredSuccess);
        const auto result = session.acquire_output(*done);
        REQUIRE(result);
        REQUIRE(result->bytes.size() == sizeof(Block));
        Block output{};
        std::memcpy(output.data(), result->bytes.data(), sizeof(Block));
        REQUIRE(session.release_output({result->token}));
        return output;
    }
};
} // namespace

TEST_CASE("NAM A1 device activation tracks double tanh across the float range",
          "[gpu_audio][shared_io][wavenet][a1-arithmetic][a1-tanh]") {
    std::vector<float> inputs;
    // Independently locate the four final f32 rounding transitions and the
    // branch at eight. Test each closest float on both sides, in both signs.
    const auto neighbours = [&](float x) {
        for (float v : {std::nextafter(x, 0.f), x, std::nextafter(x, 10.f)}) {
            inputs.push_back(v);
            inputs.push_back(-v);
        }
    };
    neighbours(8.0f);
    for (unsigned n = 0; n < 4; ++n) {
        const auto threshold = std::atanh(1.0 - (n + 0.5) * 0x1p-24);
        const float edge = static_cast<float>(threshold);
        neighbours(edge < threshold ? std::nextafter(edge, 10.f) : edge);
    }
    const auto boundaries = inputs.size();
    for (int i = -16384; i <= 16384; ++i)
        inputs.push_back(i * 0x1p-10f);
    std::mt19937 rng(1950);
    for (unsigned i = 0; i < 8192; ++i)
        inputs.push_back(static_cast<float>(static_cast<double>(rng()) * 0x1p-27 - 16.0));
    // Include tiny and saturated normal inputs. WGSL permits flushing subnormals.
    for (int e = -126; e <= 127; ++e)
        for (float sign : {-1.f, 1.f})
            inputs.push_back(std::ldexp(sign, e));
    for (float sign : {-1.f, 1.f})
        inputs.push_back(sign * std::numeric_limits<float>::max());

    const auto ordered = [](float x) {
        const std::int64_t magnitude = std::bit_cast<std::uint32_t>(std::abs(x));
        return std::signbit(x) ? -magnitude : magnitude;
    };
    A1Device device;
    device.prepare(A1Device::Path::Activation);
    std::int64_t max_ulp = 0;
    float worst_input = 0;
    for (std::size_t start = 0; start < inputs.size(); start += A1Device::frames) {
        A1Device::Block block{};
        const auto count = std::min(block.size(), inputs.size() - start);
        std::copy_n(inputs.begin() + start, count, block.begin());
        const auto result = device.run(start / block.size() + 1, block);
        for (std::size_t i = 0; i < count; ++i) {
            const float expected = static_cast<float>(std::tanh(static_cast<double>(block[i])));
            if (!std::isfinite(result[i])) {
                CAPTURE(start, i, block[i], result[i]);
                FAIL("nonfinite device activation");
            }
            const auto ulp = std::abs(ordered(result[i]) - ordered(expected));
            if (ulp > max_ulp) {
                max_ulp = ulp;
                worst_input = block[i];
            }
            if (start + i < boundaries) {
                CAPTURE(block[i], expected, result[i], ulp);
                CHECK(ulp == 0);
            }
        }
    }
    CAPTURE(inputs.size(), worst_input, max_ulp);
    CHECK(max_ulp <= 2);
    REQUIRE(device.session.release());
}

TEST_CASE("NAM A1 device reduces channels within each convolution tap",
          "[gpu_audio][shared_io][wavenet][a1-arithmetic][a1-tap-reduction]") {
    const float sample = GENERATE(1.f, -1.f);
    A1Device device;
    device.prepare(A1Device::Path::TapReduction);
    A1Device::Block input{};
    input.fill(sample);
    const auto output = device.run(1, input);
    REQUIRE(device.session.release());

    // With unit input the oldest, middle and current taps sum to 1/4, 0 and
    // 1/8. A flat f32 accumulator loses the oldest tap at 1/4 + 2^24 before
    // cancellation. Only the first two frames should lack the oldest tap.
    for (std::size_t i = 0; i < output.size(); ++i) {
        const auto expected = static_cast<float>(std::tanh(sample * (i < 2 ? 0.125 : 0.375)));
        CAPTURE(sample, i, output[i], expected);
        REQUIRE(std::abs(output[i] - expected) <= 1.e-6f);
    }
}

TEST_CASE("NAM A1 device reset clears a filled history",
          "[gpu_audio][shared_io][wavenet][a1-arithmetic][a1-reset]") {
    A1Device device;
    device.prepare(A1Device::Path::History);
    A1Device::Block input{};
    input.fill(1.f);
    // 4096 samples exceed the 4092-sample history. The first 1024 outputs
    // are cold, then the selected dilation-512 K3 tap must see the input.
    const auto exercise = [&] {
        for (unsigned i = 0; i < 32; ++i) {
            const auto output = device.run(i + 1, input);
            const float expected = i < 8 ? 0.f : static_cast<float>(std::tanh(1.0));
            CAPTURE(i, expected);
            REQUIRE(std::all_of(output.begin(), output.end(),
                                [expected](float v) { return std::abs(v - expected) <= 1.e-6f; }));
        }
    };
    exercise();
    const auto epoch = device.session.preparation_epoch();
    REQUIRE(device.session.reprime_when_quiescent(SharedIoHistoryPolicy::Reset));
    REQUIRE(device.session.preparation_epoch() != epoch);
    exercise();
    REQUIRE(device.session.release());
}

TEST_CASE("staged WaveNet factory exposes authenticated neutral capability receipt",
          "[gpu_audio][shared_io][wavenet][portability]") {
    Fixture fixture;
    const WavenetProgramSpec spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 1,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    REQUIRE(validate_wavenet_spec(spec).accepted());

    auto created =
        create_dawn_wavenet(spec, {.storage_kind = SharedIoArenaProvider::StorageKind::Staged});
    INFO(created.provider_identity.provider_revision);
    REQUIRE(created.provider);
    CHECK(created.provider_identity.authenticated);
    CHECK_FALSE(created.provider_capabilities.imported_host_pointer);
    CHECK(created.provider_capabilities.completion_service);

    auto pair = created.take_provider_pair();
    REQUIRE(pair.provider);
    REQUIRE(pair.program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(*pair.provider,
                          {.slots = 2,
                           .input_bytes_per_slot = spec.block_size * sizeof(float),
                           .output_bytes_per_slot = spec.block_size * sizeof(float),
                           .storage_kind = SharedIoArenaProvider::StorageKind::Staged},
                          std::move(pair.program)));
    CHECK(arena.release());
}

TEST_CASE("A Dawn WaveNet program outlives its provider without using it",
          "[gpu_audio][shared_io][wavenet][ownership]") {
    using Provider = SharedIoArenaProvider;
    const bool prepare_first = GENERATE(false, true);
    CAPTURE(prepare_first);
    Fixture fixture;
    const WavenetProgramSpec spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 1,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    const auto bytes = spec.block_size * sizeof(float);
    const auto create = [] {
        return DawnSharedIoProvider::create({.storage_kind = Provider::StorageKind::Staged});
    };
    auto first = create();
    INFO(first.reason);
    REQUIRE(first.provider);
    auto program = DawnSharedIoWavenetProgram::create(*first.provider, spec);
    REQUIRE(program);
    Provider::SlotResources slot;
    Provider::SlotBufferHandle handle;
    REQUIRE(first.provider->create_slot(0, bytes, bytes, slot));
    REQUIRE(first.provider->acquire_slot_buffers(slot, handle));
    if (prepare_first) {
        REQUIRE(program->prepare(*first.provider, std::array{handle}));
        REQUIRE(program->reset_history());
    }
    first.provider->retire_slot(slot);
    first.provider->destroy_slot(slot);
    const pulp::test::DestroyedProvider gone(std::move(first.provider));

    std::uint32_t position = 0;
    CHECK_FALSE(program->reset_history());
    CHECK_FALSE(program->recycle_when_quiescent());
    CHECK_FALSE(program->read_stream_position(position));
    // Another provider is not the one that made it.
    auto second = create();
    REQUIRE(second.provider);
    REQUIRE(second.provider->create_slot(0, bytes, bytes, slot));
    REQUIRE(second.provider->acquire_slot_buffers(slot, handle));
    CHECK_FALSE(program->prepare(*second.provider, std::array{handle}));
    CHECK(program->release());
    CHECK_FALSE(program->prepared());
    CHECK_FALSE(program->prepare(*second.provider, std::array{handle}));
    second.provider->retire_slot(slot);
    second.provider->destroy_slot(slot);
}

TEST_CASE("A Dawn convolution program is released after its provider without using it",
          "[gpu_audio][shared_io][convolution][ownership]") {
    using Provider = SharedIoArenaProvider;
    auto created = DawnSharedIoProvider::create({.storage_kind = Provider::StorageKind::Staged});
    INFO(created.reason);
    REQUIRE(created.provider);
    constexpr std::uint32_t kFft = 4;
    constexpr std::size_t kBytes = kFft * 2 * sizeof(float);
    constexpr std::array<float, kFft * 2> kSpectrum{0.25f, 0.0f, 0.25f, 0.0f,
                                                    0.25f, 0.0f, 0.25f, 0.0f};
    auto program =
        created.provider->make_convolution_program({.fft_size = kFft,
                                                    .channels = 1,
                                                    .logical_frames = 2,
                                                    .ir_length = 1,
                                                    .normalized_ir_spectrum = kSpectrum});
    REQUIRE(program);
    Provider::SlotResources slot;
    Provider::SlotBufferHandle handle;
    REQUIRE(created.provider->create_slot(0, kBytes, kBytes, slot));
    REQUIRE(created.provider->acquire_slot_buffers(slot, handle));
    REQUIRE(program->prepare(*created.provider, std::array{handle}));
    created.provider->retire_slot(slot);
    created.provider->destroy_slot(slot);
    const pulp::test::DestroyedProvider gone(std::move(created.provider));

    // Another provider refuses the program, and the rollback releases it.
    auto other = DawnSharedIoProvider::create({.storage_kind = Provider::StorageKind::Staged});
    REQUIRE(other.provider);
    SharedIoArena arena;
    CHECK_FALSE(arena.prepare(*other.provider,
                              {.slots = 1,
                               .input_bytes_per_slot = kBytes,
                               .output_bytes_per_slot = kBytes,
                               .storage_kind = Provider::StorageKind::Staged},
                              std::move(program)));
    CHECK_FALSE(arena.prepared());
    CHECK_FALSE(arena.retiring());
}
#endif

TEST_CASE("WaveNet shared spec rejects non-mono conditioning and broken layer chains",
          "[gpu_audio][shared_io][wavenet]") {
    Fixture fixture;
    fixture.layer.condition_size = 2;
    const WavenetProgramSpec condition_spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 2,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    auto result = validate_wavenet_spec(condition_spec);
    CHECK(result.error == WavenetSpecError::InvalidCondition);

    fixture.layer.condition_size = 1;
    fixture.layer.input_size = 2;
    const WavenetProgramSpec chain_spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 2,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    result = validate_wavenet_spec(chain_spec);
    CHECK(result.error == WavenetSpecError::InvalidChain);
}

TEST_CASE("WaveNet shared spec rejects zero stream instances and dilation",
          "[gpu_audio][shared_io][wavenet]") {
    Fixture fixture;
    fixture.dilations[0] = 0;
    const WavenetProgramSpec dilation_spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 2,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    auto result = validate_wavenet_spec(dilation_spec);
    CHECK(result.error == WavenetSpecError::InvalidDilation);

    fixture.dilations[0] = 1;
    const WavenetProgramSpec instance_spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 0,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    result = validate_wavenet_spec(instance_spec);
    CHECK(result.error == WavenetSpecError::InvalidShape);
}

TEST_CASE("WaveNet shared spec bounds each layer's causal reach before allocation",
          "[gpu_audio][shared_io][wavenet]") {
    // Every layer's history lives in a power-of-two ring of at least
    // reach + block columns. A model asking for more than kWavenetMaxRingColumns
    // is rejected by the validator, so no program or provider ever sizes it.
    const auto spec_with = [](Fixture& fixture, std::uint32_t dilation, std::uint32_t block) {
        fixture.dilations[1] = dilation; // kernel 2: reach == dilation
        return WavenetProgramSpec{
            .block_size = block,
            .head_scale = 1.0f,
            .stream_instances = 1,
            .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
            .weights = fixture.weights,
        };
    };
    constexpr std::uint32_t block = 64;
    const auto limit = static_cast<std::uint32_t>(kWavenetMaxRingColumns);

    Fixture at_limit;
    CHECK(validate_wavenet_spec(spec_with(at_limit, limit - block, block)).accepted());

    Fixture over_limit;
    CHECK(validate_wavenet_spec(spec_with(over_limit, limit - block + 1u, block)).error ==
          WavenetSpecError::HistoryOverflow);

    // A crafted capture whose reach is near 2^31 used to pass validation and
    // then spin the provider's ring sizing forever. Every WaveNet program and
    // provider prepare runs this validator first, so it must refuse it at once.
    // (Kept free of the Dawn program factory so the test links with GPU off.)
    Fixture crafted;
    const auto crafted_spec = spec_with(crafted, std::uint32_t{1} << 31, block);
    const auto started = std::chrono::steady_clock::now();
    CHECK(validate_wavenet_spec(crafted_spec).error == WavenetSpecError::HistoryOverflow);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
}

TEST_CASE("WaveNet shared spec rejects an array without layers",
          "[gpu_audio][shared_io][wavenet]") {
    // The first layer of array 0 starts each block's head sum on the GPU, so a
    // spec whose array has no layers must never reach a provider.
    Fixture fixture;
    fixture.layer.dilations = {};
    const WavenetProgramSpec spec{
        .block_size = 32,
        .head_scale = 1.0f,
        .stream_instances = 1,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    CHECK(validate_wavenet_spec(spec).error == WavenetSpecError::InvalidLayer);
}

TEST_CASE("WaveNet shared spec rejects invalid flags and non-mono final heads",
          "[gpu_audio][shared_io][wavenet]") {
    Fixture fixture;
    const auto validate = [&] {
        return validate_wavenet_spec({
            .block_size = 32,
            .head_scale = 1.0f,
            .stream_instances = 1,
            .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
            .weights = fixture.weights,
        });
    };

    fixture.layer.gated = 2;
    CHECK(validate().error == WavenetSpecError::InvalidLayer);

    fixture.layer.gated = 1;
    fixture.layer.head_bias = 2;
    CHECK(validate().error == WavenetSpecError::InvalidLayer);

    fixture.layer.head_bias = 1;
    fixture.layer.head_size = 2;
    CHECK(validate().error == WavenetSpecError::InvalidChain);
}

TEST_CASE("WaveNet shared spec rejects history and resource-size overflow",
          "[gpu_audio][shared_io][wavenet]") {
    const std::array<float, 1> weights{0.0f};
    const std::uint32_t dilation = 2;
    WavenetLayerSpec layer{
        .input_size = 1,
        .condition_size = 1,
        .channels = 1,
        .kernel = std::numeric_limits<std::uint32_t>::max(),
        .head_size = 1,
        .gated = 0,
        .head_bias = 0,
        .dilations = std::span<const std::uint32_t>(&dilation, 1),
    };
    const auto validate = [&] {
        return validate_wavenet_spec({
            .block_size = 32,
            .head_scale = 1.0f,
            .stream_instances = 1,
            .arrays = std::span<const WavenetLayerSpec>(&layer, 1),
            .weights = weights,
        });
    };

    CHECK(validate().error == WavenetSpecError::HistoryOverflow);

    layer.kernel = 1;
    layer.channels = 2;
    layer.head_size = std::numeric_limits<std::uint32_t>::max();
    CHECK(validate().error == WavenetSpecError::ResourceOverflow);
}

#if defined(PULP_GPU_AUDIO_WAVENET_RUNTIME)
TEST_CASE("authenticated Dawn WaveNet preserves causal history across rotating slots",
          "[gpu_audio][shared_io][wavenet]") {
    Fixture fixture;
    fixture.dilations = {1, 1};
    fixture.layer.channels = 1;
    fixture.layer.kernel = 2;
    fixture.layer.head_size = 1;
    fixture.layer.gated = 0;
    fixture.layer.head_bias = 0;
    fixture.layer.dilations = std::span<const std::uint32_t>(fixture.dilations.data(), 1);
    // rechannel=1; conv reads 0.5 * the immediately previous sample and
    // ignores the current sample; the residual path is disabled; head=1.
    fixture.weights = {1.0f, 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f};
    const WavenetProgramSpec spec{
        .block_size = 2,
        .head_scale = 1.0f,
        .stream_instances = 1,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    auto created = DawnSharedIoProvider::create({});
    INFO(created.reason);
    REQUIRE(created.provider);
    auto program = created.provider->make_wavenet_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(*created.provider,
                          {.slots = 2,
                           .input_bytes_per_slot = 2 * sizeof(float),
                           .output_bytes_per_slot = 2 * sizeof(float)},
                          std::move(program)));

    const auto submit = [&](std::uint64_t sequence, std::array<float, 2> input) {
        auto write = arena.grant_write(sequence);
        REQUIRE(write);
        std::copy(input.begin(), input.end(), reinterpret_cast<float*>(write->bytes.data()));
        REQUIRE(arena.publish_written({write->token}));
        REQUIRE(arena.submit(write->token));
    };
    const auto collect = [&](std::uint64_t sequence) {
        std::optional<SharedIoArena::OutputLease> output;
        for (int i = 0; i < 200 && !output; ++i) {
            created.provider->poll();
            arena.drain_completions();
            output = arena.acquire_output(arena.preparation_epoch(), sequence);
            if (!output)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(output);
        const auto* values = reinterpret_cast<const float*>(output->bytes.data());
        const std::array<float, 2> result{values[0], values[1]};
        const auto token = output->token;
        output.reset();
        REQUIRE(arena.release_output({token}));
        return result;
    };

    // Submit two blocks before either completes so the provider must rotate
    // physical slots while advancing one causal stream in queue order.
    submit(1, {1.0f, 2.0f});
    submit(2, {3.0f, 4.0f});
    const auto first = collect(1);
    const auto second = collect(2);
    submit(3, {5.0f, 6.0f}); // wrap to the first physical slot
    const auto third = collect(3);

    // A gap would advance the one causal state with the wrong logical block.
    // Reject it before queue submission, then prove the missing sequence can
    // still advance the stream without the rejected input contaminating it.
    auto skipped = arena.grant_write(5);
    REQUIRE(skipped);
    const std::array<float, 2> skipped_input{99.0f, 100.0f};
    std::copy(skipped_input.begin(), skipped_input.end(),
              reinterpret_cast<float*>(skipped->bytes.data()));
    REQUIRE(arena.publish_written({skipped->token}));
    CHECK_FALSE(arena.submit(skipped->token));
    submit(4, {7.0f, 8.0f});
    const auto fourth = collect(4);

    const std::array<float, 8> actual{first[0], first[1], second[0], second[1],
                                      third[0], third[1], fourth[0], fourth[1]};
    const std::array<float, 8> expected{0.0f,
                                        std::tanh(0.5f),
                                        std::tanh(1.0f),
                                        std::tanh(1.5f),
                                        std::tanh(2.0f),
                                        std::tanh(2.5f),
                                        std::tanh(3.0f),
                                        std::tanh(3.5f)};
    for (std::size_t index = 0; index < actual.size(); ++index)
        CHECK(actual[index] == Catch::Approx(expected[index]).margin(1.0e-5));
    REQUIRE(arena.release());
}

TEST_CASE("authenticated Dawn WaveNet matches a two-array multi-dilation CPU oracle",
          "[gpu_audio][shared_io][wavenet]") {
    const std::array<std::uint32_t, 2> first_dilations{1, 2};
    const std::array<std::uint32_t, 1> second_dilations{1};
    const std::array<WavenetLayerSpec, 2> arrays{{
        {.input_size = 1,
         .condition_size = 1,
         .channels = 1,
         .kernel = 2,
         .head_size = 1,
         .gated = 0,
         .head_bias = 0,
         .dilations = first_dilations},
        {.input_size = 1,
         .condition_size = 1,
         .channels = 1,
         .kernel = 2,
         .head_size = 1,
         .gated = 0,
         .head_bias = 1,
         .dilations = second_dilations},
    }};
    // array 0: rechannel; two layers of conv W+bias, mixin W, residual W+bias;
    // head W. array 1: the same with one layer and a biased head. Final scalar
    // is the serialized head scale.
    const std::vector<float> weights{
        1.0f,  0.2f, 0.4f, 0.1f,  0.05f, 0.3f,  -0.02f, -0.1f, 0.25f, -0.03f, 0.04f,  0.2f,
        0.01f, 0.7f, 0.8f, 0.15f, 0.35f, 0.02f, -0.05f, 0.1f,  0.03f, 0.6f,   -0.04f, 0.5f,
    };
    const WavenetProgramSpec spec{
        .block_size = 3,
        .head_scale = 0.5f,
        .stream_instances = 1,
        .arrays = arrays,
        .weights = weights,
    };
    REQUIRE(validate_wavenet_spec(spec).accepted());

    auto created = DawnSharedIoProvider::create({});
    INFO(created.reason);
    REQUIRE(created.provider);
    auto program = created.provider->make_wavenet_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(*created.provider,
                          {.slots = 2,
                           .input_bytes_per_slot = 3 * sizeof(float),
                           .output_bytes_per_slot = 3 * sizeof(float)},
                          std::move(program)));

    TinyReference reference;
    const std::array<std::array<float, 3>, 3> inputs{{
        {0.2f, -0.1f, 0.3f},
        {0.4f, 0.05f, -0.2f},
        {0.1f, 0.25f, -0.35f},
    }};
    std::array<std::array<float, 3>, 3> expected{};
    for (std::size_t block = 0; block < inputs.size(); ++block)
        for (std::size_t sample = 0; sample < inputs[block].size(); ++sample)
            expected[block][sample] = reference.process(inputs[block][sample]);

    const auto submit = [&](std::uint64_t sequence, const std::array<float, 3>& input) {
        auto write = arena.grant_write(sequence);
        REQUIRE(write);
        std::copy(input.begin(), input.end(), reinterpret_cast<float*>(write->bytes.data()));
        REQUIRE(arena.publish_written({write->token}));
        REQUIRE(arena.submit(write->token));
    };
    const auto collect = [&](std::uint64_t sequence) {
        std::optional<SharedIoArena::OutputLease> output;
        for (int i = 0; i < 200 && !output; ++i) {
            created.provider->poll();
            arena.drain_completions();
            output = arena.acquire_output(arena.preparation_epoch(), sequence);
            if (!output)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(output);
        const auto* values = reinterpret_cast<const float*>(output->bytes.data());
        const std::array<float, 3> result{values[0], values[1], values[2]};
        const auto token = output->token;
        output.reset();
        REQUIRE(arena.release_output({token}));
        return result;
    };

    submit(1, inputs[0]);
    submit(2, inputs[1]);
    const auto first = collect(1);
    const auto second = collect(2);
    submit(3, inputs[2]);
    const auto third = collect(3);
    const std::array<std::array<float, 3>, 3> actual{first, second, third};
    for (std::size_t block = 0; block < actual.size(); ++block)
        for (std::size_t sample = 0; sample < actual[block].size(); ++sample)
            CHECK(actual[block][sample] == Catch::Approx(expected[block][sample]).margin(1.0e-5));
    REQUIRE(arena.release());
}

TEST_CASE("authenticated Dawn WaveNet executes channel matrices and cross-array head seeding",
          "[gpu_audio][shared_io][wavenet]") {
    const std::uint32_t dilation = 1;
    const std::array<WavenetLayerSpec, 2> arrays{{
        {.input_size = 1,
         .condition_size = 1,
         .channels = 2,
         .kernel = 1,
         .head_size = 2,
         .gated = 0,
         .head_bias = 0,
         .dilations = std::span<const std::uint32_t>(&dilation, 1)},
        {.input_size = 2,
         .condition_size = 1,
         .channels = 2,
         .kernel = 1,
         .head_size = 1,
         .gated = 0,
         .head_bias = 0,
         .dilations = std::span<const std::uint32_t>(&dilation, 1)},
    }};
    const std::vector<float> weights{
        // Array 0: 2x1 rechannel; one fixed-bias activation layer; 2x2 head.
        1.0f,
        2.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.1f,
        -0.2f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        2.0f,
        3.0f,
        -1.0f,
        // Array 1: non-identity 2x2 rechannel; identity convolution; scalar head.
        0.5f,
        -0.25f,
        1.5f,
        0.75f,
        1.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        0.25f,
        -0.5f,
        2.0f,
    };
    const WavenetProgramSpec spec{
        .block_size = 3,
        .head_scale = 2.0f,
        .stream_instances = 1,
        .arrays = arrays,
        .weights = weights,
    };
    REQUIRE(validate_wavenet_spec(spec).accepted());

    auto created = DawnSharedIoProvider::create({});
    INFO(created.reason);
    REQUIRE(created.provider);
    auto program = created.provider->make_wavenet_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(*created.provider,
                          {.slots = 1,
                           .input_bytes_per_slot = 3 * sizeof(float),
                           .output_bytes_per_slot = 3 * sizeof(float)},
                          std::move(program)));

    const std::array<float, 3> input{0.2f, -0.1f, 0.3f};
    auto write = arena.grant_write(1);
    REQUIRE(write);
    std::copy(input.begin(), input.end(), reinterpret_cast<float*>(write->bytes.data()));
    REQUIRE(arena.publish_written({write->token}));
    REQUIRE(arena.submit(write->token));

    std::optional<SharedIoArena::OutputLease> output;
    for (int i = 0; i < 200 && !output; ++i) {
        created.provider->poll();
        arena.drain_completions();
        output = arena.acquire_output(arena.preparation_epoch(), 1);
        if (!output)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(output);
    const auto a0 = std::tanh(0.1f);
    const auto a1 = std::tanh(-0.2f);
    const auto seeded0 = a0 + 2.0f * a1;
    const auto seeded1 = 3.0f * a0 - a1;
    const auto* actual = reinterpret_cast<const float*>(output->bytes.data());
    for (std::size_t frame = 0; frame < input.size(); ++frame) {
        const auto array1_activation = std::tanh(3.0f * input[frame]);
        const auto expected = 2.0f * (0.25f * seeded0 - 0.5f * (seeded1 + array1_activation));
        CHECK(actual[frame] == Catch::Approx(expected).margin(1.0e-5));
    }
    const auto token = output->token;
    output.reset();
    REQUIRE(arena.release_output({token}));
    REQUIRE(arena.release());
}

TEST_CASE("authenticated Dawn WaveNet resets history at a new preparation epoch",
          "[gpu_audio][shared_io][wavenet]") {
    Fixture fixture;
    fixture.dilations = {1, 1};
    fixture.layer.channels = 1;
    fixture.layer.kernel = 2;
    fixture.layer.head_size = 1;
    fixture.layer.gated = 0;
    fixture.layer.head_bias = 0;
    fixture.layer.dilations = std::span<const std::uint32_t>(fixture.dilations.data(), 1);
    fixture.weights = {1.0f, 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f};
    const WavenetProgramSpec spec{
        .block_size = 2,
        .head_scale = 1.0f,
        .stream_instances = 1,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    auto created = DawnSharedIoProvider::create({});
    INFO(created.reason);
    REQUIRE(created.provider);

    const auto run_epoch = [&](auto program) {
        SharedIoArena arena;
        REQUIRE(arena.prepare(*created.provider,
                              {.slots = 1,
                               .input_bytes_per_slot = 2 * sizeof(float),
                               .output_bytes_per_slot = 2 * sizeof(float)},
                              std::move(program)));
        auto write = arena.grant_write(1);
        REQUIRE(write);
        const std::array<float, 2> input{1.0f, 2.0f};
        std::copy(input.begin(), input.end(), reinterpret_cast<float*>(write->bytes.data()));
        REQUIRE(arena.publish_written({write->token}));
        REQUIRE(arena.submit(write->token));
        std::optional<SharedIoArena::OutputLease> output;
        for (int i = 0; i < 200 && !output; ++i) {
            created.provider->poll();
            arena.drain_completions();
            output = arena.acquire_output(arena.preparation_epoch(), 1);
            if (!output)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(output);
        const auto* values = reinterpret_cast<const float*>(output->bytes.data());
        const std::array<float, 2> result{values[0], values[1]};
        const auto token = output->token;
        output.reset();
        REQUIRE(arena.release_output({token}));
        REQUIRE(arena.release());
        return result;
    };

    const auto first = run_epoch(created.provider->make_wavenet_program(spec));
    const auto second = run_epoch(created.provider->make_wavenet_program(spec));
    CHECK(first[0] == Catch::Approx(0.0f).margin(1.0e-5));
    CHECK(second[0] == Catch::Approx(0.0f).margin(1.0e-5));
}

TEST_CASE("authenticated Dawn WaveNet rejects sequence overflow after UINT64_MAX",
          "[gpu_audio][shared_io][wavenet]") {
    Fixture fixture;
    fixture.dilations = {1, 1};
    fixture.layer.channels = 1;
    fixture.layer.kernel = 2;
    fixture.layer.head_size = 1;
    fixture.layer.gated = 0;
    fixture.layer.head_bias = 0;
    fixture.layer.dilations = std::span<const std::uint32_t>(fixture.dilations.data(), 1);
    fixture.weights = {1.0f, 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f};
    const WavenetProgramSpec spec{
        .block_size = 2,
        .head_scale = 1.0f,
        .stream_instances = 1,
        .arrays = std::span<const WavenetLayerSpec>(&fixture.layer, 1),
        .weights = fixture.weights,
    };
    auto created = DawnSharedIoProvider::create({});
    INFO(created.reason);
    REQUIRE(created.provider);
    auto program = created.provider->make_wavenet_program(spec);
    REQUIRE(program);
    SharedIoArena arena;
    REQUIRE(arena.prepare(*created.provider,
                          {.slots = 2,
                           .input_bytes_per_slot = 2 * sizeof(float),
                           .output_bytes_per_slot = 2 * sizeof(float)},
                          std::move(program)));

    const std::array<float, 2> input{1.0f, 2.0f};
    auto write = arena.grant_write(std::numeric_limits<std::uint64_t>::max());
    REQUIRE(write);
    std::copy(input.begin(), input.end(), reinterpret_cast<float*>(write->bytes.data()));
    REQUIRE(arena.publish_written({write->token}));
    REQUIRE(arena.submit(write->token));

    auto overflow = arena.grant_write(0);
    REQUIRE(overflow);
    std::copy(input.begin(), input.end(), reinterpret_cast<float*>(overflow->bytes.data()));
    REQUIRE(arena.publish_written({overflow->token}));
    CHECK_FALSE(arena.submit(overflow->token));
    REQUIRE(arena.release());
}
#endif
