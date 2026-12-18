---
name: daw-smoke
description: Real-DAW (REAPER) functional smoke for reload/editor/format-adapter changes — opt-in, scoped, headless-safe, zero-pollution
---

# daw-smoke — functional reload/editor verification in a real DAW (REAPER)

Use this when you need proof that a **reload / editor / format-adapter** behavior
actually works **inside a host**, beyond what `auval` / `pluginval` /
`clap-validator` give (those prove scan+load, not functional behavior).

Harness: `tools/testing/daw-smoke/reaper_smoke.py` (+ `insert_and_float.lua` and
`sequence_loop_seek.lua`). The scraper + mode dispatch are unit-tested with no
REAPER in `tools/testing/daw-smoke/test_reaper_smoke.py`.
Full rules: `docs/guides/daw-smoke.md`. CLAUDE.md has the one-paragraph policy.

## Modes (`--mode`, default `reload`)

### Windows editor acceptance packet

The Python harness is macOS-only: its portable scan keys and window automation
use macOS paths and System Events. For an operator-dispatched Windows REAPER
run, use `tools/testing/daw-smoke/windows/windows_editor_smoke.ps1`. It stages
one exact VST3 or CLAP artifact, inserts a format-qualified FX, requires the
portable REAPER scan cache to contain that plugin before accepting a verdict,
and captures the interactive editor (plus an optional right-click context
menu) to an evidence receipt. It returns **INCONCLUSIVE**, never PASS, when
the cache/status handshake or interactive desktop is unavailable. The packet's
README specifies separate `pulp audio render`/null and dev-only Perfetto
companion gates; screenshots alone do not prove audio or performance.

The Windows harness must launch REAPER with a complete copied resource profile,
not an empty portable directory. Copy the operator's profile into the private
run directory, retain the license only there, and remove stale
`reaper-vstplugins*`/`reaper-clap*` caches before scanning. A partial profile can
stall before Lua dispatch, while stale caches can resolve an older backup bundle;
the harness treats either condition as inconclusive and keeps the user's live
REAPER session untouched.

- **`reload`** — the original flow. Seed watched DSP variant A, insert+float the
  FX, copy variant B over the watched path, scrape `swapped DSP` / `reload
  rejected`.
- **`live-plugin-swap`** — a live plugin-INSTANCE swap inside a Pulp host that
  hosts another plugin in a `SignalGraph`. Insert+float the host FX, write a swap
  request to `--watched-swap-request`, then scrape `[live-swap] committed` (PASS)
  vs `live plugin swap refused` (FAIL). The success marker is NOT logged by the
  core swap path — `SignalGraph::prepare_swap` logs ONLY refusals. The host plugin
  must emit `[live-swap] committed` itself from its
  `NodeLiveSwapPolicy::on_instance_swapped` observer (that is the seam the smoke
  scrapes and the headless test exercises). The DAW-free, CI-runnable mirror is
  `test/test_signal_graph_live_swap_continuity.cpp`, which drives the same
  stage + `prepare_swap` commit through `process()` and asserts sample continuity
  (no dropout/xrun) across the swap block for every hosted format (VST3/AU/CLAP/
  LV2). Use the REAPER mode as the local-only in-host confirmation.
- **`sequence-loop-seek`** — set a loop region on the REAPER timeline, play, and
  perform scripted seeks (into/out of the loop and across the wrap) against a
  plugin that embeds a sequence. `sequence_loop_seek.lua` drives the transport
  via a deferred pump (`GetSet_LoopTimeRange` + `GetSetRepeat` + `OnPlayButton` +
  `SetEditCurPos` seeks), handshaking `FX_SHOWN`→`SEEKS_DONE` through the status
  file. The plugin emits per-block markers `[seq-loop] blk host_qn=.. seq_qn=..
  active=.. jump=.. dropout=..`; the scraper (`analyze_seq_loop_log`) asserts the
  sequence read position TRACKED the host playhead within `--pos-tolerance-qn` on
  every block — a free-running counter that ignores the host jump is caught as
  drift → FAIL. PASS requires >=1 wrap AND >=1 seek, note activity, and no
  dropout; otherwise INCONCLUSIVE (a SKIP/INCONCLUSIVE is never a PASS). This is
  the **harness half of Phase-2 DoD Proof #2** — the full proof also needs the
  embedded-sequence plugin (Gate-5/6) and a real REAPER run. The scraper is
  unit-tested with synthetic logs (incl. a negative drift/dropout case), so the
  parse logic is proven without REAPER.
- **`editor-open`** — insert the plugin, open its editor, confirm it rendered. For a
  product whose editor *is* the product, neither a hot-swap nor a transport scenario
  applies; the only question is whether it loads in a real host and draws. This is
  precisely the check the format validators cannot make: `auval` and `clap-validator`
  prove a plugin scans and instantiates, never that its window comes up. After
  `FX_SHOWN` it waits before tearing down, because an editor that opens and *then*
  throws reports itself in the seconds after the window appears.
- **`editor-build`** — generate a patch from *inside* the host. `editor-open` proves
  the window comes up; it does not prove the product behind it works. The generator is
  spawned by the plugin, and an editor that draws perfectly can still fail to reach it
  — the standalone once did exactly that, because an app launched from Finder inherits
  no PATH. Nothing short of triggering a real build inside the host tests that path.
  The trigger is a **file** the shell reads (`FORGE_MODULAR_TEST_PROMPT`), *not*
  synthetic clicks — see the gotcha below. The verdict is the generator's own success
  line plus the file it names, scraped from the plugin's log; never "the click
  appeared to land."
