#pragma once

// Runtime and mutation surface for the Pulp host signal graph. Include the
// focused node, connection, or custom-node header when runtime access is not
// required.

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <limits>
#include <optional>
#include <pulp/audio/buffer.hpp>
#include <pulp/audio/live_dsp_telemetry.hpp>
#include <pulp/audio/load_measurer.hpp>
#include <pulp/format/audio_input_provider.hpp>
#include <pulp/format/audio_workgroup_client.hpp>
#include <pulp/format/graph_runtime_executor.hpp>
#include <pulp/host/anticipation_lane.hpp>
#include <pulp/host/control_index_nodes.hpp>
#include <pulp/host/custom_node_diagnostics.hpp>
#include <pulp/host/custom_node_type.hpp>
#include <pulp/host/graph_types.hpp>
#include <pulp/host/graph_event_contract.hpp>
#include <pulp/host/plugin_slot.hpp>
#include <pulp/host/sample_region_authoring.hpp>
#include <pulp/host/sample_region_runtime.hpp>
#include <pulp/host/signal_graph_authoring.hpp>
#include <pulp/host/signal_graph_connection.hpp>
#include <pulp/host/signal_graph_execution_status.hpp>
#include <pulp/host/signal_graph_executor_routing.hpp>
#include <pulp/host/prepared_description.hpp>
#include <pulp/host/signal_graph_node.hpp>
#include <pulp/host/trigger_graph.hpp>
#include <pulp/host/spectral_graph.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/midi/mpe_buffer.hpp>
#include <pulp/midi/ump_buffer.hpp>
#include <pulp/runtime/budget_policy.hpp>
#include <pulp/runtime/slot.hpp>
#include <pulp/runtime/spsc_queue.hpp>
#include <pulp/runtime/triple_buffer.hpp>
#include <pulp/state/modulation_lane.hpp>
#include <string>
#include <string_view>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pulp::format {
class Processor;
class ProcessorNodeInstance;
} // namespace pulp::format

namespace pulp::host {

namespace detail {

// Selection generation is a process-local invalidation token. Saturating the
// increment prevents an ABA after UINT64_MAX while retaining a lock-free,
// control-side update for callers that flip routing policy before/after prepare.
inline void
advance_execution_selection_generation(std::atomic<std::uint64_t>& generation) noexcept {
    auto current = generation.load(std::memory_order_relaxed);
    while (current != std::numeric_limits<std::uint64_t>::max() &&
           !generation.compare_exchange_weak(current, current + 1, std::memory_order_relaxed,
                                             std::memory_order_relaxed)) {
    }
}

} // namespace detail

class GraphSerializer;
namespace detail {
struct ControlIndexInputState;
struct SignalGraphWorkerPoolTestAccess;
}
class SignalGraph;
class SpectralRuntimeBank;

namespace detail {
struct ExactParameterIngressOwner;
class OutputPortLatencyEqualiser;
// Mints an exact-parameter ingress ownership token. The type stays defined in
// the signal-graph translation unit so its identity is owned here, not by the
// timeline binding that claims nodes with it.
std::shared_ptr<ExactParameterIngressOwner> make_exact_parameter_ingress_owner();

// Returns the frozen host-facing parameter catalog for an authored in-process
// ProcessorNode, or nullopt when `id` is not one of this graph's ProcessorNodes.
// The helper is kept in the timeline delivery translation unit so the graph's
// private lifetime map remains the sole owner of ProcessorNode reachability.
std::optional<std::vector<HostParamInfo>> processor_node_parameters(const SignalGraph& graph,
                                                                    NodeId id);
} // namespace detail

class TimelineGraphPlaybackBinding;
class SampleRegionParameterBinding;

// ── Signal Graph ────────────────────────────────────────────────────────

class SignalGraph : public format::AudioWorkgroupClient {
  public:
    static constexpr std::size_t kHostEventIngressCapacity = 256;

    struct HostEventIngressCounters {
        std::uint64_t epoch = 0;
        std::uint64_t accepted = 0;
        std::uint64_t refused = 0;
        std::uint64_t overflow = 0;
    };
    // Source-side telemetry of one PluginSlot node's live parameter mailbox.
    // `published` counts batches inject_parameter_events() published;
    // `overflowed` counts those that kept only a prefix (the call returned
    // false); `overwritten` counts batches a later injection replaced before
    // any process() call read them. `dropped_events` sums every event lost
    // either way: the prefix an overflowing batch could not keep, and every
    // retained event of an overwritten batch. Counts run from the mailbox's
    // creation: an eager prepare() creates a fresh mailbox, a prepare_swap()
    // keeps the node's mailbox and its counts.
    struct ParameterMailboxCounters {
        std::uint64_t published = 0;
        std::uint64_t overflowed = 0;
        std::uint64_t dropped_events = 0;
        std::uint64_t overwritten = 0;
    };
    // The same counts for one MidiInput node's mailbox, read by
    // midi_mailbox_counters(). An event is one short message, SysEx message,
    // UMP packet or MPE expression event.
    struct MidiMailboxCounters {
        std::uint64_t published = 0;
        std::uint64_t overflowed = 0;
        std::uint64_t dropped_events = 0;
        std::uint64_t overwritten = 0;
    };
    class PreparedTopologyEdit;
    class ExecutionSnapshot;

    struct GraphLimits {
        std::size_t max_nodes = 4096;
        std::size_t max_connections = 16384;
        std::size_t max_ports = 32768;
        int max_block_size = 16384;
        // Deterministic generated-graph work-unit budget. This is not a
        // hardware CPU-cycle estimate; it is a stable shape/block-size score
        // for importers that need to reject expensive generated graphs before
        // prepare(). Zero disables the budget.
        std::size_t max_estimated_work_units = 0;
    };

    enum class GeneratedGraphValidationRejectReason : uint8_t {
        None,
        InvalidBlockSize,
        MaxBlockSizeExceeded,
        NodeLimitExceeded,
        ConnectionLimitExceeded,
        PortLimitExceeded,
        EstimatedWorkExceeded,
    };

    struct GeneratedGraphValidation {
        bool accepted = true;
        GeneratedGraphValidationRejectReason reason = GeneratedGraphValidationRejectReason::None;
        std::size_t actual = 0;
        std::size_t limit = 0;
    };

    struct PreparedStats {
        std::size_t node_count = 0;
        std::size_t ordered_node_count = 0;
        std::size_t connection_count = 0;
        std::size_t total_ports = 0;
        int max_block_size = 0;
        std::size_t node_audio_buffer_bytes = 0;
        std::size_t automation_buffer_bytes = 0;
        std::size_t delay_buffer_bytes = 0;
        std::size_t total_prepared_buffer_bytes = 0;
        std::size_t spectral_buffer_bytes = 0;
        std::uint64_t snapshot_generation = 0;
    };

    // Immutable, control-thread view of the latency analysis captured by a
    // prepared graph snapshot. Entries are emitted in snapshot order (the
    // deterministic processing order for nodes, and authored connection order
    // for edges). This is an introspection value only; it is not an audio
    // callback or realtime API.
    struct PreparedNodeLatency {
        NodeId node_id = 0;
        std::int64_t input_latency_samples = 0;
        std::int64_t output_latency_samples = 0;
        // The node's own compensated (artifact) latency: lookahead, filter or
        // framing delay. output_latency_samples == input + artifact.
        std::int64_t artifact_latency_samples = 0;
        // Declared intentional delay (an echo the author asked for). Reported
        // only: it is never compensated and never part of any total.
        std::int64_t intentional_delay_samples = 0;
        // Declared per-output-port artifact latency before equalisation. Empty
        // unless the node declares per-port latency; artifact_latency_samples
        // is then the maximum and every port leaves the node at that value.
        std::vector<std::int64_t> output_port_latency_samples;
    };

    struct PreparedConnectionDelay {
        Connection connection{};
        std::int64_t delay_samples = 0;
    };

    struct PreparedLatencySnapshot {
        std::int64_t total_latency_samples = 0;
        double sample_rate = 0.0;
        int max_block_size = 0;
        std::vector<PreparedNodeLatency> nodes;
        std::vector<PreparedConnectionDelay> connections;

        // Value lookups deliberately return nullopt for unknown identities;
        // zero is a valid latency and must not be used as a miss sentinel.
        std::optional<PreparedNodeLatency> node(NodeId id) const;
        std::optional<std::int64_t> connection_delay(const Connection& connection) const;
    };

    struct RuntimeBudgetReport {
        runtime::RuntimeBudgetDecision decision{};
        runtime::RuntimeBudgetFrameStats frame_stats{};
        std::uint64_t estimated_cost = 0;
        bool prepared = false;

        bool should_run_optional_work() const noexcept {
            return decision.should_run();
        }
    };

    struct PluginCatalogToken {
        std::uint64_t value = 0;
        explicit operator bool() const noexcept {
            return value != 0;
        }
        friend bool operator==(PluginCatalogToken a, PluginCatalogToken b) noexcept {
            return a.value == b.value;
        }
    };

    SignalGraph() = default;

    SpectralResult<SpectralAnalysisPorts> add_spectral_analysis(SpectralIdentity identity,
                                                                const std::string& name);
    SpectralResult<SpectralAssetMorphPorts>
    add_spectral_asset_morph_v1(std::span<const std::uint8_t> asset_a,
                                std::span<const std::uint8_t> asset_b, std::uint64_t source_samples,
                                const std::string& name);
    SpectralResult<SpectralAssetSourcePorts>
    add_spectral_asset_source_v1(std::span<const std::uint8_t> asset, std::uint64_t source_samples,
                                 const std::string& name);
    SpectralResult<SpectralStagePorts> add_spectral_stage(SpectralIdentity identity,
                                                          QualifiedSpectralStage stage,
                                                          const std::string& name);
    SpectralResult<SpectralSynthesisPorts> add_spectral_synthesis(SpectralIdentity identity,
                                                                  const std::string& name);
    GraphResult connect(SpectralOutputPort source, SpectralInputPort dest) {
        return connect(source.handle, dest.handle);
    }
    enum class SpectralTransitionState : std::uint8_t {
        Idle,
        Staged,
        Activated,
        Rejected,
        Finalized
    };
    SpectralTransitionState spectral_transition_state() const noexcept;
    SpectralError finalize_spectral_transition();
    /// Control thread only, after the host has stopped calling process().
    SpectralError stop_spectral_controller();
    SpectralError spectral_error() const noexcept {
        return spectral_error_.load(std::memory_order_relaxed);
    }

    // Add nodes — returns the node ID
    NodeId add_input_node(int channels, const std::string& name = "Input");
    NodeId add_output_node(int channels, const std::string& name = "Output");
    NodeId add_plugin_node(const PluginInfo& info);
    NodeId add_unresolved_plugin_node(const PluginInfo& info, int num_inputs, int num_outputs,
                                      const std::string& name);

    // Add a plugin node wrapping a caller-provided slot. Useful for tests
    // (mock latency, mock processing) and for hosts that build their own
    // PluginSlot implementations outside of PluginSlot::load().
    NodeId add_plugin_node(std::unique_ptr<PluginSlot> slot, int num_inputs, int num_outputs,
                           const std::string& name = "Plugin");
    /// Add an owned in-process Processor. Port counts and the default name come
    /// from its frozen descriptor: one input port per main-input channel, and
    /// output ports for the main output bus followed by each declared aux
    /// output bus (named "<bus>.<channel>"). The processor sees its buses under
    /// their declared names. Processor nodes are runtime-only:
    /// graph serialization and baking refuse them explicitly.
    NodeId add_processor_node(std::shared_ptr<format::ProcessorNodeInstance> processor,
                              const std::string& name = {});
    NodeId add_processor_node(std::unique_ptr<format::Processor> processor,
                              const std::string& name = {});
    bool is_processor_node(NodeId id) const;
    /// Returns the retained Processor instance for a runtime-owned node.
    /// Control-thread only; the returned shared handle keeps the instance alive.
    std::shared_ptr<format::ProcessorNodeInstance> processor_node_instance(NodeId id) const;

    /// Install a host-owned realtime input-bus provider on an in-process
    /// Processor node. The small POD handle is copied before prepare(); the
    /// provider itself must remain immutable and valid for every audio block
    /// until the node is removed. Returns false for unknown/non-Processor
    /// nodes or after a live snapshot has been prepared.
    bool set_processor_audio_input_provider(NodeId id,
                                            format::AudioInputBusProvider provider) noexcept;
    NodeId add_gain_node(const std::string& name = "Gain");
    NodeId add_trigger_producer(const TriggerProducerConfig& config);
    NodeId add_trigger_envelope(const TriggerEnvelopeConfig& config = {});
    NodeId add_trigger_modulation();
    NodeId add_trigger_lowpass(float coefficient = 0.5f);
    TriggerGraphResult connect_trigger(TriggerEdge edge);
    std::vector<TriggerEdge> trigger_edges() const;
    TriggerPreparation prepare_trigger_plan(double sample_rate, int max_frames);
    TriggerGraphResult
    try_install_prepared_trigger_plan(std::unique_ptr<PreparedTriggerPlan>& candidate);
    TriggerGraphResult try_reset_events() noexcept;
    TriggerGraphResult process_checked(audio::BufferView<float>& output,
                                       const audio::BufferView<const float>& input, int frames);
    /// Admit one external table-index block at control_index_position() and
    /// render it. Every refusal leaves output and clock unchanged and is counted
    /// by control_index_refusals(), as is an unchecked process() call. Only
    /// RenderFailed consumes the block (silenced); prepare/commit reset the clock.
    ControlProcessResult process_control_checked(
        audio::BufferView<float>& output, const audio::BufferView<const float>& input,
        const ControlIndexBlock& block, const format::ProcessContext* transport = nullptr) noexcept;
    ControlIndexPosition control_index_position() const noexcept;
    std::uint64_t control_index_refusals() const noexcept {
        return control_index_refusals_.load(std::memory_order_relaxed);
    }
    /// Start one absolute-sample host-event block for the active prepared
    /// trigger generation; publish before process_checked(), which consumes it
    /// once. A block over the prepared frame limit is refused (`OutOfRange`).
    HostEventResult begin_host_event_block(std::uint64_t epoch, std::uint64_t sample_start,
                                           std::size_t frames) noexcept;
    /// Publish one immutable MIDI/UMP record into the prepared graph-owned
    /// ingress. Publication is bounded and refuses stale, late, unbound, or
    /// duplicate producer identities without changing the queue.
    HostEventResult publish_host_event(const HostEventRecord& event) noexcept;
    /// Reset host ingress state to a fresh epoch. The epoch must be the active
    /// trigger generation's epoch and is checked before queue mutation.
    HostEventResult reset_host_event_ingress(std::uint64_t epoch) noexcept;
    HostEventResult host_event_counters(HostEventIngressCounters& counters) const noexcept;
    /// The bounded publication trace is a diagnostic view and expires at reset
    /// or replacement of the prepared trigger generation.
    std::span<const HostEventRecord> host_event_trace() const noexcept;
    TriggerGraphResult trigger_counters(TriggerCounters& counters) const noexcept;
    TriggerResourceReport trigger_resources() const;

