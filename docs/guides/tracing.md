# Tracing Guide

Pulp tracing is an off-by-default developer tool that records a **timeline of
where CPU/GPU time went** during a run — a Perfetto `.pftrace` you can open in
[ui.perfetto.dev](https://ui.perfetto.dev) or query with SQL. It answers *"why
is this slow?"*

Tracing is a **dev tool, never a shipping feature.** `PULP_TRACING` is OFF by
default; a default build links zero Perfetto symbols. See the gotchas box
before you touch it.

---

## Turning tracing on

Tracing is one CMake option, but you should never have to reach for `cmake`
directly — or, worse, copy a prefix and rename it. A directory named `-trace`
proves nothing; only the symbols inside it do, and every path below verifies
those symbols before handing you the result.

### In a Pulp checkout

```bash
pulp build --trace          # configures -DPULP_TRACING=ON into build-trace/

# Capture. The destination goes in the environment of the process you want
# traced; the session autostarts at launch and flushes itself after
# PULP_TRACE_SECONDS.
PULP_TRACE_PATH=/tmp/drag.pftrace PULP_TRACE_SECONDS=15 \
  ./build-trace/YourApp.app/Contents/MacOS/YourApp

pulp trace open /tmp/drag.pftrace
```

The environment variables are the capture path for anything you launch
yourself, and they are the **only** path for a plug-in: set them on the DAW
process and every Pulp plug-in it loads records into that file.

`pulp trace start` / `pulp trace stop` are **not** an alternative spelling of
the above. They drive a session over the capability-control broker, which
reaches only a target the broker itself launched — a headless control host. A
Standalone you started from a shell never registers with the broker, and
plug-ins are excluded from the control host at configure time, so neither
answers `trace start`. Use them for broker-hosted headless targets; use the
environment variables for everything else.

`--trace` uses its own build tree. `PULP_TRACING` reaches every translation
unit, so toggling it inside one build directory would force a full rebuild each
way; two trees mean you can switch instantly at the cost of disk. Your ordinary
`build/` is untouched.

### In a standalone project (`pulp.toml`)

A standalone project links an installed SDK, so tracing has to be compiled into
**that SDK** — a project cannot add Perfetto to archives that do not contain it.
Install a traced SDK once:

```bash
PULP_TRACE_SDK="$(pulp sdk install --local --profile trace --print-path)"
pulp build --trace
```

The `trace` profile builds from a clean detached clone of the current commit and
publishes to an immutable prefix under `$PULP_HOME/sdk-dev/trace-v1/`, but only
after checking that the staged install really carries Perfetto: `PULP_TRACING`
in the cache, the retained tracing sentinel inside `lib/libpulp-runtime.a`, and
an exported `Pulp::tracing` target. If any of those is missing the install is
rejected rather than published, so a prefix under that root always traces.

Reuse is free — a second call with the same commit and toolchain returns the
existing prefix without rebuilding.

### With a Vellum UI

A plug-in with a Vellum UI holds two kinds of code that trace: Pulp's (the
processor, the editor bridge) and Vellum's (the view host, the renderer). One
Perfetto runtime per plug-in keeps them in one trace, so with `PULP_TRACING=ON`
and the Vellum bridge enabled (`PULP_UI=vellum` turns it on), the configure
reads the Vellum SDK's package config:

- **`Vellum_TRACING` is `ON`** (an SDK built with `VELLUM_ENABLE_TRACING=ON`).
  Pulp builds no Perfetto of its own. Its trace macros compile against the
  Vellum foundation library's runtime and registry, and `pulp::runtime::Tracing`
  forwards to `vellum::runtime::Tracing`, which owns the environment autostart.
  The bridge does this through `pulp_tracing_set_runtime_provider()`
  (`tools/cmake/PulpTracing.cmake`), which hands `pulp::tracing` to the
  forwarding library `pulp-vellum-tracing`; Pulp's core names no Vellum.
  Configure stops if the SDK's Perfetto release (`Vellum_PERFETTO_VERSION`,
  `Vellum_PERFETTO_SHA256`) differs from Pulp's pin, or if the two `trace.hpp`
  category lists differ in name or order. Each trace macro compiles in its
  category's index, so a reordered or partial list would put events in the
  wrong category without any error. Point `Vellum_DIR` at such an SDK to get
  `editor_attach_begin` and the host's `editor_first_present` in one file.
- **`Vellum_TRACING` is `OFF`** (every released SDK). Pulp keeps its own
  Perfetto and says so at configure time. Pulp's events are traced and the
  Vellum UI's own are not.

