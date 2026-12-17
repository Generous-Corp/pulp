# Grouped executables for this manifest (pulp_add_test_group in
# tools/cmake/PulpTestSuite.cmake): each member keeps its own registration
# and properties; only the binary behind them is shared. Members are grouped
# by the compile line they already had: pulp::audio, the pulp::host +
# pulp::format + pulp::graph line (C++23; pulp::audio, pulp::runtime,
# pulp::signal and pulp::state add nothing to it), pulp::format alone,
# pulp::timebase, pulp::graph alone and pulp::view. A suite stays on its own
# when it needs its own process or compile line: the RT allocation probes
# (harness/rt_allocation_probe.cpp), the heritage shipping gates (compiles the
# PulpSampler implementation with its test hooks), signal-graph-audio-parity
# (compiles audio_signal_generators.cpp against the analysis lib), and
# sample-heritage-record-commit (a pulp::audio + pulp::audio-analysis line no
# non-probe sibling shares).
pulp_add_test_group(pulp-test-group-sampler-audio LIBRARIES pulp::audio)
pulp_add_test_group(pulp-test-group-sampler-host-graph
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio pulp::runtime
              pulp::signal pulp::state pulp::audio-analysis)
pulp_add_test_group(pulp-test-group-sampler-format LIBRARIES pulp::format)
pulp_add_test_group(pulp-test-group-sampler-timebase LIBRARIES pulp::timebase)
pulp_add_test_group(pulp-test-group-sampler-graph-runtime LIBRARIES pulp::graph)
pulp_add_test_group(pulp-test-group-sampler-view LIBRARIES pulp::view)

