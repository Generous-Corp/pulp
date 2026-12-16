#pragma once

#include <pulp/playback/transport.hpp>

#include <algorithm>

namespace pulp::playback::detail {

// Continuous readers follow the sample clock across a fractional loop cut.
// The event window remains separate so carried MIDI/events keep their ownership.
inline long double host_sample_tick(const TransportRange& range,
                                    std::uint32_t output_offset) noexcept {
    const auto frame = std::min(output_offset, range.frame_count);
    if (range.host_ticks_per_frame > 0.0)
        return static_cast<long double>(range.host_sample_tick_start) +
               static_cast<long double>(frame) * range.host_ticks_per_frame;
    const auto start = range.has_precise_host_ticks
                           ? static_cast<long double>(range.host_tick_start)
                           : static_cast<long double>(range.timeline_tick_start.value);
    const auto end = range.has_precise_host_ticks
                         ? static_cast<long double>(range.host_tick_end)
                         : static_cast<long double>(range.timeline_tick_end.value);
    return range.frame_count == 0
               ? start
               : start + (end - start) * (static_cast<long double>(frame) / range.frame_count);
}

} // namespace pulp::playback::detail
