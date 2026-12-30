# Release pipeline

This doc explains end-to-end how a PR merge becomes a published SDK release —
from the first commit on `main` to 14 downloadable assets on the Releases page
(including the Intel `darwin-x64` pair, cross-compiled on Apple Silicon — see
the assets section).

Starting at the SDK provenance floor in
`tools/scripts/release_product_matrix.json`, every SDK archive carries an
`official-release` marker binding its version tag to the exact clean source
commit and archive platform, and proving inspector/audio-probe features were
disabled. The release finalizer verifies that marker against the resolved tag
SHA and the installed `pulp/runtime/build_info.hpp` before publication, rejecting
dirty/non-Release metadata or a version/source SHA inconsistent with the marker.
Marker-era manual runs cannot substitute `source_ref`
or overlay current `main`; repair the source and create a new tag instead.
Historical pre-marker backfills retain their compatibility path.
Compatibility helpers for those backfills are materialized under the runner's
temporary directory, never inside the tagged checkout, so historical build-info
dirty probes do not mistake the helper payload for a source modification.
Linux dependency-action files that must temporarily exist at checkout-relative
paths are recorded and removed immediately after the action runs, before CMake
configures the SDK build metadata.

If you're hunting a specific layer:

- **Tag creation logic** → `auto-release.yml`, plus [versioning.md](versioning.md) for the version-bump gates.
- **Per-platform builds** → `release-cli.yml`.
- **Signing + notarization** → `sign-and-release.yml`.
- **Failure detection** → [release-watchdog.md](release-watchdog.md).

This doc is the map; those docs are the territory.

## End-to-end flow

