#pragma once

// The settings a StandaloneApp hands to an Audio/MIDI settings form
// (audio_midi_settings.hpp), over the same StandaloneSettingsModel as the
// native macOS window.

#include <pulp/format/audio_midi_settings.hpp>
#include <pulp/format/standalone_settings_model.hpp>

namespace pulp::format {
class StandaloneApp;
}

namespace pulp::format::detail {

class StandaloneAudioMidiSettings final : public AudioMidiSettings {
  public:
    /// Reads nothing until `refresh()`. `app` outlives this.
    explicit StandaloneAudioMidiSettings(StandaloneApp& app) : app_(app) {}

    std::vector<AudioMidiSettingRow> rows() const override;
    void select(AudioMidiSetting setting, int index) override;
    std::string latency_text() const override {
        return model_.latency_text();
    }
    void refresh() override;
    bool apply() override;
    bool audio_running() const override;

  private:
    StandaloneApp& app_;
    StandaloneSettingsModel model_;
};

} // namespace pulp::format::detail
