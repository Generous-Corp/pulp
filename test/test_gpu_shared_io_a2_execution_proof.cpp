#include "detail/a2_cpu_reference.hpp"
#include "detail/a2_wgsl.hpp"
#include "support/a2_golden_vectors.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <string>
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

TEST_CASE("A2 CPU instances produce repeatable output after reset", "[gpu_audio][a2][execution]") {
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

TEST_CASE("A2 CPU proof matches immutable independent golden vectors",
          "[gpu_audio][a2][execution][golden]") {
    using namespace pulp::test::a2_golden;
    std::vector<float> weights;
    std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
    const auto spec = make_spec(A2Kind::kLite, weights, kernels, dilations, offsets);
    REQUIRE(spec.block_size == kFrames);
    REQUIRE(spec.sample_rate == 48000);
    A2CpuReference reference(spec);
    REQUIRE(reference.valid());
    const auto input = make_input();
    for (std::size_t block = 0; block < kExpected.size(); ++block) {
        std::array<float, kFrames> output{};
        REQUIRE(reference.process(input, output));
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            CAPTURE(block, frame);
            CHECK(output[frame] == Catch::Approx(kExpected[block][frame]).margin(kMargin));
        }
    }
}

TEST_CASE("A2 oldest tap crosses a block only in the owning stream",
          "[gpu_audio][a2][execution][golden]") {
    using namespace pulp::test::a2_golden::layer0;
    for (const auto kind : {A2Kind::kLite, A2Kind::kFull}) {
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        const auto spec = make_spec(kind, weights, kernels, dilations, offsets);
        set_weights(weights, offsets.front(), spec.offsets.head);
        A2CpuReference stream(spec), peer(spec);
        Block out{};
        REQUIRE(stream.process(kInput, out));
        CHECK(out == kSilence);
        REQUIRE(peer.process(kSilence, out));
        CHECK(out == kSilence);
        REQUIRE(stream.process(kSilence, out));
        CHECK(out == kContinuation);
        REQUIRE(stream.process(kInput, out));
        stream.reset();
        REQUIRE(stream.process(kSilence, out));
        CHECK(out == kSilence);
    }
}

TEST_CASE("A2 shader specialization and history layout agree with the model",
          "[gpu_audio][a2][execution]") {
    for (const auto kind : {A2Kind::kLite, A2Kind::kFull}) {
        std::vector<float> weights;
        std::array<std::uint32_t, kA2LayerCount> kernels{}, dilations{}, offsets{};
        auto spec = make_spec(kind, weights, kernels, dilations, offsets);
        const auto channels = a2_channels(kind);
        auto invalid = spec;
        invalid.block_size = 0;
        CHECK(a2_shader_source(invalid).empty());
        invalid = spec;
        invalid.weights = {};
        CHECK(a2_shader_source(invalid).empty());
        for (const auto frames : {32u, 64u, 65u, 128u, 256u, 512u, 1024u}) {
            CAPTURE(channels, frames);
            spec.block_size = frames;
            const auto source = a2_shader_source(spec);
            CHECK(source.starts_with("const c: u32 = " + std::to_string(channels) +
                                     "u; const frames: u32 = " + std::to_string(frames) + "u;"));
            CHECK(source.ends_with(kA2Wgsl));
            CHECK(source.find("const tile_size: u32 = 64u;") != std::string::npos);
            const auto plan = make_a2_shader_plan(spec);
            REQUIRE(plan.has_value());
            const auto& p = plan->params;
            REQUIRE(p.size() == 7u + 5u * kA2LayerCount);
            CHECK(p[0] == frames);
            CHECK(p[1] == channels);
            CHECK(p[2] == 0u);
            CHECK(p[5] == spec.offsets.head);
            CHECK(p[6] == spec.offsets.scale);
            std::uint32_t next = 0;
            for (std::size_t layer = 0; layer < kA2LayerCount; ++layer) {
                CAPTURE(layer);
                const auto i = 7u + 5u * layer;
                CHECK(p[i] == kernels[layer]);
                CHECK(p[i + 1] == dilations[layer]);
                CHECK(p[i + 2] == offsets[layer]);
                CHECK(p[i + 3] == next);
                const auto columns = p[i + 4] + 1u;
                CHECK(std::has_single_bit(columns));
                CHECK(columns == std::bit_ceil(frames + (kernels[layer] - 1u) * dilations[layer]));
                next += columns * channels;
            }
            CHECK(p[3] == next);
            CHECK(std::has_single_bit(p[4] + 1u));
            CHECK(p[4] + 1u == std::bit_ceil(frames + 15u));
            CHECK(plan->state_samples == next + (p[4] + 1u) * channels);
        }
    }
}
