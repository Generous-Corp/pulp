# editor-open tools

Host-side probes for what a plug-in editor does when a host opens, drives and closes it.

- `editor_open_oop_probe.mm`: the stages an AU editor shows when a host opens it out of process.
- `host_lane_probe.mm`: load, audio and editor lifecycle facts for a paired host-lane comparison.
- `editor_ab_probe.mm` and `editor_ab.py`: the editor A/B gate. See `editor_ab.py`'s docstring
  for the gates and `tools/editor-open/editor_ab_probe.mm` for the script ops.

## editor-ab

```sh
python3 tools/editor-open/editor_ab.py --a A.clap --b B.clap --format clap \
    --script editor.script --runs 10 --scales 1,2 --rt-audio --out-dir out --label product-clap
```

A is the reference build (the Pulp-UI build for a UI-stack change or a Vellum pin bump, pinned
main otherwise) and B the candidate. Runs interleave A and B; each gated metric must stay within
A's own run-to-run spread, and the behaviour gates each name the defect they catch. Use
`--rt-audio` for audio verdicts: it gives the audio thread the scheduling a DAW gives it, so host
load cannot read as a plug-in overrun.

What the comparison controls for, so a difference is the plug-in's and not the harness's:

- Load time is measured after the probe loads every system library any Mach-O in the bundle links,
  as a host has them loaded already; both builds are treated the same. Each run records what was
  meant to be preloaded, what the probe loaded (`preloaded`) and what failed (`preload_failed`).
  A run with a failed or missing preload makes the load-time row inconclusive, and a Mach-O whose
  links cannot be read stops the run.
- Every file in each bundle (executable, bundled libraries, resources) is hashed when the
  comparison starts. Each run checks the bundle again after any quiet-window wait and after the
  probe exits, and refuses a bundle rebuilt or replaced in between.
- Editor creation, attach, window ordering and close each drain their own autorelease pool, as a
  host's event loop does, so a closed editor is not kept alive by the probe.
- Layers alive 400 ms after a reopen's close measure teardown latency and are reported; retention
  is the gated count after the final close, polled until it settles (at most 2 s). Both count
  CAMetalLayers only, so an editor that draws on the CPU shows 0 in either. Runs saved before the
  final-close count existed keep the per-close growth gated when they are re-judged.
- An editor that paints by setting CGImage layer contents counts those as CPU frames
  (`cpu_contents`) beside `drawRect:` draws, and its first non-blank image is first content.
- Presents are judged per second over the interaction steps, since an editor that animates at
  vsync presents in proportion to how long a step lasts; the raw count is reported only.
- Interaction steps are the steps that ran an input op (click, drag, key, resize and the rest) or
  injected events, whatever their labels. Watch, idle, open, reopen and close steps are not
  interaction, so watch time and teardown cannot dilute or dominate those rows.
- A statistic over too small a sample is absent, not zero: a step with fewer than two frames has
  no frame interval and a step with no audio block has no audio CPU. A row observed on some runs
  and not others, or on one side only, is inconclusive.
- Frame time is the worst frame interval over the interaction steps A paints at cadence (in at
  least half its runs). A run with fewer than two screen updates in such a step showed one frame
  for the whole step, so its interval there is the step's duration (never less than A's median
  duration): starvation reads as slow on either side. B also fails a step it starves in at least
  two runs and 0.3 more of its runs than A; a single starved run is tolerated. Rule (1) compares
  against A's unstarved runs with the interquartile range as the floor, so one long A interval
  cannot open it; a floor over A's median reads INSENSITIVE, not pass. A step A paints in few runs
  is judged against the A runs that painted it; with fewer than three of those, a step B treats as
  an interaction and A does not, or a cadence step without an A duration, the row is inconclusive
  and names it. A definite failure stands even when another step cannot be judged. Limits: the
  rules compare medians, so a regression in a minority of runs is not seen and there is no tail
  check; a step A never paints is not judged; and INCONCLUSIVE is reached easily, by design.
- Audio with the editor in use is judged on steady audio only: the steps in which the script
  changes the audio are left out on each side's own timeline. Those are a recorded parameter
  change, or a step A's own runs do not reproduce (a mode or mix that is not a host parameter),
  plus the step on either side of each. A faster editor applies the same changes earlier, which a
  whole-render null reads as an audio difference. A per-step difference in when audio changes is
  not seen here, which is why overruns and render errors stay separate gates. Each steady step is
  judged on A's step bounds against B's frames inside B's own steady steps, so the tail of a
  change between two steps does not count. Two alignments are scored per step, each refined
  within 2 samples: the audio start (audio nothing scripted touches stays locked to it) and the
  first input event; the better one counts, and the residual is pooled over the steps so a
  dropout in one step still fails. The gate row records each run's event lag, chosen lag and
  shift.
