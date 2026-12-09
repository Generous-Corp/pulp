#pragma once

#include <pulp/audio/buffer.hpp>
#include <pulp/playback/transport.hpp>
#include <pulp/timebase/compiled_meter_map.hpp>
#include <pulp/timebase/compiled_tempo_map.hpp>
#include <pulp/timebase/rational_time.hpp>
#include <pulp/timebase/tick.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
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
    /// Optional half-open window in the compiled tempo map's document samples.
    /// For count-in only, start the transport at or before the first click and
    /// set end to the performance start. Leave both unset for a continuous click.
    std::optional<timebase::SamplePosition> start;
    std::optional<timebase::SamplePosition> end;
    /// Authored musical bounds avoid a rounded document-sample round trip in
    /// host time. Each tick bound takes precedence over its sample bound.
    std::optional<timebase::TickPosition> start_tick;
    std::optional<timebase::TickPosition> end_tick;
};

struct CountInWindow {
    timebase::SamplePosition start;
    timebase::SamplePosition end;
    timebase::TickPosition start_tick;
    timebase::TickPosition end_tick;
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
               ? std::optional{CountInWindow{
                     .start = start, .end = end, .start_tick = first_tick, .end_tick = start_tick}}
               : std::nullopt;
}

struct ScheduledClick {
    timebase::TickPosition tick;
    std::uint32_t sample_offset;
    bool accented;
};

/// Maximum onsets across all transport ranges in one callback. Coincident
/// beats each use one slot.
inline constexpr std::size_t kMaximumScheduledClicksPerBlock = 256;

enum class ClickRenderStatus {
    kOk,
    /// The grid exceeds the callback event or work budget.
    kOverloaded,
    /// The selected channel is not present in the monitor output.
    kInvalidRoute,
};

/// Maps a document sample boundary to a range-local frame in [0, frame_count].
/// Precise host ranges floor the projection to match onset offsets. A host
/// range without precise ticks returns zero.
inline std::uint32_t click_window_output_offset(const TransportRange& range,
                                                const timebase::CompiledTempoMap& tempo_map,
                                                timebase::SamplePosition sample) noexcept {
    if (!range.host_beat_mapping) {
        if (sample <= range.timeline_sample_start)
            return 0;
        const auto distance = static_cast<std::uint64_t>(sample.value) -
                              static_cast<std::uint64_t>(range.timeline_sample_start.value);
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(distance, range.frame_count));
    }

    if (!range.has_precise_host_ticks)
        return 0;

    // The bound is a document sample and can fall between ticks. Preserve
    // its fractional tick until flooring on the same output grid as onsets.
    const auto tick = tempo_map.fractional_samples_to_ticks(sample.value);
    const auto start = static_cast<long double>(range.host_tick_start);
    const auto end = static_cast<long double>(range.host_tick_end);
    if (tick <= start)
        return 0;
    if (tick >= end)
        return range.frame_count;
    const auto offset = (tick - start) * range.frame_count / (end - start);
    return offset >= 0.0L
               ? static_cast<std::uint32_t>(std::min<long double>(offset, range.frame_count))
               : 0;
}

/// Maps an authored tick boundary to [0, frame_count] using the same host
/// projection as click onsets. Document-clock ranges retain sample rounding.
inline std::uint32_t click_tick_output_offset(const TransportRange& range,
                                              const timebase::CompiledTempoMap& tempo_map,
                                              timebase::TickPosition tick) noexcept {
    if (!range.host_beat_mapping)
        return click_window_output_offset(range, tempo_map, tempo_map.ticks_to_samples(tick));
    const auto document_tick = static_cast<long double>(tick.value);
    if (!range.has_precise_host_ticks || document_tick <= range.host_tick_start)
        return 0;
    if (document_tick >= range.host_tick_end)
        return range.frame_count;
    std::uint32_t offset = 0;
    (void)host_mapped_output_offset_for_tick(range, tick, offset);
    return offset;
}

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
    // Lower-bound the rounded mapping to keep every onset sharing the first
    // sample. The search takes at most 64 lookups, even on long plateaus.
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

inline bool valid_click_schedule(const ClickSchedule& schedule) noexcept {
    return (schedule.meter_map != nullptr || schedule.fixed_interval.value > 0) &&
           !(schedule.start_tick && schedule.end_tick &&
             *schedule.start_tick >= *schedule.end_tick) &&
           !(schedule.start && schedule.end && !schedule.start_tick && !schedule.end_tick &&
             *schedule.start >= *schedule.end);
}

