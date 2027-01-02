"""Declarative registry for the installed agent capability contract."""
from __future__ import annotations

from typing import Any

from agent_capability_catalog_foundations import EXPORTS as FOUNDATION_EXPORTS
from agent_capability_catalog_performance import EXPORTS as PERFORMANCE_EXPORTS
from agent_capability_catalog_signal import EXPORTS as SIGNAL_EXPORTS
from agent_capability_catalog_timing import EXPORTS as TIMING_EXPORTS

REVIEWED_MINIMAL_TARGETS = {
    'pulp/audio/buffer.hpp': 'Pulp::audio',
    "pulp/audio/output_guard.hpp": "Pulp::audio",
    'pulp/host/trigger_graph.hpp': 'Pulp::host',
    'pulp/host/signal_graph_executor_routing.hpp': 'Pulp::host',
    'pulp/host/spectral_graph.hpp': 'Pulp::host',
    'pulp/audio/live_dsp_telemetry.hpp': 'Pulp::audio',
    "pulp/signal/spectral_frame_codec.hpp": "Pulp::signal",
    "pulp/audio/impulse_response.hpp": "Pulp::audio",
    "pulp/audio/format_registry.hpp": "Pulp::audio",
    "pulp/audio/audio_file.hpp": "Pulp::audio",
    "pulp/audio/audio_facts.hpp": "Pulp::audio",
    "pulp/audio/render_gate.hpp": "Pulp::audio",
    "pulp/signal/parametric_eq.hpp": "Pulp::signal",
    "pulp/signal/processing_switch_crossfade.hpp": "Pulp::signal",
    "pulp/signal/smoothed_value.hpp": "Pulp::signal",
    "pulp/signal/indexed_control.hpp": "Pulp::signal",
    "pulp/signal/control_math.hpp": "Pulp::signal",
    "pulp/signal/chorus.hpp": "Pulp::signal",
    "pulp/signal/phaser.hpp": "Pulp::signal",
    "pulp/signal/reverb.hpp": "Pulp::signal",
    "pulp/host/signal_graph_authoring.hpp": "Pulp::host",
    "pulp/host/signal_graph.hpp": "Pulp::host",
    "pulp/host/signal_graph_runtime.hpp": "Pulp::host",
    "pulp/host/signal_graph_prepared_topology_edit.hpp": "Pulp::host",
    "pulp/host/custom_node_type.hpp": "Pulp::host",
    "pulp/host/tempo_param_binding.hpp": "Pulp::host",
    "pulp/host/control_index_nodes.hpp": "Pulp::host",
    "pulp/host/custom_node_events.hpp": "Pulp::host",
    "pulp/host/custom_node_oversampling.hpp": "Pulp::host",
    "pulp/host/sample_region_authoring.hpp": "Pulp::host",
    "pulp/host/sample_region_proof.hpp": "Pulp::host",
    "pulp/host/sample_region_parameters.hpp": "Pulp::host",
    "pulp/host/catalog_descriptor.hpp": "Pulp::host",

    "pulp/format/processor.hpp": "Pulp::format",
    "pulp/format/output_guard_processor.hpp": "Pulp::format-core",
    "pulp/format/processor_node_adapter.hpp": "Pulp::format",
    "pulp/audio/instrument_voice_allocator.hpp": "Pulp::audio",
    "pulp/audio/midi_voice_modulation_adapter.hpp": "Pulp::audio",
    "pulp/audio/onset_detector.hpp": "Pulp::audio",
    "pulp/audio/triggered_take.hpp": "Pulp::audio",
    "pulp/audio/unison_voice_stack.hpp": "Pulp::audio",
    "pulp/audio/voice_modulation_sources.hpp": "Pulp::audio",
    "pulp/audio/voice_runtime_facade.hpp": "Pulp::audio",
    "pulp/audio/performance_gesture.hpp": "Pulp::audio",
    "pulp/audio/performance_gesture_adapter.hpp": "Pulp::audio",
    "pulp/audio/wavetable_authoring.hpp": "Pulp::audio",
    "pulp/midi/arpeggiator.hpp": "Pulp::midi",
    "pulp/midi/held_pitch_transpose.hpp": "Pulp::midi",
    "pulp/midi/parameter_write.hpp": "Pulp::midi",
    "pulp/midi/ump_sysex7_reassembler.hpp": "Pulp::midi",
    "pulp/midi/raw_midi_parser.hpp": "Pulp::midi",
    "pulp/midi/sysex_dump.hpp": "Pulp::midi",
    "pulp/midi/controller_utility_kernels.hpp": "Pulp::midi",
    "pulp/midi/mpe_voice_tracker.hpp": "Pulp::midi",
    "pulp/midi/note_utility_kernels.hpp": "Pulp::midi",
    "pulp/midi/routing_utility_kernels.hpp": "Pulp::midi",
    "pulp/midi/chord_memory.hpp": "Pulp::midi",
    "pulp/midi/humanize.hpp": "Pulp::midi",
    "pulp/midi/latch.hpp": "Pulp::midi",
    "pulp/midi/note_delay.hpp": "Pulp::midi",
    "pulp/midi/note_repeat.hpp": "Pulp::midi",
    "pulp/midi/step_player.hpp": "Pulp::midi",
    "pulp/midi/strum.hpp": "Pulp::midi",
    "pulp/music/chord.hpp": "Pulp::music",
    "pulp/music/harmony.hpp": "Pulp::music",
    "pulp/music/markov.hpp": "Pulp::music",
    "pulp/music/music.hpp": "Pulp::music",
    "pulp/music/pitch.hpp": "Pulp::music",
    "pulp/music/pattern.hpp": "Pulp::music",
    "pulp/music/pattern_development.hpp": "Pulp::music",
    "pulp/music/rhythm_relationship.hpp": "Pulp::music",
    "pulp/music/spelling.hpp": "Pulp::music",
    "pulp/music/voicing.hpp": "Pulp::music",
    "pulp/playback/program.hpp": "Pulp::playback",
    "pulp/sequence/host_transport_projector.hpp": "Pulp::sequence",
    "pulp/timebase/groove_timing_reach.hpp": "Pulp::timebase",
    "pulp/timeline/compile_context.hpp": "Pulp::timeline",
    "pulp/timeline/model.hpp": "Pulp::timeline",
    "pulp/timeline/note_modifier.hpp": "Pulp::timeline",
    "pulp/signal/saturator.hpp": "Pulp::signal",
    "pulp/signal/analysis_frontends.hpp": "Pulp::signal",
    "pulp/signal/additive_bank.hpp": "Pulp::signal",
    "pulp/signal/spectral_feature_frontends.hpp": "Pulp::signal",
    "pulp/signal/audio_matrix_mixer.hpp": "Pulp::signal",
    "pulp/signal/breakpoint_envelope.hpp": "Pulp::signal",
    "pulp/signal/beat_repeat_kernel.hpp": "Pulp::signal",
    "pulp/signal/commuted_string_excitation.hpp": "Pulp::signal",
    "pulp/signal/cross_feedback_multitap_delay.hpp": "Pulp::signal",
    "pulp/signal/de_esser.hpp": "Pulp::signal",
    "pulp/signal/dither.hpp": "Pulp::signal",
    "pulp/signal/dust.hpp": "Pulp::signal",
    "pulp/signal/dynamic_eq.hpp": "Pulp::signal",
    "pulp/signal/dynamics_contract.hpp": "Pulp::signal",
    "pulp/signal/explicit_q_resonator_bank.hpp": "Pulp::signal",
    "pulp/signal/expander.hpp": "Pulp::signal",
    "pulp/signal/auto_ducked_send.hpp": "Pulp::signal",
    "pulp/signal/early_reflections.hpp": "Pulp::signal",
    "pulp/signal/comb_filter.hpp": "Pulp::signal",
    "pulp/signal/filter_morph.hpp": "Pulp::signal",
    "pulp/signal/formant_filter_bank.hpp": "Pulp::signal",
    "pulp/signal/graphic_eq.hpp": "Pulp::signal",
    "pulp/signal/tilt_eq.hpp": "Pulp::signal",
    "pulp/signal/parallel_dynamics.hpp": "Pulp::signal",
    "pulp/signal/transfer_curve.hpp": "Pulp::signal",
    "pulp/signal/diffusion_network.hpp": "Pulp::signal",
    "pulp/signal/spectral_cross_synthesis.hpp": "Pulp::signal",
    "pulp/signal/fm_operator_engine.hpp": "Pulp::signal",
    "pulp/signal/two_pole_resonator.hpp": "Pulp::signal",
    "pulp/signal/fir_design.hpp": "Pulp::signal",
    "pulp/signal/fractional_delay.hpp": "Pulp::signal",
    "pulp/signal/tempo_delay_wrapper.hpp": "Pulp::signal",
    "pulp/signal/freeze_hold.hpp": "Pulp::signal",
    "pulp/signal/headphone_crossfeed.hpp": "Pulp::signal",
    "pulp/signal/lfo.hpp": "Pulp::signal",
    "pulp/signal/lfo_sampling.hpp": "Pulp::signal",
    "pulp/signal/lfsr.hpp": "Pulp::signal",
    "pulp/signal/linkwitz_riley.hpp": "Pulp::signal",
    "pulp/signal/mid_side.hpp": "Pulp::signal",
    "pulp/signal/modulation_curve.hpp": "Pulp::signal",
    "pulp/signal/multi_channel_meter.hpp": "Pulp::signal",
    "pulp/signal/sub_oscillator.hpp": "Pulp::signal",
    "pulp/signal/blit_oscillator.hpp": "Pulp::signal",
    "pulp/signal/nlms_adaptive_filter.hpp": "Pulp::signal",
    "pulp/signal/noise_tilt.hpp": "Pulp::signal",
    "pulp/signal/nonlinear_shaping.hpp": "Pulp::signal",
    "pulp/signal/nway_crossfade.hpp": "Pulp::signal",
    "pulp/signal/path_latency_aligner.hpp": "Pulp::signal",
    "pulp/signal/path_switcher.hpp": "Pulp::signal",
    "pulp/signal/particle_collision_exciter.hpp": "Pulp::signal",
    "pulp/signal/particle_percussion_voice.hpp": "Pulp::signal",
    "pulp/signal/drum/tom.hpp": "Pulp::signal",
    "pulp/signal/rise_fall_generator.hpp": "Pulp::signal",
    "pulp/signal/reed_waveguide_loop.hpp": "Pulp::signal",
    "pulp/signal/scope_capture.hpp": "Pulp::signal",
    "pulp/signal/six_band_eq.hpp": "Pulp::signal",
    "pulp/signal/source_filter_analysis.hpp": "Pulp::signal",
    "pulp/signal/spectrum_trace.hpp": "Pulp::signal",
    "pulp/signal/spectral_delay_matrix.hpp": "Pulp::signal",
    "pulp/signal/spectral_band_mask.hpp": "Pulp::signal",
    "pulp/signal/spectral_mask_processor.hpp": "Pulp::signal",
    "pulp/signal/spectral_gate_blur.hpp": "Pulp::signal",
    "pulp/signal/spectral_morph.hpp": "Pulp::signal",
    "pulp/signal/sos_cascade.hpp": "Pulp::signal",
    "pulp/signal/supersaw.hpp": "Pulp::signal",
    "pulp/signal/true_peak_limiter.hpp": "Pulp::signal",
    "pulp/signal/transient_designer.hpp": "Pulp::signal",
    "pulp/signal/unit_delay.hpp": "Pulp::signal",
    "pulp/signal/unison.hpp": "Pulp::signal",
    "pulp/signal/velvet_noise.hpp": "Pulp::signal",
    "pulp/signal/wavetable.hpp": "Pulp::signal",
    "pulp/signal/waveguide_junction.hpp": "Pulp::signal",
    "pulp/signal/waveguide_line.hpp": "Pulp::signal",
    "pulp/signal/waveguide_reflection_filter.hpp": "Pulp::signal",
    "pulp/signal/waveguide_reed_exciter.hpp": "Pulp::signal",
    "pulp/signal/fft_backend.hpp": "Pulp::signal-fft-backend",
    "pulp/signal/modal_spec.hpp": "Pulp::signal-modal-spec",
    "pulp/signal/mirrored_history_buffer.hpp": "Pulp::signal",
    "pulp/signal/osc/minblep.hpp": "Pulp::signal",
    "pulp/signal/windowing.hpp": "Pulp::signal",
    "pulp/timebase/quantize.hpp": "Pulp::timebase",
    "pulp/timebase/tick.hpp": "Pulp::timebase",
    "pulp/timebase/beat_division.hpp": "Pulp::timebase",
    "pulp/timebase/coordinate_random.hpp": "Pulp::timebase",
    "pulp/timebase/grid_projection.hpp": "Pulp::timebase",
    "pulp/timebase/groove_kernel.hpp": "Pulp::timebase",
    "pulp/timebase/inline_groove_projector.hpp": "Pulp::timebase",
    "pulp/timebase/ratchet.hpp": "Pulp::timebase",
    "pulp/timebase/trigger_grid.hpp": "Pulp::timebase",
    "pulp/timebase/compiled_tempo_map.hpp": "Pulp::timebase",
}

EXPORTS = [
    *FOUNDATION_EXPORTS,
    *TIMING_EXPORTS,
    *PERFORMANCE_EXPORTS,
    *SIGNAL_EXPORTS,
]

# Reviewed public signal APIs that intentionally remain outside the legacy
# generator-facing vocabulary compatibility projection.
LEGACY_SIGNAL_VOCABULARY_EXCLUSIONS = {
    "pulp/signal/waveset_transformer.hpp",
}

