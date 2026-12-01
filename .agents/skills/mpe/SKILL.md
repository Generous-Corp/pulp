---
name: mpe
description: Build an MPE-aware Pulp synth — opt into MPE via PluginDescriptor, consume per-note pitch bend / pressure / timbre from MpeBuffer, and route voices through MpeVoiceAllocator without reinventing channel tracking.
---

# MPE

Use this skill when adding per-note expression (pitch bend, pressure,
CC 74 timbre) to a Pulp synth, or when writing a host that needs to
dispatch MPE data into a plugin. Pulp keeps MPE as an opt-in sidecar
to the normal MIDI path — plugins that don't set `supports_mpe` never
see the extra buffer.

## When to reach for MPE

- The synth is meant for Roli Seaboard / LinnStrument / Sensel Morph /
  KMI / similar per-note controllers.
- You need polyphonic per-note pitch bend (not just a global bend).
- You want pressure or CC 74 to modulate each voice independently.

If you only need monophonic aftertouch or a global mod wheel, plain
`MidiBuffer` in `process()` is simpler — do not reach for MPE.

## Decision tree

| You're writing... | Use |
|--|--|
| An MPE synth voice | Subclass `midi::MpeSynthVoice`, render your oscillator using `state().pitch_bend_semitones`, `state().pressure`, `state().timbre` |
| An MPE synth plugin | `MpeVoiceAllocator<YourVoice>` inside the processor, dispatch `MpeBuffer` in `process()`, set `supports_mpe = true` or `node_capabilities.supports_mpe = true` in the descriptor |
| A host that loads MPE plugins | Build an `MpeBuffer` from inbound MIDI (zone-aware) and hand it to `Processor::mpe_input()` — the CLAP, VST3, and AUv3 adapters already do this |
| Pure MIDI 2.0 UMP work | Out of scope — direct UMP-native MPE transport is deferred |

## The three-step pattern for a new MPE synth

### 1. Scaffold with `--mpe`

```bash
./build/pulp create MySynth --type instrument --mpe
```

The CLI post-processes the generated descriptor to add
`.supports_mpe = true` or `.node_capabilities.supports_mpe = true` and includes `<pulp/midi/mpe_buffer.hpp>`. No
manual wiring required.

### 2. Declare the voice

```cpp
class Voice : public pulp::midi::MpeSynthVoice {
public:
    void on_note_on(const pulp::midi::MpeNoteState& n) override {
        pulp::midi::MpeSynthVoice::on_note_on(n);  // keep base bookkeeping
        // your per-voice init
    }
    void render(float* out, int n) override {
        const auto& s = state();       // read the tracked expressions
        // s.pitch_bend_semitones, s.pressure (0..1), s.timbre (0..1)
    }
};
```

**Always call the base `on_note_on` / `on_note_off`** — the base class
maintains the smoothing state and glide refcount. Forgetting it leaves
`last_was_glide` / timbre smoothing in an inconsistent state and voice
stealing will mis-decrement the glide counter.

### 3. Dispatch from `process()`

```cpp
pulp::midi::MpeVoiceAllocator<Voice> allocator_{8};  // 8-voice polyphony

void process(pulp::audio::BufferView<float>& out,
             const pulp::audio::BufferView<const float>& /*in*/,
             pulp::midi::MidiBuffer& /*midi_in*/,
             pulp::midi::MidiBuffer& /*midi_out*/,
             const pulp::format::ProcessContext& ctx) override {
    if (auto* mpe = mpe_input()) {                       // nullptr unless
                                                         // supports_mpe=true
        for (const auto& e : mpe->events()) {
            allocator_.dispatch(e);                      // one event at a time
        }
    }
    for (std::size_t i = 0; i < allocator_.polyphony(); ++i) {
        auto& v = allocator_.voice(i);
        if (v.active()) v.render(out.channel(0), ctx.num_samples);
    }
}
```

`MpeVoiceAllocator::dispatch(const MpeExpressionEvent&)` takes a single
event at a time — iterate over `mpe_input()->events()` (the per-note
`MpeBuffer` the host/format adapter populates when the processor sets
`PluginDescriptor::supports_mpe = true`). The allocator handles note-on
allocation (oldest-steal when full), routes per-note expression updates
to the right voice, and runs note-off logic including the glide
refcount. Do not call `on_note_on` / `on_note_off` directly.

