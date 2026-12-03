# Real-DAW smoke (REAPER)

A functional smoke test that loads a Pulp plugin in **REAPER**, drives a hot-swap,
and asserts the reload was **accepted + applied** in a real host. It is **opt-in**
and scoped — not part of every build.

> Living document. The *rules* below (when to run, the path allowlist) are meant to
> evolve — edit this file as the practice matures.

## Why it exists (and why the validators aren't enough)

`auval` / `pluginval` / `clap-validator` (the [Plugin Install Policy](../../CLAUDE.md)
gate) prove a plugin **scans, loads, and passes format conformance**. They do **not**
prove that a *functional, interactive* behavior actually happens inside a host.

Some bugs only appear in a real host because the **format adapter injects state that
no headless / standalone / render-to-png path has**. The motivating case (2026-07-04):
the morph editor "wouldn't update live" in Logic while every headless capture passed.
Driving the morph VST3 in REAPER exposed the cause — the adapter *synthesizes a
Bypass parameter* in a host, so the reload param-contract gate rejected every in-DAW
reload (`parameter contract differs`). Headless paths have no adapter, no synthesized
bypass, so they couldn't see it. Fixed in `4a6e048f4`.

**Rule of thumb:** "passes the validators" ≠ "works in a host." For reload / editor /
format-adapter behavior, a real-DAW smoke is the check that catches the adapter-only
class of bug.

## When to run it — and when NOT to

**Opt-in, default OFF.** Enable per-machine in `~/.config/pulp/daw-smoke.toml`:

```toml
[daw-smoke]
enabled = true    # run the smoke at all (default false)
gate    = false   # make it a ship gate when it runs (default false)
strict  = false   # fail (not SKIP) if REAPER is unavailable (default false)
```

Even when enabled, run it **only** when BOTH hold:

1. The change touches a **reload / editor / format-adapter** surface — the allowlist
   (extend here as needed):
   - `core/format/**/reload/**`, `reloadable_shell.hpp`, `param_contract.hpp`
   - `core/format/**/view_bridge.*`, `gpu_host_select.hpp`, `plugin_view_host*`
   - the format adapters (`vst3_*`, `au_*`, `clap_*`) and editor view controllers
2. Functional confidence matters at this moment: **initial development of a behavior**
   (before asking a human to test — save their time) or a **risky** reload/editor change.

**Do NOT run it** on: every build, doc-only changes, non-reload code, trivial edits.

## As a ship gate — only at certain times

The smoke becomes a **gate** only when `enabled` AND `gate` are true AND the PR diff
hits the allowlist. Otherwise it is advisory / on-demand. Even as a gate it degrades
to a **loud SKIP** when REAPER is unavailable (unless `strict = true`). Bypass for a
single commit with a tip-commit trailer, mirroring the other gates:

```
DAW-Smoke: skip reason="..."
```

A **SKIP is never a PASS** — the runner uses distinct exit codes so a gate can tell
them apart: `0` PASS · `1` FAIL · `2` SKIP (REAPER not installed) · `3` INCONCLUSIVE.

## How to run it

```bash
python3 tools/testing/daw-smoke/reaper_smoke.py \
  --plugin-name "Pulp Hot-Reload Morph" --format vst3 \
  --plugin-path "build/VST3/Pulp Hot-Reload Morph.vst3" \
  --watched-logic ~/.pulp/hot-reload-morph/logic.dylib \
  --initial-logic build/examples/hot-reload-morph/logic.dylib \
  --swap-logic    build/examples/hot-reload-morph/logic-harsh.dylib \
  --check-config   # honor the opt-in toggle (SKIP unless enabled)
```

Evidence-producing automation should also pass `--reaper-bin` with the exact
absolute REAPER executable. An invalid, relative, or symlinked selection fails
instead of silently falling back to another installed host.

`--mode gpu-fault` is the GPU-audio continuity smoke (WP-h1). One GPU fault fires
in the GPU fault-continuity test plug-in while REAPER renders the track online
(in realtime). A PASS needs three nulls against a CPU reference across the fault
window:
- the plug-in's own output capture;
- REAPER's realtime render of that pass (the host-side evidence);
- an offline bounce of the reopened project (an offline-path and PDC
  cross-check only).

