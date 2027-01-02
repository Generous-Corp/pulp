# Hosting Plugins in Pulp

For opt-in macOS arm64 hosted CLAP isolation, see the
[isolated CLAP worker](isolated-clap-worker.md). Its first mode requires stereo
48 kHz/64-frame callbacks and adds one-block latency. Retained process custody
and terminal slot silence preserve healthy graph siblings after worker faults.

> **Looking to analyze or compare a plugin?** Use the
> [Plugin Interrogation guide](plugin-interrogation.md) for the ready-to-use
> CLI and MCP workflow. This guide covers embedding the C++ hosting APIs.

Pulp can both *be* a plugin and *host* plugins. The hosting APIs live in
`pulp::host` and let you load VST3 / AU / CLAP / LV2 binaries, wire them
into a DAG, and process audio through the chain.

Current scope: CLAP, VST3, AU, and LV2 have real `PluginSlot` loaders
when the matching SDK or platform support is compiled in. Each loader can
open a bundle, prepare it, and process audio through the common host
interface. Feature depth still varies by format: parameter, MIDI, state,
editor, and extension support are not identical across loaders. Instruments
are hostable through every format; see [LV2 plugins](#lv2-plugins) for what
the LV2 loader provides and [Limits](#limits) for what no loader does yet.
`SignalGraph` topology, block processing, automation routing, and delay
compensation are implemented over the same `PluginSlot` interface.
The VST3 and AU loaders are not stubs: both instantiate and process third-party
plug-ins in supported desktop builds.

## Quick start

```cpp
#include <pulp/host/plugin_slot.hpp>

pulp::host::PluginInfo info;
info.name   = "MyGain";
info.path   = "/path/to/MyGain.clap";
info.format = pulp::host::PluginFormat::CLAP;

auto slot = pulp::host::PluginSlot::load(info);
if (!slot) {
    // Loader not available for this format yet, or the bundle failed to open.
    return 1;
}
slot->prepare(48000.0, 512);
pulp::host::ParameterEventQueue parameter_events;  // sample-accurate param changes; empty is fine
slot->process(out_buffer, in_buffer, midi_in, midi_out, parameter_events, 512);
slot->release();
```

`PluginSlot::load()` dispatches by `info.format`. Each format backend lives
in its own translation unit (`plugin_slot_clap.cpp`, …) and is compiled in
only when the matching SDK is available. The symbol a backend exposes is a
plain function — `load_clap_plugin(info)`, `load_vst3_plugin(info)`, … —
that the dispatcher forwards to. No dynamic registry; the dispatcher knows
the formats at compile time.

## Scanning

`PluginScanner` walks the standard plug-in directories for each format and
returns `PluginInfo` descriptors.

```cpp
auto scanner = pulp::host::PluginScanner{};
for (auto& info : scanner.scan(pulp::host::PluginFormat::CLAP)) {
    // Each info is ready to pass to PluginSlot::load().
}
```

Format-specific scanners (e.g. `scanner_clap.cpp`) read bundle metadata so
name / vendor / version / unique id come back populated.

For applications that scan arbitrary third-party installations, prefer
`IsolatedPluginScanner` (`pulp/host/isolated_scanner.hpp`). It runs the scan in
the `pulp-scan-worker` child process, so a crash, hang, or timeout comes back as
a structured `ScanResult` / `ScanStatus` instead of taking down the host.

**That isolation covers discovery only.** `PluginSlot::load()` runs in your
process, and the crash does not wait for you to process audio — a plug-in can
fault inside its own factory or `initialize()` and take the host down before
`load()` ever returns. This is not hypothetical: at least one shipping
commercial VST3 segfaults on load on a machine where its licensing prerequisites
are absent. Any tool that loads plug-ins it did not choose — a scan-everything
plug-in manager, a batch analyzer — should run the load in a child process, the
same way `IsolatedPluginScanner` runs discovery.

## Analyzer-style inspection

Once a scanner has returned a `PluginInfo`, the same format-neutral `PluginSlot`
API inspects an AU, VST3, CLAP, or LV2 plug-in through one code path:

```cpp
auto slot = pulp::host::PluginSlot::load(info);
if (!slot || !slot->prepare(48'000.0, 512)) {
    return 1;
}

std::cout << slot->info().name << "\n"
          << "parameters: " << slot->parameters().size() << "\n"
          << "latency: " << slot->latency_samples() << " samples\n"
          << "tail: " << slot->tail_samples() << " samples\n"
          << "state bytes: " << slot->save_state().size() << "\n";

slot->release();
```

The repository includes the runnable
[`plugin-host-demo`](../../examples/plugin-host-demo/) host/analyzer example. It
lists the installed plug-ins, prints metadata and the first parameters, runs a
synthetic audio block, and reports the output peak:

```bash
cmake --build build --target pulp-plugin-host-demo
./build/examples/plugin-host-demo/pulp-plugin-host-demo --list
./build/examples/plugin-host-demo/pulp-plugin-host-demo \
  --path "/Library/Audio/Plug-Ins/VST3/MyPlugin.vst3"
```

AudioComponent enumeration may return an Audio Unit descriptor without a bundle
path, so the demo can select it by the component identity printed by `--list`:

```bash
./build/examples/plugin-host-demo/pulp-plugin-host-demo --id TYPE:SUBT:MANU
```

This example loads the plug-in in-process and is meant for trusted local
testing. An unattended analyzer should put the load / prepare / process / state
probes behind a child-process timeout, as noted above.

## Headless Audio Unit initialization

Some licensed Audio Units finish initialization asynchronously using XPC,
timers, or dispatch-main callbacks. A GUI application naturally services those
events. An offline analyzer or renderer must do so explicitly on its process
main thread:

```cpp
#include <pulp/events/message_loop_integration.hpp>

#include <thread>

using namespace std::chrono_literals;

// After load/prepare, and before reading or writing parameters:
const auto deadline = std::chrono::steady_clock::now() + 500ms;
while (std::chrono::steady_clock::now() < deadline) {
    const auto result =
        pulp::events::MessageLoopIntegration::pump_main_loop_for(25ms);
    if (result == pulp::events::MainLoopPumpResult::Unsupported ||
        result == pulp::events::MainLoopPumpResult::WrongThread) {
        break;
    }
    if (result == pulp::events::MainLoopPumpResult::Finished ||
        result == pulp::events::MainLoopPumpResult::Stopped) {
        std::this_thread::sleep_for(1ms);
    }
}
```

This API services at most one bounded slice and must never be called from an
audio callback. It reports event-loop progress, not plug-in or license
readiness. Analysis tools should make their warm-up and post-parameter-write
settle periods configurable, apply parameter writes after warm-up, and continue
servicing bounded slices between offline blocks when the plug-in requires it.
For plug-ins that slew parameter changes, render and discard an appropriate
settle interval before capturing the measurement.

## Audio Units through AUAudioUnit

`PluginFormat::AudioUnitV3` loads an Audio Unit through `AUAudioUnit`, out of
process by default: the system runs the plugin in its Audio Unit hosting
service, so a plugin crash cannot take the host down. The same path hosts AU v2
components, which the system wraps as `AUAudioUnit`; `PluginFormat::AudioUnit`
keeps the in-process AU v2 slot.

```cpp
#include <pulp/host/plugin_slot_auv3.hpp>

pulp::host::PluginInfo info;
info.format = pulp::host::PluginFormat::AudioUnitV3;
info.unique_id = "aufx:dely:appl";             // TYPE:SUBT:MANU, as the scanner writes it
auto delay = pulp::host::PluginSlot::load(info);   // out of process

pulp::host::AuV3LoadOptions in_process;
in_process.out_of_process = false;
auto local = pulp::host::load_auv3_plugin(info, in_process);
```

The slot builds every block from the same request as the CLAP and VST3 slots,
so what follows in [What a hosted plugin sees](#what-a-hosted-plugin-sees)
applies to it:

- **Buses.** Every input and output bus is enabled at the width the plugin
  accepts; the main buses take the caller's preferred layout. Out of process,
  input buses start disabled, and the slot turns them on.
- **Transport and mode.** The host transport reaches the plugin through
  `musicalContextBlock` and `transportStateBlock`, and
  `PluginHostSettings::process_mode` sets `renderingOffline` at `prepare()`.
- **MIDI and automation.** MIDI and SysEx go through `scheduleMIDIEventBlock`,
  and parameter events through `scheduleParameterBlock`, each at its sample
  offset. MIDI the plugin emits comes back in `midi_out`. An AU effect of type
  `aufx` takes no MIDI; instruments (`aumu`) and MIDI effects (`aumf`) do.
- **Parameters.** Parameter ids are the plugin's parameter addresses, or
  positions in its parameter list when an address does not fit 32 bits.
  Parameters that share a display name carry their key path in the name.
  Changes the plugin makes, gestures included, arrive through
  `drain_parameter_edits()`. An Audio Unit delivers them on the main run loop,
  so a host that never services it sees them late or not at all.
- **Latency.** `latency_samples()` reads the plugin's `latency`. A change is a
  restart request, so `apply_plugin_restarts()` rebuilds the graph's delay
  compensation.
- **State and editor.** State is the plugin's `fullState` as a binary property
  list. The editor is the view controller from
  `requestViewControllerWithCompletionHandler`, a remote view when the plugin
  runs out of process; it needs an `NSApplication` that has finished
  launching.

- **A changing parameter list.** A plugin may replace its parameter tree, as a
  sampler does when it loads a preset. The slot rebuilds `parameters()`,
  moves its observer to the new tree, and raises a restart request so a graph
  re-reads the list. A unit also republishes its tree a couple of
  milliseconds after a bus format changes, so `prepare()` waits (25 ms of
  quiet, at most 250 ms) for the tree to settle before it returns. Host edits
  made on a tree that was then replaced are sent again to the new one, unless
  a state restore came in between.
- **Host edits reach the audio at the next block.** `set_parameter()` writes
  the parameter and also queues the value for the next block, which delivers
  it through `scheduleParameterBlock` with the render request, so the audio
  follows a host edit at the next block in or out of process. That queue
  holds 1024 edits between blocks; an edit that does not fit still reaches
  the plugin through its parameter write, and is counted in
  `dropped_parameter_edit_count()` with the plugin edits the slot could not
  hand on. A read straight
  after a write may briefly show the previous value out of process, while the
  remote unit confirms it.
- **A plugin that dies.** When the plugin's process exits, the system posts
  `kAudioComponentInstanceInvalidationNotification`. From then on
  `is_loaded()` is false, each block passes its input through and reports
  `ProcessStatus::failed`, and the slot raises one restart request. The slot
  never renders the dead unit again; load the plugin anew to recover.
- **Bypass and buses.** A bypassed slot sets `shouldBypassEffect` and stops
  rendering, so the plugin's tail is not rendered while bypassed. Every
  output bus is rendered each block, even ones the host does not bind, so a
  16-output instrument costs 16 renders.

The plugin's binary must be registered with the system: an AU v3 app extension
through its containing app, an AU v2 component by being installed in
`~/Library/Audio/Plug-Ins/Components` or `/Library/Audio/Plug-Ins/Components`.
A component registered only inside the host process with
`AudioComponentRegister` loads in process only.

What the tests cover, and where: Apple's own units (AUDelay, DLSMusicDevice,
AUPeakLimiter, AUMultiChannelMixer) run out of process in every macOS test
run, covering audio both ways, host parameter edits, automation, state, MIDI
into an instrument at its sample offset, latency, per-bus routing, and the
editor. The host-probe and MIDI-probe fixtures run in process there, covering
transport, offline mode, the plugin's own edits and gestures, a latency change,
and MIDI output. The same probe cases, plus a plugin that dies, run out of
process only when the probe components are installed and
`PULP_TEST_AUV3_PROBE_OUT_OF_PROCESS=1` is set; CI does not install them. A
freshly built AU v3 app extension is not tested, because macOS registers one
only when it is signed with a Developer ID and notarized.

## Runnable example

[`examples/plugin-host-demo`](../../examples/plugin-host-demo/) scans installed
plug-ins, selects a descriptor, loads and prepares it, prints metadata and
parameters, then processes a synthetic audio block. Build the examples and run:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPULP_BUILD_EXAMPLES=ON
cmake --build build --config Release --target pulp-plugin-host-demo -j4
build/examples/plugin-host-demo/pulp-plugin-host-demo --list
build/examples/plugin-host-demo/pulp-plugin-host-demo --id <plugin-id> --warmup-ms 500
```

`--warmup-ms` demonstrates the headless main-loop policy above. It is not a
universal value; choose and validate a duration for the plug-ins being analyzed.
The demo is itself a convenient probe executable, but a production tool should
launch equivalent deep probes as disposable child processes.

## Signal graph

`SignalGraph` is a DAG of nodes: `InputNode`, `OutputNode`, `GainNode`,
`MidiInputNode`, `MidiOutputNode`, and `PluginNode`. You add nodes and
connect output ports to input ports. The graph runs topological sort to
produce a deterministic processing order.

```cpp
pulp::host::SignalGraph graph;
auto in    = graph.add_input_node(2, "in");
auto plug  = graph.add_plugin_node(std::move(slot), "gain");
auto out   = graph.add_output_node(2, "out");
graph.connect(in,   0, plug, 0);
graph.connect(plug, 0, out,  0);
```

Execution walks `graph.processing_order()` each block and invokes
`PluginSlot::process()` on each plugin node.

`pulp::view::widgets::GraphEditorView` provides a draggable, connectable desktop
view for this model. It is an opt-in host-backed widget: including and using it
requires host headers and symbols, so consumers link both libraries directly.

```cmake
target_link_libraries(my_graph_editor PRIVATE pulp::view pulp::view-graph-editor)
```

For a `GraphEditorView editor(graph)`, call `editor.set_editor_ink_enabled(true)` to show wires and selection outlines. Call `editor.set_overview_visible(true)` for a map you can click to recenter.
Pan with the wheel or hold Command (Ctrl outside macOS) and scroll to zoom. Middle-drag pan and pinch zoom require a host that forwards those events. The Mac window host forwards pinch only. The Mac plug-in host forwards neither.
Shift-click to toggle nodes, then drag or nudge with arrows (Shift moves ten units). Use Command/Ctrl+C and V to copy supported nodes and paste at the view center. These shortcuts act on the focused view. There is no remote editing command.
Command/Ctrl+Z undoes an edit and Shift+Command/Ctrl+Z redoes it. With plug-ins or unavailable history capture, moves, new connections, additions and pastes still work and clear undo and redo. Visual groups have no history. Undo does not recreate a lost group.
Delete and Backspace require a stopped graph containing only gain and audio or MIDI input and output nodes. Deletion must be undoable and excludes sample region members and boundaries.

The declaration is unavailable when the host headers are unavailable, including
iOS builds; guard conditional use with `PULP_VIEW_HAS_GRAPH_EDITOR_VIEW`.

`pulp::view::PluginManagerPanel` links `pulp::view` and `pulp::host` because its
model uses the host scanner. Link both targets when you instantiate it, and
guard conditional use with `PULP_VIEW_HAS_PLUGIN_MANAGER_PANEL`.

## Swapping a hosted plugin live

Because the graph owns each hosted plugin behind a node, you can **replace
the plugin sitting in a node while audio keeps playing** — re-instantiate
the same plugin to reset it or feed it different state, or fall back to
substituting a different one. When the change can be made seamlessly the
audio stream never drops out; otherwise the graph re-prepares with a brief
silence. Opt a node in with `set_node_live_swap_policy()`, register the
plugins you're willing to swap in with `register_scanned_plugin()`, then
stage and commit the change inside a `begin_swap_edit()` /
`prepare_swap()` transaction. No new code is loaded — the swap only
rearranges plugins already installed and scanned on the machine — so it
carries no signing or trust surface. See
[Live plugin swap](../reference/signal-graph.md#live-plugin-swap) for the
full workflow and the fail-closed checks that protect the stream.
Feed-forward PDC does not by itself force the fallback: unchanged delay rings
are carried across the publication by private connection identity. Latency
changes, feedback graphs, and any change to the delayed-edge identity set still
return `NeedsEagerPrepare`.

## Showing a hosted plugin's editor

`EditorAttachment` embeds a hosted plugin's own GUI in a `WindowHost`, so you
can show the vendor's interface instead of rebuilding it from the parameter
list. It is RAII: the attachment owns the editor and detaches and destroys it in
the right order.

```cpp
#include <pulp/view/hosted_editor_attachment.hpp>

auto attachment = pulp::view::EditorAttachment::create(slot, window);
if (!attachment) {
    // No editor for this format/platform, or the plugin refused. Fall back to
    // your own parameter UI — this is a normal answer, not an error.
}
```

Available for CLAP, VST3, AU v2, and AUv3 on macOS today; see Limits below.

A plugin may also ask to resize itself once its editor is open. The
attachment handles that for you: it re-bounds the child view at the same
origin and updates `width()` / `height()`, so an editor that sizes itself on
open lands at its real size instead of being clipped.

Two things to design around:

- **A native child composites ABOVE Pulp's whole GPU layer.** The window server
  draws it over the Skia surface, so you cannot paint Pulp chrome on top of an
  embedded editor. Use `set_native_child_view_clip` (which `NativeViewHost` does
  for you) to keep a child inside a scroll viewport.
- **Editor calls are main-thread only.** Create, resize, and destroy on the main
  thread; never from `process()`.
- **Ownership.** `create()` takes a `shared_ptr<PluginSlot>` and the attachment
  co-owns it, so removing the graph node that opened the editor does not tear the
  slot out from under an open window — the slot lives until the attachment is
  released. The `WindowHost`, by contrast, is borrowed: keep it alive until the
  attachment is released or destroyed, or you dangle it.

Resize negotiates in both directions. A plugin asking to resize itself reaches
the handler you install; refusing is legal and the plugin must cope:

```cpp
slot->set_editor_resize_request_handler([&](uint32_t w, uint32_t h) {
    return attachment->set_bounds(0.0f, 0.0f, float(w), float(h));
});

// Host-initiated: the plugin may snap to its own constraints, so read back.
uint32_t w = 900, h = 700;
if (slot->set_hosted_editor_size(w, h)) {
    attachment->set_bounds(0.0f, 0.0f, float(w), float(h));  // w/h are the accepted size
}
```

## Delay compensation (PDC)

`PluginSlot::latency_samples()` reports per-node latency. The graph sums
latencies along each path and inserts delay lines on the shorter paths so
signals stay phase-aligned where they recombine. Feedback loops need an
explicit delay (there's no acausal solver).

Automation has two rates with different latency behavior. Sparse
`connect_automation()` delivers two source-block-relative control points per
block and does not participate in PDC; processors may interpolate those points
with `ParamCursor` or subblock helpers. Dense
`connect_audio_rate_modulation()` is the PDC-aligned path for parameters that
must track a delayed audio branch sample by sample.

### Restart requests and latency changes

A hosted plugin can report that its latency changed (VST3
`restartComponent(kLatencyChanged)`, CLAP `clap_host_latency::changed`), that
its I/O changed, or that it needs a restart (CLAP `request_restart`, VST3
`kReloadComponent`). Each of these needs the plugin deactivated and
re-activated, so the slot counts them in `PluginSlot::restart_request_count()`
rather than acting on the audio thread. The graph compares that count with the
value it saw at `prepare()`:

```cpp
if (graph.plugin_restart_pending()) {
    // Same contract as prepare(): no concurrent process() or anticipation pump.
    graph.apply_plugin_restarts();   // re-activates plugins, rebuilds PDC
}
```

`apply_plugin_restarts()` re-prepares at the last prepared sample rate and
block size, so the latency compensation is rebuilt from the plugins' new
reports. Poll it from the control thread, for example after draining parameter
edits.

## What a hosted plugin sees

The CLAP, VST3, and AUv3 slots build every block from one internal request: all host
buses, MIDI in and out, parameter events, the host transport (when there is
one), and the process mode the slot was prepared in. Whichever `process()`
overload the host calls, the plugin sees the same thing.

### Host identity

`set_plugin_host_identity()` sets the name, vendor, URL, and version a plugin
reads from its host. Call it once at startup, before loading plugins: a plugin
may ask during its own initialization. CLAP plugins see all four fields
through `clap_host`; VST3 plug-ins see only the name, through
`IHostApplication::getName`. The sample rate and maximum block size reach the
plugin through `prepare()` (CLAP `activate`, VST3 `setupProcessing`).

### Process mode and precision

`PluginSlot::set_host_settings()` takes a `PluginHostSettings`, applied at the
next `prepare()`:

- **`process_mode`**: `Offline` prepares a VST3 plug-in with `kOffline` and
  puts a CLAP plugin in `CLAP_RENDER_OFFLINE`, so it can take its
  higher-quality path. A CLAP plugin that declares a hard realtime requirement
  stays realtime.
- **`prefer_double_precision`**: processes in 64-bit when the plugin supports
  it (VST3 `kSample64`; CLAP only when every port supports 64-bit). Host
  buffers stay 32-bit and the slot converts through prepared scratch.
- **`deliver_transport`**: on by default. Turn it off to keep a slot eligible
  for anticipative rendering, at the cost of the plugin seeing no tempo.

`SignalGraph::set_hosted_plugin_process_mode()` hands a mode to every hosted
plugin node at its next `prepare()`. `render_timeline_offline()` uses it to
prepare hosted plugins offline for a bounce
(`TimelineOfflineRenderConfig::hosted_plugin_mode`) and restores the graph's
previous setting when it returns, so re-prepare before live playback.

### Transport

A slot that delivers transport receives the graph's `ProcessContext` and
translates it: CLAP gets a `clap_event_transport` (tempo, beat and seconds
timeline, time signature, bar, loop range, play/record/loop flags), VST3 gets
a `ProcessContext` (tempo, musical position, bar start, time signature, cycle
range, system time, SMPTE rate, play/record/cycle flags). Only fields the host
marked valid in `ProcessContext::transport_validity` set their format flag, so
a plugin never mistakes a default for a real tempo. Without a host transport a
CLAP plugin gets a null transport and a VST3 plug-in gets a free-running sample
clock with no musical fields. The bar start sent to CLAP, VST3, LV2
(`time:barBeat`) and AU v3 plug-ins is `bar_start_beats` when the context marks
`TransportField::BarStart`. Without it the CLAP, VST3, and AU v3 slots count
bars of the current meter from beat 0. LV2 preserves that fallback only for
legacy contexts with no validity mask; with an explicit mask it omits
`time:barBeat` when the host bar start is unavailable, allowing the plug-in to
clear a previously supplied bar line. The bar number is always counted from
beat 0, so after a meter change it does not match the bar start; place bar lines
from the bar start alone.

### Buses and sidechain

Every audio bus the plugin declares is activated and processed. The host's main
input and output bind to the plugin's main buses; the host's other buses
(sidechain, aux) bind to the plugin's other buses in order. A plugin bus the
host does not supply gets silence on input and a discard buffer on output, and
host output channels the plugin does not write are zeroed. Use the
`process(format::ProcessBuffers&, ...)` overload to sidechain a hosted
compressor or to collect a multi-out instrument's aux outputs.

### MIDI

| Message | VST3 | CLAP |
|---|---|---|
| Note on/off | note events | note events in the CLAP dialect, else MIDI |
| Poly pressure | `kPolyPressureEvent` | pressure note-expression in the CLAP dialect, else MIDI |
| CC, channel pressure, pitch bend, program change | parameter changes through the plug-in's `IMidiMapping`; unmapped ones are dropped | MIDI |
| SysEx | `DataEvent` (`kMidiSysEx`) | `CLAP_EVENT_MIDI_SYSEX` |

The CLAP dialect is chosen from the plugin's first note port. Output travels
the other way: VST3 note, poly-pressure, `LegacyMIDICCOutEvent` and SysEx
events, and CLAP note, note-expression pressure, MIDI and SysEx events all
arrive in `midi_out`. SysEx output uses the buffer's realtime payload pool when
the host reserved one.

### Parameter feedback

Edits the plugin makes itself (a knob turned in its editor, a value it emits
from `process()`) are queued for the host. Drain them on the control thread:

```cpp
std::array<pulp::host::PluginParameterEdit, 64> edits;
const auto n = slot->drain_parameter_edits(edits);
for (std::size_t i = 0; i < n; ++i) {
    // begin_gesture / value (plain units) / end_gesture
}
```

VST3 editor edits arrive through the host's `IComponentHandler`, which also
forwards each value to the processor at the next block; processor output
parameters are pushed back to the edit controller during the drain. CLAP
gestures and values arrive as output events. The drain is also where a CLAP
plugin's `request_callback` (`on_main_thread`) and a parameter flush requested
while it is not processing are serviced. `state_change_count()` counts CLAP
`mark_dirty` and VST3 `setDirty(true)`.

## LV2 plugins

The LV2 loader reads a bundle the way every LV2 host does, through lilv: it
starts at `manifest.ttl`, follows `rdfs:seeAlso`, and loads the module the
plugin's `lv2:binary` names. A bundle without a manifest describes no plugin and
does not load, and neither does a plugin whose description lilv cannot verify:
a file that fails to parse, no ports, or no `doap:name`, which LV2 requires. lilv and its dependencies are vendored under `external/lilv` and
compiled into `pulp::host`, so hosting LV2 needs nothing installed on the
system.

```cpp
pulp::host::PluginInfo info;
info.format = pulp::host::PluginFormat::LV2;
info.path = "/usr/lib/lv2/MySynth.lv2";        // the bundle directory
info.unique_id = "http://example.com/my-synth"; // the plugin URI; empty picks the first
auto synth = pulp::host::PluginSlot::load(info);
```

What the slot gives the plugin:

- **Every port connected.** Audio, control, CV, and atom ports are connected
  before the first `run()`, so instruments and event-driven plugins run with
  defined behavior. CV inputs receive silence. A required port of any other
  kind makes `load()` fail and names the port in the log.
- **MIDI in and out.** Host MIDI reaches each atom input that supports
  `midi:MidiEvent`, at its sample offset. MIDI the plugin writes to an atom
  output comes back in `midi_out` at the frame it was written. Messages longer
  than three bytes (SysEx) are not delivered.
- **Transport.** A plugin with an atom input that supports `time:Position`
  reports `wants_transport()`, and `SignalGraph` then hands the slot the host
  transport. The graph does this on its routed executor, so enable it with
  `set_canonical_executor_routing_enabled(true)` and pass an input buffer
  whose length matches the block (a block that fails validation runs the
  reference walk, which carries no transport). The slot sends a
  `time:Position` object on the first block, whenever the play state, tempo,
  or meter changes, and whenever the position jumps. It carries frame, frames
  per second, speed, beat (`time:beat`, in beats of the meter's beat unit),
  bar, bar beat, beat unit, beats per bar, and tempo, but only the ones the
  host supplied: when `ProcessContext::transport_validity` is set, a field it
  does not mark is left out rather than sent as a default.
- **Parameters.** Control input ports are parameters, identified by port
  index. Properties the plugin declares `patch:writable` (or `patch:readable`)
  with a numeric `rdfs:range` are parameters too, with ids from `0x40000000`
  in property-URI order. Setting one sends `patch:Set` at the start of the
  next block; automating one sends it at the event's frame. The value is
  clamped to the declared bounds and sent as the atom type of the property's
  `rdfs:range` (`atom:Int`, `atom:Long`, `atom:Bool`, `atom:Double`, or
  `atom:Float`), since plugins ignore a value of another type. A `patch:Set` the
  plugin emits updates the value `get_parameter()` returns, and the slot sends
  `patch:Get` after a prepare or a state restore so the host's values start in
  agreement with the plugin's. Output control ports are readable through
  `get_parameter(port index)` but are not listed as parameters. A control
  port marked `lv2:sampleRate` declares its range as fractions of the sample
  rate; the slot scales it by the prepared rate.
- **Event buffers.** Each atom input holds the larger of 8192 bytes and the
  port's `rsz:minimumSize`. An event that does not fit is dropped whole, so a
  plugin never sees a partial one.
- **Host features.** `urid:map`, `urid:unmap`, `options:options` (buf-size
  min, max, and nominal block length, sequence size, and `param:sampleRate`),
  `buf-size:boundedBlockLength`, `log:log`, `worker:schedule`, and
  `state:loadDefaultState`. A plugin that requires any other feature is
  refused at `load()`, as LV2 requires.
- **Worker.** A plugin's scheduled work runs on a worker thread and its
  responses reach `work_response()` after a later `run()`. In an offline block
  (`ProcessContext::process_mode` is `Offline`) work runs inside the block and
  answers after the same `run()`, so an offline render does not depend on
  thread timing. An `lv2:freeWheeling` input is set to 1 for offline blocks.
  When the request queue is full, `schedule_work()` returns
  `LV2_WORKER_ERR_NO_SPACE` and the plugin can try again later.
- **State.** `save_state()` returns the plugin's LV2 state and its control
  input values as Turtle text. It runs alongside the audio thread, as LV2
  allows, so saving never interrupts playback. `restore_state()` applies it to the running
  instance, or holds it until `prepare()` when there is no instance yet. A
  re-prepare builds a new instance (LV2 fixes the sample rate at
  instantiation) and carries the state across. A plugin's default state from
  its bundle is applied when it is first instantiated.
- **Latency.** An `lv2:reportsLatency` output port is read back by
  `latency_samples()`. `prepare()` runs one silent block so the value is valid
  when `SignalGraph` reads it for delay compensation.

Restores and re-prepares lock out the audio thread with a try-lock: a block that
arrives during one passes its input through instead of waiting. A bypassed
plugin misses the note-offs sent meanwhile, so it gets All Notes Off on every
channel when the bypass ends. A plugin's `log:log` trace messages, the only
kind it may log from `run()`, are dropped; other messages go to the Pulp log.

Audio inputs map to the host's main input in port order, and outputs to the
main output; `lv2:portGroup` (a sidechain group, for example) is not modelled
as a separate bus.

The LV2 host tests run the fixture bundle on macOS and Linux. On Windows the
loader and the vendored libraries are compiled, but no test hosts an LV2
plugin there.

## CLI

Two commands surface hosting in the CLI:

```
pulp scan [--format clap|vst3|au|auv3|lv2] [--no-load]  # list discoverable plugins
pulp host <path>                                           # load and briefly run a plugin
```

These exist to smoke-test the loaders outside a full DAW context.

## Limits

- Feature coverage is format-specific. CLAP, VST3, and AU route parameter
  automation through their native event paths. LV2 control ports are read at
  block start, so the last event in a block wins; LV2 patch parameters are
  sample-accurate.
- The LV2 loader shows no plugin UI (`lv2:ui`), feeds CV inputs silence, does
  not deliver SysEx, and gives plugins no `state:mapPath` or `state:makePath`,
  so a plugin that saves files in its state cannot be restored from them.
- Host transport, offline mode, 64-bit processing, every declared bus,
  plugin parameter feedback, and restart requests are implemented by the
  **CLAP, VST3, and AUv3** slots (64-bit processing excepted for AUv3, which
  renders 32-bit float). The AU v2 slot still runs realtime on a single main
  bus with no host transport and reports no parameter edits or restart
  requests.
- Only one factory descriptor per `.clap` is selected (first one, or one
  matching `info.unique_id`).
- Hosted editor embedding is wired for CLAP, VST3, AU v2, and AUv3 on macOS. LV2
  slots still report no editor, and Windows and Linux have no desktop
  `WindowHost` implementing the native-child seam, so nothing can be parented
  there yet.
  Where an editor is unavailable, `has_editor()` is false and
  `EditorAttachment::create` returns nullptr — branch on that rather than
  assuming a view. A missing editor never blocks metadata, parameter, state,
  MIDI, or audio work; it only means the vendor's own UI cannot be shown.