The bounded G6 graph voice bank keeps this allocator as the generation owner.
Its CC64 pedal can hold a physical NoteOff, then dispatch the release through
the allocator when the last applicable pedal rises. A steal hard-resets the
victim; there is no separate tail queue. The A1 scalar fixture uses four
in-slot linear release frames, while the allocator's public lifecycle remains
the same. Manager-channel expression audio is still unsupported in this bank.

Voices are accessed by index via `allocator_.voice(i)` with
`allocator_.polyphony()` giving the count — there's no `voices()`
iterator.

## Gotchas

### Zones start from your config and follow the controller

`MpeVoiceTracker` starts from the `MpeConfig` you pass in and then follows
the controller: an MPE Configuration Message (RPN 6 on channel 1 or 16, data
entry MSB = member count) rebuilds the lower or upper zone, and `config()`
returns the new layout. `on_config_change` fires after each one. Details that
bite:

- The tracker handles these on the same thread as `process()`, so it applies
  them inline; there is nothing to reconfigure off-thread.
- The zone being configured wins when the two zones would overlap; the other
  zone shrinks (both together fit in at most 14 members).
- A configuration message resets the affected zones to the default ranges
  (48 member, 2 manager), clears their cached expression, and releases notes
  on channels that left a zone through `on_note_off`.
- RPN selection is per channel and an NRPN selection (CC 99/98) cancels it, so
  NRPN data entry is never read as RPN. The value applies on CC 6; CC 38 only
  refines it, so senders that omit CC 38 work.
- `set_follow_configuration_messages(false)` pins the layout to `set_config()`
  for hosts that own the configuration themselves.
- To send a layout use `pulp/midi/mpe_config_messages.hpp`
  (`mpe_zone_layout_messages`, then the pitch-bend-range builders; send ranges
  after the layout because it resets them). See `docs/guides/mpe-configuration.md`.

### Pressure ≠ velocity

Pressure is continuous and per-note; velocity is the note-on value and
does not change. Use `state().pressure` (smoothed, 0..1) for amplitude
modulation, not `velocity()`.

### Pitch bend range defaults to ±48 semitones

That's the MPE spec default. If your controller sends a different range
via RPN 0, `MpeVoiceTracker` honors it, per member channel and per zone
manager (`member_bend_range(channel)`, `manager_bend_range(upper_zone)`) — but
a lot of older controllers don't send the RPN. A range change scales bend
messages that arrive afterwards; notes already bending keep the value they
had. When testing, either send the RPN or document the assumption.

### Glide detection is refcounted

`MpeGlideDetector` tracks overlapping note-ons on the same channel
(the MPE signal for glide/legato). `MpeVoiceAllocator::last_was_glide()`
reflects that state. If you hand-roll voice allocation, you are
responsible for incrementing on note-on and decrementing on note-off,
**including the steal path** — see the test "MpeVoiceAllocator steal
path decrements glide refcount" for the invariant.

### UMP per-note management + assignable PNC

`MpeVoiceTracker` consumes the full MIDI 2.0 per-note expression
surface:

- **Status 0xF0 — Per-Note Management**: `kPerNoteResetControllers`
  bit returns per-note expression (pitch bend / pressure / timbre) to
  spec defaults (0); `kPerNoteDetachControllers` bit sets
  `MpeNoteState::detached`, after which channel-level controllers
  (status 0xE0 / 0xD0 / 0xB0) skip that note. Per-note targeted
  messages (0x60 per-note pitch bend, 0x00 registered PNC, 0x10
  assignable PNC) still apply to detached notes.
- **Status 0x10 — Assignable Per-Note CC**: the index is host-defined
  per the UMP spec, so the tracker only routes when the plugin binds
  one via `set_assignable_timbre_index(uint8_t)`. Unbound by default —
  unbound assignable PNC is silently ignored. Registered PNC 74
  (status 0x00) still routes to timbre regardless.
- **Retrigger semantics**: a note-on while the slot is still active
  clears `detached` (re-attaches the slot to channel-level controllers).
- **D+S flag combination**: when detach and reset bits arrive in the
  same management packet, detach takes effect on the currently
  sounding note (state preserved for its lifecycle); reset is *armed*
  for the next note-on at the same (channel, note) index. Pulp does
  not yet maintain the armed-reset memory — D+S currently degrades to
  detach-only on the live note, which matches the spec for the sounding note.
  The armed-future-reset behavior is deferred follow-up work; if you need the
  full D+S note-rotation flow, file an issue with a controller reproducer.

