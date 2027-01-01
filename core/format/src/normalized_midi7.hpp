#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace pulp::format::detail {

// Zero means note-off in MIDI 1.0, so callers use a minimum of one for note-ons.
inline std::uint8_t normalized_to_midi7(double value, std::uint8_t minimum = 0) noexcept {
    if (!std::isfinite(value))
        return minimum;
    const auto rounded = std::lround(std::clamp(value, 0.0, 1.0) * 127.0);
    return static_cast<std::uint8_t>(std::max(rounded, static_cast<long>(minimum)));
}

} // namespace pulp::format::detail
