// A CLAP host may close a plug-in's binary as soon as the last instance is
// destroyed, while a delayed block from the unsaved-state check is still queued
// on the main queue. That is safe only while macOS keeps the binary mapped.
// dlclose(3) says a library with thread-local variables is never unloaded, and a
// Pulp plug-in has them; this checks it on a real .clap instead of assuming it.
#include <catch2/catch_test_macros.hpp>

#include <CoreFoundation/CoreFoundation.h>
#include <clap/clap.h>
#include <dlfcn.h>

#include <chrono>
#include <cstring>

namespace {

void run_main_loop_for(std::chrono::milliseconds time) {
    const auto end = std::chrono::steady_clock::now() + time;
    while (std::chrono::steady_clock::now() < end)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
}

bool still_mapped(const char* path) {
    void* handle = dlopen(path, RTLD_NOLOAD | RTLD_NOW);
    if (handle != nullptr)
        dlclose(handle);
    return handle != nullptr;
}

const void* no_extension(const clap_host_t*, const char*) {
    return nullptr;
}
void ignore(const clap_host_t*) {}
int g_callbacks_asked = 0;
void count_callback(const clap_host_t*) {
    ++g_callbacks_asked;
}

} // namespace

TEST_CASE("Unload detection sees a module that macOS does unmap", "[clap][state-dirty][unload]") {
    void* module = dlopen(PULP_UNLOAD_CONTROL_MODULE, RTLD_NOW | RTLD_LOCAL);
    REQUIRE(module != nullptr);
    REQUIRE(still_mapped(PULP_UNLOAD_CONTROL_MODULE));
    REQUIRE(dlclose(module) == 0);
    CHECK_FALSE(still_mapped(PULP_UNLOAD_CONTROL_MODULE));
}

TEST_CASE("CLAP binary closed right after its last instance stays safe to call into",
          "[clap][state-dirty][unload]") {
    const clap_host_t host{CLAP_VERSION, nullptr,      "unload-host", "Pulp", "",
                           "1",          no_extension, ignore,        ignore, count_callback};
    for (int round = 0; round < 10; ++round) {
        void* module = dlopen(PULP_CLAP_UNLOAD_MODULE, RTLD_NOW | RTLD_LOCAL);
        REQUIRE(module != nullptr);
        const auto* entry = static_cast<const clap_plugin_entry_t*>(dlsym(module, "clap_entry"));
        REQUIRE(entry != nullptr);
        REQUIRE(entry->init(PULP_CLAP_UNLOAD_MODULE));
        const auto* factory =
            static_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
        REQUIRE(factory != nullptr);
        const auto* descriptor = factory->get_plugin_descriptor(factory, 0);
        REQUIRE(descriptor != nullptr);
        const clap_plugin_t* plugin = factory->create_plugin(factory, &host, descriptor->id);
        REQUIRE(plugin != nullptr);
        REQUIRE(plugin->init(plugin));
        // Wait until the check has run: it asks for a callback, then posts its
        // next block. Then destroy and close at once.
        REQUIRE(plugin->activate(plugin, 48000.0, 1, 64));
        g_callbacks_asked = 0;
        for (int i = 0; i < 100 && g_callbacks_asked == 0; ++i)
            run_main_loop_for(std::chrono::milliseconds(20));
        REQUIRE(g_callbacks_asked > 0);
        plugin->deactivate(plugin);
        plugin->destroy(plugin);
        entry->deinit();
        REQUIRE(dlclose(module) == 0);
        // If this ever fails, the queued block can run unmapped code: the check
        // must then be scheduled with something stop() can withdraw.
        REQUIRE(still_mapped(PULP_CLAP_UNLOAD_MODULE));
        // The leftover block fires here, after its instance and deinit().
        run_main_loop_for(std::chrono::milliseconds(300));
    }
}
