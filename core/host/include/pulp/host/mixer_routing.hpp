#pragma once

namespace pulp::host {

enum class MixerSendTap { PreFader, PostFader };

/// Effective gain from the input of the fader to the send. A send connected
/// to the actual post-fader node should apply its send gain only.
constexpr float mixer_send_gain(float send_gain, float fader_gain, MixerSendTap tap) noexcept {
    return tap == MixerSendTap::PostFader ? send_gain * fader_gain : send_gain;
}

/// Determine whether a strip contributes to the mix. Supply the session-wide
/// solo state and mark returns that should stay audible during a solo as solo-safe.
constexpr bool mixer_track_audible(bool muted, bool soloed, bool solo_safe,
                                   bool any_soloed) noexcept {
    return !muted && (!any_soloed || soloed || solo_safe);
}

} // namespace pulp::host
