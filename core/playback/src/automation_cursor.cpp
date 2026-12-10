#include <pulp/playback/automation_cursor.hpp>

#include "host_sample_clock.hpp"

#include <pulp/runtime/scoped_no_alloc.hpp>
#include <pulp/timeline/automation_curve.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <limits>

namespace pulp::playback {
namespace {

AutomationProgramSegment read_native_segment(const void* records, std::size_t index) noexcept {
    return static_cast<const AutomationProgramSegment*>(records)[index];
}

struct EvaluatedPoint {
    float value = 0.0f;
    std::size_t segment_index = 0;
};

struct RangeTopology {
    std::uint32_t mandatory = 0;
    std::uint32_t refinable = 0;
};

timebase::SamplePosition add_saturating(timebase::SamplePosition start,
                                        std::uint32_t offset) noexcept {
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    if (start.value > maximum - static_cast<std::int64_t>(offset))
        return {maximum};
    return {start.value + static_cast<std::int64_t>(offset)};
}

template <typename Visitor>
void visit_unique_knots(AutomationSegmentView segments, Visitor&& visitor) noexcept {
    if (segments.empty())
        return;
    auto previous = segments.front().start_sample;
    visitor(previous);
    for (const auto& segment : segments) {
        if (segment.end_sample == previous)
            continue;
        previous = segment.end_sample;
        visitor(previous);
    }
}

AutomationSegmentView segments_intersecting(const AutomationProgramView& program,
                                            const TransportRange& range,
                                            std::uint32_t frames) noexcept {
    const auto segments = program.segments();
    const auto first = std::lower_bound(
        segments.begin(), segments.end(), range.timeline_sample_start,
        [](const AutomationProgramSegment& segment, timebase::SamplePosition sample) {
            return segment.end_sample < sample;
        });
    const auto range_last = add_saturating(range.timeline_sample_start, frames - 1u);
    const auto last = std::upper_bound(
        first, segments.end(), range_last,
        [](timebase::SamplePosition sample, const AutomationProgramSegment& segment) {
            return sample < segment.start_sample;
        });
    const auto offset = static_cast<std::size_t>(first - segments.begin());
    return segments.subspan(offset, static_cast<std::size_t>(last - first));
}

AutomationSegmentView host_mapped_segments_intersecting(const AutomationProgramView& program,
                                                        const TransportRange& range,
                                                        std::uint32_t) noexcept {
    const auto segments = program.segments();
    if (range.has_precise_host_ticks) {
        const auto start = static_cast<long double>(range.host_tick_start);
        const auto end = static_cast<long double>(range.host_tick_end);
        const auto first =
            std::lower_bound(segments.begin(), segments.end(), start,
                             [](const AutomationProgramSegment& segment, long double tick) {
                                 return static_cast<long double>(segment.end_tick.value) < tick;
                             });
        const auto last =
            std::lower_bound(first, segments.end(), end,
                             [](const AutomationProgramSegment& segment, long double tick) {
                                 return static_cast<long double>(segment.start_tick.value) < tick;
                             });
        const auto offset = static_cast<std::size_t>(first - segments.begin());
        return segments.subspan(offset, static_cast<std::size_t>(last - first));
    }
    const auto first =
        std::lower_bound(segments.begin(), segments.end(), range.timeline_tick_start,
                         [](const AutomationProgramSegment& segment, timebase::TickPosition tick) {
                             return segment.end_tick < tick;
                         });
    const auto last =
        std::lower_bound(first, segments.end(), range.timeline_tick_end,
                         [](const AutomationProgramSegment& segment, timebase::TickPosition tick) {
                             return segment.start_tick < tick;
                         });
    const auto offset = static_cast<std::size_t>(first - segments.begin());
    return segments.subspan(offset, static_cast<std::size_t>(last - first));
}

long double tick_offset_from(timebase::TickPosition origin, timebase::TickPosition tick) noexcept {
    if (tick >= origin) {
        return static_cast<long double>(static_cast<std::uint64_t>(tick.value) -
                                        static_cast<std::uint64_t>(origin.value));
    }
    return -static_cast<long double>(static_cast<std::uint64_t>(origin.value) -
                                     static_cast<std::uint64_t>(tick.value));
}

long double host_mapped_tick_offset_at_output_offset(const TransportRange& range,
                                                     std::uint32_t output_offset) noexcept {
    if (range.frame_count == 0)
        return 0.0L;
    if (range.host_ticks_per_frame > 0.0)
        return detail::host_sample_tick(range, output_offset) -
               static_cast<long double>(range.timeline_tick_start.value);
    const auto clamped = std::min(output_offset, range.frame_count);
    const auto fraction =
        static_cast<long double>(clamped) / static_cast<long double>(range.frame_count);
    if (range.has_precise_host_ticks) {
        const auto start = static_cast<long double>(range.host_tick_start);
        const auto end = static_cast<long double>(range.host_tick_end);
        return start - static_cast<long double>(range.timeline_tick_start.value) +
               (end - start) * fraction;
    }
    return tick_offset_from(range.timeline_tick_start, range.timeline_tick_end) * fraction;
}

bool host_mapped_output_offset_for_tick_exact(const TransportRange& range,
                                              timebase::TickPosition tick,
                                              std::uint32_t& output_offset) noexcept {
    if (range.host_ticks_per_frame > 0.0)
        return host_mapped_output_offset_for_tick(range, tick, output_offset);
    if (!range.has_precise_host_ticks) {
        if (range.frame_count == 0 || tick < range.timeline_tick_start ||
            !(tick < range.timeline_tick_end))
            return false;
        const auto tick_offset = tick_offset_from(range.timeline_tick_start, tick);
        const auto tick_span = tick_offset_from(range.timeline_tick_start, range.timeline_tick_end);
        const auto projected =
            tick_offset * static_cast<long double>(range.frame_count) / tick_span;
        output_offset = static_cast<std::uint32_t>(std::min<long double>(
            std::floor(projected), static_cast<long double>(range.frame_count - 1u)));
        return true;
    }
    const auto tick_start = range.has_precise_host_ticks
                                ? static_cast<long double>(range.host_tick_start)
                                : static_cast<long double>(range.timeline_tick_start.value);
    const auto tick_end = range.has_precise_host_ticks
                              ? static_cast<long double>(range.host_tick_end)
                              : static_cast<long double>(range.timeline_tick_end.value);
    const auto requested_tick = static_cast<long double>(tick.value);
    if (range.frame_count == 0 || requested_tick < tick_start || !(requested_tick < tick_end))
        return false;
    const auto projected = (requested_tick - tick_start) *
                           static_cast<long double>(range.frame_count) / (tick_end - tick_start);
    output_offset = static_cast<std::uint32_t>(std::min<long double>(
        std::floor(projected), static_cast<long double>(range.frame_count - 1u)));
    return true;
}

bool frame_offset_for(const TransportRange& range, std::uint32_t frames,
                      timebase::SamplePosition sample, std::uint32_t& offset) noexcept {
    if (sample < range.timeline_sample_start)
        return false;
    const auto distance = static_cast<std::uint64_t>(sample.value) -
                          static_cast<std::uint64_t>(range.timeline_sample_start.value);
    if (distance >= frames)
        return false;
    offset = static_cast<std::uint32_t>(distance);
    return true;
}

template <typename Visitor>
void visit_unique_host_knot_frames(AutomationSegmentView segments, const TransportRange& range,
                                   Visitor&& visitor) noexcept {
    if (segments.empty())
        return;
    auto previous_tick = segments.front().start_tick;
    auto previous_frame = std::numeric_limits<std::uint32_t>::max();
    auto visit_tick = [&](timebase::TickPosition tick) noexcept {
        std::uint32_t frame = 0;
        if (host_mapped_output_offset_for_tick_exact(range, tick, frame) && frame != 0u &&
            frame != previous_frame) {
            previous_frame = frame;
            visitor(frame);
        }
    };
    visit_tick(previous_tick);
    for (const auto& segment : segments) {
        if (segment.end_tick == previous_tick)
            continue;
        previous_tick = segment.end_tick;
        visit_tick(previous_tick);
    }
}

struct HostMappedRefinableInterval {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::uint32_t excluded_mandatory = std::numeric_limits<std::uint32_t>::max();
};

HostMappedRefinableInterval host_mapped_refinable_interval(const AutomationProgramSegment& segment,
                                                           const TransportRange& range,
                                                           std::uint32_t frames) noexcept {
    HostMappedRefinableInterval interval;
    if (frames <= 1u || segment.interpolation != timeline::AutomationInterpolation::Continuous ||
        std::bit_cast<std::uint32_t>(segment.start_value) ==
            std::bit_cast<std::uint32_t>(segment.end_value)) {
        return interval;
    }
    const auto clock_start = detail::host_sample_tick(range, 0);
    const auto tick_span =
        range.has_precise_host_ticks
            ? detail::host_sample_tick(range, range.frame_count) - clock_start
            : tick_offset_from(range.timeline_tick_start, range.timeline_tick_end);
    const auto clipped_start =
        range.has_precise_host_ticks
            ? std::max(0.0L, static_cast<long double>(segment.start_tick.value) - clock_start)
            : std::max(0.0L, tick_offset_from(range.timeline_tick_start, segment.start_tick));
    const auto clipped_end =
        range.has_precise_host_ticks
            ? std::min(tick_span, static_cast<long double>(segment.end_tick.value) - clock_start)
            : std::min(tick_span, tick_offset_from(range.timeline_tick_start, segment.end_tick));
    if (!(clipped_start < clipped_end) || !(tick_span > 0.0L))
        return interval;
    const auto first =
        std::floor(clipped_start * static_cast<long double>(frames) / tick_span) + 1.0L;
    const auto last = std::ceil(clipped_end * static_cast<long double>(frames) / tick_span) - 1.0L;
    if (first > last || first >= static_cast<long double>(frames))
        return interval;
    interval.first = static_cast<std::uint32_t>(std::max(1.0L, first));
    const auto bounded_last =
        static_cast<std::uint32_t>(std::min(last, static_cast<long double>(frames - 1u)));
    if (interval.first > bounded_last)
        return {};
    interval.count = bounded_last - interval.first + 1u;
    std::uint32_t mandatory = 0;
    if (host_mapped_output_offset_for_tick_exact(range, segment.end_tick, mandatory) &&
        mandatory >= interval.first && mandatory <= bounded_last) {
        interval.excluded_mandatory = mandatory;
        --interval.count;
    }
    return interval;
}

std::uint32_t host_mapped_refinement_frame(const HostMappedRefinableInterval& interval,
                                           std::uint32_t rank) noexcept {
    auto frame = interval.first + rank;
    if (interval.excluded_mandatory != std::numeric_limits<std::uint32_t>::max() &&
        frame >= interval.excluded_mandatory) {
        ++frame;
    }
    return frame;
}

bool refinable_interval(const AutomationProgramSegment& segment, const TransportRange& range,
                        std::uint32_t frames, std::uint32_t& first, std::uint32_t& count) noexcept {
    if (segment.interpolation != timeline::AutomationInterpolation::Continuous ||
        std::bit_cast<std::uint32_t>(segment.start_value) ==
            std::bit_cast<std::uint32_t>(segment.end_value) ||
        segment.end_sample <= range.timeline_sample_start) {
        return false;
    }

    const auto range_last = add_saturating(range.timeline_sample_start, frames - 1u);
    if (segment.start_sample > range_last)
        return false;
    const auto clipped_start = std::max(segment.start_sample, range.timeline_sample_start);
    const auto clipped_end = std::min(segment.end_sample, range_last);
    std::uint32_t start_offset = 0;
    std::uint32_t end_offset = 0;
    if (!frame_offset_for(range, frames, clipped_start, start_offset) ||
        !frame_offset_for(range, frames, clipped_end, end_offset) || start_offset >= end_offset) {
        return false;
    }

    first = start_offset + 1u;
    auto last = end_offset;
    if (clipped_end == segment.end_sample) {
        if (last == 0)
            return false;
        --last;
    }
    if (first > last)
        return false;
    count = last - first + 1u;
    return true;
}

RangeTopology range_topology(const AutomationProgramView& program, const TransportRange& range,
                             std::uint32_t frames) noexcept {
    RangeTopology topology;
    const auto segments = segments_intersecting(program, range, frames);
    visit_unique_knots(segments, [&](timebase::SamplePosition sample) noexcept {
        std::uint32_t offset = 0;
        if (frame_offset_for(range, frames, sample, offset) && offset != 0)
            ++topology.mandatory;
    });
    for (const auto& segment : segments) {
        std::uint32_t first = 0;
        std::uint32_t count = 0;
        if (refinable_interval(segment, range, frames, first, count))
            topology.refinable += count;
    }
    return topology;
}

RangeTopology host_mapped_range_topology(const AutomationProgramView& program,
                                         const TransportRange& range,
                                         std::uint32_t frames) noexcept {
    RangeTopology topology;
    const auto segments = host_mapped_segments_intersecting(program, range, frames);
    visit_unique_host_knot_frames(segments, range,
                                  [&](std::uint32_t) noexcept { ++topology.mandatory; });
    for (const auto& segment : segments)
        topology.refinable += host_mapped_refinable_interval(segment, range, frames).count;
    return topology;
}

std::uint32_t refinement_rank(std::uint32_t selection, std::uint32_t selected_count,
                              std::uint32_t candidate_count) noexcept {
    const auto numerator = static_cast<std::uint64_t>(selection + 1u) *
                           (static_cast<std::uint64_t>(candidate_count) + 1u);
    const auto rank = numerator / (static_cast<std::uint64_t>(selected_count) + 1u) - 1u;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(rank, candidate_count - 1u));
}

std::uint32_t populate_range_selection(const AutomationProgramView& program,
                                       const TransportRange& range, std::uint32_t frames,
                                       std::uint32_t refinable_count,
                                       std::uint32_t selected_refinements,
                                       std::span<AutomationBlockEvent> output) noexcept {
    std::uint32_t written = 0;
    output[written++] = {range.sample_offset, 0.0f, AutomationTransition::Seed};
    const auto segments = segments_intersecting(program, range, frames);
    visit_unique_knots(segments, [&](timebase::SamplePosition sample) noexcept {
        std::uint32_t offset = 0;
        if (frame_offset_for(range, frames, sample, offset) && offset != 0) {
            output[written++] = {range.sample_offset + offset, 0.0f,
                                 AutomationTransition::Immediate};
        }
    });

    std::uint32_t selection = 0;
    std::uint32_t candidates_before = 0;
    auto next_rank = selected_refinements == 0
                         ? std::numeric_limits<std::uint32_t>::max()
                         : refinement_rank(0, selected_refinements, refinable_count);
    for (const auto& segment : segments) {
        std::uint32_t first = 0;
        std::uint32_t count = 0;
        if (!refinable_interval(segment, range, frames, first, count))
            continue;
        while (selection < selected_refinements && next_rank < candidates_before + count) {
            const auto offset = first + (next_rank - candidates_before);
            output[written++] = {range.sample_offset + offset, 0.0f,
                                 AutomationTransition::LinearRamp};
            ++selection;
            next_rank = selection < selected_refinements
                            ? refinement_rank(selection, selected_refinements, refinable_count)
                            : std::numeric_limits<std::uint32_t>::max();
        }
        candidates_before += count;
    }
    std::sort(output.begin(), output.begin() + written, [](const auto& lhs, const auto& rhs) {
        return lhs.sample_offset < rhs.sample_offset;
    });
    return written;
}

std::uint32_t populate_host_mapped_range_selection(
    const AutomationProgramView& program, const TransportRange& range, std::uint32_t frames,
    std::uint32_t refinable_count, std::uint32_t selected_refinements,
    std::span<AutomationBlockEvent> output) noexcept {
    std::uint32_t written = 0;
    output[written++] = {range.sample_offset, 0.0f, AutomationTransition::Seed};
    const auto segments = host_mapped_segments_intersecting(program, range, frames);
    visit_unique_host_knot_frames(segments, range, [&](std::uint32_t frame) noexcept {
        output[written++] = {range.sample_offset + frame, 0.0f, AutomationTransition::Immediate};
    });
    std::uint32_t next_rank = selected_refinements == 0
                                  ? std::numeric_limits<std::uint32_t>::max()
                                  : refinement_rank(0, selected_refinements, refinable_count);
    std::uint32_t selected_refinement = 0;
    std::uint32_t candidates_before = 0;
    for (const auto& segment : segments) {
        const auto interval = host_mapped_refinable_interval(segment, range, frames);
        while (selected_refinement < selected_refinements &&
               next_rank < candidates_before + interval.count) {
            const auto frame =
                host_mapped_refinement_frame(interval, next_rank - candidates_before);
            output[written++] = {range.sample_offset + frame, 0.0f,
                                 AutomationTransition::LinearRamp};
            ++selected_refinement;
            next_rank =
                selected_refinement < selected_refinements
                    ? refinement_rank(selected_refinement, selected_refinements, refinable_count)
                    : std::numeric_limits<std::uint32_t>::max();
        }
        candidates_before += interval.count;
    }
    std::sort(output.begin(), output.begin() + written, [](const auto& lhs, const auto& rhs) {
        return lhs.sample_offset < rhs.sample_offset;
    });
    return written;
}

bool host_mapped_mandatory_tick_at_frame(AutomationSegmentView segments,
                                         const TransportRange& range, std::uint32_t frame,
                                         long double& document_tick_offset) noexcept {
    if (segments.empty())
        return false;
    // The intersecting span starts at the first end tick at or after the
    // window start. Search its ordered frame buckets using the admission mapper.
    const auto upper = std::partition_point(
        segments.begin(), segments.end(), [&](const AutomationProgramSegment& segment) {
            std::uint32_t knot_frame = 0;
            return host_mapped_output_offset_for_tick_exact(range, segment.end_tick, knot_frame) &&
                   knot_frame <= frame;
        });
    if (upper != segments.begin()) {
        const auto candidate = (*std::prev(upper)).end_tick;
        std::uint32_t candidate_frame = 0;
        if (host_mapped_output_offset_for_tick_exact(range, candidate, candidate_frame) &&
            candidate_frame == frame) {
            document_tick_offset = tick_offset_from(range.timeline_tick_start, candidate);
            return true;
        }
    }
    std::uint32_t candidate_frame = 0;
    if (host_mapped_output_offset_for_tick_exact(range, segments.front().start_tick,
                                                 candidate_frame) &&
        candidate_frame == frame) {
        document_tick_offset =
            tick_offset_from(range.timeline_tick_start, segments.front().start_tick);
        return true;
    }
    return false;
}

EvaluatedPoint evaluate(const AutomationProgramView& program, timebase::SamplePosition sample,
                        timebase::TempoCursor& tempo, bool cold,
                        std::size_t& segment_index) noexcept {
    const auto segments = program.segments();
    if (cold) {
        const auto found = std::upper_bound(
            segments.begin(), segments.end(), sample,
            [](timebase::SamplePosition value, const AutomationProgramSegment& segment) {
                return value < segment.end_sample;
            });
        segment_index = found == segments.end()
                            ? segments.size() - 1u
                            : static_cast<std::size_t>(found - segments.begin());
    } else {
        while (segment_index + 1u < segments.size() &&
               sample >= segments[segment_index].end_sample) {
            ++segment_index;
        }
    }
    if (sample < program.segments().front().start_sample)
        return {program.leading_value(), segment_index};
    const auto tick = cold ? tempo.seek(sample).tick : tempo.advance(sample).tick;
    const auto segment = segments[segment_index];
    float value = segment.start_value;
    if (segment.start_sample == segment.end_sample) {
        value = segment.end_value;
    } else if (segment.start_tick == segment.end_tick || tick <= segment.start_tick) {
        value = segment.start_value;
    } else if (tick >= segment.end_tick) {
        value = segment.end_value;
    } else if (segment.interpolation == timeline::AutomationInterpolation::Hold) {
        value = segment.start_value;
    } else {
        value = timeline::evaluate_continuous_automation_segment(
            tick, segment.start_tick, segment.end_tick, segment.start_value, segment.end_value,
            segment.curvature);
    }
    return {value, segment_index};
}

EvaluatedPoint evaluate_host_mapped(const AutomationProgramView& program,
                                    timebase::TickPosition tick_origin, long double tick_offset,
                                    std::size_t& segment_index) noexcept {
    const auto segments = program.segments();
    while (segment_index + 1u < segments.size() &&
           tick_offset >= tick_offset_from(tick_origin, segments[segment_index].end_tick)) {
        ++segment_index;
    }
    if (tick_offset < tick_offset_from(tick_origin, segments.front().start_tick))
        return {program.leading_value(), segment_index};

    const auto segment = segments[segment_index];
    if (segment.start_tick == segment.end_tick)
        return {segment.end_value, segment_index};
    const auto segment_start = tick_offset_from(tick_origin, segment.start_tick);
    const auto segment_end = tick_offset_from(tick_origin, segment.end_tick);
    if (tick_offset <= segment_start) {
        return {segment.start_value, segment_index};
    }
    if (tick_offset >= segment_end)
        return {segment.end_value, segment_index};
    if (segment.interpolation == timeline::AutomationInterpolation::Hold)
        return {segment.start_value, segment_index};

    const auto fraction =
        std::clamp((tick_offset - segment_start) / (segment_end - segment_start), 0.0L, 1.0L);
    const auto bend = static_cast<long double>(segment.curvature);
    const auto quadratic =
        bend >= 0.0L ? fraction * fraction : std::fma(-fraction, fraction, 2.0L * fraction);
    const auto shaped = std::fma(std::abs(bend), quadratic - fraction, fraction);
    return {static_cast<float>(std::fma(static_cast<long double>(segment.end_value) -
                                            static_cast<long double>(segment.start_value),
                                        shaped, static_cast<long double>(segment.start_value))),
            segment_index};
}

AutomationTransition transition_between(AutomationSegmentView segments, std::size_t from,
                                        std::size_t to, bool host_beat_mapping) noexcept {
    const auto last = std::min(to > from ? to - 1u : from, segments.size() - 1u);
    for (auto index = from; index <= last; ++index) {
        const auto has_extent = host_beat_mapping
                                    ? segments[index].start_tick < segments[index].end_tick
                                    : segments[index].start_sample < segments[index].end_sample;
        if (has_extent && segments[index].interpolation == timeline::AutomationInterpolation::Hold)
            return AutomationTransition::Immediate;
    }
    return AutomationTransition::LinearRamp;
}

} // namespace

