# Dettato source-only port manifest

This is an inspection and implementation boundary for the future Pulp port. It
does not contain model weights, converted checkpoints, or a build target.

## Upstream pin

- Repository: `https://github.com/0xShug0/audio.cpp`
- Revision inspected: `6c13bcf2e8a4a254628cfe851fc9b3bedb7c0df6`
- Checkout used for inspection: `/Volumes/Atelier/Code/agent-worktrees/audio-cpp-dettato`
- CMake registration: `CMakeLists.txt:2070-2077`

## Keep in the port

These files form the pitched-note transcription path and the output adapter:

| Upstream path | Port role | Required treatment |
|---|---|---|
| `src/community_models/dettato/transcriber.cpp` | Harmonic window inference and note maps | Keep pitched inference; expose note candidates without instrument grouping. |
| `src/community_models/dettato/note_repair.cpp` | Evidence features and note repair | Keep repair and confidence as model facts. Do not treat confidence as played loudness. |
| `src/community_models/dettato/frontend.cpp` | Harmonic frontend | Keep only `HarmonicFrontend`; omit `DrumFrontend`. |
| `src/community_models/dettato/gru.cpp` | Shared GRU implementation | Keep only if required by transcriber or note repair after dependency tracing. |
| `src/community_models/dettato/assets.cpp` | Native tensor binding | Keep transcriber and evidence bindings; remove `grouper` and `drums` resource opens and binding functions. |
| `src/community_models/dettato/pipeline.cpp` | Orchestration | Rewrite to run pitched transcription plus note repair only. Add 0.5 seconds of leading silence before inference and subtract exactly 0.5 seconds from returned note times, clamping at zero. |
| `src/community_models/dettato/session.cpp` | Offline task adapter | Map repaired notes to `TaskResult.notes` and the existing standard MIDI writer. Preserve JSON facts for counts and confidence; do not emit grouping or drum fields. |
| `include/engine/community_models/dettato/{assets,frontend,gru,note_repair,pipeline,session,transcriber}.h` | Declarations for retained code | Copy only declarations needed by the retained pitched path. |

## Leave out

These files are deliberately excluded from the first Pulp port:

- `src/community_models/dettato/grouper.cpp` and `include/engine/community_models/dettato/grouper.h`: instrument namer, track grouping, and grouping decoder.
- `src/community_models/dettato/drums.cpp` and `include/engine/community_models/dettato/drums.h`: drum-kit and orchestral drum experts.
- Drum-only portions of `assets.cpp`, `frontend.cpp`, `pipeline.cpp`, and
  `session.cpp`, including `drums`/`grouper` resource families and their output
  fields.

## Required transformations before implementation is claimed

1. **Timing:** prepend 0.5 seconds of zero samples before frontend/inference;
   subtract the same offset from every onset and offset, clamp negative values,
   and add a regression fixture proving a note at the original t=0 remains at
   t=0.
2. **Velocity:** derive `NoteEvent.velocity` from measured input loudness at the
   note region. The Dettato confidence/velocity bins are retained as evidence,
   not presented as played loudness.
3. **Resampling:** replace `audio::resample_mono_soxr_or_linear` with an
   approved non-LGPL resampler. The documented linear fallback is not an
   equivalence path and must not be used for a quality claim.
4. **Process boundary:** keep Dettato in a separate helper executable because
   audio.cpp carries its own ggml copy. `pulp-audio` must communicate through
   the helper contract and never link that ggml copy into the core audio
   library.
5. **Comparison:** rerun the known Dettato clips and compare the retained path
   against the original at this exact upstream revision before reporting parity.
6. **Bass gate:** run a real-bass test from a lead-approved, product-compatible
   dataset before any release or quality claim. The current report has no bass
   result.

## Current evidence boundary

This manifest records source inspection only. No upstream weights were
downloaded or opened, no audio.cpp build was run, and no port runtime or quality
result is claimed.
