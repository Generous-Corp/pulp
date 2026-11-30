#pragma once

// PulpTranspose — a MIDI 1 effect: shifts note attacks and poly pressure,
// releases each note at the pitch it sounded, and passes other events through.
//
// A `PluginCategory::MidiEffect` processor takes no audio and produces none;
// its whole contract is `midi_in` -> `midi_out`. On AU v2 it packages as `aumi`
// (kAudioUnitType_MIDIProcessor) and appears in a host's MIDI-FX slot.

#include <pulp/format/processor.hpp>
#include <pulp/midi/buffer.hpp>
#include <pulp/midi/held_pitch_transpose.hpp>
#include <pulp/state/store.hpp>

#include <memory>

namespace pulp::examples::transpose {

class TransposeProcessor : public pulp::format::Processor {
public:
    static constexpr pulp::state::ParamID kSemitones = 1;
    static constexpr pulp::state::ParamID kOctaves = 2;

    // Reads its parameters once per block, so it opts out of per-point
    // automation: the VST3, AU v2 and CLAP adapters then write each
    // automated parameter once per block and dense automation costs nothing.
    bool wants_sample_accurate_parameters() const override {
        return false;
    }

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "PulpTranspose",
            .manufacturer = "Pulp",
            .bundle_id = "com.pulp.transpose",
            .version = "0.1.0",
            .category = pulp::format::PluginCategory::MidiEffect,
            // A MIDI effect declares no audio buses.
            .input_buses = {},
            .output_buses = {},
            .accepts_midi = true,
            .produces_midi = true,
        };
    }

    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter({
            .id = kSemitones,
            .name = "Semitones",
            .unit = "",
            .range = {-12.0f, 12.0f, 0.0f, 1.0f},
        });
        store.add_parameter({
            .id = kOctaves,
            .name = "Octaves",
            .unit = "",
            .range = {-3.0f, 3.0f, 0.0f, 1.0f},
        });
    }

    void prepare(const pulp::format::PrepareContext&) override {}
    void release() override {
        transpose_.reset();
    }
    void on_panic(pulp::format::PanicMode) override {
        transpose_.reset();
    }

    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer& midi_in, pulp::midi::MidiBuffer& midi_out,
                 const pulp::format::ProcessContext& context) override {
        const int shift = static_cast<int>(state().get_value(kSemitones)) +
                          12 * static_cast<int>(state().get_value(kOctaves));

        if (context.reset_requested)
            transpose_.queue_releases();
        transpose_.process(midi_in, midi_out, shift);

        // SysEx travels in its own sidecar and is never transposed.
        for (const auto& sysex : midi_in.sysex()) {
            midi_out.add_sysex_copy(sysex.data.data(), sysex.data.size(),
                                    sysex.sample_offset, sysex.timestamp);
        }
    }

  private:
    pulp::midi::HeldPitchTranspose<> transpose_{
        {.range_policy = pulp::midi::HeldPitchRangePolicy::Clamp, .transpose_poly_pressure = true}};
};

inline std::unique_ptr<pulp::format::Processor> create_transpose() {
    return std::make_unique<TransposeProcessor>();
}

} // namespace pulp::examples::transpose
