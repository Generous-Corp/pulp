// test_standalone_contract_editor_sdl_native.cpp: the contract editor's SDL
// window on a real display with a real child window in it. The
// child treats the keyboard as an editor that owns it does: on Linux it takes
// the X focus and hands unused keys back to the app's window, on Windows it
// waits to be given the focus and keeps what it does not use.
//
// Needs a display. Without one the run fails; it is never skipped.

#include <catch2/catch_test_macros.hpp>

#include "standalone_contract_editor_sdl_platform.hpp"
#include "standalone_contract_editor_sdl_window.hpp"
#include "support/plain_contract_processor.hpp"

#include <pulp/format/detail/standalone_contract_editor.hpp>
#include <pulp/format/editor_host.hpp>
#include <pulp/state/store.hpp>

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#endif

using namespace pulp;

namespace {

using Extent = std::pair<int, int>;

// What the child window saw. Reset for each run.
struct ChildLog {
    std::string typed;    // characters it used
    int spaces = 0;       // presses of Space that reached it
    int offered = 0;      // Spaces offered through the contract
    bool focused = false; // it has the keyboard now
    bool parent_at_detach = false;
};
ChildLog g_child;
ChildLog g_settings; // the plug-in settings editor's child

// The platform's child window.
#if defined(_WIN32)
class Child {
  public:
    explicit Child(ChildLog& log) : log_(&log) {}
    bool open(const format::NativeParent& parent, Extent size) {
        if (parent.kind != format::NativeParentKind::win32_window)
            return false;
        parent_ = static_cast<HWND>(parent.handle);
        WNDCLASSW cls{};
        cls.lpfnWndProc = &Child::proc;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = L"PulpTestStandaloneChild";
        RegisterClassW(&cls);
        const double scale = GetDpiForWindow(parent_) / 96.0;
        window_ = CreateWindowExW(0, cls.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 0, 0,
                                  static_cast<int>(size.first * scale),
                                  static_cast<int>(size.second * scale), parent_, nullptr,
                                  cls.hInstance, nullptr);
        if (window_ == nullptr)
            return false;
        SetWindowLongPtrW(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(log_));
        return true;
    }
    void close() {
        log_->parent_at_detach = IsWindow(parent_) != 0;
        if (window_ != nullptr)
            DestroyWindow(window_);
        window_ = nullptr;
    }
    void resize(Extent size) {
        const double scale = GetDpiForWindow(parent_) / 96.0;
        SetWindowPos(window_, nullptr, 0, 0, static_cast<int>(size.first * scale),
                     static_cast<int>(size.second * scale), SWP_NOZORDER | SWP_NOACTIVATE);
    }
    void idle() {
        log_->focused = GetFocus() == window_;
    }
    // Its size in the app window's units, and that window's own size.
    std::pair<Extent, Extent> extents() const {
        RECT child{}, parent{};
        GetClientRect(window_, &child);
        GetClientRect(parent_, &parent);
        return {{child.right, child.bottom}, {parent.right, parent.bottom}};
    }
    // Press and release a key as a keyboard would, with Ctrl or Alt held or not.
    void type(char key, bool control, bool alt = false) {
        BYTE keys[256] = {};
        GetKeyboardState(keys);
        keys[VK_CONTROL] = control ? 0x80 : 0;
        keys[VK_MENU] = alt ? 0x80 : 0;
        SetKeyboardState(keys);
        const WPARAM code = key == ' '   ? VK_SPACE
                            : key == ',' ? VK_OEM_COMMA
                                         : static_cast<WPARAM>(key - 'a' + 'A');
        const LPARAM scan =
            static_cast<LPARAM>(MapVirtualKeyW(static_cast<UINT>(code), MAPVK_VK_TO_VSC)) << 16;
        PostMessageW(window_, WM_KEYDOWN, code, scan | 1);
        PostMessageW(window_, WM_KEYUP, code, scan | 0xC0000001);
    }
    // The window menu's Move: the system then keeps this thread in its own loop
    // until Escape, as it does while the user drags the title bar.
    void start_move() {
        PostMessageW(parent_, WM_SYSCOMMAND, SC_MOVE, 0);
    }
    void end_move() {
        PostMessageW(parent_, WM_KEYDOWN, VK_ESCAPE, 1);
    }
    static bool moving() {
        GUITHREADINFO info{};
        info.cbSize = sizeof info;
        return GetGUIThreadInfo(GetCurrentThreadId(), &info) != 0 &&
               (info.flags & GUI_INMOVESIZE) != 0;
    }

