# External audio sources in Pulp

**Status:** architecture and research plan  
**Baseline:** `origin/main` at `00f118664daf16cea5de53efcc744f5c98dcdad0`  
**Scope:** standalone applications that acquire audio from devices, the system audio engine, other applications, or a file, then feed that audio into Pulp processing.

## Ultra-short review

Pulp already has the real-time processing, device lifecycle, bounded ring buffers,
rolling capture, offline rendering, standalone host, GPU/offline workers, and an
optional ARA seam needed after acquisition. The missing layer is a capability-aware
**external source provider**. It should describe what a provider can do, expose a
timestamped stream into the existing processing path, and keep discovery,
permissions, routing, and lifecycle off the audio thread.

The first production slice should make user-installed virtual devices such as
BlackHole easy to discover and use through Pulp's existing device path. Native
process capture, PipeWire application streams, and hosted services can then plug in
as replaceable providers. Pulp should not reimplement every capture stack or promise
“capture any application”. It should provide the wiring, capability reporting,
real-time handoff, lifecycle, and diagnostics that let developers choose the best
available backend for each platform.

## Questions this plan must answer

1. Which existing Pulp contracts can carry an external stream without a second
   graph runtime or a second ring-buffer family?
2. On each target OS, can a provider discover and capture a selected application,
   several applications, the system mix, or only a physical endpoint?
3. What permissions, protected-content rules, driver requirements, and routing
   side effects apply to each capability?
4. What timestamp, clock-domain, drift, and discontinuity information reaches the
   processing graph?
5. Which provider implementations and third-party libraries are worth adopting,
   and which should remain behind Pulp-owned adapters?

## Audit of the current Pulp baseline

### Reusable contracts

| Area | Evidence in `origin/main` | Reuse | Gap for external sources |
| --- | --- | --- | --- |
| Physical I/O | `core/audio/include/pulp/audio/device.hpp` defines `AudioDevice`, `AudioSystem`, `DeviceInfo`, `DeviceConfig`, callback workgroups, XRUN counts, and hot-plug callbacks. | Keep the device callback and lifecycle model. | `DeviceInfo` describes endpoints, not application streams, process identity, permissions, or source capabilities. |
| RT transport | `core/audio/include/pulp/audio/audio_stream_handoff.hpp` builds on the bounded planar ring and resampler. `core/audio/include/pulp/audio/audio_tap.hpp` provides an analysis tap. | Use `AudioStreamHandoff` for provider-rate to host-rate delivery and use existing taps/rolling capture. | Add a bounded source-timestamp sidecar and discontinuity flags beside the handoff. Do not create a provider-specific FIFO. |
| Retrospective audio | `core/audio/include/pulp/audio/rolling_audio_capture_buffer.hpp` provides bounded rolling storage, snapshots, holds, and off-RT materialization. | Use for “last N seconds”, scrubbing, loops, and replay. | Define the source clock and behavior across discontinuities and source replacement. |
| Processing | `pulp::format::Processor` is the fixed-topology authoring model. `core/format/include/pulp/format/graph_runtime_executor.hpp` and the host graph APIs handle graph composition. | Present a captured source as a graph input or processor input. | Do not make each OS capture backend a graph node with its own scheduler. |
| Scheduling and safety | Processor callbacks, prepared resources, graph worker pools, and runtime queues establish no-allocation/no-blocking RT rules. | Keep acquisition, permission, and reconfiguration on control or worker threads. | Specify bounded queues, back-pressure, clock conversion, and source-switch handoff. |
| Offline and analysis | `core/format/include/pulp/format/offline_render_host.hpp`, audio analyzers, and GPU audio providers support non-RT work. | Reuse for export, analysis, AI, and batch processing. | Mark live versus offline provenance and prevent GPU readback from the callback. |
| Standalone | `core/format/include/pulp/format/standalone.hpp` and the standalone host/editor paths provide an application entry point and settings surface. | Add source selection, virtual-device setup, and permission UX there. | No general source catalog or provider permission model exists. |
| ARA | `PULP_ENABLE_ARA` and `core/format/include/pulp/format/ara.hpp` expose the optional ARA integration. | Consider a captured recording as an ARA audio source only after materialization. | ARA random access and document editing do not solve live capture and must remain separate. |
| GPU/SIMD | `core/gpu_audio` contains prepared CPU/GPU transports, SIMD kernels, spectral processing, and async worker paths. | Use for analysis or long-latency processing after a bounded handoff. | A GPU path is not a reason to move OS acquisition or tiny callback blocks to the GPU. |

