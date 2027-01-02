---
name: auv2
description: Audio Unit v2 adapter work for Pulp — picking the right AU component type (aufx/aumf/aumi/aumu) and its matching entry macro, wiring MIDI input and output (including the aumi MIDI-processor adapter), sharing the base-class-free adapter surface, and avoiding the DAW-side component cache that silently masks repackaging.
requires:
  scripts: []
  tools: []
---

# AU v2 Skill

Use this when you are:

- Touching any AU v2 adapter — effect (`au_v2_adapter`), instrument (`au_v2_instrument`), MIDI processor (`au_v2_midi_processor`), or their shared surface (`au_v2_common`)
- Changing how Pulp packages AU v2 plug-ins in CMake (`tools/cmake/PulpUtils.cmake`, `tools/cmake/PulpInfoPlist.au.in`)
- Debugging "plug-in loads but never receives MIDI" reports against an AU host
- Picking or changing a plug-in's AU component type (4-char `type` in the Info.plist)
- Wiring new AU v2 features that require splitting base-class inheritance (adding `AUMIDIBase`, `MIDIOutput`, etc.)

Scope is AU v2 only. AU v3 (AUAudioUnit-based app extensions) has different rules and lives behind the `ios` skill + `core/format/src/au_adapter.mm`.

On macOS, the AUv2 Cocoa view starts with the editor’s preferred size. If a resizable fixed-design editor would exceed the primary display’s visible frame, the adapter fits it to that frame before attachment while honoring the editor’s size hints.

## AU v2 Component Types — Pick the Right 4cc

Hosts route MIDI based on the bundle's `type` field. Getting this wrong produces a silent-failure: the plug-in scans, loads, renders audio, and never sees a MIDI event.

| `type` | Constant                    | Audio I/O | MIDI I/O | When to use                                |
|--------|-----------------------------|-----------|----------|--------------------------------------------|
| `aufx` | `kAudioUnitType_Effect`       | in + out  | none     | Audio-only effect (compressor, EQ, reverb) |
| `aumf` | `kAudioUnitType_MusicEffect`  | in + out  | in       | Effect that wants inbound MIDI (arpeggiator on audio, MIDI-triggered gate, vocoder w/ MIDI carrier) |
| `aumi` | `kAudioUnitType_MIDIProcessor`| none      | in + out | MIDI-only processor (transpose, arp, chord, note filter) |
| `aumu` | `kAudioUnitType_MusicDevice`  | out only  | in       | Instrument / synth                         |

**Load-bearing rule:** Logic, MainStage, GarageBand, and other AU hosts will **never** call `MIDIEvent` / `HandleMIDIEvent` on an `aufx`-typed plug-in. If a plug-in's `Processor::descriptor()` sets `accepts_midi = true` and the bundle is still packaged as `aufx`, MIDI silently disappears — the adapter looks correct, the Info.plist looks correct to a casual reader, but no MIDI arrives.

Pulp's `pulp_add_plugin()` automates the choice from two inputs:

1. `CATEGORY` — `Effect` | `Instrument` | `MidiEffect`
2. `ACCEPTS_MIDI` — bool option that mirrors `PluginDescriptor::accepts_midi`

The resulting mapping is resolved centrally by
`tools/cmake/PulpPluginMetadata.cmake` and consumed by both `_pulp_add_au`
and `_pulp_add_auv3`:

```
(Instrument,  *)     -> aumu
(MidiEffect,  *)     -> aumi
(Effect,      true)  -> aumf    <-- easy to forget
(Effect,      false) -> aufx
```

When you add a new example or change an existing one's descriptor to declare `accepts_midi = true`, you **must** also add `ACCEPTS_MIDI` to its `pulp_add_plugin()` call. There is no runtime fallback — the two surfaces are independent and the CMake flag is what ends up in the Info.plist.

Do **not** pass `PRODUCES_MIDI` to `pulp_add_plugin()`. MIDI output is
declared by `PluginDescriptor::produces_midi` in processor code and consumed
by the format/runtime layer where supported; it is not a CMake packaging flag.
If a caller passes `PRODUCES_MIDI` anyway, CMake warns and ignores it so stale
docs/tests cannot imply a fake packaging effect.

The metadata resolver also owns AU/AUv3 four-character code validation and AU
integer version parsing. Keep it packaging-only: it must not absorb
`pulp_add_plugin()` content reload metadata or the DSP/UI hot-reload helpers
(`pulp_add_reload_logic`, `pulp_reload_host`, `pulp_reload_host_ui`).

## MIDI Input Wiring

### The entry FACTORY must dispatch MusicDevice selectors — not just the base class

Two independent things must both be true for an `aumf` to receive MIDI, and it is easy to get the first and miss the second:

1. The adapter **class** must implement the MIDI methods — `PulpAUEffect` derives `AUMIDIEffectBase` and overrides `HandleMIDIEvent` / `HandleSysEx`. ✅ (always true for Pulp effects)
2. The component **entry** must register through a factory whose *lookup table* carries the MusicDevice selectors. A factory only dispatches the selectors its lookup knows. `ausdk::AUBaseFactory` (`AUBaseLookup`) has **no** MusicDevice selectors, so even though the class implements `HandleMIDIEvent`, the host's `MusicDeviceMIDIEvent` call returns **-4 (unimpErr)** — no note ever reaches the adapter, and `auval -v aumf` fails with `-4 IN CALL MusicDeviceMIDIEvent` (often with a cascading `Bad Max Frames` line that clears once the MIDI dispatch is fixed).

So the entry macro is type-specific:

| Macro | Factory | Use for |
|-------|---------|---------|
| `PULP_AU_PLUGIN` (`au_v2_entry.hpp`) | `ausdk::AUBaseFactory` | `aufx` (audio-only effect) |
| `PULP_AU_MIDI_PLUGIN` (`au_v2_entry.hpp`) | `ausdk::AUMIDIEffectFactory` (`AUMIDILookup` = MIDIEvent + SysEx) | `aumf` (MIDI-receiving effect) |
| `PULP_AU_MIDI_EFFECT` (`au_v2_midi_effect_entry.hpp`) | `ausdk::AUMIDIEffectFactory` | `aumi` (MIDI processor) |
| `PULP_AU_INSTRUMENT` (`au_v2_instrument_entry.hpp`) | `ausdk::AUMusicDeviceFactory` (`AUMusicLookup` = + StartNote/StopNote) | `aumu` (instrument) |

**Three surfaces must agree** for an `aumf`, or the component is invalid: `descriptor().accepts_midi = true`, the `aumf` type (CMake `ACCEPTS_MIDI` or a hand-written `Info.plist.au`), **and** `PULP_AU_MIDI_PLUGIN` in the plugin's `au_v2_entry.cpp`. The dispatch contract is pinned by `test/test_au_v2_effect.cpp` (`[dispatch]` — asserts `AUMIDILookup` routes `kMusicDeviceMIDIEventSelect` and `AUBaseLookup` does not), so a regression to the base factory fails in CI instead of at auval/Logic time.

**The `aumu` instrument variant is the same trap** (seen with PulpTempoSampler): a `category = Instrument` plugin gets an `aumu` Info.plist from CMake, but if its `au_v2_entry.cpp` uses `PULP_AU_PLUGIN` (→ `AUBaseFactory`) instead of `PULP_AU_INSTRUMENT` (`#include <pulp/format/au_v2_instrument_entry.hpp>` → `AUMusicDeviceFactory`/`AUMusicLookup`), the host's `MusicDeviceMIDIEvent` returns **-4**. The plugin loads and plays UI-triggered audio (slice taps, on-screen keyboard — those bypass host MIDI via the UI→audio queue), so it looks fine, but **silently ignores all host MIDI in Logic/Ableton**. `auval -v aumu` catches it (`Test MIDI` fails); the same `[dispatch]` test now also pins `AUMusicLookup` carries the selector and `AUBaseLookup` does not. The factory name (`<ClassName>Factory`) is identical across both macros, so swapping `PULP_AU_PLUGIN` → `PULP_AU_INSTRUMENT` keeps the generated `Info.plist` factory reference valid.

**Construct the processor once.** `PulpAUInstrument` creates its `Processor` before the `MusicDeviceBase` constructor runs and sizes the input/output element counts from that instance's descriptor, so the registered factory is called exactly once per instance (pinned by `[construction]` in `test/test_au_v2_instrument_rt.mm`). Do not reintroduce a throwaway `factory()` probe to read the descriptor: a plug-in with an expensive constructor pays for every extra call on each open.

### Flow

The adapter inherits `AUMIDIEffectBase` (`AUEffectBase` + `AUMIDIBase`) so the SDK's `MIDIEvent` / `SysEx` entry points exist. Inbound MIDI flows:

```
host -> AUMIDIBase::MIDIEvent(status, data1, data2, frame)
     -> AUMIDIBase::HandleMIDIEvent(strippedStatus, channel, data1, data2, frame)
     -> PulpAUEffect::HandleMIDIEvent(...)   <-- our override
        - decode_midi_event(...) -> MidiEvent
        - try_push onto the lock-free midi_in_queue_
```

At the top of `ProcessBufferLists()` we drain wait-free:

```
while (auto ev = midi_in_queue_.try_pop())   midi_in.add(*ev);
while (auto sx = sysex_in_queue_.try_pop())  midi_in.add_sysex_copy(...);
midi_in.sort()    // sample-accurate ordering
processor_->process(..., midi_in, midi_out, ctx)
```

The instrument adapter (`core/format/src/au_v2_instrument.cpp`) uses the same lock-free queue pattern against the `MusicDeviceBase` base class.

## The `aumi` MIDI processor (`PulpAUMidiProcessor`)

`core/format/src/au_v2_midi_processor.cpp` + `.hpp`, reached from a plugin via
`PULP_AU_MIDI_EFFECT` in `au_v2_midi_effect_entry.hpp`. Example:
`examples/pulp-transpose` (auval-validated `aumi`). Tests:
`test/test_au_v2_midi_processor.cpp` — a live adapter, host MIDI in through the
SDK entry points, a host-installed `kAudioUnitProperty_MIDIOutputCallback`, and
`Render()` driving the block.

The four decisions, each of which has a silent-failure mode if reversed:

- **Base is `MusicDeviceBase`, not `AUMIDIEffectBase`.** `AUMIDIEffectBase`
  derives `AUEffectBase`, which is `AUBase(ci, 1, 1)` and pulls input element 0
  every render — a MIDI processor has no audio input to pull. `MusicDeviceBase`
  is `AUBase + AUMIDIBase` with the `MIDIEvent`/`SysEx` forwarding and the
  MIDI-mapping property delegation already wired.
- **Element shape is 0 inputs / 1 output.** The output element carries no
  signal (the render path zeroes it and ORs in
  `kAudioUnitRenderAction_OutputIsSilence`) but it MUST exist: an AU v2 host
  advances a plugin by *rendering* it, and rendering is what drains the inbound
  MIDI queue, runs `process()`, and fires the MIDI-output callback. With zero
  output elements there is no bus to pull and the plugin never runs. `auval -v
  aumi` accepts this shape and reports `Input Scope Bus Count: 0`.
- **The main OUTPUT bus handed to `process(ProcessBuffers&)` is zero-channel but
  marked ACTIVE.** This is load-bearing. The default projection in
  `Processor::process(ProcessBuffers&)` does `if (!main_output()) return;`, and
  `main_output()` returns null for an inactive bus — so an inactive output bus
  means a MIDI effect written against the classic
  `process(out, in, midi_in, midi_out, ctx)` signature never runs at all, and
  the plugin passes nothing through with no error anywhere.
- **Override `HandleMIDIEvent`, not the per-message hooks.**
  `MusicDeviceBase::HandleNoteOn`/`HandleNoteOff` route notes into `StartNote`/
  `StopNote`, which an `aumi` does not implement — every note would be dropped.
  Intercepting at `HandleMIDIEvent` (as the effect adapter does) takes the whole
  stream before that dispatch.

Two behavioral differences from the effect adapter, both deliberate:

- **MIDI output is advertised unconditionally**, not gated on
  `descriptor().produces_midi`. An `aumi` that cannot emit MIDI has no reason to
  exist, and gating would turn a forgotten `produces_midi = true` into silently
  discarded output with no diagnostic. (The effect adapter still gates, so a
  plain `aufx` never advertises a MIDI output.)
- **Bypass is a WIRE, not a mute.** A declared Bypass parameter makes the
  adapter copy `midi_in` to `midi_out` untouched and skip `process()`. The
  audio-effect adapters do the opposite for MIDI (drop it), which is right when
  the plugin's MIDI is a *side product* — an arpeggiator on an audio track
  should not keep emitting while bypassed. For a MIDI processor the stream *is*
  the signal path, so dropping it would silence every instrument downstream of
  the bypassed slot. No bypass parameter is synthesized here:
  `kAudioUnitProperty_BypassEffect` lives on `AUEffectBase`, so on an `aumi` a
  synthesized control would be an ordinary parameter with no host bypass
  semantics behind it.

**`auval -v aumi` is a weak gate.** It stops after the parameter surface — no
render test, no MIDI test, no channel-config negotiation (all of which it runs
for `aufx`/`aumu`). A green `auval` on an `aumi` proves discovery, open,
initialize, scope formats, properties, and parameter persistence, and nothing
about MIDI actually flowing. In-DAW MIDI-FX behavior needs a host. Corollary:
an `aumi` built on the *effect* adapter (1 audio in / 1 audio out) also passes
`auval -v aumi` — the validator will not tell you the element shape is wrong.

## Shared adapter surface — `au_v2_common.hpp`

The three adapters derive three different SDK bases, so anything that does not
need a specific base lives in `core/format/include/pulp/format/au_v2_common.hpp`
(+ `src/au_v2_common.cpp`) and all three call it: the parameter surface
(`fill_parameter_list` / `fill_parameter_info` /
`fill_parameter_clump_property_info` / `fill_parameter_clump_name` /
`fill_parameter_value_strings` / `parameter_string_from_value` /
`parameter_value_from_string`), the editor→host parameter bridge
(`wire_host_parameter_bridge` + the `ScopedHostParamWrite` echo guard), preset
state (`save_pulp_state` / `restore_pulp_state`), factory presets
(`FactoryPresetTable`, in the separate `au_factory_presets.hpp` so the AU v3
unit shares it without pulling AudioUnitSDK), the MIDI-output callback
handoff (`MidiOutputCallbackPublisher`, `make_midi_output_names`), the Cocoa-view
hook, `decode_midi_event`, the render `ProcessContext` builders, and
`MidiOutputPacketBuilder`. Add a fourth adapter by calling these, not by copying
a third implementation.

Valid `StateStore` parameter groups project to AU v2 clumps on all three
adapters: parameter info carries `kAudioUnitParameterFlag_HasClump` and the
group ID, while `kAudioUnitProperty_ParameterClumpName` returns the validated
full root-to-leaf path. AU clumps are flat metadata, so the full path represents
nested groups honestly; invalid graphs and unknown/ungrouped parameters expose
no clump. Honor `AudioUnitParameterNameInfo::inDesiredLength` when serving a
bounded name request.

**Do NOT introduce a `pulp::format::au::detail` namespace.** `pulp::format::detail`
already exists and carries `PlayheadSnapshot`, `au_output_offset`,
`audio_buffer_list_shape_matches`, and friends; a nested `au::detail` shadows it
for every unqualified `detail::` use inside `pulp::format::au`, and the failures
are confusing "no type named X in namespace pulp::format::au::detail" errors far
from the cause. The shared helpers sit directly in `pulp::format::au`.

