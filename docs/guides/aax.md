# AAX Setup

AAX is an optional plugin format for Pro Tools. Pulp supports AAX Native targets on macOS and Windows when you provide the Avid AAX SDK locally. The SDK is not bundled — your local AAX toolchain stays outside the repo.

## First build

1. Run `pulp doctor` from the plugin workspace. If it finds the SDK and validator,
   reuse those installations. Otherwise follow [What To Download](#what-to-download)
   and set the two paths below. Existing out-of-tree SDK copies can be reused
   across projects on the machine.
2. For a new project, run `pulp create` with the SDK installed so it scaffolds the
   AAX target. For an existing plugin, add the AAX entry, format and identifiers
   listed in [Build Workflow](#build-workflow). AAX works with the installed Pulp
   SDK or a source checkout. Only the Avid SDK needs to come from the developer.
3. Build the AAX target and run `pulp validate`. Use the host parameter strip for a
   first audio test. A product that needs custom file pickers or graphics should
   verify its editor separately in Pro Tools.
4. For a distributable macOS bundle, Apple-sign the AAX bundle and verify it with
   Apple tooling. PACE Fusion copy protection is optional. If Fusion tooling,
   wrap configuration, customer authorization, and iLok/keychain state are
   configured, wrap the bundle and verify it with `wraptool` before packaging.
   If they are absent, continue with the Apple-signed AAX and pass
   `--allow-unverified-aax-wrap` to the combined installer. Missing Fusion setup
   must not block a product that chooses to distribute an ordinary AAX bundle.

## Platform Scope

- Supported: macOS and Windows
- Unsupported: Linux and Ubuntu
- Current target: AAX Native only
- Out of scope: DSP, AudioSuite, redistributing any Avid or PACE assets

If you request `AAX` in `FORMATS` on Linux or Ubuntu, CMake now fails with a
direct error instead of silently ignoring it.

## What To Download

Sign in at <https://developer.avid.com/aax/> and download:

- `AAX SDK`
- `DigiShell and AAX Validator` for your platform

For Pro Tools testing and release signing, use the same Avid developer page to
find Pro Tools Developer, the developer iLok authorization request, and the AAX
PACE signing tools application. Use [PACE’s iLok License Manager](https://www.ilok.com/#!license-manager)
to manage the iLok license. Agents can check paths, configure projects and run
validation. Complete any Avid/PACE sign-in, agreement, or iLok activation in the
developer’s own account before continuing. Keep the SDK, signing configuration,
and credentials outside source control.

Optional:

- `AAX Plug-In Page Table Editor` if you need page-table/control-surface mapping later

Not needed for normal Pulp integration and should stay out of this repo:

- `AAX Developer Tools` beta bundles
- Pro Tools installers
- HD Driver
- Avid Cloud Client Services

Those extra packages may be useful for deeper host-specific workflows later, but
they are not required for the initial AAX integration, build, or
validator loop.

## Suggested Install Locations

Use a stable user-local path so the CLI can auto-discover the tools:

macOS / Linux-style home paths:

```text
~/SDKs/avid/aax-sdk/current
~/SDKs/avid/aax-validator/current
```

Windows:

```text
%USERPROFILE%\SDKs\avid\aax-sdk\current
%USERPROFILE%\SDKs\avid\aax-validator\current
```

Environment variables override auto-discovery:

```bash
export PULP_AAX_SDK_DIR=~/SDKs/avid/aax-sdk/current
export PULP_AAX_VALIDATOR_DIR=~/SDKs/avid/aax-validator/current
```

On Windows:

```powershell
$env:PULP_AAX_SDK_DIR="$env:USERPROFILE\SDKs\avid\aax-sdk\current"
$env:PULP_AAX_VALIDATOR_DIR="$env:USERPROFILE\SDKs\avid\aax-validator\current"
```

`PULP_AAX_SDK_DIR` should point at the unpacked SDK root containing
`Interfaces/AAX.h`.

`PULP_AAX_VALIDATOR_DIR` should point at the extracted validator root containing
`CommandLineTools/`.

### Worked example — watch the extra nested folder

The Avid downloads unzip to a *versioned* directory, so it is easy to end up one
level too deep. `current/` must **be** the root, not contain a wrapper folder.

Concretely, with `AAX SDK 2.10.0` and
`DigiShell and AAX Validator 24.6 Arm (Mac)`, the archives expand to:

```text
aax-sdk-2-10-0/                                  ← SDK root (has Interfaces/, Libs/)
aax-validator-dsh-2024-6-0-…-mac-arm64/          ← validator root (has CommandLineTools/, Frameworks/)
```

Make `current/` point at those roots directly — move the contents up, or use a
versioned dir plus a `current` symlink:

```bash
mkdir -p ~/SDKs/avid/aax-sdk ~/SDKs/avid/aax-validator

# Option A — move the unpacked root into place as `current`
mv ~/Downloads/aax-sdk-2-10-0                      ~/SDKs/avid/aax-sdk/current
mv ~/Downloads/aax-validator-dsh-2024-6-0-*-arm64  ~/SDKs/avid/aax-validator/current

# Option B — keep the version and symlink (lets you swap versions later)
mv ~/Downloads/aax-sdk-2-10-0 ~/SDKs/avid/aax-sdk/2.10.0
ln -s 2.10.0 ~/SDKs/avid/aax-sdk/current
```

Verify the layout — both of these must exist (not one folder deeper):

```bash
ls ~/SDKs/avid/aax-sdk/current/Interfaces/AAX.h          # SDK root OK
ls ~/SDKs/avid/aax-validator/current/CommandLineTools    # validator root OK
```

`pulp doctor` confirms discovery once the paths are right:

```text
✓ AAX SDK (optional) — /Users/you/SDKs/avid/aax-sdk/current
✓ AAX validator (optional) — /Users/you/SDKs/avid/aax-validator/current
```

## Build Workflow

Keep AAX off by default. Enable it only when you actually want to build `.aaxplugin`
targets:

```bash
cmake -S . -B build \
  -DPULP_ENABLE_AAX=ON \
  -DPULP_AAX_SDK_DIR=$HOME/SDKs/avid/aax-sdk/current
cmake --build build --target MyPlugin_AAX
```

In a Pulp source checkout, run the build through `tools/ci/governed-build.sh`.

Projects that want AAX must include `AAX` in `FORMATS` and provide:

- `MANUFACTURER_CODE`
- `AAX_PRODUCT_CODE`
- `AAX_NATIVE_CODE`
- `aax_entry.cpp`

If the SDK is missing, `pulp status` and `pulp doctor` point you back to the
Avid download page instead of guessing. `pulp create` follows the same optional
boundary: default macOS/Windows plugin scaffolds include `AAX` and
`aax_entry.cpp` only when an AAX SDK is configured via `PULP_AAX_SDK_DIR` or
auto-discovered in a standard user-local SDK path; otherwise the generated
project omits AAX and can opt in later.

## Choosing The Editor

Pro Tools decides what UI to draw from what the plugin registers. Register no
editor and the host builds its own parameter strip from the plugin's parameters;
register one and the host instantiates the plugin's `create_view()` UI instead.
The entry-point macro in `aax_entry.cpp` picks between the two:

```cpp
// The host's auto-generated parameter strip. This is the default.
PULP_AAX_PLUGIN(my_namespace::create_my_processor)

// Pulp's custom editor.
PULP_AAX_PLUGIN_WITH_GUI(my_namespace::create_my_processor)
```

On macOS, `pulp create` registers the custom AAX editor for projects
generated with Vellum. Projects that use the host's parameter strip use
`PULP_AAX_PLUGIN`. Existing projects choose their editor in `aax_entry.cpp`.
Open the signed build in Pro Tools before shipping and check that the custom
editor opens, responds to controls, and reopens after session recall.

Generated effects and gain plug-ins advertise stereo-to-stereo and
mono-to-mono inserts in `supported_bus_layouts`. For an effect designed for
one layout, declare only that layout. For a released plug-in, keep the
existing layouts in their original order and append new ones. Layout order
determines AAX component IDs used by saved sessions.

A processor that supplies `Processor::editor_factory()` can use that editor
through the custom AAX GUI on macOS. The contract editor follows the host
container's size from the AAX timer. Windows currently keeps the legacy
`create_view()` path because its AAX container-size reader is not implemented;
the factory editor is neither created nor used to answer size queries there.
A factory-only editor therefore needs another format on Windows. AAX control
highlight forwarding to contract editors remains unimplemented.

## Saved State

Pro Tools saves parameters in the AAX controls chunk. When a processor returns
bytes from `serialize_plugin_state()`, the adapter adds a second chunk holding
those bytes and hands them back through `deserialize_plugin_state()` on reopen.
Parameters come only from the controls chunk: values a restore writes to the
store are replaced with the saved ones. Audio passes through unprocessed for
any block that lands while a restore is running.

- A processor with no state of its own keeps the single controls chunk.
- Sessions saved before the state chunk existed load unchanged, and the
  processor keeps its current state.
- A state chunk appears once the processor has produced a non-empty payload. A
  processor that starts empty writes no chunk until then, so loading such a
  save does not clear state already in the plug-in.
- A change to processor state alone does not light Compare; the SDK's change
  count follows parameters and chunk loads.

## Validation Workflow

When DigiShell + AAX Validator are installed:

```bash
pulp validate
pulp validate --all
```

Behavior:

- `pulp validate` runs a faster describe-validation probe for each built `.aaxplugin`
- `pulp validate --all` runs the broader AAX validator suite
- Run one full AAX validator suite at a time; DigiShell may reuse a local port and collide with parallel runs
- If the validator is missing, the CLI reports `SKIPPED` and prints the Avid
  download guidance

On macOS, you may need to remove quarantine attributes from the extracted
validator tools if the shell refuses to execute them.

Some Avid tooling may depend on your local Avid/PACE/iLok setup. Start with the
SDK plus DigiShell/AAX Validator first, and add more tooling only when your
workflow actually needs it.

## Rules

- Never commit the AAX SDK, DigiShell, validator binaries, Avid examples, or generated vendor files into this repo
- Never unpack the AAX SDK inside the Pulp source tree
- Never copy implementation text from Avid sample code into Pulp
- Keep all vendor assets developer-supplied and out-of-tree
- Treat local AAX tools as optional extensions, not bundled dependencies

The repo audit tooling is designed to help maintainers catch this:

- `python3 tools/deps/audit.py --strict`

## CLI Behavior

Pulp now handles AAX as a first-class optional format:

- `pulp status` reports detected AAX SDKs on macOS/Windows and explicit unsupported status on Linux/Ubuntu
- `pulp doctor` reports optional AAX SDK and validator discovery on macOS/Windows
- `pulp create` scaffolds `aax_entry.cpp` on macOS/Windows only when the
  optional AAX SDK is configured or auto-discovered; otherwise the default
  project omits AAX and builds the other supported formats
- `pulp validate` uses the validator when present and explains what to install when it is not

That keeps the day-to-day developer UX clear without bundling any Avid code.

## Signing, copy protection, and packaging

AAX signing and product copy protection are separate concerns.

- An unsigned AAX can be used with an Avid developer build of Pro Tools.
- A normal public Pro Tools installation requires the AAX bundle to carry PACE's AAX code signature.
- A product does not need to add iLok authorization or copy-protection behavior just because it ships an AAX plug-in.
- A product that does use copy protection has an additional licensing and activation workflow. Pulp does not require that workflow for AAX builds.

Pulp builds and validates the AAX bundle locally. The release package accepts a
PACE-signed AAX bundle through the `aax` plug-in input. Preserve the bundle's
signature during packaging. Running outer `codesign --force` after PACE signs
the bundle can invalidate the PACE seal.

For an AAX plug-in whose users need no product activation:

1. Build with the Avid SDK and run DigiShell/AAX Validator.
2. Use PACE's `wraptool sign` operation to sign the final bundle. Verify it with
   `wraptool verify` and Apple's strict signature check.
3. Pass that signed bundle to the installer recipe for packaging and Apple
   notarization, then test the installed bundle in retail Pro Tools.

If `wraptool` reports a missing PACE entitlement, that is a signing-tool access issue. It does not mean the product needs iLok copy protection. Request AAX code-signing-tool access from Avid Developer Support and describe the exact `wraptool` error. Do not request a commercial PACE product or add an iLok authorization flow unless the product independently requires copy protection.
