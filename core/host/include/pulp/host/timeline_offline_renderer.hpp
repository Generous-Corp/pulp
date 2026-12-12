#pragma once

#include <pulp/format/process_block.hpp>

// One-shot transport-aware offline renderer for a prepared Timeline graph.
//
// WHY THIS EXISTS AND WHY IT IS NOT OfflineSignalGraphHost.
//
// OfflineSignalGraphHost deliberately drives the *no-transport*
// SignalGraph::process() overload: its whole contract is "block partitioning is
// the only difference between online and offline", which requires that nodes
// receive nothing else that varies. Timeline graph nodes are the opposite case
// — TimelineGraphPlaybackBinding::process() needs the exact block and transport
// state for that block, because note scheduling, automation evaluation and PDC
// all read it. Driving a Timeline slice through the legacy offline host does not
// fail loudly; it renders silence. So this is a separate renderer whose block
// loop is MasterTransport::begin_block() -> TimelineGraphPlaybackBinding::
// process(). OfflineSignalGraphHost and core/playback are unchanged.
//
// The renderer is one-shot and fail-closed: it either returns a complete render
// or a status and no audio. There is no partial success, because a truncated
// bounce that looks like a short file is the failure mode this is meant to make
// impossible.
//
// Bounds are authored in ticks and derived to samples ONLY through the program's
// own compiled tempo map, so a tempo change inside the region is honoured
// exactly rather than approximated from a nominal rate.

#include <pulp/audio/audio_file.hpp>
#include <pulp/host/timeline_graph_binding.hpp>
#include <pulp/playback/program.hpp>
#include <pulp/playback/transport.hpp>
#include <pulp/timebase/compiled_tempo_map.hpp>

#include <cstdint>
#include <span>
#include <vector>

namespace pulp::host {

struct TimelineDeviceFreeGraph;

/// Why a render did not produce audio. Ok is the only success value.
enum class TimelineOfflineRenderCode : std::uint8_t {
    Ok = 0,
    /// Bounds were rejected before any work: end <= start, negative ticks, or a
    /// tick range whose sample derivation saturates the tempo map.
    InvalidRange,
    /// A limit was zero, negative, or exceeded (channels, block frames, or the
    /// caller's output-frame ceiling).
    InvalidLimits,
    /// The request's sample rate disagrees with the program's compiled tempo map.
    SampleRateMismatch,
    /// The program has no tracks, no tempo map, or no routes were supplied.
    InvalidProgram,
    /// TimelineGraphPlaybackBinding::prepare()/adopt failed; see `admission`.
    BindingRejected,
    /// MasterTransport::prepare()/seek()/set_playing() failed; see `transport_error`.
    TransportRejected,
    /// A block failed mid-render; see `process`. The partial buffer is discarded.
    ProcessFailed,
    /// The bounce cannot instantiate a non-built-in device.
    UnsupportedOfflineDevice,
    /// The bounce graph could not be constructed.
    TopologyRejected,
    /// The region or region plus tail exceeds the output-frame ceiling.
    OutputTooLong,
    /// Pre-roll, region and tail exceed the processed-frame ceiling.
    WorkTooLong,
};

/// Prepare-time limits. The caller supplies the rate, block and channel shape,
/// and output-frame budget.
struct TimelineOfflineRenderConfig {
    double sample_rate = 0.0;
    int block_frames = 0;
    int output_channels = 0;
    /// Hard ceiling on rendered frames including the tail pad. A region that
    /// would exceed it fails closed rather than silently truncating.
    std::uint64_t max_output_frames = 0;
    /// Note-event capacity per track per block, forwarded to the binding.
    std::uint32_t maximum_note_events_per_track_per_block = 256;
    /// Process mode hosted plugins are prepared in for this bounce (see
    /// SignalGraph::set_hosted_plugin_process_mode). Offline by default, so a
    /// hosted plugin can take its offline-quality path. The graph's previous
    /// setting is restored when the render returns; re-prepare the graph
    /// before live playback so the plugins return to realtime mode.
    format::ProcessMode hosted_plugin_mode = format::ProcessMode::Offline;
    /// Hard ceiling on all processing from tick zero through the tail.
    std::uint64_t max_processed_frames = 128ull * 1024 * 1024;
};

/// One render request over a half-open tick region [start_tick, end_tick).
struct TimelineOfflineRenderOptions {
    timebase::TickPosition start_tick{0};
    timebase::TickPosition end_tick{0};
    /// Frames rendered after the transport stops at end_tick. Zero means the
    /// output ends exactly at end_tick with no pad at all.
    std::uint32_t tail_frames = 0;
};

struct TimelineOfflineStem {
    timeline::ItemId track_id;
    audio::AudioFileData audio;
};

/// Result of a one-shot render. `audio` is populated only when `code == Ok`.
struct TimelineOfflineRenderResult {
    TimelineOfflineRenderCode code = TimelineOfflineRenderCode::Ok;
    audio::AudioFileData audio;
    /// Region length in frames, populated on success, OutputTooLong or WorkTooLong.
    std::uint64_t region_frames = 0;
    /// Frames of tail pad actually rendered. Equals options.tail_frames on Ok.
    std::uint64_t tail_frames = 0;
    /// Populated when code == BindingRejected.
    TimelineGraphAdmission admission{};
    /// Populated when code == ProcessFailed.
    TimelineGraphProcessResult process{};
    /// Populated when code == TransportRejected.
    playback::TransportError transport_error = playback::TransportError::None;
    /// Post-mixer, latency-aligned track contributions, in track-ID order.
    std::vector<TimelineOfflineStem> stems;
    /// Populated when code == UnsupportedOfflineDevice.
    timeline::ItemId device_id{};

    constexpr explicit operator bool() const noexcept {
        return code == TimelineOfflineRenderCode::Ok;
    }
};

/// Renders `[start_tick, end_tick)` of `program` through `graph`, plus a fixed
/// tail, and returns deterministic Float32 audio.
///
/// `graph` must be freshly built or quiesced: the renderer prepares the binding
/// itself and drives its own transport, so a graph already bound to a live
/// transport would be double-driven.
///
/// A region whose start is not block-aligned is rendered by pre-rolling from
/// tick origin with output discarded, so stateful nodes (delays, PDC) enter the
/// region with exactly the history a full bounce would have given them. That is
/// the difference between "renders a region" and "renders a region correctly",
/// and it is why the region slice equals the corresponding slice of a full
/// bounce rather than merely resembling it.
TimelineOfflineRenderResult render_timeline_offline(
    SignalGraph& graph, TimelineGraphPlaybackBinding& binding,
    const playback::PlaybackProgram& program,
    std::span<const TimelineTrackGraphRoute> routes,
    const TimelineOfflineRenderConfig& config,
    const TimelineOfflineRenderOptions& options);

/// Runs a fresh bounce graph created by build_device_free_timeline_graph(),
/// using the built-in device resolver. The graph is used for one bounce.
/// If requested, captures each latency-compensated mixer contribution while
/// producing the master in the same pass. The frame ceiling applies to every
/// output, so callers should divide their PCM budget by the number of files.
TimelineOfflineRenderResult
render_timeline_offline(SignalGraph& graph, TimelineGraphPlaybackBinding& binding,
                        const playback::PlaybackProgram& program, TimelineDeviceFreeGraph topology,
                        const TimelineOfflineRenderConfig& config,
                        const TimelineOfflineRenderOptions& options, bool capture_stems);

} // namespace pulp::host
