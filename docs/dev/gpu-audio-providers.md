# GPU audio WebGPU providers

The table describes the CMake link choices at the audited source revision. Each
row still needs a built image and a hardware receipt for the platform and build
options actually shipped.

| Pulp target platform | Provider and conditions |
| --- | --- |
| macOS arm64 | With a Skia Dawn slice and `PULP_USE_GPU_RUNTIME=ON` (the default), GPU audio forwards through gpu-runtime. Source mode uses the selected Skia Dawn. A verified `PULP_GPU_RUNTIME_PREFIX` selects archive mode. With `PULP_UI_FROM_VELLUM_IN_TREE=ON` and gpu-runtime enabled, the GPU device links the Vellum SDK's Dawn provider. With gpu-runtime disabled, the legacy device uses Skia Dawn when present. Without Skia Dawn, the native fallback link is wgpu-native when available. [Device selection][device], [runtime][runtime], [Vellum link][vellum], [native link][native]. |
| macOS x86_64 and universal | The same CMake conditions apply. Source mode can use the selected Intel or universal Skia Dawn slice. Archive and in-tree Vellum modes require matching artifacts. The wgpu-native fallback uses the selected target architecture or a combined dylib for universal. [Runtime][runtime], [native link][native], [architecture selection][darwin]. |
| Windows x64 and arm64 | Skia Dawn when the selected Skia slice contains Dawn. Otherwise, wgpu-native through WebGPU-distribution when the GPU build resolves its `webgpu` target. Windows selects the prebuilt for the compiler's target architecture. [Dependency selection][deps], [architecture selection][win-arch], [native link][native]. |
| Windows ARM64EC and ARM64X | Matching Skia Dawn is required for GPU-enabled builds. CMake never declares wgpu-native for these ABIs and refuses a GPU configure without the required Dawn. [Windows provider rules][win]. |
| Linux x64 and arm64 | Skia Dawn when the selected Skia slice contains Dawn. Otherwise, wgpu-native when the GPU build resolves its `webgpu` target. gpu-runtime's native forwarding gate excludes Linux. [Dependency selection][deps], [native link][native], [runtime][runtime]. |
| iOS device and simulator | GPU-enabled builds use the Dawn archive from the matching Skia slice. Finding Skia enables the WebGPU feature on mobile. The wgpu-native declaration and macOS gpu-runtime gate both exclude iOS. [Mobile selection][mobile], [native link][native], [Windows and mobile rules][win], [runtime][runtime]. |
| Android arm64-v8a and x86_64 | GPU-enabled builds use the Dawn archive from the matching Skia slice. The mobile dependency path enables WebGPU when it finds Skia and does not fetch wgpu-native. [Mobile selection][mobile], [native link][native], [Windows and mobile rules][win]. |
| Web (wasm32) | The browser GPU-audio worker is a separate Emscripten target. Its compile and link flags select `emdawnwebgpu`, which delegates to the browser's WebGPU implementation. [Wasm worker][wasm]. |

The native gate for linking wgpu-native is `PULP_HAS_WEBGPU`, a `webgpu`
target, and no Skia-provided Dawn. The in-tree Vellum GPU device with
gpu-runtime omits that link. Fetching or staging wgpu-native alone is
insufficient evidence that an image links it. GPU-off builds without a device
use the no-render audio implementation. [Provider decision][decision],
[native link][native], [GPU-audio link][audio].

The configure guard checks each executable and shared or module library in the
Pulp source build for both wgpu-native and Dawn in its link closure. It follows
private static-library links and recognizes Pulp's provider targets and standard
library names. It sees the names in CMake link entries, including both branches
of a generator expression. The guard cannot inspect arbitrary prelinked
binaries or renamed libraries. Installed consumers and the browser worker
require artifact-level evidence. The existing in-tree Vellum device-owner
check covers the separate case of two GPU device layers.

## Native dispatch check

With `pulp-test-web-gpu-convolver` built, run:

```sh
python3 tools/validation/gpu_audio_gate.py build --receipt gpu-audio-gate.json
```

Use `--config Release` for a multi-config build. The wrapper selects two named
CTest cases and requires both to pass with 19 successful device readbacks
across 19 expected audio blocks. Each counted block corresponds to one
successful GPU convolution submission and completion. A CTest skip, including
a missing adapter or a software adapter such as WARP, llvmpipe, lavapipe or
SwiftShader, makes the run `UNMEASURED` and returns exit 2. Missing cases,
missing dispatch counts, or test failures return exit 1.

After a successful run, the wrapper reruns the same cases with
`PULP_GPU_AUDIO_FORCE=unavailable`. The gate requires both cases to reach the
forced-unavailable result and report zero completed blocks. The receipt records
the control's `UNMEASURED` result. An unrelated skip or a successful dispatch
with the provider forced unavailable fails the gate.

The native receipt covers only these convolver cases. The product GPU NAM
render, real-time and driver behavior, and browser dispatches need their own
receipts on the corresponding hosts.

[device]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/core/render/CMakeLists.txt#L32-L90
[runtime]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/tools/cmake/PulpGpuRuntime.cmake#L28-L96
[vellum]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/integrations/pulp-vellum/cmake/PulpVellumUiInTree.cmake#L197-L213
[native]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/core/render/CMakeLists.txt#L306-L419
[darwin]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/tools/cmake/PulpDependencies.cmake#L120-L183
[deps]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/tools/cmake/PulpDependencies.cmake#L98-L183
[win-arch]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/tools/cmake/PulpDependencies.cmake#L107-L119
[win]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/tools/cmake/PulpWindowsSkiaProvider.cmake#L103-L136
[mobile]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/tools/cmake/PulpDependencies.cmake#L389-L411
[wasm]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/tools/cmake/PulpGpuWasm.cmake#L96-L108
[decision]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/tools/cmake/PulpSkiaDawnProvider.cmake#L19-L56
[audio]: https://github.com/Generous-Corp/pulp/blob/bb77e1f9dbfdc8fbd969cc791769770aee0e4a3f/core/gpu_audio/CMakeLists.txt#L157-L180