    /// Opt in exactly one feed-forward Custom-node event edge. Both nodes must
    /// expose event callbacks; the prepared snapshot binds the callback-local
    /// writer/reader handles and refuses plugins, feedback, and fan-out.
    GraphEventBindingResult connect_graph_event(GraphAuthoredEventEdge edge);
    std::optional<GraphAuthoredEventEdge> graph_event_edge() const;
    // View expires at the next render/reset/publication boundary. Read while stopped.
    std::span<const TriggerRecord> trigger_trace() const noexcept;

    NodeId add_midi_input_node(const std::string& name = "MIDI In");
    NodeId add_midi_output_node(const std::string& name = "MIDI Out");
    // Registers or replaces a custom type. If existing nodes use the same
    // `(type_id, version)`, the live snapshot is invalidated so prepare()
    // can rebuild with the matching process callback. Shape mismatches keep
    // placeholder passthrough semantics instead of attaching the callback.
    bool register_custom_node_type(CustomNodeType type);
    bool register_custom_node_type(CustomNodeType type, SampleKernelDescriptor sample_kernel);
    bool register_custom_node_diagnostics(CustomNodeDiagnosticsDescriptor descriptor);
    // Try-lock reads fail Busy instead of waiting for prepare/release. A graph
    // generation change invalidates handles; obtain a fresh one after prepare.
    CustomNodeDiagnosticResult custom_node_diagnostic_handle(NodeId id) const;
    CustomNodeDiagnosticResult
    query_custom_node_diagnostics(CustomNodeDiagnosticHandle handle, std::uint64_t schema,
                                  std::span<std::byte> output,
                                  CustomNodeDiagnosticConsistency consistency =
                                      CustomNodeDiagnosticConsistency::LiveApproximate) const;
    template <typename Report>
        requires(!std::is_same_v<std::remove_cvref_t<Report>, std::span<std::byte>>)
    CustomNodeDiagnosticResult
    query_custom_node_diagnostics(CustomNodeDiagnosticHandle handle, std::uint64_t schema,
                                  Report& output,
                                  CustomNodeDiagnosticConsistency consistency =
                                      CustomNodeDiagnosticConsistency::LiveApproximate) const {
        static_assert(std::is_trivially_copyable_v<Report>);
        return query_custom_node_diagnostics(
            handle, schema, std::as_writable_bytes(std::span<Report>(&output, 1)), consistency);
    }

    // Returns a callback-free, value-owned snapshot sorted lexicographically by
    // (type_id, version). The snapshot remains valid across later registrations
    // and after this graph is destroyed.
    std::vector<CustomNodeTypeMetadata> custom_node_types() const;
    const CustomNodeType* custom_node_type(std::string_view type_id) const;
    const CustomNodeType* custom_node_type(std::string_view type_id, int version) const;
    const SampleKernelDescriptor* sample_kernel_type(std::string_view type_id, int version) const;
    SampleRegionProof prove_sample_region(SampleRegionId id) const;
    std::optional<SampleRegionDescriptor> sample_region(SampleRegionId id) const;
    std::vector<SampleRegionDescriptor> sample_regions() const;
    const SampleRegionParameterBinding* sample_region_parameter_binding() const noexcept {
        return sample_region_parameter_binding_;
    }
    NodeId add_custom_node(std::string_view type_id, const std::string& name = {});
    NodeId add_custom_node(std::string_view type_id, int version, const std::string& name = {});
    NodeId add_control_index_input_node(const std::string& name = {});
    NodeId add_unresolved_custom_node(std::string_view type_id, int version, int num_inputs,
                                      int num_outputs, const std::string& name);
    NodeId add_unresolved_custom_node(std::string_view type_id, int version, int num_inputs,
                                      int num_outputs, const std::string& name,
                                      const std::vector<CustomNodePortDescriptor>& input_ports,
                                      const std::vector<CustomNodePortDescriptor>& output_ports);

    // Opaque per-node state for stateful custom nodes.
    // custom_node_state() returns the live instance's save_state() when the node
    // is resolved + stateful, else the last-loaded blob (preserved for
    // unresolved nodes). Empty when `id` is not a custom node or has no state.
    // set_custom_node_state() stores the blob to apply to the instance on the
    // next prepare(); returns false when `id` is not a custom node. Both run on
    // the UI/main thread — never the audio thread.
    std::vector<uint8_t> custom_node_state(NodeId id) const;
    bool set_custom_node_state(NodeId id, const std::vector<uint8_t>& bytes);

    // Remove a node and all its connections
    bool remove_node(NodeId id);

    /// Save the graph's authoring allocators while a caller performs a bounded
    /// mutation sequence. Removing newly-created nodes does not rewind their
    /// allocator state, so a refused transaction can use this checkpoint to
    /// restore the exact next identities. The graph topology remains the
    /// caller's responsibility and must be rolled back before this checkpoint
    /// is released.
    class GraphMutationCheckpoint {
      public:
        explicit GraphMutationCheckpoint(SignalGraph& graph) noexcept;
        ~GraphMutationCheckpoint();
        GraphMutationCheckpoint(const GraphMutationCheckpoint&) = delete;
        GraphMutationCheckpoint& operator=(const GraphMutationCheckpoint&) = delete;
        GraphMutationCheckpoint(GraphMutationCheckpoint&& other) noexcept;
        GraphMutationCheckpoint& operator=(GraphMutationCheckpoint&& other) noexcept;

        void commit() noexcept;
        void rollback() noexcept;

      private:
        SignalGraph* graph_ = nullptr;
        NodeId next_id_ = 0;
        std::uint64_t next_connection_identity_ = 0;
        std::uint64_t authored_id_counter_ = 0;
        std::uint64_t authored_id_salt_[2] = {0, 0};
        bool authored_id_seeded_ = false;
        bool completed_ = false;
    };

    GraphMutationCheckpoint mutation_checkpoint() noexcept {
        return GraphMutationCheckpoint(*this);
    }

    /// Rename a node. Its authored ID, ports and connections are unchanged.
    /// Returns false for an unknown node, an empty name, or while a spectral
    /// controller refuses mutation.
    bool rename_node(NodeId id, const std::string& name);

    // Connect two nodes (port-to-port)
    bool connect(NodeId source, PortIndex source_port, NodeId dest, PortIndex dest_port);

    /// Connect named typed ports. The returned diagnostic is stable and suitable
    /// for CLI/MCP surfaces; the legacy index overload remains unchanged.
    GraphResult connect(const PortHandle& source, const PortHandle& dest);

    // Connect with an explicit one-block delay. Permitted to close a cycle
    // (the back-edge the user is intentionally introducing) and invisible to
    // topological sort. The destination reads the source's previous-block
    // output, giving the feedback loop a block-sized delay.
    bool connect_feedback(NodeId source, PortIndex source_port, NodeId dest, PortIndex dest_port);

    // MIDI connection: routes events from source's MIDI output into dest's
    // MIDI input. Ports are ignored (MIDI is node-scoped, not port-scoped).
    // Participates in cycle detection and topological sort the same way as
    // audio connections.
    bool connect_midi(NodeId source, NodeId dest);

    // Sidechain connection: routes a source's audio output port into the
    // destination plugin's sidechain bus port. The destination
    // port is `dest_sidechain_port` — the caller supplies the absolute
    // port index on the destination node (the host knows how many main
    // input ports a plugin exposes via PluginInfo::num_inputs; sidechain
    // ports follow main inputs). The flag does NOT change topological
    // ordering — sidechain participates in cycle detection and PDC the
    // same as a normal audio edge — but it is tagged so UIs, serializers,
    // and per-format adapters can recognize the role.
    //
    // Tagging is metadata: the actual routing still uses (source, source
    // port) → (dest, dest sidechain port). Calling this is equivalent to
    // connect() with an extra flag, plus a guard that the destination is
    // a Plugin node (sidechain only makes sense on plugins).
    bool connect_sidechain(NodeId source, PortIndex source_port, NodeId dest,
                           PortIndex dest_sidechain_port);

    // Automation connection: the audio samples on `src`'s output port drive
    // `dest`'s parameter `dest_param_id`. Two control points per block (first
    // + last sample) are delivered to the plugin via
    // PluginSlot::process()'s ParameterEventQueue so plugins can interpolate
    // sample-accurately.
    //
    // Source values are clamped to [0,1] then mapped linearly to
    // [range_lo, range_hi] in the plugin's plain parameter domain.
    //
    // smoothing_ms applies a per-source linear slew before mix/clamp.
    // MixMode::Replace is the default; a second Replace edge targeting the
    // same (dest, param) is rejected. MixMode::Add sums multiple edges,
    // then clamps to the param's range.
    bool connect_automation(NodeId src, PortIndex src_audio_port, NodeId dest,
                            uint32_t dest_param_id, float range_lo, float range_hi,
                            float smoothing_ms = 0.0f, AutomationMix mix = AutomationMix::Replace);

    // Audio-rate modulation connection: source audio samples drive every
    // sample of an AudioRate destination parameter. This edge is distinct
    // from sparse automation above; it is accepted only when the edge can be
    // represented as a valid GraphNode-scoped state::ModulationLane targeting
    // a continuous AudioRate destination parameter.
    bool connect_audio_rate_modulation(NodeId src, PortIndex src_audio_port, NodeId dest,
                                       uint32_t dest_param_id, float range_lo, float range_hi,
                                       float smoothing_ms = 0.0f,
                                       AutomationMix mix = AutomationMix::Replace);

    /// Project a named Control output into an AudioRate Processor parameter.
    /// The Control edge keeps its semantic kind while using the existing dense
    /// float-buffer modulation lane.
    bool connect_control_modulation(const PortHandle& source, NodeId dest, uint32_t dest_param_id,
                                    float range_lo, float range_hi, float smoothing_ms = 0.0f,
                                    AutomationMix mix = AutomationMix::Replace);

    /// Remove one automation or audio-rate modulation edge by its typed target.
    /// The route kind is part of the identity so sparse and dense edges cannot
    /// be confused by a control operation.
    bool disconnect_modulation(NodeId src, PortIndex src_audio_port, NodeId dest,
                               uint32_t dest_param_id, bool audio_rate);

    // Project an accepted graph audio-rate modulation edge into the typed
    // modulation-lane contract used by instruments, adapters, and generated
    // graphs. Returns false for non-modulation edges or unresolved metadata.
    bool audio_rate_modulation_lane(const Connection& connection,
                                    state::ModulationLane& lane) const;

    // Inject a MIDI buffer into a MidiInput source node. Call before process();
    // the latest published events become that node's MIDI output exactly once.
    // Audio-callback-safe after prepare(): the mailbox is fixed-capacity and the
    // call never allocates or locks. Exactly one thread may inject into a given
    // MidiInput node; it may be the audio thread immediately before process(), or
    // a control-side producer, but never concurrent writers. A false return means
    // the live node is unavailable or the bounded mailbox retained only a prefix;
    // that retained prefix is still published. A preserved MidiInput NodeId keeps
    // its unconsumed publication across a gap-free prepare_swap(). A batch that
    // a later call replaces before process() reads it is lost and counted in
    // midi_mailbox_counters(), not reported by the return value.
    bool inject_midi(NodeId midi_input_node, const midi::MidiBuffer& events) noexcept;

    // Inject a block-local MIDI stream together with its prepared MPE
    // expression sidecar. The two payloads share one mailbox sequence and are
    // consumed exactly once, so a bounded sidecar refusal cannot publish a
    // newer expression stream against an older MIDI block.
    bool inject_midi(NodeId midi_input_node, const midi::MidiBuffer& events,
                     const midi::MpeBuffer& mpe) noexcept;

    // Inject sample-accurate parameter events into a PluginSlot node before
    // process(); the latest batch is consumed once on that node's next block.
    // Offsets are block-relative; events follow graph automation, so injection
    // wins an equal-offset tie while automation keeps capacity priority.
    // Returns false for an unprepared/unresolved/non-PluginSlot node (a
    // Processor node takes events only via connect_automation or an exact
    // stream) or when `events` reports source-side overflow, in which case
    // the retained prefix is still published.
    bool inject_parameter_events(NodeId plugin_node, const state::ParameterEventQueue& events);

    // Read a PluginSlot node's live parameter-mailbox counters. Returns false,
    // leaving `out` untouched, when the graph is unprepared or the node has no
    // live parameter mailbox. Lock-free relaxed reads; safe from any thread.
    bool parameter_mailbox_counters(NodeId plugin_node,
                                    ParameterMailboxCounters& out) const noexcept;
    // Read a MidiInput node's mailbox counters, with the same contract.
    bool midi_mailbox_counters(NodeId midi_input_node, MidiMailboxCounters& out) const noexcept;

    // Drain queued nonempty MIDI blocks from a MidiOutput sink node in process
    // order. Appends to `out`; returns false if bounded egress overflowed, a
    // queued block was already incomplete, or `out` lacks capacity/UMP sidecar
    // storage. A destination-copy failure retains the undelivered suffix;
    // provide more storage and call again to resume without replaying the
    // delivered prefix.
    bool extract_midi(NodeId midi_output_node, midi::MidiBuffer& out) const;

    // Disconnect
    bool disconnect(NodeId source, PortIndex source_port, NodeId dest, PortIndex dest_port);

    // Query
    const GraphNode* node(NodeId id) const;
    const std::vector<GraphNode>& nodes() const {
        return nodes_;
    }
    const std::vector<Connection>& connections() const {
        return connections_;
    }

    // Capture and validate control-side authoring lineage.  These operations
    // take the same mutation lock as graph edits, so a receipt is never a
    // mixed read of graph identity and generation.  A receipt is observational
    // only; PreparedTopologyEdit remains the publication boundary and performs
    // its own stale-base check at commit().
    GraphAuthoringReceipt authoring_receipt() const;
    GraphAuthoringReceiptStatus validate_authoring_receipt(GraphAuthoringReceipt receipt) const;

    // Check if connecting would create a cycle
    bool would_create_cycle(NodeId source, NodeId dest) const;

    // Compute processing order (topological sort)
    std::vector<NodeId> processing_order() const;

    // Lifecycle
    bool prepare(double sample_rate, int max_block_size);
    // Exact Custom node whose create/load_state callback most recently caused
    // prepare() to fail, or 0 when the last prepare had no such failure.
    // Control-thread diagnostic; useful for signed-artifact rejection messages.
    NodeId last_prepare_custom_failure_node() const;

    // Begin an isolated topology transaction. The returned edit owns a private authoring graph and
    // custom-type registry; its mutations never invalidate this graph's live snapshot. prepare()
    // compiles that candidate off-side and commit() installs the authoring graph and compiled
    // snapshot together. Destroying an uncommitted edit is a complete rollback.
    std::unique_ptr<PreparedTopologyEdit> begin_prepared_topology_edit();