### Decode helper: `decode_midi_event()`

`AUMIDIBase::HandleMIDIEvent` delivers the status byte already split into a top nibble and a separate channel. The free function `pulp::format::au::decode_midi_event(status, channel, data1, data2)` in `core/format/include/pulp/format/au_v2_adapter.hpp` recombines them into a `choc::midi::ShortMessage` with the correct on-the-wire status byte and returns a `MidiEvent` with `sample_offset == 0`. Tests cover CC, pitch bend, note-on, program change, and system messages (status 0xF0+ keep their literal byte — channel nibble is ignored).

### SysEx

`AUMIDIBase::HandleSysEx(data, length)` does not carry a per-event sample offset at this SDK layer. We enqueue the payload with `sample_offset == 0` so it is delivered at the leading edge of the current `ProcessBufferLists()` block.

### MPE capability: `kAudioUnitProperty_SupportsMPE`

MPE is a **negotiated** capability, not something a plug-in can just handle.
Logic (and every other MPE-aware host) reads `kAudioUnitProperty_SupportsMPE`
(property ID 58, the v2 bridge of AUv3's `supportsMPE`) to decide whether to
route an MPE zone's per-member-channel stream to this unit at all. A unit that
leaves the property unimplemented is simply never offered MPE input, however
complete its handling — so an MPE plug-in looks broken in Logic's MPE mode with
nothing in the adapter to point at.

All three AU v2 classes (`PulpAUEffect`, `PulpAUInstrument`,
`PulpAUMidiProcessor`) answer it through the shared helpers
`fill_supports_mpe_property_info` / `fill_supports_mpe` in
`au_v2_common.hpp`, reading `descriptor_.effective_capabilities().supports_mpe`
— the same opt-in the AUv3 adapter's `-supportsMPE` returns, so the two cannot
disagree. A plug-in that did not opt in gets `kAudioUnitErr_InvalidProperty`,
which is what a host reads as "no" and matches leaving it unimplemented.

Add the property to **all three** classes when touching this. A helper wired
into only the instrument leaves an `aumf`/`aumi` MPE plug-in silently
unreachable, and no test that exercises one class catches it.
### Host workgroup: `kAudioUnitProperty_RenderContextObserver`

A processor that runs auxiliary realtime threads (a worker pool, an emulator
thread that feeds the next callback) implements `AudioWorkgroupClient`, and
needs the host's render workgroup so those threads are scheduled with the
render thread. AUv3 hosts get it through `-renderContextObserver`; AU v2 hosts
read `kAudioUnitProperty_RenderContextObserver` (property 60, global scope,
read-only, value type `AURenderContextObserver`). All three AU v2 classes answer
it through `RenderContextObserverProperty` in `au_v2_common.hpp`, which mirrors
the AUv3 block exactly:

- The OS calls the block on the render thread before a render whose workgroup
  changed. It forwards the **borrowed** workgroup (never `os_retain`) to
  `set_audio_workgroup_from_render_context` and runs
  `prepare_audio_workgroup_for_render()`, whose barrier must finish leave/join
  on every worker before the block returns.
- Every `Render` calls `prepare_for_render()` first (idempotent guard).
- `Cleanup` calls `clear_after_render_resources()` **before**
  `processor_->release()`, so workers leave the workgroup while the threads
  still exist.
- It is advertised only for an `AudioWorkgroupClient` processor; others answer
  `kAudioUnitErr_InvalidProperty` ("no auxiliary realtime threads").

Gotchas: the block is created once with `Block_copy` and owned by the
property; `GetProperty` hands out the pointer without transferring ownership.
`static_cast` between `void*` and a block pointer does not compile; the member
is a plain `void*` (ARC-neutral header) with C-style casts in the `.cpp`.
Before this property existed, an AU v2 plug-in's auxiliary threads never saw
a workgroup at all; a processor that must also run on older SDKs keeps its own
no-workgroup fallback (e.g. `pulp::audio::AudioWorkgroup`'s realtime policy)
until a publication arrives.

## Contract editors (`au_v2_contract_view.mm`)

A plug-in that declares `pulp_add_plugin(... UI <package>)` is view-free, since
UI implies NO_EDITOR. Its `*_AU` module therefore compiles
`au_v2_contract_view.mm` instead of the ViewBridge `au_v2_cocoa_view.mm`. That
file is a view-free `AUCocoaUIBase` factory whose class names
(`PulpAUContractViewFactory_<MFR>_<CODE>` and `PulpAUContractHostView_...`) are
per plug-in, and the factory class is exported. Things to keep straight:

- The DAW shows the returned container before the editor's first frame, so the
  factory backs its layer with `Processor::editor_background()` when the
  plug-in declares one. Without that, a first-frame colour check sees the
  container's default, not the plug-in's colour, even when the editor itself
  opens on the right one.

- The factory returns a container `NSView` that owns a `ContractEditorSession`.
  The editor attaches into the container at creation, so the container is its
  `NativeParent` for its whole life. Host frame changes, backing-scale changes,
  window moves and keys reaching the container map onto the session.
  `-dealloc` is the orderly close: gestures are released, then `detach()`.
- A host may dispose the unit while it still holds the view. Each AU adapter
  (effect, instrument, MIDI processor) declares a `ContractSessionRegistry
  contract_sessions_` after `processor_` and hands it out through
  `PulpEditorContext::contract_sessions`, and the view registers its session
  there. The adapter's destruction then closes the editor in order (gestures
  released, `detach()`, destroyed) before the processor that owns its factory
  goes. The container is still alive then, so the editor is detached, never
  invalidated. Keep that member after `processor_`.
- `AudioComponentInstanceDispose` may run off the main thread. Never wait for
  the main thread there: a host whose main thread is waiting for the disposing
  worker would deadlock (a frozen DAW). The registry's `close_all()` instead
  releases every gesture and cuts each session's port from the store at once
  (`StateStoreParamPort::disconnect()` and `disconnect_owner()` are safe from
  any thread), then posts `close_for_owner()` to the main queue holding the
  sessions alive. That is why the registry holds sessions weakly and the view
  holds its session in a `shared_ptr`. By the time the editor closes the
  processor is gone, so an editor must reach the plug-in only through its
  context. `pulp::vellum::Editor` enforces part of that: once the port is cut
  it takes its views out of the tree before the host detaches, because
  detaching still sends a held control its last drag and a cancel. Taking a
  view out can still run a gesture's `on_cancelled`, the end of a drag and
  `on_detached()`; code there, and a root view that handles the pointer itself,
  asks `EditorEnv::owner_reachable()` before it uses the processor.
- `uiViewForAudioUnit:` returns an autoreleased view. A test that must observe
  the view's `-dealloc` before disposing the unit has to drain its own
  autorelease pool first. Otherwise the view outlives the unit and the
  registry's close runs instead of the view's.
- AU v2 has no resize request. An editor's `request_resize` moves the
  container's frame, and the host follows the frame, so the request is a small
  transaction (`requestEditorSize:`): main thread only, never nested (an editor
  asking again from inside `set_size()` gets false), and accepted only when the
  editor takes the size and the frame ends at exactly that size
  (`detail::resize_request_accepted()`). Under Logic
  (`logic_au_v2_container_resize`) the enclosing container must have followed
  too. Otherwise restore the editor's captured pre-request size and the frame's
  origin, then reconcile the frame to the size the editor reports. Do not use
  the old frame size to restore the editor: an earlier host resize may have
  been refused, leaving the frame and editor at different sizes. The container
  branch (a host that resizes its container) is
  proven only through a test seam, `set_contract_resize_follows_container_for_testing`,
  compiled under `PULP_AU_V2_TEST_HOOKS` and absent from shipped builds
  (`pulp-test-au-v2-contract-shipping`); it has not run in a real Logic host.
  It is the same exact-size rule as the ViewBridge path's
  `pulp_resize_logic_auv2_editor`, but it does not walk Logic's window
  hierarchy and does not publish the new size before the frame change.
  The request is the session's pending editor-origin request, so the transaction
  acknowledges it through `set_host_size()`: an editor-asked size is exempt from
  the editor's own limits, and the frame follows only if the editor took it.
- The host may drop the view, or destroy the plug-in, while it resizes. The
  `request_resize` hook therefore keeps the view until the caller's autorelease
  pool drains, and the session checks that it still exists after the hook.
- A host that resizes the container by hand goes through
  `ContractEditorSession::set_host_size()` in `-setFrameSize:`, as VST3
  `onSize` and CLAP `set_size` do: the editor takes a size inside its
  `size_hints()` limits and locked aspect at once, and the frame is moved there
  by the session's snapped-size request (a `-setFrameSize:` through the
  `request_resize` hook) only after the host's sizes have been quiet for
  `kSnapSettleMs`, never inside the host's own call. A fixed-size editor (the
  default: both minimums unset, or `min == max`) takes no host size: it is told
  nothing and the frame returns to its size. The arithmetic is
  `detail::constrain_to_hints()`, a pure function.
- `pulp-test-au-v2-contract-adapters` builds all three adapter types from
  their real entry macros (one translation unit each, because
  `PULP_REGISTER_PLUGIN` defines a fixed-name registrar) and registers their
  `<Class>Factory` functions with `AudioComponentRegister`. Use it when you need
  a real adapter instance in-process without a bundle.
- The AppKit key mapping lives in `detail/appkit_contract_key.hpp`, shared with
  the standalone contract window. AppKit delivers an astral character (an
  emoji) as a UTF-16 pair: the helper combines a valid pair into one scalar and
  drops a lone surrogate, so a key's `character` is always a scalar value
  (`[auv2]` "carry an astral character whole" case).
- Keys reach the container from AppKit only after its key-equivalent pass has
  already shown them to the editor's own view, so the container's session sets
  `HostHooks::keys_after_native_pass` and answers
  `editor_keys_after_native_pass_extension_id`. An editor that consults a
  global shortcut hook in `offer_key()` must skip it when that id answers, or
  one press fires the hook twice (measured with a Vellum editor:
  `pulp-test-au-v2-vellum-view` `[global-hook]`). Model the press with
  `[window sendEvent:]`, not hand-called `performKeyEquivalent:` +
  `keyDown:`: the container's `[super keyDown:]` re-enters the window's
  key-equivalent pass, so the hand-called pair over-counts.
- A Vellum editor in a plug-in host shares the keyboard with the DAW
 : with no text field focused its view refuses first responder,
  a bare key goes up to the host (Logic's Musical Typing, transport), and only
  a Command chord reaches the root's global hook. `[global-hook]` asserts
  exactly that; a test that makes the editor view first responder and expects a
  bare Space at the hook is testing the old behaviour.
- `pulp-test-au-v2-vellum-view` builds `test_au_v2_contract_view.mm` a second
  time against Pulp's Vellum bridge (`PULP_TEST_AU_VELLUM`, `[vellum]` cases
  only), so the AU v2 container is proven with a real Vellum editor without a
  new test translation unit.
- `au::contract_view_session(ns_view)` (declared in `au_v2_common.hpp`) reaches
  an open contract view's session, and through it the editor's
  `EditorAutomation`, from an in-process host. A harness that opens contract
  views must give each open/close round its own `@autoreleasepool`. AppKit
  autoreleases the view on a resize, and without a draining pool (a bare
  `main`) the view never deallocates, so the editor never closes.
- The returned contract view has an autoresizing mask on both axes, as the
  `create_view()` route's view has: Logic can resize only the container it put
  the view in, and tells nobody. The view does not follow its container while
  its own frame changes (`HoldFrame`). Without that, a container that follows
  the view moves the view again, and the two resize each other without end.
- `resizeWithOldSuperviewSize:` counts the container's changes from the size the
  container last gave the view (`_followedSize`), not from the view's frame,
  which the editor's limits may have moved. AppKit's own rule uses the frame: a
  container that shrank below the editor's minimum and grew back then held a
  view larger than itself.
- An RmlUi or native Metal surface is a child `NSView` of this container with
  an autoresizing mask on both axes, so it follows the container's frame; it
  watches its own window for occlusion and scale. It has no first-frame
  present with the Core Animation transaction that the ViewBridge GPU host
  uses.
- A `create_view()` AU (PULP_AU_GUI) keeps the ViewBridge factory even when its
  processor overrides `editor_factory()`. Only view-free UI-package AUs serve the
  contract view.

### `auval` over SSH cannot see user-installed components

