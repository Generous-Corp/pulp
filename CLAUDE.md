# CLAUDE.md

Start with the [code rules](docs/dev/code-rules.md). This file covers the remaining repository conventions.

## Outside contributions

Before Daniel approves the exact source and revision, read an outside
contribution's diff only. Do not fetch it into a worktree, check it out, build
or test it, cherry-pick or apply it, or adopt it onto an organization branch on
any fleet Mac, including inside a Tart guest. An in-repository branch is not
evidence of internal authorship. Follow `AGENTS.md` and
`.agents/skills/contrib-intake/SKILL.md`;
do not treat an action made with Daniel's shared GitHub login as his direct yes.

## Framework and SDK ownership

Pulp is an MIT-licensed cross-platform audio plugin and application framework built on C++20, Swift on Apple, and Skia on Dawn. The released Apple Silicon SDK uses Vellum. Other platforms use the in-tree view layer. See “Choosing a UI stack” and `VISION.md`.

Before adding a public header, follow the [SDK ownership checklist](docs/reference/sdk-public-surface.md). Reuse existing contracts, keep product code in consumers and document shared control routing, indexed help and consumer tests.

## Build & Test Commands

### Build type — Release is the default

**Always build Release unless you're actively investigating a bug.** A
Debug build of a GPU editor is dramatically slower than its
Release equivalent (no -O3, no NDEBUG, asserts live, no inlining of
canvas / Skia / Yoga / the JS engine) — slow enough that a UX-perceived
regression in a Debug build is almost always the build type, not the
code. A fresh `pulp build`/`dev`/`loop` configure pins `-G Ninja` (when on
PATH), `-DCMAKE_BUILD_TYPE=${PULP_BUILD_TYPE:-Release}`, and, in the source
checkout, `-DPULP_BUILD_EXAMPLES=OFF` unless `--examples` (`pulp design` turns
them on); an EXISTING dir keeps its generator and non-empty cached build type.

Rules of thumb:
- **Default**: `pulp build`, or `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release`.
- **Focused by default in a source checkout**: `pulp build`/`dev`/`loop`/`test`
  build and run only what the working diff affects (`pulp affected --json`
  shows it) behind a loud `FOCUSED: building 3/1708 targets …` line. `--all`
  restores everything, `--target` wins, `PULP_BUILD_FOCUS=0` disables, and it
  widens to `all` (saying why) for an empty diff, a build-system change, an
  unmapped C/C++ file, or >40% of the graph. **Focused green is not landing
  green** — pre-push and Shipyard build `all`; rules: `docs/reference/cli.md#affected`.
- **Flip to Debug only when**: stepping in a debugger, capturing fresh
  `runtime::log_info` traces, repro'ing a sanitizer hit, or running
  `validate-build.sh`; restore Release when the investigation ends.
- **Reconfigure gotcha**: shipyard / pre-push / rebase paths can silently reset a
  cache to Debug, and `pulp build` keeps a non-empty cached type; pass `-DCMAKE_BUILD_TYPE=Release` (or `PULP_BUILD_TYPE=Release pulp build`).
- **Verify before reporting a build is Release**: BOTH `grep '^CMAKE_BUILD_TYPE'
  build/CMakeCache.txt` (prints `Release`) AND `grep '^CXX_FLAGS '
  build/<dir>/CMakeFiles/<target>.dir/flags.make` (contains `-O3 -DNDEBUG`) must
  check out; the cache field alone is necessary-but-not-sufficient — it has been wrong by itself.
- **A struct-layout change must compile EVERYWHERE before shipping**: when a
  change alters the field layout of a struct that is brace-initialized
  positionally (adding/removing a field, swapping a `bool` for an `enum`), run a
  FULL `pulp build --all` — not just the named feature/parity targets — in the
  background (it exceeds a short foreground budget). It is the longest build
  anyone runs, so it most needs a governed *share* of the machine, not every
  core: `pulp build` (or `tools/ci/governed-build.sh cmake --build build`) does
  that; a raw `cmake --build … -j$(sysctl -n hw.ncpu)` does not. Stray positional
  inits in unrelated test files fail *closed* at compile time, so they are safe,
  but only a full build surfaces them; building a subset pushes the discovery to
  CI. A uniform macOS/Linux/Windows failure is the tell for a real compile miss,
  versus the macOS-only stale-build-dir ODR the `pulp-runner-ops` skill handles.

```bash
# Configure (first time or after CMakeLists.txt changes)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release

# Build only what your diff affects (default in a source checkout; governed
# job count); --all builds everything — do this before opening a PR
./build/pulp build

# Run all tests
ctest --test-dir build --output-on-failure

# Run an outer-loop clean validation in a detached worktree
./validate-build.sh

# Audit dependency pins / notice coverage
python3 tools/deps/audit.py --strict

# Audit current pins against upstream refs/tags
python3 tools/deps/audit.py --check-upstream --format markdown

# Run outer-loop validation locally and on any configured SSH hosts
python3 tools/deps/validate_hosts.py

# Run tests matching a pattern
ctest --test-dir build -R "Knob"

# Run a single test binary directly
./build/test/pulp-test-state

# Build a specific target
cmake --build build --target pulp-test-state

# Sanitizer build (ASan/TSan/UBSan)
cmake -S . -B build -DPULP_SANITIZER=address
```

**Builds take a share of a shared host, not the whole machine.** "Bounded" does
NOT mean "not infinite" — a `-j$(sysctl -n hw.ncpu)` / `-j$(nproc)` /
`--parallel $(getconf _NPROCESSORS_ONLN)` carries an explicit count and is still
the melt: it claims *every* core, so four concurrent agent builds on one shared
Mac request 4 × cores and starve each other — and the required `macos` gate
validating in one of those checkouts starves with them. The bound that matters
on a shared host is a *share*, and a share comes from the governor, never from
the hardware. **Prefer `pulp build`** (and `pulp dev` / `pulp loop`): they take
their `-j` from the tartci host lease when one is present, acquiring it before
building, so concurrent builds divide the host. Shipyard's `local` mac lane —
which does not go through the CLI — routes its raw `cmake --build` through
`tools/ci/governed-build.sh` for the same reason. Reach for a raw `cmake --build`
only for a one-off target, and give it a literal (`-j8`) or a derived share
(`-j$(( $(sysctl -n hw.ncpu) / 4 ))`), never an undivided core count.

Without a lease store — the ordinary single-machine / external-cloner case —
`pulp build/dev/loop` and the local-SDK build still bound themselves to
`min(cores, RAM_budget / 1.5 GiB)` (override with `PULP_BUILD_MEM_BUDGET_MB`), so
a build cannot fan out unbounded. That floor is a *memory* guard, not a fairness
one: on a big-RAM host the memory axis never binds and it resolves to the full
core count — fine for a solo builder, which is why the public repo needs nothing
more. Fairness under contention comes from the lease, not from this fallback.

`tools/scripts/build_parallelism_guard.py` (a ctest and a Shipyard gate) rejects
a bare `cmake --build … --parallel` (unbounded `make -j`) *everywhere*, and an
explicit-but-whole-machine core-count expansion on the surfaces it can classify
as shared: the ones agents copy from (`CLAUDE.md`, `.shipyard/config.toml`,
`.agents/skills/**`) plus `setup.sh`, the bootstrap every fresh worktree runs on
the box. It resolves one hop of variable indirection there, so assigning
`JOBS=$(sysctl -n hw.ncpu)` and passing `-j"$JOBS"` is caught too. It
does NOT scan `.github/workflows/**` for whole-machine — **not** because those
runners never share a box, but because a workflow's `runs-on` is resolved
dynamically (e.g. `${{ fromJSON(matrix.runs_on_json) }}`) and a static scan
cannot tell whether a leg is ephemeral or one of the shared self-hosted Studios
(the macOS matrix leg resolves to `PULP_LOCAL_MACOS_RUNS_ON_JSON` — the shared
Studios that host the required `macos` gate). In a workflow, bounding a
whole-machine build is therefore the **author's** job: route a self-hosted leg
through `tools/ci/governed-build.sh` (`build.yml`'s `Build` step + intel canary,
`examples-validation.yml`, `web-plugins.yml`, `format-baseline-diff.yml`). When
adding a build command anywhere, derive `--parallel`/`-j` from the governor: a
literal is a silent ceiling that survives a VM resize, a core count is the melt.

**External SDKs** (not committed, cloned at configure time or manually):
- VST3 SDK → `external/vst3sdk` (MIT, `git clone --depth 1 --branch v3.8.1_build_84`)
- AudioUnitSDK → `external/AudioUnitSDK` (Apache 2.0, `git clone --depth 1`)
- CLAP → fetched automatically via CMake FetchContent
- Skia → pre-built binaries in `external/skia-build/`

**CLI tool (source tree):**
```bash
./build/pulp build       # configure + build
./build/pulp test        # run test suite
./build/pulp validate    # run format validators (auval, clap-validator)
./build/pulp ship sign --identity "Developer ID Application: ..."
./build/pulp ship package --version 1.0.0
./build/pulp ship check  # show signing status
./build/pulp version             # show SDK and project version
./build/pulp version bump patch  # bump version
./build/pulp version check       # verify version consistency
./build/pulp forge catalog export --json  # emit selected-SDK Forge metadata
./build/pulp authority list              # list native source-of-truth routes
./build/pulp authority query dsp         # route one area to its owning registry/command
./build/pulp sdk install --local --profile forge-dev --print-path
                                # immutable arm64 SDK for local Forge iteration
                                # Forge configure must opt in; ship/release refuses it
./build/pulp dev --test          # watch + rebuild + test loop
./build/pulp build --watch       # watch + rebuild loop
```

For a cold task, use `pulp authority list` and then query an exact ID or alias;
the command points to the native authority without duplicating its capability
rows.

### Non-interactive signing + notarization (no keychain / 1Password prompt)

`codesign` / `notarytool` pop a macOS keychain "allow access" dialog or a
1Password prompt when the signing key is in the *login* keychain or notarytool
runs off a keychain *profile* — which wedges any headless / SSH / CI sign. The
hardened, codified solution:

```bash
pulp ship doctor                 # self-heal: dedicated signing keychain + validate .p8 (offline)
pulp ship doctor --check-online  # also prove the .p8 vs Apple (read-only) + refresh pulp-notary profile
```

`pulp ship doctor` (script: `tools/scripts/ensure_signing_ready.sh`, tests in
`tools/scripts/test_ensure_signing_ready.sh`) materializes a **dedicated signing
keychain** authorized for `codesign` via `set-key-partition-list` (never the
login keychain / 1Password), and verifies a **file-based App Store Connect `.p8`
notary key** (no keychain to lock or lose). `pulp ship sign` runs it as a
mandatory quiet preflight — and so does `tools/scripts/build_combined_installer.sh`
(the combined-installer path behind a plugin's `package.sh` / the planned
`pulp ship package --combined`), so an unattended combined-installer build signs
prompt-free without a manual `pulp ship doctor` first. Readiness requires the
dedicated keychain, full partition authorization, and a real timestamped
hardened-runtime signing probe. Any failure exits before production `codesign`;
there is no login-keychain or warn-and-continue fallback, and agents must never
ask for a password. The working recipe: sign from the dedicated keychain
with the identity hash + `--options runtime --timestamp` (inner dylibs/frameworks
first), then `notarytool submit --key <.p8> --wait`, `stapler staple`, `spctl
--assess`. **Secrets live in `~/.config/pulp/secrets/` (`keychain.env` +
`notary.env`), never in the repo**; env vars of the same name override the files.
If an older dedicated keychain's password has drifted, the doctor preserves it
and rebuilds a stable `*-unattended.keychain-db` sibling from the local P12; it
never overwrites the legacy keychain or falls back to login.

After the Rust CLI cutover, source builds produce `./build/pulp` as
the user-facing CLI and `./build/tools/cli/pulp-cpp` as the C++
delegate for commands that still live in C++.

**Note:** All plugin formats build and pass tests, including PulpSynth CLAP.

### Outer-Loop Validation Cadence

Use the normal incremental `build/` loop for most work, but periodically run a clean detached validation pass with `./validate-build.sh`.

- Run it after changes to `CMakeLists.txt`, `setup.sh`, toolchain/bootstrap logic, packaging/install/export code, dependency wiring, or cross-platform process/spawn code.
- Run it before landing broad or risky slices, even if incremental builds are green.
- Prefer the default quiet mode in agent loops so success stays silent and only failure logs appear.
- Use `./validate-build.sh --verbose` when a human is actively watching or when debugging the validator itself.

### Dependency Update Workflow

- Treat dependency changes as non-trivial work. Do them on a branch, never directly on `main`.
- `tools/deps/manifest.json` is the machine-readable dependency inventory and should be updated alongside any pin/version change.
- `python3 tools/deps/audit.py --strict --check-upstream` is the first check before and after a dependency bump.
- `python3 tools/deps/validate_hosts.py` is the local multi-host validation lane. It always validates locally and can also validate over SSH via `tools/deps/hosts.local.json`. For Skia/Dawn/V8 pin work, pass `--render-toolchain`: the local leg emits a structured provider/cache/capability/mixed-provider result, while Unix remotes prove their own immutable cache receipt and second-fetch no-download hit.
- Keep `DEPENDENCIES.md` and `NOTICE.md` in sync with the manifest whenever dependency inventory changes.
- For FetchContent dependencies, prefer exact tags or commits over floating branches on stable lanes. If a dependency is intentionally floating, call that out explicitly in the manifest and docs.

When asked to "check for dependency updates" or "update pinned binaries", use this sequence:
1. Run `python3 tools/deps/audit.py --strict --check-upstream --format markdown` to identify drift.
2. Bump only the chosen dependency pins on a branch, and update `tools/deps/manifest.json` plus any affected docs/notices in the same change.
3. Run `python3 tools/deps/validate_hosts.py` (with `--render-toolchain` for Skia/Dawn/V8 updates) and any risk-appropriate local tests before proposing a merge to `main`.
4. Merge only after the updated pins and validation results are explicitly summarized.

---

## Architecture

### Plugin Flow

A Pulp plugin is a `Processor` subclass. Format adapters (VST3, AU, CLAP) wrap it:

```
Developer writes:
  MyPlugin : Processor
    ├── descriptor()        → plugin metadata, bus config
    ├── define_parameters() → register params in StateStore
    ├── prepare()           → allocate resources at given sample rate
    └── process()           → real-time audio callback

Format adapters translate:
  VST3: PulpVst3Processor (SingleComponentEffect) ↔ Processor
  AU v2: PulpAUEffect (AUEffectBase) ↔ Processor
  AU v3: PulpAudioUnit (AUAudioUnit) ↔ Processor
  CLAP: PulpClapPlugin (clap_plugin_t) ↔ Processor
```

### Choosing a Processing Model (Processor vs SignalGraph)

Pulp has one DSP **authoring** model and one **composition** engine. Default to
the authoring model; reach for the graph only when routing is dynamic at run time.

- **Default to `Processor`** for any plugin, effect, instrument, MIDI effect, or
  agent-generated DSP. One plugin = one `Processor`; compose internal multi-stage
  DSP from `pulp::signal::*` helpers inside `process()`.
- **Reach for `SignalGraph` only when the routing itself is runtime-dynamic:**
  hosting external plugins, a user-editable rack/mixer/node-editor, or a topology
  loaded/saved as `.pulpgraph`. A graph node *wraps* a built unit — it is not a way
  to author DSP.
- **"Fixed topology" can still be complex.** Polyphony (synths/samplers),
  multi-bus inputs, sidechain, internal parallel/serial chains, mid/side,
  oversampling, and convolution are **all `Processor` concerns** — not reasons to
  reach for `SignalGraph`. Never express a one-in/one-out (or any fixed) chain as a
  graph without a stated runtime-routing reason.
- **Heuristic:** fixed at build time → `Processor`; edited/loaded at run time →
  `SignalGraph`.
- A `CustomNodeType` is a graph utility node, **not** a plugin authoring surface.

#### Bounded sample regions

Sample regions are a narrow, experimental extension of the canonical
`SignalGraph` for author-declared scalar DSP that must execute per sample while
remaining graph-editable. They do not add a second graph runtime or generated
DSP ABI; `GraphRuntimeExecutor` lowers an accepted region into the same prepared
runtime used by the graph and its baked processor. Every feedback recurrence
places an explicit `UnitDelay`; instantaneous cycles are refused. Promoted
values use the ordinary `StateStore` contract, and exact kernel versions,
boundaries, limits, and causality are proved before publication. Immutable
snapshot adoption retains state only for exact identities; changed identities
start fresh and old/new bindings cannot execute concurrently. See
`docs/guides/sample-granular-graphs.md` for the authoring and proof path.

Full guidance and reserved terminology: `docs/reference/processing-models.md`.
Run `python3 tools/scripts/processing_model_terms_lint.py` to check terminology.

When changing sample-region documentation or public examples, keep the guide,
reference pages, module index, capability-control projections, and installed
consumer example aligned. The focused documentation check is
`tools/check-docs.sh`; pair it with the processing-model terminology lint and
the installed `sample-region-allpass` consumer validation. A green docs check
does not establish graph reachability or format portability; those claims still
require the packet's independent runtime receipts.

### Choosing a UI stack (Vellum by default)

Pulp has one default UI stack and two opt-in alternatives. Like Processor and
SignalGraph, they are not rivals: pick the default unless a stated reason
applies.

- **The default is Vellum on Skia/Dawn.** This covers the in-tree `core/view` /
  scripted-UI path (moving to Vellum) and a Vellum UI package bound with
  `pulp_add_plugin(... UI <package>)`. New editors, imported designs and
  agent-written UIs use it.
- **RmlUi is opt-in.** It is an optional component in Vellum's standalone-buildable
  `rmlui/` subproject, off unless enabled. Use it only for a product that already
  ships RML/RCSS skins or Lua skin scripts, or when the developer asks for it.
  Never choose it on your own. Do not build on Pulp's frozen
  `pulp/view/rmlui_*` seam headers.
- **A native surface is for bring-your-own renderers**, such as an existing
  Metal renderer: `integrations/pulp-native` on macOS, only when the product
  already has its own renderer ([guide](docs/guides/native-surface-editors.md)).
- **Nobody compiles what they don't use.** A Pulp-only build must not fetch Skia,
  Dawn or RmlUi. A Vellum build must not fetch RmlUi. An RmlUi build must not
  need Skia or Dawn.
- **Don't mix stacks in one editor** without a stated reason, and never put a
  Dawn device and a privately owned GPU device in the same editor.

The default changes only by an explicit owner decision. Details:
[`rmlui`](.agents/skills/rmlui/SKILL.md) skill and
[`docs/guides/editor-host-contract.md`](docs/guides/editor-host-contract.md).

### Scripted plugin UIs — read the checklist BEFORE you write the UI

Load the [`view-bridge`](.agents/skills/view-bridge/SKILL.md) skill before writing or changing a JS/scripted editor with
meters, analyzers, modulation, animation or pointer drawing. The three costliest mistakes: a React commit per pointer move,
frame or data update (a full document re-apply each time); pushing per-tick data with `load_script` instead of
`dispatch_native_message`; an analyzer left on the `in_order` backlog policy, which overflows and blanks the spectrum.

### Measuring DSP — read the harness BEFORE you write the DSP

Pulp has **two mature measurement lanes**. Load the [`audio-harness`](.agents/skills/audio-harness/SKILL.md)
skill at the **start** of any DSP or audio-pipeline work — when you are choosing
acceptance gates, not only when something already sounds wrong. Most of what a
DSP task needs is already written; hand-rolling it is the default failure mode.

### Forge reachability is part of the DSP lifecycle

Landing or removing a musician-facing audio, MIDI, instrument, or timeline
capability includes classifying and updating its Forge exposure in the same
delivery slice. Internal implementation behind an unchanged higher-level
catalog is exempt, but must name that owner. The detailed lane, safe-control,
stable-ID, removal, and executable catalog-index contracts live in the
[`hosting`](.agents/skills/hosting/SKILL.md) skill under "`CustomNodeType`
pack" and bake-layer parameter injection.