- **`keyboard-routing`** — press keys AT a focused plugin editor and ask the HOST
  what it received. Keyboard routing has two halves, and only one of them can be
  tested from inside the plugin: that the editor consumes its own shortcuts. The
  half that breaks is the other one — an editor that also swallows the keys it
  did NOT handle looks identical from every vantage point in the plugin, and the
  first report is a musician saying the spacebar stopped working. `keyboard_routing.lua`
  journals `GetPlayState` + `Undo_CanUndo2` to `PULP_DAW_SMOKE_JOURNAL` on a
  defer pump, so the verdict is the HOST's own state: Space at a focused editor
  must start the transport and a second Space must stop it, and a ⌘Z the editor
  owns must NOT move REAPER's undo history. Refuses to post a synthetic key until
  `_reaper_editor_is_front` proves REAPER is the frontmost process AND its front
  window is the plugin editor — a global key event posted at a guess lands in
  somebody else's terminal on a shared machine. A macOS Accessibility refusal is
  a SKIP with that reason, never a PASS. Its decision logic is unit-tested
  against a synthetic journal (including the swallowed-Space FAIL), so the
  scoring is proven without REAPER. The DAW-free mirrors are
  `test/test_plugin_key_routing.cpp` (the shared policy) and the
  `[host-forward]` case in `test_plugin_view_host_key_focus.mm` (the real
  `PulpPluginView` seam, counting what reaches the host view).
- **`gpu-fault`** — GPU-audio continuity at the DAW boundary (WP-h1). Loads the
  test-only GPU fault-continuity plug-in (`examples/gpu-fault-continuity`, built
  with `-DPULP_GPU_AUDIO_FAULT_HOOKS=ON`) on its shared-I/O path, floats its
  editor, and renders the track ONLINE (realtime; set through the project
  file) while the plug-in fires one `--gpu-fault` at `--fault-at-sample`.
  - Audio faults are applied to this instance's running provider by a
    test-only Dawn proc-table interposer (`#error` unless
    `PULP_GPU_FAULT_TEST_ONLY`). The faults are `force_loss_*`,
    `delay_completion`, `worker_stall` (formerly `hang`) and
    `missing_completion`.
  - `render_force_loss` loses the EDITOR's render device; a REAPER crash there
    is a FAIL finding.
  - `positive_control` is the positive control (fires, faults nothing).
  - PASS needs three nulls across the fault window: the plug-in capture,
    REAPER's realtime render (`realtime.wav`, primary), and an offline bounce
    of the reopened project (cross-check only). It also needs the v2 capture's
    per-block delivery counters to show a GPU share of at least 90% over the
    96 quanta before the fault, a prompt fallback takeover, a frozen GPU after
    a loss, and zero silence.
  - `--planted no_fallback|fallback_misaligned|fallback_stale` must FAIL;
    `--gpu-off` must be INCONCLUSIVE; `--stimulus internal` keeps any host
    input out of the capture.
  - A live run on a host whose preflight is not quiet is INCONCLUSIVE
    (`host_not_quiet`) and never upgraded. The realtime render needs
    `realtime_render.json` provenance: a realtime-length span, and bytes
    different from the bounce.
  - The plug-in's captured input must be the expected stimulus over the whole
    run (silence while stopped), or the verifier refuses the receipt. So no
    host or microphone audio can be in `capture.bin`.
  - Only `tools/validation/verify_gpu_audio_daw_continuity_receipt.py` accepts
    the receipt. It re-derives everything from digest-bound artifacts and
    binds the run by nonce, pid and claim.
  - A fault delivered by the request file (`in_process_file`) is not control-op
    evidence.
  - `--dry-run` needs no REAPER.
