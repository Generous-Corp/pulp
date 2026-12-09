#pragma once

#include <pulp/timeline/model.hpp>

#include <algorithm>
#include <span>
#include <variant>
#include <vector>

namespace pulp::timeline {

/// Converts the plain toggle domain used by StateStore and automation lanes.
/// Values below the midpoint, including NaN, leave the toggle off.
constexpr bool track_mixer_toggle(float value) noexcept {
    return value >= 0.5f;
}

/// Resolves one track against the sequence's solo selection. Explicit mute wins.
constexpr bool track_mixer_audible(TrackMixer mixer, bool any_solo) noexcept {
    return !mixer.muted && (!any_solo || mixer.soloed || mixer.solo_safe);
}

/// Pure signed output multiplier, useful to both a mixer and its display.
constexpr float track_mixer_polarity(TrackMixer mixer, bool any_solo) noexcept {
    return !track_mixer_audible(mixer, any_solo) ? 0.0f : mixer.phase_inverted ? -1.0f : 1.0f;
}

/// A nonempty mute lane replaces the authored mute, just as gain automation
/// replaces the fader. An empty lane leaves the authored state in force.
inline bool has_track_mute_automation(const Track& track) noexcept {
    return std::ranges::any_of(track.automation_lanes(), [](const AutomationLane& lane) {
        const auto* target = std::get_if<TrackMixerTarget>(&lane.target());
        return target && target->parameter == TrackMixerParameter::Mute &&
               !lane.curve().points().empty();
    });
}

/// Resolve solo in place in sequence order. Explicit mute takes precedence
/// over both solo and solo-safe. A muted solo still engages solo mode.
inline std::vector<bool> resolve_audibility(std::span<const Track> tracks) {
    const bool any_solo =
        std::ranges::any_of(tracks, [](const Track& track) { return track.mixer().soloed; });
    std::vector<bool> audible;
    audible.reserve(tracks.size());
    for (const auto& track : tracks) {
        const auto mixer = track.mixer();
        audible.push_back(track_mixer_audible(mixer, any_solo));
    }
    return audible;
}

} // namespace pulp::timeline