struct ClickRange {
    std::uint32_t first_frame = 0;
    std::uint32_t end_frame = 0;
    std::size_t end_click = 0;
};

struct ClickBlock {
    static constexpr std::size_t kMaxRanges = TransportSnapshot{}.ranges.size();
    static constexpr std::size_t kGridStepBudget =
        2 * kMaximumScheduledClicksPerBlock + 2 * kMaxRanges;

    std::array<ScheduledClick, kMaximumScheduledClicksPerBlock> onsets;
    std::array<ClickRange, kMaxRanges> ranges;
    std::size_t count = 0;
    std::size_t grid_steps = 0;
};

inline bool collect_range_clicks(const TransportRange& range,
                                 const timebase::CompiledTempoMap& tempo_map,
                                 const ClickSchedule& schedule, const ClickRange& window,
                                 ClickBlock& block) noexcept {
    constexpr auto kMaxTick = std::numeric_limits<std::int64_t>::max();
    auto first = std::optional{range.timeline_tick_start.value};
    if (range.host_beat_mapping) {
        first = detail::first_click_tick(range.host_tick_start);
    } else if (schedule.meter_map != nullptr) {
        first = detail::first_tick_at_sample(
            tempo_map,
            std::max(range.timeline_sample_start,
                     schedule.start_tick ? tempo_map.ticks_to_samples(*schedule.start_tick)
                                         : schedule.start.value_or(range.timeline_sample_start)));
    }

    if (!first)
        return true;
    if (schedule.start_tick)
        first = std::max(*first, schedule.start_tick->value);
    else if (schedule.start && tempo_map.ticks_to_samples({*first}) < *schedule.start)
        first = detail::first_tick_at_sample(tempo_map, *schedule.start);

    auto tick = *first;
    for (;;) {
        // Charge rejected candidates too, including alignment and clipping.
        if (block.grid_steps == ClickBlock::kGridStepBudget)
            return false;
        ++block.grid_steps;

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
        const auto sample = tempo_map.ticks_to_samples({tick});
        if (schedule.end_tick ? tick >= schedule.end_tick->value
                              : schedule.end && sample >= *schedule.end)
            break;
        if (range.host_beat_mapping) {
            std::uint32_t mapped_offset = 0;
            if (!host_mapped_output_offset_for_tick(range, {tick}, mapped_offset))
                break;
            offset = mapped_offset;
        } else {
            if (schedule.meter_map == nullptr && tick >= range.timeline_tick_end.value)
                break;
            if (sample >= range.timeline_sample_start)
                offset = static_cast<std::uint64_t>(sample.value) -
                         static_cast<std::uint64_t>(range.timeline_sample_start.value);
        }

        if (offset >= window.end_frame)
            break;
        const bool after_start = schedule.start_tick ? tick >= schedule.start_tick->value
                                                     : !schedule.start || sample >= *schedule.start;
        if (offset >= window.first_frame && after_start &&
            (range.host_beat_mapping || sample >= range.timeline_sample_start)) {
            if (block.count == block.onsets.size())
                return false;
            block.onsets[block.count++] = {
                .tick = {tick},
                .sample_offset = range.sample_offset + static_cast<std::uint32_t>(offset),
                .accented = schedule.meter_map != nullptr && position_in_grid == 0,
            };
        }
        if (tick > kMaxTick - interval)
            break;
        tick += interval;
    }
    return true;
}

inline ClickRenderStatus collect_click_block(const TransportSnapshot& transport,
                                             const ClickSchedule& schedule,
                                             ClickBlock& block) noexcept {
    const auto& tempo_map = *transport.tempo_map;
    for (std::uint8_t index = 0; index < transport.range_count; ++index) {
        const auto& range = transport.ranges[index];
        auto& window = block.ranges[index];
        if (!range.host_beat_mapping || range.has_precise_host_ticks) {
            if (schedule.start_tick)
                window.first_frame =
                    click_tick_output_offset(range, tempo_map, *schedule.start_tick);
            else if (schedule.start)
                window.first_frame = click_window_output_offset(range, tempo_map, *schedule.start);
            window.end_frame =
                schedule.end_tick ? click_tick_output_offset(range, tempo_map, *schedule.end_tick)
                : schedule.end    ? click_window_output_offset(range, tempo_map, *schedule.end)
                                  : range.frame_count;
            if (window.first_frame < window.end_frame &&
                !collect_range_clicks(range, tempo_map, schedule, window, block))
                return ClickRenderStatus::kOverloaded;
        }
        window.end_click = block.count;
    }
    return ClickRenderStatus::kOk;
}

} // namespace detail

