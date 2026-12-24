#include "standalone_contract_editor_sdl_window.hpp"

#include "standalone_contract_editor_rules.hpp"
#include "standalone_contract_editor_sdl_events.hpp"
#include "standalone_contract_editor_sdl_platform.hpp"

#include <pulp/format/audio_midi_settings.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/editor_drop_target.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/standalone_panel.hpp>
#include <pulp/platform/test_visibility.hpp>
#include <pulp/runtime/log.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__linux__)
#include <clocale>
#endif

namespace pulp::format::detail {
namespace {

// ── The editor window ────────────────────────────────────────────────────────

/// One SDL window and the editor session in it.
class SdlEditorWindow {
  public:
    explicit SdlEditorWindow(const SdlStandaloneSeams& seams) : seams_(seams) {}
    ~SdlEditorWindow() {
        close();
    }
    SdlEditorWindow(const SdlEditorWindow&) = delete;
    SdlEditorWindow& operator=(const SdlEditorWindow&) = delete;

    /// Create the hidden window at the session's size, inside the screen, and
    /// attach the editor. `session` keeps its hooks pointed at this window.
    bool open(std::unique_ptr<ContractEditorSession> session, const std::string& title,
              double visible_width, double visible_height) {
        session_ = std::move(session);
        const auto size = session_->size();
        SDL_WindowFlags flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (session_->resizable())
            flags |= SDL_WINDOW_RESIZABLE;
        window_ = SDL_CreateWindow(title.c_str(), std::max(1, static_cast<int>(size.width)),
                                   std::max(1, static_cast<int>(size.height)), flags);
        if (window_ == nullptr) {
            runtime::log_error("Standalone: no editor window ({})", SDL_GetError());
            return false;
        }
        scale_ = window_scale();
        fit_to_screen(visible_width, visible_height);
        apply_limits();
        resize_window(session_->size());
        SDL_SetWindowPosition(window_, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        // The editor may look the window up over a display connection of its own,
        // so the display must have it, at its size, by now.
        SDL_SyncWindow(window_);
        parent_ = seams_.native_parent ? seams_.native_parent(window_) : sdl_native_parent(window_);
        if (!session_->attach(parent_)) {
            runtime::log_error("Standalone: the editor did not attach to its window");
            return false;
        }
        // No set_scale(): a child window reads its own display's scale, and
        // one that is told a scale stops following it.
        return true;
    }

    void show() {
        shown_ = true;
        session_->visibility_changed(true);
        // A test run's window is mapped where nobody sees it.
        if (platform::test_windows_offscreen()) {
            SDL_SetWindowPosition(window_, -32000, -32000);
            SDL_SetWindowOpacity(window_, 0.0f);
        }
        SDL_ShowWindow(window_);
        focus_editor();
    }

    /// An orderly close: the window still exists while the editor detaches.
    void close() {
        if (session_) {
            closing_ = true;
            end_drag();
            if (shown_)
                session_->visibility_changed(false);
            session_->detach();
            session_.reset();
        }
        if (window_ != nullptr)
            SDL_DestroyWindow(window_);
        window_ = nullptr;
        parent_ = {};
        shown_ = false;
        closing_ = false;
    }

    /// The editor asks for another size. It takes the size before the window
    /// changes, so a refusal leaves both as they were.
    bool request_resize(const EditorSize& size) {
        if (window_ == nullptr || !session_ || closing_)
            return false;
        // The window manager owns the size of a maximized or full-screen window.
        if ((SDL_GetWindowFlags(window_) & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN)) != 0)
            return false;
        auto width = size.width;
        auto height = size.height;
        bool snapped = false;
        if (!session_->set_host_size(width, height, snapped))
            return false;
        resize_window({width, height, size.scale});
        return true;
    }

    /// Act on an event of this window; other windows' events are not ours.
    void handle(const SDL_Event& event) {
        if (window_ == nullptr || !session_ || closing_ ||
            event.window.windowID != SDL_GetWindowID(window_))
            return;
        switch (event.type) {
        case SDL_EVENT_WINDOW_RESIZED:
            window_resized(event.window.data1, event.window.data2);
            break;
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: {
            const double scale = window_scale();
            if (scale == scale_)
                break;
            // The editor keeps its size in its own units, so the window grows
            // or shrinks with the display it moved to.
            scale_ = scale;
            apply_limits();
            resize_window(session_->size());
            break;
        }
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            focus_editor();
            break;
        default:
            break;
        }
    }

