#pragma once

#include <pulp/audio/buffer.hpp>
#include <pulp/audio/rt_safety_contract.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/playback/transport.hpp>
#include <pulp/runtime/spsc_queue.hpp>
#include <pulp/timeline/item_id.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace pulp::playback {

enum class TrackMonitorMode : std::uint8_t { Off, Input, Auto };

/// Input is always live. Auto monitors an armed track while stopped or
/// recording and leaves ordinary playback to the recorded material.
constexpr bool monitor_track_input(TrackMonitorMode mode, bool armed, bool playing,
                                   bool recording) noexcept {
    return mode == TrackMonitorMode::Input ||
           (mode == TrackMonitorMode::Auto && armed && (!playing || recording));
}

struct CaptureTrackConfig {
    timeline::ItemId track_id;
    timeline::ItemId take_lane_id;
    std::uint32_t input_channel = 0;
    std::uint32_t output_channel = 0;
    std::uint32_t channel_count = 0;
    bool armed = false;
    bool monitor = false;
    bool capture_midi = false;
    /// When present, gates the configured software monitor route.
    std::optional<TrackMonitorMode> monitor_mode;
};

struct CaptureEngineConfig {
    static constexpr std::uint64_t kDefaultMaximumPreallocatedBytes = 512ull * 1024ull * 1024ull;

    timebase::RationalRate sample_rate;
    std::uint32_t maximum_block_size = 0;
    std::uint64_t maximum_take_frames = 0;
    std::uint32_t take_slots_per_track = 0;
    std::uint32_t midi_events_per_take = 0;
    /// Budget for storage reserved by prepare(), including the event queue.
    std::uint64_t maximum_preallocated_bytes = kDefaultMaximumPreallocatedBytes;
    std::vector<CaptureTrackConfig> tracks;
    /// Match arriving input to the transport position this many frames earlier.
    std::uint64_t placement_delay_frames = 0;
};

struct CaptureSession {
    /// Window boundaries are document samples, projected through host beat
    /// mapping when present. Captured frame counts remain input-sample counts.
    timebase::SamplePosition count_in_start;
    timebase::SamplePosition punch_in;
    bool has_punch_out = false;
    timebase::SamplePosition punch_out;
    bool loop_enabled = false;
    timebase::SamplePosition loop_start;
    timebase::SamplePosition loop_end;
    bool metronome_enabled = false;
    std::uint32_t metronome_output_channel = 0;
    timebase::TickDuration metronome_interval{timebase::kTicksPerQuarter};
    float metronome_level = 0.25f;
};

struct CaptureTakeHandle {
    std::uint32_t slot = 0;
    std::uint32_t generation = 0;
    constexpr auto operator<=>(const CaptureTakeHandle&) const = default;
};

struct CapturedMidiEvent {
    midi::MidiEvent event;
    std::uint64_t take_frame = 0;
};

enum class CaptureCommandType : std::uint8_t {
    Start,
    Stop, ///< Drain pending delayed input before reporting Stopped.
    Cancel,
    ReleaseTake,
    /// At the next callback; monitoring changes immediately, while capture and
    /// take completion follow that boundary through the placement delay.
    SetTrackArm,
    SetTrackMonitorMode, ///< At the next callback. Input/Auto require a prepared software route.
};

struct CaptureCommand {
    CaptureCommandType type = CaptureCommandType::Start;
    std::uint64_t sequence = 0;
    CaptureSession session;
    CaptureTakeHandle take;
    timeline::ItemId track_id;
    bool armed = false;
    TrackMonitorMode monitor_mode = TrackMonitorMode::Off;
};

enum class CaptureEventType : std::uint8_t {
    Started,
    TakeCompleted,
    Stopped,
    Cancelled,
    CommandRejected,
    NoFreeTakeSlot,
    TakeCapacityExceeded,
    MidiCapacityExceeded,
    TakeCancelled,
    /// Click delivery was refused by its callback budget; recording continues.
    /// Reported at most once per accepted Start, including across loop passes.
    MetronomeOverloaded,
};

struct CaptureEvent {
    CaptureEventType type = CaptureEventType::Started;
    std::uint64_t sequence = 0;
    timeline::ItemId track_id;
    timeline::ItemId take_lane_id;
    CaptureTakeHandle take;
    timebase::SamplePosition placement_start; ///< Transport position after input alignment.
    std::uint64_t frame_count = 0;
    std::uint32_t channel_count = 0;
    std::uint32_t midi_event_count = 0;
    bool loop_recording = false;
};

enum class CaptureProcessResult : std::uint8_t {
    Ok,
    NotPrepared,
    InvalidBuffers,
    InvalidTransport,
};

