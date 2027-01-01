---
name: audio-headless-debug
description: Reproduce and debug "only happens in a DAW" audio plugin bugs (cutouts, glitches, parameter-change failures) entirely offline — headless Processor scenes for DSP bugs and a standalone AudioUnit host probe for adapter/host-interaction bugs. Use when a plugin misbehaves in Logic/Live/etc. but unit tests are green.
requires:
  - tools/audio/analysis/include/pulp/audio/analysis/audio_metrics.hpp
  - tools/audio/analysis/include/pulp/audio/analysis/audio_assertions.hpp
  - tools/audio/analysis/include/pulp/audio/analysis/audio_spectrum.hpp
  - core/format/include/pulp/format/headless.hpp
---

# Debugging "only in the DAW" audio bugs headlessly

When a plugin bug reproduces in a host (Logic, Live, REAPER) but every unit
test is green, you are almost always **testing the wrong layer**. This skill is
the playbook that took a multi-day "audio cuts out when I touch a parameter"
ghost down to a deterministic, no-DAW reproduction in one session.

## The core insight: pick the layer the bug actually lives in

Pulp has two offline harnesses, and they exercise **different code paths**:

| Harness | What it drives | Misses |
|---|---|---|
| `HeadlessHost` (`pulp/format/headless.hpp`) | the `Processor` directly (DSP) | the entire format adapter, the host↔store sync, the render thread, `Globals()` parameter store |
| **Standalone AU host probe** (`AudioComponentInstanceNew` + `AudioUnitRender`) | the **real `.component`** through CoreAudio | nothing — it is the real adapter + render path |

A bug that only shows up in a DAW is, by definition, in something `HeadlessHost`
skips — the adapter, the parameter-sync, threading, or a *dynamic* DSP path the
static scene tests never hit. **Reproduce at the adapter layer first**, then
bisect downward into the Processor once you can trigger it.

## STOP — use the tools that already exist. Do not hand-roll.

These were built deliberately for exactly this. Reaching for a hand-written
`rms_db`/peak loop instead is how a −39 dB ghost ships past a lenient threshold.
**Before writing any audio reproduction or assertion, use one of these:**

| Need | Use (already built) | Where |
|---|---|---|
| Metrics from a rendered buffer (peak/RMS/dBFS, clip, silence, NaN/Inf) | `pulp::audio::analysis::analyze()` → `BufferMetrics` | `pulp/audio/analysis/audio_metrics.hpp` (link `pulp::audio-analysis`) |
| Pass/fail gates in a test | `assert_not_silent`, `assert_no_nan_inf`, `assert_rms_between`, `assert_peak_between`, `assert_frequency_near`, `assert_null_near`, `assert_channels_independent` | `pulp/audio/analysis/audio_assertions.hpp` |
| Locate a sample error or compare magnitudes | `compare_null()` reports the peak channel and frame. A NaN or infinite sample on either side fails with an infinite peak and that sample's location. `compare_magnitude_spectra()` checks RMS distance by channel. | `audio_assertions.hpp` and `audio_spectrum.hpp` |
| Fundamental-frequency check | `estimate_frequency()` / `assert_frequency_near()` | `audio_metrics.hpp` / `audio_assertions.hpp` |
| Human-readable buffer report | `summarize(metrics)` | `audio_metrics.hpp` |
| Glitch/artifact + "audio doctor" detection | `audio_artifacts.hpp`, `audio_doctor_artifacts.hpp` | `tools/audio/analysis/` |
| Check a saved latency report against aligned WAVs | `pulp audio validate doctor wet.wav --latency --reference dry.wav --reported-samples 13 --json` or MCP `pulp_audio_validate` with `operation` set to `latency` | Use unity-gain broadband noise or a single pulse with `--latency-policy marker`. Only `audio render --latency-report` observes the plug-in’s report during processing. |
| Magnitude response / THD / phase + group delay from rendered buffers | `response_relative_to_input()`, `measure_thd()`, `measure_group_delay()` (gate on `defined_at(hz)` for delay, and the stricter `phase_defined_at(hz)` for phase — a stopband reports undefined, and the accessors return NaN) | `pulp/audio/analysis/audio_spectrum.hpp` |
| Command-line: render/inspect/compare a WAV without writing C++ | **`pulp audio validate <summarize\|doctor\|compare\|assert>`** (assert checks: `no_nan_inf`, `not_silent`, `silent`, `peak_below`, `frequency_near`) | `tools/cli/cmd_audio_validate.cpp` |
| What a file's bytes declare before decoding it (container, header fields, region offsets, spec violations, decoder verdict, decode-limit fact) | **`pulp audio inspect <file> [--json]`** / `pulp::audio::inspect_audio_file_layout` | `tools/cli/cmd_audio_inspect.cpp`, `core/audio/include/pulp/audio/audio_file_layout.hpp` |
| Live per-callback metering / MIDI log / buffer-underrun capture | `pulp::inspect::AudioInspector` | `inspect/include/pulp/inspect/audio_inspector.hpp` |
| Interactive inspection from an agent session | the canonical broker/control audio capability | Control platform |

