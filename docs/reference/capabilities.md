# Capabilities Reference

A categorized inventory of what Pulp can do today. Each capability lists its current status, the module that provides it, and pointers to relevant documentation and examples.

**Status vocabulary**: `stable` | `usable` | `experimental` | `partial` | `planned` | `unsupported`

See [docs/guides/status-ladder.md](../guides/status-ladder.md) for the evidence rule on `usable` labels.

---

## Known Limitations

The following section is auto-generated from the `limitations:` block of `docs/status/support-matrix.yaml`. Run `python3 tools/docs_generate.py generate` to refresh.

<!-- generated:start id=limitations -->
### Known limitations (28 items across 20 capabilities)

| Capability | Limitation | Tracked in |
|---|---|---|
| `subsystems.host` | Host transport, offline render mode, 64-bit processing, every declared audio bus, the full MIDI map, plugin parameter feedback, and restart requests are implemented by the CLAP and VST3 slots. The AU slot accepts the same calls but still runs realtime with a single main bus, sees no host transport, and reports no parameter edits or restart requests. | [link](../guides/hosting.md#limits) |
| `subsystems.host` | A hosted plugin's process mode is fixed when it is prepared. A block whose ProcessContext says offline still runs in the mode the plugin was prepared in; SignalGraph::set_hosted_plugin_process_mode() takes effect at the next prepare(). | [link](../guides/hosting.md#process-mode-and-precision) |
| `subsystems.host` | Latency changes and restart requests are counted, not acted on: the host decides when to call SignalGraph::apply_plugin_restarts(), which re-prepares the whole graph under the usual no-process contract. | [link](../guides/hosting.md#restart-requests-and-latency-changes) |
| `subsystems.host` | VST3 plug-ins learn only the host name (IHostApplication has no vendor or version). VST3 controllers, channel pressure, pitch bend, and program change reach a plug-in only through its IMidiMapping; unmapped ones are dropped, and VST3 note expression is not sent. CLAP plugins receive MIDI 1.0 or CLAP note events, never the MIDI 2.0 dialect. | [link](../guides/hosting.md#midi) |
| `plugin_hosting.lv2` | The LV2 slot hosts instruments and effects through lilv (MIDI in and out, time:Position, patch parameters, worker, state, options, latency) but shows no plugin UI, feeds CV inputs silence, drops SysEx, and offers no state:mapPath or state:makePath, so state that refers to files does not restore. | [link](../guides/hosting.md#lv2-plugins) |
| `timeline_engine.cli_mcp` | The headless render path emits arrangement audio only; it does not instantiate hosted devices or MIDI instruments, and unknown plugin-delay compensation remains null rather than being invented. | [link](../guides/timeline-sdk.md#one-typed-edit-through-cli-and-mcp) |
| `timeline_engine.dawproject_import` | DAWproject import is a bounded linear subset: nested groups, warps, seconds-timed lanes, and unsupported timeline constructs fail the import rather than being dropped. | [link](../guides/timeline-sdk.md#optional-dawproject-importer) |
| `timeline_engine.dawproject_export` | DAWproject export is a bounded writer, not Tier-1 support: it emits flat tracks, beats-timed clips, inline notes, referenced audio, and a single tempo and meter. Markers, clip gain and fades, embedded media, mixer state, automation, devices, take lanes, and freeze are declared lost in the capability table and refused unless the caller accepts each concept by name. A neutral channel is emitted so a receiving DAW can register the track; that is not an export of the document's authored mixer state, which is still reported as dropped. | [link](../guides/timeline-sdk.md#optional-dawproject-exporter) |
| `timeline_engine.smf_interop` | Standard MIDI File import accepts format 0/1 with a metrical division, note on/off, and the tempo, time-signature, track-name, and end-of-track meta events; SMPTE divisions, format 2, and any other event fail the import unless the caller opts into ignoring non-note events. | [link](../guides/timeline-sdk.md#optional-standard-midi-file-interop) |
| `timeline_engine.smf_interop` | Raw SMF export strictly rejects unsupported clip, event, and time-grid shapes it visits, but it is not a project-wide loss audit. The separate smf-interchange adapter performs the full concept census and requires per-concept consent before omitting unsupported containers or project state, stripping note modifiers, quantizing velocity, or stepping tempo ramps; run_export appends a versioned loss manifest. | [link](../guides/timeline-sdk.md#optional-standard-midi-file-interop) |
| `timeline_engine.capture` | Capture owns fixed-capacity callback buffers only; device I/O, durable media publication, and submission of materialized Timeline commands remain application responsibilities. | [link](../guides/timeline-sdk.md#takes-comps-freeze-and-capture) |
| `formats.clap` | Bus 0 routes to Processor::process(), bus 1 routes to Processor::set_sidechain(), and descriptor-declared secondary output buses are routed through ProcessBuffers; a multi-out processor that overrides process(ProcessBuffers&) writes each aux output bus, while additional input buses beyond the sidechain are not exposed. | — |
| `formats.clap` | CLAP PARAM_MOD note_id/port/channel/key fields are accepted as parameter modulation but are not routed with per-note modulation scope. | — |
| `formats.vst3` | Bus 0, one sidechain input, and descriptor-declared secondary output buses are routed through ProcessBuffers; a multi-out processor that overrides process(ProcessBuffers&) writes each aux output bus, and single-output processors leave aux buses silent. | — |
| `formats.vst3` | Dynamic bus arrangements are limited to descriptor-declared bus counts and mono/stereo layouts; unsupported layouts require host-quirk silence accommodation. | — |
| `formats.vst3` | Controller and per-note expression input is host-mediated: CC, pitch bend, and channel aftertouch arrive when the host honors IMidiMapping hidden parameters, and per-note tuning/pressure/timbre arrive for MPE-enabled plug-ins through INoteExpressionController. There is no separate raw poly-pressure event route. | — |
| `formats.auv3` | MIDI arrives as raw bytes; no type dispatch to note/CC/pitchbend/aftertouch. | — |
| `formats.auv3` | iOS validation is stale — no on-device example or AVAudioSession ↔ C++ bridge. | — |
| `formats.lv2` | Atom sysex events are not routed — only 1–3-byte short MIDI messages in the atom input sequence reach Processor::process(). | — |
| `audio_io.wasapi` | Full-duplex render/capture is not exposed as one synchronized WASAPI device: a WasapiDevice wraps either one render endpoint or one capture endpoint, so callers that need synchronized input/output must open and synchronize two devices. | — |
| `audio_io.jack` | Server-backed open/start/stop smoke depends on a reachable JACK server and skips otherwise; JACK hotplug/device-manager policy remains pending. | — |
| `audio_file_codecs.extaudiofile` | Through FormatRegistry, .m4a and .aac use the codec's default AAC bitrate and .alac writes 16-bit ALAC; other settings need write_system_audio_file(). Multichannel AAC beyond stereo has no channel-layout control, and no metadata is written. | — |
| `audio_file_codecs.media_foundation` | Writes AAC in M4A only, mono or stereo at 44.1 or 48 kHz, at one of four bitrates (96, 128, 160 or 192 kbps); no ALAC, CAF or AIFF writing. Only the Windows CI build leg compiles it, and the round-trip test has not yet run on a Windows host. | — |
| `midi_io.coremidi` | MIDI 2.0 channel-voice input is flattened to MIDI 1.0 where representable; per-note and other unsupported UMP statuses are not delivered through MidiInputCallback. | — |
| `midi_io.win32_midi` | Default legacy mmeapi path has no Windows MIDI Services / MIDI 2.0 transport. Port changes are detected by polling once a second rather than by an operating-system notification, so a plug or unplug is reported up to a second late. SysEx input is routed via MIM_LONGDATA and long messages are joined across receive buffers. This path is compile-checked in CI and has not been exercised against Windows MIDI hardware. The opt-in WinRT MIDI 2.0 backend requires PULP_HAS_WINRT_MIDI and the Windows MIDI Services SDK. | — |
| `midi_io.alsa_midi` | Hotplug notifications depend on runtime libudev/udevd; when unavailable, the port-change callback is stored but will not fire, so clients must re-enumerate manually. | — |
| `platform_maturity.accessibility.windows` | Direct UIA client and screen-reader regression tests remain pending; provider tree, WM_GETOBJECT, and value/focus/name event helpers are implemented in source. | — |
| `platform_maturity.accessibility.linux` | Real AT-SPI registry/Orca signal receipt remains pending; per-widget Accessible/Component/Value objects and event-hook marshalling are loopback-tested on the session bus. | — |
<!-- generated:end id=limitations -->

---

## Plugin Formats

Pulp wraps a single `Processor` subclass and exposes it through multiple plugin format adapters.

| Capability | Status | Module | Docs | Examples |
|---|---|---|---|---|
| VST3 effect | usable | [format](modules.md#format) | [getting-started](../guides/getting-started.md) | pulp-gain, pulp-effect, pulp-compressor |
| VST3 instrument | usable | [format](modules.md#format) | | PulpTone, PulpPluck |
| Audio Unit v2 effect | usable | [format](modules.md#format) | [getting-started](../guides/getting-started.md) | pulp-gain, pulp-effect, pulp-compressor |
| Audio Unit v2 instrument | usable | [format](modules.md#format) | | PulpTone, PulpPluck |
| CLAP effect | usable | [format](modules.md#format) | | pulp-gain, pulp-effect, pulp-compressor |
| CLAP instrument | usable | [format](modules.md#format) | | PulpSynth |
| Standalone app | usable | [format](modules.md#format) | | pulp-gain |
| Headless host | usable | [format](modules.md#format) | [testing](../guides/testing.md) | |
| AU v3 (macOS + iOS) | usable | [format](modules.md#format) | | |
| LV2 (Linux) | experimental | [format](modules.md#format) | | |
| WAM v2 (Web) | experimental | [format](modules.md#format) | [web-plugins](../guides/web-plugins.md) | |
| WebCLAP (Web) | experimental | [format](modules.md#format) | | |
| AAX native (optional, macOS/Windows) | experimental | [format](modules.md#format) | [aax](../guides/aax.md) | pulp-gain |

Key headers: `pulp/format/processor.hpp`, `pulp/format/vst3_adapter.hpp`, `pulp/format/clap_adapter.hpp`, `pulp/format/headless.hpp`

AAX support is intentionally opt-in. It requires a developer-supplied AAX SDK,
is not bundled by Pulp, and is unsupported on Linux and Ubuntu.

### Known Limitations (plugin formats)

These are the production gaps currently tracked per adapter. The authoritative
list lives at `docs/status/support-matrix.yaml` under `format_limitations:`;
this section mirrors it for human readers. A status of `usable` means the
adapter compiles and loads — not that every host-facing feature is wired.

- **VST3** — Dynamic bus arrangements limited; `setBusArrangements` only
  renegotiates the primary stereo bus today. Descriptor-declared secondary
  output buses are routed through `ProcessBuffers`, so a multi-out processor
  that overrides `process(ProcessBuffers&)` writes each aux output bus.
- **CLAP** — Bus 0 routes to `Processor::process()` and bus 1 routes to
  `Processor::set_sidechain()`. Descriptor-declared secondary output buses are
  routed through `ProcessBuffers`, so a multi-out processor that overrides
  `process(ProcessBuffers&)` writes each aux output bus; additional input buses
  beyond the sidechain are not exposed through the simple `Processor` process
  surface. CLAP `PARAM_MOD` note identity fields are accepted but not routed
  with per-note modulation scope.
- **LV2** — Atom sysex is ignored; the `run()` loop only promotes 1–3-byte
  short MIDI messages out of the input atom sequence.
- **AAX** — The custom editor is wired (`CreateViewContainer` in
  `aax_effect_gui.cpp` attaches the shared plugin view host on macOS and
  Windows) but opt-in via `PULP_AAX_PLUGIN_WITH_GUI`, needs a Skia-enabled
  build, and has not been validated in Pro Tools; plugins declared with plain
  `PULP_AAX_PLUGIN` get the auto-generated parameter strip. AudioSuite
  instances run in offline process mode, but no `AAX_IHostProcessor` is
  registered and the role has not been exercised end-to-end. The SDK-gated AAX
  suites have never been built by Pulp's own build.
- **AUv3** — iOS jetsam pressure not modeled; heavy V8 / WebView workloads in
  the AUv3 process risk termination at ~50 MB.
- **WAM v2 / WebCLAP** — Browser origin sandbox only; no Pulp-side capability
  manifest yet, and the Pulp browser-host runtime wiring is still scaffolded.

If you hit a limitation not listed here, file an issue.

---

## Platforms

| Capability | Status | Module | Notes |
|---|---|---|---|
| macOS (ARM64) | usable | [platform](modules.md#platform) | Primary development platform |
| Windows | experimental | [platform](modules.md#platform) | WASAPI, Win32 MIDI, NSIS installer, CI |
| Linux | experimental | [platform](modules.md#platform) | ALSA, JACK, LV2, CI |
| iOS | experimental | [platform](modules.md#platform) | AVAudioSession, AUv3, UIKit, Metal |
| Web / WASM | experimental | [platform](modules.md#platform) | WAMv2 (Emscripten) and WebCLAP (wasi-sdk) plugins, both exercised in a headless-Chrome CI lane. Pulp's view tree also renders in the browser via Skia Ganesh on WebGL2. DSP is CPU-only today — GPU compute does not yet compile to wasm. Browser WebGPU does support compute shaders, so GPU DSP is reachable (compute in a Worker, blocks handed to the AudioWorklet over a SharedArrayBuffer ring); it is simply not wired yet. |

Key headers: `pulp/platform/detect.hpp`, `pulp/platform/native_handle.hpp`

---

## Audio I/O

| Capability | Status | Module | Docs |
|---|---|---|---|
| BufferView (non-owning channel pointer wrapper) | usable | [audio](modules.md#audio) | [modules](modules.md#audio) |
| Audio device enumeration and streaming (CoreAudio) | usable | [audio](modules.md#audio) | |
| Audio I/O timing + graph-latency snapshot (CoreAudio) | experimental | [audio](modules.md#audio) | [modules](modules.md#audio) |
| Audio file read/write | usable | [audio](modules.md#audio) | |
| WASAPI device I/O | experimental | [audio](modules.md#audio) | |
| ALSA device I/O | experimental | [audio](modules.md#audio) | |
| AVAudioSession (iOS) | experimental | [audio](modules.md#audio) | |
| Live Audio Inspector (RT output-boundary probe, dev window + JSON dump) | usable | [audio](modules.md#audio) | [audio-inspector](../guides/audio-inspector.md) |
| Audio Scope acquisition and measurements (`pulp.audio.scope.v1`, CLI/MCP live or offline WAV) | experimental | [audio](modules.md#audio) | [cli](cli.md#audio) |

Key headers: `pulp/audio/buffer.hpp`, `pulp/audio/device.hpp`, `pulp/audio/audio_io_timing.hpp`, `pulp/audio/audio_file.hpp`, `pulp/audio/wav_decoder.hpp`, `pulp/audio/audio_scope.hpp`

---

## MIDI I/O

| Capability | Status | Module | Docs |
|---|---|---|---|
| MidiEvent / MidiBuffer | usable | [midi](modules.md#midi) | [modules](modules.md#midi) |
| MIDI device I/O (CoreMIDI) | usable | [midi](modules.md#midi) | |
| MIDI file read/write | usable | [midi](modules.md#midi) | |
| Provider-neutral microtuning | usable | [midi](modules.md#midi) | Optional MTS-ESP session/SysEx provider and Scala SCL/KBM local-file provider |
| Fixed-capacity MIDI utility kernels | experimental | [midi](modules.md#midi) | Channel/filter/split, balanced note length, monophonic priority, CC mapping, and scale-aware MPE pitch |
| MIDI note/MPE to voice modulation adapter | experimental | [audio](modules.md#audio) | Reuses caller-owned voice slots and `VoiceModulationBuffer` |
| Win32 MIDI | experimental | [midi](modules.md#midi) | |
| ALSA Raw MIDI | experimental | [midi](modules.md#midi) | |

Key headers: `pulp/midi/message.hpp`, `pulp/midi/buffer.hpp`, `pulp/midi/device.hpp`, `pulp/midi/midi_file.hpp`, `pulp/midi/tuning.hpp`, `pulp/midi/mts_esp_tuning.hpp`, `pulp/midi/scala_tuning.hpp`, `pulp/midi/utility_kernels.hpp`, `pulp/audio/midi_voice_modulation_adapter.hpp`

---

## DSP / Signal Processing

All signal processors live in the `signal` module. Each is a standalone, stateless-friendly C++ class.

| Capability | Status | Module | Examples |
|---|---|---|---|
| Gain | usable | [signal](modules.md#signal) | pulp-gain |
| ADSR envelope | usable | [signal](modules.md#signal) | PulpSynth |
| Biquad filter | usable | [signal](modules.md#signal) | pulp-effect |
| Six-band parametric EQ | usable | [signal](modules.md#signal) | eq-curve-demo |
| State-variable filter (SVF) | usable | [signal](modules.md#signal) | |
| Ladder filter | usable | [signal](modules.md#signal) | PulpSynth |
| Linkwitz-Riley crossover | usable | [signal](modules.md#signal) | |
| Oscillator | usable | [signal](modules.md#signal) | pulp-tone, PulpSynth |
| Delay line | usable | [signal](modules.md#signal) | pulp-effect |
| Chorus | usable | [signal](modules.md#signal) | |
| Phaser | usable | [signal](modules.md#signal) | |
| Compressor | usable | [signal](modules.md#signal) | pulp-compressor |
| Noise gate | usable | [signal](modules.md#signal) | |
| Reverb | usable | [signal](modules.md#signal) | pulp-effect |
| Waveshaper | usable | [signal](modules.md#signal) | |
| Panner | usable | [signal](modules.md#signal) | |
| Oversampling | usable | [signal](modules.md#signal) | |
| FFT | usable | [signal](modules.md#signal) | |
| Windowing functions | usable | [signal](modules.md#signal) | |
| SmoothedValue | usable | [signal](modules.md#signal) | |
| Modal synthesis bank + strike/pickup weighting | usable | [signal](modules.md#signal) | modal specification fixtures |
| Versioned modal-spec JSON loading and validation | usable | [signal](modules.md#signal) | modal specification fixtures |
| Circuit-derived bridged-T resonator | usable | [signal](modules.md#signal) | |
| Explicit frequency/Q resonator bank | usable | [signal](modules.md#signal) | Processor-composition primitive; no standalone Forge node |
| Race-free spectral delay matrix | usable | [signal](modules.md#signal) | Processor-composition primitive; frame-boundary table publication |
| Band-limited square-oscillator bank | usable | [signal](modules.md#signal) | |

Key headers: all under `pulp/signal/` -- e.g., `pulp/signal/compressor.hpp`,
`pulp/signal/modal_bank.hpp`, `pulp/signal/modal_spec.hpp`,
`pulp/signal/bridged_t_resonator.hpp`, `pulp/signal/explicit_q_resonator_bank.hpp`,
`pulp/signal/spectral_delay_matrix.hpp`, `pulp/signal/osc/va.hpp`

Oscillators live in `pulp/signal/osc/`: a phase accumulator, the polyBLEP/BLAMP
kernels, and the virtual-analog shapes built from them, with hard sync and
through-zero FM. The older `pulp/signal/oscillator.hpp` is superseded and kept
for existing callers.

---

## DSP DSLs

| Capability | Status | Module | Docs | Examples |
|---|---|---|---|---|
| FaustProcessor with Pulp reference DSPs + optional external codegen | experimental | [dsl](modules.md#dsl) | [faust guide](../guides/faust.md), [pulp-dsl contract](../contracts/pulp-dsl-v1.md) | faust-gain, faust-filter, faust-tremolo |
| Cmajor external-toolchain support lane | experimental | [dsl](modules.md#dsl) | [cmajor guide](../guides/cmajor.md), [pulp-dsl contract](../contracts/pulp-dsl-v1.md) | cmajor-gain (source-only) |
| JSFX bounded subset support lane | experimental | [dsl](modules.md#dsl) | [jsfx guide](../guides/jsfx.md), [pulp-dsl contract](../contracts/pulp-dsl-v1.md) | jsfx-gain, jsfx-tremolo, jsfx-delay (source-only) |

Key headers: `pulp/dsl/dsl_processor.hpp`, `pulp/dsl/faust_processor.hpp`

---

## Native Components

Opt-in native-language audio components behind a language-neutral C ABI (Rust
first). OFF by default — a default build needs no Rust toolchain. See the
[native-components reference](native-components.md) for scope, the C-ABI contract,
and the iOS static-only limits.

| Capability | Status | Module | Docs | Examples |
|---|---|---|---|---|
| Rust/C/Zig DSP behind a C++ `Processor` adapter via a private C-shaped FFI | experimental | [format](modules.md#format) | [native-components](native-components.md) | rust-gain (opt-in) |
| Native non-RT domain logic behind `EditorBridge` | experimental | [view](modules.md#view) | [native-components](native-components.md), [editor-bridge](editor-bridge.md) | |
| One named SignalGraph audio edge probe (source-side peak/RMS) | experimental | [host](modules.md#host) | [graph-edge-probes](../guides/graph-edge-probes.md) | serial executor only; quiescent attach/detach (caller contract, not enforced); bounded 256-record ring; control and event probes via C++ API, CLI control requests refuse |
| Source-built custom `SignalGraph` nodes (toward `pulp_node_v1` C ABI) | experimental | [host](modules.md#host) | [node-abi](node-abi.md), [signal-graph](signal-graph.md) | |
| Bake a lowerable `SignalGraph` into an optimized `BakedGraphProcessor` (bit-identical to live) | usable | [host](modules.md#host) | [signal-graph](signal-graph.md#baking-a-graph-to-a-shippable-artifact) | in-process `bake()`, trusted |
| Signed on-disk `.pulpbake` artifact (`write_baked_signed` / verify-before-parse `load_baked`) | usable | [host](modules.md#host) | [signal-graph](signal-graph.md#baking-a-graph-to-a-shippable-artifact) | Ed25519 trust-set; no unsigned load; stateful custom nodes require matching create/load lifecycle |
| Live plugin-instance swap in a `SignalGraph` node while audio plays (`set_node_live_swap_policy` / `stage_plugin_replacement` / `prepare_swap`) | usable | [host](modules.md#host) | [signal-graph](signal-graph.md#live-plugin-swap) | opt-in, fail-closed; loads no new code (no trust surface); eager-prepare fallback |

---

## State and Automation

| Capability | Status | Module | Docs | Examples |
|---|---|---|---|---|
| ParamValue (lock-free atomic float) | stable | [state](modules.md#state) | [modules](modules.md#state) | all |
| ParamInfo (metadata, range, units) | stable | [state](modules.md#state) | | all |
| ParamRange (normalize / denormalize, linear + skew/symmetric shaped) | stable | [state](modules.md#state) | | |
| StateStore (centralized parameter registry) | stable | [state](modules.md#state) | | all |
| Parameter groups | stable | [state](modules.md#state) | | |
| Binding (reactive UI-parameter link) | stable | [state](modules.md#state) | | |
| Gesture begin/end (host undo grouping) | stable | [state](modules.md#state) | | |
| State serialization / deserialization | stable | [state](modules.md#state) | | |
| CLAP modulation offset | stable | [state](modules.md#state) | | |
| Change listeners | stable | [state](modules.md#state) | | |

Key headers: `pulp/state/parameter.hpp`, `pulp/state/store.hpp`, `pulp/state/binding.hpp`

---

## View / UI

### Core

| Capability | Status | Module | Docs |
|---|---|---|---|
| View hierarchy (tree, bounds, hit-testing) | usable | [view](modules.md#view) | [modules](modules.md#view) |
| Flex layout (full CSS Flexbox L1) | usable | [view](modules.md#view) | [web-compat](../guides/web-compat.md) |
| Grid layout (CSS Grid L1 — templates, fr, gaps) | usable | [view](modules.md#view) | |
| Theme system (color/dimension tokens, inheritance) | usable | [view](modules.md#view) | [design-tokens](../guides/design-tokens.md) |
| JS scripting (QuickJS default, V8 and JavaScriptCore available) | usable | [view](modules.md#view) | [js-bridge](js-bridge.md) |
| Hot reload | partial | [view](modules.md#view) | Scripted UI live reload is runtime-validated in the standalone macOS lane. Plugin targets can load `UI_SCRIPT`, but live reload is not yet guaranteed across hosts/platforms. |
| Screenshot capture (headless PNG) | partial | [view](modules.md#view) | Native on mac/iOS; Windows/Linux/Android require a host-registered provider via `set_screenshot_provider`. |
| Component inspector | usable | [view](modules.md#view) | |
| Animation (FrameClock, ValueAnimation, motion tokens) | usable | [view](modules.md#view) | [animation](../guides/animation.md) |
| Design export (JSON, SVG) | usable | [view](modules.md#view) | |
| App framework (commands, menus, key bindings) | usable | [view](modules.md#view) | |
| Interactive AI design tool (`pulp design`) | experimental | [view](modules.md#view) | [cli](cli.md#design) |
| Design debug harness (`pulp design-debug`) | experimental | [view](modules.md#view) | [cli](cli.md#design-debug) |

### Widgets

| Capability | Status | Module | Notes |
|---|---|---|---|
| Knob, Fader, Toggle, Checkbox, ToggleButton | usable | [view](modules.md#view) | Full interaction + accessibility roles |
| Label (multi-line, text-transform, decoration) | usable | [view](modules.md#view) | |
| TextEditor (selection, clipboard, undo, IME) | usable | [view](modules.md#view) | |
| ComboBox (dropdown, keyboard nav) | usable | [view](modules.md#view) | |
| ListBox (virtualized, scroll, keyboard) | usable | [view](modules.md#view) | |
| ScrollView (smooth scroll, fade bars) | usable | [view](modules.md#view) | |
| Meter (RMS + peak hold), ProgressBar | usable | [view](modules.md#view) | |
| XYPad, WaveformView, SpectrumView | usable | [view](modules.md#view) | |
| ImageView | usable | [view](modules.md#view) | File-backed decode with placeholder fallback |
| TreeView, Tooltip, Panel, Icon | usable | [view](modules.md#view) | |
| SpectrogramView (scrolling STFT) | usable | [view](modules.md#view) | |
| MultiMeter, CorrelationMeter | usable | [view](modules.md#view) | |
| PresetBrowser (search, categories, nav) | usable | [view](modules.md#view) | |
| CodeEditor (syntax-highlighted viewer) | experimental | [view](modules.md#view) | Tokenizer and gutter are real and tested. Not editable: no key or mouse handling, `insert_text` only appends, `set_markers` is a no-op. Use Monaco in a WebView (`examples/webview-monaco`) for editing. |
| MidiKeyboard (display + interaction) | usable | [view](modules.md#view) | |
| WaveformEditor (selection, zoom, regions) | usable | [view](modules.md#view) | |
| EqCurveView (draggable band handles) | usable | [view](modules.md#view) | |
| FileBrowser, FileDropZone | usable | [view](modules.md#view) | |
| GraphEditorView (canvas-based node editor) | usable | [view](modules.md#view) | SignalGraph UI |
| ConcertinaPanel, SplitView, Breadcrumb, Toolbar | usable | [view](modules.md#view) | |
| ColorPicker, Lasso, PropertyList | usable | [view](modules.md#view) | |
| CanvasWidget (25 draw commands) | usable | [view](modules.md#view) | [custom-rendering](../guides/custom-rendering.md) |
| ModulationMatrixWidget (source-to-destination routes) | usable | [view](modules.md#view) | [widgets](widgets.md#audio-specific) |
| TableListBox (sortable columns) | partial | [view](modules.md#view) | Click-to-sort columns and themed rows are implemented; built-in table scrolling/scrollbar remains planned |
| A/B compare | planned | [view](modules.md#view) | Not implemented yet |

### Web-Compat Layer

| Capability | Status | Module | Docs |
|---|---|---|---|
| document.createElement / appendChild / remove | usable | [view](modules.md#view) | [web-compat](../guides/web-compat.md) |
| element.style (81 CSS properties) | usable | [view](modules.md#view) | [web-compat](../guides/web-compat.md) |
| CSS calc() / min() / max() / clamp() | usable | [view](modules.md#view) | |
| CSS unit resolution (em, rem, %, vw, vh) | usable | [view](modules.md#view) | |
| CSS colors (L4: hex, rgb, hsl, 148 named) | usable | [view](modules.md#view) | |
| StyleSheet (class rules, pseudo-classes) | usable | [view](modules.md#view) | |
| Selectors (:nth-child, :not, descendant, child) | usable | [view](modules.md#view) | |
| closest / matches / innerHTML | usable | [view](modules.md#view) | |
| matchMedia (responsive breakpoints) | usable | [view](modules.md#view) | |
| Pointer events (W3C Level 2) | usable | [view](modules.md#view) | [js-bridge](js-bridge.md) |
| Gesture events (scale, rotation) | partial | [view](modules.md#view) | macOS trackpad gestures shipped; iOS multi-touch gesture analysis is still incomplete |

### Platform Maturity

| Capability | Status | Platform | Notes |
|---|---|---|---|
| Cursor management (7 styles) | usable | macOS | NSCursor in mouseMoved |
| Tab focus traversal | usable | all | Tab/Shift+Tab cycles focusable views |
| VoiceOver accessibility | partial | macOS | Plug-in editor view only (NSAccessibilityElement + AccessRole); the standalone window host exposes no tree |
| VoiceOver accessibility | partial | iOS | UIAccessibilityElement names, roles and values; slider increment/decrement is a no-op |
| TalkBack accessibility | experimental | Android | JNI bridge maps role, label and value, but TalkBack sees one host node, not individual widgets |
| UIA accessibility | partial | Windows | Provider tree and event helpers exist, but no window host forwards WM_GETOBJECT, so screen readers cannot reach them; direct UIA client regression pending |
| AT-SPI accessibility | partial | Linux | Direct D-Bus provider exposes per-widget tree/value paths for the SDL standalone host only, with loopback tests; plug-in editors expose nothing |
| Slider increment/decrement actions | planned | all | `on_accessibility_adjust` has no widget implementations |
| IME composition (marked text) | usable | macOS | Full NSTextInputClient |
| Right-click context menu | partial | all | on_context_menu/registerContextMenu fire; view-tree ContextMenu is actionable; native showContextMenu currently renders only on macOS and does not report selection |
| Keyboard shortcuts | usable | all | registerShortcut bridge |
| Reveal in file manager | partial | macOS, Windows, Linux | `reveal_in_file_manager()` selects the item in Finder or Explorer; Linux opens the containing folder through `xdg-open` and reports `opened_containing_folder`; iOS/Android report `unsupported` |
| File dialogs (open, save, folder, multi-folder) | partial | macOS, Windows, Linux | macOS NSOpenPanel/NSSavePanel; opt-in Windows IFileDialog and Linux xdg-desktop-portal backends via `FileDialog::install_native_backend()` |
| Drag and drop | usable | macOS | File + text drop targets |
| Plugin view hosting | usable | macOS/iOS, Windows, Linux | Native NSView/UIView/HWND/X11 plugin-editor hosts. Windows requires Skia; Linux requires Skia + X11 and degrades to headless capture when no display is available. Android/custom targets still require a host-registered `PluginViewHost::Factory`. Native child attach/bounds/detach inside plugin editors is built in on macOS/iOS only; non-Apple child embedding remains factory-backed. |
| Native child view embedding (WindowHost) | partial | macOS + factory-backed non-Apple | Built-in standalone support is macOS-only. Built-in iOS `WindowHost` does not expose the embedding handles. Windows/Linux/Android require a host-registered `WindowHost::Factory` that implements attach/bounds/detach. |
| SDL window host | partial | all | Cross-platform windowing via SDL3. SDL does not provide first-party native child embedding; non-Apple platforms require a host-registered `WindowHost::Factory` for native presentation. Recording-canvas-only for now. |

Key headers: `pulp/view/view.hpp`, `pulp/view/widgets.hpp`, `pulp/view/theme.hpp`, `pulp/view/script_engine.hpp`, `pulp/view/widget_bridge.hpp`

---

## Rendering / GPU

| Capability | Status | Module | Docs |
|---|---|---|---|
| Dawn/Metal GPU surface | experimental | [render](modules.md#render) | [modules](modules.md#render) |
| Skia Graphite rendering | experimental | [render](modules.md#render) | |
| Dawn/Metal iOS surface | experimental | [render](modules.md#render) | |
| Dawn/D3D12 surface (Windows) | experimental | [render](modules.md#render) | Surface creation implemented, not runtime-validated |
| Dawn/Vulkan surface (Linux) | experimental | [render](modules.md#render) | X11 surface creation implemented; Wayland extraction exists but presentation is not wired; not runtime-validated |
| CoreGraphics fallback | usable | [render](modules.md#render) | Default render path on macOS |
| Native 3D (glTF import, offscreen render) | experimental | [render](modules.md#render) | `core/scene` imports glTF via fastgltf; `Renderer3D` (`core/render/src/renderer3d.cpp`) renders to RGBA/PNG readback on Dawn. Wrapped half-Lambert-style diffuse, one light per type (directional, point, spot); PBR inputs approximated. No live on-screen 3D viewport. Tests: `pulp-test-renderer3d`, `pulp-test-scene3d`. |
| Three.js in Views (`navigator.gpu` bridge) | experimental | [view](modules.md#view) | Real `three.webgpu.js` renders through a record-and-replay `navigator.gpu` shim over Dawn: macOS desktop demo (`examples/threejs-native-demo`, `pulp-test-threejs-bridge`) and iOS AUv3 under JavaScriptCore (`examples/ios-auv3-jsc-threejs`, simulator build documented, not device-validated). Buffer bytes are copied through JS arrays; no GPU readback or page-level compute. |
| Skia Ganesh on WebGL2 (browser) | experimental | [render](modules.md#render) | The wasm render path. Paints `core/view`'s widget tree into a browser canvas, driven by a `requestAnimationFrame` render loop; DOM pointer/key events are translated into the View tree. |

Native GPU rendering is **Skia Graphite over Dawn**. The browser is the one
exception: the published Skia wasm slice is **Ganesh on WebGL2** and ships no
Dawn at all, so Graphite/Dawn-on-wasm is not what runs there. The backend is
confined to `core/render/src/skia_surface_ganesh.cpp` — nothing above the render
boundary knows which one it got. WebGL context loss is handled (the surface
reports unavailable, the loop keeps pumping, and Ganesh is rebuilt on restore),
and a browser without a WebGL2 context is a supported configuration that the host
page must be prepared to fall back from
(`pulp::view::web::browser_host_gpu_available()`).

Key headers: `pulp/render/gpu_surface.hpp`, `pulp/render/skia_surface.hpp`, `pulp/view/web/web_event_translate.hpp`

---

## GPU Audio

Offload heavy DSP to the GPU from a real-time `process()` block via a
fixed-latency, lock-free bridge. The GPU node implementations are gated on the
GPU render stack (`pulp::render`); the `GpuAudioTransport` bridge and the public
node classes still compile in a non-GPU build and report `gpu_available() ==
false`, falling back to the `signal::*` CPU path.

| Capability | Status | Module | Docs |
|---|---|---|---|
| GPU audio transport (fixed-latency RT↔GPU bridge) | experimental | [gpu_audio](modules.md#gpu_audio) | [GPU Audio SDK](../guides/gpu-audio-sdk.md) |
| GPU convolution (`GpuConvolver`) | experimental | [gpu_audio](modules.md#gpu_audio) | [SuperConvolver example](../examples/super-convolver.md) |
| GPU spectral toolkit (STFT / freeze / morph) | experimental | [gpu_audio](modules.md#gpu_audio) | [Spectral Lab example](../examples/spectral-lab.md) |
| GPU WaveNet neural-inference primitive | experimental | [render](modules.md#render) | [GPU NAM example](../examples/gpu-nam.md) |

Key headers: `pulp/gpu_audio/gpu_audio_transport.hpp`, `pulp/gpu_audio/gpu_convolver.hpp`, `pulp/gpu_audio/gpu_wavenet.hpp`, `pulp/render/gpu_compute.hpp`

**Not available on the web.** No GPU-compute code compiles to wasm. The Skia wasm
slice is Ganesh on WebGL2, and WebGL2 has no compute shaders, so a plugin with a
GPU engine runs its **CPU** engine in the browser (SuperConvolver's WAM/WebCLAP
builds run the CPU `PartitionedConvolver`). A GPU-DSP lane in the browser would
need WebGPU in a dedicated worker; that is not implemented. Note also that GPU is
not automatically faster than CPU for audio — a measurement found a competent
CPU implementation beats or ties the GPU at all musical settings.

---

## Canvas / 2D Drawing

| Capability | Status | Module | Docs |
|---|---|---|---|
| Canvas abstraction (paths, fills, strokes, text) | usable | [canvas](modules.md#canvas) | [modules](modules.md#canvas) |
| RecordingCanvas (command capture for testing) | usable | [canvas](modules.md#canvas) | |
| CoreGraphics backend | usable | [canvas](modules.md#canvas) | |
| Skia backend | experimental | [canvas](modules.md#canvas) | |
| SVG rendering | experimental | [canvas](modules.md#canvas) | |
| Effects (shadow, blur, gradients) | usable | [canvas](modules.md#canvas) | |
| Backend capability query (`Canvas::supports(CanvasCapability)`) | usable | [canvas](modules.md#canvas) | |

Key headers: `pulp/canvas/canvas.hpp`, `pulp/canvas/cg_canvas.hpp`, `pulp/canvas/skia_canvas.hpp`, `pulp/canvas/svg.hpp`, `pulp/canvas/view_effect.hpp`

---

## Runtime Primitives

| Capability | Status | Module | Docs |
|---|---|---|---|
| SeqLock (coherent multi-field reads) | stable | [runtime](modules.md#runtime) | [architecture](../concepts/architecture.md) |
| TripleBuffer (latest-value publication) | stable | [runtime](modules.md#runtime) | [architecture](../concepts/architecture.md) |
| SPSCQueue (single-producer single-consumer FIFO) | stable | [runtime](modules.md#runtime) | |
| ActivityChannel (realtime-to-UI occurrence feedback) | stable | [runtime](modules.md#runtime) | [runtime guide](../guides/modules/runtime.md#activitychannel) |
| SpscRingIndex (lock-free ring index; the `<pulp/runtime/spsc_ring_index.hpp>` type behind a ring buffer) | stable | [runtime](modules.md#runtime) | |
| ScopeGuard | stable | [runtime](modules.md#runtime) | |
| Logging | stable | [runtime](modules.md#runtime) | |
| Assertions | stable | [runtime](modules.md#runtime) | |

Key headers: `pulp/runtime/activity_channel.hpp`, `pulp/runtime/seqlock.hpp`, `pulp/runtime/triple_buffer.hpp`, `pulp/runtime/spsc_queue.hpp`, `pulp/runtime/log.hpp`

---

## Events

| Capability | Status | Module | Docs |
|---|---|---|---|
| Event loop | usable | [events](modules.md#events) | [modules](modules.md#events) |
| Timers | usable | [events](modules.md#events) | |

Key headers: `pulp/events/event_loop.hpp`, `pulp/events/timer.hpp`

---

## Platform Services

| Capability | Status | Module |
|---|---|---|
| OS detection | usable | [platform](modules.md#platform) |
| Clipboard access | partial | [platform](modules.md#platform) |
| Native file dialogs | partial | [platform](modules.md#platform) |
| Popup menus | usable | [platform](modules.md#platform) |
| Native window handle | usable | [platform](modules.md#platform) |

Key headers: `pulp/platform/detect.hpp`, `pulp/platform/clipboard.hpp`, `pulp/platform/file_dialog.hpp`, `pulp/platform/popup_menu.hpp`

---

## OSC (Open Sound Control)

| Capability | Status | Module | Docs |
|---|---|---|---|
| OSC 1.0 message encode/decode | experimental | [osc](modules.md#osc) | [modules](modules.md#osc) |
| UDP sender | experimental | [osc](modules.md#osc) | |
| UDP receiver | experimental | [osc](modules.md#osc) | |

Key header: `pulp/osc/osc.hpp`

---

## Creative Timeline Engine

The Timeline stack is an experimental, installed SDK surface. Its model,
playback, and tooling layers are independently usable; the application retains
device I/O, media publication, plugin instantiation, and UI ownership.

| Capability | Status | Module | Docs | Examples |
|---|---|---|---|---|
| Immutable project model, typed transactions, undo/redo | experimental | [timeline](modules.md#timeline) | [Timeline SDK](../guides/timeline-sdk.md) | [Timeline Phase 1](../examples/timeline-phase1.md) |
| Canonical snapshots, release downgrade, bounded project peek | experimental | [timeline](modules.md#timeline) | [Timeline SDK](../guides/timeline-sdk.md#peek-before-loading) | |
| Crash-consistent native `FileJournal` | experimental | [timeline](modules.md#timeline) | [Timeline SDK](../guides/timeline-sdk.md#durable-journals) | |
| Tempo/meter transport and immutable playback programs | experimental | [playback](modules.md#playback) | [Timeline SDK](../guides/timeline-sdk.md) | [Timeline Phase 1](../examples/timeline-phase1.md) |
| Arrangement audio, note, and automation rendering | experimental | [playback](modules.md#playback) | [Timeline SDK](../guides/timeline-sdk.md) | [multitrack arrangement](../examples/timeline-phase1.md#multitrack-arrangement) |
| Versioned registered clip content with trusted, bounded note-renderer hooks | experimental | [timeline](modules.md#timeline) / [playback](modules.md#playback) | [Timeline SDK](../guides/timeline-sdk.md#compile-registered-content-with-a-trusted-renderer) | [installed SDK consumer](https://github.com/Generous-Corp/pulp/tree/main/examples/timeline-sdk-consumer); note output and reset state only, 4096-note fragment cap, trimmed nesting and nondefault-production wire serialization refused |
| Audible playhead scrubbing (repeated transport windows) | experimental | [playback](modules.md#playback) | [Timeline SDK](../guides/timeline-sdk.md#scrubbing-the-playhead) | |
| Takes, comp selection, and sealed track freeze | experimental | [timeline](modules.md#timeline) / [playback](modules.md#playback) | [Timeline SDK](../guides/timeline-sdk.md#takes-comps-freeze-and-capture) | |
| Bounded audio/MIDI capture and recording commit | experimental | [playback](modules.md#playback) | [Timeline SDK](../guides/timeline-sdk.md#takes-comps-freeze-and-capture) | |
| DAWproject linear-subset import | experimental | [timeline](modules.md#timeline) | [Timeline SDK](../guides/timeline-sdk.md#optional-dawproject-importer) | [SDK consumer source](https://github.com/Generous-Corp/pulp/tree/main/examples/timeline-sdk-consumer) |
| DAWproject bounded export (per-concept consent + loss manifest) | experimental | [dawproject](modules.md#dawproject) / [interchange](modules.md#interchange) | [Timeline SDK](../guides/timeline-sdk.md#optional-dawproject-exporter) | [interchange matrix](interchange-matrix.md#dawproject) |
| Standard MIDI File strict import/export plus consent-gated export | experimental | [smf](modules.md#smf) / [interchange](modules.md#interchange) | [Timeline SDK](../guides/timeline-sdk.md#optional-standard-midi-file-interop) | [interchange matrix](interchange-matrix.md#standard-midi-file) |
| `pulp seq` schema/validate/explain/apply/import/export and `pulp render` | experimental | Tooling | [CLI](cli.md#seq) | |
| Ten Timeline MCP operations, including bounded session diff/undo/redo, + Claude Timeline skill | experimental | Agent tooling | [Claude plugin](../guides/claude-code-plugin.md) | |
| `SequenceProcessor` plugin-format adapter | experimental | [sequence](modules.md#sequence) | [Timeline SDK](../guides/timeline-sdk.md#optional-plugin-format-adapter) | |

The headless CLI/MCP renderer resolves sealed local assets and renders
arrangement audio to Float32 WAV. It does not instantiate hosted devices or
MIDI instruments and does not invent plugin-delay compensation. The
DAWproject importer accepts a fail-closed linear subset rather than silently
downgrading arbitrary sessions.

---

## Agent / Automation

The checked baseline and stable capability IDs for the in-progress development
inspector are documented in
[Development inspector capabilities](development-inspector-capabilities.md).

| Capability | Status | Docs | Notes |
|---|---|---|---|
| Repo-level MCP server (`pulp-mcp`) | experimental | | Project/repo automation server in `tools/mcp/pulp_mcp.cpp`; not a per-plugin control surface |
| Plugin CLI harness pattern | usable | [cli](cli.md) | `tools/plugin-cli/plugin_cli.hpp`; usable for batch/headless workflows, but not auto-generated for every plugin |
| Per-plugin/app MCP control contract | planned | [claim-audit-baseline](claim-audit-baseline.md) | Not a shipped default capability |

---

## Tooling / CLI

The `pulp` CLI wraps common development workflows.

| Capability | Status | Docs |
|---|---|---|
| `pulp build` (configure + build) | usable | [cli](cli.md) |
| `pulp test` (run test suite) | usable | [cli](cli.md) |
| `pulp validate` (pluginval, clap-validator, auval, optional AAX validator) | usable | [cli](cli.md) |
| `pulp status` (show project info, build state, source counts) | usable | [cli](cli.md) |
| `pulp clean` (remove build directory) | usable | [cli](cli.md) |
| `pulp ship sign` | usable | [cli](cli.md) |
| `pulp ship package` | usable | [cli](cli.md) |
| `pulp ship check` | usable | [cli](cli.md) |
| `pulp docs` (local docs lookup) | usable | [cli](cli.md) |
| `pulp create` (new project from template) | usable | [cli](cli.md) |
| `pulp run` (launch standalone binary) | usable | [cli](cli.md) |
| `pulp upgrade` (self-update) | usable | [cli](cli.md) |
| `pulp doctor` (check system dependencies) | usable | [cli](cli.md) |
| `pulp inspect` (deprecated profiles alias + offline artifact audit) | experimental | [cli](cli.md) |
| `pulp audit` (dependency license check) | usable | [cli](cli.md) |
| `pulp add` (add dependency) | usable | [cli](cli.md) |
| `pulp cache` (build cache management) | usable | [cli](cli.md) |
| `pulp design` (interactive AI design tool) | experimental | [cli](cli.md) |
| `pulp design-debug` (design debug harness) | experimental | [cli](cli.md) |
| `pulp import-design` (import from external design tools) | experimental | [cli](cli.md) |
| `pulp import-design --from designmd` (Google DESIGN.md import, Apache-2.0; tokens only) | partial | [imports/designmd](imports/designmd.md) |
| `pulp export-tokens` (export design tokens) | experimental | [cli](cli.md) |
| `pulp seq` (validate, explain, and transactionally edit Timeline projects) | experimental | [cli](cli.md#seq) |
| `pulp render` (device-free Timeline arrangement render) | experimental | [cli](cli.md#render) |
| `pulp ci-local` (local CI runner — Mac + VM validation) | experimental | [local-ci](../guides/local-ci.md) |

---

## Agent capability manifest

SDK installs include `share/pulp/agent-capabilities.json`, a versioned,
multi-domain inventory of public APIs intended for generators and agents. Each
curated row provides a stable key, per-capability contract version and digest,
support status, evolution state, typed C++ bindings and exported targets, RT
class, lifecycle, state and seed model, data domains, units, and
latency/tail/scheduling categories. Signal rows may reference a semantic node
key in `forge-catalog.json`; they never copy that catalog's numeric ranges,
defaults, choices, or product policy.

Official release SDKs additionally include
`share/pulp/agent-capability-handoff.json`. This schema-validated marker binds
the release's exact source commit and platform to the SHA-256 of the installed
`bin/pulp-import-design` executable and to both the exact installed capability
manifest content and its byte hash. Release packaging and archive inspection
fail closed if the handoff, importer, manifest, or either installed schema is
missing or disagrees. Consumers should verify this marker from their selected
SDK rather than combining a manifest or importer from another checkout.
The handoff is schema v2: it records `ui_from_vellum`, and `importer` is `null`
exactly when that is true, because an SDK whose UI comes from Vellum ships no
Pulp design importer. It still binds the capability manifest. Handoffs from
before v2 (`pulp.agent-capability-handoff.v1`) always describe an SDK with
Pulp's own UI and an importer.

Schema minor 1 adds the required feature `determinism-contract-v1`. Its
per-row `determinism` object is deliberately separate from `seed_model` and
answers four different questions:

- `repeatability` is `bit_exact`, `tolerance_bounded`, `statistical`, or
  `not_promised` for identical declared inputs and initial state;
- `block_partition` says whether results are `invariant`, require the same
  `fixed_partition_only`, or are `not_applicable` to the API;
- `platform_scope` limits the promise to `cross_platform`, `same_backend`, or
  `same_build`; and
- `transport_history` says whether prior transport is an `input` or
  `irrelevant`.

`tolerance_bounded` is a determinism class, not a universal numeric tolerance;
the algorithm's typed contract and tests remain authoritative for its actual
error bounds. Minor-0 documents still parse against the installed schema and a
missing `determinism` field means **unspecified**, not deterministic. A consumer
that requires determinism must require `determinism-contract-v1`, reject a
manifest that does not advertise it, and reject every unknown entry in
`required_features`. When the feature is advertised, every live row must carry
all four fields; the installed schema enforces that implication while retaining
an explicit minor-0 branch for the pre-determinism document.

The initial six promises are intentionally no broader than their implementation
and tests support:

| Key | Repeatability | Partition | Platform | Transport | Basis |
|---|---|---|---|---|---|
| `audio.instrument-voice-allocator` | `bit_exact` | `not_applicable` | `cross_platform` | `irrelevant` | Integer, fixed-slot event state machine; no floating-point or external history |
| `midi.mpe-voice-tracker` | `not_promised` | `not_applicable` | `same_build` | `irrelevant` | Synchronous event state machine, but floating expression normalization has neither a published numerical bound nor a whole-sequence repeatability proof |
| `music.pattern-development` | `bit_exact` | `not_applicable` | `cross_platform` | `irrelevant` | Fixed-capacity integer event records with coordinate-keyed selection and exact integer morph endpoints |
| `sequence.host-transport-projector` | `not_promised` | `fixed_partition_only` | `same_build` | `input` | Floating beat/tick projection depends on callback partition and prior transport state, without a published repeatability bound or repeated-history proof |
| `signal.saturator` | `bit_exact` | `not_applicable` | `same_build` | `irrelevant` | Per-sample API whose reset/re-render test is bit-identical across every shape and alias policy; same-build scope contains platform math-library variance |
| `timebase.swing` | `bit_exact` | `not_applicable` | `cross_platform` | `irrelevant` | Pure rational/integer tick transform with tested bounded integer recovery |
| `timebase.tick` | `bit_exact` | `not_applicable` | `cross_platform` | `irrelevant` | Fixed-width integer value type with saturating arithmetic |

The inventory includes `timebase.tempo-map`, whose four-binding contract exposes
the immutable compiled type, its validating control-thread factory, and the two
allocation-free integer lookup operations needed by scheduling generators. Its
same-build determinism claim is proved with independently compiled installed-SDK
consumers for every binding; cursor and fractional helpers are deliberately not
part of v1.0.

`music.pattern-development` exposes every stable event/configuration/result
type plus five independently executable operations: nonzero ID derivation,
onset-set algebra, exact nested density, base-anchor-preserving regional fills,
and integer A/B morphing. It is a pure design-time algebra; scheduling, clocks,
note ownership, live capture, humanization, and audio retiming are excluded.

The first inventory covers representative public signal processing, instrument
voice allocation, MPE note ownership, exact tick/swing timebase types, and host
transport projection. Swing projection uses an exact rational ratio; inverse
recovery is bounded by integer-tick rounding rather than exact. A checked C++
fixture mechanically references every advertised type or function. A separate
acceptance test installs the SDK, configures outside consumers, reads the
installed manifest and schema, and independently compiles, links, and runs each
capability and each binding against only its declared minimal exported target.
The maintenance surface ledger and its schema are intentionally not installed.

Coverage is explicitly `partial`. An absent key means **unknown**, not
unsupported. A live row's `status` is the positive support claim; an
`unsupported_capability` surface disposition is an explicit negative claim;
`legacy_unreviewed` means only that the public header has not yet received a
machine-readable capability review.

`docs/status/agent-capability-surface/` is the maintenance ledger for all
public headers in the covered audio, MIDI, signal, timebase, and sequence roots,
one record file per header (`headers/<include>.json`) plus `meta.json`, which
holds the schema, roots and `inventory_version`. It records SHA-256 file
fingerprints and reviewed dispositions. A capability binding's reviewed header
fingerprint is recorded once per header in
`tools/agent-capabilities/fingerprints/<include>.json` and refreshed only by
`agent_capability_manifest.py --accept-fingerprint <include>`. The original
unreviewed surface is frozen in
`tools/agent-capabilities/legacy-unreviewed-baseline.json`: that set may shrink
as headers are reviewed but may never grow. Consequently, CI fails closed when
a public header is added, removed, or changed—including a new symbol inside an
existing header—until the owner explicitly registers a capability, classifies
the header as support/infrastructure/unsupported, or records a removal
tombstone.

For a new generator-facing algorithm, add a curated row and typed binding; the
tool deliberately does not guess from a header or class name. Start a new key at
contract version `1.0`. Increase the minor version for compatible additions and
the major version for removed/renamed bindings or incompatible semantic changes.
Any installed-manifest change also increases `manifest_revision`; any ledger
change increases its `inventory_version`. Both are assigned by the
version-at-land bump that releases the change, never by the branch that makes
it: on `main` between that merge and the bump the counter is reported as
pending (`agent_capability_manifest.py --status`), and an SDK tag is withheld
until it is assigned, so an installed manifest always carries an assigned
revision. Removed keys and headers leave
permanent tombstones, so consumers can distinguish removal from an incomplete
inventory and stable keys cannot be silently reused.

Determinism participates in each row's canonical `contract_digest`. An additive
or stronger promise requires at least a capability minor increase. Weakening or
removing an existing promise is a breaking same-key change and requires a major
increase; alternatively, retain the original key and publish the weaker
semantics under a new successor key. The evolution selftests exercise every
determinism axis, missing-field downgrade, strengthening, and successor-key
paths.

Capability removal has a published-window rule: a live capability must first
ship with both `status: deprecated` and `evolution.state: deprecated` in the
protected base revision. Its introduction and deprecation versions must be
ordered within its last contract version. Only a later manifest revision may
replace it with a `status: removed` tombstone. Replacement keys must name live
capabilities and may not form self-references or cycles.

`tools/agent-capabilities/history/` is the append-only maintenance history, one
file per recorded state. Each entry names its `parent` entry's digest, so the
order is a chain rather than positions in an array, and recording a state adds
one file without modifying any other. Normal `--check` validates every recorded transition and compares its
prefix plus the current manifest and ledger directly with the protected Git tip
(fetching the immutable GitHub base SHA in shallow CI checkouts).

The history keeps the full manifest and surface material of every entry, but
stores each repeated piece only once. Any JSON object or array that appears in
more than one entry is kept a single time under `objects`, keyed by the SHA-256
digest of its content, and entries refer to it by that digest. Long arrays and
objects are split into chunks, so a change to one row stores one new chunk
instead of the whole array again. `entries` lists each entry's digest, which is
the digest of its complete material. `--check` expands every entry and
re-verifies its digest, re-runs every recorded transition, re-encodes the
expanded entries and requires every entry file to equal its rendering exactly
(so a hand edit to any stored object is caught), and compares the expanded
entries with the protected base's, whichever layout that base uses. It also fails if the
file would exceed 25 MB, far below GitHub's 100 MB per-file limit. The earlier
layout, which repeated every entry in full and reached 104 MB, is still accepted
as a protected base and as `--write` input, and `--write` converts it.
Each entry file stores only the objects no earlier entry stores.

Each of these records is one file per entry so that two pull requests changing
different headers touch different files and merge without a conflict. The
combined documents are assembled on read by `tools/scripts/agent_capability_store.py`
(`show-surface [REV]`, `show-history [REV]`), which also reads a revision that
still holds the earlier single files `docs/status/agent-capability-surface.json`
and `tools/agent-capabilities/contract-history.json`; re-adding either single
file is refused by `tools/scripts/hotspot_edit_guard.py`.

Editing generator source, current snapshots, and local history together cannot
bypass a published tombstone, key-reuse prohibition, version increase, or
deprecation-window rule.

This is a design-time discovery contract. Runtime operations, grants, policy,
risk decisions, instances, activation, sessions, revocation, and receipts remain
owned by the unified control platform and are rejected if added here.

Maintainers validate or regenerate the checked artifacts with:

```bash
python3 tools/scripts/agent_capability_manifest.py --check
python3 tools/scripts/agent_capability_manifest.py --json
python3 tools/scripts/agent_capability_manifest.py --write
```

Use the `agent-capabilities` skill for the add/change/remove workflow. The
surface ledger currently uses a conservative full-header byte fingerprint. A
future pinned-Clang AST inventory may reduce non-semantic churn, but it must
retain the same fail-closed mutation coverage.

`tools/dsp_vocabulary.py` remains available with its exact signal-only JSON and
Markdown output while consumers migrate. That renderer reads the complete
compatibility projection stored in the manifest; its private header scan is
used only to regenerate and freshness-check that payload.

---

## Shipping / Release

| Capability | Status | Module | Docs |
|---|---|---|---|
| Code signing (macOS) | usable | ship | [cli](cli.md) |
| Notarization submit/check/staple | usable | ship | |
| DMG creation | usable | ship | |
| PKG installer creation | usable | ship | |
| Combined multi-format PKG | usable | ship | |
| Entitlements generation | usable | ship | |
| Signing identity listing | usable | ship | |
| Appcast feed generation (Sparkle-compatible) | usable | ship | |
| Appcast XML parsing | usable | ship | |
| Ed25519 update signing | usable | ship | Sparkle appcast signatures via `sign_file_ed25519()` and `pulp ship appcast --sign-key` |
| In-app updates for standalone apps (Sparkle 2) | experimental | format | [app-updates](../guides/app-updates.md) — `pulp_add_sparkle()`; About → Check for Updates… in the app menu, Settings Updates group, `AppUpdateService` + `pulp_updates_*` editor bridge; plug-ins report unavailable |
| Semantic version comparison | usable | ship | |
| Windows code signing | partial | ship | [windows](../guides/platforms/windows.md) — Authenticode via Windows SDK `signtool`; signing is implemented, but certificate provisioning and real signing validation remain host-owned |
| Linux packaging | usable | ship | [linux](../guides/platforms/linux.md) — tested `.deb` path with `.tar.gz` fallback independent of runtime platform maturity, plus standalone AppImage wrapping when `appimagetool` is installed |

Key headers: `pulp/ship/codesign.hpp`, `pulp/ship/appcast.hpp`

---

## Processor Interface

The `Processor` base class defines what plugin developers implement.

| Capability | Status | Module | Docs | Examples |
|---|---|---|---|---|
| Plugin descriptor (name, category, buses, MIDI flags) | usable | [format](modules.md#format) | [getting-started](../guides/getting-started.md) | all |
| Multi-bus I/O (sidechain, aux) | usable | [format](modules.md#format) | | pulp-compressor |
| Effect / Instrument / MidiEffect categories | usable | [format](modules.md#format) | | |
| Transport context (tempo, time sig, position) | usable | [format](modules.md#format) | | |
| Latency reporting | usable | [format](modules.md#format) | | |
| Tail time | usable | [format](modules.md#format) | | |
| Non-realtime maintenance tick (`on_non_realtime_tick()` / `non_realtime_tick_pending()`) | experimental | [format](modules.md#format) | | super-convolver |
| Plugin registry (multi-plugin bundles) | usable | [format](modules.md#format) | | |

### Non-realtime maintenance tick

`Processor::on_non_realtime_tick()` (default no-op) gives a processor a place to
do control-driven work that `process()` must never do — decode, resample,
FFT-plan, allocate — when the host provides **no thread to do it on**. The
motivating case is the browser: a WAM v2 module lives entirely inside an
`AudioWorklet` and a WebCLAP module has no `std::thread`.

`Processor::non_realtime_tick_pending()` (default `false`) is the realtime-safe
query the adapter peeks from `process()` to discover that a tick is owed. It
**must** be RT-safe: read atomics and compare — no locks, no allocation.

Who calls it — the contract is narrower than "any host":

- **WAM v2** — the adapter marks the processor dirty on a control write and calls
  the tick **once per render turn**, so a burst of control messages (a knob drag
  delivers many in one turn) collapses into a single pass over the *latest*
  values. Do not rely on one tick per parameter write; rely on "eventually, with
  the latest values."
- **CLAP — including native CLAP, not only WebCLAP.** `clap_on_main_thread` and
  `state.load` call it unconditionally, and `process()` peeks
  `non_realtime_tick_pending()` each block to request the main-thread callback
  (the same mechanism already used for latency/tail changes). A processor that
  already owns a worker thread should do nothing in the tick, or the worker and
  the host race.
- **VST3, AU, and the standalone host do not call it at all.** A processor that
  depends on it for correctness must *also* have a worker (or do the work in
  `prepare()`), or it will never reconcile in those formats.

It is never called from inside `process()`. In a worklet-only host it does run on
the same OS thread as the render callback (just outside it), so a long tick can
still make the next quantum late — keep the work bounded.

Both methods are appended at the **end** of the `Processor` vtable to keep vtable
ordering additive-only.