    /// Pass on a drag from another application. SDL's window receives it even
    /// when it is over the editor's child window.
    void handle_drop(const SDL_DropEvent& event) {
        if (window_ == nullptr || !session_ || closing_ ||
            event.windowID != SDL_GetWindowID(window_))
            return;
        auto* target = editor_drop_target_of(session_->editor());
        if (target == nullptr)
            return;
        switch (event.type) {
        case SDL_EVENT_DROP_BEGIN:
            // Nothing of an earlier drag whose end never came.
            drop_ = {};
            break;
        case SDL_EVENT_DROP_POSITION:
            dragging_ = true;
            target->drag_moved(event.x, event.y);
            break;
        case SDL_EVENT_DROP_FILE:
            if (event.data != nullptr)
                drop_.files.emplace_back(event.data);
            break;
        case SDL_EVENT_DROP_TEXT:
            // SDL sends dropped text one line at a time.
            if (event.data != nullptr)
                drop_.text += (drop_.text.empty() ? "" : "\n") + std::string(event.data);
            break;
        case SDL_EVENT_DROP_COMPLETE: {
            const auto drop = std::exchange(drop_, {});
            if (drop.files.empty() && drop.text.empty()) {
                end_drag();
                break;
            }
            dragging_ = false;
            target->dropped(drop, event.x, event.y);
            break;
        }
        default:
            break;
        }
    }

    /// Take the size the window has now, ahead of the event that reports it.
    void follow_window() {
        int width = 0, height = 0;
        if (window_ != nullptr && session_ && !closing_ &&
            SDL_GetWindowSize(window_, &width, &height) &&
            (to_window(session_->size().width) != width ||
             to_window(session_->size().height) != height))
            window_resized(width, height);
    }

    /// Bring the window in front of the app's others.
    void raise() {
        if (!shown_)
            return;
        // Raising alone leaves a minimized window where it is. Restoring any
        // other would undo a maximized one.
        if ((SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED) != 0)
            SDL_RestoreWindow(window_);
        SDL_RaiseWindow(window_);
    }

    /// The editor's session, or null while there is none to call.
    ContractEditorSession* session() const {
        return closing_ ? nullptr : session_.get();
    }
    SDL_Window* window() const {
        return window_;
    }
    const NativeParent& parent() const {
        return parent_;
    }

  private:
    void end_drag() {
        drop_ = {};
        if (!std::exchange(dragging_, false))
            return;
        if (auto* target = editor_drop_target_of(session_->editor()))
            target->drag_left();
    }

    double window_scale() const {
        const double scale =
            seams_.window_scale ? seams_.window_scale(window_) : sdl_window_scale(window_);
        return scale > 0.0 ? scale : 1.0;
    }
    int to_window(std::uint32_t editor_units) const {
        return std::max(1, static_cast<int>(std::lround(editor_units * scale_)));
    }
    std::uint32_t to_editor(int window_units) const {
        return static_cast<std::uint32_t>(std::max(1L, std::lround(window_units / scale_)));
    }

    void fit_to_screen(double visible_width, double visible_height) {
        if (visible_width <= 0.0 || visible_height <= 0.0) {
            const auto display = SDL_GetDisplayForWindow(window_);
            SDL_Rect area{};
            // A remote desktop can report a display with no work area.
            if (!SDL_GetDisplayUsableBounds(display, &area) &&
                !SDL_GetDisplayBounds(display, &area))
                return;
            visible_width = area.w / scale_;
            visible_height = area.h / scale_;
        }
        // X11 knows the frame only once the window manager has drawn it, so
        // leave at least the margin the view standalone leaves.
        constexpr int kMargin = 16;
        int top = 0, left = 0, bottom = 0, right = 0;
        SDL_GetWindowBordersSize(window_, &top, &left, &bottom, &right);
        auto size = session_->size();
        if (fit_standalone_editor(session_->size_hints(), size.width, size.height, visible_width,
                                  visible_height, std::max(left + right, kMargin) / scale_,
                                  std::max(top + bottom, kMargin) / scale_))
            session_->set_size(size.width, size.height);
    }

