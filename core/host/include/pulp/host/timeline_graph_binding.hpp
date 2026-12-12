#pragma once

#include <pulp/audio/rt_safety_contract.hpp>
#include <pulp/host/signal_graph_prepared_topology_edit.hpp>
#include <pulp/host/timeline_device_resolver.hpp>
#include <pulp/playback/audio_renderer.hpp>
#include <pulp/playback/automation_limits.hpp>
#include <pulp/playback/event_compensation.hpp>
#include <pulp/playback/note_renderer.hpp>
#include <pulp/runtime/slot.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace pulp::host {

namespace detail {
struct TimelineGraphSharedBlockState;
struct TimelineGraphBoundTrack;
struct TimelineGraphBindingState;
struct TimelineGraphPreparedCandidate;
} // namespace detail

/// One device placement's lowering into the desktop SignalGraph adapter.
struct TimelineDeviceGraphRoute {
    timeline::ItemId device_placement_id;
    NodeId plugin_node = 0;
};

/// A track's audio and MIDI destinations in the desktop SignalGraph adapter.
/// `audio_destination` is required. `midi_destination == 0` leaves notes at
/// the track's MidiInput node without connecting them onward.
struct TimelineTrackGraphRoute {
    timeline::ItemId track_id;
    NodeId audio_destination = 0;
    PortIndex audio_destination_first_port = 0;
    NodeId midi_destination = 0;
    std::span<const TimelineDeviceGraphRoute> device_routes{};
    /// Optional explicit end of a hosted device chain. When both nodes are
    /// nonzero, this source feeds the track mixer. Arrangement audio enters
    /// `audio_destination`; when that is the same node and first port as the
    /// final destination, it joins the device output at the mixer instead.
    /// Other paths must reach the final destination through this mixer.
    /// With both zero, the mixer sits between arrangement audio and
    /// `audio_destination`.
    NodeId post_device_audio_source = 0;
    PortIndex post_device_audio_source_first_port = 0;
    NodeId post_mixer_audio_destination = 0;
    PortIndex post_mixer_audio_destination_first_port = 0;
};

struct TimelineGraphBindingConfig {
    std::uint32_t audio_channels = 2;
    std::size_t maximum_note_events_per_track_per_block = 1024;
    playback::AudioRendererLimits audio_limits{};
    playback::AutomationPlaybackLimits automation_limits =
        playback::AutomationPlaybackLimits::platform_defaults();
};

enum class TimelineGraphAdmissionCode : std::uint8_t {
    Accepted,
    InvalidConfiguration,
    DuplicateTrack,
    MissingTrack,
    MissingDestination,
    DestinationPortRange,
    IncompletePostDeviceRoute,
    MissingPostDeviceRoute,
    SourcePortRange,
    NodeLimitExceeded,
    ConnectionLimitExceeded,
    PerNodePortLimitExceeded,
    TotalPortLimitExceeded,
    RoutedPlanRejected,
    RoutedTopologyIneligible,
    GraphMutationFailed,
    GraphPrepareFailed,
    SampleRateMismatch,
    NoteCapacityExceeded,
    MissingDevicePlacement,
    UnexpectedDevicePlacement,
    DuplicateDevicePlacement,
    MissingDeviceNode,
    DeviceNodeNotPlugin,
    UnresolvedDevicePlugin,
    DuplicateDeviceNodeOwnership,
    UnknownAutomationParameter,
    ReadOnlyAutomationParameter,
    NonAutomatableAutomationParameter,
    DeviceNodeAutomationConflict,
    AutomationRendererRejected,
    RealtimeStretchRejected,
    CleanupRecoveryRequired,
    MissingProgramProject,
    ProgramProjectMismatch,
    MissingProgramSequence,
    UnsupportedDeviceChain,
    UnsupportedDevicePosition,
    UnsupportedDeviceSlotKind,
    UnsupportedDeviceKind,
    UnsupportedDeviceBinding,
    UnsupportedDeviceBypass,
    UnsupportedDeviceWetDry,
    UnsupportedDeviceState,
    MixedDeviceOwnership,
    DeviceFactoryFailed,
    /// A device's backend cannot report latency, or asked and the plugin
    /// errored. The number is a placeholder rather than a fact, and treating an
    /// unanswered question as a confident zero is exactly what a delay proof
    /// would then certify, so admission fails closed instead.
    EventDeviceLatencyUnavailable,
    /// A device reported a negative latency, or one past the graph's declared
    /// per-node ceiling. `actual` carries the reported value and `limit` the
    /// ceiling.
    EventDeviceLatencyOutOfRange,
    /// A track offers live input into an event chain that is compensated by
    /// reading ahead. Scheduled events can be issued early; a live note cannot,
    /// so the two would diverge by exactly the chain's event latency. The pair
    /// is refused until a per-track monitor policy defines what the musician
    /// hears.
    EventChainLiveInputUnsupported,
    /// A caller-owned device has an audio path to a destination that bypasses
    /// its post-device mixer. `item` names the track and `node` the source.
    PostDeviceAudioBypass,
};

