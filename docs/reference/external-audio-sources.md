# External audio sources

Pulp exposes a provider seam for audio that originates outside a plugin's own
processing graph. Providers discover sources on a control thread and return a
prepared session. A session owns the source lifecycle and its reader can be
pulled from a real-time graph after `start()`.

## Provider contract

Include `pulp/audio/external_source.hpp` and keep provider-specific SDK types
behind an adapter. A provider reports a stable `provider_id()`, descriptors,
capabilities, delivery class, clock relationship, sample rates, and channel
limits. Select by provider session ID, persistent ID, application ID, or source
kind.

```cpp
pulp::audio::SyntheticExternalSourceProvider provider;
const auto sources = provider.enumerate();

pulp::audio::ExternalSourceOpenOptions options;
options.requested_sample_rate = 48'000.0;
options.requested_channels = 2;
options.max_block_frames = 512;

const auto opened = provider.open(
    pulp::audio::ExternalSourceSelector{.persistent_id = sources.front().persistent_id},
    options);
if (!opened)
    return report(opened.error().message);

auto session = std::move(opened.value());
if (auto started = session->start(); !started)
    return report(started.error().message);

ExternalSourceBlockMetadata metadata;
auto result = session->reader().pull(destination, metadata);
if (result.flags & static_cast<std::uint32_t>(ExternalSourceBlockFlag::discontinuity))
    reset_graph_history();
```

`pull()` is allocation-free, non-blocking, and non-throwing after `open()`.
The reader reports bounded delivery, source-frame timestamps, discontinuities,
underruns, overruns, and delivered-frame totals. Discovery, permissions,
source changes, and diagnostics stay off the audio thread.

## macOS first route

A standalone application can select a concrete input device in its Audio Input
settings. This is intended for user-installed virtual devices such as
BlackHole. Pulp does not bundle or install BlackHole. The device remains a
normal Core Audio input and its GPLv3 source and separate installer licensing
remain outside Pulp's distribution.

The current standalone route opens one Pulp `AudioDevice`. A future provider
can use the same descriptor and reader contract to bridge a separate input-only
capture device into `AudioStreamHandoff`, then feed the output device while
preserving clock and discontinuity metadata. Native macOS process taps remain a
separate capability-gated provider and require explicit permission probes.

Pulp refuses a selected input that has the same identity as the output device,
which prevents a direct feedback route. Providers must also report when a
virtual or multi-output route contains the capture endpoint and revalidate the
route after device changes.

## Capability and lifecycle handling

Applications should branch on descriptor capabilities instead of assuming that
all platforms support application capture or muting. A source can be denied,
restricted, disconnected, or failed after it was running. Register an event
callback on the control thread and stop processing safely when the status
changes. Re-enumerate after a device-change notification and reopen by
persistent ID when possible.

The contract deliberately does not promise DRM bypass, process injection,
protected-content capture, or silent muting of another application's playback.
ARA applies to materialized recordings and random-access editing. It is not a
live cross-application capture transport.

## Testing

`test_external_source` is a deterministic provider/conformance fixture. It
covers selector and option validation, lifecycle callbacks, bounded block
sizes, metadata, and statistics. Platform adapters should add fixtures for
permission denial, hot unplug, sample-rate changes, drift, feedback refusal,
and sustained XRUN behavior without requiring a user's real applications.