If you're routing UMP into the tracker, use the factories on
`UmpPacket`: `per_note_management(group, channel, note, flags)`,
`assignable_per_note_cc(...)`, `registered_per_note_cc(...)`,
`per_note_pitch_bend(...)`. Channel-level cache stays updated even
for detached notes so freshly-added notes on the same channel still
inherit running state via `add_note`.

### Format adapter coverage

The CLAP, VST3, and AUv3 adapters populate `MpeBuffer` from inbound MIDI and
reset their tracker state at lifecycle boundaries. AUv2 and other adapters still
forward plain MIDI only; an MPE synth loaded through one of those formats sees
MIDI events but the `MpeBuffer` will be empty unless the processor derives
per-note state from `MidiBuffer` itself.

Populating the buffer is only half of it — **the host has to offer the stream
first.** MPE is negotiated: Logic reads AUv3's `supportsMPE` /
`kAudioUnitProperty_SupportsMPE` (both now answered from
`effective_capabilities().supports_mpe`) and VST3/CLAP have their own
declarations. A unit with a fully wired tracker that advertises nothing is
never routed an MPE zone, and the failure looks like "MPE does not work"
with nothing wrong in the tracker. When adding an adapter, wire the
capability advertisement in the same change as the sidecar.

### Realtime sidecar buffers are capacity-limited

`MpeBuffer` and `UmpBuffer` support the same adapter-owned realtime
capacity policy as `MidiBuffer`: reserve storage before the audio
thread, call `set_realtime_capacity_limit(true)`, and treat `add()`
returning `false` plus `dropped_event_count()` as the overflow signal.

This matters for CLAP because one short MIDI event can fan out to many
MPE sidecar callbacks, and native `CLAP_EVENT_MIDI2` packets append
directly to the UMP sidecar before `Processor::process()`. The CLAP
adapter reserves both sidecars in `clap_activate()` and drops rather
than growing vectors during `clap_process()`. An ownership-event drop or MPE
expression drop is fail-closed: CLAP, VST3, and AUv3 clear the partial input,
reset the tracker, and request a processor reset in that render. If you add a
new adapter or widen the sidecar contract, test the overflow path without
copying large event vectors inside the processor no-allocation guard.

`bind_tracker_to_buffer()` treats a same-note retrigger as one atomic pair:
`NoteOff(old generation)` then `NoteOn(new generation)` at the same sample
offset. One remaining realtime slot is not enough, so neither half is emitted
and the tracker does not rotate the generation. A physical note-off is
different because the controller will not replay it: when the buffer is full,
the tracker moves that release into its fixed FIFO and blocks fresh starts until
it is drained. `MpeSidecar` drains it automatically at offset zero before the
next block. A direct tracker/buffer integration must do the same by calling
`flush_pending_note_offs()` after clearing its output and before ingesting the
next block. Retrigger is a reattack, not glide: because the old generation's
NoteOff is dispatched first, `MpeVoiceAllocator::last_was_glide()` remains false.
Only genuinely overlapping held notes on a member channel count as glide.

`bind_tracker_to_buffer()` is a setup-time call: its callbacks capture three
references, which do not fit `std::function`'s inline storage, so each bind
allocates. Code that rebinds a caller-owned tracker for every block on the
audio thread (as `host::derive_mpe()` does) must use `bind_tracker_to_sink()`
with a `MpeTrackerSink` instead; its one-pointer captures bind without
allocating. The tracker keeps pointing at the sink after the call returns, so
the sink must outlive every tracker call made through those callbacks.

The generic sidecar cannot own a processor-specific allocator. At deactivation,
adapters call `Processor::release()` before resetting the tracker, so an MPE
processor must call `MpeVoiceAllocator::reset_all()` from `release()`. For an
in-place host reset, adapters clear the tracker and raise
`ProcessContext::reset_requested` on the next block; clear the allocator before
dispatching that block's MPE input. Do not use `should_reset_dsp_state()` for
voice ownership: it also includes transport jumps, which do not reset the
adapter tracker. `MpeVoiceTracker::reset()` deliberately does not synthesize
callbacks, and `MpeSidecar::reset()` also clears its buffer and pending-release
FIFO.

