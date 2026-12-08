#pragma once

#include <pulp/audio/buffer.hpp>
#include <pulp/playback/transport.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>

namespace pulp::playback {

struct ClickSchedule {
    /// Denominator beats with a downbeat at each bar origin. The map is borrowed
    /// for the invocation. A null map selects the legacy fixed grid at tick zero.
    const timebase::CompiledMeterMap* meter_map = nullptr;
    timebase::TickDuration fixed_interval{timebase::kTicksPerQuarter};
    /// Optional half-open window on the transport's timeline sample cursor.
    /// For count-in only, start the transport at or before the first click and
    /// set end to the performance start. Leave both unset for a continuous click.
    std::optional<timebase::SamplePosition> start;
    std::optional<timebase::SamplePosition> end;
};

struct ScheduledClick {
    timebase::TickPosition tick;
    std::uint32_t sample_offset;
    bool accented;
};

namespace detail {

inline std::optional<std::int64_t> first_click_tick(long double host_tick) noexcept {
    const auto limit = std::ldexp(1.0L, 63);
    if (host_tick >= limit)
        return std::nullopt;
    const auto ceiled = std::ceil(host_tick);
    if (ceiled >= limit)
        return std::nullopt;
    return ceiled <= -limit ? std::numeric_limits<std::int64_t>::min()
                            : static_cast<std::int64_t>(ceiled);
}

inline std::int64_t first_tick_at_sample(const timebase::CompiledTempoMap& tempo_map,
                                         timebase::SamplePosition sample) noexcept {
    // Several ticks may round to the same sample. Inverting to a canonical
    // tick could skip an onset at a block boundary, so search the forward map.
    auto lo = std::numeric_limits<std::int64_t>::min();
    auto hi = std::numeric_limits<std::int64_t>::max();
    while (lo < hi) {
        const auto mid = std::midpoint(lo, hi);
        if (tempo_map.ticks_to_samples({mid}) < sample)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

} // namespace detail

/// Visits onsets in output order without allocating. The visitor runs on the
/// caller's thread and must be callback-safe when used in realtime. Coincident
/// beats are visited individually. Fixed-grid mode preserves capture's tick
/// bounds and unaccented level for existing callers.
template <typename Visitor>
void for_each_scheduled_click(const TransportSnapshot& transport, const ClickSchedule& schedule,
                              Visitor&& visit) noexcept {
    if (!transport.is_playing || !valid_transport_ranges(transport) ||
        (schedule.meter_map == nullptr && schedule.fixed_interval.value <= 0) ||
        (schedule.start && schedule.end && *schedule.start >= *schedule.end))
        return;

    constexpr auto kMaxTick = std::numeric_limits<std::int64_t>::max();
    const auto& tempo_map = *transport.tempo_map;
    for (std::uint8_t index = 0; index < transport.range_count; ++index) {
        const auto& range = transport.ranges[index];
        if (range.host_beat_mapping && !range.has_precise_host_ticks)
            continue;
        if (schedule.end && range.timeline_sample_start >= *schedule.end)
            continue;

        auto first = std::optional{range.timeline_tick_start.value};
        if (range.host_beat_mapping)
            first = detail::first_click_tick(range.host_tick_start);
        else if (schedule.meter_map != nullptr)
            first = detail::first_tick_at_sample(
                tempo_map, std::max(range.timeline_sample_start,
                                    schedule.start.value_or(range.timeline_sample_start)));

        if (!first)
            continue;
        auto tick = *first;
        for (;;) {
            auto interval = schedule.fixed_interval.value;
            auto position_in_grid = tick;
            if (schedule.meter_map != nullptr) {
                const auto meter = schedule.meter_map->meter_at_tick({tick});
                interval = 4 * timebase::kTicksPerQuarter / meter.denominator;
                position_in_grid = schedule.meter_map->tick_to_bar({tick}).tick_in_bar.value;
            }

            const auto remainder = position_in_grid % interval;
            if (remainder != 0) {
                const auto advance = remainder < 0 ? -remainder : interval - remainder;
                if (tick > kMaxTick - advance)
                    break;
                tick += advance;
                // The next grid point can be the first beat of a new meter.
                continue;
            }

            std::uint64_t offset = 0;
            timebase::SamplePosition sample;
            if (range.host_beat_mapping) {
                std::uint32_t mapped_offset = 0;
                if (!host_mapped_output_offset_for_tick(range, {tick}, mapped_offset) ||
                    range.timeline_sample_start.value > kMaxTick - mapped_offset)
                    break;
                offset = mapped_offset;
                sample = {range.timeline_sample_start.value + mapped_offset};
            } else {
                if (schedule.meter_map == nullptr && tick >= range.timeline_tick_end.value)
                    break;
                sample = tempo_map.ticks_to_samples({tick});
                if (sample >= range.timeline_sample_start)
                    offset = static_cast<std::uint64_t>(sample.value) -
                             static_cast<std::uint64_t>(range.timeline_sample_start.value);
            }

            if (offset >= range.frame_count || (schedule.end && sample >= *schedule.end))
                break;
            if (sample >= range.timeline_sample_start &&
                (!schedule.start || sample >= *schedule.start)) {
                visit(ScheduledClick{
                    .tick = {tick},
                    .sample_offset = range.sample_offset + static_cast<std::uint32_t>(offset),
                    .accented = schedule.meter_map != nullptr && position_in_grid == 0,
                });
            }
            if (tick > kMaxTick - interval)
                break;
            tick += interval;
        }
    }
}

struct ClickMonitorRoute {
    std::uint32_t output_channel = 0;
    float beat_level = 0.25f;
    float accent_level = 0.5f;
};

/// Adds a one-sample impulse per click to one live monitor output. Call on the
/// device/monitor path after program audio has been produced. Bounce consumers
/// receive program audio upstream of this overlay.
inline void render_monitor_click(audio::BufferView<float>& monitor,
                                 const TransportSnapshot& transport, const ClickSchedule& schedule,
                                 const ClickMonitorRoute& route) noexcept {
    if (route.output_channel >= monitor.num_channels() ||
        monitor.num_samples() < transport.frame_count || !std::isfinite(route.beat_level) ||
        !std::isfinite(route.accent_level))
        return;

    for_each_scheduled_click(transport, schedule, [&](ScheduledClick click) noexcept {
        monitor.channel(route.output_channel)[click.sample_offset] +=
            click.accented ? route.accent_level : route.beat_level;
    });
}

} // namespace pulp::playback