- A MIDI-only plug-in (a CLAP with no audio output and at least one note output port) is
  measured by the MIDI it emits. Every input port receives note 60 on at block zero and every
  hundredth block, then off fifty blocks later, using its selected CLAP, MIDI 1.0, MPE or MIDI
  2.0 dialect. MPE uses a one-member lower zone. This stimulus does not require `--instrument`.
  `bus_layout` records the main audio channel counts, ordered `audio_inputs`/`audio_outputs`
  channel arrays, and note port counts. A and B must negotiate the same layout. The MIDI verdict
  also requires identical `midi_input_dialects` in port order. For MIDI-only layouts, all three
  audio-output gates are n/a. MIDI event counts compare the portion of the stimulus shared
  by both runs. Processing timing counts every completed probe call, including startup and
  transitions between steps. The overrun verdict requires matching thread scheduling policies
  and matching counter coverage. Saved receipts with only step counters compare against
  other step-only receipts.
  `midi_param_changes` records each scripted `set_param` as `[frame, id, value]`. Subsequent runs
  at the same scale replay those changes on the first reference run's sample clock. The probe
  accepts one `--midi-param-frame <frame>` per change in script order. A missed frame makes MIDI
  evidence incomplete. The state round-trip runs after the MIDI observation ends at final close.
  The run's `midi_out` contains `[frame, port, kind, payload...]` on a continuous sample clock
  beginning at the first processed block. Startup and transition events remain in that stream.
  Each step also contains its slice, with absolute `midi_begin_frame`/`midi_end_frame` bounds.
  Kinds are `note-on`/`note-off` (note ID, channel, key, velocity), `midi` (three bytes),
  `sysex` (all bytes), and `midi2` (four words). Payloads retain the output port and precision.
  `midi_complete=false` marks unsupported, malformed or over-capacity output, or failed renders;
  those records and missing stimulus or output observations make the MIDI gate inconclusive.
  Capture accepts up to 4096 events per block, 65536 bytes per SysEx event, and a 4 MiB per-run
  budget that accounts for each record and its stored payload.
  The MIDI gate reports the common sample interval. Short references contribute to the intervals
  they observed, and longer references can establish repeatable events later under shared stimulus.
  An incomplete or ambiguous timing window can make the verdict inconclusive. A definite failure
  in an earlier interval still fails the gate. A candidate whose counts fit only by combining
  intervals from different references is inconclusive when spanning receipts disagree with its totals.
  Repeatable events must match by port and full payload within one block of reference timing.
  Cropping an uncertain event keeps the original repeatable timing anchors. Each uncertain
  reference occurrence supplies one match within its own sample window; overlapping windows
  cannot share capacity. These matches must fit together in at least one reference stream.
  Consistent event order is checked across runs. Count ranges apply near unmatched reference
  events and stay local to each payload. MIDI-only AU (aumi) is not measured yet.
- `EDITOR_AB_FOOTPRINT_DETAIL=1` adds the graphics footprint split into dirty and reclaimable at
  each step's end (from `footprint`); the GPU pool flips between the two, so their sum is gated.
  Each run records whether the detail was requested and each step whether its reading succeeded.
  A requested reading that failed on any step makes the row inconclusive; a measured 0 is a value.

Copy `editor_ab.py` together with `quiet_window.py` if you run them from another directory.

## Quiet windows

Timing verdicts need a host that is not running other measurement batches, and messages between
agents arrive late. `quiet_window.py` keeps a host-wide flag file instead:

```sh
python3 tools/editor-open/quiet_window.py open --owner NAME --minutes 90 --reason "overrun verdict"
python3 tools/editor-open/quiet_window.py status
python3 tools/editor-open/quiet_window.py close --owner NAME
```

The flag is `$PULP_QUIET_WINDOW`, else `~/.config/pulp/QUIET-WINDOW` (a shared host can make that
a symlink to one location). While it exists, `editor_ab.py` waits before each probe run unless
the window is its own (`--owner`, or `EDITOR_AB_OWNER`). Open the window before the first timed
run and close it after the last one. A window more than 30 minutes past its expected end counts as
abandoned, and waiters proceed with a warning.

## Windows CLAP editor smoke

Build `pulp-editor-ab-probe` and, with tests enabled, `pulp-editor-ab-fixture` on Windows.
Run `ctest --test-dir build -C Release -R '^editor-ab-win-' --output-on-failure` from a Windows
desktop session. The native test loads the fixture by path and exercises each metric through a
real child HWND. Its planted faults deliberately exceed the smoke thresholds.

