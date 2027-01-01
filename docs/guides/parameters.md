# State and Parameter System

The state subsystem provides thread-safe, automatable parameters for audio plugins. It handles the full lifecycle: registration, real-time access, host automation, UI binding, modulation, and state serialization.

## Core Types

### ParamID

Every parameter has a unique `uint32_t` identifier that must be stable across plugin versions. Use a hash or manual assignment.

```cpp
constexpr pulp::state::ParamID kGain = 1;
constexpr pulp::state::ParamID kPan  = 2;
constexpr pulp::state::ParamID kMix  = 3;
```

### ParamRange

Defines the numeric range and normalization of a parameter. Hosts work in normalized [0, 1] space; Pulp maps between real and normalized values automatically.

```cpp
ParamRange{.min = -60.0f, .max = 12.0f, .default_value = 0.0f}  // dB
ParamRange{.min = 20.0f, .max = 20000.0f, .default_value = 1000.0f}  // Hz
ParamRange{.min = 0.0f, .max = 1.0f, .default_value = 0.5f, .step = 0.01f}  // quantized
```

If `step > 0`, values snap to the nearest step when denormalized.

### ParamInfo

Immutable metadata registered once at initialization.

```cpp
store.add_parameter({
    .id = kGain,
    .name = "Gain",
    .unit = "dB",
    .range = {-60.0f, 12.0f, 0.0f},
    .group_id = 0,
    .to_string = [](float v) { return std::to_string(v) + " dB"; },
    .from_string = [](const std::string& s) { return std::stof(s); },
});
```

Fields:
- `id` — unique stable identifier
- `name` — registered name and default display name
- `unit` — display unit string ("dB", "Hz", "%", "ms")
- `range` — min/max/default/step
- `group_id` — for hierarchical organization (0 = ungrouped)
- `to_string` — optional display formatter (plain value → text)
- `from_string` — optional string parser (text → plain value)
- `rate` — `ControlRate` by default; `AudioRate` marks the parameter as audio-rate capable for adapters and graph/modulation integrations
- `smoothing_ramp_seconds` — optional control-rate smoothing time; `0` means off
- `kind` — declare a two-state parameter as `ParamKind::Toggle` so AU publishes the Boolean unit (otherwise it is Generic); `Enum` and `Integer` are likewise opt-in
- `affects_others` — `false` by default. Set it on a parameter whose change moves other parameters, such as a mode or preset selector that rewrites a group of controls. A host cannot otherwise know the other values changed behind its back, so it keeps showing stale values. What each format does:
  - **AU v2 and v3** publish `kAudioUnitParameterFlag_IsGlobalMeta` on that parameter. The flag only declares that the parameter can change others; it does not report anything. The plug-in must still report each dependent parameter it changes through the normal parameter-change path.
  - **VST3 and CLAP** have no per-parameter equivalent: they can only announce, for the whole plug-in and after the fact, that values changed (VST3 `restartComponent(kParamValuesChanged)`, CLAP `params.rescan(CLAP_PARAM_RESCAN_VALUES)`). VST3 `kIsProgramChange` marks a program-selection parameter and CLAP `CLAP_PARAM_REQUIRES_PROCESS` says how a change is applied; neither declares "changing this moves others". The field has no effect on those formats.
  Leave it off for an ordinary control.

`to_string` / `from_string` are surfaced to the host's generic editor and
text-entry fields by every format adapter: VST3 `getParamStringByValue` /
`getParamValueByString`, AU `kAudioUnitProperty_ParameterStringFromValue` /
`...ValueFromString` (plus `GetParameterValueStrings` for discrete params), and
CLAP `value_to_text` / `text_to_value`. Adapters convert between the host's
normalized domain and your plain (min..max) value automatically; a parameter
that declares neither converter keeps the host's stock numeric formatting.

### Ordering / identity stability across versions

A parameter's host-facing ID (`ParamID`, mapped 1:1 onto the VST3 `ParameterInfo::id`,
AU `AudioUnitParameterID`, and CLAP `clap_param_info_t::id`) and its registration
index are the keys a DAW session, preset, and automation lane persist against.
The only always-safe way to evolve a shipped plugin is **append-only**: keep every
existing parameter at its existing index and ID, and add new ones at the end.
`pulp/state/param_ordering.hpp` (`diff_param_ordering` / `param_ordering_stable`)
is an author-side guard you can assert in a unit test to catch a re-order, re-ID,
or removal before release.

### ParamValue

Thread-safe atomic value for lock-free audio/UI communication. Uses `std::atomic<float>` with relaxed ordering.

