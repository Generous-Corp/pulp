# Skia Pre-built Binaries

## Source
- **Repository:** https://github.com/danielraffel/skia-builder (fork of olilarkin/skia-builder)
- **Release:** chrome/m161
- **Release URL:** https://github.com/danielraffel/skia-builder/releases/tag/chrome%2Fm161-attested.3
- **Downloaded:** 2026-12-23
- **Skia branch:** chrome/m161 (Skia Graphite + Dawn)
- **skia-builder ref:** `df27b46b562fa60f758735ab9296f15c0045e056`

The fork tracks `olilarkin/skia-builder`'s tag pattern and additionally
publishes iOS device, iOS simulator, visionOS device, visionOS simulator,
mac-x86_64, and `Skia.xcframework` slices that upstream does not. While
upstream stays on m144, this fork is the active dependency.

Every platform selects an archive from `chrome/m161-attested.3`, the release
Vellum's renderer lock pins. They were published by
[Build Skia](https://github.com/danielraffel/skia-builder/actions/runs/50560362869)
with skia-builder commit `df27b46b562fa60f758735ab9296f15c0045e056`. The built
Skia branch tip is `140960a2cd66c39054175e602f777a818bc24432`. Both selected
Windows archives ship pure target-architecture libraries. ARM64EC and ARM64X
consumers require dedicated slices. The bundled build reports Dawn SHA1
`34b40be8613254ef6e726db2c1f856707f9fbfb5` (`include/dawn/dawn_version.h`).

Chromium's M161 DEPS and the matched V8 release record the same Skia revision.
Chromium pins a different Dawn (`48844d8a3b78`); the V8 release binds its
provider pair to the Dawn in these archives.

The **macOS** slices (`mac-arm64`, `mac-x86_64`, `mac-universal`) are pinned to the
universal archive, built with Xcode 16.4 and the macOS 15.5 SDK and one Dawn patch
(`patches/apply_dawn_macos_msl_version.py`). Metal's default shader language
version follows the SDK the host executable linked, so a plug-in loaded by a host
built against an old SDK (REAPER records macOS 10.12) gets MSL 1.2 and cannot
compile Tint's `metal::array`. The patch sets `MTLCompileOptions.languageVersion`
from the running macOS instead. gpu-runtime's renderer lock pins the same archive
and its `libdawn_combined.a`, so Pulp and Vellum link one Dawn build. The
skia-builder ref above is also the ref a source build uses. The archive stamps `LC_BUILD_VERSION minos 13.0`
(macOS 13 Ventura) on both Skia and Dawn. This preserves the corrected floor
from the m151 re-cut, whose original zips accidentally leaked the CI runner's
macOS 15 SDK through Dawn's separate CMake sub-build. These 13.0 stamps are
recorded in `tools/deps/min_os.json`; Pulp's own floor lands slightly higher
(macOS 13.4) because Apple's libc++ gates `std::to_chars(float)` at 13.3.
The logging path reaches it through `std::format`.

## Bundled Text and GPU Pins

These revisions are read from Skia's `DEPS` file at the chrome/m161 tip
the build was cut from. Pulp ports against the m161 API surface. m153
introduced two GPU-diagnostics and latency APIs that Pulp validates before
adoption:

- `SkLogHandler` is a process-global, first-install-wins callback for Skia logs.
  Its generic installation policy belongs to Vellum; Pulp may consume a stable,
  bounded diagnostic envelope after that contract transfers.
- `skgpu::graphite::ContextOptions::fExecutor` allows Graphite pipeline
  compilation to use a client-owned `SkExecutor`. Its context-bound lifetime,
  shutdown behavior, and first-visible-frame impact must be measured before it
  becomes policy. Pulp leaves it null today, so pipelines compile inline on the
  render thread. Since m157 Skia ships no default executor (the
  `SkExecutor::MakeFIFOThreadPool`/`MakeLIFOThreadPool` factories are gone);
  an integration supplies its own subclass. Compile that subclass without RTTI
  (`-fno-rtti`, or `/GR-` with MSVC): skia-builder's official builds disable
  RTTI, and the executor base is instantiated inside Skia, so an RTTI-enabled
  subclass fails to link against typeinfo the archive does not contain. Since
  m158 `SkExecutor` derives from `SkExecutorBase<std::function<void()>>`
  (aliased `SkFunctionalExecutor`); Graphite takes that type unless
  `SK_GRAPHITE_USE_CALLBACK_EXECUTOR` selects `SkCallbackExecutor`, which Pulp
  does not define.

m154 through m161 remove nothing Pulp calls; `rg` over `core/`, `apple/`,
`examples/`, `tools/` and `test/` finds no caller of a removed API:

- m155: `skcpu::Context`, `skcpu::Recorder` and both `makeCPURecorder()` were
  removed; Ganesh flushes return `FlushResult` (implicitly convertible to
  `GrSemaphoresSubmitted`). Pulp renders through Graphite and calls neither.
- m157: Graphite requires iOS 14.0. Pulp's iOS floor is already 16.0 and the
  Skia/Dawn iOS slices were already stamped 14.0 for Dawn.
- m157: `SkYUVAInfo::PlaneConfig::kYUYV` (packed 4:2:2) is compiled only with
  `SK_ENABLE_YUVA_PACKED_422`, off by default; Pulp does not opt in.
- m157: `SK_ASSUME_SINGLE_GANESH_CONTEXT` is an optional Ganesh-only define;
  Pulp's Graphite path does not use it.
- m158: `SkExecutor` became a template (see above). The PNG, JPEG, Rust PNG
  and WebP encoder options take `const skhdr::Metadata* fHdrMetadata` (PNG's
  was a value), and `SkWebpEncoder::Options` gained `fMethod`; Pulp sets
  neither. No `SK_LEGACY_*` guard and no shipped header was removed between
  the m157 and m158 archives; `include/private/SkGPUContext.h` and
  `SkOnlyStackAllocatable.h` were added. Dawn dropped the
  `WGPUDawnLoadCacheDataFunction`/`WGPUDawnStoreCacheDataFunction` typedefs,
  which Pulp never used.
- m161: `SkImage::uniqueID()` and the picture, bitmap and pixel-ref IDs widened
  to `uint64_t`; the Graphite image cache keys on the full ID.
  `SkImageFilters::Image(nullptr)` returns an empty filter instead of null, and
  `SkCanvas` aborts past `INT_MAX` nested saves; Pulp relies on neither. No
  `SK_LEGACY_*` guard was removed between the m158 and m161 archives. The headers
  `include/core/SkCPURecorder.h`, `include/cpu/Recorder.h` and
  `src/core/SkSharedContext.h` were removed; Pulp includes none of them.

- Gradient construction migrated from `SkGradientShader::Make*` to the
  `SkShaders::*` namespace with the `SkGradient` data class.
- `skia::textlayout::ParagraphBuilder::make()` now takes a third
  `sk_sp<SkUnicode>` argument (see `core/canvas/src/skia_unicode.hpp`
  for the shared singleton).
- `SkSerialImageProc` callbacks return `sk_sp<const SkData>`.
- `SkRegion::setRects` takes an `SkSpan<const SkIRect>` instead of a
  raw pointer + count pair.
- The `SkStrikeRef` accessor used by the text shaper changed; see
  `core/canvas/src/text_shaper.cpp`.
- `SkPath::updateBoundsCache()` was removed after SkPath bounds became eager;
  Pulp has no callers.

Bundled dependency revisions:

- HarfBuzz: `9cb1fee51069b206effb4736e443b038d230789d`
- ICU: `d578f2e8b7bd5938e21cfb6bf15c079e0aa5b738`

The B.0 visual harness pin (`skia-python==144.0.post2`) intentionally
trails the C++ surface because Python bindings ship one milestone
behind; the C++ raster path is the source of truth for goldens, and
the Python smoke is an optional fallback when libskia.a is absent in
a fresh worktree.

## Build Configuration

Native slices (mac / win / linux / ios / visionos):
- Graphite GPU backend: enabled
- Dawn (WebGPU): enabled
- Metal: enabled (macOS/iOS)
- ICU Unicode: enabled
- SVG module: enabled
- Skottie (Lottie): native bundles ship `libskottie.a`, `libsksg.a`,
  `libjsonreader.a`, and `libskresources.a`. `core/canvas/CMakeLists.txt` still
  uses a real try-link before enabling `PULP_LOTTIE`, so a platform slice can
  fail closed if its archive set differs.
- Paragraph/text shaping: enabled
- Build type: Release (optimized)

The **`wasm-gpu`** slice is the exception, and the difference is load-bearing:
- GPU backend: **Ganesh on WebGL2** (`SK_GANESH` + `SK_GL`) — **not** Graphite.
- Dawn (WebGPU): **absent**. The zip ships no `libdawn_combined.a` and zero
  `wgpu` symbols, so `SK_GRAPHITE` / `SK_DAWN` must not be defined for
  Emscripten. `FindSkia.cmake`'s Emscripten arm encodes this, and
  `tools/scripts/verify_wasm_skia_slice.py` asserts it in CI.
- Skottie / sksg: archives are present, but `libjsonreader.a` and
  `libskresources.a` are absent. The real link probe therefore disables
  `PULP_LOTTIE`; Lottie is unavailable on wasm.
- Built with `is_trivial_abi=true`, so consumers **must** define
  `SK_TRIVIAL_ABI` or `wasm-ld` links a trapping stub for cross-boundary
  `sk_sp` calls (the failure is a bare `RuntimeError: unreachable` on the
  first frame).
- Validated against the Emscripten / wasi-sdk versions pinned in
  `tools/deps/manifest.json` → `determinism.web_toolchain`.

## Platforms Included

| Directory | Platform | Architectures | Notes |
|-----------|----------|--------------|-------|
| `mac-gpu/` | macOS | arm64, x86_64, universal | mac-x86_64 only in the fork |
| `win-gpu/` | Windows | x64, arm64 | release assets consumed by the CLI/SDK release matrix |
| `linux-gpu/` | Linux | x64, arm64 | both slices |
| `android-gpu/lib/Release/` | Android | arm64-v8a | |
| `android-gpu-x86_64/lib/Release/` | Android | x86_64 | |
| `ios-gpu/` | iOS device + simulator | arm64, arm64+x86_64 | fork-only slices |
| `visionos-gpu/` | visionOS device + simulator | arm64 | fork-only slices |
| `wasm-gpu/` | WebAssembly | wasm32 | |

`Skia.xcframework.zip` is also available from the fork as a single
multi-platform Apple distribution if a downstream consumer prefers it
over the per-slice zips.

## To Update

1. Check for new releases: https://github.com/danielraffel/skia-builder/releases
2. Download the new platform zips
3. Verify each zip SHA-256 against the release asset digest
4. Extract to this directory (replacing `build/`) — `tools/scripts/fetch_skia_for_release.py`
   handles this end-to-end and writes the asset stamp at
   `external/skia-build/.skia-asset-sha256`
5. Update this VERSION.md, `tools/deps/manifest.json`, `DEPENDENCIES.md`,
   and any harness README references with the new release tag, asset
   digests, and dated metadata
6. Regenerate raster PNG goldens if the Skia release, bundled text
   pins, font files, sampler settings, color type, alpha type, DPI,
   or backend changes
7. Commit (binaries are NOT under Git LFS in this checkout; the fetch
   script populates them at configure time from the manifest)

Or run: `./tools/build-skia.sh <platform>` to build from source.

## Release Asset Digests

| Asset | SHA-256 |
|-------|---------|
| `skia-build-android-arm64-v8a-gpu-release.zip` | `3937ef24b187020a5dfa46fea6c0412b7c11eb277d32676a607afee543039d65` |
| `skia-build-android-x86_64-gpu-release.zip` | `a912b1b6c70b5acdc8220834940a918f9ccf199b7645d5e3aa739b44844c9162` |
| `skia-build-ios-device-arm64-gpu-release.zip` | `bd775440cc435c490d7447bf5168a773e11680f62d125e6ce6df550c242ef123` |
| `skia-build-ios-simulator-arm64-x86_64-gpu-release.zip` | `9eaeac48f387c4751bb2920735b010eb6b3471d9854b11728bd401ac457b60c6` |
| `skia-build-linux-arm64-gpu-release.zip` | `28bb03d51d36288418de67f93c48e8102bbd0127b29bd8b2e7dc81d32c71388c` |
| `skia-build-linux-x64-gpu-release.zip` | `160e69ee2e39e7ad1cdd538564cc5625c08fdb28f160fa4bf27a209846bc35fd` |
| `manifest-key-mac-arm64--skia-build-mac-universal-gpu-release.zip` | `e9ea44a53827884fea838ff6603e6a7203b4c9002855f5729f99d3b9fbbc92dc` |
| `skia-build-mac-universal-gpu-release.zip` | `e9ea44a53827884fea838ff6603e6a7203b4c9002855f5729f99d3b9fbbc92dc` |
| `manifest-key-mac-x86_64--skia-build-mac-universal-gpu-release.zip` | `e9ea44a53827884fea838ff6603e6a7203b4c9002855f5729f99d3b9fbbc92dc` |
| `skia-build-wasm-wasm32-gpu-release.zip` | `da554f54e2d71bb829e7cf2b29042d5d5c2582cfdcc5ba15152dc568e03a96c3` |
| `skia-build-win-arm64-gpu-release.zip` | `e0c9cd3f7cd96adebee32e4ea02e89a5028be66e62d96a4fce0c79c2e68a8d87` |
| `skia-build-win-x64-gpu-release.zip` | `57436033c670e1fe42155046e16cc2c1e40bb59ffbb9b8ddad1770ac96753883` |

The manifest's `mac-arm64` and `mac-x86_64` selectors both use the universal
archive, so their cache oracle rows above intentionally carry the universal
digest. gpu-runtime's renderer lock pins that one macOS asset, and Pulp's macOS
device layer forwards to gpu-runtime for every architecture, so an Intel build
must resolve the same archive; the linker takes its x86_64 slice. The release also
publishes these non-fetcher assets, whose GitHub asset digests were audited:

| Published asset | SHA-256 |
|-----------------|---------|
| skia-build-mac-arm64-gpu-release.zip | `6399395e86faa8a1cfca0b5de58dc2f9997a7ba142b603d4723fdedc1d583145` |
| skia-build-mac-x86_64-gpu-release.zip | `eec22aa192b2bb93f9cfa9f4a60f58b3de88adbf2cb9714efc5c8b56536297ea` |
| skia-build-visionos-device-arm64-gpu-release.zip | `021b1e26a914d1e41d1fb65da63598df79a71470813d7ddf2c903773a302f0c6` |
| skia-build-visionos-simulator-arm64-gpu-release.zip | `6c3ab374afe88b6d1d53cc63a6d5fd32a3498681025381e7c94061b381a8708d` |
| skia-build-win-x64-gpu-debug.zip | `c6da6be9ffa5d4ebbee18c329b5c0aeae8207b2230e2daf74762f9aa2bb93895` |
| Skia.xcframework.zip | `84c76dce827e90bc52a4618a82e7806a847fc3bd6338f3eb31168b17c77f6a06` |

The `mac-arm64` manifest key intentionally selects the mac-universal archive,
whose arm64 Skia/Dawn slices measure macOS 13.0. This preserves the verified
universal provider used by Pulp and keeps arm64/universal cache generations
identical; the standalone asset remains recorded above for release coverage.

### Windows asset provenance

Both Windows archives carry `build/win-gpu/msvc-toolchain.json`, a complete
receipt of the static `/MT` MSVC runtime ABI they were built against:

| Slice | Runner | MSVC toolset | Windows SDK | Consumer requirement |
|-------|--------|--------------|-------------|----------------------|
| `win-x64` | `windows-2022` | `14.44.35207` (cl 19.44.35230) | `10.0.26100.0` | MSVC STL/CRT toolset >= 14.44.35207 |
| `win-arm64` | `windows-11-arm` (native ARM64 host) | `14.52.37025` (cl 19.52.37032, VS 18) | `10.0.26100.0` | MSVC STL/CRT toolset >= 14.52.37025 |

The static libraries intentionally leave MSVC STL `__std_*` helpers
unresolved for the consumer's own runtime to supply, so a Windows ARM64
consumer must link with MSVC toolset 14.52.37025 or newer (Visual Studio 18).
`fetch_skia_for_release.py windows-arm64` checks this receipt before the
archive enters a cache, on cold fetches and warm hits alike. It refuses an
archive whose receipt is missing, does not name native ARM64, or leaves the
toolset, SDK or compiler fields empty or reading "unknown".

The release is mutable. Match its published digest and the Vellum renderer
lock before reusing an asset under the same tag.

## Libraries Per Platform

Each platform includes the following (see the wasm carve-out under **Build
Configuration** — the `wasm-gpu` slice ships no `libdawn_combined.a`, and its
`libskia.a` is Ganesh/WebGL2 rather than Graphite):
- `libskia.a` — Core Skia + Graphite GPU backend
- `libdawn_combined.a` — Dawn WebGPU implementation
- `libskshaper.a` — Text shaping (HarfBuzz)
- `libskparagraph.a` — Paragraph layout
- `libskottie.a` — Lottie animation (ships, but cannot link — see **Build
  Configuration**; Lottie is disabled on every target)
- `libsksg.a` — Scene graph
- `libsvg.a` — SVG rendering
- `libskunicode_icu.a` — Unicode support
- `libskunicode_core.a` — Unicode core

## License
Skia: BSD-3-Clause (Google)
Dawn: BSD-3-Clause (Google)