Run from an SSH session, `auval` finds Apple's components (`auval -v aufx dely
appl` passes) but none in `~/Library/Audio/Plug-Ins/Components`: `auval -a`
lists no third-party unit, and a freshly installed one fails with `didn't find
the component`. `check_au_component_preflight.py --diagnose-host` names the
cause: the `AudioComponentRegistrar` is unavailable in the SSH session's
Background launchd domain. That is the session, not the plug-in. Validate user
AUs from a logged-in GUI session. For a remote, headless check, use an
in-process host that registers the bundle with `AudioComponentRegister`, as
`editor_ui_package_au_host.mm` does.

The build also leaves an ad-hoc signature that `codesign --verify` rejects
(`code has no resources but signature indicates they must be present`). An
installed copy needs `codesign --force --deep -s -` before a registrar will
consider it.

## Factory presets

All three adapters override `AUBase::GetPresets` and
`AUBase::NewFactoryPresetSet`, which is all the SDK needs: `AUBase` already
plumbs `kAudioUnitProperty_FactoryPresets` (get) and
`kAudioUnitProperty_PresentPreset` (get + set) on top of those two, and routes a
set with `presetNumber >= 0` into `NewFactoryPresetSet`. Do **not** hand-roll
either property in `GetProperty` / `SetProperty` — the base class gets the
`CFRetain` conventions and the `PropertyChanged` notification right.

Both overrides forward to a `FactoryPresetTable` member
(`core/format/include/pulp/format/au_factory_presets.hpp`), bound in the
constructor. The table owns a `PresetManager` and the `AUPreset` records, and
sorts by name so a preset **index is stable across sessions** — the host stores
that number, not the name.

Things that bite:

- **`PresetManager` cannot find a bundle on its own.** Its `factory_dir_` is
  empty until something calls `set_factory_presets_dir`, so `factory_presets()`
  returned nothing for every plug-in on every platform before that setter
  existed. `FactoryPresetTable::bind` resolves it via
  `factory_presets_dir_for_binary(dladdr(...))` —
  `Foo.component/Contents/MacOS/Foo` → `Foo.component/Contents/Resources/Presets`.
  Outside a bundle (any unit-test binary) it resolves to nothing, which is why
  a preset test must stage a directory through `factory_preset_table()`.
- **The table lists no installed content-pack presets.** `bind` installs no
  content-preset source and sets no content plugin id, so `PresetManager`
  returns factory and user presets only. Do not "fix" that by installing
  `content_registry_preset_source()` here: it puts pulp-content back into
  pulp-format-core and every plugin's link closure, which
  `pulp-format-core-symbol-closure` and the plugin link floors reject.
- **Loading is the point; listing is not.** `NewFactoryPresetSet` must actually
  call `FactoryPresetTable::load` before `SetAFactoryPresetAsCurrent`. Without
  the load the host relabels its menu and the plug-in keeps its old parameters,
  and every "does it list presets?" assertion still passes.
- **Hand `SetAFactoryPresetAsCurrent` OUR record, not the host's copy.** It
  `CFRetain`s whatever `CFStringRef` it is given, and the host may pass a name
  that never came from the table. Look the canonical `AUPreset` up by number.
- **Report `kAudioUnitErr_InvalidProperty` when the plug-in ships no presets.**
  An empty `CFArray` makes a host draw an empty preset menu.
- **The array holds `AUPreset*`, not CF objects** — `CFArrayCreateMutable` with
  null callbacks, values pointing into the table's own storage, which therefore
  must outlive every array the host is holding. The table rebuilds only when a
  caller re-points it, never on a host read.
- **Programs declared in code.** `set_programs(names, on_select)` on the
  adapter (forwarding to `FactoryPresetTable::set_programs`) publishes names
  with no file behind them, numbered `0..n-1`; preset files follow. A declared
  program carries no parameter values: `load(i)` only runs `on_select(i)`. The
  adapter also makes entry 0 the present preset, because with no files AUBase
  leaves `PresentPreset` at `{-1, "Untitled"}` and hosts such as REAPER show
  "No preset". Declaring programs again, or `set_directory`, rebuilds the
  `AUPreset` records, so do both straight after construction, before a host
  holds an array. Declaring again also re-points the present preset (first
  program, or "Untitled" for an empty list), and a select callback runs from a
  copy so it may redeclare. A saved state restores the program name under
  number -1 and never re-runs the callback.
- The preset load writes the `StateStore` outside `ScopedHostParamWrite`, so the
  `wire_host_parameter_bridge` listener fires and the host learns every value
  that moved. That is deliberate — suppressing it would leave the host's
  parameter cache stale.

## Multi-plugin bundles — one binary, many plugins (Silent Way style)

The single-plugin macros (`PULP_AU_PLUGIN` / `PULP_AU_MIDI_PLUGIN` / `PULP_AU_INSTRUMENT`) set one global `registered_factory()` slot, so one binary = one plugin. To host **many** plugins in ONE `.component` (like Expert Sleepers Silent Way — one bundle, N AudioComponents), use the bundle variants in the same headers:

| Macro | Type | Base factory |
|-------|------|--------------|
| `PULP_AU_BUNDLE_PLUGIN` | `aufx` | `AUBaseFactory` |
| `PULP_AU_BUNDLE_MIDI_PLUGIN` | `aumf` | `AUMIDIEffectFactory` |
| `PULP_AU_BUNDLE_INSTRUMENT` | `aumu` | `AUMusicDeviceFactory` |

Each expands to a distinct `ClassName : PulpAUEffect`/`PulpAUInstrument` bound to its OWN factory **lexically** — via the `(AudioComponentInstance, ProcessorFactory)` ctor added to both adapters — plus one `AUSDK_COMPONENT_ENTRY` (legal N-per-binary; each generates a distinct `ClassNameFactory` the Info.plist references). So instantiation never reads the global slot, and a bundle leaves `registered_factory()` null by construction (a stray global read then fails loudly instead of building an arbitrary plugin).

Key rules, each learned the hard way:

- **`factory_fn` is the single source of truth.** The macro force-assigns it onto the registration's `.factory`, so the factory the host constructs and the one `find_plugin`/`registered_plugins` report are provably the same function. **Do NOT set `.factory` in the braced-init** — it is overwritten and ignored. (An earlier design took factory twice; a mismatch silently split-brained the class vs the registry.)
- **The registration braced-init is trailing `__VA_ARGS__`,** because the preprocessor does not protect the `{.id=…, .au_subtype=…}` commas and an extra paren pair would form a GNU statement-expression. Pass `{.id="com.x.foo", .au_type='aumf', .au_subtype='Foo1', .au_manufacturer='Mfr '}` bare.
- **One plugin, several AU types:** register it once per type (a Silent Way module is `aumf`+`aumu`+`augn`), all sharing one `id`+factory, differing only in `au_type`/`au_subtype`. `find_plugin(id)` returns the first match; `registered_plugins()` enumerates all.
- **Registry storage is static-init-safe:** a fixed-capacity (`kMaxPlugins`) POD array, constant-initialized before any registrar runs (verified: `constinit` compiles), no heap/`std::string`/logging on the registration path. Past the cap, `register_plugin` drops silently — keep the cap generously above `plugins × types`.
- The keyed API lives in `core/format/include/pulp/format/registry.hpp`: `register_plugin(const PluginRegistration&)`, `find_plugin(id)`, `registered_plugins()`, plus `reset_registry_for_testing()` (test-only). The legacy `register_plugin(ProcessorFactory)` / `registered_factory()` global path is unchanged (last-write-wins), so single-plugin bundles and the adapter save/restore test idiom are untouched.

Tests: `test/test_plugin_registry.cpp` (portable registry contract) and `test/test_au_bundle_entry.cpp` (two `aumf` plugins in one binary via the macros; asserts the mismatched-`.factory` override).

### Every plugin needs its OWN `PLUGIN_CODE` — the build now enforces it

macOS keys the AudioComponent registry on the **(type, subtype, manufacturer)** triple. Two plugins in one project that share `PLUGIN_CODE` are therefore ONE component to a host: only one can ever load, and which one is undefined. The same pair also names the Cocoa view-factory ObjC class (`PulpAUCocoaViewFactory_<mfr>_<code>`), so a duplicate puts two implementations of one ObjC class into any process that loads both — a shipping product family is exactly that process.

`_pulp_metadata_claim_au_component` (tools/cmake/PulpPluginMetadata.cmake) claims the triple per target at configure time and fails naming the conflicting target. Re-claiming from the SAME target is legal, so `FORMATS AU AUv3` on one plugin is fine — one plugin publishes one identity. Pinned by `test/cmake/test_au_v2_type_selection.cmake`.

## Recent changes

### Scheduled parameter events + RT-safety guard

`ProcessBufferLists()` now `set_param_events(&param_events_)` before
`processor_->process(...)` and wraps ONLY the process call in
`pulp::runtime::ScopedNoAlloc` (the preamble — param snapshot, pointer-vector
resizes — legitimately allocates, so don't widen the guard). This makes the
param-events contract uniform across formats (VST3/CLAP/AUv3 already had it).
Pulp overrides `ScheduleParameter()` and translates AUBase's immediate and
ramped `AudioUnitParameterEvent` records in `ProcessScheduledSlice()`. Each
slice receives a slice-relative `ParameterEventQueue`; StateStore is advanced
to the value effective at the slice boundary so block-rate processors and
editor projections see the same terminal state. Do not call AUBase's default
`ScheduleParameter()` first: it eagerly calls `SetParameter()` and destroys the
pre-event value needed for sample-accurate rendering. Processors should consume
the queue with `ParamCursor` / `for_each_subblock()` and keep any expensive
derived-state compilation in prepared fixed-capacity audio-owner storage.

### ProcessBuffers dispatch

`ProcessBufferLists()` now wraps the current main input/output buffers in a
stack-owned `ProcessBuffers` block and calls the additive
`processor_->process(process_buffers, midi_in, midi_out, ctx)` overload inside
the existing `ScopedNoAlloc` guard. Legacy processors still reach the original
main-in/main-out callback through the default projection, while processors that
override the richer overload can inspect AU v2 bus metadata directly. The AU v2
instrument `Render()` path uses the same additive dispatch; its input views are
built from the descriptor and are active only for the elements pulled that
block (a classic synth projects an inactive, optional main input).

### Latency / tail change notifications

A Processor flags a mid-render latency or tail change via
`flag_latency_changed()` / `flag_tail_changed()` (RT-safe atomic
store-release). Never call AU SDK property-change APIs from
`process()` directly — the adapter owns the host-thread publish path.

AU v2 wiring (post-process): the adapter checks the consume helpers
and calls `PropertyChanged(kAudioUnitProperty_Latency)` /
`PropertyChanged(kAudioUnitProperty_TailTime)`. The AU v2 SDK queues
these for delivery on the main thread, so it's safe to invoke from
the audio callback path. Tests live in
`pulp-test-processor-layout-latency` plus the existing
`pulp-test-au-v2-effect` suite.

All three classes need it: the effect and the MIDI processor did, but the
instrument's `Render` did not consume the flags, so an instrument whose
latency moved (a latency setting, a resampler change) left the host's delay
compensation on the old value with nothing failing. The instrument's case is
covered in `pulp-test-au-plugin-state` ("AU v2 instrument fires
PropertyChanged ...").

### Bypass audio must be latency-compensated (PDC alignment)

The `ProcessBufferLists` bypass short-circuit must NOT `memcpy` the dry input
straight to the output. When the Processor reports a non-zero latency, the host
has delay-aligned the plugin's *wet* path by that latency (PDC), so a raw dry
copy arrives `latency` samples early — comb-filtering on parallel busses.
Route the bypass pass-through through `boundary::render_bypass_passthrough`
(`adapter_boundary.hpp`), sizing the member `bypass_` delay line to
`reported_latency_samples(processor_->latency_samples(), host_quirks_)` in
`Initialize()`. A zero latency collapses to a straight passthrough. The real
adapter is pinned by `pulp-test-au-v2-effect [bypass]` (drives
`ProcessBufferLists` with a latency-reporting, bypass-engaged processor and
asserts the impulse lands at frame `latency`, not frame 0).

### Channel-config negotiation (`kAudioUnitProperty_SupportedNumChannels`)

`PulpAUEffect::SupportedNumChannels()` reports the supported (input, output)
channel-count pairs so hosts and `auval` can negotiate a layout instead of
guessing. The base class returned 0 ("property unsupported"), leaving every
channel query unanswered. The table is derived from the descriptor by the pure
free function `build_channel_info(descriptor, out)` in the adapter header:

- Symmetric effect (declared in width == out width) → matched `in == out` pairs
  up to the declared width: `{1,1}` for mono, `{1,1}` + `{2,2}` for stereo.
- **Asymmetric** effect (in width != out width, e.g. a mono-in / stereo-out
  widener) → the single exact declared pair, e.g. `{1,2}`. Report what the
  descriptor actually declares — do NOT collapse an asymmetric plugin into a
  matched ladder, which would mis-report its capability to the host.
- Instrument / generator with **0 inputs** → `{0,1}` (mono synth) or `{0,1}` +
  `{0,2}` (stereo synth).

Widths are clamped into Pulp's supported `{1, 2}` flex range (consistent with
`validate_channel_layout`). The returned pointer must outlive the call (the host
reads it after return), so it points at a per-instance member array
(`channel_info_`) — never call-local or shared `static` storage. `build_channel_info`
is unit-tested over several descriptors in `test_au_v2_effect.cpp` (`[channels]`).

### MIDI output (`kAudioUnitProperty_MIDIOutputCallback`)

A Processor that declares `produces_midi = true` now delivers the MIDI it writes
to `midi_out` during `process()` back to the host on AU v2, from all three
classes: the effect (`ProcessBufferLists`), the MIDI processor, and the
instrument (`PulpAUInstrument::Render`, which until then filled `midi_out` and
dropped it, so an instrument's device MIDI or editor feedback never reached the
host). The adapter:

1. Advertises the output stream via `kAudioUnitProperty_MIDIOutputCallbackInfo`
   (a one-element `CFArrayRef` named after the plugin) and accepts the host's
   callback via `SetProperty(kAudioUnitProperty_MIDIOutputCallback)`. Both
   properties are gated on `plugin_produces_midi()` so plain audio effects never
   advertise a MIDI output. The AudioUnitSDK itself implements **neither**
   property, so the adapter handles them directly in `GetPropertyInfo` /
   `GetProperty` / `SetProperty`.
2. In `ProcessBufferLists`, packs `midi_out` into a `MIDIPacketList` via the
   header-inlined `MidiOutputPacketBuilder` and calls the host callback with
   `CurrentRenderTime()` as the base timestamp.

**Callback-pair publishing (data-race fix).** The `(callback, userData)` pair is
written on the main thread (SetProperty) and read on the render thread. A plain
two-pointer struct is a data race that can pair a fresh callback with a stale
`userData`. The adapter publishes through a **double-buffered atomic snapshot**:
SetProperty writes the inactive of two slots then release-stores an
`std::atomic<const Pair*>` to it (flipping the write cursor); the render thread
does a single acquire-load. "AU serializes property writes vs render" is NOT
relied on. The torn-pair invariant is hammered by a two-thread test
(`[midi-out][realtime]`).

**Packet ordering + clamping.** CoreMIDI packet lists must be time-ordered, but
short events and SysEx live in separate `MidiBuffer` sidecars. `build()` merges
both into one ascending-`sample_offset` order (stable insertion sort over a
fixed-capacity index — no allocation) before appending, so a SysEx@0 is
delivered before a note@64. `build(midi_out, frame_count)` clamps every offset to
`[0, frame_count - 1]` via the shared `detail::au_output_offset()` helper
(mirrors the AU v3 input-side defensive clamp).

**Cross-format offset parity — one shared contract.** The invariant "an event
emitted at in-block offset N is delivered at offset N" must hold identically for
AU v2, VST3, and CLAP. The per-format mapping lives in ONE header,
`core/format/include/pulp/format/detail/midi_out_offset.hpp`
(`au_output_offset` / `vst3_output_offset` / `clap_output_offset`), and all three
adapters route through it — do NOT re-open-code the clamp in an adapter. Only the
out-of-range handling differs by host type (CLAP `time` is unsigned → clamp neg
to 0; AU `timeStamp` is in-block → clamp past-block to `frame-1`; VST3
`sampleOffset` is signed → pass through). Pinned by
`test/test_midi_out_offset_parity.cpp` (`[midi-out][parity]`), which exercises
the REAL AU builder plus the shared VST3/CLAP helpers.

**RT-safety + capacity.** The builder owns a fixed byte buffer sized to the
per-block event budget (`kMaxOutputEvents == kMaxEventsPerBlock`, 32 B/event)
and writes the packets itself, without allocating. It does not use
`MIDIPacketListAdd`, which joins same-time messages without a length limit. A
message that no longer fits is dropped whole and counted in `dropped`.

**No packet over 256 bytes.** CoreMIDI allows longer packets, but the declared
`MIDIPacket` holds 256 bytes, and a consumer that copies the struct reads past
its copy. The builder continues a longer SysEx in the packets directly after its
first and parts joined short messages only between messages. Inbound SysEx is
taken whole up to `kMaxSysexInputBytes` or refused, never cut
short; `refused_sysex_count()` on each adapter counts the refused ones.

**Threading.** The callback invocation sits **outside** the `ScopedNoAlloc`
scope (it is host code), matching the AU v3 `MIDIOutputEventBlock` pattern in
`au_adapter.mm`. CoreMIDI is linked into `pulp-format` (PUBLIC) for the
packet-list builders. The instrument adapter (`PulpAUInstrument`) does not yet
deliver its local `midi_out` — only the effect path is wired, and it does NOT
half-advertise the property.

### Offline render (`kAudioUnitProperty_OfflineRender`)

A host bouncing faster than realtime (Logic's bounce, REAPER's render) writes
`kAudioUnitProperty_OfflineRender` (global scope, `UInt32`, read/write) before
the render and clears it after. **`AUBase` does not implement this property**:
without an override the write fails with `kAudioUnitErr_InvalidProperty` and
every block reports realtime, so a worker-backed processor adopts late results
in a bounce and the export diverges from playback. All three adapters route it
through `OfflineRenderProperty` (`au_v2_common.hpp`, an atomic written on the
host's property thread and acquire-read in render) and pass the value to
`make_render_process_context(sr, n, offline)`, which sets
`ProcessMode::Offline` + `RenderSpeedHint::FasterThanRealtime`. The instrument
had no `SetProperty` override before; it needs one for this. Tests:
`test_au_plugin_state.mm` (`[auv2][offline]`, effect and instrument) and
`test_au_v2_midi_processor.cpp` (`[midi-processor][offline]`).

The flag is **scoped to one render session**: each adapter's `Initialize()`
calls `OfflineRenderProperty::begin_session()`, which keeps a host write made
since the previous `Initialize()` and otherwise returns the flag to realtime.
Not every host writes it back after a bounce, and a processor that waits for
worker results on offline blocks (Spectr waits for its design workers) would
then stall every later realtime block. A write survives exactly one
re-initialization because hosts both set it before the first `Initialize()`
and set it and then re-initialize for the bounce. `Reset()` does not clear it:
hosts reset at transport start, which can follow the write that set up the
bounce. A plug-in no longer needs its own `PulpAUEffect` subclass for this.

### Multi-bus output — instruments carry it, effects can't (SDK wall)

The genuine AU v2 multi-bus vehicle is the **instrument** (`aumu` /
`MusicDeviceBase`), NOT the effect.

- **Instrument (`PulpAUInstrument`)** advertises one AU **output element** per
  declared `descriptor().output_buses` entry. The element count must be known
  *before* the `MusicDeviceBase(ci, 0, N, 0)` base constructor runs (it stores
  the count and `CreateElements()` materialises exactly that many), so the ctor
  probes the registered factory once (`registry_output_element_count()`) — a
  throwaway processor purely to read the descriptor. `instrument_output_element_count(desc)`
  and `build_output_bus_infos(desc, …)` are pure/header-inline and unit-tested in
  `test_au_v2_busses.cpp` (`[bus]`).
- **The multi-output render idiom.** An AU host pulls each output element with its
  own `DoRenderBus`/`PrepareBuffer`, but a single `Render()` is expected to fill
  ALL output elements — `AUBase::RenderBus` gates the re-render for the remaining
  buses pulled at the same timestamp on `NeedsToRender`. So `PulpAUInstrument::Render`
  loops every element, calls `GetOutput(e)->PrepareBuffer(frames)`, **pre-zeroes**
  each bus (a processor that only implements the simple `process()` writes just
  the main bus — aux buses must read silence, not garbage), and hands all buses to
  `process(ProcessBuffers&)`. Bus 0 = Main, 1..N-1 = Aux. `PrepareBuffer` is
  idempotent and does not clobber contents, so the copy on each later bus pull
  reads what `Render` wrote. Verified by `auval -v aumu` on `examples/pulp-multi-out`.
- **Effect side chain = a second input ELEMENT, pulled by hand.** `AUEffectBase`
  is `AUBase(ci, 1, 1)` and its `Render` pulls only input element 0, so the
  side chain cannot ride the stock path. `PulpAUEffect` adds it itself:
  - `CreateExtendedElements()` (runs inside `CreateElements`, after the input
    scope exists — the ctor is too early, `SetNumberOfElements` there has no
    scope creator yet) grows the input scope to 2 when
    `effect_has_sidechain_element(desc)` (second input bus with >0 channels),
    names element 1 "Side Chain", and seeds its format from element 0 at the
    declared width. Hosts key the side-chain UI purely on the input
    `ElementCount`; Logic's Side Chain pop-up appears only with a 2nd element.
  - `Render()` pulls element 1 with `Input(1).PullInput` into the element's own
    preallocated buffer (sized by `ReallocateBuffers` in `DoInitialize`, so no
    audio-thread allocation), using a PRIVATE flags word so the side chain's
    `OutputIsSilence` never marks the main render silent, then calls the base
    `Render`. The pulled list lives only for that call (`sidechain_pulled_`).
  - `PulpAUInstrument` does the same for an instrument that declares input
    buses: `MusicDeviceBase` is constructed with
    `instrument_input_element_count(desc)` (0 / 1 / 2, since the count must be
    known before the base runs), the constructor sets each input element's
    width and names element 1, and `Render()` pulls element 0 and element 1
    itself (`MusicDeviceBase` pulls nothing) with private flag words. Declare
    an instrument's inputs `optional`: `build_channel_info` then lists `{0,N}`
    rows ahead of the pairs so `auval` validates with nothing connected, and an
    inactive element at another sample rate is re-seeded to the output rate in
    `Initialize` instead of refused (an element fed by a connection or render
    callback at another rate is still refused). A side chain needs a main
    input bus in front of it: elements are positional, so a 0-channel first
    bus means no input elements at all.
  - `ProcessBufferLists` resolves the pointers with
    `resolve_sidechain_channels`, offset by `slice_frame_offset_`:
    `AUEffectBase::ProcessScheduledSlice` advances ONLY the main buffer lists
    between scheduled-parameter slices, so a side chain read without the offset
    is misaligned by the slice start on every automated block.
  - Unconnected (`!HasInput(1)`), failed pull, or malformed list => the Sidechain
    bus is delivered inactive and `sidechain_input()` returns nullptr, the
    VST3/CLAP/AU v3 contract. Do not zero-fill a fake side chain.
  - `SetName` on an AU element RETAINS (`Owned::operator=(T)`), so release a
    created CFString after storing it.
  - Rates: `ChangeStreamFormat` copies a main-bus rate change onto an
    unconnected side-chain element; an explicitly mismatched side-chain rate
    fails `Initialize()` with `kAudioUnitErr_FormatNotSupported`.
  - auval feeds no side chain, so it only proves the 2-element unit still
    validates. Delivery is proven by `pulp-test-au-v2-sidechain`, which drives
    `AUBase::DoRender` with host render callbacks on BOTH input elements — the
    test harness pattern is `PulpAUEffect(nullptr)` + `CreateElements()` +
    `DispatchSetProperty(kAudioUnitProperty_SetRenderCallback, Input, e, …)`.
  Effects still have a single output element (no aux outputs).
- **RT-safety.** Cache the descriptor once (`descriptor_` member) in the ctor —
  `descriptor()` returns by value (allocating std::string members), so copying it
  per block on the audio thread is a bug. Bus `string_view`s point into the cached
  descriptor. Per-bus channel-pointer vectors are pre-reserved in `Initialize()`.

`kAudioUnitProperty_SupportedNumChannels` / `build_channel_info` stays MAIN-bus
only — that AU property describes (main-in, main-out) channel pairs; sidechain and
aux are separate elements, not `AUChannelInfo` rows. Do not try to fold multi-bus
into it.

## Current Gaps

### Explicit parameter kinds and declared layouts

`PluginDescriptor::supported_bus_layouts` is authoritative when non-empty:
`build_channel_info` emits the unique declared main-input/main-output pairs in
descriptor order instead of synthesizing the legacy mono/stereo ladder. Keep
sidechain/aux widths out of `AUChannelInfo`; those remain separate elements.

AUv2 display conversion routes through the shared canonical parameter-text
helpers. Explicit `Integer`, `Toggle`, and `Enum` kinds drive indexed/boolean
metadata; `value_labels` drive display and reverse parsing. Never add an
adapter-local numeric fallback for toggle/enum text or invoke author callbacks
directly—the shared helpers contain exceptions.

- **AU v3 parity** for MIDI on effects is not re-audited in this pass. If you touch `core/format/src/au_adapter.mm`, confirm the AUv3 `componentType` logic in `_pulp_add_auv3` still matches the fix in `_pulp_add_au`.

- **AU v2 instrument MIDI output** is still unwired: `PulpAUInstrument::Render` builds a local `midi_out` that is discarded. The `MidiOutputCallbackPublisher` + `MidiOutputPacketBuilder` in `au_v2_common.hpp` are base-class-free, so wiring it is now the same three calls the effect and MIDI-processor adapters make.

- **`aumi` MIDI 2.0 / UMP input is not wired.** `AUMIDILookup` does carry `kMusicDeviceMIDIEventListSelect`, and `AUMIDIBase::MIDIEventList` returns `kAudio_UnimplementedError` by default, so a UMP-capable host falls back to `MusicDeviceMIDIEvent` and MIDI 1.0 still flows. Implementing it means walking the `MIDIEventList` with `pulp::midi::walk_ump_packet` + `UmpSysex7Reassembler`, the way `au_adapter.mm` does for AU v3.

## Gotchas

- **Every AU claims `sandboxSafe` unless it declares otherwise.** A plug-in
  that needs network or unrestricted files states `PERMISSIONS` on
  `pulp_add_plugin()`, which writes `resourceUsage` in place of `sandboxSafe`
  (Apple's header says not to state both). This mapping is provisional until
  measured in a host. AU v2 has no key for a microphone or a listening socket.
  See [Permissions](../../../docs/reference/cmake.md#permissions).

### The host's timeline sample position is a double — round it, never truncate

`CallHostTransportState` reports `outCurrentSampleInTimeLine` as a `Float64`, and some hosts send a value a hair below the true sample: REAPER reports `13823.9999` for sample `13824`. A `static_cast<int64_t>` truncates it, so `position_samples` steps back one sample and then jumps two on the next block. Convert through `pulp::format::detail::host_sample_position()` (`detail/host_sample_position.hpp`). It returns the nearest sample (`std::round`, independent of the rounding mode), or `nullopt` for a non-finite or out-of-range value; leave `TransportField::SamplePosition` unset in that case.

### Timing facts are per Processor call, not per render

`ProcessContext::timing` (neutral steady counter, transport, discontinuity; see
`docs/graph-program-status/D4-adapter-timing.md`) is published through
`BlockTimingPublisher` in `au_v2_common.hpp`, shared by all three adapters.
Three traps it exists to avoid:

- **`AUEffectBase::Render` calls `ProcessBufferLists` once per scheduled-parameter
  slice.** Each call must publish `mSampleTime + slice_frame_offset_`, and a
  playing transport must move by the same offset
  (`apply_host_callbacks_to_process_context(..., slice_offset)`). Publishing
  the render's time stamp on every slice makes the second slice overlap the
  first, so the host timeline opens a new epoch mid-render (and the legacy
  `transport_jump` fires on every automated block).
  The beat advance multiplies the offset by the host tempo, so a non-finite
  host beat or tempo must stay unknown (`std::isfinite`, not `> 0.0`, which
  admits +inf): an infinite beat reaches `derive_bar_from_beats`, whose
  float-to-int bar conversion is undefined for it.
- **`ProcessBufferLists` has no time stamp.** `PulpAUEffect::Render` stashes
  `inTimeStamp` for the duration of the render. Do not read
  `CurrentRenderTime()` instead: it is only set by `AUBase::DoRender`, and the
  in-process tests (and any direct `Render()` caller) never go through it.
- **Every exit before `process()` is a skip.** `ScopedSkipMark` marks the call
  skipped on scope exit unless `observed()` ran after `process()`, so a new
  early return cannot forget it; `PulpAUEffect::Render` also marks a render that
  reached no Processor call (the stock bypass, a missing main input). Requests
  `AUBase::DoRender` refuses before `Render()` (oversized, uninitialized) never
  reach the adapter and cannot be marked. Discontinuity after
  `Initialize()`/`Reset()` is a generation compare, so a skipped block never
  consumes a pending reset.

Tests: `test/test_au_v2_process_timing.cpp` (effect via `DoRender` with a host
input callback, so the real slicing runs).

### An AU v2 editor learns it is hidden only through its view

There is no view controller, and the Cocoa factory returns the GPU host's own
`PulpGpuPluginView`. Its `-viewDidHide`, which AppKit also sends when a hidden
ancestor hides it, fires `onHide`, and the host wires that to
`PluginViewHost::release_gpu_caches()`. Removing the view from its window is a
close, not a hide: the factory's owner destroys the host then.

### DAW component cache — clear it after a `type` change

Logic, MainStage, GarageBand, Studio One, Live, and every other AU host maintain a **host-side cache** of AU descriptors, keyed on subtype + manufacturer. When you change a plug-in from `aufx` to `aumf` (or vice versa) *without* also changing the subtype, hosts will keep the cached-old-type descriptor and behave as if the fix never shipped — you'll install a fresh `.component` and the host will still treat it as `aufx`. Symptoms: rebuilt plug-in appears in the correct MIDI-effect slot of the host UI only after a restart, or never appears at all.

Before interpreting a missing row as a bundle failure, run the shared Pulp
preflight. It checks metadata, binary architecture, Rosetta, registrar state,
and the `auval -a` inventory, with stable reason codes and remediation:

```bash
python3 tools/scripts/check_au_component_preflight.py path/to/Plugin.component \
  --expect-type aumu --expect-subtype MySy --expect-manufacturer Plup \
  --check-auval-list --diagnose-host --run-auval --auval-repeat 2 --format json
