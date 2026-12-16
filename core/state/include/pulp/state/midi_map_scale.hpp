#pragma once

/// @file midi_map_scale.hpp
/// The normalized output window a controller sweep is mapped onto.

#include <cstdint>

namespace pulp::state {

/// Normalized [0, 1] output window a CC sweep is mapped onto. `min > max`
/// inverts. Defaults to the full range, i.e. an identity CC → normalized map.
struct MidiMapScale {
    float min = 0.0f;
    float max = 1.0f;

    /// Map a raw 7-bit CC value onto this window. The result is always within
    /// [0, 1]: `min` and `max` are public fields, so both endpoints are clamped
    /// there at apply time rather than trusted.
    float apply(uint8_t value) const {
        return apply_normalized(value / 127.0f);
    }

    /// Map a normalized controller position (0..1, any resolution) onto this
    /// window. A position outside [0, 1] is clamped, and a NaN reads as 0.
    float apply_normalized(float position) const {
        const float lo = clamp01(min);
        const float hi = clamp01(max);
        return lo + clamp01(position) * (hi - lo);
    }

  private:
    // NaN fails both comparisons and lands on 0.
    static constexpr float clamp01(float x) {
        return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f;
    }

  public:
    friend constexpr bool operator==(const MidiMapScale&, const MidiMapScale&) = default;
};

} // namespace pulp::state
