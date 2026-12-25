#pragma once

#include <cstdint>
#include <string_view>

#include <pulp/gpu_audio/gpu_wavenet.hpp>

namespace pulp::gpu_audio {

/// Backend-neutral answer for whether a model may use the selected GPU path.
/// Products can render reason_code and keep display text in their own UX.
enum class GpuModelEligibilityReason : std::uint8_t {
    None = 0,
    NoModel,
    UnsupportedFamily,
    UnsupportedShape,
    UnsupportedSampleRate,
    UnsupportedBlockSize,
    UnsupportedRouting,
    BackendUnavailable,
};

struct GpuModelEligibility {
    bool eligible = false;
    GpuModelEligibilityReason reason = GpuModelEligibilityReason::NoModel;
    std::uint32_t latency_samples = 0;
    bool cpu_fallback_available = false;

    constexpr bool accepted() const noexcept {
        return eligible && reason == GpuModelEligibilityReason::None;
    }
};

constexpr std::string_view
gpu_model_eligibility_reason_name(GpuModelEligibilityReason reason) noexcept {
    switch (reason) {
    case GpuModelEligibilityReason::None:
        return "none";
    case GpuModelEligibilityReason::NoModel:
        return "no_model";
    case GpuModelEligibilityReason::UnsupportedFamily:
        return "model_family_unsupported";
    case GpuModelEligibilityReason::UnsupportedShape:
        return "model_shape_unsupported";
    case GpuModelEligibilityReason::UnsupportedSampleRate:
        return "sample_rate_unsupported";
    case GpuModelEligibilityReason::UnsupportedBlockSize:
        return "block_size_unsupported";
    case GpuModelEligibilityReason::UnsupportedRouting:
        return "routing_unsupported";
    case GpuModelEligibilityReason::BackendUnavailable:
        return "backend_unavailable";
    }
    return "unknown";
}

/// Converts the public WaveNet descriptor validation into the model-neutral
/// capability result consumed by product UX and host policy. This policy is
/// deliberately limited to the currently qualified 48 kHz, single-stream
/// path. Products keep their CPU path available when it returns false.
constexpr GpuModelEligibility
evaluate_gpu_wavenet_eligibility(const GpuWaveNetDescriptor& descriptor,
                                 std::uint32_t latency_samples = 0,
                                 bool cpu_fallback_available = false) noexcept {
    if (descriptor.layers.empty())
        return {false, GpuModelEligibilityReason::NoModel, 0, cpu_fallback_available};
    if (descriptor.sample_rate != 48'000)
        return {false, GpuModelEligibilityReason::UnsupportedSampleRate, 0, cpu_fallback_available};
    if (descriptor.stream_instances != 1)
        return {false, GpuModelEligibilityReason::UnsupportedRouting, 0, cpu_fallback_available};
    if (descriptor.block_size == 0)
        return {false, GpuModelEligibilityReason::UnsupportedBlockSize, 0, cpu_fallback_available};

    const auto validation = validate_gpu_wavenet_descriptor(descriptor);
    if (!validation.accepted()) {
        return {false, GpuModelEligibilityReason::UnsupportedShape, 0, cpu_fallback_available};
    }
    return {true, GpuModelEligibilityReason::None, latency_samples, cpu_fallback_available};
}

} // namespace pulp::gpu_audio
