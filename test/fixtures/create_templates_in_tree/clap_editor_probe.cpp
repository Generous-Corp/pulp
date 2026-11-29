// Loads a built CLAP module the way a host does, instantiates its first
// plug-in, and, with --editor, opens the plug-in's editor without a parent
// window and writes its first frame as PNG through the opt-in
// pulp.editor-automation/1 extension. Nothing is attached to a window, so the
// run shows nothing on screen.
//
//   pulp-create-template-clap-probe <module> [--editor <out.png>]
//
// Prints one "[clap-probe] ok: ..." line per check and exits 0, or prints
// "[clap-probe] FAIL: ..." and exits 1.

#include <clap/clap.h>

#include <dlfcn.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

// The opt-in test extension, as a host sees it. A host links nothing of the
// plug-in, so it declares the versioned ABI itself; the plug-in side is
// pulp/format/clap_editor_automation.hpp.
#define PULP_CLAP_EXT_EDITOR_AUTOMATION "pulp.editor-automation/1"
typedef struct pulp_clap_plugin_editor_automation {
    bool (*capture_png)(const clap_plugin_t* plugin, uint8_t** data, size_t* size);
    void (*free_png)(const clap_plugin_t* plugin, uint8_t* data);
} pulp_clap_plugin_editor_automation_t;

namespace {

int fail(const std::string& what) {
    std::fprintf(stderr, "[clap-probe] FAIL: %s\n", what.c_str());
    return 1;
}

void ok(const std::string& what) {
    std::printf("[clap-probe] ok: %s\n", what.c_str());
}

const void* host_get_extension(const clap_host_t*, const char*) {
    return nullptr;
}
void host_request(const clap_host_t*) {}

std::uint32_t big_endian_u32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) |
           std::uint32_t{p[3]};
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2 && !(argc == 4 && std::strcmp(argv[2], "--editor") == 0))
        return fail("usage: pulp-create-template-clap-probe <module> [--editor <out.png>]");
    const char* module_path = argv[1];
    const char* png_path = argc == 4 ? argv[3] : nullptr;

    void* image = dlopen(module_path, RTLD_NOW | RTLD_LOCAL);
    if (image == nullptr)
        return fail(std::string("dlopen: ") + dlerror());
    ok("dlopen");
    const auto* entry = static_cast<const clap_plugin_entry_t*>(dlsym(image, "clap_entry"));
    if (entry == nullptr || !entry->init(module_path))
        return fail("clap_entry missing or init failed");
    const auto* factory =
        static_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
    if (factory == nullptr || factory->get_plugin_count(factory) == 0)
        return fail("no plug-in factory, or it lists no plug-ins");
    const clap_plugin_descriptor_t* descriptor = factory->get_plugin_descriptor(factory, 0);
    if (descriptor == nullptr || descriptor->id == nullptr)
        return fail("the first plug-in has no descriptor");
    ok(std::string("clap_entry lists ") + descriptor->id);

    clap_host_t host{};
    host.clap_version = CLAP_VERSION;
    host.name = "pulp-create-template-clap-probe";
    host.vendor = "Pulp";
    host.url = "";
    host.version = "1";
    host.get_extension = host_get_extension;
    host.request_restart = host_request;
    host.request_process = host_request;
    host.request_callback = host_request;
    const clap_plugin_t* plugin = factory->create_plugin(factory, &host, descriptor->id);
    if (plugin == nullptr || !plugin->init(plugin))
        return fail("create_plugin or init failed");
    if (!plugin->activate(plugin, 48000.0, 32, 512))
        return fail("activate failed");
    ok("instantiated and activated");

    int status = 0;
    if (png_path != nullptr) {
        const auto* gui =
            static_cast<const clap_plugin_gui_t*>(plugin->get_extension(plugin, CLAP_EXT_GUI));
        const auto* automation = static_cast<const pulp_clap_plugin_editor_automation_t*>(
            plugin->get_extension(plugin, PULP_CLAP_EXT_EDITOR_AUTOMATION));
        if (gui == nullptr) {
            status = fail("the plug-in offers no clap.gui extension");
        } else if (automation == nullptr) {
            status = fail("the plug-in offers no editor-automation extension "
                          "(configure with PULP_EDITOR_AUTOMATION_EXTENSION=ON)");
        } else if (!gui->is_api_supported(plugin, CLAP_WINDOW_API_COCOA, false)) {
            status = fail("the editor does not support an embedded Cocoa view");
        } else if (!gui->create(plugin, CLAP_WINDOW_API_COCOA, false)) {
            status = fail("gui.create failed");
        } else {
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            std::uint8_t* data = nullptr;
            std::size_t size = 0;
            if (!gui->get_size(plugin, &width, &height) || width == 0 || height == 0) {
                status = fail("the editor reports no size");
            } else if (!automation->capture_png(plugin, &data, &size) || data == nullptr) {
                status = fail("the open editor captured no frame");
            } else {
                static const std::uint8_t signature[8] = {0x89, 'P',  'N',  'G',
                                                          0x0D, 0x0A, 0x1A, 0x0A};
                if (size < 33 || std::memcmp(data, signature, 8) != 0 ||
                    std::memcmp(data + 12, "IHDR", 4) != 0) {
                    status = fail("the captured frame is not a PNG");
                } else {
                    const std::uint32_t png_width = big_endian_u32(data + 16);
                    const std::uint32_t png_height = big_endian_u32(data + 20);
                    std::ofstream out(png_path, std::ios::binary);
                    out.write(reinterpret_cast<const char*>(data),
                              static_cast<std::streamsize>(size));
                    if (!out)
                        status = fail(std::string("cannot write ") + png_path);
                    else if (png_width < 16 || png_height < 16)
                        status = fail("the captured frame is " + std::to_string(png_width) + "x" +
                                      std::to_string(png_height));
                    else
                        ok("editor " + std::to_string(width) + "x" + std::to_string(height) +
                           " captured " + std::to_string(png_width) + "x" +
                           std::to_string(png_height) + " PNG");
                }
                automation->free_png(plugin, data);
            }
            gui->destroy(plugin);
        }
    }

    plugin->deactivate(plugin);
    plugin->destroy(plugin);
    entry->deinit();
    return status;
}
