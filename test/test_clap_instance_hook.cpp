// A CLAP instance announces its plug-in's bundle to the runtime's plug-in
// instance hooks before its Processor exists. In a Vellum-UI tree GPU audio's
// hook registers Dawn's bootstrap for that bundle, so the process's bootstrap
// record names the plug-in, not an unnamed registration.

#include <catch2/catch_test_macros.hpp>

#include <pulp/format/clap_entry.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/runtime/plugin_instance_hooks.hpp>
#include <pulp/state/store.hpp>

#include <clap/clap.h>

#if defined(PULP_TEST_DAWN_FROM_PROVIDER)
#include "detail/provider_dawn_bootstrap.hpp"

#include <vellum/graphics/dawn_bootstrap.hpp>
#endif

#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace pulp;
using namespace pulp::format;

namespace {

constexpr const char* kPluginId = "com.pulp.test.clap-instance-hook";

std::vector<std::string> g_announced;
// What the hooks had been told when each Processor was constructed.
std::vector<std::vector<std::string>> g_announced_at_construction;

void record_announcement(std::string_view bundle_id) noexcept {
    g_announced.emplace_back(bundle_id);
}

class InstanceHookProbe : public Processor {
  public:
    InstanceHookProbe() {
        g_announced_at_construction.push_back(g_announced);
    }
    PluginDescriptor descriptor() const override {
        PluginDescriptor d;
        d.name = "InstanceHookProbe";
        d.manufacturer = "PulpTest";
        d.bundle_id = kPluginId;
        d.version = "1.0.0";
        d.category = PluginCategory::Effect;
        d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
        return d;
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const ProcessContext&) override {}
};

std::unique_ptr<Processor> make_probe() {
    return std::make_unique<InstanceHookProbe>();
}

#if defined(PULP_TEST_DAWN_FROM_PROVIDER)
// A plug-in using GPU audio links the unit that installs GPU audio's hook; this
// test reaches it the same way, through the function every GPU-audio device
// path calls.
[[maybe_unused]] bool (*volatile g_keep_gpu_audio_hook)(std::string*) =
    &pulp::gpu_audio::detail::ensure_provider_dawn_bootstrap;
#endif

} // namespace

PULP_CLAP_PLUGIN(make_probe)

TEST_CASE("A CLAP instance announces its bundle before its Processor is constructed",
          "[clap][instance-hook]") {
    REQUIRE(runtime::add_plugin_instance_hook(&record_announcement));
    REQUIRE(clap_entry.init("test"));
    auto* factory =
        static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    const auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);
    // Describing the plug-in for a scan is not an instance.
    CHECK(g_announced.empty());

    const clap_plugin_t* plugin = factory->create_plugin(factory, nullptr, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));
    CHECK(g_announced == std::vector<std::string>{kPluginId});
    REQUIRE_FALSE(g_announced_at_construction.empty());
    CHECK(g_announced_at_construction.back() == std::vector<std::string>{kPluginId});

#if defined(PULP_TEST_DAWN_FROM_PROVIDER)
    // GPU audio's hook registered Dawn's bootstrap for the plug-in. A second
    // registration that names another Dawn revision is refused, and the refusal
    // names the bundle that owns the process's proc table.
    std::string error;
    const vellum::graphics::DawnBootstrap probe{
        .abi_version = vellum::graphics::kDawnBootstrapAbiVersion,
        .callback = [](const vellum::graphics::DawnBootstrapRequest&, void*, std::string*) {
            return vellum::graphics::DawnBootstrapResult::failed;
        },
        .context = nullptr};
    CHECK_FALSE(vellum::graphics::register_dawn_bootstrap_for_bundle(
        "com.pulp.test.other-bundle", probe, "not-this-process-revision", &error));
    INFO("refusal: " << error);
    CHECK(error.find(std::string("bundle ") + kPluginId) != std::string::npos);
#endif
    plugin->destroy(plugin);
}

namespace {

std::vector<int> g_order;
void first_hook(std::string_view) noexcept {
    g_order.push_back(1);
}
void second_hook(std::string_view) noexcept {
    g_order.push_back(2);
}

} // namespace

TEST_CASE("Plug-in instance hooks run once each, in registration order",
          "[runtime][instance-hook]") {
    REQUIRE(runtime::add_plugin_instance_hook(&first_hook));
    REQUIRE(runtime::add_plugin_instance_hook(&second_hook));
    REQUIRE(runtime::add_plugin_instance_hook(&first_hook));
    CHECK_FALSE(runtime::add_plugin_instance_hook(nullptr));
    runtime::notify_plugin_instance_created("com.pulp.test.order");
    CHECK(g_order == std::vector<int>{1, 2});
}