It also needs the per-block delivery counters to show the GPU carrying the
audio before the fault, the CPU fallback taking over promptly, and no silence.
Planted negatives must FAIL and the GPU-off path negative must be INCONCLUSIVE.
The run writes a `pulp.gpu-audio.daw-continuity.v1` receipt that only
`tools/validation/verify_gpu_audio_daw_continuity_receipt.py` accepts.

A PASS proves only this: the plug-in's output, and REAPER's realtime render of
it, stayed sample-exact across that one fault, with the plug-in running in
REAPER and its editor open. It does not prove:
- continuity for any node other than the shared-I/O `GpuConvolver`;
- behaviour under a real (watchdog, eGPU, TDR) device loss;
- GPU resume after the fault;
- anything about the render slice beyond "losing the editor's device did not
  stop audio or kill the host";
- render-owner loss propagation, resource replay or teardown callback
  suppression, which stay Vellum-gated;
- that the run's files could not have been fabricated: the receipt is
  run-bound, not signed.

A CLAP/VST3 run that ends "could not find/insert the FX" or "flaky launch" was,
until 2026-10-22, most likely the pre-warm stopping REAPER after it wrote a
bundle's cache section header but before it scanned the bundle. The harness now
waits for a scanned entry.

See [`tools/testing/daw-smoke/README.md`](../../tools/testing/daw-smoke/README.md).

## Performance capture: before/after numbers with an A/A floor

`tools/testing/daw-smoke/reaper_perf_capture.py` reuses the same isolated REAPER
session to measure plug-in startup and editor cost instead of asserting a
behavior. Each build under test is a pair: a `PULP_TRACING=ON` bundle for the
Perfetto slices and the shipping bundle of the same SDK ref for CPU, memory and
size. A pair whose SDK refs differ is refused.

```bash
python3 tools/testing/daw-smoke/reaper_perf_capture.py \
  --build trace=build-trace/CLAP/PulpGain.clap,ship=build/CLAP/PulpGain.clap \
  --runs 10 --out aa.json                      # A/A control: the noise floor
python3 tools/testing/daw-smoke/reaper_perf_capture.py \
  --baseline trace=OLD_ON.clap,ship=OLD_OFF.clap \
  --candidate trace=NEW_ON.clap,ship=NEW_OFF.clap --editor --out cmp.json
```

Output is JSON with schema `pulp.reaper-perf-capture.v1`:

| Field | Holds |
|---|---|
| `config` | runs, editor, idle window, launch cap, slice groups, scenario definitions |
| `host` | platform, CPU count, `uptime` load before/after, `timing_trust` (no hostname) |
| `builds.<label>.bundles` | name, `~`-redacted path, size, SDK ref, Perfetto symbol count |
| `builds.<label>.runs[]` | one per launch: `scenarios.cold/warm` (wall timings, OS CPU, RSS after load and after editor open), `process.idle`, and for the traced bundle `trace.scenarios.{session,cold,warm}.slices`, `trace.frames`, `trace.expectations` |
| `builds.<label>.observer_effect` | the same metric, shipping vs traced bundle |
| `builds.<label>.net_of_empty_reaper` | idle CPU and RSS minus a REAPER with no plug-in |
| `comparison.metrics.<name>` | medians, delta, baseline and candidate sigma, `standard_error`, `k`, `noise_floor`, `decides`, `flagged`, `spread_growth`, direction, or `presence_changed` / `one_sided` / `insufficient_runs` / `absent_both` |
| `quality` | frame and repaint counts, event-driven count determinism, `ok` (true, false, or null when not checkable), `visual_parity` and `audio_parity: not_checked` |
| `verdict` | `within_noise`, `changed`, `regression`, `quality_changed`, `fail`, `inconclusive`, `aa_noisy` |

Comparisons are permutation tests, so no noise distribution is assumed: the
shift test relabels the pooled runs and asks how often the Hodges-Lehmann
median difference is at least as large as observed (exact for small N, seeded
Monte Carlo sized to resolve alpha/m otherwise), with a Holm-Bonferroni
correction across the deciding metrics. Only the shift test can exit 1;
spread and tail growth make the verdict INCONCLUSIVE. Counts use exact range
rules. Seeded rates under `--recipe row10-editor-ab` at 10 runs (1,000 trials
each):

