# iOS AUv3 Example — Pulp Sine Synth

Minimal AUv3 instrument for iOS + iPadOS. A single sine oscillator with a
frequency and level parameter plus a gate opened by MIDI note-on events.
The point of the example is end-to-end packaging (App Extension + host
container) rather than a musically useful synth.

**Workstream:** 05 — AUv3 & iOS mobile (slice 5.1)
**Tracks:** docs/guides/ios-auv3-guidance.md

## Build (iOS Simulator)

```bash
cmake -S . -B build-ios-sim -G Xcode \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT=iphonesimulator \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=16.4 \
  -DPULP_ENABLE_PULP_VELLUM=ON \
  -DPULP_VELLUM=pinned

xcodebuild -project build-ios-sim/Pulp.xcodeproj \
  -target PulpSineSynth_HostApp_Embed -configuration Debug \
  -sdk iphonesimulator -arch arm64 \
  IPHONEOS_DEPLOYMENT_TARGET=16.4 build
```

## Validate

`python3 tools/scripts/test_ios_auv3_vellum_simulator.py` installs the app in a
new simulator, drags a control in the editor and reads the parameter back. See
[the iOS product guide](../../docs/guides/ios-vellum-product.md).

## Structure

```
examples/ios-auv3-synth/
├── CMakeLists.txt          # pulp_add_ios_auv3() wiring
├── README.md               # this file
└── src/
    ├── sine_synth.cpp
    └── sine_synth.hpp
```

The Info.plist and entitlements come from `templates/ios-auv3/`.

## Runtime Permissions

Plugins that add mic input, Bluetooth MIDI, or notifications should use the
cross-platform `pulp::platform::Permissions` API — identical source on iOS,
Android, and desktop:

```cpp
#include <pulp/platform/permissions.hpp>

using namespace pulp::platform;

request(Permission::Microphone, [](PermissionState s) {
    // iOS delivers this on the main thread; safe to touch UIKit.
    if (s == PermissionState::Granted) {
        start_recording();
    }
});
```

On iOS the backend maps onto `AVAudioSession.requestRecordPermission`,
`AVCaptureDevice.requestAccessForMediaType:`, `CBManager.authorization`,
and `UNUserNotificationCenter.requestAuthorizationWithOptions:`. Tests can
redirect the whole surface with `PermissionsOverride` — no real prompt.

## Notes

- With `-DPULP_ENABLE_PULP_VELLUM=ON` the editor is Vellum's, which needs a Vellum
  SDK with the iOS device or simulator slice. Without it the editor is Pulp's own.
- No presets ship with this minimal example.
