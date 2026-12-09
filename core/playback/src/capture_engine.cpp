#include <pulp/playback/capture_engine.hpp>

#include <pulp/runtime/exceptions.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace pulp::playback {
namespace {

bool ceil_multiple(std::int64_t value, std::int64_t interval, std::int64_t& result) noexcept {
    const auto remainder = value % interval;
    if (remainder == 0) {
        result = value;
        return true;
    }
    if (value >= 0) {
        if (value > std::numeric_limits<std::int64_t>::max() - (interval - remainder))
            return false;
        result = value + interval - remainder;
        return true;
    }
    result = value - remainder;
    return true;
}

bool first_metronome_tick(long double precise_start, std::int64_t interval,
                          std::int64_t& result) noexcept {
    const auto exclusive_upper = std::ldexp(1.0L, 63);
    const auto inclusive_lower = -exclusive_upper;
    if (!std::isfinite(precise_start) || precise_start >= exclusive_upper)
        return false;
    const auto ceiled = std::ceil(precise_start);
    const auto lower_bound = ceiled <= inclusive_lower ? std::numeric_limits<std::int64_t>::min()
                                                       : static_cast<std::int64_t>(ceiled);
    return ceil_multiple(lower_bound, interval, result);
}

bool add_storage_bytes(std::uint64_t count, std::uint64_t element_size, std::uint64_t maximum,
                       std::uint64_t& total) noexcept {
    if (element_size != 0 && count > (maximum - total) / element_size)
        return false;
    total += count * element_size;
    return true;
}

constexpr std::uint64_t kCaptureAllocationOverhead = 4u * sizeof(void*);

bool add_allocation_bytes(std::uint64_t count, std::uint64_t element_size,
                          std::uint64_t maximum, std::uint64_t& total) noexcept {
    return count == 0 ||
           (add_storage_bytes(count, element_size, maximum, total) &&
            add_storage_bytes(1, kCaptureAllocationOverhead, maximum, total));
}

} // namespace

bool CaptureEngine::valid_config(const CaptureEngineConfig& config) noexcept {
    if (!config.sample_rate.valid() || config.maximum_block_size == 0 ||
        config.maximum_take_frames == 0 || config.take_slots_per_track == 0 ||
        config.take_slots_per_track > kMaximumTakeSlotsPerTrack ||
        config.maximum_preallocated_bytes == 0 || config.tracks.empty() ||
        config.tracks.size() > kMaximumTracks)
        return false;
    if (config.maximum_take_frames >
        static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
        return false;
    if (config.take_slots_per_track >
        std::numeric_limits<std::uint32_t>::max() / config.tracks.size())
        return false;
    const auto slot_count =
        config.tracks.size() * static_cast<std::size_t>(config.take_slots_per_track);
    if (slot_count > std::vector<TakeSlot>{}.max_size() ||
        config.tracks.size() > std::vector<TrackRuntime>{}.max_size() ||
        config.midi_events_per_take > std::vector<CapturedMidiEvent>{}.max_size())
        return false;
    std::uint64_t storage_bytes = 0;
    if (config.placement_delay_frames > std::vector<CapturePosition>{}.max_size() ||
        !add_allocation_bytes(config.placement_delay_frames, sizeof(CapturePosition),
                              config.maximum_preallocated_bytes, storage_bytes) ||
        !add_allocation_bytes(config.tracks.size(), sizeof(CaptureTrackConfig),
                              config.maximum_preallocated_bytes, storage_bytes) ||
        !add_allocation_bytes(config.tracks.size(), sizeof(TrackRuntime),
                              config.maximum_preallocated_bytes, storage_bytes) ||
        !add_allocation_bytes(slot_count, sizeof(TakeSlot), config.maximum_preallocated_bytes,
                              storage_bytes))
        return false;
    for (const auto& track : config.tracks) {
        if (!track.track_id.valid() || !track.take_lane_id.valid() || track.channel_count == 0)
            return false;
        if (config.maximum_take_frames >
            static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()) /
                track.channel_count)
            return false;
        const auto samples_per_slot =
            config.maximum_take_frames * static_cast<std::uint64_t>(track.channel_count);
        if (samples_per_slot > std::vector<float>{}.max_size())
            return false;
        const auto track_slot_count = static_cast<std::uint64_t>(config.take_slots_per_track);
        if (samples_per_slot > std::numeric_limits<std::uint64_t>::max() / track_slot_count)
            return false;
        if (!add_storage_bytes(samples_per_slot * track_slot_count, sizeof(float),
                               config.maximum_preallocated_bytes, storage_bytes) ||
            !add_storage_bytes(track_slot_count, kCaptureAllocationOverhead,
                               config.maximum_preallocated_bytes, storage_bytes) ||
            !add_storage_bytes(
                static_cast<std::uint64_t>(config.midi_events_per_take) * track_slot_count,
                sizeof(CapturedMidiEvent), config.maximum_preallocated_bytes, storage_bytes) ||
            (config.midi_events_per_take != 0 &&
             !add_storage_bytes(track_slot_count, kCaptureAllocationOverhead,
                                config.maximum_preallocated_bytes, storage_bytes)))
            return false;
    }
    return true;
}

