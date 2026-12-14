// The CLAP adapter publishes the processor's runtime context, with the name
// and version the clap_host reports, before the first call into the processor.

#include <catch2/catch_test_macros.hpp>

#include <pulp/format/clap_entry.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/runtime_context.hpp>
#include <pulp/state/store.hpp>

#include <clap/clap.h>

#include <memory>

using namespace pulp;
using namespace pulp::format;

namespace {

constexpr const char* kPluginId = "com.pulp.test.clap-runtime-context";

struct FirstCallbackSeen {
    int calls = 0;
    bool had_context = false;
    RuntimeContext context;
};
FirstCallbackSeen g_seen;

// The first descriptor() call comes from the scan-time probe that builds the
// plug-in's CLAP descriptor.
struct ScanSeen {
    bool called = false;
    bool had_context = false;
    RuntimeContext context;
};
ScanSeen g_scan_seen;

class ClapRuntimeContextProbe : public Processor {
  public:
    PluginDescriptor descriptor() const override {
        if (!g_scan_seen.called) {
            g_scan_seen.called = true;
            g_scan_seen.had_context = has_runtime_context();
            g_scan_seen.context = runtime_context();
        }
        PluginDescriptor d;
        d.name = "ClapRuntimeContextProbe";
        d.manufacturer = "PulpTest";
        d.bundle_id = kPluginId;
        d.version = "1.0.0";
        d.category = PluginCategory::Effect;
        d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
        d.accepts_midi = false;
        return d;
    }
    void define_parameters(state::StateStore&) override {
        if (g_seen.calls++ == 0) {
            g_seen.had_context = has_runtime_context();
            g_seen.context = runtime_context();
        }
    }
    void prepare(const PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const ProcessContext&) override {}
};

std::unique_ptr<Processor> make_probe() {
    return std::make_unique<ClapRuntimeContextProbe>();
}

const void* host_get_extension(const clap_host_t*, const char*) {
    return nullptr;
}
void host_noop(const clap_host_t*) {}

clap_host_t make_host(const char* name, const char* version) {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION;
    host.host_data = nullptr;
    host.name = name;
    host.vendor = "PulpTest";
    host.url = "";
    host.version = version;
    host.get_extension = host_get_extension;
    host.request_restart = host_noop;
    host.request_process = host_noop;
    host.request_callback = host_noop;
    return host;
}

void init_and_destroy(const clap_host_t* host) {
    auto* factory =
        static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    REQUIRE(factory != nullptr);
    const auto* desc = factory->get_plugin_descriptor(factory, 0);
    REQUIRE(desc != nullptr);
    const clap_plugin_t* plugin = factory->create_plugin(factory, host, desc->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));
    plugin->destroy(plugin);
}

} // namespace

PULP_CLAP_PLUGIN(make_probe)

TEST_CASE("CLAP adapter publishes the runtime context before the first callback",
          "[clap][runtime-context]") {
    REQUIRE(clap_entry.init("test"));

    SECTION("the scan-time descriptor probe is an offline tool") {
        auto* factory = static_cast<const clap_plugin_factory_t*>(
            clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
        REQUIRE(factory != nullptr);
        REQUIRE(factory->get_plugin_descriptor(factory, 0) != nullptr);
        REQUIRE(g_scan_seen.called);
        REQUIRE(g_scan_seen.had_context);
        CHECK(g_scan_seen.context.format == WrapperFormat::clap);
        CHECK(g_scan_seen.context.embedding == Embedding::offline_tool);
        CHECK(g_scan_seen.context.host.type == HostType::Unknown);
    }

    SECTION("the host's reported name and version win") {
        g_seen = {};
        const auto host = make_host("Bitwig Studio", "5.2.1");
        init_and_destroy(&host);
        REQUIRE(g_seen.had_context);
        CHECK(g_seen.context.format == WrapperFormat::clap);
        CHECK(g_seen.context.embedding == Embedding::plugin);
        CHECK(g_seen.context.host_reported_name == "Bitwig Studio");
        CHECK(g_seen.context.host_reported_version == "5.2.1");
        CHECK(g_seen.context.host.type == HostType::Bitwig);
        CHECK(g_seen.context.host.version.major == 5);
        CHECK(g_seen.context.host.version.minor == 2);
        CHECK(g_seen.context.host.version.patch == 1);
    }

    SECTION("an unrecognised host keeps its name and falls back to the process") {
        g_seen = {};
        const auto host = make_host("clap-validator", "0.3.2");
        init_and_destroy(&host);
        REQUIRE(g_seen.had_context);
        CHECK(g_seen.context.host_reported_name == "clap-validator");
        CHECK(g_seen.context.host.type == detect_host_info().type);
    }

    clap_entry.deinit();
}