    // Live swap transaction outcomes.
    enum class SwapResult {
        Swapped,           // the new topology was published with no silent block.
        Staged,            // a replacement instance is staged for prepare_swap().
        NeedsEagerPrepare, // not reinit-free (or a latency change) — caller must
                           // call prepare() under the usual no-process/no-pump
                           // contract. Ordinary failures invalidate the live
                           // snapshot; the MidiOutput pending-egress refusal keeps
                           // it live for extraction until that eager prepare.
        NotInSwapEdit,     // prepare_swap called without a matching begin_swap_edit.
    };
    // Begin a transactional topology edit that MAY publish with no silence. Between
    // begin_swap_edit() and prepare_swap()/abort_swap_edit(), the CALLING thread's graph mutations
    // (connect/disconnect/gain/add/remove) do NOT invalidate the live snapshot; it keeps playing
    // the old compiled graph until prepare_swap atomically publishes the new one. A mutation from
    // any OTHER thread, or a lifecycle/limits/registry mutation from any thread, cancels the
    // no-silence attempt (the live snapshot is invalidated as usual). Single-owner: nesting is
    // refused. Caller must pair with prepare_swap or abort_swap_edit.
    void begin_swap_edit();
    // Publish the staged topology with no silent block if it is reinit-free (same
    // instances, no re-init, unchanged latency, no per-snapshot state to glitch);
    // otherwise return NeedsEagerPrepare so the caller eager-prepares. Ordinary
    // refusals invalidate the live snapshot. The MidiOutput pending-egress refusal
    // deliberately leaves it live so the caller can drain extract_midi() first.
    SwapResult prepare_swap(double sample_rate, int max_block_size);
    // Abandon the no-silence attempt: invalidate the live snapshot (the staged
    // edits remain in the graph and take effect on the next prepare()).
    void abort_swap_edit();
    void release();

    // Hosted-plugin restart requests and process mode (docs/guides/hosting.md).
    bool plugin_restart_pending() const; // control thread
    bool apply_plugin_restarts();        // re-prepare when pending; prepare() contract
    void set_hosted_plugin_process_mode(format::ProcessMode mode); // at next prepare()
    format::ProcessMode hosted_plugin_process_mode() const;

    bool set_node_live_swap_policy(NodeId id, NodeLiveSwapPolicy policy);
    bool set_node_hosted_editor_open(NodeId id, bool open);
    PluginCatalogToken register_scanned_plugin(const PluginInfo& info);
    void clear_scanned_plugin_catalog();
    // Stage a live instance replacement for a node, resolved through the scanned catalog
    // (never an arbitrary path). To capture the outgoing instance's state without a silent
    // block, this reads the OLD, still-live plugin's save_state() and get_parameter() on the
    // control thread while the audio thread may be inside its process(). CONTRACT: a hosted
    // plugin that opts into live swap must make save_state()/get_parameter() safe to call
    // concurrently with process() (they are read-only snapshots for most plugins). Parameter
    // capture goes through the cached contract + atomic get_parameter; full-state capture is
    // best-effort: a plugin whose getState is strictly main-thread-only may capture a torn
    // state, so keep it concurrency-tolerant or rely on parameter re-sync alone.
    SwapResult stage_plugin_replacement(NodeId id, PluginCatalogToken token);
    // (node, terminal, replacement): publish an unprepared proxy with the same descriptor and SHA
    // over a TERMINAL isolated one. Refusal: NeedsEagerPrepare + diagnostics, live snapshot kept.
    SwapResult publish_isolated_recovery(NodeId, const PluginSlot&, std::unique_ptr<PluginSlot>);
    LiveSwapDiagnostics last_swap_diagnostics() const;

    using PluginLoaderForTest = std::function<std::unique_ptr<PluginSlot>(const PluginInfo&)>;
    void set_live_swap_plugin_loader_for_test(PluginLoaderForTest loader);

    // Test seam for the non-zero MIDI-ingress publication sequence. The value
    // becomes the predecessor consumed by the next inject_midi() call.
    bool seed_midi_input_sequence_for_test(NodeId midi_input_node,
                                           std::uint64_t predecessor) noexcept;
    std::uint64_t midi_input_sequence_for_test(NodeId midi_input_node) const noexcept;

    // Prepare-time topology bounds. Hosts that accept generated or user-built
    // graphs can lower these before prepare() so oversized graphs fail before
    // snapshot allocation or plugin prepare.
    void set_limits(GraphLimits limits);
    GraphLimits limits() const {
        return limits_;
    }
    std::size_t estimate_generated_graph_work_units(int max_block_size) const;
    GeneratedGraphValidation validate_generated_graph(int max_block_size) const;
    PreparedStats prepared_stats() const;
    std::uint64_t sample_region_binding_generation() const noexcept;
    std::vector<SampleRegionRuntimeReceipt> sample_region_runtime_receipts() const;

    // Per-node CPU-load telemetry, accumulated by process() and read from the
    // control/UI thread. process() wraps each node's work in an
    // AudioProcessLoadMeasurer begin()/end() (relaxed-atomic, RT-safe); these
    // measurers persist across re-prepare() so a node's load history survives
    // topology recompiles. Returns one entry per currently-present node that
    // has been prepared (removed nodes' lingering measurers are filtered out),
    // each a latest-value snapshot (may mix adjacent callbacks). Safe to poll
    // while the audio thread runs.
    // Nodes are timed only once read (two clock reads per node per block): the
    // first call turns monitoring on, returning current (zero or stale) values.
    struct NodeLoadReport {
        NodeId node_id = 0;
        audio::AudioProcessLoadSnapshot load;
    };
    enum class EdgeProbeStatus : std::uint8_t {
        Attached,
        Detached,
        Unprepared,
        UnknownPort,
        MissingEdge,
        UnsupportedKind,
        UnsupportedExecution,
        Busy
    };
    struct EdgeProbeIdentity {
        GraphAuthoringReceipt authoring;
        std::uint64_t connection = 0;
        NodeId source = 0;
        NodeId destination = 0;
        PortIndex source_port = 0;
        PortIndex destination_port = 0;
        std::uint32_t parameter_id = 0;
    };
    // Ordinary/sidechain audio: source before PDC/mixing; feedback: retained input before
    // current capture, stamped at receiving block. Attach/detach may race process(): a displaced
    // probe is parked (8 per kind; then attach is Busy and detach stops it in place) until no
    // process() pin or snapshot handle remains, else until reprepare/topology publication.
    // Fresh 256-record ring at sample 0; transport reset/mode change detaches. Serial only.
    EdgeProbeStatus attach_audio_edge_probe(const PortHandle& source,
                                            const PortHandle& destination);
    void detach_audio_edge_probe();
    std::size_t parked_edge_probe_count() const; // displaced, not yet reclaimed
    // One control-thread consumer may read concurrently with process(). These
    // methods serialize with other control-thread lifecycle operations.
    bool read_audio_edge_probe(graph::GraphRuntimeProbeSample& sample);
    std::uint64_t audio_edge_probe_dropped() const;
    EdgeProbeStatus audio_edge_probe_status() const;
    EdgeProbeIdentity audio_edge_probe_identity() const;
    // Control probes observe one prepared sparse or dense automation edge after
    // per-edge PDC (dense only), source mapping and slew, before mixing and bounds
    // clamping. The destination is identified by NodeId + public parameter id
    // because automation edges do not have a destination audio port.
    EdgeProbeStatus attach_control_edge_probe(const PortHandle& source, NodeId destination,
                                              std::uint32_t parameter_id);
    void detach_control_edge_probe();
    bool read_control_edge_probe(graph::GraphRuntimeProbeSample& sample);
    std::uint64_t control_edge_probe_dropped() const;
    EdgeProbeStatus control_edge_probe_status() const;
    EdgeProbeIdentity control_edge_probe_identity() const;
    // Event probes observe one bounded MIDI edge after source publication and
    // before destination consumption. Only the count and first event metadata
    // are copied into the fixed-size probe record.
    EdgeProbeStatus attach_event_edge_probe(const PortHandle& source,
                                            const PortHandle& destination);
    void detach_event_edge_probe();
    bool read_event_edge_probe(graph::GraphRuntimeProbeSample& sample);
    std::uint64_t event_edge_probe_dropped() const;
    EdgeProbeStatus event_edge_probe_status() const;
    EdgeProbeIdentity event_edge_probe_identity() const;
    std::vector<NodeLoadReport> node_loads() const;
    // true times nodes before any read; false stops until the next node_loads().
    void set_node_load_monitoring(bool enabled) noexcept;
    bool node_load_monitoring() const noexcept;

    // Whole-graph process-load snapshot (load == callback-budget fullness; 1.0 == a
    // full buffer). callback_count == 0 means no measurement yet. Safe to poll while
    // the audio thread runs. Feeds the live-swap admission gate.
    audio::AudioProcessLoadSnapshot graph_load() const;

    // Per-node live-DSP telemetry (fixed-slot p50/p95/p99 + jitter + over-budget
    // attribution; see audio/live_dsp_telemetry.hpp). Disabled by default; the
    // audio path is a single predicted-not-taken branch when off. The store lives
    // per-CompiledGraph so it rides the RCU snapshot lifetime — telemetry resets on
    // a topology recompile (a new topology is a new timing baseline). Per-node
    // timing is recorded on the legacy reference-walk path (the default when routed
    // dispatch is off); routed-executor blocks still contribute graph-level timing.
    // Control/UI thread only; serialized with snapshot publication.
    void set_live_dsp_telemetry_enabled(bool enabled);
    bool live_dsp_telemetry_enabled() const;
    // Drain the live snapshot's ring and return a copy of the latest summary.
    // Non-real-time; single poller (control/UI thread). Pins the live snapshot for
    // the duration of the drain. Returns an empty (available == false) snapshot when
    // no graph is prepared.
    audio::LiveDspTelemetrySnapshot poll_live_dsp_telemetry();

    // Test-only: run compile_() once and DISCARD the result, WITHOUT prepare()'s
    // null-first prologue. Exists so a TSan/ASan test can run compile_() on one
    // thread while process() runs the live snapshot on another — proving compile_()
    // never mutates state the audio thread reads (the 2.2a no-silence-swap
    // contract; planning/2026-07-02-signalgraph-prepared-swap-design.md). Publishes
    // nothing, so it has no audible effect and no production caller; it only
    // exercises the compilation path for the race test. Control-thread only.
    void compile_snapshot_for_test(double sample_rate, int max_block_size);

    // ── Canonical-executor migration ─────────────────────────────────────
    // Hooks the SignalGraph→GraphRuntimeExecutor translation needs without
    // exposing the private CompiledGraph. The translation lives in
    // signal_graph_executor_routing.{hpp,cpp}; these are control-thread only.

    // True once prepare() has published a live compiled snapshot.
    bool is_prepared() const noexcept {
        return spectral_mode_.load(std::memory_order_acquire) || live_slot_.has_value();
    }
    // Max block size the live snapshot was prepared for (0 if not prepared).
    int prepared_max_block_size() const noexcept;
    // The live compiled snapshot's per-node gain atomic (Gain nodes only), or
    // nullptr. The pointer stays valid only while the snapshot returned by
    // live_snapshot_handle() is retained AND no re-prepare has occurred; a
    // routing built from it must be rebuilt after the graph recompiles.
    std::atomic<float>* live_gain_atomic(NodeId id) const noexcept;
    // The live compiled snapshot's PluginSlot for a Plugin node, or nullptr. Same lifetime contract
    // as live_gain_atomic. published_plugin_slot() reads it under the lock and shares ownership.
    PluginSlot* live_plugin_slot(NodeId id) const noexcept;
    std::shared_ptr<PluginSlot> published_plugin_slot(NodeId id) const;
    // The live compiled snapshot's resolved process callback for a Custom node,
    // or nullptr when the node is unresolved (unregistered type / shape
    // mismatch). The pointee is the snapshot's own callback (which keeps any
    // stateful instance alive); same lifetime contract as live_plugin_slot.
    const CustomNodeProcessFn* live_custom_processor(NodeId id) const noexcept;
    // The live compiled snapshot's transport-aware custom callback for a Custom
    // node, or nullptr when the node's type registered none. Same lifetime
    // contract as live_custom_processor; non-null iff that node's
    // GraphNode::transport_sensitive was resolved true.
    const CustomNodeTransportProcessFn* live_custom_transport_processor(NodeId id) const noexcept;
    // The live compiled snapshot's event-aware custom callback for a Custom
    // node, or nullptr when the node's type registered none. Same lifetime
    // contract as live_custom_processor.
    const CustomNodeEventProcessFn* live_custom_event_processor(NodeId id) const noexcept;
    // Prepare-stable intrinsic latency cached in the live compiled snapshot.
    // Returns zero for an unresolved/zero-latency/non-Custom node, or without a
    // snapshot.
    int live_custom_latency_samples(NodeId id) const noexcept;
    // The live compiled snapshot's bound param-aware custom callback for a Custom
    // node whose type declared baked_params + process_instance_baked_param, or
    // nullptr otherwise. The pointee captured the stateful instance shared_ptr by
    // value (keepalive), so a bake() that copies it stays self-contained. Same
    // lifetime contract as live_custom_processor. Used only by the bake-layer
    // parameter-injection path — never by live-graph processing.
    const CustomNodeParamProcessFn* live_custom_param_processor(NodeId id) const noexcept;
    // Opaque keepalive for the live compiled snapshot so a translated routing
    // can pin the lifetime of the gain atomics + plugin slots it references.
    // Takes the graph mutation lock to copy the snapshot pointer, so it blocks
    // for the length of a concurrent prepare()/compile. Control thread only:
    // never call it from the audio thread, nor while holding that lock.
    std::shared_ptr<const void> live_snapshot_handle() const noexcept;

    /// Control-thread view of the actual routed paths embedded in the live
    /// compiled snapshot. Unlike topology eligibility, this reports whether
    /// snapshot construction and its fixed scratch pools both succeeded for the
    /// requested block size.
    using RoutedExecutionStatus = SignalGraphExecutionStatus;
    RoutedExecutionStatus routed_execution_status(int block_size) const noexcept;
    /// Number of blocks made silent because routed processing failed, including
    /// a hosted node rejection, or because a routed-only lease had no usable
    /// compiled path. Setup-only routing fallback is tracked separately by
    /// routed_walk_fallbacks().
    std::uint64_t routed_only_execution_failures() const noexcept {
        return routed_only_execution_failures_.load(std::memory_order_relaxed);
    }

    /// Require compiled routed execution while at least one owner holds a lease.
    /// If no prepared routed path can process a block, process() clears output
    /// instead of entering the legacy reference walk. Control-thread only.
    void acquire_routed_only_execution() noexcept {
        routed_only_execution_owners_.fetch_add(1, std::memory_order_relaxed);
    }
    void release_routed_only_execution() noexcept {
        auto owners = routed_only_execution_owners_.load(std::memory_order_relaxed);
        while (owners != 0 && !routed_only_execution_owners_.compare_exchange_weak(
                                  owners, owners - 1, std::memory_order_relaxed)) {
        }
        assert(owners != 0 && "unbalanced routed-only execution lease");
    }