AutomationProgramView AutomationProgramView::from(const AutomationProgram& program) noexcept {
    return {program.generation(),
            program.instance_token(),
            program.lane_id(),
            program.tempo_map(),
            AutomationSegmentView::from_records(program.segments(), read_native_segment),
            program.leading_value()};
}

void AutomationCursor::reset() noexcept {
    active_key_ = {};
    active_instance_token_ = {};
    has_block_index_ = false;
    last_block_index_ = 0;
}

AutomationCursorResult AutomationCursor::process(const AutomationProgram& program,
                                                 const TransportSnapshot& transport,
                                                 std::span<AutomationBlockEvent> output,
                                                 std::uint32_t max_intersecting_segments) noexcept {
    return process(AutomationProgramView::from(program), transport, output,
                   max_intersecting_segments);
}

AutomationCursorResult AutomationCursor::process(const AutomationProgramView& program,
                                                 const TransportSnapshot& transport,
                                                 std::span<AutomationBlockEvent> output,
                                                 std::uint32_t max_intersecting_segments) noexcept {
    runtime::ScopedNoAlloc no_alloc;
    AutomationCursorResult result;
    if (!valid_transport_ranges(transport)) {
        result.code = AutomationCursorCode::InvalidTransport;
        return result;
    }
    if (transport.tempo_map != &program.tempo_map()) {
        result.code = AutomationCursorCode::TempoMapMismatch;
        return result;
    }

    const RendererProgramKey candidate{program.lane_id(), program.generation()};
    const auto candidate_instance_token = program.instance_token();
    AutomationProgramAdoption adoption = AutomationProgramAdoption::Unchanged;
    if (active_key_.generation == 0) {
        adoption = AutomationProgramAdoption::Adopted;
    } else if (candidate == active_key_ && candidate_instance_token == active_instance_token_) {
        adoption = AutomationProgramAdoption::Unchanged;
    } else if (is_monotonic_renderer_adoption(active_key_, candidate)) {
        adoption = AutomationProgramAdoption::Adopted;
    } else {
        result.code = AutomationCursorCode::AdoptionRejected;
        result.adoption = AutomationProgramAdoption::Rejected;
        return result;
    }

    const bool block_sequence_reset =
        has_block_index_ && transport.block_index != last_block_index_ + 1u;
    const bool stopped_seed = adoption == AutomationProgramAdoption::Adopted ||
                              block_sequence_reset || transport.ranges[0].discontinuity;
    const auto active_ranges = static_cast<std::uint8_t>(
        transport.is_playing ? transport.range_count : (stopped_seed ? 1u : 0u));

    if (program.empty() || active_ranges == 0) {
        active_key_ = candidate;
        active_instance_token_ = candidate_instance_token;
        has_block_index_ = true;
        last_block_index_ = transport.block_index;
        result.adoption = adoption;
        return result;
    }
    std::uint64_t intersecting_segments = 0;
    for (std::uint8_t index = 0; index < active_ranges; ++index) {
        const auto frames = transport.is_playing ? transport.ranges[index].frame_count : 1u;
        intersecting_segments +=
            (transport.ranges[index].host_beat_mapping
                 ? host_mapped_segments_intersecting(program, transport.ranges[index], frames)
                 : segments_intersecting(program, transport.ranges[index], frames))
                .size();
        result.intersecting_segments = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            intersecting_segments, std::numeric_limits<std::uint32_t>::max()));
        if (intersecting_segments > max_intersecting_segments) {
            result.code = AutomationCursorCode::WorkCapacityExceeded;
            return result;
        }
    }
    std::array<RangeTopology, 2> topologies{};
    std::array<std::uint32_t, 2> selected_refinements{};
    // Every active range emits a seed in addition to its mandatory knots.
    std::uint32_t mandatory_total = active_ranges;
    std::uint32_t refinable_total = 0;
    for (std::uint8_t index = 0; index < active_ranges; ++index) {
        const auto frames = transport.is_playing ? transport.ranges[index].frame_count : 1u;
        topologies[index] =
            transport.ranges[index].host_beat_mapping
                ? host_mapped_range_topology(program, transport.ranges[index], frames)
                : range_topology(program, transport.ranges[index], frames);
        mandatory_total += topologies[index].mandatory;
        refinable_total += topologies[index].refinable;
    }
    result.candidate_points = mandatory_total + refinable_total;
    const auto usable_capacity = static_cast<std::uint32_t>(
        std::min<std::size_t>(output.size(), std::numeric_limits<std::uint32_t>::max()));
    if (usable_capacity < mandatory_total) {
        result.code = AutomationCursorCode::InsufficientCapacity;
        return result;
    }
    const auto selected_refinement_total =
        std::min(usable_capacity - mandatory_total, refinable_total);
    std::uint32_t selected_total = 0;
    while (selected_total < selected_refinement_total) {
        std::uint8_t best = 0;
        std::uint32_t best_remaining = 0;
        for (std::uint8_t index = 0; index < active_ranges; ++index) {
            const auto remaining = topologies[index].refinable - selected_refinements[index];
            if (remaining > best_remaining) {
                best = index;
                best_remaining = remaining;
            }
        }
        if (best_remaining == 0)
            break;
        ++selected_refinements[best];
        ++selected_total;
    }

    std::array<std::uint32_t, 2> selection_starts{};
    std::array<std::uint32_t, 2> selection_counts{};
    std::uint32_t selected = 0;
    for (std::uint8_t range_index = 0; range_index < active_ranges; ++range_index) {
        const auto& range = transport.ranges[range_index];
        const auto frames = transport.is_playing ? range.frame_count : 1u;
        selection_starts[range_index] = selected;
        const auto selection_count =
            1u + topologies[range_index].mandatory + selected_refinements[range_index];
        selection_counts[range_index] =
            range.host_beat_mapping
                ? populate_host_mapped_range_selection(
                      program, range, frames, topologies[range_index].refinable,
                      selected_refinements[range_index], output.subspan(selected, selection_count))
                : populate_range_selection(
                      program, range, frames, topologies[range_index].refinable,
                      selected_refinements[range_index], output.subspan(selected, selection_count));
        selected += selection_counts[range_index];
    }

    std::uint32_t emitted = 0;
    for (std::uint8_t range_index = 0; range_index < active_ranges; ++range_index) {
        const auto& range = transport.ranges[range_index];
        const auto host_segments =
            range.host_beat_mapping
                ? host_mapped_segments_intersecting(program, range, range.frame_count)
                : AutomationSegmentView{};
        timebase::TempoCursor tempo(program.tempo_map());
        EvaluatedPoint previous;
        std::size_t segment_index = 0;
        bool have_previous = false;
        const auto selection_end = selection_starts[range_index] + selection_counts[range_index];
        for (auto selection = selection_starts[range_index]; selection < selection_end;
             ++selection) {
            const auto selected_point = output[selection];
            const auto frame = selected_point.sample_offset - range.sample_offset;
            EvaluatedPoint point;
            if (range.host_beat_mapping) {
                auto document_tick_offset = host_mapped_tick_offset_at_output_offset(range, frame);
                auto knot_tick_offset = document_tick_offset;
                if (selected_point.transition == AutomationTransition::Immediate ||
                    (frame == 0u && range.host_ticks_per_frame > 0.0)) {
                    (void)host_mapped_mandatory_tick_at_frame(host_segments, range, frame,
                                                              knot_tick_offset);
                    // A seed can admit a knot ahead of its sample, but a carried
                    // event prefix must not rewind an ongoing continuous segment.
                    document_tick_offset = frame == 0u
                                               ? std::max(document_tick_offset, knot_tick_offset)
                                               : knot_tick_offset;
                }
                point = evaluate_host_mapped(program, range.timeline_tick_start,
                                             document_tick_offset, segment_index);
            } else {
                point = evaluate(program, add_saturating(range.timeline_sample_start, frame), tempo,
                                 selection == selection_starts[range_index], segment_index);
            }
            if (!have_previous) {
                output[emitted++] = {selected_point.sample_offset, point.value,
                                     AutomationTransition::Seed};
                previous = point;
                have_previous = true;
                continue;
            }
            const auto transition =
                transition_between(program.segments(), previous.segment_index, point.segment_index,
                                   range.host_beat_mapping);
            const bool unchanged = std::bit_cast<std::uint32_t>(previous.value) ==
                                   std::bit_cast<std::uint32_t>(point.value);
            const bool mandatory = selected_point.transition == AutomationTransition::Immediate;
            if (unchanged && !mandatory)
                continue;
            output[emitted++] = {selected_point.sample_offset, point.value, transition};
            previous = point;
        }
    }

    active_key_ = candidate;
    active_instance_token_ = candidate_instance_token;
    has_block_index_ = true;
    last_block_index_ = transport.block_index;
    result.adoption = adoption;
    result.emitted_events = emitted;
    result.code = selected_refinement_total < refinable_total ? AutomationCursorCode::Coalesced
                                                              : AutomationCursorCode::Ok;
    return result;
}

} // namespace pulp::playback