```
PR merge to main
     │
     ▼
┌─────────────────────────────────────────────────────────┐
│ 1. auto-release.yml                                      │
│    .github/workflows/auto-release.yml                    │
│    Trigger: push to main                                 │
│                                                          │
│    a. Diff CMakeLists.txt `project(Pulp VERSION X.Y.Z)`  │
│       between the previous push and HEAD.                │
│    b. If VERSION moved, create signed tag `vX.Y.Z`       │
│       pointing at the same commit and push it (using a   │
│       PAT because the default GITHUB_TOKEN cannot        │
│       trigger workflows from its own pushes).            │
│    c. If a `Release: skip reason="..."` trailer is on    │
│       the tip commit, suppress tag creation.             │
│    d. If the subject is `Revert "..."`, suppress.        │
│    e. Concurrency group `auto-release` ensures only one  │
│       tag-creation runs at a time.                       │
└─────────────────────────────────────────────────────────┘
     │
     │  (tag push: refs/tags/vX.Y.Z)
     │  Two workflows trigger off the same tag push — but only ONE of
     │  them can affect the release.
     │
     ├────────────────────────────┬────────────────────────────────┐
     ▼                            ▼
┌──────────────────┐   ┌──────────────────────┐
│ 2a.              │   │ 2b.                  │
│  release-cli.yml │   │  sign-and-release.yml│
│  on: push tag v* │   │  on: push tag v*     │
│  OWNS THE RELEASE│   │  cannot touch it     │
└──────────────────┘   └──────────────────────┘
     │
     ▼
┌─────────────────────────────────────────────────────────┐
│ 2a. release-cli.yml — builds AND publishes               │
│                                                          │
│ Matrix (parallel; legs derived by                        │
│ release_build_matrix.py from release_product_matrix.json │
│ `active_platforms` — a subset may be paused; full        │
│ inventory:)                                              │
│   - darwin-arm64    → resolved release macOS runner      │
│   - darwin-x64      → cross-compiled on Apple Silicon    │
│   - linux-x64       → github-hosted ubuntu-latest        │
│   - linux-arm64     → github-hosted ubuntu-22.04-arm     │
│   - windows-x64     → github-hosted windows-latest       │
│   - windows-arm64   → github-hosted windows-11-arm       │
│                                                          │
│ For each platform: configure → build → strip → fix       │
│ rpaths → package `pulp-${PLATFORM}.tar.gz` → repackage   │
│ the SDK as `pulp-sdk-${PLATFORM}.tar.gz` → stamp and     │
│ verify positive SDK provenance → verify the exact        │
│ product/format matrix → attest →                         │
│ upload as an Actions artifact. The `smoke-cli` matrix    │
│ then extracts each tarball on a fresh runner and runs    │
│ `pulp help`, `pulp-cpp help`, `pulp-mcp --version`, and  │
│ `pulp import-design --help`; it also checks the browser  │
│ capture runtime, catching missing delegates/rpaths.      │
│                                                          │
│ Final `release` job — the SOLE writer of the release:    │
│   1. Download every matrix artifact (2 per active        │
│      platform: CLI + SDK archives).                      │
│   2. Compose the body (compose_release_notes.py).        │
│   3. Generate + attest `appcast.xml`. The Sparkle feed   │
│      is a pure function of the tag name, the date, and   │
│      the built darwin legs' min-OS floors, so it is      │
│      written HERE. Nothing about the release depends on  │
│      macOS signing.                                      │
│   4. Create the release as a DRAFT and attach the        │
│      assets. (A published release is immutable, so       │
│      assets can only land while it is still a draft.)    │
│   5. Download the draft assets back and verify their     │
│      internal product matrix (targets, formats, version, │
│      executable modes); verify the EXACT outer asset set,│
│      generate and upload SHA256SUMS.                     │
│   6. Publish — claiming /releases/latest only if this    │
│      tag is the greatest published SemVer.               │
│                                                          │
│ Steps 4-6 are one job, so the draft exists for seconds   │
│ and is never observable from outside. `needs:` is        │
│ [build-cli, smoke-cli] ONLY — the advisory               │
│ no advisory universal/auval gate (see below).            │
└─────────────────────────────────────────────────────────┘
     │
     ▼
┌─────────────────────────────────────────────────────────┐
│ 2b. sign-and-release.yml (parallel, and inert)           │
│                                                          │
│   - Builds, code-signs, notarizes and staples the macOS  │
│     example plugin .pkg bundles, and keeps them as       │
│     workflow artifacts for debugging (pulp #1737 keeps   │
│     them off the user-facing release page).              │
│   - Holds `contents: read`. It CANNOT write to a         │
│     release. That is the point: it may fail, hang, or be │
│     cancelled without affecting whether the SDK ships.   │
│   - With no signing or notary secret configured, its     │
│     control-plane preflight skips the macOS job with a   │
│     `No macOS signing configured` notice, so no release  │
│     macOS runner is held for a build that signs nothing. │
│     Any secret present (partial setups included) or      │
│     `PULP_RELEASE_UNSIGNED_POLICY=fail` runs the job,    │
│     which still names a partial setup or refuses an      │
│     unsigned release loudly.                             │
│     `vars.PULP_RELEASE_UNSIGNED_POLICY=fail` fails it.   │
└─────────────────────────────────────────────────────────┘
     │
     ▼
┌─────────────────────────────────────────────────────────┐
│ 3. release-reconcile.yml (every 30 min)                  │
│                                                          │
│   The only failure-handling workflow, and the only one   │
│   that can FIX anything. For each SDK tag in the last    │
│   72h it compares desired state (a published release)    │
│   against actual state and re-dispatches release-cli for │
│   any tag that is stuck, up to 3 attempts.               │
│                                                          │
│   - A tag with a live release-cli run is LEFT ALONE, at  │
│     ANY age. Slow is not broken.                         │
│   - It never cancels a run and never deletes a release.  │
│   - Tags that exhaust the retry budget get ONE incident  │
│     issue, updated in place, which closes itself on      │
│     recovery.                                            │
└─────────────────────────────────────────────────────────┘
```

Release evidence can only shorten version-at-land spacing. After one hour from
landing and before normal spacing expires, an unpublished terminal failure with
no retry due can open the next bump. A retry could still publish, so pending or
unreadable evidence keeps normal spacing (green `spaced`). Outside that window,
no evidence is read. The pending-intent alarm uses the same deadline. Both need
`actions: read` and `checks: read` for runs, logs and timeout annotations.

## Where each release leg runs (and how to move it)

Routing is **data**, not code. `release-cli.yml`'s resolver
(`tools/scripts/resolve_release_runners.py`) emits a `platform -> runs-on` map from
repo variables, and each build/smoke leg indexes it. Moving a leg between GitHub,
the local VM pool, or one specific machine is a variable — never a PR.

```bash
tools/scripts/release_routing.sh show                      # where everything runs
tools/scripts/release_routing.sh local  linux-arm64        # -> local pool
tools/scripts/release_routing.sh pin    linux-arm64 m5     # -> that one machine
tools/scripts/release_routing.sh github linux-arm64        # -> back to GitHub
```

**The fluidity invariant:** with every variable unset, routing is byte-identical to
GitHub-hosted. So `github <leg>` is a complete revert and takes effect on the next
tag. If the local pool is down, getting back to GitHub is one command.

