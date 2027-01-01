# Vellum release cutover checklist for Windows and Linux

Complete these checks for `windows-x64`, `windows-arm64`, `linux-x64`, and
`linux-arm64` before adding the corresponding platform to
`ui_from_vellum_platforms`. The list contains `darwin-arm64` and `darwin-x64`. Both macOS SDKs use the Vellum UI seam.
Use [the release workflow](../../.github/workflows/release-cli.yml) and
[the release pipeline guide](release-pipeline.md) for the build and publication
steps.

## Source selection and SDK staging

- [ ] **Resolve the Vellum SDK for the exact platform.** The release build
  matrix requires a recipe, a source-matrix entry, and a platform lock entry.
  Both Linux legs have the recipe and ship with Pulp UI. The shared recipe
  downloads the archive through the configure resolver and checks the installed
  tree against the same lock and archive. Policy fixtures cover a missing Linux
  pin. Rehearse the Linux configure with the real pins before cutover.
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

- [ ] **Check the ELF dependency chain and loader paths.** The Vellum SDK
  recipe checks each staged ELF for its architecture, direct dependencies,
  SONAME entries, relocatable loader paths, and glibc limit. It repeats
  the checks after extraction and links a headless consumer against the
  relocated SDK. Fixtures cover a missing shared object and a removed SONAME
  link. Run the [hosted trial](../../tools/scripts/trial_linux_vellum_sdk.sh)
  on both architectures to confirm the observed dependency inventory.
  The x64 SDK that `pulp.lock` pins needs glibc 2.38. The x64 leg builds with
  2.35, so the check refuses that SDK. An x64 SDK built on Ubuntu 22.04 needs 2.35
  and passes, so x64 waits for a Vellum release built there.
  Keep the verified upstream tree byte-for-byte. A CLI that needs Vellum
  shared libraries will need its own closure beside its executables.
- [ ] **Run a clean-machine smoke on both architectures.** Check the CLI
  and SDK consumer against the release glibc floor. Start from a relocated
  archive and then install with [install.sh](../../tools/install/install.sh).
  Use the relocated SDK and the normal loader search. Exercise the actual UI
  or delegate command and check which system libraries it loads, including
  any WebKitGTK dependency inherited from the legacy host. Repeat the ELF
  negative controls against the native archives.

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
  full Vellum tree. The matrix requires the Linux bridge archives only in
  Vellum mode. Confirm the inventory against the hosted artifacts.
  Exercise a successful artifact pair and repeat with
  a required file removed. Verify an older source matrix in a backfill so
  the current platform requirements do not leak into historical archives.
- [ ] **Rehearse the CLI's own mode record on every platform.** The packager
  produces `pulp-cli-ui-mode.json` from the CLI's build cache
  (`build/CMakeCache.txt`), and the matrix sets `cli_ui_mode_floor`. Both
  release workflows import that floor from the trusted default branch. What
  remains is to run the Unix and Windows packagers on each flipped leg,
  replay a pre-floor backfill, and package artifacts whose CLI and SDK
  deliberately have opposite modes.
- [ ] **Rehearse before publishing.** Verify the staged SDK against its pin,
  inspect both archive inventories, and exercise clean installs and a native
  consumer on each flipped leg. Compare archive membership and resolved
  configure options for the other legs with their existing release
  contracts. Retain the build, verification, and GPU-audio dispatch results
  for each architecture.

## Check for remaining UI consumers

Run the [UI inventory](../../tools/scripts/pulp_ui_deletion_inventory.py)
from a tracked checkout before proposing a removal.

```sh
python3 tools/scripts/core_ui_ownership.py --list
python3 tools/scripts/pulp_ui_deletion_inventory.py --summary
python3 tools/scripts/pulp_ui_deletion_inventory.py --check-canvas-removal
python3 tools/scripts/pulp_ui_deletion_inventory.py --check-view-removal
```

Pass a repository-relative view file or directory after `--check-view-removal`
to include callers in the rest of the view tree. The report separates
Pulp-owned files, including editor attachments, from removal candidates.
Retained files still count as callers. A local CMake source or quoted
include takes precedence over a matching filename elsewhere. If a private
include could name more than one file, resolve the entry in
`ambiguous_references` before removal.
Both checks reject platform dependencies, legacy release modes, and CMake
files the scanner could not read. They also reject workflow flags that
request the old UI or leave the choice to an unresolved variable. Both
verify the export receipt against its pinned digest. The canvas check
requires the exported 2D sources to be present and pinned and checks
ownership separately to catch tracked sources missing from the receipt.

Use `--census` to inspect callers across the UI, tools, build options and
renderer dependencies. Use `--check-zero` to require an empty census. These
checks read tracked sources. Verify generated consumers, installed packages
and native behavior separately.
