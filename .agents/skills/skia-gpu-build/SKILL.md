---
name: skia-gpu-build
description: Enable a Skia + Dawn GPU build of Pulp (MacGpuWindowHost, Skia Graphite). Covers the prebuilt skia-builder binaries, the headers-only fresh-worktree trap, reusing another checkout's cached libs via SKIA_DIR, FindSkia layouts, verifying PULP_HAS_SKIA / MacGpuWindowHost, and the raster-fallback + GPU-wedge gotchas. Use whenever GPU rendering "doesn't work" or a build silently came up CPU-only.
requires:
  - tools/cmake/FindSkia.cmake
  - tools/build-skia.sh
---

# Building Pulp with Skia + GPU

On Apple platforms, `find_package(Pulp)` registers the Vellum Skia Dawn
provider when the target is available. Pulp stages the dylib beside a plug-in
whose final binary loads it and adds the loader-relative search path.

For a milestone update, follow the [render toolchain update procedure and owner approval](../render-toolchain-update/SKILL.md#owner-approval).

`tools/build-skia.sh` must never publish through a symlinked
`external/skia-build`: shared cache generations are immutable and owned by the
release fetcher. A source fallback also clears fetcher asset/generation
receipts after its atomic publish so later fetches cannot bless source-built
bytes as a release archive.

Pulp's GPU path is **Skia Graphite over Dawn (WebGPU)**. `PULP_ENABLE_GPU` is
**ON by default**, but GPU only actually turns on when CMake can *find the
prebuilt Skia libraries*. If it can't, the build silently comes up **CPU-only**
(CoreGraphics raster, `MacWindowHost`) with no hard error — that's the #1
"GPU doesn't work" cause.

## Start with installed GPU health evidence

Before inspecting libraries or opening a window, run:

```bash
pulp doctor gpu --json
```

This performs bounded render/readback and compute/map work through the installed
Pulp paths. Exit 0 means all required real-work proofs passed and at least one
required probe has authentic identity; exit 1 is a completed measured failure, and
exit 2 means requested evidence is unavailable or unverified. Use
`pulp doctor gpu --no-render --json` for inventory/preflight without acquiring
a GPU device; it returns unverified, never passed. The `pulp_gpu_doctor` MCP tool
returns the same typed evidence and both installed surfaces work independently
of the current directory.

Record adapter identity exactly as Dawn reports it. A backend label such as
Metal, D3D12, or Vulkan does not prove that the adapter is hardware or discrete,
and null/software adapters are never hardware passes. Probe identities are
independent; do not infer that separately acquired
Renderer3D, HeadlessSurface, and GpuCompute devices are the same device.
Continue with the manual
bundle and symbol checks below when the result is unavailable/unverified or
when a completed probe fails.

## The fresh-worktree trap (most common)

`external/skia-build/` in a fresh worktree often contains **only headers** —
`include/`, `modules/`, `VERSION.md` — and **no compiled libs**. FindSkia needs
`external/skia-build/build/<platform>-gpu/lib/Release/*.a` (e.g.
`libskia.a`, `libdawn_combined.a`, `libskparagraph.a`, `libskunicode_icu.a`).
Headers-only ⇒ `-- Skia: SKIA_DIR not set — Skia rendering disabled` (or "not
found") ⇒ `PULP_HAS_SKIA` undefined ⇒ CPU-only build.

```bash
# Are the compiled libs actually present in THIS worktree?
ls external/skia-build/build/*/lib/Release/libskia.a 2>/dev/null || echo "headers-only — no GPU"
```

## Fastest fix: materialize the pinned immutable cache generation

For a Vellum M161 candidate export, pass `--candidate-m161` to both cache
destination lookup and fetch. The Darwin arm64 candidate uses the universal
archive and configures only the arm64 slice.

Do not rebuild Skia and do not borrow mutable bytes from another checkout.
Populate the manifest-selected, platform-plus-asset-SHA generation through the
release fetcher, then point `SKIA_DIR` at that exact stamped generation:

```bash
SKIA_CACHE_ROOT="${PULP_SKIA_CACHE_ROOT:-$HOME/.cache/pulp/skia}"
python3 tools/scripts/fetch_skia_for_release.py darwin-arm64 \
  --cache-root "$SKIA_CACHE_ROOT"
SKIA_DIR="$(python3 tools/scripts/fetch_skia_for_release.py darwin-arm64 \
  --cache-root "$SKIA_CACHE_ROOT" --print-cache-dest)"

# Configure a SEPARATE GPU build dir (keep the CPU build/ for deterministic
# CoreGraphics goldens — see "Don't mix" below).
cmake -S . -B build-gpu -DCMAKE_BUILD_TYPE=Release \
  -DSKIA_DIR="$SKIA_DIR" \
  -DPULP_ENABLE_GPU=ON
```

`SKIA_DIR` may be an env var or a `-D` cache entry; FindSkia also auto-discovers
`external/skia-build` and `$SKIA_DIR`. SKIA_DIR must point at the dir that
*contains* `build/<platform>-gpu/lib/Release` + `build/include` (skia-builder
layout); flat `mac/lib` + `include` layouts are also accepted (see
`tools/cmake/FindSkia.cmake`).

For Android, use `tools/build-skia-android.sh` so the shared manifest locks the
exact Skia/Dawn pair used by desktop. The script checks out the immutable Skia
revision and stages the `skunicode` headers; mutable milestone tips and stale
module headers are not valid provenance.

For Android x64 closure prebuilts, pass `android-x86_64` to
`fetch_skia_for_release.py`. It uses the identically named manifest key and
expects `build/android-gpu-x86_64/lib/Release/libskia.a`. With `android-x64`,
the plain fetch warns and skips the download. Keyed-cache mode fails.

The fetcher keeps each selector's archive layout in one table (`_PLATFORM_LAYOUT`), and `test_fetch_skia_for_release.py` pins both Android layouts and manifest keys. A new selector needs a row in the layout table and in `MATRIX_TO_MANIFEST`, or the fetch exits on an unknown selector.

Android source builds take one governed host lease per ABI for both Skia Ninja
and nested Dawn CMake. The Dawn-directory check must run after Ninja inside the
governed command because that graph can create `cmake_dawn`; set
`PULP_SKIA_ANDROID_DRY_RUN=1` to inspect per-ABI command receipts without an
Android toolchain.

A valid cached generation keeps headers and libraries together and carries both
the verified archive stamp and extracted-file digest receipt. An arbitrary
sibling checkout is not provenance: never use its mutable
`external/skia-build` directory as `SKIA_DIR`, and never mix one generation's
headers with another's libraries.

## Building from source (only when no cached libs anywhere)

`tools/build-skia.sh` builds the currently pinned chrome/m161 Skia+Dawn from source, which is slow
(tens of minutes). It passes the manifest's exact `skia_commit` to skia-builder
(`-revision`, so the builder ref must support it) and refuses to copy output
unless the built Skia and synced Dawn HEADs equal `skia_commit` / `built_dawn`;
the moving milestone branch only seeds the clone. skia-builder keeps its Skia
checkout and outputs under `external/skia-builder/build/` (`src/skia`,
`include`, `share`, `<platform>-gpu`), and that tree persists between runs, so
the script clears this run's outputs before building and publishes only them:
the result replaces `external/skia-build/build/` whole, staged in a sibling
directory and renamed into place, so another revision's slice never survives
beside the new one and a failed copy keeps the previous generation.
`PULP_SKIA_DRY_RUN=1` prints the resolved pins and builder command without
cloning anything. Prefer the release zip from
`danielraffel/skia-builder` (chrome/m161, see `external/skia-build/VERSION.md`)
or the immutable fetcher-owned cache generation above.

For m153, prove the provider exposes both new integration surfaces before a
product build:

```bash
python3 tools/scripts/verify_skia_m153_capabilities.py \
  --platform darwin-arm64 --skia-dir "$SKIA_DIR"
```

The directory must be the fetcher's exact stamped manifest generation. This
compile/links/runs `SkLogHandler` and a client `SkExecutor` subclass wired into
`skgpu::graphite::ContextOptions::fExecutor`; headers or unstamped local
libraries alone are not a pass.

m157 removed Skia's default executors (`SkExecutor::MakeFIFOThreadPool`,
`MakeLIFOThreadPool`, the default-executor factory), so threaded Graphite
pipeline compilation now always means a client-owned subclass. Compile that
subclass's translation unit **without RTTI** (`-fno-rtti`, MSVC `/GR-`):
skia-builder's official builds disable RTTI, `~SkExecutor` is the class's
key function, and so `libskia.a` emits no `typeinfo for SkExecutor`. An
RTTI-enabled subclass fails at link with that undefined symbol. Pulp leaves
`fExecutor` null today, so Graphite compiles pipelines inline on the render
thread; adopting an executor is a measured first-visible-frame decision, not a
toolchain one.
`SkLogHandler` is process-global and first-install-wins, while the executor must
outlive the Graphite context. Generic installation and executor policy are
Vellum-owned; a Pulp build should consume those contracts rather than install a
second global handler or duplicate context policy.

### Pulp does install a handler — into an empty slot only

Pulp's GPU diagnostics sink (`core/render/src/gpu_diagnostics.cpp`) installs its
own `SkLogHandler`, which reads as a violation of the consume-don't-install rule
above. It is a deliberate, bounded deviation, and these are the properties that
make it safe:

- **Never displaces.** The installer calls `SkLogHandler::GetInstance()` first
  and returns `declined_handler_present` when the slot is taken. A `SetInstance`
  that returns false (somebody won the race between the read and the write) is
  recorded as the same declined status, not retried. A host DAW or a Vellum
  build that owns the handler keeps it.
- **Off unless asked.** Installation is gated on `skia_log_bridge_enabled()`
  (tracing built in, or `PULP_GPU_LOG_BRIDGE`), so an ordinary product build
  installs nothing. The macOS GPU window host asks once, for a primary window
  only; a secondary window never does.
- **Bounded text copy.** An installed bridge also writes each record to the
  text log (`skia: [<severity>] …`), because the Perfetto event does not exist
  in a `PULP_TRACING=OFF` release build. Only the first `kSkiaLogTextLimit` (50)
  are copied; the rest are counted and reported once by
  `log_gpu_diagnostics_summary()`. Check the `GpuDiagnostics: skia_bridge=…`
  line a headless screenshot run prints before concluding Skia was silent.
- **Degrades, never breaks.** `PULP_RENDER_HAS_SK_LOG_HANDLER` requires both
  `PULP_HAS_SKIA` and `__has_include("include/utils/SkLogHandler.h")`, so a
  headers-only or pre-m153 tree compiles to `unavailable_no_skia`.
- **Additive to logging.** Dawn's callbacks still make their `runtime::log_error`
  calls; the sink adds Perfetto instant events beside them.

`tools/scripts/verify_skia_m153_capabilities.py` already does the same
GetInstance-then-conditionally-SetInstance dance, so the pattern is in-repo
precedent rather than a new local convention. The generic installation and
executor policy remain Vellum-owned; what Pulp claims is the empty slot when
nobody else wants it.

For a universal macOS generation, use `--platform darwin-universal --result
<receipt.json>` on an Apple-Silicon host. That is deliberately a dual-slice
gate: arm64 runs natively and x86_64 runs through explicit Rosetta, and the
single result binds both compile/link/run records to the exact universal asset,
generation receipt, probe source, and checkout SHA. A successful universal
product link alone does not prove these currently-unused m153 symbols exist in
both slices.

## Verify it's REALLY a GPU build (necessary AND sufficient)

Configure log must show BOTH:

```
-- Pulp: WebGPU (Dawn) enabled
-- Skia: found at <dir> (mac)
```

Then check the binary actually contains the GPU host (the CLAUDE.md GPU-host
gotcha — a CPU-only binary returns the non-overriding `MacWindowHost`, so
`set_design_viewport` / aspect-lock silently no-op):

```bash
nm build-gpu/examples/<app>/<app> 2>/dev/null | grep -q MacGpuWindowHost \
  && echo "OK: GPU host" || echo "FAIL: CPU-only"
# or for a packaged .app:  strings .../MyApp-Bin | grep -F "[gpu-host]"
```

A headless `render_to_png(root, w, h, scale, ScreenshotBackend::skia)` (or an
example's `--screenshot`) is the cheapest proof the Skia pipeline links + runs
without opening a window.

For terminal A4 native DPR measurements, a normal GPU build is insufficient:
configure a separate Release build with both `PULP_BENCHMARK=ON` and
`PULP_TRACING=ON`, then build only
`pulp-gpu-dpr-native-measurement` through `tools/ci/governed-build.sh`. The
producer opts into GPU timing on its public editor surface, refuses non-hardware
Dawn adapters, and reports incomplete when timestamp queries or authentic
counter evidence are unavailable. Its empirical timer floor is derived from
positive samples and must distinguish five baseline trials from five trials
with eight times the known GPU work; a quantized nonzero timer with no detectable
control is not valid measurement. Do not reuse this dev tracing build as a
shipping artifact.

## Gotchas (each cost real time)

- **Apple builds link a trimmed copy of `libskunicode_icu.a`.** The archive's
  embedded ICU data is 10.9 MB; `PulpSkiaIcuData.cmake` (called from FindSkia,
  `PULP_ICU_DATA_SUBSET=ON` by default) rewrites the `libicu.icudtl_dat.o`
  member into `build/pulp-skia-icu-subset/<key>/` with only the data the linked
  ICU code reads (4.9 MB). A Skia bump that changes the data object's layout
  makes the rewrite refuse and fall back to the full archive with a configure
  WARNING, and then `icu-data-subset-linked` / `plugin-footprint-PulpGain` fail:
  read the warning, do not just raise the budget. ICU fails **silently** when an
  item is missing (a Thai or CJK word break collapses to one segment, no
  error), which is why `pulp-test-icu-data-breaks` pins the full-data
  boundaries; a new ICU consumer (collation, time zones, number formatting)
  needs the policy in `tools/cmake/scripts/icu_data_subset.py` widened first.
  The rewrite also sets `MH_SUBSECTIONS_VIA_SYMBOLS` on the data object. The
  published object lacks it, and ld then keeps all the data in a binary whose
  ICU code was dead-stripped (`ld -why_live` reports `dont-dead-strip`).

- **Windows ARM64 keeps its `arm64/` slice; never flatten it.** FindSkia.cmake
  selects `build/win-gpu/lib/Release/arm64/` for an arm64-win target and refuses
  the flat path, so an ARM64 configure cannot link x64 archives.
  `fetch_skia_for_release.py` therefore preserves that subdir for
  `windows-arm64`, as it does for iOS (`_PRESERVE_ARCH_SUBDIR`). When the two
  disagreed, every windows-arm64 release leg failed configure with "Skia: Windows
  ARM64 archive slice is missing" (v0.966.0). Change the layout in both places
  together; `test_fetch_skia_for_release_extra.py` reads FindSkia to hold them
  in step. Windows x64 bundles may be flat or use a nested `x64/` directory.

- **Windows: `LNK2019 __imp_CompareObjectHandles` from `dawn_combined.lib(SharedFenceD3D12.cpp.obj)`.**
  Dawn's D3D12 shared fence calls `CompareObjectHandles`, which `kernel32.lib` does
  not import. Microsoft's docs name `Kernelbase.lib`, but the Windows SDK on the
  hosted runners has no such file (`LNK1181: cannot open input file 'kernelbase.lib'`
  on every target that links Skia), so `FindSkia.cmake` adds the `onecore` umbrella
  import library next to `dxguid` on the `skia::skia` interface. A target that links
  Dawn through its own path needs the same. Dawn calls it directly, so a runtime
  `GetProcAddress` lookup would mean patching Dawn. It surfaces only in targets that pull in the D3D12 device path (GPU compute,
  headless surface, renderer3d), which is why other Windows targets link fine.

- **Windows Skia archives can carry target-specific directories.** The
  `skia-builder` Windows ARM64 release stores `skia.lib` and
  `dawn_combined.lib` under `build/win-gpu/lib/Release/arm64/`. Windows x64
  releases can place them under `Release/x64/` or directly under `Release/`.
  `FindSkia.cmake` selects that directory from
  the target architecture and deliberately leaves `SKIA_FOUND=FALSE` when the
  ARM64 slice is absent; otherwise an ARM64 configure can silently become a
  CPU-only build. The target architecture comes from
  `pulp_windows_target_arch()` (generator platform, then
  `CMAKE_CXX_COMPILER_ARCHITECTURE_ID`), never `CMAKE_SYSTEM_PROCESSOR`. In a
  Visual Studio `-A` configure that is the host; Ninja has no `-A`, so an
  ARM-hosted x64 compiler must drive the x64 Skia auto-fetch/cache key and
  x64 wgpu-native asset as well. ARM64EC and ARM64X are distinct COFF
  machine modes and must consume matching `arm64ec/` or `arm64x/` producer
  slices; pure `arm64/` and flat x64 libraries are not compatible substitutes.
  When a matching Skia `dawn_combined.lib` exists, the consumer must also skip
  the incompatible wgpu-native FetchContent path because wgpu-native currently
  has no ARM64EC/ARM64X asset. Select the matching Skia Dawn provider and fail
  closed when that slice is absent. The regression is
  `tools/scripts/test_findskia_windows_arm64_slice.py`.

- **A failed `fetch_skia_for_release.py` is not always a bad pin.** The pinned
  archive is a few hundred megabytes from a release CDN, fetched fresh on lanes
  with no warm cache, so a single transient 5xx or dropped connection there fails
  the whole configure. The fetcher now retries that class with backoff, and when
  the GitHub release download URL still fails (or answers 403/404 at once) it
  fetches the same asset through the GitHub REST API asset endpoint, logging
  `trying the GitHub API asset endpoint` and then `Downloaded N bytes from
  https://api.github.com/...`. Before any of that, a valid cached generation
  under `--cache-root` is used with no network at all
  (`OK: immutable Skia cache generation ready`), so only cold hosts download. The API path uses `GITHUB_TOKEN` or `GH_TOKEN` when
  set and works without one. The macOS gate's sandboxed configure has no token,
  so there the fallback is anonymous and shares GitHub's limit of 60 API
  requests per hour per IP; an exhausted limit is reported as `GitHub API rate
  limit reached` with its reset time. The pinned sha256 check applies to either source. A
  failure that survives both names both sources, so read it literally: a 404 from
  both means the pin names a missing or revoked asset. An `OSError` is never
  retried or sent to the second source because it is usually a full disk rather
  than the network. Check free space before re-running a fetch that failed on
  write.

- **On a tartci gate VM the archive may come from the host, not the CDN.** When
  `TARTCI_ARTIFACT_CACHE` is set, the fetcher first copies
  `$TARTCI_ARTIFACT_CACHE/sha256/<pinned digest>` and logs `Copied from host
  artifact cache`; otherwise it logs `Downloaded N bytes from <url>`. The copied
  bytes are hashed like a download and a mismatch falls back to the network, so a
  pin bump is safe before the host cache holds the new archive: that job just
  downloads. To serve a new pin from the cache, run tartci's
  `scripts/artifact-cache.sh add --url <asset> --sha256 <pin>` on each host.

- **Release Skia archives require `SK_RELEASE` in every consumer, including
  Debug Pulp builds.** The published skia-builder libraries live under
  `lib/Release` and compile Skia's inline ref-counting code with release
  semantics. `FindSkia.cmake` therefore exports `SK_RELEASE` from the
  `skia::skia` imported target for every backend. Without it, a Debug Pulp
  translation unit can compile a derived `SkRefCnt` destructor with
  `SK_DEBUG`, while the archive's `internal_dispose()` uses release behavior;
  teardown then traps at `SkRefCnt.h:41` (`fRefCnt was 0`) even though ownership
  is correct. If a Graphite `Recorder` teardown hits that assertion, inspect
  the target's `INTERFACE_COMPILE_DEFINITIONS` before changing `sk_sp`
  ownership or destruction order. `tools/scripts/test_findskia_arch_assert.py`
  guards this imported-target ABI contract.
- **Generation receipts must use archive-path ordering, not host `Path`
  ordering.** Windows compares path case-insensitively while ZIP/POSIX member
  ordering is case-sensitive. A direct comparison can therefore report payload
  drift even when every extracted path, SHA-256, and byte count matches. Receipt
  sealing must canonicalize both projections by the serialized archive path; do
  not weaken the underlying path/hash/size identity checks.
- **Graphite drops any raster `SkImage` it is handed — it never uploads one on
  its own.** When Graphite meets a non-GPU-backed image while building a paint
  key it asks `Recorder::clientImageProvider()->findOrCreate()`, and Skia's
  default provider returns nothing; the draw is discarded, the draw call still
  reports success, and the only trace is
  `[skia] WARNING - Couldn't convert SkImage to a Graphite-backed
  representation`. That is why `SkiaSurface` installs
  `GraphiteImageProvider` (`core/render/src/graphite_image_provider.hpp`) on
  every Recorder it creates. `SkiaCanvas::ensure_gpu_image` pre-uploads at
  Pulp's own draw entry points, but it can only reach images Pulp constructs —
  a Skia module that decodes internally (`SkSVGDOM` turning
  `<image href="data:...">` into a raster image) bypasses it entirely. **If you
  add a code path that hands Graphite an image, do not add another manual
  pre-upload — the provider already covers it.** Raster is the control here: an
  asset that composites on the raster backend and vanishes on the GPU one is
  this class of bug, not a bad asset. Covered by
  `test/test_headless_surface.cpp` (`[headless-surface][image]` /
  `[headless-surface][svg]`), which asserts the asset's own pixels, since
  asserting the draw call returned true is exactly what missed it.
- **`SkPathBuilder::setFillType()` does nothing — pass the fill type to the
  CONSTRUCTOR.** The pinned bundle's headers and its compiled `libskia.a`
  disagree on `SkPathBuilder`'s member layout. `setFillType` and `fillType()`
  are defined *inline in the header*, so they touch `fFillType` at the offset
  the header computes (measured: byte 400), while `snapshot`/`detach` are
  compiled inside the library and read the offset it computes (byte 96). The
  setter is therefore accepted, the builder's own getter agrees with it, and the
  produced `SkPath` still comes out `kWinding` — every even-odd fill renders as
  a solid nonzero one with nothing logged. Use `SkPathBuilder b(fillType)` (or
  `SkPath::makeFillType` on an already-built path); both are library-compiled
  and write the field the library reads. `SkPath::setFillType` is a different
  method and is unaffected. The library object is the *smaller* of the two (it
  touches 115 bytes against the header's 424), so this drops writes rather than
  overrunning memory — but treat **any** header-inline `SkPathBuilder` accessor
  that touches a member (`fillType`, `setIsVolatile`, `isEmpty`) as unreliable
  until the bundle's headers and libraries are re-cut from one revision.
  `external/skia-build/VERSION.md` notes the macOS slices come from a separate
  a milestone-specific min-OS re-cut while `include/` is the shared drop, which is the
  likely origin. To re-measure after a Skia bump: construct at one fixed address
  via placement new (two `SkPathBuilder`s at different addresses differ at byte
  0 because `STArray` holds a pointer into its own inline buffer, which
  confounds a naive diff).
- **Skia raster FALLS BACK to CoreGraphics when libs are absent.** In a CPU-only
  build, `render_to_png(..., ScreenshotBackend::skia)` produces **byte-identical
  output to CoreGraphics** (silent fallback). So a "Skia re-render" proves
  nothing on a headers-only checkout, and any widget that relies on a Skia/GPU
  shader (e.g. `Canvas::draw_waveform`'s area fill) shows nothing on CPU — draw
  such fills with raster primitives (`fill_rect`/strokes) if they must render on
  both paths. Confirm Skia is real (`MacGpuWindowHost` present) before trusting a
  `skia`-backend render.
- **Don't mix GPU and CPU build dirs.** Keep `build/` CPU for the deterministic
  CoreGraphics visual-regression goldens (gallery / per-component) and a
  separate `build-gpu/` for GPU work. Reconfiguring `build/` with `SKIA_DIR`
  flips the default screenshot backend and will drift those goldens.
- **Reconfigure after adding a target.** A new example/subdirectory needs
  `cmake -S . -B build-gpu …` again before `--build --target <new>` ("No rule to
  make target").
- **Never launch-then-kill a headless GPU window.** Killing a headless
  Metal/Dawn process wedges the GPU for the rest of the session (see the
  `verify-gpu-ui-via-skia-raster` memory). Verify with `render_to_png(skia)` /
  `--screenshot` and the `MacGpuWindowHost` symbol check; let a human launch the
  live window.
- **First GPU link is slow-ish** (~45s here for the view lib + Skia/Dawn link),
  but subsequent incremental builds are fast.
- **Linux release-path `RawPtrBackupRefImpl` / `PartitionAddressSpace::setup_`
  link failures mean the Skia bundle omitted Chromium PartitionAlloc support.**
  Current milestone Linux archives can reference Chromium BackupRefPtr /
  PartitionAlloc symbols from `libskia.a(libskia.SkSLParser.o)` even though the
  standalone `skia-builder` bundle does not ship a `partition_alloc` archive.
  `FindSkia.cmake` inspects `libskia.a` with `CMAKE_NM`; when those symbols are
  unresolved and no bundled Skia archive defines them, it appends
  `pulp-skia-chromium-raw-ptr-compat` after the Skia archive group. The source is
  `core/canvas/src/skia_chromium_raw_ptr_compat.cpp` in-tree and is installed to
  `src/pulp/canvas/` for SDK consumers. If the failure returns, confirm the
  install-layout regression `cmake-pulp-install-skia-compat-source` passes and
  inspect the release asset with `nm -uC libskia.a | rg
  'RawPtrBackupRefImpl|PartitionAddressSpace::setup_'`.
- Link an object library behind `skia::skia` (or any IMPORTED target) only with
  `pulp_link_objects_behind` from `tools/cmake/PulpLinkObjects.cmake`. A bare
  `$<TARGET_OBJECTS:...>` on the imported target stops the configure at the first
  `check_cxx_source_compiles` that requires it, because the scratch project has no
  such object target. `cmake-pulp-link-objects-behind-imported` holds this on
  every platform.
- **Windows: exceptions thrown behind the Skia/Dawn archives.** The archives are
  built with `_HAS_EXCEPTIONS=0`, where MSVC's standard exception classes have
  another layout under the same names, and the linker keeps the first copy it
  reads. `FindSkia.cmake` therefore links `tools/cmake/windows_std_exceptions.cpp`
  as an object file, which comes before every library. Without it, a library
  linked after `dawn_combined.lib` loses the text of a `std::runtime_error` or
  crashes when it catches a `std::bad_variant_access`. The ctest
  `cmake-pulp-windows-std-exceptions` covers it and says when it can go. It runs
  nightly in `cross-platform-check.yml`; `windows-cli-compile.yml` runs the same
  test on pull requests that reach the Windows CLI, `tools/cmake/` included. The
  source is the same file as Vellum's `gpu-runtime/src/windows_std_exceptions.cpp`:
  change both together (a digest in `test_vellum_closure.py` fails otherwise), and
  remove both when https://github.com/Generous-Corp/vellum/issues/1568 is done.
  The Vellum export leaves this one file out.
- **The `external/skia-build/build` symlink loop → Shipyard tree-drift.** This
  path is materialized per-machine (a symlink into the shared
  `~/.cache/pulp/skia-build` cache) and is **untracked + `.gitignore`d as of PR
  #5588** (`4cd76c0f5`). Before that fix it was *tracked* with a machine-specific
  absolute target that formed a two-way self-referential loop across worktrees;
  at CMake configure, `PULP_SKIA_AUTOFETCH` deletes the looped/dangling symlink to
  repopulate, which `shipyard run/pr/ship` sees as `working tree changed during
  shipyard run (stage=configure)` / `D external/skia-build/build` and fails
  validation — so the local macOS lane never posts its required `macos` status and
  the PR stays BLOCKED. Symptoms if you still hit it on a **pre-#5588 checkout**
  (the stale tracked symlink lingers until you pull main + let autofetch
  re-materialize): repoint the PRIMARY checkout's `external/skia-build/build` at a
  real cache — `ln -sfn ~/.cache/pulp/skia-build/build external/skia-build/build` —
  every worktree's symlink chains through the primary, so that one fix resolves all
  of them. `--allow-tree-drift` exists only on `shipyard run` (not `pr`/`ship`), so
  fixing the symlink is the durable answer, not suppressing the guard.

## Emscripten / wasm: the slice is **Ganesh on WebGL2**, not Graphite/Dawn

The one platform where the sentence at the top of this skill ("Pulp's GPU path
is Skia Graphite over Dawn") is **false**. The `wasm-gpu` slice published by
skia-builder contains **zero** `wgpu` symbols and no `libdawn_combined.a`, so
`SK_GRAPHITE` / `SK_DAWN` must NOT be defined there — `FindSkia.cmake`'s
Emscripten arm defines `SK_GANESH` + `SK_GL` instead, and
`tools/scripts/verify_wasm_skia_slice.py` asserts that invariant so a future
slice that quietly changes backends fails the CI lane instead of a demo page.
Everything Ganesh-specific is confined to `core/render/src/skia_surface_ganesh.cpp`;
nothing above the render boundary knows the backend.

Consequences worth knowing before you debug for an hour:

- **WebGL2 has no compute shaders.** There is no GPU-compute path in wasm at
  all. GPU *audio* is not, and cannot be, in the browser on this slice — it
  would need WebGPU (emdawnwebgpu) in a worker. Never describe the browser lane
  as GPU-accelerated DSP; it is a GPU-rendered UI over CPU DSP.
- **No skottie/sksg in the wasm slice** — its `libskottie.a` leaves `skjson::*`
  undefined and the zip ships no jsonreader/skresources archive. `PULP_LOTTIE`
  cannot be enabled for wasm.
- **Emscripten also sets `UNIX=1`.** The `elseif(EMSCRIPTEN)` arm in
  `FindSkia.cmake` MUST precede the `UNIX` arm, or the probe looks for
  `build/linux-gpu/` and reports Skia missing — which, per the top of this
  skill, silently degrades to a CPU-only build rather than erroring. Same
  ordering hazard applies to any new platform arm.

### Opt-in Wasm SIMD archive

Set `PULP_WEBUI_SKIA_SIMD=ON` and point `SKIA_DIR` at the verified
`wasm-gpu-simd` release archive root. The browser build selects the complete
slice under `build/wasm-gpu-simd/lib/Release` and links with `-msimd128`.
Use the scalar and SIMD archives from the same release for comparisons.

### Landmine: no `SK_TRIVIAL_ABI` → a silently **trapping** link

The wasm slice is built by gn with `is_trivial_abi=true`. That flag changes the
calling convention of `sk_sp<T>` (and friends) — the callee, not the caller,
destroys the argument. If Pulp's TUs compile **without** `SK_TRIVIAL_ABI`, the
two sides disagree about who runs the destructor, and `wasm-ld` does not error:
it links a **trapping stub** for the cross-boundary call. The failure surfaces at
runtime as the first frame dying with a bare, context-free:

```
RuntimeError: unreachable
```

No symbol, no stack, nothing to grep. `SK_TRIVIAL_ABI` is now an INTERFACE
define on the `skia::skia` target for the Emscripten arm. If you ever see a bare
`RuntimeError: unreachable` on the first paint of a wasm build, check that define
**before** you suspect your own code. Any new ABI-affecting gn flag in the slice
needs the same treatment.

### Landmine: `SkFontMgr_New_Custom_Empty` returns a **non-null, glyph-less** fontmgr

Emscripten's font manager is the pathological case for every "do we have fonts?"
guard you would naturally write:

- it is **not null**, so a null-check passes;
- it reports **1 family with 1 face**, so a `countFamilies() > 0` guard passes;
- and that face has **no glyphs**, so every string measures at **zero width**.

The result is text that silently lays out to nothing — no error, no warning, just
an empty UI that looks like a layout bug. **Do not probe font-DB usability by
counting families or null-checking the manager.** Probe it by asking for an
actual glyph:

```cpp
// Usable iff a real typeface maps a real character to a real glyph id.
const bool usable = typeface && typeface->unicharToGlyph('A') != 0;
```

`core/canvas/src/text_font_context.cpp` does this now. The same trap applies to
any host that hands you an "empty" custom fontmgr, not just wasm — bundled fonts
must be registered and then *proven* to draw.

## One Dawn per process: run the binding census

A process must hold at most one Dawn. Two copies (a statically linked Dawn in
Pulp's standalone or GPU host plus Vellum's `libvellum-skia-dawn-provider.dylib`,
for example) each keep their own proc table and device, and nothing fails at
link time. `tools/scripts/dawn_binding_census.py <artifact>...` reads every
image an artifact brings into a process (bundle images plus every non-system
library they load) and fails when more than one defines Dawn, when a plug-in
bundle's executable exports its Dawn instead of hiding it, or when an image
other than the bootstrap calls `dawnProcSetProcs`. Local symbols count, so a
hidden static Dawn is seen; a stripped one is not. Acceptance item 6a runs it
over the editor-host slice. It caught Pulp's standalone host linking its own
Dawn beside Vellum's provider in a UI-package Standalone; that Standalone now
links the view-free `pulp::standalone-contract`, so the provider's is the only
Dawn there. Anything that links Pulp's view or render stack into a UI-package
artifact brings that second Dawn back.

The in-tree Vellum UI mode (`PULP_UI_FROM_VELLUM_IN_TREE`) has the same hazard
at configure time. Its owner walk (`_pulp_vellum_check_gpu_runtime_owners`)
refuses a binary that reaches both Pulp's static device layer and a Vellum-backed
name. In the mode `pulp-gpu-device` is not that static layer: core leaves the
device out and the in-tree integration links it to `Vellum::SkiaDawnProvider`,
which exports the gpu_runtime:: API and the wgpu C API from the same pinned
gpu-runtime build. The walk classifies `Pulp::gpu-device` and `Pulp::gpu-audio`
by what their link closure reaches, so a plug-in with the Vellum editor and GPU
audio has one device, and `cmake-gpu-audio-sdk-consumer` proves it with `nm` on
the installed-SDK plug-in. Two things follow:
- The provider exports `gpu_runtime::register_native_dawn_bootstrap`,
  `gpu_runtime::native_dawn_revision` and
  `vellum::graphics::dawn_bootstrap_is_registered`, but keeps
  `gpu_runtime::register_dawn_bootstrap`, `gpu_runtime::dawn_bootstrap_is_registered`
  and Dawn's native API (`dawn::native::*`, `dawnProcSetProcs`,
  `dawn::native::metal::GetMTLDevice`) internal. The Dawn shared-I/O provider
  is built in the mode against only the exported names
  (`PULP_GPU_AUDIO_DAWN_FROM_PROVIDER`): it installs Dawn through the native
  bootstrap, whose `true` already means the registry is ready (core may not
  include `vellum/graphics/dawn_bootstrap.hpp`, so the Vellum query is not
  used), creates its instance with `wgpu::CreateInstance`, gates readable
  success on its device-lost flag and the queue and scope results instead of
  `IsDeviceLost`, refuses `proc_table_override_for_testing`
  (`proc_override_unsupported_on_provider`), and the native Metal observer
  configures a surface on a `CAMetalLayer` of its own and reads the device Dawn
  set on it (never a similar device from enumeration). `PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF`
  is refused in the mode: its probes need that interposer and Pulp's own Dawn.
  `pulp-wgsl-validate` keeps validating shaders there on its own static
  gpu-runtime device and Dawn, linked by the in-tree integration: it is a build
  tool that links no UI, so it holds one device layer of its own.
- `pulp-gpu-device` links neither Pulp's Skia nor wgpu-native in the mode; it
  keeps `PULP_HAS_SKIA`/`PULP_HAS_DAWN` and compiles against the provider's
  headers. Linking Skia there carried `libdawn_combined.a` into every binary
  linking the device layer, and that archive's `wgpuCreateInstance` (a
  `dawn_proc` stub whose table nobody installs) won over the provider's, so
  Dawn calls returned null. `nm -gU <binary> | grep _wgpu` must be empty.
  `gpu-runtime-installer-topology` checks it (`--mode vellum-provider`).
- The provider leaves Dawn's proc table to the host: nothing GPU initializes
  until someone registers gpu-runtime's native bootstrap or an installer. In
  the mode `pulp-gpu-device` registers the provider's native bootstrap
  (`gpu_runtime::register_native_dawn_bootstrap({})`) as each image loads
  (`core/render/src/gpu_provider_dawn_bootstrap.cpp`, kept on the link line by
  the `_pulp_gpu_provider_dawn_bootstrap_anchor` `-u` option). GpuSurface and
  GpuCompute are the provider's classes there, so no Pulp code runs on their
  create path and nothing lazier is possible without a hook. The Vellum-backed
  `Pulp::render` carries the device layer, so a consumer linking only
  `Pulp::render` gets it too (`pulp-test-gpu-render-only-consumer`).
- **Never store a Pulp code address in gpu-runtime's proc-installer slot from
  library code.** Pulp plug-ins built against one SDK share one provider image
  (same `@rpath` install name), so the slot is process-wide and a plug-in image
  can unload before any device exists (a DAW scan, a reload); an installer
  pointing into it then crashes the next plug-in. The load-time registration is
  provider code acting on provider data. `pulp-test-gpu-provider-image-unload`
  loads, unloads and loads two images to prove it. A host's own installer
  (`pulp::render::set_dawn_proc_installer`, the gpu-runtime setter) still decides
  for every Dawn object even though the bootstrap registered first
  (`pulp-test-gpu-proc-installer-host-policy`).
- GPU audio's shared-I/O provider, which creates its Dawn instance directly,
  goes through `ensure_dawn_procs()` like everything else. The registry accepts
  a later bundle registration of the same revision. Never give a test its own
  static-init bootstrap: that is what hid the missing bootstrap, since GPU NAM calls the
  public API, not GPU audio's seam. GPU tests ask the OS
  (`test/support/gpu_device_expectation.hpp`) and fail on real hardware when a
  device is expected but missing.
- Pulp's gpu-runtime log, trace and Skia log hooks are not built in the mode,
  because the provider installs Vellum's. A Pulp hook would replace them.
- Neither `pulp-gpu-device` nor `pulp-gpu-compute` links Pulp's Skia, Skia's
  Dawn or wgpu-native in the mode. They keep `PULP_HAS_SKIA`/`PULP_HAS_DAWN` and
  compile against the provider's headers. A static Skia beside the provider
  puts `libdawn_combined.a` in the binary, and its `dawn_proc`
  `wgpuCreateInstance` (a stub whose table nobody installs) wins over the
  provider's export, so every Dawn call returns null. Counting definitions does
  not show it: check which image `wgpuCreateInstance` resolves to (`dladdr`), as
  `cmake-gpu-audio-sdk-consumer` does.
- A consumer that links `VellumGpuRuntime::Device` directly beside
  `Pulp::gpu-audio` or `Pulp::gpu-device` is refused in such an SDK (two device
  layers). Link the Pulp names only; they are the provider's device there.

Still, the native GPU tools that render are not defined in the mode: the
health probes (`tools/cli/gpu_health`) render through Pulp's 2D renderer and,
with scene3d, the scene layer; the renderer probe recipes and DPR measurement
(`tools/cli/gpu_probe`) drive the 2D renderer and view widgets. The compute and
STFT recipes (`pulp::tool-gpu-compute-recipes`) reach only `pulp::gpu-device`
and `pulp::gpu-audio`, which in the mode are Vellum's provider library, so
`pulp-cpp` loads that library (one device layer) and the walk passes. The
installed CLI finds it through an install rpath into the bundled Vellum SDK
(see the `cli-maintenance` skill). It reaches no Vellum-backed UI name; keep it
that way, or the CLI starts loading Vellum's view libraries too. The probe model's callable flags come
from the same predicate as the targets (`PulpGpuProbeCapabilities.cmake`), so
the mode reports only the renderer recipes unavailable, without changing the
recipe IDs. With the GPU on, the mode also refuses to
configure while any consumer still links a skipped UI target; the refusal lifts
once the scan finds none. Targets that stay defined but do not build in the
mode (`PULP_VELLUM_IN_TREE_UNBUILT_TARGETS`) and everything that depends on one
are set EXCLUDE_FROM_ALL; a target that starts building must leave that list, or
`all` never builds it. `gpu-device-link-closure` writes `render.present 0` there
and still runs every device rule. A target with no link interface
reads back as `<name>-NOTFOUND`; the walk skips it rather than queueing it, or
the queue reads false and the walk ends before a later owner.

The GPU health check splits the same way. Its compute probe, result rules and
report (`pulp::tool-gpu-health-compute`, `gpu_health/src/health_check.cpp`)
reach only `pulp::gpu-device`, so the mode builds them into `pulp-cpp`, and
`pulp doctor gpu` runs the compute probe there. Only the Renderer3D and
Skia/Graphite probes (`pulp::tool-gpu-health-probes`) stay out of the mode.
`pulp::gpu-device` keeps `PULP_HAS_DAWN` private, so the compute library defines
it itself when Skia (and with it Dawn) is present; without that, the probe
compiles to `gpu_compute_not_built` and reports unavailable on every host.

`PULP_GPU_RUNTIME_PREFIX` (an extracted gpu-runtime archive instead of the
source build) finds the package from the root `CMakeLists.txt`, after
`core/platform` and the other subsystems are added. Imported targets are local
to the directory that creates them, and a subdirectory added earlier does not
see them, so `pulp-platform`'s link to `VellumGpuRuntime::DeviceApi` failed at
generate in every mode. `PulpGpuRuntime.cmake` now makes the targets that find
added global (`pulp_promote_imported_targets_global`). The installed SDK's
`PulpConfig` does not: a consumer may find Pulp in sibling directories, and a
global target would collide with the next one's definition.

## GPU bundles MUST be relocatable (the libwgpu_native.dylib rpath footgun)

## Start debugging from the installed recipe catalog

Use `pulp gpu recipes list --json` or an exact `--symptom` filter before
choosing a probe. The catalog always explains all four canonical workflows,
while `callable` is derived from the matched native registry. In particular,
Three.js metadata can be visible in a QuickJS release without claiming that
the V8-only recipe can run. `pulp_gpu_recipes` is the read-only MCP equivalent;
it projects the linked CPU-only model directly, so GPU-disabled installations
do not need a sibling `pulp-cpp` merely to discover the catalog. GPU-disabled
builds report every execution recipe non-callable, and Renderer3D stays
non-callable until Scene3D is compiled.
use CLI `recipes scaffold` only when an explicit local evidence workspace is
wanted. Run two baselines and the seeded negative control before treating a
pass as useful localization evidence.

The Catch2 native-recipe suite deliberately skips when no real adapter is
available; this keeps GPU-less build lanes viable and is not terminal evidence.
For fail-closed real-work proof, build and run the EXCLUDE_FROM_ALL
`pulp-gpu-probe-native-acceptance` and
`pulp-gpu-probe-stft-native-acceptance` executables on a suitable host, then
validate the digest-bound receipt with `gpu-probe-current-acceptance`. Those
surfaces reject unavailable evidence. There is no compile-time
`PULP_GPU_PROBE_REQUIRE_WORK` policy branch in the portable unit suite.

**Skia-on builds no longer link wgpu-native.** `core/render` links the `webgpu`
target only when the renderer has no Skia Dawn archive; with Skia's static Dawn,
every WebGPU call binds inside the image to that Dawn, and staging/build-info read
the same decision (`pulp_wgpu_runtime_linked`), so a Skia-on bundle neither ships
nor loads `libwgpu_native.dylib`. That also removes a per-process hazard: dyld
shares one `@rpath/libwgpu_native.dylib` by install name, so two Pulp plug-ins in
one host used to run on whichever copy loaded first. The link-floor ctest
`native-ui-link-floor-artifacts` asserts Dawn present and wgpu-native absent, with
a positive control that really loads it. Gotcha: a reused build dir that once
staged the dylib still has it in each bundle until that target relinks;
`pulp_stage_runtime_dependencies` removes it POST_BUILD, so rebuild the bundle
rather than trusting an old one. Gotcha: whether Skia supplies Dawn is ONE
recorded decision, the cache variable `PULP_SKIA_PROVIDES_DAWN` that FindSkia
sets through `tools/cmake/PulpSkiaDawnProvider.cmake`; choose wgpu-native with
`pulp_gpu_links_wgpu_native()`, and take the archive path from
`PULP_SKIA_DAWN_ARCHIVE`. Never re-derive either from `DAWN_LIBRARY`: that is a
normal variable a nested scope may not see (an `EXISTS` test then links
wgpu-native beside Skia's Dawn), and a NOTFOUND-sentinel compare treats a stale
path as a present Dawn. `cmake-pulp-skia-dawn-provider` scans every CMake file
for such a condition. The rpath
guidance below still applies
to a no-Skia (wgpu-native fallback) build and to any other bundled runtime dylib
(V8).

A GPU plugin/app built without Skia's Dawn links `libwgpu_native.dylib`. The upstream WebGPU FetchContent
copies the dylib INTO the bundle's `Contents/MacOS` but rpaths the binary only at
the **build cache** (`~/Library/Caches/Pulp/fetchcontent-src/.../lib`). On the
build machine that path exists, so the build, codesign, notarize, `auval`,
`pluginval`, and even loading in a *local* DAW all PASS — a **false pass**.
Copied to any other Mac (or after the cache is cleared) the dylib isn't found:

- standalone app crashes at launch — `Library not loaded: @rpath/libwgpu_native.dylib`
- AU/VST3/CLAP show no editor / "couldn't load" in the DAW

Pulp's `@loader_path`-adding override only runs on the installed-SDK path, so
**source-built example/plugin bundles do NOT get it automatically.** Fix + guard
every distributable GPU bundle target with `PulpBundleRelocatable.cmake`:

```cmake
include(${CMAKE_SOURCE_DIR}/tools/cmake/PulpBundleRelocatable.cmake)
pulp_make_bundle_relocatable(MyPlugin_CLAP)      # bakes @loader_path (BUILD_WITH_INSTALL_RPATH)
pulp_validate_bundle_relocatable(MyPlugin_CLAP)  # POST_BUILD: FAILS the build if not self-contained
```

`tools/cmake/scripts/check_bundle_relocatable.py <bundle> --strict` is the
standalone validator (reads the Mach-O dependency graph — stronger than the
string-based `check_portable_binary.py`). It rejects every non-system dependency
outside the bundle closure, not only unresolved `@rpath` entries:
`@loader_path` and `@executable_path` must normalize inside the bundle and name
an existing file, while absolute external paths fail. Any copied runtime closure
must also be signed, hash-pinned, and included in the immutable launch snapshot.
Wire the validator into `pulp ship` / CI too.

`pulp_add_plugin(... FORMATS AU)` now adds `@loader_path` to the AU target
without replacing any engine-specific build rpaths, then runs the strict
relocatability validator after linking. Sanitizer builds are the one deliberate
exception: their compiler-injected `libclang_rt.*_dynamic.dylib` remains in the
Xcode toolchain and is accepted only when CMake detects `PULP_SANITIZER` and
passes `--allow-toolchain-runtime`. Do not pass that flag to release/package
validation; the validator's default must continue to reject the same external
runtime.

**Definitive manual proof** that a bundle is self-contained — hide the build
cache and confirm it still loads (this is what a string/auval check can't tell
you):

```bash
CACHE=~/Library/Caches/Pulp/fetchcontent-src/wgpu-macos-aarch64-*/lib/libwgpu_native.dylib
mv "$CACHE" "$CACHE.hidden"
python3 -c "import ctypes; ctypes.CDLL('.../MyPlugin.clap/Contents/MacOS/MyPlugin')"  # loads?
mv "$CACHE.hidden" "$CACHE"
```

The other macOS formats that `pulp_add_plugin` builds (VST3, CLAP, LV2, AAX,
Standalone, the AUv3 framework and host app) run the same check through
`_pulp_check_format_bundle()`. A library missing from the bundle always fails; an
absolute path outside it only warns unless `PULP_STRICT_PORTABLE=ON`, so a local
build may still use a Homebrew dylib. In these formats, though not in the AU, the
check runs after the project's own `POST_BUILD` steps, so a library copied there
counts. `error: libX.dylib is missing from the
bundle` means nobody registered the library: call
`pulp_register_macho_linked_runtime_dependency_target(<target>)` before the
plug-in target exists.

`otool -l <binary> | grep -A2 LC_RPATH` should show `@loader_path`, NOT a
`/Users/.../Caches/...` path. Caveat for V8/other-dylib plugins: prefer an
additive `install_name_tool -add_rpath @loader_path` over
`BUILD_WITH_INSTALL_RPATH` (which drops ALL auto build rpaths) — see the note in
`PulpBundleRelocatable.cmake`.

## macOS x86_64 + universal builds (G3)

Pulp builds macOS **arm64, x86_64, or universal (`arm64;x86_64`)**. Select with
`-DCMAKE_OSX_ARCHITECTURES` — the whole toolchain keys off the **TARGET** arch,
never the host `CMAKE_SYSTEM_PROCESSOR` (which reports the build machine and is
wrong for a cross/Intel build on Apple Silicon).

- **Three Skia slices, per-slice caches.** skia-builder publishes `mac-arm64`,
  `mac-x86_64`, and `mac-universal` (all three pinned in
  `tools/deps/manifest.json` → Skia `release_assets`; the old
  `PulpDependencies.cmake` comment "the only published mac asset" was false).
  Each slice's `libskia.a` flattens to the SAME path
  (`build/mac-gpu/lib/Release/libskia.a`), so the autofetch uses **per-slice
  immutable cache generations** under the configured cache root, keyed as
  `<matrix-platform>-<asset-sha256>-<receipt-schema>` — a mutable shared directory would
  silently reuse a wrong-arch archive after an arch switch.
  `fetch_skia_for_release.py` matrix keys: `darwin-arm64` / `darwin-x64` /
  `darwin-universal`. Legacy `~/.cache/pulp/skia-build*` directories are not
  valid inputs unless repopulated through the current fetcher into a stamped,
  receipt-bound generation.
- **Every manifest `mac-*` key resolves the universal archive.** `mac-arm64`
  and `mac-x86_64` both point at `skia-build-mac-universal-gpu-release.zip`,
  because gpu-runtime's renderer lock pins that one macOS asset's Dawn and every
  macOS build forwards its device layer to gpu-runtime. The thin x86_64 archive's
  objects match the universal x86_64 slice byte for byte, but its `.a` digests do
  not, so selecting it fails every Intel configure with "libdawn_combined.a does
  not match the lock". `audit.py --strict` refuses a `mac-*` key with another
  digest.
- **FindSkia fails LOUD on an arch mismatch.** If `SKIA_DIR` points at the wrong
  slice, `FindSkia.cmake` FATALs at configure time (`lipo -archs` vs
  `CMAKE_OSX_ARCHITECTURES`) with "architecture mismatch … missing: <arch>" —
  one actionable error instead of a wall of ld64 "building for macOS-x86_64 but
  linking arm64" warnings + hundreds of undefined symbols.
- **FindSkia also fails LOUD when an archive requires a newer macOS than the
  consumer target.** A matching architecture is insufficient: ld64 only warns
  when an object inside `libskia.a` or `libdawn_combined.a` carries a newer
  `LC_BUILD_VERSION`, leaving a deceptively successful bundle. Configure now
  runs `pulp_assert_macos_archive_floor` over every archive member and rejects
  a floor above `CMAKE_OSX_DEPLOYMENT_TARGET`. If this fires, select/rebuild the
  correct published slice or raise the product floor deliberately; do not
  suppress the check or trust the link warning. The focused regression is
  `test/cmake/test_macos_archive_floor.cmake`.
- **wgpu-native has NO universal dylib.** For a universal build, Pulp fetches
  BOTH pinned mac wgpu zips, `lipo -create`s them, and — **REQUIRED** —
  `codesign -f -s -` re-signs the fat dylib (`PulpWgpuUniversal.cmake`, wired
  from `PulpDependencies.cmake`). The re-sign is not optional: a raw `lipo`
  output fails `codesign --verify` ("code object is not signed at all") because
  the per-slice adhoc linker signatures don't merge, and an unsigned arm64
  dylib is **killed at load**. `LC_ID_DYLIB` is already `@rpath/…` and the dylib
  has no `LC_RPATH`, so the `@loader_path` relocatable contract above still holds.
  A download that receives nothing for 60 seconds fails the configure with
  "failed to download"; it is not retried, so configure again.
  The two slice digests are not in that file: it reads them from the
  `wgpu-native` row of `tools/deps/manifest.json` (`artifacts`), the same pins
  the single-slice path verifies through `PulpWgpuNative.cmake`. A missing or
  stale slice digest there fails configure for universal builds only, so a
  wgpu-native bump must re-record every asset, not just the host's.
- **No universal libv8.** `PULP_JS_ENGINE=v8` + a universal target is a hard
  `FindV8.cmake` FATAL (v8-builder ships only thin mac slices). Use quickjs/jsc
  for universal, or lipo two thin V8 builds yourself.
- **Ship the arch gate on distributable bundles.** Alongside
  `pulp_validate_bundle_relocatable`, add
  `pulp_validate_bundle_architectures(<target> [ARCHS "arm64;x86_64"])`
  (`PulpBundleRelocatable.cmake`). POST_BUILD it asserts `lipo -archs` == the
  requested set AND `codesign --verify` on the main binary AND **every embedded
  dylib** (`libwgpu_native.dylib`, `libv8.dylib`) — catching a thin embedded
  dylib in an otherwise-universal bundle (crashes on the missing arch) and an
  unsigned fat dylib. Standalone validator:
  `tools/scripts/check_bundle_architectures.py <bundle> --archs arm64,x86_64 --strict`.
- **Min-OS floor is the MAX across requested arches** (`PulpMinOs.cmake`, no
  longer hardcoded to `macos-arm64`). Both arm64 and x86_64 slices stamp
  Skia/Dawn minos 13.0; the real cross-SDK floor is libc++ 13.4 (the macOS 15.4
  SDK gates the floating-point `std::to_chars` overloads reached by
  `std::format`), arch-independent — so arm64, x86_64, and universal all pin
  **13.4**
  (`tools/deps/min_os.json` `macos-arm64` + `macos-x64`, MEASURED with
  `measure_min_os.py --measure`, never hardcoded).
- **Ships `experimental`.** GitHub VMs have no representative Intel GPU and
  Rosetta caps SIMD at SSE4.2/AVX2, so Metal-on-Intel-GPU and AVX3 dispatch are
  unverified until a real Intel smoke — the support-matrix `experimental` note.

## Embedding Pulp as a submodule (standalone plugin repos)

When Pulp is consumed via `add_subdirectory(pulp)` from another repo (a
standalone plugin like pulp-gpu-nam that pins Pulp as a git submodule),
`CMAKE_SOURCE_DIR` is the **consumer's** root, not Pulp's. Anything that resolves
Pulp-relative paths off `CMAKE_SOURCE_DIR` breaks — including `FindSkia.cmake`'s
`external/skia-build` autodiscovery, which would look under the consumer repo and
silently fall back to no-Skia (CPU-only host, no GPU). Pulp now keys these off
`PULP_ROOT_DIR` (a `CACHE INTERNAL` set to Pulp's own source dir in the root
`CMakeLists.txt`) so submodule builds find the prebuilt Skia libs. If a submodule
GPU build comes out CPU-only, confirm `PULP_ROOT_DIR` points at the Pulp checkout
and that `external/skia-build/*-gpu/lib/Release` (or `SKIA_DIR` env) is populated
there — a headers-only submodule checkout hits the same locked-raster trap as the
in-tree case above.

## Lottie / skottie in the bundle

The Skia bundle links `skottie` + `sksg` + `svg` via `FindSkia.cmake`'s glob, but
skottie also needs `SkJSON` (`libjsonreader.a`) + `skresources` to actually link.
Bundles before Skia chrome/m151 shipped skottie's headers/archive but omitted
those, so the opt-in `PULP_LOTTIE` try-link in `core/canvas/CMakeLists.txt`
auto-disabled (LottieView degraded to a no-op). **chrome/m151 onward ships
`libjsonreader.a` (SkJSON) + `libskresources.a`**, so the try-link now succeeds
and `LottieAnimation` composites real frames. `PULP_LOTTIE` stays default OFF
(it retains skottie in the binary); the macOS CI lane builds it ON for coverage
(`test_canvas.cpp` pixel-tests the render, `test_lottie_view.cpp` the playback).
If Lottie silently no-ops, check the configure line for
`Pulp: PULP_LOTTIE requested but this Skia bundle cannot link skottie` — that
means a pre-m151 (or otherwise skjson-less) bundle.

## When to reach for this

Any time GPU rendering "isn't working", a window looks CPU-ish (no aspect-lock,
dark fill past the design surface), a `skia`-backend screenshot looks identical
to CoreGraphics, you need a live GPU window of native UI (e.g. the
`ink-signal-showcase` / `gpu-demo` examples), or a GPU plugin/app loads on the
build machine but crashes / shows no UI on another Mac (the dylib rpath footgun
above).

## A3 first-visible evidence

GPU startup health has two independent axes. `dropped_event_count` and
`truncated` describe capture integrity; `missing_trace_categories` describes
instrumentation coverage. Never turn a missing Vellum event into loss or a
zero-valued duration. Visible Standalone/DAW/Forge campaigns bind
`native-compositor-presentation`; only the constrained headless campaign binds
`headless-capture-complete`. The closed A3 verifier permits nullable causal
fields only for passing no-change or a budget-miss investigation with every
missing event, argument, interval, and transferred route named.

Run real roles through `tools/scripts/gpu_first_visible_a3_campaign.py
run-role`. Its adapter request fixes the role endpoint and requires 10 cold plus
10 warm trials with explicit lifecycle, process, and cache provenance; it never
derives cold/warm from elapsed time. The runner snapshots the adapter and
ratified budget, validates product/host/health/trace artifacts, and preserves
timeout, SKIP, or INCONCLUSIVE as nonterminal. Use `--require-controls` on one
real role to bind the blank negative and external audio-thread exclusion. The
existing Standalone product test remains a one-observation wiring preflight,
not a 20-trial campaign. When the adapter owns the controls, use the two
receipt-producing focused test invocations in
`docs/validation/gpu-first-visible-a3-acceptance.md`; setting a seed alone is
not durable evidence. Set `PULP_A3_CONTROL_SOURCE_ROOT` to the clean exact Pulp
revision that built both native control targets. The adapter verifies each
embedded target/source/revision/blob/build identity and retains the executable
and provenance refs; a copied script or shape-valid receipt fails closed.

The checked-in `gpu_first_visible_a3_external_adapter.py` is the reusable
Pulp-owned envelope for those roles. Configure the exact role producer with
`PULP_A3_CAMPAIGN_PRODUCER`; for the one controls run, also configure the two
focused built test binaries documented in the acceptance guide. The envelope
pins all three executables and fails closed on missing configuration or
protocol drift. It does not provide generic present/cache instrumentation and
must not be used to relabel capture completion as native presentation.

There is a second, likelier relabel. `DawnGpuSurface::end_frame()` emits a
`gpu_present` span, which reads like a presentation bracket, so a
`steady_clock::now()` after it looks like the present endpoint. It is not. That
call is `surface_.Present()` plus `instance_.ProcessEvents()` -- no fence, no
wait, no presented callback -- so it hands the drawable to the compositor, which
displays it at a later vsync. Returning therefore precedes display by up to a
refresh interval and UNDER-reports first-visible latency, making a late frame
look on time.

Back-buffer capture is not the safer choice either, and the two candidates are
not the same error with different magnitudes -- **they miss in OPPOSITE
directions, so neither bounds the other.** `read_current_rgba` does run before
the present call, but the health adapter stamps its timestamp after
`capture_back_buffer_png()` RETURNS, which is after that present call plus PNG
encode. Worse, the readback blocks on `context_->submit(SyncToCpu::kYes)` and
then spins for up to five seconds waiting on the GPU, BETWEEN submit and
present -- delaying the very present it claims to measure. Capture completion
therefore OVER-reports first-visible latency, so it fails frames that met their
budget instead of passing frames that did not. Nothing on any Pulp backend can currently satisfy
`native_presented_at`: Pulp never acquires the `CAMetalDrawable` (no
`nextDrawable`, `presentDrawable`, `addPresentedHandler`, or `presentedTime`
anywhere in `core/`, `inspect/`, or `apple/`), so the only home for a real
presented-drawable callback is where the drawable is created -- inside Dawn,
behind `core/render/src/metal_surface_mac.mm` and `gpu_surface_dawn.cpp`, both
framework-authoritative-transferred. Leave `native_present_timing` listed in
`missing_trace_categories` rather than filling the field from either substitute.
Select the checked-in standalone, constrained-headless, REAPER, or Forge role
producer rather than an undocumented producer path. The adapter pins the role
entry point and its checked-in support from the exact Pulp source root. Each
role entry point pins the configured product, host, lifecycle driver,
source-build driver, sealed source-bound trace analyzer, embedded-build
verifier, and supplemental build attestation/receipt. The source-build driver
receives clean exact-revision roots and a fresh output directory, never the
measured product path; rebuilt executable and DAW/Forge bundle digests must
match the measurement. Every lifecycle row answers a producer nonce while the
exact host is alive, named replay selects that challenged trace-host PID, and
all reported processes must then be gone before replay and PASS. The lifecycle
driver remains an explicit
external prerequisite wherever the current Dawn/AppKit/host seam cannot expose
native presentation without Vellum-owned work.

Terminal A3 also requires the four-state product trace-producer overhead control
from the acceptance guide. Compare the exact pre-producer parent with final-head
compile-out, compiled-in idle, and active 128 MiB capture using one host,
workload, build family, and source-bound driver. The compiled-in idle and active
states use identical executable bytes; every state requires zero xruns and
audio-thread trace events. A passing role campaign or offline A2T no-producer
classification does not waive this control.

Use the acceptance guide's `collect-state` command for every row. It wraps the
source-bound product driver with 55 independent live-process challenges, keeps
compiled-in idle and active executable bytes identical, and replays active
binary Perfetto traces with the exact pinned processor. Acceptance binds both
the health-first-visible producer and the complete b4ba exact 20-signature
`state`/`render`/`js` package. Acquire/submit/present are mandatory per active
sample; every other signature is counted and a zero is reported not-covered,
not zero-cost. Raw driver JSON or Chrome trace cannot stand in for the
collector receipt.
The same request pins a candidate-relative `state_build_driver`. The collector
exports the exact row revision, rebuilds it under default-deny/no-network
confinement without the measured product or ambient build tree, byte-compares
the rebuilt executable, and verifies the compile-in sentinel. Retain its source
archive, closed build request/receipt, product, logs, and exact toolchain
snapshots; an existing Skia/Dawn build directory is not source proof.

If a validated B4 disposition routes follow-up to Vellum, test a bounded
Graphite `PipelineManager` `SkExecutor` supplied through `ContextOptions` before
designing custom prewarm. Trace pipeline queued/start/end, cache hit/miss,
signature, and render wait over the exact 10-cold/10-warm workload; keep work
off the audio thread and bound executor ownership, lifetime, and shutdown. Ship
only a causal, material improvement, otherwise record `no-change`. A generic
Vellum-installed `SkLogHandler` is a later diagnostic producer, not Horizon A.

The role-producer selftest (`tools/scripts/test_gpu_first_visible_a3_role_producers.py`)
starts fake host processes in their own sessions, so a ctest TIMEOUT, which
kills only the test, cannot reach them: 53 sat orphaned on m5s for days. Hosts
that a test spawns must exit when their owner pid dies (`PULP_A3_TEST_OWNER_PID`)
and be reaped and asserted gone by the test itself after every run.
Its 51 producer runs go three at a time, each alone in its own workspace, because
a run may plant files in the source roots or rewrite a product. A new case takes
the workspace it is given, never writes to the shared evidence directory, and
raises `EXPECTED_RUNS`.

A3 v2 terminal proof also requires digest-bound blank-frame and external audio-thread controls plus the derived four-state trace-producer overhead receipt. Keep the checked-in receipt blocked until all controls, seven campaigns, pinned trace replays, and fresh protected-main publication verification pass.

`fetch_skia_for_release.py` downloads the asset through
`tools/scripts/download_retry.py` (6 attempts, jittered 5-60s backoff on
5xx/timeouts). A 504 that survives that is a real outage; a 403/404 means a bad
pin and is not retried. Copy `download_retry.py` beside the fetcher whenever it
is relocated.

## Commit IDs are 40 or 64 hex

`build-skia.sh`, the GPU health attestation scripts and the GPU first-visible A3 scripts accept a full lowercase commit ID of 40 hex (SHA-1) or 64 hex (SHA-256), never 41 to 63.