| Noise | false regression | inconclusive (no change) | power, +3 sigma |
|---|---|---|---|
| Gaussian | 0.1% | 1.9% | 95% |
| t, 3 d.f. | 0.8% | 1.4% | 73% |
| lognormal | 0.6% | 1.7% | 47% |
| 10% outlier runs (+10 sigma) | 0.6% | 1.1% | 36% |

Timing, memory and size need 5 runs a side; the gate needs 10 (`recipe.met`
checks only that minimum and alpha). Operator sign-off guidance, not enforced
by the CLI: use 20 runs when the A/A shows outlier runs, and rerun before
sign-off when a deciding metric has a `tail_runs` of 2 or more (no
distribution-free test can flag 3 bad runs in 10).
The row-10 recipe decides on the instant-pair interval from
`editor_attach_begin` to the first `editor_first_present` after it (cold and
warm), pinned: a `--slice-groups` file that redefines its endpoints is
refused, and a traced launch that does not measure it in both cold and warm
(an unsplit trace included) is INCONCLUSIVE. `--interval NAME:START->END` adds
others, required session-wide; a start with no end is not measured, never
zero. A default group interval that is not observed (no `--editor`, a plain
saved trace) is reported but never required. `--repaint-slice` names the slice the editor quality
check reads (default `view_repaint_request`). Rules it
enforces: anything requested but not measured, or measured on one side only,
is never exit 0 (an expected or quality slice that vanished is a FAIL or not
measured, and the allow-list never waives it; a one-sided or under-sampled
metric, an unresolvable alpha/m, spread or tail growth, an editor on a locked
display, or a leftover REAPER is INCONCLUSIVE); wall timings never decide; a
usage error exits 1, not 2 (SKIP). Every launch is muted with the transport stopped, capped at
60 s plus the idle window (at most 90 s), and torn down in a `finally`.
`--bench-sections-dir` also writes `pulp-bench-sections/1` files that
`tools/scripts/bench_diff.py` renders as a before/after table. The full rules
are in the `daw-smoke` skill.

## Guarantees (so it's safe to run anywhere)

- **No pollution.** VST3/CLAP scan from a temp path via a fresh REAPER portable dir —
  never writes your REAPER config or `~/Library/Audio/Plug-Ins`. The one exception is
  the per-app `ApplePersistenceIgnoreState` default, set for the run and restored. `--format au`
  installs to the real Components folder and **always uninstalls** on exit.
- **Only the plug-in under test is scanned.** Every VST3/CLAP scan key in the
  temp profile names the temp scan dir, and a run whose plug-in cache lists any
  other bundle stops as INCONCLUSIVE (not isolated). A stale or crashing plug-in
  installed by someone else can no longer poison the run.
- **Never collides with another REAPER.** If one is running (or the file named by
  `PULP_DAW_SMOKE_BUSY_FILE` exists) the run SKIPs, or waits up to
  `--wait-for-host` seconds.
- **The crash-restore alert cannot block it.** After any REAPER crash, AppKit asks
  to reopen windows on the next launch, scan subprocess included. The run passes
  `-ApplePersistenceIgnoreState YES` and sets the same per-app default only for
  its own duration, restoring the previous value on exit.
- **Stalls are named, not timed out.** A scan subprocess showing a window
  (`BLOCKED-MODAL`), a scan running past `--scan-seconds` (`SCAN-HUNG`, with the
  bundle path), or a REAPER that never adopted the temp profile (`NOT-ISOLATED`)
  ends the run as INCONCLUSIVE with that reason.
- **Cleanup always runs** — kills spawned REAPER, removes temp dirs, uninstalls any AU.
- **Headless-safe.** Verifies by scraping the plugin reload log, **never**
  `screencapture` (which returns black frames without a Screen-Recording grant). Use
  `render_to_png` for human-viewable visuals.

## Local vs CI (TartCI)

- **Local machines are the primary lane.** Validate *before* building/PR; the local
  Macs already have REAPER serialized. This is the "don't waste a human's time" check.
- **TartCI VM is optional** (not wired in). If ever added, the golden must install +
  serialize REAPER at provision time from the license at
  `~/.config/pulp/secrets/reaper-license.txt` — a **personal, non-commercial** license
  that must **never** be committed or baked into a shared/public golden image.
