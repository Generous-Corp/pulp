#pragma once

#include "a2_golden_vectors.hpp"
#include "detail/a2_cpu_reference.hpp"
#include "detail/shared_io_a2_spec.hpp"

#include <catch2/catch_test_macros.hpp>
#include <pulp/gpu_audio/gpu_a2.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace pulp::test::a2_parity {

inline constexpr std::uint32_t kFrames = 64;
using Block = std::array<float, kFrames>;

inline constexpr std::array<std::uint32_t, gpu_audio::detail::kA2LayerCount> kKernels{
    6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 15, 15, 6, 6, 6, 6, 6, 6, 6};
inline constexpr std::array<std::uint32_t, gpu_audio::detail::kA2LayerCount> kDilations{
    1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239};

inline float max_error(const Block& actual, const Block& expected) {
    float peak = 0.0f;
    for (std::size_t i = 0; i < kFrames; ++i) {
        const float error = std::abs(actual[i] - expected[i]);
        if (!std::isfinite(error))
            FAIL("non-finite A2 error at frame " << i);
        peak = std::max(peak, error);
    }
    return peak;
}

template <std::size_t Blocks> struct Fixture {
    static_assert(Blocks >= 3 && Blocks <= 8);
    std::vector<float> weights;
    std::array<std::uint32_t, kKernels.size()> offsets{};
    std::array<Block, Blocks> inputs{}, expected{};

    gpu_audio::detail::A2ProgramSpec prepare(gpu_audio::GpuA2Kind kind, bool isolated) {
        const bool lite = kind == gpu_audio::GpuA2Kind::Lite;
        const auto channels = lite ? 3u : 8u;
        std::uint32_t head = channels;
        for (std::size_t layer = 0; layer < kKernels.size(); ++layer) {
            offsets[layer] = head;
            head += channels * channels * kKernels[layer] + channels * channels + 3u * channels;
        }
        weights.resize(gpu_audio::gpu_a2_weight_count(kind));
        REQUIRE(weights.size() == head + 16u * channels + 2u);
        if (isolated) {
            a2_golden::layer0::set_weights(weights, offsets[0], head);
        } else {
            for (std::size_t i = 0; i < weights.size(); ++i) {
                const auto pattern = static_cast<int>((i * 17u + 5u) % 29u) - 14;
                weights[i] = 0.000035f * static_cast<float>(pattern);
            }
            // Keep the dense network, with a strong path through both history rings.
            weights[0] = weights[offsets[0]] = weights[head + 15] = 1.0f;
            weights[head] = 0.25f;
            weights[head + 16u * channels] = 0.013f;
            weights.back() = 0.75f;
        }
        const gpu_audio::detail::A2ProgramSpec spec{
            .kind = lite ? gpu_audio::detail::A2Kind::kLite : gpu_audio::detail::A2Kind::kFull,
            .sample_rate = 48'000,
            .block_size = kFrames,
            .kernels = kKernels,
            .dilations = kDilations,
            .weights = weights,
            .offsets = {.layers = offsets, .head = head, .scale = head + 16u * channels + 1u}};
        gpu_audio::detail::A2CpuReference reference(spec);
        REQUIRE(reference.valid());
        for (std::size_t b = 0; b < Blocks; ++b) {
            auto& x = inputs[b];
            for (std::size_t i = 0; i < kFrames; ++i)
                x[i] = 0.17f + 0.003f * static_cast<float>((i * 7 + b * 11) % 19) +
                       0.08f * std::sin(0.13f * static_cast<float>(i + b * kFrames));
            // Unique markers arrive at frame 5 here and frame 0 of the next block.
            x[0] = 0.125f * static_cast<float>(b + 1);
            x[kFrames - 5] = 1.125f - x[0];
            if (isolated) {
                // For nonnegative input the isolated tap is exactly y[t] = x[t - 5].
                if (b != 0)
                    std::copy_n(inputs[b - 1].end() - 5, 5, expected[b].begin());
                std::copy_n(x.begin(), kFrames - 5, expected[b].begin() + 5);
            } else {
                REQUIRE(reference.process(x, expected[b]));
            }
        }
        return spec;
    }

    // Each run starts a new history and returns only the blocks actually delivered.
    template <typename Run>
    void check_parity(const gpu_audio::detail::A2ProgramSpec& spec, float tolerance,
                      Run run) const {
        const auto [low, high] = std::minmax_element(expected[1].begin(), expected[1].end());
        REQUIRE(*high - *low > 0.05f);
        const auto valid = run(inputs);
        REQUIRE(valid.size() >= 3);
        for (std::size_t b = 0; b < valid.size(); ++b) {
            CAPTURE(b);
            CHECK(max_error(valid[b], expected[b]) <= tolerance);
        }
        check_controls(spec, valid[1]);

        const auto check = [&](const char* fault, std::span<const Block> sequence,
                               std::size_t target) {
            CAPTURE(fault);
            gpu_audio::detail::A2CpuReference oracle(spec);
            const auto actual = run(sequence);
            REQUIRE(actual.size() > target);
            Block reference{};
            for (std::size_t b = 0; b < actual.size(); ++b) {
                CAPTURE(b);
                REQUIRE(oracle.process(sequence[b], reference));
                CHECK(max_error(actual[b], reference) <= tolerance);
            }
            CHECK(max_error(actual[target], valid[1]) > 0.05f);
        };
        auto modified = inputs;
        modified[1] = {};
        check("zero B", modified, 1);
        modified = inputs;
        std::swap(modified[1], modified[2]);
        check("swap B and C", modified, 1);
        const std::span<const Block> stream(inputs);
        // Prime with A, then restart so B has no history.
        const auto prefix = run(stream.first(1));
        if (!prefix.empty())
            CHECK(max_error(prefix.front(), expected[0]) <= tolerance);
        check("erase history", stream.subspan(1), 0);
    }

    // The second block must reject each fault by at least 250 times the wider margin.
    void check_controls(const gpu_audio::detail::A2ProgramSpec& spec,
                        const Block& delivered) const {
        gpu_audio::detail::A2CpuReference control(spec);
        Block wrong{};
        const auto after_first = [&](const Block& next) {
            control.reset();
            REQUIRE(control.process(inputs[0], wrong));
            REQUIRE(control.process(next, wrong));
        };
        after_first(Block{}); // A, silence instead of B
        const float dropped = max_error(delivered, wrong);
        CHECK(dropped > 0.05f);
        after_first(inputs[2]); // A, C, B first diverges at C
        const float reordered = max_error(delivered, wrong);
        CHECK(reordered > 0.05f);
        control.reset();
        REQUIRE(control.process(inputs[1], wrong));
        const float erased = max_error(delivered, wrong);
        CHECK(erased > 0.05f);
    }
};

} // namespace pulp::test::a2_parity