- **Real-host gpu-fault matrix (WP-K)**: the same plug-in in Logic and
  GarageBand (AU, including out-of-process AUHostingService), Bitwig and
  REAPER. Logic/GarageBand/Bitwig are driven step by step by
  `real_host_smoke.py`; `reaper_smoke.py` drives REAPER, then
  `real_host_smoke.py wrap-reaper` converts its verified v1 run to v2.
  `gpu_fault_receipts.py` owns v2 receipt construction for both paths;
  keep the GUI lifecycle and receipt logic separate when changing either.
  - Order: `preflight`, `install-au`, `snapshot-prefs`, `stage`, `launch`,
    `await-claim`, `realtime-begin`/`realtime-end`, `collect`, then `revert`.
    `preflight` refuses a running DAW, a locked console (`IOConsoleLocked`), an
    active rendezvous or an unreverted run. `revert` refuses while the host
    process is alive.
  - A sandboxed AU gets no env vars from the harness and cannot read
    `~/Library/Containers`, so `stage` writes the rendezvous at
    `~/Library/Application Support/Pulp/gpu-fault-continuity/active.json`
    (nonce, expiry of at most 1 h, `O_EXCL`). The plug-in claims it and emits a
    `host_process` event; the driver deletes it after checking the nonce.
  - Projects come only from `real_host_templates.json` (No Input, monitoring
    OFF, fingerprinted). Never open or save a user project; use throwaway
    copies in a temp dir.
  - Never record-arm a template track. Logic refuses to arm a No Input track
    ("No input source selected!"), so a `live` template is an unarmed track
    with no audio region, playing the plug-in's internal stimulus. The AX
    snapshot given to `collect` must carry a `track` object; an armed track,
    monitoring on or a real input is refused by `collect` and the v2 verifier.
  - Save a template with the `save-as-plan` steps (Cmd-Shift-S, then
    Cmd-Shift-G in the sheet, with the host briefly in front). Pressing File >
    Save As by accessibility does not open Logic's save sheet.
  - Launching Logic rewrites its preferences, so `snapshot-prefs` exports
    `com.apple.logic10` (GarageBand: `com.apple.garageband10`) and `launch`
    refuses without it. `revert` restores the domain, deleting keys the run
    added because `defaults import` only merges, and stays unreverted unless a
    fresh export matches the saved one. Logic's launch also rewrites
    `~/Music/Audio Music Apps/Databases`, which is expected.
  - In a REAPER run the host render deviates exactly the declared PDC (1536)
    earlier than the plug-in capture, not the status `latency_samples` (1024,
    the GPU lead alone). The v2 verifier requires that offset at both ends of
    the deviation. `wrap-reaper` re-reads a v1 REAPER run as a v2 receipt.
  - A busy host voids a planted negative only when the deviation lacks the
    defect's own onset and span (`quiet_host_exempt`). Rerun `gpu_off` on
    `--gpu-fault positive_control`; on a fault row the pairing is a mismatch.
  - Only `tools/validation/verify_gpu_audio_daw_continuity_receipt_v2.py`
    accepts a real-host receipt (built by `gpu_fault_hosts.py`). It needs all
    six binding conjuncts: an unbound run is INCONCLUSIVE and a wrong DAW is
    FAIL. GarageBand is capped at `pass_plugin_capture_only`, and rows matching
    `KNOWN_DEFECTS` are excluded unless the fix is an ancestor of the code
    under test.
- All modes share the same REAPER lifecycle (`ReaperSession`): fresh portable
  dir, temp scan path, pre-warm scan, scripted insert+float, guaranteed teardown.
  They differ only in what they SEED, the TRIGGER they fire once the FX is shown,
  and how they VERIFY the captured log. Add a mode by writing seed/trigger/verify
  around `ReaperSession`, not by duplicating the launch plumbing.

## Performance capture (`reaper_perf_capture.py`)

A separate CLI over the same `ReaperSession`: before/after numbers for plug-in
startup and editor cost in REAPER, with a built-in A/A noise floor. It is the
shared harness for any "did this change make the plug-in cheaper or dearer?"
question (the runtime-environment guard, the Pulp-UI vs Vellum-UI editor A/B).
Extend it with `--slice-groups`/`--add-slice`/`--expect`; do not fork it.

```bash
# A/A control: one build run as both sides, interleaved. Prints the noise floor.
python3 tools/testing/daw-smoke/reaper_perf_capture.py \
  --build trace=build-trace/CLAP/PulpGain.clap,ship=build/CLAP/PulpGain.clap \
  --runs 10 --out aa.json
# Compare: a delta flags only above the A/A floor.
python3 tools/testing/daw-smoke/reaper_perf_capture.py \
  --baseline trace=OLD_ON.clap,ship=OLD_OFF.clap \
  --candidate trace=NEW_ON.clap,ship=NEW_OFF.clap --editor --runs 10 --out cmp.json
```

What to know before trusting a number:
- **Two bundles per build.** Tracing is compiled out of a shipping build, so the
  `PULP_TRACING=ON` bundle (`pulp build --trace`, or the `trace` SDK profile)
  gives slice counts and totals, and the shipping OFF bundle of the SAME SDK ref
  gives idle CPU, RSS and size. The pair is refused when the two
  `pulp-build-info.json` SDK refs differ or a tree was dirty; a bare path is
  classified by its Perfetto symbol count. The ON-vs-OFF difference is reported
  as `observer_effect`.
- **The scenario.** cold = first instance in a fresh REAPER process and
  profile; warm = a second instance inserted while the first stays alive (so the
  trace session is not restarted: removing the last instance detaches tracing
  and writes the file early). Then an idle window (default 30 s) measured from
  the OS with `proc_pid_rusage`, then the trace auto-flushes
  (`PULP_TRACE_SECONDS`, set only on the scripted launch, never the pre-warm).
  Each round also launches REAPER with no plug-in; `net_of_empty_reaper`
  subtracts it. REAPER alone costs on the order of 150 ms of CPU per second
  with its audio device open, which swamps a plug-in's own idle cost in the raw
  number.
- **Wall vs CPU.** Slice times are wall clock: a macOS in-process trace carries
  no thread CPU time, so there is no per-slice CPU. Process CPU is from the OS.
  `*_wall_ms` (REAPER's own timing of the insert and show calls) is reported,
  labelled noisy, and never decides.
- **The gate recipe is pinned; use it.** For the row-10 Pulp-UI vs Vellum-UI
  editor A/B run `--recipe row10-editor-ab --runs 10`: alpha 0.01, the editor
  on, the plan's editor-frame manifest expected (`editor_attach_begin`,
  `editor_first_present`, `plugin_editor_frame`, `gpu_present`, `gpu_submit`),
  and a pre-registered `--decide` list: editor-open and idle CPU, RSS after
  the editor and at idle, bundle size, frame p95, and the cold and warm
  `editor_open_to_first_present` interval, the user-visible editor-open
  latency both stacks can be measured on. `editor_first_frame` and
  `editor_first_frame_settle` are Pulp-UI-only diagnostics: reported, never
  expected or deciding, and left out of the recipe's event-driven
  determinism gate. The quality check reads `--repaint-slice` (default
  `view_repaint_request`; both stacks must emit it) and that slice is always
  protected; under an override the legacy repaint markers and the
  frame-derived `trace.frames.repaint_frames.count` are reported but not
  quality, and `gpu_present` stays protected. The interval is pinned: a
  `--slice-groups` file that redefines its endpoints is refused. Other per-slice presence changes are allowed, because the two
  stacks emit different slices. The recipe and `recipe.met` are recorded in
  the JSON; fewer than 10 rounds is not a gate result.
