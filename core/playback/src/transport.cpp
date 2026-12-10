#include <pulp/playback/metronome.hpp>
#include <pulp/playback/transport.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>

#include "wide_unsigned.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace pulp::playback {
namespace {

constexpr std::int64_t kHostTimeRoundingToleranceMicros = 1;

long double host_time_distance(std::int64_t lhs, std::int64_t rhs) noexcept {
    // Subtract in the integer domain before converting: long double can be
    // binary64 and lose adjacent microseconds near either signed clock edge.
    // Unsigned subtraction also covers distances larger than INT64_MAX.
    if (lhs >= rhs)
        return static_cast<long double>(static_cast<std::uint64_t>(lhs) -
                                        static_cast<std::uint64_t>(rhs));
    return -static_cast<long double>(static_cast<std::uint64_t>(rhs) -
                                     static_cast<std::uint64_t>(lhs));
}

detail::WideUnsigned frame_duration_numerator(std::uint64_t frames,
                                              std::uint64_t rate_denominator) noexcept {
    const auto product = detail::multiply_wide(frames, rate_denominator);
    const auto low = detail::multiply_wide(product.low, 1'000'000);
    const auto high = detail::multiply_wide(product.high, 1'000'000);
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    // F*Q*1e6 can exceed 128 bits. Every timestamp comparison below is
    // strictly below 2^128-1, so this sentinel preserves its exact ordering.
    if (high.high != 0 || high.low > maximum - low.high)
        return {maximum, maximum};
    return {low.high + high.low, low.low};
}

struct HostInterval {
    bool proves_continuity = false;
    bool could_omit_frame = false;
    bool confirmed_gap = false;
    bool definitively_early = false;
};

HostInterval classify_host_interval(std::int64_t next, std::int64_t previous, std::uint64_t frames,
                                    timebase::RationalRate rate) noexcept {
    // With a nonzero accepted frame count and a rate below 1 MHz, equal or
    // decreasing rounded timestamps cannot describe continuous callbacks.
    if (next <= previous)
        return {.definitively_early = true};
    const auto elapsed = static_cast<std::uint64_t>(next) - static_cast<std::uint64_t>(previous);
    const auto lower = detail::multiply_wide(elapsed - 1, rate.numerator);
    auto upper = detail::multiply_wide(elapsed, rate.numerator);
    const auto before_add = upper.low;
    upper.low += rate.numerator;
    upper.high += upper.low < before_add;
    // E spans [1, UINT64_MAX]; even (E+1)*P <= 2^128-2^64.
    // Compare (E-1)*P <= F*1e6*Q <= (E+1)*P for the one-us
    // endpoint rounding window. Omission fits iff (F+1)*1e6*Q <= (E+1)*P.
    // F is either uint32 callback frames or a nonnegative int64 accumulator,
    // so its unsigned increment cannot overflow.
    const auto duration = frame_duration_numerator(frames, rate.denominator);
    const auto next_frame = frame_duration_numerator(frames + 1, rate.denominator);
    const bool late = detail::wide_less(duration, lower);
    const bool early = detail::wide_less(upper, duration);
    const bool omission = !detail::wide_less(upper, next_frame);
    // As with late input, retain small host jitter outside the rounding window
    // unless it can account for a whole repeated frame. Tightening that policy
    // to the rounding window alone would cancel existing continuous captures.
    const bool overlap =
        early && frames != 0 &&
        !detail::wide_less(frame_duration_numerator(frames - 1, rate.denominator), lower);
    return {!late && !early && !omission, omission, late && omission, early && overlap};
}

bool valid_meter(MeterSignature meter) noexcept {
    if (meter.numerator <= 0 || meter.denominator <= 0)
        return false;
    const auto denominator = static_cast<std::uint32_t>(meter.denominator);
    return (denominator & (denominator - 1)) == 0;
}

bool round_ticks(long double ticks, timebase::TickPosition& result) noexcept {
    if (!std::isfinite(ticks))
        return false;
    const auto rounded = std::round(ticks);
    const auto minimum = static_cast<long double>(std::numeric_limits<std::int64_t>::min());
    // Use an exclusive, exactly representable 2^63 upper bound. On platforms
    // where long double aliases double, converting INT64_MAX to long double can
    // itself round to 2^63 and make an inclusive comparison unsafe.
    const auto maximum_exclusive = -minimum;
    if (rounded < minimum || !(rounded < maximum_exclusive))
        return false;
    result.value = static_cast<std::int64_t>(rounded);
    return true;
}

long double host_ticks(double beat) noexcept {
    const auto ticks = static_cast<long double>(beat) * timebase::kTicksPerQuarter;
    const auto nearest = std::round(ticks);
    // Recover an authored integral tick only when it encodes to this exact
    // producer beat. This also works at large beats without a growing snap band.
    return static_cast<double>(nearest / timebase::kTicksPerQuarter) == beat ? nearest : ticks;
}

bool beats_to_ticks(double beats, timebase::TickPosition& result) noexcept {
    return round_ticks(static_cast<long double>(beats) * timebase::kTicksPerQuarter, result);
}

double ticks_to_beats(timebase::TickPosition ticks) noexcept {
    return static_cast<double>(ticks.value) / static_cast<double>(timebase::kTicksPerQuarter);
}

struct HostLoopPosition {
    long double cycle_offset;
    long double phase;
    long double local_tick;
};

HostLoopPosition reduce_host_loop(long double tick, long double start, long double end,
                                  long double length) noexcept {
    // A distant loop start can erase the fractional tick or round across the
    // first wrap. Keep the original coordinate until the loop actually wraps.
    if (tick < end)
        return {0.0L, 0.0L, tick};
    const auto past_end = tick - end;
    if (past_end < length)
        return {length, past_end, start + past_end};

    // Derive the cycle from the same remainder that owns the half-open phase.
    const auto relative_tick = tick - start;
    const auto phase = std::fmod(relative_tick, length);
    return {relative_tick - phase, phase, start + phase};
}

bool beat_fits_tick_domain(double beat) noexcept {
    timebase::TickPosition ignored;
    return beats_to_ticks(beat, ignored);
}

bool beats_nearly_equal(double lhs, double rhs, double absolute_floor) noexcept {
    const auto magnitude = std::max({1.0, std::abs(lhs), std::abs(rhs)});
    const auto numeric_floor = 8.0 * std::numeric_limits<double>::epsilon() * magnitude;
    return std::abs(lhs - rhs) <= std::max(absolute_floor, numeric_floor);
}

std::int64_t saturating_add(std::int64_t value, std::uint32_t increment) noexcept {
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    if (value > maximum - static_cast<std::int64_t>(increment))
        return maximum;
    return value + static_cast<std::int64_t>(increment);
}

std::uint64_t distance(timebase::SamplePosition start, timebase::SamplePosition end) noexcept {
    if (end.value <= start.value)
        return 0;
    return static_cast<std::uint64_t>(end.value) - static_cast<std::uint64_t>(start.value);
}

std::uint32_t project_host_frame(long double tick, long double start, long double end,
                                 std::uint32_t frames, long double epsilon) noexcept {
    if (!(tick > start))
        return 0;
    if (tick >= end)
        return frames;

    const auto span = end - start;
    const auto projected = (tick - start) * frames / span;
    if (!(projected > 0.0L))
        return 0;
    const auto nearest = std::round(projected);
    // Correct endpoint roundoff near a frame boundary. Cap it in frame units
    // so large absolute tick positions cannot round up real fractional onsets.
    const auto frame_error = std::min(
        1.0e-8L, 2.0L * epsilon * std::max(std::abs(start), std::abs(end)) * frames / span);
    const auto frame =
        std::abs(projected - nearest) <= frame_error ? nearest : std::floor(projected);
    return static_cast<std::uint32_t>(frame);
}

std::uint32_t project_host_range_frame(long double tick, const TransportRange& range) noexcept {
    const auto window_start = range.has_precise_host_ticks
                                  ? static_cast<long double>(range.host_tick_start)
                                  : static_cast<long double>(range.timeline_tick_start.value);
    const auto window_end = range.has_precise_host_ticks
                                ? static_cast<long double>(range.host_tick_end)
                                : static_cast<long double>(range.timeline_tick_end.value);
    if (!(tick > window_start))
        return 0;
    if (tick >= window_end)
        return range.frame_count;
    const auto start = range.host_ticks_per_frame > 0.0
                           ? static_cast<long double>(range.host_sample_tick_start)
                           : window_start;
    const auto end =
        range.host_ticks_per_frame > 0.0
            ? start + static_cast<long double>(range.host_ticks_per_frame) * range.frame_count
            : window_end;
    return project_host_frame(tick, start, end, range.frame_count,
                              range.has_precise_host_ticks
                                  ? std::numeric_limits<double>::epsilon()
                                  : std::numeric_limits<long double>::epsilon());
}

timebase::BarPosition bar_at_tick(timebase::TickPosition tick, timebase::TickPosition anchor_tick,
                                  timebase::BarPosition anchor_bar, MeterSignature meter) noexcept {
    const long double ticks_per_bar = static_cast<long double>(timebase::kTicksPerQuarter) *
                                      static_cast<long double>(meter.numerator) * 4.0L /
                                      static_cast<long double>(meter.denominator);
    const long double relative_tick =
        static_cast<long double>(tick.value) - static_cast<long double>(anchor_tick.value);
    const long double projected =
        static_cast<long double>(anchor_bar.value) + std::floor(relative_tick / ticks_per_bar);
    if (projected >= static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
        return {std::numeric_limits<std::int64_t>::max()};
    if (projected <= static_cast<long double>(std::numeric_limits<std::int64_t>::min()))
        return {std::numeric_limits<std::int64_t>::min()};
    return {static_cast<std::int64_t>(projected)};
}

TransportPlayhead playhead_from_block(const TransportSnapshot& snapshot) noexcept {
    TransportPlayhead reading;
    reading.playback_epoch = snapshot.playback_epoch;
    reading.position = snapshot.ranges[0].timeline_tick_start;
    reading.loop = snapshot.loop;
    reading.tempo_bpm = snapshot.tempo_bpm;
    reading.is_playing = snapshot.is_playing;
    reading.scrubbing = snapshot.scrubbing;
    return reading;
}

} // namespace

TransportError detail::advance_playback_epoch(std::uint64_t& epoch) noexcept {
    if (epoch == std::numeric_limits<std::uint64_t>::max())
        return TransportError::PlaybackEpochExhausted;
    ++epoch;
    return TransportError::None;
}

bool valid_transport_ranges(const TransportSnapshot& transport) noexcept {
    if (transport.tempo_map == nullptr || transport.frame_count == 0 ||
        transport.frame_count >
            static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) ||
        transport.range_count == 0 || transport.range_count > transport.ranges.size() ||
        (transport.has_precise_host_loop &&
         (!std::isfinite(transport.host_loop_start_beats) ||
          !std::isfinite(transport.host_loop_end_beats) ||
          !(transport.host_loop_start_beats < transport.host_loop_end_beats))))
        return false;
    std::uint64_t expected_offset = 0;
    for (std::uint8_t index = 0; index < transport.range_count; ++index) {
        const auto& range = transport.ranges[index];
        if (range.frame_count == 0 || range.sample_offset != expected_offset)
            return false;
        if (index == 0) {
            if (range.playback_epoch != transport.playback_epoch)
                return false;
        } else {
            const auto previous_epoch = transport.ranges[index - 1].playback_epoch;
            const bool same_epoch = range.playback_epoch == previous_epoch;
            const bool next_epoch =
                previous_epoch != std::numeric_limits<std::uint64_t>::max() &&
                range.playback_epoch == previous_epoch + 1;
            if (!same_epoch && (!transport.scrubbing || !range.discontinuity || !next_epoch))
                return false;
        }
        if (range.has_precise_host_ticks &&
            (!range.host_beat_mapping || !std::isfinite(range.host_tick_start) ||
             !std::isfinite(range.host_tick_end) ||
             (transport.is_playing ? range.host_tick_end < range.host_tick_start
                                   : range.host_tick_end != range.host_tick_start)))
            return false;
        if (range.host_ticks_per_frame != 0.0 &&
            (!range.has_precise_host_ticks || !std::isfinite(range.host_sample_tick_start) ||
             !std::isfinite(range.host_ticks_per_frame) || range.host_ticks_per_frame < 0.0))
            return false;
        expected_offset += range.frame_count;
        if (expected_offset > transport.frame_count || (index != 0 && !range.discontinuity))
            return false;
    }
    return expected_offset == transport.frame_count;
}

