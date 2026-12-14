// SPDX-License-Identifier: MIT
#include <clap/ext/params.h>
#include <pulp/host/plugin_slot.hpp>

#include <filesystem>
#include <iostream>
#include <memory>
#include <string_view>
#include <system_error>

#if defined(_WIN32)
#include "windows_provider.hpp"
#else
#include <dlfcn.h>
#endif

namespace {

namespace fs = std::filesystem;
using pulp::host::ClapNativeHandle;
using pulp::host::NativeHandleVisitor;
using pulp::host::PluginFormat;
using pulp::host::PluginInfo;
using pulp::host::PluginSlot;

fs::path image_for_address(const void* address) {
#if defined(_WIN32)
    return pulp::test_fixtures::module_path_for_address(address);
#else
    Dl_info info{};
    return ::dladdr(address, &info) && info.dli_fname ? fs::path(info.dli_fname) : fs::path{};
#endif
}

bool check_image(std::string_view symbol, const fs::path& actual, const fs::path& expected) {
    std::error_code error;
    if (!actual.empty() && fs::equivalent(actual, expected, error)) {
        std::cout << symbol << ": " << actual << '\n';
        return true;
    }
    std::cerr << symbol << " resolved to " << actual << ", expected " << expected << '\n';
    return false;
}

class ClapInstance final : public NativeHandleVisitor {
  public:
    void visit_clap(const PluginSlot&, const ClapNativeHandle& native) override {
        plugin = static_cast<const clap_plugin_t*>(native.plugin);
    }

    const clap_plugin_t* plugin = nullptr;
};

struct Fixture {
    fs::path module;
    const char* id;
    int marker;
};

std::unique_ptr<PluginSlot> load(const Fixture& fixture) {
    PluginInfo info;
    info.format = PluginFormat::CLAP;
    info.path = fixture.module.string();
    info.unique_id = fixture.id;
    return PluginSlot::load(info);
}

bool check_instance(const clap_plugin_t* plugin, const Fixture& fixture) {
    if (!plugin || !plugin->desc || !plugin->desc->id ||
        std::string_view(plugin->desc->id) != fixture.id) {
        std::cerr << "Unexpected live CLAP descriptor for " << fixture.module << '\n';
        return false;
    }
    if (!plugin->process || !plugin->get_extension) {
        std::cerr << "Missing CLAP callbacks for " << fixture.module << '\n';
        return false;
    }

    const auto* params =
        static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    if (!params || !params->get_value) {
        std::cerr << "Missing CLAP parameter extension for " << fixture.module << '\n';
        return false;
    }
    if (!check_image("CLAP process",
                     image_for_address(reinterpret_cast<const void*>(plugin->process)),
                     fixture.module) ||
        !check_image("CLAP parameter callback",
                     image_for_address(reinterpret_cast<const void*>(params->get_value)),
                     fixture.module))
        return false;

    return true;
}

bool check_slot(const PluginSlot& slot, const Fixture& fixture) {
    if (!slot.is_loaded() || slot.info().unique_id != fixture.id ||
        fs::path(slot.info().path) != fixture.module || slot.has_editor()) {
        std::cerr << "Unexpected PluginSlot identity for " << fixture.module << '\n';
        return false;
    }

    ClapInstance instance;
    slot.accept(instance);
    if (!check_instance(instance.plugin, fixture))
        return false;

    // Keep the real callbacks and provider; change only the instance identity.
    auto descriptor = *instance.plugin->desc;
    descriptor.id = "dev.pulp.test.unexpected-instance";
    auto mismatched = *instance.plugin;
    mismatched.desc = &descriptor;
    if (check_instance(&mismatched, fixture)) {
        std::cerr << "Mismatched live CLAP descriptor was accepted\n";
        return false;
    }

#if defined(_WIN32)
    using namespace pulp::test_fixtures;
    auto provider = fs::path((fixture.module.parent_path() / kProviderFilename).generic_wstring());
    provider.make_preferred();
    if (provider.native().find(L'/') != fs::path::string_type::npos) {
        std::cerr << "Provider lookup requires native separators: " << provider << '\n';
        return false;
    }
    const auto loaded = ::GetModuleHandleW(provider.c_str());
    const auto marker = slot.get_parameter(kProviderMarkerParam);
    if (!loaded || marker != static_cast<float>(fixture.marker)) {
        std::cerr << "Expected private provider " << provider << " with marker " << fixture.marker
                  << ", got marker " << marker << '\n';
        return false;
    }
    if (!check_image("Provider DLL", module_path(loaded), provider))
        return false;
#endif

    return true;
}

#if defined(_WIN32)
bool check_bare_name(const Fixture* first_loaded) {
    using namespace pulp::test_fixtures;
    // Without a loaded copy, a bare name cannot find either plug-in directory.
    // With one loaded, the same lookup returns that copy from the loader cache.
    const auto handle = ::LoadLibraryW(kProviderFilename);
    if (!handle && !first_loaded)
        return true;
    if (!handle) {
        std::cerr << "Bare name failed to find the already loaded provider\n";
        return false;
    }
    const auto path = module_path(handle);
    ::FreeLibrary(handle);
    if (!first_loaded) {
        std::cerr << "Bare name unexpectedly found " << path << '\n';
        return false;
    }
    return check_image("Bare-name control", path,
                       first_loaded->module.parent_path() / kProviderFilename);
}
#else
bool check_local_scope() {
    if (!::dlsym(RTLD_DEFAULT, "clap_entry"))
        return true;
    std::cerr << "CLAP entry escaped into the process-wide ELF symbol scope\n";
    return false;
}

bool check_global_control(const Fixture& fixture) {
    // Promote an already-loaded image in this test process to prove the
    // process-wide lookup detects the visibility change.
    void* handle = ::dlopen(fixture.module.c_str(), RTLD_NOLOAD | RTLD_NOW | RTLD_GLOBAL);
    if (!handle) {
        std::cerr << "Could not promote " << fixture.module << " to RTLD_GLOBAL\n";
        return false;
    }
    const auto path = image_for_address(::dlsym(RTLD_DEFAULT, "clap_entry"));
    ::dlclose(handle);
    return check_image("RTLD_GLOBAL control", path, fixture.module);
}
#endif

} // namespace

