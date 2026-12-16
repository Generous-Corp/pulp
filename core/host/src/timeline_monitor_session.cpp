#include <pulp/host/timeline_monitor_session.hpp>

#include <algorithm>
#include <cstdint>

namespace pulp::host {
namespace {

bool overlaps(const audio::BufferView<float>& first,
              const audio::BufferView<float>& second) noexcept {
    for (std::size_t a = 0; a < first.num_channels(); ++a) {
        const auto begin = reinterpret_cast<std::uintptr_t>(first.channel_ptr(a));
        const auto bytes = first.num_samples() * sizeof(float);
        for (std::size_t b = 0; b < second.num_channels(); ++b) {
            const auto other = reinterpret_cast<std::uintptr_t>(second.channel_ptr(b));
            const auto other_bytes = second.num_samples() * sizeof(float);
            if (begin <= other ? other - begin < bytes : begin - other < other_bytes)
                return true;
        }
    }
    return false;
}

void copy_audio(const audio::BufferView<float>& source,
                audio::BufferView<float>& destination) noexcept {
    for (std::size_t channel = 0; channel < destination.num_channels(); ++channel)
        std::copy(source.channel(channel).begin(), source.channel(channel).end(),
                  destination.channel(channel).begin());
}

} // namespace

TimelineMonitorSession::TimelineMonitorSession(TimelineGraphPlaybackBinding& binding,
                                               const playback::PlaybackProgram& program)
    : binding_(binding), tempo_map_(program.tempo_map_owner()),
      controls_(MonitorClickControls::register_in(state_)) {}

bool TimelineMonitorSession::prepare(const timebase::CompiledMeterMap& meter,
                                     std::uint32_t channels,
                                     const playback::MasterTransportConfig& config) {
    maximum_frames_ = 0;
    renderer_.reset();
    count_in_.reset();
    Command discarded;
    while (commands_.try_pop(discarded)) {
    }
    if (!valid() || channels == 0 || channels > 64 || config.max_buffer_size == 0 ||
        transport_.prepare(*tempo_map_, config) != playback::TransportError::None)
        return false;
    meter_ = meter;
    program_audio_.resize(channels, config.max_buffer_size);
    maximum_frames_ = config.max_buffer_size;
    return true;
}

bool TimelineMonitorSession::start(timebase::TickPosition performance_start) noexcept {
    if (maximum_frames_ == 0 || !meter_ || !controls_)
        return false;
    const auto settings = controls_->read();
    const auto bars = settings.count_in_bars;
    if ((settings.enabled || bars != 0) &&
        !settings.has_output_channel(program_audio_.num_channels()))
        return false;
    if (bars != 0 && transport_.loop_state().loop.enabled)
        return false;
    const auto window =
        bars == 0 ? std::optional<playback::CountInWindow>{}
                  : playback::count_in_window(*meter_, *tempo_map_, performance_start, bars);
    if (bars != 0 && !window)
        return false;
    return commands_.try_push(
        Command{true, window ? window->start_tick : performance_start, window});
}

bool TimelineMonitorSession::stop() noexcept {
    return maximum_frames_ != 0 && commands_.try_push(Command{});
}

TimelineMonitorProcessResult TimelineMonitorSession::process(
    audio::BufferView<float>& program_output, const audio::BufferView<const float>& input,
    audio::BufferView<float>* monitor,
    std::optional<playback::TempoSyncHostTime> output_host_time) noexcept {
    TimelineMonitorProcessResult result;
    const auto clear_outputs = [&] {
        if (program_output.num_channels() <= 64 &&
            program_output.num_samples() <= maximum_frames_ && program_output.has_valid_channels())
            program_output.clear();
        if (monitor && monitor->num_channels() <= 64 && monitor->num_samples() <= maximum_frames_ &&
            monitor->has_valid_channels())
            monitor->clear();
        renderer_.reset();
    };
    const auto frames = program_output.num_samples();
    const auto channels = program_audio_.num_channels();
    if (maximum_frames_ == 0 || frames == 0 || frames > maximum_frames_ ||
        program_output.num_channels() != channels || !program_output.has_valid_channels() ||
        input.num_samples() != frames || input.num_channels() != channels ||
        !input.has_valid_channels() ||
        (monitor && (monitor->num_channels() != channels || monitor->num_samples() != frames ||
                     !monitor->has_valid_channels() || overlaps(program_output, *monitor)))) {
        result.program.code = TimelineGraphProcessCode::InputShapeMismatch;
        clear_outputs();
        return result;
    }

    Command command;
    const bool has_command = commands_.try_pop(command);
    // The dequeue acquires the producer's route writes before its Start.
    const auto settings = controls_->read();
    const bool valid_route = settings.has_output_channel(channels);
    if (has_command) {
        // Route automation can invalidate a start after it was queued. Refuse
        // that command before it changes the transport or installs a mute.
        if (command.play && ((monitor && settings.enabled) || command.count_in) && !valid_route) {
            result.click = playback::ClickRenderStatus::kInvalidRoute;
        } else {
            renderer_.reset();
            count_in_ = command.count_in;
            if (command.play)
                result.transport_error = transport_.seek(command.position);
            if (result.transport_error == playback::TransportError::None)
                result.transport_error = transport_.set_playing(command.play);
        }
    }
    if (((monitor && settings.enabled) || count_in_) && !valid_route) {
        count_in_.reset();
        renderer_.reset();
        result.click = playback::ClickRenderStatus::kInvalidRoute;
    }
    playback::TransportSnapshot snapshot;
    if (result.transport_error == playback::TransportError::None)
        result.transport_error =
            output_host_time ? transport_.begin_block(static_cast<std::uint32_t>(frames),
                                                      *output_host_time, snapshot)
                             : transport_.begin_block(static_cast<std::uint32_t>(frames), snapshot);
    if (result.transport_error != playback::TransportError::None) {
        clear_outputs();
        return result;
    }

    auto program = program_audio_.view().slice(0, frames);
    program.clear();
    result.program = binding_.process(program, input, snapshot);
    if (!result.program) {
        clear_outputs();
        return result;
    }
    bool count_in_complete = false;
    if (count_in_) {
        for (std::uint8_t index = 0; index < snapshot.range_count; ++index) {
            const auto& range = snapshot.ranges[index];
            const auto muted =
                playback::click_tick_output_offset(range, *tempo_map_, count_in_->end_tick);
            count_in_complete = count_in_complete || muted < range.frame_count;
            for (std::size_t channel = 0; channel < channels; ++channel)
                std::fill_n(program.channel_ptr(channel) + range.sample_offset, muted, 0.0f);
        }
    }

    copy_audio(program, program_output);
    if (monitor) {
        copy_audio(program, *monitor);
        playback::ClickSchedule schedule{.meter_map = &*meter_};
        if (!settings.enabled && count_in_) {
            schedule.start_tick = count_in_->start_tick;
            schedule.end_tick = count_in_->end_tick;
        }
        if ((settings.enabled || count_in_) && valid_route)
            result.click = renderer_.render(*monitor, snapshot, schedule, settings.route);
        else
            renderer_.reset();
    } else {
        renderer_.reset();
    }
    if (count_in_complete)
        count_in_.reset();
    return result;
}

} // namespace pulp::host