```cpp
ParamValue gain(0.0f);

// Audio thread reads:
float g = gain.get();
float g_mod = gain.get_modulated();  // base + modulation offset

// UI thread writes:
gain.set(-6.0f);
```

Why relaxed ordering is safe: each parameter is independent. There is no dependency between reading param A and param B. For coherent multi-field reads (e.g., transport state), use `SeqLock<T>` instead.

## StateStore

### Changing the label of a fixed macro

An instrument can expose a fixed set of automatable macros while each preset
assigns them to different controls. Keep the registered ID and scripting key
stable. Set the display name when installing the preset on the control thread.

```cpp
store.set_parameter_display_name(kMacro4, "Wow Depth");
auto label = store.parameter_display_name(kMacro4);
store.set_parameter_display_name(kMacro4, "");  // Restore the registered name.
```

The overlay leaves the value, range, order and automation ID unchanged.
Reapply it when restoring the preset. CLAP hosts read it through
`clap_plugin_params.get_info`. A successful state load requests a value
refresh and includes an information refresh if any labels changed. During
playback the next processing block requests a main-thread callback for
pending names. The callback asks the host to refresh parameter information.
With playback stopped, a direct query returns the current label. A host
that caches metadata can keep the old label until the next callback or
state load.

Centralized parameter storage. Owns all `ParamValue` instances and provides the thread-safe access API.

### Registration

Called once in `Processor::define_parameters()`:

```cpp
void define_parameters(state::StateStore& store) override {
    store.add_parameter({.id = kGain, .name = "Gain", .unit = "dB",
                         .range = {-60.0f, 12.0f, 0.0f}});
    store.add_parameter({.id = kPan, .name = "Pan", .unit = "",
                         .range = {-1.0f, 1.0f, 0.0f}});

    // Optional: organize into groups
    store.add_group({.id = 1, .name = "Dynamics"});
    store.add_parameter({.id = kThreshold, .name = "Threshold", .unit = "dB",
                         .range = {-60.0f, 0.0f, -20.0f}, .group_id = 1});
}
```

Each ID can be registered once. A second `add_parameter` under an ID already in
use is refused: the first registration is kept, nothing is added (a host never
sees one ID twice), an error is logged naming both parameters, and
`add_parameter` returns false and `duplicate_registrations()` counts it. It does
not assert, so a host that is only scanning the plug-in is not aborted; tests
should check `duplicate_registrations() == 0`. To change a parameter's range or
texts, compute them before registering it.

### Reading Values (Audio Thread)

```cpp
void process(...) override {
    float gain_db = state().get_value(kGain);        // raw value
    float gain_mod = state().get_modulated(kGain);   // base + CLAP modulation
    float gain_norm = state().get_normalized(kGain);  // [0, 1]
}
```

All reads are lock-free (atomic loads, relaxed ordering). Safe for the audio thread.

### Writing Values

```cpp
state().set_value(kGain, -6.0f);           // raw value
state().set_normalized(kGain, 0.5f);       // from normalized
state().reset_to_default(kGain);           // back to default
state().reset_all_to_defaults();           // reset everything
```

### Modulation (CLAP)

CLAP hosts can modulate parameters per-voice. The modulation offset is separate from the base value:

```cpp
state().set_mod_offset(kCutoff, 0.2f);     // absolute offset
state().add_mod_offset(kCutoff, 0.05f);    // stack on top
state().reset_all_mod();                    // clear all offsets

// In process(), read the modulated value:
float cutoff = state().get_modulated(kCutoff);  // base + offset
```

The CLAP adapter handles `CLAP_EVENT_PARAM_MOD` events and applies the current
block's absolute modulation amount with `set_mod_offset()` before process runs.
`add_mod_offset()` remains available for code that intentionally stacks
multiple modulation sources in its own processing layer.

For plugin-owned modulation matrices, `state::ModulationLane` records source
identity, target parameter, scope (`Global`, `Voice`, `Note`, or `GraphNode`),
rate (`Control` or `Audio`), units, mix mode, and depth separately from the
base parameter value. `validate_modulation_lane()` rejects invalid source/target
IDs, non-writable or non-modulatable targets, incompatible scopes, and
audio-rate sources aimed at control-rate parameters before the route reaches
audio processing.

CLAP `PARAM_MOD` is represented as a global, control-rate host modulation lane
before the adapter applies the block-local `StateStore` modulation offset.
CLAP note identity fields (`note_id`, `port_index`, `channel`, `key`) are still
accepted for compatibility but are not routed as per-note lanes yet.