```

`SYSTEM_REGISTRAR_APPLE_ONLY` means that the invoking launchd domain exposes no
third-party AUs; it does not prove malformed metadata. Background/SSH and Aqua
GUI domains can differ. Record `registrar domain` and require two stable passes
in the same GUI domain as the DAW. `HOST_ROSETTA_MISSING` and
`REGISTRAR_ROSETTA_FAILURE` identify the Apple Silicon Rosetta remediation.

Mitigation when you test a type change locally:

```bash
# Kill the AU registration cache so the next host launch re-inspects the bundle.
killall -9 AudioComponentRegistrar 2>/dev/null || true

# Logic / MainStage / GarageBand — clear the AU cache next to the host DBs.
rm -rf ~/Library/Caches/AudioUnitCache
rm -rf ~/Library/Caches/com.apple.audiounits.cache

# auval rescan catches the new type without needing a host restart.
auval -a | grep <subtype>
auval -v <type> <subtype> <manufacturer>
```

Document this step in any issue or PR that flips a shipped plug-in's component type.

**Beware the transient false PASS.** Right after `killall AudioComponentRegistrar`
the daemon is re-inspecting every component, and `auval` run during that window
returns *flickering* results — it can report `PASS` once, then `FAIL` (or the
"didn't find the component" error) on the next run, against the same bundle. A
type flip burned real time here: a mid-rescan `PASS` looked like the fix worked,
but the stable result was `FAIL`. Always **let the rescan settle (`sleep 4-5`)
and run `auval` at least twice**, and only trust a result that is stable across
runs. A single green run immediately after a cache kill is not a pass.

### `auval` tests on persistent runners — kill the cache before every run

Self-hosted CI runners (and local dev iteration where the same plug-in is
rebuilt repeatedly) hit the same `AudioComponentRegistrar` cache that
hosts use. Even with the `.auvaltest.component` rename trick (copy to a
suffixed path to avoid the canonical `.component` collision), the cache is
keyed by **bundle ID**, so a stale entry from the previously-installed
canonical bundle survives. `auval` then reports:

```
ERROR: Cannot get Component's Name strings
ERROR: Error from retrieving Component Version: -50
* * FAIL
FATAL ERROR: didn't find the component
```

even though the freshly-copied bundle is well-formed (`nm` shows the AU
factory symbol, `plutil -p Info.plist` is valid, `codesign -dv` succeeds).
On a fresh machine the test passes; on a persistent runner it
intermittently fails.

The fix is one line in the `auval` ctest command — kill the registrar
between install and validation:

```cmake
add_test(NAME auval-MyPlugin
    COMMAND bash -c "d=\"$HOME/Library/Audio/Plug-Ins/Components/MyPlugin.auvaltest.component\"; \\
                     rm -rf \"$d\"; \\
                     cp -R \"${CMAKE_BINARY_DIR}/AU/MyPlugin.component\" \"$d\" && { \\
                         killall -KILL AudioComponentRegistrar 2>/dev/null || true; \\
                         sleep 1; \\
                         auval -v aufx MyFx Pulp 2>&1 | tee /dev/stderr | grep -q 'PASS'; \\
                     }; \\
                     rc=\$?; rm -rf \"$d\"; exit \$rc")