- **Use N=20 when the A/A shows outliers** (operator sign-off guidance; the
  CLI does not enforce it). If the recipe's A/A on the gate
  host shows outlier runs (`tail_runs` > 0 or a wide spread on any
  deciding metric), run the A/B at `--runs 20`.
- **`tail_runs` >= 2 on a deciding metric means rerun before sign-off.** A
  distribution-free test cannot flag 3 bad runs in 10 (p >= 0.105), so the
  verdict can read within_noise while two or three runs regressed. The JSON
  reports `tail_runs` per metric; two or more on a deciding metric is a
  rerun, not a pass.
- **Instant-pair intervals.** `editor_attach_begin` and `editor_first_present`
  are INSTANT events (category `render`), not duration slices. A group's
  `intervals` (or `--interval NAME:START->END`) measures from each start
  instant to the first end instant after it and before the next start, per
  scenario by the start's time, and compares it like any timing metric
  (`trace.<scenario>.interval.<name>.total_ms`). A start with no matching end
  is not measured, never zero, and a deciding metric no round measured makes
  the verdict INCONCLUSIVE. Only required intervals gate a launch: the
  recipe's, in both cold and warm (an unsplit trace is INCONCLUSIVE), and
  each `--interval`, session-wide. The default group interval is reported
  but never required, so a startup A/A without `--editor` or a plain saved
  trace is not blocked by it. Both endpoints must be different instants.
- **Permutation tests, no noise model.** The shift test is a permutation test
  of the Hodges-Lehmann median difference (the median of all C-minus-B
  differences; the difference of two medians had half the power), exact when
  C(nB+nC, nB) <= 5000 and otherwise seeded Monte Carlo with sequential
  stopping. Holm-Bonferroni runs across the deciding metrics. The relabelling
  count is sized so alpha/m is resolvable; when it cannot be (5 + 5 runs gives
  252 relabellings, too coarse for alpha 0.01 over 7 metrics) the verdict is
  INCONCLUSIVE and says why. Seeded rates under the recipe at N=10 (1,000
  trials each): false regression 0.1-0.8% and inconclusive 1.1-1.9% for
  Gaussian, t(3), lognormal and 10%-outlier noise; power for +3 sigma (sigma =
  1.4826*MAD of the noise) 95%, 73%, 47%, 36%. The Gaussian-table version it
  replaced went inconclusive 15-71% of the time on the heavy-tailed shapes.
- **Only the shift family exits 1.** Spread (sigma(C)/sigma(B) of
  median-centred runs) and tail (candidate runs above max(B) + 3 sigma) are
  permutation tests too, but they only make the verdict INCONCLUSIVE. A
  distribution-free tail test cannot see 3 tail runs out of 10 + 10:
  C(10,3)/C(20,3) = 0.105 under any exchangeable test, so `tail_runs` reports
  it and 5 or more are needed to flag. sigma is 1.4826*MAD, with range/d2(n)
  standing in only when MAD is 0 (ties), floored by the metric's resolution.
- **Counts use exact rules.** An event-driven count flags when it leaves the
  baseline's min..max, a timer-driven one (frames, paints) only beyond one
  step. Timing, memory and size need 5 runs a side (`--min-runs` is clamped
  up to 5 with a warning), counts need 3; a 3-run capture is counts-only:
  run it with `--decide 'trace.*.count'`.
- **Quality and expected slices are never waived.** `--allow-presence-change`
  and `--decide` scope ordinary slices only. A quality slice (`gpu_present`,
  `view_repaint_request`, the frame span) or an expected slice that vanished
  is a FAIL when expected and INCONCLUSIVE ("not measured on one side")
  otherwise; with the editor up a repaint or frame count of zero is not
  measured, never a zero-cost pass.
- **Requested but not measured never exits 0.** A slice that vanished from a
  majority of the baseline's rounds is a FAIL (`presence_changed`; a vanished
  slice is not an improvement); one present in only a minority of rounds, or
  one that appeared without being expected, is INCONCLUSIVE.
  `--allow-presence-change GLOB` and `--decide` scope presence too. A deciding
  metric with one side missing or too few runs, an editor requested on a
  locked display, an unverifiable expectation, an idle window the cap cut
  short, spread or tail growth, or a leftover REAPER, is INCONCLUSIVE (exit 3).
  A truncated trace's round is inconclusive, never a determinism failure.
  Usage errors exit 1, never 2 (2 is SKIP).