The lightweight resolver jobs in `release-cli.yml` and `sign-and-release.yml`
also reuse trusted Linux capacity. They prefer
`PULP_RELEASE_CONTROL_LINUX_RUNS_ON_JSON`, then the existing
`PULP_LOCAL_LINUX_RUNS_ON_JSON` selector, and fall back to `ubuntu-latest` when
both are unset. These workflows accept only a version-tag push or maintainer
dispatch; pull-request and merge-queue code never reaches this persistent pool.
The artifact-consuming build, smoke, signing, and publication jobs keep their
separate routing and security boundaries.

**Why this exists.** Only the macOS legs used to be variable-driven; every other leg
fell through to `|| matrix.os` — a literal GitHub-hosted label. That single
fallthrough is the *entire* reason Linux and Windows releases could not use the
self-hosted VMs that were already booted and idle. Measured on v0.663.1: the local
macOS VM built `darwin-arm64` in **6.4 min after a 0.8 min wait**, while the hosted
legs took **39-72 min to execute** and `darwin-x64` sat **127 minutes** in the queue.

Both Darwin rows now prefer the dedicated
`PULP_RELEASE_MACOS_RUNS_ON_JSON` Tart pool. For `darwin-x64`, the precedence is
the per-leg `PULP_RELEASE_DARWIN_X64_RUNS_ON_JSON` override, the shared release
pool, the legacy `PULP_INTEL_RELEASE_MACOS_RUNS_ON_JSON` override, then hosted
`macos-15`. The x64 row still cross-compiles on ARM and smokes under Rosetta;
the native Intel Mac Mini remains a separate advisory/nightly portability lane.

The two **darwin smoke** legs do not follow the build legs. They default to
GitHub-hosted `macos-15` (the x86_64 slice runs under Rosetta there), because
the check needs a machine other than the builder, not a build slot: on the gate
pool they waited 16 / 29 min p50 (max 115, v0.872.0-v0.876.1) for under
1.5 minutes of work. `PULP_RELEASE_SMOKE_DARWIN_RUNS_ON_JSON` routes both
smoke legs elsewhere; unset is the hosted default. The resolver emits them as a
separate `smoke_map` output.

### Release class labels (opt-in)

tartci's event-class-v2 gate supervisors boot a slot only for jobs carrying their
class label, so an unlabelled release job can only ride whichever gate runner
happens to be idle. Setting the repo variable `PULP_RELEASE_CLASS_TOKENS` to
exactly `1` or `true` makes each release macOS job carry its class, the same way
`build.yml` adds `pulp-build-pr-head` / `pulp-build-merge-group`:

| workflow | class label |
|---|---|
| `release-cli.yml` (darwin-arm64, darwin-x64) | `pulp-release-tagged` |
| `sign-and-release.yml` | `pulp-release-tagged` |
| `release-path-pr-gate.yml` | `pulp-release-pr-gate` |

The label is appended only to a **self-hosted** list selector, `pulp-gate-fast`
is dropped (v2 registrations do not advertise it), and an existing class is never
duplicated. Hosted selectors such as `["macos-15"]` pass through. Unset (or
empty), every workflow dispatches today's selector byte-for-byte; any other
value is ignored with a `::notice::`. The one implementation lives in
`resolve_release_runners.py` (`--apply-class-label` for the two shell resolvers).
Enable it only after the hosts serve these classes: a class-labelled job on hosts
without that class queues forever. Unsetting the variable is the rollback.

### What can and cannot go local

| leg | local? | why |
|---|---|---|
| `darwin-arm64` | yes | native |
| `darwin-x64` | yes | already a **cross-compile** on Apple Silicon; the release golden has Rosetta, so the smoke can run the x86_64 binary it just built (verified) |
| `linux-arm64` | yes | native on the ARM Linux VM |
| `windows-arm64` | yes | native on the ARM Windows VM |
| `linux-x64` | **no preset** | the Linux VM is an ARM64 guest, so x86_64 means emulation |
| `windows-x64` | **no preset** | Windows-on-ARM/Prism emulation; keep GitHub authoritative |

The two x64 legs ship **real artifacts**. A subtly-wrong emulated binary is worse
than a slow correct one, and their hosted queues are near-zero anyway — the pain was
never there. You can still force them with an explicit labelset, but you have to
mean it.

### Pool vs one machine

A bare labelset targets the **pool** — GitHub hands the job to whichever matching
runner registers first. **GitHub Actions has no runner priority**, so a pool
labelset gives you no M3-then-M5-then-M1 ordering; tartci's supervisor-side
`priority_demand` / yield knobs are where real ordering would live. Until then,
`pin` is the deterministic lever.

### No shared caches in a signed or published build