Every image in such a build links the foundation library through
`pulp::tracing`, editor-less plug-ins included. That is a development build
only, like any `PULP_TRACING=ON` build.

The runtime is per plug-in image set, not per DAW process. Two plug-ins built
against different Vellum commits carry different foundation libraries (the file
name includes a hash of the Vellum source revision), and a Pulp-UI plug-in
carries its own Perfetto. Each keeps its own session. All of them read the same
`PULP_TRACE_PATH`, so when several load into one DAW they write the same file,
and the last one to stop overwrites the others' traces.

### Checking what you have

```bash
pulp status                 # reports whether tracing is available here
pulp sdk status             # lists development SDKs and their profiles
```

Consumers can branch on the capability in CMake, reading the exported target
rather than a directory name:

```cmake
find_package(Pulp REQUIRED)
if(NOT PULP_HAS_TRACING)
    message(FATAL_ERROR "this SDK cannot emit traces; install --profile trace")
endif()
```

`PULP_HAS_TRACING` is set from `if(TARGET Pulp::tracing)`, and that target is
exported only under `PULP_TRACING=ON`. It is evidence, not a claim.

---

## Available analysis surface

Capture, offline SQL, and three closed GPU analyses are available today. Rust
exposes no live query, snapshot, explain, raw-port, or publication-selection
path. Other named L0 presets remain planned rather than silently returning
placeholder data.

| Tier | Who | Entry point | What you get |
|---|---|---|---|
| **L0** | Novice, **no agent** | `pulp trace gpu-startup\|gpu-health\|gpu-probe --trace FILE` | A typed result from one checked-in PerfettoSQL view. |
| **L1** | Novice, **one-shot** | Give an agent a `.pftrace` and load `trace-analysis` | A plain-English root cause, evidence chain, and fix built from real offline queries. |
| **L2** | Expert, **iterative** | `pulp trace query "<sql>" --trace FILE.pftrace` with the `trace-analysis` + `trace-sql` skills loaded | The hypothesis→query→drill-down loop over the flushed trace. |

The planned L0 preset names map **1:1** onto the trace-stdlib SQL views shipped with the
`trace-sql` skill (`slowest-frames → pulp_slowest_frames`, `xruns →
pulp_xruns`, `dsp-hotspots → pulp_dsp_node_cost`, `layout-vs-paint →
pulp_layout_vs_paint`). They are not exposed as successful commands yet.

GPU analysis is the first shipped L0 slice. Its three names map one-to-one to
`pulp_gpu_startup_breakdown`, `pulp_gpu_health_transitions`, and
`pulp_gpu_probe_correlation`. The CLI and `pulp_trace_analyze` MCP tool return
the same `pulp.trace-gpu-analysis.v1` result and accept no raw SQL. Startup is
`unverified` until A3 supplies a measured budget. Its cold/setup and indexed
steady-state contributors are separate. When the capture contains scheduler
`thread_state` intervals covering the complete slice, each contributor reports CPU-running and non-running
time plus a `cpu-dominated|wait-dominated|mixed` classification; without that
evidence it says `unavailable` and never infers blocking from wall duration.
Unindexed work beginning before a correlated frame-zero completes is cold;
later unindexed work is `unknown`, never silently folded into steady or cold.
Zero-byte/never-flushed captures, processor-reported truncation, positive Perfetto data-loss/no-flush stats,
unfinished slices, missing categories, and invalid evidence correlation are
typed `unavailable` outcomes with `capture_complete:false`.
Observed categories are accepted only from the same evidence ID and stable
Perfetto process instance as the question rows; an unrelated process cannot
complete that category set. The closed probe view also treats the producer's
`cpu_oracle_mismatch` and `magnitude_dispatch_failed` diagnostics as failures,
even alongside an inconsistent `healthy` state. Every tooling-owned
`gpu_probe*`/`gpu_readback*` candidate must carry the cohort evidence ID; one
untagged tooling span makes correlation unavailable even when another tagged
row is healthy. Generic untagged backend spans remain allowed.

`gpu-health` and `gpu-probe` distinguish the two ways their answer can be
empty. A capture that carries the question's spans but cannot correlate them —
untagged, mixed, or malformed evidence — reports
`invalid-evidence-correlation`; only a capture carrying none of that work at all
reports `missing-question-category`. The distinction comes from the published
candidate views the closed views select from, so a refusal cannot present
itself as a capture that was never instrumented.

