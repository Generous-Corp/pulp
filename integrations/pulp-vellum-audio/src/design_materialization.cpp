#include <pulp/vellum_audio/design_materialization.hpp>

#include <array>

namespace pulp::vellum_audio {
namespace {

constexpr std::array<MaterializedAudioWidget, 3> kMaterialized{{
    {"pulp.level", "LevelMeter"},
    {"pulp.series", "WaveformView"},
    {"pulp.bins", "AnalyzerScope"},
}};

constexpr std::array<ProgrammaticAudioWidget, 14> kProgrammatic{{
    {"AudioInspectorPanel", "audio_inspector_panel.hpp"},
    {"AudioWaveformView", "audio_inspector_panel.hpp"},
    {"CorrelationMeter", "multi_meter.hpp"},
    {"EqCurveView", "eq_curve_view.hpp"},
    {"MidiKeyboard", "audio_widgets.hpp"},
    {"MultiMeter", "multi_meter.hpp"},
    {"MusicalTypingKeyboard", "musical_typing_keyboard.hpp"},
    {"PianoRollPitchRuler", "piano_roll_pitch_ruler.hpp"},
    {"PianoRollView", "piano_roll_view.hpp"},
    {"SpectrogramView", "spectrogram_view.hpp"},
    {"StepGridView", "step_grid_view.hpp"},
    {"WaveformEditor", "waveform_editor.hpp"},
    {"WaveformOverviewView", "waveform_view.hpp"},
    {"WaveformRecorderView", "waveform_recorder_view.hpp"},
}};

} // namespace

std::span<const MaterializedAudioWidget> materialized_audio_widgets() {
    return kMaterialized;
}

std::span<const ProgrammaticAudioWidget> programmatic_audio_widgets() {
    return kProgrammatic;
}

} // namespace pulp::vellum_audio