    // Controls whether the audio callback drives the canonical
    // GraphRuntimeExecutor when the live snapshot is executor-eligible. Default
    // ON: the routed executor is the primary inter-node backend. Set it OFF to
    // force the legacy walk — the parity tests do this to keep the walk as an
    // independent reference oracle. Ineligible graphs always fall back to the
    // legacy walk regardless of this flag. The flag is a control-thread toggle read
    // relaxed on the audio thread. The two paths produce bit-identical output
    // per block for eligible zero-PDC graphs, so toggling mid-stream is RT-safe
    // and seamless there. A prepared snapshot with active feed-forward PDC pins
    // its execution domain until the next prepare: the legacy, serial, and
    // parallel paths own independent delay history, so switching between them
    // mid-stream would select a stale ring. For graphs with FEEDBACK, the legacy walk
    // and the executor keep INDEPENDENT one-block-delay state (the legacy
    // ConnectionDelay::feedback_prev vs the executor's per-edge prev slot), so a
    // mid-stream switch resets feedback history to whatever the destination path
    // last wrote — a one-block transient, not a crash or a permanent divergence.
    // Pick a path before starting a feedback graph and keep it for the stream.
    // Unsupported changes with an isolated slot are refused and logged off RT.
    void set_canonical_executor_routing_enabled(bool enabled) noexcept;
    // Returns the requested opt-in flag, not a promise that the current block
    // is taking the executor path. Actual dispatch also requires an eligible
    // prepared snapshot and a scratch pool sized for the block.
    bool canonical_executor_routing_enabled() const noexcept {
        return canonical_executor_routing_enabled_.load(std::memory_order_relaxed);
    }

    // Enable before prepare() to build the levelized path. If unavailable,
    // process() falls back to the selected serial route or reference walk.
    void set_parallel_routing_enabled(bool enabled) noexcept;
    bool parallel_routing_enabled() const noexcept {
        return parallel_routing_enabled_.load(std::memory_order_relaxed);
    }
    // Control thread, before the pool starts. Zero selects the host default.
    // Counts 1–16 include the render caller. One runs every level inline.
    // Once started, a conflicting request is refused for this graph's lifetime.
    bool set_parallel_routing_worker_count(std::uint32_t count) noexcept;
    std::uint32_t parallel_routing_worker_count() const noexcept;
    // Publish the native device or AU render workgroup to the persistent
    // parallel executor. Safe before prepare and on render-context changes.
    void set_audio_workgroup(void* workgroup) noexcept override {
        worker_pool_.set_audio_workgroup(workgroup);
    }
    void set_audio_workgroup_from_render_context(void* workgroup) noexcept override {
        worker_pool_.set_audio_workgroup_from_render_context(workgroup);
    }
    bool prepare_audio_workgroup_for_render() noexcept override {
        return worker_pool_.prepare_audio_workgroup_for_render();
    }
    void wait_for_audio_workgroup_update() noexcept override {
        worker_pool_.wait_for_audio_workgroup_update();
    }
    void* configured_audio_workgroup() const noexcept {
        return worker_pool_.configured_audio_workgroup();
    }
    // Break-even threshold for the parallel executor. A level runs across the
    // worker pool only when its static work-weight x frame count reaches this
    // many channel-samples; lower-cost levels stay serial to avoid fork/join
    // overhead. Default 0 preserves the original "parallelize every eligible
    // level" behavior. This is an RT-safe atomic setting and can be changed
    // before or after prepare().
    void set_parallel_min_work_units(std::uint64_t channel_samples) noexcept {
        executor_.set_parallel_min_work_units(channel_samples);
    }
    std::uint64_t parallel_min_work_units() const noexcept {
        return executor_.parallel_min_work_units();
    }
    // Diagnostic executor counters for verifying whether routed processing
    // actually took the parallel/serial executor paths. This is telemetry, not a
    // synchronization primitive; values may mix adjacent audio blocks.
    format::GraphRuntimeExecutorStats routing_executor_stats() const noexcept {
        return executor_.stats();
    }

    // Count of blocks where a routed path was ELIGIBLE (canonical/parallel routing
    // enabled, a valid routed snapshot, and the pool fit the block) yet routed
    // dispatch returned failure, so process() silently fell back to the legacy
    // walk. The walk is BOTH the reference oracle and the fallback, so this
    // degradation is invisible to the routed-vs-walk parity test — this counter is
    // the only signal that an eligible graph stopped routing. Stays 0 in healthy
    // operation; a non-zero value means the routed path is failing for graphs it
    // should handle. Relaxed-atomic, written only by the audio thread.
    std::uint64_t routed_walk_fallbacks() const noexcept {
        return routed_walk_fallbacks_.load(std::memory_order_relaxed);
    }

    // Opt into ANTICIPATIVE RENDERING for eligible graphs (default OFF). When
    // enabled + the canonical-executor routing is eligible + the graph has an
    // anticipation-eligible latent interior (no live input / feedback / sidechain
    // dependency — see analyze_anticipation_eligibility), compile_ carves that
    // interior into an AnticipationLane that is pre-rendered AHEAD of the deadline
    // off the audio thread; process() then consumes the pre-rendered boundary
    // signals and runs the rest of the graph with the interior masked, absorbing
    // the interior's CPU cost off the critical block. Requires the canonical
    // executor path (set_canonical_executor_routing_enabled). Enable BEFORE prepare().
    //
    // Output is bit-identical to the canonical (interior-live) render WHEN the host
    // pumps enough and uses a fixed block size equal to the prepared max block. Two
    // intrinsic exceptions: (1) a block whose size differs from the prepared max, or
    // a ring underrun, silences the interior for that block (it is never re-rendered
    // live — see the producer-ownership note below); (2) a parameter/gain change on
    // an interior node takes effect at render-ahead time, i.e. up to a lead's-worth
    // of blocks earlier than in a live render.
    //
    // The interior's plugin state is advanced ONLY by the anticipation producer
    // (pump_anticipation), never by process() — so the interior is always masked
    // on the live path; an underrun yields silence for that block, never a live
    // re-render (which would double-advance the producer-owned state).
    //
    // SAFETY NOTE: a host-clock-sensitive node (one whose output depends on the
    // transport playhead) is NOT detectable from topology alone, so it opts in
    // via PluginSlot::wants_transport() / a transport-aware custom callback. That
    // capability is resolved once at compile into GraphNode::transport_sensitive
    // and SEEDS AnticipationExclusion::TransportSensitive in
    // analyze_anticipation_eligibility, which excludes the node AND its whole
    // downstream cone from the ahead-rendered interior. A transport-sensitive
    // node therefore always runs live/exterior, never ahead — so the live
    // transport can stay populated on every block (the masked interior nodes are
    // transport-insensitive by construction and ignore it). This per-node
    // exclusion replaces the former blanket transport suppression under
    // anticipation; transport_suppressed_for_anticipation() now counts the
    // transport-sensitive nodes that anticipation forced exterior.
    void set_anticipation_enabled(bool enabled) noexcept;
    bool anticipation_enabled() const noexcept {
        return anticipation_enabled_.load(std::memory_order_relaxed);
    }
    // Producer pump (OFF the audio thread): render the live graph's anticipation
    // interior ahead into its ring, up to `max_blocks` blocks. The host calls this
    // from a single background/idle thread (it is the lane's sole producer; a
    // concurrent/reentrant call is a guarded no-op). A no-op when anticipation is
    // disabled or the live graph has no eligible interior. Returns the number of
    // blocks rendered ahead this call.
    //
    // CONTRACT: the host MUST stop calling pump_anticipation and JOIN its producer
    // thread before any prepare()/graph mutation. The pump renders the interior's
    // plugin instances, which prepare() reinitializes and re-binds; running them
    // concurrently is a data race (the snapshot reader-pin protects object lifetime,
    // not plugin-state exclusivity). Same discipline as "no process() during
    // prepare()". Re-prepare also resets the lead buffer — expect a brief transient.
    int pump_anticipation(int max_blocks = 8);

    RuntimeBudgetReport evaluate_optional_runtime_budget(
        runtime::RuntimeBudgetFrame& frame,
        runtime::RuntimeWorkLane lane = runtime::RuntimeWorkLane::Background,
        bool required = false) const noexcept;

    // Process one block of audio through the graph
    void process(audio::BufferView<float>& output, const audio::BufferView<const float>& input,
                 int num_samples);

    // Process one block with host transport/timeline context. Additive overload
    // of the no-transport process() above: the supplied transport is delivered to
    // the nodes that consume it (e.g. ProcessorNode, via the routed ProcessBlock's
    // transport pointer), so a Processor sees the host playhead, mode, and
    // render-speed hint for the block. Nodes that do not consume transport are
    // bit-identical to the no-transport overload. Under active anticipation the
    // transport stays live: transport-sensitive nodes are excluded from the
    // ahead-rendered interior (AnticipationExclusion::TransportSensitive) and run
    // exterior, so every interior node that IS ahead-rendered is
    // transport-insensitive by construction and ignores the populated transport
    // (see set_anticipation_enabled / transport_suppressed_for_anticipation).
    void process(audio::BufferView<float>& output, const audio::BufferView<const float>& input,
                 int num_samples, const format::ProcessContext& transport);

    // Count of transport-sensitive nodes that anticipation forced to run
    // exterior (excluded from the ahead-rendered interior so they observe the
    // live host transport). Resolved at compile when anticipation is active; the
    // former "transport suppressed per block" meaning is retired — the per-node
    // exclusion (AnticipationExclusion::TransportSensitive) replaced the blanket
    // suppression. Stays 0 unless a transport-sensitive node coexists with active
    // anticipation. Relaxed-atomic; written by compile_() on the control thread.
    std::uint64_t transport_suppressed_for_anticipation() const noexcept {
        return transport_suppressed_for_anticipation_.load(std::memory_order_relaxed);
    }

    // Clear all nodes and connections
    void clear();

    // Gain for a Gain node (linear, not dB). Defaults to 1.0. The setter is
    // a UI/control-thread API; when prepared, it also updates the live
    // snapshot's atomic gain so process() observes the change without
    // re-prepare. The getter reads UI-owned graph state and is UI-thread-only.
    bool set_node_gain(NodeId id, float linear_gain);
    float node_gain(NodeId id) const;

    // Latency in samples from any AudioInput to the graph's AudioOutput, as
    // computed by prepare(). Reflects plugin-reported latencies plus any
    // delay inserted by PDC. Returns 0 when not prepared.
    int latency_samples() const {
        return (int)total_latency_samples_.load(std::memory_order_relaxed);
    }

    // Latency arriving at a specific node's input (samples). Returns 0 when
    // the node is unknown or the graph is not prepared.
    int node_latency_samples(NodeId id) const;

    // Copy the deterministic latency/PDC analysis from the currently prepared
    // snapshot. Returns nullopt when topology has been mutated or prepare()
    // has not yet published a snapshot. Control-thread only: copying the
    // vectors is intentionally outside the audio callback surface.
    std::optional<PreparedLatencySnapshot> prepared_latency_snapshot() const;

    // Set a single parameter value on a Plugin node at the graph level. The
    // call is forwarded to PluginSlot::set_parameter(). Returns false if the
    // node is not a Plugin node or has no loaded slot. For block-rate routing
    // from graph audio into parameters, use connect_automation() or
    // connect_audio_rate_modulation().
    bool set_node_parameter(NodeId id, uint32_t param_id, float value);

    // Read a parameter's current value from a Plugin node (returns 0.0f if
    // the node is not a Plugin or has no slot).
    float get_node_parameter(NodeId id, uint32_t param_id) const;

    // Control-thread diagnostic for transactional registry-GC tests and hosts
    // that generate short-lived custom types.
    std::size_t custom_node_type_count() const;

  private:
    friend struct detail::TriggerController;
    // The standalone executor-routing builder must resolve every pointer and
    // capture the matching snapshot keepalive as one publication-serialized
    // operation.  It is a friend rather than a new public locking API so the
    // existing source/ABI surface stays unchanged.
    friend bool build_signal_graph_executor_routing(const SignalGraph&,
                                                    SignalGraphExecutorRouting&);

    friend std::optional<std::vector<HostParamInfo>>
    detail::processor_node_parameters(const SignalGraph&, NodeId);

    friend class GraphSerializer;
    friend bool register_builtin_sample_region_types(SignalGraph& graph);
    friend class ExecutionSnapshot;
    struct PrepareLifecycleObserver {
        void* context = nullptr;
        void (*plugin_will_prepare)(void*, PluginSlot*) noexcept = nullptr;
        void (*custom_will_prepare)(void*, void*) noexcept = nullptr;
    };
    struct MidiBlockSnapshot {
        MidiBlockSnapshot();
        explicit MidiBlockSnapshot(bool reserve_storage);
        MidiBlockSnapshot(const MidiBlockSnapshot& other);
        MidiBlockSnapshot& operator=(const MidiBlockSnapshot& other) noexcept;
        bool set_from_midi(const midi::MidiBuffer& src, uint64_t new_sequence,
                           bool source_incomplete = false) noexcept;
        bool set_from_midi(const midi::MidiBuffer& src, const midi::MpeBuffer& mpe,
                           uint64_t new_sequence, bool source_incomplete = false) noexcept;
        bool copy_to_midi(midi::MidiBuffer& dst) const noexcept;
        bool append_to_midi(midi::MidiBuffer& dst, std::size_t& event_index,
                            std::size_t& sysex_index, std::size_t& ump_index) const noexcept;
        bool has_payload() const noexcept;

        midi::MidiBuffer events;
        midi::UmpBuffer ump;
        midi::MpeBuffer mpe;
        bool incomplete = false;
        uint64_t sequence = 0;
    };

    struct MidiInputMailbox {
        static_assert(std::atomic<uint64_t>::is_always_lock_free,
                      "MIDI ingress sequence atomics must be lock-free");

        runtime::TripleBuffer<MidiBlockSnapshot> published;
        MidiBlockSnapshot writer_scratch;
        std::atomic<uint64_t> next_sequence{0};
        std::atomic<uint64_t> sequence_seen{0};
        // Same writer-owned telemetry as ParameterInputMailbox.
        std::atomic<std::uint64_t> published_batches{0};
        std::atomic<std::uint64_t> overflowed_batches{0};
        std::atomic<std::uint64_t> dropped_events{0};
        std::atomic<std::uint64_t> overwritten_batches{0};
        std::uint64_t last_published_events = 0;
    };

    struct HostEventProjection {
        std::array<HostEventRecord, kHostEventIngressCapacity> records{};
        std::size_t count = 0;
        midi::MidiBuffer midi;
        midi::UmpBuffer ump;
        midi::MpeBuffer mpe;
        midi::MpeVoiceTracker host_event_tracker;
        bool incomplete = false;

