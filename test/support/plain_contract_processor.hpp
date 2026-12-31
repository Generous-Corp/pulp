#pragma once

// A processor and a tool-window panel with nothing in them, for tests of the
// standalone's editor window.

#include <pulp/format/processor.hpp>
#include <pulp/format/standalone_panel.hpp>

#include <string>
#include <vector>

namespace pulp::test_support {

class PlainContractProcessor final : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor d;
        d.name = "Plain";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.plain-contract";
        d.version = "1.0.0";
        return d;
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>& out, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const format::ProcessContext&) override {
        out.clear();
    }
};

/// Counts its toggles and records each window it was handed.
class CountingPanel final : public format::StandalonePanel {
  public:
    int toggles = 0;
    std::vector<bool> had_window;

    std::string menu_title() const override {
        return "Typing";
    }
    char shortcut() const override {
        return 'k';
    }
    bool toggle() override {
        ++toggles;
        return true;
    }
    bool is_visible() const override {
        return false;
    }
    void set_primary_window(void* window) override {
        had_window.push_back(window != nullptr);
    }
    void drain_midi_into(midi::MidiBuffer&, int) noexcept override {}
    void shutdown() noexcept override {}
};

} // namespace pulp::test_support
