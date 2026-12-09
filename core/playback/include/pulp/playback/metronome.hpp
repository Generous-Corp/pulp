#pragma once

#include <pulp/audio/buffer.hpp>
#include <pulp/playback/transport.hpp>
#include <pulp/timebase/compiled_meter_map.hpp>
#include <pulp/timebase/compiled_tempo_map.hpp>
#include <pulp/timebase/rational_time.hpp>
#include <pulp/timebase/tick.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <optional>

namespace pulp::playback {

struct ClickSchedule {
    /// Denominator beats with a downbeat at each bar origin. The map is borrowed
    /// for the invocation and owns click timing regardless of the snapshot's
    /// meter or MasterTransport::set_meter(). A null map selects the legacy
    /// fixed grid at tick zero.
    const timebase::CompiledMeterMap* meter_map = nullptr;
    timebase::TickDuration fixed_interval{timebase::kTicksPerQuarter};
    /// Optional half-open window on the transport's timeline sample cursor.
    /// For count-in only, start the transport at or before the first click and
    /// set end to the performance start. Leave both unset for a continuous click.
    std::optional<timebase::SamplePosition> start;
    std::optional<timebase::SamplePosition> end;
};

struct CountInWindow {
    timebase::SamplePosition start;
    timebase::SamplePosition end;
    timebase::TickPosition start_tick;
};

/// The window starts at the downbeat `bars` bars before the bar containing
/// start_tick, and ends at start_tick. Starting mid-bar includes that partial
/// bar. Zero bars, unrepresentable bar starts and empty sample windows return
/// no window.
inline std::optional<CountInWindow> count_in_window(const timebase::CompiledMeterMap& meter_map,
                                                    const timebase::CompiledTempoMap& tempo_map,
                                                    timebase::TickPosition start_tick,
                                                    std::uint32_t bars) noexcept {
    const auto start_bar = meter_map.tick_to_bar(start_tick).bar.value;
    if (bars == 0 || start_bar < std::numeric_limits<std::int64_t>::min() + bars)
        return std::nullopt;

    const timebase::BarPosition first_bar{start_bar - bars};
    const auto first_tick = meter_map.bar_to_tick(first_bar);
    const auto resolved = meter_map.tick_to_bar(first_tick);
    if (resolved.bar != first_bar || resolved.tick_in_bar.value != 0)
        return std::nullopt;

    const auto start = tempo_map.ticks_to_samples(first_tick);
    const auto end = tempo_map.ticks_to_samples(start_tick);
    return start < end
               ? std::optional{CountInWindow{.start = start, .end = end, .start_tick = first_tick}}
               : std::nullopt;
}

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
    // The inverse is canonical for exact samples, including shared samples at
    // low sample rates. Between samples it returns the nearest tick.
    const auto resolved = tempo_map.resolve_sample(sample);
    const auto seed = resolved.tick.value;
    auto hi = std::numeric_limits<std::int64_t>::max();
    if (resolved.represented_sample >= sample || seed == hi)
        return seed;
    auto lo = seed + 1;
    if (tempo_map.ticks_to_samples({lo}) >= sample)
        return lo;

