#pragma once

#include <pulp/host/custom_node_type.hpp>
#include <pulp/host/signal_graph_executor_contract.hpp>
#include <pulp/host/timeline_graph_binding.hpp>
#include <pulp/playback/event_compensation.hpp>
#include <pulp/playback/realtime_stretch_renderer.hpp>

#include "timeline_automation_delivery.hpp"

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pulp::host {

namespace detail::timeline_graph_binding {

inline TimelineGraphAdmission reject(TimelineGraphAdmissionCode code, std::uint64_t actual = 0,
                                     std::uint64_t limit = 0, timeline::ItemId item = {},
                                     NodeId node = 0) noexcept {
    return {code, actual, limit, item, node};
}

/// Whether applying this track's compiled mixer needs a post-device route the
/// binding owns. A device track silenced only because another track is soloed
/// does not: the binding cannot silence output it does not own, so that track
/// stays audible, as if it were solo-safe, instead of refusing the program.
/// An explicit mute, a polarity flip, or any gain or balance change still
/// needs the route. Without the authored track the mute is assumed explicit.
inline bool mixer_requires_post_device_route(const playback::PlaybackProgram& program,
                                             timeline::ItemId track_id,
                                             const playback::TrackMixerProgram& mixer) {
    if (mixer.transparent())
        return false;
    if (mixer.audible)
        return true;
    const auto& project = program.project_owner();
    const auto* sequence = project ? project->find_sequence(program.sequence_id()) : nullptr;
    const auto* authored = sequence ? sequence->find_track(track_id) : nullptr;
    if (authored == nullptr || authored->mixer().muted)
        return true;
    auto solo_suppressed = mixer;
    solo_suppressed.audible = true;
    return !solo_suppressed.transparent();
}

inline bool checked_add(std::uint64_t& value, std::uint64_t add) noexcept {
    if (add > std::numeric_limits<std::uint64_t>::max() - value)
        return false;
    value += add;
    return true;
}

inline std::string custom_type_id(std::uint64_t binding_instance_id, timeline::ItemId id) {
    return "pulp.timeline.arrangement-audio-track." + std::to_string(binding_instance_id) + "." +
           std::to_string(id.value);
}

inline std::string mixer_custom_type_id(std::uint64_t binding_instance_id, timeline::ItemId id) {
    return "pulp.timeline.post-device-track-mixer." + std::to_string(binding_instance_id) + "." +
           std::to_string(id.value);
}

inline double sample_rate_double(timebase::RationalRate rate) noexcept {
    return static_cast<double>(rate.as_long_double());
}

inline void saturating_add(std::uint32_t& destination, std::uint32_t value) noexcept {
    destination = value > std::numeric_limits<std::uint32_t>::max() - destination
                      ? std::numeric_limits<std::uint32_t>::max()
                      : destination + value;
}

struct DetachedAudioEdge {
    NodeId source_node = 0;
    PortIndex source_port = 0;
    NodeId dest_node = 0;
    PortIndex dest_port = 0;

    constexpr bool operator==(const DetachedAudioEdge&) const = default;
};

template <typename Range>
inline bool contains_detached_audio_edge(const Range& edges,
                                         const DetachedAudioEdge& edge) noexcept {
    // Keep this as a predicate search: clang-cl with MSVC STL 14.51 routes
    // std::find for this 16-byte record through an unsupported vectorized path.
    return std::any_of(edges.begin(), edges.end(),
                       [&](const DetachedAudioEdge& candidate) { return candidate == edge; });
}

inline bool is_plain_audio_edge(const Connection& connection,
                                const DetachedAudioEdge& edge) noexcept {
    return connection.source_node == edge.source_node &&
           connection.source_port == edge.source_port && connection.dest_node == edge.dest_node &&
           connection.dest_port == edge.dest_port && !connection.feedback && !connection.midi &&
           !connection.automation && !connection.audio_rate_modulation && !connection.sidechain;
}

} // namespace detail::timeline_graph_binding

struct detail::TimelineGraphSharedBlockState {
    std::atomic<const playback::PlaybackProgramBlock*> block{nullptr};
    std::atomic<const playback::TransportSnapshot*> transport{nullptr};
    std::atomic<playback::RealtimeStretchProgramRuntime*> realtime_stretch{nullptr};
    std::atomic<TimelineGraphProcessCode> audio_code{TimelineGraphProcessCode::Ok};

    void report_audio_code(TimelineGraphProcessCode code) noexcept {
        if (code == TimelineGraphProcessCode::Ok)
            return;
        auto observed = audio_code.load(std::memory_order_relaxed);
        for (;;) {
            const bool observed_is_hard = observed != TimelineGraphProcessCode::Ok &&
                                          observed != TimelineGraphProcessCode::RealtimeStretchGap;
            if (observed_is_hard || (observed == TimelineGraphProcessCode::RealtimeStretchGap &&
                                     code == TimelineGraphProcessCode::RealtimeStretchGap))
                return;
            if (audio_code.compare_exchange_weak(observed, code, std::memory_order_relaxed))
                return;
        }
    }
};

namespace detail::timeline_graph_binding {

struct AudioNodeInstance {
    AudioNodeInstance(std::shared_ptr<TimelineGraphSharedBlockState> shared,
                      std::shared_ptr<playback::ArrangementAudioTrackRenderer> renderer,
                      playback::AudioRendererLimits limits) noexcept
        : shared(std::move(shared)), renderer(std::move(renderer)), limits(limits) {}

    void process(audio::BufferView<float>& output) noexcept {
        // Each graph node owns its renderer, so parallel nodes share only the
        // atomic block pointers and failure code.
        const auto* block = shared->block.load(std::memory_order_acquire);
        const auto* transport = shared->transport.load(std::memory_order_acquire);
        auto* realtime_stretch = shared->realtime_stretch.load(std::memory_order_acquire);
        if (block == nullptr || transport == nullptr) {
            output.clear();
            shared->report_audio_code(TimelineGraphProcessCode::MissingProgram);
            return;
        }
        const auto status = renderer->process(*block, *transport, output, limits, realtime_stretch);
        if (status == playback::AudioRenderStatus::RealtimeStretchGap) {
            shared->report_audio_code(TimelineGraphProcessCode::RealtimeStretchGap);
            return;
        }
        if (status == playback::AudioRenderStatus::RealtimeStretchStateRequired) {
            shared->report_audio_code(TimelineGraphProcessCode::RealtimeStretchStateRequired);
            return;
        }
        if (status == playback::AudioRenderStatus::RealtimeStretchStalePublication) {
            shared->report_audio_code(TimelineGraphProcessCode::RealtimeStretchStalePublication);
            return;
        }
        if (status == playback::AudioRenderStatus::RealtimeStretchImpossibleRatio) {
            shared->report_audio_code(TimelineGraphProcessCode::RealtimeStretchImpossibleRatio);
            return;
        }
        if (status == playback::AudioRenderStatus::RealtimeStretchBackpressure) {
            shared->report_audio_code(TimelineGraphProcessCode::RealtimeStretchBackpressure);
            return;
        }
        if (status == playback::AudioRenderStatus::RealtimeStretchUnderflow) {
            shared->report_audio_code(TimelineGraphProcessCode::RealtimeStretchUnderflow);
            return;
        }
        if (status == playback::AudioRenderStatus::RealtimeStretchUnsupportedScrubbing) {
            shared->report_audio_code(
                TimelineGraphProcessCode::RealtimeStretchUnsupportedScrubbing);
            return;
        }
        if (status != playback::AudioRenderStatus::Rendered &&
            status != playback::AudioRenderStatus::Silent) {
            shared->report_audio_code(TimelineGraphProcessCode::AudioRenderFailed);
        }
    }

    std::shared_ptr<TimelineGraphSharedBlockState> shared;
    std::shared_ptr<playback::ArrangementAudioTrackRenderer> renderer;
    playback::AudioRendererLimits limits;
};

struct MixerNodeInstance {
    MixerNodeInstance(std::shared_ptr<TimelineGraphSharedBlockState> shared,
                      std::shared_ptr<playback::TrackMixerTrackRenderer> renderer,
                      playback::AudioRendererLimits limits) noexcept
        : shared(std::move(shared)), renderer(std::move(renderer)), limits(limits) {}

    void process(audio::BufferView<float>& output,
                 const audio::BufferView<const float>& input) noexcept {
        const auto* block = shared->block.load(std::memory_order_acquire);
        const auto* transport = shared->transport.load(std::memory_order_acquire);
        if (block == nullptr || transport == nullptr) {
            output.clear();
            shared->report_audio_code(TimelineGraphProcessCode::MissingProgram);
            return;
        }
        const auto status = renderer->process(*block, *transport, output, input, limits);
        if (status != playback::AudioRenderStatus::Rendered &&
            status != playback::AudioRenderStatus::Silent) {
            output.clear();
            shared->report_audio_code(TimelineGraphProcessCode::AudioRenderFailed);
        }
    }

    std::shared_ptr<TimelineGraphSharedBlockState> shared;
    std::shared_ptr<playback::TrackMixerTrackRenderer> renderer;
    playback::AudioRendererLimits limits;
};

} // namespace detail::timeline_graph_binding

struct detail::TimelineGraphBoundTrack {
    timeline::ItemId id;
    NodeId audio_node = 0;
    NodeId mixer_node = 0;
    NodeId midi_node = 0;
    std::shared_ptr<playback::ArrangementAudioTrackRenderer> audio_renderer;
    std::shared_ptr<playback::TrackMixerTrackRenderer> mixer_renderer;
    std::unique_ptr<playback::ArrangementNoteRenderer> note_renderer;
};

namespace detail {
struct TimelineGraphBoundDevice {
    timeline::ItemId track_id;
    timeline::DevicePlacement declaration;
    NodeId plugin_node = 0;
};
} // namespace detail

struct detail::TimelineGraphBindingState {
    std::vector<std::shared_ptr<TimelineGraphBoundTrack>> tracks;
    std::vector<TimelineGraphBoundDevice> owned_devices;
    std::vector<std::shared_ptr<TimelineGraphAutomationTrack>> automation_tracks;
    /// One prepared event-scheduling shift per entry of `tracks`, in the same
    /// order. Held here rather than in the shared bound track so a republished
    /// generation carries its own value: the shift is a host fact, and the
    /// program it schedules against must never become a function of the graph.
    std::vector<playback::EventCompensationShift> track_event_shifts;
    TimelineGraphBindingConfig config;
    std::vector<timeline::ItemId> prepared_track_ids;
    std::vector<timeline::ItemId> post_device_routed_track_ids;
    std::vector<timeline_graph_binding::DetachedAudioEdge> detached_post_device_bypasses;
    std::shared_ptr<const playback::PlaybackProgram> program;
    std::shared_ptr<playback::RealtimeStretchProgramRuntime> realtime_stretch;
    SignalGraph::ExecutionSnapshot graph_snapshot;
    std::shared_ptr<ExactParameterIngressOwner> automation_claim_owner;
    mutable std::atomic<bool> delivery_poisoned{false};
    double prepared_sample_rate = 0.0;
    std::uint32_t prepared_max_block_size = 0;
};

struct detail::TimelineGraphPreparedCandidate {
    explicit TimelineGraphPreparedCandidate(
        runtime::Slot<const TimelineGraphBindingState>::ReadGuard previous_state)
        : previous(std::move(previous_state)) {}

    runtime::Slot<const TimelineGraphBindingState>::ReadGuard previous;
    std::shared_ptr<TimelineGraphBindingState> next;
    std::unique_ptr<SignalGraph::PreparedTopologyEdit> edit;
};

namespace detail::timeline_graph_binding {

TimelineGraphAdmission validate_timeline_graph_routes(
    const SignalGraph& graph, const playback::PlaybackProgram& program,
    std::span<const TimelineTrackGraphRoute> ordered, const TimelineGraphBindingConfig& config,
    std::vector<NodeId>& claimed_device_nodes,
    std::vector<std::vector<TimelineAutomationRouteMetadata>>& route_metadata);

TimelineGraphAdmission
reconcile_track_connections(const std::unique_ptr<SignalGraph::PreparedTopologyEdit>& edit,
                            const std::shared_ptr<TimelineGraphBoundTrack>& track,
                            const TimelineTrackGraphRoute& route,
                            const TimelineGraphBindingConfig& config);

TimelineGraphAdmission resolve_timeline_device_route(
    const playback::PlaybackProgram& program, TimelineTrackGraphRoute& route,
    const std::shared_ptr<TimelineGraphBoundTrack>& track,
    const std::unique_ptr<SignalGraph::PreparedTopologyEdit>& edit,
    const TimelineGraphBindingState* previous, TimelineDeviceSlotFactory factory,
    std::vector<TimelineDeviceGraphRoute>& generated_routes,
    std::vector<TimelineAutomationRouteMetadata>& metadata, std::vector<NodeId>& claimed_nodes,
    std::vector<TimelineGraphBoundDevice>& owned_devices,
    playback::EventCompensationShift& event_shift);

const timeline::Track* timeline_project_track_for(const playback::PlaybackProgram& program,
                                                  timeline::ItemId track_id,
                                                  TimelineGraphAdmission& error) noexcept;

TimelineGraphAdmission
remove_stale_timeline_devices(const std::unique_ptr<SignalGraph::PreparedTopologyEdit>& edit,
                              const TimelineGraphBindingState* previous,
                              std::span<const TimelineGraphBoundDevice> retained);

TimelineGraphAdmission
validate_owned_timeline_devices(const playback::PlaybackProgram& program,
                                std::span<const TimelineGraphBoundDevice> devices) noexcept;

/// The graph's own per-node latency ceiling, reused rather than redeclared so
/// the event lane and the audio lane cannot disagree about what is expressible.
/// At 48 kHz it is roughly 1.365 s, which bounds how far ahead an event chain
/// may be read.
inline constexpr int kEventDeviceLatencyCeilingSamples = CustomNodeType::kMaxLatencySamples;

/// Reads one admitted device's latency on the control thread and range-checks
/// it. Never called from process(): reaching into a live PluginSlot for
/// metadata is control-thread-only work, and the value is cached into the
/// prepared binding exactly once.
TimelineGraphAdmission resolve_event_device_latency(const PluginSlot& slot,
                                                    timeline::ItemId placement_id, NodeId node,
                                                    int& latency_samples) noexcept;

/// The event-domain latency one admitted placement contributes to its track's
/// scheduling shift.
///
/// A device that converts events to audio contributes zero: the graph's own
/// delay compensation already aligns its audio output against every sibling
/// branch, so adding the same number to the event window would compensate it
/// twice and pull the stream early. Only a device that delays the EVENTS it
/// passes on moves the window.
int event_domain_latency_samples(const timeline::DevicePlacement& placement,
                                 int reported_latency_samples) noexcept;

/// Decides whether a prepared shift may coexist with the track's declared
/// providers, and turns an accumulation failure into a typed admission.
TimelineGraphAdmission admit_event_compensation(const playback::EventCompensationResult& resolved,
                                                playback::ProviderSelectorProgram provider,
                                                timeline::ItemId track_id) noexcept;

TimelineGraphAdmission reconcile_detached_post_device_bypasses(
    const std::unique_ptr<SignalGraph::PreparedTopologyEdit>& edit,
    const TimelineGraphBindingState* previous, std::span<const TimelineTrackGraphRoute> ordered,
    TimelineGraphBindingState& next);

inline TimelineGraphAdmission admit_candidate(const SignalGraph& graph,
                                              std::span<const GraphNode> nodes,
                                              std::span<const Connection> connections) {
    const auto graph_limits = graph.limits();
    if (nodes.size() > graph_limits.max_nodes)
        return reject(TimelineGraphAdmissionCode::NodeLimitExceeded, nodes.size(),
                      graph_limits.max_nodes);
    if (connections.size() > graph_limits.max_connections)
        return reject(TimelineGraphAdmissionCode::ConnectionLimitExceeded, connections.size(),
                      graph_limits.max_connections);
    std::uint64_t graph_ports = 0;
    for (const auto& node : nodes) {
        if (!checked_add(graph_ports,
                         static_cast<std::uint64_t>(std::max(0, node.num_input_ports))) ||
            !checked_add(graph_ports,
                         static_cast<std::uint64_t>(std::max(0, node.num_output_ports))))
            return reject(TimelineGraphAdmissionCode::TotalPortLimitExceeded,
                          std::numeric_limits<std::uint64_t>::max(), graph_limits.max_ports);
    }
    if (graph_ports > graph_limits.max_ports)
        return reject(TimelineGraphAdmissionCode::TotalPortLimitExceeded, graph_ports,
                      graph_limits.max_ports);

    const auto routed = validate_signal_graph_executor_topology(nodes, connections);
    switch (routed.code) {
    case ExecutorTopologyValidationCode::Accepted:
        return {};
    case ExecutorTopologyValidationCode::TopologyIneligible:
        return reject(TimelineGraphAdmissionCode::RoutedTopologyIneligible);
    case ExecutorTopologyValidationCode::NodeLimitExceeded:
        return reject(TimelineGraphAdmissionCode::NodeLimitExceeded, routed.actual, routed.limit,
                      {}, routed.node);
    case ExecutorTopologyValidationCode::ConnectionLimitExceeded:
        return reject(TimelineGraphAdmissionCode::ConnectionLimitExceeded, routed.actual,
                      routed.limit, {}, routed.node);
    case ExecutorTopologyValidationCode::PerNodePortLimitExceeded:
        return reject(TimelineGraphAdmissionCode::PerNodePortLimitExceeded, routed.actual,
                      routed.limit, {}, routed.node);
    case ExecutorTopologyValidationCode::TotalPortLimitExceeded:
        return reject(TimelineGraphAdmissionCode::TotalPortLimitExceeded, routed.actual,
                      routed.limit, {}, routed.node);
    case ExecutorTopologyValidationCode::PlanRejected:
        return reject(TimelineGraphAdmissionCode::RoutedPlanRejected, routed.index, 0, {},
                      routed.node);
    }
    return reject(TimelineGraphAdmissionCode::RoutedPlanRejected);
}

} // namespace detail::timeline_graph_binding

} // namespace pulp::host
