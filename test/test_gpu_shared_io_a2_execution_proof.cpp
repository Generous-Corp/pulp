#include "detail/a2_cpu_reference.hpp"
#include "detail/a2_wgsl.hpp"
#include "detail/cpu_shared_io_provider.hpp"
#include "detail/shared_io_program_session.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

using namespace pulp::gpu_audio::detail;

namespace {
A2ProgramSpec make_spec(A2Kind kind, std::vector<float>& weights,
                        std::array<std::uint32_t, kA2LayerCount>& kernels,
                        std::array<std::uint32_t, kA2LayerCount>& dilations,
                        std::array<std::uint32_t, kA2LayerCount>& offsets) {
    const auto c = a2_channels(kind);
    constexpr std::array<std::uint32_t, kA2LayerCount> ds{
        1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239};
    std::uint32_t offset = c;
    for (std::size_t i = 0; i < kA2LayerCount; ++i) {
        kernels[i] = i == 14 || i == 15 ? 15 : 6;
        dilations[i] = ds[i];
        offsets[i] = offset;
        offset += c * c * kernels[i] + c * c + 3 * c;
    }
    weights.assign(a2_weight_count(kind), 0.0f);
    for (std::size_t i = 0; i < weights.size(); ++i)
        weights[i] = 0.0001f * static_cast<float>((i % 17) + 1);
    weights[offset + 16 * c] = 0.125f;
    weights[offset + 16 * c + 1] = 0.75f;
    return {.kind = kind,
            .sample_rate = 48000,
            .block_size = 128,
            .kernels = kernels,
            .dilations = dilations,
            .weights = weights,
            .offsets = {.layers = offsets, .head = offset, .scale = offset + 16 * c + 1}};
}
} // namespace

TEST_CASE("A2 private execution proof is deterministic and causal", "[gpu_audio][a2][execution]") {
    for (const auto kind : {A2Kind::kLite, A2Kind::kFull}) {
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
        REQUIRE(validate_a2_spec(spec).accepted());
        A2CpuReference first(spec), second(spec);
        REQUIRE(first.valid());
        REQUIRE(second.valid());
        std::vector<float> input(128), output(128), repeat(128);
        for (std::size_t i = 0; i < input.size(); ++i)
            input[i] = std::sin(static_cast<float>(i) * 0.17f);
        REQUIRE(first.process(input, output));
        REQUIRE(second.process(input, repeat));
        CHECK(output == repeat);
        CHECK(std::all_of(output.begin(), output.end(),
                          [](float value) { return std::isfinite(value); }));
        CHECK(output.front() != output.back());
        first.reset();
        REQUIRE(first.process(input, repeat));
        CHECK(output == repeat);
    }
}

TEST_CASE("A2 proof carries the private WGSL execution source", "[gpu_audio][a2][execution]") {
    CHECK(kA2Wgsl.find("@compute") != std::string_view::npos);
    CHECK(kA2Wgsl.find("leaky_relu") != std::string_view::npos);
    CHECK(kA2Wgsl.find("head_weights") != std::string_view::npos);
}

TEST_CASE("A2 shader plan reserves one persistent history arena", "[gpu_audio][a2][execution]") {
    for (const auto kind : {A2Kind::kLite, A2Kind::kFull}) {
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
        const auto plan = make_a2_shader_plan(spec);
        REQUIRE(plan.has_value());
        REQUIRE(plan->params.size() == 7u + 5u * kA2LayerCount);
        CHECK(plan->params[0] == spec.block_size);
        CHECK(plan->params[1] == a2_channels(kind));
        CHECK(plan->params[3] ==
              plan->state_samples - std::bit_ceil(15u + spec.block_size) * a2_channels(kind));
        CHECK(plan->state_samples > plan->params[3]);
        CHECK(plan->params[6] == spec.offsets.scale);
    }
}

TEST_CASE("CPU provider A2 fallback preserves causal state and lifecycle",
          "[gpu_audio][a2][cpu-provider]") {
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    auto provider = std::make_unique<CpuSharedIoArenaProvider>();
    auto program = provider->make_a2_program(spec);
    REQUIRE(program);
    SharedIoProgramSession session;
    const auto bytes = std::size_t(spec.block_size) * sizeof(float);
    REQUIRE(session.prepare({std::move(provider), std::move(program)},
                            {.slots = 2,
                             .input_bytes_per_slot = bytes,
                             .output_bytes_per_slot = bytes,
                             .storage_kind = SharedIoArenaProvider::StorageKind::Staged}));

    A2CpuReference expected_reference(spec);
    REQUIRE(expected_reference.valid());
    std::vector<float> input(spec.block_size), expected(spec.block_size), actual(spec.block_size);
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i] = std::sin(static_cast<float>(i) * 0.11f);

    for (std::uint64_t sequence = 0; sequence < 3; ++sequence) {
        auto lease = session.acquire_input(sequence, 0);
        REQUIRE(lease);
        std::memcpy(lease->bytes.data(), input.data(), bytes);
        REQUIRE(expected_reference.process(input, expected));
        REQUIRE(session.submit(SharedIoProgramSession::SubmitToken::admit(lease->token)));
        session.service(sequence + 1);
        const auto completion = session.pop_completion();
        REQUIRE(completion);
        REQUIRE(completion->status == SharedIoArena::CompletionStatus::RetiredSuccess);
        auto output = session.acquire_output(*completion);
        REQUIRE(output);
        std::memcpy(actual.data(), output->bytes.data(), bytes);
        CHECK(actual == expected);
        REQUIRE(session.release_output({output->token}));
    }
    REQUIRE(session.release());
}
