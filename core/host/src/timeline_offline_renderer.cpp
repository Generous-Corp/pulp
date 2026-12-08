#include <pulp/host/timeline_offline_renderer.hpp>

#include <pulp/host/signal_graph.hpp>
#include <pulp/host/timeline_offline_graph.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <vector>

namespace pulp::host {
namespace {

using Code = TimelineOfflineRenderCode;

TimelineOfflineRenderResult fail(Code code) {
    TimelineOfflineRenderResult result;
    result.code = code;
    return result;
}

/// Derives a sample position from ticks, refusing a saturated answer.
///
/// CompiledTempoMap::ticks_to_samples() saturates rather than trapping when the
/// mathematical result leaves range. Saturation is the right behaviour for a
/// real-time reader that must not branch, but for a bounce it would silently
/// turn an absurd region into a plausible one, so this treats a saturated or
/// negative result as a hard rejection.
bool sample_for_tick(const timebase::CompiledTempoMap& map, timebase::TickPosition tick,
                     std::int64_t& out) {
    if (tick.value < 0)
        return false;
    const auto sample = map.ticks_to_samples(tick);
    if (sample.value < 0 || sample.value == std::numeric_limits<std::int64_t>::max())
        return false;
    out = sample.value;
    return true;
}

using StemBlock = std::vector<std::vector<float>>;

TimelineOfflineRenderResult render_graph(SignalGraph& graph, TimelineGraphPlaybackBinding& binding,
                                         const playback::PlaybackProgram& program,
                                         std::span<const TimelineTrackGraphRoute> routes,
                                         const TimelineOfflineRenderConfig& config,
                                         const TimelineOfflineRenderOptions& options,
                                         const StemBlock& stem_block, bool allow_empty) {

    // ---- Limits and program validity, before any allocation or graph work ----
    if (config.block_frames <= 0 || config.output_channels <= 0 || config.max_output_frames == 0 ||
        !std::isfinite(config.sample_rate) || config.sample_rate <= 0.0 ||
        config.sample_rate > timebase::kMaximumCompiledSampleRate)
        return fail(Code::InvalidLimits);
    if (routes.empty() != program.tracks().empty() || (routes.empty() && !allow_empty))
        return fail(Code::InvalidProgram);

    const auto& tempo_map = program.tempo_map();
    // The region is derived from the program's own map, so a request carrying a
    // different rate is a caller bug rather than something to reconcile.
    if (tempo_map.sample_rate().normalized() !=
        timebase::RationalRate{static_cast<std::uint64_t>(config.sample_rate), 1}.normalized())
        return fail(Code::SampleRateMismatch);

    if (options.end_tick.value <= options.start_tick.value)
        return fail(Code::InvalidRange);

    std::int64_t start_sample = 0;
    std::int64_t end_sample = 0;
    if (!sample_for_tick(tempo_map, options.start_tick, start_sample) ||
        !sample_for_tick(tempo_map, options.end_tick, end_sample))
        return fail(Code::InvalidRange);
    if (end_sample <= start_sample)
        return fail(Code::InvalidRange);

    const auto region_frames = static_cast<std::uint64_t>(end_sample - start_sample);
    const auto total_frames = region_frames + options.tail_frames;
    if (total_frames < region_frames) // overflow
        return fail(Code::InvalidRange);
    if (total_frames > config.max_output_frames ||
        total_frames > std::numeric_limits<std::size_t>::max()) {
        auto result = fail(Code::OutputTooLong);
        result.region_frames = region_frames;
        return result;
    }

    TimelineOfflineRenderResult result;
    result.region_frames = region_frames;
    result.tail_frames = options.tail_frames;
    result.audio.sample_rate = static_cast<std::uint32_t>(config.sample_rate);
    const auto channels = static_cast<std::size_t>(config.output_channels);
    result.audio.channels.resize(channels);
    if (routes.empty()) {
        for (auto& channel : result.audio.channels)
            channel.resize(static_cast<std::size_t>(total_frames));
        return result;
    }

    // ---- Hosted plugins render in the bounce's process mode ----
    // Applied when the binding prepares the graph below; the caller's setting
    // comes back on every return path.
    struct HostedModeScope {
        SignalGraph& graph;
        format::ProcessMode previous;
        ~HostedModeScope() {
            graph.set_hosted_plugin_process_mode(previous);
        }
    } hosted_mode{graph, graph.hosted_plugin_process_mode()};
    graph.set_hosted_plugin_process_mode(config.hosted_plugin_mode);

    // ---- Bind ----
    TimelineGraphBindingConfig binding_config;
    binding_config.audio_channels = static_cast<std::uint32_t>(config.output_channels);
    binding_config.maximum_note_events_per_track_per_block =
        config.maximum_note_events_per_track_per_block;
    binding_config.audio_limits.max_channels = static_cast<std::uint32_t>(config.output_channels);
    binding_config.audio_limits.max_block_frames = static_cast<std::uint32_t>(config.block_frames);

    if (auto admission = binding.prepare(program, routes, binding_config, config.sample_rate,
                                         config.block_frames);
        !admission) {
        auto result = fail(Code::BindingRejected);
        result.admission = admission;
        return result;
    }

    // ---- Transport ----
    playback::MasterTransport transport;
    playback::MasterTransportConfig transport_config;
    transport_config.max_buffer_size = static_cast<std::uint32_t>(config.block_frames);
    transport_config.initially_playing = true;
    if (auto error = transport.prepare(tempo_map, transport_config);
        error != playback::TransportError::None) {
        auto result = fail(Code::TransportRejected);
        result.transport_error = error;
        return result;
    }

    // Always start from tick origin. A region that begins mid-timeline is
    // reached by pre-rolling and discarding, never by seeking straight to it:
    // seeking would hand stateful nodes an empty delay line and a cold PDC
    // pipeline, and the region would differ from the same slice of a full bounce.
    if (auto error = transport.seek(timebase::TickPosition{0});
        error != playback::TransportError::None) {
        auto result = fail(Code::TransportRejected);
        result.transport_error = error;
        return result;
    }

    // ---- Buffers ----
    const auto block = static_cast<std::size_t>(config.block_frames);
    std::vector<std::vector<float>> block_storage(channels, std::vector<float>(block, 0.0f));
    std::vector<float*> block_ptrs(channels);
    for (std::size_t c = 0; c < channels; ++c)
        block_ptrs[c] = block_storage[c].data();
    std::vector<const float*> input_ptrs(channels, nullptr);
    std::vector<float> silence(block, 0.0f);
    for (std::size_t c = 0; c < channels; ++c)
        input_ptrs[c] = silence.data();

    for (auto& channel : result.audio.channels)
        channel.reserve(static_cast<std::size_t>(total_frames));
    if (!stem_block.empty()) {
        result.stems.reserve(routes.size());
        for (const auto& route : routes) {
            auto& stem = result.stems.emplace_back();
            stem.track_id = route.track_id;
            stem.audio.sample_rate = result.audio.sample_rate;
            stem.audio.channels.resize(channels);
            for (auto& channel : stem.audio.channels)
                channel.reserve(static_cast<std::size_t>(total_frames));
        }
    }

    playback::TransportSnapshot snapshot;
    // MasterTransport exposes no public playing() query, so the renderer tracks
    // its own stop rather than inferring one.
    bool transport_stopped = false;
    std::int64_t rendered = 0;              // absolute frames advanced from origin
    const std::int64_t stop_at = end_sample; // transport stops exactly here

    // ---- Block loop: pre-roll, region, then the fixed pad ----
    while (rendered < stop_at || result.audio.channels[0].size() < total_frames) {
        const bool in_pad = rendered >= stop_at;
        if (in_pad && options.tail_frames == 0)
            break;

        std::uint32_t frames = static_cast<std::uint32_t>(block);
        if (!in_pad)
            frames = static_cast<std::uint32_t>(
                std::min<std::int64_t>(static_cast<std::int64_t>(block), stop_at - rendered));
        else
            frames = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                block, total_frames - result.audio.channels[0].size()));
        if (frames == 0)
            break;

