#pragma once

#include <pulp/timeline/recording.hpp>

#include <array>
#include <string_view>
#include <utility>

namespace pulp::timeline::detail {

inline constexpr std::array<std::pair<std::string_view, bool TrackMixer::*>, 4>
    track_mixer_flags{{{"muted", &TrackMixer::muted},
                       {"phase_inverted", &TrackMixer::phase_inverted},
                       {"solo_safe", &TrackMixer::solo_safe},
                       {"soloed", &TrackMixer::soloed}}};

} // namespace pulp::timeline::detail