bool CaptureEngine::valid_session(const CaptureSession& session) noexcept {
    if (session.punch_in < session.count_in_start ||
        (session.has_punch_out && session.punch_out <= session.punch_in))
        return false;
    if (session.loop_enabled &&
        (session.loop_end <= session.loop_start || session.punch_in < session.loop_start ||
         (session.has_punch_out && session.punch_out > session.loop_end)))
        return false;
    return !session.metronome_enabled ||
           (session.metronome_interval.value > 0 && std::isfinite(session.metronome_level));
}

timebase::SamplePosition CaptureEngine::add_frames(timebase::SamplePosition start,
                                                   std::uint32_t frames) noexcept {
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    const auto signed_frames = static_cast<std::int64_t>(frames);
    if (start.value > maximum - signed_frames)
        return {maximum};
    return {start.value + signed_frames};
}

bool CaptureEngine::prepare(const CaptureEngineConfig& config) {
    release();
    if (!valid_config(config))
        return false;

    CaptureEngineConfig prepared_config;
    std::vector<TrackRuntime> track_runtime;
    std::vector<TakeSlot> slots;
    std::vector<CapturePosition> placement_history;
    const auto slot_count =
        config.tracks.size() * static_cast<std::size_t>(config.take_slots_per_track);
    PULP_TRY {
        prepared_config = config;
        prepared_config.sample_rate = config.sample_rate.normalized();
        track_runtime.resize(config.tracks.size());
        slots.resize(slot_count);
        placement_history.resize(static_cast<std::size_t>(config.placement_delay_frames));
        for (std::size_t track_index = 0; track_index < config.tracks.size(); ++track_index) {
            const auto& track = config.tracks[track_index];
            track_runtime[track_index].armed = track.armed;
            track_runtime[track_index].monitor_mode = track.monitor_mode;
            for (std::uint32_t local_slot = 0; local_slot < config.take_slots_per_track;
                 ++local_slot) {
                auto& slot = slots[track_index * config.take_slots_per_track + local_slot];
                slot.track_index = static_cast<std::uint32_t>(track_index);
                slot.audio.resize(static_cast<std::size_t>(config.maximum_take_frames) *
                                  track.channel_count);
                slot.midi.reserve(config.midi_events_per_take);
            }
        }
        std::uint64_t retained_bytes = 0;
        if (!add_allocation_bytes(placement_history.capacity(), sizeof(CapturePosition),
                                  config.maximum_preallocated_bytes, retained_bytes) ||
            !add_allocation_bytes(prepared_config.tracks.capacity(), sizeof(CaptureTrackConfig),
                                  config.maximum_preallocated_bytes, retained_bytes) ||
            !add_allocation_bytes(track_runtime.capacity(), sizeof(TrackRuntime),
                                  config.maximum_preallocated_bytes, retained_bytes) ||
            !add_allocation_bytes(slots.capacity(), sizeof(TakeSlot),
                                  config.maximum_preallocated_bytes, retained_bytes))
            return false;
        for (const auto& slot : slots) {
            if (!add_allocation_bytes(slot.audio.capacity(), sizeof(float),
                                      config.maximum_preallocated_bytes, retained_bytes) ||
                !add_allocation_bytes(slot.midi.capacity(), sizeof(CapturedMidiEvent),
                                      config.maximum_preallocated_bytes, retained_bytes))
                return false;
        }
    }
    PULP_CATCH_ALL {
        return false;
    }
    config_ = std::move(prepared_config);
    track_runtime_ = std::move(track_runtime);
    slots_ = std::move(slots);
    placement_history_ = std::move(placement_history);
    for (std::size_t track_index = 0; track_index < config_.tracks.size(); ++track_index)
        input_peaks_[track_index].store(0.0f, std::memory_order_relaxed);
    prepared_ = true;
    return true;
}

