# Local build-cache comparison

Date: 2026-12-10

Scope: `lockyer-labs/setup-build-caching` at tag `v0.1.1` (commit `3a847ce6490f96158e387405f5a0ef551369aadf`) compared with the checked-out Pulp, Vellum, Shipyard, and TartCI repositories. The inventory was made with `rg`, `git grep`, `nl -ba`, and `git rev-parse HEAD` in each repository. No cloud cache service is proposed.

## What the action supplies

The action installs a checksum-verified `sccache` release and configures one of three backends. Its local-only mode uses an on-disk sccache directory. The other behaviors are:

- C and C++ compiler interception through `CMAKE_C_COMPILER_LAUNCHER` and `CMAKE_CXX_COMPILER_LAUNCHER` when `cmake-launcher: true`.
- Cargo interception through `RUSTC_WRAPPER`, with `CARGO_INCREMENTAL=0` by default because incremental Cargo artifacts are not sccache-cacheable.
- Read-only operation for untrusted jobs.
- Per-job cache statistics in the job summary.
- Versioned installation, SHA-256 verification, and reuse of the installed binary from a self-hosted runner tool cache.
- A local-disk fallback when the requested GitHub Actions cache service is unavailable.

The action also supports GitHub Actions cache and S3-compatible storage. Those backends are outside this lane’s local-only scope and are excluded from the proposals below.

## Inventory

Status means **present** when the repository has the technique in an executable path, **partial** when it exists for only some platforms or units, and **absent** when the checked-out repository has no such path.

| Technique | Pulp | Vellum | Shipyard | TartCI |
|---|---|---|---|---|
| C/C++ compiler result cache | **present** | **absent** | **absent** | **present** |
| C/C++ compiler-launcher wiring | **present** | **absent** | **absent** | **partial** |
| Rust `RUSTC_WRAPPER` / sccache | **partial** | **absent** | **absent** | **absent** |
| Rust registry, git, and target reuse | **partial** | **absent** | **partial** | **absent** |
| Persistent local build directory / Ninja graph | **present** | **partial** | **partial** | **present** |
| Dependency/source cache | **present** | **partial** | **partial** | **present** |
| Read-only or green-only cache writes | **present** | **partial** | **partial** | **present** |
| Per-job hit-rate statistics | **present** | **absent** | **absent** | **partial** |
| Rebuild-unit measurement | **present** | **absent** | **absent** | **partial** |
| Local cache eviction and size bounds | **partial** | **absent** | **absent** | **present** |
| Exact-input proof reuse | **partial** | **present** | **partial** | **partial** |

### Pulp

Pulp’s macOS workflow installs and uses ccache, sets compiler correctness overrides, keeps self-hosted build directories warm, and uses Ninja. Its Linux and Windows hosted paths restore and save ccache. The same workflow restores FetchContent sources, and the local-CI documentation describes prebuilt Skia, a warm ccache, and a shared FetchContent source cache. The relevant files are `.github/workflows/build.yml:2158-2178`, `.github/workflows/build.yml:2392-2450`, `.github/workflows/build.yml:2521-2564`, `.github/workflows/build.yml:2905-2948`, and `docs/guides/local-ci.md:548-559`.

Pulp has a stronger statistics path than the action’s generic summary. `tools/ci/ccache_job_delta.py` subtracts `ccache --print-stats` snapshots and prints `cacheable`, `hits`, `misses`, `uncacheable`, and a percentage. The workflow takes the snapshots immediately before and after the build in `.github/workflows/build.yml:3189-3194` and `.github/workflows/build.yml:3298-3316`. The repository explicitly treats cumulative host counters as unusable for a job-level hit rate. This is present and correctly fail-closed when a snapshot is missing.

