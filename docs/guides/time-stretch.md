# Time-Stretch & Pitch-Shift

Pulp ships its own **MIT-licensed** time-stretch and pitch-shift engine in
`core/signal` — no GPL dependency. The engine, its character modes, the A/B
measurement harness, and the tunable presets are all in-tree and reusable from any
plugin.

The `clean` character is a peak-locked phase vocoder (Laroche-Dolson phase
propagation with identity phase locking) plus material-adaptive FFT windowing —
natural on tonal/melodic material and sharp on percussion. Use the A/B harness below
to dial it in for your own material.

## The two engines

| Engine | Use | Header |
|--------|-----|--------|
| `pulp::signal::OfflineStretch` | Whole-buffer (offline) render: exact output length, best quality. The path PulpTempoSampler uses. | `pulp/signal/offline_stretch.hpp` |
| `pulp::signal::RealtimePitchTimeProcessor` | Streaming/realtime, hop-quantized. Laroche-Dolson phase propagation with identity phase locking. | `pulp/signal/realtime_pitch_time_processor.hpp` |
| `pulp::signal::FiniteStretchBuilderT` | Resumable finite-stream driver with exact target-length success/failure and frame-boundary ratio scheduling. Use its `64` alias for reproducible offline artifacts. | `pulp/signal/finite_stretch_builder.hpp` |

### Minimal offline render

```cpp
#include <pulp/signal/offline_stretch.hpp>
using namespace pulp::signal;

OfflineStretch eng;
OfflineStretchOptions sizing;            // sizing fixes the supported range
sizing.max_time_ratio = 4.0;             // [0.25x .. 4x]
eng.prepare(sample_rate, channels, sizing);

OfflineStretchOptions o;
o.time_ratio = 1.5;                      // 1.5x longer (slower)
o.pitch_semitones = 0.0;
const long out_frames = offline_stretch_output_frames(in_frames, o.time_ratio);
eng.process(in_ptrs, in_frames, out_ptrs, out_frames, o);
```

### Finite realtime stretch streams

`RealtimePitchTimeProcessor` in `time_stretch` mode owns a bounded pull stream.
Check the `PitchTimePrepareStatus` returned by `prepare()`; invalid sample rates,
channel counts, and non-positive `max_block` capacities are rejected before the
processor is used. A time-stretch capacity must also have a finite
`max_time_ratio >= 1`; pitch bounds must be finite, non-negative, and produce a
finite derived ratio. Derived synthesis-hop, ring, and typed backing-buffer byte
sizes must fit the target address space or preparation returns
`unrepresentable_capacity` without
changing the previously prepared processor. Optional FFT geometry must satisfy
the spectral engine's 256–16384 power-of-two window and `hop <= fft/2` contract;
invalid overrides return `invalid_spectral_geometry` atomically.
`feed()` accepts a complete input block or returns typed backpressure without
consuming it. Use `output_free_space()` only as scheduling information; the
`feed()` result is authoritative because one analysis boundary can publish a
whole synthesis hop.

Call `finalize()` to seal EOF. It advances at most one prepared input block per
call and may return backpressure until queued output is read. Continue
`read_stretched()` / `finalize()` until `complete`; feeding after the first
finalize returns `input_closed`. The final frame count comes from the engine's
hop map and is exactly `round(input_frames * ratio)` for a constant ratio, with
the end overlap-add tail preserved inside that duration.

The producer must supply `input_priming_samples()` before output can become
readable. This is scheduling latency, not a silence prefix:
`output_alignment_samples()` is zero, so output frame zero corresponds to input
frame zero. All streaming calls are allocation-free after `prepare()` and are
bounded by `RealtimePitchTimeConfig::max_block` and the prepared output ring.
`TimeConform::Stretch` uses the finite stream during Timeline program
compilation. The compiler materializes the source
slice at timeline rate, drives ratios at analysis boundaries, and accepts only
the exact authored target count. Offline compilation uses scalar double DSP and
a bounded deterministic conversion into the immutable float artifact, which is
then read 1:1 on the document clock. When a plugin host supplies a different
precise beat mapping, the prepared timeline adapter streams that artifact
through a separate realtime stretcher so duration follows the host without the
pitch shift that variable-rate resampling would introduce. The adapter admits
all live states against one program-wide count/byte budget and publishes the
prepared generation with its program; the callback performs no allocation.
It uses `maximum_stream_output_lag_samples()` as one conservative, fixed causal
latency for the complete admitted ratio range. Track-local conventional audio
and mixer automation are delayed by the same amount, while the graph reports
that latency for compensation of parallel non-Stretch tracks.

