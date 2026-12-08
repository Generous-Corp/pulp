# Vellum release cutover checklist for Windows and Linux

Complete these checks for `windows-x64`, `windows-arm64`, `linux-x64`, and
`linux-arm64` before adding the corresponding platform to
`ui_from_vellum_platforms`. The list currently contains only `darwin-arm64`.
Use [the release workflow](../../.github/workflows/release-cli.yml) and
[the release pipeline guide](release-pipeline.md) for the build and publication
steps.

## Source selection and SDK staging

- [ ] **Resolve the Vellum SDK for the exact platform.** The release build
  matrix currently gives Windows and Linux an OFF policy. The workflow checks
  that policy against the source matrix. The configure and bundling helpers
  also need a platform-specific Vellum URL, archive digest, and manifest
  digest. The current [bundler](../../tools/scripts/bundle_vellum_sdk.py)
  accepts only `darwin-arm64`. Exercise the flipped leg with a missing or
  invalid lock entry and require a configure failure.
- [ ] **Make the SDK configure, install, and staging checks agree.** Linux
  uses a separate `build-sdk/` configure with WebView enabled. Windows
  installs from the CLI's `build/` tree and its archive step still requires
  `pulp-view.lib`, `pulp-view-core.lib`, and legacy WebView symbols.
  Decide explicitly whether Windows shares the CLI and SDK mode or needs a
  separate configure. For each Vellum SDK, check the cache and installed
  `PulpConfig.cmake`, run the full
  [pinned staging check](../../tools/scripts/check_vellum_sdk_staging.py)
  against the downloaded archive, and replace the legacy archive and symbol
  assertions with Vellum-mode checks. Prove the installed SDK resolves
  `find_package(Pulp)` and `find_package(Vellum)` from its own prefix.
- [ ] **Inventory the actual dependency closure.** Record the files and
  architectures required by the SDK's exported targets and by each CLI
  executable or delegate. A CLI built with Pulp UI can have a different
  closure from its Vellum SDK. Include redistributable transitive libraries
  and required resources. Check that the intended GPU-audio provider still
  dispatches on the released build, and preserve the wgpu-native runtime
  wherever the build uses it.

## Windows x64 and arm64

- [ ] **Check PE dependencies and CRT compatibility.** Use `dumpbin /DEPENDENTS`
  and `dumpbin /HEADERS` (or equivalent) on staged executables and DLLs.
  Check delay-loaded and explicitly loaded DLLs by running the corresponding
  features. Build and link SDK consumers in Release and Debug on the release
  runner image and check MSVC toolset, CRT and architecture compatibility.
  Run the native arm64 smoke and the x64 plug-in in an x64 DAW under emulation
  on arm64.
- [ ] **Stage DLLs where the runtime loader will search.** The Windows CLI
  zip copies `wgpu_native.dll` beside its executables through
  [package_cli.py](../../tools/scripts/package_cli.py). It has no general
  Vellum DLL collection. Stage any required CLI DLLs beside the executables
  and verify that both [install.ps1](../../tools/install/install.ps1) and
  [the CLI updater](../../experimental/pulp-rs/src/install.rs) keep them
  through a clean install and upgrade. The updater has an explicit
  wgpu-native slot. For SDK-built plug-ins, prove DLL lookup inside the
  actual DAW and load two plug-ins with different Vellum versions in one
  process to catch basename collisions.
- [ ] **Verify signing policy on the staged bytes.** The Windows release
  leg currently has no Authenticode pass for CLI or SDK binaries. The
  project's [Windows signing helper](../../ship/platform/win/codesign_win.cpp)
  signs and verifies one named file. Inventory each additional DLL's
  signature with `signtool verify /pa` or `Get-AuthenticodeSignature`.
  If signing policy requires a DLL to be signed, sign and verify it before
  archive hashing and attestation. A DLL inside the verified Vellum tree
  must already carry any required signature in the upstream archive because
  re-signing it changes the pinned bytes. The NSIS installer stays unsigned.
- [ ] **Install, load, and uninstall the NSIS payload.** NSIS belongs to
  `pulp ship package`, separate from the CLI zip and SDK archive.
  [The generator](../../ship/platform/win/installer_win.cpp) recursively
  includes and removes directory bundles. For a single-file plug-in it
  copies and deletes only that file. Verify each DLL and Vellum resource
  lands at the expected path, load the installed formats, uninstall, and
  check that the product's files are gone and neighboring plug-ins remain.

## Linux x64 and arm64

- [ ] **Check the ELF dependency chain and loader paths.** The CLI packager
  stages `libwgpu_native.so` and rewrites the staged executables to
  `$ORIGIN` using `patchelf`. It has no general Vellum shared-library
  collection. If a CLI binary needs Vellum, stage its shared-library
  closure alongside it. Use `readelf -d` to verify each executable and
  shared object has a relocatable lookup path for its own direct
  dependencies. `DT_RUNPATH` on the executable does not cover indirect
  dependencies. Verify the SONAME filenames and links survive archive
  creation, extraction, install, and upgrade. Check the SDK's exported CMake
  paths and linked consumer separately. Keep the verified upstream SDK tree
  byte-for-byte, including its links, so fixes to that tree's ELF binaries
  belong upstream.
- [ ] **Run a clean-machine smoke on both architectures.** Check the CLI
  and SDK consumer against the release glibc floor. Start from a relocated
  archive and then install with [install.sh](../../tools/install/install.sh).
  Use neither the build tree nor a custom `LD_LIBRARY_PATH`. The existing
  installed rpath checker covers Mach-O, so add ELF coverage alongside the
  Linux launch test. Exercise the actual UI or delegate command and check
  which system libraries it loads, including any WebKitGTK dependency
  inherited from the legacy host. Test a missing shared object and a
  removed SONAME link as negative controls.

## Archive verification and release rehearsal

- [ ] **Declare platform-specific archive paths in the selected source
  matrix.** Use `platform_cli_members` and `platform_sdk_members` in
  [release_product_matrix.json](../../tools/scripts/release_product_matrix.json).
  Family entries such as `linux` are additive with architecture-specific
  entries such as `linux-arm64`. The
  [verifier](../../tools/scripts/release_artifact_contents.py) matches the
  CLI member set exactly and checks required SDK members. Add only files
  that the corresponding product actually ships. Use the pinned staging
  and installed-consumer checks to cover links, loader behavior, and the
  full Vellum tree. Exercise a successful artifact pair and repeat with
  a required file removed. Verify an older source matrix in a backfill so
  the current platform requirements do not leak into historical archives.
- [ ] **Restore the CLI's own mode record before relying on it.** As tracked
  in [issue 13504](https://github.com/Generous-Corp/pulp/issues/13504), the
  verifier can read `pulp-cli-ui-mode.json` but the packager does not produce
  it and the matrix has no `cli_ui_mode_floor`. Restore the producer using
  the CLI's build cache (`build/CMakeCache.txt`), and set the floor to the
  first release that ships it. Enable verification on each platform where
  it is packaged. The current verifier ties the requirement to the
  Darwin-only standalone host, so placement on Windows and Linux also
  needs the platform gate decoupled from that host. Test the Unix and
  Windows packagers, the pre-floor backfill, and artifacts whose CLI and SDK
  deliberately have opposite modes.
- [ ] **Rehearse before publishing.** Verify the staged SDK against its pin,
  inspect both archive inventories, and exercise clean installs and a native
  consumer on each flipped leg. Compare archive membership and resolved
  configure options for the other legs with their existing release
  contracts. Retain the build, verification, and GPU-audio dispatch results
  for each architecture.