    void apply_limits() {
        if (!session_->resizable())
            return;
        const auto hints = session_->size_hints();
        if (hints.min_width > 0 && hints.min_height > 0)
            SDL_SetWindowMinimumSize(window_, to_window(hints.min_width),
                                     to_window(hints.min_height));
        if (hints.max_width > 0 && hints.max_height > 0)
            SDL_SetWindowMaximumSize(window_, to_window(hints.max_width),
                                     to_window(hints.max_height));
        if (hints.aspect_ratio > 0.0) {
            const auto aspect = static_cast<float>(hints.aspect_ratio);
            SDL_SetWindowAspectRatio(window_, aspect, aspect);
        }
    }

    // The editor already has `size`: the resize event that follows for exactly
    // that size is an echo, not a resize by the user.
    void resize_window(const EditorSize& size) {
        const int width = to_window(size.width);
        const int height = to_window(size.height);
        int current_width = 0, current_height = 0;
        SDL_GetWindowSize(window_, &current_width, &current_height);
        if (current_width == width && current_height == height) {
            echo_.reset();
            return;
        }
        echo_ = std::pair{width, height};
        SDL_SetWindowSize(window_, width, height);
    }

    void window_resized(int width, int height) {
        const bool echo = echo_ == std::pair{width, height};
        echo_.reset();
        if (echo || width < 1 || height < 1)
            return;
        // A size the window took goes through the editor's limits and aspect.
        // When they change it, the session asks for the corrected size once
        // the window has been left alone for a moment.
        auto editor_width = to_editor(width);
        auto editor_height = to_editor(height);
        bool snapped = false;
        session_->set_host_size(editor_width, editor_height, snapped);
    }

    // The keyboard belongs to the editor's child window. An X11 child takes it
    // by itself when this window gets it; a Windows child has to be given it.
    void focus_editor() {
#if defined(_WIN32)
        const auto window = static_cast<HWND>(parent_.handle);
        if (parent_.kind != NativeParentKind::win32_window || GetFocus() != window)
            return;
        if (HWND child = GetWindow(window, GW_CHILD))
            SetFocus(child);
#endif
    }

    const SdlStandaloneSeams& seams_;
    std::unique_ptr<ContractEditorSession> session_;
    SDL_Window* window_ = nullptr;
    NativeParent parent_;
    double scale_ = 1.0;
    std::optional<std::pair<int, int>> echo_;
    EditorDrop drop_;
    bool dragging_ = false;
    bool shown_ = false;
    bool closing_ = false;
};

/// A settings window beside the main one: the plug-in's own settings, or the
/// app's Audio/MIDI form. The app's loop opens, ticks and closes it. Whatever
/// asks for one of these, an editor's callback included, only leaves a note for
/// that loop, so no session is destroyed inside a call it made.
class SdlSettingsWindow {
  public:
    using MakeSession =
        std::function<std::unique_ptr<ContractEditorSession>(ContractEditorSession::HostHooks)>;

    /// `hooks` are the main window's, and `make_session` may add to them; the
    /// two that act on a window are replaced with this window's own.
    SdlSettingsWindow(const SdlStandaloneSeams& seams,
                      const StandaloneContractEditorOptions& options, std::string title,
                      ContractEditorSession::HostHooks hooks, MakeSession make_session,
                      const bool& app_closed)
        : options_(options), title_(std::move(title)), hooks_(std::move(hooks)),
          make_session_(std::move(make_session)), app_closed_(app_closed), window_(seams) {}

    void request_open() {
        open_requested_ = true;
    }
    void request_close() {
        close_requested_ = true;
    }