Pulp also measures rebuild units through the warm Ninja graph and affected-test selection. Its documented cache unit is a compiler invocation, and its per-job counter has a Windows example of `2394` cacheable calls in `docs/guides/local-ci.md:1046-1051`. The checkout contains no durable sample of the corresponding hit percentage, so the current numeric benefit is **unverified for Pulp**. The available estimate is `2394 × observed per-job hit rate` avoided compiler invocations once a run records both counters.

Pulp has local-only cache write controls. Main and merge-group jobs can write shared ccache storage, while other events get ccache read-only through `tools/ci/ccache_remote_storage.py`. The host golden and disposable-clone model keeps the warm ccache and source cache outside the job workspace. This is present. Cache eviction is documented and implemented in TartCI rather than Pulp, so Pulp’s repository-level status for eviction is partial.

### Vellum

Vellum’s CMake workflows configure fresh `build-linux`, `build-windows`, `build-cheap`, and `build-gpu` directories and invoke ordinary `cmake --build`. The Linux and Windows examples are `.github/workflows/linux.yml:60-73` and `.github/workflows/windows.yml:87-112`. There is no `ccache`, `sccache`, compiler launcher, Cargo wrapper, or cache-stat step in the checked-out workflows. Compiler caching is absent.

Vellum does retain useful inputs and proofs. `cmake/VellumTracing.cmake:68-74` uses FetchContent for Perfetto, the GPU workflow consumes a pinned mirror dependency directory, and `.github/workflows/gpu-macos.yml:290-336` reuses an exact-tree proof when a prior successful proof covers the same tree. These are partial dependency/proof-cache analogues. They do not reuse compiler outputs, and no hit rate or rebuilt translation-unit count is emitted. Vellum’s current cache benefit is therefore **unmeasured**. A local-only compiler cache would have to be opt-in and keyed by compiler content, build flags, architecture, and configuration because Vellum deliberately compares independent SDK builds for byte equality.

### Shipyard

Shipyard’s CI uses `Swatinem/rust-cache` for GitHub-hosted jobs and deliberately leaves self-hosted macOS jobs on their locally warm `target/` directory. `.github/workflows/ci.yml:107-117` and `.github/workflows/ci.yml:170-180` document that split. This gives Shipyard partial Rust registry/git/target reuse, but it does not set `RUSTC_WRAPPER` and does not cache compiler results with sccache. There is no C or C++ build path in the checked-out CI.

Shipyard has several local API/read caches for GitHub observations, but no compiler-cache hit counter or rebuild-unit counter. Its build benefit is **unmeasured**. For the Rust action behavior, the relevant local unit would be cacheable rustc invocations and the relevant report would be `hits / (hits + misses)` from sccache, alongside Cargo’s rebuilt package count. A local-only opt-in must preserve `CARGO_INCREMENTAL=0` when sccache is enabled.

### TartCI

TartCI is the local cache provider for the fleet. Its macOS runbook defines layered goldens with prebuilt expensive artifacts, host-mounted mutable ccache and FetchContent caches, pip wheelhouse support, and a read-only artifact cache containing Git mirrors and pinned archives. See `docs/runbook.md:735-791` and `docs/runbook.md:859-923`.

TartCI provides ccache write isolation for every fleet lane. Jobs read the shared store through a read-only mount, write a guest-local layer, and promote entries only after a green trusted result. See `docs/runbook.md:925-955`, `scripts/ccache_layer.py:1-45`, and `profiles/m1-macos-fleet.toml:151-153`. This is stronger than the action’s read-only switch because failed or untrusted jobs cannot populate the shared store.

TartCI has explicit local eviction and bounds. `scripts/gate_ccache_trim.py` evicts entries by age while no VM is active, and the fleet profiles set age and trim controls. The Windows golden preparation creates ccache and optional sccache directories, configures ccache, and reports sccache only when installed. That is partial sccache support, not an active sccache build path. See `scripts/gate_ccache_trim.py:1-31`, `profiles/m3-macos-fleet.toml:126-135`, and `providers/qemu-windows/optimize-golden.sh:29-99`.

