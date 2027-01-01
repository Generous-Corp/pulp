# Select and inspect audio in WaveformEditor

Drag to select. Shift-click extends from the selection start. Grab the nearest selection edge, region edge or marker within six pixels. It moves after three pixels of horizontal motion. At a shared boundary, drag right to extend the left region or left to extend the right region.

Wheel or pinch to zoom at the pointer. Arrow keys scroll by a tenth of the visible range. Use Command on macOS or Control elsewhere with A to select all or 0 to fit the file.

## Load a file from a native editor

Link the in-tree view library. Keep the editor alive longer than the loader. Open a seekable file on the UI thread. Channels start at zero.

```cpp
#include <pulp/view/waveform_file_loader.hpp>

pulp::view::WaveformEditor editor;
pulp::view::WaveformFileLoader loader{editor};

bool open_audio(const std::string& path) {
    editor.set_time_ruler_visible(true);
    editor.set_sample_detail_enabled(true);
    return loader.open(path, 0);
}
```

After opening, call `loader.pump()` once per UI idle turn while `editor.load_state()` is `pulp::view::WaveformLoadState::loading`. Each call reads up to 16,384 frames. Check the final state for errors. Use `loader.cancel()` to keep the partial overview. A failed replacement preserves the previous audio. Decoded samples stay in memory.

Use `set_follow_playhead(true)` with `set_playhead(sample)` to follow playback and `set_loudness_body_visible(true)` for the RMS overlay. Observe `on_selection_changed` for the start and exclusive end in samples and `on_regions_changed` to read `regions()`. The host applies edits to audio.

Agents can open this guide with `pulp docs open waveform-editor`. The native API has no remote editor command.
