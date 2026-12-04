// An editor package built on pulp::vellum::editor_factory<> gets its processor's
// editor prewarm serviced by Vellum's background worker, without linking the
// scripted editor package. Format adapters request the prewarm when a host
// instantiates the plug-in, before any editor factory exists, so the scheduler
// has to be installed by the image itself.

#include <catch2/catch_test_macros.hpp>
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/vellum/editor.hpp>

#include <vellum/view/scripted_ui_prewarm.hpp>

#include <chrono>
#include <string>
#include <thread>

namespace {

// Larger than the bytecode cache's size floor, and unique to this test.
std::string prewarmed_script() {
    std::string source = "var prewarmedByEditorFactory = 1;\n";
    for (int i = 0; i < 400; ++i)
        source += "function editorFactoryPrewarm" + std::to_string(i) + "(a, b) { return a + b + " +
                  std::to_string(i) + "; }\n";
    return source;
}

class Processor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor descriptor;
        descriptor.bundle_id = "test.vellum.editor-factory-prewarm";
        descriptor.name = "Editor factory prewarm";
        return descriptor;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    EditorPrewarm editor_prewarm() const override { return {{script}, {}}; }
    std::string script = prewarmed_script();
};

} // namespace

TEST_CASE("An editor-factory package has its editor prewarm serviced off the main thread",
          "[pulp-vellum][editor-prewarm]") {
    pulp::format::detail::reset_editor_prewarm_requests_for_tests();
    Processor processor;
    const auto before = ::vellum::view::scripted_ui_prewarm_stats();

    // The request a CLAP/VST3/AU adapter makes at instantiation. Nothing in
    // this executable links the scripted editor package or creates a factory.
    REQUIRE(pulp::format::request_editor_prewarm(processor));

    REQUIRE(::vellum::view::wait_for_scripted_ui_prewarm(std::chrono::seconds(20)));
    const auto after = ::vellum::view::scripted_ui_prewarm_stats();
    CHECK(after.requests == before.requests + 1);
    CHECK(after.scripts_compiled == before.scripts_compiled + 1);
}