The named GPU analyzer has explicit resource limits: traces larger than
512 MiB are rejected before `trace_processor` launches. An opened non-symlink
regular trace is copied into an exclusive private snapshot (mode 0600 on Unix);
replacement or growth during that copy is rejected, and the processor receives
only the snapshot path. Processing has one 120-second wall-clock deadline, and
retained stdout plus stderr is capped at
4 MiB. Deadline, output-overflow, and pipe-read failures terminate the complete
processor tree on both Unix and Windows. If a legitimate capture hits a limit,
shorten or narrow the capture, or divide the investigation into focused L2
queries. Do not interpret a resource-limit error as a rendering bottleneck.
Free-form `pulp trace query` is a separate, pre-existing runner and does not yet
carry the named analyzer's bounds.

For repeatable installed CLI/MCP timing and artifact-binding evidence, use
`tools/scripts/gpu_trace_overhead_acceptance.py`; its receipt keeps five
warm-ups, 30 paired samples, 20 fresh-process samples, host identity, raw
durations, p95, noise, and confidence. This measures offline analysis only.
Any new trace producer call sites still require compile-out,
compiled-in/idle, and active 128 MiB capture trials on the real product
workload. When an analyzer change touches no producer path, record that exact no-change
inventory as `not-applicable`; do not relabel analyzer timing as product
capture overhead.

### The L1 "explain" flow, spelled out

```
1. Capture   → PULP_TRACE_PATH=/tmp/x.pftrace PULP_TRACE_SECONDS=N <run it>
             (or accept a given --trace FILE.pftrace) → reproduce → /tmp/x.pftrace
2. Ask       → give the .pftrace and question to an agent using trace-analysis
3. Agent     → loads the trace-analysis skill and runs its protocol autonomously:
               forms a hypothesis, queries via the trace-sql stdlib, checks
               wall-time vs CPU-time, follows blockers across threads, verifies
               exhaustively (not just the first bottleneck), builds a chain of
               evidence.
4. Answer    → plain English. No SQL surfaced.
```

---

## The two skills

Two skills under `.agents/skills/` (read by Claude Code **and** Codex) power the
agent tiers:

- **`trace-analysis`** — the investigation harness: the chain-of-evidence loop,
  the wall-time-vs-CPU-time rule, follow-the-blocker, exhaustive verification,
  and Pulp-specific domain hints (`references/hints_dsp.md`, `hints_frame.md`,
  `hints_js.md`, `hints_gpu.md`, `hints_gpu_audio.md`, `hints_crossplatform.md`).
  Shared-I/O audio event semantics and exact-capture validation are documented
  in [Diagnosing GPU audio with Perfetto](gpu-audio-tracing.md).
- **`trace-sql`** — the SQL discipline (idempotent views, `GLOB` not `LIKE`,
  incomplete-slice handling, stable-key joins) plus the **Pulp trace-stdlib** of
  named query primitives.

The investigation methodology is adapted from Google's `android/skills`
(Apache-2.0, attributed in `NOTICE.md`); the Pulp domain content is authored
against Pulp's own seams.

---

## Category taxonomy

Every span is tagged with one fixed category — this is the query vocabulary:

| Category | Covers |
|---|---|
| `dsp` | per-block audio processing (offline path) |
| `dsp.node` | per-node cost in the signal graph (offline path) |
| `render` | the per-frame wrapper span + present bookkeeping |
| `layout` | Yoga layout pass |
| `canvas` | 2D drawing / dirty-walk |
| `text` | `TextShaper::prepare` / `layout` (the PreText cheap-vs-expensive split) |
| `js` | QuickJS bridge dispatch |
| `gpu` | Dawn submit / Graphite record / per-pass GPU time |
| `state` | parameter / state-store activity |
| `io` | file / resource I/O |

> DSP categories come from the **offline** render path only. Perfetto is never
> placed on the live audio thread — its `TRACE_EVENT` locks a mutex on chunk
> rollover, which is not real-time-safe. Live DSP observability is Pulp's own
> fixed-slot per-node telemetry, not tracing.

---

<!-- Self-contained subsection; keep edits here local to minimize merge churn. -->
## Live DSP telemetry (fixed-slot, the RT-safe path)

Perfetto tracing is never placed on the live audio thread (its `TRACE_EVENT`
locks a mutex on chunk rollover). For **live** per-node DSP cost you want the
fixed-slot telemetry surface instead — a lock-free, allocation-free ring the
audio thread writes and an owner thread drains.

It is **disabled by default**; when off the audio path is a single
predicted-not-taken branch. Enable it on a `SignalGraph` and poll a snapshot
from the UI/owner thread:

```cpp
graph.set_live_dsp_telemetry_enabled(true);          // arm; no recompile needed
// ... the audio thread renders blocks ...
auto snap = graph.poll_live_dsp_telemetry();          // drain + read latest
for (const auto& node : snap.nodes) {
    // node.kind / node.name, node.p50_elapsed_ns, node.p95_elapsed_ns,
    // node.p99_elapsed_ns, node.jitter_ns (p95 - p50),
    // node.over_budget_attributions
}
```

Each block times every node into its persistent load measurer regardless of
whether the routed serial executor or the reference walk ran, so the numbers
are path-agnostic. `drain()` computes a rolling p50/p95/p99 per node, the
graph-level load, and attributes each over-budget block to its most expensive
node. The store lives on the compiled graph and resets when the topology
recompiles.

For a headless dump (agents, CI — no window), serialize the snapshot to a flat
JSON object:

```cpp
#include <pulp/audio/live_dsp_telemetry_json.hpp>
const std::string json = pulp::audio::live_dsp_telemetry_snapshot_to_json(snap);
```

The object carries the graph-level counters (`blocks_written` /
`blocks_drained` / `blocks_dropped`, `graph_over_budget_blocks`, last-block
context) plus a `nodes` array with each node's `kind` name, `sample_count`,
min/max/mean, `p50`/`p95`/`p99`, `jitter_ns`, and `over_budget_attributions`.

**RT-safety guarantee.** The write path (`begin_block` → per-node scopes →
`finish`) never allocates, locks, or makes a syscall. Two layers verify this:
`RtAllocationProbe` + `ScopedNoAlloc` assert no allocation across a burst of
blocks, and the advisory RealtimeSanitizer lane exercises the same path under
`-fsanitize=realtime` (via a `[[clang::nonblocking]]`-attributed wrapper) so a
later lock/syscall regression fails loudly.

---

<!-- Self-contained subsection; keep edits here local to minimize merge churn. -->
## Span names: static (default) vs dynamic

Span names are **static by default**. `PULP_TRACE_SCOPE(category)` derives the
name from the enclosing function at compile time, and
`PULP_TRACE_SCOPE_NAMED(category, "literal")` takes a string literal — both
intern the name once, so `GROUP BY name` presets stay cheap and low-cardinality.

When you need the name itself to carry a **runtime** value (a parameter name, a
graph node id, a file basename), use the per-call-site opt-in:

```cpp
PULP_TRACE_SCOPE_DYNAMIC("dsp.node", node.display_name());  // std::string / const char*
```

This is the only sanctioned way to get a dynamic span name. It wraps the value
in `perfetto::DynamicString` so Perfetto copies the bytes on every event.
Prefer a static name unless the runtime value is the thing you need to query on:
a dynamic name allocates/copies per event and multiplies `slice.name`
cardinality, which degrades the `GROUP BY name` presets. Like every macro here,
it compiles to nothing when `PULP_TRACING` is off.

---

<!-- Self-contained subsection; keep edits here local to minimize merge churn. -->
## Instant events: `PULP_TRACE_INSTANT*` — a thing happened, with no span to close

A scope wraps a duration. An **instant** records a point in time — a device
error, a lost device, a dropped frame — where a duration would misrepresent the
fact. Three variants in `core/runtime/include/pulp/runtime/trace.hpp`:

| Macro | Name | Payload |
|---|---|---|
| `PULP_TRACE_INSTANT(category, name)` | compile-time literal | none |
| `PULP_TRACE_INSTANT_ARGS(category, name, "key", value, ...)` | compile-time literal | typed debug-annotation pairs |
| `PULP_TRACE_INSTANT_DYNAMIC(category, name_expr)` | runtime `std::string` / `const char*` | none |

- The literal-name variants take a `perfetto::StaticString` — a dynamic
  `std::string` name does not compile.
- `PULP_TRACE_INSTANT_ARGS` is the answer when the runtime text is a payload to
  **read**, not a key to **group by**: the name stays interned and the variable
  part rides along as arg `debug.<key>`, readable via
  `EXTRACT_ARG(arg_set_id, 'debug.<key>')`. Prefer it over
  `PULP_TRACE_INSTANT_DYNAMIC` whenever that describes your data.
- Reach for `PULP_TRACE_INSTANT_DYNAMIC` only when the runtime value is the
  thing you need to group or filter on. Same cost as
  `PULP_TRACE_SCOPE_DYNAMIC`: the bytes are copied per event and the name
  multiplies `slice.name` cardinality, which degrades the `GROUP BY name`
  presets.
