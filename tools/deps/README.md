# Dependency Tooling

This directory is the machine-readable dependency inventory and update-validation lane for Pulp.

## Files

- `manifest.json` — source of truth for tracked third-party dependencies, pins, licenses, and documentation requirements
- `audit.py` — audits `DEPENDENCIES.md`, `NOTICE.md`, and `docs/reference/licensing.md` coverage against `manifest.json`; optionally checks upstream refs/tags
- `bundled_license_texts.py`: writes `NOTICE-Skia.txt`, `NOTICE-Dawn.txt` and `NOTICE-SDL3.txt`, the license texts of the libraries inside those three, from their pinned sources (`--write`, `--check`, offline by default)
- `license_texts.py`: finds truncated license texts and classifies SDK libraries for the release verifier
- `patches.json` — for each vendored or forked dependency, its upstream ref, the SHA-256 of each touched file at that ref, and the ordered patch files carried on top (`patches/<name>/*.patch`)
- `check_patches.py` — copies the touched files to scratch, reverse-applies the patch series last to first, and requires the result to equal upstream byte for byte
- `drift_report.py`: the daily upstream drift report (`collect`) and its one tracking issue (`publish`); see "Daily drift report" below
- `v8_notices.py` — writes the list of third-party code inside the pinned V8 library to `NOTICE.md` from the release's legal manifests (`--write`); `audit.py --strict` fails when the list is for another V8 or was edited by hand
- `validate_hosts.py` — runs outer-loop validation locally and on optional SSH targets
- `wgpu_native_digests.py` — computes the `sha256` (archive) and `tree_sha256` (extracted tree) pinned for each wgpu-native release asset in the manifest's `artifacts` list

The audit script covers all four attribution surfaces (`manifest.json`,
`DEPENDENCIES.md`, `NOTICE.md`, `docs/reference/licensing.md`) so drift
between them is caught at PR time rather than after release.

Its completeness scan reads every CMake file (`CMakeLists.txt`, `*.cmake`) and
setup/bootstrap script in the checkout (tracked plus untracked-but-not-ignored
files, so build directories never count) for `FetchContent_Declare`,
`ExternalProject_Add`, `file(DOWNLOAD)`, `execute_process(COMMAND curl|wget
...)`, and curl/wget/git-clone/setup-helper downloads, plus curl/wget in every
other shell script under `tools/` or `hooks/`. Downloads of Pulp itself
(`SELF_URL_IDENTITIES`) are not dependencies. Fetches that have no row yet and
are tolerated for a stated reason live in `KNOWN_UNLISTED_FETCHES`: they print
on every run as follow-ups, and an entry whose fetch disappears fails
`--strict`. Each fetch with a statically known URL must match a manifest row by
upstream URL (`repository` or an `artifacts` URL), or by name when it names no
URL. `external/`, `planning/`, `tools/packages/test-stubs/` and test-fixture
trees are excluded (`SCAN_EXCLUDED_PREFIXES` in `audit.py` records why). A
fetch whose URL is built at run time (for example from the manifest itself) is
not attributable by a static scan and is not reported.

A manifest row may carry a structured `artifacts` list for release assets:
`{"name", "url", "sha256", "tree_sha256"}` per asset. wgpu-native uses it;
`setup.sh` and `tools/cmake/PulpWgpuNative.cmake` refuse any archive whose
digest does not match.

`--strict` also compares Pulp's renderer pin with Vellum's, temporarily, until
both repositories read one shared renderer lock. The Skia row's
`vellum_renderer_drift_check` names a Vellum repository, full commit and path
(`cmake/VellumSkiaDawn.cmake`); the audit reads that file at that commit and
fails unless its `_vellum_expected_archive_sha256` equals the row's
`release_assets.mac-universal.sha256` and its `chrome/mNNN macOS universal
tuple` equals the row's `version`. The file is read from
raw.githubusercontent.com, or with `git show` from the clone named by
`PULP_VELLUM_CHECKOUT`; a read that fails fails `--strict`.

