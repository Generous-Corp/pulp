#pragma once

#include <pulp/midi/message.hpp>
#include <pulp/state/parameter.hpp>

#include <cstdint>
#include <span>
#include <vector>

namespace pulp::test::audio {

// ── Event scripts ───────────────────────────────────────────────────────
// Scripts schedule events at absolute frame positions within a render.
// RenderScenario (the layer above) translates them to per-block offsets,
// so a script is partition-independent by construction; see
// render_scenario.hpp for the exact application semantics.

/// One scheduled parameter change: `value` is applied to the StateStore at
/// the start of the host block containing `frame` (block-quantized, align
/// `frame` to a common multiple of the tested block sizes when a scenario
/// must be partition-invariant).
struct ParamStep {
    pulp::state::ParamID id = 0;
    std::int64_t frame = 0;
    float value = 0.0f;
};

/// One scheduled MIDI event. `event.sample_offset` is ignored; the
/// scenario rewrites it to `frame - block_start` (sample-accurate).
struct MidiScriptEvent {
    std::int64_t frame = 0;
    pulp::midi::MidiEvent event;
};

/// Stepped automation: `values[k]` applied at
/// `start_frame + k * interval_frames`. `interval_frames` must be >= 1.
std::vector<ParamStep> make_stepped_automation(pulp::state::ParamID id,
                                               std::span<const float> values,
                                               std::int64_t start_frame,
                                               std::int64_t interval_frames);

/// Note-on at `on_frame`, note-off at `off_frame` (omit the off event by
/// passing `off_frame < 0`).
std::vector<MidiScriptEvent> make_note_script(std::uint8_t note, std::uint8_t velocity,
                                              std::int64_t on_frame, std::int64_t off_frame = -1,
                                              std::uint8_t channel = 0);

} // namespace pulp::test::audio
