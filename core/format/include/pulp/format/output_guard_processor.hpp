#pragma once

#include <pulp/audio/output_guard.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/state/store.hpp>

#include <algorithm>
#include <cstddef>

namespace pulp::format {

/// Optional stereo end-of-graph guard. Hosts can publish its state store using
/// the same parameter schema and control operations as other processors.
class OutputGuardProcessor final : public Processor {
  public:
    static constexpr state::ParamID kCeiling = 1;

    PluginDescriptor descriptor() const override {
        return {
            .name = "Output Guard",
            .manufacturer = "Pulp",
            .bundle_id = "com.pulp.output-guard",
            .version = "1.0.0",
            .category = PluginCategory::Effect,
            .input_buses = {{"Audio In", 2}},
            .output_buses = {{"Audio Out", 2}},
            .accepts_midi = false,
            .produces_midi = false,
            .tail_samples = 0,
        };
    }

    void define_parameters(state::StateStore& store) override {
        constexpr audio::OutputGuardSettings defaults;
        store.add_parameter({
            .id = kCeiling,
            .name = "Ceiling",
            .unit = "linear",
            .range = {0.01f, defaults.runaway_level, defaults.ceiling},
            .automatable = false,
        });
    }

    void prepare(const PrepareContext& context) override {
        prepared_ = guard_.prepare(context.sample_rate);
    }

    bool has_editor() const override {
        return false;
    }

    bool wants_sample_accurate_parameters() const override {
        return false;
    }

    void process(audio::BufferView<float>& output, const audio::BufferView<const float>& input,
                 midi::MidiBuffer&, midi::MidiBuffer&, const ProcessContext& context) override {
        if (!prepared_) {
            output.clear();
            return;
        }

        if (context.reset_requested)
            guard_.reset();

        for (std::size_t channel = 0; channel < output.num_channels(); ++channel) {
            auto dest = output.channel(channel);
            std::size_t copied = 0;
            if (channel < input.num_channels()) {
                const auto source = input.channel(channel);
                copied = std::min(source.size(), dest.size());
                if (copied != 0 && source.data() != dest.data())
                    std::copy_n(source.data(), copied, dest.data());
            }
            if (copied < dest.size())
                std::fill(dest.begin() + copied, dest.end(), 0.0f);
        }
        (void)guard_.set_ceiling(state().get_value(kCeiling));
        guard_.process(output);
    }

  private:
    audio::OutputGuard guard_;
    bool prepared_ = false;
};

} // namespace pulp::format