void CaptureEngine::release() noexcept {
    CaptureCommand command;
    while (commands_.try_pop(command)) {
    }
    CaptureEvent event;
    while (events_.try_pop(event)) {
    }
    commands_.reset_overflow_count();
    events_.reset_overflow_count();
    config_ = {};
    track_runtime_.clear();
    slots_.clear();
    placement_history_ = {};
    reset_placement_delay();
    stop_tail_remaining_ = 0;
    session_ = {};
    active_sequence_ = 0;
    expected_timeline_sample_ = {};
    has_expected_timeline_sample_ = false;
    recording_ = false;
    prepared_ = false;
    recording_snapshot_.store(false, std::memory_order_release);
    completed_takes_.store(0, std::memory_order_relaxed);
    dropped_commands_.store(0, std::memory_order_relaxed);
    dropped_events_.store(0, std::memory_order_relaxed);
    capacity_failures_.store(0, std::memory_order_relaxed);
}

bool CaptureEngine::enqueue_command(const CaptureCommand& command) noexcept {
    if (!commands_.try_push(command)) {
        dropped_commands_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

bool CaptureEngine::pop_event(CaptureEvent& event) noexcept {
    return events_.try_pop(event);
}

void CaptureEngine::push_event(const CaptureEvent& event) noexcept {
    if (!events_.try_push(event))
        dropped_events_.fetch_add(1, std::memory_order_relaxed);
}

void CaptureEngine::push_session_event(CaptureEventType type, std::uint64_t sequence) noexcept {
    CaptureEvent event;
    event.type = type;
    event.sequence = sequence;
    push_event(event);
}

void CaptureEngine::apply_commands() noexcept {
    CaptureCommand command;
    while (commands_.try_pop(command))
        apply_command(command);
}

void CaptureEngine::apply_command(const CaptureCommand& command) noexcept {
    switch (command.type) {
    case CaptureCommandType::Start:
        start_session(command);
        break;
    case CaptureCommandType::Stop:
        stop_session(command, false);
        break;
    case CaptureCommandType::Cancel:
        stop_session(command, true);
        break;
    case CaptureCommandType::ReleaseTake:
        release_take(command.take);
        break;
    case CaptureCommandType::SetTrackArm:
    case CaptureCommandType::SetTrackMonitorMode:
        apply_track_command(command);
        break;
    }
}

void CaptureEngine::apply_track_command(const CaptureCommand& command) noexcept {
    for (std::size_t index = 0; index < config_.tracks.size(); ++index) {
        const auto& track = config_.tracks[index];
        if (track.track_id != command.track_id)
            continue;
        auto& runtime = track_runtime_[index];
        if (command.type == CaptureCommandType::SetTrackArm) {
            if (!command.armed)
                finalize_track_take(index);
            runtime.armed = command.armed;
            return;
        }
        if (command.monitor_mode == TrackMonitorMode::Off ||
            (track.monitor && (command.monitor_mode == TrackMonitorMode::Input ||
                               command.monitor_mode == TrackMonitorMode::Auto))) {
            runtime.monitor_mode = command.monitor_mode;
            return;
        }
        break;
    }
    push_session_event(CaptureEventType::CommandRejected, command.sequence);
}

void CaptureEngine::reset_placement_delay() noexcept {
    history_cursor_ = 0;
    history_fill_remaining_ = placement_history_.size();
}

void CaptureEngine::start_session(const CaptureCommand& command) noexcept {
    if (recording_ || !valid_session(command.session)) {
        push_session_event(CaptureEventType::CommandRejected, command.sequence);
        return;
    }
    for (auto& track : track_runtime_) {
        track.active_slot = -1;
        track.capture_disabled = false;
    }
    reset_placement_delay();
    session_ = command.session;
    active_sequence_ = command.sequence;
    expected_timeline_sample_ = {};
    has_expected_timeline_sample_ = false;
    recording_ = true;
    recording_snapshot_.store(true, std::memory_order_release);
    push_session_event(CaptureEventType::Started, command.sequence);
}

void CaptureEngine::stop_session(const CaptureCommand& command, bool cancelled) noexcept {
    if (!recording_ || (!cancelled && stop_tail_remaining_ != 0) ||
        (command.sequence != 0 && command.sequence != active_sequence_)) {
        push_session_event(CaptureEventType::CommandRejected, command.sequence);
        return;
    }
    if (!cancelled && has_expected_timeline_sample_ && !placement_history_.empty()) {
        stop_tail_remaining_ = placement_history_.size();
        return;
    }
    finish_session(cancelled);
}

void CaptureEngine::finish_session(bool cancelled) noexcept {
    stop_tail_remaining_ = 0;
    if (cancelled)
        cancel_active_takes();
    else
        finalize_active_takes();
    const auto sequence = active_sequence_;
    recording_ = false;
    active_sequence_ = 0;
    has_expected_timeline_sample_ = false;
    recording_snapshot_.store(false, std::memory_order_release);
    push_session_event(cancelled ? CaptureEventType::Cancelled : CaptureEventType::Stopped,
                       sequence);
}

void CaptureEngine::release_take(CaptureTakeHandle take) noexcept {
    if (!valid_handle(take) || slots_[take.slot].state != SlotState::Completed) {
        push_session_event(CaptureEventType::CommandRejected, 0);
        return;
    }
    auto& slot = slots_[take.slot];
    const auto track_index = slot.track_index;
    slot.state = SlotState::Free;
    slot.frame_count = 0;
    slot.midi_event_count = 0;
    slot.midi.clear();
    if (recording_ && track_index < track_runtime_.size())
        track_runtime_[track_index].capture_disabled = false;
}

void CaptureEngine::monitor_inputs(const audio::BufferView<const float>& input,
                                   audio::BufferView<float>& output,
                                   const TransportSnapshot& transport) noexcept {
    const auto frames = transport.frame_count;
    for (std::size_t track_index = 0; track_index < config_.tracks.size(); ++track_index) {
        const auto& track = config_.tracks[track_index];
        auto& runtime = track_runtime_[track_index];
        const bool monitor = track.monitor &&
                             (!runtime.monitor_mode ||
                              monitor_track_input(*runtime.monitor_mode, runtime.armed,
                                                  transport.is_playing,
                                                  recording_ && stop_tail_remaining_ == 0));
        const float target = monitor ? 1.0f : 0.0f;
        const float initial = runtime.monitor_gain < 0.0f ? target : runtime.monitor_gain;
        // Keep the transition duration in frames even when the host changes block size.
        constexpr float gain_step = 1.0f / 32.0f;
        const float step = monitor ? gain_step : -gain_step;
        float peak = 0.0f;
        for (std::uint32_t channel = 0; channel < track.channel_count; ++channel) {
            const auto source =
                input.channel(static_cast<std::size_t>(track.input_channel) + channel);
            for (std::uint32_t frame = 0; frame < frames; ++frame)
                peak = std::max(peak, std::abs(source[frame]));
            if (initial == 0.0f && target == 0.0f)
                continue;
            auto destination =
                output.channel(static_cast<std::size_t>(track.output_channel) + channel);
            for (std::uint32_t frame = 0; frame < frames; ++frame) {
                const auto gain = std::clamp(initial + step * static_cast<float>(frame + 1),
                                             0.0f, 1.0f);
                destination[frame] += source[frame] * gain;
            }
        }
        runtime.monitor_gain = std::clamp(initial + step * static_cast<float>(frames),
                                          0.0f, 1.0f);
        input_peaks_[track_index].store(peak, std::memory_order_release);
    }
}

void CaptureEngine::render_metronome(audio::BufferView<float>& output,
                                     const TransportSnapshot& transport) noexcept {
    if (!recording_ || stop_tail_remaining_ != 0 || !session_.metronome_enabled ||
        !transport.is_playing ||
        transport.tempo_map == nullptr ||
        session_.metronome_output_channel >= output.num_channels())
        return;
    const auto interval = session_.metronome_interval.value;
    for (std::uint8_t range_index = 0; range_index < transport.range_count; ++range_index) {
        const auto& range = transport.ranges[range_index];
        if (range.host_beat_mapping && !range.has_precise_host_ticks)
            continue;
        const auto precise_tick_start = static_cast<long double>(range.host_tick_start);
        const auto precise_tick_end = static_cast<long double>(range.host_tick_end);
        std::int64_t tick = 0;
        const auto has_first_tick =
            range.host_beat_mapping
                ? first_metronome_tick(precise_tick_start, interval, tick)
                : ceil_multiple(range.timeline_tick_start.value, interval, tick);
        if (!has_first_tick)
            continue;
        while (range.host_beat_mapping ? static_cast<long double>(tick) < precise_tick_end
                                       : tick < range.timeline_tick_end.value) {
            std::uint32_t mapped_offset = 0;
            const auto mapped = !range.host_beat_mapping ||
                                host_mapped_output_offset_for_tick(range, {tick}, mapped_offset);
            if (mapped) {
                const auto sample =
                    range.host_beat_mapping
                        ? timebase::SamplePosition{range.timeline_sample_start.value +
                                                   static_cast<std::int64_t>(mapped_offset)}
                        : transport.tempo_map->ticks_to_samples({tick});
                if (sample >= session_.count_in_start &&
                    (!session_.has_punch_out || sample < session_.punch_out) &&
                    sample >= range.timeline_sample_start) {
                    const auto delta =
                        range.host_beat_mapping
                            ? static_cast<std::uint64_t>(mapped_offset)
                            : static_cast<std::uint64_t>(sample.value) -
                                  static_cast<std::uint64_t>(range.timeline_sample_start.value);
                    if (delta < range.frame_count) {
                        output.channel(
                            session_.metronome_output_channel)[range.sample_offset +
                                                               static_cast<std::uint32_t>(delta)] +=
                            session_.metronome_level;
                    }
                }
            }
            if (tick > std::numeric_limits<std::int64_t>::max() - interval)
                break;
            tick += interval;
        }
    }
}

bool CaptureEngine::handle_range_boundary(const TransportRange& range) noexcept {
    if (!has_expected_timeline_sample_ ||
        (!range.discontinuity && range.timeline_sample_start == expected_timeline_sample_))
        return false;
    const auto loop_end_plus_one =
        session_.loop_end.value == std::numeric_limits<std::int64_t>::max()
            ? session_.loop_end
            : timebase::SamplePosition{session_.loop_end.value + 1};
    if (session_.loop_enabled && range.discontinuity &&
        expected_timeline_sample_ >= session_.loop_end &&
        expected_timeline_sample_ <= loop_end_plus_one &&
        range.timeline_sample_start == session_.loop_start)
        return true;
    cancel_active_takes();
    reset_placement_delay();
    return false;
}

CaptureEngine::TakeSlot*
CaptureEngine::begin_take(std::size_t track_index,
                          timebase::SamplePosition placement_start) noexcept {
    const auto first = track_index * config_.take_slots_per_track;
    for (std::uint32_t local_slot = 0; local_slot < config_.take_slots_per_track; ++local_slot) {
        auto& slot = slots_[first + local_slot];
        if (slot.state != SlotState::Free)
            continue;
        ++slot.generation;
        if (slot.generation == 0)
            ++slot.generation;
        slot.state = SlotState::Recording;
        slot.placement_start = placement_start;
        slot.frame_count = 0;
        slot.midi_event_count = 0;
        slot.audio_capacity_reported = false;
        slot.midi_capacity_reported = false;
        slot.midi.clear();
        track_runtime_[track_index].active_slot = static_cast<std::int32_t>(first + local_slot);
        return &slot;
    }
    track_runtime_[track_index].capture_disabled = true;
    capacity_failures_.fetch_add(1, std::memory_order_relaxed);
    CaptureEvent event;
    event.type = CaptureEventType::NoFreeTakeSlot;
    event.sequence = active_sequence_;
    event.track_id = config_.tracks[track_index].track_id;
    event.take_lane_id = config_.tracks[track_index].take_lane_id;
    push_event(event);
    return nullptr;
}

void CaptureEngine::append_audio(TakeSlot& slot, const CaptureTrackConfig& track,
                                 const audio::BufferView<const float>& input,
                                 std::uint32_t source_offset, std::uint32_t frames) noexcept {
    const auto available = config_.maximum_take_frames - slot.frame_count;
    const auto copied = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, available));
    for (std::uint32_t channel = 0; channel < track.channel_count; ++channel) {
        const auto source = input.channel(static_cast<std::size_t>(track.input_channel) + channel);
        auto* destination = slot.audio.data() +
                            static_cast<std::size_t>(channel) *
                                static_cast<std::size_t>(config_.maximum_take_frames) +
                            static_cast<std::size_t>(slot.frame_count);
        std::copy_n(source.data() + source_offset, copied, destination);
    }
    slot.frame_count += copied;
    if (copied != frames && !slot.audio_capacity_reported) {
        slot.audio_capacity_reported = true;
        capacity_failures_.fetch_add(1, std::memory_order_relaxed);
        CaptureEvent event;
        event.type = CaptureEventType::TakeCapacityExceeded;
        event.sequence = active_sequence_;
        event.track_id = track.track_id;
        event.take_lane_id = track.take_lane_id;
        push_event(event);
    }
}