        HostEventProjection() {
            midi.reserve(kHostEventIngressCapacity, 128, 4096);
            midi.set_realtime_capacity_limit(true);
            ump.reserve(kHostEventIngressCapacity);
            ump.set_realtime_capacity_limit(true);
            midi.attach_ump(&ump);
            // Match the graph mailbox's bounded MPE block capacity so a host
            // block with several valid records can be projected atomically.
            // The projection still refuses before mutation when the destination
            // is smaller; tests and callers can explicitly reserve a larger
            // destination for larger fanout.
            mpe.reserve(state::ParameterEventQueue::kCapacity);
            mpe.set_realtime_capacity_limit(true);
        }
    };

    struct MidiOutputMailbox {
        static constexpr std::size_t kBlockCapacity = 4;
        static_assert(std::atomic<bool>::is_always_lock_free,
                      "MIDI egress overflow state must be lock-free");

        runtime::SpscQueue<MidiBlockSnapshot, kBlockCapacity> pending;
        std::atomic<bool> incomplete{false};
        MidiBlockSnapshot consumer_scratch;
        bool consumer_has_retry = false;
        bool consumer_incomplete = false;
        std::size_t consumer_event_index = 0;
        std::size_t consumer_sysex_index = 0;
        std::size_t consumer_ump_index = 0;
    };

    struct ParameterBlockSnapshot {
        std::array<state::ParameterEvent, state::ParameterEventQueue::kCapacity> events{};
        std::size_t size = 0;
        std::uint64_t sequence = 0;
        bool source_incomplete = false;

        bool set_from_queue(const state::ParameterEventQueue& src,
                            std::uint64_t new_sequence) noexcept;
        bool append_to(state::ParameterEventQueue& dst) const noexcept;
    };

    struct ParameterInputMailbox {
        runtime::TripleBuffer<ParameterBlockSnapshot> published;
        ParameterBlockSnapshot writer_scratch;
        std::atomic<std::uint64_t> next_sequence{0};
        std::atomic<std::uint64_t> sequence_seen{0};
        // Written only by the single mailbox writer; read by telemetry.
        std::atomic<std::uint64_t> published_batches{0};
        std::atomic<std::uint64_t> overflowed_batches{0};
        std::atomic<std::uint64_t> dropped_events{0};
        std::atomic<std::uint64_t> overwritten_batches{0};
        // Writer-owned: events the most recent publication retained, charged
        // to dropped_events if the next publication overwrites it unread.
        std::uint64_t last_published_events = 0;
    };

    struct NodeRuntime {
        NodeRuntime() : mpe_in(false), mpe_out(false) {}

        // Per-node output-port channel storage (interleaved per-port, flat).
        // data_ has size num_output_ports * max_block_size_; channel_ptrs_[p]
        // points at data_[p * max_block_size_].
        std::vector<float> output_data;
        std::vector<float*> output_ptrs;
        // Per-node input-port scratch — callers write into these before the
        // node processes, then zero before the next block.
        std::vector<float> input_data;
        std::vector<float*> input_ptrs;
        std::vector<const float*> input_const_ptrs;
        struct EdgeRef {
            size_t connection_index = 0;
            NodeRuntime* source_runtime = nullptr;
        };
        std::unique_ptr<std::atomic<float>> gain;
        std::vector<EdgeRef> inbound_midi_edges;
        std::vector<EdgeRef> inbound_audio_edges;
        std::vector<EdgeRef> sparse_automation_edges;
        std::vector<EdgeRef> audio_rate_modulation_edges;

        // PDC: cumulative samples of latency from AudioInput to this node's
        // input ports (input_latency) and output ports (output_latency).
        // output_latency = input_latency + the node's prepare-stable intrinsic
        // latency (Plugin metadata or CustomNodeType::latency_samples).
        int64_t input_latency = 0;
        int64_t output_latency = 0;

        // Per-node CPU-load telemetry. Points at a SignalGraph-owned
        // AudioProcessLoadMeasurer that PERSISTS across CompiledGraph snapshots
        // (keyed by NodeId in node_load_), so re-prepare() doesn't reset a
        // node's accumulated load. process() wraps this node's work in
        // begin()/end(); the measurer is relaxed-atomic (RT-safe). Null until
        // resolved in compile_(); never owned by NodeRuntime.
        pulp::audio::AudioProcessLoadMeasurer* load = nullptr;

        struct ParamBounds {
            uint32_t id = 0;
            float min_value = 0.0f;
            float max_value = 1.0f;
        };
        std::vector<ParamBounds> param_bounds;

        struct SparseAutomationAccum {
            float v0 = 0.0f;
            float vN = 0.0f;
            float lo = 0.0f;
            float hi = 1.0f;
            bool has_add = false;
            bool touched = false;
        };
        std::vector<uint32_t> sparse_automation_param_ids;
        std::vector<SparseAutomationAccum> sparse_automation_accum;

        // MIDI scratch is audio-thread-owned. Single-writer ingress and
        // control-thread egress use the mailboxes below so inject_midi()/
        // extract_midi() do not race process() scratch mutation. The shared
        // ingress mailbox preserves an unconsumed publication when a stable
        // MidiInput node crosses a gap-free snapshot swap. Egress is an ordered
        // bounded drain queue so later blocks cannot overwrite a pending
        // note-off before the control thread extracts it.
        midi::MidiBuffer midi_in;
        midi::MidiBuffer midi_out;
        midi::UmpBuffer midi_in_ump;
        midi::UmpBuffer midi_out_ump;
        midi::MpeBuffer mpe_in;
        midi::MpeBuffer mpe_out;
        bool midi_in_incomplete = false;
        bool midi_out_incomplete = false;
        std::shared_ptr<MidiInputMailbox> midi_input_mailbox;
        std::unique_ptr<MidiOutputMailbox> midi_output_mailbox;

        // Control/audio-thread parameter-event ingress for Plugin nodes. The
        // mailbox is single-writer/latest-wins like MIDI ingress; the sequence
        // is committed only after the selected processing path succeeds.
        std::shared_ptr<ParameterInputMailbox> parameter_input_mailbox;
        // ExecutionSnapshot injection is generation-local. Unlike the live
        // mailbox above, this mailbox is never carried across recompiles.
        std::unique_ptr<ParameterInputMailbox> exact_parameter_input_mailbox;
        std::weak_ptr<detail::ExactParameterIngressOwner> exact_parameter_event_owner;

        // Audio-rate modulation scratch. Each listed param gets one
        // max-block-sized region in audio_rate_param_data, filled immediately
        // before the destination plugin processes.
        struct DenseAutomationAccum {
            float lo = 0.0f;
            float hi = 1.0f;
            bool has_replace = false;
            bool has_add = false;
        };
        std::vector<uint32_t> audio_rate_param_ids;
        std::vector<float> audio_rate_param_data;
        std::vector<DenseAutomationAccum> audio_rate_accum;
    };

    // One delay line per graph connection, parallel to connections_. Used to
    // align branch latencies so a node receives all its inbound audio with a
    // common alignment at input_latency samples.
    struct ConnectionDelay {
        int delay_samples = 0;
        struct State {
            // Ring buffer: delay_samples + max_block_size_ frames per source
            // channel, plus the audio-thread-owned cursor. Shared only between
            // identity-matched live snapshots with equal delay structure.
            std::vector<float> ring;
            int write_pos = 0;
        };
        std::shared_ptr<State> state;
        // Feedback edges hold the previous block's source-port audio so the
        // destination can read it before the source writes the current block.
        std::vector<float> feedback_prev; // size = max_block_size_

        // Per-source automation slew state. Holds the value
        // we last delivered to the destination (post-slew, post range-
        // map) so the next block can resume ramping toward a new target
        // instead of snapping. `primed` tracks whether `last_value` has
        // been seeded yet; on the first block of a freshly-prepared graph
        // we snap to the source value to avoid a glide from zero.
        float slew_last_value = 0.0f;
        bool slew_primed = false;
    };

    // CompiledGraph — immutable audio-thread-safe snapshot of the graph
    // after prepare(). Published via atomic<shared_ptr> so topology mutations
    // on the UI thread never tear state the audio thread is reading.
    //
    // Mutation protocol:
    //   1. UI thread changes nodes_ / connections_ / etc. (NOT snapshot state).
    //   2. Snapshot is atomically reset to nullptr, making process() return
    //      silence until the caller invokes prepare() again.
    //   3. prepare() rebuilds a fresh CompiledGraph and atomic-swaps it in.
    //
    // Because the snapshot owns its own copies of connections / delays / per
    // node runtime AND holds shared_ptr<PluginSlot>, it's safe to read even
    // if GraphNode owners are mutated before the audio thread releases its
    // reference. The old snapshot is destroyed only when both threads let go.
    enum class PdcExecutionDomain : std::uint8_t {
        Dynamic, // no PDC: runtime routing toggles remain live
        Legacy,
        RoutedSerial,
        RoutedParallel,
    };

    // Private graph-ownership token, reserved process-wide per instance: a token
    // for an already-reserved instance does not own its lifecycle. Authoring state
    // and every executable snapshot share it, so final destruction releases only
    // after both domains are gone. Public instance handles never extend it.
    struct ProcessorNodeLifetime {
        explicit ProcessorNodeLifetime(std::shared_ptr<format::ProcessorNodeInstance> value);

        ~ProcessorNodeLifetime();
        ProcessorNodeLifetime(const ProcessorNodeLifetime&) = delete;
        ProcessorNodeLifetime& operator=(const ProcessorNodeLifetime&) = delete;

        std::shared_ptr<format::ProcessorNodeInstance> instance;
        bool owns_lifecycle() const noexcept {
            return owns_lifecycle_;
        }

      private:
        struct Registry;
        static Registry& registry_();
        bool owns_lifecycle_ = false;
    };

    struct CompiledGraph {
        explicit CompiledGraph(bool reserve_midi = true) : midi_publish_scratch(reserve_midi) {}
        std::shared_ptr<detail::TriggerState> trigger_state;
        std::shared_ptr<GraphAuthoredEventLane<>> graph_event_lane;
        GraphAuthoredEventEdge graph_event_edge{};
        std::uint64_t graph_event_epoch = 1;
        std::shared_ptr<detail::ControlIndexInputState> control_index_state;
        std::atomic<bool> control_index_busy{false};
        // Instance resets for stateful nodes with a Control port. A checked
        // Control stream-history reset runs them on the audio thread; each
        // holds its instance so it outlives this snapshot's readers.
        std::vector<std::function<void()>> control_stream_resets;
        // Keeps candidate-owned per-node measurers alive after publication.
        std::shared_ptr<SignalGraph> trigger_preparation_owner;

        std::shared_ptr<SpectralRuntimeBank> spectral;
        std::uint64_t execution_generation = 0;
        std::shared_ptr<const PreparedDescriptionData> prepared_description;
        std::shared_ptr<int> legacy_processing_lifetime;
        // Private executable topology; region-bearing graphs use synthetic anchors.
        std::vector<GraphNode> executable_nodes;
        std::vector<NodeId> order;
        std::vector<Connection> connections;
        std::vector<std::uint64_t> connection_identities;
        std::vector<NodeRuntime::EdgeRef> feedback_edges;
        std::vector<ConnectionDelay> connection_delays; // parallel to connections
        // Runtime + plugin + node-info keyed by NodeId so we don't rely on
        // pointers into an outer container.
        std::unordered_map<NodeId, NodeRuntime> runtime;
        std::unordered_map<NodeId, std::shared_ptr<PluginSlot>> plugins;
        // Runtime-only authored processors. The shared ownership is part of the
        // compiled snapshot so a retired graph keeps every binding alive until
        // its last audio-thread reader leaves.
        std::unordered_map<NodeId, std::shared_ptr<ProcessorNodeLifetime>> processors;
        std::unordered_map<NodeId, CustomNodeProcessFn> custom_processors;
        // Prepare-stable intrinsic latency for each resolved, shape-matched
        // Custom node, resolved once from the registered type at THIS snapshot's
        // sample rate and clamped into the declared range. Shared by the legacy
        // PDC pass and the routed snapshot builder.
        std::unordered_map<NodeId, int> custom_latency_samples;
        // Declared intentional (authored) delay per resolved Custom node.
        // Reported only; never feeds PDC or the host latency.
        std::unordered_map<NodeId, int> custom_intentional_delay_samples;
        // Declared per-output-port artifact latency for Custom nodes that use
        // CustomNodeType::output_port_latency_samples. The node's scalar entry
        // in custom_latency_samples is the maximum; the equaliser below delays
        // the other ports up to it inside the node binding.
        std::unordered_map<NodeId, std::vector<int>> custom_output_port_latency_samples;
        // Prepared per-node port equalisers, shared by every callback variant
        // of the node and carried across a gap-free swap when the declared
        // port latencies are unchanged so delayed ports keep their history.
        std::unordered_map<NodeId, std::shared_ptr<detail::OutputPortLatencyEqualiser>>
            custom_output_port_equalisers;
        // Bound param-aware custom callbacks (bake-layer injection). Populated for
        // any Custom node whose type declared baked_params +
        // process_instance_baked_param. Consumed only by bake(); the live routed
        // path never reads this map.
        std::unordered_map<NodeId, CustomNodeParamProcessFn> custom_param_processors;
        // Transport-aware custom callbacks, populated alongside custom_processors
        // for any Custom node whose type registered a transport-aware variant.
        // The presence of an entry mirrors GraphNode::transport_sensitive for
        // that node (both resolved from the same compile-time condition), so the
        // routed binding and the anticipation analysis stay consistent.
        std::unordered_map<NodeId, CustomNodeTransportProcessFn> custom_transport_processors;
        // Event-aware custom callbacks, populated alongside custom_processors for
        // any Custom node whose type declared an event-aware variant. Always the
        // stateless shape: a stateful type is resolved into a lambda that holds
        // its instance, exactly as custom_processors does. Both the routed
        // binding and the reference walk resolve from THIS map, so the two paths
        // cannot disagree about which nodes read events.
        std::unordered_map<NodeId, CustomNodeEventProcessFn> custom_event_processors;
        struct NodeShape {
            NodeType type;
            int num_input_ports;
            int num_output_ports;
        };
        struct OrderedRuntime {
            NodeId id = 0;
            NodeShape shape{};
            NodeRuntime* runtime = nullptr;
        };
        // The authored node identities captured before sample-region quotienting.
        // Live-swap eligibility compares against this map; `shapes` below is the
        // executable topology and intentionally omits region interior nodes.
        std::unordered_map<NodeId, NodeShape> authored_shapes;
        std::unordered_map<NodeId, NodeShape> shapes;
        std::vector<OrderedRuntime> ordered_runtime;
        // Per-node live-DSP timing, prepared at compile in ordered_runtime order
        // (slot i == ordered_runtime[i]). Non-movable (holds atomics); CompiledGraph
        // is only ever make_shared'd and referenced, never copied, so an in-place
        // member is safe. Rides this snapshot's RCU lifetime.
        audio::LiveDspTelemetryStore live_dsp_telemetry;
        int max_block_size = 0;
        double sample_rate = 0.0; // needed to convert automation_smoothing_ms
                                  // into samples.
        int64_t total_latency_samples = 0;
        // Non-Dynamic when this snapshot owns feed-forward delay history. The
        // selected path is captured at prepare time so a relaxed runtime toggle
        // cannot jump to another domain's stale ring mid-stream.
        PdcExecutionDomain pdc_execution_domain = PdcExecutionDomain::Dynamic;
        MidiBlockSnapshot midi_publish_scratch;
        // Host ingress is serial-only graph-owned staging. It is populated by
        // checked projection before either canonical dispatch path runs; the
        // ordinary MIDI mailbox/gather lane remains independent.
        HostEventProjection* host_event_projection = nullptr;
        // The trigger host-ingress binding is deliberately one-to-one: the
        // prepared graph's first MidiInput is the graph-owned destination for
        // projected host records.  A zero value means the prepared generation
        // has no admitted host-event input and projection must refuse rather
        // than silently dropping the records.
        NodeId host_event_midi_input = 0;
        std::uint64_t host_event_epoch = 0;
        std::uint64_t host_event_sample_start = 0;
        // 2.2b reinit-free-swap predicate inputs (captured at compile so a
        // prepare_swap candidate can be compared against this live snapshot):
        //  - custom_instances: NodeId → raw custom-instance identity for each
        //    Custom node (set-equality vs the current nodes_ detects an added /
        //    removed / re-instantiated custom node → not reinit-free).
        //  - custom_registry_generation: the SignalGraph custom-type registry
        //    generation at compile time (a re-register would rebind callbacks to
        //    instances built by the old factory → not reinit-free).
        std::unordered_map<NodeId, const void*> custom_instances;
        std::uint64_t custom_registry_generation = 0;