If a null check fails, repeat with
`pulp audio validate compare reference.wav candidate.wav --mode spectral --json`.
Match rates, channel counts and lengths, including the whole tail.
A polarity inversion or shifted impulse can pass spectral comparison.
Check the null report's `worst_channel` and `worst_frame` for timing errors.
If both captures are silent, spectral exits 2. Recheck the stimulus
before drawing conclusions about the processor.

For offline modal extraction, keep the compiler on the analysis side of this
table: malformed, non-finite, silent, or under-length input must fail as a typed
result before any `ModalSpec` is published. A successful extraction is a
deterministic evidence artifact, not realtime processor state or a DAW adapter
probe.

Audio Doctor aliasing and sideband operations are strict measurement paths. They
reject operation-foreign flags and empty arguments, refuse partial WAV captures,
and preserve typed exit-2 evidence. Summarize, phase and compare keep their
existing decode behavior.

Rule of thumb: if you typed `std::sqrt`, `* x[i]`, or `20.0 * log10` in a test,
stop — `analyze()` already did it correctly. The only thing you author is the
*stimulus* (what signal, what parameter motion) and the *gate*
(`assert_*(...).passed`).

## Tier 1 — headless Processor scene (DSP bugs)

For sidechain scenes, use `process_with_sidechain()` or
`render_offline_with_sidechain()`; main and sidechain remain independent buses,
and ordinary `process()` clears stale sidechain state. Use
`try_prepare_bus_layout()` for a declared layout. `BackgroundTaskLane<T>` is a
fixed-capacity prewarmed lane with ordered/latest policies and exception
containment; `AudioTap` uses the planar SPSC ring and drops whole aligned frames.

Fast, deterministic, no Apple frameworks. Use `HeadlessHost` + the offline audio
analysis helpers. Pattern (see `tests/test_scenes.cpp` in a plugin repo):

```cpp
#include <pulp/format/headless.hpp>
#include <pulp/audio/analysis/audio_metrics.hpp>
#include <pulp/audio/analysis/audio_assertions.hpp>

pulp::format::HeadlessHost host(create_my_processor);
host.prepare(48000.0, 512);
// render blocks, optionally mutating params per block via host.state().set_value(...)
auto m = pulp::audio::analysis::analyze(out_view, 48000.0);
REQUIRE(pulp::audio::analysis::assert_not_silent(m).passed);   // the gate that matters
```

For double-precision callback bugs, `HeadlessHost` has matching
`process_f64(...)` overloads and `ValidationHarness::process_buffer_f64(...)`.
Non-f64 processors still run through the default f64-to-f32 compatibility
fallback, so a headless f64 scene proves host-boundary behavior; it does not
prove the plugin has native double-precision DSP unless the descriptor opts into
`supports_f64_audio` and the processor overrides `process_f64`.