### Architectural conclusion

Pulp has two useful time domains already. The device/processor callback domain is
bounded and real-time. The control, UI, and worker domains own discovery, permission,
provider setup, file I/O, graph replacement, analysis, and export. External capture
should connect those domains through one prepared stream contract carrying audio plus
source timestamps and discontinuity markers.

The BlackHole-first path needs two device roles when the application also renders to
speakers. The capture device callback pushes into a prepared `AudioStreamHandoff`,
and the output device callback pulls from it. A single-device standalone selection
cannot represent this route by itself. The first standalone seam therefore needs an
input-source override or a dual-device capture/output owner, with explicit clock
relation and feedback prevention.

`AudioIoTiming` remains a control-thread route snapshot. It does not replace per-block
source stamps. The plan should add a sidecar of source frame, host time, and flags
beside the handoff, plus a bounded queue-depth drift controller that can adjust the
existing resampler ratio. Format or sample-rate changes prepare a new handoff off the
audio thread and adopt it at a block boundary.

The drift controller remains engaged when nominal sample rates match. Independent
capture and output devices can still run at different clock rates, so an equal-rate
configuration must retain a resampling path or equivalent ratio-control stage.
Matching rates describe format compatibility, not shared clocks.

## Product and graph integration

The first product should be a standalone macOS application that can guide a user to
an available system or virtual source, show its permissions and health, and route its
audio into an ordinary Pulp processor. The same source contract should compile and
run on Windows and Linux providers as they become available. Mobile and web adapters
can share the contract while retaining their own permission and picker flows.

Source selection, provider health, permission state, latency, clock status, and
fallback actions belong in the application's unified controls surface. The concrete
seam is `AudioDeviceManager` selection plus `StandaloneSettingsModel` and its settings
panel, extended with a real input-device picker. These controls should expose
provider capabilities and diagnostics through the existing host/control model. A
provider may still require native permission UI or a platform setup assistant.

The processing-model rule remains simple. A fixed source-to-processor path is a
`Processor` concern. A user-editable multi-source mixer or routing surface may use
`SignalGraph`, with each external source represented as an input boundary whose
provider lifecycle remains outside the graph executor. Graph edits must be prepared
off the audio thread and adopted at a block boundary.

## Integration posture

Pulp should follow the best practices of popular DSP frameworks without making any
of them a required implementation dependency. A provider adapter translates one
backend's callback, stream, node, or SDK object into Pulp's stable source contract.
The processor and application code never names Core Audio, WASAPI, PipeWire,
BlackHole, JUCE, iPlug2, or a hosted recording SDK.

The adapter boundary should support four delivery classes:

- local real-time device or native callback
- asynchronous local capture callback
- worker-thread or chunked recording stream
- completed file or remote/service result

Each adapter declares its actual format, clock, latency, permissions, and lifecycle
events. A provider conformance suite exercises source-switch, underrun, timestamp,
restart, and shutdown cases for every adapter. This makes a backend easy to replace
without changing the processor, graph, or standalone application.

## Best-in-class patterns to borrow