```

`|| true` prevents `set -e` exit when no registrar is running; `sleep 1`
gives macOS time to relaunch the daemon before `auval` queries it. The
PulpEffect/PulpGain/PulpTone/PulpPluck examples all use this pattern.
ChainerSynth doesn't need it because its `aumu Chnr` codes are first-time
unique on the runner, but any new `aufx`/`aumu`/`aumf` plug-in sharing a
manufacturer+subtype pattern with an existing test should add the cache
kill.

Surface symptom matches the host-cache one above; the difference is
*you can't rely on `.auvaltest.component` alone* to defeat it.

### `AUEffectBase` vs `AUMIDIEffectBase`

If you see `HandleMIDIEvent` that never fires: check the base class. `AUEffectBase` alone has no `AUMIDIBase` mixin — the SDK only wires `MIDIEvent` dispatch when the class multiply inherits `AUMIDIBase` (directly or via `AUMIDIEffectBase` / `MusicDeviceBase`). When you add a new AU v2 adapter, inheriting from `AUMIDIEffectBase` is cheap even for audio-only effects — the class does nothing extra until the host actually delivers MIDI, and it future-proofs the adapter against a later `accepts_midi` flip.

### `GetProperty` / `GetPropertyInfo` chain

With `AUMIDIEffectBase`, fall-through calls should go to `AUMIDIEffectBase::GetProperty(...)`, not `AUEffectBase::GetProperty(...)`. `AUMIDIEffectBase::GetProperty` tries `AUEffectBase::GetProperty` first and then falls back to `AUMIDIBase::DelegateGetProperty`. Calling `AUEffectBase` directly skips the MIDI-mapping property delegation — hosts that query `kAudioUnitProperty_AllParameterMIDIMappings` would silently return no mapping.

### CXX_STANDARD on tests that include AU adapter headers

`core/format/include/pulp/format/au_v2_adapter.hpp` pulls `AudioUnitSDK/AUMIDIEffectBase.h`, which on AudioUnitSDK 1.4 uses `std::expected` (C++23). Apple clang only exposes `std::expected` when the *consuming TU* compiles at `-std=c++23`. Any test executable that includes the adapter header must set `CXX_STANDARD 23` explicitly — linking `pulp::format` is not enough because CMake treats `CMAKE_CXX_STANDARD=20` at the root as authoritative per target. See `core/format/CMakeLists.txt` for the equivalent pin.

### Unsaved state: notify ClassInfo *and* PresentPreset

Apple documents no dirty notification. On `Processor::flag_state_dirty()` all
three adapters call `PropertyChanged` for `kAudioUnitProperty_ClassInfo` and
`kAudioUnitProperty_PresentPreset`:
[testing by the clap-wrapper project](https://github.com/free-audio/clap-wrapper/pull/578)
found Logic Pro ignores ClassInfo alone. Notify only with no parameter gesture
open, because
[PresentPreset during a gesture stops Logic writing its automation](https://github.com/free-audio/clap-wrapper/pull/612).
`StateDirtyWatch::take()` stops waiting after ten seconds, because a gesture can
stay open for good: an editor closed or hidden mid-drag never sees its mouse-up.
`RestoreState` leaves the flag alone, in the base and in a subclass that
restores its own key. `PreDestructor()` stops the check: AUSDK calls it before
`Cleanup()` on disposal, on whichever thread the host closes the unit, and a
member destructor would be too late. The save prompt itself has not been
verified in a real DAW. REAPER 7.86 subscribes to neither property (it listens
to 3, 12, 20 and 25) and marks a project only for parameter signals: a value
event, a gesture or `AUParameterListenerNotify`, even with nothing changed. Do
not add one: each of those, `kAUParameterListener_AnyParameter` included, wrote
into an existing envelope in touch and latch modes, stopped and playing.

### `pending_midi_` mutex is a slow-path correctness tool, not a fast path

The `std::mutex` guarding `pending_midi_` is contended only on the MIDI-delivery thread (where the host calls `HandleMIDIEvent`) and the audio thread (once per block, to drain). It is NOT the right primitive for per-event audio-thread publication. Do not extend this pattern to any new path that runs multiple times per block — switch to `choc::fifo::SingleReaderSingleWriterFIFO` if you need lock-free MIDI delivery inside a single block.

### `AUMIDIBase` splits the status byte for EVERY message

`AUMIDIBase::MIDIEvent` (AudioUnitSDK 1.4 `AUMIDIBase.h`) unconditionally splits the wire-format status byte before dispatching:

```
strippedStatus = inStatus & 0xF0   // -> HandleMIDIEvent's inStatus
channel        = inStatus & 0x0F   // -> HandleMIDIEvent's inChannel
```

The split happens for system messages (0xF0-0xFF) the same way as for channel-voice (0x80-0xEF). For 0xF8 (timing clock) the SDK calls `HandleMIDIEvent(inStatus=0xF0, inChannel=0x08, ...)`. The decoder MUST reassemble `(inStatus & 0xF0) | (inChannel & 0x0F)` regardless of the top nibble — special-casing system messages and returning `inStatus` unchanged turns every clock / start / stop / song-position into 0xF0 (sysex start). The unit test in `test/test_au_v2_effect.cpp` now feeds the post-split shape (status=0xF0, channel=0x08) so the regression cannot reappear without flipping a test red.

### `AUSDK_RTSAFE` position with `override` — Xcode 16.4 incompat

`AUSDK_RTSAFE` expands to `[[clang::nonblocking]]`. AudioUnitSDK's own base-class declarations use `... AUSDK_RTSAFE;` (no `override`), but placing the attribute between a function declarator and the `override` virt-specifier in a derived class compiles under older Xcode and fails on Xcode 16.4 / Clang 17+ with:

```
error: expected ';' at end of declaration list
```

The attribute is a static-analysis hint only — dropping it from derived-class `override` declarations has no runtime effect. `PulpAUInstrument::HandleNoteOn/Off` (the reference pattern for AU v2) doesn't carry `AUSDK_RTSAFE` either. When writing a new AU v2 override that matches an `AUSDK_RTSAFE` base declaration, omit the attribute. This incompatibility surfaces on CI's Coverage-macOS leg.

### Editor `dealloc` ordering — never call `bridge->close()` explicitly

`PulpAUEditorOwnership` (in `core/format/src/au_v2_cocoa_view.mm`) declares its members as `unique_ptr<ViewBridge> bridge` then `unique_ptr<PluginViewHost> host`. C++ destroys members in REVERSE declaration order, so when `delete _ownership` runs in `-[PulpAUEditorOwner releaseEditor]` (from the view's will-dealloc hook, or the owner's `-dealloc` as fallback):

1. `~PluginViewHost` runs first. The host calls `root_.set_plugin_view_host(nullptr)` to clear the View → host back-pointer. The View it references is still alive (still owned by `bridge->view_`), so the call is safe.
2. `~ViewBridge` runs second. Its destructor calls `close()` → `Processor::on_view_closed(*view_raw_)` fires → `view_.reset()` destroys the View. The back-pointer was already cleared in step 1, so the View's own teardown can't reach a dead host.

Calling `_ownership->bridge->close()` HERE explicitly (BEFORE `delete _ownership`) reverses that order: the View dies first, then `~PluginViewHost` dereferences a dangling `root_` reference and crashes the AU v2 editor close path. The fix is to remove the explicit close, NOT to add it. Same rule applies to any future Cocoa-View ownership wrapper that mixes a `ViewBridge` and a `PluginViewHost` in the same C++ scope.

### The host app's reference decides the editor's lifetime

The factory returns the `PluginViewHost`'s own NSView. The host keeps the view
it created, and the view keeps the editor owner (an associated object), so the
factory must hand the host's reference to the caller: `uiViewForAudioUnit:`
returns the view autoreleased, and the plug-in views' `pulpWillDeallocHandler`
runs `-[PulpAUEditorOwner releaseEditor]` at the START of the view's `-dealloc`.
Kept as one cycle (view -> owner -> host -> view), a closed editor was never
deallocated: `Processor::on_view_closed` never fired and every open leaked its
host, about 108 MB per GPU editor open/close in a neutral AU host.

- Tear down in the will-dealloc hook, never from the owner's own `-dealloc`
  alone: associated objects are released after the view's `-dealloc` has run,
  and `~PluginViewHost` still messages the view.
- Do not tear down on `removeFromSuperview` / `viewDidMoveToWindow:nil`: Logic
  and other hosts re-parent or keep the returned view after closing the window,
  and only the last release means "closed".
- Gate: `test_au_v2_cocoa_ui.mm` "AU v2 editor views close and deallocate when
  the host drops them" builds real editors through the factory against an
  in-process fake AU, and checks the view deallocates, `on_view_closed` fires,
  and the close lands before NSView's own `-dealloc` starts.
- A host may dispose the unit and free the view later (Logic does). The
  ownership then finds `processor_alive` retired: it skips the resize-handler
  reset, and the bridge first calls `EditorOwnerObserver::on_owner_released()`
  (`pulp/format/editor_owner.hpp`) once on every view in the tree that
  implements it, and then closes with every Processor and StateStore call
  skipped. Do not reintroduce the old workaround of `bridge.release()`
  (leaking the bridge and the whole view tree for the process lifetime to
  avoid touching the freed store). A view that reads its Processor or store
  directly must implement `EditorOwnerObserver` and stop in
  `on_owner_released()`; the editor idle pump delivers
  it on its first tick after the unit retires, and `close()` at the latest.
- A test that pumps the run loop from `main()` without draining its own
  autorelease pool keeps every closed editor alive: AppKit autoreleases the
  view into the outermost pool (text input context, display cycle). Wrap each
  pump in `@autoreleasepool` before concluding a view never deallocates.
- Gate: `test_au_v2_cocoa_ui.mm` "AU v2 editor freed after its audio unit ..."
  and "... freed before its audio unit ..." build real editors against an
  in-process fake AU whose Processor and StateStore are poisoned after the
  dispose, and check the view deallocates, the tree is destroyed, and each
  observer view hears `on_owner_released()` exactly once (never when freed first).

### Scripted AU v2 editors after owner disposal

The owner-retirement path above assumes every bridge-owned object is safe to
destroy without the Processor. A scripted AU v2 editor is a deliberate narrow
exception: its `ScriptedUiSession` destructor flushes deferred gesture releases
through the Processor's `StateStore`. In `PulpAUEditorOwnership::teardown`, if
`AliveToken::try_acquire(processor_alive)` fails, log
`AU v2 editor: view outlived its audio unit` and release the bridge instead of
calling `notify_owner_released()` or destroying it. This retention applies only
when the bridge owns that scripted session; custom and AutoUi trees have no such
destructor and must notify their observers before normal bridge close. The
native `PluginViewHost` still tears down; keeping a scripted bridge and view
tree process-live prevents a freed-store access. The
`ui-script-plugin-editor-au` fixture with `MallocScribble=1` covered this
owner-disposed ordering until the fixture moved to `UI_ENGINE vellum`: it now
opens the AU v2 contract view, which never logs that line, so the legacy
scripted retention path has no host-level test. `test_au_v2_cocoa_ui.mm`
covers custom-tree close.

### Plugin-initiated resize is a Logic-only editor transaction

AU v2 exposes no host `request_resize` callback. For Logic, the validated
plugin-initiated path resizes only the returned Cocoa editor on the main thread,
behind the `logic_au_v2_container_resize` host quirk. Logic observes that view
and propagates the exact size to its immediate container and outer plug-in
window. Do not resize the container first: Pulp's editor and container carry
flexible width/height autoresizing, so the same delta is then applied twice and
the geometry oscillates between extremes. Do not mutate Logic's enclosing
`NSWindow` either; the host owns its chrome and mouse capture. Do not enable
this behavior for GarageBand or an unverified AU host merely because it also
embeds the returned NSView.

The Cocoa view builds its `ViewBridge` from
`ViewBridge::Options::hosted_editor()` — never a hand-assembled `Options`; a
structural test enforces that every hosted adapter uses the factory. See the
`view-bridge` skill.

The transaction publishes the proposed `ViewBridge` preferred size before the
native resize because Logic may synchronously query the Audio Unit during the
frame change. It commits the design viewport only when both the returned editor
view and its immediate container accept the exact requested dimensions; a
clamp or refusal restores the prior native and bridge sizes. Install the
owner-scoped handler before `notify_attached()` so an editor-open callback can
request its restored mode size, and remove it before host/bridge teardown.
`PulpAUEditorOwnership` uses the processor's alive token for that cleanup
because the adapter can outlive the Cocoa view.

The resize grip must not derive deltas from absolute view coordinates. A pinned
design viewport changes that mapping while the resize is in flight, so the same
physical cursor maps to a different point after every accepted frame. The macOS
plug-in host normalizes `NSEvent.deltaX/deltaY` into Pulp's positive-down
`MouseEvent::movement_x/movement_y`; generic `ResizableCorner` accumulates those
native deltas and suppresses the duplicate point-only legacy callback. Product
code supplies only its size/aspect policy through `on_resize`.

### A host can force the view below the editor's smallest size

The AU v2 contract view sets `HostHooks::host_sizes_parent_view`, not
`host_states_every_size`: an AU host only resizes the view, so it must keep
autoresizing. The hook only keeps the top edge in place while the editor is
larger than the host's view. AppKit would otherwise anchor it bottom left and
cut off the header.

### Tracing contract-editor geometry in a real host

The contract container (`au_v2_contract_view.mm`) logs every geometry step
with `PULP_AU_RESIZE_TRACE`: the frame it returns, each frame the host sets
(`host-frame#N`, with the snap decision), every editor or snap-correction
request and its result, and the move into the host's window. It is off unless
`PULP_AUV2_RESIZE_TRACE=1` is in the plug-in's environment or the touch file
`~/Library/Logs/Pulp/au-resize-trace.enabled` exists. Logic hosts AU v2 out
of process, where a shell variable never arrives, so use the touch file there;
lines append to `~/Library/Logs/Pulp/au-resize-trace.log` (rolled at 1 MiB to
`.log.1`). The home is resolved with `getpwuid`, not `HOME`, because a
sandboxed hosting service points `HOME` at its container; a sandbox that also
denies the write leaves only the stderr copy, which Console shows.

### Out-of-process Logic starves the CPU editor's paint — drive it from the pump

Logic hosts AU v2 **out-of-process** (`AUHostingServiceXPC`). A CPU
(CoreGraphics) editor — `MacPluginViewHost` in
`core/view/platform/mac/plugin_view_host_mac.mm`, chosen whenever the GPU host
isn't backed — used to render by marking the NSView dirty (`repaint()` →
`[view_ setNeedsDisplay:YES]`) and **relying on AppKit's own display cycle to
call `drawRect:`**. In a foreign OOP host that display cycle does not reliably
run for the remote-hosted view, so after the first paint every later
`request_repaint()` marks the view dirty but it is **never drawn**: progress
freezes mid-generation, knob drags don't move visually, and the tree only shows
its real state on close + reopen (a fresh view gets one initial paint). REAPER
(VST3, in-process) never hit this because AppKit services `setNeedsDisplay:`
normally there.

Fix: the CPU host now calls `[view_ displayIfNeeded]` from its CVDisplayLink pump
tick whenever the frame should render — the CPU analogue of the GPU host
presenting from `render_frame()`. **Never** re-mark `setNeedsDisplay:` for a
dirty-only frame (it feeds `needs_repaint` through `-setNeedsDisplay:` forever);
`displayIfNeeded` flushes the *pending* region without re-arming.

