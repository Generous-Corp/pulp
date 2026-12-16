# Skia Pre-built Binaries

## Source
- **Repository:** https://github.com/danielraffel/skia-builder (fork of olilarkin/skia-builder)
- **Release:** chrome/m158
- **Release URL:** https://github.com/danielraffel/skia-builder/releases/tag/chrome%2Fm158
- **Downloaded:** 2026-11-01
- **Skia branch:** chrome/m158 (Skia Graphite + Dawn)
- **skia-builder ref:** `a9c9f37255121d4b3d0fe8931fdd81c9eca97da2`

The fork tracks `olilarkin/skia-builder`'s tag pattern and additionally
publishes iOS device, iOS simulator, visionOS device, visionOS simulator,
mac-x86_64, and `Skia.xcframework` slices that upstream does not. While
upstream stays on m144, this fork is the active dependency.

The Skia branch tip is
`be7d7c3e996e567eda7dc9774274f7a0103cdb8c`. The Vellum renderer lock selects
`chrome/m158-attested.2` for Linux, Windows, Android and macOS. The selected
archives were published by [Build Skia](https://github.com/danielraffel/skia-builder/actions/runs/44466524149)
with skia-builder commit `a9c9f37255121d4b3d0fe8931fdd81c9eca97da2`. The iOS selectors use `chrome/m158-attested.2` archives from the same Skia and Dawn
source revisions. The Wasm selector uses the `chrome/m158` archive. Both selected Windows archives ship pure target-architecture
libraries. ARM64EC and ARM64X consumers require dedicated slices.
The bundled build reports Dawn SHA1
`1716e88cc9e58398fab5d4473f7f2e858667b677` (`include/dawn/dawn_version.h`).

The `chrome/m158` branch has moved past the built revision since the release
was cut: Chromium's M158 DEPS (and the matched V8 release) record Skia
`759bfdeaae370993f1ddc5f2168145770936288d`, six cherry-picks later. The
published archives, and therefore Pulp, use `be7d7c3e`; the matched V8 release
records both and binds its provider pair to `be7d7c3e`.

The **macOS** slices (`mac-arm64`, `mac-x86_64`, `mac-universal`) are pinned to the
universal archive of the `chrome/m158-attested.2` release, built by skia-builder
`a9c9f372` from the same Skia `be7d7c3e`, Dawn `1716e88c`, Xcode 16.4 and macOS
15.5 SDK as the `chrome/m158` assets, with one added Dawn patch
(`patches/apply_dawn_macos_msl_version.py`). Metal's default shader language
version follows the SDK the host executable linked, so a plug-in loaded by a host
built against an old SDK (REAPER records macOS 10.12) gets MSL 1.2 and cannot
compile Tint's `metal::array`. The patch sets `MTLCompileOptions.languageVersion`
from the running macOS instead. The archive's headers are identical to the
`chrome/m158` universal archive's; its libraries are a separate build. gpu-runtime's
renderer lock pins the same archive, so Pulp and Vellum link one Dawn build.
The skia-builder ref above is the builder that produced these macOS archives
and is the ref a source build uses; it contains every patch the earlier
`chrome/m158` assets were built with. The archive stamps `LC_BUILD_VERSION minos 13.0`
(macOS 13 Ventura) on both Skia and Dawn. This preserves the corrected floor
from the m151 re-cut, whose original zips accidentally leaked the CI runner's
macOS 15 SDK through Dawn's separate CMake sub-build. These 13.0 stamps are
recorded in `tools/deps/min_os.json`; Pulp's own floor lands slightly higher
(macOS 13.4) because Apple's libc++ gates `std::to_chars(float)` at 13.3.
The logging path reaches it through `std::format`.

## Bundled Text and GPU Pins

These revisions are read from Skia's `DEPS` file at the chrome/m158 tip
the build was cut from. Pulp ports against the m158 API surface. m153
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

m154 through m158 change nothing Pulp calls; `rg` over `core/`, `apple/`,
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
| `linux-gpu/` | Linux | x64, arm64 | both slices selected from the `chrome/m158-attested.2` release |
| `android-gpu/lib/Release/` | Android | arm64-v8a | `chrome/m158-attested.2` |
| `android-gpu-x86_64/lib/Release/` | Android | x86_64 | `chrome/m158-attested.2` |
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
| `skia-build-android-arm64-v8a-gpu-release.zip` | `d3918db7623dad9835c8ac171ff5d75b75a9b6322672329df7845fedc0957734` |
| `skia-build-android-x86_64-gpu-release.zip` | `17d5a1784ad8cb143cc7b02a6e10064f9c7bf04ddfbd9c994fd0fdb5232643b1` |
| `skia-build-ios-device-arm64-gpu-release.zip` | `a7fa6acf1a9ca0f7d208e7ec913bbfe65d8acef1b0cf909e84c00b5dbb8c5070` |
| `skia-build-ios-simulator-arm64-x86_64-gpu-release.zip` | `c112e1f0866891cd356c096c05b435f26e11381e4e81de81fb0cbf36dd2a4cb8` |
| `skia-build-linux-arm64-gpu-release.zip` | `368ea9bfa07a97decea0fd0e3db93456a8a31c5c1d38d77fbeef82740d1ab349` |
| `skia-build-linux-x64-gpu-release.zip` | `ecc2a8c8042116ce3f342f8b768c13c4ececdb5abe51b5d42de9f4e8f6e14cfc` |
| `manifest-key-mac-arm64--skia-build-mac-universal-gpu-release.zip` | `598c45fe77d926925c7bc37c1e5e2e3dddfe08fad26f89fb0c3e3be6788f8cba` |
| `skia-build-mac-universal-gpu-release.zip` | `598c45fe77d926925c7bc37c1e5e2e3dddfe08fad26f89fb0c3e3be6788f8cba` |
| `manifest-key-mac-x86_64--skia-build-mac-universal-gpu-release.zip` | `598c45fe77d926925c7bc37c1e5e2e3dddfe08fad26f89fb0c3e3be6788f8cba` |
| `skia-build-wasm-wasm32-gpu-release.zip` | `a3382b3a53d13780667f7db9d9969c42d531451e55de35faaadf4e62f64ce357` |
| `skia-build-win-arm64-gpu-release.zip` | `b66098dddaebf1185b7b6778709b02eccfeaad6774836f63bd36c7cf46b6d248` |
| `skia-build-win-x64-gpu-release.zip` | `6ce4bc023a4d3254301598eb351e13c1f1cef82fd284daa7f7a9fb637aec50d0` |

The manifest's `mac-arm64` and `mac-x86_64` selectors both use the universal
archive, so their cache oracle rows above intentionally carry the universal
digest. gpu-runtime's renderer lock pins that one macOS asset, and Pulp's macOS
device layer forwards to gpu-runtime for every architecture, so an Intel build
must resolve the same archive; the linker takes its x86_64 slice. That slice's
object files are byte-identical to the thin x86_64 archive's (the two `.a`
files differ only in `ar` member timestamps). The `chrome/m158` release also
publishes these non-fetcher assets, whose GitHub asset digests were audited:

| Published asset | SHA-256 |
|-----------------|---------|
| skia-build-mac-arm64-gpu-release.zip | `20735644dc7c65c71522a4d2b303f19fcd236c2e24468759daa86c7829c39edb` |
| skia-build-mac-x86_64-gpu-release.zip | `2a795f54bb22feb46a499d56740f98a15b6e95bfdf5923b82b222ef95edb2f47` |
| skia-build-visionos-device-arm64-gpu-release.zip | `6eaee60b606254890209ac73f73e22479e9d6877a28ffdcc99e69aa05e4ab751` |
| skia-build-visionos-simulator-arm64-gpu-release.zip | `b506044cfe7a8500727fe787ad00b309fd512ad65f6d35de161608a4c0e4b1f0` |
| skia-build-win-x64-gpu-debug.zip | `d7b6255332b92167b9ec6a00cbab020f7518f1fa88a768b07c21ce17fbb06340` |
| Skia.xcframework.zip | `621ebb6b29f20fca34996eea725c477bc12467818895bd0f4e850b1d0101da26` |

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
| `win-arm64` | `windows-11-arm` (native ARM64 host) | `14.52.37025` (cl 19.52.37029, VS 18) | `10.0.26100.0` | MSVC STL/CRT toolset >= 14.52.37025 |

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