| Lane | What | Use for |
|------|------|---------|
| **C++** — `tools/audio/analysis/` (lib `pulp-audio-analysis`, linked by the shipped CLI) + `test/support/` (scenario/stimulus/contract wiring) | Seeded generators, metrics, assertions (incl. `assert_null_near`), `RenderScenario` over `HeadlessHost` (offline render, SR×block matrix), contracts, Audio Doctor (frequency response, THD/THD+N), FFT + windowing | **Required per-PR ctest gates.** Fast, no venv, already CI-wired. |
| **Python** — `tools/audio/quality-lab/` (`pulp tool install audio-quality-lab`) | Null residual **with alignment** (`estimate_global_lag`/`local_align`), LTAS log-spectral distance (**phase-blind**), spectral flux/centroid, HNR, Theil-Sen slope, Kaiser-sinc resampling, license-guarded corpus + provenance, `regression_net` ratchet, opt-in ViSQOL/PEAQ layer (env-path, never bundled) | **Advisory/offline**: deep investigation, A/B packs, perceptual artifacts. **Cannot hold a required gate**: behind `PULP_AUDIO_QUALITY_LAB_GATE=OFF` + an operator-supplied interpreter, and its `quality-lab` label is excluded from the required lane. |

**The closed A/B loop — use it instead of asking a human to listen.** Pulp can
host a reference plugin offline, render it, render your candidate under identical
stimulus, and diff them per-detector with timestamps — agent-driven, no DAW, no
device, nobody listening. Every piece already exists:

```bash
# Reference and candidate, identical stimulus, offline (no DAW, no audio device)
pulp audio render --plugin Reference.vst3 --out /tmp/ref.wav  --duration-ms 2000 ...
pulp audio render --plugin Candidate.clap --out /tmp/cand.wav --duration-ms 2000 ...
# ONE curated axis per invocation (--profile, default tonal-balance), NOT timestamped
pulp tool run audio-quality-lab -- compare /tmp/ref.wav /tmp/cand.wav --profile added-hf
```

`compare` runs ONE axis, **no timestamps** (localized output: `run --out-dir`;
multi-axis: `regression-net`, which does NOT shell to `pulp audio render`).
`core/host/include/pulp/host/plugin_slot.hpp` + `offline_signal_graph_host.hpp` are the spine. See the
[`hosting`](.agents/skills/hosting/SKILL.md) skill. **Caveat:** `pulp audio render`
is bundle-only — an in-tree `Processor` must be rendered test-side via
`RenderScenario` and written to WAV first.

