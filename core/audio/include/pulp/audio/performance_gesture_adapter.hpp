#pragma once

#include "performance_gesture.hpp"

#include <string_view>

namespace pulp::audio {

/// Maps stable host, Forge, or imported-UI control identities into the shared
/// physical-performance gesture. Unknown controls are ignored deliberately so
/// a profile can be extended without changing older consumers.
class PerformanceGestureAdapter final {
  public:
    constexpr PerformanceGestureAdapter() noexcept = default;

    constexpr PerformanceGesture apply(std::string_view control_id, float normalized_value,
                                       PerformanceGesture gesture = {}) const noexcept {
        const auto value = normalized_value < 0.0f   ? 0.0f
                           : normalized_value > 1.0f ? 1.0f
                                                     : normalized_value;
        if (control_id == "bow-pressure" || control_id == "pressure")
            gesture.pressure = value;
        else if (control_id == "bow-position" || control_id == "position")
            gesture.position = value;
        else if (control_id == "bow-speed" || control_id == "speed")
            gesture.speed = value;
        gesture.clamp();
        return gesture;
    }
};

} // namespace pulp::audio
