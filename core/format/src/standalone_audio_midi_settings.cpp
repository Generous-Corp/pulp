#include <pulp/format/detail/standalone_audio_midi_settings.hpp>

#include <pulp/format/standalone.hpp>

namespace pulp::format::detail {

std::vector<AudioMidiSettingRow> StandaloneAudioMidiSettings::rows() const {
    using Setting = AudioMidiSetting;
    std::vector<AudioMidiSettingRow> rows;
    rows.push_back(
        {Setting::output_device, "Output Device", model_.output_items(), model_.output_selected()});
    if (model_.input_visible())
        rows.push_back({Setting::input_device, StandaloneSettingsModel::input_label(),
                        model_.input_items(), model_.input_selected()});
    rows.push_back({Setting::sample_rate, "Sample Rate", model_.sample_rate_items(),
                    model_.sample_rate_selected()});
    rows.push_back({Setting::buffer_size, "Buffer Size", model_.buffer_size_items(),
                    model_.buffer_size_selected()});
    rows.push_back(
        {Setting::midi_input, "MIDI Input", model_.midi_items(), model_.midi_selected()});
    return rows;
}

void StandaloneAudioMidiSettings::select(AudioMidiSetting setting, int index) {
    switch (setting) {
    case AudioMidiSetting::output_device:
        return model_.select_output(index);
    case AudioMidiSetting::input_device:
        return model_.select_input(index);
    case AudioMidiSetting::sample_rate:
        return model_.select_sample_rate(index);
    case AudioMidiSetting::buffer_size:
        return model_.select_buffer_size(index);
    case AudioMidiSetting::midi_input:
        return model_.select_midi(index);
    }
}

void StandaloneAudioMidiSettings::refresh() {
    // Asked for each time: a restart replaces the app's audio and MIDI systems.
    model_.set_config(app_.config());
    model_.refresh(app_.audio_system(), app_.midi_system());
}

bool StandaloneAudioMidiSettings::apply() {
    const bool applied = app_.apply_config(model_.config());
    refresh();
    return applied;
}

bool StandaloneAudioMidiSettings::audio_running() const {
    return app_.is_running();
}

} // namespace pulp::format::detail
