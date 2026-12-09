#include "../editor_ab_content.h"

#include <clap/clap.h>
#include <clap/ext/timer-support.h>
#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>

namespace {

constexpr wchar_t kClass[] = L"PulpEditorAbFixture";
constexpr uint32_t kWidth = 320, kHeight = 200;
constexpr size_t kAllocation = 48 * 1024 * 1024;
HINSTANCE module = nullptr;
std::string_view mode;

struct Fixture {
    clap_plugin_t plugin{};
    const clap_host_t* host = nullptr;
    const editor_ab_content_host_t* probe = nullptr;
    HWND view = nullptr;
    void* allocation = nullptr;
    unsigned opens = 0;
    bool handling_event = false;
};

Fixture& self(const clap_plugin_t* plugin) {
    return *static_cast<Fixture*>(plugin->plugin_data);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* fixture = reinterpret_cast<Fixture*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_MOUSEMOVE && fixture) {
        fixture->handling_event = true;
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
        fixture->handling_event = false;
        return 0;
    }
    if (msg == WM_PAINT && fixture) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        const RECT control{24, 24, 170, 74};
        const RECT background{0, 0, kWidth, kHeight};
        if (fixture->handling_event && mode == "event") {
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(8);
            while (std::chrono::steady_clock::now() < end) {
            }
        }
        const bool drawn = dc && FillRect(dc, &background, GetSysColorBrush(COLOR_WINDOW)) &&
                           FillRect(dc, &control, GetSysColorBrush(COLOR_HIGHLIGHT));
        EndPaint(hwnd, &paint);
        if (drawn && fixture->probe && mode != "missing" &&
            (mode != "input-content" || fixture->handling_event)) {
            const char* backend = mode == "different" ? "fixture-other-gdi" : "gdi";
            fixture->probe->frame(fixture->host, backend, "cpu-raster", "none", "none");
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool CLAP_ABI supported(const clap_plugin_t*, const char* api, bool floating) {
    return !floating && std::strcmp(api, CLAP_WINDOW_API_WIN32) == 0;
}

bool CLAP_ABI create(const clap_plugin_t* plugin, const char* api, bool floating) {
    if (!supported(plugin, api, floating))
        return false;
    auto& fixture = self(plugin);
    ++fixture.opens;
    if (mode == "timer") {
        const auto* timer = static_cast<const clap_host_timer_support_t*>(
            fixture.host->get_extension(fixture.host, CLAP_EXT_TIMER_SUPPORT));
        clap_id id = CLAP_INVALID_ID;
        if (!timer || !timer->register_timer(fixture.host, 16, &id) || id == CLAP_INVALID_ID ||
            !timer->unregister_timer(fixture.host, id))
            return false;
    }
    if ((mode == "open" && fixture.opens == 1) || (mode == "reopen" && fixture.opens == 2))
        Sleep(45);
    if (mode == "rss" && !fixture.allocation) {
        fixture.allocation =
            VirtualAlloc(nullptr, kAllocation, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!fixture.allocation)
            return false;
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        auto* pages = static_cast<volatile unsigned char*>(fixture.allocation);
        for (size_t offset = 0; offset < kAllocation; offset += info.dwPageSize)
            pages[offset] = 1;
    }
    return true;
}

void CLAP_ABI destroy(const clap_plugin_t* plugin) {
    auto& fixture = self(plugin);
    if (mode == "close")
        Sleep(45);
    if (fixture.view)
        DestroyWindow(fixture.view);
    fixture.view = nullptr;
}

bool CLAP_ABI size(const clap_plugin_t*, uint32_t* width, uint32_t* height) {
    *width = kWidth;
    *height = kHeight;
    return true;
}

bool CLAP_ABI parent(const clap_plugin_t* plugin, const clap_window_t* window) {
    if (!supported(plugin, window->api, false))
        return false;
    auto& fixture = self(plugin);
    fixture.view = CreateWindowExW(0, kClass, L"", WS_CHILD, 0, 0, kWidth, kHeight,
                                   static_cast<HWND>(window->win32), nullptr, module, &fixture);
    return fixture.view != nullptr;
}

bool CLAP_ABI show(const clap_plugin_t* plugin) {
    const auto view = self(plugin).view;
    ShowWindow(view, SW_SHOWNA);
    InvalidateRect(view, nullptr, FALSE);
    // Force the off-screen child through its real WM_PAINT route.
    UpdateWindow(view);
    return true;
}

bool CLAP_ABI hide(const clap_plugin_t* plugin) {
    ShowWindow(self(plugin).view, SW_HIDE);
    return true;
}

const clap_plugin_gui_t gui{
    .is_api_supported = supported,
    .create = create,
    .destroy = destroy,
    .get_size = size,
    .set_parent = parent,
    .show = show,
    .hide = hide,
};

const char* features[]{CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, nullptr};
const clap_plugin_descriptor_t descriptor{
    .clap_version = CLAP_VERSION,
    .id = "org.pulp.editor-ab-fixture-win",
    .name = "Editor A/B HWND Fixture",
    .vendor = "Pulp",
    .version = "1",
    .features = features,
};

bool CLAP_ABI plugin_init(const clap_plugin_t* plugin) {
    auto& fixture = self(plugin);
    fixture.probe = static_cast<const editor_ab_content_host_t*>(
        fixture.host->get_extension(fixture.host, EDITOR_AB_CONTENT_EXT));
    return mode != "timer" ||
           fixture.host->get_extension(fixture.host, CLAP_EXT_TIMER_SUPPORT) == nullptr;
}

void CLAP_ABI plugin_destroy(const clap_plugin_t* plugin) {
    auto& fixture = self(plugin);
    if (fixture.allocation)
        VirtualFree(fixture.allocation, 0, MEM_RELEASE);
    delete &fixture;
}

void CLAP_ABI on_timer(const clap_plugin_t*, clap_id) {}

const void* CLAP_ABI extension(const clap_plugin_t*, const char* id) {
    static const clap_plugin_timer_support_t timer{on_timer};
    if (mode == "timer" && std::strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0)
        return &timer;
    return std::strcmp(id, CLAP_EXT_GUI) == 0 ? &gui : nullptr;
}

uint32_t CLAP_ABI count(const clap_plugin_factory_t*) {
    return 1;
}
const clap_plugin_descriptor_t* CLAP_ABI describe(const clap_plugin_factory_t*, uint32_t index) {
    return index == 0 ? &descriptor : nullptr;
}

const clap_plugin_t* CLAP_ABI make(const clap_plugin_factory_t*, const clap_host_t* host,
                                   const char* id) {
    if (std::strcmp(id, descriptor.id))
        return nullptr;
    auto* fixture = new (std::nothrow) Fixture;
    if (!fixture)
        return nullptr;
    fixture->host = host;
    fixture->plugin = {
        .desc = &descriptor,
        .plugin_data = fixture,
        .init = plugin_init,
        .destroy = plugin_destroy,
        .activate = [](const clap_plugin_t*, double, uint32_t, uint32_t) { return false; },
        .deactivate = [](const clap_plugin_t*) {},
        .start_processing = [](const clap_plugin_t*) { return false; },
        .stop_processing = [](const clap_plugin_t*) {},
        .reset = [](const clap_plugin_t*) {},
        .process = [](const clap_plugin_t*, const clap_process_t*) -> clap_process_status {
            return CLAP_PROCESS_ERROR;
        },
        .get_extension = extension,
        .on_main_thread = [](const clap_plugin_t*) {},
    };
    return &fixture->plugin;
}

const clap_plugin_factory_t factory{count, describe, make};

bool CLAP_ABI init(const char*) {
    const char* configured = std::getenv("EDITOR_AB_FIXTURE_MODE");
    mode = configured ? configured : "";
    WNDCLASSW wc{};
    wc.lpfnWndProc = window_proc;
    wc.hInstance = module;
    wc.lpszClassName = kClass;
    return RegisterClassW(&wc) != 0;
}

void CLAP_ABI deinit() {
    UnregisterClassW(kClass, module);
}

const void* CLAP_ABI get_factory(const char* id) {
    return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH)
        module = instance;
    return TRUE;
}

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION_INIT,
    init,
    deinit,
    get_factory,
};