### Scale-aware bend and voice-modulation projection

`pulp::midi::ScaleAwareMpePitch` in `utility_kernels.hpp` maps the tracked
member-channel bend onto `pulp::music::Scale` degrees and owns only one pitch
glide state. Feed it `MpeNoteState`; do not add another MPE tracker or scale
table. Its bend input is the tracker's semitone value, so configure
`input_bend_range_semitones` to the same member range used by the tracker.

`pulp::audio::MidiVoiceModulationAdapter<MaximumVoices>` is the dependency-safe
bridge to `VoiceModulationBuffer`. The instrument's existing allocator supplies
the voice index; the adapter records note/MPE values for that slot and never
allocates or steals a voice. Putting this bridge in `core/midi` would reverse
the established `audio -> midi` dependency and create a cycle. Pass the same
nonzero 64-bit `MpeNoteGeneration` to note-on, expression, and note-off calls;
stale identity updates are rejected. The tracker never recycles generations on
reset and permanently refuses note-ons after generation exhaustion; surface
that state via `note_generation_exhausted()` / `refused_note_on_count()`.
`release_voice()` also requires the matching nonzero generation; use `flush()`
or `reset()` only for an intentional
identity-free lifecycle clear. Prepare the destination for at least four lanes
before `write_voice()` so the adapter can publish its block atomically.

### Routing utilities are heap-owned: construct them off the audio thread

`ChannelRouter`, `NoteRangeFilter`, and `KeyboardSplit` keep a 1.2 MB ownership
ledger. Held inline, one instance overflowed MSVC's 1 MB main-thread stack and
macOS's 512 KB `std::thread` stack, so the ledger now lives behind a
`unique_ptr` allocated by the constructor (contract major 2: construction and
release are `control`). `process()`, `flush()`, `reset()` and `replace_spec()`
never allocate. The types are move-only; a moved-from object reports
`valid() == false` and refuses all four entry points without touching storage.
Each header carries `static_assert(sizeof(T) <= 4096)`, and
`test/test_public_type_sizes.cpp` holds stack ceilings for the large public
value types that stay inline.

### Routing utilities flush through their output buffers

`ChannelRouter`, `NoteRangeFilter`, and `KeyboardSplit` own downstream note
lifecycle state even though their routing specifications are otherwise static.
Call their output-bearing `flush()` until its report is complete before a hot
swap; it emits every downstream release and retains suppression for the old
input note-offs that can still arrive. Their output-bearing `replace_spec()`
does this before adopting the new mapping. At a lifecycle boundary that also
resets the input stream, call output-bearing `reset()` instead; it emits the
same releases and then discards the old input ownership. A reset with no output
buffer cannot satisfy the no-orphan-note contract and is intentionally not an
API.

## Reference material

- Guide: [docs/guides/mpe.md](../../../docs/guides/mpe.md)
- Modules: [docs/reference/modules.md](../../../docs/reference/modules.md) — MIDI section
- Example: [examples/mpe-synth/](../../../examples/mpe-synth/) — full working MPE sine synth
- Tests: `test/test_mpe_voice_tracker.cpp`, `test/test_mpe_buffer.cpp`,
  `test/test_mpe_synth_voice.cpp` — invariants worth reading before
  touching the allocator or glide detector

## Related UMP and implementation surfaces

### UMP sysex7 reassembly

UMP type-0x3 sysex7 reassembly is **not part of MpeVoiceTracker** —
it's a separate per-stream state machine shared across every Pulp
UMP backend, exposed as `pulp::midi::UmpSysex7Reassembler` in
`core/midi/include/pulp/midi/ump_sysex7_reassembler.hpp`. Each
input port / source owns one instance (the reassembler is not
thread-safe; that's by design, since CoreMIDI / AUv3 callbacks are
already single-threaded per port).

Touching anything in `core/midi/include/**/*ump*` triggers this
skill via `tools/scripts/skill_path_map.json`. When you add a new
UMP-aware backend (WinRT MIDI 2.0, ALSA UMP, iOS CoreMIDI 2.0),
delegate sysex7 reassembly to `UmpSysex7Reassembler` rather than
re-implementing the start / continue / end state machine inline —
the AUv3 and macOS CoreMIDI backends do exactly that, and any drift
between the two backends corrupts multi-packet sysex streams.