Live identity is the exact program publication, generation, tempo-map object,
track, clip, playback epoch, and loop pass. An identity change or discontinuity
reports an explicit gap observation while a charged per-clip FIFO preserves the
old segment through its fixed-latency cut and a bounded finalization hands off
to the reset stream. Missing/stale state, impossible ratios, backpressure, and
underflow fail closed with distinct typed status; there is no `None` or
`Resample` fallback. Host-mapped Stretch scrubbing is currently unsupported and
reports that fact explicitly. A block contains at most the two transport ranges
admitted by `TransportSnapshot`, which bounds loop tail/head and adjacent-boundary
work.

For control-thread preprocessing that must yield between bounded units, use
`FiniteStretchBuilder64` for reproducible offline artifacts. It keeps the
spectral path in double precision (the portable scalar FFT path) across the
entire render; convert to the destination float format once, after successful
completion. `FiniteStretchBuilder` remains the float/RT-oriented variant, but
cross-instance float output from platform FFT backends is only numerically
equivalent and is not a bitwise artifact contract. The caller owns stable
planar input and output buffers; `prepare()` validates each channel span and
all processor allocation geometry before the processor allocates. Output
planes must be distinct and may not overlap any unread input plane; shared
read-only input planes are allowed.
Capacity admission is typed: the 64-bit builder charges `sizeof(double)` for
each caller-owned plane before allocating processor storage.
Admission also reserves signed-counter EOF/output headroom. Synthesis carries a
bounded fractional-hop residual separately from the signed absolute position,
so long streams do not lose fractional hops as the absolute frame count grows.
Each `step()` performs at most one bounded feed,
drain, or finalize operation. Backpressure preserves the pending input span,
drains once, and retries that identical span.

Set `target_frames` to the required clip length. Completion is reported only
when exactly that many frames were written; natural output that is shorter or
longer produces `FiniteStretchFailure::output_too_short` or
`output_too_long`. A `ratio_at_input_frame` callback can define a varying
trajectory. It is evaluated at exact analysis-frame boundaries, independent of
the builder's `max_block`; EOF padding holds the callback's endpoint ratio.
The callback is part of the allocation-free step path and must be `noexcept`
and allocation-free. Timeline's control-thread program compiler owns the builder;
the playback audio callback never does.

## Character modes — an "engine per job"

`OfflineStretchOptions::character` (`StretchCharacter`) picks the algorithm voicing:

| Mode | What | Status |
|------|------|--------|
| `clean` | Peak-locked phase vocoder + material-adaptive FFT. Natural; time ≠ pitch. Best for tonal/melodic/sustained. **Default.** | Live |
| `varispeed` | Pitch + time **linked** (pure resample) + speed-scaled tape-head EQ. Tape character, *no* stretch artifacts; pitch follows tempo. | Live |
| `phase_vocoder` | Reserved character mode. Renders through the `clean` spectral path today; use `relocate_transients` for opt-in tempo-only transient grafting. | Reserved (→ clean) |
| `granular` | Reserved for grain/stutter texture. | Reserved (→ clean) |

`clean` and `varispeed` are the two production voicings today; `phase_vocoder` and
`granular` are honest scaffolds that fall back to `clean` so code written against them
keeps working as they land.

## Material-adaptive FFT window

`OfflineStretch::recommend_window(in, frames, channels, sample_rate)` analyzes the
input's transient density (crest) and low-band fraction and returns the STFT geometry
to set on the options before `prepare()`:

| Material | Window / hop | Why |
|----------|--------------|-----|
| Percussive (high crest) | `1024 / 128` | Time resolution — sharp, bright attacks (the ear-validated "drum_pl" reference) |
| Bass / low-fundamental | `8192 / 512` | Resolve closely-spaced low partials so the stretch doesn't wobble |
| Everything else | `0 / 0` (default `4096 / 512`) | Balanced |

PulpTempoSampler calls this per loop, so a drum break renders sharp and a bass line
renders stable — instead of one fixed window smearing one or the other.