**Always use `pulp/audio/analysis` — never hand-roll `rms_db`.** `analyze()` →
`BufferMetrics`; assert with `assert_not_silent`, `assert_no_nan_inf`,
`assert_rms_between`, `assert_frequency_near`, `assert_null_near`,
`assert_channels_independent`. These encode the right thresholds (e.g. the
silence floor) so a test can't "pass" on a −39 dB ghost the way a lenient
hand-written `> -50 dB` check did.

## Tier 1b — the glitch timeline (click/dropout -> block -> work)

For "it clicks", "it drops out", "it sounds staticky on X", render the
scenario in a tracing-enabled build with per-block `process` spans stamped
with `stream_pos`/`frames`, write the WAV beside the `.pftrace`, and run
`python3 tools/audio/glitch_trace.py --wav out.wav --trace out.pftrace`. It
names the sample, the block, the block's time against its deadline and the
work nested in it. Full recipe and traps: the audio-harness skill, "Glitch
hunt". Two things a headless scene misses unless you add them: worker timing
(render real-time paced with UI edits from another thread) and host-split
callbacks (random per-callback lengths).

**A mode switch between realisations of different latency** (linear-phase vs
minimum-phase, CPU vs GPU) is a dropout plus a click if the object is swapped
at a block boundary -- the new one emits its own latency of silence. Run both
on the same input, the new one unheard until its latency and impulse history
are full, then fade at equal power; and handle
two edges explicitly: a switch before the stream has rendered anything must be
immediate (a host restoring state after prepare), and a host reset during the
warm must complete the switch, not warm again (the reset silences the old
realisation for its latency).

## Tier 2 — standalone AU host probe (adapter / host-interaction / threading bugs)

When Tier 1 is green but the DAW still fails, load the **real component** and
drive it like a host. The reference implementation is
`bendr-pulp/tools/au_host_probe.cpp` — copy and adapt it. It:

1. `AudioComponentFindNext` by `{type, subtype, manufacturer}` (read these from
   the built bundle: `PlistBuddy -c "Print :AudioComponents:0:..."`).
2. `AudioComponentInstanceNew` → `AudioUnitInitialize` with a stream format +
   `MaximumFramesPerSlice` + an input render callback that supplies a tone.
