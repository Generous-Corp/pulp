#include "pulp_probe_guard.h"

#include <clap/clap.h>
#include <clap/ext/gui.h>
#include <clap/ext/params.h>
#include <clap/ext/timer-support.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <psapi.h>
#else
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr auto kDelay = 8ms;
constexpr int kIntervals = 32;

struct HostLoop {
    struct Timer {
        std::chrono::milliseconds period;
        Clock::time_point next;
    };
    std::atomic<bool> callback{false};
    std::map<clap_id, Timer> timers;
    clap_id next_id = 0;

    static HostLoop& of(const clap_host_t* host) {
        return *static_cast<HostLoop*>(host->host_data);
    }

    static const void* extension(const clap_host_t*, const char* id) {
        static const clap_host_timer_support_t timer_support{
            .register_timer =
                [](const clap_host_t* host, std::uint32_t ms, clap_id* id) {
                    auto& loop = of(host);
                    if (ms == 0 || !id || loop.next_id == CLAP_INVALID_ID)
                        return false;
                    const auto period = std::chrono::milliseconds(ms);
                    *id = loop.next_id++;
                    loop.timers.emplace(*id, Timer{period, Clock::now() + period});
                    return true;
                },
            .unregister_timer = [](const clap_host_t* host,
                                   clap_id id) { return of(host).timers.erase(id) != 0; },
        };
        return std::strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0 ? &timer_support : nullptr;
    }

    void pump(const clap_plugin_t* plugin, const clap_plugin_timer_support_t* timer_support) {
        if (callback.exchange(false, std::memory_order_relaxed))
            plugin->on_main_thread(plugin);
        if (!timer_support)
            return;
        const auto now = Clock::now();
        std::vector<clap_id> due;
        for (auto& [id, timer] : timers) {
            if (timer.next <= now) {
                timer.next = now + timer.period;
                due.push_back(id);
            }
        }
        // A callback can withdraw another timer.
        for (auto id : due)
            if (timers.contains(id))
                timer_support->on_timer(plugin, id);
    }
};

struct Module {
#if defined(_WIN32)
    HMODULE handle{};
    explicit Module(const std::filesystem::path& path)
        : handle(LoadLibraryExW(path.c_str(), nullptr,
                                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                    LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) {}
    ~Module() {
        if (handle)
            FreeLibrary(handle);
    }
    const clap_plugin_entry_t* entry() const {
        return reinterpret_cast<const clap_plugin_entry_t*>(
            handle ? GetProcAddress(handle, "clap_entry") : nullptr);
    }
#else
    void* handle{};
    explicit Module(const std::filesystem::path& path)
        : handle(dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL)) {}
    ~Module() {
        if (handle)
            dlclose(handle);
    }
    const clap_plugin_entry_t* entry() const {
        return static_cast<const clap_plugin_entry_t*>(handle ? dlsym(handle, "clap_entry")
                                                              : nullptr);
    }
#endif
};

struct Editor {
    const clap_plugin_entry_t* entry{};
    const clap_plugin_t* plugin{};
    const clap_plugin_gui_t* gui{};
    bool created = false;
    ~Editor() {
        if (created)
            gui->destroy(plugin);
        if (plugin)
            plugin->destroy(plugin);
        if (entry)
            entry->deinit();
    }
};

struct PixelSample {
    std::uint64_t hash = 14695981039346656037ULL;
    std::map<std::uint32_t, unsigned> colors;
    unsigned count = 0;

    void add(std::uint32_t pixel) {
        ++count;
        ++colors[pixel];
        hash = (hash ^ pixel) * 1099511628211ULL;
    }
    // Content means more than 1% of samples differ from the dominant color, so
    // a blank field with a single stray foreground sample is not content.
    bool has_content() const {
        unsigned dominant = 0;
        for (const auto& [pixel, n] : colors)
            dominant = std::max(dominant, n);
        return count > 0 && count - dominant > count / 100;
    }
};

