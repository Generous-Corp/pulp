#pragma once

// Shape-only contract for the future provider-owned WaveNet program.  This
// header deliberately contains no Dawn types or handles.  It is useful to
// validate model metadata before a provider allocates any pipeline, history,
// or slot resources.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace pulp::gpu_audio::detail {

struct WavenetLayerSpec {
    std::uint32_t input_size = 0;
    std::uint32_t condition_size = 0;
    std::uint32_t channels = 0;
    std::uint32_t kernel = 0;
    std::uint32_t head_size = 0;
    std::uint32_t gated = 0;
    std::uint32_t head_bias = 0;
    std::span<const std::uint32_t> dilations;
};

struct WavenetProgramSpec {
    std::uint32_t block_size = 0;
    float head_scale = 1.0f;
    std::uint32_t stream_instances = 0;
    std::span<const WavenetLayerSpec> arrays;
    std::span<const float> weights;
    bool nam_manifest = false;
};

// Causal history needed by one dilated layer. Providers use this shape-only
// calculation to size each activation independently.
constexpr std::uint32_t wavenet_causal_pad(std::uint32_t kernel, std::uint32_t dilation) noexcept {
    return kernel == 0
               ? 0
               : static_cast<std::uint32_t>((static_cast<std::uint64_t>(kernel) - 1u) * dilation);
}

// Largest causal reach plus one block a WaveNet layer may carry: the GPU keeps
// each layer's history in a power-of-two ring of at least `reach + block`
// columns, so this bounds every ring at 2^20 columns (about 22 s at 48 kHz,
// three orders of magnitude past any published capture). A spec beyond it is
// rejected before anything is allocated.
inline constexpr std::uint64_t kWavenetMaxRingColumns = std::uint64_t{1} << 20;

enum class WavenetSpecError : std::uint8_t {
    None,
    InvalidShape,
    MissingArrays,
    MissingWeights,
    InvalidLayer,
    InvalidCondition,
    InvalidChain,
    InvalidDilation,
    HistoryOverflow,
    WeightBlobMismatch,
    ResourceOverflow,
    InvalidScale,
};

struct WavenetSpecValidation {
    WavenetSpecError error = WavenetSpecError::None;

    constexpr bool accepted() const noexcept {
        return error == WavenetSpecError::None;
    }
};

// Mirrors the flat weight order consumed by render::GpuCompute's WaveNet
// primitive.  No resource is allocated and no provider is touched here.
constexpr WavenetSpecValidation validate_wavenet_spec(const WavenetProgramSpec& spec) noexcept {
    if (spec.block_size == 0 || spec.stream_instances == 0)
        return {WavenetSpecError::InvalidShape};
    if (spec.arrays.empty())
        return {WavenetSpecError::MissingArrays};
    if (spec.weights.empty())
        return {WavenetSpecError::MissingWeights};

    std::uint64_t required = 0;
    for (std::size_t a = 0; a < spec.arrays.size(); ++a) {
        const auto& layer = spec.arrays[a];
        if (layer.channels == 0 || layer.channels > 64 || layer.kernel == 0 ||
            layer.head_size == 0 || layer.dilations.empty() || layer.gated > 1 ||
            layer.head_bias > 1)
            return {WavenetSpecError::InvalidLayer};
        if (layer.condition_size != 1)
            return {WavenetSpecError::InvalidCondition};
        const auto expected_input = a == 0 ? 1u : spec.arrays[a - 1].channels;
        if (layer.input_size != expected_input ||
            (a > 0 && spec.arrays[a - 1].head_size != layer.channels))
            return {WavenetSpecError::InvalidChain};

        const auto z = layer.gated != 0 ? 2ull * layer.channels : layer.channels;
        required += static_cast<std::uint64_t>(layer.channels) * layer.input_size;
        if (required > std::numeric_limits<std::uint32_t>::max())
            return {WavenetSpecError::ResourceOverflow};
        for (const auto dilation : layer.dilations) {
            if (dilation == 0)
                return {WavenetSpecError::InvalidDilation};
            const auto reach = static_cast<std::uint64_t>(layer.kernel - 1u) * dilation;
            if (reach + spec.block_size > kWavenetMaxRingColumns)
                return {WavenetSpecError::HistoryOverflow};
            required += z * layer.channels * layer.kernel + z + z * layer.condition_size +
                        static_cast<std::uint64_t>(layer.channels) * layer.channels +
                        layer.channels;
            if (required > std::numeric_limits<std::uint32_t>::max())
                return {WavenetSpecError::ResourceOverflow};
        }
        required += static_cast<std::uint64_t>(layer.head_size) * layer.channels;
        if (layer.head_bias != 0)
            required += layer.head_size;
        if (required >= std::numeric_limits<std::uint32_t>::max())
            return {WavenetSpecError::ResourceOverflow};
    }
    if (spec.arrays.back().head_size != 1)
        return {WavenetSpecError::InvalidChain};
    ++required; // trailing head_scale
    if (required != spec.weights.size())
        return {WavenetSpecError::WeightBlobMismatch};
    if (!std::isfinite(spec.head_scale) || !std::isfinite(spec.weights.back()) ||
        spec.weights.back() != spec.head_scale)
        return {WavenetSpecError::InvalidScale};
    return {};
}

} // namespace pulp::gpu_audio::detail
