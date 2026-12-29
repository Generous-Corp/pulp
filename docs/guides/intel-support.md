# macOS Intel (x86_64) support

Pulp builds and ships macOS **arm64** (Apple Silicon) as its primary, `usable`
target. macOS **x86_64** (Intel) and **universal** (`arm64;x86_64`) builds are
supported — they configure and build via `-DCMAKE_OSX_ARCHITECTURES` — but ship
`experimental`. This guide documents how Intel portability is verified, why the
verification is tiered "regular, not every PR", and exactly what the cheap
Tier-0 canary can and cannot catch.

The source is arch-portable by construction: SIMD goes through Highway's runtime
dispatch (no raw NEON in `core/`), and the toolchain selects Skia / wgpu / V8
slices off the **target** arch (`CMAKE_OSX_ARCHITECTURES`), not the host. So
"arm64-only" was a build-wiring limitation, not a port — and the risk that
remains is narrow: arch-gated `#if` blocks, build-system arch selection, and the
handful of things that only surface at runtime on real Intel silicon or a real
Intel/AMD GPU.

## The tiering

| Tier | What | Where | When | Blocking? |
|------|------|-------|------|-----------|
| 0 | Intel **canary**: static lint + `-DPULP_ENABLE_GPU=OFF -DCMAKE_OSX_ARCHITECTURES=x86_64` compile of `pulp-runtime pulp-signal pulp-platform pulp-state pulp-format` | inside the existing ARM macOS job (`build.yml`), gated on the `PULP_INTEL_CANARY` repo variable | every PR (opt-in; forks pay nothing) | yes, on `Generous-Corp/pulp` |
| 1 | Path-triggered **advisory** x86_64 build + full ctest under Rosetta | `intel-portability.yml`, **stable** `macos-15` (arm64+Rosetta) | PRs that touch arch-sensitive paths | no (advisory) |
| 2 | **Nightly** native Intel (job A) + universal cross-check (job B) | `nightly-intel.yml`: job A on the dedicated Intel selector with a `macos-15-intel` fallback, job B on `macos-15` | cron, off-peak | no (opens a watchdog issue) |
| 3 | **Universal cross-check**: universal build + `lipo -archs` + `codesign --verify` + dual-arch `auval` | `nightly-intel.yml` `universal-crosscheck` | nightly | advisory |
| 4 | **Physical native Intel**: full build + ctest on real Intel CPU/GPU hardware | dedicated Mac mini via `PULP_NATIVE_INTEL_RUNS_ON_JSON` | nightly and operator dispatch | advisory |