void CaptureEngine::append_midi(TakeSlot& slot, const midi::MidiBuffer& input,
                                std::uint32_t source_offset, std::uint32_t frames) noexcept {
    const auto end = source_offset + frames;
    const auto base = slot.frame_count - frames;
    for (const auto& event : input) {
        if (event.sample_offset < 0 ||
            static_cast<std::uint32_t>(event.sample_offset) < source_offset ||
            static_cast<std::uint32_t>(event.sample_offset) >= end)
            continue;
        if (slot.midi.size() >= config_.midi_events_per_take) {
            if (!slot.midi_capacity_reported) {
                slot.midi_capacity_reported = true;
                capacity_failures_.fetch_add(1, std::memory_order_relaxed);
                CaptureEvent overflow;
                overflow.type = CaptureEventType::MidiCapacityExceeded;
                overflow.sequence = active_sequence_;
                overflow.track_id = config_.tracks[slot.track_index].track_id;
                overflow.take_lane_id = config_.tracks[slot.track_index].take_lane_id;
                push_event(overflow);
            }
            continue;
        }
        auto captured = event;
        captured.sample_offset = 0;
        slot.midi.push_back(
            {captured, base + static_cast<std::uint32_t>(event.sample_offset) - source_offset});
    }
    slot.midi_event_count = static_cast<std::uint32_t>(slot.midi.size());
}