- Same RT rule as every macro here: these wrap `TRACE_EVENT_INSTANT`, which
  locks a mutex on chunk rollover — **never on the audio thread's `process()`
  path**. Live DSP observability stays with the fixed-slot telemetry above.
- All three compile to nothing when `PULP_TRACING` is off.

---

<!-- Self-contained subsection; keep edits here local to minimize merge churn. -->
## GPU diagnostics on the timeline (`gpu_diagnostics`)

Dawn hands errors to a callback; Skia hands log records to a process-global
`SkLogHandler`. Both funnel through one sink —
`core/render/include/pulp/render/gpu_diagnostics.hpp` and
`core/render/src/gpu_diagnostics.cpp` — so a device error lands on the same
timeline as the frame that provoked it instead of living only in the log.

`emit_gpu_diagnostic(severity, source, message)` publishes one instant event:

- **Event shape:** a zero-duration slice named `gpu.diagnostic` on category
  `gpu`. Severity, source, and message ride along as debug annotations
  (`debug.severity`, `debug.source`, `debug.message`) — one interned name, so
  `GROUP BY name` still works and the variable text never inflates
  `slice.name` cardinality.
- **Sources** are stable, low-cardinality tags naming the producer:
  `dawn.uncaptured_error` (`gpu_surface_dawn.cpp`, `gpu_compute.cpp`),
  `dawn.device_lost` (`gpu_compute.cpp`), and `skia.log` (the Skia bridge).
- **Severity** is `GpuDiagnosticSeverity::{info, warning, error, fatal}`;
  `to_string()` gives the stable lowercase label the annotation carries.

**The log stays.** Every call site keeps its `runtime::log_*` call — a log is
what a user reads, a trace is what a timeline query joins against. A diagnostic
in the log but not the trace means the build had tracing compiled out or the
bridge was off, not that the event did not happen.

**The message is bounded, never allocated.** The Dawn uncaptured-error callback
fires on the render thread, so the sink copies the message into a 512-byte
stack buffer (`kGpuDiagnosticMessageLimit`) and truncates rather than touching
the heap. The full text still reaches the log; only the trace annotation is
cut. Render-thread-safe is not audio-thread-safe — it is still a
`TRACE_EVENT`, so it stays off the `process()` path like everything else here.

### Reading the events back

```bash
pulp trace query \
  "SELECT ts, \
          EXTRACT_ARG(arg_set_id, 'debug.severity') AS severity, \
          EXTRACT_ARG(arg_set_id, 'debug.source')   AS source, \
          EXTRACT_ARG(arg_set_id, 'debug.message')  AS message \
   FROM slice WHERE name = 'gpu.diagnostic' ORDER BY ts" \
  --trace /tmp/open.pftrace
```

Two gotchas the `trace-sql` skill covers in depth: the args are keyed
`debug.<name>`, not bare, and instant events genuinely have `dur = 0` — key
them off the name, never the duration (`dur = -1` means *incomplete*, a
different thing). The `trace-analysis` skill's GPU hints know these events and
treat a log/trace disagreement as a bridge-state question, not a missing event.

### Honest absence: stats and bridge state

A bridge that quietly emits nothing forever is indistinguishable from a quiet
GPU, so the sink reports its own state:

- `gpu_diagnostics_stats()` → `{emitted, traced, truncated}`. `emitted` counts
  every record handed to the sink **even in a `PULP_TRACING=OFF` build**, so
  the counter proves the call site ran where no Perfetto event can exist.
  `traced` counts what Perfetto actually got — always 0 in an OFF build. Read
  `emitted > 0, traced == 0` as "the sink ran; this build compiled the trace
  out", not "nothing went wrong". `truncated` counts messages cut at the
  512-byte limit.
- `skia_log_bridge_state()` → `{status, records_forwarded}`. Skia's log handler
  is process-global and **first-install-wins**, and Pulp loads into hosts that
  may use Skia themselves, so the bridge is polite: it never displaces an
  existing handler, and every outcome other than `installed` is a normal,
  reportable state, not an error:

  | Status | Meaning |
  |---|---|
  | `not_attempted` | nobody called an install entry point |
  | `installed` | this process owns Skia's handler; records flow |
  | `declined_handler_present` | the host installed its own handler first; theirs stands |
  | `declined_not_enabled` | the opt-in was absent; Skia untouched |
  | `unavailable_no_skia` | this build has no Skia; nothing to install |

  `installed` with `records_forwarded == 0` means Skia logged nothing — a
  different fact from `declined_handler_present`, where nothing could ever
  arrive. `skia_log_bridge_available()` separates "no Skia in this build" from
  "declined to".

