#pragma once

#include <pulp/timeline/model.hpp>

#include <algorithm>
#include <span>
#include <vector>

namespace pulp::timeline {

/// Resolve solo in place in sequence order. Explicit mute takes precedence
/// over both solo and solo-safe. A muted solo still engages solo mode.
inline std::vector<bool> resolve_audibility(std::span<const Track> tracks) {
    const bool any_solo = std::ranges::any_of(tracks, [](const Track& track) {
        return track.mixer().soloed;
    });
    std::vector<bool> audible;
    audible.reserve(tracks.size());
    for (const auto& track : tracks) {
        const auto mixer = track.mixer();
        audible.push_back(!mixer.muted && (!any_solo || mixer.soloed || mixer.solo_safe));
    }
    return audible;
}

} // namespace pulp::timeline