3. Renders on a **background thread** (the host's render thread) via
   `AudioUnitRender` while the **main thread** mutates a parameter — either via
   `AudioUnitSetParameter` (host path) or, to faithfully mimic the plugin's own
   editor, by fetching the `StateStore` through the editor-context property
   (`kPulpEditorContextProperty` = `'PuEd'`, struct `{Processor*, StateStore*}`)
   and running a real `pulp::state::ParameterEdit` gesture.
4. Measures per-block output peak and flags it if output dies after a change.

Build/run (the probe does **offline render to memory — no speakers**, so no
audio-etiquette concern):

```bash
cp -R build/AU/MyPlug.component ~/Library/Audio/Plug-Ins/Components/
rm -rf ~/Library/Caches/AudioUnitCache; killall -9 AudioComponentRegistrar
./build/au-host-probe   # exits non-zero if the bug reproduces
```

This is the tool to reach for whenever someone says "can we automate this
instead of me testing in Logic." It works on any Pulp AU plugin.

## Every host probe calls the shared launch guard

A probe binary that hosts a plug-in (an AU/CLAP/VST3 loader, an editor-open
or dlopen timer) must call `PULP_PROBE_GUARD();` first in `main()` and
`#include "pulp_probe_guard.h"` (`tools/probe-guard/`; link the
`pulp-probe-guard` target, or pass `-I tools/probe-guard` to a hand build).
macOS charges a process's privacy requests to its responsible process. When
that is the probe itself, an ad-hoc probe touching `/Volumes/*` shows Daniel
"would like to access files on a removable volume" again after every rebuild.
That happened on m5s on 2026-12-04 and twice on 2026-12-05, the last time from
a new probe that had no guard.

The guard asks the OS for the probe's actual responsible process
(`responsibility_get_pid_responsible_for_pid`), not the parent chain. It exits
77 when the probe is its own responsible process or when the OS gives no
answer, and otherwise runs only when:

- the responsible process is cmux, which holds the fleet's grants; or
- `PULP_PROBE_UNATTENDED=1` came from a ctest `ENVIRONMENT` property (CI's VM
  runners and the build gates start ctest over ssh, where nobody watches).
  `PULP_TEST_OFFSCREEN` does not waive it, and neither marker waives a
  self-responsible probe.

There is no override for a probe that is its own responsible process, and the
lint (`tools/scripts/probe_guard_lint.py`, ctest `probe-guard-lint`) fails any
file that names one. It also fails a C, C++ or Objective-C source under
`tools/` that defines `main()` and has `probe` in its file name or in any
directory of its path (or lives in `tools/editor-open/`) unless
`PULP_PROBE_GUARD();` is the first statement of `main()`. A guard named in a
comment or a string, placed after other code, or redefined with `#define` or
`#undef` does not count, and `tools/probe-guard/pulp_probe_guard.h` must be the
only file of that name in the repository. The `pulp` CLI's own tools
(`tools/cli/`) and the SDK smoke programs are exempt, with reasons in the lint.

**The guard cannot protect a probe binary that itself sits on `/Volumes/*`.**
When such a binary is launched self-responsibly (under `lldb --`, by
`xctrace --launch`, detached from ssh), dyld asks for Removable Volumes while
opening the executable, before `main()` runs, so the dialog appears anyway
(m5s, 2026-12-05). Never launch a probe that way at all, and prove the guard's
refusal with a test binary on the internal disk (`$TMPDIR`), never one in a
`/Volumes` build directory.

**If your probe exits 77, do not look for a way around it.** Use one of these:

- **Register it as a ctest** with `ENVIRONMENT "PULP_PROBE_UNATTENDED=1"` and run
  it through `ctest`.
- **Time a `dlopen` from Python**: `python3` with `ctypes.CDLL(path)` and
  `time.perf_counter()` around it. A signed interpreter run from the shell
  answers to cmux, and nothing new needs a grant.
- **Stage the probe's inputs off the removable volume**: copy the bundle or data
  to the internal disk (`$TMPDIR` or `~/Code/...`), so no file under `/Volumes/*`
  is touched.
- **Debug or profile a probe** by starting it as a foreground child of the cmux
  shell and attaching: `lldb -p <pid>`, or `xcrun xctrace record --attach <pid>`.
  `lldb -- probe` and `xctrace record --launch -- probe` both make the probe its
  own responsible process (the 2026-12-05 dialogs came from `xctrace --launch`),
  as does running it over ssh or detached from an ssh session.

## Step 0 — check the crash logs BEFORE any bisect

In Logic, multiple AUs share one `AUHostingServiceXPC` process. If touching
plugin A reliably kills plugin B's audio (e.g. the upstream software
instrument dies until reopened), suspect a **crash of the shared process**,
not a stall — and the guilty binary can be a *different plugin* than the one
being touched. **Before bisecting anything:**

```bash
ls -t ~/Library/Logs/DiagnosticReports/ | head    # AUHostingServiceXPC_*.ips
```

Parse the `.ips`: the `asiBacktraces` field holds the original throw-site
backtrace with the guilty image name. Two gotchas: macOS **throttles duplicate
crash reports** (repeat wedges may not write new files), and an uncaught
ObjC exception in `drawRect:` is **fatal to the whole process** (AppKit
`_crashOnException`) — one plugin's paint bug silences every plugin in the
process. A multi-day "wedge" hunt across params/DSP/GPU was solved in minutes
once the crash log was read. (SDK hardening from that incident: UTF-8-safe
`text_x_for_byte`, `ns_string_never_nil` in the CG canvas, and a `@try/@catch`
guard around the plugin-view paint.)

## The decisive measurement, not a guess

Once reproduced, the single most localizing fact for a cutout is: **is the host
still calling render, and is input vs output silent?**
- render still called + **input full, output silent** → the *plugin* is emitting
  silence (DSP or adapter), not the host muting it.