long double
host_mapped_document_sample_at_output_offset(const TransportRange& range,
                                             const timebase::CompiledTempoMap& tempo_map,
                                             std::uint32_t output_offset) noexcept {
    if (range.frame_count == 0)
        return static_cast<long double>(
            tempo_map.ticks_to_samples(range.timeline_tick_start).value);
    const auto clamped = std::min(output_offset, range.frame_count);
    const auto fraction =
        static_cast<long double>(clamped) / static_cast<long double>(range.frame_count);
    const auto tick_start = range.has_precise_host_ticks
                                ? static_cast<long double>(range.host_tick_start)
                                : static_cast<long double>(range.timeline_tick_start.value);
    const auto tick_end = range.has_precise_host_ticks
                              ? static_cast<long double>(range.host_tick_end)
                              : static_cast<long double>(range.timeline_tick_end.value);
    const auto fractional_tick =
        range.host_ticks_per_frame > 0.0
            ? static_cast<long double>(range.host_sample_tick_start) +
                  clamped * static_cast<long double>(range.host_ticks_per_frame)
            : tick_start + (tick_end - tick_start) * fraction;
    if (fractional_tick <= static_cast<long double>(std::numeric_limits<std::int64_t>::min()))
        return static_cast<long double>(
            tempo_map.ticks_to_samples({std::numeric_limits<std::int64_t>::min()}).value);
    if (fractional_tick >= static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
        return static_cast<long double>(
            tempo_map.ticks_to_samples({std::numeric_limits<std::int64_t>::max()}).value);
    return tempo_map.fractional_ticks_to_samples(fractional_tick);
}

bool host_mapped_output_offset_for_tick(const TransportRange& range,
                                        timebase::TickPosition document_tick,
                                        std::uint32_t& output_offset) noexcept {
    const auto tick_start = range.has_precise_host_ticks
                                ? static_cast<long double>(range.host_tick_start)
                                : static_cast<long double>(range.timeline_tick_start.value);
    const auto tick_end = range.has_precise_host_ticks
                              ? static_cast<long double>(range.host_tick_end)
                              : static_cast<long double>(range.timeline_tick_end.value);
    if (!range.host_beat_mapping || range.frame_count == 0 || !(tick_start < tick_end))
        return false;
    const auto document = static_cast<long double>(document_tick.value);
    if (document < tick_start || !(document < tick_end))
        return false;
    // MIDI passes only ticks inside the half-open range and needs an index
    // into the current block. Gates can also address the end boundary.
    output_offset = std::min(range.frame_count - 1, project_host_range_frame(document, range));
    return true;
}

std::uint32_t click_window_output_offset(const TransportRange& range,
                                         const timebase::CompiledTempoMap& tempo_map,
                                         timebase::SamplePosition sample) noexcept {
    if (!range.host_beat_mapping) {
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(
            distance(range.timeline_sample_start, sample), range.frame_count));
    }
    if (!range.has_precise_host_ticks)
        return 0;
    return project_host_range_frame(tempo_map.fractional_samples_to_ticks(sample.value), range);
}