- **Quality before speed.** An expected slice that is absent is a FAIL (an
  instrumentation gap, not a speedup); defaults expect the format's lifecycle
  spans in the session and in both scenarios, `--no-default-expect` drops them (Vellum-UI editors
  emit a different set). Event-driven slice counts must repeat exactly across
  rounds; timer-driven counts (frames, paints, GPU submits) only need to stay
  inside the floor. `timer_driven` is per slice (group default plus
  `{"name": ..., "timer_driven": false}` overrides), and slice names may be
  globs (`--add-slice js:script_*`). A frame, repaint or present count that
  moved fails `quality.ok`; with `--editor`, missing frame or repaint counts
  make it null (INCONCLUSIVE), and `visual_parity`/`audio_parity` say
  `not_checked` because nothing here compares pixels or audio.
- **Step CPU is narrow and net.** `load_cpu_ms` spans only the insert call (to
  the first sample after it), and `*_cpu_net_ms` subtracts the empty REAPER's
  rate over the window. Without that, cold and warm both read ~348 ms because
  the window was REAPER idling through the settle.
- **Editor needs an unlocked display.** With the console locked, editor-group
  slices, frame metrics and the idle window (when `--editor`) are INCONCLUSIVE,
  never zero.
- **A shared host proves counts, not timings.** When the 1-minute load is above
  a quarter of the cores, `host.timing_trust` is `low` and a note says so. Take
  timing floors from a quiet host.
- AU is refused: it cannot be scanned from a temp path and this tool never
  installs. Exit codes: 0 within noise, 1 fail/regression/quality change,
  2 SKIP, 3 INCONCLUSIVE.

## When to reach for it
- A headless / standalone / `render_to_png` capture PASSES but you're not sure it
  works in a host. It usually doesn't tell the whole story — see the gotcha below.
- Reload/editor/format-adapter change, especially **before asking a human to test**.
- Opt-in (default OFF), enabled per-machine in `~/.config/pulp/daw-smoke.toml`; a
  ship gate only when `enabled` + `gate` + the diff hits the allowlist. NOT every
  build. `DAW-Smoke: skip reason="..."` trailer bypasses a single commit.

## Gotchas (the expensive lessons)

### Copy a bundle with `ditto`, never `shutil.copytree`

A macOS code signature lives partly in extended attributes, and `copytree` does
not carry them. The copy the harness handed REAPER verified as **"code object is
not signed at all"** while the original was clean under `--deep --strict`. Use
`ditto`, and verify the COPY rather than the source:

```
ditto "$SRC" "$DST" && codesign --verify --deep --strict "$DST"
```

(The failure named a subcomponent — a non-executable `.json` in
`Contents/MacOS/`, where bundle convention expects only executables. Worth
knowing when reading such an error; `--deep --strict` treats everything in
`MacOS/` as a subcomponent.)

### Shared-host REAPER: isolate the scan, scope the restore alert, name a stall

Measured on REAPER 7.84 on a shared Mac where another team's stale VST3s in
`~/Library/Audio/Plug-Ins/VST3` crashed REAPER's scan subprocess on every
scan of that folder.

- **The temp scan path IS honored on 7.84.** A `-cfgfile` profile whose
  `vstpath*`/`clap_path*` keys all name the temp dir caches only REAPER's
  built-ins plus the plug-in under test. Any harness that stages into
  `~/Library/Audio/Plug-Ins/<fmt>` (or leaves one scan key at the user's
  value) scans everyone's plug-ins, and one bad bundle poisons every run.
  `reaper_host_guard.isolated_ini_text` rewrites every scan key, and the
  session refuses to continue if the pre-warm cache names a foreign bundle.
- **One crash arms AppKit's "reopen windows?" alert for every later
  launch,** including the `-__vst_scan__` subprocess, which then waits
  forever. `-ApplePersistenceIgnoreState YES` on the command line fixes the
  main process without touching defaults (REAPER logs
  `ApplePersistenceIgnoreState: Existing state will not be touched`), but the
  scan subprocess is relaunched as `REAPER -cfgfile <ini> -__vst_scan__ <bundle>`
  without it. So the harness also sets the per-app default for the run only and
  restores the exact prior state on exit (`scoped_persistence_opt_out`).
- **Argument order matters.** REAPER stops reading its own options at the
  first one it does not know. With the persistence pair before `-cfgfile`,
  REAPER ignored the isolated profile and opened the user's real one. The pair
  goes last; `profile_in_use` reports `NOT-ISOLATED` if the temp profile was
  not adopted within 10 s.
- **Never launch while another REAPER runs.** `pgrep -x REAPER` (never `-f`)
  first; the harness SKIPs, or waits `--wait-for-host` seconds. Set
  `PULP_DAW_SMOKE_BUSY_FILE` to a host's on-screen busy flag to honor it too.
- **Name a stall instead of waiting out the cap.** A scan subprocess never owns
  a window, so one that does is an alert (`BLOCKED-MODAL`); one alive past
  `--scan-seconds` is `SCAN-HUNG` and its argv names the bundle; a main
  process idle past `--stall-seconds` with only alert-sized windows is
  `BLOCKED-MODAL`. Window owner, layer and size come from `CGWindowList`
  without a Screen Recording grant. Layer-8 (modal-panel level) windows appear
  on every normal startup (scan progress), so layer alone is not a modal signal.
- **AU is not isolated.** AudioComponent registration is system-wide, and
  REAPER's AU scan sees every installed component.

### "FX not found / flaky launch": the likely cause was the pre-warm, fixed 2026-10-22

