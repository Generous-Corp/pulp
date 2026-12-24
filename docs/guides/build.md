# Building from source

Build Pulp itself when you want to contribute, change the framework, or build
for a platform without a published SDK. To make a plugin with the released SDK,
start with [Getting Started](getting-started.md) instead.

## Prerequisites

- git and git-lfs (`git lfs install` once)
- CMake 3.24 or later
- A C++20 compiler: Clang 15+, GCC 13+ or MSVC 2022+
- macOS: Xcode Command Line Tools (`xcode-select --install`)
- Linux: ALSA headers (`sudo apt install libasound2-dev`). For UI and GPU
  builds, also:
  ```bash
  sudo apt install libx11-dev libxext-dev libxrandr-dev libxrender-dev libxfixes-dev libxi-dev libxinerama-dev libxkbcommon-dev libwayland-dev wayland-protocols libegl1-mesa-dev libgl1-mesa-dev libgbm-dev libdrm-dev libdbus-1-dev
  ```
  If git-lfs is installed per user (for example in `~/.local/bin`), make sure
  that directory is on the PATH non-interactive shells use.
- Windows: Visual Studio 2022 or its Build Tools, and Git for Windows

To use the exact CMake, Ninja, Python, Node.js and clang-format versions Pulp
pins, see [Pinned build tools with mise](mise.md).

## Build

```bash
git clone https://github.com/Generous-Corp/pulp.git
cd pulp
./setup.sh
```

On Windows, run `powershell -ExecutionPolicy Bypass -File .\setup.ps1`. It
sets up the Visual Studio environment, runs the same bootstrap through Git
Bash, and maps the checkout to a short drive letter so long paths do not break
the first dependency download.

`setup.sh` downloads the pinned dependencies, then configures `build/` as
Release without the example projects and builds it. A later reconfigure of the
same directory keeps both settings. Useful options:

| Option | Effect |
|---|---|
| `--deps-only` | Download dependencies only; configure and build yourself |
| `--examples` | Also build the example projects (a long first build) |
| `--debug` | Debug instead of Release |
| `--ci` | Non-interactive |
| `--print-plan` | Print the configure and build plan, then exit |
| `--dry-run` | Show what would be done |

After the first build, `pulp build` rebuilds. In a source checkout it builds
only the targets your working changes affect, and says so; `pulp build --all`
builds everything. To drive CMake yourself:

```bash
./setup.sh --deps-only
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8
ctest --test-dir build --output-on-failure
```

Build Release unless you are debugging. A Debug build of a GPU editor is
much slower, and that slowness is easy to mistake for a bug.

`pulp doctor` checks the toolchain, the checkout and the pinned SDKs.
`pulp doctor --fix` repairs what it can.

`pulp create` run inside a checkout still makes an ordinary SDK project, next
to the repository rather than inside it, and builds it against an SDK installed
from the checkout. `pulp create <name> --in-tree` adds an example under
`examples/` that builds from the live sources instead.

## Editors and Vellum