std::uint32_t click_tick_output_offset(const TransportRange& range,
                                       const timebase::CompiledTempoMap& tempo_map,
                                       timebase::TickPosition tick) noexcept {
    if (!range.host_beat_mapping)
        return click_window_output_offset(range, tempo_map, tempo_map.ticks_to_samples(tick));
    if (!range.has_precise_host_ticks)
        return 0;
    return project_host_range_frame(static_cast<long double>(tick.value), range);
}

struct MasterTransport::BlockProjection {
    std::uint32_t frame_count = 0;
    bool playing = false;
    bool scrubbing = false;
    bool transport_changed = false;
    bool transport_started = false;
    bool reset_requested = false;
};

void MasterTransport::describe_projected_block(const DesiredState& desired,
                                               const BlockProjection& projection,
                                               TransportSnapshot& snapshot) const noexcept {
    snapshot.tempo_map = tempo_map_;
    snapshot.sample_rate = tempo_map_->sample_rate();
    snapshot.frame_count = projection.frame_count;
    snapshot.meter = desired.meter;
    snapshot.loop = desired.loop;
    snapshot.is_playing = projection.playing;
    snapshot.scrubbing = projection.scrubbing;
    snapshot.transport_changed = projection.transport_changed;
    snapshot.transport_started = projection.transport_started;
    snapshot.reset_requested = projection.reset_requested;
    snapshot.time_sig_changed = !first_block_ && desired.meter != previous_meter_;
}

void MasterTransport::accept_projected_block(timebase::TickPosition anchor_tick,
                                             TransportSnapshot& snapshot) noexcept {
    if (snapshot.meter != meter_anchor_signature_) {
        if (first_block_) {
            meter_anchor_tick_ = {};
            meter_anchor_bar_ = {};
        } else {
            meter_anchor_bar_ = bar_at_tick(anchor_tick, meter_anchor_tick_, meter_anchor_bar_,
                                            meter_anchor_signature_);
            meter_anchor_tick_ = anchor_tick;
        }
        meter_anchor_signature_ = snapshot.meter;
    }
    snapshot.block_index = block_index_++;
}

void MasterTransport::advance_projected_range(TransportSnapshot& snapshot,
                                              std::uint8_t index) noexcept {
    auto& range = snapshot.ranges[index];
    range.monotonic_start = monotonic_;
    range.monotonic_end = monotonic_ + (range.timeline_tick_end - range.timeline_tick_start);
    range.bar_start = bar_at_tick(range.timeline_tick_start, meter_anchor_tick_, meter_anchor_bar_,
                                  meter_anchor_signature_);
    range.tempo_changed = index == 0 ? !first_block_ && range.tempo_bpm != previous_tempo_bpm_
                                     : range.tempo_bpm != snapshot.ranges[index - 1].tempo_bpm;
    monotonic_ = range.monotonic_end;
    timeline_tick_ = range.timeline_tick_end;
    timeline_sample_ = tempo_map_->ticks_to_samples(timeline_tick_);
}

void MasterTransport::finish_projected_block(const DesiredState& desired,
                                             const BlockProjection& projection,
                                             TransportSnapshot& snapshot) noexcept {
    snapshot.playback_epoch = snapshot.ranges[0].playback_epoch;
    snapshot.tempo_bpm = snapshot.ranges[0].tempo_bpm;
    previous_tempo_bpm_ = snapshot.ranges[snapshot.range_count - 1].tempo_bpm;
    previous_playing_ = projection.playing;
    previous_scrubbing_ = projection.scrubbing;
    previous_meter_ = desired.meter;
    previous_loop_ = desired.loop;
    first_block_ = false;
}

void MasterTransport::publish_playhead(TransportPlayhead reading) noexcept {
    reading.sequence = ++playhead_sequence_;
    playhead_.write(reading);
}

TransportError MasterTransport::prepare(const timebase::CompiledTempoMap& tempo_map,
                                        const MasterTransportConfig& config) noexcept {
    reset();
    if (config.tempo_sync_source != nullptr &&
        (!std::isfinite(config.tempo_sync_quantum_beats) || config.tempo_sync_quantum_beats <= 0.0))
        return TransportError::InvalidTempoSyncConfig;
    if (playback_epoch_exhausted_)
        return TransportError::PlaybackEpochExhausted;
    tempo_map_ = &tempo_map;
    tempo_sync_source_ = config.tempo_sync_source;
    tempo_sync_quantum_beats_ = config.tempo_sync_quantum_beats;
    max_buffer_size_ = config.max_buffer_size;
    if (max_buffer_size_ == 0 ||
        max_buffer_size_ > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
        reset();
        return TransportError::InvalidFrameCount;
    }
    if (!valid_meter(config.meter)) {
        reset();
        return TransportError::InvalidMeter;
    }

    control_state_.meter = config.meter;
    control_state_.loop = config.loop;
    control_state_.position = config.initial_position;
    control_state_.playing = config.initially_playing;
    const auto loop_error = validate_loop(config.loop);
    if (loop_error != TransportError::None) {
        reset();
        return loop_error;
    }
    control_state_.prepared = true;
    control_state_.loop_sequence = ++loop_sequence_;

    tempo_cursor_.reset(tempo_map);
    timeline_sample_ = tempo_map.ticks_to_samples(config.initial_position);
    tempo_cursor_.seek(timeline_sample_);
    timeline_tick_ = config.initial_position;
    monotonic_ = {config.initial_position};
    meter_anchor_tick_ = {};
    meter_anchor_bar_ = {};
    meter_anchor_signature_ = config.meter;
    previous_playing_ = false;
    previous_meter_ = config.meter;
    previous_loop_ = config.loop;
    previous_tempo_bpm_ = tempo_cursor_.tempo_at_tick(config.initial_position);
    publish_desired();

    // State the transport's starting position now rather than leaving the
    // cleared reading reset() published readable until the first block. A view
    // that draws between prepare() and the first callback otherwise shows tick
    // zero at the default tempo, neither of which this transport was configured
    // with.
    TransportPlayhead initial;
    initial.playback_epoch = playback_epoch_;
    initial.position = config.initial_position;
    initial.loop = config.loop;
    initial.tempo_bpm = previous_tempo_bpm_;
    initial.is_playing = config.initially_playing;
    publish_playhead(initial);
    return TransportError::None;
}

