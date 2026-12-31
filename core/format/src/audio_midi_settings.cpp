#include <pulp/format/audio_midi_settings.hpp>

#include <pulp/runtime/log.hpp>

namespace pulp::format {
namespace {
EditorFactory* g_form = nullptr; // main thread only
} // namespace

bool install_audio_midi_settings_form(EditorFactory& form) {
    if (g_form != nullptr && g_form != &form) {
        runtime::log_error(
            "Standalone: a second Audio/MIDI settings form was refused; the first one stays");
        return false;
    }
    g_form = &form;
    return true;
}

namespace detail {
EditorFactory* audio_midi_settings_form() {
    return g_form;
}
void reset_audio_midi_settings_form_for_testing() {
    g_form = nullptr;
}
} // namespace detail

} // namespace pulp::format
