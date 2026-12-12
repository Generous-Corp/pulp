#include "program_compiler_helpers.hpp"

#include <pulp/playback/track_automation_program.hpp>
#include <pulp/timeline/track_audibility.hpp>

#include <algorithm>
#include <limits>
#include <variant>

namespace pulp::playback::detail {

std::int64_t ratchet_boundary(std::int64_t duration, std::int64_t index,
                              std::int64_t count) noexcept {
    const auto quotient = duration / count;
    const auto remainder = duration % count;
    return quotient * index + (remainder * index) / count;
}

std::uint16_t groove_velocity(std::uint16_t authored, std::int32_t per_mille) noexcept {
    const auto scaled =
        (static_cast<std::uint64_t>(authored) * static_cast<std::uint64_t>(per_mille) + 500u) /
        static_cast<std::uint64_t>(timeline::kGrooveUnitScale);
    return static_cast<std::uint16_t>(
        std::min<std::uint64_t>(scaled, std::numeric_limits<std::uint16_t>::max()));
}

std::vector<bool> resolve_playback_audibility(std::span<const timeline::Track> tracks) {
    const bool any_solo =
        std::ranges::any_of(tracks, [](const auto& track) { return track.mixer().soloed; });
    std::vector<bool> audible;
    audible.reserve(tracks.size());
    for (const auto& track : tracks) {
        auto mixer = track.mixer();
        if (timeline::has_track_mute_automation(track))
            mixer.muted = false;
        audible.push_back(timeline::track_mixer_audible(mixer, any_solo));
    }
    return audible;
}

TrackMixerProgram resolve_track_mixer(const timeline::Track& track,
                                      const TrackAutomationProgram* automation, bool audible) {
    const auto authored = track.mixer();
    TrackMixerProgram mixer{.gain_linear = authored.gain_linear,
                            .pan = authored.pan,
                            .audible = audible,
                            .phase_inverted = authored.phase_inverted};
    if (!automation)
        return mixer;
    for (const auto& program : automation->programs()) {
        const auto* target = std::get_if<timeline::TrackMixerTarget>(&program->target());
        if (!target)
            continue;
        switch (target->parameter) {
        case timeline::TrackMixerParameter::Gain:
            mixer.gain_automation = program.get();
            break;
        case timeline::TrackMixerParameter::Pan:
            mixer.pan_automation = program.get();
            break;
        case timeline::TrackMixerParameter::Mute:
            if (!program->empty())
                mixer.mute_automation = program.get();
            break;
        }
    }
    return mixer;
}

} // namespace pulp::playback::detail