- render stops being called → the host disabled the AU (a returned error, a
  render-thread stall).

`os_log`/`runtime::log` does **not** surface from Logic's sandboxed
AUHostingService process. To watch the live render path in-host, write a
throttled trace to a **file** (`/tmp/...`) from `ProcessBufferLists` and
`tail -f` it over SSH. Better: reproduce in the probe and read state directly.

## Sweep the parameter and measure LEVEL — the move that cracks DSP bugs

The single highest-leverage diagnostic when "audio breaks when I touch a
control": **render at a sweep of STATIC values across the parameter's full
range, measure the output LEVEL at each, and toggle each related mode on/off.**
The differential pattern localizes the broken stage in one table:

```cpp
for (bool mode_on : {true, false})
  for (float v : {0.f, 3.f, 6.f, 9.f, 12.f}) {
    HeadlessHost host(create_my_processor); host.prepare(48000, 512);
    host.state().set_value(kSomeMode, mode_on); host.state().set_value(kParam, v);
    auto out = render(host, tone);
    auto m = pulp::audio::analysis::analyze(out_view, 48000);
    printf("mode=%d param=%.1f -> %.2f dBFS\n", mode_on, v, m.max_rms());
  }
```

A real worked example: "audio cuts out when I change a parameter" was NOT a
threading/adapter bug and NOT a rate-of-change latch (two wrong theories that
cost hours). The level sweep showed instantly:

```
preserve=1 pitch= 0 st -> -9 dB     preserve=0 pitch= 0 st -> -9 dB
preserve=1 pitch= 6 st -> -34 dB    preserve=0 pitch= 6 st -> -9 dB
preserve=1 pitch=7.2 st -> -39 dB   preserve=0 pitch=7.2 st -> -9 dB
```

→ a **static** level collapse confined to the formant-preserve path,
progressive with pitch. That pinned it to `SpectralEnvelopeShifter` (the
envelope correction wasn't energy-preserving, so a narrow-band tone was scaled
by the falling envelope above its peak). One sweep replaced days of guessing.

**Measure LEVEL, never only frequency.** The bug above rendered the *correct
frequency* the whole time — every existing scene checked `peak_hz` / frequency
and passed at −39 dB. `assert_frequency_near` alone is a trap; pair it with
`assert_rms_between` / `assert_not_silent`.

## Also test the rate and the toggles

Beyond the static sweep, for every continuous parameter add a **rapid-jump**
scene (change every 1–2 blocks, then settle and assert recovery) and a
**rapid-toggle** scene for booleans — these catch genuine *latching* state
(an edge handler or accumulator that self-sustains). Run the **AU host probe in
CI** gating on output staying alive across scripted parameter automation; it
exercises the adapter+render path no headless scene can.

If you discover a failure mode, add the scene to `test_scenes.cpp` AND extend
the probe so it can never regress.

## What this caught (worked examples)

- **Formant-preserve pitch-up silenced the output** (the headline bug): static
  level collapse in `SpectralEnvelopeShifter`, found by the level sweep above,
  fixed with energy-preserving normalization. Frequency-only tests missed it.
- **Param edits reverting in-host** (XY snap-back, type-in not taking): the AU
  adapter's per-block `GetParameter → store` pull clobbered UI writes. Tier-2;
  fixed by a host↔store reconcile. See `au-param-host-store-clobber`.
- **Audio-thread `AUEventListenerNotify`** stalling Logic's render thread on
  every param change. Tier-2; never call it from `ProcessBufferLists`.

## Reaching typed processor state in a headless scene

`HeadlessHost` hides the wrapped `Processor` behind the generic interface, so a
scene can normally only observe the output buffers + the param store. When a bug
lives in internal state the output doesn't directly expose — a gain-reduction
meter, an event-count/ring, a voice-allocation table — use
`HeadlessHost::processor_as<T>()` to recover the concrete pointer and assert that
state after a scripted block:

