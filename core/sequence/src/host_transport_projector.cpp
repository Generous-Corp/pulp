#include <pulp/sequence/host_transport_projector.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace pulp::sequence {
namespace {

bool valid_meter(playback::MeterSignature meter) noexcept {
    if (meter.numerator <= 0 || meter.denominator <= 0)
        return false;
    const auto denominator = static_cast<std::uint32_t>(meter.denominator);
    return (denominator & (denominator - 1)) == 0;
}

bool same_sample_rate(double sample_rate, timebase::RationalRate expected) noexcept {
    if (!std::isfinite(sample_rate) || sample_rate <= 0.0 || !expected.valid())
        return false;
    const auto difference =
        std::abs(static_cast<long double>(sample_rate) - expected.as_long_double());
    return difference <= 1.0e-9L;
}

bool beats_to_ticks(double beats, timebase::TickPosition& result) noexcept {
    if (!std::isfinite(beats))
        return false;
    const auto scaled =
        static_cast<long double>(beats) * static_cast<long double>(timebase::kTicksPerQuarter);
    if (scaled < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
        scaled > static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
        return false;
    result.value = static_cast<std::int64_t>(std::llround(scaled));
    return true;
}

bool has_host_beat_clock(const format::ProcessContext& context) noexcept {
    return context.has_transport(format::TransportField::BeatPosition) &&
           context.has_transport(format::TransportField::Tempo) &&
           context.has_transport(format::TransportField::SamplePosition);
}

timebase::TickPosition tick_at_host_frame(double start_beat, std::uint32_t frames,
                                          double sample_rate, double tempo_bpm) noexcept {
    const auto beat = static_cast<long double>(start_beat) +
                      static_cast<long double>(frames) * static_cast<long double>(tempo_bpm) /
                          (60.0L * static_cast<long double>(sample_rate));
    const auto tick = beat * static_cast<long double>(timebase::kTicksPerQuarter);
    if (tick >= static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
        return {std::numeric_limits<std::int64_t>::max()};
    if (tick <= static_cast<long double>(std::numeric_limits<std::int64_t>::min()))
        return {std::numeric_limits<std::int64_t>::min()};
    return {static_cast<std::int64_t>(std::llround(tick))};
}

bool sample_at_host_beat(timebase::SamplePosition anchor_sample, double anchor_beat,
                         double target_beat, double sample_rate, double tempo_bpm,
                         timebase::SamplePosition& result) noexcept {
    const auto delta = static_cast<long double>(target_beat - anchor_beat) *
                       static_cast<long double>(sample_rate) * 60.0L /
                       static_cast<long double>(tempo_bpm);
    const auto sample = static_cast<long double>(anchor_sample.value) + delta;
    if (!std::isfinite(sample) ||
        sample < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
        sample > static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
        return false;
    result.value = static_cast<std::int64_t>(std::llround(sample));
    return true;
}

std::uint64_t frames_between_host_beats(double start, double end, double sample_rate,
                                        double tempo_bpm) noexcept {
    if (!(end > start))
        return 0;
    const auto frames = static_cast<long double>(end - start) *
                        static_cast<long double>(sample_rate) * 60.0L /
                        static_cast<long double>(tempo_bpm);
    if (!std::isfinite(frames) || frames <= 0.0L)
        return 0;
    if (frames >= static_cast<long double>(std::numeric_limits<std::uint64_t>::max()))
        return std::numeric_limits<std::uint64_t>::max();
    return static_cast<std::uint64_t>(std::ceil(frames));
}

timebase::SamplePosition add_frames(timebase::SamplePosition position,
                                    std::uint32_t frames) noexcept {
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    const auto signed_frames = static_cast<std::int64_t>(frames);
    if (position.value > maximum - signed_frames)
        return {maximum};
    return {position.value + signed_frames};
}

std::uint64_t sample_distance(timebase::SamplePosition start,
                              timebase::SamplePosition end) noexcept {
    if (end.value <= start.value)
        return 0;
    return static_cast<std::uint64_t>(end.value) - static_cast<std::uint64_t>(start.value);
}

timebase::BarPosition bar_at_tick(timebase::TickPosition tick,
                                  playback::MeterSignature meter) noexcept {
    const auto ticks_per_bar = static_cast<long double>(timebase::kTicksPerQuarter) *
                               static_cast<long double>(meter.numerator) * 4.0L /
                               static_cast<long double>(meter.denominator);
    const auto value = std::floor(static_cast<long double>(tick.value) / ticks_per_bar);
    if (value >= static_cast<long double>(std::numeric_limits<std::int64_t>::max()))
        return {std::numeric_limits<std::int64_t>::max()};
    if (value <= static_cast<long double>(std::numeric_limits<std::int64_t>::min()))
        return {std::numeric_limits<std::int64_t>::min()};
    return {static_cast<std::int64_t>(value)};
}

} // namespace

HostTransportProjectionError detail::advance_host_playback_epoch(std::uint64_t& epoch) noexcept {
    if (playback::detail::advance_playback_epoch(epoch) ==
        playback::TransportError::PlaybackEpochExhausted)
        return HostTransportProjectionError::PlaybackEpochExhausted;
    return HostTransportProjectionError::None;
}

HostTransportProjectionError
HostTransportProjector::prepare(const timebase::CompiledTempoMap& tempo_map,
                                std::uint32_t maximum_block_size) noexcept {
    reset();
    if (playback_epoch_exhausted_)
        return HostTransportProjectionError::PlaybackEpochExhausted;
    if (maximum_block_size == 0 ||
        maximum_block_size > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
        return HostTransportProjectionError::InvalidFrameCount;
    }
    tempo_map_ = &tempo_map;
    maximum_block_size_ = maximum_block_size;
    return HostTransportProjectionError::None;
}

HostTransportProjectionError
HostTransportProjector::project(const format::ProcessContext& context,
                                playback::TransportSnapshot& snapshot) noexcept {
    if (tempo_map_ == nullptr)
        return HostTransportProjectionError::NotPrepared;
    if (playback_epoch_exhausted_)
        return HostTransportProjectionError::PlaybackEpochExhausted;
    if (context.num_samples <= 0 ||
        static_cast<std::uint32_t>(context.num_samples) > maximum_block_size_) {
        return HostTransportProjectionError::InvalidFrameCount;
    }
    if (!same_sample_rate(context.sample_rate, tempo_map_->sample_rate()))
        return HostTransportProjectionError::InvalidSampleRate;

    const playback::MeterSignature meter{context.time_sig_numerator, context.time_sig_denominator};
    if (!valid_meter(meter))
        return HostTransportProjectionError::InvalidMeter;

    playback::LoopRegion loop;
    loop.enabled =
        context.is_looping &&
        (context.transport_validity.empty() ||
         context.has_transport(format::TransportField::LoopRange));
    if (loop.enabled) {
        if (!beats_to_ticks(context.loop_start_beats, loop.start) ||
            !beats_to_ticks(context.loop_end_beats, loop.end) || !(loop.start < loop.end)) {
            return HostTransportProjectionError::InvalidLoop;
        }
    }

    const auto frames = static_cast<std::uint32_t>(context.num_samples);
    if (!context.transport_validity.empty() &&
        !context.has_transport(format::TransportField::SamplePosition))
        return HostTransportProjectionError::InvalidHostBeatClock;
    const timebase::SamplePosition host_start{context.position_samples};
    const bool use_host_beat_clock = has_host_beat_clock(context);
    if (loop.enabled && !context.transport_validity.empty() && !use_host_beat_clock)
        return HostTransportProjectionError::InvalidHostBeatClock;
    timebase::TickPosition host_tick_start;
    if (use_host_beat_clock &&
        (!std::isfinite(context.position_beats) ||
         !std::isfinite(context.tempo_bpm) || context.tempo_bpm <= 0.0)) {
        return HostTransportProjectionError::InvalidHostBeatClock;
    }
    if (use_host_beat_clock && !beats_to_ticks(context.position_beats, host_tick_start)) {
        return HostTransportProjectionError::BeatPositionOutOfRange;
    }
    if (use_host_beat_clock && context.is_playing) {
        const auto host_beat_end =
            context.position_beats + static_cast<double>(frames) * context.tempo_bpm /
                                         (60.0 * context.sample_rate);
        if (!(host_beat_end > context.position_beats))
            return HostTransportProjectionError::BeatPositionOutOfRange;
    }
    const bool mapping_transition =
        !first_block_ && use_host_beat_clock != previous_host_beat_mapping_;
    const bool inferred_jump =
        has_expected_sample_ && context.is_playing && host_start != expected_next_sample_;
    // Format adapters may report transport_jump for a normal loop wrap because
    // the host sample position moved backwards. The projector already knows
    // the exact sample expected after its previous wrap; matching that position
    // is continuation, not a new playback epoch.
    const bool unexpected_transport_jump =
        context.transport_jump &&
        (!has_expected_sample_ || host_start != expected_next_sample_);
    const bool discontinuity = context.reset_requested || unexpected_transport_jump ||
                               inferred_jump || mapping_transition ||
                               pending_discontinuity_;
    const bool has_precise_host_loop = loop.enabled && use_host_beat_clock;
    const bool loop_identity_changed =
        !first_block_ &&
        (loop != previous_loop_ ||
         has_precise_host_loop != previous_has_precise_host_loop_ ||
         (has_precise_host_loop &&
          (context.loop_start_beats != previous_host_loop_start_beats_ ||
           context.loop_end_beats != previous_host_loop_end_beats_)));
    const bool transport_started =
        context.transport_started || (context.is_playing && (first_block_ || !previous_playing_));
    const bool epoch_change = context.reset_requested || unexpected_transport_jump ||
                              inferred_jump || mapping_transition || transport_started ||
                              loop_identity_changed;
    auto projected_epoch = playback_epoch_;
    if (epoch_change && detail::advance_host_playback_epoch(projected_epoch) !=
                            HostTransportProjectionError::None)
        return HostTransportProjectionError::PlaybackEpochExhausted;
    if (!context.is_playing || !loop.enabled || context.reset_requested ||
        unexpected_transport_jump || inferred_jump || mapping_transition ||
        transport_started || loop_identity_changed)
        loop_pass_index_ = 0;
    bool next_pending_discontinuity = false;

    snapshot = {};
    snapshot.tempo_map = tempo_map_;
    snapshot.sample_rate = tempo_map_->sample_rate();
    snapshot.block_index = block_index_++;
    snapshot.frame_count = frames;
    snapshot.meter = meter;
    snapshot.loop = loop;
    if (has_precise_host_loop) {
        snapshot.host_loop_start_beats = context.loop_start_beats;
        snapshot.host_loop_end_beats = context.loop_end_beats;
        snapshot.has_precise_host_loop = true;
    }
    snapshot.is_playing = context.is_playing;
    snapshot.transport_changed = context.transport_changed;
    snapshot.transport_started = transport_started;
    snapshot.reset_requested = context.reset_requested || unexpected_transport_jump ||
                               inferred_jump || mapping_transition || loop_identity_changed;
    snapshot.time_sig_changed =
        context.time_sig_changed || (!first_block_ && meter != previous_meter_);

    auto make_range = [&](std::uint8_t index, std::uint32_t offset, std::uint32_t count,
                          timebase::SamplePosition timeline_start, bool range_discontinuity,
                          const timebase::TickPosition* forced_start = nullptr,
                          const timebase::TickPosition* forced_end = nullptr,
                          double host_beat_start = std::numeric_limits<double>::quiet_NaN(),
                          double forced_end_beat = std::numeric_limits<double>::quiet_NaN()) {
        auto& range = snapshot.ranges[index];
        range.sample_offset = offset;
        range.frame_count = count;
        range.timeline_sample_start = timeline_start;
        range.timeline_tick_start =
            forced_start != nullptr ? *forced_start : tempo_map_->samples_to_ticks(timeline_start);
        range.timeline_tick_end =
            context.is_playing
                ? (forced_end != nullptr ? *forced_end
                   : use_host_beat_clock
                       ? tick_at_host_frame(host_beat_start, count, context.sample_rate,
                                            context.tempo_bpm)
                       : tempo_map_->samples_to_ticks(add_frames(timeline_start, count)))
                : range.timeline_tick_start;
        if (use_host_beat_clock) {
            range.has_precise_host_ticks = true;
            range.host_tick_start =
                host_beat_start * static_cast<double>(timebase::kTicksPerQuarter);
            const auto end_beat = std::isfinite(forced_end_beat)
                                      ? forced_end_beat
                                      : host_beat_start + static_cast<double>(count) *
                                                              context.tempo_bpm /
                                                              (60.0 * context.sample_rate);
            range.host_tick_end = context.is_playing
                                      ? end_beat * static_cast<double>(timebase::kTicksPerQuarter)
                                      : range.host_tick_start;
        }
        if (range.timeline_tick_end < range.timeline_tick_start)
            range.timeline_tick_end = range.timeline_tick_start;
        range.monotonic_start = monotonic_;
        range.monotonic_end =
            context.is_playing ? monotonic_ + (range.timeline_tick_end - range.timeline_tick_start)
                               : monotonic_;
        range.bar_start = bar_at_tick(range.timeline_tick_start, meter);
        // The host described the block's first frame. Every range keeps it only
        // if it begins in that bar. The first range follows the format adapters:
        // it allows for a host that derives the bar line from float values, and
        // keeps any value when the host gave no meter to measure the bar with.
        // Without the host's beat clock this range's position comes from the
        // session tempo map, a timeline the host's bar start is not on.
        if (use_host_beat_clock && context.has_transport(format::TransportField::BarStart) &&
            std::isfinite(context.bar_start_beats)) {
            const double into_bar = host_beat_start - context.bar_start_beats;
            const double bar_length = 4.0 * meter.numerator / meter.denominator;
            const bool has_meter = context.has_transport(format::TransportField::TimeSignature);
            const bool in_bar = offset == 0
                                    ? !has_meter || (into_bar > -1.0e-5 && into_bar < bar_length)
                                    : into_bar > -1.0e-9 && into_bar < bar_length - 1.0e-9;
            if (in_bar) {
                range.host_bar_start_beats = context.bar_start_beats;
                range.has_host_bar_start = true;
            }
        }
        range.tempo_bpm = use_host_beat_clock
                              ? context.tempo_bpm
                              : tempo_map_->tempo_at_tick(range.timeline_tick_start);
        range.tempo_changed = index == 0 ? context.tempo_changed
                                         : range.tempo_bpm != snapshot.ranges[index - 1].tempo_bpm;
        range.discontinuity = range_discontinuity;
        range.playback_epoch = projected_epoch;
        range.host_beat_mapping = use_host_beat_clock;
        range.loop_pass_index =
            context.is_playing && loop.enabled ? loop_pass_index_ : 0;
        monotonic_ = range.monotonic_end;
    };

    if (!context.is_playing || !loop.enabled) {
        make_range(0, 0, frames, host_start, discontinuity,
                   use_host_beat_clock ? &host_tick_start : nullptr, nullptr,
                   context.position_beats);
        snapshot.range_count = 1;
        expected_next_sample_ = context.is_playing ? add_frames(host_start, frames) : host_start;
    } else {
        auto loop_start = tempo_map_->ticks_to_samples(loop.start);
        auto loop_end = tempo_map_->ticks_to_samples(loop.end);
        std::uint64_t loop_length = sample_distance(loop_start, loop_end);
        if (use_host_beat_clock) {
            if (!sample_at_host_beat(host_start, context.position_beats, context.loop_start_beats,
                                     context.sample_rate, context.tempo_bpm, loop_start) ||
                !sample_at_host_beat(host_start, context.position_beats, context.loop_end_beats,
                                     context.sample_rate, context.tempo_bpm, loop_end))
                return HostTransportProjectionError::InvalidLoop;
            loop_length =
                frames_between_host_beats(context.loop_start_beats, context.loop_end_beats,
                                          context.sample_rate, context.tempo_bpm);
        }
        if (loop_length == 0)
            return HostTransportProjectionError::InvalidLoop;
        if ((use_host_beat_clock && !(context.position_beats < context.loop_end_beats)) ||
            (!use_host_beat_clock && host_start.value >= loop_end.value)) {
            make_range(0, 0, frames, host_start, discontinuity,
                       use_host_beat_clock ? &host_tick_start : nullptr, nullptr,
                       context.position_beats);
            snapshot.range_count = 1;
            expected_next_sample_ = add_frames(host_start, frames);
        } else {
            const auto until_wrap =
                use_host_beat_clock
                    ? frames_between_host_beats(context.position_beats, context.loop_end_beats,
                                                context.sample_rate, context.tempo_bpm)
                    : sample_distance(host_start, loop_end);
            const auto first_count =
                static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, until_wrap));
            const auto remaining = frames - first_count;
            if (remaining > loop_length)
                return HostTransportProjectionError::LoopTooShortForBlock;
            if (first_count > 0) {
                const auto* forced_end =
                    static_cast<std::uint64_t>(first_count) == until_wrap ? &loop.end : nullptr;
                make_range(0, 0, first_count, host_start, discontinuity,
                           use_host_beat_clock ? &host_tick_start : nullptr, forced_end,
                           context.position_beats,
                           forced_end != nullptr ? context.loop_end_beats
                                                 : std::numeric_limits<double>::quiet_NaN());
                snapshot.range_count = 1;
            }
            if (remaining > 0) {
                const bool completes_loop = remaining == loop_length;
                ++loop_pass_index_;
                make_range(snapshot.range_count, first_count, remaining, loop_start, true,
                           &loop.start, completes_loop ? &loop.end : nullptr,
                           context.loop_start_beats,
                           completes_loop ? context.loop_end_beats
                                          : std::numeric_limits<double>::quiet_NaN());
                ++snapshot.range_count;
                expected_next_sample_ =
                    completes_loop ? loop_start : add_frames(loop_start, remaining);
                next_pending_discontinuity = completes_loop;
            } else if (first_count > 0 && static_cast<std::uint64_t>(first_count) == until_wrap) {
                expected_next_sample_ = loop_start;
                ++loop_pass_index_;
                next_pending_discontinuity = true;
            } else {
                expected_next_sample_ = add_frames(host_start, first_count);
            }
        }
    }

    snapshot.playback_epoch = snapshot.ranges[0].playback_epoch;
    snapshot.tempo_bpm = snapshot.ranges[0].tempo_bpm;
    playback_epoch_ = projected_epoch;
    has_expected_sample_ = true;
    previous_meter_ = meter;
    previous_loop_ = loop;
    previous_has_precise_host_loop_ = has_precise_host_loop;
    previous_host_loop_start_beats_ =
        has_precise_host_loop ? context.loop_start_beats : 0.0;
    previous_host_loop_end_beats_ =
        has_precise_host_loop ? context.loop_end_beats : 0.0;
    previous_playing_ = context.is_playing;
    previous_host_beat_mapping_ = use_host_beat_clock;
    pending_discontinuity_ = next_pending_discontinuity;
    first_block_ = false;
    return HostTransportProjectionError::None;
}

void HostTransportProjector::reset() noexcept {
    if (detail::advance_host_playback_epoch(playback_epoch_) !=
        HostTransportProjectionError::None)
        playback_epoch_exhausted_ = true;
    tempo_map_ = nullptr;
    maximum_block_size_ = 0;
    monotonic_ = {};
    expected_next_sample_ = {};
    previous_meter_ = {};
    previous_loop_ = {};
    block_index_ = 0;
    loop_pass_index_ = 0;
    previous_host_loop_start_beats_ = 0.0;
    previous_host_loop_end_beats_ = 0.0;
    previous_has_precise_host_loop_ = false;
    has_expected_sample_ = false;
    first_block_ = true;
    previous_playing_ = false;
    previous_host_beat_mapping_ = false;
    pending_discontinuity_ = false;
}

} // namespace pulp::sequence