Related: an activity-probe repaint (the Forge generation chrome rides the
`FrameClock` activity channel, whose `poll()` calls `request_repaint()`) lands
**inside** `begin_host_frame` — after the pump sampled its `needs_repaint`
snapshot — so both plugin hosts now re-read the dirty flag *after*
`begin_host_frame` and fold it into the render decision, or the frame it dirtied
waits a whole vsync. Contract test: `test/test_host_frame_pump.cpp` "a repaint
requested from an activity probe lands after the tick's dirty snapshot". The OOP
present itself is not headless-testable — verify in Logic (see the retest recipe
when touching this path).

### Editor GPU host is auto-selected — don't hardcode `use_gpu`

`au_v2_cocoa_view.mm` no longer sets `Options::use_gpu` by hand; it calls
`pulp::format::decide_gpu_host(*bridge)` so a Skia/Dawn/scripted editor gets the
GPU `PluginViewHost` automatically (hardcoding `use_gpu=false` was the bug that
made it fall back to AutoUi/CPU). It also wires `host->set_resize_callback(...)`
because AU v2 has **no host size callback** — the DAW resizes the returned
NSView directly, so native frame changes are forwarded to `bridge->resize()`
through that seam. Full contract: the `view-bridge` skill's "GPU view host
auto-selection" section.

Build the host's `PluginViewHost::Options` with
`editor_host_options(bridge, gpu, size)` (`gpu_host_select.hpp`), never field
by field: it carries the plug-in's declared background
(`ViewBridge::editor_background_rgb()`), which the host paints on its backing
layer and under the tree whenever there is no document frame. A
hand-built Options silently drops it and this format opens on the framework
navy while the others open on the plug-in's colour (`view-bridge`, "The first
frame must already look like the plug-in"). AU v2 matters most here: Logic composites the
returned NSView's layer the moment `uiViewForAudioUnit:` returns, before any
display-link frame. That is why the factory calls
`ViewBridge::prepare_first_frame(*host)` right after `notify_attached()` and
before returning: the document mounts now, and its first frame is presented
as the view joins the host's window, at that window's backing scale and in the
same Core Animation transaction as the insertion, so the view holds the UI the
first time it is composited (out of process, AUHostingService sends it on
arrival and inserts it right away). It is not presented into the windowless
layer: the factory cannot know the scale the view will be shown at, and a
frame drawn there at the main screen's scale is a blurry first frame and an
extra present once the window's scale is applied. The factory call now
costs the mount (Spectr: ~150 ms warm, ~400–650 ms cold); keep it on the
critical path rather than returning an empty view, which showed "small, then
empty, then UI" in Logic (`view-bridge`, "Editor open").

### The Cocoa view MUST pin the design viewport, or a Logic resize CLIPS

AU v2 has no size negotiation (no `checkSizeConstraint` / `gui_adjust_size`) —
Logic resizes the returned NSView directly. Without a design-viewport pin the
fixed-size tree CLIPS instead of scaling; VST3 and mac AUv3 always pinned, AU v2
historically did not. `au_v2_cocoa_view.mm` now routes the decision through the
shared `pulp::format::should_pin_design_viewport(ViewSize)` predicate
(`plugin_descriptor.hpp`, same one `PulpPlugView` uses): pin viewport + lock
aspect + `set_design_viewport_top_align(true)` (mac-AUv3 parity — slack collects
as one bottom strip) unless the plugin opted into free drag
(`min>0 && aspect_ratio==0`), which stays unpinned so Yoga reflows via the
resize-callback seam above. Contract test: `test/test_au_v2_cocoa_ui.mm`
`[resize]`. The windowed `set_design_viewport` call itself cannot run headlessly
(`editor_launch_blocked_by_environment` refuses editors in CI) — verify visually
in Logic/auval when touching this path.

### AU v2 MUST advertise its Cocoa view, or the host shows its generic UI

Selecting the GPU host (above) is necessary but NOT sufficient. The host only
loads the Pulp editor if the AU advertises `kAudioUnitProperty_CocoaUI`. For a
long time NO Pulp AU v2 did — `fill_cocoa_view_info()` existed but was never
wired into `GetProperty`, so Logic/auval saw `Cocoa Views Available: 0` and fell
back to a generic param view (the symptom: a plain "Level" slider instead of the
real editor). Both `PulpAUEffect` and `PulpAUInstrument` now serve
`kAudioUnitProperty_CocoaUI` in `GetProperty`/`GetPropertyInfo`. Watch-outs:

- The adapters compile into the shared `pulp-format` lib **without** `PULP_AU_GUI`,
  while the Cocoa view module (`au_v2_cocoa_view.mm`) is added per-`*_AU` target
  **with** it. So an `#ifdef PULP_AU_GUI` in the adapter is always off. The view
  is reached via a runtime hook `g_cocoa_view_info_filler` (hidden visibility,
  defined in `au_v2_adapter.cpp`) that the view module's static-init registers.
  Query it ungated; null → delegate to base (no view).
- The **instrument** (`PulpAUInstrument`, `MusicDeviceBase`) must ALSO serve
  `kPulpEditorContextProperty` — the Cocoa view factory reads it to reach the
  Processor + StateStore. It originally overrode no `GetProperty` at all.
- **`CFBundleCopyBundleURL` PAC-crashes** (`__CFCheckCFInfoPACSignature`,
  PAC_EXCEPTION/SIGKILL) inside pointer-auth-hardened sandboxed hosts (Logic's
  `AUHostingServiceXPC`, auval) the instant the view is queried — a hardware trap
  a `@try` cannot catch. Use `-[NSBundle bundleURL]` instead. This was the actual
  reason the editor never loaded even in code paths that tried.
- The factory ObjC class name MUST be **per-plugin-unique** (`PULP_AU_COCOA_VIEW_CLASS`,
  injected per `*_AU` target from MFR+CODE 4ccs). ObjC class names are
  process-global; two Pulp AUs in one host would collide on a fixed name.
- Validate with `auval -v` → expect `Cocoa Views Available: 1`. Covered by
  `test/test_au_v2_cocoa_ui.mm`.

### `auval` automation must disable editor creation

`auval` can instantiate AU editor surfaces during validation, which is
not acceptable in CI, headless tests, or local agent runs. CTest/CLI
validator paths must carry
`PULP_DISABLE_PLUGIN_EDITOR=1 PULP_HEADLESS=1 PULP_TEST_MODE=1`; the AU
Cocoa view factory returns `nil` under those guards. Keep this
environment on every `auval-*` test even if the validator command itself
looks audio-only.

## Parameters are single-source-of-truth — never reconcile two stores

The adapter overrides `GetParameter`/`SetParameter` to read/write the plugin's
`StateStore` directly. The host's parameter value IS the store value — there is
NO separate `Globals()`/AUElement copy to reconcile each block. Do not
reintroduce a per-block `GetParameter()→store` pull: it reverts UI-thread edits
(XY snap-back, type-in not taking) on the very next block, because the editor
writes the store but not the host cache. The render thread must perform NO
host-parameter write or notification — `AUEventListenerNotify` /
`AUBase::SetParameter` / `Globals()->SetParameter` from `ProcessBufferLists`
reentrantly stalls Logic's render thread and silences audio. UI edits reach the
host via the gesture begin/end brackets (`set_gesture_callbacks`, UI thread) and
an Audio-thread store listener that notifies on the editing thread with a
`thread_local` echo guard so a host-originated `SetParameter` is not echoed back.

**The instrument adapter (`au_v2_instrument.cpp`) now wires the same
`set_gesture_callbacks` block** (it previously only had the value-change
listener, so slider drags in an instrument editor recorded values but
never bracketed them with `kAudioUnitEvent_BeginParameterChangeGesture` /
`…EndParameterChangeGesture` — Logic would not arm a write pass). Mirror
`au_v2_adapter.cpp`'s gesture block exactly: emit Begin on
`begin_gesture`, End on `end_gesture`, both via `AUEventListenerNotify`
with the `g_host_writing_param` echo guard.

## MIDI input is lock-free — no audio-thread mutex

`HandleMIDIEvent`/`HandleSysEx` push to lock-free `SpscQueue<MidiEvent>` +
bounded `SysexChunk` queues; `ProcessBufferLists` drains them wait-free. Don't
add a `std::mutex` to the MIDI path — short messages stay allocation-free and
the audio thread never blocks. The AU v2 *instrument* adapter
(`au_v2_instrument.cpp`) uses the same single-source params + `SpscQueue`
note-input pattern (`HandleNoteOn`/`HandleNoteOff` → lock-free queue).

## Reference pointers

- Effect adapter: `core/format/src/au_v2_adapter.cpp`, `core/format/include/pulp/format/au_v2_adapter.hpp`
- Instrument adapter (reference pattern): `core/format/src/au_v2_instrument.cpp`, `core/format/include/pulp/format/au_v2_instrument.hpp`
- MIDI-processor adapter (`aumi`): `core/format/src/au_v2_midi_processor.cpp`, `core/format/include/pulp/format/au_v2_midi_processor.hpp`
- Shared, base-class-free surface: `core/format/src/au_v2_common.cpp`, `core/format/include/pulp/format/au_v2_common.hpp`
- Cocoa view factory: `core/format/src/au_v2_cocoa_view.mm` (owned by `view-bridge` + `ios` skills)
- CMake selector: `tools/cmake/PulpUtils.cmake` — `_pulp_add_au` and `_pulp_add_auv3`
- Info.plist template: `tools/cmake/PulpInfoPlist.au.in`
- AudioUnitSDK reference: `external/AudioUnitSDK/include/AudioUnitSDK/AUMIDIBase.h`, `AUMIDIEffectBase.h`
- Support matrix entry: `docs/status/support-matrix.yaml` — `formats.au_v2` and `format_limitations.au_v2`
- Tests:
    - `test/test_au_v2_effect.cpp` — decode / sysex smoke
    - `test/test_au_v2_midi_processor.cpp` — live `aumi` adapter, MIDI in -> MIDI out
    - `test/cmake/test_au_v2_type_selection.cmake` — aumf/aufx/aumu/aumi mapping

### AU v2 Cocoa view hands GpuSurface to ScriptedUiSession

`au_v2_cocoa_view.mm` now calls
`bridge->scripted_ui()->attach_gpu_surface(host->gpu_surface())` right
after `PluginViewHost::create()` succeeds. Skip this and an AU v2
plugin whose UI uses Three.js or raw WebGPU JS renders black — the JS
shim silently falls back to mocks. See the `view-bridge` skill's
"GpuSurface plumbing into WidgetBridge" section for the cross-platform
contract.

**Updated (WAH-1): subscribe, do not sample.** The one-shot
`attach_gpu_surface(host->gpu_surface())` read this section used to
describe is GONE. It only worked on hosts that build their surface in
the constructor; the Windows host creates its Dawn surface inside
`attach_to_parent()`, so the read returned `nullptr` forever and every
Windows editor fell back to mock WebGPU. Adapters now call the shared
helper once:

```cpp
gpu_surface_binding_ = bind_gpu_surface(*host, bridge->scripted_ui(),
                                        gpu_decision, "AU v2");
```

It follows `PluginViewHost::observe_gpu_surface()`, forwards creation
AND teardown into the session, and owns the CPU-fallback diagnostic
(which no longer fires on a pre-attach `pending` state). Reset the
returned subscription in the editor-close path, before the bridge that
owns the session is destroyed.

## Host-quirks consumption

This adapter consumes the host-quirks ledger at init: it caches
`resolved_quirks(host.type, host.version)` once, from the host in the
processor's runtime context (the runtime
policy — `PULP_HOST_QUIRKS` env / `set_host_quirk_policy()` API / compile
default — applies via `resolved_quirks()`), then gates DAW accommodations
on those flags instead of hardcoding them.

First wired flag: `clamp_latency_to_nonneg`. Latency reporting routes
through the pure helper `pulp::format::reported_latency_samples(raw, quirks)`
(in `host_quirks.hpp`): a negative `latency_samples()` clamps to 0 when the
quirk is enforced, and passes through raw (wrapping the unsigned host field)
when `PULP_HOST_QUIRKS=off`. See `docs/reference/host-quirks-policy.md`.

## synthesize_bypass_parameter pass-through

This adapter synthesizes the host-quirks bypass parameter and short-circuits the
process path when bypass is active.
At init (clap_init / PulpAUEffect ctor) it calls
`pulp::format::maybe_synthesize_bypass(store, host_quirks)` then detects the
bypass param via the shared `pulp::state::is_bypass_param` contract into a
cached `bypass_param_id_`. **Param designation:** a Processor can declare
`ParamInfo::designation = ParamDesignation::Bypass` to mark the bypass control
*regardless of its name*; the legacy boolean-range heuristic (name=="Bypass",
step>=1, 0..1) remains the fallback for params that declare none, so existing
plugins are unchanged. `maybe_synthesize_bypass` uses the same contract, so a
declared-bypass param also suppresses synthesis. **Trigger params:** the
adapter calls `store_.reset_triggers_rt()` to auto-reset trigger /
momentary params (`ParamInfo::is_trigger`, or a `ParamDesignation::Reset`
"reset/panic" control) back to their default as a **single-exit
invariant** — both after `processor_->process` on the normal path AND
before the bypass short-circuit's `return noErr`, so a panic/reset raised
while bypassed clears this block instead of the next active one. AU v2
`GetParameter`/`SetParameter` read/write the store directly (single source
of truth), so the host sees the settled value on its next read — there is
no separate cached AU value to go stale. In the audio callback
(clap_process /
ProcessBufferLists) it short-circuits to a **null-guarded pass-through**
(copy main input → output, zero any output channel without a matching input)
and skips the Processor when the param value is >= 0.5 — mirroring the VST3
processBlockBypassed path. `PULP_HOST_QUIRKS=off` synthesizes nothing
(bypass_param_id stays 0). The pass-through MUST null-check each destination
channel pointer (a bus can report channels with null buffers).

## Instrument latency & bypass MIDI drain

- **Instrument latency:** `PulpAUInstrument::GetLatency()` now routes
  the processor's latency through `reported_latency_samples()` (clamped,
  policy-gated) instead of hardcoding 0.0 — instruments with lookahead get
  host PDC. MusicDeviceBase has no `GetSampleRate()`; read it from
  `GetOutput(0)->GetStreamFormat().mSampleRate` (guarded for pre-config).
- **Bypass MIDI drain:** the `ProcessBufferLists` bypass
  short-circuit now drains + DISCARDS `pending_midi_` under `midi_mutex_`
  before returning. Without it, MIDI received while bypassed accumulated and
  flooded the processor with stale notes/CCs the instant bypass turned off.
  A bypassed plugin is a wire — inbound MIDI is dropped with the block.

## Driving PulpAUInstrument::Render in a headless RT test

`test/test_au_v2_instrument_rt.mm` proves the instrument render path is
allocation/lock-free (`pulp::test::ScopedRtProcessProbe`, trap build). Gotcha: a
directly-constructed `AUBase` never runs the SDK dispatch's
`PostConstructorInternal()`, so a test must, in order: `CreateElements()`, set the
output element's `SetStreamFormat` + `MaximumFramesPerSlice`, then **`DoInitialize()`
— NOT the bare virtual `Initialize()`** (`DoInitialize` is what allocates the IO
buffer and flips the initialized flag). The FIRST `Render` is warm-up (one-time
IO-buffer alloc) and must run OUTSIDE the probe; measure a steady-state block. The
`ScopedNoAlloc` around the instrument `process()` is a no-op in Release (NDEBUG) —
it only traps in the test/sanitizer build, same as every other placement.

