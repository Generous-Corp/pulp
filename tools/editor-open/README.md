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

- Load time is measured after the probe loads every system library any Mach-O in the bundle links
  (`preloaded` in each run), as a host has them loaded already; both builds are treated the same.
- Each bundle's code-directory hash is pinned when the comparison starts, and a run refuses a
  bundle rebuilt or replaced at the same path.
- Editor creation, attach, window ordering and close each drain their own autorelease pool, as a
  host's event loop does, so a closed editor is not kept alive by the probe.
- Layers alive 400 ms after a reopen's close measure teardown latency and are reported; retention
  is the gated count after the final close, polled until it settles (at most 2 s).
- An editor that paints by setting CGImage layer contents counts those as CPU frames
  (`cpu_contents`) beside `drawRect:` draws, and its first non-blank image is first content.
- Presents are also judged per second over the interaction steps, since an editor that animates
  at vsync presents in proportion to how long a step lasts.
- `EDITOR_AB_FOOTPRINT_DETAIL=1` adds the graphics footprint split into dirty and reclaimable at
  each step's end (from `footprint`); the GPU pool flips between the two, so their sum is gated.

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