  private:
    static LRESULT CALLBACK proc(HWND window, UINT message, WPARAM w, LPARAM l) {
        auto* log = reinterpret_cast<ChildLog*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (log != nullptr && message == WM_KEYDOWN && w == VK_SPACE)
            ++log->spaces;
        if (log != nullptr && message == WM_CHAR && w >= 0x20)
            log->typed += static_cast<char>(w);
        return DefWindowProcW(window, message, w, l);
    }
    ChildLog* log_;
    HWND parent_ = nullptr;
    HWND window_ = nullptr;
};
#else
class Child {
  public:
    explicit Child(ChildLog& log) : log_(&log) {}
    bool open(const format::NativeParent& parent, Extent size) {
        if (parent.kind != format::NativeParentKind::x11_window)
            return false;
        // Its own connection, as a UI library in the same app has.
        display_ = XOpenDisplay(nullptr);
        if (display_ == nullptr)
            return false;
        parent_ = static_cast<Window>(parent.window_id);
        window_ = XCreateSimpleWindow(display_, parent_, 0, 0, static_cast<unsigned>(size.first),
                                      static_cast<unsigned>(size.second), 0, 0, 0);
        XSelectInput(display_, window_, KeyPressMask | KeyReleaseMask | FocusChangeMask);
        XMapWindow(display_, window_);
        XSync(display_, False);
        return true;
    }
    void close() {
        XWindowAttributes attributes{};
        log_->parent_at_detach = XGetWindowAttributes(display_, parent_, &attributes) != 0;
        XDestroyWindow(display_, window_);
        XCloseDisplay(display_);
        display_ = nullptr;
    }
    void resize(Extent size) {
        XResizeWindow(display_, window_, static_cast<unsigned>(size.first),
                      static_cast<unsigned>(size.second));
        XSync(display_, False);
    }
    void idle() {
        XWindowAttributes attributes{};
        XGetWindowAttributes(display_, window_, &attributes);
        if (!asked_focus_ && attributes.map_state == IsViewable) {
            asked_focus_ = true;
            XSetInputFocus(display_, window_, RevertToParent, CurrentTime);
        }
        while (XPending(display_) > 0) {
            XEvent event;
            XNextEvent(display_, &event);
            if (event.type == FocusIn)
                log_->focused = true;
            if (event.type == FocusOut)
                log_->focused = false;
            if (event.type == KeyPress || event.type == KeyRelease)
                key(event);
        }
        XFlush(display_);
    }
    std::pair<Extent, Extent> extents() const {
        XWindowAttributes child{}, parent{};
        XGetWindowAttributes(display_, window_, &child);
        XGetWindowAttributes(display_, parent_, &parent);
        return {{child.width, child.height}, {parent.width, parent.height}};
    }
    // Through the X server, to whichever window has the keyboard.
    void type(char key, bool control, bool alt = false) {
        const auto press = [this](KeySym symbol, bool down) {
            XTestFakeKeyEvent(display_, XKeysymToKeycode(display_, symbol), down ? True : False,
                              CurrentTime);
        };
        const auto symbol = static_cast<KeySym>(key);
        if (control)
            press(XK_Control_L, true);
        if (alt)
            press(XK_Alt_L, true);
        press(symbol, true);
        press(symbol, false);
        if (alt)
            press(XK_Alt_L, false);
        if (control)
            press(XK_Control_L, false);
        XFlush(display_);
    }