void CaptureEngine::process_range(const audio::BufferView<const float>& input,
                                  const midi::MidiBuffer& midi_input,
                                  const TransportRange& range) noexcept {
    const auto loop_wrap = handle_range_boundary(range);
    if (placement_history_.empty()) {
        if (loop_wrap)
            finalize_active_takes();
        capture_range(input, midi_input, range.sample_offset, range.frame_count,
                      range.timeline_sample_start);
    } else {
        process_delayed(input, midi_input, range.sample_offset, range.frame_count, &range,
                        loop_wrap);
    }
    expected_timeline_sample_ = add_frames(range.timeline_sample_start, range.frame_count);
    has_expected_timeline_sample_ = true;
}

void CaptureEngine::process_delayed(const audio::BufferView<const float>& input,
                                    const midi::MidiBuffer& midi_input,
                                    std::uint32_t source_offset, std::uint32_t frames,
                                    const TransportRange* range, bool loop_wrap) noexcept {
    std::uint32_t run_start = 0;
    std::uint32_t run_frames = 0;
    timebase::SamplePosition run_position;
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        auto& entry = placement_history_[history_cursor_];
        const auto delayed = entry;
        if (range)
            entry = {add_frames(range->timeline_sample_start, frame), loop_wrap && frame == 0};
        if (++history_cursor_ == placement_history_.size())
            history_cursor_ = 0;
        if (history_fill_remaining_ != 0) {
            --history_fill_remaining_;
            continue;
        }

        // Split on the delayed wrap, even when it falls in the middle of a callback.
        if (delayed.loop_wrap ||
            (run_frames != 0 && delayed.sample != add_frames(run_position, run_frames))) {
            capture_range(input, midi_input, source_offset + run_start, run_frames, run_position);
            run_frames = 0;
        }
        if (delayed.loop_wrap)
            finalize_active_takes();
        if (run_frames == 0) {
            run_start = frame;
            run_position = delayed.sample;
        }
        ++run_frames;
    }
    if (run_frames != 0)
        capture_range(input, midi_input, source_offset + run_start, run_frames, run_position);
}