## OutputIsSilence must be cleared — overriding ProcessBufferLists bypasses the SDK's clear

`PulpAUEffect` overrides `ProcessBufferLists`, and that override is the *only*
place the silence bit can be retracted.

`AUEffectBase::Render` hands `ioActionFlags` to `AUInputElement::PullInput`, so a
host that renders silence upstream ORs `kAudioUnitRenderAction_OutputIsSilence`
into the flags before our override ever runs. The stock
`AUEffectBase::ProcessBufferLists` clears the bit again once a kernel writes
output — but Pulp never calls it. Left uncleared, the adapter hands the host a
full buffer labelled silent, and a host that honours the label substitutes
digital silence. That deletes the output of every plugin that synthesizes signal
from a silent input: generators, oscillators, reverb tails, DC / control-voltage
sources.

The failure is invisible from inside. `PulpAUEffect` passes
`inProcessesInPlace = true`, so `AUEffectBase::Render`'s
`if (silence && !ProcessesInPlace()) ZeroBuffer(output)` never fires — the buffer
really does hold the right samples. Only the flag is wrong, and only the host
acts on it. **A `Processor`-level "write 0.5, read 0.5" test passes while the bug
is live.** Test at the adapter boundary or you are testing nothing.

Rules:
- Clear the bit after a non-bypassed `process()`:
  `ioActionFlags &= ~kAudioUnitRenderAction_OutputIsSilence;`
- Clear it *unconditionally* on that path. The adapter cannot know whether this
  Processor generated output, and the cost of over-clearing is a lost host-side
  silence optimisation; the cost of under-clearing is deleted audio.
- Retract exactly that one bit — other flags the host set (`kPreRender`, …) must
  survive.
- **Leave the bypass path alone.** There the plugin really is a wire, so upstream
  silence is still silence downstream.
- Re-run `auval` after touching this: it has silence/tail contract tests.

`test_au_v2_effect.cpp`'s `[silence]` case pins the contract.

## Driving PulpAUEffect::ProcessBufferLists in a headless test

Same shape as the `PulpAUInstrument::Render` recipe below, plus an input element:

```cpp
ScopedFactoryRegistration reg(create_my_processor);   // swap the global factory
pulp::format::au::PulpAUEffect effect(nullptr);       // no AudioComponentInstance
effect.CreateElements();                              // dispatch normally does this
effect.GetInput(0)->SetStreamFormat(fmt);
effect.GetOutput(0)->SetStreamFormat(fmt);
effect.DispatchSetProperty(kAudioUnitProperty_MaximumFramesPerSlice, ...);
effect.DoInitialize();                                // NOT the bare Initialize()
AudioUnitRenderActionFlags flags = kAudioUnitRenderAction_OutputIsSilence;
effect.ProcessBufferLists(flags, in_bl, out_bl, frames);   // public; skips PullInput
effect.DoCleanup();
```

Calling `ProcessBufferLists` directly (rather than `Render`) sidesteps `PullInput`
and lets the test *inject* the host's silence claim, which is the whole point. A
two-channel `AudioBufferList` needs the trailing-storage idiom
(`struct { AudioBufferList bl; AudioBuffer second; }`) — assert the layout with a
`static_assert` on `offsetof`.

## The StateStore must outlive the Processor

`Processor::state()` dereferences a pointer the host installs. A Processor may
follow it for its whole lifetime — from `process()`, from its destructor, and from
any worker thread that destructor is about to `join()`. So the host has to keep the
store alive until the Processor is gone.

In practice that is one rule about member order: **declare the `state::StateStore`
before the `std::unique_ptr<Processor>`.** Members are destroyed in reverse
declaration order, so the store then dies last. Every host in `core/format` had it
backwards until 2026-07; the effect is nothing at all for a Processor with no
threads, and a use-after-free on plug-in close for one with a background thread that
reads `state().get_value()` while the destructor walks to its `join()`.

It crashes only on close, only sometimes, and the DAW gets the blame. The regression
test is `test/test_store_lifetime.cpp`; it observes the store's destruction through a
sentinel owned by a parameter's `to_string` closure rather than reading freed memory
and hoping the result looks wrong.

A Processor should not *rely* on this either: a worker thread that reads the store on
every tick is one host away from the same crash. Publish what the thread needs to
atomics from `process()` instead.

## Continuous-parameter value strings (DISPLAY region)

`GetParameterValueStrings` only serves DISCRETE params (an enumerated list;
Pulp gates it on `range.step >= 1`). A CONTINUOUS param with a custom
`ParamInfo::to_string` reaches the host through a different door:

1. Set `kAudioUnitParameterFlag_ValuesHaveStrings` in `GetParameterInfo` when
   the param declares a `to_string` (both discrete and continuous). Without the
   flag the host never asks for strings.
2. AUBase does NOT implement `kAudioUnitProperty_ParameterStringFromValue` /
   `...ValueFromString` — handle them in `GetPropertyInfo`/`GetProperty`. The
   host passes the target `ParamID` inside the in/out struct (not `inElement`),
   so advertise at global scope and validate the specific param in GetProperty.
   For StringFromValue the host owns/releases `outString` (create with +1
   retain); `inValue == nullptr` means "use the current value".
   Guard from_string with `std::isfinite`. Test:
   `test/test_au_v2_param_display.mm`. The effect and the instrument adapter
   both serve this surface (flag, both properties, `GetParameterValueStrings`);
   an adapter that advertises the flag without answering the properties, or
   answers without the flag, shows bare numbers in the host.
3. Every string the adapter shows must parse back. All formats share
   `format_parameter_text` / `parse_parameter_text`; a Toggle or Enum without
   `value_labels` is shown as its number ("0", "1"), so the parser accepts that
   number. Only a parameter with declared labels is restricted to them.
   clap-validator's param-conversions test failed every plug-in whose Bypass
   was an unlabeled Toggle until this held. Tests: the "toggle without labels"
   cases in `test_au_v2_param_display.mm` and `test_vst3_param_display.cpp`,
   and the text round trips in `test_clap_entry.cpp`.

## Instrument MIDI: AUMIDIBase drops everything but notes unless you route it

`AUMIDIBase::HandleMIDIEvent` splits a status byte and dispatches to per-type
handlers (`HandleControlChange`, `HandleProgramChange`, `HandlePitchWheel`,
`HandleChannelPressure`, `HandlePolyPressure`, ...) whose defaults return
`noErr` and discard the message. The aumu adapter overrides `HandleNoteOn` /
`HandleNoteOff` / `HandleSysEx` only, so mod wheel, sustain, bank select,
program change, pitch bend and aftertouch silently never reached the
Processor until it also overrode `HandleNonNoteEvent` (the SDK's single
funnel for every non-note channel-voice message; overriding it, rather than
`HandleMIDIEvent`, keeps the SDK's initialized check and velocity-0 note-off
mapping). The effect adapter overrides `HandleMIDIEvent` instead. Any new AU
v2 adapter that takes MIDI must route all channel-voice types, and its test
must send CC, program change, bend and both pressures, not just notes. Test:
`test/test_au_v2_instrument_rt.mm`.

## Verifying AU v2 tests locally needs the AudioUnitSDK

The AU v2 test targets (`pulp-test-au-v2-*`) link `ausdk` and only get
configured when `external/AudioUnitSDK` is present — CMake prints
`AudioUnitSDK found — AU v2 support enabled`. A fresh worktree does NOT have it
(the SDK is developer-supplied, not committed), so the AU targets silently
don't exist and `cmake --build --target pulp-test-au-v2-effect` fails with
`No rule to make target`. Before verifying any AU change:

```bash
git clone --depth 1 https://github.com/apple/AudioUnitSDK.git external/AudioUnitSDK
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPULP_ENABLE_GPU=OFF   # reconfigure to pick it up
```

## GetParameterInfo metadata + latency/tail change notification

Two host-conformance surfaces beyond the display-string path above:

- `GetParameterInfo` maps `range.min/max/default_value` to
  `minValue/maxValue/defaultValue` and the unit string to an
  `AudioUnitParameterUnit` (`"Hz"`→Hertz, `"dB"`→Decibels, `"%"`→Percent,
  Boolean, a discrete non-boolean (Enum) parameter→Indexed so hosts build a menu from the value strings, else Generic). A wrong range/unit silently mis-scales every host
  automation lane — assert the numeric metadata, not just the
  ValuesHaveStrings flag. Test: `test/test_au_v2_param_display.mm`.