MPE expression events (`PitchBend`, `Pressure`, and `Timbre`) should be modeled
as voice-scoped `state::ModulationLane` records when a synth turns them into a
plugin-owned modulation matrix. Note on/off events are lifecycle events, not
modulation lanes; expression events should use `Replace` because each event
carries the current absolute per-voice expression value.

## Sample-Accurate Automation

The VST3, AU v2 and CLAP adapters preserve sparse host automation points in a
per-block `ParameterEventQueue` and expose it during `Processor::process()`,
each point at its offset in the block. AU v2 renders one call per slice
between scheduled events, with each slice's points relative to the slice. AU
v3, LV2, AAX and the standalone and headless hosts deliver every point too.

Sample-accurate delivery is the default, and the speedup is an opt-out rather
than an opt-in, because a processor that reads `param_events()` and silently
received an empty queue would step its automation once per block (zipper noise
on sweeps) with nothing failing, warning, or refusing to compile. The AU v2
per-slice render is the default for the same reason: rendering once per buffer
changes the output of a processor that reads the store inside each slice.

A processor that reads its parameters once per block, through
`state().get_value()`, opts out:

```cpp
bool wants_sample_accurate_parameters() const override { return false; }
```

Those three adapters then write each automated parameter's last value in the
block to `StateStore`, leave the queue empty, and AU v2 renders the buffer in
one call, so dense automation costs the processor nothing per point. A
sample-accurate processor that reads automation only through `param_events()`
can also override `wants_au_scheduled_parameter_slices()` to return false: AU
v2 then renders the buffer in one call with every point at its buffer offset
(a scheduled ramp arrives as a step to the ramp's starting value plus a ramp
to its value at the block's end), as VST3 and CLAP do:

```cpp
bool wants_au_scheduled_parameter_slices() const override { return false; }
```

The adapters ask both hooks once, when they create the processor, so the
answer must not change afterwards. The examples and
the `pulp create` templates opt out because they read parameters once per
block.

Opting out a processor that does read `param_events()` is the one way to get
this wrong: its queue is always empty and its parameters move once per block.
The VST3, AU v2 and CLAP adapters record such a read on the audio thread (one
relaxed atomic store) and log a warning once per processor, naming the
processor and the override to remove. The warning is logged at deactivation or
teardown, off the audio thread: VST3 `setActive(false)` and `terminate()`,
CLAP `deactivate` and `destroy`, AU v2 `Cleanup()`.

The record is a fixed table of 256 slots per plug-in module, found by
hashing the queue's address and probing at most 8 slots, so the audio thread
never allocates or locks for it. With very many opted-out instances of one
plug-in alive at once (hundreds), a new instance may find no free slot and
its misuse goes unreported; the warning is a development aid, not a
guarantee.

```cpp
void process(audio::BufferView<float>& output,
             const audio::BufferView<const float>& input,
             midi::MidiBuffer&,
             midi::MidiBuffer&,
             const format::ProcessContext&) override {
    if (const auto* events = param_events()) {
        for (const auto& event : *events) {
            // event.param_id, event.sample_offset, event.value
        }
    }
}
```

Adapters still dual-write `StateStore` before `process()` so old processors
continue to see the block-end value from `state().get_value(id)`. Processors
that split a block should seed a `ParamCursor` with their own pre-automation
snapshot:

```cpp
std::array<format::ParamSnapshotEntry, 1> initial{{
    {kGain, previous_gain_},
}};

format::for_each_subblock(output, input, state(), param_events(), initial,
    [&](auto& out, const auto& in, const format::ParamCursor& params) {
        const float gain = params.value(kGain);
        // Process this sub-block with a coherent gain value.
    });

previous_gain_ = state().get_value(kGain);
```

`for_each_subblock` never mutates `StateStore`; it advances a block-local
cursor as event offsets are crossed. `ParamCursor` honors
`ParameterEvent::ramp_duration_sample_frames` when you advance it to
intermediate sample offsets, and `value_at(id, sample_offset)` can query an
active ramp without moving the cursor. The interpolation is independent of host
block size, so a 2048- or 4096-sample block still uses the sparse event offsets
as split points and lets the processor query ramp values inside the long span.
`ParamInfo::smoothing_ramp_seconds` and `format::ControlRateParamSmoother`
provide an opt-in ramp for processors that want click-free block-rate changes
without splitting into sub-blocks.

SignalGraph automation follows the same split. Sparse `connect_automation()`
delivers two source-block-relative control points per graph block; the
processor decides whether to step, subblock, or interpolate them with
`ParamCursor`. The sparse stream is not delayed for graph PDC. For modulation
that must remain phase-aligned with a delayed audio path, use an audio-rate
parameter and `connect_audio_rate_modulation()`.

`ParameterEventQueue` is fixed-capacity and real-time safe. If more than
1024 events arrive in one block, `push()` returns `false`, preserves the
events already queued, and records the drop count for that block via
`overflowed()` / `dropped_event_count()`. `clear()` starts the next block and
resets the overflow counters. Format adapters drop excess events instead of
allocating or resizing on the audio thread; legacy block-end `StateStore`
writes still reflect the host's latest value.

Dense audio-rate modulation is a separate ProcessBlock-native contract:
`format::EventBlock::audio_rate_modulations` holds borrowed
`AudioRateModulationView` lanes with one plain-domain value per frame. Do not
encode those lanes as one `ParameterEventQueue` entry per sample. The legacy
`process_processor_block()` adapter leaves dense lanes out of
`Processor::param_events()`. A native in-process processor opts in by declaring
`descriptor.node_capabilities.consumes_audio_rate_modulations = true` and
overriding `Processor::process_block(ProcessBlock&)`; its graph binding then
publishes the borrowed lanes without changing the parameter's persistent base
value or `StateStore` generation. Hosted AU, VST3, CLAP, LV2, WAM, and WebCLAP
adapters retain their existing sparse parameter-event behavior.

## Binding (UI Integration)

`Binding` wraps a parameter with reactive change notification and gesture tracking. Use it in UI widgets.

### Creating Bindings

```cpp
Binding gain_binding(store, kGain);

// Or create bindings for all parameters at once:
auto all_bindings = create_bindings(store);
```

### Reading and Writing

```cpp
float value = gain_binding.get();
float norm = gain_binding.get_normalized();
gain_binding.set(-6.0f);
gain_binding.set_normalized(0.5f);
gain_binding.reset();  // back to default
```

### Gesture Tracking

Wrap user interactions (mouse drag, scroll) in begin/end gesture calls. This tells the host to group the changes into one undo step:

```cpp
// On mouse down:
gain_binding.begin_gesture();

// On mouse drag:
gain_binding.set_normalized(knob_position);

// On mouse up:
gain_binding.end_gesture();
```

`begin_gesture()` / `end_gesture()` forward to the host's undo grouping (VST3
`beginEdit`/`endEdit`, AU parameter-change gesture events, CLAP gesture events),
which are **main-thread only**. A background writer — e.g. a MIDI-learn engine
setting a mapped parameter from a timer thread — must not call them directly.
Use `Binding::set_from_background(value)` (or `StateStore::run_gesture_on_main`
for a custom body), which marshals the whole begin→set→end gesture onto the host
main thread via `MainThreadDispatcher`. Plain `set()` / `set_normalized()` remain
safe from any thread; only the gesture entry points are confined.