Measured on REAPER 7.79/7.82, CLAP and VST3 from the temp scan path: REAPER
writes a bundle's `[<file>.clap]` cache **section header** before it has
scanned the bundle. The bundle is usually named after its plug-in, so the old
pre-warm (a substring match on the whole cache file) saw the name and killed
REAPER with an empty section. The scripted launch then did not know the
plug-in and reported `REAPER could not find/insert the FX` / `flaky launch`.
`cache_publishes()` now waits for a scanned entry line (`id=...|Name (Vendor)`),
and with it the temp-path scan works for CLAP and VST3: the gpu-fault mode ran
dozens of scripted launches through it, and `--mode editor-open` on CLAP, which
was INCONCLUSIVE on the same machine before the fix, now PASSes. The two notes below predate that fix
and were probably this bug. Re-check them before relying on them, and still
grep the portable cache for an entry line (not just the name) when a run is
INCONCLUSIVE.

### (Historical, likely the pre-warm bug above) A custom scan path does not publish on REAPER 7.78

`editor-open` (and any mode needing the FX inserted) currently reports
INCONCLUSIVE on REAPER 7.78 with:

```
pre-warm scan did not publish the target into REAPER's plugin cache before timeout
REAPER did not open the FX within timeout (flaky launch) — INCONCLUSIVE
```

Reproduced four times at 90s, 150s and 240s timeouts, before AND after the
`ditto` fix, and with the plugin also present at the standard VST3 path — the
harness redirects REAPER to its temp `scan_dir` regardless, so installing
normally does not change the outcome. The user's own REAPER cache DOES contain
these plugins, so REAPER scans them fine through its ordinary paths; it is the
harness's `vstpath_arm64=<temp>` redirection that is not taking effect on 7.78.

**So a SKIP or INCONCLUSIVE here is not a PASS, and right now it is the
expected result rather than evidence about the plugin.** Note these modes also
exit **0** while reporting INCONCLUSIVE, so anything reading exit codes scores
them as passes. Until the scan-path redirection is fixed, prove editors another
way and say plainly that this rung is unproven.


- **Headless capture hides adapter-only bugs.** The format adapter injects state no
  headless path has. 2026-07-04: it *synthesizes a Bypass parameter* in a host, so
  the reload param-contract gate rejected every in-DAW reload (`parameter contract
  differs`) while every headless capture passed. Only REAPER surfaced it (fixed
  `4a6e048f4`: the contract gate now excludes an adapter-synthesized bypass). If you
  change reload/editor/adapter code, a real-DAW smoke is the check that catches this.
- **`screencapture` returns BLACK frames** in an agent/SSH context (no Screen-
  Recording TCC grant). Do NOT verify visually via screencapture. Verify by scraping
  the plugin reload log from REAPER's captured stdout (`swapped DSP` = applied,
  `reload rejected` + `reject-diff` = fail, `loaded initial logic` = it loaded). Use
  `render_to_png` (e.g. examples/hot-reload-morph capture) for human-viewable visuals.
- **REAPER launch is flaky** (scan dialogs, stuck instances, first-run per portable
  dir). Mitigate: fresh temp portable dir per run, a pre-warm scan launch you kill,
  timeouts, and an INCONCLUSIVE outcome — never a spurious FAIL. A `STATUS: None`/
  no-FX-load run is INCONCLUSIVE, not PASS.
- **Only ever kill the REAPER you started.** `pkill -9 -x REAPER` to clear
  "stragglers" kills every REAPER on the machine — including the one the person at
  the keyboard is working in, with their unsaved project. It was reported as "REAPER
  keeps restarting"; it was being killed and relaunched underneath them. Keep the
  owned child as a `Popen` object and stop it through `poll` / `terminate` / bounded
  `wait` / `kill` / `wait`; never send a later raw signal to its saved numeric PID,
  which may have been recycled after the child exited. `PULP_DAW_SMOKE_KILL_ALL=1`
  restores the blunt behaviour for a dedicated box with nobody at it.
- **Seed the portable config FROM the user's real one — never from empty.** The
  throwaway `reaper.ini` is what keeps a run from polluting somebody's install, but an
  *empty* one makes REAPER come up as a fresh install on every launch: licence prompt,
  first-run preferences, audio-hardware setup dialog, over and over. Copy the real
  config and licence in, override only the plugin-scan paths, and never write back.
  Two specifics that bite:
  - **Force `lastproject=`/`loadlastproj=0`.** Seeding carries `lastproject`, so the
    "isolated" REAPER opens the user's actual session — and if that session references
    a plugin the smoke did not install, REAPER sits on a modal *Project Load Warning*
    forever. The scripted insert never runs and the smoke reports INCONCLUSIVE naming
    neither the dialog nor the project, while a stranger's work is on screen.
  - **Strip `[Recent]`.** It is not needed to run a smoke, and copying it puts the
    user's project filenames into a temp dir and into REAPER's menus for the run.
- **AU cannot be proven over SSH — and the failure is silent.** An AU is found through
  the system AudioComponent registry, which is not visible to a process outside a GUI
  login session. Over SSH the component installs correctly and is completely
  invisible: `auval -a` lists nothing, REAPER's scan finds nothing, and the run ends
  INCONCLUSIVE — which reads as flakiness and sends the next person hunting a scan bug
  that does not exist. Detect `SSH_CONNECTION`/`SSH_TTY` and SKIP with that reason.
  VST3 and CLAP are unaffected: they are scanned from a directory.
