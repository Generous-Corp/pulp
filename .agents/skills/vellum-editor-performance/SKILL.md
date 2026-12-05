---
name: vellum-editor-performance
description: The performance contract for a plug-in editor built with Pulp and Vellum (`--ui vellum`, `pulp_add_vellum_editor_package`, a scripted Vellum editor). Load before writing or reviewing an editor's animation, meters, analysers, repaint or relayout calls, caches, focus or click handling, resize behaviour, or load-time packaging, and before claiming a Vellum editor is as fast as its Pulp-UI build. Covers frame-driven painting, a FrameClock that may be absent, idle-tick fallbacks, timers that must stop, one relayout per action, cache growth, first-click and first-responder rules, script prewarm, and how to measure with Perfetto, the REAPER A/B capture, the editor-open probe and an A/A noise floor, including the trap that fewer frames can mean a frozen animation.
---

# Vellum editor performance

A Vellum-mode editor must be at least as fast as the same product built with
Pulp's own UI, on every lower-is-better metric: editor open, first content,
main-thread time per input event, peak RSS, load time, and audio block p99
with the editor open. Frame counts (frames per interaction, idle frames) pass
differently: fewer frames is only a win when every animated part still moves
at least at the Pulp-UI build's rate, because a frozen meter also draws fewer
frames. The baseline is always the Pulp-UI build, never an earlier Vellum
release. Aim to beat it.

These rules come from porting shipped plug-ins (a spectrum EQ, a synth, a
neural amp player and the Forge apps) to Vellum. Each one was found as a
measured regression, not a guess. The author-facing summary is
[docs/guides/vellum-editor-performance.md](../../../docs/guides/vellum-editor-performance.md).

Related skills: `view-bridge` (editor lifecycle and the realtime UI
checklist), `trace-analysis` and `trace-sql` (reading a Perfetto trace),
`proxy-first-eval` (choosing what to measure), `daw-smoke` (the REAPER perf
capture), `audio-harness` (the audio side), `prove-before-showing`.

## Frames

**Paint from the frame driver, never from the request.** An ordinary repaint
request (`View::request_repaint()`, `setNeedsDisplay:`) marks the editor dirty,
and the host presents it from its next frame, at most once per refresh. Code
that paints, or waits for a drawable, inside the call that asked for the paint
turns one knob drag into dozens of full frames on the main thread. It also
re-enters: a host that paints inside the request recurses when a view requests
a repaint from its own `paint()`.

Hosts have deliberate exceptions, which are not the author's to copy. A view
in continuous-repaint mode composites every frame without damage. Pulp's own UI
host on macOS presents synchronously for its content-first open and for a host
resize before its first display-link tick (see the `view-bridge` skill). A
Vellum editor whose root returns `editor_defers_presentation()` true opens with
the host's layer showing and resumes presentation on a later idle tick. Measure
an editor's own frames outside those windows.

- Do: call `request_repaint()` (or the bounded `request_repaint(rect)`) and
  return.
- Don't: call a host's `paint()`, `present()` or a "paint now" helper from an
  input handler, a parameter listener, a timer, or `paint()` itself.
- Don't: acquire a drawable or present inside a mouse, key or resize handler.