        // Sample-region state and callbacks ride the same RCU lifetime as the
        // executable topology. Snapshots produced by a reinit-free edit own a
        // distinct bank view whose exact-key cells and execution domain are
        // shared with the preceding generation.
        std::shared_ptr<SampleRegionStateBank> sample_region_bank;
        std::vector<std::shared_ptr<PreparedSampleRegion>> sample_regions;

        // ONE routed-executor path: the plan snapshot, the scratch pool sized for
        // exactly that snapshot, the stable binding storage its bindings' user_data
        // points into, and whether the build succeeded. They are grouped because
        // they are only ever valid TOGETHER — driving one path's snapshot against
        // the other path's pool is a bug that field naming alone could not prevent.
        //
        // `pool` is sized in compile_() to `snapshot`'s slot count × max_block_size
        // and owned by THIS snapshot (like the legacy per-node runtime scratch), so
        // a re-prepare builds a fresh pool on a fresh cg and never mutates the
        // buffers an in-flight audio-thread reader is using on a retired snapshot.
        // Feedback previous-block state lives there and resets with the snapshot.
        // `plugin_ctx` / `custom_ctx` are reserved in compile_() to the plugin /
        // custom-node count so each binding's user_data points at a stable element;
        // each CustomBindingContext holds a COPY of this snapshot's resolved process
        // callback (its own keepalive on any captured instance, same cg lifetime as
        // `custom_processors`). The plugin slots themselves live in `plugins` above.
        // `levelization` is the static level schedule the parallel path runs; it
        // stays empty on the serial path.
        struct RoutedPath {
            format::GraphRuntimeSnapshot snapshot;
            format::GraphRuntimeBufferPool pool;
            std::vector<PluginBindingContext> plugin_ctx;
            std::vector<CustomBindingContext> custom_ctx;
            graph::GraphRuntimeLevelization levelization;
            bool valid = false;
        };

        // `pending_seq` is audio-thread scratch: the mailbox sequence a MidiInput
        // would consume this block, captured during the ingress pre-fill and
        // committed to the shared mailbox's sequence_seen only after routed dispatch
        // succeeds (so a fallback to the legacy walk re-consumes the same block).
        struct RoutedMidiNode {
            std::uint32_t plan_index;
            NodeId id;
            std::uint64_t pending_seq = 0;
        };
        struct RoutedProcessorNode {
            std::uint32_t plan_index;
            NodeId id;
            std::uint64_t pending_seq = 0;
        };

        // Immutable canonical-executor routing for this snapshot, built in
        // compile_() when the topology is executor-eligible (see
        // signal_graph_topology_executor_eligible). Empty/invalid otherwise. The
        // Gain bindings reference this snapshot's own `runtime[id].gain` atomics
        // and the Plugin/Custom bindings invoke this snapshot's own slots /
        // callbacks, so this carries no keepalive — it lives and dies exactly with
        // this CompiledGraph, published atomically with it via live_slot_. The
        // legacy walk remains the reference/fallback path for ineligible or
        // routing-failed graphs, not a retired one.
        struct RoutedPaths {
            // The default path: compact buffer assignment, slots reused.
            RoutedPath serial;
            // Levelized PARALLEL routing (built only when parallel routing is
            // enabled at compile time). Same plan as `serial` but with a reuse-free
            // buffer assignment (parallel_safe) so concurrent same-level nodes never
            // alias a slot, plus its own (larger) pool and the level schedule. Each
            // of its Plugin bindings owns its fallback scratch so same-level Plugin
            // nodes do not share mutable MIDI output state.
            RoutedPath parallel;
            // The serial path's shared MIDI/param fallback scratch, used when no
            // per-node executor scratch is supplied.
            PluginRoutingScratch plugin_scratch;
            // Per-node MIDI buffers for the routed path's event edges. Empty
            // (node_count 0) for graphs with no MIDI. The routed dispatch bridges
            // the SignalGraph MIDI mailboxes to these buffers around
            // process_routed: a MidiInput node's mailbox is read into its scratch
            // output before the walk, and a MidiOutput node's gathered scratch
            // input is published to its mailbox after. `midi_inputs` / `midi_outputs`
            // list those system nodes by (dense plan index, NodeId) so the bridge
            // avoids a per-block NodeId lookup.
            format::GraphRuntimeMidiScratch midi;
            std::vector<RoutedMidiNode> midi_inputs;
            std::vector<RoutedMidiNode> midi_outputs;
            std::vector<RoutedProcessorNode> processor_parameter_inputs;
            // Per-node parameter-event queues + per-connection slew state for
            // routed sparse automation. Empty (node_count 0) for graphs with no
            // sparse automation.
            format::GraphRuntimeAutomationScratch automation;
            format::BusBufferSet buses; // the block's main buses, rebuilt per block
            // The MIDI/automation scratch and the MidiInput/Output node lists are
            // deliberately SHARED across the two paths: the plans are identical and
            // only ONE path runs per block.
        };
        RoutedPaths routed;
        format::EdgeProbeCell<format::GraphRuntimeAudioEdgeProbe> audio_edge_probe;
        EdgeProbeIdentity audio_edge_probe_identity;
        format::EdgeProbeCell<format::GraphRuntimeControlEdgeProbe> control_edge_probe;
        EdgeProbeIdentity control_edge_probe_identity;
        format::EdgeProbeCell<format::GraphRuntimeEventEdgeProbe> event_edge_probe;
        EdgeProbeIdentity event_edge_probe_identity;

        // Anticipative rendering for this snapshot (built only when anticipation is
        // enabled at compile time AND the routed plan has an eligible latent
        // interior). The lane pre-renders the interior off the audio thread; the
        // live path masks the interior in routed.serial's walk and feeds the lane's
        // pre-rendered boundary signals into the interior boundary-source output
        // slots of routed.serial.pool. `skip_mask` is indexed by
        // routed.serial.snapshot's dense node order; `prefill` maps each lane output
        // channel to the routed.serial.pool slot carrying that boundary signal;
        // `consume_scratch` is the per-snapshot capture buffer consume() pops a
        // block into before the prefill copy. The lane owns the interior plugin
        // instances' state advancement — process() never runs them.
        struct AnticipationSplice {
            AnticipationLane lane;
            std::vector<std::uint8_t> skip_mask;
            struct Prefill {
                std::uint32_t out_channel = 0; // lane output channel
                std::uint32_t slot = 0;        // routed.serial.pool mono slot to fill
            };
            std::vector<Prefill> prefill;
            std::vector<std::vector<float>> consume_scratch;
            std::vector<float*> consume_ptrs;
            bool valid = false;
        };
        AnticipationSplice anticipation;
    };

    std::vector<GraphNode> nodes_;
    // Processor nodes deliberately reuse the existing Plugin node topology kind
    // so the graph/runtime plan ABI does not grow. Presence in this map is the
    // unambiguous runtime-only discriminator used by routing and serialization.
    std::unordered_map<NodeId, std::shared_ptr<ProcessorNodeLifetime>> processor_nodes_;
    std::vector<Connection> connections_;
    // Private authoring identity parallel to connections_. Public Connection
    // stays a value-only routing description; disconnect+reconnect mints a new
    // identity so stale PDC history can never attach to a logically new edge.
    std::vector<std::uint64_t> connection_identities_;
    std::uint64_t next_connection_identity_{1};
    std::unordered_map<std::string, CustomNodeType> custom_node_types_;
    std::unordered_map<std::string, SampleKernelDescriptor> sample_kernel_types_;
    std::unordered_map<std::string, CustomNodeDiagnosticsDescriptor> custom_node_diagnostics_;
    static std::uint64_t next_diagnostic_graph_identity_() noexcept;
    const std::uint64_t diagnostic_graph_identity_ = next_diagnostic_graph_identity_();
    std::uint32_t spectral_transition_serial_ = 0;
    SpectralRuntimeBank* spectral_render_target_ = nullptr;

    std::vector<SampleRegionDefinition> sample_region_definitions_;
    const SampleRegionParameterBinding* sample_region_parameter_binding_ = nullptr;
    std::uint32_t sample_region_proof_block_size_ = 16384;
    // Control-thread staging consumed by compile_(). These objects are built
    // only after the complete region proof succeeds and are copied into the
    // resulting CompiledGraph snapshot.
    std::shared_ptr<SampleRegionStateBank> prepared_sample_region_bank_;
    std::vector<std::shared_ptr<PreparedSampleRegion>> prepared_sample_regions_;
    // Bumped on every register_custom_node_type; captured into each CompiledGraph
    // so the 2.2b reinit-free-swap predicate can reject a candidate compiled after
    // the custom registry changed (M6 — prevents binding new callbacks to
    // instances the old factory built). Guarded by graph_mutation_mutex_.
    std::uint64_t custom_registry_generation_{0};
    // Invalidates an outstanding PreparedTopologyEdit when any direct authoring
    // or lifecycle operation touches this graph. Guarded by graph_mutation_mutex_.
    std::uint64_t authoring_generation_{0};
    // Monotonic control-side generation for execution-policy selection. Unlike
    // the three policy bits, this does not return to its prior value when a
    // caller toggles a setting away and back (ABA), so detached prepared
    // receipts cannot be reused after a policy mutation.
    std::atomic<std::uint64_t> execution_selection_generation_{0};
    NodeId next_id_ = 1;
    // Fresh authored node IDs: a lazily drawn per-graph random salt and a
    // counter. Guarded by graph_mutation_mutex_.
    std::uint64_t authored_id_salt_[2] = {0, 0};
    std::uint64_t authored_id_counter_ = 0;
    bool authored_id_seeded_ = false;
    std::string mint_authored_id_locked_();
    // Assign a fresh authored ID when `node` has none, then append it.
    void push_node_locked_(GraphNode&& node);
    NodeId last_prepare_custom_failure_node_ = 0;
    format::ProcessMode hosted_plugin_process_mode_ = format::ProcessMode::Realtime;
    double last_plugin_prepare_rate_ = 0.0;
    int last_plugin_prepare_block_ = 0;
    GraphLimits limits_;

    // 2.2b prerequisite (planning/2026-07-07-signalgraph-swap-and-bake-implementation-plan.md,
    // H2): plugin metadata captured ONCE at prepare() time so compile_() and the
    // executor-routing build never call live PluginSlot metadata methods
    // (parameters()/latency_samples()/wants_transport()). Those reach into the
    // live plugin object (e.g. VST3 getLatencySamples()) and are unsafe to call
    // concurrent with process() — which a swap-time recompile (prepare_swap, 2.2b)
    // would do. Captured after n.plugin->prepare() succeeds (null-first prepare,
    // graph_mutation_mutex_ held, no concurrent process on these instances).
    // NodeId-keyed; cleared + rebuilt on every prepare().
    struct PreparedPluginMetadata {
        std::vector<HostParamInfo> parameters;
        int latency_samples = 0;
        bool wants_transport = false;
        std::uint64_t restart_requests = 0; // PluginSlot::restart_request_count()
    };
    // Captured once per prepare() (cleared + rebuilt); read by compile_ / the
    // routing build / edit-time param validation instead of the live PluginSlot.
    // STALENESS INVARIANT: an entry is valid ONLY while the node set and per-node
    // slot identities are unchanged since the last prepare(). A 2.2b swap never
    // recaptures it — the reinit-free predicate (snapshot_is_plugin_reinit_free_locked_)
    // enforces exactly that invariant, and a non-reinit-free edit falls back to a
    // full prepare() which rebuilds this map. Do NOT read it after a mutation that
    // could add/remove/re-instantiate a node without a matching re-prepare.
    std::unordered_map<NodeId, PreparedPluginMetadata> prepared_plugin_meta_;
    std::unordered_map<NodeId, std::weak_ptr<detail::ExactParameterIngressOwner>>
        exact_parameter_event_claims_;

    struct StagedReplacement {
        NodeId id = 0;
        PluginInfo info;
        std::shared_ptr<PluginSlot> slot;
        PreparedPluginMetadata metadata;
        pulp::audio::AudioProcessLoadSnapshot warmed_load;
        bool same_identity = false;
    };
    std::unordered_map<NodeId, StagedReplacement> staged_replacements_;

    std::unordered_map<std::uint64_t, PluginInfo> scanned_plugin_catalog_;
    std::unordered_map<std::string, std::uint64_t> scanned_plugin_identity_to_token_;
    std::uint64_t next_scanned_plugin_token_{1};
    LiveSwapDiagnostics last_swap_diagnostics_;
    PluginLoaderForTest live_swap_plugin_loader_for_test_;