The reassembler's `feed_packet` is a function-pointer-callback
API so it stays RT-safe in the audio render block; the
`feed_collect` convenience wrapper allocates and is meant for
tests / cold paths only.

**Reassembly state is per-stream → per-UMP-group, not per-port.** UMP
SysEx7 streams from one endpoint can interleave across the 16 UMP
groups, so a backend that owns a *single* `UmpSysex7Reassembler` per
port will let a Start on group 1 reset/corrupt an in-flight stream on
group 0. Keep one reassembler per group (`std::array<…,16>` indexed by
`packet.group()`) — the WinRT MIDI 2.0 backend does this; mirror it in
any new UMP backend.

### UMP ↔ MIDI 1.0 conversion covers System messages (Type 0x1)

`ump_to_midi1_event` / `midi1_event_to_ump2` in
`core/midi/include/pulp/midi/ump_conversion.hpp` handle **System Real
Time and System Common** (UMP Type 0x1: clock `0xF8`, start/stop,
song-position `0xF2`, …) in addition to channel voice — system
messages encode as Type 0x1 (NOT Type 0x2 MIDI 1.0 Channel Voice,
which is malformed for them) and decode back to MIDI 1.0 short
messages. So `ump_to_midi1` flattening a UMP buffer yields
clock/transport events, not channel-voice-only — don't assume a
flattened buffer is note data. (SysEx Type 0x3 still routes through
`UmpSysex7Reassembler`, above; per-note expression still goes through
the MpeBuffer sidecar, not these converters.)

`ump_to_midi1_event` also covers MIDI 2.0 **poly key pressure (`0xA0`)** and
**channel pressure (`0xD0`)**, narrowing each 32-bit value the same way the
control-change case does. Both were absent until a host actually spoke MIDI
2.0 to an AU: channel pressure is the MPE *pressure* axis, so on a Type-0x4
stream it returned false and the axis silently disappeared — with the note-on
and CC74 timbre still arriving, which makes the symptom read as a tracker bug
rather than a missing conversion case. When adding a MIDI 2.0 status here,
check whether an MPE axis rides on it.

### MIDI 2.0 program change is not shaped like CC or pressure

In a MIDI 2.0 Channel Voice program change (status `0xC`) the program is
the **top byte of word 1** — not a 32-bit data value scaled down like CC
and pitch bend, and not a byte-2 index like a controller number. Word 0's
**low byte is an option-flag field**, not a controller/note slot; bit 0 is
Bank Valid. When it is set, word 1 also carries bank MSB (bits 15-8) and
bank LSB (bits 7-0), each in the low 7 bits of its byte. Copying the shape
of a neighbouring `case` in `ump_conversion.hpp` gets every one of those
wrong. `ump_program_change_fields()` is the pure decode — read it rather
than re-deriving the offsets.

A bank-valid program change has **no single-message MIDI 1.0 equivalent**:
it renders as three messages, CC 0 (bank MSB), CC 32 (bank LSB), then the
program change, in that order because a MIDI 1.0 receiver latches the bank
bytes and applies them on the following program change.
`ump_to_midi1_event` has one `MidiEvent&` out-parameter, so it emits the
program change only — the bank is reachable via
`ump_program_change_fields()`, and `ump_to_midi1()` emits the full
sequence. So **one UMP packet is not always one MIDI 1.0 event** when
flattening: a bank-valid program change yields three.

`ShortMessage` derives length from the status byte (`0xC0` → group 4 → 2
bytes), so a converted program change is 2 bytes and its third byte is not
part of the message. Assert `size()`, not just the bytes.

### UMP Session / Endpoint / VirtualEndpoint

Pulp exposes a Pulp-native UMP transport surface in
`core/midi/include/pulp/midi/`:

- `UmpEndpoint` (abstract) — id + direction (`can_receive` /
  `can_send`) + `send(UmpPacket)` + `set_receive_callback(...)`.
  Concrete subclasses are platform-specific (CoreMIDI 2.0 on
  macOS/iOS) or in-process (`VirtualUmpEndpoint`).
- `UmpSession` — one per app/plugin; owns the OS MIDI client and a
  registry of virtual endpoints. `enumerate_endpoints()` merges
  OS-discovered and virtual entries; `open_endpoint(id, &status)`
  returns a borrowed pointer (session owns lifetime).