A signed, notarized, attested or deployed artifact never reads a cache an
untrusted run can write. The self-hosted VMs mount the host's ccache and
FetchContent source cache writable into every job, and PR gate VMs run PR code
with the same mounts, so an object or dependency source planted by any PR could
otherwise end up in a release. Every job that signs or publishes and also
compiles (`release-cli.yml` `build-cli`, `sign-and-release.yml`
`build-and-sign-macos`, `wclap-cloudflare.yml` `build-prove-deploy`):

- sets `CCACHE_DISABLE=1` for the whole job, so every object is compiled in it;
- runs **Isolate the build from shared caches** before its first build step,
  which points `PULP_SHARED_FETCHCONTENT_SOURCE_DIR` and
  `PULP_FETCHCONTENT_BASE_DIR` at a fresh root under `RUNNER_TEMP`, so
  `setup.sh` and CMake re-fetch every dependency at its pin, and refuses a
  runner that sets a per-dependency `PULP_FETCHCONTENT_SOURCE_DIR_<NAME>`;
- uses neither `actions/cache` nor the Namespace cache volumes.

The WebCLAP deploy also unpacks its Skia wasm slice, wasi-sdk and choc (at an
exact commit) into `RUNNER_TEMP` on every run instead of reusing a `$HOME`
directory an earlier job could have written. The Skia archive itself may be
reused from the host, but only after it matches the manifest digest on that run. Release builds are rare, so the cold-compile minutes are the accepted
price. `tools/scripts/test_release_cache_isolation.py` (run by
`workflow-lint.yml`) finds every such job by its signing or deploy capability
and fails if one drops either setting, so a new release job is held to the same
rule.

## Why publication lives in one job

Publication used to be a handshake across three workflows: `release-cli`
created a draft, `sign-and-release` polled up to 50 minutes for that draft so it
could attach `appcast.xml`, and `release-publish.yml` flipped the draft to
published only once **both** legs reported success.

Every part of that was load-bearing, and the whole thing was only as reliable as
its worst leg. In July 2026 it produced a **7% first-attempt release success
rate**: 11 of 18 consecutive tags never published, several with all six platform
binaries built green. Three separate mechanisms conspired:

1. **The 50-minute poll was a time bomb.** `release-cli` does not create the
   draft until its full build matrix finishes, which really takes 70–165+
   minutes (its macOS legs queue for hours on the shared GitHub-hosted pool). So
   on every slow release, `sign-and-release` timed out — and the coordinator
   then withheld a release whose binaries were all present and correct.
2. **A "supersede reaper" destroyed in-flight releases.** `auto-release.yml`
   cancelled any release run, and deleted any draft, whose tag was older than
   the latest published release. Because the pipeline (70–165+ min) outlasts the
   gap between tags (~100 min), releases routinely complete **out of order** —
   so "older SemVer" did not mean "obsolete", and the reaper reaped healthy work.
3. **An advisory gate blocked, then starved.** `universal-arch-gate` carried
   `continue-on-error: true`, which makes a job's *result* advisory but does
   **not** remove it from the dependency graph — so the release job kept waiting
   on its 2–7 hour hosted-runner queue. Taking it out of `needs` was not enough
   either: pinned to GitHub-hosted `macos-15` and running ~2h on every one of
   ~14 daily tags, it queued ~28 macOS-hours/day of hosted work *ahead of* the
   release's own required `darwin-x64` legs, which need that same pool. It has
   been removed from the release path entirely. It was redundant anyway —
   `nightly-intel.yml`'s `universal-crosscheck` is the same check, and
   `intel-portability.yml` covers Intel at PR time.

The fixes are structural rather than conventional, so they cannot quietly
regress:

- `sign-and-release.yml` holds `contents: read` — it *cannot* write a release.
- `auto-release.yml` has no `actions` scope — it *cannot* cancel a run.
- There is no advisory gate on the release path — nothing *can* block or starve it.
- `release-reconcile.yml` has no delete or cancel path — recovery can only ever
  drive a release *forward*.

The governing rule, learned the hard way: **slow is survivable, racy is not.** A
three-hour release still publishes. A release that something else is allowed to
cancel does not.

## The release assets (14 base)

A successful release publishes **14 base assets** to the GitHub Release page,
including the Intel `darwin-x64` CLI+SDK pair, which is now a REQUIRED leg
(cross-compiled on Apple Silicon — see the note below the table).