    // Audio-thread snapshot, published by prepare() / mutators through the
    // shared reader-pinned RCU primitive. `runtime::Slot` owns the atomic
    // pointer the audio thread loads, the reader count, and the retire list;
    // the pointed-to CompiledGraph stays alive until every pinned reader
    // leaves. See runtime/slot.hpp — a pin guarantees LIFETIME, not constness:
    // the audio thread writes this snapshot's scratch buffers every block.
    friend class PreparedTriggerPlan;
    friend struct detail::TriggerTestAccess;
    void trigger_test_clock_(std::uint64_t cursor, std::uint64_t sequence, std::uint64_t epoch,
                             std::uint8_t phase, bool saturate);
    TriggerEmitResult trigger_test_emit_(std::int64_t target, std::uint64_t epoch,
                                         std::uint8_t port);
    TriggerEmitResult trigger_test_schedule_(std::int64_t target, std::uint64_t epoch);
    bool trigger_test_budget_(std::size_t total);
    void trigger_test_gate_(bool held);
    NodeId add_trigger_audio_(TriggerAudioConfig config);

    std::unordered_map<NodeId, TriggerProducerConfig> trigger_producers_;
    std::unordered_map<NodeId, TriggerEnvelopeConfig> trigger_envelopes_;
    std::unordered_map<NodeId, TriggerAudioConfig> trigger_audio_;
    std::vector<TriggerEdge> trigger_edges_;
    std::optional<GraphAuthoredEventEdge> graph_event_edge_;
    std::atomic<bool> typed_trigger_authoring_{false};
    std::shared_ptr<detail::TriggerController> trigger_controller_;
    std::shared_ptr<detail::TriggerState> compiling_trigger_state_;
    bool ensure_trigger_controller_();
    bool compile_trigger_pair_(CompiledGraph& graph);
    void bind_trigger_pair_(CompiledGraph& graph);
    void invalidate_trigger_binding_() noexcept;
    TriggerGraphResult process_trigger_snapshot_(audio::BufferView<float>& output,
                                                 const audio::BufferView<const float>& input,
                                                 int frames,
                                                 const format::ProcessContext* transport,
                                                 CompiledGraph* graph);
    static void reset_trigger_audio_(CompiledGraph& graph) noexcept;
    runtime::Slot<CompiledGraph> live_slot_;
    std::shared_ptr<int> processing_handle_lifetime_ = std::make_shared<int>(0);
    std::array<std::shared_ptr<CompiledGraph>, 3> spectral_slots_;
    std::unique_ptr<SignalGraph> spectral_candidate_authoring_;
    std::atomic<bool> spectral_mode_{false};
    std::atomic<int> spectral_active_{0}, spectral_pending_{-1}, spectral_ack_{-1};
    std::atomic<bool> spectral_access_closed_{false};
    mutable std::atomic<bool> spectral_reclaiming_{false};
    mutable std::atomic<unsigned> spectral_readers_{0}, spectral_accesses_{0};
    mutable std::atomic<SpectralError> spectral_error_{SpectralError::None};
    std::uint64_t spectral_offer_generation_ = 0;
    std::uint64_t spectral_render_generation_ = 0;
    SpectralError spectral_ack_error_ = SpectralError::None;
    int spectral_retired_ = -1;
    bool spectral_terminal_ = false;

    class SnapshotAccess {
      public:
        explicit SnapshotAccess(runtime::Slot<CompiledGraph>::ReadGuard guard)
            : legacy_(std::move(guard)), value_(legacy_.get()) {}
        SnapshotAccess(const SignalGraph* owner, CompiledGraph* value, bool access)
            : owner_(owner), value_(value), access_(access) {}
        ~SnapshotAccess() {
            if (owner_) {
                if (access_)
                    owner_->spectral_accesses_.fetch_sub(1, std::memory_order_seq_cst);
                owner_->spectral_readers_.fetch_sub(1, std::memory_order_seq_cst);
            }
        }
        SnapshotAccess(const SnapshotAccess&) = delete;
        CompiledGraph* get() const noexcept {
            return value_;
        }
        CompiledGraph* operator->() const noexcept {
            return value_;
        }
        CompiledGraph& operator*() const noexcept {
            return *value_;
        }
        explicit operator bool() const noexcept {
            return value_ != nullptr;
        }

      private:
        runtime::Slot<CompiledGraph>::ReadGuard legacy_;
        const SignalGraph* owner_ = nullptr;
        CompiledGraph* value_ = nullptr;
        bool access_ = false;
    };
    SnapshotAccess read_snapshot_(bool access = false) const noexcept;
    bool refuse_spectral_mutation_() const noexcept {
        if (!spectral_mode_.load(std::memory_order_acquire))
            return false;
        spectral_error_.store(spectral_access_closed_.load(std::memory_order_seq_cst)
                                  ? SpectralError::TransitionPending
                                  : SpectralError::UnsupportedOperation,
                              std::memory_order_relaxed);
        return true;
    }
    bool spectral_mailboxes_pending_(const CompiledGraph&) const noexcept;
    SpectralError offer_spectral_candidate_locked_(std::unique_ptr<SignalGraph>&,
                                                   std::shared_ptr<CompiledGraph>, std::uint64_t);
    void adopt_candidate_authoring_locked_(SignalGraph&);
    friend struct SpectralControllerTestAccess;
    struct SpectralBoundary {
        int active;
        int offered;
    };
    SpectralBoundary capture_spectral_boundary_() noexcept;
    void process_spectral_boundary_(SpectralBoundary, audio::BufferView<float>&,
                                    const audio::BufferView<const float>&, int,
                                    const format::ProcessContext*);
    void process_spectral_(audio::BufferView<float>&, const audio::BufferView<const float>&, int,
                           const format::ProcessContext*);

    // Canonical-executor routing (control toggle, read relaxed on the audio
    // thread). DEFAULT ON: the routed executor is the primary inter-node backend
    // for every eligible graph and is bit-identical to the legacy walk for that
    // subset (proven by the routed-vs-walk parity suite) AND now reports the same
    // per-node node_loads() telemetry, so the default-ON flip is behavior-
    // preserving where it takes effect. Ineligible graphs (per-node automation
    // past the executor's fixed capacity, or a Plugin node with no live slot)
    // still fall back to the legacy walk, which remains the reference oracle the
    // parity tests pin OFF explicitly. One long-lived executor whose telemetry survives re-prepare;
    // it is stateless w.r.t. topology (it takes the snapshot + the snapshot's own
    // pool as arguments) and prepare() never mutates it, so the single audio
    // thread is its only writer (relaxed stat counters). The mutable scratch pool
    // is owned per-snapshot by CompiledGraph (see CompiledGraph::RoutedPath::pool) so it
    // rides the existing RCU lifetime and is never resized under a reader.
    std::atomic<bool> canonical_executor_routing_enabled_{true};
    format::GraphRuntimeExecutor executor_;
    // Levelized parallel routing opt-in + its persistent worker pool. The pool is
    // a long-lived SignalGraph member (NOT per-RCU-snapshot): started off-RT in
    // compile_() when parallel routing is enabled, joined in the destructor. The
    // parallel-safe snapshot + levelization + scratch pool ride the CompiledGraph
    // (see CompiledGraph::routing_*_parallel).
    std::atomic<bool> parallel_routing_enabled_{false};
    std::uint32_t requested_parallel_worker_count_{0}; // guarded by graph_mutation_mutex_
    bool start_parallel_worker_pool_locked_();
    std::atomic<bool> anticipation_enabled_{false};

    // Non-null only on the private shadow graph owned by PreparedTopologyEdit.
    // compile_ uses the origin's persistent load measurers for unchanged nodes
    // and keeps newly allocated measurers local until commit transfers them.
    SignalGraph* prepared_edit_origin_{nullptr};

    // 2.2b swap-edit transaction state (guarded by graph_mutation_mutex_).
    // in_swap_edit_ is set between begin_swap_edit() and prepare_swap()/
    // abort_swap_edit(); swap_edit_owner_ is the thread that opened it. While set,
    // invalidate_live_locked_() no-ops for the OWNER thread's allow-set mutations (so
    // the live snapshot keeps playing); any direct invalidate_live_locked_() from a non-owner
    // thread, and the lifecycle/limits/registry mutators which force-abort at their
    // top, cancel the transaction.
    bool in_swap_edit_{false};
    std::thread::id swap_edit_owner_{};
    // Guards the single-producer contract on pump_anticipation: a concurrent or
    // reentrant call degrades to a no-op instead of corrupting the lane's
    // unsynchronized executor/pool/scratch + interior plugin state.
    std::atomic<bool> anticipation_pump_busy_{false};
    // See routed_walk_fallbacks(): incremented when an eligible routed path failed
    // dispatch and process() fell back to the walk. Audio-thread writer only.
    std::atomic<std::uint64_t> routed_walk_fallbacks_{0};
    std::atomic<std::uint32_t> routed_only_execution_owners_{0};
    // Audio-thread writer only: terminal routed processing failures and routed-only
    // lease failures that produce a deterministic silent block.
    std::atomic<std::uint64_t> routed_only_execution_failures_{0};
    std::atomic<std::uint64_t> control_index_refusals_{0};
    // See transport_suppressed_for_anticipation(): set by compile_() to the count
    // of transport-sensitive nodes that active anticipation forced exterior
    // (excluded from the ahead-rendered interior so they observe the live
    // transport). Control-thread writer (compile_) only.
    std::atomic<std::uint64_t> transport_suppressed_for_anticipation_{0};
    friend struct detail::SignalGraphWorkerPoolTestAccess;
    format::GraphRuntimeWorkerPool worker_pool_;
    std::atomic<int64_t> total_latency_samples_{0}; // reflected for const-query access
    std::atomic<std::size_t> prepared_node_count_{0};
    std::atomic<std::size_t> prepared_ordered_node_count_{0};
    std::atomic<std::size_t> prepared_connection_count_{0};
    std::atomic<std::size_t> prepared_total_ports_{0};
    std::atomic<int> prepared_max_block_size_{0};
    std::atomic<std::size_t> prepared_node_audio_buffer_bytes_{0};
    std::atomic<std::size_t> prepared_automation_buffer_bytes_{0};
    std::atomic<std::size_t> prepared_delay_buffer_bytes_{0};
    std::atomic<std::size_t> prepared_total_buffer_bytes_{0};

    // Persistent per-node load measurers, keyed by NodeId. Control-thread
    // owned; compile_() resolves each NodeRuntime::load to one of these (only
    // ever ADDS entries while a snapshot may be live, never erases, so the
    // audio thread's raw measurer pointers stay valid across snapshot swaps —
    // the measurers are heap-stable behind unique_ptr regardless of map
    // rehash). node_loads() reads their snapshots.
    std::unordered_map<NodeId, std::unique_ptr<audio::AudioProcessLoadMeasurer>> node_load_;
    // Guards node_load_ MAP structure (insert in compile_ vs iterate in
    // node_loads()) — those can run on different control threads (host
    // prepare() vs UI poll). Control-side only; the audio thread never takes
    // it (it touches measurer OBJECTS via NodeRuntime::load, not the map).
    mutable std::mutex node_load_mu_;

    // Whole-graph process load — one measurer that PERSISTS across snapshots (like
    // node_load_). process_impl brackets each block with begin()/end() via an RAII
    // scope; the control thread reads graph_load() for the live-swap admission gate.
    // Heap-stable behind unique_ptr; snapshot() is concurrency-safe.
    mutable std::atomic<bool> node_load_monitoring_{false}; // node_loads() sets it
    std::unique_ptr<audio::AudioProcessLoadMeasurer> graph_load_ =
        std::make_unique<audio::AudioProcessLoadMeasurer>();

    // Desired per-node live-DSP telemetry enable state. Read by compile_ to seed a
    // new snapshot's store and written by set_live_dsp_telemetry_enabled(); both are
    // control-thread but may be different control threads (host prepare vs UI
    // toggle), so it is atomic.
    std::atomic<bool> desired_live_dsp_telemetry_enabled_{false};

    // Serializes CONTROL-THREAD access to the source-of-truth topology — the
    // nodes_ / connections_ vectors and the plain (non-atomic) GraphNode fields
    // they own (gain, ports, plugin/custom identity, custom state) — AND the
    // snapshot-publication state (live_slot_) that a
    // re-prepare and a concurrent invalidate_live_locked_() both mutate. The control
    // surface is multi-threaded: a host thread calls prepare()/compile_() (which
    // iterates nodes_/connections_ and reads GraphNode::gain) while a UI thread
    // adds/removes nodes or connections, edits a GraphNode field
    // (set_node_gain / set_node_parameter / set_custom_node_state), or reads one
    // (node_gain / get_node_parameter / custom_node_state / node_loads). Without
    // this lock those vector mutations + plain-field reads/writes race.
    //
    // Contract — EVERY public control-thread method that reads or writes
    // nodes_ / connections_ / a mutable GraphNode field, or that publishes/retires
    // a snapshot, holds this mutex for the duration of that access:
    //   mutators  : add_input_node, add_output_node, add_plugin_node(×2),
    //               add_unresolved_plugin_node, add_gain_node,
    //               add_midi_input_node, add_midi_output_node,
    //               add_unresolved_custom_node, register_custom_node_type,
    //               remove_node, connect, connect_midi, connect_sidechain,
    //               connect_automation, connect_audio_rate_modulation,
    //               connect_feedback, disconnect, clear, set_node_gain,
    //               set_node_parameter, set_custom_node_state, prepare, release.
    //   readers   : node_gain, get_node_parameter, custom_node_state, node_loads.
    // The low-level helpers node() / has_path_locked_() / would_create_cycle() /
    // processing_order() / custom_node_type() / audio_rate_modulation_lane() /
    // validate_generated_graph() / total_declared_ports_locked_() do NOT lock and
    // assume the caller already holds this mutex; the public methods above are
    // their only callers on the mutating path. Public methods that delegate to
    // another public mutator (add_custom_node -> add_unresolved_custom_node) do
    // NOT take the lock themselves — the leaf takes it once — to avoid
    // self-deadlock on this non-recursive mutex.
    //
    // ENFORCEMENT, not just prose: a helper that assumes the lock carries a
    // `_locked_` suffix, and every one whose call graph is entirely internal
    // opens with assert_graph_mutation_locked_() — which checks the debug-only
    // owner record GraphMutationLock maintains, so a missed lock fails loudly in
    // a debug/CI build instead of racing silently. Acquire the mutex through
    // GraphMutationLock (never a bare lock_guard) so that record stays accurate.
    // The two helpers reachable from a public method that does NOT lock —
    // has_path_locked_ (via would_create_cycle) and total_declared_ports_locked_
    // (via validate_generated_graph / estimate_generated_graph_work_units) —
    // carry the suffix for their internal contract but cannot assert until those
    // public entry points become locking wrappers over `_locked_` cores.
    //
    // The nodes() / connections() accessors hand out a reference to the live
    // vector and the live_slot_.live()*() snapshot getters read live_slot_.live(); both are governed by
    // the same caller-side keepalive/serialization contract they always were and
    // are intentionally NOT locked here (locking a reference-returning accessor
    // can't protect the caller's later iteration anyway).
    //
    // Deadlock-free by construction:
    //  - Taken ONLY on the control thread. The audio render path
    //    (process_impl / the executor / the reference walk) reads the immutable
    //    CompiledGraph snapshot — never nodes_ or GraphNode fields — so it must
    //    never take this lock. Taking a mutex on the audio thread would be an
    //    RT-safety violation.
    //  - NEVER held while acquiring a Slot reader-pin. The methods
    //    that both edit source state AND reflect into the live snapshot
    //    (set_node_gain) take this mutex for the source write, RELEASE it, then
    //    separately pin the snapshot — so this mutex can never invert lock order
    //    with the RCU drain (Slot::reclaim_if_quiescent / Slot::wait_and_clear,
    //    the latter busy-waited under this mutex by release()).
    mutable std::mutex graph_mutation_mutex_;

#ifndef NDEBUG
    // The thread currently holding graph_mutation_mutex_, recorded by
    // GraphMutationLock and read by assert_graph_mutation_locked_(). Debug-only:
    // it exists to catch a missed lock, so release builds carry neither the field
    // nor the check.
    mutable std::atomic<std::thread::id> graph_mutation_owner_{};
#endif

