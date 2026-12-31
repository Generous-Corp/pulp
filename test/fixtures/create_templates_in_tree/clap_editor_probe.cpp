// Loads a built CLAP module the way a host does, instantiates its first
// plug-in, and, with --editor, opens the plug-in's editor and writes its first
// frame as PNG through the opt-in pulp.editor-automation extension. The editor
// gets no parent window, so the run shows nothing on screen; except on Windows,
// where an editor draws only inside a visible window.
//
//   pulp-create-template-clap-probe <module>
//       [--editor <out.png> [--tree <out.json>]
//        [--drag <x0> <y0> <x1> <y1> --param <name>]]
//
// --tree writes the editor's element tree (pulp.editor-automation/2 observe)
// after any drag. --drag drags the pointer across the editor, in its logical
// coordinates, and prints the named parameter's value before and after as
// "[clap-probe] param <name> before=<v> after=<v>".
//
// Prints one "[clap-probe] ok: ..." line per check and exits 0, or prints
// "[clap-probe] FAIL: ..." and exits 1.

#include <clap/clap.h>
// The opt-in test extensions' ABI, as a host sees it: a C header with nothing
// behind it but CLAP, so the probe links nothing of the plug-in.
#include <pulp/format/clap_editor_automation.h>

#ifdef _WIN32
#include <windows.h>

#include <ole2.h>
#else
#include <dlfcn.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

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

struct Options {
    const char* module_path = nullptr;
    const char* png_path = nullptr;
    const char* tree_path = nullptr;
    const char* param_name = nullptr;
    bool drag = false;
    double drag_points[4] = {};
};

bool parse(int argc, char** argv, Options& options) {
    if (argc < 2)
        return false;
    options.module_path = argv[1];
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--editor" && i + 1 < argc) {
            options.png_path = argv[++i];
        } else if (arg == "--tree" && i + 1 < argc) {
            options.tree_path = argv[++i];
        } else if (arg == "--param" && i + 1 < argc) {
            options.param_name = argv[++i];
        } else if (arg == "--drag" && i + 4 < argc) {
            options.drag = true;
            for (int k = 0; k < 4; ++k)
                options.drag_points[k] = std::strtod(argv[++i], nullptr);
        } else {
            return false;
        }
    }
    if ((options.tree_path != nullptr || options.drag) && options.png_path == nullptr)
        return false;
    return !options.drag || options.param_name != nullptr;
}

bool param_value(const clap_plugin_t* plugin, const clap_plugin_params_t* params, const char* name,
                 double& value) {
    for (std::uint32_t i = 0; i < params->count(plugin); ++i) {
        clap_param_info_t info{};
        if (params->get_info(plugin, i, &info) && std::strcmp(info.name, name) == 0)
            return params->get_value(plugin, info.id, &value);
    }
    return false;
}

#if defined(_WIN32)
// The host's side of an open editor: a thread that can use OLE and a visible
// window for the editor to live in.
class HostWindow {
  public:
    HostWindow() : ole_(OleInitialize(nullptr)) {}
    ~HostWindow() {
        if (window_ != nullptr)
            DestroyWindow(window_);
        if (SUCCEEDED(ole_))
            OleUninitialize();
    }
    HostWindow(const HostWindow&) = delete;
    HostWindow& operator=(const HostWindow&) = delete;