```cpp
auto* comp = host.processor_as<MyCompressor>();
REQUIRE(comp);                       // null if the dynamic type doesn't match
run_scene(host, scene);
REQUIRE(comp->gain_reduction_db() > 0.0f);   // internal state, not just output
```

`processor()` returns the base `Processor*`; `processor_as<T>()` is a checked
`dynamic_cast` (null on mismatch). Lets a scene pin a regression at the source
instead of inferring it from a downstream silence.

## The StateStore must outlive the Processor

`HeadlessHost` declares its `state::StateStore` before its
`std::unique_ptr<Processor>`, so the store is destroyed *after* the Processor.
That order is load-bearing, not incidental: `Processor::state()` dereferences a
pointer into the host, and a Processor may follow it from its destructor and from
any worker thread that destructor is about to `join()`.

If you write a headless scene around a Processor that owns a background thread,
this is what keeps `~Processor` from joining that thread against a freed store. It
crashes only on teardown, only sometimes, so a scene that "passes" a hundred times
can still be wrong. `test/test_store_lifetime.cpp` pins the ordering.

## A file that "cannot decode" may be a ceiling, not corruption

`validate summarize` decodes through `read_audio_file`; for FLAC/MP3/Ogg that
path enforces the format registry's `DecodeLimits` (2^30 frames, 64 channels,
4 GiB of float output) and refuses a header past them, naming the limit on
stderr. Run `pulp audio inspect` first on any large or suspicious file: it
reads the header window only and tells you whether the decoder would accept
the layout and which ceiling it would hit.
For WAV the ceilings bind the frames the file holds, never a larger count its
header declares: a cut-off WAV decodes the whole frames present and reports
`truncated`, and `pulp audio inspect` shows both counts ("header declares N").
A short decode of a WAV is therefore truncation, not a codec fault.

## Latency evidence lives in the analysis lib, not the scene

If a headless scene needs to prove a processor's *reported* latency against the
delay in its output, do not hand-roll the measurement. `pulp::audio-analysis`
(`latency_evidence.hpp`) has the pure evaluators — delayed-null and marker-offset
— plus the evidence schema that the test harness, the `pulp` CLI, and MCP all
serialize. Calling them keeps a scene's verdict identical to what CI and an agent
would conclude from the same audio.

They refuse rather than guess: silence, an output that is not a delayed copy of
the input, an integer-sample-periodic stimulus, and a report that moved
mid-render all come back `inconclusive`. See the `audio-harness` skill for the
full list and the stimulus each policy needs.

## The spectral analyzers throw — and the throw is the feature

`measure_aliasing`, `measure_thd` and `measure_modulation_sidebands` reject inputs they would otherwise report a
confident number for. Catch the exception or size the arguments correctly; do not
read the refusal as a tooling bug.

The one that surprises people is the bass wall. `measure_aliasing` only models an
alias site where a *requested* harmonic crosses Nyquist, so with the default
`num_harmonics = 64` at 48 kHz, a fundamental below ~375 Hz models no alias site
at all. It used to answer "clean" — a naive, maximally aliased saw read −200 dB
and passed a −100 dBc gate, because "no aliases among the zero places I looked"
is technically true. **Size `num_harmonics` from the sample rate**, not from a
default: it needs `fundamental_hz * num_harmonics >= nyquist`.

`measure_thd` refuses silence (a dead processor otherwise reads THD 0 and passes
`thd < 1%`), a buffer shorter than `fft_length` (the old zero-pad made a clean
sine read −48.7 dB against a truth of −176.7, and recorded `coherent = true`),
and a fundamental at or above Nyquist.

## Measuring pitch of a dense signal — `estimate_pitch`, not `estimate_frequency`

Debugging a pitch or tuning bug (VCO drift, DCO quantization, a detuned voice)?
`estimate_frequency` is zero-crossing and locks to a harmonic on any real
oscillator — it will send you chasing a phantom octave error. Use
`estimate_pitch` / `track_pitch` (`pitch_track.hpp`): projection-refined,
sub-cent, and it refuses noise/silence rather than reporting a wrong pitch.
`track_pitch` gives the `f0(t)` trajectory for drift/jitter analysis.

