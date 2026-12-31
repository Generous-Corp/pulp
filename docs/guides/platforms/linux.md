# Linux Platform Guide

Linux is Pulp's third supported platform. This guide covers dependencies, building, audio/MIDI setup, packaging, and deployment.

## Requirements

- x86_64: Ubuntu 22.04 or newer with GCC 13's C++ library / Fedora 38+ / Arch
- aarch64: Ubuntu 24.04 or newer, or another distribution with glibc 2.39
- GCC 13+, or Clang 15+ with the C++ library of GCC 13 (Pulp uses `<format>`)
- CMake 3.24+
- ALSA development libraries

The released `pulp-cpp`, `pulp-mcp` and `pulp-import-design` need the C++ library
of GCC 13 (`GLIBCXX_3.4.32`). Ubuntu 24.04 has it. A plain Ubuntu 22.04 does not:
add the toolchain PPA and install GCC 13, which brings the library along:

```bash
sudo add-apt-repository ppa:ubuntu-toolchain-r/test
sudo apt-get update
sudo apt-get install gcc-13 g++-13
```

The `pulp` command itself needs glibc 2.34 on x86_64 and 2.39 on aarch64.

The pinned m161 V8 provider has different portability evidence by architecture:
`linux-x64` is measured at GLIBC 2.34, while `linux-arm64` V8 is measured at
GLIBC 2.39 / GLIBCXX 3.4.32 and the combined Skia/Dawn/V8 ARM64 floor is still
unknown. ARM64 packaging must measure the final binary; do not apply the x64
`--max 2.34` check or claim an Ubuntu 22.04 floor.

## Dependencies

### Ubuntu / Debian

```bash
sudo apt-get install build-essential cmake git libasound2-dev libx11-dev libfontconfig-dev
```

X11 and fontconfig are for plug-ins with an editor. JACK is optional: Pulp loads
it at run time where it is installed, and a build needs nothing for it.
`pulp doctor` checks for all of these. They are enough to build against the SDK;
building Pulp itself needs more (see [Building from source](../build.md)).

A plug-in with an editor is linked against Skia, which calls fontconfig for
font lookup. A plug-in built with `pulp_add_plugin()`, or by linking
the installed SDK's `Pulp::view` / `Pulp::canvas`, then records `libfontconfig`
as a needed library, so it loads in a host that has not loaded fontconfig
itself. End users need the runtime package (`libfontconfig1`), which every
desktop install already carries. A plug-in without an editor links no Skia and
has no such dependency. If configure cannot find the library it warns and leaves
the link unchanged. To check a built module, run `ldd -r` on it: the output must
list `libfontconfig` and no `undefined symbol` lines.

### Fedora / RHEL

```bash
sudo dnf install gcc-c++ cmake git alsa-lib-devel libX11-devel fontconfig-devel
```

### Arch

```bash
sudo pacman -S base-devel cmake git alsa-lib libx11 fontconfig
```

### Display