| Asset | Purpose |
|-------|---------|
| `appcast.xml` | Sparkle auto-update feed; consumed by `pulp upgrade --check-only` |
| `pulp-darwin-arm64.tar.gz` | CLI tarball (`pulp`, `pulp-cpp`, `pulp-mcp`, `pulp-import-design`, the health-only `pulp-control-broker`, browser-capture runtime, the sibling `jsx-runtime/materialized_binding_contract.mjs` contract, and GPU runtime library) |
| `pulp-darwin-arm64.tar.gz` (SDK) | The darwin-arm64 SDK also stages the lock-pinned Vellum SDK (SHA-256 verified against `pulp.lock`) under `share/pulp/vellum-sdk/<version>/sdk` and builds the optional `pulp-vellum`, `pulp-vellum-audio` and `pulp-vellum-scripted` bridge archives; `check_vellum_sdk_staging.py` fails the release if the installed SDK lacks them. The asset grows from about 253 MB to about 334 MB. An SDK whose UI comes from Vellum (`PULP_UI_FROM_VELLUM_IN_TREE`) carries its Vellum from `cmake --install` itself; there `bundle_vellum_sdk.py` only adds `share/pulp/integrations` and the merged `NOTICE.md`, and `check_vellum_sdk_staging.py --lock pulp.lock` refuses the release unless `pulp-vellum-provenance.json` records `pulp.lock`'s pinned release, verified file by file at install; with `--archive` it also re-derives the bundled tree from the pinned archive and compares paths, contents, symlink targets and file modes. That tree is the whole archive, the Vellum CLI included, the same layout the default darwin-arm64 SDK stages. |
| `pulp-darwin-x64.tar.gz` | Intel (x86_64) CLI tarball — cross-compiled on Apple Silicon |
| `pulp-linux-arm64.tar.gz` | " |
| `pulp-linux-x64.tar.gz` | " |
| `pulp-windows-arm64.zip` | " |
| `pulp-windows-x64.zip` | " |
| `pulp-sdk-darwin-arm64.tar.gz` | SDK tarball (libpulp-*.a + headers + cmake helpers, plus the health-only broker under `libexec/pulp`, for plugin authors) |
| `pulp-sdk-darwin-x64.tar.gz` | Intel (x86_64) SDK tarball |
| `pulp-sdk-linux-arm64.tar.gz` | " |
| `pulp-sdk-linux-x64.tar.gz` | " |
| `pulp-sdk-windows-arm64.tar.gz` | " |
| `pulp-sdk-windows-x64.tar.gz` | " |
| `SHA256SUMS` | SHA-256 manifest for every user-facing release asset above; `pulp upgrade` and `pulp sdk install` fetch it and refuse to extract an archive whose digest differs (see `checksum_manifest_floor` in `release_product_matrix.json`) |

Both Linux SDK legs have a Vellum recipe,
[release_vellum_sdk.sh](../../tools/scripts/release_vellum_sdk.sh), and use it
when their source matrix and lock opt in. They currently ship Pulp UI. CMake
resolves the platform pin and stages the verified SDK, the bundle step adds the
integrations and merged notice, and the staging check compares all paths, bytes,
modes and links with the pinned archive. The recipe also checks ELF
loader paths, SONAME entries and the glibc limit: 2.35 for x64, 2.39 for ARM64,
the versions the legs build with. It links and runs a
headless consumer from the extracted SDK archive. The
[Linux trial script](../../tools/scripts/trial_linux_vellum_sdk.sh) runs these
steps from a clean checkout with the release toolchain installed. UI launch
coverage is still open. See the [cutover checklist](vellum-release-cutover-checklist.md).

### Platform names and Intel testing

The platform token is part of the public filename and is deliberately stable:
use `arm64` or `x64` for Linux and Windows, and `darwin-arm64` or
`darwin-x64` for macOS. The `darwin-x64` release pair is the installable Intel
artifact; it is cross-compiled on Apple Silicon and smoke-tested under Rosetta.

Native Intel Mac validation is a separate test signal, not a second release
artifact. The release dry-run includes an advisory `macos-15-intel` leg that
builds, packages, and runs the same `darwin-x64` output on native Intel
hardware. `nightly-intel.yml` provides the longer native-Intel build and test
lane (with the physical Mac mini available through its explicit runner
selector). This separation keeps release inclusion simple while making it
possible to qualify Intel hardware without creating duplicate asset names.

The table shows the FULL platform inventory. Which per-platform rows a given
release actually carries is `release_product_matrix.json`'s
`active_platforms` (absent = all of them): the same field derives the build
matrix (`release_build_matrix.py`), the `--all-platforms` content
verification, and the finalizer's `--exact-required` asset list, so the three
cannot disagree. A paused platform's rows are absent from that release —
deliberately, temporarily, and under the 7-day watch of
`release-platform-subset-check.yml`.