TransportError MasterTransport::set_playing(bool playing) noexcept {
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    control_state_.playing = playing;
    ++control_state_.playing_generation;
    publish_desired();
    return TransportError::None;
}

TransportError MasterTransport::set_tempo_sync_tempo(double tempo_bpm) noexcept {
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    if (tempo_sync_source_ == nullptr)
        return TransportError::InvalidTempoSyncConfig;
    if (!std::isfinite(tempo_bpm) || tempo_bpm <= 0.0)
        return TransportError::InvalidTempo;
    control_state_.tempo_sync_tempo_bpm = tempo_bpm;
    ++control_state_.tempo_sync_tempo_generation;
    publish_desired();
    return TransportError::None;
}

TransportError MasterTransport::seek(timebase::TickPosition position) noexcept {
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    control_state_.position = position;
    // An explicit reposition during a drag is the same intent as moving the
    // anchor, so the two positions never disagree.
    if (control_state_.scrubbing)
        control_state_.scrub_position = position;
    ++control_state_.seek_generation;
    publish_desired();
    return TransportError::None;
}

TransportError MasterTransport::begin_scrub(std::uint32_t window_frames,
                                            timebase::TickPosition position) noexcept {
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    if (tempo_sync_source_ != nullptr)
        return TransportError::InvalidTempoSyncConfig;
    if (window_frames == 0)
        return TransportError::InvalidScrubWindow;
    if (window_frames < max_buffer_size_)
        return TransportError::ScrubWindowTooShortForMaximumBlock;
    control_state_.scrubbing = true;
    control_state_.scrub_window_frames = window_frames;
    control_state_.scrub_position = position;
    ++control_state_.scrub_generation;
    publish_desired();
    return TransportError::None;
}

TransportError MasterTransport::scrub_to(timebase::TickPosition position) noexcept {
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    if (!control_state_.scrubbing)
        return TransportError::NotScrubbing;
    control_state_.scrub_position = position;
    publish_desired();
    return TransportError::None;
}

TransportError MasterTransport::end_scrub() noexcept {
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    // scrub_position is deliberately retained: begin_block parks the playhead
    // on it as the drag releases.
    control_state_.scrubbing = false;
    publish_desired();
    return TransportError::None;
}

TransportError MasterTransport::set_loop(LoopRegion loop) noexcept {
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    const auto error = validate_loop(loop);
    if (error != TransportError::None)
        return error;
    control_state_.loop = loop;
    control_state_.loop_sequence = ++loop_sequence_;
    publish_desired();
    return TransportError::None;
}

TransportError MasterTransport::set_meter(MeterSignature meter) noexcept {
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    if (!valid_meter(meter))
        return TransportError::InvalidMeter;
    control_state_.meter = meter;
    publish_desired();
    return TransportError::None;
}

TransportError MasterTransport::validate_loop(LoopRegion loop) const noexcept {
    if (!loop.enabled)
        return TransportError::None;
    if (!(loop.start < loop.end))
        return TransportError::InvalidLoop;

    const auto start = tempo_map_->ticks_to_samples(loop.start);
    const auto end = tempo_map_->ticks_to_samples(loop.end);
    const auto length = distance(start, end);
    if (length == 0)
        return TransportError::InvalidLoop;
    if (length < max_buffer_size_)
        return TransportError::LoopTooShortForMaximumBlock;
    return TransportError::None;
}

void MasterTransport::publish_desired() noexcept {
    desired_.write(control_state_);
}

TransportError MasterTransport::begin_block(std::uint32_t frame_count,
                                            TransportSnapshot& snapshot) noexcept {
    return begin_block(frame_count, TempoSyncHostTime{}, snapshot);
}

TransportError MasterTransport::begin_block(std::uint32_t frame_count,
                                            TempoSyncHostTime output_host_time,
                                            TransportSnapshot& snapshot) noexcept {
    if (tempo_sync_source_ == nullptr)
        return begin_internal_block(frame_count, snapshot);
    if (output_host_time.source_ != tempo_sync_source_) {
        if (frame_count != 0 && frame_count <= max_buffer_size_) {
            auto ready = HostCallbackState::Ready;
            host_callback_state_.compare_exchange_strong(ready, HostCallbackState::TokenRefused,
                                                         std::memory_order_relaxed);
        }
        return TransportError::TempoSyncHostTimeRequired;
    }

    const auto callback_state =
        host_callback_state_.exchange(HostCallbackState::InFlight, std::memory_order_relaxed);
    if (callback_state == HostCallbackState::InFlight)
        return TransportError::InvalidTempoSyncState;

    // Missing/foreign tokens cannot identify a callback. Rounded timestamps can
    // overlap the intervals for a retry and an omitted frame. Keep transport
    // retry semantics, but require affirmative continuity before sealing a take.
    const auto rate = tempo_map_->sample_rate();
    const bool has_accepted_boundary = last_tempo_sync_frame_count_ != 0;
    // Distinct continuous boundaries must have increasing rounded timestamps.
    static_assert(timebase::kMaximumCompiledSampleRate < 1'000'000);
    const bool stale_boundary =
        has_accepted_boundary && output_host_time.micros_ <= last_tempo_sync_host_time_micros_;
    // Adjacent boundaries can rule out an omission that still fits the
    // cumulative timestamp, including after an untrusted token refusal.
    const auto adjacent =
        has_accepted_boundary
            ? classify_host_interval(output_host_time.micros_, last_tempo_sync_host_time_micros_,
                                     last_tempo_sync_frame_count_, rate)
            : HostInterval{};
    const bool adjacent_continuity = has_accepted_boundary && adjacent.proves_continuity;
    const bool confirmed_gap =
        has_expected_tempo_sync_beat_ && !adjacent_continuity &&
        tempo_sync_frame_anchor_.missed_callback(output_host_time.micros_, rate);
    // The projection anchor advances only while playing. Stopped callbacks
    // still supply input to a delayed capture tail, so use accepted boundaries
    // independently of beat expectation once that anchor is no longer current.
    const bool possible_gap =
        has_accepted_boundary && !adjacent_continuity &&
        (stale_boundary || adjacent.definitively_early || confirmed_gap ||
         (has_expected_tempo_sync_beat_
              ? tempo_sync_frame_anchor_.could_omit_frame(output_host_time.micros_, rate)
              : adjacent.could_omit_frame));
    // A failed backend call already consumed a block identity.
    const bool capture_gap =
        callback_state != HostCallbackState::CaptureFailed &&
        (stale_boundary || possible_gap ||
         (callback_state == HostCallbackState::TokenRefused && has_accepted_boundary &&
          !adjacent_continuity &&
          (!has_expected_tempo_sync_beat_ ||
           !tempo_sync_frame_anchor_.proves_continuity(output_host_time.micros_, rate))));

    const auto next_block_index = block_index_;
    const auto error = begin_tempo_synced_block(frame_count, output_host_time.micros_,
                                                confirmed_gap, possible_gap, snapshot);
    // Capture must see a gap even when the next host beat is close enough to
    // stay in the same epoch. Multiple untrusted refusals coalesce into one gap.
    if (error == TransportError::None && capture_gap)
        snapshot.block_index = block_index_++;
    else if (error != TransportError::None && block_index_ == next_block_index)
        ++block_index_;
    if (error == TransportError::None) {
        last_tempo_sync_host_time_micros_ = output_host_time.micros_;
        last_tempo_sync_frame_count_ = frame_count;
    }
    host_callback_state_.store(error == TransportError::None ? HostCallbackState::Ready
                                                             : HostCallbackState::CaptureFailed,
                               std::memory_order_relaxed);
    return error;
}

