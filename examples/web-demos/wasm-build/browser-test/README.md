# WAMv2 browser load test

Headless, deterministic proof that a Pulp WAMv2 plugin loads and renders audio
in a real browser through the full AudioWorklet path. Uses an
`OfflineAudioContext`, so it is speakerless and reproducible.

## Run

1. Build the SINGLE_FILE worklet module (an ES-module factory):

   ```
   emcmake cmake -S . -B build -DPULP_WAM_CHOC_INCLUDE=<dir containing choc/>
   cmake --build build --target PulpGainWorklet-wam
   ```

2. Assemble the served files next to this directory:

   ```
   cp build/PulpGainWorklet.js          browser-test/wam-dsp.js
   cp ../../../core/format/src/wasm/wam-processor.js browser-test/
   cp ../../../core/format/src/wasm/wam-runtime.mjs  browser-test/
   cp ../../../core/format/src/wasm/wam-plugin.js    browser-test/
   ```

3. Serve and open:

   ```
   node browser-test/serve.mjs    # http://localhost:8731/
   ```

The page reports pass/fail and exposes `window.__result` for automation
(Playwright / chrome-devtools). Checks: plugin instantiates, render produces a
full finite non-silent buffer, unity passthrough ≈ 0.5, descriptor parses, GUI
renders.

## Notes

- The DSP module must be the SINGLE_FILE + MODULARIZE + EXPORT_ES6 build
  (`pulp_add_wam_plugin(... SINGLE_FILE)`): the BASE64-embedded wasm avoids
  fetch/async-compile in worklet scope, and the ES-module factory is imported by
  `wam-processor.js`.
- `registerProcessor` runs synchronously; the DSP is instantiated async inside
  the constructor (AudioWorklet `addModule` does not await a module top-level
  await), and the worklet stays silent until ready.
- `wam-runtime.mjs` avoids `TextEncoder`/`TextDecoder` (undefined in
  `AudioWorkletGlobalScope`).

## Skia raster benchmark

Use the published scalar and SIMD Wasm archives from the same
[attested skia-builder release](https://github.com/danielraffel/skia-builder/releases/tag/chrome/m161-attested.3).
Compare each archive and Sigstore bundle with its release asset SHA-256.
Verify each archive against its bundle with `gh attestation verify` before
extracting it. Use the same Emscripten toolchain and dependency revisions for
both builds.

From the repository root, set `SKIA_SCALAR` and `SKIA_SIMD` to the extracted
roots and `CHOC_INCLUDE` to the directory containing `choc/`.

```sh
fixture=examples/web-demos/wasm-build/browser-test
emcmake cmake -G Ninja -S "$fixture" -B build-raster-scalar -DCMAKE_BUILD_TYPE=Release \
  -DSKIA_DIR="$SKIA_SCALAR" -DPULP_WEBUI_CHOC_INCLUDE="$CHOC_INCLUDE"
emcmake cmake -G Ninja -S "$fixture" -B build-raster-simd -DCMAKE_BUILD_TYPE=Release \
  -DSKIA_DIR="$SKIA_SIMD" -DPULP_WEBUI_CHOC_INCLUDE="$CHOC_INCLUDE" -DPULP_WEBUI_SKIA_SIMD=ON
tools/ci/governed-build.sh cmake --build build-raster-scalar
tools/ci/governed-build.sh cmake --build build-raster-simd
node "$fixture/validate.mjs" --scalar-dir build-raster-scalar --simd-dir build-raster-simd
```

The runner uses Chrome and `playwright-core`. It compares raw RGBA hashes
for three frames of Pulp-drawn text and blurred panels. Startup spans module
import through the first raster frame in a fresh browser context. Frame times
cover CPU drawing within animation callbacks after warmup. The fallback
trial simulates a browser that rejects the SIMD probe and checks that only
scalar assets load.

For the SuperConvolver browser editor, build both variants with the same
options from its own CMake project. Pass their module URLs to `mountPulpUi`
as `moduleUrl` and `simdModuleUrl`. Omitting `simdModuleUrl` selects scalar.