    /// Once per frame of the app's loop.
    void run_frame() {
        if (close_requested_) {
            close();
            // The editor may have closed the app while it detached.
            if (app_closed_)
                return;
        }
        if (std::exchange(open_requested_, false)) {
            if (window_.session() != nullptr)
                window_.raise();
            else if (!open())
                close();
        }
        tick();
    }
    /// Tick the editor, unless its window or the app is about to close.
    void tick() {
        if (auto* session = window_.session();
            session != nullptr && !close_requested_ && !app_closed_)
            session->tick();
    }
    void close() {
        window_.close();
        close_requested_ = false;
    }
    SdlEditorWindow& window() {
        return window_;
    }

  private:
    // False when there is nothing to keep. Every step calls the editor, which
    // may close either window; it is then not shown.
    bool open() {
        auto hooks = hooks_;
        hooks.request_resize = [this](const EditorSize& size) {
            return window_.request_resize(size);
        };
        hooks.host_action = [this](const HostActionRequest& request) {
            if (request.action == HostAction::open_settings)
                return options_.on_open_settings ? options_.on_open_settings() : false;
            if (request.action != HostAction::close_editor)
                return false;
            request_close();
            return true;
        };
        auto session = make_session_(std::move(hooks));
        if (!session) {
            runtime::log_error("Standalone: no editor was built for \"{}\"", title_);
            return false;
        }
        if (app_closed_ || !window_.open(std::move(session), title_, options_.screen_visible_width,
                                         options_.screen_visible_height))
            return false;
        if (!options_.headless && !app_closed_ && !close_requested_)
            window_.show();
        return true;
    }

    const StandaloneContractEditorOptions& options_;
    std::string title_;
    ContractEditorSession::HostHooks hooks_;
    MakeSession make_session_;
    const bool& app_closed_;
    bool open_requested_ = false;
    bool close_requested_ = false;
    SdlEditorWindow window_;
};

/// Runs frames while the user holds a window's edge or title bar on Windows.
/// The system then keeps the thread in a loop of its own and SDL returns no
/// events, but it tells event watches, at timer rate, that the window wants
/// drawing. Without this the editor stands still until the button is let go.
/// SDL does the same while a popup menu owned by the window is open, so an
/// editor that shows one is ticked from inside its own menu call, as a plug-in
/// host's timer does too.
class SdlLiveFrames {
  public:
    explicit SdlLiveFrames(std::function<void(SDL_WindowID)> frame) : frame_(std::move(frame)) {
        SDL_AddEventWatch(&SdlLiveFrames::seen, this);
    }
    ~SdlLiveFrames() {
        SDL_RemoveEventWatch(&SdlLiveFrames::seen, this);
    }
    SdlLiveFrames(const SdlLiveFrames&) = delete;
    SdlLiveFrames& operator=(const SdlLiveFrames&) = delete;