TransportError MasterTransport::begin_internal_block(std::uint32_t frame_count,
                                                     TransportSnapshot& snapshot) noexcept {
    runtime::ScopedNoAlloc no_alloc_guard;
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    if (frame_count == 0 || frame_count > max_buffer_size_)
        return TransportError::InvalidFrameCount;
    if (playback_epoch_exhausted_)
        return TransportError::PlaybackEpochExhausted;

    const auto desired = desired_.read();

    // Leaving scrub parks the playhead on the anchor the drag released on,
    // never mid-window. A seek published in the same control window is the
    // later, more explicit intent, so it is applied afterwards and wins.
    const bool scrub_entered = desired.scrubbing && !previous_scrubbing_;
    const bool scrub_exited = !desired.scrubbing && previous_scrubbing_;
    const bool scrub_generation_changed =
        desired.scrub_generation != applied_scrub_generation_;
    const bool seeked = desired.seek_generation != applied_seek_generation_;
    const bool advancing = desired.scrubbing || desired.playing;
    const bool transport_started = advancing && (first_block_ || !previous_playing_);
    const bool loop_changed = desired.loop != previous_loop_;
    const bool block_epoch_change =
        seeked || transport_started || scrub_entered || scrub_exited || loop_changed;
    const bool scrub_anchor_change =
        desired.scrubbing && !scrub_entered && !(seeked && desired.scrubbing) &&
        has_applied_scrub_position_ &&
        (scrub_generation_changed || desired.scrub_position != applied_scrub_position_) &&
        (scrub_generation_changed || scrub_window_remaining_ == 0 ||
         frame_count > scrub_window_remaining_);
    const auto required_epochs =
        static_cast<std::uint64_t>(block_epoch_change) +
        static_cast<std::uint64_t>(scrub_anchor_change);
    if (required_epochs > std::numeric_limits<std::uint64_t>::max() - playback_epoch_)
        return TransportError::PlaybackEpochExhausted;
    if (scrub_exited) {
        timeline_sample_ = tempo_map_->ticks_to_samples(desired.scrub_position);
        tempo_cursor_.seek(timeline_sample_);
        timeline_tick_ = desired.scrub_position;
        pending_discontinuity_ = true;
        scrub_window_remaining_ = 0;
    }

    // A fresh drag abandons the window in flight; moving an existing drag does
    // not, which is what keeps the anchor latched to window boundaries.
    if (scrub_generation_changed) {
        applied_scrub_generation_ = desired.scrub_generation;
        scrub_window_remaining_ = 0;
    }

    if (seeked) {
        timeline_sample_ = tempo_map_->ticks_to_samples(desired.position);
        tempo_cursor_.seek(timeline_sample_);
        timeline_tick_ = desired.position;
        applied_seek_generation_ = desired.seek_generation;
        pending_discontinuity_ = true;
        // An explicit reposition outranks the window in flight: the next scrub
        // window starts at the seek target instead of finishing the old one.
        scrub_window_remaining_ = 0;
    }

    // Scrubbing moves the playhead whether or not the musical transport rolls.
    if (block_epoch_change)
        (void)detail::advance_playback_epoch(playback_epoch_);
    if (scrub_entered || (seeked && desired.scrubbing)) {
        applied_scrub_position_ = desired.scrub_position;
        has_applied_scrub_position_ = true;
    } else if (scrub_exited) {
        has_applied_scrub_position_ = false;
    }

    BlockProjection projection;
    projection.frame_count = frame_count;
    projection.playing = advancing;
    projection.scrubbing = desired.scrubbing;
    projection.transport_changed =
        !first_block_ &&
        (advancing != previous_playing_ || desired.loop.enabled != previous_loop_.enabled);
    projection.transport_started = transport_started;
    // Entering and leaving scrub are hard repositions. The window restarts in
    // between are not: they recur many times a second, and a per-grain state
    // reset would wipe consumer state that the plain discontinuity already
    // describes correctly.
    projection.reset_requested = seeked || scrub_entered || scrub_exited || loop_changed;
    if (seeked || projection.transport_started || scrub_entered || scrub_exited ||
        loop_changed ||
        !advancing || desired.scrubbing || !desired.loop.enabled)
        loop_pass_index_ = 0;
    snapshot = {};
    describe_projected_block(desired, projection, snapshot);
    accept_projected_block(timeline_tick_, snapshot);

    auto make_range = [&](std::uint32_t offset, std::uint32_t count, bool discontinuity,
                          const timebase::TickPosition* forced_end_tick = nullptr) {
        auto& range = snapshot.ranges[snapshot.range_count];
        range.sample_offset = offset;
        range.frame_count = count;
        range.timeline_sample_start = timeline_sample_;
        range.timeline_tick_start = timeline_tick_;
        range.tempo_bpm = tempo_cursor_.tempo_at_tick(range.timeline_tick_start);
        range.discontinuity = discontinuity;
        range.playback_epoch = playback_epoch_;
        range.loop_pass_index =
            advancing && !desired.scrubbing && desired.loop.enabled ? loop_pass_index_ : 0;
        auto end_sample = timeline_sample_;
        if (advancing) {
            end_sample = {saturating_add(timeline_sample_.value, count)};
            range.timeline_tick_end = forced_end_tick != nullptr
                                          ? *forced_end_tick
                                          : tempo_cursor_.advance(end_sample).tick;
            if (range.timeline_tick_end < range.timeline_tick_start)
                range.timeline_tick_end = range.timeline_tick_start;
        } else {
            range.timeline_tick_end = range.timeline_tick_start;
        }
        advance_projected_range(snapshot, snapshot.range_count);
        ++snapshot.range_count;
        // The internal clock owns an exact sample cursor. Preserve it instead of
        // round-tripping the projected tick through the tempo map.
        timeline_sample_ = end_sample;
    };

    // Restarting the window is structurally a loop wrap: reposition, mark a
    // discontinuity, and split the block. Consumers that already release notes
    // and reset readers on a wrap therefore need no scrub-specific handling.
    auto start_scrub_window = [&]() {
        const bool anchor_changed =
            has_applied_scrub_position_ &&
            (desired.scrub_position != applied_scrub_position_ ||
             (scrub_generation_changed && !scrub_entered && !(seeked && desired.scrubbing)));
        if (anchor_changed)
            (void)detail::advance_playback_epoch(playback_epoch_);
        applied_scrub_position_ = desired.scrub_position;
        has_applied_scrub_position_ = true;
        timeline_sample_ = tempo_map_->ticks_to_samples(desired.scrub_position);
        tempo_cursor_.seek(timeline_sample_);
        timeline_tick_ = desired.scrub_position;
        // Clamping to a full maximum block keeps "a block spans at most two
        // windows" a structural property of begin_block rather than something
        // only begin_scrub's validation guarantees.
        scrub_window_remaining_ = std::max(desired.scrub_window_frames, max_buffer_size_);
        pending_discontinuity_ = true;
    };

    if (desired.scrubbing) {
        if (scrub_window_remaining_ == 0)
            start_scrub_window();
        const auto first_count = std::min(frame_count, scrub_window_remaining_);
        make_range(0, first_count, pending_discontinuity_);
        pending_discontinuity_ = false;
        scrub_window_remaining_ -= first_count;

        const auto remaining = frame_count - first_count;
        if (remaining > 0) {
            start_scrub_window();
            make_range(first_count, remaining, true);
            pending_discontinuity_ = false;
            scrub_window_remaining_ -= remaining;
        }
    } else if (!desired.playing) {
        make_range(0, frame_count, pending_discontinuity_);
        pending_discontinuity_ = false;
    } else if (!desired.loop.enabled) {
        make_range(0, frame_count, pending_discontinuity_);
        pending_discontinuity_ = false;
    } else {
        const auto loop_start = tempo_map_->ticks_to_samples(desired.loop.start);
        const auto loop_end = tempo_map_->ticks_to_samples(desired.loop.end);
        if (timeline_sample_.value >= loop_end.value) {
            timeline_sample_ = loop_start;
            timeline_tick_ = desired.loop.start;
            tempo_cursor_.seek(loop_start);
            pending_discontinuity_ = true;
        }

        const auto until_wrap = distance(timeline_sample_, loop_end);
        const auto first_count =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(frame_count, until_wrap));
        if (first_count > 0) {
            const auto* forced_end =
                static_cast<std::uint64_t>(first_count) == until_wrap ? &desired.loop.end : nullptr;
            make_range(0, first_count, pending_discontinuity_, forced_end);
            pending_discontinuity_ = false;
        }

        const auto remaining = frame_count - first_count;
        if (remaining > 0) {
            timeline_sample_ = loop_start;
            timeline_tick_ = desired.loop.start;
            tempo_cursor_.seek(loop_start);
            ++loop_pass_index_;
            make_range(first_count, remaining, true);
        } else if (timeline_sample_ == loop_end) {
            timeline_sample_ = loop_start;
            timeline_tick_ = desired.loop.start;
            tempo_cursor_.seek(loop_start);
            ++loop_pass_index_;
            pending_discontinuity_ = true;
        }
    }

    finish_projected_block(desired, projection, snapshot);
    publish_playhead(playhead_from_block(snapshot));
    return TransportError::None;
}

