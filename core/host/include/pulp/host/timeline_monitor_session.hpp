#pragma once

#include <pulp/host/monitor_click_controls.hpp>
#include <pulp/host/timeline_graph_binding.hpp>
#include <pulp/playback/metronome.hpp>
#include <pulp/playback/transport.hpp>
#include <pulp/runtime/spsc_queue.hpp>

#include <cstdint>
#include <memory>
#include <optional>

namespace pulp::host {

struct TimelineMonitorProcessResult {
    TimelineGraphProcessResult program;
    playback::TransportError transport_error = playback::TransportError::None;
    playback::ClickRenderStatus click = playback::ClickRenderStatus::kOk;

    explicit operator bool() const noexcept {
        return static_cast<bool>(program) && transport_error == playback::TransportError::None &&
               click == playback::ClickRenderStatus::kOk;
    }
};

/// Owns a timeline's live monitor controls, transport and click voice. The
/// binding must outlive the session; prepare it for the supplied program before
/// preparing the session. The session retains its tempo map. Recreate it when
/// adopting a different tempo or meter map. Setup and destruction require a stopped callback.
class TimelineMonitorSession {
  public:
    TimelineMonitorSession(TimelineGraphPlaybackBinding& binding,
                           const playback::PlaybackProgram& program);

    bool valid() const noexcept {
        return controls_.has_value();
    }
    state::StateStore& state() noexcept {
        return state_;
    }

    bool prepare(const timebase::CompiledMeterMap& meter, std::uint32_t channels,
                 const playback::MasterTransportConfig& config);

    /// Single control-thread producer. A successful start latches count-in bars
    /// and queues one coherent seek/play/window command. A full queue refuses
    /// the request without moving the transport. One command is consumed per block.
    /// Count-in requires looping to be disabled until performance starts.
    /// An enabled click or count-in requires a channel present in the prepared
    /// output. Refusal leaves the transport and any queued commands unchanged.
    bool start(timebase::TickPosition performance_start) noexcept;
    bool stop() noexcept;

    /// program_output is the recording/bounce tap. monitor, when supplied, must
    /// have disjoint storage from every program channel and receives the click
    /// after the program copy. Both views have the prepared channel count.
    /// Failure clears output views within the prepared bounds; click overload
    /// preserves program audio and is reported separately. The callback does
    /// not allocate.
    /// A route invalidated after start refuses the queued start or cancels an
    /// active count-in mute, preserving program audio and reporting kInvalidRoute.
    TimelineMonitorProcessResult
    process(audio::BufferView<float>& program_output, const audio::BufferView<const float>& input,
            audio::BufferView<float>* monitor = nullptr,
            std::optional<playback::TempoSyncHostTime> output_host_time = std::nullopt) noexcept;

    /// Direct transport access is for a quiesced or single-threaded render.
    /// Live controls use start()/stop(); do not write this transport concurrently
    /// with process(), which consumes those commands as its single writer.
    playback::MasterTransport& transport() noexcept {
        return transport_;
    }

  private:
    struct Command {
        bool play = false;
        timebase::TickPosition position{};
        std::optional<playback::CountInWindow> count_in;
    };

    TimelineGraphPlaybackBinding& binding_;
    std::shared_ptr<const timebase::CompiledTempoMap> tempo_map_;
    state::StateStore state_;
    std::optional<MonitorClickControls> controls_;
    std::optional<timebase::CompiledMeterMap> meter_;
    playback::MasterTransport transport_;
    playback::MonitorClickRenderer renderer_;
    runtime::SpscQueue<Command, 16> commands_;
    std::optional<playback::CountInWindow> count_in_;
    audio::Buffer<float> program_audio_;
    std::uint32_t maximum_frames_ = 0;
};

} // namespace pulp::host