struct Window {
    unsigned width{}, height{};
    clap_window_t parent{};
#if defined(_WIN32)
    HDC screen{}, memory{};
    HBITMAP bitmap{};
    HGDIOBJ previous{};
    const std::uint32_t* pixels{};

    bool open(unsigned w, unsigned h) {
        width = w;
        height = h;
        parent.api = CLAP_WINDOW_API_WIN32;
        if (w > static_cast<unsigned>(GetSystemMetrics(SM_CXSCREEN)) ||
            h > static_cast<unsigned>(GetSystemMetrics(SM_CYSCREEN)))
            return false;
        parent.win32 =
            CreateWindowExW(WS_EX_TOPMOST, L"STATIC", L"", WS_POPUP | WS_VISIBLE | SS_BLACKRECT, 0,
                            0, w, h, nullptr, nullptr, nullptr, nullptr);
        if (!parent.win32)
            return false;
        screen = GetDC(nullptr);
        if (!screen)
            return false;
        memory = CreateCompatibleDC(screen);
        if (!memory)
            return false;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = static_cast<LONG>(w);
        info.bmiHeader.biHeight = -static_cast<LONG>(h);
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        void* data = nullptr;
        bitmap = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &data, nullptr, 0);
        if (!bitmap)
            return false;
        pixels = static_cast<const std::uint32_t*>(data);
        previous = SelectObject(memory, bitmap);
        return previous && previous != HGDI_ERROR;
    }

    void pump() {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }

    PixelSample sample() const {
        PixelSample result;
        if (!BitBlt(memory, 0, 0, width, height, screen, 0, 0, SRCCOPY))
            return result;
        GdiFlush();
        for (unsigned y = 8; y + 8 < height; y += 3)
            for (unsigned x = 8; x + 8 < width; x += 3)
                result.add(pixels[y * width + x] & 0x00ffffff);
        return result;
    }

    ~Window() {
        if (previous && previous != HGDI_ERROR)
            SelectObject(memory, previous);
        if (bitmap)
            DeleteObject(bitmap);
        if (memory)
            DeleteDC(memory);
        if (screen)
            ReleaseDC(nullptr, screen);
        if (parent.win32)
            DestroyWindow(static_cast<HWND>(parent.win32));
    }
#else
    Display* display{};
    ::Window root{};

    bool open(unsigned w, unsigned h) {
        width = w;
        height = h;
        display = XOpenDisplay(nullptr);
        if (!display)
            return false;
        const int screen = DefaultScreen(display);
        if (w > static_cast<unsigned>(DisplayWidth(display, screen)) ||
            h > static_cast<unsigned>(DisplayHeight(display, screen)))
            return false;
        root = RootWindow(display, screen);
        const auto black = BlackPixel(display, screen);
        XSetWindowAttributes attrs{};
        attrs.override_redirect = True;
        attrs.background_pixel = black;
        parent.api = CLAP_WINDOW_API_X11;
        parent.x11 = XCreateWindow(display, root, 0, 0, w, h, 0, CopyFromParent, InputOutput,
                                   CopyFromParent, CWOverrideRedirect | CWBackPixel, &attrs);
        if (!parent.x11)
            return false;
        XMapRaised(display, parent.x11);
        XSync(display, False);
        return true;
    }

    void pump() {
        while (XPending(display)) {
            XEvent event;
            XNextEvent(display, &event);
        }
    }

    PixelSample sample() const {
        PixelSample result;
        XImage* image = XGetImage(display, root, 0, 0, width, height, AllPlanes, ZPixmap);
        if (!image)
            return result;
        for (unsigned y = 8; y + 8 < height; y += 3)
            for (unsigned x = 8; x + 8 < width; x += 3)
                result.add(static_cast<std::uint32_t>(XGetPixel(image, x, y)));
        XDestroyImage(image);
        return result;
    }

    ~Window() {
        if (display)
            XCloseDisplay(display);
    }
#endif
};