/// Structured admission result. Capacity failures always report the exact
/// candidate value and the limit that rejected it; `item`/`node` identify the
/// relevant route where one exists.
struct TimelineGraphAdmission {
    TimelineGraphAdmissionCode code = TimelineGraphAdmissionCode::Accepted;
    std::uint64_t actual = 0;
    std::uint64_t limit = 0;
    timeline::ItemId item;
    NodeId node = 0;
    constexpr explicit operator bool() const noexcept {
        return code == TimelineGraphAdmissionCode::Accepted;
    }
};

enum class TimelineGraphProcessCode : std::uint8_t {
    Ok,
    MissingProgram,
    InvalidTransport,
    NoteRenderFailed,
    AudioRenderFailed,
    RealtimeStretchGap,
    RealtimeStretchStateRequired,
    RealtimeStretchStalePublication,
    RealtimeStretchImpossibleRatio,
    RealtimeStretchBackpressure,
    RealtimeStretchUnderflow,
    RealtimeStretchUnsupportedScrubbing,
    CapacityExceeded,
    InputShapeMismatch,
    TopologyChanged,
    AutomationRenderFailed,
    AutomationDeliveryFailed,
    RoutedDispatchFailed,
    CleanupFailed,
    /// A compensating event shift met a transport range that locates events by
    /// host beat rather than by document sample, so the shift has no origin to
    /// land on. It fails closed rather than silently dropping the shift. A
    /// read-ahead that runs past an enabled loop's end does NOT reach here: it
    /// is folded to the post-wrap content and plays.
    EventCompensationUnsupported,
};

struct TimelineGraphProcessResult {
    TimelineGraphProcessCode code = TimelineGraphProcessCode::Ok;
    std::uint32_t emitted_note_events = 0;
    std::uint32_t dropped_note_events = 0;
    std::uint32_t candidate_automation_events = 0;
    std::uint32_t emitted_automation_events = 0;
    std::uint32_t coalesced_automation_events = 0;
    constexpr explicit operator bool() const noexcept {
        return code == TimelineGraphProcessCode::Ok;
    }
};

/// Desktop adapter that lowers phase-1 timeline tracks into stable SignalGraph
/// nodes. The graph and program store must outlive this binding. Topology work
/// is control-thread-only; process() is the single audio-thread entry point.
class TimelineGraphPlaybackBinding {
  public:
    static constexpr audio::RtSafetyClass process_rt_safety_class =
        audio::RtSafetyClass::AudioCallbackSafeAfterPrepare;
    static constexpr std::size_t maximum_graph_midi_events_per_block = 1024;

    TimelineGraphPlaybackBinding(SignalGraph& graph, const playback::PlaybackProgramStore& store);
    ~TimelineGraphPlaybackBinding();
    TimelineGraphPlaybackBinding(const TimelineGraphPlaybackBinding&) = delete;
    TimelineGraphPlaybackBinding& operator=(const TimelineGraphPlaybackBinding&) = delete;

    TimelineGraphAdmission preflight(const playback::PlaybackProgram& program,
                                     std::span<const TimelineTrackGraphRoute> routes,
                                     const TimelineGraphBindingConfig& config,
                                     int maximum_block_size) const;

    /// Reconciles stable ItemId-keyed nodes through an isolated prepared graph
    /// transaction and pins canonical routed execution. Existing nodes for
    /// unchanged track IDs retain their SignalGraph NodeIds across calls. A
    /// failed mutation, prepare, routed admission, or commit leaves both the
    /// live graph and the binding's last published state untouched unless a
    /// quiesced lifecycle rollback fails, in which case both revoke publication.
    TimelineGraphAdmission prepare(const playback::PlaybackProgram& program,
                                   std::span<const TimelineTrackGraphRoute> routes,
                                   const TimelineGraphBindingConfig& config, double sample_rate,
                                   int maximum_block_size);