  private:
    // Letters are text; everything else, and every Ctrl chord, goes back.
    void key(XEvent& event) {
        const KeySym symbol = XLookupKeysym(&event.xkey, 0);
        const bool letter = symbol >= XK_a && symbol <= XK_z;
        if (event.type == KeyPress && symbol == XK_space)
            ++log_->spaces;
        if (letter && (event.xkey.state & ControlMask) == 0) {
            if (event.type == KeyPress)
                log_->typed += static_cast<char>(symbol);
            return;
        }
        event.xkey.window = parent_;
        event.xkey.subwindow = window_;
        XSendEvent(display_, parent_, False, NoEventMask, &event);
    }
    ChildLog* log_;
    Display* display_ = nullptr;
    Window parent_ = 0;
    Window window_ = 0;
    bool asked_focus_ = false;
};
#endif

Child* g_open_child = nullptr;
Child* g_open_settings = nullptr;

class ChildEditor final : public format::Editor {
  public:
    explicit ChildEditor(format::EditorRole role)
        : log_(role == format::EditorRole::settings ? g_settings : g_child),
          open_(role == format::EditorRole::settings ? g_open_settings : g_open_child),
          child_(log_) {}
    bool supports_parent(format::NativeParentKind) const override {
        return true;
    }
    bool attach(const format::NativeParent& parent) override {
        if (!child_.open(parent, {static_cast<int>(size_.width), static_cast<int>(size_.height)}))
            return false;
        open_ = &child_;
        return true;
    }
    void detach() override {
        if (std::exchange(open_, nullptr) != nullptr)
            child_.close();
    }
    void invalidate() override {
        open_ = nullptr;
    }
    format::EditorSize size() const override {
        return size_;
    }
    bool set_size(const format::EditorSize& size) override {
        size_ = size;
        if (open_ != nullptr)
            child_.resize({static_cast<int>(size.width), static_cast<int>(size.height)});
        return true;
    }
    format::ViewSize size_hints() const override {
        format::ViewSize hints;
        hints.preferred_width = 400;
        hints.preferred_height = 300;
        hints.min_width = 200;
        hints.min_height = 150;
        return hints;
    }
    format::EditorSize adjust_size(const format::EditorSize& proposed) const override {
        return proposed;
    }
    void idle() override {
        child_.idle();
    }
    void visibility_changed(bool) override {}
    void focus_changed(bool) override {}
    format::EditorAutomation* automation() override {
        return nullptr;
    }
    format::KeyDisposition offer_key(const format::EditorKeyEvent& event) override {
        if (event.key == format::EditorKey::space && event.is_down)
            ++log_.offered;
        return format::KeyDisposition::forward;
    }

  private:
    format::EditorSize size_{400, 300, 1.0};
    ChildLog& log_;
    Child*& open_;
    Child child_;
};

class ChildFactory final : public format::EditorFactory {
  public:
    bool supports(format::EditorRole role) const override {
        return role == format::EditorRole::editor || role == format::EditorRole::settings;
    }
    std::unique_ptr<format::Editor> create(format::Processor&, format::EditorContext&,
                                           format::EditorRole role) override {
        return std::make_unique<ChildEditor>(role);
    }
};

// One thing to do and what must then become true, however many frames the
// window system takes over it.
struct Step {
    const char* name;
    std::function<void()> act;
    std::function<bool()> done;
};

} // namespace