    // A nearest tick below the requested sample can be at the start of a
    // plateau. Bracket the end from the inverse seed before bisecting.
    const auto origin = lo;
    for (std::int64_t step = 1; origin <= hi - step; step *= 2) {
        const auto probe = origin + step;
        if (tempo_map.ticks_to_samples({probe}) >= sample) {
            hi = probe;
            break;
        }
        lo = probe;
        if (step > std::numeric_limits<std::int64_t>::max() / 2)
            break;
    }
    while (lo < hi) {
        const auto mid = std::midpoint(lo, hi);
        if (tempo_map.ticks_to_samples({mid}) < sample)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

inline bool valid_click_schedule(const ClickSchedule& schedule) noexcept {
    return (schedule.meter_map != nullptr || schedule.fixed_interval.value > 0) &&
           !(schedule.start && schedule.end && *schedule.start >= *schedule.end);
}

template <typename Visitor>
void for_each_range_click(const TransportRange& range, const timebase::CompiledTempoMap& tempo_map,
                          const ClickSchedule& schedule, Visitor&& visit) noexcept {
    constexpr auto kMaxTick = std::numeric_limits<std::int64_t>::max();
    if (range.host_beat_mapping && !range.has_precise_host_ticks)
        return;
    if (schedule.end && range.timeline_sample_start >= *schedule.end)
        return;

    auto first = std::optional{range.timeline_tick_start.value};
    if (range.host_beat_mapping)
        first = detail::first_click_tick(range.host_tick_start);
    else if (schedule.meter_map != nullptr)
        first = detail::first_tick_at_sample(
            tempo_map, std::max(range.timeline_sample_start,
                                schedule.start.value_or(range.timeline_sample_start)));

    if (!first)
        return;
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

} // namespace detail

/// Visits onsets in output order without allocating. The visitor runs on the
/// caller's thread and must be callback-safe when used in realtime. Coincident
/// beats are visited individually. Fixed-grid mode preserves capture's tick
/// bounds and unaccented level for existing callers.
template <typename Visitor>
void for_each_scheduled_click(const TransportSnapshot& transport, const ClickSchedule& schedule,
                              Visitor&& visit) noexcept {
    if (!transport.is_playing || !valid_transport_ranges(transport) ||
        !detail::valid_click_schedule(schedule))
        return;

    for (std::uint8_t index = 0; index < transport.range_count; ++index)
        detail::for_each_range_click(transport.ranges[index], *transport.tempo_map, schedule,
                                     visit);
}

struct ClickMonitorRoute {
    std::uint32_t output_channel = 0;
    float beat_level = 0.25f;
    float accent_level = 0.5f;
};

/// Adds a one-sample impulse per onset for capture compatibility.
inline void render_click_impulses(audio::BufferView<float>& monitor,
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

/// One voice per live monitor output. The latest onset retriggers a short
/// decaying tone. Render consecutive blocks after the program graph; reset
/// when bypassing the renderer or attaching it to a different monitor stream.
class MonitorClickRenderer {
  public:
    void reset() noexcept {
        remaining_ = 0;
    }

    void render(audio::BufferView<float>& monitor, const TransportSnapshot& transport,
                const ClickSchedule& schedule, const ClickMonitorRoute& route) noexcept {
        if (!transport.is_playing || !valid_transport_ranges(transport) ||
            !detail::valid_click_schedule(schedule) ||
            route.output_channel >= monitor.num_channels() ||
            monitor.num_samples() < transport.frame_count || !std::isfinite(route.beat_level) ||
            !std::isfinite(route.accent_level)) {
            reset();
            return;
        }

        const auto rate = transport.tempo_map->sample_rate();
        if (transport.reset_requested || route.output_channel != output_channel_ || rate != rate_)
            reset();
        output_channel_ = route.output_channel;
        rate_ = rate;

        auto output = monitor.channel(output_channel_);
        for (std::uint8_t index = 0; index < transport.range_count; ++index) {
            const auto& range = transport.ranges[index];
            if (range.discontinuity || (range.host_beat_mapping && !range.has_precise_host_ticks) ||
                (schedule.start && range.timeline_sample_start < *schedule.start))
                reset();

            auto frames = range.frame_count;
            if (schedule.end) {
                const auto start = range.timeline_sample_start.value;
                const auto end = schedule.end->value;
                const auto distance = end > start ? static_cast<std::uint64_t>(end) -
                                                        static_cast<std::uint64_t>(start)
                                                  : 0;
                frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, distance));
            }

            auto cursor = range.sample_offset;
            const auto render_until = [&](std::uint32_t end) noexcept {
                while (cursor < end && remaining_ != 0) {
                    output[cursor++] += static_cast<float>(
                        current_ * (static_cast<double>(remaining_) / duration_));
                    const auto next = coefficient_ * current_ - previous_;
                    previous_ = current_;
                    current_ = next;
                    --remaining_;
                }
                cursor = end;
            };
            detail::for_each_range_click(
                range, *transport.tempo_map, schedule, [&](ScheduledClick click) noexcept {
                    render_until(click.sample_offset);
                    trigger(click.accented, click.accented ? route.accent_level : route.beat_level);
                });
            render_until(range.sample_offset + frames);
            if (frames != range.frame_count)
                reset();
        }
    }

  private:
    void trigger(bool accented, float level) noexcept {
        const auto rate = static_cast<double>(rate_.as_long_double());
        const auto frequency = std::min(accented ? 2400.0 : 1600.0, rate * 0.25);
        const auto cosine = std::cos(2.0 * std::numbers::pi * frequency / rate);
        duration_ = std::max(std::uint64_t{1}, static_cast<std::uint64_t>(rate * 0.020));
        remaining_ = duration_;
        coefficient_ = 2.0 * cosine;
        current_ = level;
        previous_ = level * cosine;
    }

    timebase::RationalRate rate_{};
    std::uint32_t output_channel_ = 0;
    std::uint64_t duration_ = 1;
    std::uint64_t remaining_ = 0;
    double coefficient_ = 0.0;
    double current_ = 0.0;
    double previous_ = 0.0;
};

} // namespace pulp::playback
