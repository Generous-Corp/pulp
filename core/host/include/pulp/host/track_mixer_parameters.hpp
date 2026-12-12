#pragma once

#include <pulp/state/store.hpp>
#include <pulp/timeline/command.hpp>
#include <pulp/timeline/track_audibility.hpp>

#include <array>
#include <cstddef>
#include <optional>

namespace pulp::host {

/// Host-assigned stable IDs, scoped to one StateStore. Never use track indices.
struct TrackMixerParameterIds {
    state::ParamID gain;
    state::ParamID pan;
    state::ParamID mute;
    state::ParamID solo;
    state::ParamID solo_safe;
    state::ParamID phase_invert;
};

/// Registers the track mixer on the same StateStore surface used by UI,
/// host automation and the admitted parameter-gesture operation. Bind during
/// store initialization. Read and submit command() on the document owner thread;
/// the host must preflight routes, submit with its writer/revision, then publish
/// the compiled program. A successful state gesture alone is not an audio receipt.
class TrackMixerParameters {
  public:
    static std::optional<TrackMixerParameters>
    bind(state::StateStore& store, TrackMixerParameterIds ids, timeline::TrackMixer defaults = {}) {
        const std::array all{ids.gain, ids.pan,       ids.mute,
                             ids.solo, ids.solo_safe, ids.phase_invert};
        if (!(defaults.gain_linear >= 0.0f &&
              defaults.gain_linear <= timeline::kMaximumTrackGainLinear) ||
            !(defaults.pan >= -1.0f && defaults.pan <= 1.0f))
            return std::nullopt;
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (store.param_reader(all[i]).valid())
                return std::nullopt;
            for (std::size_t j = 0; j < i; ++j)
                if (all[i] == all[j])
                    return std::nullopt;
        }
        if (!store.add_parameter(
                {.id = ids.gain,
                 .name = "Track Gain",
                 .range = {0.0f, timeline::kMaximumTrackGainLinear, defaults.gain_linear}}) ||
            !store.add_parameter(
                {.id = ids.pan, .name = "Track Pan", .range = {-1.0f, 1.0f, defaults.pan}}))
            return std::nullopt;
        const std::array names{"Mute", "Solo", "Solo Safe", "Phase Invert"};
        const std::array values{defaults.muted, defaults.soloed, defaults.solo_safe,
                                defaults.phase_inverted};
        for (std::size_t i = 0; i < names.size(); ++i)
            if (!store.add_parameter({.id = all[i + 2],
                                      .name = names[i],
                                      .range = {0.0f, 1.0f, values[i] ? 1.0f : 0.0f, 1.0f},
                                      .kind = state::ParamKind::Toggle}))
                return std::nullopt;
        return TrackMixerParameters(store, ids);
    }

    /// Maps StateStore IDs to the document lane targets the renderer supports.
    /// Solo, solo-safe and phase invert use host parameter automation followed
    /// by command publication; they do not advertise unsupported document lanes.
    std::optional<timeline::TrackMixerTarget> automation_target(state::ParamID id) const noexcept {
        using timeline::TrackMixerParameter;
        if (id == ids_.gain)
            return timeline::TrackMixerTarget{TrackMixerParameter::Gain};
        if (id == ids_.pan)
            return timeline::TrackMixerTarget{TrackMixerParameter::Pan};
        if (id == ids_.mute)
            return timeline::TrackMixerTarget{TrackMixerParameter::Mute};
        return std::nullopt;
    }

    timeline::TrackMixer read() const noexcept {
        return {.gain_linear = readers_[0].get(),
                .pan = readers_[1].get(),
                .muted = timeline::track_mixer_toggle(readers_[2].get()),
                .soloed = timeline::track_mixer_toggle(readers_[3].get()),
                .solo_safe = timeline::track_mixer_toggle(readers_[4].get()),
                .phase_inverted = timeline::track_mixer_toggle(readers_[5].get())};
    }

    /// Preserve the exact document value as the optimistic-concurrency gate.
    timeline::SetTrackMixer command(timeline::ItemId sequence, timeline::ItemId track,
                                    timeline::TrackMixer expected) const noexcept {
        return {sequence, track, expected, read()};
    }

  private:
    TrackMixerParameters(state::StateStore& store, TrackMixerParameterIds ids)
        : ids_(ids),
          readers_{store.param_reader(ids.gain),      store.param_reader(ids.pan),
                   store.param_reader(ids.mute),      store.param_reader(ids.solo),
                   store.param_reader(ids.solo_safe), store.param_reader(ids.phase_invert)} {}

    TrackMixerParameterIds ids_;
    std::array<state::ParamReader, 6> readers_;
};

} // namespace pulp::host