    bool show(const clap_plugin_t* plugin, const clap_plugin_gui_t* gui, std::uint32_t width,
              std::uint32_t height) {
        RECT frame{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
        window_ = CreateWindowExW(0, L"STATIC", L"clap-probe", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0,
                                  0, frame.right - frame.left, frame.bottom - frame.top, nullptr,
                                  nullptr, GetModuleHandleW(nullptr), nullptr);
        if (window_ == nullptr)
            return false;
        clap_window_t parent{};
        parent.api = CLAP_WINDOW_API_WIN32;
        parent.win32 = window_;
        if (!gui->set_parent(plugin, &parent))
            return false;
        gui->show(plugin);
        // An editor that keeps asking for frames would never empty the queue.
        MSG message{};
        for (int i = 0; i < 200 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++i) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return true;
    }

  private:
    HRESULT ole_;
    HWND window_ = nullptr;
};
#endif

// Opens the editor, drags when asked, writes the tree and the first frame.
int run_editor(const clap_plugin_t* plugin, const Options& options) {
    const auto* gui =
        static_cast<const clap_plugin_gui_t*>(plugin->get_extension(plugin, CLAP_EXT_GUI));
    if (gui == nullptr)
        return fail("the plug-in offers no clap.gui extension");
    const auto* automation = static_cast<const pulp_clap_plugin_editor_automation_t*>(
        plugin->get_extension(plugin, PULP_CLAP_EXT_EDITOR_AUTOMATION));
    if (automation == nullptr)
        return fail("the plug-in offers no editor-automation extension "
                    "(configure with PULP_EDITOR_AUTOMATION_EXTENSION=ON)");
    const pulp_clap_plugin_editor_automation_2_t* automation_2 = nullptr;
    if (options.tree_path != nullptr || options.drag) {
        automation_2 = static_cast<const pulp_clap_plugin_editor_automation_2_t*>(
            plugin->get_extension(plugin, PULP_CLAP_EXT_EDITOR_AUTOMATION_2));
        if (automation_2 == nullptr)
            return fail("the plug-in offers no pulp.editor-automation/2 extension");
    }
#if defined(_WIN32)
    const char* api = CLAP_WINDOW_API_WIN32;
    HostWindow host_window;
#elif defined(__linux__)
    const char* api = CLAP_WINDOW_API_X11;
#else
    const char* api = CLAP_WINDOW_API_COCOA;
#endif
    if (!gui->is_api_supported(plugin, api, false))
        return fail(std::string("the editor does not support an embedded ") + api + " view");
    if (!gui->create(plugin, api, false))
        return fail("gui.create failed");

    int status = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    if (!gui->get_size(plugin, &width, &height) || width == 0 || height == 0)
        status = fail("the editor reports no size");
#if defined(_WIN32)
    if (status == 0 && !host_window.show(plugin, gui, width, height))
        status = fail("the editor did not open inside a window");
#endif

    std::uint8_t* data = nullptr;
    std::size_t size = 0;
    if (status == 0 && options.drag) {
        const auto* params = static_cast<const clap_plugin_params_t*>(
            plugin->get_extension(plugin, CLAP_EXT_PARAMS));
        double before = 0.0;
        double after = 0.0;
        // The editor presents its first frame before it takes input.
        const bool presented = automation->capture_png(plugin, &data, &size) && data != nullptr;
        if (presented)
            automation->free_png(plugin, data);
        data = nullptr;
        if (!presented) {
            status = fail("the open editor captured no frame");
        } else if (params == nullptr) {
            status = fail("the plug-in offers no clap.params extension");
        } else if (!param_value(plugin, params, options.param_name, before)) {
            status = fail(std::string("no parameter named ") + options.param_name);
        } else {
            char request[256];
            std::snprintf(request, sizeof request,
                          "{\"type\":\"drag\",\"from\":[%g,%g],\"to\":[%g,%g],\"steps\":12}",
                          options.drag_points[0], options.drag_points[1], options.drag_points[2],
                          options.drag_points[3]);
            char* reply = nullptr;
            char* error = nullptr;
            const int32_t input_status =
                automation_2->inject_input(plugin, request, &reply, &error);
            if (input_status != PULP_EDITOR_AUTOMATION_OK) {
                status = fail("the drag was refused (status " + std::to_string(input_status) +
                              "): " + (error != nullptr ? error : "no reason"));
            } else if (!param_value(plugin, params, options.param_name, after)) {
                status = fail(std::string("no parameter named ") + options.param_name);
            } else {
                std::printf("[clap-probe] param %s before=%.9g after=%.9g\n", options.param_name,
                            before, after);
                if (reply != nullptr)
                    std::printf("[clap-probe] drag reply %s\n", reply);
            }
            automation_2->free_text(plugin, reply);
            automation_2->free_text(plugin, error);
        }
    }
    if (status == 0 && options.tree_path != nullptr) {
        char* reply = nullptr;
        char* error = nullptr;
        const int32_t tree_status =
            automation_2->observe(plugin, "{\"what\":\"tree\"}", &reply, &error);
        if (tree_status != PULP_EDITOR_AUTOMATION_OK || reply == nullptr) {
            status =
                fail("the editor answered no element tree (status " + std::to_string(tree_status) +
                     "): " + (error != nullptr ? error : "no reason"));
        } else {
            std::ofstream out(options.tree_path, std::ios::binary);
            out << reply;
            if (!out)
                status = fail(std::string("cannot write ") + options.tree_path);
            else
                ok(std::string("element tree written to ") + options.tree_path);
        }
        automation_2->free_text(plugin, reply);
        automation_2->free_text(plugin, error);
    }
    if (status == 0) {
        if (!automation->capture_png(plugin, &data, &size) || data == nullptr) {
            status = fail("the open editor captured no frame");
        } else {
            static const std::uint8_t signature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            if (size < 33 || std::memcmp(data, signature, 8) != 0 ||
                std::memcmp(data + 12, "IHDR", 4) != 0) {
                status = fail("the captured frame is not a PNG");
            } else {
                const std::uint32_t png_width = big_endian_u32(data + 16);
                const std::uint32_t png_height = big_endian_u32(data + 20);
                std::ofstream out(options.png_path, std::ios::binary);
                out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
                if (!out)
                    status = fail(std::string("cannot write ") + options.png_path);
                else if (png_width < 16 || png_height < 16)
                    status = fail("the captured frame is " + std::to_string(png_width) + "x" +
                                  std::to_string(png_height));
                else
                    ok("editor " + std::to_string(width) + "x" + std::to_string(height) +
                       " captured " + std::to_string(png_width) + "x" + std::to_string(png_height) +
                       " PNG");
            }
            automation->free_png(plugin, data);
        }
    }
    gui->destroy(plugin);
    return status;
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse(argc, argv, options))
        return fail("usage: pulp-create-template-clap-probe <module> [--editor <out.png> "
                    "[--tree <out.json>] [--drag <x0> <y0> <x1> <y1> --param <name>]]");

#ifdef _WIN32
    const auto image = LoadLibraryExA(options.module_path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (image == nullptr)
        return fail("LoadLibraryEx: " + std::to_string(GetLastError()));
    ok("LoadLibraryEx");
    const auto* entry =
        reinterpret_cast<const clap_plugin_entry_t*>(GetProcAddress(image, "clap_entry"));
#else
    void* image = dlopen(options.module_path, RTLD_NOW | RTLD_LOCAL);
    if (image == nullptr)
        return fail(std::string("dlopen: ") + dlerror());
    ok("dlopen");
    const auto* entry = static_cast<const clap_plugin_entry_t*>(dlsym(image, "clap_entry"));
#endif
    if (entry == nullptr || !entry->init(options.module_path))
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

    const int status = options.png_path != nullptr ? run_editor(plugin, options) : 0;
    plugin->deactivate(plugin);
    plugin->destroy(plugin);
    entry->deinit();
    return status;
}