The asset table is only the outer contract. Before publication,
`release_artifact_contents.py` opens those exact downloaded draft assets and
enforces the internal product matrix: the complete public Pulp library target
set, VST3/CLAP/LV2 development surfaces on every SDK, Audio Unit on Darwin,
matching version and Release markers, exact CLI payloads, safe paths, and Unix
executable modes. For marker-era SDKs it also cross-checks the installed runtime
build metadata against the full-SHA provenance marker. The darwin-arm64 SDK also
records its source commit and Dawn revision in `libpulp-gpu-audio.a` when its
source declares `PULP_GPU_AUDIO_RELEASE_SOURCE_STAMP`. An older source, also one
with an earlier stamp option, builds with its old recipe. No release check reads
the records yet. A changed tracked file, or an untracked file that git does
not ignore, marks that record as modified, and the SDK build log names the file.
The SDK step therefore moves the CLI archive out of the checkout while it builds.
Each native build leg runs
the same verifier before upload;
Darwin additionally performs real strict code-signature verification after
re-signing installed Mach-O files whose RPATHs changed during install. This is
what prevents a green publisher from shipping a correctly named archive full of
stale or incomplete products.

**Intel `darwin-x64` — cross-compiled, required.** `release-cli.yml`'s
`darwin-x64` build+smoke legs (`os: macos-15-xcompile`) cross-compile the x86_64
slice on the healthy Apple-Silicon runner via `-DCMAKE_OSX_ARCHITECTURES=x86_64`
+ `-DPULP_RUST_CLI_TARGET=x86_64-apple-darwin`, NOT the flaky native
`macos-15-intel` runner (which CPU-pegs, blows any timeout, and whose timeout
*cancellation* — not absorbed by `continue-on-error` — used to skip the whole
release). The pair is REQUIRED: `release-cli.yml`'s finalizer lists it
unconditionally in `required_assets`, so a regression that drops Intel fails the
`--exact-required` check instead of silently shipping an Intel-less release. See
`docs/guides/intel-support.md`.

Anything less than the 14 base assets means part of the pipeline didn't reach the
end. Triage by which assets are present:

- **No release at all, or a release missing assets**: this cannot happen on a
  published release — the finalizer verifies the EXACT required asset set before
  it publishes, so a missing asset leaves a draft rather than shipping a partial
  release. Look at the `release-cli.yml` run for the tag. `release-reconcile.yml`
  will also re-dispatch it automatically within 30 minutes.
- **No `appcast.xml`**: `release-cli.yml`'s `release` job failed before its
  "Generate appcast.xml" step. Note `sign-and-release.yml` is NOT involved — it
  can no longer write to a release at all.
- **`appcast.xml` present, but some platform tarballs missing**: at least
  one platform leg of `release-cli.yml`'s matrix failed before its
  artifact upload. Common shape: Linux + GNU-ld link order producing
  undefined `Fc*` references from `libskia.a` (see "v0.101.x SDK saga"
  below). The `release` job uploads whatever
  `actions/download-artifact` finds; failed matrix legs simply don't
  contribute artifacts.
- **All base assets present but the release stays in DRAFT**: the `release`
  job's finalizer died between creating the draft and publishing it — most
  likely in the `--exact-required` asset check or while uploading `SHA256SUMS`.
  `release-reconcile.yml` re-dispatches this automatically; the re-run is
  idempotent and will re-drive the existing draft to published.

## Verifying a published release

The verification layers answer separate questions:

- **Signed commit or tag:** GitHub verified a cryptographic signature from a
  public signing key registered to a configured maintainer or release-bot
  account. This says who signed the source ref.
- **Protected tag:** the `refs/tags/v*` ruleset blocks force-push, deletion, and
  update of release tags. This keeps a published source ref from being silently
  moved.
- **SHA-256 checksum:** the local file bytes match the checksum Pulp published
  for that release asset. This says the downloaded file did not change between
  publishing and install.
- **Immutable GitHub Release plus release asset digest:** GitHub can verify that
  the published release record and asset bytes match the immutable release
  attestation.
- **Artifact attestation:** GitHub can verify which workflow and source ref
  produced the release artifact.

For plain shell verification, download an asset plus `SHA256SUMS` from the same
versioned release and check the exact basename. Use a release created after
`SHA256SUMS` publishing landed:

```bash
# Replace with the first release created after this workflow landed.
version=0.617.0
asset=pulp-darwin-arm64.tar.gz
base="https://github.com/Generous-Corp/pulp/releases/download/v${version}"

curl -fsSLO "$base/$asset"
curl -fsSLO "$base/SHA256SUMS"
awk -v file="$asset" '$2 == file { print }' SHA256SUMS | shasum -a 256 -c -
```

For GitHub's immutable-release layer, use GitHub CLI:

```bash
gh release verify "v${version}" -R Generous-Corp/pulp
gh release verify-asset "v${version}" "$asset" -R Generous-Corp/pulp
```

`gh release verify` proves the release exists and is immutable. `gh release
verify-asset` proves the local artifact is an exact match for the release asset.
These are useful confidence layers, but the README still keeps the plain
`SHA256SUMS` path so users do not need GitHub CLI for checksum verification.

For build provenance, verify the artifact attestation. This is a separate claim
from checksum verification: it identifies the GitHub workflow and source ref
that produced the asset.

```bash
gh attestation verify "$asset" \
  -R Generous-Corp/pulp \
  --signer-workflow github.com/Generous-Corp/pulp/.github/workflows/release-cli.yml
```

For `appcast.xml`, use `sign-and-release.yml` as the signer workflow. The
provenance check is especially useful for traceability, but it does not by
itself prove a self-hosted runner was uncompromised.

## Release bot signing

Automation-created release refs are signed with an SSH signing key dedicated to
the release bot. The private key is stored in GitHub Actions as
`RELEASE_BOT_SSH_SIGNING_KEY`; recovery copies live outside the repo. Workflows
write the key to `$RUNNER_TEMP`, configure Git SSH signing, create signed tags or
commits, and let the runner discard the temp file after the job.

The public signing key is registered to the maintainer's GitHub account as a
signing key, and the workflow uses that account's noreply email address. That
pair is what lets GitHub mark the automation-created commit or tag as
`Verified`.

The public half is also committed as `tools/scripts/release_bot_signing.json`
(key and `SHA256:` fingerprint). CI's generated-version-bump fast path trusts a
bump commit only when the key in its verified signature matches that file as
committed on protected `main`, since agent keys on the same account verify as
well. When the secret is rotated, add the new public key to that file on `main`
before the first bump signed with it, or bumps run the full native suite.

The signing secret is required only when automation is about to create a release
tag or bot-maintained commit. If it is missing, that step fails closed instead
of quietly publishing an unsigned source ref.

Independently of manual verification, `release-reconcile.yml` re-dispatches any
recent tag that is not published within its grace window, so a stuck release
normally repairs itself without anyone looking (see release-watchdog.md).

## Manual release-cli backfills

Use `workflow_dispatch` on `release-cli.yml` when a tag already exists but the
CLI/SDK assets need to be rebuilt with the current release pipeline.

- Leave `source_ref` blank for the normal old-tag backfill. The workflow checks
  out the requested `version` tag, then overlays the current `main` copies of
  release-pipeline helper files that are safe to use with older source trees.
- Set `source_ref` only when you intentionally want to build that source ref
  under the `version` label. That is not the normal backfill path.
- Leave `make_latest` false for old-tag backfills. Set it true only when
  backfilling the current newest release after the automatic tag-triggered run
  failed before publishing.

The macOS artifact smoke launches the bundled standalone control host with
non-socket stdin. That is the host's dormant, no-session mode: the smoke proves
the process stays live for a bounded interval and then honors termination. An
early exit is accepted only for the host's bootstrap-rejection status (65);
other early exits and a host that ignores termination fail the release.

## Worked example — the v0.101.x SDK saga

May 15, 2026. Five sequential releases (v0.101.0 through v0.101.4) tagged but
none published because `CLI linux-x64` failed at link time with undefined
references to `Fc*` symbols from `libskia.a(SkFontMgr_fontconfig.o)`. Root
cause: Linux + GNU ld processes static archives left-to-right and won't
re-scan to resolve symbols once it moves past the archive.

Five rounds of fixes were needed:

| Release | Failing target | Fix |
|---------|---------------|-----|
| v0.95–v0.97 | `pulp-cli` | #1986 (inlined fontconfig-after-skia link helper) |
| v0.98–v0.101.1 | `pulp-import-design` | #2018 (extracted helper to `tools/cmake/PulpLinkFontconfig.cmake`) |
| v0.101.2 | `examples/pulp-gain/PulpGain_Standalone` | #2056 (applied helper inside `_pulp_add_standalone` in `tools/cmake/PulpUtils.cmake`) |
| v0.101.3 | `examples/view-bridge-demo/pulp-view-bridge-demo` | #2058 — tried `target_link_options(pulp-canvas INTERFACE "-lfontconfig")`, but `INTERFACE_LINK_OPTIONS` didn't reliably propagate to transitive consumers |
| v0.101.4 | same target still failing | **#2060 — recursive walk over every executable in the project tree at end-of-configure, applies helper to each**. This finally worked. |

v0.101.5 was the first release after #2060 — and the first release with all 11
assets published since v0.94.0.

