# Playback monitor click

`pulp::host::TimelineMonitorSession` owns the live click controls, count-in
commands, transport and monitor voice. Include
`<pulp/host/timeline_monitor_session.hpp>` and prepare its
`TimelineGraphPlaybackBinding` for the same compiled program first. Compile the
project meter map on the control thread, then call `prepare(meter, channels,
transport_config)`. The binding must outlive the session. The session retains its
tempo map; recreate it when changing tempo or meter maps.

## Live output, recording and bounce

Call `process(program_output, input, &monitor)` from the live callback. The
session renders the graph once, copies program audio to the recording/bounce
output, then adds the click to the separate monitor buffer. The two outputs
must have disjoint storage; an aliased or partially overlapping pair is
refused before the transport advances. Their channel counts must match the
prepared session. A caller that only needs program audio omits `monitor`.

`render_timeline_offline` uses the same session processing path with no monitor
output. The shared-engine regression compares the live program tap, click-off
monitor audio, and an offline bounce. It also checks that the selected monitor
channel changes while the program tap stays identical. Capture's legacy
fixed-grid metronome retains its one-sample impulse.

## Host clock continuity

The session's optional `TempoSyncHostTime` comes from the configured tempo
source. It identifies a clock domain and an output-boundary time, not a media
callback. The session owns `MasterTransport`; the graph binding consumes its
accepted snapshot. Neither boundary supplies a separate authoritative callback
ID. `ProcessContext` sample timing downstream of that projection cannot prove
which input callbacks were omitted.

A missing or foreign token refuses transport without consuming queued transport
commands. A valid retry remains accepted. After a refusal, capture continues a
take only when the configured clock's rounded timestamp excludes even one
omitted frame. Two independently rounded timestamps have up to one microsecond
of relative error. At 768 kHz, a one-frame interval lasts about 1.302083
microseconds, so some valid retries remain ambiguous. Those retries preserve
transport behavior but skip a snapshot `block_index`: `CaptureEngine` cancels
the old take before applying queued Stop. If recording continues, subsequent
input starts a new take. A repeated snapshot identity also cancels the old take.

A confirmed callback gap reanchors musical sample projection to the source's
current beat, including recovery from a tempo-source error. It cannot reuse the
omitted frame's phase merely because that phase fits the timestamp rounding
allowance. Ordinary contiguous callbacks retain their accumulated sample clock.
This does not change capture commands, transport controls, or their bindings.

## Controls and count-in

The session registers five automatable values in `state()`. Bind it with
`pulp::inspect::make_control_timeline_monitor_executor` from
`<pulp/inspect/control_timeline_monitor_executor.hpp>` and install the returned
executor in `ControlInstalledHostConfig::host_executor`. This uses the same
store as the audio callback and the canonical state read and gesture executors.
Stop the host and drain its main-thread RPC before destroying the session.

| Parameter | Stable ID | Range | Default |
|---|---|---|---|
| Click enabled | `0x636c6b65` | 0 or 1 | 0 |
| Beat level | `0x636c6b6c` | 0–1 | 0.25 |
| Accent level | `0x636c6b61` | 0–1 | 0.5 |
| Output channel | `0x636c6b63` | 0–63 | 0 |
| Count-in bars | `0x636c6b62` | 0–16 | 0 |

`start(performance_tick)` latches the current count-in bars and queues a coherent
seek, play and window command. `stop()` queues a stop. A full 16-command queue
refuses a command; the callback consumes at most one per block. Count-in
requires looping to be disabled. The program tap stays silent during pre-roll
and opens at the performance boundary, including a boundary inside a callback.
The count-in expires after reaching that boundary. With click disabled, its
last tail ends there; with click enabled, the metronome continues.

The channel parameter keeps its stable 0–63 range. Before starting an enabled
click or count-in, the session checks that the selected channel exists in its
prepared output. A two-channel session refuses channels 2–63 without queuing a
seek or muting the program. The callback checks again: route automation can
invalidate a queued start or an active count-in. It reports
`ClickRenderStatus::kInvalidRoute`, clears any active count-in mute and preserves
program audio. Program-only processing without count-in ignores unused monitor
settings.

The meter map determines denominator beats and bar accents. Count-in bounds
retain their authored ticks when a host tempo differs from the document tempo.
Onsets and both window boundaries use the same host tick projection, without
converting a rounded document sample back to ticks. At 48 kHz, a performance
start at beat 1 in a 127 BPM document opens at host frame 24,000 under a 120 BPM
host. Discontinuities, stop, bypass and an unattached monitor clear the voice.

## Public control routes

The SDK provides these routes for applications that install the monitor
executor on their own timeline session. The broker fixture uses that
composition. Pulp Standalone uses its processor store.

Use `dev.pulp.state/read@1` to discover IDs and state generation, and
`dev.pulp.state/parameter-gesture@1` to update a normalized parameter. Both
operations target the enrolled session's registration. Gestures require the
canonical controller lease and grant; they return the applied state generation
and receipt ID. `start()` remains the session owner's transport command and
latches the count-in value already in its store.

- CLI: `pulp control call --instance <instance> dev.pulp.state/read@1 --params
  '{"include_catalog":true}' --grant <grant> --json`.
- MCP: `pulp_control_state_read` and `pulp_control_state_parameter_gesture`.
- Typed JavaScript: `createControlStateClient` from the installed
  `share/pulp/capability-control/state-client.mjs`. It forwards through the real
  CLI and returns canonical receipts.

The live broker fixture drives all three routes against one session and compares
state and audio observations. Removing its gesture dispatcher must produce a
failed durable receipt without changing the session state.

## Callback bounds

The scheduler admits at most 256 onsets across a callback's transport ranges
and performs at most 516 grid steps. Coincident beats each consume a slot.
It collects before delivery: a denser grid returns
`ClickRenderStatus::kOverloaded`, calls no visitor and writes no click audio.
`MonitorClickRenderer` also clears any carried tail on refusal. The owning
session reports this status separately while preserving program audio.
Capture reports `CaptureEventType::MetronomeOverloaded` and continues recording.

For direct use, `<pulp/playback/metronome.hpp>` exposes `ClickSchedule`,
`count_in_window`, `for_each_scheduled_click` and `MonitorClickRenderer`. A null
meter map selects the legacy fixed grid. Retain borrowed maps for every
callback that uses them. Existing `ClickSchedule::start` and `end` sample bounds
keep their document-sample semantics. Use `start_tick` and `end_tick` for
authored musical boundaries; each overrides the corresponding sample bound.
`count_in_window()` returns both representations. `click_tick_output_offset()`
projects a tick into a transport range, clamped to its frame boundaries.

Forge disposition is **exempt**, owner **host::TimelineMonitorSession**,
operation **process(program_output, input, monitor)**. The monitor is downstream
of the graph and program tap, so it is not a graph node. Its controls are
reachable through **dev.pulp.state/parameter-gesture@1** on the owning store.
The installed-SDK consumer compiles, links and renders through the public host
and playback headers using `find_package(Pulp COMPONENTS host)`.