pulp_add_test_suite(pulp-test-triggered-take
    SOURCES test_triggered_take.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    include("${PULP_ROOT_DIR}/test/support/PulpHeaderWeight.cmake")
    pulp_add_header_weight_test(pulp-triggered-take-header-weight
        HEADER pulp/audio/triggered_take.hpp
        USAGE pulp::audio
        FORBID "choc/|pulp/(view|render|canvas|host)/|CoreAudio/|filesystem"
        MAX_LINES 50000)
endif()

# Sampler/looper transport quantization helper. Schedules block-relative
# offsets for immediate, beat, bar, grid, and host-loop boundaries from
# ProcessContext.
pulp_add_test_suite(pulp-test-transport-quantizer GROUP pulp-test-group-sampler-format
    LIBRARIES pulp::format)
pulp_add_test_suite(pulp-test-timebase GROUP pulp-test-group-sampler-timebase
    LIBRARIES pulp::timebase TIMEOUT 60)
pulp_add_test_suite(pulp-test-timebase-continuous GROUP pulp-test-group-sampler-timebase
    LIBRARIES pulp::timebase TIMEOUT 60)
pulp_add_test_suite(pulp-test-timebase-tempo-map-capability
    SOURCES test_timebase_tempo_map_capability.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::timebase
    TIMEOUT 60)
pulp_add_test_suite(pulp-test-timebase-groove-kernels
    SOURCES test_timebase_groove_kernels.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::timebase pulp::playback pulp::timeline
    TIMEOUT 60)
pulp_add_test_suite(pulp-test-timebase-ratchet GROUP pulp-test-group-sampler-timebase
    LIBRARIES pulp::timebase TIMEOUT 60)

# Sample asset drop target adapter over cheap extension classification.
pulp_add_test_suite(pulp-test-sample-asset-drop-target GROUP pulp-test-group-sampler-view
    LIBRARIES pulp::view)

# Additive process-block contract for graph/offline/sampler runtime paths.
pulp_add_test_suite(pulp-test-process-block GROUP pulp-test-group-sampler-format
    LIBRARIES pulp::format)

# Release-safe no-allocation probes for graph/event/sampler DSP hot paths.
pulp_add_test_suite(pulp-test-dsp-runtime-no-alloc
    SOURCES test_dsp_runtime_no_alloc.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::format pulp::audio pulp::graph pulp::midi pulp::state pulp::signal)

# Deterministic multi-block offline rendering over HeadlessHost.
pulp_add_test_suite(pulp-test-offline-render-host GROUP pulp-test-group-sampler-format
    LIBRARIES pulp::format)

# Fixed-capacity authored rhythm projection over the shared tick domain.
pulp_add_test_suite(pulp-test-timebase-trigger-grid GROUP pulp-test-group-sampler-timebase
    LIBRARIES pulp::timebase TIMEOUT 60)

# Portable host/runtime matrix for automation, buses, events, state, latency, and offline bounce.
pulp_add_test_suite(pulp-test-host-runtime-matrix GROUP pulp-test-group-sampler-format
    LIBRARIES pulp::format)

# Offline bounce-to-sample policy and sample-slot publication.
pulp_add_test_suite(pulp-test-offline-sample-bounce GROUP pulp-test-group-sampler-format
    LIBRARIES pulp::format)

# Backend-neutral waveform GPU/static-layer planning over WaveformOverview data.
pulp_add_test_suite(pulp-test-waveform-gpu-primitives GROUP pulp-test-group-sampler-view
    LIBRARIES pulp::view)

# Backend-neutral waveform GPU render/upload/cache lifecycle orchestration.
pulp_add_test_suite(pulp-test-waveform-gpu-render-controller GROUP pulp-test-group-sampler-view
    LIBRARIES pulp::view)

# Concrete CPU/headless consumer for waveform render-controller lifecycle decisions.
pulp_add_test_suite(pulp-test-waveform-headless-render-backend GROUP pulp-test-group-sampler-view
    LIBRARIES pulp::view)

# Machine-checkable RT-safety labels for sampler/looper hot paths and off-thread helpers.
pulp_add_test_suite(pulp-test-sampler-rt-safety-contract GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Resident, manually-pumped, and prepared-page transport must remain
# bit-identical across callback partitions, preload/page boundaries, seeks,
# direction changes, reset, and channel mapping.
pulp_add_test_suite(pulp-test-sampler-stream-parity
    SOURCES test_sampler_stream_parity.cpp
            test_sampler_page_transport_parity.cpp
            support/sampler_parity.cpp
            support/sample_page_transport_parity.cpp
            harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sampler-loop-oracle GROUP pulp-test-group-sampler-audio
    SOURCES test_sampler_loop_oracle.cpp
            support/sampler_loop_parity.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sampler-loop-cursor-parity GROUP pulp-test-group-sampler-audio
    SOURCES test_sampler_loop_cursor_parity.cpp
            support/sampler_loop_parity.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sampler-paged-loop-oracle GROUP pulp-test-group-sampler-audio
    SOURCES test_sampler_paged_loop_oracle.cpp
            support/sampler_paged_loop_parity.cpp
            support/sampler_loop_parity.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-stream-service
    SOURCES test_sample_stream_service.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-stream-async-service
    SOURCES test_sample_stream_async_service.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio
    TIMEOUT 30)
pulp_add_test_suite(pulp-test-sample-stream-decode-pool
    SOURCES test_sample_stream_decode_pool.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio
    TIMEOUT 30)
pulp_add_test_suite(pulp-test-sample-stream-voice-reader
    SOURCES test_sample_stream_voice_reader.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-stream-loop-voice-reader
    SOURCES test_sample_stream_loop_voice_reader.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-sinc-kernel
    SOURCES test_sample_sinc_kernel.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-asset GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-bank GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-memory-governor GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-heritage
    SOURCES test_sample_heritage.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio pulp::audio-analysis)
pulp_add_test_suite(pulp-test-sample-heritage-json GROUP pulp-test-group-sampler-audio
    SOURCES test_sample_heritage_json.cpp
            test_sample_heritage_runtime_state_json.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-heritage-pitch
    SOURCES test_sample_heritage_pitch.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-heritage-live-cyclic
    SOURCES test_sample_heritage_live_cyclic.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-heritage-record-commit
    SOURCES test_sample_heritage_record_commit.cpp
    LIBRARIES pulp::audio pulp::audio-analysis)
include("${PROJECT_SOURCE_DIR}/examples/PulpSampler/pulp_sampler_sources.cmake")
# ── ctest label ordering (load-bearing) ────────────────────────────────────
# The required PR/merge_group gate excludes relative-timing tests by LABEL
# (`ctest -LE "…|performance|quality-lab"`). The Pulp Catch discovery wrapper
# preserves every label in these lists, including the gate-exclusion labels
# used by pull-request validation.
# A wall-clock CPU-budget assertion measures the sanitizer's instrumentation
# overhead rather than the shipping code, so the budget halves of these gates
# stand down on an instrumented build. Everything else in the binary — the
# correctness and resource-bound assertions — still runs, so the sanitizer lanes
# keep their coverage of these paths. Mirrors the same signal in
# timeline_tests.cmake.
set(PULP_HERITAGE_GATES_SANITIZED OFF)
if(PULP_SANITIZER OR CMAKE_CXX_FLAGS MATCHES "(^|[ ;])-fsanitize")
    set(PULP_HERITAGE_GATES_SANITIZED ON)
endif()
pulp_add_test_suite(pulp-test-sample-heritage-shipping-gates
    SOURCES test_sample_heritage_shipping_gates.cpp
            ${PROJECT_SOURCE_DIR}/examples/PulpSampler/test_pulp_sampler_heritage_render_clock.cpp
            ${PULP_SAMPLER_IMPLEMENTATION}
    LIBRARIES pulp::format pulp::audio pulp::signal pulp::audio-analysis
    INCLUDE_DIRS ${PROJECT_SOURCE_DIR}/examples/PulpSampler
                 ${PROJECT_SOURCE_DIR}/test/harness
    COMPILE_DEFINITIONS PULP_SAMPLER_TEST_HOOKS=1
        $<$<BOOL:${PULP_HERITAGE_GATES_SANITIZED}>:PULP_TEST_WITH_SANITIZER=1>
    TEST_SPEC "[shipping-gate]~[g1]~[performance],[heritage][typed][pitch][polyphony],[heritage][typed][mip],[heritage][typed][pitch][stream][mip],[heritage][typed][failure],[heritage][latency]"
    LABELS "quality-lab;audio;sampler;heritage;shipping-gate"
    TIMEOUT 30)
# The two registrations below run the same instrumented binary as the suite
# above, so they need the same budget. pulp_add_test_suite scales TIMEOUT for
# its own registration only; a literal here would leave these two cases at the
# uninstrumented budget while their sibling gets the scaled one.
pulp_scaled_test_timeout(_pulp_heritage_variant_timeout 30)
catch_discover_tests(pulp-test-sample-heritage-shipping-gates
    TEST_SPEC "[shipping-gate][g1]"
    TEST_PREFIX "heritage-g1::"
    PROPERTIES
        TIMEOUT "${_pulp_heritage_variant_timeout}"
    LABELS "audio;sampler;heritage;heritage-g1;shipping-gate")
catch_discover_tests(pulp-test-sample-heritage-shipping-gates
    TEST_SPEC "[shipping-gate][performance]"
    TEST_PREFIX "heritage-performance::"
    PROPERTIES
        RUN_SERIAL TRUE
        TIMEOUT "${_pulp_heritage_variant_timeout}"
    LABELS "quality-lab;performance;audio;sampler;heritage;shipping-gate")
include("${CMAKE_CURRENT_LIST_DIR}/heritage_calibration_tests.cmake")
pulp_add_test_suite(pulp-test-sample-starvation-envelope
    SOURCES test_sample_starvation_envelope.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)
# Sibling drift check for the core-runtime RT-safety contract registry
# (lock-free primitives, automation queue, graph walk, Processor entry).
pulp_add_test_suite(pulp-test-core-runtime-rt-safety-contract GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# The canonical GraphRuntimeExecutor gain output must match SignalGraph
# bit-for-bit (regression baseline for the host-graph-on-executor seam).
pulp_add_test_suite(pulp-test-graph-executor-parity GROUP pulp-test-group-sampler-host-graph
    LIBRARIES pulp::host pulp::format pulp::graph)
# Off-RT scratch-slot buffer-assignment layout + reuse.
pulp_add_test_suite(pulp-test-graph-runtime-buffer-assignment GROUP pulp-test-group-sampler-graph-runtime
    LIBRARIES pulp::graph)
# Off-RT levelization (parallel-schedule levels) for static multicore.
pulp_add_test_suite(pulp-test-graph-runtime-levelization GROUP pulp-test-group-sampler-graph-runtime
    LIBRARIES pulp::graph)
# Persistent fork-join worker pool for the levelized parallel executor.
pulp_add_test_suite(pulp-test-graph-runtime-worker-pool
    SOURCES test_graph_runtime_worker_pool.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::format
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
target_compile_definitions(pulp-test-graph-runtime-worker-pool
    PRIVATE PULP_GRAPH_RUNTIME_WORKER_POOL_TEST_HOOKS=1)
# Executor routing path moves audio between nodes (chain/diamond/feedback/
# multi-output parity vs SignalGraph) and is allocation-free on the RT thread.
pulp_add_test_suite(pulp-test-graph-executor-routing
    SOURCES test_graph_executor_routing.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::host pulp::format pulp::graph
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
# A SignalGraph translated to the executor produces bit-identical output to its
# own walk for the eligible node/connection subset.
pulp_add_test_suite(pulp-test-crossfade-plugin-slot GROUP pulp-test-group-sampler-host-graph
    SOURCES test_crossfade_plugin_slot.cpp
    LIBRARIES pulp::host pulp::signal pulp::audio)
pulp_add_test_suite(pulp-test-live-swap-admission GROUP pulp-test-group-sampler-host-graph
    SOURCES test_live_swap_admission.cpp
    LIBRARIES pulp::host pulp::audio)
pulp_add_test_suite(pulp-test-signal-graph-live-swap-staging GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_live_swap_staging.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio)
# Latency semantics: intentional delay is never compensated, artifact latency
# is compensated only where paths reconverge, multi-output nodes and multiple
# outputs are equalised, and a latency change needs a re-prepare.
pulp_add_test_suite(pulp-test-signal-graph-latency-semantics GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_latency_semantics.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
# Static per-node / per-graph realtime report (declared contracts + measured work).
pulp_add_test_suite(pulp-test-graph-rt-report
    SOURCES test_graph_rt_report.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio)
pulp_add_test_suite(pulp-test-graph-mixer-topology
    LIBRARIES pulp::host
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
target_compile_definitions(pulp-test-graph-mixer-topology
    PRIVATE PULP_GRAPH_RUNTIME_WORKER_POOL_TEST_HOOKS=1)

pulp_add_test_suite(pulp-test-signal-graph-executor-parity
    SOURCES test_signal_graph_executor_parity.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::host pulp::format pulp::graph
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
pulp_add_test_suite(pulp-test-signal-graph-mixer-parallel
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio
    TEST_SPEC "~[bench]"
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
target_compile_definitions(pulp-test-signal-graph-mixer-parallel
    PRIVATE PULP_GRAPH_RUNTIME_WORKER_POOL_TEST_HOOKS=1
    PULP_TEST_MIXER_GRAPH="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/mixer-routing.pulpgraph")
pulp_test_data(pulp-test-signal-graph-mixer-parallel
    PATHS test/fixtures/mixer-routing.pulpgraph)
catch_discover_tests(pulp-test-signal-graph-mixer-parallel
    TEST_SPEC "[bench]"
    TEST_PREFIX "bench::"
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool
    LABELS bench)
# SignalGraph's multi-path routing renders an arithmetic oracle bit-exactly on
# the legacy walk, the routed serial path, and the routed parallel path, and the
# paths stay independent across block partitionings and an aborted swap edit.
# audio_signal_generators.cpp is compiled directly rather than linking
# pulp-audio-test-support: that library is defined in app_audio_host_tests.cmake,
# which test/CMakeLists.txt includes AFTER this manifest.
pulp_add_test_suite(pulp-test-signal-graph-audio-parity
    SOURCES test_signal_graph_audio_parity.cpp support/audio_signal_generators.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio pulp::audio-analysis
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
# Offline-equals-online: OfflineSignalGraphHost renders a deterministic graph at
# different block partitionings and the harness proves block-partitioning
# invariance (with a declared-exemption path for block-size-dependent nodes).
pulp_add_test_suite(pulp-test-signal-graph-offline-parity
    SOURCES test_signal_graph_offline_parity.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)
# End-to-end public-API modular-instrument workflow: ProcessorNode, MIDI,
# modulation, state, prepared topology replacement, and offline rendering.
pulp_add_test_suite(pulp-test-signal-graph-x9-modular-instrument
    SOURCES test_signal_graph_x9_modular_instrument.cpp
    LIBRARIES pulp::host pulp::format pulp::graph
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
# PulpSynth consumes graph-delivered parameter events through ParamCursor;
# keep this focused regression independent of the larger X9 workflow fixture.
pulp_add_test_suite(pulp-test-signal-graph-pulpsynth-automation
    SOURCES test_signal_graph_pulpsynth_automation.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)
# A SignalGraph baked into one shippable Processor (BakedGraphProcessor) drives a
# frozen plan through the SAME GraphRuntimeExecutor::process_routed as the live
# graph, so its output is bit-identical for the lowerable subset; non-lowerable
# graphs are refused loudly.
pulp_add_test_suite(pulp-test-baked-codec GROUP pulp-test-group-sampler-host-graph
    SOURCES test_baked_codec.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio pulp::runtime)
pulp_test_data(pulp-test-baked-codec
    PATHS test/fixtures/sample-region-compat/bake/legacy-v1.pulpbake)
pulp_add_test_suite(pulp-test-baked-graph-processor-parity
    SOURCES test_baked_graph_processor_parity.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::runtime)
# Parallel SignalGraph plugin bindings must not share fallback MIDI/parameter
# scratch when the routed executor runs same-level Plugin nodes concurrently.
pulp_add_test_suite(pulp-test-signal-graph-parallel-plugin-scratch GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_parallel_plugin_scratch.cpp
    LIBRARIES pulp::host pulp::format pulp::graph
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
# Host-facing coverage for the parallel executor's break-even threshold wiring.
pulp_add_test_suite(pulp-test-signal-graph-parallel-cost GROUP pulp-test-group-sampler-host-graph
    LIBRARIES pulp::host pulp::format pulp::graph
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
# Differential routing parity: random audio-only DAGs driven through both
# SignalGraph (oracle) and the routed executor must agree, fuzzing the gather /
# fan-in / scratch-reuse / feedback paths the fixed shapes above only sample.
pulp_add_test_suite(pulp-test-graph-routing-differential-parity GROUP pulp-test-group-sampler-host-graph
    SOURCES test_graph_routing_differential_parity.cpp
    LIBRARIES pulp::host pulp::format pulp::graph
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
# Pins the single connection-classification surface (classify): every host
# Connection variant maps to one runtime lane, so the routed gather and the
# reference-walk bucketer can never drift apart.
pulp_add_test_suite(pulp-test-connection-classify GROUP pulp-test-group-sampler-host-graph
    SOURCES test_connection_classify.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)
# Anticipative-rendering safety contract: the static eligibility analysis must
# exclude every live-input / feedback / sidechain-dependent node and propagate
# those exclusions downstream, so no unsafe subgraph is ever rendered ahead.
pulp_add_test_suite(pulp-test-anticipation-eligibility GROUP pulp-test-group-sampler-host-graph
    SOURCES test_anticipation_eligibility.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)
# The eligible interior + boundary edges carved out for anticipative rendering:
# live sinks stay out of the interior, every interior->outside edge is a splice
# point, and a live-only graph yields nothing worth anticipating.
pulp_add_test_suite(pulp-test-anticipation-partition GROUP pulp-test-group-sampler-host-graph
    SOURCES test_anticipation_partition.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)
# The renderable sub-graph carved from a partition: interior nodes + internal
# edges + one synthesized AudioOutput sink whose input ports carry the distinct
# boundary outputs, with a fresh non-colliding id.
pulp_add_test_suite(pulp-test-anticipation-subgraph GROUP pulp-test-group-sampler-host-graph
    SOURCES test_anticipation_subgraph.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)
# Render-path proof: the extracted sub-graph, driven through the real executor,
# reproduces the full graph's boundary signals with each captured port on its own
# output channel (the guard the structural extraction tests cannot give).
pulp_add_test_suite(pulp-test-anticipation-subgraph-render GROUP pulp-test-group-sampler-host-graph
    SOURCES test_anticipation_subgraph_render.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)
# Render-ahead lane: pre-render the eligible sub-graph into a ring off the audio
# thread and consume pre-rendered blocks on it — consumed output matches a
# synchronous render, underruns cleanly, allocates nothing on consume, and the
# producer/consumer pair is race-free.
pulp_add_test_suite(pulp-test-anticipation-lane
    SOURCES test_anticipation_lane.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio)
# Acceptance: anticipation wired into SignalGraph::process — the pre-rendered
# interior splice is bit-identical to the canonical interior-live render, and the
# interior is advanced exactly once per block (by the producer pump), never twice.
pulp_add_test_suite(pulp-test-signal-graph-anticipation GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_anticipation.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio)
# 2.2a no-silence-swap contract: compile_() runs race-free against a live
# process() (TSan). Proves compile_() never mutates state the audio thread reads —
# the invariant the compile-first prepared-swap (2.2b) is built on.
pulp_add_test_suite(pulp-test-signal-graph-prepared-swap GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_prepared_swap.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio)
# 2.2b prerequisite (H2): compile_()/routing read cached plugin metadata, never
# the live PluginSlot — a CountingSlot asserts zero metadata calls after prepare()
# + a compile-vs-process race check on a plugin-bearing graph.
pulp_add_test_suite(pulp-test-signal-graph-metadata-cache GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_metadata_cache.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio)
# Per-node live-DSP telemetry wired through SignalGraph: default-off, per-node
# recording on the reference walk, live toggle without recompile, no audio-path alloc.
pulp_add_test_suite(pulp-test-live-dsp-telemetry-graph
    SOURCES test_live_dsp_telemetry_graph.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio pulp::runtime)
# 2.2b: the no-silence LIVE swap — begin_swap_edit/prepare_swap publishes a
# reinit-free gain-graph edit with no silent block under a concurrent render, and
# rejects non-reinit-free edits (SR change / removed node / anticipation) as
# NeedsEagerPrepare.
pulp_add_test_suite(pulp-test-signal-graph-prepared-swap-live GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_prepared_swap_live.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio)
# Feed-forward PDC delay history survives a gap-free structural edit in the
# legacy walk and both routed execution domains. A 97-sample delay rendered in
# 64-frame blocks catches cursor resets that block-aligned fixtures would miss.
pulp_add_test_suite(pulp-test-signal-graph-pdc-swap-continuity GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_pdc_swap_continuity.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)
# Transport plumbing for SignalGraph::process: the transport-aware overload is
# bit-identical for transport-inert routed nodes, populates the routed block so a
# ProcessorNode consumer receives the host transport / process_mode / render-speed
# hint, and suppresses (and counts) the transport whenever anticipation is active.
pulp_add_test_suite(pulp-test-signal-graph-transport GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_transport.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio pulp::state
    PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool)

# Live plugin-instance swap produces no dropout/xrun and a sample-continuous
# output across the swap block, for every hosted format. CI-runnable mirror of
# the local-only REAPER live-plugin-swap smoke.
pulp_add_test_suite(pulp-test-signal-graph-live-swap-continuity GROUP pulp-test-group-sampler-host-graph
    SOURCES test_signal_graph_live_swap_continuity.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio)

# First sampler/looper storage primitives split by ownership so failures point
# to the actual layer instead of a catch-all primitive bucket.
pulp_add_test_suite(pulp-test-planar-audio-ring-buffer GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-rolling-audio-capture GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-sample-slot-bank-store GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-realtime-sample-recorder GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Resampled generated-audio handoff accounting and split-pull regressions.
pulp_add_test_suite(pulp-test-audio-stream-handoff GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Fixed-latency playout of worker-rendered audio for variable host blocks,
# and the host pull-rate detector it uses.
pulp_add_test_suite(pulp-test-async-block-worker GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Sampler key/pitch/slice mapping policy kept out of renderers and slot storage.
pulp_add_test_suite(pulp-test-sample-key-map GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Undoable sample edit document metadata kept separate from audio storage/import/export.
pulp_add_test_suite(pulp-test-sample-edit-document GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Sample asset import/export policy and platform-neutral drop classification.
pulp_add_test_suite(pulp-test-sample-asset-io GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Prepared sample-pool resolver over existing published sample stores.
pulp_add_test_suite(pulp-test-sample-pool GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Prepared planar page/window storage for streaming sample playback.
pulp_add_test_suite(pulp-test-sample-stream-window GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Sampler zone selection policy for key/velocity ranges, round-robin, slices, and keytracking.
pulp_add_test_suite(pulp-test-sample-zone-map GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Scalar sample voice rendering from sample-pool resolutions.
pulp_add_test_suite(pulp-test-sample-voice-renderer GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Prepared per-voice modulation lane storage for sampler/instrument renderers.
pulp_add_test_suite(pulp-test-voice-modulation-buffer GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# SIMD-backed voice scratch summing for sampler/instrument renderers.
pulp_add_test_suite(pulp-test-voice-sum-mixer GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Pool-backed instrument trigger resolver over sample zones.
pulp_add_test_suite(pulp-test-instrument-runtime GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# AHDSR/ADSR envelope primitive for future sample voices.
pulp_add_test_suite(pulp-test-instrument-envelope GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Prepared voice-slot allocation, stealing, release, and choke-group policy.
pulp_add_test_suite(pulp-test-instrument-voice-allocator GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)
pulp_add_test_suite(pulp-test-unison-voice-stack
    SOURCES test_unison_voice_stack.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)

# Non-owning facade over the existing MIDI and prepared instrument voice owners.
pulp_add_test_suite(pulp-test-voice-runtime-facade
    SOURCES test_voice_runtime_facade.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)

# Loop metadata validation and off-RT loop candidate analysis.
pulp_add_test_suite(pulp-test-loop-analysis GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Built-in onset detection and slice-map analysis primitives.
pulp_add_test_suite(pulp-test-onset-slice-analysis GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# SuperFlux onset detection: the streaming novelty function, the offline
# detector, vibrato suppression and the slice analyzer's detection option.
# Its own executable: the allocation probe replaces global operator new.
pulp_add_test_suite(pulp-test-superflux-onset
    SOURCES test_superflux_onset.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::audio)

# Analysis provider descriptors, package availability policy, and provenance sidecars.
pulp_add_test_suite(pulp-test-analyzer-provider GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Built-in package-free key/tempo analyzer baseline.
pulp_add_test_suite(pulp-test-built-in-key-tempo-analyzer GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Built-in package-free transient classification baseline.
pulp_add_test_suite(pulp-test-built-in-transient-classifier GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Optional time/pitch processor contract and Signalsmith Stretch package adapter.
pulp_add_test_suite(pulp-test-time-pitch-processor GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Loop reader and renderer primitives, including interpolation, fades, and crossfades.
pulp_add_test_suite(pulp-test-loop-rendering GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)
# PF-2 null test: wrap-crossfade output is bit-exact after hoisting the
# equal-power gains to one per-frame CrossfadePlan.
pulp_add_test_suite(pulp-test-loop-renderer-crossfade-null GROUP pulp-test-group-sampler-audio
    SOURCES test_loop_renderer_crossfade_null.cpp LIBRARIES pulp::audio)

# End-to-end synthetic generated looper harness over core primitives only.
pulp_add_test_suite(pulp-test-sampler-looper-integration GROUP pulp-test-group-sampler-audio
    LIBRARIES pulp::audio)

# Fixed-capacity graph command/event queues for runtime v2 handoff.
pulp_add_test_suite(pulp-test-graph-runtime-queue GROUP pulp-test-group-sampler-graph-runtime
    LIBRARIES pulp::graph)

# Dense graph runtime plan and bounded topology validation for runtime v2.
pulp_add_test_suite(pulp-test-graph-runtime-plan GROUP pulp-test-group-sampler-graph-runtime
    SOURCES test_graph_runtime_plan.cpp
    LIBRARIES pulp::graph)

# Allocation-free single-producer/single-consumer edge probe contract.
pulp_add_test_suite(pulp-test-graph-runtime-probe GROUP pulp-test-group-sampler-graph-runtime
    SOURCES test_graph_runtime_probe.cpp
    LIBRARIES pulp::graph)

if(TARGET pulp-host)
    # Compatibility coverage for legacy host graph-runtime include paths.
    pulp_add_test_suite(pulp-test-graph-runtime-host-compat GROUP pulp-test-group-sampler-host-graph
        SOURCES test_graph_runtime_host_compat.cpp
        LIBRARIES pulp::host)
endif()

# Additive ProcessBlock graph executor/snapshot primitive for runtime v2.
pulp_add_test_suite(pulp-test-graph-runtime-executor GROUP pulp-test-group-sampler-format
    LIBRARIES pulp::format)

# ProcessBlock to legacy Processor::process() adapter for migration compatibility.
pulp_add_test_suite(pulp-test-processor-block-adapter GROUP pulp-test-group-sampler-format
    LIBRARIES pulp::format)

# I2 parity: the same Processor produces identical output standalone (HeadlessHost)
# and as an in-graph ProcessorNode driven through the routed GraphRuntimeExecutor.
pulp_add_test_suite(pulp-test-processor-node-adapter
    SOURCES test_processor_node_adapter.cpp harness/rt_allocation_probe.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)

pulp_add_test_suite(pulp-test-spectral-frame-processor GROUP pulp-test-group-sampler-host-graph
    SOURCES test_spectral_frame_processor.cpp
    LIBRARIES pulp::host pulp::format pulp::signal pulp::graph)

# A generated/native DSP core (C-ABI native_core) reaches a graph through the
# SAME ProcessorNode path as any Processor — no separate generated-DSP runtime.
# Standalone (HeadlessHost) and in-graph (ProcessorNode) output must be bit-exact.
pulp_add_test_suite(pulp-test-generated-dsp-graph-parity GROUP pulp-test-group-sampler-host-graph
    SOURCES test_generated_dsp_graph_parity.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)
# DSPX-03 retained-history policy: exact-key adoption, clear, reseed, and refusal.
# DSPX-09 independent reference examples: allpass oracle, retained-history refusal, and automation validation.
pulp_add_test_suite(pulp-test-dspx09-independent-validation GROUP pulp-test-group-sampler-host-graph
    SOURCES test_dspx09_independent_validation.cpp
    LIBRARIES pulp::host pulp::signal pulp::state)

# DSPX-09 follow-up: executable lifecycle/refusal and typed cross-host projection controls.
pulp_add_test_suite(pulp-test-dspx09-followup GROUP pulp-test-group-sampler-host-graph
    SOURCES test_dspx09_followup.cpp
    LIBRARIES pulp::host pulp::signal pulp::state)

pulp_add_test_suite(pulp-test-retained-history-dspx03 GROUP pulp-test-group-sampler-host-graph
    SOURCES test_retained_history_dspx03.cpp
    LIBRARIES pulp::host pulp::format pulp::graph pulp::audio pulp::audio-analysis)
# Named typed graph ports expose structured, actionable authoring diagnostics.
pulp_add_test_suite(pulp-test-signal-graph-named-ports
    SOURCES test_signal_graph_named_ports.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)
pulp_add_test_suite(pulp-test-signal-graph-subgraph
    SOURCES test_signal_graph_subgraph.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)

# G-3 authored-name identity: normalization, aliasing, semantic fingerprint,
# value-owned diff, and undo controls.
pulp_add_test_suite(pulp-test-graph-identity
    SOURCES test_graph_identity.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)

# Value-owned graph edit history (undo/redo over saved-identity documents)
# and the logical-identity document diff behind `pulp graph diff`.
pulp_add_test_suite(pulp-test-graph-history
    SOURCES test_graph_history.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)

# Saved-identity v7: persisted authored node IDs, their validation, and the
# deterministic v6 migration.
pulp_add_test_suite(pulp-test-graph-saved-identity-v7
    SOURCES test_graph_saved_identity_v7.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)

# Graph event connections in the saved-identity v7 document: writer,
# inspection, load-time rebind, diff and history, and subgraph declarations.
pulp_add_test_suite(pulp-test-graph-event-persistence
    SOURCES test_graph_event_persistence.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)

# G-4 authored voice-bank identity: canonical NFC wire encoding, SHA-256
# digest, fixed eight-slot bound, and fail-closed malformed target controls.
pulp_add_test_suite(pulp-test-voice-identity
    SOURCES test_voice_identity.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)

# G-4 public voice-bank binding schema, atomic persistence, and refusal controls.
pulp_add_test_suite(pulp-test-voice-template
    SOURCES test_voice_template.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)

# Fixed-count voice-template declarations: expansion, the v7 document record,
# restore, v6 compatibility, planted refusals, diff and edit history.
pulp_add_test_suite(pulp-test-subgraph-voices
    SOURCES test_subgraph_voices.cpp
    LIBRARIES pulp::host pulp::format pulp::graph)

# Consumer compiled with fast math. The guard implementation itself is compiled
# with the library's strict finite-math options, so this proves the SDK boundary.
pulp_add_test_suite(pulp-test-output-guard-fast-math
    SOURCES test_output_guard_fast_math.cpp
    LIBRARIES pulp::audio)
if(MSVC OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    target_compile_options(pulp-test-output-guard-fast-math PRIVATE /fp:fast)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(pulp-test-output-guard-fast-math PRIVATE -ffast-math)
endif()
