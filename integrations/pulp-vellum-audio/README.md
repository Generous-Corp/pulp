# pulp-vellum-audio

Pulp's audio widgets and display provider for Vellum. Optional; built with
`PULP_ENABLE_PULP_VELLUM_AUDIO=ON`.

## Design materialization

A design reaches an audio widget through Vellum's data-display registry.
`register_audio_widgets()` installs three ids, and a design node whose audio
widget kind is meter, waveform or spectrum is built from them:

| Id | Widget |
| --- | --- |
| `pulp.level` | `LevelMeter` |
| `pulp.series` | `WaveformView` |
| `pulp.bins` | `AnalyzerScope` |

Vellum's materializer has no widget kind for anything else, and a data display
is built from a value feed alone, so a widget that needs a band model, a
sample buffer, a note source or a processor cannot be a data display.

## Programmatic-only widgets

These retained widgets are constructed by the host in code and are not
reachable from a design. The list is checked against
`programmatic_audio_widgets()` by `register_audio_widgets_test.cpp`.

- `AudioInspectorPanel`
- `AudioWaveformView`
- `CorrelationMeter`
- `EqCurveView`
- `MidiKeyboard`
- `MultiMeter`
- `MusicalTypingKeyboard`
- `PianoRollPitchRuler`
- `PianoRollView`
- `SpectrogramView`
- `StepGridView`
- `WaveformEditor`
- `WaveformOverviewView`
- `WaveformRecorderView`

Making one of these designable means adding a widget kind to Vellum's
materializer, then moving it from this list to the table above.