/// Visits onsets in output order without allocating. The visitor runs on the
/// caller's thread and must be callback-safe when used in realtime. Coincident
/// beats are visited individually. Fixed-grid mode preserves capture's tick
/// bounds and unaccented level. An overloaded block invokes no visitors.
template <typename Visitor>
ClickRenderStatus for_each_scheduled_click(const TransportSnapshot& transport,
                                           const ClickSchedule& schedule,
                                           Visitor&& visit) noexcept {
    if (!transport.is_playing || !valid_transport_ranges(transport) ||
        !detail::valid_click_schedule(schedule))
        return ClickRenderStatus::kOk;

    detail::ClickBlock block;
    const auto status = detail::collect_click_block(transport, schedule, block);
    if (status == ClickRenderStatus::kOk) {
        for (std::size_t index = 0; index < block.count; ++index)
            visit(block.onsets[index]);
    }
    return status;
}

struct ClickMonitorRoute {
    std::uint32_t output_channel = 0;
    float beat_level = 0.25f;
    float accent_level = 0.5f;
};

/// Adds a one-sample impulse per onset for capture compatibility. An
/// overloaded block leaves the buffer untouched.
inline ClickRenderStatus render_click_impulses(audio::BufferView<float>& monitor,
                                               const TransportSnapshot& transport,
                                               const ClickSchedule& schedule,
                                               const ClickMonitorRoute& route) noexcept {
    if (route.output_channel >= monitor.num_channels())
        return ClickRenderStatus::kInvalidRoute;
    if (monitor.num_samples() < transport.frame_count || !std::isfinite(route.beat_level) ||
        !std::isfinite(route.accent_level))
        return ClickRenderStatus::kOk;

    return for_each_scheduled_click(transport, schedule, [&](ScheduledClick click) noexcept {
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

    /// On overload the output is untouched and any carried tail is cleared.
    ClickRenderStatus render(audio::BufferView<float>& monitor, const TransportSnapshot& transport,
                             const ClickSchedule& schedule,
                             const ClickMonitorRoute& route) noexcept {
        if (route.output_channel >= monitor.num_channels()) {
            reset();
            return ClickRenderStatus::kInvalidRoute;
        }
        if (!transport.is_playing || !valid_transport_ranges(transport) ||
            !detail::valid_click_schedule(schedule) ||
            monitor.num_samples() < transport.frame_count || !std::isfinite(route.beat_level) ||
            !std::isfinite(route.accent_level)) {
            reset();
            return ClickRenderStatus::kOk;
        }

        detail::ClickBlock block;
        const auto status = detail::collect_click_block(transport, schedule, block);
        if (status != ClickRenderStatus::kOk) {
            reset();
            return status;
        }

        const auto rate = transport.tempo_map->sample_rate();
        if (transport.reset_requested || route.output_channel != output_channel_ || rate != rate_)
            reset();
        output_channel_ = route.output_channel;
        rate_ = rate;

        auto output = monitor.channel(output_channel_);
        std::size_t click_index = 0;
        for (std::uint8_t index = 0; index < transport.range_count; ++index) {
            const auto& range = transport.ranges[index];
            const auto& window = block.ranges[index];
            if (range.discontinuity || window.first_frame != 0)
                reset();

            auto cursor = range.sample_offset + window.first_frame;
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
            for (; click_index < window.end_click; ++click_index) {
                const auto click = block.onsets[click_index];
                render_until(click.sample_offset);
                trigger(click.accented, click.accented ? route.accent_level : route.beat_level);
            }
            render_until(range.sample_offset + window.end_frame);
            const auto document_end =
                range.host_beat_mapping
                    ? host_mapped_document_sample_at_output_offset(range, *transport.tempo_map,
                                                                   range.frame_count)
                    : static_cast<long double>(range.timeline_sample_start.value) +
                          range.frame_count;
            const bool window_ended =
                schedule.end_tick
                    ? (range.host_beat_mapping
                           ? range.host_tick_end >=
                                 static_cast<long double>(schedule.end_tick->value)
                           : document_end >=
                                 transport.tempo_map->ticks_to_samples(*schedule.end_tick).value)
                    : schedule.end && document_end >= schedule.end->value;
            if (window.end_frame != range.frame_count || window_ended)
                reset();
        }
        return ClickRenderStatus::kOk;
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