Register callbacks that fire when the value changes (from user interaction or host automation):

```cpp
gain_binding.on_change([&](float new_value) {
    knob.repaint();
});
```

### Polling for External Changes

Host automation changes parameters without going through the Binding. Call `poll()` periodically from the UI thread to detect these:

```cpp
// In a timer callback (e.g., 30 Hz):
if (gain_binding.poll()) {
    // Value changed externally — UI will be updated via on_change callback
}
```

## State Serialization

StateStore serializes all parameter values to a binary format for DAW project save/load:

```cpp
// Save
std::vector<uint8_t> data = store.serialize();

// Load
bool ok = store.deserialize(data);
```

The format includes a version number and CRC32 checksum:

```
[4 bytes: magic] [4 bytes: version] [4 bytes: param count] [per param: 4 bytes id + 4 bytes value] [4 bytes: CRC32]
```

Use `set_state_version()` for forward compatibility when adding parameters in new plugin versions.
If an old saved state needs a structural upgrade before the current reader can
load it, call `StateStore::register_state_migration()` on that store to add a
step from the old version to the next version. Migration is a load-time/offline
operation; the audio thread never runs it. Pulp reads registered older state
versions forward to the current version, writes the current version, and fails
closed on unreadable or future versions rather than silently dropping parameter
values.

## Processor-Owned Plugin State

`StateStore` is intentionally limited to flat, automatable parameters. Anything
that should survive host/session recall but should not appear in the host's
automation lane belongs in `Processor`'s plugin-owned state hooks instead:

```cpp
std::vector<uint8_t> serialize_plugin_state() const override;
bool deserialize_plugin_state(std::span<const uint8_t> data) override;
```

Typical examples:

- snapshot banks or scene slots
- variable layouts that change what the parameters mean
- editor/model state stored as `StateTree` JSON or a custom binary payload