**What you point it at is a licensing decision, not a technical one.** Safe:
Pulp's own renders (old vs new), plugins we own, permissively licensed plugins
(record `license_id` via the lab's `corpus.py`), and hardware captures — measured
hardware behavior is *fact*, not copyrightable expression. Risky, and requires a
deliberate call: hosting a **commercial competitor's** plugin and iterating a
model until it matches — plugin EULAs commonly forbid reverse
engineering/benchmarking (hardware carries no such clause), and an automated
"iterate until it matches product X" loop drifts from measuring a fact toward
producing a derivative. Hold the repo's independent line.

Non-obvious things that cost real time when you don't know them:

- **Name the oversampler `Kind` in every anti-aliasing measurement.** Default
  `polyphase_iir` gives 94.8 dB (frequency-dependent delay); `linear_phase_fir`
  96/140 dB at constant latency. `fir_biquad` has only ~7 dB worst-case alias
  rejection, so a measurement that selects it is measuring the filter, not your DSP.
- **Deep-dynamic-range measurement is a window problem most windows cannot solve.**
  The `Window` enum ships **six** members (rectangular, hann, hamming, blackman,
  flat_top, kaiser), first side lobes −14/−31/−41/−57/−93/−124 dB. **flat_top buys
  amplitude accuracy, NOT dynamic range**; it, hann and blackman cannot gate
  −100 dBc at any FFT length. Only `kaiser` at β = 14 can, and only near the tone
  (a DC pedestal leaves bins 1-3 at ≈−66/−75/−92 dB through any window).
  **Prefer least-squares tone projection** — no leakage, off-bin frequencies, and
  **public API** not test-local: `fit_tone`/`tone_residual_db`/`measure_aliasing`
  in `audio_spectrum.hpp`, asserted `< -100 dB` in `test_oversampling_quality.cpp`
  (pinning `linear_phase_fir`+`pristine`+x16).
- **State every analyzer's detection floor, and keep gate thresholds above it.**
  A gate that passes because the measurement cannot see the failure is worse than
  no gate — it fails silently. And **prove the floor, don't derive it**: the usual
  analytic bound (~2σ from the residual) assumes a *white* residual, which is
  false exactly when it matters — aliases and distortion products are **discrete
  tones**, not noise, so the residual is sparse lines. Prove a floor with a
  **negative control**: run the identical measurement on a signal with the defect
  *removed* and show the reading collapses. A test that only asserts the computed
  floor is the analyzer grading its own homework.
- **`pulp audio render` is bundle-only** (`--plugin` via `PluginSlot`). An in-tree
  `Processor` is unreachable from the CLI/MCP/`regression_net` — test-side
  `RenderScenario` is the only path unless you render to WAV first.
- **`estimate_frequency()` is a zero-crossing detector** and its own doc disclaims
  harmonically dense material. It is not a pitch tracker; a saw will defeat it.
- **`test_golden_audio.cpp` is not a golden corpus** (computed expectations). The one
  committed reference is a byte-exact **determinism** fixture; no quality ratchet.
- **DSP perf is neither gated nor tracked by `bench_diff.py`** — it diffs UI/GPU
  frame-timing JSON, not DSP, and is referenced by zero workflows.
- **An offline render cannot hear a dropped buffer**: a DAW-only click at a transition is
  usually a per-callback cost spike; gate its operation counts (`audio-harness`).

### Plugin editors open content-first

`ViewBridge` mounts a scripted document inside the host's view-creation call and
presents it as the first frame, so that call is the host's placeholder time:
load with `load_deferrable()`, finish in `set_document_loaded_callback()`, and
declare `Processor::editor_prewarm()` so adapters compile/verify it at
instantiation. Rules: [`view-bridge`](.agents/skills/view-bridge/SKILL.md).

### Thread Model

- **Audio thread**: reads params via `std::atomic<float>` (relaxed), processes buffers, pushes meter data via `TripleBuffer`
- **UI thread**: reads meter data, polls param changes via `Binding::poll()`, updates widgets
- **Main thread**: plugin init, state serialization, file I/O

Sync primitives (in `core/runtime/`):
- `std::atomic` — single independent values (parameters)
- `SeqLock<T>` — coherent multi-field reads (transport state)
- `TripleBuffer<T>` — latest-value publication (meter data, large config swaps)
- `SpscQueue<T>` (CHOC FIFO) — ordered event streams (MIDI, UI commands)

### Parameter System

`StateStore` holds all params as atomic `ParamValue` objects. Format adapters sync bidirectionally:
- Host → plugin: adapters write to StateStore in process()
- Plugin → host: adapters snapshot values before process(), emit output events for any changes after
- UI → host: `Binding` wraps a param with gesture begin/end for undo grouping
- CLAP modulation: `get_modulated()` returns base + mod_offset

### Subsystem Map

| Subsystem | Path | Purpose |
|-----------|------|---------|
| platform | `core/platform/` | OS detection, types, Windows registry |
| runtime | `core/runtime/` | Logging, SIMD (Highway), XML, ZIP, HTTP, sockets, pipes, base64, crypto (mbedTLS), i18n, analytics, licensing, BigInteger |
| events | `core/events/` | EventLoop, Timer, CoalescedUpdater, InterprocessConnection, ChildProcessManager, NetworkServiceDiscovery |
| audio | `core/audio/` | BufferView, FormatRegistry (WAV/FLAC/MP3/OGG/AIFF/AAC), ChannelSet, OfflineProcessor, SystemVolume |
| music | `core/music/` | Dependency-light 12-TET pitch-class, scale, and chord value types |
| midi | `core/midi/` | MidiEvent, MidiBuffer (via choc::midi), MIDI CI (discovery, profiles, properties) |
| state | `core/state/` | ParamValue, ParamInfo, StateStore, Binding, StateTree, PropertiesFile, CachedProperty |
| signal | `core/signal/` | 30+ DSP processors, math, SIMD buffer, DryWetMixer, matrix, special functions |
| format | `core/format/` | Processor interface, VST3/AU/CLAP adapters, standalone |
| canvas | `core/canvas/` | 2D drawing API, TextShaper (PreText-style), AttributedString, RectangleList, ImageConvolution |
| view | `core/view/` | View hierarchy, widgets, themes, JS bridge, AudioBridge, accessibility interfaces |
| render | `core/render/` | WebGPU/Dawn surface, Skia Graphite context |
| osc | `core/osc/` | OSC 1.0 sender/receiver over UDP, bundles, address pattern matching |
| ship | `ship/` | Codesign, notarization, DMG/PKG creation, appcast |

### Text Shaping

Pulp uses a PreText-inspired text layout architecture (measure once, reflow forever):

- **`PULP_TEXT_SHAPING`** CMake option — default ON with GPU, OFF without
- `TextShaper::prepare()` — expensive: shapes text via SkFont/HarfBuzz, caches segment widths
- `TextShaper::layout()` — cheap: pure arithmetic over cached widths, no font calls
- HarfBuzz, ICU, and SkParagraph are bundled in the Skia pre-built binaries — no separate vendoring needed
- Fallback to character-width estimation when Skia unavailable

### Layout Model — Flex + Grid only (deliberate)

Pulp's layout primitives are **CSS Flexbox + CSS Grid**, carried by two engines: flex comes from **Yoga** (pinned `v3.2.1` via FetchContent in `tools/cmake/PulpDependencies.cmake`, not vendored under `external/`), and Grid is **Pulp's own** `core/view/src/grid_layout.cpp` — `yoga_layout.cpp` routes a `LayoutMode::grid` subtree away from Yoga entirely, because the pinned Yoga ships no grid track-sizing algorithm. CSS block flow, table layout, multi-column, floats, and print pagination are **out of scope by design**.

When implementing a feature or assessing a compat gap, **don't reach for layout primitives outside flex and grid**. If a property in `compat.json` is marked `wontfix` because it requires block/inline/table/multi-column/float/print primitives, that's the architectural ceiling — not a bug to fix. Reasons:

1. **Yoga is the engine.** Adding non-Yoga layout means either a parallel layout engine (double maintenance) or block/table/columns reimplemented over Yoga (massive refactor).
2. **React Native parity.** RN is Flexbox-only, so its layouts fit inside this model. `@pulp/react` and the JS bridge depend on this contract.
3. **GPU-first render pipeline.** Skia/Dawn favor a single tree-walk layout pass; multi-pass sequential algorithms (block flow, table cell auto-sizing, multi-column balancing, float wrap, paginated layout) don't compose with the render pipeline cleanly.
4. **Use case is structured panels.** Pulp targets audio plugin UIs + cross-platform apps — knobs, faders, side panels, popovers. Newspaper columns and complex tables are not real Pulp use cases.
5. **Modern design tools output flex/grid.** Figma, Stitch, v0, Pencil all produce flex containers + grid as their default layout primitives. Tooling alignment matters for the design-import path.

The honest tradeoff: Pulp will never be a general-purpose web browser. It IS the right shape for cross-platform native UI. CSS coverage at ~95% raw / ~100% on non-OOS denominator IS the architectural ceiling, not a goal to push past by adding layout primitives.

For the user-facing version of this rationale, see `docs/reference/layout-model.md`.

---

## Repo Standards

This repo will be open-sourced. Every commit, every file, every directory name should reflect that. No throwaway code on main. No "WIP" commits. No embarrassing history.

### Decisions contract — read before changing fleet/CI config

Settled build-system / CI / release-automation decisions live in
[`.agents/contract.toml`](.agents/contract.toml) — schema-versioned, layered
(generic `default` layer + a `pulp` overlay), agent-neutral (the same file
Codex reads; named directly in `AGENTS.md`). Each row was bought with an
incident, and several — the merge queue, bump-at-merge, auto-rebase — were
re-proposed by past agents and cost a planning cycle each. Before proposing or
writing a change to CI/fleet config, read the relevant rows and honor them:

```bash
python3 tools/scripts/decisions_contract.py --mode list                          # all rows
python3 tools/scripts/decisions_contract.py --mode surface --base origin/main    # rows your diff touches
python3 tools/scripts/decisions_contract.py --mode validate                      # schema-check the file
python3 tools/scripts/decisions_contract.py --mode probe --landing-json <f>      # probed rows vs `shipyard landing --json` (--live: manual only)
```

Reversing a decision requires first proving its motivating incident class can no
longer occur (Step Zero). The read surface plus the SessionStart/PostToolUse
hooks (`hooks/scripts/decisions-contract-*.sh`) are advisory context only,
scoped to fleet/CI config paths and a clean no-op for external contributors —
the authoritative block is the CLI `validate` gate plus CI required checks, not
a hook. Non-obvious "wrong-looking" rows are scar tissue; find the incident
before proposing removal.

`tools/scripts/docs_noise_lint.py` guards the repo against stale workflow breadcrumbs in long-lived docs and comments.
Long-lived docs and source comments should explain current behavior, invariants, and upstream/vendor quirks — not workflow history.
Transient issue/PR/wave/handoff references belong in `planning/`, `docs/migrations/`, `docs/reports/`, or the changelog.

**This applies to source code too — comments AND test names/tags, not just docs.** Do NOT write phase/PR/issue/wave/handoff breadcrumbs in `core/`, `test/`, or any shipped source. Specifically forbidden in code: `(Phase N)` / `Phase N will…` / `4f`-style sub-phase labels, `[phaseN]` Catch2 tags, "sub-PR"/"slice N of", and bare `#1234` issue/PR references. Write the comment as a present-tense statement of what the code does or a neutral capability note (e.g. "feedback needs a previous-block slot" — not "Phase 4d adds feedback"). A test tag should say what it covers (`[parity]`, `[rt-safety]`), never which session shipped it. The phase/PR narrative goes in the **commit message** and the **planning submodule**, where reviewers expect it. (`docs_noise_lint.py`'s diff-scoped scan enforces this — for docs/skills across the working tree, and for **source comments and test tags** (`core/`, `examples/`, `tools/`, `test/`, `apple/`, `inspect/`, `ship/`) on changed/added lines only, so the historical backlog never blocks. It is comment-aware (only `//`, `/* */`, and `#` comment text, plus string-literal Catch2 `[tag]`s — never code). Runs in the pre-push hook (report mode, enforcing-by-default); demote with `PULP_DISABLE_PREPUSH_GATES=1`. Escape a legitimate line with an inline `docs-noise-lint: skip <reason>` comment.) The `code-comments` skill has the full forbidden/keep/rewrite guidance with concrete examples and a pre-commit `rg` self-check — consult it before adding comments.

### Expose the Pipeline, Not Just the Endpoints

When a class computes an intermediate that is meaningful on its own — filter
coefficients, a frequency response, an envelope shape, a bin→Hz mapping, a
value↔normalized transform — and that intermediate is derivable without the
class's mutable state, it MUST be reachable as a public pure function or
returned value. Not sealed inside a private method, and not reachable only by
pushing samples through `process()`.

The test: **could a widget, a test, or another subsystem correctly draw or
verify this stage without running audio through it?** If not, the stage is
sealed — and someone will eventually re-derive it, wrong.

That is not hypothetical. `EqCurveView` shipped for months drawing a Gaussian
bell for *every* EQ band type (a low-pass rendered as a symmetric bump) because
`Biquad` had no coefficient accessor and `FilterDesign`'s output could not be
loaded into a `Biquad` — so there was no path from a band to its curve, while
the correct evaluator sat unreachable in `iir_design.hpp`. Every existing test
passed, because they all checked band bookkeeping and none checked the curve.

The canonical in-repo example of the right shape is `canvas::TextShaper`:
`prepare()` returns the expensive intermediate (`PreparedText`) as a public
value, and `layout()` is cheap arithmetic over it — measure once, reflow
forever. `state::NormalisableRange` and `signal::frequency_response` follow the
same pattern.

Practical rules:
- When adding a DSP class, ship the pure "what does it look like" function
  (`coefficients()`, `magnitude_db()`, `level_at()`) in the same PR as the
  stateful "push samples through it" method.
- A `core/view` widget must never contain filter, envelope, or spectrum math
  that `core/signal` does not export. `std::log10` / `std::exp` / `std::pow`
  inside a `core/view/src/` paint path is a smell worth grepping for.
- If a doc comment shows an API seam, that seam must actually compile.
  `filter_design.hpp` advertised `biquad.set_coefficients(coeffs)` for months;
  the overload did not exist.

### Verify Against Code, Not Planning Docs

When assessing what features exist or what claims are accurate, **always check the actual code on the current branch** — never trust planning documents, phase trackers, or status files as the source of truth. Planning docs describe intent; the code describes reality. If there is a conflict, the code wins. This applies to:

- Feature status assessments (check `git ls-tree`, read source files)
- Capability claims in docs (verify against actual implementations)
- Phase completion judgments (check what's merged to main, not what a planning doc says)

Run `git ls-tree -r --name-only origin/main <path>` or `git log --oneline origin/main -- <path>` to verify claims before reporting them.

### Pair every NEGATIVE finding with a control that must return non-zero

**A measurement aimed at the wrong target almost never errors. It succeeds and returns empty.**
So "0 results", "not found", "nothing running", "the queue is empty" is ambiguous by
construction: it means *either* the thing is absent *or* you measured the wrong thing. Nothing in
the output distinguishes those, and the wrong one is the one that reads as a clean, confident
finding.

**The rule: before reporting any absence, run a second query on the SAME instrument and the SAME
target that MUST return non-zero. If the control also returns zero, your instrument is broken —
report nothing.**

Four real instances, each caught only by the control — the first three from a single night, each
by a different agent:

| what was run | what it returned | what was actually wrong |
|---|---|---|
| `rg -l "merge-stall" .github/workflows/` | 0 files → "the workflow does not exist" | the worktree was on a feature branch, not `main` |
| `strings $(which shipyard) \| grep …` | 0 hits → "Shipyard does not consume this" | `which` resolved to a shell function; `strings` read nothing |
| `git ls-tree origin/main …` | 0 files → "the path is empty" | cwd had drifted into the `planning` submodule |
| `check.py \| tail -15` then `echo $?` | 0 → "the check passed" | a pipeline's status is the LAST command's; the checker exited 1 while printing the failures |

In the first case the control was *present but misread*: `runs-on` matched 56 files, which looked
like a healthy instrument — but the same control returns 72 on `main`. **A control that returns
non-zero only proves the tool ran. Compare its COUNT against the expected target** when the two
could differ.

**And a control must be sensitive to the SPECIFIC failure you fear, not merely non-zero.**
`ssh m3 'command -v shipyard …'` reported MISSING (it was installed); its control
`command -v ghapp` printed `present` — but `ghapp` is a shell *function*, which resolves
regardless of PATH, so the control could not fail the way the probe did. **A control that
would still pass when the instrument is broken in the way you fear is decoration.** State
each control's blind spot. For fleet probes don't hand-roll it:
`tools/fleet/probe_remote.py --hosts m1,m3 <tool>` (login shell, PATH scan for a real file,
exits 3 rather than claiming a false absence).

Practical forms:

```sh
# absence in the repo — measure the REF, never the working tree
git grep -c "<pattern>" origin/main -- <path>     # the finding
git grep -c "<a-pattern-that-must-exist>" origin/main -- <path>   # the control

# absence of a live resource — a level value cannot prove "never"
# one reading of an empty queue / idle pool / zero count is a SNAPSHOT.
# To claim "never", sample over time or find the mechanism that forbids it.

# "no failures" from a filtered command — a pipeline exits with its LAST
# command's status, so a filter reports ITS success, not the checker's.
some_check.py | tail -15; echo $?      # 0 even when some_check.py exited 1
some_check.py; echo $?                 # measure it unpiped, or:
set -o pipefail                        # the pipeline now fails as a whole
# PIPESTATUS can work too, but it has two failure modes that are themselves
# silent: the name differs by shell (bash ${PIPESTATUS[0]}, zsh
# ${pipestatus[1]}) and the wrong one expands to EMPTY rather than erroring;
# and the NEXT command resets it — in bash even `rc=$?` does.
```

**A destruction or absence claim deserves MORE verification than a routine one**, not less — it
is precisely the claim others will act on without re-checking. Before asserting something was
lost, look for the second copy (workflow artifacts, a branch ref, a cache) rather than inferring
its absence from not having looked.

### Structure

```
pulp/
├── CLAUDE.md              # This file
├── VISION.md              # Public manifesto
├── LICENSE.md             # MIT
├── README.md              # Public-facing, concise
├── NOTICE.md              # Third-party attribution
├── DEPENDENCIES.md        # Tracked dependency inventory with licenses
├── CMakeLists.txt         # Root build
│
├── core/                  # Cross-platform C++ subsystems. `pulp authority list` and
│                          #   docs/reference/modules.md route to them. canvas/,
│                          #   render/ and view/ are frozen while UI moves to Vellum.
├── integrations/          # Editor seams: pulp-vellum*, pulp-native, rmlui-native
├── apple/                 # Swift subsystems and Package.swift (Apple only)
├── inspect/               # Component inspector
├── tools/                 # Build tooling, CMake modules, scripts, templates
├── test/                  # Test framework and harnesses
├── ship/                  # Packaging, signing, distribution
├── ci/                    # Coverage surface/target maps, visual-harness Dockerfile
├── .claude-plugin/        # Claude Code plugin manifest (commands in .claude/commands/,
│                          #   skills in .agents/skills/, hooks in hooks/)
├── examples/              # Example projects
├── external/              # Third-party dependencies (vendored or fetched)
├── docs/                  # PUBLIC documentation (getting-started, API, guides)
└── planning/              # Private submodule (pulp-planning) — specs, roadmaps, assessments
```

### What Does NOT Go in the Public Repo

Internal planning — capability assessments, feature specs, roadmaps, phase tracking, and design exploration — lives in the `planning/` submodule (private repo `pulp-planning`). This separation keeps the public repo focused on code, docs, and examples.

```
planning/            # Private submodule — specs, assessments, roadmaps, research, phase tracking
```

When a phase completes, its spec moves to `planning/archive/`. Status is tracked in `planning/STATUS.md`. The `planning/` submodule is optional — external cloners can build and use Pulp without it.

---

## Development Methodology

### Branch Model

- **`main`** — always clean, always builds, always passes tests. Every commit on main should be something we're proud of.
- **`explore/*`** — exploration branches for prototyping uncertain ideas. Created in worktrees. Never merged directly to main.
- **`feature/*`** — the default branch for non-trivial implementation work. Use this for focused features, fixes, and polish slices.
- **`develop/*`** — integration branches for complex, multi-piece features that need extended testing before merging to main. Feature branches merge to the develop branch first via PR; the develop branch merges to main at phase boundaries after full CI validation. Same quality bar as main.
- **`phase/*`** — optional name for a larger, spec-driven feature branch tied to a concrete planning document. This is a special case of feature work, not a separate workflow.

### Default Branch Discipline

- Default to a branch for any non-trivial change. Use `feature/*` unless the work is large enough to deserve a spec-driven `phase/*` branch or a `develop/*` integration branch.
- Treat `main` as a landing branch, not a scratch branch.
- **Never push directly to main. No exceptions.** Every change must go through: branch → PR → CI green → merge.
- Before merging to `main`, have high confidence the slice is stable: targeted tests pass, higher-risk changes get a clean detached validation pass with `./validate-build.sh`, and docs/status stay in sync.
- When multiple people or agents are active in the repo, prefer branches and worktrees even for medium-sized changes to reduce accidental breakage and merge confusion.

### Workflow: Exploration → Validation → Landing

1. **Explore** — create a worktree on `explore/topic`. Prototype freely. Use ralph-loop for iterative development. Break things. Learn.
2. **Validate** — when the exploration proves out, write a spec (in `planning/`). Define acceptance criteria. Write tests.
3. **Plan** — create `feature/name` from main for ordinary implementation, or `phase/name` if the work is large and tied to a planning doc. Implement against the spec when one exists. Follow the spec, don't freestyle.
4. **Test** — all tests pass, all validation criteria met, code reviewed.
5. **Land** — PR to main. Squash or rebase for clean history. Delete the worktree.

If an exploration doesn't work out, delete the worktree. No trace in main. No embarrassment.

### Parallel Work via Worktrees

Use git worktrees aggressively for parallel development:

Full Pulp worktrees and their build directories are not temporary-file-sized:
**never put them under `/tmp` or `/private/tmp`**. Use
`PULP_WORKTREES_ROOT` when the host declares it; otherwise use a sibling of the
primary checkout as shown below. This is a per-machine storage decision:

- M3 (`Daniels-Mac-Studio-m3`, formerly `Daniels-Mac-Studio`) must declare
  `PULP_WORKTREES_ROOT=/Volumes/Workshop/Code/agent-worktrees`; m5s (`Daniels-M5-Studio`,
  `Daniels-Mac-Studio-m5`) must declare `/Volumes/Atelier/Code/agent-worktrees`. Stop
  rather than falling back if that volume or declaration is unavailable; code, builds,
  and Tart VMs live there so the internal boot disk cannot fill.
- M1 and M5 intentionally use their internal disk (sibling of the primary checkout).

Before creating parallel lanes, report the resolved root and current free
space. Do not move an active worktree; let its build finish, capture its git
state/results, then remove that worktree through `git worktree remove`.

```bash
# M3/m5s: exported persistently by the host; M1/M5: sibling default.
case "$(hostname -s)" in Daniels-Mac-Studio|Daniels-Mac-Studio-m3) vol=/Volumes/Workshop ;;
  Daniels-M5-Studio|Daniels-Mac-Studio-m5) vol=/Volumes/Atelier ;; *) vol= ;; esac
if [ -n "$vol" ]; then
  : "${PULP_WORKTREES_ROOT:?this host requires PULP_WORKTREES_ROOT=$vol/Code/agent-worktrees}"
  [ "$PULP_WORKTREES_ROOT" = "$vol/Code/agent-worktrees" ] || { echo "worktree root must be $vol/Code/agent-worktrees" >&2; exit 1; }
  mount | grep -F " on $vol (" >/dev/null || {
    echo "$vol is not mounted; refusing to create an internal-disk fallback" >&2
    exit 1
  }
else
  PULP_WORKTREES_ROOT="${PULP_WORKTREES_ROOT:-$(dirname "$(git rev-parse --show-toplevel)")}"
fi
mkdir -p "$PULP_WORKTREES_ROOT"
df -h "$PULP_WORKTREES_ROOT"

# Create exploration worktree
git worktree add "$PULP_WORKTREES_ROOT/pulp-explore-render" explore/render-engine

# Create phase implementation worktree
git worktree add "$PULP_WORKTREES_ROOT/pulp-phase-audio" phase/audio-io

# List active worktrees
git worktree list

# Clean up after landing
git worktree remove "$PULP_WORKTREES_ROOT/pulp-phase-audio"
```

Multiple explorations can run simultaneously. Multiple phases can be implemented in parallel if they don't share subsystems. The worktree-manager plugin handles this.

Every long-lived worktree must also record its continuity state in the shared
Git config. Do this immediately after creation, update it whenever work moves to
another branch/worktree/session, and set the final disposition before removal:

```bash
tools/scripts/worktree_lineage.sh mark --status active --owner "<agent/session>" --note "<goal>"
tools/scripts/worktree_lineage.sh mark --status superseded --successor "<branch, path, or handoff>"
tools/scripts/worktree_lineage.sh mark --status merged --pr "https://github.com/.../pull/123"
tools/scripts/worktree_lineage.sh mark --status archived --archive "/durable/path/topic.bundle"
tools/scripts/worktree_lineage.sh list
```

The record is branch-local but stored in the repository's common Git config,
so sibling worktrees can discover it and it survives worktree removal as long
as the local branch is retained. `superseded` requires a successor; `merged`
requires a PR unless exact-head ancestry into `origin/main` is provable; and
`archived` records the archive SHA-256. A `merged` record without a PR URL is
valid but proves less than one with it: a squash-landed head is not an
ancestor of `origin/main`, so only the PR can prove it landed, and the build
reaper below reads that proof from the record. Close records out with the PR
URL, or run `tools/scripts/worktree_lineage.sh reconcile`, which derives it
from `origin/main`'s own merge commit (zero API calls) for every registered
worktree nobody marked. Never remove a dirty or active worktree.
For old clean unmerged work, retain the local branch and either prove an exact
remote ref or create and verify a complete `git bundle` before removal.
Lineage metadata is a discovery aid, not deletion authorization: always recheck
live cleanliness/activity and the exact merge, remote-ref, or bundle proof.
The Claude plugin and Codex project hook read this shared metadata at every
session start. Exact active records are silent; superseded, merged, archived,
detached, stale-SHA, and unclassified worktrees inject a warning before the
agent begins. A superseded warning is a stop sign: move to its recorded
successor rather than continuing in the old checkout.

Fresh worktrees must use the shared dependency path delivered by the normal
Pulp workflow. Prefer `pulp build`, `pulp dev`, or `pulp loop`: a cold or
pin-stale source checkout bootstraps immutable dependency sources into the
machine-wide FetchContent cache and links the checkout to them. Before a raw
CMake configure in a source worktree, run `./setup.sh`; do not copy another
worktree's `external/`, `_deps`, or build directory. Compiled objects and
generated files remain per-worktree and must be removed with the worktree when
its lineage is complete.

When creating a fresh worktree for a task that references `planning/`, initialize the planning submodule before reading specs or handoffs:

```bash
git submodule update --init planning
```

If a named planning file is still missing after initialization, verify the current planning checkout or source planning repo before treating the file as nonexistent.

Fresh worktrees may also have only `external/skia-build/` headers and
`VERSION.md`, without the platform static libraries. For work that needs
Skia raster determinism, first check for a populated `SKIA_DIR` or reuse the
primary checkout's cached `external/skia-build` when it has the required
`*-gpu/lib/Release` libraries. Skia-dependent smoke tests should either run
against that locked cache or skip with a clear "locked raster dependency not
installed" reason; they should not replace the Skia render proof with a fake
or unrelated renderer.

**GPU-host gotcha** (added 2026-05-19 after burning ~3h debugging it):
when `PULP_HAS_SKIA` is FALSE, `WindowHost::create()` on macOS returns the
CPU-only `MacWindowHost` instead of `MacGpuWindowHost`. The CPU host does
NOT override `set_design_viewport()` / `set_fixed_aspect_ratio()` — both
become base-class no-ops. The design-tool example and any runtime-import
host that depends on viewport-pin + aspect-locked uniform paint scale
becomes silently broken: content renders at native size, dark fill is
visible past the design surface, drag-resize feels weird. Before tuning
*anything* in `set_design_viewport`, `windowWillResize:toSize:`, or
`compute_design_viewport_transform`, verify the binary actually contains
`MacGpuWindowHost`:

```bash
nm build/examples/design-tool/pulp-design-tool 2>/dev/null \
  | grep -q MacGpuWindowHost && echo OK || echo "FAIL: CPU-only build"
strings /tmp/MyApp.app/Contents/MacOS/MyApp-Bin \
  | grep -F "[gpu-host]" && echo "OK" || echo "FAIL: CPU-only build"
```

The `pulp-design-tool` example hard-fails CMake configure without Skia
and refuses to run at startup (`EX_CONFIG`, code 78) as belt-and-
suspenders. See `.agents/skills/import-design/SKILL.md` for the recovery
recipe.

For the visual-harness Docker smoke, prefer
`tools/harness/visual/docker-build.sh` over a raw `docker build`. The wrapper
uses the pinned `linux/amd64` Skia archive and a reusable local buildx cache
under `~/.cache/pulp/visual-harness/buildx`; the Dockerfile also keeps
BuildKit cache mounts for apt packages, the Skia release zip, and pip wheels.
That cache is intentionally machine-local, so repeated runs from new worktrees
or SSH hosts on the same machine should reuse downloaded inputs.

For future visual fixtures that need interaction or screenshots, reuse Pulp's
existing hooks before adding platform-specific automation: drive views with
`View::simulate_click`, `simulate_drag`, and `simulate_hover`; capture headless
view trees with `pulp::view::render_to_png` / `render_to_file`, or live host
surfaces with `WindowHost::capture_png()`. Non-Apple platforms require a
registered screenshot provider via `set_screenshot_provider()`, so cross-
platform tests should install that provider or report a clear unsupported skip.
When macOS rendering is the product risk, run the local arm64-darwin smoke in
addition to the Docker smoke; Docker proves the dependency recipe, not Apple's
screenshot or live-window capture paths.

### Status Tracking

Status is tracked in `planning/STATUS.md` (private submodule). Phase specs live in `planning/` with goals, deliverables, acceptance criteria, test plans, and notes. After writing or updating files in `planning/`, always commit and push to the planning repo.

---

## Planning & Internal Docs

The `planning/` directory is a private git submodule (`pulp-planning`). All internal documents go here — never in the public repo.

### What goes in `planning/`

- **Feature specs** — detailed plans for upcoming work
- **Roadmaps and phase tracking** — STATUS.md, phase plans
- **Design exploration** — architecture proposals, workflow designs

### What goes in `planning/research/`

- **Capability assessments** — evaluating what Pulp needs to improve
- **Technology evaluations** — library reviews, framework studies
- **Proposals** — package manager concepts, integration strategies
- **Reference material** — notes from studying other implementations

### Workflow

When creating or updating planning documents:

1. Write files to `planning/`
2. Commit in the planning submodule: `cd planning && git add . && git commit`
3. Push to the planning repo: `git push origin main`
4. Optionally update the submodule pointer in the parent repo

Never create branches or worktrees on the public repo for planning work. Write directly to the submodule.

### Language guidelines

Planning docs should use neutral, professional language:
- "Capability assessment" not "competitive analysis"
- "Feature evaluation" not "gap analysis against [project]"
- "Reference implementation study" not "reverse engineering"
- Focus on what Pulp needs, not on critiquing other projects

---

## Dependency Management

### CHOC-First Policy

Before implementing common C++ utilities, check if [CHOC](https://github.com/Tracktion/choc) already provides it. CHOC is vendored in `external/choc/`, MIT-licensed, and is Pulp's preferred utility layer.

CHOC already provides:
- **MIDI**: `choc::midi::ShortMessage`, note/CC helpers
- **JSON**: `choc::json`, `choc::value`
- **Audio file I/O**: `choc::audio::AudioFileFormat` (WAV, FLAC, OGG)
- **Lock-free containers**: `choc::fifo::SingleReaderSingleWriterFIFO`
- **String utilities**: `choc::text` (trim, split, contains, replace)
- **JavaScript**: `choc::javascript::QuickJSContext`

When writing new code, prefer a CHOC utility over a hand-rolled equivalent. Only implement custom when CHOC doesn't cover the need or when performance requirements demand a specialized implementation (e.g., SIMD FFT).

### DEPENDENCIES.md

Every third-party dependency is tracked in `DEPENDENCIES.md` at the repo root:

```markdown
# Dependencies

| Name | Version | License | Bundled | Purpose | Added |
|------|---------|---------|---------|---------|-------|
| Dawn | main | BSD-3-Clause | FetchContent | WebGPU rendering | 2026-03-xx |
| Skia | m130 | BSD-3-Clause | FetchContent | 2D GPU rendering | 2026-03-xx |
| QuickJS | 2024-02-14 | MIT | Vendored | JS engine | 2026-03-xx |
| Catch2 | 3.x | BSL-1.0 | FetchContent | Testing | 2026-03-xx |
```

### License Policy

- **Allowed for repo-distributed code:** MIT, BSD (2/3-clause), Apache 2.0, ISC, zlib, BSL-1.0, public domain
- **Not allowed in repo or shipped artifacts:** GPL, LGPL, AGPL, SSPL, proprietary, any copyleft
- **Review required:** MPL-2.0 (weak copyleft, case-by-case)
- **Optional vendor SDK carve-out:** AAX, ASIO, and similar SDKs may be supported only when they stay off by default, outside the source tree, developer-supplied under the user's own agreement, never committed, never exported by `cmake --install`, and never required by public CI.

Before adding ANY bundled or redistributed dependency: check its license, add it to DEPENDENCIES.md, verify compatibility with MIT release. No exceptions.

### Attribution Ordering

DEPENDENCIES.md and NOTICE.md entries are always sorted **alphabetically by name**. When adding a new dependency, insert it in the correct alphabetical position — don't append to the end. This applies to both manual additions and `pulp add` / `pulp audit` operations.

---

## Tool Registry

Pulp ships tools for the jobs agents most often hand-roll — comparing a render
against its design source, scoring an import, proving what a plugin emitted.
They already existed the day an agent wrote its own PIL crop script to do one of
them: the guidance wasn't missing, it was buried and contradicted. So the
registry below is generated into this file, which is always in context, and
`docs/status/tools.yaml` is its source of truth.

The manifest is enforced by `tools/scripts/tools_registry_check.py` (run from
`tools/check-docs.sh` and the `tools-registry-check` ctest): every entry's path
and invocation must resolve, and every agent-invocable entry point under the
swept directories must be registered or explicitly excluded — so a new tool
can't go missing. **Adding a tool means adding its entry**, then
`python3 tools/scripts/tools_registry_check.py --write`.

<!-- generated:start id=tools-digest -->
### Registered tools — check before hand-rolling

**These already exist. Do not write a script that does one of these jobs.**
Full detail (inputs, outputs, owning skill): `docs/status/tools.yaml`.
Reach for the tool whose *use when* matches your need; open its `skill`
for the real guidance. If nothing here fits, say so — then hand-roll.

**visual-compare** — compare a render against its source / a baseline
- Regression-guard the native design path — run it after touching capture, lowering or paint. → `tools/import-validation/check_agent_panel_invariants.py`
  - ⚠ **Cannot see:** Skips rather than fails without the importer or a design pack, so a green run is only meaningful if it printed PASS lines. A skip is not a pass.
- Assert named elements are present in a rendered panel rather than eyeballing a screenshot. → `tools/import-validation/check_panel_presence.py`
  - ⚠ **Cannot see:** Presence is not correctness — an element can be present, misplaced and unreadable.
- Prove each hop of the agent-HTML -> Chromium -> DesignIR pipeline actually ran, before trusting any fidelity number from the same panel. → `tools/import-validation/check_pipeline_stages.py`
  - ⚠ **Cannot see:** Asserts MECHANISM, not quality. A panel can pass every stage and still render badly — that is score-native-panel's job. Conversely a high similarity score says nothing about whether Chromium ran at all, which is exactly the confusion this exists to end.
- Get Chrome's own composite of backdrop-filter under element and ancestor opacity. → `tools/import-validation/chrome_backdrop_opacity_oracle.py`
  - ⚠ **Cannot see:** Needs a local Chrome, like the rest of the browser-capture lane. The oracle is Chrome's interpretation, which is the target here but is not the CSS spec.
- Get Chrome's own answer for a CSS gradient when the native paint disagrees. → `tools/import-validation/chrome_gradient_oracle.py`
  - ⚠ **Cannot see:** Needs a local Chrome, like the rest of the browser-capture lane. The oracle is Chrome's interpretation, which is the target here but is not the CSS spec.
- Get one similarity score + verdict BEFORE showing the user any native screenshot. → `tools/import-validation/diff_against_reference.py`
  - ⚠ **Cannot see:** POSITION-BLIND. The score is histogram cosine similarity (gross colour distribution), so a design with every element in the wrong place scores identically to a correct one — same pixels, different arrangement. It catches obviously-broken only. Never read a high score as 'laid out right'; that is layout-parity's job.
- A whole-image score is hiding a broken sub-region (empty canvas, broken chrome). → `tools/import-validation/diff_against_reference_regions.py`
  - ⚠ **Cannot see:** Only the regions you hand it. Anything outside a declared rect is UNCHECKED, and the built-in defaults are hand-authored percent rects for one specific design (Spectr) — pointing it at another design silently scores the wrong boxes. The score itself is the position-blind metric above. The ink-coverage gates catch reference ink the candidate left empty (a missing control shows as one uncovered patch at its own size), but only in regions that declare coverage_floor or max_uncovered_fraction, and only for presence (wrong colour and extra ink pass).
- Measure how close an imported+rendered design is to its Figma source, per node. → `tools/import-design/fidelity_diff.py`
  - ⚠ **Cannot see:** Only nodes lowered to RECOGNIZED Pulp widgets. A design imported as the designer's own art (audio_widget "none") is invisible to its widget heuristics — it once read that opt-out sentinel as a kind and reported a near-perfect import as 832 failures. A high skip count means it checked little, not that little was wrong; a run where NOTHING measured reports SKIPPED and exits 3 (never OK), which is what fig-lane scenes produce today.
- See WHERE a Figma reference and a Pulp render disagree, without eyeballing Preview. → `tools/scripts/figma_import_diff.py`
  - ⚠ **Cannot see:** Exact-pixel differencing across two DIFFERENT rasterizers, so anti-aliasing and sub-pixel placement register as real differences. Its ranking finds where to LOOK; it does not adjudicate right vs wrong. A busy diff can be a faithful import.
- Prove an importer change didn't silently regress a design that already imported correctly. → `tools/import-validation/golden_regression.py`
  - ⚠ **Cannot see:** Compares against OUR OWN prior render, never the design. It is change-detection, not fidelity — a baseline captured while the import was wrong stays green forever, and every bug found on 2026-07-16 would have passed it. Use it to prove you changed nothing you did not mean to; never to prove the import is right.
- Measure whether the offline/native HTML importer is converging on Chromium without changing canonical import output. → `tools/import-validation/importer_differential_lab.py analyze-corpus`
  - ⚠ **Cannot see:** Development-only and advisory. Chromium remains authoritative, production native promotion is disabled, and the checked-in fixtures calibrate the lenses rather than proving general web equivalence.
- An import "looks off" and you need the NODE and the exact pixel delta, not a score. → `tools/import-design/layout_parity.py`
  - ⚠ **Cannot see:** BOXES only, never the ink inside them. It went GREEN on a change that displaced glyph ink within correct boxes — a clean run means the boxes are right, never that the render is. For material (colour/opacity/gradients/shadows) nothing here helps; look at pixels.
- An import renders "wrong" but nothing failed, and you need to know whether a declared material property (stroke, shadow, blend, corner radius) reached the render at all. Run it FIRST on any fidelity complaint — it is deterministic, needs no reference image, and answers "was it dropped?" before you spend time on "is it drawn right?". → `tools/import-design/material_audit.mjs`
  - ⚠ **Cannot see:** PRESENCE only, never correctness. It proves a property SURVIVED to the envelope; it can say nothing about whether the value is right or renders right. A gradient emitted with a reversed axis, a shadow at the wrong offset, a blend mapped to the wrong CSS name — all pass. It also stops at the ENVELOPE, so a property the envelope carries and codegen later drops looks emitted from here. For "is it drawn right" use thumb-parity or a montage; for boxes use layout-parity.
- Stack reference vs render into ONE labeled image so a comparison is self-documenting. → `tools/import-design/montage.py`
  - ⚠ **Cannot see:** Nothing — it renders no verdict at all. Building a montage is not verifying one; a montage nobody looked at is decoration. It is the instrument of last resort precisely because a human is the only thing that reads it.
- Render an import at the design's OWN canvas size (a mismatched size voids every score). → `tools/scripts/render-figma-import.sh`
  - ⚠ **Cannot see:** It renders; it judges nothing. Producing a render is not evidence about it — the render is the INPUT every checker above reads, and each of those has its own blind spot. Its one real guarantee is size fidelity; render at any other size and every score downstream is measuring a reshaped design.
- Iterate on the RENDERER against real generated markup without paying for a model call each round. → `tools/import-validation/replay-agent-panel.sh`
  - ⚠ **Cannot see:** Needs a design pack for the fixture's stylesheet and fonts; without one the page imports unstyled and every number is meaningless. Says so rather than scoring.
- Attribute a natively rendered panel's failing pixels to the nodes that own them, against the Chromium capture that is its oracle. → `tools/import-validation/score_native_panel.py`
  - ⚠ **Cannot see:** A blank render scores WELL against a dark design, so the area-weighted number is not a fidelity measure without a companion coverage statistic; per-node scores are not yet usable as a gate.
- Imported text fails a pixel score and you need to know whether the glyphs are too heavy, sit off by a fraction of a pixel, or have a different coverage curve, per text node. → `tools/import-validation/text_raster_decomposition.py crops`
  - ⚠ **Cannot see:** Assumes light text on a locally flat darker background, which the box-border background estimate relies on; boxes with a busy border carry background_spread so a reader can discount them. Ink ratio is position-blind and centroid is ink-blind, so read them together. It decomposes; it gates nothing.
- Triage an import's GROSS colour against Figma's own raster, offline, with no API call. Advisory only — never a gate. → `tools/import-design/thumb_parity.py`
  - ⚠ **Cannot see:** MATERIAL-BLIND by construction. It compares block MEANS, so it cannot see any error that preserves a region's mean — a flattened gradient matches its own mean exactly, 20%-vs-100% white thin strokes average out, a soft shadow on a dark panel vanishes. At ~0.4x it also cannot resolve features under ~3 design px. For geometry use layout-parity; for material survival use the material audit.
- Prove the emitted ui.js artifact renders like the importer output it claims to ship. → `tools/import-validation/verify_rendered_panel.py`
  - ⚠ **Cannot see:** Compares the emitted artifact to the importer's DesignIR render, not to a browser capture; it does not prove browser fidelity, and --skip-colour-check deliberately omits palette enforcement.
- Determine whether a browser/native residual comes from html/body/viewport background registration outside the imported root. → `tools/import-validation/viewport_background_diagnostic.py`
  - ⚠ **Cannot see:** Does not score fidelity or identify the CSS declaration that caused a background mismatch; pair it with the authenticated capture receipt and residual profile.
- Decompose an equal-sized browser/native PNG residual into heuristic background, edge, interior, mask/placement, and outside-root buckets during importer evidence calibration. → `tools/import-validation/visual_residual_diagnostic.py`
  - ⚠ **Cannot see:** Heuristic and non-causal. It does not prove Chromium/Skia pixel parity or identify a renderer cause; use authenticated same-path receipts and the canonical whole-frame comparator as authoritative evidence.

**design-import** — get a design into Pulp
- Run the browser capture integration harness against an imported panel. → `tools/import-design/browser_capture/run_integration.mjs`
- Check agent-authored panel HTML/JSX before importing it — the one entry point that runs the component, token, macro and realtime-performance contract gates. → `tools/import-design/check_contracts.py`
  - ⚠ **Cannot see:** Static text analysis, so it proves the markup keeps its side of the contract — never that the panel renders well or holds its frame rate. It is deliberately the check a pixel diff CANNOT make: a meter authored with invented children draws the same empty box in the browser and in Skia, and a React setter inside onPointerMove renders identically while costing ~40 ms per move. The realtime gate recognizes setters from a local useState/useReducer (and setState) reached directly or through local functions a few calls deep; setters behind props, context, imports or custom hooks, and fresh values built in a variable first, are invisible to it. Without --system the component and token contracts are SKIPPED, and without --macros the macro contract is (each says so).
- A render matches its reference pixel for pixel and still reads wrong — a screaming accent, a label you cannot read. Pixel comparison scores agreement with the source, so a palette defect the source already had survives every visual gate. → `tools/import-validation/check_palette_health.py (--tokens`
  - ⚠ **Cannot see:** Judges declared token values, which are an upper bound — anything composited under the type (shadow, accent bloom) only lowers real contrast. parse_color has no color-mix()/relative-color support, so a token defined that way is skipped rather than judged; ink-signal's light --accent is one, and the emitted note names --accent-text as the unresolvable token rather than the --accent it failed on.
- An app vendors a materialized/JSX import's runtime.js and you need to know whether it predates @pulp/react fixes in the SDK it now builds against. → `tools/import-validation/check_vendored_runtime.py`
  - ⚠ **Cannot see:** A fix is present if the bundle's revision banner reaches it or its signature identifier appears; a banner-less bundle is judged stale for any fix without a signature, and a bundle minified after emission can lose a signature. It says nothing about whether the app exercises the fixed path.
- Catch a panel that invents component classes or child parts the design system never defined. → `tools/import-design/component_contract.py`
  - ⚠ **Cannot see:** Derives the contract from CSS rules, so a component nothing styles is a component it cannot police. Commented-out rules deliberately do not license a class.
- Decode a local .fig file offline — no Figma desktop, no REST quota. → `tools/import-design/fig_decode.mjs emit`
- A vector ILLUSTRATION group imported as a flat stack of boxes instead of art. → `tools/import-design/figma_rasterize_vector_frames.py`
- Pull a Figma frame headlessly (CI) — the LAST resort; local lanes have no rate limit. → `tools/import-design/figma_rest_export.py`
- Validate a fresh authored HTML fixture's Chromium receipt, native import receipt, and planted negative interaction. → `tools/import-design/fresh_plugin_fixture_validation.mjs`
  - ⚠ **Cannot see:** Acceptance evidence for a named fixture only; it does not prove general HTML importer coverage or semantic native-widget reconstruction.
- Convert PDF-compatible Illustrator artwork or a PDF artboard to SVG before validated design import. → `tools/import-design/illustrator_to_svg.py`
- Audit the JSX runtime shim against the contract it promises importers. → `tools/import-design/jsx-runtime/jsx-contract-audit.mjs`
- Transform JSX/React design output into the Pulp runtime-import lane. → `tools/import-design/jsx-runtime/jsx-transform.mjs`
- Validate authored keyed identity declarations, a deterministic reorder digest, and planted duplicate or unknown-key negatives. → `tools/import-design/keyed_identity_reorder_validation.mjs`
  - ⚠ **Cannot see:** This is an identity-contract measurement only; it does not prove importer DesignIR reorder behavior, native rendering parity, or lifecycle safety.
- Turn a Figma node into a 1:1 catalog component instead of hand-painting a C++ widget. → `tools/import-design/make_catalog_component.py`
- Run the deterministic materialized-runtime contract and its planted vendor-tag negative control. → `tools/import-design/jsx-runtime/materialized_runtime_conformance.mjs`
- Preserve executable React behavior behind a Chromium-computed DesignIR without making the behavior tree the visual authority. → `tools/import-design/jsx-runtime/materialized-runtime-transform.mjs`
- Re-export/re-embed the Musical Typing Keyboard's two faithful Figma frames specifically. → `tools/import-design/reembed_mtk.py`

**import-roundtrip** — validate an import lane end to end
- Check the importer's IR actually captured the UI text the reference shows. → `tools/import-validation/check_label_coverage.sh`
- Check the import source-contract registry for drift. → `tools/import-validation/check-source-contracts.py`
- Normalize a Canvas/SVG differential report into the stable receipt shape, so a browser run and a native run can be compared field-by-field instead of eyeballed. → `python3 -m tools.harness.differential`
- Confirm the live host really drives JS timers (setInterval/setTimeout not queuing forever). → `tools/import-validation/live-host-pump-smoke.sh`
- Validate the DESIGN.md import lane end to end. → `tools/import-validation/designmd-roundtrip.sh`
- Validate the Figma Make runtime-import lane end to end before pushing. → `tools/import-validation/figma-roundtrip.sh`
- Validate the JSX/React import lane end to end. → `tools/import-validation/jsx-roundtrip.sh`
- Validate the Pencil (.pen) import lane end to end. → `tools/import-validation/pencil-roundtrip.sh`
- Validate the React Native import lane end to end. → `tools/import-validation/rn-roundtrip.sh`
- Validate the Spectr import lane end to end. → `tools/import-validation/spectr-roundtrip.sh`
- Validate the Stitch import lane end to end. → `tools/import-validation/stitch-roundtrip.sh`
- Validate the v0 import lane end to end. → `tools/import-validation/v0-roundtrip.sh`
- A render "looks right" but you need to know it actually mounted and settled. → `tools/import-validation/semantic_probes.sh`
- Prove the native text selection geometry actually agrees with the browser's, rather than trusting that it does. → `tools/import-design/browser_capture/text_diagnostics_native_proof.mjs`

**harness** — coverage + deterministic visual harness
- The visual-harness Dockerfile's Skia pin may have drifted from the manifest. → `tools/harness/visual/check_skia_pin.py`
- Check web-compat coverage — and that a `supported` claim is backed by a real test. → `python3 -m tools.harness.verifier`
- You need proof that committed update N actually reached the screen (a retained or persistent scene that stops refreshing passes every similarity score), or how many captures showed the due update, held one, skipped one, or juddered. → `python3 -m tools.motion.visual.frame_stamp_decode`
  - ⚠ **Cannot see:** Sees only frames that carry the stamp; it proves which update a capture shows, never that the rest of the frame is drawn right. A capture that crops, scales or color-manages the stamp off its declared layout decodes as -1, so a run that is all -1 says the instrument is blind, not that nothing presented. Without --timestamps-json the captures are assumed one refresh apart, so judder is measured in capture slots, not time; and an unreadable capture is reported as unknown rather than counted held or skipped. It needs Pillow and exits 3 (a ctest skip) without it.
- Measure installed CLI/MCP GPU trace-analysis latency and prove both surfaces consume one sibling artifact pair. → `tools/scripts/gpu_trace_overhead_acceptance.py`
  - ⚠ **Cannot see:** Measures offline analyzer overhead only. It cannot grade trace-producer capture cost; new producer call sites require separate compile-out, idle-session, and active-capture product trials.
- Build the visual-harness Docker image — use this, not a raw docker build. → `tools/harness/visual/docker-build.sh`
- A `kind: render` golden mismatches and you need to know WHICH host's bytes moved. → `tools/harness/visual/raster.py`
  - ⚠ **Cannot see:** Reports a digest and adjudicates nothing — it holds no expectation, so it can never fail. It rasterizes through the pinned skia-python wheel, NOT through `pulp::view::render_to_png`, so its bytes say nothing about what the C++ renderer draws. Without the pinned wheel it exits non-zero rather than degrading to another rasterizer.
- Run the deterministic visual layout snapshots. → `python3 -m tools.harness.visual.runner`

**audio** — prove what the audio actually did
- A render clicks or drops out and you need the sample, the host block that rendered it, and the work inside that block -- or per-block time against the deadline -- from one command. → `tools/audio/glitch_trace.py`
- Compare one advisory axis on a matched WAV pair. Use a known-good golden reference for a directional judgment. *(needs install)* → `pulp audio compare reference.wav candidate.wav`
- Render a plugin bundle offline to a WAV and metrics. A mismatched installed pulp-cpp returns exit 2 before plugin load. → `pulp audio render`
- Look at a sample window of a WAV — waveform/spectrum — as JSON or PNG. → `pulp audio scope`
- Look at a file's spectrum over time as a PNG an agent can read — never to measure or gate. → `pulp audio spectrogram`
- Measure transfer phase and group delay, paired-file latency evidence, modeled alias folds, modulation sidebands or loudness (integrated LUFS, separately gated LRA, sample peak and true peak). Summarize and compare WAVs. Use MCP pulp_audio_validate with operation=list to discover checks. THD, response, summarize and assert require the CLI. A mismatched installed pulp-cpp returns exit 2. Restart MCP and check the installed launcher with pulp doctor --versions --json. → `pulp audio validate list`
- Look at a file's envelope and where it clips, as a PNG — never to measure or gate. → `pulp audio waveform`
- Check a built .clap against host-visible contracts without a DAW - scan cost, parameter echo, missing input ports, state round trip. → `tools/audio/clap-conformance/run.sh`
- Validate complete matched GPU-audio trial captures and summarize their declared CPU, latency, transfer, and disposition evidence. → `tools/scripts/gpu_audio_p4_evidence.py`
  - ⚠ **Cannot see:** Validates recorded evidence only; does not run the product benchmark, authenticate provider/build attestations, or assign a physical program verdict.
- Build and verify blinded capture packs for a sampler heritage profile without recording machine identity. → `tools/audio/heritage-calibration/heritage_calibration.py`
- Reanalyse paired plugin measurements with quiet gates, calibrated controls and confidence intervals. → `pulp bench report`

**build** — build and test only what a diff touches
- Build or test only what your diff touches — the selection behind `pulp build/dev/loop/test` in a source checkout (projection lives in changed_surface_inventory.py). → `pulp affected`
- Starting a new worktree that a sibling worktree a few commits away has already built — seed its build dir by APFS clone + retarget instead of paying the full configure, compile and link again. → `pulp build`
  - ⚠ **Cannot see:** Removes gratuitous work only. A binary is trusted only if it does not embed the donor path, so `-D` defines that carry the source dir (and `__FILE__` without ccache's base_dir) recompile as usual; a Debug donor with `-g` embeds the path in every object and gains nothing. The closing `ninja -n` count is the receipt, not a proof the outputs are right — the tests are.

**build-speed** — measure build, gate and merge-queue speed
- Asking whether builds, the required macos gate or the merge queue got faster or slower — per host, per gate step, against the recorded baseline — or what the fleet's ccache, gate VMs and leases look like right now. → `tools/scripts/build_speed_scorecard.py report`
  - ⚠ **Cannot see:** Pipeline numbers are only as fresh as the last `ingest`. Wall-clock waits track load; judge a change by `proxies`, where a zero control reads INSTRUMENT BLIND and a small side reads "insufficient sample". The iOS compile gate has no step of its own (it runs inside Build), so its cost is part of Build. A host whose installed sensor predates the build snapshot is read by a live probe and labelled so; an unreachable host says UNREACHABLE, never zeros.
- Deciding what a build spends its time on, or how many compiles and relinks one edit costs, before and after a build-system change. → `tools/scripts/build_time_report.py blast-radius`
  - ⚠ **Cannot see:** Blast radius on a tree that is not up to date is a LOWER BOUND (already-pending edges are not counted) and says so. It touches each file and restores its mtime, so do not run it against a tree another build is using. A dry run that cannot see the graph exits 3 rather than printing zeros.
- Ranking why changed-surface plans select the full suite instead of a bounded one, across every PR head rather than only the opt-in mac-lane runs, or checking that a planner change moved a reason. → `tools/scripts/changed_surface_shadow_plans.py rank`
  - ⚠ **Cannot see:** Counts only records whose origin is `shadow_plan_step`. They never execute, so this measures selection, never executed bounded plans; a lane proxy must not divide by these. A head whose run uploaded nothing is counted as `missing_record`, so a low plans ÷ heads means the instrument is blind, not that plans were good.
- Before any test-result reuse policy (receipt reuse across base drift, per-test or per-executable skips) goes live, or when changing one, its key, or a fail-closed rule — replay it over merge-queue history and read its false skips, which must be 0. → `tools/scripts/reuse_policy_replay.py collect`
  - ⚠ **Cannot see:** Replays with TODAY's classify_changes.py and today's required-context list, and reads required contexts as check-runs completed before the group, so an old head's eligibility is approximate. History records no runner image (null on both sides, so no image check applies), no recorded source keys (`source-keys` reconstructs tier-1a keys from git and ONE build graph, so pairs far from that graph's commit are approximate) and no exoneration verdicts (every final failure counts as real). A build-failed group is excluded from test scoring; `build_failures_skipped` lists the ones a build-skipping policy would have skipped. `collect` exits 1 when it finds no merge groups or no head pairs (a broken instrument, not an empty history). binary-identity-manifest keys no toolchain, OS or Xcode version (history records no runner image), and its identities need each job's reuse record, which expires with the run's artifacts after 90 days, so `identities` keeps every record it reads under `cache/record-zips/` and writes the facts into the corpus rows.

**editor-open** — measure what a host shows while a plug-in editor opens
- You need to know whether a candidate build of a plug-in's editor is at least as fast and as smooth as a reference build (the Pulp-UI build for a UI-stack change or a Vellum pin bump, pinned main otherwise), with gates that fail on the specific defects of a slow embedded editor. → `tools/editor-open/editor_ab.py`
  - ⚠ **Cannot see:** Editors run off-screen and never key, so focus, keyboard, on-screen vsync and a host's own window handling are out of reach; frame counts are relative between A and B, not real fps. Ratchet verdicts are only as good as A's floor, which is wide on a loaded host (a busy host has put a 700 ms spread on one build's open time), so run it under a lease. A first run is the cold load and is reported apart. The watch gates fingerprint presented frames, so an editor whose content is static in A but animates in B fails idle-static, and one that animates only on input needs a watch step after input.
- A user reports an AU editor opening in stages in Logic (small/placeholder, then empty, then the UI) and you need the stages a host window actually showed out of process, and how long the host waited for the view. → `tools/editor-open/editor_open_oop_probe.sh`
  - ⚠ **Cannot see:** Reads back the host's own window with CGWindowListCreateImage, which must run in the logged-in GUI session (hence --gui-session over ssh) and has read back only the host backdrop on a macOS 27 host while the editor was demonstrably drawing; a run whose every image is host-empty proves the instrument blind, not the editor. It sees what is composited, not why — pair it with a trace from the plug-in process (~/.config/pulp/trace-autostart in a traced build).
- You need host-side evidence that built plug-in bundles (CLAP, VST3, AU v2) load, open/resize/close/reopen their editors, keep audio byte-identical with the editor open, and coexist with another plug-in in one process — the data the Vellum parity host lane compares. → `tools/editor-open/host_lane_probe.sh`
  - ⚠ **Cannot see:** Records observations, never a verdict — the paired comparison and its negative controls live in Vellum tools/parity/host_lane.py. Read-back uses CGWindowListCreateImage on the probe's own off-screen window; a frame with read=false is a blind instrument, not an empty editor. Animated editors do not reproduce pixel for pixel across runs.
- You need before/after numbers for plug-in startup or editor cost in a real host (instantiate, editor open, first frame, idle CPU, RSS, bundle size), with an A/A noise floor so only a real move is flagged. → `tools/testing/daw-smoke/reaper_perf_capture.py`
  - ⚠ **Cannot see:** Measures only what the named slices cover; an uninstrumented cost shows up only in the OS CPU and RSS numbers. Slice times are wall clock (a macOS plug-in trace has no thread CPU time) and wall timings on a shared host are noise, reported but never deciding. No param-to-pixel latency. Editor metrics are INCONCLUSIVE, never zero, when the display is locked. Comparisons are distribution-free permutation tests (Hodges-Lehmann shift, Holm-corrected); seeded under the gate recipe at 10 runs the false-regression rate is under 1% and no-change runs are inconclusive under 2% for Gaussian, t(3), lognormal and 10%-outlier noise, but power for a +3 sigma shift falls from 95% (Gaussian) to 36% (outlier runs), and a tail of 3 bad runs in 10 cannot be flagged by any distribution-free test (5 can). Only the shift family exits 1; spread and tail growth are INCONCLUSIVE. Timing, memory and size need 5 runs a side, a gate needs 10 (--recipe row10-editor-ab), and a 3-run capture proves counts only. Quality covers frame, repaint and present counts and event-driven determinism only, and visual and audio parity are not checked, and with --editor the quality block is null (INCONCLUSIVE) when frame counts are missing. A/A runs through the same comparison, so its flags are the measured false-positive rate, not a proof the floor is right. No AU.

**artifact-census**
- Before shipping or reviewing a plug-in or app that draws with Dawn (a Vellum editor, a GPU view) — prove each artifact brings at most one Dawn into a process, keeps a bundled one hidden, and installs the proc table only through the one bootstrap. → `tools/scripts/dawn_binding_census.py`
  - ⚠ **Cannot see:** Reads symbol tables, so a Dawn linked privately into a STRIPPED image is invisible (an exported one still shows), and a library loaded with dlopen() at run time is outside the static image set. A PASS means no second Dawn was seen in what it could read, never that none exists.

**import-validation**
- Validate a Chromium DevTools Protocol browser-render receipt before comparing an imported native render. → `tools/import-validation/verify_browser_fidelity_receipt.py`

**midi**
- You need the exact id Pulp passes to MidiInput/MidiOutput open() for every MIDI source and destination, plus the device, entity and endpoint names that identify it, before saving or resolving a port choice. → `tools/midi-ports/midi_ports.sh`
  - ⚠ **Cannot see:** Lists what the OS reports now. It says nothing about whether an id survives a reboot, replug or USB-port change, and device, entity and endpoint names are filled on CoreMIDI only.

**test-evidence**
- Explain which CTest cases did not execute, or compare two CTest JUnit artifacts to find new skips, recoveries, and population drift. → `tools/scripts/ctest_nonruns.py`
  - ⚠ **Cannot see:** Artifact observation only. It does not run tests, decide whether a skip is allowed, prove source or binary provenance, or distinguish filtering/configuration changes from code changes. Exit 2 means the evidence could not be interpreted, not that CTest failed.
- Before reasoning from a green `macos` check — decide whether that green means the suite ran and passed, or that a bootstrap/receipt-reuse job claimed the context without running anything. → `tools/scripts/gate_suite_executed.py`
  - ⚠ **Cannot see:** Answers only whether the suite RAN, never whether the tree is healthy — an `executed` verdict on a failing job is still `executed`. It classifies by step names, so renaming the workflow's Test step without updating it would make a real run look void.
- A backlog has stopped draining, or before assuming the fleet is starved — classify every open PR as moving, auto-fixable, waiting on a named human, or unknown, and optionally perform the mechanical fixes. → `tools/scripts/pr_flow_audit.py`
  - ⚠ **Cannot see:** Reports where flow has STOPPED; it never certifies health. Step reachability is evaluated against the BASE workflow, because that is what a fresh run uses — a re-run replays the workflow from its own commit and so can never clear a stale-gate failure. Anything undeterminable is UNKNOWN and `--fix` refuses to touch it, so a green-looking sweep with UNKNOWNs has not been audited.
- A merge_group batch failed and you need the PR that actually owns the failing tests — the batch's own branch name is NOT the culprit, because a batch contains every entry ahead of it. → `tools/scripts/queue_batch_attribute.py`
  - ⚠ **Cannot see:** Attribution is NAME-SHAPED — it matches a test name against changed file paths, so a test whose name does not resemble its owning file is invisible to it. Below the confidence threshold it reports LIKELY PRE-EXISTING ON MAIN and names nobody; read that as "look at main", never as "no culprit exists". It reads the macos job's log, so a batch whose macos gate never ran the suite yields nothing.

This digest is GENERATED from `docs/status/tools.yaml` by
`tools/scripts/tools_registry_check.py --write`. Do not edit it by hand.
<!-- generated:end id=tools-digest -->

---

## Testing and Validation

### Philosophy

If it's not tested, it doesn't work. Every subsystem has tests. Every feature has acceptance criteria. Every phase has a validation plan.

### Tests ship with fixes — NON-NEGOTIABLE

**Every correctness fix, stub fill-in, or feature slice lands in the same PR as the test that covers it. This is not optional. "CI built green" is not a test — it means the compiler agreed, not that the behavior works.**

Applies to:

- **Parsers / state machines** — UMP sysex reassembly, Atom sequence walking, VST3 event queues, ARA callback sequences, any binary-format decoder. Deterministic input vector → expected output, asserted with Catch2.
- **Threading / lock-free code** — atomic refcounts, SPSC/triple-buffer flush, audio-thread ↔ UI-thread handoff. N-thread hammer test + assert final state. A race-condition bug the CI matrix will not catch.
- **Stub fill-ins** — the acceptance criterion for "implement stub X" is "round-trip test through X using the real path", not "X now compiles." E.g. wiring CLAP `set_parameter` means a test that calls it and reads `get_parameter` back.
- **CLI behavior changes** — shell out to the built binary, assert exit code + stderr content. Catches silent-failure bugs like #295 where `--sign-key` wrote empty signatures without error.
- **Platform-specific backends** — clipboard, file dialogs, screenshot hosts, mDNS. Even if the platform path only runs on one OS, write the test to run on that OS in CI. Cross-platform parity means the test runs on every supported OS too.

What "CI green is enough" cost us on 2026-04-16: a UMP-cursor-advance P1 bug (`#292`), an atomic-refcount P1 bug (`#281`), and a silent-empty-Ed25519-signature P0 bug (`#295`) — all caught by Codex review comments *after* merge because the PRs had no dedicated unit test. A 20-line Catch2 fixture would have caught each of them during PR development.

**The only acceptable "no test in this PR" justification** is: pre-existing historical coverage gap in a subsystem you are not modifying. In that case, file a follow-up issue linked to `#290` and reference it in the commit trailer. Anything else — ship the test.

### Confirm the failure — a green test proves nothing on its own

A test that passes may be asserting the same thing the code assumes, or never
reaching the code at all. Before believing a new test covers its fix, **break the
fix and watch that test fail.** This has repeatedly caught tests that could not
fail: a guard that skips its check when the thing it needs is absent, an
assertion that restates the code's own assumption, a probe whose inputs never
reach the changed path.

Run that loop with **`tools/scripts/confirm_failure.sh`** rather than by hand:

```bash
tools/scripts/confirm_failure.sh \
  --file core/midi/include/pulp/midi/synthesiser.hpp \
  --break "perl -0pi -e 's/policy\.priority/0/'" \
  --build-dir build --target pulp-test-synthesiser \
  --test ./build/test/pulp-test-synthesiser
# 0 CONFIRMED · 1 NOT CONFIRMED (the test does not cover it) · 2 INCONCLUSIVE; Python: --python --test "python3 …" (purges/bypasses .pyc)
```

**Do not run it by hand with `cp`/`.bak` and `touch`.** Restoring or editing a
source and rebuilding within the same filesystem second leaves make comparing
equal mtimes, so the object is judged current and the binary keeps the OLD code —
`touch` does not reliably fix this, because the touch lands in the same second.
Both directions give a wrong answer, and the quiet one is worse: a stale object
during the *break* step makes the control falsely pass, which reads as "my test
does not cover this" and sends you off to rewrite a test that was already fine.
The script restores through git, deletes the objects, and refuses to report a
verdict unless it observed the recompile in the build log. `"Built target"` is
not evidence; a compile line for your file is.

Its own coverage is `tools/scripts/test_confirm_failure.sh`, registered as the
`confirm-failure-harness` ctest so it is executed rather than merely present.

**Test hygiene:**

- Catch2 tag names cannot contain `#` (reserved). Use `[issue-NNN]` not `[#NNN]`.
- Place tests next to existing `test/test_<subsystem>.cpp` files where one exists; only create a new file for a genuinely new surface.
- Tests that need a runtime binary (CLI, validator) can shell out — don't skip them because the infrastructure is "too heavy."
- Parser tests should exercise the edge cases the fix actually addresses (e.g., the UMP regression test must include "second word's top nibble is 0x3" specifically, not just happy-path single-packet sysex).

**Subsystems under active coverage hardening** (tracked by `#290`): `platform`, `host`, `format`, `runtime`, `view`, `osc`, `dsl`. When touching any of these, grow the test surface — do not leave the coverage number where you found it.

### Test Layers

| Layer | What | Tool | When |
|-------|------|------|------|
| Unit tests | Individual functions, classes | Catch2 | Every commit |
| Integration tests | Subsystem interactions | Catch2 + custom harnesses | Every PR |
| Format validation | Plugin loads correctly | CLAP dlopen, VST3 load tests; auval/pluginval/clap-validator for local use | Every PR touching format code |
| Audio golden-files | DSP output matches reference | Custom harness (bit-exact or tolerance) | Every PR touching signal code |
| Visual regression | UI renders correctly | Screenshot comparison | Every PR touching view/render code |
| UI interaction | Widgets respond correctly | Headless simulate_click/type + assertions | Every PR touching view/widget code |
| Build matrix | Builds on all platforms | GitHub Actions CI | Every PR |
| DAW compatibility | Plugin works in real DAWs | Manual + automated (future) | Before releases |

### Test Lanes — what gates the required `macos` check

Not every test runs on the per-PR required gate. Tests route by CTest `LABELS`,
and the required gate excludes **five** label groups —
`validation|slow|performance|bench|quality-lab`. `slow` is a genuinely long test
(e.g. the iOS try-compile). `validation` is the **example** plugins' real-host
`pluginval`/`auval`/`clap-dlopen` validators — the only users of that label;
these are reported by the advisory `example-validation` lane on nightly and
approved-head dispatches from `pulp pr`/Shipyard arm; no automatic pull-request
run, and no blocking status until promoted to required. `performance`, `bench`, and
`quality-lab` are relative-timing and CPU-budget measurements: they are robust
to steady load but not to the load *variance* a runner hosting concurrent build
VMs produces, so they cannot hold a required gate there. They still run on pushes to `main`, on the nightly, and on the advisory
`cross-platform-check` dispatch — which
excludes only `validation|slow`, so a timing test lands there on x86-64 Linux
and Windows and on arm64 Linux.
`build.yml`'s required `macos` job configures examples OFF; examples compile on
the nightly or approved-head `example-validation` dispatch, and on Shipyard's
opt-in local `mac` lane only when requested (`--target mac`), until promoted.
That dedicated lane compiles
the full examples tree on Linux and compiles plus runs the available hosted
validators on macOS (auval and built-in CLAP dlopen checks; pluginval and
clap-validator require an operator-dispatched advisory image);
it reports on relevant example, the state/format headers and core CMake source
lists they depend on, and shared dependency PRs, but remains advisory until
promoted into `required_status_checks`. Before moving any
test off the required gate by labeling it with any of those five, confirm
something still enforces it — the nightly is an informational backstop, not a gate. Full
model, label taxonomy, and how to add tests:
**[docs/guides/test-lanes.md](docs/guides/test-lanes.md)**.

### Automated Testing Process

**When modifying view/widget/input code, you MUST:**

1. Write or update automated headless tests that verify the behavior
2. Run `ctest --test-dir build --output-on-failure` and verify all tests pass
3. Only show the user visual results AFTER automated tests confirm correctness

**Headless UI testing pattern:**
```cpp
// Create widget, simulate input, verify state — no window needed
TextEditor editor;
editor.on_focus_changed(true);
TextInputEvent te; te.text = "hello";
editor.on_text_input(te);
REQUIRE(editor.text() == "hello");
```

Use `simulate_click()`, `simulate_drag()`, and direct `on_text_input()`/`on_key_event()` calls to test widget interaction without a window. Use screenshot rendering (`render_to_file()`) to verify visual output in CI.

### Test Manifest Layout

`test/CMakeLists.txt` is only shared setup plus ordered owner includes. Do not add
new `add_test`, `add_executable`, or `pulp_add_test_suite` blocks there.
Place new test registrations in the matching `test/cmake/*_tests.cmake`
manifest, keeping ownership aligned with the subsystem being tested. If no
current manifest fits, create a focused new one under `test/cmake/` and include
it from `test/CMakeLists.txt` in dependency order.

Focused owner hubs such as `design_import_tests.cmake`, `scene3d_tests.cmake`,
and `render_gpu_tests.cmake` may include smaller manifests for their own
subsystem. Do not hide sibling manifests inside an unrelated owner just to keep
the top-level file short; make the owner relationship visible at the top level
or in the matching owner hub.

The top-level manifest is tracked by `hotspot_size_guard.json` as a tiny include
hub. Growing it back into a registration file is a regression. Before opening a
PR that changes test manifests, run `docs_noise_lint.py`, `hotspot_size_guard.py`,
and a clean CMake configure/target-list comparison so CI is not the first place
that discovers ordering drift.

### Docs Maintenance Rule

When you modify files in `core/`, `examples/`, or `tools/cli/`:

1. Check if the change affects public behavior, supported formats, module dependencies, or CLI commands.
2. If yes, update the relevant YAML manifests in `docs/status/`:
   - `support-matrix.yaml` — format/platform support levels
   - `modules.yaml` — module status, dependencies
   - `cli-commands.yaml` — CLI command descriptions
   - `cmake-functions.yaml` — CMake function signatures
3. If yes, update the relevant Markdown docs in `docs/`:
   - `reference/modules.md` — module descriptions
   - `reference/cli.md` — CLI reference
   - `reference/capabilities.md` — capability listings
   - The page under `docs/examples/` that documents an example, if that example changed
4. Run `tools/check-docs.sh` (or `pulp docs check`) to validate consistency.

### CI / Config Docs Maintenance Rule

A handful of CI/release **config surfaces** each have a human-facing guide whose
description silently goes stale when the config changes without a matching doc
edit. When you modify one of these, update its mapped guide in the same change:

- `.shipyard/config.toml` / `.shipyard.local/config.toml.example` → `docs/guides/versioning.md` **or** `docs/guides/local-ci.md`
- `tools/shipyard.toml` / `tools/install-shipyard.sh` → `docs/guides/versioning.md`
- `.github/workflows/build.yml` / `build-macos.yml` → `docs/guides/local-ci.md`
- `.github/workflows/auto-release.yml` / `auto-release-watchdog.yml` / `release-cadence-check.yml` → `docs/guides/release-watchdog.md`
- `.github/workflows/version-skill-check.yml` / `coverage.yml` → `docs/guides/versioning.md`

The full map is `tools/scripts/config_doc_map.json`. This is **enforced** by
`tools/scripts/config_doc_check.py`: a change to a mapped config path without a
change to at least one of its docs is rejected by CI
(`.github/workflows/version-skill-check.yml`), the pre-push hook
(`.githooks/pre-push`), and `tools/scripts/gates.sh`. The explicit per-push
bypass (for a genuinely doc-irrelevant edit like a comment typo) is a trailer on
any commit in the range:

```
Config-Doc: skip reason="..."
```

### Skill Maintenance Rule

Skills in `.agents/skills/` are living documents. When you discover a gotcha, fix a non-obvious bug, or establish a new pattern while working in a skill's domain, update the relevant skill:

1. **Trigger**: You made a change that taught you something non-obvious about a subsystem that has a matching skill (e.g., fixed a platform bug → update the `android` skill's gotchas section).
2. **What to add**: Gotchas, conventions, corrected assumptions, new build/deploy recipes. Not ephemeral task state.
3. **What NOT to add**: Things derivable from reading the code or git log. Skills capture *why* and *watch out for*, not *what exists*.
4. **Mapping**: Match the change path to the skill:
   - `integrations/legacy-platform-hosts/android/src/`, `android/`, `tools/cmake/PulpAndroid.cmake` → `android`
   - `tools/cli/`, `core/format/src/standalone.cpp` → `cli-maintenance`
   - `core/format/src/aax*`, AAX SDK → `aax`
   - `ci/`, `tools/local-ci/`, `.github/workflows/` → `ci`
   - `core/view/src/webview*`, `core/view/include/*/webview*` → `webview-ui`
   - Design import paths → `import-design`
5. **No skill exists**: If you've accumulated 3+ gotchas for a domain with no skill, create one.
6. **Adding, renaming, or removing a skill** — every skill needs a real `name` + `description` in its SKILL.md frontmatter (the `description` is what makes it activate and what the public catalog shows), and both generated catalogs must be regenerated:

   ```bash
   python3 tools/scripts/skills_doc_check.py --write   # regenerate skills.md + the CLAUDE.md table
   ```

   This is **enforced**: the `skills-doc-sync` ctest (in the required macOS gate) and `tools/check-docs.sh` both fail if `docs/reference/skills.md` is stale or a skill has a missing/too-short description. `docs/reference/skills.md` and the in-context skills table below are both generated — never hand-edit either; `--write` regenerates both. (Also register the skill's paths in `tools/scripts/skill_path_map.json`.)

This rule applies to all agents (Claude Code, Codex) and humans. Skills are checked into the repo alongside the code they document.

The rule is **enforced** by `tools/scripts/skill_sync_check.py` via the path map in `tools/scripts/skill_path_map.json`. A PR that touches a skill's mapped paths without also updating the corresponding `SKILL.md` is rejected by CI (`.github/workflows/version-skill-check.yml`) and by the pre-push hook (`.githooks/pre-push`). The explicit per-commit bypass is:

```
Skill-Update: skip skill=<name> reason="..."
```

See `docs/guides/versioning.md` for the full three-layer enforcement design.

### Versioning & Skill-Sync Policy

Pulp versions three surfaces independently: SDK/CLI (`CMakeLists.txt`), Claude plugin (`.claude-plugin/plugin.json` + `marketplace.json`), and Shipyard-binary pin (`tools/shipyard.toml`, consumed by `tools/install-shipyard.sh` — covered by the Dependency Update Workflow, not this policy).

**Enforcement (three layers, one source of truth):**

1. **Agent hooks (Layer 1)** — `hooks/scripts/cli-plugin-sync.sh` runs `version_bump_check.py` and `skill_sync_check.py` in `--mode=hint` on every PostToolUse so you see drift while iterating. Advisory only.
2. **Pre-push hook (Layer 2)** — `.githooks/pre-push` runs both scripts in `--mode=report`. **Enforcing by default** after the advisory-only mode burned 80+ minutes per multi-touch PR on CI roundtrips. `PULP_DISABLE_PREPUSH_GATES=1` demotes back to advisory; `PULP_SKIP_PREPUSH=1` skips entirely (emergencies only).
3. **CI + Shipyard (Layer 3, authoritative)** — `.github/workflows/version-skill-check.yml` and the `validation.gates` stage in `.shipyard/config.toml` both invoke the same scripts in `--mode=report`. CI is hard-failing (no env-var demotion). No bypass other than the commit trailers below.

**Shipping a PR** — when the user says any of "push a PR", "ship this", "ship it", "we're done", "merge this", or "push it", invoke `shipyard pr` (the existing `ci` skill routes through this). Never run `gh pr create` + `shipyard ship` separately; never run the version-bump or skill-sync scripts by hand. `shipyard pr` orchestrates:

1. `skill_sync_check.py --mode=report` — hard-fails on missing SKILL.md updates.
2. `version_bump_check.py --mode=apply` — under post-merge assignment this writes
   **no** version files (see below); it reports the heuristic verdict only.
3. Branch push, PR creation, Shipyard state recording, and cross-platform validation — one command, merges on green.
4. `.github/workflows/auto-release.yml` — on merge to main, tags the new version(s) and the existing tag-triggered release workflows build + publish binaries.

**PRs carry no version files — the bot assigns the number on merge.**
`tools/scripts/versioning.json` sets `"post_merge_assignment": true`, so
`version_bump_check.py --mode=apply` is a verified no-op and a shipped PR
touches no version file at all. `version-at-land.yml` re-derives the level from
the same path heuristic and assigns it after the merge lands. Do **not** hand-write
a version number, and do **not** add a `chore: bump versions` marker commit — that
marker belongs to the retired per-PR model, and the gate no longer looks for one.
One consequence worth stating: the bot assigns one version per surface per drain,
so a queue batch of three SDK fixes yields one SDK release covering all three.

**The one live guard is `fix/feat-touches-a-surface`.** A PR whose title or
commit subjects read `fix:` / `feat:` but whose diff scores `none` on every
versioned surface hard-fails, because the bot would assign nothing and the change
would never ship. Resolve it by re-titling to `chore:` / `docs:` / `refactor:` /
`build:`, by declaring intent with `Version-Bump: <surface>=<level>`, or with
`Version-Bump: skip reason="..."`. A `Version-Bump:` trailer is an optional
override for a heuristic-underweighted case, not a routine step. Run
`tools/scripts/gates.sh origin/main` before pushing to see the same verdict CI will.

Direct `gh pr create` is an emergency/manual bypass only. If it is used because the user explicitly asked for it or Shipyard is broken, call out that the PR may not be visible in Shipyard-managed state until it is reconciled or re-shipped through Shipyard.

`pulp pr` defaults to the same Shipyard path. A human can opt out in their
local checkout with `pulp config set pr.workflow github` or `manual`, or
temporarily with `PULP_PR_WORKFLOW` / `--workflow`, but agents should not
select those workflows unless the user explicitly requests that bypass.
`pulp status` reports the effective PR workflow and local tool health.

Shipyard is pinned in `tools/shipyard.toml` and auto-discovers Pulp's `tools/scripts/` layout; `.shipyard/config.toml [validation]` additionally pins the paths explicitly for reproducibility.

**Bypass trailers** (tip commit, never PR body — audit trail lives in git):

| Gate           | Trailer                                                          |
|----------------|------------------------------------------------------------------|
| Version bump   | `Version-Bump: <surface>=<patch\|minor\|major\|skip> reason="..."` |
| Skill update   | `Skill-Update: skip skill=<name> reason="..."`                  |
| Auto-release   | `Release: skip reason="..."`                                     |
| Planning bump  | `Planning-Bump: reason="..."` (authorize a deliberate `planning` submodule pointer re-pin) |
| Hotspot grow   | `Hotspot-Grow: <path\|all> reason="..."` (authorize this PR to grow a frozen hotspot past its reference size) |
| Config doc     | `Config-Doc: skip reason="..."` (a mapped CI/release config surface changed without its guide doc — see `tools/scripts/config_doc_map.json`) |

**Reference-Lineage trailer** (required on any commit touching
`core/format/src/host_quirks.cpp` or `core/format/include/pulp/format/host_quirks/`):

| Trailer                                                                                  |
|------------------------------------------------------------------------------------------|
| `Reference-Lineage: independent reproducer=#<issue> docs=<url>`                           |

DAW-quirk fixes must be reached independently from host vendor docs + a
reproducer Pulp issue — never by transcribing the reference framework's
workaround. The trailer is the audit trail that proves the
implementation is independent. See
`planning/2026-05-24-daw-host-quirks-inheritance.md` for the
license-hygiene contract and the catalog of accommodations the
HostQuirks struct dispatches.

Codex picks this policy up via the existing `AGENTS.md → CLAUDE.md` pointer; `AGENTS.md` intentionally stays a thin redirect so the two never drift. Full design: [docs/guides/versioning.md](docs/guides/versioning.md).

### Release Watchdog

Three layers of protection against silent release failures, independent
of the versioning gates above. Motivated by the 2026-04-20 incident
where a YAML-indent bug in `auto-release.yml` caused every release
attempt for 24h to fail silently with zero jobs dispatched.

1. **`.github/workflows/workflow-lint.yml`** — PR-gate: `yamllint` +
   `actionlint` + structural `yaml.safe_load` on every PR that touches
   `.github/workflows/**`. Catches YAML syntax, action refs, shell
   escaping. Same tools any contributor/agent runs locally.
2. **`.github/workflows/auto-release-watchdog.yml`** — runtime: fires on
   `auto-release.yml` completion; opens a tracking issue on
   `conclusion=failure` (distinguishes workflow-file-rejected from
   job-level failures). Auto-closes on recovery.
3. **`.github/workflows/release-cadence-check.yml`** — invariant
   (every 30 min): scans `main` for commits that bumped `CMakeLists.txt`
   VERSION in the last 24h; flags any bump without a matching tag
   after the grace window. Cause-agnostic — catches unknown-unknowns.

Full design: [docs/guides/release-watchdog.md](docs/guides/release-watchdog.md).

### Local macOS signing & notarization credentials

On a configured dev machine the Developer ID signing and Apple notarization
credentials live in **`~/.config/pulp/secrets/`** — `notary.env` (App Store
Connect API-key trio `PULP_NOTARY_KEY_PATH` / `_KEY_ID` / `_ISSUER_ID`), the
`AuthKey_*.p8`, `keychain.env` (signing-keychain password + cert hashes +
`PULP_SIGN_P12_PW`), and `pulp-signing.p12` (Developer ID Application +
Installer). `pulp ship notarize` reads `notary.env` automatically; by hand:
`set -a; . ~/.config/pulp/secrets/notary.env; set +a` then
`xcrun notarytool submit <pkg> --key "$PULP_NOTARY_KEY_PATH" --key-id
"$PULP_NOTARY_KEY_ID" --issuer "$PULP_NOTARY_ISSUER_ID" --wait` and
`xcrun stapler staple <pkg>`.

**Check that directory before ever concluding "no signing/notarization
credentials."** These are machine-local (never committed); a fresh checkout
won't have them, but a set-up machine does. The full recipe — keychain
partition-list gotchas, inner-out bundle signing, multi-format PKG install
locations — lives in the [`ship`](.agents/skills/ship/SKILL.md) skill.

### Status Vocabulary

Use only these values for `status:` fields in manifests:
`stable`, `usable`, `experimental`, `partial`, `planned`, `unsupported`

### Platform-Specific Testing Tools

**macOS:**
- XcodeBuildMCP for building and running Xcode targets
- auval for Audio Unit validation
- `codesign --verify` and `spctl --assess` for signing validation
- Instruments for performance profiling

**Web/WASM:**
- chrome-devtools MCP for inspecting web builds
- Lighthouse for performance audits
- WebDriver for automated UI testing

**Cross-platform UI:**
- Screenshot capture and comparison (automated in CI)
- The component inspector (pulp-inspect) doubles as a validation tool
- WebDriver-based automation via tauri-plugin-webdriver patterns
- **Headless screenshot verification**: Before launching a UI window for visual inspection, use `render_to_file()` or the `--screenshot` flag on preview apps to capture a headless PNG and verify the rendering is correct. Never show the user an empty or broken window. Example: `pulp run --headless --screenshot ui.png` renders a standalone offscreen and saves the PNG without opening a window.
  - **Prefer the Skia backend for any UI with images** (assets, icons, imported designs). `render_to_png`'s default macOS backend is CoreGraphics. Its canvas now composites file images (`#6223 S34` wired the ImageIO decoder into `draw_image_from_file` / `measure_image_from_file`); before that it rendered each image's *filename as placeholder text* (empty boxes + scattered `*.png`), which looked like a broken import but was just the backend. Even now that CG draws images, the Skia backend (`ScreenshotBackend::skia`) is the fidelity reference — its gradient/anti-aliasing raster matches the live GPU compositor an import runs on, while CG's differs. `pulp import-design --validate` defaults to `--screenshot-backend skia` for this reason; only pass `coregraphics` deliberately. Re-render with Skia before calling a CoreGraphics render the import result. See the `screenshot` skill.

**Audio:**
- Golden-file comparison: render known input → compare output against reference
- Round-trip state serialization tests
- Latency measurement: high-resolution timer in audio callback
- Buffer size stress tests (32 to 4096 samples)
- Sample rate tests (44.1k to 192k)

### Plugin Install Policy

**NEVER install a plugin to system folders without passing validation first.**

The build process for plugin formats follows this pipeline:

```
Build → Validate → Install
```

- `pulp build` — builds the plugin bundle(s) in the build directory
- `pulp build --test` — builds + runs validation (auval for AU if installed, pluginval for VST3 if installed, CLAP dlopen tests)
- `pulp build --install` — builds + validates + installs to system folders (only if validation passes)
- `pulp build --install --skip-validation` — builds + installs WITHOUT validation (for debugging adapter code only, never for normal use)

**System plugin folders** (where DAWs scan):
- AU: `~/Library/Audio/Plug-Ins/Components/`
- VST3: `~/Library/Audio/Plug-Ins/VST3/`
- CLAP: `~/Library/Audio/Plug-Ins/CLAP/`

A plugin that crashes a DAW during scan is worse than no plugin at all. Validation is the gate. The `--skip-validation` flag exists for debugging but defaults OFF.

### Real-DAW Functional Smoke (REAPER) — opt-in, scoped

`auval` / `pluginval` / `clap-validator` prove a plugin **scans + loads**. They do
NOT prove a **functional** behavior happens in a host. Some bugs only appear in a
real DAW because the format adapter injects state no headless / standalone /
render-to-png path has — e.g. a synthesized Bypass param that made the reload
param-contract gate reject every in-DAW reload (2026-07-04; fixed `4a6e048f4`, caught
only by driving the plugin in REAPER).

So for **reload / editor / format-adapter** changes, run the real-DAW smoke
(`tools/testing/daw-smoke/reaper_smoke.py`) when you want functional proof beyond the
validators — **especially before asking a human to test**. It is **opt-in (default
OFF)**, enabled per-machine in `~/.config/pulp/daw-smoke.toml`, and runs only when the
diff touches the reload/editor/adapter allowlist AND the moment warrants it (initial
development of a behavior, or a risky change) — **NOT every build**. It is a ship gate
**only at certain times** (`enabled` + `gate` + path-hit); it degrades to a loud SKIP
when REAPER is absent (unless `strict`), and a SKIP is never a PASS. Bypass a single
commit with a `DAW-Smoke: skip reason="..."` trailer. It is zero-pollution (temp scan
path, always cleans up) and headless-safe (log-scrape, never `screencapture`). Full
rules + how-to: [docs/guides/daw-smoke.md](docs/guides/daw-smoke.md).

### Test in Every Worktree

Tests must pass in the worktree before creating a PR. CI runs the full matrix on PR. No merging with red tests.

For risky build-system or packaging work, "tests pass" also includes a clean detached validation pass with `./validate-build.sh`, not just an incremental rebuild in the existing `build/` directory.

When in doubt, validate in the branch/worktree first and merge to `main` second. The burden of proof should be on landing safely, not on fixing `main` after the fact.

### Local Diff-Coverage Check

Before pushing a PR, run local diff coverage to catch instrumentation or attribution regressions.
Coverage no longer runs it on pull requests; this advisory result is not a merge gate and still saves a CI roundtrip.

```bash
# Focused: only targets/tests the diff reaches (pre-push runs this)
tools/scripts/local_diff_cover.sh   # PULP_DIFF_COVER_SELECT=all: whole tree

# Targeted build (fast — builds only named test targets)
tools/scripts/local_diff_cover.sh pulp-test-widget-bridge

# Targeted build + focused CTest pass
PULP_DIFF_COVER_CTEST_REGEX='WidgetBridge' \
  tools/scripts/local_diff_cover.sh pulp-test-widget-bridge

# Skip (e.g. workflow-only or doc-only PRs)
PULP_SKIP_DIFF_COVER=1 tools/scripts/local_diff_cover.sh

# Same flow via the CLI
pulp coverage diff
pulp coverage diff pulp-test-widget-bridge
```

The threshold + surface filters live in
`tools/scripts/coverage_config.json` — edit there once and CI
(`.github/workflows/coverage.yml`) plus this local script stay in
sync. The pre-push hook runs this check enforcing-by-default;
`PULP_DISABLE_PREPUSH_DIFF_COVER=1` demotes it to
advisory if you genuinely need to push a known coverage gap.

**A slow `git push` is almost always this build — NOT the network.** Before you
ever diagnose a "stuck"/"hung" push as a network, SSH, MTU, or transport
problem, confirm it is not the pre-push diff-coverage build compiling. The hook
prints a loud `pre-push: DIFF-COVERAGE BUILD running` banner and a
`…diff-coverage build still running (Ns elapsed)` heartbeat every 30s precisely
so this is unmistakable — if you see those, it is a LOCAL BUILD (minutes), not a
dead socket, so do NOT kill it and do NOT go debug the network. (Downloads
working while a push "hangs" is the tell: `git fetch`/`ls-remote` succeed, so
the transport is fine.) When the work is already validated (e.g. via
`shipyard pr`), skip the build with `PULP_SKIP_DIFF_COVER=1 git push` and the
push completes in seconds. Do not background-and-kill a push at an arbitrary
timeout — that hides the banner/heartbeat and destroys the evidence.

**Two different knobs — pick the right one.** `PULP_DISABLE_PREPUSH_DIFF_COVER=1`
still runs the full configure + build, then only *demotes the failure* to
advisory — so it does NOT make the push faster. To skip the
build entirely, use `PULP_SKIP_DIFF_COVER=1`, which exits before any
configure/build while skill-sync / version-bump / compat gates still run. Reach
for `PULP_SKIP_PREPUSH=1` only when those other gates must be skipped too.

**Looks-hung vs actually-failed — two different symptoms.** A push that *looks*
hung right after this gate is the diff-cover build compiling, not the network —
wait for it. A push that genuinely *fails* with `Connection closed by remote
host` (or a similar abrupt drop) is a transient network blip, not a gate
rejection — just retry the push, or use `PULP_SKIP_DIFF_COVER=1` if the
diff-cover gate has already passed once and only the transport flaked.

The Claude Code slash command `/coverage-diff` invokes the same
script with the same args, so all four invocation surfaces share
one implementation.

**A reused `build-cov` reports WRONG NUMBERS, not just wasted disk — and every
ordinary check passes while it does.** Reclaiming it is a correctness
requirement after the branch changes, not only a space one.

Lead with the tell, because nothing else gives it away. In one observed case
the objects and every `.profraw` were NEWER than the source, all 270 tests
passed, the diff-cover report listed every changed file, and the number was a
plausible 82% — comfortably over the gate. The only signal was a line that is
easy to read past:

```
warning: 66495 functions have mismatched data     # corrupted
warning:  9764 functions have mismatched data     # same branch, clean build-cov
```

`llvm-cov` drops functions it cannot match to a binary, and a dropped function
reads as UNCOVERED. On byte-identical source with identical diff hunks,
`label.cpp` scored **70.5% corrupted vs 90.2% clean** — a 20-point swing, in the
conservative direction here but not guaranteed to be. Compare the mismatch count
against a known-clean baseline for the same suite; a raw count means nothing on
its own, since a healthy run already reports thousands.

The mechanism is sharper than "the directory is stale", and worth knowing
because a clean `build-cov` alone does not protect you:

> **The tests you run must come from the targets you built.**

`local_diff_cover.sh <targets>` builds ONLY the targets you name, while
`PULP_DIFF_COVER_CTEST_REGEX` selects whatever it matches. A narrow target list
with a broad regex therefore runs binaries nobody rebuilt — in the case above,
270 tests ran against 4 rebuilt targets, and the other ~266 binaries still held
a previous branch's objects. On a clean `build-cov` the same invocation ran 131
tests, because the stale binaries did not exist to run. That is also why the
corruption needs a branch switch to appear: within one branch the leftovers
still match.

So when passing targets, keep the ctest filter inside them, and remove this
worktree's `build-cov` after switching branches:

```bash
rm -rf build-cov            # this worktree only; never sweep while other lanes build
```

**Reclaiming coverage build dirs.** `local_diff_cover.sh` (and shipyard's
local validation, which runs it) creates a per-worktree `build-cov/` and never
cleans it. Across many worktrees these accumulate into hundreds of GB and fill
the disk — which then fails the next coverage build with "No space left on
device" (looks like a code failure; it is not). Reclaim them with:

```bash
tools/scripts/clean_build_cov.sh          # dry-run: list + total reclaimable
tools/scripts/clean_build_cov.sh --yes    # delete (idle-gated; skips an in-flight build)
```

It only ever removes dirs named `build-cov` / `build-coverage` or their
hyphen-suffixed variants such as `build-cov-phase6-gpu` (never
a source tree or the primary `build/`), and skips any coverage dir a live build
process is using. Tested by `tools/scripts/test_clean_build_cov.py`.

It scans **three** roots, because a coverage dir lands in any of them: the
sibling-worktree root (`PULP_WORKTREES_ROOT`, else this repo's parent), the repo
itself, and the repo's in-repo agent worktrees under `.claude/worktrees/`. The
last two are **not** under `PULP_WORKTREES_ROOT` on a host that points it at a
dedicated volume, as M3 must. Scanning only the first root there reported a
clean pass over 147.8 GB while 15.6 GB sat in the two roots it could not reach.
The dry run prints every root it scanned, so coverage is visible rather than
inferred.

**A full volume now fails fast and says so.** Before configuring or compiling
anything, `local_diff_cover.sh` checks free space on the volume that holds
`build-cov` and exits **3** with an explicit "NOT ENOUGH FREE DISK SPACE"
banner naming the volume, the free space, the requirement, and the
`clean_build_cov.sh` remedy. Without it a full disk read as
`[pre-push] gate failure(s) above; blocking push` roughly 20 minutes in, with
the word "disk" nowhere in the output — so the obvious next move was to go
debug the diff. The floor is `min_free_disk_gib` in
`tools/scripts/coverage_config.json` (15 GiB; a completed `build-cov` measures
14-24 GB, so this is a floor that catches a nearly-full volume, not a promise
that a from-scratch build fits). Override per run with
`PULP_DIFF_COVER_MIN_FREE_GIB=<gib>`; `0` disables the check.

**Reclaiming worktree build dirs.** The far larger consumer is `build/` — one
per worktree, 10-40 GB apiece, across hundreds of registered worktrees. Nothing
reaps them: "remove the worktree after landing" depends on remembering, and
most agent sessions end without a tidy closeout. `clean_worktree_builds.sh`
removes a worktree's `build/` and nothing else — never the worktree, never
source, never uncommitted work, so the worst case is a rebuild:

```bash
tools/scripts/clean_worktree_builds.sh            # dry-run: list + total reclaimable
tools/scripts/clean_worktree_builds.sh --verbose  # also explain every skip
tools/scripts/clean_worktree_builds.sh --yes      # delete
```

It only considers directories `git worktree list` reports for this repository
(`build` and `build-*`, so coverage/sanitizer trees are in scope), and deletes
only when **all five** hold: the exact head is a strict ancestor of current
`origin/main`; that head is proven landed, **either** by the lineage registry
recording it `merged` with a PR URL **or** by git ancestry alone; the build has
been idle beyond `PULP_WORKTREE_BUILD_IDLE_HOURS` (default 2) across its entire
tree; no live process names, has its cwd in, or holds an open file under the
worktree; and the physical path/common Git directory re-pass a fresh registry
check at deletion time. Removal first renames `build/` from an already-opened
physical worktree directory, so replacement-path races cannot redirect it.
**Absence of a registry row is not evidence of non-merge** — 54 provably merged
worktrees held 947 GB on 2026-09-13 because nobody recorded a closeout — but a
**squash**-landed head still needs its PR URL, that head being deliberately not
an ancestor (`worktree_lineage.sh reconcile` back-fills them, zero API calls).
**An explicit `active` row still vetoes, and ancestry may not overrule it**:
ancestry proves a head *landed*, never that work there *stopped*. A deleted
remote branch is still not completion evidence. The mutable gates are re-checked
immediately before removal. If `origin` or process state is unavailable, or full
Git history cannot be established, it removes nothing (exit 3). The main
checkout is never reaped. `PULP_WORKTREES_ROOT` narrows the sweep and is echoed
in the header, because it is often already exported and silently halves the
totals; `PULP_REAP_SAME_DEVICE_AS=<path>` confines candidates to one filesystem,
since free space is per-volume. A build that holds a hand-made file (`build_hand_made.py`) stays and is
named. Tested by `tools/scripts/test_clean_worktree_builds.py`.

Scheduling either reaper is deliberately not wired up here — whether a machine
runs one on a timer is an operator decision.

### Pre-Push Gates Check

`tools/scripts/gates.sh` is the on-demand runner for the cheap
sub-second gates the pre-push hook also runs (skill-sync,
version-bump, compat-sync, deps-audit). It does NOT run the slow
diff-cover lane. Use it before `git push` when you want a fast safety
net independent of the git hook. Named to align with Shipyard's
planned `shipyard gates` subcommand
(planning/2026-05-19-shipyard-preflight-upstream-proposal.md).

```bash
tools/scripts/gates.sh                 # uses origin/main as base
tools/scripts/gates.sh main            # custom base
```

**Bypass priority — reach for the surgical knob first.** The 2026-05-18
pre-push lesson: `PULP_SKIP_PREPUSH=1` on a brand-new commit (not a
rebase) skipped skill-sync, the missed SKILL.md update caught the PR
in CI ~20 minutes later, and burned a roundtrip. Pick the bypass that
maps to the one gate you genuinely need to skip, not the nuclear
"skip everything" knob:

| When you need to                          | Use (surgical)                                  | Avoid (nuclear)                  |
|-------------------------------------------|-------------------------------------------------|----------------------------------|
| Skip the diff-cover BUILD (push fast)     | `PULP_SKIP_DIFF_COVER=1 git push`               | `PULP_SKIP_PREPUSH=1 git push`   |
| Run diff-cover but ignore its result      | `PULP_DISABLE_PREPUSH_DIFF_COVER=1 git push` (still builds) | `PULP_SKIP_PREPUSH=1 git push`   |
| Demote all gates to advisory              | `PULP_DISABLE_PREPUSH_GATES=1 git push`         | `PULP_SKIP_PREPUSH=1 git push`   |
| Skip skill-sync for a single commit       | `Skill-Update: skip skill=<name> reason="…"` trailer | `PULP_SKIP_PREPUSH=1 git push`   |
| Skip version-bump for a single commit     | `Version-Bump: skip reason="…"` trailer         | `PULP_SKIP_PREPUSH=1 git push`   |
| Force-push after rebase (gates ran cleanly on pre-rebase content) | `PULP_SKIP_PREPUSH=1 git push --force-with-lease` (legitimate nuclear use) | — |

If `gates.sh` fails, fix the listed gate and re-run — don't reach
for `PULP_SKIP_PREPUSH=1` unless you're in the rebase case above.

---

## RepoPrompt Usage

Use RepoPrompt to build context efficiently across Pulp's codebase. Key workflows:

- **Context building:** Use `context_builder` to understand subsystem interactions before making changes
- **Code review:** Use `context_builder` with `response_type="review"` after changes for thorough review
- **Cross-reference:** Use RepoPrompt to reference our own code, external SDK code, and safe-to-study projects

RepoPrompt is available globally as an MCP server.

### CRITICAL: RepoPrompt explores the local worktree, not origin/main

RepoPrompt's `context_builder`, `file_search`, and `get_code_structure` read files from whatever branch/commit the local worktree has checked out. **If the worktree is on a feature branch or behind main, RepoPrompt will not see code that has been merged to main via PR.**

**Before any audit, assessment, or "what exists in the codebase" query:**

```bash
# Always verify what's actually on main first
git fetch origin main
git log --oneline origin/main | head -10

# For thorough exploration, create a fresh worktree from origin/main. Resolve
# PULP_WORKTREES_ROOT using the host policy under "Parallel Work via Worktrees".
git worktree add "$PULP_WORKTREES_ROOT/pulp-audit" origin/main
# Then point all searches at that fresh worktree, NOT the main repo dir
```

**Never trust "file not found" from RepoPrompt without checking which branch you're on.** Multiple worktrees (feature branches, depth-pass branches, etc.) can cause RepoPrompt to explore the wrong code.

---

## Commit Standards

- Commits on main are clean and purposeful
- Commit messages: imperative mood, explain why not just what
- No "WIP", "fix", "stuff", "misc" commits on main
- Squash exploration work before landing
- Every commit should build and pass tests
- Sign commits if GPG is configured

### Git hygiene in a submodule repo (avoid the `planning` gitlink trap)

This repo carries the `planning` submodule. A recurring, expensive mistake is
**accidentally bumping the `planning` gitlink**:

- **Never `git add -A` / `git commit -a` here.** Stage explicit paths. `add -A`
  will happily stage the `planning` submodule pointer (and any other incidental
  change) into a feature commit.
- **After `git reset --hard <ref>`, run `git submodule update`.** `reset --hard`
  moves the index gitlink but leaves the submodule *working tree* at the old
  commit; a later `git add -A` then re-stages that drifted pointer. (`.gitmodules`
  `ignore = all` does NOT prevent this — it only hides the pointer from
  `status`/`diff` while `add -A` still stages it. Verified; do not rely on it.)
- The **`planning-gitlink` gate** (pre-push + CI, `tools/scripts/planning_gitlink_guard.py`)
  fails a PR that moves the pointer without a `Planning-Bump:` trailer. A
  deliberate re-pin is fine — add `Planning-Bump: reason="..."` to a commit in
  the range. To drop an accidental bump:
  `git restore --staged --worktree planning && git submodule update planning`.

### Pre-PR closeout — review then sweep (standing expectation)

Before finalizing a non-trivial PR (any change with real runtime surface, not
docs-only), run a two-part review and fix what it surfaces — this is expected of
every agent (Claude and Codex) and contributor, not optional:

1. **Architectural / code-health review** — files growing past ~1k LOC or mixed
   concerns; missing modularization/extraction; leaky abstractions or duplicated
   logic; temporary hacks becoming architecture; poor runtime/importer/render/
   layout/platform boundaries; awkward/hard-to-extend APIs; unclear naming/
   ownership; hidden coupling; helper sprawl. Separate **must-fix-before-PR /
   should-fix-soon / acceptable-for-now**; prefer small targeted refactors; fix
   the must-fix items before the PR.
2. **Adversarial review** (complete-feature bar, not happy-path) — hunt for
   correctness bugs, missed edge cases, and unverified claims.

Run both **inline by default** or via `/code-review`; `autoreview` and the thermo-nuclear
skills are **opt-in**. Depth scales with risk ([`docs/guides/code-review.md`](docs/guides/code-review.md));
new public headers follow [`docs/guides/api-design.md`](docs/guides/api-design.md) (`api-design` skill).

---

## Working with AI Tools

### Claude Code
- Use the pulp-claude plugin commands for project workflows
- Use ralph-loop for sustained iterative work in worktrees
- Use explore branches for uncertain work so AI mistakes don't pollute main
- Provide specs as context when implementing (paste or reference via RepoPrompt)

### RepoPrompt
- Primary tool for building deep context about the codebase
- Use for code review, architecture questions, and cross-subsystem understanding
- Context persists for follow-up questions

### General
- AI tools are collaborators, not autopilots. Review all generated code.
- Tests validate AI output. Don't trust, verify.

### Local-dev audio etiquette

Several Pulp dev workflows can produce host audio out of the user's
speakers without warning: `xcrun simctl launch` of an iOS Sim app that
opens a virtual coreaudio device, `auval` validating an AU plug-in,
loading any AUv3/VST3/CLAP into a host (Logic, GarageBand, REAPER,
AUM, Cubasis) for scan or validation, `pulp run` of a standalone target
(including visually headless live-probe commands such as
`--audio-probe-json`), or any test that exercises the audio render path
with non-zero gain on an unmuted bus. If the user
is listening to music, on a call, near sleeping people, or just away
from the desk, mystery audio is at minimum confusing and at worst
embarrassing or harmful.

Until issue [#3173](https://github.com/Generous-Corp/pulp/issues/3173)
ships a real solution (announce-before / bounded-duration / muting /
configurable signature / `audio_consent` knob), the interim contract
for every agent (Claude Code, Codex, human-driven scripts) is:

1. **Announce before launching.** In the user-facing message that
   dispatches the work, include a one-liner naming the source and an
   expected duration: "heads up — about to launch the iOS Sim with
   the demo plugin; audio may be active for ~30s while the cube
   renders." Same for `pulp run`, `--audio-inspector`,
   `--audio-probe-json`, `auval`, host launches, etc. Prefer
   `HeadlessHost`, the audio observability harness, or Audio Doctor for
   no-speaker checks whenever the live device is not the thing being tested.
2. **Cap the duration.** Pre-PR / pre-merge verification steps that
   open an audio device should have a hard wall-clock cap. Don't let
   a verify wait hang an open coreaudio session for hours; terminate
   the launch after the relevant marker fires (or after ~90s if it
   doesn't).
3. **Tear down promptly.** When verification is done, terminate the
   launched app and shut down the Sim (`xcrun simctl terminate ...`
   + `xcrun simctl shutdown ...`) rather than leaving it open. Same
   for `auval` host processes, REAPER / Logic test instances.

When [#3173](https://github.com/Generous-Corp/pulp/issues/3173) lands a
real solution, **remove this section** and replace it with a pointer
to the new mechanism. This contract exists only because the proper
fix is still on the issue tracker.

---

## Shared Agent Skills

**`.agents/skills/` is read by BOTH Claude Code and Codex CLI.** It is the single
source of truth — do not duplicate skills into `.claude/skills/` or
`.codex/skills/`, and do not assume a skill is Claude-only. When you write a new
skill, it lands here and every agent gets it.

That cuts both ways, and it is worth being precise about which layer you need:

| You want… | Put it in | Reaches |
|---|---|---|
| Guidance an agent should follow | `.agents/skills/<name>/SKILL.md` | Claude **and** Codex — but only when the agent *invokes* it |
| A rule that must hold no matter who or what is driving | a script + `.githooks/pre-push` | **everyone** — every agent, every human, `gh`, `shipyard`, `pulp pr` |

A skill cannot enforce anything: it is guidance, and it only fires if an agent
chooses to read it. A human running `gh pr create`, or `shipyard pr` itself, will
never consult one. If the behaviour genuinely must always happen, it belongs at
the push — the one choke point every route to a PR passes through. Prefer a skill
for judgment, and a hook for invariants. (Worked example: `pr-batching` is a
skill for the *decision*, backed by `tools/scripts/pr_batch_advisor.py` in the
pre-push hook so the question always gets asked.)

### Skill Versioning

Skills are committed with the code. A skill must never reference CLI commands, scripts, or features that don't exist at the same commit. If a skill depends on a script, list it in the `requires` frontmatter and check for its existence before running.

### Self-Enhancement

When you create a new repeatable workflow, CLI command, or multi-step pattern that would benefit other sessions or agents, check if it should become a skill:

1. **Is it repeatable?** If you'd do the same steps again next time, it's a skill.
2. **Is it project-specific?** Put it in `.agents/skills/`. Global personal skills go in `~/.codex/skills/` or `~/.claude/skills/` instead.
3. **Create or update** the SKILL.md with name, description, and clear step-by-step instructions.
4. **Don't over-skill** — simple one-off tasks don't need a skill. The bar is "would this save time on the third occurrence?"

When updating existing skills, preserve backward compatibility — don't remove commands that older checkouts might still need. Add new capabilities alongside existing ones.

### Current Skills

Alphabetical. One line of purpose per skill. Each directory at `.agents/skills/<name>/SKILL.md` carries the authoritative, full description. `tools/scripts/skill_path_map.json` owns the source-path → skill mapping used by `skill_sync_check.py` to enforce SKILL.md updates on mapped edits.

<!-- generated:start id=skills-digest -->
| Skill | Purpose |
|-------|---------|
| `aax` | Optional AAX support for Pulp, including developer-supplied Avid SDK setup, CMake enablement, DigiShell/AAX Validator workflows, and local AAX builds on macOS or Windows. |
| `ableton-link` | Configure, implement, and test Pulp's optional desktop Ableton Link tempo-sync adapter while preserving the developer-supplied SDK, licensing, realtime, latency-compensation, and no-install boundaries. |
| `agent-capabilities` | Maintain Pulp's installed design-time agent capability manifest and public-surface ledger. |
| `android` | Android platform development for Pulp — NDK cross-compilation, Oboe audio, Dawn/Skia GPU rendering, JNI bridge, touch interaction, emulator workflows, and end-to-end smoke validation. |
| `api-design` | Design rules for new public headers and APIs in Pulp: layering of the audio core, strong types for quantities, small composable processors, separation of processing, model and presentation, lean includes, and docs order. |
| `ara` | Optional ARA support for Pulp, including developer-supplied ARA SDK setup, CMake enablement, adapter companion APIs, validation, and ARA-aware plugin implementation guidance. |
| `audio-harness` | The measurement surface for ALL Pulp DSP and audio-pipeline work — read it BEFORE writing or gating DSP, not only when something already sounds wrong. |
| `audio-headless-debug` | Reproduce and debug "only happens in a DAW" audio plugin bugs (cutouts, glitches, parameter-change failures) entirely offline — headless Processor scenes for DSP bugs and a standalone AudioUnit host probe for adapter/host-interaction bugs. |
| `auv2` | Audio Unit v2 adapter work for Pulp — picking the right AU component type (aufx/aumf/aumi/aumu) and its matching entry macro, wiring MIDI input and output (including the aumi MIDI-processor adapter), sharing the base-class-free adapter surface, and avoiding the DAW-side component cache that silently masks repackaging. |
| `auv3` | Audio Unit v3 (AUAudioUnit) format adapter for Pulp — render-block wiring, parameter tree bridging, MIDI / sysex via AURenderEvent, sidechain pulls, state persistence, iOS extension surface, and the pitfalls discovered while wiring the adapter. |
| `ci` | Local and cloud CI for Pulp — validate branches, create PRs, merge on green. |
| `clap` | CLAP format adapter for Pulp — how Processor bridges to clap_plugin_t, how parameters / modulation / sidechain / MPE / UMP / sysex flow, and the pitfalls discovered while wiring the adapter. |
| `cli-maintenance` | Checklist and decision tree for adding, modifying, or removing CLI commands. |
| `cmajor-external` | Use Pulp's MIT-safe Cmajor support lane via source-owned patches, an external `cmaj` toolchain, and explicit generated-artifact workflows. |
| `code-comments` | How to write source comments, doc comments, and test names/tags that have lasting value, and what never to write. |
| `content` | Validate, install, update, list, rescan, remove, and reveal data-only Pulp content packs for installed plugins. |
| `contrib-intake` | Maintainer side of an outside contribution — find what has arrived (fork PR, issue, or patches sent out-of-band), adopt it into an in-repo branch with authorship intact, review it against the repo's bar, and ship it through the normal merge path. |
| `contribute` | Prepare an outside contribution to Pulp or Forge that a maintainer can land with minimal rework — routing (Core vs Forge), local build and test on a plain Mac, the checks that are worth running without Shipyard/Tart/VMs, and the handoff format. |
| `daw-smoke` | Real-DAW (REAPER) functional smoke for reload/editor/format-adapter changes — opt-in, scoped, headless-safe, zero-pollution |
| `decide` | Ask Daniel a blocking decision as options with a recommendation and honest pros/cons, rather than prose. |
| `engine` | Query, recommend, and switch the Pulp JS engine backend (QuickJS, JavaScriptCore, V8). |
| `faust` | Create Faust DSP plugins in Pulp using Pulp-owned reference DSPs, optional external code generation, and the FaustProcessor template wrapper. |
| `forge-app-delivery` | Building and shipping a Forge app (Modular, Instrument, MIDI, FX, and the sequencer work to come) as a signed installer somebody else can actually use. |
| `forge-modular` | Forge Modular's generator, patch checker, module pack and Forge-worktree seam — the traps that make green results untrue |
| `friction-report` | Turn a moment of friction — a conflicting PR, a wedged runner, a mysterious red check, a repeated manual chore — into a durable, actionable report. |
| `handoff` | Coordinate a cross-session or cross-machine handoff — snapshot the open work, write a status doc to the pulp-planning repo on main, and emit a ready-to-paste goal prompt that links it, so a fresh session (often on another machine) can pick up and finish. |
| `heritage-profile` | Research, author, validate, render, and archive data-only Pulp Sample Heritage profiles. |
| `hosting` | Load, run, and test VST3 / AU / CLAP / LV2 plugins from Pulp code. |
| `import-design` | Import designs from Figma, Stitch, v0, Pencil, React Native, or Claude Design into Pulp web-compat JS with automated visual validation. |
| `installable-tools` | The acceptance bar for anything Pulp can install (a `pulp tool` registry entry, `pulp add` package, or any downloadable). |
| `intel-canary` | Maintain Pulp's macOS Intel (x86_64) portability lint and CI tiering — the PULP_INTEL_CANARY configure gate, intel_canary_lint.py + its allowlist, and the Tier 0-3 workflows (build.yml canary step, intel-portability.yml, nightly-intel.yml, release-cli.yml universal gate). |
| `ios` | iOS platform development for Pulp — iPhone/iPad AUv3 app extensions, iOS Simulator builds, UIKit window host, CoreAudio IO audio, touch & Apple Pencil input, XcodeBuildMCP automation. |
| `jsfx-subset` | Work in Pulp's bounded JSFX lane using source-only examples, subset validation, and explicit exclusions like no `@gfx`. |
| `kits` | Search, inspect, plan, apply, remove, pack, and scaffold local Pulp package manifests. |
| `lv2` | LV2 format adapter for Pulp — the Turtle manifest the build emits by asking the module to describe itself, port indices as a saved-session wire format with one shared layout, host transport arriving as a time:Position atom on the MIDI port, the optional buf-size feature that is a hint and not a guarantee, state:interface versus control ports, and the real-time rules run() has to keep. |
| `midi-learn` | Add or change MIDI Learn in a Pulp plug-in or in the SDK itself. |
| `mise` | Use Pulp's locked mise toolchain consistently across macOS, Linux, and Windows. |
| `moonbase` | Optional Moonbase license-activation integration for Pulp — load-bearing compile settings, OpenSSL-at-configure caveat, the moonbase-pulp User-Agent contract, audio-thread gating + click-free fade, async start/pump, the interactive native (no-WebView) activation editor (frame-tick polling + the don't-rebuild-mid-event trap), loadable plugin/standalone formats, and headless screenshots. |
| `motion` | Debug or validate Pulp animations / transitions / scroll behavior using in-process motion fixtures and offline visual analysis. |
| `mpe` | Build an MPE-aware Pulp synth — opt into MPE via PluginDescriptor, consume per-note pitch bend / pressure / timbre from MpeBuffer, and route voices through MpeVoiceAllocator without reinventing channel tracking. |
| `packages` | Search, suggest, add, and browse third-party audio packages. |
| `playback` | Pulp timeline transport, immutable compiled playback programs, bounded arrangement audio rendering, block-level publication latches, stable shells, and ProcessContext projection. |
| `pr-batching` | Decide whether several finished branches ship as ONE PR or stay separate. |
| `pr-review-sweep` | Sweep a PR's automated + human review comments and act on them — especially for material (large / logic-bearing) PRs. |
| `prototype-loop` | Leveraged-prototype dev loop (`pulp loop`) — focus marker plus normal watch/rebuild loop, with AOT analyzer guidance and deferred ar-swap/PR-monitor playbook. |
| `prove-before-showing` | Prove a UI or generation feature actually works before asking a human to look at it. |
| `proxy-first-eval` | Judge whether a change made things better with demonstrable proxy measures tied to the mechanism it targets, not wall-clock time. |
| `pulp-vellum-change-routing` | Route repository-qualified changes across Pulp and Vellum using Pulp's exact ownership projection. |
| `pulp-web-demo` | Generate and maintain browser demos of Pulp audio plugins (both web ABIs — WAM and WCLAP) from one declarative config, so every demo mounts the SAME shared player and the two ABIs stay in lockstep. |
| `render-toolchain-update` | Update Pulp's pinned Skia, Dawn, and optional V8 prebuilts as one milestone-matched render-toolchain release. |
| `rmlui` | Where RmlUi fits in Pulp, and when not to use it. |
| `screenshot` | Capture faithful PNGs of Pulp view trees / imported UIs headlessly. |
| `screenshot-sync` | Keep a plugin/demo repo's screenshots in sync with its UX. |
| `sdf-text` | Work with Pulp's SDF / MSDF / PSDF glyph atlases — building, sampling via SkSL, and the shared text-layout helpers. |
| `ship` | Sign, notarize, package, and distribute Pulp plugins and apps across macOS, Windows, and Android |
| `skia-gpu-build` | Enable a Skia + Dawn GPU build of Pulp (MacGpuWindowHost, Skia Graphite). |
| `streams` | Pick the right Pulp Stream for a given I/O task, wire async callbacks correctly without deadlocking the worker, and avoid the backpressure / cancellation footguns in `pulp::runtime::AsyncStream`. |
| `stretch` | Offline time-stretch / pitch / varispeed — character modes, fine-tune presets, A/B toolkit, and the honest quality state, so an agent can pick a mode, dial it in, and ship a plugin with it. |
| `tart-ci` | Stand up a fast, cached, isolated, disposable macOS CI lane on Tart — layered golden VM images, ephemeral per-job GitHub Actions runners, host-mounted caches, and a reusable per-repo vm-image manifest. |
| `test-audit` | Decide whether a Pulp test earns its place — before writing it, when reviewing one, or when sweeping a subsystem for low-value, duplicated, or mis-routed tests. |
| `text-metrics` | Baseline, half-leading, and font-face resolution for Label and captured (browser-imported) text — the arithmetic that decides where a glyph lands and how wide the box must be, plus the measure-vs-paint divergences that make text clip or sit low without any test going red. |
| `threejs-bridge` | Build or iterate on Pulp's native Dawn-backed Three.js workflow using the real three.webgpu.js renderer, focused bridge tests, and native demo capture. |
| `timebase` | Pulp musical/media time primitives, exact beat divisions, tempo and meter maps, transport-range grid projection, inline and order-preserving groove projection, coordinate randomness, streaming cursors, and quantization arithmetic. |
| `timeline` | Build, edit, validate, explain, render, import, or integrate Pulp timeline projects through the CLI, MCP tools, or C++ SDK. |
| `trace-analysis` | The investigation harness for "why is this slow?" over a Pulp Perfetto trace (.pftrace). |
| `trace-sql` | SQL discipline for querying Pulp Perfetto traces (.pftrace) with trace_processor — idempotent CREATE OR REPLACE PERFETTO views, GLOB not LIKE, dur = -1 incomplete-slice handling, EXTRACT_ARG for span args, joining on stable utid/upid, SPAN_JOIN PARTITIONED, and the draft→validate→execute loop. |
| `update-demos` | Rebuild, re-pin, and republish Pulp's downstream demo/example repos against a new or the latest SDK. |
| `upgrade` | Guide users through `pulp upgrade` — discover new CLI releases, interpret migration notes for the hop they're performing, and apply breaking-change fixes (CMake macro renames, API surface changes, config file moves). |
| `vellum-editor-performance` | The performance contract for a plug-in editor built with Pulp and Vellum (`--ui vellum`, `pulp_add_vellum_editor_package`, a scripted Vellum editor). |
| `video-proof` | Record, compose, publish, serve, and review short desktop validation video proofs for Pulp UX/test-harness work. |
| `view-bridge` | Plugin editors — load before writing or changing a JS/scripted plugin UI, its create_view(), or anything an editor does at open (view-first document load, never blocking the host's view-creation call), or a UI that animates, shows meters, analyzers or modulation, or handles pointer drawing, drag or zoom, and for editor lifecycle and multi-view attach. |
| `vst3` | VST3 format adapter for Pulp — SingleComponentEffect wiring, bus arrangement negotiation, parameter / MIDI event routing, state round-trip, and the pitfalls discovered while wiring the adapter against Steinberg's SDK. |
| `web-plugins` | Pulp in the browser — the WAM v2 and WebCLAP adapters, the wasm runtime, the Skia/WebGL2 browser window host, and the WebGPU (emdawnwebgpu) GPU-audio lane. |
| `webview-ui` | Build or iterate on a Pulp WebView UI using the native WebView bridge, embedded assets, directory-backed dev resources, and focused WebView validation. |

This table of 74 skills is GENERATED from each
`.agents/skills/<name>/SKILL.md` frontmatter by
`tools/scripts/skills_doc_check.py --write`. Do not edit it by hand.
<!-- generated:end id=skills-digest -->

When adding a new skill, register its subsystem in `tools/scripts/skill_path_map.json` and run `python3 tools/scripts/skills_doc_check.py --write` to regenerate this table and `docs/reference/skills.md`.

### Claude Code Plugin

Pulp ships as a Claude Code plugin with slash commands (`/test`, `/create`, `/status`, `/validate`, `/design`, `/ship`, `/import-design`, `/audio-harness`), skills, and hooks. The plugin manifest is at `.claude-plugin/plugin.json`. See `docs/guides/claude-code-plugin.md` for installation and full details.

### How a PR lands here

- **Open the PR and stop.** `shipyard pr --base main --no-arm`. Never arm, enqueue, auto-merge or merge: admission has exactly one writer.
- **Review:** a standing reviewer posts an exact-head APPROVE or a HOLD once required checks are green. Never approve your own team's work.
- **Admission:** the m3 steward tick (every 5 minutes) enqueues approved green heads into GitHub's native merge queue, which batches up to 5 (grouping ALLGREEN; see decisions contract row 11).
- **On a HOLD:** fix what it names, with a test. Merge `origin/main` (never rebase or force-push). Push once and comment `repaired: ... at <sha>`; the PR re-enters review on its own.
- **macOS first.** A Windows- or Linux-only failure gets a `PARKED/<platform>` issue with evidence and never blocks a macOS landing.
- **Labels the pipeline skips:** `superseded`, `owner-decision`, `PARKED/<platform>`.
- Launch agents with `sr claude` / `sr codex` and use the smallest model that fits (Haiku or Codex Luna for mechanical work, Sonnet or Codex Terra/Sol for fixes, Opus/Fable/Codex Astra for security, signing and release diffs).
- Steward log on m3: `~/Library/Logs/shipyard-steward-tick/summary.log`.

### CI Workflow

Open PRs with Shipyard; admission is described in "How a PR lands here". Current Pulp branch protection requires the
macOS lane; Linux and Windows still run in GitHub Actions but are advisory
unless branch protection changes. When the macOS lane wedges or
Shipyard itself drifts, see the `ci` skill's *Self-hosted runner ops*
section for the v0.56.2+ toolkit (`shipyard rescue` / `runner watch
--kill-hung-workers` / `update`).

#### The `ship` workflow (primary path for all agents)

```bash
# Primary path for "ship this" / "push a PR" / any natural-language ship trigger:
shipyard pr

# Useful options (v0.20.0):
shipyard pr --base main                         # base ref must NOT include `origin/` — Shipyard prepends it internally (Shipyard #301)
shipyard pr --no-apply-bumps                    # hard-fail on missing version bumps
shipyard pr --skip-bump plugin --bump-reason="test-only change"
shipyard pr --skip-skill-update ci --skill-reason="docs-only"
shipyard pr --skip-target NAME                  # deliberate lane skip (rarely needed:
                                                # only `mac` is declared by default)

# Docs-only PR (no source under core/**, examples/**, ship/**, tools/cli/**, no
# CMakeLists.txt change). Skip the pre-push diff-cover gate — it triggers a
# full CMake configure + build that fails in fresh worktrees lacking Skia and
# FetchContent dependencies. Upstream fix tracked at pulp #2021 (auto-detect
# docs-only and skip diff-cover). The SSH targets no longer need skipping —
# they are not declared (see `.shipyard/config.toml`).
PULP_SKIP_DIFF_COVER=1 shipyard pr --base main

# `pulp pr` is a Pulp-side wrapper; it defaults to shipyard pr and reports
# opt-out workflows via `pulp status`. Agents should prefer `shipyard pr`.
pulp pr

# Lower-level Shipyard commands — use only for diagnostics or recovery, NOT as the
# default ship path:
shipyard run                              # validate current branch
shipyard ship                             # resume/operate on an existing Shipyard-managed PR

# SSH preflight (v0.20.0+ / Shipyard #106): exit codes are distinct.
#   0 — success
#   1 — validation failed
#   2 — configuration error
#   3 — backend unreachable (new; surfaces within 10s with classified reason)
# Use --skip-target NAME for DELIBERATE lane skips (no probe).
# Use --allow-unreachable-targets only when you genuinely want to proceed despite
# an unreachable backend — it now prints a loud "⚠︎ VALIDATION GAP" banner naming
# the skipped lane.
```

The CI skill (`.agents/skills/ci/SKILL.md`) is the single source of truth for landing code. Normal ship cycle:

1. Run `shipyard pr` — never `gh pr create` + `shipyard ship` separately (that bypasses the skill-sync and version-bump gates)
2. The orchestrator runs skill-sync + version-bump gates, commits any bumps, pushes, and opens/tracks the PR (with `--no-arm`, it stops there: the steward admits it after review)
3. The required GitHub checks (the `macos` gate on the self-hosted Mac VMs, plus the other required contexts) decide whether it lands. Shipyard's local `mac` lane is opt-in (`default = false`) and runs only with `shipyard pr --target mac`; by default `shipyard pr` reports `validation: delegated` and writes no ship-state
4. GitHub Actions runs Linux and Windows on GitHub-hosted runners as advisory checks
5. Posts a closeout comment

`local_ci.py` remains in the repo as a legacy fallback but is scheduled for removal.

#### GitHub Actions

PRs trigger `.github/workflows/build.yml` on all three platforms. macOS routes
to the local self-hosted runner through `PULP_LOCAL_MACOS_RUNS_ON_JSON` when
that repo variable is set. Linux and Windows use GitHub-hosted runners and are
advisory unless explicitly required by branch protection.

**A slow / stuck PR is worth investigating before assuming runner saturation.**
Saturation is possible (a real burst, or a wedged runner), but the required
`macos` gate runs on the local M1/M3/M5 event-class JIT pool, so confirm it
rather than assume it. Before concluding capacity:
(1) check whether a `pull_request` run exists **on the head SHA**
(`ghapp api 'repos/Generous-Corp/pulp/actions/runs?head_sha=<sha>'`). If none
does, the trigger did not admit the PR — `shipyard landability <PR>` names which
clause — and the fix is a `synchronize` **push**, not a dispatch. Do **not**
reach for `ghapp workflow run`: a `workflow_dispatch` run checks out the branch
tip rather than `refs/pull/N/merge`, so it is the wrong proof under `strict:
true` even where GitHub accepts the check. (The older claim here — that an
App-opened PR does not auto-trigger `pull_request` workflows — is **false** and
was withdrawn: pulp#8277 was opened by `shipyard-local[bot]` and carries 25
`pull_request` runs plus a `pull_request_target` run on its head; spectr#120 was
App-authored and its trigger was evaluated exactly as documented, correctly
refusing on `branches: [main]`.) Also note a run's `pull_requests[]` array can
be **empty** on a genuine `pull_request` run, so never filter on it — key on
`head_sha` + `event`;
(1b) if a run **does** exist on the head SHA but sits `pending` with **zero
jobs**, the trigger admitted the PR and a superseded run is still holding the
`build-<ref>` concurrency group. The required check is absent because its JOB
was never created, not because the trigger refused — so a `synchronize` push
only stacks another run behind the same squatter. Do **not** push. Sweep the
repo instead (`actions/runs?status=pending` and `?status=queued`, filter
`name=="Build and Test"`, group by `head_branch`), confirm the live head with
`git ls-remote origin refs/heads/<branch>`, then force-cancel the run on the
*stale* head — the one that still has jobs:
`ghapp api --method POST 'repos/Generous-Corp/pulp/actions/runs/<id>/force-cancel'`.
Plain `/cancel` returns an empty `{}` either way and will not move a run whose
jobs were never assigned, so read the run status back instead of trusting the
response;
(2) check for a version-bump race (PR goes `DIRTY` on the `CMakeLists.txt`
VERSION line — re-merge `main`); (3) only then verify capacity from queue age,
host supervisor/lease state, and an exact repository-visible job assignment.
A JIT runner census alone proves neither idle capacity nor outage.
GitHub-*hosted* advisory lanes queue independently and don't block merge. Full
diagnosis + the non-Shipyard fallback: the `ci` skill, "Diagnosing a slow /
stuck PR."

#### Routing and landing digest (generated)

<!-- generated:start id=ci-routing-digest -->
Required routing lanes on DECLARED supply (`tools/scripts/fleet_advertised_labels.json` @ `unknown`), never live service. Workflow-name matching, advisory lanes, and undeclared selector variables: `runner_topology_check.py --mode=static`; live: `--mode=report`.

- `PULP_LOCAL_MACOS_RUNS_ON_JSON`: REACHABLE on merge_group, pull_request, workflow_dispatch by m1, m5, m5studio, studio
- `PULP_ALIAS_RUNS_ON_JSON`: HOSTED
- `PULP_PREAMBLE_RUNS_ON_JSON`: HOSTED
- `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON`: SENTINEL `local-only`; override `macos-overflow-local-only`
- `PULP_RELEASE_MACOS_RUNS_ON_JSON`: labels advertised by m1, m5, m5studio, studio
- `PULP_INTEL_RELEASE_MACOS_RUNS_ON_JSON`: HOSTED
- `PULP_VELLUM_TRUSTED_RUNS_ON_JSON`: UNKNOWN (supervisor `proxmox-systemd` is outside the snapshot)

Active routing overrides (`runner_topology.json` `overrides`; an expired one fails every mode):
- `macos-overflow-local-only`: `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON` = `local-only`, owner daniel, since 2026-09-05, expires 2027-01-15. Revert when: Hosted overflow is re-approved, or local gate capacity proves insufficient under measured queue age.

Landing API traps (verify with `decisions_contract.py --mode probe --live`, manual only, Shipyard >= 0.208.0):
- REST `pulls/<n>.auto_merge` (and GraphQL `autoMergeRequest`) read null for a PR the merge queue already holds; read GraphQL `mergeQueueEntry`.
- Classic branch protection omits a ruleset-based merge queue; query `repos/<o>/<r>/rulesets` before concluding there is no queue.

GENERATED by `tools/scripts/ci_routing_digest.py --write`. Do not edit by hand.
<!-- generated:end id=ci-routing-digest -->

#### Runner priority (hard rule)

**No Namespace.** Namespace cloud macOS runners are a *paid* overflow we do NOT
use (cost). The capability stays wired in Shipyard / `build.yml` as an explicit,
operator-dispatched break-glass option, but it is OFF by default and must never
be auto-routed. Keep `PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON` (and the
Linux/Windows equivalents) **UNSET**, and **never hijack that variable to point
at self-hosted runners** — doing so dumps the high-volume sanitizer/coverage
lanes onto the local Macs that host the required `macos` gate and breaks it
across PRs (the 2026-06-07 lesson). This matches `.shipyard/config.toml`
("Namespace macOS routing is disabled for cost control").

The generic build-overflow variable is separate:
`PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON=local-only`. Do not delete it to
disable overflow; unset restores the hosted `macos-15` fallback.

macOS runs on **local Macs + GitHub-hosted**, in this order:

1. **Event-class-v2 JIT VM pool on M1 + M3 + M5**
   (`PULP_LOCAL_MACOS_RUNS_ON_JSON`) — the primary required `macos` gate.
   `build.yml` replaces the legacy base selector with exactly one class:
   `pulp-build-pr-head` (derived lease priority 100) or
   `pulp-build-merge-group` (priority 110). All three checked-in profiles can
   serve both classes. A profile is not live-capacity proof: re-check enabled
   supervisors and exact repository-visible assignment, and never set one
   fixed profile-wide lease priority for both classes.
   M1 is a deliberate delayed fallback and waits 10 minutes before taking Pulp
   work; that is latency policy, not inability to serve the required gate.
2. **Local overflow is disabled**:
   `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON=local-only`.
3. **GitHub-hosted macOS** — sanitizers, coverage, release-cli, and the
   build-overflow fallback (each via its own `PULP_SANITIZER_*` /
   `PULP_COVERAGE_MACOS` var). UBSan uses `macos-26` so it runs against the
   current Apple Clang/libc++ toolchain; the other live macOS routes use
   `macos-15`. Clean per run, so the ODR-prone lanes stay OFF the warm
   self-hosted build dirs.
4. **Namespace macOS cloud** — break-glass ONLY, operator-dispatched, never
   automatic.

Operator-dispatched Linux runs use clean-per-job x86_64 Proxmox VMs on the Mac
Pro when the local selector is set; automatic PR runs stay GitHub-hosted until
runner-group access control is enforced. Windows remains GitHub-hosted
(advisory). SSH Ubuntu/Windows only when a human explicitly asks —
and they are **no longer declared** in
`.shipyard/config.toml`, so Shipyard does not probe them and
`--skip-target ubuntu --skip-target windows` is no longer needed. To opt one
machine into a local SSH lane, uncomment the target block in
`.shipyard.local/config.toml` (template: `.shipyard.local/config.toml.example`);
the gitignored overlay can declare a target outright, not just supply its host.

**Future (deliberate, not automatic):** using the local Macs (Studio/M5) for the
heavier lanes (release-cli, sanitizers) means wiring each lane its OWN dedicated
`runs-on` var pointing at the local labels — **not** the Namespace var — paired
with auto-cleaning the warm `build-<key>` dirs on churn (see the
`pulp-runner-ops` skill, since warm-dir ODR is why those lanes stay on
GitHub-hosted today). Until that lands, they stay on their reviewed hosted
labels (`macos-26` for UBSan and `macos-15` for the other live routes).

See `docs/guides/local-ci.md` for setup.

#### Build resource governance (tiers)

Two shared Macs melted in July 2026 — one CPU-bound (2026-07-06), one
memory-bound/OOM (2026-07-07) — from validation builds racing agent builds
with no shared budget. The fix is a per-host build-resource **governor**, now
live on m3/m5/m1, layered in tiers:

- **Tier 0 — always, zero config (every user).** The `pulp` CLI bounds build
  parallelism to `min(cores, RAM_budget / 1.5 GiB)` on every path it emits, so a
  build can never fan out unbounded on a shared machine (the "Builds are always
  bounded" contract note above is the authoritative statement — this is the same
  bound). `PULP_BUILD_MEM_BUDGET_MB` (fed from `tartci host-profile`) overrides
  the RAM axis.
- **Tier 1 — tartci per-host weighted lease governor.** On a host running a
  tartci lease store, builds and VMs acquire a core+memory lease *before*
  starting. Admission is `min(core-budget, memory-budget)`: a build that would
  exhaust RAM is refused even when CPU is free. Shipyard's `local` mac backend —
  which does NOT go through the `pulp` CLI — is routed through
  `tools/ci/governed-build.sh`, which acquires a lease, bounds `-j`, and releases
  on exit (falling back to the Tier-0 bound, never failing the build, when tartci
  is absent or the lease is denied). Builds carry a class, `PULP_BUILD_CLASS`:
  `interactive` (the default — `pulp build`, manual and release builds; normal
  QoS, never `taskpolicy -b`, may take a partial lease or wait briefly for one,
  and may borrow idle gate-reserved cores the gate preempts) or `background`
  (set on every `.shipyard/config.toml` stage; capped at the host's background
  share, role QoS, agent floor). Each host's knobs live in one file,
  `~/.config/tartci/governor.toml`: `tartci governor show|set|explain`.
- **Tier 2 — Orchard fleet VM placement (shadow phase).** Presence of a
  configured fleet endpoint (`TARTCI_ORCHARD_URL`); wired but placing nothing yet.

Every build path is bounded — the CLI (Tier 0), the shipyard-local wrapper, and
the VM runners (Tier 1 leases). `pulp status` prints a `Build governance: Tier N
(…)` line reporting which layer bounds the current host. A bare
`--parallel`/`-j` anywhere in the repo — and, on the surfaces it can classify as
shared (`CLAUDE.md`, `.shipyard/config.toml`, `.agents/skills/**`, `setup.sh`),
an explicit-but-whole-machine core-count expansion (`-j$(nproc)` and friends,
including one laundered through a variable the same file assigns) — is
rejected by `tools/scripts/build_parallelism_guard.py`. The guard does not scan
`.github/workflows/**` for whole-machine, because a workflow's `runs-on` is
dynamic and may itself resolve to a shared self-hosted runner — so bounding a
whole-machine build there is the workflow author's job (route the self-hosted leg
through the governor), not something the scan can enforce. Host-side tartci
details (lease store, memory axis, role profiles) live in
`docs/guides/local-ci.md`.