int main(int argc, char** argv) {
    if (argc != 4 || (std::string_view(argv[1]) != "ab" && std::string_view(argv[1]) != "ba")) {
        std::cerr << "Usage: clap-slot-isolation ab|ba plugin-a plugin-b\n";
        return 2;
    }
    const Fixture a{fs::path(argv[2]), "dev.pulp.test.isolation-a", 1};
    const Fixture b{fs::path(argv[3]), "dev.pulp.test.isolation-b", 2};
    const bool reverse = std::string_view(argv[1]) == "ba";
    const auto& first = reverse ? b : a;
    const auto& second = reverse ? a : b;

#if defined(_WIN32)
    if (!::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
                                    LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        std::cerr << "Could not restrict the DLL search path\n";
        return 1;
    }
    if (!check_bare_name(nullptr))
        return 1;
#else
    if (!check_local_scope())
        return 1;
#endif

    const auto first_slot = load(first);
    if (!first_slot) {
        std::cerr << "PluginSlot could not instantiate " << first.module << '\n';
        return 1;
    }
#if defined(_WIN32)
    if (!check_bare_name(&first))
        return 1;
#endif
    const auto second_slot = load(second);
    if (!second_slot) {
        std::cerr << "PluginSlot could not instantiate " << second.module << '\n';
        return 1;
    }
    if (!check_slot(*first_slot, first) || !check_slot(*second_slot, second))
        return 1;

#if defined(_WIN32)
    return 0;
#else
    return check_local_scope() && check_global_control(second) ? 0 : 1;
#endif
}