Use `editor_ab.py win32`. The probe opens the first CLAP descriptor in an off-screen HWND,
sends 32 mouse moves once first content is reported, closes, reopens, then closes again. It reports
elapsed time through synchronous event dispatch, time to first content on both opens,
synchronous hide and destroy time, and peak process working set in bytes. If either hide
fails, the probe tears down the editor and exits without a receipt.

```powershell
python tools/editor-open/editor_ab.py win32 --probe pulp-editor-ab-probe.exe --a A.clap --b B.clap --runs 12 --out windows-runs.json --control editor_open_to_content_ms=slow-open.clap --control reopen_to_content_ms=slow-reopen.clap --control close_ms=slow-close.clap --control main_ms_per_event=slow-input.clap --control max_rss_mb=extra-rss.clap
python tools/editor-open/editor_ab.py win32 --evaluate windows-runs.json
```

Controls are copies of the editor build with one fault each, at the relevant threshold.
The judge compares fresh A, A' and B processes in rotating order and hashes the supplied
binaries before and after collection. On Windows it holds read-only sharing handles for the
probe, A, B and controls from before hashing through publication, denying writes and replacement.
Digest entries are sorted so identical observations serialize to identical JSON bytes.
Use fixed dependencies alongside each binary. Supply
the same binary as A and B to exercise the A/A collection path. Choose an output file separate
from the probe and all plug-ins. Replay reads the saved file without writing it.

The metric budget is 8 ms for each open, 5 ms for each close, 16 MiB for RSS, and the larger of
0.2 ms and 10% of median A for event
time. Each metric reports the signed median of paired A' minus A as `aa_offset` and the
interquartile range as `aa_iqr`. An absolute offset above the budget makes the metric
`INSENSITIVE`. An offset equal to the budget is allowed. The IQR must be at or below both the
budget and median A.
Collection saves decimals as exact JSON numbers for replay. The judge uses these values exactly
when scoring metrics. The JSON report rounds metric values for display and emits `null` for
diagnostics outside the finite floating-point range.

The regression limit is the larger of twice the paired IQR and the metric budget. A sensitive
metric passes only when B minus the slower of A and A' is below that limit in every retained
block. The control must reach or exceed that limit against the slower reference in at least 90%
of at least ten retained blocks. A missing control observation counts as a miss. Failing the
control requirement makes the metric `INSENSITIVE`. The `close_ms` control records both
closes. The report shows their scores under `close_ms.phases`. Either close can fail the
metric, and both must be sensitive for it to pass. Calibration runs around each A/A/B group.
Groups with over 5% drift are discarded before their receipts are checked.
UTM runs also need an independently verified quiet host and guest.

Editors supply first-content and renderer evidence through the optional host extension in
[editor_ab_content.h](editor_ab_content.h). CPU paths report their actual raster backend.
GPU paths report the backend and adapter of the device that submitted the frame, including
whether it used WARP, other software, or hardware. A missing receipt, render-path switch,
or different path or editor geometry across runs refuses comparison. The probe records the
validated CLAP descriptor ID as `clap_id`. It captures the ID after initialization, when it
checks the match against the factory request. Every retained A, A', B, and control observation
must declare `format: clap` and report the same nonempty ID. A software adapter verdict covers
the fallback path.
Observations outside this smoke include display present
pacing, frame intervals, GPU memory, DPI transitions, audio, and time spent painting outside
the input handler.

## macOS soak checks

Run these commands from a foreground child of a cmux shell on m5. The probe keeps
its editor windows off-screen, and the driver records one receipt per cycle.
Each invocation creates a fresh subdirectory under `--out-dir`; `receipt_dir`
in the verdict identifies it. Earlier receipts cannot fill a missing cycle.
The verdict also records `requested_cycles` and start/end timestamps.
A passing driver run alone does not establish an exact SDK pin, paired A/B
acceptance, or the required three-day soak.

```sh
python3 tools/editor-open/editor_endurance.py \
  --probe build/tools/editor-open/pulp-editor-ab-probe \
  --plugin /path/to/Spectr.clap --cycles 200 \
  --leaks-command 'leaks --atExit -- {probe}' \
  --verdict soak/spectr-editor-endurance.json
python3 tools/editor-open/format_validation.py \
  --verdict soak/format-start.json /path/to/Spectr.clap /path/to/Meru.clap
# Repeat format_validation.py at the end of the soak, writing soak/format-end.json.
```

The endurance verdict passes only with no probe crash, no new DiagnosticReports
`.ips` file, an RSS slope below 1 MB/h after cycle one, and clean `leaks` output.
Format validation uses `clap-validator`, `auval`, or `pluginval` according to the
bundle suffix. Supply `--auval-id` for an AU component.