The blanket fix in #2060 lives at the bottom of the root `CMakeLists.txt` and
no longer requires per-target patching:

```cmake
if(UNIX AND NOT APPLE AND NOT ANDROID)
    include("${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/PulpLinkFontconfig.cmake")
    function(_pulp_collect_executables_recursive out_var dir)
        # walk BUILDSYSTEM_TARGETS + SUBDIRECTORIES recursively
        ...
    endfunction()
    _pulp_collect_executables_recursive(_all_executables "${CMAKE_SOURCE_DIR}")
    foreach(_exec ${_all_executables})
        pulp_link_fontconfig_after_skia(${_exec})
    endforeach()
endif()
```

### Plug-in modules

The pass above covers executables and any shared or module library defined in
the Pulp tree, and a plug-in built from an installed SDK with `pulp_add_plugin()`
already ends up with `libfontconfig` as a needed library. A MODULE library that
links the SDK's static `Pulp::view` / `Pulp::canvas` directly is a different
case: a module may leave symbols undefined, so the link succeeds with the `Fc*`
references from `libskia.a` unresolved and no `libfontconfig` in `ldd`. Such a
module loads only in a host that already has fontconfig.

The installed package config therefore calls `pulp_attach_fontconfig_to_canvas()`
(`PulpLinkFontconfig.cmake`) right after it attaches Skia to `Pulp::canvas`. That
appends `libfontconfig` to the canvas link interface under `--no-as-needed`, so
it follows the Skia archive and survives Ubuntu's default `--as-needed`.
`cmake-canvas-fontconfig-link` checks the resulting interface and that the
package config makes the call after Skia is attached. The
`no-unresolved-symbols-*` tests run `ldd -r` on built plug-in modules as a
regression guard (`PulpReloadHostFixture_CLAP` in the core test tree, the
PulpEffect modules when examples are built); the in-tree link already names
fontconfig, so they guard against a regression there and do not prove the
installed-SDK change. `no-unresolved-symbols-control` runs the same probe on a
module with a deliberate undefined symbol and must report it. SDK consumers need
`libfontconfig-dev` at build time and `libfontconfig1` at run time.

## When to update this doc

Update this doc whenever you change any of these files:

- `.github/workflows/auto-release.yml`
- `.github/workflows/release-cli.yml`
- `.github/workflows/sign-and-release.yml`
- `.github/workflows/release-reconcile.yml`
- `tools/scripts/release_reconcile.py`
- `tools/ci/release_step_timeouts.json` / `tools/scripts/release_step_timeouts.py`
  (the derived `timeout-minutes` of every release job and long step; see
  [release-watchdog.md](release-watchdog.md#a-hung-leg-fails-at-its-own-timeout-and-is-re-run-once))
- `.github/workflows/auto-release-watchdog.yml`
- `.github/workflows/release-cadence-check.yml`
- `tools/scripts/package_cli.py`
- `tools/scripts/compose_release_notes.py` — writes plain-language, high-level
  release notes for non-experts. It strips the `type(scope):` jargon and PR-number
  noise from each title, surfaces only the sections a reader cares about
  (**⚠️ Breaking changes** first, then **✨ New / 🐛 Fixed / ⚡ Faster**), and folds
  everything inside-baseball (refactors, docs, deps/CI/build/test chores, churn)
  into one collapsed **🔧 Under the hood** summary — coalescing runs of
  near-identical PRs into a single line. A `Release-Note:` commit trailer overrides
  a title with a human sentence when an author wants one. The `--tier` flag
  (default `auto`) weights the body by semver bump level: a **patch** release drops
  the "Under the hood" fold to stay light; **minor/major** keep the full body.

These files form the release pipeline. The `ci` skill (`.agents/skills/ci/SKILL.md`)
maps `.github/workflows/**` so the existing skill-sync check already requires `ci`
to be updated on workflow changes — when you do that, update this doc too.

SDK archives are created by `tools/scripts/archive_sdk.py` with every member and
the gzip header set to the commit timestamp from `SOURCE_DATE_EPOCH`. The release
job runs `tools/scripts/check_archive_mtimes.py` against that same bound, so a
future-dated member fails packaging before publication.

## Related docs

- [versioning.md](versioning.md) — how version bumps happen on the PR side (the inputs to `auto-release.yml`)
- [release-watchdog.md](release-watchdog.md) — what catches silent failures in this pipeline
- [Getting Started](getting-started.md): what end users see after a release ships
- `.agents/skills/ci/SKILL.md` — CI operations, including local validation via `shipyard pr`
- `.agents/skills/ship/SKILL.md` — what happens at publish time (signing, notarization, packaging)