```cpp
const auto w = OfflineStretch::recommend_window(in, frames, channels, sample_rate);
sizing.fft_size = w.fft_size;            // 0 keeps the default
sizing.analysis_hop = w.analysis_hop;
eng.prepare(sample_rate, channels, sizing);
```

## Tunable knobs (`OfflineStretchOptions`)

| Field | Default | Effect |
|-------|---------|--------|
| `character` | `clean` | Voicing (above) |
| `fft_size` / `analysis_hop` | `0/0` | STFT window; `0` = default, or set from `recommend_window` |
| `transient_sensitivity` | `0` (engine default) | Higher = more aggressive transient preservation |
| `formant_mode` | `preserve_original` | `follow_pitch` / `preserve_original` / `shift_independently` |
| `formant_semitones` | `0` | Used with `shift_independently` |
| `repitch_linked` | `false` | `true` = pure resample (vinyl), pitch tied to time |
| `route_noise_stn` | `false` | Route noise/residual through the STN `NoiseMorpher` (experimental; off by default because it can dull transients) |
| `relocate_transients` | `false` | Verbatim transient graft on the tempo-only spectral path (`pitch_semitones == 0`, `quality >= 1`); opt-in attack restoration |
| `quality` | `2` | `0` draft preview … `2` best |

## Presets — ship your own tweaks

`pulp/signal/stretch_preset.hpp` defines a **flat, human-editable** `StretchPreset`
(the tunable subset above) plus text (de)serialization, so a developer can save,
share, and ship a custom voicing without recompiling.

```cpp
#include <pulp/signal/stretch_preset.hpp>
using namespace pulp::signal;

// Author a preset
StretchPreset p;
p.name = "Punchy Drums";
p.character = StretchCharacter::clean;
p.fft_size = 1024; p.analysis_hop = 128;     // force the sharp percussive window
p.transient_sensitivity = 1.5f;
std::string text = preset_to_text(p);        // save this to disk / ship it

// Load a preset and apply it to options
StretchPreset loaded;
preset_from_text(text, loaded);              // tolerant: skips blanks/# comments
OfflineStretchOptions o;
apply_preset(o, loaded);                     // sets only the preset-managed fields
o.time_ratio = 1.5;                          // ratio/pitch stay the caller's

// Capture the current options back into a preset (round-trip)
StretchPreset snapshot = capture_preset(o, "My Render");
```

The text format is comment-tolerant:

```
# Pulp stretch preset
name = Punchy Drums
character = clean              # clean | varispeed | phase_vocoder | granular
fft_size = 1024
analysis_hop = 128
transient_sensitivity = 1.5
```

## A/B testing & debugging tools

The offline-stretch example (`examples/offline-stretch/`) is the measurement bench:

```bash
# Render with the material-adaptive window (the default; what the sampler does)
stretchcli in.wav out.wav --ratio 1.5 --quality 2

# Tempo-match by detected BPM, or just analyze
stretchcli in.wav out.wav --bpm-to 120
stretchcli in.wav --analyze          # JSON: detected BPM + onsets

# Manual window, pitch / formant, and vinyl
stretchcli in.wav out.wav --ratio 1.5 --fft 1024 --hop 128
stretchcli in.wav out.wav --pitch 3 --formant preserve
stretchcli in.wav out.wav --ratio 0.8 --repitch     # varispeed-style
```

The detected BPM is a whole number from 60 to 180, and it is least reliable on
swung or syncopated loops, which can read at three halves or two thirds of their
tempo, or far from it. Check it with `--analyze` before using `--bpm-to`, or pass
`--ratio` when you know the tempo. [Analysis frontends](../reference/analysis-frontends.md) lists the limits.

The Python A/B toolkit (`examples/offline-stretch/eval/`) renders candidate
configs through `stretchcli` and scores brightness, attack punch, dominant low
partial, low-frequency wobble, long-term spectral distance, and band balance
with numpy + soundfile. The older corpus helpers under
`examples/offline-stretch/tools/` remain for synthetic fixture generation and
baseline capture. To fine-tune: render the same loop with two presets / windows,
score both, listen, and keep the winner.

Quick objective check used in development — **transient crest** (peak/RMS) at 2×
stretch on a drum loop: the fixed default window scores ~11, the adaptive `1024/128`
window ~19 (sharper, more present attacks).

## See also

- [Packages: Signalsmith Stretch](packages/signalsmith-stretch.md) — the MIT alternative and when to reach for it
