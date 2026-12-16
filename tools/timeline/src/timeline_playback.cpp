#include "timeline_agent_internal.hpp"

#include <pulp/host/timeline_offline_renderer.hpp>
#include <pulp/playback/audio_renderer.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace pulp::tools::timeline::detail {
namespace {

void extend_absolute_frame(std::uint64_t& frames, timebase::SamplePosition start,
                           std::uint64_t count, timebase::RationalRate rate,
                           std::uint32_t sample_rate) {
    if (!rate.valid())
        return;
    const auto end = static_cast<long double>(start.value) + static_cast<long double>(count);
    const auto scaled = end * static_cast<long double>(sample_rate) *
                        static_cast<long double>(rate.denominator) /
                        static_cast<long double>(rate.numerator);
    if (scaled > 0.0L &&
        scaled <= static_cast<long double>(std::numeric_limits<std::uint64_t>::max()))
        frames = std::max(frames, static_cast<std::uint64_t>(std::ceil(scaled)));
}

} // namespace

std::uint64_t render_frame_count(const pulp::timeline::Sequence& sequence,
                                 const timebase::CompiledTempoMap& tempo_map,
                                 const playback::PlaybackProgram& program,
                                 std::uint32_t sample_rate) {
    std::uint64_t frames = 0;
    if (const auto duration = sequence.duration()) {
        const auto samples = tempo_map.ticks_to_samples({duration->value});
        if (samples.value > 0)
            frames = static_cast<std::uint64_t>(samples.value);
    }
    if (const auto duration = sequence.absolute_duration()) {
        extend_absolute_frame(frames, {}, duration->sample_count, duration->sample_rate,
                              sample_rate);
    }
    for (const auto& track : program.tracks()) {
        if (!track->audio_program())
            continue;
        for (const auto& clip : track->audio_program()->clips())
            if (clip.timeline_end() > 0)
                frames = std::max(frames, static_cast<std::uint64_t>(clip.timeline_end()));
    }
    for (const auto& track : sequence.tracks()) {
        if (track.freeze() || track.active_take_lane_id().valid())
            continue;
        for (const auto& clip : track.clips()) {
            if (clip.time_anchor() == pulp::timeline::ClipTimeAnchor::Musical) {
                const auto end = tempo_map.ticks_to_samples(clip.end()).value;
                if (end > 0)
                    frames = std::max(frames, static_cast<std::uint64_t>(end));
            } else {
                extend_absolute_frame(frames, clip.absolute_start(),
                                      clip.absolute_duration_samples(), clip.absolute_sample_rate(),
                                      sample_rate);
            }
        }
    }
    return frames;
}

std::string offline_render_message(const host::TimelineOfflineRenderResult& result) {
    switch (result.code) {
    case host::TimelineOfflineRenderCode::Ok:
        return "render completed";
    case host::TimelineOfflineRenderCode::InvalidRange:
        return "render region is empty or outside the tempo map's sample range";
    case host::TimelineOfflineRenderCode::InvalidLimits:
        return "render limits rejected the request: channels, block size, or the frame "
               "ceilings";
    case host::TimelineOfflineRenderCode::SampleRateMismatch:
        return "render sample rate disagrees with the compiled tempo map";
    case host::TimelineOfflineRenderCode::InvalidProgram:
        return "compiled program has no tracks or no audio routes to render";
    case host::TimelineOfflineRenderCode::BindingRejected:
        return "render graph admission error " +
               std::to_string(static_cast<unsigned>(result.admission.code));
    case host::TimelineOfflineRenderCode::TransportRejected:
        return "transport rejected the render, error " +
               std::to_string(static_cast<unsigned>(result.transport_error));
    case host::TimelineOfflineRenderCode::ProcessFailed:
        return "render graph process error " +
               std::to_string(static_cast<unsigned>(result.process.code));
    case host::TimelineOfflineRenderCode::UnsupportedOfflineDevice:
        return "offline bounce requires built-in devices; unsupported device at item " +
               std::to_string(result.device_id.value);
    case host::TimelineOfflineRenderCode::TopologyRejected:
        return "could not construct the offline bounce graph";
    case host::TimelineOfflineRenderCode::OutputTooLong:
        return "render exceeds the output-frame ceiling";
    case host::TimelineOfflineRenderCode::WorkTooLong:
        return "pre-roll, region and tail exceed the processed-frame ceiling";
    }
    return "render failed for an unrecognized reason";
}

std::string compile_error_message(const playback::CompileError& error) {
    std::string message =
        "timeline compile error " + std::to_string(static_cast<unsigned>(error.code));
    if (error.item.valid())
        message += " at item " + std::to_string(error.item.value);
    return message;
}

} // namespace pulp::tools::timeline::detail