It also **recovers the true fundamental when a harmonic is the loudest partial**
(a rolled-off or resonant oscillator whose 2nd/3rd/… partial dominates the FFT
peak) by descending to the lowest subharmonic that carries real energy at its own
fundamental — so on a bright oscillator it no longer certifies a confident octave
error. **Give it a long enough window on low notes**, though: the subharmonic tooth
test uses a leakage-aware floor, and over a SHORT window (few periods of a bass
note) a genuinely faint fundamental falls below the window's own spectral-leakage
floor and can't be resolved — so use n≈2^15, not a 4096-sample frame, when debugging
a low-note tuning/drift issue (a fixed floor there used to read a confident octave
DOWN on a plain saw; fixed 2026-07). One honest exception to trust when you see it:
a genuine MISSING fundamental (energy only at 2·f0/3·f0, nothing at f0) reports the
loudest PRESENT partial (2·f0), not a fabricated f0 — that octave-up reading is the
truth about the signal, not an analyzer bug. See the audio-harness `estimate_pitch`
section for the algorithm detail.

## Never gate on `detection_floor_db`

It is a ~2σ bound that assumes a **white** residual. Aliases are discrete tones,
so the assumption fails exactly where the number is most tempting, and asserting
it is the analyzer grading its own homework. Its one legitimate use is deciding
whether a reading is conclusive at all — a gate is trustworthy only while the
measured value clears the floor.

**Prove a floor with a negative control instead**: a fixture whose alias content
is zero by construction must read collapsed, and injected impurities of known
level must come back at that level. That is evidence; the derived number is an
assumption. `tone_residual_db` is the projection path and sidesteps window
leakage entirely — prefer it to reading a windowed spectrum near a loud tone, and
note that kaiser's deep floor holds near the tone but not at bins 1–3, where the
DC-removal pedestal dominates regardless of window.

## Reproducing a stuck note: `request_panic` is serviced by `HeadlessHost`

`HeadlessHost` services `Processor::request_panic()` before every block, so a
hung-note bug can be reproduced and its fix asserted without a DAW: hold a
note, call `request_panic()`, and the next block is silent (the plug-in's
`on_panic()` ran) and, when the descriptor declares `produces_midi`, `midi_out`
carries note-offs for the notes the plug-in left held plus the channel panic
messages. A processor with no MIDI output gets the voice reset only. The CLAP, VST3,
AU v2, AU v3 and standalone adapters service requests too, but LV2, AAX and the
web adapters do not (`panic_capabilities().serviced` is false there), and a
headless result says nothing about how a DAW routes the MIDI that comes out. Test:
`test/test_midi_panic_processor.cpp`.

## Look at the capture: `pulp audio spectrogram` / `pulp audio waveform`

Once a scene or probe has written a WAV, an agent can see it instead of
reading summaries: `pulp audio spectrogram out.wav --png out.png --scale log`
and `pulp audio waveform out.wav --png wave.png` draw a PNG with axes and a
burned-in footer (basename, SHA-256 prefix, settings, tool version) and write
a `pulp.audio.image.v1` sidecar beside it. The rasterizers are in
`tools/audio/analysis` (`spectrogram_raster.hpp`, `waveform_raster.hpp`) and
every stage is a pure function, so a test can assert on a grid or a column
without rendering a file.

Two rules:

- **Display only, never a gate.** The sidecar says `display_only: true` and
  nothing in it is read by an analyzer, a detector or a verdict. A bright
  pixel is a peak-hold over bins and frames through the window's leakage
  skirt; for a number, use the spectral analyzers above.
- **Nothing is normalized.** Float above 0 dBFS draws clamped with a red
  marker and the sidecar's `true_peak` carries the unclamped sample peak, so a
  hot capture is visible as hot rather than quietly rescaled.

