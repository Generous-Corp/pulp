# Dependencies

All code that Pulp bundles, fetches automatically, exports via `cmake --install`, or redistributes in public releases must be compatible with MIT licensing. No copyleft (GPL, LGPL, AGPL) or proprietary code may be committed, vendored, auto-downloaded into the source tree, or shipped as part of Pulp.

## Policy

- **Allowed for bundled or redistributed code:** MIT, 0BSD, BSD-2-Clause, BSD-3-Clause, Apache-2.0, ISC, zlib, BSL-1.0, Unlicense, public domain, SIL OFL 1.1 (fonts)
- **Not allowed in the repo or shipped artifacts:** GPL, LGPL, AGPL, SSPL, proprietary, any copyleft
- **Review required:** MPL-2.0 (weak copyleft, case-by-case evaluation)
- **Optional vendor SDK carve-out:** AAX, ASIO, and similar SDKs may be supported only when they are off by default, separately obtained by the developer, kept outside the source tree, never committed, never exported by `cmake --install`, omitted from `NOTICE.md`, and not required by public CI.

## Current Dependencies

Entries are sorted alphabetically (case-insensitive) by name.

| Name | Version | License | How Used | Subsystem | Added |
|------|---------|---------|----------|-----------|-------|
| AudioUnitSDK | 1.3.0 | Apache-2.0 | AU v2 plugin format adapter (AUEffectBase, factory) | pulp-format | 2026-03-24 |
| Babel parser | 7.29.7 | MIT | JSX/TSX source-contract extraction for `tools/import-design/jsx-runtime/jsx-contract-audit.mjs`; npm-installed for import tooling, not bundled into the C++ runtime | import tooling | 2026-05-27 |
| Babel standalone (holdout fixture) | 7.29.0 | MIT | Unmodified `@babel/standalone` build embedded in the Claude standalone bundle frozen as the importer differential lab holdout `test/fixtures/import-differential/holdout/spectr-standalone.html`; evaluated only by Chromium inside the lab capture, never built, linked, or shipped. MIT text in `test/fixtures/import-differential/holdout/LICENSE-Babel.txt` | test fixture | 2026-10-23 |
| Catch2 | 3.16.1 | BSL-1.0 | Unit testing framework | test | 2026-03-24 |
| CHOC | pulp-webview-dnd-poc2 (fork of f0f5cdf5a938 + upstream JSON EOF fix 9181665) | ISC | JS engine abstraction, MIDI utilities, audio helpers, WebView drag-and-drop | multiple | 2026-03-24 |
| CLAP | 1.2.10 | MIT | CLAP plugin format headers | pulp-format | 2026-03-24 |
| command-group | 5.0.1 | Apache-2.0 | Cross-platform process-tree containment and termination for bounded Rust CLI trace analysis (Unix process groups; Windows Job Objects) | pulp-rs | 2026-08-30 |
| cpp-httplib | vendored-snapshot | MIT | HTTP client (GET/POST/download) | pulp-runtime | 2026-04-07 |
| css-tree | 3.2.1 | MIT | CSS value parsing and lexer validation for JSX source-contract extraction; npm-installed for import tooling, not bundled into the C++ runtime | import tooling | 2026-05-27 |
| Dawn | chrome/m158 deps (bundled in Skia toolchain) | BSD-3-Clause | WebGPU implementation used by the GPU render path (via pre-built Skia toolchain) | pulp-render | 2026-11-01 |
| DRACO | 1.5.9 | Apache-2.0 | Optional glTF mesh decompression; fetched via FetchContent only when `PULP_ENABLE_DRACO=ON` (default OFF) | pulp-render | 2026-04-21 |
| dr_libs | vendored-snapshot; dr_mp3@4d74802+0b12cb57 | Public domain (Unlicense) / MIT-0 | FLAC, MP3, WAV decode (dr_flac, dr_mp3, dr_wav) and Ogg Vorbis decode (stb_vorbis v1.22, public domain, vendored in the same directory); dr_mp3 carries upstream's one-line Xing frame-count overflow fix and a local patch that reads the APE tag size from the APEv2 footer's size field and strips the 32-byte header only when the footer flags one (`tools/deps/patches/dr_libs/0003-dr_mp3-ape-footer-tag-size.patch`), and a local patch that decodes a Layer III stream up to the last frame before trailing bytes it cannot classify (`tools/deps/patches/dr_libs/0004-dr_mp3-decode-before-unclassified-trailing-bytes.patch`) | pulp-audio | 2026-04-07 |
| fastgltf | v0.9.1 | MIT | Optional native no-JS glTF/GLB parser; fetched only when `PULP_ENABLE_SCENE3D=ON` | pulp-scene | 2026-06-03 |
| Gradle Wrapper | 8.11 | Apache-2.0 | Redistributed wrapper scripts and JAR used to bootstrap the pinned Android build toolchain (JAR SHA-256 `b3a875ddc1f044746e1b1a55f645584505f4a10438c1afea9f15e92a7c42ec13`) | Android tooling | 2026-07-14 |
| Highway | 1.4.0 | Apache-2.0 | Portable SIMD abstraction (SSE/NEON/AVX) | pulp-runtime | 2026-04-06 |
| ICU | 78.2 (bundled in Skia `chrome/m158`, `libskunicode_icu.a`) | Unicode-3.0 (+ ICU, BSD, IPADIC/ICOT notices for bundled dictionaries) | Text segmentation (line/word/sentence/grapheme breaks), bidi and normalization data for SkParagraph and TextShaper, linked through Skia. Pulp links the data subsetted (`PULP_ICU_DATA_SUBSET`, `tools/cmake/scripts/icu_data_subset.py`): collation, time-zone, currency, display-name, unit, transliteration, spell-out, IDNA, converter and spoof data removed (10.9 MB to 4.85 MB). See NOTICE.md. | pulp-canvas | 2026-10-22 |
| Inter | 4.001;git-9221beed3 | SIL OFL 1.1 | Embedded UI font. TTF SHA-256 `40d692fce188e4471e2b3cba937be967878f631ad3ebbbdcd587687c7ebe0c82`; web-player WOFF2 SHA-256 `338239f6b590b8ced3bf857654d32da3fd3663294cd3003651ed57aa3abd7aa1`. The lab holdout `test/fixtures/import-differential/holdout/spectr-standalone.html` embeds Inter 4.001 WOFF2 subsets (OFL text in `test/fixtures/import-differential/holdout/OFL.txt`) | pulp-view, web-player, test fixture | 2026-04-21 |
| JetBrains Mono | 2.304 | SIL OFL 1.1 | Embedded monospace font (JetBrainsMono-Regular.ttf, SHA-256 `a0bf60ef0f83c5ed4d7a75d45838548b1f6873372dfac88f71804491898d138f`). The lab holdouts in `test/fixtures/import-differential/holdout/` embed JetBrains Mono 2.211 faces (OFL text in `test/fixtures/import-differential/holdout/OFL.txt`) | pulp-view, test fixture | 2026-04-21 |
| Jost | 3.710 | SIL OFL 1.1 | Embedded UI font (Jost-Regular/Medium/SemiBold/Bold .ttf; SHA-256 `c3143e92…`, `d6ff7726…`, `a63c8d75…`, `3e49280c…`). Bundled so imported designs that specify it are measured and drawn in it rather than in a host substitute ~10% wider per glyph. The lab holdouts `lattice-panel.html` and `kelvin-panel.html` in `test/fixtures/import-differential/holdout/` inline Jost 3.710 faces from Forge's tape-machine pack (OFL text in `test/fixtures/import-differential/holdout/OFL.txt`) | pulp-view, test fixture | 2026-08-02 |
| Khronos Box Textured fixture | b510eca2e2ef33f62f9ed57d6e7ce2d10ebb2bdebc4a8e59d347719ba81abdf4 | LicenseRef-CC-BY-TM + LicenseRef-LegalMark-Cesium | Official glTF Sample Assets `BoxTextured.glb` redistributed as a Scene3D native loader/render test fixture | test fixture | 2026-06-03 |
| lcov_cobertura | 2.1.2 | Apache-2.0 | LCOV→Cobertura converter; vendored as `tools/scripts/lcov_cobertura.py` for the coverage pipeline (single-file Python script, no pip dependency in CI) | tooling | 2026-04-21 |
| lilv | 0.28.0 | ISC | LV2 host library: reads plug-in bundles, instantiates plug-ins, and saves and restores their state for the LV2 `PluginSlot`. Vendored unmodified in `external/lilv/lilv` (tarball SHA-256 `8dcb70adb5cf072335115a6b091f4113710bdc73abaadaa3f9e9c1e55957b149`) and compiled into pulp-host with hidden symbols | pulp-host | 2026-11-07 |
| Lucide | 0.x (Ink & Signal reference set) | ISC | Line-style icon SVGs under `assets/design-system/ink-signal/icons/`. Generic glyphs (chevrons, check, clock, copy, eye, …) are Lucide-derived; the audio glyphs (compressor, delay, distortion, eq, filter, fader, envelope, reverb, …) are original Pulp work. Design-system reference assets only — not compiled into or shipped in plugin/app binaries. | design-system | 2026-06-13 |
| LV2 | 1.18.10 | ISC | LV2 plugin format headers | pulp-format | 2026-03-30 |
| Material Design Icons | bundled-with-mkdocs-material | Apache-2.0 | Icon set bundled inside mkdocs-material and redistributed as SVG assets in the generated docs site | docs | 2026-04-22 |
| Mbed TLS | 3.6.2 | Apache-2.0 | Cryptographic primitives (SHA-256, RSA, AES) | pulp-runtime | 2026-04-21 |
| miniz | 3.1.2 | MIT | ZIP/GZIP compression | pulp-runtime | 2026-04-07 |
| mkdocs | transitive | BSD-2-Clause | Static site generator (transitive via mkdocs-material); theme assets (search JS, sitemap) redistributed in the generated docs site | docs | 2026-04-22 |
| mkdocs-awesome-pages-plugin | >=2.9,<3 | MIT | MkDocs plugin for nav ordering; build-time only | docs | 2026-04-22 |
| mkdocs-git-revision-date-localized-plugin | >=1.2,<2 | MIT | MkDocs plugin for git-revision dates; build-time only | docs | 2026-04-22 |
| mkdocs-material | >=9.5,<10 | MIT | MkDocs Material theme. CSS, JS, SVG icons, and search worker from this theme are redistributed in the generated docs site (generouscorp.com/pulp/) | docs | 2026-04-22 |
| Moonbase | 3.3.0 | MIT | License activation / copy protection (optional, opt-in). Header-only `moonbase-cpp` SDK fetched via FetchContent only when a developer runs `pulp add moonbase`; exports target `moonbase::licensing`. Not part of the default dependency chain; consumed by `examples/moonbase-activation/` | examples/moonbase-activation | 2026-06-30 |
| MTS-ESP | f214739b | 0BSD | Optional microtuning client integration. Fetched via FetchContent only when `PULP_ENABLE_MTS_ESP=ON` or when a developer runs `pulp add mts-esp`; the client dynamically loads an installed libMTS shared library at runtime when present and falls back to local 12-TET or MTS SysEx data when no master is installed. Installed SDKs may ship Pulp-owned wrapper glue for `pulp_enable_midi_tuning_provider()`, but the ODDSound client source is not part of the default dependency chain. | pulp-midi | 2026-07-07 |
| msdfgen | 1.12 | MIT | Reserved for multi-channel SDF glyph generation (FetchContent) | pulp-canvas | 2026-04-12 |
| muFFT | 47bb0865 | MIT | Float FFT backend for `FftT` on every non-Apple target, SIMD-dispatched on x86-64 (FetchContent, exact commit; Pulp compiles the library sources only, never its FFTW-linked bench/test binaries) | pulp-signal | 2026-10-26 |
| nanosvg | vendored-snapshot | zlib | SVG parsing and rasterization | pulp-canvas | 2026-03-25 |
| node-addon-api | 8.x | MIT | Node.js bindings via Node-API (optional, npm install) | bindings/nodejs | 2026-03-25 |
| Node.js runtime | 22.23.2 | MIT and bundled third-party notices | Official target-architecture executable shipped with `pulp-import-design` so sandboxed plugin hosts do not depend on Homebrew, PATH, or host dylibs. Exact archive SHA-256 pins live in `prepare_node_runtime.py`; the complete upstream `node.LICENSE` ships beside the executable. | design-import | 2026-08-27 |
| Noto Color Emoji | noto-emoji main @ 2026-05-17 | SIL OFL 1.1 | Embedded color-emoji typeface (NotoColorEmoji.ttf, SHA-256 `0ae57fe58645638523ba35f388d93739d292539a9acb84df5700c81b1e1a28d2`). Bundled only when `PULP_BUNDLE_NOTO_COLOR_EMOJI=ON` (defaults ON for Linux/Android/headless, OFF on macOS/Windows where the platform color-emoji typeface is preferred). Provides the cross-platform fallback for emoji clusters in Canvas2D text. | pulp-canvas | 2026-05-17 |
| Brotli | v1.2.1 | MIT | Decoder used by the bundled WOFF2 path so Chromium-captured `@font-face` bytes can be registered by the native renderer. | pulp-canvas | 2026-08-12 |
| serd | 0.32.10 | ISC | Turtle reader and writer used by lilv. Vendored unmodified in `external/lilv/serd` (tarball SHA-256 `b0e93b49e52f01a049475b7886ef140407115a32d3b1e5dc5f95141c88275d1c`) | pulp-host | 2026-11-07 |
| sord | 0.16.22 | ISC | In-memory RDF store used by lilv. Vendored unmodified in `external/lilv/sord` (tarball SHA-256 `bb23b34b216579136795d518cffa73d91cf205594ce9accebfd408afb839173f`) | pulp-host | 2026-11-07 |
| sratom | 0.6.22 | ISC | LV2 atom serialization used by lilv for plug-in state. Vendored unmodified in `external/lilv/sratom` (tarball SHA-256 `0209b7d0f22c96abb416722ed735b0933be47931ecff4aa4b26ded7760b4f252`) | pulp-host | 2026-11-07 |
| WOFF2 | fb9c3379f260 | MIT | Google's WOFF2-to-sfnt decoder. Materialized browser imports register their exact packaged font subsets instead of substituting a system face. | pulp-canvas | 2026-08-12 |
| Oboe | 1.11.0 | Apache-2.0 | Android audio backend (AAudio/OpenSL ES abstraction) | pulp-audio | 2026-04-07 |
| Perfetto | v57.2 | Apache-2.0 | Tracing SDK (amalgamated `perfetto.cc`/`perfetto.h`, shipped as the `perfetto-cpp-sdk-src.zip` release artifact) for the dev-only Perfetto tracing subsystem. Fetched by pinned URL + SHA-256 in `tools/cmake/PulpTracing.cmake` ONLY when `PULP_TRACING=ON`; OFF by default, never linked into a shipping build, never exported by `cmake --install`. The prebuilt `trace_processor_shell` query tool (same v57.2) backs offline `pulp trace query --trace`; `pulp trace fetch` downloads it on demand into `$PULP_HOME`, SHA-256-verified per platform, never linked or shipped. | pulp-tracing (dev-only) | 2026-07-08 |
| pugixml | 1.16 | MIT | XML parsing and generation | pulp-runtime | 2026-04-07 |
| pybind11 | 2.13.6 | BSD-3-Clause | Python bindings for HeadlessHost (optional, FetchContent) | bindings/python | 2026-03-25 |
| Pygments | transitive | BSD-2-Clause | Syntax highlighter used by mkdocs + pymdownx.highlight; redistributed as inline HTML/CSS in the generated docs site | docs | 2026-04-22 |
| pymdown-extensions | >=10.7,<11 | MIT | Markdown extension bundle used by mkdocs-material (admonitions, tabs, superfences, highlight, emoji) | docs | 2026-04-22 |
| QuickJS | 2021-03-27 | MIT | Default JavaScript engine, embedded in CHOC's `choc_javascript_QuickJS.h` (the version is that header's `CONFIG_VERSION`); arrives only through the CHOC pin | pulp-view | 2026-10-22 |
| react | ^18.2.0 | MIT | Peer dependency of `@pulp/react` (packages/pulp-react); plugin authors install it themselves alongside the package — never bundled into Pulp itself | packages/pulp-react | 2026-04-29 |
| React (holdout fixture) | 18.3.1 | MIT | Unmodified `react` and `react-dom` development UMD builds embedded in the holdout `test/fixtures/import-differential/holdout/spectr-standalone.html`; evaluated only by Chromium inside the lab capture, never built, linked, or shipped. MIT text in `test/fixtures/import-differential/holdout/LICENSE-React.txt` | test fixture | 2026-10-23 |
| react-reconciler | ^0.29.2 | MIT | Reconciler runtime that `@pulp/react` (packages/pulp-react) wraps to drive `pulp::view::WidgetBridge`; npm-installed, not bundled into the C++ tree | packages/pulp-react | 2026-04-29 |
| scheduler | ^0.23.2 | MIT | Cooperative-scheduling runtime pulled in transitively by react-reconciler for `@pulp/react`; npm-installed, not bundled into the C++ tree | packages/pulp-react | 2026-04-29 |
| SDL3 | 3.4.18 | zlib | Cross-platform windowing, input, GPU context | pulp-view | 2026-03-25 |
| SheenBidi | v3.0.0 | Apache-2.0 | Unicode Bidirectional Algorithm engine. Backs `core/canvas::BidiAnalyzer` for Arabic / Hebrew / mixed-direction text — provides a Pulp-owned bidi pass that does not depend on system ICU, consumed by `TextRunPlanner` as the canonical fallback for iOS / Android / headless / minimal-toolchain hosts. Item 6.8 of the 2026-05-24 macOS plugin-authoring plan. | pulp-canvas | 2026-05-26 |
| simdjson | v3.12.3 | Apache-2.0 | JSON parser used by fastgltf; fetched only when `PULP_ENABLE_SCENE3D=ON` | pulp-scene | 2026-06-03 |
| Skia | chrome/m158 | BSD-3-Clause | GPU 2D rendering engine. Pre-built via [danielraffel/skia-builder](https://github.com/danielraffel/skia-builder) fork (adds iOS device/simulator, visionOS, mac-x86_64, Windows ARM64, and `Skia.xcframework` slices that upstream `olilarkin/skia-builder` doesn't ship). The fork tracks Skia's `chrome/m158` tag and is the active dependency until upstream publishes those slices. Call sites use the `SkShaders::*` gradient namespace + the 3-arg `ParagraphBuilder::make(..., SkUnicode)` signature; m150 also moves `SkRegion::setRects` to an `SkSpan` parameter and changes the `SkStrikeRef` accessor used by the text shaper. Linux, Windows, macOS, and Android closure exports select the assets Vellum locks from `chrome/m158-attested.2`. iOS uses `chrome/m158-attested.2` archives and Wasm uses the `chrome/m158` archive from the same Skia and Dawn source revisions. The process-global `SkLogHandler` callback and Graphite's client-owned `ContextOptions::fExecutor` (m153+) remain separately routed and measured; since m157 Skia ships no default `SkExecutor`, and threaded pipeline compilation needs a client subclass built without RTTI (since m158 `SkExecutor` is the `std::function` instantiation of the templated `SkExecutorBase`). The bundled skottie + sksg modules (same Skia repo, same BSD-3-Clause license , no separate dependency) are linked only when the opt-in `PULP_LOTTIE` CMake option is enabled and its real link probe succeeds. The `wasm` slice remains Ganesh on WebGL2 (no Dawn or Graphite) and still omits jsonreader/skresources, so Lottie is unavailable there. The wasm slice is validated only against Emscripten 6.0.2 / wasi-sdk 25.0 (`determinism.web_toolchain` in `tools/deps/manifest.json`). The static libraries also package Expat, libjpeg-turbo, libpng, libwebp, Wuffs, Chromium zlib, PartitionAlloc and HarfBuzz (and FreeType on Android); their notices are under Skia in `NOTICE.md`. | pulp-canvas, pulp-render | 2026-11-01 |
| Sparkle | 2.10.0 | MIT | Opt-in macOS app updater. `pulp_add_sparkle()` downloads the SHA-256-pinned official release asset into the consuming project's build tree and embeds `Sparkle.framework` in that standalone `.app` only — never in a plug-in bundle; the SDK reaches it through the Objective-C runtime and never links it. Upstream bundles bsdiff (BSD-2-Clause), sais-lite (MIT) and ed25519 (zlib); their notices are in `NOTICE.md`. | pulp-standalone (runtime lookup), `pulp_add_sparkle()` | 2026-10-02 |
| stb_vorbis | v1.22 | MIT OR Unlicense (public domain) | Ogg Vorbis decoding behind `FormatRegistry` (`core/audio/src/ogg_reader.cpp`); vendored beside the dr_libs headers with one local patch that rejects negative comment-header string lengths (`tools/deps/patches/dr_libs/0002-stb_vorbis-reject-negative-header-string-lengths.patch`) | pulp-audio | 2026-04-06 |
| Surge Synth Team tuning-library | release_1.1.0 (`64a939111891`) | MIT | Optional Scala `.scl` / `.kbm` parser and tuning-table lookup. Fetched source-only via FetchContent only when `PULP_ENABLE_SCALA_TUNING=ON` or when a developer runs `pulp add sst-tuning-library`; Pulp exposes it through `pulp::midi::ScalaTuningProvider` behind the provider-neutral `TuningProvider` API. Installed SDKs may ship Pulp-owned wrapper glue for `pulp_enable_midi_tuning_provider()`, but Surge's tuning-library source is not part of the default dependency chain. | pulp-midi | 2026-07-07 |
| three.js | 077dd13c0e86 | MIT | Pinned native WebGPU runtime for demos, tests, and installed-SDK consumers. Fetched or supplied through `PULP_THREEJS_RUNTIME_DIR` when `PULP_ENABLE_THREEJS_RUNTIME=ON` (the default when GPU support is enabled), then staged under `share/pulp/threejs`. | pulp-render | 2026-08-29 |
| TweetNaCl | 20140427 | Public domain | Ed25519 sign/verify per RFC 8032 — Sparkle appcast signatures and signed node/package metadata | pulp-runtime | 2026-05-25 |
| V8 | v8-m158-15.8.62.6-38351a002e2c | BSD-3-Clause | JIT JavaScript engine backend (optional, selected with `PULP_JS_ENGINE=v8`; default is QuickJS, with JSC opt-in on Apple). Sealed prebuilt `libv8` (exports only `v8::`/`cppgc::`; bundles ICU/zlib/Abseil internally) via the [danielraffel/v8-builder](https://github.com/danielraffel/v8-builder) release matched to the active Skia/Dawn chrome/m158 provider generation; fetched by `tools/scripts/fetch_v8_for_release.py` into `external/v8-build/`. Exact provider identity and ODR gates remain mandatory. The m158 Android V8 provider requires API 29+ (general Pulp/QuickJS Android remains API 26); V8 is unavailable on iOS, where QuickJS and JSC remain supported. See NOTICE.md for bundled ICU/zlib/Abseil attribution. | pulp-view | 2026-11-01 |
| vellum-gpu-runtime | 0.2.8 (9b6edb5f) | MIT | gpu-runtime, the GPU device layer shared by GPU audio and rendering: Pulp's macOS device targets forward to it on every architecture (arm64, x86_64 and universal builds all resolve the universal Skia asset its renderer lock pins), and its coordinator owns the Dawn proc table. Fetched from the Vellum repository's `gpu-runtime/` at a pinned commit; adds no third-party code (its Dawn is the Skia toolchain's, checked against its renderer lock). | pulp-gpu-device, pulp-gpu-audio (macOS) | 2026-11-04 |
| vellum-rmlui-sdk | 58de2514 | MIT | Vellum's `rmlui/` project at a pinned commit, built and installed by the advisory RmlUi native adapter lane so `pulp-test-rmlui-native-surface` has the `VellumRmlUiNative` package it links. Test-only: built on the CI runner (which fetches RmlUi and FreeType itself), cached by commit, never bundled or shipped. | CI lane `rmlui-native` | 2026-11-16 |
| vellum-sdk | 0.2.8 | MIT | The lock-pinned Vellum SDK release (`pulp.lock` `vellum.sdk_url`, SHA-256 verified), fetched by the darwin-arm64 release leg to build the optional pulp-vellum bridge and staged whole under the Pulp SDK's `share/pulp/vellum-sdk/<version>/sdk`. Redistributes its bundled Node.js runtime, TypeScript, esbuild, RmlUi, three.js and fonts under their own licenses (see the SDK's own notices). Not used by other platforms. | pulp-vellum, pulp-vellum-audio (darwin-arm64 release SDK) | 2026-11-23 |
| VST3 SDK | v3.8.1_build_84 | MIT | VST3 plugin format (pluginterfaces + base) | pulp-format | 2026-03-24 |
| WebGPU-distribution | 17dcd42a7683 | MIT | WebGPU C API wrapper for Dawn (FetchContent) | pulp-render | 2026-03-25 |
| wgpu-native | v24.0.3.1 | MIT OR Apache-2.0 | Prebuilt WebGPU runtime (`libwgpu_native`) that WebGPU-distribution links on desktop GPU builds and Pulp stages beside each module. Every release asset is pinned by SHA-256 (archive and extracted tree) in `tools/deps/manifest.json`; `setup.sh` and configure refuse a mismatch. | pulp-render | 2026-10-12 |
| yaml-cpp | 0.9.0 | MIT | YAML frontmatter parser for the DESIGN.md import source (FetchContent) | pulp-view | 2026-05-13 |
| Yoga | 3.2.1 | MIT | CSS Flexbox/Grid layout engine (Meta, FetchContent) | pulp-view | 2026-03-29 |
| zix | 0.8.2 | ISC | Portable data structures and file system helpers used by lilv, serd, and sord. Vendored unmodified in `external/lilv/zix` (tarball SHA-256 `4c73aab0f8cbbfe56b00c8c6d648316021e699c5ae6cbf254391ef309047e67b`) | pulp-host | 2026-11-07 |

## Open-Source Format SDKs Pulp Can Bootstrap

These SDKs are permissively licensed and may be cloned, fetched, or installed as part of normal Pulp workflows:

| SDK | License | Required For | Bundled? |
|-----|---------|-------------|----------|
| VST3 SDK | MIT | VST3 format | Cloned at configure time (`git clone --depth 1`) |
| AudioUnit SDK | Apache-2.0 | AU v2 format | Cloned at configure time (`git clone --depth 1`) |
| CLAP | MIT | CLAP format | FetchContent (automatic) |
| LV2 SDK | ISC | LV2 format | FetchContent (automatic) |
| lilv, serd, sord, sratom, zix | ISC | Hosting LV2 plug-ins | Vendored in `external/lilv` |

## Optional Developer-Supplied Vendor SDKs

These SDKs are not part of Pulp's redistributed dependency chain. Pulp may integrate with them only through explicit opt-in local configuration.

| SDK | License | Used For | Pulp Boundary |
|-----|---------|----------|---------------|
| AAX SDK | Separately licensed by Avid | Optional AAX format integration | Developer obtains independently, keeps it out-of-tree, and points `PULP_AAX_SDK_DIR` at it |
| ARA SDK | MIT-compatible (Celemony) | Optional ARA 2.x integration (pitch correction, spectral editing, clip-aware workflows) | Developer obtains independently (https://github.com/Celemony/ARA_SDK), keeps it out-of-tree, points `PULP_ARA_SDK_DIR` at it, and sets `PULP_ENABLE_ARA=ON`. Never bundled. |
| ASIO SDK | Proprietary (Steinberg) | Optional ASIO device I/O integration | Developer obtains independently; never bundled or exported by Pulp |

## Optional Developer Tooling (installed on demand, not bundled)

These power **developer-only** tooling — building/testing the JS packages
(`@pulp/react`, `pulp-import-ir`), the Figma plugin, the desktop video-proof
composer (`tools/local-ci`), and the Motion visual-analysis lane
(`tools/motion/visual`). They are **not part of the Pulp SDK and are never
shipped in end-user plugins**. Pulp commits only its own source; these
third-party packages are installed on demand (`npm` / `pip`) into ignored
directories and used under their own licenses. Intentionally absent from
`NOTICE.md` (which lists redistributed code only).

| Tool | License | Used For | Pulp Boundary |
|------|---------|----------|---------------|
| Cmajor toolchain (`cmaj`) | GPL-3.0 or separately licensed commercial distribution | Optional validation and artifact generation from developer-owned `.cmajorpatch` sources | Developer supplies and licenses the executable independently. Pulp invokes it only through `tools/scripts/cmajor_external.py`; it is never committed, downloaded, bundled, exported, shipped, or required by the normal build or public CI. Generated artifacts remain developer-owned inputs and are not checked into Pulp. |
| esbuild | MIT | Build-time JS/TS bundler for `@pulp/react`, `pulp-import-ir`, the Figma plugin, and the Three.js IIFE bundle | `npm` devDependency, installed on demand; build-time only. Never committed, bundled, exported by `cmake --install`, shipped in plugins, or required by public CI. |
| Faust compiler (`faust`) | GPL-2.0-or-later | Optional offline C++ artifact generation from developer-owned `.dsp` sources | Developer supplies the executable independently. Pulp's CMake helper invokes it only when found; it is never committed, downloaded, bundled, exported, shipped, or required by the normal build or public CI. Pulp's checked-in example DSP implementations are Pulp-owned references, not claimed compiler output. |
| fflate | MIT | Deflate/zip in the developer-only Figma plugin (`tools/figma-plugin`) | Same boundary. |
| ffmpeg-static | Wrapper MIT; bundled FFmpeg binaries GPL/LGPL | Encodes captured frames into the MP4 used by the video-proof composer | `npm` devDependency in `tools/local-ci`; runtime also accepts a system `PULP_FFMPEG`/`PATH` ffmpeg. Same boundary. |
| json-schema-to-typescript | MIT | Generates TypeScript types from JSON Schema for the Figma plugin | Same boundary. |
| mise | MIT | Locked installer and task runner for the exact build-tool versions pinned in `tools/toolchain/manifest.toml` (CMake, Ninja, Python, Node.js, clang-format, Tart), plus the `.mise.toml` project tasks | Developer installs it independently. Pulp commits only its config and generated lock files. Use the locked profile for reproducibility-sensitive builds, Windows VM probes, release investigations, and toolchain changes. It is never committed, bundled, exported by `cmake --install`, or shipped in plugins; setup/CI migration remains a reviewed follow-up. |
| numpy | BSD-3-Clause | Array ops for the Motion visual-analysis lane (`tools/motion/visual`) | `pip`, installed on demand; analysis-only, never bundled or shipped. |
| opencv-python | Apache-2.0 (OpenCV); packaging MIT | Optional affine estimation for the Motion visual-analysis lane (graceful PIL/FFT fallback when absent) | `pip` (optional); analysis-only, never bundled or shipped. |
| Pillow | HPND (BSD-style) | Image IO for the Motion visual-analysis lane | `pip`; analysis-only, never bundled or shipped. |
| Remotion | Remotion License (source-available; free under their tier, paid company license above it) | Composes annotated proof videos (`remotion`, `@remotion/bundler`, `@remotion/renderer`; also pulls MIT `react`/`react-dom`) | `npm` devDependency in `tools/local-ci`. Companies over Remotion's free tier need a Remotion license. Same boundary. |
| scikit-image | BSD-3-Clause | Image metrics for the Motion visual-analysis lane | `pip`; analysis-only, never bundled or shipped. |
| TypeScript | Apache-2.0 | Type-checking/build for `@pulp/react`, `pulp-import-ir`, and the Figma plugin | `npm` devDependency; build-time only. Same boundary. |
| Vitest | MIT | Unit tests (with `@vitest/coverage-v8`) for `@pulp/react` and `pulp-import-ir` | `npm` devDependency; test-only. Same boundary. |

**Type definitions and prerequisites (not pinned here):** the TypeScript
packages also pull DefinitelyTyped `@types/*` and `@figma/plugin-typings`
(type-only, MIT/DefinitelyTyped, never emitted into shipped code). Developer/CI
prerequisites supplied by the environment — the Rust toolchain (`cargo`/`rustc`)
for the experimental `pulp-rs` CLI and native-component examples, the CI linters
`yamllint` (GPL-3.0) and `actionlint` (MIT), and Docker for the visual-harness
image — are likewise developer/CI-supplied, never bundled, exported, or shipped.

## System / OS-Provided Dependencies (not bundled)

These operating-system libraries, services, and frameworks are **not** part of
Pulp's redistributed dependency chain — Pulp does not bundle, vendor, fetch, or
export them. They are provided by the user's OS (or installed by the user), and
Pulp reaches them by dynamic linking, runtime `dlopen`, D-Bus IPC to a system
service, or subprocess invocation. They are intentionally absent from
`NOTICE.md` (which lists redistributed code) and are recognized here and on the
public licensing page (`docs/reference/licensing.md`).

| Name | License | How Used | Pulp Boundary | Platform |
|------|---------|----------|---------------|----------|
| ALSA (alsa-lib / libasound) | LGPL-2.1-or-later | Native audio + MIDI I/O | Dynamically linked (`find_package(ALSA)`); not redistributed | Linux |
| JACK (libjack; PipeWire JACK layer) | LGPL-2.1-or-later | Optional low-latency audio | Compiled in when its headers are found at build time (`PULP_HAS_JACK`); loaded at run time, never linked or redistributed | Linux |
| D-Bus (libdbus-1) | AFL-2.1 OR GPL-2.0-or-later | Desktop IPC transport (portals, AT-SPI, BlueZ) | Runtime `dlopen("libdbus-1.so.3")`; no build-time link, not redistributed | Linux |
| BlueZ (org.bluez) | GPL-2.0-or-later (daemon) / LGPL-2.1-or-later (libs) | Bluetooth-LE MIDI scan/connect/GATT | D-Bus IPC to the system `org.bluez` service; not linked or redistributed | Linux |
| xdg-desktop-portal | LGPL-2.1-or-later | Native file open/save dialogs | D-Bus IPC; not linked or redistributed | Linux |
| AT-SPI2 (at-spi2-core) | LGPL-2.1-or-later | Accessibility tree export | D-Bus IPC over the a11y bus; not linked or redistributed | Linux |
| xclip / xsel / wl-clipboard | GPL-2.0-or-later / GPL-3.0-or-later | Arbitrary-MIME clipboard | Invoked as a subprocess; not linked or redistributed | Linux |
| Windows SDK / WinRT (Windows.Devices.Bluetooth, WASAPI, UI Automation, Win32) | Microsoft — OS/SDK provided | BLE MIDI, audio, accessibility, dialogs, windowing | System APIs in the base Windows SDK (links `WindowsApp`/`runtimeobject`); no out-of-band package | Windows |
| Apple system frameworks (CoreAudio, CoreMIDI, CoreBluetooth, Cocoa/UIKit) | Apple — OS provided | Audio/MIDI/Bluetooth/windowing | Linked system frameworks; OS-provided, not redistributed | macOS / iOS |
