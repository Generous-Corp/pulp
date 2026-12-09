#include <pulp/audio/analysis/audio_artifacts.hpp>
#include <pulp/audio/audio_file.hpp>
#include <pulp/format/headless.hpp>
#include <pulp/host/plugin_slot.hpp>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <memory>
#include <string_view>
#include <utility>

namespace {

using namespace pulp;

constexpr int kSampleRate = 48000;
constexpr int kBlockSize = 128;
constexpr int kFrames = 24000;

class HostedTone final : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor result;
        result.category = format::PluginCategory::Instrument;
        result.input_buses.clear();
        result.output_buses = {{"Audio Out", 2}};
        result.accepts_midi = true;
        return result;
    }

    void define_parameters(state::StateStore&) override {}

    void prepare(const format::PrepareContext& ctx) override {
        slot->set_preferred_channel_layout(ctx.input_channels, ctx.output_channels);
        slot->set_host_settings({.process_mode = format::ProcessMode::Offline});
        prepared = slot->prepare(ctx.sample_rate, ctx.max_buffer_size);
    }

    void process(audio::BufferView<float>& output, const audio::BufferView<const float>& input,
                 midi::MidiBuffer& midi_in, midi::MidiBuffer& midi_out,
                 const format::ProcessContext& ctx) override {
        slot->process(output, input, midi_in, midi_out, no_parameter_events_, ctx.num_samples);
    }

    std::unique_ptr<host::PluginSlot> slot;
    bool prepared = false;

  private:
    state::ParameterEventQueue no_parameter_events_;
};

} // namespace

int main(int argc, char** argv) {
    const std::string_view stimulus = argc == 5 ? argv[4] : "";
    if (stimulus != "note" && stimulus != "no-note") {
        std::cerr << "usage: pulp-tone-clap-render-probe <PulpTone.clap> <out.wav> <metrics.json>"
                     " <note|no-note>\n";
        return 2;
    }

    auto loaded = pulp::host::PluginSlot::load_exact({argv[1], {"clap", "com.pulp.tone"}});
    auto* slot = std::get_if<std::unique_ptr<pulp::host::PluginSlot>>(&loaded.value);
    if (slot == nullptr || !*slot) {
        std::cerr << "Could not load the PulpTone CLAP descriptor\n";
        return 1;
    }

    pulp::format::HeadlessHost harness([]() -> std::unique_ptr<pulp::format::Processor> {
        return std::make_unique<HostedTone>();
    });
    auto& tone = static_cast<HostedTone&>(*harness.processor());
    tone.slot = std::move(*slot);
    harness.prepare(kSampleRate, kBlockSize, 0, 2);
    if (!tone.prepared) {
        std::cerr << "Could not prepare PulpTone for offline processing\n";
        return 1;
    }

    pulp::audio::Buffer<float> audio(2, kFrames);
    audio.clear();
    const pulp::audio::BufferView<const float> input;
    pulp::midi::MidiBuffer midi_in, midi_out;
    for (int frame = 0; frame < kFrames; frame += kBlockSize) {
        midi_in.clear();
        if (frame == 0 && stimulus == "note")
            midi_in.add(pulp::midi::MidiEvent::note_on(0, 69, 100));
        auto block = audio.view().slice(frame, std::min(kBlockSize, kFrames - frame));
        harness.process(block, input, midi_in, midi_out);
        if (tone.slot->process_status() != pulp::host::PluginSlot::ProcessStatus::ok) {
            std::cerr << "PulpTone CLAP processing failed at frame " << frame << '\n';
            return 1;
        }
    }
    tone.slot->release();

    pulp::audio::AudioFileData wav;
    wav.sample_rate = kSampleRate;
    for (std::size_t index = 0; index < audio.num_channels(); ++index) {
        const auto channel = audio.channel(index);
        wav.channels.emplace_back(channel.begin(), channel.end());
    }
    if (!pulp::audio::write_wav_file(argv[2], wav, pulp::audio::WavBitDepth::Float32)) {
        std::cerr << "Could not write PulpTone WAV\n";
        return 1;
    }

    std::ofstream metrics(argv[3]);
    metrics << pulp::test::audio::metrics_to_json(pulp::test::audio::analyze(audio, kSampleRate),
                                                  stimulus)
            << '\n';
    metrics.close();
    if (!metrics) {
        std::cerr << "Could not write PulpTone render metrics\n";
        return 1;
    }
    return 0;
}