long double
MasterTransport::TempoSyncFrameAnchor::sample_elapsed_micros(double sample_rate) const noexcept {
    return frames * 1'000'000.0L / sample_rate;
}

bool MasterTransport::TempoSyncFrameAnchor::missed_callback(
    std::int64_t next_host_time_micros, timebase::RationalRate sample_rate) const noexcept {
    // Retain the producer-end reanchor policy, but compare its one-frame
    // threshold exactly too. Zero frames here measures lateness past that end.
    if (classify_host_interval(next_host_time_micros, source_end_host_time_micros, 0, sample_rate)
            .confirmed_gap)
        return true;
    return classify_host_interval(next_host_time_micros, host_time_micros,
                                  static_cast<std::uint64_t>(frames), sample_rate)
        .confirmed_gap;
}

bool MasterTransport::TempoSyncFrameAnchor::could_omit_frame(
    std::int64_t next_host_time_micros, timebase::RationalRate sample_rate) const noexcept {
    return classify_host_interval(next_host_time_micros, host_time_micros,
                                  static_cast<std::uint64_t>(frames), sample_rate)
        .could_omit_frame;
}

bool MasterTransport::TempoSyncFrameAnchor::proves_continuity(
    std::int64_t next_host_time_micros, timebase::RationalRate sample_rate) const noexcept {
    return classify_host_interval(next_host_time_micros, host_time_micros,
                                  static_cast<std::uint64_t>(frames), sample_rate)
        .proves_continuity;
}

void MasterTransport::TempoSyncFrameAnchor::project(const TempoSyncBlockRequest& request,
                                                    const TempoSyncBlockState& state, bool reanchor,
                                                    long double& start, long double& end) noexcept {
    if (reanchor) {
        *this = {};
        host_time_micros = request.output_host_time_micros;
        source_end_host_time_micros = host_time_micros;
        source_beat_end = state.beat_start;
        tempo_bpm = state.tempo_bpm;
        tempo_tick = tick_end = start;
    }
    std::int64_t rounded_end = 0;
    if (!tempo_sync_block_end_host_time_micros(request, rounded_end))
        return;
    const auto elapsed_micros =
        host_time_distance(request.output_host_time_micros, host_time_micros);
    const auto exact_start = sample_elapsed_micros(request.sample_rate);
    const auto source_elapsed =
        host_time_distance(request.output_host_time_micros, source_end_host_time_micros);
    const auto rounded_beat_start =
        static_cast<double>(source_beat_end + source_elapsed * tempo_bpm / 60'000'000.0L);
    const auto rounded_beat_end = static_cast<double>(
        state.beat_start + host_time_distance(rounded_end, request.output_host_time_micros) *
                               state.tempo_bpm / 60'000'000.0L);
    // Recognize the producer's rounded clock before applying the sample clock.
    // A tempo change belongs to the same sample boundary as the previous end;
    // it changes the slope, not the host timestamp's quantization phase.
    const bool follows_rounded_clock =
        std::abs(elapsed_micros - exact_start) <= kHostTimeRoundingToleranceMicros &&
        beats_nearly_equal(state.beat_start, rounded_beat_start, 0.0) &&
        beats_nearly_equal(state.beat_end, rounded_beat_end, 0.0);
    if (follows_rounded_clock && state.tempo_bpm != tempo_bpm) {
        tempo_frame = frames;
        tempo_tick = tick_end;
    }
    const auto step = static_cast<long double>(state.tempo_bpm) * timebase::kTicksPerQuarter /
                      (60.0L * request.sample_rate);
    const auto projected_start = tempo_tick + (frames - tempo_frame) * step;
    const auto projected_end =
        tempo_tick + (saturating_add(frames, request.frame_count) - tempo_frame) * step;
    timebase::TickPosition ignored;
    if (follows_rounded_clock && projected_start < projected_end &&
        round_ticks(projected_start, ignored) && round_ticks(projected_end, ignored)) {
        start = projected_start;
        end = projected_end;
    } else {
        // Exact producers and real timestamp gaps retain their own endpoints.
        host_time_micros = request.output_host_time_micros;
        frames = 0;
        tempo_frame = request.frame_count;
        tempo_tick = end;
    }
    frames = saturating_add(frames, request.frame_count);
    source_end_host_time_micros = rounded_end;
    source_beat_end = state.beat_end;
    tempo_bpm = state.tempo_bpm;
    tick_end = end;
}

