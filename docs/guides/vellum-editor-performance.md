# Keeping a Vellum editor fast

A plug-in editor built with Pulp and Vellum should open, draw and respond at
least as fast as the same product built with Pulp's own UI, and use no more
memory. This guide lists the rules that keep it that way and how to check
them. Agents get the same contract, with measurement detail, from the
`vellum-editor-performance` skill.

The rules come from moving shipped plug-ins to Vellum. Each was found as a
measured regression against the Pulp-UI build.

## Drawing

- **Ask for a repaint; never paint on the spot.** Call `request_repaint()` and
  return. For an ordinary request the host draws on the next display
  refresh, at most once per refresh, and only if something changed. Hosts
  have exceptions that are not a pattern to copy: a view in continuous-repaint
  mode draws every frame; Pulp's own UI host on macOS presents synchronously
  for its content-first open and for a resize before its first refresh; and a
  Vellum editor whose root defers presentation resumes it on a later idle
  tick. Never call a paint or present
  helper from an input handler, a parameter listener, a timer or `paint()`
  itself. Painting inside the request turns a knob drag into dozens of full
  frames on the main thread, and a repaint requested from `paint()` can
  recurse until the host crashes.
- **Read meter and analyser data on the idle tick.** Sample it in the
  editor's idle tick and repaint only when the value moved, as
  `pulp::vellum_audio::LevelMeter::sample()` does. No timer or clock is
  needed. Stop publishing from the processor while its output is silent, so
  a stopped transport causes no publish-driven repaints (the idle sampling
  itself still runs), but publish one silent frame first, or the meter keeps
  showing the last level. Treat `env.visuals` as optional: a host may
  supply no visual port, so a view needs another route to its data.
- **Don't assume a frame clock.** Motion that isn't new data (decay, easing,
  clock-driven menu animation) needs a clock, and in a plug-in host
  `frame_clock()` can be null. (`requestAnimationFrame` asks for a frame
  itself, so it does not need one.) Then clock subscribers never run, and
  nothing reports it: the animation just stops. Subscribe in
  `on_frame_clock_changed()` when a clock exists and something is moving,
  and again when motion starts on a clock that already exists, return
  `false` from the subscriber once it settles, release the
  subscription when the clock changes or the view goes away, and otherwise
  advance from the editor's idle tick (`editor_idle()` on the root view,
  which forwards it to any animated children).
- **Stop timers when there is nothing to do.** Don't animate with a private
  timer. A timer that starts on a click must stop on the first tick with no
  work.
- **One frame per resize step.** Record the new size during a live resize and
  draw once at the next refresh. Open at the final size, so the first frame
  is not resized.
- **One relayout per user action.** Change all the state an action touches,
  then request one relayout. A host may lay out and draw inside every
  request.
- **Invalidate layout when state changes outside input.** The Vellum editor
  lays out when it resizes and when layout is invalidated, not on every
  frame. If `poll()`, an idle tick or any other non-input path changes
  something that affects layout (a minimum height, a content size, a scroll
  extent), call `invalidate_layout()` and request a repaint, or the old
  layout can stay on screen.
- **Keep drags cheap.** Use one update per refresh with the latest pointer
  position, and no framework state writes per pointer sample. See
  [Keeping a drag interaction cheap](interaction-cost.md).

## Clicks and the keyboard

- **The first click works.** A click on a control in a window that is not
  active must reach the control.
- **A knob click doesn't take the keyboard.** Take keyboard focus only when a
  text field, or a control that navigates by keyboard while it is open (such
  as an open combo box), is focused, and give it back afterwards. Taking it on every
  click steals the DAW's shortcuts. On macOS it also loads several hundred
  system frameworks on the first click, about 24 MB resident.

## Opening and loading

- **Prewarm scripts.** A scripted editor returns its scripts from
  `Processor::editor_prewarm()`. When the plug-in loads, the adapter hands
  them to a background worker, but only if the image links the view layer
  that installs the prewarm scheduler, the environment allows editors (not
  headless or CI), and `PULP_EDITOR_PREWARM` is not `0`. An editor that opens
  while its scripts are still compiling waits for that compile. Check that
  prewarm runs in a trace of a cold process: the prewarm work appears on a worker
  thread before the editor opens. Comparing open times with
  `PULP_EDITOR_PREWARM=0` is only a hint; equal times can come from a warm
  cache and prove nothing.
- **Declare the background.** The host shows
  `Processor::editor_background()` before the first frame. Without one, a
  Vellum editor's host shows its default clear colour (0x1E1E2E), not the
  theme's `bg.primary` that Pulp's own UI falls back to. If the root
  paints anything else, return that colour, so the open doesn't flash
  another.
- **Load UI code only when the editor opens.** Dead-strip, hide inline
  symbols, and keep the editor's code in an image that only an open editor
  loads. Audio-only instances, scans and bounces then pay nothing for it.

## Caches

Text layouts are cached per distinct string and size, across the process, and
stay after the editor closes. Keep the number of distinct strings and sizes
small:
- show readouts at the precision the label displays;
- scale font sizes in steps rather than continuously with the window size.

Give any cache you own a size limit.

## Checking it

Compare your Vellum build (B) with the same product's Pulp-UI build (A) on the
same machine, under the same load. Run A against A first to find the noise
floor; B passes a time or memory metric when it is at or below A plus that
floor. Frame counts pass differently: fewer frames counts only when every
animated part still moves at least at A's rate.

| What | How |
|---|---|
| Editor open, idle CPU, memory, with a verdict | `python3 tools/testing/daw-smoke/reaper_perf_capture.py --baseline trace=A_TRACE.clap,ship=A.clap --candidate trace=B_TRACE.clap,ship=B.clap --editor --recipe row10-editor-ab --runs 10 --out cmp.json` ([DAW smoke](daw-smoke.md)) |
| Cost per frame, repaints and layouts per frame | `python3 tools/scripts/trace_frame_cost.py` on a [Perfetto trace](tracing.md) |
| What the window showed while opening | `tools/editor-open/editor_open_oop_probe.sh` |
| Audio unchanged | `pulp audio render` both builds and null them against an A/A null |

Read the results with care:
- **Open time ends at the first frame with content**, not when attach
  returns or a background-only frame appears.
- **Fewer frames is not automatically a win.** An idle editor that draws less
  than A may have a frozen meter or analyser. Play audio and check that the
  animated parts move at A's rate.
- **Check which binary loaded.** A DAW can load the installed release instead
  of your build. Confirm the loaded path on every run.
- **Trust counts over times.** Presents, layouts and repaint requests per
  action are stable; wall times on a busy machine are not.

Related: [Partial Repaint](partial-repaint.md), [View Bridge](view-bridge.md),
[Editor host contract](editor-host-contract.md).