- **An already-installed AU is the normal case, not a collision.** Refusing to run
  when `~/Library/Audio/Plug-Ins/Components/<name>` exists makes the AU leg unrunnable
  on every machine anyone would actually test on. If the installed component resolves
  to the same path as the one under test, use it in place and leave the "we installed
  it" flag unset so teardown does not uninstall something this run did not install.
  Only a *different* component at that path is a real collision.
- **Qualify the FX name by format, or the run proves the wrong plugin.**
  `TrackFX_AddByName` with a bare name lets REAPER pick whichever format it finds
  first, so `--format clap` inserted the installed **AU** and the run reported a CLAP
  pass for an AU — caught only by a crash report naming the `.au` bundle during a clap
  run. Prefix the name with `VST3:` / `CLAP:` / `AU:`. Three legs that all load the
  same plugin are one leg wearing three hats.
- **Prefer a trigger FILE over driving the screen — this is the settled answer.**
  Synthetic clicks and keystrokes typed a generation prompt into somebody's terminal
  *twice*, because every guess about what is on screen finds a new way to be wrong.
  The claim `editor-build` proves — that the generator runs when the *plugin* spawns
  it, inheriting the host's environment — is just as true asked through a file as
  asked through a button, so `editor-build` asks through a file and touches nothing.
  If you are about to add screen-driving to a mode, reach for a file handshake first.
  The two traps below are why, and they still apply to any mode that genuinely must
  drive the UI:
  - **Never trust "frontmost"; ask the window server who owns the pixel.** REAPER
    reports itself frontmost while its editor sits under a remote-desktop session or a
    terminal full of live agent sessions, so clicks and typed text land there. On a
    shared machine that is not a failed test — it is typing into somebody's work.
    Probe the actual owner at the exact points you are about to click. A
    pixel/brightness heuristic is worse in the other direction: it refused a plainly
    visible editor because the panels were lighter than the surface it expected.
  - **The hosted editor is not the host window.** REAPER wraps a plugin editor in a
    preset strip and pads it, so window-relative fractions land in the chrome — one
    Build click hit the Module tab and started a module build nobody asked for.
    Measure the plugin's surface inside the window rather than assuming an offset.
- **Dismiss `screencaptureui`, not "Screenshot".** `screencapture` leaves the capture
  UI running with a floating window that then sits *over* the plugin editor, so a run
  that failed and grabbed a screenshot arms the obstruction that blocks the next run.
  Quitting the Screenshot *app* does not touch it — `pkill -x screencaptureui` does.
- **Never pollute the user's machine.** VST3/CLAP scan from a TEMP path (portable
  `reaper.ini` `vstpath`/`clap_path`), never `~/Library/Audio/Plug-Ins`. AU can't be
  scanned from a custom path, so `--format au` installs to the real Components folder
  and MUST uninstall on exit. Cleanup ALWAYS runs (finally): kill REAPER, rm temp
  dirs, uninstall AU.
- **(Historical, likely the pre-warm bug: see "FX not found / flaky launch"
  above.) The temp-path scan does not actually work.** Measured 2026-07-30 on REAPER/macOS arm64: REAPER **ignores** the
  `vstpath`/`clap_path` keys written into the portable `reaper.ini`. It scanned the
  real plugin folders instead (124 CLAP + 104 VST3 entries in the portable caches)
  and never looked at the staged copy, so the bundle under test is absent from the
  scan cache and the FX is never found. Because a not-found FX is INCONCLUSIVE rather
  than FAIL, this degrades **silently**: the run reports "flaky launch" forever while
  testing nothing. Confirm a CLAP/VST3 run really scanned your plugin by grepping the
  portable `reaper-clap-*.ini` / `reaper-vstplugins_*.ini` for its name before
  believing any verdict. Until the key names are fixed, use `--format au`.
- **SKIP is never PASS.** Exit codes: 0 PASS / 1 FAIL / 2 SKIP (REAPER absent) /
  3 INCONCLUSIVE. A gate must treat SKIP/INCONCLUSIVE as not-passed.
- **A4 DPR v2 evidence requires all three format-qualified editor passes for
  every Forge DAW cell:** AUv2 in Logic, plus VST3 and CLAP in REAPER. Bind each
  subreceipt to the exact A3 lifecycle, plugin binary, host, and aggregate DPR
  matrix cell. All three must agree on terminal verdict, gates, and identity;
  their metrics remain independently retained. SKIP/INCONCLUSIVE,
  absence from the portable scan cache, or a different format being inserted
  leaves the aggregate cell incomplete. Keep the file-handshake rule above; DPR evidence
  does not authorize screen-driving.
  Drive or ingest that cell through `tools/scripts/gpu_dpr_runner.py`; the DAW
  adapter must emit the exact format, binary, scan-cache, raw-sample, artifact,
  and machine receipts. Metrics must retain measured/derived/unavailable
  provenance, and the input expectation must come from the frozen scenario—not
  from the DAW producer that reports the observed event/hit. Two same-content
  image artifacts and numeric fidelity oracles replace producer-authored pass
  booleans. Timeout is INCONCLUSIVE and durable for resumption.
  In v2, the runner snapshots the AUv2/VST3/CLAP product executable and all
  eight cell artifacts before acceptance, binds the actual adapter producer PID
  plus product/fresh-process IDs, and rejects reused paths/inodes. A DAW receipt
  outside the runner root, a script presented as the product, or an identity
  document that merely claims the expected host/format cannot complete a cell.
  Finalization accepts only the runner directory and fixed terminal A2T/A3
  receipts; follow `docs/validation/gpu-dpr/README.md`.