void CaptureEngine::capture_range(const audio::BufferView<const float>& input,
                                  const midi::MidiBuffer& midi_input,
                                  std::uint32_t source_offset, std::uint32_t range_frames,
                                  timebase::SamplePosition timeline_start) noexcept {
    if (range_frames == 0)
        return;
    const auto range_end = add_frames(timeline_start, range_frames);
    auto capture_start = std::max(timeline_start, session_.punch_in);
    auto capture_end = range_end;
    if (session_.has_punch_out)
        capture_end = std::min(capture_end, session_.punch_out);
    if (capture_end > capture_start) {
        const auto delta = static_cast<std::uint64_t>(capture_start.value) -
                           static_cast<std::uint64_t>(timeline_start.value);
        source_offset += static_cast<std::uint32_t>(delta);
        const auto frames =
            static_cast<std::uint32_t>(static_cast<std::uint64_t>(capture_end.value) -
                                       static_cast<std::uint64_t>(capture_start.value));
        for (std::size_t track_index = 0; track_index < config_.tracks.size(); ++track_index) {
            const auto& track = config_.tracks[track_index];
            auto& runtime = track_runtime_[track_index];
            if (!runtime.armed || runtime.capture_disabled)
                continue;
            TakeSlot* slot = nullptr;
            if (runtime.active_slot >= 0)
                slot = &slots_[static_cast<std::size_t>(runtime.active_slot)];
            else
                slot = begin_take(track_index, capture_start);
            if (slot == nullptr)
                continue;
            const auto before = slot->frame_count;
            append_audio(*slot, track, input, source_offset, frames);
            const auto copied = static_cast<std::uint32_t>(slot->frame_count - before);
            if (track.capture_midi && copied != 0)
                append_midi(*slot, midi_input, source_offset, copied);
        }
    }
    if (session_.has_punch_out && range_end >= session_.punch_out)
        finalize_active_takes();
}

