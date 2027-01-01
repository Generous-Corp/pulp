---
name: tart-ci
description: Stand up a fast, cached, isolated, disposable macOS CI lane on Tart — layered golden VM images, ephemeral per-job GitHub Actions runners, host-mounted caches, and a reusable per-repo vm-image manifest. Use when setting up VM-based CI for Pulp or generalizing it to another repo, building/refreshing golden images, wiring ephemeral runners, or debugging the VM lane.
requires:
  - tart            # brew install cirruslabs/cli/tart
  - sshpass         # brew install hudochenkov/sshpass/sshpass (first-boot key injection only)
  - gh              # authenticated; minting JIT runner configs needs repo admin
---

# Tart golden-VM CI lane

Run every macOS build/validation in a **throwaway VM cloned from a versioned golden image** so the host stays responsive and builds are reproducible. Generalizes to any repo via one `vm-image` manifest. Born from Pulp `planning/2026-06-01-macos-ci-isolation-plan.md`; the reusable macOS provider now lives in the sibling `/Volumes/Workshop/Code/tartci` repo. Pulp's `tools/ci/tart-runner.sh` / `tart-run-job.sh` scripts are the legacy/precursor shape and should stay as compatibility wrappers once the tartci lane graduates.

## Current Pulp gate truth (read before rollout history)

Pulp's production required macOS gate is the local M1/M3/M5 JIT fleet. Each
host's checked-in profile can serve both mutually exclusive event classes:
`pulp-build-pr-head` at derived lease priority 100 and
`pulp-build-merge-group` at derived priority 110. Profiles must not set one
fixed lease priority for both classes; doing so defeats merge-group priority
and can leave reserved gate cores idle. The older `pulp-gate-fast`, M1-only,
static-runner, and pilot-label passages below are rollout history, not the
current production selector.

A profile proves compatibility, not live participation. JIT runners register
only while serving a job, and organization visibility does not prove that the
Pulp repository can assign one. Establish current capacity from enabled and
healthy Pulp supervisors, queue age, repository-visible registration, exact
job-to-runner binding, derived lease priority, completion, and VM/JIT cleanup.
Re-check M1, M3, and M5 live; do not preserve a dated incident snapshot as
topology. `tools/scripts/runner_topology.json` plus
`runner_topology_check.py --mode=report` is the declarative routing truth.
When reviewed cross-repo evidence is available, pass TartCI source profiles,
installed-profile receipts, and the private desired-fleet manifest through the
checker's read-only `--fleet-profile`, `--fleet-receipt`, and
`--fleet-source-manifest` inputs. A source profile must use the current TartCI
fields (`assignment_mode = "event-class-v2"`, exact `[[lane.tier]]`
label/workflow/runner_group_id rows, and no fixed priority). This keeps private
Pulp labels and host declarations out of generic TartCI/Shipyard code.