- **REAPER license is a secret** (`~/.config/pulp/secrets/reaper-license.txt`,
  personal non-commercial) — never commit, echo, or bake into a TartCI golden. Local
  Macs (m1/m3/m5) are already serialized; local is the primary lane.

## GPU-health DAW evidence

For a product declaring `gpu.health.read`, bind the response to the exact DAW
instance/publication and preserve the returned snapshot. A valid response is
not automatically a passing startup trial. A visible DAW campaign must declare
`native-compositor-presentation` and bind an independent compositor timestamp;
capture completion cannot substitute. Missing source/shader or stage timings
are instrumentation coverage rather than event loss and remain nullable only
under the closed A3 verifier's passing no-change or failing investigation rules.
Preserve the correlated A2T trace. Produce the seeded blank receipt with the
focused real-Standalone test command in
`docs/validation/gpu-first-visible-a3-acceptance.md`; merely setting
`PULP_GPU_HEALTH_SEED_BLANK_FRAME=1` does not bind a control artifact. Keep
SKIP/INCONCLUSIVE and absent format scans as pending, never PASS.

Use `reaper_smoke.py --mode editor-open --reaper-bin /exact/REAPER` as the exact-format prerequisite for a
DAW A3 adapter, then execute that adapter through
`gpu_first_visible_a3_campaign.py run-role --role daw`. The smoke result cannot
be copied into the campaign: the adapter still owes 10 real cold and 10 real
warm editor lifecycles, independent native presentation timing, exact product
and host artifacts, the same-instance trace, and durable cache provenance.
Translate REAPER's `--format au` identity to the receipt's `auv2`; VST3 and CLAP
retain their names. An adapter timeout, SKIP, or INCONCLUSIVE produces a
nonterminal `run.json`, never a passing campaign.

Use the checked-in `gpu_first_visible_a3_external_adapter.py` as the immutable
envelope and select `gpu_first_visible_a3_reaper_producer.py`. Configure its
exact source-bound smoke/Lua helpers, REAPER, plugin binary/bundle, role driver,
checked-in source-bound trace analyzer, embedded-build verifier, and
digest-bound product build attestation/receipt. Also configure a reviewed
source-build driver from the exact clean revision; it must reproduce the
measured plugin executable and complete bundle in a fresh output without being
given the measured path. The analyzer is a sealed prepared binary, and every
REAPER lifecycle answers the producer's live-host nonce with exact executable
and start identity;
the driver must resolve to the reviewed file at the requested clean Pulp
revision. The producer runs the qualified-format preflight and then requires
the driver to perform all 20 editor opens, bind the trace to one challenged
live REAPER PID, and terminate every reported REAPER PID. It retains and rehashes those inputs with the
exact driver request/receipt in the host evidence tar. Missing automation,
build provenance, analyzer replay, or native-present truth is nonterminal;
the producer cannot promote the `editor-open` smoke or a screenshot completion
into campaign evidence.

The measured plugin executable must carry the canonical embedded build marker,
and the source-bound analyzer must preserve structural `unverified` separately
from the campaign budget verdict. Before terminal A3, also run the four-state
product trace-producer overhead protocol in the acceptance guide. Its exact
pre-change, compile-out, compiled-in idle, and active measurements require zero
xruns/audio-thread trace events; the DAW role campaign alone does not waive it.

For the DAW-selected overhead row, run the same reviewed REAPER lifecycle
driver through `gpu_first_visible_a3_trace_producer_overhead.py collect-state`;
do not time the smoke wrapper or relabel its editor-open result. Every one of
the 55 samples/state must answer the collector while the challenged REAPER PID
and exact plug-in executable are alive, then terminate cleanly. Active replay
must find the health producer and bind the complete b4ba exact 20-signature
`state`/`render`/`js` package from the A3 acceptance guide.
`gpu_acquire`/`gpu_submit`/`gpu_present` are mandatory per sample; every other
signature remains counted and a zero count is reported not-covered, not
zero-cost. Require zero xruns and zero producer events on the audio TIDs.
Pin the candidate-relative `state_build_driver` too. The collector exports and
default-deny rebuilds the exact source row without the measured plug-in,
ambient build tree, or network, then requires identical executable bytes and
the requested tracing sentinel state. Keep its source/build/toolchain artifacts
with the campaign; an already-built bundle or receipt assertion is not proof.

A3 v2 additionally binds each DAW campaign's sample provenance and exact trace bytes, then reruns the prepared analyzer and checks campaign, instance, process, GPU-evidence, trace-evidence, category, and completeness identity. A JSON sidecar alone is never terminal proof.

### Windows exact-artifact scan routing

Use `tools/testing/daw-smoke/windows/windows_editor_smoke.ps1` from the active
Windows desktop. Windows REAPER reads `clap_path_win64` for x64 hosts and
`clap_path_winarm64` for ARM hosts, rather than the unsuffixed `clap_path`.
A system plugin can otherwise be selected despite a staged scan directory.
Require the actual loaded module path/hash to match the staged manifest;
parameter registration or editor presence alone cannot establish identity.

## Commit IDs are 40 or 64 hex

The GPU first-visible A3 evidence scripts accept a full lowercase commit ID of 40 hex (SHA-1) or 64 hex (SHA-256), never 41 to 63.


## Test entrypoint order

`test_reaper_smoke.py` keeps its `unittest.main()` block last, as `tools/scripts/python_test_entrypoint_lint.py` requires of every Python test file.
