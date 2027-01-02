---
name: ci
description: Local and cloud CI for Pulp — validate branches, create PRs, merge on green. Handles "push to main", "ship this", "run CI", "check PR", and "list PRs".
requires:
  scripts:
    - tools/local-ci/local_ci.py
    - tools/scripts/ctest_nonruns.py
  tools:
    - gh
---

# CI Skill

Validate branches and ship code safely. This skill handles all CI workflows for Pulp across local machines and VMs.

The [SDK ownership checklist](../../../docs/reference/sdk-public-surface.md)
explains the public-header check in local gates. Run
`python3 tools/scripts/sdk_public_surface_check.py --base origin/main --candidate HEAD`
on the committed range before pushing. The checker is deliberately not wired
into a candidate-controlled required workflow in this policy change. A
protected publisher or independent status service is a separate change.
Review semantic duplication, control routing, consumer tests and installed
contents separately.

The hosted `drift-fast` workflow is a required status check. It selects the
historical GPU-probe acceptance test from a depth-2 checkout. Keep its bounded
`hydrate_gpu_provenance_commits.py` step after checkout and before configure;
removing it produces a deterministic shallow-history failure unrelated to the
source change.

Docs-only pull requests take a fast path that still reports every required
context: CodeQL does not run (`paths-ignore`), `drift-fast` runs only its
readers from source, and the source selftests run only the entries that can
read the change. The class comes from `classify_changes.impact_class`; never
add `paths`/`paths-ignore` or a job-level `if:` to a required workflow to get
the same effect, and never extend `drift_fast.json`'s `prose_not_readers`
without a reviewed reason. See `docs/guides/local-ci.md` "Impact-scoped jobs".

## Landing a Pulp PR fast — the checklist

Every step below exists because skipping it cost a CI round trip (20-40 min)
on a real PR. Do them in order.

1. **Run `tools/scripts/gates.sh origin/main` before every push.** It runs the
   offline gates CI runs, including both halves of the required `Vellum freeze`
   check, over the merge-base range. After a failed quick check it skips the
   stages that take minutes and lists them NOT CHECKED; after failed generated
   test manifests it skips the suites that follow. `--keep-going` runs
   them. **On a host that carries the required gate
   VMs it refuses its heavy half.** `tools/scripts/gate_host_policy.sh` reads
   `tartci host-profile`, not the hostname: when `TARTCI_SERVES_GATE=1` and
   `TARTCI_ROLE` is anything but `light` (today m3 `dedicated-builder`, m5 and
   m5s `dev-overflow`), `gates.sh` compiles nothing and runs no diff-coverage.
   The build-free Python lanes (source-only selftests, workflow-lint, pr-fast,
   ctest-registered Python, and the sync job's fixture tests) still run there, at
   `nice -n 19` (no `taskpolicy` clamp: that throttles disk reads too), at most two suites at a time
   (one when `PULP_BUILD_JOBS=1`), each suite with three times its registered time
   limit (`--time-limit-scale 3`; CI keeps the registered one), each lane under a wall-time cap
   (`PULP_GATES_GATE_HOST_CAP_S`, default 600 s, via `run_capped.py`; the cap holds
   if the wrapper is killed, and a descendant that ignores TERM is SIGKILLed).
   Suites that configure or compile something (`--no-compile`: `test_object_deps`,
   `test_ccache_pch_isolation`, `test_check_installed_rpaths`,
   `test_vellum_sdk_consumer`) are listed NOT CHECKED there. This is a priority
   bound, not a tartci lease: unlike the configure-only lane these lanes take no
   share, and a suite may still fan out its own processes. A lane that hits the
   cap is NOT CHECKED unless its log already shows a failure, in which case the
   gate fails. A cap during the base re-run leaves no `.source-selftests-base-*`
   worktree behind.
   `PULP_GATES_GATE_HOST_PYTHON=0` restores the old refusal. The generated-manifest lane keeps the one allowance
   the policy names (`pulp_gate_host_configure_only_allowance`): a
   configure-only tree in a temporary `build-configure-only.*` directory under
   the worktree, governed as one background core (`governed-build.sh`,
   `PULP_BUILD_CLASS=background PULP_BUILD_JOBS=1`, nice 10), refused if it
   leaves a `.ninja_log` or a target object, and removed when the lane ends
   (`tools/scripts/configure_only.py`). `PULP_GATES_NO_CONFIGURE=1` still keeps
   it build-free; its families prediction can still fail.
   The refused heavy half is listed as NOT CHECKED, so the verdict reads "not a
   full pass" rather than "safe to push". The cheap gates still run.
   The first gate is the build-free families prediction (seconds). It fails for a
   script the change maps or unmaps, and prints the command that regenerates the
   files; for a script with other readers it prints the command and goes on. The
   configured check in "generated test manifests" stays the authority.
   Before any gate runs, `gates_preflight.py` checks every prerequisite once and
   prints one list with the exact fix command for each: a shallow clone
   (`git fetch --unshallow`), the `pulp-gpu-ledger` merge driver and hooks path
   (set for this worktree only: `git config extensions.worktreeConfig true`, then
   `git config --worktree ...`; `install-githooks.sh` sets them for every worktree
   of the clone), the VST3 and AU SDKs the committed census records for this
   platform (`./setup.sh --deps-only`), the jsx-runtime packages (`npm ci`), and a
   build dir with no CMake file-API reply. Only the first two always apply; the
   SDK, package and file-API checks block only when the diff reaches a lane that
   configures a build (generated manifests, families, census) and are otherwise
   printed as notes, so a docs-only diff in a fresh worktree is not stopped.
   `gates.sh --bootstrap` performs the blocking ones (setup.sh and `npm ci` at
   nice 10, npm cache under the git dir or `npm_config_cache`, a configure-only
   rerun of your existing build dir for the file-API reply, announced first, and never on a
   host that serves the required gate, where it only prints a note) and
   continues. A Vellum-enabled build dir (`PULP_ENABLE_PULP_VELLUM*`,
   `PULP_ENABLE_RMLUI_ADAPTER` ON) is never chosen as the gate build dir, so it
   stays where it is and the gates use `build/` or configure `build-gate`; naming
   one in `PULP_GATES_BUILD_DIR` is a blocking finding. `PULP_GATES_SKIP_PREFLIGHT=1` skips it and lists it NOT CHECKED.
   When a gate fails, the final summary names every failed gate in a comma-separated
   `gates: failed:` line before the remediation advice.
   Each stage prints its start, end, duration and result (`[stage]` lines) and
   the run ends with the five slowest. The same data is appended as it happens to
   `build/gates-stages/<run id>.jsonl`, one file per run, so a killed run still
   shows the stage it was in (a `stage_start` with no `stage_end`).
   System bash 3.2 has no `EPOCHREALTIME`; the stage times then come from `python3`,
   and fall back to whole seconds without it.
   Two lanes read their commands from the CI jobs themselves, so a step added
   there reaches `gates.sh` with no edit: the required `Enforce version & skill
   sync` job's `python3 <script>` commands that `gates.sh` has no block for
   (docs-sync, screenshot-sync, release-tag report, CLI/MCP parity, source
   contracts, the gate-script fixture tests) run from
   `source_selftests.py run --sync-job`, and the `drift-fast` job's selection
   (`tools/ci/drift_fast.json`) runs from `--drift-fast`. On a gate host both run
   under the cap described above.
   `tools/ci/sync_job_parity.json` names what `gates.sh` runs itself, and
   `tools/scripts/test_gates_sync_parity.py` fails when the workflow and
   `gates.sh` disagree.
   A finisher can pass `--require-compiles` to return 75 before preflight on
   a compiled diff when the host refuses compiles. The compile attestation
   must match the full current HEAD. For a pull request to main, pair it with
   `--local-only` to leave the covered suites to required CI.
   The pre-push hook and `local_diff_cover.sh` (exit 4) refuse the
   diff-coverage build the same way, and the hook ends "gates clean except
   diff coverage: NOT CHECKED". Run the full set on m1 (`light`) or a
   disposable VM.
   The policy fails closed:
   - tartci is found on PATH or in `~/.local/bin`;
   - a tartci whose `host-profile` fails, or that prints no
     `TARTCI_SERVES_GATE`, counts as a gate host;
   - an unknown role is refused;
   - only a machine with no tartci at all is treated as a non-fleet host.

   Every fleet host reports `TARTCI_SERVES_GATE=1`, so that field alone would
   refuse m1 too. `PULP_TARTCI_BIN` is a test hook that names a fake profile.
   Do not point it at a fake light profile to dodge the refusal. The gate run
   covers:
   - **watch events** — a range touching a watched capability-family path
     without a committed `.github/vellum-expansion-watch-events/` event FAILS
     (exit 10) and prints the exact JSON; or run
     `python3 tools/scripts/vellum_watch_preflight.py --write-event --rationale "..."`.
   - **foundation include lint** — `foundation_include_lint.py` fails when a
     file under `core/platform`, `core/runtime` or `core/simd` includes an
     upper-layer `pulp/<area>/` header or a quoted relative path that resolves
     outside those roots (it resolves through the foundation include dirs, the
     way the compiler does). Put the code in the owning subsystem instead of
     allowlisting it; a stale allowlist entry also fails.
   - **core -> Vellum direction** — `core_vellum_direction.py` fails when a
     file under `core/` includes a `vellum/` header (any spelling, including a
     relative path through a `vellum/` directory) or a CMake file under `core/`
     names `find_package(Vellum`, a `Vellum::`/`vellum::` target, or fetches or
     adds a Vellum tree. Pulp core knows nothing about Vellum; the connection
     belongs in an integration package. Nothing is allowlisted. gpu-runtime
     (`VellumGpuRuntime::*`, fetched by `tools/cmake/PulpGpuRuntime.cmake`) is
     the neutral device layer, not a Vellum edge: it depends on neither repo,
     and its target names do not match the check. Its source half is
     `include_boundary.py --boundary core-vellum`.
   - **legacy platform hosts guard** — `legacy_platform_hosts_guard.py` fails
     when code outside `integrations/legacy-platform-hosts/` includes a
     quarantined Windows, Linux, iOS, Android or web host header (by its
     `pulp/view/...` spelling or a path into the host directory), names a host
     file or directory in a CMake argument, or links a target a quarantine
     CMake file defines. The host directories count at both their original
     `core/` paths and their quarantine paths. Today's edges are allowlisted
     per (file, platform, kind) with an exact count, so a new reference, or a
     removed one whose row stayed, fails. `--report` lists every edge. Do not
     grow the allowlist for new code: port it to Vellum instead.
     The path filters of `android.yml` and `web-plugins.yml` list the
     quarantine directories of the hosts they build, so moving a host keeps
     its workflow trigger.
   - **change events** (`vellum_freeze_check.py`) — a range touching a path in
     a transferred slice of `.github/vellum-ownership.json` (e.g.
     `core/view/src/pointer_dispatch.cpp` in `retained-ui-kernel`) without a
     committed `.github/vellum-change-events/` event FAILS (exit 12) and prints
     the JSON (disposition `pulp-only`, suggested tests); or run
     `python3 tools/scripts/vellum_watch_preflight.py --write-change-event --rationale "..."`.
     One edit can owe BOTH events. A committed event whose rationale is still
     the `<REPLACE: ...>` placeholder also fails here, because CI accepts it.

   - **node ABI virtual order** (`node_abi_gate.py`) — the append-only check
     covers `Processor`, `PluginSlot`, and the experimental `GpuAudioNode`
     surface. New GPU-audio virtual hooks belong at the end of that class;
     inserting one in the middle shifts existing slots even though the SDK
     remains source-rebuild oriented. The gate reads
     `PULP_FORMAT_LEGACY_VIEW_NAME(x)` in `processor.hpp` as `x` (the reserved
     names a UI-free SDK gives the view hooks) and expands no other macro, so
     a renamed spelling of an existing slot passes and a changed signature
     inside the macro still fails. The editor-host interfaces (`Editor`,
     `EditorContext`, `EditorFactory`, `NativeSurfaceHost`) are checked under a
     stricter FROZEN policy: an appended virtual fails too, because a UI
     package and a format adapter are separate prebuilt binaries. Don't "fix"
     the failure by appending at the tail. Ship the capability as a new
     `query_extension()` id. A `Node-ABI-Break: <Class>` trailer exists for a
     deliberate break, but on these classes it breaks every prebuilt peer.

   Commit the event(s) before re-running — both checkers read the commit
   range, never the working tree. Run `python3 tools/scripts/vellum_watch_preflight.py --enforce`
   on its own for just the Vellum verdict.

   A new `integrations/pulp-vellum-*` package is built and tested by the
   `Vellum SDK consumer` lane only: add its directory to that workflow's
   `paths:` list and its `PULP_ENABLE_*` flag to the bridge configure line, and
   give its ctest targets a label that starts with `pulp-vellum` so
   `labelled-targets` selects them. Any new TU that includes a tracked core
   header (for example `pulp/host/signal_graph.hpp`) trips the header fan-out
   guard; the package needs a `Fanout-Grow: all reason="..."` trailer naming
   the legacy TU it replaces.

   The lane's `paths:` list must also name any core source or test file that a
   `pulp-vellum`-labelled test compiles from outside `integrations/`.
   `pulp-test-standalone-vellum-editor` builds
   `test/test_standalone_contract_editor.mm` against the standalone contract
   window. While neither was listed, a change to that window ran the test only
   in the nightly, and a host-kind regression first showed up there as
   `0 == 2` hook offers. The converse holds too: when a source the lane
   compiled is deleted, drop its path. The GPU adapter probe is now the SDK's
   own `bin/vellum-gpu-adapter-probe`, which the bridge configure registers as
   the `vellum-sdk-gpu-adapter-probe` ctests, so no Pulp source feeds it.
2. **Know the required contexts, and only those.** They come from branch
   protection, not from the check list on the PR page:

   ```sh
   shipyard landability --repo Generous-Corp/pulp      # prints "required contexts (branch_protection): ..."
   shipyard landability --repo Generous-Corp/pulp --pr <N>   # was each gate actually requested for this PR?
   ```

   As of 2026-10-02: `macos`, `Enforce version & skill sync`, `Vellum freeze`,
   `Vellum trusted freeze`, `Build + prove + (owner-gated) deploy`,
   `drift-fast`. `release-configure` reports on every pull request but is
   not required until a follow-up registers it (decision 33). Everything else (Workflow lint, CodeQL, Linux, Windows,
   coverage) is advisory — red there does not stop auto-merge.

   **A red `release-configure` means a tag cut from this change would publish
   nothing.** It replays `release-cli.yml`'s own configure for every release
   leg (darwin-x64 cross-configured on hosted Apple Silicon, Linux, Windows) on
   hosted runners. Read the `Release <platform> configure fails` annotation for
   the CMake error, and reproduce with
   `python3 tools/ci/release_configure_matrix.py run --platform <platform>` on
   a matching host. Never "fix" it by renaming or skipping a `release-cli.yml`
   step: renaming a `build-cli` step, or adding an unclassified one, fails the
   gate's self-test until `tools/ci/release_configure_matrix.py` classifies it
   (replayed, mirrored or skipped with a reason). See `docs/guides/local-ci.md`
   § `release-configure`.

   **Release jobs and long release steps carry derived `timeout-minutes`.**
   `tools/ci/release_step_timeouts.json` holds `max(floor, 4 x p95)` of each
   step's slowest leg over recent successful `Release CLI` runs, and
   `release_step_timeouts.py check` (workflow-lint) fails a release job with no
   timeout or a long step without its recorded value. When a long step is
   renamed or a release step gets slower, re-run
   `release_step_timeouts.py derive` and update the policy and workflow
   together; do not hand-raise one number. A timed-out leg is re-run once by
   the release reconciler (`rerun-failed-jobs`), so a hang no longer waits for
   the drought alarm. See `docs/guides/release-watchdog.md`.

   `release-cli.yml` pins `softprops/action-gh-release` to the full upstream
   tag commit, currently v3.1.1 at
   `4b16ca36ffa01f3b44351ceb81325d21f48602d5`. Review a pin bump against that
   exact upstream tag commit and add the corresponding Vellum expansion watch
   event before merging.

   SDK notice verification reads `NOTICE.md`, `pulp.lock`, and the dependency
   helpers from the exact release ref. Keep that source snapshot when changing
   the release-content check so generated license text cannot come from a
   different checkout.
3. **Open with `shipyard pr` and leave auto-merge armed.** Before you start,
   `shipyard ship-state list` shows whether someone is already landing it.
   Shipyard refuses more than 1,500 counted lines (`[pr.size]` in
   `.shipyard/config.toml`, a trial until 2027-01-10). It reads the limit from
   the base commit, so raising it on your branch does not help. Join related
   small changes up to that limit to save a test round.
4. **Read `mergeStateStatus` correctly:**

   | State | Means | Do |
   |---|---|---|
   | `CLEAN` | mergeable, all checks green | nothing; the queue takes it |
   | `UNSTABLE` | mergeable; a **non-required** check is failing or pending | nothing. Auto-merge still fires. Check whether that check is also red on `main` before "fixing" it on your branch |
   | `BLOCKED` | a **required** context is missing, pending, or failing (or a review is owed) | find which required context; `shipyard landability --pr <N>` tells absent from unschedulable |
   | `BEHIND` | base moved under `strict` | if auto-merge is armed the merge queue does the update itself — check the queue before touching it |
   | `DIRTY` | real conflict | merge `origin/main` and resolve; never `--force` |

5. **Do not merge `main` into a BEHIND branch the queue owns.** With
   auto-merge armed, BEHIND usually means QUEUED, and a queued branch rejects
   pushes (`GH006 ... Branches that are queued for merging cannot be
   updated`). Read the queue first:

   ```sh
   ghapp api graphql -f query='{repository(owner:"Generous-Corp",name:"pulp"){mergeQueue(branch:"main"){entries(first:20){nodes{position state pullRequest{number}}}}}}'
   ```

   Every manual merge of `main` also restarts the PR-head `macos` run for
   nothing: the merge group validates the combined tree anyway.
6. **A red check that your diff cannot have caused is probably `main`.**
   Reproduce it on `origin/main` (see "Is `main` itself broken?") before
   debugging your branch.
7. **Wait with one blocking command, then prove the merge by git ancestry:**
   `shipyard wait pr <N> --state merged`, then
   `git fetch origin main -q && git merge-base --is-ancestor <merge-sha> origin/main`.
   A `wait` exit code is not merge proof.

The PR route of `version-at-land` keeps the standing bump description aligned
with its commit. It compares the complete normalized body, filters the bump
branch to this repository's head owner, and emits an Actions error plus a
failing status when the description GET or PATCH fails; the next drain retries
the reconciliation.

## Rerun CTest timeouts from a local gate report

Run `tools/scripts/gates.sh --rerun-failed <summary.json>` at the commit that
produced the report. Set `PULP_GATES_BUILD_DIR` to the original configured
build. The rerun selects the recorded test names only when every failed gate
reported CTest timeouts and each failure count matches its CTest summary.
Run the full gates if the report is incomplete or includes another failure.

## A fresh worktree links the VST3/AU SDKs itself; a raw configure without them only warns

`external/vst3sdk` and `external/AudioUnitSDK` are symlinks into the shared
FetchContent cache. A worktree without them configures fine under raw CMake and
silently builds without VST3 and AU, which a late `PULP_HAS_AUSDK not TRUE`
failure then exposes. `.githooks/post-checkout` runs `./setup.sh
--link-cached-sdks` on a fresh worktree and never fails the checkout. It runs the
`setup.sh` beside the hook, never the new checkout's own: an old one ignores the
option and builds everything. On macOS and Linux it only makes symlinks and never
downloads. On Windows it clones from the cache, and a nested submodule of an SDK
may be fetched from its own URL. When something is not linked, it prints one line:

- `setup.sh` exit 3, the cache lacks a pinned SDK: the line names `./setup.sh --deps-only`.
- Exit 5, anything else: fix the reason that the line gives.

A script that creates its own worktree with
`git worktree add` gets this for free. It must still act on the line before
configuring: `./setup.sh --deps-only` (or `pulp build`) only when the line names it,
otherwise the repair above. A git
checkout configured without the SDKs and without
`PULP_REQUIRE_CHECKOUT_DEPENDENCIES=ON` now emits a CMake WARNING; `pulp build`
sets the flag, so it fails instead. Covered by the `post-checkout-sdk-links` ctest.

## Platform closure export uses the first configure reply

Seed the `codemodel-v2` query before configuring a fresh build tree. CMake
discovers queries before it evaluates `CMakeLists.txt`, so the query Pulp
writes during configure only serves subsequent runs. An embedded Pulp with
tests off writes neither closure input.

`CMAKE_BUILD_TYPE=Release` only selects a single-config generator's build
type. Set `CMAKE_CONFIGURATION_TYPES=Release` as well for Xcode and other
multi-config generators, and check the exported codemodel's configuration.
The manifest CLI reports missing required targets in JSON and can still exit
successfully. Check `missing_targets` before uploading. Optional targets may
be absent without appearing in that field. Configure against the immutable
Skia cache generation so the manifest can identify the pinned Skia link input.
Apply `external_link_violations` before uploading the manifests.

The Android rows install the NDK that the closure pins into the SDK-managed
layout when the runner lacks it, check for its toolchain file, and only then
export its root. `test_workflow_lint.py` checks the install order and the reuse
of the pin.

## A `run:` step stops at the first failing command

GitHub's default shell for `run:` is `bash -e {0}` (no pipefail), so a step
stops at a failing command even when the script itself starts with
`set -uo pipefail`. A step that runs a checker and
then prints its report or picks a verdict from the exit code must capture the
code with `set +e` ... `rc=$?` ... `set -e`, or the step ends at the checker
with only "exit code 1" in the log. `format-changed-check.yml` hit this.

### `printf "$output" | grep -q` fails under pipefail even when it matches

A reader that stops early (`grep -q`, `head`, `sed q`) closes the pipe while
the writer still has output, so the writer dies of SIGPIPE and, under
`set -o pipefail`, the whole pipeline fails. The check then reports the very
marker it found as missing. It is size- and timing-dependent, so it looks like
a flake: `android-run-fixtures` failed "omitted pass marker" on a run whose
fixtures all passed, with `printf: write error: Broken pipe` one line above.
Search a captured variable with a here-string (`grep -Fq "$m" <<<"$output"`)
instead of piping `printf` into it. `tools/ci/test_android_fixture_lane.py`
reproduces the case through a fake `adb` (marker first, then 200k lines).

A writer that never ends has the same problem: `yes | sdkmanager --licenses`
fails with status 141 once `sdkmanager` exits. Write `{ yes || true; } |` so
only the consumer's status counts, as `vellum-platform-closure.yml` does.

## Build emitters always use the governor

The PR-head affected-test step schedules merge-only script tests from their
declared reads even when the build projection falls back to the full suite.
For runtime scans, share the reader's path predicate with the selector in
`tools/ci/pr_head_affected_tests.py`. A literal-input inventory cannot infer
which files a Git-backed scan opens. Replay the original changed-file list
and check that the test is in the merge-only priority set.

The PR-head affected-test step reads a marker written immediately before the
governed build. Keep that marker inside the build directory and before the
build command: the warm Ninja log contains outputs from earlier branches, so
only artifacts newer than this run's marker count as rebuilt tests. The marker
proves the build produced an output, not that the diff caused it. So the rebuilt
set is also dropped when it exceeds `REBUILT_EXECUTABLE_CAP` (8) executables,
or when `build.ninja` or `CMakeCache.txt` was regenerated after the marker.
Otherwise a cold or stale directory selects the whole suite.

Any command that Pulp prints for a user to copy, any generated test driver,
and every sanitizer workflow build step must invoke
`tools/ci/governed-build.sh cmake --build ...`. Keep the target and build
directory explicit, including secondary artifact trees and the Linux RTSan
lane, but do not include `-j`, `--parallel`, or a host-core probe: the
governor owns parallelism, leases, and build-directory locking.

Windows workflow steps that use `shell: pwsh` still invoke the same governor
through `bash tools/ci/governed-build.sh ...`; do not bypass it with a direct
`cmake --build`. This applies to the main matrix as well as advisory compile
gates, so custom runner selectors cannot bypass the governor.

The timeline hardening workflow's focused Ninja build follows the same rule:
`timeline-hardening.yml` must invoke the governor directly and leave worker
selection to it, even though the lane only builds two timeline test targets.

The `web-plugins.yml` WAMv2 and WebCLAP build steps run under nested
`working-directory` values. Use the absolute workspace-root wrapper path in
those steps (`bash "$GITHUB_WORKSPACE/tools/ci/governed-build.sh"`); relative
`tools/ci/` paths resolve inside the demo directory and fail before the build.

WebCLAP Cloudflare builds use the same absolute workspace-root wrapper for
every WASI/Emscripten tree. The gallery step runs from
`examples/web-demos/wclap-build`, so a relative `tools/ci/` path cannot resolve;
keep configure toolchains and build directories unchanged when routing an
existing build through the governor.

The timeline fuzz workflow's deterministic and libFuzzer build steps follow the
same rule. Keep their target lists and build directories unchanged, but route
both `cmake --build` invocations through `tools/ci/governed-build.sh`; the
governor owns the worker share on every runner.

The Android fixture workflow follows the same rule for its cross-compiled
headless runners. Keep the NDK toolchain, API floor, build directory, and
`pulp-fixture-runner`/`pulp-android-fixture-runner` target list unchanged, but
route the build through `tools/ci/governed-build.sh` without an explicit
`--parallel` cap. The governor owns the worker share and build-directory lock;
the emulator and fixture execution steps remain separate.

`governed-build.sh` treats an explicit `-j`/`--parallel` on the build command
(also after `--`) as a request: the lower of it and `PULP_BUILD_JOBS` caps the
lease, and the flag is rewritten to the final share before the command runs.
A literal count can therefore lower a build's share but never raise it past
the lease, and a bare flag cannot go unbounded. Before that rule the flag
silently overrode the governor (a `-j4` build reserved and logged the full
profile share). Covered by the `explicit`/`flag` cases in
`tools/ci/test_governed_build.py`.

A `CMAKE_BUILD_PARALLEL_LEVEL` the caller exports is the same kind of request:
the lowest of it, any flag, and `PULP_BUILD_JOBS` wins. The wrapper exports its
own share under that name, which used to replace the caller's value, so
`CMAKE_BUILD_PARALLEL_LEVEL=4` ran at the full lease. Covered by the
`caller_parallel_level` cases.

The TSan workflow keeps its SignalGraph selection exact and bounded: include
the compile-first lifecycle cases, mutation-lock and prepare-swap publication
cases, and the routed and parallel re-prepare/process race hammers. Do not
replace this with the full graph parity matrix; ordinary lanes own parity
coverage while TSan owns these thread-race cases.

The cross-platform software-GPU workflow also routes its Linux and Windows
build steps through the governor. Keep each runner's existing build directory,
Release configuration, log tee, and platform-specific test flow unchanged;
the wrapper supplies bounded parallelism and the shared build-directory lock.

### Visual Studio builds need `CL=-MP` to compile a project's files in parallel

The job count of `cmake --build` only runs Visual Studio projects side by side;
each project still compiles one file at a time. Setting `CL` to `-MP` in the build
step's `env:` compiles the files in parallel too, without touching a CMake file.
Each project then uses all cores, so the compilers multiply with the job count and
exceed the share the governor grants. Use it on hosted machines only, as
`software-gpu-proof.yml` does with `runner.environment == 'github-hosted'`.
Write `-MP`, not `/MP`: Git Bash rewrites a value that starts with a slash as a
path before the compiler reads it. Ninja builds already run per file and gain
nothing. Keep it out of the workflows whose build output ships.

## Focused builds are a dev-loop default, never a landing signal

### Build commands emitted by diagnostics and remediations

Any command that Pulp prints for a user to copy, including desktop video
doctor/remediation output, is a build emitter and must invoke
`tools/ci/governed-build.sh cmake --build ...`. Keep the target and build
directory explicit, but do not include `-j`, `--parallel`, or a host-core
probe: the governor owns parallelism, leases, and build-directory locking.
The local sanitizer and coverage helper scripts follow the same rule: pass a
requested cap through `PULP_BUILD_JOBS` and leave worker flags out of the
`cmake --build` argv.

`pulp build`, `pulp dev`, `pulp loop`, and `pulp test` in a source checkout build
and run only what the working diff affects (`pulp affected`, the build-target
projection in `tools/scripts/changed_surface_inventory.py`, which also honours
the `families` under `[targets.mac.changed_surface_selection]`; banner
`FOCUSED: building N/<total> targets affected by your diff - run 'pulp build
--all' before opening a PR`). That is
deliberate for iteration speed and deliberately **not** what any gate runs: the
pre-push diff-cover build, `tools/scripts/gates.sh`, Shipyard's lanes, and every
GitHub Actions job build `all` and drive `ctest` themselves, so the CLAUDE.md
"struct-layout change must compile everywhere" contract is unchanged. Before
`shipyard pr`, run `pulp build --all` (and `pulp test --all` when you changed
anything with tests); a focused green run proves the affected set, not the
graph. `PULP_BUILD_FOCUS=0` disables focus for scripts that wrap the CLI.

## Configure the Linux and Windows Vellum SDK recipe

The Linux Vellum SDK configure uses the shared `release_vellum_sdk.sh`
recipe. The recipe also takes the Windows platforms, from Git Bash, but no
release leg calls it there: the Windows release still ships Pulp's own UI. List the platform in the source matrix and pin its SDK before
expecting an ON result. The configure replay runs the same recipe as the
release. Native loader checks run against the packed SDK.

## The arm64 release SDK build needs a clean checkout

`release-cli.yml` configures the darwin-arm64 SDK with
`PULP_GPU_AUDIO_RELEASE_SOURCE_STAMP=ON` when the source has that option (an
earlier stamp option does not count), so
`libpulp-gpu-audio.a` names the release commit. The stamp is taken during the
build. A changed tracked file, or an untracked file that git does not ignore,
makes it say `state=modified`. The CLI archive is therefore moved to
`$RUNNER_TEMP` while the SDK builds, and back afterwards for the later steps. A
new step before the SDK build must write outside the checkout or clean up. No
release check reads the stamp yet, and the macOS gate does not set the option.
Before a release only `test_release_cli_gpu_asset_coverage.py` covers this.

## GPU-audio proof targets are compiled, never run, by the macOS gate

`build-macos.yml`'s arm64 leg configures `PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=ON`,
so the full build compiles and links the GPU-audio hardware-evidence binaries
against the pinned Dawn. `build.yml`'s required arm64 gate builds in the Vellum
UI mode (`PULP_UI_FROM_VELLUM_IN_TREE=ON` and the Vellum integration options,
with the pinned Vellum SDK fetched and verified at configure). Which runners
build in the mode is not written in `build.yml`: its Configure step asks
`release_build_matrix.py --runner-ui-mode "$RUNNER_OS" "$RUNNER_ARCH"`, which
reads `ui_from_vellum_platforms` in `release_product_matrix.json`, the list
that also sets each release leg's mode. Both `darwin-arm64` and `darwin-x64`
are Vellum UI legs. Each must have a matching `pulp.lock` SDK entry. `darwin-x64`
is built on Apple Silicon, so any project a release step configures against that
SDK must set `CMAKE_OSX_ARCHITECTURES=x86_64`; the default, arm64, is refused by
the Vellum package. The step exports the answer as
`PULP_BUILD_UI_FROM_VELLUM` for the proof check below. A platform is ON only when
it is in that list and `pulp.lock` pins a Vellum SDK for it. Adding a platform to
the lock alone turns nothing on; list it once Pulp has been built in the mode
there. `tools/cmake/PulpVellumUiDefault.cmake` applies the same rule in CMake, and
`tools/scripts/test_vellum_ui_default.py` checks that the two agree. Do not reintroduce a
`RUNNER_ARCH` test for the mode; a runner OS or architecture with no release
platform fails the configure. The mode refuses
the proof, which binds GPU audio to Pulp's own Skia/Dawn while the mode's Dawn
is Vellum's provider library, so the gate configures it OFF and its allowlist
step expects no gpu-proof test at all, read from the build's own cache. Their ctest
registrations carry the `gpu-proof` label, which `tools/ci/ctest_gate_args.py`
excludes on every gate lane (the protected merge receipt's required selection
carries the same literal; so do `changed_surface_inventory.EXCLUDED_LABEL_REGEX`
and Shipyard's macOS test stage). The default-mode build in `build-macos.yml`
still configures the proof, and its step after configure compares `ctest -N -L
gpu-proof` with the reviewed allowlist `tools/ci/gpu_proof_tests.txt`, so a
dropped proof target cannot pass by absence and a new one is a reviewed diff.
The required arm64 gate in `build.yml` runs in the Vellum mode instead: it
requires exactly one `PULP_UI_FROM_VELLUM_IN_TREE=ON` and one
`PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF=OFF` cache record, requires `Vellum_DIR`
to be the pinned SDK the resolver verified, and expects an empty roster. Both
fail if the gate's own `-LE` selection contains a proof test: ctest adds a
required fixture's setup test even under `-LE`, so no ordinary test may require
a gpu-proof fixture. With the proof ON the gate selects exactly the tests it
selects with it OFF. `pulp_gpu_proof_begin()`/`pulp_gpu_proof_end()` bracket
each proof block, and `end` is a configure error outside the proof option.
Register proof binaries with `add_test`, never `pulp_add_test_suite` or
`catch_discover_tests`: discovered cases come from a `TEST_INCLUDE_FILES`
script after the build, so `end` cannot label them, the configure-time
allowlist check cannot see them, and they run in the gate. `end` is a
configure error when a proof block adds such a script.
Hardware receipts stay owner-run on m3.

## A2T structural evidence is produced only by the required macOS PR job

An A2T evidence PR targeting `Generous-Corp/pulp` `main` that adds or modifies the exact tracked
`evidence/receipt.json` gets
one additional fail-closed step in the native `macos` matrix child. The step
runs `tools/scripts/a2t_structural_verification_ci.py`, which executes the
reviewed offline verifier with bounded stdout/stderr and uploads one immutable
`a2t-structural-verification-<PR-head>` attestation. The attestation is
structural and nonterminal: it binds the protected target repository/ref,
execution-time `S`/`E`, Git blobs,
digests, command, workflow revision, run attempt, job key, step, and result.
Its closed producer contract is
`docs/validation/gpu-trace-overhead/a2t-structural-verifier-attestation-v1.schema.json`;
the issuer validates every output against it, and the adjacent `fixtures/`
golden is the stable cross-repository consumer example. The verifier runs in a
detached checkout whose live `HEAD` is exactly `S`; the tracked `E` receipt is
mounted as a separate sibling input. The schema, issuer, issuer schema
validator, verifier, and every verifier-loaded support module are bound to the
reviewed `S` snapshot and must be byte-identical at `E` before any such
dependency is loaded or executed.
Regenerate the golden only with
`python3 tools/scripts/a2t_structural_verification_ci.py --write-golden`; the
producer test requires byte-exact equality with that canonical output. Do not
hand-edit derived fields such as `workflow.semantics_sha256`.
It intentionally cannot claim the future protected merge, its own Actions
artifact ID/digest/size, the final job conclusion, or terminal acceptance.
The planning validator must recover and authenticate those later from GitHub.

The event-pinned base/head tree diff, not path existence, gates this work. An
unrelated PR that merely inherits a historical receipt skips it, including a
later tool-only change. A receipt add/modify on a PR runs and publishes; the
same change targeting `develop/**` or another repository verifies without
issuing or uploading protected-main attestation authority. The
same change in a merge group or protected-main push reruns structural
verification but cannot issue or upload PR attestation authority. An exact
event revision that cannot be hydrated, an ambiguous receipt diff, or a
receipt deletion fails closed. A receipt that is untracked, symlinked,
different from the PR-head blob, bound to a different schema/issuer/verifier,
dynamically loaded dependency, trace, or source,
or produces noncanonical verifier output fails the required check. Linux and
Windows remain advisory and do not produce this authority.

## A merge queue amplifies a broken base instead of catching it

### Duplicate PR heads are an admission smell

The Shipyard merge steward snapshots all open pull-request heads and runs
`tools/scripts/shipyard_duplicate_pr_heads.py` before cleanup planning. A
duplicate exact head identity means two open PRs are asking the queue to spend
validation capacity on the same source state; consolidate them before adding
more fixup commits. The check is read-only and diagnostic because a REST
snapshot has a time-of-check/time-of-use gap. Shipyard's atomic exact-head
handoff remains the merge-time authority, and malformed census data must stay
failed closed.

The merge queue's failure mode is not that it misses a break. It is that it
inherits one and repeats it. A batch validates `main` plus its entries, so a
break already on `main` fails every batch, ejects the innocent entries,
re-forms, and fails again. One observed cascade ran ten-plus consecutive
batches over seven hours with zero merges, each ~40 minutes, each reporting
against a batch name that was not the culprit.

Three facts make that possible, and all three are worth knowing before you
diagnose a stalled queue:

**An ordinary pull-request head does not run the full test suite.** The
`Test (non-Windows)` step runs the fast tier for ordinary heads, while an
armed head selected by `pr_suite == full` runs the full suite as a required
queue-admission signal. Tests also run in the merge queue, on push, and on
Shipyard's `workflow_dispatch`.

**`main`'s macOS health is the merge group's `macos` job, not a push run.**
The queue lands with the MERGE method, so the commit on `main` IS the
merge-group head: `ghapp api 'repos/Generous-Corp/pulp/actions/workflows/build.yml/runs?head_sha=<main-sha>&event=merge_group'`
finds the run that tested main's exact commit. Read its `macos` **job**, never
the run's conclusion. In a merge group the Linux matrix leg is job-level
`continue-on-error`, so a red Linux leg no longer turns the run's conclusion to
`failure`; its own check run still shows red. A merge-group run marked
`failure` therefore means a non-advisory job failed, but the run conclusion
still does not tell `macos` from the other jobs, and pull-request and push runs
keep folding the Linux leg into their conclusion. Over 2026-10-02 to 10-09, 343
of 726 merge-group runs read `failure` with only the Linux leg red; the rule
turns those to `success` and leaves all 48 runs with a red or cancelled `macos`
non-green (`tools/ci/test_build_matrix_contract.py` pins both directions).

**A cheap required check `cancelled` with no runner is starvation, not the PR.**
`drift-fast`, `Vellum trusted freeze` and `Enforce version & skill sync` run on
hosted `ubuntu-latest` unless their routing variable is set. On 2026-10-05 each
was cancelled about 15 minutes after creation with `runner_name` empty and zero
steps, and the queue ejected #9652, #9647 and #9662 for it. A required job that
did get a runner can also be cancelled at its `timeout-minutes`: on 2026-10-07
`drift-fast` spent 19.5 of its 20 minutes in a silent `apt-get update`, which
ejected #9846. The shared apt installer now bounds every attempt (apt's 30 s
connection timeout plus a wall-clock `timeout`) so a stalled mirror is retried
instead of spending the job. Read the job's `runner_name`, step count and the
step that was running before calling such a cancel a failure.

**Every queue job behind a required check has a time limit, and a full
checkout has one retry.** On 2026-12-27 and 2026-12-28 `Vellum freeze` and
`Vellum trusted freeze` hung in `actions/checkout` for 55 and 37 minutes, with
no limit to end them. A job limit alone ejects the pull request, as it did
#9846, so a full-history checkout stops after 5 minutes and runs once more. `QueueJobLimitTests`
in `tools/scripts/test_workflow_lint.py` finds the jobs from the required
contexts and fails without either. If one hangs elsewhere, cancel it and rerun
the failed jobs at once: the queue entry survived that on 2026-12-28.

**Every download needs a limit on silence, or its retries never start.** A
server that accepts a connection and then sends nothing holds curl, git and
CMake for as long as the job lasts. Give curl `--speed-limit 1 --speed-time 60`
beside its `--retry` flags, and give `file(DOWNLOAD)` or a `URL` dependency
`INACTIVITY_TIMEOUT 60`. Git dependencies get the limit from
`tools/cmake/PulpFetchContent.cmake`, and `tools/ci/net-retry.sh` sets it for
what it wraps. `tools/scripts/test_build_fetch_resilience.py` refuses a direct
CMake download, or a curl in the build job, without one.

A push-to-main run has no macOS leg at all (`resolve-provider` omits it; a
static test in `tools/scripts/test_fork_pr_runner_routing.py` pins that no
push-reachable job routes to a self-hosted runner). It used to carry one on the
legacy base selector, which the event-class pool never serves: that leg queued
for hours holding the `build-refs/heads/main` concurrency group
(`cancel-in-progress` is false for push), so 57 of 60 push runs were cancelled
while pending with zero jobs, and the Linux/Windows cache-save steps almost
never ran. Push runs now finish on hosted runners. Never put a self-hosted job
back on the push lane.

**A batch stops at its first failing test.** `merge_group` runs ctest with
`--stop-on-failure`; no other lane does. It composes with `--repeat
until-pass:2` rather than defeating it — ctest stops only once the retries are
exhausted, so a flake still self-heals — and under `-j8` the stop is bounded by
the parallel width, so a few extra tests finish. Do not read a batch's short
test list as the complete set of what is broken; a Shipyard `workflow_dispatch`
run of the fix reports every failure.

Both event-dependent ctest decisions live in `tools/ci/ctest_gate_args.py`,
tested by `ctest-gate-args-selftest`, which also asserts `build.yml` still
calls it.

## The Vellum suite lane is advisory until the flip

`vellum-suite-lane.yml` rebuilds the suites the in-tree Vellum mode retires
against an installed Vellum-mode SDK (`tools/scripts/vellum_suite_lane.py`).
It runs nightly and on changes to its inputs, on the isolated advisory macOS
runner, and is not a required check.

- **A red `account` step is a manifest problem, not a test failure.** Every
  retired Pulp-UI suite in `PulpVellumUiInTreeTests.cmake` needs exactly one
  disposition in `test/vellum-suite-lane/manifest.json`. A newly retired or
  un-retired suite changes that set, so update the manifest in the same PR.
  The step fails its job (no `continue-on-error`), and the
  `vellum-suite-lane-selftest` ctest runs the same check on the repository
  manifest. So a PR that makes a suite run in the mode must also delete its
  row, or the check reports it as a stale entry.
- **The lane builds Pulp's tests against the pinned Vellum, which is older than
  Pulp main.** A case that needs something newer stops the whole build, not one
  suite. Put it in `#ifndef <guard>` and add the guard with its header and
  declaration to `NEWER_API` in the lane script. The lane then leaves the case
  out, prints a `NOT RUN` line that names the suite, and runs it again with the
  first pin that has the declaration. Pulp's own builds never define the guard.
- **Retired entries come in three spellings:** `name|reason`,
  `name|reason:detail` and `name|reason|OPTION`, the last in force only when
  that option is on. A parser that misses one form reports the suites as stale.
- **It becomes a flip gate** once green, with `account --gate`, which refuses
  any suite still waiting.

## A red run names its own cause in the `ci-cause` annotation

Before you read a 10 MB job log, look for the run's `ci-cause` notice. The
advisory `ci-cause (advisory)` job in `build.yml` prints one `ci.cause/v1`
record per failed job. Each record gives the failing test, compile error,
runner failure or gate verdict, with a class and a confidence.

- **Low or `unknown` means unread, not innocent.** A `low` confidence, or a
  class of `unknown`, means the extractor could not name the cause. Read the
  log in that case.
- **Absent means it did not run.** If the notice is missing, the job may not
  have run at all; check its own log. It is advisory and never gates.
- **The extractor follows Pulp's Shipyard pin.** `tools/ci/ci_cause_notices.sh`
  reads the version from `tools/shipyard.toml` and the asset's SHA-256 from
  `tools/toolchain/shipyard.sha256`, so a Shipyard pin bump moves it too; never
  copy a version or hash into the script. A record's quality is that release's
  C2 extractor: a bare `shell-exit` or CMake `string` signature on a run
  pinned below the C2 v7 release (Shipyard v0.337.0) is a known gap of the
  old extractor, not a new failure mode.

## A green `macos` check can mean nothing ran

The required `macos` context is reported by more than one job: the macOS matrix
leg, which builds and tests, and bootstrap jobs that claim the name without
running anything — when no native input changed, or when a protected receipt is
reused. With `PULP_MACOS_PR_GATING` on, an unapproved pull-request head's own
macOS leg is green after only its configure-only contract lane (`deferred`
tier). A reused receipt produces a **three-step** green job (`Set up job`, the
bootstrap step, `Complete job`). In the checks list it is indistinguishable
from a real pass, and reasoning from one as evidence that the suite passed has
already cost hours of wrong conclusions.

Ask the run instead of the colour:

```bash
python3 tools/scripts/gate_suite_executed.py --run-id <run-id>
# executed | tier-only | built-but-untested | not-executed, with the step count
python3 tools/scripts/gate_suite_executed.py --run-id <run-id> --require-executed
# exits nonzero unless the full suite genuinely ran
```

`tier-only` is the normal pull-request head: the fast deterministic tier or the
affected-tests tier ran, and `Test (...)` was skipped. That is not the suite
(build.yml: the fast tier "is NOT test evidence for the merge", and the
affected tier can select nothing), so `--require-executed` refuses it.

Each bootstrap job also writes a banner into its own job summary saying no
build and no test step ran. A step count near three on a `macos` job is the
tell.

## `PULP_MACOS_PR_GATING=merge-queue`: macOS builds in the merge queue

With the variable set to exactly `merge-queue`, a native pull request into
`main` takes the contract lane (configure, `pr-fast` minus `needs-build`,
`pr-guard`, no build) and is green in minutes; its merge group's `macos` is
satisfied by a full run, a skip-safe result or a verified exact-tree receipt,
and a failure there ejects the pull request. A
pull request into another base, one that changes what a consumer tries from an
unmerged SDK (`UNMERGED_SDK_PATTERNS` in `tools/ci/macos_pr_lane.py`), or one
whose file list cannot be read keeps the full lane. A `.cmake` or
`CMakeLists.txt` edit alone does not: the merge group runs the installed-SDK
proof for it. For an SDK artifact from any other branch, dispatch `build.yml` on
it without `pr_number`; a `pr_number` dispatch publishes none.
Skip-safe, clean-merge and exact-tree receipt paths are unchanged. No
`macos-ci` label or full-lane dispatch is needed, and the approval workflows
below stay off because they act only on exactly `true`. A green PR-head
`macos` in this mode is not a build result: a compile break shows up as a
merge-group ejection. To build a head before it is queued, dispatch
`build.yml` on its branch with `pr_number`. Details: "macOS builds in the
merge queue" in `docs/guides/local-ci.md`.

## macOS PR CI runs after approval; the arming path labels approved heads

**Behind `PULP_MACOS_PR_GATING=true`, default off.** Unless the repository
variable is exactly `true`, label events do nothing and none of the rest of this
section applies: native pull requests choose their lane as before (the full
lane, subject to the skip-safe and clean-merge paths), or as the `merge-queue`
mode above says when it is set to that. Do not set it until
Shipyard #929 (queue-arm-guard refuses a head whose required `macos` check is
tier `deferred`) is merged AND verified live, by arming a deferred head and
seeing the refusal. Design, measurements,
decision-row coverage and rollback: "macOS on a pull request waits for
approval" in `docs/guides/local-ci.md`.

With gating on, a pull request's macOS leg (the job named `macos`) runs in one
of two lanes. `tools/ci/macos_pr_lane.py` picks it:

- **Contract lane**, on every head the fleet App has not approved: configure,
  the `pr-fast` tier minus `needs-build` members, and the `pr-guard` tier (the
  A2T acceptance and verifier selftests). There is no build. It takes about
  3.5 min, against a 23.4 min median for the full job. Its green carries a
  `shipyard-test-tier` annotation of `deferred`.
- **Full lane**, on a head the App labelled `macos-ci`: everything the PR head
  ran before, plus `pr-guard`. The App starts it by dispatching `build.yml`
  on the branch.

`merge_group`, `push` and dispatch are unchanged; the merge queue always runs
macOS.

- **Only `shipyard-local[bot]`'s `macos-ci` counts.** On `opened` or
  `reopened` the lane checks who last applied the label. To force the full
  lane, dispatch `build.yml` on the branch with `-f pr_number=<n>`.
- **A full-lane dispatch must set `pr_number`.** Without it a dispatch tests
  the bare branch head (a behind head fails freshness checks such as
  `agent-capability-manifest-check`), and its Linux leg waits forever for
  `Linux (x64) [local]`. With it the run is bound to the PR's head, resolves
  its merge commit once (parents: base, then head) and tests that sha in
  classify and every build leg, routes Linux to hosted like a PR run, and
  records
  `tested_ref`, `tested_sha` and `merged_base` (step outputs, the job summary,
  and the `Tested <ref> at <sha> onto <base>` step name).
- **`build.yml` does not listen for `labeled`.** A label event's run is a newer
  check suite with no `macos` check run, and the merge queue then refuses to
  enqueue with "Required status check "macos" is expected" although the
  earlier run's `macos` passed. Never add `labeled` to a workflow that owns a
  required context.
- **Approve first, then the full lane, then arm.** A reviewer may APPROVE
  before the full macOS run. The sweep labels the approved head, and arms only
  once the head's latest `macos` check run is a completed full-lane success
  (not `deferred`). An earlier arm is disabled at once by
  `macos-ci-arm-refusal.yml`, with a comment. It judges the PR's current head,
  read live, not the arm event's, and reads every page of that head's check
  runs; a head or listing it cannot read is a refusal. If the full lane fails,
  the PR needs a fix, and the fix is a new head, which needs a new verdict.
- **A push disarms and unlabels.** `macos-ci-label-reset.yml` disables
  auto-merge on `synchronize` (otherwise the new head's contract-lane green
  would merge it) and removes `macos-ci`. A queued PR leaves the queue on push
  anyway, and the fenced carrier's update-branch counts as a push. Re-arming
  needs a fresh verdict, the label, and a full-lane success. A PR armed (or
  queued) before approval fails its contract-lane `macos` ("armed before
  approval and a full macOS run"); remove auto-merge and get a trusted APPROVE.
  `macos-ci-deferred-disarm.yml` also disarms any PR still armed when a
  `deferred` run completes, and dequeues it if it is already queued.
- **The contract lane also runs the script tests the diff reaches**
  (`Test the scripts this pull request reaches`, `pr_head_affected_tests.py
  --configured-only`, no build, three minutes). The job's summary page names
  each test it left out. A failure marked `may already fail on main; check main
  first` could not be compared with the base: check it there before you edit.
- **A red contract lane is a real failure** of a pr-fast, pr-guard or script check.
  Fix it on the PR; it is exactly what would otherwise eject a batch. If the
  failing check needs a built target, add it to `PULP_PR_FAST_NEEDS_BUILD` in
  `test/cmake/pr_fast_tests.cmake`.
- **The App's dispatch must use the App's token.** A dispatch made with a
  workflow's `GITHUB_TOKEN` starts no workflow run.
- **`gate_suite_executed.py` reads both lanes as `tier-only`.** Use the
  `deferred` annotation, or the skipped `Build` step, to tell them apart.
- **Shipyard's arm guard reads the tier record, not annotations.**
  The publisher is off until Pulp names tiered checks: its job needs the
  repository variable `PULP_MACOS_TIER_RECORD` to be `on`.
  `macos-tier-record.yml` publishes a `shipyard-test-tier/macos` check run per
  completed same-repository Build and Test run, bound to that run and attempt.
  It is created with a dedicated App's token from the main-only `tier-record`
  environment, never GITHUB_TOKEN. The tier is the more conservative of the
  run (a `workflow_dispatch` by the fleet App of a head it had approved) and
  the `macos` job's step conclusions (`Build` skipped means `deferred`). A head with no counted
  record, or a `deferred` one, cannot be armed once `tiered_required_checks`
  is set.

## A clean merge of main takes the contract lane (row 31, shadow first)

Independent of `PULP_MACOS_PR_GATING`, and inert while it is `true` (every
`synchronize` head is then the contract lane already). A `synchronize` head that is exactly a
conflict-free merge of a base-branch commit into the previous head
(`github.event.before`), whose tree equals `git merge-tree --write-tree` of
those two parents, and whose previous head's newest `macos` check from this
repository's workflows (any event; a newer red is never skipped) is a
same-repository `build.yml` `pull_request` full-lane success (`Build`
succeeded, tier `fast` or `full`), runs only configure, `pr-fast` (minus
`needs-build`) and `pr-guard`, with tier `clean-merge`.
`tools/ci/clean_merge_lane.py` decides in the step `Decide the clean-merge lane
(pull request head)`.

- **Fail closed to the full lane.** Any unreadable input (shallow history, an
  API error, a missing check, a crash of the step) is `full`. No chaining: a
  previous green that was a contract or clean-merge lane is `full`. Never
  republish a previous head's conclusion; the lane runs on the head.
- **Mode.** `PULP_CLEAN_MERGE_LANE_MODE` is `shadow` when unset (annotate
  `would_take`, run the full lane), `enforce` takes the lane, `off` is the
  rollback. `clean_merge_lane.py report --since <date>` gives the enforcement
  figures; enforce only after 7 days or 50 `would_take` heads with zero
  `would_take` heads whose Build, affected tests or SDK proof failed.
- **A new build-fed step must read both lanes.** Every step the contract lane
  skips is conditioned on
  `matrix.lane != 'contract' && steps.clean_merge.outputs.lane != 'clean-merge'`,
  and `tools/scripts/test_build_workflow.py` (`CleanMergeLaneTest`) fails a
  step that reads `matrix.lane != 'contract'` without the second clause.
- **After enforcement the merge group is the control.** A clean-merge-lane
  green followed by a merge-group red in a test the full lane would have run
  sets the mode back to `shadow` until the input is found.

## The native-build decision on merge_group uses main, not base_sha

Opposite to the diff-scoped gates below, and on purpose. `classify` decides
whether a group's tree needs the native matrix, and a passing group lands every
entry ahead of it, so it diffs the whole batch: main's tip, reached by
`tools/scripts/resolve_classify_base.py` walking the first-parent chain down
from `merge_group.base_sha` to `merge_group.base_ref`. Diffing `base_sha`
itself (the previous speculative group when entries are queued ahead) let a
docs-only entry at the end of a batch report `native_build_required=false`
and carry a C++ entry that had failed its own group onto main. A chain the
resolver cannot walk prints `origin/main`, which every caller treats as "build".
The exact-generated-version-bump fast path and `protected-receipt-reuse` both
apply only when the group's first parent is that main tip; a stacked group
keeps the full matrix. If a merge group reports skip-safe, the
`[classify-base]` lines in the classify log name the base it diffed.

The merge-group HOLD check and the queue circuit breaker scan from that same
main tip. The "Resolve the merge group's main base" step runs the protected
copy of the resolver before any queue-entry code and classify reuses its
`base` output, so the three cannot disagree. Do not hand either check
`merge_group.base_sha`: from there a HOLD on an entry ahead in the batch is
never re-checked by the group that lands it. An unresolved base (`origin/main`)
fails the HOLD check and a live breaker closed. A group failing with "main's
tip could not be resolved" is that fallback: read the step's `merge-group base:`
line, then re-run classify or re-queue.

One deliberate exception narrows only `native_build_required`: the "Docs-only
entry delta (merge groups)" step skips the native build for a group whose OWN
entry (`base_sha..head_sha --no-renames`, classified by the protected base's
`classify_changes.py`) is `docs-only`. It is sound only under ALLGREEN, so the
step reads the rulesets live on every run and keeps the build unless exactly
one active `merge_queue` rule on the default branch says ALLGREEN, and it
skips only when `PULP_DOCS_ENTRY_DELTA` is exactly `enforce` (otherwise it
reports `would_skip`). Read its `docs-entry-delta` notice before assuming a
skip-safe group was misclassified. Never cache or remove the strategy read
(decision 11), never let it change another output, and never move the HOLD
check, breaker, A2T or bump path onto the entry delta. A new entry-delta rule
ships only when `reuse_policy_replay.py score` reads `docs_caused` 0 and
`unexplained` 0 for it, with exonerated groups at or below the window's
`macos` red rate. Its "exonerated" class is replay-only hindsight (the same
head landed green, or the failure recurs in other batches' non-docs groups),
never a reason to pass a live run.

## Diff-scoped gates on merge_group use the entry's own base

`Enforce version & skill sync` diffs against `merge_group.base_sha` on a queued
run, resolved by `tools/scripts/ci_diff_base.py`. It used to take
merge-base(origin/main, HEAD), which spans every entry ahead in the queue: a
`fix:` touching no versioned surface in one entry ejected the innocent entry
behind it, and the offender passed on whatever sat ahead of it. If an enforce
failure on a merge group names a commit that is not in the ejected PR, read the
`diff base:` line in the job log before touching the PR. Any new diff-scoped
gate added to a merge_group workflow should reuse the same resolver.

## `[train]` rollups are member-approved

The merge train's switch is on in `.shipyard/config.toml`; `mode = "rollup"`
permits only rollups whose members each have an exact counted approval and
whose replayed file tree and merge parents pass the guard. Each rollup lands
through the merge queue as a merge commit. `SHIPYARD_TRAIN=off` or a
`train.pause` file disables the train, and `shipyard rollup reconcile --apply`
is manual because Pulp has no merge steward.

## A HOLD on a queued head fails the merge group

On 2026-10-12/13 six pulp pull requests merged minutes after a `verdict: HOLD`
naming their merge head: each was armed before the HOLD, and review before arm
judges only the arm. Two layers stop that now. Shipyard's `verdict-hold-hook`
dequeues or disarms the exact head when the HOLD posts through `ghapp` (on
hosts that enable `hold-disarms`). Behind it, the merge-group classify job runs
`tools/ci/merge_group_hold_check.py`, which fails `macos` closed, before any VM,
when a queued pull request's latest trusted verdict on the head it lands is
HOLD. Its error annotation names the pull request, the HOLD's URL and the fix:
a new head plus the fleet App's APPROVE, or the App's APPROVE on that head if
the HOLD no longer applies, then re-queue. Only the fleet App's APPROVE (a
verdict posted through `ghapp`, whose author is a `Bot`) clears a HOLD here; a
human account's APPROVE, comment or review, never does, and neither does a
user account named `shipyard-local`. It fails closed: an "(unreadable)" error annotation
means it could not read the group (a commit on the chain, a missing token) or a
pull request's comments or reviews in full (a failed read, a GraphQL `errors`
answer, a list short of its `totalCount`), and that fails the group too. A
stalled queue is the deliberate lesser harm: re-run the group's classify job or
re-queue. A failed fetch of the base branch fails the same way; only a base
that does not carry the check yet passes, with a notice. A HOLD from the pull
request's own author counts; a HOLD from an OWNER, MEMBER or COLLABORATOR
counts too.

**An App APPROVE needs a signer.** Every agent posts verdicts as the same App,
so `.shipyard/config.toml` names who may sign one (`[auto_merge]
reviewer_signers = ["pulp-review", "infra-review2"]`): Shipyard's guards count
an App `verdict: APPROVE` only with a `reviewer: <name>` line naming one of
them, and never one `ghapp` stamped with an `unattributed` session. A reviewer
agent puts `reviewer: <its name>` on the line above the verdict. Adding a
reviewer means adding it to that list.

`reviewer_stamp_sessions = ["fleet-pass-reviewer-*"]` in the same table also
requires the APPROVE's `ghapp` session stamp (the session part, not the host
prefix) to match a glob, so only the scheduled standing pass approves; a HOLD
from any session still counts. A reviewer tab outside that pass needs its
session listed. The key only takes effect through the Shipyard commit pinned in
`.github/workflows/review-verdict.yml`, so keep that pin at a version that reads it.
The pin is Shipyard v0.514.0 (`acb0339c`): since v0.386.0 the commit status
is `pending` (`awaiting reviewer verdict for head <sha>`), not `failure`, while
a head only awaits its reviewer; `failure` means a counted HOLD or an
unreadable review. The check run itself stays red in both cases, so a pending
status is never a defect to fix and never something a push clears. Moving the
pin edits a workflow file (owner subset): open the PR unarmed with the
`scripts/review_verdict_status.py` + `scripts/ghapp_queue_arm_guard.py` diff
summarised against exact-head, stamp-session and self-approval behaviour.

**`carry_excluded_paths` replaces Shipyard's default; it does not add to it.**
The same `[auto_merge]` table lists the paths whose change stops an APPROVE
from carrying to a new head after a merge-only refresh. Shipyard's guard reads
the key as the whole list. Pulp's copy therefore restates Shipyard's
`DEFAULT_CARRY_EXCLUDED_PATHS` except `.shipyard/**`, which it narrows to the
policy files: `config.toml`, `ci-profiles/**` and `vm-image*.toml`. That keeps
a regenerated `changed-surface-families.toml` carrying. To add an exclusion,
append it to that list. When Shipyard's default changes, compare the two lists
again, or Pulp silently drops the new protection.

## The `review-verdict` check (not yet a required context)

`.github/workflows/review-verdict.yml` runs Shipyard's `review_verdict_status.py`
from a pinned Shipyard commit (never the pull request's code) and fails unless
the exact head is approved and not held, so once `review-verdict` is a required
check bound to GitHub Actions, GitHub itself refuses a held head, whoever armed
it. Reviews reach it through `review-verdict-trigger.yml` (a no-permission
workflow whose completion starts the poster via `workflow_run`). A comment or
review re-runs the head's own check, so an APPROVE or HOLD changes it without a
push. `review-verdict-merge-group.yml` reports the same context green for a
merge-queue entry (the synthetic merge commit no review can name; admission
already required the verdict), so making the check required cannot stall the
queue. Bump the pinned Shipyard `ref` only to a commit that still contains the
sticky-HOLD rule.

The poster job is named `review-verdict`, like the required context and the
job in Vellum, Shipyard and TartCI. Keep the job id and name equal to the
context: the merge steward matches a required check bound to GitHub Actions by
the check run's name, so renaming the job (as was done once, to
`post-review-verdict`) left every PR head with only the commit status and a
steward that matched only check runs reported
`required_never_ran:review-verdict` while GitHub showed the rule green. The
accepted cost: a comment- or `workflow_run`-triggered run can also show a
`review-verdict` check on main's commit. The merge-group job shares the name
too, because there the check run is the signal. A `push` to main touching the
three review-verdict workflows, or a manual `workflow_dispatch`, runs
`backfill-review-verdict`, which drives the same pinned script for every open
non-draft PR targeting main, so existing PRs get a current status without a
push. A refusal is a warning there, not a failed run.

## Dependabot PRs are adopted by the steward, never by bot identity

`[auto_merge] adopt_bot_authors = ["dependabot"]` in `.shipyard/config.toml`
keeps a Dependabot PR from sitting `shipyard:unmanaged` forever (a bot has no
`steward-handoff` receipt). Adoption is keyed on who opened the PR and admits a
head only when the exact-head `review-verdict` (required, bound to the App) is
`Approved` and every required check is green; on this repo's merge queue the
steward then enqueues it like any other PR. The list is read from the base ref,
so a PR cannot add itself, and it must never name a shared identity such as
`github-actions`. A human push onto a Dependabot branch stays adoptable, so the
reviewer's verdict for that exact head is the only guard.

## A failed batch's branch name is not the culprit

A merge_group batch is NAMED for one pull request but CONTAINS every entry
ahead of it. Blaming the name sends someone to fix an innocent branch while the
real break keeps failing every batch that forms.

```bash
python3 tools/scripts/queue_batch_attribute.py [<failed-merge-group-run-id>]
```

It maps each failing ctest to the pull request whose files own it. Below its
confidence threshold it prints `LIKELY PRE-EXISTING ON MAIN` and names nobody —
read that as "go ask the base health detector", never as "no culprit exists". A
batch whose macos gate never ran the suite yields nothing, which is the previous
section's problem wearing a different hat.

**When file ownership names nobody, ask the queue's history.** A change can
break a test it never names (an ABI size moved by a node header, a new test file
a tier audit has not heard of), and file scoring is blind to it. The queue is
not: over a few hours it runs many batches with overlapping memberships.

```bash
python3 tools/scripts/queue_batch_attribute.py --history [--since 24h] [--limit 60] [<run-id>]
```

For each failing test it names the entry whose presence EXACTLY separates the
failing batches from the green ones: in every failing batch, in no passing
batch, counting only the batches inside the span the entry was queued for (the
same test red on main hours earlier is a different episode, and each episode
names its own culprit). It names a culprit only from 2 or more failing batches,
and names nobody (`ambiguous`) while two entries have always travelled together.
The window is time-based (default 24 h, capped at `--limit` runs, and it says
when the cap cut it). Completed runs are cached per run under
`~/.cache/pulp/queue-history/` (`PULP_QUEUE_HISTORY_CACHE` overrides), so a
repeated pass reads only new runs; membership is recomputed every pass because
it depends on where main is now.

It judges every REQUIRED context, read from branch protection and rulesets
(never a hard-coded list): `macos` failures by ctest name, any other required
failure as `[<context>] <failing step>`. A red outside the required set (the
hosted Linux job, coverage, CodeQL) is listed as advisory and never counted:
the queue does not eject on it. Add `--pr <n>` to explain each of that PR's
`failed_checks` ejections from the exact group that caused it (the removal
event's `beforeCommit` is that group's head sha, so the run is found by
identity, not time). A group whose `build.yml` run shows only a Linux red did
not eject anyone; look for the entry's own group instead. A test no entry separates, failing at a low rate or rescued by a
retry, is reported as `flake`. Membership comes from each group's first-parent
chain down to its merge base with main; the `pr-N-<sha>` ref's sha is the
previous entry's group commit, so reading members from it sees only the last
entry. `base_poison_detector.py --name-fix-pr` carries the same finding as
`likely_culprits` (a PR to dequeue, never a fix to jump).

**Read logs from the RUN, never the job.** `ghapp api
repos/<o>/<r>/actions/jobs/<id>/logs` withholds any response carrying terminal
escape sequences and returns a short refusal instead of the log, so a reader
built on it sees an EMPTY failing-test list and reports "no ctest failure block"
on a run that failed four tests. The attributor reads the run-level zip
(`actions/runs/<id>/logs`), which is binary and passes through. The
machine-readable per-test record is the run's `ctest-logs-macos` artifact,
uploaded with `if: always()`, which is what the base health detector reads:

```bash
ghapp api repos/Generous-Corp/pulp/actions/runs/<run-id>/artifacts \
  --jq '.artifacts[]|select(.name=="ctest-logs-macos")|.id'
ghapp api repos/Generous-Corp/pulp/actions/artifacts/<id>/zip > /tmp/ctest.zip
unzip -p /tmp/ctest.zip Testing/Temporary/LastTestsFailed.log
```

The same module answers a second, narrower question for Shipyard. When
`queue-arm-guard` refuses a same-head re-enqueue after a `failed_checks`
ejection, it asks Pulp's declared attributor whether the ejecting batch
implicated the head at all:

```bash
python3 tools/scripts/queue_batch_attribute.py --certify \
  --repo Generous-Corp/pulp --pr <n> --run-id <ejecting-run-id>
```

It rules from the batch's **chain ancestry** first: the `pr-<N>-<parent>` ref
names the commit the entry was stacked on, so a green parent makes the head the
culprit, and a red parent that failed a superset of this batch's `macos` tests
makes it a neighbour (`other_pull_request`, naming the ancestor whose own parent
passed). Known flakes (`tools/scripts/queue_known_flakes.json`) are set aside
first, and a batch failing only those certifies as `infrastructure`. The
reading is under `chain.classification` (`culprit` / `neighbour` /
`known-flake` / `pre-existing-on-main` / `unknown`). Gotcha: a parent that
failed at `Build` never ran the tests, so it is looked through to the nearest
ancestor whose suite ran — comparing against its empty test set would make
every child look like a culprit. When the chain cannot rule, it falls back to
the per-step accounting, which certifies only on positive evidence, per failing
step and exhaustively, so most of those batches refuse — including every batch that failed with no ctest block,
because a link error is how a head most often breaks one. Do not read a refusal
as a bug in the attributor; read it as "nothing here rules this head out". The
full rule, and the two candidate signals rejected for certifying a guilty head,
are in [docs/guides/local-ci.md](../../../docs/guides/local-ci.md) under
"Letting an un-implicated head back into the queue".

Gotcha: the chain rule compares outcomes, not causes, so it reads a **network**
ejection as `culprit` when the parent passed on a host that could reach the
network (`--certify` returns `implicates_head: true` for #8678's pip relay 403
and #8911's cargo DNS failure). Pulp therefore also sets
`[queue.environment_requeue] enabled = true`: Shipyard allows ONE same-head
re-enqueue when every failing required step printed a network signature near its
first `##[error]`. Before pushing a no-op commit after an ejection, read
`shipyard landing --pr <n>`'s `ENVIRONMENT RE-ENQUEUE` block; `ALLOWED` means
`shipyard ship --pr <n>` on the same head. A second ejection of that head is
refused. See "One same-head retry after a network ejection" in the same guide.

Gotcha: `[auto_merge] flake_requeue = "shadow"` only records the same-head
re-enqueue the steward would make after a flake ejection; it never re-enqueues.
An ejected head still needs a new head (or an environment re-enqueue, above).
Do not switch it to `"apply"`: its corroboration is another merge group's
failure, which decisions-contract row 34 refuses, and the re-enqueue is a
row-14 retry. See "One flake re-enqueue when the same test ejected two pull
requests" in the same guide.

Gotcha: a pull request with every required check green can still stay out
of the queue. `[auto_merge] must_not_be_red` holds a head while a `Release
configure (<platform>)` job is red; the steward reports
`must_not_be_red:<job>`. Fix the configure or rerun the job. A malformed
list stops all enqueuing, and `tools/ci/test_release_configure_matrix.py`
checks its form and names.

## Is `main` itself broken? Ask the base health detector

```bash
python3 tools/ci/base_poison_detector.py --name-fix-pr
```

Read-only. It answers "is the base carrying the failure these batches keep
dying on?" and prints a one-line `base-poison-signal/v1` JSON annotation plus a
table. `.github/workflows/main-health-detector.yml` runs it after every
completed merge-group `Build and Test` run, green or red (`workflow_run`), on a
backstop schedule, and on demand, so every new tip gets a verdict; it draws no
macOS gate host and **reports only** — pausing a re-forming batch is Shipyard's
side.

**Do not rely on `schedule` for anything time-critical in this repo.** GitHub
throttles its crons to about one run every four hours whatever the expression
says (`*/30` workflows fired at 10:27, 15:15 and 19:12 on one day), which is
why the detector is event-triggered. When you need a read NOW, dispatch it:
`ghapp workflow run main-health-detector.yml`. A `workflow_run` workflow runs the
default branch's copy with base-repo permissions: never check out
`github.event.workflow_run.head_sha` in one, and keep its token read-only.

**Where main's evidence comes from without a build.** The merge group whose
head sha is main's tip (`source: head-sha`), judged on **every required
context** in `.shipyard/config.toml` `[governance] required_status_checks`,
gathered from the merge_group runs of every `[landability] workflows` entry
(build.yml jobs with steps, the other workflows' check runs by check suite, and
commit statuses) — never by a run conclusion and never by `macos` alone, and
read at any run status because a group lands as soon as its required checks
pass while advisory legs may still run. Judging `macos` alone is how a
fourteen-hour `drift-fast` red on 2026-09-29 read `healthy`, and why every
batch that failed `drift-fast` broke the streak (`batch_streak` 0). Failing
tests come from `ctest-logs-macos` for `macos` and from the RUN log zip for a
context with no artifact (`drift-fast`); never the per-job log endpoint, which
`ghapp` answers with a refusal. Replay read-only with `--tip-sha` + `--before`. If that run's gate is not evidence (a reused
receipt, still running), an earlier merge group that built the same tree is
used (`source: tree-identity`). No merge_group run for the tip (an admin or
direct push) is `unproven`. The signal carries `main_head_sha`, so a verdict
always names the tip it is about. Judging the run instead of the gate is what
made every tip read red while advisory Linux was failing.

| `status` | Means | Act on it? |
|---|---|---|
| `healthy` | every required context passed on main's tree and `macos` ran the suite | no |
| `unproven` | a required context is running/missing, or `macos` ran nothing; unmeasured | no |
| `suspected` | a streak of batches share a failure, or main failed naming no test | **hint only** |
| `poisoned` | main's own suite failed a test a streak of executed batches also failed | **yes** |

`safe_to_pause_queue` is true for `poisoned` and nothing else. It is the only
field to act on.

**Do not "improve" it with either of these two rules.** Both are measured
unsafe. (1) *Cross-batch corroboration*: batches with disjoint single-entry
memberships have failed with a byte-identical error at different bases while one
of those entries was genuinely broken, so a shared failure cannot distinguish a
red base from one entry breaking every batch it joins — that is why a streak
alone is only `suspected`. (2) *"No ctest block therefore infrastructure"*: a
compile or link error produces no ctest block either.

A `suspected` verdict with a named test is still the best starting point in a
cascade: attribute it with `queue_batch_attribute.py`, and check whether the
landing batch that produced main's current tree reused a receipt (three steps,
green, ran nothing) — if it did, main's tree has never been tested.

### Main is red: set the merge-queue circuit breaker while the fix lands

When a test fails on main itself, every group the queue forms inherits it and
burns a gate VM. The agent opening the fix sets the breaker with one call
(writing a repository variable needs repo admin, or an App token with
Variables write):

```bash
until=$(date -u -v+3H +%Y-%m-%dT%H:%M:%SZ)   # GNU: date -u -d '+3 hours' ...
ghapp api -X POST repos/Generous-Corp/pulp/actions/variables -f name=PULP_QUEUE_BREAKER \
  -f value="{\"test\":\"<ctest name>\",\"fix_pr\":<fix-pr>,\"until\":\"$until\"}"
# lift early, or after the fix lands if you set no fix_pr:
ghapp api -X DELETE repos/Generous-Corp/pulp/actions/variables/PULP_QUEUE_BREAKER
```

While it is live, classify fails every merge group (`queue-breaker` error
annotation, plus a comment on each pull request) that carries neither the fix
nor a `queue-unblock` label. Gotchas:
- Only reviewers and team-lead apply `queue-unblock`, and it counts only when
  the fleet App or a repo admin/maintainer applied it last. The name is exact
  and case-sensitive; tartci's queue tier reads the same string, so tell the
  tartci owner before renaming it.
- Set `fix_pr` to the base health detector's `candidate_fix_pr` (`shipyard
  base-health --repo Generous-Corp/pulp`, or the `base-poison-signal`
  artifact) when it names one, so the fix Shipyard would jump is the one the
  breaker admits; a different `fix_pr` leaves the jumped fix blocked.
- An `until` more than 3 h ahead is IGNORED, not clamped. Re-set it to extend.
- The breaker lifts by itself once `fix_pr` merges; with no `fix_pr` it holds
  until `until` or the delete.
- It fails open: a malformed value or an unreadable group proceeds with a
  notice. Read the classify log, not the absence of an error, to confirm it is
  live. `PULP_QUEUE_BREAKER_CONTROL` (same JSON) is judged report-only on every
  pull_request classify run, the positive control that the variable arrives.
- Shipyard's steward does not yet know about it and may re-arm ejected pull
  requests; each re-arm costs a classify run, not a VM.

### Main is red: land the fix first by jumping it to the head of the queue

When `base_poison_detector.py` says `poisoned`, or the same failing test name
appears in two or more consecutive merge-group `macos` jobs on different hosts,
every batch that forms behind the break will fail after a full gate and eject
innocent entries. Fixing the ejected PRs is wasted work. Land the fix instead,
ahead of everything else:

```bash
id=$(ghapp api repos/Generous-Corp/pulp/pulls/<fix-pr> --jq .node_id)
GHAPP_ALLOW_QUEUE_REMOVAL=1 GHAPP_QUEUE_REMOVAL_REASON=reorder-main-red-fix \
  ghapp api graphql -F id="$id" -f query='mutation($id:ID!){
  dequeuePullRequest(input:{id:$id}){mergeQueueEntry{id}}}'
GHAPP_ALLOW_REARM=1 ghapp api graphql -F id="$id" -f query='mutation($id:ID!){
  enqueuePullRequest(input:{pullRequestId:$id,jump:true}){mergeQueueEntry{position}}}'
```

The dequeue is only needed when the fix PR already sits in the queue; a PR not
yet queued goes straight to the enqueue. The jump is pre-approved for a PR whose
title or body names the failing test or the change being reverted. If no fix PR
exists, open the revert or the one-line fix and jump that. Record the PR, the
failing test, and how long main was red. Jumping anything else, or switching on
an automatic jump, is a maintainer decision.

`poisoned` also comes from main's PUSH run: when its Linux leg executed ctest
on main's tip and failed a test the batch streak shares (proof
`main-push-linux-failure+batch-streak`). That catches a test that passed when
its commit landed and fails on main afterwards, which the merge group on the
tip cannot see; a receipt-reuse green on that merge group used to leave such a
night `suspected`. `[base_health] auto_jump = "dry-run"` in
`.shipyard/config.toml` makes `shipyard base-health --act` record "would jump
PR #n" (host-local `<state>/base-health/jump-decisions.jsonl`) and nothing
else. Advice needs a decisive `candidate_fix_pr`, so a poisoned base with no
named fix records nothing; jump by hand as above.

**The pre-approval is narrow.** `GHAPP_ALLOW_QUEUE_REMOVAL=1` is pre-approved
only to dequeue the fix PR itself so it can be re-enqueued at the front, and only
while main is red. Every such call carries
`GHAPP_QUEUE_REMOVAL_REASON=reorder-main-red-fix`, which the queue-removal guard
logs. Every other use needs Daniel's explicit OK first: rebasing or refreshing a
queued PR, reordering or dequeuing any other PR, or making room ahead of the fix.

## `workflow-lint` runs in the merge queue; its scope is a list, not a `paths:` filter

`workflow-lint.yml` has no `paths:` filter on any trigger and runs on
`merge_group`. A `paths:` filter never applies to `merge_group`, and a required
check whose workflow is filtered out never reports, so the old shape could not
run in the queue (two PRs that each passed lint on their own heads landed a
combined tree that failed it on 2026-11-10) and could not be made required. The
`scope` job matches the change against `tools/ci/workflow_lint_paths.txt`
(compare API; unreadable diff or 300+ files runs everything) and the
`workflow-lint` aggregate job (`if: always()`) is the context to require.

- **Adding a suite input:** add its path to `tools/ci/workflow_lint_paths.txt`,
  not to the workflow. Tests that pinned paths in the workflow text now read
  that file. The native-build classifier treats this exact scope list as
  inert, just like the workflow's former path filter; naming a script in a
  lint filter does not execute it in the native gate. Keep actual native
  workflow and action references blocking.
- **Bumping the pinned actionlint action:** the `raven-actions/actionlint` SHA
  is asserted verbatim by `test_actionlint_step_keeps_core_actionlint_enabled`
  in `tools/scripts/test_workflow_lint.py`. Change both together, or the bump
  fails workflow-lint.
- **Adding a suite job:** give it `needs: scope` plus
  `if: needs.scope.outputs.run == 'true'`, add it to the aggregate's `needs`,
  and pass its result as a `--job name=result` to `workflow_lint_scope.py
  verdict`. `tools/ci/test_workflow_lint_scope.py` fails otherwise.
- **The merge-group flake gate runs from the queue base.** build.yml extracts
  `tools/ci`, `tools/scripts` and `.shipyard/config.toml` from
  `merge_group.base_sha` and runs
  `flake_exoneration.py gate` from that copy, so a queued PR cannot loosen the
  rule that judges its own group. Anything the gate reads relative to its own
  file must be in that pathspec: without `.shipyard/config.toml`,
  `base_poison_detector.required_contexts()` silently falls back to `macos`
  alone. The step text itself still comes from the group's build.yml, which
  review has to catch.

## A cancelled `workflow-lint` job: read the step timings before raising the timeout

The lint job's 10-minute `timeout-minutes` cancels the job (conclusion
`cancelled`, later steps `skipped`), so the step that happened to be running
looks guilty. It was not: the release-pipeline step needs ~75s and
`test_generated_version_bump_check.py` needs 350-460s. Read per-step durations
(`ghapp api repos/<o>/<r>/actions/runs/<id>/jobs`, `steps[].started_at` and
`completed_at`) from a green run beside the cancelled one before choosing a
fix. That suite now runs as its own `generated-version-bump-contract` job.

## The `rmlui-native` lane builds its own Vellum SDK

`.github/workflows/rmlui-native.yml` is advisory and path-filtered. The RmlUi
native adapter only exists with `PULP_ENABLE_RMLUI_ADAPTER=ON` and an installed
`VellumRmlUiNative` package, and Vellum publishes no rmlui SDK artifact, so the
lane builds Vellum's `rmlui/` project (`tools/ci/rmlui_native_lane.sh sdk`) at
the commit `vellum-rmlui-sdk` pins in `tools/deps/manifest.json`, cached by that
commit. To move the pin, change the manifest entry (commit, `version`) and the
`DEPENDENCIES.md` row together, then run the lane by hand first. The test step
fails on an absent program, a failing case, or any skipped case (skips exit 0
under Catch2, and three cases need no device, so a Metal-less runner must fail
through `PULP_REQUIRE_METAL`; the `negative-control` step proves it). It runs on
the hosted fallback through `resolve_advisory_macos_runner.py`; whether that
runner has a Metal device is unverified. Never point it at a `pulp-build*` pool.

## Wait on a blocking waiter, not a poll loop

For an unattended pull request, use `shipyard wait pr <PR> --state merged`
with an explicit timeout. This uses Shipyard's single authoritative PR watch
ledger and can run from any fleet host. Never wrap `gh pr view` or `gh pr
checks` in a polling loop.

A wait on CI or a PR belongs in one blocking call: `shipyard wait run|job|pr|release`,
`shipyard ship --pr <n>` (merges on green), or a background command that exits
when the condition holds. A loop that reads the same state every few seconds
costs an agent turn per read and changes nothing: in one week of agent sessions
on one host, poll turns were a fifth of all tool calls.

A queued or in-progress required check is never "blocked". The fleet has a fixed
number of macOS VM slots (2 per Mac), so a required `macos` job can sit queued for
capacity for an hour or more; that is normal. Run one background
`shipyard wait pr <n> --state actionable --timeout 3600 --json`, then take the next
independent item or hand off. Do not mark the goal blocked or stop. Call a PR
blocked only when `shipyard wait` returns a `next_action` that needs someone else.

## One push per fix round: read the head's `macos` job before pushing

`build.yml` cancels a PR's older `pull_request` run when a new head arrives
(`cancel-in-progress` on `build-refs/pull/N/merge`). A `workflow_dispatch` run
groups on the branch ref instead, so a push does not cancel it. What a push
costs therefore depends on the state of the current head's `macos` job, not on
how soon you push:

| `macos` job on the current head | What a new push costs | Do |
|---|---|---|
| none yet (resolve-provider/classify still running, or no run will start, e.g. a conflicting PR has no merge ref) | Nothing | Push now if you have the whole fix; do not wait for a run that may never start |
| `queued` (no runner yet) | No runner time; at most a VM tartci had started booting for it | Push now if you have the whole fix |
| `in_progress`, head already known bad: `drift-fast` red, a HOLD at this head, or DIRTY | The minutes it has run; the rest is saved | Push the fix now |
| `in_progress`, anything else (including a red `Enforce version & skill sync` alone) | The minutes it has run, plus the macOS failures it would have shown you | Finish the round, wait for the result, then push once |
| `completed` (green or red) | Nothing extra | Push once, with everything |

`drift-fast` counts as known bad because it runs the same drift tests as the
macOS fast deterministic tier, so a running `macos` job on that head mostly
repeats it. A version-skill red says nothing about the build or the tests, so
the running job still carries signal you would otherwise wait another round for.

A native `macos` job only starts on a head whose cheap required checks did not
fail first: `build.yml`'s `cheap-first` job holds the native matrix until
`drift-fast` and `Enforce version & skill sync` report, and on a red one
`macos-cheap-first-blocked` reports a red `macos` that names it instead of
starting a gate VM. The skip-safe `macos` aliases never wait for the gate. So a head whose cheap check is red usually has no `in_progress` native job
at all, and a version-skill red now costs you that head's macOS result: fix the
bump first. After re-running a flaky cheap check to green, re-run the Build
run's failed jobs. Mechanism, fail-open rules and the measured latency:
`docs/guides/local-ci.md`, "Cheap checks run first".

Read the newest `macos` run in one call. A commit can carry several (re-runs,
an older cancelled run, a `workflow_dispatch` full-lane run); on a head that
needs no native build the alias job named `macos` is the one returned, and it
finishes in seconds:

```bash
ghapp api "repos/Generous-Corp/pulp/commits/<head-sha>/check-runs?check_name=macos" \
  --jq '.check_runs | sort_by(.started_at) | last | "\(.status) \(.started_at)"'
```

Fold everything for the round into that one push: the fix, its test and,
when the PR is DIRTY, the merge of its base. Two pushes in one round pay for a
second gate run, and the queue wait, which is often longer than the run, starts
again. Over one week of Pulp PR heads, about two thirds of cancelled `macos`
runs were cancelled while still queued. The runs cancelled after starting had
been running for about 11 minutes (median), and over half of that time was on
heads superseded by a merge of `main` pushed separately from the fix.

A check-run's `startedAt` on a job cancelled while queued equals its creation
time, so its "duration" is queue wait, not runner time. Measure the VM time a
cancelled job held from its job record (`runner_name` set, first to last step),
never from the check run alone.

## Reporting PR state: quote the checks, never characterize them

- **Ground every status claim.** When you report a PR's state, quote the
  required-check state from `shipyard landing --pr <n>` (its verdict line where
  it prints one) or from the head's `statusCheckRollup`, read at the time of the
  claim and naming the head SHA. "Nothing red" or "still running" without that
  read is a guess.
- **Red is a code signal until proven otherwise.** Do not call a failure a
  flake, infra, "not a code failure", or "still in progress" while any required
  check is red on the current head, or when the same test failed on an earlier
  head or merge group of the PR. A repeat on two heads is a code signal. Exonerate
  only with evidence: the test failing on `main` itself, or batch attribution
  naming another PR.
- **An armed or queued PR is rebased by the queue.** Do not rebase it, merge
  `main` into it, or `update-branch` it by hand: moving the head cancels the
  running `macos` gate and the queue tests on top of `main` anyway. Enqueue it
  as it is with `shipyard ship --pr <n>`. Refresh only for a real conflict or a
  failing required check (see "Do not refresh a `BEHIND` PR" below); the
  pre-push hook prints a hint when a push only re-bases an armed PR.
- **The pre-push hook refuses a push under someone else's live claim.** Its
  last step, on every allowed path (including `PULP_SKIP_PREPUSH`), reads
  every updated branch's open PRs in the actual push destination and their full
  comment history, with pagination,
  and refuses while another actor's `repair-claim:` is
  live. Named releases remove only that ID (single-label and slash-separated
  IDs use the same grammar); only a bare release clears all claims. An
  unreadable expiry remains live until released or corrected. A whitespace-separated
  explanation after a valid UTC timestamp does not extend its expiry; malformed
  timestamp tokens still count as live. Claim with `shipyard claim post --pr
  <n> --owner <id> --until 2h` from the worktree you push from: it posts the
  claim and records that comment in the worktree's own git config, and the hook
  then counts that one claim as yours (same id, same comment, still live, not
  released or taken; another worktree's record never counts). `shipyard claim
  release --pr <n>` ends it. `repair-claim-taken: <new> from <old>` moves a
  claim to its new owner. The fleet runner's `SHIPYARD_CLAIM_OWNER` (or
  `PULP_REPAIR_CLAIM_ID`) still names an own claim by id. A failed read warns and
  allows. With `PULP_AGENT_OWNER` set, it also refuses a push from an active
  worktree whose lineage owner is someone else
  (`worktree_lineage.sh assert-owner`). Edit only worktrees you created, and
  run review subagents read-only so they return a patch.
- **A diff-coverage heartbeat is a build, not a hang.** If the work is already
  validated, stop and re-push with `PULP_SKIP_DIFF_COVER=1`. Never pipe
  `git push`, `shipyard pr`, or `shipyard ship` through `tail`/`head`: the pipe
  hides the heartbeat until exit and replaces the command's exit status with the
  filter's.

## Current required-macOS truth (read before older incident notes)

Pulp's required PR and merge-queue macOS checks use the local M1/M3/M5 Tart
JIT pool. `build.yml` replaces the legacy base selector with exactly one
event-class-v2 label: `pulp-build-pr-head` for PR validation or
`pulp-build-merge-group` for merge groups. All three checked-in host profiles
can serve both classes; merge groups derive lease priority 110 and PR heads
derive 100. Do not reserve a host permanently for either class and do not set a
fixed profile-wide lease priority, because that disables class-derived
priority and can strand usable reserved capacity.
M1 is a deliberate delayed fallback and waits 10 minutes before taking Pulp
work; that affects latency, not its ability to serve either required class.

**One gate name means one configuration.** The `macos` job publishes the
required context on pull requests, Shipyard `workflow_dispatch` runs, and merge
groups alike, so it assembles its CMake arguments once and no `github.event_name`
branch may append to them. `workflow_dispatch` used to add
`-DPULP_ENABLE_GPU=OFF`, which is how a *weaker* build came to post under the
required gate's name on Shipyard's own PR-validation path: `PULP_TEXT_SHAPING`
follows `PULP_ENABLE_GPU`, Skia goes with it, `render_to_rgba` returns an empty
buffer and `resolved_face_identity` returns an empty string, so capture- and
font-dependent view tests fail for the configuration rather than for the diff.
The tell is the test count: a GPU-off `macos` run reports roughly 19,859 tests
where a `pull_request` run reports about 20,991. When that gate is red and the
diff cannot reach the named tests, compare the totals before debugging the diff.
`tools/scripts/test_workflow_build_dirs.py` pins the single assembly line and
asserts no `cmake_args+=` append exists.

**Every workflow that configures Pulp names its UI mode.** Pass
`-DPULP_UI_FROM_VELLUM_IN_TREE=ON` or `OFF` in each `cmake -S .`. A configure
that leaves it out takes the source default, so changing that default for a
platform would silently change what the job builds and tests. Use `OFF` for a job
that builds or tests Pulp's own UI code, and for one that turns on
`PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF`, which the Vellum mode refuses.
`WorkflowUiModeTests` in the same test file fails and names the configure that
leaves it out.

JIT runners exist in GitHub only while claiming a job, so an empty runner list
is healthy-idle as well as dead. Conversely, an organization-visible idle
runner is not proof that Pulp can assign it. Prove service with queue age,
healthy host supervisors, repository-visible registration, exact
job-to-runner assignment, and lease/VM reclamation. A checked-in profile says
what a host *can* serve, not whether its Pulp pool is enabled now; re-check M1,
M3, and M5 live rather than carrying an incident snapshot forward.

The names `pulp-gate-fast`, "local M1s", persistent Studio runners, and
busy-count overflow below describe superseded implementations or historical
incidents unless a section explicitly says otherwise. They are not the current
required-gate topology. The authoritative declarative surface is
`tools/scripts/runner_topology.json`; reconcile it with live variables using
`python3 tools/scripts/runner_topology_check.py --mode=report`.
The same checker accepts read-only `--fleet-profile`, `--fleet-receipt`, and
`--fleet-source-manifest` fixtures. Use them to prove that a TartCI source
profile serves both classes, the loaded receipt binds its exact digest, and the
private desired-fleet manifest agrees. Keep Pulp labels and host declarations in
those repo/private inputs, not generic Shipyard or TartCI code.

The canonical `.github/workflows/build.yml` `Build and Test` pull-request run
is excluded from broad stale-run and superseded-run janitors. Its narrow
old-predecessor/current-zero-job concurrency wedge is owned by Shipyard's
default-off, receipt-fenced recovery command. A generic age sweep or shell
cleanup must fail closed on a missing workflow path and must never cancel that
path; otherwise two cancellation actuators can race and make restart evidence
ambiguous. This exclusion does not authorize recovery by itself—the dedicated
Shipyard invocation remains separately enabled only after its pinned release,
receipt namespace protection, and canary are in place. Pulp pins the bounded
primitive since Shipyard v0.143.0; the pin supplies the command but does not turn
on apply mode. The protected-main worker must stay repository-serialized,
perform a dry run first, and prove one live exact-head canary before scheduled
activation.

## The control-shipping scanner reads raw bytes: two CMake quirks it depends on

`tools/cmake/check_control_shipping_artifact.cmake` reads each linked image
with `file(READ)` and searches the bytes with `string(FIND)`. Two CMake
behaviours make that correct only as written:

- **NUL truncation.** Several CMake paths stop a value at its first NUL byte,
  measured on CMake 4.3 and 3.24.3: `${var}` in a `-P` script with no
  `cmake_minimum_required` on 3.x (old CMP0053 rules), `set(... PARENT_SCOPE)`
  on every version (a 44 MB image returned from a function arrived as 5 bytes
  while the function's own length check passed), and `string(REPLACE)` /
  `string(REGEX)` on every version. `string(LENGTH)` and `string(FIND)` see
  the whole value. Truncation fails OPEN for the forbidden-marker checks. So
  the scanner pins `cmake_minimum_required(VERSION 3.24)`, reads with a macro
  (the bytes land in the caller's scope), touches the bytes only with LENGTH
  and FIND, fails closed when the read is shorter than half the file, and has
  `_pulp_binary_contains` re-check the searched length against the recorded
  `<var>_length`. Never remove any of these; a test host on 4.x cannot catch
  the 3.x case by itself.
- **CRLF folding.** `file(READ)` turns each CRLF pair into LF, so the value is
  shorter than the file by the number of folded pairs, at most half of it.
  Markers contain no CR or LF, so the fold cannot hide or create one.

The matrix test carries a NUL-before-marker and a CRLF-before-marker leak, and
`_pulp_binary_contains` refuses markers that are under 14 bytes, contain
whitespace or contain `;` (`-DPULP_CONTROL_MARKER_SELFTEST=<marker>` exercises
the refusal).

## Local gates require Python 3.11 or newer with the declared modules

`gates.sh` and `.githooks/pre-push` honor `PYTHON` when it meets the Python
version floor and imports every module in
`tools/scripts/gate_python_requirements.txt`. An unsuitable override prints a
warning. The selector then tries the gates venv before falling back to PATH
and other system candidates. If every candidate lacks a dependency, the
probe names the interpreter and missing modules before the checkers run.

Run `tools/scripts/gates.sh --bootstrap origin/main` to install the declared
dependencies in `~/.local/share/pulp/gates-python`. Set
`PULP_GATES_PYTHON_VENV` to use another venv location. Keep source-only
selftests on the standard library so they can run in CI without this venv.
Bootstrap also tries the original `PYTHON` command or path as its venv base:
an override can meet the version floor while still needing the declared modules.
Do not replace that override with the picker's fallback before bootstrap runs.

## Off-gate reports are grouped by lane and ref

`offgate-report.yml` keys its concurrency group on both. A group keeps one
pending run, so grouped by lane alone a pull request's report, which writes
nothing, could cancel main's.

## A green coverage job can hold failing Python tests

The Python pass in `coverage.yml` is `continue-on-error`, so read its log for
`=== FAIL:` rather than the job's colour. A test that only means something on
macOS goes in `MACOS_ONLY_TESTS` in `run_python_coverage.py`, with the reason.
This pass runs on Linux only, so register such a file with CTest under
`if(APPLE)` or it runs nowhere.
A new module under `core/` needs a tier in `ci/coverage-targets.yaml`.

## Images from a failed `--fail-below` import

The test's temporary directory is deleted with the job, so the case copies it to
`build/test/fail-below-artifacts/` on failure and `build.yml` uploads that with
`ctest-logs-<key>`.

## Every test file must run somewhere

`unregistered-tests-check` fails when a tracked `tools/**/test_*.py` is invoked by
no configured ctest (an `entry` in `test/ctest_script_inputs/`), no
source-selftest, and no workflow or CMake file (comments excluded; a directory
handed whole to pytest or discover counts). A file nothing runs passes forever:
its assertions never execute, and a local break-confirm is its only evidence.
Files that predated the check are in `tools/scripts/unregistered_tests_baseline.json`,
which only shrinks: registering or deleting one fails the check until its row is
removed. Register a new test file in the same PR that adds it.

### A C++ test source no CMake file names, and an edit under `external/` no patch explains

`tools/scripts/dead_test_guard.py` is the C++ counterpart: it fails when a `.cpp`
under `test/` (or `core/<module>/test(s)/`) is named by no CMake file, so a test
that was never added to a target cannot sit in the tree looking like coverage.
It reads CMake text, not the configured graph, so a source registered through a
`foreach` that computes the file name is listed with a reason in
`tools/scripts/dead_test_guard.json`; a stale entry fails too. When it flags a
file, register it (`pulp_add_test_suite(pulp-test-<name>` derives
`test_<name>.cpp`) or delete it and say why in the commit.

`tools/deps/check_patches.py` reads `tools/deps/patches.json`, copies the touched
vendored files to scratch, reverse-applies the patch series last to first, and
requires the result to match the recorded upstream hash. A local fix to a file
under `external/` therefore needs a patch under `tools/deps/patches/<name>/` and a
manifest entry in the same change. `--verify-upstream` re-downloads each file at
its upstream commit to prove the recorded hash. `tools/scripts/examples_index_guard.py`
keeps `examples/README.md` listing every `examples/` directory once. All three run
in `gates.sh` and in the source-selftest suites.

### An X11 case that skips on the Linux leg did not run

The Linux build job has no display, so an X11 test that opens one with
`XOpenDisplay(nullptr)` either skips or, written as `WARN(); return;`, passes
having asserted nothing. The Linux job installs `xvfb`, and where `xvfb-run` is
found at configure time `pulp-test-plugin-view-host-factory` runs every case
through `xvfb-run -a` (the target's `CROSSCOMPILING_EMULATOR`, which Pulp's
Catch discovery passes to each generated test), under `RESOURCE_LOCK pulp_xvfb`
(`-a` races when several start at once) and a 120 s timeout. Those cases also
get `PULP_TEST_REQUIRE_X11_DISPLAY=1`, so a missing display there fails instead
of skipping. A new X11 suite needs the same wiring, or its skip is the only
evidence it has. A case that holds a server grab must do nothing that waits on
the server: the Linux plug-in host builds GPU surfaces regardless of
`Options::use_gpu`, and they make X round trips on resize and paint, so such a
case sets `PULP_TEST_X11_HOST_CPU_ONLY=1` and stays unattached.

`pulp-test-editor-formats-x11` never skips: with no display it fails, with or
without a variable. Linux builds with Vellum's UI add it when CLAP, VST3
and the Xtst development files are available. The dedicated `x11-editor-gate.yml`
workflow requires the target on x64 and ARM64. A green Linux job of `build.yml` says
nothing about it. It is not a required check: read its run on main (lane
`x11-plugin-editor` in `tools/ci/offgate-lanes.json`), where a red run opens a
PARKED/linux issue. The gate names each case in `tools/ci/x11_editor_cases.py` and
fails when one is missing, skipped or disabled, so a new or renamed `TEST_CASE`
in `test/test_editor_formats_x11.cpp` has to be added there. Its editors draw on
Mesa's software Vulkan driver (`mesa-vulkan-drivers`, `libvulkan1`); without it
every case fails at the first picture.
A test that opens a real window must not use `EditorEnvironment`, which sets
`DISPLAY` to a placeholder.

## A stacked bump group takes the fast path only under a live ALLGREEN ruleset

A merge group that carries one earlier queue entry ahead of the bump may take the bump fast path only when the ALLGREEN ruleset is live, the earlier entry's head has its own independent build merge-group run, and the verifier loaded from protected main reproduces the cumulative tree. Stacked entries never use the allowlist fallback and never supply their own verifier code. Every `classify` exit leaves a `bump-fast-path` notice, and `bump_fastpath_report.py` counts stacked refusals separately.

### A parked Linux test is an expiring record, not a permanent skip

`LINUX_TEST_QUARANTINES` in `tools/ci/ctest_gate_args.py` lists the Linux-only tests excluded from the ctest gate, each with a record and an expiry date. The exclusion is an anchored name match and applies to the Linux runner only. Once a record expires, the gate step fails with the test name and record, so the test must be fixed or the record renewed on purpose.

## CTest cost data is restored from trusted runs only

`build.yml` uploads `CTestCostData.txt` as `ctest-cost-data-<key>` after a
successful merge_group or main-push test run, and restores it before the test
step on those same events through `tools/ci/ctest_cost_data.py`. The restore
step holds a token, so it runs the copy of that script from the protected base
(`git show` of the merge group's base, or main itself on a main push) and never
the checked-out tree; CodeQL's `actions/cache-poisoning/poisonable-step` flags
any token-bearing step that runs a repo script from the checkout. Pull request
runs never supply or consume it, so a fork cannot seed the ordering CTest uses
for `--parallel`. Both steps are `continue-on-error`: a missing or invalid
artifact costs only scheduling quality, never a result.

## Runner timing metrics

When asked whether Pulp's local runners are fast, stuck, regressing, or worth
monitoring, query Shipyard's metrics surface before guessing. Pulp does not
mirror these records into `pulp` CLI or `pulp-mcp`; Shipyard is the metrics
store and tartci is an optional VM runtime emitter.

This metrics surface requires a Shipyard build that includes the
`shipyard metrics` subcommand, which every pin since `v0.83.0` provides, so the
pinned binary in `tools/shipyard.toml` is sufficient. Those pins also make
formal GitHub stacks fail closed at every Shipyard merge-queue mutation
boundary, including `shipyard runner steward`; use the native `gh stack`
lifecycle for an explicit pilot rather than routing stack members through the
unstacked enqueue path.

`shipyard metrics gate-cost --since 7d` needs no flags in a Pulp checkout:
`.shipyard/config.toml [metrics.gate_cost]` names the repo, `build.yml` and the
`macos` gate. Quote that command, not a hand-typed flag set, so two gate-cost
numbers are comparable.

Use these commands as the normal agent loop:

```bash
shipyard metrics import github --repo Generous-Corp/pulp --limit 50 --json
tartci runtime export --repo Generous-Corp/pulp --since-days 14 \
  | shipyard metrics import tartci --json
shipyard metrics summary --project pulp --json
shipyard metrics watch --project pulp --since 14d --json
shipyard metrics advise --project pulp --json
```

Read `watch` as a triage signal, not as a hard failure. `insufficient_samples`
means the lane does not have enough history yet; drift, failure-rate, or slowest
findings are the useful prompts to inspect runner logs, VM boot behavior, cache
state, or GitHub queue time. If tartci is not installed for a repo, skip the
`tartci runtime export` import and still use the GitHub import plus Shipyard
summary/watch commands.

> **If a PR's required `macos` check has been queued >30 min** or the
> repo's PRs are all in `mergeable_state=blocked` with no movement,
> jump to **"Self-hosted runner ops"** near the end of this file.
> One-shot recovery of a queued run is `shipyard rescue <PR>` (Shipyard
> v0.53.0+) (until Shipyard's rescue re-runs `pull_request` runs, it dispatches a branch-tip `workflow_dispatch` replacement, which is the wrong proof for a required check under strict protection; for a required `pull_request` run, `ghapp run cancel <run>` if it is still running, then `ghapp run rerun <run> --failed`).
> Continuous prevention is `shipyard runner watch --kill-hung-workers`
> (v0.54.0+). Keep Shipyard itself current with `shipyard update`
> (v0.55.0+; Pulp currently pins v0.56.2+). All three replace the
> legacy `planning/scripts/runner-watchdog.sh --fix` workflow, which is
> now an anti-pattern (cancels queued runs but registers `failure` on
> required checks).

## The local mac lane builds with Ninja so its reuse record is usable

The macOS lane writes a reuse record every run (`reuse_record = true`,
`tools/ci/lane_reuse_record.py`; see docs/guides/local-ci.md). The record's
per-object dependencies come from Ninja's `.ninja_deps`; the Makefiles
generator keeps nothing equivalent, so a Makefiles lane records
"object deps unavailable" and every executable reads as unrecorded, which
reuses nothing. Before the pin, 27 of 30 lane build directories on m3 were
Makefiles because the configure passed no `-G` and the daemon's environment
decided. `tools/ci/require_build_generator.sh build Ninja` runs before the
configure and removes a directory on another generator (CMake will not switch
in place), so the first lane run on an old worktree is a cold build. A record
that failed to write never changes the lane's verdict; read the run log's last
`=== reuse-record: ... ===` line to know whether one exists.

### Report-only work belongs outside the required `macos` job

The `macos` check concludes when its job ends, so `continue-on-error` or
moving a report-only step later saves no time: only taking it out of the job
does. A shadow that needs only API reads and a small uploaded input goes to
an advisory hosted job that `needs: build` (`flake-exoneration-shadow`,
`test-receipts-shadow`); what reads the build tree stays. Never add a file to
the `test-receipts-macos` artifact: its readers refuse any archive that holds
more than `test-receipts.json`, so the measurement travels as
`test-receipts-eval-macos`. A pull-request head measurement travels as
`test-receipts-eval-macos-pr` and is read only for the same PR, run id and
repository (never a fork), after the run record is checked and with the decoded size capped;
only runs of the full macOS CTest step produce one; it never becomes a trusted receipt. Editing `tools/ci/test_receipts_shadow.py`
changes its policy digest, so every receipt key rotates once and
`would_skip` reads near zero until new receipts accrue.

### Keyed shadow runs: three things that silently break every derivation

`[targets.mac.changed_surface_selection.executable_reuse]` makes Shipyard copy
`derivation_paths` from the protected base into a bare directory and run the
key code there with `python3 -I`. Four mistakes do not error at configure
time; they make every keyed run fail to derive or every re-derivation refuse:

- **`derivation_paths` is exactly the key code's import closure plus the
  adapter, no more and no less.** The bare copy holds only the listed files, so
  a missing import fails every derivation; an extra file is also a selector
  policy path, so every base that moves it plans full as
  `selector_policy_drift` (the receipts shadow was 5 of 38 such drifts before
  the shared name pattern moved to `tools/ci/always_run_names.py`).
  `KeyCodeClosureTests` in `tools/ci/test_executable_keys.py` derives the
  closure from the imports and pins the list and `KEY_CODE_PATHS` to it; run it
  after any import change in the key code.
- **`load_record` must digest a record in byte order of its relative paths**
  (`a.b` before `a/b`), as Shipyard's `record_digest` does. Sorting `Path`
  objects orders by parts and gives a different digest on any record whose
  names straddle `.` and `/`; every derivation then refuses "not the record
  Shipyard bound". The shared fixture's value is `e35428c1…88fb`.
- **Shipyard reads this table with `deny_unknown_fields`.** A host whose
  Shipyard predates `executable_reuse` cannot parse the policy at all, so the
  changed-surface plan falls back to full on every PR. Bump the pinned
  Shipyard on the lane hosts before the table lands on main.
- **A new flag in the `rederive` command lands with the key code that accepts
  it.** The host re-derives with the base's command against the base's copy,
  so `--audit-report {audit_report}` on a main whose `executable_keys.py`
  lacks the argument makes argparse exit 2 on every re-derivation, and the
  second refusal turns `PULP_REUSE_LIVE` off.
  `test_the_configured_rederive_command_parses_with_this_key_code` parses the
  configured command with the same copy's parser.

A new third-party dependency needs an entry in `tools/ci/dependency_pin_map.json`
(its FetchContent directory, or the archive paths of a prebuilt), or every
change to its pin reruns every executable as `dependency_pin`. A header-only
dependency has no target to reach, so it stays unmapped on purpose. Check a
pin-file change with `dependency_pins.attribute` over the base and head copies
before assuming what it rekeys.

## Calling a lane from the postsubmit tier

`postsubmit.yml` runs lanes on a tip of `main` by calling their workflows with
`uses:`. A called workflow's `github` context is the caller's, which breaks a
lane silently rather than loudly:

- **Concurrency.** A workflow-level group built only from `github.ref` is the
  same string for the postsubmit call and the lane's own scheduled run on
  `main`, so one cancels the other, or replaces the other's pending run. Put
  `github.workflow` in the group; in a called workflow it is the caller's name.
- **Event.** The called jobs see the caller's event (`push`, `schedule` or
  `workflow_dispatch`), never their own. Read every `event_name` condition
  before adding a lane, and pass an input to switch off side effects such as
  tracking issues.
- **Skipped looks green.** A called workflow whose every job was skipped
  reports `success` to the caller. Judge a gating lane by an output its own
  job computed (the full suite's `result`), not by the call's result alone.

A caller job must also grant every permission the called workflow declares at
workflow or job level, or the run fails at startup. And the stale-run reaper
cancels the whole run at 240 minutes, so every called job needs
`timeout-minutes`. `tools/scripts/test_postsubmit_workflow.py` checks all of
these for every lane in `tools/ci/postsubmit_tier.json`.

## Performance lanes report; they never gate

`dsp-throughput-bench.yml` (weekly + `workflow_dispatch`) is the model for any
timing lane: it builds a Release `PULP_BENCHMARK` target on GitHub-hosted
runners, asserts only that the JSON is well-formed and came from an optimized
NDEBUG binary, uploads the artifact, and writes a `bench_diff.py` table to the
job summary. It never compares a number to a threshold, and it must stay off
`required_status_checks`: timing on shared hosts flakes, and decisions contract
policy is that DSP perf is tracked, not gated. Its first dispatch after landing
must be `ghapp workflow run dsp-throughput-bench.yml --ref main` (a new
workflow is dispatchable only once it exists on the default branch).

## `toolchain` warnings on a build leg are drift reports, not the failure

Each `build.yml` build leg runs `tools/toolchain/check_env.py --format github`
after installing build-time Node dependencies and emits `::warning title=toolchain ...`
lines: one per tool whose version differs from `tools/toolchain/manifest.toml`.
While the manifest is in warn mode the step never fails a leg, so a red leg
with toolchain warnings failed somewhere else; read the failing step, not the
annotations. Use the warnings when a failure reproduces on one host or runner
and not another: they name the version each one actually ran (for example the
hosted Linux leg's apt CMake 3.x against the 4.3.3 pin, which is how a
CMake-4-only script fails only there).

### A Rust step that fails with "toolchain ... is not installed" is the image, not the PR

The `build.yml` build legs set `RUSTUP_AUTO_INSTALL=0`, so a rustup proxy
never downloads the toolchain `rust-toolchain.toml` names mid-build.
`rust-toolchain.toml` is generated from `tools/toolchain/manifest.toml` and
names an exact Rust (rustup toolchain `1.97.1`, not `stable`, even when
`stable` is the same release), so a golden that only has `stable` lacks it. The
"Provide the pinned Rust toolchain" step (`tools/ci/provide_pinned_rust.sh
--fallback-to-default`) installs it before configure; a `::warning
title=toolchain::could not install the pinned Rust` means that download failed
and the job built with the runner default (`RUSTUP_TOOLCHAIN`). Fix the golden
(install the manifest's Rust by name, as `tools/ci/mise-golden-layer.sh`
does), never by re-enabling auto-install in the workflow or deleting the step.
The step logs `rust: branch=present|stable-alias|install|fallback` and writes
a JSON receipt plus a step summary line. Gate VMs cannot download Rust at all
(their egress proxy refuses `static.rust-lang.org`: "tunnel error:
unsuccessful"), and self-hosted legs never fall back, so a gate VM whose image
has neither the pin by name nor an identical `stable` FAILS the step: rebake
the golden, do not add a fallback (contract row 29). Only GitHub-hosted legs
may fall back, loudly and with an uploaded receipt. `rustup toolchain link` cannot alias an official
release name, which is why an identical `stable` is selected with
`RUSTUP_TOOLCHAIN=stable` instead.

`.githooks/post-checkout` trusts a new worktree's own `.mise.toml` (null old
sha and branch flag 1 only) and never fails the checkout. Do not widen it to a
parent directory or add `trusted_config_paths` roots (contract row 28).

## Local Windows lanes keep nothing between jobs

The macpro x64 slot rolls every disk back to its golden before and after each
job, and the m5s ARM64 lane discards its overlay, so `actions/cache` and any
"warm build dir" idea do nothing there. Caches reach a local Windows job only
through the runner's job environment: `PULP_SKIA_CACHE_ROOT` and
`PULP_SHARED_FETCHCONTENT_SOURCE_DIR` (pointing into the golden), and
`PULP_CCACHE_REMOTE_STORAGE` (a host-served ccache;
`tools/ci/ccache_remote_storage.py` makes non-main jobs read-only). The jobs
build with Ninja and `cl` (`tools/ci/windows_build_env.ps1`), because the Visual
Studio generator ignores the ccache launcher. If a Windows job's `ccache per-job`
line reads `cacheable 0`, check for `-- Building for: Visual Studio` in its
configure log before checking the cache. The bake and server steps are in
`docs/guides/local-ci.md`, "Windows build caches".

A GitHub-hosted Windows leg is the opposite case: it starts empty with no remote
ccache, so `cross-platform-check.yml` restores and saves a `.ccache` directory
with `actions/cache` there (skipped on a self-hosted runner). It is capped at 1 GB, keyed on toolchain plus dependency pins, and saved only by the nightly on main, because the repository's 10 GB Actions cache is already full. A cold hosted
build is about 2.5 hours and the suite 30 minutes, so its `timeout-minutes` is
300; when a hosted Windows run is cancelled at the limit, read the step timings
before blaming the test step.

A hosted Windows checkout must keep LF bytes: Git for Windows defaults to
`core.autocrlf=true`, so `cross-platform-check.yml` sets `core.autocrlf=false`
and `core.eol=lf` before `actions/checkout`. Without it, tests that diff a
committed artifact against a regenerated one fail on CRLF nobody committed.

## The Windows nightly skips the source-selftest lane

`cross-platform-check.yml`'s Windows ctest excludes the `source-selftest` label.
Those Python registrations read only the checkout and run on ubuntu-latest in
the required `Enforce version & skill sync` job, so the Windows copy added
failures from POSIX-only fixtures and about 48 minutes of serial time, not
coverage. A Windows-specific script belongs outside that manifest.

The same ctest also excludes `browser-capture` and `windows-pr-quarantine`.
Hosted Windows images do carry Chrome, but its CDP capability probe times out
under the `-j8` load, so those tests report a missing browser that is really a
slow one; the macOS gate runs them on every merge group. `windows-pr-quarantine`
is the label `build.yml`'s Windows PR lane already excludes. When a Windows
failure group looks like "no browser", read the probe's timeout line before
concluding the runner lacks Chrome.

## Android minimum-API allocation check

The Android workflow compiles and links the public aligned DSP buffer for both
shipping ABIs at API 26 and 28 immediately after NDK installation. Keep the
API-floor case: compiling only the newer API hides unavailable libc functions
such as `aligned_alloc`. The probe accepts the NDK host's `clang++` or
`clang++.exe`; its workflow step uses Bash explicitly so the SDK environment
path expands on both macOS and Windows. A passing probe is not APK or emulator
acceptance; the following Gradle build and artifact checks remain required.

`android-run-fixtures` runs the same probe on the NDK it already installs, so
the API floor is one of the few Android facts a pull request actually proves.
That job's cross-compiled fixture runners are **not** a substitute: their target
closure is narrower than the APK's, so they compiled clean throughout the
API-26 `aligned_alloc` outage. Anything that keeps a core header out of the
fixture runners' closure keeps it out of the pre-merge signal too, and the probe
covers only `simd_buffer.hpp`. `tools/scripts/test_android_premerge_probe.py`
(run from `workflow-lint.yml`) fails if the probe step, its `affected` gate, or
the dependency closure that reaches it is dropped, or if the job stops running
on `pull_request`.

## `windows-latest` has no `unzip`

A bash step that also runs on Windows must read archives with Python
(`python3 -m zipfile`). `android.yml` once reported `libpulp.so` as missing from
the APK for two days because the listing tool was not there. The step now stops
on a list it cannot read, and
`tools/scripts/test_android_apk_contents_check.py` runs it without `unzip`.

## A green "Android Build" on a PR does not mean the APK compiles

`android-build` declares `needs: resolve-runners`, and `resolve-runners` is
gated on `github.event_name != 'pull_request' && github.event_name != 'merge_group'`.
So on a pull request `resolve-runners`, `android-build` and
`android-emulator-test` all report `skipped`, and the workflow's overall
conclusion comes from `android-run-fixtures` alone. The check named
"Android Build" therefore goes green on a PR that never built an APK.

The APK build runs only on `push` to `main` (behind the `paths` filter), on the
nightly `schedule`, and on `workflow_dispatch`. Consequences worth holding:

- A compile break in `core/**` can still reach `main` with every pre-merge
  signal green, and only the post-merge push run turns red. That is how an
  API-26 `std::aligned_alloc` break sat on `main` from 2026-07-29 to 2026-09-19
  with nobody assigned to it. The API-floor probe now runs pre-merge in
  `android-run-fixtures`, which closes that specific class; a general Android
  compile break still has no pre-merge gate.
- The app is built with `PULP_ANDROID_VELLUM_UI` off, so this workflow never
  compiles `integrations/pulp-vellum-android/`. That path is in the push filter
  for the change that turns the option on. Until then, build it with
  `-Ppulp.android.vellumUi=true` and a local Vellum SDK.
- To validate an Android fix BEFORE merging, dispatch the workflow on the branch
  (`workflow_dispatch`) and read `android-build` there. A PR run cannot tell you.
- When reading history, filter runs by `event` — mixing `pull_request` runs into
  a health count inflates the pass rate with runs that skipped the build.

## A red Linux coverage leg: read which step actually failed

`Coverage report (Linux, Clang)` goes red when its C++ build fails, because
"Verify Cobertura XML exists" then finds no XML. The Python tools pass is
`continue-on-error`, so a list of failing `tools/scripts/test_*.py` there is
real but is not what turned the job red. When the C++ build fails,
`scripts/run_coverage.sh` prints the error lines from the full build log
(`build.log` for stderr, `build.stdout.log` for stdout) before the last 200
lines; under a parallel build, the tail alone is warnings from sibling
targets that kept compiling.

The Windows coverage leg builds `RelWithDebInfo` (with `/Od /Ob0` from
`PulpInstrumentation.cmake`), never `Debug`. Pulp links the static MSVC
runtime, so a Debug build is `/MTd` with `_ITERATOR_DEBUG_LEVEL=2`, and the
prebuilt release Skia (`/MT`, level 0) then fails every Skia-linking target
with `lld-link: error: /failifmismatch`. The failure extract prints three lines
after each `lld-link: error:`; those lines name the two objects that disagree.

A hosted Linux leg that dies with "No space left on device" leaves no job log
(the runner's own log write fails). Read the `disk-sample:` lines the coverage
step prints every five minutes, and the before/after `df` of "Reclaim hosted
Linux coverage disk", to see which writer grew. Do not move the leg to a larger
or paid runner.

A tools test that fails in the Linux Python pass with `ShallowCheckoutError`,
`HEAD^` or `origin/main..HEAD` errors is reading git history. The leg fetches
full history before that pass; if one still fails that way, check that the
fetch step ran before suspecting the test.

## A red Coverage upload watchdog: check what it counted

`coverage-upload-watchdog.yml` counts a main Coverage run only when each
required job is in the run's job list and left a Codecov receipt for that SHA.
Windows coverage joins the matrix only on an explicit dispatch, so the watchdog
must not require a Windows job: when it did, no scheduled run could count, even
a green one. "no successful run among those created in the last <N>h" means
nothing in the scan window qualified; read the per-run skip reasons in the log,
and check the macOS leg of Coverage first.

On the macOS leg, a disk that fills during the first CTest pass leaves no
`LastTestsFailed.log`. `run_coverage.sh` then skips the failure replay, because
`ctest --rerun-failed` without that list runs the whole suite and spends the job
budget. Read the low-disk listing printed after the tests.

## Compiler coverage is asymmetric — GCC sees only `core/**`

Before you read a green PR as "this compiles everywhere": every Linux lane in PR
CI is **Clang** (public-headers, IWYU, RealtimeSanitizer). macOS is Clang.
Windows is MSVC. GCC used to appear in exactly one place —
`release-path-pr-gate.yml`, path-triggered on release files — so a GCC-only
error in `core/` could sit on `main` until an unrelated PR happened to touch a
Skia pin or a `Pulp*.cmake`.

`gcc-compile-gate.yml` now covers `core/**`: it compiles the core libraries with
`g++`, with `PULP_ENABLE_GPU=OFF` (no Dawn/Skia — that is what keeps it in
minutes) and tests/examples/design-import/inspector off.

Two things to know when it goes red:

- **It cannot flake.** No tests run, no hardware is touched, no timing is
  measured. A red result is a genuine compiler divergence. Do not re-run it
  hoping — read the error.
- **The classic offender is a duplicated designator** in a long
  designated-initializer list. Clang accepts a repeat and silently takes the
  last; GCC and MSVC reject it. `core/host/src/signal_graph.cpp`'s binder list
  has acquired one **four** separate times (`git log -S '.custom_latency_for'`),
  because it is long and sits where merges collide. If you resolve a conflict in
  a `{ .a = …, .b = … }` block, check you did not keep both sides of the same
  field.

What it does **not** cover is GCC *behavior* — nothing is executed, so a
construct both compilers accept but implement differently is still only caught
by the Clang test lanes.

On pull requests, `windows-cli-compile.yml` runs MSVC for the CLI, MCP server
and LV2 manifest generator (see "Windows is nightly-only" below). Other Windows code is
compiled by the nightly `cross-platform-check.yml` and by the release legs.

Release-path configurations use `PULP_ENABLE_INSPECTOR=ON` starting at the
`inspector_sdk_floor` in `release_product_matrix.json`; earlier marker-era
backfills keep it OFF. The option controls whether the optional inspector SDK
archive family is built, while release runtime endpoints still default off.
Keep
`release-cli.yml`, `release-path-pr-gate.yml`, and the Windows MSVC
release-path configure in `build.yml` aligned; forcing the option OFF makes the
tag build succeed but the archive verifier fail after the expensive build.

**It also guards one option combination, for free.** The lane configures with
`PULP_ENABLE_DESIGN_IMPORT=OFF` — the option's own documented "release/ship"
setting — and that configuration was once unlinkable: `tools/import-design` was
added on `PROJECT_IS_TOP_LEVEL` alone while the `pulp::view` design-IR sources
it links sit behind the option, so `all` died in a wall of undefined
references. The discovery step now runs
`list_core_library_targets.py --assert-absent pulp-import-design` against the
codemodel the lane already produces, so a re-broken guard fails here instead of
in someone's release build. Because the guard lives in the top-level
`CMakeLists.txt`, that path is one of the lane's triggers alongside `core/**`.

If you add a target that links option-gated sources, gate the `add_subdirectory`
on the same option. A target whose implementation is compiled out still
participates in `all`.

## Advisory lanes that judge main nightly: no PR check to wait for

`IWYU advisory`, `Tracing build`, `Install consumer smoke` and `sandbox-e2e`
start from the nightly `schedule` and `workflow_dispatch`,
not on every pull request or push to main. IWYU still starts on a pull request
that changes its own workflow, mappings or annotator. So their absence from a
PR's checks is expected, not a trigger fault. When a change needs one of them
before it lands, dispatch it against the head with
`ghapp workflow run <file> --ref <branch>`. A red nightly is the signal to
read; `tools/scripts/test_ci_throughput_workflows.py` pins the triggers.

## A timing test under a sanitizer measures the sanitizer

ASan and UBSan add interception and shadow-memory work to every memory access.
A throughput or latency assertion calibrated for an ordinary build therefore
cannot hold under them, and its failure says nothing about the code. The nightly
`Sanitizer Tests` lane sat red on main for days largely on this: `bench::modal
bank throughput scales to large banks in real time` and `slow::Analog VCF stays
finite at worst-case drive and oversampling` fail there and nowhere else.

The ASan and UBSan broad passes therefore exclude
`validation|slow|performance|bench|quality-lab` — the same label groups the
required `macos` gate excludes, for the same underlying reason. On the gate the
noise source is a shared runner's load; under a sanitizer it is the instrument
itself.

Two things worth keeping straight when reading that lane:

- **Race and RT-safety tests are not excluded, deliberately.** `[threads]`,
  `[rt-safety]` and the TSan name-regex lane all still run, because catching
  that class is the reason the lane exists. A failing race test there is a
  finding, not label noise.
- **Installed-SDK consumers and disk.** Each `sdk` / `installed-sdk` test stages
  a full instrumented install prefix inside the build tree. On a hosted macOS
  runner that exhausted the disk (`No space left on device`) late in the ASan
  pass, so ASan excludes those labels and UBSan keeps them. A consumer script
  must pass the producer's build type, `PULP_PARENT_INSTRUMENTATION_*` flags and
  sanitizer to its configure, or the link fails on missing runtime symbols.
- **A Python-only selftest that overruns its budget leaves the lane, it does not
  get a longer TIMEOUT.** The UBSan lane runs the suite at `-j<ncpu>` on a
  3-core hosted runner, so `deps-audit-vellum-drift-selftest`,
  `clean-lane-builds-selftest` and `format-core-public-headers-ui-free-closure`
  (50 to 90 s on an idle fast host) overran 120 s every run. A per-test
  `TIMEOUT` above 120 also applies on the required `macos` gate, which
  `ctest_label_exclusion_guard` rejects; and UBSan instruments none of what they
  run. Exclude them by name in the lane, as the two timer cases skip themselves
  when a raw run-loop timer wakes more than 15 ms late.
- **A wall-clock deadline test needs a name exclusion.**
  `graph-paced-timing-matrix-selftest` is unlabelled; its zero-miss control
  fails under instrumentation, so both lanes exclude it by name.
- **A timing-sensitive test is not always labelled.** `Runtime clock transitions
  preserve invariant measured latency` (`[clock][latency]`) and `drift wanders
  the pitch slowly at ~the commanded RMS` (`[drift]`) time out under ASan while
  carrying no timing label, so the exclusion does not reach them. Grep the
  registration, not the name: a `bench::` or `slow::` prefix comes from
  `catch_discover_tests(... TEST_PREFIX ... LABELS ...)`, and a Catch2 tag alone
  does **not** become a ctest label.

Environment failures in the same lane (`visual-python-deps-present`, a missing
numpy/Pillow on the host, `cmake-*-sdk-consumer`,
`pulp-browser-capture-node-integration`) are host gaps, not timing. They each
want their own fix; a label would only hide them.

## Test lanes — what gates the required `macos` check

For native pull requests, Shipyard `workflow_dispatch` validation, and merge
groups, the macOS matrix child publishes the literal required `macos` context
directly. It must not wait on the combined matrix: Linux and Windows are
advisory during the macOS-focused product phase and may continue after queue
admission. The `macos` and `macos-merge-group` bootstrap jobs own the required
name only for an intentional native skip or a fail-closed provider/classifier
failure; their inactive names end in `-unused`.
An exact unchanged merge group may also use `macos-merge-group` after
`protected-receipt-reuse` authenticates one unexpired successful PR artifact
and runs the verifier loaded from the exact protected-base parent. The receipt
binds base/head/tree, policy blobs, platform/toolchain, and hashed tested
executables; the bootstrap consumes only the newly derived merge-group
decision. Missing, ambiguous, expired, or mutated evidence must leave the
original matrix entry in place. Never make the PR receipt itself a required
context, and never execute the candidate's verifier as the authority.
**Every required job on a hosted label can eject a group when GitHub cannot
assign hosted runners.** The job is cancelled after about fifteen minutes with
no `runner_name`, and the queue ejects on that non-success. `drift-fast` and the
wclap job route through `PULP_DRIFT_FAST_RUNS_ON_JSON` / `PULP_WCLAP_RUNS_ON_JSON`
(unset = `ubuntu-latest`). A self-hosted target must admit the workflow in its
runner group: `pulp-trusted-build` admits neither, and refuses the wclap
workflow because it holds a deploy secret; a job routed to a group that does
not admit it waits forever. `version-skill-check.yml` and
`vellum-freeze-check.yml` route only when `github.workflow_ref` is the main
definition, which a merge_group or pull_request event never is, so they run
hosted in practice.

`tools/scripts/test_required_macos_alias.py` and
`test_windows_runner_policy.py` pin this topology. Do not reintroduce a reporter
whose `needs` contains the combined `build` job.

**A cancelled preamble is not a failed one.** When `classify` is CANCELLED
because GitHub never assigned it a runner (the check run's annotation says "The
job was not acquired by Runner of type hosted even after multiple attempts"),
the merge-group bootstrap classifies the group in-job with the classify job's
scripts (`tools/ci/macos_merge_group_bootstrap.sh`, logging "preamble not
acquired (infrastructure)") and proceeds: skip-safe passes, a native group
fails closed (its leg never started), a failing in-job classifier fails closed.
Failing closed on every cancel made GitHub eject the PR, re-batch, and hit the
same wait in a loop. Cancelling the run instead does not help: a cancelled
required check is another non-success, and the queue ejects on any.
`failure`, `skipped` and a missing result still fail closed. Before blaming a
change for a 2-4 s `macos` red in a merge group, read the preamble jobs'
`runner_name` and annotations: an empty runner is infrastructure.

### A reused merge-group receipt must carry test evidence, not a verdict

A merge group can skip `macos`/`linux` entirely by reusing the pull-request
run's protected-validation receipt. The job then reads as validated even
though nothing ran in the group. A receipt that *states* success
(`{"conclusion": "success", "ctest_exit": 0}` written as a constant), checked
by a verifier comparing against that same constant, is circular: it stays
green after the pull-request run stops running tests, and red code lands
behind a green gate. Receipts carry the CTest selection, the selected
inventory, JUnit per-test results and the recorded exit status. They are
issued only when the `ctest` step ran and succeeded, and a narrowed tier (an
include label or regex) can never be reused. When changing which tests a
pull-request run executes, check `tools/scripts/test_build_workflow.py` and
`tools/scripts/test_protected_merge_receipt.py` (both run from
`workflow-lint.yml`).

A receipt must also cover the group's `slow-affected` proofs. The signed
selection is the record: an anchored `^slow$` label set means they ran. The
reuse step hands the group's classify output to the protected verifier as
`--affected-slow-required`, gated on the protected verifier accepting the
flag, because the verifier runs from the base and an older one rejects an
unknown argument. Add new verifier inputs the same way: accept the argument
first, then enforce it once the accepting version is the protected base.

### Required checks are only as trustworthy as the PR's workflow YAML

A merge group runs the workflow YAML its PR carries, and every required context
is posted by a GitHub Actions workflow. So a PR that edits `build.yml` can pass
`macos` by forcing `macos_reused=true` or by rewriting the job. A base-sourced
verifier called from PR-controlled control flow does not fix this: the PR
decides whether it runs. Pinning a context to the Shipyard App does not fix it
either, because that App's key is a repo secret that merge_group jobs can read.
Only an org-level required workflow or required code-owner review would close
it. By Daniel's decision on 2026-09-30 neither is used, and the risk is visible
instead: the advisory `Required-check machinery (advisory)` check run
(`required-check-machinery.yml`, `pull_request_target`, protected-main
definition) names every changed file that can decide a required check, with
conclusion `neutral` when it flags anything. It reads the required contexts
from main's committed `.github/rulesets/main-protection.json`, not from branch
protection: a workflow token cannot read branch protection (it needs
administration access), and an App token with that scope was declined. Do not
propose an in-workflow "unforgeable" gate; read that status and review the
named files.

### A PR head also runs the tests its own diff reaches, and that step gates

Over the 7 days to 2026-09-28, 30 merge-group `macos` failures (about 560 gate
minutes plus every batch-mate they ejected) were a PR's OWN test failing in the
queue instead of on its head: `pulp-browser-capture-node-unit` (#8912),
`ios-compile-gate-legs` (#8966), `wide-non-native-selftest` (#8963) and others.
`Test what this pull request reaches` (build.yml, after the fast tier) runs
`tools/ci/pr_head_affected_tests.py`: `pulp affected`'s projection of the
base→head diff, never its `all` fallback, nothing for a docs/skills/workflow-only
diff, plus two path families the build graph cannot see (`tools/cmake/**` → the
`cmake-*` fixtures; the wide tier's manifest, classifier or any `test/` CMake
registration → `wide-non-native-selftest`; any source-selftest lane entry
script → the `source-selftest-lane-*` contract; a GPU-audio provider-identity
producer — `core/gpu_audio/CMakeLists.txt`, `PulpGpuAudioProvider*.cmake`, the
identity script, the deps manifest — → the `pulp-gpu-*` provider probes, whose
compiled-in Dawn identity no source edge reaches; any file under
`experimental/pulp-rs/` except its top-level `README.md`/`UPSTREAM_SYNC.md`,
plus the out-of-crate files it compiles in (`PULP_RS_EXTERNAL_INPUTS`:
`include_str!`/`include_bytes!` targets and `build.rs` `rerun-if-changed`
inputs, kept honest by a test that scans the crate) and the hand-listed files
its tests open at run time (`PULP_RS_TEST_TIME_INPUTS`, the stated coverage
boundary) → every `pulp-rust-*` test,
because cargo, not a CMake target, builds that crate, so the projection never
reaches it and a Rust failure otherwise surfaces only in the merge group; it is
a required family, so a leg that stops registering those tests fails the step).
A test is tied to a target when any path its command names is that target's artifact or a bundle directory (`.clap`, `.vst3`, `.app`, ...) holding it, including the value of `-D<VAR>=`, `--flag=` or `NAME=` assignments and `|`/`;` lists (`changed_surface_inventory.command_path_refs`): exact-argument matching alone missed every CMake-script test that takes its binary as `-DCLI=`, so they ran only in the merge group. A test that reads what CMake records about a target rather than an artifact of it (a generated link or flags file, a header boundary) declares the targets with `set_tests_properties(<t> PROPERTIES PULP_SELECT_WITH_TARGETS "a;b")`. On the PR head, a test whose command names an edited file (`-DGUARD=<file>`) or whose `cmake -P` script includes an edited `.cmake` module by name runs first as a merge-only check, because an edit under `tools/cmake/` makes the projection too wide to use. `cmake -E env ... <script>` and `python -m unittest discover -s -p` registrations are declared in `test/ctest_script_inputs/` like any other script test. Direct edges are added even when
the projection is too wide or the diff is docs-only: tests whose declared inputs
(`test/ctest_script_inputs/`) the diff touches, script tests the gates.sh
rules select, the tests running a program whose own source changed, and the
registrations a `test/` CMake hunk reaches (`cmake_registration_impact.py`: the
touched call's test/target, a touched block, and the readers of any variable a
changed or removed line writes, including `prefix_${key}` templates; only
within that manifest). Budget: ten minutes of batches, the rest listed as
skipped. Replayed on 20 clean PRs it selected a median of 8.5 tests (max ~217
test-seconds); on 16 known PR-culprit ejections it catches every one that is
neither a `pr-fast` member (already run on the head) nor source-selftest
labelled (run on the head by `Enforce version & skill sync`). A red here is the
PR's own test, so fix it on the branch. The selection needs `Configure` to write the codemodel query; if a
future configure loses it, the step reports `no CMake codemodel reply` and
selects nothing, so check the annotation's `mode` before trusting a green.
While main is red the step would block every PR whose diff reaches the red
test (on 2026-09-28 a `wide-non-native-selftest` red on main failed #9018's
head). A failing script-driven test is therefore re-run from a checkout of the
merge ref's first parent, with the source-selftest lane's base verdict; when
every test it fails also fails there, it prints `PRE-EXISTING ON BASE` as a
warning and does not fail the check. Compiled tests are never exempted: their
binary is the pull request's own build, so a base run would compare it with
itself.

### An approved head runs its deferred affected tests before the queue does

The ten-minute budget is why the merge group used to be the first place a large
diff's affected tests ran: in the week to 2026-11-09, 9 of 10 "passes on the
head, fails merged" ejections failed on the head alone, in tests its run had
deferred (#11471's head deferred 111). `deferred-tests-admission.yml` closes
that without a new required context or a new merge writer (contract row 32):
on a green Review verdict run, the fleet App's APPROVE comment (a wake-up only;
it waits up to three minutes for `review-verdict` to turn green, which stays the
only approval), or a Build and Test completion for an approved head, it re-runs
the head's `macos` job when the budgeted attempt's summary artifact
(`pr-head-affected-tests-a<attempt>`, written by `--summary-json` on the macos
leg only, because an artifact name is unique per run and the Linux leg runs the
same step) reports `skipped_for_budget > 0`. The re-run's affected step sees a
green `review-verdict` (`deferred_admission.py probe`), passes `--admission`
(40-minute budget) and `--prior-summary`: it runs this attempt's plan plus the
earlier attempt's deferred tests, minus what that attempt passed on the same
tested commit. The union matters: a warm re-run rebuilds less, so the
rebuilt-executable edge alone would silently drop tests the first attempt
deferred. The queue state is read again just before the re-run request. Its result
is the head's `macos` check, which branch protection already requires, so the
steward cannot arm the head while it runs or after it fails. It never touches
an armed or queued head, never re-runs a red `macos` (contract row 14), and
re-runs a run at most once (the admission attempt's summary says
`admission: true`; attempt 3 is the hard limit). Every unreadable fact decides
"no re-run", which is the old behaviour. The repository variable
`PULP_DEFERRED_ADMISSION` must be `enforce` for the re-run and the wider budget;
unset is shadow, which logs `deferred-tests-admission` notices only. Gotchas:
the summary file lives in the warm build dir, so the step deletes it before the
selector runs or an earlier run's summary would be uploaded; and nothing relies
on whether a re-run requested with `GITHUB_TOKEN` fires `workflow_run`
consumers: if it does, the admission attempt's summary stops a second re-run,
and if it does not, `macos-tier-record.yml` publishes no record for that
attempt, which matters only once `[queue] tiered_required_checks` is set.

### Reuse-record readers gate on `unusable()`, and an unlisted object counts as changed

The reuse record's link-members and object-deps files each have an
`unusable()` function (`tools/ci/link_members.py`, `tools/ci/object_deps.py`).
Every reader calls it first and treats any reason it returns as "no record".
A new reader that skips the check reads an incomplete map as complete. In
object deps, an object that is missing from `objects` or listed in `stale`
has unknown headers. The macOS gate VM can leave Ninja STALE entries after an
interrupted build, so treat that object as changed, never as "includes
nothing".
A usable link map can still hold build-produced shared libraries, and their
loaders must never be keyed. Call `link_members.shared_scope()` and run those
loaders (always_run `shared_link`); a new reader that skips it would reuse a
loader whose dylib changed.

### `pulp_test_data` is a static claim; the nightly read audit measures it

A compiled test's `data: declared` / `data: none` in
`test/ctest_script_inputs/` comes from scanning its sources, and the
selector trusts it to skip the test when nothing declared changed. A path
assembled at run time, a fixture opened by a helper library, or a file a
spawned tool reads never shows up in that scan. `read-audit-nightly.yml`
(`tools/ci/read_audit.py`) runs every compiled test under `strace -f` on Linux
and reports each tracked checkout file a test opened, listed or probed without
declaring it. To fix a finding, add the path to the test's `pulp_test_data()`.
Never treat a clean audit as proof for macOS-only tests: Linux does not
register them, and the report lists them as not covered. A run whose control
was not flagged has no verdict, because strace saw nothing, and it fails for
that reason. Once the first run came back clean the nightly
switched to `--fail-on-findings`: its exit follows the `read-audit stage0:`
verdict (clean 0, findings 1, incomplete 2). A red nightly is a broken
Stage 0 streak, not a flake. Read the stage0 line before rerunning it. The streak counts clean cron DAYS, not runs,
and only the day's scheduled run counts (the day is the date GitHub created
it, hours after the cron), or a same-sha dispatch that cancelled and replaced
it. Any other dispatch is a control, never a day, so dispatching the nightly
cannot repair the streak. The `read-audit-cadence-check` ledger
judges each counted run by its report's stage0 verdict, not by the run's
conclusion: before the fail-on-findings flip (2026-10-03 23:42Z) a green run
could carry findings. GitHub fires daily crons hours late or drops them, so a
day with no counted run is a gap, resets the streak, and is named by that
check's tracking issue.
A red nightly with no owner hides every later finding behind the first, so
a scheduled run on main keeps one issue, *Read audit: undeclared test reads
on main*, listing the findings by executable, and the next clean scheduled
run closes it. Work from that issue. Don't treat the red as a known state to
rerun past.

### Only a ready-to-land PR head issues a receipt

A pull-request head's gate is build + `pr-fast`. The full suite also runs on
it, non-gating, only when `tools/ci/ctest_gate_args.py --pr-suite` finds the
pull request armed for auto-merge, still at this head, and merged onto the
current `main` tip. That full run is what issues the receipt. Three traps:

- The Test step is `continue-on-error` on pull requests, so its `conclusion`
  is always `success`. Anything that must know whether the tests passed (the
  issuer, `Surface ctest failures`) reads `steps.ctest.outcome`.
  Because of that, `Surface ctest failures` must always exit 0: it runs on
  a non-gating PR-head failure, and under `bash -e -o pipefail` a grep that
  matched no Catch2 assertion once made the reporter the job's only red step.
- REST `auto_merge` is non-null only while an armed PR waits on its checks; it
  reads null once the queue holds the PR. Arming a PR whose checks are already
  green enqueues it at once and starts no new run, so it gets no receipt.
  That is expected, not a bug.
- `download` requires the whole PR workflow run to have concluded `success`, so
  a PR run still finishing its Linux leg, or with a red advisory leg, refuses
  reuse for macOS too.
- Never push a merge of `main` (or "update branch") to earn a receipt. A
  BEHIND head deliberately gets the fast tier and validates in full in the
  queue; a refresh push cancels the running gate, and a cancelled full run is
  pure waste. Merge `main` only when the PR is DIRTY or a required check fails
  because of a stale base.

When measuring reuse from job logs, read only the emitted `##[notice]` lines.
The `protected-receipt-reuse` log also echoes the step's whole script, so a
plain grep finds every refusal message in every run, including runs that made
no decision. A merge group with no native build input is one of those: it
publishes no `shipyard-receipt-decision` annotation, only a
`receipt reuse not evaluated` notice, and its `macos` check is the
near-instant bootstrap. The job writes decision notes for `macos` and `linux`
in file-name order, so the log prints `linux` first; `shipyard landing` shows
both.

### Lints `Enforce version & skill sync` runs that pre-push also runs

`text_encoding_lint.py --base` and `migration_note_guard.py --base` run in the
pre-push hook and `gates.sh` as well as in this job, and
`script_inputs_precheck.py --base` runs there as a build-free stand-in for the
`script-test-inputs-drift` ctest: a new script-driven `add_test()` must have a
`test/ctest_script_inputs/` entry. `script_inputs_offline.py --base` runs
beside it for the stale half: it rebuilds each fragment the diff reaches (a
script test whose entry, imports or registration changed; a new suite; a
source that starts spawning in a target an entry compiles) with the
generator's own functions and fails with the exact fragment diff plus a
`--write` fix, or the configure command when only a configure can write the
record. A command that names a configure-only variable, a registration in a
function or foreach body, or a suite under an unevaluable guard is printed as
NOT CHECKED; the configured check stays the authority for those. A new Python
module can resolve an import without changing the importer, so selection also
checks the generator's newly resolved inputs. Shared spawning sources in a
CMake list do not prove a target consumes that list; uncertain membership is
NOT CHECKED, never grounds for declaring a fragment stale. CMake diff lines
are not source removals: subtract sources added back in the same file, then
check whether the recorded target still names them before flagging removal
(another target can drop a shared source independently). Three PRs on 2026-10-22
went red here on the encoding lint after the local gates reported clean,
because only CI ran it. A new lint in this job that needs no build belongs in
the hook too.

### `Enforce version & skill sync` compares against the merge-base

The workflow's "Resolve diff base" step hands every gate `git merge-base
origin/<base> HEAD`, not `origin/<base>`. The checked-out PR merge ref can lag
the live base by hours, so any gate that reads a file at the base tip blames
the PR for what `main` changed since: a PR that never touched
`plugin_slot.hpp` failed the Node ABI check because `main` had appended a
virtual after its merge ref was built. `node_abi_gate.py` and
`skill_path_map_lint.py` also resolve the merge-base themselves (via
`gate_common.resolve_git_comparison`), so the pre-push hook agrees. A new gate
that reads `git show <base>:<path>` must do the same, and its fixture test needs
a "branch behind main" case. If such a gate still names a file the PR's diff
does not contain, check the step's `diff base:` log line before merging `main`
in.

### `plugins-macos` is not uploaded by merge groups

The macOS plugin bundles held the required `macos` verdict for 69-104 s per
merge group, and nothing reads them, so the upload no longer runs on
`merge_group`. It still runs on push and on a plain `workflow_dispatch`; a
push to main runs no macOS leg, so a dispatch is how to get them. A
`pr_number` dispatch uploads no
artifact anyone could consume, the bundles included. To get them, dispatch
Build and Test on the branch without `pr_number`.

### `source-selftest` tests gate on `Enforce version & skill sync`, not on `macos`

The gate events also exclude `source-selftest`: ~140 Python registrations that
read only the checkout, listed in `tools/ci/source_selftests.json` and run by
the required `Enforce version & skill sync` job
(`tools/ci/source_selftests.py run`). So a red selftest such as
`governed-build-selftest` or `gpu-dpr-runner-selftest` shows up on THAT context,
on Linux with Python 3.12, and a green `macos` says nothing about it. Two
consequences worth knowing before you debug:

- A moved test that passes on the macOS gate host can fail on the lane only for
  a Linux or Python-3.12 reason, or because it needs a third-party module (the
  lane installs none). The contract rejects any entry whose script is
  platform-gated (`darwin`, `platform.system()`, `shutil.which("codesign")` and
  similar) or imports yaml/numpy/PIL: on Linux such a test skips its macOS half
  and still exits 0, which is a pass it never earned. Reproduce with
  `python3 tools/ci/source_selftests.py run` after temporarily renaming
  `build/`, which is the lane's condition.
- The lane is three jobs. `Version & skill sync checks` runs the shared part.
  `Exclusive source selftests 1/2` and `2/2` run the `PROCESSORS` > 1 entries,
  each alone on its own runner. The required `Enforce version & skill sync`
  job only collects the result of the other two. When it is red, open the
  needed job that failed: the aggregator's log names it but holds no test
  output. `EXCLUSIVE_SHARD_PLAN` in `tools/ci/source_selftests.py` names the
  shard for each `PROCESSORS` > 1 entry, balanced on measured wall time, not
  on manifest timeouts (the timeouts are all 300 s and put the two GPU DPR
  tests together, a 200 s shard). A new such entry still runs, on the lightest
  shard, but the contract fails until the plan places it. Changing the shard
  count means changing the plan and the workflow matrix together.
- Editing a moved registration's arguments without refreshing the manifest
  fails `source-selftest-lane-contract` on the gate; run
  `python3 tools/ci/source_selftests.py write --build-dir build`. The protected
  merge receipt pins the same label string as `ctest_gate_args.py`
  (`REQUIRED_LABEL_EXCLUDE`), so change both or receipts stop being reused.
- A new, deleted or renamed public header under an exported include root, or a
  CMake change, makes `gates.sh` run `consumption_census.py --check` in the
  generated-manifest lane (`gates_script_inputs.py`), so a stale
  `docs/status/consumption-profiles.json` fails locally instead of as
  `consumption-census-drift` on macos, drift-fast and linux. The header list is
  read from git's index: `git add` the new header before regenerating with
  `python3 tools/scripts/consumption_census.py --build-dir <build> --write`. A
  host that cannot configure reports it NOT CHECKED. The pre-push hook's own
  merge-tree script-state check does not run it.
  The census holds one profile per feature set and a build tree measures one, so
  the same lane then runs `tools/scripts/census_profiles.py --check --cached`: it
  configures a throwaway tree (configure only, one governed core) for each other
  profile this host can reach and fails on a stale one, which is what a CMake
  change that refreshed only the author's own profile used to leave behind. A
  profile with no VST3 or AU SDK is configured from a symlink view of the
  checkout without them; the checkout is never touched. Results are cached per
  digest of the tracked CMake files, header inventory and census (under the git
  common dir, never committed), so an unchanged input costs no configure.
  A gate host clone starts without that cache. There the lane asks the build it
  already configured: when that build has every other profile's features, and no
  changed file is an input CMake records for regeneration or is named by a CMake
  command (test registrations aside), no other profile is configured. A changed
  CMake file, header or census input always measures them all.
  Regenerate all of them in one command: `python3 tools/scripts/census_profiles.py
  --write`. `PULP_GATES_CENSUS_LOCAL_ONLY=1` checks only the local build's profile
  and lists the rest NOT CHECKED.
- `gates.sh` now runs this lane scoped to your diff
  (`source_selftests.py run --changed-from "$BASE"`): an entry runs when its own
  script changed or its source names a changed file (full path, a distinctive
  basename, or a changed module's stem); a change to the lane itself runs all of
  them. Before that, a `.githooks/pre-push` edit passed `gates.sh` and still
  failed `prepush-gate-output` on the required context. Measured 2026-09-27 on m3:
  a hook + `governed-build.sh` diff selects 9 of 140 entries (57 s); a wider
  tools/** diff 27 (138 s); the whole lane is ~190 s. The selection is a textual
  heuristic that over-selects rather than under-selects, and the required lane
  still runs everything. `PULP_SKIP_SOURCE_SELFTESTS=1` skips it.
- The same `gates.sh` block also runs every `python3 <script>` line of
  `.github/workflows/workflow-lint.yml` (`source_selftests.py run --workflow ...
  --changed-from "$BASE"`), read from the workflow file so the list cannot drift.
  Those contracts (e.g. `test_ci_throughput_workflows.py`, which pins ctest
  properties in `test/cmake/*.cmake`) ran nowhere else before merge, so a
  ctest-property change passed `gates.sh` and turned workflow-lint red on main.
  A checker handed directories (`shell_portability_check.py tools/ci ...`) is
  selected by any change inside them. All 69 locally runnable suites take ~13 s;
  `test_generated_version_bump_check.py` is listed in `WORKFLOW_LOCAL_SKIPS` and
  printed as NOT CHECKED, because on a full-history checkout it runs past 600 s
  (CI's shallow clone does its whole step in ~105 s).
- A failing suite in either lane is re-run on the merge-base, in a detached
  worktree created beside the checkout (never under `$TMPDIR`, where
  governed-build and configure refuse it) and removed afterwards. When every
  failing test it names also fails there, `gates.sh` prints `PRE-EXISTING ON
  BASE: <suite> fails on origin/main too — not caused by this branch` and does
  not fail. A new failing test in that suite, a suite absent on the base, a
  timeout, or output with no nameable failing tests still fails, so the label is
  never a way to hide a branch-caused red. The re-run cost ~2 min for one suite
  on a full checkout (mostly the worktree checkout itself). A suite whose
  failures cannot be named counts as pre-existing only when it fails with the
  same output on the base, paths and timings aside.
- Two more lanes cover ctest-registered Python contracts. The whole `pr-fast`
  tier runs (`--ctest-label pr-fast`): from `build/`'s registrations when it is
  configured, otherwise parsed from `test/cmake/*.cmake` (73 of 95 members run
  without a build; the rest need `${CMAKE_BINARY_DIR}` and print NOT CHECKED),
  about 15 s. Every other ctest that runs a checkout Python script
  (`--ctest-python`, 122 of them) runs when the diff can reach it. A contract
  that walks a directory (`rglob`, `os.walk`) is selected by any change under a
  directory its source names; that is how `wide-non-native-selftest`, which
  reads every `test/**/*.cmake` and runs only in the merge group, is picked for
  a `test/cmake` change. Every lane also follows repo imports: a changed
  module selects each suite that loads it directly or through repo helpers
  (`sys.path` siblings, `from tools.scripts import x`, relative imports), using
  `gate_python_imports_check.local_import_closure`. Across the 338 helper
  modules under `tools/scripts` and `tools/ci`, that reaches suites the name
  match misses for 33 of them.
- A suite a lane could not run is never read as a pass. Every `NOT CHECKED
  locally` line from every lane is gathered into its own summary section with a
  count, and the verdict reads `PASSED WITH N NOT CHECKED — not a full pass`
  instead of the plain green line; `NO USABLE BUILD` is named in the verdict
  too. The pr-fast lane picks its build with `--build-dir auto`:
  `PULP_GATES_BUILD_DIR` first, else the most recently configured Ninja
  `build*/` whose test manifests are current, printed as `build dir: <path>`.
  A stale Makefiles `build/` beside a current `build-gate` once made
  `script-test-inputs-drift` print NOT CHECKED mid-log under a green summary,
  and the branch was pushed red three times.
- When the diff can drift `test/ctest_script_inputs/` (the list itself, a
  declared entry/input, a script under a declared input directory, or CMake
  that registers tests) and no current Ninja build exists, `gates.sh`
  configures `build-gate` (configure only, no compile, ~40 s) and runs the
  diff-scoped `script-test-inputs-drift` check, printing the exact `--write`
  command on drift (`tools/scripts/gates_script_inputs.py`). A diff that cannot
  drift the list configures nothing. `PULP_GATES_NO_CONFIGURE=1` keeps the old
  NOT CHECKED behaviour with a loud warning. Without this, a hand-edited list
  passed `gates.sh` as NOT CHECKED and failed only on the PR head.
- The consumption-census checks (`consumption-census-drift` and the others that
  pass `--build-dir`) only mean something against a build of the scope the
  census measured. Each profile in `docs/status/consumption-profiles.json`
  records a `build_scope` (tests ON, examples OFF); a local build with the same
  feature switches but examples ON gets the same profile key and a bigger link
  closure (`Pulp::inspect-protocol` went 19→23 nodes on a pristine main). The
  pr-fast lane now reads the build's `consumption-census-facts.json`, and when
  its scope differs it sets those tests aside as `NOT CHECKED (build config ≠
  census profile <key>: PULP_BUILD_EXAMPLES=ON (profile OFF))`; `--build-dir
  auto` prefers a build that matches the profile. There is no host-detected
  input behind that closure: `pulp-events` (with CoreServices, Foundation and
  UserNotifications) links into `Pulp::inspect-protocol` unconditionally on
  Apple since the "make Apple SDK CLI link complete" change, and across 115
  first-parent `main` commits the census count (19 before, 23 after) tracks that
  change exactly. A 19↔23 red locally means the build and the census came from
  different trees, so a build counts as stale when ANY checkout file CMake read
  (`build.ninja`'s RERUN_CMAKE inputs) is newer than its configure, not only a
  test manifest. Host-specific suites (`rack-plugin-loads`) are in
  `WORKFLOW_LOCAL_SKIPS` and print NOT CHECKED. A `build/` configured before
  the test manifests last changed is treated as stale and the tier is read from
  the manifests instead, and a merge-base re-run keeps build-tree paths pointed
  at the branch's build (the base checkout has none), so an inventory check that
  fails on a local build's options (examples ON duplicates `ctest-unique-names`)
  is labelled pre-existing rather than blamed on the branch.

### A Python test that imports what the gate VM lacks fails only in the merge group

The gate VM's Python has the standard library plus exactly
`tools/motion/visual/requirements.lock` (build.yml's visual-analysis step). A
test that imports anything else, often `yaml` inside a helper or a function the
full suite reaches, passes locally and on the PR-head fast tier, then dies with
`ModuleNotFoundError` in the merge group and ejects the batch. The pr-fast
`gate-python-imports` ctest (`tools/scripts/gate_python_imports_check.py
--build-dir`) reads every Python script the configured ctest inventory runs and
follows every import statement through repo helpers; the allowlist is derived
from that lock, and the check refuses to run if build.yml stops installing it.
The source-selftest lane installs nothing, so its scripts are held to the
standard library. An import under `try/except ImportError`, in an `except
ImportError` fallback, under `if TYPE_CHECKING`, or under a `sys.version_info`
branch is allowed. Needing a new third-party package means adding it to the lock
(and the wheelhouse), not to the check.

### `drift-fast` catches tree-reading drift before the build, and is required

The hosted `drift-fast` job (`.github/workflows/drift-fast.yml`) configures the
tip-plus-head tree without building and runs `tools/ci/drift_fast.json`'s
selection (the `pr-fast` tier plus `wide-non-native-selftest`, the census,
tools-registry, rack, lane-contract and scheduling checks) in a few minutes.
When a merge group ejects on one of those, its `drift-fast` run on the same
group should already name the test, minutes earlier; read it before the
`macos` log. It IS
required (classic branch protection, mirrored in the checked-in ruleset and
`[governance]`), so a red run blocks the PR and ejects the group by itself.
Never add a `paths:` filter to its trigger or a job-level `if:`: a required
check that does not report holds every PR on "Expected" forever, and
`drift_fast.py check` fails on either. Its one open caveat is that no merge
group has yet been genuinely drifted since it went green, so its merge-group
true-catch rate is unproven. On its Linux configure the census
comparison skips (only `darwin-arm64` profiles are recorded) and
`ios-compile-gate-legs` is not registered; both print as `NOT CHECKED`. A new
tree-reading check that can pass from a configure alone belongs in the
manifest. See `docs/guides/local-ci.md`.

### A green ctest job proves nothing about a label its event excludes

`build.yml` computes `label_exclude` from the event, and the two values are far
apart. A `push` (and the nightly) excludes only `validation`. A `pull_request`,
`workflow_dispatch`, or **`merge_group`** excludes
`validation|slow|performance|bench|quality-lab`. So the lane that reports on a
queued merge deliberately does not run the CPU-budget, benchmark, or `slow`
tests at all — a perf ratio cannot gate a merge on a runner that correctly hosts
two concurrent build VMs.

The trap is that this is invisible in the result. A merge-group Linux job prints

```
100% tests passed, 0 tests failed out of 20587
```

which reads as total coverage, and the excluded tests leave no line behind
saying they were skipped. Three tests under investigation as live main failures
appeared 1, 0 and 0 times in that job's 90k-line log, against 8, 2 and 4 hits
for the identical greps on a `push`-event log from the same day — and the single
hit was the workflow step's own comment text, not a test result.

Before reading any ctest job as evidence about a specific test, check the event
and the label:

```sh
ghapp api "repos/Generous-Corp/pulp/actions/runs/<id>" --jq .event   # push? merge_group?
grep -a "label_exclude=" <job.log> | tail -2                          # what it actually excluded
grep -ac "<test-name>" <job.log>                                      # 0 means NOT RUN, not passed
```

A zero from that last grep is the instrument, not the finding. Pair it with the
same grep against a `push`-event log, which must return non-zero: if both are
zero the test name is wrong, and if only the first is zero the test was excluded
and the green job says nothing about it. To confirm a `slow`/`performance` fix
actually landed, read the `push` run created by the merge commit, never the
merge-group run that admitted it.

### An advisory check that names a main-breaking defect is worse than none

`api-contracts.yml` runs the public-header doc-contract pass on its own
(`tools/build-api-docs.sh --contract-only`, ~3 s). It exists because that check
used to live only inside `docs-material.yml`, a preview-site build that is not a
required context. On 2026-08-16 it reported `FAILURE` on a PR **before** the
merge, naming the exact undocumented symbols, and the PR merged anyway. Main's
docs build then failed for eight hours and four unrelated PRs carried a red
`build` none of them caused — so every agent triaging a red check in that window
was debugging someone else's defect, and each one learned to trust red a little
less.

Two properties make it promotable to required, and both fail *silently* if
someone tidies them away — `tools/scripts/test_api_contracts_workflow.py` pins
them, so change the test deliberately or not at all:

- **`merge_group` trigger.** A required context that does not report for a queued
  group leaves the queue waiting on a result that never arrives.
- **No `paths` filter.** GitHub treats a required context that never reports as
  permanently pending, so a path-filtered required check blocks every PR outside
  its filter. Run it unconditionally; it is cheap.

It is still **advisory** until `api-contracts` is in `main`'s
`required_status_checks`, which means today it can name the defect and not stop
it — the same position the old check was in. The promotion command is in
[docs/guides/test-lanes.md](../../../docs/guides/test-lanes.md).

Do **not** promote the whole `docs-material.yml` workflow instead: its ~51 s
Material-site render is a preview artifact and has no business on the merge
critical path. That is the mistake this repo already made with example
validators.

### A documented guard may not run — check registration, not existence

`.shipyard/config.toml` stated the macro-gated-header ODR class was "Guarded by
`tools/scripts/test_odr_macro_gated_headers.py`". The script existed, worked, and
**ran nowhere**: not a ctest, not a workflow, not `tools/check-docs.sh`. The claim
was true of the file and false of its execution, and nothing in the repo could tell
the difference — a prose reference in a config comment reads exactly like
enforcement.

That left the class enforced only by the Shipyard mac lane's Debug build, which is
`backend = local` — so the signal existed on a host large enough to finish the
build and was simply absent on one that was not. The gate you got depended on which
machine typed `shipyard pr`, which is the same divergent-semantics class
`.agents/contract.toml` #6 was bought with, reached through host capacity instead
of tool version.

It is now `add_test(NAME odr-macro-gated-headers …)` in
`test/cmake/quality_tests.cmake`, so it rides the required `macos` gate and the
enforcement no longer depends on the shipping host.

**The generalizable check:** when a comment, doc, or config says a class is
"guarded by X", confirm X is *invoked* somewhere —

```bash
git grep -l "X" -- test tools .github   # references
git grep -n "X" -- test/cmake .github/workflows tools/check-docs.sh   # invocations
```

If every hit is prose, the guard is decorative. `tools/scripts/tools_registry_check.py`
enforces this property for the tools registry; nothing enforces it for guards named
in passing.

**The same hole swallows a whole test file.** `tools/scripts/` holds Python suites
that are executed by being *named* in `.github/workflows/workflow-lint.yml` — there
is no directory sweep, so a suite is registered or it is dead. A test file can be
tracked, importable, green when you run it by hand, and invoked by nothing:
`test_fetch_skia_for_release_extra.py` sat that way while its sibling
`test_fetch_skia_for_release.py` was named in ten places. Adding a case to an
existing file is therefore not enough to make it run. Before trusting a
`tools/scripts/test_*.py` suite as coverage, count its references outside itself,
and pair that count against a sibling you know is wired:

```bash
git grep -l "<suite-name>" -- .github tools test | grep -v "tools/scripts/<suite-name>"
git grep -l "test_fetch_skia_for_release\.py" -- .github tools test   # control: must be many
```

A zero there is the file never running, not the file having no dependents.
`tools/scripts/test_workflow_lint.py` asserts the registration of each suite the
lint gate runs, so a newly registered suite belongs in both the workflow and that
test.

### The schema-fixture coverage gate runs on three surfaces, and only one has teeth on every PR

`tools/scripts/timeline_fixture_coverage_check.py` fails when a
`pulp.timeline.sequence` schema version lacks an indexed document fixture under
`test/fixtures/timeline/v<N>/` — the check a schema bump without fixtures used
to slip past. It executes in three places with different force:

- **ctest `timeline-fixture-coverage`** (registered in
  `test/cmake/timeline_tests.cmake`, no `LABELS`) — unlabeled, so it rides the
  required `macos` gate on every PR. This is the surface that blocks.
- **ctest `timeline-fixture-coverage-selftest`** — drives the script over
  synthetic corpora and proves it goes red on a missing version, on a version
  dir carrying only non-document kinds, and on an unindexed fixture, and that
  operational errors stay exit 2. Without it the gate could silently never
  fire, the same class as the ODR guard above.
- **job `fixture-coverage` in `timeline-hardening.yml`** — a no-build second
  opinion on the lane the corpus already cares about. That lane is advisory and
  `paths`-filtered (timeline
  cores, the fixture tree, the gate scripts, its own workflow file), so a PR
  outside the filter never runs it; the required-gate ctest is what every PR
  answers to.

### Running `gates.sh` before committing can be a false green

`config_doc_check.py`, `skill_sync_check.py`, and `version_bump_check.py` all diff a
**commit range** (`origin/main...HEAD`). Staged-but-uncommitted work is invisible to
them, so a pre-commit `gates.sh` reports `no mapped config paths touched` and exits
0 on a change that will fail the moment it is committed. Commit first, then run
gates — a green run over an empty range is not evidence about your change.

### Governed builds have a class: validations are `background`, everything else `interactive`

`PULP_BUILD_CLASS=background` is set on every `.shipyard/config.toml` stage that
calls `governed-build.sh`; anything else (a `pulp build`, a manual
`governed-build.sh`, a release build) runs `interactive`: normal QoS always,
partial lease or a short local wait instead of the background-QoS floor. Do not
drop the prefix from a new Shipyard stage — a validation running `interactive`
competes with the person waiting on their own build, which is the exact
2026-09-30 MacBook incident (two validations held the whole non-gate budget and
an awaited Spectr build ran background-throttled). Read a host's knobs with
`tartci governor show`; `tartci governor explain` says what each class would get
now, which is the first thing to run when a build reports a small `-j`.
A denied `background` build runs leaseless at the host's `TARTCI_AGENT_FLOOR_QOS`.
`taskpolicy -b` and `-c utility` also throttle disk reads: on a busy host a build under it can
stand still for minutes without an error, so check `ps -o pri` (4 = background)
before looking for a hang.

### The pre-push coverage build skips itself on a starved host: a skip, not a pass

On a host whose cores are leased to gate VMs, `governed-build.sh` pins a build at
its `-j2` floor, and the pre-push diff-coverage build then runs for hours (m5,
7 days to 2026-09-27: 18 sessions, 12.6 agent-hours, one push waited 12,300 s)
for a check CI runs anyway. The hook now sets `PULP_DIFF_COVER_SKIP_WHEN_STARVED=1`;
`local_diff_cover.sh` asks `governed-build.sh --probe-jobs` (acquires nothing) and,
when the answer is at or below `PULP_DIFF_COVER_STARVED_MAX_JOBS` (default 2),
exits **4** having built nothing. The hook prints `DIFF COVERAGE SKIPPED (host
starved): NOT checked for this push` and lets the push through. Count that line;
never read it as coverage evidence. `PULP_DIFF_COVER_IGNORE_STARVATION=1` forces the
build, and a direct `tools/scripts/local_diff_cover.sh` or `pulp coverage diff`
never skips.

### Run the Pulp ledger against an unreleased Vellum build

`vellum-product-smoke.yml` (workflow_dispatch) takes a platform
(darwin-arm64, windows-x64, windows-arm64, linux-x64, linux-arm64) and, optionally,
`vellum_run_id` plus `vellum_artifact` (`vellum-ci-sdk-<platform>`, an
install tree carrying `vellum-artifact.json`). With both set, that run's SDK
artifact replaces the `pulp.lock` pin and the ledger runs in Vellum mode
against it. Leave them empty to smoke the pinned SDK. The artifact name must
match the platform; `tools/ci/vellum_product_smoke.py` refuses any other.
On Windows both configure steps pass only `-A`: the hosted images change their
Visual Studio release, and a generator name that is not installed fails before
any source is compiled.

### A PR does not re-pin `gpu-vellum-handoff.yaml` — the version bot does

`docs/status/gpu-vellum-handoff.yaml` pins every referenced Pulp path to an
exact revision, object id and object type, and
`docs/validation/gpu-handoff-provenance/receipt.json` binds itself to that
ledger's exact bytes. Editing any pinned path stales both. That used to make
every such PR carry a hand-run re-pin as a second commit, and the cost was
larger than it looked: **~148 non-merge commits in 25 days changed only those
two files**, in 124 distinct subject spellings. They also collide on
github.com, where the local `pulp-gpu-ledger` merge driver cannot run — so two
PRs that both re-pinned went `DIRTY` against each other, serializing on a
generated artifact neither author had opinions about.

`version_at_land._refresh_derived` now regenerates the pair inside the
`chore: bump versions` commit the release bot writes to `main`. That commit
advances `main` by itself, so a re-pin there costs nobody a rebase.

**So: edit a pinned path and push. Do not re-pin.** The rows go stale, and
stale is survivable — provenance is ancestral, and currency is opt-in behind
`PULP_GPU_HANDOFF_REQUIRE_CURRENT`, which nothing in `.github` sets.

"Survivable" is about gates, not about truth. `gpu_handoff_provenance.py check`
is the strong currency claim — the one that asserts every pinned row names the
blob HEAD actually holds — and between a merge that touches a pinned path and
the next `chore: bump versions` commit it is **expected to be red on `main`**.
That is the designed steady state, not a defect and not something to repair by
hand: the bot's next bump regenerates the pair. No gate runs `check` (nothing in
`.github/`, `.shipyard/config.toml` or a ctest command invokes it; the
`gpu-handoff-provenance-selftest` ctest carries the currency assertion but skips
it unless `PULP_GPU_HANDOFF_REQUIRE_CURRENT=1`), so a red `check` blocks nothing
— it just means the ledger is between refreshes. Run it when you want the
stronger claim, and read a red one against the clock rather than as a bug.

Two things still belong to the PR:

- **An editorial ledger change** — adding, removing or re-stating a pinned
  path, and equally an edit to `authorities`, `upstream`, `cutover_trigger`,
  `self_binding`, `stop_rules`, or an entry's `vellum_paths`,
  `terminal_evidence`, `input_receipts` or `accepted_dispositions`. The bot
  regenerates identities; it cannot make any of those decisions. Editorial is
  the whole document minus the three derived identity fields, and all of it is
  a legitimate in-PR ledger edit that still owes the regeneration:

  ```bash
  python3 tools/scripts/gpu_handoff_provenance.py write --receipt   # regenerate both
  python3 tools/scripts/gpu_handoff_provenance.py check             # verify (~25s, git log per row)
  ```

  Pass `--receipt`. A bare `write` leaves the receipt naming bytes that no
  longer exist. **Hand-resolving either file is the trap**: it passes the merge
  conflict and then fails the receipt's own checker. Merge first, then
  regenerate against the merged tree.

- **A pinned path you deleted or renamed.** Staleness survives; a *missing*
  path does not — the required gate goes red on it. Drop or move the row in the
  same PR and regenerate.

`gpu_handoff_pin_freshness.py` enforces exactly those two shapes, from both
`gates.sh` and the pre-push hook: it fails an identity-only re-pin (ledger or
receipt moved, the ledger's editorial content did not) and a pinned path
deleted or renamed while the inventory still lists it. Diff-scoped and
sub-second — an `ls-tree`/`show` pair per side and one `git diff
--name-status`. It does not re-verify the identity fields; the `check` command
above is what proves those.

**It reports three outcomes, and `2` is one of them.** `0` is checked-and-clean,
`1` is a violation, and `2` is *git could not answer, so nothing was checked* —
an unresolvable `--base`, a deleted branch, a shallow clone, a typo. That third
code exists because the gate reads its subject through `git`, and an empty
changed-path list is how it spells clean: a swallowed non-zero return therefore
reads as a pass, and the violation sails through with the gate looking green.
The same split is in `silent_revert_guard.py`, which prints `HISTORY
UNAVAILABLE` and exits `2` for the same reason.

That matters when wiring it, because the two local surfaces route exit codes
differently. `gates.sh` uses `if ! "$PYTHON" …`, so every non-zero already
fails. The **pre-push hook enumerates codes in a `case`, and its `*)` arm prints
"internal error" WITHOUT setting `fail`** — so an unmapped `2)` would print a
line and let the push through, putting the blind spot back one layer out from
the script that just closed it. Map every non-zero code a gate can return, and
when you add an outcome to a gate, add its arm to the hook in the same change.

### The Vellum watch-event gate fails locally, and prints the event to add

`gates.sh` and `.githooks/pre-push` both run
`tools/scripts/vellum_watch_preflight.py --enforce`. When the pushed range owes
a `.github/vellum-expansion-watch-events/*.json` file it does not carry, both
FAIL (the hook's failure is demotable with `PULP_DISABLE_PREPUSH_GATES=1`, like
every primary gate) and the script prints the exact event JSON that satisfies
the checker: the missing families, the acceptance id and sha256, suggested
covering tests derived from the test files the range touches, and the
watch-only/no-authority disposition. Write it in one step instead with:

```bash
python3 tools/scripts/vellum_watch_preflight.py --write-event \
  --rationale "what changed, and that no authority moves"
git add .github/vellum-expansion-watch-events/ && git commit -m "ci: record a Vellum watch event"
```

`--write-event` refuses a missing, short, or `<placeholder>` rationale, and
writes nothing when no event is owed. It used to be an advisory hint; advisory
output did not stop #9143, #9275 and #9283 each going red on both required
Vellum checks on 2026-10-02, a CI round trip apiece.

The trigger is **changed paths, not intent**: the checker globs the changed-file
list against pinned capability-family selectors and reads nothing of the diff,
so a one-line `#include` under `test/test_browser_capture*`, or an ordinary edit
under `tools/import-design/**`, owes a hand-authored event. Coverage is compared
for **equality**: an event that claims a family the range does not touch fails
too, and the gate names the over-claimed family.

**The authoritative check stays in CI, from a trusted root.**
`.github/workflows/vellum-trusted-gate.yml` runs the checker from a trusted root
rather than the pull request's copy, and `.github/CODEOWNERS` lists the events
directory, the checker and its test. A local refusal does not weaken that: it
can only stop a push the required checks would also refuse, and it never
accepts anything on CI's behalf. The real risk of a local copy is a FALSE red,
so three properties are load-bearing, all asserted by
`tools/scripts/test_vellum_watch_preflight.py`:

- **It compares against the MERGE-BASE, never `origin/main`'s tip.** Using the
  tip manufactures `watch events are append-only` on any branch that is merely
  stale.
- **Only exit 10 (event owed) blocks.** Exit 20 (no checker, no acceptance, no
  resolvable range, any internal error) never does. The test resolves the
  `$VELLUM_HINT` variable rather than grepping for the filename, because the
  literal path appears only in the assignment.
- **Events are read from the HEAD COMMIT, not the working tree.** An event you
  wrote but did not commit covers nothing, exactly as in CI.

**It also verifies the freeze job's inventories** (`--inventories`): the
`Vellum freeze` job's "Verify extraction and tooling inventories" step runs
`generate_vellum_cut_manifest.py --verify`,
`generate_vellum_ownership_projection.py --verify` and
`pulp_tooling_disposition.py`, and a stale one fails the required check. A new
CLI flag or command is enough to stale `docs/status/pulp-tooling-disposition.json`
(#9283's Sparkle appcast options did). The gate runs the same three and prints
the regenerate command (`python3 tools/scripts/pulp_tooling_disposition.py
--write`, and so on) for whichever is stale.

**It also checks two things that used to fail only in CI.** Exit 14 is the real
`vellum_freeze_check.py --receipt-mode` verdict for an exported path changed
without a `vellum_inherits` decision, with the export-event skeleton printed (or
written by `--fix-export-event --inherits true|false --rationale ...`). Exit 15
is a public header under core/runtime, canvas, events, platform or simd that is
missing from its `PULP_*_UNIT_HEADERS` list, or listed but gone (the
`pulp.vellum-closure*` ctests need a configured build), with the exact line to
add. See the `pulp-vellum-change-routing` skill.

**"Could not be verified" is not "stale".** `pulp_tooling_disposition.py`
reads `cli-commands.yaml` and needs PyYAML. Without it, the generator exits 3,
naming the interpreter, and the gate prints "could not be verified" (exit 13)
instead of a regenerate command. Regenerating would change nothing. Put a
python3 that has PyYAML first on `PATH`, or set `PYTHON=`, and push again.
Before this change the same failure printed "is stale", and three agents in
one day went to regenerate a file that was current.

**Reading that step's log:** the line `vellum-ownership-projection: error:
ownership projection is stale` used to be printed by a *passing* negative
control in `test_generate_vellum_ownership_projection.py`, so it appeared in
every log and pointed at the wrong file. The test now captures it. The real
failure is the last tool line before `Process completed with exit code 1`.

Exit codes: 0 nothing owed · 10 event owed · 11 inventory stale · 20 no
verdict · 2 `--write-event` refused. Both callers block on 10 and 11 only.

### Fixture tests the pre-push hook runs: the ones the range reaches, capped at 60 s

The hook runs `tools/ci/prepush_fixtures.py --base <base>`. The candidates are
the commands of the workflow's "Gate-script fixture tests" step and the
source-only selftests in `tools/ci/source_selftests.json`. An aggregate suite
such as `test_gates.py` (about two minutes) is split into the classes it
imports, one candidate per module, so a CMake module change runs
`test_version_bump_surfaces.py` (about 2 s) instead of the whole aggregate.

The step runs a candidate only when the range changes one of these:

- its own script;
- a module it imports, directly or through repo helpers;
- a declared read in `tools/ci/prepush_triggers.json`;
- the lane itself, in which case it runs everything.

A test that `select_for_changes` reaches only because its source names a
changed file is left to CI. Add a declared read only from what the test's
code scans, globs or loads. `select_for_changes` (the selector
`gates.sh --changed-from` uses) also selects a test whose source writes a glob
the change matches (`"tools/cmake/Pulp*.cmake"`).

The cap is a hard 60 s wall clock, selection included, on at most 4 workers.
`PULP_PREPUSH_FIXTURE_BUDGET` can lower it, never raise it. A test the cap
stops is killed with its whole process group. Its output pipe is abandoned
after a second, so a child that left the group cannot hold the step.

A failure prints one line: `✗ fixture test <name>: <first failing item> |
repro: <command> (base: <verdict>)`. Before refusing, the step re-runs the
failing test on the merge base within what is left of the cap. A failure the
base shares is printed as PRE-EXISTING ON BASE and does not block, as in
`gates.sh`.

A test the cap stops or never starts makes the step exit 3, NOT CHECKED, and
prints each such test's own command. That command is the remedy, because
`gates.sh` does not run these suites on a gate host. The hook writes a
`skipped fixture-tests` receipt event and ends with `gates passed except
fixture tests: N NOT CHECKED`, never `gates clean`. The step is plain Python,
with no configure, compile or receipt of its own, so gate hosts run it too.
A tag-only or delete-only push skips it.

Exit codes: 0 every selected test ran and nothing new failed, 1 a test failed,
2 could not run, 3 NOT CHECKED.

### `gates.sh` and the pre-push hook are two lists, not one

`gates.sh` describes itself as running the gates `.githooks/pre-push` runs, and
that is no longer true in either direction — the hook does not invoke
`gates.sh`, and each has gates the other lacks (`framework_neutrality_check.py`
is in `gates.sh` only). So adding a gate to one adds it to neither the other nor
the push path. **Wire a new local gate into both files, and check the other list
rather than assuming it inherits.**

The f-string floor (`python_floor_syntax_check.py`) and the worker-thread
assertion check (`thread_assert_check.py`) were in `gates.sh` only, and each
reddened a required check on a PR head that skipped `gates.sh`. The hook now
runs both with `--changed-from <base>` (only the files the pushed commit
changed, read from the commit), and its agent skip floor keeps them blocking
when an agent (`SHIPYARD_AGENT_ID` set) pushes with `PULP_SKIP_PREPUSH=1` or
`PULP_DISABLE_PREPUSH_GATES=1`. Diff scope is deliberate: a whole-tree check in
the agent floor would block every agent push the moment `main` itself went red
on it. The agent floor runs only when the push sends HEAD (not a deletion,
tag or other branch), and diffs against the LOCAL `origin/main`: a stale one
widens the diff, so `git fetch origin main` before blaming a refusal on lines
the branch never touched. Exit 2 (no merge-base, interpreter below 3.11, an
internal error) is "could not run", never a violation. `git push --no-verify`
still skips everything; CI is the only backstop for that.

The sequencer registries are wired into both:

- **`sequencer_exposure_check.py`** — the cross-surface exposure ledger at
  `docs/status/sequencer-exposure.json`. Run base-aware, matching the CI
  invocation, so the append-only history and tombstone rules apply; dropping
  `--base` silently checks a weaker subset. This is the **slowest gate in the
  local lane (~20s)**, and the cost is inherent rather than accidental: it
  resolves every released row's evidence out of git, hundreds of short git
  invocations, which is exactly what catches a row citing evidence that has
  since been deleted. Do not "optimize" it by skipping that read. It watches a
  changed path three ways: a sequencer-name substring, a ledger row that claims
  the path in `owned_paths`, and newly added sequencer semantics. A path claimed
  by two or more rows is watched by none of them, because no single row can be
  the one asked to cover it; registration manifests and wholesale-regenerated
  artifacts are never claimed whole, so a manifest edit never needs a row.
- **`negative_capability_check.py`** — the compile-refusal registry. Whole-tree
  and sub-second. A ctest already covered it, which meant it was only reachable
  from a full build; the local lane now fails in under a second instead.
- **`agent_capability_manifest.py --check`** — the installed public surface and
  the two counters a branch reserves while the base keeps moving. Diff-scoped to
  installed public headers and the capability registry/manifest, ~15s when it
  runs, and it prints its reason when it skips. Both surfaces pass
  `PULP_AGENT_CAPABILITY_BASE_REF` as a **resolved commit**: a bare run takes the
  *merge base* while CI forces the *base tip*, and the two have disagreed by
  enough to send a branch into the merge queue holding a counter another branch
  had already taken.

  This one is worth the seconds even though it is the second-slowest here,
  because it is the only local gate whose failure **cannot be repaired after the
  push**. Nothing but the merge group sees a stale counter, and a pull request
  already in the merge queue refuses a push with `GH006: … Branches that are
  queued for merging cannot be updated`. So the repair is locked out by the
  queue that is about to reject the branch, and dequeuing is separately gated
  (`queue-removal-guard: refusing unaudited merge-queue removal`) — leaving
  "wait for the eviction" as the only unprivileged route. The silent shape is
  the common one: two branches holding the same counter write byte-identical
  constant lines, so git merges them without a conflict and each passes
  `--check` alone.

A `--repo-root` is required for the refusal registry; it defaults to a path two
levels up from the script, which is not the worktree when the hook runs.

### A changed-path preamble needs exact trees, not full repository history

Do not set the `build.yml` `classify` checkout back to `fetch-depth: 0`. GitHub
already supplies the immutable PR, merge-group, or push base SHA. The workflow
checks out the exact head at depth 1, fetches only that base object when absent,
and calls `classify_changes.py --comparison=trees`; an unavailable base fails
closed to the native build. This matters especially on a roaming reusable Mac:
a full-history preamble was observed entering a 70 GiB `.git` directory with
286 packs before doing any classification. Keep the 10-minute job timeout too.
Workflows whose actual release/audit algorithm traverses historical ranges may
still require full history; changed-path classification does not.

The preamble also cannot inherit its Python contract from an interactive shell.
macOS LaunchAgents default to `/usr/bin:/bin:/usr/sbin:/sbin`; on hosts where
`/usr/bin/python3` is 3.9, importing the classifier fails before it can request <!-- toolchain-guard: skip describes the macOS system interpreter, not a command to run -->
the conservative full build because `.shipyard/config.toml` requires
`tomllib`. Keep the classifier step's explicit Homebrew/user-bin PATH, resolve
one interpreter through `tools/ci/find_python311.py`, and use that exact
interpreter for the base resolver, policy classifier, JSON extraction, and
protected-base version-bump verifier. A result that depends on whether M3 or M5
claimed `pulp-preamble` is a fleet fault, not a retryable check failure.

### A lane that runs the GPU provenance selftests must reconnect its history first

The GPU provenance selftests read real per-path Git history, so a shallow
checkout fails them on the checkout shape rather than on any defect. Every lane
that runs them therefore carries a hydration step immediately after checkout:

```yaml
      - name: Hydrate bounded GPU provenance commits
        shell: bash
        run: python3 tools/scripts/hydrate_gpu_provenance_commits.py
```

It is wired into `build.yml`, `cross-platform-check.yml`, `intel-portability.yml`,
`nightly-full-build.yml`, `nightly-intel.yml`, `sanitizers.yml` (asan, ubsan and
rtsan; tsan does not run the suite) and `validate.yml`. Adding a lane that runs
a broad `ctest` means adding this step too —
`tools/scripts/test_gpu_provenance_ci_wiring.py` is the cover that fails when a
lane is missing it, so the omission surfaces locally instead of as a red lane. It runs in `workflow-lint.yml`, not as a ctest: it parses the workflow
YAML, and the required macOS CTest hosts carry no PyYAML.

`build-macos.yml` is the exception, and deliberately so: its hardened checkout
sets `persist-credentials: false` (no credential remains for a fetch) and pins
`ref: ${{ github.sha }}` (so `GITHUB_REF` no longer names the checked-out
commit). The hydration script needs both, so that lane clones full history with
`fetch-depth: 0` instead. This does not reopen the `classify` preamble question
above — that job classifies changed paths and still wants exact trees at depth 1.

**`git rev-parse --is-shallow-repository` is a remedy trigger, not a failure
predicate.** A warm self-hosted checkout can retain every object it ever fetched
while `actions/checkout` rewrites the shallow boundary, so object presence does
not prove ancestry, and a repository reporting `false` can still be missing the
connection a selftest walks. The predicate that actually decides the outcome is
whether each pinned revision resolves *and* is an ancestor of `HEAD` — which is
what the script asserts after hydrating, and what its
`gpu-provenance-hydration: PASS total=<n> fetched=<n> cap=128` line reports. A
guard written against the shallow flag alone passes on a hydrated clone and on a
warm dirty one alike.

#### What the shallow checkout looks like in the log

A shallow checkout does not announce itself. What a failing lane prints is a
test error, and the nine GPU selftests that walk history print four
different-looking ones — a missing revision, a `git log` that returns nothing, an
empty provenance set, and:

```
error: pathspec 'HEAD^' did not match any file(s) known to git
```

That last line is the unambiguous one. A repository with exactly one commit has
no `HEAD^`, so a lane emitting it has a depth-1 `actions/checkout` and is missing
the hydration step above — it is not a defect in the test that printed it. Check
the lane's checkout before reading any of the other three as a real failure; a
single missing hydration step accounts for all of them at once.

Hydration is not a bounded fetch of the named revisions. The script fetches with
`--unshallow`, which reconnects the entire event history, so every ancestor is
reachable afterwards, not just the pinned set. `MAX_COMMITS` bounds the
*verification* set — the revisions the script proves resolvable and ancestral —
and says nothing about fetch depth. A selftest that walks `HEAD^` is therefore
covered by the same step that covers one naming an explicit SHA.

### Browser-source fidelity is a required dependency, not a skip

Generic agent HTML uses a real browser capture as its source reference before
Skia/native lowering.  The local ARM runner images deliberately do not retain a
mutable system browser, so `build.yml` installs the checksum-pinned Chrome for
Testing archive into the job temp directory and exports `PULP_DESIGN_BROWSER`.
When a browser-source test is added or changed, keep that bootstrap intact and
fail on download, checksum, extraction, or executable discovery.  Do **not**
convert a missing browser into a skipped fidelity test: that would let a PR
claim source-to-native validation that never occurred.

Browser-capture Node coverage has three distinct CTest entries. Keep the
dependency-free unit aggregate separate from the real-Chromium integration
file, whose serial browser cases have their own 600-second bound. The
esbuild-backed materialized-runtime canonicalization test is registered only
when `tools/import-design/jsx-runtime/node_modules/esbuild` exists, so the
required Linux `build.yml` leg must run the locked `npm ci --prefix
tools/import-design/jsx-runtime` step before CMake configure. Do not fold the
integration file back into the unit aggregate or remove that install step: the
former exhausts the aggregate deadline before later tests run, while the latter
turns canonicalization into either `ERR_MODULE_NOT_FOUND` or missing coverage.
The two `RUN_SERIAL` browser suites also run in the advisory `browser-capture`
job on hosted `macos-15` (`tools/ci/run_browser_capture_suite.sh`). If you
change how ctest registers them (file globs, the lifecycle file, the launcher),
change the runner script too; `test_build_workflow.py` checks that the
fragments match. The job's "Install pinned Chrome" step must stay
byte-identical to the gate's, so edit both together. It stays inline in the
workflow: moved into a `tools/ci/*.sh` script, its download becomes visible to
`tools/deps/audit.py`, which then requires a manifest row for Chrome for
Testing.
Before regenerating `test/ctest_script_inputs/` or
`.shipyard/changed-surface-families.toml`, run that same locked install and
reconfigure from the gate profile so both materialized-runtime tests remain
registered. `script_test_inputs.py --write` refuses (exit 2, list unchanged)
when it would delete a checked-in test or executable your configure does not
produce, such as the generated-name "Pulp UI Script Fixture" executable. Fix
the configure; pass `--allow-delete` only when the registration really was
removed.
After merging main, reconfigure the build tree before any `--write` of
`consumption_census.py` or `script_test_inputs.py`: both read facts only a configure
rewrites, and a stale tree silently reverts main's newer entries. The census
refuses (exit 2) when its facts file predates a tracked CMake input, and
`--check` drift output names the stale tree.

Full model: **`docs/guides/test-lanes.md`**. Operationally, when a PR's required
`macos` check goes red on a test unrelated to the diff, check the label:

- `slow` and `validation`-labeled tests are **excluded** from the required gate
  (`.shipyard/config.toml` `test = "ctest ... --label-exclude \"validation|slow\""`,
  matching `build.yml`'s PR ctest and `cross-platform-check.yml`). The required
  gate also runs `--repeat until-pass:2`, so a single timing-flake self-heals.
  A slow proof can still gate an affected diff explicitly: the roughly
  12-minute `agent-capability-installed-sdk` test (label `slow-affected`) is
  restored INTO the main suite, started first by its COST, not as a step after
  it (`ctest_gate_args.py --affected-slow`), by the
  fail-closed classifier on parallel macOS and Linux matrix legs for
  capability/install surfaces and CMake target/export definitions, while unrelated PRs and merge
  groups avoid that cost. A selected skip-safe documentation path must still
  force allocation of the native job that owns the proof. Do not remove
  that explicit affected step when maintaining the broad `slow` exclusion,
  and do not run it again on unfiltered main/nightly corpora that already own it.
- **Wide non-native (`PULP_CLASSIFY_WIDE_NON_NATIVE=1`, default off)** lets a
  `tools/scripts` / `tools/testing` / `tools/import-validation` change skip the
  native matrix only when a reference search proves no gate-side test names it
  (`tools/scripts/wide_non_native.py`). Gotchas: a data file that lists paths
  (e.g. `skill_path_map.json`) is itself a referrer, so a script it names stays
  native until that file's readers are proven gate-silent; the gate's tree
  scanners run from `tools/ci/wide_non_native_checks.json` on `Enforce version &
  skill sync`, and a new tools-walking gate scanner must be added there or to
  `REVIEWED_SCANNERS` in `test_wide_non_native.py`. The big remaining lever is
  moving gate-side Python ctests (runner-topology, trace-span lint) into the
  source-selftest lane, which then makes their scripts admissible here too.
- **`validation` is example-only** — the `pluginval-*` / `auval-*` /
  `clap-dlopen-*` validators under `examples/`. They do NOT gate core PRs; they
  run on the **`example-validation`** lane
  (`.github/workflows/examples-validation.yml`), which reports on relevant PRs
  and internally skips otherwise (required-safe: always reports). The lane
  remains advisory until the promotion described below.
- **The required `macos` gate does NOT compile the examples.** `build.yml` (and
  `cross-platform-check.yml`, the windows gates) configure with
  `PULP_BUILD_EXAMPLES=OFF`. The path-filtered `example-validation` workflow
  compiles the full examples tree on Linux and macOS for relevant changes;
  Shipyard's separate blocking `[validation.default]` temporarily retains
  `PULP_BUILD_EXAMPLES=ON` until that stable context is promoted to required.
  `release-cli.yml` also compiles them at release time. Do not assume a green
  required gate by itself means the examples build.

So a red required gate should NOT be an example `pluginval`/`auval` timeout — if
it is, the exclusion regressed. The `example-validation` lane is **not yet in
`required_status_checks`**; promote it once it is green on a real `examples/**`
run.

### Gotcha: a broken example goes green on `main` and breaks the RELEASE build

Because the required gate builds `PULP_BUILD_EXAMPLES=OFF` and only `release-cli`
builds examples, an example that fails to compile can merge green and then fail
every release build until it is fixed — silently making the SDK unpublishable.
The nastiest form is a compiler *disagreement*: an out-of-declaration-order
designated initializer (`.kind` before `.range`) is a **hard error under GCC**
but only a **warning under Clang**. It compiled clean on every macOS/Clang check,
then killed both Linux (GCC) legs of the release (`#6082`, the `.kind`/`.range`
swap; it stranded ~10 tags).

Guard (`build(examples)` PR): `examples/CMakeLists.txt` promotes
`-Wreorder-init-list` to an error under Clang (GCC already errors by default), so
the reorder now fails wherever examples compile — `release-cli` AND the
`example-validation` lane — on every compiler. `examples-validation.yml` also
triggers on `core/state/include/**` + `core/format/include/**`, because a field
reorder in a header the examples brace-initialize breaks their inits without
touching `examples/**`. Proven by the `cmake-examples-reorder-init-guard` ctest.
If you add a NEW example struct pattern that a compiler tolerates but the release
compiler rejects, extend that guard rather than discovering it at release time.

### Which workflows may set `PULP_BUILD_EXAMPLES=OFF` — and which must not

`PULP_BUILD_EXAMPLES` defaults **ON** (`CMakeLists.txt`), and `examples/` is 89
`add_executable` targets. A workflow that configures the ROOT project and then
builds with no narrowing `--target` compiles all 89 — usually to throw them away.
That is not free: every Linux, Linux ARM64 and Windows leg of
`cross-platform-check.yml` was cancelled at its 60-minute job limit, so the
cross-platform *backstop* delivered no cross-platform signal at all until
examples were turned off there.

Four rules before you add or remove the flag:

1. **Check the `-S` argument and the step's `working-directory` first.** Only a
   root configure is affected. `web-plugins.yml` (8 configures) and
   `wclap-cloudflare.yml` (5) look like the biggest wins and are not wins at
   all — every one targets an `examples/web-demos/*` tree that declares its own
   `project()` and never includes the Pulp root, so the option is simply unused
   there.
2. **Check whether the build narrows with `--target`.** If it does, the flag
   trims *configure* work only — say so rather than claiming a build-time win
   (`release-path-pr-gate.yml`, `non-skia-build-guard.yml`).
3. **Grep for example TARGET names before disabling.** Several workflows build
   an example by name and will hard-fail with the tree gone:
   `format-baseline-diff.yml` (`PulpEffect_AU|VST3|CLAP` — with none built it
   exits 1) and `nightly-intel.yml`'s universal cross-check
   (`PulpGain_VST3 PulpGain_AU PulpGain_CLAP`, feeding `lipo -archs` + `auval`).
4. **Grep for consumers of the built bundles.** `build/{VST3,CLAP,AU}/*` come
   from `pulp_add_plugin`, and every caller wired from the root lives under
   `examples/`. `validate.yml` globs those directories — with examples OFF the
   globs go empty and it validates *nothing*, silently and green.

Deliberately examples-ON, do not "fix": `examples-validation.yml` (its entire
purpose) and `nightly-full-build.yml` (whose configure step says so in a
comment). Shipyard's `[validation.default]` likewise keeps them ON on purpose.

## A GPU lane that skips everything is indistinguishable from a GPU lane that works

Every GPU case in the native suite skips when no adapter is present, which is
correct on a developer laptop and on the hosted runners that carry no
representative GPU. The cost is that a green `macos` check reads identically
whether the self-hosted runner rendered anything or quietly lost its adapter:
the skipped cases are the only difference, and nothing fails.

The repo does not know which of those two it is. `test_subtree_cache_gpu.cpp`
says so in its own comment ("Dawn init succeeding is not proof the adapter
renders"), and it skips on a near-blank readback for exactly that reason. So
do not promote a GPU assertion to a required gate on the assumption that the
Studios have a working Metal adapter; on a wrong guess that reddens every PR
in the fleet at once.

Two environment switches exist to make the skip falsifiable, one per lane, and
they are the same idea in two places:

- `PULP_REQUIRE_WEBGPU=1` — the browser/node GPU-audio proof in
  `web-plugins.yml`. A null adapter becomes a hard failure instead of a
  named skip.
- `PULP_REQUIRE_GPU_ADAPTER=1` — the native Catch2 case
  `A lane that requires a GPU adapter has one` (`test/test_gpu_surface.cpp`).
  It also rejects Dawn's **Null backend**, which validates API calls and
  composites nothing, so `AdapterInfo::null_backend` is the discriminator to
  check rather than `adapter_type` alone (Null can report a CPU adapter type).

Both are a **lane's promise, not a device probe**: read from the environment,
inert where unset. That is what makes them safe to ship into a repo whose lanes
have heterogeneous GPU capability.

When the runner's real state is unknown, wire the switch as an **observation**
first: a step with `continue-on-error: true`, so the answer lands in the log
while the required check stays independent of it. Promotion is then deleting
one line, and the same run history tells you whether promoting is honest. (This
is step-level `continue-on-error` on an ordinary test failure, which GitHub
covers; it is not the job-level timeout gamble warned about above, where a
timeout surfaces as *cancelled* rather than *failed*.) `web-plugins.yml`
already uses the non-gating-probe shape on its Linux leg for the same reason.

The self-hosted macOS leg is selected with `matrix.key == 'macos' &&
runner.environment == 'self-hosted'`. The second clause matters: when
`PULP_LOCAL_MACOS_RUNS_ON_JSON` is unset the leg falls back to hosted
`macos-15`, which has no representative GPU and must not opt in.

### Where to read what did NOT run

`build.yml`'s ctest call passes `--output-junit`, and an `if: always()` step
turns that report into a job-summary table of every `notrun`/`disabled` case.
Read it before concluding a green `macos` check means the suite ran: ctest
returns 0 whether every test passed or every skip-capable test declined, so the
required check is green either way and the table is the only place the
difference appears.

Two traps in reading it:

- The table's population is what ctest **attempted**. `ctest -N` is the control
  for what is **registered**, and the step prints both. A gap between them is
  real information rather than a fault: label exclusions, `--exclude-regex`, and
  configure-time absence remove tests from the report entirely, and a test that
  was never configured is not a skip at all.
- ctest's `<skipped message=...>` is the mechanism, not the reason. It reads
  `SKIP_RETURN_CODE=4` for every Catch2 skip in the suite. The author's reason
  lives in the captured console output, under `<file>:<line>: SKIPPED:` /
  `explicitly with message:`, which is where `tools/scripts/ctest_nonruns.py`
  recovers it from. A row that shows the bare mechanism is a non-Catch2 skip,
  typically a script exiting `SKIP_RETURN_CODE`.

The step asserts nothing, deliberately. Skipping is frequently correct (no GPU,
no device, no vendor SDK, wrong platform) and a rule that made skips fail has
already caused an iOS-gate outage once; the defect being addressed is
invisibility, not skipping. In test source the corresponding rule is that an
unmet precondition uses Catch2's `SKIP()`, never `SUCCEED`/`WARN`/a bare
`return;`, all of which leave the case passing and therefore invisible here.
`tools/scripts/check_skip_not_pass.py` enforces that mechanically.

## A ctest SKIP is green, so a test that never ran reads as a passing one

`SKIP_RETURN_CODE` is the right tool — a test needing a GPU, a device, an absent
platform or a vendor SDK should skip rather than fail — but the required `macos`
check reports the skip and the pass identically. A suite that has never executed
once therefore looks exactly like a suite that executes and passes on every PR,
and a real failure inside it is invisible for as long as the precondition is
missing.

`build.yml`'s non-Windows test step makes the non-runs readable without making
them fail: `--output-junit` writes a report, and an `always()` observation step
renders the `notrun` tests — name, skip reason, labels, and the skipping
command's output — into the job summary, with the XML kept in the
`ctest-logs-<key>` artifact on green runs too. Same shape as the GPU-adapter
observation above: `continue-on-error: true`, records the answer, asserts
nothing.

The renderer is `tools/scripts/ctest_nonruns.py`, shared with local artifact
inspection and registered in `docs/status/tools.yaml`. Pass an explicit CTest
JUnit path and `--json` for bounded structured non-runs, counts, and the input
digest. Pass `--baseline <known-good.xml>` to surface duplicate-safe status
transitions and cases present in only one artifact. Same-name duplicates are
compared as status-count groups, never guessed per case. CI publishes the v2
JSON beside the original XML in each non-Windows `ctest-logs-<key>`. Exit 0 means the observation is
readable, even when tests failed or skipped; exit 2 means unavailable/incomplete
evidence, not a CTest verdict. Empty reports never claim that every test ran.
A leg whose full suite was skipped (a pull-request head on the fast tier, a
build that stopped first) has no `ctest.junit.xml` by design; the step then
passes `--fallback <ctest-pr-fast.junit.xml> --not-run-reason ...`, so it
observes the fast tier's report or records `observation: not_run` with the
reason and exits 0. Before that, every fast-tier PR head carried a red
`exit code 2` annotation that meant nothing. A suite that ran and left no
report still exits 2. No
test is executed, provisioned, or selected by this helper.

Four things bite when touching this:

- **The `--output-junit` path must be ABSOLUTE.** With `--test-dir`, ctest
  resolves a relative report path against the *build dir*, so
  `--output-junit "$PULP_BUILD_DIR/ctest.junit.xml"` lands at
  `$PULP_BUILD_DIR/$PULP_BUILD_DIR/ctest.junit.xml`. Nothing errors, and the
  upload step's `if-no-files-found: ignore` swallows the miss — the observation
  silently observes nothing.
- **The report's status vocabulary is `run` / `fail` / `notrun` / `disabled`.**
  A failing test ran; only `notrun` and `disabled` are non-runs. Filtering on
  `status != "run"` files every failure under "did not run".
- **`ctest -N` is the control for the flag itself.** It is the registered
  population; the report's `tests=` is the attempted one. Any gap is created by
  `-LE` label exclusions, `--exclude-regex`, or configure-time absence, which
  remove a test from the report entirely — a strictly larger blind spot that a
  JUnit report cannot see. No `<testcase>` entries provides no execution
  evidence; it can also be the honest result of an empty selection.
- **Never turn exit 77 into a failure to make a skip visible.** That is what
  `tools/scripts/test_ios_gate_skip_contract.py` exists to prevent, after doing
  it in the Build step took the iOS gate out. Visibility and enforcement are
  separate changes; make the skip readable first, and promote only against a
  measured population.

### Exact GPU-audio SDK artifacts

When `agent-capability-installed-sdk` is required for an ARM64 macOS capability
change, a run that builds (a merge group, a dispatch without `pr_number`, or a
full-lane pull request) installs the tested Release build and publishes
`pulp-gpu-audio-sdk-<sha>-macos`. The archive and adjacent JSON receipt contain
the same checkout's `PulpConfig.cmake`, public headers, libraries, source SHA,
and per-file hashes. Downstream validation must use that exact prefix and the
receipt's `source_sha`; a build-tree target check or an unbound SDK directory is
not installed-SDK evidence.

**An upload reset after green tests is not a test failure.** `ECONNRESET` from
`actions/upload-artifact` has failed the required gate on m5 after every test
passed. The `ctest-logs-<key>` upload is now `continue-on-error` (a missing
log artifact on a green run means the upload failed); the SDK upload retries
once after 90 s with `overwrite: true` and only then fails the job, because a
green job must imply the artifact exists.
Before making any other upload non-gating, map its readers first. The macOS
`plugins-<key>` bundles have none, and the `ios-gate-ok-<digest>` marker only
saves a rebuild, so both are `continue-on-error`. Receipts and A2T evidence
are read by merge decisions and must keep failing the job.

**Configure should not clone.** `setup.sh` primes every dependency
`PulpDependencies.cmake` fetches unconditionally into the shared FetchContent
cache, at CMake's exact `GIT_TAG` and in the directory its
`pulp_register_fetchcontent_source` REF names. Configure-time clones have no
retry, so a `Failed to clone repository` / `Could not resolve host` in a
configure log (often the iOS-simulator configure, which resolves dependencies
a second time) means a new unconditional `FetchContent_Declare` was added
without a registration and a `setup.sh` priming call.
`test_setup_source_cache.sh` fails on that drift, and on any `setup.sh` curl
that lacks `--retry-all-errors`.

### Per-commit `pulp-view-audio` archives are immutable release assets

`view-audio-archive.yml` runs only when dispatched on `main` and builds only
the commit it runs on, so the commit a consumer re-pins to is whichever `main`
commit was dispatched. For each platform it publishes
`libpulp-view-audio.a`, its manifest, symbol floor, floor-gate verdict,
`SHA256SUMS` and the Sigstore bundle as an immutable prerelease: darwin-arm64
at `artifact/pulp-view-audio/<sha>`, and the Linux and Windows platforms at
`artifact/pulp-view-audio-<platform>/<sha>` (the Windows asset is
`pulp-view-audio.lib`). Things that look optional are not:

- **The Windows floor gate checks less.** It compares MSVC names that
  `pulp-view-audio.lib` defines with names the checked libraries leave
  undefined. The copied-RTTI half reads Itanium names and weak `W`/`V`
  letters, so on COFF it flags nothing.

- **The Windows symbol tools are looked up before the build.** `windows-2022`
  has no `llvm-undname` on `PATH`. `view_audio_archive_manifest.py msvc-tools`
  takes `llvm-nm` and `llvm-undname` from `PATH` or Visual Studio's LLVM
  folder, and demangles with the default MSVC toolset's `undname.exe` when
  there is no `llvm-undname`. It installs nothing. `undname.exe` takes names as
  arguments and prints a different format from `llvm-undname`, so the two have
  separate parsers, and a symbol floor's text depends on which one ran.
- **One release per platform, listed in `PLATFORMS`.** The table in
  `view_audio_archive_manifest.py` holds the tag prefix, archive name and
  runner, and the build and publish matrices come from it; a new platform is a
  row there plus its object format in `object_platform()`. A shared release
  would let one failed platform block the rest, and an immutable release can
  never take a late asset. The prefixes are siblings because git cannot hold
  both `artifact/pulp-view-audio/<sha>` and a ref below it. `publish` runs past
  a failed build on purpose: that platform uploaded no artifact, so its leg
  stops at the download.
- **An archive only fits its own platform.** GNU `nm` cannot read a Mach-O
  archive, and libc++ and libstdc++ mangle differently, so a Linux package
  needs a Linux archive. The manifest records `platform`; `describe`, `verify`
  and `verify-release` read the machine from every object and refuse another.
  `--platform` defaults to darwin-arm64, the only platform allowed a manifest
  without the field, because the first releases predate it.
- **There is no commit input, on purpose.** An input naming the commit to
  check out made CodeQL's cache-poisoning query fire on the build job (a
  default-branch job running a checked-out tree that an input chose), and
  validating the input in an earlier job did not change that. Building
  `github.sha` removes the input, so an archive exists only for `main` commits
  someone dispatched it on. It has no push trigger on purpose: a prerelease per
  `main` push would also crowd SDK versions out of `pulp sdk`'s release list.
- **The build job must never touch the Actions cache.** It runs this commit's
  `setup.sh` and build in a job whose actions can write the default branch's
  cache scope. A contract test fails on any `actions/cache`, `setup-*` action
  or cache input in that job.
- **The Windows rebuild reuses the build path.** MSVC writes each object's
  absolute `.obj` path into its `.debug$S` section, so two build directories
  never give the same `.lib`, on x64 or ARM64. The first build moves aside, the
  second runs at the same path, and `describe` records `same-path-rebuild` from
  the moved directory's own `CMakeCache.txt`. `verify` accepts that kind for
  Windows platforms only. The build path is therefore part of the recipe.
- **`ZERO_AR_DATE=1` is load-bearing.** Apple `ar`/`ranlib` stamp member and
  symbol-table times. The workflow's `rebuild` field records a second clean
  configure and build of the same checkout into a separate build directory on
  the same runner (`kind: separate-build-dir`); without the variable that
  second archive differs. It says nothing about another runner image.
- **The floor and the dependency gate count weak symbols differently, on
  purpose.** Both read `nm` through `tools/scripts/nm_symbols.py`. The floor
  is a contamination check and uses `defined_any()` (every type but U/w/v, so
  weak `W`/`V`, GNU unique `u` and indirect `i` all count): a class's typeinfo
  or vtable is often weak and is still the archive's. The closure gate uses
  `defined_strong()`, because two archives emitting the same inline function
  do not depend on each other.
- **A consumer must check the ref and the manifest, not just the signature.**
  `view_audio_archive_manifest.py verify-release --dir <assets> --source-sha
  <sha> --repository Generous-Corp/pulp --platform <platform>` is the whole
  check in one command, and
  the publish job runs it on the staged draft before publishing. It runs `gh
  attestation verify` on all five attested files with `--bundle` (the only
  reason it works without a token), `--source-ref refs/heads/main` (the only
  thing that rejects a modified copy of the workflow dispatched from a branch)
  and `--source-digest <sha>`, then `verify` with the floor, the gate output,
  `--require-gate-pass` and `--require-identical-rebuild`, which carry what the
  signature alone does not.
- **Build and publish are separate jobs.** The build job has `contents: read`
  and no token or OIDC grant, so nothing `setup.sh` fetches can sign; the
  publish job re-verifies the uploaded bytes before attesting them. A failing
  floor gate, or a rebuild that is not byte-identical, stops in the build job
  before any tag exists.
- **The tag must stay outside `v*`, and is therefore unprotected.** `v*` is the
  protected release-tag ruleset and the trigger for `release-cli.yml` /
  `sign-and-release.yml`; a tag such as `view-audio-...` would match that glob.
  Because `artifact/*` has no ruleset, the publish job refuses an existing tag
  or draft that does not point at the commit (or a draft with unexpected
  assets), creates the tag itself, verifies the staged draft (tag, exact
  assets, attestation of what was downloaded back) and only then flips
  `--draft=false`; `immutable: true` can only be checked after that flip. A
  run that finds the commit already published verifies that release instead
  of trusting it. Keep the release a prerelease with `--latest=false` so
  `/releases/latest` and `pulp upgrade` never see it.
- **Never delete one of these releases.** A published immutable release burns
  its tag name forever; the workflow refuses to rebuild a commit that already
  has one, because a second build on a newer runner image is different bytes.
  Downstream identity is the attested manifest, not a rebuild.

### Proving a configure never asked for a dependency

`.github/workflows/dependency-requests.yml` checks that a Pulp-only configure
(GPU off) requests no UI stack: no Skia, Dawn, wgpu-native, Vellum, RmlUi, Lua
or FreeType. Don't replace it with a download log. A shared FetchContent cache
satisfies a request without downloading anything, so "nothing was downloaded"
reads the same whether a dependency was unneeded or already cached.
`tools/ci/dependency_request_recorder.cmake`, injected with
`CMAKE_PROJECT_TOP_LEVEL_INCLUDES`, logs what was REQUESTED instead.

Three things it cannot see on its own:

- **CMake skips the provider for a `FETCHCONTENT_SOURCE_DIR_<NAME>` override**,
  which is exactly how `setup.sh` wires in the shared source cache. An
  end-of-configure pass records those, but only for dependencies that were
  actually populated.
- **Script provisioning and `file(DOWNLOAD)`** are logged only where the
  project calls `dependency_request_recorder_note()`. Skia and Dawn do.
- **An empty log is exit 2, not a pass.** Every real configure requests
  something, so an empty log means the recorder never ran.

The job's second configure is the control: GPU on, with
`PULP_SKIA_AUTOFETCH=OFF` so it skips the download. It must show Skia and
WebGPU. A forbidden-list pass without a green control proves nothing.

The Pulp-only configure runs under `tools/ci/run_without_network.sh` (a fresh
network namespace on Linux, `sandbox-exec` on macOS), so a download path that
makes no note fails instead of passing unseen. Two controls go with it:
`--probe` must see github.com blocked inside and reachable outside, and a GPU
configure against an empty `PULP_SKIA_CACHE_ROOT` must fail at the Skia
download. Be precise about what this proves. The configure downloads
nothing, but the bootstrap step before it (`setup.sh --deps-only`) still primes
the shared caches with the network on, so it is not proof that a dependency
was never fetched on the runner.

### Provisioning a skipped dependency is a SEPARATE decision from reporting it

Making a skip visible is safe. Removing the skip is not, and the two must not
ride in one change — the second can redden the required gate for the whole
fleet while the first reddens nothing.

`pulp-rust-gpu-trace-analysis-integration` is the worked example. It is the only
registration that runs the GPU trace-analysis acceptance tests, and it skips
whenever the pinned `trace_processor_shell` is absent, which is always: nothing
in `.github/**` or `.shipyard/**` installs it (0 files mention
`PULP_TRACE_PROCESSOR`, `trace fetch`, or `trace_processor_shell`, against a
control of 79 workflow files matching `runs-on`).

One measured run with a `pulp trace fetch` step added established the facts,
and they are worth keeping even though the step was withdrawn:

- **The Studios can reach the download.** `pulp trace fetch` returned success on
  `studio-pulp-gate-01`. Network access was never the blocker.
- **29 acceptance tests execute once provisioned; 28 pass.**
- **One fails**: `untagged_tooling_failure_cannot_hide_behind_a_tagged_healthy_probe`,
  and it fails on `main` independently of any branch. So provisioning the
  dependency turns the required `macos` gate red for every PR until that test's
  probe semantics are settled.

Hence: land the reporting, hold the provisioning until the failure it exposes
has an owner. A skip that is *reported* costs nothing; a skip that is *removed*
spends the fleet's merge capacity on somebody else's open question.

Note when reasoning about persistence: the required macOS gate is an
**ephemeral** lane (`tools/scripts/runner_topology.json` lanes[0]), a Tart clone
destroyed after one job, so nothing a job writes to `$HOME` — a fetched
`~/.pulp/tools/...` included — survives into the next run.

## Installing a test's dependencies proves nothing unless one test refuses to skip

The section above says a ctest SKIP reads as a PASS. The corollary bites on the
other side: *installing* the dependency those tests skip on is also invisible.
An install step that silently targets the wrong interpreter, or covers less than
the declared set, exits 0 and leaves every dependent test skipping — so the lane
reports green twice, once for the install and once for the tests that never ran.

Three things make that failure mode concrete, and the third is the only real fix.

**The interpreter must be the one CMake configured, not the one the shell
resolves.** ctest launches a Python test through `Python3_EXECUTABLE`, which
`find_package(Python3 COMPONENTS Interpreter)` baked into the cache at configure
time. A runner can easily carry several interpreters, and `python3 -m pip
install` in a workflow step resolves whichever is first on `PATH`. Read the
cache entry instead and install into that:

```bash
py="$(sed -n 's/^Python3_EXECUTABLE:[^=]*=//p' "$PULP_BUILD_DIR/CMakeCache.txt" | head -1)"
```

Fail the step when that comes back empty rather than falling back to `python3`:
a fallback is exactly the silent no-op this is guarding against. Note also that
nothing in `build.yml` runs `setup-python`, so the interpreter is the runner's
own — there is no pinned version to reason from, only the cache entry.

**The declared set is wider than any single skip message admits.** A skip
message names the dependency its *guard* checked, which is the first guard, not
the last. The motion visual self-checks guard on Pillow and say so, then call an
analyzer that imports numpy, Pillow **and** `skimage.metrics.structural_similarity`
before it will run. Installing what the message named moves them from a Pillow
skip to a scikit-image skip: still `notrun`, new message, no progress. Install
from the declared file (`tools/motion/visual/requirements.txt`, which
`tools/deps/manifest.json` already carries and audits) rather than from a
hand-listed pair read off a skip line.

**CI installs the lock, not the ranges.** After the no-network
`--dry-run --no-index` satisfied check (which still runs first and ends the
step when the floor is already met), `build.yml` installs
`tools/motion/visual/requirements.lock` — the `pip-compile --generate-hashes`
resolution of `requirements.txt` — under `--require-hashes`. Adding a
requirement means regenerating the lock (command in its header);
`test_visual_python_deps_step.py` fails if a declared name is missing from it or
a pin lacks a hash. The step installs from a host wheelhouse first when a tartci
guest declares `TARTCI_PIP_WHEELHOUSE`, then from the index with three spaced
attempts. A `Tunnel connection failed: 403 Forbidden` in this step is the guest
egress relay refusing PyPI, not a package problem: 27 m5 gate jobs failed that
way on 2026-09-22/23 until tartci allowed `pypi.org` and
`files.pythonhosted.org`. PEP 668 is probed once (`EXTERNALLY-MANAGED` beside
the stdlib) rather than by retrying each install, so an index outage is not paid
twice per attempt.

**Crates and Chrome are fetched before the build, not inside it.** A red
`macos` whose Build or `pulp-rust-*` ctest shows `Could not resolve host:
index.crates.io` / `static.crates.io`, or whose Chrome step exits 6 or 56, is
the gate VM's network, not the diff. `Fetch pulp-rs crates` runs `cargo fetch`
on `experimental/pulp-rs/Cargo.lock` with three spaced attempts and only warns
on exhaustion; `PULP_CARGO_NET_OFFLINE=1` (repo variable, off by default) then
exports `CARGO_NET_OFFLINE=true`. The Chrome download uses
`--retry-all-errors`, because plain `--retry` skips resolve and reset errors.
`test_build_fetch_resilience.py` fails on a `curl` in the build job without
`--retry-all-errors`, so a new unretried download cannot creep back in.

**Required workflows retry pip and git through `tools/ci/net-retry.sh`.** The
same test fails on a `pip install` or `git fetch`/`git clone` in
`vellum-freeze-check.yml`, `vellum-trusted-gate.yml` or `version-skill-check.yml`
that neither goes through the helper nor sits in a step with its own
`for attempt` loop. Wrap only the network command, never a check whose failure
is a verdict. Watch out: a job that checks out a different commit than the
workflow file came from (the trusted merge-group job checks out
`merge_group.base_sha`) cannot call a helper this PR adds, because the base
commit predates it; the first merge group would fail with `No such file`. Keep
such retries inline. The macOS ccache step uses an installed ccache (the gate
golden bakes it) and never calls `brew install` then.

**apt installs in workflows go through `tools/ci/apt-install-retry.sh`.** A
mirror publishing a security update mid-job leaves the fetched index pointing at
a 404 `.deb`; the helper reruns `apt-get update` and retries the install, 3
attempts (`test_apt_install_retry.py` stubs `apt-get` to prove it). Call it with
`sudo`. A step that runs before checkout (the `release-cli.yml` container
pre-setup) carries the same loop inline as `apt_install`.

**A deleted `gh-readonly-queue/...` branch is `merge group gone`, not a red.**
`hydrate_gpu_provenance_commits.py` prints a `::notice::` for it and falls back
to the event commit; only other fetch errors print `bounded fetch failed`.
Before attributing a hydrate-step red to a vanished queue branch, check that the
run's workflow commit carries the event-commit fallback at all.

Every job that runs a broad ctest installs the set through
`tools/ci/install_visual_python_deps.sh <build-dir>`; a workflow that runs ctest
without it makes `visual-python-deps-present` red in every run (the sanitizer
jobs did, main-wide). The Shipyard `mac` lane runs ctest outside any workflow,
so it calls the script at the end of its macOS configure stage in
`.shipyard/config.toml`. `test_visual_python_deps_step.py` pins both the
script's behaviour and which jobs and lanes call it.
`relay_contract_check.py` scans a shell script a gate step runs (`bash
tools/...sh`) as part of the step, so moving the install into the script kept
`pypi.org` derived; without that, the relay contract would have stopped
requiring PyPI egress for the gate.
Comments are stripped first (comment lines and a trailing `#` that starts a
word outside quotes), so a script, URL or package manager named only in a
comment never adds a required host.

`test-pch-wiring` reads compile flags back from the generator. Ninja lists one
compile line per object; the Makefile generator, which the hosted sanitizer jobs
use by default, writes a target's PCH flags per object as a `# PCH options:`
comment in `flags.make`, not in `CXX_FLAGS`. Reading only `CXX_FLAGS` reported
every consumer of a correctly wired Makefiles tree as "flags name no PCH".

**One registration in the set must not be allowed to skip.** Everything above is
still unfalsifiable on its own — a wrong interpreter and a short dependency list
both produce a green step. `visual-python-deps-present` exists for that: it
imports every distribution the requirements file declares, carries **no**
`SKIP_RETURN_CODE`, fails when any are missing, and names all of them in one run
rather than one per round trip. It also fails when the requirements file is
absent or declares nothing, so an emptied file cannot pass it vacuously. Its own
coverage (`visual-python-deps-selftest`) is deliberately pure stdlib: the
selftest of the one check that must not skip must not acquire a dependency that
could make it skip.

The general shape, worth reaching for whenever a lane's health depends on
something being installed: pair the provisioning step with one non-skippable
test that asserts the provisioning worked. The install step reports that it ran;
only the test reports that it landed.

**Build-time npm is installed before the build (`PULP_OFFLINE_BUILD`).** The
Three.js bundler used to `npm install` esbuild mid-build whenever
`tools/scripts/node_modules` was absent, which on an ephemeral gate VM is every
run; a `getaddrinfo ENOTFOUND registry.npmjs.org` then red the required `macos`
check as an iOS compile gate exit 65 (3 jobs, 2026-09-27..29, m1/m3/m5). The
build job now sets `PULP_OFFLINE_BUILD=1` (bundler exits 3 naming
`npm ci --prefix tools/scripts` instead of fetching) and the **Install
build-time Node dependencies** step runs `npm ci` from the lockfile with three
spaced attempts before **Build**. An npm error in that step is the registry or
the guest's egress, not the diff. Any new build step or ctest that fetches must
follow the same split: provision in a retried step, refuse under
`PULP_OFFLINE_BUILD`. Known remaining in-build fetches: cargo (Rust CLI build
and `pulp-rust-*` cargo ctests pull crates) and the iOS gate's Skia simulator
slice (`fetch_skia_for_release.py`, which retries transient download errors
itself but is fetched fresh into the gate build tree each run).

## A gate that could not RUN must block — `.githooks/pre-push` used to pass it

Every gate script here fails closed on its own: a missing or unreadable config
exits **2**, having checked nothing. The hook then threw that away. Each gate's
catch-all branch was

```sh
case $? in
    0) ;;
    1) fail=1 ;;
    *) echo "[pre-push] <gate>: internal error" >&2 ;;   # prints, does NOT set fail
esac
```

so any exit code above 1 printed a line and fell through **as a pass**. A gate
that could not find its config reported SUCCESS, which is indistinguishable in
the output from a gate that ran and was happy. That false green let a missing
version bump ride: no tag, no release.

The exit-code contract every Pulp gate now follows, and every caller must
honour:

| code | meaning | caller must |
|------|---------|-------------|
| 0 | ran, check passed | continue |
| 1 | ran, check FAILED | block — a real verdict |
| 2+ | **could NOT run** — config missing/unreadable, empty corpus, crash | **block** |

`.githooks/lib/gate-output.sh` exports `gate_could_not_run`; every catch-all
branch routes through it and sets `fail=1`. The gate's status is captured into
`$gate_rc` *before* `case` consumes `$?` — a branch that reads a bare `$?`
inside the `case` gets the wrong value, so `test_prepush_cannot_measure.py`
asserts the capture count equals the branch count.

Two things are worth knowing before you touch this:

* **`format_changed` is the one deliberate exemption.** It is advisory by
  contract and carries its own documented `3) SKIPPED` branch for a machine
  with no clang-format. The test pins it as the single exemption by name, so a
  future gate quietly adopting the old fall-open shape is a test failure rather
  than a silent drift.
* **Adding a gate means adding its blocking branch.** The test's control counts
  *both* halves (blocking + fall-open) and fails if the total drops below 20 —
  a regex that stopped matching would otherwise report "nothing falls open"
  over zero coverage, which is the same false green one level up.

The sibling shape is a gate whose *corpus* comes back empty.
`build_parallelism_guard` printed `OK — 0 build surface(s) bounded` and exited
0 when its sweep matched nothing — the reading it gives when pointed at the
wrong tree. An empty scan is not a clean scan; it now exits 2 naming what it
searched. When you write a whole-tree gate, decide explicitly what a zero means
and assert a floor.

Shipyard carries the same two scripts and had the same hook shape. Its copies
additionally hard-coded Pulp's `tools/scripts/versioning.json`, so a bare
invocation in *that* repo never found its config at all; they now resolve
`scripts/versioning.json` first and name every path searched on failure.

## An opt-in CMake flag hides tests more completely than any label

A `LABELS "slow"` exclusion at least leaves the test visible in a ctest listing.
A test registered inside `if(PULP_ENABLE_<FEATURE>)` on a lane that never sets
the flag is not skipped and not excluded — it is never registered, so it appears
in no output, no label names it, and no count changes when it disappears.

`PULP_ENABLE_SCENE3D` defaults OFF (`CMakeLists.txt`), and for a long time
nothing in `.github/workflows/` or `.shipyard/config.toml` set it. The whole
Renderer3D and scene3d surface — 205 tests — ran on no lane at all while the
required `macos` gate stayed green. `PULP_ENABLE_GPU` defaults ON, which is why
the neighbouring GPU tests never showed the same hole.

The check is one line, and it needs its control:

```bash
grep -rn "PULP_ENABLE_SCENE3D" .github/workflows/ .shipyard/config.toml   # 0
grep -rc "PULP_ENABLE_GPU" .github/workflows/build.yml                    # 2
```

Without the second line a zero is ambiguous between "not wired" and "bad grep".

`.github/workflows/scene3d-advisory.yml` now covers that surface: path-filtered,
advisory, `macos-15`, SCENE3D ON, not on `merge_group`. The `Vellum SDK
consumer` lane also turns SCENE3D ON, for `integrations/pulp-vellum-renderer3d`
(the scene3d renderer on gpu-runtime's device) and `integrations/pulp-vellum-scene`
(Vellum's Draco decoder behind the glTF loader hook): those packages refuse to
configure without `pulp::scene`. Three things about the scene3d lane
generalize to any lane you add:

- **`ctest -R` is case-sensitive** and `grep -i` is not, so a regex checked with
  grep can select far less than you think. `-R 'renderer3d|scene3d'` takes 144
  tests; `-R '[Rr]enderer3[Dd]|[Ss]cene3[Dd]'` takes 205. The short form exits 0.
- **An empty selection exits 0.** Pass `--no-tests=error`, *and* assert a floor
  on the count from `ctest -N`: the flag catches a selection that matched
  nothing, the floor catches one that merely shrank.
- **A hosted runner has no representative GPU**, so the lane is only as honest
  as the tests' capability guards. A guard that calls `SUCCEED()` on absence
  reports a pass for a case that never ran; `SKIP()` reports Skipped, because
  `PulpCatch.cmake` sets `SKIP_RETURN_CODE 4` for any suite that does not opt
  into `SKIP_IS_FAILURE`. Check that before trusting a new lane's green.

**The private `planning/` submodule is unavailable to every hosted lane by
construction** — `submodules: false` appears throughout `.github/workflows/` and
`submodules: true|recursive` appears nowhere. A test that reads from it can only
be excluded, never fixed, on such a lane. Check the *transitive* dependency: of
the two `scene3d-native-slice-handoff` tests, only one names the plan file in
its ctest arguments; the other reaches it through a verifier that hardcodes the
path, so excluding the obvious one alone leaves a permanent red.

## The iOS AUv3 editor proof runs on a hosted Mac and is advisory

`ios-auv3-vellum-simulator.yml` runs nightly, by hand, and for pull requests
that touch the iOS extension path. It needs a simulator that takes touches, so it
uses the hosted `macos-26` image. Read `ios-auv3-proof/` in its artifact first: the
pictures and `test-good.log` separate a broken editor from a simulator that did
not start. `PROOF-FAIL` lines in the two broken builds are expected.

## The iOS gate is skipped on a trusted digest receipt — watch the control

The Build step skips the iOS compile gate when `tools/ci/ios_gate_digest.py
decide` finds a PASS receipt (`ios-gate-ok-<digest>`) for the exact input
digest written by a TRUSTED run: this repo's `build.yml`, `merge_group` or
same-repository `pull_request`, marker naming the same digest and run
(decisions contract row 23). One run id in ten and every schedule/push run is
a control that runs anyway; any lookup error runs it, and says so: a failed
request reads `receipt lookup failed: <status>` (summary, an
`ios-gate-receipt-lookup` warning, and `lookup_error` in the notice), never
"no trusted receipt". Receipt artifacts must be downloaded through
`protected_merge_receipt.download_archive()`: the archive URL redirects to blob
storage, and plain `urllib.urlopen` forwards the Bearer token, which the blob
host rejects with 401 on every download. `pulp-ios-gate-shadow/v1`
notices record `skipped` / `control_run` / `would_skip` / `run`, then
`ran_ok` / `ran_failed`. A `control_run` or `would_skip` followed by
`ran_failed` means the input set missed a file: set the repository variable
`PULP_IOS_GATE_DIGEST_MODE=shadow` (no workflow edit), widen `INPUT_PATTERNS`
/ `CONFIGURE_REACHED_DIRS`, then re-enable. The set must stay a SUPERSET of
what the gate reads: anything the gate or its configures execute (the GPU
leg's AUv3 post-build runs `tools/scripts/bundle_threejs_for_jsc.mjs`, which
`npm install`s from `tools/scripts/package-lock.json`) belongs in it, and a
narrowing change needs a new shadow window. The gate's own network fetches
(npm, Skia) are NOT inputs; a same-digest fail-then-pass is a flake, not a
missing input, when the log shows a fetch error.

## Per-test receipts are a shadow; `would_skip_failed` is the number

`tools/ci/test_receipts_shadow.py` (a fourth instrument in
`merge_group_shadows.py`) keys every ctest entry on its executable, named
files, properties, toolchain, CI policy, and declared inputs (script tests) or
runtime surface + build products (compiled tests — they read the source and
build trees through `PULP_SOURCE_DIR`/`PULP_BUILD_DIR`, which their bytes do
not capture). Merge-group runs upload `test-receipts-macos`; each run reports
what the last 20 trusted receipts WOULD have skipped. Nothing is skipped. The
always-run rules (drift/lint/guard/probe names, `pr-fast`/GPU/host labels,
top-level-directory declarers, unkeyed tests, recent failures) and the forced
full run on a CMake change or control run id are the contract any enforcement
inherits. Do not enforce while `would_skip_failed` is ever nonzero or binary
identity (`binary_identity_shadow.py report`) is below ~100%: an unreproducible
binary only means zero hits, but a missed runtime input means a false skip.

The shadow step sits on the required merge-group job's critical path (about
3.2 min median). Only binary identity's hashes (`our-identity.json`) and the
receipts' keys (`test-keys.json`) feed the reuse record; the affected-test and
flake-exoneration instruments only annotate. Before moving or dropping any of
them, read the `merge-group shadows timing:` line the runner prints after its
summary (each instrument's wall seconds, also flushed as `<label> took <s>s`
when it finishes), not the step total.

## Compiled tests declare runtime data with `pulp_test_data()`

A compiled test that opens checkout files at run time (fixtures, schemas,
scripts it shells out to) reads inputs no build edge records, so a result
keyed on build inputs alone would reuse a verdict whose data changed.
Declare the reads next to the registration in `test/cmake/*_tests.cmake`:
`pulp_test_data(<suite-or-exe> PATHS <repo-relative files, dirs, globs>)`
(`tools/cmake/PulpTestData.cmake`). It defines `PULP_SOURCE_DIR` for that
suite's sources (grouped members: only their own sources), so drop the
`COMPILE_DEFINITIONS PULP_SOURCE_DIR=...` it replaces, and every path must
match something at configure or configure fails. The generator folds the
configure evidence into the same `test/ctest_script_inputs/` under
`executables` (`kind: compiled`); regenerate it as for script tests.
A source that names `PULP_SOURCE_DIR`, `test/fixtures`, or a definition
pointing into the checkout, with no declaration covering it, marks its
executable `data: undeclared` (the shadow selects it on every change). The
pr-fast `script-test-inputs-drift` check fails a PR head that adds a NEW
undeclared source (one not undeclared in the base list); the backlog can only
shrink. A test that reaches its data through its own definition
(`PULP_REPO_ROOT`, a fixture-dir macro, a walk up from its working
directory) declares with `NO_DEFINE` so its flags stay identical. Never build
a fixture path from `__FILE__`: the self-hosted Macs set ccache `base_dir`,
which rewrites `__FILE__` relative to the compiler's cwd (Ninja's build
tree), so `path(__FILE__).parent_path()` becomes `../test` and resolves only
from `build/`, never from `build/test` where ctest runs. Hosts without
`base_dir` (GitHub runners) keep the absolute path, so only the local lanes
fail. Use `pulp_test::fixture_root()` (`test/support/fixture_root.hpp`, which
checks the root holds `test/` and names it and the cwd when not) with the
`PULP_SOURCE_DIR` definition; the `test-file-paths-lint` ctest rejects
`__FILE__` path forms under `test/`.
`SOURCES` narrows a declaration to some of an executable's sources (a group
or multi-source target), and `NONE` records a reviewed source whose
`test/fixtures` text is only a comment or a temp-staged fixture. A test that
spawns the `pulp` / import-design CLI or a compiler against the checkout
stays undeclared: the child's reads are not the test's to bound. Declare only what the code opens: a test that hands the whole
checkout to a CLI subprocess or doctor walk is not boundable and stays
undeclared. Declaring a subset is worse than not declaring, because it
makes an unsound key look sound. Count with
`script_test_inputs.py --build-dir <dir> --data-summary`.

A compiled test that runs or loads another target this tree builds (a CLI,
tool, fixture executable or MODULE) declares it with
`pulp_test_spawns(<test> <target>...)` (same module). Never write
`if(TARGET <tool>) add_dependencies(...)` in `test/cmake`: the test directory
is read before `tools/cli`, `tools/import-design` and `examples/`, so the
guard is false and the edge silently never exists (cli-import-design ran
against whatever pulp-cpp was lying around for that reason).
`pulp_test_spawns` adds the edge once the whole tree is read. The configure
fails when a definition names `$<TARGET_FILE:x>` without an edge to x.
`script_test_inputs.py` scans each test's sources and the `test/` headers they
include, comments stripped, for process API calls and for runtime loads
(`PluginSlot::load`, the CLAP bundle scanner, `dlopen` and its shim,
`LoadLibrary`, `CFBundle`). One with no edge and no reviewed
`pulp_test_spawns(<test> NONE REASON "<why>")` (it starts only system tools, a fork of
itself, or an in-process plugin) is `spawns: undeclared`, and the shadow
never skips it. The REASON is required at configure time and must state a
claim; a NONE test that reads a build-path environment variable or walks a
build directory also needs a review in `tools/ci/spawn_none_build_path_reviews.json`.
A public function that reaches a loader must itself be in `LOAD_APIS` or in
`tools/ci/load_api_exemptions.json` with the mechanism that covers it. Pass a built artifact's path in from
CMake (`$<TARGET_FILE:x>`, or the bundle path beside its edge); never find it
by a path relative to the working directory. pulp-test-host's PulpSynth case
did that and silently skipped for its whole life. The scan cannot see a
spawn inside linked library code (the MCP audio tools shell out from
tools/mcp), and "declared" means one edge, not all of them, so read what a
test runs before marking it. The MCP audio tests now stage this build's CLI
under a temp project root (`CliProjectRoot`) and assert text only a real run
prints.

One edge is not enough. Configure writes
`<build>/test/test-data/runtime-targets.json` (every program or module the
tree builds, by artifact file name, with its own runtime targets). The scan
checks every string-literal path component in a spawning test's code that
names one of those artifacts (`"pulp-cpp"`): it must be reached by an edge,
directly or through a program the test runs, or be reviewed with
`pulp_test_spawns(<test> NOT_RUN <target>...)` (named but never run, e.g. a
fake staged at the real tool's name). Otherwise the test is `spawns:
undeclared` with `unmatched_programs`. A built test whose declared tool this
configuration does not build is recorded as `absent_spawns`, named in the
configure output, and stays undeclared there; Linux and Windows build fewer
tools than macOS, so the same test can be declared on one and undeclared on
another.

## Script tests declare inputs in `test/ctest_script_inputs/`

**The list is one fragment file per entry, not one document.**
`tests/<slug>.json` holds one script test, `executables/<slug>.json` one
scanned test executable, `meta.json` the schema
(`tools/scripts/script_inputs_store.py`). The single generated file was the
most conflicted path in the repository (75 commits on main in one week);
fragments let two PRs that add different tests merge without a conflict.
Every reader goes through `script_inputs_store.load()` / `load_ref()`, which
assemble the combined document and fall back to the old single file at
revisions that predate the split. A fragment named for the wrong entry, a
stray file or a conflict marker raises `StoreError`, and the drift check
fails closed on it (`cause_class=INCONSISTENT_FRAGMENTS`). A conflict in a
fragment means both PRs changed the SAME test: regenerate, never hand-merge.
**Never re-create `test/ctest_script_inputs.json`.** `hotspot_edit_guard.py`
(pre-push, `gates.sh`, and the pr-fast `hotspot-edit-guard` ctest that
drift-fast runs) refuses any branch that adds or modifies a path registered
in `tools/scripts/hotspot_edit_guard.json`, and the drift check refuses the
single file beside the directory (`cause_class=AGGREGATE_REINTRODUCED`). A
branch cut before the split that edited the old file: merge `origin/main`,
take main's deletion, then `--write`. Register another aggregate in the
guard only after its fragments exist, or every legitimate edit is refused.

The build graph cannot see what a Python, Node or shell ctest reads, so the
affected-test shadow used to count all ~400 of them affected on any script
change (44% of gate test-seconds). `tools/scripts/script_test_inputs.py`
generates their inputs (Chromium's `.pydeps` pattern) and the pr-fast
`script-test-inputs-drift` check is DIFF-SCOPED: it fails a PR head only for
drift in scripts the PR's own diff touches (entry script or a listed input;
base = `origin/$GITHUB_BASE_REF`, or `HEAD^1` in a merge group) and reports
drift from main's own movement as an advisory note. A generated file drifts
every time main moves; failing every PR for someone else's script was a
treadmill. Regenerate with `--write` against a configured build dir and
commit the file; `--check --full` shows every stale entry.
A test the generator cannot bound (cmake-driven, no command) has no entry
and stays fail-closed; do not hand-edit entries to make a test look narrower.
A file at the repository root (the root `CMakeLists.txt`) is listed only when
the test declares it in a module-level `DECLARED_SCRIPT_INPUTS` tuple: a bare
name in a literal is usually a fixture's own file, so it is never guessed.
**Never hand-edit `test/ctest_script_inputs/`; regenerate it with
`--write` against a configured `build-gate`.**
**Every PR that adds or changes a script-driven test must regenerate the
list** (`python3 tools/scripts/script_test_inputs.py --build-dir <dir>
--write`, then commit `test/ctest_script_inputs/`) as its LAST step;
the diff-scoped check fails the PR head otherwise and prints that command.
Run it after every rebase onto main too: main's new script tests are
advisory drift, but a rebase that touches one of yours is blocking.
The check blocks only on the PULL-REQUEST HEAD (pr-fast, every push, where
you see it); in a merge group it reports the same drift as a `::warning`
and lets the batch land, because ejecting a batch over a stale generated
list cost two groups on 2026-09-29 for a PR whose head predated the check.
`--write` does not depend on the local configure: a test registered from
`examples/**` (the gate builds `PULP_BUILD_EXAMPLES=OFF`; the scope comes
from `docs/status/consumption-profiles.json`) is dropped by its ctest
backtrace, and an entry script generated into the build tree is recorded as
`${CMAKE_BINARY_DIR}/...`, never under the build directory's name. An
examples-ON Debug `build/` and a Release examples-OFF `build-gate/` of the
same tree write byte-identical lists, so never hand-drop `auval-*` entries
or rename a build-dir path; if the two differ, the generator is wrong.
`PULP_SCRIPT_INPUTS_STRICT=1` makes it block anywhere.

Exception: `changed-surface-script-families-drift` is registered strict, so it blocks in
a merge group too. #13762 was fresh on its branch, and stale combined with main's
`a2t-repin-selftest` and `prepush-affected-tests` (they name the `tools/scripts`
directory, so they read the new `toolchain_guard.py`); the advisory group run let it
land and every later branch failed `gates.sh` "generated test manifests". If a
group is ejected on it, regenerate with `--configure-only --write` and push once.

## The affected-tests shadow annotation selects nothing

Merge-group `macos` jobs carry a `pulp-affected-tests-shadow/v1` notice
(`tools/ci/affected_tests_shadow.py`): the ctest entries the Ninja graph says
the change reached, plus `failed_outside_selection`. It is evidence for a
future selector, read as a count that must be zero over a long window, and
its fail-closed rules (CMake change selects all; script-driven tests are
affected whenever a script surface changed; a changed file no edge reads
selects all) are the contract any real selector inherits. The ctest step takes
no input from it; do not wire it into `-R`/`-L` without a contract decision.

A test that spawns another built program (pulp-cli, pulp-import-design, a
fixture runner) or loads a module at run time is reached only through the
`add_dependencies(<test> <tool>)` edge, which Ninja records as order-only and
the graph drops. `tools/ci/spawn_closure.py` reads that edge from the CMake
codemodel's `dependencies`, and any consumer of "which tests does this change
reach" (the shadow today) must go through it rather than walk the codemodel
itself. Give every spawned tool or loaded module an `add_dependencies` on its
test, or the closure cannot see it.

## The gate's "Hits: N / N (99.7%)" line is the host's history, not the job's

`ccache --show-stats` counts for the life of the cache directory, and the
gate VMs mount one directory per host. Across 13 merge-group jobs that each
compiled the same ~10k TUs the denominator ran from 4,315 to 67,142, so that
line cannot show a cold or poisoned cache on the job that printed it (the
09-26 poisoned-ccache incident, 18 red jobs on one host, was invisible in
it). Read the `ccache per-job:` line the same step prints instead:
`tools/ci/ccache_job_delta.py` diffs `--print-stats` snapshots taken before
and after the Build step. No per-job line means the instrument failed (exit
2), never that the cache hit; the cumulative line stays for continuity.
Typical healthy job: misses 13–315 of ~10k calls.

## A `continue-on-error` step's conclusion is not its outcome

The jobs API reports `conclusion: success` for a continue-on-error step that
FAILED; only `outcome` (visible to later steps' `if:`) says it failed. This
is how the PR-head receipt issuer failed on every full-suite run for days
("CTest selection lists a test twice", 21 duplicated ctest names) while the
API read success and the Publish step was merely "skipped": 12 runs should
have issued, 0 did, 0 annotations named why. Two rules follow. A
continue-on-error step must announce its own failure (`::warning` with the
reason plus a job-summary line; the receipt step now does). And when a
downstream step is unexpectedly skipped, read the upstream step's LOG, not
its API conclusion. The pr-fast `ctest-unique-names` guard now catches the
original cause on the PR head.

## Binary identity across VMs is measured, not assumed

`pulp-binary-identity-shadow/v1` on merge-group `macos` jobs compares the
group's own test-binary sha256 list with the PR head's receipt. Until
`tools/ci/binary_identity_shadow.py report` shows n >= 20 tree-identical
groups at ~100% identical, no design may assume two VMs link the same bytes;
a differing path names the linker input to normalise (embedded path, UUID,
timestamp) before any per-binary reuse is proposed.

## Per-test replay history lives in `reuse-record-macos`, not `ctest-logs-macos`

Entry-delta attribution uses main-push observations made before each merge
group's creation and recorded predecessor links to recover its historical batch
base. Today's main ancestry does not establish that base. Missing history stays
unknown. Input declarations, source scans, and deterministic tiers come only
from the tested checkout; an unavailable checkout cannot use its parent or
today's main as a substitute.


`ctest-logs-macos` expires in 7 days, and its `LastTest.log` is NOT the suite's:
every ctest call after the run (the `--show-only` listing, the GPU-adapter
probe) replaces that file, so the artifact holds only the last probe's block.
For outcome, attempts, duration and executable per test over 90 days, read the
`reuse-record-macos` artifact (`tests.jsonl`, `identity.json`, `job.json`;
`tools/ci/reuse_record.py`), which every `macos` job writes. `attempts` is null
where a `--repeat` suite left no log (the pull-request affected-test batches),
never guessed as 1. A missing record announces itself as `reuse-record NOT
written`; count those annotations before calling the record complete.

Link maps (`-DPULP_RECORD_LINK_MAPS=ON`) run through a linker launcher, so
two traps apply. `add_custom_command(TARGET ... POST_BUILD)` cannot attach to
a target from another directory, which is why the map is post-processed by
the launcher rather than a post-build step; and a launcher is copied into a
target when it is defined, so `PulpLinkMaps.cmake` must be included before
the first target (and before FetchContent). The launcher must exit with the
linker's status and fall back to the plain command whenever it cannot write
its record: recording may never fail a link.

`codemodel-<sha>.json` digests only named codemodel fields: never hash a raw
target record, whose `backtrace` indices move whenever an unrelated line of
CMake moves. A ctest registration belongs to the target whose artifact is its
`command[0]`; on an unbuilt tree Catch2 discovery has listed nothing, so every
compiled test is missing and only script tests (owned by no target) appear.

Key a generated file by its CONTENT, never its path: `configure_file` keeps
the path when VERSION moves, and the control-shipping / inspector marker
sources carry a per-configure build nonce. Do not widen "what a target can
include" to every header under a build-tree include directory: core/runtime's
generated `build_info.hpp` (configure timestamp) sits in an include directory
629 targets inherit, which re-keys 560 of 789 targets on every configure; the
Ninja dependency log says which few actually include it.

`file(GENERATE)` whose CONTENT holds a per-configuration generator expression
(`$<TARGET_FILE:...>`, `$<CONFIG>`, anything under a config-dependent output
directory) breaks every multi-config generator: Xcode and Ninja Multi-Config
evaluate the file once per configuration, and the configure fails with
"Evaluation file to be written multiple times with different content". The
macOS gate is single-config Ninja, so only the iOS compile gate (Xcode) sees
it. Write configuration-free content (a target NAME, resolved later through
the codemodel), or put `$<CONFIG>` in the OUTPUT path. Reproduce with a
`-G "Ninja Multi-Config"` configure before pushing; tools/ci/
test_commit_bound_cmake.py carries that case.

A byte difference between two builds of identical recorded inputs is not
automatically a link or host artifact. Release links carry no N_OSO debug map,
and LC_UUID and the code signature follow content, so strip (`strip -S`) and
unsign (`codesign --remove-signature`) copies and map the remaining offsets to
sections before naming a cause. pulp-test-runtime differed by one `__text`
instruction: `REQUIRE(kGitSha.size() >= 7)` captures the length of
`git rev-parse --short HEAD` (build_info.hpp), and git's abbreviation length
grows with the clone's object count, so the same commit stamped 7 characters
in a shallow clone and 10 in a full one. core/runtime now pins
`--short=12`; a new length-dependent stamp must pin its length too. The v2
codemodel digest keys build_info.hpp's content either way, so such a target
re-keys rather than being normalised.

## A new Python test needs three generators, not three hand edits

Adding or changing a Python selftest or script drifts three generated files,
and each one fails a different check on the PR head if it is hand-edited:
`test/ctest_script_inputs/` (`script-test-inputs-drift`),
`tools/ci/source_selftests.json` (`source-selftest-lane-contract`, which also
compares each entry's TIMEOUT, RESOURCE_LOCK and argv to the registration), and
the changed-surface script families file `.shipyard/changed-surface-families.toml`
(`changed-surface-script-families-drift`, which must map every new script and
list every new reader of `.agents/skills/*/SKILL.md`). Reader families are named after
their first script (`script-readers-<stem>`), not a hash of their readers, so a
new reader edits one `tests` list and two PRs adding different scripts merge
cleanly; if the file still conflicts, regenerate it rather than resolving by hand. When the selector sets
`families_dir = .shipyard/changed-surface-families`, the generator writes sharded
TOML files under that directory (each under 1,000 lines and 60,000 bytes; reader
families spread over `SHARD_BUCKETS` stable hash buckets, and
`test_shards_keep_headroom_on_the_live_inventory` fails once any shard passes
85% of a cap, so raise `SHARD_BUCKETS` then, never rename a script to dodge a
bucket) and refuses a legacy file beside it; the planner must support `families_dir` before
the selector switches. Regenerate all three from
a configured build: `script_test_inputs.py --build-dir B --write`,
`source_selftests.py write --build-dir B` (`--add <name>` for a new entry), and
`changed_surface_script_families.py --build-dir B --write` (the build needs a
codemodel reply: touch `B/.cmake/api/v1/query/codemodel-v2` and reconfigure).
**No build dir at hand, or on a gate / dev-overflow host?** Regenerate without
one: `changed_surface_script_families.py --configure-only --write` (about a
minute; on m3 the families file regenerated byte-identical to main), or for all
of them in one configure,
`python3 tools/scripts/configure_only.py -- bash -c 'python3 tools/scripts/script_test_inputs.py --build-dir {build} --write && python3 tools/ci/source_selftests.py write --build-dir {build} && python3 tools/scripts/changed_surface_script_families.py --build-dir {build} --write'`.
It runs `setup.sh --deps-only`, installs `tools/import-design/jsx-runtime`'s
node_modules when missing (without them the configure omits two Node tests and
the generators refuse the tree as INCOMPLETE_CONFIGURE), configures with the
gate's switches, and deletes the tree; it refuses `cmake --build`/`ninja`/`make`
as the command. Keep the temporary tree under the worktree, never /tmp, and
named `build-*`, so CMake globs and git ignore it.
`git add` a new script or test before regenerating: the generator maps
*tracked* files only, so a regeneration run while `test_foo.py` is untracked
leaves it unmapped and the next `--static` check reports it `newly mapped`.
Still no configure possible? When `script-test-inputs`
fails in `drift-fast`, the run uploads the `script-inputs-expected` artifact:
the exact fragments `--write` would produce for the drifted entries
(`--emit-expected DIR`, default `$RUNNER_TEMP/script-inputs-expected`). Download
it and `cp -R <artifact-dir>/. test/ctest_script_inputs/`, then commit; the
failure log prints this recipe.
`gates.sh` runs all three checks in one lane (`gates_script_inputs.py`) whenever
the diff touches a Python file under `tools/`, `test/cmake/`, a skill doc or one
of the generated files, configuring `build-gate` without compiling if no current
build exists; any check it cannot run is listed NOT CHECKED, never passed.

The families check also has a build-free half, because a fresh worktree has no
codemodel reply and twice a new `tools/scripts/test_*.py` reached the required
gate unregistered (`tools/scripts/<script>.py: newly mapped`, ~40 min later).
`changed_surface_script_families.py --static --base origin/main` predicts each
added, removed or re-read script's mapping from the committed script-inputs list
at the merge base and at HEAD, and blocks a mapping flip the families file does
not carry. It runs in the pre-push hook (about a second) and first in the
`gates.sh` lane; the configured `--check` decides when the two disagree. When
`gates.sh` cannot run the configured check (`PULP_GATES_NO_CONFIGURE=1`, a
failed configure, a skip) and the diff touches a surface the families check
blocks (a top-level `tools/scripts/*.py`, a skill doc, the script-inputs list,
the generator, the config or the families file), it FAILS with the commands to
run instead of reporting NOT CHECKED. Your own new script needs the
regeneration too.

## An `a2t-scope-history-headroom` warning means: schedule the re-pin

The merge-group and full-suite `macos` jobs carry one
`a2t-scope-history-headroom` annotation (`tools/ci/a2t_headroom_annotation.py`,
fed by the guard test via `PULP_A2T_HEADROOM_OUT`). The warning starts at 60%
of `A2T_SCOPE_HISTORY_LIMIT`. Past 75%, the headroom check is advisory for
PRs and merge groups whose diff touches no A2T scope path. The history walk
still fails if the count exceeds the hard limit. Re-pin only
`A2T_SCOPE_HISTORY_BASE` on protected main (contract row 22), choosing the base
from a full-history checkout: m3's primary checkout is shallow and a blob:none
partial clone, so a local walk there can miscount. Do not re-pin the GPU
handoff ledger in the PR; the version bot regenerates it. A missing annotation
on a job that ran the suite means the measurement broke, not that there is
room.

The same warning also exists as an issue. Each push to main runs the advisory
`a2t-headroom-issue` job (`a2t_headroom_annotation.py --reconcile-issue`, fed
by the Linux leg's `a2t-scope-headroom` artifact). It keeps ONE open issue
titled `a2t-scope-history-headroom: <count>/<limit> ...` from the 60% mark, and
closes it on the first push after a re-pin. When that issue is open, the re-pin
is due: do it then. `tools/ci/a2t_repin.py` does it for you: from the same 60% mark it opens ONE
re-pin PR (branch `chore/a2t-history-repin-*`, through `shipyard pr --base main
--no-arm`, changing only `A2T_SCOPE_HISTORY_BASE` to the first-parent commit that
leaves 25% of the window), opens none while one is already open, and comments
once on the open PR from 70%. Run it where `shipyard` is authenticated and the
checkout has full first-parent history (`--repo-path`, `--repo`, and `--open-pr
--workdir <new worktree path>`; without `--open-pr` it only reports the plan).
Review and land that PR like any other; never arm it from the script. Do not wait for the guard to go red. The job finds its issue by a
hidden marker. Closing the issue by hand does nothing useful, because the next
push reopens it while the count stays high.

## The flake-exoneration shadow annotation exonerates nothing

A failed merge group carries `pulp-flake-exoneration-shadow/v1`
(`tools/ci/flake_exoneration_shadow.py`) on its advisory
`flake-exoneration-shadow (advisory)` job, not on `macos`: the job needs
`build` and reads the macOS leg's `ctest-logs-macos` JUnit, so the red
`macos` verdict (and the queue's ejection of the group) no longer waits
~95 s for the shadow's API reads. Look for the annotation there. Per failing test, `would_exonerate`
when it failed on >= 2 other heads in 24 h AND passes on main's tip, judged
by the tip's required gate job. It is evidence, not a verdict:
`base_poison_detector.py` records why cross-batch corroboration alone was
measured unsafe, and this shadow inherits that by requiring the main pass and
acting on nothing. Read exonerated-only failures ÷ failures; do not wire it
into the job outcome. The enforced verdict is the separate, stricter
`tools/ci/flake_exoneration.py` (decisions contract row 34).

Gotcha from its Step Zero window (2026-10-26..11-09): all 3 shadow
would-exonerate verdicts were one deterministic source-scan test
(`every hosted format adapter builds its editor from hosted_editor()`) failing
in three consecutive groups behind a broken queue entry. "Other heads" counted
merge groups that all carried the same culprit. The enforced rule therefore
counts only other pull requests' own head runs, by pull request number,
excluding every pull request in the group; never merge-group runs.

## Merge-group flake exoneration and quarantine

`tools/ci/flake_exoneration.py gate` runs inside the merge-group `macos` ctest
step after a failure. It returns 0 only when every failing test failed on >= 2
other pull requests in 24 h, passed by name in the JUnit of the group
base's own gate (`merge_group.base_sha`, walking first-parent past a base
whose macOS suite did not run; a red drift context makes a base "evidence"
without a JUnit), is not
pr-fast/drift-fast, is not touched by `compare/main...<sha>`, and is not a
build failure, with ctest exit 8 and `LastTestsFailed.log` matching the
report. It then runs the tests `--stop-on-failure` skipped and judges the
union. Gotchas:
- Corroboration reads only FULL-SUITE head runs (`Test (non-Windows)` ran;
  `ctest.junit.xml`). A PR head's `LastTestsFailed.log` usually comes from the
  pr-fast, pr-guard or affected tiers, which run that PR's own tests, so a
  failure there is the PR breaking the test, not a flake signal. A
  corroborating run whose head carries a group PR's head, or whose PR diff
  touches the test, does not count either.
- `tools/ci/flake_same_sha.py` gathers same-SHA rerun evidence. Hash our
  build tree with `reuse_record.executable_identity`, the code that wrote the
  base's `reuse-record-macos` record, so keys and digests line up; a
  hand-rolled hash compares different paths. Compare the WHOLE tree's test
  executables and linked modules, not only the failing test's binary:
  `reuse_record.runtime_closure` cannot see a dlopen'd plugin or a spawned
  helper. Running ctest on a copy of the build tree does not isolate a rerun:
  CTestTestfile.cmake holds absolute executable paths and working
  directories, so `ctest --test-dir <copy>` still runs the original. Kill a
  rerun's `setsid` children by tracked pid and start time: `ps -E` hides the
  environment of platform binaries such as `sleep`, so an env-token sweep
  finds nothing.
- `pull_requests` is empty on App-opened PR runs; the PR comes from
  `commits/<head_sha>/pulls`, and a commit on two PRs counts as none.
- ctest's JUnit omits tests a stopped run never started, and an all-pass ctest
  run leaves a stale `LastTestsFailed.log`; the gate merges the remainder's
  JUnit into `ctest.junit.xml` and rewrites `LastTestsFailed.log` as the union,
  because other runs' evidence reads that file from the artifact.
- Run a trusted base tool from a `git archive` of the base's `tools/ci` and
  `tools/scripts`, never a hand-picked file list: the quarantine step copied
  three modules, `flake_exoneration` imports more, and its `|| true` turned
  the ImportError into "nothing quarantined" on every run. A step that
  tolerates a tool failure must say so (warning, summary line, no `count`).
- A missing test executable is `status="notrun"` with "Unable to find
  executable", not a failure, so the old shadow parser never saw it. Any
  notrun that is not a deliberate skip is a build failure.
- The advisory quarantine step restores `Testing/Temporary` after its own
  ctest run for the same reason.
- Judge main from the group's base, never main's current tip: the tip is often
  a version bump or skip-safe group whose `macos` job executed nothing, which
  left main evidence unread on half the red groups of 2026-12-07..13.
- Only `PULP_FLAKE_EXONERATION_MODE=enforce` acts; unset is shadow, and so is
  the kill switch. Graduation to `enforce` is on evidence, not a date: at least 5 days in shadow AND at least 8 would-excuse decisions, each confirmed by a same-head retry pass, with zero false excusals. Any false excusal resets the count and keeps shadow mode. Quarantine state is
  the open bot-authored `flake-quarantine` issues; a failed read quarantines
  nothing.

Gotcha: it used to judge "passes on main" from the latest merge group's
whole-run conclusion (an advisory Linux red counts) and read an undownloadable
failing-test list as "nothing failed", so 3 of its first 4 exonerations were
`script-test-inputs-drift`, a deterministic test, on a red main. Now evidence
that was not read (no executed gate, unreadable or empty list) is "main
unknown" and never exonerates, `main_evidence_read` is on every verdict, and
tests labelled `pr-fast` or named in `tools/ci/drift_fast.json` are never
eligible. Do not reuse `artifact_failing_tests()` where "unreadable" must
differ from "empty"; it returns `()` for both.

## A PR head's full-suite failure is announced, not hidden behind continue-on-error

On a pull request the `Test (non-Windows)` step is continue-on-error, so a
failed full suite showed as a green step whose only trace was a skipped
receipt (4 of 6 full-suite PR heads on 2026-09-28). The step after it now
emits `::warning title=PR-head full suite failed (non-gating)::<failing
tests>` plus a job-summary line whenever `steps.ctest.outcome == 'failure'`.
Read the OUTCOME, never the API conclusion, for any continue-on-error step.

## An App-opened PR's run has an empty `pull_requests`; receipts bind through the commit

GitHub leaves `pull_requests: []` on workflow runs of App-opened pull
requests, which is most of this repository's, so `protected_merge_receipt.py
download` could never match "exactly one pull request" and every receipt was
refused ("artifact workflow run is not the exact successful pull request";
PR 9001, 0 of 49 reuse). When the list is empty the verifier now re-derives
the binding from `commits/{head_sha}/pulls` and accepts only: exactly one
PR, open, head sha equal to the run's, head and base repos this repository
(never a fork), base sha the protected base, run from `build.yml` with
conclusion success, and the PR number equal to the merge-group entry parsed
from the queue ref (`--entry-pr`). Every refusal is prefixed `commit-pull
lookup:` so it is countable in `shipyard-receipt-decision` reasons. The
reuse step runs the verifier from the PROTECTED BASE, so a change here takes
effect only after it lands on main. The verifier judges the receipt's own
target JOB (`macos` concluded success, issue and publish steps success), not
the run-level conclusion: an advisory hosted-Linux red turned the run red
while the receipt was sound (PR 9024). Every REQUIRED context from
`.github/rulesets/main-protection.json` must still be green on the head
(skipped/neutral count as green, as branch protection counts them); a red or
absent one refuses and is named. Preamble refusals name their field (workflow
name, event, head_sha, path).

## Reproducing slow starts on shared macOS runners

When a timeout test also needs a prior failure, verify that the failure
marker reached the log. A busy runner can spend one second starting Python.
Exercise deadline expiry with a real hanging child and check the log parser
separately with the failure marker and exit status 124. A timeout after a
failure must still fail the gate.

Reserve the four combined-installer workers with CTest `PROCESSORS 4`.
Preserve the 90-second deadline and check that every case still runs when
investigating scheduling changes.

## A test that "fails" on the required gate may only have run out of clock

Before debugging what a failing gate test *does*, check whether it failed on
**elapsed time** rather than behavior. A subprocess-spawning test that reddens
`macos` on PRs that cannot possibly have caused it — a docs-only or CI-only PR —
is the tell. `pulp ship sign discovers desktop bundles via env and config
identities` read as a signing/keychain break for exactly this reason; it was a
10s cap on a case that spawns `codesign` three times, runs ~2s unloaded, and
loses its margin under a `-j8` run over 13k tests. The symptom is a bare
`REQUIRE_FALSE(x.timed_out)` → `!true`, which names neither the subprocess nor
the duration — so it reads like a logic failure.

The layering rule that prevents this class:

- **`ctest --timeout` is the binding guard.** `build.yml` runs
  `ctest … --repeat until-pass:2 -j8 --timeout 120`: a per-test hang guard plus
  one automatic retry. An in-test subprocess cap must stay comfortably **looser**
  than it, so a slow machine fails at the outer layer — which reports the test
  name and elapsed time — instead of at the inner one, which reports neither. An
  inner cap tighter than the outer guard is strictly harmful: it fires first and
  diagnoses worse.
- **These caps are hang guards, not performance budgets**, so the costs are
  asymmetric. Too generous only delays a genuinely wedged child (already bounded
  at 120s). Too tight buys recurring false reds on unrelated PRs. Err generous.
- **Don't make them adaptive.** Self-calibrating or load-scaled timeouts make
  failures unreproducible and stretch to accommodate real perf regressions. A
  fixed generous default plus an env override is the design.

Root cause of the drift: the CLI shellout suites each hand-roll their own helper
and hardcode a timeout, so there is no shared default to inherit and a
codesign-heavy suite could sit at 10s while its siblings used 30-60s. When
adding a shellout test, reuse the shared helper rather than picking a number.

### A gate job that "failed" after ~2 hours hung; it did not fail

A self-hosted `macos` job has no step `timeout-minutes` of its own for most
steps, and its job limit (150 minutes) is longer than the host's tartci
`job_timeout` (7200 s), so a hung step runs until the host tears the VM down. GitHub then records `failure`, never `timed_out`, so a query
for timed-out jobs finds nothing. Read the job's `steps`: the last step still
`in_progress` is the one that hung (on 2026-09-26 it was "Bootstrap repository
dependencies", which normally takes 0.3 min). Bound a setup step that can only
hang on the network with a step `timeout-minutes` well above its measured max,
so the VM is freed in minutes instead of hours.

## Gate: release-artifact scan (`tools/cmake/PulpReleaseArtifactScan.cmake`)

One list, `tools/cmake/release_artifact_forbidden.json`, names every byte
pattern a release artifact must not contain, keyed by the build condition
(`gate`) that forbids it: `js-off`, `tracing-off`, `reload-ship`,
`bridge-exec-off`, `dev-env-off`, `control-stripped`. `AssertNoJsSymbols`,
`AssertNoTracingSymbols`, `reload_ship_symbol_check` and
`check_control_shipping_artifact` are wrappers over it, and the required gate
runs `release-artifact-forbidden-list-selftest`,
`release-artifact-scan-negative-control` (a generated fixture carrying every
marker must be flagged; a clean one must pass) and the per-class scans over
the SDK libraries, the C++ CLI and the fixture plug-in/standalone. A red
`release-artifact-scan-*` names the marker id, kind and pattern; the reason it
is forbidden is the entry's `reason` in the JSON. Add a marker by adding an
entry; the selftest rejects an unknown gate, a duplicate pattern or an
unused gate, and the negative control fails if the scanner cannot see it.
The `ship` skill has the full model. The ctest registrations live in
`test/cmake/release_artifact_tests.cmake` (included from
`cmake_smoke_tests.cmake`); the class scans register through
`cmake_language(DEFER)` because `PULP_SDK_TARGETS` and the CLI target are
defined after `test/`.

## Gate: framework-neutrality (`tools/scripts/framework_neutrality_check.py`)

Hard-fails a PR when Pulp's own source names another UI framework — in a
comment, a doc-comment, an identifier, or a test name — or adopts one of its
class names into a Pulp API. Runs in `gates.sh` (gate 14), in CI, and as a
ctest.

Two halves, and the second is the one that catches the deeper problem:

* **prose** — a foreign framework named in Pulp source.
* **names** — a foreign framework's *class name* adopted into Pulp's API. A
  comment is a liability; an adopted type name is the liability shipped in the
  public headers, where every downstream user inherits it.

It doubles as a design check: **if a doc-comment needs a foreign framework's
vocabulary to make sense, the API is a compatibility shim wearing a feature's
clothes** — redesign it rather than renaming it.

Three carve-outs, each of which would be a *bug* to "clean up":

* `core/format/host_quirks/**` and the tests that pin its `LessonOnly` rows.
  The prior-art citation IS the audit trail the `Reference-Lineage` trailer
  policy requires; removing it destroys the provenance it exists to record.
* `test/test_cli_import*.cpp` — those files carry the importer's own
  **denylist literals**. Strip the framework names and the check that rejects
  vendored foreign code silently passes everything.
* VST3 interface names Pulp implements (`IPlugView`, `IPluginFactory`). Word
  boundaries keep them out of the net — they are Steinberg's names, spoken by
  necessity.

Translation tables (`SomeFramework::Widget → pulp::view::Widget`) are *data* and
belong in the importer that owns them, never in `core/`.

If you hit it: rewrite the comment to say what the code *does*, in units a
reader who has never seen that framework can act on. Rename an adopted type and
ship a `[[deprecated]]` alias so downstream keeps compiling — lines containing
`[[deprecated` are skipped, since naming a foreign name in order to point
*away* from it is the mechanism that makes a rename shippable.

`--selftest` proves the gate can fail (8 cases). A gate that cannot fail is not
a gate.

## Gate: gpu-ledger-sentinel (`tools/scripts/gpu_ledger_sentinel_check.py`)

Rejects a push whose `docs/status/gpu-vellum-handoff.yaml` or
`docs/validation/gpu-handoff-provenance/receipt.json` still contains the literal
`regenerate-me`. That value is written by the `pulp-gpu-ledger` merge driver,
which resolves the collision those two generated files produce on every branch
that outlives a main move. The repair is one command, and it is in the failure
text:

```sh
python3 tools/scripts/gpu_handoff_provenance.py resolve   # regenerate + decide + prove the binding
```

`resolve` is the preferred form: it regenerates pinned to `HEAD` (a commit that
already exists — the receipt names its own source commit, so pinning to the one
the write is about to create cannot converge), then decides whether regeneration
actually changed what HEAD committed (`MOVED`), left it alone with the receipt
already binding (`CHURN`, writes nothing), or left it alone with the receipt
bound to other bytes (`REBIND`, receipt only) — and refuses rather than guessing
on anything else. It reports `BINDS:` with a mutated-ledger control. The
lower-level `write --source-commit HEAD --receipt` is what it performs.

**This gate also reports an unregistered driver.** `.gitattributes` names
`pulp-gpu-ledger`; Git resolves that name against *local* config and does not
error on one it cannot resolve — it text-merges in silence. A checkout
bootstrapped before the driver landed therefore has working automation that is
inert, with the attribute still in place to make it look installed. The repair
is `tools/scripts/install-githooks.sh`, which is idempotent.

**Why an invalid value rather than a merged one.** A stale-but-ancestral pin
passes the always-on provenance tier, so any driver that computes a plausible
merge — `merge=ours` included — produces something Git commits in silence. The
sentinel is chosen so that nothing accepts it.

**Why it needed its own gate.** The two guards that look closest both miss it,
and each misses it for a structural reason rather than an oversight:

* `gpu_handoff_pin_freshness.py` no longer looks at staleness at all — it
  rejects an in-PR re-pin and an orphaned pinned path. A sentinel merge leaves
  the inventory unchanged, so the most it could say is "do not re-pin", which
  is the opposite of the repair a sentinel needs.
* `conflict_marker_check.py` looks for `<<<<<<<`. The driver's entire purpose is
  that there are none.

Which left CI twenty minutes downstream — the roundtrip the driver exists to
remove.

**It runs from the pre-push hook as well as `gates.sh`, and that distinction is
load-bearing.** `gates.sh` is run by convention; it is not invoked by
`.githooks/pre-push`, and `.shipyard/config.toml [validation.gates]` runs its own
explicit script list rather than the file. A rule wired only into `gates.sh`
therefore holds only for whoever remembered to run it —
`gpu_handoff_pin_freshness.py` (gate 6b2) sat in exactly that state until it was
wired into the hook too, so neither surface can be assumed to inherit the other.

## Gate: gpu-provenance reachability (`hydrate_gpu_provenance_commits.py --verify-only`)

Rejects a push whose GPU provenance ledger pins a commit that will not exist on
the remote. It reads the same two surfaces `gpu-ledger-sentinel` guards —
`docs/status/gpu-vellum-handoff.yaml` and the handoff receipt — and asks a
different question of them: not whether the recorded sha is a real object in
this store, but whether that object is reachable from `HEAD` or from any
remote-tracking branch.

**Presence cannot answer that, and the gap is the whole reason the gate
exists.** The failure shape is an amend or rebase that rewrites the commit
*carrying* the ledger, after the ledger already named a sha. The named commit is
orphaned by that rewrite, yet it is still in the local object store, so
`is_commit()` answers yes, `cat-file -e` answers yes, and every existing
provenance check is satisfied. Nothing on the remote will ever reference it, so
it is gone the moment the push lands. The rewrite happens *after* authoring,
which is why no authoring-time regeneration or `--check` can catch it: the push
is the only place downstream of the rewrite.

**Reachability, not ancestry.** `hydrate()`'s own HEAD-ancestry test is correct
in CI and is deliberately untouched — `--verify-only` is an additive arm, not a
refactor of it. Ancestry is the wrong question for a push: a developer on a
branch cut before a pin landed is not a descendant of that pin, which is
ordinary work rather than a defect. Measured on this repo's primary checkout, a
plain `git rev-list HEAD` ancestry test reports 61 of the 67 required pins as
failures. `HEAD` covers what is being pushed, the remote-tracking refs cover
what is already published, and a commit rewritten away before its first push is
reachable from neither — so `git rev-list HEAD --remotes` is the reference set,
and it reports zero failures on a healthy checkout.

**A truncated clone refuses rather than inventing a finding.** The primary
checkout is shallow, so "this pin is unreachable" and "this clone never fetched
that history" look identical here. When a graft boundary exists, a pin whose
committer date is older than the boundary is reported as `SKIP` rather than a
failure; only a pin dated *past* the horizon — which truncation cannot explain —
is reported broken. That allowance is what keeps the gate from failing every
push on a shallow clone, and the discriminating case (two unreachable pins in
one shallow checkout, one skipped and one reported) is covered by
`tools/scripts/test_hydrate_real_git.py` so the allowance cannot quietly swallow
every real defect.

**It must not repair what it was asked to judge, and on a partial clone that
takes an env var.** This checkout is `blob:none` with `promisor = true`, so an
ordinary presence probe *fetches* the missing object through the promisor with
no `fetch` anywhere in its argv — the check would silently heal the orphan and
pass. Every object-reading call therefore runs with `GIT_NO_LAZY_FETCH=1`, which
also makes a missing-object probe about 145x faster (4.34s to 0.03s here). The
whole verification is two git reads, no network, and measured at 0.373s
end-to-end.

```sh
python3 tools/scripts/hydrate_gpu_provenance_commits.py --root . --verify-only
# 0 clean (or only undecidable rows, printed as SKIP)  ·  1 a pin is unreachable
```

The repair is to regenerate the ledger against the commit that replaced the
rewritten one:

```sh
python3 tools/scripts/gpu_handoff_provenance.py resolve
```

**Hosted at both push surfaces**, for the reason the sentinel section above
gives: `gates.sh` alone gates only whoever remembered to run it. It is gate 6b4
in `tools/scripts/gates.sh` and a `run_gate_captured` block in
`.githooks/pre-push`. It is deliberately *not* in `[validation.gates]` or CI: a
fresh CI clone never fetched the orphan in the first place, so every row there
is undecidable and the check would be a no-op that reads like coverage.

**Residual risk, stated rather than hidden.** A remote-tracking ref that still
points at a force-pushed-away commit — between the force-push and the next
`git fetch --prune` — keeps that commit reachable, so the gate would pass it.
That window is narrow and does not touch the shape the gate is for: a commit
amended before its first push was never on any remote ref.

## Gate: pre-queue static guards (`gates.sh` §20, diff-scoped)

`tools/scripts/gates.sh` runs `catch_discover_timeout_guard.py`,
`catch_test_name_guard.py`, `clock_only_temp_key_guard.py` and `check_skip_not_pass.py`
before every push. All are whole-tree text scans of a few seconds at most,
with no build tree and no configure. The required gate already runs them
as ctests, so this adds no coverage; it moves *when* you find out.

That timing is the whole point. A batch is main plus every entry ahead of it, so
a bad test registration does not fail only its author: it fails the batch, ejects
PRs that did nothing wrong, and the queue re-forms on the same failure until
somebody reads a log. A single literal `TIMEOUT` inside `catch_discover_tests`
has held eighteen PRs this way, and `catch_discover_timeout_guard.py` names the
exact file and line in a tenth of a second.

What each one refuses:

- **A literal `TIMEOUT` in a `catch_discover_tests` block.** The budget must be
  a scaled variable, because a literal is not widened on the instrumented lanes
  and the test is killed at an uninstrumented budget:

      pulp_scaled_test_timeout(_pulp_<name>_timeout <seconds>)
      catch_discover_tests(<target>
          PROPERTIES TIMEOUT "${_pulp_<name>_timeout}")

  Prior art: `test/cmake/app_audio_host_tests.cmake`,
  `test/cmake/character_delay_tests.cmake`. The guard honours an inline
  `catch-discover-timeout-guard: skip <reason>`; reach for the scaler instead,
  since the skip marker evades the thing the guard exists to catch.

- **A Catch2 test name that reads as a test-spec expression.** CTest runs each
  case as `<binary> "<name>"` and Catch2 parses that as a spec;
  `PulpCatchAddTests.cmake` escapes only `\ , [ ]`. A leading `~` (or
  `exclude:`) makes the entry run every OTHER case in the binary and never its
  own; a leading or trailing `*` pulls in sibling cases; a leading `-` is read
  as an option. Two `~View()` names ran a whole group binary twice in parallel,
  and a shared temp path in another case of that binary then reddened the
  required gate. Rename the case ("View destructor ..."); the guard honours
  `catch-test-name-guard: skip <reason>`. Test scratch files must also be
  unique per process, since CTest can run two entries of one binary at once.
- **A test temp path keyed on a clock reading alone.** CTest runs cases as
  concurrent processes, and two that read the same `steady_clock` tick share
  the directory and read or delete each other's files (a browser-capture case
  accepted a drifted capture this way). Use `pulp::test::make_unique_temp_dir`
  or `unique_temp_path` from `test/support/unique_temp_dir.hpp` (pid + serial,
  exclusive create). Escape with `clock-only-temp-key-guard: skip <reason>`.

- **An unmet precondition reported as a pass.** A `SUCCEED()` / `WARN()` / bare
  `return` at the top of a case leaves it PASSING, so the suite's pass count is
  identical whether the lane ran or the precondition vanished. Use `SKIP()`.
  `tools/scripts/check_skip_not_pass.json` is a frozen ledger whose `sites`
  counts may shrink and never grow — a count that has DROPPED is an error, so
  lower it in the same change or delete the entry at zero.

Diff-scoped, like the unbounded-wait lint: a violation is fatal only when it sits
on a path the push changes, and one elsewhere is reported without failing. That
keeps a pre-existing backlog on the base from blocking every developer's push. It
is reported rather than swallowed because a violation on the base still reds the
required gate for whoever owns it.

Two traps when running these by hand:

- **Run them against a ref, not a working tree.** A checkout parked on an old
  branch may not even contain the scripts, and the resulting "not found" reads
  as a clean run. Use `git archive <ref> | tar -x -C "$(mktemp -d)"` and assert
  a non-zero extracted file count.
- **Extract the WHOLE tree for `check_skip_not_pass`.** It reports a ledger entry
  as "listed in the ledger but not scanned" when the file is merely absent from
  your extraction, which looks like a real finding and is not.

`PULP_SKIP_PREQUEUE_GUARDS=1` demotes the pair. A skip is not a pass: both still
run as ctests on the required gate.

## A PR you opened with `shipyard pr` already carries its title, body and attribution

Shipyard 0.221.1 and later build the title and body from every non-merge
commit in `origin/main..HEAD`, oldest first, skipping version-bump commits. The
body is never empty, and a later `feat` outranks a `fix` in the title. Pulp's
`.shipyard/config.toml` sets `[pr.body] attribution`, so the Claude Code line is
appended once by Shipyard. Do not PATCH it in afterwards, or it appears twice.
An older Shipyard took both from the tip commit only: a tip commit with no body
gave an empty body, and a tip merge of main gave a "Merge remote-tracking branch"
title. If you see either, check `shipyard --version` before editing the PR.

## A PR you opened with `shipyard pr` is not automatically code-reviewed

Codex's automatic review fires on PR open only for PRs whose author is a GitHub
*User*. `shipyard pr` opens PRs as `shipyard-local[bot]`, an App, so Codex skips
them. Its summary comment states the trigger in a "Review trigger" cell:
`PR opened` on a User-authored PR, `Manual request` on one reviewed on request.

**A `@codex review` comment from a bot does not help.** Codex answers a bot
commenter with "create a Codex account and connect to github" (or a usage-limit
notice) and starts no review. A workflow that posted it on every App-authored PR
was removed after hundreds of such replies and no review; do not re-add it.

**Do not read a summary comment as "reviewed", and do not read "no comment" as
"no findings".** `tools/scripts/codex_review_signal.sh` requires `**Completed**`
bound to the current head, separates completed from requested-but-unfinished
from never-asked, and exits 2 (not 1) when the API is unreachable.

## Pre-flight: plugin ↔ CLI skew check

Before shelling out to `pulp` (or `shipyard pr`, which ultimately
invokes `pulp`), source the shared skew-check helper so a user on an
outdated CLI sees a one-line hint rather than running into obscure
flag-missing errors mid-ship:

```bash
source "$(git rev-parse --show-toplevel)/tools/scripts/cli_version_check.sh"
pulp_cli_version_check
```

This is advisory only — the helper never blocks. See the `upgrade`
skill for the full banner contract and override knobs
(`PULP_SKEW_CHECK_DISABLE`, `PULP_SKEW_CHECK_CACHE`). Release-discovery
Slice 6 (#551).

## A backlog that stopped draining: audit every PR before diagnosing any one

CI is reactive. It runs when a PR is pushed or enqueued, and nothing asks "is
anything stuck that should not be?" — so a backlog can stall with the fleet
idle, and no check anywhere turns red. Before diagnosing a single PR, or
concluding the pool is saturated, classify the whole set:

```bash
python3 tools/scripts/pr_flow_audit.py            # read-only report
python3 tools/scripts/pr_flow_audit.py --json     # same verdicts, machine-readable
python3 tools/scripts/pr_flow_audit.py --fix --dry-run   # what --fix would do
```

Every open PR lands in exactly one bucket — MOVING, AUTO-FIXABLE, NEEDS-HUMAN,
or UNKNOWN — against one rule: a PR must either have work in flight or be
waiting on a named human decision, and anything else is a leak. Conflicted PRs
that already hold a green `macos` are printed first, because they have paid for
the ~40-minute gate and only the conflict stands between them and the queue.

Two things about it are worth knowing before you trust or extend it:

- **It never certifies health.** UNKNOWN is a real verdict, `--fix` refuses to
  touch it, and a sweep whose collection errored says so instead of reporting a
  clean backlog. A run with UNKNOWNs in it has not been fully audited.
- **A re-run cannot clear a failure at a step that no longer runs.** Re-running
  replays the workflow file from the run's own commit, and that run reached the
  step, so it reaches it again. Only a fresh merge commit picks up the current
  workflow, which is why the action for that case is `update-branch` rather than
  `rerun-failed-jobs`. A PR's `refs/pull/N/merge` can still carry a superseded
  workflow hours after base moved on, even when the PR touches no workflow file,
  so reading the PR's own merge ref answers a different question than reading
  base.

Reachability is evaluated by parsing the base branch's `build.yml` and testing
each failing step's `if:` against the `pull_request` event — never by matching a
step name, which would rot at the next workflow edit and reintroduce exactly the
stall the tool exists to catch.

## Diagnosing a slow / stuck PR — investigate before assuming runner saturation

If the required `macos` job is queued and never starts while hosts report
"fleet ready", read the lane logs and the admission verdict on the hosts before
anything else: see the `tart-ci` skill, "Diagnosing a queued macOS job that
never starts". An empty runner list from the API is normal for just-in-time
runners and is not evidence of an outage.

When a PR sits without merging, don't ASSUME "the macOS CI pool is saturated"
from a long-queued run — investigate. Saturation IS possible (a genuine burst, or
a wedged/dead runner — see the `pulp-runner-ops` skill), so it's worth checking;
just don't conclude it without evidence. In the 2026-06-18 case the cause turned
out to be non-hardware (a misdiagnosis worth not repeating). Check in this order:

1. **Did the required checks even register — and if not, WHY?** Ask the head SHA,
   never the PR's check rollup and never a run's `pull_requests[]` association
   (that array comes back **empty** on genuine `pull_request` runs, so a detector
   filtering on it reports "no run" for a PR whose run exists — Pulp's own
   `vellum-freeze-recovery.yml` has that bug):
   ```bash
   ghapp api 'repos/Generous-Corp/pulp/actions/runs?head_sha=<sha>&per_page=50' \
     --jq '[.workflow_runs[]|{event,path,status,conclusion}]'
   shipyard landability --pr <N>     # names WHICH clause refused, and whose fix it is
   ```
   If no `pull_request` run exists on that SHA, the workflow's `on:` block did not
   admit this PR. `shipyard landability` says which clause did it and exits **8**
   (`EXIT_TRIGGER_UNREACHABLE`, distinct from 7's fleet fault). The usual causes:
   the PR's **base** is not in `on.pull_request.branches`; every changed file is
   excluded by a `paths` filter; or the PR was **retargeted** and the workflow
   does not declare `edited` in `types`, so nothing re-fired.

   **The fix is a push, not a dispatch.**
   ```bash
   git commit --allow-empty -m "ci: re-fire pull_request" && git push   # fires `synchronize`
   ```
   `ghapp workflow run <workflow>` was previously recommended here and is **the
   wrong tool**: a `workflow_dispatch` run checks out the **branch tip**, not
   `refs/pull/N/merge`, so under `strict: true` it is not the run the requirement
   was written for — and Shipyard's own cloud backend is itself a dispatch source
   on some repositories, so its runs must never be read as the gate. A dispatch is
   the right tool for exactly one thing: **re-running** an existing `pull_request`
   run that went red or was cancelled, which is `POST actions/runs/{id}/rerun` —
   same event, same merge ref — not a fresh dispatch.

   The claim this step used to make — that a Shipyard-App-opened PR does not
   auto-trigger `pull_request` workflows — is **false** and is withdrawn.
   pulp#8277 was opened by `shipyard-local[bot]` and carries 25 `pull_request`
   runs plus a `pull_request_target` run on its head; spectr#120 was App-authored
   and its trigger was evaluated exactly as documented (it correctly refused on
   `branches: [main]`). Acting on the withdrawn claim cost 2 h 48 m on spectr#120
   and four blind re-dispatches on 2026-09-13, which created a second wedge by
   filling the concurrency group.

   After a new push the head SHA changes — re-read the runs on the **new** SHA.

   **1b. The run EXISTS but never becomes jobs — a cancelled predecessor is
   still running and holding the concurrency group.** A run stuck at `pending`
   with `jobs.total_count` of **0** has no jobs to schedule, so the required
   check is never *created* — `macos` reads as `NOT REPORTED` rather than red,
   and free runner capacity does nothing for it.
   ```bash
   ghapp api "repos/Generous-Corp/pulp/actions/runs/<id>" --jq '.status'
   ghapp api "repos/Generous-Corp/pulp/actions/runs/<id>/jobs?per_page=1" --jq '.total_count'
   ```
   The cause is **job-level `if: always()`**, not the concurrency expression and
   not the runner. `build.yml` groups on `build-${{ github.ref }}`, which is
   `refs/pull/N/merge` for every run of that PR. `cancel-in-progress` is on and
   *does* fire — but a job gated on `always()` keeps running after its run has
   been cancelled. So the superseded run is marked `cancelled` and **carries on
   building**: it stays `in_progress`, goes on holding the group, and every newer
   head sits at `pending` with zero jobs.

   Two readings that mislead here. A superseded run reporting `cancelled` with
   `jobs.total_count` of **0** proves nothing about `cancel-in-progress`: GitHub
   keeps at most one *pending* run per group and evicts the previous one
   unconditionally, so those cancellations happen even when nothing else works.
   And a self-hosted runner is rarely the culprit: a tartci macOS job that
   receives a real cancellation cancels its step and completes in seconds.

   **Check the predecessor's `conclusion`, not its `status` or its timing** —
   that is the discriminating field:
   ```bash
   ghapp api "repos/Generous-Corp/pulp/actions/runs/<old-id>" --jq '.status, .conclusion'
   ghapp api "repos/Generous-Corp/pulp/actions/runs/<old-id>/jobs?per_page=100" \
     --jq '[.jobs[] | select(.status != "completed")] | map(.name)'
   ```
   A wedged predecessor reads `in_progress` / `cancelled`, and the second call
   names the jobs still going after the cancel was delivered. Reading only `status`
   invites the wrong mechanism: an earlier revision of this entry claimed GitHub
   never cancels a queued predecessor, which is false — it is cancelled, it just
   does not stop.

   This also explains the two symptoms a "never cancelled" story cannot:
   `POST actions/runs/{id}/cancel` is accepted (`{}`) and changes nothing, while
   **force-cancel** clears it instantly — force-cancel is documented to bypass
   "conditions that would otherwise cause a workflow execution to continue, such
   as an `always()` condition on a job". Use it, then confirm the successor
   expands:
   ```bash
   ghapp api -X POST "repos/Generous-Corp/pulp/actions/runs/<old-id>/force-cancel"
   ghapp api "repos/Generous-Corp/pulp/actions/runs/<new-id>/jobs?per_page=1" --jq '.total_count'
   ```
   The symptom is indistinguishable from ordinary queue congestion from the
   outside, which is the trap: on 2026-09-20 pulp#8611 and #8613 each sat hours
   behind a wedged predecessor while capacity was demonstrably draining
   (in-flight runs fell 16 to 10 and other PRs merged). Before blaming the pool,
   check whether **this PR** has more than one live run.

   Two structural details decide whether this state is reachable at all. A
   **`workflow_dispatch` run is not in the PR's group**: the group keys on
   `github.ref`, which is `refs/heads/<branch>` for a dispatch but
   `refs/pull/N/merge` for a `pull_request`, so the two coexist and neither
   cancels the other. Never read a dispatch run as the squatter, and never let
   a duplicate-run sweeper treat the pair as duplicates — it would cancel a
   deliberate manual dispatch. Second, a job guarded `if: always()` **keeps
   running through a cancellation**, so a workflow that sets
   `cancel-in-progress` while holding an `always()` job at JOB level can be
   cancelled and still hold its group until that job ends — which is the wedge
   itself. Job-level guards in a cancelling workflow use `!cancelled()`;
   step-level `always()` is unaffected and should stay.

   The source fix landed in pulp#8644; the population was far larger than it
   looked from one PR — 46 wedged supersessions across three sampled weeks. The
   control that settles the mechanism: of 12 wedged supersessions whose
   predecessor had started jobs, the conclusion tally was `{'cancelled': 12}`,
   which a dead `cancel-in-progress` cannot produce.
2. **Is it a version-bump race?** The other concurrent agent re-bumping `main`'s
   `CMakeLists.txt VERSION` makes the PR `DIRTY` (conflict on the VERSION line).
   Merge `origin/main` in, re-resolve the VERSION to one above main, push,
   re-dispatch the checks. (Longer-term fix for this whole class:
   planning/2026-07-07-parallel-merge-land-coordination.md. In progress: the
   `version-at-land.yml` bot — currently DRY-RUN — will make a single writer
   assign the version from `Version-Bump:` intent trailers post-merge, removing
   the per-PR race. Until it flips to `--apply`, keep hand-bumping as today.)
2b. **Did a gate reject the push?** Besides skill-sync / version-bump, the
   pre-push + CI `planning-gitlink` gate (`tools/scripts/planning_gitlink_guard.py`)
   fails if the PR moved the `planning` submodule pointer without a
   `Planning-Bump:` trailer — usually an accidental bump from a `git reset --hard`
   + `git add -A`. Drop it with
   `git restore --staged --worktree planning && git submodule update planning`,
   or add `Planning-Bump: reason="..."` for a deliberate re-pin. A trailered
   re-pin must also pin a commit on pulp-planning `main` (the guard fetches its
   history); pin a side-branch commit and every `main` commit it lacks is
   dropped. Locally an unfetchable planning remote fails closed ("NOT
   VERIFIED"); CI has no planning credential and runs with `--ci-warn-only`,
   so there it is only a `::warning`; check the pin locally before landing.
2b1. **Config→doc drift?** The `config-doc` gate (`tools/scripts/config_doc_check.py`,
   map in `tools/scripts/config_doc_map.json`) fails if a mapped CI/release config
   surface (`.shipyard/config.toml`, the shipyard pin/installer, the
   `build`/`auto-release`/`version-skill-check`/`coverage` workflows) changed
   without its guide doc (`versioning.md` / `local-ci.md` / `release-watchdog.md`).
   Editing a workflow under `.github/workflows/` therefore usually needs a matching
   guide edit; a genuinely doc-irrelevant change bypasses with a
   `Config-Doc: skip reason="..."` trailer on any commit in the range.
2b1a. **Reaping a release tracker: SHA-keyed ones cannot be judged from the title.**
   The watchdog opens two shapes of tracking issue, and they are reaped
   differently. A *version-keyed* tracker ("release: stuck vX.Y.Z") names its
   version in the title, so the reaper closes it as soon as that tag exists.
   The *stranded fix/feat* detector instead opens one tracker per tip SHA and
   the title carries only the short SHA — a tag existing says nothing about
   whether that commit is in it. Reaping it requires parsing the issue BODY for
   the full tip SHA and the uncovered surfaces, then closing only once a *later*
   tag for **every** uncovered surface contains the commit
   (`git tag --contains <sha>`) — i.e. consumers can actually reach the change.
   Closing on "a tag appeared" would mark a still-unreleased change as shipped.

2b1b. **Byte-exact undo of a recent landing?** The `silent-revert` gate
   (`tools/scripts/silent_revert_guard.py`) fails if the push restores the
   pre-landing bytes of EVERY file a landing from the last 72h touched. That
   shape reads as ordinary work in review — a plausible diff, not an undo — and
   has landed on main and erased a real change; a stale worktree, a mis-resolved
   merge, or `git add -A` over old content all produce it. It is local-only
   (pre-push + `gates.sh`), pure blob-sha comparison against local git — no
   build, no network — and degrades to a pass when git cannot answer. The usual
   cause is a genuinely stale branch: rebase onto `origin/main` and re-check. A
   deliberate revert passes by stating intent — a `Revert "..."` subject, a
   `Revert-Of:` trailer, or `Silent-Revert: skip reason="..."`. Do not reach for
   the skip trailer to get past a revert you did not intend: the gate is the only
   thing that sees this class.
2b2. **Hotspot growth?** The `hotspot-size` gate is now net-delta vs merge-base:
   it fails only if THIS PR grows a frozen hotspot past its reference size (main
   growing the same file is NOT your fault and passes). If you must grow one,
   make the change net-neutral (extract to a sibling file) or add
   `Hotspot-Grow: <path> reason="..."` — do NOT *raise* `max_loc` in
   `hotspot_size_guard.json` (that counter no longer gates growth, and raising it
   races with other PRs).
2b3. **Hotspot *shrink*?** The ceiling is a one-way ratchet, and this is the
   opposite instruction to 2b2. If your PR makes a frozen hotspot **smaller**, the
   gate fails with `missing hotspot ceiling reduction(s)` until you *lower*
   `max_loc` to the new LOC. Lowering is safe (it cannot race a concurrent PR into
   a false pass); raising is not. So: never raise it, always lower it when you
   shrink. A PR that both grows one hotspot and shrinks another needs a
   `Hotspot-Grow:` trailer *and* a `max_loc` reduction.
   Count blank lines and comments too. The guard counts a final line even if it lacks a newline.
2b4. **Header fan-out grew?** The `header-fanout` gate
   (`header_fanout_guard.py`, ledger `header_fanout_guard.json`) counts the
   translation units whose `#include` closure holds each tracked header, from the
   static include graph at HEAD vs the merge-base. It fails when THIS PR pushed a
   tracked header over its `max_tus` ceiling, and the failure names the new
   include edge. The usual cause is an umbrella include: a widely included header
   that now includes a heavy one. Fix it by including the heavy header in the
   `.cpp` or narrower header that uses it, or by forward-declaring. A deliberate
   widening takes `Fanout-Grow: <path> reason="..."`. Growth is reported, not blocking,
   only when every new include edge starts under top-level `test/` and no production
   TU is added; anything else counts. The count is TUs, not
   executables. Most of a core header's *executable* reach is static-library
   membership: a `.cpp` in `libpulp-audio.a` including it relinks everything that
   links the library. Include hygiene cannot move that, so read link reach with
   `--build-dir build` before attributing it to includes.
2c. **Is a RED check even your fault?** Before investigating a failing check,
   run `python3 tools/scripts/pr_check_triage.py <PR#>` — it labels each red
   check REQUIRED vs advisory and PRE-EXISTING (also red / not run on main —
   not your change) vs REGRESSED (green on main, red here). Advisory +
   pre-existing red (e.g. a known-broken sanitizer lane on main) does NOT block
   the merge and is not yours to fix; only a REQUIRED + REGRESSED row needs
   action. This alone avoids chasing main-side breakage. A cancelled or
   timed-out lane gets its own **NO-EVIDENCE** verdict, not red: it produced no
   verdict at all, so rerun it rather than reading it, and a required
   NO-EVIDENCE row withholds the all-clear instead of counting as a pass. Its check-run query
   must keep `gh api --paginate --slurp`, `filter=latest`, and `per_page=100`:
   bare `--paginate` concatenates page documents and breaks its single-document
   JSON decoding past 100 check runs.
3. **Only THEN consider capacity — and verify, don't assume.** Same-repository
   self-hosted PR and merge-group `macos` gates target the event-class-v2 local
   JIT VM pool, selected by the mutually exclusive `pulp-build-pr-head` and
   `pulp-build-merge-group` event classes. M1, M3, and M5 have compatible
   profiles, but a checked-in profile is not live capacity: only a host whose
   matching Pulp gate supervisors are enabled and healthy is participating.
   Fork, hosted, workflow-dispatch, and operator selectors retain their
   separately resolved shapes.
   Confirm currently registered runners with:
   ```bash
   ghapp api repos/Generous-Corp/pulp/actions/runners \
     | python3 -c "import sys,json;[print(r['name'],r['status'],'busy='+str(r['busy'])) for r in json.load(sys.stdin)['runners']]"
   ```
   A zero-runner result is consistent with healthy idle but proves neither
   health nor failure; use queue age plus host-side supervisor/lease/VM
   evidence and exact job-to-runner assignment. At the 2026-08-30 incident
   boundary M1 and M5 participate while M3's two compatible profiles are
   intentionally disabled pending the admission-fix canary. Re-check live
   supervisor state rather than carrying that incident snapshot forward. What
   does queue independently is the **GitHub-hosted advisory lanes** (Linux,
   Windows, sanitizers, coverage, android) on GitHub's shared pool; those are
   advisory, not the required gate, so a long queue there does not block merge.
4. **Is `shipyard run/ship` failing at `stage=configure` with `D
   external/skia-build/build`?** That's the Skia symlink loop (a tracked
   machine-specific absolute symlink autofetch deletes at configure → tree-drift),
   not capacity or a code failure — the local mac validation dies before posting
   its `macos` status, so the PR stays BLOCKED with the required check absent.
   Fixed at the repo level by PR #5588 (untracked + `.gitignore`d), but a
   pre-#5588 checkout keeps the stale looped symlink until it pulls main. Recovery
   + full mechanics: the **`skia-gpu-build`** skill's Gotchas section
   (`ln -sfn ~/.cache/pulp/skia-build/build <primary>/external/skia-build/build`).

**If you don't use Shipyard + the self-hosted Mac pool:** steps 1 and 3 are
specific to that setup (App-dispatched workflows; local runners) — skip them. The
tool-agnostic rule still holds: distinguish the *required* checks from *advisory*
lanes, and verify a runner is actually busy before blaming capacity.

**Caveat to step 3 — idle Studios do NOT prove the required gate is unblocked.**
The required `macos` check is gated by a routing preamble (`classify` →
`resolve-provider`) AND is *itself* an alias job that reports the leg's outcome —
all three default to `runs-on: ubuntu-latest`. So when GitHub's shared ubuntu
pool saturates (repo-wide `actions/runs?status=queued` in the hundreds during a
PR burst), the preamble can't get a slot, the macOS leg is never dispatched, and
the required gate sits `pending` *with the Studios idle*. Tell this apart from a
real failure and from a wedged runner: `queued` preamble + `online`/`busy=false`
Studios + high repo-wide queued count = **GitHub-hosted starvation**, not a code
or hardware problem. Immediate unblock is admin-merge after local validation
(`ghapp pr merge <n> --merge --admin`, `--merge` not `--squash` to preserve the
bump marker); merging also drains that PR's ~11-workflow fan-out from the queue.
The structural fix is the `PULP_PREAMBLE_RUNS_ON_JSON` repo var: set it to a
self-hosted Linux selector (e.g. `["self-hosted","Linux","ARM64",
"pulp-build-linux"]`) to move those three jobs off the saturated pool — but only
once that pool is confirmed always-on, or the gate just starves elsewhere. It
defaults to `ubuntu-latest` (no-op) until set. A tartci launchd detector watches
for this triad; full design in
`planning/2026-07-06-ci-queue-saturation-watchdog.md`.

**Caveat to step 3 (part 2) — a *different flaky test each re-run* is Studio
oversubscription, not a code bug.** The Studio runs up to `macos_vm_cap` (2, the
Apple guest limit) concurrent build VMs. RELATIVE-timing / CPU-budget / benchmark
tests (labels `performance`, `bench`, `quality-lab` — e.g. heritage-performance's
"Representative chain stays within the shipping CPU budget", a ratio ≤ 2.0×1.10
vs an in-run baseline) tolerate steady load but NOT the load *variance* a sibling
VM's bursty compile creates → they flake whenever 2 gate builds run at once. It is
NOT a real failure and re-running makes it worse (adds load). Those labels are now
excluded from the required PR/merge_group gate (build.yml `label_exclude`) — a
perf/ratio test cannot be a required gate on a cap=2 runner; it belongs in a
dedicated cap=1 nightly/perf lane. If you see one flaking on the gate, add its
label to that exclude, don't re-run. See `planning/org-flip-status.md` §A.

## Do not add a PR "settle" wait before the gate

build.yml once had a default-off `pr-gate-settle` job that slept on a hosted
runner so a superseding push would cancel a PR run before its macOS leg
claimed a gate VM. It never ran (the variable was never set) and was removed.
Measured over 140 PR runs: pushes that land within about five minutes already
cancel the run before any VM is claimed (the preamble takes that long), and
the pushes that did cancel a claimed VM came 4 to 27 minutes apart. A window
long enough to catch them costs every native PR run that much latency to save
a few VM-minutes a day. Re-measure the push gaps before proposing it again.

## A dead lane is only visible as queue age — never as a missing runner

`.github/workflows/runner-health-check.yml` sweeps every 30 min from
`ubuntu-latest` (off-fleet on purpose — a guard on the fleet dies with the
fleet) and opens/updates one tracking issue when a lane stops serving work. Read
its issue before hand-diagnosing a stuck PR: it names the labels the stalled
jobs asked for, which is the "which lane is sick" answer step 3 above otherwise
costs you a fleet probe to get.

**Do not "improve" this into a runner-label check.** The macOS lanes are
JIT/ephemeral: a runner registers with GitHub only while it serves a job.
`gh api .../actions/runners` returning zero runners for label `pulp-studio-01`
is therefore BOTH the healthy-idle state AND the dead-lane state — the two are
indistinguishable from GitHub's side. This is a trap that has already been
walked into: a label-satisfiability probe was recommended, built on, and used to
declare a perfectly healthy lane dead. An empty runner list at 3am is not
evidence of anything. Queue age is the only observable that separates alive from
dead, and it is cause-agnostic, so it catches failure modes nobody enumerated.

**The alarm needs two conditions, and the second one is the important one.** An
alarm requires age >= 45 min AND no sign of life on the lane (nothing comparable
`in_progress`, nothing comparable *started* since the job queued). Age alone is
not enough: the measured healthy baseline is median 5 min / oldest 31 min / 3
runs past 30 min, so a "queued > 30 min" rule fires every busy afternoon. It
also mis-reads one runner grinding a 90-min job with a queue behind it as death.
A busy runner is a live runner. If you retune the thresholds, do it in
`tools/scripts/queue_age_watchdog.py` — `test_queue_age_watchdog.py` pins the
measured baseline as a must-stay-quiet case and will fail a tuning that
re-introduces afternoon false alarms. Rationale + operator surface:
[docs/guides/local-ci.md](../../../docs/guides/local-ci.md) (the `config-doc`
gate maps the workflow and the script to that guide).

**An evidence gap that never closes is a mute button.** A degraded sweep
(any failed read or truncated listing) suppresses alarms. On this repo the
*completed* run listing truncates on every sweep, so for weeks every sweep was
degraded. The watchdog listed the dead native Intel lane as a 322-minute `warn`
each night and never opened a tracker. Now, when completed-listing truncation is
the only gap, a job alarms after `2 x alarm_minutes` with no comparable job
in progress, because that truncation can only hide a finished start, not a live
one. When you add a new reason to degrade a sweep, check how often it fires.
A gap that is present on every sweep disables the watchdog. Read
`degraded=` across a day of sweeps before trusting a quiet tracker.

**`cancelled` with an empty `runner_name` means no runner picked the job up.**
Job-level `needs.<job>.result` reads `cancelled` both for a job that ran and
timed out and for one that waited for a runner until GitHub gave up. A
watchdog that files every `cancelled` as infra hides a lane with no runner at
all. `tools/scripts/unserved_job_check.py` asks the jobs API which case it was.
`nightly-intel.yml` uses it, and fails the run when no runner picked the job up.

### …but the same sweep DOES name the label, once a job is already stalled on it

The paragraph above forbids a *scheduled* label census, and that still holds.
What the sweep also does now is narrower and safe for exactly one reason: it is
**demand-gated**. Only a label set that some job has already been queued on past
the alarm threshold is ever compared against the labels online runners
advertise. Nothing queued means nothing to compare, so the 3am empty-runner-list
reading is never consulted — the failure mode the paragraph above warns about
cannot occur by construction, not by tuning. The JIT objection is bounded rather
than waved away: a healthy lane mints a runner in seconds to minutes, so a label
that has not appeared in 45 minutes is not a minting delay.

It exists because on 2026-09-21 the merge queue deadlocked for 5h30m with zero
merges: three queued `macos` jobs each asked for `pulp-build-merge-group` while
every online runner advertised `pulp-build-pr-head`. Queue age could say the
lane looked dead; nothing said which label was missing.

Three things to know before reading or touching it:

- **Unschedulable and saturated are different verdicts.** GitHub places a job on
  ONE runner carrying *every* requested label, so "schedulable" means some online
  runner's label set is a superset of the request. A superset that is **busy** is
  a deep queue on a working lane and stays silent at any age. Only "no online
  runner carries this set, busy or idle" is `unschedulable_labels`.
- **It needs `Administration: Read`, and is honestly disarmed without it.** Org
  runner groups are invisible to `repos/.../actions/runners` and this org keeps
  online runners there, so both scopes are read. `GITHUB_TOKEN` cannot read the
  org scope, so the workflow passes `secrets.RELEASE_BOT_TOKEN` when configured
  (same fallback `runner-topology-check.yml` uses). Without it the org scope
  refuses, the census records the refusal, and every reconciliation reports
  `runner_census_blind` instead of naming a label. **If you see that finding
  every sweep, the token is missing — the fleet is not necessarily sick.**
- **An empty or failed runner read is a gap, never an absence claim.** Zero
  online runners is the JIT idle state, which is precisely the reading a broken
  census also produces, so it can never license a verdict. That gap is scoped to
  this finding: it deliberately does not use the sweep-wide degraded predicate,
  because the completed-run listing on this repo is always truncated and sharing
  the predicate would leave the check permanently unable to fire. For the same
  reason the census is collected outside `snapshot["errors"]` — a new API call
  must not gain the power to silence the older alarms.

### The same sweep also answers "is every host still in it" — a different question

Queue age is about the **lane**. It goes quiet, correctly, while a lane is
being served — by anyone. On 2026-09-15 one macOS host stopped serving at
10:02Z and did not serve again for 7h06m; its two peers absorbed the load, so
every queue-age sweep in that window was right to say nothing, and six monitors
read green. Three of them had died of the same cause as the host they watched.

So the sweep also groups the required `macos` job's `runner_name` by host prefix
(`m1-`, `m5-`, `studio-` — each host's `TARTCI_RUNNER_NAME_PREFIX`) and reports
`host_stopped_contributing`, `unknown_fleet_host`, `sole_host_for_class`,
`contribution_guard_unconfigured`, `sweep_cadence`. It opens its **own**
tracking issue. A silent host is not a stalled queue; filing it as one sends
the next reader to audit a queue that was working the whole time.

This is *not* the label census the section above forbids, and the difference is
the demand floor: a host is only called silent while the fleet demonstrably
served at least 3 `macos` jobs in the same window. Below that there was no work
to distinguish an idle host from a dead one. Remove that floor and you have
rebuilt the census in a new costume — the test suite fails 3 cases if you do.

**Three measured numbers worth knowing before you touch this.**

- **Observable history is ~2.3 h, not 3 h.** `MAX_RUNS_PER_STATUS` caps each
  status listing at 60 runs, and on this repo the `completed` listing is
  *always* truncated: measured 2026-09-15, those 60 runs spanned 2.35 h. Any
  fixed window wider than that is a window the collector can never fill. The
  first draft treated the truncation as an evidence gap, which made the check
  permanently degraded, permanently unable to alarm, and permanently green.
  The cutoff is now `max(requested, oldest observed)` and every finding reports
  the span it was actually computed over.
- **One sweep costs ~245 API calls and ~4 minutes.** 4 run listings plus one
  jobs call per observed run. `GITHUB_TOKEN` allows 1000 req/hr/repo, so ~4
  sweeps an hour is the ceiling. **Do not add a `workflow_run` trigger** to
  raise the cadence: the sweep would start failing its own API calls, which it
  correctly reads as incomplete evidence and suppresses alarms on — a trigger
  that silently converts a detection guard into a quiet one. Raising the cadence
  needs the per-run jobs fan-out reduced first.
- **`*/30` is delivered as roughly `*/200`.** Measured twice on 2026-09-15: 193
  and 201 minutes between sweeps. Every detection latency here is bounded by
  that number, not by the cron expression. Each sweep now reports the gap since
  its predecessor as `sweep_cadence`, so the degradation is visible in the run
  summary instead of being invisible for a week.

Honest limit: a sweep that never runs cannot report its own absence. What is
visible then is that both tracking issues stop being updated and the workflow's
run list goes quiet in public.

### Gotcha: a `*_RUNS_ON_JSON` variable read WITHOUT `fromJSON` becomes one literal label

Same silent-queue failure as below, but the black hole is created by the
*workflow*, not by fleet drift — so the topology checker cannot see it. The lane
reconciles green, every runner carries every contracted label, and the job still
queues forever.

The value of a `*_RUNS_ON_JSON` variable is a JSON **array**. Interpolating it
straight into `runs-on:` does not expand it; GitHub takes the whole string as a
**single label**:

```
labels: ["[\"self-hosted\",\"Linux\",\"X64\",\"pulp-build-linux-x64\",\"pulp-host-macpro\"]"]
```

No runner can ever carry a label whose text is a JSON array, so the job is
queued, not failed. Found live 2026-08-16: setting `PULP_LOCAL_LINUX_RUNS_ON_JSON`
left a dispatched `Enforce version & skill sync` job queued exactly like that
while an **idle** Mac Pro runner carried all five of those labels.
`version-skill-check.yml` and `vellum-freeze-check.yml` read the variable
directly; `build.yml`, `nightly-intel.yml`, and `examples-validation.yml` wrap it
in `fromJSON`. Both required gates are now wrapped too.

Two rules when touching a `runs-on` that references one of these variables:

- **Parse it.** `runs-on: ${{ fromJSON(...) }}`, never a bare interpolation.
- **Keep every branch JSON.** Inside `fromJSON(...)` a bare `'ubuntu-latest'`
  fails to parse and takes the gate down with it — write `'"ubuntu-latest"'`.

`tools/scripts/test_resolve_linux_route.py` enforces both: one test sweeps every
workflow for an unparsed selector, the other pins the JSON-quoted fallbacks.
Diagnose a suspected instance by reading the queued job's labels — a one-element
array containing bracket characters is conclusive:

```bash
ghapp api repos/Generous-Corp/pulp/actions/runs/<RUN>/jobs --jq '.jobs[]|{name,status,labels}'
```

### Gotcha: release class labels are opt-in, and enabling them early strands releases

`PULP_RELEASE_CLASS_TOKENS` (exactly `1`/`true`) makes release-cli's darwin legs
and `sign-and-release.yml` append `pulp-release-tagged`, and
`release-path-pr-gate.yml` append `pulp-release-pr-gate`, to a self-hosted
selector (dropping `pulp-gate-fast`, as `build.yml` does for its event classes).
Unset is byte-identical routing; any other value is ignored with a `::notice::`.
Enable it only once tartci's hosts register those classes: a class-labelled job
with no serving registration queues forever (see the next gotcha). Unsetting it
is the rollback. The single implementation is
`resolve_release_runners.py --apply-class-label`.

### Gotcha: a lane pointed at a label NO runner carries is silent — and looks exactly like saturation

The trap behind step 3. Before concluding "the pool is saturated", check that the
lane can be served **at all**. GitHub does not validate `runs-on`: a job asking
for a label no runner carries is **not rejected, it is queued — forever**. No
error, no annotation, no failed check. The only symptom is jobs piling up while
the pool looks busy, which is indistinguishable from a genuine burst. So "18 runs
queued + every runner busy" is *not* evidence of saturation; it is equally
consistent with a lane routed into a black hole.

Found live 2026-07-16: `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON` targeted
`["self-hosted","macOS","ARM64","pulp-build","pulp-build-vm"]`, and **zero
runners carried `pulp-build-vm`** — the intended Tart-VM topology had drifted to
bare-metal (`pulp-build-studio`) and the variable was never reconciled. The
relief valve had been routing into nothing for an unknown period, so the queue it
existed to drain simply grew behind it. A relief valve routed into a black hole
is worse than none: it reports healthy and relieves nothing.

Check it directly — a runner must carry **every** label in the array (subset
containment, not "any label overlaps"):

```bash
# Authoritative: reconciles every lane against the live fleet.
python3 tools/scripts/runner_topology_check.py --mode=report
```

Watch for three traps when reading this by hand:

- **Zero runners ≠ broken.** Tart runners register JIT/ephemeral and exist only
  while a job runs. An idle ephemeral lane has no registered runner and is
  perfectly healthy — the release lanes look "dead" between releases. Judge those
  on *service history* (did a job recently run with that exact label set?), not
  on the registry.
- **Offline ≠ absent.** A registered-but-offline runner may just be asleep (m1 is
  intermittent). A label *nothing owns* is always a black hole. Different
  failures; don't conflate them.
- **The fleet mutates while you look.** Runner count changed between two API
  calls during this investigation. Re-read before concluding.
- **Service history cannot expire — so it cannot prove a lane is alive NOW.**
  It is a claim about the past with no staleness notion: a lane served for weeks
  and dead for three hours still satisfies it. That is how the release lane
  reported "the provisioner is alive and idle" with two releases queued behind
  it. The only surface where a dead provisioner is visible *while it is
  happening* is the queue, so the checker also reads queued-job age
  (`queued_stall_seconds`, default 1800s) and reports `queue-stalled`. Read that
  finding as "work is arriving and nothing is answering it" — strictly stronger
  evidence than `black-hole`, which only says nothing has *arrived*. Note the
  signal is queue **age**, never queue presence: on a JIT lane the job queues
  first and the provisioner then boots, so "queued + no runner" is the ordinary
  transient and a presence-based check would fire on every burst.

Related instance of the same class: `build.yml`'s busy probe needs
`Administration: Read` to call `actions/runners`; the default `GITHUB_TOKEN`
lacks it, so the probe 403s and falls back to `BUSY=0` — **silently disabling
overflow**. Whenever routing "does nothing", suspect a silent read failure before
suspecting load.

The standing guard is `runner-topology-check.yml` (hourly, opens a tracking
issue) plus the `runner-topology-selftest` ctest. Lane→label intent lives in
`tools/scripts/runner_topology.json` — edit a routing variable and its lane
together, or the drift check fails. Full rationale:
`docs/guides/local-ci.md` → "Routing contract (checked)".

The macOS target selectors in `.shipyard/ci-profiles/normal-local-fast.toml`
must carry an event-class label (`pulp-build-pr-head`). `build.yml` rewrites the
repo variable per event but leaves an explicit dispatch selector as given, so
`pulp-gate-fast` there queues a job that no runner advertises.

Before editing a lane, run `runner_topology_check.py --mode=static` (offline,
no token). Its `REACHABLE` means *declared* supply from the checked-in
advertised-labels snapshot, not live service, so a drifted installed profile
still needs `--mode=report`. Never judge the required gate by its raw variable:
build.yml swaps `pulp-gate-fast` for an event-class label before dispatch, and
the static mode projects that for you. A temporary lane value belongs in the
contract's `overrides` array with an owner and an expiry; an expired override
fails every mode. The snapshot names no host by hand: regenerate it with
`tools/scripts/fleet_snapshot.py --tartci <checkout> --write` after any
`profiles/*-macos-fleet.toml` change in tartci; the hourly topology sweep runs
`--check` and files a removed or changed Pulp registration on the same tracking
issue. Added supply and other repositories' lanes are only a warning there.
`--mode=report` also prints advisory observed-supply lines
(OBSERVED / NOT_OBSERVED / IDLE per registration, UNDECLARED_OBSERVED for an
unknown runner prefix); jobs attach to a registration by runner-name prefix and
labels, not by the registration's workflow list, because GitHub assigns by
labels alone (release-cli darwin legs have run on pulp-gate runners).

## A new download in `build.yml` must be in tartci's relay contract first

The self-hosted macOS gate VMs reach the internet only through tartci's egress
relay (`profiles/pulp-protected-macos-bootstrap-hosts.toml`). A download from a
host it does not admit fails inside EVERY gate VM at once, and reads like a
flaky network, not like your diff: a `pip install` added before the relay
admitted PyPI failed every m5 gate job for a day. The `relay-contract-hosts`
ctest (`tools/scripts/relay_contract_check.py`) now fails such a PR, naming the
host and what needs it. Fix order: land the host in tartci first, then refresh
the copy with `relay_contract_check.py --tartci <checkout> --write` in the Pulp
PR. It counts literal URLs in macOS-capable `run:` scripts plus pip/npm/brew
invocations; a download a TEST makes itself goes in its `CORPUS_HOSTS` list.

## Reading `gate-git-transfer` / `gate-artifact` lines in a macos log

A gate job on a tartci VM may take repository history and pinned archives from
a read-only host cache (`TARTCI_ARTIFACT_CACHE`; tartci `docs/runbook.md`).
Each path logs what it actually did, and those lines are the proof, not the
step duration:

- `gate-git-seed: alternates=… mirror_main=<sha>` means the checkout was seeded;
  `no host mirror` means the host has no cache (expected on hosts not yet set up).
- `gate-git-transfer: local_object_kib=N alternates=yes|no` after hydration is
  the repository bytes the job pulled over the network. Without a mirror it is
  ~113 MiB; with a current mirror a few hundred KiB. A large value with
  `alternates=yes` means the host mirror is stale: run tartci
  `scripts/artifact-cache.sh git-sync --repo Generous-Corp/pulp` on that host.
- `gate-artifact: chrome source=cache|network` and Skia's `Copied from host
  artifact cache` / `Downloaded N bytes` say where each pinned archive came from.
  A `network` reading on a seeded host means that digest is not in the cache yet.

A cache miss or a bad cache entry never fails the gate; it costs the download
the job would have done anyway.

## `Error: Failed to download` in the required macOS gate is brew, not you

A red `macos` whose log dies between `gpu-provenance-hydration: PASS` and
`Install ccache` — roughly 180 lines, no compile line, no ctest output — is the
`brew update (macOS)` step, not the branch. Homebrew exits 1 with

```
Error: Failed to download !
```

when a tap fetch misses the CDN, even though brew itself remains usable and the
run goes on to update taps successfully two lines later. That step is now
non-fatal (`|| echo …`), and the `Install ccache` step below it already retries
behind its own `brew update`, which is what actually recovers the stale-config
case the step exists for. So:

- If you see this on an older run, re-run the job; the branch is fine.
- Read past the brew group before believing a `macos` failure at all. The
  distinguishing feature of a real failure is a compile line or a ctest
  summary; a gate that died before either one failed on infrastructure.

This is the same class of trap as a 31-line preamble death from a stale base —
a required check going red for a reason that has nothing to do with the diff,
and that looks identical to a test failure at the check-name level.

## A red advisory alias does not necessarily mean tests failed

`linux` and `windows` are **alias checks**: jobs that mirror real advisory
lanes. Native `macos` is not an alias; the macOS matrix child owns that required
context directly so advisory work cannot delay it. The macOS bootstrap jobs run
only for intentional native skips or fail-closed routing/classification errors.
Alias jobs run no build and produce no build output of their own — a `linux`
alias log is about 48 lines, and it says so outright:

```
Linux leg conclusion: cancelled
Linux leg cancelled — failing linux alias (advisory only; not required)
```

**An advisory alias exits non-zero on anything not green — including
`CANCELLED`.** So a cancelled leg surfaces on the alias as **FAILURE**, and a batch that got
interrupted produces a red alias beside its own `CANCELLED` entry in the same
check list. Reading that as a second, independent failure is the trap; it is one
event reported twice.

Before treating an advisory alias as a real break, fetch **the underlying leg's
job** (`Linux (x64) [github-hosted]`, for example) or the alias's own short log.
Do not infer from the alias name alone. A red direct `macos` context is the real
required macOS job (except the explicitly named bootstrap path) and must be
triaged as such.

Two more things that mislead here:

- **Neither `AddressSanitizer` nor `linux` is a required check.** Read the
  required list live from branch protection rather than from memory — a red
  advisory lane can sit beside a mergeable PR indefinitely.
- **An alias that is QUEUED is not evidence a stale failure was superseded.** It
  is evidence that nothing has run yet.

## Never wait on a signal you did not uniquely produce

Several agents share each dev Mac, and **the bounded-build rule is what makes
their build commands collide.** CLAUDE.md requires an explicit job count on every
build, so every agent emits a byte-identical `cmake --build build -j6`. The
discipline that prevents an OOM is the same discipline that guarantees the
command lines are indistinguishable — so this hazard gets *worse* the more
consistently everyone follows the rule, not better. Do not exempt your own
pattern on the grounds that it is precise.

```bash
# WRONG — fires when a STRANGER's build ends, in a different worktree.
until ! pgrep -f "cmake --build build -j6$"; do sleep 30; done
ctest --test-dir build          # …now running against a half-built tree
```

Seen 2026-08-01 on m3: the loop matched
`sh -c cmake --build build -j6 > /tmp/oklab-build-t5.log` from another lane. The
damage is not the early exit, it is what the early exit is fed into — **missing
binaries read as failures, or worse, stale binaries read as passes.** A partial
build in this repo exited 2 while the previously built test binary reported
`All tests passed (66 assertions)`.

The same defect has both signs, which is why they look unrelated and are not:

| symptom | cause |
|---|---|
| wait returns immediately | the pattern matches **nothing** — a typo, or the process was never named that |
| wait returns at the wrong time | the pattern matches **someone else's** identical command |

Both are a wait keyed on something that is not uniquely yours.

**Wait on an artifact only your own process can produce**: the completion marker
of a command you started (`…; echo "EXIT=$?" > mine.done`), or your own log's
mtime advancing. Same move as reading a build's own exit marker instead of a
waiter's exit code, and as deleting a test binary before rebuilding it so a run
cannot be served by an artifact the build did not produce.

`pkill`/`kill` need the same care with a worse failure: **resolve the PID by
working directory, not by name.**

```bash
for p in $(pgrep -f "cmake --build build"); do
    printf '%s -> %s\n' "$p" \
      "$(lsof -a -p "$p" -d cwd -Fn 2>/dev/null | grep '^n' | cut -c2-)"
done
```

That listing has shown **six** concurrent builds across worktrees on one host; a
name match would have killed someone else's.

**While `shipyard ship` is validating, treat the worktree as not yours.** The
local mac backend builds *in the checkout* rather than a copy, so a source edit
made while it runs — a mutation control, a quick experiment, a revert — can land
in the validation build, and committing moves HEAD underneath it. Run mutation
controls in a throwaway worktree, or wait for the lane to finish. Note that a
`shipyard` process sitting in the worktree is usually just waiting on GitHub;
confirm an actual compiler is running before concluding a build is in flight.

## The gate VM's build parallelism is bounded by its RAM, not its vCPUs

tartci sizes a macOS gate VM's cores from its lane lease (`vm_cores` — 12 for
Pulp's gate lane on the Studio, 6 on a slot2 clone) but **never sets the VM's
memory**: `tart set --memory` appears only in the Linux provider, so every macOS
gate VM boots at the golden image's **8 GiB** regardless of how many cores it
leased.

`tools/ci/governed-build.sh` bounds a build by `min(cores, RAM x 0.75 / 1.5 GiB)`
when no tartci store is reachable — which is always, inside the VM, because
tartci is not installed in the guest. At 8 GiB the memory axis wins:

| VM shape | derived `-j` |
|---|---|
| 12 vCPU / 8 GiB (Studio gate) | **4** |
| 6 vCPU / 8 GiB (slot2) | **4** |
| 4 vCPU / 8 GiB (golden base) | **4** |

So **raising `vm_cores` alone cannot speed up the Build step.** The extra cores
are unusable by any memory-safe bound, and the resulting no-op reads as "more
cores did not help" rather than "the build was never asked to use them". If the
Build step's wall time is the target, the VM's RAM has to move with its cores —
a tartci profile change, not a Pulp one.

Two practical consequences:

- **Never read a leg's parallelism off the lease.** Read the `[governed-build]`
  line in the job log; it prints the branch taken and the chosen `-j`. A lease
  of 12 cores and a build at `-j4` is the expected, correct pairing today.
- **Never bound a workflow build with a literal `--parallel N`.** It is a silent
  ceiling: it keeps its value across a VM resize, so the fix above would land and
  buy nothing. `build.yml`'s `Build` step carried `--parallel 4` fleet-wide on
  exactly this reasoning until it was routed through the governor. The
  `build_parallelism_guard.py` gate deliberately does **not** scan
  `.github/workflows/**` (a `runs-on` resolves dynamically), so nothing catches
  this for you — it is the workflow author's job.

## Host-vitals preflight — back off before a saturating CI host reboots

The self-hosted Mac Studio that runs the required `macos` gate ALSO hosts the
interactive agent session and a heavy MCP stack (RepoPrompt, Figma,
chrome-devtools, several pulp-mcp). When RAM fills, macOS jetsam starts killing
processes, the window server crashes, and the host reboots uncleanly — taking any
in-flight required-gate CI job down with it and reddening the leg for reasons that
have nothing to do with the code (the 2026-07-01 incident). This whole class of
failure is **predictable ~20 minutes out** from cheap metrics, so the agent, the
CI pool, and Shipyard should all read one shared signal and back off.

`tools/scripts/host_vitals.sh` is that signal. It reports `green` / `warn` /
`critical` (exit `0` / `10` / `20`) keyed on **memory pressure first**
(`kern.memorystatus_vm_pressure_level` + fresh `JetsamEvent-*` reports), with load
only ever corroborating a warn — a healthy parallel build (load 1–2× cores, normal
pressure) never trips it. Use it before heavy work:

```bash
tools/scripts/host_vitals.sh            # one-line summary; exit code = level
tools/scripts/host_vitals.sh --json     # machine-readable
```

- **Agent admission control:** before launching a local build or a heavy MCP call
  on a CI-host session, check `host_vitals.sh`. If `critical`, don't pile on —
  ship via `shipyard pr` / GitHub-native auto-merge (survives a restart) instead
  of a foreground `shipyard`/`ci` watch, and shed idle load (close RepoPrompt/Figma
  /idle MCP) before building. `gates.sh` prints this banner advisorily on every
  pre-push.
- **A live validation build in your checkout is now visible — `gates.sh` says so.**
  Shipyard's `local` mac backend builds IN the checkout, so a validation run and
  an agent editing the tree share one directory. Editing under a running CMake
  does not fail cleanly: the build crawls and dies on the lane's `timeout_secs`,
  reporting `Validation timed out` — the target, not the cause. `governed-build.sh`
  writes `.pulp-build-active` at the source-tree root for the life of a build and
  `gates.sh` surfaces it advisorily on every pre-push. **Heed it before a merge,
  rebase, or branch switch** — a build dir can be wiped, a half-merged tree under
  a running CMake cannot be un-mutated. It is advisory and never fails a push, and
  because a push follows the damaging edit it *detects* rather than prevents; the
  value is knowing which edit invalidated which run instead of debugging a
  two-hour timeout. Distinct from `build-dir-sentinel.sh`, which guards the
  inverse invariant (do not reuse a dirty build dir).
  **A marker the check proves dead is deleted on the spot, so the dead-build line
  appears once and then stops.** Do not go delete `.pulp-build-active` by hand
  because a run mentioned it — if it is still there after a run said "reaped", the
  owner pid is alive and a build really is running in that tree. The check now
  exits non-zero only when it could *not* act (`2` malformed marker, `3` could not
  remove); `gates.sh` prints a one-line note and still does not block, because
  neither is the pusher's defect. Before this, it printed "safe to remove" and left
  the file, so the same advisory re-printed on every push forever — a permanently
  unclearing warning reads exactly like a passing check and gets skimmed, which is
  how a real line in that section would get missed.
- **A "hung"/"stuck" `git push` is almost always the pre-push diff-cover BUILD,
  not the network.** When the diff touches a coverage surface (`core/`,
  `tools/cli/`, `tools/scripts/`), `.githooks/pre-push` runs a full local
  configure + compile before the transfer. It prints a loud `DIFF-COVERAGE BUILD
  running` banner and a `…still running (Ns elapsed)` heartbeat every 30s so this
  is unmistakable — if you see those, it is a BUILD (minutes), NOT a transport
  hang. Tell: `git fetch`/`ls-remote` succeed while the push "hangs", so SSH/HTTPS
  are fine. Do NOT diagnose the network, and do NOT background-and-kill the push
  at a short timeout (that hides the banner/heartbeat). When the work is already
  validated (e.g. via `shipyard pr`), push with `PULP_SKIP_DIFF_COVER=1 git push`
  and it completes in seconds. (Learned 2026-07-07 after ~an hour lost mis-blaming
  MTU/SSH for a diff-cover build during a deps-bump push.)
  A push that only merges `origin/main` into the head the remote already holds
  skips that build on its own: `tools/scripts/prepush_merge_only_push.py` needs
  every new commit to be a merge of main whose `git merge-tree` of its parents
  is clean and equals the commit's own tree, reached from the previously pushed
  head by first parents. The hook prints `DIFF COVERAGE BUILD SKIPPED:
  merge-only push`. A hand-edited merge, a conflict resolution, any other
  commit, or any detection error runs the full build.
  On a tartci gate host (m3, `TARTCI_ROLE` not `light`) the hook refuses the
  build and reports `diff coverage: NOT CHECKED`; that refusal is never what
  blocks the push (with `PULP_SKIP_DIFF_COVER=1` or
  `PULP_DISABLE_PREPUSH_DIFF_COVER=1` it prints one informational line). A
  blocked push on m3 is another gate (often `format_changed`) named above it.
- **Continuous sensor:** `tools/scripts/install_host_vitals_sensor.sh` installs a
  per-user launchd agent (`com.pulp.host-vitals`, 60 s) that publishes the latest
  reading to `~/.local/state/pulp/host_vitals.json` and a rotating
  `host_vitals.log`. It is observation-only — it never stops a runner or kills a
  process — so it is safe to run on the required-gate host. Installed on the m3/m5
  /m1 pool. `install_host_vitals_sensor.sh --status` shows the launchd + latest
  reading; `--uninstall` removes the agent.
- **fseventsd is in the health reading** (`--json` key `fseventsd`: `rss_mb`,
  `cpu_pct`, `warn`, `warn_mb`; the human line appends `fseventsd=NMB`). It warns
  above `PULP_VITALS_FSEVENTSD_WARN_MB` (1024) but never moves the level: a
  runaway fseventsd (m5 reached 10.6 GB RSS at 107% CPU after 15 days of uptime;
  a restart dropped it to 12 MB) needs `sudo killall fseventsd`, which no
  consumer can run, so it is an alert for a person, not back-off. Because it is
  in the health reading it lands in `host_vitals.log` every 60 s, which is the
  growth-rate record: `grep -o '"rss_mb":[0-9]*' ~/.local/state/pulp/host_vitals.log`.
  `null` means the process was not found (or not macOS), never 0.
- **The published reading also carries a `build` snapshot** (`host_vitals.sh
  --build-json`: host and gate ccache hit/fill/cleanups, gate-VM count and RSS,
  tartci executing generation vs `~/Code/tartci` checkout, lease usage, wheelhouse
  count). It is sensor-only, never part of the cheap probe that gates.sh and the
  pre-push hook call. Two traps it encodes: over ssh and under launchd `PATH` has
  no Homebrew, so `ccache`/`tartci`/`tart` must be resolved by absolute path; and
  `tart list` over ssh prints NOTHING on m5 while two VMs run, so gate VMs are
  counted from `com.apple.Virtualization.VirtualMachine` processes (their RSS is
  the VM's memory; the `tart run` launcher's is not). A sensor installed before
  the snapshot existed publishes none; `build_speed_scorecard.py report` then
  probes live and labels it — reinstall the sensor to fix. **A snapshot probe can
  hang under launchd:** on m3 the host ccache lives on `/Volumes/Workshop`, and a
  launchd agent's `ccache -s` blocked in `open()` for minutes (interactively it
  takes 0.25 s), which froze the published reading because the sensor wrote
  health and snapshot together. Probes now run under a process-group deadline
  (`PULP_VITALS_PROBE_TIMEOUT`, 15 s; killing only the parent leaves a grandchild
  holding the output pipe) and health is published first, so m3's host ccache
  reads null ("stats timed out"), not stale. That health-first write carries the
  previous tick's `build` object forward (with its own `sampled_at`), because the
  fresh snapshot lands 12-25 s later and a reader in that window otherwise saw no
  `build` at all; judge snapshot age by `build.sampled_at`, not the file mtime. tartci's version on a sealed host
  comes from the launcher bundle's `source_commit` (`installed_generation`), the
  same source `tartci fleet-macos self-update` reports as "installed"; a sealed
  host has no checkout to read.
- **Before/after a change, use `report --split <ISO time>`, not the drift
  section.** `shipyard metrics watch` halves a fixed window, so a window that
  straddles a fix mixes both regimes; `shipyard metrics compare` splits only on
  whole days ago and cannot filter by target, so the split is computed from the
  same `metrics list` rows.
- **"Did this merge group actually run tests?"** The `protected-receipt-reuse`
  job publishes a `shipyard-receipt-decision` annotation per target (reused, with
  the receipt's selected/passed counts and source run, or refused, with the
  protected-base verifier's reason) and a job-summary table; every gate test step
  publishes a `shipyard-test-tier` annotation (`fast` on PR heads, `full`,
  `receipt-reused`, `not-required`, and `deferred` from a PR head's
  contract lane, without `macos-ci`). The checked-out script only renders these
  after the base verifier decided — `test_build_workflow.py` pins that the
  workspace copy is only ever called for `note`/`publish-notes`.
- **"Is the gate slower than usual on this host?"** is `shipyard metrics watch
  --project pulp-gate-steps --json` after `tools/scripts/build_speed_scorecard.py
  ingest`. Plain `shipyard metrics import github` keys self-hosted jobs by their
  ephemeral runner name (one job per "host") and stores no steps, so its per-host
  numbers are meaningless for the gate. `shipyard metrics record` keeps only the
  FIRST step for a given external id, so per-step rows need their own external id
  and live in a separate project (`pulp-gate-steps`) to keep `pulp`'s
  worker-minutes honest.
- **A whole-pool-fails-at-once red leg is infra, not code** (per
  `macos-required-leg-timeout-saturation`): if `windows` + both `macos` legs fail
  together and the diff can't explain it, correlate against host reboot / jetsam
  time and **re-run the required leg** rather than debugging the change. Active
  back-off in the CI pool (tartci auto-yield) and Shipyard (host-health dispatch
  gate + infra-vs-code classification) consume this same `host_vitals` state.

## Fork PR routing is not a self-hosted trust boundary

`build.yml` currently blanks its self-hosted macOS selectors for a fork PR and
falls through to hosted `macos-15`. That is useful defense in depth for the
checked-in workflow, but it is not access control: pull-request workflow YAML is
part of the contributor-controlled merge commit and can remove its own guard.
Repo variables also resolve for fork runs.

A deleted fork counts as a fork. Its head repository is null, so
`head.repo.full_name != github.repository` must be the test, never "non-empty
and foreign", and never `!head.repo.fork` (`!null` is true). A job a pull
request can start that reads a self-hosted-capable variable into `runs-on`
gates it on `head.repo.full_name == github.repository`. A
`resolve_runs_on.py` call passes `PR_HEAD_REPO`; without it the resolver sends
same-repository pull requests to the hosted fallback too.
`fork_runner_guard_check.py` enforces both.

The external trust boundary lives outside PR-controlled YAML. Pulp now ships two
distinct protected Proxmox provider roles in addition to the existing generic
repository-scoped pool:

- `pulp-trusted-ephemeral-pool@.service` loads
  `/etc/pulp/linux-trusted-runner-group.env`, selects the `trusted` policy,
  uses prefix `pulp-ci-ephemeral`, and adds `pulp-auto-linux-x64`. The live
  group must be exactly `pulp-trusted-build`, contain only
  `Generous-Corp/pulp`, and admit only protected-main `build.yml`,
  `pr-safe-linux.yml`, `vellum-freeze-check.yml`, and
  `version-skill-check.yml`.
- `pulp-pr-safe-ephemeral-pool@.service` loads
  `/etc/pulp/linux-pr-safe-runner-group.env`, selects `pr-safe`, uses prefix
  `pulp-pr-safe-ephemeral`, and adds `pulp-pr-safe-linux-x64`. Its exact
  `pulp-pr-safe-build` group admits only protected-main `pr-safe-linux.yml`
  for the same single repository.

Both roles fail closed unless `verify_linux_runner_group.py` proves the exact
name, repository, and selected workflows. Use a root-owned mode-0600
organization credential, or the exact root-owned non-group/world-writable
`/usr/local/bin/ghapp` helper. Capability labels without the verified
organization group are rejected.

Treat checked-out pull-request source as untrusted even when a protected
workflow orchestrates it. Runner inventory and cleanup must paginate the full
organization result set, reclaim only exact slot-scoped offline idle
registrations, and fail closed for online, busy, duplicate, or unknown states.
The organization runner group, registration, inventory, and deletion APIs need
the organization-capable controller credential; the repository runner token is
not that credential.

Protected clones require `configure-proxmox-ci-network.sh --apply` and
`--verify` before service activation. It creates no-uplink
`vmbr-ci200..202` bridges with controller `10.240.<VMID>.1/30`, guest
`10.240.<VMID>.2/30`, and source-scoped NAT while preserving `vmbr0`.
The supervisor proves controller-only SSH ingress, default-deny ingress,
private/reserved and IPv6 egress denial, and L2/IP source isolation before
registration. Stop the protected units and wait for their guests to disappear
before `--rollback`; rollback refuses attached bridges and restores the prior
forwarding state.

Do not alter the generic `pulp-ephemeral-pool@.service` contract: it remains
repository-scoped, uses the five generic labels and legacy network, and loads
only its optional per-slot `/etc/pulp/linux-runner-group-%i.env`. Retain
generic operator-dispatch capacity.

For another repository, use `proxmox-ephemeral-pool@.service` with a distinct
root-owned mode-0600 profile under `/etc/pulp/proxmox-runner/`. The profile must
set `TARTCI_RUNNER_REPO`, exact group id/name and protected-main workflow,
repository-specific labels and runner prefix, VM name prefix, golden, and a
disjoint VMID range, plus an explicit GitHub authentication mode and
repository-specific organization credential path. Generic profiles never
inherit Pulp's auth mode or credential paths; either omission fails before
provisioning.
`verify_linux_runner_group.py` then proves that the named
non-default group contains only that repository and selects exactly that
workflow. Cross-repository profiles cannot reuse `pulp-*` labels, and the Pulp
repository continues to accept only its built-in trusted or PR-safe policies.

The supervisor uses a generation-unique JIT registration, transfers the
mode-0600 encoded configuration over stdin, and bounds both GitHub-visible
readiness and broker heartbeat. Preserve the `/30` isolated bridge,
controller-only SSH ingress, L2 firewall proof, network-before-VMID lock order,
and generation-fenced deferred cleanup when extending this path. Enable a
repository's local selector only after a live eligible claim and exact
deregistration/VM/firewall teardown proof.

This is provider provisioning, not workflow routing. Keep protected PR and
merge-group Linux hosted until a separate routing change is reviewed and
enabled; an online role service is not authorization to set an automatic
selector. GitHub cannot retarget a queued local-label job, so hosted fallback
must be chosen before dispatch. Never route `pull_request_target` or
secret-bearing work to the generic pool. Exact installation, activation,
verification, and rollback commands live in `docs/guides/local-ci.md`.
The existing fork-routing regression test is defense in depth, not proof that a
runner is inaccessible to untrusted workflow revisions.
## Re-running a wedged required check

A wedged or red `macos` / `Enforce version & skill sync` run is **re-run**, not
re-dispatched — `POST actions/runs/{id}/rerun` (`ghapp run rerun <id>`), which
replays the **same event on the same merge ref** and so reports into the same
required check. A fresh `ghapp workflow run` is a different event on the branch
tip and does not stand in for it; see "Did the required checks even register"
above for why that distinction cost 2 h 48 m. The two Vellum gates are the
exception and can genuinely be dispatched — they take a `pr_number` input and
post their result to the PR head **by API** rather than relying on the run's own
check-run identity, which is precisely why they were built that way. The ordinary freeze gate uses a
separate hosted recovery workflow so the privileged dispatch event never
shares a workflow with an untrusted checkout:

```sh
ghapp workflow run vellum-freeze-recovery.yml --ref main -f pr_number=<N>
ghapp workflow run vellum-trusted-gate.yml  --ref main -f pr_number=<N>
```

Before that they declared only `pull_request(_target)` and `merge_group`, so a
wedged or cancelled run left a required check with no path back except pushing a
commit to fire `synchronize` — which rewrites the history under review to fix a
CI problem.

Both refuse a closed PR: the trusted gate posts a commit status, and putting a
fresh pending row on a merged PR helps nobody. The freeze recovery workflow is
checkout-free: it verifies the live PR base/source heads against an existing
restricted `pull_request` run and re-runs only that exact run. An in-progress or
already-successful run is refused, so recovery cannot create competing work.

The trusted gate also groups `pull_request_target` and manual dispatch runs by
PR number with `cancel-in-progress: false`. Editing a PR can fire repeatedly
without changing its head; GitHub therefore keeps the active required-check run
and only the newest pending run instead of accumulating one hosted job per edit.
Merge-group runs fall back to their queue ref, so separate queue entries never
share the PR group. Closed-PR `edited` events are filtered at the job boundary
and checked again by the resolver before checkout or commit-status mutation.
### The retarget lane's untrusted root cannot live under `$RUNNER_TEMP`

`build-macos.yml` runs every PR-controlled command as the `nobody` uid: the
wrapper `cd`s into the isolated untrusted home **as the trusted user** and only
then `exec sudo -u nobody`. So `nobody` inherits that working directory — and
if it cannot traverse to it, every untrusted command dies in `getcwd` before it
runs, with `getcwd: cannot access parent directories`. That message naming
*parent directories* rather than the cloned tree is the tell: the tree exists
and is owned correctly, the path to it is unreachable.

`$RUNNER_TEMP` is under the runner account's home, which is mode `700`. Deriving
the ephemeral root from it therefore kills the entire lane — and because
`build-macos.yml` is `workflow_dispatch`-only, nothing routine exercises it, so
the breakage stays invisible until someone reaches for the break-glass recovery
lever on a wedged macOS gate and finds it dead.

The root is derived from `/private/tmp` instead, at mode `0711` (traversable,
not enumerable), created **without** `mkdir -p` so a pre-existing path in that
world-writable sticky directory fails closed instead of being adopted. The
teardown guard's `case` pattern must carry the same base literal; if the two
drift, cleanup refuses and the untrusted tree leaks. Both invariants, plus the
root-off-the-runner-home rule, are pinned by
`tools/scripts/test_build_macos_workflow_dispatch.py`.

**Do not "fix" this by granting world traversal on the runner account's home.**
The trusted checkout lives under it; `chmod o+x` there hands the untrusted uid a
path to exactly what the two-account isolation exists to keep away from it.

## Codecov "missing lines" is usually a leg that never uploaded

When Codecov shows fewer lines than the repo has, look for a coverage leg
that produced **no report at all** before suspecting the ignore list or the
flag/component config. The failure is quiet by construction:

- The build fails, so no instrumented binary is linked and no
  `coverage.cobertura.xml` is written.
- The upload step still runs. The Codecov CLI logs
  `Some files were not found` and returns **200** — `fail_ci_if_error` is
  `false`, so nothing turns red there.
- `after_n_builds` (4) then waits forever for an upload that will never
  arrive, so the report stays *incomplete* rather than visibly broken.

So the symptom appears in Codecov's UI while the cause is a compile error in
a workflow log. Check per-OS legs first:

```sh
gh run list --repo Generous-Corp/pulp --workflow coverage.yml --branch main --limit 10 \
  --json conclusion,headSha,createdAt
# then, on a failing run, find the step that actually failed:
gh api repos/Generous-Corp/pulp/actions/runs/<id>/jobs \
  --jq '.jobs[] | select(.conclusion=="failure") | "\(.name) :: \([.steps[]|select(.conclusion=="failure")|.name]|join(", "))"'
```

Concretely (2026-07-29): the Linux leg was missing `libfontconfig1-dev`.
Skia's `SkFontMgr_fontconfig.h` includes `<fontconfig/fontconfig.h>`, so
`core/canvas/src/sdf_atlas.cpp` failed to compile and the build exited 2.

**The underlying hazard is that thirteen workflows hand-maintain the same
Linux apt list with no shared source.** They drift silently, and a drift only
surfaces when some workflow happens to compile the translation unit that needs
the missing package. When adding a Linux dependency, grep the whole
`.github/workflows/` tree rather than editing the one lane in front of you:

```sh
grep -ln "libxkbcommon-dev" .github/workflows/*.yml   # every lane carrying the list
grep -L "libfontconfig1-dev" $(grep -ln "libxkbcommon-dev" .github/workflows/*.yml)
```

A run being `cancelled` on `main` is different and usually benign: coverage
sets `cancel-in-progress: false`, and GitHub queues only ONE run per group, so
a burst of merges replaces the queued run and only the latest head runs.

## An advisory lane can be red for days and still cost you merges

A red advisory check blocks nothing, so nobody acts on it — while it keeps
consuming the hosted-runner pool the *required* checks queue behind. The Tier-1
Rosetta lane sat red for seven consecutive runs at ~52 minutes of hosted macOS per
triggering PR, and the visible symptom was required checks waiting ~16 minutes for
a machine.

So when merges are slow, audit what advisory work is running and whether it is
even producing signal:

```sh
gh run list --repo Generous-Corp/pulp --workflow <name>.yml --limit 10 \
  --json conclusion,createdAt --jq '.[]|"\(.createdAt[11:16]) \(.conclusion)"'
```

An all-red history means the lane is spending capacity to tell you nothing.

Related trap: ctest label-exclusion lists drift between lanes. `build.yml` excludes
`validation|slow|windows-pr-quarantine|performance|bench|quality-lab` on PR runs;
the Rosetta lane excluded only `validation|slow`, which let wall-clock-budget tests
run under an emulator at a third of native speed. When adding a timing-sensitive
test or label, update every lane's `-LE`.
## Moving ADVISORY work is what shortens the required path

The instinct when merges are slow is to speed up the required checks. On Pulp the
required checks are mostly fast — they are *waiting*. Measured on one PR: three
required checks each sat ~16 minutes to do under 2 minutes of work, while advisory
lanes held the hosted pool.

So the lever is relocating advisory load, not optimising required jobs:

```
UndefinedBehaviorSanitizer (macOS)   81.6m wait + 75.4m run   advisory
x86_64 Rosetta                       43.3m wait + 51.7m run   advisory
Linux (x64)                          74.8m wait + 26.1m run   advisory
GCC compile (core, Linux)            63.2m wait + 11.3m run   advisory
Build + prove (wclap)                22.3m wait + 16.5m run   REQUIRED
```

**Route advisory lanes, never required ones, to home hardware.** `runs-on` has no
automatic fallback: once a variable points at a self-hosted pool, a power or ISP
outage makes jobs queue indefinitely rather than error. On an advisory lane that is
a slow check; on a required one it strands every merge, including for external
contributors.

Pattern for adding a routable lane — ship the plumbing inert, flip later:

```yaml
runs-on: ${{ fromJSON(vars.PULP_LOCAL_X_RUNS_ON_JSON || '"ubuntu-24.04"') }}
```

Declare it in `tools/scripts/runner_topology.json` **with `unset_fallback`** in the
same change, or the hourly topology check reports an unset lane as having no route
at all. Flip one variable at a time and watch a full cycle; rollback is unsetting
it.

The native Intel Mac mini follows this pattern through
`PULP_NATIVE_INTEL_RUNS_ON_JSON`. Its dedicated selector is
`self-hosted,macOS,X64,pulp-intel-native,pulp-host-macmini`, and the workflow
falls back to `macos-15-intel` while the variable is unset. The launchd
supervisor mints one JIT identity per job and cleans its exact work directory;
never add `pulp-build`, `pulp-build-vm`, or `pulp-gate-fast`, because those would
let advisory Intel work contend for the required ARM64 gate. FileVault requires
a human unlock after a cold power cycle; treat the lane as offline until login,
not as a reason to weaken disk encryption. Preflight verifies through GitHub's
organization API that the runner group contains only `Generous-Corp/pulp` and
is workflow-restricted only to `nightly-intel.yml@refs/heads/main`; a numeric
group ID by itself is not proof of an access boundary. The credentialed
controller and workflow process also use different OS accounts: `gh`/`ghapp`
stays in the login account, while `run.sh` executes as non-admin `pulp-ci`
through the root-owned fixed-operation worker. Never put GitHub auth in the
build account or let it modify the controller/worker; the one-time hidden
uid-499 account, Xcode, immutable runner/tool golden, protected read-only warm
ccache, shim, and sudoers setup is in `docs/guides/local-ci.md`. The worker must
give each job an ephemeral home/temp root, copy the golden, kill uid-owned
processes, and remove all uid-owned temp state every cycle; cleaning only
`_work` leaves attacker-modified runner executables behind. Ccache depend mode
stays off via `CCACHE_NODEPEND=1` per the decisions contract.
## Windows is nightly-only, and that is deliberate

Windows does not run on `pull_request` **or** `merge_group`. It runs on `schedule`
and `workflow_dispatch`.

Why: Windows is the single largest consumer of hosted runner *time* and **gates
nothing** — no Windows context appears in `main`'s required checks, so the merge
queue never waits for it. It was occupying the hosted pool the *required* checks
queue behind, and with `max_entries_to_build=2` it ran twice per cycle.

The argument is **minutes, not dollars** — the org's own July 2026 usage, which
corrects an earlier claim here that Windows was "~90% of billable spend":

| SKU | minutes | share of minutes | share of cost |
|---|---|---|---|
| Windows | 94,548 | 37% | 17% |
| Linux | 88,646 | 35% | 9% |
| macOS 3-core | 66,033 | 26% | **73%** |

macOS dominates *cost* (it bills at ~10x Linux per minute), Windows dominates
*occupancy*. Moving Windows off the per-merge path buys queue throughput, not a
smaller invoice — and the macOS gate is the thing to protect, precisely because
it is both the expensive lane and the only required one.

**The nightly is the only Windows ctest lane, and until it built in parallel it
never got there.** All 140 runs from 2026-05-21 to 2026-10-04 ended cancelled or
failed; the Windows job never succeeded. The Build steps passed no parallel level,
so the default generators built serially (Makefiles `make -j1`; Visual Studio
MSBuild one project at a time) and hit `timeout-minutes` inside Build every night.
The fix is a literal `--parallel 4` on those hosted 4-core legs, the same as
`build.yml`'s hosted Windows leg. Read a cancelled nightly from the check-run
annotations ("The job has exceeded the maximum execution time"), not by grepping
the log, which also matches the workflow's own comments about `timeout-minutes`.
On a PR the `windows` check is an Ubuntu aggregate that compiles and tests nothing
on Windows (see `docs/guides/test-lanes.md`). The nightly's Windows Test step runs
after a Build that finished with errors, not only after a clean one: MSBuild keeps
building the other projects, so the targets that built are tested and the broken
ones read "Not Run". The job stays red because Build failed; do not read a Windows
ctest summary in a red nightly as a green build.
The nightly's Linux legs carry the same setup as `build.yml`'s Linux leg (an
`origin/main` fetch for the agent-capability checks, the visual-analysis Python set,
lavapipe on both architectures). A test that passes in `build.yml` and fails only in
the nightly is usually a missing setup step there, not a platform bug.

Coverage lives in `cross-platform-check.yml`: it builds and tests Windows nightly,
and its `tracking-issues` job find-or-creates a per-platform issue on failure,
reopens a closed one, and auto-closes on recovery. So a Windows regression becomes
a filed work item, not a queue tax.

Need Windows on a specific branch before the nightly:

```sh
ghapp workflow run build.yml --ref <branch>
```

A `build.yml` dispatch always includes the macOS leg, so it also spends a macOS
gate VM. When only Windows matters, dispatch the nightly with `windows_only=true`
instead.

**Windows x64 runs on our VM, not hosted.** The nightly, the WARP proof, a
dispatch's `Windows (x64)` leg, scheduled coverage, Android's Windows row, the
freshness tier-2 build and `control-shipping-native`'s `windows-x64` leg take the
self-hosted Windows x64 lane (the Mac Pro slot) through
`tools/scripts/windows_runner_selector.py --route`. Hosted needs an opt-in:
`allow_hosted_windows`, `PULP_ALLOW_HOSTED_WINDOWS=1`, or
`PULP_LOCAL_WINDOWS_X64_RUNS_ON_JSON='"windows-latest"'` (that last one takes the
lane out of service and changes nothing else). No pull request reaches the lane. The
fork check runs first, and a missing head repository counts as a fork. A pull
request's control-shipping and coverage Windows legs run hosted only with the
opt-in, and are otherwise left out. The lane is one serial VM, so a scheduled
coverage leg is left out while another Windows x64 job waits; a dispatch always
queues. The table
is in `docs/guides/local-ci.md` ("What runs on it"). `windows-cli-compile.yml`, the
three `build.yml` compile gates and `release-cli.yml` stay on `windows-latest` on
purpose. Pass `windows_runner_selector_json` to pin a run to a specific runner. A run with either input set skips
`tracking-issues`, so a red result on a new runner never files or closes the main
tracking issue. Read where the job actually ran from the job's `runner_name`.
The selector passes through `tools/scripts/windows_runner_selector.py` first, which
refuses macOS, Linux, gate-pool and preamble labels. A dispatch with either input set
runs in its own concurrency group, so it never displaces a pending nightly.

**Before "fixing" this by putting Windows back on merge_group**, note the trade was
explicit: up to ~24 h of latency on a Windows regression, bought with merge-queue
capacity. Revisit only if Windows parity becomes an active workstream rather than a
background one.

**`windows-installer.yml` also runs on a pull request.** It runs
`test/test_installer_checksums.ps1` in Windows PowerShell 5.1 and PowerShell 7
when `install.ps1` or that test changes, then once more in 5.1 as an ordinary
user. The runner's own account is an administrator, which hides missing rights.
The command selection cases use a temporary registry key for PATH.
They leave the real user settings alone and model both NTFS case policies.
Use Windows for this test. On macOS and Linux, PowerShell hands `pulp.exe`
to the desktop to open, so the script refuses to run there.

**The one PR-time exception: `Windows CLI compile (MSVC)`.** The 24 h latency is
not harmless for the CLI, because `release-cli.yml` compiles it with MSVC on every
tag: an MSVC-only error under `#ifdef _WIN32` (a helper defined twice in
`tools/cli/kit_profile_verification.cpp`, C2668) failed the Windows legs of
v0.897.3, v0.898.0 and v0.899.0 on 2026-10-03, and the nightly that should have
caught it had been cancelled on both preceding nights.

`windows-cli-compile.yml` compiles `pulp-cli`, `pulp-mcp` and `pulp-lv2-ttlgen` when
`tools/scripts/windows_cli_compile_scope.py` says the change can reach them
(`tools/cli/`, `tools/mcp/`, `tools/lv2-ttlgen/`, its loader headers,
`tools/cmake/`, or C/C++ carrying a Windows/MSVC marker). Each relevant change
uses one hosted Windows job. It is advisory. Its main-push runs post a
`Windows CLI compile verdict` check, which feeds a **blocking** pre-tag check in
`auto-release.yml` (`windows_cli_release_precheck.py`): while the newest verdict
for an ancestor of the tagged commit is a failure, the SDK tag is withheld and the
step summary says why. The check reads check runs with `checks: read` — do not
"simplify" it to the workflow-runs API, which needs an `actions` scope that
auto-release deliberately does not hold. Read it as:

- **`SDK tag withheld` on an auto-release run** — main does not compile with MSVC.
  Fix the code; the first push after a clean `Windows CLI compile (MSVC)` run tags
  the current version. Do not tag by hand, and do not set
  `PULP_RELEASE_WINDOWS_PRECHECK=off` unless the lane itself is broken (that
  variable disables the check).
- **A red run on main** (the push compile, or the daily `release-configure`)
  opens `off-gate red: windows-cli-compile` or `off-gate red: release-configure`.
  Neither check is required; the issue is how it is noticed.
- **A red `Windows CLI compile (MSVC)` on your PR** — it cannot flake on code: it
  runs no tests. A failure in `Build CLI targets (MSVC)` is a real MSVC error; a
  failure in an earlier step (bootstrap, toolchain) is runner trouble: the verdict
  job is skipped, so the pre-tag check ignores it too.
- A second blocking pre-tag check withholds the SDK tag while an
  agent-capability counter is pending
  (`agent_capability_manifest.py --require-assigned`). The version-at-land bump
  assigns pending counters; a withheld tag here means that assignment failed,
  and its run log names why. See `docs/guides/release-watchdog.md`.
- The MSVC build step invokes `bash tools/ci/governed-build.sh cmake --build
  build-win-cli --target pulp-cli pulp-mcp -- -k 0`. Keep the wrapper even though
  the hosted Windows runner is single-tenant: it supplies the same bounded
  parallelism and build-directory lock contract as the other emitters, and the
  wrapper's MSYS path handles the runner without attempting POSIX-only lock
  probes.
- The step `Test exceptions behind the Skia and Dawn archives` proves that a
  Windows program linked against the SDK can still catch standard exceptions.
  The prebuilt archives carry their own copies of those classes, and the wrong
  copy loses the message. The step downloads the newest published SDK, copies
  this checkout's `FindSkia.cmake`, `PulpLinkObjects.cmake` and
  `windows_std_exceptions.cpp` over it, and builds and runs a small program. A
  module that `FindSkia.cmake` newly includes has to join that list. It does not build an SDK from the checkout,
  so a mistake in the install rules or the target export passes here. The
  nightly Windows build is the first run that tests the whole change.
- **Promoting it to required** needs a `merge_group` trigger plus the ruleset
  entry. The scope job always reports and an irrelevant change skips the compile
  job (a skipped job satisfies a required check), so nothing else changes.

Related, and rejected on measurement: moving the Ubuntu preamble jobs off the Macs.
`pulp-preamble-m5` and `pulp-studio-02` do also carry the `pulp-build` gate label,
so the starvation mechanism is real — but it is ~0.6 min of Mac time per run, and
the `linux`/`windows` alias jobs are `needs: build`, not pollers, so they never hold
a slot for a build's duration. Relocating them pushes four more jobs into the
contended hosted pool to reclaim half a minute.
## A cache that never restores still costs the whole budget

The repository's Actions cache has a 10 GB cap and evicts the least recently
used entries. On 2026-10-13 it sat at 9.997 GB, and 6.5 GB of that was two
entries that never restored:
- android.yml's `android/app/.cxx`: 0 of 10 sampled jobs restored it. Its key
  could not track the sources, so every main push saved another 3 GB.
- cross-platform-check's `Linux-gradle` entry, which bundled `.cxx` into 3.5 GB.
  It was evicted before every nightly run (0 of 7).

They pushed out the Windows build ccache that PRs restore. So:
- Cache downloads (Gradle caches, archives keyed on their pin, ccache), never
  build trees.
- Split `actions/cache/restore` and `actions/cache/save`, and save only on a
  push to main. PR and merge-queue refs can read main's entries but nothing else
  can read theirs.
- Guard both on `runner.environment == 'github-hosted'`. Self-hosted runners
  keep these paths on local disk.

- Save a compiler cache when it is out of date, not when a CMake file changes.
  `build.yml` saves after a main build with 150 or more misses. On 2026-12-28
  and 29 its CMake-hash key kept two outdated entries: 25 pull request jobs each
  compiled about 600 files again (17 minutes), while 15 saves of 1.3 GB went out.
- Do not store an entry per commit from a workflow that only runs on main. The
  non-Skia guard and CodeQL's overlay databases wrote about 800 MB a push.

Check the budget with `gh api repos/Generous-Corp/pulp/actions/cache/usage` and
`actions/caches?per_page=100`. An entry whose `ref` is a PR or
`gh-readonly-queue` ref is quota nothing else can read.

## A cache that looks configured can be saving nothing

`actions/cache` reports success whether or not the path it was handed contains
anything. So a cache step can sit green for months while every build re-downloads
its dependencies. Verify the path a tool actually writes to, not the one the
workflow names.

`build.yml`'s FetchContent cache listed three paths and populated none:

```
Linux    cached ~/.cache/Pulp/...   CMake writes ~/.cache/pulp/...   (case)
Windows  cached ~/AppData/Local/Pulp/Cache/...   CMake uses $LOCALAPPDATA/Pulp/fc
macOS    path matched — but the sources never left <build>/_deps
```

The underlying cause is worth knowing before touching any of this:
`pulp_configure_fetchcontent_base_dir` in `tools/cmake/PulpFetchContent.cmake`
**returns early unless `WIN32`**. It is a MAX_PATH workaround for MSBuild, not a
cross-platform cache. Off Windows, `FETCHCONTENT_BASE_DIR` keeps its default of
`<build>/_deps`, so sources live inside the build tree and cannot survive it.

Cost when it is broken: **414 s cold configure vs 119 s warm**, measured on an
identical tree — roughly 295 s per clean build. three.js is the bulk of it, a
2.2 GB git clone fetched whenever `PULP_BUILD_TESTS` and `PULP_ENABLE_GPU` are both
ON, which is the default on `pull_request` and `merge_group`.

To check a cache is real rather than nominal:

```sh
# in the guest/runner, after a configure
du -sh "$FETCHCONTENT_BASE_DIR" 2>/dev/null || echo "nothing cached"
```

Same idea applies to the self-hosted golden images: bake with the flags CI actually
uses, or the golden warms a cache the real jobs never touch.

## GitHub workflow gotchas

- **An integration that is off by default is absent from the release SDK
  unless the release leg turns it on.** `PULP_ENABLE_PULP_VELLUM` defaults
  OFF, and only `vellum-sdk-consumer.yml` set it, so released SDKs carried no
  `Pulp::vellum` and every `--ui vellum` project failed at configure. The
  darwin-arm64 leg of `release-cli.yml` now fetches the `pulp.lock` Vellum SDK,
  verifies its digest, builds the bridge, and fails the release through
  `tools/scripts/check_vellum_sdk_staging.py` if the staged SDK lacks it. A
  consumer-lane green says nothing about what the release ships.

- **A pre-push gate that reads the working tree can pass a commit it never
  saw.** The push sends HEAD's commit; a file fixed on disk but not committed
  let a bad commit through the encoding lint. The hook now hands the pushed
  commit to the encoding lint (`--head`), docs-noise (`--commit`),
  format_changed (`--check --rev`), the conflict-marker check (`--rev`, the
  files the push changes) and compat aggregate (`check --rev`), all reading
  blobs through `gate_common.commit_blobs`. Source contracts, the
  single-backend guard and the negative-capability check still read the
  working tree (they walk directory trees); the hook warns when tracked files
  differ from the pushed commit. A new content gate should read the pushed
  commit's blobs, not disk.
- **A gate that did not run is not a pass.** The merge-tree checks exit 4
  (NOT_CHECKED) when one times out or cannot start; gates.sh exits 4 and the
  pre-push hook blocks on it (bypass: `PULP_PREPUSH_ALLOW_NOT_CHECKED=1`).
  Each check's timeout is a 60 s floor, scaled up with 1-minute load per core past one (180 s at 2.5 per core), capped at 240 s; a timed-out check is retried once at double the limit before it reports NOT CHECKED (still exit 4, fail closed), and each timeout prints elapsed time, load and the env var;
  `PULP_MERGE_TREE_CHECK_TIMEOUT` overrides the first limit.

- **A workflow that runs a test binary by name breaks when that suite joins
  a test group.** `pulp_add_test_suite(... GROUP <group>)` compiles the
  member into the group executable, so `./build/test/<member>` no longer
  exists. The tracing workflow kept calling the old session binary for a
  month (exit 127) after its build step had been moved to the groups. Run a
  member as `./build/test/<group> -# "[#<source stem>]~[.]"`, the spec
  ctest uses; Catch2 fails a spec that matches no case, so a later move
  fails loudly.
- **A path-filtered workflow that runs a Python test must also list the
  modules that test imports.** `workflow-lint.yml` ran
  `test_view_audio_archive_manifest.py` only when that test or
  `view_audio_archive_manifest.py` changed, not when `nm_symbols.py`, which
  both import, changed. A reader change in `nm_symbols.py` went green on its
  PR and turned Workflow lint red on `main` at the next push that matched the
  filter, so every later PR inherited the red. When a workflow step runs a
  test, add the test's local imports to both its `pull_request` and `push`
  path lists.

- **Node 20's npm 10 cannot resolve some packages fresh; a lockless `npm
  install` job reds permanently while passing on a dev machine.** npm 10
  crashes in `#loadPeerSet` with "Cannot read properties of null (reading
  'edgesOut')" on vitest 4's optional peer set (jsdom -> canvas); the npm 11
  on a dev Mac resolves it fine. `@pulp/import-ir` failed this way on every
  nightly for a week. Give the package a lockfile and use `npm ci`. Generate
  that lockfile with npm 10 (`npx -y npm@10 install --legacy-peer-deps`):
  npm 11.19 wrote vitest's nested `@esbuild/*` platform entries without
  `optional`, so `npm ci` then refused with `notsup` on every other CPU.
  Reproduce with `npx -y npm@10 ci` before pushing.

- **An hourly-or-faster cron here fires about once every five hours.** GitHub
  delays `schedule` events under load and drops the backlog; daily crons still
  fire daily, five to seven hours late. Never assume a `*/15` or `*/30` safety
  net ran recently because its cron says so: read its last run. The fix is
  `.github/schedule-backstop.json` plus tartci's schedule-backstop agent, which
  dispatches listed workflows at their cadence; `schedule_backstop_check.py`
  fails a new hourly-or-faster cron that is neither listed nor excluded, and a
  listed one whose cadence, dispatch inputs, concurrency group, or runner no
  longer match what the dispatcher assumes.
  - **Do not filter workflow-run listings with `branch=` when freshness
    matters.** A cold `actions/workflows/<file>/runs?branch=main` read returned a
    page days to weeks old in 6 of 26 tries; the unfiltered listing was current
    in 26 of 26. Filter `head_branch` client-side.

- **An `upload-artifact` with no `retention-days` inherits 90 days, and Actions
  storage is billed per ACCOUNT and shared across every repository in it.** That
  makes it the rare CI cost that becomes a *different repo's* outage: when the
  account's storage quota is exhausted, uploads start failing in repositories
  that never uploaded anything large, and the workflow whose artifacts filled it
  is not the one that goes red. Diagnosing from the failing repo alone leads
  nowhere, because nothing there is wrong.
  - **Read a storage-quota symptom as account-wide, not repo-local.** Check
    every repo in the account for large uncapped uploads, not just the one that
    failed.
  - **Cap by what the artifact is for, not uniformly.** A per-platform release
    binary that also ships as a GitHub Release asset is a job-to-job hand-off
    and wants days, not months. A failure-only fuzz reproducer wants the long
    retention, because a crash input that expires before anyone downloads it is a
    lost bug — and it costs almost nothing, since green runs upload nothing.
  - **Set the long retention explicitly when you mean it.** An inherited 90 and
    a deliberate 90 look identical in the YAML, so the next audit cannot tell a
    considered decision from a forgotten default and will "fix" it.
### Action major pins drift silently — the gate is a test, not a warning

GitHub retires the Node runtime under an action's *old* major and then forces
that major onto the newer runtime, emitting a deprecation annotation. That
annotation only exists on a live run, so a stale pin is invisible to every
local gate and is normally found by a human reading warnings. Pulp therefore
pins the major in one place and asserts it:

- `tools/scripts/test_workflow_lint.py::ActionMajorPinTests` scans every
  `.github/workflows/*.yml` and fails when any `actions/<name>@vN` falls below
  `MINIMUM_MAJOR`, or when one action is pinned to two different majors across
  workflows. The split-pin check is the one that catches real drift: a new
  workflow copies the current pin while the old ones keep the obsolete major.
- `actions/setup-python` is pinned at **v6**; v5 was forced onto Node 24 and
  began emitting a Node 20 deprecation annotation.
- Raise `MINIMUM_MAJOR` when bumping an action — do **not** add a second
  version assertion to an individual workflow's test. The per-workflow tests
  deliberately match `@v\d+` so a routine bump touches one invariant.

`actions/checkout`, `actions/cache`, `actions/setup-node`, and
`actions/upload-artifact` are still split across majors and are NOT yet under
this invariant; add them one action per PR so a runtime regression stays
bisectable.


- **A cache-save step gated on `github.event_name != 'pull_request' &&
  github.ref == 'refs/heads/main'` is dead code unless the workflow has a
  `push:` trigger.** GitHub's cloud cache scopes a PR-written entry to that
  PR's own ref, so PR runs can never warm each other and only a default-branch
  non-PR run publishes a shared entry. `build.yml` had that gate with no `push`
  trigger, so both `Save …` steps were unreachable and their `Restore …`
  partners were a permanent miss. Two traps when fixing this:

  1. **The base must be event-aware, or the fix no-ops.** `classify` diffs
     `<base>...HEAD`. On a push to main the checked-out HEAD *is* the new main
     tip, so `origin/main` resolves to HEAD and the diff is always empty. The
     classifier is fail-closed (empty ⇒ build), so this reads as "working"
     while never once distinguishing a docs merge from a core merge. Use
     `github.event.before` on push, `github.event.pull_request.base.sha` on PR
     — `tools/scripts/resolve_classify_base.py` owns that mapping, including
     the all-zero-sha fallback that `event.before` carries when a push creates
     a ref.
  2. **Never let the new trigger schedule work on the self-hosted Macs.** They
     serve the one required check and keep ccache + FetchContent on local disk,
     so a macOS leg on a push burns required-gate capacity to upload nothing.
     `resolve-provider` omits the macOS leg for push events; the aliases and
     `windows-*-gate` jobs skip too (otherwise a terminal reporter would search
     for a matrix leg that deliberately was not created). Scope saves to
     `runner.environment == 'github-hosted' && runner.os != 'macOS'` — the
     restore side's `runner.os != 'macOS' || …` disjunction is wrong here, it
     re-admits self-hosted non-macOS runners.

  Push runs are also exempt from `cancel-in-progress` (they share the
  `refs/heads/main` group; cancelling one discards the cache it exists to
  publish). Covered by `tools/scripts/test_resolve_classify_base.py`.

- **Every `on: schedule` workflow must carry the fork guard.** When someone forks
  the repo, GitHub copies all workflows and runs the scheduled ones on the fork's
  default branch — then emails the fork owner whenever one *fails*, which our
  monitors reliably do on a fork (they probe this repo's state or use secrets the
  fork lacks). So each entry job (a job with no `needs:` — dependents cascade-skip)
  of a scheduled workflow gets:

  ```yaml
  jobs:
    check:
      if: github.event_name != 'schedule' || github.repository == 'Generous-Corp/pulp'
  ```

  compose it with an existing condition as
  `if: (github.event_name != 'schedule' || github.repository == 'Generous-Corp/pulp') && (<existing>)`.
  It only suppresses the **schedule** event on forks — `push` / `pull_request` /
  `workflow_dispatch` are untouched, so PRs to this repo (which run in this repo's
  context) and manual dispatches behave exactly as before. A workflow that
  *should* run on forks' schedules opts out with a top-of-file
  `# fork-guard-exempt: <reason>` comment. This is **enforced**:
  `tools/scripts/scheduled_workflow_fork_guard_check.py` runs in `gates.sh`, the
  pre-push hook, and `workflow-lint.yml`, so a new scheduled workflow missing the
  guard fails the PR. Add the guard when you add the workflow.
- **Codecov "total lines/files dropped" is usually upload starvation, not config drift.** Three guard layers catch different failures: `test_coverage_surface_contract.py` plus the Codecov config tests guard the semantic producer/component inventory; semantic verifiers plus `.github/actions/upload-codecov-report` reject missing/empty inputs and emit a receipt only after Codecov transport succeeds; `coverage-upload-watchdog.yml` treats main as fresh only when one run has exact Linux, macOS, Python, Apple, Android, and React receipts that Codecov reports merged for that exact run. Windows is inventoried and monitored but remains best-effort while its bounded suite can exceed the cap. This catches a report failure, transport failure, cancellation, or Codecov processing stall without putting coverage in protected main's required-check set. When triaging, inspect the semantic manifest, exact receipts, and Codecov upload records before changing `codecov.yml`.
- **Parallel source coverage needs both an LLVM merge pool and a tolerant final merge.** `LLVM_PROFILE_FILE=...%Nm...` must use a pool at least as large as bounded CTest parallelism; plain `%m` is a one-file pool and parallel Linux exits have corrupted its header. In `scripts/run_coverage.sh`, never add `%p`: one profile per test process put tens of thousands of shards on disk at once and filled the hosted Linux runner's root volume mid-suite (75 GB free to 6 GB in about eleven minutes); `%8m` bounds the count at binaries x 8. The pool is keyed by `%m` (module signature), so binaries never share one; `run_coverage.sh` fails a full run closed when the pools cover fewer than half its test binaries, the signature of profiles colliding and being dropped. `tools/scripts/local_diff_cover.sh` keeps `%p-%m`: it has no module-count guard, and an earlier `%Nm` pool there left 7 files for hundreds of binaries. A killed/timed-out test can still truncate one pooled shard, so both hosted and local/SSH scripts merge with `llvm-profdata --failure-mode=all` but fail closed when invalid shards exceed both 25 files and 5% of the pool. Do not revert either half to a single `%m` file or default `failure-mode=any`: one bad shard then blackholes every otherwise-valid report.
- **Native Linux apt dependencies have one owner.** Workflows that compile native Pulp use `.github/actions/install-linux-build-deps`, backed by `tools/ci/install_linux_build_deps.py` and capability profiles in `tools/ci/linux_build_deps.json`. Toolchains and lane-specific utilities are explicit `extra-packages`; do not add a workflow-named profile. `linux_build_deps_workflows.json` enumerates adopters and intentional direct-apt exclusions, and `test_install_linux_build_deps.py` fails workflow-lint when a new apt workflow is unclassified or an adopter copies canonical packages. Add a shared native dependency to the manifest once; add a one-lane tool at that lane's action call.
- **`control-shipping-native.yml` proves real installed-SDK artifacts.** Its
  path-scoped, advisory five-leg matrix builds production-stripped plug-ins on
  macOS universal, Linux x64/arm64, and Windows x64/arm64, then preserves and
  consolidates canonical scanner evidence. The Windows ARM leg uses the
  `windows-11-arm` runner and `-A ARM64`; its scanner architecture is
  `arm64-win`. This is installed-SDK format/architecture evidence with GPU
  disabled, not Spectr Skia/Dawn, DAW, audio, or Perfetto acceptance. AAX proof
  is allowed only on a protected-`main` push with the external SDK secret; PRs
  must report it as unavailable rather than weakening the native matrix. Keep
  `test_control_shipping_native_workflow.py` and
  `test_verify_control_shipping_native_evidence.py` wired into
  `workflow-lint.yml` when changing this contract.
- **`web-plugins.yml` is the headless-browser web lane (advisory).** It builds
  Pulp's WAMv2 (Emscripten) and WebCLAP (wasi-sdk) web plugin formats on a Linux
  GitHub-hosted runner and runs every web validation, including the browser
  fixtures in headless Chrome (`browser-actions/setup-chrome` +
  `playwright-core`, which drives the system Chrome — no browser download). It is
  deliberately NOT on the self-hosted VMs: a headless-Linux browser lane needs
  emsdk + wasi-sdk + Chrome, all of which install cleanly on GitHub-hosted, so no
  golden VM or QEMU work is warranted. The WAM build vendors choc by cloning the
  pinned fork (PulpWam.cmake needs `PULP_WAM_CHOC_INCLUDE`; the WebCLAP build
  FetchContents choc/clap itself). The browser drivers are
  `examples/web-demos/*/{browser-test,browser-host}/validate.mjs`; run them
  locally with a system Chrome/Canary via `node validate.mjs --screenshot out.png`
  (set `CHROME_PATH` or pass `--browser`). The WAM node validations also cover
  the in-worklet **rack** path (`wam_rack_runner.mjs` against the
  `PulpPluckGainRack` target — the only committed consumer that compiles
  `wam_chain_entry.cpp`/`WamChainBridge`), the wire protocol + version-skew
  bridge contract (`core/format/src/wasm/wam-runtime.test.mjs`, pure JS), and
  hostile-state rejection (overflow/CRC/truncation) folded into
  `wam_feature_runner.mjs` — so a regression in the state codec or chain runtime
  fails here rather than only in a browser.
  The WAM and WebCLAP fixtures run with `PULP_WEB_UI` on and off. The off job
  checks the compile databases for editor sources and configures SuperConvolver
  without setting `PULP_WEB_UI` to verify the default. Editor and GPU-worker
  fixtures set `PULP_WEB_UI=ON` explicitly. The SuperConvolver UI fixture also
  sets `PULP_WEBUI_GANESH_TEST=ON` and runs with
  `--require-ganesh-test` so CI fails if the test export is missing.
- **The player tests in `web-plugins.yml` also check the copied WAM glue.**
  `python3 tools/web/sync_glue.py` compares it byte for byte with
  `core/format/src/wasm/`. A red step means the two differ. Make the change
  in `core/format/src/wasm/`, then refresh the copy with `--write`.
  The same filtered job compiles `test/fixtures/web-consumer.ts` with pinned
  TypeScript 5.9.3 and imports the package at runtime. Keep both checks when
  changing the web player's public declarations or package exports.
- **`web-plugins.yml` also hosts a non-browser job: `Timeline fixture corpus
  (WASM)`.** It builds `pulp-fixture-runner` through the Emscripten-only root
  `core/interchange/wasm` and runs the timeline conformance corpus under node
  (`tools/ci/wasm-fixture-lane.sh`). It lives in this file only to share the
  emsdk pin — it needs no Skia slice, no Chrome, no wasi-sdk, no npm, and
  finishes in about a minute, so it is a sibling JOB and not a step in the lane
  above. When adding another emsdk-only check, follow that shape rather than
  appending to the browser lane. The lane script runs the corpus twice on
  purpose (good corpus green, broken copy red); if you ever "simplify" it to one
  run, you have deleted the only thing proving the wasm build validates
  anything.
- **The GPU-audio proof inside `web-plugins.yml` needs a real GPU, so it is a
  macOS job.** The Linux leg has **no WebGPU adapter at all** (measured:
  `--use-webgpu-adapter=swiftshader` and `forceFallbackAdapter:true` both return
  null), so `validate-gpu.mjs` there **skips with a named reason and exits 0** —
  and a non-gating probe step prints what `requestAdapter()` actually returns, so
  "does Linux CI have a software adapter yet?" stays a measured question rather
  than an assumption. The real gate runs on macOS with `PULP_REQUIRE_WEBGPU=1`,
  which turns "no adapter" from a skip into a failure. If you see the GPU-audio
  proof "passing" on Linux, it did not run. The macOS job does not run on pull
  requests either: `resolve_advisory_macos_runner.py` accepts a self-hosted
  selector only on `workflow_dispatch`. Dispatch it for a change to
  `gpu_compute.cpp`, or run `validate-gpu.mjs` and `page-gpu.mjs` on a Mac.
  Two traps when editing that job: `pulp_add_wclap(Foo)` declares the CMake target
  as **`Foo-wclap`** (the bare name is a hard "No rule to make target"), and the
  emsdk `llvm-nm` must be on `PATH` or `verify_wasm_skia_slice.py` — which exits 77
  to mean CTest-SKIP — kills the step under `set -e` instead of skipping.
- **`wclap-cloudflare.yml` is WebCLAP's canonical-host lane (Cloudflare Pages).**
  Separate from `web-plugins.yml`: it builds the threaded WebCLAP PulpGain module
  (pinned wasi-sdk), assembles a self-contained deploy dir, proves it headlessly
  under the real `_headers`, then owner-gated-deploys. Two pages are assembled +
  proven: the single-plugin isolation page (`assemble.mjs` → `validate-deploy.mjs`)
  and the **shared-player** WebCLAP demo (`assemble-player.mjs` → `player/` →
  `validate-player.mjs`) — the latter mounts the SAME `@danielraffel/web-player` shell the
  WAM demos use, driven by the WebCLAP adapter (a worklet-resident CLAP host), and
  asserts crossOriginIsolated, real-time render (worklet quanta ≈ `sampleRate/128`
  per wall-second), an audible param change that updates the shared widget, and a
  `clap.state` round-trip. The lane also runs the `@danielraffel/web-player` adapter unit
  tests (`packages/pulp-web-player` — `npm test`), which include an ABI-parity
  check that the worklet's inlined CLAP struct offsets match `wclap-abi.mjs`.
  Those two pages host PulpGain, an effect, so they cannot see an instrument
  that loads and stays silent. Two more steps do: `wclap-processor-sound.mjs`
  drives the shipped worklet in Node with the in-repo `TestTone` and PulpGain,
  and `validate-pages.mjs` starts every assembled page and checks its output.
  The gallery repositories are not pinned, so on pull requests and merge groups
  a failing gallery page only warns; a publishing run fails and does not deploy.
  Hard-won gotchas encoded there: posting a `WebAssembly.Module` INTO an
  AudioWorklet is silently dropped in Chrome (transfer the raw bytes and compile
  in-worklet), and transferring an `ArrayBuffer` OUT of an AudioWorklet is
  unreliable (the receiver gets a detached buffer) — clone small payloads (state,
  sysex) instead, and never transfer a caller-owned buffer (it detaches theirs).
  **It also needs TWO EXTERNAL CHECKOUTS, and forgetting them is a silent build
  with a loud, misleading failure.** The gallery's 23 plugins do not live in pulp —
  they are in the public `danielraffel/pulp-example-plugins` and
  `danielraffel/pulp-classic-effects` repos (the examples-out-of-core split), and
  `wclap-build/CMakeLists.txt` declares each gallery target ONLY IF its plugin
  header is present, skipping it quietly otherwise (deliberately — that is what
  keeps the in-repo build green without the externals). So a job that checks out
  pulp alone builds exactly PulpGain, skips all 23 without a word, and then dies
  hundreds of lines later in `assemble-gallery.mjs` with *"missing wasm for
  example-plugins/mono-synth"* — which reads like an assembler bug and is not one.
  The two roots default to SIBLINGS of the pulp checkout, which `actions/checkout`
  cannot produce (a `path:` cannot escape the workspace), so clone them under
  `_ext/` and pass `-DPULP_EXAMPLE_PLUGINS_DIR` / `-DPULP_CLASSIC_EFFECTS_DIR`.
  The lane now asserts a couple of gallery wasms exist right after the build, so
  the cause is reported where it happens rather than downstream.
  Because this is a required context, the workflow still starts on every PR;
  `webclap_relevance.py` only skips the expensive setup/build/proof steps for an
  unrelated diff. Relevance is evaluated with the classifier fetched from the
  trusted base SHA and includes both names of renamed files. Pull requests use
  the files API and fail closed at its 3,000-file cap; merge groups diff the
  complete speculative queue head against `merge_group.base_sha`, so an
  unrelated queued group can take the same fast path without dropping the
  required context. A missing base, failed fetch/diff, or workflow/classifier
  self-change still runs the full proof. Never expose `GH_TOKEN` to the
  PR-controlled checkout while resolving relevance. The same protected-base
  generated-version-bump verifier runs before ordinary WebCLAP relevance. It
  may fast-green an exact release-bot bump because only version scalars changed;
  branch names, labels, commit subjects, or path lists alone are never
  sufficient. The verifier itself is trusted code and is the only process in
  that decision path that receives `GH_TOKEN`.
- **`screenshot-sync` is a three-layer gate that mirrors skill-sync.** A repo opts
  in by committing a `.pulp/screenshots.toml` manifest (presence == opt-in);
  `tools/scripts/screenshot_sync_check.py` then diffs the manifest's `[trigger].paths`
  and fails when a triggered target's committed PNG/OG image wasn't refreshed.
  Wired identically to skill-sync: PostToolUse hint in
  `hooks/scripts/cli-plugin-sync.sh`, pre-push report in `.githooks/pre-push`, and
  authoritative CI step in `version-skill-check.yml`. Bypass a single commit with a
  `Screenshot-Sync: skip target=<id|all> reason="..."` trailer. Pulp core itself is
  NOT opted in (no manifest), so the gate no-ops here; it exists for downstream
  plugin repos (GPU NAM, example plugins, Bendr) and the WCLAP/WAM OG images.
- **Android native `.cxx` caches must be dependency-aware.** The Android workflow
  builds through Gradle's external native build, and `android/app/.cxx` can hold
  FetchContent checkouts under `_deps`. Do not cache `.cxx` under a Gradle-only
  key or a broad Gradle restore key: after a native dependency bump, CMake's
  `UPDATE_DISCONNECTED` path can see the stale local checkout and fail because
  the new git ref is not present. Keep the Gradle cache (`~/.gradle`) separate
  from the native CMake cache, key `.cxx` on the native dependency inputs
  (`CMakeLists.txt`, `tools/cmake/PulpAndroid.cmake`,
  `tools/cmake/PulpDependencies.cmake`, `tools/deps/manifest.json`, plus Android
  Gradle files), and do not give `.cxx` a restore key that ignores those inputs.
- **Pin the package list on every `android-actions/setup-android@v3` step.** Its
  default is `tools platform-tools`, but Google removed the legacy `tools`
  package from current repositories. An omitted `with.packages` therefore fails
  inside setup before repository code runs. Use `packages: platform-tools` and
  install the exact NDK, emulator, platform, and system image later with the
  workflow's explicit `sdkmanager` step.
- **`version-at-land.yml` + `version_at_land.py` are the single-writer,
  post-merge half of the version-bump intent-trailer model, and the workflow
  runs LIVE (`--push`).** They exist to kill the version-bump merge treadmill
  (PRs editing `CMakeLists` VERSION / `plugin.json` / `marketplace.json`
  re-conflict every time main advances, and N parallel PRs endlessly re-bump the
  same shared counter). A PR declares `Version-Bump: <surface>=<level>` (or the
  level is inferred from its paths / conventional-commit subject) and touches NO
  version files; this bot assigns the exact number AFTER merge from main's
  current version — so no two PRs ever contend for the same number.
  - **Landing route — `--route {direct,pr}`, selected by the `PULP_BUMP_ROUTE`
    repo variable (unset ⇒ `direct`).**
    - `direct` (default, live today): `apply_and_push` pushes the
      `chore: bump versions` commit straight to `main` with `--ff-only`. This is
      what publishes releases now. It is INCOMPATIBLE with a "Require merge
      queue" branch rule (the rule blocks all direct pushes to main — that
      incompatibility caused the 2026-07-20 release drought).
    - `pr` (dormant until flipped): `apply_via_pr` opens a `chore: bump versions`
      PR on the fixed `release/version-bump` branch and arms
      `gh pr merge --auto --merge`, so the bump lands THROUGH the merge queue.
      Requires the `RELEASE_BOT_TOKEN` PAT (a GITHUB_TOKEN-created PR does not
      trigger checks). When `PULP_BUMP_ROUTE=pr`, the workflow's `concurrency`
      group becomes a single constant so all drains SERIALIZE (the PR-route's
      shared-branch reclaim is only race-free without a competing drain). Plan +
      rollout + validation evidence: `planning/2026-07-20-merge-queue-reenable-plan.md`.
      This is the path back to the merge queue we moved to an org for.
    - One standing bump PR, updated in place: `release/version-bump` carries at
      most one open PR and it is never closed and recut. The bump is
      cumulative from the last marker, so a drain that finds the PR cut before
      the merge it is draining rebuilds the bump on current main and replaces
      the branch head with one `--force-with-lease` push, then edits the PR
      body (`pr-updated`). It leaves the head alone (`stale-wait`, exit 0 plus
      a `::notice::`) when the PR is in the merge queue, when its head already
      is the bump it would build (same files, content and sync trailers, so an
      approved head survives landings that need no version), or when the branch
      cannot be read. Updates are spaced by `PULP_BUMP_COALESCE_MINUTES`
      (`standing-held`, exit 0) unless a surface now needs a higher version
      than the head carries; the `*/15` drain acts on the window ending. The
      landing of a stale head re-runs the drain, which assesses every
      first-parent merge after the bump's cut point (the marker commit's
      parent) and skips only the bump's own merge. Starting after that merge
      instead silently drops every merge that landed while the bump PR was open.
      `PULP_BUMP_HEAL_STALE_PR=true` (`--heal-stale-pr`) repairs a DEAD standing
      PR in place (ejected from the merge queue, a required check failed, or a
      HOLD at its head) by replacing its head, which clears the verdict and
      reruns checks; it never closes or reopens the PR and obeys the window.
      Drafts and unreadable state fail closed (`stale-defer`, exit 1).
      `dequeued` and non-green `workflow_run` events on `release/version-bump`
      re-run the drain so a dead end is repaired when it dies, not on the next
      main push. When grepping run logs for waits, match `was cut BEFORE this
      merge`: the literal `stale-defer` also appears in a branch name in fetch
      output.
  - **A green `coalesced` drain is a deliberate hold, not a lost bump.** With
      no bump PR open, the drain holds a new one while other PRs wait in the
      merge queue and the last bump landed under `PULP_BUMP_COALESCE_MINUTES`
      (120) ago, so one bump PR covers many merges instead of each merge
      spending a queue validation on its own. This rule stops holding when the
      queue drains or the window ends (the `*/15` drain), but the PR opens only
      once release spacing also allows it, or on a `release_now: true`
      dispatch. The pending-intent grace (210 min) must stay above window +
      cadence + queue validation; raise both together. Do not name a test file's stem in
      a comment of a reachable script such as `version_at_land.py`: the
      changed-surface reachability scan treats the mention as a call and
      unmaps that test and everything it imports from its bounded family.
  - **A green `spaced` drain is a deliberate hold, not a lost bump.** The
      rule spaces every bump PR (an SDK bump's `vX.Y.Z` tag runs the Mac CLI
      builds), so with no bump PR open the drain holds a new one until
      `PULP_RELEASE_MIN_SPACING_MINUTES` (360) have passed since the last
      verified release-bot bump landed (signed by a key
      `release_bot_signing.json` pins), even on an empty merge queue. Only a
      `release_now: true` dispatch bypasses it (a due plugin patch waits too).
      A red `spacing-unverified` drain is the gate failing closed: the open-PR
      lookup failed or no verified bump landing was found. The liveness alarm
      reads the same spacing value and counts its grace from eligibility.
      Failed SDK releases with no retry due can shorten spacing to a one-hour
      floor. Evidence is read only before normal expiry; pending or unreadable
      evidence keeps normal spacing. The alarm uses the same deadline.
  - **A plugin-only patch intent is held, not lost.** With no bump PR open
      and only `plugin=patch` pending, the PR-route drain reports `held` and
      opens nothing. The intent rides the next bump another surface needs (or
      a higher plugin level). Otherwise `plugin_patch_drain_due` releases it
      on any event once the oldest held intent is 24 hours old or landed
      before the latest 06:00 UTC; an intent landing after that moment waits
      for the next one. `release_now` bypasses the hold, and an open bump PR
      is always driven. The pending-intent alarm allows a plugin-only patch
      24h + 210 min (1650 min), aged from the landed unit's time like the drain
      decision, on the PR route only (the alarm reads `PULP_BUMP_ROUTE`; the
      direct route never holds). Once any other intent lands, the plugin intent
      gets the normal 210 min counted from that landing, but never a later
      deadline than it already had. The hold needs a confirmed absence of a
      bump PR (a failed lookup does not hold), and a due release skips new-PR
      coalescing but not the release spacing.
  - **Intent is read `--no-merges`-scoped.** `version_at_land.intent_trailers`
    reads `Version-Bump:` trailers only from the range's NON-merge commits
    (`git_range_trailers(..., no_merges=True)`). A "Merge origin/main into
    <branch>" re-sync commit can carry a stale intent trailer that was never
    meant to declare this range's release; honoring it would silently escalate
    the version. A PR's real intent lives on its own commits (or the squash
    commit, single-parent), so this keeps every genuine declaration while
    dropping re-sync noise. Do NOT change `git_range_trailers`' default
    (merge-walking) — the bypass-trailer gates depend on it; use the opt-in
    `no_merges=` flag.
  - **The `--push` transaction is race-safe by construction:** it recomputes
    from a fresh `origin/main` each attempt, pushes with no `--force` (git's
    default non-fast-forward rejection IS the `--ff-only` guarantee), and on
    rejection re-syncs to the new tip — where the drain range now starts after
    the winner's `Version-Bump-Applied` marker and collapses to empty, so the
    loser no-ops instead of double-bumping. **This is why the older
    `intent-bump-on-merge.yml` was DELETED:** it did a bare
    `git push origin HEAD:main` with no `--ff-only` + retry, so a second merge
    during its ~30s window silently discarded the bump (a SILENT RELEASE LOSS).
    Never reintroduce a force/unguarded push on this path.
  - **Before the `--push` flip** (a separate, reviewed change — see
    `docs/guides/version-at-land-cutover.md`): verify the release bot can push a
    *commit* to protected `main` (it already pushes tags from
    `auto-release.yml`; a commit needs the bot on the branch-protection bypass
    list, and the bot commit must be SSH-signed via
    `configure_release_bot_ssh_signing.sh`), that the `Version-Bump:` trailer
    survives squash-merge into main's message, and that the one-time in-flight
    straggler rule (PRs already carrying `chore: bump versions` commits) is
    applied. The `chore: bump versions` commit the bot pushes triggers
    `auto-release.yml` exactly like a PR-side bump.
- **`test/CMakeLists.txt` is now an include hub, not a registration
  manifest.** Add new `add_test`, `add_executable`, and
  `pulp_add_test_suite` blocks to the matching `test/cmake/*_tests.cmake`
  manifest instead of rebuilding the old monolith. If no existing manifest
  owns the subsystem, create a focused new `test/cmake/<area>_tests.cmake`
  file and include it from `test/CMakeLists.txt` in dependency order. Focused
  owner hubs may include smaller manifests for their own subsystem, but do not
  hide sibling manifests inside an unrelated owner just to keep the top-level
  file short. Keep the top-level `hotspot_size_guard.json` ceiling at the exact
  tiny hub LOC; raising it for ordinary test additions is a regression. Before
  burning a PR CI job on a manifest-only cleanup, run the local preflight:
  `python3 tools/scripts/docs_noise_lint.py --mode=report --base origin/main`,
  `python3 tools/scripts/hotspot_size_guard.py --base origin/main --config
  tools/scripts/hotspot_size_guard.json --mode=report
  --require-ceiling-reduction`, and a clean CMake configure/target-list compare
  against `origin/main`.
- **Source hotspots (e.g. `core/view/src/design_cpp_codegen.cpp`) are frozen
  too — bump the ceiling for a *coherent* feature, split when it's accretion.**
  `hotspot_size_guard.json` also freezes large source files. When a single,
  cohesive feature legitimately grows one (e.g. teaching the C++ codegen to emit
  `faithful_svg` as a `DesignFrameView`), raise that file's `max_loc` in the same
  PR — splitting a tightly-coupled emitter mid-feature would hurt readability
  more than the extra LOC. Reserve the split for genuine grab-bag growth.
  When a PR shrinks a tracked hotspot, lower that file's `max_loc` in
  `hotspot_size_guard.json` to the new exact LOC in the same PR; the
  `--require-ceiling-reduction` gate compares the merge-base blob against `HEAD`
  for branch-touched tracked hotspots, so leaving headroom after a shrink fails
  the pre-push/CI guard.
  For CLI helper extractions, use `wc -l` on the remaining source file to
  determine the new ceiling.
  When two branches shrink the same file, the ceilings conflict in the merge:
  count the merged file again, neither branch's number is right.
  **Exception — a hotspot already ABOVE its ceiling.** `check_hotspots` only
  fails the PR that itself grew a file, so `main` can drift past a `max_loc`
  while every individual PR stays net-neutral (e.g. `window_host_mac.mm` at 2780
  LOC against a 2770 ceiling). Shrinking such a file cannot lower the ceiling —
  setting `max_loc` to the new LOC would *raise* it — so the guard does not ask
  for a reduction there, and prints `still at/over ceiling; no reduction to
  make`. The ratchet is demanded only when the shrink lands strictly under the
  existing ceiling. If you see the guard demand a `max_loc` larger than the one
  in the config, that is the bug this rule fixed, not a config you should edit.
  Editing `hotspot_size_guard.json` itself trips the `ci` skill-sync gate; the
  ceiling bump is normally part of a non-`ci` feature PR, so either fold this
  note's rationale into that PR or skip the `ci` gate with a
  `Skill-Update: skip skill=ci reason="ceiling bump only"` trailer on the **tip**
  commit (note: a later `chore: bump versions` commit from `shipyard pr` displaces
  the tip, so updating this SKILL is the more robust path).
- **`CLAUDE.md` is a tracked hotspot, and it is the one nobody expects.** Every
  other entry is source; this one is prose an agent edits casually. It is
  always-resident context, so a line added there is re-read by every session on
  every turn, and the file already sits far past the client's context budget —
  which is why the ceiling exists. Adding prose to it now fails the required
  `Enforce version & skill sync` check with `grows a frozen hotspot <n> -> <m>`.
  That is the gate working: either make the edit net-neutral by removing as much
  as you add, or declare the growth with a
  `Hotspot-Grow: CLAUDE.md reason="..."` trailer on any commit in the range. The
  skills table and the tools digest inside it are GENERATED blocks — regenerate
  them with their `--write` commands rather than hand-editing, or the next
  `--check` reverts your edit anyway. Note the consequence: **adding a skill or a
  registered tool grows the generated block by a row**, so that change needs the
  `Hotspot-Grow: CLAUDE.md` trailer too. That is the intended price — a new row
  is read by every session forever — not a gate misfiring.

- **Inspector hotspots are frozen too.** `hotspot_size_guard.json` watches newly
  added `inspect/**` files and freezes the current inspector overlay, window,
  domain handler, and tweak-store hotspots. When an inspector extraction shrinks
  a tracked file, lower its `max_loc` to the exact new line count in the same
  change. When a new overlay companion file triggers the large-file warning,
  split it before it becomes another hotspot.
- **Modulation toolkit tests have explicit owners.** The contract, sources,
  tools, events, and voice/composition suites are separate frozen hotspots in
  `hotspot_size_guard.json`. Put new coverage in the matching owner and extract
  another behavioral domain before growing one past its recorded ceiling.
- **Reskinnability ratchet (`token-coverage-ratchet` ctest).** Driven by
  `tools/scripts/token_coverage_check.py`: fails if a `core/view/src` paint file
  gains a NEW colour literal that is not a `resolve_color(...)` fallback. Mark a
  deliberate material-effect literal `// token-lint:allow`; after intentionally
  lowering a file's count, re-freeze with `--update-baseline`.
- **Graph vocabulary in the terminology lint.** `processing_model_terms_lint.py`
  also flags "edge tap" / "SignalGraph tap" (the API says edge probe), "graph
  bus port" (graph points are ports; a bus is a plugin channel group), a
  sidechain described as a plain audio port, and "zero-delay feedback edge".
  Add a rule only if the tree already satisfies it, with selftest cases.
- **SignalGraph single-backend governance (`single_backend_guard.py` +
  `processing_model_terms_lint.py`).** Whole-tree structural guards (not
  diff-scoped) that keep the DSP runtime convergence from regrowing a second
  surface: exactly one type (`GraphRuntimeExecutor`) may define
  `process_routed` / `process_parallel`; `pulp create` offers no graph-plugin
  authoring scaffold; the public generated-DSP ABI entry symbols stay the
  sanctioned pair (`pulp_native_core_entry_v1`, `pulp_node_v1_entry`); and the
  differential parity test stays registered as a built target. They run in
  `gates.sh`, the pre-push hook, and the `Versioning & Skill-Sync` workflow
  (hard-fail). To sanction a genuinely-new routing engine, authoring template,
  or generated-DSP ABI, widen the allowlist in `single_backend_guard.py` in the
  same PR — that diff is the architecture-review record. Both guards carry a
  `--selftest` run in the workflow's fixture-test step. Hardening notes (from the
  series adversarial review): a non-sanctioned `Rival::process_routed` is flagged
  even when defined *inside* `graph_runtime_executor.{hpp,cpp}` (no TU-filename
  escape), and the parity-registration check requires the test source to appear on
  a real `SOURCES`/`add_executable`/`target_sources`/`pulp_add_test_suite` line —
  a bare mention in a dead variable no longer counts.
- **Skill-path-map lint (`skill_path_map_lint.py`).** Checks the map that
  skill-sync reads. A pattern in `skill_path_map.json` that matches nothing does
  not report a problem — it reports nothing, which reads exactly like a clean
  run, so three dead patterns sat on main unnoticed while the file's own contract
  test (`test_skill_path_map.py`) was red *and imported by no CI entrypoint*.
  Four rules: `schema` (validates against `skill_path_map.schema.json`, which
  previously did not exist despite the map's `"$schema"` pointer — a bare-array
  entry, unknown key, or malformed pattern is now rejected); `submodule` (a
  pattern rooted in a git submodule can never fire, because the superproject's
  diff carries the `planning` gitlink and never a path beneath it — no
  annotation unlocks this); `empty` (a pattern matching no tracked file, unless
  the entry carries `_doc.empty-ok`, which is restricted to `external/` SDK paths
  and to entries claiming no paths at all); and `co-claim` (diff-scoped —
  *newly* claiming a whole `<root>/<sub>/**` subsystem another skill already
  claims needs `_doc.scope`, because otherwise every edit under it demands
  several SKILL.md updates, which trains reflexive `Skill-Update: skip`
  trailers). A `file.md#anchor` pattern claims one section of a shared page
  (`docs/reference/cli.md#kit`): skill-sync then reads which sections the diff
  changed, and `empty` rejects an anchor the page does not have, so renaming a
  mapped heading fails the lint until the map follows. A section or page that
  cannot be read counts as changed whole. Each new section pattern asks for less
  than the page did, so it needs its own review. The first three are whole-tree, since the usual cause is the tree
  moving out from under a pattern nobody edited. Runs in `gates.sh`, the pre-push
  hook, and the `Versioning & Skill-Sync` workflow. Its schema is enforced by
  `json_schema_lite.py`, a stdlib validator whose defining property is that an
  unimplemented keyword *raises* rather than being skipped — so no schema
  constraint can be silently unchecked. **Adding a gate-script test file is not
  enough: `test_gates.py` must import its `TestCase`, or it runs nowhere.**
- **Yoga oracle/pin lockstep (`check_yoga_oracle_pin.py`).** Whole-tree
  invariant (not diff-scoped). The web-compat harness decides scope by looking a
  CSS property up **by name** in `tools/harness/oracles/yoga/yoga-supported.json`
  — a table hand-transcribed from one Yoga release — and
  `tools/harness/adapters/yoga.py` reports anything absent from it as
  `Status.OOS`, "out-of-scope", not as an uncovered gap. Yoga itself is pinned
  independently in `tools/cmake/PulpDependencies.cmake`. Bumping the pin without
  re-transcribing the table therefore reclassifies every property and enum value
  the new Yoga gained as out of scope, and compat coverage *improves* because the
  measurement went blind — the worst gate failure shape there is. The check reads
  both ends and fails when they disagree. It also rejects the two cmake pin sites
  (`pulp_register_fetchcontent_source ... REF` and the `FetchContent_Declare`
  `GIT_TAG`) disagreeing with each other, and a missing or uncited version stamp,
  so it cannot pass vacuously: exit `1` is drift, exit `2` is an unparseable or
  absent stamp. Runs in `gates.sh`, in the pre-push hook, and as the
  `yoga-oracle-pin-lockstep` ctest (with `yoga-oracle-pin-lockstep-selftest`
  covering the checker itself). The ctest is the authoritative lane: the
  pre-push hook shares `run_gate_captured`'s exit `2` with its own
  capture-directory error, so — like every other gate there — it treats `2` as
  an advisory internal error rather than a hard fail. Fixing it means restamping the oracle's `version`
  and its `source` citation against the new `facebook/yoga@<ref>` YGEnums.h
  *and* re-reading the property table — restamping alone re-hides the gap.
- **Conflict-marker guard (`conflict_marker_check.py`).** Whole-tree guard (not
  diff-scoped): no tracked file may carry a git conflict marker. Born from the
  incident where a squash-merge's stale side collided with an already-advanced
  `project() VERSION` line and wrote `<<<<<<< / ======= / >>>>>>>` straight into
  `CMakeLists.txt` (fixed in #5477), breaking every build until a human noticed.
  Keyed on the start/base/end markers (`<<<<<<<` / `|||||||` / `>>>>>>>` at
  column 0, followed by whitespace/EOL) — verified zero-false-positive across the
  whole tracked tree, `external/` included; the `=======` separator is reported
  only inside a real conflict block, so Markdown headings and ASCII banners stay
  clean. Runs in three layers: `gates.sh` + the pre-push hook (local), the
  `Versioning & Skill-Sync` workflow's **Conflict-marker guard** step (which scans
  the pull_request MERGE ref, so a marker born from the merge itself is caught,
  not only one on the PR head), and `conflict-marker-guard.yml` — a `push:main`
  backstop that reddens the branch and opens a tracking issue if a marker reaches
  main by any path (the squash case, where GitHub had no clean mergeable ref for
  the PR job to inspect). Carries a `--selftest` in the fixture-test step. A
  vendored fixture that legitimately ships markers is a reviewable `ALLOWLIST`
  edit in the script. If the `push:main` guard reddens main, run
  `python3 tools/scripts/conflict_marker_check.py` for the file:line list, resolve,
  and push — the tracker auto-closes on the next clean push. Exit codes are
  meaningful: `0` clean, `1` markers found (the backstop opens the tracker), `2+`
  internal error (the backstop fails the run *without* opening a wrong "markers
  committed" issue) — the selftest locks this contract. Documented scope
  limitations (deliberate, to keep zero false positives): only default
  seven-char markers (a non-default `.gitattributes` `conflict-marker-size` is
  missed), submodule *contents* are out of scope (the superproject sees a
  gitlink), and NUL-bearing/UTF-16 text is skipped as binary. The upstream fix
  for the whole class — the merge tool refusing to commit a conflicted result —
  is tracked in Shipyard #372; this guard is the consumer-side backstop.
- **Thread-safe-assertions guard (`thread_assert_check.py`).** Catch2's
  assertion macros are NOT thread-safe in Pulp's build (thread-safe assertions
  need the build-time opt-in `CATCH_CONFIG_THREAD_SAFE_ASSERTIONS`, which Pulp
  leaves off), so a `REQUIRE`/`CHECK`/`FAIL`/`SUCCEED` inside a
  `std::thread` / `std::jthread` / `std::async` lambda in `test/` is undefined
  behavior: it corrupts Catch's per-run assertion counters + section state. Bare
  metal tolerated it, but the move of the required macOS gate onto Tart VMs made
  the different scheduler timing trip it — a HotSwapSlot hammer test "failed" in
  0.00s though the code under test was race-free by design. The correct pattern:
  record the violation into an `atomic`/guarded value in the worker, `join()`,
  then assert on the test thread (`REQUIRE_FALSE(bad.load())`). The lint is a
  lexical scan (best-effort: it does not follow calls into named functions) with
  a same-length string/comment-blanking pass that also skips C++ digit
  separators (`10'000`); suppress a verified-safe line with a trailing
  `// thread-assert:allow`. Runs as the `thread-safe-assertions` ctest case and
  in `gates.sh`. When graduating any required lane to VMs, expect this class of
  latent UB to surface — fix at the source, don't suppress.
  **The spawn token is not always on the line that installs the body**, and
  keying on it alone is why this guard once returned a clean exit on its own
  subject: a `std::vector<std::thread>` populated by `emplace_back(lambda)`
  carries `std::thread` only in the DECLARATION, so a hammer test with eight
  workers each running `REQUIRE` 2000 times scanned clean while the direct
  `std::thread t([]{ REQUIRE })` form flagged correctly — the instrument ran,
  its positive control worked, and the output was indistinguishable from a
  checked file. It now also resolves containers of threads/futures, lambdas
  bound to a name and spawned later (`auto body = [...]; std::thread t(body)`),
  and one bound lambda naming another. It still cannot follow an assertion into
  a named function, a `std::function` held in a field or map, or a thread a
  helper spawns; `thread_assert_check.py`'s docstring is the authoritative
  caught/not-caught list, and a clean run means "none of those shapes",
  never "no thread-unsafe assertion". `--wide` is a diagnostic pass that
  reports every assertion in any lambda in a thread-spawning TU and always
  exits 0; on 2026-09-20 it returned 266 hits over 29 files against the gate's
  1, which is why it is a review aid and not the gate. The paired
  unsafe/safe-twin fixtures live in `test_thread_assert_check.py`
  (`thread-safe-assertions-selftest` ctest) so the guard is proven to
  distinguish the shapes rather than proven to be quiet.
- **ctest label-exclusion guard (`ctest_label_exclusion_guard.py`).** A Catch2
  suite whose *every* ctest registration carries a label in
  `PULP_COVERAGE_CTEST_LABEL_EXCLUDE` (`validation|slow|performance|bench|quality-lab`,
  defined in `scripts/coverage_ctest_policy.sh`) is enforced by nothing: the
  required `macos` gate drops those labels with `ctest -LE "$label_exclude"`
  (`build.yml`), and the diff-coverage lane drops the same list with
  `--label-exclude` (`tools/scripts/local_diff_cover.sh`). Both lanes are
  individually correct and together they read as a *missing test* rather than a
  missing lane — the suite never runs on the merge-blocking gate, and its lines
  report 0% covered, so the obvious next move is to write a test that already
  exists. Nothing else detects it, because the gate that would complain is the
  gate the label removed. The fix is the TEST_SPEC split already used by
  `test/cmake/character_delay_tests.cmake`: register the executable once with
  `TEST_SPEC "~[slow]"` and **no** label (reaches the gate and coverage), and
  again with `TEST_SPEC "[slow]" TEST_PREFIX "slow::" LABELS slow`. Tag the slow
  cases, not the fast ones, so a future case defaults to the enforced lane. The
  guard reads the excluded-label list out of the policy script rather than
  copying it, so it cannot drift from what the lanes apply. Known blind targets
  are frozen in `tools/scripts/ctest_label_exclusion_guard.json` with a per-entry
  reason; the guard fails on a *stale* entry too, so the ledger cannot rot.
  Runs as the `ctest-label-exclusion-guard` ctest (plus
  `ctest-label-exclusion-guard-selftest`) and in `gates.sh` — whole-tree there,
  not diff-scoped, because the condition is a property of a target's entire
  registration set and the rescuing sibling can live in a manifest the push never
  touched.
  The same script also enforces the long-timeout rule: a registration that raises
  `TIMEOUT` above the gate's `--timeout 120` default must carry `slow` (or another
  gate-excluded label) or sit in `timeout_allow` in the same json with a reason;
  `--runtime-base REF` adds a measured-runtime check (over 30 s) of newly added
  tests from local `LastTest.log` data and, when none exists, exits 3, which
  gates.sh lists as NOT CHECKED rather than a pass. An unresolvable `TIMEOUT` or
  `LABELS` variable fails closed.
- **Clock-in-tests lint and timezone matrix.** A Python test that reads the real
  clock beside a pinned date fails every run once the calendar crosses a window it
  assumed (the 2026-11-19 00:00 UTC outage of the required versioning check).
  `clock_in_tests_lint.py` (in `gates.sh` and pre-push, diff-scoped) rejects a
  newly added or edited `datetime.now`, `date.today`, `time.time` and similar
  line in `tools/**/test_*.py` unless it carries `# clock-ok: <reason>`. The
  baseline file is used only by `--all`; diff scans require the marker even for
  lines listed in that baseline.
- **Release builds must pass `-DPULP_BUILD_EXAMPLES=OFF`.** The
  `pulp-design-tool` example hard-fails CMake configure when `PULP_HAS_SKIA`
  is FALSE (belt-and-suspenders, code 78). `sign-and-release.yml` builds on a
  GitHub-hosted macOS runner with no Skia, so configuring the full tree
  (examples included) aborts the entire run → **no GitHub Release publishes**
  even when `release-cli.yml` (the CLI build) is green. This silently broke
  Release publication (the release watchdog flagged the missing Releases). The
  release ships the CLI + plugins
  (`build/VST3`,`/CLAP`,`/AU`), never the example apps, so the release legs
  get examples OFF from `-DPULP_PROFILE=release` (matching `build.yml`'s
  Windows release gate). If you add a new release/packaging workflow,
  configure through the profile (or with a populated `SKIA_DIR`), or the
  design-tool Skia gate will block it.
- **One packaging step, three callers.** `release-cli.yml` (Package CLI
  (Unix)), `release-dry-run.yml` and `release-path-pr-gate.yml` all run
  `tools/ci/release_package_cli.sh`, and all three isolate dependencies with
  the same "Isolate the build from shared caches" body.
  `tools/scripts/test_release_package_step.py` fails if any caller keeps a
  private `package_cli.py` invocation or a drifted isolation body. Change how a
  release packages in the script, never in one workflow. Before this, the PR
  gate never packaged, so #10220's FetchContent move passed it and stalled
  four releases, and the dry-run's copy drifted and went red unnoticed. The PR
  gate also runs in `merge_group` when the batch touches its `paths:` list,
  read by `tools/ci/release_path_changed.py` from the workflow itself.
- **A release job's dependencies live in its isolated root, not the home
  cache.** `release-cli.yml` sets `PULP_SHARED_FETCHCONTENT_SOURCE_DIR` /
  `PULP_FETCHCONTENT_BASE_DIR` to a fresh `$RUNNER_TEMP/pulp-isolated-*` root.
  Any script that later goes looking for a fetched artifact must read those
  variables. When they are set, it must also refuse to fall back to
  `~/Library/Caches/Pulp` or `~/.cache/pulp`, which an earlier, possibly PR,
  job wrote. `package_cli.py`'s wgpu lookup missed this. Linux failed to
  package at all, because the runtime is not copied into the build dir there.
  darwin-arm64 went green while bundling the shared-cache dylib. A green leg
  is not proof that the isolated copy shipped: read the `bundled:` line.
- **Release/SDK builds get `PULP_ENABLE_AUDIO_PROBES=OFF` from the profile.**
  The standalone audio probe is a dev/example inspection surface and defaults
  ON for local development, but shipped CLI, standalone, and SDK artifacts
  must not export it. `-DPULP_PROFILE=release` turns it off at
  `release-cli.yml`, `release-path-pr-gate.yml`, `release-dry-run.yml`,
  `sign-and-release.yml`, `install-consumer-smoke.yml`,
  `control-shipping-native.yml`, `release-cli-local.sh` and
  `intel-vm-cross-build.sh`; the dev-profile checkout SDK passes it OFF
  explicitly. `test_release_workflow_test_step.py` fails any of those sites
  that spells an enforced option by hand instead of passing the profile.
- **Official release SDKs carry positive provenance.** Starting at the
  `sdk_provenance_floor` in `tools/scripts/release_product_matrix.json`,
  `release-cli.yml` stamps `sdk-provenance.json` only after proving the clean
  source checkout, exact `v<version>` tag commit, Release build, platform, and
  disabled audio-probe/inspector features. The downloaded-asset finalizer binds
  every marker back to that exact tag SHA and archive platform before publish,
  and parses the installed `include/pulp/runtime/build_info.hpp` to reject dirty
  or non-Release metadata and a version/short-SHA inconsistent with the marker.
  Build-info dirt means tracked source changes; untracked configure/build inputs
  do not change the identity of an otherwise clean release checkout.
  Manual-backfill compatibility helpers live under `RUNNER_TEMP`, outside the
  tagged checkout, because older tags' build-info probes include untracked files.
  The Linux dependency action is the exception because local actions must be
  checkout-relative; record only files materialized for an old tag and remove
  those exact files immediately after the action runs, before CMake configures.
  Keep the marker stamp, `PulpSdkProvenance.cmake` fail-closed consumer cache,
  archive verifier, and Forge preflight in lockstep. A manual marker-era
  `source_ref` substitution is forbidden; evaluate its floor from the trusted
  default-branch matrix before checking out the operator-selected ref.
- **The install-consumer smoke must compile against the installed prefix, not
  the source tree.** When an exported SDK target gains or exposes public
  headers, add representative `include/pulp/...` existence checks and include
  those headers from the generated consumer probe. Link the exported targets
  that own the APIs as well. This catches a target such as `Pulp::host` being
  exported with a library while its public headers are accidentally omitted
  from the install manifest. Keep `tools/validation/sdk-smoke` in sync so the
  same proof is runnable locally without GitHub Actions.
- **The release archive matrix must match every archive-bearing SDK target.**
  `test_release_artifact_contents.py` derives the installed target set from
  `tools/cmake/PulpInstallRules.cmake`, removes interface-only libraries, and
  requires exact equality with `release_product_matrix.json`. The
  `workflow-lint.yml` scope list (`tools/ci/workflow_lint_paths.txt`) deliberately covers every `CMakeLists.txt`
  plus `tools/cmake/**`, because target definitions also live in the repo root,
  `inspect/`, and CMake helpers—not only under `core/`. When adding an installed
  library, update the matrix in the same PR; when changing how
  `PULP_SDK_TARGETS` is assembled or consumed, keep the canonical literal
  `set` / `list(APPEND)` / `install(TARGETS ...)` forms or extend the
  fail-closed parser and its negative controls together.
- **The release archive matrix must match every packaged CLI product.**
  `cli_binary_stems` lists the shipped executables and `common_cli_members`
  lists non-executable resources such as the import-design browser-capture
  runtime. Keep those fields aligned with `package_cli.py` and
  `tools/import-design/browser_capture/runtime_manifest.txt`; the verifier
  rejects both missing and unexpected archive members.
- **`sign-and-release.yml` does NOT wait on the release any more — do not add the
  poll back.** It used to poll `gh release view "$TAG"` until release-cli created
  the release, so it could attach `appcast.xml`. That poll ran on the macOS
  notarize job, which holds the single release VM — the same VM release-cli's
  `darwin-arm64` leg needs to *produce* the release being waited for. It was a
  circular wait, and every tag where signing won the race deadlocked until the
  poll timed out.

  `release-cli.yml` now writes `appcast.xml` itself (the Sparkle feed is a pure
  function of the tag name, so nothing about it needed macOS signing) and is the
  sole owner of publication end to end. `sign-and-release.yml` holds
  `contents: read` and cannot write a release at all: it may fail, hang, or be
  cancelled without affecting whether the SDK ships.

  Widening a poll timeout was the old mitigation and it is exactly backwards — a
  longer wait squats the scarce VM for longer. If you find yourself raising a
  timeout on the release VM, stop: move the wait off the VM instead.
- **Release smoke legs run on GitHub-hosted macOS, not the gate pool.**
  `resolve_release_runners.py` emits a separate `smoke_map`; its darwin rows
  default to `macos-15` whatever the build legs use
  (`PULP_RELEASE_SMOKE_DARWIN_RUNS_ON_JSON` overrides both). The smoke only
  needs a machine other than the builder; on the gate VMs it waited 16 / 29 min
  p50 (max 115) for 0.4-1.5 min of work. Do not index `smoke-cli`'s `runs-on`
  back into `map`.
- **A signed or published build reads no shared cache.** The self-hosted VMs
  mount the host ccache and configure-check cache writable (tartci
  `runner.sh`, `ccache:` and `configure-checks:`), and PR gate VMs run PR code
  with the same mounts. The FetchContent seed is mounted read-only, but host
  jobs write it. A release that read any of these could link an object or
  source a PR planted. The configure-check cache matters too:
  `PulpConfigureCheckCache.cmake` replays its files (SDL3 always calls it on
  Apple). It parses them strictly and ignores, with a STATUS line, any file
  holding a line its writer would not emit, so a planted file cannot run
  CMake, but a well-formed one still feeds check answers into the configure. Every
  job that signs, notarizes, attests or deploys and also compiles sets
  job-level `CCACHE_DISABLE: "1"` and runs "Isolate the build from shared
  caches" before its first build step. That step uses a fresh `RUNNER_TEMP`
  root for `PULP_SHARED_FETCHCONTENT_SOURCE_DIR` / `PULP_FETCHCONTENT_BASE_DIR`
  / `PULP_CONFIGURE_CHECK_CACHE_DIR`, and no other step may re-point the last.
  These jobs also restore no `actions/cache`, no Namespace cache action or
  volume, and no setup-action cache (`with: cache:`, setup-emsdk
  `actions-cache-folder`, setup-go without `cache: false`).
  Do not "speed up" a release by re-adding ccache; the cold compile is the
  accepted price. `test_release_cache_isolation.py` detects such jobs by their
  signing/deploy capability, so a new release job is held to it too. Third-party
  clones in these lanes name a commit or release tag, never a branch, and land
  in `RUNNER_TEMP`, never `$HOME`. Never `ccache -z` on a shared host cache: it
  resets the counters of every concurrent gate job.
- **CHANGELOG.md rides the version-bump commit, one release behind.**
  `version_at_land.py` runs `shipyard changelog regenerate` as a derived
  regenerator, so there is no post-tag workflow. Do not run
  `shipyard release-bot hook install`: it recreates `post-tag-sync.yml`, whose
  per-tag changelog PR pays the required gate again for one docs file. The
  bump fast path (`generated_version_bump_check.py`) cannot run Shipyard, so it
  adopts the candidate's `CHANGELOG.md` bytes (`UNREPRODUCED_DERIVED`) and still
  reproduces every other byte; add a file there only if the build never reads it.
- **Hooks inherit `GIT_DIR` — tests that shell out to git can corrupt the live
  worktree.** Git exports `GIT_DIR`/`GIT_WORK_TREE` into hook environments, and
  a set `GIT_DIR` *overrides* `git -C <dir>` discovery. So when the pre-push
  hook (or `shipyard`) runs the full `ctest` and a test does
  `git -C <tempdir> init/commit/checkout`, those commands silently hit THIS
  worktree's repo instead — stray `initial` commits, throwaway branches, and a
  `core.bare=true` flip in the shared config (which makes the main checkout
  look "not a work tree"). `.githooks/pre-push` and
  `tools/scripts/local_diff_cover.sh` now `unset GIT_DIR GIT_WORK_TREE …`
  before running gates/ctest, and the git-shelling tests scrub the same vars
  in-process (see the regression test in `test_mcp_server.cpp`). If you add a
  test that shells out to git on a temp repo, clear the inherited git env first
  (or run from a context with no `GIT_DIR`), and never assume `-C` alone
  isolates it. Recovery if a worktree was hit: `git config core.bare false`,
  reset the branch off the stray `initial` commit, delete the throwaway branch.
- The required `macos` context in `.github/workflows/build.yml` is published
  directly by the native macOS matrix child for pull requests, Shipyard manual
  dispatches, and merge groups. It must not depend on the combined build matrix
  or a jobs-API reporter: advisory Linux and Windows work may continue without
  delaying queue admission. Event-specific bootstrap jobs own `macos` only for
  an intentional native skip or a fail-closed provider/classifier failure;
  inactive bootstraps use an `-unused` name so they cannot collide with or
  satisfy branch protection.
- **Inline Python in preamble jobs must start from system `/tmp`.** The
  `PULP_PREAMBLE_RUNS_ON_JSON` lane can execute below `/Volumes/Workshop`.
  `python3 -` resolves cwd while computing `sys.path[0]`, before it executes
  the supplied script; a wedged volume therefore freezes an otherwise healthy
  routing or aggregate poll. `RUNNER_TEMP` may live on that same work volume,
  so wrap each inline invocation with `cd /tmp` first (`/private/tmp` on
  macOS), and use `GITHUB_WORKSPACE` only as an absolute repo-path argument
  afterward. `test_preamble_python_stable_cwd.py` enumerates both
  `PULP_PREAMBLE_RUNS_ON_JSON` jobs and long-lived polling aliases routed by
  `PULP_ALIAS_RUNS_ON_JSON`; moving a job between those pools must preserve
  its stable-cwd classification.
- `.github/workflows/release-dry-run.yml` (P9-2, #2576) exercises the release
  build → `package_cli.py` → `pulp ship appcast` chain on a synthetic version
  (`0.0.0-dryrun`) WITHOUT publishing — no GitHub release, no signing/notarize,
  no appcast upload; artifacts are throwaway. It's additive (does not touch
  `release-cli.yml` / `sign-and-release.yml`) and runs weekly + on demand, so a
  build/packaging/appcast-generation regression surfaces BEFORE a real tag.
  Keep it credential-free (notarize/sign stay in the real path) so it can run
  on a schedule without secrets.
- **Release-bot source refs must be SSH-signed.** `auto-release.yml` creates
  signed annotated `v*` tags with `git tag -s`, and the bot commit workflow
  (`version-at-land.yml`) configures the same SSH
  signing helper before committing. The required Actions secret is
  `RELEASE_BOT_SSH_SIGNING_KEY`; it is a file-backed OpenSSH private key backed
  up outside the repo. The workflow uses `25807+danielraffel@users.noreply.github.com`
  because GitHub verifies SSH signatures against the account that owns the
  uploaded signing key. If this secret is absent, the signing setup must fail
  closed rather than create unsigned release tags or bot commits. The helper
  writes repository-local Git config only; global signing config can outlive
  the temporary key and poison unrelated jobs on a shared runner.
- **Release-runner Xcode must be pinned (C++20 parity).** `sign-and-release.yml`
  runs on GitHub-hosted `macos-14`, whose DEFAULT Xcode is 15.4 — its Apple clang
  lacks C++20 **P0960** (parenthesized aggregate init, `Type p(arg)` for a
  ctor-less aggregate). The self-hosted PR `macos` lane uses a much newer clang
  that accepts it, so a CLI/import TU compiled on every PR but FAILED only in the
  release build — silently breaking GitHub Releases v0.372–v0.391 (tags kept
  being cut; only the release-cadence watchdog noticed). The job now selects the
  newest installed Xcode 16.x via `xcode-select` (shell, no third-party action so
  an actions-allowlist can't hold the release hostage), restoring C++20 parity
  with the PR lane. **When a release/packaging workflow builds C++ on a GitHub-
  hosted macOS runner, pin a modern Xcode** — the default lags and silently
  diverges from the PR toolchain. (Code-side defense: always brace aggregate init
  `Type p{arg}` in CLI/import code — see the import-design skill.)
- **The release build is NOT a test gate.** `sign-and-release.yml` no longer
  re-runs the unit suite (`ctest`). By the time a commit is tagged it has already
  passed the FULL suite on the PR/merge gate (self-hosted lane, real
  GPU/display/iOS-SDK). Re-running on the HEADLESS GitHub-hosted release runner is
  redundant and yields false failures from environment-only tests (Skia-raster
  screenshot → empty, cmake-require-gpu → timeout, cmake-ios-hostapp-links) that
  pass on real hardware — that blocked Releases AFTER the Xcode-pin let the build
  through. Principle: tests gate at PR on representative hardware; the release
  builds + signs + notarizes + packages the validated commit (the Build step is
  the release-config compile smoke; `validate.yml` gates format validators). The
  replacement gate is a built-ARTIFACT smoke (the "Smoke built plugins" step):
  it `nm`-reads each built `build/CLAP/*.clap` and FAILS only if a Mach-O was
  produced without its `clap_entry` C-ABI export (a real linkage regression),
  warning-and-passing when no artifact is found (a path/setup miss must never
  re-block the release). Static symbol read = NO execution, so it's headless-safe
  — never use dlopen+init (loads GPU/Skia libs the headless runner lacks) or
  re-run the hardware-dependent ctest suite.
- **Sandbox E2E macOS has a long cold C++ CLI build.**
  `.github/workflows/sandbox-e2e.yml` builds the `pulp-cli` target before
  running the Python sandbox harness. On GitHub-hosted `macos-latest`, a cold
  C++ CLI build can exceed 30 minutes and be reported as `cancelled` with
  `The operation was canceled` plus orphaned `clang` processes, before pytest
  starts. Treat that as a job timeout/build-cost issue, not a sandbox assertion
  failure. The workflow uses `timeout-minutes: 60` so the cold macOS build has
  room to finish while still bounding genuinely wedged runs.
- `.github/workflows/header-self-contained.yml` (pulp #2576) is a BLOCKING gate
  for the "compiles on Apple Clang, breaks on Linux" transitive-include class
  (e.g. `uint32_t` without `#include <cstdint>` — broke the v0.197.4 release).
  It compiles each PR-changed public header standalone with Linux Clang via
  `tools/scripts/check_headers_selfcontained.py`. Unlike the advisory IWYU gate
  it only fails on a header that genuinely won't compile alone (no "unused
  include" false positives), so it is safe to block on. Headers whose module
  isn't in the GPU-off compile DB are skipped, not failed.
- **Windows FetchContent subbuilds need a short base dir.** GitHub-hosted
  Windows runners can still route MSBuild metadata through the legacy
  260-character path limit. The wgpu prebuilt-populate subbuild has deeply
  nested stamp paths, so `build-windows/_deps/...` can exceed MAX_PATH during
  configure even before compilation. `build.yml` passes
  `-DFETCHCONTENT_BASE_DIR="$PWD/fc"` only on Windows to keep dependency
  subbuilds short while preserving the normal `build-windows` artifact/test
  directory.
- `.github/workflows/watchdog-reaper.yml` (pulp #2576) sweeps ALL open release
  watchdog trackers and closes any whose version is released or superseded
  — the existing watchdogs only auto-close inside a recent window, so historical
  per-version trackers orphaned (334 had accumulated). It only matches the exact
  auto-generated tracker titles and only closes objectively-resolved ones.
  SHA-keyed `release: stuck` trackers carry no version in their title; the
  reaper parses the body for the tip SHA + uncovered surfaces and closes once a
  later release tag for EVERY uncovered surface contains the stranded commit
  (`tools/scripts/reap_stranded_tracker.py`). It runs daily at 06:00 UTC AND
  immediately after every successful `Release CLI` run (via `workflow_run` —
  the publish uses `GITHUB_TOKEN`, whose events cannot trigger a `release:`
  workflow), because the resolving release otherwise lands just after the daily
  sweep and objectively-closed trackers sit open all day looking like live
  incidents. A pile of open `release: stuck` trackers therefore means the
  release pipeline is genuinely stuck NOW — check release-reconcile's single
  incident issue first, don't triage the trackers one by one.
- **The reconciler's incident names the failing leg** (`CLI windows-x64 › Build`)
  for every tag it lists, and it lists a tag on either of two grounds: retries
  are exhausted or cannot help, or the tag is still unpublished 2 h
  (`DROUGHT_HOURS`) after it was cut with a failed leg behind it. A compiler
  error in a leg's log (MSVC `error C2xxx`, Clang/GCC `file:line:col: error:`) is
  treated as tag-immutable: the circuit opens on the first failure and the tag
  is not re-dispatched, because the frozen sources fail identically every time.
  Fix it on main and let the next tag publish; re-dispatching that tag by hand
  only burns another release matrix.
- **The reconciler retries an unknown release failure once.** If the retry fails
  in the same job and step with the same first error line, the circuit opens. An
  error that no re-run of the tag can change belongs in
  `TAG_IMMUTABLE_FAILURE_SIGNATURES`, with a test that quotes the log, so it
  stops at the first failure.
- **Each incident entry carries a diagnosis: run, job › step, first error line,
  cause class, fix, verify** (`tools/scripts/release_failure_diagnosis.py`). For
  `ERROR: sha256 mismatch` it names the `tools/deps/manifest.json` line and both
  digests; check the upstream asset's live `digest` and (Windows) its
  `msvc-toolchain.json` before repinning. A mismatch the upstream asset confirms
  opens the circuit at once. Re-dispatch release-cli with `--ref <tag>`, never
  `--ref main`: the "Dispatch must run on the tag it publishes" step refuses a
  non-tag commit, and that guard failure once masked a real digest mismatch as
  the "failing leg" for five tags. Replay a past incident with
  `release_reconcile.py --tag vX.Y.Z` (dry run; prints the body). A tag joining
  the open incident posts a comment, since edits notify nobody.
- **NEVER delete a GitHub release or draft — deletion of a once-published
  release permanently burns its tag name.** GitHub reserves an immutable
  release's `tag_name` forever; every later publish attempt 422s with
  `tag_name was used by an immutable release`, and no re-dispatch can ever
  succeed (this burned v0.807.0 and v0.808.0). Deleting a draft destroys its
  attached assets, but the binaries survive as the building run's workflow
  artifacts (~90-day retention, `gh run download <run-id>`). Recovery from a
  failed publish is always a NEW patch tag, never a deletion.
  `release-deleted-tripwire.yml` files a tracking issue the minute any release
  is deleted, and release-cli's publish step names the burned-tag condition
  explicitly when it hits the 422.
- Keep watchdog/issue-maintenance workflows on REST `gh api` calls. Avoid
  `gh issue list` / `gh pr *` helpers in those paths because they can use the
  shared GraphQL quota; a watchdog must not fail while reporting that the
  watched workflow already recovered.
- Pulp's docs site is deployed by `.github/workflows/docs-deploy.yml`. If
  GitHub Pages is set to legacy `main`/`docs` builds, the generated Pages
  checkout tries to clone the private `planning` submodule with the default
  token and fails before docs deploys. Fix that at the Pages configuration
  layer (`build_type=workflow`), not by weakening normal submodule checkout.
- `.github/workflows/sanitizers.yml` runs broad ASan/UBSan matrices, but its
  exclude regex may carry narrow sanitizer-lane skips for non-memory-safety
  failures that remain covered by regular Build/Test. Keep those skips named
  exactly to the failing CTest cases and leave comments explaining the
  alternate coverage path; do not use sanitizer excludes to hide new targeted
  coverage tests.
- **Gate-inventory checks never run in a sanitizer lane.** `script-test-inputs-drift`
  and its siblings compare manifests generated from the gate configure against
  the configured build's inventory. A sanitizer configure registers a different
  set of tests (GPU off, other options), so there they report "stale entries"
  that are not drift. Seen on 2026-10-14: the GPU-gated `pulp.vellum-closure-*`
  tests read as stale under ASan and UBSan. They carry the `gate-inventory`
  label, which every broad sanitizer ctest run excludes.
  `sanitizer-gate-inventory-contract` fails if a new `--build-dir
  ${CMAKE_BINARY_DIR} --check` test lacks the label, or if a sanitizer run
  stops excluding it.
- **ASan, TSan, and UBSan use `PULP_SANITIZER=<kind>`; ASan's
  example-bundle build does too.** Do not replace the named options with raw
  `CMAKE_*_FLAGS`: the option owns the compiler/linker flags and explicitly
  marks compiler-injected sanitizer runtimes as test-only for
  bundle-relocatability validation. Installed-SDK consumer fixtures propagate
  the matching runtime requirement because instrumented static libraries retain
  those references. Ordinary release bundles do not set the option, so the
  shipping guard remains strict.
- **UBSan is pinned to `macos-26`, not `macos-15`.** Xcode 16.4's Apple
  Clang/libc++ combination reported invalid `std::__shared_weak_count` vptrs
  while destroying ordinary persistent timeline trees, even though the same
  exact tests passed under ASan and under current Apple Clang UBSan. A full
  `macos-26` control ran every timeline model, persistence, graph-binding, and
  example test without that signature. Keep the lane on the current hosted
  toolchain; do not suppress `vptr` or rewrite the shared ownership model to
  accommodate the stale runtime.
- **UBSan uses `RelWithDebInfo`, not Debug/O0.** Keep
  `-fsanitize=undefined -fno-sanitize-recover=all`, symbols, and the complete
  CTest matrix, but run production-scale DSP spectral and stability
  certifications with optimization. Debug/O0 can hit their hang guards without
  emitting a sanitizer diagnostic; do not respond by excluding those tests or
  increasing their already-generous timeouts.
- **Flaky-lane retry (de-flaking).** The ASan/UBSan/TSan lanes
  (`sanitizers.yml`) and the coverage lanes (`scripts/run_coverage.sh`) run
  ctest with `--repeat until-pass:2`. Timing-sensitive tests intermittently
  fail under sanitizer slowdown (a *different* test each run — RenderLoop
  coalescing, ImageView fill, etc.), and a single failure aborts ctest and
  cascades into the diff-coverage gate (partial profile → 0% on the diff),
  leaving every PR `UNSTABLE` even when the required gates pass. `until-pass:2`
  retries a failed test once so a flake passes on retry while a *genuine*
  failure still fails both attempts (no masking). This complements the per-lane
  `--exclude-regex` flake lists by catching not-yet-listed flakes generically —
  prefer it over growing the exclude list for transient timing flakes.
- **Coverage upload eligibility follows the report, not the test exit code.**
  `scripts/run_coverage.sh` and `run_python_coverage.py` finish report generation
  after test assertion failures. The workflow uploads those reports only after
  semantic verification (present, parseable, positive `lines-valid`); configure,
  build, timeout, and report-generation failures still produce no eligible
  upload. On hosted macOS, keep instrumented build parallelism at two workers
  while the shared script defaults CTest to eight independently; this applies to
  GitHub-hosted, local, and SSH coverage. Coupling both to `--jobs 2` made the
  nearly-20k-test suite hit its budget and silently drop every native upload.

### `web-plugins.yml` — pin the wasm toolchain, and fetch Skia from the manifest

The WAM / WebCLAP / browser-UI lane (`WAMv2 + WebCLAP (Linux, headless Chrome)`)
has two rules that exist because breaking them produces failures on PRs that
touched nothing:

- **emsdk is PINNED, never `latest`.** emsdk floats, and has already shipped
  breaking WebGPU API changes and a change to how `SINGLE_FILE` embeds the wasm.
  Each landed here as a mystery red X on an unrelated PR. The lane pins the
  version it is verified against (7.0.0 today); 4.0.10 is the floor for the
  emdawnwebgpu port, so a bump stays at or above it. Bump it deliberately, in
  its own PR, and update `determinism.web_toolchain` in `tools/deps/manifest.json`
  in the same change.
- **The Skia wasm slice is fetched from `tools/deps/manifest.json`, not a
  hardcoded URL.** The lane reads the URL + sha256 out of the manifest, so the CI
  lane and the dependency audit can never disagree about which binary is in use.
  The cache holds the release archive, named and keyed by that sha256. It is
  checked against the digest on every run, cache hit or not, and unpacks into
  `$RUNNER_TEMP` (`SKIA_WASM_ROOT`). Caching the unpacked tree skipped the digest
  check on every hit. A host that kept `$HOME` between jobs also reused an
  `~/skia-wasm` from an older pin. Only `wclap-cloudflare.yml` saves, on a push
  to main; `web-plugins.yml` restores. Do not paste a release URL into the
  workflow. The lane then runs `tools/scripts/verify_wasm_skia_slice.py`
  to assert the slice really is Ganesh/WebGL2 (no Dawn, no Graphite) — the
  invariant `FindSkia.cmake`'s Emscripten arm is built on. See the
  `skia-gpu-build` skill.

Path-filter hygiene: this workflow is `paths:`-filtered, so a new web-facing
directory (a demo, a `packages/pulp-web-player/**` change, a new `PulpWeb*.cmake`
module) is **not covered until you add its glob**. A web demo that silently stops
being built is the failure mode.

The filter lists `PulpWebUiVellum.cmake`, which builds the editor on a Vellum SDK
(`-DPULP_WEB_UI_FROM_VELLUM=ON`), but the two `web-plugins` jobs still build the
editor on Pulp's own views. A green run after a change to that file does not prove
it. Its configure is covered by the `pulp-web-ui-vellum` ctest, and a full build
needs a Vellum SDK with `web/view/` and Emscripten 7.0.0.


### Required checks read `MISSING`: the workflow never dispatched

A PR whose required checks read **`MISSING`** (not
pending, not failing — absent) is almost always a workflow that never dispatched.
Check the tip commit for `[skip ci]` first, then whether the PR was opened by an
App token — GitHub does not dispatch `pull_request` workflows for App-token
actions, and neither `workflow_dispatch` (its runs do not attach to the PR as
checks) nor close/reopen from an App token will fix that. A commit pushed from a
**user** identity does.

### Release platforms are a one-line knob: `active_platforms`

`release_product_matrix.json` carries two platform fields: `platforms` (the
full historical inventory — per-platform archive verification and
library-stem merging key off it for every era; do not shrink it) and
`active_platforms` (the subset a release currently SHIPS; absent = all).
Three consumers derive from `active_platforms`, which is the whole point —
they can never disagree:

1. `release-cli.yml`'s build/smoke `matrix.include` — expanded by
   `release_build_matrix.py` in the `resolve-macos-runner` job (leg configs —
   runner images, the darwin-x64 `macos-15-xcompile` sentinel, the linux-x64
   glibc container — live in that script, unit tested).
2. The publish-time `--all-platforms` content verification.
3. The finalizer's `--exact-required` asset list.

The publish step imports `active_platforms` from the DEFAULT branch's matrix
(like the policy floors), so a one-line edit on main governs every subsequent
run — tag pushes, re-dispatches, old-tag backfills. Flip back by deleting the
field, or re-add platforms piecemeal. Guardrails: the subset must be
non-empty, within the inventory, and contain a darwin platform (the appcast
needs a darwin min-OS floor); `release-platform-subset-check.yml` (daily)
opens a tracking issue once the subset is older than 7 days — a paused
platform's release leg does not compile, so regressions there land unnoticed
for exactly as long as the pause stands. Do NOT reintroduce a hardcoded
platform row in either matrix or a literal asset name in the finalizer;
`test_release_workflow_test_step.py::ActivePlatformsDeriveTheReleaseMatrix`
rejects both.

**Job-level `if:` cannot see the `matrix` context** — that is WHY the legs
are derived rather than gated: `if:
contains(..., matrix.platform)` on a matrix job evaluates with an empty
`matrix` and silently skips every leg. GitHub only exposes `github`, `needs`,
`vars`, and `inputs` to `jobs.<id>.if`.

### NEVER set `run-name:` on release-cli.yml (it stops all releases)

GitHub returns a workflow's `run-name` as **`workflow_run.name`** in the REST API —
it **REPLACES** the workflow name, it does not sit alongside it. The self-hosted
tartci supervisor that provisions release-cli's macOS VMs picks up its work with:

```
select(.name == "Release CLI")
```

So the moment a `run-name` is set, **every release run becomes invisible to the
supervisor**. Its log reads `queued=0 running_macos_vms=0/2` while release runs sit
with their required `darwin-arm64` leg queued forever. No macOS VM is booted, no
runner appears, and **no release can ever build** — silently, for every future tag.

This shipped once (a run-name was added so `release-reconcile.yml` could attribute
its repair runs, since a `workflow_dispatch` run's `head_branch` is the ref it was
dispatched FROM, not the tag it builds). The tag now travels in a **job name**
(`resolve-macos-runner`), which the API exposes as a separate field and the
supervisor does not key on. `tools/scripts/test_release_workflow_test_step.py`
asserts `run-name` never returns.

**The general rule:** a workflow's public identity (`name`, and therefore
`run-name`) is an **interface** that self-hosted infrastructure keys on. Renaming a
run is not cosmetic. Before changing it, grep the tartci supervisor config
(`TARTCI_RUNNER_WORKFLOW_NAME`) for anything matching on it.


### A bare `cmake --build` in a workflow is a SERIAL build, and no guard sees it

CI runners select no CMake generator, so `cmake --build` resolves to **Unix
Makefiles**, and with no `--parallel`/`-j` that runs `make` with **no job flag
at all — one translation unit at a time**. This is the *opposite* failure to
the one `build_parallelism_guard.py` polices (unbounded / whole-machine
counts), so the guard stays green while a lane quietly compiles ~1,700 TUs on
one core. release-cli.yml shipped exactly this for months: ~50 min of a ~55 min
release leg was a single-threaded compile (v0.806.1 logs), and nothing flagged
it.

How to tell from a log without guessing: Makefiles progress lines look like
`[ 37%] Building CXX object …` (Ninja's look like `[123/1700]`), and a **serial**
make emits those percentages strictly monotonically — a parallel make interleaves
them out of order. Counting out-of-order percentage lines is a two-minute
proof either way.

Release lanes (`release-cli.yml`, `release-dry-run.yml`) now derive an explicit
count (`--parallel "$jobs"` from the runner's visible cores — deliberate on
ephemeral single-tenant release runners/VMs, where admission control happens at
the VM level, not by throttling each build) and
`test_release_workflow_test_step.py::ReleaseBuildParallelismExplicit` fails any
`cmake --build` that re-loses its job count there. Other workflows are NOT
covered by that test — when adding a build step to any workflow, give it an
explicit count or route it through `tools/ci/governed-build.sh` (mandatory
anyway for legs that can resolve to the shared self-hosted Macs).

### A hosted macOS lane has ~39 GiB of disk, and ENOSPC arrives with no diagnostic

A GitHub-hosted `macos-15` runner presents a 320 GiB volume of which the image
already consumes ~262 GiB, leaving roughly **39 GiB free** — measured from
`example-validation`'s `df -h .`, which one full example build takes from 39 GiB
down to 23 GiB. That is the real budget for every hosted macOS lane, and it has
nothing to do with the 200+ GiB free on the self-hosted Studios.

Two things make this bite, and neither shows up as a normal failure:

1. **Sanitizer and coverage lanes are the ones that exceed it.** A Debug build
   of the test tree is dominated by *executables*, not by debug info: over 1,500
   test binaries at ~35 MiB each, since each one statically links the whole SDK.
   On Apple the DWARF stays in the `.o`/`.a` files (an executable carries only a
   debug map in `__LINKEDIT`, and `otool -l` on one shows no `__DWARF` segment),
   so a full Debug tree's objects and archives together are only a few hundred
   MiB. **Reaching for `-gline-tables-only` to save space here therefore buys
   almost nothing** — the size is duplicated instrumented code. Deleting
   `_deps/*-build` is the same trap: those measure ~170 MiB, because the bulk of
   `_deps` is `*-src` and CI keeps sources in the shared
   `~/Library/Caches/Pulp/fetchcontent-src` outside the build tree entirely.
   What actually helps is not keeping two build trees alive at once.

2. **ENOSPC surfaces as a runner-internal error, not a build error.** The
   runner fails writing its own `_diag` page and then `event.json`, so the log's
   last real content is whatever test happened to be running. Nothing in it says
   "disk". Lanes that print `df` before and after their heavy steps are the only
   ones where the next exhaustion is self-diagnosing — worth adding when you
   touch a hosted macOS lane.

The reclaim step in `coverage.yml` and the ASan job is the standard remedy: the
hosted image ships **nine** Xcode bundles, and removing the eight inactive ones
(plus `brew cleanup --prune=all`) takes free space from ~39 GiB to ~76 GiB. Keep
its `runner.environment == 'github-hosted'` guard — without it the same step
would delete Xcode off a self-hosted Studio.

### The -O0 class has a clean lane: `debug-o0.yml`

Contract row #9's unoptimised full-suite coverage lives in
`.github/workflows/debug-o0.yml` (clean GitHub-hosted, nightly on `main`, one
tracking issue on a scheduled red). Run it against a PR head with
`ghapp workflow run debug-o0.yml --ref <branch>` when a change could split a
header symbol's body by macro or relies on an `assert`. Do not route it to a
self-hosted runner: a warm build dir reproduces the stale-object false
red/green the lane exists to rule out (row #8). The Shipyard host lane stays
Debug until that lane is green on `main`; see `docs/guides/local-ci.md`.

Three things differ from the gate there, and each has made the lane red:
it runs on `macos-15`, whose SDK preprocesses headers to more lines (header
line budgets are skipped below SDK 26); it must install the visual-analysis
Python set itself; and it excludes the `gate-inventory` label, which only means
something on the gate's Release configure. A test that stubs `governed-build.sh`
must clear the job cap and lease variables, because the lane runs ctest under
that wrapper.

### `shipyard pr` can leave YOUR build dir at Debug — and a later "successful" build can be stale

The local validation backend builds Debug in the editing checkout. That is
already recorded below as a source of CI *false-fails*; the more dangerous
direction is the opposite one, and it lands on you rather than on CI:
**it silently converts your next local proof into a Debug proof.** You run
`shipyard pr`, then rebuild and re-run your tests, they pass, and you record a
green Release proof that was never Release. CLAUDE.md's warning that "something
in the shipyard / pre-push gate / rebase paths can silently reset the cache to
Debug" is exactly this; observed 2026-08-17 on a DSP cell whose post-reconcile
proof had to be thrown away.

**Detection is the two-way Release check, and only the two-way check works.**
CLAUDE.md already requires both; this is the failure it is for:

```bash
grep '^CMAKE_BUILD_TYPE' build/CMakeCache.txt                       # Release?
grep '^CXX_FLAGS ' build/<dir>/CMakeFiles/<target>.dir/flags.make   # -O3 -DNDEBUG?
```

Here both read Debug consistently (`Debug` and `-g`), so a cache-only check
reports the cache field it was given and tells you nothing — the flip moves both
together.

**A second, independent failure rides along: binaries that never got rebuilt.**
After the flip, a `cmake --build` that exits 0 can leave test binaries older than
the sources you just edited, because the reported success covers the targets make
decided were current. `Built target` is not evidence a target was compiled. So
check freshness, not just exit status:

```bash
stat -f '%Sm %N' -t '%H:%M:%S' build/CMakeCache.txt \
  build/test/<binary> test/<source>.cpp
# every binary must be NEWER than both the cache and its sources
```

Two of three binaries in the observed case predated the edit that was supposedly
under test, while the build reported success and the tests passed — they were
proving the previous revision.

**Recovery: delete the build directory.** Reconfiguring Release over a flipped
cache leaves mixed Debug/Release objects, which surfaced as an *unrelated-looking*
link error inside Catch2 —
`Undefined symbols: Catch::handleExceptionMatchExpr(...)` — that reads like a
Catch2 or dependency problem and is neither. Do not debug it; `rm -rf build`,
configure Release, build once. Budget for a full clean build.

**Prevention:** after any `shipyard pr` (or any pre-push gate run) in a checkout
you also build proofs in, re-verify the build type before trusting the next
result — or keep proof builds in a directory Shipyard never touches. Do not re-run
`shipyard pr` merely to refresh an already-published PR; push the branch instead.

### Keep ONE -O0 lane: it sees UB that -O3 provably hides

`.shipyard/config.toml`'s macOS validation lane builds **Debug (-O0)**. This
contradicts CLAUDE.md ("Release is the default") and reads like config drift — a
config audit will want to flip it. **Don't.** It is the only lane in CI that can see
a whole class of undefined behaviour.

2026-07-12 (#6081): a macro-gated **inline function template in a header**
(`snap_to_zero()`), plus a test TU that redefined that macro before including it, is
an ODR violation — two TUs emit the same mangled symbol with different bodies.

```
-O3   each TU inlines its own copy -> each behaves per its own macro
      the A/B test appears to work. RELEASE IS GREEN. Invisible by construction.
-O0   nothing inlines -> both emit a weak symbol, the linker keeps ONE arbitrarily
      the "disabled" reference silently ran the enabled code. DEBUG IS RED.
```

The red test was the *mild* outcome: had the linker kept the other definition, the
assertions would have PASSED while exercising a no-op — a null test asserting
nothing, green forever.

**The fix shape is not "delete the redefine"** — it is *give the variant its own
binary*, compiled consistently end to end, linking no default-built TU (see
`test/denormal_null_refgen.cpp`). Guarded by
`tools/scripts/test_odr_macro_gated_headers.py`, which only flags macros that gate an
inline/template **function body** (a macro guarding an `#include` or a platform block
cannot cause ODR).

**A perf gate failing on that lane is a MIS-CALIBRATED GATE, not a reason to flip the
lane.** `test_yoga_layout_bench`'s timing threshold was sized at ~11x a *Release*
baseline; in Debug the same pass is ~11.6x slower, eating the entire margin, so it
sat permanently at the edge and load merely tipped it. It is now `#ifdef NDEBUG`-gated
(the GitHub macOS lane is Release, so real coverage is preserved), while the
structural assertions still run in every build.

> A false red is worse than no gate: it trains everyone to wave away red as
> "probably the box" — which is exactly how a real bug gets dismissed.
### Never let a flaky advisory leg decide a run's conclusion

`nightly-intel` concluded **`cancelled` on every scheduled run** for a long time,
which reads as "this workflow produces no Intel coverage". That reading is wrong, and
the trap is worth internalising:

```
Universal + lipo + dual-arch auval (macos-15) : SUCCESS    <- every night
Native Intel build + test (macos-15-intel)    : cancelled  <- its 120m job TIMEOUT
Intel nightly watchdog                        : SUCCESS
```

`universal-crosscheck` — the arm64+Rosetta lipo + dual-arch auval signal that
`release-cli.yml` relies on after the per-tag universal gate was removed — **succeeds
every night**. The Intel signal was there the whole time, buried under a run-level
conclusion poisoned by a *different* leg.

For m153+, that job has a fourth required component before the universal build:
one JSON capability receipt compile/links/runs the universal provider's arm64
slice natively and its x86_64 slice through explicit Rosetta. `Compute result`
must count the capability status with build, lipo, and auval. A universal product
link can otherwise stay green while currently-unused m153 symbols are missing
from one slice, so neither a partial receipt nor a skipped probe is acceptable.

`native-intel` on `macos-15-intel` had **never once completed**: that image CPU-pegs,
so the job hit its 120-minute limit every run. **GitHub reports a job timeout as
`cancelled`, and a cancelled job cancels the whole RUN.** So a leg producing zero
signal was deciding the conclusion of the leg producing the real one — while burning
two hours of a scarce Intel runner nightly.

**Fix pattern: bound the work in the STEP, not with the job timeout.**

```bash
if timeout 75m cmake --build "$BUILD_DIR" -- -k 0 2>&1 | tee build.log; then
  echo "status=pass" >> "$GITHUB_OUTPUT"
elif [ "${PIPESTATUS[0]}" = "124" ]; then     # WE killed it, not GitHub
  echo "::warning::runner pegged — INFRA, not a product failure"
  echo "status=infra-timeout" >> "$GITHUB_OUTPUT"
fi
```

The job then finishes **normally** with a loud, explicit infra-skip, and the run can
reach a conclusive success/failure. Do **not** reach for job-level `continue-on-error`
here: GitHub documents it for a job that *fails*, and a timeout is reported as
*cancelled* — whether it covers that is a semantics gamble. Bounding the step is
correct by construction.

> A silent cancel is indistinguishable from "this workflow does nothing" — which is
> exactly how working coverage got written off as absent.

## Current Build-and-Test routing

As of the 2026-05-20 classify gate, `build.yml` runs a cheap
`classify` job before allocating the native matrix. PRs that touch only
skip-safe docs/planning paths report the native aliases green without
running macOS/Linux/Windows builds; PRs that touch C++/Swift/CMake or
workflow inputs must run the native matrix. A code PR whose native build
is skipped is a CI bug.

`workflow_dispatch` defaults `runner_provider` to `github-hosted`, not
Namespace; do not dispatch with `runner_provider=namespace`. Linux/Windows
use GitHub-hosted runners by default. Required macOS PR and merge-group work
routes through the M1/M3/M5 event-class-v2 JIT pool described at the top of
this skill; repository variables control any overflow.

Advisory macOS supervisors that share a host with the event-class-v2 gate must
yield to both required Build and Test classes. Their
`TARTCI_YIELD_TO_LABELS` selector includes the base gate labels plus both
`pulp-build-merge-group` and `pulp-build-pr-head`: the idle gate is
admission-only and cannot evict a sanitizer that started during PR validation
when a merge group arrives later. Base labels alone match neither v2 class.

The authoritative Windows x64 functional matrix is pinned to `windows-2022`
(Visual Studio 2022) by `.github/workflows/build.yml`. Shipyard's current ship
path does not send a `windows_runner_selector_json`, so the workflow fallback
is the operative selector. `.shipyard/ci-profiles/normal-local-fast.toml`
mirrors that PR policy with its PR-only `github.windows-x64-runtime` target for
profile inspection; the current profile planner is read-only and does not
override dispatch. Its shared coverage/scheduled `github.windows-x64` target
remains `windows-latest`. Keep those mirrors truthful, but never rely on them
to route a run. The standalone MSVC release-path, MIDI 2, and BLE compile gates
remain on `windows-latest`, as do release builds, so the newest hosted compiler
and SDK are still exercised without allowing an in-place runner-image
migration to change the CRT/toolchain beneath the complete runtime suite.
`tools/scripts/test_windows_runner_policy.py` reads every operative surface
(build, release, coverage, nightly, release resolver, and Shipyard profile)
independently and runs in the PR `workflow-lint` lane. Update that one
cross-surface invariant whenever the split changes; a profile-only or
workflow-only assertion is not enough because the two can self-agree while a
different production lane drifts.

Do not push empty commits just to churn queued macOS checks. Cancel
superseded SHAs, rebase or push only when a PR needs current `main`, and
wait unless a check has actually failed.

### Gotcha: `.shipyard.local` can silently route the macOS lane off the gate

`.shipyard/config.toml` declares `[targets.mac] backend = "local"`, and
Shipyard merges the gitignored `.shipyard.local/config.toml` on TOP of it. A
`[targets.mac]` block there overrides the backend — and the failure does not
look like a misconfiguration, it looks like a hang: `shipyard status` reports
`mac: cloud`, shipyard watches a redundant GitHub-hosted run and times out at
3600s, and the required `macos` check (posted ONLY by the local runner) never
appears. That is why the block in Pulp's own `.shipyard.local/config.toml` is
commented out and annotated `DISABLED 2026-07-09`.

**A missing `.shipyard.local/` is the CORRECT state, not a gap** — the repo
config's local mac target stands on its own, which is how the Mac Studio runs.
Do not "fix" a fresh worktree by copying a config in; that is what causes the
reroute. In particular never `cp -R` over `.shipyard.local/` — `config.toml` is
gitignored but `config.toml.example` next to it is TRACKED, so a recursive copy
clobbers a tracked file.

`tools/scripts/gates.sh` runs `shipyard_local_check.py` as an advisory that
reports an active non-local mac override before you push. It is read-only by
design: it never copies or repairs, because the repair instinct is the hazard.

`coverage.yml`'s macOS leg resolves its `runs-on` via
`resolve_runs_on.py --deny-labels pulp-build,pulp-build-vm`: a coverage
selector (repo var `PULP_COVERAGE_MACOS_RUNS_ON_JSON` or a dispatch input)
that names the shared gate pool **fails the resolver fast** rather than
letting a long advisory coverage run contend with the required `macos`
check. The dedicated coverage lane uses `pulp-coverage-vm-macos`; a bare
GitHub-hosted label (`macos-15`) is never denied. (Push-triggered coverage
on a busy `main` is *designed* to be superseded while queued — the
supersession-immune **scheduled** run, cron `17 8 * * *`, is the one that
produces the green full-matrix upload that clears the coverage-stale watchdog.)

The **os-windows** coverage leg is explicitly inventoried but best-effort. The instrumented MSVC build +
~9k instrumented tests + `llvm-cov` over 1000+ objects exceeds the 210-min job
cap on GitHub-hosted `windows-latest` (it is ~1h on Linux/macOS), and the
staleness watchdog requires the other six reliable producer receipts and exact
Codecov processing, but reports Windows separately — so a missing Windows
receipt cannot make the freshness SLO permanently unattainable. **The
subtle trap (verified by canary):** job-level `continue-on-error` does NOT
neutralize a `timeout-minutes` *cancellation* — a cancelled job still makes the
run conclude `cancelled`. It DOES neutralize a normal job *failure*. So the
coverage suite step self-terminates at an **internal budget (180 min) below the
job cap**, turning the would-be cancellation into a normal non-zero exit that
the job-level `continue-on-error: matrix.os=='windows'` then absorbs → the run
concludes `success`. Don't "simplify" this to bare `continue-on-error`; it will
silently stop closing the watchdog. **And the watchdog that enforces the budget
must separate its steps with `;`, NOT `&&`** — if the kill is `&&`-gated behind
a `: > marker` write (which can fail on a Windows `RUNNER_TEMP` backslash path),
a failed marker write short-circuits the chain and the suite is never killed,
so the job hits the 210-min cap and is *cancelled* anyway. The kill is
mandatory; the marker is best-effort (cleanup of any partial Cobertura also
triggers on a 143/137 signal-kill exit, not just the marker). Real os-windows
*correctness* bugs are still worth fixing (the ARG_MAX response-file +
vanished-`-object` existence-filter + mass-drop guard in `run_coverage.sh` were
real); only the runtime/timeout is accepted as best-effort.

Because `continue-on-error` absorbs a Windows failure, `needs.coverage.result`
stays `success` and a run can read green with Windows broken (run 40162878355:
`pwsh: command not found` before the build started). `coverage_publish_barrier`
therefore runs under `always()`. It fails unless `needs.coverage.result` is
`success`, and when a dispatch sets `windows_runner_selector_json` it also
requires the `coverage-cobertura-windows-<sha>` artifact. When you read a
Windows proof dispatch, check the Windows job and its artifact, not just the
run conclusion. `test_codecov_upload_contract.py` pins the barrier shape.

### `release-cli.yml` needs Rust; the VM golden does not have it

The macOS build gate and `release-cli.yml`'s darwin leg can share the Tart VM
golden (`pulp-build-runner`), but that golden is provisioned **only for the C++
"Build and Test" lane** — Xcode, homebrew cmake/ninja/node, baked Skia, and
**no Rust toolchain** (`manifests/pulp.macos.toml [brew]` has no rust/rustup).
`build.yml` stays green on it because it never builds the Rust `build/pulp` CLI
(`experimental/pulp-rs`, pulled into the CMake graph only when `PULP_ENABLE_GPU
&& top-level` — which `release-cli`'s GPU-enabled configure trips). So
**`release-cli` is the first VM workload that needs `cargo`**, and on a fresh
golden its "Ensure a working Rust toolchain on PATH" step exhausts every probe
(PATH `cargo`, `~/.cargo/bin`, `~/.rustup/toolchains/*`) and fails the darwin
release leg — while the bare-metal studios stay green because they have rustup
from operator setup. That step now **bootstraps rustup as a last resort**
(`curl … | sh -s -- -y --profile minimal --default-toolchain stable
--no-modify-path`), and the next step, `tools/ci/provide_pinned_rust.sh`,
installs the exact Rust the generated `rust-toolchain.toml` names with its
components and the `x86_64-apple-darwin` std, so the lane is self-sufficient on
any runner and builds with the same compiler as every other lane. Never
`rustup target add` / `component add` at the repo root: that changes the
DEFAULT toolchain, not the pinned one cargo uses inside the crate. Before flipping
`PULP_RELEASE_MACOS_RUNS_ON_JSON` to a VM label, either that fallback must be in
place **or** the golden must bake rustup — otherwise the darwin publish leg
fails and the whole release never publishes (the `release` job `needs` the full
`build-cli` matrix). Steady-state fix is to bake rustup into the golden (tartci
`manifests/pulp.macos.toml`); the workflow fallback stays as the portability
belt for any un-baked runner.

### `release-cli.yml`'s Intel (`darwin-x64`) leg is CROSS-COMPILED, not native

`release-cli.yml`'s macOS matrix ships TWO slices: `darwin-arm64` (routed through
`resolve-macos-runner`) and `darwin-x64`, which **cross-compiles on an
Apple-Silicon runner** via the `macos-15-xcompile` sentinel. Its selector
priority is the per-leg override, `PULP_RELEASE_MACOS_RUNS_ON_JSON` (currently
the base gate labels, ridden opportunistically by idle gate runners), the legacy
`PULP_INTEL_RELEASE_MACOS_RUNS_ON_JSON`, then hosted `macos-15`. It builds with
`-DCMAKE_OSX_ARCHITECTURES=x86_64` plus
`-DPULP_RUST_CLI_TARGET=x86_64-apple-darwin`, and smoke-tests the thin binary
under Rosetta. It is a **REQUIRED** leg, the same reliability class as
`darwin-arm64`, so Intel ships in every release.

Do not route this required artifact build to the native Intel Mac Mini. Native
Intel remains a separate advisory/nightly portability canary; it must not become
release capacity or gate publication.

The native `macos-15-intel` image is **not** used: it CPU-pegs, queues for hours,
and never reliably shipped an artifact. Do not "restore" a native Intel leg, and
do not route Intel to the self-hosted studios (the `no Intel on the studios`
discipline in `docs/guides/intel-support.md`).

### A release starves behind advisory lanes — check contention before blaming a build

Three separate capacity walls have each, on their own, stopped a tagged SDK from
publishing while every platform binary built green. When a tag is stuck, work
down this list before touching build code:

1. **The macOS release VM is a capacity-1 pool.** It takes a 6-core lease and the
   host budget fits exactly one, so `release-cli`'s `darwin-arm64` leg cannot run
   alongside anything else that wants that VM. Anything that *waits* on another
   workflow while holding it deadlocks the release outright.
2. **Tagged releases and the release-path PR gate need distinct runner classes**
   (design intent; today `PULP_RELEASE_MACOS_RUNS_ON_JSON` holds the base gate
   labels, so both ride idle gate runners and the static audit reports them
   `OPPORTUNISTIC` via the lane's `opportunistic_service` declaration).
   `release-cli.yml` and `sign-and-release.yml` use
   `PULP_RELEASE_MACOS_RUNS_ON_JSON` and the exclusive
   `pulp-release-tagged` label. `release-path-pr-gate.yml` prefers
   `PULP_RELEASE_PR_GATE_MACOS_RUNS_ON_JSON` and the exclusive
   `pulp-release-pr-gate` label; its legacy fallback to the tagged-release
   selector is migration-only and must remain until the separate selector has
   been deployed and proven. A fork pull request never reaches that chain:
   `resolve_release_runners.py --fork-pr-gate-route` gives it GitHub-hosted
   `["macos-15"]` and reads no repo variable, because every self-hosted pool
   on the chain (the `pulp-release-pr-gate` VMs included) shares caches with
   trusted builds; this is build.yml's fork rule. The TartCI release supervisor scans tagged-release
   demand before PR-gate demand, registers a runner with only the selected
   class label, and force-refreshes higher-priority demand immediately before
   minting a lower-priority runner. GitHub remains FIFO within each class. Do
   not collapse the selectors or put both exclusive class labels on one runner:
   that recreates the starvation incident where fresh PR jobs repeatedly claim
   the capacity-1 VM ahead of a tagged release.
3. **GitHub-hosted macOS concurrency is effectively ~1 job at a time.** The
   release's `darwin-x64` and universal-arch-gate legs both land on hosted
   `macos-15`, where they queue behind *advisory* lanes — sanitizers (nightly and on dispatch),
   coverage, `sandbox-e2e`, Android, Intel-portability, consumer smoke. None of
   those are required checks; the release is. It loses to all of them.
4. **The m5 `pulp-release` lane YIELDS to `Build and Test`.** Its tartci profile
   sets `yield_to_workflow = "Build and Test"` and it shares m5's 2-VM cap with
   the two gate lanes, so whenever gate demand exists its log reads
   `yielding 20s … priority lane 'Build and Test' has the slot`. Under a busy
   merge queue that is most of the day: on 2026-09-21/22 release darwin legs
   waited 8.5 h and 10 h and were cancelled. The runner is not missing and the
   static audit reports the lane `REACHABLE` (declared supply) — it is starved by
   design. So pointing `PULP_RELEASE_MACOS_RUNS_ON_JSON` at
   `pulp-build-vm-release` takes release work off gate slots only at the cost of
   release latency, until the lane has reserved capacity or a bounded yield.

**Diagnose, don't guess.** `tartci observe macos` on the VM host shows what the
runner is *actually* running (it prints the live `Running job:` line), and

```bash
ghapp api repos/Generous-Corp/pulp/actions/runners     # busy/idle per runner
```

distinguishes "saturated" from "wedged" from "starved by a lower-priority lane."
An offline-but-`busy=True` runner is a dead VM still holding its slot.

### The merge queue starves on the hosted pool, not on the Macs

When *nothing* merges — queue entries sit in `AWAITING_CHECKS` until the
ruleset's `check_response_timeout_minutes` evicts them — the instinct is to
blame the self-hosted Macs that serve the required `macos` gate. Check the
GitHub-hosted pool first. macOS runs on machines outside that pool and reports
in minutes; it is rarely the thing that is stuck.

The repo draws all hosted jobs from one fixed concurrency budget shared across
every workflow. Windows is the largest consumer by far — each build run carries
four hosted Windows jobs (the `Windows (x64)` matrix leg plus the
`windows-msvc-release-gate`, `windows-midi2-gate`, and `windows-ble-gate`
compile gates), and every one of them is *advisory*. A handful of open PRs is
enough for advisory Windows work to hold nearly the whole budget while the one
**required** hosted check — `Build + prove + (owner-gated) deploy`, on
`ubuntu-latest` — waits behind a queue dozens deep and never gets a runner.

This is why Windows runs on `merge_group` / `push` / `workflow_dispatch` but
**not** on `pull_request`. The queue's serial validation builds PR ∪ main, so
coverage is preserved and at most one run's worth of Windows jobs exists at a
time. Dispatch `build.yml` at a branch if you want Windows before enqueueing.

Census the pool before theorising — a run whose *overall* status is `queued` can
still hold running jobs, so counting runs undercounts badly. Count **jobs**:

```bash
(ghapp api 'repos/Generous-Corp/pulp/actions/runs?status=in_progress&per_page=100' --jq '.workflow_runs[].id'
 ghapp api 'repos/Generous-Corp/pulp/actions/runs?status=queued&per_page=100'      --jq '.workflow_runs[].id') \
| sort -u | while read -r r; do
    ghapp api "repos/Generous-Corp/pulp/actions/runs/$r/jobs" \
      --jq '.jobs[]|select(.status=="in_progress" or .status=="queued")
            |[.status,(([.labels[]]|join(","))|if test("self-hosted") then "SELF" else . end)]|@tsv'
  done | sort | uniq -c
```

A healthy repo shows hosted `in_progress` spread across runner classes. The
failure signature is one class (Windows) holding almost every in-progress slot
with `ubuntu-latest` pinned at one or two and a queue tens deep behind it.

**Never mass-dispatch `build.yml` to unstick a backlog.** Each dispatch adds
four more Windows jobs to the pool that is already the bottleneck, so the drain
gets slower, not faster — and the re-dispatched runs then wedge each other. If
the pool is already saturated with advisory work, cancel it (the macOS legs have
usually finished, so nothing is lost) rather than adding more.

Every advisory hosted lane that runs on `pull_request` already groups per PR ref
with `cancel-in-progress` on for PR events, so a new push retires the previous
head's runs. That includes `codeql-advanced.yml` (five hosted jobs, one on macOS; C++ runs
nightly in 15 shards, see `analyze-cpp`), pinned by `tools/scripts/test_codeql_workflow_concurrency.py`. A backlog of
Coverage / CodeQL runs is therefore one run per *open PR*, not
superseded heads (Sanitizers run nightly and on dispatch, not per PR); check `head_branch` for duplicates before reaching for more
concurrency settings. Required checks keep their own non-cancelling groups.

### A step gated on `!= 'pull_request'` also fires on `merge_group`

`merge_group` is not `pull_request`, so `if: github.event_name != 'pull_request'`
is **true in a merge group**. A deploy / publish / release-side-effect step
written that way runs on the queue's synthetic `gh-readonly-queue/...` commit —
which has not merged and can still be evicted. `wclap-cloudflare.yml` deployed
production Cloudflare Pages this way; it was only ever masked because merge-group
runs starved before reaching the step, so enabling the queue's throughput
exposed it.

Gate any side-effecting step on an **allowlist** of the events that should cause
it, never a denylist:

```yaml
# not:  if: github.event_name != 'pull_request'
if: ${{ contains(fromJSON('["push","schedule","workflow_dispatch"]'), github.event_name) }}
```

A denylist silently changes meaning the day a trigger is added, and
`merge_group:` gets added to exactly the workflows a merge queue must run. When
auditing a workflow for queue-enablement, grep it for `!= 'pull_request'` and
confirm every hit is a reporting/validation step, not a deploy or publish.

### A PR wedged with NO checks at all — `pending` run, empty jobs array

A pull request that shows *no* check activity — not red, not queued, simply
nothing — after a push is usually not slow CI. It is a stuck `concurrency` group,
and it does not recover on its own.

`build.yml` groups by `build-<ref>` with `cancel-in-progress`. The reporting alias
jobs (`macos` / `linux` / `windows`) are the LAST jobs in the run — they wait for
their matrix leg and echo the outcome. If an alias cannot get a runner, it never
starts, so the run never reaches a terminal state; a non-terminal run holds the
group, and every later run on that ref sits at `pending` with **zero jobs**.
Pushing again does not clear it — the new run just queues behind the same held
group.

The tell is an aged `pending` or `queued` run whose jobs API remains exactly
`total_count: 0` and `jobs: []` across two reads around an exact-run identity
check, while sibling workflows from the same trigger dispatched normally. A
single empty response is not sufficient evidence, and a `pending` ↔ `queued`
transition is an ambiguous sweep rather than recovery.

```bash
ghapp api "repos/Generous-Corp/pulp/actions/runs/<run_id>" --jq '[.status,.conclusion]|@tsv'
ghapp api "repos/Generous-Corp/pulp/actions/runs/<run_id>/jobs" --jq '[.total_count, (.jobs|length)]'
# Re-read the run and jobs before acting. Clear only an exact superseded-head
# holder selected and revalidated by the merge steward:
ghapp api -X POST "repos/Generous-Corp/pulp/actions/runs/<old_run_id>/cancel"
```

Do not cancel a current-head run, rerun the obsolete head, or use `shipyard
rescue` on the stale run: rescue redispatches work, while this recovery is
cancel-only. The off-fleet `runner-health-check.yml` watchdog detects this
pre-expansion shape without mutating it; degraded API evidence cannot close or
maintain its tracker.

All three aliases now resolve their runner through `PULP_PREAMBLE_RUNS_ON_JSON`
(self-hosted) rather than a bare `ubuntu-latest`, which removes the mechanism:
an advisory lane can no longer strand a PR by being starved. Do not "simplify"
one back to `ubuntu-latest` —
`tools/scripts/test_windows_runner_policy.py` fails if you do.

### GitHub-hosted Windows is opt-in on a push or a build.yml dispatch

A plain `build.yml` dispatch or a push to `main` used to start the
`Windows (x64) [github-hosted]` leg (and a dispatch the three `windows-latest`
compile gates), so agents kept landing on hosted Windows without asking for it.
Now none runs unless the dispatch sets `allow_hosted_windows=true` or a
self-hosted `windows_runner_selector_json`, or the repository sets
`PULP_ALLOW_HOSTED_WINDOWS=1`. `android.yml`'s windows row runs only on the
nightly schedule unless that variable is set (pull requests, merge groups,
pushes and dispatches leave it out). When adding a job that can run on a `windows-*` label in a
push-triggered workflow, put `vars.PULP_ALLOW_HOSTED_WINDOWS == '1'` in its
`if:` (or route it through a resolver and list it in
`COMPUTED_WINDOWS_ROUTING`): `HostedWindowsOptInTests` in
`tools/scripts/test_windows_runner_policy.py` scans every workflow and fails
otherwise. `windows-cli-compile.yml` is the one listed exception, because
`auto-release.yml`'s pre-tag check reads its push verdict.

### Advisory cross-lane workflow: `macos-cross-advisory.yml`

`.github/workflows/macos-cross-advisory.yml` is a path-scoped advisory
job for the Linux-hosted macOS arm64 cross lane (Phase 5 scaffolding,
see `planning/2026-05-24-linux-hosted-macos-arm64-cross-lane.md`). It
runs on `ubuntu-latest`, does **not** bootstrap osxcross, and does
**not** download a macOS SDK — it only confirms the Pulp-side cross
scaffolding (`tools/cmake/toolchains/macos-arm64-osxcross.cmake`,
`tools/scripts/verify_macos_cross_artifacts.py`, the
`PULP_RUST_CLI_TARGET` / `PULP_MACOS_CROSS_ALLOW_MISSING_ICON_TOOLS` /
`OTOOL` / `INSTALL_NAME_TOOL` hooks) stays wired and that the verifier
unit tests still pass. It is non-gating by design; do not promote it to
a required check until a self-hosted Linux runner with pinned osxcross
+ private SDK is provisioned and the matching full-build job lands.

### Advisory compile-gate: `windows-midi2-gate`

`build.yml`'s `windows-midi2-gate` job (`continue-on-error: true`, NOT a
required check, NOT part of the build matrix) compile-verifies Pulp's
opt-in WinRT MIDI 2.0 backend (`core/midi/platform/win/winrt_midi_device.cpp`,
gated by `PULP_HAS_WINRT_MIDI`). That backend consumes the
`Microsoft.Windows.Devices.Midi2` C++/WinRT projection, which ships
out-of-band with the Windows MIDI Services SDK — a GitHub-only NuGet, NOT in
the base Windows SDK, so no other lane can compile it. The job provisions it
through Microsoft's official **vcpkg port** `microsoft-windows-devices-midi2`
(it downloads the SDK NuGet, runs cppwinrt to generate the projection headers,
and exports the `Microsoft::Windows::Devices::Midi2` CMake target). Pins +
rationale live in `tools/ci/midi2/` (`vcpkg.json` + `README.md`). The default
Windows build never sets `PULP_HAS_WINRT_MIDI`, so this is purely additive.
Watch points: the port requires Windows SDK >= 10.0.26100.0 (windows-latest is
right at that floor), and the drafted backend's API surface may still drift
from the real `winrt::Microsoft::Windows::Devices::Midi2` namespace.

### Advisory compile-gate: `windows-ble-gate`

`build.yml`'s `windows-ble-gate` job (`continue-on-error: true`, NOT a required
check, NOT part of the build matrix) compile-verifies Pulp's WinRT Bluetooth-LE
scan backend (`core/midi/platform/win/ble_midi_win.cpp`). Unlike
`windows-midi2-gate`, the BLE GATT / advertisement APIs
(`Windows.Devices.Bluetooth*`) ship in the BASE Windows SDK cppwinrt
projection, so this gate needs NO vcpkg / out-of-band NuGet provisioning — the
default Windows build already compiles the backend (it links `WindowsApp` +
`runtimeobject`). The job is a fast, isolated `cmake --build … --target
pulp-midi` so a blind (macOS-authored) Windows TU gets a compile signal without
waiting on the full matrix. Watch point: the backend's
`winrt::Windows::Devices::Bluetooth::Advertisement` API surface is written
without a local Windows compiler, so signature drift surfaces here first.

### Advisory build-gate: `tracing-build.yml`

`.github/workflows/tracing-build.yml` (advisory, NOT a required check) is the
only lane that builds the opt-in Perfetto tracing configuration
(`-DPULP_TRACING=ON`). Every other lane builds the default OFF config, so a
break in the ON path — the Perfetto amalgamation fetch/compile in
`tools/cmake/PulpTracing.cmake` or the trace macros lighting up in
`<pulp/runtime/trace.hpp>` — would otherwise land unnoticed. It configures
`PULP_TRACING=ON -DPULP_ENABLE_GPU=OFF` (Release), builds `pulp-test-tracing`,
`pulp-test-tracing-session`, `pulp-test-offline-tracing`, and
`pulp-test-ship-tracing-guard`, and runs them. GPU/Skia stay OFF because the
tracing tests only need `pulp::runtime` + `pulp::audio`, keeping the lane fast
and hostable on a stock GitHub runner. Watch point: `test_tracing.cpp`'s
"tracing is off by default" case asserts `kTracingEnabled == false` and is
designed to fail under ON, so the lane excludes exactly that case (Catch2
`~"tracing is off by default"`); the other suites are config-agnostic and must
fully pass under ON. The two Linux jobs' `runs-on` is a hard-coded
`ubuntu-latest` — never route either to a self-hosted label, and never add any
job in this file to branch protection.

**The third job, `tracing-gpu-macos`, is the exception that needs real
hardware.** A GPU trace span can only be emitted by a process that has a GPU, so
on a hosted Linux runner `pulp-test-trace-frame-pipeline` can do nothing but
self-skip — and a skip is not a pass. That job therefore:

- routes through its OWN dedicated variable,
  `PULP_TRACING_GPU_MACOS_RUNS_ON_JSON`. Never `PULP_LOCAL_MACOS_RUNS_ON_JSON`
  (that variable serves the required `macos` gate; borrowing it puts advisory
  GPU builds on the Studios that gate every merge), and never a
  `PULP_NAMESPACE_*` variable (contract row `[pulp] #7`). This is the sanctioned
  "own dedicated `runs-on` var pointing at the local labels" pattern from
  CLAUDE.md, not a shared-lane reuse.
- is `if:`-guarded to a no-op until an operator deliberately sets that variable.
  The `|| '"ubuntu-latest"'` inside its `fromJSON` only keeps the expression
  well-formed when the variable is unset; the `if:` has already excluded the job
  by then, so it can never dispatch to a hosted Linux runner.
- builds through `tools/ci/governed-build.sh` so it takes a governed share of a
  shared Mac rather than every core, and configures
  `-DPULP_TRACING=ON -DPULP_ENABLE_GPU=ON` into a separate `build-trace/` dir.
- stays advisory forever. Do not promote it to a required check.

**Its run step is written to prove PASSED, not SKIPPED** — the reason the job
exists at all. Catch2 reports `SUCCEED("...skipped")` as a PASS, so a green job
cannot by itself distinguish "the GPU spans were emitted" from "the test found
no GPU and congratulated itself". The step therefore asserts three things in
order, and the order is load-bearing:

1. **A control first.** `grep -c "All tests passed"` must be > 0. If the log is
   empty or unreadable, every absence below would be the instrument rather than
   the result, and the step fails here reporting nothing.
2. **Absence of the three skip markers** the suite can print without touching a
   GPU span: `no GPU capture backend compiled in`, `GPU frame path unavailable
   at runtime`, `PULP_TRACING=OFF`.
3. **An assertion COUNT.** A skipped run records one `SUCCEED`; the real path
   records eight `REQUIRE`s over the flushed `.pftrace`. The step parses the
   count out of the Catch2 summary and requires `>= 8`. Absence (step 2) only
   means something because this count says the run did the work.

If you change `test/test_trace_frame_pipeline.cpp`, re-derive that threshold
from the REQUIREs on its real ON path — lowering it silently re-admits a
skipped run as a pass.

## Governance is declared, and mirrors LIVE state — not aspiration

`.shipyard/config.toml` declares Pulp's branch-protection posture so
`shipyard governance {diff,apply}` can reconcile it, and it is checked in
alongside `.github/rulesets/main-protection.json`. Two hard rules:

- **The declared required checks must match the LIVE GitHub ruleset, not what
  we wish we enforced.** Live `main` requires six contexts: `macos`,
  `Enforce version & skill sync`, `Build + prove + (owner-gated) deploy`,
  `Vellum freeze`, `Vellum trusted freeze` and `drift-fast`. Both the
  `[governance] required_status_checks` list in `.shipyard/config.toml` AND the
  `required_status_checks` array in `main-protection.json` name that full set;
  `base-poison-detector-selftest` fails when the two disagree. The list must be
  the WHOLE contract: `shipyard governance apply` PUTs exactly it to branch
  protection, so a partial list silently drops required checks. A reader that
  judges only part of it narrows it itself — the base-poison detector judges
  all six on each merge-group head, reading statuses as well as jobs; the landing watchdog reads
  commit statuses as well as check runs, because `Vellum trusted freeze`
  reaches a PR head as a status from a `pull_request_target` run and a
  check-run-only reader calls it absent on every PR.
  `[branch_protection."main"] require_strict_status = true`
  mirrors the ruleset's `strict_required_status_checks_policy`. Before editing
  either, run `shipyard governance diff` — a clean run prints
  `OK main: no changes`; any other output means the checked-in intent has
  drifted from live and you must reconcile (don't just re-declare).
- **Never promote `linux`/`windows` into the required set.** They validate as
  advisory GitHub-hosted lanes and deliberately do NOT gate merge. Making an
  advisory lane blocking craters throughput — a saturated or flaky advisory
  lane would wedge every merge — without adding signal. This is why the ruleset
  was trimmed from four contexts to two: so nobody can "fix drift" by pushing a
  config that flips the advisory lanes blocking. `test_ruleset_drift_config.py`
  pins the required set; keep it and the two config surfaces in lockstep.

## PR Review Thread Hygiene

Before opening a follow-up PR or declaring a phase complete, sweep review
threads for the PRs touched by that phase:

```bash
gh api graphql -f query='
query($owner:String!, $repo:String!, $number:Int!) {
  repository(owner:$owner, name:$repo) {
    pullRequest(number:$number) {
      reviewThreads(first:100) {
        nodes {
          isResolved
          isOutdated
          comments(first:20) {
            nodes { url body author { login } }
          }
        }
      }
    }
  }
}' -F owner=danielraffel -F repo=pulp -F number=<PR>
```

For every unresolved thread, either fix it in the follow-up branch or verify
that current `main` already fixed it. Leave a reply on the original thread with
the fixing commit/PR and the validation that proved it, so future sweeps can
distinguish addressed-but-unresolved GitHub state from actual pending work.

## Shipping a PR: route through `shipyard pr`

When the user says any of: **"push to main"**, **"ship this"**, **"ship it"**,
**"we're done"**, **"merge this"**, **"push it"**, **"run CI"**, **"push a PR"** —
run `shipyard pr` (not `gh pr create` + `shipyard ship` separately).

`shipyard pr` is the single orchestrator (Shipyard v0.19.1+; currently pinned
in `tools/shipyard.toml`). It:

1. Calls `tools/scripts/skill_sync_check.py` (resolved via Shipyard's
   `[validation]` path-discovery, explicit in `.shipyard/config.toml`) and
   hard-fails if a mapped skill path was touched without a `SKILL.md` update
   or a `Skill-Update:` trailer.
2. Calls `tools/scripts/version_bump_check.py --mode=apply` to bump SDK,
   Claude plugin, and marketplace versions consistently, honoring any
   `Version-Bump:` trailers. This applies `patch`/`minor`/`major` bumps —
   **including `patch`, which every `fix:` PR gets** (fixed in pulp #3626;
   before that, patch bumps were silently skipped and `fix:`/`feat:` PRs
   stranded at the gate, forcing a manual `chore: bump versions` commit — no
   longer needed).
3. Runs the no-build source-contract registry gate:
   `tools/import-validation/check-source-contracts.py --strict` plus
   `tools/import-validation/test_source_contracts.py`. This mirrors the
   GitHub `Versioning & Skill-Sync` workflow and the local pre-push hook.
4. Commits the bump (if any) as `chore: bump <surfaces>`.
5. Pushes the branch, creates the PR, and records Shipyard tracking state.
6. Runs cross-platform validate + merge on green.
7. Auto-release workflow (`.github/workflows/auto-release.yml`) tags and
   publishes binaries on merge. The full pipeline (tag → 5-platform build
   → sign + notarize → 11-asset publish) is documented end-to-end in
   [docs/guides/release-pipeline.md](../../../docs/guides/release-pipeline.md).
   **Keep that doc in sync when you touch any release workflow.**
   **There is NO supersede reaper, and you must not add one back.**
   `auto-release.yml` used to cancel in-flight `release-cli` / `sign-and-release`
   runs and DELETE the draft releases of any tag older than the latest published
   one, on the theory that an older SemVer is obsolete. Releases complete OUT OF
   ORDER here — the pipeline (70-165+ min) outlasts the gap between tags (~100
   min) — so that theory is false, and the reaper destroyed healthy releases whose
   binaries had all built green. It is why only 7% of tags published first-try in
   July 2026. `auto-release.yml` now has no `actions` scope, so it *cannot* cancel
   a run. Saving runner minutes is never worth losing a release.

Never run `gh pr create` + `shipyard ship` separately for a normal ship
cycle. Never invoke the two version/skill scripts by hand — `shipyard pr`
wires them together with the right flags.

For an agent-driven or unattended local ship, run the repository watchdog
instead of invoking the binary naked:

```bash
python3 tools/scripts/shipyard_pr_watchdog.py -- shipyard pr <args>
```

It passes output and exit status through unchanged. It only declares a stall
after five minutes without output, followed by a one-minute confirmation in
which the Shipyard process has no descendants and remains below 0.5% CPU. On
macOS it writes one `sample` diagnostic under `/tmp`, stops only Shipyard's
dedicated process group, and retries once so cached builds are reused. Missing
process telemetry fails open; a live quiet compiler or SSH child prevents a
restart. A second stall exits 124 instead of consuming another agent session.

**After opening/merging a material PR, sweep its review comments.** `merge on
green` fires before the automated reviewers (Codex, and cubic on Shipyard)
finish, so a PR can land with unaddressed P1s. For any logic-bearing or
destructive-path PR, follow the `pr-review-sweep` skill: read
`pulls/<n>/comments` (via `ghapp`), verify each finding against the code, and
ship a follow-up with a test for anything confirmed. Docs-only PRs can skip it.

Direct `gh pr create` is an explicit emergency/manual bypass only. If the
user asks for that path, state the tracking gap up front: the PR may not
appear in Shipyard-managed state or the macOS GUI until it is reconciled or
re-shipped through Shipyard.

`pulp pr` is a Pulp-side wrapper that delegates to `shipyard pr`; both are
valid, agents should prefer `shipyard pr` for directness. Humans can opt out
of Shipyard for their own checkout with `pulp config set pr.workflow github`
or `manual`, but agents should not choose those workflows unless the user
explicitly asks for a manual/emergency bypass. `pulp status` reports the
effective workflow and whether its required local tool is installed.

### Gotcha: amending after `shipyard pr` leaves the body describing the old commit

A PR body is written **once, at creation**, from the commit message — by
`shipyard pr`, `gh pr create`, and the web UI alike — and nothing updates it
afterwards. So an amend + force-push moves the commit and silently leaves the
body describing code that no longer exists. Reviewers do not read your commit;
they read that body.

It is worse than a stale description, because it meets the `COMMIT_OR_PR_TITLE`
squash policy documented below: on a **multi-commit** PR the body becomes the
landed commit message, so stale text is not merely misleading — it is written
into `main`'s history permanently. A one-commit PR squashes from the commit and
escapes this, which is exactly why the hazard stays invisible until the PR that
has two.

**After any force-push that changed a commit message, re-read the body and
refresh it** (`ghapp pr edit <n> --body-file …`), preserving any provenance
footer the original had. Nothing warns you; it is visible only if you go back
and check that your own edit still describes the branch.

### Gotcha: shipyard-merged PRs don't reliably auto-close linked issues

**Always verify an issue actually closed after a shipyard merge; close it
with `gh issue close` if it didn't.** Don't trust closing-keyword auto-close
to do it for you here.

What was actually observed (#3299, twice): both `Closes #3299` (no colon,
PR #3420) and `Closes: #3299` (with colon, PR #3413) were correctly
recognized as closing keywords — GitHub registered the closing reference in
**both** cases (`gh api graphql … closingIssuesReferences` returned
`[{number:3299}]` for each). Yet **neither** `shipyard-local[bot]` merge
auto-closed the issue. So:

- The **colon is a red herring** for auto-close. `Closes #N` and `Closes: #N`
  both register a closing reference; GitHub accepts either after the keyword.
  (An earlier version of this note wrongly blamed the colon — corrected here.)
- The real failure is that the **app-performed merge didn't trigger GitHub's
  issue-closing automation**. Verify with `gh issue view <N> --json state`
  after merge and `gh issue close <N> -r completed` if still open.

Separately — and this **is** a real colon rule, but for a *different* system
— git trailer bypasses (`Skill-Update:`, `Version-Bump:`,
`Release-Supersede:`) are parsed by `git interpret-trailers --parse`, which
requires the trailer paragraph to be **all** `Key: value` lines. A
colon-less `Closes #N` dropped into that paragraph breaks the parse and
silently voids every bypass trailer in it. So keep issue references like
`Closes #N` in the **body prose**, above an all-colon trailer block
(`Skill-Update: …`, `Co-Authored-By: …`); inside the trailer block, only
`Refs: #N` (colon) is safe. Dry-run `git log -1 --format='%(trailers)'` to
confirm the bypass trailers still parse — that part is unchanged and true.

Backward compatibility: raw `shipyard ship` / `shipyard run` still work for
diagnostics, experimental branches, existing Shipyard-managed PRs, or when
`shipyard pr` itself is being debugged. Do not use them as the primary ship
path.

### A ship must survive the session dying — arm GitHub auto-merge as a backstop

`shipyard pr` performs merge-on-green **inside the CLI/worker process**. If
that process dies before the merge — the cmux app relaunching under resource
starvation, or this Claude session running out of quota — the validated PR is
**stranded unmerged** and its ship-state record **orphans**. This is a recurring
real failure (521 orphaned records were reaped across the CI Macs on
2026-06-30). The merge must not depend on any interactive session staying alive.

**Standing policy — after creating/validating a pulp PR, arm GitHub-native
auto-merge as a server-side backstop:**

```bash
ghapp pr merge <PR> --auto              # NO strategy flag — the queue owns it
```

GitHub then merges the moment required checks go green, regardless of whether
`shipyard pr`, cmux, or this session survive.

**Pass no strategy flag.** `main` is merge-queue-governed, so the queue owns the
merge method and GitHub refuses any strategy outright:

```
! The merge strategy for main is set by the merge queue
```

That applies to `--merge` and `--squash` alike (verified on PR #6736,
2026-07-27), so the bare `--auto` above is the only form that arms. Historically
this section required `--merge` to keep a squash from folding the
`chore: bump versions` commit into the PR-title commit and tripping the
auto-release watchdog into a false "merged without bump" — that hazard is now the
queue's problem, not a flag you choose.

Arming is safe alongside `shipyard pr` — whichever merges first wins; the other
no-ops on already-merged.
(GitHub auto-merge works on the Shipyard repo too — verified arming it on
Shipyard PR #384 on 2026-07-27, which then merged on green. Use `--squash` there,
matching that repo's own history; the no-squash rule above is a pulp
auto-release-watchdog constraint, not a general one. The host-side queue janitor
below is a second layer, not the only one.)

**Host-side backstop (both repos + orphan reaping):** a launchd queue-tick on
each CI Mac (`tartci` `scripts/shipyard_queue_tick.sh`) periodically drives
in-flight ship-state to completion via shipyard's own fail-closed `auto-merge`
and reaps records whose PR GitHub reports merged/closed — independent of any
session. Reap a stale local pile by hand with `shipyard ship-state list` →
`shipyard ship-state discard <pr>` for each merged/closed PR (never discard an
OPEN one). Full design: pulp
`planning/2026-06-30-ship-queue-resilience-design.md`.

### Do not refresh a `BEHIND` PR — the merge queue validates the merge itself

`main` lands through the merge queue, which builds and validates each merge
result, and `build.yml` cancels a PR's in-flight run whenever its ref moves. So
`update-branch`, or merging `origin/main` into a PR, only restarts the ~25-40
minute required `macos` gate: 663 of 1175 cancelled gate-minutes in one 48h
window were runs cancelled by exactly that. `BEHIND` is not a blocker here.
Refresh a PR only to resolve a real conflict (`mergeable: CONFLICTING`) or to
clear a failing required check; otherwise enqueue it as it is.
`.shipyard/config.toml` sets `[merge] refresh_branch = "only-if-conflicting"`,
so Shipyard's `ghapp` branch-refresh guard refuses a pointless App-authenticated
refresh. A local `git merge origin/main && git push` bypasses that guard, so the
pre-push hook applies the same rule there (`tools/scripts/refresh_push_check.py`):

- Every push whose own new commits include a merge with a parent on
  `origin/main` is logged to `~/.local/state/pulp/refresh-pushes.jsonl` (override
  `PULP_REFRESH_PUSH_LOG`), with the PR, `pure_refresh`, `gate_in_flight` (a
  running `macos` check in `Build and Test` on the pre-push head), the repo
  policy, and the decision. Pushes with no such merge skip the check entirely.
- A push is a **pure refresh** only when every own commit is such a merge and
  each merge tree equals `git merge-tree --write-tree` of its parents. A merge
  that resolved a conflict, carried an extra edit, or rode along with ordinary
  commits is not pure and is never warned about.
- `PULP_REFRESH_PUSH_POLICY=warn` (default) prints a warning for a pure refresh
  of an open PR that is not CONFLICTING, has no failing required check, and was
  not ejected from the queue at its head. `refuse` makes that a pre-push failure
  (override once with `PULP_ALLOW_REFRESH_PUSH=1`; `PULP_SKIP_PREPUSH=1` and
  `PULP_DISABLE_PREPUSH_GATES=1` demote it); `off` logs only.
- The GitHub lookup shares one 5 s budget and fails open: `lookup: failed:*` in
  the log, never a blocked push. A failing check that could not be confirmed as
  non-required counts as justification, so the check errs toward silence.
  That makes a broken second (required-ness) query silent too: while
  `REQUIRED_QUERY` was missing a closing brace, every PR with any failing
  check logged `lookup: partial:exit:1` and `allowed:failing-required-check`
  (82 of 96 pure refreshes on m3 in one week). Before reading
  `allowed:failing-required-check` as a real justification, check that the
  same log also has `lookup: ok` lines; the fake `gh` in
  `test_refresh_push_check.py` now rejects an unbalanced query the way GitHub
  does.

Read the log to measure the habit: pure refreshes with `gate_in_flight: true`
are the avoidable cancellations; all lines are the control population.

A **rebase** of an armed or queued PR is the same cost by another route, and
`refresh_push_check.py` does not see it (a rebase adds no merge commit).
`tools/scripts/prepush_queue_rebase_hint.py` covers it: when the pushed head
carries the same PR diff (stable patch-id of `merge-base(head, origin/main)..head`)
on a newer main base, and GraphQL shows the branch's open PR with
`autoMergeRequest` or `mergeQueueEntry` set, it prints a hint to keep the old
head and enqueue with `shipyard ship --pr <n>`. It runs before
`PULP_SKIP_PREPUSH` is honoured, never blocks, looks up GitHub only after the
local check matches (3 s, `PULP_QUEUE_REBASE_TIMEOUT`), fails silently without
`ghapp`/`gh` or auth, and leaves a plain merge-of-main push to
`refresh_push_check.py` so the two never both print. `PULP_ALLOW_QUEUE_REBASE=1`
silences it. Tests: `prepush-queue-rebase-hint` ctest.

**A PR that is IN the merge queue is refused, not hinted.** The same script's
`--refuse-queued` mode runs first in `.githooks/pre-push`, before every gate and
the diff-coverage build. When GraphQL shows `mergeQueueEntry` on the branch's
open PR it exits 1 with "a queued PR does not need a rebase, the queue merges it
on top of current main; to change it anyway, dequeue deliberately first",
whatever the push contains. It exists because agents rebased queued PRs, the
pre-push build ran for minutes while GitHub re-queued the new head, the push was
rejected, and the agent dequeued to retry; one PR looped ten times.
There is **no override**, and `PULP_SKIP_PREPUSH=1` does not bypass it, because
an override recreates the dequeue loop. The only ways forward are a new PR, or a
dequeue through the guarded path with a stated reason
(`GHAPP_QUEUE_REMOVAL_REASON=defect-fix`) followed by the push.
A lookup that cannot answer fails open with a one-line `queued-PR check skipped`
notice. Armed but not yet queued stays advisory.

### The arm is not armed until you read it back — `update-branch` disarms it silently

An armed auto-merge is a backstop only if it is still armed. Two silent failures
sit between "I ran the command" and "the PR will land", and both were confirmed
on 2026-08-16 across two independent sessions:

1. **Clearing `BEHIND` disarms auto-merge.** `gh pr update-branch` on a PR with
   auto-merge armed leaves it `UNARMED` — observed on #7565, #7573, #7556, and
   again on #7572, #7569, #7557. The treadmill this repo already has (strict
   up-to-date protection, main advancing faster than the ~30-min gate) used to
   make `update-branch` routine, so this fired often. It turns a delay into a trap: an
   agent walks away believing the PR lands on green, and it never does — sitting
   green and unmerged with no failing signal to attract attention.
2. **The obvious remedy also fails silently.** `update-branch` leaves the PR at
   `mergeable: UNKNOWN` while GitHub recomputes, and under a saturated queue that
   persists for minutes. Arming in that window **exits 0 and does nothing**:

   ```
   $ ghapp pr merge 7572 --auto ; echo "exit=$?"
   exit=0
   $ ghapp pr view 7572 --json mergeable,autoMergeRequest
   {"mergeable":"UNKNOWN","autoMergeRequest":null}     # the arm did NOT take
   ```

**So: never trust the exit code. Read the arm back.** After arming — and again
after any `update-branch` — verify, and retry while `mergeable` is `UNKNOWN`:

```bash
ghapp pr view <PR> --json mergeable,autoMergeRequest \
  --jq '{mergeable, armed: (.autoMergeRequest != null)}'
```

**Merge-queue enrollment is the durable form.** In both sessions the queue
enrollment survived `update-branch` (`already queued to merge`) where the
auto-merge arm did not. Prefer enrolling; treat a bare arm as the weaker
fallback, and one you must verify.

**`autoMergeRequest: null` is ambiguous — read `isInMergeQueue` before reacting.**
On a queue-governed branch, enrollment **supersedes** the arm, so a PR that is
queued and progressing normally reads `armed=false`. That is indistinguishable
from the disarm above if you look at `autoMergeRequest` alone, and re-arming on it
means fighting the queue rather than fixing anything. Query both:

```bash
ghapp api graphql -f query='query{repository(owner:"OWNER",name:"REPO"){
  pullRequest(number:NNNN){isInMergeQueue mergeQueueEntry{state position}}}}'
```

`isInMergeQueue: true` → armed=false is expected; leave it alone. `false` **and**
`armed=false` → genuinely unarmed, and the read-back rule above applies.

**A queued branch is push-locked, which matters when the fix is on your side.**
GitHub rejects a push to a branch with a queued PR (`GH006 … Branches that are
queued for merging cannot be updated`), so landing a correction means dequeuing
first. Note `gh pr merge --disable-auto` does **not** dequeue an already-queued PR
— it clears the arm and reports `already queued to merge`. The dequeue is a
GraphQL mutation, and its input field is `id`, not `pullRequestId`:

```bash
ghapp api graphql -f query='mutation{dequeuePullRequest(input:{id:"PR_kwDO..."}){
  mergeQueueEntry{state}}}'
```

Treat that as an authority action on someone's queued work, not a routine step —
`ghapp` guards it deliberately.

**A queued PR never needs a rebase, and main moving is never a reason to
dequeue.** The queue builds every entry on top of current main and the entries
ahead of it, so `BEHIND` on a queued PR means nothing. Rebasing or merging main
into it means dequeuing it, and then the push, the pre-push build, the re-queue
and a fresh gate all repeat; in October 2026, 34 of 46 dequeues were exactly
this, one PR ten times over.

- **Dequeue only to change the PR's content.** A real fix to the PR itself (a
  failing check that is its own fault, a review change) is the one reason.
  Main advancing, a conflict GitHub has not reported, or wanting a fresh gate
  are not.
- **To put a fix in front of the queue, jump it; never dequeue the PRs ahead.**
  Run `shipyard base-health` to read the base-poison signal and print the jump
  commands for the named fix PR (`enqueuePullRequest` with `jump: true`, see
  "Main is red" above). `shipyard base-health --act` applies them when
  `base_health.auto_jump` allows it. Dequeuing other people's entries to make
  room throws away their in-flight merge-group runs and gains nothing the jump
  does not.
- **`GHAPP_ALLOW_QUEUE_REMOVAL=1` needs Daniel's explicit OK.** The `ghapp`
  queue-removal guard exists because nearly every dequeue it saw was one of the
  avoidable cases above. The single standing exception is the main-red fix
  reorder above, tagged `GHAPP_QUEUE_REMOVAL_REASON=reorder-main-red-fix`.
  Anything else is Daniel's decision, made for a named PR; it is never
  something an agent turns on to get past the guard.

### Shipyard validated green but could NOT merge — the sanctioned fallback

Shipyard can validate every target and still fail its own merge call: a
malformed request (Shipyard ≤0.80.1 sent `autoMergeRequest{id}`, which GitHub's
schema rejects), an App-token permission gap (`Resource not accessible by
integration`), or a transient API failure. Its hand-back prints
`gh pr merge <n> --squash --auto` as the remedy, which raises a fair question:
does using `ghapp` here bypass the gates that `shipyard pr` owns?

**No — and this is already standing policy, not an exception.** Arming
GitHub-native auto-merge is a *request*, not a merge: GitHub still holds the PR
until every required check passes, and on a queue-governed branch the merge queue
still validates the merge result before landing. It bypasses nothing. The
backstop section above already *requires* arming it on every pulp PR for exactly
this reason. A handoff or prompt that says "do not use `ghapp`" is scoped to PR
**creation** and to anything that skips a gate (`--admin`, an immediate merge, a
hand-rolled `gh pr create`); read it that way, and if its wording is broader,
fix the wording rather than inventing a silent exception.

**Allowed** — arming auto-merge, nothing else:

```bash
ghapp pr merge <PR> --auto             # pulp main: no strategy flag
```

**Never** in this situation: `--admin`, an immediate (non-`--auto`) merge, a
force-push to "refresh" checks, or editing branch protection.

Ignore the strategy in Shipyard's hand-back. It suggests
`gh pr merge <n> --squash --auto`, and on pulp `main` any strategy flag is
rejected with `! The merge strategy for main is set by the merge queue` — the
command simply does not arm. Drop the flag.

**Before arming, prove the PR is actually green.** This is the step that was
missed on 2026-07-27, and it is the whole reason this rule is written down.
PR #6682 was reported as "genuinely green," and it was not: `Vellum freeze` and
`Vellum trusted freeze` were both red, and both are **required**. The mistake
came from checking rulesets, where nothing is required, instead of classic branch
protection, where five contexts are. `main`'s only branch ruleset
(`main-merge-queue`) carries a `merge_queue` rule and no `required_status_checks`
rule at all, so ruleset evidence alone always reads as "nothing is required."
Arming auto-merge on it was harmless (GitHub simply waited) but it did not merge
anything, and reporting it as a green PR blocked only by a Shipyard bug was
wrong. So:

```bash
ghapp api repos/Generous-Corp/pulp/branches/main/protection \
  --jq '.required_status_checks.contexts'      # what actually gates
ghapp pr checks <PR> --repo Generous-Corp/pulp # state of each
```

Every context in the first list must be `pass` in the second. If any is red,
there is nothing for auto-merge to unblock — fix the check. "Shipyard validated
its targets" is not the same claim as "every required check is green": Shipyard
supervises its own lanes, not GitHub-hosted or App-posted ones.

**Disclosure is mandatory.** In the report, state all four:

1. the Shipyard failure, quoted verbatim,
2. the exact command run,
3. the required-check evidence above — not "checks were green",
4. that gates were run by Shipyard and none were bypassed.

**A tracking issue is required** when the cause is a Shipyard defect (schema
error, malformed request, wrong exit code) — that is a bug that will recur for
every user until fixed, and `danielraffel/Shipyard` is where it gets fixed. It is
**not** required for a one-off transient API failure, or for a cause already
covered by an open issue; link the existing one instead.

Shipyard ≥0.80.2 also makes this classifiable without reading prose: the `--json`
envelope carries `status` and `merge_error`, and a malformed-request failure exits
`8` rather than masquerading as success. See the Shipyard `ci` skill's
status/exit-code table.

Shipyard v0.81.4 is the fleet floor for queue throughput and capacity health:
fleet status observes complete registered and expected-host inventories, Tart
disk/ccache admission problems, accidental hosted Linux routing, and stale
releases whose bounded commit scan lacks an oldest timestamp. The earlier
scheduler guarantee still refills
newly free worker slots as each target finishes instead of waiting for the whole
batch, and the release-version surface covers root-level `src/*.rs` so scheduler
fixes cannot merge without producing the CLI release the fleet pin expects. It
also keeps long Git-over-SSH pushes alive while Pulp's pre-push proof runs.
For post-tag reconciliation, v0.81.1 corrected shell tag extraction, v0.81.2
fully qualified branch push refspecs, and v0.81.3 attaches the deterministic
local PR branch before using Shipyard's supervised push. The last step is
required by repositories whose pre-push hook rejects detached HEAD or requires
`SHIPYARD_PR_RUNNING=1`.

### Stale-SHA merge race — DO NOT push onto a PR that's being shipped

**The failure mode (observed 2026-05-29):** Shipyard's `can_merge()`
validates the *exact merge-candidate SHA* and then merges that SHA. If a
developer/agent pushes new commits to the same branch while a `shipyard ship`
is mid-flight, Shipyard merges the **already-validated older SHA** and the new
commits are stranded on the branch — the PR squash-merges *without* them. In
the observed case a PR merged at its pre-fix SHA, dropping a whole review-fix
push; the fixes had to be re-landed via a fresh fast-follow PR.

`expected_head_oid` alone would NOT have caught it — the validated SHA *was*
GitHub's PR head at the merge instant; the new push only advanced the branch
ref moments later. The only true prevention is the merger re-checking the
branch tip immediately before merging and aborting if it advanced past the
validated SHA — that lives in Shipyard (tracked upstream as Shipyard issue
321). <!-- docs-noise-lint: skip — stable cross-repo tracking ref for the root fix -->.

**Operational rules (enforce these; they are the practical fix):**
1. **Never push commits onto a PR that has an in-flight `shipyard ship` or
   armed auto-merge.** Check `shipyard ship-state list` (shows PR/url/sha) and
   GitHub's auto-merge state first. If a ship is running, let it finish.
2. **Land post-review fixes as a fresh PR off `main`**, not as a push onto the
   already-green PR you just reviewed. (Review comes after green; the green PR
   is exactly when auto-merge fires.)
3. **After any ship, verify the merge actually carried your latest commits.**
   Don't trust "merged" — confirm the merge SHA's tree contains your changes.
   `git fetch origin main` then check a file you changed is present on
   `origin/main` (e.g. `git show origin/main:<path> | grep <marker>`). If
   you cross-check via `gh api repos/<o>/<r>/pulls/<n> --jq .merge_commit_sha`,
   note that the SHA alone does NOT prove your push made it — that field
   returns the PR's squash/merge commit on the base branch and exists for any
   merged PR, including the stale-SHA case. The SHA is only useful if you
   then inspect its tree/diff (`git show <sha>:<path> | grep <marker>` or
   `git show <sha> --stat | grep <expected-file>`). If your commits are
   missing, re-land them as a fresh PR immediately.
4. A degraded/rate-limited `gh pr view ... headRefOid` read can return a stale
   SHA — corroborate branch state with `git ls-remote` / a real `git fetch`
   before concluding the branch moved or was reset.

### Gotcha: a long-lived integration branch drifts from main's whole-tree gates

The hotspot-size guard (`tools/scripts/hotspot_size_guard.json` frozen ceilings)
and the codecov-config gates (`codecov.yml` flags/components mirroring the live
`core/*` tree) are **whole-tree, not diff-scoped** — they assert a property of the
entire checkout, so they fail on *any* push to a branch whose tree violates them,
regardless of what that push changed. A long-lived `develop/*` integration branch
accumulates this kind of drift relative to `main`:

- `main` may *lower* a frozen hotspot ceiling (e.g. after a comment-hygiene
  cleanup) while the integration branch has legitimately *grown* the same file
  (new test targets), so the merged tree exceeds the ceiling.
- The integration branch may *add a whole subsystem* (`core/<new>/`) and its
  upload flag without registering the matching `codecov.yml` component, so the
  flag/component-alignment and "every first-party file maps to a component" tests
  fail.

Either way the integration branch **cannot pass its own pre-push/CI gates**, and
the failure surfaces on the first unrelated PR that tries to land on it (looks
like the PR's fault; it is not). Fix by reconciling the gate config to the
branch's real state **in the landing PR**: raise the hotspot ceiling to the file's
current LOC, and add the missing codecov flag+component (`paths: core/<new>/**`).
A new `core/<module>/` needs TWO entries even on a short-lived branch: the
`codecov.yml` component, and the component's name in a producer's set in
`ci/coverage-surfaces.yaml` (or an explicit `not_applicable` disposition) —
`test_coverage_surface_contract.py` rejects a component no producer claims.
The diff-coverage tiers in `ci/coverage-targets.yaml` want the new path too: a
file no tier claims falls back to the global floor silently, so place it
beside the module it was split from (`core/editor_bridge/**` sits with
`core/view/**`).
It is also a new link-floor module. `PulpLinkFloor.cmake` names a target's
module after its source directory, so giving a target its own `core/<dir>`
adds a module to every closure that reaches it, and every
`pulp_assert_link_floor()` claimant whose tier does not name it fails at
configure. Moving `pulp-editor-bridge` into `core/editor_bridge` did this to
`StepSequencer_CLAP` and `TimelinePluginProof_CLAP` through
`pulp-view -> pulp-view-tooling`; the fix is a debt entry beside the module the
edge comes through, not a wider tier.

A ratchet test that pins consumers in other files only judges a change if its
lane runs on that change. `cmake-vellum-ui-in-tree-real` runs only in the
advisory Vellum SDK consumer lane (it needs a Vellum SDK), so that lane's
`pull_request.paths` include `core/**/CMakeLists.txt` and
`inspect/CMakeLists.txt`, where its pinned consumers live. Widen the paths when
the pin list gains a consumer elsewhere. The same test also compares the
mode's full `ctest -N` set with the default build's, so test registration is a
trigger too: `test/CMakeLists.txt`, `test/cmake/*_tests.cmake`, `test/web-compat/CMakeLists.txt`, `test/fixtures/**`,
`PulpTestSuite.cmake`, `PulpCatch.cmake` and `PulpTestData.cmake`.
`cmake-create-templates-default` joins
the same lane once a Vellum SDK is configured, so its driver and its CLAP host
probe are trigger paths too.

A runner sets `CI=true`, and a plug-in offers no `clap.gui` (and no AU/VST3
view) while `CI`, `PULP_HEADLESS`, `PULP_TEST_MODE` or
`PULP_DISABLE_PLUGIN_EDITOR` is set (`editor_environment.hpp`). A test that
opens an editor in a host probe must clear them for the probe
(`cmake -E env --unset=CI ...`), or it passes locally and fails on every
runner, and a "this plug-in has no editor" check passes for the wrong reason.

Run `tools/scripts/gates.sh <integration-branch>` locally first — the fast gates
are sub-second and catch all of this before a multi-minute ship cycle. Reconciling
config you didn't author trips skill-sync/version-bump (config maps to the `ci`
skill; examples/config-only diffs still need a `Version-Bump: skip` trailer under
a `feat:`/`fix:` title) — expect to add those trailers too.

### Shipyard pin and behaviour notes

#### The pin carries `shipyard review-verdict`

From v0.335.0 the pinned Shipyard has `shipyard review-verdict --pr N [--head
SHA] --json`: exit 0 when an approval names the head or carries to it, 1 when
refused, 2 when unreadable (treat as refused). It reads signers only from the
base's `[auto_merge] reviewer_signers` and never a host's
`reviewer-signers.json`, so an App APPROVE without a `reviewer: <name>` line
naming a listed signer is refused. Before a pin bump, diff `shipyard changelog
regenerate --stdout` under both pins on the same checkout; v0.269.1 and v0.335.0
render byte-identically. `shipyard run --pipeline`, which this skill and
`docs/guides/local-ci.md` still show, exists in neither pin; use `--targets`.

#### The local `mac` lane is opt-in: `shipyard pr` delegates to the required checks

`[targets.mac]` in `.shipyard/config.toml` carries `default = false`, so
`shipyard pr` and `shipyard ship` push, open or find the PR and arm auto-merge,
then print `validation: delegated` (`--json`: `"verdict_owner":
"required-checks"`) without queueing a job or writing ship-state. That is
success, not a wedge: the required GitHub checks decide, and a Pulp PR with no
ship-state is expected. `pulp status`, `shipyard status`, `ship-state
list/show`, `landing` and `doctor` print
`mac: opt-in, not run (GitHub required checks decide)`; "the mac lane never ran"
is therefore not a break to diagnose. Run the local Debug + examples + full-ctest lane only
when you want it: `shipyard pr --target mac`, `shipyard ship --pr <n> --target
mac`, or `shipyard run --targets mac`. It became opt-in on 2026-09-30 (decisions
contract row #9) after failing 64 of 64 runs in a week at about 42 host-hours on
one Mac while PRs merged on the required checks anyway. Example compilation is
advisory now (`example-validation`), until that context is promoted to required.
Shipyard older than 0.242.0 ignores `default` and still runs the lane; upgrade
(`shipyard update`) rather than passing `--skip-target mac`, which exits 2
because `mac` is the only target.

#### Shipyard cannot merge under a merge queue — it errors, and that is expected

`shipyard pr` is still the right way to create a PR: it runs the gates, applies
version bumps, pushes the branch, and opens and tracks the PR. It **cannot land
it**. Confirmed at tag v0.78.0, `src/wait.rs:189`:

```rust
if merge_state.contains("RULESET") || merge_state == "MERGE_QUEUED" {
    return Err(Box::new(UnsupportedScopeError(
        "Rulesets / merge-queue governance isn't supported by
         `shipyard wait pr --state green` yet …")))
}
```

So a ship that reaches the wait/merge step under the `main-merge-queue` ruleset
fails there. **That is not a broken branch and not a Shipyard bug to work
around** — the ruleset (`bypass_actors: []`, `current_user_can_bypass: never`)
is what makes the queue the real merge authority rather than theatre. Do not
admin-merge past it. Enqueue instead:

```bash
ghapp pr merge <n> --repo Generous-Corp/pulp --auto
```

The PR enters the queue once its required contexts are green. Note GitHub uses
the **latest** run for a required context, so a newly-queued re-run makes an
already-green context pending again and delays entry — that resolves itself.

#### `shipyard update` tracks `latest` unless you pin it with `--to`

Downgrade behaviour changed between releases. On v0.70.0, `shipyard update --to
v0.60.0` silently did nothing (`update_available: false`, exit 0). On v0.307.0,
`shipyard update --to v0.301.0` really did install v0.301.0; that downgrade was
the stopgap that restored the fleet on 2026-10-12. Read `shipyard --version`
after every `--to` rather than trusting the exit code.

Two consequences:

- **A bare `shipyard update` tracks `latest`, not the pin.** Run it on a fleet
  machine and that machine leaves the pin permanently — `latest` ran 7 minors
  ahead of the pin on 2026-07-16 (pin v0.70.0, latest v0.77.1). It is then
  running a Shipyard that was never validated against Pulp's CI matrix and
  that disagrees with the version every workflow installs through
  `tools/install-shipyard.sh`. Always `--to` the pin.
- **Coming back to the pin needs `tools/install-shipyard.sh`**, which installs
  the pinned version unconditionally (via the upstream, checksum-verifying
  `install.sh`). Older Shipyard releases ignore a downgrade through
  `shipyard update --to`, so on an unknown version use the installer rather
  than relying on `update` to converge.

Never trust either path's exit code alone — re-read `shipyard --version`.

#### Fleet Macs: tartci keeps Shipyard current, not a Pulp script

The fleet runs Shipyard's latest release, not the pin (the pin in
`tools/shipyard.toml` is what `install-shipyard.sh` and the workflows install).
tartci's watchdog owns host updates: `tartci fleet-macos tool-freshness` reads
installed vs latest release, applies `shipyard update --to <tag>
--refresh-daemon` once a release is 30 minutes old, verifies the re-read
version, logs `tool_deployed` events, and reports STALE in `tartci pool status`
and `tartci doctor fleet`. Per-host opt-out: `auto_apply = false` under
`[tools.shipyard]` in `~/.config/tartci/tool-freshness.toml`. A Pulp-side
pin converger existed and was removed: its pin lagged
the fleet by ~78 releases, so installing it would have downgraded every host.

Pin bumps go through `python3 tools/toolchain/deps.py update shipyard --to
vX.Y.Z` (or `generate.py --shipyard vX.Y.Z`), not a hand edit and not
`shipyard pin bump`. The authority is `[shipyard]` in
`tools/toolchain/manifest.toml`: the tag, the repository and the sha256 of
every release asset, taken from the release's `checksums.sha256`.
`tools/shipyard.toml` and `tools/toolchain/shipyard.sha256` are generated from
it, so `shipyard pin bump`, which edits `tools/shipyard.toml` alone, fails the
`toolchain-test_generate-selftest` drift test until it calls the generator.
The upstream installer verifies no digest; `install-shipyard.sh` refuses a
downloaded asset whose sha256 differs from the pin, and an `install.sh` that
differs from its pinned `installer_sha256`, before anything runs. If the
installed binary still turns out different, it restores the previous one.

- **Pinned at v0.68.0+: a killed `shipyard pr`/`ship` worker no longer wedges
  the PR.** Before v0.68.0, a worker that died (crash, `kill`, launching a
  second `shipyard pr` for the same PR) left its job stuck `running` in the
  durable queue, and every later same-PR ship was refused with
  `SamePrShipRunning` — recoverable only by hand-editing `queue.json`. At this
  pin the queue auto-reaps a dead-worker job (heartbeat stale >180s) at
  ship-submit time and on each drain pass. So if a same-PR ship is refused as
  "already running" and nothing is actually live, just **retry after ~180s**.
  Still: never run two `shipyard pr` for the same PR concurrently.
- **Installing/upgrading Shipyard on macOS uses the GitHub API**, which is
  rate-limited at 60/hr unauthenticated. A "No binary found for
  shipyard-macos-arm64" error from `install.sh` / `shipyard update` is almost
  always that rate limit, not a missing asset — re-run with `GITHUB_TOKEN` set
  (`./tools/install-shipyard.sh` runs in an authenticated context).

- **Release SDKs are expected to include desktop WebView symbols**
  (pulp #695). `.github/workflows/release-cli.yml` now configures the
  release build with `-DPULP_BUILD_WEBVIEW=ON`, installs Linux's
  `libgtk-3-dev` + `libwebkit2gtk-4.1-dev`, and verifies the staged
  `pulp-view-core` archive still contains `WebViewPanel` and
  `make_webview_embedded_resource_fetcher`. If you touch the release
  workflow or `tools/scripts/release-cli-local.sh`, preserve that
  contract or WebView-using downstream SDK consumers will link-fail.
- **Release bodies are composed in `release-cli.yml`.** The release job
  runs `tools/scripts/compose_release_notes.py` for grouped Highlights and
  calls GitHub's generated-notes API for the native "What's Changed" /
  "Full Changelog" block before the Install section. `CHANGELOG.md`
  remains Shipyard-owned via `shipyard changelog regenerate`; do not route
  the Release body back through the deleted in-tree changelog generator.
- **Phase 8 CLI flip ships two CLI binaries.** Release CLI jobs must
  preserve Rust `pulp` as the user-facing binary and C++ `pulp-cpp`
  as the fallthrough delegate in the same archive. Smoke both names:
  `pulp version --json` for the Rust path, and at least one C++-owned
  command through `PULP_RS_CPP_BINARY=/path/to/pulp-cpp pulp ...` or a
  direct `pulp-cpp ...` invocation. Do not resurrect `pulp-rs` as the
  shipped binary name.
- **macOS binary is signed + notarized** (Shipyard v0.29.0). On
  macOS 26.3+ XProtect skips the deep scan for notarized binaries,
  cutting `shipyard pr` cold-start ~4-5x (from ~5-6s to ~1-1.5s).
  No pulp-side action; transparent.
- **Format baseline diff is a plugin-only gate.** Preserve
  `-DPULP_ENABLE_GPU=OFF` in `.github/workflows/format-baseline-diff.yml`:
  the self-hosted macOS runner may not have the pinned Skia archive, and this
  workflow only needs the PulpEffect AU/VST3/CLAP bundles, not GPU examples
  such as `pulp-design-tool`.
- **Build-and-Test workflow_dispatch is Shipyard PR validation.** Preserve
  `-DPULP_ENABLE_GPU=OFF -DPULP_BUILD_EXAMPLES=OFF` on the
  workflow_dispatch configure path in `.github/workflows/build.yml`: the local
  self-hosted macOS runner may not have the pinned Skia archive, and no-GPU
  dispatches must not link example bundles that require the GPU plugin view
  host. Pull-request validation also disables example bundles, while nightly /
  release workflows own full example/product and GPU coverage.
  When adding optional shell arguments in `build.yml` (for example macOS-only
  `-G Ninja`), use bash arrays and expand them as `"${args[@]}"`; scalar
  `$args` trips actionlint/shellcheck word-splitting checks.
  Shipyard's `workflow_dispatch` payload has no `pull_request.base.sha`, so its
  shallow build checkout must fetch `origin/main` before CTest runs the
  fail-closed agent-capability history gate. Do not remove that focused fetch
  unless the dispatch contract starts supplying an exact protected-base SHA.
- **Heartbeat line during long validation** (Shipyard v0.29.0). A
  20-minute lane now prints periodic progress instead of leaving a
  silent terminal. Helpful when watching `shipyard ship` interactively.
- **Backend errors are surfaced under the summary table** (Shipyard
  v0.28.0). A bare `ubuntu     error     ssh    12s` row used to
  give zero diagnostic signal — the captured stderr tail (bundle
  upload failure, remote `cmake` apply failure, SSH transport
  error, etc.) now prints below the table. Closes pulp #665's
  diagnosis-blind-spot complaint.
- **Worktree-local `.shipyard.local/` falls back to the primary
  checkout** (Shipyard v0.27.2). Pulp uses worktrees heavily for
  parallel agent work; without this every new worktree had to
  manually `cp .shipyard.local/config.toml` from the primary repo
  before `shipyard pr` could see the SSH host config. Now it
  inherits automatically.
- **Ship preflight runs BEFORE `gh pr create`** (Shipyard v0.27.1).
  Earlier the PR was opened first and ship aborted on unreachable
  SSH backend, leaving stranded PRs with no validation (the
  Apr 22 pattern that left several pulp PRs mid-flight). Now an
  unreachable target fails fast and the PR is never opened.
- **Daemon tunnel supervisor** (Shipyard v0.27.0). Tailscale Funnel
  transients no longer kill the daemon — the supervisor restarts
  the funnel on backoff. Periodic reconcile loop runs independently
  of per-PR polls. Both apply to the macOS GUI's webhook delivery.
- **Long-running daemons keep accepting fresh subscribers** (Shipyard
  v0.26.0). The subscribe-replay path now uses blocking `put()`
  instead of `put_nowait()`, so once the replay ring grows past 64
  events the daemon no longer silently stops handing new IPC clients
  their initial snapshot. This was the root cause of the macOS GUI
  falling back to "polling" mode and showing no active PRs after
  enough ship-state churn.
- **Daemon/CLI drift is now diagnosable over IPC** (Shipyard v0.26.0).
  IPC protocol is bumped to 2, daemon hello/status frames advertise
  the daemon's own `shipyard_version`, and `shipyard doctor` flags a
  daemon-vs-CLI version mismatch explicitly instead of leaving stale
  subscribers to fail mysteriously.
- **Auto-PR titles and bodies use the feature commit** (Shipyard v0.24.0 /
  Shipyard #151). The orchestrator walks past the mechanical
  `chore: bump versions` commit when composing the title/body, and scrubs
  the `Automated by shipyard pr.` tool-branding text. Pulp PR #624 was the
  canonical repro before the fix. Previously the auto-PR pointed at the
  bump commit — generic and uninformative. Shipped PRs now read as
  first-party.
- **`Version-Bump:` trailers are authoritative, not ceiling-raising**
  (Shipyard v0.25.0 / Shipyard #152). An author-declared
  `Version-Bump: <surface>=patch reason="..."` is no longer silently
  raised to `minor` when the conventional-commit heuristic on other
  subjects classifies the diff as `minor`. This matches the pulp-side
  behaviour in `tools/scripts/version_bump_check.py` at this pin.
- **`shipyard ship-state list` is served from the daemon via IPC** when
  `shipyard daemon` is running (Shipyard v0.25.0 / Shipyard #154). The
  PyInstaller cold-start (~5-6s) is bypassed. Callers that tight-loop
  over ship-state — the macOS GUI polls every 7s; `pulp pr` preflight
  calls it indirectly — see a meaningful CPU saving. Nothing to do at
  the pulp side; it's transparent.

### SSH preflight (v0.20.0+ / Shipyard #106)

Exit codes are distinct:

| Exit | Meaning |
|------|---------|
| 0 | Success |
| 1 | Validation failed |
| 2 | Configuration error |
| 3 | Backend unreachable (new; surfaces within 10s with classified reason) |

The unreachable-backend error names the failure class (auth / host_key /
network / timeout / configuration / unknown) and prints the last ssh stderr.

Flags:

- `--skip-target NAME` — **DELIBERATE** lane skip (no probe runs). Use when
  you know a target is irrelevant for this PR.
- `--allow-unreachable-targets` — proceed despite an unreachable backend.
  Prints a loud `⚠︎ VALIDATION GAP: <target> skipped` banner. Use only when
  you genuinely cannot reach a backend and accept the validation gap.

Automation (crons, agents) should branch on exit code 3 specifically rather
than parsing error strings.

## Tool selection: Shipyard (primary)

**Shipyard is Pulp's primary CI tool.** All merges, validations, and
ship cycles should use Shipyard. `local_ci.py` remains in the repo as
a fallback but is scheduled for removal after a 2-week observation
period (see Generous-Corp/pulp#120).

### One admission writer: the m3 steward tick

Pulp PRs enter the native merge queue through one writer: a launchd job on m3
that runs `shipyard runner steward --repo Generous-Corp/pulp --base main
--arm-unqueued --apply` every five minutes from a config-only sparse clone in
`~/.local/share/shipyard-steward/`. It enqueues a PR only when its current head
carries an allowlisted exact-head APPROVE and the required checks are green;
Shipyard re-reads the approval immediately before each enqueue and fails
closed. Each pass appends `enqueued=N waiting_approval=M` to
`~/Library/Logs/shipyard-steward-tick/summary.log`.

- Do not arm or enqueue by hand while the tick runs; post a verdict and let the
  next pass admit it.
- `.github/workflows/shipyard-merge-steward.yml` is a read-only diagnostic (no
  `apply` input). Use it to see what the steward would do, never to admit.
- A long apply pass holds the steward state lock that tartci's gate-VM
  admission also takes, so a slow Shipyard starves gate VMs. Keep the tick on a
  Shipyard with lazy hydration and the approval-first pre-filter.

### Why your macOS leg routed to `[github-hosted]`, and why re-running did not fix it

**Historical incident only.** This section describes the pre-event-class
busy-count overflow implementation. Live required-gate overflow is now
`local-only`; do not use the thresholds, M1-only labels, or dispatch pacing
below to reason about the current M1/M3/M5 JIT pool.

Two independent traps, found across three days and roughly six mis-routed
required legs on 2026-08-18. Together they are the whole story.

**1. `gh run rerun --failed` freezes the routing decision.** `build.yml` computes
routing in a `resolve-provider` job and bakes the answer into the downstream job
*name* (`macOS (ARM64) [local]` vs `[github-hosted]`). `--failed` re-runs only
**failed** jobs — and `resolve-provider` **succeeded**, so it is carried forward
and every retry re-uses the *original* dispatch's decision, however stale.

Verified: on one run's attempt 3, `resolve-provider` showed `2026-08-17` while
the macOS job showed `2026-08-18`. Same PR, same head, same host state; the only
variable was the re-run mode, and it produced opposite labels.

> **To change routing, use a full `ghapp run rerun <id>` — never `--failed`.**
> It re-executes `resolve-provider` against current conditions. It does not move
> the head, so head-exact Shipyard receipts survive. It costs re-running green
> advisory lanes, which is nothing next to a leg that never executes.

A run that is still `queued` refuses a re-run (`This workflow is already
running`) — cancel it first; cancelling does not move the head either.

**2. Every intuitive capacity check reads the wrong thing.**
`_count_busy_local_mac_runners()` counts **other `in_progress` "Build and Test"
runs whose macOS job is RIGHT NOW `in_progress` with the local self-hosted label**.
Overflow fires at `PULP_LOCAL_MAC_OVERFLOW_THRESHOLD` (3). Queued runs,
not-yet-registered jobs, and completed jobs are deliberately excluded — that
exclusion is scar tissue from an older pessimistic fallback that starved the
local runners during deep queues.

| what people reach for | why it is wrong |
| --- | --- |
| `tart list` VM count | measures the machine, not in-flight GitHub jobs |
| load average | **never a routing input**; affects duration only |
| org runner-group `busy` | wrong scope, and ephemeral runners are invisible while idle |

**All three measure the host. The selector measures in-flight jobs** — and
host-level signals cannot see merge-queue work at all, which is usually what is
holding the slots.

The probe that actually predicts routing:

```sh
for r in $(ghapp api "repos/OWNER/REPO/actions/runs?status=in_progress&per_page=100" \
      --jq '[.workflow_runs[]|select(.name=="Build and Test")|.id]|.[]'); do
  ghapp api "repos/OWNER/REPO/actions/runs/$r/jobs" \
    --jq '[.jobs[]|select((.name|test("macOS \\(ARM64\\)")) and .status=="in_progress")|.labels|join(",")]|first // empty'
done | grep -c self-hosted
```

Dispatch only when it reads **< 3**.

**Two consequences that bite in practice:**

- **Merge-queue runs consume the same budget.** They are "Build and Test" runs
  with local macOS legs, so a working queue holds slots and starves PR
  dispatches — often leaving only ~1 of 3 available.
- **Serial dispatch self-defeats.** Dispatching PR B right after PR A's leg
  *starts* guarantees B sees a higher count than A did. Wait for A's leg to
  **finish**, not to start. Two PRs three minutes apart routed oppositely for
  exactly this reason: A's leg started 11 seconds before B's resolver ran.

**The probe is read at the wrong moment by default.** The counter above is
correct; the *timing* is not. `resolve-provider` does not run at dispatch — it
runs roughly **two minutes later** and reads the counter then. Anything claiming
a slot in that gap changes the answer, including a dispatch you made moments
earlier:

```
[7679] BUSY=1  -- dispatched      23:38:03Z
[7679] resolver_started=          23:40:07Z   ->  [github-hosted]
```

One slot busy at dispatch; three by the time the resolver counted, because our
own previous dispatch had just gone `in_progress` and a merge-queue run started.
**The dispatch was starved by its own predecessor.** A threshold with no
headroom fails *intermittently* — it works whenever the gap happens to be quiet
— and intermittent failure gets misfiled as flakiness.

1. **Dispatch at `BUSY <= 1`, not `< 3`.** Headroom for one arrival during the lag.
2. **After dispatching, wait until that leg reports `in_progress` before probing
   again.** Until it does, the slot it will consume is invisible. This is what
   makes sequential dispatch safe; the threshold alone does not.

**The hosted lane fails *before* a test, not at one.** Legs routed
`[github-hosted]` run to completion (90-105 min) and fail on exactly one item out
of ~20,000: `cmake-control-sdk-consumer` — a **compile** failure, not a timeout
or assertion. That is what makes it deterministic rather than flaky, and it has
two consequences:

- **A PR routed hosted cannot pass the required gate at any duration.** Waiting,
  re-running, or catching a quiet window changes nothing. Local routing is not an
  optimisation; it is the only path to green.
- **The failure is independent of the diff.** When unrelated changes fail
  identically on one lane and pass on another, the lane is the variable. The
  cleanest evidence is a single PR whose **same commit failed hosted and passed
  local in 72 minutes** — one head, two lanes, opposite verdicts, diff removed as
  a variable entirely.

**Corollary for triage: hosted never cancelled anything.** It ran every leg and
returned a real verdict; the cancellations in that investigation were all
self-inflicted. "The hosted queue kills our jobs" is the wrong story and sends
the next person hunting a phantom. The true one is "hosted runs our jobs and
fails one specific compile, and `--failed` re-runs kept us routed there."

### Verify through the real harness, not a lookalike — five instances in one week

Every hard bug in this section shares one shape: **a check that passes against
something resembling the real artifact, and fails against the artifact.** It is
worth stating on its own because it is the cheapest to prevent and the most
expensive to diagnose.

| what was verified | what actually runs | result |
| --- | --- | --- |
| a hand-written inline JSON schema | the committed schema file (has `$schema`) | CLI rejected it; a live recovery job died |
| `rerun` observed twice re-routing | `rerun --failed`, which skips the resolver | ~6 legs mis-routed over 3 days |
| `tart list` VM count, host load | `resolve-provider`'s in-flight-legs counter | dispatch strategy built on the wrong variable |
| the busy counter read **at dispatch** | the resolver reads it **~2 min later** | a dispatch starved by its own predecessor |
| `bash test/foo.sh` run directly | `ctest -R foo` with CMake's registered path | script never executed: `0.00 sec`, `No such file or directory` |

The last one is the sharpest, because the test existed *specifically* to prove a
mechanism was genuinely enforced rather than merely configured — and it was
merely configured. A wrong `${CMAKE_CURRENT_SOURCE_DIR}/../` (the file is
`include()`d, so the variable is the *including* scope, not the file's own
directory) made ctest invoke a path that did not exist. It reports as `Failed`,
not `Timeout`, and takes `0.00 sec`.

**Why the pattern is seductive: the stand-in always passes.** That is what makes
"I verified it" feel true. A direct `bash test/foo.sh` run, a hand-written
schema, an observed `rerun` — each behaves exactly as hoped, which is precisely
why it never prompts a second look. The lookalike does not fail and then get
ignored; it succeeds and closes the question.

**So prefer a guard that makes the real artifact refuse, over a check that
confirms the stand-in.** The strongest fix found this week was not a better
test — it was a **configure-time `EXISTS` assertion** on the path a test is
registered with. A wrong path was previously invisible until run time, where it
surfaces as `***Failed 0.00 sec`, which reads like the test ran and disagreed.
The guard converts a silent run-time lie into a loud configure-time `FATAL_ERROR`.

Generalised: when something is *registered* now and *executed* later — a test
path, a runner label, a routing decision, a cached gate result — assert its
validity at registration time. Otherwise the gap between the two is where a
lookalike gets to vouch for the real thing.

**And the gap is invisible in the artifact you are looking at.** `add_test(...)`
looks complete on the line where it is written. `rerun --failed` looks like a
re-run. Nothing on the surface of either says "something else consumes this
later, and nobody re-checks it then" — so the question *is this still true at
consumption time?* never occurs to you unless you already know the answer.

That is why a guard beats discipline here. Being careful does not help, because
carefulness is applied to the thing in front of you and the defect is in a
relationship you cannot see. A configure-time assertion asks the question on
your behalf, at the one moment when the answer is cheap.

A useful tell: **any two-phase mechanism where phase one succeeds and phase two
consumes its output is a candidate.** `resolve-provider` → the build job.
`add_test` → `ctest`. A receipt → a publish step. If phase two never re-validates
what phase one handed it, a stale or wrong value survives every retry, and the
retry is precisely when someone will be relying on it.

**The rules that fall out:**

- **Run a new test through its real runner before claiming it passes.** `ctest -R
  <name>`, not the script directly. A registration bug is invisible to the
  script and fatal in CI.
- **`0.00 sec` plus `Failed` means it never ran.** Read that as a registration or
  path fault, never as a behavioural failure — and never as contention.
- **A green result in a simplified mode proves only what that mode exercises.**
  Script-mode arithmetic passing says nothing about whether CMake applied the
  property to a registered test. Say which half is proven.
- **When a remedy stops working, re-verify the remedy** rather than adding
  conditions around it.

**Two conditions, not one — they answer different questions.** This distinction
took a week to separate and is the single most useful thing here:

| condition | answers | why |
| --- | --- | --- |
| `BUSY <= 1` | **routing** — local or hosted | `resolve-provider` counts in-flight local legs; load is not an input |
| host `load` low | **passing** — whether a timing-sensitive test survives | timeouts fire under contention *after* routing is decided |

**Load does not affect where a job runs; it affects whether a job already in the
right place can pass.** Both prior conclusions stand — routing really is
load-independent — and that turns out to be only half the picture. Check both
before dispatching anything whose subject matter is itself timing-sensitive.

**Several test families are contention-sensitive, not just one.** Under a loaded
host, observed failures include `test_control_broker_daemon.cpp` waits (fixed by
deadline-bounding), the coverage FDN oracle, and `rack-acid-preflight` /
`rack-acid-runtime-gate` (both `Timeout`, `rack safety`). Before blaming a diff,
check whether the failure is a **timeout** and whether the host was loaded — a
timeout under contention on a test the diff does not touch is a lane/host
symptom, not a regression.

**A timeout ceiling equal to its enclosing budget is worse than no ceiling.** A
test clamped at the lane's own `job_timeout` can never fire first — the job is
killed at the same instant, and the run reports `cancelled` with **no failing
test named**. That inverts the purpose of the budget: finite per-test budgets
exist so a hung test *identifies itself* rather than taking the lane down
anonymously, and a ceiling at the job cap converts precisely those cases into
unattributed cancellations, which are the most expensive kind to diagnose.

Bound a per-test ceiling **strictly inside** the enclosing budget — here 3600s
against a 7200s `job_timeout` — and assert the inequality in a test so nobody
can raise it back silently. The general form: whenever a limit nests inside
another limit, the inner one must be able to fire first, or its diagnostics are
unreachable by construction.

**Prefer exact-value assertions over shape assertions in config code.** A
two-line `set(... CACHE STRING ...)` docstring reads as ordinary formatting and
silently folded a cache variable into a list
(`3600;CACHE;STRING;Hard upper bound…`). A test checking "is it a number" would
have passed; one comparing the exact expected string caught it immediately.
Config-language defects are usually invisible as defects, which is exactly when
a stricter-than-necessary assertion earns its keep.

**Diagnostic order.** A cancelled native macOS leg fails the direct required
`macos` context and is indistinguishable from a real test failure at PR level,
so read the job log and conclusion. A red bootstrap context instead means
routing or classification failed closed. And when a remedy stops working,
re-verify the remedy still does what it did when you first observed it, rather
than adding conditions around it: "re-running re-routes" was observed twice,
generalised, then applied through `--failed` where it silently does not hold.

**The authority for "why did CI route this way" is the workflow file, not the
API.** The API shows outcomes; the workflow states the rule.

**Prefer Shipyard for GitHub work — it dodges the personal `gh` rate
limit.** Shipyard authenticates with its own **GitHub App token**
(higher rate budget), so PR-create / check-watching / merge aren't bound
by the developer's personal 5,000/hr `gh` budget — which is *shared*
across interactive `gh`, Shipyard, and every self-hosted runner
authenticating as the same user. Operational rules:

- **`gh` "The token in keyring is invalid" / `gh auth status` failing /
  `gh api` 403 "rate limit exceeded" is almost always a rate-limit FALSE
  POSITIVE, not a broken token.** `gh auth status` validates by calling
  the API; a rate-limited 403 gets mislabeled as an invalid token. Do
  **not** `gh auth refresh` — it wastes a round-trip and fixes nothing.
  First run `gh api rate_limit --jq .resources`. High `core.remaining`
  (e.g. 4900/5000) *with* a 403 ⇒ the **secondary/abuse limit** (fires on
  bursts / concurrent / expensive calls like `gh api .../git/trees/
  ...?recursive=1`), which clears in ~1–5 min; a low `core.remaining` ⇒
  the primary limit, resets at the top of the hour.
- **`git push`/clone over HTTPS use a separate budget** and keep working
  when `gh api` 403s — so push branches with `git`, then let `shipyard
  pr` open the PR via its App token.
- **`shipyard pr`'s local target-reachability probe still shells out to
  local `gh auth status`,** so a rate-limited probe prints "Target 'mac'
  (cloud) is unreachable / gh auth status failed". Push past it with
  `--allow-unreachable-targets` (the required GitHub-Actions `macos` gate
  still guards the merge). Do **not** `--skip-target mac` to dodge it —
  `mac` is the only validation target, so skipping leaves none ("No
  targets remain after --skip-target filtering").
- Reduce burst: `git clone --depth 1` instead of recursive tree-API
  dumps; space `gh` calls; never tight-loop `gh` (back off / schedule).
- The local Shipyard CMake profile must resolve Python through
  `tools/ci/find_python311.py` and pass the result as
  `Python3_EXECUTABLE`. Apple's command-line tools still expose Python 3.9,
  which can configure most of Pulp but cannot run the `tomllib`-based decisions
  contract tests; allowing CMake to pick it produces a two-test false red after
  the entire Debug build has completed.

```bash
# Primary: Shipyard
shipyard run                              # validate current branch
python3 tools/scripts/shipyard_pr_watchdog.py  # create, track, validate, and merge on green; one safe stall restart
shipyard ship --resume                    # pick up an interrupted ship (v0.3.0+)
shipyard ship --no-resume                 # discard stale state, start fresh
shipyard ship-state list                  # in-flight ships (title, url, sha)
shipyard ship-state show <pr>             # full state for one PR
shipyard ship-state discard <pr>          # archive stale state
shipyard cleanup --ship-state --apply     # prune closed-PR + aged state
shipyard run --targets windows --smoke    # fast Windows-only check
shipyard run --resume-from test           # skip configure+build, run tests only
shipyard cloud run build <branch>         # dispatch the GHA build workflow
shipyard rescue <PR>                      # recover a wedged PR by redispatching queued runs (a workflow_dispatch on the branch tip, not the merge ref)
shipyard rescue <PR> --rerun-failed       # v0.67.0+: also re-dispatches FAILED/timed-out runs (not just cancelled) as branch-tip workflow_dispatch replacements, not reruns; for a required pull_request run prefer `ghapp run rerun <run> --failed`. With --to omitted it RE-RESOLVES the provider local-first (overflow-aware) instead of forcing github-hosted. This moves a saturated/timed-out macOS leg to a real local runner. Pass --to <provider> to force.
shipyard rescue <PR> --rerun-failed --to local   # force a re-run onto the local runner
shipyard ship --pr N --base main --adopt-head     # recover "ship state SHA drift" after a force-push (Shipyard #346): adopt the current branch head + re-validate, instead of re-shipping from scratch
shipyard runner watch --kill-hung-workers # host-side prevention daemon for self-hosted runners
shipyard update --check --json            # installed vs latest Shipyard drift report
shipyard update                           # apply latest stable Shipyard

# Target management
shipyard targets                          # list targets with reachability
shipyard targets test windows             # probe a single target

# Config inspection
shipyard config show                      # effective merged config
shipyard config profiles                  # list profiles + active

# Fallback only (if Shipyard is broken or unavailable):
python3 tools/local-ci/local_ci.py run
python3 tools/local-ci/local_ci.py ship
```

### Resuming an interrupted ship (v0.3.0+)

If a ship was interrupted (laptop closed, session ended, OS restart),
run `shipyard ship` again — it auto-resumes from a per-PR state file
at `<state_dir>/ship/<pr>.json` without re-dispatching. Shipyard
refuses to resume if the PR head SHA or merge policy changed since
the state was written; re-run with `--no-resume` to discard and ship
fresh.

`shipyard ship-state list` is the self-describing inventory (PR,
title, URL, tip commit subject, dispatched-run IDs). Come back to
a week-old laptop state and still know what you were shipping.

### Fast test iteration on SSH targets

`--resume-from` now works on SSH and SSH-Windows targets. Shipyard
probes the remote for a marker file proving the previous stage
passed for the exact SHA. If found, earlier stages are skipped:

```bash
# After a full build passes, iterate on test failures only:
shipyard run --targets windows --resume-from test   # ~2 min vs 15 min

# Resume from build (skip setup + configure):
shipyard run --resume-from build
```

### Linux self-hosted routing (opt-in) and Windows x64 authority

`workflow_dispatch` retains the existing five-label
`PULP_LOCAL_LINUX_RUNS_ON_JSON` operator selector and the repository-scoped
Proxmox pool. The protected trusted and PR-safe provider roles are installed
separately, but this provider-only change does not consume their labels from
`build.yml` or merge-group routing. Protected automatic events therefore remain
GitHub-hosted until a later workflow-routing change explicitly opts in.

Do not set a protected automatic selector as part of provider installation.
When a later routing change is reviewed, it must use the role-specific sixth
label and exact restricted group described in `docs/guides/local-ci.md`; the
five-label generic selector is not a trust boundary. A successfully assigned
self-hosted job has no live capacity fallback.

Set the `run_windows=false` dispatch input for a trusted Linux-only Mac Pro
proof during hosted saturation. Its default remains true so ordinary manual
dispatches preserve the authoritative hosted Windows leg; automatic events do
not read this input.

The shared build step uses a literal `--parallel 4`: omitting it makes the
Makefile-based Mac Pro VMs compile serially, while a bare `--parallel` is
unbounded. Four fills each VM's assigned cores and remains a bounded share on
the larger self-hosted macOS machines.

Windows is intentionally different. The advisory `Windows (x64)` functional leg
runs on a dispatch, on the self-hosted Windows x64 lane, or on GitHub-hosted
`windows-2022` when opted in; the separate build-only MSVC release-path gate
tracks `windows-latest`. The local QEMU Windows pool is Windows ARM64
(`qemu-system-aarch64`): it can maybe smoke x64 via Windows-on-ARM translation,
but it is not the Intel/x64 lane.
Do not wire `PULP_LOCAL_WINDOWS_RUNS_ON_JSON` into the Build-and-Test
Windows x64 matrix leg; use a separate/dedicated label for any local Windows
ARM64 smoke. The x64 leg's self-hosted lane is `PULP_LOCAL_WINDOWS_X64_RUNS_ON_JSON`.

### macOS runner routing (current)

As of 2026-05-20, Namespace macOS routing is disabled for cost control.
The required macOS PR and merge-group gates run through the M1/M3/M5
event-class-v2 Tart JIT pool via `PULP_LOCAL_MACOS_RUNS_ON_JSON`; see the
current-truth section at the top for labels, priorities, and proof. Shipyard's
`mac` target must stay `backend = "local"`; do not flip it to `cloud` unless
the operator is explicitly re-enabling Namespace. Each CI job runs in a
throwaway clone of the `pulp-build-runner` golden and then destroys the VM.
The sibling tartci repo owns the production provider; Pulp's
`tools/ci/tart-runner.sh` and launchd template are compatibility/rollout
surfaces, not evidence of current host participation. Full guide: the
`tart-ci` skill.

Linux and Windows CI legs default to GitHub-hosted runners.

### SSH `ubuntu` / `windows` targets are opt-in, per machine

`.shipyard/config.toml` declares exactly one target: **`mac`**. The SSH
`ubuntu` / `windows` targets are not declared there.

They used to be — with `host` deferred to the gitignored
`.shipyard.local/config.toml`. No machine in the fleet ever had that file
populated (checked 2026-07-08 across studio / m1 / m5 / mini), and Shipyard
preflights every *declared* target, so every `shipyard run` and `shipyard pr`
on every box hit:

```
Target 'ubuntu' (ssh) is unreachable.
  Failure category: configuration
  Last error: target has no host configured
```

...an exit-3 papered over with `--skip-target ubuntu --skip-target windows`.
**That flag pair is no longer needed.** The targets now live where their hosts
live.

To opt one machine into a local SSH lane, uncomment the block in
`.shipyard.local/config.toml` (template:
`.shipyard.local/config.toml.example`) and fill in `host` + `repo_path`. The
gitignored overlay can **declare a target outright**, not merely supply its
host — verified against Shipyard v0.70.0. The per-target validation recipes
(`[validation.default.overrides.windows]` etc.) stay version-controlled in
`.shipyard/config.toml` and apply the moment the target exists.

Check what a machine will actually probe:

```bash
shipyard targets list        # reachability per declared target
shipyard targets test ubuntu # probe one
```

**Do not reach for `[profiles.*]` to solve this.** A profile's `targets` list
does **not** gate preflight in Shipyard v0.70.0 — `shipyard config use local`
writes `profile = "local"` into the tracked config and Shipyard still probes
every declared target. (m5's local overlay defines `local` / `normal` / `full`
profiles for exactly this purpose; they have no effect on preflight.) Only
*declaring* a target matters.

If a PR's macOS check is queued, verify queue age, enabled host supervisors,
lease/VM state, repository-visible registration, and exact assignment before
taking action. A runner census by itself is inconclusive for the JIT pool.

Do not rerun or empty-commit just to "unstick" a queued macOS job. Rebase
only when the branch needs current `main` fixes, and cancel stale
pre-cutover Namespace runs instead of rerunning them.

The required PR lane must not let a single flaky or environment-specific
macOS test wedge unrelated PRs behind the serialized local runner pool. If
current `main` has known macOS-only failures, quarantine the exact test names
with a macOS-only `ctest --exclude-regex` in `build.yml`, keep Linux/Windows
coverage intact, and open/follow a targeted fix. Do not hide failures that
reproduce cross-platform or that are caused by the branch being shipped.

**Real-time-thread teardown hangs need `RUN_SERIAL`, not an exclude or a
capacity-shaped `PROCESSORS` assumption.** A test that opens the real CoreAudio
device (anything constructing a `StandaloneApp` and calling `start()`, or using
`AudioSystem::create_device()` + `start()`) tears it down via
`AudioOutputUnitStop` / `AudioUnitUninitialize`, which **block until the
real-time I/O thread observes the request**. Under a saturated full-suite run
that RT thread is CPU-starved, so teardown hangs to the 120s timeout — a flake
that reproduces **only** in the full run, never in isolation or any concurrent
subset (so don't waste time bisecting subsets). Fix it at the scheduler:
`pulp_add_test_suite(... PROPERTIES RUN_SERIAL TRUE)` makes CTest run the suite
alone at every dynamically granted width. Retain an existing `PROCESSORS 8` as
its scheduling weight, but do not mistake that historical value for isolation
or add it to unrelated tests. Prefer this over an exclude — it keeps the test
enabled everywhere. (Adding a shared `RESOURCE_LOCK` does NOT fix it:
serializing the audio tests among themselves still leaves unrelated tests
starving the RT thread.)
starving the RT thread.)

**Scheduling classes live in ONE module: `tools/scripts/ctest_scheduling_policy.py`.**
Weighted `PROCESSORS 8` suites, serial-first tests (`RUN_SERIAL` plus a COST
above every other test, so they run alone at the START while every slot is
free), `browser`-locked Chrome tests, and long tests that carry a `COST` and at
most four slots are listed there. Two checks import
it: `test_ci_throughput_workflows.py` reads the manifests' source (runs in
`workflow-lint`, which is not yet a required check, so a PR can merge with it red),
and `ctest-scheduling-contract` reads a configured build on the gate. Change a
test's `PROCESSORS` / `RUN_SERIAL` / lock / `COST` by moving its name between
classes in that module, never by editing only one check's expectations. Before
landing a scheduling change, look at `workflow-lint` on the PR as well as the
required contexts. A full-width reservation (`PROCESSORS` >= ctest `-j`, or
`RUN_SERIAL`) can only start when every slot is free: without the top COST it
waits for the parallel phase to drain and runs alone at the end. Keep isolation
where the evidence needs it (the real-browser suite failed 4 of 20 merge groups
when co-scheduled) and move it to the front with COST rather than removing it.

The required `macos` context comes directly from the native macOS matrix child
on pull-request, Shipyard workflow-dispatch, and merge-group runs. It therefore
becomes terminal as soon as the owned macOS leg does, without waiting for the
combined matrix or polling the jobs API. A small event-specific bootstrap owns
the same name only when routing/classification fails closed or classification
proves the native build is unnecessary; inactive bootstrap jobs use an
`-unused` name so they cannot satisfy or collide with the required context.
Advisory Linux/Windows work may continue without delaying queue admission.

**Flaky required-leg wedge + the rerun lock (recovery).** Even when the direct
`macos` job reports its failure promptly, a *flaky* failure on the required leg wedges
auto-merge: the PR sits `mergeStateStatus: BLOCKED`, and `ghapp run rerun <run>
--failed` refuses with **"cannot be rerun; This workflow is already running"**
for as long as an advisory leg (Windows x64 / Coverage) keeps the run
`in_progress`. So a slow advisory leg blocks the re-run of the flaky required
leg. First confirm it's a flake, not the branch: the required `[local]` leg's
log is NOT in the GHA store (`run view --job <id> --log` returns 0 lines), so
read a GitHub-hosted sanitizer leg's log instead — a recurring culprit is
`extract_keyboard_shortcuts does not catastrophically backtrack on large
embedded data` (a ReDoS-guard timing test that overruns under ASan / runner
load). Recovery, once confirmed flaky, is to **re-run the `pull_request` run
itself**: `ghapp run cancel <run>` while an advisory leg still holds it
`in_progress` (advisory legs are expendable), wait ~20–60s for `status:
completed`, then `ghapp run rerun <run> --failed`. The per-run rerun lock is why
the cancel must come first. A re-run keeps the run's `pull_request` event and
its `refs/pull/N/merge` checkout, so its `macos` is the proof strict protection
asks for.

Do not substitute a dispatch, by hand or through `rescue`.
`ghapp workflow run build.yml --ref <branch>` starts a `workflow_dispatch` run,
which checks out the branch tip rather than `refs/pull/N/merge`, so its `macos`
is the wrong proof under strict protection. **`shipyard rescue <pr>
--rerun-failed` does the same thing**: despite the name, it does not re-run the
failed run. It dispatches a `workflow_dispatch` replacement of the workflow on
the branch tip (`src/app/rescue_cmd.rs`, both for a terminal failed or cancelled
run and for a queued-stuck one, which it then cancels). The `shipyard rescue …
--rerun-failed` line `shipyard ship` prints in its hand-back has the same
effect; use the cancel-then-rerun above instead until rescue re-runs
`pull_request` runs. Over 2026-09-22..10-12, 26 dispatches on 13 pulp heads
that already had a `pull_request` build went 0 green (13 failed, 13
cancelled); the `pull_request` run before each had been cancelled (15), had
failed (8) or had passed (3), so none was a missing trigger.

**Prevention: retry transient flakes on the required leg.** `build.yml`'s
non-Windows and Windows `ctest` steps run `--repeat until-pass:2` (mirroring
`sanitizers.yml`), so a single timing-flake retries once and self-heals instead
of reddening the required `macos` gate. This is the right tool for *transient*
flakes; reserve the `--exclude-regex` quarantine (above) for tests that fail
*consistently* on `main`, and the `PROCESSORS` reservation for RT-teardown
starvation hangs. Each retry attempt is still bounded by `--timeout 120`. The
deeper structural fix for the rerun lock — splitting the required macOS leg into
its own workflow so advisory legs can never hold its run open — is a tracked
follow-up.

### Historical: superseded M1 busy-count overflow probe (#2467)

This section records why the former busy-count implementation under-counted.
It is not current routing guidance: the required gate now uses the M1/M3/M5
event-class-v2 JIT pool described at the top of this skill, and live overflow
is the `local-only` sentinel. Do not recover the old `pulp-gate-fast`, M1-only,
or persistent-runner assumptions from this incident note.

`build.yml`'s `resolve-provider` job has an inline-Python "busy probe"
(`_count_busy_local_mac_runners`) that decides whether a PR's macOS leg
runs on the local M1s or overflows to github-hosted `macos-15`. The rule:
`BUSY >= LOCAL_MAC_OVERFLOW_THRESHOLD` (default 2) → overflow.

**The probe must count only macOS Build-and-Test jobs that are RIGHT NOW
`status == "in_progress"` on a local M1** — a job whose `status` is
`in_progress` *and* whose `labels` array contains the local self-hosted
label (`PULP_LOCAL_MAC_RUNNER_LABEL`, default `pulp-gate-fast`). That probe
label must name a label the gate actually dispatches, and today it does not:
`build.yml` strips `pulp-gate-fast` and appends one event-class label, so a
dispatched `macos` job never carries it and the probe counts zero (measured
2026-09-15: 0 of 4 consecutive `macos` jobs carried `pulp-gate-fast`, 4 of 4
carried `pulp-build-pr-head`). It is inert while overflow is the `local-only`
sentinel; re-tune it as part of re-enabling overflow. Do not recover the older
rationale that an idle *rollback-only* M1 would otherwise suppress overflow —
M1 serves the required gate on equal terms. Everything else counts 0:

- A `queued` Build-and-Test run has dispatched nothing — never enumerate
  queued runs at all; the probe lists only `status=in_progress` runs.
- A run that is `in_progress` but whose macOS matrix job is not yet
  registered (matrix not expanded) or is still `queued` is NOT holding an
  M1 → count 0.
- An API blip on a per-run `/jobs` call → count 0 (under-count).

**Why err toward "use local":** an earlier cut enumerated `in_progress`
+ `queued` runs and *pessimistically* counted a not-yet-registered macOS
job as local-busy. During a deep Actions queue (~250 runs) that
over-counts catastrophically — hundreds of undispatched queued runs read
as local-busy, BUSY blows past the threshold, every new macOS leg routes
to github-hosted overflow, and the local M1s sit 100% idle while macOS
work — the CI long-pole — starves on the contended hosted pool. Merges
stalled ~80 minutes on 2026-05-20. Slightly oversubscribing the M1s (a
3rd leg briefly queues behind 2 running ones) is far less harmful, so the
probe under-counts, never over-counts.

The probe uses the default workflow `GITHUB_TOKEN` — `repos/.../actions/
runs/<id>/jobs` exposes per-job `status` + `labels` without an
`Administration: Read` scope. Do NOT switch the probe to the
`actions/runners` endpoint (needs admin scope; the first cut did and fell
back to BUSY=0 every run). Regression coverage:
`tools/scripts/test_resolve_provider_busy_probe.py`, wired into
`workflow-lint.yml`; it extracts the inline probe from `build.yml` and
asserts a 50-run deep queue with 2 real local legs reports BUSY=2 (not
50). Cooperates with `macos_reroute_watcher.py` — the probe makes the
initial dispatch call, the watcher catches near-misses after the fact.

### Release workflows: runner routing

Release workflows should follow the same post-cutover rule: do not add
new Namespace defaults while the repo variables are unset. If a release
workflow exposes a manual runner selector, treat Namespace as an explicit
operator choice, not an automatic fallback.

### Per-PR macOS retargeting: `pulp macos`

The matrix in `build.yml` couples Linux/Windows/macOS into a single
`workflow_run`. Rerunning macOS via that matrix means re-running
Linux/Windows too — wasted compute when they already passed.

`build-macos.yml` is a standalone workflow (introduced in pulp task
#20) that runs JUST the macOS build/test on a chosen runner pool.
Branch protection's required `macos` check accepts the latest same-named check
on the exact PR head. Because a trusted-main `workflow_dispatch` is attached to
the main SHA, `build-macos.yml` uses checks-write-only controller jobs to create
one in-progress check run on the API-pinned PR head before execution and
complete that same run afterward. The controllers never check out or execute
PR code.

It must remain semantically identical to the required macOS gate: resolve an
open internal PR from the workflow definition on protected `main`, check out
trusted control code with credentials disabled, then fetch and verify the PR's
exact head SHA and immutable base SHA without materializing PR-controlled files.
An automated zero-job recovery controller must set `recovery=true` and pass
`expected_head_sha`, `source_run_id`, and `source_run_attempt`; the resolver
rejects the dispatch if the live PR head moved or the exact source is no longer
the queued `pull_request` attempt for `.github/workflows/build.yml` with an
exhaustive zero-job census. Operator dispatches leave recovery false, omit the
source identity, and retain live-head resolution.
Shipyard v0.143.0 and later provide the matching default-off
`shipyard runner zero-job-recover` controller primitive. It creates and then
re-reads an exact receipt, refuses duplicate/conflicting receipt contexts,
requires the exhaustive current-attempt census to remain unchanged, and never
cancels the source run. GitHub remains workflow scheduler and merge authority;
TartCI remains capacity scheduler.
The first PR checkout occurs only in the clone owned by `nobody`; this keeps
PR-selected Git filters and LFS endpoints out of the trusted environment. The
untrusted build job has only contents-read permission, no Actions/Namespace
cache action, no persistent build/dependency cache path, and no ccache; all
writable state is unique to the run and removed at teardown. All PR-controlled
setup/CMake/build/test commands run as the separate `nobody` uid under `env -i`
from a disposable non-hardlinked clone created by trusted control before its
ownership transfers to `nobody`. Do not pass Actions runtime/cache variables,
GitHub variables, tokens, credentials, or command-file paths across that account
boundary; do not forward proxy URLs because they may contain userinfo
credentials. The empty environment must still receive the isolated source path,
and the wrapper must change into its `nobody`-owned home before dropping
privileges; otherwise it inherits an inaccessible Actions checkout cwd and
fails before configure. The reporter
revalidates the complete open PR identity (base and head repository/ref/SHA)
before posting. Immutable recovery identity must be uploaded before the pending
check exists; the protected source-free `workflow_run` reconciler terminalizes
that exact check if cancellation skips the normal reporter. The local route is
fail-closed even for the current event-class JIT Tart selector: disposal after
a job does not protect the
main-scoped runtime/cache token while runner and PR code share the guest admin
account. Re-enable it only with a separately proven two-account Tart class.
Namespace accepts
only the exact approved `namespace-profile-generouscorp-macos` selector. It also installs
the same pinned and checksum-verified Chrome used by `build.yml` inside that
ephemeral root and excludes
`validation|slow|performance|bench|quality-lab`. A retarget changes only the
provider; it must not turn required CI into a full benchmark lane, compare a
behind PR against newer live `main`, or depend on a warm runner's stale refs.

The macOS lane configures with `-DPULP_LOTTIE=ON` so the opt-in skottie
render path (LottieAnimation → SkiaCanvas) gets real CI coverage — it is
the only lane that exercises it, since `PULP_LOTTIE` defaults OFF. This
cannot break the gate: `core/canvas/CMakeLists.txt` runs a configure-time
try-link and auto-disables Lottie on any Skia bundle that can't link
skottie (needs SkJSON + skresources, bundled from Skia chrome/m151 onward).
It only enlarges the test binaries, never shipped plugins.

```bash
# Move a PR's macOS leg to a different runner, without touching Linux/Windows:
pulp macos retarget --pr <N> --to <namespace|github-hosted>

# See where the latest macOS check landed and its state:
pulp macos status --pr <N>
```

`retarget` cancels any in-flight macOS-bearing workflow_runs for the
PR (from both `build.yml` and `build-macos.yml`), then fires a fresh
`gh workflow run build-macos.yml` with the chosen runner.

**When this is the right tool:**

- Local is deliberately unavailable until the two-account Tart class is proven.
- One critical PR needs to skip the queue → `--to namespace` (billable).
- A PR's macOS leg flaked on local; retry on GH-hosted → `--to github-hosted`.

**What it doesn't do:** retargeting only swaps the macOS dispatch.
Linux/Windows from `build.yml`'s matrix keep running independently.
For full-workflow rerun (e.g. after force-push), the existing
close+reopen or `git push --force-with-lease` paths still apply.

### Opportunistic reroute daemon (task #22)

`tools/scripts/macos_reroute_watcher.py` is a long-running watcher
that automates the "local just freed up; pull a queued cloud job back
to local" pattern. Install on the host that runs the self-hosted Mac
GH Actions runner; the launchd template at
`tools/launchd/pulp-macos-reroute-watcher.plist.template` documents
the setup steps.

The watcher is not an active reroute authority while local retarget is
fail-closed. Preserve its state, but do not enable its local handoff until the
two-account Tart prerequisite is proven.

**Capacity is VM-slot-aware (#3299).** "Free capacity" is no longer a
single runner's busy/idle — it's `free_macos_slots(hosts)`, the sum of
free slots across configured hosts. Each host is either **bare-metal**
(one slot, gated by the `ps` Runner.Worker probe — `local_is_busy()`,
local-only, no admin token) or runs **ephemeral Tart VMs** (`cap` slots
— macOS caps 2 running macOS VMs/host, Appendix D — minus the running
macOS VM count from `tart list`, counted locally or over SSH). The
default (`--hosts-config` absent) is a single local bare-metal slot,
i.e. **exactly the pre-#3299 behavior**, so the watcher is safe to run
before the Tart-VM cutover and grows into it. Supply a hosts JSON
(`{"hosts": [{name, mode, cap, ssh}, ...]}`) to make it multi-host /
VM-slot aware. A host whose probe fails is skipped (its capacity is
unknown, not zero); the tick is skipped only if **every** host probe
fails — never act on unknown capacity.

Flap-guard: a PR rerouted in the last 5 min is suppressed (avoids
thrashing). One reroute per tick; the next tick reassesses.

Cooperates with two siblings: the overflow probe in `build.yml` (makes
the initial dispatch decision; the watcher catches near-misses after
the fact), and `tools/ci/tart-runner.sh --loop`, whose capacity+queue
gate uses the **same** VM-slot rule (boot a VM only when queued BAT work
exists AND `running_macos_vms < cap`) so the two never double-book a
host.

### Path-scoped validation profile: `parser`

`.shipyard/config.toml` defines a `[validation.parser]` lane (pulp
#1916) for PRs that only touch runtime-import parser code — the
standalone `tools/import-design` tool, the `tools/import-validation`
scripts, the `packages/pulp-import-ir` package, parser fixtures, the
parser test files, and the `core/view/.../design_import*` family.

The lane configures with `PULP_BUILD_EXAMPLES=OFF` and runs ctest with
`--label-include parser-import`, so plugin validators (auval /
pluginval / clap-validator, registered under `examples/pulp-*/`) and
the broader format-adapter smoke surface stay out of the loop. The
motivating failure was pulp #1910, where pluginval-PulpGain-VST3
segfaulted on a Figma Make parser PR that had no business touching the
VST3 adapter.

```bash
# Auto-select against origin/main and run the matching lane:
shipyard run --pipeline "$(python3 tools/scripts/validation_profile_select.py)"

# Inspect what the classifier decided + which paths drove it:
python3 tools/scripts/validation_profile_select.py --json

# Force the broad lane (useful when the parser scope is technically
# unchanged but you suspect cross-subsystem fallout):
shipyard run --pipeline default
```

The selector returns `parser` only when every changed path lives
inside the scope; any unrelated edit forces `default`. The bias is
toward broad validation.

`shipyard pr` does not yet auto-route to the parser lane — for a final
merge gate, let it default through `[validation.default]`. The
parser lane is for fast iteration before that final gate.

### Iterating on a single-platform failure

When CI goes red on exactly one of Pulp's platforms — e.g. only the
Windows Coverage leg of the #566 matrix, only the macOS AddressSanitizer
leg, only Linux Namespace — **do not default to pushing a fix and
waiting for the full matrix**. That re-validates `mac`, `ubuntu`, and
`windows` on every iteration when only one of them actually failed,
burning ~25 minutes of wall time and GitHub Actions runner minutes on
legs that were already green.

Use `shipyard run` with target selection against Pulp's real lanes:

```bash
# Iterate on the Windows lane only
shipyard run --skip-target mac --skip-target ubuntu --json

# Inclusive form (equivalent)
shipyard run --targets windows --json

# Chain with --resume-from when the build is already green and you're
# only iterating on test failures on that platform:
shipyard run --targets windows --resume-from test --json
```

This validates locally via Pulp's configured backend for the target
(`local` on mac, `ssh` on ubuntu, `ssh-windows` on windows) — see
`shipyard targets list` for the live mapping. Real result in ~5–10
min per target, zero GitHub Actions spend, no re-validation of lanes
you didn't touch. Once the local lane goes green, push + let CI
confirm across the full matrix; only then run `shipyard pr` for the
final merge gate.

**When this loop doesn't fit — keep using the full path:**

- **Final pre-merge gate.** `shipyard pr` is still the only thing that
  produces a merge-eligible evidence record across all three lanes.
  Local iteration gets you to green; `shipyard pr` lands it.
- **Failure specific to a GitHub-hosted lane.** The build matrix on
  main has a `macOS (ARM64) [github-hosted]` leg and `[namespace]`
  Linux/Windows legs. If a failure is specific to the github-hosted
  macOS environment, `shipyard run --targets mac` hits the local mac
  backend which is close but not identical. `shipyard cloud run build
  <branch>` dispatches to the same Namespace runners CI uses without
  re-running everything — the middle ground when you need the exact
  cloud environment.
- **Cross-target behavior you're actually testing.** If the bug only
  manifests when two targets interact (rare — e.g. shared FetchContent
  cache corruption), the single-target loop hides it. Full matrix
  only in that case.

**When `shipyard run` fails for reasons that don't match your change:**

Pulp's `ssh` (ubuntu) and `ssh-windows` (`win` alias) backends
accumulate per-run state — `.shipyard-stage-build-*`,
`.shipyard-stage-configure-*`, a stale worktree branch checkout from
an interrupted earlier run. If `shipyard run --targets windows` errors
with messages that look unrelated to the code you changed (CMake
complaining about files you didn't touch, configure steps timing out
on line one, paths pointing at an earlier branch), the host state is
suspect — your code change probably isn't wrong. Diagnose before
iterating:

On Linux (ssh ubuntu), the checkout is at `~/pulp-validate`; diagnose
with standard POSIX commands:

```bash
ssh ubuntu
cd ~/pulp-validate
git log -1 --oneline && git status --short       # expected SHA? clean worktree?
ls -la .shipyard-stage-* 2>/dev/null             # leftover stage dirs?
rm -rf .shipyard-stage-*                         # safe — shipyard re-stages from scratch
```

On Windows (ssh win), the checkout is at `C:\Users\danielraffel\pulp-validate`.
OpenSSH on Windows runs commands through `cmd.exe` by default, so use
cmd-native syntax — do NOT paste Windows-style backslash paths into a
`bash` block (backslashes get interpreted as escapes):

```bat
:: Via ssh from your Mac; each command is a separate ssh call so cmd.exe parses cleanly
ssh win "cd /d C:\Users\danielraffel\pulp-validate && git log -1 --oneline"
ssh win "cd /d C:\Users\danielraffel\pulp-validate && git status --short"
ssh win "cd /d C:\Users\danielraffel\pulp-validate && dir /b .shipyard-stage-*"
```

PowerShell is reliable for the removal step (the `for /d` cmd idiom is
fragile when shipped through ssh argv quoting):

```bash
ssh win 'powershell -NoProfile -Command "cd C:\Users\danielraffel\pulp-validate; Get-ChildItem -Directory -Filter .shipyard-stage-* | Remove-Item -Recurse -Force"'
```

On a genuinely stale host (validate worktree stuck on a several-weeks-old
commit with 20+ `.shipyard-stage-*` artefacts), combine `git fetch origin &&
git reset --hard origin/main` on the validate checkout with the stage
directory cleanup above. Re-run `shipyard run --targets <host>` after
cleanup.

### Incremental bundles (automatic)

SSH validation now sends only the git delta between the remote HEAD
and the target SHA. Typical cycles drop from ~443 MB to a few KB.
No configuration needed — falls back to full bundle automatically.

To install Shipyard locally for the first time:

```bash
./tools/install-shipyard.sh           # download + verify pinned binary
./tools/install-shipyard.sh --status  # show installed vs pinned version
export PATH="$HOME/.local/bin:$PATH"  # add ~/.local/bin to PATH (one-time)
```

In a workflow, give the step that runs `install-shipyard.sh` a token
(`env: GITHUB_TOKEN: ${{ github.token }}`). Under `GITHUB_ACTIONS=true` the
wrapper refuses to run without `GITHUB_TOKEN` or `SHIPYARD_GITHUB_TOKEN`:
the upstream installer's release lookup is otherwise anonymous, and shared
hosted-runner IPs exhaust the 60/hour limit on busy days (HTTP 403 in
"Install pinned Shipyard"). `install_shipyard_token_check.py` in
`workflow-lint.yml` catches a tokenless step before it runs.

The public Pulp installer intentionally does not install Shipyard or GitHub
CLI (`gh`). Ordinary Pulp users can create, build, run, and upgrade projects
without either tool. Treat them as source-checkout contributor dependencies
for PR/CI work; `gh` is required only for GitHub-facing maintenance commands
and the explicit `pr.workflow=github` bypass.

After install, every Pulp checkout that has `~/.local/bin` on PATH gets
the same pinned Shipyard version automatically. The pin lives in
`tools/shipyard.toml` and is bumped via PR after each Shipyard release
that passes Pulp's CI matrix. Use `python3 tools/toolchain/deps.py update
shipyard --to vX.Y.Z`: the version and every asset digest live in
`tools/toolchain/manifest.toml`, and `tools/shipyard.toml` is generated.

`shipyard pin bump` verifies by running the installer, which installs the
new release into `~/.local/bin` on the host you run it on. Pass
`--skip-verify` when the hosts are meant to reach the release through their
own fleet rollout, or the host you bumped from stops being evidence that the
rollout worked; check the release instead from a downloaded copy (its
`checksums.sha256` entry, `codesign -dv`, `--help` surface). A clean-HOME
`tools/install-shipyard.sh` needs `SHIPYARD_GITHUB_TOKEN`: anonymously the
release lookup hits GitHub's 60-requests-an-hour limit and fails with 403.

The two tools cover the same target matrix (mac local + GitHub-hosted
Linux/Windows; legacy SSH targets only when explicitly requested) and accept
the same `--base` flag for develop branches. Shipyard adds evidence-gated
merge that checks per-platform proof for the exact merge-candidate SHA, which
is stricter than `local_ci.py`'s `job.passed` check.

## Phase 1 failure diagnostics (>= v0.58.0)

Shipyard v0.58.0 (Shipyard PR #304, 2026-05-18) replaces the lossy
`Validation failed. PR #<N> not merged.` emit with a structured failure
block carrying the failing job URL, the failing step name, and a parsed
test-framework footer (CTest by default; `failure_parser` config knob
allows opting into catch2 / pytest / go / auto in a future phase). On a
real failure you now see:

```
✗ Validation failed
  Target: mac (cloud=namespace)
  Job:    macOS (ARM64) [github-hosted]
  URL:    https://github.com/<org>/<repo>/actions/runs/<R>/job/<J>
  Step:   "Test (non-Windows)" — exit 8
  Tests:
    1236 - FontResolver: animation respects LRU cache cap (Failed)
    ...
```

Same data lands in the JSON event under `diagnostics: {...}` so
machine-readers (auto-resolution routines, agent-status dashboards)
can act on it without parsing the human text. Source design:
`https://github.com/danielraffel/Shipyard/issues/303` + the codex-
vetted comment thread there.

**Self-hosted blind spot (important).** The footer parser reads the
**GitHub step log** — which is EMPTY for a self-hosted macOS leg
(`gh run view --log` yields only "Process completed with exit code 8";
check-run annotations are empty too). So for a self-hosted failure the
parsed `Tests:` block is blank and you can't tell which test failed from
Shipyard/`gh` alone. Three ways to recover the failing test:
1. **Job summary + artifact (build.yml #3392):** the macOS leg now writes
   an "❌ ctest failures" block (failed test names + the `FAILED:` /
   `with expansion:` assertion lines) to the run's **summary page**, and
   uploads `Testing/Temporary/` as a `ctest-logs-<key>` artifact — visible
   with no host access.
2. **Runner-local ctest logs (on the host):** read
   `<workFolder>/<repo>/<repo>/build-macos/Testing/Temporary/LastTestsFailed.log`
   + `LastTest.log` (workFolder from `<runner>/.runner`, NOT `_work`). Full
   recipe in the **`tart-ci` skill → "Diagnosing a red macOS leg"**.
3. Shipyard-side fix tracked at danielraffel/Shipyard#344 (teach the footer
   parser to fall back to the runner-local ctest logs when the GH log is
   empty). Related new requests: #345 (rerun should re-resolve provider),
   #346 (reconcile ship-state SHA drift).

## Phase 2 watch diagnostics (>= v0.59.0)

Shipyard v0.59.0 (Shipyard PR #310, 2026-05-19) extends `shipyard
watch --pr N --follow` to surface the same structured failure block
on every terminal-failure transition observed during the poll. The
watch loop caches diagnostics by `(target, run_id)` so at most one
log fetch per transition fires for the lifetime of one watch
invocation. Reuses Phase 1's 256 KB log-tail cap. Both human and
JSON modes carry the diagnostics. Lets you chain
`shipyard pr && shipyard watch --pr <N>` and stop babysitting the
GitHub UI on slow CI runs.

## PR test selection

Pulp's base-owned schema-v3 `[targets.mac.changed_surface_selection]`
declaration records a mandatory kernel, complete literal tests and their
reviewed CMake producer targets for narrowly reviewed families, medium-risk
extended neighbors, and known full-required surfaces. Current bounded families
include the Forge/DSP CLI projections, the isolated ChildProcess test source,
and Forge Rack's `generate.py` plus its registered safety/endings contracts.
The Rack family is deliberately exact: `patch.py` and provenance/preflight tools
still select full validation. Top-level `tools/scripts/*.py` and
`.agents/skills/*/SKILL.md` select through families generated from
`test/ctest_script_inputs/` by `changed_surface_script_families.py`, which
also adds the whole-tree drift/lint/sync tests; a script native code, shell or
CMake names stays full. After regenerating the script-inputs list, regenerate
the families file with `--build-dir <dir> --write`, or `changed-surface-script-families-drift`
blocks the next change to a script or skill doc. A test whose outcome follows
host load, the toolchain or host state rather than its inputs belongs in the
`environment-bound` ctest label: the generator then runs it with every bounded
script or skill change. Neither this skill nor
`tools/scripts/test_*.py` forces full validation any more; CMake and
`test/cmake/**` still do. Documentation
under `docs/guides/**`, `docs/reference/**`, `docs/examples/**`, and
`docs/validation/**` runs the mandatory kernel and may omit the mobile compile
gate; generated authority under `docs/status/**` remains fail-closed. Its protected-base execution
template cannot activate itself: Shipyard reads
`changed_surface_execution.mode` from the independent machine-global config,
where missing or `off` preserves the ordinary full test stage byte-for-byte.
The initial canary uses `shadow_compare`; it builds only the selected producer
targets and executes the literal test selection, then runs the ordinary full
build and CTest commands, returns the full path's status, and writes an
append-only selected-vs-full timing/failure-coverage receipt. Do not
set `authoritative` until those receipts satisfy the reviewed graduation gate.
Because both builds share one locked warm tree, the post-selected full-build
timer is an incremental remainder. Receipts name it that way and separately
record the estimated total full-build duration as selected build plus remainder;
never compare selected time against the remainder alone.
The execution receipt binds the policy, selection, validation, workflow,
literal-test, and literal-build-target digests for session-independent aggregation. A
`missed_full_failure` or `selected_only_failure` is explicit non-graduation
evidence; only a compared selected/full status match is marked
`graduation_eligible`. More precisely, both suites must pass; two red statuses
are `failure_overlap_unproven` until exact failure identity is reviewed.
Receipt publication fsyncs the file and its containing directory.
Unknown paths and
changes to build/toolchain, public ABI, security, provenance, selector policy,
or test topology select full. `changed-surface-policy-selftest` verifies those
dispositions with negative mutations and, on the declared macOS
Debug/examples-on target, checks every authoritative CTest registration rather
than collapsing duplicate display names. The canonical composite binds name,
anchored executable and arguments, working directory, and every CTest property;
the inventory is an order-independent multiset with a pinned count and digest.
Literal selection expands all composites that share a requested name. Missing
commands, duplicate properties or composites, and digest drift fail closed to
the full suite. The selector self-test itself is in the mandatory kernel. Add
broader mappings only after shadow
receipts show they contain the relevant full-suite failures.

The Build-and-Test macOS job uses the independent
`ios_compile_skip_safe_paths` allowlist to skip its separate two-SDK iOS
compile step. Accept `ios_compile_required=false` only for `pull_request` or
`merge_group` diffs whose every path matches that allowlist. A bounded macOS
test family does not inherit this authority; review mobile impact explicitly
before adding a path. The allowlist covers `docs/**`, `test/**`,
`tools/scripts/test_*.py`, `.agents/skills/**`, the Claude plugin manifests and
`CHANGELOG.md`, because the gate configures with `PULP_BUILD_TESTS=OFF`. The
paths under those prefixes that the gate does read (its own
`test/cmake/test_ios_*` scripts, the CoreMIDI harness sources, and every
`test/`/`docs/` file a non-test CMake file the iOS configure reaches names) are
denied first by `IOS_COMPILE_REQUIRED_PATTERNS` in `classify_changes.py`;
`test_classify_changes.py` re-derives that list from the live CMake tree, so a
new reference has to be added there. Test-topology paths no longer force the
gate on their own.

Beyond that allowlist, the per-PR and merge-group gate runs only when a path
reaches an iOS-only surface (`ios_surface` / `IOS_SURFACE_PATTERNS` in
`classify_changes.py`): `apple/**`, iOS examples/templates/AUv3 templates,
iOS platform sources by path, any source that branches on an iOS target
(`TARGET_OS_IPHONE`, `TARGET_OS_IOS`, `TARGET_OS_SIMULATOR`, `PULP_IOS`,
`UIKit`), every non-test CMake file, the dependency pins and bootstrap, the
simulator Skia fetcher, and the gate's own wiring. Shared core code does NOT
run it: the macOS gate compiles it for macOS, so a break fails there too (the
one real per-PR iOS failure in 14 days, `au_adapter.mm`, is compiled into two
macOS test targets). An empty diff, an unreadable policy, or a deleted source
still runs it. The full gate runs nightly on main
(`ios-compile-gate-nightly.yml`, local gate hardware, one tracking issue) and
on every release tag (`release-cli.yml` `ios-compile-gate`, in the publish
job's `needs`, so no tag ships without a green iOS compile). When the nightly
reds, record in its tracking issue whether the culprit touched an
`IOS_SURFACE_PATTERNS` path; a culprit that did not is the evidence for
widening the list. Main, manual, nightly, release, and audit execution
never accepts this skip and retains its existing event policy. Condition the
expensive step, never the required workflow/job, so the stable required context
still reports.

Tests that open a real host audio device belong to the explicit
`hardware;validation` tier, not the ordinary PR lane. On macOS, a virtual or
unavailable default CoreAudio route can block inside
`AudioComponentInstanceNew` before Pulp receives a recoverable open failure.
Keep these tests registered and runnable for hardware acceptance, main,
release, or audit work; exclude them from default PR CTest selection rather
than deleting them or weakening their assertions.

There is no inventory pin to refresh any more. A committed exact multiset
(`.shipyard/changed-surface-inventory.json`) went stale with every test that
landed on main: 21,960 pinned against 22,560 to 22,703 live, and
`changed-surface-policy-selftest` failed 15 of 15 Shipyard-lane runs, so no
bounded plan could ever execute. A bounded run now configures the protected
base itself (`run_changed_surface_tests.base_projection`, a scratch worktree
under the build directory, through the governor, cached per base and flags)
and requires this tree's registrations to equal the base's, compared through
`changed_surface_inventory.project_registrations`. Adding, removing or
renaming a registration, including a Catch2 `TEST_CASE`, needs no extra edit:
CMake and `test/cmake/**` already select the full suite, and a discovered
executable's cases are one row keyed by the executable.

`test_changed_surface_policy.py --build-dir build` now checks the live tree
only: every registration has a command after the build, no composite identity
is ambiguous, and every literal test the policy names exists. A run bare
checks the policy tables alone. The two are separate ctests:
`changed-surface-policy-selftest` is always the bare run (it is also a
source-lane test, and the source lane refuses a build-tree argument), and
`changed-surface-policy-inventory` adds `--build-dir` under
`PULP_CHANGED_SURFACE_INVENTORY_TARGET`, which Shipyard's configure sets (it is
registered bare everywhere else, so the generated script-input and family
lists, keyed by test name, do not differ between the required gate and the
Shipyard lane). One
registration that took `--build-dir` under that flag made
`source-selftest-lane-contract` red on every Shipyard local lane run.

The selftest also runs inside a bounded leg, where only the selected targets
are built, so a registration without a command passes only with the runner's
proof that it is merely unbuilt (`split_proven_unbuilt_placeholders`: a Catch2
NOT_BUILT placeholder with its include file, or a direct test whose program is
a CMake artifact not built yet). A built registration without a command, or one
with no proof, still refuses. Literal names that may be undiscovered Catch2
cases are checked once no placeholder remains, which the same test does in the
full suite. Without this it failed in every bounded leg and passed in the full
run, so no plan could compare cleanly.

Reasons a bounded run selects the full suite instead: `inventory: base not
recorded` (the base did not configure), `inventory: base mismatch` (the
checkout's merge base is not the plan's base), a registration left without a
command after the build, or any difference from the base. The receipt records
`base_inventory_rows`, `base_inventory_name_only_rows` (rows whose program the
unbuilt base could not list, compared on name, arguments and properties) and
`base_inventory_configure_seconds`.

On a lane whose full suite carries known reds, two failing legs compare per test
from each leg's `ctest --output-junit` report: `matched_fail` when the selected
leg failed nothing the full suite passed and saw every full-suite failure inside
its selection (`selected_only_failure` and `missed_full_failure` name the two
ways it can fail). It graduates only when every full-suite failure outside the
selection is on `tools/ci/changed_surface_lane_reds.json`, read from the
protected base and itself a policy path, so a PR cannot allowlist its own
regression. Each row carries an owner issue and an `expires` date; an expired
row is dropped, so a fixed red cannot keep hiding a new failure under its name.
Remove a row when its owner fixes the test, and renew an expiry only after
re-confirming the red. `allowlisted_failure_count` reports how much of a
graduation rested on the allowlist; the goal is 0. Shipyard
recomputes the rule from the receipt's named sets and reports `matched_fail`,
never `matched_pass`.

A ctest "Not Run" test (a missing executable, a failed fixture dependency) is in
ctest's FAILED list and exit code, but its JUnit row is `notrun` with a
`<skipped>` child, the same shape as a real skip; the set builder counts it as
failed unless the skip message starts with `SKIP_` (SKIP_RETURN_CODE,
SKIP_REGULAR_EXPRESSION). `allowlisted_selected_failure_count` reports the
in-selection failures that are themselves lane reds. Allowlist expiries stay
within 28 days. `changed-surface-runner-selftest` runs the runner's own
tests; until it was registered they ran only locally.

**A proof run or canary PR must stay unarmed (or draft) until the lane's result
receipt exists.** Shipyard cancels an in-flight lane run once its PR merges
(`cancellation_proof.cause: already_merged`), so an armed proof PR whose
required checks go green first loses its full leg and never records a verdict.
The canary's bot PR is unmergeable by construction: draft, plus a do-not-merge
label. Arm a proof PR only after `result-*.json` lands, if the change should
merge at all.

The scratch base is provisioned like the head before it configures: `setup.sh
--deps-only` links `external/` from the shared source cache with git limited to
local objects. A worktree never inherits the untracked SDK links, and a base
without them configures without AudioUnitSDK, at C++20 instead of C++23, which
changes the `test-pch-wiring` registration and refused every bounded plan.
Every `PULP_HAS_*` entry, `PULP_CHECKOUT_DEPENDENCY_CONTRACT` (the linked pins),
the generator, Python and build type must then agree between base and head (an
entry on one side only counts), or the run refuses with `inventory:
base_provisioning_mismatch: <entry> base=... head=...`, so the next provisioning
gap names itself rather than reading as drift. The receipt records the compared
`base_inventory_environment` and `base_inventory_linked_externals`.

To rank why plans go full across every PR rather than only opt-in mac-lane
runs, read the shadow plans: `changed-surface-shadow-plan.yml` records one
`shipyard changed-surface-plan --record` per PR head (advisory, never
required, builds nothing) and `changed_surface_shadow_plans.py rank --since
<ISO>` reports plans ÷ PR heads and a per-reason table. These plans never
execute, so never divide an executed-bounded proxy by them; a head with no
record counts as `missing_record`, so a low plans ÷ heads means the
instrument is blind.

Registrations are compared in configure shape: a discovered Catch2 case (ctest
lists it with no backtrace) folds to its executable's row like the
`*_NOT_BUILT-*` placeholder, and a build-tree program lists no command, as an
unbuilt one does. A configure-only base cannot represent a built tree, so after
the full build the tree is compared with its own pre-build snapshot (catching a
CMake re-run mid-build), never with the base. A registration the authoritative
filter excludes (`validation`, `slow`, ...) is never proven or required to have
a command: on m3 the examples' `find_program(PLUGINVAL pluginval)` resolves to a
doubled path that does not exist, so those tests list no command at all.
`SelectedLegPipelineTest` drives every gate through the cold, selected-built and
fully built states; add a state there before a proof run finds it.

The ordinary and changed-surface build-and-test stages share
`tools/ci/build_dir_lock.py` for canonical build-directory serialization. The
lock is persistent by design (removing it can split lock identity under queued
waiters), but it lives in owner-only per-user host state rather than beside the
build directory, so exact-source verification never sees a lock artifact as a
checkout mutation. Canonical path aliases share a lock; same-named build dirs in
different worktrees use different full-digest identities. The absolute
`PULP_BUILD_DIR_LOCK_ROOT` override is for trusted tests only. Default-configured
processes first acquire the shared `pulp-build-dir-locks-<user>` coordination lock
under the system temp dir, then ordinary processes also take the durable host-state
lock when it is writable. This keeps confined and ordinary builds on one lock
identity; if the shared coordination root is unavailable, the build fails closed.
An explicit override uses only that root and is never replaced.

`build.yml` excludes CTest labels matching `slow` on both `pull_request`
events and `workflow_dispatch` because Shipyard PR validation dispatches
the Build-and-Test workflow manually. Preserve that split: slow configure
smokes like `cmake-ios-auv3-configure` can legitimately take many minutes
on the single self-hosted Mac and should not block PR validation after the
classify gate has already decided a native build is needed.

Pulp's `tools/cmake/PulpCatch.cmake` accepts a first-class multi-value
`catch_discover_tests(... LABELS "a;b;c")` argument, keeping the list separate from
generic CTest property pairs. Catch2 v3.7.1 otherwise flattens that list in the
generated `set_tests_properties` call, leaving only the first label and treating
the rest as property names/values. Keep the Pulp wrapper and
`PulpCatchAddTests.cmake` label finalization together; verify changes with the
`cmake-catch-multilabel-properties` test and `ctest --show-only=json-v1`.

## Recovery + maintenance toolkit (>= v0.56.2)

Three operational commands cover the prevention → recovery → maintenance
lifecycle for self-hosted-runner CI. The authoritative reference lives in
Shipyard's own `skills/ci/SKILL.md`; the commands surface from
`shipyard --help` once the pin is bumped.

### Recover: `shipyard rescue <PR>`

**What rescue starts is a `workflow_dispatch` on the branch tip**, for queued and
(with `--rerun-failed`) completed runs alike; it re-runs nothing. That moves an
advisory or stuck queued run, but a required `pull_request` check it replaces is
then proved on the branch tip rather than `refs/pull/N/merge`. For a required
check, re-run the `pull_request` run instead (`ghapp run cancel <run>` if it is
still running, then `ghapp run rerun <run> --failed`).

When a PR's matrix is stuck behind a queue jam on the self-hosted local
runner (the typical 5+ hour backlog scenario), cancel that PR's queued
runs and redispatch them to GitHub-hosted runners:

```bash
shipyard rescue 1920                  # cancel + redispatch queued runs to github-hosted
shipyard rescue 1920 --rerun-failed   # also dispatch branch-tip replacements of completed/cancelled runs
shipyard rescue 1920 --dry-run        # preview without acting
shipyard rescue --all-stuck           # repo-wide
shipyard rescue 1920 --to <provider>  # default: github-hosted
```

Replaces the older 5-step gh-api cancel + cloud-handoff recipe. Use it
when a self-hosted runner is healthy but its queue is hours deep —
`gh api .../actions/runs?status=queued` will show the depth across the
repo and `ps aux | grep Runner.Worker` confirms the runner itself is
not the bottleneck.

### Prevent: `shipyard runner watch --kill-hung-workers`

Host-side daemon that runs continuously on each self-hosted host.
Cancels stale queued runs AND auto-kills hung `Runner.Worker`
processes via the same recovery sequence as `runner kill --pid <pid>
--yes`: snapshot → SIGTERM → grace → SIGKILL → reap children →
quarantine partial builds → verify `Runner.Listener` → optional wait
for GitHub status flip.

```bash
shipyard runner watch --kill-hung-workers          # implies --fix
shipyard runner watch --kill-hung-workers --json   # structured stream
```

Pair with launchd / systemd so the watchdog survives reboots. JSON
contract: `runner.watch` envelopes with `event=auto_kill_worker`,
`phase ∈ {attempt, killed, failed, no-pid-found}`.

`shipyard runner fleet-status --repo Generous-Corp/pulp --json` also audits
registered runner labels, Tart disk-floor/ccache admission health, and expected
metal hosts declared under `[runner.fleet.expected_host.<name>]` in
`.shipyard/config.toml`. MacPro requires two online ephemeral Linux runners;
Mac Mini requires one online native Intel JIT runner even before its first
registration; the planned MacBook Air is recorded with `active = false` until
commissioned. Expected hosts match stable label subsets, never disposable runner
names. Treat `expected_host_unavailable` as unfinished/offline fleet capacity,
not an intentional absence.

**macpro is retired (2026-11-18).** It is powered off and out of CI, and
`.shipyard/config.toml` now lists it as `active = false`, so it stays in the
inventory without an availability alert. `ssh macpro` timing out is expected.
No self-hosted Linux x64 or Windows x64 runner exists, so a job routed to a
`pulp-host-macpro` label queues forever; x64 Linux and Windows run on
GitHub-hosted runners. The revive steps are in the fleet handbook
(`docs/ssh.md`, "Retired hosts").

**Do not "fix" the absence of m3/m5/m1 from `expected_host` — it is deliberate,
and declaring them makes the view wrong.** The gap looks obvious and actionable
(the three Macs that serve the required `macos` gate are not declared, so a dead
one raises nothing), which is why it keeps getting re-proposed. Three things to
check before spending a cycle on it, all readable in a minute:

- **The gate hosts have no host-identifying label.** Matching is by label subset,
  and every gate runner on all three registers the same base `self-hosted, macOS,
  ARM64, pulp-build, pulp-build-vm` labels plus its selected event class; labels
  that vary
  (`pulp-build-studio`, `pulp-build-vm-secondary`) are role labels, and m1's and
  m5's are label-identical. There is no `pulp-host-m3` analogue to
  `pulp-host-macpro` / `pulp-host-macmini`. So three per-host entries match one
  pool three times and all report online while a single machine serves — a real
  partial degradation reads as three green rows. Confirm with the live label sets
  before assuming otherwise:
  `ghapp api "repos/Generous-Corp/pulp/actions/runners?per_page=100"`.
- **Pool-wide `min_online` fails the other way.** The gate pool is ephemeral JIT,
  so a healthy idle host has zero runners registered and would alarm on every
  quiet period — the alarm gets muted within a week and the class returns.
- **Nothing consumes `fleet-status`.** `grep -rl fleet-status .github/workflows
  tools/` finds nothing; it is a manual-inspection view, so a declaration pages
  no one on its own.

The per-host question is already answered by the same report's `hosts[]` array —
keyed by class (`m1`, `m5`, `studio`), read from tartci state over SSH rather than
from labels, carrying `routable`, `free`/`cap`, supervisor heartbeat age, and disk
/ ccache admission problems. Read that, not `expected_hosts[]`, when asking
whether a specific Mac is serving. The genuinely open gap is narrower and nobody
has built it: detecting a *partially* degraded pool needs capacity measured
against demand, because a busy pool and a pool at a third of capacity are
indistinguishable from host presence. Rationale in
`docs/guides/local-ci.md`, "Why the macOS gate hosts are not declared as expected
hosts".

### Prevent: build-dir ODR guard (interrupted-build sentinel)

The self-hosted macОS lane uses `clean: false` (warm `build-<key>` dir for
fast incremental builds). A build that is **cancelled/interrupted** mid-compile
leaves partial object files; the next incremental build then mixes object
layouts → heap corruption / **SEGFAULTs in unrelated tests** (HttpStream,
model_store, Theme dtor) while a clean github-hosted build passes. This bit
every open PR on 2026-06-07 after heavy branch churn + many cancelled runs.

`build.yml`'s macОS Configure step writes a `.pulp-build-incomplete` sentinel
into `$PULP_BUILD_DIR` after configure; the Build step removes it on success.
If a new job's Configure finds the sentinel still present, the previous build
did not finish cleanly, so it `rm -rf`s the dir for a pristine rebuild (ccache
keeps the recompile fast; Skia at `external/skia-build` is untouched). This is
the durable complement to `--kill-hung-workers`: the watchdog kills the hung
worker, the sentinel ensures the *next* build doesn't inherit its corruption.
For an already-corrupted dir (no sentinel yet), clean it once with the personal
`pulp-runner-ops` skill / `ssh macstudio … rm -rf … build-macos`.

Pulp's local macOS runner runs through `actions-runner` (PIDs surfaced
via `ps aux | grep Runner.Listener`); the daemon co-exists with the
existing service.

**Shipyard's local lanes carry the same guard, via
`tools/ci/build-dir-sentinel.sh`.** For a long time they did not, which mattered
because Shipyard's lane is the one that actually gets killed: a `timeout_secs`
expiry is a SIGKILL, so no trap or exit handler runs, and 4 of 5 logged mac-lane
runs on 2026-07-26/27 died that way with no compiler error in the log. Each
timeout then seeded the next run's undefined-symbol failure, and the loop
sustained itself. `.shipyard/config.toml`'s POSIX `configure` stages run
`build-dir-sentinel.sh guard build '<configure command>'`; their `build` stages
run `… clear build`. `guard` also tells a **failed** stage from a **killed** one:
a configure that exits non-zero on its own wrote no object files, so it clears
the marker and keeps the warm tree rather than forcing a needless cold rebuild.
Only a signal exit (128+signum) stays armed.

Two details differ from `build.yml` deliberately:

* The sentinel is armed **before** configure, not after, so a run killed
  *during* configure is caught too — a half-written `CMakeCache.txt` is its own
  kind of broken.
* Landing it required the timeout fix first. Arming a sentinel on a cap the
  build cannot finish under produces an infinite wipe → cold rebuild → timeout →
  wipe loop, ~1h of a shared machine per cycle. `[targets.mac] timeout_secs` is
  14400 for this reason; check it before changing either number.

`tools/scripts/test_build_dir_sentinel.py` asserts both directions (a stale
marker wipes, a clean run does not) plus the arm/clear pairing across stages —
a lane that arms without clearing wipes its build dir on every run.

### Prevent: name the configure blockers before cmake does

`tools/scripts/checkout_preflight.py` (advisory, run by `setup.sh`; also
`--root <dir>` to audit another checkout) reports, in seconds, the failures a
tree is already destined for. Run it first when a configure dies — it answers
the two questions the CMake error does not.

**Which Skia is this build actually using, and why.** `FindSkia.cmake` reads
`$SKIA_DIR` **before** the checkout's own `external/skia-build`, and that
variable is pinned in a shell rc on the multi-worktree hosts. So a worktree can
hold a perfectly good cache and still build against a different, broken one. On
2026-08-16 every worktree on M5 — including ones carrying m151 and m152 — was
resolving to a stale m150 tree whose Dawn slice was compiled at macOS 15.0
against a 13.4 floor. `Pulp macOS archive-floor mismatch` names the archive, never
the override, so "set `SKIA_DIR` per worktree" and "fetch a good cache locally"
both look reasonable and **neither can take effect**. The preflight prints the
winning path, says when it overrides the local one, and gives a fix with `--dest`
pointing at the cache actually in use.

**Is this checkout trustworthy to read a pinned value from.** It flags an
unfinished merge and the distance behind `origin/main`. The primary checkout on
M5 sits **6,365 commits behind with 4 conflicted paths**, and it is the most
natural place to look. Reading `tools/deps/manifest.json` and `tools/shipyard.toml`
from it produced two confidently-wrong answers hours apart in one session — once
nearly overriding a peer's correct diagnosis. **Read pinned values with
`git show origin/main:<path>`**, not from a working tree.

It also catches an uninitialised `planning` submodule, which the source-contracts
gate otherwise reports as a contract violation rather than a provisioning gap.

### Prevent: ccache false-hit guard (#3504 follow-up)

The build-dir sentinel above does **not** cover the *ccache*, and the
self-hosted macОS runners share one cache (`CCACHE_DIR=…/cache/ccache`,
configured in each runner's `~/actions-runner-*/.env`). That `.env` sets
`CCACHE_DEPEND=true` with the default `compiler_check=mtime` — depend mode
skips the preprocessor and trusts the compiler's dependency manifest, and
`mtime` keys the compiler weakly; on a shared cache a stale/false-hit object
gets served and corrupts unrelated TUs **even on a clean build dir**. Observed
2026-06-07: the same change-unrelated tests failed on *every* PR's `macos`
gate — including a pure function `resolve_checkpoint_url()` returning `""` —
while the identical tests passed on clean local Debug **and** Release builds on
the same machine. A one-time `ccache -C` does **not** fix it: concurrent builds
repopulate the cache within minutes, so the bad entries come right back.

The fix is a *config* override, not a clear. `build.yml`'s `build` job `env:`
forces the safe ccache path (job env overrides the runner-service `.env` for
those steps): `CCACHE_COMPILERCHECK=content` (key the compiler by content, which
also changes the cache-key namespace so the contaminated mtime-keyed entries are
never hit — self-cleaning), `CCACHE_NODEPEND=true` (disable depend mode, the
actual culprit), and `CCACHE_SLOPPINESS=time_macros` (pulp uses no PCH, so
`pch_defines` was inert). **Gotcha:** ccache rejects `CCACHE_DEPEND=false` with
`invalid boolean environment variable value "false" (did you mean
CCACHE_NODEPEND=true?)` — the env spelling to *disable* a ccache boolean is the
negated `CCACHE_NO<X>=true` form, not `CCACHE_<X>=false`. Direct mode is left
**on** (the fast path) on purpose: it hashes the source + include manifest and
is correct once depend mode is off and the compiler is content-keyed, so there's
no need to force full preprocessor mode (`CCACHE_NODIRECT=true`) and pay its
speed cost. A `Ccache effective config (proof of override)` step prints
`ccache --show-config` before Configure so the run log proves the override
reached the step. Durable host-side hardening (not required once the env
override is in place): give each runner its own `CCACHE_DIR`, or set
`compiler_check=content` in the runner `.env`.

### Keep current: `shipyard update`

```bash
shipyard update --check --json   # report installed vs available (safe in CI / cron)
shipyard update                  # apply latest stable
shipyard update --to v0.56.2     # pin / rollback to a specific version
shipyard update --dry-run        # plan only
```

Replaces any documented `curl install.sh | sh` recipes — the bootstrap
form is only needed when a host has no Shipyard at all. Future
upgrades on a host that already has Shipyard installed go through
`shipyard update`.

The repo-side pin lives in `[shipyard]` of `tools/toolchain/manifest.toml`
(generated into `tools/shipyard.toml`); bump it with
`python3 tools/toolchain/deps.py update shipyard --to vX.Y.Z` (this triggers
the ci skill-sync gate, which is why this section exists). The pin and a developer's local
install can drift — `pulp doctor` surfaces that, and `shipyard
--version` is the local source of truth.

## Nightly full build (`nightly-full-build.yml`)

The runner must give ctest what its tests assume. Each shard installs the
visual-analysis set with `tools/ci/install_visual_python_deps.sh`, and the logs
the workflow writes into the checkout are ignored, because some tests require a
clean tree.

`.github/workflows/nightly-full-build.yml` is a scheduled coverage net
for a gap in per-PR CI: **`build.yml` does NOT `make all`.** It builds a
curated target set, and most `test/*.cpp` executables are only compiled
on demand by `ctest`. So a refactor that breaks a test file (a stale
include, a moved helper, an undeclared identifier) passes its own PR CI
and rots on `main` undetected until the next full build. Two such
breakages already slipped through this way — `test_mcp_server.cpp` and
`test_canvas_widget_shadow.cpp` (issue #2462, the systemic fix).

What it does:

- Triggers on a nightly `schedule:` cron (`13 9 * * *`, off-peak UTC)
  plus `workflow_dispatch:` for manual runs.
- Runs on GitHub-hosted `macos-26`, whose AppleClang matches the
  generation the header-weight line budgets are measured on (`macos-15`
  preprocesses the same headers to about 18% more lines), separate from the
  self-hosted M1 runners: a nightly must not compete with PR CI for the
  M1's 2 runners, and overnight latency is irrelevant for a sweep.
- Configures the **full tree** (`examples ON`, tests ON — no
  `-DPULP_BUILD_EXAMPLES=OFF`) with `-G Ninja`, and builds **everything**
  with `cmake --build … -- -k 0` (Ninja keep-going — `cmake` itself has
  no `--keep-going` flag), so one broken target does not mask the rest.
  The full build log is uploaded as an artifact.
- Selects Python 3.13 before the configure. The locked scikit-image has no
  wheel for 3.15, so with Homebrew's newest `python3` the picture-test install
  would fail. When a lock update adds that wheel, raise the version here and in
  `test_nightly_full_build_workflow.py` together.
- **A failing test fails the run** unless
  `tools/ci/nightly_known_failures.json` lists it: the exact ctest name, a
  `Generous-Corp/pulp` issue URL and an `until` date (inclusive). The hosted
  `macos-26` runner lacks the M1's GPU, installed fonts and registered AU
  components; a test that fails only for that reason needs an entry too. An
  expired entry excuses nothing, so fix the test or renew the date in a PR
  that says why. An entry runs 14 days at most (`added` to `until`). The
  report lists entries due for removal (passed three scheduled nightlies in a
  row, or absent from three in a row) and comments once on the entry's issue. Remove them,
  and remove an entry when its fix lands. A shard in which every test skipped
  is incomplete. `postsubmit.yml` calls this workflow without the gate.
- The first shard uploads `nightly-timing-tests` (kept three days): the
  heritage CPU budget, the audio reader wake-up and the graph pacing tests, with
  `COMMIT` and `SHA256SUMS`. The runner is a shared virtual Mac, so these timings
  follow its load; a quiet Mac can rerun them from the archive without a build.
  Take the archive only from a `schedule` run on `main`.
- The build uses the compiler cache of the last scheduled run on `main`, which
  the first shard uploads as `nightly-ccache` (kept three days)
  (`tools/ci/nightly_ccache.py`). Each shard's summary shows the hits, the
  misses and the build's minutes. A manual run reads that cache and leaves
  none; a tier that calls this workflow builds cold. When there is no usable
  cache, the step warns and the build is only slower, so keep the build budget
  sized for a cold build.
- On a **failed** run, opens or updates a single de-duplicated
  tracking issue and auto-closes it on the next green run — the same
  watchdog pattern as `auto-release-watchdog.yml` and
  `release-cadence-check.yml` (`permissions: issues: write`).

If you see the "Nightly full build is broken" tracker, a refactor broke
a test target PR CI never compiles, a test outside the known-failures list failed,
or the ctest step did not finish. Download
the `nightly-full-build-logs-shard-*` artifacts for the full failure list; the tracker
body names the tests still running when an unfinished run stopped.

Budget rules (the nightly was cancelled in 20 of 30 runs when its serial ctest
outgrew the reaper's 240-minute cutoff):

- ctest runs `-j` at the governed share (`governed-build.sh --probe-jobs`,
  capped at 4) with `--timeout 120`; never a whole-machine count.
- One runner cannot finish the suite: the hosted runner has 3 cores, and at
  -j3 the tests that configure and build whole trees slow each other 2-4x
  (`cmake-ios-*` went from 464-744 s serial to 1900-2200 s), so ctest ran out
  of its 95 minutes with 1,700 tests unrun. The suite is split into ctest
  shards (matrix `shard`, `CTEST_SHARDS`), each its own runner with
  its own full build; a final `report` job combines the shards' recorded
  statuses and owns the tracking issue. Add a shard rather than raising a
  budget when the suite grows; the repo is public, so hosted minutes are free.
- Never split tests across runners by number (`ctest -I k,,N`). Catch2 lists its
  cases in random order, so two builds give the same test different numbers;
  the nightly once ran 6,656 test names twice and left about as many out.
  `tools/ci/nightly_shard.py` splits by a hash of the test name, and its
  `covered` command fails the run when a test is in two shards or in none.
  Before citing a nightly as proof for one test, look that test up in the
  shards' JUnit.
- The first shard also runs `pulp-test-hot-reload` and `pulp-test-scripted-ui` in
  full (`tools/ci/own_ui_reload_suites.py`), because no required job does. A
  failed, skipped or missing case fails the night. When you add cases to either
  suite, raise its count there. The step goes with the last of Pulp's own UI.
- Each shard's `timeout-minutes` plus the report job's, plus 10 minutes of
  queueing, stays below `stale-run-reaper.yml`'s cutoff (the reaper counts from
  the run's start), so a slow run ends in a named step timeout and a filed
  tracking issue, not an anonymous reap.
  `test_nightly_full_build_workflow.py` fails if they drift. Do not raise the
  reaper's global cutoff to fit the nightly.
- The workflow is `workflow_call`-able for other tiers: output `result` (the
  report job's verdict; read it, since an all-skipped call reports success),
  input `report_issue` (default true) gating the tracking issue, a concurrency
  group keyed on `${{ github.workflow }}`, and per-shard JUnit artifacts
  `nightly-ctest-junit-shard-<k>`.
- The nightly reads ctest's JUnit file for each finished shard. When ctest
  stops before writing JUnit, the report uses the log to name tests still running.
- A shard fails when a selected test did not run, no test executed, or a failing
  test lacks a live entry in the known-failures list
  (`tools/ci/nightly_ctest_report.py known` per shard, then `decide` with one
  `--build`/`--test` pair per shard).
- The configure step creates the CMake file-api query first, so tests that read
  the reply do not configure the tree again inside ctest. A failed gallery
  comparison uploads `nightly-gallery-renders-shard-<k>`; renew the reference
  from those only after looking at them.
- `nightly-freshness-check.yml` files "Nightly full build has had no success in
  36 hours" when no run on `main` has succeeded in that time.
- The summary names every skipped test with a reason read from the shard's JUnit
  file (`summarize --junit`). A test that cannot measure something on the hosted
  runner should print `SKIP: ...` or `NOT MEASURED: ...` last, so the report can
  say why.
- A dispatch on a branch checks out full history; runs on `main` stay at depth 1.
  Several tests compare against `origin/main`, and with a shallow branch
  checkout they fail on the missing ref alone, which reads as a regression in
  the branch being proven.

## Webhook endpoint watchdog (`webhook-endpoint-watchdog.yml`)

Shipyard's daemons receive GitHub events over Tailscale Funnel on the
self-hosted Macs. A dead receiver is **indistinguishable from a quiet one**
unless somebody reads delivery history, which is why pulp's macbook webhook
sat returning `502` for **41 days** unnoticed: the Tailscale node had
re-registered as `…-pro-1` while the hook still pointed at `…-pro`, whose node
had gone offline. Every event-driven behaviour on that host was silently dead
the whole time.

This watchdog closes that hole on the same find-or-create / reopen / close
tracker pattern as the two above. It runs on a 30-minute schedule **in GitHub
Actions, deliberately not on the hosts** — a host-local check cannot report
that its own host is unreachable, so GitHub is the only vantage point that can
observe "I cannot reach this endpoint."

It flags an active hook when every sampled delivery failed, when no success
falls inside the grace window, or when there are no deliveries at all. It does
**not** flag a hook that fails only *some* event types: that endpoint is alive
and the cause is a payload-decode bug in the receiver — a different fix. Today
`workflow_job` and `check_suite` return `200` while `workflow_run` and
`check_run` return `400` across both repos, which is exactly that separate bug.

Reading webhooks is admin-scoped, so it prefers `RELEASE_BOT_TOKEN` and falls
back to `GITHUB_TOKEN`; an unreadable API opens the tracker saying so rather
than reporting healthy.

**Do not hand-edit a hook URL to fix a stale endpoint.** Shipyard's registrar
owns hook lifecycle (`src/registrar.rs`) and patches or re-creates hooks for the
repos the daemon is started with, recording them in
`daemon/registrations.json`. The durable repair is:

```sh
shipyard daemon refresh --repo <owner>/<repo> --repo <owner>/<other-repo>
```

Two things that bite:

- **Registration needs a verified tunnel.** `refresh` restarts the tunnel, so
  status immediately afterwards reports `tunnel=inactive · repos=—`. That is
  normal; give it a minute. Re-running `refresh` to "fix" it restarts the tunnel
  again and resets the clock — wait instead of retrying.
- **The registrar only manages hooks it created.** A hook it does not track (an
  older registration, or one from a renamed node) is left behind as an orphan
  pointing at a dead host — the 502 source, and the thing this watchdog reports.
  After a repair, list `repos/<repo>/hooks` and delete any URL that is not a
  daemon's current tunnel URL.

Check what a daemon actually serves with `shipyard daemon status` (it prints the
live tunnel URL plus `repos=…`). A daemon registered for a *different* repo
answers the request and ignores the events, which looks healthy from the outside.

### Linting workflow files locally

`actionlint` is **slow on Pulp's large workflows** — it shells out to
`shellcheck` for every `run:` block, and `build.yml` has many big ones,
so a local `actionlint .github/workflows/build.yml` can spin for many
minutes (observed at 338% CPU / 8+ min with no result). Do not wait it
out:

- Run `actionlint -shellcheck=` — the empty value disables the
  `shellcheck` integration. It still validates workflow YAML, action
  refs, and `${{ }}` expression syntax; it just skips the slow
  per-`run`-block shell linting.
- Or skip local `actionlint` entirely: `yamllint -d relaxed` locally is
  enough, and the CI **`Workflow lint`** job runs `actionlint`
  authoritatively on a fast Linux runner.

Never leave a runaway `actionlint` process behind.

## Stale run reaper (`stale-run-reaper.yml`)

`.github/workflows/stale-run-reaper.yml` is a scheduled janitor that
cancels stuck GitHub Actions runs. GitHub has no automatic cleanup of
runs that wedge, and that gap clogged Pulp's CI queue badly:

- **Hung runs** — Coverage runs sat `in_progress` for 2-7 hours when a
  healthy Coverage run takes ~1h. A hung job squats on a runner slot
  until GitHub's 6h default job timeout finally reaps it.
- **Orphaned queued runs** — runs sat `queued` for **5+ days**, waiting
  on a runner label or branch that no longer exists. A queued job that
  never starts never hits any timeout, so it waits effectively forever.

Both modes occupy the limited macOS-runner concurrency slots, and
everything queued behind them stalls.

What it does:

- Triggers every 30 minutes (`schedule:` cron `*/30 * * * *`) plus
  `workflow_dispatch:` with `in_progress_max_minutes` /
  `queued_max_minutes` inputs to override the thresholds for manual runs.
- Runs on `ubuntu-latest` — it only calls the GitHub API, no build.
  `permissions: actions: write` (required to cancel runs) + `contents: read`.
- Logic lives in `tools/scripts/stale_run_reaper.py` (tested by
  `test_stale_run_reaper.py`, run in workflow-lint). It pages through
  `actions/runs?status=in_progress` and `?status=queued` and cancels
  anything past the threshold via `runs/<id>/cancel`.
- **A refused cancel escalates to `runs/<id>/force-cancel`**, unless the
  run's head is still the head of an open PR (force-cancel also skips
  `always()` cleanup). A plain cancel answers 409 for a run whose jobs
  were never assigned; the old shell loop read every refusal as "likely
  already completed", so 13 runs sat `queued` for up to 45 days while it
  logged that line every 30 minutes (measured 2026-10-02).
- **GitHub-side phantoms:** a run that refuses cancel AND force-cancel
  with `Cannot cancel a workflow run that has not been queued yet` has
  zero jobs, and `DELETE` is refused too (403, App and personal token
  alike). It holds no runner and no concurrency group. The summary lists
  these in their own table and never counts them as cancelled; only
  GitHub Support can remove one. Do not burn calls retrying them by hand.
- **Age basis:** `in_progress` runs are aged from `run_started_at`
  (execution start), **not** `created_at`. `created_at` also counts
  queue time, so during a deep backlog a healthy run that queued for
  hours then started recently would look "hung" and be wrongly
  cancelled. `queued` runs never started, so `created_at` is their age.
- **Default thresholds: `in_progress` > 240 min (4h of *execution*),
  `queued` > 480 min (8h).** The slowest legit run — the cold nightly
  full build — executes ~2h, so the 4h cutoff is a 2x margin; nothing
  healthy is reaped.
- Never cancels its own run (skips `${{ github.run_id }}`); a failed
  cancel on one run never aborts the rest of the sweep; a `concurrency`
  group prevents two reaper runs from overlapping.
- Writes a step summary: runs scanned plus a table of every run
  cancelled (id, workflow, branch, age). If the reaper keeps reaping the
  same workflow, that workflow has a hang bug worth investigating — the
  summary history makes that visible.

If a stuck PR run vanishes unexpectedly, check the reaper's recent runs:
it cancels by age regardless of why a run wedged, so a job that
genuinely *executes* longer than 4h would be cancelled too. Bump the
threshold via `workflow_dispatch` if a one-off legitimately needs longer.

### Gotcha: a job with no `timeout-minutes` can hang the whole workflow

The reaper is the *backstop*, not the fix. The root cause of repeated
Coverage hangs was that `coverage.yml`'s `coverage` matrix job had **no
`timeout-minutes`** and one matrix leg (`macos`) routes to a self-hosted
runner pool via `PULP_COVERAGE_MACOS_RUNS_ON_JSON`. When that pool is
saturated the leg sits `queued` forever — a `queued` job never reaches
its steps, so step-level `continue-on-error` cannot help. The downstream
`coverage-diff-gate` has `needs: coverage` + `if: always()`, so it
cannot reach a terminal conclusion until *every* matrix leg ends; the
required `Diff coverage required` check then sat `queued` and the whole
Coverage run stayed `in_progress` for 4h+ until the reaper killed it.

Fix pattern (applies to any GH-Actions job, not just coverage):

- **`timeout-minutes` does NOT bound a QUEUED job — only a running one.**
  This is the trap (codex P1 on pulp#2521). `timeout-minutes` starts
  counting *after* a runner is assigned; a matrix leg routed to a
  saturated self-hosted pool that never gets a runner sits `queued`
  forever and the timeout never fires. Always set `timeout-minutes` on
  every job anyway — it is the correct backstop for the *running*-hang
  mode — but do not assume it covers the queued-hang mode.
- **For the queued-hang mode, add an explicit queued-job watchdog.**
  `coverage.yml`'s `coverage-queue-watchdog` job is the reference: it
  runs on `ubuntu-latest` (never self-hosted, so it itself can never be
  the stuck thing), starts after `classify` says native coverage is
  required (still no `needs:` on the matrix), and polls this run's own
  jobs via `gh api
  repos/{repo}/actions/runs/{run_id}/jobs`. If a `Coverage report (...)`
  leg has been `status==queued` past a grace window it cancels the whole
  run via `POST runs/{run_id}/cancel` (`permissions: actions: write`).
  There is **no public API to cancel a single matrix leg** — cancelling
  the whole run is the only option, and it is what the required gate
  needs anyway. Age queued legs from the **run's `created_at`** (`gh api
  repos/{repo}/actions/runs/{run_id}`): the jobs API exposes no per-job
  `queued_at`, and `created_at` is when every leg — including the queued
  one — was created. The watchdog must exclude its own job name from the
  scan or it will reap itself.
  - **Do not exit before native coverage legs exist.** The watchdog can
    start before `matrix-config` has materialized the `coverage` matrix.
    In that window the jobs API returns zero matching `Coverage report
    (..., Clang)` jobs; that means "not created yet", not "all coverage
    legs left queued". Track whether at least one required native leg has
    ever been observed, and only use `queued_legs == 0` as an early-exit
    condition after that observation. This exact bug left a later macOS
    coverage leg queued while newer main Coverage runs piled up behind
    the workflow concurrency group, keeping Codecov's main record stale.
  - **Scope the watchdog's job-name match to the REQUIRED legs only.**
    `coverage-queue-watchdog` matches a name that starts with `Coverage
    report (` AND ends with `, Clang)` — i.e. only the native `(macOS,
    Clang)` / `(Linux, Clang)` / `(Windows, Clang)` legs the required
    `Diff coverage required` gate depends on. A bare `Coverage report (`
    prefix match also catches `Coverage report (Android, Kotlin)`, the
    **advisory** Android lane. Reaping cancels the *whole run* (there is
    no single-leg cancel API), so matching an advisory leg would cancel
    the required gate too — even when native coverage would have
    succeeded. Match on a suffix that only the required legs carry
    (`, Clang)` here; the Android lane ends `, Kotlin)`).
  - **Tune the grace window from measured queue-wait data, not a
    guess.** `coverage-queue-watchdog`'s `QUEUED_GRACE_MINUTES` is
    **150** (was 25). Measured coverage-leg queue waits: median ~30 min,
    p90 ~52 min, max ~83 min under deep-queue load — and 89% of legs
    waited >= 25 min then ran and SUCCEEDED. A 25-min grace therefore
    false-cancelled the large majority of healthy coverage runs. 150 min
    sits comfortably above the ~83-min observed legitimate max, so the
    watchdog fires only on a leg genuinely orphaned by a dead/saturated
    pool. The poll window (`POLL_SECONDS` 60 × `MAX_POLLS` 160 = 160
    min) must exceed the grace, and the job's `timeout-minutes` (165)
    must exceed the poll window. A long grace is cheap: the watchdog
    still exits EARLY after it has observed a required native coverage
    leg and none remain queued, so in the common case it never runs the
    full window.
- **Pin a pure gate/aggregation job to a GitHub-hosted runner**
  (`ubuntu-latest` / `ubuntu-24.04`). A job that only downloads
  artifacts and runs a check must never queue behind a saturated
  self-hosted pool — if it does, `if: always()` cannot save it because
  the job still needs a runner to start.
- A `needs:` + `if: always()` job only reaches a conclusion once every
  upstream job is terminal; an upstream job stuck `queued` therefore
  hangs the gate transitively until the watchdog (or the slower
  repo-wide `stale-run-reaper.yml`) cancels the run.

Do not flip a `concurrency` block's `cancel-in-progress` to `true` to
"fix" a pile-up if `false` was a deliberate choice (e.g. coverage.yml
keeps `false` for Codecov's `after_n_builds` upload completeness,
pulp#1884). Per-job `timeout-minutes` plus the queued-job watchdog are
the correct fix; they bound runs regardless of `cancel-in-progress`.

### Gotcha: `coverage.yml` is gated on `classify` — touch the gate carefully

`coverage.yml` mirrors `build.yml`'s `classify` job (runs
`tools/scripts/classify_changes.py --mode=diff`, outputs
`native_build_required`). Skip-safe PRs (docs / planning `*.md` only —
classifier fails *closed*, any uncertainty → `true`) skip the
`coverage` matrix (210 min/leg); docs-only PRs also skip
`android-kotlin-coverage`. The Android Kotlin lane is additionally
guarded with `github.event_name != 'pull_request'`, so it never allocates
a runner on PRs. No coverage runner is allocated on a docs PR.

`coverage-diff-gate` is an **advisory PR signal**, named `Diff coverage
advisory`, and is not in protected main's required-check set. It may report red
without blocking queue admission, but it must still fail honestly when its
inputs or threshold fail.
It does not run at present: the workflow starts for a pull request only on
`auto_merge_enabled`, and the job leaves that event out. On that event the
coverage reports do go to Codecov, whose advisory `codecov/patch` check then
measures the diff. The fleet's landing path does not enable auto-merge, so for
those pull requests the pre-push build is the only measurement, and a push from
a gate host has none.
When it runs, it has `needs: [classify, coverage]` + `if: always() && github.event_name
== 'pull_request'`, and its first step ("Evaluate coverage gate
preconditions", id `gate_preconditions`) implements **exactly three
terminal cases**:

1. `classify.result != success` → `exit 1` (fail RED — the
   `native_build_required` output is untrusted; fail the advisory signal
   closed rather than guessing).
2. `native_build_required != 'true'` → `exit 0` (pass GREEN — the
   classifier approved a skip-safe PR; no coverage is owed).
3. `native_build_required == 'true'` AND `coverage.result != success`
   → `exit 1` (fail RED — the matrix was supposed to run and didn't).

Only when case 3's preconditions are met (native required + coverage
succeeded) does the step fall through; it sets a step output
`native_required` and every real diff-cover step below carries
`if: steps.gate_preconditions.outputs.native_required == 'true'`.

Critical: even though coverage is advisory, the OLD "all coverage XML missing →
pass GREEN" fallback is **unsafe** and was removed. For
`native_required == 'true'`, a missing/empty merged Cobertura XML now
hard-fails (`exit 1`) in both the merge step (`merge_cobertura` exit-2
all-missing sentinel → `exit 1`, not `exit 0`) and the `Run diff-cover`
step. Only the classifier-approved skip-safe path (case 2) gets an
exit-0 green with no coverage report. If you ever loosen this, you
re-open a false-green 75% diff-coverage signal.

### Gotcha: per-PR coverage is macOS-only — Linux/Windows/Android live in the nightly lane

`coverage.yml`'s `coverage` matrix is **event-conditional** (built by the
`matrix-config` job). Pulp's team actively tests on macOS, so per-PR
coverage measures the macOS development surface only:

- `pull_request` → macOS leg only.
- `push` (to main) + `workflow_dispatch` → full `{linux, macos, windows}`
  matrix, so the canonical main-branch head and manual runs keep a
  complete per-OS Codecov picture.

Linux / Windows / Android coverage on PRs is provided by the **nightly
`cross-platform-check.yml` lane**, which runs the full non-macOS build +
test every night and files (auto-closes) one tracking issue per broken
platform. Do NOT "restore" the per-PR 3-OS matrix thinking it regressed —
macOS-only on PRs is deliberate.

Consequences when touching `coverage.yml` or `coverage-diff-gate`:

- On PRs only the `coverage-cobertura-macos-<sha>` artifact exists. The
  Linux/Windows `Download Cobertura XML` steps fail and are tolerated by
  `continue-on-error: true`; `merge_cobertura.py` then writes a
  macOS-only XML. diff-cover gates the macOS-reachable surface — that is
  correct, not a bug.
- Platform-specific files (`**/platform/linux/**`,
  `**/platform/windows/**`, `android/**`, `*_linux.*`, `*_win*.*`) are
  ABSENT from the macOS XML, so diff-cover does not gate them per-PR.
  The `Note platform-specific paths…` step in `coverage-diff-gate`
  classifies the PR's changed files and appends a visibility note to the
  coverage PR comment listing them. It is a **note, not a block** — do
  not make it fail the gate (that would punish macOS-first velocity for
  code the nightly lane already validates).
- `Diff coverage required` keeps its exact name and pass/fail semantics
  for macOS-reachable code — it is still the REQUIRED branch-protection
  check.
- **`android-kotlin-coverage` must stay off PRs.** It is a separate
  Gradle/JaCoCo job, not part of the `matrix-config` native coverage
  matrix, so macOS-only PR coverage requires its own event guard:
  `github.event_name != 'pull_request' && native_build_required == 'true'`.
  A classify-only guard accidentally queues Android coverage on every
  code PR even though Linux/Windows/Android PR coverage moved to the
  nightly lane.
- **The `matrix-config` job MUST encode `runs_on_json` with `jq`'s
  `tojson`, never `tostring`.** The downstream `coverage` job consumes
  it via `runs-on: ${{ fromJSON(matrix.runs_on_json) }}`, so the field
  must hold valid JSON. `tostring` on a JSON *string* scalar (the
  default fallback, e.g. `"macos-latest"`) strips the quotes and emits a
  bare `macos-latest`, which `fromJSON` rejects — matrix expansion then
  breaks on every leg that resolved to a single scalar label. `tojson`
  always emits valid JSON: a string stays quoted, an array stays an
  array, an object stays an object.
- **@pulp/react Codecov uploads are split by event.** PRs that touch
  `packages/pulp-react/**` still build, test, and upload through the
  path-filtered `pulp-react-build.yml` workflow. Push-to-main and manual
  Codecov uploads for `@pulp/react` live in `coverage.yml` as
  `pulp-react-coverage`. Do not move the main upload back to
  `pulp-react-build.yml`: if the native Coverage run for a SHA is
  superseded before any OS legs upload, an independent React upload would
  advance Codecov's `main` branch record to a mixed React + stale-native
  snapshot.

## Prerequisites Check

Before running any CI command, verify the required tooling AND provider config exists:

```bash
# Required
test -f tools/local-ci/local_ci.py || echo "ERROR: local CI not found — is this a recent checkout?"
command -v shipyard >/dev/null || echo "ERROR: shipyard not installed (run ./tools/install-shipyard.sh)"
command -v gh >/dev/null || echo "WARNING: gh CLI not installed; GitHub-facing fallback/triage commands will be unavailable"

# Preferred (shared machine-global local CI config)
test -f "$HOME/Library/Application Support/Pulp/local-ci/config.json" || echo "WARNING: no shared local CI config — copy tools/local-ci/config.example.json there"

# Fallback (worktree-local legacy config)
test -f tools/local-ci/config.json || echo "WARNING: no worktree fallback config.json"

# Verify GitHub Actions runner routing. The local event-class JIT pool handles
# required macOS work; GHA-hosted handles Linux+Windows.
gh variable list -R Generous-Corp/pulp | grep -q '^PULP_DEFAULT_RUNNER_PROVIDER[[:space:]]*github-hosted' || echo "WARNING: PULP_DEFAULT_RUNNER_PROVIDER should be github-hosted"
gh variable list -R Generous-Corp/pulp | grep -q '^PULP_LOCAL_MACOS_RUNS_ON_JSON' || echo "WARNING: PULP_LOCAL_MACOS_RUNS_ON_JSON is missing; macOS build will use hosted macos-15"
gh variable list -R Generous-Corp/pulp | grep -q '^PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON[[:space:]]*local-only' || echo "WARNING: required macOS overflow is not the reviewed local-only sentinel"
gh variable list -R Generous-Corp/pulp | grep -q '^PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON' && echo "WARNING: Namespace macOS routing should be unset outside an explicit operator test" || true
```

If `local_ci.py` doesn't exist, the user likely has an older checkout. Tell them to pull latest main.

## Visual Harness Container

`ci/visual-harness.Dockerfile` and `.github/workflows/visual-harness.yml`
provide the deterministic visual-harness smoke environment. The Docker image
downloads the pinned Skia `chrome/m161` Linux release asset (from the
`danielraffel/skia-builder` fork — adds iOS/visionOS/mac-x86_64 slices the
upstream `olilarkin/skia-builder` omits), verifies its SHA-256, installs the
bundled Pulp fonts into fontconfig, and installs `skia-python==144.0.post2`
for the B.0 SkPicture byte-identity smoke. The skia-python pin intentionally
trails the C++ surface because the Python bindings ship one milestone behind
on PyPI; the C++ raster harness is the source of truth for goldens. The
workflow runs that Linux container and also runs the same pytest smoke on
macOS arm64 so the future canonical raster lane has a platform signal.

**Neither smoke job builds C++.** `linux-docker` and `macos-local` are pytest
lanes; only `layout-snapshots` builds `pulp-test-visual`, and it is macOS-only.
So a golden that must be verified on BOTH hosts cannot be produced by
`pulp::view::render_to_png`: that call resolves to CoreGraphics on Apple and to
Skia elsewhere, and the Linux lane has no Pulp build to call it with. The one
rasterizer that executes on both is the pinned `skia-python` wheel, which is
what `tools/harness/visual/raster.py` uses for fixtures declaring
`"driver": "declarative_raster"`. Adding a C++ raster to the Linux lane means
building Pulp plus Skia inside the container; budget for that before proposing
it.

**The cross-host byte-identity claim is measured, not assumed.** Both smoke jobs
run `tools/harness/visual/tests/test_raster_golden.py` as a named step (not just
as part of the directory sweep) and both publish the digest they computed via
`python -m tools.harness.visual.raster --fixture ...` with `if: always()`. The
committed golden was recorded on `darwin-arm64` and confirmed on
`darwin-x86_64`; the operating-system axis was unproven when it landed. A Linux
mismatch there is a real result, not a flake: record the Linux digest as a
per-platform expectation rather than regenerating the shared golden from
whichever host is currently red.

**Pin-drift guards (manifest is source of truth).** The Skia/V8 pin data is
hand-mirrored into several files; two mirrors are *tooling-consumed*, so a
hand-sync typo is a silent behavioural bug rather than a doc lag. When bumping
`tools/deps/manifest.json`, keep these in lockstep — all are enforced in CI
(`workflow-lint.yml`) and pre-push (`gates.sh`):
- `ci/visual-harness.Dockerfile` ← `tools/harness/visual/check_skia_pin.py`
- `external/skia-build/VERSION.md` digest table (documentation only — a
  missing fetcher-written asset stamp always forces verified re-download) and `DEPENDENCIES.md`
  Skia/Dawn/V8 version cells ← `tools/scripts/check_manifest_mirrors.py`
- `tools/harness/visual/pins.py` ← `test_skia_determinism.py`

For m153+, the pin checks are necessary but not sufficient: run
`tools/scripts/verify_skia_m153_capabilities.py --platform <matching-native-desktop-platform>
--skia-dir <generation>` against the exact stamped manifest generation so
`SkLogHandler` and Graphite's executor field are proven through the archive's
exported symbols. After the pin lands, each active Mac build host
must populate its own immutable SHA-addressed generation through the fetcher
and prove the second fetch is a no-download hit; do not rsync one runner's
checkout cache to another.

The required `macos` job builds QuickJS only, so V8-specific behaviour (choc's
V8 value bridge, the sealed provider's API contracts) is exercised only by the
darwin-arm64 leg of `release-path-pr-gate.yml`: the provider-identity and cube
capture step, then "Run [js_engine] suite against the sealed V8", which builds
just `pulp-test-group-script-view` with `PULP_JS_ENGINE=v8` and fails if the V8
identity case skipped. That leg is advisory, not a required check, so read it
on any V8 or choc change before landing.

The `macOS local smoke` job resolves `runs-on` from
`PULP_LOCAL_MACOS_RUNS_ON_JSON` first and falls back to hosted `macos-15` only
when the local selector variable is absent. On the persistent local runner,
this job deliberately uses the installed `python3.12` and a worktree-local venv <!-- toolchain-guard: skip names the installed interpreter on the persistent local runner -->
instead of `actions/setup-python`, because that action defaults to GitHub's
hosted `/Users/runner` toolcache path and can fail before tests start.

Use it when a fresh worktree has only `external/skia-build` headers/metadata
and no platform static libraries:

```bash
tools/harness/visual/docker-build.sh
docker run --rm -v "$PWD:/workspace" pulp-visual-harness
```

The wrapper defaults to the pinned Skia `linux-x64` lane (`linux/amd64`) and
keeps a reusable local buildx cache under
`~/.cache/pulp/visual-harness/buildx`. The Dockerfile also uses BuildKit cache
mounts for apt packages, the Skia release zip, and pip wheels, so repeated
runs on the same Mac/Ubuntu SSH host do not re-download the expensive inputs
unless the lock or digest changes. Override with `PULP_VISUAL_IMAGE`,
`PULP_VISUAL_DOCKER_PLATFORM`, or `PULP_VISUAL_DOCKER_CACHE` if a host needs a
separate cache namespace.

GitHub-hosted Ubuntu must create a `docker-container` Buildx builder before
calling the wrapper; the default `docker` driver on that image rejects
`type=local` cache export unless containerd image storage is enabled.

For macOS visual/layout jobs, do not use the combined `actions/cache` action
for `ccache` or FetchContent on the local self-hosted runner. Its home
directory persists between jobs, so GitHub cloud-cache saves can spend
20+ minutes uploading multi-GB compiler caches that the runner already has
locally. Use `actions/cache/restore` for GitHub-hosted fallback runners and
`actions/cache/save` only on non-PR `main` runs (`push` where the workflow has
a push trigger, or `workflow_dispatch` on `main` for manual cache seeding).
PRs should restore existing remote caches at most, not publish PR-scoped
ccache blobs.

The container is a reproducible smoke/developer environment. It does not
replace the future canonical arm64-darwin raster-golden gate.

## Language Correction

**IMPORTANT**: When a user says "push to main", "merge to main", or "land this", ALWAYS correct them:

> "I won't push directly to main — that bypasses review. Instead, I'll create a PR, run CI on it, and merge it if everything passes. This keeps main safe."

Then proceed with the `ship` workflow below.

## Runner Priority (hard rule)

**GitHub-hosted is the default runner provider** for Linux and Windows.
macOS uses the self-hosted fast-gate runner class declared in
`tools/scripts/runner_topology.json`. Namespace is not a
default PR-validation backend after the 2026-05-20 cost cutover. The
required branch-protection check on `main` is the literal `macos` context
published by the native matrix child (or the event-specific bootstrap when the
native child is absent). That name MUST NOT be renamed.

Routing variables (verify before debugging "stuck" macOS PRs):
- `PULP_DEFAULT_RUNNER_PROVIDER = github-hosted` (Linux/Windows default)
- `PULP_LOCAL_MACOS_RUNS_ON_JSON` must match the
  `tools/scripts/runner_topology.json` base-selector contract. For PR and merge
  events, `build.yml` replaces its legacy `pulp-gate-fast` discriminator with
  the applicable event-class label before assignment.
- `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON = local-only` (no Namespace overflow)
- `PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON` should be unset unless the operator is deliberately testing Namespace

`shipyard pr` is the authoritative ship path. Do NOT push empty commits to
retrigger a slow macOS check. If macOS is queued >45 min, inspect the
off-fleet queue-age watchdog plus host supervisor/lease state and exact
repository assignment; do not treat a runner census as a verdict.

## Pre-push rebase hygiene

The macOS runner pool has changed several times. Before pushing a branch
whose CI touches a macOS leg, rebase onto current `main` so it picks up
the latest workflow fixes and runner labels. Skia-sensitive tests should
still be gated on `PULP_HAS_SKIA`; different runner images may or may not
have the bundled Skia archive available.

Before pushing ANY branch whose CI touches a macOS leg
(`Build and Test`, `Sanitizer Tests`, `Coverage`, `Visual Harness`,
`Release-path PR gate`, `macos-15`, the direct `macos` context, etc.):

```bash
git fetch origin main
git merge-base --is-ancestor origin/main HEAD \
  || echo "AT RISK — your branch is behind main; rebase before push"
```

If you're behind, prefer rebase over cherry-pick — main moves fast
during cutovers, and a rebase picks up all relevant invariant fixes
(not just one):

```bash
git fetch origin main
git rebase origin/main
PULP_SKIP_PREPUSH=1 git push --force-with-lease
```

If a rebase conflicts and you can't resolve quickly, cherry-pick the
specific test gate(s) you need from main:

```bash
git fetch origin main
git checkout origin/main -- test/<the-file>.cpp
git commit -m "test(...): pull cross-environment gate from main"
PULP_SKIP_PREPUSH=1 git push
```

### Don't retrigger via empty commit

`.github/workflows/build.yml` runs with `concurrency.cancel-in-progress:
true`. An empty `git commit --allow-empty && git push` cancels whatever
work the previous SHA was doing — including macOS legs that were 80%
through — and slots the new SHA to the BACK of the Namespace concurrency
queue. The correct re-run pattern when CI hit transient breakage is:

```bash
gh api -X POST repos/Generous-Corp/pulp/actions/runs/<RUN_ID>/rerun
# or to rerun only failed jobs:
gh api -X POST repos/Generous-Corp/pulp/actions/runs/<RUN_ID>/rerun-failed-jobs
```

That keeps your SHA + queue position, only re-fires the failed legs.

### Display-name vs runner-name gotcha

For PR, Shipyard manual-dispatch, and merge-group native work, the macOS matrix
job itself has the literal display name `macos`; branch protection gates on
that direct context. Bootstrap jobs use the same name only when the native job
is absent and an `-unused` name otherwise. Do not rename either ownership path
while debugging runner routing.

### Verifying your branch isn't burning macOS runner time

### PR workflow concurrency is per-PR and event-gated

Every workflow triggered by `pull_request` or `pull_request_target` needs a
workflow-level concurrency group keyed by the PR number (falling back to
`github.ref`) and must set `cancel-in-progress` only for those PR events. This
lets a newer head release queued runner capacity without cancelling pushes to
`main`, merge-group entries, tags, releases, schedules, or manual dispatches.
Existing workflows with deliberate concurrency comments retain their documented
policy; audit new PR-triggered workflows for this block before adding them.

Each failed macOS leg consumes one of the scarce self-hosted runners and
queues every other PR behind your run. Before broadcasting "my CI is stuck",
inspect the exact job state and queue age, then the eligible hosts'
supervisor/lease/VM state and repository-visible assignment. An absent JIT
runner can mean healthy idle, while an organization-visible idle runner can be
phantom capacity.

If your branch's macOS leg is the only thing failing, rebase. If
multiple branches are failing on the same test, file an issue — that's
a real bug in main, not your branch.

### Cancel stuck previous-SHA runs to free the queue

When you rebase + force-push, the prior SHA's matrix runs are
cancelled by `concurrency.cancel-in-progress: true` automatically. But
if you HAD also kicked off rerun-failed-jobs on the previous SHA,
those rerun attempts can still consume runner minutes. Cancel them
explicitly:

```bash
gh api -X POST repos/Generous-Corp/pulp/actions/runs/<RUN_ID>/cancel
```

The default chain (`.github/workflows/build.yml` `resolve-provider` job):

```yaml
REQUESTED_PROVIDER:
  ${{ inputs.runner_provider             # explicit workflow_dispatch input
   || vars.PULP_DEFAULT_RUNNER_PROVIDER  # repo-level override
   || 'github-hosted' }}                 # hardcoded fallback
```

Priority order:
1. **macOS local GitHub runner** — `build.yml` reads
   `PULP_LOCAL_MACOS_RUNS_ON_JSON` into
   `EXPLICIT_MACOS_RUNNER_SELECTOR_JSON`. Do not copy a selector from this
   prose: use the exact value contracted in
   `tools/scripts/runner_topology.json` and verify it against the live repo
   variable with `runner_topology_check.py --mode=report`.
2. **GitHub-hosted Linux/Windows** — advisory; failures should be filed as platform issues and should not block a macOS-focused merge.
3. **Legacy SSH targets** — only when the user explicitly asks. Do not use `ssh ubuntu` or `ssh win` by default.

The `resolve_runs_on.py` optional-namespace mode must still honor explicit
selectors before checking `REQUESTED_PROVIDER`. Otherwise the local macOS repo
variable is ignored when the provider is `github-hosted`, and the required
`macos` gate falls back to hosted `macos-15`.

Build and coverage checkouts keep `lfs: false` even on macOS. The repo has
LFS attributes for historical Skia binary paths, but no current CI input is a
tracked LFS object; enabling checkout LFS on the reused self-hosted workspace
causes `git lfs install --local` to fail because Pulp already owns the
`pre-push` hook.

**Self-hosted macOS build dirs must stay isolated.** The local runner keeps
`build-*` directories between workflows. The ordinary `build.yml` matrix uses
`build-${{ matrix.key }}`, and `sanitizers.yml` uses `build-asan`,
`build-tsan`, `build-ubsan`, and `build-rtsan`. Do not collapse these back to
plain `build/`: a stale sanitizer `CMakeCache.txt` can leak flags such as
`-fsanitize=address` into the required macOS build and make unrelated
JavaScriptCore/host tests abort under ASan. `tools/scripts/test_workflow_build_dirs.py`
is wired into workflow-lint to keep this invariant machine-checked. CLI
delegation to helper binaries must resolve from the active build directory
(`build-${{ matrix.key }}` or the running CLI's sibling build tree), not a
hard-coded `build/` path; otherwise Linux catches missing helpers while warm
self-hosted macOS workspaces can mask the bug.

**PR validation excludes slow CTest labels.** The `build.yml` matrix always
excludes `validation` tests; on `pull_request` and `workflow_dispatch`
events it also excludes CTest tests labelled `slow`. Keep that conditional:
Shipyard PR validation arrives via `workflow_dispatch`, and slow configure
smokes can monopolize the self-hosted macOS runner. `tools/scripts/
test_workflow_build_dirs.py` asserts the label-exclude contract alongside
the build-directory invariant.

**Capability-history checks need the protected base in shallow checkouts.** A
depth-1 `pull_request` checkout contains GitHub's synthetic merge commit but not
its base parent. Before CTest, `build.yml` force-fetches the event-pinned
`pull_request.base.sha` into `refs/remotes/origin/main`; fetching moving current
main would compare against a different contract when main advances. Shipyard's
`workflow_dispatch` payload has no base SHA, so it retains the explicit main
fetch. `test_workflow_build_dirs.py` pins the workflow wiring and proves the
missing-base negative control plus the event-pinned repair with local shallow
repositories.

**GPU provenance checks need connected event ancestry, not detached objects.**
The GPU handoff and historical receipts intentionally validate old
`revision:path` identities and ancestor/last-owner relationships. Fetching each
SHA with `--depth=1` makes the objects readable but leaves them disconnected,
so it cannot satisfy those checks. The native `build.yml` job runs
`hydrate_gpu_provenance_commits.py`: it caps the checked-in Pulp revision set,
unshallows only the exact `GITHUB_REF` event history when required, and then
fails closed unless every named revision is a commit and an ancestor of HEAD.
The cap is a cardinality guard, not permission to truncate evidence. Keep its
accepted and rejected boundaries covered by
`test_hydrate_gpu_provenance_commits.py`, and raise the explicit bound with
headroom when legitimate closed handoff identities approach it; dropping or
coalescing latest-owner revisions would falsify provenance. The current bound
is 128 and the checked-in handoff plus independent probe receipt uses 65.
Do not replace that step with a fixed deepen count, a full all-refs clone, or
detached per-SHA fetches.

**macOS builds with the Ninja generator.** `build.yml`'s Configure step
passes `-G Ninja` on macOS only (Linux/Windows keep their default
generator). Ninja schedules parallelism better and is faster on the
warm/incremental builds the self-hosted M1 mostly does. Because the
self-hosted runners reuse `build-*` dirs (`clean: false`) and CMake
refuses to reconfigure a dir created with a *different* generator, the
Configure step recreates `$PULP_BUILD_DIR` when its cached
`CMAKE_GENERATOR` is not `Ninja` — so the first Ninja run on each runner
pays a one-time fresh-configure (the shared ccache stays warm). If you
add a new macOS build path, configure it with Ninja too, or it will
hit a generator-mismatch error against the warm dir.

### Overrides when you need them

- **Dispatch a build manually**: `runner_provider` defaults to
  `github-hosted` (Namespace is drained — `default: namespace` was the
  stale value that made every plain `workflow_dispatch` fail fast in
  `resolve-provider`). A plain dispatch routes Linux/Windows to
  GitHub-hosted runners; no `-f runner_provider` is needed:
  ```bash
  gh workflow run build.yml --repo Generous-Corp/pulp --ref <branch>
  ```
  Passing `-f runner_provider=namespace` will fail until the
  `PULP_NAMESPACE_BUILD_*_RUNS_ON_JSON` repo variables are restored.
- **Pin macOS to a local runner selector**: set
  `PULP_LOCAL_MACOS_RUNS_ON_JSON` at the repo level, or pass
  `macos_runner_selector_json` on a manual dispatch. Use the contracted label
  set in `tools/scripts/runner_topology.json`; do not maintain a second copy
  here.
- **Do not use Namespace overrides**: any remaining Namespace variable or mode is stale configuration and should be removed rather than worked around.

## Commands

### Legacy `local_ci.py ship [branch]`

Historical fallback only. The normal workflow for "ship this" or "push to
main" is `shipyard pr`, which owns PR creation, Shipyard tracking state,
validation, and merge-on-green.

Use this only when debugging the legacy local CI controller itself. It does
not provide the same Shipyard state discipline as `shipyard pr`.

The local CI video-proof tool carries its own npm lockfile. Check transitive
versions with `npm --prefix tools/local-ci ls <package> --all` and use the full
audit to check its dev dependencies. Run `npm --prefix tools/local-ci run
smoke-video-proof` on a host where Chromium can launch.

**Module layout (post-2026-05-17 R2-1 split):**
`tools/local-ci/local_ci.py` is the orchestrator; reusable seams have
been moved into sibling modules so newer code can import them without
pulling in the entire 11k-line file.

The authoritative extraction map is
`tools/local-ci/MODULE_MAP.md`. When touching local-CI extraction
boundaries, keep that map and `tools/local-ci/test_local_ci_contracts.py`
in sync so future code-motion PRs preserve the queue/evidence, target
preflight, source-prep, cleanup, and artifact-publishing contracts.

- `state_paths.py` — owns `state_dir()`, `queue_path()`, `results_dir()`,
  `logs_dir()`, `ensure_state_dirs()`, and the lock-path helpers.
- `normalize.py` — owns priority/validation/desktop normalization
  helpers (`normalize_priority`, `priority_value`,
  `normalize_validation_mode`, `normalize_desktop_*`, `default_desktop_*`,
  `parse_config_bool`, `infer_desktop_adapter`, `normalize_desktop_config`)
  plus the `PRIORITY_VALUES` constant.
- `git_helpers.py` — owns the git + time helpers used by the queue and
  evidence subsystems (`now_iso`, `current_branch`, `current_sha`,
  `git_root_for`, `resolve_git_ref_sha`, `short_sha`) plus the shared
  `ROOT` constant.
- `io_utils.py` — owns the I/O + locking utilities (`tail_lines`,
  `trim_line`, `atomic_write_text`, `image_change_summary`, `file_lock`)
  plus the `LockBusyError` exception. `image_change_summary` falls back
  to a SHA-256 file comparison when Pillow is missing so the test suite
  keeps running on stripped images.
- `footprint.py` — owns disk-footprint accounting helpers
  (`format_size_bytes`, `path_size_bytes`, `local_ci_state_footprint`,
  `describe_path_for_cleanup`). Used by `pulp ci-local status` and the
  cleanup paths to report how much disk the local CI state is using.
- `provenance.py` — owns provenance dict helpers (`normalize_provenance`,
  `provenance_summary`, `normalize_result`) carried on every job + result
  record. Pure functions, no I/O.
- `job_queue.py` — owns the queue persistence layer (`normalize_job`,
  `load_queue_unlocked`, `save_queue_unlocked`). Named `job_queue` (not
  `queue`) to avoid collision with the stdlib `queue` module. The
  lock-acquiring `load_queue` stays in `local_ci.py` because it pulls
  in the running-job reconcile state machine.
- `targets.py` — owns target enable/parse/resolve helpers
  (`enabled_targets`, `parse_targets_arg`, `resolve_targets`). Pure.
- `github_workflows.py` — owns the GitHub Actions workflow dispatch
  cluster: `GITHUB_ACTIONS_DEFAULTS`, `BUILTIN_GITHUB_WORKFLOWS`,
  `REPO_VARIABLE_FALLBACKS` constants + 11 resolver functions
  (`github_actions_settings_for_display`, `resolve_github_actions_settings`,
  `normalize_runs_on_json`, `resolve_workflow_runner_selector_json`,
  `resolve_workflow_dispatch_field_values`, `repo_variable_name_for_workflow_field`,
  `resolve_default_provider_for_workflow`, `resolve_workflow_field_value_and_source`,
  `resolve_workflow_dispatch_defaults`, `summarize_workflow_provider_defaults`,
  `resolve_cli_dispatch_field_values`). Pure resolution — the actual
  subprocess `gh-api` dispatch still lives in `local_ci.py`.
- `evidence_index.py` — owns the local-CI evidence index: result-to-evidence
  normalization, latest passing target records, evidence index persistence,
  branch/SHA grouping, and evidence summaries. Queue mutation, runner state,
  result creation, and target execution stay out of this module.
- `desktop_doctor.py` — owns desktop automation capability derivation,
  writable-artifact checks, WebDriver status probing, and doctor-check
  assembly. Keep CLI output formatting, desktop action execution, artifact
  persistence, and launch-adapter orchestration outside this module.
- `desktop_actions.py` — owns pure desktop action helper policy:
  action artifact path layout, interaction detection/summaries, coordinate
  parsing, view-tree click selection, inspector summaries, content-size
  mapping, screen-point mapping, default labels, and view-tree counts. Keep
  target execution, artifact persistence, report rollups, and OS-specific
  launch/probe helpers out of this module.
- `desktop_cli.py` — owns desktop automation CLI line fragments for status,
  config, action success, recent-run, proof, publish, and cleanup output. Keep
  target execution, artifact persistence, report rollups, proof selection, and
  desktop action policy out of this module.

All original symbols are re-exported from `local_ci.py`, so any old
`mod.state_dir()` / `mod.normalize_priority()` / `mod.current_sha()` /
`mod.file_lock(...)` / `mod.BUILTIN_GITHUB_WORKFLOWS` /
`mod.collect_evidence_groups(...)` test patch keeps
working — but new code should import directly from the sibling module
to avoid the god-module dependency.

```bash
# Legacy fallback only
python3 tools/local-ci/local_ci.py ship [branch]

# Ship to a develop branch (for multi-piece features)
python3 tools/local-ci/local_ci.py ship [branch] --base develop/package-manager
```

**Develop branch workflow:** When working on complex features that use a `develop/*` integration branch, PRs target the develop branch instead of main. The develop branch itself merges to main at phase boundaries. Use `--base` to specify the target.

### `run [branch]` — Just validate, no PR

Run local CI on the current branch without creating a PR or merging.

```bash
python3 tools/local-ci/local_ci.py run [branch]
python3 tools/local-ci/local_ci.py run [branch] --smoke
```

If you pass a branch name explicitly, `run [branch]` resolves that branch tip to an exact SHA before queueing. It must not silently reuse the launching checkout's `HEAD`.

Queueing now performs a submission preflight before the job is recorded:
- prints the queued worktree root, current cwd, config path/source, and per-target host intent
- rejects accidental wrong-root launches by default
- rejects obviously unreachable SSH targets by default when they have no fallback path

Override flags exist for deliberate exceptions:

```bash
python3 tools/local-ci/local_ci.py run [branch] --allow-root-mismatch
python3 tools/local-ci/local_ci.py run [branch] --allow-unreachable-targets
```

For SSH targets, `run` uploads the exact queued SHA as a git bundle before validation, so Ubuntu and Windows do not need that branch tip to be visible on the host ahead of time.
Use `--smoke` for a fast clean install/export preflight when you want early signal before paying for the full test matrix. Smoke runs are explicitly labeled as `validation=smoke`.
If you queue a newer SHA for the same branch, targets, and validation mode, older pending work is superseded automatically.

Useful queue controls:

```bash
python3 tools/local-ci/local_ci.py run [branch] --targets mac
python3 tools/local-ci/local_ci.py run [branch] --smoke --targets windows
python3 tools/local-ci/local_ci.py enqueue [branch] --priority low
python3 tools/local-ci/local_ci.py bump <job-id> high
python3 tools/local-ci/local_ci.py logs <job-id> --target windows
python3 tools/local-ci/local_ci.py evidence [branch]
```

If the task needs GUI/session proof instead of pure build/test validation, use the desktop automation surface on the same controller:

```bash
python3 tools/local-ci/local_ci.py desktop install mac
python3 tools/local-ci/local_ci.py desktop doctor windows --json
python3 tools/local-ci/local_ci.py desktop smoke mac --bundle-id com.apple.TextEdit --label textedit-smoke
python3 tools/local-ci/local_ci.py desktop inspect mac --command '/path/to/pulp-ui-preview' --pulp-app-automation
python3 tools/local-ci/local_ci.py desktop click mac --command '/path/to/pulp-ui-preview' --click-view-id bypass-toggle --capture-ui-snapshot --pulp-app-automation
python3 tools/local-ci/local_ci.py desktop inspect windows --command 'notepad.exe' --label notepad-inspect
python3 tools/local-ci/local_ci.py desktop click windows --command 'notepad.exe' --click 885,18 --capture-before --label notepad-maximize
python3 tools/local-ci/local_ci.py desktop inspect mac --command './build-desktop-automation/examples/ui-preview/pulp-ui-preview' --source-mode exact-sha --sha <commit-sha> --prepare-command 'cmake -S . -B build-desktop-automation && cmake --build build-desktop-automation --target pulp-ui-preview' --pulp-app-automation
python3 tools/local-ci/local_ci.py desktop config set target.mac.webview_driver true
python3 tools/local-ci/local_ci.py desktop config set target.mac.webdriver_url http://127.0.0.1:4444
python3 tools/local-ci/local_ci.py desktop config set target.mac.debug_attach true
python3 tools/local-ci/local_ci.py desktop recent mac
python3 tools/local-ci/local_ci.py desktop proof windows --action inspect --source-mode exact-sha --sha <commit-sha>
python3 tools/local-ci/local_ci.py desktop publish mac --limit 5 --label mac-gallery
```

Desktop adapter truth:
- `macos-local`: local logged-in session, supports `--bundle-id` and Pulp-owned direct-app automation.
- `linux-xvfb`: `xvfb-run` GUI lane, currently `--command` + `--pulp-app-automation` for richer interaction.
- `windows-session-agent`: Scheduled Task + target-side PowerShell agent in a logged-in desktop session; supports generic `window-capture` smoke/click/inspect for normal desktop apps and reserves `--pulp-app-automation` for ViewInspector/UI-selector lanes.
- Optional WebView/debug tiers are opt-in config, not implied adapter behavior. Use `desktop status` / `desktop doctor` to confirm `optional_capabilities` before assuming `webview_dom`, `debug_attach`, `video_capture`, or `frame_stats`.

Exact-SHA desktop source guidance:
- Use `--source-mode exact-sha` when the GUI proof must match one specific commit instead of the mutable live checkout.
- Pair it with `--prepare-command` when the binary or assets must be built inside the prepared root before launch.
- Exact-SHA desktop runs persist additive provenance in `manifest.json` under `source.*` and attach `artifacts.prepare_log` when a fresh prepare step runs.
- Treat exact-SHA desktop mode as a `--command` workflow unless the adapter explicitly documents stronger support.
- Use `desktop proof` instead of ad-hoc bundle inspection when you need the latest successful GUI proof for one target/action/SHA.

### `check <PR#|URL|latest>` — Validate an existing PR

Run CI on an existing PR by number, GitHub URL, or "latest".

1. If `latest` → use `gh pr list --limit 1 --json number` to get the most recent PR
2. If URL → extract PR number from the URL
3. Fetch the PR's head branch: `gh pr view <number> --json headRefName`
4. Checkout that branch locally
5. Run local CI: `python3 tools/local-ci/local_ci.py run <branch>` or `python3 tools/local-ci/local_ci.py check <PR#> --smoke` for a fast preflight
6. Post results as a PR comment via `gh pr comment`

### `list` — Show open PRs

Show open PRs with summaries so the user can pick one to check or merge.

```bash
gh pr list --json number,title,author,headRefName,createdAt,labels --template '{{range .}}#{{.number}} {{.title}} ({{.headRefName}}) by {{.author.login}} {{timeago .createdAt}}{{"\n"}}{{end}}'
```

### `status` — Queue, live target state, and VM status

```bash
python3 tools/local-ci/local_ci.py status
```

While a job is still running, `status` can show live target state for the active job, for example `mac=pass, ubuntu=pass, windows=running`. Quiet phases should now surface heartbeat and idle/liveness hints instead of looking dead by default.

### `logs [job]` — Tail a saved target log

```bash
python3 tools/local-ci/local_ci.py logs <job-id> --target windows
```

Use this when a target looks slow or stuck. The logs come from the machine-global CI state directory, so you can inspect a running job without manual SSH.

When you need to reproduce an intermittent failure locally before spending another full CI run, use:

```bash
tools/scripts/repeat-until-fail.sh 100 -- ctest --test-dir build -R "<test name>" --output-on-failure
```

### `evidence [branch]` — Show last-good exact-SHA target evidence

```bash
python3 tools/local-ci/local_ci.py evidence
python3 tools/local-ci/local_ci.py evidence feature/my-branch --limit 3
```

Use this when a branch has been validated through narrow reruns and you need to know what is already proven without rerunning targets that already passed on the same SHA.

## Active CI Incident Loop

Do not treat a running CI job as something to check later. When a local CI job is active, one agent should own the monitoring loop and one agent or process should work the likely fix path locally as soon as a failure becomes actionable.

Required behavior while a job is active:
- Poll `python3 tools/local-ci/local_ci.py status` proactively.
- Tail `python3 tools/local-ci/local_ci.py logs <job-id> --target <name>` as soon as a target fails or looks stuck.
- Send user updates without waiting to be asked when a target changes state, a failure appears, or a rerun is queued.
- If one target has already failed, stop treating the rest of that job as the only source of truth. Start local repro or code inspection immediately when the failure is actionable.
- Once a failure is actionable, parallel work is required unless it would contend with the same host or invalidate the active run. Keep one CI owner watching the hosts and one local loop reproducing or patching the likely issue.
- Do not sit idle waiting for unrelated targets to finish if the first failing target already tells you what to investigate.
- Never rerun a target that already passed on the exact same SHA unless the prior result is untrustworthy or the environment changed.
- If only part of the matrix is stale, rerun only that subset of targets.
- Once the failure surface is isolated, prefer the minimum sufficient proof instead of a symmetric rerun. If macOS and Ubuntu already passed on the current head and only Windows changed or failed, rerun Windows only.
- A direct exact-SHA validation on one target is acceptable merge evidence for that target. Do not invalidate earlier same-SHA passes on other targets just because they came from a different run.
- Use `validation=smoke` before full CI when the risk is install/export/build structure rather than runtime test behavior.
- Treat `all targets on one SHA` as a goal, not a reason to blindly rerun already-green same-SHA targets.
- On persistent local/self-hosted targets, prefer prepared same-SHA reruns for narrow follow-up validation and make `prepared=clean` vs `prepared=reused` visible in status/logs.
- Prefer the shared machine-global CI config (`state_dir()/config.json`; on macOS `~/Library/Application Support/Pulp/local-ci/config.json`) so every worktree sees the same host map by default.
- Treat worktree-local `tools/local-ci/config.json` as a fallback or temporary override only. Hostnames and `repo_path` values can drift between worktrees.
- Pay attention to the submission preflight. If it says the cwd git root and queued worktree root differ, stop and fix that unless the mismatch is intentional.
- If preflight reports shared-state vs worktree-local config drift for the selected targets, treat that as a real warning, not cosmetic noise.
- For Windows SSH validation, prefer the configured target whose non-interactive PowerShell context resolves `git`, `cmake`, and `ctest`. Do not encode developer-specific host aliases in shared instructions; keep the selection criteria generic and environment-driven.
- If a dead runner left behind a stale Windows validator, let the queue reclaim that specific remote validator before starting fresh work; treat that cleanup as part of the truthful narrow-rerun path, not as ad hoc manual SSH.
- If a stale same-host job is still compiling an obsolete SHA or path, stop that stale process tree before spending more time diagnosing contention on the current run.

Minimum incident response once a failure is visible:
1. Capture the failing job id, target, SHA, validation mode, and first failing test/build step.
2. Decide whether the failure is infrastructure, environment drift, or a likely code/test issue.
3. If actionable, begin the fix or repro loop immediately instead of waiting for the whole matrix to finish.
4. Queue the narrowest truthful rerun needed after the fix.
5. Close the loop with a short status update that says what failed, what is being tried now, and what still remains.

### Gotcha: stop a leftover CI-watch Monitor by the Monitor's task id, not the agent's

When an agent spawns a background Monitor (or a poll loop) to watch a PR's check-runs, that Monitor is a **separate task** from the agent. After the agent's work finishes, the Monitor keeps running — re-emitting "agent completed" events and burning shared REST quota polling `commits/<sha>/check-runs` — until its until-condition is met or it is explicitly stopped.

To stop a leftover Monitor: `TaskStop` **the Monitor's own task id** (the still-running poll-loop task — visible in the task list as a `local_bash` task). Do NOT `TaskStop` the agent's id: once the agent has finished it is already `completed`, so `TaskStop <agent-id>` fails with `not running (status: completed)` and the Monitor keeps going. The agent id and the Monitor id are different — target the Monitor.

### `cloud run [branch]` — Trigger GitHub Actions

Trigger cloud CI only when cloud CI is actually needed, for example
workflow-semantics changes, release validation, or a neutral-host confirmation
that local CI cannot provide. Prefer the built-in `pulp ci-local cloud ...`
surface instead of raw `gh workflow run`:

```bash
pulp ci-local cloud workflows
pulp ci-local cloud defaults
pulp ci-local cloud history
pulp ci-local cloud compare build
pulp ci-local cloud recommend build
pulp ci-local cloud run build <branch>
pulp ci-local cloud run validate <branch>
pulp ci-local cloud run docs-check <branch> --provider namespace
```

### `cloud status` — Check GitHub Actions

```bash
pulp ci-local cloud status
pulp ci-local cloud status latest --refresh
```

`cloud defaults` is the companion visibility command when you need to see the
current effective workflow/provider defaults and where Namespace selectors are
coming from before dispatching a run.

`cloud history`, `cloud compare`, and `cloud recommend` are the next visibility
layer when you need saved timing/provider evidence from earlier runs. Any cost
number shown there is `estimated; verify provider pricing`.

Use raw `gh workflow run` / `gh run view` only as a fallback when debugging the
GitHub side of the operator surface itself.

Provider truth rules:
- If a Namespace cloud dispatch fails before any matrix leg starts, inspect the GitHub run annotations and `resolve-provider` job result before blaming repo code.
- Treat provider CLI health, GitHub dispatch health, and provider billing/spend gates as separate failure surfaces.
- If cloud dispatch is blocked by billing or provider control-plane issues, cut over to the narrowest truthful local/SSH proof instead of retrying the same blocked dispatch loop.

## Configuration

Config is machine-global by default at `state_dir()/config.json` (on macOS `~/Library/Application Support/Pulp/local-ci/config.json`).
`tools/local-ci/config.json` is the gitignored fallback, and `PULP_LOCAL_CI_CONFIG` overrides both.
Template at `tools/local-ci/config.example.json`.

Key fields:
- `targets.mac.enabled` — run local Mac validation (default: true)
- `targets.ubuntu` — SSH target for Linux validation
- `targets.windows` — SSH target for Windows validation
- `targets.<name>.host` — primary SSH host alias
- `targets.<name>.fallback_host` — optional secondary SSH host alias if the primary is unreachable
- `targets.<name>.utm_fallback` — optional UTM VM to boot only if SSH hosts are unreachable
- `targets.windows.cmake_generator` / `targets.windows.cmake_platform` — optional Windows CMake generator settings; if `cmake_platform` is omitted the runner infers `ARM64` vs `x64` from the remote host
- `targets.windows.cmake_generator_instance` — optional explicit Visual Studio instance path; if omitted the runner prefers a full VS install over `BuildTools` when both exist
- `defaults.priority` — default queue priority for `run` and `enqueue`
- `defaults.ship_priority` — default queue priority for `ship`
- `defaults.check_priority` — default queue priority for `check`
- `github_actions.repository` — optional `owner/repo` override for cloud commands
- `github_actions.defaults.workflow` — default workflow key for `cloud run`
- `github_actions.defaults.provider` — default cloud runner provider
- `github_actions.defaults.wait_poll_secs` — cloud wait polling interval
- `github_actions.defaults.match_timeout_secs` — dispatch-to-run match timeout

Keep hostnames and VM names local. Shared repo docs and skills should describe how to choose a target, not which personal alias to use.

## Documentation

Full setup guide: `docs/guides/local-ci.md`
SSH key setup for Windows/Linux VMs: `docs/guides/local-ci.md` § "Set up SSH keys"

**Docs-site CI workflows:**

- `.github/workflows/docs-deploy.yml` — builds + deploys the Pulp docs
  site to GitHub Pages. As of #577 PR 4 this is **MkDocs Material only**:
  the legacy `tools/build-docs.py` generator and the
  `use_legacy_generator` workflow_dispatch fallback have both been
  deleted. Rollback, if ever needed, is via `git revert` of the
  deletion commit, not a runtime toggle. Pagefind is gone (Material
  ships its own built-in search). The workflow also invokes
  `tools/build-api-docs.sh`, which pulls the current SDK version from
  `CMakeLists.txt` and injects it into Doxygen's `PROJECT_NUMBER`.
- `.github/workflows/docs-material.yml` — parallel MkDocs Material build
  (PR-only preview) added under #577 PR 1 and extended in PR 2 to build
  Doxygen + merge `api/` into the artifact and run the
  `tools/mkdocs_hooks.py` pre-build drift checks (`docs_generate.py
  check` + `check-docs-consistency.py`) plus the URL-flatten hook. Runs
  on `pull_request` and `push` when the same docs paths change.
  **No deploy** — uploads `build/site-material/` as a 14-day artifact
  for visual review. Kept as a PR-lane preview after PR 3 so reviewers
  see rendered output before it hits production.

## Required-check ruleset (issue #462)

The branch-protection ruleset for `main` is checked into the repo at
`.github/rulesets/main-protection.json` so drift between the GitHub
ruleset UI and repo intent is visible in PR review. Pattern inspired
by [Astral's ruleset-as-code approach](https://gist.github.com/woodruffw/643a6cf70ad72d404ce6f9f333181cf8).

**Fast lane — required (blocks merge):**

- `macos` — macOS build+test leg of `.github/workflows/build.yml`
- `Enforce version & skill sync` — `.github/workflows/version-skill-check.yml`
- `Build + prove + (owner-gated) deploy`
- `Vellum freeze` — `.github/workflows/vellum-freeze-check.yml`
- `Vellum trusted freeze` — status posted by `.github/workflows/vellum-trusted-gate.yml`
- `drift-fast` — `.github/workflows/drift-fast.yml` (hosted, configure-only drift checks)

`vellum-routing-contract` is a separate evidence-producing check. It executes
the closed repository-qualified Pulp/Vellum router suite on relevant PRs and on
every push to `main`. Once `.github/vellum-ownership.json` contains an accepted
exact-route expansion, the push-main run uploads the tiny, digest-bound
`pulp-vellum-routing-contract-execution` artifact consumed by Vellum's release
verifier. A green PR run is not a substitute: release evidence requires the
exact Pulp merge commit, a `push` event on `main`, and the matching run receipt.

**`linux` and `windows` are NOT required** — they are advisory GitHub-hosted
lanes. Verify the live list rather than trusting any doc, and read the right
surface:

```sh
ghapp api repos/Generous-Corp/pulp/branches/main/protection \
  --jq '.required_status_checks.contexts'
```

Enforcement lives in **classic branch protection**, not in a ruleset: the only
branch ruleset (`main-merge-queue`) carries a `merge_queue` rule and no
`required_status_checks` rule, so `gh api …/rulesets` reads as "nothing is
required" and has already caused a required check to be written off as
advisory. GitHub honours both surfaces; `ruleset-drift-check.yml` unions them.

The three platform names are intentionally declared as **stable aliases**
so the merge contract survives runner-provider swaps (github-hosted ↔
namespace). The concrete context strings in `build.yml` today resolve
to e.g. `macOS (ARM64) [namespace]`, which is not stable; landing the
alias layer is part of #462.

**Slow lane — advisory (does NOT block merge):**

- `AddressSanitizer (macOS ARM64)`
- `ThreadSanitizer (macOS ARM64)`
- `UndefinedBehaviorSanitizer (macOS ARM64)`
- `RealtimeSanitizer (Linux x86_64, Clang 20)`

These run via `.github/workflows/sanitizers.yml`: ASan, TSan and UBSan on the
nightly schedule and `workflow_dispatch`, RTSan on `workflow_dispatch` only. They are tracked in the checked-in JSON under `advisory_status_checks`
for visibility/drift, never inside `rules[].required_status_checks`.

**Drift enforcement:** `.github/workflows/ruleset-drift-check.yml` runs
on PR (when `.github/rulesets/**` changes) and weekly on cron. It reads **both**
live surfaces — the named ruleset and classic branch protection, the latter from
`/branches/main` because the workflow token gets a 403 from
`/branches/main/protection` — and diffs
their union against the checked-in JSON. PR runs post/update a single comment;
the cron job fails loudly on drift so it shows up as a red check on `main`.

A missing ruleset is **not** drift by itself: the contract may live entirely in
classic branch protection, which is the case here. An unreadable surface (a
failed read, or an answer without the list of checks) **is** drift, deliberately,
so it can never be mistaken for "nothing is required". Reading only
`/rulesets` is what kept this check red on cron from 2026-07-14 onward while the
real contract was intact.

**Making a change to required checks:** always edit the JSON first, open
a PR, and let the drift-check workflow confirm the plan. Then mirror the
change in the GitHub ruleset UI (or reapply via `gh api PUT`). Never edit
the live ruleset in isolation — the next scheduled drift run will fail.

### Required checks live in TWO places — check both before calling one advisory

`main`'s merge contract is enforced by **classic branch protection**, not only
by rulesets. Reading `gh api repos/{owner}/{repo}/rulesets` alone is how you
reach the wrong conclusion that a red check is harmless: the only branch ruleset
is `main-merge-queue`, which carries a `merge_queue` rule and **no**
`required_status_checks` rule at all. The actual required contexts come from:

```sh
ghapp api repos/Generous-Corp/pulp/branches/main/protection \
  --jq '.required_status_checks.contexts'
```

which today returns `macos`, `Enforce version & skill sync`, `Build + prove +
(owner-gated) deploy`, `Vellum trusted freeze`, `Vellum freeze`, `drift-fast`,
`workflow-lint`, and `review-verdict`. Never
describe a check as non-blocking, or propose deleting it, on ruleset evidence
alone.

Two consequences worth knowing. `.github/rulesets/main-protection.json`
declares a ruleset named `main-protection` that **does not exist live**; its
required contexts are enforced by classic protection, and
`ruleset-drift-check.yml` compares the two. And a PR whose only red checks are
Vellum ones is genuinely **not mergeable**, even though nothing in the ruleset
says so; arming auto-merge on it is safe but will simply wait.

### The three red Vellum rows are one failure, not three broken checks

`Vellum freeze`, `Trusted base executor`, and `Vellum trusted freeze` appearing
red together is the normal shape of a *single* freeze-check failure:

| Row | Source | Required? |
|---|---|---|
| `Vellum freeze` | job in `vellum-freeze-check.yml`, on `pull_request` | **yes** |
| `Trusted base executor` | job in `vellum-trusted-gate.yml`, on `pull_request_target` — re-runs the same check from the trusted base | no |
| `Vellum trusted freeze` | the commit status `Trusted base executor` posts, *and* the `merge_group` job name | **yes** |

So `Vellum trusted freeze` legitimately shows up twice in `gh pr checks` — once
as the posted status, once as the `merge_group` job skipped on a `pull_request`
event. Fix the underlying freeze-check failure and all three clear together.

The `Vellum freeze` job also runs `vellum_ui_drift_report.py` as a
`continue-on-error` step. It lists transferred UI paths that are not frozen and
differ from the export receipt blobs. A listed path never turns the job red;
only an unreadable input (exit 2) shows as a failed step.

The usual cause is a change to a `framework-authoritative-transferred` slice
with no matching change event under `.github/vellum-change-events/`. The
diagnostic names each uncovered slice, the changed paths behind it, and the
`disposition` values available; reproduce it locally rather than reading CI logs:

```sh
python3 tools/scripts/vellum_freeze_check.py \
  --source-head HEAD --output /tmp/vellum-outbox.json
```

`--base` defaults to the fork point (`git merge-base origin/main HEAD`), which
is the comparison CI performs. Passing `--base origin/main` instead diffs
against the base-branch *tip*, so every change event that landed on `main`
after you forked reads as a deletion — the checker then fails where the gate
passes. Override `--base` only to reproduce a specific CI comparison.

This boundary is deliberate infrastructure, not ceremony — it keeps Pulp changes
to extracted components ingestible by `Generous-Corp/vellum`. Do not "green it
up" by weakening the check or by writing a `pulp-only` disposition you cannot
justify; the rationale field is the artifact that makes a later ingest decision
possible. `docs/contracts/vellum-extraction-freeze.md` is the contract.

**If `Vellum freeze` passes but `Trusted base executor` fails, first check
whether the PR is merely behind `main`.** The two jobs run the same check, so
disagreement can be a base-resolution artifact rather than a content problem.
The trusted gate evaluates a **locally constructed merge result** for this
reason: `base.sha` is the
base-branch *tip*, so diffing it against the raw branch head reports every file
that landed on `main` after you forked as *deleted by your PR* — and an outbox
event someone else added then trips `Vellum outbox events are append-only;
modify/delete/rename is forbidden` against an author who deleted nothing. A
The workflow fetches and verifies the exact API-resolved PR head, then trusted
base code constructs a two-parent candidate from that head and the checked-out
protected-main commit. It never consumes GitHub's `refs/pull/N/merge`, because
that synthetic ref can retain an older first parent while a PR is `BEHIND`.
A genuinely conflicted PR fails local merge construction and is reported as
such, rather than as a freeze violation.

**Do not merge `main` into the branch to clear it.** That was the workaround
before the gate evaluated the merge result; it no longer fixes anything, and
each merge rewrites the head, cancels in-flight validation and starts another
full lane — against a `main` that moves hourly it never converges. If the two
jobs still disagree, re-run the trusted gate rather than moving the branch.

The `pull_request_target` + `statuses: write` shape on the trusted gate is
intentional and safe as written: it checks out literal protected `main` with
`persist-credentials: false`, proves that commit is still the live PR base
before minting secrets, executes **only** trusted-checkout scripts, and adds the
PR head as a worktree that is read as data and never executed. Preserve all
four properties when editing that workflow — running anything out of
`$proposed_tree` would hand a fork PR the Vellum reader credentials.

CodeQL treats a checkout ref carried through a preceding step output as
untrusted in a privileged workflow, even when that step resolved the live
`base.sha` through the API. Keep the privileged checkout ref a literal
`refs/heads/main`, restrict the trigger and resolved PR target to this
repository's `main`, accept manual dispatch only when the workflow itself was
loaded from `refs/heads/main`, and compare the checked-out commit to the
resolved live base SHA before minting any secret-bearing token. A mismatch is a
fail-closed main-advanced race and should be re-run; never restore a PR-derived
checkout ref to avoid that retry.

### `merge_group` belongs ONLY on workflows that produce a required context

A queue entry re-runs every workflow that declares `merge_group:`. The live
build window is configurable, so any
workflow on `merge_group` whose contexts are **not** required sets the drain
rate while being unable to affect the merge decision. Nine workflows once fired
per entry when only five could gate; two of the extras (`Validate examples
(macOS)`, `GPU audio proof (macOS, real WebGPU)`) claimed a self-hosted macOS
runner each, competing with the required `macos` gate for the same three-Mac
pool. Symptom: 87 queued runs against 9 in progress, studio runners idle, head
entry's runs all stuck `queued`. Adding Macs cannot fix that.

The invariant, in both directions:

- **On `merge_group` ⇔ one of the workflow's job names is a required context.**
  Adding it elsewhere throttles the queue for no gating value.
- **Never remove `merge_group` from a workflow whose context IS required** — a
  required check that never reports on a merge group leaves entries unresolvable
  and wedges the queue permanently. That is strictly worse than slow.

Check before editing a trigger, and trust neither the comments nor this list:

```sh
ghapp api repos/Generous-Corp/pulp/branches/main/protection \
  --jq '.required_status_checks.contexts[]'
```

Three workflows carried comments asserting they ran a "required" check on merge
groups when none of their job names was required — that drift is what made the
queue slow, so re-verify rather than believing the comment.

Dropping `merge_group` costs no PR-time signal: those workflows keep
`pull_request` and still run on every PR. They just stop re-running against a
merged result they cannot gate.

### Diagnose a stalled queue from its active build window

`tools/scripts/merge_stall_watchdog.py` treats the merge queue as its own
failure surface. It reads `maximumEntriesToBuild`, tracks activity only across
the entries GitHub can currently build, and reports the head's exact synthetic
merge SHA and unresolved required contexts. Activity from entries outside that
window must not suppress an alarm; activity from a cumulative follower inside
it is real progress. If live collection is degraded, preserve prior state and
fail closed instead of clearing an existing incident from an incomplete sweep.

Use the head-specific blocker list before cancelling anything. A queued
required context is evidence of capacity pressure, not a disposable run; only
cancel exact-current advisory work after proving it cannot contribute to a
required context or another agent's live PR.

### Install consumer smoke (`install-consumer-smoke.yml`)

Pulp #2087 piggyback. Catches the class of bug where in-tree builds
work but installed-SDK consumers break at configure time. Runs on
macos-15 + ubuntu-24.04: builds Pulp, `cmake --install`s it to a temp
prefix, then configures a minimal downstream `find_package(Pulp)` +
`pulp_add_plugin(...)` project against that prefix. Failures here
match what a real downstream (e.g. Spectr) would hit.

On Linux it also runs `tools/ci/documented_packages_smoke.sh`, which builds an
editor plug-in in a clean `ubuntu:24.04` container with exactly the packages the
`apt-get install` line of `docs/guides/platforms/linux.md` names. If that fails
because a library is missing, either stop the SDK from needing it (load it at
run time, as Pulp does with libjack) or add it to the guide and to
`kDevPackages` in `tools/cli/cli_doctor_helpers.cpp`. Adding it to the runner's
own package set hides the fault from users. The target check beside it rejects
a system library named by full path: `${X11_LIBRARIES}` and most `Find*` results
are paths, and a static library passes its link line on to every consumer.

Defense-in-depth guard: greps the installed CMake config files for
`${CMAKE_SOURCE_DIR}/tools/cmake/...` or `${CMAKE_SOURCE_DIR}/core/...` —
those patterns inside files that ship in the SDK tarball resolve to
the *consumer's* source tree at find_package time, never Pulp's.
Inside a function body in `tools/cmake/PulpUtils.cmake`, use
`CMAKE_CURRENT_FUNCTION_LIST_DIR`; at top level of a config file,
use `CMAKE_CURRENT_LIST_DIR`. The two existing helpers paths
(`_pulp_add_standalone` for fontconfig, top-level fallbacks for
`_PULP_FORMAT_SOURCE_DIR` etc.) demonstrate the pattern.

### Downstream validation manifest (P0.4)

`tools/validation/downstream/consumer-validation.json` records the
external consumer checklist for refactors that can affect installed SDK,
embed ABI, ProjectIR, or generated UI bundle behavior. It is not a
per-PR external-build gate; it is the canonical inventory of which
downstream repos must be run for a given API/schema/ABI surface and what
evidence each run must produce.

`tools/scripts/verify_downstream_validation_manifest.py` is the fast
schema/checklist guard. `version-skill-check.yml` runs
`tools/scripts/test_downstream_validation_manifest.py` with the other
gate-script fixture tests so the manifest cannot drift to a stale SDK
recipe, drop a roadmap P0.4 consumer, or conflate ProjectIR importer
coverage with Pulp DesignIR coverage. Use `--check-local` only on a
developer machine when you want advisory checkout presence and current
HEAD reporting.

## Versioning & Skill-Sync gates (Layer 3)

`pulp pr` orchestrates the full shipping flow. CI enforces the fast invariant gates on every PR to `main`:

- `.github/workflows/version-skill-check.yml` — runs `tools/scripts/version_bump_check.py`, `tools/scripts/skill_sync_check.py`, `tools/scripts/skill_path_map_lint.py`, `tools/scripts/compat_sync_check.py`, `tools/scripts/compat_aggregate.py check`, `tools/scripts/node_abi_gate.py`, and `tools/scripts/hotspot_size_guard.py` in `--mode=report`. Failure blocks merge. No bypass except the commit trailers documented in `docs/guides/versioning.md` and `docs/guides/compat-sync.md`; the node ABI gate is fixed by preserving existing virtual declarations or appending new virtuals at the tail, and the hotspot-size guard is fixed by shrinking the tracked file, moving code behind a split, or intentionally raising the baseline in `tools/scripts/hotspot_size_guard.json` with the reason in the PR.
- `.shipyard/config.toml` → `[validation.gates]` pipeline — same scripts via `shipyard run --pipeline gates`. Runs with `PULP_ENFORCE_PREPUSH=1` so warnings become errors.

Locally:

- `.githooks/pre-push` (install via `tools/scripts/install-githooks.sh`) runs the same fast scripts, including the compat-sync, compat-aggregate, node ABI, and hotspot-size gates, enforcing by default. `PULP_DISABLE_PREPUSH_GATES=1` demotes the fast gates to advisory; `PULP_SKIP_PREPUSH=1` is the single-push emergency bypass.
- Every push the hook sees appends one JSON line to `~/.local/state/pulp/prepush-receipts.jsonl` (`PULP_PREPUSH_RECEIPT_LOG` overrides; dir 0700, file 0600): time, host, worktree, pushed head and refs, merge-base, whether `core.hooksPath` is `.githooks`, whether the head is a merge of the base, each gate run (with its exit) or skipped or demoted with the reason, the bypass knobs (`PULP_SKIP_PREPUSH`, `PULP_DISABLE_PREPUSH_GATES`, ...; `SHIPYARD_AGENT_ID` as present or absent only) and the exit code. When a CI check fails on a push the local gates should have caught, read the receipt for that head first: a missing line means the hook did not run. Writing it never fails a push (`tools/scripts/prepush_receipt.py`).
- `PULP_SKIP_PREPUSH=1` does not skip skill-sync when `SHIPYARD_AGENT_ID` is set (every fleet lane exports it). The check runs directly, outside the gate supervisor, and blocks on a miss; the fix is the SKILL.md note or the `Skill-Update: skip` trailer it names. A human skip is unchanged. `tools/scripts/test_refresh_push_check.py` (`case_agent_skip_still_runs_skill_sync`) pins all four outcomes.
- Gotcha: agent sandboxes can forbid spawning `ps`. `.githooks/lib/gate-supervisor.py` then cannot read the hook's caller, so it runs the gate supervised by the hook only and prints a `supervised by the hook only` note; the gate's verdict is still authoritative. If every gate in a push reads as failed with a Python traceback from the supervisor, the hook is broken, not the gates: fix the supervisor rather than skipping the hook.
- Pre-push gate subprocesses run through `.githooks/lib/gate-output.sh`: their stdout/stderr is captured to a regular temporary file, then replayed. The replay waits for a slow reader of a nonblocking pipe and gives up only after 5 s without progress; `cat` lost everything after 64 KB there, with the name of the failed test. `prepush_affected_tests.py` ends with one line per test that did not pass and keeps the CTest reports in `<build>/prepush-affected-junit`. Keep user-visible fast gates and the slow diff-cover script behind `run_gate_captured`; agent/tool callers can supply nonblocking pipes, and an uncaptured Python `print()` may otherwise raise `BlockingIOError` and turn a healthy gate into a false failure. The wrapper must snapshot and return the real child status before replay, while replay failure never changes that status. `tools/scripts/test_prepush_gate_output.py` pins success, exact nonzero propagation, replay, cleanup, and the slow-lane callsite.
- A blocked pre-push ends with `FAILED GATE(S):`, one line per failing gate with the line that says why and its fix line, followed by the "gate failure(s) above" verdict. Every failure site in `.githooks/pre-push` calls `prepush_fail` (never a bare `fail=1`), which names the gate that ran last, or takes a label for a check that is not a captured gate; a gate that exits non-zero without failing the push (a skipped lane) is not named. `tools/scripts/test_prepush_gate_output.py` fails if a bare `fail=1` is added.
- `tools/scripts/docs_noise_lint.py` (pre-push only, report mode) — scans changed/added lines for transient breadcrumbs across the markdown default scope (docs/reference + skills) **and source comments + test tags** under `core/examples/tools/test/apple/inspect/ship`. Source is diff-scoped only (never `--all`), so the historical backlog never blocks; it is comment-aware (only `//`, `/* */`, `#` comment text + string-literal Catch2 `[tag]`s, never code). Escape a legitimate line with an inline `docs-noise-lint: skip <reason>` comment. Full guidance on *writing* durable comments lives in the `code-comments` skill.
- `tools/scripts/gates.sh` — on-demand runner for JUST the cheap gates (skill-sync + skill-path-map lint + version-bump + compat-sync + compat-aggregate + node-ABI + hotspot-size + deps-audit + codecov-config). Runs in ~1 second, exits non-zero on any hard failure with a one-liner pointing at the right surgical bypass. On a deps-audit failure (here and in the pre-push hook) the audit's own last 40 lines are printed; a network/TLS pin read is reported as `unreadable (network/TLS)` with the interpreter path, not as drift. If `python3` lacks CA certificates (python.org builds before running Install Certificates), use another interpreter or `pip install certifi`. The codecov-config gate is a *global invariant* (not diff-scoped): it runs the `test_codecov_config.py` / `test_codecov_components.py` contract tests so a new `core/<sub>/` subsystem can't land without a matching `codecov.yml` flag+component (graph/scene drifted onto main exactly this way), no platform subtree gets double-counted, and `codecov.yml`'s `ignore:` stays mirrored to `coverage_config.json`'s `diff_cover_excludes`. Needs PyYAML locally; skips cleanly if absent (the CI `codecov-config-validation` job in `coverage.yml` is the authoritative gate). Use it before `git push` when you've made changes that might touch mapped paths but you don't want to wait for the pre-push hook OR the 20-minute CI roundtrip. Independent of the git hook (no install step needed). Named to align with Shipyard's planned `shipyard gates` subcommand (see `planning/2026-05-19-shipyard-preflight-upstream-proposal.md`); avoids collision with Shipyard's existing `preflight` namespace (SSH backend reachability probes).

**Bypass-priority cheat sheet** — reach for the surgical knob first; the nuclear one masks fast checks too:

| Symptom                                  | Surgical bypass                              | Nuclear bypass (avoid)        |
|------------------------------------------|----------------------------------------------|-------------------------------|
| `diff-cover` is the only failing gate    | `PULP_DISABLE_PREPUSH_DIFF_COVER=1 git push` | `PULP_SKIP_PREPUSH=1 git push` |
| skill-sync / version-bump / compat-sync / compat-aggregate | fix the gate, OR add the documented trailer (`Skill-Update: skip …`, `Version-Bump: skip …`, `Compat-Update: skip …`) on the tip commit; compat-aggregate has no trailer bypass, regenerate `compat.json` or `compat/` with `tools/scripts/compat_aggregate.py` | `PULP_SKIP_PREPUSH=1 git push` |
| Rebase race after force-push (gates already ran cleanly on the pre-rebase tip) | `PULP_SKIP_PREPUSH=1 git push --force-with-lease` (the legitimate use of the nuclear bypass — gates already passed on the same content) | — |
| All gates advisory, don't fail my push   | `PULP_DISABLE_PREPUSH_GATES=1 git push`      | `PULP_SKIP_PREPUSH=1 git push` |

The 2026-05-18 Pulp #2374 lesson: `PULP_SKIP_PREPUSH=1` on a NEW commit (not a rebase) skipped skill-sync, the missed SKILL.md update caught the PR in CI ~20 minutes later, and burned a CI roundtrip. Running `tools/scripts/gates.sh` before `git push` would have surfaced it in ~200ms.

**Gotcha:** changing anything under `.github/workflows/**`, `tools/shipyard.toml`, `.shipyard/**`, `.githooks/**`, `tools/install-shipyard.sh`, or `tools/scripts/install-githooks.sh` triggers the skill-sync gate for the `ci` skill — keep this file in sync when those paths move. The map lives at `tools/scripts/skill_path_map.json`.

**Download retry:** Asset downloads retry curl exits 5, 6, 7, 16, 18, 28, 52, 55, 56, and 92
(proxy or host resolution, connection, HTTP/2, partial transfer, timeout, empty
reply, send, receive, or HTTP/2 stream failures). Curl exit 22 retries only HTTP
429 and 5xx. HTTP 000 alone, TLS errors (including 35, 60, and 77), other HTTP
errors, and digest mismatches do not qualify. There are at most five attempts,
with delays of 1, 2, 4, and 8 seconds. Each attempt has a ten-minute limit and
stops after 15 seconds below 1024 bytes/second. A stall after a slow transfer
can retry while attempts remain. The total transfer and backoff budget is 3015
seconds per asset; each attempt is capped at the remaining budget, and no retry
starts if its delay would exhaust that budget.
The budget uses the wall clock, so a clock step during a download changes what is left. Every attempt starts with a
clean temporary file. Only a completed download is published for digest checking,
and both pinned digest checks still precede installer execution.

**Compat-sync:** `tools/scripts/compat_sync_check.py` mirrors the skill-sync / version-bump shape for the populated `compat.json` matrix at the repo root. The bypass trailer is `Compat-Update: skip prefix=<section|*> reason="..."` (multiple lines allowed). Path map: `tools/scripts/compat_path_map.json`. A compat-json requirement is satisfied when `compat.json` changed in the same diff or the mapped section is already populated; empty sections are scaffolds and should fail until real matrix entries are added. `tools/scripts/compat_aggregate.py check` separately keeps the aggregate byte-identical to the split `compat/` parts. See `docs/guides/compat-sync.md` for the full design.

**CLI ↔ MCP parity (pulp #1997):** `tools/scripts/check_cli_mcp_parity.py` is the fourth invariant gate, added by pulp #1997. It enforces that every top-level CLI command added to `tools/cli/pulp_cli.cpp` either gets a matching `pulp_<command>` tool in `tools/mcp/pulp_mcp.cpp` OR an entry in `tools/scripts/cli_mcp_parity_baseline.json` with a one-line reason. Whole-tree check (no diff base needed) — runs as the `CLI ↔ MCP parity check` step in `version-skill-check.yml` in `--mode=report` (hard fail) and as a hint in `hooks/scripts/cli-plugin-sync.sh`. There is no commit-trailer bypass — the baseline file is itself the bypass mechanism. To intentionally defer MCP exposure for a new CLI command, add an entry to `cli_mcp_parity_baseline.json` in the same PR. The full guidance lives in the `cli-maintenance` skill ("Decide: does this need an MCP tool?").

**Hotspot-size guard (P0.1 refactor roadmap):** `tools/scripts/hotspot_size_guard.py` hard-fails when a tracked monolith exceeds the frozen LOC ceiling in `tools/scripts/hotspot_size_guard.json`. It also warns, without blocking, when a newly added `core/**`, `tools/**`, or `inspect/**` file is already over the configured warning threshold. Lower a ceiling in the same PR that shrinks a hotspot; only raise one when the PR explains why the growth is intentional and still reviewable.

After rebasing a branch that touches tracked hotspots, re-run the guard against
the rebased tree and set each edited ceiling to the exact current LOC. Adjacent
core/view work can legitimately change the post-rebase line count by a few
lines; do not leave a stale pre-rebase ceiling or add headroom.

`tools/cli/kit_commands.cpp` is frozen at its pre-split 3,927-line baseline.
When extracting kit-command modules, follow `tools/cli/KIT_COMMANDS_MODULE_MAP.md`
and lower that ceiling to the new exact LOC in the same PR that moves code out.
`tools/cli/cli_common.cpp` follows the same ratchet rule: when shared helper
logic moves into a focused translation unit such as `cli_delegate.cpp`, lower
the `cli_common.cpp` ceiling in `hotspot_size_guard.json` in that same PR so the
extraction cannot quietly regrow.

**Auto-release:** `.github/workflows/auto-release.yml` fires on push to `main`. It diffs the two version-bearing files (`CMakeLists.txt` project version, `.claude-plugin/plugin.json` version) against the previous push range and creates the corresponding `v<x.y.z>` or `plugin-v<x.y.z>` tag. The existing tag-triggered release workflows (`release-cli.yml`, `sign-and-release.yml`) then build and publish. `Release: skip reason="..."` on the merging commit suppresses the tag.

**fix/feat-needs-bump (issue #1009):** the version-skill-check workflow ALSO
runs `version_bump_check.py --require-bump-for-fix-feat` on `pull_request`
events. If the PR title or any live commit-derived signal matches
`^(fix|feat)(\([^)]*\))?!?:\s` (Conventional Commits user-facing prefix), the
diff range MUST contain either a commit subject `chore: bump versions` OR a
top-level `Version-Bump: skip reason="..."` trailer (with non-empty reason —
bare `skip` is rejected). Explicit reverts cancel their target signals;
reverting a revert restores them.
Checking commit subjects matters under GitHub's
`COMMIT_OR_PR_TITLE` squash policy: a one-commit PR can have a plain-language
PR title while its conventional commit subject becomes the landed squash
subject. Auto-release.yml has a matching backstop step (`Stranded fix/feat
detector`) that emits a `::warning::` annotation and opens a
`release-stuck`-labelled tracking issue when the merge slips through. The
canonical `main` ruleset requires `Enforce version & skill sync`; if a tracker
still fires, compare the PR title with the subject GitHub actually landed
before blaming branch protection. Bypass the check on a one-off basis with
`Version-Bump: skip reason="..."` on any commit in the range; this is
intentionally a different trailer from `Release: skip` so a "don't tag this
release" decision doesn't silently imply "this fix doesn't need a bump."
For PRs targeting `main`, the check's **Expected release tags** run summary
reports the SDK/plugin tags the PR queue should produce after merge, using the
PR head, fetched tags, and GitHub's one-commit-subject/multi-commit-PR-title
squash policy plus sticky `Release: skip` state. Treat it as a prediction:
`auto-release.yml` creates the
actual signed tags after merge. The
post-merge stranded detector classifies the whole pushed range, maps signals to
SDK/plugin surfaces, and checks each surface independently. A created tag or a
sticky `Release: skip` covers only its own surface and only signals at or before
that skipped bump; a later fix remains uncovered. Recovery preserves each
surface's own fix/feat bump level and any explicit numeric `Version-Bump`
override. Its recovery command starts from fetched `origin/main`, analyzes the
recorded historical range, and computes the next version from current `main`
via `--apply-version-base HEAD` plus
`--recover-stranded-release`; recorded `--recover-levels` preserve the
boundary-filtered level, while `--recover-surfaces` prevents an already covered
sibling surface from being bumped again.

**Exact bump-marker format:** for `fix:` / `feat:` PR titles or commit
subjects, the accepted bump-marker prefixes are exactly
`chore: bump versions` (canonical) and
`chore(versions): bump` (legacy). A manually authored subject such as
`chore: bump SDK to v0.78.4` does not satisfy the gate, even if the
version files and changelog are correctly edited. Let `shipyard pr` create
the bump commit when possible; if you need to repair it manually, use the
canonical subject `chore: bump versions`.

**Release-workflow VST3 pin:** `sign-and-release.yml` must clone the same Steinberg tag pinned everywhere else in the repo: `v3.8.1_build_84`. The shorthand `v3.8.0` does not exist upstream and will make tag-time macOS release jobs fail before configure/build even start.

**Release-workflow ctest must skip the `validation` label (#720):** the `Test` step in `sign-and-release.yml` MUST pass `-LE validation` to ctest. Without it, the suite includes the `auval-Pulp*` tests that copy a fresh `.component` to `~/Library/Audio/Plug-Ins/Components/` and immediately call `auval`. Hosted GitHub macOS runners' `AudioComponentRegistrar` does not pick up the new bundle reliably, so auval returns `Cannot get Component's Name strings / Error -50`, the Test step exits non-zero, and the entire sign / notarize / publish pipeline silently fails. This was the failure mode of the 30+ consecutive sign-and-release runs preceding v0.41.0. The validation gates are owned by `validate.yml` on PR; do not duplicate them into the release workflow. `tools/scripts/test_release_workflow_test_step.py` (wired into `workflow-lint.yml`) is the regression test that prevents reintroduction.

**Tag safety:** the auto-release workflow is idempotent-strict — if a tag already exists pointing at a different SHA, it fails loudly rather than overwriting. See `docs/guides/versioning.md` for the manual recovery recipe.

**Shared-source priming is retry-wrapped (#1375):** every `ensure_shared_git_source` call in `setup.sh` runs through `ensure_shared_git_source_with_retry` (3 attempts, 5s/10s/20s backoff, scrubs the partial cache target between attempts). Motivated by v0.74.0 + v0.74.1 release-cli runs both dying on `windows-arm64` mid-`Priming shared Yoga source cache` with exit 127 — a transient command-not-found on a Windows shell wrapper. The retry happens at the WRAPPER level, not inside `ensure_shared_git_source`, because that function uses a `set -e` subshell which a 127 tears down before any inner retry can engage. Override attempts via `PULP_PRIMING_RETRY_ATTEMPTS=N`.

**Release health is ONE reconciler that repairs, not watchdogs that report.**
`.github/workflows/release-reconcile.yml` (+ `tools/scripts/release_reconcile.py`)
runs every 30 min: for each recent SDK tag it compares desired state (a published
release) against actual, and RE-DISPATCHES `release-cli.yml` for anything stuck
(max 3 attempts), so a transient failure no longer needs a human backfill. Rules
that matter: a tag with a LIVE run is left alone at ANY age (slow is not broken); a
tag already superseded by a newer published release is not rebuilt (don't burn a
2h matrix on a release nobody installs); it NEVER cancels or deletes anything; and
it keeps exactly ONE incident issue, updated in place. It replaced four report-only
watchdogs (`release-guard`, `release-health`, `release-cli-watchdog`,
`release-draft-stuck-check`) that filed 413 issues in two weeks and fixed nothing —
their grace windows (15/30/45/60 min) were all shorter than the real pipeline, so
they alarmed on healthy releases. If you add a watchdog, it MUST know whether the
thing it is judging is still running, and MUST be able to find its own previous
issue, or it becomes a firehose.

**Linux release-cli requires libfontconfig1-dev (#1970):** chrome/m144 Skia exposes fontconfig symbols that the previous release kept private. Without `libfontconfig1-dev` in the apt-install step, the Linux link fails on `undefined reference to FcInitLoadConfigAndFonts` et al. Both `release-cli.yml` and `build.yml` Linux deps steps install it. When bumping `tools/deps/manifest.json` Skia pin, run `nm -D` over the new `libskia.a` and grep for unfamiliar prefixes (`Fc`, `Hb`, `FT_`, etc.) — any new symbol class means a matching system package needs to be added.

**Safe backfill of a stuck release-cli tag (#1962):** raw `gh workflow run release-cli.yml --ref vX.Y.Z` re-runs the BROKEN workflow file from the tag's source — useless when the breakage is in the workflow or the scripts it calls. Run the workflow from `main`, pass the old tag as `version`, and leave `source_ref` blank; checkout then uses the tag's source tree and the overlay step copies the current `main` release-pipeline helper files over the in-tree copies. `source_ref` is only for the unusual case where you intentionally want to build another ref under the requested version label. Leave `make_latest` false for old-tag backfills so `/releases/latest` does not move backward; set it true only when backfilling the current newest tag after the automatic tag run failed. To backfill a tag whose source predates a fetch-script fix on main:

```
gh workflow run release-cli.yml --ref main \
    -f version=v0.97.0
```

The workflow file comes from main (fixed), the source tree comes from the tag (correct content), and the overlay step picks up post-tag script fixes automatically. `release-reconcile.yml` will also do this for you automatically within 30 minutes, and closes its incident once the assets land. This was the fix for the four-day stall on v0.95.0..v0.97.0 caused by a skia-builder chrome/m144 zip layout drift (`Release/<arch>/libskia.a` instead of `Release/libskia.a`). The fetch script flattens the arch subdir; regression coverage lives in `tools/scripts/test_fetch_skia_for_release.py`, with workflow-condition coverage in `tools/scripts/test_release_workflow_test_step.py`.

**Linux ARM64 is covered nightly, not per-PR.** pulp ships a `linux-arm64`
artifact, but every Linux lane that gates is x64 — the per-PR check is
`Linux (x64)` by name and by resolver default (`--github-hosted-label
ubuntu-latest`). ARM64 was previously covered only *incidentally*, by
`PULP_LOCAL_LINUX_RUNS_ON_JSON` routing that lane to self-hosted ARM64 VMs
while still reporting as `Linux (x64)`. That lane was retired (2 slots, 4.6h
median waits, runs left queued for already-merged PRs), so the nightly gained
an explicit `linux-arm64` job on GitHub's free `ubuntu-24.04-arm` runners with
its own tracking issue and artifact name. If you re-point a Linux lane at
self-hosted runners, do NOT rely on it for ARM64 coverage under an x64 name —
name the lane for what it builds.

**Nightly cross-platform check (`.github/workflows/cross-platform-check.yml`):** Pulp's team develops and tests on macOS; Linux, Windows, and Android are advisory "tell us if it breaks" signal, and per-PR CI has been slimmed so those legs no longer run on every PR. This scheduled workflow is the backstop. Linux x64, Android and Windows run every day; the Linux ARM64 leg runs on Mondays only until it first passes (`cron: '17 7 * * 1'` runs all legs, `'17 7 * * 0,2-6'` skips it; a skipped leg leaves its tracking issue alone and such a run is not a last-green anchor; Windows skipped because its runner lookup failed counts as broken; `workflow_dispatch` runs all legs) and builds + tests **Linux** (`ubuntu-latest`), **Windows** (`windows-latest`), and **Android** (NDK build on `ubuntu-latest`) as three independent jobs with `fail-fast: false` so one platform breaking never masks the others — catching ALL cross-platform breakage in one pass is the point. GitHub-hosted runners only: it must never consume the scarce self-hosted macOS capacity. A final `tracking-issues` job (`needs:` all three, `if: always()`) maintains **one tracking issue PER platform**, keyed by the EXACT titles `Cross-platform Linux check is broken` / `Cross-platform Windows check is broken` / `Cross-platform Android check is broken`. It reuses `auto-release-watchdog.yml`'s find-or-create / edit / reopen / close gh-api pattern: a failed platform job opens (or reopens + edits) its issue; a passing one closes its open issue. De-dup is by `gh issue list --search "in:title <title>" --state all` matching the exact title — never a fresh issue per night. Created issues carry `bug`, `ci`, `cross-platform`, and `platform:linux`/`platform:windows`/`platform:android` labels, and the body includes the run URL, tip SHA, per-job results, artifact name, and the commit range since the last green run (derived from the Actions API) so a regression can be bisected within a night's batch. Distinct from `nightly-full-build.yml`, which does the full macOS `make all` to catch test targets PR CI never compiles; this workflow is the *non-macOS* coverage PR CI no longer provides. If you slim or restore a per-PR advisory platform leg, keep this nightly in sync — it is the only thing keeping cross-platform debt visible.

**Dispatching it from a proof branch.** The concurrency group is per ref
(`cross-platform-check-${{ github.ref }}`, `cancel-in-progress: false`), so
dispatches from different branches run in parallel and agents no longer take
turns; a second dispatch on the same ref still waits for the first. Only runs on
`refs/heads/main` maintain the tracking issues, so a proof branch can neither
open nor close them. `tools/scripts/test_cross_platform_check_concurrency.py`
pins both.

**Gotcha — `shell: cmd` step exit code is the LAST command's errorlevel.** Under `shell: cmd` GitHub Actions uses `cmd.exe` semantics: the step exit code is the errorlevel of the *last* program run, not the first failing one. The Windows ctest step writes to `test-windows.log` for artifact upload, then `type`s it into the run log — if `type` (always errorlevel 0) ran last, a real `ctest` failure was masked and the job went green, so the nightly tracking-issue logic never fired for genuine Windows breakage (codex P1 on pulp#2536). Fix: capture `set CTEST_RC=%ERRORLEVEL%` on the line *immediately* after `ctest` (before `type` overwrites `%ERRORLEVEL%`), then `exit /b %CTEST_RC%` as the final command. Same trap applies to any multi-command `shell: cmd` block where a non-final command is the one that can fail — capture-and-`exit /b`, or make the fallible command last. Note `build.yml`'s Windows test step is *not* affected: it runs `ctest` as the last command, so its errorlevel propagates naturally.

**`RELEASE_BOT_TOKEN` is required for the auto-release chain to fire.** Without it, auto-release silently degrades — tags get created via `GITHUB_TOKEN` but GitHub doesn't trigger workflows on `GITHUB_TOKEN`-pushed tags, so `release-cli.yml` and `sign-and-release.yml` never run and no GitHub Release appears. Run `pulp doctor` to check; if missing, follow the "One-time setup" section in `docs/guides/versioning.md`. `pulp pr` will also print a heads-up before pushing the PR if the secret isn't present.

**Tarball smoke matrix exercises `pulp-mcp` too.** The CLI
tarball now ships three user-facing binaries (`pulp`, `pulp-cpp`,
`pulp-mcp`). `release-cli.yml`'s `smoke-cli` job invokes
`pulp-mcp --version` (not `pulp-mcp help` — pulp-mcp is a JSON-RPC
stdin server and `--version` is the only short-circuit that exits
cleanly without consuming stdin). When adding a new user-facing
tarball binary, follow the same pattern: pick a flag that exits 0
without touching stdin, add it to the smoke matrix's `artCmd` /
`smoke_cmd` table on BOTH the Unix and Windows steps, and confirm the
binary is stripped on Unix. Smoke-gating a real protocol exchange
would make CI flakier than it needs to be.

## Coverage workflow (`#566` Phase 1)

`.github/workflows/coverage.yml`'s major jobs include:

- `resolve-runners` — shared-helper resolver (`tools/scripts/resolve_runs_on.py`) that picks per-OS runs-on labels in priority order: workflow_dispatch input → `PULP_COVERAGE_<OS>_RUNS_ON_JSON` repo variable → hard-coded default (`ubuntu-latest` / `macos-latest` / `windows-latest`). Coverage deliberately does not read `PULP_NAMESPACE_BUILD_*`; use dedicated ephemeral coverage labels such as `pulp-coverage-vm-macos`, never the warm macOS gate labels or shared build-pilot labels. Change runner for one OS by setting the repo variable — no workflow edit required.
- `coverage` — event-conditional matrix over {macos} on PRs and {linux, macos, windows} on push-to-main / workflow_dispatch. Every leg builds with Clang source-based coverage, runs the native test suite, uploads HTML + summary + Cobertura artifacts, and sends one explicit, semantically verified per-OS report set through `upload-codecov-report` with flag `os-linux`, `os-macos`, or `os-windows`. Python tooling is a separate `python-tools` upload from the Linux leg; the macOS native set includes Swift LCOV when that lane is in scope. A native suite failure cannot upload a partial native report, and a Python-suite failure cannot upload a partial Python report, but either verified surface can upload independently of the other. Successful Codecov transport emits an exact SHA-and-attempt receipt artifact; the main watchdog requires current Linux, macOS, and Python-tools receipts. Subsystem / platform / surface slicing comes from `codecov.yml`'s `component_management` path globs. Has `fail-fast: false` on the matrix — a flake on any one OS never cancels the others, while the in-repo diff gate remains authoritative.
- `android-kotlin-coverage` — Gradle/JaCoCo coverage for `android/app/src/main/kotlin/**`, uploaded to Codecov from the canonical Coverage workflow on push-to-main / workflow_dispatch so main snapshots keep Android JVM coverage fresh without spending a PR runner.
- `pulp-react-coverage` — Vitest/Cobertura coverage for `packages/pulp-react/**` on push-to-main and workflow_dispatch. PR upload remains in `pulp-react-build.yml`; main upload is centralized here so side coverage cannot advance Codecov when native Coverage for the same SHA was cancelled before upload.
- `coverage-diff-gate` — downloads all three OS Cobertura artifacts (`coverage-cobertura-${sha}` for Linux, `coverage-cobertura-macos-${sha}`, `coverage-cobertura-windows-${sha}`), merges them with `tools/scripts/merge_cobertura.py` (taking `max(hits)` per `(filename, line)`), then runs `diff-cover --fail-under=75` against `origin/<base>` on the merged XML. Hard-fails the PR when the global diff-coverage floor is missed. The job still renders and upserts the diff-coverage PR comment via `tools/scripts/coverage_diff_comment.py` even on failure, and it also runs the per-tier gate (`tools/scripts/coverage_tier_check.py`) in advisory mode against the same merged XML.

Gotchas:

- **Fork PRs**: the comment-upsert step has an `if:` guard skipping forks because `GITHUB_TOKEN` is read-only on fork heads; otherwise the comment step would hard-fail with 403 after the gate result is already known.
- **The comment renderer is unit-tested.** When touching `tools/scripts/coverage_diff_comment.py`, run `python3 tools/scripts/test_coverage_diff_comment.py` locally — the workflow also runs it as a pre-flight fixture check so a regression fails fast.
- **The Python tools lane is still Linux-only, but no longer scripts-only.** Today it measures `tools/scripts/**`, `tools/deps/**`, and `tools/local-ci/**`, uses coverage.py's subprocess patching so spawned scripts count, and uploads only on Linux. Python elsewhere (for example top-level `tools/*.py`, `tools/packages/**`, repo-root scripts) is still out of scope until a follow-up expands the surface again.
- **Install Python coverage tooling in a venv, not with `pip install --user`.** Namespace/self-hosted Linux runners can enforce PEP 668 (`externally-managed-environment`), which breaks the coverage lane before `tools/scripts/run_python_coverage.py` even starts. The workflow now creates `build-coverage/python-venv` and runs the Python coverage script through that interpreter; keep future edits on that pattern.
- **The Apple Swift lane is source-only on the macOS leg.** `tools/scripts/run_swift_coverage.py` stages SwiftPM's Codecov JSON for `apple/Sources/PulpSwift/**`; `apple/Tests/**` and generated `apple/.build/**` paths are ignored in `codecov.yml` so the Apple component reflects package sources rather than the test harness. iOS-only files that compile out of the macOS SwiftPM build remain out of scope on this first pass.
- **Adding a new core subsystem** means adding or adjusting the `component_management` path entry in `codecov.yml` and documenting it in `docs/guides/coverage.md`. The upload step itself should still stay at one per-OS flag per upload — Codecov rejected the older "20 flags per upload" shape.
- **Per-OS coverage (Phase 1 PR 4)**: each matrix leg tags its Codecov upload with an OS flag so `host AND os-windows` answers "what fraction of `core/host` is exercised when tests run on Windows?" — a different question from `host AND windows` (which is "what fraction of `core/host/**/windows/` shim files are covered at all"). Cross-OS unions of the same file happen at the Codecov flag layer, NOT via `llvm-profdata merge` (not architecture-portable — see planning decision doc §7).
- **Windows coverage uses Clang, not MSVC.** `tools/cmake/PulpInstrumentation.cmake` rejects MSVC because `/fsanitize-coverage` and llvm-cov emit incompatible profile shapes. The Windows matrix leg adds `C:\Program Files\LLVM\bin` to PATH and builds with clang++; the `windows-msvc-release-gate` job in `build.yml` keeps the MSVC release-path green separately.
- **diff-cover consumes a merged XML, not the per-OS ones.** It's a single-XML tool — running it against three XMLs would produce three PR comments for the same metric with slightly different numbers, more noise than signal. The merge happens once in the job (`merge_cobertura.py`, max-hits-per-line union) so the gate sees a cross-platform view while diff-cover still emits one comment. Earlier the gate read only the Linux artifact and silently skipped Apple-only / Windows-only files (pulp#635). Local `scripts/run_coverage.sh` still produces a single per-host XML; a local diff-cover invocation against that has the original silent-skip and is best treated as a sanity check, not the authoritative gate.
- **The pre-push diff-cover build is FOCUSED, not whole-tree.** With no targets, `local_diff_cover.sh` asks `tools/scripts/diff_cover_targets.py` for a plan from `build-cov`'s File API codemodel (written to `build-cov/coverage/diff-cover-plan.json`) and runs only the CTests whose command runs a built target. A changed `.cpp` first tries the *likely* tier (its owners plus tests named after it or including its header). A shortfall re-execs once in the *closure* tier (owners plus every transitive consumer), so a first "below 75%" line followed by "widening…" is expected, not a failure. Headers go straight to the closure, because an inline function is only mapped in the TUs that use it. A diff whose only native changes sit under `test/`/`examples/`/`external/` or `diff_cover_excludes` skips before configuring. Two gotchas: `pulp-state`/`pulp-runtime`-level libraries are linked by most test executables, so their closure is ~60% of the tree; and a focused run can read LOWER than CI (a test reaching the change only through an undeclared runtime path is not selected), never higher. Confirm a surprising failure with `PULP_DIFF_COVER_SELECT=all`.
- **Global vs per-tier enforcement**: `diff-cover --fail-under=75` is already required. The per-tier gate is still `continue-on-error: true` while the tier definitions soak; don't silently flip that to required without updating `docs/guides/coverage.md` and the issue trail.
- **Don't `|| ...` the `merge_cobertura` step in `coverage-diff-gate`.** The script uses a DEDICATED exit code (2 = `EXIT_ALL_INPUTS_MISSING`) for the intentionally-tolerated "every input XML missing or empty" case; the diff-cover step then renders the no-XML fallback. Any other non-zero exit (1 = real error: parse failure, script bug, IO error) MUST fail the gate — otherwise a corrupted artifact silently bypasses the required 75% diff-coverage check. Codex P1 reviews on both PR #654 (original `|| echo` shape masked everything) and PR #660 (collapsing rc==1 into the tolerated case let `xml.etree.ParseError` slip through) drove the current shape. The workflow branches on the exact code with `if rc -eq 0` / `elif rc -eq 2` / `else fail`. The script's `EXIT_ALL_INPUTS_MISSING` constant + the workflow's literal `2` are paired — change them in lockstep, and add fixture-tests in `test_merge_cobertura.py` if you alter the contract.
- **Local mirror of the diff-cover gate.** `tools/scripts/local_diff_cover.sh` runs the same `diff-cover --fail-under=$THRESHOLD` flow CI runs, so coverage-only failures don't cost a 20-min CI roundtrip. The threshold + filters are read from `tools/scripts/coverage_config.json` — both the workflow's diff-cover step and the local script consume that file, so editing the JSON in one place keeps CI + local + the pre-push hook in lockstep. Bypass with `PULP_SKIP_DIFF_COVER=1` for workflow-only or doc-only PRs. The Claude Code `/coverage-diff` slash command and `pulp coverage diff` CLI subcommand are thin wrappers over the same script. The pre-push hook runs this check enforcing-by-default; `PULP_DISABLE_PREPUSH_DIFF_COVER=1` demotes it to advisory for an intentional one-push escape hatch. For focused PRs, pass build targets and set `PULP_DIFF_COVER_CTEST_REGEX` to run only the relevant CTest subset while still enforcing the shared 75% floor. Test coverage in `tools/scripts/test_local_diff_cover.py` includes anti-drift gates that fail if a future edit hardcodes `--fail-under=NN` back into `coverage.yml` or drops the targeted CTest selector.
- **Non-native exact diffs skip the local native build automatically.** Before
  the hook prints its build banner or `local_diff_cover.sh` checks disk space,
  dependencies, or locks `build-cov`, the script proves the merge-base diff is
  limited to added/modified files with explicitly known non-native suffixes.
  Native sources and headers, generated native templates, unknown or
  extensionless paths, renames, copies, deletions, binary changes, and any Git
  inspection error retain the full coverage gate. Keep this classifier
  fail-closed: it removes work only when LLVM coverage cannot attribute a line,
  and it does not replace the separate Python coverage lane.
- Local diff-cover configures with `PULP_ENABLE_GPU=OFF` and
  `PULP_BUILD_EXAMPLES=OFF`; it needs the test targets and coverage
  instrumentation, not Skia-dependent example apps.
- **`diff_cover_excludes` pattern + flag-shape contract** (PR #1005, learned the hard way). diff-cover's `--exclude` is `nargs='+'` with default action — repeated `--exclude=foo --exclude=bar` keeps only the LAST entry. AND its matching is fnmatch against (a) the file's basename and (b) its absolute path; a literal relative path like `tools/cli/cmd_loop.cpp` matches NEITHER and is a silent no-op. So entries in `coverage_config.json` MUST be a basename (`cmd_loop.cpp`) or a glob (`**/cmd_loop.cpp`), and both `local_diff_cover.sh` and `coverage.yml` MUST splat them under a SINGLE `--exclude val1 val2 ...` flag (NOT a per-entry `--exclude=PATH` loop). The previous shape was silent-broken since #919; a new exclude (scanner_clap.cpp) on PR #1005 surfaced the latent bug because it was a 2-entry config that suddenly mattered. Don't introduce a 3-entry config without re-checking that the splatted form still works.
- **llvm-cov mis-attribution: inline header virtuals + `break;` inside nested `if`** (PR #2120 case study). llvm-cov-export's Cobertura sometimes reports lines as uncovered when a passing test demonstrably executes them. Two known shapes:
    1. **Inline virtual function bodies in headers** (e.g. `virtual bool accepts_text_input() const { return false; }`) get 0% attribution when the test calls them through a base pointer. Move the body to the matching `.cpp` file (keep the declaration in the header) and coverage attributes correctly.
    2. **`break;` inside a nested `if` inside a loop.** `for(...) { if (match) { if (suppress) break; handle(); } }` may report the `break` line as uncovered even when the suppression branch is observably hit. Flatten to `for(...) { if (!match) continue; if (suppress) break; handle(); }` — same semantics, instrumented cleanly.
  Before refactoring code to satisfy diff-cover, **open `build-coverage/coverage/index.html`** and confirm whether the lines are genuinely unexercised or whether llvm-cov is misattributing. Adding tests that don't actually reach the lines won't help if the attribution itself is broken. Do NOT expand `diff_cover_excludes` to paper over instrumentation quirks — that mechanism is for thin dispatchers exercised end-to-end via shell-out tests, not for "the tooling is confused." Full write-up: `docs/guides/coverage.md` § "llvm-cov mis-attribution gotchas".
- **`merge_cobertura.py` normalises Windows backslash paths and applies `COVERAGE_IGNORE_REGEX` itself.** Two sneaky bugs found together on PR #660 by walking the actual merged XML: (1) the Windows cobertura emits filenames with backslash separators (`core\\format\\src\\clap_adapter.cpp`), Linux/macOS use forward slashes — without normalisation the merge stores them as TWO files and diff-cover matches the backslash variant against the git diff (which uses forward slashes), finding 0 hits and silently reporting 0% on cross-platform code that was actually exercised on Linux. (2) The Windows leg was leaking ~250 `test\*` entries into the cobertura because run_coverage.sh's `COVERAGE_IGNORE_REGEX` matches `/test/` only — backslash paths slipped past. The merge now normalises slashes AND mirrors the same exclude regex (`tools/scripts/merge_cobertura.py::_IGNORE_RE`) so the gate's view is consistent regardless of which OS produced an artifact. Keep the regex in lockstep with `scripts/run_coverage.sh::COVERAGE_IGNORE_REGEX`.
- **Install PyYAML before any step that imports it.** `tools/scripts/test_coverage_tier_check.py` calls `ctc.load_targets()` which imports `yaml`, so the `Install PyYAML` step in `coverage.yml` must run BEFORE both the fixture-tests step and the per-tier gate step. Issue #900 caught the original ordering where the install ran after the test, so runners without preinstalled PyYAML hard-failed the required coverage job. If you add another script under `tools/scripts/` that imports `yaml` and gets wired into a workflow, make sure the PyYAML install step precedes every step that runs it.
- **Every first-party source must classify into exactly one tier (#1056).** `ci/coverage-targets.yaml` tier globs are silent no-ops if a new source path falls outside every tier — it inherits the looser global 75% floor instead of its intended tier. The `TierCoverageCompleteness` cases in `tools/scripts/test_coverage_tier_check.py` lock this in (every tier matches at least one file; every first-party source under `core/`, `tools/`, `apple/`, `android/`, `inspect/` lands in exactly one tier). Non-instrumented surfaces (`apple/**.swift`, `android/**.kt`, `apple/Package.swift`) classify under `infrastructure` for audit-completeness; the `is_instrumented_source` filter in `coverage_tier_check.py` keeps them out of the score so they don't bias the per-tier number. New native user-facing render surfaces, such as `core/scene/**`, belong in the `user-facing` tier alongside `core/render/**` rather than falling through to the global diff-cover fallback.
- **Realtime graph runtime code belongs in `audio-critical`.** `core/graph/**`
  contains graph planning/queue primitives consumed by DSP/host execution; keep
  it on the same 80% tier as `core/audio/**`, `core/host/**`, and
  `core/midi/**`, not the looser infrastructure tier.
- **Don't `cancel-in-progress: true` the coverage workflow (#1884).** `coverage.yml` deliberately sets `concurrency.cancel-in-progress: false`. Codecov's `after_n_builds: 4` (pulp#1883) waits for all per-OS uploads before posting; if a force-push cancels an in-flight run mid-upload, some legs upload and others don't, Codecov gets stuck waiting for the missing leg, and the PR merges with no coverage signal. A 2026-05-12 audit found this pattern on 21/30 most-recent merged PRs (~70% of merges shipping without the `Diff coverage required` check). The fix costs some compute on stale commits but guarantees every push ends with a real check conclusion. If you ever need to flip cancellation back on for this workflow, you MUST also change the Codecov side (drop `after_n_builds` or accept partial reports) or you re-open the same silent-skip.

## IWYU advisory gate (`#594` Phase 2)

`.github/workflows/iwyu.yml` runs include-what-you-use on the Linux Clang lane to catch transitive-include bugs before they reach the cross-platform matrix. Three incidents on 2026-04-21 (#540 `<memory>`, Slice 4 `<atomic>`, #593 `<algorithm>`) triggered this gate.

- **Advisory until 2026-05-05** — `continue-on-error: true`. PR annotations appear inline on the diff; merges are not blocked.
- **Linux Clang only** — macOS libc++ hides the bug class (false negatives); MSVC is not Clang. Don't attempt to extend it to those runners.
- **Scope** — PR events analyze only files changed vs `origin/<base>`; push-to-main events run a full repo scan and upload the raw IWYU output as an artifact so we can track FP trends.
- **The parser is unit-tested.** When touching `tools/scripts/iwyu_annotate.py`, run `python3 tools/scripts/test_iwyu_annotate.py` locally — the workflow runs it as a pre-flight fixture check so regressions fail fast without burning the build.
- **Mappings** — `.iwyu-mappings.imp` at the repo root maps CHOC amalgamated headers and libstdc++ detail paths to the canonical public include. Prefer fixing the code (adding the missing include) over adding a new mapping.
- **Flip to blocking** (Phase 3 of #594) requires FP rate < 5% across a one-week window. On the flip PR, edit `continue-on-error` to `false`, update `docs/guides/iwyu.md`'s "Advisory until" line, and reference the flip in the PR body. Do not close #594 until the blocking gate has held for a week.

See [docs/guides/iwyu.md](../../../docs/guides/iwyu.md) for the full contributor-facing write-up.

## PEP 668 + Namespace runners

Namespace's runner image is PEP-668-strict: `pip install --user <pkg>` fails with `error: externally-managed-environment` unless you also pass `--break-system-packages`. The github-hosted ubuntu-latest image tolerates `--user` without the flag, so this regression only surfaces after a workflow's matrix routes its Linux leg through Namespace via a `PULP_*_RUNS_ON_JSON` repo variable.

When you add a new `pip install --user` step to a workflow that may run on Namespace, ALWAYS include `--break-system-packages`. Same applies to any virtualenv-less Python helper installed inline at workflow time. If the workflow uses a hard-coded `runs-on: ubuntu-24.04` (e.g. `coverage-diff-gate`), the flag isn't required because GH-hosted runners aren't PEP-668-strict — but adding the flag is harmless and future-proofs against a later Namespace migration.

Symptom (on Namespace) when you forget:

```
error: externally-managed-environment
× This environment is externally managed
╰─> To install Python packages system-wide, try apt install python3-xyz, ...
```

Followed by cascade-skipped downstream steps (default `if: success()`) and a "coverage.python.xml is missing" hard-fail in the validation step. Coverage Linux ran into this when it migrated to Namespace via `PULP_COVERAGE_LINUX_RUNS_ON_JSON` (PR #676 → #677).

## Homebrew on Namespace macOS runners (PR #2399)

Namespace macOS runners (`nscloud-macos-tahoe-arm64-*`) come up with
Homebrew configured to disable automatic updates AND with a stale
package index. Any first-call `brew install <pkg>` on a fresh runner
exits non-zero with:

```
You have disabled automatic updates and have not updated today.
Do not report this issue until you've run `brew update` and tried
again.
```

Fix: always run `brew update --quiet` before the first `brew install`
on macOS legs. The step is gated `if: runner.os == 'macOS'` so it
no-ops on Linux/Windows. Local self-hosted Macs already keep brew
warm between runs, so the update is a quick no-op there too —
unconditional execution is simpler than per-runner-environment
detection. See `.github/workflows/build.yml` for the canonical
placement (immediately before `Install ccache (macOS)`).

Cache: the `Namespace cache (brew + ccache + Pulp FetchContent)`
step uses `namespacelabs/nscloud-cache-action@v1` with `cache: brew`
plus ccache and FetchContent paths. It runs only on Namespace /
nscloud labels (`contains(matrix.runs_on_json, 'namespace') ||
contains(matrix.runs_on_json, 'nscloud')`); self-hosted Macs keep
their caches on local disk and github-hosted runners use
`actions/cache@v6` via the existing `Restore ccache (GitHub-hosted)`
step (#420). The brew cache only restores the bottle download cache —
it does NOT restore the brew config that would tell the runner
"updates are recent," so `brew update --quiet` is still required
even when the cache hits.

Incident: 2026-05-19 — PRs #2367, #2374, #2378, #2388 all wedged on
the macOS `Install ccache (macOS)` step within minutes of each other
because Namespace's runner image had drifted past the freshness
window the brew preamble enforces. Adding `brew update --quiet`
once unblocks the whole queue.

`brew update (macOS)` now returns early when `ccache` and `ninja` are both on
PATH: the only `brew install` calls in the macOS job are for those two tools,
each guarded by `command -v`, so on a gate VM (both baked) the update bought
nothing. Keep the guard in sync if a later step adds another `brew install`:
that step's tool must join the `command -v` list, or a stale-config runner
will fail its install.

## SignalGraph Phase 0 learnings (PR #153)

Gotchas surfaced while landing the four-phase SignalGraph follow-up:

- **AudioUnitSDK 1.4 uses `std::expected` (C++23).** Targets that `#include`
  AUSDK headers need `set_target_properties(<target> PROPERTIES CXX_STANDARD 23)`
  at the per-target level. `target_compile_features(<target> PUBLIC cxx_std_23)`
  alone is **not** enough when `CMAKE_CXX_STANDARD=20` is set at the repo
  root — CMake 3.24's policy makes CXX_STANDARD authoritative over feature
  requirements. Apply to both the `ausdk` target and every consumer
  (`pulp-format`, per-plugin `${target}_AU`). Symptom: GH-hosted mac fails
  with "no template named 'unexpected'"; local Xcode mac builds fine
  because Apple's libc++ is ahead. Linux/Windows are unaffected because
  they don't touch AUSDK.

- **`std::atomic<std::shared_ptr<T>>` needs C++20 libc++ which our
  toolchain doesn't ship.** The workaround is the deprecated
  `std::atomic_load_explicit(&shared_ptr_var, order)` /
  `std::atomic_store_explicit(&shared_ptr_var, value, order)`
  free-function overloads. These still work everywhere we build and
  preserve acquire/release semantics. Revisit when libc++ catches up.

- **Catch2 `REQUIRE` inside a `std::thread` body terminates the process.**
  The REQUIRE throws and std::thread's dtor calls std::terminate when
  unwinding across the thread boundary. For concurrency tests, use an
  `std::atomic<int>` failure counter from the worker and assert on the
  main thread after join.

- **GH-hosted macOS vs local mac for upstream SDK issues.** When an
  upstream SDK (AUSDK, VST3, …) breaks only on `macos-latest` while the
  exact same code builds on a developer's Xcode, that's an Apple clang
  version mismatch. Options: (a) pin the SDK to a known-good commit,
  (b) set CXX_STANDARD per target, (c) `gh pr merge --admin` if
  Linux+Windows Namespace are green and local mac validated. Don't
  chase GH-hosted mac issues on the PR branch — fix upstream or admin-merge.

- **FetchContent threejs clones hang on some macs.** The threejs git
  clone inside CMake's FetchContent step has hung indefinitely several
  times during fresh configures. Mitigations: reuse an existing
  configured build dir; `rm -rf build/_deps/threejs-*` then build only
  the targets that don't need it (e.g., `pulp-host`, `pulp-test-host`);
  or set `-DPULP_ENABLE_GPU=OFF` to bypass the threejs fetch entirely.

- **Fresh worktree cmake configure is expensive (~15+ min)** because every
  FetchContent dep re-populates. Reuse strategy: `git checkout -B
  feature/<new-phase> origin/main` on an already-configured worktree to
  inherit the populated `_deps/`. Saves ~70% on per-phase bootstrap.

- **Skill-sync + version-bump CI gates run on every push.** After each
  push that touches `tools/cli/`, `core/host/`, `.agents/skills/`,
  you'll likely need to (a) append a new bullet to `hosting/SKILL.md`
  or `cli-maintenance/SKILL.md`, and (b) run
  `python3 tools/scripts/version_bump_check.py --mode=apply` to update
  `CMakeLists.txt` + `CHANGELOG.md`. The gate reports "SDK X.Y.Z ✓
  bumped" when satisfied.
- **Android/Kotlin coverage is a separate Gradle lane, not the native coverage matrix.**
  The dedicated `android-kotlin-coverage` job provisions Java + the
  Android SDK/NDK, runs `:app:testDebugUnitTest` plus
  `:app:jacocoDebugUnitTestReport`, uploads the JaCoCo artifacts, and
  sends the XML to Codecov on main/manual coverage runs. Keep it separate
  from the Clang-based `coverage.yml` matrix, and keep it skipped on PRs:
  Android coverage is a Gradle/SDK lane, not a native profraw lane.

- **Release-time workflows must declare `permissions: contents: write`.**
  Both `release-cli.yml` and `sign-and-release.yml` write to the
  GitHub Releases API (create or patch the release, upload artifacts);
  `release-cli.yml` also fetches generated-notes content. Without an explicit job-level
  permissions block they inherit a read-only `GITHUB_TOKEN` on
  `push: tags` events and the `Create GitHub Release` step fails with
  `Resource not accessible by integration` — silent release failure
  that lost ~30 sign-and-release runs across v0.20.x → v0.41.0. See
  `ship` SKILL.md § "`sign-and-release.yml` must declare …" for the
  full gotcha; pulp #720 + #724 for the history. When adding a new
  release-time workflow, add the same block.

### Shipyard-drift detection — pre-push hook logs push origin (pulp #1406)

`.githooks/pre-push` writes every push to `.git/.shipyard-drift-log`
(tab-separated: timestamp, branch, sha, origin) so we can audit when
PRs went up via `shipyard pr` (the canonical full-validation path)
versus a direct `git push` (which silently bypasses skill-sync,
version-bump, diff-coverage, and SSH-host validation, turning CI
into the discovery channel).

**Origin signals** (any one marks the push as supervised):
- `SHIPYARD_PR_RUNNING=1` — set by shipyard's wrapper when it
  invokes git push internally. Upstream feature request open at
  the shipyard CLI repo to make this canonical.
- `PULP_VIA_SHIPYARD=1` — user-set fallback marker for supervised
  direct pushes (e.g. inside a `shipyard ship` retry, or when
  using `git push` deliberately under shipyard tooling that
  doesn't expose the env var yet).

**Behavior**:
- Push proceeds either way (escape hatches need to keep working).
- When neither var is set, hook prints a loud warning with the
  recovery checklist (rate-limit / shipyard-bug / SSH-down).
- The drift log is append-only and gitignored.

**When to suppress the warning** (acceptable temporary fallback):
1. GraphQL rate limit exhausted — verify with
   `gh api rate_limit --jq .resources.graphql.remaining` and
   note the reset time.
2. Shipyard tool itself fails — file an issue at the shipyard CLI
   repo, link it in the PR description.
3. SSH host unreachable — prefer `shipyard pr --skip-target NAME`
   (deliberate skip) over direct push.

In all three cases, set `PULP_VIA_SHIPYARD=1` on the direct-push
command to record the push as supervised AND suppress the warning.

After the obstacle clears, resume `shipyard pr` on the next PR.

### GitHub connectivity triage — prove the failing layer before declaring an outage

A timeout from one client is not evidence that "GitHub is down." GitHub exposes
independent API, web, Git, authentication, and Actions paths; one can fail while
the others remain healthy. Before parking publication or telling another agent
to wait, run this bounded escalation in the same time window. Define this
portable whole-process timeout first; unlike an SSH connect timeout, it also
bounds stalls after a connection succeeds:

```bash
bounded() {
  python3 - "$@" <<'PY'
import subprocess
import sys
import os
import signal

seconds = float(sys.argv[1])
process = subprocess.Popen(sys.argv[2:], start_new_session=True)
try:
    raise SystemExit(process.wait(timeout=seconds))
except subprocess.TimeoutExpired:
    print(f"timed out after {seconds:g}s: {' '.join(sys.argv[2:])}", file=sys.stderr)
    os.killpg(process.pid, signal.SIGTERM)
    try:
        process.wait(timeout=2)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait()
    raise SystemExit(124)
PY
}
```

1. Check GitHub's authoritative status and unresolved incidents:

   ```bash
   curl --max-time 15 -fsS https://www.githubstatus.com/api/v2/status.json
   curl --max-time 15 -fsS https://www.githubstatus.com/api/v2/incidents/unresolved.json
   ```

   A healthy status page does not prove every route works, but it forbids calling
   a client-local timeout a global outage.
2. Prefer the Shipyard App identity for GitHub operations:

   ```bash
   bounded 20 ghapp api repos/Generous-Corp/pulp --jq .default_branch
   bounded 20 ghapp api repos/Generous-Corp/pulp/pulls/PR --jq '{state,head:.head.sha,merged}'
   ```

   Try REST through `ghapp api` when GraphQL-backed `ghapp pr view` or `gh pr
   view` times out. A personal `gh` token failure does not invalidate the App
   token.

   On a host where Go-based `ghapp` or Shipyard hangs during DNS/TLS while
   `curl` succeeds, compare the bounded default call with Go's pure resolver:

   ```bash
   bounded 20 env GODEBUG=netdns=go ghapp api repos/Generous-Corp/pulp --jq .default_branch
   ```

   If only the pure-Go resolver succeeds, report a host cgo resolver failure,
   not a GitHub outage. It is safe to wrap that host's `ghapp` and Shipyard
   launchers with `GODEBUG="${GODEBUG:-netdns=go}"`; preserve an explicit caller
   override and keep the bounded probes. This exact failure has occurred on the
   M3 coordinator.
3. Probe the unauthenticated public REST or web path to separate GitHub reachability
   from local authentication:

   ```bash
   curl --max-time 20 -fsS https://api.github.com/repos/Generous-Corp/pulp/pulls/PR
   ```

   Record only fields actually returned; a partial response or HTML page is not
   proof of check state or merge completion.
4. Probe Git independently from API traffic. Try normal SSH first, then HTTPS,
   and, when port 22 is the failing layer, GitHub's supported SSH-over-443 route:

   ```bash
   bounded 20 git ls-remote git@github.com:Generous-Corp/pulp.git refs/heads/main
   bounded 20 git ls-remote https://github.com/Generous-Corp/pulp.git refs/heads/main
   GIT_SSH_COMMAND='ssh -p 443 -o HostName=ssh.github.com -o ConnectTimeout=10' \
     bounded 20 git ls-remote git@github.com:Generous-Corp/pulp.git refs/heads/main
   ```

   Verify the `ssh.github.com:443` host key through normal OpenSSH trust handling;
   never disable host-key verification. Fetch/`ls-remote` success with a hanging
   push usually points to a local pre-push gate or write/auth path, not GitHub
   read availability.

   A cancelled pre-push must not leave its diff-coverage build under PID 1.
   The gate supervisor isolates the build group, but remains in the hook's
   process group; external process managers may escalate TERM to KILL in about
   one second. Its signal path therefore forwards immediately and bounds grace
   below that escalation window before killing the isolated group. Preserve
   `test_signal_cleanup_beats_external_hook_group_escalation`: a longer grace
   can kill the supervisor first and strand Bash/CMake/compiler descendants on
   `/Volumes/Workshop`, causing load and removable-volume prompt churn after
   the push was supposedly cancelled.

   If the configured SSH agent itself stalls, retry the bounded 443 probe with
   the host's explicit approved key and `IdentitiesOnly=yes`, for example:

   ```bash
   GIT_SSH_COMMAND='ssh -p 443 -o HostName=ssh.github.com -o ConnectTimeout=10 -o IdentitiesOnly=yes -i /Users/danielraffel/.ssh/id_rsa' \
     bounded 20 git ls-remote git@github.com:Generous-Corp/pulp.git refs/heads/main
   ```

   This separates an agent integration failure from GitHub SSH availability;
   never copy a host-specific key path into another machine's configuration.
5. Use Shipyard's durable state before inventing a manual publication path:

   ```bash
   shipyard ship-state list
   shipyard ship
   ```

   For a failed or cancelled required run, re-run the `pull_request` run
   (`ghapp run cancel <run>` if it is still running, then `ghapp run rerun
   <run> --failed`) rather than `shipyard rescue PR --rerun-failed`
   (until Shipyard's rescue re-runs `pull_request` runs, it dispatches a branch-tip `workflow_dispatch` replacement, which is the wrong proof for a required check under strict protection; for a required `pull_request` run, `ghapp run cancel <run>` if it is still running, then `ghapp run rerun <run> --failed`).

   Plain `shipyard ship` automatically resumes its durable state. Use
   `--resume-from <stage>` only when intentionally selecting a known stage; the
   pinned Shipyard CLI has no `--resume` flag.

   `shipyard pr` remains the normal create/validate/merge path, and `ghapp pr
   merge PR --auto` is the server-side merge-on-green backstop. Pulp's merge
   queue rejects strategy flags such as `--merge` and `--squash`. Do not
   open a duplicate PR merely because a local watcher or CLI process died.
6. Inspect local processes when commands "hang." Stale `git fetch`, `git push`,
   `ssh git-upload-pack`, or `git-receive-pack` children from earlier retries can
   consume sockets indefinitely. Terminate only the exact processes this session
   started; never sweep unrelated agents' Git or build processes.

Use explicit per-probe timeouts and back off between retries. Report the boundary
precisely: API read unavailable, Git read unavailable, branch not pushed, PR not
created, checks unknown, or merge unverified. Declare a global GitHub outage only
when the status service reports one; otherwise say which tested routes failed.
Do not mark a whole program blocked while another independent publication or
validation route is still available.

### GraphQL exhaustion fallback

GitHub's GraphQL quota is independent from the REST `core` quota and is easier
to burn during broad PR sweeps because `gh pr list/view/merge --json ...`
queries large nested PR/check payloads. When GraphQL is exhausted, do not idle
and do not keep retrying GraphQL-backed commands in a loop.

Check quota explicitly:

```bash
gh api rate_limit --jq '.resources | {core, graphql}'
```

Fallback rules while `graphql.remaining == 0`:

- Use REST for status polling:
  `gh api repos/OWNER/REPO/pulls/PR`,
  `gh api repos/OWNER/REPO/commits/SHA/check-runs?per_page=100`, and
  `gh api repos/OWNER/REPO/actions/jobs/JOB_ID/logs`.
- Treat `gh pr view --json`, `gh pr list --json`, and `gh pr merge` as
  unavailable unless proven otherwise; those paths commonly fail before REST
  quota is close to exhausted.
- If a PR is verified green via REST (required checks green, no actionable
  failures in the checks being honored for that lane), merge via REST:

```bash
head_sha=$(gh api repos/OWNER/REPO/pulls/PR --jq '.head.sha')
gh api repos/OWNER/REPO/pulls/PR/merge \
  -X PUT \
  -f sha="$head_sha" \
  -f merge_method=squash \
  -f commit_title='subject (#PR)'
```

If REST merge returns `405 Base branch was modified`, refresh the PR's REST
state and check runs, recompute `head_sha`, and retry once after the base
settles only if the refreshed head SHA and green status are still the values
you intend to merge. If checks have re-queued or the head SHA changed,
re-evaluate before merging. This fallback is for GitHub API transport
exhaustion only; it does not relax the requirement to fix real CI, coverage,
sanitizer, or review failures.

## Self-hosted runner ops

Pulp's required `macos` branch-protection check on `main` routes
through the local self-hosted fast-gate class declared in
`tools/scripts/runner_topology.json` (via the
`PULP_LOCAL_MACOS_RUNS_ON_JSON` repo variable, consumed by
`.github/workflows/build.yml` → `resolve-provider`). When that runner
wedges, every PR's `macos` check sits queued indefinitely and all PRs
land in `mergeable_state=blocked`.

Shipyard v0.55.0+ ships a complete operational toolkit for this
class of problem — **prevent → recover → keep current**. Pulp pins
Shipyard ≥ 0.56.2 in `tools/shipyard.toml` so recovery, update, and
`shipyard wait pr` all have REST fallback paths when GraphQL is rate-limited
or unavailable. The authoritative reference lives in Shipyard's
`skills/ci/SKILL.md`; this section is the Pulp-side quick reference +
Pulp-specific gotchas.

### Recover — `shipyard rescue <PR>` (v0.53.0+)

**What rescue starts is a `workflow_dispatch` on the branch tip**, for queued and
(with `--rerun-failed`) completed runs alike; it re-runs nothing. That moves an
advisory or stuck queued run, but a required `pull_request` check it replaces is
then proved on the branch tip rather than `refs/pull/N/merge`. For a required
check, re-run the `pull_request` run instead (`ghapp run cancel <run>` if it is
still running, then `ghapp run rerun <run> --failed`).

```bash
shipyard rescue <PR>                # cancel queued runs + redispatch
                                    # to github-hosted (default)
shipyard rescue <PR> --rerun-failed # also dispatch branch-tip replacements
                                    # of completed/cancelled runs
shipyard rescue <PR> --dry-run      # preview without acting
shipyard rescue --all-stuck         # repo-wide sweep
shipyard rescue <PR> --to github-hosted   # explicit provider
```

One command replaces the legacy 5-step recipe (`runner-watchdog --fix`
→ `gh run rerun --failed` → `shipyard cloud handoff run --apply`
manual sweep). Safe under load — does not mark required checks as
`failure`. Cross-link: Shipyard `skills/ci/SKILL.md#rescuing-wedged-
runners-shipyard-rescue`.

After a rescue, prefer `shipyard wait pr <PR> --state green` over manual
polling. Shipyard v0.56.2 adds a REST fallback for this wait path; use
`--no-fallback` only when a caller must fail instead of polling.

### Prevent — `shipyard runner watch --kill-hung-workers` (v0.54.0+)

```bash
# One-time setup on each persistent self-hosted runner host:
shipyard runner watch --kill-hung-workers
# Pair with launchd / systemd for unattended ops.
```

Host-side daemon that auto-cancels stale queued runs AND auto-kills
hung `Runner.Worker` processes (snapshot → SIGTERM → grace → SIGKILL
→ reap children → quarantine partial builds → verify Runner.Listener
→ optionally wait for GitHub status flip). Implies `--fix`. Emits
`runner.watch` JSON envelopes (`event=auto_kill_worker`,
`phase ∈ {attempt, killed, failed, no-pid-found}`) for telemetry.

Cross-link: Shipyard `skills/ci/SKILL.md#preventing-wedges-runner-
watch--kill-hung-workers`.

### Keep current — `shipyard update` (v0.55.0+)

```bash
shipyard update --check --json   # report installed vs available
shipyard update                  # apply latest stable
shipyard update --to v0.56.2     # pin / rollback to Pulp's minimum
shipyard update --dry-run        # plan only
```

Replaces the bootstrap-only `curl … install.sh | sh` workflow. Pulp's
CI / daily cron should run `shipyard update --check --json` to surface
drift; humans run `shipyard update` to apply.

### Pulp-specific gotchas (real wedge patterns)

- **Persistent native runners need an offline-safe bootstrap.** A runner can
  wedge inside `SystemNative_OpenDir` / `open$NOCANCEL` before a workflow step
  starts when its captured `.path` probes Homebrew first or its Rust homes are
  symlinked onto a slow/offline external volume. Fleet policy keeps
  `/usr/bin:/bin:/usr/sbin:/sbin` first, pins Actions runner `2.335.1` with
  auto-update disabled, and places `RUSTUP_HOME` / `CARGO_HOME` under each
  runner's local `_toolcache`. Verify/apply this through the fleet manifest;
  apply refuses an active `Runner.Worker` and never retries or reroutes a job.
- **iOS AUv3 try-compile hangs.** `test/cmake/test_ios_auv3_configure.sh`
  shells `xcodebuild CMAKE_TRY_COMPILE.xcodeproj build` which can
  deadlock on `simctl` / keychain / codesign on the self-hosted host
  (observed 2026-05-13). The `runner watch --kill-hung-workers` daemon
  detects the stall via `Runner.Worker` not making progress for >5 min
  and kills it cleanly.
- **Test binaries open real windows on the dev mac.** Several
  `pulp-test-*` binaries (auval validation, headless-view variants,
  iOS AUv3 try-compile, visual-harness tests) create macOS surfaces
  during CI. Because the runner runs as the human's user account,
  those windows pop on the dev mac's display. Either move the runner
  to a dedicated user account, or accept the brief popups.
- **PRs that touch CI/runner workflows need a manual handoff.** If the
  PR's macOS lane was cancelled by the wedge, even after `rescue` the
  PR may need a fresh push to retrigger the version-skill-sync check
  too. For the required `macos` run itself, re-run it rather than
  rescue it (until Shipyard's rescue re-runs `pull_request` runs, it dispatches a branch-tip `workflow_dispatch` replacement, which is the wrong proof for a required check under strict protection; for a required `pull_request` run, `ghapp run cancel <run>` if it is still running, then `ghapp run rerun <run> --failed`).
- **launchd agent exit 75 + "lease denied … rc=2" → check the plist PATH
  for `/usr/sbin` FIRST.** Before suspecting tart, network, or auth. A
  runner agent crash-looping under `KeepAlive` with last-exit **75**
  (`EX_TEMPFAIL`) and `lease denied … rc=2` in its log, with no VM ever
  booting and jobs queueing forever, is this: tartci's `host_profile.py`
  shells bare `sysctl` (which lives at **`/usr/sbin/sysctl`**) to read
  `hw.ncpu` / `hw.memsize`. launchd agents run a minimal PATH, and the
  generated plist's PATH omits `/usr/sbin` — so `sysctl` raises
  `FileNotFoundError`, `host_profile.py` exits 1, the lease governor
  cannot compute a memory budget, and it denies every lease (failing
  CLOSED, which is correct). The lane is silently dead. Diagnose and fix:

  ```bash
  launchctl list | grep tart-runner        # last-exit 75 = this bug
  # inspect EnvironmentVariables:PATH in the plist; if /usr/sbin is absent:
  # append ":/usr/sbin:/sbin", then reload the agent.
  ```

  After the fix the agent goes exit 75 → 0 and logs `lease acquired …
  cores=6 mem_mb=8192`. Agents that already carry `/usr/sbin` are exit 0;
  the failing set is exactly the `/usr/sbin`-missing set.
- **Non-interactive `ssh host 'cmd'` does not source `.zprofile`,** so it
  lacks `/opt/homebrew/bin` and reports Homebrew tools as missing — this
  produces a FALSE "tart is not installed" census result. Use
  `ssh host 'zsh -lc "…"'` for any host census.
  **Better: do not hand-roll the census.** `python3 tools/fleet/probe_remote.py
  --hosts m1,m3 shipyard tart` runs under a login shell, resolves an executable
  FILE by scanning PATH (never `command -v`, which answers with the shell's
  opinion — `ghapp`/`shipyard` are *functions* from `~/.config/whence/hook.sh`
  and resolve regardless of PATH), prints *where* each binary is plus its
  version, and exits **3** rather than claiming absence when the connection,
  the shell, or one of its own controls fails. This rule was written here and
  still produced a false `shipyard: MISSING` on m3 twice in two days, which is
  why it is now a tool and not only a sentence.
- **`TART_HOME` is per-host BY DESIGN — never default it.** Every Pulp VM tool
  now resolves it through `tools/ci/lib/tart-home.sh`: explicit environment,
  then the host profile's `vm_home`, otherwise a loud error. Do not restore a
  host/path table or a guessed `$HOME/VMs`/`/Volumes/.../VMs` fallback. A bare
  `tart list` using an unbound default store is not proof that the host is idle:
  if `tart run` processes or guest setup exist simultaneously, the result is
  **unknown**. Resolve the receipt-bound profile, query its exact store, and
  corroborate process state before any active-work decision. Pulp's topology
  checker can compare supplied profile/receipt/source-manifest fixtures; live
  store/process reconciliation belongs in TartCI.

### Anti-pattern (legacy)

- `planning/scripts/runner-watchdog.sh --fix` — superseded. Use
  `shipyard rescue` (recover, PR-side) or `shipyard runner watch
  --kill-hung-workers` (prevent, host-side).

### Composition with `Version-Bump` gate

`shipyard rescue` does not interact with the `Enforce version & skill
sync` check. If a PR title or live commit-derived signal starts with `fix:` /
`feat:` and the branch lacks either a `chore: bump versions` commit OR a
`Version-Bump: skip reason="..."` trailer in the range, the
version-skill-sync check fails independently. The trailer block must
be CONTIGUOUS (no blank line between `Version-Bump:` and any other
trailer like `Co-Authored-By:`) or git's `interpret-trailers` won't
recognize it. Verify with
`tools/scripts/version_bump_check.py --mode=report --base=origin/main
--require-bump-for-fix-feat --pr-title="..."` which prints
`bypass honored` when the trailer parses correctly.

### Manual machine-side recovery (true last resort)

If `shipyard rescue` doesn't help (e.g. the runner's host OS itself is
unresponsive, not just the Worker), the machine-side recovery is:

1. SSH the runner host (or open Terminal locally if it's the dev mac).
2. `ps -ef | grep '[R]unner.Worker'` — confirm orphan Worker PIDs.
3. `kill <pid>` (gentle), `kill -9` after 30 s grace.
4. Restart via `~/actions-runner/svc.sh restart` or `launchctl
   kickstart -k gui/$(id -u)/actions.runner.<owner>-<repo>.<name>`.
5. After restart: `shipyard runner watch --kill-hung-workers` (one-time
   foreground) verifies the host is healthy before enabling the
   permanent daemon.

Agents should NOT do step 1–4 themselves; ask the human via
`PushNotification`. Agents CAN and SHOULD run the PR-side recovery
without waiting: `shipyard rescue` for queued runs, and for a required
`pull_request` run that failed or was cancelled, a re-run (until Shipyard's rescue re-runs `pull_request` runs, it dispatches a branch-tip `workflow_dispatch` replacement, which is the wrong proof for a required check under strict protection; for a required `pull_request` run, `ghapp run cancel <run>` if it is still running, then `ghapp run rerun <run> --failed`).

## Cobertura artifact verification (A2 first cut, 2026-05)

The "Cobertura is structurally non-empty" assertion (pulp #605 — a well-formed XML with `lines-valid="0"` gets rejected by Codecov v5 as "Unusable report") used to live as an inline `python3 -c '...'` heredoc in `coverage.yml`, duplicated for the native and Python lanes.

It now lives in `tools/scripts/verify_cobertura_xml.py`. Both lane verifications call:

```bash
python3 tools/scripts/verify_cobertura_xml.py "$xml" \
  --label "<lane>.xml" \
  --hint "<upstream-step-likely-broken>"
```

If you add a third Cobertura artifact (e.g. a future Kotlin lane), reuse the same script — do not paste a new heredoc. Tests in `tools/scripts/test_verify_cobertura_xml.py` cover missing file, empty file, unparseable XML, lines-valid=0 (with and without `--hint`), lines-valid>0, and label propagation. The pattern follows B1's `classify-subject` extraction — script over inline-Python, single source of truth.

## Format validator baseline diff gate

`.github/workflows/format-baseline-diff.yml` runs the format-validator baseline diff (`tools/scripts/format_baseline_diff.py`) whenever a PR touches `core/format/**`, `core/host/src/plugin_slot_*`, `core/host/include/pulp/host/plugin_slot.hpp`, the baseline fixtures, or the scripts themselves.

Behavior:

- Builds `PulpEffect` (AU + VST3 + CLAP) in Release on the self-hosted macOS lane.
- Installs the three bundles into `~/Library/Audio/Plug-Ins/{Components,VST3,CLAP}/`.
- Captures normalized output from `auval`, `pluginval`, `clap-validator`.
- Diffs against committed fixtures in `test/fixtures/format-baseline/`.

Re-capture procedure (when a diff is intentional):

```bash
tools/scripts/format_baseline_capture.sh --build --plugin PulpEffect
```

Commit the updated `test/fixtures/format-baseline/*.txt` files in the same PR. No exception path — intentional behavior changes update the baseline; unintentional regressions get fixed at the source.

### When this gate goes red, read the validator's own output first

The failure that looks like a Pulp regression is usually the validators not
running at all, and the message `All N validator(s) exited non-zero` does not
distinguish the two. Do not start from the workflow log's summary line:

- The job uploads a **`format-baseline-validator-output-*` artifact** on every
  run (`if: always()`) holding each validator's raw output, its exit code, and
  the normalized capture. That is the evidence; start there.
- The log also carries each failing validator's exit code and the first 20
  lines of its output, which is usually enough without downloading anything.
- **A non-zero validator exit is ambiguous by nature.** `auval` and
  `clap-validator` exit non-zero both when they run and report findings and
  when they cannot load the plugin at all. A fast fail (well under a second)
  points at the latter — a real `auval` pass takes seconds.
- **Refresh `AudioComponentRegistrar` after installing and after removing the
  AU bundle on self-hosted runners.** The registrar caches component metadata
  across jobs. Without `killall -9 AudioComponentRegistrar` plus a short wait
  after the copy, `auval` can see the path but fail immediately with `Cannot
  get Component's Name strings` / error `-50`; without the cleanup refresh, a
  later job can retain the removed component's metadata. This is the same
  discipline used by `validate.yml`, the DAW-bench preflight, and
  `pulp doctor --au-cache`.
- Nothing outside `--diag-dir` survives: the capture writes into a temp dir the
  diff script deletes on every return path. A run invoked without `--diag-dir`
  leaves no evidence at all.

Two structural properties worth knowing before trusting a red here: the gate
**passes when 1 of 2 validators fails and fails when 2 of 2 do**, so its verdict
turns on validator availability as much as on plugin behavior; and with no
committed fixtures in `test/fixtures/format-baseline/` it is in bootstrap mode,
where it cannot detect a regression at all. `concurrency.group` is per-ref, so
it does not serialize two different PRs — co-located runners sharing a `$HOME`
can race over the fixed `~/Library/Audio/Plug-Ins/PulpEffect.*` install paths
and each other's `if: always()` cleanup.

Companion-track item U-3 in `planning/2026-05-17-refactor-roadmap-final.md`.

## Source-tree pollution: root-allowlist mode

`tools/scripts/source_tree_pollution_check.py` now has a fourth mode beyond `stage` / `push` / `files`: **`--mode=root-allowlist`**.

The root-allowlist mode reads `git ls-tree --name-only <rev>` and fails if any top-level entry is not in `ALLOWED_ROOT_PATHS` (a frozenset declared at the top of the script — ~51 entries covering hidden config, root docs, root build/config files, and subsystem directories).

Wiring:

- `.githooks/pre-push` invokes `--mode=root-allowlist --rev HEAD` right after the existing `--mode=push` check. Hard-fail; no env-var bypass.
- `.github/workflows/source-tree-pollution-check.yml` runs the same mode in CI. Triggers on `paths: ['**']` (the check is ~5s — no point gating). Catches direct REST / admin merges that skip the pre-push hook.

Adding a new top-level entry requires the same-PR allowlist update — the gate's error message points contributors to the exact line in the script. See the new "Repo-root hygiene" section in `CONTRIBUTING.md` for the contributor-facing explanation.

Companion-track item U-1 in `planning/2026-05-17-refactor-roadmap-final.md`.

## Generic macOS overflow on `workflow_dispatch`

`resolve-provider` in `.github/workflows/build.yml` applies generic macOS
overflow logic on both `pull_request` and `workflow_dispatch` events. The
current selector is `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON`; the bare
`local-only` sentinel disables overflow, while an unset variable restores the
GitHub-hosted `macos-15` default.

Pre-2026-05-19 behavior gated overflow on `EVENT_NAME == "pull_request"` only, which silently routed `shipyard pr` ship cycles (`workflow_dispatch`-triggered) back to the local self-hosted Mac. That defeated the 2026-05-18 cloud cutover for the path most contributors hit.

Precedence on `workflow_dispatch`:
1. `inputs.macos_runner_selector_json` (operator override) — always wins.
2. Generic overflow when local Mac BUSY ≥ threshold, unless `local-only`.
3. Local default (`PULP_LOCAL_MACOS_RUNS_ON_JSON`).

Manual `workflow_dispatch` with an explicit selector input still overrides; the fix only changes behavior for dispatches that arrive without one (which is the `shipyard pr` shape).

## Change classifier — skip the native build for non-code PRs

`build.yml` has a `classify` job (ubuntu, ~10 s) that runs
`tools/scripts/classify_changes.py` to decide `native_build_required`.
When a PR touches no C++/Swift build input (docs, `*.md`, `.githooks/`,
`.shipyard/`, etc.), the `build` matrix and `windows-msvc-release-gate`
are skipped at the job level — no runner is allocated, no Skia/Dawn
compile — and the `macos`/`linux`/`windows` alias jobs report a fast
green from Ubuntu.

Key facts:

- `classify_changes.py` is **fail-closed**: any uncertainty, git error,
  or empty diff -> `native_build_required=true` (run the build).
  Skipping is the optimization; running is the safe default.
- The skip-safe set is a deliberately small allowlist (`*.md` anywhere,
  `docs/`, `planning/`, `.githooks/`, `.shipyard/`, `.shipyard.local/`,
  a few exact files). The pure-Python
  `tools/scripts/test_prepush_gate_supervisor.py` regression is one exact
  exception because it only exercises the skip-safe `.githooks/` supervisor;
  do not generalize that exception to neighboring scripts. Everything else —
  including `core/**`, all `CMakeLists.txt`, `tools/cmake/**`, `tools/scripts/**`,
  `.github/workflows/**`, and the classifier itself — forces the
  native build.
- **Deny-list exception: `docs/migrations/*.md` forces the build.**
  Those `.md` files are globbed with `CONFIGURE_DEPENDS` into the
  generated `migration_index.cpp` by `tools/cli/CMakeLists.txt`, so
  `FORCE_BUILD_PREFIXES` overrides the `.md`/`docs/` skip-safe rules.
  Any future doc path that feeds codegen must be added there too.
- Diffs are collected with `git diff --no-renames` so a code→docs
  rename can't hide the old code path and wrongly classify skip-safe.
- The required `macos` check is now produced by a dedicated `macos`
  alias job (`if: always()`), NOT by the build matrix leg. The matrix
  leg is named `macOS (ARM64) [<provider>]` uniformly with linux/windows.
- The alias jobs are **fail-closed on a `classify`-job failure**: if
  `needs.classify.result != 'success'` the `macos` gate fails RED
  rather than trusting an unwritten/empty `native_build_required`.
- A release-bot-generated `release/version-bump` PR is the one narrowly
  permitted semantic exception to the path allowlist. Root `CMakeLists.txt`
  and plugin JSON still classify as native first; the workflow may override
  that result only when the protected base's
  `tools/scripts/generated_version_bump_check.py` proves one signed bot commit,
  exact current-main parentage, the fixed branch/title/marker, one associated
  PR, and a candidate tree byte-identical to rerunning the protected base's
  version-at-land writer (including derived projections). A candidate behind
  exactly one prior queue entry qualifies only in the proven #7771 shape: its
  original protected base is the prior group's first parent, the writer and its
  derived generator's complete local executable dependency closure did not
  change, trusted derived generators are executed from that original base, and
  the complete merge-group tree is exactly cumulative base plus the regenerated
  version projection. Any missing script, API/signature error, nested/unknown
  topology, writer drift, extra byte, or ambiguous association retains the full
  native path. The verifier's own PR therefore cannot approve itself.
- **The bump fast path mostly refused in merge groups, and nothing said why.**
  On 2026-10-22 only 2 of 13 bump merge groups took it; the rest ran the full
  `macos` gate (about 9 gate-hours a day). Main had usually moved more than one
  queue entry past the bump's parent, so `classify` resolved no trusted base and
  never asked the verifier. `classify` now leaves a `bump-fast-path` notice on
  every bump run (`taken` or `refused: <reason>`), and
  `tools/scripts/bump_fastpath_report.py` (weekly in `bump-fastpath-weekly.yml`)
  counts them. Read that count before changing the verifier, so a fix targets
  the refusal that actually happens.
- **The exact projection refuses a bump it cannot reproduce byte for byte.**
  Over 3 days (2026-10-27..30) 37 of 42 bump runs were taken; the 5 refusals
  cost about 100 `macos` gate-minutes (a migration note added or removed, a group
  already carrying an earlier queue entry, a moved base). The verifier now has a
  second pass, `--allowlist-diff`, run only after the exact pass refuses: the same
  signed single-commit bump must carry the `Version-Bump-Applied:` marker, and its
  diff and the event's own diff must sit inside the protected base's
  `writer_allowed_globs` (`version_at_land.paths_outside_writer_allowlist`, the
  list the writer checks itself against). A group that batches the bump with any
  other change leaves the allowlist and runs the full suite. A moved base that
  resolves no trusted verifier is still refused. Allowlisted code/build files
  change only their version values (`CONTENT_BOUNDED`: the CMake `project`
  VERSION, the capability counters); any other byte keeps the full suite.
- **Bot identity is the signing key, not the author.** Every agent key on the
  `danielraffel` account verifies on GitHub, and author name/email are free
  text, so a forged `pulp-release-bot` commit passes every identity field. Both
  verifier passes require the key embedded in the verified `SSHSIG` to match
  `tools/scripts/release_bot_signing.json` read from the protected base. Rotate
  `RELEASE_BOT_SSH_SIGNING_KEY` by landing its public key there first.
- **Advisory workflows skip the bump.** `coverage.yml`,
  `control-shipping-native.yml`, `examples-validation.yml` and
  `intel-portability.yml` AND `github.head_ref != 'release/version-bump'` into
  every job's `if:`, so bump PRs no longer start hosted Windows, macOS, Linux and
  coverage runs. A new job in one of them needs the same guard;
  `test_bump_fastpath.py` fails without it.
- **PR-event bump runs never fast-path unless `PULP_BUMP_FASTPATH_PR_MERGE_REF=1`.**
  `GITHUB_SHA` on a `pull_request` run is the synthesized `refs/pull/N/merge`
  commit, and a freshly opened bump PR's payload has a null/stale
  `merge_commit_sha` and no `after`, so the default verifier logs
  `workflow head is unrelated to the pull request event` and the run takes the
  full native build (only merge groups skip). The opt-in repo variable makes the
  workflow pass `--accept-pr-merge-ref`, which accepts the checkout only when it
  is HEAD, its parents are exactly `[base.sha, head.sha]`, and its tree equals
  the head tree. The flag reaches only a base verifier that knows it; an older
  base rejects the unknown flag and keeps the full path, so the variable has no
  effect until this verifier is on the bump PR's base.
- To change what counts as skip-safe: edit `SKIP_SAFE_PREFIXES` /
  `SKIP_SAFE_EXACT` / `FORCE_BUILD_PREFIXES` in `classify_changes.py`
  and add a case to `test_classify_changes.py`. Never widen the
  allowlist without a test.

Companion plan: `planning/2026-05-19-ci-optimization-plan.md`.

## macOS runner routing — event-class JIT primary, reviewed hosted overflow

**A routing var describes REALITY; `build.yml`'s `||` default is only the
fallback.** Read the live variable before reasoning about where a leg runs —
the workflow's literal default is what happens when the var is *unset*, not
what happens.

`tools/scripts/runner_topology.json` is the single reviewed lane-to-selector
contract; do not copy its arrays into this skill. Reconcile it against live repo
variables and service history with:

```bash
python3 tools/scripts/runner_topology_check.py --mode=report
```

The contracted required gate is the M1/M3/M5 JIT pool. The JSON records the
legacy base selector; `build.yml` replaces `pulp-gate-fast` with the exact PR or
merge-group event class before assignment. The reviewed overflow contract is
GitHub-hosted `macos-15`; `local-only` remains its explicit disable sentinel,
and paid Namespace variables remain unset. Read both surfaces together for the
effective selector.

**Required/advisory isolation.** The `pulp-build*` and `pulp-preamble*` labels
are reserved for required merge-gate work. Example validation and format
baseline validation resolve `PULP_ADVISORY_MACOS_RUNS_ON_JSON`, falling back to
hosted `macos-15`; the real-GPU web proof resolves
`PULP_ADVISORY_GPU_MACOS_RUNS_ON_JSON` and skips when it is unset. Both paths
pass through `tools/scripts/resolve_advisory_macos_runner.py`, which rejects
required-pool label prefixes and rejects a configured self-hosted selector that
lacks a `pulp-advisory-*` identity. Hosted strings are accepted only from the
resolver's explicit reviewed allowlist; do not broaden it to a numeric pattern.
Do not work around the identity guard by assigning an advisory label to a
required runner. A local advisory lane needs its own tartci supervisor,
governor capacity, and GitHub runner label. Shipyard and tartci are the
placement/control path; do not use Orchard.

MacOS overflow is currently **disabled**, so saturated required work remains on
the fast local JIT pool. Namespace vars are deliberately UNSET for cost control
— do not treat them as an available lane.

**A Linux/Windows runner without a `pulp-host-*` label is invisible to every
lane.** Those lanes pin a machine, and GitHub selects a runner only when it
carries EVERY requested label — so a supervisor registering just
`self-hosted,Linux,ARM64,pulp-build-linux` yields a runner that is online, idle,
and unselectable, with no error anywhere. **Do not diagnose that as runner
saturation**: `runner list` shows free runners, the queue shows waiting jobs, and
both are true at once. The tell is a free runner whose label set is a strict
subset of the lane's. Seen live as 3 free Linux runners against 8 queued Linux
jobs. `tools/ci/tart-runner-linux.sh` and `qemu-runner-windows.sh` now refuse to
register unless a host tag is declared (`--host-tag` / `PULP_RUNNER_HOST_TAG`, in
the LaunchAgent); see the `tart-ci` skill for the tag vocabulary and why
`shipyard runner tag` (`studio`) is not the routing label (`pulp-host-macstudio`).

If `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON` is unset, `build.yml`'s default
takes over and overflow goes to GitHub-hosted `["macos-15"]`. That default is
the safety net, not the design.

The `resolve-provider` job in `build.yml` decides per-run where each
`Build and Test` macOS leg runs:

- **Local first.** While the local self-hosted Macs have spare capacity
  the macOS leg routes to them (`PULP_LOCAL_MACOS_RUNS_ON_JSON`).
- **Overflow is disabled live.** `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON`
  is the `local-only` sentinel, so saturation leaves the leg on the fast
  local JIT pool. If an operator deliberately re-enables overflow, that
  variable supplies its selector; unsetting it falls back to free
  GitHub-hosted `macos-15`.
- **Historical capacity-aware implementation (`#3299`).** Before event-class
  V2 and the live `local-only` sentinel, "saturated" was decided by SUPPLY
  first, not just DEMAND. `_count_idle_local_runners()` queries
  `actions/runners` for self-hosted macOS runners that are `online` AND
  `busy == false` carrying `LOCAL_MAC_RUNNER_LABEL`. If **any** idle
  local runner exists, the leg stays local — never overflow while a
  Studio or the M5 sits idle. Only when there is no known idle local
  supply does it fall back to the older demand heuristic
  (`_count_busy_local_mac_runners() >= PULP_LOCAL_MAC_OVERFLOW_THRESHOLD`,
  default 2). The idle probe's failure mode is *unknown* (`-1`), which
  falls through to the demand heuristic — a probe blip never silently
  force-overflows. Before `#3299` the fixed threshold of 2 overflowed a
  3rd leg to the (saturated, ARM-incompatible) hosted pool while the 3rd
  Studio + the M5 were idle — the saturation-timeout failure below.
- **Operator override.** A `workflow_dispatch` `macos_runner_selector_json`
  input always wins.

### Skia provisioning on the macOS leg

`build.yml` runs a **"Fetch prebuilt Skia (macOS)"** step before
Configure. The Skia `.a` libraries are LFS-declared but not committed,
so a fresh checkout has only pointer files — without real Skia,
`FindSkia.cmake` sets `PULP_HAS_SKIA=FALSE` and any examples-ON / GPU
build fails the Configure gate (`examples/design-tool`). The step
unconditionally runs `tools/scripts/fetch_skia_for_release.py
darwin-arm64` (pinned, sha256-verified asset from
`tools/deps/manifest.json`).

The script is **idempotency-stamped**: after a successful unpack it
writes the asset sha256 to `external/skia-build/.skia-asset-sha256`. On
the next run it skips the ~250-500 MiB download only when that stamp
matches the *current* manifest pin. On a self-hosted runner
(`clean: false`) Skia persists between builds, so the common case is a
fast no-op — but a `manifest.json` Skia pin bump changes the expected
sha, the stamp no longer matches, and the asset is re-fetched. Never
guard the fetch on "is `libskia.a` present?" alone: a stale local
library would silently shadow a new pin (pulp #2458 follow-up).

### A JIT lane's IDLE state is indistinguishable from DEAD

**NEVER infer a dead lane from a runner census.** The macOS and Linux VM lanes
are JIT: a runner registers with GitHub **only while serving one job**, then
deregisters. So "zero runners carry `pulp-build-vm`" in `actions/runners` is
**both** the healthy-idle state **and** the dead-lane state. The census cannot
tell them apart.

This has already caused a real misdiagnosis: a census showed 0 runners carrying
`pulp-build-vm` / `pulp-build-vm-release`, that was read as "dead labels", and
three lanes were rerouted onto GitHub-hosted `macos-15` — moving work **off
healthy VMs**. The supervisors were alive and booting VMs the whole time. The
reroute was reverted.

- **A label-satisfiability check is the WRONG instrument for a JIT lane.** It
  would false-alarm every idle night. Satisfiability checks are valid only for
  **persistent** runners — e.g. the bare-metal `pulp-build-studio` Studios.
- **The only signal that distinguishes alive from dead on a JIT lane is QUEUE
  AGE.** If jobs are being served, the lane is alive regardless of the census.
- **Queue DEPTH is not stall.** 40 queued runs with a 5-minute median age is
  healthy churn from many concurrent agents.
- **Do not set a naive age threshold.** Measured healthy baseline (2026-07-16):
  median queue age 5 min, oldest 31 min, 3 runs >30 min under normal busy load.
  A ">30 min = broken" alarm fires on a healthy pool.

To check a JIT lane is alive, look host-side (supervisor running, VMs booting)
rather than at the label:

```bash
ssh <host> 'zsh -lc "launchctl list | grep tart-runner"'   # last-exit 0 = healthy
```

### An online JIT runner can still be phantom capacity

Runner presence is not assignment proof. On 2026-08-30, M1 and M5 minted
Pulp runners with the exact PR-head labels and GitHub reported them online and
idle in the organization runner inventory, while Pulp's repository runner
inventory exposed no usable row and every PR-head `macos` job stayed queued.
The event-class label split was correct; registration authority had not been
split with it.

The governed Tart fleet contract is class-specific on every M1/M3/M5 profile:

- `pulp-build-merge-group` registers through Pulp's repository-scoped group `1`
  and derives merge priority `110`.
- `pulp-build-pr-head` registers through Pulp's repository-scoped group `1` and
  derives PR priority `100`.

Both classes must remain repository-scoped because a `merge_group` ref cannot
satisfy the protected organization group's main-ref workflow restriction.
Never collapse the classes back into one static label set or move either to
group 3. A runner is proven usable only when it appears in Pulp's repository
runner endpoint, becomes busy, and its exact name binds to the queued job.
`online` plus `busy=false` in the organization inventory is not capacity
evidence.

If the repository cannot see an online runner, do not rerun the PR, weaken the
labels, or add hosted overflow. Inspect the loaded profile's
`TARTCI_RUNNER_WORKFLOW_TIER_GROUPS`, registration scope, and TartCI denial
receipt. Deploy the reviewed TartCI profile transactionally at an idle boundary,
then require a real repository-visible assignment receipt. TartCI's keyed denial
fuse prevents repeated VM churn after a 401/403/404 JIT denial; a pre-lease
registration-token capability probe is the follow-up that moves the first auth
failure ahead of VM boot.

### The unifying invariant — no name without a heartbeat

> **A name is trustworthy iff an automated process dereferences it on a
> schedule and alarms on failure.**

A host registry entry, a test asserting a hostname, a runner label, a
`TART_HOME` path — each is a name written where it is consumed and dereferenced
by nothing. Every one of them rots silently and is discovered only during an
outage. When you add a name to CI config, ask what dereferences it on a
schedule; if the answer is "nothing", it is already suspect.

The overflow target is `OVERFLOW_MACOS_RUNS_ON_JSON`, which defaults to
`["macos-15"]`. The repo variable `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON`
overrides it: set it to a different runs-on selector to change the
target, or to the sentinel `local-only` to disable overflow (macOS
pinned to the local runner). An *empty* variable value does NOT disable
overflow — GitHub treats unset and empty identically — so `local-only`
is the explicit off switch. Routing is decided
**once per run, at dispatch** — a leg already sent to `macos-15` is not
migrated back to local if the Mac frees up; cloud overflow is parallel
capacity, not a queue waiting on the Mac. Namespace is no longer a
routing target (cut for cost, 2026-05-20). The matrix leg name's
`[<provider>]` suffix reflects the real route (`local` / `github-hosted`
/ `operator`).

### Recover a saturated/wedged macOS gate (don't debug it)

The required `macos` check failing at **~28–32 min with no test output**
is almost never a test failure — it is a **saturation timeout**: the leg
overflowed to a contended pool (or queued behind busy local runners) and
never actually ran. Recover; do not go spelunking in logs for a bug that
isn't there. Confirm by opening the failed job — a saturation timeout has
no compile/ctest lines, just a runner-acquisition gap.

The recovery rules, learned the hard way:

1. **The required `macos` check is satisfied ONLY by the `pull_request`
   run's macОС job.** A `workflow_dispatch` run (e.g. an
   `macos_runner_selector_json` operator-override that you route to an
   idle runner) will go green, but its success does **NOT** supersede or
   satisfy the PR's required check. Branch protection keys off the
   `pull_request`-triggered run specifically.
2. **Re-run the PR run, don't dispatch a new one.**
   `gh run rerun <pr-run-id> --failed` re-runs the failed macОС leg
   *within the pull_request run* → satisfies the gate. `gh workflow run`
   creates a `workflow_dispatch` run, which (per #1) does not. Find the
   PR run with `gh run list --branch <branch> --workflow build.yml`.
3. **NEVER `gh run cancel` the auto `pull_request` run.** A cancelled
   run leaves a sticky `macos = CANCELLED/FAILURE` check on the PR that a
   later dispatch run cannot overwrite; you then *must* `gh run rerun`
   the cancelled run to clear it. Let it finish or rerun it — don't
   cancel it.
4. **Check real capacity before assuming "stuck."** For the current M1/M3/M5
   JIT gate, a runner census alone proves neither idle capacity nor outage.
   Inspect queue age, each host's enabled Pulp supervisors and lease/VM state,
   then require repository-visible exact assignment evidence. See "Current
   required-macOS truth" and "An online JIT runner can still be phantom
   capacity" above. Persistent-runner census instructions from the former
   Studio topology are historical and must not be applied to this pool.
5. **Batch stuck PRs into one.** When several PRs are wedged on the gate,
   combining them into a single PR (cherry-pick onto one branch) cuts N
   macОС runs to 1 — landed `#3411` (four PRs) this way on one local run.
6. **The durable fix is `#3299`** (capacity-aware routing above) — it
   stops the overflow-to-saturated-pool-while-idle root cause, so this
   recovery dance should become rare. If you still hit it often, the
   idle probe or the `LOCAL_MAC_RUNNER_LABEL` is likely misconfigured.

## Host-quirks staleness check (host-quirks P4)

`.github/workflows/host-quirks-staleness.yml` — scheduled (monthly) +
`workflow_dispatch`, **preview-only**. Runs `tools/scripts/host_quirks_staleness.py`
(+ the staleness unit test + the catalog parity test) to surface host-quirk
catalog entries due for re-review: Speculative/LessonOnly rows not
re-verified in N months (default 6), and Validated rows with
`affected_versions` (re-check vs the host's current major). It prints a
report and exits 0 — it does **not** open issues (no false-positive spam).
Promoting it to auto-open tracking issues is a future opt-in. Detection
lives in the pure `stale_entries()` fn (unit-tested in
`tools/scripts/test_host_quirks_staleness.py`), so it needs no clock/network.

## Gotcha: sign-and-release fallback must be macOS 15

`sign-and-release.yml` once fell back to GitHub-hosted `macos-14`, whose default
Xcode 15.4 Apple clang lacked C++20 P0960 (parenthesized aggregate init). The
self-hosted PR `macos` lane used a newer clang, so CLI/import translation units
compiled on every PR but failed only in the tagged release path; tags kept
advancing while no Release/binaries published. Fix: route the GitHub-hosted
fallback to `macos-15` and keep selecting the newest installed Xcode 16.x
(`release-cli.yml` and the Build/Test gate already use macOS 15). If the
GitHub-hosted macOS image changes again, verify the fallback runner still has
C++20 parity with the PR lane before changing release routing.

The fallback is last, not first. `sign-and-release.yml` must prefer the isolated
`PULP_RELEASE_MACOS_RUNS_ON_JSON`, then optional Namespace, and only then hosted
`macos-15`. It must not import the Developer ID private key on the shared local
PR pool. A split route can finish all CLI/SDK assets while the signing leg
remains queued with no runner, leaving the release draft unpublished.

## A dispatch publishes, but it mislabels provenance — so it cannot be the fix

`workflow_dispatch` of `release-cli.yml` from `main` builds an older tag's
sources using **main's** workflow file. That is genuinely useful — it is how a
workflow-level fix reaches a tag cut before the fix landed — and it is why a
release-lane fix should be titled `build(release):`/`fix(release):` on `main`
rather than needing a new tag.

**But the resulting release is unverifiable downstream.** GitHub derives build
provenance from the OIDC run context — the ref the workflow file was loaded
from — not from what `actions/checkout` fetches afterwards. So the attestation
records:

```
externalParameters.workflow.ref = refs/heads/main
resolvedDependencies[0]         = git+.../pulp@refs/heads/main
                                  gitCommit = <main's HEAD>
```

and the tag's own commit appears in **no** attestation. Any consumer pinning the
tag then fails, correctly:

```
gh attestation verify <sdk.tar.gz> --source-digest <tag commit>
Error: expected SourceRepositoryDigest to be <tag commit>, got <main HEAD>
```

Do **not** read that as a broken consumer and do not drop `--source-digest` to
clear it. A trusted workflow ref vouching for an arbitrary checkout is the exact
laundering shape that flag exists to reject.

The rule: **a tag is immutable including the workflow file it carries.** When a
tag's workflow is broken, supersede it with a new tag cut from the fixed default
branch; do not repair it by dispatch. `release-cli.yml` now enforces this — a
dispatch whose own ref is not the tag it publishes fails before anything builds,
so dispatch stays available for retrying a flaky tag-push run and nothing else.

If you are diagnosing a release that published but a downstream pin refuses,
check provenance before the bytes:

```bash
ghapp api "repos/OWNER/REPO/attestations/sha256:<asset digest>" \
  --jq '.attestations[].bundle.dsseEnvelope.payload' | base64 -d | grep -o 'refs/[^"]*'
```

## A Windows-only digest failure is CRLF, not corruption

When a release leg fails a **content digest** on Windows while **Linux passes on
the same commit**, stop looking at the file. Git for Windows ships
`core.autocrlf=true`, so the checkout rewrites every LF to CRLF and any pinned
text file hashes to bytes no pin can describe.

This blocked v0.832.0 (and with it five stacked tags), failing both Windows legs
with `pulp-sdk/share/pulp/gpu-recipes.yaml differs from the selected release
catalog digest`. It matters because `release-cli.yml`'s publish job gates on the
**all-platform** `build-cli` matrix — a failed Windows leg blocks publishing even
when darwin is green, so "we only care about macOS" is true for the PR gate and
false for the release.

Confirm it in one step — compare byte counts, not content:

```bash
# a text member of a Windows archive vs its LF blob: size delta == newline count
git cat-file -s "$TAG:docs/status/gpu-recipes.yaml"     # e.g. 5716, 212 LF, 0 CRLF
# the archive's copy will be 5716 + 212 = 5928, 100% CRLF, 0 bare LF
```

The fix is to force upstream LF **before** the checkout — never to relax the
digest (that knowingly ships a Windows SDK whose bytes differ from every other
platform's, against the "embeds these exact catalog bytes" contract):

```yaml
- name: Check out release sources with upstream LF bytes
  shell: bash
  run: |
    git config --global core.autocrlf false
    git config --global core.eol lf
- uses: actions/checkout@v5
```

Ordering is load-bearing: `git config` **after** a checkout cannot undo line
endings already written to the working tree. `ReleaseCliChecksOutLfBytes` in
`tools/scripts/test_release_workflow_test_step.py` asserts both the step's
existence and its position.

`vellum-platform-closure.yml` needs the same step for a second reason. A
windows-x64 export checked out under `autocrlf=true` records a `patch_set`
`pulp_blob` that is the hash of the CRLF working-tree bytes, a blob Pulp never
committed, so Vellum's mirror cannot match it to any Pulp commit. Setting
`autocrlf=false` later, in the `toolchain_command`, only fixes the dependency
fetches, not Pulp's own checkout. `test_closure_checkout_keeps_committed_line_endings`
in `tools/scripts/test_workflow_lint.py` holds the order.

The Darwin arm64 path in `vellum-platform-closure.yml` keeps the gpu-runtime
device layer enabled. An optional `gpu_runtime_commit` must be a full Vellum
commit, and the workflow validates its renderer-lock digest before configure.
The helper rewrites the runner-local CMake and exporter pins only, so checked-in
Pulp pins remain unchanged.
Because skill-sync evaluates the tip commit during a push, keep this CI skill note
in the same final fix commit as any workflow change when earlier commits are not
visible to that check.

Same failure class, already fixed once elsewhere: the Three.js runtime pin in
`tools/cmake/PulpDependencies.cmake` (its comment states the diagnosis). If you
hit a third instance, prefer `* text=auto eol=lf` in `.gitattributes` as the
durable repo-wide guard — but note that only helps **future** tags, since a
checkout reads the tag's own tree.

## "Tag exists but no published release" → the reconciler owns this

`release-reconcile.yml` (every 30 min) is the single owner of "did every recent
tag actually ship?", and the only workflow allowed to act on the answer. It
replaced four report-only watchdogs (`release-guard`, `release-health`,
`release-cli-watchdog`, `release-draft-stuck-check`) that between them filed 413
issues in two weeks without fixing anything, while the real recovery was a human
running `gh workflow run` by hand. Their grace windows (15-60 min) were also
shorter than the real pipeline (70-165+ min), so they alarmed on healthy
releases that were still building.

It reconciles rather than reports: for each recent SDK tag it compares desired
state (a published release) against actual state and drives the difference to
zero by **re-dispatching** the release. It never cancels or deletes anything.

Convergence rules worth knowing before you intervene by hand:

- A published release is done. `release-cli` publishes only after an
  `--exact-required` asset check, so "published" already means complete.
- A tag whose release run is queued or in progress is **left alone, however
  long it has been running**. Slow is not broken.
- A tag younger than `GRACE_MINUTES` is left alone even with no run visible yet.
- A completed terminal failure opens the circuit and is reported rather than
  retried: SDK tags are immutable, so retrying a real validation failure only
  repeats runner load.
- No run, or a run interrupted by cancellation/staleness, is re-dispatched up to
  `MAX_ATTEMPTS`.
- A tag that exhausts `MAX_ATTEMPTS` gets ONE issue, updated in place, labelled
  **`release-guard`** (`tools/scripts/release_reconcile.py`).

So to debug a "release stuck" report: read the newest `release-reconcile.yml`
run and the open `release-guard` issue, not the individual legs. Most of the
time the answer is that it is still building and the reconciler is correctly
doing nothing.

## Build and test strings must take a share, not the machine

A `.shipyard/config.toml` POSIX `build` string runs on the shared self-hosted
Mac, so it must take a *share* of the host — route it through
`tools/ci/governed-build.sh` and carry NO `--parallel`/`-j` (the wrapper injects
a leased/bounded `-j`). "Bounded" is not enough: `--parallel $(getconf
_NPROCESSORS_ONLN)` has a count yet claims every core, so it starves concurrent
builds and the required `macos` gate — the guard rejects that whole-machine shape
on shared-host surfaces (see below). A bare `--parallel` is worse (unbounded
`make -j`) and is rejected everywhere. The CI *workflows* (`.github/workflows/**`)
run on ephemeral GitHub-hosted runners where `-j$(nproc)` is correct and allowed.
The Windows (ssh-windows / PowerShell) overrides use a fixed literal `--parallel 4`
— `$(…)` doesn't parse there, and unbounded MSBuild link parallelism trips
LNK1104 on ARM64.
`tools/scripts/build_parallelism_guard.py` enforces this in the `validation.gates`
setup chain and as a ctest. It rejects two shapes: a **bare** `--parallel`/`-j`
(unbounded) anywhere, and — on the shared-host surfaces agents copy from
(`CLAUDE.md`, `.shipyard/config.toml`, `.agents/skills/**`) — an explicit but
**whole-machine** core-count expansion (`-j$(nproc)` / `-j$(sysctl -n hw.ncpu)` /
`--parallel $(getconf _NPROCESSORS_ONLN)`): it has a count, so it is not
unbounded, but on a shared Mac it claims every core, so concurrent builds starve
each other and the required `macos` gate validating alongside them. The same
expansion stays allowed on `.github/workflows/**` (ephemeral runners, nothing
else on the box) — the rule is a property of the host, not the command.

Every POSIX `build` stage in `.shipyard/config.toml` — `default`, `parser`, AND
`smoke` — runs through `tools/ci/governed-build.sh`, NOT a bare/whole-machine
`cmake --build`. (The `smoke` lane used to run `--parallel $(getconf
_NPROCESSORS_ONLN)` whole-machine on the shared Mac; it is now governed like the
others.) Shipyard's `local` backend executes the config string directly on the
host (bypassing the pulp CLI's lease integration), so the wrapper is what puts a
host-native validation build under a tartci host lease: it sizes `-j` from
`tartci host-profile`, holds a `build`-priority lease for the build's duration
(released via an EXIT trap — it runs the build as a child, never `exec`, so the
trap fires), and falls back to a bounded local `-j` when tartci is absent (build
VM / plain checkout) or the lease is denied (it never fails the build and never
piles onto a saturated host). Keep new POSIX build strings routed through it;
don't add a bare or `$(nproc)`-style `cmake --build … --parallel` back to the
`local`/ssh-linux lanes.

Every POSIX `test` stage uses that wrapper too. The wrapper exports
`CTEST_PARALLEL_LEVEL` from the leased share, so a bare `ctest` command does not
silently serialize the full suite and an explicit `-j$(nproc)` cannot consume
the shared host. Do not add a `-j` or `--parallel` to the Shipyard test string:
the leased environment value is authoritative, while CTest continues to honor
`RUN_SERIAL` and `RESOURCE_LOCK` test properties. Real-CoreAudio suites use
`RUN_SERIAL` for capacity-independent isolation; `PROCESSORS 8` alone is not
isolation once a dedicated builder grants more than eight slots.

`SIGKILL` cannot run the wrapper's release trap. That does not leave capacity
poisoned until a timer or operator acts: tartci's next `leases acquire`
revalidates PID, process-start, and boot identity under the store lock, reaps a
dead/reused owner, and calculates capacity only from the survivors. It does NOT
reap a stale heartbeat whose owner identity still matches — elapsed time is not
authority to steal cores from live work. `tools/ci/test_governed_build.py`
proves both halves against a private out-of-process store when tartci is
installed; its hermetic governor cases remain unconditional.

## macOS Intel (x86_64) CI tiering

Intel portability is verified in four tiers (owned by the `intel-canary` skill;
full design in `docs/guides/intel-support.md`). CI-relevant facts:

- **Tier 0** is a step in `build.yml`'s ARM macOS job, gated on the
  `PULP_INTEL_CANARY` repo variable (set `1` on `Generous-Corp/pulp`; forks
  default off and skip it). It runs the lint + a GPU-off x86_64 compile.
- **Tier 1** is `intel-portability.yml` — a path-triggered **advisory** x86_64
  lane on the STABLE `macos-15` (arm+Rosetta). Do NOT add it to required checks.
- **Tier 2** is `nightly-intel.yml` — job A on the flaky native `macos-15-intel`
  (quarantined here, `timeout-minutes: 120`, infra-vs-product watchdog), job B a
  universal cross-check on `macos-15`. Opens/auto-closes one dedup watchdog
  issue. The run is red whenever job A built nothing, a build time limit
  included; that alone files no tracker and closes none.
- **Tier 3** is the `universal-crosscheck` job in `nightly-intel.yml` (nightly, advisory). It is deliberately NOT on the release path: an advisory gate must never compete with the release for the hosted macOS pool.

Hard rule: **no Intel work ever routes to the self-hosted Studios** (they host
the required `macos` gate) and **Namespace is never used**. All Intel lanes run
on free-for-public-repo GitHub-hosted macOS runners.

## Release page: ONE workflow owns the GitHub Release

`release-cli.yml` is the **sole creator** of the GitHub Release for a `v*` tag:
it sets the title (the **bare tag**, e.g. `v0.645.0` — no "Pulp CLI" prefix),
the body (humanized highlights from `tools/scripts/compose_release_notes.py
--footer`, which appends the `**Full changelog:** CHANGELOG.md § X` +
`**Previous release:** vA.B.C` footer), and uploads the CLI/SDK binaries.
`sign-and-release.yml` must **only** `gh release upload` `appcast.xml` onto that
release — it must NOT create/name/draft it. Both fire on the same `v*` tag, so if
sign-and-release creates/renames/drafts a release it RACES release-cli and
last-writer-wins produces inconsistent titles (`Pulp CLI vX` vs `vX`),
draft/published flips, stray `release-untagged-*` entries, and GitHub's
`Full Changelog: A...B` compare footer instead of the CHANGELOG-§ one. Release
notes link a PR (`#N`) for every entry via `compose_release_notes.py`'s
`pr_for_commit` GitHub commit→PR lookup; only genuine direct-to-main commits show
a short SHA. See `planning/2026-07-10-release-page-hygiene.md`.

## The non-Skia build guard (why it exists)

`non-skia-build-guard.yml` compiles `core/view` with `PULP_ENABLE_GPU=OFF` (⇒ no Skia ⇒ the
Core Graphics path) on a **GitHub-hosted** macOS runner, compile-only.

It exists because **the build is not a required check**, so code that does not compile has
reached `main` twice — and each time it then blocked *every* PR, since Shipyard's pre-push
diff-cover gate runs a build (#6079, #5958). Both breaks **only reproduce without Skia**,
which nothing else in CI builds.

The deeper failure it addresses: when the only build signal is the flaky self-hosted macOS
lane, a *real* failure is indistinguishable from noise — #5958's genuine compile error was
waved through as flake for exactly that reason. This guard is fast (~7 min) and deterministic
so the signal is believable. **Make it a required check** (#6087); that is the actual fix.
## Gotcha: a second job that builds the same target needs the same SETUP

Web lanes build the Pulp UI wasm module in more than one job (`web-plugins.yml`
builds it for the browser fixture *and* for the GPU-audio proof;
`wclap-cloudflare.yml` builds it for the deploy). Each job is a fresh runner with
its own `$GITHUB_ENV` — nothing is inherited. The GPU-audio-proof job configured
`build-webui` **without** `-DPULP_WEBUI_CHOC_INCLUDE` and never ran a "vendor
choc" step, because choc is FetchContent'd and its Linux twin *did*. Result:
CMake hard-failed at configure, ~30 s in, so the job never reached the thing it
exists to prove — and the failure read as "GPU audio proof failed," which points
at the GPU and not at a missing header path.

When you add a job that builds an existing target, diff its steps against the job
that already builds it. If one vendors a dependency or exports an env var, yours
needs it too. Guard the clone (`[ -d "$HOME/x" ] ||`) — self-hosted runners keep
`$HOME` between jobs, so an unguarded `git clone` fails on the second run.

## Gotcha: never commit a symlink into a build directory

A convenience symlink (`examples/web-demos/wclap-build/build` → a local build dir)
got swept up by a broad `git add`. CI then ran `cmake -B` at that path, could not
create `CMakeFiles/pkgRedirects` through a link to a directory that does not exist
on the runner, and **two** lanes — WebCLAP and the Cloudflare deploy — died in
~30 s with a message about the *build directory* being unwritable, which sounds
like a runner-permissions problem and is not one. Check `git status` before an
`add -A` in a tree where you have made local build symlinks.

### Release legs are individually routable (local pool / one machine / GitHub)

`release-cli.yml` resolves each leg's runner from a `platform -> runs-on` map
(`tools/scripts/resolve_release_runners.py`), driven by per-leg repo variables.
Moving a release build is a variable, never a code change:

```bash
tools/scripts/release_routing.sh show
tools/scripts/release_routing.sh local  linux-arm64      # -> local VM pool
tools/scripts/release_routing.sh pin    linux-arm64 m5   # -> that ONE machine
tools/scripts/release_routing.sh github linux-arm64      # -> revert, next tag
```

**Fluidity invariant:** every variable unset == today's GitHub-hosted routing. If the
local pool is down, `github <leg>` is a full revert in one command.

The lightweight resolver jobs for `release-cli.yml` and
`sign-and-release.yml` may use the always-on trusted MacPro Linux/X64 pool
without moving artifact builds or publication there. Their selector priority is
`PULP_RELEASE_CONTROL_LINUX_RUNS_ON_JSON`, then the existing
`PULP_LOCAL_LINUX_RUNS_ON_JSON`, then `ubuntu-latest`. Keep this routing limited
to tag-push or maintainer-dispatch workflows, and keep resolver policy checkouts
pinned to the repository default branch; never expose the persistent pool to
`pull_request` or `merge_group` code through this fallback.

Facts worth keeping (measured):

- The local macOS VM built `darwin-arm64` in **6.4 min after a 0.8 min wait**.
  GitHub-hosted legs took **39-72 min to EXECUTE**, and `darwin-x64` sat **127 min**
  in the hosted queue. The queue, not the compile, was the release's long pole.
- `darwin-x64` needs **no Intel machine** — it is already a cross-compile
  (`-DCMAKE_OSX_ARCHITECTURES=x86_64`), and the release golden has Rosetta, so the
  smoke leg can RUN the x86_64 binary it just built. Verified by booting the golden.
- **The x64 Linux/Windows legs have no local preset.** Both VMs are ARM64 guests, so
  x86_64 there means emulation, and these are shipped artifacts. Their hosted queues
  are ~0 — the pain was never there.
- **Do NOT batch both arches into one job to "reuse the warm VM".** The host ccache is
  already mounted into every ephemeral VM (that is why the build was 6.4 min), so a
  warm cache needs no long-lived VM.
- **Parallelism is bounded by the tartci GOVERNOR, not Apple's limit.**
  `TARTCI_MACOS_HARD_MAX=2` is Apple's guest cap, but the governor reserves cores for
  the required `macos` PR gate (`total_cores 14`, `reserved_gate_cores 8`), leaving 6
  — exactly ONE release VM per host. The darwin legs SERIALIZE on a host, and local
  release builds compete with PR validations for those same non-gate cores.
- **GitHub Actions has NO runner priority.** A pool labelset does not give
  M3-then-M5-then-M1 ordering; the job goes to whichever matching runner registers
  first. Ordering belongs on the tartci supervisor side. `pin` is the deterministic
  lever today.
- **Host-label hygiene matters for pinning.** A supervisor advertising two host labels
  (e.g. both `pulp-host-m5` and `pulp-host-macstudio`) makes `pin` land somewhere you
  did not choose. Check the labels before trusting a pin.

## Git-safe push in the shared-worktree repo (2026-07-15)

This `.git` is shared across 100+ worktrees. In that topology `git push origin <branch>`
has silent failure modes — a *no-op push* (HEAD detached, branch ref lags, git reports
"Everything up-to-date" while pushing nothing) and stale behind/ahead reasoning. A pre-push
hook cannot catch the no-op push (a no-op push never fires it), so the real fix is a wrapper.

**Prefer `tools/scripts/git_safe_push.sh` over a bare `git push`** for PR branches:

```bash
tools/scripts/git_safe_push.sh [<branch>] [-- <extra git push args>]   # e.g. -- --force-with-lease
```

It refuses on detached HEAD, fetches the target first, always pushes `HEAD:<branch>` (what
you built, never a lagging bare ref), and verifies `remote == local HEAD` afterward — failing
loud on a no-op. The pre-push hook (`.githooks/pre-push`) adds two backstop guards for bare
pushes: it refuses a **detached-HEAD** push and an **empty-diff-vs-base** push (the latter
catches a rebase that flattened a branch to zero files). Root cause + the four-fix plan:
`planning/friction/2026-07-15-git-state-in-shared-worktree-hell.md`.

## Hosted macOS coverage dies of DISK, and the pre-flight check cannot see it

A hosted `macos-15` coverage job that fails with **zero failed steps** — `Run coverage suite`
reports success (it carries `continue-on-error`), then every later step is `null` — has **two
different causes, and the step shape cannot tell them apart.** Read the check-run annotation
(`ghapp api repos/<owner>/<repo>/check-runs/<job_id>/annotations`), never the step list, and
never a log grep — the logs truncate around 17.6k lines and return false zeros:

| annotation | cause | job duration |
|---|---|---|
| `Process completed with exit code 1` | **disk**: `No space left on device` mid-suite | 123-147 min |
| `The hosted runner lost communication with the server` | **time**: the 180-minute suite budget (`coverage.yml`), i.e. the suite is simply too slow | 150-182 min, clustered at ~181 |

The two duration ranges do not overlap, so elapsed time alone is a reliable second opinion.
Sampling 35 recent macOS coverage failures found 21 of the time kind against 7 of the disk kind,
so **do not assume disk** — over a longer 46-day window the disk kind dominated, and the mix
moves as the suite grows.

For the disk kind: the runner exhausts its filesystem mid-suite and dies before the lane's own
`Verify Cobertura XML exists` detector can fire, so nothing in the step list names the cause.

**Do not "fix" this by raising the 10 GiB threshold** in the "Reclaim hosted macOS coverage
disk" step. That check runs ONCE, before the Skia fetch and before the build, and it answers
only *did the Xcode cleanup free anything / did this runner arrive short?* Measured across ten
failing and ten succeeding jobs, free space at that checkpoint was **75-76 GiB in all twenty** —
failing and succeeding runners are indistinguishable there. No threshold between 10 and 76
changes an outcome, and anything above 76 refuses every run. The disk is consumed by the run
itself, a median ~109 minutes later.

Disk pressure is bounded in `scripts/run_coverage.sh` instead: `%p-%m` per-process profiles are
absorbed into a running profdata **while the suite runs** and deleted as absorbed. If you touch
that loop, the safety rule is that a shard may be reclaimed **iff `kill -0` on the PID in its
filename fails**. Never gate on mtime — a slow test's shard looks stale while its process is
still writing, and reclaiming it drops that test's coverage with no error, which is the same
silent under-reporting that moving off the shared `%Nm` pool already fixed once.

**Counting these failures: log grep UNDERCOUNTS.** Large job logs truncate (~17.6k lines), so a
confirmed ENOSPC job can return zero hits, and a further population fails with the annotation
"The hosted runner lost communication with the server" and no usable log. Count with check-run
annotations plus step shape (step 12 success, later steps `null`, zero failed steps), not `grep`.
Also note the guard's own message text appears in EVERY hosted coverage log, because the workflow
echoes the shell source — grepping the message string reports a guard firing on every run. Match
the emitted annotation at line start (`##[error]Hosted macOS coverage has less than 10 GiB`).

## Coverage-on-main can go red from a time-budget kill (not a code failure) (2026-07-15)

The `Coverage` workflow (`coverage.yml`) is **advisory** — never a merge gate (the
`Diff coverage advisory` job in it does not run at present). It runs the instrumented
build + full ctest suite under an internal watchdog that SIGTERMs the suite before the job cap
and **drops any partial Cobertura report**. Historically only the `os-windows` leg was
neutralized (job-level `continue-on-error: matrix.os=='windows'`), on the assumption that
macOS/linux always finish under budget. The suite grew (~13.5k ctest cases) and the macOS leg
started crossing the budget too — killed suite → dropped XML → the mandatory `Verify Cobertura
XML exists` step reddened `main`, repeatedly. **A red `Coverage` run on main whose macOS/linux
leg failed at "Verify Cobertura XML exists" / "Upload Cobertura XML" is almost always this
budget kill, not a real build break** — look for `Terminated: 15` / exit `143` in the "Run
coverage suite" step.

Now a budget hit remains advisory only on Windows. Linux and macOS are receipt-authoritative:
their Cobertura verifier runs and fails if the report is absent, so a green workflow can no
longer hide missing native uploads. A shared coverage CTest policy also skips the
slow/soak/configuration proofs already enforced by the primary build matrix; both the canonical
coverage script and local pre-push diff coverage consume it across GitHub-hosted and
SSH/self-hosted M1/M3 callers, and
`--include-slow-tests` opts into the full suite. The suite runs ctest in parallel (`-j`, capped
like `build.yml`) with a per-test `--timeout`. The receipt watchdog remains the cross-run alarm.
Editing
`coverage.yml` requires a `docs/guides/versioning.md` touch (config-doc map) and updating this
skill (skill-sync map).

## Coverage watchdogs require PROOF OF UPLOAD, not just a green run

Coverage watchdogs historically keyed off "a `conclusion==success` coverage.yml
run on main." That proxy is blinded once a budget/timeout hit is made non-fatal: the run
concludes `success` but its C++ Cobertura upload was skipped, so coverage silently stops
while CI stays green (the 2-week silent-degradation class these watchdogs exist to catch).
`coverage-upload-watchdog.yml` is the single authority. It requires exact, non-expired
`codecov-upload-{linux,macos,python-tools}-<sha>-attempt-<n>` artifacts, using each required
job's latest actual rerun attempt so a partial "rerun failed jobs" remains valid without
accepting an older receipt for a lane that was rerun. It scans completed runs regardless of
their overall conclusion because an advisory side job can fail after valid uploads, and it
bases freshness on the oldest required receipt's creation time rather than workflow
`updated_at`. Any Actions API pagination/read failure leaves issue state unchanged instead
of producing a false stale alarm. The shared upload action creates a receipt only after
semantic report verification and successful Codecov transport. Upload-axis flags
(`os-linux`, `os-macos`, `os-windows`, `python-tools`) must keep `carryforward: false` in
`codecov.yml`; otherwise an old OS report can masquerade as current coverage. A persistently
over-budget, build-broken, or transport-broken leg therefore raises the stalled-uploads
issue instead of hiding behind run conclusion.

## MSVC-only breaks pass every blocking gate

Pulp's required gate is `macos`, the pre-push hook is macOS, and most
contributors are on macOS. So a construct Clang accepts and MSVC rejects is
invisible at every point where someone would look, and surfaces later as an
unrelated-looking Windows library failure.

`main` shipped one: `core/host/src/signal_graph.cpp` named `.custom_latency_for`
twice in one designated initializer (a merge re-appended a byte-identical
block). C++20 forbids duplicate and out-of-order designators; Clang did not care,
MSVC failed with `C7560`, and that broke `pulp-host` → `pulp-view` → every
Windows plug-in.

`tools/scripts/designated_initializer_lint.py` now catches the duplicate case.
It runs diff-scoped in `gates.sh` and its self-tests run in
`version-skill-check.yml`. It checks duplicates only — declaration ORDER needs
the struct definition and would guess wrong through macros and templates.

**A second member of the same family: raw `<windows.h>` in a public header.**
It defines `min`/`max` as macros, so any later `std::max(...)` fails to parse
with MSVC `C2589`/`C2059` — reported at the *victim* header, not the culprit.
`widget_bridge.hpp` shipped a raw include and broke consumer plug-in builds
against the installed SDK.

What makes this class nastier than the designator one is that it is **latent**.
`<windows.h>` has an include guard, so whichever header reaches it FIRST decides
whether `NOMINMAX` was set for the whole translation unit. The same raw include
compiles fine for months and then breaks when include order shifts somewhere
else entirely. Two gates miss it for different reasons: `macos` never sees
`<windows.h>`, and Pulp's own Windows lane builds the LIBRARY rather than a
downstream consumer of the installed headers — so only someone building a
plug-in against a `cmake --install`ed SDK hits it.

`tools/scripts/win32_include_lint.py` guards `core/*/include` whole-tree in
`gates.sh`. Its sibling `tools/scripts/safe_path_guard_lint.py` (also in
`gates.sh` and `version-skill-check.yml`) fails any boolean `*safe*` path guard
in `core/` or `tools/cli/` that tests `is_absolute()`/`is_relative()` without
calling `pulp::runtime::is_safe_relative_path`: on Windows `/x`, `\x` and `C:x`
are not absolute, so a bare check lets an untrusted name replace the
destination's root. Always use `pulp/platform/win32_sane.hpp`, which pre-sets `NOMINMAX`
and `WIN32_LEAN_AND_MEAN`. Sources are deliberately out of scope: a `.cpp` that
leaks breaks only itself, immediately; a header exports the hazard.

**`gates.sh` diffs COMMITTED state.** Running it with the change still in the
working tree reports "no mapped paths touched" and passes, then `shipyard pr`
fails skill-sync on the same change seconds later. Commit first, then gate.

The general lesson for this skill: when a change is Windows-affecting, a green
`macos` gate is not evidence it builds. Compile it somewhere with MSVC. The
retained REAPER VM (see the `hosting` skill and the consumer repo's
`WINDOWS_REAPER_QEMU.md`) has Visual Studio Build Tools and answers over SSH,
which is enough for a target build without any GUI.

## A path-filtered check CANNOT be made required (it wedges every PR that misses the paths)

A workflow with `on.pull_request.paths` does not merely skip on an unrelated PR
— it never REPORTS its check at all. That is invisible while the check is
advisory, and it wedges the repo the moment the check is added to branch
protection: GitHub blocks the PR indefinitely waiting for a context that will
never arrive. There is no failure to click into, so it presents as queue lag
rather than as a misconfiguration, which is what makes it expensive to
diagnose.

`gcc-compile-gate.yml` was in exactly this shape while the decision to make the
Linux verdict binding was already taken. Adding the context as-is would have
permanently stalled every docs-only, test-only and tooling-only PR.

**Before adding ANY check to branch protection, confirm it reports on a PR that
touches none of its paths.** Observe it — the failure mode is silent, so
reasoning about it is not enough.

The fix is to move the filter inside the job: trigger on every PR, decide in a
first step whether the diff is relevant, and guard the expensive steps on that
output. Compare against the **merge base**, not the previous commit, or a PR
that edits the covered paths and then pushes an unrelated fixup will skip the
work it needs.

Measuring the cost is worth doing before assuming a required lane is expensive:
this gate's p90 (41 min) sits below the macOS lane's median (47 min), so it
usually finishes inside the required lane's shadow and adds nothing to
time-to-merge.

## `gates.sh` resolves paths from `$ROOT`, not `$REPO_ROOT`

Adding a check to `tools/scripts/gates.sh` and reaching for `$REPO_ROOT` fails
with `unbound variable` under `set -u`, and the failure looks like the new gate
itself is broken. The script sets `ROOT="$(git rev-parse --show-toplevel)"` near
the top and every existing check builds its paths from that (`DEPS_AUDIT="$ROOT/..."`).
Pass the same value through to a script that takes a root argument.

## `unbounded-wait lint` — a test wait must be able to time out

`gates.sh` runs `tools/scripts/unbounded_wait_lint.py` (also a ctest selftest,
`unbounded-wait-lint-selftest`). It fails a PR that introduces a wait a test
cannot escape:

```cpp
while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
started_future.wait();
cv.wait(lock, [&] { return ready; });
```

**Why it is a CI gate and not a style note.** These waits are usually added to
*fix* a flake — a worker that had not been scheduled before a fixed budget
elapsed. They do fix it, and they replace it with something worse: if a real
regression means the worker never reaches that state, none of them ever return.
The suite does not fail, it parks, and the run ends as a job timeout with no
output. A flake at least tells you which assertion failed.

Bound it so the outcome that never arrives becomes a named failed assertion —
helpers are in `test/support/thread_progress.hpp`:

```cpp
CHECK(pulp::test::wait_for_condition([&] { return started.load(); }));
CHECK(fut.wait_for(pulp::test::kProgressDeadline) == std::future_status::ready);
CHECK(cv.wait_for(lock, std::chrono::seconds(10), [&] { return ready; }));
```

Use `CHECK`, not `REQUIRE`: a Catch2 throw at a barrier unwinds past the
worker's `join()`, and destroying a joinable thread terminates the process
instead of reporting the failure.

**It is diff-scoped on purpose.** It flags added/changed lines only. The tree
still carries a large backlog of unbounded waits (`--all` reports them); each
needs its own reproduction before it is touched, so the gate stops the
population growing rather than forcing a blind mass edit. `--all` is a
reporting mode, not a gate, and it over-reports — a worker's own
`while (!stop)` exit loop and waits bounded elsewhere both show up.

Escape a genuinely-bounded wait with `// unbounded-wait: allow <reason>`. "The
OS eventually schedules a runnable thread" is not a reason — it does not cover
the code under test never publishing the value, which is the case that hangs.

## Apple's clang ships no libFuzzer runtime — fuzzing cannot live on the macOS lanes

`libclang_rt.fuzzer_osx.a` is **absent from the Xcode toolchain** (Homebrew LLVM has it). Pulp's
sanitizer lane runs on GitHub-hosted `macos-15` with Apple clang, so **a `-fsanitize=fuzzer`
target would not build there at all** — a libFuzzer-only fuzzing design runs nowhere in this
repo's CI.

The shape that works, and the one `timeline-fuzz.yml` uses:

- **Oracles live outside the fuzzer** and are toolchain-independent, so both lanes share them.
- A **deterministic seeded replay** is the always-on lane — plain Catch2, runs on every platform,
  and a failure is reproducible from a `(seed, index)` pair rather than a corpus artifact.
- The **libFuzzer target is opt-in** behind a CMake option and **Linux-only** in CI, with a
  configure-time probe that fails naming the missing runtime instead of dying at link with an
  unresolved-symbol error that reads like a code bug.

**A fuzz job's wall clock is usually its build, not its fuzzing** — measured here at ~37k
cases/sec, so the whole PR budget is well under a second and the nightly budget can be raised
almost for free. Budget the build, not the iterations, and keep `timeout-minutes` on both jobs
plus `-max_total_time` on libFuzzer.

### Adding a libFuzzer target

Register it under `if(PULP_ENABLE_FUZZING)` in the owning `test/cmake/*_tests.cmake` manifest
through `pulp_add_libfuzzer_target()` (`tools/cmake/PulpTestSuite.cmake`): it adds the
executable with the fuzzer+ASan flags and a `<name>-smoke` ctest (labels `fuzz;libfuzzer`) that
runs a fixed, seeded number of mutations over a seed corpus. The smoke gets a scratch directory
*first* and the seeds second — libFuzzer writes every new interesting input into the first
corpus directory it is given, so a checked-in corpus named first is grown by every test run.
Checked-in seeds live under `test/fixtures/fuzz/<target>/`; a seed that has to be produced by
the code under test (the plugin-state envelope) comes from a small generator executable that is
built unconditionally and run as a `FIXTURES_SETUP` ctest only in a fuzzing build. The only
toolchain probe is the one in `timeline_tests.cmake`; it fails the whole configure, so a target
registered in a manifest included earlier needs no probe of its own.

The audio container readers are one such target: `pulp-fuzz-audio-decoder`
(`test/fuzz/audio_decoder_fuzz_target.cpp`) routes each input to exactly one of the WAV, AIFF,
FLAC, MP3 and Ogg Vorbis readers (container magic first, else the first byte selects the
format) and checks `test/fuzz/audio_decoder_fuzz_oracle.hpp`; its seeds live in
`test/fixtures/fuzz/audio-decoder/` as plain container files named
`<format>-<description>.<ext>`. The same seeds and oracle run on every platform's required
gate as `pulp-test-audio-decoder-corpus` (labels `fuzz;audio`), which is also the only lane
that reaches the platform CoreAudio reader, since the fuzzer never writes a CoreAudio
extension.

The merge-queue docs skip runs a copy of `classify_changes.py` from a temp file,
two directory levels deep on Linux, so the script must not assume a repository
above it at import time.

Then add the target to **both** lists in `timeline-fuzz.yml`'s `libfuzzer` job — the
`--target` build list and the `Fuzz` step — and raise `timeout-minutes` if the summed
`-max_total_time` budget would otherwise exceed it. The `Smoke every libFuzzer target` step
(`ctest -L libfuzzer`) catches a target whose seeds no longer load before the long budget starts.
The smoke runs from `build-libfuzzer/test`, so the reproducer upload must cover that directory too.
Keep it off the per-PR path: the required gate never configures with `PULP_ENABLE_FUZZING`, and
the libfuzzer job skips `pull_request`.

**Prove the target before trusting it.** A fuzz target that compiles and runs green has proven
nothing about reaching the parser. Plant a crash — an `abort()` on a magic byte sequence in the
parser's entry, e.g. `if (size >= 4 && memcmp(data, "FUZZ", 4) == 0) abort();` — build, run the
target over its seeds with a short `-max_total_time`, and confirm libFuzzer reports
`deadly signal` with a `crash-*` reproducer that begins with the magic bytes. Then remove the
plant. Plant it in the parser's own entry, not in the fuzz target: a plant in
`LLVMFuzzerTestOneInput` proves only that libFuzzer runs.

On macOS the local recipe is a separate build directory. Two host facts shape
it. The sysroot must be passed explicitly: CMake leaves `CMAKE_OSX_SYSROOT`
empty for a non-Apple clang, and the Homebrew libc++ then fails on
`<pthread.h>` / `<sched.h>` in the very first dependency scan rather than
anywhere near the fuzz target. And `PULP_FUZZ_SANITIZERS=fuzzer` drops ASan:
Homebrew `llvm@21`'s ASan runtime deadlocks before `main` on macOS 26
(`AsanInitFromRtl` → `get_dyld_hdr` → `_Block_copy` → malloc re-enters
`AsanInitFromRtl` and spins on its init lock), so every ASan binary it
produces, a one-line `int main` included, sits at 70% CPU forever with a
2 MB RSS. Apple's clang has a working ASan but no libFuzzer. A target that
"hangs" at startup on this host is that deadlock, not a slow parser:
`sample <pid>` shows `StaticSpinMutex::LockSlow` under `__asan::AsanInitFromRtl`.
The Linux nightly keeps the default `fuzzer,address`.

```sh
LLVM_PREFIX="$(brew --prefix llvm@21)"
cmake -S . -B build-fuzz -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_COMPILER="$LLVM_PREFIX/bin/clang" \
  -DCMAKE_CXX_COMPILER="$LLVM_PREFIX/bin/clang++" \
  -DCMAKE_OSX_SYSROOT="$(xcrun --show-sdk-path)" \
  -DPULP_BUILD_TESTS=ON -DPULP_BUILD_EXAMPLES=OFF -DPULP_ENABLE_GPU=OFF \
  -DPULP_ENABLE_FUZZING=ON -DPULP_FUZZ_SANITIZERS=fuzzer
tools/ci/governed-build.sh cmake --build build-fuzz --target pulp-fuzz-svg
ctest --test-dir build-fuzz -L libfuzzer --output-on-failure
```

## A new `core/` module needs three separate registrations, revealed one at a time

Landing a new subsystem under `core/` is not one edit. Four places have to agree,
and `gates.sh` surfaces them **serially** — each run fails on the next one it
reaches, so a fix-and-rerun loop looks like whack-a-mole unless you do all four
up front:

1. `CMakeLists.txt` — the `option()` and the `add_subdirectory()`.
2. `tools/cmake/PulpInstallRules.cmake` — `PULP_SDK_TARGETS` and
   `_pulp_sdk_header_subsystems`, if the module ships in the SDK.
3. `codecov.yml` — an `individual_components` entry. Without one, every file in
   the module matches no component and is invisible to the slicing dashboard
   (`test_codecov_components.py`).
4. `ci/coverage-surfaces.yaml` — the component id in the `native-default`
   component set. A component that exists in `codecov.yml` but has no producer
   expectation and no N/A disposition fails
   `test_coverage_surface_contract.py` with "every configured component must
   have a producer expectation or an N/A disposition".

(3) and (4) are a pair and neither is inferable from the other: `codecov.yml`
says the component *exists*, `coverage-surfaces.yaml` says something is expected
to *measure* it. Fixing only the one the failure named leaves the other to fail
on the next run.

Editing either file trips a different skill-sync gate — `codecov.yml` and
`ci/coverage-surfaces.yaml` map to different skills — so expect the skill-sync
check to fire twice for what is conceptually one change.

## A job's green says nothing about a step that was skipped inside it

Reading a job's conclusion as evidence about a step inside it is wrong whenever
the step is `if:`-guarded, and it is the easiest mistake to make because the
green is real — it is just green about something else.

Concretely: `Release-path build (linux-x64)` passes while never fetching V8,
because the fetch is guarded `if: matrix.platform == 'darwin-arm64'`
(`.github/workflows/release-path-pr-gate.yml`). Reading that pass as "linux's V8
digest matches" produced a confident, wrong conclusion about a supply-chain
drift.

Ask the run about the STEP, not the job:

```sh
ghapp api "repos/Generous-Corp/pulp/actions/runs/$RUN/jobs" \
  --jq '.jobs[] | select(.name|test("<leg>")) | .steps[]
        | select(.name|test("<step>")) | "\(.conclusion)  \(.name)"'
```

It returns `skipped`, `success`, or `failure` per step. Pair it with a leg you
expect to have RUN the step: if the two legs return the same thing, the query is
wrong, not the world.

Related but not the same: `tools/scripts/required_gate_liveness.py` already
asserts every *required context* actually ran for a merged commit. That covers a
gate vanishing entirely; it does not cover a step being conditionally skipped
inside a gate that reports success.

## The fifth registration, and why `gates.sh` cannot warn you about it

The four registrations above are what a new `core/` module needs to *build and
be measured*. Shipping it needs a fifth, and this one is invisible locally:

5. `tools/scripts/release_product_matrix.json` — add the target to
   `pulp_library_stems`, alphabetically. STATIC libraries only; an INTERFACE
   library must NOT be listed.
6. `docs/status/consumption-profiles.json` — regenerate with
   `python3 tools/scripts/consumption_census.py --write`. Missing this fails the
   **required** `macos` gate on `consumption-census-drift` after a ~40-minute
   run, which is the most expensive way to discover any of these.

Six, not four, and they surface one at a time in roughly increasing cost:
`gates.sh` catches the first four in seconds, CI's workflow-lint catches the
fifth in two minutes, and the required macOS gate catches the sixth in forty.

`gates.sh` does not run `test_release_artifact_contents.py`, so a branch goes
green locally and then fails in CI's workflow-lint job with `PULP_SDK_TARGETS
archives and release_product_matrix.json drifted`. Run it yourself:

```sh
python3 tools/scripts/test_release_artifact_contents.py
```

**And treat a second, different drift from that test with suspicion on a built
checkout.** Its interface-library scan used to walk build trees, where
`test/inspector-shipping-scanner` generates a fixture `CMakeLists.txt` declaring
`pulp-format` as an INTERFACE library — so a real STATIC library looked like an
interface one and vanished from the archive set. CI never saw it (clean
checkout); it appeared only on a machine that had built once, which is exactly
the machine verifying the fix. That is fixed now, but the shape is worth
remembering: when a local run disagrees with CI, suspect the local *tree* before
the local *change*.

## A routing variable used LITERALLY in `runs-on` has no fallback, and GitHub will not tell you

Most Pulp workflows pass a `PULP_*_RUNS_ON_JSON` variable into a resolver step
that can pick a different route when the configured one cannot be served. A few
use it directly:

```yaml
runs-on: ${{ fromJSON(vars.PULP_LOCAL_MACOS_RUNS_ON_JSON || '"macos-15"') }}
```

The `||` looks like a safety net. It is not: it fires only when the variable is
**unset**. If the variable is set to a label set nothing can serve, the fallback
never runs and the job is unschedulable — and since an array `runs-on` requires
runners to carry **every** label, adding one dead label to a shared variable
kills every literal consumer of it.

GitHub does not error on an unservable label. It queues. So the lane reads as
slow, and a lane nobody watches can stay dark for weeks: the Visual Harness
macOS jobs lost 48 jobs this way (empty `runner_name`, auto-cancelled) after
`pulp-gate-fast` stopped being minted, while the ubuntu jobs in the same runs
succeeded — a control on the same instrument, which is what proved it was
routing rather than an idle pool.

Two rules:

- A lane routing literally must own its **own** variable. Never borrow another
  lane's, least of all the required gate's: an edit made for the gate then
  silently redirects lanes nobody was thinking about.
- Before adding a label to a shared routing variable, check who consumes it
  literally: `git grep -n "runs-on:.*<VAR>" .github/workflows/`. A resolver
  consumer tolerates a dead label; a literal one does not.

Prefer an unset variable with a GitHub-hosted default for advisory,
low-frequency lanes. Staying off the self-hosted fleet is a stronger guarantee
than a low fleet priority, because the lane cannot contend with the required
gate at all.

## `shipyard pr` can push your branch and then refuse the handoff

Since 2026-08-31 the steward handoff validates `--workstream-id` against a
`^GEN-[1-9][0-9]*$` shape, and its legacy escape hatch cannot fire in this repo.
Two guards combine:

- `shipyard pr` synthesizes the fallback id as `{repo}#{pr}` **preserving case**,
  while the hatch requires an **already-lowercase** slug. This repo is
  `Generous-Corp/pulp`, so the hatch is false by construction.
- Even lowercased, the hatch is refused once an agent route is detected, and
  `CLAUDE_CODE_SESSION_ID` / `CODEX_THREAD_ID` are set in every agent shell.

The failure is deterministic, not flaky, and it happens **after the branch is
pushed** — leaving a real PR with no `shipyard:managed` label and no local
ship-state, which makes it invisible to `shipyard status` and to the queue tick.

**Do not re-run `shipyard pr`** when you hit it; that risks a duplicate PR.
Find the PR that was created and adopt it:

```sh
ghapp pr list --repo Generous-Corp/pulp --head <your-branch> --state all
shipyard ship --pr <n>
```

`[merge_steward] auto_handoff` in `.shipyard/config.toml` is currently **paused**
for this reason, so the auto path no longer runs at all. While it is paused, do
**not** pass `--workstream-id` — an explicit id still opts in, and a fleet where
some PRs are managed and most are not is worse than either state alone.

## A perf job's env budgets are assertions, and a tight one makes the job a runner report

`.github/workflows/timeline-hardening.yml` exports its millisecond ceilings as
env vars for the test step. That makes them look like tuning knobs; they are
assertions, and each needs the same justification any assertion needs.

An absolute wall-clock ceiling measures `work / host_throughput`. It says
something about the code only when it sits far enough above the observed time
that no plausible runner speed can reach it. Measure the headroom before
adding or keeping one: run the step against a deliberately loaded host (enough
busy processes to oversubscribe every core) and compare. A ceiling with a
small multiple of headroom will flip roughly with runner load, and the flake
looks exactly like a real regression.

When headroom is thin, the fix is not a bigger number and not a deleted
assertion. Move the claim into the test as something invariant to host speed —
a ratio between two same-run measurements at different input sizes, or a count
of the work actually done — and drop the env var. Prove it by repeating the
job's own step under load and reporting the pass count, not by one green run.

## A contract test that is not a ctest has exactly one lane, and that lane is a `paths:` filter

`tools/scripts/test_ci_throughput_workflows.py` polices `test/cmake/*.cmake`: it
asserts every `PROCESSORS 8` registration is classified into one of the known
weighted-suite sets. It is **not** registered as a ctest, so the required `macos`
gate never runs it. Its only lane is `.github/workflows/workflow-lint.yml`, which
is `paths:`-filtered — and that filter listed 188 `tools/scripts` entries and zero
`test/cmake` ones. So the one contract policing `test/cmake` could not run when
`test/cmake` changed, and stayed red on `main` through every PR that added a
suite. `test/cmake/**` is now in both the `pull_request:` and `push:` blocks.

The general shape: when a check lives only in a path-filtered workflow, its
filter must cover **what it reads**, not only where it lives. Grep the filter for
the directory the test asserts over before assuming it is enforced. A check whose
inputs are outside its own trigger is indistinguishable from a check that passes.

Two invocation traps when reproducing one of these locally:

- **Run a `tools/scripts` unittest module from inside `tools/scripts`.** Those
  modules import their siblings bare (`import verify_example_validation_inventory`),
  so from the repo root you get `ModuleNotFoundError` naming a module that plainly
  exists — which reads as a broken checkout rather than a wrong cwd.
- **The class name is not the file name.** `test_ci_throughput_workflows.py` holds
  `CTestIsolationContractTests`; guessing `TestCiThroughputWorkflows` fails with
  `AttributeError: module ... has no attribute`. Select by test name instead:
  `python3 -B -m unittest test_ci_throughput_workflows -k <test_name>`. Use `-B`
  so a stale `.pyc` cannot survive a break-confirm.

---

## "Green validation" and "can merge" are different questions

`shipyard status` reporting `running: 0 / pending: 0` and `mac: local
reachable=true`, with `ship-state list` showing the right SHA and one attempt,
is fully compatible with **every pull request in the repository being
unmergeable**. On 2026-09-13 that state held for about six hours. The required
`macos` context was not red and not pending — it was *absent from
`statusCheckRollup` entirely*, because the runner label its lane asked for
matched zero runners in either registration scope, so every `build.yml` run
(`pull_request`, `workflow_dispatch` **and** `merge_group`) queued forever at
its first job.

**Absence is the failure mode, and absence reads as a clean finding.**
`mergeStateStatus: BLOCKED` with `reviewDecision: ""` and
`required_approving_review_count: 0` means there is nothing to approve, nothing
failing, and no explanation anywhere in the API or the UI for what is missing.

Two detectors now answer the second question. Full operator detail:
[docs/guides/local-ci.md](../../../docs/guides/local-ci.md).

### First move when a PR sits BLOCKED with nothing red

```sh
shipyard landability --repo Generous-Corp/pulp
```

Exit 0 clean, **7** when a required context cannot be scheduled, **1** when the
command's own control lanes fail to discriminate — in which case every verdict
it printed is suspect and you must fix the instrument before reading its output.

It resolves each required context to the jobs that render to it **and their
transitive `needs` closure**. That closure is the check: `macos` is produced by
an alias job and by a matrix leg, and every path to it passes through
`resolve-provider` and `classify`. Looking only at the job named `macos` returns
a clean answer mid-outage. Six lanes gate that one context today.

`shipyard ship` / `shipyard pr` run the same check as a preflight and refuse
with exit 7 before queueing. Four API calls cold, zero warm.

### Do not re-dispatch. Read the verdict instead.

Decisions contract `[default] #4`: a runnerless required lane is HELD, never a
retry storm. On 2026-09-13 four blind `workflow run build.yml` re-dispatches
helped nothing **and created a second wedge** — the extra runs sat `queued`
holding the concurrency group (`build.yml` declares one with no
`cancel-in-progress` for that path), so the newest run showed `pending` with
zero jobs, which reads exactly like runner saturation and is not.

A plain cancel will not move a run whose jobs were never assigned to a runner.
`POST /actions/runs/{id}/force-cancel` will, and the held run materialises its
jobs within seconds.

Two verdicts look identical and have opposite fixes:

| verdict | evidence | fix |
|---|---|---|
| `Unserved` | no runner in either scope carries the labels, and no host attests the lane | restore the runner, **or** unset the routing variable so the job falls back to the workflow's own literal |
| `Starved` | an online, not-busy runner **does** carry the labels, and work is queued anyway | runner-group access, ephemeral consumption, or a `workflows` permission — not a runner restore |

### Census both scopes, or do not census

`repos/{owner}/{repo}/actions/runners` omits org-registered runners **entirely**
and returns the same empty list whether a lane is org-served or dead. A
repo-scope-only census is why `fleet-status` reported `runners.total=0` while the
org held two online. `shipyard landability` reads both and says which scope
satisfied a lane.

Also: a JIT census proves neither idle capacity nor outage. The event-class
pool registers only while a job is in flight, so an empty census at rest is
normal — which is why the verdict needs a host attestation, not just a census.

### `launchctl list` cannot see a crash loop

For a `KeepAlive` job, `launchctl list` renders `spawn scheduled` as `- 0` —
byte-identical to a healthy loaded-but-idle service. M5's preamble runner read
as healthy through **3,684 respawns** with no `.runner` registration file at
all. Use `launchctl print gui/$UID/<label>`, which exposes `state` and the
`runs` counter, and run it first against a job you know is loaded: over SSH the
GUI domain can be invisible, and an empty answer is then a scope error rather
than a dead service.

### Trust a sensor only when it can report its own death

Five sensors on this fleet were found dead — one crashing every tick for roughly
three months, another unloaded for seven weeks — and **none reported itself**.
So every detector here carries a control that must fail:

- `shipyard landability` assesses two synthetic lanes each run (one nothing can
  serve, one GitHub always serves) and exits non-zero if they stop
  discriminating.
- `landing-watchdog.yml` replays a captured fixture of the 2026-09-13 wedge
  before every live scan, and fails if the classifier does not fire on it — or
  if it flags the fixture's healthy control PR.
- The host attestation writer probes a launchd label that exists and one that
  cannot, and records `launchd_readable: false` rather than a census of zero.

Verify the attestation is actually running on a host rather than assuming it:

```sh
~/.local/share/pulp-landing/staging/install_host_attestation.sh --verify
```

`SKEW` in that receipt means the file was written by a different writer than the
one installed — a distinct condition from stale and from dead, and the one a
prior incident collapsed when a behind-the-times checker reported every lane on a
healthy host as missing its heartbeat.

## A CI log and a local worktree each date from somewhere, and neither says so

Two readings that look like live findings are routinely measurements of the
past. Both produced a confident, wrong "this is broken on main" during the same
afternoon of GPU-lane triage, and both are cheap to date before believing.

**A downloaded job log is a snapshot of the tree at that run's head SHA.** It
keeps reading as current long after the defect it shows has landed a fix. Before
attributing any failure in a log to live code, resolve the run's head and test
whether the candidate fix is already in it:

```sh
run_sha=$(ghapp api "repos/Generous-Corp/pulp/actions/runs/<id>" --jq .head_sha)
git merge-base --is-ancestor <fix-commit> "$run_sha" \
  && echo "log postdates the fix — the failure is live" \
  || echo "log predates the fix — re-run before triaging"
git log --oneline "$run_sha"..origin/main   # everything the log cannot know about
```

**A repo verifier run from a worktree behind main measures the OLD verifier.**
This is the sharper trap, because the script and the files it reads come from
different times: the worktree's copy of the script judges files whose current
state main's copy judges differently, and the mismatch reads as a real failure in
the files. `verify_sampler_interpolation_benchmark.py` hashes a declared list of
source paths; a worktree missing the commit that added an eighth path computed a
digest that could not match the recorded evidence, on a tree where every declared
file was byte-identical to main.

The tell is an impossible result: the digest still mismatched at the very commit
that recorded it. When a verifier disagrees with its own committed evidence at
the evidence commit, suspect the verifier's *version*, not the data. Confirm by
checking the script's own history for a commit you do not have:

```sh
git log --oneline origin/main -- tools/scripts/<verifier>.py
git merge-base --is-ancestor <that-commit> HEAD || echo "your copy is older than main's"
```

Re-measure against `origin/main`'s own copy rather than the worktree's — extract
the constant from `git show origin/main:<script>` and hash `git show
origin/main:<path>` blobs — before filing anything. Four separate carried-forward
"open defects" were already fixed on main by the time they were re-examined; each
would have cost a PR.

## The RTSan lane fails on its runner, not on its tests

`sanitizers.yml`'s `rtsan` job is named `RealtimeSanitizer (Linux x86_64, Clang
18)` and installs its toolchain with `apt.llvm.org`'s `llvm.sh`. It is also the
one sanitizer whose selector is resolved *only* on `workflow_dispatch` — on every
other event the job's `if:` skips it, so the repo variable
`PULP_SANITIZER_RTSAN_RUNS_ON_JSON` takes effect exactly when the job runs and
never when anything would notice it being wrong. That variable has held
`"macos-15"` since May 2026, so every dispatch has routed a Linux-only job onto a
macOS image and died three retries deep in `Install Clang 18`:

```
./llvm.sh: line 44: lsb_release: command not found
##[error]Install Clang 18 failed after 3 attempts (exit 127)
```

Read that as an infrastructure fault, never as a test result — it fails before
CMake configures, so the job carries zero information about the suite, including
the GPU provenance selftests it would otherwise run. The three macOS sanitizers
are unaffected: their selectors resolve independently, which is why the resolver
deliberately skips RTSan's resolution on non-dispatch events rather than letting
a bad RTSan variable fail `resolve-runners` and take ASan/TSan/UBSan down with
it.

Restoring the documented `ubuntu-24.04` default does not make the lane green. The
job's own comment records that the `apt.llvm.org` Clang 18 package for
ubuntu-24.04 ships without the compiler-rt realtime runtime, so
`-fsanitize=realtime` is rejected at configure time. The lane is advisory and
dispatch-only for that reason; fixing the variable moves the failure from the
install step to the configure step and nothing else.

## Diff-scoped clang-format gate — touched lines only (blocking before push)

`tools/scripts/format_changed.sh --check --base <ref>` judges only the hunks a
branch changes; the tree itself does not round-trip under `.clang-format`
(measured 2026-09-14: clang-format 21 reflows 3,743 of 4,415 committed C++
files, byte-identical across Xcode / CommandLineTools / Homebrew `llvm@21`;
v19 differs on two), so a whole-file check would fail every PR and a
whole-tree reformat is a separate decision. Existing debt is grandfathered.

Three surfaces run the same script. The two that run before a push **block**
by default; the CI check reports:

| Surface | Invocation | Exit 1 (verdict) | Exit 3 (no clang-format) |
|---|---|---|---|
| `.githooks/pre-push` | `run_gate_captured bash "$FMT" --check --base "$BASE"` | `fail=1`, naming the fix (`tools/scripts/format_changed.sh`); `PULP_ENFORCE_PREPUSH_FORMAT=0` demotes one push to an `ADVISORY` line | `SKIPPED … INFRASTRUCTURE`, push allowed |
| `tools/scripts/gates.sh` | same, unsupervised | same, same knob | same skip |
| `.github/workflows/format-changed-check.yml` (`Format (changed lines)`, hosted `ubuntu-latest`, path-filtered to C++ sources) | pip `clang-format==21.1.8`, `--base origin/<base_ref>` | job fails with `::error title=Formatting` | job fails with `::error title=INFRASTRUCTURE` — never worded as a formatting verdict |

The workflow is **not** in `required_status_checks`; it reports. The hook and
gates.sh started advisory (at wiring time 4 of 6 sampled in-flight PRs would
have failed, 26–355 diff lines each) and were flipped to blocking on
2026-10-05: while advisory, the CI check still went red on 4 of the 14 open PRs
that ran it, and four PRs that day each spent a
push and a re-review round on a one-command fix that `shipyard pr` had printed
as `ADVISORY … Push allowed`. A branch with debt on its touched lines now runs
`tools/scripts/format_changed.sh` once before its next push. Measured cost: 1.8–3.9 s per branch in
the hook (the diff-cover build is the slow gate, not this).

Exit 3 is deliberately an *infrastructure* failure with its own wording on
every surface: a gate that reports "no binary" as "misformatted" is the
false-verdict class this repo keeps paying for. The wiring — exit codes kept
apart, the PyPI pin, hosted runner — is asserted by
`tools/scripts/test_prepush_format_gate.py` (ctest `prepush-format-gate-wiring`),
which also RUNS each shell caller's block against a stub `format_changed.sh`
(exit 0/1/3, knob unset/0/1) so the blocking default is behaviour, not text.

`--check` must agree with the rewrite mode, or a blocking gate becomes one the
fix cannot clear. It once read the formatter's output through `$(...)`, which
strips trailing newlines, so every touched file ending in a blank line read
dirty while `format_changed.sh` left it alone; it now keeps the output
byte-for-byte (`tools/scripts/test_format_changed.sh` pins that case). Include sorting ignores `--lines`: one new `#include` re-sorts its whole
block, rewriting and blaming lines nobody touched, so an edited file is
formatted with `--sort-includes=false`; a new file is still sorted whole.

### Its `--lines` output is not always what clang-format would produce

Running the fixer the failure message tells you to run can make a file **less**
conformant. Passing the full set of changed-line ranges at once can de-indent a
class body that neither a whole-file run nor a single-range run touches.
Measured on `core/canvas/include/pulp/canvas/canvas.hpp`:

| | `public:` | members |
|---|---|---|
| committed | 0 | 4 |
| `clang-format --style=file` (whole file) | 2 | **4** |
| `--style=file --lines=239:246` (one range) | 2 | **4** |
| `format_changed.sh` (all ranges together) | 0 | **2** |

`.clang-format` is `IndentWidth: 4` with LLVM's `AccessModifierOffset: -2`, so
2/4 is canonical; the script's answer leaves a 2-space island inside a 4-space
class. On the branch where this surfaced it rewrote 1,034 lines across 18 files,
including blocks the branch never touched.

The cost is the opposite of a false failure: the gate is advisory and not a
required check, so nothing blocks — but an author who does the obvious thing
commits output the formatter would not reproduce. Tracked as issue #8753, which
carries the full reproduction.

The mechanism: clang-format indents the first declaration under an access
specifier relative to where the specifier actually sits. When a range starts
just below a column-0 `private:` that is outside `--lines`, that declaration and
every member after it in the block (out-of-range lines included) land at
0 + 2. `hunk_ranges` therefore walks up from each hunk over blank and comment
lines and, on reaching a `public:`/`protected:`/`private:`, starts the range at
the specifier, so the block comes out as the whole-file run leaves it. The cost
is that the specifier line is judged too: changing the first member under a
column-0 specifier also asks to move that specifier to 2 spaces, which is the
whole-file answer. Restoring its original indent was rejected: it needs
clang-format's replacement offsets, or a marker comment that perturbs
trailing-comment alignment. **Still diff a class body before committing the
fixer's result**; the specifier rule covers the known trigger, not every way a
partial range can disagree with a whole-file run.

## A workflow that matches a bypass trailer with its own grep will honour a quoted one

`auto-release.yml` decides post-merge whether a version bump becomes a release
tag, and two commit-message trailers call it off: `Release: skip` and a
top-level `Version-Bump: skip reason="..."`. Both have to be found in the WHOLE
body, because a merge-queue `COMMIT_MESSAGES` squash appends a separator and a
co-author footer after the source commits, so `git interpret-trailers --parse`
sees only the footer and a real declaration on the branch is invisible to it.

Scanning the whole body then puts a real declaration and a merely *quoted* one
in the same text — a friction report, a guide to this grammar, a PR body pasted
into a commit. Two things make that worse than it sounds:

* **A fence keeps the trailer at column zero.** Indentation and `>` move a
  quoted line off the line start, so an anchored pattern excludes them for
  free — which makes the anchor look sufficient. A fenced code block does not
  move it, so the one quoting form an agent is most likely to write is the one
  the anchor misses. `gate_common._fenced_line_indices` masks closed fences
  before the scan; an *unclosed* fence masks nothing, deliberately.
* **The failure is silent and inverted.** Every other bypass trailer fails
  toward "the gate ran and said no", which someone reads. A bypass read from a
  quoted example makes a release *not happen* — no run, no annotation, no
  issue. Nothing observes it.

So never match one of these trailers from a workflow step. Call
`tools/scripts/release_trailer_guard.py`, which is a shell-callable front door
onto the same parse every pre-merge gate uses:

```bash
# `skip` or `no-skip` on stdout; exit 2 when the commit cannot be classified
python3 tools/scripts/release_trailer_guard.py --query release-skip --ref HEAD
python3 tools/scripts/release_trailer_guard.py --query version-bump-skip --ref "$sha"
```

Case the exit-2 verdict explicitly and fail the step — guessing "no bypass"
publishes an unwanted tag, and guessing "bypass" withholds a wanted one, which
is the failure you are avoiding. Python3 is available at that point in
`auto-release.yml`: the step runs after `actions/checkout`, on `ubuntu-latest`,
and the next step already shells to `python3` without `setup-python`.

The same grammar backs the PR-time gate and the pre-merge tag prediction
(`gate_common.version_bump_skip_reason` / `release_skip_declared`), so a
`Version-Bump: skip` that passes at PR time cannot fail post-merge. Keep it one
implementation; three that agree today is what produced this.

When you change that guard step, `test_release_trailer_guard.py` runs it
**extracted from the YAML** against real commits. Do not "fix" that test by
pasting the step into it — a transcribed copy is exactly how the shell scan
stopped matching the parse it was supposed to mirror.

## A watchdog's "all clear" and its "I could not look" are the same zero

A monitoring sweep that fails to collect produces zero findings. So does a
sweep that collects everything and finds nothing wrong. Every consumer
downstream — the alarm count, the run conclusion, the summary prose — sees an
identical zero, and the one that means *blind* is the one that renders as calm.

`merge-stall-check.yml` demonstrated the full cost. It ran four hours into a
total merge stall, both of its GraphQL reads having failed, and printed:

```
note: 2 collection call(s) failed.
> **Degraded sweep** — 2 collection call(s) failed...
No PR is merge-ready-and-stuck. Merges are flowing (or nothing is ready).
alarm_count=0
```

The job concluded `success`. The degraded state was even detected — it just
only gated *closing an existing tracker*, so with no tracker open a fully blind
sweep was a silent no-op. Twenty consecutive sweeps were degraded, `merge_queue`
null in all twenty, which means that alarm had been structurally unable to fire
for days while reporting green every 30 minutes.

When auditing any watchdog here, ask three things in this order:

1. **Can it distinguish "read failed" from "found nothing"?** If a failed
   collector leaves the same empty value an empty result would, it cannot. Give
   the failure its own finding that names the verdicts it silenced, and count
   that finding in whatever the workflow uses to decide it should alarm.
2. **Does its quiet path assert it actually observed something?** Pair every
   "nothing is wrong" with a control drawn from the same sweep that must be
   non-zero (open PR count, queue depth). A sweep that saw zero of everything
   has no standing to report health.
3. **Does anything run its tests?** `test_merge_stall_watchdog.py` existed,
   asserted real behavior, and was registered in no workflow — so none of its
   assertions could fail a PR. Registration for these python contract suites is
   `workflow-lint.yml`: both `paths:` lists plus the runner line in the
   *Workflow lint regression contract* step. Three places; miss the runner line
   and the suite is decorative.

Related: a GraphQL page asking for 50 per-PR check rollups times out (HTTP 504)
under normal load on this repo. If a collector reads open PRs with their
rollups, keep the page small and give transient 5xx a bounded retry — a
terminal failure must still fail closed rather than retry.

## A test added to the tracing lane needs THREE edits, or it silently never runs

`.github/workflows/tracing-build.yml` is the only lane that configures
`-DPULP_TRACING=ON`. Everywhere else the macros expand to `((void)0)`, so a
test that asserts on span content does not fail there — it takes whatever
OFF-contract branch it has and passes.

That lane does **not** build the whole test tree. It names its targets:

```yaml
cmake --build build --target pulp-test-tracing pulp-test-tracing-session ...
```

and then names its binaries again in the run step. So adding a tracing
assertion means editing **three** places — the CMake registration, the
workflow's `--target` list, and the workflow's run step. Miss either workflow
edit and the test compiles nowhere that matters and executes nowhere at all.

It also configures `-DPULP_ENABLE_GPU=OFF`, so a tracing test that needs GPU
capture will `SKIP` there even when it is built. A tracing assertion that
depends on the GPU therefore has no lane at all: OFF everywhere else, skipped
here.

**The tell is the assertion count, not the exit code.** A suite reporting
`3 assertions in 1 test case` where you wrote ten `REQUIRE`s has taken the
compile-out path; it says "All tests passed" either way. Check the count
against what you wrote before believing a tracing test ran — and prefer
driving the path under test through a backend-agnostic seam (a
`RecordingCanvas` rather than a GPU surface) so the assertion can live in the
one lane that compiles tracing in.

## The macOS gate runs only the fast tier on a pull request; the full suite runs in the merge queue

`build.yml`'s `Test (non-Windows)` step is skipped when `github.event_name == 'pull_request'`.
The merge queue runs the same workflow on `merge_group` against the exact commit that will
land, so `main` keeps full build-and-test protection while a pull request only pays for the
build plus the `pr-fast` tier.

The `pr-fast` tier (`Test fast deterministic tier (pull request head)`, selected with
`ctest -L '^pr-fast$' --no-tests=error`) is the static-contract ctests listed in
`test/cmake/pr_fast_tests.cmake`: lint, drift, registry-completeness and generated-manifest
checks, about 15 s in total. Those checks were most of the merge-queue ejections once the full
suite left the pull request head, because a forgotten regeneration fails deterministically in
the batch it joins. Membership rules: deterministic, a few seconds on a loaded gate VM, no
wall-clock or load-dependent assertion, no device or network. A listed name that is not
registered is only reported at configure (some members are platform-conditional), so the
real guard is `pr-fast-tier-contract`, which fails if the label selects fewer than
50 tests or loses one of its pinned members. The tier writes `ctest-pr-fast.junit.xml`, never
`ctest.junit.xml`: it is not merge test evidence and must never satisfy a protected receipt.

The drift members that fail most heads (`script-test-inputs-drift`, the consumption-census
drift checks, `agent-capability-manifest-check`) also carry `pr-fast-configure` and run
between `Configure` and `Build`, so a stale manifest fails before the build; the post-build
tier excludes that label only when the pre-build step passed. Add a member there only if it
reads nothing a build produces (codemodel, `CTestTestfile.cmake` and configure-time facts
are fine; a built binary or a Catch2 discovery file's contents are not). A test that needs
the build belongs under `needs-build`, never under `pr-fast-configure`; the contract check
refuses both labels on one test.

Two consequences worth knowing:

- **A green `macos` check on a pull request does not mean the full suite passed.** It means
  the build and the `pr-fast` tier passed. The full suite runs when the pull request is
  validated in the queue.
- **A test failure blocks in the queue rather than on the pull request.** Under `ALLGREEN`
  grouping a red entry forces its neighbours in that batch to rebuild, so a genuinely broken
  test is more expensive there than it was on the head. Fix a known-bad test before enqueueing
  rather than letting the queue find it.

This mirrors Windows, which has been merge-queue gated rather than pull-request-head gated in
the same file for longer.

## A required gate step that fetches from the internet is a fleet-wide outage waiting to happen

`build.yml`'s `Install visual-analysis Python dependencies` step passed
`--upgrade`. pip then asks the index for a newer wheel **even when the
requirement is already satisfied**, so "pypi.org is reachable from this VM"
became a precondition of the **required** `macos` check — 21 steps before any
test runs.

On 2026-09-23 it failed exactly that way:

```
error: externally-managed-environment
Tunnel connection failed: 403 Forbidden   ->  /simple/numpy/   (x5 retries)
ERROR: No matching distribution found for numpy>=1.24
```

**The tell that it was infrastructure, not a PR:** the same step was `failure`
on two `m5-pulp-gate-*` runners and `success` on `studio-pulp-gate-*` for
comparable batches. Both *hosts* reach pypi.org fine (HTTP 200 from a login
shell) — the refusal is inside the ephemeral VM's egress, so it follows the
host that mints the VM, not the diff. A merge_group batch is named after one
PR, so this reads as that PR being broken when it is a host property.

Two rules follow, and they generalise past this step:

- **Check before you fetch.** `pip install --dry-run --no-index` answers
  "already satisfied?" without touching the network, so the happy path has no
  external dependency at all. This is also what makes pre-provisioning wheels
  into the golden image *work* — with `--upgrade` a fully provisioned VM still
  contacted the index.
- **Do not make the install non-fatal to "fix" it.** Seven ctests import these
  modules and SKIP when they are missing, and a ctest SKIP reads exactly like a
  PASS. The failure belongs at the non-skippable `visual-python-deps-present`
  check, which can name what is absent; an install step cannot distinguish
  "absent" from "unreachable".

When adding any step to a required gate, ask whether it can fail because a
service outside this fleet is down. If it can, you have handed the merge queue
to someone else's uptime.

## An unbounded network call in the required gate is a defect on sight

A step that waits on the network with no timeout turns one stalled connection into a
red required gate with nothing built: `hydrate_gpu_provenance_commits.py`'s
`git fetch --unshallow` once held the `macos` gate for 43 minutes with no output
(1 of 766 runs). Bound the call itself (that script now shares a 300 s budget across
its fetches and then lets its fail-closed checks decide) and give the step a
`timeout-minutes` above that budget. When measuring how often a step hangs, query
jobs with `filter=all`: the jobs API defaults to the latest attempt, which hides the
cancelled attempt you are looking for.


## A test must not spend the shared anonymous GitHub reads

An HTTP 403 from `api.github.com` in one job can be caused by another: reads
without a token count per internet address, 60 an hour, for all runners behind
it. Pulp's tests once used them up through the update check of the `pulp`
command. Keep `PULP_UPDATE_CHECK_DISABLED` in the build job, `gates.sh` and
`local_diff_cover.sh` (`test_ci_throughput_workflows.py` checks all three), and
give any read that a job depends on a token. To see what is left, query
`https://api.github.com/rate_limit` without a token; that call is free.

## Probe a pid through `process_liveness.pid_alive`, never `os.kill(pid, 0)`

On Windows `os.kill(pid, 0)` is `os.kill(pid, signal.CTRL_C_EVENT)`: Python
calls `GenerateConsoleCtrlEvent`, which sends Ctrl+C to every process on the
console instead of testing the pid, and a probe in any ctest-run script kills
the whole Windows ctest run (`0xC000013A`). With `ctest -j` the casualty
reported at the kill is often not the culprit: look for a parallel test that
probes a pid. `tools/scripts/process_liveness.pid_alive` is the one probe
(OpenProcess + exit code on Windows; True, False, or None for "cannot tell").
`raw_pid_probe_lint.py` in `gates.sh` and `version-skill-check` rejects any
other `os.kill(<pid>, 0)`. A script that is copied into fixtures or imported as
`tools.scripts.*` (`build_dir_lock.py`, the fetch scripts) imports it with a
fallback that answers None, and None must never mean "dead".
## Design-import clean-output and Vellum boundary gates

The design-import refactor adds two cheap, source-only checks to `tools/scripts/gates.sh`: `vellum_boundary_lint.py` verifies that extractable importer packages use only declared public Pulp view interfaces, and `tools/ui-build/lint/clean_output_lint.py` checks a deterministic clean source fixture. Keep both checks in the gate whenever these package or importer paths change; their planted negative controls are registered in the quality CTest manifest.

## A run that enters a concurrency group and then skips its job can still cancel a pending run

A workflow-level `concurrency` group holds ONE pending run, and a new arrival
cancels it, before any job `if` is evaluated. So a trigger whose job will skip
(a `pull_request: dequeued` for an unrelated PR, a green `workflow_run`) still
evicts a pending run that mattered. `version-at-land.yml` lost 10 pending push
drains in 3.9 days this way. Give every run whose job skips a per-run group
(`format('...-idle-{0}', github.run_id)`) and keep the shared group's condition
in step with the job `if`; `WorkflowConcurrencyTest` in
`tools/scripts/test_version_at_land.py` evaluates both expressions for every
event shape so they cannot drift apart.

Related GraphQL trap: `timelineItems(itemTypes:[...]){totalCount}` ignores
`itemTypes` and counts every timeline item. Read the filtered `nodes` (check
`__typename`) or `filteredCount`; `graphql-filtered-count-guard` fails the build
on the bad shape.

## Python text I/O names its encoding: the text-encoding ratchet

Without `encoding=`, Python reads and writes text in the locale code page:
UTF-8 on the macOS and Linux lanes, cp1252 on Windows, where any non-ASCII byte
in a source, workflow or doc raises `UnicodeDecodeError: 'charmap' codec`. The
Windows ctest suite showed twenty such failures at once.
`tools/scripts/text_encoding_lint.py` (in `gates.sh` and
`version-skill-check.yml`) flags `read_text`/`write_text`, `open`/`.open` in a
text or unreadable mode, and `subprocess` calls with `text=True`, all without
`encoding=`. The backlog lives in `tools/scripts/text_encoding_baseline.json`:
a file may not exceed its count, a new file must be clean, a count that falls
must be recorded with `--write` (which refuses to raise one), a line the change
touches must be clean, and a branch may not raise the base's baseline.
`--fix PATH...` inserts `encoding="utf-8"` into the calls it can amend without
guessing (never an `open()` whose mode is a variable). Burn the backlog down a
directory at a time, avoiding hot files.

Do NOT set `PYTHONUTF8=1` in the Windows lane: it makes the lane green by
blinding it, and a Windows user running the same tool still crashes. For a tool
that prints non-ASCII marks, reconfigure its own stdout at its entry point
(`sys.stdout.reconfigure(encoding="utf-8", errors="replace")`); a Windows pipe
defaults to the ANSI code page. `PYTHONIOENCODING=cp1252` reproduces that pipe
on macOS.

## Tracked Python parses on 3.11: the floor-syntax check

The gate tooling needs Python 3.11 (`tomllib`, `enterContext`), and 3.11 is
what CMake finds on a stock Homebrew Mac, so ctest's Python suites often run
under it locally while CI runs 3.12. PEP 701 (3.12) lets an f-string field reuse
the enclosing quote (`f"{row["a"]}"`) or hold a backslash, comment or line
break. On 3.11 one such file makes `gate-python-imports` and
`script-test-inputs-drift` fail for everyone ("f-string: unmatched '['"),
while CI stays green. `tools/scripts/python_floor_syntax_check.py` (in
`gates.sh` and `version-skill-check.yml`) scans every tracked `*.py`, not
only `tools/`, because `test/` runs under the same floor.
`ast.parse(feature_version=(3, 11))` does not catch these on 3.12, so on 3.12+
the check walks the f-string tokens; on an older Python it compiles the file.
Two cases leave no token of their own:
- a backslash line continuation inside a field. The check reads the source
  line the previous field token ends on;
- the literal text of an f-string nested in another's field. That text is part
  of the outer field, so a backslash in it is rejected.

Fix a hit with the other quote character, or bind the expression to a local
first.

## Hosted macOS advisory cadence

### Event-class labels are exclusive

The shared `PULP_LOCAL_MACOS_RUNS_ON_JSON` selector may contain the PR-head
class. Before dispatching a protected `merge_group`, `build.yml` must remove
both managed event-class labels (`pulp-build-pr-head` and
`pulp-build-merge-group`) and append only the class for the current event.
GitHub requires every requested label, while TartCI event-class-v2 runners
advertise exactly one class; leaving both labels creates a queued job that no
runner can serve.

## Release lanes pin the shell exec JS bridge OFF

`PULP_DEV_BRIDGE_EXEC` compiles the developer-only `exec` / `execAsync` JS
bridge (a `/bin/sh` for scripted UIs) into `pulp-view-script`. It defaults to
`PULP_BUILD_TESTS`, so tests OFF already implies it, but every release
configure — `release-cli.yml` (CLI build and both SDK builds) and
`sign-and-release.yml` — pins it OFF through `-DPULP_PROFILE=release` (see
the next section) and `sdk_provenance.py` refuses to mint a release marker
from a cache where it is ON or missing. The marker records it as `features.bridge_exec: false`;
`PulpSdkProvenance.cmake` fails a release SDK whose marker claims `true`. When
adding a release configure site, carry the flag; when a release leg fails on
`bridge_exec=OFF`, the leg dropped the flag or configured from a source tree
that predates the option — neither is a test failure. The same refusal
stops a `workflow_dispatch` backfill of a tag older than the option: those
SDKs do carry the bridge, so re-minting their provenance is refused by design.
The TSan workflow's focused SignalGraph selector must retain exact-name entries
for mailbox and retirement-reader race cases when those cases are extracted or
renamed. Validate the selected names with `ctest -N` before changing the regex;
do not broaden the selector to the entire graph suite.

## Release configures pass only `-DPULP_PROFILE=release`

`tools/cmake/PulpProfiles.cmake` is the one statement of the shipped option
set. `-DPULP_PROFILE=release` seeds `PULP_BUILD_TESTS`, `PULP_BUILD_EXAMPLES`,
`PULP_ENABLE_AUDIO_PROBES`, `PULP_DEV_BRIDGE_EXEC`, `PULP_DEV_BUILD`,
`PULP_TRACING`, `PULP_ENABLE_FUZZING`, `PULP_BENCHMARK` and
`PULP_RT_WORK_COUNTERS` OFF, and
the configure FATAL_ERRORs if any of them is ON from a `-D` or a stale cache.
Every release site (`release-cli.yml` CLI + both SDK configures,
`sign-and-release.yml`, `release-cli-local.sh`,
`tools/ci/intel-vm-cross-build.sh`) passes the profile and nothing from that
list; do not add one of those flags back, and do not add a new release
configure without the profile. `pulp sdk install`'s from-source checkout SDK
(`ensure_checkout_sdk`, `tools/cli/cli_sdk.cpp`) is not a release site: by
decision it passes `-DPULP_PROFILE=dev`, because it is a developer SDK and the
dev profile keeps hot reload and the dev bridge working for a project built
against it; its stamp records `build_profile: dev` and
`pulp-test-cli-local-sdk-profile` pins the flag. Site-specific flags
(`PULP_ENABLE_INSPECTOR` on the tag version, `PULP_ENABLE_DESIGN_IMPORT`,
GPU, SCENE3D, WEBVIEW) stay beside it: the profile records those two but does
not enforce them. A release leg that fails with `PULP_PROFILE=release requires
these options OFF` configured into a warm build dir that an earlier dev
configure left ON — pass the option OFF or use a fresh dir; never pass
`PULP_PROFILE_ALLOW_OVERRIDE=ON` on a release lane, it is the loud escape
hatch for a development build only. `sdk_provenance.py` records
`build_profile: release` and refuses a cache whose `PULP_PROFILE` is anything
else or missing, so a `workflow_dispatch` backfill of a tag older than the
profile is refused the same way the bridge-exec rule refuses it. The
`cmake-build-profile-contract` ctest drives the module through a fixture
project; run it after touching the enforced list. The lanes that rehearse a
release (`release-dry-run.yml`, `release-path-pr-gate.yml`,
`install-consumer-smoke.yml`, `control-shipping-native.yml`) configure through
the profile too, and `EveryReleaseSiteConfiguresThroughTheProfile` in
`tools/scripts/test_release_workflow_test_step.py` reads the enforced list out
of `PulpProfiles.cmake` and fails any release site, rehearsal or script that
spells one of those options by hand.

Coverage, Intel portability, SCENE3D, example validation, and the control-shipping
native matrix are scheduled nightly and dispatched on an approved PR head. The
`pulp pr` wrapper invokes `tools/scripts/dispatch_advisory_lanes.sh` after its
delegated Shipyard arm/ship path succeeds. Direct `shipyard pr` does not yet
invoke that Pulp hook; until the Shipyard arm hook lands, nightly main runs are
the interim signal. These workflows intentionally have no `pull_request`
trigger, so a PR push does not consume hosted macOS capacity for advisory work.
ASan and UBSan remain on non-draft `core/**` pull requests (opened, synchronize,
and ready-for-review events); TSan runs nightly or by dispatch. Coverage alone
has a `max-parallel: 2` matrix cap; sanitizer jobs are independent named legs.
These changes preserve the required Vellum lanes on their existing runners.

- **version-at-land never arms its bump PR.** On the `pr` route the merge
  steward is the only admission writer: it enqueues an approved, green head
  itself, and its stale-arm sweep disarms any arm made by the bump job. An
  unarmed, unreviewed bump PR is therefore live. With
  `PULP_BUMP_HEAL_STALE_PR` on, heal repairs the standing bump PR in place
  (a new head, never a close) only when it was ejected from the queue, a
  required check failed, or the last line of a PR comment is
  `verdict: HOLD head:<sha>` for the current head.

### Carried-commit HOLDs: stack, or supersede

When a PR's commits also appear in another open, unstacked PR, the reviewer
HOLDs it because the same change would land twice. Stack the dependent PR on
the other PR's branch (base it there), or close it as superseded; do not keep
both open against `main`.

### Owner-protected PRs read `reviewDecision` null

On a repository that requires code-owner review, `reviewDecision` can stay null
even after the owner approves. If the steward parks the PR as `owner-decision`
while an APPROVED review exists at the exact head, remove the label with a note
rather than waiting. Read the reviews list at the head, not the summary field.

### Platform-only failures and the m1 build host

- A Linux- or Windows-only failure never blocks a macOS landing. File a
  `PARKED/<platform>` issue on Pulp with evidence and a next step; a dependency
  repository with issues disabled (skia-builder) is tracked on Pulp too.
- m1's login shell picks Xcode's Python 3.9. Put `/opt/homebrew/bin` first in
  `PATH` before running Pulp scripts there, and remove worktrees and build
  directories afterwards because its disk runs near full.
- When a host's pre-push hook refuses the heavy suites, push the branch from
  m1 (a named branch in a fresh worktree) instead of bypassing the hook.

## A restore-only FetchContent cache must cover where `setup.sh` clones

`setup.sh` clones every dependency into the shared source cache
(`~/.cache/pulp/fetchcontent-src` on Linux), not into `<build>/_deps`. A cache
step that lists only `_deps` never hits, so each run clones three.js and the SDK
submodules cold (about 10 minutes) and a bootstrap step with a 10-minute limit
dies. Main's Linux build leg saves both paths, and `drift-fast` and
`read-audit-nightly` restore them. The path list is part of the cache version,
so keep it identical across the save and every restore.

**Downloads in CI go through `tools/scripts/download_retry.py`.** A GitHub or
CDN 503/504 on a pinned-asset fetch used to fail the ~40-minute required
`macos` gate. The helper makes 6 attempts with 5-60s jittered exponential
backoff, retries only 5xx/408/425/429, timeouts and connection resets, and
fails at once on other 4xx. Workflows call `python3
tools/scripts/download_retry.py URL DEST` instead of a bare `curl -fsSL`; keep
the sha256 check after it. A script copied into a temp tree must copy the
helper too.

## `[base_health]` holds the queue when the base is poisoned

`.shipyard/config.toml` sets `merge_group_hold = "dry-run"` and
`auto_jump = "dry-run"` (recorded, nothing held or jumped, until a replay shows
the rule is precise). With `"on"`, when one required context fails in consecutive merge groups with different
pull requests, the steward enqueues only a named fix (label `shipyard:unblock`
or a title naming the context beside a fix word) and reports other approved
heads as `held_base_poisoned:<context>`. A held head is not broken: do not
re-push it, the hold lifts once a merge group passes the context. The reviewer
kick and priority file are machine-only keys and must stay out of this file.

## Downloading another repository's Actions artifact

`vellum-sdk-consumer.yml` reads Vellum's SDK artifact from Pulp's CI. Three things
about that path are not obvious:

- **A public repository's artifacts still need a token.** The artifact zip
  endpoint refuses anonymous requests even when the repository is public;
  `github.token` from any repository is enough.
- **The token must not follow the redirect.** `actions/artifacts/<id>/zip`
  answers with a redirect to signed blob storage, and that host rejects a
  forwarded GitHub `Authorization` header with HTTP 401. Python's `urllib`
  forwards it by default; `tools/ci/vellum_sdk_consumer.py` drops it on any
  cross-host redirect. `curl -L` without `--location-trusted` already drops it.
- **Build the labelled set from the target graph, not a list.** A Catch2
  executable that was never built registers no ctest entry (discovery runs
  after the build), so `ctest -N` cannot show what is missing, while a plain
  `add_test()` whose program was not built fails with "no such file".
  `vellum_sdk_consumer.py labelled-targets` (`--prepare` before configure,
  `--verify` after the build) selects executables from the CMake file API, so a
  new `pulp-vellum*` test target needs no workflow edit.
- **Skip by both commits, and only from a green run.** The nightly lane stops
  early when a *successful* run's receipt names both this Pulp commit and Vellum
  main's head. The Vellum head alone is not enough: a pull request's green run
  would then stand in for a `main` it never built. The receipt is uploaded only
  when the consumer job is green, and the lookup reads only successful runs, so
  a red night is retried on the next one rather than forgotten.
- **A reuse source is usually a merge-queue run.** Vellum's GPU proof skips
  the build when the tree is unchanged and names the run whose evidence it
  reuses, and that run is normally the `merge_group` run on
  `gh-readonly-queue/main/...` that built the same tree. The candidate runs
  and a manual `vellum_run_id` pin must be main pushes, but each reuse hop
  accepts a main push or a main merge-queue run (never a pull-request,
  dispatch or other-branch run). Requiring a main push at every hop made
  every resolve fail. Each hop must stay on one tree: the notice's tree is the
  referring run's own, and the source run must have built it.
- **The proof is the workflow file, not its name.** Runs count only when their
  `path` is `.github/workflows/gpu-macos.yml` and their `workflow_id` is the
  one the API lists for it; any workflow can copy the display name.
- **Extraction requires a patched tarfile `data` filter** (3.9.23, 3.10.18,
  3.11.13, 3.12.11, 3.13.4, 3.14.0b3 or later; older builds expose the filter
  but carry CVE-2025-4517) and refuses before writing anything otherwise. Any
  symlink member is refused (the SDK ships none). The extracted tree is walked
  again afterwards, and a directory the walk cannot list fails it, so
  containment does not rest on tarfile alone. A manual `vellum_run_id` pin
  follows its reuse chain with the same workflow and tree checks.

### Cutover trial deletion build

`cutover-trial.yml` (manual dispatch only, GitHub-hosted `macos-15`, advisory)
runs `tools/scripts/cutover_trial.py`: it deletes the cutover paths listed in
`tools/scripts/cutover_trial_inputs.json` inside a scratch git worktree, builds
with `-k 0`, and uploads a JSON report grouped by capability-ledger row. Notes:

- The script always exits 0 on a build failure; read the report, not the job
  status. Exit 2 means the inputs could not be read.
- The scratch worktree must sit under the worktree root, never `/tmp`;
  configure refuses it there.
- It is not a required check and does not run on a schedule or pull request.

- **Pin the Vellum commit a consumer needs.** The lane resolves Vellum main's
  newest green SDK, which is not necessarily one that carries an API a Pulp
  consumer was written against. `resolve --min-vellum-sha <sha>` refuses a run
  whose head does not contain that commit (checked with Vellum's compare
  endpoint before anything is downloaded); the workflow sets it to the commit
  that introduced the `ParamModel` surface `integrations/pulp-vellum` builds on.
- **A `cmake -P` scenario needs no build target to join the lane.** The bridge
  step builds three targets and then runs `ctest -L pulp-vellum`, so any test
  carrying that label runs there, built or not. The Vellum-backed UI scenarios
  (`cmake-vellum-ui-compat-real`, `-wrong-version`) take the label only when the
  configure found Vellum, and with `REQUIRE_VELLUM` they fail instead of
  printing SKIP, which ctest reports as skipped and leaves the lane green.
- **The installed-SDK smoke is a separate configure and build.** `cmake
  --install` aborts on any unbuilt target, and the labelled build above builds
  only test targets, so the smoke step configures `build-vellum-install` with
  the release profile and builds everything before running
  `test/cmake/test_vellum_installed_sdk_smoke.cmake` (an install to an empty
  prefix, then a from-scratch consumer). Its control configures the same
  consumer with Vellum unfindable and must be refused.

## Exporting a platform's Vellum closure

`vellum-platform-closure.yml` (`workflow_dispatch` and `workflow_call`) is the one
place a non-Darwin closure is produced. It configures the checkout for the
platform, runs `tools/scripts/vellum_closure.py manifest` per unit and uploads
the manifests with an `export.json`. The commit it records is its own
`GITHUB_SHA`, so dispatch it on `main`: Vellum's provenance lane refuses a
commit that is not on Pulp main.

- The defaults are linux-x64. Another platform passes `platform`,
  `runs_on_json`, `toolchain_command`, `skia_platform` and `renderer_asset`.
- Set `candidate_m161: true` only for Darwin arm64, Linux x64 or Windows x64.
  Use the `-candidate-m161` artifact and its `export.json` to verify the
  candidate closure. The default continues to export the active renderer.
- Android closure exports use the pinned NDK at API 26 and fetch Skia for
  the selected ABI. If the hosted image defaults to a different NDK, use
  `toolchain_command` to install the pinned revision and write its
  `ANDROID_NDK_ROOT` to `GITHUB_ENV` for the configure step.
- The configure is the plain Release GPU Skia one the Darwin closures came
  from. Adding options changes the closure and the record's options digest.
- The artifact is the input to Vellum's `tools/mirror/write_platform_record.py`;
  Vellum CI never re-runs this export, so a platform's record is only as
  reproducible as this workflow at the recorded commit.
- The runner image name comes from `/etc/os-release` and the version from the
  hosted runner's `ImageVersion` (`vellum_closure.py export-meta`, which also
  records `ImageOS`). A self-hosted runner or VM sets no `ImageVersion`; the
  step then fails rather than recording a blank or placeholder image.

## Repair after a merge touches a public capability header

When merging `origin/main` into a PR conflicts in the generated capability
files (for example `docs/status/agent-capability-surface/headers/...` and
`tools/agent-capabilities/fingerprints/...`), never take one side of the whole
merge: that once emptied a PR's diff. Use the helper instead:

1. `git merge origin/main`, then `python3 tools/scripts/regen_agent_capability_after_merge.py`.
   It refuses while conflicts or markers remain outside the two generated trees,
   resolves the generated ones with main's side, and exits 4 while the merge is
   uncommitted.
2. Commit the merge (`git commit --no-edit`).
3. Rerun it with `--previous-head <sha of the PR head before the merge>`. It
   accepts every changed fingerprint reported by `--check`, runs `--write` then
   `--check`, prints `git diff --stat origin/main`, and exits 5 when the branch
   diff is empty or lost more than half its files.

Review the printed stat before pushing; push once. Tests:
`tools/scripts/test_regen_agent_capability_after_merge.py`.

## The Vellum SDK consumer lane builds every optional Vellum package

`vellum-sdk-consumer.yml` configures `PULP_ENABLE_PULP_VELLUM`, `_AUDIO` and
`_COMPONENTS` together and builds each package's test target against Vellum
main's SDK. A new optional Vellum integration package needs its option, its
`pulp-test-*` target and a `paths:` entry added there, or no lane compiles it
against main. The tests' ctest label should start with `pulp-vellum` so the
lane's `-L pulp-vellum` filter runs them.

Its `installed-in-tree` job builds the whole tree with
`PULP_UI_FROM_VELLUM_IN_TREE` against the same SDK, so it is the slowest thing
in the lane and has its own job and time budget. It needs
`PULP_ENABLE_PULP_VELLUM_GRAPH=ON` (the mode refuses to configure without it).
The installed-SDK consumer tests it drives come from a default-mode tests-on
configure that is never built; that tree only supplies the registered commands,
because a tests-on configure of the mode retires them. That configure passes
`-DPULP_UI_FROM_VELLUM_IN_TREE=OFF` by name, since the driver refuses a registry
in the mode whatever the option's default is. `pulp.lock` is on the lane's
`paths:` because its commit pins the gpu-runtime source Pulp builds beside the
SDK the lane resolves. A consumer that cannot run in the mode goes on the driver's own list
with a reason, never silently skipped.

The editor-host job has 120 minutes. A run that hits the limit ends as
`cancelled`, and the steps that run last (installed SDK smoke, MCP UI tools, Yoga
fixtures, negative control) then have no result, so check the step list, not only
the job's test totals. No other budget depends on this number; the stale-run
reaper cancels a run only after 240 minutes.

The lane is also the one CI place that compares Pulp's trace categories with
the SDK's (`pulp-vellum-trace-categories`, label `pulp-vellum`): a tracing
build against a tracing Vellum SDK compiles Pulp's trace macros against the
Vellum foundation's registry, so the lists must match in name and order. The
required gate configures no Vellum, so the lane's `paths:` carry
`core/runtime/include/pulp/runtime/trace.hpp`, `core/runtime/src/trace.cpp`,
`tools/cmake/PulpTracing.cmake` and the two tracing check scripts; widen them
if the category list moves. The lane is advisory, so a mismatch shows as a red
advisory check on the pull request and on the nightly run, not a merge block.

The lane also runs the Yoga layout fixtures on Vellum's layout (`runner.py
--verify --engine vellum`, `VELLUM_APP_HOST` set to the SDK's `bin/vellum-app-host`).
Keep it a parallel mode: the `pulp-test-visual` lane stays until the UI cutover,
and exit 3 (nothing measured) must keep failing the step.

The lane's `-L pulp-vellum` run includes the GPU adapter probe and its
empty-adapter negative control (`PASS_REGULAR_EXPRESSION` on the fail JSON, since
the control must exit non-zero). The probe target is picked up by the
`labelled-targets` derivation, so it needs no workflow edit.

The same lane also runs the MCP UI tool cases (`pulp-test-mcp-server "[ui]"`)
against the SDK's `bin/vellum-app-host` through `PULP_TEST_VELLUM_APP_HOST`. The
step greps the output for `SKIPPED`, because Catch2 reports a skipped live case
as a pass: keep that check if the step is edited.

## Release SDK archive helpers are linted by workflow-lint

`tools/scripts/test_archive_sdk.py` runs in `workflow-lint.yml` and its paths
are in `tools/ci/workflow_lint_paths.txt`. A new script that a release step
calls needs both, plus a regenerated `.shipyard/changed-surface-families.toml`
(`changed_surface_script_families.py --configure-only --write`).

## Windows coverage runs only on an explicit dispatch

`coverage.yml` treats Linux and macOS as the required native report producers.
Windows coverage is skipped on pushes and schedules, so a missing Windows
runner cannot stall a refresh. It runs only when a dispatch passes a Windows
`runs-on` selector, and then it is required for that run. The contract is
pinned by `tools/scripts/test_codecov_upload_contract.py` and
`tools/scripts/test_windows_x64_routing.py`.

## The Vellum pin bump workflow downloads before it holds a credential

`vellum-pin-bump.yml` runs `tools/deps/pulp_lock_update.py` (which downloads
Vellum archives and hashes them) in steps that reference no secret;
`RELEASE_BOT_TOKEN` (the PAT version-at-land uses, so the PR's checks run) is
referenced only by the last substantive step, which runs
`tools/ci/vellum_pin_bump_pr.py` to push `bot/vellum-pin-<tag>` and open the
one `chore(deps)` PR. Keep that order: `test_vellum_pin_bump.py` fails if a
secret appears anywhere else. A refusal opens or comments on one "Vellum pin
bump failed" issue and the next success closes it, and the run still goes red.
The workflow never arms or merges, closes a superseded older bump PR, and does
not reopen a bump PR a human closed. Its cron is slower than hourly on purpose,
so it needs no `schedule-backstop.json` entry.

GitHub drops scheduled runs: this cron fired three times in its first two and
a half days, so v0.2.5 sat unpinned until a manual dispatch. The workflow
therefore also runs on every push to main, which is the trigger that notices a
release. A run with nothing new costs one API call: `--latest` returns before
downloading anything, and the token step stays behind `changed == 'true'`. The
concurrency group keeps at most one pending run, so bursts do not pile up. A
push-triggered refusal opens the tracking issue but does not comment on it
again (`vellum_pin_bump_issue.py --no-repeat`), so a standing refusal is not
posted on every merge.

A reviewer of a pull request that changes `pulp.lock` runs
`python3 tools/ci/vellum_pin_check.py evidence --pr <n> --ghread` from a checkout
of `main` and approves the pin only when it exits 0. It finds the run of
`vellum-pin-check.yml` for the exact current head. That workflow is
`pull_request_target`, so its definition and scripts are main's; it merges the
head into main, reads the committed lock from the merge, and proves each pin
against the immutable release. Do not go by the name `vellum-pin-matches-release`
in the check list: a workflow in the pull request can post a check of any name.
Missing evidence is a hold, and so is release evidence copied into the lock or
the pull request. A pull request older than the workflow gets its first run at
its next push or when it is reopened.

The check refuses a lock that drops a platform main pins. If that is meant, a
maintainer adds the label `vellum-platform-removal` and re-runs the job.

## Commit IDs are 40 or 64 hex

The workflows that check a merge, base, head or review-verdict commit (`build.yml`, `macos-ci-arm-refusal.yml`, `macos-tier-record.yml`, `review-verdict.yml`, `wclap-cloudflare.yml`) accept a full lowercase commit ID of 40 hex (SHA-1) or 64 hex (SHA-256), never 41 to 63.

## Platform closure manifests use relative source paths

`vellum_closure.py manifest --portable` (run by `vellum-platform-closure.yml`) must write Pulp-relative source paths, `@external` rows for pinned FetchContent sources, and `@build/_deps/` for dependency-generated includes. A runner's absolute checkout or build root in a manifest is a defect: Vellum's planner cannot resolve it on another host, so the exporter refuses to write one. When a new target source resolves outside the checkout, add its pinned `@external` row rather than loosening the refusal, and check a changed export against a second host's record before trusting it.

### Manual diagnosis jobs in `cross-platform-check.yml`

The `x11-diagnosis` job runs only on a `workflow_dispatch` that names a ref, on hosted
`ubuntu-24.04`. Dispatch it from a throwaway branch at `main`, never from `main`:

```bash
git push origin origin/main:refs/heads/throwaway/x11-diagnosis
ghapp workflow run cross-platform-check.yml --ref throwaway/x11-diagnosis \
  -f x11_ref_a=<before> -f x11_ref_b=<after>
```

It builds and runs whatever code the refs name, and that code can write the Actions
cache of the branch the run was started on even with no cache step in the job. Its
first step therefore refuses the default branch, `release/*`, tags and any protected
branch. CodeQL's `actions/cache-poisoning/poisonable-step` recognises no guard on a
`workflow_dispatch`, so it can keep reporting this job, and `build.yml`'s `pr_number`
path, while the guard holds. Do not rename the ref field to quiet it: that changes
what the query matches, not what the job can write.

A job in a scheduled workflow still needs the schedule fork guard even
when its own condition cannot match a schedule, because the guard check reads the job
entry, not its logic. Its governed build line is counted by
`tools/ci/test_build_governance_paths.py`, so adding another `governed-build.sh cmake
--build` line to this workflow means updating that count.

## workflow-lint scope and verdict run the default branch's helper

The `scope` and `workflow-lint` jobs in `workflow-lint.yml` check out the default branch into `trusted-workflow/` and run `workflow_lint_scope.py` from there, so a PR that edits the scope helper cannot make the required check skip itself. `test_workflow_lint.py` asserts both jobs keep that checkout and never call the helper by its candidate path.

- **The affected-test step runs after a fast-tier failure.** In `build.yml`,
  `Test what this pull request reaches (pull request head)` has
  `!cancelled() && steps.build.outcome == 'success'`, so a red fast tier or
  ejection guard no longer hides the failures of the tests the diff reaches;
  one run shows both and the check fails if either does. It stays skipped when
  the build itself failed. The merge-group `--stop-on-failure` is deliberate and
  unchanged.

The web-plugins lane runs `render_stall_budget.test.mjs` (the load-relative
render-stall verdict used by `superconvolver_runner.mjs`) before the
SuperConvolver runner, so a change to that verdict is proven on synthetic
timings rather than on a runner's scheduler.

## Sanitizers run on schedule and dispatch only

`sanitizers.yml` has no `pull_request` trigger: ASan, TSan and UBSan run from the nightly schedule and `workflow_dispatch`; RTSan runs on `workflow_dispatch` only. A sanitizer regression therefore surfaces on the nightly run, not on the PR that caused it. The nightly has its own concurrency group and is never cancelled by a dispatch. A `verdict` job folds the job results and the `offgate-report` job (lane `sanitizers-nightly`, registered in `tools/ci/offgate-lanes.json`) opens one issue on a failed, cancelled or timed-out scheduled run and closes it on the next green one. The reporter writes only to issues filed by `github-actions[bot]`, never to a same-title issue from anyone else. The base-health detector only admits `merge_group` events and reads required contexts, so it is not the alert path.

## Off-gate lanes report through one workflow

A lane that runs nightly, postsubmit or by dispatch calls `.github/workflows/offgate-report.yml` from a final `offgate-report` job (`needs: [<lane jobs>]`, `if: always()`, `permissions: contents: read, issues: write, actions: read`, `conclusion: ${{ needs.<job>.result }}`). `tools/ci/offgate_report.py` keeps ONE open `off-gate red: <lane>` issue per lane (labels `ci-offgate`, `severity:<main-broken|release|advisory>`, plus `PARKED/<platform>` for linux or windows): a red, cancelled, startup_failure or timed_out run opens it or comments on it, the next green run comments and closes it, and `skipped` writes nothing. Writes happen only when `report_issue` is true and `github.ref` is `refs/heads/main`, never on the event name, and every write is best effort so the report cannot turn a lane red. Never make the report job a required check.

Register each lane in `tools/ci/offgate-lanes.json` (workflow file, job, severity, `area`, `max_hours` between runs, optional `watch_job` and `repro`). `area` becomes an `area:<x>` label, so every issue carries exactly `ci-offgate`, `severity:*`, `area:*` and `PARKED/<platform>`; do not add another label scheme. A lane with `"job": null` has no report job yet: the heartbeat reads its newest completed run on main (or just the job named by `watch_job`) and opens, updates and closes the same issue, so a lane can be tracked without editing its workflow. The issue body names the workflow and job, the first failing step with a ~30 line log excerpt, the last green sha with a compare link, the repro command and a Pick up section. `offgate-heartbeat.yml` reads it every 6 hours and reports a lane whose newest run on main is older than `max_hours`, which is how a disabled schedule or a `startup_failure` (no jobs, so no report job) is noticed. `tools/ci/test_offgate_report.py` fails if a manifest lane's job does not call the reusable workflow. Dry-run the issue logic with `python3 tools/ci/offgate_report.py plan <recorded.json>`. A lane that already keeps its own tracker (nightly full build, nightly intel, iOS compile gate, debug-O0, software GPU proof, cross-platform check) moves onto this one when its owning change next touches it.

## The daily dependency drift report

`deps-drift-check.yml` runs `tools/deps/drift_report.py` daily and keeps one
tracking issue (title `Dependency drift: weekly audit`; the title is how the
issue is found, so do not rename it). The previous state lives in a hidden
comment in the issue body, so editing that body by hand resets the baseline. A
comment means a row newly fell behind, got a newer release in its pinned line,
or its lookup started failing; unchanged runs are silent.

- A failed lookup is `lookup_failed`, never current or missing.
  `audit.run_git_ls_remote` raises `GitLookupFailed`; "" means the repository
  answered with no match.
- Find the tracker with issue search. The issue list's `creator=` filter returns
  nothing for `github-actions[bot]`, which reads as "no tracker" and files a
  duplicate.
- The `dependency-drift` off-gate lane goes red when the job fails, including
  when every lookup failed, and reports scheduled runs only.

## Python test entrypoint last

`tools/scripts/python_test_entrypoint_lint.py` runs in `gates.sh` and fails a `test_*.py` or `*_test.py` file whose `if __name__ == "__main__":` block is not the last top-level statement. A test class defined below the entrypoint never runs when the file is executed directly.

## A daily Linux-only dispatch of build.yml

`linux-nightly.yml` dispatches `build.yml` on `main` daily with `run_windows=false run_macos=false` and reports the run's outcome through `offgate-report.yml` (lane `linux-nightly`), binding the run by a `correlation_id` input that names a `dispatch-correlation` step. `run_macos` (default true) removes the macOS leg from a plain `workflow_dispatch` matrix only; a `pr_number` dispatch always keeps it, and pull_request, merge_group and push ignore it. On a Linux-only dispatch the `macos` aliases skip under their `-unused` names and the run uses the `build-linux-only-<ref>` concurrency group. Read the Linux result there. `linux-nightly.yml` is `schedule` only, because it holds `actions: write` and a dispatch would run the selected branch's copy; for a manual Linux run use `gh workflow run build.yml --ref main -f run_windows=false -f run_macos=false` (no off-gate report). Each of its jobs declares its own permissions; `test_build_pr_dispatch.py` pins the trigger set and the grants.

## A merge group runs the macOS leg only

`resolve-provider` leaves the Linux leg out of the `merge_group` matrix, as it does Windows. That leg was advisory (`continue-on-error`) and failed 86 of 86 runs in two days; the `pull_request` Linux leg and `linux` alias are unchanged. A merge-group run that shows no `Linux (x64)` job is expected. Restore the leg when the `PARKED/linux` issues are closed.

## CodeQL and the release-path darwin leg are off the PR path

`codeql-advanced.yml` has no `pull_request` trigger: it runs on push to main, on its schedule and on dispatch, so a PR gets no CodeQL annotations. The hosted macOS Swift autobuild cost thousands of minutes a week and found nothing, and CodeQL is not a required check. `release-path-pr-gate.yml` builds only linux-x64 on `pull_request` and `merge_group`; the darwin-arm64 leg builds on its daily schedule and on dispatch. Do not restore either trigger without a catch rate to justify it; `HostedAdvisoryTriggerPolicyTests` pins both.

Local gates on reserved hosts require a live background caller lease. Job counts clamp to
`min(granted, TARTCI_AGENT_BUILD_CAP_CORES)`; interactive grants refuse, floor grants count as background. Run
`~/bin/leased-build -- tools/scripts/gates.sh origin/main`; gates reuse its
share; failed re-checks refuse. The wrapper defaults to background. See `docs/guides/local-ci.md`.

A workflow with a required check runs all its jobs on every event it listens to, an edit of the
description included. The merge queue looks for the check in the newest run at the head; a run that
skips or renames the job hides the earlier success, and the queue refuses the pull request.
`edit_skip_problems` in `tools/scripts/test_workflow_lint.py` finds such a job.