Nothing installs the Skia bridge unasked: a host or app calls
`install_skia_log_bridge_if_enabled()` (or `install_skia_log_bridge()`, which
is itself the explicit opt-in), and a plugin build ships with the opt-in off.
The macOS GPU window host calls `install_skia_log_bridge_if_enabled()` once for
a primary (non-secondary) window, so a standalone app honours the opt-in
without app code. An installed bridge also copies each record into the text
log as `skia: [<severity>] <message>` — the Perfetto event is compiled out of a
`PULP_TRACING=OFF` build, so this copy is what a release log shows — capped at
`kSkiaLogTextLimit` (50) records per process; `log_gpu_diagnostics_summary()`
reports the remainder as `skia: N more records suppressed` plus a
`GpuDiagnostics: skia_bridge=… skia_records=… gpu_diagnostics_emitted=…
truncated=… skia_text_suppressed=…` line, which a headless screenshot run
prints when it captures.
The opt-in is satisfied by a `PULP_TRACING=ON` build or
`PULP_GPU_LOG_BRIDGE` set to `1`/`true`/`yes`/`on`; an explicit
`0`/`false`/`no`/`off` wins over the tracing build, so a tracing run can still
leave a host's Skia logging alone. A capture with Dawn diagnostics but no Skia
ones is therefore an ordinary outcome — check `skia_log_bridge_state()` before
suspecting a dropped event.

---

## Gotchas

