# Test lanes — what runs where, and why

Pulp runs its test suite in a few distinct **lanes**. Knowing which lane a test
lands in — and how to route a new test — is the difference between a fast,
trustworthy required gate and one that flakes on unrelated work. This is the
single source of truth for that model.

## The lanes

| Lane | Trigger | Gates the PR? | Builds examples? | What it runs |
|------|---------|---------------|------------------|--------------|
| **Required core gate** (`macos`) | every PR + every merge group | **yes** (blocking) | Actions: no; Shipyard opt-in `mac` lane (`--target mac`): yes | merge group: all core tests **except** the `validation`, `slow`, `performance`, `bench`, and `quality-lab` labels; PR head: the build plus only the `pr-fast` tier (see below), plus a non-gating full run on a head that is armed for auto-merge on the current `main` so it can issue a receipt; an unchanged exact PR merge tree may reuse that artifact-bound result after protected-base verification; a merge group whose own entry is `docs-only` skips the native build when the live queue rule is ALLGREEN and `PULP_DOCS_ENTRY_DELTA` is `enforce` (local CI guide, "Docs-only entry delta under ALLGREEN") |
| **Source selftests** (`Enforce version & skill sync`, which needs the *Source-only selftests* step and the two *Exclusive source selftests* shards) | every PR + every merge group | **yes** (blocking) | no build at all | the Python registrations listed in `tools/ci/source_selftests.json` (label `source-selftest`), which the `macos` gate excludes on gate events; see [below](#the-source-selftest-lane) |
| **Example-validation** (`example-validation`) | PRs touching `examples/**`, state/format headers, core CMake, or shared dependency infrastructure | advisory pending promotion (see status below) | yes — Linux + macOS | Linux compiles every example artifact; hosted macOS runs auval + built-in CLAP dlopen checks; pluginval/clap-validator require an operator-dispatched advisory image |
| **RmlUi native adapter** (`rmlui-native`) | PRs touching `integrations/rmlui-native/**`, `integrations/pulp-native/**`, `integrations/CMakeLists.txt`, the root `CMakeLists.txt`, `setup.sh`, `tools/ci/governed-build.sh`, `tools/ci/rmlui_native_lane.sh`, `tools/deps/manifest.json`, the adapter and native-surface tests, or the editor-host contract, session and AppKit key headers (the workflow's `paths:` list is the source of truth) | advisory (not required) | no | hosted `macos-15` (whether it provides a Metal device is unverified): builds Vellum's `rmlui/` project at the commit `vellum-rmlui-sdk` pins in `tools/deps/manifest.json` (cached by the pin and build options), then builds and runs `pulp-test-rmlui-native-surface` without the `[performance]` cases; fails if the program is absent, a case fails or skips (`PULP_REQUIRE_METAL` makes a missing device a failure), and a negative control proves it. The Metal renderer suite is not in it yet |
| **API contracts** (`api-contracts`) | every PR + every merge group | advisory pending promotion (see below) | no | the Doxygen strict pass over the catalogued public headers, ~3 s of work |
| **iOS compile gate** (inside `macos`'s Build step) | PRs + merge groups that touch an iOS-only surface (`ios_surface` in `classify_changes.py`: `apple/**`, iOS sources or sources branching on an iOS target, non-test CMake, dependency pins, the gate's own wiring); nightly on main; every release tag | yes when it runs on a PR or merge group; the nightly opens a tracking issue; the release publish requires it | iOS AUv3 GPU smoke example | the two-SDK iOS compile (`test/cmake/test_ios_compile_gate.sh`). Shared code is compiled for macOS by the same job, so it no longer runs the per-PR iOS gate |
| **Nightly full build** | schedule (nightly) | no — **informational** | yes | everything, including all five excluded label groups, run with a parallel, per-test-bounded ctest; build failures and an unfinished ctest file an issue, and `nightly-freshness-check.yml` files one when no run has succeeded for 36 hours (see [local-ci.md](local-ci.md#the-nightly-full-build-has-a-time-budget-and-a-freshness-alarm)) |
| **Postsubmit** (`postsubmit.yml`) | `main`, every 20 merges or 6 hours (decided on each push and by a 6-hourly backstop), plus `workflow_dispatch` | no (it runs after merging and is never a required context) | yes | the full suite (`nightly-full-build.yml`, called as a reusable workflow) on one tip of `main`; one verdict per tested commit (see [below](#the-postsubmit-tier)) |
| **cross-platform-check** | nightly (07:17 UTC) on `main`, except that the arm64 Linux leg runs on Mondays only until it first passes, plus `workflow_dispatch`; x86-64 Linux, arm64 Linux, x86-64 Linux and arm64 Linux on GitHub-hosted runners, x86-64 Windows on the self-hosted Windows x64 lane (GitHub-hosted only with `PULP_ALLOW_HOSTED_WINDOWS=1`) | advisory (failures on `main` file a per-platform tracking issue; dispatches from other branches run in parallel, one concurrency group per ref) | no | core tests, excludes `validation` + `slow` **only** — so the timing group does run here, off the reference platform. **The only lane that runs the Windows ctest suite** |
| **Windows on a PR** (`windows` check) | every PR | advisory | no | **nothing on Windows.** On `pull_request` the `windows` check is an Ubuntu aggregate job that exits green with "Windows runs in nightly/explicit validation, not on the PR head": no Windows compile, zero tests. The `build.yml` `Windows (x64)` build + ctest leg is skipped on `pull_request` and `merge_group` (it runs on `workflow_dispatch` on the self-hosted Windows x64 lane, and hosted only when opted in: `allow_hosted_windows=true` or `PULP_ALLOW_HOSTED_WINDOWS=1`, which also adds it to a push to `main`), and the compile-only `Windows MSVC release-path gate`, `Windows MIDI Services SDK compile-gate` and `Windows BLE compile-gate` are skipped on `pull_request`, `merge_group` and push, running only on a `workflow_dispatch` that opts in to hosted Windows. The one PR-time Windows build is `Windows CLI compile (MSVC)` (`windows-cli-compile.yml`): compile-only, `pulp-cli` and `pulp-mcp` only, and only when `windows_cli_compile_scope.py` says the change can reach them. `windows-installer.yml` also runs, for a change to `install.ps1` or its test. A green `windows` on a PR is not evidence that Windows compiles or passes tests |

A fork pull request, including one whose fork was deleted, never takes a
self-hosted runner from a variable: every lane above that a pull request can
start, the coverage lane included (the sanitizer workflow no longer starts on a
pull request), routes it to the lane's
GitHub-hosted fallback. See [local-ci.md](local-ci.md) for the rule and its
lint.

The nightly sanitizer lane reports through the off-gate reporter. Its reporting
job needs `actions: read` (to quote the failing log) in addition to
`issues: write`; this changes no trigger or cadence.

RealtimeSanitizer is not part of the nightly: its job runs on
`workflow_dispatch` only, so nothing runs it on a schedule. It is Linux-only,
and a runner selector that names another OS is replaced by `ubuntu-24.04` with a
warning.

The retired MacPro Linux pool is also excluded from workflow routing. If the
legacy `PULP_LOCAL_LINUX_RUNS_ON_JSON` or `PULP_AUTO_LINUX_RUNS_ON_JSON`
setting still contains `pulp-host-macpro`, the workflow uses hosted Linux until
the setting is removed and a replacement pool is proven.

The required gate is **serialized on self-hosted macOS runners** and takes
about 40 min (median 39.8 min of wall-clock over 45 sampled `pull_request`
runs). Keeping it
lean is why the two label groups below are excluded from it.

The **ThreadSanitizer lane** keeps its SignalGraph selection exact and
bounded. It includes the compile-first lifecycle case, the mutation-lock and
prepare/swap publication cases, and the two re-prepare/process race hammers for
the executor and parallel paths. It does not select the full graph parity
matrix: ordinary lanes own parity coverage, while TSan owns these concurrent
publication and rendering cases. Keep the case names and this selection in
sync when adding another lifecycle race proof.

### Where the required gate's wall-clock goes

Measured per-step medians over the same sample, across the 40 runs that
allocated a native macOS build (the other 5 resolved to the no-native-build
alias and are excluded here, since they run no build or test step). The step
medians sum to 39.5 min, slightly under the 39.8 min job median — the
difference is per-run scheduling overhead, not a missing step:

| Step | Median | Share |
|------|--------|-------|
| `Build` | 21.3 min | 54 % |
| `Test (non-Windows)` | 14.8 min | 37 % |
| `Configure` | 1.3 min | 3 % |
| everything else (checkout, brew, ccache install, bootstrap, receipts) | ~2.1 min | 5 % |

Two properties of that profile are worth knowing before optimizing it. `Build`
already runs against a warm build dir at a 92-94 % ccache hit rate, so it is
dominated by linking rather than by recompilation. `Test` is **not** uniformly
parallel: under `-j8` the run reaches concurrency 5-8 for its first ~4 min and
then drops to a single test at a time for a median 10.0 min (n=6), because
`RUN_SERIAL` and `PROCESSORS 8` tests can only be scheduled alone and CTest
defers them until the parallel queue drains. `pulp-browser-capture-node-integration`
alone is ~6 min of that tail and is always the last test to finish; it is
`RUN_SERIAL` deliberately, because a real-Chrome CDP screenshot crosses its
bounded deadline when unrelated CTest work shares the machine. The serial set,
not the test count, is what sets the floor on the test phase.
For a merge group whose base, head, tree, policy, toolchain record, and tested
artifact identities exactly match a successful PR receipt, the protected-base
verifier derives a new merge-group-bound decision and the native repetition is
omitted. Any missing or changed binding retains the ordinary full gate.

### Which UI a lane builds

Every workflow that configures Pulp passes `PULP_UI_FROM_VELLUM_IN_TREE`
itself, so a change of the platform default cannot change what a lane tests.
Most lanes pass `OFF` and test Pulp's own UI. The required build gate asks
`release_build_matrix.py --runner-ui-mode` and passes `ON` where the platform's
release SDK takes its UI from Vellum. The Vellum suite and product-smoke lanes
pass `ON`; the Vellum SDK consumer lane builds both ways.
`tools/scripts/test_workflow_build_dirs.py` fails when a configure names no
mode.

## The label taxonomy (how routing works)

Routing is driven entirely by CTest `LABELS`, set in each test's
`set_tests_properties(... PROPERTIES LABELS "...")`:

- **`validation`** — a real-host format-validator (`pluginval-*`, `auval-*`,
  `clap-dlopen-*`). **Every user of this label lives under `examples/`** — it is,
  in practice, "an example plugin's runtime validation." Slow (a `pluginval` run
  is ~25-30 s) and flaky under concurrent load. **Excluded from the required
  gate**; reported by the advisory `example-validation` lane and also run
  nightly. They do not block merges until that context is promoted.
- **`slow`** — a genuinely long test (e.g. `cmake-ios-auv3-configure`, a
  ~25-30 min iOS try-compile). **Excluded from the ordinary required corpus**;
  run nightly. A slow test that must gate affected changes needs an explicit
  affected-surface step in the required job.
- **`performance` / `bench` / `quality-lab`** — a relative-timing, CPU-budget,
  or benchmark measurement (e.g. the sampler heritage suite's "Representative
  chain stays within the shipping CPU budget", which asserts a ratio against an
  in-run baseline). **Excluded from the required gate** since 2026-07-21. These
  are robust to *steady* load but not to the load **variance** produced when the
  Studio runs its two concurrent build VMs: a sibling VM's bursty compile
  inflates the ratio past threshold and the verdict tracks runner load rather
  than the code. They still run on push, on the nightly, and on
  `cross-platform-check`. A timing test that must gate belongs in a dedicated
  cap=1 perf lane, not on the merge path.
  Idle-wakeup measurements (`test/support/idle_wakeups.hpp`, tag
  `[idle-wakeups]`) start here too: a test that fails when a component wakes
  the CPU more than N times a second while idle. Each one must first prove its
  instrument can see a 100 Hz poller, subtract the process floor, and SKIP
  (never pass) where the platform has no counter. Register the suite twice:
  the functional cases unlabelled with `TEST_SPEC "~[idle-wakeups]"`, the
  measurement behind `TEST_SPEC "[idle-wakeups]"`, `TEST_PREFIX
  "performance::"` and `LABELS performance`. They ride this label rather
  than a label of their own because the existing exclusion lists already keep
  it off the required gate. They are counter-based, not timing-based, so they
  may well be stable under load, but there is no flake history for them yet.
  Promotion to the required gate waits for that evidence.
- **Tests the pull request reaches** — after the `pr-fast` tier, the PR-head
  `macos` job runs the ctests `pulp affected` selects for the pull request's
  base→head diff (`tools/ci/pr_head_affected_tests.py`), and a failure fails the
  required check. A week of merge-group failures showed most were a PR's own
  test, one its diff plainly reaches. It never widens to the full suite: a docs,
  skills or workflow-only diff, or a diff the projection cannot focus, selects
  nothing extra. `tools/cmake/**` adds the `cmake-*` fixtures, and the wide
  non-native tier's manifest, classifier or any `test/` CMake registration adds
  `wide-non-native-selftest`. Extra time is capped at ten minutes (batches stop
  starting; the rest are listed as skipped), and the merge group still runs
  everything. Once the head is approved, `deferred-tests-admission.yml` re-runs
  its `macos` job to run the skipped tests on the head before admission
  (`PULP_DEFERRED_ADMISSION=enforce`; shadow when unset).
  everything.
- **The clean-merge lane** — a pull-request head that is exactly a clean
  merge of `main` into a head whose full macOS lane passed runs only configure,
  `pr-fast` (minus `needs-build`) and `pr-guard`: no build, no tests the pull
  request reaches. Its tier notice says `clean-merge`. The merge group still
  builds and runs the full suite on the commit that lands. It ships in shadow
  (`PULP_CLEAN_MERGE_LANE_MODE`); the trigger, the fail-closed rule and the
  enforcement window are in the local CI guide, "A clean merge of main takes
  the contract lane", and decisions contract row 31.
- **`pr-fast`** — additive, never exclusive: a static repository contract
  (lint, drift, registry-completeness, generated-manifest check) that also runs
  on the pull request head, where the rest of the suite does not. Members are
  listed in `test/cmake/pr_fast_tests.cmake`, which reports a listed name
  that this configuration did not register, and `pr-fast-tier-contract` fails if the label
  selects fewer than 50 tests or loses a pinned member. `build.yml` selects it
  with `ctest -L '^pr-fast$' --no-tests=error`, about 15 s for ~115 tests. A
  member must be deterministic, finish in seconds on a loaded gate VM, and
  assert no wall-clock or load-dependent bound: a forgotten regeneration then
  fails on the PR that caused it rather than ejecting a merge-queue batch, and
  the timing flakes that moved the full suite off the PR head stay off it.
  Tests carrying `pr-fast` still run in the full suite everywhere else. The
  one exception is a head that is ready to land (armed for auto-merge on the
  current `main`): it also runs the full suite, non-gating, to issue the
  receipt a merge group of that one pull request can reuse (see the local CI
  guide, "Exact PR receipts on an unchanged merge-group candidate").
- **`pr-fast-configure`** — a subset of `pr-fast`: the generated-manifest
  drift checks that fail most pull-request heads (`script-test-inputs-drift`,
  the consumption-census drift checks, `agent-capability-manifest-check`).
  They read only the checkout and the configure, so the PR-head macOS leg runs
  them between `Configure` and `Build` and a stale manifest fails before the
  build, about nine minutes sooner at the median; the post-build `pr-fast` run
  leaves them out when that step passed. A member must read nothing a build
  produces and must never also carry `needs-build`; `pr-fast-tier-contract`
  enforces both. It changes nothing on `merge_group` or push.
- **`source-selftest`** — applied from `tools/ci/source_selftests.json`, never by
  hand: a Python registration that reads only the checkout. **Excluded from the
  required `macos` gate on gate events** and run instead by the build-free
  required `Enforce version & skill sync` context. `push` and every other lane
  still run it. See [the source-selftest lane](#the-source-selftest-lane).
- **`commit-bound`** — the test runs an executable whose bytes carry a
  per-configure build identity (a control-shipping or inspector marker source
  with a fresh build nonce, or `_pulp_attach_a3_control_build_identity`'s
  commit and configure time), so the executable changes on every configure of
  an identical tree. It routes nothing today; it is the declaration a
  test-reuse policy reads, and a `commit-bound` test is **never skippable by
  any reuse policy**: it is rebuilt and rerun every time rather than learned
  from history. The helpers declare it (`_pulp_declare_commit_bound`):
  `catch_discover_tests` labels every test discovered from a declared target,
  and the CI reuse record marks every test whose executable is declared or
  depends on a declared target, which covers tests that run a shipping
  artifact. A plain `add_test` cannot be labelled from a helper, so
  `commit-bound-labels-selftest` fails such a registration of a literally
  named bound executable that lacks the label.
- **`gate-inventory`** — a check that compares a manifest generated from the
  gate configure (`test/ctest_script_inputs/`, the changed-surface
  families, the consumption census, `tools/ci/source_selftests.json`) against
  the configured build's own ctest inventory. It runs on the required gate as
  normal. The sanitizer lanes exclude it, because a sanitizer configure
  registers a different set of tests by design and the check would report drift
  that is not drift. `sanitizer-gate-inventory-contract` fails if a test
  registered as `--build-dir ${CMAKE_BINARY_DIR}` with a bare `--check` lacks the
  label, or if a sanitizer ctest run stops excluding it.
- **`sdk` / `installed-sdk`** — a consumer that stages a full install prefix
  of the producer build. They run on the required gate and in the UBSan lane;
  the ASan lane excludes them because the instrumented prefixes exhaust a hosted
  runner's disk. `graph-paced-timing-matrix-selftest` counts wall-clock deadline
  misses, so both instrumented lanes exclude it by name; the normal lanes run it.
  They also exclude five Python-only selftests by name, among them the three
  `clean-lane-builds-*-selftest` entries: a sanitizer sees none of what they run.
- **no special label** — a normal unit/integration test. Runs on the **required
  gate**. This is where the vast majority of tests belong.

The required gate excludes these groups with one CTest filter,
`--label-exclude "validation|slow|performance|bench|quality-lab|source-selftest"`
— the filter `build.yml`'s ctest uses on `pull_request`, `workflow_dispatch`, and
`merge_group` (`tools/ci/ctest_gate_args.py`; `protected_merge_receipt.py` pins
the same string). The other lanes filter differently and deliberately: a macOS
`push` to `main` excludes `validation|slow|performance|bench|quality-lab` and so
still runs `source-selftest`, a Linux or Windows push excludes only
`validation`, and `cross-platform-check.yml` excludes `validation|slow` (plus `source-selftest` on its Windows job, whose copy of those checkout-only scripts is redundant with the required Linux run). Read the lane you mean; the filters are not uniform. It is set in
[`.shipyard/config.toml`](../../.shipyard/config.toml) (`[validation.default]`,
`test =`).

### Long-running tests need the `slow` label

The required gate runs ctest with `--timeout 120`, and a per-test `TIMEOUT`
property overrides that default. A registration that raises `TIMEOUT` above 120
therefore declares a test that can run for minutes on the merge-blocking lane,
where a 125 s case surfaces only as a late timeout. `ctest_label_exclusion_guard.py`
(the `ctest-label-exclusion-guard` ctest, `gates.sh` and pre-push) fails when a
`pulp_add_test_suite`, `catch_discover_tests` or `set_tests_properties`
registration raises `TIMEOUT` above 120 without a label the gate excludes
(`slow` in practice). Resolve it by shrinking the fixture or adding
`LABELS slow`. The check fails closed on values it cannot read: a `TIMEOUT` or
`LABELS` value built from a variable is resolved through `set()` and
`pulp_scaled_test_timeout()` calls in the same manifest, and one that still does
not resolve (assigned in another file, or differently in two branches) counts
as a long budget with no excluded label. Labels set in a separate
`set_tests_properties` call on the same test name are combined with its
`TIMEOUT`; `set_property(TEST ...)` is not read. Registrations that predate the
rule are frozen under `timeout_allow` in
`tools/scripts/ctest_label_exclusion_guard.json`; a stale entry fails the
guard, so delete a line when its registration is fixed.

With `--runtime-base REF` (gates and pre-push pass it) the guard also reads the
local build's `Testing/Temporary/LastTest.log` and fails when a registration
added or edited against `REF` ran over 30 s without such a label. With no timing
data it prints a loud `SKIPPED ... NOT CHECKED` line and exits 3 once the static
checks pass. `gates.sh` lists that under NOT CHECKED (a pass with an uncovered
item, not a full pass) and pre-push prints it without blocking, so the runtime
rule is enforced only where local timing data exists.

### Installed-SDK consumers on the macOS gate

An installed-SDK consumer test runs `cmake --install` into a scratch prefix,
then configures and builds an outside project against it. One install plus one
small consumer target is cheap enough for the required macOS gate, so these
carry no `slow` label on Apple:

| Test | Quiet Apple Silicon host (Release, n=3) | Required macOS gate |
|------|------------------|---------------------|
| `cmake-view-audio-sdk-consumer` | 6.0-6.6 s | 10-13 s |
| `ui-script-plugin-editor-installed-sdk` | 10.2-11.3 s | not yet sampled; ~20 s expected |
| `cmake-control-sdk-consumer` | 28.8-29.1 s | 56-63 s |

The install itself is a few seconds (a 600 MB prefix copied from the build
tree); the consumer compile dominates. Off Apple these keep `slow` until a
consumer build there is measured. A consumer that builds several independent
projects (`cmake-clean-consumer-fixture`) or every exported capability
(`agent-capability-installed-sdk`) stays `slow`, the latter restored per change
as described below. Measure a new consumer against this table before choosing.

### The Vellum SDK consumer lane

`vellum-sdk-consumer.yml` builds the editor-host slice (`test/editor_host_slice/`)
against the SDK archive from Vellum main's newest green "Locked macOS GPU proof"
run and runs `tools/scripts/editor_host_acceptance.py` against it. It exists
because a Vellum change can break a Pulp consumer with nothing in Pulp changing:
when Vellum renamed its mirrored headers from `pulp/` to `vellum/`, the slice
stopped compiling and no Pulp check noticed.

- **Triggers.** Nightly, which is the run that catches a Vellum change; pull
  requests that touch the slice, the acceptance runner or the lane; and manual
  dispatch, optionally pinned to one Vellum run id. Pull requests that touch any
  `core/**/CMakeLists.txt`, `inspect/CMakeLists.txt`, or the
  `PULP_UI_FROM_VELLUM_IN_TREE` module and its test also trigger it, as do
  pull requests that touch test registration (`test/CMakeLists.txt`,
  `test/cmake/*_tests.cmake`, `test/web-compat/CMakeLists.txt`, `test/fixtures/**`, `PulpTestSuite.cmake`, `PulpCatch.cmake` and
  `PulpTestData.cmake`), because the same test compares the mode's full
  `ctest -N` set with the default build's and refuses any test that is neither
  registered nor listed as retired. It runs as
  `cmake-vellum-ui-in-tree-real` (label `pulp-vellum`) and also pins the in-tree
  consumers that still name a UI target the mode leaves out, and a change that
  ports or adds one must be judged by it before it lands. So do pull requests
  that touch `test/cmake/test_create_templates_default.cmake` or its CLAP host
  probe, because with a Vellum SDK `cmake-create-templates-default` opens the
  `--ui vellum` effect and instrument editors and joins this lane. So do
  pull requests that touch the effect or instrument `view.hpp.template`: the
  editor test expands both and checks that the generated output meter
  repaints only when it moves. Pull
  requests that touch the standalone contract window
  (`core/format/src/standalone_contract_editor*` and its detail header) or its
  test (`test/test_standalone_contract_editor.mm` and the recording editor it
  uses) trigger it too: `pulp-test-standalone-vellum-editor` builds that test
  with a Vellum editor and checks which keys its main and settings windows
  receive. Pull requests that touch Pulp's trace categories or tracing module
  (`core/runtime/include/pulp/runtime/trace.hpp`, `core/runtime/src/trace.cpp`,
  `tools/cmake/PulpTracing.cmake`) or the two tracing checks trigger it as
  well: `pulp-vellum-trace-categories` requires Pulp's categories to equal the
  SDK's in name and order, because a tracing build against a tracing Vellum SDK
  compiles Pulp's trace macros against the Vellum foundation's registry. A
  nightly run stops after the
  resolve step when a green run already checked the same Pulp commit against
  Vellum main's head, so it costs a few API calls when neither has moved. A
  pull request's green run records its merge commit and never stands in for
  `main`. Pull requests that touch `core/editor_bridge/**` or an
  installed-SDK consumer script (`test/cmake/test_*_sdk_consumer.cmake`,
  `test_spectral_replay_consumer.cmake`) trigger the lane too, because the
  Vellum-mode installed SDK job checks that header and runs those scripts. So
  does `pulp.lock`, whose commit pins the gpu-runtime source Pulp builds beside
  the SDK the lane resolves.
- **Negative control.** The compile must fail when a mirrored Vellum header is
  renamed. Clang and GCC word the missing header differently and both are
  accepted.
- **Time limit.** The editor-host job may run for 120 minutes. A green run takes
  75 to 80, most of it in the parameter bridge step, whose slowest test
  (`cmake-vellum-ui-in-tree-real`) configures the whole tree several times and
  builds parts of it. A job that reaches the limit is reported as cancelled, not
  failed, and the steps after that point have no result: read which step was
  running before calling the run green or red.
- **Inputs.** `tools/ci/vellum_sdk_consumer.py resolve` downloads the
  `vellum-gpu-macos-arm64-evidence` artifact with `github.token` (Vellum is
  public, but artifact downloads still need a token), checks the archive against
  the artifact's `SHA256SUMS`, and records the run id, head sha, artifact id and
  archive sha256 in the step summary and a `vellum-sdk-consumer-receipt`
  artifact, which also names the Pulp commit. Any lookup or digest failure
  fails the step; nothing falls back.
  Its negative control renames the mirrored header and requires the consumer
  compile to report that exact header as missing. It accepts both Clang's
  `file not found` wording and GCC's `No such file or directory` wording, while
  rejecting a diagnostic for a different header.
  Extraction refuses a member or hard link that leaves the destination (a hard
  link is resolved from the archive root), and tarfile's `data` filter repeats
  the checks. The lane refuses to extract when
  that filter is unavailable or the interpreter predates its CVE-2025-4517
  fixes, refuses any symlink member (the SDK ships none), and walks the
  extracted tree afterwards: a symlink resolving outside it, a special file, a
  hard link with a name outside it, or a directory it cannot list removes the
  tree and fails. Runs are
  recognised by the proof's workflow path and id, never its display name, and
  each reuse hop must name and land on the same git tree. A manual `vellum_run_id` pin is accepted
  only for a successful push run on Vellum `main` that contains the required
  minimum commit; when that run reused an earlier proof, its reuse chain is
  followed with the same checks. A reuse hop (a proof run that names the run whose evidence
  it reused) may also land on the `merge_group` run Vellum's main merge queue
  ran for the same tree, but never on a pull-request or other-branch run.
- **Runs without an SDK are passed over.** A green push run whose change the
  classifier skipped (an observatory-only commit, for example) builds and
  uploads nothing. A reused proof names its source run in a "Tree <sha> was
  proven by <run URL>" notice on the GPU job, which `resolve` reads from the
  check-run annotations (the job log only when a job has none) and follows,
  hop by hop, to the source artifact. A chain that loops, runs too deep, or ends
  at an expired artifact is skipped, and `resolve` then walks the rest of the
  full page of Vellum main's newest successful runs. If nothing in the page
  yields an unexpired evidence artifact, the step fails and names the first
  reuse failure.
- **Pinned minimum.** `resolve --min-vellum-sha` refuses a run whose head does
  not contain the given Vellum commit (checked through Vellum's compare endpoint
  before any download). The workflow sets it to the commit that introduced the
  `ParamModel` surface that `integrations/pulp-vellum` builds on.
- **Yoga layout on Vellum.** `runner.py --verify --engine vellum` maps the Yoga
  layout fixtures onto a Vellum bundle, runs the SDK's `vellum-app-host
  --dump-tree` and compares node rectangles with the Yoga goldens. Fixtures that
  use a property Vellum's authoring layout has no equivalent for are skipped by
  name; the runner exits 3 when it measured nothing.
- **GPU adapter probe.** The bridge configure registers the SDK's own
  `bin/vellum-gpu-adapter-probe`, the probe `vellum diagnose-gpu` runs for
  `pulp doctor gpu`. It renders a fixed scene on the SDK's GPU runtime and
  judges the adapter identity and three sampled pixels. Its `pulp-vellum` ctest
  entries require a pass, and require that the same run with the adapter name
  dropped fails with reason `empty-adapter`; the probe's exit status and its one
  JSON result are both checked exactly. In that configure (tests on), a Vellum
  0.2.5 or later SDK without the probe fails it, which
  `pulp-vellum-adapter-probe-configure` proves by configuring the project
  against the SDK with only the probe left out.
- **MCP UI tools.** After the bridge, the lane builds `pulp-test-mcp-server` in
  the same configure and runs its `[ui]` cases with
  `PULP_TEST_VELLUM_APP_HOST` set to the SDK's `bin/vellum-app-host`. The live
  case drives the real host (view tree, a press, a frame), and a skipped live
  case fails the step so the lane cannot pass without running it.
- **Vellum-mode installed SDK.** A separate job, `installed-in-tree`, configures
  the tree with `PULP_UI_FROM_VELLUM_IN_TREE` against the same SDK (tests and
  examples off), builds all of it, and runs
  `test/cmake/test_vellum_installed_sdk_smoke.cmake` on the result. In that mode
  the smoke requires a Vellum-mode SDK (`PULP_SDK_UI_FROM_VELLUM` ON) that
  carries the Vellum it was built against under `share/pulp/vellum-sdk`, ships
  `libpulp-editor-bridge.a` and no archive of a Pulp UI target or of a target
  the mode does not build, installs none of `PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS`,
  lists every remaining header whose Pulp includes do not resolve in
  `PULP_VELLUM_IN_TREE_SDK_ORPHAN_HEADERS`, and records the carried Vellum's
  provenance. A consumer and a CLAP
  plug-in that names no editor build from the Pulp prefix alone, and without
  Vellum a `NO_EDITOR` plug-in still configures while the default one is refused
  with the Vellum version it needs. The same job then runs every
  `cmake-*-sdk-consumer` test against the mode tree through
  `test/cmake/test_vellum_installed_sdk_consumers.cmake`: those tests register
  only with tests on, and a tests-on configure of the mode retires them, so the driver reads
  their commands from a default-mode tests-on configure and swaps in the mode
  tree. The consumers that cannot run in the mode yet are listed in the driver,
  each with its reason. It is its own job so the full build does not share the
  consumer job's time.
- **Parameter bridge.** The same SDK also builds `integrations/pulp-vellum` in a
  separate configure (`PULP_ENABLE_PULP_VELLUM=ON`) and runs its `pulp-vellum`
  ctest label, so a Vellum change that breaks the bridge shows up here. Pull
  requests that touch the package, its test, or the two CMake files that own its
  option and test registration (`integrations/CMakeLists.txt` and the root
  `CMakeLists.txt`) run the lane.
- **Every labelled test is built.** The bridge configure does not list targets
  by hand. `tools/ci/vellum_sdk_consumer.py labelled-targets` reads the CMake
  file API (requested with `--prepare` before the configure) and names every
  executable defined under `integrations/pulp-vellum*/`, every program a
  `pulp-vellum*` ctest entry runs, and every executable such an entry names in
  its arguments (a `cmake -P` scenario that is handed
  `-DPULP_CONTROL_DAEMON_TEST=$<TARGET_FILE:...>`, for example); the lane
  builds exactly that set. A Catch2
  executable that is never built registers no ctest entry at all, so the target
  graph, not `ctest -N`, is the source of truth. After the build, `--verify`
  fails when a selected target or a labelled test's program is absent, and the
  `ctest` run uses `--no-tests=error`. A new test under those directories needs
  no workflow edit.
- **Editor package and audio display.** The same configure also turns on
  `PULP_ENABLE_PULP_VELLUM_AUDIO` and builds `pulp-test-pulp-vellum-editor` and
  `pulp-test-pulp-vellum-audio`, whose ctest labels (`pulp-vellum-editor`,
  `pulp-vellum-audio`) the `-L pulp-vellum` filter also matches. The editor
  tests need Vellum's view layer (`Vellum::MirrorView_core`), which is in Vellum
  main's SDK but not in the v0.2.0 release, so this lane, which builds against
  main, is where they run until `pulp.lock` pins a release that ships it.
- **Reload shell under the Vellum editor.** `pulp-test-vellum-reload-shell`
  (label `pulp-vellum-editor`) builds the view-free DAW reload shell
  (`reloadable_shell_core.hpp`) into a target that cannot see Pulp's view
  headers and hot-swaps real logic libraries under the Vellum scripted editor
  root, so a view include in the shell or a lost reload edge fails here. PRs
  touching that header run the lane.
- **View components.** `PULP_ENABLE_PULP_VELLUM_COMPONENTS` is on in the same
  configure, and `pulp-test-pulp-vellum-components` (ctest label
  `pulp-vellum-components`, also matched by `-L pulp-vellum`) builds the
  retained Pulp view components against Vellum main's view layer and renders
  them offscreen. PRs touching `integrations/pulp-vellum-components/**` run the
  lane.
- **Scene3d renderer.** The same configure turns on `PULP_ENABLE_SCENE3D` and
  `PULP_ENABLE_PULP_VELLUM_RENDERER3D`. `pulp-test-pulp-vellum-renderer3d`
  (ctest label `pulp-vellum-renderer3d`, also matched by `-L pulp-vellum`)
  renders through gpu-runtime's device and, while `core/render` still has the
  legacy renderer, renders each frame with both and requires identical pixels.
  On Metal it also checks the frame fingerprints that `renderer3d-goldens.json`
  records, and `pulp-vellum-renderer3d-probe-{hardcoded,boxtextured}` and their
  `-manifest` twins run the package's probe against those goldens. PRs touching
  `integrations/pulp-vellum-renderer3d/**` run the lane.
- **Graph editor.** `PULP_ENABLE_PULP_VELLUM_GRAPH` is on in the same
  configure. `pulp-test-pulp-vellum-graph` (ctest label `pulp-vellum-graph`,
  also matched by `-L pulp-vellum`) drives the SignalGraph node editor through
  Vellum's pointer routing and renders it offscreen, and
  `pulp-vellum-graph-link-edges` checks that the package links `pulp::host` and
  Vellum's view layer and names no Pulp view target; its negative control runs
  the same check over a closure with `pulp::view-core` added and must fail.
  PRs touching `integrations/pulp-vellum-graph/**` run the lane.
- **Draco and glTF scene loading.** The same configure turns on
  `PULP_ENABLE_SCENE3D` and `PULP_ENABLE_PULP_VELLUM_SCENE`, and
  `pulp-test-pulp-vellum-scene` (ctest label `pulp-vellum-scene`, also matched
  by `-L pulp-vellum`) loads the BoxTextured and DracoTriangle fixtures through
  `pulp::scene` with Vellum's installed Draco decoder behind the loader hook.
  An SDK whose decoder was built without Draco is reported by name and the
  fixture is then refused with `gltf.draco_unavailable`; it is never loaded as
  an empty mesh. PRs touching `integrations/pulp-vellum-scene/**` run the lane.
- **Vellum-backed UI target names.** The `pulp-vellum` filter also runs
  `cmake-vellum-ui-compat-real` and `cmake-vellum-ui-compat-wrong-version`. In a
  configure that found Vellum they get that label and `REQUIRE_VELLUM`, so they
  fail rather than skip when the SDK cannot be used. They build the installed
  consumer under `tools/validation/sdk-smoke/vellum-ui-compat/` against a
  fabricated Pulp prefix that stages this run's Vellum SDK. Pull requests that
  touch `tools/cmake/PulpConfig.cmake.in`, the scenario driver
  `test/cmake/test_vellum_ui_compat_package.cmake` or that consumer run the lane.
- **Installed SDK smoke.** One step configures a release-profile SDK with the
  Vellum bridge and audio package, builds every target (`cmake --install`
  refuses an unbuilt one), installs to an empty prefix and runs
  `test/cmake/test_vellum_installed_sdk_smoke.cmake`. That driver configures
  `tools/validation/sdk-smoke/vellum-installed/` from scratch against the
  prefix, links `Pulp::vellum` and `Pulp::vellum-audio`, builds and runs it.
  The same consumer refused with Vellum unfindable is the control. The
  installed SDK still exports Pulp's own view targets, so this does not cover
  the Vellum-backed UI names; the scenario driver above does.
- **Negative control.** Every full run recompiles one Vellum-side translation
  unit (`knob_panel.cpp`) with `-fsyntax-only`, once against the SDK as
  published, which must succeed, and once against a copy of its mirror headers
  with `vellum/canvas/canvas.hpp` renamed, which must fail naming that header. A
  failure for any other reason is INCONCLUSIVE and fails the job. It costs one
  compile, not a second build.
- **Runner.** Advisory and not a required check. Its macOS job takes its runner
  from `resolve_advisory_macos_runner.py`, so it never claims a runner the
  required `macos` gate needs, and the acceptance runner builds through
  `tools/ci/governed-build.sh`.

### The Vellum suite lane

When `PULP_UI_FROM_VELLUM_IN_TREE` is on, Pulp's own suites for its view, canvas and 2D-renderer code are retired. The code they tested ships from the Vellum the SDK bundles. The Vellum suite lane (`.github/workflows/vellum-suite-lane.yml`) runs those suites against what ships. It installs a mode SDK at `pulp.lock`'s pinned Vellum, then rebuilds the suites that `test/vellum-suite-lane/manifest.json` marks `lane` against that SDK, respelt to Vellum's names.

- **Generated, not checked in.** In the mode, `pulp_add_test_suite()` records each retired suite's registration: sources, libraries, include directories, compile definitions and test spec. It writes them to `pulp-vellum-in-tree-retired-suites.json` in the build directory. `tools/scripts/vellum_suite_lane.py generate` builds the lane project from that file.
  - Sources, and the test-local headers they include, are copied with `pulp/{view,canvas,render,state,design}` respelt to `vellum/...`.
  - Each original's directory stays on the include path, so quoted relative includes still resolve.
- **Not every suite can go in the lane.** The generator refuses a lane suite that includes the render unit's surfaces, which the installed mirror refuses outside a Vellum build. It also refuses one that calls Skia directly, since the SDK keeps Skia inside Vellum's provider. Those suites are `vellum-side-render` or `vellum-side-skia` and are tracked in Vellum.
- **Accounting.** `vellum_suite_lane.py account` (ctest `vellum-suite-lane-selftest`) checks that every suite the mode retires as Pulp-UI code has exactly one disposition. The dispositions are `lane`, `lane-queued`, `vellum-side-*`, `split-pending`, `covered-elsewhere`, `not-shipping`, `mis-retired` and `triage-pending`. `--gate` also fails while any suite is still waiting, which makes the flip gate mechanical.
- **Adding suites.** Move a `lane-queued` suite to `lane` once it builds and passes. To try every queued suite at once, run `generate` with a manifest that marks them `lane`, and configure with `-DVELLUM_SUITE_LANE_TRIAL=ON`, which skips a suite whose libraries the SDK does not export instead of failing.
- **Runner.** Advisory, on the same isolated advisory macOS runner as the consumer lane.

### Affected slow proofs

`agent-capability-installed-sdk` installs Pulp and builds an independent
consumer for every exported capability and typed binding. It measures a median
129 s (n=17, range 104-174 s) on the required macOS job; charging that to every
unrelated PR made a meaningful share of the required test phase one irrelevant
proof. It carries `slow-affected;agent-capability-installed-sdk`: every lane's
unanchored `slow` exclusion also matches that label, and `build.yml` restores it
only when
the exact diff touches the capability skill, installed manifest/schemas,
capability history, registry/generator, compile projection, CMake target/export
definitions, or their tests. The restored run executes on the required macOS
job and the parallel Linux matrix leg so platform-specific exports retain their
pre-merge proof; even an otherwise skip-safe selected documentation change
allocates those jobs. Relevant changes therefore still fail before merge, while unrelated PRs
and merge groups do not pay its cost. An unknown diff fails closed and runs it.

When restored, it runs inside the main suite rather than as a step after it:
`ctest_gate_args.py --affected-slow true` anchors the gate's `slow` exclusion to
`^slow$`, which admits `slow-affected`. It is a long test in
`tools/scripts/ctest_scheduling_policy.py` (COST 200, PROCESSORS 2, since it
builds its consumer at -j2), so ctest starts it first beside the parallel phase.
As a separate step it ran alone for 2.1-2.7 min after the suite in 23 of 52
merge groups, on a VM it used two cores of. Only a fast-tier pull-request head,
which runs no full suite, still runs it as its own step.

Read that selector honestly before treating it as narrow: the pattern list in
`tools/scripts/classify_changes.py` includes a bare `*.cmake` / `**/*.cmake`,
so **any** CMake file anywhere selects the proof — including a
`test/cmake/*_tests.cmake` manifest edited only to register an unrelated test.
Because "tests ship with fixes" makes such an edit routine, the proof is
selected by roughly half of the open PR population at any time (20 of 41 in one
census), and `*.cmake` is what selects it in the large majority of those.
Narrowing that glob would be a fail-closed weakening of a deliberately
conservative classifier, so it wants an explicit owner decision about which
`test/cmake` manifests genuinely reach the installed export surface — several
of them (SDK-consumer and smoke manifests) do.
The explicit restoration is limited to reduced PR, merge-group, and Shipyard
dispatch corpora; unfiltered main/nightly runs already include the proof and do
not run it a second time.

## The postsubmit tier

`postsubmit.yml` measures `main` after a change lands. It never blocks merging:
it posts nothing on a pull request head or merge group, and none of its jobs
carries a required context's name.

- **Cadence: every 20 merges or 6 hours.** Every push to `main` starts a run,
  and a cheap `select` job (`tools/ci/postsubmit.py select`) decides whether it
  tests its commit: yes when the commit is not the last tested one and either 6
  hours have passed since the last tested run started or at least 20 merges
  (merge commits, those with two parents, on the first-parent chain) have landed since its commit. The thresholds live in
  `tools/ci/postsubmit_tier.json`. The workflow's concurrency group keeps one
  run executing and replaces any older pending run with the newest, so
  `select` always sees the previous run finished and decides for the newest
  tip.
- **History** (`tools/ci/postsubmit.py last-run`) comes only from runs of
  `postsubmit.yml` itself on this repository's `main` (not a fork's branch of
  that name), started by a push, the schedule or a dispatch. It reads two
  separate facts. The cadence baseline is the newest run that concluded
  `success` and uploaded its own `postsubmit-verdict` artifact: the last
  green test. The latest attempt is the newest completed run at this commit
  that tested it: green, or red when it did not conclude `success`. A run
  that decided not to test is passed over. `select` skips a commit whose
  latest attempt is green and tests one whose latest attempt is red or
  cancelled, even when an older run of it was green. Other commits follow
  the cadence from the baseline. A same-named artifact from another workflow
  or run is never read. These all mean `select` tests the commit: no
  baseline among the newest 25 runs, two verdict artifacts on one run, or a
  failed lookup.
- **Backstop and dispatch.** The 6 hours make a tip eligible; a push or a
  cron tick still has to start the run. A 6-hourly cron catches an idle `main`
  whose last tip was covered by a push that decided not to run (this
  repository's crons fire about every four hours whatever they say), so an
  idle changed tip is tested at the first tick after it becomes eligible,
  which can be a few hours past the 6. A manual dispatch always tests the tip
  and reads no history, so a failed history lookup cannot stop it.
- **Lanes.** `tools/ci/postsubmit_tier.json` lists them and says which gate
  the verdict; at least one must. Each is a reusable workflow called with
  `uses:`, so the tier never carries a copy. A called workflow inherits the
  caller's event, and its concurrency group must include `github.workflow`
  (the caller's name in a called workflow) so a postsubmit run never cancels
  the lane's own scheduled run on `main`. The full suite is called with
  `report_issue: false` and leaves the nightly's tracking issue alone.
  Sanitizers, Linux and Windows join as lanes once they are green on `main`.
- **Verdict.** The `Postsubmit verdict` job writes `postsubmit-verdict.json`
  (uploaded as the `postsubmit-verdict` artifact): the tested SHA, the run, and
  each lane's result. It is green only when every gating lane is `success`. A
  lane that was skipped or cancelled did not run, so it is not green. The full
  suite is judged by the result its own report job computed, because a called
  workflow whose every job was skipped still reports success.
- **What green means.** On hosted runners the nightly treats ctest failures as
  informational, so a green full-suite lane means the build passed and ctest
  finished, not that every test passed. Nothing may treat it as a stable
  candidate until green is defined from the per-test results.
- **Verdict is advisory.** Nothing reads the verdict artifact to promote or
  release a commit yet.
- **Budget.** The run must end before the stale-run reaper's 240-minute cutoff
  or it is cancelled whole. The `select` job, a queue allowance, the longest
  `needs` chain of each lane and the verdict job stay under it. Every job the
  run can start counts at its timeout, whatever its condition, and each
  matrix counts at full size. The full suite's chain, tracker included, ends
  exactly at the cutoff, and the reaper cancels only runs older than it. A
  new called job needs the budget raised or the run split.

`tools/scripts/test_postsubmit_workflow.py` holds the structure and the
`select`, `last-run` and verdict rules. It checks only contracts it can check
exactly. The guard, lane and verdict conditions, the lane inputs and the
verdict step are compared whole. Each concurrency group is rendered for the
postsubmit run, each lane called from it and each lane run on its own, and
the rendered names must differ. Every job declares its permissions, and only
the tracker job of the nightly, along with the caller's call of it, holds
`issues: write`.

## The fuzz lanes

Two lanes, defined in `.github/workflows/timeline-fuzz.yml`, cover the parsers
that read bytes a host, a downloaded pack or a dropped file hands the SDK:

- **Deterministic replay** (ctest label `fuzz`, plain Catch2, every platform):
  `pulp-test-timeline-document-fuzz` and `pulp-test-control-protocol-fuzz`
  replay a seeded mutation corpus through oracles shared with the libFuzzer
  targets, and `pulp-test-audio-decoder-corpus` replays the committed
  audio-decoder seeds (CoreAudio extensions included on Apple) through the
  oracle `pulp-fuzz-audio-decoder` shares: info and decode agree on rate,
  channels and frames, where a declared frame count that the stream does not
  deliver is a refusal and an undeclared length (info reports 0) is decoded
  under the limits. Runs on every PR that touches its parse surface and on
  the nightly.
- **Coverage-guided** (libFuzzer + ASan, `PULP_ENABLE_FUZZING=ON`, Linux,
  nightly and `workflow_dispatch` only): one target per parser, each with a
  seed corpus and a bounded `<target>-smoke` ctest (labels `fuzz;libfuzzer`)
  that the nightly runs before the long `-max_total_time` budget.

| Target | Parser under test | Seeds | Manifest |
|--------|-------------------|-------|----------|
| `pulp-fuzz-timeline-document` | Timeline document and command decoders | `test/fixtures/timeline/corpus.index` | `timeline_tests.cmake` |
| `pulp-fuzz-control-protocol` | Local capability-control protocol decoder | generated by `pulp-generate-control-protocol-fuzz-corpus` | `view_widget_bridge_tests.cmake` |
| `pulp-fuzz-plugin-state` | Host-facing plugin state: envelope restore, legacy store blob, raw `StateStore::deserialize` | generated by `pulp-generate-plugin-state-fuzz-corpus` (a `FIXTURES_SETUP` ctest) | `format_reload_tests.cmake` |
| `pulp-fuzz-ui-script` | A ui.js document through `WidgetBridge::load_script` in a QuickJS realm, no effectful capabilities, 500 ms interrupt watchdog, heap cap where the backend enforces one | `test/fixtures/fuzz/ui-script/` | `view_widget_bridge_tests.cmake` |
| `pulp-fuzz-svg` | `VectorScene::from_svg_string` (nanosvg plus scene lowering) | `test/fixtures/fuzz/svg/` | `core_runtime_canvas_signal_tests.cmake` |
| `pulp-fuzz-smf` | Standard MIDI File import, strict and lenient policies | `test/fixtures/fuzz/smf/` | `timeline_tests.cmake` |
| `pulp-fuzz-content-manifest` | Content-pack manifest via the install preview, sample-bank manifest, plugin capability manifest | `test/fixtures/fuzz/content-manifest/` | `content_workflow_tests.cmake` |
| `pulp-fuzz-audio-decoder` | WAV, AIFF, FLAC, MP3 and Ogg Vorbis readers under `DecodeLimits`; CoreAudio covered by the deterministic replay | `test/fixtures/fuzz/audio-decoder/` | `core_audio_platform_format_tests.cmake` |

None of the coverage-guided targets runs on the required `macos` gate: the
gate never configures with `PULP_ENABLE_FUZZING`, and the libfuzzer job skips
`pull_request`. A macOS host can still build and run the lane by pointing
`-DPULP_FUZZ_RUNTIME_ARCHIVE` at Homebrew LLVM's `libclang_rt.fuzzer_osx.a`
(see `docs/guides/build.md`). Under `PULP_ENABLE_FUZZING` the whole tree is
instrumented, not only the entry file, which is what lets a target's coverage
and ASan reach the parser behind it.
`PULP_FUZZ_SANITIZERS` (default `fuzzer,address`) is the `-fsanitize` list the
targets build with; a host whose ASan runtime cannot start sets it to `fuzzer`. The ctest
smokes exist so a fuzzing build has a cheap, named proof that every target
links and loads its seeds. Adding a target: `pulp_add_libfuzzer_target()` in
the owning manifest, then both lists in the workflow's `libfuzzer` job. The
`ci` skill carries the crash-plant recipe that proves a new target reaches its
parser.
`pulp-fuzz-audio-decoder` writes each input to a scratch file under
`$TMPDIR/pulp-audio-decoder-fuzz-<pid>/`; the oracle path removes that directory
before it aborts, but a sanitizer abort inside a third-party reader cannot, so
one may be left behind after such a finding.

## The source-selftest lane

Roughly a sixth of the ctest registrations the gate configures are Python
scripts that read nothing but the checkout: CI-tooling selftests, source lints,
drift checks. Measured on five merge-group `macos` jobs on 2026-09-24
(107757339345, 107743043020, 107730781122, 107729256710, 107666303648), the
first 137 lane members cost ~580 s of the ~2,700 serial test-seconds, and five
(`PROCESSORS 8`, e.g. `gpu-dpr-v2-evidence-selftest`) ran alone in the serial
tail for ~100 s per run. None of that needs the build that
dominates the gate.

The registrations in the manifest run without a build under the
required `Enforce version & skill sync` check on pull requests and merge groups.
Three pieces share the manifest in `tools/ci/source_selftests.json`.

- `test/cmake/source_selftest_lane_tests.cmake` labels each listed registration
  `source-selftest` (included last in `test/CMakeLists.txt`).
- `tools/ci/ctest_gate_args.py` excludes that label on the gate events.
- `version-skill-check.yml` runs every entry with
  `tools/ci/source_selftests.py run`, in parallel, from an empty scratch
  directory unless the registration sets a source `WORKING_DIRECTORY`, with the
  registration's `TIMEOUT` (120 s default) and `RESOURCE_LOCK`, retrying once as
  the gate's `--repeat until-pass:2` does. `lane_parts()` splits the manifest
  into a shared part and two exclusive shards. Each `PROCESSORS` > 1 entry, plus
  anything sharing its resource lock, runs alone on a shard job of its own. The
  required `Enforce version & skill sync` job needs every part and passes only
  when all of them succeeded.

**Docs-only impact scope.** On a pull request both parts run with
`--impact-scope HEAD^1` (the merge ref's first parent); a merge group runs
every entry, because it lands every entry queued ahead of it. When `tools/scripts/classify_changes.py` calls
that diff `docs-only`, only the entries that can read a changed file run
(`select_for_docs_only`: the entry's script names the path or its basename,
walks a directory holding it, or scans the tree and mentions documentation);
any other class, an unreadable diff, or a classifier error runs every entry.
Pushes to main run every entry on the Linux build leg, which is the backstop.

`source-selftest-lane-contract` (a ctest that stays on the gate, because it
needs the configured tree) runs `source_selftests.py check`. It fails when a
labelled test is missing from the manifest, a listed test is not registered or
not labelled, a manifest command no longer matches its registration, an entry
reaches the build tree or a path outside the checkout, an entry carries
`pr-fast` or an excluded label, an entry's script is platform-gated or imports
an optional third-party module (see below), the split drops or doubles an
entry, or any part of the wiring is gone. A test
can therefore leave the gate only by being run on another required context.

**Joining the lane.** A registration qualifies when it is `python3 <script>`
over source paths only, imports only the standard library (the lane has no
numpy, Pillow or PyYAML), is not platform-gated, is not a `pr-fast` member (that tier runs on the PR
head with the same exclusion), names no marker that
`control_product_b_absence_check.py` forbids (it scans `tools/`, so such a
test stays on the gate), and is
registered inside `test/` (a
`set_property(TEST)` from `test/` cannot label a test another directory
registered). Add it with
`python3 tools/ci/source_selftests.py write --build-dir build --add <name>`, and
refresh after editing a moved registration's arguments with the same command
without `--add`. The contract test tells you which one you need.

**Platform-gated tests stay on the gate.** A selftest that branches on the host
being macOS (`sys.platform == "darwin"`, `platform.system()`), or probes for
`codesign`, `lipo`, `xcrun`, `security` and similar, skips that half on Linux
and still exits 0. On the lane it would report a pass it never earned. The
contract scans each entry's script for those markers and for `yaml`, `numpy`,
`PIL`, `skimage` and `scipy` imports, and rejects any hit. The scan is textual
and broad on purpose: a false positive only keeps a test on the gate, where it
already ran.

**What it costs.** The required `Enforce version & skill sync` job grows from
about 2 minutes to several; it runs in parallel with the ~28-minute `macos`
job, so it does not lengthen a merge. The lane runs on Linux with Python 3.12,
where the gate ran macOS with Python 3.14. Every entry passed on the Linux
CI leg and under Python 3.12 with no build tree before it moved, and a macOS
`push` to `main` still runs them all.

## Real-clock reads in Python tests

A Python test that builds an expectation from the real clock while the code
under test runs on a pinned date passes for weeks, then fails on every run the
day the calendar crosses a window it assumed. On 2026-11-19 at 00:00 UTC that
turned the required `Versioning & Skill-Sync` check red for every merge group.
Two guards cover the class:

- `tools/scripts/clock_in_tests_lint.py` (run by `gates.sh` and the pre-push
  hook) rejects an added or edited line in `tools/**/test_*.py` or
  `tools/**/*_test.py` that calls `datetime.now`, `datetime.today`,
  `datetime.utcnow`, `date.today`, `time.time`, `time.time_ns` or
  `time.localtime`. A read that is safe says why on the line:
  `# clock-ok: <reason>`. Diff scans judge every added or edited line, including
  lines listed in the baseline; the baseline is used only by `--all` validation.
  Pin the date instead whenever the code under test accepts one.
- The timezone matrix is delivered separately in the follow-up B2 PR after this clock-lint rule lands.


## Why example validators are off the required gate

An example plugin's `pluginval`/`auval` run has real value — a plugin that fails
validation is broken in a real DAW — but it has **no business gating an unrelated
core PR**. Historically `pluginval-SuperConvolver-VST3` (an *example*) flaked ~30 %
of the time on the required gate and cost unrelated PRs hours (see
`planning/friction/2026-07-15-*`). Two things follow:

1. **Compile is checked on relevant changes.** `build.yml`'s required `macos`
   Actions job configures examples OFF. Shipyard's `[validation.default]` keeps
   `PULP_BUILD_EXAMPLES=ON`, but its `mac` target is opt-in (run only with
   `--target mac`), so example compilation is advisory until the
   always-reporting context below is promoted to a required check. The
   `example-validation` workflow compiles the full examples tree on Linux and
   macOS whenever an example, watched state/format header, core CMake surface,
   or shared dependency
   infrastructure changes, so a failure is visible on the
   relevant PR. Only the runtime *validators* are macOS-specific. This remains
   advisory until the status below is promoted.
2. **Available hosted validation runs on the PR that changes the example.** The
   `example-validation` lane
   ([`.github/workflows/examples-validation.yml`](../../.github/workflows/examples-validation.yml))
   runs the registered `validation`-labeled tests whenever a PR touches
   `examples/**`. Hosted macOS supplies `auval` and the built-in CLAP dlopen
   checks; `pluginval` and `clap-validator` run only on an operator-dispatched
   isolated advisory image that installs them.
   It is deliberately **not** a nightly-only deferral: a broken example
   validator is reported on the PR that introduced it. The nightly is only a
   backstop.

### example-validation lane status

The lane ships **not yet in `required_status_checks`**. It always runs and
reports a stable `example-validation` status (it internally skips the heavy work
on non-`examples/**` PRs), so it is **required-safe** — it can be added to branch
protection without the "Expected — waiting for status" dead-lock GitHub imposes
on a `paths:`-filtered required check. Promote it to required after one green
real-runner run on an `examples/**` PR. Until then it is visible-but-advisory.

## The API-contract lane

A public symbol under a catalogued module root (`core/timeline/include`,
`core/music/include`, `core/timeline_editor/include`, `core/timeline_view/include`)
must carry a doc comment. `tools/build-api-docs.sh --contract-only` runs Doxygen's
strict pass and `tools/scripts/timeline_api_docs_check.py` over the result, and
nothing else — about three seconds after checkout.

It has its own workflow rather than a step inside the docs preview build, and the
split is the point. The same check used to run only inside `docs-material.yml`,
which is not a required context. On 2026-08-16 it detected an undocumented public
typedef, reported FAILURE **before** the PR merged, and the PR merged anyway; main's
docs build then failed for eight hours and four unrelated PRs carried a red `build`
none of them caused. A check that can name a main-breaking defect but not prevent it
converts one bad merge into N misleading reds, which teaches everyone to ignore red.

Two properties of the workflow exist solely so it can be promoted to a required
context, and both fail silently if removed — `tools/scripts/test_api_contracts_workflow.py`
pins them:

- **It reports on `merge_group`.** A required context that does not fire for a
  queued group leaves the queue waiting on a result that never arrives.
- **It has no `paths` filter.** GitHub treats a required context that never
  reports as permanently pending, so a path-filtered required check blocks every
  PR outside its filter forever. The check is cheap enough to run unconditionally,
  so it does. (`merge_group` does not support `paths` at all.)

The published HTML render stays out of this lane deliberately: it is roughly an
order of magnitude more work and produces a preview artifact, not a verdict. It
continues to run in `docs-material.yml`, which re-checks the contract on its way to
the render. Putting the render back on this lane would repeat the mistake that put
example validators on the required gate.

Its one external dependency is Doxygen from the runner image's apt mirror, and
that install retries. A mirror hiccup is the most common hosted-Linux flake class,
and a lane meant to gate merges cannot fail on one. The version is deliberately
**not** pinned: `build-api-docs.sh` documents that CI's Ubuntu package and a
developer's Homebrew build disagree on some diagnostics, so pinning this lane
alone would make one runner image's version the contract while `docs-material.yml`
and `docs-deploy.yml` drifted from it. If image drift ever does flip this check,
pin all three together rather than just this one.

**`control-shipping-native.yml` proves the installed scanner is complete.** Its
SDK producer configures through `-DPULP_PROFILE=release`
(`tools/cmake/PulpProfiles.cmake`), the same shipped option set `release-cli.yml`
installs with, so the SDK it scans is the one a release ships rather than a
hand-picked approximation of it; only the GPU and inspector flags are
site-specific. After `cmake --install` it asserts that `lib/cmake/Pulp/` holds
`check_control_shipping_artifact.cmake` together with the two files it reads
from its own directory, `PulpReleaseArtifactScan.cmake` and
`release_artifact_forbidden.json` (the one forbidden-marker list every
release-artifact scan applies). A downstream SDK that staged the scanner
without its list would fail closed at scan time; this check fails it at
install time instead.

**Windows coverage is opt-in.** `coverage.yml` runs the Windows leg only when a
dispatch passes a Windows `runs-on` selector; pushes and schedules skip it, so a
missing Windows runner cannot stall a coverage refresh.

**The release bot's bump skips the advisory lanes.** `control-shipping-native.yml`,
`examples-validation.yml`, `intel-portability.yml` and `coverage.yml` AND
`github.head_ref != 'release/version-bump'` into every job's condition. The
bump's tree is main's plus version files, which those lanes already ran on, none
of their contexts is required, and it keeps bump pull requests off hosted
Windows, macOS and Linux runners. `tools/scripts/test_bump_fastpath.py` checks
the guard on every job and that no skipped context is in
`.github/rulesets/main-protection.json`.

**Status: advisory until promoted.** Until `api-contracts` is added to `main`'s
`required_status_checks`, this lane reports the same defect the old one did and is
equally unable to stop it. Promotion is a branch-protection change:

```bash
ghapp api -X PATCH repos/Generous-Corp/pulp/branches/main/protection/required_status_checks \
    -f 'contexts[]=Enforce version & skill sync' \
    -f 'contexts[]=Build + prove + (owner-gated) deploy' \
    -f 'contexts[]=Vellum trusted freeze' \
    -f 'contexts[]=Vellum freeze' \
    -f 'contexts[]=macos' \
    -f 'contexts[]=drift-fast' \
    -f 'contexts[]=api-contracts'
```

## When a test's premise cannot hold in a lane

Labels route tests that are *slow* or *flaky* in a lane. A third case is neither:
a test whose **premise is false** there, so it can only ever report a red that
means nothing.

The worked example is the trusted-host launch tests.
`loaded_runtime_closure_matches_policy()` rejects any image mapped into a launched
child that is neither an Apple platform image nor a pinned inventory file — that
rejection *is* the security property under test. A sanitizer build injects exactly
such an image into every process it produces: `clang++ -fsanitize=undefined` links
`@rpath/libclang_rt.ubsan_osx_dynamic.dylib`, which dyld resolves under the Xcode
toolchain, and Apple's clang has no static sanitizer runtime on macOS to avoid it.
So those tests cannot pass under a sanitizer, and the correct response is neither
to retry them nor to relax the production check — relaxing it would delete the
property the test exists to prove.

Express this **in the test source**, not with a label:

- Guard the affected `TEST_CASE`s on `PULP_TEST_WITH_SANITIZER`, which a target
  picks up via `$<$<BOOL:${PULP_SANITIZER}>:PULP_TEST_WITH_SANITIZER=1>`.
- Skip with a stated reason: `SKIP("…")`, never `SUCCEED`, `WARN` or a bare
  `return;`. Those three leave the Catch2 case **passing**, so the lane records
  nothing and the suite's pass count is identical whether the case ran or its
  precondition vanished. `SKIP()` is what ctest surfaces as `***Skipped`
  (`tools/cmake/PulpCatch.cmake` sets `SKIP_RETURN_CODE 4` on every discovered
  case) and what the required gate's non-run summary lists.
  `tools/scripts/check_skip_not_pass.py` checks this mechanically.
- Keep the explanation in one place — `test/support/control_runtime_closure_sanitizer.hpp`
  holds it for this case, including the measured dylib path.

Source-level guarding is deliberate. A label excludes a whole target: for these
files it would have dropped 15 passing tests to silence 7 impossible ones. And
coverage is preserved where it counts — the guarded cases still run, and still
gate, on every non-sanitizer lane including the required `macos` gate.

**Point the guard the right way, and prove it.** An inverted guard is silent in
both directions: the sanitizer lane goes red exactly as before, while every other
lane quietly stops exercising the code. `pulp-test-control-runtime-closure-sanitizer-guard`
asserts whichever direction is true for the build it is compiled into, so each
lane checks its own.

## Git: tests start no background maintenance

`git commit` can start `git maintenance run --auto`, which repacks in the
background and can write into `.git` while a test deletes its temporary
repository. ctest (`tools/cmake/PulpTestGitMaintenance.cmake`) and the script
test runner (`tools/ci/source_selftests.py`) switch it off for every test. A
test that builds git's environment from nothing must pass `maintenance.auto=false`
and `gc.auto=0` itself, as `test_script_inputs_store.py` does.

## Windows: tests render offscreen by default

A test must not put a window on the developer's screen. ctest exports
`PULP_TEST_OFFSCREEN=1` for every registered test (the root `CMakeLists.txt`
adds a `TEST_INCLUDE_FILES` script that sets it unless the caller already
did). Under it the macOS window hosts, popup panels and test fixtures present
into an ordered-in window that is fully transparent, click-through and never
activates the application (`pulp/platform/test_visibility.hpp`); the SDL host
parks its window outside the display. Presentation stays real, so a test that
checks frames are presented still passes. Running an app by hand is unaffected.

A visible window is opt-in with `PULP_TEST_SHOW_WINDOWS=1`. Tests that need
it: `pulp-test-mac-hover-cursor-live` (drives the real pointer; it skips under
the default) and the REAPER real-DAW smoke (`tools/testing/daw-smoke`, which
launches a real host outside ctest). New tests use `order_in_window` rather
than `makeKeyAndOrderFront`, or park the window far off screen.

## Adding a test — where will it land?

- **A core unit/integration test** → add it with no special label. It runs on the
  required gate. Keep it fast (< a few seconds) and non-flaky. Catch2 suites
  compile against a shared precompiled header of Catch2 plus the common standard
  headers (`PULP_TEST_PCH`, Clang only); a suite that must see a `#define`
  before `<catch2/...>` or a standard header (a `CATCH_CONFIG_*` or `_LIBCPP_*`
  switch) opts out with `pulp_add_test_suite(... NO_PCH)`. ObjC++ sources and
  per-target `-f`/`-std` options opt out automatically; see
  `<build>/pulp-test-pch.tsv` for every decision. A grouped executable (below)
  is one decision, recorded under the group's name: `NO_PCH` goes on
  `pulp_add_test_group()`, and a member that must opt out alone stays
  ungrouped.
- **A new example plugin** → its `clap-dlopen`/`auval`/`pluginval` validators
  should carry `LABELS "validation;<format>"` (match the existing examples). That
  automatically keeps them off the required gate and onto the example-validation
  lane. Give `pluginval` a `TIMEOUT` comfortably above its real runtime (e.g.
  `120` — SuperConvolver runs ~25-30 s; 30 s was too tight and flaked).
- **A genuinely long test** (minutes) → `LABELS "slow"`, and make sure something
  (nightly, or a dedicated lane) actually runs it — do **not** rely on the
  informational nightly alone if it must be enforced.
- **A long proof needed only for a bounded source contract** → give it a
  descriptive label in addition to `slow`, add a fail-closed affected-diff
  classifier, and restore it explicitly in the required job on that surface.

## The trap to avoid

Labeling a test `slow`, `validation`, `performance`, `bench`, or `quality-lab`
**removes it from the required gate**. (`source-selftest` is the exception by
construction: its contract test fails unless the required source lane runs it.) If
nothing else runs it as a *gate*, you have silently disabled it — the nightly
runs it but does **not** fail on it. Before moving a test off the required gate,
make sure it is enforced somewhere. During the staged rollout,
`example-validation` reports example-validator failures but remains advisory;
promotion to a required context is what turns that signal into enforcement.
Use a dedicated gating lane for anything that must block before then. "It runs
nightly" is a backstop, not enforcement.

The one automatic exit is the flake quarantine (`tools/ci/flake_quarantine.py`):
a test the merge-group gate excused as a corroborated flake 3 times in 7 days
leaves the gate for at most 14 days, behind an owner issue labelled `ci:flake`.
Its enforcer is the expiry, which returns it to the gate; meanwhile the
`Quarantined flaky tests (advisory)` step runs it on every gate run, and a
change that touches the test runs it in the gate. See `docs/guides/local-ci.md`.

### A label is not the only way to leave the gate

Labels are the *visible* exit. The quieter one is an **opt-in CMake flag**: a
test registered inside `if(PULP_ENABLE_<FEATURE>)` does not run on a lane that
never sets the flag — it is not skipped, it is never registered, so it appears
in no ctest output at all and no label names it. `PULP_ENABLE_SCENE3D` defaults
OFF, and for a long time nothing in `.github/workflows/` or
`.shipyard/config.toml` set it, so the whole Renderer3D and scene3d surface ran
nowhere while the required gate stayed green. `.github/workflows/scene3d-advisory.yml`
is the lane that now covers it. It downloads the prebuilt Skia and Dawn archive
that `tools/deps/manifest.json` pins (chrome/m161), so a toolchain bump changes
what this lane tests without any workflow edit.

So when you add a test behind an opt-in flag, or add a flag that gates existing
tests, name the lane that sets it. The one-line check:

```bash
grep -rn "PULP_ENABLE_<FEATURE>" .github/workflows/ .shipyard/config.toml
```

Zero hits means zero coverage. Pair it with a flag you know is wired — for
example `grep -rc "PULP_ENABLE_GPU" .github/workflows/build.yml` returns a
non-zero count — so that an empty result reads as "not wired" rather than "my
grep was wrong".

More traps worth knowing before you write the lane — every one of them
returns a clean, confident, empty answer rather than an error:

- **`ctest -R` is case-sensitive.** `-R 'renderer3d|scene3d'` selects 144 of the
  gated tests and silently drops the capitalized Catch2 case names; the
  character-class form `-R '[Rr]enderer3[Dd]|[Ss]cene3[Dd]'` selects 205. A
  regex that matches less than you meant still exits 0.
- **A selection that matches nothing exits 0.** Pass `--no-tests=error`, and
  assert a floor on the selected count as well — the first catches an empty
  selection, the second catches one that merely shrank.
- **`-R` is a regex, so a literal `(` in a case name is a group.** A Catch2
  case whose name contains `run()` is selected zero times by
  `ctest -N -R 'run() clamps'` and once by `-R 'run\(\) clamps'`. Control for
  it with a pattern you know matches — a bare `-R 'LV2'` selecting 18 tests
  proves the instrument works while the specific pattern selects none.
- **A comma in a Catch2 case name makes that name unusable as a filter**, and
  the way it fails is worse than a miss. Catch2 splits a test spec on commas,
  so `./binary "A, B"` matches nothing, prints `No tests ran` and exits 2 —
  while the same binary exits 0 on a comma-free name. `confirm_failure.sh`
  reads that exit as `INCONCLUSIVE — the test already fails before any edit`,
  so a working test reports as one that does not cover its code and the honest
  next move, rewriting the test, is exactly wrong. Name new cases without
  commas; `\,` escapes one in an existing name.

### A test whose premise cannot hold in CI

No workflow in this repo checks out submodules
(`submodules: false` throughout `.github/workflows/`), so the private
`planning/` submodule is unavailable to every hosted lane by construction. A
test that reads a file from it can only be excluded, never fixed, on such a
lane — and the exclusion should say so, because a bare test name in an
`--exclude-regex` reads as a suppressed failure rather than a structural one.

Check the *transitive* dependency, not just the ctest arguments. Both
`scene3d-native-slice-handoff-contract` and its negative twin need the plan
file, but only the first names it in its arguments; the second reaches it
through a verifier that hardcodes the path. Excluding only the obvious one
leaves a permanent red.

### Suites that start a realtime worker pool

`GraphRuntimeWorkerPool` workers join the realtime-priority fallback on their
first batch and spin between batches. Realtime threads starve every
normal-priority thread on the machine, the ctest scheduler included, so two
pool-starting suites running side by side can freeze a parallel run for
seconds and fail timing assertions in unrelated suites. Every suite that drives
the pool directly or enables SignalGraph's parallel executor therefore
registers with `PROPERTIES RESOURCE_LOCK pulp_realtime_worker_pool`;
`tools/scripts/test_realtime_pool_resource_locks.py` (ctest
`realtime-pool-resource-locks`) fails a new one that does not. The lock only
serializes those suites with each other, so it costs no wall time on the
required gate. A test that deliberately oversubscribes far past the core count
should keep its workers at normal priority (`set_fallback_join_hook_for_test`)
instead of relying on the lock.

## Grouped test executables (one binary, many suites)

Every Catch2 executable statically links the whole `pulp::view` stack, so a
manifest of N one-file suites costs N links of the same ~150 MiB of archives,
N copies on disk, and N relinks whenever one core `.cpp` changes. A **test
group** is one executable that several suites compile into, declared in the
manifest with `pulp_add_test_group()` and joined with `GROUP` on each
`pulp_add_test_suite()` call (`tools/cmake/PulpTestSuite.cmake`):

```cmake
pulp_add_test_group(pulp-test-group-view-widgets LIBRARIES pulp::view pulp::state)
pulp_add_test_suite(pulp-test-widgets GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-text-editor-mouse GROUP pulp-test-group-view-widgets
    LIBRARIES pulp::view
    PROPERTIES RESOURCE_LOCK system-clipboard)
```

Nothing about routing changes. Each member keeps its own discovery call, so
its LABELS, TIMEOUT, RESOURCE_LOCK, ENVIRONMENT, TEST_SPEC and TEST_PREFIX
apply to exactly the cases it always applied to: the group runs Catch2 with
`--filenames-as-tags`, which tags every case `[#<source stem>]`, and each
member's `--list-tests` is scoped to its own sources' tags. The registered
command stays `<binary> "<case name>"`; only the binary is shared. A member
whose tag expression lists nothing fails the **build** (`FAIL_IF_EMPTY` in
`PulpCatch.cmake`) rather than silently registering no tests. Hidden cases
(`[.tag]`) stay out as they did on their own: Catch2 admits them whenever a spec
has a positive pattern, and the `[#<stem>]` term is one, so a member whose own
`TEST_SPEC` has no positive pattern is listed with `~[.]` appended.

### Converting a manifest

1. **Group by compile line, not by link line.** Members share one set of
   compile flags. Read them from `compile_commands.json` for the manifest's
   targets (strip `-o`/`-c`/`-MF`, ignore per-target `-D<path>` defines) and
   group targets whose flag *set* is identical. A member may only name
   `LIBRARIES` the group already links; the configure fails otherwise, so put
   the union on the group.
2. **Leave out anything that needs its own process**: a custom `main()`
   (`Catch2::Catch2` without `WithMain`), a `codesign` POST_BUILD on the test
   binary (identity tests sign *themselves*), a fixture path baked in with
   `$<TARGET_FILE:...>`, `-fno-exceptions`, `PASS_REGULAR_EXPRESSION`
   probes, and any test source compiled together with a library `.cpp` that
   the group's libraries also contain (duplicate symbols at link). RT
   allocation probe suites (`harness/rt_allocation_probe.cpp`) replace the
   global allocation operators for the whole process, so they never join a
   group of ordinary suites; they may share a group made only of probe suites
   on the same compile line (`dsp_rt_contract_tests.cmake` does). A member
   whose whole TU sits behind a platform or build option
   (`#if defined(__APPLE__)`, `#if PULP_ENABLE_AUDIO_PROBES`) must be
   registered behind that same condition: standalone it silently listed no
   cases there, grouped it fails discovery.
3. **Find duplicate case names across the group** (`TEST_CASE`, `SCENARIO`,
   `TEST_CASE_METHOD`) and rename one side with a short suffix. Catch2 aborts
   at startup on a duplicate with equal tags, and CTest would register the
   name twice either way. Record every rename as
   `{"from", "to", "executable"}` for the parity check.
4. **Rewrite the registrations.** `add_executable` +
   `target_link_libraries` + `catch_discover_tests(... PROPERTIES LABELS "a;b")`
   becomes `pulp_add_test_suite(NAME GROUP <group> LIBRARIES ... LABELS "a;b")`.
   A target that was registered twice with different `TEST_SPEC`s becomes two
   `pulp_add_test_suite` calls with the same NAME and GROUP. Per-target
   `COMPILE_DEFINITIONS` / `INCLUDE_DIRS` become per-source properties
   automatically, and the group still reuses the shared Catch2 PCH (the
   ledger lists it under the group's name; `NO_PCH` is a group option).
5. **Prove parity, not just green.** Snapshot before and after with
   `tools/scripts/ctest_inventory_parity.py snapshot --build-dir build --out
   <file>` (build the affected targets first, or the placeholders differ), then
   `compare before.json after.json --rename-map renames.json`. It compares the
   whole inventory as a multiset of (name, properties) and reports any missing,
   extra or drifted test.
6. **Prove isolation.** Run each group binary whole and with `--order rand`
   (three seeds), and run each member alone
   (`<group> -# "[#test_widgets]"`). A case that passes alone and fails in
   the group has a static-state dependency: keep that suite out and say why.

`ctest` output, `-R`/`-L` selection, `confirm_failure.sh --test`, and the
changed-surface selector all keep working, since they address tests by name.
The one visible difference is `--target`: build the group
(`pulp-test-group-view-widgets`), not the old per-suite target.

### Hosted macOS advisory lanes and arm-time dispatch

The focused TSan lane also selects the exact SignalGraph mailbox and retirement
reader race cases. When those cases move, update the selector and verify the
case inventory with `ctest -N`; the lane remains intentionally narrower than the
full SignalGraph suite.

Coverage, Intel portability, SCENE3D, example validation, and the control-shipping
native matrix are advisory lanes, hosted except for Windows x64. The
control-shipping matrix covers macOS universal, Linux x64/arm64, and Windows
x64/arm64; the Windows ARM leg uses the `windows-11-arm` runner and emits
`arm64-win` scanner evidence. Its Windows x64 leg, and coverage's Windows leg,
run on the self-hosted Windows x64 lane on the nightly and a dispatch. No pull
request reaches that lane: without `PULP_ALLOW_HOSTED_WINDOWS=1` a pull request's
control-shipping Windows x64 leg is left out (and named as deferred in the
consolidated evidence), and its coverage run has no Windows leg. A scheduled
coverage refresh leaves Windows out while another Windows x64 job waits (`docs/guides/local-ci.md`,
"What runs on it"). Its
installed-SDK probe has GPU disabled, so it does not replace Spectr's separate
Skia/Dawn, DAW, audio, or Perfetto proof. These lanes run from the nightly
`schedule` on `main` and from `workflow_dispatch` on an approved PR head; they
do not start on every `pull_request` push. The `pulp pr` wrapper calls
`tools/scripts/dispatch_advisory_lanes.sh` after its delegated Shipyard arm/ship
path succeeds. Direct `shipyard pr` invocations do not yet call that Pulp hook,
so scheduled main runs are the interim signal until the Shipyard arm hook lands.
The coverage refresh is scheduled once a day. Intel portability is scheduled on
Tuesdays with a 240-minute limit: a cold build takes about 65 minutes and the
Rosetta suite about 85 more.
The sanitizer workflow runs ASan, TSan and UBSan from the nightly `schedule`
and `workflow_dispatch`, RTSan from `workflow_dispatch` only, and nothing on a
`pull_request`. A failed scheduled run opens (and a green one closes) the
`off-gate red: sanitizers-nightly` issue through the shared off-gate report,
which writes only to issues filed by `github-actions[bot]`. The lane is in
`tools/ci/offgate-lanes.json`, so the heartbeat flags a nightly that stopped
running, and a manual dispatch cannot cancel the scheduled run.
Coverage is the only
matrix with a `max-parallel: 2` cap; sanitizer legs are independent named jobs,
not one matrix, so no aggregate cap is claimed. These lanes remain advisory and
do not replace the required Vellum checks. The hosted Linux and macOS coverage
legs each reclaim preinstalled image content before building, and log disk
samples while the suite runs; see the versioning guide's hosted coverage disk
section. The Linux leg also fetches full git history before its Python tools
pass, because several tools tests check ancestry. The Windows coverage leg
builds with examples OFF, matching the normal Windows build; Linux and macOS
coverage build the examples tree. The coverage publish
barrier fails, rather than skips, when a required native leg fails or is
cancelled. A dispatch that sets `windows_runner_selector_json` also requires the
Windows Cobertura report, so a Windows proof run cannot read green with its
Windows leg broken.

Four advisory lanes judge `main` once a night instead of after every merge,
and each keeps `workflow_dispatch` for a run on demand: IWYU (`iwyu.yml`), the
Perfetto tracing build (`tracing-build.yml`), the installed SDK consumer smoke
(`install-consumer-smoke.yml`) and `sandbox-e2e.yml`. IWYU never fails a run,
so its findings are in the uploaded report; a pull request starts it only when
it changes IWYU's own workflow, mappings or annotator. The other three never
ran on pull requests. `tools/scripts/test_ci_throughput_workflows.py` pins
these triggers.

The files under `docs/evidence/hosted-macos-advisory/` are labeled pre-change
baselines. A post-merge follow-up must capture hosted-macOS running plus queued
jobs and the Vellum required-check queue wait at the same hour of day.

## Commit IDs are 40 or 64 hex

The Vellum SDK consumer lane (`tools/ci/vellum_sdk_consumer.py`) reads a tree ID in a full lowercase object ID of 40 hex (SHA-1) or 64 hex (SHA-256), never 41 to 63.
