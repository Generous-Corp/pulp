#include "audio_event_scripts.hpp"

#include <stdexcept>

namespace pulp::test::audio {

std::vector<ParamStep> make_stepped_automation(pulp::state::ParamID id,
                                               std::span<const float> values,
                                               std::int64_t start_frame,
                                               std::int64_t interval_frames) {
    if (interval_frames < 1)
        throw std::invalid_argument("make_stepped_automation: interval must be >= 1");
    std::vector<ParamStep> steps;
    steps.reserve(values.size());
    for (std::size_t k = 0; k < values.size(); ++k)
        steps.push_back({id,
                         start_frame +
                             static_cast<std::int64_t>(k) * interval_frames,
                         values[k]});
    return steps;
}

std::vector<MidiScriptEvent> make_note_script(std::uint8_t note,
                                              std::uint8_t velocity,
                                              std::int64_t on_frame,
                                              std::int64_t off_frame,
                                              std::uint8_t channel) {
    std::vector<MidiScriptEvent> events;
    events.push_back(
        {on_frame, pulp::midi::MidiEvent::note_on(channel, note, velocity)});
    if (off_frame >= 0)
        events.push_back(
            {off_frame, pulp::midi::MidiEvent::note_off(channel, note)});
    return events;
}

} // namespace pulp::test::audio
