#pragma once

#include <pulp/playback/track_mixer_program.hpp>
#include <pulp/timeline/model.hpp>

#include <cstdint>
#include <span>
#include <vector>

namespace pulp::playback {
class TrackAutomationProgram;
}

namespace pulp::playback::detail {

std::int64_t ratchet_boundary(std::int64_t duration, std::int64_t index,
                              std::int64_t count) noexcept;
std::uint16_t groove_velocity(std::uint16_t authored, std::int32_t per_mille) noexcept;
std::vector<bool> resolve_playback_audibility(std::span<const timeline::Track> tracks);
TrackMixerProgram resolve_track_mixer(const timeline::Track& track,
                                      const TrackAutomationProgram* automation, bool audible);

} // namespace pulp::playback::detail