## Why (the failure modes this fixes)
- **Build-dir churn → ODR heap corruption.** One `build/` reconfigured across branches/build-types mixes object layouts → `malloc: error for object 0x3f800000` (that's `1.0f` freed as a pointer) aborting in e.g. `Theme::~Theme`. Every job in a *pristine* clone makes this impossible.
- **Host-local validation is fragile + invasive.** Validating in the editing checkout inherits churn, pops GUI keychain dialogs, and competes for CPU. VMs are headless and disposable.
- **Spotlight/`fseventsd` storms** from build churn make the Mac unusable. VMs + `.metadata_never_index` keep the host calm.

## Core pieces (all in `tools/ci/`)
| Script | Role |
|---|---|
| `setup-ci-host.sh` | **One-command host onboarding** (opinionated): install tart/sshpass, set `~/VMs` (no FDA), acquire the golden (`--copy-from` or bake), install the launchd runner agent with a `--class` label. Mirrors `docs/guides/mac-ci-host-setup.md`. |
| `tart-provision.sh` | Build/refresh layered golden images; `verify`/`tag`/`resize`/`manifest` helpers. Subcommands: `base` → `apple-xcode` → `pulp` → `runner`. |
| `tart-runner.sh` | **Ephemeral per-job GitHub Actions runner.** Mints a JIT (single-job) runner config, clones the runner golden, boots with host ccache mounted, runs one job, destroys the VM. `--loop` boots a fresh VM only when there's queued work for `--workflow-name` / `PULP_RUNNER_WORKFLOW_NAME` (default `Build and Test`) AND a free VM slot (`running_macos_vms < cap`); `--once` for a pilot; `--cap N` overrides the per-host cap. Registers under a **static** name per (host, slot) — `pulp-<class>-<NN>`, derived from the `pulp-build-<class>` label (override with `--name` / `--name-prefix` / `--slot` or `PULP_RUNNER_NAME[_PREFIX]` / `PULP_RUNNER_SLOT`). `--print-name` echoes the derived name and exits (pure; no gh/tart — what `test_tart_runner.py` asserts). |
| `tart-run-job.sh` | **Direct** ephemeral build (no GitHub runner): clone golden → virtio-fs mount host caches → build+ctest in-guest → discard. Useful for Shipyard `backend` / manual builds. |
| `pulp-worktree.sh` | Per-branch worktrees + shared ccache (host-side dev isolation; complements the VM lane). |
| `.shipyard/vm-image.toml` | **The per-repo reuse unit** (see below). |

The direct Tart guest build must invoke `tools/ci/governed-build.sh` for its
`cmake --build` step. The guest may have a TartCI profile or may run standalone;
the governed wrapper selects the bounded lease/profile share or its tier-0
fallback in either case. Do not reintroduce a caller-owned `--parallel` value
in `tart-run-job.sh`. The wrapper now caps and rewrites such a flag to the
governed share, so it can no longer exceed the lease, but it still pins the
job below a resized VM's share and bypasses the same build policy used by the
local and Shipyard paths.

The reusable runner path is now the sibling `tartci` repo:
- `tartci serve macos --once|--loop --labels ...` owns ephemeral JIT runners.
- `tartci observe macos --json [--runner <name>]` ties GitHub job, local VM,
  guest process, ctest tail, and runner log together.
- `tartci doctor --reap --json` is the local cleanup/health digest.
- `TARTCI_RUNTIME_MEASURE=1 tartci serve ...` records per-job VM timings; use
  `tartci runtime recent|summary|export --repo Generous-Corp/pulp --json` and
  pipe exports into `shipyard metrics import tartci` for long-term agent
  baselines.
- `shipyard --json runner fleet-status --target macos` is the cross-host pool
  view for macOS VM slots and supervisor freshness.

## The vm-image manifest (the unit of reuse)
A new repo adds one `.shipyard/vm-image.toml` and the same `tart-provision.sh manifest <path>` bakes it — no hand-provisioning. Two strategies:
- `strategy = "bake"` — pre-bake a project image (fast clones for hot repos).
- `strategy = "configure-on-boot"` — clone the bare base + apply the manifest on boot (flexible/new repos).

Fields: `base`, `disk_gb`, `auto_login`, `[toolchain].xcode` (omit → no Xcode tier), `[toolchain].rust` + `.rust_targets` + `.rosetta` (Intel cross-build layer — omit → not installed), `[brew].packages`, `[pip].packages`, `[caches].ccache_max`, `[[mounts]]`. See `.shipyard/vm-image.toml` (Pulp: Xcode+Skia), `.shipyard/vm-image.intel.toml` (Intel cross-build layer), and `tools/ci/examples/vm-image.rust-repo.toml` (a light Rust profile, no Xcode — proves generalization).

**Pulp's `[toolchain]` fields and `[brew].packages` are generated, not hand-edited.** `tools/toolchain/manifest.toml` is the authority; `python3 tools/toolchain/generate.py` rewrites the owned keys in both vm-image files plus `.mise.toml`, `.mise.toolchain.toml` and `mise.toolchain.lock`, and the `toolchain-test_generate-selftest` drift test fails on any hand edit. The manifest's `[evidence]` table says per tool whether a pin is `observed` on the gate or a `target`: `tart-provision.sh` still installs the unversioned Homebrew `[brew].packages` and `rustup ... stable`, so the tiers alone do NOT produce the pinned versions; the pinned set is the mise layer below, which now refuses the golden unless `check_env.py --require-tools` passes inside it. The OS and Xcode are pinned at the tiers: `base` is the manifest's `macos_base` (by digest), Tier 0 and Tier 1 refuse a guest whose `sw_vers -buildVersion` is not `macos_build`, and Tier 1 copies the host's `/Applications/Xcode.app` (the default when its build is the pin) to the SAME path in the guest and refuses any other build, path or an unaccepted licence. Same Xcode at the same path is what lets hosts and VMs share one ccache. To learn what a golden really holds without booting it (gate hosts have no spare VM slot), attach its `disk.img` read-only and mount the Data volume with `/sbin/mount_apfs -o rdonly,nobrowse` (`diskutil mount readOnly` hangs on these images): read `Applications/Xcode.app/Contents/version.plist`, `opt/homebrew/Cellar/<formula>/`, and `Users/admin/.rustup/toolchains/*/lib/rustlib/multirust-channel-manifest.toml`, then unmount and `hdiutil detach`. The m3 golden of 2026-08-03 holds Xcode 26.5 (17F42), cmake 4.3.3, python 3.14.4, rustc 1.97.1, Homebrew node 26.0.0, Homebrew mise 2026.4.28, and no clang-format.

## Intel (x86_64) cross-build lane — no native Intel hardware needed
Pulp's required `darwin-x64` release leg **cross-compiles on Apple Silicon and
runs under Rosetta 2**. It routes through `PULP_RELEASE_MACOS_RUNS_ON_JSON`,
currently the base gate labels (served opportunistically by idle gate runners;
the dedicated `pulp-build-vm-release` pool is unused); the native Intel Mac Mini stays
in the separate advisory/nightly portability lane. The same cross-build recipe
is available interactively when you need an exact local proof.

- **Golden:** `pulp-intel-build:latest`, baked from `.shipyard/vm-image.intel.toml`. `base = pulp-build-runner:latest` (inherits Xcode + cmake/ninja + baked arm64 Skia) + the Intel layer (`[toolchain].rust` + `rust_targets=["x86_64-apple-darwin"]` + `rosetta`). Do NOT re-declare Xcode in the Intel manifest — it's inherited (re-declaring triggers a multi-hour Xcode re-provision).
  ```
  tools/ci/tart-provision.sh manifest .shipyard/vm-image.intel.toml
  tools/ci/tart-provision.sh tag pulp-intel-build pulp-intel-build
  ```
- **Use it:** `tools/ci/intel-vm-cross-build.sh [--ref <branch|tag|sha>] [--keep] [--full-build]` clones the golden → runs the cross-build recipe on a ref → asserts the fetched universal `libskia.a` has an x86_64 slice and the built binary is exact-thin x86_64 (`lipo -archs`) + a Rosetta `pulp help` run → discards the VM.
- **Cross-build Skia (baked into the recipe):** `setup.sh --ci` prefetches Skia and `fetch_skia_for_release.py`'s flatten step **won't clobber** it, so the recipe does `rm -rf external/skia-build/build` BETWEEN setup.sh and the `darwin-x64` fetch to get a fresh, receipt-bound generation. `darwin-x64` resolves the universal archive (gpu-runtime's renderer lock pins its Dawn), so the fetched `libskia.a` is fat and the check is for an x86_64 slice, not a thin file.
- **Replicate to another Mac host:** either copy the baked `pulp-intel-build` image (tart export/clone over the network) OR run the manifest on that host — it needs `pulp-build-runner:latest` present there first (it's the base). Same 2-VM/host kernel cap applies; route Intel builds off the required-gate runners.

## Pinned-toolchain layer (mise) — a candidate golden, never `:latest` by itself

`.shipyard/vm-image.mise.toml` bakes `pulp-build-runner-mise-candidate` on top
of `pulp-build-runner:latest` with `tools/ci/mise-golden-layer.sh`: the host's
pinned mise (sha256 checked on host AND guest), `MISE_ENV=toolchain mise
install --locked` from the committed lock, and the manifest's Rust installed
BY NAME with rustup self-update off. Its `[mise]` table is generated by
`tools/toolchain/generate.py`; never hand-edit it.

- Bake from a clean checkout of `main`: the layer refuses toolchain files that
  differ from `HEAD`, because the receipt records that commit.
- The receipt is the guest's own report
  (`~/.cache/pulp-ci/golden-receipts/<vm>-mise.json`): commit, lock and mise
  digests, `mise ls`, `rustup toolchain list`, Xcode, and the in-guest
  `check_env.py --fleet-path --require-tools` result (`toolchain_check`). The
  layer refuses the bake when that check finds any difference, Xcode included.
- The layer changes no PATH or runner setting. A lane uses these tools only
  when it opts in (`MISE_ENV=toolchain`, `mise exec`), so a candidate can sit
  next to `:latest` on a host without changing any job.
- `tart_image_prune.py` keeps every image a `.shipyard/vm-image*.toml` names,
  which includes the candidate once this manifest is on `main`.

## Verified base/runtime specifics (cirruslabs + Tart, 2026-06-01)
- Base image: `tools/toolchain/manifest.toml` `macos_base`, pinned by digest (never `:latest`). Xcode 27.2 needs macOS 26.6 or later (its `LSMinimumSystemVersion`); the pin is `cirruslabs/macos-golden-gate-base`, macOS 27.2 (26B123), the build every fleet host runs. The production golden of 2026-10-27 was still macOS 26.4, which cannot run Xcode 27.2, so moving Xcode means a full Tier 0 rebake, not a Tier 1 swap. Default creds `admin`/`admin`.
- The vanilla base **already** enables auto-login (kcpassword + `loginwindow autoLoginUser`) and Remote Login (sshd) — *verify*, don't recreate. Auto-login is REQUIRED for WindowServer/Metal.
- `tart set <vm> --disk-size N` only grows, only on a **stopped** VM; the bundled tart-guest-agent grows APFS on next boot.
- Prefer rsync'ing a **host-installed Xcode** into the golden over an in-guest `xcodes install` (interactive 2FA + multi-hour re-download). Remote rsync to `/Applications` needs `--rsync-path="sudo /opt/homebrew/bin/rsync"`.

## Caching strategy (the smart split)
- **Immutable, expensive-to-build deps → baked into the golden (CoW-shared, ~free per clone).** Skia + Dawn are prebuilt static libs (`libskia.a`, `libdawn_combined.a`, ~385 MB) baked at `~/pulp-skia-build`; `SKIA_DIR` points there. They are *never* recompiled.
- **Mutable, growing caches → host-mounted via virtio-fs.** ccache (warm across clones — measured cold→warm 0.6%→88%) and FetchContent sources. Keep `CCACHE_TEMPDIR` **in-guest** (cross-fs rename onto virtio-fs breaks ccache); `CCACHE_BASEDIR` normalizes paths; guest `admin` is uid 501 == host primary user so the shared ccache is writable both ways.

### The shared ccache directory is guest-writable: host ccache never reads its config
Every gate VM mounts `$PULP_CI_CACHE/ccache` (default `~/.cache/pulp-ci/ccache`)
read-write, and ccache reads `$CCACHE_DIR/ccache.conf` by default. A guest that
writes `prefix_command` (or any launcher key) there would have it run by the next
host build that uses that `CCACHE_DIR`. So host-side ccache sets
`CCACHE_CONFIGPATH` to a host-owned file beside the mount, never inside it:
`tools/ci/pulp-worktree.sh` exports `CCACHE_CONFIGPATH=$PULP_CI_CACHE/ccache-host.conf`
(override `PULP_HOST_CCACHE_CONFIG`; a path inside the mounted directory is
refused), writes its `max_size` there, and `tools/ci/tart-run-job.sh`'s host
stats read the same file. `tools/ci/test_pulp_worktree_cache_env.py` plants a
`prefix_command` in a shared `ccache.conf` and proves a host compile does not run
it (with a control proving the plant runs without the host config). Any new host
path that points `CCACHE_DIR` at a mounted directory needs the same setting.
Guest-written cache objects are still read by host builds; this closes command
execution through the config, not cache poisoning.

### ccache correctness on a shared, many-worktree cache — the #3504 combo
A host that runs 100+ worktrees off one `.git` against one shared ccache is **cold by construction** unless paths are normalized AND depend mode is off. Two failure modes to keep straight:
- **Cold cache, a perf loss:** no `base_dir` + `hash_dir=true` → every worktree keys on its own absolute path, so nothing hits. Fix: `base_dir=<common worktree parent>` + `hash_dir=false` so a hit compiled in one workspace serves another.
- **Corruption, a correctness scar — this is #3504:** depend mode via `CCACHE_DEPEND`/`depend_mode=true` with the default mtime compiler keying on a *shared* cache serves a stale/false-hit object that corrupts unrelated TUs — a pure function returns `""` and change-unrelated tests fail while clean local Debug+Release pass. Fix: **depend mode OFF** plus `compiler_check=content`. Direct mode stays on: fast and correct once depend is off.

These live in the versioned scripts so hosts converge, not just in one host's live config: `tools/ci/bootstrap-macos-host.sh` `tune_ccache()` writes them into the shared `$CCACHE_DIR/ccache.conf` (base_dir derived from the CI work root, never a hardcoded home), and `tools/ci/pulp-worktree.sh` `cache_env()` emits `CCACHE_NODEPEND=true` + `CCACHE_COMPILERCHECK=content` for the shipyard/worktree lane. `.github/workflows/build.yml` forces the same combo via job env for the GH-runner lane. Never turn depend mode back on for speed.

### Shared Skia cache publication

Host worktrees select an immutable Skia/Dawn cache generation beneath
`${PULP_SKIA_CACHE_ROOT:-$HOME/.cache/pulp/skia}`. The generation directory is
keyed by platform plus the manifest asset SHA-256; `SKIA_DIR` points at that
generation root, not its parent or nested `build/mac-gpu` directory. Never
rsync or symlink an arbitrary checkout's `external/skia-build` into the cache:
directory existence does not prove materialized LFS content, asset digest,
platform slice, or the complete Skia/Dawn library pair.

`setup.sh --ci` and `tools/ci/pulp-worktree.sh new` use the canonical
`fetch_skia_for_release.py` validator with a bounded cache-specific lock.
Simultaneous cold worktrees publish through private sibling staging directories;
a pin rotation creates a new generation while existing consumers retain their
old immutable path. Recovery switches are explicit:
`PULP_SKIA_CACHE_KEYING=0` and `PULP_WORKTREE_SKIP_SKIA_FETCH=1`; neither is a
fleet default.

## GPU works in the guest (no hybrid lane needed)
Apple Virtualization provides Metal in the guest **even with `--no-graphics`**. Verified: `pulp-screenshot --backend skia` renders a real Skia/Metal PNG, `nm pulp-ui-preview | grep MacGpuWindowHost` = present. So the full mac lane (build + GPU + tests) runs in-VM.

## Dependency updates → golden re-bake (don't get stuck on old deps)
Skia/Dawn are pinned in `tools/deps/manifest.json` (release-asset URL + sha256 per platform; `tools/scripts/fetch_skia_for_release.py` consumes it). Single source of truth = the manifest pin.
- When deps bump (new `danielraffel/skia-builder` release, e.g. `chrome/m149` → newer), the Dependency Update Workflow bumps the manifest pin.
- **Then re-bake the golden** so its baked Skia matches: re-run the `pulp`/`runner` tiers (they should fetch per the *current* pin, not a stale copy), tag a new `:<date>`, refresh `:latest`. Ephemeral jobs clone `:latest` → get the new Skia. Keep the last 1–2 dated goldens per tier; prune older.
- Tie golden re-bakes to dependency-bump PRs and toolchain bumps (Xcode). Pinning Xcode + Skia in-image keeps font/raster goldens reproducible.

## Concurrency & hosts
- **macOS caps 2 concurrent running VMs PER HOST** (kernel quota; booting a 3rd throws "number of VMs exceeds the system limit"). For ≥3 concurrent, **distribute runners across multiple Macs** (e.g. Mac Studio + MacBook Pro M5 → 2+2 = 4) — each runs `tart-runner.sh`; new hosts inherit the host-class label (`*-studio`, `*-m1`, `*-m5`) and cap=2. A dedicated Studio *can* raise the cap via the kernel-quota override (plan Appendix D; SIP off + dev kernel — last resort).
- A persistent operator VM (e.g. `pulp-vm`) on a host consumes 1 of its 2 slots.
- **Capacity-aware local queue draining is implemented and VM-slot-aware.** The current tartci/Shipyard path shares one rule: a host has free macOS capacity when `running_macos_vms < cap` (cap = 2/host), and only macOS/Darwin guests consume the `macos` VM slot. Linux Tart and Windows QEMU lanes use their own labels, supervisors, and caps; they do not reduce macOS free slots, though CPU/RAM can still need route weights or reservations.

- **Windows QEMU images require checked-in provenance before runner startup.** `tools/ci/qemu-runner-windows.sh` validates `.shipyard/vm-image.windows.toml` and its SHA-256-pinned base image, firmware, and vars template before minting a JIT runner. Keep the image copy-on-write and guest-local-cache policy intact; a missing or mismatched digest must fail closed.
- **Local-first policy:** Pulp's automatic macOS overflow is disabled with `PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON=local-only`. Do not point full-local saturation at GitHub-hosted `macos-15`; let jobs queue for the next local Mac slot. Hosted macOS is an explicit operator fallback for a local fleet outage/unhealthy fleet or a workflow that intentionally wants hosted coverage. Rollback for the old behavior: `gh variable set -R Generous-Corp/pulp PULP_OVERFLOW_BUILD_MACOS_RUNS_ON_JSON --body '["macos-15"]'`.
- **Production required macOS routing is event-class-aware.** `build.yml` adds
  `pulp-build-merge-group` for merge-queue work and `pulp-build-pr-head` for PR
  validation. M1, M3, and M5 have checked-in profiles compatible with both
  classes; that configured topology is not proof that a host currently serves
  either class. Only enabled, healthy Pulp gate supervisors provide live
  capacity, and M1 deliberately waits 10 minutes before taking Pulp work.
  Healthy idle JIT capacity has no registered runner, so prove participation
  from supervisor state, queue age, and exact job-to-runner assignment rather
  than a profile or static runner row. At the 2026-08-30 incident boundary M1
  and M5 participate while M3's two compatible profiles remain intentionally
  disabled pending the admission-fix canary; re-check instead of treating that
  snapshot as durable topology.

## Linux + Windows pool runners (join the Actions pool like macOS)

Each platform serves the GitHub Actions pool via its own ephemeral per-job
runner supervisor — the analog of `tart-runner.sh` for macOS:

| Supervisor | VM | Golden | Labels (pilot) | LaunchAgent |
|---|---|---|---|---|
| `tools/ci/tart-runner.sh` | Tart macOS | `pulp-build-runner` | `…,pulp-build` | `com.danielraffel.pulp.tart-runner` |
| `tools/ci/tart-runner.sh --workflow-name Coverage` | Tart macOS | `pulp-build-runner` | `…,pulp-coverage-vm-macos` | `com.danielraffel.pulp.tart-runner-coverage-macos` |
| `tools/ci/tart-runner-linux.sh` | Tart Linux | `pulp-linux-build` | `…,Linux,ARM64,pulp-build-linux,pulp-host-<tag>` | `com.danielraffel.pulp.tart-runner-linux` |
| `tools/ci/qemu-runner-windows.sh` | QEMU Windows | `pulp-windows-build-*.qcow2` | `…,Windows,ARM64,pulp-build-windows,pulp-host-<tag>` | `com.danielraffel.pulp.qemu-runner-windows` |

All three: mint a JIT (single-job) runner config → boot a throwaway clone
(Tart CoW for Linux, qcow2 overlay on a dynamic SSH port for Windows) → run the
baked `~/actions-runner` agent once → discard. The goldens carry the
`actions-runner-{linux-arm64,win-arm64}` agent (Windows install-if-missing if a
golden predates the bake). `--loop` only boots when there's queued
`Build and Test` work. The macOS coverage lane is the exception: it runs the
same Tart supervisor with `--workflow-name Coverage` and a dedicated
`pulp-coverage-vm-macos` label. Keep `--queue-match-labels` enabled for this
lane so hosted Coverage jobs do not boot a local VM that cannot claim them.

Coverage/sanitizer/release lanes must never reuse the warm macOS gate labels or
the shared `pulp-build-vm` build-pilot label. Coverage routing belongs in
`PULP_COVERAGE_MACOS_RUNS_ON_JSON` or a one-off `macos_runner_selector_json`
dispatch, with a dedicated ephemeral label such as `pulp-coverage-vm-macos`.

**Per-platform opt-in/out** is the Shipyard macOS GUI's "Serve CI builds from
this Mac" switch: each lane is a `CIServingLane` toggled by `launchctl
load/unload` of its LaunchAgent (the labels above). Install a lane on a host by
sed-templating its `tools/launchd/*.plist.template` into `~/Library/LaunchAgents`
(replace `$PULP_REPO`, `$HOME`, `$TART_HOME`/`$TARTCI_GOLDENS`, and — for the
Linux/Windows lanes — `$PULP_HOST_TAG`; launchd doesn't expand shell vars).
Pulp CI routes to these via `build.yml`'s opt-in
`PULP_LOCAL_{LINUX,WINDOWS}_RUNS_ON_JSON` repo vars (default off → github-hosted).

**The Linux/Windows lanes MUST declare which machine they are.** Every declared
Linux and Windows lane pins a host (`pulp-host-macstudio` / `pulp-host-m5`), and
GitHub selects a runner only when it carries EVERY requested label — so a
supervisor that registers without one produces a runner that is **online, idle,
and selectable by nothing**, while jobs queue against the lane it cannot serve.
Nothing reports an error: not the agent, not the job, not the API, and the
operator reads free capacity that does not exist. (Observed with 3 free Linux
runners and 8 queued Linux jobs.) So the supervisors **refuse to register**
unless a host label can be resolved — `--host-tag` / `PULP_RUNNER_HOST_TAG`, or
a `shipyard runner tag` that exactly names a declared label. Two neighbouring
vocabularies make the exact-match rule load-bearing: `shipyard runner tag`
answers **`studio`** on the Mac Studio (it names runners, `<repo>-studio-NN`)
whereas the routing label is **`pulp-host-macstudio`**; they agree on `m1`/`m5`
and disagree there, and no `studio` → `macstudio` mapping is stated anywhere, so
none is assumed. The declared tags come from `tools/scripts/runner_topology.json`
(the same contract the live-fleet checker reconciles against) via
`tools/scripts/runner_labels.py`; adding a machine is a lane edit, never a second
table. `test_runner_topology_check.py` pins it end to end — bare defaults must
die before minting a JIT config, since minting is the irreversible step that puts
a phantom runner in the fleet.

**Hard-won Windows-runner gotchas:**
- The multi-KB JIT blob must NEVER ride a command line — through the
  ssh→cmd.exe→powershell chain it blows cmd's 8191-char limit ("The command line
  is too long"), whether passed as a `run.cmd --jitconfig` arg OR embedded in a
  `powershell -EncodedCommand`. Stream it into a file via **ssh stdin**, then run
  `Runner.Listener.exe run --jitconfig (Get-Content jit.cfg)`.
- A golden may cache the Actions runner binaries, but it must not reuse a stale
  registration. Scrub `C:\actions-runner\.runner`, `.credentials`,
  `.credentials_rsaparams`, `.env`, `.path`, and `jit.cfg` before every JIT run;
  otherwise the guest can connect to GitHub and then fail with "runner
  registration has been deleted" before claiming the queued job.
- `git reset --hard` (+ `core.autocrlf false`) for checkout — the golden's tree
  carries autocrlf churn that aborts a plain `git checkout`.

## Shipping FROM a VM-only runner host
A VM-only host (no host-side cmake/Xcode/Skia — builds only ever run *inside*
the VMs) can serve the pool fine, but `shipyard pr` initiated **on** it needs
care: the default `[targets.mac]` is `backend = "local"` (build on the host) and
fails there ("cmake/git-lfs not found"). Don't reach for `backend = "ssh"` to a
build box either — `auval` (AU validation) needs a real login/audio session to
register the component, so it fails "didn't find the component" over a headless
`ssh host cmd` (compile + the rest of ctest pass; only the auval tests fail).
The lane where auval works is one *with* a session: the self-hosted pool's
**auto-login VMs** (`auto_login = true` in the manifest — this is why) or a
cloud macOS runner. So on a VM-only host set, in gitignored `.shipyard.local`:
```toml
[targets.mac]
backend  = "cloud"
workflow = "build"   # dispatch build.yml; resolve-provider routes mac local-first
platform = "macos-arm64"
```
`shipyard pr` then dispatches `build.yml`; its `resolve-provider` sends the mac
leg to the self-hosted pool's auto-login VM (auval green), with cloud overflow.
Flip a lane mid-flight with `shipyard cloud retarget --target mac --provider <p>`.
(SSH build hosts that you *do* want to drive headless need brew on the non-login
PATH — `eval "$(brew shellenv)"` in `~/.zshenv`, not just `~/.zprofile` — or
`ssh host cmd` won't find cmake.)

## Diagnosing a red macOS leg (read the runner's LOCAL logs — `gh` is opaque)

On a self-hosted macOS runner, `gh run view --log` / `--job` returns **nothing
useful** for the build/test step — only "Process completed with exit code N"
(exit 8 = ctest had test failures), and check-run annotations are empty too. You
**cannot** tell which test failed from GitHub's API. But the runner persists
everything locally, so **if you're on the runner host** (true for Pulp's Mac
Studio — the deps here are the self-hosted Tart/Shipyard pool), read it directly:

1. **Find the work dir** from the runner config — it is NOT `~/actions-runner-*/_work`:
   ```bash
   # workFolder is custom on Pulp's runners:
   grep workFolder ~/actions-runner-pulp-studio-01/.runner
   #   → "/Volumes/Workshop/ci/pulp/work/pulp-studio-01"
   ```
2. **Read ctest's own result logs** in the persisted build dir (`clean:false` on
   self-hosted keeps `build-<key>` warm across runs; `build-macos` is the macOS
   leg). These are the authoritative source for *which* test failed and *why*:
   ```bash
   WS=/Volumes/Workshop/ci/pulp/work/pulp-studio-01/pulp/pulp   # <workFolder>/<repo>/<repo>
   cat "$WS/build-macos/Testing/Temporary/LastTestsFailed.log"  # failed test names (+ ctest index)
   grep -aA25 '<test name>' "$WS/build-macos/Testing/Temporary/LastTest.log"  # the failing REQUIRE + expansion
   ```
   `LastTestsFailed.log` lines look like `7675:pulp-import-design reports help…`;
   `LastTest.log` has the full Catch2 output (`file:line: FAILED:` + `with
   expansion:`). Check all three runners (`pulp-studio-01/02/03`) — the leg runs
   on whichever was free; the freshest `LastTestsFailed.log` mtime is the run.
3. The **step command/env** (not its output) lives in
   `~/actions-runner-<name>/_diag/Worker_*.log` (most-recent file = most-recent
   job; match by the commit SHA, which the checkout echoes). Read step *output*
   from the ctest logs in (2), not from the Worker log.

A "red macOS leg with exit code 8" on a change that can't plausibly affect macOS
is usually a **pre-existing failure on `main`** that the (flaky/overflowing) gate
let slip — e.g. a stale exact-match CLI assertion. Read the ctest log, fix the
real failing test, don't chase your own diff. (Found 2026-06-03: #3386's
`--emit swiftui` broke two `test_import_design_tool.cpp` exact-match asserts on
main, reddening every PR's macOS gate.)

## Diagnosing a queued macOS job that never starts (the fleet looks "ready")

An empty `GET repos/<o>/<r>/actions/runners` proves nothing: gate runners are
just-in-time, minted per job, so none are registered between jobs. And
`tartci pool status` reporting `fleet ready: yes` / `5/5` only means the lane
supervisors are alive, not that they can clone. Read the lane's own record on
each host instead:

1. **Lane log** — `~/Library/Logs/tartci/macos-fleet-pulp-gate*.log`. A healthy
   lane with demand prints `queued=N … → booting ephemeral VM` and then
   `vm … up at <ip> — launching JIT runner`. If it sees `queued=N` but every
   cycle ends in `Shipyard admission failed before clone`, `VM DHCP … breaker
   open`, `SCAN BLIND`, or a lease refusal, that line names the blocker.
2. **Admission verdict** — `~/.tartci/state/macos-fleet/<lane>/*.admission-precheck.json`
   holds Shipyard's last verdict (`verdict`, `reason`, plus the error text
   when admission failed). Check `observed_at` first: the file is rewritten
   only when Shipyard produces output, so a silent crash leaves an old verdict
   behind. Reproduce it by hand with the lane's environment so `ghapp` resolves
   the same repository the lane uses:
   ```bash
   SHIPYARD_GH_APP_REPO=Generous-Corp/pulp GH_REPO=Generous-Corp/pulp \
     shipyard runner admission-clean --repo Generous-Corp/pulp --base main \
     --labels self-hosted,macOS,ARM64,pulp-build,pulp-build-vm,pulp-build-pr-head --json
   ```
3. **DHCP breaker** — `tartci vm-dhcp status`. `cause=probe_unreported` with
   `failed_probes=0` means the granted probe never cloned a VM (it bailed
   earlier, usually at admission), not that VMs lost DHCP; fix the earlier
   blocker, then `tartci vm-dhcp probe-now` on each host instead of waiting
   for the 300 s probe cadence.

On 2026-10-12 every host showed `fleet ready: yes` while no VM could clone for
about three hours: a Shipyard release asked GitHub for a bulk open-PR list with
a nested `commits{authors}` connection (about 1,000,000 nodes, over the
500,000 limit), so every admission check failed, and the DHCP breaker then
blamed DHCP. The lane log and admission JSON named the cause in one read.

## Rollout: pilot → graduate
1. **Additive pilot (safe):** run `tartci serve macos --once` with a **non-required** label (`pulp-build-vm`). Trigger a real job without touching required routing: `gh workflow run build.yml -f macos_runner_selector_json='["self-hosted","pulp-build-vm"]'`. Confirm green.
2. **Required-label prevalidation (safe):** run a one-shot VM with `pulp-build` **plus a unique proof label**, then dispatch `Build and Test` with `macos_runner_selector_json` requiring both labels. This proves a VM can satisfy the required label while bare-metal `pulp-build` remains online. Verified 2026-06-10: run `27250564395`, runner `tartci-phase6-pulp-build-proof-r2-20260610`, `macOS (ARM64) [operator]` success, `macos` alias success, VM/JIT runner cleaned up. Cancel unrelated Linux/Windows legs after `macos` is green.
3. **Graduated production default route:** the configured M1/M3/M5 VM
   supervisor profiles share the base
   `self-hosted,macOS,ARM64,pulp-build,pulp-build-vm` labels and select one
   mutually exclusive event-class label per job. Merge groups receive priority
   `110`; PR heads receive priority `100`. This keeps merge-queue work ahead
   without reserving a permanently static VM slot. Treat a host as live only
   after its matching supervisors and a current assignment or service receipt
   prove participation.
   The following June runs prove the underlying ephemeral base pool; they
   predate event-class V2 and are not V2 assignment receipts:
   - run `27251134234`: default dispatch, no selector override, `pulp-vm-01`, `macOS (ARM64) [local]` success, `macos` alias success; hosted leftovers canceled after `macos` went green.
   - run `27251378268`: real PR, secondary-host `pulp-vm-m5-pilot-01`, `macOS (ARM64) [local]` success, `macos` alias success.
   - run `27251442228`: real PR, controller `pulp-vm-01`, `macOS (ARM64) [local]` success, `macos` alias success.
4. **Historical rollback:** the former bare-metal selector and launchd commands
   are intentionally not preserved here; copying them would bypass the current
   event-class contract. If rollback is required, derive the reviewed selector
   from `tools/scripts/runner_topology.json`, preserve both event classes and
   their repository-scoped registration authority, and change one idle host at
   a time with a proven assignment receipt.

## Rolling a CI-path tool to the fleet (Shipyard, tartci, the ghapp wrapper)

Never update every host at once. Update ONE host, run the lane-path check above
(admission must return `admit` or `defer`, never an observation error), confirm
a gate VM clones there, then update the rest. A version check is not a
functional check. Emergency rollback: `shipyard update --to vX.Y.Z` on each host
works even when `shipyard runner fleet-update` refuses. A rollback does not
hold on its own: tartci's tool-freshness watchdog sees the host as behind and
reinstalls the newest soaked release (the bad one) within hours. On every
rolled-back host, also set `auto_apply = false` under `[tools.shipyard]` in
`~/.config/tartci/tool-freshness.toml`, and remove it once a fixed release
ships. An unaccepted Xcode license turns `/usr/bin/python3` and `/usr/bin/git` <!-- toolchain-guard: skip describes the macOS system shim, not a command to run -->
into shims that exit 69, which breaks `fleet-update` and several tartci
commands until someone runs `sudo xcodebuild -license accept` on that host.

## Gotchas (hard-won)
- **Dynamic event classes require dynamic registration authority, not just
  dynamic labels.** The 2026-08-30 M1/M5 incident produced exact-label
  `pulp-build-pr-head` runners that were online and idle in the organization
  inventory but invisible to Pulp's repository runner endpoint, so GitHub could
  never assign the queued PR jobs. The fleet-wide contract is
  `pulp-build-merge-group|1` and `pulp-build-pr-head|1`, both repository-scoped,
  rendered through
  `TARTCI_RUNNER_WORKFLOW_TIER_GROUPS` for M1, M3, and M5. Do not infer usable
  capacity from an organization row. A PR-head proof requires the runner in the
  repository endpoint, `online` then `busy`, an exact job-to-runner binding, job
  completion, and ephemeral reclamation. TartCI must fail closed before JIT
  minting when an organization group's repository access cannot be proven; a
  401/403/404 records a contract-keyed denial so the loop does not keep booting
  VMs. Roll profiles out only through `tartci pool off` ->
  `tartci fleet-macos install ... --apply` -> receipt verification ->
  `tartci pool on`, one idle host at a time. Preserve active jobs and the M1
  delayed-fallback policy.
- **A held lease must keep beating, and the refresher is harder to write than it looks.** tartci stamps a heartbeat at `leases acquire` and marks the lease stale once it ages past `TARTCI_LEASE_STALE_SECS` (default **300s**). Any build longer than that reads as `stale_heartbeat_live_owner` in `tartci status` while its owner PID and whole descendant tree are healthy — telemetry that invites a controller or an operator to preempt a working build. `tools/ci/governed-build.sh` refreshes every 60s via `tartci leases heartbeat --id`, stops refreshing *before* releasing, and watches the parent PID so a SIGKILLed build cannot leave a keepalive refreshing a lease nobody owns. Two bash traps bit this in review, and both are invisible until you run it:
  1. `while sleep N; do …` **cannot be stopped promptly** — bash defers a trapped signal until the current *foreground* command returns, so the refresher ignores its own SIGTERM until the interval elapses and adds up to a full interval to every build's exit. Background the `sleep` and `wait` on it; `wait` is signal-interruptible.
  2. A background child **inherits the caller's stdout**, and a caller that runs the wrapper inside a command substitution blocks until every holder of that pipe closes it. An un-redirected refresher makes `out="$(governed-build.sh …)"` hang for a full interval after the build finished. Detach the refresher's fds at spawn.

  Tests: `test/test_governed_build.sh` (ctest `governed-build-wrapper`) — the granted-lease case is timed at the default interval specifically to catch trap 1.
- **NEVER run signing/keychain tests on a non-VM host.** `check_notarization`/codesign tests call `security`/`codesign`/`notarytool`, which on an interactive host pop GUI keychain dialogs and can disrupt the default keychain. Run them **only in the disposable VM**. Never click "Reset To Defaults" on a keychain prompt on a real Mac; never wipe a host keychain.
- **Gatekeeper disabled in the CI base:** the cirruslabs base ships `spctl --master-disable`, so `spctl --assess` returns 0 for *any* path (even nonexistent). `check_notarization` was hardened with an `fs::exists` short-circuit so it's correct in both environments (see the `ship` skill).
- **Clean the build dir on build-type flips.** Shipyard `backend=local` reconfiguring Debug over a Release `build/` reproduces the ODR churn → false test failures. `rm -rf build` first, or (better) validate in the VM, not the editing checkout.
- **An unset `TART_HOME` is a hard error, by design — do not "fix" it with a default.** Every VM tool resolves the store through `tools/ci/lib/tart-home.sh`: `TART_HOME` from the env, else `vm_home` from `tartci host-profile --json`, else it dies naming the fix. It refuses to guess because a wrong store is **silent**: `tart list` against a path with no VMs is an empty list, not an error. That is how the stray-VM reaper spent its life defaulting to `$HOME/VMs` on a host whose store was elsewhere — inspecting an empty universe, reaping nothing, and exiting 0 reporting success. If a launchd agent dies with the TART_HOME error, the plist is missing its `<key>TART_HOME</key>` (launchd does not read your shell profile), or its `$TART_HOME` placeholder was never substituted. Tests: `tools/scripts/test_tart_home_resolution.py`.
- **A default-store inventory is not an idle-boundary receipt.** If `tart list`
  reports zero running guests while `tart run` processes or guest setup are
  present, treat the state as unknown/fail-closed. Resolve the exact
  receipt-bound profile and its `tart_home`, query that store, and corroborate
  with process state. Pulp can detect profile/receipt/source-manifest drift from
  fixtures; TartCI must own the live bound-store plus active-process check.
- **Disk: sparse + CoW.** Each `disk.img` is a sparse 150 GB file (~45 GB real); `du`/Finder show apparent size (N×150 GB) but `df` shows the truth (CoW clones share blocks — e.g. 13 VMs ≈ 313 GB real). Don't panic at apparent size; prune redundant bare working VMs (tags retain shared blocks).
- **First key injection needs `sshpass`** (password auth once); afterward everything uses the injected `id_ed25519`. `tart ip` can take ~10–120 s after boot — poll, don't fixed-sleep.
- **A missing `--dir` mount target reads as a fake "no IP".** `tart-runner.sh` boots each VM with `--dir="ccache:$PULP_CI_CACHE/ccache"` (default `$HOME/.cache/pulp-ci/ccache`). If that host dir doesn't exist — the common case on a **fresh CI host** — `tart run` exits *immediately* with `VZErrorDomain Code=2 "directory sharing device configuration is invalid"`, so the VM never boots and the runner times out 120 s later reporting **"no IP"** — pointing you at networking when the real cause is a missing directory. `setup-ci-host.sh` now pre-creates it and `tart-runner.sh` both `mkdir -p`s it and prints the `tart run` boot log on failure. If you ever see "no IP", read the boot log it now emits before suspecting vmnet/DHCP. (Diagnosed on the secondary M-series host bring-up, 2026-06-01: a no-`--dir` boot got an IP in 0 s while a `--dir`-to-missing-path boot died instantly — the mount, not the network.)
- **Use shipyard (its own higher-quota auth) over raw `gh`** for GitHub ops to avoid rate limits; `gh`'s token lives in the login keychain (or `~/.config/gh/hosts.yml` with config storage).
- **Persistent runner via launchd: Full Disk Access + absolute paths.** Run the supervisor as a LaunchAgent (`tools/launchd/pulp-tart-runner.plist.template`) so it survives reboot. Two traps: (1) launchd does NOT expand `$HOME`/`$PULP_REPO` in plist values — the install `sed` must write absolute paths (a literal `$HOME` log path → exit 78); (2) a LaunchAgent can't read a `/Volumes` external VM store without **Full Disk Access** (exit 126 "Operation not permitted") — grant it in System Settings → Privacy & Security → Full Disk Access. The interactive shell has this access; the agent does not.
- **Every per-job step in a `set -euo pipefail` supervisor must clean up on its own failure.** The runner supervisors (`tools/ci/qemu-runner-windows.sh`, `tart-runner-linux.sh`) boot a VM/overlay, then run several SSH/QEMU steps. Any *unguarded* command that can fail (a dropped SSH, a PowerShell error streaming the JIT blob to a file) will abort the whole script under `set -e` **before** the trailing `kill "$qpid"; rm -rf "$jobdir"` cleanup — leaking a live QEMU process + overlay dir that a launchd `--loop` runner then trips over on KeepAlive restart. Mirror the surrounding steps: append `|| { note …; kill "$qpid" 2>/dev/null||true; rm -rf "$jobdir"; return 1; }` to each fallible per-job command, including pipelines (the JIT-config stdin→file upload was the one that slipped through). Caught by Codex review on tartci#10, fixed in both the tartci port and this original.
- **`die` (which `exit`s) must never be reachable from a per-iteration path — `|| true` cannot catch an `exit`.** All three supervisors (`tart-runner.sh`, `tart-runner-linux.sh`, `qemu-runner-windows.sh`) define `die(){ …; exit 1; }` for fatal preconditions. `exit` inside a *function* terminates the whole script, so a `die` reached from `run_one` (JIT mint failure, "no IP after 120s") killed the entire supervisor even though the loop called it as `run_one "$i" || true` — `||` guards a non-zero *return*, not an `exit`. One transient blip (a `gh` token hiccup, one slow VM boot) therefore took the runner down until launchd KeepAlive noticed, and repeated fast deaths hit launchd's **respawn throttle**, turning a seconds-long outage into a long one. The rule: `die` only for preconditions checked **before** the loop starts (missing `tart`/`gh`/golden, bad args); every failure inside `run_one` uses `soft_fail` (same red line, `return 1`) so the loop counts the failure, backs off (`backoff_secs`: POLL, 2×, 4×… capped at `PULP_VM_BACKOFF_MAX`, default 300s), and keeps serving. Related trap: because the loop invokes `run_one` in a `||`/`if` context, `set -e` is suppressed for its **whole body** — so `tart clone` / `qemu-img create` need *explicit* `|| { soft_fail …; return 1; }`, or a failure silently falls through instead of aborting. `test_tart_runner.py` pins this behaviorally by driving the real loop against stub `gh`/`tart` binaries and asserting it reaches iteration 2, plus a structural guard that no `die` reappears in any `run_one`.

- **A `--loop` supervisor must tear down its in-flight VM on SIGTERM, not only after each job.** Per-job cleanup runs when the agent exits normally, but `launchctl unload` (the Shipyard GUI "Serve CI builds from this Mac" toggle OFF) sends **SIGTERM** mid-job or mid-wait — and a warm JIT runner can sit with a VM up for hours waiting for a job. Without a trap, stopping reclaims RAM (launchd kills the `tart run` child) but orphans a **stopped CoW clone** on disk and leaves the runner **registered-but-offline** on GitHub. Track the live VM at script scope (`CURRENT_VM`/`CURRENT_RPID`) and `trap 'discard_current_vm; trap - EXIT; exit 143' INT TERM` + `trap discard_current_vm EXIT`, clearing the vars in each normal teardown path so the EXIT trap no-ops. **The teardown must be FAST** — launchd SIGKILLs the supervisor shortly after SIGTERM, so a graceful `tart stop` + `sleep` can be cut short and leave a *stopped* clone behind (RAM freed, but `tart delete` never runs — observed live on the M5). Hard-`kill -9` the `tart run` host PID (ends the VM at once), then `tart delete` immediately — no `sleep`. `tart-runner.sh` does this; mirror it in the Linux/Windows pool runners when they grow a GUI toggle.

- **Runner names are STATIC per (host, slot) — reclaim before reuse.** The supervisor registers as `pulp-<class>-<NN>` (e.g. `pulp-m5-01`), not the old `ephr-<pid>-<counter>` churn, so the same physical Mac is recognizable in the Settings → Actions → Runners list and matches the bare-metal `pulp-studio-01` convention. A static name is only reusable if you clear the prior identity first: a SIGKILL'd supervisor / errored job / crashed clone can leave a stale GitHub registration (shows **Offline**) *and/or* a stopped Tart clone of the same name — and `generate-jitconfig` rejects a duplicate name while `tart clone` rejects an existing VM. `reclaim_runner_name` (runs before every mint) deletes both, best-effort — the JIT-lane equivalent of bare-metal `config.sh --replace`. The class comes from the `pulp-build-<class>` label `setup-ci-host.sh --class <name>` writes into the plist, so no plist edit is needed for the name. **Two supervisors on one host** (to use the 2-VM cap) must run with **distinct `--slot`** (→ `-01`/`-02`) or their static names collide. Seeing a lone **Offline** `pulp-<class>-NN` row alongside an Idle one is normal — it's a leftover the next reclaim clears.

- **Coverage VM lane: three things the build lane didn't need.** (1) **The label-matched queue scan must cover `in_progress` runs, not just `queued`.** A Coverage (or Release CLI) run flips to `in_progress` the moment its GitHub-hosted resolver/classify job starts — *before* the self-hosted macOS leg is even queued — so a queued-only run scan sees `q=0` forever and the VM never boots. `tart-runner.sh queued_work` and the tartci macOS provider both iterate `for st in queued in_progress`. (2) **Run the coverage agent from `$HOME` like the build runner** (`~/.local/bin/tartci serve macos --loop`, `TART_HOME=$HOME/VMs`), NOT a repo checkout on `/Volumes` — the FDA/`Operation not permitted` trap above bites the coverage agent too, and the `$HOME` layout sidesteps it entirely instead of needing Full Disk Access. (3) **Cap the coverage supervisor at 1** (`TARTCI_MACOS_VM_CAP=1`): label isolation (`pulp-coverage-vm-macos`, never `pulp-build`/`pulp-build-vm`) keeps the *jobs* off the gate, but coverage VMs still share host slots, so the cap is what stops an advisory coverage run from occupying every slot and stalling the required `macos` gate. Routing var: `PULP_COVERAGE_MACOS_RUNS_ON_JSON`.

- **Cap=1 is necessary but NOT sufficient — a long secondary VM still throttles the gate. Use the priority-aware idle gate.** The coverage lane above was **backed out 2026-06-16**: with shared `TART_HOME` and cap=1 it booted whenever the host was idle, then *held* one of the two macOS slots for ~1h, so a required-gate burst (which wants both slots) ran at half throughput and ultimately wedged the gate (launchctl exit 126). cap=1 stops "occupy *every* slot" but not "hold the slot the gate needs." The fix is the tartci provider's opt-in **idle gate**: set `TARTCI_YIELD_TO_WORKFLOW_NAME=Build and Test` and include both event classes in `TARTCI_YIELD_TO_LABELS`. For Pulp's advisory TSan lane that selector is `self-hosted,macOS,ARM64,pulp-build,pulp-build-vm,pulp-build-merge-group,pulp-build-pr-head`. The idle gate is admission-only, so ignoring PR-head demand could let TSan occupy the last free slot just before merge-group work arrives; yielding to both preserves strict queue capacity. Base gate labels alone match neither event-class-v2 job because each requests an additional class label, silently disabling the yield. `priority_demand()` lives in `providers/tart-macos/runner.sh`; preview with `serve macos --print-priority-demand`, and keep its behavioral regression in `tartci/scripts/test_idle_gate.py`. **Keep the secondary lane on the SAME `TART_HOME` as the gate** so `running_macos_vms` stays a true host-wide 2-guest semaphore — a *separate* store hides the secondary VM from the gate's count and lets total guests hit 3 → the 3rd `tart run` fails on Apple's host-wide cap (and duplicates the ~150GB golden). The same idle gate is how to re-enable coverage safely.

- **Never pipe tartci's answer into a reader that stops early.** Under `set -o pipefail`, `printf '%s' "$out" | grep -q …` and `printf '%s\n' "$profile" | awk '…{print; exit}'` can fail even when they match. The reader exits at its match, and a writer still writing (a long answer, or bash splitting `%s\n` into two writes) dies of SIGPIPE, which makes the pipeline's status 141. In an `if` or `|| return 1` that reads a granted lease as a denial. In `jobs="$(…)"` under `set -e` it ends `governed-build.sh` with exit 141 before the build starts, which is what governed-build-selftest did on the Linux ARM64 leg of cross-platform-check run 37289570021. Read tartci output with a here-string (`grep -q PAT <<<"$out"`, `awk … <<<"$profile"`), so there is no writer to kill, and follow `grep -o` with `sed -n 1p` rather than `head -n 1`. The stub's `STUB_PAD_BYTES` pads every answer with a long trailing line, so `tools/ci/test_governed_build.py` reproduces the failure on demand.
- **A small `-j` inside a gate VM is the lease, not a broken governor.** A guest has no `tartci host-profile`, so `governed-build.sh` logs `no tartci host profile` and uses tier-0. tartci sizes the clone's RAM as `(C-1) * 1536 * 4/3` MB (floor 8192, ceiling 16384) — the exact inverse of tier-0 — so the guest lands on `-j(C-1)` unless the floor or ceiling moved it. Measured 2026-09-23: m1 lease `cores=3 mem_mb=8192` → `-j3` (cores bind), m5 `cores=6 mem_mb=10240` → `-j5` (memory), Studio 12 vCPU/16384 → `-j8` (memory ceiling). The log line now names the axis that bound it, and a guest may read the lease from `TARTCI_GUEST_CORES`/`TARTCI_GUEST_MEM_MB` in the runner `.env`, which only ever NARROWS the visible hardware. A faster gate on m1/m5 therefore needs a larger lease (`vm_pool_cores`, `TARTCI_VM_LEASE_MAX_MEM_MB`) — a host capacity decision — never a wider in-guest `-j`, which would just swap. The non-Windows ctest `-j` in `build.yml` follows a declared `TARTCI_GUEST_CORES` (narrowed to visible cores, capped at 8) instead of a literal `-j8` that ran 8 tests on a 3-vCPU guest; with no declaration it stays `-j8`, so the change rolls out host by host as each host's tartci starts declaring.
- **A lease DENIAL is a capacity report — never answer it with a host-derived bound.** `tools/ci/governed-build.sh` wraps Shipyard's `local` mac backend (the one path that does NOT go through the `pulp` CLI, so the CLI's lease integration never sees it). It sizes a lease from `tartci host-profile`'s `PULP_BUILD_JOBS`; when that is refused, the only safe responses are a **smaller lease sized from `tartci leases status --json` → `capacity.non_gate_available_cores`**, or leaseless at a conservative floor (`PULP_GOVERNED_BUILD_MIN_JOBS`, default 2). It originally fell back to the **tier-0** bound, `min(cores, RAM_budget/1.5 GiB)` — which reads conservative but is not: on a big-RAM host the memory axis never binds and tier-0 degrades to the **full core count**, so a refusal was answered by running *wider* than the request that had just been denied. Observed on the 28-core/96 GB Studio while it served the required `macos` gate: profile asked 12, store reported **6** free (limit 12, a Tart VM holding 6), denial → **leaseless `-j28`**, host load 50 → 68 in ~90 s. Two shell traps make this easy to re-break under `set -euo pipefail`: a bare `[ a -lt b ] && x=…` whose test is *false* returns non-zero and **kills the script**, and `v="$(f)"` propagates `f`'s failure the same way — so any capacity probe must `return 0` and the comparisons must be full `if` blocks. The **binding limit is the non-gate pool, not `available_cores`** (12 was denied while `available_cores` was 20 and non-gate was 6). Behavior is pinned by `tools/ci/test_governed_build.py` (stub `tartci` on PATH; no compile, no lease store) — registered as the `governed-build-selftest` ctest, because for a long while nothing under `tools/ci/test_*.py` ran anywhere, which is how the unbounded fallback shipped in the first place.
- **Exit 75 from the wrapper means no lease, so nothing ran.** `census_profiles.py` reports it as `host-busy` (exit 4, still red), not as a failed configure. `--held-lease-jobs` asks `tartci leases status` three times before it refuses and prints what tartci said: on a busy host, one failed read had refused a build that did hold its lease.
- **`tartci leases status` can exit 1 for a lease that is not yours.** One build whose heartbeat went stale puts `stale_heartbeat_live_owner:<id>` in `problems`, and the command exits 1 for everyone, with complete JSON on stdout. `--held-lease-jobs` therefore reads the JSON whatever the exit code is. It ignores `stale_heartbeat_live_owner:` and `owner_unproven_kept:` when they name another lease; a problem of its own lease, or any other problem, still refuses. A new reader of this command must not judge by the exit code alone.
- **Compare process start times field by field, never as text.** `ps -o lstart=` pads a one-digit day (`Fri Jan  1`), and the lease store keeps single spaces. A text comparison refused every held lease from the 1st to the 9th of a month with `lease owner is not a live ancestor`.

- **A starved governed build takes tartci's agent-floor lease before `-j2`.** After both ordinary acquires are denied, `governed-build.sh` retries once at its admission size with `leases acquire --allow-floor`. On a host whose fleet profile sets `[host] agent_floor_cores` (off by default), tartci answers with `floor: true` and a `lease_size_cores` of at most the floor; the wrapper builds at exactly that size and runs at the grant's `qos` **even with `PULP_TARTCI_TASKPOLICY=0`**, because a floor lease is not charged against gate/VM/build admission and its QoS is the condition of that grant. The host chooses it with `[host] agent_floor_qos`: `"utility"` → `taskpolicy -c utility`, anything else or missing → `taskpolicy -b` (every tartci before the knob meant background). Prefer `utility` on a big host: background also throttles disk I/O and biases work to the slower core tier, and floor builds on m5studio at background took 6-8 minutes per file (2026-09-30) while utility still yields to the gate VMs at default QoS. The `pulp` CLI takes the same floor (`tools/cli/tartci_lease.cpp`) for a `PULP_BUILD_CLASS=background` build instead of failing on a denial; an interactive build never takes it. A grant larger than the request is released and treated as a denial. Knob off (rc 75) and a tartci that predates the flag (argparse rc 2) both fall through to the old leaseless floor, so rollout is per-host profile, never a Pulp change. The metric records `--routing-decision agent-floor`, distinct from the leaseless `floor`, which is how "how often does a build still land at -j2" is measured. The real-tartci contract (JSON shape, release) is pinned against a private store in `tools/ci/test_governed_build.py`.
- **Read the fallback reason before calling it contention.** Every governed-build fallback still builds bounded, but the log line now says why: `interactive lease not acquired: denied by tartci after Ns (asked A, min M, waited up to Ws): <reason>` is real host contention (the reason is tartci's own, e.g. `capacity_exceeded`, `disk_capacity_exceeded`), while `tartci leases acquire failed rc=N: <stderr>` or `returned no grant` is a broken or hung governor, and `no tartci host profile (tartci not found | host-profile failed rc=N | leases disabled by PULP_TARTCI_LEASES=0)` names why tier-0 ran. The interactive message used to read `denied after 90s` for all of these, which sent operators tuning lending knobs for what was a tartci error. The elapsed time is measured, not the configured wait. Pinned by `BuildClassTests` in `tools/ci/test_governed_build.py` (stub `STUB_ACQUIRE_ERROR`).
- **Background QoS is the slow part, not `-j`: every governed build has a class.** Measured 2026-09-30 on the M5 MacBook (dev-overflow role, `TARTCI_AGENT_QOS=background`): the same `-j6` lease recompiling pulp-runtime's 42 TUs without ccache took **97-245 s under `taskpolicy -b`** and **11-12 s at normal QoS**. `governed-build.sh` now reads `PULP_BUILD_CLASS` (default `interactive`): an interactive build never runs under `taskpolicy -b`, never takes a floor lease, and on a class-aware tartci (`TARTCI_GOVERNOR_SCHEMA` in `host-profile`) asks `--class interactive --min-cores --wait-secs` for the host's interactive share and builds at the granted size; a denial goes leaseless `-j2` at normal QoS. `background` (set on every `.shipyard/config.toml` stage, pinned by `test_every_shipyard_governed_stage_runs_in_the_background_class`) keeps the role QoS and agent floor and is capped at the host's background share. An older tartci keeps the class-less contract for both classes. Host knobs live in `~/.config/tartci/governor.toml` (`tartci governor show|set|explain`); per-host `dynamic_lending` lets interactive builds borrow idle gate-reserved cores that a gate lease preempts by QoS. A background build that gets no lease at all runs at `TARTCI_AGENT_FLOOR_QOS`, like a granted floor lease; it used to fall to `taskpolicy -b`, where one list generator got 16 s of CPU in 17 minutes on a busy m5studio.
- **Every governed build is also a Shipyard metrics sample.** After the build, `tools/ci/governed-build.sh` calls `tools/ci/record_build_metric.sh` — the one recorder the `pulp build` CLI also calls, so edit fields there, never inline — which runs `shipyard metrics record` (project `pulp`, target `local-build/{all,focused}`, `--provider governed-build|pulp-cli`, `--profile j<N>`, `--routing-decision lease|agent-floor|floor|tier0|host-profile|inherited|user`, `--workflow targets:<count>/<graph size>:<list>`), so a slow build can be judged against its host's history with `shipyard metrics watch --project pulp`. It is a no-op without `shipyard` on PATH (build VMs), `PULP_BUILD_METRICS=0` disables it, and the record runs detached with all fds redirected — the same stdout-inheritance trap as the heartbeat refresher applies. Test suites that drive the wrapper must set `PULP_BUILD_METRICS=0`, or a developer's real store fills with fixture builds.
- **Dead-owner lease recovery is store-side and bounded by the next acquire.** A VM or build can die via OOM, `kill -9`, host reboot, or cancelled work before its release trap runs. `tartci leases acquire` does not trust the remaining row: under the same store lock used for admission, it revalidates PID, process-start time, and host-boot identity, removes dead/reused owners, then calculates capacity from the survivors. This is immediate on the next acquire even when the dead row's heartbeat is fresh; no TTL wait or operator reap is required. The other half is equally load-bearing: a stale heartbeat whose owner identity still matches is reported as `stale_heartbeat_live_owner` and retained, because elapsed time alone is not authority to steal live capacity. `tools/ci/test_governed_build.py` drives the installed tartci out of process against a private store, SIGKILLs a fresh owner, and proves both next-acquire recovery and live-owner denial. `governed-build.sh` still prints holder liveness defensively for older/nonconforming stores and owner/resource mismatches; raising the `-j2` denial floor is never the remedy.

- **`governed-build.sh` refuses two builds before it asks for a lease, and both exits are deliberate.** Exit **3**: the checkout lives under `/tmp`, `/private/tmp` or `$TMPDIR` (`tools/ci/checkout_location_guard.py`; the root CMake configure runs the same check through `tools/cmake/PulpCheckoutLocation.cmake`, so a raw `cmake -S` is covered too). ccache rewrites paths only below its `base_dir`, so a temporary tree hits nothing but its own entries: on m5, 474 of 664 configures in a week were in `/tmp` and the lifetime hit rate was 32.6%. The message names `PULP_WORKTREES_ROOT` or the primary checkout's sibling; `PULP_ALLOW_TMP_CHECKOUT=1` is the one-off override (`validate-build.sh` sets it), and `GITHUB_ACTIONS=true` jobs are exempt. A checkout outside `ccache -k base_dir` only warns. Exit **75**: another live `cmake --build` already holds that build dir (`build_dir_lock.py --no-wait` prints the holder's pid, liveness, cwd and command); 132 of 1,975 m5 launches relaunched a build that was still running into the same tree. The lock is a kernel `flock`, so a killed holder cannot leave it stale, and a holder exports `PULP_BUILD_DIR_LOCK_HELD` so its own descendants (a locked Shipyard or changed-surface stage calling the wrapper for the same tree) are not refused. On 75, wait for or attach to that build; never relaunch. `PULP_BUILD_DIR_LOCK=0` disables the lock for one invocation. The lock covers builds through the wrapper (`pulp build` on a POSIX source checkout, Shipyard, `setup.sh`, the coverage gate) and the C++ delegate's own builds (`pulp build --watch/--validate`, `pulp loop`, `pulp dev` and their rebuilds, via `apply_build_dir_lock` in `tools/cli/tartci_lease.cpp`, which runs the same `build_dir_lock.py --no-wait`, so both paths take one flock). A raw `cmake --build` and an SDK consumer project (no `tools/ci/build_dir_lock.py`) are not locked. The ccache `base_dir` warning is skipped for tool-owned checkouts whose misses are expected: `$PULP_HOME/sdk-source-dev` (local SDK snapshots) and Shipyard's state dir.
- **Shipyard's `local` mac backend builds IN THE CHECKOUT — do not edit a tree that is being built.** This is not the interrupted-build case `build-dir-sentinel.sh` covers; it is the inverse. A build that is *still running* while its sources are mutated does not fail cleanly: CMake keeps re-resolving a moving tree, the build crawls, and it dies on the lane's `timeout_secs` reporting `Validation timed out` — which names the target and not the cause. Observed 2026-08-16: an agent committed two merges into a worktree at 14:20 and 14:22 while `sy-20260816-b6bdc4` was building in it from 12:53; the run reached **11% in 2h3m** and timed out at 7,376s. The lease was fine (`cores=3`, first try), so this is a *second*, independent cause of the mac-lane timeout class — do not assume a clean lease line means the run is healthy. `governed-build.sh` now writes `.pulp-build-active` at the source-tree root for the life of a build (pid, start time, `-j`, lease, command), `tools/scripts/live_build_check.py` reads it, and `gates.sh` surfaces it on every push. **The pid is the load-bearing field**: the marker necessarily outlives a SIGKILL — the same property `build-dir-sentinel.sh` depends on — so presence proves nothing and `kill(pid, 0)` is what separates a live build from a dead one. If you see the warning, let the build finish or work in another worktree. A marker whose pid is gone is stale, and the check now *deletes* it where it proves it dead rather than advising you to — so a marker still present after a run is a marker whose owner is alive. Reaping it cannot weaken interrupted-build detection: that is `build-dir-sentinel.sh`'s `.pulp-build-incomplete`, a different file in the build dir. It also closes a pid-reuse window, since an unreaped marker whose pid is eventually recycled starts reading as a live build.

- **A contended build now says so — read the failure record before blaming the diff.** Contention and breakage were indistinguishable, and the tempting reading is the wrong one: an installed-SDK consumer matrix timed out at **1200.82 s under load 163** and passed in **646 s on the same commit** once the host was quiet, while Shipyard's mac lane reported `Stage 'configure' failed` after **3382 s in configure** (normally minutes) on a commit whose GitHub `macos` check passed. On failure only, `governed-build.sh` now logs elapsed, core count, load average at start **and** at failure, the granted `-j`, the floor, and the lease id — then prints an explicit `VERDICT:` line when the build was pinned at the parallelism floor or load exceeded 1.5x cores. **The floor half is the one that bites:** parallelism is negotiated **once, at startup**, so a build that begins while the host is busy stays pinned at `-j2` for its entire life even after the host goes quiet — which is how a build that comfortably fits `timeout_secs` on an idle host blows straight through it. A stale lease producing a FALSE denial pins it the same way. When you see that VERDICT, re-run on a quiet host before editing anything; this signature has repeatedly gone green with no code change.

- **Sanitizer VM lane — the first idle-gate consumer; localize TSan only.** `tools/launchd/pulp-tart-runner-sanitizer-macos.plist.template` (label `pulp-sanitizer-vm-macos`, workflow `Sanitizer Tests`, cap=1, shared `$HOME/VMs`, merge-group-aware idle-gate env) serves the advisory sanitizer matrix. M1 is no longer a dedicated advisory host: its two event-class-v2 gate slots make the yield keys mandatory there. Pilot is **TSan only**: it is the longest leg (scoped `-j1` serial, ~45 min on `macos-14`), the highest-value for the threaded audio model, and single-core-bound so it gains most from a local M-series host. ASan stays on `macos-15` and UBSan stays on `macos-26` — the four run in parallel on GitHub but serialize (~4×) on one cap=1 lane, slower than hosted except during a backlog; full parallel local sanitizers need a 3rd host. `sanitizers.yml` carries `--deny-labels pulp-build,pulp-build-vm` on the 3 macOS sanitizers so one can never land on the gate pool. Flip `PULP_SANITIZER_TSAN_RUNS_ON_JSON` only after a `workflow_dispatch` proof on the lane, one sanitizer at a time behind a measured gate-latency + matrix-wall-clock go/no-go.

- **A VM boots but never gets an IP: triage the host's VM network top-down, and do not "fix" the normal idle state.** Observed on m5 after a reboot on 2026-10-07: no VM got an address for about 6 h. Tart's NAT network is vmnet shared mode. InternetSharing (`com.apple.NetworkSharing`) creates `bridge100` per VM and writes bootpd's config, and bootpd hands out the address. Check the layers in order; a lower one cannot help until the one above it works:
  1. **While `tart run` is up, does `bridge100` appear?** (`ifconfig -l`). If it doesn't, the VM network was never created. Read `launchctl print system/com.apple.pfd` (no root). On m5, pfd, which InternetSharing waits on, sat in `spawn scheduled` with `last exit code = 3` and thousands of runs, logging only "no pf starter references held", so InternetSharing never answered any VM. A healthy pfd serves its requests and then idle-exits with `last exit code = 0`; exit 3 with a climbing run count is the fault. The cause was pf left `Disabled` with no enable reference after a reboot (`sudo pfctl -s info`, `sudo pfctl -s References`). **The fix, verified on m5 on 2026-10-07: `sudo pfctl -E`.** It takes one ref-counted pf enable reference and prints a token; keep the token, which is the undo key (`sudo pfctl -X <token>`). pfd then serves, bridge100 comes up on the next VM, and the VM-DHCP breaker closes on its probe's address. The reference does not survive a reboot, so after any reboot check pfd again. Restarting the InternetSharing process did not help.
  2. **`bridge100` is up but bootpd is not loaded**: `launchctl print system/com.apple.bootpd` exits 113, "Could not find service". Run `sudo launchctl bootstrap system /System/Library/LaunchDaemons/bootps.plist`, proven on m5 with SIP on. A bootpd kickstart, or disable/enable, cannot load a job launchd doesn't have.
  3. **Loaded but silent**: `sudo launchctl kickstart -k system/com.apple.bootpd`.

  Normal states that are not faults:
  - the Internet Sharing switch reading OFF in System Settings;
  - an idle `/etc/bootpd.plist` with `dhcp_enabled = false`. InternetSharing rewrites it with `[bridge100]` and a `Subnets` entry when a VM's network comes up, and an idle healthy m3 reads exactly that. Never move it, or `/Library/Preferences/SystemConfiguration/com.apple.vmnet.plist`, aside.

  Never kickstart `com.apple.NetworkSharing` (SIP refuses it: "150: Operation not permitted while System Integrity Protection is engaged"), and never `pfctl -d` (it drops every holder's references; undo your own `-E` with `pfctl -X <token>` instead). On the host, `tartci doctor fleet` names the failing layer (`vm_dhcp_*`) once the installed tartci records it, and the VM-DHCP breaker probes again by itself.

## Store & hygiene
**`TART_HOME` is declared by the host, never by the repo** — hosts with an external build SSD keep the store on a `/Volumes` mount, hosts on internal storage keep it under `$HOME`, and both are correct. Exclude it from Spotlight (`.metadata_never_index`). Tag goldens `:<date>` + roll `:latest`. Ephemeral job VMs are deleted after use; confirm cleanup (`tart delete` fails silently on a *running* VM — stop → delete → verify). Reclaim with `tart-provision.sh list` + prune.

**`pulp-worktree.sh gc` deletes nothing, by design — the classifier lives elsewhere.**
Its help says so ("the safety classifier is not yet available"), so a `gc --apply` that
reports zero candidates is the documented behaviour, not a broken run. To actually reclaim
worktrees use `tools/scripts/clean_worktrees.sh`, which carries the affirmative
classification: exact `git merge-base --is-ancestor` into `origin/main`, a live-process
check, git's own dirty check, and a lineage veto. Two traps it exists to survive, both of
which read as "idle" when wrong: `git worktree list --porcelain` reports the **physical**
path (`/private/var/...`) while a process launched through the logical path carries
`/var/...` on its argv, and `printf ... | grep -q` under `pipefail` reports a **match** as
failure (grep exits first, printf takes SIGPIPE). Either one silently clears a worktree
with a live build in it. Uncommitted content is reported AT RISK and never removed, and a
deleted upstream branch is still not merge proof.

Fleet hosts may export `PULP_WORKTREES_ROOT` (M3: `/Volumes/Workshop/Code/agent-worktrees`; m5s: `/Volumes/Atelier/Code/agent-worktrees`),
while the helper's canonical local override is `PULP_WT_ROOT`; the helper accepts
both, with `PULP_WT_ROOT` taking precedence. Always verify the resolved root in
`pulp-worktree.sh list` before interpreting an age or budget report. The
documented `--max-total-gb` option is currently report-only until the affirmative
classifier can prove ownership, branch state, and absence of active processes.

Persistent native Actions runners have a separate storage rule: their
`RUSTUP_HOME` and `CARGO_HOME` belong under each runner's own internal-APFS
`_toolcache`, never behind `~/.rustup`/`~/.cargo` symlinks into the external VM
store. Their captured `.path` starts with `/usr/bin:/bin:/usr/sbin:/sbin` so
runner bootstrap resolves system `tar` before Homebrew. The private fleet
manifest declares this through `actions_runner_policy`; apply is idle-gated and
must not interrupt a live `Runner.Worker`.

## Generated Shipyard pin updates

The generated VM-image toolchain blocks are refreshed by
`tools/toolchain/generate.py` when Pulp updates its pinned Shipyard release.
Keep those generated files in sync with the manifest and digest; no separate
TartCI behavior change is implied.

Local gates on reserved hosts require a live background caller lease. Job counts clamp to
`min(granted, TARTCI_AGENT_BUILD_CAP_CORES)`; interactive grants refuse, floor grants count as background. Run
`~/bin/leased-build -- tools/scripts/gates.sh origin/main`; gates reuse its
share; failed re-checks refuse. The wrapper defaults to background. See `docs/guides/local-ci.md`.
