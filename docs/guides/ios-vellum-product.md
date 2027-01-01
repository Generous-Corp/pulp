# Start an iOS product with Pulp and Vellum

This recipe uses `examples/ios-auv3-synth` as a small AUv3 product. The
extension gets its editor from Vellum through the contract-editor package, and
the SwiftUI HostApp embeds the extension for Simulator or device testing.

## Prerequisites

- macOS with Xcode and the iOS Simulator SDK
- a checkout of Pulp
- the public Vellum mobile release in `pulp.lock`, including the selected iOS
  device or simulator archive

The resolver uses the lock when `PULP_VELLUM=pinned` is selected.

## Build for Simulator

From the Pulp checkout root:

```bash
PULP_VELLUM=pinned cmake -S . -B build-ios-sim -G Xcode \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT=iphonesimulator \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=16.4 \
  -DPULP_ENABLE_PULP_VELLUM=ON \
  -DPULP_BUILD_EXAMPLES=ON
xcodebuild -project build-ios-sim/Pulp.xcodeproj \
  -target PulpSineSynth_HostApp_Embed -configuration Release \
  -sdk iphonesimulator -arch arm64 \
  IPHONEOS_DEPLOYMENT_TARGET=16.4 build
```

The app is `build-ios-sim/AUv3/Release/PulpSineSynth.app`. Build the `_Embed`
target: the `PulpSineSynth_HostApp` target alone makes an app without the
extension in it. Keep the build directory outside `/tmp` so the Pulp cache and
worktree rules remain effective.

## Prove it in a simulator

```bash
python3 tools/scripts/test_ios_auv3_vellum_simulator.py
```

The script builds the app, creates a simulator, and runs a UI test
(`test/ios/auv3_vellum_ui`) that taps and drags in the extension's editor and
reads the changed parameter in the host app. It rotates the simulator, sends the
app to the background and opens it again. It then builds the
extension twice with a changed copy of the editor's view, so that the editor
stays blank or ignores touches, and requires the test to fail. Pictures and logs
are in `ios-auv3-proof/`; the script stops if that folder is already there. The `iOS AUv3 Vellum simulator proof`
workflow runs the same command.

For a device build, use `iphoneos` and a development team in the Xcode
configure, then install with `xcrun devicectl`.

## Current limits

The generated editor fills the area that the host gives it. An editor that
declares a maximum size or a fixed aspect keeps it, and the rest of the area
stays black.

Text fields cannot be typed into and VoiceOver is not available in a Vellum editor on iOS. Pulp's existing iOS plug-in editor has the same limits.
