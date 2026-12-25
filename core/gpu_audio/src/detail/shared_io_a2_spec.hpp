#pragma once

// Private, execution-independent A2 model contract.  This validates the
// serialized topology before a future provider allocates rings or bindings.

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace pulp::gpu_audio::detail {

enum class A2Kind : std::uint8_t { kLite, kFull };

struct A2WeightOffsets {
    std::span<const std::uint32_t> layers;
    std::uint32_t head = 0;
    std::uint32_t scale = 0;
};

struct A2ProgramSpec {
    A2Kind kind = A2Kind::kLite;
    std::uint32_t sample_rate = 0;
    std::uint32_t block_size = 0;
    std::span<const std::uint32_t> kernels;
    std::span<const std::uint32_t> dilations;
    std::span<const float> weights;
    A2WeightOffsets offsets;
};

enum class A2SpecError : std::uint8_t {
    None,
    InvalidShape,
    InvalidRate,
    InvalidKernels,
    InvalidDilations,
    InvalidWeights,
    NonFiniteWeight,
    InvalidOffsets,
    ResourceOverflow,
};

struct A2SpecValidation {
    A2SpecError error = A2SpecError::None;
    constexpr bool accepted() const noexcept {
        return error == A2SpecError::None;
    }
};

inline constexpr std::size_t kA2LayerCount = 23;
inline constexpr std::uint32_t kA2LiteChannels = 3;
inline constexpr std::uint32_t kA2FullChannels = 8;
inline constexpr std::size_t kA2MaxRingColumns = std::size_t{1} << 20;

constexpr std::uint32_t a2_channels(A2Kind kind) noexcept {
    return kind == A2Kind::kLite ? kA2LiteChannels : kA2FullChannels;
}

constexpr std::size_t a2_weight_count(A2Kind kind) noexcept {
    const auto channels = a2_channels(kind);
    return 179u * channels * channels + 86u * channels + 2u;
}

constexpr std::uint32_t a2_receptive_field() noexcept {
    return 6347;
}

inline A2SpecValidation validate_a2_spec(const A2ProgramSpec& spec) noexcept {
    if (spec.kind != A2Kind::kLite && spec.kind != A2Kind::kFull)
        return {A2SpecError::InvalidShape};
    const auto channels = a2_channels(spec.kind);
    if (spec.sample_rate != 48000)
        return {A2SpecError::InvalidRate};
    if (spec.block_size == 0 || spec.kernels.size() != kA2LayerCount ||
        spec.dilations.size() != kA2LayerCount || spec.offsets.layers.size() != kA2LayerCount)
        return {A2SpecError::InvalidShape};
    if (spec.weights.size() != a2_weight_count(spec.kind))
        return {A2SpecError::InvalidWeights};

    for (const auto weight : spec.weights)
        if (!std::isfinite(weight))
            return {A2SpecError::NonFiniteWeight};

    // Mono input projection has one weight per output channel.
    std::uint64_t expected_offset = channels;
    for (std::size_t layer = 0; layer < kA2LayerCount; ++layer) {
        const auto kernel = spec.kernels[layer];
        const auto dilation = spec.dilations[layer];
        constexpr std::array<std::uint32_t, kA2LayerCount> expected_dilations{
            1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239,
        };
        if ((layer == 14 || layer == 15) ? kernel != 15 : kernel != 6)
            return {A2SpecError::InvalidKernels};
        if (dilation != expected_dilations[layer] ||
            static_cast<std::uint64_t>(kernel - 1) * dilation + spec.block_size >=
                kA2MaxRingColumns)
            return {A2SpecError::InvalidDilations};
        if (spec.offsets.layers[layer] != expected_offset)
            return {A2SpecError::InvalidOffsets};
        expected_offset += static_cast<std::uint64_t>(channels) * channels * kernel +
                           static_cast<std::uint64_t>(channels) * channels + 3u * channels;
        if (expected_offset > std::numeric_limits<std::uint32_t>::max())
            return {A2SpecError::ResourceOverflow};
    }
    if (spec.offsets.head != expected_offset ||
        spec.offsets.scale != expected_offset + 16u * channels + 1u ||
        spec.offsets.scale + 1u != spec.weights.size())
        return {A2SpecError::InvalidOffsets};
    return {};
}

} // namespace pulp::gpu_audio::detail
