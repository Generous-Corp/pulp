#pragma once

#include <pulp/playback/track_mixer_program.hpp>
#include <pulp/playback/track_mixer_ramp.hpp>
#include <pulp/playback/transport.hpp>
#include <pulp/timeline/track_audibility.hpp>

namespace pulp::playback::detail {

// One track's mixer resolved for a render pass. Held by value on the stack so
// the audio thread never touches shared cursor state, and skipped wholesale when
// the track was never touched. This keeps an untouched track's output
// bit-identical to what it was before mixer state existed.
struct TrackMixerRun {
    TrackMixerControlCursor gain;
    TrackMixerControlCursor pan;
    TrackMixerControlCursor mute;
    bool transparent = true;
    float polarity = 1.0f;

    void reset(const TrackMixerProgram& mixer) noexcept {
        transparent = mixer.transparent();
        polarity = mixer.polarity();
        gain.reset(mixer.gain_automation, mixer.gain_linear);
        pan.reset(mixer.pan_automation, mixer.pan);
        mute.reset(mixer.mute_automation, 0.0f);
    }

    void restart(const timebase::CompiledTempoMap& map) noexcept {
        gain.restart(map);
        pan.restart(map);
        mute.restart(map);
    }

    float factor(timebase::SamplePosition sample, std::size_t channel,
                 std::size_t channel_count) noexcept {
        return (timeline::track_mixer_toggle(mute.value_at(sample)) ? 0.0f : polarity) *
               clamped_track_gain(gain.value_at(sample)) *
               track_mixer_channel_gain(clamped_track_pan(pan.value_at(sample)), channel,
                                        channel_count);
    }

    float factor_at_tick(long double tick, std::size_t channel,
                         std::size_t channel_count) noexcept {
        return (timeline::track_mixer_toggle(mute.value_at_tick(tick)) ? 0.0f : polarity) *
               clamped_track_gain(gain.value_at_tick(tick)) *
               track_mixer_channel_gain(clamped_track_pan(pan.value_at_tick(tick)), channel,
                                        channel_count);
    }
};

inline void apply_track_mixer_polarity(const TrackMixerProgram& mixer,
                                       const TransportSnapshot& transport,
                                       const timebase::CompiledTempoMap& map,
                                       audio::BufferView<float> output,
                                       TrackMixerRamp& ramp) noexcept {
    if (!mixer.mute_automation) {
        ramp.apply(mixer.polarity(), output, map.sample_rate());
        return;
    }
    TrackMixerControlCursor mute;
    mute.reset(mixer.mute_automation, 0.0f);
    for (std::uint8_t index = 0; index < transport.range_count; ++index) {
        const auto& range = transport.ranges[index];
        mute.restart(map);
        for (std::uint32_t frame = 0; frame < range.frame_count; ++frame) {
            float value;
            if (range.host_beat_mapping) {
                const auto start = range.has_precise_host_ticks
                                       ? static_cast<long double>(range.host_tick_start)
                                       : static_cast<long double>(range.timeline_tick_start.value);
                const auto end = range.has_precise_host_ticks
                                     ? static_cast<long double>(range.host_tick_end)
                                     : static_cast<long double>(range.timeline_tick_end.value);
                const auto fraction = static_cast<long double>(frame) / range.frame_count;
                value = mute.value_at_tick(start + (end - start) * fraction);
            } else {
                value = mute.value_at(timebase::SamplePosition{
                    range.timeline_sample_start.value +
                    (transport.is_playing ? static_cast<std::int64_t>(frame) : 0)});
            }
            const auto target = timeline::track_mixer_toggle(value) ? 0.0f : mixer.polarity();
            const auto gain = ramp.next(target, map.sample_rate());
            for (std::size_t channel = 0; channel < output.num_channels(); ++channel) {
                auto& sample = output.channel(channel)[range.sample_offset + frame];
                sample = gain == 0.0f ? 0.0f : sample * gain;
            }
        }
    }
}

} // namespace pulp::playback::detail
