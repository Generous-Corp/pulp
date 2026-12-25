# Coverage

Coverage is measured per-subsystem, per-platform, and per-surface on
macOS, Linux, and Windows for the native C/C++ lane, with an additional
Python tooling lane on Linux covering `tools/scripts/**`,
`tools/deps/**`, `tools/local-ci/**`, top-level `tools/*.py`,
`tools/packages/**`, and `core/view/js/embed_js.py`, plus a Swift
package lane on macOS covering the Apple Swift sources that compile in
`apple/`, a Linux native binding lane that represents
`bindings/python/bindings.cpp`, and a Kotlin/Android lane for
JVM-unit-testable Android sources. Coverage percentages are only
actionable after the represented
local-source surface is trustworthy on Codecov; path/classification
drift and language-lane ingestion bugs come before ordinary test-gap
work.
[#641](https://github.com/Generous-Corp/pulp/issues/641) is the
authoritative tracker for the current three-phase program: first get
the intended source surface onto Codecov, then rank the real measured
gaps, then close them tranche by tranche.

## Representation comes first

For Pulp, a coverage number only means what it looks like after two
questions are answered in order:

1. Is this first-party source surface represented on Codecov at all?
2. If it is, how much of that represented surface is covered?

The control plane in `codecov.yml`, `.github/workflows/coverage.yml`,
`.github/workflows/android.yml`, and the helper scripts under
`tools/scripts/` defines what currently counts. The target tiers in
`ci/coverage-targets.yaml` come after that. Every first-party source file
must fall in exactly one tier; `test_coverage_tier_check.py` fails on any that
fall in none, so a new `core/<subsystem>` directory needs its tier entry in the
same change. A low percentage on a
correctly represented surface is a test-gap problem; a missing or `null`
surface is a Codecov-truth problem.

The Phase 1 representation stack is rebaselined in
`docs/reports/coverage-compliance-status.md`. Use that corrected
`main` snapshot for Phase 2 ranking; do not rank ordinary tranche work
from older pre-`#715` Codecov numbers.

## Phase 3 operating loop

Phase 3 is the measured gap-closure phase. The default loop is two
lanes running together:

1. Monitor the active `codecov` PR queue and merge only when branch
   protection is green and `mergeStateStatus` is `CLEAN`.
2. While checks are pending, keep moving the next small, non-overlapping
   tranche from the tracker map instead of waiting idle.

Each tranche should stay narrow: one subsystem slice, the smallest
deterministic tests that exercise the missing path, focused local
validation, a `codecov` label, and tracker comments on the relevant
component issue plus `#641`. Before opening or refreshing a PR, inspect
the active `codecov` queue and avoid files already owned by another
open tranche.

Use Namespace as the default outer validation target. For the current
workflow, `shipyard pr` remains the PR orchestrator, but local VM lanes
are deliberately skipped and the Namespace build is dispatched
explicitly:

```bash
source "$(git rev-parse --show-toplevel)/tools/scripts/cli_version_check.sh"
pulp_cli_version_check
shipyard pr --skip-target mac
shipyard cloud run build <branch>
```

If `shipyard pr` creates or updates the PR and then exits because no
local targets remain, that is expected for this Namespace-first loop.
Only fall back to local VMs when Namespace is unavailable, and use
GitHub-hosted lanes as the last fallback.

## Where the numbers live

Coverage is reported to [Codecov](https://app.codecov.io/gh/Generous-Corp/pulp).
The repo is public, so the dashboard is public and tokenless — no login
required.

- **Overall**: <https://app.codecov.io/gh/Generous-Corp/pulp>
- **Per-subsystem / per-platform / per-surface breakdown**:
  <https://app.codecov.io/gh/Generous-Corp/pulp/components/main>
- **Per-OS breakdown**:
  <https://app.codecov.io/gh/Generous-Corp/pulp/flags/main>
- **REST API for agents**:
  `https://api.codecov.io/api/v2/github/danielraffel/repos/pulp/totals/`

The dashboard supports per-file drilldown (click any file in the tree
view) and historical trend graphs.

## Codecov operating contract

This section records the coverage behavior that must remain true when the
workflow or Codecov configuration changes. The workflow is intentionally
advisory: scheduled refreshes and explicit `workflow_dispatch` runs execute
the full native matrix on the canonical repository and approved heads. The scheduled refresh runs three times per day in its own
non-cancelling concurrency group. This keeps the dashboard fresh even when a
prior run is cancelled or fails.

The dashboard is built from independent producer uploads. A complete refresh
has these reliable receipts for the same commit and workflow attempt:

- `os-macos` native Cobertura
- `os-linux` native Cobertura
- `python-tools` Python Cobertura (produced by the Linux leg)
- `apple-swift` when the Apple source lane is applicable
- `android-kotlin`
- `pulp-react`

Windows is best effort and does not determine whether a refresh is accepted as
complete. A successful workflow conclusion alone is not proof of coverage;
the receipt artifacts and the Codecov commit API are the evidence. A transport
failure must leave the previous dashboard data intact and visible as stale,
never replace it with a misleading partial aggregate.

The upload path is deliberately split into layers:

1. `scripts/run_coverage.sh`, `run_python_coverage.py`, and the Apple/Android
   producers validate that each report exists, parses, and has source lines.
2. `.github/actions/upload-codecov-report/action.yml` uploads one named report
   and publishes an immutable receipt artifact only after the uploader returns
   success.
3. `.github/workflows/coverage-upload-watchdog.yml` checks the exact SHA and
   attempt receipts, then confirms that Codecov processed that SHA. It is an
   advisory alarm, not a merge dependency.

When investigating a dashboard regression, start with the exact commit rather
than the moving `main` page:

```bash
curl -fsS \
  https://api.codecov.io/api/v2/github/Generous-Corp/repos/pulp/commits/<sha>
```

Then inspect the matching Coverage workflow run and its receipt artifacts. Do
not infer broad native coverage from React/Android uploads or from a green
workflow that never produced the Linux/macOS reports.

Linux coverage defaults to `ubuntu-latest`. For a controlled refresh, the
workflow accepts `linux_runner_selector_json` or the repository variable
`PULP_COVERAGE_LINUX_RUNS_ON_JSON`; the selector is resolved in
`tools/scripts/resolve_runs_on.py`. A dedicated clean Linux VM on the Proxmox
MacPro is a valid reliability improvement if it is registered as a GitHub
runner, has the same LLVM/Python dependencies and disk budget, and can reach
GitHub and Codecov. Trial it with a manual dispatch first; only make it the
repository default after one complete refresh produces the required receipts.
Do not hard-code a host label in this document.

A pull request whose head repository is a fork, or has been deleted (no head
repository), always runs on the hosted runner; the repository variable is
ignored for it.

When changing coverage behavior, update the workflow comments, this contract,
`codecov.yml`, and the receipt/config contract tests in the same change. The
machine-facing sources are authoritative in this order:

1. `.github/workflows/coverage.yml`
2. `.github/actions/upload-codecov-report/action.yml`
3. `.github/workflows/coverage-upload-watchdog.yml`
4. `codecov.yml` and `tools/scripts/coverage_config.json`
5. this guide and the focused contract tests

Run the cheap drift checks before shipping a change:

```bash
python3 tools/scripts/test_coverage_surface_contract.py
python3 tools/scripts/test_codecov_config.py
python3 tools/scripts/test_codecov_components.py
python3 tools/scripts/test_codecov_upload_contract.py
```

## Axes

Codecov splits each upload along three axes so you can cross-filter —
for example, "how's one subsystem covered on one OS." The current list
of axes and the mechanism that populates them lives in `codecov.yml`
at the repo root; the dashboard is the source of truth for the current
set of names. Subsystem / platform / surface slicing happens via the
`component_management` block (path-globbed from a single upload).
Every top-level `core/*` subsystem must also have a matching Codecov
component and carry-forward flag so the dashboard axes stay aligned
with the live source tree.
Per-OS slicing happens via upload flags — one upload per operating
system in the matrix. First-party non-core surfaces are represented as
their own components too; for example, `inspect/**` appears under the
`inspect` surface rather than falling through as uncategorized code.

## How to run coverage locally

Native C/C++ coverage:

```bash
scripts/run_coverage.sh
```

Python tooling coverage
(`tools/scripts/**`, `tools/deps/**`, `tools/local-ci/**`, top-level
`tools/*.py`, `tools/packages/**`, and `core/view/js/embed_js.py`):

```bash
python3 -m pip install 'coverage>=7.10' PyYAML
python3 tools/scripts/run_python_coverage.py
```

Apple Swift coverage (macOS only):

```bash
python3 tools/scripts/run_swift_coverage.py
```

Android Kotlin coverage (requires Java 17 + Android SDK/NDK):

```bash
export ANDROID_HOME="$HOME/Library/Android/sdk"
export ANDROID_SDK_ROOT="$ANDROID_HOME"
cd android
./gradlew :app:testDebugUnitTest :app:jacocoDebugUnitTestReport
```

Output:

- `build-coverage/coverage/index.html` — per-file HTML drilldown (open
  in a browser).
- `build-coverage/coverage/summary.txt` — text summary matching the CI
  artifact.
- `build-coverage/coverage/coverage.lcov` — LCOV produced by
  `llvm-cov export`.
- `build-coverage/coverage/llvm-profdata-inputs.txt` — the complete raw-profile
  shard manifest passed to the native profile merge.
- `build-coverage/coverage.cobertura.xml` — Cobertura XML converted
  from the LCOV via the vendored `tools/scripts/lcov_cobertura.py`.
- `build-coverage/python/html/index.html` — HTML drilldown for
  the Python tooling lane.
- `build-coverage/python/summary.txt` — text summary for the Python
  tooling lane.
- `build-coverage/python/coverage.python.xml` — Cobertura XML emitted
  by coverage.py and normalized by the Python tooling lane.
- `build-coverage/apple/summary.txt` — text summary for the Apple
  Swift source files under `apple/Sources/`.
- `build-coverage/apple/coverage.apple.json` — SwiftPM LLVM coverage
  JSON kept for local summary/debugging.
- `build-coverage/apple/coverage.apple.lcov` — repo-relative LCOV
  exported from SwiftPM coverage data for Codecov upload.
- `android/app/build/reports/jacoco/jacocoDebugUnitTestReport/` —
  HTML + XML output for the Android Kotlin lane.
- `android/app/build/reports/jacoco/jacocoDebugUnitTestReport/jacocoDebugUnitTestReport.xml`
  — JaCoCo XML uploaded to Codecov from the Coverage workflow.

The native script requires Clang (not gcc) because we use Clang
source-based coverage, not gcov. See
`tools/cmake/PulpInstrumentation.cmake` for the flag configuration.
`llvm-profdata` and `llvm-cov` must be on PATH — on macOS, export the
Xcode toolchain:
`export PATH="$(xcrun -f llvm-cov | xargs dirname):$PATH"`.

The native lane writes every discovered `.profraw` shard to the input manifest,
then passes that manifest to one `llvm-profdata merge` invocation. This keeps
the command line bounded without allowing a large shard set to be split across
multiple writes that would overwrite earlier merge output. The merge still
fails closed when no shards exist or invalid shards are systemic.

Build and test parallelism are independently tunable. This matters on
memory-constrained coverage runners: instrumented links may need a low
`--jobs` value while the thousands of small CTest processes can safely use a
higher `--test-jobs` value. The shared script defaults CTest to eight workers
independently of `--jobs`, so GitHub-hosted, local, and SSH coverage consumers
all avoid serializing the suite when instrumented linking must be constrained.
Override with `--test-jobs` or `PULP_COVERAGE_TEST_JOBS` for a measured host.

Codecov upload eligibility is determined from the report itself: it must exist,
parse, and contain a positive `lines-valid` count. A completed test traversal
can still return nonzero because a test assertion failed; the generated report
remains an accurate execution record and is uploaded while the test failure
stays visible on the workflow. Configure, build, timeout, and report-generation
failures produce no eligible report and therefore remain fail-closed.

The Python tooling lane requires `coverage.py >= 7.10` because
subprocess coverage support (`[run] patch = subprocess`) is what lets
tests like `test_resolve_runs_on.py`, `test_audit.py`, and
`test_local_ci.py` measure the actual script they spawn or import, not
just the test harness. `PyYAML` is also required because
`tools/scripts/test_codecov_config.py` parses `codecov.yml` as part of
the lane. The generated coverage config also omits Python test modules
from the reported source set so the lane reflects first-party tooling
code rather than the test harness.

After `coverage combine`, `tools/scripts/run_python_coverage.py`
explicitly inventories the configured non-test `.py` source roots and
marks unexecuted files as measured before report generation. This keeps
zero-hit files visible as 0% rows instead of letting coverage.py's
package discovery hide non-package helper directories such as
`tools/packages/`. The generated Cobertura XML is also normalized to
repo-relative filenames with `<source>.</source>` so Codecov attributes
entries like `tools/audit.py`, `tools/deps/audit.py`, and
`core/view/js/embed_js.py` unambiguously.

The Apple Swift lane currently runs on macOS only because it uses
SwiftPM's native coverage support (`swift test --enable-code-coverage`)
inside `apple/`. The workflow keeps SwiftPM's LLVM JSON for the
human-readable summary, then exports repo-relative LCOV so Codecov can
attribute `apple/Sources/**` files against the git tree instead of
runner-local absolute paths. `apple/Tests/**` and generated `.build/**`
are still ignored in `codecov.yml` so the Apple component reflects
package sources, not the test harness.

The Android Kotlin lane runs through Gradle/JaCoCo rather than
the native Clang matrix. The always-on Coverage workflow provisions
Java + the Android SDK/NDK, runs `:app:testDebugUnitTest` plus
`:app:jacocoDebugUnitTestReport`, and uploads the resulting JaCoCo XML
to Codecov so unrelated `main` commits do not silently drop the Android
surface back to `null`. The dedicated Android workflow still owns APK
builds and emulator/device smoke.

Optional flags:

```bash
scripts/run_coverage.sh --jobs 16                 # parallelism
scripts/run_coverage.sh --jobs 2 --test-jobs 8    # low-link-memory runner
scripts/run_coverage.sh --tests '^pulp-test-audio' # regex filter
scripts/run_coverage.sh --include-slow-tests       # include soak/config proofs
python3 tools/scripts/run_python_coverage.py --pattern 'tools/scripts/test_resolve_runs_on.py'
python3 tools/scripts/run_python_coverage.py \
  --pattern 'tools/scripts/test_resolve_runs_on.py' \
  --pattern 'tools/deps/test_audit.py'
python3 tools/scripts/run_swift_coverage.py
```

### Troubleshooting

If `scripts/run_coverage.sh` fails with
`ERROR: PULP_ENABLE_COVERAGE=ON did not stick in the CMake cache`, the
`build-coverage/` directory was previously configured without coverage.
Fix: `rm -rf build-coverage/` and re-run. This guard exists because the
silent version of this failure produced empty profdata that looked like
a test/instrumentation bug. Issue #570 has the details.

If the coverage build itself fails, the script prints the first 100 error
lines it finds in each build log (stderr in `build-coverage/build.log`, stdout
in `build-coverage/build.stdout.log`) before the last 200 stderr lines. Read
the error lines first: under a parallel build the tail is usually warnings from
sibling targets that kept compiling after the first failure. A full log is
still on disk when 100 lines are not enough.

On GitHub Actions, `run_coverage.sh` also raises a `coverage phase` notice at
each major phase, with available memory. A hosted runner lost to memory or
disk exhaustion loses its whole log, and the last notice then shows how far
the run got.

When tests fail, the script replays the failed ones to show their output. It
skips the replay when CTest recorded no failed-test list, which happens when the
disk fills mid-suite: `ctest --rerun-failed` without that list runs the whole
suite. When free space after the tests is under 5 GiB, the script also lists the
largest entries in the build tree and `TMPDIR`.

If you see `_deps/catch2-build/src/src/catch2/...: No such file or
directory` spam on stderr, you're on an older checkout — the canonical
exclude regex in `scripts/run_coverage.sh` filters these. Update to the
latest `main`. Issue #569 has the details.

### llvm-cov mis-attribution gotchas

llvm-cov-export's Cobertura output sometimes reports lines as
uncovered when they are demonstrably executed by passing tests. The
two known shapes (both encountered on PR #2120 for a tiny focus-guard
change):

1. **Inline virtual function bodies in headers.** Methods like
   `virtual bool accepts_text_input() const { return false; }` defined
   inline in a header get 0% attribution when the test calls them
   through a base pointer. The same body moved to a `.cpp` file
   reports correctly. **Fix:** move the body to the `.cpp`. Keep the
   declaration in the header.

2. **`break;` inside a nested `if` inside a loop.** Patterns like
   ```cpp
   for (auto& s : list) {
       if (s.key == key) {
           if (suppress) { break; }
           handle(s);
       }
   }
   ```
   sometimes report `break;` + the closing brace as uncovered even
   though the suppression branch is observably hit (the test asserts
   the handler was *not* called). **Fix:** flatten — `if (s.key !=
   key) continue; if (suppress) break; handle(s);`. Same semantics,
   instrumented cleanly.

Before refactoring code to satisfy diff-cover, **open
`build-coverage/coverage/index.html`** and confirm whether the lines
are genuinely unexercised or whether llvm-cov is misattributing.
Adding test cases that don't reach those lines won't help if the
attribution itself is broken.

Do not expand `diff_cover_excludes` to paper over instrumentation
quirks — that mechanism is for thin dispatchers exercised end-to-end
via shell-out tests, not for "the tooling is confused." File a
follow-up issue if a new mis-attribution class shows up.

## How to interpret coverage

Scheduled and explicitly dispatched runs publish a Codecov comment when the
Coverage workflow finishes. The comment layout is `reach, diff, flags, tree`:

- **reach** — lines this PR's tests exercised.
- **diff** — of the N lines this PR adds/modifies, K are covered by
  tests. This is the number to focus on — adding untested code is the
  most common way to regress coverage.
- **flags** — per-OS coverage (total and delta).
- **tree** — per-file drilldown. Click through to see exactly which
  lines are uncovered.

Project-level and patch-level coverage numbers are informational and do not
block merges on their own.

**Diff-coverage gate (retired for this workflow).** The `coverage-diff-gate`
job is guarded for pull-request events, but the Coverage workflow no longer
has a pull-request trigger. It therefore does not run in scheduled or
dispatched Coverage runs and does not block merges.

The native coverage matrix runs the full Linux, macOS, and Windows set on
the scheduled refresh and on explicit workflow dispatch. The nightly
cross-platform lane supplies an additional non-macOS signal.

For local pre-submit checks, run `tools/scripts/local_diff_cover.sh`
(the pre-push hook runs the same thing). With no arguments it builds
only the targets the diff reaches: `tools/scripts/diff_cover_targets.py`
reads the coverage build's CMake File API codemodel, maps each changed
measured file to the targets that compile it (or, for an unlisted header,
the targets declared by its deepest CMake directory). CTest then runs only
the tests whose command runs one of the built targets. The plan is written
to `build-cov/coverage/diff-cover-plan.json`. There are two tiers:

- **likely** (default for a changed `.cpp`/`.mm`): the owning targets plus
  the test executables with a source named `test_<stem>*` or including
  `<stem>.h`/`.hpp`. A pass here stands, because fewer tests can only cover
  fewer lines. A shortfall re-runs once in the closure tier, reusing the
  objects already built.
- **closure**: the owners plus every target that transitively depends on
  them. Used directly for header changes (an inline function is only mapped
  in the TUs that use it, so a guessed subset could leave a changed line
  unmeasured) and for owners whose own artifact the report does not scan.

- A diff whose native changes are all under ignored trees (`test/`,
  `examples/`, `external/`) or `diff_cover_excludes` skips before
  configuring: diff-cover would have nothing to measure.
- An ambiguous mapping (no codemodel, or a measured file no target owns)
  falls back to building everything and prints why.
- `PULP_DIFF_COVER_SELECT=closure` skips the likely tier;
  `PULP_DIFF_COVER_SELECT=all` forces the whole tree. A focused run can
  read *lower* than a full one (a test reaching the change only through
  an undeclared runtime path is not selected), never higher; the CI
  coverage workflow stays authoritative.

Pass test targets to choose the build yourself, and set
`PULP_DIFF_COVER_CTEST_REGEX` when the PR has a focused test subset so
the local coverage run does not execute the entire CTest registry.

**Per-file exclusions (`diff_cover_excludes`).** A small set of files
can be exempted from the diff-coverage gate when they're thin
dispatchers / generated code / defensive-only code that is exercised
end-to-end via shell-out tests but doesn't propagate llvm-cov line
data. The list lives in `tools/scripts/coverage_config.json` under
`diff_cover_excludes`.

Two contracts that are easy to violate (and silently no-op):

1. **Entries must be a basename or a glob.** diff-cover's `--exclude`
   matches via fnmatch against (a) the file's basename and (b) its
   absolute path. A literal relative path like
   `tools/cli/cmd_loop.cpp` matches NEITHER and silently does
   nothing. Use a basename (`cmd_loop.cpp`) or a glob
   (`**/cmd_loop.cpp`).
2. **Pass under a single `--exclude` flag.** diff-cover's `--exclude`
   is `nargs='+'` with default action — repeated `--exclude=foo
   --exclude=bar` keeps only the LAST entry. The local script and
   workflow both splat all entries under one flag for that reason.

Both contracts are locked in by `DiffCoverExcludeContractTests` in
`tools/scripts/test_local_diff_cover.py`. Reverting either breaks the
suite loudly with an actionable message.

Use the exclude list sparingly. The bar is "this file's defensive
behavior is genuinely exercised by an end-to-end test, but llvm-cov
doesn't propagate the coverage data" — not "this file's tests are
hard to write."

### Phase 3 PR cadence

Phase 3 is tranche work, not a queue stall. While a Codecov remediation
PR is pending and blocked only on CI, keep moving with another small,
focused coverage tranche. Check the open PR list and GitHub checks
before starting each tranche, watch them again after pushing it, debug
new failures as soon as they appear, and manually merge PRs once they
are green.

Use GitHub checks and Codecov comments as the default evidence path.
Local VMs are a fallback for reproducing or isolating failures, not the
normal proof that a tranche is ready.

## How the collection works

Raw profiles are written to **one online-merge pool per test binary**:
`run_coverage.sh` sets `LLVM_PROFILE_FILE=<build>/profraw/pulp-%8m.profraw`.
`%m` expands to the instrumented module's signature, so each binary (and each
instrumented child it spawns) gets eight files, `pulp-<signature>_<pid % 8>.profraw`,
and every exiting process locks one of them and merges its counters in. The
raw-profile count is bounded by binaries x 8 for the whole run, and the final
`llvm-profdata merge` reads every pool file once.

Two neighbouring patterns are wrong, and both have broken this lane. `%p-%m`
(one file per test process) is correct but keeps the whole suite's profiles on
disk at once, and it filled the hosted Linux runner's root volume mid-suite.
Plain `%m` is a one-file pool per module, and parallel exits of one binary
corrupted that single file.

The pool must stay keyed by `%m`. A pool shared across binaries cannot merge
profiles with different counter layouts, and the runtime drops the loser
without an error; that once left a handful of files for hundreds of binaries
and under-reported coverage by about twenty points. So on a full run (no
`--tests` filter) the merge step counts the distinct module signatures among
the pool files and **fails closed when they cover fewer than half the test
binaries**. The merge log line `Merged N raw profile shard(s) from M module
pool(s)` shows the count on every run.


```
Native:
Source → Clang -fprofile-instr-generate -fcoverage-mapping
         ↓ (at runtime, LLVM_PROFILE_FILE=...)
       .profraw  × N test binaries
         ↓ (llvm-profdata merge)
       pulp.profdata
         ↓                               ↓
    llvm-cov report/show        llvm-cov export --format=lcov
    (human-readable HTML                 ↓
     + text summary)             lcov_cobertura.py
                                         ↓
                                Cobertura XML (Codecov + diff-cover)

Python tooling:
Source → coverage.py run (with subprocess patch)
         ↓
     .coverage.* shards
         ↓ (coverage combine)
       .coverage
         ↓                ↓
    coverage report/html  coverage xml
         ↓                ↓
      summary + HTML   Cobertura XML (Codecov)

Apple Swift:
Source → swift test --enable-code-coverage
         ↓
  .build/.../codecov/PulpSwift.json
         ↓
  run_swift_coverage.py
         ↓
  summary + repo-relative LCOV (Codecov)

Android Kotlin:
Source → Gradle `testDebugUnitTest`
         ↓
     JaCoCo execution data
         ↓
  `jacocoDebugUnitTestReport`
         ↓
   JaCoCo XML + HTML (Codecov)
```

- **Instrumentation**: enabled via `-DPULP_ENABLE_COVERAGE=ON` at
  configure time. See `tools/cmake/PulpInstrumentation.cmake`. Only
  enabled when Clang is the compiler — gcov/gcc output shapes are
  incompatible with our llvm-cov pipeline.
- **Collection**: `scripts/run_coverage.sh` runs the test suite with
  `LLVM_PROFILE_FILE=.../pulp-%8m.profraw`: an LLVM online-merge pool of eight
  files per instrumented binary (`%m` is the module signature), matching the
  eight-way CTest cap. The pool prevents parallel exits from corrupting a
  single `%m` profile, and bounds the raw-profile count at binaries x 8. Do not
  add `%p`: one file per test process kept the whole suite's profiles on disk
  at once and filled the hosted Linux runner's root volume mid-suite. A full
  run fails closed when the pools cover fewer than half its test binaries,
  which is what profiles from different binaries colliding in one pool looks
  like.
- **Merge**: `llvm-profdata merge -sparse` unions them into a single
  profdata. Isolated corrupt shards from a killed test are ignored; more than
  25 invalid shards and more than 5% of the pool fails closed rather than
  publishing materially incomplete coverage.
- **Report**: `llvm-cov show` produces the HTML locally;
  `llvm-cov export --format=lcov` plus the vendored
  `tools/scripts/lcov_cobertura.py` converter emit Cobertura XML for
  Codecov + diff-cover.
- **`-object` list**: llvm-cov only reports translation units linked
  into the binaries given via `-object`. The script passes every test
  executable **plus** every first-party static archive (`libpulp-*.a`)
  **plus** first-party non-test executables (CLI, standalone, inspect).
  Passing only test binaries — as the original implementation did —
  hides any subsystem no test transitively links, so a PR touching
  that subsystem slides past the diff-cover gate with no rows to
  score. Codex sanity-check + LLVM docs confirm `.a` archives are
  accepted as `-object` inputs:
  <https://llvm.org/docs/CommandGuide/llvm-cov.html>.
- **Exclusions**: a canonical regex in `scripts/run_coverage.sh`
  excludes `_deps/`, `external/`, `test/`, `catch2/`, `build/`,
  `build-coverage/`, `examples/`, and `fetchcontent-src/`. Codecov's
  `ignore` list in `codecov.yml` mirrors this set.

### Why not gcovr?

The initial pipeline used `gcovr --llvm-cov-binary <each_bin>` to
bridge llvm-cov → Cobertura. Once the `-object` set widened from "just
test binaries" to "every first-party library + executable," `llvm-cov
report` correctly saw ~110k tracked lines across ~580 files but gcovr
8.6 emitted a Cobertura XML with ~150 lines across 4 files — silently
dropping ~99% of the data. The direct
`llvm-cov export --format=lcov` + `lcov_cobertura.py` pipeline
preserves the full surface. gcovr is no longer installed in CI.

### Language coverage

Today the intended represented surface is:

- **Clang C/C++** coverage from the native build graph on macOS, Linux,
  and Windows.
- **Python** coverage for `tools/scripts/**`, `tools/deps/**`,
  `tools/local-ci/**`, top-level `tools/*.py`, `tools/packages/**`,
  and `core/view/js/embed_js.py` on Linux via
  `tools/scripts/run_python_coverage.py`.
- **Swift** coverage for the Apple Swift package sources under
  `apple/Sources/PulpSwift/**` on macOS via
  `tools/scripts/run_swift_coverage.py`.
- **Python bindings** native coverage for
  `bindings/python/bindings.cpp` through the Linux coverage lane.
- **Kotlin/Android** coverage for `android/app/src/main/kotlin/**`
  via the Coverage workflow's JaCoCo upload.
- **@pulp/react** TypeScript/JS coverage for `packages/pulp-react/**`
  via Vitest's Cobertura output. PR uploads come from
  `pulp-react-build.yml`; push-to-main uploads are centralized in
  `coverage.yml` so Codecov's `main` branch record advances with the
  canonical Coverage workflow rather than a side upload.

Still out of scope today:

- iOS-only Apple code that does not compile in the macOS SwiftPM lane
  yet (for example `apple/Sources/PulpSwift/PulpAudioSession.swift`);
  classified by `#656` and deferred unless simulator/runtime coverage is
  added through `#77`.
- Swift outside the `apple/` package lane (for example
  `tools/local-ci/macos_window_probe.swift`); classified by `#656`.
- Authored JavaScript assets (for example `core/view/js/**`,
  `android/app/src/main/assets/*.js`,
  `core/format/src/wasm/wam-plugin.js`, and
  `tools/browser-host/plugins/*.js`) — `#659`.
- Android emulator / device instrumentation coverage and any Android
  runtime behavior not hit by JVM unit tests — `#77`.
- Node bindings under `bindings/nodejs/**`; the Python binding surface
  is represented separately through `bindings/python/bindings.cpp` -
  `#657`.
- Shell and PowerShell scripts; they are tested indirectly today but do
  not surface as first-class Codecov lines — `#657`.

## Cross-platform matrix

The native coverage matrix runs `{ubuntu-latest, macos-latest}` plus the
Windows leg on scheduled refreshes and workflow dispatch so the Codecov
branch record receives the full cross-OS picture.

The Windows leg runs on the self-hosted Windows x64 lane
(`docs/guides/local-ci.md`, "What runs on it"). That lane is one VM, so a
scheduled refresh leaves Windows out while another Windows x64 job is queued
or running, and a pull request leaves it out entirely. A dispatch always
queues it. `PULP_ALLOW_HOSTED_WINDOWS=1` runs it on GitHub-hosted
`windows-latest` instead, which is the only way a pull request gets it;
`PULP_COVERAGE_WINDOWS_RUNS_ON_JSON` or the `windows_runner_selector_json`
input pins it to a named runner (a pull request ignores both). Windows stays
best effort either way, so a left-out leg never fails the refresh.

Each OS leg produces its own `coverage.cobertura.xml` and uploads to
Codecov with an OS-tag flag. The Linux leg also produces the Python
tools XML for `tools/scripts/**`, `tools/deps/**`,
`tools/local-ci/**`, top-level `tools/*.py`, `tools/packages/**`, and
`core/view/js/embed_js.py`; that verified XML uploads independently with
the `python-tools` flag, so a native Linux compiler failure cannot discard it.
A Python test failure retains the partial report artifact for diagnosis but
does not upload it as current coverage.
The macOS leg also uploads the staged
Apple Swift LCOV from `build-coverage/apple/coverage.apple.lcov`.
We do NOT merge profdata across
architectures —
`llvm-profdata merge` is not architecture-portable
(`planning/coverage-tooling-decision-2026-04-21.md` §7); Codecov does
the cross-OS union at the flag layer.

All Codecov call sites use
`.github/actions/upload-codecov-report`. The action accepts only an
explicit comma-separated report list, rejects missing or empty files
before invoking Codecov, disables report discovery, and asks the
Codecov action to surface transport errors. Codecov remains a reporting
sink rather than the merge boundary: transport failure is visible but
does not override the in-repo `Diff coverage required` gate. A receipt
artifact is emitted only when the Codecov action completes successfully.
Native or Python test failures may retain partial reports for diagnosis, but
those reports cannot pass semantic verification, upload, or mint a freshness
receipt. A failure in either verifier does not suppress a valid report from the
other lane.
The main-branch upload watchdog requires exact, non-expired Linux, macOS,
and Python-tools receipt names for the workflow run's own commit and latest
attempt of each required matrix job. A partial rerun may legitimately combine
an attempt-1 Linux/Python receipt with an attempt-2 macOS receipt, but it cannot
reuse a receipt older than the latest attempt that actually ran that axis. A completed
workflow with a missing, expired, prefix-only, or wrong-SHA receipt is not a
fresh snapshot. Windows, Android/Kotlin, and React receipts remain advisory.
The watchdog threshold is 14 hours: longer than the 8-hour refresh cadence plus
a healthy multi-hour run, but short enough to page within the same day. Workflow
conclusion is not used as a proxy because advisory side jobs may fail after the
required uploads have succeeded.

The upload-axis flags (`os-linux`, `os-macos`, `os-windows`, and
`python-tools`) do not carry forward. A missing current report therefore
appears missing instead of silently substituting data from an older commit.
Path-scoped subsystem flags may still carry forward when a change cannot affect
their source paths.
Receipt freshness proves that verified files reached the Codecov action. Report
shape and configuration are separate gates (`verify_cobertura_xml.py`,
`test_codecov_components.py`, and `test_codecov_config.py`); the watchdog does
not claim to inspect Codecov's rendered dashboard or detect every possible
source-inventory omission by itself.

Linux build prerequisites are resolved through
`tools/ci/linux_build_deps.json` and installed by the shared
`install-linux-build-deps` action. Capability profiles own the common
native and WebView package sets, while compiler and lane-specific tools
remain explicit action inputs. The workflow contract test enumerates
every adopter and every direct-apt exclusion, so a new native workflow
cannot create another private copy of the package list unnoticed.

Android/Kotlin coverage runs alongside that matrix in the same Coverage
workflow. It emits JaCoCo XML from Gradle and uploads that XML directly
to Codecov so the `android` component sees JVM-only Kotlin coverage
even though the native coverage matrix is Clang-specific. APK builds
and emulator smoke stay in `.github/workflows/android.yml`.

`@pulp/react` coverage also uploads from the Coverage workflow on
push-to-main and manual dispatches. The path-filtered
`.github/workflows/pulp-react-build.yml` workflow still builds, tests,
and uploads Codecov data for PRs that touch `packages/pulp-react/**`;
it deliberately does not upload to Codecov on `main`, so a cancelled or
superseded native Coverage run cannot leave the public branch snapshot
at a React-only commit with stale carried-forward native flags.

Per-OS flags let the dashboard answer "what's covered on a specific
OS." Per-subsystem components answer "how's a specific piece of the
codebase covered." Cross-filter the two on the dashboard when a
question needs both axes.

Each OS uses Clang source-based coverage — MSVC is rejected by
`tools/cmake/PulpInstrumentation.cmake` because MSVC's
`/fsanitize-coverage` and llvm-cov emit incompatible profile shapes.
On Windows runners that means `clang-cl` from the bundled LLVM
(`C:\Program Files\LLVM\bin`), not `cl.exe`. The Windows leg configures
RelWithDebInfo (Pulp's static MSVC runtime must match the release prebuilt
Skia) and builds with examples OFF, like the normal Windows build; Linux and
macOS keep examples ON so example-owned tests still drive core code. macOS uses Apple Clang
from the active Xcode toolchain (resolved via `xcrun` when the bin
is not already on PATH).

The per-OS legs do NOT fail-fast: a flake on one OS does not cancel
the others, so the Codecov dashboard still gets partial cross-OS
coverage when one leg hits a transient toolchain issue. On pull
requests there is normally only a macOS native XML. On push-to-main and
manual dispatches, the `coverage-diff-gate` job downstream consumes a
**merged Cobertura XML** built from all available OS artifacts via
`tools/scripts/merge_cobertura.py` (#635). Earlier the gate was
pinned to the Linux artifact only, which silently skipped Apple-only
(`au_adapter.mm`, `au_v2_*`) and Windows-only files — diff-cover
never saw them and the 75% gate was bypassed for any platform-
specific change. Merging takes `max(hits)` per `(filename, line)`
across the inputs, so a line covered on any OS counts as covered
overall. diff-cover stays a single-XML tool (one PR comment, one
number) but the silent-skip is closed.

The native coverage build explicitly keeps `PULP_BUILD_EXAMPLES=ON`: although
example source is excluded from the report, example-owned tests exercise core
libraries and template/header paths that must remain in the measured inventory.
The shared coverage test policy excludes `validation`, `slow`, `performance`,
`bench`, and `quality-lab` CTest labels by default for both
`scripts/run_coverage.sh` and the local pre-push diff-coverage hook, including
on SSH/self-hosted M1/M3 callers. Those long-running soak/configuration proofs remain
enforced by the primary build matrix; repeating them under instrumentation was
consuming the report/upload window without materially expanding line coverage.
Use `--include-slow-tests` when intentionally collecting a full local suite.
Linux and macOS are receipt-authoritative: if either hits the internal budget
and produces no Cobertura XML, the workflow fails rather than reporting green
without updating Codecov. Windows coverage remains advisory.
On disposable GitHub-hosted macOS only, the workflow removes inactive Xcode
bundles, requires at least 10 GiB free, and limits the instrumented build to two
jobs to control linker peak space.
Self-hosted and Namespace machines are never cleaned by that step.

The Coverage workflow also has a `Coverage queue watchdog` job for PRs
that need native coverage. It runs on GitHub-hosted Ubuntu and polls the
current workflow run's own jobs. The watchdog may start before GitHub
has materialized the native coverage matrix, so it must wait until it
has observed at least one `Coverage report (..., Clang)` leg before
concluding that there are no queued native legs left. That distinction
prevents a later macOS coverage leg from sitting queued indefinitely
while Codecov's branch record remains stale.

**Local equivalent caveat.** `scripts/run_coverage.sh` produces only
the host-OS Cobertura XML. A local `diff-cover` invocation against
that single XML still has the silent-skip behaviour for files not
compiled on the host. Use it as a fast sanity check; the
authoritative cross-platform coverage gate is the merged XML
produced by CI's `coverage-diff-gate` job.

The per-OS runs-on labels resolve through the shared
`tools/scripts/resolve_runs_on.py` helper (same pattern as
`sanitizers.yml`). Set `PULP_COVERAGE_<OS>_RUNS_ON_JSON` as a repo
variable to route any one leg to Namespace or a self-hosted runner
without a workflow edit.

Coverage routing is intentionally independent from the build matrix. The
Coverage workflow reads only explicit `workflow_dispatch` inputs and the
`PULP_COVERAGE_*_RUNS_ON_JSON` repo variables; it does not read
`PULP_NAMESPACE_BUILD_*`. Long-running coverage jobs must not use the warm
macOS gate pool or the shared `pulp-build-vm` build-pilot label.
The local VM routing profile in
`.shipyard/ci-profiles/normal-local-fast.toml` records the current coverage
policy without making this guide a second routing table.

The dedicated local macOS coverage lane uses an ephemeral Tart runner with
the `pulp-coverage-vm-macos` label:

```bash
gh workflow run coverage.yml \
  -f macos_runner_selector_json='["self-hosted","macOS","ARM64","pulp-coverage-vm-macos"]'
```

After that proof run uploads the macOS Codecov report with the `os-macos`
flag, make the route persistent:

```bash
gh variable set PULP_COVERAGE_MACOS_RUNS_ON_JSON \
  --body '["self-hosted","macOS","ARM64","pulp-coverage-vm-macos"]'
```

Install `tools/launchd/pulp-tart-runner-coverage-macos.plist.template` on a
Tart host to serve that lane. It runs `tart-runner.sh --workflow-name
Coverage --queue-match-labels`, so it wakes only for queued Coverage jobs whose
labels match `self-hosted,macOS,ARM64,pulp-coverage-vm-macos`, not unrelated
Coverage jobs waiting for GitHub-hosted macOS.

**Host-path requirement (macOS TCC).** The launchd agent and the runner script
it executes must live under the agent user's `$HOME` (and `TART_HOME` under
`$HOME/VMs`). A LaunchAgent whose `ProgramArguments` point at a repo checkout on
an external/secondary volume (e.g. `/Volumes/...`) is denied by macOS privacy
controls — launchd fails with `Operation not permitted` / `getcwd: ... Operation
not permitted` and the supervisor loop thrashes under `KeepAlive` without ever
registering a runner. On the maintainer host the working agents drive the
home-installed `tartci serve macos` tool; mirror that layout when wiring this
lane (matching label + `Coverage` workflow filter).

**Capacity policy.** Coverage VMs share the physical Tart host with the
build/gate VM pool. Run the coverage supervisor with a cap of **1**
(`TARTCI_MACOS_VM_CAP=1` / `--cap 1`) so an advisory coverage run can never
occupy every VM slot and stall the required `macos` gate. Label isolation
(`pulp-coverage-vm-macos`, never `pulp-build`/`pulp-build-vm`) keeps the *jobs*
apart; the cap keeps the *host capacity* apart. A central priority scheduler
across lanes is the longer-term fix.

## Related reading

- Issue #641 — authoritative coverage-compliance tracker
- Issue #568 — historical multi-language expansion umbrella
- Issue #615 — Apple Swift coverage lane
- Issue #290 — coverage hardening (test surface growth)
- Issue #633 — Android/Kotlin JaCoCo coverage lane
- `planning/coverage-tooling-decision-2026-04-21.md` — Phase 0 spike
  findings, stack rationale, perf numbers
- `planning/coverage-sanitizers-spec-2026-04-16.md` — the earlier
  spec that landed `PULP_ENABLE_COVERAGE`