        // Stop the transport exactly at the region end, before the first pad
        // block. A pre-end note may ring out through the pad; a note authored
        // after the end must never enter it.
        if (in_pad && !transport_stopped) {
            if (auto error = transport.set_playing(false);
                error != playback::TransportError::None) {
                auto failure = fail(Code::TransportRejected);
                failure.transport_error = error;
                return failure;
            }
            transport_stopped = true;
        }

        if (auto error = transport.begin_block(frames, snapshot);
            error != playback::TransportError::None) {
            auto failure = fail(Code::TransportRejected);
            failure.transport_error = error;
            return failure;
        }

        for (std::size_t c = 0; c < channels; ++c)
            std::fill_n(block_storage[c].data(), block, 0.0f);

        audio::BufferView<float> output(block_ptrs.data(), channels, frames);
        audio::BufferView<const float> input(input_ptrs.data(), channels, frames);
        auto processed = binding.process(output, input, snapshot);
        if (!processed) {
            auto failure = fail(Code::ProcessFailed);
            failure.process = processed;
            return failure;
        }

        const bool keep = in_pad || rendered + static_cast<std::int64_t>(frames) > start_sample;
        if (keep) {
            // Discard the part of this block that precedes the region start, so
            // a non-block-aligned start is exact rather than rounded outward.
            const std::size_t offset =
                in_pad ? 0
                       : static_cast<std::size_t>(std::max<std::int64_t>(0, start_sample - rendered));
            const auto append = [offset, frames](auto& dst, const auto& src) {
                dst.insert(dst.end(), src.data() + offset, src.data() + frames);
            };
            for (std::size_t c = 0; c < channels; ++c)
                append(result.audio.channels[c], block_storage[c]);
            for (std::size_t track = 0; track < result.stems.size(); ++track)
                for (std::size_t c = 0; c < channels; ++c)
                    append(result.stems[track].audio.channels[c], stem_block[track * channels + c]);
        }

