// One embedded CLAP editor per process. The HWND is visible off the virtual
// desktop so editors can paint through their normal window path.
#include "editor_ab_content.h"
#include "editor_ab_json.hpp"

#include <clap/clap.h>
#include <clap/ext/thread-check.h>
#include <clap/ext/timer-support.h>
#include <windows.h>

#include <psapi.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace {

using Clock = std::chrono::steady_clock;
using pulp::tools::editor_ab::Json;
constexpr auto kContentTimeout = std::chrono::seconds(2);
constexpr int kEvents = 32;
constexpr wchar_t kWindowClass[] = L"PulpEditorAbProbe";

#if defined(_M_ARM64EC)
constexpr char kArchitecture[] = "arm64ec";
#elif defined(_M_ARM64) || defined(__aarch64__)
constexpr char kArchitecture[] = "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
constexpr char kArchitecture[] = "x64";
#else
constexpr char kArchitecture[] = "other";
#endif

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

struct PathReceipt {
    std::string backend, path, adapter_name, adapter_class;
    bool operator==(const PathReceipt&) const = default;
};

struct Open {
    double attached_ms = -1, first_content_ms = -1;
    uint32_t width = 0, height = 0, dpi = 0;
    PathReceipt receipt;
    bool path_changed = false;
};

class Session {
  public:
    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    ~Session() {
        close();
        timer_ = nullptr;
        if (const auto* plugin = std::exchange(plugin_, nullptr))
            plugin->destroy(plugin);
        if (timer_window_) {
            for (auto id : timers_)
                KillTimer(timer_window_, id);
            DestroyWindow(timer_window_);
        }
        if (entry_initialized_)
            entry_->deinit();
        if (module_)
            FreeLibrary(module_);
    }

    bool load(const std::filesystem::path& file) {
        module_ =
            LoadLibraryExW(file.c_str(), nullptr,
                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!module_)
            return false;
        entry_ =
            reinterpret_cast<const clap_plugin_entry_t*>(GetProcAddress(module_, "clap_entry"));
        if (!entry_ || !clap_version_is_compatible(entry_->clap_version))
            return false;
        const auto utf8 = file.u8string();
        entry_initialized_ = entry_->init(reinterpret_cast<const char*>(utf8.c_str()));
        if (!entry_initialized_)
            return false;
        auto* factory =
            static_cast<const clap_plugin_factory_t*>(entry_->get_factory(CLAP_PLUGIN_FACTORY_ID));
        if (!factory || factory->get_plugin_count(factory) == 0)
            return false;
        const auto* descriptor = factory->get_plugin_descriptor(factory, 0);
        if (!descriptor || !descriptor->id || !*descriptor->id)
            return false;
        timer_window_ = CreateWindowExW(0, kWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                        GetModuleHandleW(nullptr), nullptr);
        if (!timer_window_)
            return false;
        std::string requested_id = descriptor->id;
        plugin_ = factory->create_plugin(factory, &host_, requested_id.c_str());
        if (!plugin_ || !plugin_->init(plugin_))
            return false;
        const auto* loaded = plugin_->desc;
        if (!loaded || !loaded->id || !*loaded->id || requested_id != loaded->id)
            return false;
        descriptor_id_ = std::move(requested_id);
        gui_ = static_cast<const clap_plugin_gui_t*>(plugin_->get_extension(plugin_, CLAP_EXT_GUI));
        timer_ = static_cast<const clap_plugin_timer_support_t*>(
            plugin_->get_extension(plugin_, CLAP_EXT_TIMER_SUPPORT));
        return gui_ && gui_->is_api_supported(plugin_, CLAP_WINDOW_API_WIN32, false);
    }

