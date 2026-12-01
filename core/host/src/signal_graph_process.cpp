// SignalGraph real-time dispatch and pinned-snapshot process entry points.
// The routed executor and legacy reference walk remain independent backends;
// this file owns only selection, ingress/egress, telemetry, and fail-closed
// fallback policy for an already-published CompiledGraph.

#include "signal_graph_internal.hpp"
#include "spectral_graph_internal.hpp"

#include <pulp/host/signal_graph.hpp>
#include <pulp/host/control_index_nodes.hpp>
#include <pulp/host/signal_graph_execution_snapshot.hpp>
#include <pulp/host/signal_graph_executor_routing.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>
#include <pulp/runtime/log.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>

namespace pulp::host {
namespace {

// Opens a new stream-history epoch after a transport seek. The compiled graph
// and every serial and parallel Custom context carry the activation epoch, and
// they always advance together; stateful Control nodes restart from their
// configured initial state in the same step, whichever entry point saw the
// seek. A template so it can take the private compiled-graph type by deduction.
template <typename CompiledGraph>
void begin_stream_history_epoch(CompiledGraph& graph, std::uint64_t epoch) noexcept {
    graph.graph_event_epoch = epoch;
    for (auto& context : graph.routed.serial.custom_ctx)
        context.graph_event_epoch = epoch;
    for (auto& context : graph.routed.parallel.custom_ctx)
        context.graph_event_epoch = epoch;
    for (const auto& reset_node : graph.control_stream_resets)
        reset_node();
}

} // namespace

ControlProcessResult SignalGraph::process_control_checked(
    audio::BufferView<float>& output, const audio::BufferView<const float>& input,
    const ControlIndexBlock& block, const format::ProcessContext* transport) noexcept {
    const auto refuse = [this](ControlProcessResult result) noexcept {
        control_index_refusals_.fetch_add(1, std::memory_order_relaxed);
        return result;
    };
    auto read_guard = read_snapshot_();
    auto* cg = read_guard.get();
    if (!cg || !cg->control_index_state || !cg->graph_event_lane || cg->trigger_state)
        return refuse(ControlProcessResult::Unbound);
    bool expected = false;
    if (!cg->control_index_busy.compare_exchange_strong(expected, true, std::memory_order_acquire,
                                                        std::memory_order_relaxed))
        return refuse(ControlProcessResult::Busy);
    struct ReleaseBusy {
        std::atomic<bool>& busy;
        ~ReleaseBusy() {
            busy.store(false, std::memory_order_release);
        }
    } release_busy{cg->control_index_busy};
    const auto frames = block.indices.size();
    // A latency-compensated graph prepared while parallel routing was on keeps
    // its parallel execution domain until the next prepare, whatever the live
    // flag now says, so the snapshot's domain is checked as well.
    if (parallel_routing_enabled() || anticipation_enabled() ||
        cg->pdc_execution_domain == PdcExecutionDomain::RoutedParallel)
        return refuse(ControlProcessResult::UnsupportedMode);
    if (frames == 0 || frames > kControlIndexMaxFrames ||
        frames > static_cast<std::size_t>(cg->max_block_size) || output.num_samples() != frames ||
        input.num_samples() != frames || output.num_channels() == 0 || input.num_channels() == 0)
        return refuse(ControlProcessResult::OutOfRange);
    const bool reset = transport && transport->should_reset_stream_history();
    if (cg->graph_event_lane->active())
        return refuse(ControlProcessResult::Busy);
    std::uint64_t expected_epoch = cg->graph_event_epoch;
    std::uint64_t expected_start = cg->graph_event_lane->counters().cursor;
    if (reset) {
        // A negative (pre-roll) position has no place on the unsigned clock.
        if (transport->position_samples < 0)
            return refuse(ControlProcessResult::OutOfRange);
        if (expected_epoch == std::numeric_limits<std::uint64_t>::max())
            return refuse(ControlProcessResult::ClockExhausted);
        ++expected_epoch;
        expected_start = static_cast<std::uint64_t>(transport->position_samples);
    }
    if (block.epoch != expected_epoch)
        return refuse(ControlProcessResult::StaleEpoch);
    if (block.absolute_start != expected_start)
        return refuse(ControlProcessResult::WrongStart);
    if (block.absolute_start > std::numeric_limits<std::uint64_t>::max() - frames)
        return refuse(ControlProcessResult::ClockExhausted);
    if (reset) {
        if (cg->graph_event_lane->reset(expected_epoch, expected_start) !=
            GraphEventResult::Accepted)
            return refuse(ControlProcessResult::StaleEpoch);
        begin_stream_history_epoch(*cg, expected_epoch);
    }
    // Publish the index block only once every admission check has passed, so
    // a refused call leaves the previously admitted block in place.
    auto& state = *cg->control_index_state;
    // The index output is a Control port that can drive a Processor parameter
    // directly, so a non-finite index is published as 0, never forwarded.
    std::transform(block.indices.begin(), block.indices.end(), state.indices.begin(),
                   [](float index) { return std::isfinite(index) ? index : 0.0f; });
    state.frames = frames;
    bool rendered = false;
    process_snapshot_impl(output, input, static_cast<int>(frames), transport, cg, false, nullptr,
                          true, &rendered);
    if (!rendered) {
        // A block the lane never opened was not consumed: the cursor did not
        // move, so the caller may resubmit it at the same absolute start.
        if (cg->graph_event_lane->counters().cursor == expected_start)
            return refuse(ControlProcessResult::Busy);
        output.clear();
        return ControlProcessResult::RenderFailed;
    }
    return ControlProcessResult::Accepted;
}

ControlIndexPosition SignalGraph::control_index_position() const noexcept {
    auto read_guard = read_snapshot_();
    const auto* cg = read_guard.get();
    if (!cg || !cg->control_index_state || !cg->graph_event_lane)
        return {};
    return {true, cg->graph_event_epoch, cg->graph_event_lane->counters().cursor};
}

void SignalGraph::process(audio::BufferView<float>& output,
                          const audio::BufferView<const float>& input, int num_samples) {
    process_impl(output, input, num_samples, /*transport=*/nullptr);
}

void SignalGraph::process(audio::BufferView<float>& output,
                          const audio::BufferView<const float>& input, int num_samples,
                          const format::ProcessContext& transport) {
    process_impl(output, input, num_samples, &transport);
}

void SignalGraph::process_impl(audio::BufferView<float>& output,
                               const audio::BufferView<const float>& input, int num_samples,
                               const format::ProcessContext* transport) {
    if (spectral_mode_.load(std::memory_order_acquire)) {
        process_spectral_(output, input, num_samples, transport);
        return;
    }
    // See runtime::Slot: its reader count and the raw snapshot
    // pointer form one RCU-style lifetime handshake. Slot::ReadGuard is a
    // private nested struct (signal_graph.hpp) so the control-thread snapshot
    // readers can pin the same way.
    auto read_guard = read_snapshot_();
    if (typed_trigger_authoring_.load(std::memory_order_acquire)) {
        // Authoring can unpublish the live generation while retaining the typed
        // marker. Preserve the ordinary null-snapshot fail-closed silence in
        // that window instead of leaving stale output untouched.
        if (!read_guard) {
            process_snapshot_impl(output, input, num_samples, transport, nullptr);
            return;
        }
        // The unchecked entry has no result to report a refusal through, so
        // any refused block is silenced rather than left holding stale audio.
        // process_checked() keeps its untouched-output refusal contract.
        if (process_trigger_snapshot_(output, input, num_samples, transport, read_guard.get()) !=
                TriggerGraphResult::Accepted &&
            num_samples > 0 && output.has_valid_channels()) {
            const auto frames =
                std::min(output.num_samples(), static_cast<std::size_t>(num_samples));
            for (std::size_t c = 0; c < output.num_channels(); ++c)
                std::fill_n(output.channel_ptr(c), frames, 0.0f);
        }
        return;
    }
    process_snapshot_impl(output, input, num_samples, transport, read_guard.get());
}

void SignalGraph::process_snapshot_impl(audio::BufferView<float>& output,
                                        const audio::BufferView<const float>& input,
                                        int num_samples, const format::ProcessContext* transport,
                                        CompiledGraph* cg, bool trigger_admitted,
                                        HostEventResult* host_event_result, bool control_admitted,
                                        bool* control_rendered) {
    pulp::signal::ScopedFlushDenormals flush_denormals;
    if (control_rendered != nullptr)
        *control_rendered = false;
    if (host_event_result != nullptr)
        *host_event_result = HostEventResult::Accepted;
    // Only the controller entry may advance a typed clock. In particular a
    // copied ExecutionSnapshot cannot render even the current generation.
    if (cg && cg->trigger_state && !trigger_admitted)
        return;
    if (cg && cg->control_index_state && !control_admitted) {
        control_index_refusals_.fetch_add(1, std::memory_order_relaxed);
        if (num_samples > 0) {
            for (std::size_t c = 0; c < output.num_channels(); ++c)
                std::fill_n(output.channel_ptr(c),
                            std::min(output.num_samples(), static_cast<std::size_t>(num_samples)),
                            0.0f);
        }
        return;
    }
    // Negative or zero block sizes mean "nothing to do" — return without
    // touching output (a memset with size_t(negative) wraps to a huge size).
    if (num_samples <= 0)
        return;
    if (!cg || num_samples > cg->max_block_size) {
        for (std::size_t c = 0; c < output.num_channels(); ++c)
            std::memset(output.channel_ptr(c), 0, sizeof(float) * static_cast<size_t>(num_samples));
        if (routed_only_execution_owners_.load(std::memory_order_relaxed) != 0)
            routed_only_execution_failures_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (host_event_result != nullptr && cg->trigger_state) {
        *host_event_result = project_host_events_(*cg, cg->host_event_sample_start,
                                                  static_cast<std::size_t>(num_samples));
        if (*host_event_result != HostEventResult::Accepted)
            return;
    }
    struct GraphEventBlockGuard {
        std::shared_ptr<GraphAuthoredEventLane<>> lane;
        bool active = false;
        bool clock_only = false;
        ~GraphEventBlockGuard() {
            if (!active)
                return;
            if (clock_only && (lane->begin_producer_block() != GraphEventResult::Accepted ||
                               lane->begin_consumer_block() != GraphEventResult::Accepted)) {
                lane->abort_block();
                return;
            }
            if (lane->end_block() != GraphEventResult::Accepted)
                lane->abort_block();
        }
    } graph_event_guard{cg->graph_event_lane, false,
                        cg->control_index_state && cg->graph_event_edge.producer == 0};
    if (cg->graph_event_lane) {
        // A host seek/discontinuity retires the old pending ring before the
        // next callback. Keep the event clock in the host's absolute sample
        // domain when the transport supplies one, and advance the activation
        // epoch so borrowed writers from the retired block become stale.
        if (transport && transport->should_reset_stream_history() && !control_admitted) {
            if (transport->position_samples < 0 ||
                cg->graph_event_epoch == std::numeric_limits<std::uint64_t>::max()) {
                for (std::size_t c = 0; c < output.num_channels(); ++c)
                    std::memset(output.channel_ptr(c), 0,
                                sizeof(float) * static_cast<std::size_t>(num_samples));
                return;
            }
            const auto next_epoch = cg->graph_event_epoch + 1;
            const auto reset = cg->graph_event_lane->reset(
                next_epoch, static_cast<std::uint64_t>(transport->position_samples));
            if (reset != GraphEventResult::Accepted) {
                for (std::size_t c = 0; c < output.num_channels(); ++c)
                    std::memset(output.channel_ptr(c), 0,
                                sizeof(float) * static_cast<std::size_t>(num_samples));
                return;
            }
            begin_stream_history_epoch(*cg, next_epoch);
        }
        const auto result = cg->graph_event_lane->begin_block(
            cg->graph_event_epoch, cg->graph_event_lane->counters().cursor,
            static_cast<std::size_t>(num_samples));
        if (result != GraphEventResult::Accepted)
            return;
        graph_event_guard.active = true;
    } else if (transport && transport->should_reset_stream_history()) {
        // A graph with no event lane has no event clock or epoch to advance,
        // but its stateful Control nodes still restart on a seek, so it
        // renders like a fresh graph exactly as a graph with a lane does.
        // A negative reset position is out of range on both paths: the block
        // fails closed as silence and no node is reset.
        if (transport->position_samples < 0) {
            for (std::size_t c = 0; c < output.num_channels(); ++c)
                std::memset(output.channel_ptr(c), 0,
                            sizeof(float) * static_cast<std::size_t>(num_samples));
            return;
        }
        for (const auto& reset_node : cg->control_stream_resets)
            reset_node();
    }
    if (cg->spectral)
        cg->spectral->begin_block();

    SampleRegionExecutionDomain::Admission sample_region_admission;
    // Edge probes are attached and detached concurrently with this block, so
    // load each published pointer exactly once and use only that copy. The
    // pinned snapshot keeps a displaced probe parked until this reader leaves.
    auto* const audio_edge_probe = cg->audio_edge_probe.load();
    auto* const control_edge_probe = cg->control_edge_probe.load();
    auto* const event_edge_probe = cg->event_edge_probe.load();
    // Snapshot-owned instrumentation never survives a transport discontinuity
    // or a switch to a backend that does not observe. The routed serial walk
    // and the levelized parallel walk share one observation and publication
    // point, so switching between them keeps the probe and its clock.
    const bool probe_epoch_broken = (transport && transport->reset_requested) ||
                                    !canonical_executor_routing_enabled() || anticipation_enabled();
    const auto stop_edge_probes = [&]() noexcept {
        if (audio_edge_probe)
            audio_edge_probe->samples.detach();
        if (control_edge_probe)
            control_edge_probe->samples.detach();
        if (event_edge_probe)
            event_edge_probe->samples.detach();
    };
    if (probe_epoch_broken)
        stop_edge_probes();
    if (cg->sample_region_bank) {
        sample_region_admission = cg->sample_region_bank->domain().try_admit(
            cg->sample_region_bank->binding_generation());
        // Contention and stale-snapshot re-entry fail without touching retained
        // state cells. The caller still receives a deterministic silent block.
        if (!sample_region_admission) {
            for (std::size_t c = 0; c < output.num_channels(); ++c)
                std::fill_n(output.channel_ptr(c), num_samples, 0.0f);
            routed_only_execution_failures_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (transport != nullptr && transport->reset_requested)
            cg->sample_region_bank->reset();
    }

    // Bracket the whole block with the graph-level load measurer (RT-safe: begin()/
    // end() are relaxed-atomic timestamps, no alloc/lock). The RAII guard's end()
    // covers every return path below. graph_load() reads this for live-swap admission.
    if (graph_load_)
        graph_load_->begin(num_samples, static_cast<float>(cg->sample_rate));

    // Record one live-DSP telemetry block per process() call, path-agnostic: the
    // routed executor and the legacy walk BOTH time each node into its persistent
    // AudioProcessLoadMeasurer (node_load_) and the whole block into graph_load_.
    // This guard reads those already-populated measurers after the block and pushes
    // a single fixed-slot record — so per-node p50/p95/p99 + jitter + over-budget
    // attribution work on every execution path with no per-node hook in either the
    // executor or the walk. Declared BEFORE graph_load_end_guard so it destructs
    // AFTER it (reverse order): graph_load_->end() has stamped this block's graph
    // elapsed by the time this runs. Inactive at one-branch cost when telemetry is
    // off; the record path is allocation-free (pre-sized scratch + drop-on-full ring).
    struct TelemetryRecordGuard {
        CompiledGraph* cg;
        audio::AudioProcessLoadMeasurer* graph_measurer;
        int num_samples;
        ~TelemetryRecordGuard() {
            auto& store = cg->live_dsp_telemetry;
            if ((!store.enabled() && !cg->spectral) || !store.prepared())
                return;
            std::int64_t* scratch = store.external_record_scratch();
            if (scratch == nullptr)
                return;
            const std::uint32_t n = store.node_count();
            auto diagnostics = store.spectral_scratch();
            for (std::uint32_t i = 0; i < n && i < cg->ordered_runtime.size(); ++i) {
                auto* rt = cg->ordered_runtime[i].runtime;
                auto* m = rt ? rt->load : nullptr;
                scratch[i] = m ? m->last_elapsed_ns() : 0;
                if (i < diagnostics.size()) {
                    diagnostics[i] = {};
                    if (auto* state = cg->spectral->find(cg->ordered_runtime[i].id))
                        diagnostics[i] = {state->id,
                                          state->root,
                                          state->epoch,
                                          state->first_error == SpectralError::None
                                              ? state->sequence
                                              : state->first_error_sequence,
                                          state->errors,
                                          state->first_error_position,
                                          state->origin,
                                          static_cast<std::uint8_t>(state->first_error)};
                }
            }
            const std::int64_t graph_ns = graph_measurer ? graph_measurer->last_elapsed_ns() : 0;
            store.inject_block(std::span<const std::int64_t>(scratch, n), graph_ns,
                               static_cast<std::uint32_t>(num_samples), cg->sample_rate,
                               diagnostics);
        }
    } telemetry_record_guard{cg, graph_load_.get(), num_samples};

    // Per-node timing only when someone reads it (see set_node_load_monitoring()).
    const bool time_nodes =
        node_load_monitoring_.load(std::memory_order_relaxed) || cg->live_dsp_telemetry.enabled();
    executor_.set_node_load_timing(time_nodes);

    struct GraphLoadEndGuard {
        audio::AudioProcessLoadMeasurer* m;
        ~GraphLoadEndGuard() {
            if (m)
                m->end();
        }
    } graph_load_end_guard{graph_load_.get()};

    // Routed dispatch (opt-in): try the levelized PARALLEL executor first (if
    // enabled), then the SERIAL executor, then fall through to the legacy walk.
    // Both routed paths run GraphRuntimeExecutor (which zeroes the output bus and
    // accumulates AudioOutput itself, so a successful routed call returns before
    // the legacy zero+walk below) and SHARE the MIDI mailbox bridge (the MIDI
    // scratch + MidiInput/Output node lists are shared — identical plan). The
    // dispatch stays inside the Slot reader-pin, so `cg` (snapshots, pools, gain
    // atomics) is pinned for the whole call. Output is bit-identical across paths.
    {
        const auto frames32 = static_cast<std::uint32_t>(num_samples);
        const bool has_midi = cg->routed.midi.node_count() > 0;
        const bool has_automation = cg->routed.automation.node_count() > 0;

        // Reused per block: a fresh BusBufferSet initializes all kMaxBuses
        // entries to hold these two.
        pulp::format::BusBufferSet& buses = cg->routed.buses;
        buses.clear();
        const bool buses_ok = buses.add_input("main", input, pulp::format::BusRole::Main) &&
                              buses.add_output("main", output, pulp::format::BusRole::Main);
        if (buses_ok) {
            // Anticipation safety (per-node, not blanket): a transport-sensitive
            // node opts in via GraphNode::transport_sensitive, which seeds
            // AnticipationExclusion::TransportSensitive and so excludes that node
            // (and its downstream cone) from the ahead-rendered interior. Every
            // node that IS ahead-rendered is therefore transport-insensitive by
            // construction and ignores block.transport. So the live transport can
            // stay populated even while anticipation is active: forwarding it is
            // inert for the masked interior, and the transport-sensitive nodes
            // that need it always run live/exterior. (Resolved at compile; the
            // count of nodes forced exterior is in
            // transport_suppressed_for_anticipation().)
            pulp::format::ProcessBlock block;
            block.sample_rate = cg->sample_rate;
            block.frame_count = frames32;
            block.buses = &buses;
            if (transport != nullptr) {
                // Deliver transport + process_mode + render_speed_hint to
                // Processors via *block.transport. block.sample_rate stays sourced
                // from cg (the prepared rate is authoritative). render_speed is left
                // at 1.0: render_speed_hint is a categorical hint that reaches
                // Processors through *block.transport, not a numeric multiplier.
                block.transport = transport;
                block.mode = transport->process_mode;
            }

            // Run one routed path with the shared MIDI mailbox bridge around it.
            // Keep processing failure distinct from setup failure: retrying a
            // plugin that rejected its block would invoke it twice and defeat
            // the fail-closed contract. On setup failure, consumed MIDI
            // sequences are NOT committed so a fallback path can re-consume the
            // same block.
            enum class RoutedDispatchResult : std::uint8_t {
                success,
                setup_failure,
                processing_failure,
            };
            auto dispatch_routed = [&](auto&& run) -> RoutedDispatchResult {
                if (!block.validate())
                    return RoutedDispatchResult::setup_failure;
                reset_plugin_parameter_event_sequences(cg->routed.serial.plugin_ctx);
                reset_plugin_parameter_event_sequences(cg->routed.parallel.plugin_ctx);
                for (auto& processor : cg->routed.processor_parameter_inputs) {
                    processor.pending_seq = 0;
                    auto* queue = cg->routed.automation.events(processor.plan_index);
                    auto runtime_it = cg->runtime.find(processor.id);
                    if (queue == nullptr || runtime_it == cg->runtime.end())
                        continue;
                    queue->clear();
                    const auto pending =
                        append_parameter_mailbox_events_(&runtime_it->second, *queue);
                    processor.pending_seq = pending.exact;
                }
                if (has_midi) {
                    for (auto& mi : cg->routed.midi_inputs) {
                        mi.pending_seq = 0;
                        midi::MidiBuffer* out_buf = cg->routed.midi.out(mi.plan_index);
                        midi::MpeBuffer* out_mpe = cg->routed.midi.mpe_out(mi.plan_index);
                        if (out_buf == nullptr)
                            continue;
                        clear_midi_block(*out_buf);
                        if (out_mpe != nullptr)
                            out_mpe->clear();
                        cg->routed.midi.set_out_incomplete(mi.plan_index, false);
                        auto rt_it = cg->runtime.find(mi.id);
                        if (rt_it == cg->runtime.end() || !rt_it->second.midi_input_mailbox) {
                            continue;
                        }
                        const auto& injected = rt_it->second.midi_input_mailbox->published.read();
                        const auto sequence_seen =
                            rt_it->second.midi_input_mailbox->sequence_seen.load(
                                std::memory_order_relaxed);
                        if (injected.sequence != 0 && injected.sequence != sequence_seen) {
                            const bool midi_ok = injected.copy_to_midi(*out_buf);
                            const bool mpe_ok =
                                out_mpe == nullptr || midi::copy_mpe_block(injected.mpe, *out_mpe);
                            cg->routed.midi.set_out_incomplete(mi.plan_index, !(midi_ok && mpe_ok));
                            mi.pending_seq = injected.sequence;
                        }
                    }
                }
                const auto result = run();
                if (!result.ok()) {
                    return result.error ==
                                   format::GraphRuntimeExecutorErrorCode::NodeProcessorFailed
                               ? RoutedDispatchResult::processing_failure
                               : RoutedDispatchResult::setup_failure;
                }
                commit_plugin_parameter_event_sequences(cg->routed.serial.plugin_ctx);
                commit_plugin_parameter_event_sequences(cg->routed.parallel.plugin_ctx);
                for (const auto& processor : cg->routed.processor_parameter_inputs) {
                    if (processor.pending_seq == 0)
                        continue;
                    auto runtime_it = cg->runtime.find(processor.id);
                    if (runtime_it != cg->runtime.end() &&
                        runtime_it->second.exact_parameter_input_mailbox) {
                        runtime_it->second.exact_parameter_input_mailbox->sequence_seen.store(
                            processor.pending_seq, std::memory_order_relaxed);
                    }
                }
                if (has_midi) {
                    for (const auto& mi : cg->routed.midi_inputs) {
                        if (mi.pending_seq == 0)
                            continue;
                        auto rt_it = cg->runtime.find(mi.id);
                        if (rt_it != cg->runtime.end() && rt_it->second.midi_input_mailbox) {
                            rt_it->second.midi_input_mailbox->sequence_seen.store(
                                mi.pending_seq, std::memory_order_relaxed);
                        }
                    }
                    for (const auto& mo : cg->routed.midi_outputs) {
                        midi::MidiBuffer* in_buf = cg->routed.midi.in(mo.plan_index);
                        auto rt_it = cg->runtime.find(mo.id);
                        if (in_buf == nullptr || rt_it == cg->runtime.end() ||
                            !rt_it->second.midi_output_mailbox) {
                            continue;
                        }
                        const auto* in_mpe = cg->routed.midi.mpe_in(mo.plan_index);
                        if (in_mpe != nullptr) {
                            cg->midi_publish_scratch.set_from_midi(
                                *in_buf, *in_mpe, 0, cg->routed.midi.in_incomplete(mo.plan_index));
                        } else {
                            cg->midi_publish_scratch.set_from_midi(
                                *in_buf, 0, cg->routed.midi.in_incomplete(mo.plan_index));
                        }
                        if (cg->midi_publish_scratch.has_payload() &&
                            !rt_it->second.midi_output_mailbox->pending.try_push(
                                cg->midi_publish_scratch)) {
                            rt_it->second.midi_output_mailbox->incomplete.store(
                                true, std::memory_order_relaxed);
                        }
                    }
                }
                return RoutedDispatchResult::success;
            };

            // worker_pool_.running() is a plain flag read here; it is safe without
            // a drain handshake only because running_ is flipped false exactly
            // once, by ~GraphRuntimeWorkerPool, when no audio-thread reader exists
            // (see the compile_ start invariant). Each dispatch is idempotent: it
            // re-clears the MIDI ingress buffers and does not commit consumed
            // sequences until run() succeeds. Setup failures can therefore be
            // retried safely; a node processing failure is terminal and is never
            // re-rendered by another path.
            // Anticipative rendering (tried first): the lane has pre-rendered the
            // interior off the audio thread. Consume one block, fill the interior
            // boundary-source output slots with it (or zero them on an underrun /
            // block-size mismatch — NEVER re-run the interior, whose plugin state
            // the producer owns), then run the routed walk with the interior masked
            // so only the exterior runs live. Uses the serial routed snapshot.
            if (!cg->trigger_state && anticipation_enabled_.load(std::memory_order_relaxed) &&
                cg->anticipation.valid &&
                cg->anticipation.lane.output_channels() == cg->anticipation.prefill.size()) {
                // STRUCTURALLY TERMINAL once anticipation is valid: the interior's
                // plugin state is advanced solely by the producer (pump_anticipation),
                // so the live path must NEVER run the interior — not via a fallback,
                // and not even when the pool can't fit the block. The fits() check is
                // INSIDE the branch (not an entry gate) precisely so a future change
                // that made it false could not let control fall through to the
                // parallel/legacy paths below, which would run the masked interior
                // live and double-advance producer-owned state. Worst case here is a
                // silent block, never a double-render.
                auto dispatch = RoutedDispatchResult::setup_failure;
                if (cg->routed.serial.pool.fits(cg->routed.serial.snapshot, frames32)) {
                    const bool size_ok = frames32 == static_cast<std::uint32_t>(
                                                         cg->anticipation.lane.block_frames());
                    bool hit = false;
                    if (size_ok) {
                        pulp::audio::BufferView<float> cap(cg->anticipation.consume_ptrs.data(),
                                                           cg->anticipation.consume_ptrs.size(),
                                                           frames32);
                        hit = cg->anticipation.lane.consume(cap);
                    }
                    for (const auto& pf : cg->anticipation.prefill) {
                        float* dst = cg->routed.serial.pool.slot_data(pf.slot);
                        if (dst == nullptr)
                            continue;
                        if (hit) {
                            std::copy_n(cg->anticipation.consume_ptrs[pf.out_channel], num_samples,
                                        dst);
                        } else {
                            std::fill_n(dst, num_samples, 0.0f);
                        }
                    }
                    dispatch = dispatch_routed([&] {
                        return executor_.process_routed(
                            block, cg->routed.serial.snapshot, cg->routed.serial.pool,
                            has_midi ? &cg->routed.midi : nullptr,
                            has_automation ? &cg->routed.automation : nullptr, {}, {}, {}, {},
                            cg->anticipation.skip_mask);
                    });
                }
                if (dispatch == RoutedDispatchResult::processing_failure) {
                    routed_only_execution_failures_.fetch_add(1, std::memory_order_relaxed);
                }
                if (dispatch != RoutedDispatchResult::success) {
                    for (std::size_t c = 0; c < output.num_channels(); ++c) {
                        std::memset(output.channel_ptr(c), 0,
                                    sizeof(float) * static_cast<std::size_t>(num_samples));
                    }
                }
                return;
            }

            // Reached only when anticipation is NOT valid (the branch above is
            // terminal whenever it is) — REQUIRED for safety: the parallel and
            // legacy paths run every node, including any interior the producer
            // owns, so they must never execute while anticipation is active.
            // Observability for a SILENT degradation the parity test cannot see:
            // when a routed path is ELIGIBLE (enabled + a valid routed snapshot +
            // the pool fits) but setup fails, control may fall through to the
            // legacy walk. A processing failure is terminal: retrying the same
            // block would invoke a rejecting plugin twice and undermine the
            // fail-closed output contract. Because the walk is BOTH the oracle
            // and the setup fallback, an eligible graph that stopped routing
            // would otherwise be invisible. Flag setup fallbacks: count them
            // (relaxed, RT-safe) and warn in debug builds. A normal fallback
            // (routing disabled, ineligible, or build failure → routed.serial.valid
            // false) does NOT set this, so the counter isolates the should-have-routed
            // case.
            bool routed_eligible_dispatch_failed = false;

            const bool use_parallel =
                !cg->trigger_state &&
                (cg->pdc_execution_domain == PdcExecutionDomain::RoutedParallel ||
                 (cg->pdc_execution_domain == PdcExecutionDomain::Dynamic &&
                  parallel_routing_enabled_.load(std::memory_order_relaxed)));
            const bool use_serial =
                cg->trigger_state || !cg->processors.empty() ||
                cg->pdc_execution_domain == PdcExecutionDomain::RoutedSerial ||
                (cg->pdc_execution_domain == PdcExecutionDomain::Dynamic &&
                 canonical_executor_routing_enabled_.load(std::memory_order_relaxed));

            if (use_parallel && cg->routed.parallel.valid && worker_pool_.running() &&
                cg->routed.parallel.pool.fits(cg->routed.parallel.snapshot, frames32)) {
                // Probe indices resolve on the serial plan; attach refuses a
                // parallel plan that names the edge differently.
                format::GraphRuntimeEdgeProbeSet parallel_edge_probes{
                    audio_edge_probe,
                    control_edge_probe,
                    event_edge_probe,
                };
                const auto dispatch = dispatch_routed([&] {
                    return executor_.process_parallel(
                        block, cg->routed.parallel.snapshot, cg->routed.parallel.levelization,
                        cg->routed.parallel.pool, worker_pool_,
                        has_midi ? &cg->routed.midi : nullptr,
                        has_automation ? &cg->routed.automation : nullptr, {}, {}, {}, {},
                        &parallel_edge_probes);
                });
                if (dispatch == RoutedDispatchResult::success) {
                    if (control_rendered != nullptr)
                        *control_rendered = true;
                    return;
                }
                if (dispatch == RoutedDispatchResult::processing_failure) {
                    output.clear();
                    routed_only_execution_failures_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                routed_eligible_dispatch_failed = true; // setup failed; safe to retry
                // A retry on another backend would observe and clock this block
                // a second time, so the probes stop instead.
                stop_edge_probes();
            }

            if (use_serial && cg->routed.serial.valid &&
                cg->routed.serial.pool.fits(cg->routed.serial.snapshot, frames32)) {
                format::GraphRuntimeEdgeProbeSet edge_probes{
                    audio_edge_probe,
                    control_edge_probe,
                    event_edge_probe,
                };
                const auto dispatch = dispatch_routed([&] {
                    return executor_.process_routed(
                        block, cg->routed.serial.snapshot, cg->routed.serial.pool,
                        has_midi ? &cg->routed.midi : nullptr,
                        has_automation ? &cg->routed.automation : nullptr, {}, {}, {}, {}, {},
                        audio_edge_probe, &edge_probes);
                });
                if (dispatch == RoutedDispatchResult::success) {
                    if (control_rendered != nullptr)
                        *control_rendered = true;
                    return;
                }
                if (dispatch == RoutedDispatchResult::processing_failure) {
                    output.clear();
                    routed_only_execution_failures_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                routed_eligible_dispatch_failed = true; // setup failed; safe to retry
            }

            if (cg->spectral) {
                output.clear();
                routed_only_execution_failures_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (routed_eligible_dispatch_failed &&
                routed_only_execution_owners_.load(std::memory_order_relaxed) == 0) {
                const std::uint64_t prev =
                    routed_walk_fallbacks_.fetch_add(1, std::memory_order_relaxed);
                (void)prev;
#ifndef NDEBUG
                // Warn ONCE per graph (the counter carries the full tally) — the
                // log path is not RT-safe, so don't repeat it every block.
                if (prev == 0) {
                    runtime::log_warn(
                        "SignalGraph: routed dispatch failed for an eligible graph; "
                        "falling back to the legacy walk (see routed_walk_fallbacks())");
                }
#endif
            }
        }
        // Any setup failure / disabled path falls through to the legacy walk.
    }

    // Authored Processor nodes have only the routed ProcessBlock binding. Never
    // reinterpret one as the unresolved-plugin pass-through used by the legacy
    // reference walk; a routed failure is a fail-closed silent block.
    if (cg->trigger_state || !cg->processors.empty()) {
        output.clear();
        routed_only_execution_failures_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    if (routed_only_execution_owners_.load(std::memory_order_relaxed) != 0) {
        output.clear();
        routed_only_execution_failures_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // No routed path took this block — run the legacy serial reference walk,
    // the hand-maintained bit-exact oracle/fallback (see
    // signal_graph_reference_walk.cpp).
    run_reference_walk_(output, input, num_samples, cg, time_nodes);
    // The reference walk reads the same snapshot-owned index block through the
    // Control index callback, so a checked Control block it renders is a
    // rendered block, bit-identical to the serial routed backend.
    if (control_rendered != nullptr)
        *control_rendered = true;
}

void SignalGraph::ExecutionSnapshot::process(audio::BufferView<float>& output,
                                             const audio::BufferView<const float>& input,
                                             int num_samples) const noexcept {
    if (owner_ == nullptr || snapshot_ == nullptr || snapshot_->spectral) {
        if (num_samples > 0)
            output.clear();
        return;
    }
    owner_->process_snapshot_impl(output, input, num_samples, nullptr, snapshot_.get());
}

void SignalGraph::ExecutionSnapshot::process(
    audio::BufferView<float>& output, const audio::BufferView<const float>& input, int num_samples,
    const format::ProcessContext& transport) const noexcept {
    if (owner_ == nullptr || snapshot_ == nullptr || snapshot_->spectral) {
        if (num_samples > 0)
            output.clear();
        return;
    }
    owner_->process_snapshot_impl(output, input, num_samples, &transport, snapshot_.get());
}

} // namespace pulp::host
