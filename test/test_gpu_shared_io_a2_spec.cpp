#include "detail/shared_io_a2_spec.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <limits>
#include <vector>

using namespace pulp::gpu_audio::detail;

namespace {
A2ProgramSpec make_spec(A2Kind kind = A2Kind::kLite) {
    static std::array<std::uint32_t, kA2LayerCount> kernels{};
    static std::array<std::uint32_t, kA2LayerCount> dilations{};
    static std::array<std::uint32_t, kA2LayerCount> offsets{};
    static std::vector<float> weights;
    const auto channels = a2_channels(kind);
    std::uint32_t offset = 1;
    constexpr std::array<std::uint32_t, kA2LayerCount> expected_dilations{
        1, 3, 7, 17, 41, 101, 239,
        1, 3, 7, 17, 41, 101, 239,
        1, 13, 1, 3, 7, 17, 41, 101, 239,
    };
    for (std::size_t layer = 0; layer < kA2LayerCount; ++layer) {
        kernels[layer] = layer == 14 || layer == 15 ? 15 : 6;
        dilations[layer] = expected_dilations[layer];
        offsets[layer] = offset;
        offset += channels * channels * kernels[layer] + channels * channels + 3 * channels;
    }
    weights.assign(a2_weight_count(kind), 0.0f);
    A2WeightOffsets weight_offsets{
        .layers = offsets,
        .head = offset,
        .scale = offset + 17 * channels,
    };
    return A2ProgramSpec{
        .kind = kind, .sample_rate = 48000, .block_size = 128,
        .kernels = kernels, .dilations = dilations, .weights = weights,
        .offsets = weight_offsets,
    };
}
}  // namespace

TEST_CASE("A2 Lite and Full specs accept their exact topology", "[gpu_audio][a2]") {
    CHECK(validate_a2_spec(make_spec(A2Kind::kLite)).accepted());
    CHECK(a2_weight_count(A2Kind::kLite) == 1871);
    CHECK(validate_a2_spec(make_spec(A2Kind::kFull)).accepted());
    CHECK(a2_weight_count(A2Kind::kFull) == 12146);
    CHECK(a2_receptive_field() == 6347);
}

TEST_CASE("A2 spec rejects topology, finite, ring and offset violations", "[gpu_audio][a2]") {
    auto spec = make_spec();
    spec.kernels[14] = 6;
    CHECK(validate_a2_spec(spec).error == A2SpecError::InvalidKernels);
    spec = make_spec();
    spec.dilations[0] = 0;
    CHECK(validate_a2_spec(spec).error == A2SpecError::InvalidDilations);
    spec = make_spec();
    std::vector<float> weights(spec.weights.begin(), spec.weights.end());
    weights[17] = std::numeric_limits<float>::infinity();
    spec.weights = weights;
    CHECK(validate_a2_spec(spec).error == A2SpecError::NonFiniteWeight);
    spec = make_spec();
    std::array<std::uint32_t, kA2LayerCount> bad_offsets{};
    bad_offsets[1] = 1;
    spec.offsets.layers = bad_offsets;
    CHECK(validate_a2_spec(spec).error == A2SpecError::InvalidOffsets);
}