void CaptureEngine::finalize_active_takes() noexcept {
    for (std::size_t track_index = 0; track_index < track_runtime_.size(); ++track_index)
        finalize_track_take(track_index);
}

void CaptureEngine::finalize_track_take(std::size_t track_index) noexcept {
    auto& runtime = track_runtime_[track_index];
    if (runtime.active_slot < 0)
        return;
    auto& slot = slots_[static_cast<std::size_t>(runtime.active_slot)];
    runtime.active_slot = -1;
    if (slot.frame_count == 0) {
        slot.state = SlotState::Free;
        return;
    }
    slot.state = SlotState::Completed;
    CaptureEvent event;
    event.type = CaptureEventType::TakeCompleted;
    event.sequence = active_sequence_;
    event.track_id = config_.tracks[track_index].track_id;
    event.take_lane_id = config_.tracks[track_index].take_lane_id;
    event.take = {static_cast<std::uint32_t>(&slot - slots_.data()), slot.generation};
    event.placement_start = slot.placement_start;
    event.frame_count = slot.frame_count;
    event.channel_count = config_.tracks[track_index].channel_count;
    event.midi_event_count = slot.midi_event_count;
    event.loop_recording = session_.loop_enabled;
    if (events_.try_push(event)) {
        completed_takes_.fetch_add(1, std::memory_order_relaxed);
    } else {
        dropped_events_.fetch_add(1, std::memory_order_relaxed);
        slot.state = SlotState::Free;
        slot.frame_count = 0;
        slot.midi.clear();
    }
}

void CaptureEngine::cancel_active_takes() noexcept {
    for (std::size_t track_index = 0; track_index < track_runtime_.size(); ++track_index) {
        auto& runtime = track_runtime_[track_index];
        if (runtime.active_slot < 0)
            continue;
        auto& slot = slots_[static_cast<std::size_t>(runtime.active_slot)];
        if (slot.frame_count != 0) {
            CaptureEvent event;
            event.type = CaptureEventType::TakeCancelled;
            event.sequence = active_sequence_;
            event.track_id = config_.tracks[track_index].track_id;
            event.take_lane_id = config_.tracks[track_index].take_lane_id;
            event.frame_count = slot.frame_count;
            push_event(event);
        }
        slot.state = SlotState::Free;
        slot.frame_count = 0;
        slot.midi_event_count = 0;
        slot.midi.clear();
        runtime.active_slot = -1;
    }
}