TEST_CASE("the SDL window hosts a real child window, its size, its focus and its keys",
          "[standalone][standalone-sdl-native]") {
#if !defined(_WIN32)
    INFO("Run under xvfb-run with PULP_X11_TEST_ALLOW_INPUT=1 to isolate synthetic key events");
    const char* allow_input = std::getenv("PULP_X11_TEST_ALLOW_INPUT");
    REQUIRE(allow_input != nullptr);
    REQUIRE(std::strcmp(allow_input, "1") == 0);
#endif
    g_child = {};
    g_settings = {};
    test_support::PlainContractProcessor processor;
    state::StateStore store;
    ChildFactory factory;
    test_support::CountingPanel panel;
    int plays = 0;
    SDL_Window* window = nullptr;
    format::detail::StandaloneContractEditorOptions options;
    options.title = "Child";
    options.panels = {&panel};
    options.on_transport_key = [&] { ++plays; };
    options.on_window_ready = [&](void* w) { window = static_cast<SDL_Window*>(w); };

    const auto fills = [](Extent size) {
        const auto [child, parent] = g_open_child->extents();
        return child == size && parent == size;
    };
    // The settings window: the app's only other one.
    const auto settings_window = [&]() -> SDL_Window* {
        SDL_Window* other = nullptr;
        int count = 0;
        SDL_Window** windows = SDL_GetWindows(&count);
        for (int i = 0; i < count; ++i)
            if (windows[i] != window)
                other = windows[i];
        SDL_free(windows);
        return other;
    };
    Extent grown{};
#if defined(_WIN32)
    int ticks_in_move = 0;
#endif
    const std::vector<Step> steps = {
        {"the child fills the window and gets the keyboard", [] {},
         [&] {
             const auto [child, parent] = g_open_child->extents();
             return child == parent && child.first >= 400 && g_child.focused;
         }},
        {"the child follows the window",
         [&] {
             int w = 0, h = 0;
             SDL_GetWindowSize(window, &w, &h);
             grown = {w * 3 / 2, h * 3 / 2};
             SDL_SetWindowSize(window, grown.first, grown.second);
         },
         [&] { return fills(grown); }},
        {"text goes to the child", [] { g_open_child->type('a', false); },
         [] { return g_child.typed == "a"; }},
        {"Space plays", [] { g_open_child->type(' ', false); }, [&] { return plays == 1; }},
        {"Ctrl+K toggles the panel", [] { g_open_child->type('k', true); },
         [&] { return panel.toggles == 1; }},
#if defined(_WIN32)
        // An editor that stood still in a move would never end it: the run
        // would stop at the test's time limit.
        {"the editor ticks while the user moves the window", [] { g_open_child->start_move(); },
         [&] {
             if (Child::moving() && ++ticks_in_move == 10)
                 g_open_child->end_move();
             return ticks_in_move >= 10 && !Child::moving();
         }},
#endif
        {"text still goes to the child", [] { g_open_child->type('b', false); },
         [] { return g_child.typed.back() == 'b'; }},
        {"Ctrl+Alt+comma opens the settings, with the keyboard",
         [] { g_open_child->type(',', true, true); },
         [] {
             if (g_open_settings == nullptr)
                 return false;
             const auto [child, parent] = g_open_settings->extents();
             return child == parent && child.first >= 400 && g_settings.focused;
         }},
        {"text goes to the settings", [] { g_open_settings->type('s', false); },
         [] { return g_settings.typed == "s"; }},
        // `plays` is checked at the end.
        {"Space reaches the settings", [] { g_open_settings->type(' ', false); },
         [] { return g_settings.spaces == 1; }},
#if defined(_WIN32)
        // Xvfb has no window manager to minimize a window.
        {"the settings are minimized", [&] { SDL_MinimizeWindow(settings_window()); },
         [&] { return (SDL_GetWindowFlags(settings_window()) & SDL_WINDOW_MINIMIZED) != 0; }},
        {"the shortcut brings minimized settings back", [] { g_open_child->type(',', true, true); },
         [&] { return (SDL_GetWindowFlags(settings_window()) & SDL_WINDOW_MINIMIZED) == 0; }},
#endif
        {"the settings close alone",
         [&] {
             SDL_Event close{.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED};
             close.window.windowID = SDL_GetWindowID(settings_window());
             SDL_PushEvent(&close);
         },
         [&] { return g_open_settings == nullptr && settings_window() == nullptr; }},
    };
    std::size_t step = 0;
    int waited = 0;
    bool acted = false;
    options.on_idle = [&] {
        if (step == steps.size())
            return;
        if (!acted) {
            acted = true;
            // Printed at once: a run that hangs still names its step.
            std::fprintf(stderr, "step: %s\n", steps[step].name);
            steps[step].act();
            return;
        }
        if (steps[step].done()) {
            ++step;
            waited = 0;
            acted = false;
        }
        // About five seconds for one step.
        if (step == steps.size() || ++waited > 300) {
            SDL_Event close{.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED};
            close.window.windowID = SDL_GetWindowID(window);
            SDL_PushEvent(&close);
        }
    };
    const bool ran = format::detail::run_sdl_contract_editor(processor, store, factory, options);
    INFO("no display, or the editor did not attach: a failure, never a skip");
    REQUIRE(ran);
    INFO("stopped at: " << (step < steps.size() ? steps[step].name : "the end"));
    CHECK(step == steps.size());
    // One Space, one offer, one play, and no text from it or from Ctrl+K.
    CHECK(g_child.offered == 1);
    CHECK(plays == 1);
    CHECK(g_child.typed == "ab");
#if defined(_WIN32)
    CHECK(g_child.spaces == 0);
#else
    CHECK(g_child.spaces == 1);
#endif
    CHECK(panel.toggles == 1);
    CHECK(g_child.parent_at_detach);
    CHECK(g_settings.parent_at_detach);
}