> **Ring-buffer overflow → a silently empty or truncated trace.** The trace is a
> fixed-size in-memory ring. If it overflows during capture, older spans are
> dropped and the `.pftrace` comes back empty or partial — with no error. If a
> query returns nothing, suspect the capture before concluding the code was
> fast: `SELECT DISTINCT category FROM slice`. Fix by raising `--ring-mb` or
> shortening the capture window.
>
> **Traces flush only on graceful teardown or `stop`.** The in-memory ring is
> written to disk when the `PULP_TRACE_SECONDS` window elapses, on `pulp trace
> stop`, on `StandaloneApp` shutdown, or on a
> plugin format adapter's destroy path (VST3 `terminate` / AU dealloc / CLAP
> `destroy`). **A host crash loses the ring** — inherent to the in-process
> backend. An empty trace after a crash is expected, not a bug.
>
> **Never ship with `PULP_TRACING` on.** It is enforced: a Catch2 guard fails if
> a default configure defines `PULP_TRACING`, and the `pulp ship` symbol check
> refuses to package a binary containing Perfetto symbols without an explicit
> `--allow-tracing`. An 80 MB ring and a `.pftrace` written inside a customer's
> DAW is a support incident.
>
> **Trace files are dev artifacts.** They contain parameter names, plugin names,
> and file paths. They are local-only and never auto-uploaded (consistent with
> Pulp's analytics posture).
>
> **No `frame` spans is usually not a bug — check which host you got.** The
> render spans (`frame`, `paint`, `gpu_acquire`, `gpu_submit`, `gpu_present`)
> are emitted on the GPU paint path. An editor that is neither scripted nor
> declares `requires_gpu_host()` gets a CPU-raster host, paints correctly, and
> emits none of them. The adapter logs the decision at attach —
> `[plugin-gpu-host] adapter mode=autoui use_gpu=false wants_gpu=false` — and
> `mode=` is the first thing to read when a capture has input and layout spans
> but no frames. A CPU-raster editor's frame times are not comparable with a
> GPU capture's.
>
> **Render-span coverage is not uniform across hosts.** Only the Windows plug-in
> editor emits the full set. The Linux plug-in editor emits `gpu_acquire` (via
> the shared `PluginFrameRenderer`) but no host-level `frame`/`paint`; the macOS
> plug-in editor emits neither, because it has its own `render_frame()` with no
> trace sites — the macOS *standalone* host is the one with `frame`/`paint`. So
> a missing `frame` span on a macOS plug-in editor is a coverage gap, not a
> regression. The `trace-analysis` skill has the full matrix and a diagnostic
> ladder.

---

## Worked use cases

Only reproducible examples ship here — a demo that cannot be reproduced would
embarrass us. All three below are deterministic (bounded startup, or an offline
render). Live in-DAW real-time-dropout profiling is an **advanced/expert** path
with real caveats (non-deterministic, gated on RT-safety, and the profiler can
drop spans under the exact load you are chasing) — it is not a one-line novice
promise.

### Use case 1 — "Why is my plugin slow to open?" (the flagship)

```bash
# Trace the process that loads the plugin. For a DAW, set these on the DAW
# itself; for the standalone, on the standalone. Every category is recorded —
# the environment path has no category selector.
PULP_TRACE_PATH=/tmp/open.pftrace PULP_TRACE_SECONDS=20 <launch the host or app>
# ... open the plugin editor while the window is running ...
# The file flushes itself when the seconds elapse.
# Give /tmp/open.pftrace to an agent using the trace-analysis skill.
```

One-shot, main-thread startup laid out on a timeline: Dawn/Graphite device
init, Skia font-atlas build, QuickJS script eval, first layout +
`TextShaper::prepare`. The agent names the biggest one-time cost and whether it
is re-paid on every open. Bounded, deterministic, no real-time hazard — the
example we are most confident shipping.

A representative L1 answer:

> **Root cause:** first editor-open spends ~2.4 s; ~1.9 s of it is one-time
> GPU/text setup on the UI thread before the first frame, none of it cached
> between opens.
> **Breakdown:** Dawn + Graphite init ~620 ms, Skia font-atlas build ~540 ms,
> QuickJS script eval ~410 ms, first Yoga layout + `TextShaper::prepare` ~330 ms.
> **Evidence:** (1) a `gpu`/`render` pair brackets the ~620 ms init on the main
> thread; (2) `text` spans show the ~540 ms atlas build before per-label
> prepare; (3) the `js` eval span is ~410 ms, single-shot; (4) a second open
> repeats every span identically — nothing is reused.
> **Fix:** warm the Dawn/Graphite context and font atlas once per process (not
> per open) and cache the compiled JS module. Re-opens should drop below 500 ms.

### Use case 2 — "Find the slowest frames / why does the UI stutter when I move a knob?"

```bash
# Motion correlation currently requires an in-process fixture capture.
PULP_TRACE_PATH=/tmp/knob.pftrace PULP_TRACE_SECONDS=15 <launch the host or app>
# ... sweep the knob until the seconds elapse ...
# Run the trace-sql frame/layout queries against the flushed file:
pulp trace query "<SQL from trace-sql>" --trace /tmp/knob.pftrace
```

The fat slices are `TextShaper::prepare` firing every frame — the knob's value
label re-shapes text on each update instead of reusing cached widths
(`text_shaper.hpp` is built to avoid exactly this). The trace-sql
`pulp_layout_vs_paint` view gives the one-row-per-stage cost split.

### Use case 3 — "Why is my plugin using so much CPU?" (run offline for a reproducible answer)

```bash
# Deterministic: render a fixed clip through the plugin OFFLINE (the
# offline_process() path examples/trace-demo uses) — no live DAW, no dropouts,
# reproduces exactly.
PULP_TRACE_PATH=/tmp/dsp.pftrace PULP_TRACE_SECONDS=30 <run the offline render>
# ... offline-render a fixed MIDI/audio clip through the plugin ...
# Give /tmp/dsp.pftrace to an agent using the trace-analysis skill.
```

`AudioProcessLoadMeasurer` reports a calm ~40% average, but the flamegraph shows
one `dsp.node` (a per-voice oversampler) eating ~60% of every block — the mean
hid the per-node max. Because the render is offline and deterministic, the
answer reproduces exactly, so it is safe for docs. *(Live in-DAW DSP profiling
is supported as an advanced path with the caveats above.)*

### Use case 4 — "Which plugin in my chain is expensive?" (real plugins, and why the average lies)

`examples/trace-plugin-chain` is the runnable version of use case 3 on **real
example plugins**: it drives PulpGain → PulpEffect (a biquad filter) →
PulpCompressor through their actual `Processor::process()` code offline (via
`HeadlessHost`), one `dsp.node` span per plugin per block.

```bash
# Build the dev-only tracing examples and render the chain to a .pftrace.
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPULP_TRACING=ON
cmake --build build --target pulp-trace-plugin-chain -j"$(getconf _NPROCESSORS_ONLN)"
./build/examples/trace-plugin-chain/pulp-trace-plugin-chain 0.06 /tmp/chain.pftrace

# Attribute cost per plugin — the average and the steady state disagree:
pulp trace query \
  "select name as plugin, round(avg(dur)/1000.0,2) as avg_all_blocks, \
   round((sum(dur)-max(dur))/1000.0/(count(*)-1),2) as avg_steady_state \
   from slice where name in ('gain','biquad_filter','compressor') \
   group by name order by avg_all_blocks desc" \
  --trace /tmp/chain.pftrace
```

The trace catches a truth a scalar load meter inverts: `gain`'s *average* looks
like the worst offender, but nearly all of it is a one-time cold-start spike on
the first block (the first `process()` call warms caches and touches fresh
pages). In steady state the biquad filter is the real per-block hot node and the
gain is effectively free. The per-block trace separates one-time warmup from the
cost that actually recurs — the whole reason to reach for a trace over an
average.

---

## Keeping Perfetto current

The Perfetto SDK is a **dev-only, opt-in dependency** — fetched by pinned URL +
SHA-256 in `tools/cmake/PulpTracing.cmake` only when `PULP_TRACING=ON`, never
linked into a shipping build, never exported by `cmake --install`. You do not
need to do anything for a normal build; this section is for updating the pin.

**Moving to a newer Perfetto release.** Both the version tag and its hash are
CMake cache variables, so you override them from the command line without
editing the repo — pass a matched pair:

```bash
cmake -S . -B build -DPULP_TRACING=ON \
      -DPULP_PERFETTO_VERSION=v58.0 \
      -DPULP_PERFETTO_SHA256=<sha256 of that release's perfetto-cpp-sdk-src.zip>
```

The SHA is required alongside the version: bumping the version alone would keep
the old hash and `FetchContent` would fail the integrity check (by design — a
version/hash mismatch should never silently fetch unverified bytes). To build
against an already-unpacked local checkout instead of downloading, use CMake's
native escape hatch, no Pulp-specific flag needed:
`-DFETCHCONTENT_SOURCE_DIR_PERFETTO=/path/to/perfetto-sdk`.

**When Google ships a new Perfetto, does anything in Pulp break?** No — the pin
is exact, so an upstream release changes nothing until someone bumps the pin.
Perfetto is tracked in `tools/deps/manifest.json`, so
`python3 tools/deps/audit.py --check-upstream` flags the drift on the same
cadence as every other pinned dependency. Landing a new pin is the normal
dependency-update workflow: bump `PulpTracing.cmake` + `manifest.json`, and keep
`DEPENDENCIES.md` and `NOTICE.md` in sync (Perfetto is Apache-2.0; the
`melatonin_perfetto` prettifier port is MIT — both already carry their notices).

A developer who overrides the pin locally (the `-D` recipe above) is never
blocked by Pulp being behind: the override is theirs and works immediately,
whether or not the committed pin has caught up.

**The query tool is separate from the capture SDK.** Capture (above) compiles
the Perfetto SDK into a `PULP_TRACING=ON` build. *Querying* a `.pftrace` uses
Perfetto's prebuilt `trace_processor_shell` binary, which Pulp downloads and
SHA-256-verifies on first use — no `brew`/`apt`, nothing to install by hand. It
is a first-class entry in Pulp's cargo-like tool registry, so both of these
install the identical pinned artifact into `~/.pulp/tools/trace-processor/`:

```bash
pulp trace fetch                    # pre-fetch before an offline/air-gapped session
pulp tool install trace-processor   # same artifact, via the general tool surface
pulp tool info trace-processor      # version, install state, resolved path
pulp tool doctor trace-processor    # health check
```

The per-platform pins (version + SHA-256) live in
`experimental/pulp-rs/src/cmd/trace_fetch.rs`; the registry entry in
`tools/packages/tool-registry.json` mirrors the version + download URLs so
`pulp tool` can describe the tool without duplicating the hashes. A drift test
(`experimental/pulp-rs/tests/trace_processor_tool_test.rs`) fails if the two ever
disagree, so a Perfetto bump can't leave the tool surface advertising a stale
URL. `pulp trace query` auto-fetches on demand, so an explicit install is only
needed to pre-warm a machine that will later be offline.

## Never ship a traced build — and how the guard works

`pulp ship sign` and `pulp ship package` **refuse** an artifact built with
`PULP_TRACING=ON`. The runtime emits a retained sentinel byte-string into any ON
build; `pulp ship` scans the candidate bundle/binary for it and stops with a
clear error naming the offending file. `pulp ship release` inherits the guard
through its `package` step. Override deliberately with `--allow-tracing` (it
prints a loud warning and proceeds). This is the ship-time backstop to the
build-time guarantee that a default configure never defines `PULP_TRACING`.

---

## See also

- The `trace-analysis` and `trace-sql` skills under `.agents/skills/`.
- [Keeping a Vellum editor fast](vellum-editor-performance.md) — what to
  measure when comparing a Vellum editor with its Pulp-UI build.
- The `motion` skill and `docs/guides/motion-observability.md` — the
  what-changed complement to this where-time-went view.