On hosts `pulp.lock` pins an SDK for, `setup.sh` also downloads the
[Vellum](https://github.com/Generous-Corp/vellum) SDK named in `pulp.lock`,
checks its digest, and stages it. Plugins built from the checkout then get
Vellum editors when the build asks for them (`-DPULP_UI=vellum`). Without that,
the build uses Pulp's in-tree UI layer.

`PULP_UI=none ./setup.sh` skips Vellum and the Skia and Dawn downloads, for an
audio-only build. [Choosing a UI](../getting-started/choosing-your-ui.md)
covers how a source build finds Vellum and how to select a release.

## Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `PULP_BUILD_TESTS` | ON | Build test targets |
| `PULP_BUILD_EXAMPLES` | ON | Build the example projects. `setup.sh` configures `OFF` unless `--examples` is passed. |
| `PULP_EDITOR_AUTOMATION_EXTENSION` | OFF | Test-automation seam. CLAP plug-ins built with it ON answer `get_extension("pulp.editor-automation/1")` (`capture_png`, the open editor's frame as PNG) and `"pulp.editor-automation/2"` (also `observe`, the editor's element tree, and `inject_input`, a synthetic click or drag), for a host that dlopens the bundle. With it OFF the CLAP forwarders are not compiled and both ids answer null; a Vellum editor's own observation and input code is linked either way. Configure warns when it is ON, and `pulp ship` refuses to sign for distribution, package, notarize or share a binary that carries either id. A project built against an installed SDK sets the same variable in its own configure. ABI and payloads: [editor-host contract](editor-host-contract.md#driving-an-editor-from-a-host-process-pulpeditor-automation). |
| `PULP_ENABLE_GPU` | ON | Enable Dawn/Skia GPU rendering |
| `PULP_TEST_PCH` | ON on Clang, OFF elsewhere | Share one precompiled Catch2 + standard-library header across the Catch2 test executables (`pulp-test-pch-cxx20` / `-cxx23` carriers). Suites with ObjC++ sources, per-target `-f`/`-std` options, or `NO_PCH` compile as before; `<build>/pulp-test-pch.tsv` lists every decision and the `test-pch-wiring` ctest verifies it against the generated compile lines. |
| `PULP_ENABLE_PROJECT_PACKAGE` | ON | Build and export the optional project-package component and dependent Timeline authoring tools. `OFF` omits them, so the installed SDK cannot satisfy a request for the `project-package` component. |
| `PULP_ENABLE_JS` | ON | Build the JS scripting and web-compat layer (`pulp::view-script`). `OFF` yields a native-only `pulp::view` with no JS engine. Binaries are smaller, and the native faithful-vector design-import path still works. |
| `PULP_PROFILE` | `dev` | Build profile. `dev` leaves every option at its own default. `release` is the one authoritative statement of the shipped option set: it seeds `PULP_BUILD_TESTS`, `PULP_BUILD_EXAMPLES`, `PULP_ENABLE_AUDIO_PROBES`, `PULP_DEV_BRIDGE_EXEC`, `PULP_DEV_BUILD`, `PULP_TRACING`, `PULP_ENABLE_FUZZING`, `PULP_BENCHMARK` and `PULP_RT_WORK_COUNTERS` OFF and refuses the configure if a `-D` or a stale cache sets any of them ON (pass the option OFF or use a fresh build directory). `PULP_ENABLE_DESIGN_IMPORT` and `PULP_ENABLE_INSPECTOR` are recorded but not enforced. The release workflows, `release-cli-local.sh` and `tools/ci/intel-vm-cross-build.sh` pass only `-DPULP_PROFILE=release`; every `sdk-provenance.json` records the profile as `build_profile`, and a release marker is only minted from a `release` cache. The from-source checkout SDK behind `pulp sdk install` (`ensure_checkout_sdk` in `tools/cli/cli_sdk.cpp`) is a developer SDK by decision and passes `-DPULP_PROFILE=dev`: the dev profile keeps hot reload and the dev bridge working for a project built against it, its stamp records `build_profile: dev`, and it still passes tests, examples, audio probes and the exec bridge OFF explicitly. A release SDK comes only from `release-cli.yml`. `PULP_PROFILE_ALLOW_OVERRIDE=ON` downgrades the refusal to a warning naming each overridden option, for a development build that must not ship; it publishes `PULP_PROFILE_OVERRIDDEN=ON`, so a release marker cannot be minted from that build and its source-install stamp records `build_profile: dev`. |
| `PULP_DEV_BRIDGE_EXEC` | follows `PULP_BUILD_TESTS` | Compile the developer-only shell `exec` / `execAsync` JS bridge into `pulp::view-script`. `OFF` compiles the registrar out entirely (the archive carries no `/bin/sh` body), independent of the runtime `exec` capability gate. Release and SDK builds get `OFF` from `PULP_PROFILE=release` and record it as `bridge_exec: false` in `sdk-provenance.json`; the `pulp-bridge-exec-ship-symbol-absence` ctest proves the symbol is absent from a gate-off object. |
| `PULP_JS_ENGINE` | auto | JS engine: `auto`/`quickjs` compile QuickJS only; `jsc` adds JavaScriptCore on Apple and makes it the default; `v8` adds the sealed V8 backend and makes it the default (only when `PULP_ENABLE_JS=ON`) |
| `PULP_DEV_SHARED_UI` | OFF | macOS development only: link plug-in modules against one shared Pulp runtime dylib for fast relinks. Never distributable; see [Fast plug-in relinks](#fast-plug-in-relinks-pulp_dev_shared_ui). |
| `PULP_ENABLE_AAX` | OFF | Enable optional AAX format |
| `PULP_ENABLE_FUZZING` | OFF | Build the libFuzzer targets and their `<target>-smoke` ctests (see [Test lanes](test-lanes.md), "The fuzz lanes"). The whole tree is then compiled with the library-side sanitizer list (`fuzzer` becomes `fuzzer-no-link`), so coverage counters and ASan reach the decoders and parsers behind each entry point, not only the entry file. |
| `PULP_FUZZ_SANITIZERS` | `fuzzer,address` | Comma-separated `-fsanitize=` list the fuzz targets build with. A host whose ASan runtime cannot start sets it to `fuzzer`. |
| `PULP_FUZZ_RUNTIME_ARCHIVE` | empty | Path to a libFuzzer static archive for a compiler that ships no `-fsanitize=fuzzer` runtime. Apple clang accepts `fuzzer-no-link`, so on macOS point this at Homebrew's `llvm@<N>/lib/clang/<N>/lib/darwin/libclang_rt.fuzzer_osx.a` (same LLVM major as the Xcode clang) and the fuzz targets link it instead of asking the driver. |
| `PULP_ENABLE_ABLETON_LINK` | OFF | Enable the source-build-only desktop Link adapter. Requires a developer-supplied, out-of-tree checkout at `PULP_ABLETON_LINK_SDK_DIR`; its adapter header and target are build-interface-only and never installed or exported. |

### Native-only builds (`-DPULP_ENABLE_JS=OFF`)

When `PULP_ENABLE_JS=OFF`, `pulp::view` links only the JS-free `pulp::view-core`;
the scripting layer (`pulp::view-script`: JS engine, web-compat and widget
bridge) is neither built nor linked, so a standalone built on `pulp::view`
carries zero JS-engine symbols. Use it for apps that drive the UI through the
native view API or the faithful-vector design-import lane (native Skia
`draw_svg` + native overlays) rather than JS-scripted UIs. The
`pulp-design-import-standalone` example carries a build-time `nm` assertion
(`tools/cmake/AssertNoJsSymbols.cmake`) that fails the build if a native-only
binary ever links the JS layer. Consumer C++ can gate optional JS use on the
`PULP_ENABLE_JS` compile definition (`PUBLIC` on `pulp::view-core`).

## Fast plug-in relinks (`PULP_DEV_SHARED_UI`)

A plug-in module normally links every Pulp library and the Skia/Dawn stack
statically, so each format binary is a 30 to 45 MB image, and a one-file edit
relinks and rescans all of them. With `PULP_DEV_SHARED_UI=ON` (macOS only, off
by default) the format-independent Pulp libraries are linked once into
`libpulp-dev-shared-ui.<version>.dylib` in the build tree, and the VST3, CLAP,
AU and Standalone binaries link against it instead. Each module drops to about a
megabyte, its link edge runs only the linker, and its control-shipping scan and
build record move to the `all` build steps that already exist for them.

In an SDK project `pulp dev` and `pulp loop` turn it on (`--no-dev-shared`
keeps static links), `pulp build` turns it off again, and `pulp build
--dev-shared` keeps it on. A non-empty `PULP_DEV_SHARED_UI` environment value
overrides all three. The Pulp source checkout keeps static links unless asked,
because its own tests inspect example and fixture modules as they ship. Switching
costs a relink, not a recompile. A raw CMake build sets it directly:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DPULP_DEV_SHARED_UI=ON
```

It is a development-only link mode, by design:

- **It never ships, and shipping still works.** Each module loads Pulp from an
  absolute path inside this build tree, so it fails to load on any other machine
  or after the build directory moves. Normal and release builds (option off)
  sign, package, notarize and release exactly as before. Run against a
  dev-shared build:
  - `pulp ship package`, `release`, and `pulp ship sign` with a distribution
    identity (Developer ID) configure and build a statically linked sibling,
    `build-ship/`, from the dev build's cache with `PULP_DEV_SHARED_UI` and
    every option the release profile enforces (`PULP_DEV_BUILD`, tests,
    examples, ...) off, and ship from there; the dev build is left as it is.
    `notarize`, `share` and `check` read `build-ship/` once it exists.
    `--allow-dev-build` does not keep a dev-shared dir.
  - When a distribution step still meets dev-shared bits (a `sign --path` of a
    dev-shared bundle with a Developer ID, say), it stops and prints the one
    command that fixes it, for example
    `PULP_DEV_SHARED_UI=0 pulp build --all && pulp ship sign --identity "Developer ID Application: ..." --path ...`.
  - `pulp ship sign --identity -` (ad hoc) or an Apple Development identity
    signs the dev-shared bundles as they are, so a host on this machine can load
    them. That signature is for local loading only.
  - An artifact that is, or names, the shared runtime (a bundle copied out of a
    dev-shared tree, a hand-made `.pkg` input) is refused with the same command.
    `notarize` and `share` open a `.zip`, flat `.pkg` or `.dmg` built by another
    tool and scan what is inside; one that does not open is refused, with
    `--dry-run` too, so a placeholder file named `.dmg` stops a share plan. That
    includes an encrypted disk image or one with a licence agreement (SLA):
    the scan never answers a prompt, so it refuses them rather than waiting.
    A container whose declared size would not fit on the temp volume is
    refused before it is extracted.
    `tools/scripts/build_combined_installer.sh` refuses such inputs before any
    signing tool runs.
- **What stays static.** The format adapters (`libpulp-format*`,
  `libpulp-standalone*`) call hooks the plug-in defines, such as
  `make_plug_view` and the processor factory, so they stay in each module with
  the VST3 SDK and AudioUnitSDK. The per-binary Objective-C view cluster still
  compiles into each module with its suffixed class names.
- **What differs from a static build.** Every member of each Pulp library is in
  the dylib, so all of their static initializers run when it loads. The
  formats of one project share one copy of Pulp's globals when a host loads
  more than one of them. The dylib carries Pulp's and SDL's fixed-name
  Objective-C classes, so a host that is itself a Pulp app (such as `pulp audio
  render`) prints `Class ... is implemented in both` warnings, and two dev-shared
  projects loaded into one host each bring a copy. A sandboxed host may refuse
  to load code from outside the bundle; use `--no-dev-shared` there.
- **Where it applies.** Plug-ins with the default view stack. `NO_EDITOR`,
  `NATIVE_UI` and control-capable plug-ins keep their static link, as do AUv3,
  AAX and LV2. It needs macOS and a single-configuration Ninja or Unix
  Makefiles generator, because the link rewriting runs as the
  `<LANG>_LINKER_LAUNCHER` of each module
  (`tools/cmake/scripts/pulp_dev_shared_link.sh`). Anywhere else the configure
  warns, records the option as OFF, and links statically.

## Platform-Specific Notes

See [macOS](platform-macos.html), [Windows](platform-windows.html), [Linux](platform-linux.html).