    // Scoped acquisition of graph_mutation_mutex_. Records the owning thread in a
    // debug build so assert_graph_mutation_locked_() can prove a `_locked_`
    // helper's caller really holds the lock; in a release build it is a plain
    // unique_lock over the same mutex. unlock() releases early for the one caller
    // (prepare_swap) that drops the lock before invoking user callbacks.
    class GraphMutationLock {
      public:
        explicit GraphMutationLock(const SignalGraph& graph)
            : lock_(graph.graph_mutation_mutex_)
#ifndef NDEBUG
              ,
              owner_(&graph.graph_mutation_owner_)
#endif
        {
            note_acquired_();
        }
        GraphMutationLock(const SignalGraph& graph, std::try_to_lock_t)
            : lock_(graph.graph_mutation_mutex_, std::try_to_lock)
#ifndef NDEBUG
              ,
              owner_(&graph.graph_mutation_owner_)
#endif
        {
            if (lock_.owns_lock())
                note_acquired_();
        }
        bool owns_lock() const noexcept {
            return lock_.owns_lock();
        }
        ~GraphMutationLock() {
            if (lock_.owns_lock())
                note_released_();
        }
        GraphMutationLock(const GraphMutationLock&) = delete;
        GraphMutationLock& operator=(const GraphMutationLock&) = delete;
        void unlock() {
            note_released_();
            lock_.unlock();
        }

      private:
        void note_acquired_() noexcept {
#ifndef NDEBUG
            owner_->store(std::this_thread::get_id(), std::memory_order_relaxed);
#endif
        }
        void note_released_() noexcept {
#ifndef NDEBUG
            owner_->store(std::thread::id{}, std::memory_order_relaxed);
#endif
        }

        std::unique_lock<std::mutex> lock_;
#ifndef NDEBUG
        std::atomic<std::thread::id>* owner_ = nullptr;
#endif
    };

    // Fails a debug build when a `_locked_` helper is reached without this thread
    // holding graph_mutation_mutex_. Compiles to nothing in release.
    void assert_graph_mutation_locked_() const noexcept {
#ifndef NDEBUG
        assert(graph_mutation_owner_.load(std::memory_order_relaxed) ==
                   std::this_thread::get_id() &&
               "graph_mutation_mutex_ must be held by the calling thread");
#endif
    }

    // Writable counterpart to the const node() lookup — the ONE place the source
    // topology's constness is shed, so the mutators do not each hand-roll a
    // const_cast. Caller holds graph_mutation_mutex_ (same contract as node()).
    GraphNode* node_mut_locked_(NodeId id);
    SampleRegionId sample_region_for_node_locked_(NodeId id) const;
    SampleRegionCandidate
    sample_region_candidate_locked_(const SampleRegionDefinition& definition) const;
    SampleRegionProof sample_region_proof_locked_(SampleRegionId id) const;
    SampleRegionProof sample_region_metadata_proof_locked_(const SampleRegionDefinition& definition,
                                                           bool complete = true) const;
    SampleRegionProof sample_region_exterior_proof_locked_() const;
    bool has_sample_kernel_nodes_locked_() const;
    void append_connection_locked_(Connection connection);
    void erase_connection_at_locked_(std::size_t index);

    bool has_path_locked_(NodeId from, NodeId to) const;
    std::size_t total_declared_ports_locked_() const;
    // Core of audio_rate_modulation_lane() — scans nodes_ via node() and
    // assumes the caller already holds graph_mutation_mutex_. The public
    // audio_rate_modulation_lane() locks and forwards here; connect_audio_rate_
    // modulation() (already holding the mutex) calls this core directly to avoid
    // re-locking the non-recursive mutex.
    bool audio_rate_modulation_lane_locked_(const Connection& connection,
                                            state::ModulationLane& lane) const;
    bool connect_audio_rate_modulation_impl_(NodeId src, PortIndex src_port, NodeId dest,
                                             uint32_t dest_param_id, float range_lo, float range_hi,
                                             float smoothing_ms, AutomationMix mix,
                                             PortKind expected_kind,
                                             const PortHandle* source_handle);
    // Shared body of both process() overloads. `transport` is the host
    // transport context for the block, or nullptr for the no-transport path.
    // RT-safe (no allocation per block).
    void process_impl(audio::BufferView<float>& output, const audio::BufferView<const float>& input,
                      int num_samples, const format::ProcessContext* transport);
    void process_snapshot_impl(audio::BufferView<float>& output,
                               const audio::BufferView<const float>& input, int num_samples,
                               const format::ProcessContext* transport, CompiledGraph* snapshot,
                               bool trigger_admitted = false,
                               HostEventResult* host_event_result = nullptr,
                               bool control_admitted = false, bool* control_rendered = nullptr);
    HostEventResult project_host_events_(CompiledGraph& snapshot, std::uint64_t sample_start,
                                         std::size_t frames) noexcept;
    static bool inject_midi_into_snapshot_(CompiledGraph& snapshot, NodeId id,
                                           const midi::MidiBuffer& events,
                                           const midi::MpeBuffer* mpe = nullptr) noexcept;
    static bool
    inject_parameter_events_into_snapshot_(CompiledGraph& snapshot, NodeId id,
                                           const state::ParameterEventQueue& events) noexcept;
    // Exact-generation injection into a claimed node's exact mailbox. Fails for
    // any node that is not currently owner-claimed for exact ingress.
    static bool
    inject_exact_parameter_events_into_snapshot_(CompiledGraph& snapshot, NodeId id,
                                                 const state::ParameterEventQueue& events) noexcept;
    static PluginBindingContext::PendingParameterEventSequences
    append_parameter_mailbox_events_(void* runtime,
                                     state::ParameterEventQueue& destination) noexcept;
    // Legacy serial reference walk — the hand-maintained, bit-exact inter-node
    // DSP oracle and fallback for process_impl(). Lives in its own translation
    // unit (signal_graph_reference_walk.cpp) but stays a member so it can name
    // the private nested CompiledGraph / NodeRuntime types without promotion.
    // process_impl() invokes it when no routed path takes a block.
    void run_reference_walk_(audio::BufferView<float>& output,
                             const audio::BufferView<const float>& input, int num_samples,
                             CompiledGraph* cg, bool time_nodes);
    // compile_ mode. Normal is the full build (prepare()). SwapNoAnticipation is
    // used by (2.2b) prepare_swap: it HARD-skips the anticipation-lane build so a
    // swap-time recompile can never construct an AnticipationLane over the live
    // interior instances (M5 — the reinit-free predicate already requires
    // anticipation off, but this closes the TOCTOU where the host flips the atomic
    // between the predicate check and compile).
    enum class CompileMode { Normal, SwapNoAnticipation };
    std::shared_ptr<CompiledGraph> compile_(double sample_rate, int max_block_size,
                                            CompileMode mode = CompileMode::Normal);
    // compile_'s routed-executor, PDC-domain and anticipation-splice build.
    bool build_routed_for_snapshot_(CompiledGraph& cg, double sample_rate, int max_block_size,
                                    CompileMode mode);
    // compile_'s per-node runtime, mailbox and custom/sample-region callback binding.
    bool bind_executable_nodes_(
        CompiledGraph& cg, double sample_rate, int max_block_size,
        const std::unordered_map<NodeId, std::shared_ptr<PreparedSampleRegion>>& region_by_anchor);
    // compile_'s edge bucketing, canonical ordinary-audio ordering and telemetry preparation.
    void assemble_runtime_(CompiledGraph& cg, int max_block_size);
    // Caller holds GraphMutationLock. Includes the live generation after source edits.
    static bool snapshot_has_isolated_plugins_(const CompiledGraph&) noexcept;
    bool has_isolated_plugins_locked_() const noexcept;
    bool refuse_isolated_mode_locked_(const char* operation) const noexcept;
    bool prepare_impl_(double sample_rate, int max_block_size,
                       const PrepareLifecycleObserver* lifecycle_observer);
    // Build one routed-executor snapshot for compile_, defining the live-value
    // resolver set (gain / plugin slot / custom process / custom transport / load
    // measurer / plugin latency / plugin params) ONCE. compile_ builds two
    // snapshots — the serial (parallel_safe=false) and the parallel-safe
    // (parallel_safe=true) path — and both go through here, so the resolvers can
    // never drift between them. The plugin-metadata resolvers read
    // prepared_plugin_meta_, never the live PluginSlot, so a swap-time recompile
    // makes no live metadata call. Called from compile_ (caller holds
    // graph_mutation_mutex_); load resolution takes node_load_mu_ internally.
    bool build_routing_snapshot_locked_(CompiledGraph& cg, bool parallel_safe,
                                        std::vector<PluginBindingContext>& plugin_ctx,
                                        std::vector<CustomBindingContext>& custom_ctx,
                                        format::GraphRuntimeSnapshot& out);
    std::shared_ptr<const void> live_snapshot_handle_locked_() const noexcept;
    // Shared preflight (generated-graph limits + audio-rate automation
    // event-capacity gate) for prepare() and prepare_swap(). PURE — mutates no
    // live state. Caller holds graph_mutation_mutex_. Returns false (logged) on
    // any rejection.
    bool preflight_locked_(int max_block_size);
    // Reinit-free-swap predicate (PRE-compile half). True iff a live topology
    // swap to the current nodes_/connections_ needs NO plugin/custom re-init and
    // carries no per-snapshot mutable state a fresh snapshot would glitch: same
    // sr/block; unchanged custom registry; anticipation off both sides; no
    // MidiOutput in either the candidate or live snapshot; no smoothed sparse-
    // automation edge; identical node set + plugin/custom instance identity; every
    // resolved plugin node has a cached-metadata entry. Ingress-only MIDI is
    // eligible because a stable MidiInput shares its mailbox and consumed-sequence
    // state across snapshots.
    // The latency-equality gate is checked POST-compile in prepare_swap(). Pure
    // const read; caller holds the mutation mutex.
    bool snapshot_is_plugin_reinit_free_locked_(const CompiledGraph& old_cg, double sr,
                                                int bs) const;
    // Edit-time plugin parameter list for connection validation. Prefers the
    // prepare-time cache (prepared_plugin_meta_) so a connect during a swap-edit
    // does NOT call the live PluginSlot::parameters() concurrently with process()
    // on that slot; falls back to the live slot for a not-yet-prepared node.
    // Edit-path only (not real-time), so the by-value copy is fine.
    std::vector<HostParamInfo> cached_or_live_params_locked_(const GraphNode& n) const;
    std::unique_ptr<PluginSlot> load_live_swap_plugin_locked_(const PluginInfo& info) const;
    pulp::audio::AudioProcessLoadSnapshot warm_staged_slot_locked_(PluginSlot& slot,
                                                                   NodeId id) const;
    bool node_has_feedback_edge_locked_(NodeId id) const;
    bool node_has_parameter_or_automation_contract_locked_(NodeId id) const;
    bool staged_replacement_relaxes_identity_locked_(NodeId id) const;
    void set_live_swap_diagnostics_locked_(LiveSwapFallbackReason reason, NodeId node,
                                           std::string message);
    SwapResult fail_swap_edit_locked_(LiveSwapFallbackReason reason, NodeId node,
                                      std::string message);
    void cancel_swap_edit_locked_();
    std::vector<audio::AudioProcessLoadSnapshot> staged_node_loads_locked_() const;
    void publish_prepared_stats_locked_(const CompiledGraph& cg);
    static PreparedStats stats_for_snapshot_(const CompiledGraph& cg);
    void clear_prepared_stats_locked_();
    void invalidate_live_locked_();
    static void
    compute_latencies_for_(CompiledGraph& cg, const std::vector<Connection>& connections,
                           const std::unordered_map<NodeId, PreparedPluginMetadata>& plugin_meta);
};

// Drag-add helper.
//
// `add_plugin_node_from_drop` is the host-side companion to
// `pulp::view::PluginManagerPanel::on_row_drag_start`. It attempts to
// load the plugin in the supplied `PluginInfo`; if PluginSlot::load
// returns null (plugin missing on this machine, ABI mismatch, scanner
// gave us a stale path, etc.) it falls back to
// `add_unresolved_plugin_node` so the topology survives a serialize +
// reload pass and the user can resolve the plugin later.
//
// `loaded_out`, if non-null, is set to true when a live PluginSlot
// attached or false when the node landed unresolved — useful for
// driving the drop-target UI (e.g. ghost-vs-solid node rendering).
//
// The function takes the graph by reference; it is the caller's
// responsibility to call `graph.prepare(...)` afterwards before the
// next audio block. We do NOT do that here because real hosts batch
// drops and prepare once at the end of the UI tick.
NodeId add_plugin_node_from_drop(SignalGraph& graph, const PluginInfo& info,
                                 bool* loaded_out = nullptr);

// Live-swap admission decision: whether a live plugin-instance swap can proceed
// without risking an xrun, plus a stable reason for diagnostics.
struct LiveSwapAdmission {
    bool admit = false;
    const char* reason = "no history";
};

// Decide whether a live plugin-instance swap is admissible under the current audio
// load. CONSERVATIVE (deny on uncertainty): if the whole-graph OR any staged node has
// fewer than min_callbacks of measured history, deny with "no history" — an unmeasured
// path could xrun and the eager-silence fallback is the safe outcome. Otherwise admit
// iff max(graph.load, graph.last_load) + the sum over staged nodes of
// max(node.load, node.last_load) (the fade's added second-render cost) is within
// headroom_threshold. Pure — no graph state, so it is unit-testable in isolation.
LiveSwapAdmission
evaluate_live_swap_admission(const audio::AudioProcessLoadSnapshot& graph,
                             const std::vector<audio::AudioProcessLoadSnapshot>& staged_nodes,
                             float headroom_threshold, std::uint64_t min_callbacks);

// Explicitly registers the closed framework-owned v1 scalar cohort. There are
// no process-global registries or static-initializer side effects.
bool register_builtin_sample_region_types(SignalGraph& graph);
bool register_builtin_sample_region_types(SignalGraph::PreparedTopologyEdit& edit);

} // namespace pulp::host
