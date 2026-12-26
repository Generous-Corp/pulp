// The smallest WebCLAP instrument: a sine while a key is down.
//
// Not a demo and never published. It is Pulp's own plug-in with no audio input,
// so the host proofs have an instrument that no external repository can break
// (see packages/pulp-web-player/test/wclap-processor-sound.mjs).
#include <pulp/format/clap_entry.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/web/wclap_adapter.hpp>

#include <cmath>
#include <memory>

namespace {

class TestToneProcessor : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "TestTone",
            .manufacturer = "Pulp",
            .bundle_id = "com.pulp.test-tone",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Instrument,
            .input_buses = {},
            .output_buses = {{"Audio Out", 2}},
            .accepts_midi = true,
        };
    }

    void define_parameters(pulp::state::StateStore&) override {}

    void prepare(const pulp::format::PrepareContext& context) override {
        step_ = 440.0f * 6.2831853f / static_cast<float>(context.sample_rate);
    }

    void process(pulp::audio::BufferView<float>& output,
                 const pulp::audio::BufferView<const float>&, pulp::midi::MidiBuffer& midi_in,
                 pulp::midi::MidiBuffer&, const pulp::format::ProcessContext&) override {
        for (const auto& event : midi_in) {
            if (event.is_note_on())
                ++held_;
            else if (event.is_note_off() && held_ > 0)
                --held_;
        }
        for (std::size_t i = 0; i < output.num_samples(); ++i) {
            const float value = held_ ? 0.25f * std::sin(phase_) : 0.0f;
            phase_ = std::fmod(phase_ + step_, 6.2831853f);
            for (std::size_t c = 0; c < output.num_channels(); ++c)
                output.channel(c)[i] = value;
        }
    }

  private:
    float step_ = 0.0f;
    float phase_ = 0.0f;
    int held_ = 0;
};

std::unique_ptr<pulp::format::Processor> create_test_tone() {
    return std::make_unique<TestToneProcessor>();
}

} // namespace

PULP_WCLAP_PLUGIN(create_test_tone)