The Tier-3 gate was blocking, but as of 2026-07-11 it is **advisory**
(`continue-on-error`, dropped from the `release` job's required `if:`): a known
`auval` "Bad Max Frames" flake was wedging every publish. Re-blocking it — fix
the AU max-frames guard in `core/format/src/au_v2_adapter.cpp`, then restore the
hard `needs`/`if` requirement — is a tracked follow-up.

### Shipped Intel artifacts — cross-compiled on Apple Silicon (2026-07-11)

Tier 3 *validates* a universal build; it never publishes an installable binary.
The **installable** `darwin-x64` slice is a separate leg in `release-cli.yml`
(`os: macos-15-xcompile`, `platform: darwin-x64` — leg configuration lives in
`tools/scripts/release_build_matrix.py`) that ships
`pulp-darwin-x64.tar.gz` + `pulp-sdk-darwin-x64.tar.gz`. When active it is
REQUIRED — same reliability class as `darwin-arm64`, and the publish-time
exact-asset contract demands its archives.

**Whether the leg runs at all is governed by `active_platforms`** in
`tools/scripts/release_product_matrix.json`: the release matrix, the content
verification, and the exact-asset contract all derive from that one field.
The full-platform inventory (including this leg) is the default; the field
lets releases temporarily ship a subset (e.g. `darwin-arm64` only) with a
one-line edit, and platforms are re-added the same way — piecemeal or all at
once by deleting the field. While `darwin-x64` is paused, an Intel regression
can land unnoticed (its release leg does not compile), which is why the pause
is time-boxed: `.github/workflows/release-platform-subset-check.yml` opens a
tracking issue once `active_platforms` has been a strict subset for more than
7 days. Note the boundary of that guard: a published GitHub release is
immutable, so every release published while the field is narrow lacks the
Intel assets permanently — restoring the field afterwards fixes future
releases, never past ones. Users on paused platforms install from the last
release that carried their binaries until a new tag ships them again.

It is **cross-compiled on the healthy Apple-Silicon runner**, not the
GitHub-hosted `macos-15-intel` image. That native runner CPU-pegs on a full
CLI+SDK build and reliably blows any sane timeout — and worse, a timeout
*cancellation* (which `continue-on-error` does not absorb) turned `build-cli`'s
matrix aggregate `cancelled` and skipped the whole `release` job. The earlier
native leg never actually shipped an artifact for exactly this
reason. Cross-compiling sidesteps the flaky runner entirely:

- `-DCMAKE_OSX_ARCHITECTURES=x86_64` drives the C++ build and the target-arch
  wgpu/Skia selection (`PulpDependencies.cmake`, `PulpFetchContent.cmake` — the
  Apple `CMAKE_OSX_ARCHITECTURES` branches already exist).
- `-DPULP_RUST_CLI_TARGET=x86_64-apple-darwin` builds the Rust `pulp` CLI for
  the x86_64 triple (`rustup target add x86_64-apple-darwin` in the leg).
- The leg purges `external/skia-build/build` before fetching Skia, so the fetch
  writes its own darwin-x64 generation instead of trusting the bootstrap's
  prefetch. darwin-x64 resolves the universal Skia archive (the one gpu-runtime's
  renderer lock pins, so the Intel build forwards its GPU device layer to
  gpu-runtime like arm64 does), and the leg asserts that `libskia.a` contains an
  x86_64 slice.
- The thin binary is smoke-tested under Rosetta on the same runner; the
  `lipo`/`file` arch asserts prove a real x86_64 slice was shipped.

The leg routes via `PULP_INTEL_RELEASE_MACOS_RUNS_ON_JSON` (default
`["macos-15"]`), deliberately **not** `resolve-macos-runner` — Intel work stays
off the self-hosted Studios that back the required `macos` gate. `macos-15-intel`
remains the Tier-2 native fallback while the dedicated physical selector is
unset, and is the successor fallback if that host is unavailable.

Runner discipline is absolute: **no Intel work ever routes to the self-hosted
Apple-Silicon Mac Studios** that host the required `macos` gate, and
**Namespace is never used** (cost). The physical Intel runner carries the
dedicated `pulp-intel-native,pulp-host-macmini` labels, so it cannot claim
required gate work. Unset `PULP_NATIVE_INTEL_RUNS_ON_JSON` to restore the hosted
`macos-15-intel` fallback, then redispatch any job already queued locally.

### Why `macos-15-intel` is quarantined to the nightly

`macos-15-intel` is a **real** GitHub-hosted runner with a **native Intel CPU +
toolchain** (no Rosetta) — it removes Rosetta's SSE4.2/AVX2 cap and exercises the
real Intel linker. But it has documented flake: C++ linker-image errors and
100%-CPU pegging. So:

- **Tier 1** (per-PR) runs on the **stable** `macos-15` with a thin-x86_64 build
  whose test binaries run transparently under Rosetta — a red there is almost
  always a real regression, and it never blocks (advisory).
- **Tier 2 job A** is the only lane that touches `macos-15-intel`, at night,
  where a flaky red costs nobody a merge. Its watchdog **classifies** failures:
  an *infra* signature (linker-image error, `Killed: 9`, timeout/CPU-peg) is
  labelled `runner-infra` and does **not** page; a product failure does. Job B
  (universal on the stable runner) keeps the x86_64 signal alive whenever job A's
  runner is down.

## The honest canary catch/miss list

The Tier-0 canary (`tools/scripts/intel_canary_lint.py` + the GPU-off x86_64
compile) is a **cheap early-warning, never a substitute for Tier 2**. Be honest
about its reach.

**It CATCHES:**

- `#if defined(__aarch64__)` / `__ARM_NEON` gating that drops the x86 fallback
  — surfaces as a compile error in the x86_64 GPU-off build.
- Raw NEON intrinsics / `arm_neon.h` used outside an ARM guard in `core/`
  (lint class 1).
- ARM-gated SIMD `#if` chains with no `__x86_64__`/`__SSE*` sibling branch and
  no `#else` fallback (lint class 2).
- Hardcoded `darwin-arm64` / `mac-arm64` / `aarch64` asset/arch strings in
  `tools/cmake/**` + `tools/scripts/fetch_*` (lint class 3).
- `CMAKE_SYSTEM_PROCESSOR` (the **host** arch) driving an Apple **target**-arch
  decision in a file that never consults `CMAKE_OSX_ARCHITECTURES` (lint
  class 4).
- Hardcoded `CMAKE_OSX_ARCHITECTURES=arm64` (arm64-only) in `tools/cmake/**`
  (lint class 5).
- Arch-dependent `static_assert` / size assumptions and `long double` layout
  drift, and missing SSE headers — via the compile half.

**It MISSES (this is what Tier 2/3 exist for):**

- **Everything GPU-gated out.** `-DPULP_ENABLE_GPU=OFF` excludes `core/render`
  (CMakeLists ~256–258), `inspect` (~303–304), and `tools/cli` (~351–358). Skia
  / Dawn / wgpu **link and runtime** arch bugs — the ones most likely to bite —
  are invisible to the canary. Only the Tier-2 native build and Tier-3 universal
  gate exercise them.
- **Runtime SIMD dispatch.** Highway picks its target at runtime; a wrong
  dispatch or an AVX-path bug compiles fine and only shows up when the x86_64
  binary actually runs (Tier 1 ctest under Rosetta, Tier 2 native).
- **Metal on a real Intel/AMD GPU.** GitHub's runners are VMs without a
  representative GPU, so no CI tier reaches it (see "Residual risk" below).
- **CMake fetch-path arch selection at runtime.** The lint half covers only the
  hardcoded-string subset; a logic bug that fetches the wrong slice surfaces at
  Tier-2/3 build time.

## Why `PULP_INTEL_CANARY` defaults OFF

The option is `OFF` by default so **external cloners pay nothing**. Most people
who vendor Pulp ship a single-arch Apple-Silicon plugin and never build for
Intel; forcing a cross-arch lint + compile on them would be a pure tax with no
benefit. `Generous-Corp/pulp` — which does care about the Intel story — opts in
by setting the `PULP_INTEL_CANARY` repo variable to `1`, exactly like
`PULP_REQUIRE_GPU_FOR_SDK` is flipped on only in the release workflow. Forks
inherit `OFF` and their CI step is skipped.

## "Regular, not every PR" — the owner's rationale

A full macOS x86_64 build on **every** PR would either (a) burn a self-hosted
Studio slot that must stay free for the required `macos` gate, or (b) add
20-plus minutes of GitHub-hosted wall-clock to every PR for a portability axis
that changes rarely. Neither is worth it. Instead:

- The **cheapest** signal (Tier 0) rides for free inside the ARM job on every
  PR and converts the single most common regression — compile-time arch gating
  — from a nightly-latency signal into a ~4-minute PR-time signal.
- The **full** x86_64 build+test (Tier 1) fires only when a PR touches
  arch-sensitive paths, and even then it is advisory.
- The **expensive, complete** verification (Tier 2 native Intel + Tier 3
  universal gate) runs on a schedule and at release — "tested when it really
  really matters".

## Promotion criteria (so it isn't ambiguous)

- **Tier 1 → required-on-path-match** after **14 consecutive green Tier-2
  nightlies** with **zero `runner-infra`-only reds in the last 7**. (An
  infra-only red does not reset the green streak, but a run of them delays
  promotion — that is why the watchdog tracks infra-only reds even though it
  does not page on them.)
- **`macos-15-intel` may join Tier 1** (i.e. become a per-PR runner) **only
  after 30 days with no infra-signature failure.** Until then it stays
  quarantined in the nightly.

## Tier 4: dedicated physical Intel Mac

The physical Mac mini closes two gaps a hosted Intel VM cannot: execution on a
real Intel CPU/toolchain combination and access to a real Intel-era Metal GPU.
It serves only the advisory native-Intel job. The workflow remains safe while
the machine is offline because the routing variable is opt-in and documents a
hosted fallback; once the variable is set, GitHub cannot move an already queued
self-hosted job to that fallback, so rollback is **unset then redispatch**.

The host supervisor uses a fresh JIT runner identity and workspace for each job.
Its authenticated controller runs under the login account, while `run.sh` and
all workflow steps run as a separate non-admin `pulp-ci` account. A root-owned
fixed-operation shim is the only sudo boundary between them; the job account has
no `gh`/`ghapp` credential and cannot modify the controller. Follow the one-time
admin installation and exact sudoers rule in `local-ci.md`; `--check` refuses to
register unless the hidden `pulp-ci` identity is uid 499 with disabled login and
an unwritable real home. The shim copies a root-owned golden runner for each job
and deletes the ephemeral home, temp state, runner, workspace, and leftover
uid-owned processes afterward. Only the protected, read-only warm ccache
persists between jobs, with ccache depend mode disabled.
Its exact route is:

```text
self-hosted,macOS,X64,pulp-intel-native,pulp-host-macmini
```

Enable it only after `tools/ci/native-intel-runner.sh --check` passes and a
one-run `workflow_dispatch` proof succeeds. Then set:

```sh
ghapp variable set PULP_NATIVE_INTEL_RUNS_ON_JSON --repo Generous-Corp/pulp \
  --body '["self-hosted","macOS","X64","pulp-intel-native","pulp-host-macmini"]'
```

The launchd agent restarts after login and ordinary reboots. FileVault protects
the startup volume, so a cold power cycle still needs a person to unlock the
disk before any user LaunchAgent can run. Do not weaken FileVault to make an
advisory lane unattended; record the host as unavailable until it is unlocked.

This tier does not automate Intel-native DAW-in-the-loop validation. That
remains an operator-run check when a DAW or GPU issue needs reproduction.

## Running the canary locally

```bash
# The static lint (sub-second). Whole tree:
python3 tools/scripts/intel_canary_lint.py --mode=tree
# Only files changed vs a base ref (the PR-fast path):
python3 tools/scripts/intel_canary_lint.py --mode=changed --base origin/main
# The lint's own self-test:
python3 tools/scripts/test_intel_canary_lint.py

# The configure-time gate (matches CI's Tier-0 opt-in):
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPULP_INTEL_CANARY=ON
```

If the lint flags a line that is genuinely arch-aware (correct arch-selection
logic, a host-arch probe, or a deliberately arm64-only Apple toolchain), record
it — **with a reason** — in `tools/scripts/intel_canary_allowlist.txt`. Do
**not** weaken the lint: a finding on a healthy tree is a real regression to fix
at the source. See the `.agents/skills/intel-canary` skill for the maintenance
contract.

## Intel Vellum UI closure

The Intel release SDK uses the same Vellum UI seam as Apple Silicon. The
Vellum-mode configure consumes these exported targets and symbols:

| Pulp target or source | Vellum SDK input | Result |
| --- | --- | --- |
| `pulp-vellum` and `pulp-vellum-components` | `Vellum::MirrorView_core`, `Vellum::MirrorCanvas`, `Vellum::MirrorRender_2d`, and `Vellum::MirrorDesign_import` from `integrations/pulp-vellum/cmake/PulpVellumUiCompat.cmake` | required and linked |
| editor host | `vellum::app_host::register_native_dawn_bootstrap` and `register_native_dawn_bootstrap_for_bundle` from `integrations/pulp-vellum/include/pulp/vellum/editor.hpp` | required and resolved by the pinned SDK |
| `pulp-vellum-scripted` | `Vellum::MirrorView_script` when a scripted UI is enabled | optional, enabled by the release recipe |

The release build does not compile or link a separate RmlUi SDK target, Node
runtime executable, TypeScript payload, native design-tool executable,
authoring CLI, or C host library. Those are companion capabilities in Vellum's
larger distribution. They do not appear in Pulp's Vellum-mode target graph, so
their absence from the Intel SDK is not a Pulp release blocker. The release
member list records the four `pulp-vellum*` archives for both macOS platforms,
while platform-only entries remain matrix data rather than placeholders.
