#pragma once

#include <cstdint>
#include <string_view>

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

} // namespace pulp::gpu_audio