- **Hidden / read-only / non-automatable come from the shared model, and AU has
  no literal flag for any of the three.** `fill_parameter_info` reads
  `state::is_hidden_param` / `is_read_only_param` / `is_automatable_param` (the
  same predicates VST3, CLAP and AUv3 read), then maps each to the AU flag whose
  *documented* meaning matches — deliberately, from `AudioUnitProperties.h`, not
  by copying another framework:
  - read-only → withhold `IsWritable` (the host's only write path, so also its
    automation path) and add `MeterReadOnly`, which Apple defines for exactly
    this plugin-published display value. `IsReadable` stays set.
  - hidden → `ExpertMode` ("the parameter is obscure — hint to UI to only
    display in expert mode"). **This is a hint, not a guarantee**; AU has no
    true hide, so do not promise a host will honour it.
  - non-automatable → `NonRealTime` ("changing the parameter in real-time will
    cause a glitch or otherwise undesirable effect"), which is the documented
    reason not to drive something from an automation lane.
  - `ParamInfo::affects_others` → `IsGlobalMeta`: declares that the parameter
    can change others (the plug-in must still report the dependents it changes). VST3 and CLAP have no per-parameter equivalent
    (plug-in-wide restart/rescan only). Declare two-state parameters
    `ParamKind::Toggle` to get the Boolean unit rather than Generic.

  Because one helper serves `aufx`, `aumu` and `aumi`, this is a single site for
  all three v2 variants. Note it was **never an AU gap**: `ParamInfo` simply had
  no field, so VST3 and CLAP were blind in the same release. Test:
  `test/test_au_param_visibility.mm`.
- Generated or repurposed macro slots may update only their host-facing name
  through `StateStore::set_parameter_display_name()`. AUv2 observes the
  presentation names from an adaptive host-main-thread publisher and republishes
  `kAudioUnitProperty_ParameterInfo` once per changed stable ID. The poll stays
  fast while revisions advance, then backs off to a bounded idle cadence.
  Render must neither call `PropertyChanged` nor schedule the main-thread work:
  both can allocate, lock, or re-enter the host. Never signal a parameter-list
  change or replace IDs just to refresh names, because that would detach Logic
  automation. Test safe callback/teardown behavior, deduplicated changed IDs,
  and the unchanged ID/list/value contract in
  `test/test_au_v2_param_display.mm`.
- When the processor flags a latency/tail change during `process()`,
  `ProcessBufferLists` republishes it via
  `PropertyChanged(kAudioUnitProperty_Latency / kAudioUnitProperty_TailTime)`
  so the host re-reads plugin-delay compensation. To test the delivery,
  subclass `PulpAUEffect` and override `PropertyChanged` to capture the
  property IDs, then drive a real `ProcessBufferLists` render. Test:
  `test/test_au_v2_effect.cpp`.
- A test that needs the publisher's 33 ms follow-up poll has to make its second
  rename inside the first notification. Made after the run-loop pump returns, it
  can miss that poll on a loaded host and wait for the 1000 ms idle one.

## Class-info restore runs under the state-restore gate

`restore_pulp_state()` takes a `StateRestoreGate&` and holds it across the
deserialize. Hosts set `kAudioUnitProperty_ClassInfo` on the main thread while
the unit is initialized and rendering, and
`Processor::deserialize_plugin_state()` is documented as running with the audio
thread stopped — nothing in the AU v2 API enforces that.

All three AU v2 classes own a `state_restore_gate_` and gate their render:

* `PulpAUEffect::ProcessBufferLists` passes the input through on contention.
* `PulpAUInstrument` renders silence — it has no input to pass through.
* `PulpAUMidiProcessor` emits no MIDI for the block and clears `midi_out_`, so a
  contended block cannot re-deliver the previous block's events.

A contended block has already drained the inbound queue, so each class hands
that MIDI to `SkippedReleases::keep()`. The next block that runs gets the
note-offs, pedal up, all notes off and all sound off first, at frame 0. Skipped
note-ons, other controllers and SysEx are dropped.

MIDI sent while the unit is not initialized is refused with
`kAudioUnitErr_Uninitialized`, and `Initialize()` empties the inbound queues, so
nothing from outside a render session sounds later. Keep the check in every
`Handle*` override: overriding them skips the SDK's own.

If you add a new AU v2 class, give it a gate and pass it to
`restore_pulp_state()`; the parameter is not optional.

### Tracing attaches for this format now (WAH-4)

Perfetto tracing used to be wired into **VST3 only**. A capture of a AU v2
session recorded nothing while `Tracing`'s API described itself as
process-global — so an empty `.pftrace` looked like an environment problem
rather than a missing call.

This adapter now holds a `runtime::ScopedTracingAttachment` (`PulpAUEffect::tracing_`). Two
things follow:

- **It is RAII, not a hand-balanced attach/detach pair.** A leaked attachment
  is not benign: the `.pftrace` is only written by the FINAL detach, so one
  unbalanced instance means the capture silently produces nothing.
- **Declaration order is load-bearing.** It must outlive every span this
  instance can emit, so it is declared to destroy LAST. The final detach also
  cancels and JOINS the auto-flush timer, which is what makes plug-in module
  unload safe — a detached timer thread that wakes after `FreeLibrary` /
  `dlclose` runs freed code.

No-op unless the build is configured `PULP_TRACING=ON`.

### A publish-race test must bound its own wait

`test_au_v2_effect.cpp` proves the MIDI-output callback pair publishes
atomically: a reader thread snapshots `(callback, userdata)` while a writer
republishes 200k times, and the test asserts the reader never saw a crossed
pair. That assertion is only meaningful if the reader actually read, so the
test waits for `reads` to reach a floor before stopping it.

Bound that wait. An unbounded `while (reads < N) {}` closes the flake — a
loaded host can otherwise spend the entire writer loop before the reader is
scheduled, leaving `reads == 0` — but it replaces the flake with a **hang**:
if the publish path genuinely stopped handing the reader a value, the loop
never exits and the suite parks instead of reporting. Removing the reader's
counter increment ran the unbounded version past a 30s cap with no verdict;
the deadline-bounded form (`pulp::test::wait_for_condition`, in
`test/support/thread_progress.hpp`) fails the REQUIRE in ~10s.

The rule generalizes to any adapter test asserting a worker thread reached a
specific call: wait for the outcome, never for a fixed budget, and always
under a deadline.

## The bundle carries its own icon, and the plist key is what makes it work

`pulp_app_icon(<target>_AU ...)` brands `.component`: it copies the
`.icns` into `Contents/Resources/` and sets `MACOSX_BUNDLE_ICON_FILE`, which
CMake substitutes into the bundle's `Info.plist` at generate time.

The load-bearing half is easy to miss. That substitution needs a
`CFBundleIconFile` key in `tools/cmake/PulpInfoPlist.au.in` to land in.
Without it the copy still happens and the property is still set, so nothing
errors — the bundle just comes out unbranded. If an icon does not appear,
check the template for the key before suspecting the helper.

Prefer `ICNS` over `SOURCE` for a mark with fine detail. `SOURCE` derives
every size from one PNG with `sips`, whose Lanczos kernel overshoots on hard
edges: a feature one or two device pixels wide at 16x16 smears into its
neighbours and the bundle edge picks up a bright halo. Render each size on
its own pixel grid and pass the finished `.icns`.

## The adapter asks for an editor prewarm when the host instantiates the plug-in

Right after the processor is created and its parameters defined, the adapter
calls `request_editor_prewarm(*processor)` (PulpAUEffect, the instrument and the MIDI-processor constructors; AUHostingService runs it in the service process, so the first open there no longer compiles the UI runtime inside `-uiViewForAudioUnit:withSize:`). It hands
`Processor::editor_prewarm()` (the scripts and materialized documents the
editor evaluates on every open) to the background worker the view layer
installs, once per plug-in bundle per process, never under a headless/CI
environment or `PULP_EDITOR_PREWARM=0`. Keep the call after
`define_parameters()` and outside any audio-thread path; a processor with no
editor, or nothing to prewarm, costs one virtual call. The editor itself does
not change: an open that races the worker waits for the in-flight result
instead of compiling again. Details: `view-bridge`, "What the host shows while
it waits".

## SysEx core storage and representation

SysEx7 test payloads must contain only seven-bit bytes. High-bit bytes belong in explicit malformed-packet tests; helper tests do not prove host runtime support.

## Initialize() warms the render path without rendering

`PulpAUEffect::Initialize()` ends with `warm_render_path()`: one
`ProcessBufferLists` call over silent buffer lists shaped like the configured
stream formats, so the validation and channel-pointer wiring code is paged in
before the host's first real render. The warm-up flag returns **immediately
after the wiring loops** (and before the reset in the invalid-buffer branch), so
it never reaches the bypass copy, the MIDI/SysEx drains, the transport/host
callbacks, `reset_triggers_rt()`, or `Processor::process()`. Anything added to
`ProcessBufferLists` above that early return runs at Initialize time, so it must
be side-effect-free too. `test_au_v2_effect.cpp` (`[activation]`) pins this: a
trigger raised before `DoInitialize()` survives it, the Processor has run zero
times, and the first real render runs it once and settles the trigger.

## Scheduled automation renders once; slicing is a second opt-in

Sample-accurate automation is the default and block-rate is the opt-out:
`Processor::wants_sample_accurate_parameters()` (default true) and
`wants_au_scheduled_parameter_slices()` (default true), both asked once when
the adapter creates the processor. The defaults keep the per-slice render
described below, which is what every processor got before the hooks existed.
Opted out of either, `ProcessForScheduledParams` writes each owned parameter's
end-of-buffer value (immediates in time order, a ramp's value at the buffer end) as one batch
and renders the whole buffer in one `AUEffectBase::ProcessScheduledSlice(0,
frames)` call, as VST3 and CLAP do. Opted out, `param_events()` is empty.
Opted in, the events are sorted and every point goes to `param_events()` at
its buffer offset: an immediate as a step, a ramp as a step to its value where
it starts in this buffer plus a ramp (`ramp_duration_sample_frames`) to its
value where it ends or the buffer ends. `scheduled_slice_active_` is set for
that render so the render path keeps the queue. The `[parity]` cases in
`test_au_v2_effect.cpp`, `test_vst3_plugin_state.cpp` and
`test_clap_midi_events.cpp` drive the same steps through all three formats
(`test/support/step_gain_fixture.hpp`) and require the same output to the bit,
and a schedule one sample late must differ.

Sample-accurate is the default, and block-rate the opt-out, because an opt-in
default would silently zipper existing plug-ins: a processor that reads the
queue would get an empty one and step its automation once per block, with
nothing failing or warning. An opted-out processor that still reads
`param_events()` is recorded on the audio thread (`Processor::param_events()`
does one relaxed store) and logged once by `report_param_events_while_opted_out()`
in `Cleanup()`.

The per-slice render is the AU v2 default for the same reason: rendering a
sample-accurate processor once per buffer changes the output of one that reads
the store inside each slice, so render-once is the
`wants_au_scheduled_parameter_slices()` opt-out for processors that read
automation only through `param_events()`.

The per-slice render described below runs for a sample-accurate processor
that keeps `wants_au_scheduled_parameter_slices()` at its default of true: it
may read the store inside each slice instead of `param_events()`. Tests that
care which render they get must set both hooks explicitly; the shared
step-gain fixture sets slices to false so all three formats render once.

`AUBase::ProcessForScheduledParams` rescans the whole event list at every
slice and rewrites every past event into the element map each time, and the
old `ProcessScheduledSlice` did three more full passes of store writes per
slice, so a render cost events x slices: 32 parameters with 16 events each in
a 512-frame block took about 330 us. `PulpAUEffect` overrides it: one stable,
allocation-free sort (`state::stable_sort_in_place`, so coincident events keep
host order and the later one wins), break points found from a cursor, and each
slice applies only the immediates that reach its start plus the ramps under
way (indices kept in a list reserved in `Initialize()`; past 256 ramps it
falls back to scanning). The store is settled to end-of-buffer values after
the last slice only. A later immediate supersedes an earlier ramp on the same
parameter. Parameters the store does not own still go through the element's
`SetScheduledEvent`. `[au][automation]` in `test_au_v2_effect.cpp` covers
dense interleaved events, coincident events, and ramp supersession. Each slice
is still one full `ProcessBufferLists` and Processor call.

### Instrument channel pairs are enforced at Initialize

`MusicDeviceBase` never checks the negotiated input/output channel counts
against `SupportedNumChannels` (only `AUEffectBase` does), so an instrument
that declares input buses advertised `{0,N}` + matched pairs but still
initialized at any pair a host set. auval probes exactly that (3 in / 1 out)
and reports `Initialised Unit incorrectly set to InputChans:3 OutputChans:1`
→ `* * FAIL`. `PulpAUInstrument::Initialize` now applies the effect base's
rule before the base allocates anything and returns
`kAudioUnitErr_FormatNotSupported`; instruments without input elements keep
their previous behaviour. That check only runs when Initialize runs: auval
initializes at a supported pair, then writes an unsupported one and calls
Initialize again, which is a no-op on an initialized unit. So
`StreamFormatWritable` must also return `!IsInitialized()` (as
`AUEffectBase` does); accepting the write while initialized reproduced the
same auval FAIL after the Initialize fix. Test: "refuses stream format
writes while it is initialized". Test: "refuses an input and output channel pair it
does not advertise" in `test/test_au_v2_instrument_rt.mm`.

## Panic requests: attach, service, observe

Every AU v2 adapter attaches to `Processor::panic_state()` where it creates its
processor and wraps `process()` with `service_panic()` before and
`observe_midi_out()` after (see `docs/guides/midi-panic.md`). The `midi_out`
flag passed to `attach()` is the adapter's honest claim that the host can
receive MIDI: the effect and MIDI processor use the descriptor's
`produces_midi`, and so does the `aumu` instrument now that it delivers MIDI
through `kAudioUnitProperty_MIDIOutputCallback`; a new adapter without a host
MIDI-output path must pass `false`. Tests: `test_au_v2_midi_processor.cpp` and
`test_au_plugin_state.mm` (panic reaches the host callback),
`test_au_v2_effect.cpp` (aufx vs aumf capabilities),
`test_au_v2_instrument_rt.mm`.

## A range and texts generated in code reach the host

`define_parameters()` may compute a parameter's range, default and `to_string` /
`from_string` instead of listing them; the adapter reads the `StateStore`
registration at construction and on every `GetParameterInfo`,
`ParameterStringFromValue` and `ParameterValueFromString`, so the host sees the
generated values. Register final values before `define_parameters()` returns:
registering the same ID twice keeps both entries in `all_params()`.
`test/support/generated_range_processor.hpp` and the `[generated]` cases in
`test_au_v2_param_display.mm` cover this.

## Class-info state is a compact blob under `pulp-state-v2`

`save_pulp_state()` writes one entry, `pulp-state-v2` (`au::compact_state`,
`au_v2_common.hpp`): the parameters that differ from their declared default
(varint id + f32, compared bit for bit), the processor payload, and a CRC-32.
`restore_pulp_state()` reads `pulp-state-v2` first and falls back to the
`pulp-state` PLST envelope that earlier versions wrote, so old sessions load.

* **Why a second copy at all:** the entry restores parameters synchronously
  inside `SetProperty(ClassInfo)`, and it carries values the processor's own
  payload may not (a host that reads parameters right after setState needs
  them). Do not drop it to save bytes.
* **Unlisted means default** only when the saved `state_version` equals the
  store's; for an older version the listed entries go through the store's
  migrations and unlisted ones keep their current value, as in the legacy format.
* **The key is new on purpose.** New bytes under `pulp-state` would make an older
  build fail the whole restore (`InvalidPropertyValue`); an unknown key is
  ignored. The cost is that a session saved by this version loses its Pulp state
  when opened by an older build.
* **Untrusted input:** `compact_state::decode` checks every length against the
  bytes remaining, rejects duplicate ids and over-long varints, and writes
  nothing to the store. The payload is limited to 4 GiB. Test fixture for the
  legacy format: `test/fixtures/au_state/legacy_pulp_state.inc`.
* **Tests that build a class info by hand** need the base class's identity keys
  or `AUBase::RestoreState` rejects the dictionary before Pulp's entry is read;
  start from a real `SaveState()` result (`make_class_info` in
  `test_au_plugin_state.mm`). AUv3 `fullState` and VST3 keep the PLST envelope.
* **A processor that owns its class-info state** overrides
  `Processor::class_info_owns_plugin_state()` (default false). Save then writes
  parameters only (flag bit 0) and skips `serialize_plugin_state()`; restore
  applies the parameters and does not call `deserialize_plugin_state()`. Order:
  `AUBase::RestoreState`, then the compact parameters, so an AU subclass that
  restores its own key after calling the Pulp `RestoreState` sees parameters
  already applied. Legacy `pulp-state` class infos still restore their payload.
* **CRC-32** is `StateStore::crc32` (table driven, same value as the bitwise
  definition); the parameter blob, PLST envelope and compact blob share it.

## Host automation mirrored back by the plug-in is not an edit

A plug-in that writes a host-automated value back into the store on the main
thread (e.g. after quantising it) must not reach the host as an edit: hosts
treat the parameter as touched and stop applying its envelope. the listener in `wire_host_parameter_bridge`, shares
`HostWriteEchoGuard` with the VST3 bridge: off-main-thread host writes are
remembered per parameter and a non-host write inside `kWindowNs` is not
reported unless a gesture is open on it. Do not report from a new listener
without consulting the guard.

An editor port's one-shot is the exception to "unless a gesture is open".
`StateStoreParamPort::set` brackets a bare write in its own gesture, so a
gesture IS open while the value lands. The port marks that bracket with
`ScopedOneShotParameterEdit`, and `is_echo` ignores it, so a script mirroring
automation through the port is silent like a direct store write. The gesture
callbacks must also drop the bracket's begin and end: check
`is_one_shot_echo(id)` there, or the host gets an empty touch with no value.

`wire_host_parameter_bridge` has an injectable notification sink overload for
listener regression coverage; the production overload still uses
`AUEventListenerNotify`. `[echo-wiring]` checks suppression, gestures, untouched
parameters, and expiration through this actual listener.

## Runtime context

All three AU v2 classes (effect, instrument, MIDI processor) publish
`make_runtime_context(WrapperFormat::au_v2, Embedding::plugin)` before
`define_parameters()`. The instrument publishes inside
`create_au_v2_processor()`, used by its delegating constructor, because the
`MusicDeviceBase` initializer already calls `descriptor()` for the element
counts; publishing in the constructor body would be too late. `host_reported_name` is the in-process host's bundle
identifier from the once-per-process detection (`detected_host_identifier()`),
and the adapter's host quirks come from `processor_->runtime_context().host`,
not a fresh `detect_host_info()`. The Cocoa view reads the same context for its
Logic container-resize decision.

Contract: published exactly once, right after the factory returns and before
any other call into the processor (`define_parameters`, `prepare`, `process`,
`create_view`). A second `set_runtime_context()` keeps the first, returns
false and asserts in debug. It lives in a side table keyed by `this`, because
`Processor`'s layout is frozen (`sizeof(Processor)` is pinned in
`test_processor_defaults.cpp` and the sample-region ABI fixture); never add a
data member for it. Reference: `docs/reference/runtime-environment.md`.

## Plug-in instance hook

Every AU v2 adapter (effect, instrument through `create_au_v2_processor`, MIDI
processor) calls `runtime::notify_plugin_instance_created(processor->descriptor().bundle_id)`
right after `set_runtime_context()`, before any other call into the processor.
There is no bundle id before construction. That is safe because GPU-audio
devices are created in `prepare()`, never in a constructor. In a Vellum-UI tree
the GPU device layer's hook registers Dawn's native bootstrap with that bundle.

### Failed saves and refused states

Save and load Pulp's bytes through the adapter's `plugin_state_io::StateKeeper`,
never with `plugin_state_io::serialize()` / `deserialize()` directly: it writes
the last good payload when `serialize_plugin_state()` throws, and gives a state a
new instance refused back unchanged until something changes. Begin its
`Loading` before the base class `RestoreState()`, which already writes to the
instance. A save that falls back to the last good payload is written as the
envelope under the legacy `pulp-state` key: the compact blob cannot say that its
parameters are newer than its payload. An editor counts as a window the user
could have changed something in only once the view factory calls
`WindowAttempt::opened()`.
`test/support/state_keeper_scenarios.hpp` holds the checks every format runs. See
"When a save or a load fails" in `docs/guides/formats.md`.

## Saved parameter data must fit its declared counts

Every adapter's `RestoreState` calls `check_saved_parameter_data()` before the
base class; a new adapter must too.

## The host downbeat describes the render's first frame

`outCurrentMeasureDownBeat` becomes `bar_start_beats`. The out-param starts as
NaN, so a host that returns `noErr` without writing it is not read as a bar at
beat 0. A scheduled-parameter slice advances `position_beats`, so
`apply_host_callbacks_to_process_context` drops `TransportField::BarStart` once
a slice may have left that bar; it never computes the next bar line.

REAPER (7.86) sends the sum of the numerators of all earlier bars, as if each
beat were a quarter note. After any 7/8 or 2/2 bar the value is off for the rest
of the song, 4/4 included, and it can still land inside the current bar, where
the containment check accepts it. `detail::HostBarStartCheck` therefore follows
the value while the song plays: it is published at once, and dropped until the
next start once it contradicts itself (ahead of the playhead, a whole bar or more
behind it, or moving at any other moment than when the playhead crosses it). So
a wrong value can show for up to about a bar. The check names no host; a correct
host must never lose its value, and the tests hold it to that. Each adapter owns
one check and passes it to `apply_host_callbacks_to_process_context`. AU v3 does
not use it; REAPER's AU v3 was not measured.

## Track name

`AUBase` stores `kAudioUnitProperty_ContextName` itself and never calls
`SetProperty` for it; `PropertyChanged` is the hook, on all three adapter bases.
Removing the property calls no virtual, so the last name stays.

## Host identifier

`kAudioUnitProperty_AUHostIdentifier` is not handled by `AUBase`: each adapter
takes it in `SetProperty` and describes it in `GetPropertyInfo`, then publishes
it as `Processor::host_name()`. Do not seed that from
`runtime_context().host_reported_name`, which is the process's identifier and in
Logic names the AU hosting process.
