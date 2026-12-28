// The smallest real .clap: one processor behind Pulp's CLAP entry, built as a
// loadable module so test_clap_unload.cpp can close it.
#include <pulp/format/clap_entry.hpp>

namespace {

class UnloadProbeProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Unload Probe";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.clap-unload";
        d.version = "1.0.0";
        d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
        return d;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    // A change to report, so the test can see the unsaved-state check run.
    void prepare(const pulp::format::PrepareContext&) override {
        flag_state_dirty();
    }
    void process(pulp::audio::BufferView<float>& out, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        out.clear();
    }
};

std::unique_ptr<pulp::format::Processor> create_unload_probe() {
    return std::make_unique<UnloadProbeProcessor>();
}

} // namespace

PULP_CLAP_PLUGIN(create_unload_probe)