std::uint64_t rss_bytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        return counters.WorkingSetSize;
#else
    std::ifstream status("/proc/self/status");
    for (std::string line; std::getline(status, line);) {
        if (line.starts_with("VmRSS:"))
            return std::stoull(line.substr(6)) * 1024;
    }
#endif
    return 0;
}

void set_gain(const clap_plugin_t* plugin, const clap_plugin_params_t* params, double gain) {
    clap_event_param_value_t event{};
    event.header.size = sizeof(event);
    event.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    event.header.type = CLAP_EVENT_PARAM_VALUE;
    event.param_id = 1;
    event.note_id = event.port_index = event.channel = event.key = -1;
    event.value = gain;
    const clap_input_events_t input{
        .ctx = &event,
        .size = [](const clap_input_events_t*) -> std::uint32_t { return 1; },
        .get = [](const clap_input_events_t* events,
                  std::uint32_t index) -> const clap_event_header_t* {
            return index == 0 ? &static_cast<clap_event_param_value_t*>(events->ctx)->header
                              : nullptr;
        },
    };
    const clap_output_events_t output{
        .ctx = nullptr,
        .try_push = [](const clap_output_events_t*, const clap_event_header_t*) { return true; },
    };
    params->flush(plugin, &input, &output);
}

double milliseconds(Clock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

int fail(const char* reason) {
    std::cerr << reason << '\n';
    return 2;
}

int probe(const std::filesystem::path& path, bool defect) {
    HostLoop loop;
    const clap_host_t host{
        .clap_version = CLAP_VERSION,
        .host_data = &loop,
        .name = "Pulp editor A/B",
        .vendor = "Pulp",
        .url = "https://github.com/Generous-Corp/pulp",
        .version = "1",
        .get_extension = HostLoop::extension,
        .request_restart = [](const clap_host_t*) {},
        .request_process = [](const clap_host_t*) {},
        // The flag carries no payload, so relaxed ordering is sufficient.
        .request_callback =
            [](const clap_host_t* h) {
                HostLoop::of(h).callback.store(true, std::memory_order_relaxed);
            },
    };
#if defined(_WIN32)
    SetProcessDPIAware();
    const auto pid = GetCurrentProcessId();
    const char* api = CLAP_WINDOW_API_WIN32;
#else
    const auto pid = getpid();
    const char* api = CLAP_WINDOW_API_X11;
#endif
    Module module(path);
    Window window;
    Editor editor;
    const auto* entry = module.entry();
    const auto utf8 = path.u8string();
    if (!entry || !clap_version_is_compatible(entry->clap_version) ||
        !entry->init(reinterpret_cast<const char*>(utf8.c_str())))
        return fail("CLAP load failed");
    editor.entry = entry;
    const auto* factory =
        static_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
    if (!factory)
        return fail("CLAP factory missing");
    editor.plugin = factory->create_plugin(factory, &host, "com.pulp.gain");
    if (!editor.plugin || !editor.plugin->init(editor.plugin))
        return fail("PulpGain init failed");

    const auto* plugin = editor.plugin;
    editor.gui = static_cast<const clap_plugin_gui_t*>(plugin->get_extension(plugin, CLAP_EXT_GUI));
    const auto* gui = editor.gui;
    const auto* params =
        static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    if (!gui || !params || !gui->is_api_supported(plugin, api, false))
        return fail("Embedded PulpGain editor unavailable");

    const auto open_start = Clock::now();
    if (defect)
        std::this_thread::sleep_for(kDelay);
    if (!gui->create(plugin, api, false))
        return fail("CLAP GUI create failed");
    editor.created = true;
    std::uint32_t width = 0, height = 0;
    if (!gui->get_size(plugin, &width, &height) || width < 32 || height < 32 || width > 1600 ||
        height > 1200 || !window.open(width, height))
        return fail("Native parent window unavailable");
    window.pump();
    const auto blank = window.sample();
    if (!blank.count || blank.has_content())
        return fail("Native parent was not blank before attachment");
    if (!gui->set_parent(plugin, &window.parent) || !gui->show(plugin))
        return fail("CLAP GUI attach or show failed");

    const auto* timer_support = static_cast<const clap_plugin_timer_support_t*>(
        plugin->get_extension(plugin, CLAP_EXT_TIMER_SUPPORT));
    auto pump = [&] {
        loop.pump(plugin, timer_support);
        window.pump();
    };
    struct Frame {
        Clock::time_point observed;
        std::uint64_t hash;
    };
    auto wait_for_frame = [&](auto accepts) -> std::optional<Frame> {
        const auto deadline = Clock::now() + 2s;
        while (Clock::now() < deadline) {
            pump();
            const auto sample = window.sample();
            if (sample.has_content() && accepts(sample.hash))
                return Frame{Clock::now(), sample.hash};
            std::this_thread::sleep_for(2ms);
        }
        return std::nullopt;
    };
    const auto first_frame = wait_for_frame([](std::uint64_t) { return true; });
    if (!first_frame)
        return fail("No visible editor content");

    auto previous_frame = first_frame->observed;
    std::array<std::optional<std::uint64_t>, 2> gain_frames;
    std::vector<double> intervals;
    for (int tick = 0; tick < kIntervals + 4; ++tick) {
        const auto next_tick = previous_frame + 16ms + (defect ? kDelay : 0ms);
        while (Clock::now() < next_tick) {
            pump();
            std::this_thread::sleep_until(std::min(next_tick, Clock::now() + 2ms));
        }
        const auto previous_pixels = window.sample();
        if (!previous_pixels.has_content())
            break;
        auto& target = gain_frames[tick % 2];
        set_gain(plugin, params, tick % 2 == 0 ? -48.0 : 12.0);
        const auto next = wait_for_frame([&](std::uint64_t hash) {
            return hash != previous_pixels.hash && (!target || hash == *target);
        });
        if (!next)
            break;
        target = next->hash;
        if (tick >= 4)
            intervals.push_back(milliseconds(next->observed - previous_frame));
        previous_frame = next->observed;
    }

    std::vector<unsigned char> ballast(defect ? 16 * 1024 * 1024 : 0);
    volatile unsigned char* pages = ballast.data();
    for (std::size_t offset = 0; offset < ballast.size(); offset += 4096)
        pages[offset] = 1;
    const auto rss = rss_bytes();
    std::cout << "{\"product\":\"com.pulp.gain\",\"pid\":" << pid
              << ",\"defect\":" << (defect ? "true" : "false")
              << ",\"first_frame_ms\":" << milliseconds(first_frame->observed - open_start)
              << ",\"rss_bytes\":" << rss << ",\"frame_intervals_ms\":[";
    for (std::size_t index = 0; index < intervals.size(); ++index) {
        if (index)
            std::cout << ',';
        std::cout << intervals[index];
    }
    std::cout << "]}\n";
    return 0;
}
} // namespace

#if defined(_WIN32)
// Wide entry point so plug-in paths outside the active narrow code page load.
int wmain(int argc, wchar_t** argv) {
    if (argc != 3 || (wcscmp(argv[2], L"normal") != 0 && wcscmp(argv[2], L"defect") != 0))
        return fail("Usage: pulp-editor-ab-nonmac-probe PulpGain.clap normal|defect");
    return probe(std::filesystem::absolute(argv[1]), wcscmp(argv[2], L"defect") == 0);
}
#else
int main(int argc, char** argv) {
    PULP_PROBE_GUARD();
    if (argc != 3 || (std::strcmp(argv[2], "normal") != 0 && std::strcmp(argv[2], "defect") != 0))
        return fail("Usage: pulp-editor-ab-nonmac-probe PulpGain.clap normal|defect");
    return probe(std::filesystem::absolute(argv[1]), std::strcmp(argv[2], "defect") == 0);
}
#endif