**Sample processor data on the idle tick; repaint only when it moved.**
Meters, analyser bins and scopes are new data from the processor, not
motion. Read them on the editor's idle tick and call `request_repaint()` only
when the value changed or a decay is still visibly moving, the way
`pulp::vellum_audio::LevelMeter::sample()` does. They need no timer and no
clock subscription. Have the processor stop publishing while its output is
silent, so a stopped transport causes no publish-driven repaints (the idle
sampling and the host's publish-count check still run), but publish the
transition first: one silent frame (or an explicit reset) before going
quiet, or a meter or scope keeps showing the last non-zero value.

Treat `env.visuals` as optional. An `editor_factory` editor requests a frame
when a channel of its `VisualPort` publishes, but a host may supply no port,
and the format adapters' session supplies none for a processor that declares
no value channels or hands them out only under a reload lease
(`visit_value_channels()`). When the view has no port, reach processor data
through a `pulp::vellum::ViewProcessor` editor, which builds the view with the
processor in hand; its views get the idle tick through
`pulp::vellum::EditorIdleTarget`.

**`frame_clock()` can be null.** Time-driven motion that is not new data
(decay, easing, a playhead interpolated between transport reads, CSS or
widget animation driven by the clock) needs a clock, and a plug-in host may
not give the root view a `FrameClock`. Then clock subscribers never tick.
Nothing errors: the motion simply freezes. (`requestAnimationFrame` is not in
this group: the widget bridge queues its callback and requests a frame itself,
so it runs without a clock as long as the host draws requested frames.) Build
a clock-driven view so it works either way:

```cpp
class Decay final : public ::vellum::view::View {
public:
    ~Decay() override { release(); }

    // New data: jump up, then fall back over time.
    void kick(float level) {
        level_ = std::max(level_, level);
        request_repaint();
        subscribe_while_moving();
    }
    // The clock appeared, changed or went away: let go of the old one.
    void on_frame_clock_changed() override {
        release();
        subscribe_while_moving();
    }
    // Fallback when the host gives no clock: the root forwards the editor's
    // idle tick here with the time since the last tick.
    void idle_tick(float dt) {
        if (!frame_clock() && level_ > 0.0f) step(dt);
    }

    static constexpr float kFallPerSecond = 1.0f;   // level units per second

private:
    void subscribe_while_moving() {
        auto* clock = frame_clock();
        if (!clock || sub_id_ >= 0 || level_ <= 0.0f) return;
        clock_ = clock;
        clock_alive_ = clock->liveness_token();
        sub_id_ = clock->subscribe([this](float dt) { return step(dt); });
    }
    void release() {
        if (sub_id_ >= 0 && !clock_alive_.expired()) clock_->unsubscribe(sub_id_);
        clock_ = nullptr;
        clock_alive_.reset();
        sub_id_ = -1;
    }
    bool step(float dt) {
        level_ = std::max(0.0f, level_ - dt * kFallPerSecond);
        request_repaint();
        if (level_ > 0.0f) return true;   // still moving
        clock_ = nullptr;                 // returning false unsubscribes
        clock_alive_.reset();
        sub_id_ = -1;
        return false;
    }

    float level_ = 0.0f;
    ::vellum::view::FrameClock* clock_ = nullptr;
    std::weak_ptr<const void> clock_alive_;
    int sub_id_ = -1;
};

class MyEditorView final : public ::vellum::view::View {
public:
    // The editor calls the root view type's editor_idle() on every idle tick.
    // Measure dt here: the tick runs at the host's idle rate, not a fixed one.
    void editor_idle() {
        const auto now = std::chrono::steady_clock::now();
        const float dt = last_tick_ ? std::chrono::duration<float>(now - *last_tick_).count() : 0.0f;
        last_tick_ = now;
        decay_->idle_tick(dt);
    }

private:
    Decay* decay_ = nullptr;   // a child, set when the tree is built
    std::optional<std::chrono::steady_clock::time_point> last_tick_;
};
```

The subscription exists only while something moves: a settled view returns
`false` and the clock goes idle, and the next `kick()` subscribes again.
`on_frame_clock_changed()` also fires when the view detaches, so the old
clock is always released, and the liveness token keeps `release()` from
touching a clock that is already gone.

Which view gets the idle tick depends on the editor route. A
`pulp_add_vellum_editor_package` editor (what `pulp create --ui vellum`
generates) calls `editor_idle()` on the root view type only, so the root
forwards it. A `ViewEditorFactory` editor calls it on every view in the tree
that implements `pulp::vellum::EditorIdleTarget`. The idle tick runs at the
host's idle rate, not the display rate, so measure `dt` rather than assuming
one.

**Timers stop when idle.** Never drive animation from a private timer. A
timer started by a click must stop on the first tick that has no work left. A
timer whose stop condition reads "the frame clock has no subscribers" never
stops when there is no frame clock, and the editor then repaints at 60 Hz for
the rest of the session.

**One present per resize step.** During a live resize, a step records the new
size; the next refresh resizes the surfaces and paints once. Painting and
reconfiguring the swapchain inside each resize callback costs one or more full
frames per step. The first presented frame should already be at the final
editor size.

**One relayout request per user action.** A host can lay out and paint inside
each relayout request. Opening a sheet that clears ten rows, each requesting
its own relayout, costs ten layouts and paints inside one click. Batch the
state changes, then request once.

**Invalidate layout when state changes outside input.** Don't count on the
host laying the tree out again by itself. The Vellum editor lays out when the
editor resizes and when layout is invalidated, not on every frame the way
Pulp's own host relaid out, so code that relied on the eager relayout breaks
quietly. A product that changes a layout-affecting property (a minimum height,
a content size, a scroll extent) from `poll()`, an idle tick or any other path
that is not an input event must call `invalidate_layout()` on the view and
request a repaint. Otherwise the old layout can stay on screen: a preview
panel sized before its viewport was laid out sat visibly low.

**Coalesce drags.** Deliver held drag motion once per refresh with the latest
sample. Don't write framework state per pointer sample; see
`docs/guides/interaction-cost.md`.

## Input and focus

**Accept the first click in an inactive window.** A plug-in editor is an
instrument surface: the first press on a knob in a non-key window must reach
the knob, not only bring the window forward. Pulp UI's plug-in host views
answer YES to `acceptsFirstMouse:`, and a Vellum host view must match.

**Never take first responder on a non-text click.** A click on a knob must
leave the DAW's keyboard where it was. Take the keyboard only when a text
field (or a keyboard-navigable view) gains focus, and give it back to the view
that had it. Besides stealing the DAW's shortcuts, any first-responder change
makes AppKit initialize `NSTextInputContext`, which soft-links several hundred
system frameworks: about +24 MB resident on the first click in a host that had
not loaded them. Offer an input context only while a text field is focused.

## Open and load

**Prewarm a scripted editor's script.** A scripted editor's
`Processor::editor_prewarm()` returns the scripts and materialized documents
it evaluates on every open. Format adapters hand that to the installed
scheduler at instantiation, and parsing then happens on a background worker
instead of on the open path. The scheduler is a function pointer installed at
static initialization by the view layer (`pulp-format-view`, or the
`pulp-vellum` scripted editor factory). If the image never links that object,
a prewarm request is silently a no-op; it is also skipped when the environment
blocks editors (headless, CI) or `PULP_EDITOR_PREWARM=0`, and it runs once per
bundle per process. An editor that opens while its scripts are still compiling
waits for that compile. Check it in a trace of a cold process:
the prewarm span (`scripted_ui_prewarm` in Pulp's own UI) runs on a worker
thread before the editor opens, and the open's own `script_compile` time
drops. Comparing open times with and without `PULP_EDITOR_PREWARM=0` is a
hint only: a warm cache or a small script can hide the difference, so equal
times are inconclusive, not proof that prewarm never ran. A native C++ `View`
editor has no script and nothing to prewarm.

**Declare the editor background.** The host shows
`Processor::editor_background()` before the editor's first frame. With
`nullopt`, Pulp's own UI uses the root theme's `bg.primary`
(`format::resolve_editor_background()`, the `ViewBridge` path), while a Vellum
editor leaves its host at the default clear colour, `kEditorHostClearRgb`
(0x1E1E2E): `pulp::vellum::Editor` sets `PluginViewHost::Options::background_rgb`
only from a declared colour, and that option defaults to `kEditorHostClearRgb`
with no theme lookup. Whenever the root paints anything other than that default, return
the colour it paints, or every open flashes the wrong colour first.

**Keep the UI image small and lazy.** Load time and resident memory follow the
mapped images and their exports: dead-strip, hide inline and implementation
symbols, export a deliberate ABI, and load the editor's image at the first
editor open, so audio-only instances, scans and bounces load no UI code.
Verify with `host_lane_probe.sh`'s dyld census, not by reading CMake.

## Caches

**Bound what you put in caches.** Vellum's paragraph cache is process-wide,
capped (about 1,024 entries and an estimated 16 MiB), and keeps its entries
after the editor closes. Every distinct string at every distinct size is one
entry. Two product patterns fill it with entries that are never drawn again:
- a readout that formats a new string for every value (`-12.371 dB`) during a
  drag. Quantize readouts to the precision the label shows.
- font sizes that scale continuously with the window. Each live-resize step
  lays out every label at a new size. Snap scaled font sizes to steps.
Give any cache you own a byte budget and an eviction rule.

## Measuring

Measure the mechanism, not wall time (`proxy-first-eval`). Every row compares
the Pulp-UI build (A) against the Vellum build (B) on the same host, under the
same load, after an A/A run that sets the noise floor. B passes when it is at
or below A plus the floor.

| Question | Instrument |
|---|---|
| Open to first content, idle CPU, RSS, per-slice cost, with a noise floor and a verdict | `python3 tools/testing/daw-smoke/reaper_perf_capture.py --baseline trace=A_TRACE.clap,ship=A.clap --candidate trace=B_TRACE.clap,ship=B.clap --editor --recipe row10-editor-ab --runs 10 --out cmp.json` (`--build trace=...,ship=...` alone for the A/A control) (the `daw-smoke` skill) |
| Per-frame cost by stage, repaint requests and layout passes per frame | `python3 tools/scripts/trace_frame_cost.py --trace X.pftrace --frame plugin_editor_frame` |
| Why a frame or an open was slow | `pulp trace query` with the `trace-analysis` and `trace-sql` skills |
| What the host window showed during open: empty, background-only or framework-navy frames, size pops | `tools/editor-open/editor_open_oop_probe.sh` |
| Load, editor lifecycle, audio identity with the editor open, loaded images | `tools/editor-open/host_lane_probe.sh` |
| Audio unchanged | `pulp audio render` A and B, null residual against an A/A null (`audio-harness`) |

The `row10-editor-ab` verdict decides only its own metrics: editor CPU time
(cold and warm), idle CPU, steady RSS after open and at idle, bundle size,
frame p95 and open-to-first-present. A passing verdict says nothing about the
rest of the contract, so measure those separately against the same A/A floor:
main-thread time and presents per input event (`trace_frame_cost.py` over a
scripted interaction), load time and RSS after load (the same capture reports
its instantiate timing and RSS for every run, as data rather than verdict),
peak RSS (`/usr/bin/time -l`'s maximum resident set size for the host
process), and audio block p99 with the editor open and in use (a real-time
audio thread, as below).

Capture a trace by setting `PULP_TRACE_PATH` and `PULP_TRACE_SECONDS` on the
DAW or standalone process with a `pulp build --trace` bundle; see
`docs/guides/tracing.md`.

### Rules that keep the numbers honest

- **Open time is open-to-first-content.** Attach returning, or the first
  present of a background-only frame, is not "open". Use the
  `editor_attach_begin` to first `editor_first_present` interval, and confirm
  with the open probe that the first counted frame shows content.
- **Check that both sides emit the slices.** A slice one stack does not emit
  reads as INCONCLUSIVE or as a free win. Before trusting a row, confirm the
  start and end slices exist in A's trace and in B's.
- **Count presents and drawables inside input handlers.** Main-thread time per
  event is the symptom; a present or drawable acquisition inside a handler is
  the cause, and it should be zero.
- **Fewer frames can mean a frozen animation.** An idle editor that presents
  fewer frames than A, or none, may have an analyser, meter or playhead that
  stopped. Treat any idle "win" as missing animation until a test with live
  audio shows the animated element changing at A's rate (lit pixels, ticks per
  second, or frames that differ).
- **Prove the swapped binary loaded.** A DAW or AU registry can load the
  installed release instead of the bundle you built. Check the loaded image
  path (`lsof`, the probe's dyld census) on every run that swaps a binary.
- **Traced absolute times are inflated.** Compare traced numbers only traced A
  against traced B, with a traced A/A floor, as the recipe does for frame p95
  and open-to-first-present; never compare a traced time with an untraced one,
  and use traces to attribute cost.
- **Instrument with Perfetto first, cross-check with Apple's tools.** A tracing
  build is a different binary from the one that ships, so read its numbers only
  as deltas between equally traced A and B builds. Confirm a finding with
  `xctrace`, `vmmap`, `footprint` or `leaks` against the untraced build,
  attached to the running process by pid. Never let them launch it
  (`xctrace record --launch` and similar): the launched process gets a
  different environment, and the tool becomes its responsible process, which
  can raise privacy prompts the real host never shows.
- **Split memory into dirty and reclaimable.** A single footprint number mixes
  memory the editor keeps resident with memory the system can take back
  (purgeable caches, pages the allocator holds but has freed). Compare A and B
  on dirty memory, report reclaimable memory beside it, and treat a difference
  that is only reclaimable as no cost.
- **Hook the CPU path's presents too.** An editor drawing on the CPU path never
  takes a `CAMetalLayer` drawable; it presents by setting its layer's contents.
  A probe that counts only drawables reports zero presents for it, which reads
  as a perfect idle score. Count layer-contents updates as presents, and check
  the probe sees the presents a click produces before trusting a zero.
- **Wall time on a shared host is noise.** Report it; don't let it decide.
- **Hold a quiet window for timing verdicts, through a file, not messages.**
  Every A/B comparison that decides whether the Vellum build costs more than
  the Pulp-UI build is a timing verdict, not only the timed rows. Another
  agent's GPU or audio probes running during your runs move every timing
  metric. Before the first timed run, write the host's quiet-window
  flag file (`~/.config/pulp/QUIET-WINDOW`: owner, start, expected end in ISO
  time, reason); remove it after the last run; and check it between runs before
  starting your own. Messages announcing a window can arrive hours late; a file
  does not. A window long past its expected end is abandoned: warn, and do not
  wait on it forever.
- **Judge audio overruns on a real-time audio thread.** A probe that renders on
  a default-priority thread is preempted under load, and those overruns hit the
  Pulp-UI reference as often as the Vellum build. Render on a thread with a
  DAW-like real-time policy, and read an overrun as the editor's only when its
  CPU time, not its waiting time, grew.
- **Keep reopens out of AU overrun runs.** An AU editor keeps its frame driver
  running until its view leaves the window, so a script that closes and reopens
  the editor can stack drivers, and their cost lands on later steps. Measure
  overruns on a single open, or count live frame drivers after each close and
  treat a growing count as its own finding.
- **Check drawable sizes at the target scale.** At 2x, list the editor's
  `CAMetalLayer Display Drawable` surfaces with `vmmap -v <pid>` once it is
  idle after opening. Every drawable should be at the window's pixel size; a
  1x drawable next to 2x ones means the surfaces were configured before the
  view had a window and never resynced. A lower IOSurface total in that case
  is the bug, not a saving.
- **Pair every zero with a control.** Zero presents while idle is only a
  finding if the same instrument counts the presents a click produces.

## Pitfalls

- An editor that requests a repaint from `paint()` crashes a host that paints
  synchronously from the request. Request from the clock or idle tick instead.
- A "paint" category in a trace can include repaint-request self time. Count
  presents, not paint calls.
- A full-view invalidation per frame while idle means something requests
  repaints with nothing changed. Find the requester; don't hide it with
  partial repaint.
- A view created before it has a window sets up its surfaces at the layer's
  default scale. AppKit sends `viewDidChangeBackingProperties` on joining a
  window only when the effective scale changes, and a window that reports its
  own backing scale (as test and probe windows often do) may get none, so
  compare the window's scale with the surfaces' own scale when the view joins
  the window, not the layer's, which AppKit can update without telling you.
- A present committed in a Core Animation transaction into a window that is not
  yet visible can be lost, leaving the first visible frame blank or stale.
  Present again once the window is on screen rather than relying on the
  earlier commit.
- Off-screen windows can run at a different refresh rate than the display.
  Compare frame counts at the same rate, or as a ratio to A.
- With the editor open, realtime-paced audio from A and B can differ slightly
  because UI events land on different blocks. Audio identity is proven with
  the editor closed and offline; editor-open differences need an explanation,
  not a pass.
- Live-resize cost and hover cost are the hardest rows to match. Measure them
  explicitly at 1x and 2x, in CLAP, AU and VST3.