    /// Re-publishes content for the existing topology as one immutable binding
    /// generation. This is the only content-program adoption path; process()
    /// never independently latches PlaybackProgramStore.
    TimelineGraphAdmission adopt_program(const playback::PlaybackProgram& program);
    TimelineGraphAdmission adopt_latest_program();

    /// Check the proposed sequence before committing a live mixer command.
    /// A missing post-device route names the track requiring it, which can
    /// differ from the edited track when solo in place changes audibility.
    TimelineGraphAdmission
    preflight_mixer_audibility_edit(const timeline::Sequence& proposed) const;

    /// Dimension-changing prepare for a host lifecycle boundary where audio
    /// process(), MIDI injection, and anticipation are stopped. External plugins
    /// and retained custom nodes are re-prepared; renderer carry is deliberately
    /// reset after a successful sample-rate or maximum-block change.
    TimelineGraphAdmission prepare_quiesced(const playback::PlaybackProgram& program,
                                            std::span<const TimelineTrackGraphRoute> routes,
                                            const TimelineGraphBindingConfig& config,
                                            double sample_rate, int maximum_block_size);

    using BeforeBindingPublishHookForTest = void (*)(void*) noexcept;
    void set_before_binding_publish_hook_for_test(BeforeBindingPublishHookForTest hook,
                                                  void* context = nullptr) noexcept {
        before_binding_publish_hook_for_test_ = hook;
        before_binding_publish_context_for_test_ = context;
    }
    void set_before_graph_commit_hook_for_test(BeforeBindingPublishHookForTest hook,
                                               void* context = nullptr) noexcept {
        before_graph_commit_hook_for_test_ = hook;
        before_graph_commit_context_for_test_ = context;
    }

    TimelineGraphProcessResult process(audio::BufferView<float>& output,
                                       const audio::BufferView<const float>& input,
                                       const playback::TransportSnapshot& transport) noexcept;

    NodeId audio_node_for(timeline::ItemId track_id) const noexcept;
    NodeId midi_input_node_for(timeline::ItemId track_id) const noexcept;
    /// Returns the ephemeral graph node for a resolver-owned placement.
    NodeId device_node_for(timeline::ItemId placement_id) const noexcept;
    /// The prepared event-scheduling shift for a track, resolved once at
    /// admission from the device latencies the resolver discovered. Zero for an
    /// unknown track and for every chain with no event-domain latency.
    playback::EventCompensationShift
    event_compensation_shift_for(timeline::ItemId track_id) const noexcept;
    playback::RendererProgramKey renderer_key_for(timeline::ItemId track_id) const noexcept;
    playback::RendererCarryState renderer_state_for(timeline::ItemId track_id) const noexcept;

    /// Installs a control-thread test factory; null restores the production resolver.
    void set_timeline_device_factory_for_test(TimelineDeviceSlotFactory factory) noexcept {
        timeline_device_factory_ = factory ? factory : &load_builtin_plugin;
    }

  private:
    TimelineGraphAdmission build_candidate(const playback::PlaybackProgram& program,
                                           std::span<const TimelineTrackGraphRoute> routes,
                                           const TimelineGraphBindingConfig& config,
                                           double sample_rate, int maximum_block_size,
                                           detail::TimelineGraphPreparedCandidate& candidate) const;
    TimelineGraphAdmission prepare_impl(const playback::PlaybackProgram& program,
                                        std::span<const TimelineTrackGraphRoute> routes,
                                        const TimelineGraphBindingConfig& config,
                                        double sample_rate, int maximum_block_size, bool quiesced);
    void remove_all_owned_nodes() noexcept;

    SignalGraph& graph_;
    const playback::PlaybackProgramStore& store_;
    std::shared_ptr<detail::TimelineGraphSharedBlockState> shared_;
    std::shared_ptr<detail::ExactParameterIngressOwner> automation_claim_owner_;
    runtime::Slot<const detail::TimelineGraphBindingState> state_;
    std::uint64_t binding_instance_id_ = 0;
    TimelineDeviceSlotFactory timeline_device_factory_ = &load_builtin_plugin;
    BeforeBindingPublishHookForTest before_binding_publish_hook_for_test_ = nullptr;
    void* before_binding_publish_context_for_test_ = nullptr;
    BeforeBindingPublishHookForTest before_graph_commit_hook_for_test_ = nullptr;
    void* before_graph_commit_context_for_test_ = nullptr;
};

} // namespace pulp::host