A standalone app whose editor comes from a UI package opens an X11 window. On a
Wayland desktop it needs XWayland, which most distributions install by default;
without it the app logs an error that names XWayland and opens no window.
Native Wayland support is tracked in
[issue 14115](https://github.com/Generous-Corp/pulp/issues/14115).

## External SDKs

```bash
# VST3 SDK (MIT) — cloned at configure time
git clone --depth 1 --recursive --branch v3.8.1_build_84 https://github.com/steinbergmedia/vst3sdk.git external/vst3sdk
cd external/vst3sdk && git submodule update --init --recursive --depth 1

# CLAP (MIT) — fetched automatically via CMake FetchContent
# No AudioUnit SDK needed on Linux
```

## Building

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
```

### Ninja (faster builds)

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## Audio I/O (ALSA)

Pulp uses ALSA (Advanced Linux Sound Architecture) for audio on Linux. The implementation uses blocking `snd_pcm_writei` with a dedicated render thread.

### How It Works

- **Interleaved float32**: ALSA receives interleaved samples; Pulp deinterleaves for its callback
- **Double-buffered**: period size = requested buffer size, buffer = 2 periods
- **Blocking write**: the render thread blocks on `snd_pcm_writei`, which naturally paces output
- **Underrun recovery**: automatic recovery via `snd_pcm_recover` on EPIPE

### PulseAudio / PipeWire Compatibility

ALSA's "default" device routes through PulseAudio or PipeWire when available. No additional configuration is needed — Pulp's ALSA backend works transparently with both.

### Device Enumeration

```cpp
auto system = pulp::audio::create_audio_system();
auto devices = system->enumerate_devices();
// Includes "default" (PulseAudio/PipeWire) + hardware devices (hw:0, hw:1, ...)
```

Each device's `sample_rates`, `buffer_sizes` and channel counts are read from the
driver. Sample rates are the standard rates the driver confirms; buffer sizes are
the powers of two inside the driver's period range that still fit two periods in
its largest buffer. A device that is busy or cannot be opened for probing reports
a conservative default list instead.

### Route timing

`pulp::audio::query_audio_io_timing()` reports Linux route timing only while
the selected backend has an authoritative live route:

- ALSA uses `snd_pcm_delay()` for the live capture ADC-to-read or playback
  write-to-DAC delay and configures monotonic PCM timestamps. Because that live
  delay can fall below one period as the application consumes or supplies
  frames, the report conservatively floors the complete path at one I/O period
  before splitting it into residual latency plus that period.
- JACK reports only connected ports after the server invokes its latency
  callback. It uses each direction's maximum total latency, again represented
  as residual latency plus one JACK period. An unconnected direction remains
  absent instead of appearing as a zero-latency route.

Reports carry a nonzero process-local route token and calibration generation.
Closing or losing the ALSA route or JACK server invalidates the report; reopening
creates a new token. Call the query from a control thread, never from the audio
callback. `std::nullopt` means timing is unavailable or no longer authoritative,
not that the route has zero latency.

### Low-Latency Setup

For professional audio with low latency:

1. Install JACK: `sudo apt-get install jackd2`
2. Configure real-time privileges: add your user to the `audio` group
3. Use a low-latency kernel: `sudo apt-get install linux-lowlatency`

## MIDI I/O (ALSA Raw MIDI)

Pulp uses ALSA's raw MIDI interface (`snd_rawmidi_*`) for MIDI on Linux.

### Device Enumeration

```cpp
auto system = pulp::midi::create_midi_system();
auto inputs = system->enumerate_inputs();   // Hardware MIDI inputs
auto outputs = system->enumerate_outputs();  // Hardware MIDI outputs
```

### Virtual MIDI Ports

ALSA supports virtual MIDI ports for inter-application MIDI routing. Open with port ID "virtual" to create a virtual port.

## GPU Rendering (Vulkan)

Dawn (Pulp's WebGPU implementation) supports Vulkan natively on Linux. When GPU rendering is enabled (`PULP_ENABLE_GPU=ON`), the Skia Graphite backend renders via Vulkan through Dawn.

### Vulkan Setup

```bash
# Ubuntu
sudo apt-get install libvulkan-dev vulkan-tools mesa-vulkan-drivers

# Verify
vulkaninfo --summary
```

Note: GPU rendering in QEMU/KVM virtual machines may be limited. If Vulkan is unavailable, Dawn will report an error at surface creation time. This does not affect audio processing.

## Plugin Formats

### VST3

VST3 plugins are built as `.so` shared libraries. Install locations:

- **System-wide**: `/usr/lib/vst3/` or `/usr/local/lib/vst3/`
- **Per-user**: `~/.vst3/`

### CLAP

CLAP plugins are built as `.so` files. Install locations:

- **System-wide**: `/usr/lib/clap/` or `/usr/local/lib/clap/`
- **Per-user**: `~/.clap/`

### LV2

LV2 plugins are built as `.lv2/` bundles when the LV2 headers are available
at configure time. Install locations:

- **System-wide**: `/usr/lib/lv2/`
- **Per-user**: `~/.lv2/`

### No AU on Linux

Audio Units are macOS/iOS only. Linux builds produce VST3, CLAP, and LV2
formats when their SDK/header dependencies are enabled.

## Packaging

### Linux Packages

After `pulp build`, `pulp ship package --version <version>` packages the built
VST3, CLAP, and LV2 bundles from `build/{VST3,CLAP,LV2}` as a `.deb` in
`artifacts/` using `dpkg-deb`. If `dpkg-deb` is not available, the command
falls back to a `.tar.gz` archive of the available plugin format directories
and prints the reason.

The package name is the product name in lower case, with `-` for spaces and
other characters Debian does not allow: "Space Echo" becomes `space-echo`. The
package depends on whatever its binaries link, read with `dpkg-shlibdeps`, so
install `dpkg-dev` on the build machine; without it the package lists no
dependencies and the command warns. Those dependencies ask for at least the
library versions of the build machine, so build on the oldest distribution you
support.

If no VST3, CLAP, or LV2 bundles are present, the Linux package path fails
instead of creating an empty artifact summary.

### AppImage

Standalone Linux apps can be wrapped as AppImage bundles by passing the built
executable explicitly:

```bash
pulp ship package --version 1.0.0 --format appimage \
  --binary build/examples/myapp/MyApp_Standalone
```

The AppImage path requires `appimagetool` on `PATH`. It packages standalone
executables only; plugins ship through the `.deb` or `.tar.gz` package path.

## CI/CD (GitHub Actions)

The build workflow includes a Linux matrix entry:

```yaml
- os: ubuntu-latest
  name: Linux (x64)
```

Linux CI:
- Installs `libasound2-dev`
- Clones VST3 SDK
- Configures with CMake (GCC)
- Builds in Release mode
- Runs cross-platform unit tests
- Uploads VST3 and CLAP `.so` artifacts

## Troubleshooting

### "ALSA: could not open device"

Check that ALSA is working:
```bash
aplay -l   # List playback devices
speaker-test -t sine -f 440   # Test audio output
```

If using PipeWire, ensure the ALSA compatibility layer is installed:
```bash
sudo apt-get install pipewire-alsa
```

### No MIDI devices

Ensure MIDI hardware is connected and ALSA sees it:
```bash
amidi -l   # List raw MIDI devices
aconnect -l   # List MIDI connections
```

### Build fails: "ALSA not found"

Install the ALSA development package:
```bash
sudo apt-get install libasound2-dev   # Ubuntu/Debian
sudo dnf install alsa-lib-devel       # Fedora
```

### Vulkan not available in VM

GPU rendering requires real Vulkan hardware support. In QEMU/KVM VMs without GPU passthrough, Vulkan may not be available. This is expected — audio plugins work without GPU rendering.