Format adapters, `HeadlessHost`, and `ValidationHarness` save an outer
host-facing blob. The inner `StateStore` payload remains the same parameter-only
binary format shown above. If `serialize_plugin_state()` returns an empty blob,
Pulp preserves the legacy raw `StateStore` format for backward compatibility.
The outer envelope has its own version and migration registry so envelope
changes can be read from older versions before the inner `StateStore` and
plugin-owned payloads are restored.

`deserialize_plugin_state()` receives an empty span when loading an older blob
that contains only `StateStore` data. Override implementations should treat
empty input as "reset persisted plugin-owned state to defaults".

State blobs carry content or root-relative references, never absolute paths. A
session or preset is authored by whoever saved it, so a path inside it is
untrusted input: a plugin that restored it verbatim would open any file the
author named. A plugin that still has to read a path from an older blob should
pass it through `pulp::audio::confine_restored_path(path, root)`
(`core/audio/include/pulp/audio/restored_path.hpp`), which follows symlinks and
returns the path only when it resolves inside the directory the plugin is
allowed to read from, and skip the file (with a log line) otherwise.

## MIDI Learn

Mapping hardware controllers to parameters, including learn-by-moving, is covered
in [MIDI Learn](midi-learn.md).

## Thread Model

| Thread | Can Read | Can Write | Mechanism |
|--------|----------|-----------|-----------|
| Audio thread | `get_value()`, `get_modulated()` | `set_value_rt()` for host-driven writes | `std::atomic` relaxed + SPSC listener queue |
| UI thread | `Binding::get()`, `poll()` | `Binding::set()` | `std::atomic` relaxed |
| Host thread | `serialize()` | `deserialize()`, `set_value()` | `std::atomic` relaxed, mutex for listeners |

The generic listener path can allocate when main-thread listeners are
marshalled through an event loop. Format adapters use `set_value_rt()` on the
audio thread, which writes the atomic value and defers main-thread listener
callbacks through a bounded SPSC queue drained by the UI tick.

## Format Adapter Integration

Format adapters sync parameters bidirectionally:

- **Host → Plugin**: adapters read host parameter changes, preserve sample offsets in `ParameterEventQueue`, attach the queue via `Processor::param_events()`, and call `store.set_value_rt()` before `process()` for legacy block-end reads
- **Plugin → Host**: adapters snapshot values before `process()`, then emit output events for any changes after
- **UI → Host**: `Binding::begin_gesture()` / `end_gesture()` forward to host undo system
- **CLAP modulation**: adapter handles `CLAP_EVENT_PARAM_MOD` and calls `set_mod_offset()` / `add_mod_offset()`

Host/project save-load uses both layers:

- **Automatable state**: `StateStore::serialize()` / `deserialize()`
- **Opaque plugin-owned state**: `Processor::serialize_plugin_state()` / `deserialize_plugin_state()`

## Ranges and texts generated in code

A parameter's range, default and value texts may be computed in code instead of
listed: `define_parameters()` builds the `ParamInfo` however it likes (a loop, a
formula, a table read at start-up) before calling `StateStore::add_parameter()`.
Pulp has no separate parameter-description file to snapshot, so the
`StateStore` registration is the one source every adapter reads; whatever
`define_parameters()` registered is what each host sees.

- **AU v2:** `GetParameterInfo` reports the registered minimum, maximum and
  default, and sets `ValuesHaveStrings` when `to_string` is set;
  `ParameterStringFromValue` and `ParameterValueFromString` call `to_string` and
  `from_string`.
- **VST3:** `normalizedParamToPlain` and `plainParamToNormalized` use the
  registered range, `getParamStringByValue` and `getParamValueByString` use the
  converters, and `ParameterInfo::defaultNormalizedValue` comes from the
  registered default.
- **CLAP:** `clap.params` `get_info` reports the registered minimum, maximum and
  default; `value_to_text` and `text_to_value` call the converters.

Two things to keep in mind. Everything a host reads about a parameter's shape
must be final when `define_parameters()` returns: the adapters read it at
initialisation and again on each query, and registering the same ID twice does
not replace the first registration. And the texts must be a pure function of
the value, because hosts call them from the main thread at any time.

`test/support/generated_range_processor.hpp` is a processor that widens a base
0 to 127 range to 0 to 2400 by a formula and generates its texts ("12.0 st" at
1200); the VST3, AU v2 and CLAP tests read the range, default and texts back
through each adapter's host-facing API, and a second build of the same
processor with the base range is the control that shows the tests can tell the
two apart.