    bool open() {
        window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kWindowClass, L"Editor A/B",
                                  WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr),
                                  nullptr);
        if (!window_)
            return false;
        started_ = Clock::now();
        current_ = {};
        if (!gui_->create(plugin_, CLAP_WINDOW_API_WIN32, false))
            return false;
        created_ = true;
        if (!gui_->get_size(plugin_, &current_.width, &current_.height) || !current_.width ||
            !current_.height || current_.width > 16384 || current_.height > 16384)
            return false;
        const int width = static_cast<int>(current_.width);
        const int height = static_cast<int>(current_.height);
        if (!SetWindowPos(window_, nullptr, GetSystemMetrics(SM_XVIRTUALSCREEN) - width - 32,
                          GetSystemMetrics(SM_YVIRTUALSCREEN), width, height,
                          SWP_NOZORDER | SWP_NOACTIVATE))
            return false;
        current_.dpi = GetDpiForWindow(window_);
        ShowWindow(window_, SW_SHOWNOACTIVATE);
        clap_window_t parent{};
        parent.api = CLAP_WINDOW_API_WIN32;
        parent.win32 = window_;
        accepting_content_ = true;
        if (!gui_->set_parent(plugin_, &parent))
            return false;
        current_.attached_ms = elapsed(started_);
        shown_ = gui_->show(plugin_);
        if (!shown_)
            return false;

        const auto deadline = Clock::now() + kContentTimeout;
        while (current_.first_content_ms < 0 && Clock::now() < deadline && pump()) {
            if (current_.first_content_ms < 0)
                MsgWaitForMultipleObjectsEx(0, nullptr, 5, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        return !quit_;
    }

    bool interact(std::vector<double>& times) {
        // Find the actual child under a fixed point. WindowFromPoint cannot
        // hit-test a point outside the desktop.
        POINT point{static_cast<LONG>(current_.width / 2), static_cast<LONG>(current_.height / 2)};
        HWND target = window_;
        for (;;) {
            const auto child = ChildWindowFromPointEx(target, point, CWP_SKIPINVISIBLE);
            if (!child || child == target)
                break;
            MapWindowPoints(target, child, &point, 1);
            target = child;
        }
        DWORD target_process = 0;
        GetWindowThreadProcessId(target, &target_process);
        if (target == window_ || target_process != GetCurrentProcessId() ||
            GetWindowThreadProcessId(target, nullptr) != main_thread_)
            return false;

        for (int i = 0; i < kEvents; ++i) {
            if (!IsWindow(target))
                return false;
            const auto start = Clock::now();
            SendMessageW(target, WM_MOUSEMOVE, 0, MAKELPARAM(point.x - (i % 2), point.y));
            times.push_back(elapsed(start));
            if (!pump())
                return false;
        }
        return true;
    }

    double close() {
        if (!window_)
            return -1;
        accepting_content_ = false;
        const auto start = Clock::now();
        const bool hidden = !shown_ || gui_->hide(plugin_);
        if (created_)
            gui_->destroy(plugin_);
        const double ms = elapsed(start);
        shown_ = created_ = false;
        DestroyWindow(std::exchange(window_, nullptr));
        return hidden ? ms : -1;
    }

    const Open& observation() const {
        return current_;
    }

    const std::string& descriptor_id() const {
        return descriptor_id_;
    }

  private:
    static Session& from(const clap_host_t* host) {
        return *static_cast<Session*>(host->host_data);
    }

    bool pump() {
        // Acquire any work the plug-in published before requesting the callback.
        if (callback_requested_.exchange(false, std::memory_order_acq_rel))
            plugin_->on_main_thread(plugin_);
        MSG message{};
        // Bound a turn so a continuously posting editor cannot hide a timeout.
        for (int i = 0; i < 256 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++i) {
            if (message.message == WM_QUIT) {
                quit_ = true;
                return false;
            }
            if (message.hwnd == timer_window_ && message.message == WM_TIMER) {
                const auto id = static_cast<clap_id>(message.wParam);
                // Dispatch only from the host pump after init, outside plug-in GUI calls.
                if (timer_ && timers_.contains(id))
                    timer_->on_timer(plugin_, id);
                continue;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return true;
    }

    static void CLAP_ABI content(const clap_host_t* host, const char* backend, const char* path,
                                 const char* adapter_name, const char* adapter_class) {
        auto& self = from(host);
        if (GetCurrentThreadId() != self.main_thread_ || !self.accepting_content_ || !backend ||
            !path || !adapter_name || !adapter_class)
            return;
        auto& open = self.current_;
        PathReceipt receipt{backend, path, adapter_name, adapter_class};
        if (open.first_content_ms < 0) {
            open.first_content_ms = elapsed(self.started_);
            open.receipt = std::move(receipt);
        } else if (open.receipt != receipt) {
            open.path_changed = true;
        }
    }

    static const void* CLAP_ABI extension(const clap_host_t*, const char* id) {
        static const editor_ab_content_host_t frames{content};
        static const clap_host_thread_check_t threads{is_main, is_audio};
        static const clap_host_timer_support_t timers{register_timer, unregister_timer};
        if (!std::strcmp(id, EDITOR_AB_CONTENT_EXT))
            return &frames;
        if (!std::strcmp(id, CLAP_EXT_THREAD_CHECK))
            return &threads;
        if (!std::strcmp(id, CLAP_EXT_TIMER_SUPPORT))
            return &timers;
        return nullptr;
    }

    static bool CLAP_ABI is_main(const clap_host_t* host) {
        return GetCurrentThreadId() == from(host).main_thread_;
    }

    static bool CLAP_ABI is_audio(const clap_host_t*) {
        return false;
    }

    static bool CLAP_ABI register_timer(const clap_host_t* host, uint32_t period, clap_id* id) {
        auto& self = from(host);
        if (!is_main(host) || !self.plugin_ || !id || self.next_timer_ == CLAP_INVALID_ID)
            return false;
        const clap_id next = self.next_timer_++;
        self.timers_.insert(next);
        if (!SetTimer(self.timer_window_, next, period, nullptr)) {
            self.timers_.erase(next);
            return false;
        }
        *id = next;
        return true;
    }

    static bool CLAP_ABI unregister_timer(const clap_host_t* host, clap_id id) {
        auto& self = from(host);
        if (!is_main(host) || !self.timers_.contains(id) || !KillTimer(self.timer_window_, id))
            return false;
        // A queued WM_TIMER can still arrive after KillTimer. IDs are never reused.
        self.timers_.erase(id);
        return true;
    }

    static void CLAP_ABI ignore(const clap_host_t*) {}
    static void CLAP_ABI request_callback(const clap_host_t* host) {
        from(host).callback_requested_.store(true, std::memory_order_release);
    }

    const DWORD main_thread_ = GetCurrentThreadId();
    clap_host_t host_{CLAP_VERSION, this,   "pulp-editor-ab-probe", "Pulp", "", "1.0", extension,
                      ignore,       ignore, request_callback};
    HMODULE module_ = nullptr;
    const clap_plugin_entry_t* entry_ = nullptr;
    const clap_plugin_t* plugin_ = nullptr;
    std::string descriptor_id_;
    const clap_plugin_gui_t* gui_ = nullptr;
    const clap_plugin_timer_support_t* timer_ = nullptr;
    HWND window_ = nullptr, timer_window_ = nullptr;
    clap_id next_timer_ = 1;
    std::unordered_set<clap_id> timers_;
    std::atomic<bool> callback_requested_{false};
    bool entry_initialized_ = false, created_ = false, shown_ = false;
    bool accepting_content_ = false, quit_ = false;
    Clock::time_point started_{};
    Open current_;
};

void receipt(Json& j, const Open& obs) {
    j.obj("path_receipt")
        .str("backend", obs.receipt.backend)
        .str("render_path", obs.receipt.path)
        .str("adapter_name", obs.receipt.adapter_name)
        .str("adapter_class", obs.receipt.adapter_class)
        .boolean("path_changed", obs.path_changed)
        .end_obj()
        .integer("width", obs.width)
        .integer("height", obs.height)
        .integer("dpi", obs.dpi);
}

int fail(int code, const char* reason) {
    std::fprintf(stderr, "editor-ab-probe: %s\n", reason);
    return code;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::filesystem::path file, out;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::wstring_view arg = argv[i];
        if (arg == L"--plugin")
            file = argv[i + 1];
        else if (arg == L"--out")
            out = argv[i + 1];
        else if (arg != L"--format" || std::wstring_view(argv[i + 1]) != L"clap")
            return fail(2, "supported arguments: --format clap --plugin FILE --out JSON");
    }
    if (argc % 2 == 0 || file.empty() || out.empty() || file.extension() != L".clap")
        return fail(2, "expected --plugin FILE.clap and --out JSON");
    std::error_code path_error;
    file = std::filesystem::absolute(file, path_error);
    if (path_error)
        return fail(3, "cannot resolve CLAP path");

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassW(&wc))
        return fail(4, "cannot register HWND class");

    Session session;
    if (!session.load(file))
        return fail(3, "cannot load an embedded Win32 CLAP editor");
    if (!session.open())
        return fail(4, "initial CLAP editor open failed");
    // Input-triggered paint must never turn a startup timeout into first content.
    auto initial = session.observation();
    std::vector<double> events;
    if (initial.first_content_ms >= 0) {
        if (!session.interact(events))
            events.clear();
        initial.path_changed = session.observation().path_changed;
    }
    const auto first_close = session.close();
    if (first_close < 0)
        return fail(4, "initial CLAP editor hide failed");
    if (!session.open())
        return fail(4, "CLAP editor reopen failed");
    const auto reopened = session.observation();
    const auto final_close = session.close();
    if (final_close < 0)
        return fail(4, "final CLAP editor hide failed");

    PROCESS_MEMORY_COUNTERS memory{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof memory))
        return fail(4, "cannot read process peak working set");

    Json json;
    json.obj()
        .integer("schema_version", 2)
        .str("platform", "win32")
        .str("architecture", kArchitecture)
        .str("format", "clap")
        .str("clap_id", session.descriptor_id())
        .num("editor_open_ms", initial.attached_ms)
        .num("editor_first_content_ms", initial.first_content_ms)
        .str("first_content_via", initial.first_content_ms >= 0 ? EDITOR_AB_CONTENT_EXT : "")
        .integer("max_rss_bytes", memory.PeakWorkingSetSize);
    receipt(json, initial);
    json.arr("steps").obj().str("name", "editor_open").end_obj();
    double total = 0;
    json.obj().str("name", "mouse_move").arr("event_ms");
    for (double event : events) {
        total += event;
        json.num(nullptr, event);
    }
    json.end_arr()
        .integer("events", events.size())
        .num("event_ms_total", total)
        .end_obj()
        .obj()
        .str("name", "editor_close")
        .num("close_ms", first_close)
        .end_obj()
        .obj()
        .str("name", "final_close")
        .num("close_ms", final_close)
        .end_obj()
        .end_arr()
        .arr("reopens")
        .obj()
        .integer("index", 0)
        .boolean("ok", reopened.first_content_ms >= 0)
        .num("attached_ms", reopened.attached_ms)
        .num("first_content_ms", reopened.first_content_ms)
        .str("first_content_via", reopened.first_content_ms >= 0 ? EDITOR_AB_CONTENT_EXT : "");
    receipt(json, reopened);
    json.end_obj().end_arr().end_obj();

    std::ofstream output(out, std::ios::binary);
    output << json.out << '\n';
    output.close();
    return output ? 0 : fail(4, "cannot write observations");
}