TransportError MasterTransport::begin_tempo_synced_block(std::uint32_t frame_count,
                                                         std::int64_t output_host_time_micros,
                                                         bool confirmed_callback_gap,
                                                         bool possible_callback_gap,
                                                         TransportSnapshot& snapshot) noexcept {
    runtime::ScopedNoAlloc no_alloc_guard;
    if (tempo_map_ == nullptr)
        return TransportError::NotPrepared;
    if (frame_count == 0 || frame_count > max_buffer_size_)
        return TransportError::InvalidFrameCount;
    if (playback_epoch_exhausted_)
        return TransportError::PlaybackEpochExhausted;
    if (tempo_sync_source_ == nullptr || !std::isfinite(tempo_sync_quantum_beats_) ||
        tempo_sync_quantum_beats_ <= 0.0)
        return TransportError::InvalidTempoSyncConfig;

    const auto desired = desired_.read();
    // A scrub window deliberately repositions on a private clock. Mixing that
    // with an active shared beat mapping would make neither clock authoritative.
    if (desired.scrubbing)
        return TransportError::InvalidTempoSyncConfig;

    TempoSyncBlockRequest request;
    request.output_host_time_micros = output_host_time_micros;
    request.frame_count = frame_count;
    request.sample_rate = static_cast<double>(tempo_map_->sample_rate().as_long_double());
    request.quantum_beats = tempo_sync_quantum_beats_;
    request.command.request_playing =
        desired.playing_generation != applied_tempo_sync_playing_generation_;
    request.command.playing = desired.playing;
    request.command.request_beat = desired.seek_generation != applied_tempo_sync_seek_generation_;
    request.command.beat = ticks_to_beats(desired.position);
    request.command.request_tempo =
        desired.tempo_sync_tempo_generation != applied_tempo_sync_tempo_generation_;
    request.command.tempo_bpm = desired.tempo_sync_tempo_bpm;
    if (!valid_tempo_sync_request(request))
        return TransportError::InvalidTempoSyncState;

    TempoSyncBlockState state;
    const auto source_error = tempo_sync_source_->capture_audio_block(request, state);
    if (source_error == TempoSyncError::BackendFailure || source_error == TempoSyncError::Disabled)
        return TransportError::TempoSyncUnavailable;
    if (source_error != TempoSyncError::None)
        return TransportError::InvalidTempoSyncState;
    // The source has accepted the commands even if the local projection fails.
    applied_tempo_sync_playing_generation_ = desired.playing_generation;
    applied_tempo_sync_seek_generation_ = desired.seek_generation;
    applied_tempo_sync_tempo_generation_ = desired.tempo_sync_tempo_generation;
    if (!valid_tempo_sync_state(state))
        return TransportError::InvalidTempoSyncState;
    const bool block_playing =
        project_tempo_sync_playing(request, state, previous_playing_).playing_for_block;
    if (!beat_fits_tick_domain(state.beat_start) ||
        (block_playing && !beat_fits_tick_domain(state.beat_end)))
        return TransportError::InvalidTempoSyncState;
    const bool explicit_seek = desired.seek_generation != applied_seek_generation_;
    const auto continuity_tolerance =
        std::max(1.0e-9, 2.0 * state.tempo_bpm / (60.0 * request.sample_rate));
    const bool inferred_jump =
        has_expected_tempo_sync_beat_ && block_playing &&
        !beats_nearly_equal(state.beat_start, tempo_sync_frame_anchor_.source_beat_end,
                            continuity_tolerance);
    const bool loop_changed = !first_block_ && desired.loop != previous_loop_;
    const bool transport_started = block_playing && (first_block_ || !previous_playing_);
    const bool playback_epoch_changed =
        explicit_seek || inferred_jump || transport_started || loop_changed;
    auto next_epoch = playback_epoch_;
    if (playback_epoch_changed &&
        detail::advance_playback_epoch(next_epoch) != TransportError::None) {
        playback_epoch_exhausted_ = true;
        return TransportError::PlaybackEpochExhausted;
    }
    auto next_loop_pass = block_playing && !playback_epoch_changed ? loop_pass_index_ : 0;

    const auto previous_source_end = tempo_sync_frame_anchor_.tick_end;
    auto next_frame_anchor = tempo_sync_frame_anchor_;
    auto source_start = host_ticks(state.beat_start);
    auto source_end = block_playing ? host_ticks(state.beat_end) : source_start;
    if (block_playing)
        next_frame_anchor.project(request, state, playback_epoch_changed || confirmed_callback_gap,
                                  source_start, source_end);
    const auto ticks_per_frame = (source_end - source_start) / frame_count;
    auto local_start = source_start;
    auto sample_tick_start = source_start;
    auto local_end = source_end;
    long double loop_start = 0.0L;
    long double loop_end = 0.0L;
    long double ticks_to_wrap = 0.0L;
    long double ticks_after_wrap = 0.0L;
    auto source_span = source_end - source_start;
    bool crosses_loop = false;
    bool ends_at_loop = false;
    bool wraps_between_blocks = false;
    if (block_playing && desired.loop.enabled) {
        loop_start = desired.loop.start.value;
        loop_end = desired.loop.end.value;
        const auto loop_length = loop_end - loop_start;
        if (!(loop_length > 0.0) ||
            (source_span > loop_length &&
             !beats_nearly_equal(static_cast<double>(source_span / timebase::kTicksPerQuarter),
                                 static_cast<double>(loop_length / timebase::kTicksPerQuarter),
                                 1.0e-9)))
            return TransportError::LoopTooShortForMaximumBlock;

        auto start = reduce_host_loop(source_start, loop_start, loop_end, loop_length);
        const auto end = reduce_host_loop(source_end, loop_start, loop_end, loop_length);
        if (has_expected_tempo_sync_beat_ && !playback_epoch_changed) {
            const auto previous =
                reduce_host_loop(previous_source_end, loop_start, loop_end, loop_length);
            // An uncorrected timestamp gap can straddle a wrap. An overlap can
            // instead put the next callback just before a wrap already emitted.
            wraps_between_blocks =
                start.cycle_offset > previous.cycle_offset && !pending_discontinuity_;
            // The previous cycle already owns the wrap in this epoch, even if
            // the raw clock overlaps it after a timestamp reanchor.
            if (start.cycle_offset < previous.cycle_offset &&
                end.cycle_offset >= previous.cycle_offset) {
                start = {previous.cycle_offset, 0.0L, loop_start};
                source_span = (source_end - previous_source_end) + previous.phase;
            }
        }
        const auto cycle_distance = end.cycle_offset - start.cycle_offset;
        if (cycle_distance > loop_length)
            return TransportError::LoopTooShortForMaximumBlock;
        ends_at_loop = cycle_distance > 0.0L && end.phase == 0.0L;
        crosses_loop = cycle_distance > 0.0L && !ends_at_loop;
        sample_tick_start = start.local_tick;
        // A crossing after the last sample leaves its prefix for the next
        // contiguous callback. Emit that prefix only with continuous input.
        local_start = pending_discontinuity_ && !playback_epoch_changed && !possible_callback_gap
                          ? loop_start
                          : sample_tick_start;
        local_end = cycle_distance > 0.0L ? loop_end : end.local_tick;
        ticks_to_wrap =
            start.cycle_offset == 0.0L ? loop_end - source_start : loop_length - start.phase;
        ticks_after_wrap = end.phase;
    }

    timebase::TickPosition local_start_tick;
    if (!round_ticks(local_start, local_start_tick))
        return TransportError::InvalidTempoSyncState;
    BlockProjection projection;
    projection.frame_count = frame_count;
    projection.playing = block_playing;
    projection.transport_changed =
        !first_block_ && (block_playing != previous_playing_ || loop_changed);
    projection.transport_started = transport_started;
    projection.reset_requested = explicit_seek || inferred_jump || loop_changed;
    TransportSnapshot candidate;
    describe_projected_block(desired, projection, candidate);
    candidate.playback_epoch = next_epoch;

    auto make_range = [&](std::uint32_t offset, std::uint32_t count, long double tick_start,
                          long double tick_end, long double sample_start, bool discontinuity) {
        auto& range = candidate.ranges[candidate.range_count++];
        range.sample_offset = offset;
        range.frame_count = count;
        round_ticks(tick_start, range.timeline_tick_start);
        round_ticks(tick_end, range.timeline_tick_end);
        range.timeline_sample_start = tempo_map_->ticks_to_samples(range.timeline_tick_start);
        range.tempo_bpm = state.tempo_bpm;
        range.discontinuity = discontinuity;
        range.host_beat_mapping = true;
        range.host_tick_start = static_cast<double>(tick_start);
        range.host_tick_end = static_cast<double>(tick_end);
        range.has_precise_host_ticks = true;
        range.playback_epoch = next_epoch;
        range.loop_pass_index = block_playing && desired.loop.enabled ? next_loop_pass : 0;
        range.host_sample_tick_start = static_cast<double>(sample_start);
        range.host_ticks_per_frame = static_cast<double>(ticks_per_frame);
    };

    if (wraps_between_blocks)
        ++next_loop_pass;
    const bool first_discontinuity =
        pending_discontinuity_ || explicit_seek || inferred_jump || wraps_between_blocks;
    bool next_discontinuity = false;
    if (!crosses_loop) {
        make_range(0, frame_count, local_start, local_end, sample_tick_start, first_discontinuity);
        if (ends_at_loop) {
            ++next_loop_pass;
            next_discontinuity = true;
        }
    } else {
        const auto split_frame = ticks_to_wrap * frame_count / source_span;
        const auto nearest = std::round(split_frame);
        const auto split = std::abs(split_frame - nearest) <= 1.0e-8L ? nearest : split_frame;
        auto first_count = static_cast<std::uint32_t>(std::ceil(split));
        first_count = std::clamp(first_count, std::uint32_t{1}, frame_count);
        make_range(0, first_count, local_start, loop_end, sample_tick_start, first_discontinuity);
        const auto remaining = frame_count - first_count;
        ++next_loop_pass;
        if (remaining > 0) {
            const auto after_wrap_sample =
                loop_start + first_count * ticks_per_frame - ticks_to_wrap;
            make_range(first_count, remaining, loop_start, loop_start + ticks_after_wrap,
                       after_wrap_sample, true);
        } else {
            next_discontinuity = true;
        }
    }

    // A refused range cannot consume commands or advance the accepted clocks.
    if (!valid_transport_ranges(candidate))
        return TransportError::InvalidTempoSyncState;

    accept_projected_block(local_start_tick, candidate);
    for (std::uint8_t index = 0; index < candidate.range_count; ++index)
        advance_projected_range(candidate, index);
    finish_projected_block(desired, projection, candidate);
    snapshot = candidate;
    playback_epoch_ = next_epoch;
    loop_pass_index_ = next_loop_pass;
    pending_discontinuity_ = next_discontinuity;
    applied_seek_generation_ = desired.seek_generation;
    tempo_sync_frame_anchor_ = next_frame_anchor;
    has_expected_tempo_sync_beat_ = block_playing;
    publish_playhead(playhead_from_block(snapshot));
    return TransportError::None;
}