TartCI’s checked-in measurement sample is the only durable quantitative evidence found. `metrics/sample.jsonl:1-3` records a cold Linux run with `1003/1003` units and `2.62%` ccache hit rate, a warm Linux run with `99.93%` hit rate, and a warm macOS run with `88.0%` hit rate. The unit is a build job, with `tests_total=9370` also recorded for the warm Linux run. These are sample records rather than a current fleet audit, so they support an estimate rather than a current claim. At 1003 cacheable units, the sample implies about 1001 avoided compiler invocations at 99.93% and about 883 at 88%.

## Local-only benefit estimate

The action’s benchmark is wall-clock-oriented. This report uses rebuild units as requested.

For C/C++, record `cacheable`, `hits`, `misses`, and `uncacheable` from ccache snapshots. The primary benefit estimate is `hits` avoided compiler invocations, with hit rate `hits / (hits + misses)`. For Cargo, record cacheable rustc invocations and package rebuild counts. For Ninja-only incremental reuse, record dirty edges and rebuilt translation units from the build graph. A wall-clock result can be added as a secondary observation, but it must not replace these unit counts.

| Repository | Evidence available now | Unit-level estimate |
|---|---|---|
| Pulp | Per-job ccache delta code and a documented 2394-call Windows build | `2394 × hit rate` avoided compiler invocations. Current hit rate is unverified from checked-in artifacts. |
| Vellum | No compiler-cache counters or rebuilt-unit receipt | No numeric estimate. Add a local-only measurement mode before claiming benefit. |
| Shipyard | Cargo cache restore/save, no compiler-cache counters | No numeric estimate. Count rebuilt Cargo packages and rustc cacheable calls first. |
| TartCI | Sample 1003-unit cold/warm records at 2.62%, 99.93%, and 88.0% | About 26, 1001, and 883 avoided units respectively, treating 1003 as the comparable cacheable-unit denominator. |

## Narrow local-only PR proposals

1. **Pulp, documentation-only.** Add a short local-cache measurement section to `docs/guides/local-ci.md` that standardizes the existing `ccache_job_delta.py` JSON fields and records the rebuild-unit denominator beside each run. No workflow behavior or cloud backend changes.
2. **Vellum, opt-in CMake launcher.** Add a documented local preset or developer script that enables installed ccache with compiler-content checking and emits per-build hit/miss counters. Keep CI fresh-build and byte-equality paths unchanged. The acceptance test is a cold build followed by the same source tree with one unchanged build unit and a report showing the second invocation as a hit.
3. **Shipyard, opt-in local sccache wrapper.** Add a developer-only command or documented environment contract that sets `RUSTC_WRAPPER` to a locally installed sccache and `CARGO_INCREMENTAL=0`, then prints cacheable rustc calls and Cargo rebuilt-package counts. Do not change hosted CI or introduce a remote backend.
4. **TartCI, measurement-only.** Extend the existing fleet metrics receipt to carry per-job ccache cacheable/hit/miss counters and a rebuilt-unit denominator. Reuse the current write-isolation and eviction controls. Do not add sccache to the active compiler path.

No proposal requires a cloud cache service. The proposals are intentionally separate because Vellum and Shipyard lack the same build graph and trust boundaries as Pulp and TartCI.

## Commands and revisions

The source inventory used these commands from each repository root:

```sh
git rev-parse HEAD
rg -n -i -e 'ccache' -e 'sccache' -e 'actions/cache' -e 'RUSTC_WRAPPER' -e 'compiler.launcher' -e 'FetchContent' -e 'incremental' .
```

The inspected revisions were Pulp `8ca10836951bafd963aab8dc4609a77af26c143b`, Vellum `b9af2c50d28e8362e8df8ec1ed0973ed9986ea04`, Shipyard `030164fe9fff83997f0a3b1b22a3698712158089`, and TartCI `902691f8c687335a6324648f6f0a4b6c5298f17f`.