# Public headers can leave the frozen legacy bucket only through one of these
# explicit reviewed classifications or a capability binding above.
REVIEWED_HEADERS: list[dict[str, Any]] = [
    {
        "include": "pulp/audio/audio_facts.hpp",
        "fingerprint": "sha256:1de396e5756f5684e5dc043cb423f27b148bf1a85d5231c49463eed2eb485c77",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Measures decoded audio offline for render validation.",
    },
    {
        "include": "pulp/audio/render_gate.hpp",
        "fingerprint": "sha256:d5f5aebaa6fdc168529e9227dd6e1f955574bdccecacb36acbd250653bae0162",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Evaluates render rules against an offline audio facts snapshot.",
    },
    {
        "include": "pulp/signal/karplus_strong.hpp",
        "fingerprint": "sha256:340dcafb3826fe82ac55b407367bc47591290f3bfeeb43803f143fda4746354c",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Existing physical string primitive; static and modulated delay taps account for read-before-write timing without replacing the lossless tuning allpass or damping filters.",
    },
    {
        "include": "pulp/signal/drum/cymbal.hpp",
        "fingerprint": "sha256:4f5077d5b460ca48112c127bc792b70a7250e0f7be8cb500b8ca02aee5511036",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Existing drum catalog comb voice; delay taps account for the read-before-write sample while retaining damping and excitation paths. No new authoring capability.",
    },
    {
        "include": "pulp/signal/drum/snare.hpp",
        "fingerprint": "sha256:adf7756a7d24551046732046a10a120d854574ca8facbdbebabbf97e43c44204",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Existing drum catalog voice implementation; zero layer levels clear their envelope while positive level updates preserve the current strike. No new authoring capability.",
    },
    {
        "include": "pulp/audio/device.hpp",
        "fingerprint": "sha256:8c5c6e35694dad1eb8687271ba52fb00d54e3fec2966fec9c369418e940824bd",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Audio device enumeration and callback contract used by standalone hosts. The callback carries an optional host time with a validity flag that stays false on devices without one; no separate installed agent capability.",
    },
    {
        'include': 'pulp/signal/phase_vocoder.hpp',
        'fingerprint': 'sha256:e286f2a279451d28f020d98a9d04c344305436bb62d1704ae8378e39fb9e7b81',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Offline mono FFT stretch and pitch primitive; allocating buffer transforms with finite phase history and exact bypass, not an installed agent capability.',
    },
    {
        "include": "pulp/signal/tape_machine_components.hpp",
        "fingerprint": "sha256:124473981fdd4bc990c6474cc5d1fc28a3d6edfa0d9ea79c933279d806d0d64e",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Tape processing components with prepared recursive state; finite audio history is preserved at the EQ input boundary.",
    },
    {
        'include': 'pulp/signal/osc/wt_lofi.hpp',
        'fingerprint': 'sha256:537c3b59e2d7cd5acc4c828150581aecf0c3bedafd47883a7b834bc7158ff3eb',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Low-level wavetable playback with caller-supplied tables and prepared reconstruction storage; no separate installed agent capability binding.',
    },
    {
        'include': 'pulp/signal/pitched_feedback_delay.hpp',
        'fingerprint': 'sha256:466619552673703a8ecb665c58b8efaaedc57f0920b4c093604ebe1ae9b15219',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Prepared feedback delay infrastructure with bounded ring storage and optional in-loop processing; no independent installed agent capability.',
    },
    {'include': 'pulp/signal/character_delay/primitives.hpp', 'fingerprint': 'sha256:8f6d360cc5ff62363b96182a1bc32fec9f17dd16e6ebc2a2b6369285f94c8851', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Shared delay-loop filter and state primitives; inverse shelves preserve the forward cutoff clamp and invert the prewarped pole without changing sample loops.'},
    {'include': 'pulp/audio/sample_heritage_engine.hpp', 'fingerprint': 'sha256:be05157c7cc2d5d1d48f418e78f80350a96db7376e7ebf3996c359d8365487d1', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Prepared sampler heritage execution and fixed-capacity filter state; processing infrastructure behind the sampler rather than an independent authoring capability.'},
    {'include': 'pulp/audio/sample_heritage_voice_dsp.hpp', 'fingerprint': 'sha256:ce2acce9f6864255ae7d1c3734bd8f69d0e25b184e6eea42f94c39b4d0f3c623', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Typed per-voice heritage block execution with prepared coefficients and fixed filter storage; shared sampler processing infrastructure.'},
    {
        'include': 'pulp/signal/transient_phase_policy.hpp',
        'fingerprint': 'sha256:cd0c79e7d294f06c7c35fdfac4f65f8ccdfca65321d0f383a8d48f824b33837a',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Prepared spectral-flux detector for phase reset control; counts silent analysis frames toward its refractory interval without allocating. No independent generator capability.',
    },
    {
        "include": "pulp/signal/dc_blocker.hpp",
        "fingerprint": "sha256:da3409d6883d50cdf79ac7c55b9d3eb6d78ed3d9f43cdd1a13629227f62745b8",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "One-pole DC removal used by audio processors; a bounded DSP primitive with finite recursive history and no separate installed agent capability.",
    },
    {
        "include": "pulp/signal/frequency_shifter_ssb.hpp",
        "fingerprint": "sha256:fa54920051204da5562dc32c689c8c818df9765afabc76d00de39dfd68e2cd1c",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Hilbert quadrature and single-sideband frequency-shift primitives with prepared delay storage; no separate installed agent capability claim.",
    },
    {
        "include": "pulp/signal/ota_cascade_filter.hpp",
        "fingerprint": "sha256:a31baec757274f5400c713214d0611d96a3fdc00c5247ff5e080aa24aa945e19",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Fixed-storage nonlinear cascade and oversampling engine for analog filter voicings; a shared DSP implementation without a separate installed agent capability.",
    },
    {'include': 'pulp/audio/audio_focus.hpp', 'fingerprint': 'sha256:caaf1e488668a0e65baa2eb6f54775663f8b0f27c48ad47e71a8ea51d4356ce8', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Cross-platform control-thread audio-focus observer registry with atomic current-state reads and bounded subscription lifetime; infrastructure rather than an audio generator capability.'},
    {'include': 'pulp/audio/performance_gesture.hpp', 'fingerprint': 'sha256:22e56bff24ed6c7f9bd2a8c9d1d10edfe72cc41f1b54d9c99d095213d3aa00f7', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Allocation-free normalized physical-performance gesture and deterministic voice variation contract used by plugin, offline, and Forge adapters.'},
    {'include': 'pulp/audio/performance_gesture_adapter.hpp', 'fingerprint': 'sha256:384bc883ce28dbbeb04cda1d9deb56bf914271e0dfaedaac1f4205b78b80cdbc', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Stable control-identity mapping into the shared performance gesture contract; adapter infrastructure, not an independent generator capability.'},
    {'include': 'pulp/audio/external_source.hpp', 'fingerprint': 'sha256:4d6fffeb440abfa7265aab0965da5fed295cfc889436e5498a22886402efc5e0', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Provider-neutral external audio source descriptors, lifecycle, timestamps, and realtime reader seam; application integration infrastructure without a generator capability.'},
    {'include': 'pulp/signal/multichannel_phase_coordinator.hpp', 'fingerprint': 'sha256:f6a7e9d251de4201e6f0bae88e9993527ceda039941eb89e1fab54930cafaaa1', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Prepared phase propagation and channel-coherent spectral rotation helper; realtime infrastructure rather than an independent generator capability.'},
    {'include': 'pulp/audio/synthetic_external_source.hpp', 'fingerprint': 'sha256:e68f31aee51f497c7216ef7b2f5516e9182274476c160d4966097e560b2c475c', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Deterministic provider fixture for external audio source conformance tests; no shipped generator capability.'},
    {'include': 'pulp/midi/detail/sysex_bytes.hpp', 'fingerprint': 'sha256:48962f63d4eda0319ab2f323873f7f808eb072b05b9bfa62ca4e0d7d1aa7802f', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Internal byte classification and strict single-frame scanner shared by device output validation and dump inspection.'},
    {'include': 'pulp/midi/sysex_accumulator.hpp', 'fingerprint': 'sha256:2340943679c7aef93d84033719138c54d0e23f063d82ff5c4ca107427deaf12a', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Assembles framed SysEx from live transport bytes, including interleaved realtime and aborted messages.'},
    {'include': 'pulp/host/signal_graph_control.hpp', 'fingerprint': 'sha256:a5ec96c0088ae008f86367e0a94cfc0de42e9e86ab66b3716606dcb9adf89fa4', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Product graph authority over existing typed edits and strict graph-file reload; no independent executor or DSP capability.'},
    {'include': 'pulp/host/graph_file_reload.hpp', 'fingerprint': 'sha256:dac7aa8522f95415a4cfb67d5876c52decdc2e05164c3ee8757da86d7d6d34bc', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Strict catalog-derived graph-file preparation and existing transactional publication; bounded profile with explicit refusals, no alternate executor.'},
    {'include': 'pulp/host/graph_patch.hpp', 'fingerprint': 'sha256:a4010e1e7a7505296458636379659563322a54c0c6f715b3708d5bb2584cd4cc', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Control-thread catalog-derived graph notation and strict diagnostics transport over existing SignalGraph and restore contracts; bounded profile, not a DSP algorithm or full G2 completion.'},
    {
        'include': 'pulp/host/signal_graph_execution_snapshot.hpp',
        'fingerprint': 'sha256:fb2d9b56aadf50517075a3d915de0685cb9e08ec0be44b1af10d6288b774fbec',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Pinned graph execution handle; refuses isolated proxies before capture. No additional generator capability.',
    },
    {
        'include': 'pulp/host/isolated_plugin_slot.hpp',
        'fingerprint': 'sha256:a3bb9a088ea5c179c217c5d8469dcd748527ff0fd1ade401ca3f2feb82a4fd82',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Opt-in MacClapStereo64V1 hosted worker, bounded lifecycle control and control-thread checkpoint recovery of a terminal graph node; no generator capability or full realtime qualification claim.',
    },
    {
        "include": "pulp/signal/spectrum_analyzer.hpp",
        "fingerprint": "sha256:f9b372d037fc8a698cd4e7d36805422a3bf2037aeaeb2e600ceb6892e6350f58",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Display-side spectrum analysis behind SpectrumView: a lock-free sample "
            "tap for the audio thread plus UI-thread windowed FFT, level modes and "
            "time-based release; analysis for drawing, not a generator capability."
        ),
    },
    {
        "include": "pulp/signal/spectrum_bin_mapping.hpp",
        "fingerprint": "sha256:1e4977f44a6ea834278ee0a9d505e9dca3d0af8c82acc792fab9361b7e00e235",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Maps FFT magnitude bins onto the columns of a log-frequency display "
            "(parabolic interpolation, fractional-edge aggregation); shared by "
            "SpectrumView and EqCurveView, with no generator capability claim."
        ),
    },
    {
        'include': 'pulp/host/plugin_identity.hpp',
        'fingerprint': 'sha256:f5d1fe9c5e8038b5cbb564170a8cb23fe7abb79b0c6009f5f6ec8b0d8b578060',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Host plugin discovery and explicit strict CLAP selection evidence; not a generator capability or graph identity schema.',
    },
    {
        'include': 'pulp/host/plugin_slot.hpp',
        'fingerprint': 'sha256:d6d210e7ea1787a29c5b0b7f338ca36bb8714141316312399f927988ff2fb2c6',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Host plugin discovery and explicit strict CLAP selection evidence; not a generator capability or graph identity schema.',
    },
    {
        'include': 'pulp/host/scanner.hpp',
        'fingerprint': 'sha256:b5b77ead2c07f52b1ad866fb023c28371f6ad9ce150411daaa596abda44924ce',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Host plugin discovery and explicit strict CLAP selection evidence; not a generator capability or graph identity schema.',
    },
    {
        'include': 'pulp/host/graph_event_contract.hpp',
        'fingerprint': 'sha256:3a53fe562cd32a9aeb5dac063f4cdfad3bd5ff309663420a54922cd2f67d3bf6',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Bounded host and graph-authored event lane used by SignalGraph Custom-node callbacks; it is an infrastructure contract, not an independently advertised generator capability.',
    },
    {
        'include': 'pulp/host/signal_graph_subgraph.hpp',
        'fingerprint': 'sha256:1d222ae72266c2ef15eef8a4d1c21f2363ef1492eac76b0e54a50c855936a555',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Control-thread authored subgraph expansion with exact Processor and Custom members, exact Processor parameter binding and an optional declared graph event connection; the bounded G6 runtime is still partial.',
    },
    {
        'include': 'pulp/host/voice_bank_binding.hpp',
        'fingerprint': 'sha256:e6eddfaa7c95f923774b0d4890a16a6dd5e9f387cb318435721d35375b8dd975',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Bounded eight-slot graph voice-bank runtime with a documented sustain contract and a HardCut default or opt-in DrainRetired reset policy; saved activation and paced realtime qualification remain open.',
    },
    {
        'include': 'pulp/host/custom_node_oversampling.hpp',
        'fingerprint': 'sha256:0b6b41116117486d4b2419a71d0025a3f5f6cfc1f6281203656031e69cbd3164',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Derives a custom node\'s declared latency and its oversampler setup from one spec; refuses the minimum-phase kinds whose delay cannot be compensated.',
    },
    {
        'include': 'pulp/audio/buffer.hpp',
        'fingerprint': 'sha256:d783b077cccb2137232cfcf34924a2fada3e356467f7768fce862785fdda977d',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Borrowed audio views and pointer-presence validation; no ownership or allocation-extent guarantee.',
    },
    {
        'include': 'pulp/host/trigger_graph.hpp',
        'fingerprint': 'sha256:f26b6613f55461f4f0d36fe4b2d027b45246b9220f18213b271d17831fbac68a',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Bounded runtime typed trigger transport and framework onset/envelope factories; no complete G-5 or realtime qualification claim.',
    },
    {
        'include': 'pulp/host/signal_graph_executor_routing.hpp',
        'fingerprint': 'sha256:e622cc962a04c4ec16c2941789c544f403f448f9eef91bb2dafef676f7a43b1f',
        'disposition': 'infrastructure',
        'capability_keys': [],
        'rationale': 'Existing executor lowering infrastructure with graph-owned opaque spectral resolver; no public native spectral-stage registration or notation capability.',
    },
    {'include': 'pulp/host/spectral_graph.hpp', 'fingerprint': 'sha256:79671d5f9f092329bd1992091ff7def390ce342890a8fcf4ab00f8fd411a3da1', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Runtime-only typed spectral ports; notation and complete qualification remain PARTIAL.'},

    {'include': 'pulp/midi/synthesiser.hpp', 'fingerprint': 'sha256:2611124e14f31cf1481b9605e99d6bdff7c46fe751073ff1922b01e73e97522c', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Polyphonic voice allocator used by instrument processors; reviewed when panic() was added. Not a generator-facing capability.'},
    {'include': 'pulp/midi/panic.hpp', 'fingerprint': 'sha256:5de1b463081d7a2bb4c01c83886bc2b341d54b492c43259dace4a944b67e5495', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Pure MIDI 1.0 panic message generation and held-note offs used by processors and adapters; not a generator-facing capability.'},
    {'include': 'pulp/audio/audio_device_manager.hpp', 'fingerprint': 'sha256:affdc69a4cd096da5abe3cb8d74acc1f40b7cbcd65e2d6a9d0bc866821db36c1', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Application-level audio and MIDI device manager: persistence, enabled-input reconnection and hotplug policy used by hosts; not a generator-facing capability.'},
    {'include': 'pulp/audio/output_device_session.hpp', 'fingerprint': 'sha256:b1535a471e5e3531a8bacb5fa55ffb109190dda2f340982d143d6ee53aa878fa', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Host-side output device session: keeps one output device open on the system default or a named device across unplug and replug; application plumbing, not a generator-facing capability.'},
    {'include': 'pulp/audio/pcm_capabilities.hpp', 'fingerprint': 'sha256:d52260fa3447b8c4b48ca1a52e2113cf9c6a3b37b73f2ec0e7ebd43da78d6ed3', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Pure conversion of driver-reported PCM ranges into DeviceInfo lists for the ALSA backend; not a generator-facing capability.'},
    {'include': 'pulp/midi/keyboard_state.hpp', 'fingerprint': 'sha256:34651c7b16a73f0fcc14469e5652039d8350319f4907febad08db449fea8cc34', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Held-key tracker for on-screen keyboards; now also honours All Sound Off and All Notes Off. Not a generator-facing capability.'},
    {'include': 'pulp/midi/device.hpp', 'fingerprint': 'sha256:51381ab1b2e1dda59dbbf80692496030f796bb5fbce165a3b77b7c4a2235b5f1', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'MIDI port interfaces (MidiInput, MidiOutput, MidiSystem), the SysEx framing check, and port identity (MidiPortInfo, resolve_port); platform device I/O, not a generator-facing capability.'},
    {'include': 'pulp/midi/sysex_send_gate.hpp', 'fingerprint': 'sha256:e5e080bf93cb5a8e178f624a591bf0ce458cca03bdb3c03df3de532615183699', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Lock-free bound on queued SysEx sends used by a MIDI output backend; not a generator-facing capability.'},
    {'include': 'pulp/midi/mock_midi_system.hpp', 'fingerprint': 'sha256:c64ffa4ac0e996dd3756a739754ae56968f801248f0b2ef846a6f2914d307223', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Scriptable in-memory MIDI backend for headless tests and hosts; not a generator-facing capability.'},
    {'include': 'pulp/midi/mpe_config_messages.hpp', 'fingerprint': 'sha256:98d399eb90e025b668456f52eb7e940f96e41314b9543a0c1b4943fbea620543', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Allocation-free builders for MPE zone layout and pitch-bend-range messages sent to a device; not a generator-facing capability.'},
    {'include': 'pulp/midi/port_change_watcher.hpp', 'fingerprint': 'sha256:dd44aa22142690a6a679adcce7dbdc386128fa381381268ba3c813d0d95398a0', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Port-list diffing and polling notifier for backends without native hotplug events; not a generator-facing capability.'},
    {'include': 'pulp/midi/sysex_chunk_assembler.hpp', 'fingerprint': 'sha256:01c367d4c8c832ec83ca837901b08da9b4a8195a3caa8d06cc37f03113bc6c08', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Joins driver receive buffers of one long SysEx message for the Windows multimedia backend; not a generator-facing capability.'},
    {'include': 'pulp/midi/clock_chaser.hpp', 'fingerprint': 'sha256:dc0260f2c986ed8fe920a41d34cbf49d5568531a71d172eb0b2468ae79c5a523', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Allocation-free MIDI 1 realtime clock and UMP-System phase/tempo follower. It is a provider adapter over caller-owned transport state and telemetry, not an independent scheduler or generator-facing capability until graph integration is qualified.'},

    {'include': 'pulp/audio/live_dsp_telemetry.hpp', 'fingerprint': 'sha256:17577e193b6c51d5596fe6b556630a8c93732eb185eb7bb71e22c7bf988acfe5', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Coherent bounded diagnostic transport, not a generator DSP capability.'},
    {'include': 'pulp/audio/sample_resource.hpp', 'fingerprint': 'sha256:81d06cdc3dc7db4ce3cde303a2697efccace098ffe9fafcfa81c6761f6b3c1ca', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Background decode and page publication infrastructure. Render reads pin one immutable window without shared ownership or reclamation; owning snapshots remain control-side. This changes no generator capability.'},
    {'include': 'pulp/audio/wav_decoder.hpp', 'fingerprint': 'sha256:be93cd6de97b8892c026130d0000e958895142b741b5f1c0ac03d1cd33aa119e', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Byte-span RIFF/WAVE inspector and decoder for import surfaces; reviewed when interpret_wav_format exposed the fmt interpretation for the layout report. Not a generator-facing capability.'},
    {'include': 'pulp/audio/audio_file_layout.hpp', 'fingerprint': 'sha256:49e06f8a361b5a0bfd310df5d23bc707ae4ad4243386430021ee3d7023c13912', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Developer-tool byte layout report over audio containers (regions, warnings, decoder verdict) behind `pulp audio inspect`; reads headers only. Not a generator-facing capability.'},
    {'include': 'pulp/audio/wave_layout.hpp', 'fingerprint': 'sha256:9edf0909ab697aadaba6dc8dbbbc70a164fa4ecc2e4af5cecfde6aef9ada02ed', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Dependency-free RIFF/WAVE chunk walk and acceptance policy (walk_wave_layout, decide_wave, canonical_wave_header) shared by every WAV reader and the layout report; no generator-facing capability.'},
    {'include': 'pulp/audio/audio_file_layout_json.hpp', 'fingerprint': 'sha256:7c02abb2e23707387db7f67ef4612ee8ee411241e1b16de31908866eea49b1ca', 'disposition': 'infrastructure', 'capability_keys': [], 'rationale': 'Versioned JSON serializer for the layout report (pulp.audio.file_inspect.v1), a CLI/MCP developer surface. Not a generator-facing capability.'},

    {
        "include": "pulp/signal/spectrogram.hpp",
        "fingerprint": "sha256:928fb4ed526f927080f952f5290b7508d79ad4cf2e94aa0c433cdb1a9f20f78f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Spectrogram display math: colour ramps and bin-to-display frequency "
            "axis mapping for the realtime visualization bridge and the offline "
            "audio image renderers. It draws spectra that other capabilities "
            "compute; it is not a generator-facing DSP transform or a graph "
            "contract. The double-precision axis overloads and configurable floor "
            "were added for the offline renderers without changing the float API."
        ),
    },
    {
        "include": "pulp/signal/spectral_frame_codec.hpp",
        "fingerprint": "sha256:43e9fbdc2c1acf08d70523589b8cf25d4a4e98ea531898bfc2978aa5eec72a37",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Offline owned-value spectral stream encoding and strict decoding. This is "
            "persistence infrastructure, not a generator-facing DSP transform, graph "
            "routing contract, Processor serializer, or synthesis capability."
        ),
    },
    {
        "include": "pulp/signal/indexed_control.hpp",
        "fingerprint": "sha256:f0238a4e2e3013e9d409b4e84efa6cf1f5cb78e7a63540dc4e2e6c59422d7c53",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Bounded scalar mapping and caller-indexed table reads support one G-5 "
            "workflow; they do not establish a graph event transport or independent "
            "generator-facing capability contract."
        ),
    },
    {
        "include": "pulp/host/control_index_nodes.hpp",
        "fingerprint": "sha256:bc280ff936706d00c25aebd8da2e1b5b7a27764a40358ff5caaa81c5db858a32",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Graph-owned ControlIndexInput and scalar Control node factories are "
            "host graph infrastructure for the G-5 installed consumer, not an "
            "independently advertised generator capability."
        ),
    },
    {
        "include": "pulp/signal/control_math.hpp",
        "fingerprint": "sha256:04807e619e5252d20b2c1d71a2e0d5704bfa773628ce445ae04ee5ed22d1cd1c",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Finite scalar math and bounded integrator primitives support the G-5 "
            "graph Control nodes; they do not establish an independent "
            "generator-facing capability contract."
        ),
    },
    {
        "include": "pulp/audio/impulse_response.hpp",
        "fingerprint": "sha256:740702d0bf9e54f8584de49999cfcf91c7c9b71c84c355b46a6a686e283bbe69",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Impulse-response loading is host infrastructure consumed by the "
            "convolution and offline-render capabilities; it is not an independently "
            "selected generator-facing capability in the installed contract."
        ),
    },
    {
        "include": "pulp/audio/format_registry.hpp",
        "fingerprint": "sha256:588c6f0cd762c679bde64f0439c0fe7de45577b0da2d52d365ea8e457255257b",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Extension-dispatched decoding, resource ceilings and strict truncation "
            "checks are host infrastructure for sample loading, impulse responses and "
            "timeline rendering."
        ),
    },
    {
        "include": "pulp/audio/mmap_reader.hpp",
        "fingerprint": "sha256:e690b373b06a9a9b87d68702f1c6b31e1bfc2f6c8df565194c325bc38cf71478",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Memory-mapped, snapshot-backed ranged audio file reading is host "
            "infrastructure that sample streaming consumes; it is not an "
            "independently selected generator-facing capability."
        ),
    },
    {
        "include": "pulp/audio/streaming_sample_source_file.hpp",
        "fingerprint": "sha256:2e0b805a65e4e5c0197bb41c9c196214e67dd064b7e07d394bacbf2472ac8f90",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Binding a memory-mapped file to a StreamingSampleSource frame reader "
            "is host infrastructure for sampler playback; it is not an "
            "independently selected generator-facing capability."
        ),
    },
    {
        "include": "pulp/audio/audio_reader.hpp",
        "fingerprint": "sha256:33c68086a43d7c58391f312a37d363aa1401f8cc9ce2e288baf4382f7bd680ac",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Ranged audio file decoding (AudioReader over a path, memory or byte "
            "source, bounded by DecodeLimits) is host infrastructure that sample "
            "streaming and file playback consume; it is not an independently "
            "selected generator-facing capability."
        ),
    },
    {
        "include": "pulp/audio/system_audio_codec.hpp",
        "fingerprint": "sha256:3c3cc0182566ebd1fc4054b0726de8ee995b593c0c95dbdef7268423152fc5c0",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Audio file encoding through the operating system's codecs (AAC, ALAC "
            "and PCM via ExtAudioFile or Media Foundation) is host infrastructure "
            "for export and file writing; it is not an independently selected "
            "generator-facing capability."
        ),
    },
    {
        "include": "pulp/audio/audio_file.hpp",
        "fingerprint": "sha256:8dfd018799b896f762aef1dc8fbe8c8ba5f5a9268b240a90e6f2d28ee352a7fc",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Whole-file audio decoding (read_audio_file with an admission "
            "predicate over the opened reader) is host infrastructure consumed "
            "by sample, impulse-response and offline-render capabilities; it "
            "is not an independently selected generator-facing capability."
        ),
    },
    {
        "include": "pulp/signal/loudness_compensation.hpp",
        "fingerprint": "sha256:cc25f7959641998fdaf14ccc04b3485fdee98191cd8ba01e606a4248dc4d0546",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Spectrum-weighted loudness compensation is a real-time DSP helper that "
            "plugins compose around their own gain policy; it is not an independently "
            "selected generator-facing capability in the installed contract."
        ),
    },
    {
        "include": "pulp/host/signal_graph_authoring.hpp",
        "fingerprint": "sha256:0f505f35215b6fbcc7a9f742b76d0d9f62ccf331d0facfc93c782ec7f4203d02",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "A focused value contract for SignalGraph authoring lineage receipts. "
            "It lets control and importer code validate graph identity/generation "
            "without claiming an installed DSP capability or pulling in the runtime "
            "implementation surface."
        ),
    },
    {
        "include": "pulp/host/catalog_descriptor.hpp",
        "fingerprint": "sha256:1a5a790b3ae48d3992d429c12f35963293577fd49bfd3f7c9a6dec9548d9e539",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Product-neutral catalog descriptor aliases and validates the host-facing "
            "descriptor and export machinery. It is reusable host infrastructure, "
            "while product-specific Forge headers, symbols, and serialization remain "
            "the compatibility authority; it is not an independently advertised "
            "generator-facing capability."
        ),
    },
    {
        "include": "pulp/signal/processing_switch_crossfade.hpp",
        "fingerprint": "sha256:d24a6d343cd8b18da0fc1bcb71c9d090dbdf4ac17f31c6a33714583a32595fde",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The sample schedule for switching a processor between two realisations of "
            "differing latency (warm the incoming one unheard, then a TransitionMixer "
            "EqualPower fade). It is plumbing a processor composes around the "
            "realisations it owns, not a behavior an agent selects on its own."
        ),
    },
    {
        "include": "pulp/audio/workgroup.hpp",
        "fingerprint": "sha256:e696902515507a5a444feb4aa94335fc92b896a894e2e548aa7466221e934f60",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Audio scheduling infrastructure used by the GPU-audio worker; no agent capability entrypoint.",
    },

    {
        "include": "pulp/midi/message.hpp",
        "fingerprint": "sha256:3b3e65207b2467e835cade6fd5ed82d9c22c5ac5515715528cb85dcdf62ee716",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The shared MIDI message value type every format adapter builds and reads. "
            "It underpins the whole midi.* capability family rather than any single "
            "member, so it carries no installed capability claim of its own: a "
            "capability is a behavior, and this is the vocabulary those behaviors are "
            "written in."
        ),
    },
    {
        "include": "pulp/signal/character_delay/reverse.hpp",
        "fingerprint": "sha256:8ffe9c4341a734e18aeae9900554cb042acfc3dd0982b243cde8705067140c91",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Character Delay's internal reverse segmenter, specialized for continuously "
            "slewed window lengths and modulated fractional reads. docs/reference/"
            "reverse-buffer.md records the decision to keep it internal and to expose "
            "ReverseBufferT as the public reverse primitive, so it makes no installed "
            "agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/spectral_frame_engine.hpp",
        "fingerprint": "sha256:652c2aa1bf00f6b2935bbb6b27bdfe3a5466668a596ab6b1d15fa315d0721d91",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The shared STFT analysis and weighted overlap-add engine under the spectral "
            "mask, delay-matrix and pitch/time processors. It is plumbing those capabilities "
            "compose, not a behavior an agent selects on its own: its frame grid, "
            "full-overlap stream start and fixed fft_size + hop latency are promises the "
            "capabilities built on it inherit."
        ),
    },
    {
        "include": "pulp/signal/reverse_buffer.hpp",
        "fingerprint": "sha256:cf64121f3ebd0bf931a60baf60860c8562c3d0dd7c4b2c866da07c38e72e5db8",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Prepared fixed-capacity streaming window reversal with explicit boundary "
            "shaping and a finite tail; it is a bounded buffering primitive intended for "
            "composition inside effects rather than an advertised generator DSP claim. "
            "It has no in-tree consumer today beyond the signal umbrella header."
        ),
    },
    {
        "include": "pulp/signal/rt_work_counter.hpp",
        "fingerprint": "sha256:c4fac5a3b5f1fe62b7ba4f8dcd1fe7e51d2c9a19172280d12a1f87b8ed2a1e1c",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Deterministic per-callback operation counters (FFT executions, counted "
            "transcendental calls, reported per-bin work) that compile to nothing unless "
            "PULP_RT_WORK_COUNTERS is defined. They feed transition-cost test gates and are "
            "measurement plumbing for DSP authors, not an advertised generator capability."
        ),
    },
    {
        "include": "pulp/signal/simd_buffer.hpp",
        "fingerprint": "sha256:7780d3b9a8e734dbacd9b2d7d06c5d07328fe167da4d8d3ea88938c71ae5a973",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "SIMD-width-aligned sample storage and its aligned allocate/free pair, used "
            "for composition inside DSP kernels rather than advertised as a capability of "
            "its own. Its allocator branches per platform because the C11 aligned_alloc "
            "it wraps is unavailable below Android API 28, which is a portability detail "
            "of the primitive and not a change to the surface it presents."
        ),
    },
    {
        "include": "pulp/signal/tempo_delay.hpp",
        "fingerprint": "sha256:3ae02d16e00b3463e563d55be1ee0e7abc79db03173e7e1bae2d024ff3a4c059",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Pure BeatDivision-to-fractional-delay conversion over the compiled tempo "
            "range; it is a bounded conversion primitive intended for composition inside "
            "delay kernels rather than an advertised generator DSP claim. It has no "
            "in-tree consumer today beyond the signal umbrella header."
        ),
    },
    {
        "include": "pulp/audio/buffering_reader.hpp",
        "fingerprint": "sha256:051b0e39daded2b42ffa26e82bb2835546bfea02bd927de687d473b16974529f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Background pre-buffering ring for file playback whose worker the audio "
            "thread wakes through runtime::WakeSignal; streaming infrastructure, not a "
            "generator-facing DSP capability."
        ),
    },
    {
        "include": "pulp/audio/streaming_sample_source.hpp",
        "fingerprint": "sha256:c6545cbfd9556d958a6b3a8768b0c0358e654d228cc99fdb1655ac8b4d4d56f9",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Preloaded-head plus streamed-tail sample source with a background reader "
            "woken by the audio thread; the sampler's disk-streaming infrastructure, "
            "with no generator capability claim of its own."
        ),
    },
    {
        "include": "pulp/audio/audio_boundary_report.hpp",
        "fingerprint": "sha256:c67aa3c67cccb76511675269f39d10ed56012c3dd803a37ef948704ea2202725",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Report of where standalone audio was lost, built from probe and device "
            "readings; a developer diagnosis, not a generator-facing DSP capability."
        ),
    },
    {
        "include": "pulp/audio/async_block_worker.hpp",
        "fingerprint": "sha256:2ba9d6c9c42ee5f623ec69e5ab1c2bef277facec58f56e1ad2354a1e3d598fae",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Fixed-latency playout of worker-rendered audio and timed events for "
            "variable host blocks; threading infrastructure a processor drives from "
            "process(), not a generator-facing DSP capability."
        ),
    },
    {
        "include": "pulp/audio/pull_rate_detector.hpp",
        "fingerprint": "sha256:d6be164e1d3f435ae45c994b0ee9835a873895bf98f87652c515064253925c5f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Detects a host pulling audio faster than real time without declaring an "
            "offline render; a scheduling helper with no DSP or generator claim."
        ),
    },
    {
        "include": "pulp/audio/planar_audio_ring_buffer.hpp",
        "fingerprint": "sha256:3234f8016508d561dee810e774000fc32421aa1c2da4f6ad8f8edc0b4a03acbe",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Lock-free SPSC sample transport and overrun accounting used by realtime "
            "capture paths; it is bounded infrastructure rather than a generator DSP claim."
        ),
    },
    {
        "include": "pulp/audio/buffer_ops.hpp",
        "fingerprint": "sha256:3fbb9aafb8571d0423a6b4aeb7998d7fa0137d87f6772a2f6c52615cf8d17bc3",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Allocation-free buffer helpers a processor uses inside process(): gain, copy, "
            "mix, a one-pass peak/RMS meter, in-place-aware per-sample mapping, and a "
            "constant channel-count dispatch. Authoring infrastructure rather than a "
            "generator DSP claim."
        ),
    },
    {
        "include": "pulp/audio/audio_probe.hpp",
        "fingerprint": "sha256:dfc218a6cd7bee7048c8c543be697165f127ee3d8cb5db99fbc0f23297232a5b",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Optional prepared output-boundary diagnostics and capture plumbing; "
            "it is a reusable observability surface rather than a generator DSP claim."
        ),
    },
    {
        "include": "pulp/signal/freeze_hold.hpp",
        "fingerprint": "sha256:b21def407d140f2a6c2040444d8db02a74e53ff07a794e0a28fa079f1d2af8c7",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Spectral hold stage composed at the head of a frame chain: inside "
            "RealtimePitchTimeProcessor, or as a SpectralMaskProcessor pre-mask stage. "
            "It is a frame-domain building block with its own recall image, not a "
            "standalone generator DSP claim; its engage, timing, pipeline, "
            "snapshot, opt-in per-callback cost modes, and long-hold frequency and "
            "phase-lock contract is covered by test/test_freeze_hold.cpp."
        ),
    },
    {
        "include": "pulp/signal/staged_transition.hpp",
        "fingerprint": "sha256:6578eacace93caba3b14699048a1f16317cba58c02e3985bccf3db85405c0760",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Schedule tracker that spreads bounded transition work over several audio "
            "callbacks; it owns no DSP and composes inside processors such as FreezeHold "
            "rather than being an advertised generator capability."
        ),
    },
    {
        "include": "pulp/signal/freeze_loop_sampler.hpp",
        "fingerprint": "sha256:7b307c26c0a03f7847bed57dd28dc72387a5af36787b1dc0ea96388cbcb33716",
        "disposition": "capability_support",
        "capability_keys": ["signal.beat-repeat-kernel"],
        "rationale": (
            "Single rolling dry-history and immutable exact-capture owner reused by the "
            "beat-repeat kernel; baked fades fit the selected loop length without changing the API."
        ),
    },
    {
        "include": "pulp/signal/wavetable.hpp",
        "fingerprint": "sha256:94e86b5efcbc54989b76312ed5bd270d29bc6d5758e3a240ca3b8ffc4bbecaae",
        "disposition": "capability_support",
        "capability_keys": ["audio.wavetable-authoring"],
        "rationale": (
            "The existing realtime Wavetable consumer and its shared band-ceiling plan are "
            "the installed output boundary for the offline wavetable-authoring capability."
        ),
    },
    {
        "include": "pulp/signal/physical/detail/bowed_string_waveguide_components.hpp",
        "fingerprint": "sha256:7d7475ec9acd3584ae54f08bc95867e463e4fc116be9c73d4422b5721ffb8b9e",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Internal delay and filter components of the bowed-string waveguide.",
    },
    {
        "include": "pulp/signal/detail/audio_range.hpp",
        "fingerprint": "sha256:de70fcaa00f30b7a20c1f8632619635fa774e239f81ae7d6c09cf03ded64ba0b",
        "disposition": "capability_support",
        "capability_keys": ["signal.routing-primitives"],
        "rationale": (
            "Installed byte-range overlap predicates enforce the routing primitives' "
            "aliasing contracts; they are not an independent DSP operation."
        ),
    },
    {
        "include": "pulp/signal/ballistics_filter.hpp",
        "fingerprint": "sha256:cac378cc3b7b0c69765f929d530b292c17743b17ec491fcffcf66b774d350349",
        "disposition": "capability_support",
        "capability_keys": ["signal.dynamics-envelope-contract"],
        "rationale": (
            "Implementation base for the exact EnvelopeFollower contract while retaining "
            "the established legacy ballistics timing convention."
        ),
    },
    *[
        {
            "include": include,
            "fingerprint": fingerprint,
            "disposition": "capability_support",
            "capability_keys": ["signal.dynamics-envelope-contract"],
            "rationale": (
                "Existing dynamics processor adopting the shared exact envelope or canonical "
                "non-negative gain-reduction telemetry contract; its topology is not a new "
                "capability claim in this slice."
            ),
        }
        for include, fingerprint in [
            ("pulp/signal/compressor.hpp", "sha256:f75d915e4d7f6ac4fc70bcef81454146163aa5f647c80b185c563846e84fd8b3"),
            ("pulp/signal/diode_bridge_compressor.hpp", "sha256:2384a18231c9cfcff6b8823613050334776113aac5e6c7de76f6f3cd44e942a3"),
            ("pulp/signal/feedforward_compressor.hpp", "sha256:afcd1e63df356725f2256c0b449900c894e1120f016ac511512cc94b11263524"),
            ("pulp/signal/fet_compressor.hpp", "sha256:45e9524c1ca8d7a5e5a3c7e18c997710e0d5a13b05a5c3c2717f7640c5dd03ee"),
            ("pulp/signal/noise_gate.hpp", "sha256:89b5a8fd0479d9a602f843dc06027ce71ccf11bba10fc513b03162f7a6ec7f0c"),
            ("pulp/signal/vca_compressor.hpp", "sha256:2f484f202dc2d75d2e87fc5683d8a6efa34f4143b120c761f5c16c330877077c"),
        ]
    ],
    {
        "include": "pulp/signal/lofi_chain.hpp",
        "fingerprint": "sha256:1b4def5ba6eb434e0ec7b46a350990f5356a54dc4215d5e21d262a4d55594024",
        "disposition": "capability_support",
        "capability_keys": ["signal.dither-quantizer"],
        "rationale": (
            "Publishes floor_shape, the dead-zone geometry the header's saturator already "
            "used, as a reusable transfer curve so a caller no longer has to reimplement it "
            "to get the same shape without the tanh."
        ),
    },
    *[
        {
            "include": include,
            "fingerprint": fingerprint,
            "disposition": "capability_support",
            "capability_keys": ["signal.dither-quantizer"],
            "rationale": (
                "Existing processor now consumes the deterministic dither and noise-shaping "
                "primitive while preserving its established default processing contract."
            ),
        }
        for include, fingerprint in [
            ("pulp/signal/character_delay/vintage.hpp", "sha256:68cc8e4e7563f6f63ffcf7f53da2f22d33b072c83670839cf5cb7e9970845d47"),
        ]
    ],
    *[
        {
            "include": include,
            "fingerprint": fingerprint,
            "disposition": "capability_support",
            "capability_keys": ["signal.fm-operator-engine"],
            "rationale": (
                "Existing drum voice composes the reusable fixed-capacity FM operator engine "
                "while retaining its voice-specific contract."
            ),
        }
        for include, fingerprint in [
            ("pulp/signal/drum/fm.hpp", "sha256:6858bf1217026bddf4a89db818ba528c8671261236304393c61626bf4fbe9219"),
            ("pulp/signal/drum/fm6.hpp", "sha256:1059887e7cfa8785366482b2171b0306d49f950adf35da2a88b64067249b57e6"),
        ]
    ],
    {
        "include": "pulp/signal/fft.hpp",
        "fingerprint": "sha256:57e78a39081ec72cb53cbf6518f7e95180be864621fd1f2cf4382d0d368a323d",
        "disposition": "capability_support",
        "capability_keys": ["signal.source-filter-analysis", "signal.streaming-analysis-frontends"],
        "rationale": (
            "Shared prepared FFT and retained-storage accounting underpin the curated analysis "
            "capabilities; this slice adds no separate FFT authoring promise."
        ),
    },
    {
        "include": "pulp/signal/nonlin_ambience.hpp",
        "fingerprint": "sha256:aa58d912e15593e959118a912f5146774523a213446de5c8f19212d3eb9e7375",
        "disposition": "capability_support",
        "capability_keys": ["signal.dither-quantizer", "signal.stochastic-sources"],
        "rationale": (
            "Existing ambience processor adopts deterministic dither and velvet-noise "
            "primitives without a new ambience contract in this slice."
        ),
    },
    {
        "include": "pulp/signal/nonlin_ambience_design.hpp",
        "fingerprint": "sha256:1b9e4b5a8178283964fcacac595ac5540576f35bdffb717b77e3aaf92bf98cd4",
        "disposition": "capability_support",
        "capability_keys": ["signal.stochastic-sources"],
        "rationale": (
            "Control-side velvet tap design consumes deterministic coordinate draws; it is "
            "design support rather than a runtime entrypoint."
        ),
    },
    {
        "include": "pulp/signal/lfo.hpp",
        "fingerprint": "sha256:ab9f4f401c1f869322307970cdbd0c9a53c8b7766a44e34d3d40d3fa0f8fe004",
        "disposition": "capability_support",
        "capability_keys": ["signal.unison-voice-primitives"],
        "rationale": (
            "The house LFO gains opt-in band limiting and a block-mean read built on "
            "lfo_sampling.hpp; its wave vocabulary moved there. A modulation-source "
            "contract for generators is a separate slice."
        ),
    },
    {
        "include": "pulp/signal/lfo_sampling.hpp",
        "fingerprint": "sha256:bdce414092ddde7cc626b62653722792ee6c139286bd5f26ef8541211dee5b60",
        "disposition": "capability_support",
        "capability_keys": ["signal.unison-voice-primitives"],
        "rationale": (
            "Pure sampling of an LFO waveform without aliasing: the interval mean a "
            "block-rate consumer takes and the polyBLEP / polyBLAMP waveform an audio-rate "
            "consumer takes. Non-finite phase is mapped to a finite stopped value before math. DSP support used by LfoT and by plugins; not a generator-facing "
            "capability contract in this slice."
        ),
    },
    {
        "include": "pulp/signal/oscillator.hpp",
        "fingerprint": "sha256:eeec21c0a6b5e6cdbf9f81af6ad99fd873029ca6b0f154daadf3c72732ba4509",
        "disposition": "capability_support",
        "capability_keys": ["signal.unison-voice-primitives"],
        "rationale": (
            "Supersaw uses validated phase reset for deterministic per-voice phases; the generic "
            "oscillator remains outside this slice's promise."
        ),
    },
    *[
        {
            "include": include,
            "fingerprint": fingerprint,
            "disposition": "capability_support",
            "capability_keys": ["signal.source-filter-analysis"],
            "rationale": (
                "Existing pitch-time or formant-warping surface composes the transactional "
                "cepstral analyzer and retained-storage admission contract."
            ),
        }
        for include, fingerprint in [
            ("pulp/signal/realtime_pitch_time_geometry.hpp", "sha256:236b802fc225c39fc7ffc40d7861db34bf3ba21952033a7d831dbdbafed2a3c8"),
            ("pulp/signal/realtime_pitch_time_processor.hpp", "sha256:daae2d9cf608511d4e53b2fdc669c5696374a8f877288ac1c4affabbbbe69f14"),
            ("pulp/signal/spectral_envelope_shifter.hpp", "sha256:7b5faef1b77c5bf406357f58c8988c5fc4d2e769ec5882d17f053f672f24fe42"),
        ]
    ],
    {
        "include": "pulp/signal/rungler.hpp",
        "fingerprint": "sha256:c45a151c41449b0a7823ff148f1ed8cc0174f9c369a9bb95c07213ef97b19b1b",
        "disposition": "capability_support",
        "capability_keys": ["signal.stochastic-sources"],
        "rationale": (
            "The established Rungler now composes the configurable LFSR while preserving its "
            "existing DAC and event behavior."
        ),
    },
    {
        "include": "pulp/midi/block_ops.hpp",
        "fingerprint": "sha256:7cc39d018aad8ab08ca1ef31a2af8c0ea3dc77ac63877a197434854770bc8d24",
        "disposition": "capability_support",
        "capability_keys": [
            "midi.arpeggiator", "midi.channel-routing", "midi.controller-mapping",
            "midi.keyboard-split", "midi.monophonic-note-selection",
            "midi.note-length-shaping", "midi.note-range-filtering",
            "midi.scale-aware-mpe-pitch",
        ],
        "rationale": (
            "Shared clear, drop, copy, and sidecar-accounting operations support the "
            "bounded MIDI utility block contracts without defining a semantic transform."
        ),
    },
    {
        "include": "pulp/midi/detail/arpeggiator_math.hpp",
        "fingerprint": "sha256:63f62d6a1272a3cfb360f6caf94b4ae4acf73e6c9a1942d7d8ea530eb595e050",
        "disposition": "capability_support",
        "capability_keys": ["midi.arpeggiator"],
        "rationale": (
            "Shared saturating clock and projection arithmetic supports the "
            "arpeggiator implementation without defining a separate capability."
        ),
    },
    {
        "include": "pulp/midi/midi.hpp",
        "fingerprint": "sha256:7369d3f5b1f68d62d6cd679371f24ac4aa1fa80435c9162c81084c830c163a41",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Convenience umbrella include only; operation-owning headers are bound directly.",
    },
    {
        "include": "pulp/midi/mpe_buffer.hpp",
        "fingerprint": "sha256:a825ff13709cf5ec2e90ea577e1936f0eb70adcd3d0794b1d89bb18a8ac1a732",
        "disposition": "capability_support",
        "capability_keys": ["midi.mpe-voice-tracker"],
        "rationale": (
            "Transactional prepared event storage and tracker binding support MPE voice "
            "ownership but are not a distinct musical transform."
        ),
    },
    {
        "include": "pulp/midi/mpe_synth_voice.hpp",
        "fingerprint": "sha256:d1f0721725aece5c13976d039d131baea39436f4191df8c0de1ec5606c31be5a",
        "disposition": "capability_support",
        "capability_keys": ["midi.mpe-voice-tracker"],
        "rationale": (
            "The allocator adapter is parameterized by a consumer-defined abstract Voice; "
            "the concrete tracker remains the honest typed entrypoint."
        ),
    },
    {
        "include": "pulp/midi/raw_midi_parser.hpp",
        "fingerprint": "sha256:5c37210fa38d1d11ad75d54d7997c50598e99d5f4133152c9ca6c238f98992f1",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Bounded MIDI1 byte-stream parsing and admission diagnostics are transport "
            "infrastructure, not a generator-facing musical transform."
        ),
    },
    {
        "include": "pulp/midi/ump_sysex7_reassembler.hpp",
        "fingerprint": "sha256:51b0e3f62886ff000661c5ab250c21f17c09894b863ad3d3d120f63b526f4a8f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Bounded per-group SysEx7 reassembly and transport diagnostics are MIDI "
            "ingress infrastructure, not a generator-facing musical transform."
        ),
    },
    {
        "include": "pulp/midi/ump_buffer.hpp",
        "fingerprint": "sha256:bfa4083ebc64f5ca30675facbb1b4ebf8a6a203b0aa24d15662dcced33697b3e",
        "disposition": "capability_support",
        "capability_keys": [
            "midi.arpeggiator", "midi.channel-routing", "midi.controller-mapping",
            "midi.keyboard-split", "midi.monophonic-note-selection",
            "midi.mpe-voice-tracker", "midi.note-length-shaping",
            "midi.note-range-filtering", "midi.scale-aware-mpe-pitch",
        ],
        "rationale": (
            "Prepared UMP sidecar storage and overflow accounting support the complete-block "
            "contracts; semantic routing remains in the bound utility kernels."
        ),
    },
    {
        "include": "pulp/midi/ump_conversion.hpp",
        "fingerprint": "sha256:195165e672d94148898e03111e1a0fa9fa95b5b91997920bb64889f9067d3e50",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Bidirectional MIDI 1.0 / MIDI 2.0 UMP translation and the spec data-value "
            "scaling it rests on; it is shared plumbing beneath the bound MIDI kernels "
            "rather than a capability of its own."
        ),
    },
    {
        "include": "pulp/midi/detail/note_schedule.hpp",
        "fingerprint": "sha256:2c3079340fe726d87e09042f023fb307aa7c0a0a9a25719cb1d4d0b16eb51e23",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Private tick-to-sample projection and scheduled-note queue shared by the note "
            "repeat and note delay kernels; it binds no capability of its own."
        ),
    },
    {
        "include": "pulp/midi/utility_contract.hpp",
        "fingerprint": "sha256:3ecd5aa5c92a2ac31e133059c97915257df2018b904f9fce39d1b0c6f1dadb70",
        "disposition": "capability_support",
        "capability_keys": [
            "midi.arpeggiator", "midi.channel-routing", "midi.chord-memory",
            "midi.controller-mapping", "midi.humanize", "midi.keyboard-split", "midi.latch",
            "midi.linear-step-player", "midi.monophonic-note-selection", "midi.note-delay",
            "midi.note-length-shaping", "midi.note-range-filtering", "midi.note-repeat",
            "midi.scale-aware-mpe-pitch", "midi.strum-spread",
        ],
        "rationale": (
            "Shared overflow, ordering, transport, reporting, and fail-closed emission "
            "vocabulary supports every MIDI utility kernel."
        ),
    },
    {
        "include": "pulp/midi/utility_kernels.hpp",
        "fingerprint": "sha256:d768529f97202108cc87903ac71ccfc727adeade6ecd50c66db8c3e394d98865",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Convenience umbrella include only; each utility family is bound directly.",
    },
    {
        "include": "pulp/music/detail/random_range.hpp",
        "fingerprint": "sha256:dd46f6f6f589aafdb08cc00c896cd87fc5465d5e1bd88c8266cf7e45808e5faf",
        "disposition": "capability_support",
        "capability_keys": ["music.markov-transition", "music.pattern-generation"],
        "rationale": (
            "Portable bit-exact bounded reduction supports caller-random Markov and pattern "
            "draws but is an implementation detail rather than a musical operation."
        ),
    },
    {
        "include": "pulp/audio/format_reader_source.hpp",
        "fingerprint": "sha256:00cdd9b407088ee153884b90bab0eb4de9b10b984ca54bd42d2d5f5ad6817924",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Seekable file-source adapter that decodes a control-thread snapshot and "
            "copies samples during callback playback without reader access."
        ),
    },
    {
        "include": "pulp/signal/units.hpp",
        "fingerprint": "sha256:d9f697ffd6bc5180d9596719b4bc0d185fc9a72b949b3c74d1243ee887af81dc",
        "disposition": "capability_support",
        "capability_keys": ["timebase.beat-division"],
        "rationale": (
            "Signal divisions derive from the canonical timebase table. Scalar "
            "unit conversions include cancellation-free one-pole coefficients; "
            "they do not add a generator capability."
        ),
    },
    {
        "include": "pulp/music/chord.hpp",
        "fingerprint": "sha256:2715a6ef063ec9815edd4955a23906bc38182b7c5e99db0a75073f14f9ce8323",
        "disposition": "capability_support",
        "capability_keys": [
            "music.chord-recognition",
            "music.chord-spelling",
            "music.chord-voicing",
        ],
        "rationale": (
            "Shared fixed-capacity chord values and named-quality formulas support "
            "the curated spelling, recognition, and voicing operations."
        ),
    },
    {
        "include": "pulp/music/music.hpp",
        "fingerprint": "sha256:4c95583dd9992f762edb2a00191ecd785ba3fac600d5528adf24167ad13a389e",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Convenience umbrella include only; consumers use the operation-owning "
            "headers named by each typed capability binding."
        ),
    },
    {
        "include": "pulp/music/pitch.hpp",
        "fingerprint": "sha256:2b26eed1a1e6ecfe6357ebbcf95c7ac0d94cd73d6416723144015125cda3e660",
        "disposition": "capability_support",
        "capability_keys": [
            "music.chord-recognition",
            "music.chord-spelling",
            "music.chord-voicing",
        ],
        "rationale": (
            "Checked 12-TET pitch-class values and sets are shared inputs to the "
            "curated spelling, recognition, and voicing operations."
        ),
    },
    {
        "include": "pulp/signal/interpolator.hpp",
        "fingerprint": "sha256:87600671e64ed34870e2302ca2765b3539d3ec23116db02b85ef813a43916952",
        "disposition": "capability_support",
        "capability_keys": ["signal.window-functions"],
        "rationale": (
            "The interpolator reuses the window implementation internally but "
            "does not add a distinct generator-facing window contract."
        ),
    },
    {
        "include": "pulp/signal/resampler.hpp",
        "fingerprint": "sha256:1bd78bf7111b9bfe5b1fd923ba0304390956ddf92337ed788b06a0b865a196e8",
        "disposition": "capability_support",
        "capability_keys": ["signal.bounded-sample-history"],
        "rationale": (
            "The resampler adopts the bounded history primitive for its delay "
            "storage; this slice does not introduce a new resampler contract."
        ),
    },
    {
        "include": "pulp/signal/stft.hpp",
        "fingerprint": "sha256:1e8bf8737a90a4fc8b7330af7c4b1c9d39f5db95ad24803544369801ccc181ad",
        "disposition": "capability_support",
        "capability_keys": [
            "signal.bounded-sample-history",
            "signal.window-functions",
        ],
        "rationale": (
            "STFT consumes both reusable primitives while retaining its existing "
            "analysis API; it is not a newly claimed capability in this slice."
        ),
    },
    {
        "include": "pulp/signal/fast_math.hpp",
        "fingerprint": "sha256:bff989f1fb76d2fe31073adbee2fe74a31a1e06a7177bed254cbb6ddab22a4d0",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "FastMath is shared scalar/SIMD implementation infrastructure rather "
            "than a standalone semantic DSP unit. Its bounded trig profiles are "
            "advertised through accepted consumer capabilities, not as raw math."
        ),
    },
    {
        "include": "pulp/signal/ladder_filter.hpp",
        "fingerprint": "sha256:d9f868678f7f6c7d37c1995e94f1563548008669065159efe691e328f9d75def",
        "disposition": "capability_support",
        "capability_keys": ["signal.drum-tom-voice"],
        "rationale": (
            "The generic ladder owns the compile-time saturation dispatch used by "
            "the measured tom consumer; it is not independently advertised."
        ),
    },
    {
        "include": "pulp/signal/osc/detail/minblep_table.hpp",
        "fingerprint": "sha256:9354ed2187ec030386544ccffe90b85f1ed35f539a861983ee994c04dde05b31",
        "disposition": "capability_support",
        "capability_keys": ["signal.minblep"],
        "rationale": (
            "Generated residual coefficients are an installed implementation "
            "dependency of signal.minblep, not an independent authoring surface."
        ),
    },
    {
        "include": "pulp/signal/biquad.hpp",
        "fingerprint": "sha256:38a651ffd4d25b553477e19ec5cd1109946223dfb3ae61771cc60622bd3ac734",
        "disposition": "capability_support",
        "capability_keys": ["signal.sos-cascade"],
        "rationale": (
            "The bounded SOS executor consumes the normalized biquad coefficient "
            "type and uses its shared stability predicate and runtime section."
        ),
    },
    {
        "include": "pulp/signal/iir_design.hpp",
        "fingerprint": "sha256:d45c17451d8410069e3cffd4f911f2a532d525383ff033775d0c38b7c7decb10",
        "disposition": "capability_support",
        "capability_keys": ["signal.sos-cascade"],
        "rationale": (
            "The public high-order IIR design helpers produce normalized SOS "
            "coefficient vectors accepted by the bounded cascade executor."
        ),
    },
    {
        "include": "pulp/signal/frequency_response.hpp",
        "fingerprint": "sha256:565a9cd6416db2a6cb57af4b49585a9715605ba516cbd76e6896a21b1bb08bea",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "This is the signal module umbrella include; it exposes no distinct "
            "consumer capability beyond the headers it aggregates."
        ),
    },
    {
        "include": "pulp/signal/scoped_flush_denormals.hpp",
        "fingerprint": "sha256:c9d2a472c1f096bc19969299925b933c21976d66a0e6492fa306ca309bc942ad",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "ScopedFlushDenormals is numeric-mode infrastructure for processor "
            "audio boundaries. It does not expose a standalone generator capability; "
            "the Windows MSVC include ordering is part of that shared implementation "
            "contract."
        ),
    },
    {
        "include": "pulp/signal/detail/schroeder_allpass.hpp",
        "fingerprint": "sha256:64f8f2857c873c37bc94102544459d528459dd2c422eb0bf812a3d1d4b411760",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "This internal header shares the pure scalar Schroeder allpass recurrence "
            "used by several processors; it is not an independent authoring surface."
        ),
    },
    {
        "include": "pulp/signal/signal.hpp",
        "fingerprint": "sha256:26407cd80b39ea50a5d842c23c91a7d0136f5efdad6be9a52a8f381c427df22b",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "This is the signal module umbrella include; it exposes no distinct "
            "consumer capability beyond the headers it aggregates."
        ),
    },
    {
        "include": "pulp/signal/harmony_engine.hpp",
        "fingerprint": "sha256:edf2c597ddeb7b31f07c7cf094e4cfb2b833b4f4fb6b00376b36635d11734f79",
        "disposition": "unsupported_capability",
        "capability_keys": [],
        "rationale": (
            "The harmonizer is a public DSP API, but it does not yet have the "
            "typed bindings, lifecycle contract, parameter semantics, and link "
            "probe required for a generator-facing capability claim."
        ),
    },
    {
        "include": "pulp/signal/waveset_transformer.hpp",
        "fingerprint": "sha256:9d0dcf5f66673d434f93481081be084dcfa7674613b801bb3d731117463aa267",
        "disposition": "unsupported_capability",
        "capability_keys": [],
        "rationale": (
            "The bounded WavesetTransformer is a signal-only public DSP API; it has no "
            "typed generator binding and makes no installed agent capability claim."
        ),
    },
    {
        "include": "pulp/playback/audio_renderer.hpp",
        "fingerprint": "sha256:62ce54b97164da7c8bcd5d358651f3d99f1a4f5b3a3dd9d2e5c644b93c496f55",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Bounded timeline media decode and playback rendering feed the playback "
            "compiler and its immutable asset pool. Clip-end ordering is prepared off "
            "the audio thread for allocation-free render lookup."
        ),
    },
    {
        "include": "pulp/playback/audio_renderer_limits.hpp",
        "fingerprint": "sha256:4fc9eb204afba8208594e823cf27a3b89e5e0979ed8cfa064b34bdf111b0d0d0",
        "disposition": "capability_support",
        "capability_keys": ["sequence.controller-playback"],
        "rationale": (
            "Shared compile-path and realtime ceilings for the audio renderer, "
            "deliberately split out of the renderer API so the structural "
            "PlaybackProgram header can bound itself without pulling buffer or decoder "
            "surfaces. pulp/playback/program.hpp is the include the "
            "sequence.controller-playback bindings name, and it includes this header "
            "directly, so the advertised bindings do not compile without it."
        ),
    },
    {
        "include": "pulp/playback/automation_cursor.hpp",
        "fingerprint": "sha256:e333f64f1409003719d8c56feeea591d5f2dd9d47849c525a28d6c3e7df8e97e",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Realtime block reader over a compiled automation program: "
            "AutomationTransition seeds and linear ramps, AutomationBlockEvent, "
            "AutomationCursorCode, and AutomationProgramAdoption. It is a bounded "
            "realtime cursor primitive intended for composition inside a renderer, and "
            "it advertises no installed agent capability of its own."
        ),
    },
    {
        "include": "pulp/playback/automation_limits.hpp",
        "fingerprint": "sha256:c4a7cb9dd6f07fed1c34a5f5d590de305ac2a32039528a7d2d3bfe930dd0cc05",
        "disposition": "capability_support",
        "capability_keys": ["sequence.controller-playback"],
        "rationale": (
            "AutomationPlaybackLimits and its kMaximum* hard ceilings, with "
            "web_defaults() and platform_defaults() presets that bound a compiled "
            "automation program before it reaches the audio thread. "
            "pulp/playback/program.hpp includes it directly, so it is part of the "
            "compile-time surface the sequence.controller-playback bindings are "
            "declared over."
        ),
    },
    {
        "include": "pulp/playback/automation_program.hpp",
        "fingerprint": "sha256:c12cec87efad34083f509829ab4a6b51cde276c3cafb7ed05f0d9697a7b0b716",
        "disposition": "capability_support",
        "capability_keys": ["sequence.controller-playback"],
        "rationale": (
            "AutomationProgramInstanceToken, AutomationProgramErrorCode/Error, and "
            "AutomationProgramSegment — the compiled automation vocabulary a track "
            "program is expressed over, carrying both tick and sample bounds so a "
            "segment means the same thing to the document and to the render path. It "
            "reaches pulp/playback/program.hpp through track_mixer_program.hpp, so the "
            "sequence.controller-playback bindings depend on it at compile time."
        ),
    },
    {
        "include": "pulp/playback/automation_recording.hpp",
        "fingerprint": "sha256:06ebed4aa0f2135a325a97048c91646841357d4967e610985c64c3ba3f5df697",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Automation capture vocabulary — AutomationRecordMode Touch/Latch/Write, "
            "RecordedAutomationPoint, and the record and curve-materialization error "
            "enums. It describes how captured gestures become lane data inside the "
            "playback module and makes no installed agent capability claim."
        ),
    },
    {
        "include": "pulp/playback/buffered_content_source.hpp",
        "fingerprint": "sha256:67d7fbf99fa998a65c6204c7e246f1ffa8ab448953179f3e05d24eae4b143a39",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Ring-backed source for content produced ahead of the playhead — the "
            "buffering half of timeline::ProductionMode::Buffered, with its thread "
            "model documented in the header. Its own documentation states that Pulp "
            "ships no inference runtime, no model weights, and no producer that "
            "performs inference, so this is a bounded buffering primitive for a host- "
            "supplied producer rather than an advertised capability."
        ),
    },
    {
        "include": "pulp/playback/capture_engine.hpp",
        "fingerprint": "sha256:cddd98aca3fdc18fb931a42f71009752949f8e2dc10530ef4e158d8f071bc0ce",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "CaptureTrackConfig and CaptureEngineConfig, including the default "
            "preallocation cap that bounds how much a capture may reserve up front. It "
            "is the bounded recording-buffer substrate the recording coordinator "
            "composes, not an installed agent capability."
        ),
    },
    {
        "include": "pulp/playback/chord_pattern_renderer.hpp",
        "fingerprint": "sha256:60e4e8779676eedff5f0e2f4b31b7f2cb610079168cbdaa84c7c3b774d3f919a",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Registration of the pulp.playback.chord_pattern content schema and its "
            "ChordPatternContent value type against the compile-context registry. It is "
            "one registered content kind inside the playback compiler rather than an "
            "advertised consumer capability; the capability claim, if one is made, "
            "belongs to the content surface that authors these patterns."
        ),
    },
    {
        "include": "pulp/playback/clip_launch.hpp",
        "fingerprint": "sha256:4d6a6bae3dafd68547a534466441add75ba3db6b388879d6602b71ec2ef504e5",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Realtime clip-launch engine on the monotonic clock, with a constexpr "
            "next_launch_boundary() and documented saturation behaviour at the ends of "
            "its range. It is a bounded realtime scheduling primitive composed inside "
            "the playback engine and binds no installed agent capability of its own."
        ),
    },
    {
        "include": "pulp/playback/compile_context_registry.hpp",
        "fingerprint": "sha256:d7da460ae42d89c31bb01a5c1f30da582d96a8abd33e447f2a865f5537a4422f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Registry of content-program output kinds and renderer state policies "
            "(Reset versus CarryByItemId) plus the ContentFragmentNote fragment type. "
            "It is the extension seam the program compiler resolves registered content "
            "through, not an advertised installed capability."
        ),
    },
    {
        "include": "pulp/playback/compile_executor.hpp",
        "fingerprint": "sha256:047d2b5985fd195f281f501c42435de4b1865140bbebbbe7860cca00a2c4ce44",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "CompileSliceBudget, CompileTaskStatus, the abstract CompileTask and "
            "CompileExecutor interfaces, and the DeferredCompileExecutor. It is "
            "scheduling infrastructure that lets compilation be sliced against a "
            "budget, with no capability surface of its own."
        ),
    },
    {
        "include": "pulp/playback/dirty_track_resolver.hpp",
        "fingerprint": "sha256:d0280b67a3ed178db15c9022854b3adcc034b6b0a985fdf1ef39a7c772f76e24",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "DirtyTrackSet and resolve_dirty_tracks(): the canonical translation from "
            "transaction dirtiness to root-track compiler dirtiness in one fail-closed "
            "path. It is a pure internal derivation shared by the compiler and makes no "
            "installed agent capability claim."
        ),
    },
    {
        "include": "pulp/playback/event_compensation.hpp",
        "fingerprint": "sha256:cf9986a4cd145275093e73311281ec8eb6abc52bf4de97eec4da6e8304849db8",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "EventCompensationShift, expressed in samples rather than ticks by "
            "deliberate design, with the documented invariant that compensation shifts "
            "the scheduling window and never rewrites event data. It is a bounded "
            "scheduling adjustment composed inside the renderer, not an advertised "
            "capability."
        ),
    },
    {
        "include": "pulp/playback/external_sync.hpp",
        "fingerprint": "sha256:7ef8447d4783267894611f1a14032347fcbab6e2f2e6dd2208ab1053717e764f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "MTC vocabulary — MtcFrameRate (including 29.97 drop), MtcTimecode, "
            "validity checking and conversion to samples. It is a bounded timecode "
            "conversion primitive for an external-sync source and advertises no "
            "installed agent capability of its own."
        ),
    },
    {
        "include": "pulp/playback/generated_event_source.hpp",
        "fingerprint": "sha256:6253ce3419ffa5a655f0f941ef9995d6980e6175efdd9fe32685bdfc95f7d57b",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Bounded single-producer/single-consumer handoff for event batches produced "
            "ahead of the playhead. A missing batch advances as event silence and "
            "requests an active-note flush so a lost note-off cannot become a stuck "
            "note. It is a realtime handoff primitive for a host-supplied producer "
            "rather than an advertised capability."
        ),
    },
    {
        "include": "pulp/playback/midi_capture_materializer.hpp",
        "fingerprint": "sha256:e6734737a53c8cb9186d17cee9a562500bf29823aacad7b25f67157b0ba3c7b2",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Configuration, result and error types for turning a MIDI capture buffer "
            "into materialized lane data. It is one internal step of the recording path "
            "inside the playback module and makes no installed agent capability claim."
        ),
    },
    {
        "include": "pulp/playback/note_renderer.hpp",
        "fingerprint": "sha256:b4abb63c3c555e5478ce5153e9f967e7fb074d744211c6fa6366720e04cbed15",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Note emission for one render block, including the detail-namespace offset- "
            "in-range helper and NoteRenderCode. It is the internal note half of the "
            "renderer shell rather than an advertised consumer capability."
        ),
    },
    {
        "include": "pulp/playback/offline_stretch_artifact.hpp",
        "fingerprint": "sha256:9df2a677c997570db86c0b0810c766c6735744efda48d56e68eeba83e7c48703",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Offline stretch artifact identity: a pinned algorithm version, its "
            "configuration, and a key built from content hashes plus the source range "
            "so a cached artifact can only be reused for exactly the input it was "
            "rendered from. It is cache-identity infrastructure, not an advertised "
            "capability."
        ),
    },
    {
        "include": "pulp/playback/production_class.hpp",
        "fingerprint": "sha256:8321d125d7df42c7892b5ee99accef450073072e79aa575af898ea334faadec4",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Derivations of what a compiled program may honestly claim about being "
            "replayed — provider and track production declarations and the resulting "
            "program reproducibility. It is an internal honesty derivation over the "
            "program graph and binds no installed agent capability of its own."
        ),
    },
    {
        "include": "pulp/playback/program_compiler.hpp",
        "fingerprint": "sha256:ff4c9febf95f0752b9c77e3ac113fce02cb3bff99c2cdc5e1a870b0135bb6412",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The compile path from committed document deltas to exactly recompiled "
            "tracks: TrackCompilePolicy, CompileInvalidationInput, and a compiler that "
            "rejects a request whose project or revision does not match. It is the "
            "producing side of a compiled program; the installed claim is made by the "
            "compiled program surface it emits, not by the compiler entry point."
        ),
    },
    {
        "include": "pulp/playback/program_identity.hpp",
        "fingerprint": "sha256:92ea83fe26d3d39d244ba0860cb9094ff08e0392c1bc19ce6279412b1adbc0b4",
        "disposition": "capability_support",
        "capability_keys": ["sequence.controller-playback"],
        "rationale": (
            "ProgramGeneration, RendererProgramKey, and is_monotonic_renderer_adoption: "
            "the identity vocabulary that lets a renderer refuse a non-monotonic "
            "program swap rather than adopt a stale publication. "
            "pulp/playback/program.hpp includes it directly and expresses program "
            "publication in these types, so it is required support for the "
            "sequence.controller-playback bindings rather than an independent claim."
        ),
    },
    {
        "include": "pulp/playback/program_wire.hpp",
        "fingerprint": "sha256:f9c86057b4ad3169207bf924d797ca0ccdf931c691b42c65d2212073740f554b",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The flat, pointer-free byte layout one compiled program generation is "
            "published in, plus its native encoder and validating decoder — the "
            "crossing form for a consumer that does not share the producer's address "
            "space, such as an AudioWorklet and its Worker. Sections tile the payload "
            "exactly and a length that disagrees with its content is a rejection rather "
            "than an interpretation; a static_assert refuses a big-endian host. It is a "
            "serialization surface with no typed capability binding of its own today."
        ),
    },
    {
        "include": "pulp/playback/realtime_stretch_renderer.hpp",
        "fingerprint": "sha256:25b344ef63523fdad5f4af59072a908b488042f2e149494ca36ec3e1beb32073",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "RealtimeStretchRenderCode and the live stretch runtime that owns a "
            "disjoint mutable lane per track, with explicit codes for unsupported "
            "scrubbing, impossible ratios, backpressure and underflow. It is a bounded "
            "realtime renderer composed inside the playback engine, not an advertised "
            "installed capability."
        ),
    },
    {
        "include": "pulp/playback/realtime_stretch_state_bank.hpp",
        "fingerprint": "sha256:dd02d3ef9b543e3d8744772ccfc35d850e6df4fae9d762eadcf49a74a223c28a",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "RealtimeStretchStateSpec and the state bank's refusal vocabulary — "
            "duplicate identity, state, channel, time-ratio and byte limits, processor- "
            "prepare rejection and allocation failure. It is a bounded preallocated "
            "state pool for the realtime stretch path and makes no installed agent "
            "capability claim."
        ),
    },
    {
        "include": "pulp/playback/recording_commit.hpp",
        "fingerprint": "sha256:87f362d0519e153abdcced725703cfc23bc0e5af87000d47433ec4669fd0581f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "RecordingTakeCommitRequest, SealedRecordingTake and RecordingCommitError: "
            "the sealed handoff from a finished capture to the document commands and "
            "media asset that land it. It is the internal commit step of the recording "
            "path rather than an advertised capability surface."
        ),
    },
    {
        "include": "pulp/playback/recording_coordinator.hpp",
        "fingerprint": "sha256:96dfd4b5b13477a83bfe35aa40b8ec5fd7806496fe0c045c14a38b337a022572",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Recording monitor modes and resolved paths (Off/Direct/Software/Auto), "
            "recording sources, and the track and coordinator configuration around "
            "them. It is the playback module's internal recording orchestration and "
            "binds no installed agent capability of its own."
        ),
    },
    {
        "include": "pulp/playback/stable_renderer_shell.hpp",
        "fingerprint": "sha256:d44b66f80099a3e80044fed6f7a21fdf752957a6879edcd8d76846bec9a87bc0",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "RendererCarryState — what survives a program swap — and "
            "PlaybackProgramBlock, the move-only non-owning block view whose "
            "documentation requires an enclosing immutable audio-thread publication to "
            "keep the program alive for its whole lifetime. It is the realtime borrow "
            "and latch side of the program surface, composed by the renderer rather "
            "than advertised on its own."
        ),
    },
    {
        "include": "pulp/playback/tempo_sync.hpp",
        "fingerprint": "sha256:7c5c6607b7bbbc26622b3f6ab2400c7b9727362ccea6b81a69da3184bbbeae8b",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The backend-independent external-clock seam: an opaque TempoSyncHostTime "
            "that carries its source identity so a device, wall, or different Link "
            "clock cannot be handed to the wrong transport, and a TempoSyncCommand "
            "bundle applied at the first output sample of a block. It is the licensing- "
            "safe abstraction an optional third-party tempo-sync SDK plugs in behind, "
            "not an installed capability of its own."
        ),
    },
    {
        "include": "pulp/playback/track_automation_program.hpp",
        "fingerprint": "sha256:5c329e154a3d2b33f3817760735982d8f7328a44e3c076c24a23016e658b2535",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Immutable compiler-supplied grouping of one track's compiled automation "
            "lanes, with a refusal vocabulary that reports the colliding control "
            "verbatim on a duplicate lane or target. Its own documentation is explicit "
            "that it validates the grouping without proving document provenance, so it "
            "is internal compiled structure rather than an advertised capability."
        ),
    },
    {
        "include": "pulp/playback/track_automation_renderer.hpp",
        "fingerprint": "sha256:46f89f442e6010891f5ec1123ed135a767ab7f1388771a20bccfbe9b37a2bf66",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Realtime emission of automation to device placements: TrackAutomationEvent "
            "with its sample offset and ramp duration, DeviceAutomationBatch with its "
            "coalescing flag, and a renderer code set that refuses a program, track or "
            "tempo-map mismatch rather than emitting into the wrong target. It is a "
            "bounded realtime emitter composed inside the renderer and makes no "
            "installed agent capability claim today."
        ),
    },
    {
        "include": "pulp/playback/track_mixer_program.hpp",
        "fingerprint": "sha256:88c89096272bdd2c56b6b756fd426a7c7e09861286032a3e29ed7df47f966396",
        "disposition": "capability_support",
        "capability_keys": ["sequence.controller-playback"],
        "rationale": (
            "The compiled form of a track's own level and stereo placement, where a "
            "non-null automation lane supersedes the authored constant entirely so a "
            "lane and a constant never both apply. A static_assert ties "
            "kMaximumTrackMixerGain to timeline::kMaximumTrackGainLinear, which is what "
            "keeps the render path from honouring an automated gain the document would "
            "refuse to store, and transparent() is what keeps an untouched track bit- "
            "identical to its pre-mixer render. pulp/playback/program.hpp includes it "
            "directly, so it is compile-time support for the sequence.controller- "
            "playback bindings."
        ),
    },
    {
        "include": "pulp/playback/transport.hpp",
        "fingerprint": "sha256:768e73187e779b654e79377485678f0bcd99aa0ccf41eec8974d706a4521836a",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The transport control surface — play, stop, loop, scrub and tempo — with a "
            "refusal vocabulary that rejects a loop or scrub window too short for the "
            "maximum block and an epoch advance that fails rather than wrap to an "
            "aliased identity. It is the playback engine's own control object; its "
            "agent-facing exposure is claimed by the capability rows that bind a "
            "transport surface, not by this header."
        ),
    },
    {
        "include": "pulp/signal/modal_bank.hpp",
        "fingerprint": "sha256:9121b356e978159a66ccd3dcd05d7403071615d8b13b01f08fccedb428dd7eec",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Realtime modal resonator bank with fixed-capacity storage and mode state "
            "management. The bank has no independent agent capability."
        ),
    },
    {
        "include": "pulp/signal/two_pole_resonator.hpp",
        "fingerprint": "sha256:46c762aca702becc33f51ad1a0db963ee84a3b397e6202a859944c619d9bc2ec",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Two-pole resonance is composable realtime signal infrastructure, not an "
            "independently advertised generator capability."
        ),
    },
    {
        "include": "pulp/signal/classic_reverb.hpp",
        "fingerprint": "sha256:ef4d852f267095f4e18a7ed2114640adaeaf8fbbd57087cc3a1aaa1d3a4c796f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The classic comb-and-allpass reverb tier, driven by the same fdn::Param set as "
            "the FDN engine. A processor primitive driven from the owner's own process(); "
            "it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/lookup_table.hpp",
        "fingerprint": "sha256:b40b63effebd97304479ec5c968f88f4245fdb360966add9fd26e89c2f10fefb",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Prepared scalar interpolation for signal shaping with no independent agent capability.",
    },
    {
        "include": "pulp/signal/chorus.hpp",
        "fingerprint": "sha256:0227c94d012397ab78d35d97aa89ac3e10922cfa4d219de4bf7e74cb6a7ac62c",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The scalar Chorus processor is realtime signal infrastructure reached through "
            "owner processing paths; it makes no independently advertised agent capability claim."
        ),
    },
    {
        "include": "pulp/signal/phaser.hpp",
        "fingerprint": "sha256:086c724abd00fa517763c0fd246488f969787a8626e2284c597b7c3861e09a79",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The scalar Phaser processor is realtime signal infrastructure reached through owner "
            "processing paths; it makes no independently advertised agent capability claim."
        ),
    },
    {
        "include": "pulp/signal/reverb.hpp",
        "fingerprint": "sha256:4ab00dfa338e87cb64491f6f03c56edf5c44250df2e2dc1648abfde2186ede9c",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The scalar four-line reverb processor is realtime signal infrastructure reached "
            "through owner processing paths; it makes no independently advertised agent capability claim."
        ),
    },
    {
        "include": "pulp/signal/detail/simd_lanes.hpp",
        "fingerprint": "sha256:7f66643caad7bb5dea9e17c238067924f382681b2554f7c8a9deb517f9614e29",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Four-lane float and two-lane double vector helpers for the reverb and meter "
            "block kernels. Internal numeric support with no agent-facing surface."
        ),
    },
    {
        "include": "pulp/signal/fdn/config.hpp",
        "fingerprint": "sha256:7c86120bda9c7619a3c92f490b4e9cf7f88dfdcc40ecf330d045b3db63eb387a",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Internal building block of the FDN reverb engine (fdn/config). It is reached "
            "only through FdnReverb and makes no installed agent capability claim of its "
            "own."
        ),
    },
    {
        "include": "pulp/signal/fdn/diffusion.hpp",
        "fingerprint": "sha256:f13e994a57fde15e7042439506fdd9ab226d35f53369f93ea3117637bf754e01",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Internal building block of the FDN reverb engine (fdn/diffusion). It is "
            "reached only through FdnReverb and makes no installed agent capability claim "
            "of its own."
        ),
    },
    {
        "include": "pulp/signal/fdn/frac_delay.hpp",
        "fingerprint": "sha256:6ae028912b0f69c9698a23788caedee47f5dfd59edf292f7e1be01d80556f151",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Internal building block of the FDN reverb engine (fdn/frac_delay). It is "
            "reached only through FdnReverb and makes no installed agent capability claim "
            "of its own."
        ),
    },
    {
        "include": "pulp/signal/fdn/interp.hpp",
        "fingerprint": "sha256:2ef007b4975090651752065daf26b48972d3743a121e4984b653b16b1cdab9dd",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Internal building block of the FDN reverb engine (fdn/interp). It is reached "
            "only through FdnReverb and makes no installed agent capability claim of its "
            "own."
        ),
    },
    {
        "include": "pulp/signal/fdn/loop_eq.hpp",
        "fingerprint": "sha256:791f7d56e50ffd8143ae7c4bb339536b4febed45c298aca2792a3fcd4c6915e2",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Internal building block of the FDN reverb engine (fdn/loop_eq). It is reached "
            "only through FdnReverb and makes no installed agent capability claim of its "
            "own."
        ),
    },
    {
        "include": "pulp/signal/fdn/modulation.hpp",
        "fingerprint": "sha256:906f603c217334ecf34d63eaa76b971a75b4e774b280e54d552e7d3388e3ff36",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Internal building block of the FDN reverb engine (fdn/modulation). It is "
            "reached only through FdnReverb and makes no installed agent capability claim "
            "of its own."
        ),
    },
    {
        "include": "pulp/signal/fdn/multirate.hpp",
        "fingerprint": "sha256:dfad7d64648cbd7e5ced29e8629fa6590b6911f8def641c58b5f5803bf006a2f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Internal building block of the FDN reverb engine (fdn/multirate). It is "
            "reached only through FdnReverb and makes no installed agent capability claim "
            "of its own."
        ),
    },
    {
        "include": "pulp/signal/fdn/stages.hpp",
        "fingerprint": "sha256:02a305c4607e4e42fd4e51d161bfc46f6c10d13d8fe4bb0fb9d3d6d5cbcf9e75",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Internal building block of the FDN reverb engine (fdn/stages). It is reached "
            "only through FdnReverb and makes no installed agent capability claim of its "
            "own."
        ),
    },
    {
        "include": "pulp/signal/fdn/tank.hpp",
        "fingerprint": "sha256:baa049a48e5171b5e467376568be1e52b73bf72816a47f2096bdf4fe8ac45216",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Internal building block of the FDN reverb engine (fdn/tank). It is reached "
            "only through FdnReverb and makes no installed agent capability claim of its "
            "own."
        ),
    },
    {
        "include": "pulp/signal/fdn_reverb.hpp",
        "fingerprint": "sha256:c980772afae85436de3904079bfe8cfb3cd328f4c33b03531ce075f974797df5",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The multirate sixteen-line FDN reverb engine and its block-processing entry "
            "points. A processor primitive driven from the owner's own process(); the Forge "
            "FDN reverb catalog exposes it to products, and it makes no installed agent "
            "capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/denormal.hpp",
        "fingerprint": "sha256:e833a00a6974d4fbb18bec9e1c2312285c7387d8f7aa4757b606425e39452277",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Denormal handling helpers: flush-to-zero scopes, value snapping, and the shared "
            "snap-chunk length recursive filters use to bound subnormal decay within a block. "
            "Internal numeric hygiene that processors call from their own process(); it makes "
            "no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/convolver.hpp",
        "fingerprint": "sha256:9dbf005fecd8c7cc7e23934b7922aafd2f32af1edfaf529d0171428e8d11ab68",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Uniform partitioned convolution engine with a lock-free live IR swap and an "
            "opt-in swap crossfade. docs/reference/modules.md documents it as a bounded DSP "
            "primitive a plugin drives from its own process() at a fixed block size, and its "
            "generator-facing shape is already published through the signal compatibility "
            "vocabulary, so it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/fir_filter.hpp",
        "fingerprint": "sha256:6f7610684f4b26bb9cd9cf258ec7131f6ecd9bf69fce36e4fa43caf22a1876df",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "General FIR filter over a linear sample history whose outputs are pulp::simd "
            "dot and correlate calls. A bounded DSP primitive a processor drives from its "
            "own process(); its coefficient generators and taps are documented in the "
            "signal guide, and it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/gain.hpp",
        "fingerprint": "sha256:26ea4471471e1af735f3d3e10d795212e9a351c89c50f39d45783802107a557c",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "GainT is a composable signal processor used by plugins and graph nodes; its "
            "optional smoothing API is implementation infrastructure rather than an "
            "independently advertised generator-facing capability."
        ),
    },
    {
        "include": "pulp/signal/smoothed_value.hpp",
        "fingerprint": "sha256:6d2a27eec926cbe11fecf51dcddebd91f431038ef08ab7067048fc0ee0397044",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "SmoothedValue is the bounded parameter-ramping primitive used by signal "
            "processors; its timing conversion is implementation infrastructure and "
            "is not an independently advertised generator-facing capability."
        ),
    },
    {
        "include": "pulp/signal/fixed_ir_convolver.hpp",
        "fingerprint": "sha256:80ba7f87cc92c3a7fb71238aea463f3839b977fe11877e80aeb029860edffe80",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Fixed-IR convolution that runs FirFilterT or PartitionedConvolverT, chosen "
            "once at prepare time by a pure policy. A bounded DSP primitive a processor "
            "drives from its own process() at a fixed block size, documented beside the "
            "partitioned convolver in the signal guide; it makes no installed agent "
            "capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/oversampling_fir.hpp",
        "fingerprint": "sha256:2579a2a2e987d5fc1a960d91fd42ea3d645097fb5d5fd96ac85ba94373cfcef0",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Linear-phase half-band and 2x FIR stages behind the Oversampler linear-phase "
            "lane, the drum output stage, character-delay hysteresis and the OTA cascade "
            "filter. Implementation infrastructure for those consumers rather than an "
            "advertised generator surface."
        ),
    },
    {
        "include": "pulp/signal/zero_latency_convolver.hpp",
        "fingerprint": "sha256:e3acca664df810a5465b0d33088783b16f1c15e00d203096d11d8281b55b831f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Zero-latency multilevel convolution engine (direct-form head on pulp::simd "
            "correlate plus FFT partitions). Like the uniform PartitionedConvolver it is "
            "a bounded DSP primitive a plugin drives from its own process(), documented "
            "in the space-convolution guide; it makes no installed agent capability claim "
            "of its own."
        ),
    },
    {
        "include": "pulp/signal/zero_latency_convolver_support.hpp",
        "fingerprint": "sha256:bac85695236bd9401d9b3e9e489c22ed06b7edc1032873dc07870994e57f5db6",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Design constants, schedule groups and per-cell state behind "
            "ZeroLatencyConvolverT. Support infrastructure for that engine rather than an "
            "advertised generator surface; it carries no capability claim of its own."
        ),
    },
    {
        "include": "pulp/audio/load_measurer.hpp",
        "fingerprint": "sha256:6208bb80a1ef427c9f69ea11a6f0911dfbd0ab832fe55328ecdd12034e4e5b10",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Real-time callback load telemetry used by host and format adapters. The "
            "AudioWorklet profile explicitly disables the unavailable clock while "
            "preserving the no-op measurement contract; this is shared runtime "
            "infrastructure rather than an independently advertised generator "
            "capability."
        ),
    },
    {
        "include": "pulp/audio/restored_path.hpp",
        "fingerprint": "sha256:5070b5aa15535869b72106ae976074d4e35b1dda6a8df9d303acfaabf4b9a7ec",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Confinement gate for file paths that arrive through restored host or preset "
            "state: resolves symlinks and admits a path only inside the directory the "
            "plugin may read from. Shared safety infrastructure for state restore, not an "
            "advertised generator capability."
        ),
    },
    {
        "include": "pulp/signal/convolver_messages.hpp",
        "fingerprint": "sha256:bf0a804475fb6f8879ad5d734f586c6b76c2d119215af65d370d250bb7364a08",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Audio-thread hand-off plumbing behind PartitionedConvolver: the per-IR state, "
            "the convolver's shared input history, the spectrum arena both keep their "
            "half spectra in, and the lock-free swapper that shuttles them between a "
            "worker thread and the audio thread over runtime::Handoff. "
            "Real-time ownership-transfer infrastructure for that engine rather than an "
            "advertised generator surface; it carries no capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/overlap_add_convolver.hpp",
        "fingerprint": "sha256:a673761c3cbeb7eecaaea03f8f49a663cff7fe63f8e422b8538b6c66bafd3307",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "The single-partition overlap-add ConvolverT, moved out of fft.hpp (which still "
            "includes it) with an unchanged interface. A one-block-latency convolution "
            "utility that runs its spectra in split form internally; it carries no "
            "capability claim of its own, PartitionedConvolver being the advertised engine."
        ),
    },
    {
        "include": "pulp/signal/convolver_non_uniform.hpp",
        "fingerprint": "sha256:598a096100daada3acac86a98d29856d23172b620dab4215349664d0dc600035",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Two-stage zero-latency partitioned convolution: a small-block head beside a "
            "K-times-larger tail, both PartitionedConvolver engines. A bounded DSP primitive "
            "a processor drives from its own process() at a fixed block size, documented "
            "with the convolution engines in the signal guide; it makes no installed agent "
            "capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/halfband_iir.hpp",
        "fingerprint": "sha256:e7a145259edac615236aba3fc08c1705a7a44633968e5bdb0d14598191a17fa7",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Closed-form elliptic half-band allpass designs, their pure response, group-delay "
            "and stopband evaluators, and the polyphase stage kernels OversamplerT cascades. "
            "Filter-design infrastructure behind the oversampler rather than an advertised "
            "generator surface; it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/oversampling.hpp",
        "fingerprint": "sha256:4bd334b7646a6d8c584e87bc877196d23557765387c131fd9259e1228fc7f94e",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Block-processing up/downsampler that runs a caller's nonlinearity at 2x-16x with "
            "minimum-phase IIR, linear-phase FIR or legacy biquad anti-aliasing and truthful "
            "latency reporting. A bounded DSP primitive a processor drives from its own "
            "process(), documented in the signal guide; it makes no installed agent "
            "capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/processor_duplicator.hpp",
        "fingerprint": "sha256:33de816a4f93227ff63d3e78e95cb43c3a40731a113548622a98e4653f177298",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Runs one mono processor instance per channel and dispatches to a processor's "
            "block path when it has one. Composition infrastructure for multichannel use of "
            "existing DSP rather than a generator surface; it makes no installed agent "
            "capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/svf.hpp",
        "fingerprint": "sha256:30e4e76d67700ee5e97934e2d5f1f8879ca82306b443990e3baae1c5d2e4c494",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Trapezoidal state-variable filter with lowpass/highpass/bandpass/notch modes, a "
            "pure design() for its coefficients, and a register-resident block path. A "
            "bounded DSP primitive documented in the signal guide; it makes no installed "
            "agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/korg35_filter.hpp",
        "fingerprint": "sha256:d6466500fb59e0612c1363b84787ec3ff4faf884e54d563a330cba87320d8e7f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Two-pole lowpass/highpass Sallen-Key-family filter with a saturating feedback path solved in zero-delay form; a change of mode restarts it from rest. A bounded DSP primitive documented in the signal guide; it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/diode_ladder_filter.hpp",
        "fingerprint": "sha256:381d92d35bce20345ed8fd1e9c4e938eb618de103733560e82932dfb07ce5a33",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Four-stage diode-coupled ladder lowpass with zero-delay feedback, a saturating resonance path and a bracketed Newton solve exposed as solve_loop(). A bounded DSP primitive documented in the signal guide; it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/antiderivative_iir.hpp",
        "fingerprint": "sha256:5a32e2c25423ddd8ba30551f059c6e7822b4abbf854375f75460e227ee8734a3",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Antiderivative antialiasing for static nonlinearities with an IIR kernel designed in partial-fraction form, tanh and hard-clip curve traits, and the Saturator adaa_iir policy built on it. A bounded DSP primitive documented in the signal guide; it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/audio/slice_point_analyzer.hpp",
        "fingerprint": "sha256:8df0af8bf567877dcb9c4c24c61a4f6892b4f669db50b737d14cc2c5096df09f",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Off-real-time slice-point analysis that merges detected or supplied onsets with beat-grid, silence, manual and loop markers, with an option to run onset detection first. Background analysis plumbing documented in the signal guide; it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/tpt_filter.hpp",
        "fingerprint": "sha256:cd609986cb32e4bc84723559661f3f60497f95644c1975d734abbd6aeea0669e",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "First-order topology-preserving-transform lowpass/highpass/allpass with "
            "per-sample and block paths. A bounded DSP primitive documented in the signal "
            "guide; it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/ladder_bank.hpp",
        "fingerprint": "sha256:4b69722977f1fc7c92ae2aff3d0864b5c264bdc49d4fa86fc9d5bdc51a4c44e9",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Runs N ladder-filter voices in lockstep structure-of-arrays lanes, each voice "
            "bit-identical to LadderFilter. A voice-processing primitive for polyphonic "
            "processors; it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/svf_bank.hpp",
        "fingerprint": "sha256:dd5bb565f4f7d127e47f135ebafffcb4ef9b7dc42393cfc88aabc07f2d62cdbc",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Runs N state-variable-filter voices in lockstep structure-of-arrays lanes with a "
            "per-voice mode, each voice bit-identical to Svf. A voice-processing primitive for "
            "polyphonic processors; it makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/waveshaper.hpp",
        "fingerprint": "sha256:414fae751de0700326a73c259418799514ef35bf134e15d2cf1f29a766719b53",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Static waveshaping curves (soft, hard, tanh, fold, sine fold) with a drive, as "
            "per-sample and buffer paths that agree bit for bit. A bounded DSP primitive; it "
            "makes no installed agent capability claim of its own."
        ),
    },
    {
        "include": "pulp/signal/character_delay.hpp",
        "fingerprint": "sha256:4fec2160a3df2ba53edb35b7af30a8ca16091ac27a928ec893997395803739d7",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Character delay engine shared by delay effects. Input samples that are not finite "
            "enter the loop as silence; the header advertises no generator capability."
        ),
    },
    {
        "include": "pulp/signal/spatial/binaural_panner.hpp",
        "fingerprint": "sha256:28ce1ddb0fb8215876553cc2314d07e13ecba5722aad8f02eebcfae04bfbd644",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Fixed-capacity binaural panner support for spatial rendering, with prepared delay "
            "and filter state. It is a realtime DSP primitive and does not advertise a separate "
            "installed agent capability."
        ),
    },
    {
        "include": "pulp/signal/spatial/hrtf.hpp",
        "fingerprint": "sha256:43fb302e821efeb8ddc67dc1c1d6ac1da531fddcc60143913a342d10587b1727",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Compact HRTF data and computed spherical-head fallback used by the spatial panner. "
            "This is fixed DSP support with no independent installed agent capability claim."
        ),
    },
    {
        "include": "pulp/signal/spatial/spatial_models.hpp",
        "fingerprint": "sha256:efc68d46c43912f004eab62cb8fd612d231d680e381f41b47ace648304d81308",
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": (
            "Prepared distance, occlusion, Doppler and first-order room geometry models for the "
            "spatial renderer. They are realtime support primitives without a separate capability."
        ),
    },
]
SURFACE_TOMBSTONES: list[dict[str, Any]] = []
CAPABILITY_TOMBSTONES: list[dict[str, Any]] = []
