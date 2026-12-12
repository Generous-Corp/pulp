#include <pulp/tools/timeline/agent.hpp>

#include "timeline_agent_internal.hpp"

#include <pulp/audio/audio_file.hpp>
#include <pulp/host/timeline_offline_graph.hpp>
#include <pulp/host/timeline_offline_renderer.hpp>
#include <pulp/project_package/atomic_publisher.hpp>
#include <pulp/timeline/serialize.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <vector>

namespace pulp::tools::timeline {
namespace {

// The offline renderer bounds a render by a half-open tick region. The verb's
// budget is a frame count, so it is carried to the smallest tick that covers the
// whole budget: rounding up can only ever lengthen the region, and truncating a
// bounce is the failure this must not produce.
std::optional<timebase::TickPosition> covering_tick(const timebase::CompiledTempoMap& tempo_map,
                                                    std::uint64_t frames) {
    constexpr auto ceiling = static_cast<long double>(std::numeric_limits<std::int64_t>::max());
    if (static_cast<long double>(frames) >= ceiling)
        return std::nullopt;
    const auto ticks = tempo_map.fractional_samples_to_ticks(static_cast<long double>(frames));
    if (!std::isfinite(ticks))
        return std::nullopt;
    const auto rounded = std::ceil(ticks);
    if (rounded < 0.0L || rounded >= ceiling)
        return std::nullopt;
    return timebase::TickPosition{static_cast<std::int64_t>(rounded)};
}

detail::AtomicWriteOutcome publish_stems(const std::filesystem::path& output,
                                         const host::TimelineOfflineRenderResult& result) {
    using Write = detail::AtomicWriteOutcome;
    using Publish = project_package::AtomicPublishOutcome;
    auto publisher = project_package::AtomicPublisher::create(output);
    if (!publisher)
        return Write::NotReplaced;

    const auto& stage = publisher->staging_directory();
    if (detail::write_wav_atomic(stage / "master.wav", result.audio) != Write::ReplacedDurably)
        return Write::NotReplaced;
    for (const auto& stem : result.stems) {
        const auto name = "track-" + std::to_string(stem.track_id.value) + ".wav";
        if (detail::write_wav_atomic(stage / name, stem.audio) != Write::ReplacedDurably)
            return Write::NotReplaced;
    }
    const auto publication = publisher->commit_directory();
    if (!publication || publication.value() == Publish::NotPublished)
        return Write::NotReplaced;
    if (publication.value() == Publish::PublishedDurabilityUncertain)
        return Write::ReplacedButDirectorySyncFailed;
    return Write::ReplacedDurably;
}

} // namespace

OperationResult render(const ProjectSource& project, const std::filesystem::path& output,
                       std::uint32_t sample_rate, std::uint32_t tail_frames) {
    return render(project, output,
                  BounceOptions{.sample_rate = sample_rate, .tail_frames = tail_frames});
}

OperationResult render(const ProjectSource& project, const std::filesystem::path& output,
                       const BounceOptions& request) {
    const auto sample_rate = request.sample_rate;
    const auto tail_frames = request.tail_frames;
    if (sample_rate == 0 || sample_rate > timebase::kMaximumCompiledSampleRate || output.empty())
        return detail::failure("render", "output and sample_rate between 1 and 768000 are required",
                               {}, 2);
    std::string output_utf8;
    try {
        output_utf8 = filesystem_path_to_utf8(output);
    } catch (...) {
        return detail::failure("render", "could not encode output path");
    }
    auto registry = pulp::timeline::make_builtin_timeline_registry();
    if (!registry)
        return detail::failure("registry", "could not construct the built-in schema registry");
    auto loaded = detail::load_project(project, registry.value());
    if (!loaded)
        return detail::failure("open", detail::persistence_message(loaded.error()),
                               loaded.error().path);
    auto compiled = detail::compile_project(loaded.value(), sample_rate);
    if (!compiled)
        return detail::failure("render", detail::compile_error_message(compiled.error()));
    const auto* sequence =
        loaded.value().value.find_sequence(loaded.value().value.root_sequence_id());
    if (!sequence)
        return detail::failure("render", "root sequence is missing");
    auto program = compiled.value()->store.read();
    if (!program)
        return detail::failure("render", "compiled program was not published");

    std::uint32_t channels = 1;
    if (const auto& assets = program->audio_assets_owner())
        for (const auto& asset : assets->assets())
            channels = std::max(channels, asset.audio->num_channels());
    for (const auto& track : sequence->tracks()) {
        for (const auto& device : track.device_chain()) {
            if (device.configuration.device_kind == pulp::timeline::DeviceKind::BuiltIn) {
                if (const auto* descriptor =
                        host::find_builtin_device(device.configuration.binding_key))
                    channels = std::max(channels,
                                        static_cast<std::uint32_t>(descriptor->num_audio_outputs));
            }
        }
    }

    host::TimelineOfflineRenderConfig config;
    config.sample_rate = static_cast<double>(sample_rate);
    config.block_frames = 512;
    config.output_channels = static_cast<int>(channels);
    const auto files = request.stems ? program->tracks().size() + 1 : 1;
    config.max_output_frames = detail::kMaxRenderPcmBytes / files / channels / sizeof(float);
    config.maximum_note_events_per_track_per_block =
        host::TimelineGraphBindingConfig{}.maximum_note_events_per_track_per_block;

    host::TimelineOfflineRenderOptions options;
    options.start_tick = {request.start_tick};
    options.tail_frames = tail_frames;
    if (request.end_tick) {
        options.end_tick = {*request.end_tick};
    } else {
        const auto frames = detail::render_frame_count(*sequence, *compiled.value()->tempo_map,
                                                       *program, sample_rate);
        const auto end_tick = covering_tick(*compiled.value()->tempo_map, frames);
        if (!end_tick || frames == 0)
            return detail::failure("render", "sequence duration is empty or too large");
        options.end_tick = *end_tick;
    }

    host::TimelineOfflineRenderResult result;
    try {
        host::SignalGraph graph;
        host::TimelineGraphPlaybackBinding binding(graph, compiled.value()->store);
        result = host::render_timeline_offline(
            graph, binding, *program,
            host::build_device_free_timeline_graph(graph, *program, channels), config, options,
            request.stems);
    } catch (const std::bad_alloc&) {
        return detail::failure("render", "could not allocate the in-memory render buffer");
    } catch (const std::length_error&) {
        return detail::failure("render", "could not allocate the in-memory render buffer");
    }
    using Code = host::TimelineOfflineRenderCode;
    if (result.code == Code::UnsupportedOfflineDevice)
        return detail::failure("unsupported_offline_device",
                               detail::offline_render_message(result));
    if (result.code == Code::OutputTooLong) {
        return detail::failure("render",
                               result.region_frames > config.max_output_frames
                                   ? "sequence exceeds the in-memory render budget"
                                   : "sequence plus tail exceeds the in-memory render budget");
    }
    if (result.code == Code::WorkTooLong)
        return detail::failure("render_work_too_long", detail::offline_render_message(result));
    if (!result)
        return detail::failure("render", detail::offline_render_message(result), {},
                               result.code == Code::InvalidRange ? 2 : 1);

    const auto written = request.stems ? publish_stems(output, result)
                                       : detail::write_wav_atomic(output, result.audio);
    if (written == detail::AtomicWriteOutcome::NotReplaced)
        return detail::failure("render",
                               request.stems ? "could not publish WAVs to a new stems directory"
                                             : "could not write output WAV",
                               output_utf8);
    if (written == detail::AtomicWriteOutcome::ReplacedButDirectorySyncFailed)
        return detail::failure("render",
                               "WAV output was published, but publication finalization failed; "
                               "durability is uncertain",
                               output_utf8);
    return {0, "{\"channels\":" + std::to_string(channels) + ",\"frames\":\"" +
                   std::to_string(result.region_frames + result.tail_frames) +
                   "\",\"ok\":true,\"output\":" + pulp::timeline::quote_json_string(output_utf8) +
                   ",\"sample_rate\":" + std::to_string(sample_rate) +
                   ",\"tail_frames\":" + std::to_string(tail_frames) + "}"};
}

} // namespace pulp::tools::timeline