CaptureProcessResult CaptureEngine::process(const audio::BufferView<const float>& input,
                                            audio::BufferView<float>& monitor_output,
                                            const midi::MidiBuffer& midi_input,
                                            const TransportSnapshot& transport) noexcept {
    if (!prepared_)
        return CaptureProcessResult::NotPrepared;
    if (transport.frame_count == 0 || transport.frame_count > config_.maximum_block_size ||
        input.num_samples() < transport.frame_count ||
        monitor_output.num_samples() < transport.frame_count)
        return CaptureProcessResult::InvalidBuffers;
    for (const auto& track : config_.tracks) {
        const auto input_channel = static_cast<std::size_t>(track.input_channel);
        const auto output_channel = static_cast<std::size_t>(track.output_channel);
        if (input_channel > input.num_channels() ||
            track.channel_count > input.num_channels() - input_channel ||
            output_channel > monitor_output.num_channels() ||
            track.channel_count > monitor_output.num_channels() - output_channel)
            return CaptureProcessResult::InvalidBuffers;
    }
    if (!valid_transport_ranges(transport) ||
        transport.sample_rate.normalized() != config_.sample_rate)
        return CaptureProcessResult::InvalidTransport;

    apply_commands();
    monitor_inputs(input, monitor_output, transport);
    render_metronome(monitor_output, transport);
    if (stop_tail_remaining_ != 0) {
        const auto frames = static_cast<std::uint32_t>(
            std::min<std::size_t>(stop_tail_remaining_, transport.frame_count));
        process_delayed(input, midi_input, 0, frames, nullptr, false);
        stop_tail_remaining_ -= frames;
        if (stop_tail_remaining_ == 0)
            finish_session(false);
        return CaptureProcessResult::Ok;
    }
    if (!recording_ || !transport.is_playing)
        return CaptureProcessResult::Ok;
    for (std::uint8_t range_index = 0; range_index < transport.range_count; ++range_index)
        process_range(input, midi_input, transport.ranges[range_index]);
    return CaptureProcessResult::Ok;
}

bool CaptureEngine::valid_handle(CaptureTakeHandle take) const noexcept {
    return take.generation != 0 && take.slot < slots_.size() &&
           slots_[take.slot].generation == take.generation;
}

bool CaptureEngine::copy_audio(CaptureTakeHandle take,
                               audio::BufferView<float> destination) const noexcept {
    if (!valid_handle(take))
        return false;
    const auto& slot = slots_[take.slot];
    if (slot.state != SlotState::Completed)
        return false;
    const auto channels = config_.tracks[slot.track_index].channel_count;
    if (destination.num_channels() < channels || destination.num_samples() < slot.frame_count)
        return false;
    for (std::uint32_t channel = 0; channel < channels; ++channel) {
        const auto* source =
            slot.audio.data() + static_cast<std::size_t>(channel) *
                                    static_cast<std::size_t>(config_.maximum_take_frames);
        std::copy_n(source, static_cast<std::size_t>(slot.frame_count),
                    destination.channel(channel).data());
    }
    return true;
}

bool CaptureEngine::copy_midi(CaptureTakeHandle take, std::span<CapturedMidiEvent> destination,
                              std::size_t& copied) const noexcept {
    copied = 0;
    if (!valid_handle(take))
        return false;
    const auto& slot = slots_[take.slot];
    if (slot.state != SlotState::Completed || destination.size() < slot.midi.size())
        return false;
    std::copy(slot.midi.begin(), slot.midi.end(), destination.begin());
    copied = slot.midi.size();
    return true;
}

float CaptureEngine::input_peak(std::size_t track_index) const noexcept {
    if (track_index >= config_.tracks.size())
        return 0.0f;
    return input_peaks_[track_index].load(std::memory_order_acquire);
}

CaptureEngineStats CaptureEngine::stats() const noexcept {
    return {
        completed_takes_.load(std::memory_order_relaxed),
        dropped_commands_.load(std::memory_order_relaxed),
        dropped_events_.load(std::memory_order_relaxed),
        capacity_failures_.load(std::memory_order_relaxed),
    };
}

bool CaptureEngine::recording() const noexcept {
    return recording_snapshot_.load(std::memory_order_acquire);
}

} // namespace pulp::playback