| Framework or API | Pattern worth borrowing | Boundary for Pulp |
| --- | --- | --- |
| JUCE `AudioDeviceManager` / `AudioSource` | One device manager owns device selection and restart. An `AudioSource` supplies blocks to an `AudioSourcePlayer`. | Pulp already has the device manager and processor contracts. Borrow the source lifecycle shape, not JUCE types. [JUCE AudioDeviceManager](https://docs.juce.com/master/classjuce_1_1AudioDeviceManager.html) |
| PortAudio | Small cross-platform stream API with explicit device, format, callback, and stream-state errors. MIT. | Useful comparison for a minimal backend seam. It does not provide application-specific capture. [PortAudio](https://www.portaudio.com/docs/) |
| RtAudio | Thin native-backend abstraction with explicit stream parameters and callback ownership. MIT. | Useful for backend adapter structure. Pulp should retain richer timestamps and capability diagnostics. [RtAudio](https://github.com/thestk/rtaudio) |
| miniaudio | Single-library device/context model, callbacks, conversion, and simple deployment. Public domain or MIT-0. | A practical fallback for physical I/O in small products, but it cannot replace OS application-capture APIs. [miniaudio](https://miniaud.io/) |
| PipeWire | First-class graph objects, metadata, links, permissions, and portal integration. MIT/LGPL components. | The Linux provider should map nodes and links into Pulp source descriptors rather than emulate a device list. [PipeWire](https://docs.pipewire.org/) |
| GStreamer | Negotiated media pipeline, clocking, format conversion, and broad source/sink plugins. LGPL. | Consider for media/file/network ingestion when its pipeline lifecycle is desired. Keep it optional and behind an adapter. [GStreamer](https://gstreamer.freedesktop.org/documentation/) |
| Tracktion Engine | Product-level separation of engine, edit model, device manager, and graph-like processing. GPL/commercial licensing. | Architectural reference only unless licensing is separately approved. [Tracktion Engine](https://github.com/Tracktion/tracktion_engine) |
| Web Audio | Explicit `AudioNode` graph and `AudioWorklet` real-time boundary. | Reference for graph-facing API and worklet safety. Browser capture remains permission- and browser-policy-bound. [Web Audio API](https://www.w3.org/TR/webaudio/) |
| BlackHole | A macOS virtual Core Audio device that routes application output into an input device with configurable channels and sample rates. | Treat it as an installed `AudioDevice`, not a library to embed. Pulp can make selection and Multi-Output setup easy. Its current source is GPLv3 and its official binaries/installers are separately copyrighted, so it cannot be bundled into Pulp's MIT artifacts. [BlackHole](https://github.com/existentialaudio/blackhole) |
| Recall.ai Desktop Recording SDK | A hosted/commercial desktop recording integration for meeting audio, video, transcripts, speaker labels, and lifecycle concerns. | Keep it as an optional application adapter. Verify whether its public surface provides raw PCM and live timing strong enough for `Processor` input. Otherwise classify it as a recording/transcript provider. [Recall.ai Desktop Recording SDK](https://www.recall.ai/product/desktop-recording-sdk) |

The common design is a stable stream or source interface with backend-specific
enumeration and errors. None of these frameworks can make an OS expose protected or
unpublished application audio, so Pulp should make capability discovery a first-class
part of the API. Pulp's contribution is the compatibility layer and wiring rather
than another device or capture implementation.

## Platform capability matrix

This is a research matrix, not a claim that every cell has been verified on the
current host. “Probe” means the implementation must record an OS version, permission
state, application, source identity, timestamps, and result.

| Platform | Candidate mechanism | Per-application capture | System mix | Multiple sources | Mute/redirect original | Driver/elevation | Main constraints |
| --- | --- | --- | --- | --- | --- | --- | --- |
| macOS | Core Audio Process Tap, ScreenCaptureKit audio, aggregate/virtual devices, Core Audio devices | Process Tap is the primary candidate on macOS 14.2 and later. ScreenCaptureKit is a permissioned capture path on macOS 13 and later. Probe Spotify, browsers, and native players separately. | ScreenCaptureKit and virtual/aggregate routes can provide system-oriented paths with different semantics. | Potentially, subject to tap/filter and resource limits. | Process taps expose mute behavior, but exact playback and feedback semantics require measurement. | Prefer user permission and built-in APIs. Avoid third-party kernel/system extensions in the first slice. | Screen Recording versus system-audio-recording permission, protected content, app opt-outs, OS-version differences, clock drift. [Process taps](https://developer.apple.com/documentation/coreaudio/creating-a-process-tap), [ScreenCaptureKit](https://developer.apple.com/documentation/screencapturekit) |
| Windows | WASAPI loopback and process loopback via `ActivateAudioInterfaceAsync` | Process loopback is available on Windows builds that support the application-loopback API, with Windows 11-era build requirements. Probe render, console, and communications sessions. | Standard WASAPI loopback captures an endpoint mix. | Process loopback and multiple clients require explicit mix/sync tests. | Do not promise muting or replacement without a separate render-routing design. | No kernel driver for the supported loopback APIs. | Protected content, session policy, endpoint format, version support, and loopback latency. [WASAPI loopback](https://learn.microsoft.com/windows/win32/coreaudio/loopback-recording), [Application loopback](https://github.com/microsoft/windows-classic-samples/tree/main/Samples/ApplicationLoopback) |
| Linux | PipeWire nodes/links, portal, PulseAudio monitor, JACK | PipeWire can expose application streams when the session manager and permissions allow it. | Monitor nodes and links can provide a mix. | A graph-native provider can subscribe to several nodes. | Routing is graph/session-manager policy, not a universal capture primitive. | Usually user-session permissions. | Distribution/session-manager variation, portal policy, node churn, clock domains. [PipeWire](https://docs.pipewire.org/), [XDG portal](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.ScreenCast.html) |
| iOS/iPadOS | AVAudioEngine, ReplayKit, app audio session | Other-app capture is generally restricted. ReplayKit is a user-mediated recording/broadcast flow. | App audio session output is available within platform rules. | No desktop-style arbitrary application catalog. | Not a general system replacement facility. | No driver path. | Sandbox, user consent, background/audio-session policy, protected content. [ReplayKit](https://developer.apple.com/documentation/replaykit), [AVAudioEngine](https://developer.apple.com/documentation/avfaudio/avaudioengine) |
| Android | AudioPlaybackCapture, MediaProjection, `AudioRecord` | Apps targeting supported API levels and usages are generally capturable unless they opt out or restrict capture. | Playback capture is permissioned and policy-bound. | Multiple usages/sources need device probes. | No general system replacement path. | No driver path. | API level, MediaProjection consent, app capture policy, DRM/protected audio. [Audio playback capture](https://developer.android.com/media/platform/av-capture) |
| Web | `getDisplayMedia({audio:true})`, Web Audio, `AudioWorklet` | Browser/tab or display capture depends on browser and user choice. Arbitrary desktop-app selection is not a portable web capability. | Browser-defined display/system audio options. | Multiple capture streams are possible where granted. | Browser policy prevents a general system-effects product. | No driver path. | Permissions, browser differences, secure context, user gesture, protected content. [Screen Capture](https://developer.mozilla.org/docs/Web/API/MediaDevices/getDisplayMedia), [AudioWorklet](https://developer.mozilla.org/docs/Web/API/AudioWorklet) |

The matrix deliberately separates “can receive samples” from “can control the
original playback”. Pulp should expose those as independent capabilities.

## Proposed public API shape

The API below is illustrative. It is intentionally independent of Core Audio,
WASAPI, PipeWire, JUCE, or GStreamer names.

```cpp
#include <memory>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pulp::audio {

class ExternalSourceSession;
class ExternalSourceReader;

enum class SourceKind { device, application, system_mix, file, network, virtual_device };
enum class SourceCapability {
    capture, timestamped_capture, multiple_instances, mute_original,
    redirect_original, retrospective_buffer, offline_read, sample_accurate_seek
};

struct SourceDescriptor {
    std::string id;                 // provider-session identity
    std::string persistent_id;      // optional identity suitable for saved selection
    std::string display_name;
    SourceKind kind;
    std::string application_id;     // optional process/bundle/package identity
    std::vector<SourceCapability> capabilities;
    std::vector<double> sample_rates;
    std::uint32_t max_channels = 0;
};

struct SourceSelector {
    std::optional<std::string> source_id;
    std::optional<std::string> application_id;
    std::optional<SourceKind> kind;
};

struct ExternalSourceOptions {
    double requested_sample_rate = 48000.0;
    std::uint32_t requested_channels = 2;
    std::uint32_t max_block_frames = 1024;
    std::uint64_t ring_capacity_frames = 48000;
};

struct SourceError;
struct SourceStatus;
using SourceEventCallback = std::function<void(const SourceStatus&)>;

class ExternalSourceProvider {
public:
    virtual ~ExternalSourceProvider() = default;
    virtual std::vector<SourceDescriptor> enumerate() = 0;       // control thread
    virtual pulp::runtime::Result<std::unique_ptr<ExternalSourceSession>, SourceError> open(
        const SourceSelector&, const ExternalSourceOptions&) = 0;
};

class ExternalSourceSession {
public:
    virtual ~ExternalSourceSession() = default;
    virtual SourceDescriptor descriptor() const = 0;
    virtual pulp::runtime::Result<void, SourceError> start() = 0;
    virtual void stop() noexcept = 0;
    virtual SourceStatus status() const noexcept = 0;
    virtual void set_event_callback(SourceEventCallback) = 0; // control/UI thread
    virtual ExternalSourceReader& reader() = 0;               // prepared consumer seam
};

} // namespace pulp::audio
```

The real public contract should use Pulp's established `Result` and error types,
stable opaque and persistent IDs, prepared buffers, and timestamp structures. A source session owns a bounded
transport and publishes `SourceEvent` values for permission changes, disconnects,
format changes, overruns, timestamp discontinuities, and replacement suggestions.

The sketch's synchronous `enumerate()` and `open()` represent a control-plane shape,
not a requirement that every platform expose a catalog. The production contract must
also support an asynchronous, user-mediated `request` flow for ScreenCaptureKit,
ReplayKit, Android MediaProjection, browser capture, and hosted providers. A session
must return its negotiated format, delivery class, clock relation, permission state,
and provider diagnostics. A reader-facing handoff should enter an existing processor
input or sidechain bus rather than require every provider to implement a new graph
node.

The first API release should omit muting and redirecting unless a provider can prove
those operations. A separate `ExternalOutputRoute` can later model an independently
permissioned render path.

## Architecture and alternatives

### Recommended

1. Add a Pulp-owned `audio::ExternalSourceProvider` registry and capability model.
2. Make installed virtual and physical devices first-class sources through the
   existing `AudioSystem` and `AudioDevice` path.
3. Reuse `AudioStreamHandoff`, `AudioIoTiming`, `signal::Resampler`, `AudioTap`, and
   `RollingAudioCaptureBuffer` for transport, clocking, analysis, and replay.
4. Adapt each native, library, or hosted provider into a reader that enters an
   existing `Processor` input or sidechain bus. Do not invent an unconnected
   `ExternalInputPort` graph concept before proving a missing seam.
5. Keep provider discovery, permissions, graph edits, resampling, source switching,
   and rolling-buffer materialization off the real-time thread.
6. Use the existing offline/GPU paths after an explicit handoff.

### Alternatives considered

- **Make `AudioDevice` represent every source.** Rejected because application
  streams have different identity, permissions, lifecycle, and routing semantics
  from physical endpoints. It would also overload device configuration with OS
  process/session concepts.
- **Create a second external-audio graph.** Rejected because it duplicates Pulp's
  scheduling, buffer, and graph validation contracts.
- **Standardize on JUCE, PortAudio, or RtAudio.** Useful for physical-device
  portability, but none provides the complete application-capture feature. Keep
  such libraries optional adapters where they reduce backend work. Pulp should
  preserve their useful callback and lifecycle practices without exposing their
  types in the public API.
- **Use one universal “system audio” abstraction.** Rejected because iOS,
  Android, web, protected content, and desktop process capture have materially
  different permission and control models.
- **Ship a Pulp virtual driver.** Deferred. Pulp supports user-installed virtual
  devices such as BlackHole, while driver installation, signing, support, and
  security remain outside the first Pulp implementation.

## Experimental probes before committing to implementation

Each probe must produce a versioned JSON receipt, raw timing data, and a short human
report. Fixtures should include a generated sine, impulse, speech-like broadband
signal, and a long-run drift signal. Use representative applications only where
their normal playback and permissions permit capture.

### macOS priority probes

- Use short announced recordings with explicit user consent, cap each run's duration,
  and tear down capture resources after every application fixture.
- Enumerate Core Audio devices, aggregate devices, and process-tap candidates.
- Capture a generated source, Spotify, YouTube in Safari and Chromium, and a native
  player. Record whether the source appears, permission prompts, sample format,
  timestamps, and protected-content behavior.
- Run one and two simultaneous sources for 30 minutes. Measure end-to-end latency,
  clock drift, XRUNs, CPU, and memory.
- Test source restart, application quit/relaunch, default-device change, sleep/wake,
  and permission revocation.
- Separately test whether original playback can be muted or redirected without
  feedback or an unsupported system modification.

### Windows and Linux probes

- WASAPI endpoint loopback versus process loopback on supported Windows versions,
  including session restart and protected-content cases.
- PipeWire node discovery, portal permission flow, multiple-node capture, link
  changes, and session-manager restart. Compare PulseAudio monitor and JACK only as
  compatibility paths.

### Portable contract probes

- Feed a synthetic provider into a real Pulp `Processor` and graph input.
- Force short reads, dropped frames, timestamp jumps, sample-rate changes, and
  source replacement. Assert bounded behavior and non-zero diagnostics.
- Verify a rolling snapshot remains sample-accurate across wrap, hold, and source
  discontinuity.
- Verify offline materialization can become an ARA audio source while live capture
  remains separate.

## Dependency and licensing posture

Prefer native platform APIs for first-party capture. Keep optional dependencies behind
provider targets and record every selected version in `tools/deps/manifest.json`,
`DEPENDENCIES.md`, and `NOTICE.md` before adoption. PortAudio and RtAudio are
permissively licensed candidates for physical I/O. miniaudio is a small permissive
candidate. PipeWire brings broader Linux graph functionality. GStreamer, BlackHole,
and hosted/commercial SDKs require separate licensing and redistribution decisions.
BlackHole is appropriate as a user-installed virtual-device integration, not as a
bundled Pulp dependency. Tracktion Engine, FMOD, Wwise, Superpowered, and Recall.ai
are useful product references or optional adapters but should not enter the core API
by implication.

## Phased implementation plan

### Phase 0. Evidence packet

- Approve this plan with source links and an explicit capability vocabulary.
- Build the synthetic provider and adapter conformance receipt format.
- Prove the existing Pulp device path with a physical input and a user-installed
  BlackHole-style virtual input, including explicit device selection and feedback
  avoidance.
- Run the macOS process-capture permission, timing, and lifecycle probes as a parallel
  evidence track. Those probes do not gate the virtual-device implementation.
- Acceptance requires reproducible receipts for the physical and virtual-device
  paths. Native application capture remains a separate measured capability.

The feedback rule refuses an output device that is the capture device, warns or
refuses a Multi-Output device that contains the capture device, and revalidates the
route when the system default output changes.

### Phase 1. Virtual-device wiring and portable seam

- Implement the provider registry, descriptors, errors, timestamped transport, and
  a virtual/physical device adapter over the existing `AudioSystem` path.
- Connect one live source to a `Processor`, `SignalGraph`, and rolling buffer.
- Acceptance requires no callback allocations or locks, bounded memory, explicit
  discontinuity events, clean source restart, and a source replacement test using
  two interchangeable adapters. The receipt must report zero callback allocations,
  zero callback locks, zero unexplained XRUNs, p50/p95 end-to-end latency, and queue
  depth bounded below 25 percent of handoff capacity during a 30-minute run. A
  latency result fails when p95 exceeds three host blocks plus the declared device
  latency. A forced timestamp jump and forced rate offset must each produce a
  non-zero diagnostic.

### Phase 2. Desktop breadth

- Add WASAPI loopback/process loopback and PipeWire providers.
- Keep capabilities honest where only endpoint or monitor capture exists.
- Acceptance requires platform-specific fixtures, hot-plug/session restart tests,
  and no regression in the existing physical-device paths.

### Phase 3. Product workflows

- Add source selection UI, retrospective capture, loop/export, analysis, and
  optional offline ARA materialization.
- Add separately reviewed output-routing controls only where a provider proves them.
- Acceptance requires user-facing permission/error recovery and an application
  example for monitoring, remix/analysis, and retrospective capture.

### Phase 4. Mobile and web adapters

- Add ReplayKit, Android playback capture, and browser capture only as opt-in
  providers with platform-specific UX and policy documentation.
- Acceptance requires each adapter to report unsupported capabilities rather than
  silently degrading to a different source.

## Testing, benchmarking, and CI

- Unit-test descriptor matching, capability checks, error mapping, bounded queues,
  timestamp conversion, drift estimation, discontinuity handling, and rolling
  snapshots with deterministic fixtures.
- Run provider contract tests against the synthetic provider on every platform.
- Run native probes on macOS first and as opt-in hardware/permission lanes. Store
  receipts with OS, SDK, application, permission state, provider version, and source
  identity.
- Benchmark callback CPU, queue depth, latency, drift, XRUNs, memory, and provider
  restart time under one and multiple sources.
- Keep AI, GPU, export, and ARA tests off the live callback lane. A successful offline
  or synthetic test does not establish that a native application capture path works.

## Example applications enabled by the layer

1. **System spectral inspector.** Select a system mix or permitted application,
   display waveform/FFT, and retain the last 30 seconds.
2. **Practice looper.** Capture a permitted player, set sample-accurate loop points,
   time-stretch offline or in a prepared processor, and export when allowed.
3. **Multi-app mixer.** Combine two permitted application streams and a physical
   input, with per-source status and drift telemetry.
4. **Analysis recorder.** Capture into a rolling buffer, run transcription,
   beat/chord analysis, or stem separation on a worker, and materialize a file for
   offline editing or ARA.
5. **Room-correction monitor.** Process a physical or loopback source through a
   prepared low-latency processor and render to a separately selected output route
   where the platform permits it.

## Open questions and review gates

- Which macOS capture API is stable and redistributable enough for the first provider?
- Does Pulp need a separate clock-domain type, or can `AudioIoTiming` be generalized
  without weakening the installed `AudioDevice` ABI?
- What is the minimum metadata needed to make source switching sample-accurate?
- Which applications intentionally opt out or deliver protected silence?
- Is muting/redirecting a product requirement for the first release, or an optional
  provider capability after capture is proven?
- Which optional dependency, if any, materially reduces provider maintenance without
  leaking its model into Pulp's API?

## Approval gate and implementation handoff

This document is the planning gate. After approval, implementation begins with the
dual-device virtual-source path, the provider conformance fixture, and the standalone
source-selection controls. Each later native or hosted adapter enters only after its
capability and licensing evidence is recorded.

The initial user-facing acceptance target is a standalone macOS application that can
receive audio routed from Spotify, a browser, or another permitted application through
an installed virtual device such as BlackHole, process it through Pulp, and render it
to a selected physical output without feedback. The same source contract then carries
Windows and Linux adapters as their platform probes pass. Plug-in formats remain
subject to the host's own input and routing model.

Live capture and ARA have separate roles. A live provider feeds a prepared processor
or graph input. A bounded recording can later be materialized as an ARA audio source
for random access, editing, and analysis where the host and SDK support it. ARA does
not provide the live cross-application capture path.

The virtual-device implementation may proceed once its physical/virtual device
receipts, dual-device handoff, feedback control, and source-replacement tests pass.
Phase 1 depends on those device-path receipts and does not depend on Process Tap
probes. Native process capture remains gated on separate macOS permission, source,
timing, lifecycle, and playback-control receipts. The API can be refined from those
measurements while preserving the provider boundary.