- `VirtualUmpEndpoint` — purely in-process, loopback-optional,
  `send()` and `deliver()` counters. The only safe surface for
  headless tests because CoreMIDI 2.0 connections require a real
  MIDI Studio. `UmpSession::wire_virtual_loopback("from", "to")`
  threads two virtual endpoints together for round-trip fixtures.

When you add a new OS backend (WinRT MIDI 2.0, ALSA UMP), do NOT
write a parallel session abstraction — implement the
`OsBackendVTable` declared in `core/midi/src/ump_session_backend.hpp`
and expose an explicit platform registration anchor. On Apple,
`ump_session.cpp` calls that anchor so static-library linkers retain the
CoreMIDI translation unit. If no platform backend is available, the session reports
`os_backend_active() == false` and operates virtual-only (this is
exactly what the test target exercises everywhere).

Lifetime invariant: the Apple input-port block captures shared callback state,
not the endpoint's raw pointer. Endpoint teardown deactivates that state before
disposing the port, so a late callback cannot dereference a destroyed object.
`set_receive_callback()` is a control-thread API. The CoreMIDI delivery path
synchronizes and snapshots its `std::function`; it is thread-safe, but neither
lock-free nor guaranteed allocation-free. A callback that feeds audio work must
immediately publish the packet into its own bounded lock-free queue.

## Implementation note: where MpeVoiceTracker bodies live

`MpeVoiceTracker`'s method bodies live in
`core/midi/src/mpe_voice_tracker.cpp`, not inline in
`core/midi/include/pulp/midi/mpe_voice_tracker.hpp`. The header keeps the
class declaration + trivial inline getters; non-trivial methods (`process`,
`set_config`, `reset`, `add_note`, `remove_note`, etc.) link from the .cpp.

Practical effect: editing `MpeVoiceTracker` implementation bodies only
rebuilds the .cpp users. If you're adding a new method, put trivial
getters inline; put anything with branches/loops in the .cpp.

## What this skill does NOT cover

- MIDI 2.0 UMP native path — deferred. When it lands, `MpeBuffer` will have
  a lossless UMP round-trip and hosts with UMP transport will skip the 1.0
  decode step.
- VST3 / AU MPE routing — see "Format adapter coverage" above; the
  host-side adapters that emit `MpeBuffer` are tracked in the hosting
  plan, not here.
- Hosting MPE plugins (MPE output, dispatching MPE into a loaded
  plugin) — covered by the SignalGraph hosting work, not this skill.

## SysEx core storage and representation

UmpBuffer sorting retains arrival order at equal sample offsets using reserved scratch; reserve before limiting RT growth. UmpSysex7Reassembler reserve(N) resets partial streams and sets the per-group admission bound. Copies preserve prepared capacity; copy/move are non-RT operations, and moved-from instances require reserve before RT reuse. Its callbacks return UMP payload without MIDI1 F0/F7 framing.

RawMidiParserState.reserve_sysex(N) now sets a whole-message admission bound including F0/F7 and resets partial SysEx. Configure off RT; aggregate copies require their own reserve before RT reuse. The default remains64KiB, with F7 included and whole-message overflow rejection.

SysEx7 completion callbacks include zero-byte payloads: a completed message boundary must remain observable even when the UMP payload is empty. MIDI1 conversion must frame that callback explicitly.

For a raw SysEx dump already in memory, use `pulp/midi/sysex_dump.hpp`.
`SysexDumpView::parse` validates the complete file and returns borrowed frame
spans with source offsets. Keep the bytes alive and unchanged. The dump path
requires strict F0/F7 framing and rejects realtime bytes. The live transport
accumulator handles realtime interleaving and aborts before delivering frames.

## Exact parameter writes

Use `pulp/midi/parameter_write.hpp` for MIDI 1.0 RPN/NRPN writes with
integer values. `MidiParameterWrite::encode` checks the zero-based channel,
14-bit parameter and requested 7- or 14-bit data value. It produces ordered
Control Change bytes, leaves the parameter selected and reserves 0x3fff in
both families to match `RpnParser`. Send the sequence together on its channel
so a different parameter selection cannot interleave. The MPE configuration
and pitch-bend helpers use this encoder and retain their domain-specific ranges.