  private:
    static bool SDLCALL seen(void* self, SDL_Event* event) {
        const auto& live = *static_cast<SdlLiveFrames*>(self);
        // `data1` is 1 only inside that loop. A watch runs on whichever thread
        // sends the event.
        if (event->type == SDL_EVENT_WINDOW_EXPOSED && event->window.data1 == 1 &&
            SDL_IsMainThread())
            live.frame_(event->window.windowID);
        return true;
    }
    std::function<void(SDL_WindowID)> frame_;
};

} // namespace

bool run_sdl_contract_editor(Processor& processor, state::StateStore& store, EditorFactory& factory,
                             const StandaloneContractEditorOptions& given,
                             const SdlStandaloneSeams& seams) {
    auto options = given;
    if (options.headless && options.screenshot_path.empty() && !options.on_headless_dump) {
        runtime::log_error("Standalone: a headless contract editor needs a screenshot path");
        return false;
    }
    if (options.headless && !options.key_steps.empty()) {
        runtime::log_error("Standalone: this platform cannot synthesize keys for a headless run");
        return false;
    }
    // This window is the standalone app's editor host: a processor with no
    // published context is marked so, and a plug-in host's is refused.
    if (!processor.has_runtime_context())
        processor.set_editor_host_kind(EditorHostKind::standalone);
    if (processor.editor_host_kind() != EditorHostKind::standalone) {
        runtime::log_error(
            "Standalone: the processor's runtime context is not the standalone app's");
        return false;
    }
#if defined(__linux__)
    // An X11 editor asks the C library which input method the user types with.
    // Only the character type: number formats stay as the app has them.
    std::setlocale(LC_CTYPE, "");
#endif

    // Destroyed in reverse: window and editor, then the tasks they may have
    // posted, then SDL's video.
    SdlVideo video(seams.video_driver);
    if (!video.ok())
        return false;
    SdlMainThreadTasks tasks;
    bool closed = false;
    SdlEditorWindow window(seams);

    ContractEditorSession::HostHooks hooks;
#if defined(__linux__)
    // The X11 child sends this window only keys the editor did not use.
    hooks.keys_after_native_pass = true;
#endif
    hooks.offscreen = options.headless;
    hooks.request_resize = [&window](const EditorSize& size) {
        return window.request_resize(size);
    };
    hooks.host_action = [&closed, &options](const HostActionRequest& request) {
        if (request.action == HostAction::open_settings)
            return options.on_open_settings ? options.on_open_settings() : false;
        if (request.action != HostAction::close_editor)
            return false;
        closed = true;
        return true;
    };
    // The windows drive the ticks, so there is no second clock to stop.
    const auto make_session = [&](EditorFactory& from, EditorRole role,
                                  ContractEditorSession::HostHooks session_hooks) {
        return ContractEditorSession::create(processor, store, from, std::move(session_hooks),
                                             ContractEditorSession::IdleSource::host_driven, role);
    };
    std::optional<SdlSettingsWindow> plugin_settings, audio_settings;
    if (factory.supports(EditorRole::settings))
        plugin_settings.emplace(
            seams, options, processor.descriptor().name + " Settings", hooks,
            [&](ContractEditorSession::HostHooks its_hooks) {
                return make_session(factory, EditorRole::settings, std::move(its_hooks));
            },
            closed);
    if (auto* form = options.settings_form; form && options.settings_form_host) {
        // The form is given the app's processor because the contract asks for
        // one. It must not touch it: what it needs is in AudioMidiSettings,
        // which no other editor gets.
        audio_settings.emplace(
            seams, options, "Audio/MIDI Settings", hooks,
            [&, form,
             settings = options.settings_form_host](ContractEditorSession::HostHooks its_hooks) {
                its_hooks.extension = [settings](std::string_view id) -> void* {
                    return id == audio_midi_settings_extension_id ? settings : nullptr;
                };
                settings->refresh();
                return make_session(*form, EditorRole::editor, std::move(its_hooks));
            },
            closed);
        options.on_open_settings = [&audio_settings] {
            audio_settings->request_open();
            return true;
        };
    }
    const auto each_settings = [&](const auto& call) {
        for (auto* window : {&plugin_settings, &audio_settings})
            if (*window)
                call(**window);
    };
    auto session = make_session(factory, EditorRole::editor, std::move(hooks));
    if (!session) {
        runtime::log_error("Standalone: the editor factory built no editor");
        return false;
    }

    // There is no menu bar; the model still names every item and its shortcut.
    SdlAppKeys keys(
        build_standalone_menu(
            options, plugin_settings.has_value(), processor.descriptor().name,
            {.open_plugin_settings = [&plugin_settings] { plugin_settings->request_open(); },
             .close_window = [&closed] { closed = true; }}),
        options.on_transport_key);
    if (options.test_on_app_menu)
        options.test_on_app_menu(keys.items());

    if (!window.open(std::move(session), options.title, options.screen_visible_width,
                     options.screen_visible_height))
        return false;
    auto* editor = window.session();
#if defined(_WIN32)
    SdlChildKeyHook key_hook(
        [&](void* child) {
            const auto owns = [child](const SdlEditorWindow& w) {
                return w.window() != nullptr &&
                       IsChild(static_cast<HWND>(w.parent().handle), static_cast<HWND>(child)) != 0;
            };
            SdlChildKeyHook::Target target;
            if (owns(window))
                target = {window.session(), true};
            each_settings([&](SdlSettingsWindow& settings) {
                if (owns(settings.window()))
                    target = {settings.window().session(), false};
            });
            return target;
        },
        keys);
#endif
    for (auto* panel : options.panels)
        panel->set_primary_window(sdl_panel_window(window.parent()));
    if (options.on_window_ready)
        options.on_window_ready(window.window());
    if (!options.headless && !closed)
        window.show();

    using Clock = SdlMainThreadTasks::Clock;
    constexpr auto kFrame = std::chrono::microseconds(16667);
    auto frame_end = Clock::now() + kFrame;
    // True only while the loop waits for events: a frame run from inside one of
    // the editor's own calls would enter the editor twice.
    bool waiting = false;
    // The open settings window with this id, or null.
    const auto settings_window = [&](SDL_WindowID id) {
        SdlSettingsWindow* found = nullptr;
        each_settings([&](SdlSettingsWindow& settings) {
            SDL_Window* w = settings.window().window();
            if (w != nullptr && id != 0 && SDL_GetWindowID(w) == id)
                found = &settings;
        });
        return found;
    };
    const SdlLiveFrames live_frames([&](SDL_WindowID moved) {
        const auto now = Clock::now();
        if (!waiting || closed || options.headless || now < frame_end || moved == 0 ||
            (moved != SDL_GetWindowID(window.window()) && settings_window(moved) == nullptr))
            return;
        waiting = false;
        frame_end = now + kFrame;
        window.follow_window();
        each_settings([](SdlSettingsWindow& settings) { settings.window().follow_window(); });
        tasks.run_due();
        if (!closed) {
            editor->tick();
            // No window opens or closes in here: the system is using one.
            each_settings([](SdlSettingsWindow& settings) { settings.tick(); });
            if (options.on_idle)
                options.on_idle();
        }
        waiting = true;
    });

    const auto handle = [&](const SDL_Event& event) {
        waiting = false;
        const auto id = SDL_GetWindowID(window.window());
        if (event.type == SDL_EVENT_QUIT ||
            (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == id))
            closed = true;
        else if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) {
            if (event.key.windowID == id)
                sdl_window_key(*editor, true, keys, event.key);
            // Space plays only from the main window, as on macOS.
            else if (auto* settings = settings_window(event.key.windowID))
                sdl_window_key(*settings->window().session(), false, keys, event.key);
        } else if (event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST) {
            window.handle(event);
            each_settings([&](SdlSettingsWindow& settings) { settings.window().handle(event); });
            if (auto* settings = settings_window(event.window.windowID);
                settings != nullptr && event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                settings->request_close();
        } else if (event.type >= SDL_EVENT_DROP_FILE && event.type <= SDL_EVENT_DROP_POSITION) {
            window.handle_drop(event.drop);
            each_settings(
                [&](SdlSettingsWindow& settings) { settings.window().handle_drop(event.drop); });
        }
        waiting = true;
    };

    bool ok = true;
    int frame = 0;
    int capture_at = -1;
    while (!closed) {
        waiting = true;
        sdl_pump_until(frame_end, closed, handle);
        waiting = false;
        // After a stall, carry on from now rather than catching up.
        frame_end = std::max(frame_end + kFrame, Clock::now());
        if (!closed)
            tasks.run_due();
        keys.run_pending(closed);
        // Once the window is closing, the editor gets no further tick.
        if (closed)
            break;
        editor->tick();
        if (plugin_settings && frame == options.test_open_plugin_settings_frame)
            plugin_settings->request_open();
        each_settings([&](SdlSettingsWindow& settings) {
            if (!closed)
                settings.run_frame();
        });
        if (options.on_idle)
            options.on_idle();
        ++frame;
        if (!options.headless || closed)
            continue;
        if (capture_at < 0)
            capture_at = frame + std::max(1, options.screenshot_frame_delay);
        if (frame < capture_at)
            continue;
        if (options.on_headless_dump)
            options.on_headless_dump();
        if (!options.screenshot_path.empty())
            ok = sdl_write_editor_frame(*editor, options.screenshot_path);
        break;
    }

    // The settings editors go first, while the main editor is still attached.
    // Tool windows are told while the window they sit beside still exists.
    closed = true;
    each_settings([](SdlSettingsWindow& settings) { settings.close(); });
    for (auto* panel : options.panels)
        panel->set_primary_window(nullptr);
    window.close();
    return ok;
}

} // namespace pulp::format::detail
