# Select and inspect audio in WaveformEditor

Drag across the waveform to select a range. Shift-click extends from the
selection start. Drag a selection edge, a named region edge or a marker to
move it. The nearest edge within six pixels responds after three pixels of
horizontal motion. A click alone leaves the edge in place. At a shared
boundary, drag toward the right to extend the left region or toward the
left to extend the right region.

Scroll the wheel or pinch to zoom at the pointer. The arrow keys scroll by
a tenth of the visible range. Use Command on macOS or Control elsewhere
with A to select all or with 0 to fit the entire file.

## Load a file from a native editor

Link the in-tree view library. Keep the editor and loader alive together,
with the editor constructed first. Open a seekable file on the UI thread.
Channel numbers start at zero.

```cpp
#include <pulp/view/waveform_file_loader.hpp>

pulp::view::WaveformEditor editor;
pulp::view::WaveformFileLoader loader{editor};

bool open_audio(const std::string& path) {
    editor.set_time_ruler_visible(true);
    editor.set_sample_detail_enabled(true);
    return loader.open(path, 0);
}

bool read_one_chunk() {
    return loader.pump() == pulp::view::WaveformLoadState::loading;
}
```

After a successful open, call `read_one_chunk()` once per UI idle turn
until it returns false. Each call reads at most 16,384 frames. Check
`editor.load_state()` for completion, cancellation or error. Call
`loader.cancel()` to keep the partial overview. A failed replacement open
leaves the previous audio intact. Decoded samples stay in memory.

Use `set_follow_playhead(true)` with `set_playhead(sample)` to follow playback.
Use `set_loudness_body_visible(true)` for the RMS overlay. Observe
`on_selection_changed` for the start and exclusive end in samples, and
`on_regions_changed` to read the updated `regions()`. The editor does
not rewrite the audio. The host decides how to apply each edit.

An agent can open this guide with `pulp docs open waveform-editor`.
The native API has no remote editor command.
