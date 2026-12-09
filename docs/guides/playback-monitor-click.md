# Playback monitor click

Use `<pulp/playback/metronome.hpp>` in a playback callback. Compile the session's meter
and tempo maps on the control thread and retain them for every callback that
borrows them. Pass the compiled meter map in `ClickSchedule`. Its bar origins
and denominator beats determine accents and beat positions. The transport's
snapshot meter and `MasterTransport::set_meter()` serve other transport
consumers. A schedule without a meter map uses the fixed grid at tick zero.

## Count-in and monitor routing

1. Call `count_in_window(meter_map, tempo_map, start_tick, bars)` when starting
   playback. `start_tick` is the performance position. The window starts
   at the downbeat the requested number of bars before the bar containing
   `start_tick`. A mid-bar performance start includes that partial bar.
   Zero bars disables count-in.
2. Seek to the returned `start_tick`. Copy the returned half-open
   sample bounds into `ClickSchedule` for count-in-only monitoring. The host
   opens the performance audio and recording path at the end of pre-roll.
   Leave both schedule bounds unset for a continuous metronome.
3. Keep a `MonitorClickRenderer` for the monitor stream. Each callback uses the
   current `TransportSnapshot` after `SignalGraph` has produced program
   audio. The renderer adds a decaying tone on the selected zero-based
   channel. It carries the tail into consecutive callbacks and clears it
   on discontinuities or at the end of the count-in window. Call `reset()`
   when bypassing the renderer or reconnecting it to a monitor stream.

The monitor overlay goes downstream of all bounce, export and recording taps.
Bounce exclusion is structural and unproven until a session integration test
runs the live monitor and bounce through the same engine. Capture's existing
fixed-grid metronome retains its one-sample impulse.

## Host automation

On hosting platforms, call
`pulp::host::MonitorClickControls::register_in(store)` from
`<pulp/host/monitor_click_controls.hpp>` during control-thread setup. It
registers five automatable parameters in the owning `StateStore` and resolves
their read handles. Call `read()` once per callback, use the enable and route
values for live click, and latch the count-in bars when issuing a new play
command. The parameters default to click off and zero count-in bars. Output
channels are zero-based and bound to 0–63, count-in to 0–16 bars, and both
levels to 0–1. A route beyond the attached monitor's channels produces
silence from the overlay.

The standalone live-control transport operations currently address loop state.
A session owner must bind the click controls to its monitor callback before a
musician can reach them from live control. `pulp seq` has no live click flag,
and `pulp_timeline_render` renders program audio. A live MCP transport control
needs a registered session that owns these controls and the monitor route.

Forge disposition is **exempt**, owner **Playback**. This is a post-graph
device monitor overlay. The host supplies a transport snapshot and invokes
the overlay after its output graph, so there is no `CustomNodeType` to insert.