A file read from GitHub is kept in `~/.cache/pulp/pinned-files` (under
`XDG_CACHE_HOME` when set; `PULP_PINNED_FILE_CACHE` names another directory), by
commit and path, and is read again only when the kept copy is damaged or is not
the file `pulp.lock` names. HTTP 429 and 5xx are retried for at most about 90
seconds. After that the audit fails with `could not check, network`: nothing is
wrong with a licence or a pin, but the check did not run, so run it again later.

## Vendored patches

`external/` holds sources copied from upstream. Any change to one of those files must be recorded as a patch, so a version bump can re-apply it and a reviewer can see exactly what differs. `check_patches.py` fails on the first patch that does not reverse cleanly, and on any edit that no patch explains.

```bash
python3 tools/deps/check_patches.py                    # check the working tree
python3 tools/deps/check_patches.py --verify-upstream  # also re-download each file at its upstream commit
```

To record a new local change: edit the file, write the diff with `diff -u -L a/<path> -L b/<path> <upstream copy> <path>` into `tools/deps/patches/<name>/NNNN-<subject>.patch`, and append the patch to that dependency's `patches` list, last. Dependencies fetched at configure time are listed for provenance only: their fork commits, and the CMake functions that rewrite their sources.

## Usage

```bash
# Audit docs/notice coverage
python3 tools/deps/audit.py --strict

# Audit coverage plus upstream drift
python3 tools/deps/audit.py --check-upstream --format markdown

# Run local outer-loop validation plus any configured SSH hosts
python3 tools/deps/validate_hosts.py
```

`--verify-licenses` reads the checked-out dependency trees. It also holds every
manifest entry marked `"offline_fetch": {"cache_name": "<FetchContent name>"}`
to an offline-fetch contract: its CMake files fetch only through
`FetchContent_Declare`, never a raw `file(DOWNLOAD)`. A changed-surface bounded
run configures its protected base with `FETCHCONTENT_FULLY_DISCONNECTED=ON`
(`run_changed_surface_tests.base_projection`), which governs FetchContent and
nothing else, so a raw download in such a dependency could reach the network
mid-plan. When you bump a marked dependency, the audit fails with the file and
line if the new pin downloads outside FetchContent. A tree that is not checked
out is reported as unverified, never as a pass. On a configured macOS build the
`deps-offline-fetch-contract` ctest runs
`audit.py --offline-fetch-only --require-offline-trees --build-dir <build>`:
it reads the tree the build configured with (`<cache_name>_SOURCE_DIR` in the
CMake cache) and fails if that tree is absent, so the gate and the m3 lane can
never report "no raw downloads" without having read one.

## Local SSH Host Config

Create `tools/deps/hosts.local.json` for your machine-specific validators. This file is gitignored.

Example:

```json
{
  "unix_targets": [
    { "host": "ubuntu", "path": "/home/daniel/Code/pulp" }
  ],
  "windows_targets": [
    { "host": "win2", "path": "C:\\\\Users\\\\danielraffel\\\\Code\\\\pulp" }
  ]
}
```

Remote validation is intended to be git-based:

- push the branch to `origin`
- point each target at a real `git clone` / worktree of the repo
- let the validator `git fetch` / `git checkout` / `git pull` before running the clean build
- ensure required build tools are installed on that machine

If a remote checkout does not have an `origin` remote configured, the validator currently falls back to validating the current checkout (or a matching local branch if present) so personal machines still produce a useful result. That fallback is a convenience, not the preferred setup. If the configured path is not a real git checkout, validation fails clearly.

## Daily drift report

`.github/workflows/deps-drift-check.yml` runs `drift_report.py` every day. Each
manifest row is `current`, `behind`, `lookup_failed` or `not_checked`, with the
newest release in the pinned line (same major.minor; Node.js: same major) beside
the newest overall. Rows with no upstream to compare (`none`, `url-snapshot`, a
commit pin that is not the branch tip) are listed and counted as not checked.

The tracking issue body holds the previous run's state in a hidden comment. A
comment is posted only when a row becomes behind, gets a newer release in its
pinned line (not for date-versioned projects), or its lookup starts failing.
When every lookup fails the issue is left alone and the run is red, which the
`dependency-drift` off-gate lane reports.

To read the report locally without writing anything:

```bash
python3 tools/deps/drift_report.py collect --json /tmp/drift.json --markdown /tmp/drift.md
```