        if (!in_pad)
            rendered += static_cast<std::int64_t>(frames);
        if (result.audio.channels[0].size() >= total_frames)
            break;
    }

    return result;
}

// One common fan-in makes the graph compensate latency across the track inputs.
// Capture those inputs at the summing point, after track mixing and before the
// one master output. Only this node writes the preallocated block buffer.
bool route_stems(SignalGraph& graph, TimelineDeviceFreeGraph& topology,
                 const TimelineOfflineRenderConfig& config,
                 const std::shared_ptr<StemBlock>& samples) {
    const auto channels = static_cast<std::size_t>(config.output_channels);
    if (topology.routes.size() >
        static_cast<std::size_t>(std::numeric_limits<int>::max()) / channels)
        return false;
    const auto inputs = topology.routes.size() * channels;
    samples->assign(inputs, std::vector<float>(static_cast<std::size_t>(config.block_frames)));
    std::sort(topology.routes.begin(), topology.routes.end(),
              [](const auto& a, const auto& b) { return a.track_id < b.track_id; });

    CustomNodeType sum;
    sum.type_id = "pulp.timeline.offline-stems";
    sum.num_input_ports = static_cast<int>(inputs);
    sum.num_output_ports = config.output_channels;
    sum.process = [samples, channels](audio::BufferView<float>& output,
                                      const audio::BufferView<const float>& input, int frames) {
        output.clear();
        for (std::size_t port = 0; port < samples->size(); ++port) {
            const float* source = input.channel_ptr(port);
            std::copy_n(source, frames, (*samples)[port].data());
            float* master = output.channel_ptr(port % channels);
            for (int frame = 0; frame < frames; ++frame)
                master[frame] += source[frame];
        }
    };
    if (!graph.register_custom_node_type(std::move(sum)))
        return false;
    const auto node = graph.add_custom_node("pulp.timeline.offline-stems");
    if (node == 0)
        return false;
    for (PortIndex c = 0; c < static_cast<PortIndex>(channels); ++c)
        if (!graph.connect(node, c, topology.output_node, c))
            return false;
    for (std::size_t track = 0; track < topology.routes.size(); ++track) {
        auto& route = topology.routes[track];
        route.audio_destination = node;
        route.audio_destination_first_port = static_cast<PortIndex>(track * channels);
    }
    return true;
}

} // namespace

TimelineOfflineRenderResult render_timeline_offline(SignalGraph& graph,
                                                    TimelineGraphPlaybackBinding& binding,
                                                    const playback::PlaybackProgram& program,
                                                    std::span<const TimelineTrackGraphRoute> routes,
                                                    const TimelineOfflineRenderConfig& config,
                                                    const TimelineOfflineRenderOptions& options) {
    auto result = render_graph(graph, binding, program, routes, config, options, {}, false);
    if (result.code == Code::OutputTooLong)
        return fail(Code::InvalidLimits);
    return result;
}

TimelineOfflineRenderResult
render_timeline_offline(SignalGraph& graph, TimelineGraphPlaybackBinding& binding,
                        const playback::PlaybackProgram& program, TimelineDeviceFreeGraph topology,
                        const TimelineOfflineRenderConfig& config,
                        const TimelineOfflineRenderOptions& options, bool capture_stems) {
    if (config.output_channels <= 0 || config.block_frames <= 0)
        return fail(Code::InvalidLimits);
    const auto& project = program.project_owner();
    const auto* sequence = project ? project->find_sequence(program.sequence_id()) : nullptr;
    if (!sequence)
        return fail(Code::InvalidProgram);
    for (const auto& track : sequence->tracks()) {
        for (const auto& device : track.device_chain()) {
            if (device.configuration.device_kind != timeline::DeviceKind::BuiltIn) {
                auto result = fail(Code::UnsupportedOfflineDevice);
                result.device_id = device.id;
                return result;
            }
        }
    }
    if (!topology)
        return fail(Code::TopologyRejected);
    if (!capture_stems || topology.routes.empty())
        return render_graph(graph, binding, program, topology.routes, config, options, {}, true);
    auto stem_block = std::make_shared<StemBlock>();
    if (!route_stems(graph, topology, config, stem_block))
        return fail(Code::TopologyRejected);
    return render_graph(graph, binding, program, topology.routes, config, options, *stem_block,
                        true);
}

} // namespace pulp::host