struct CaptureEngineStats {
    std::uint64_t completed_takes = 0;
    std::uint64_t dropped_commands = 0;
    std::uint64_t dropped_events = 0;
    std::uint64_t capacity_failures = 0;
};

/// Fixed-capacity input recorder. prepare() owns every allocation; process()
/// only mutates preallocated take slots and lock-free command/event queues.
/// Completed slots remain immutable until ReleaseTake reaches process().
class CaptureEngine {
  public:
    static constexpr std::size_t kMaximumTracks = 32;
    static constexpr std::size_t kMaximumTakeSlotsPerTrack = 64;
    static constexpr std::size_t kCommandQueueCapacity = 128;
    static constexpr std::size_t kMaximumMidiEventsPerBlock = 8'192;
    /// Queue depth at which only take completions can still be enqueued.
    static constexpr std::size_t kEventQueueCapacity = 256;
    static constexpr audio::RtSafetyClass process_rt_safety_class =
        audio::RtSafetyClass::AudioCallbackSafeAfterPrepare;

    bool prepare(const CaptureEngineConfig& config);
    void release() noexcept;

    bool enqueue_command(const CaptureCommand& command) noexcept;
    /// Delivers events in publication order, including click diagnostics.
    bool pop_event(CaptureEvent& event) noexcept;

    /// Host-beat-mapped ranges require precise tick endpoints. More than
    /// kMaximumMidiEventsPerBlock short MIDI events returns InvalidBuffers.
    /// Rejected blocks leave commands queued and active takes untouched.
    /// After a skipped block, interrupted takes are cancelled before commands
    /// run. Commands arriving during the drain wait for the next valid block.
    CaptureProcessResult process(const audio::BufferView<const float>& input,
                                 audio::BufferView<float>& monitor_output,
                                 const midi::MidiBuffer& midi_input,
                                 const TransportSnapshot& transport) noexcept;

    bool copy_audio(CaptureTakeHandle take, audio::BufferView<float> destination) const noexcept;
    bool copy_midi(CaptureTakeHandle take, std::span<CapturedMidiEvent> destination,
                   std::size_t& copied) const noexcept;

    float input_peak(std::size_t track_index) const noexcept;
    CaptureEngineStats stats() const noexcept;
    bool recording() const noexcept;

  private:
    friend struct CaptureEngineTestAccess;

    static constexpr std::size_t kCompletionReserve = kMaximumTracks * kMaximumTakeSlotsPerTrack;
    using EventQueue = runtime::SpscQueue<CaptureEvent, kEventQueueCapacity + kCompletionReserve>;

    enum class SlotState : std::uint8_t { Free, Recording, Completed };

    struct TakeSlot {
        SlotState state = SlotState::Free;
        std::uint32_t generation = 0;
        std::uint32_t track_index = 0;
        timebase::SamplePosition placement_start;
        std::uint64_t frame_count = 0;
        std::uint32_t midi_event_count = 0;
        bool audio_capacity_reported = false;
        bool midi_capacity_reported = false;
        std::vector<float> audio;
        std::vector<CapturedMidiEvent> midi;
    };

    struct CapturePosition {
        timebase::SamplePosition sample;
        bool eligible = false;
        bool loop_wrap = false;
        bool punch_end_before = false;
        bool punch_end_after = false;
        std::uint32_t armed_tracks = 0;
        std::uint32_t disarm_after = 0;
    };

    struct CaptureWindow {
        const TransportRange* range = nullptr;
        const timebase::CompiledTempoMap* tempo_map = nullptr;
        std::uint32_t first = 0;
        std::uint32_t end = 0;
        bool punch_end_reached = false;
        bool loop_wrap = false;
    };

    struct TrackRuntime {
        std::int32_t active_slot = -1;
        bool capture_disabled = false;
        bool armed = false;
        std::optional<TrackMonitorMode> monitor_mode;
        float monitor_gain = -1.0f;
    };

    // Borrowed only within one capture_range call; each track still owns its copy.
    struct MidiAppendCache {
        std::span<const CapturedMidiEvent> events;
        std::uint64_t base = 0;
        std::uint32_t frames = 0;
        bool complete = false;
    };

