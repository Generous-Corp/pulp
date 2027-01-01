#include "audio_command_table.hpp"

#include "cmd_audio_compare.hpp"
#include "cmd_audio_formats.hpp"
#include "cmd_audio_heritage.hpp"
#include "cmd_audio_inspect.hpp"
#include "cmd_audio_plugin_inspect.hpp"
#include "cmd_audio_render.hpp"
#include "cmd_audio_sampler_mip.hpp"
#include "cmd_audio_spectrogram.hpp"
#include "cmd_audio_validate.hpp"
#include "cmd_audio_waveform.hpp"

int cmd_audio_scope_dispatch(const std::vector<std::string>& args);

namespace pulp::cli {
namespace {
constexpr AudioCommandRow kAudioCommands[] = {
    {"validate", "offline facts and render validation", ::cmd_audio_validate, false},
    {"render", "render a plug-in to a WAV file", ::cmd_audio_render, false},
    {"__render-worker", "internal render worker", ::cmd_audio_render_worker, true},
    {"plugin-inspect", "inspect a plug-in bundle", ::cmd_audio_plugin_inspect, false},
    {"__plugin-inspect-worker", "internal plug-in inspection worker",
     ::cmd_audio_plugin_inspect_worker, true},
    {"scope", "capture or inspect a waveform scope", ::cmd_audio_scope_dispatch, false},
    {"compare", "compare two audio files", ::cmd_audio_compare, false},
    {"formats", "list supported audio formats", ::cmd_audio_formats, false},
    {"sampler-mip", "build sampler mip levels", ::cmd_audio_sampler_mip, false},
    {"spectrogram", "write a spectrogram image", ::cmd_audio_spectrogram, false},
    {"waveform", "write a waveform image", ::cmd_audio_waveform, false},
    {"inspect", "inspect an audio file", ::cmd_audio_inspect, false},
    {"heritage", "validate or render heritage audio", ::cmd_audio_heritage, false},
};
} // namespace

std::span<const AudioCommandRow> audio_command_table() noexcept {
    return kAudioCommands;
}

} // namespace pulp::cli
