#pragma once

/// @file audio_midi_settings.hpp
/// The standalone's Audio/MIDI settings, drawn by a UI integration.
///
/// The standalone has a native settings window on macOS only. Elsewhere a UI
/// integration can supply the form: an `EditorFactory` for
/// `EditorRole::editor` that the standalone opens in a window of its own. The
/// form reaches the settings through its `EditorContext`:
///
///     auto* settings = audio_midi_settings_of(context);
///
/// Every other host answers null, the plug-in's own editors included.

#include <pulp/format/editor_host.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::format {

/// `EditorContext::query_extension()` id of `AudioMidiSettings`.
inline constexpr std::string_view audio_midi_settings_extension_id =
    "dev.pulp.standalone.audio-midi-settings/1";

/// Values are stable; new ones are only appended.
enum class AudioMidiSetting : std::uint8_t {
    output_device = 0,
    input_device = 1,
    sample_rate = 2,
    buffer_size = 3,
    midi_input = 4,
};

/// One choice the form offers.
struct AudioMidiSettingRow {
    AudioMidiSetting setting = AudioMidiSetting::output_device;
    std::string label;
    /// UTF-8. Two entries may read the same, so tell them apart by index.
    std::vector<std::string> items;
    int selected = -1; ///< -1 for none
};

/// Owned by the standalone. Valid until the form is detached or invalidated.
/// Main thread only.
class AudioMidiSettings {
  public:
    /// The rows to show, in order. A setting this app does not have, such as
    /// the input of an instrument, has no row.
    virtual std::vector<AudioMidiSettingRow> rows() const = 0;
    /// Choose an item. This can change other rows: a device has its own sample
    /// rates and buffer sizes. Nothing changes in the app until `apply()`.
    virtual void select(AudioMidiSetting setting, int index) = 0;
    /// "Latency: 5.3 ms" for the selected buffer size and sample rate.
    virtual std::string latency_text() const = 0;
    /// Read the devices and the app's settings again. Drops what was selected
    /// and not applied.
    virtual void refresh() = 0;
    /// Restart audio with the selection and save it. False when it could not
    /// start that way; the app then went back to its last working settings.
    /// That can fail too: `audio_running()` then answers false until an
    /// `apply()` works. Either way the rows now show the settings the app has.
    virtual bool apply() = 0;
    /// Whether the app's audio runs now. A form should tell the user when it
    /// does not.
    virtual bool audio_running() const = 0;

  protected:
    ~AudioMidiSettings() = default;
};

inline AudioMidiSettings* audio_midi_settings_of(EditorContext& context) {
    return static_cast<AudioMidiSettings*>(
        context.query_extension(audio_midi_settings_extension_id));
}

/// Offer `form` as this app's Audio/MIDI settings form. It must live as long as
/// the app. Call it from a function announced in the
/// `PULP_STANDALONE_PANEL_PROVIDERS` list (standalone_panel.hpp), on the main
/// thread. There is one form: offering the same one again does nothing, and
/// another one is refused with a log line.
bool install_audio_midi_settings_form(EditorFactory& form);

namespace detail {
/// The installed form, or null.
EditorFactory* audio_midi_settings_form();
/// Test-only: forget it.
void reset_audio_midi_settings_form_for_testing();
} // namespace detail

} // namespace pulp::format