    struct MidiBlock {
        const midi::MidiBuffer& input;
        std::span<std::uint16_t> remaining{};
        std::size_t visits = 0;
        std::size_t comparisons = 0;
        bool indexed = false;
    };
    static_assert(kMaximumMidiEventsPerBlock <= 65'536);

    static bool valid_config(const CaptureEngineConfig& config,
                             std::uint64_t storage_bytes) noexcept;
    static bool valid_session(const CaptureSession& session) noexcept;
    static timebase::SamplePosition add_frames(timebase::SamplePosition start,
                                               std::uint32_t frames) noexcept;

    template <typename Apply> void drain_commands(Apply&& apply) noexcept {
        // The consumer owns the read position. Refills can only add work
        // beyond the queue depth observed here.
        const auto admitted = commands_.size_approx();
        CaptureCommand command;
        for (std::size_t index = 0; index < admitted && commands_.try_pop(command); ++index)
            apply(command);
    }

    void apply_command(const CaptureCommand& command) noexcept;
    void apply_track_command(const CaptureCommand& command) noexcept;
    void start_session(const CaptureCommand& command) noexcept;
    void stop_session(const CaptureCommand& command, bool cancelled) noexcept;
    void finish_session(bool cancelled) noexcept;
    void release_take(CaptureTakeHandle take) noexcept;
    void push_event(const CaptureEvent& event) noexcept;
    void push_session_event(CaptureEventType type, std::uint64_t sequence) noexcept;
    void monitor_inputs(const audio::BufferView<const float>& input,
                        audio::BufferView<float>& output,
                        const TransportSnapshot& transport) noexcept;
    void render_metronome(audio::BufferView<float>& output,
                          const TransportSnapshot& transport) noexcept;
    CaptureProcessResult process_block(const audio::BufferView<const float>& input,
                                       audio::BufferView<float>& monitor_output, MidiBlock& midi,
                                       const TransportSnapshot& transport) noexcept;
    std::span<const std::uint16_t> midi_window(MidiBlock& midi, std::uint32_t offset,
                                               std::uint32_t frames) noexcept;
    void process_range(const audio::BufferView<const float>& input, MidiBlock& midi,
                       const TransportRange& range,
                       const timebase::CompiledTempoMap& tempo_map) noexcept;
    bool handle_range_boundary(const TransportRange& range) noexcept;
    void process_delayed(const audio::BufferView<const float>& input, MidiBlock& midi,
                         std::uint32_t source_offset, std::uint32_t frames,
                         const CaptureWindow& window) noexcept;
    void capture_range(const audio::BufferView<const float>& input, MidiBlock& midi,
                       std::uint32_t source_offset, std::uint32_t frames,
                       timebase::SamplePosition timeline_start,
                       std::uint32_t armed_tracks) noexcept;
    std::uint32_t armed_tracks() const noexcept;
    void finalize_track_take(std::size_t track_index) noexcept;
    void reset_placement_delay() noexcept;
    void finalize_active_takes() noexcept;
    void cancel_active_takes() noexcept;
    TakeSlot* begin_take(std::size_t track_index,
                         timebase::SamplePosition placement_start) noexcept;
    void append_audio(TakeSlot& slot, const CaptureTrackConfig& track,
                      const audio::BufferView<const float>& input, std::uint32_t source_offset,
                      std::uint32_t frames) noexcept;
    // Returns input visits for deterministic work tests, without persistent counters.
    std::size_t append_midi(TakeSlot& slot, const midi::MidiBuffer& input,
                            std::uint32_t source_offset, std::uint32_t frames,
                            MidiAppendCache& cache,
                            std::span<const std::uint16_t> indices) noexcept;
    bool valid_handle(CaptureTakeHandle take) const noexcept;

    CaptureEngineConfig config_;
    std::vector<TrackRuntime> track_runtime_;
    std::vector<TakeSlot> slots_;
    std::array<std::atomic<float>, kMaximumTracks> input_peaks_{};
    runtime::SpscQueue<CaptureCommand, kCommandQueueCapacity> commands_;
    std::optional<EventQueue> events_;
    CaptureSession session_;
    std::vector<CapturePosition> placement_history_;
    std::vector<std::uint16_t> midi_index_;
    std::size_t history_cursor_ = 0;
    std::size_t history_fill_remaining_ = 0;
    std::size_t placement_tail_remaining_ = 0;
    std::uint64_t active_sequence_ = 0;
    timebase::SamplePosition expected_timeline_sample_;
    std::uint64_t previous_block_index_ = 0;
    std::uint64_t previous_playback_epoch_ = 0;
    std::uint64_t previous_loop_pass_index_ = 0;
    bool previous_host_beat_mapping_ = false;
    bool has_previous_range_ = false;
    bool metronome_overload_reported_ = false;
    bool stop_pending_ = false;
    bool recording_ = false;
    bool prepared_ = false;
    std::atomic<bool> recording_snapshot_{false};
    std::atomic<std::uint64_t> completed_takes_{0};
    std::atomic<std::uint64_t> dropped_commands_{0};
    std::atomic<std::uint64_t> dropped_events_{0};
    std::atomic<std::uint64_t> capacity_failures_{0};
};

static_assert(std::atomic<float>::is_always_lock_free);

} // namespace pulp::playback