void MasterTransport::reset() noexcept {
    if (detail::advance_playback_epoch(playback_epoch_) != TransportError::None)
        playback_epoch_exhausted_ = true;
    tempo_map_ = nullptr;
    tempo_cursor_ = {};
    tempo_sync_source_ = nullptr;
    tempo_sync_quantum_beats_ = 4.0;
    max_buffer_size_ = 0;
    control_state_ = {};
    control_state_.loop_sequence = ++loop_sequence_;
    desired_.write(control_state_);
    timeline_sample_ = {};
    timeline_tick_ = {};
    monotonic_ = {};
    meter_anchor_tick_ = {};
    meter_anchor_bar_ = {};
    meter_anchor_signature_ = {};
    applied_seek_generation_ = 0;
    applied_scrub_generation_ = 0;
    applied_tempo_sync_playing_generation_ = 0;
    applied_tempo_sync_seek_generation_ = 0;
    applied_tempo_sync_tempo_generation_ = 0;
    block_index_ = 0;
    loop_pass_index_ = 0;
    scrub_window_remaining_ = 0;
    previous_scrubbing_ = false;
    has_applied_scrub_position_ = false;
    applied_scrub_position_ = {};
    previous_playing_ = false;
    previous_meter_ = {};
    previous_loop_ = {};
    previous_tempo_bpm_ = 120.0;
    first_block_ = true;
    pending_discontinuity_ = false;
    has_expected_tempo_sync_beat_ = false;
    last_tempo_sync_host_time_micros_ = 0;
    last_tempo_sync_frame_count_ = 0;
    host_callback_state_.store(HostCallbackState::Ready, std::memory_order_relaxed);
    tempo_sync_frame_anchor_ = {};
    // Retire the previous lifecycle's reading instead of leaving it readable
    // until the first block of the next one, which is exactly the moment a
    // reader would draw a playhead belonging to a program that is gone.
    //
    // This publishes from whichever thread calls reset(), while the ordinary
    // publisher is the audio thread. That is the same shape reset() already has
    // for desired_ above, whose ordinary publisher is the control thread, and
    // it costs the same: a SeqLock write allocates nothing and takes no lock.
    // The single-writer requirement is met the way it already was — a caller
    // that reset a transport concurrently with begin_block() would be racing
    // the plain assignments above long before it raced this one.
    //
    // playhead_sequence_ is deliberately not among the fields cleared above: a
    // reader tells readings apart by sequence, so restarting the counter would
    // let a new reading impersonate one the reader already acted on.
    TransportPlayhead retired;
    retired.playback_epoch = playback_epoch_;
    publish_playhead(retired);
}

} // namespace pulp::playback
