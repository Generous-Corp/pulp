// test_standalone_contract_editor_sdl_window.cpp: the contract-editor standalone's SDL window,
// on SDL's dummy video driver with a recording editor. No display is needed, so
// it runs on every desktop platform, macOS included, where the app itself uses
// an AppKit window instead.

#include <catch2/catch_test_macros.hpp>

#include "standalone_contract_editor_rules.hpp"
#include "standalone_contract_editor_sdl_events.hpp"
#include "standalone_contract_editor_sdl_window.hpp"
#include "support/plain_contract_processor.hpp"
#include "support/recording_contract_editor.hpp"

#include <pulp/events/main_thread_dispatcher.hpp>
#include <pulp/format/audio_midi_settings.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/editor_drop_target.hpp>
#include <pulp/state/store.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace pulp;
using format::detail::run_sdl_contract_editor;
using format::detail::SdlMainThreadTasks;
using format::detail::SdlStandaloneSeams;
using format::detail::StandaloneContractEditorOptions;
using test_support::contract_config;
using test_support::contract_log;

namespace {

// One run of the window. `on_frame(n)` runs after the editor's n-th tick; the
// run closes itself after `kLastFrame`, so a broken close fails, not hangs.
struct Run {
    static constexpr int kLastFrame = 120;

    Run() {
        test_support::reset_contract_recording();
        seams.video_driver = "dummy";
        seams.native_parent = [this](SDL_Window* w) {
            format::NativeParent parent;
            parent.kind = format::NativeParentKind::win32_window;
            parent.handle = w;
            window = w;
            id = SDL_GetWindowID(w);
            if (main_id == 0)
                main_id = id;
            return parent;
        };
        seams.window_scale = [this](SDL_Window*) { return scale; };
        options.title = "Standalone";
    }

    bool operator()() {
        int frame = 0;
        options.on_idle = [this, frame]() mutable {
            ++frame;
            frames = frame;
            if (on_frame)
                on_frame(frame);
            if (frame >= kLastFrame)
                close_app();
        };
        return run_sdl_contract_editor(processor, store, *factory_used, options, seams);
    }

    void push(SDL_Event event) {
        event.window.windowID = id;
        SDL_PushEvent(&event);
    }
    void close() {
        push({.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED});
    }
    // `id` is the newest window; the app ends with its first.
    void close_app() {
        id = main_id;
        close();
    }
    void drop(SDL_EventType type, const char* data = nullptr, float x = 0, float y = 0) {
        SDL_Event event{};
        event.type = type;
        event.drop.windowID = id;
        event.drop.data = data;
        event.drop.x = x;
        event.drop.y = y;
        SDL_PushEvent(&event);
    }
    void key(SDL_Scancode scancode, SDL_Keymod mod = SDL_KMOD_NONE, bool down = true,
             bool repeat = false) {
        SDL_Event event{};
        event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        event.key.windowID = id;
        event.key.scancode = scancode;
        event.key.key = SDL_GetKeyFromScancode(scancode, SDL_KMOD_NONE, false);
        event.key.mod = mod;
        event.key.down = down;
        event.key.repeat = repeat;
        SDL_PushEvent(&event);
    }
    std::pair<int, int> window_size() const {
        int w = 0, h = 0;
        SDL_GetWindowSize(window, &w, &h);
        return {w, h};
    }

    test_support::PlainContractProcessor processor;
    state::StateStore store;
    test_support::RecordingContractFactory factory;
    format::EditorFactory* factory_used = &factory;
    StandaloneContractEditorOptions options;
    SdlStandaloneSeams seams;
    std::function<void(int)> on_frame;
    SDL_Window* window = nullptr;
    SDL_WindowID id = 0;
    SDL_WindowID main_id = 0;
    double scale = 1.0;
    int frames = 0;
};

using WindowSize = std::pair<int, int>;

// The recording editor, taking drops as well.
class DropEditor final : public test_support::RecordingContractEditor,
                         public format::EditorDropTarget {
  public:
    DropEditor(format::EditorContext& context, format::EditorRole role,
               std::weak_ptr<const void> owner)
        : RecordingContractEditor(context, role, std::move(owner)),
          who_(role == format::EditorRole::settings ? "settings " : "") {}
    void drag_moved(double x, double y) override {
        note("move " + at(x, y));
    }
    bool dropped(const format::EditorDrop& drop, double x, double y) override {
        std::string what = "drop " + at(x, y);
        for (const auto& file : drop.files)
            what += " " + file;
        if (!drop.text.empty())
            what += " text:" + drop.text;
        note(what);
        return true;
    }
    void drag_left() override {
        note("left");
    }

  private:
    static std::string at(double x, double y) {
        return std::to_string(static_cast<int>(x)) + "," + std::to_string(static_cast<int>(y));
    }
    void note(const std::string& call) const {
        contract_log().calls.push_back(who_ + call);
    }
    std::string who_;
};
class DropFactory final : public format::EditorFactory {
  public:
    bool supports(format::EditorRole role) const override {
        return role == format::EditorRole::editor || role == format::EditorRole::settings;
    }
    std::unique_ptr<format::Editor> create(format::Processor&, format::EditorContext& context,
                                           format::EditorRole role) override {
        return std::make_unique<DropEditor>(context, role, alive_);
    }

  private:
    std::shared_ptr<const int> alive_ = std::make_shared<int>(0);
};

// Audio/MIDI settings that apply or not as told.
class FakeAudioMidiSettings final : public format::AudioMidiSettings {
  public:
    std::vector<format::AudioMidiSettingRow> rows() const override {
        return {{format::AudioMidiSetting::buffer_size, "Buffer Size", {"256", "512"}, selected}};
    }
    void select(format::AudioMidiSetting, int index) override {
        selected = index;
    }
    std::string latency_text() const override {
        return "Latency: ?";
    }
    void refresh() override {
        ++refreshes;
        selected = applied;
    }
    bool apply() override {
        if (works)
            applied = selected;
        selected = applied;
        return works;
    }
    bool audio_running() const override {
        return true;
    }
    bool works = true;
    int selected = -1, applied = 0, refreshes = 0;
};

// An Audio/MIDI settings form, and the factory a UI package installs for it.
// What it does goes to the recording editor's log, as "form ...".
class SettingsForm final : public format::EditorFactory {
  public:
    bool supports(format::EditorRole role) const override {
        return role == format::EditorRole::editor;
    }
    std::unique_ptr<format::Editor> create(format::Processor&, format::EditorContext& given,
                                           format::EditorRole) override {
        ++created;
        context = &given;
        settings = format::audio_midi_settings_of(given);
        return std::make_unique<View>(*this);
    }
    int created = 0;
    int idles = 0;
    format::EditorContext* context = nullptr;
    format::AudioMidiSettings* settings = nullptr;

  private:
    class View final : public format::Editor {
      public:
        explicit View(SettingsForm& form) : form_(form) {}
        bool supports_parent(format::NativeParentKind) const override {
            return true;
        }
        bool attach(const format::NativeParent&) override {
            return true;
        }
        void detach() override {
            contract_log().calls.push_back("form detach");
        }
        void invalidate() override {}
        format::EditorSize size() const override {
            return {300, 200, 1.0};
        }
        bool set_size(const format::EditorSize&) override {
            return true;
        }
        void idle() override {
            ++form_.idles;
        }
        format::KeyDisposition offer_key(const format::EditorKeyEvent& event) override {
            if (event.key == format::EditorKey::space && event.is_down)
                contract_log().calls.push_back("form space");
            return format::KeyDisposition::forward;
        }

      private:
        SettingsForm& form_;
    };
};

#if defined(__APPLE__)
// The session's resize timer as Windows and Linux run it: over the window's own
// task queue. On macOS it is a run-loop timer, which this loop never turns.
class QueueSnapTimer final : public format::ContractEditorSession::SnapTimer {
  public:
    ~QueueSnapTimer() override {
        stop();
    }
    void start(int delay_ms, std::function<void()> fire) override {
        stop();
        armed_ = std::make_shared<bool>(true);
        events::MainThreadDispatcher::call_async_after(
            [armed = armed_, fire = std::move(fire)] {
                if (*armed)
                    fire();
            },
            delay_ms);
    }
    void stop() override {
        if (armed_)
            *armed_ = false;
    }

  private:
    std::shared_ptr<bool> armed_;
};
#endif

long count_calls(const std::string& call) {
    return std::ranges::count(contract_log().calls, call);
}

std::size_t index_of(const std::string& call) {
    const auto& calls = contract_log().calls;
    return static_cast<std::size_t>(std::ranges::find(calls, call) - calls.begin());
}

} // namespace

TEST_CASE("the SDL standalone window ticks its editor until the user closes it",
          "[standalone][standalone-sdl-window]") {
    Run run;
    run.on_frame = [&](int frame) {
        if (frame == 1) {
            CHECK(run.window_size() == WindowSize{400, 300});
            CHECK((SDL_GetWindowFlags(run.window) & SDL_WINDOW_HIDDEN) == 0);
        }
        // Another window's close request is not this window's.
        if (frame == 2) {
            SDL_Event other{.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED};
            other.window.windowID = run.id + 1000;
            SDL_PushEvent(&other);
        }
        if (frame == 5)
            run.close();
    };
    REQUIRE(run());
    CHECK(run.frames == 5);
    CHECK(contract_log().parent_handle != nullptr);
    CHECK(contract_log().host_kinds ==
          std::vector<format::EditorHostKind>{format::EditorHostKind::standalone});
    CHECK(contract_log().presentable_editors == 1);
    // Shown after attach; hidden, detached and destroyed in that order.
    CHECK(index_of("attach:other") < index_of("visible:on"));
    CHECK(index_of("visible:on") < index_of("visible:off"));
    CHECK(index_of("visible:off") < index_of("detach"));
    CHECK(index_of("detach") < index_of("destroyed"));
    CHECK(contract_log().live == 0);
    // Only this run's use of SDL ended with it.
    CHECK(SDL_WasInit(SDL_INIT_VIDEO) == 0);
}

TEST_CASE("the SDL standalone window detaches its editor while the window still exists",
          "[standalone][standalone-sdl-window]") {
    Run run;
    bool window_alive = false;
    contract_config().on_detach = [&](format::EditorRole) {
        window_alive = SDL_GetWindowFromID(run.id) == run.window;
    };
    run.on_frame = [&](int) { run.close(); };
    REQUIRE(run());
    CHECK(window_alive);
}

TEST_CASE("an SDL standalone run without its display fails before it builds an editor",
          "[standalone][standalone-sdl-window]") {
    Run run;
    run.seams.video_driver = "no-such-driver";
    CHECK_FALSE(run());
    CHECK(run.frames == 0);
    CHECK(contract_log().host_kinds.empty());
}

TEST_CASE("an SDL standalone editor follows the window and its request resizes it once",
          "[standalone][standalone-sdl-window]") {
    Run run;
    bool accepted = false;
    run.on_frame = [&](int frame) {
        if (frame == 2) // the user drags the window
            SDL_SetWindowSize(run.window, 600, 450);
        if (frame == 6) {
            CHECK(count_calls("set_size:600x450") == 1);
            accepted = contract_log().context->request_resize({480, 360, 1.0});
        }
        if (frame == 10) {
            CHECK(run.window_size() == WindowSize{480, 360});
            run.close();
        }
    };
    REQUIRE(run());
    CHECK(accepted);
    // Told once: the window's own echo of the request is not a second resize.
    CHECK(count_calls("set_size:480x360") == 1);
}

TEST_CASE("an SDL standalone editor keeps drawing and resizing while the user drags the window",
          "[standalone][standalone-sdl-window]") {
    Run run;
    // What Windows does in a drag: it holds the main thread inside SDL's event
    // pump, and only event watches hear of the window.
    struct Drag {
        Run& run;
        int frames = 0;
        std::vector<long> told;
    } drag{run, 0, {}};
    const auto hold = [](void* data) {
        auto& d = *static_cast<Drag*>(data);
        const int before = d.run.frames;
        for (const int width : {500, 600, 700}) {
            const int height = width * 3 / 4; // the shape the editor keeps
            SDL_SetWindowSize(d.run.window, width, height);
            SDL_Delay(20);
            SDL_Event event{.type = SDL_EVENT_WINDOW_EXPOSED};
            event.window.data1 = 1;
            d.run.push(event);
            d.told.push_back(
                count_calls("set_size:" + std::to_string(width) + "x" + std::to_string(height)));
        }
        d.frames = d.run.frames - before;
    };
    int nested = -1;
    std::thread system;
    run.on_frame = [&](int frame) {
        if (frame == 2)
            system = std::thread([&] { SDL_RunOnMainThread(hold, &drag, true); });
        // The same event from inside the editor's own frame runs no other.
        if (frame == 10) {
            SDL_Delay(20);
            SDL_Event event{.type = SDL_EVENT_WINDOW_EXPOSED};
            event.window.data1 = 1;
            run.push(event);
            nested = run.frames - frame;
            run.close();
        }
    };
    const bool ran = run();
    if (system.joinable())
        system.join();
    REQUIRE(ran);
    CHECK(drag.frames == 3);
    CHECK(drag.told == std::vector<long>{1, 1, 1});
    CHECK(nested == 0);
}

TEST_CASE("an SDL standalone window keeps its size when the editor refuses its own request",
          "[standalone][standalone-sdl-window]") {
    Run run;
    bool accepted = true;
    run.on_frame = [&](int frame) {
        if (frame == 2) {
            contract_config().refuse_set_size = true;
            accepted = contract_log().context->request_resize({480, 360, 1.0});
        }
        if (frame == 5) {
            CHECK(run.window_size() == WindowSize{400, 300});
            run.close();
        }
    };
    REQUIRE(run());
    CHECK_FALSE(accepted);
}

TEST_CASE("an SDL standalone window is brought back to the editor's size once it settles",
          "[standalone][standalone-sdl-window]") {
#if defined(__APPLE__)
    format::ContractEditorSession::set_snap_timer_factory_for_testing(
        [] { return std::make_unique<QueueSnapTimer>(); });
    struct Restore {
        ~Restore() {
            format::ContractEditorSession::set_snap_timer_factory_for_testing({});
        }
    } restore;
#endif
    Run run;
    contract_config().fixed_size = true;
    auto resized_at = SdlMainThreadTasks::Clock::now();
    auto corrected_after = SdlMainThreadTasks::Clock::duration::zero();
    run.on_frame = [&](int frame) {
        if (frame == 2) {
            resized_at = SdlMainThreadTasks::Clock::now();
            SDL_SetWindowSize(run.window, 640, 480);
        }
        if (frame > 3 && run.window_size() == WindowSize{400, 300}) {
            corrected_after = SdlMainThreadTasks::Clock::now() - resized_at;
            run.close();
        }
    };
    REQUIRE(run());
    // Not at once: a correction in the middle of a drag would fight the user.
    CHECK(corrected_after >=
          std::chrono::milliseconds(format::ContractEditorSession::kSnapSettleMs));
    CHECK(run.frames < Run::kLastFrame);
}

TEST_CASE("an SDL standalone editor's size and limits are in its own units on a scaled display",
          "[standalone][standalone-sdl-window]") {
    Run run;
    run.scale = 1.5;
    run.on_frame = [&](int frame) {
        if (frame == 1) {
            CHECK(run.window_size() == WindowSize{600, 450});
            int w = 0, h = 0;
            SDL_GetWindowMinimumSize(run.window, &w, &h);
            CHECK(WindowSize{w, h} == WindowSize{300, 225});
            SDL_GetWindowMaximumSize(run.window, &w, &h);
            CHECK(WindowSize{w, h} == WindowSize{1200, 900});
            float low = 0.0f, high = 0.0f;
            SDL_GetWindowAspectRatio(run.window, &low, &high);
            CHECK(low == high);
            CHECK(low > 1.33f);
        }
        if (frame == 2)
            SDL_SetWindowSize(run.window, 900, 675);
        if (frame == 5) { // the window moves to a display at another scale
            CHECK(count_calls("set_size:600x450") == 1);
            run.scale = 1.0;
            run.push({.type = SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED});
        }
        if (frame == 9) {
            CHECK(run.window_size() == WindowSize{600, 450});
            run.close();
        }
    };
    REQUIRE(run());
    CHECK(count_calls("set_size:600x450") == 1);
    // The child follows its display by itself; told a scale, it would stop.
    CHECK(contract_log().last_scale == 1.0);
}

TEST_CASE("an SDL standalone window opens inside a small screen",
          "[standalone][standalone-sdl-window]") {
    Run run;
    run.scale = 2.0;
    run.options.screen_visible_width = 328; // editor units, 8 of them margin
    run.options.screen_visible_height = 1000;
    run.on_frame = [&](int) {
        CHECK(run.window_size() == WindowSize{640, 480});
        run.close();
    };
    REQUIRE(run());
    CHECK(count_calls("set_size:320x240") == 1);
}

TEST_CASE("the SDL standalone window plays, opens settings and toggles panels by key",
          "[standalone][standalone-sdl-window]") {
    Run run;
    test_support::CountingPanel panel;
    int plays = 0, settings = 0;
    run.options.panels = {&panel};
    run.options.on_transport_key = [&] { ++plays; };
    run.options.on_open_settings = [&] {
        ++settings;
        return true;
    };
    std::vector<std::string> menu;
    run.options.test_on_app_menu = [&](const auto& items) {
        for (const auto& item : items)
            menu.push_back(item.title);
    };
    run.on_frame = [&](int frame) {
        if (frame == 2) {
            run.key(SDL_SCANCODE_SPACE);
            run.key(SDL_SCANCODE_SPACE, SDL_KMOD_NONE, true, /*repeat=*/true);
            run.key(SDL_SCANCODE_SPACE, SDL_KMOD_NONE, false);
        }
        if (frame == 4) {
            CHECK(plays == 1);
            CHECK(count_calls("offer:space") == 3);
            run.key(SDL_SCANCODE_COMMA, SDL_KMOD_LCTRL);
            run.key(SDL_SCANCODE_K, SDL_KMOD_LCTRL);
            // None of these is a shortcut.
            run.key(SDL_SCANCODE_K);
            run.key(SDL_SCANCODE_K, SDL_KMOD_LCTRL | SDL_KMOD_LSHIFT);
            run.key(SDL_SCANCODE_COMMA, SDL_KMOD_LCTRL | SDL_KMOD_LALT);
            run.key(SDL_SCANCODE_K, SDL_KMOD_LCTRL | SDL_KMOD_MODE);
            // Ctrl+Q stays the editor's; the app closes by its window.
            run.key(SDL_SCANCODE_Q, SDL_KMOD_LCTRL);
        }
        if (frame == 7) {
            CHECK(settings == 1);
            CHECK(panel.toggles == 1);
            CHECK(count_calls("offer:char") == 5);
            run.close();
        }
    };
    REQUIRE(run());
    CHECK(run.frames == 7);
    CHECK(menu ==
          std::vector<std::string>{"Audio/MIDI Settings\xE2\x80\xA6", "Typing", "Quit Plain"});
    CHECK(panel.had_window == std::vector<bool>{true, false});
}

TEST_CASE("the SDL standalone synchronizes its window before attaching the editor",
          "[standalone][standalone-sdl-window]") {
    Run run;
    SDL_Window* synced_window = nullptr;
    run.seams.sync_window = [&](SDL_Window* window) {
        synced_window = window;
        return SDL_SyncWindow(window);
    };
    contract_config().factory_supports_settings = true;
    contract_config().on_attach = [&](format::EditorRole) {
        CHECK(synced_window == run.window);
        synced_window = nullptr;
    };
    run.options.test_open_plugin_settings_frame = 1;
    run.on_frame = [&](int frame) {
        if (frame == 3) {
            CHECK(contract_log().settings_created == 1);
            run.close_app();
        }
    };
    REQUIRE(run());
}

TEST_CASE("an SDL standalone editor can close the app and open the host's settings",
          "[standalone][standalone-sdl-window]") {
    Run run;
    int settings = 0;
    run.options.on_open_settings = [&] {
        ++settings;
        return true;
    };
    contract_config().on_idle = [&](format::EditorRole, format::EditorContext& context) {
        if (contract_log().editor_idles == 2)
            CHECK(context.host_action({format::HostAction::open_settings}));
        if (contract_log().editor_idles == 3)
            CHECK(context.host_action({format::HostAction::close_editor}));
    };
    REQUIRE(run());
    CHECK(settings == 1);
    CHECK(contract_log().editor_idles == 3);
}

TEST_CASE("the SDL standalone opens the plug-in's settings in a window of their own",
          "[standalone][standalone-sdl-window]") {
    Run run;
    contract_config().factory_supports_settings = true;
    int host_settings = 0;
    run.options.on_open_settings = [&] {
        ++host_settings;
        return true;
    };
    std::vector<std::string> menu;
    run.options.test_on_app_menu = [&](const auto& items) {
        for (const auto& item : items)
            menu.push_back(item.title);
    };
    SDL_WindowID first = 0, second = 0;
    int idles_after_close = -1;
    const auto shortcut = [&] {
        run.key(SDL_SCANCODE_COMMA, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_ALT));
    };
    const auto ask = [](format::HostAction action) {
        format::HostActionRequest request;
        request.action = action;
        return contract_log().context->host_action(request);
    };
    bool minimized = false;
    std::vector<std::string> window_actions;
    run.seams.window_flags = [&](SDL_Window* window) {
        CHECK(window == run.window);
        return SDL_GetWindowFlags(window) | (minimized ? SDL_WINDOW_MINIMIZED : 0);
    };
    run.seams.restore_window = [&](SDL_Window* window) {
        CHECK(window == run.window);
        window_actions.push_back("restore");
        minimized = false;
        return true;
    };
    run.seams.raise_window = [&](SDL_Window* window) {
        CHECK(window == run.window);
        window_actions.push_back("raise");
        return true;
    };
    run.on_frame = [&](int frame) {
        if (frame == 1) {
            CHECK(contract_log().settings_created == 0);
            shortcut();
        }
        if (frame == 6) {
            // The seam saw the newest window: the settings window, shown.
            first = run.id;
            CHECK(first != run.main_id);
            CHECK(contract_log().settings_created == 1);
            CHECK(contract_log().settings_idles > 0);
            CHECK((SDL_GetWindowFlags(run.window) & SDL_WINDOW_HIDDEN) == 0);
            CHECK(std::string(SDL_GetWindowTitle(run.window)) == "Plain Settings");
            // It reaches the host's settings, and resizes its own window only.
            CHECK(ask(format::HostAction::open_settings));
            CHECK(host_settings == 1);
            CHECK(contract_log().context->request_resize({480, 360, 1.0}));
            CHECK(run.window_size() == WindowSize{480, 360});
            int width = 0;
            SDL_GetWindowSize(SDL_GetWindowFromID(run.main_id), &width, nullptr);
            CHECK(width == 400);
            // Asked for again, the open window is used.
            minimized = true;
            run.id = run.main_id;
            shortcut();
            run.id = first;
        }
        if (frame == 7) {
            CHECK(window_actions == std::vector<std::string>{"restore", "raise"});
            window_actions.clear();
            run.id = run.main_id;
            shortcut();
            run.id = first;
        }
        if (frame == 8)
            CHECK(window_actions == std::vector<std::string>{"raise"});
        if (frame == 12) {
            CHECK(contract_log().settings_created == 1);
            CHECK(run.id == first);
            run.close(); // the user closes the settings window
        }
        if (frame == 16) {
            CHECK(SDL_GetWindowFromID(first) == nullptr);
            CHECK(contract_log().detached_roles ==
                  std::vector<format::EditorRole>{format::EditorRole::settings});
            idles_after_close = contract_log().settings_idles;
            run.id = run.main_id;
            shortcut();
        }
        if (frame == 22) {
            second = run.id;
            CHECK(contract_log().settings_created == 2);
            CHECK(contract_log().settings_idles > idles_after_close);
            CHECK(ask(format::HostAction::close_editor)); // from its own editor
        }
        if (frame == 26) {
            CHECK(SDL_GetWindowFromID(second) == nullptr);
            run.id = run.main_id;
            shortcut();
        }
        if (frame == 32) {
            CHECK(contract_log().settings_created == 3);
            run.close_app(); // with settings still open
        }
    };
    REQUIRE(run());
    CHECK(run.frames == 32);
    CHECK(
        contract_log().detached_roles ==
        std::vector<format::EditorRole>{format::EditorRole::settings, format::EditorRole::settings,
                                        format::EditorRole::settings, format::EditorRole::editor});
    CHECK(contract_log().live == 0);
    CHECK(menu == std::vector<std::string>{"Audio/MIDI Settings\xE2\x80\xA6",
                                           "Plain Settings\xE2\x80\xA6", "Quit Plain"});
}

TEST_CASE("the standalone offers only a working Audio/MIDI settings route",
          "[standalone][standalone-sdl-events][settings-route]") {
    FakeAudioMidiSettings settings;
    SettingsForm form;
    StandaloneContractEditorOptions options;
    int calls = 0;
    auto open = [&] {
        ++calls;
        return true;
    };
    auto check_window = [&](bool app, bool native) {
        format::detail::configure_standalone_settings(options, app, native, &form, settings, open);
        REQUIRE(options.on_open_settings);
        CHECK(options.settings_form == nullptr);
        CHECK(options.settings_form_host == nullptr);
        CHECK(calls == 0);
        CHECK(options.on_open_settings());
        CHECK(calls == 1);
    };
    SECTION("the app opener takes precedence over the form") {
        check_window(true, false);
    }
    SECTION("the native window takes precedence over the form") {
        check_window(false, true);
    }
    SECTION("both openers still produce one action") {
        check_window(true, true);
    }
    SECTION("without a window the installed form gets the app settings") {
        format::detail::configure_standalone_settings(options, false, false, &form, settings, open);
        CHECK_FALSE(options.on_open_settings);
        CHECK(options.settings_form == &form);
        CHECK(options.settings_form_host == &settings);
        CHECK(calls == 0);
    }
    SECTION("without a window or form the menu offers no settings") {
        format::detail::configure_standalone_settings(options, false, false, nullptr, settings,
                                                      open);
        CHECK_FALSE(options.on_open_settings);
        CHECK(options.settings_form == nullptr);
        CHECK(options.settings_form_host == nullptr);
        const auto menu = format::detail::build_standalone_menu(options, false, "Synth", {});
        REQUIRE(menu.size() == 1);
        CHECK(menu.front().role == format::detail::StandaloneContractMenuItem::Role::quit);
        CHECK(calls == 0);
    }
}

TEST_CASE("the SDL standalone opens an installed Audio/MIDI settings form",
          "[standalone][standalone-sdl-window][settings-form]") {
    Run run;
    contract_config().factory_supports_settings = true;
    FakeAudioMidiSettings settings;
    SettingsForm form;
    format::detail::configure_standalone_settings(run.options, false, false, &form, settings,
                                                  [] { return false; });
    int plays = 0;
    run.options.on_transport_key = [&] { ++plays; };
    std::vector<std::string> menu;
    run.options.test_on_app_menu = [&](const auto& items) {
        for (const auto& item : items)
            menu.push_back(item.title);
    };
    // The plug-in's own editors get no access to the app's settings.
    int given_away = 0;
    contract_config().on_idle = [&](format::EditorRole, format::EditorContext& context) {
        given_away += format::audio_midi_settings_of(context) != nullptr ? 1 : 0;
    };
    constexpr auto ctrl_alt = static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_ALT);
    SDL_WindowID form_id = 0, plugin_id = 0;
    int idles = 0;
    run.on_frame = [&](int frame) {
        if (frame == 1) {
            CHECK(form.created == 0);
            run.key(SDL_SCANCODE_COMMA, SDL_KMOD_CTRL);
        }
        if (frame == 5) {
            form_id = run.id;
            REQUIRE(form_id != run.main_id);
            CHECK(std::string(SDL_GetWindowTitle(run.window)) == "Audio/MIDI Settings");
            CHECK(form.created == 1);
            CHECK(form.idles > 0);
            REQUIRE(form.settings == &settings);
            CHECK(settings.refreshes == 1);
            // Space is the form's, and the app's shortcuts work from it.
            run.key(SDL_SCANCODE_SPACE);
            run.key(SDL_SCANCODE_COMMA, ctrl_alt);
        }
        if (frame == 9) {
            CHECK(count_calls("form space") == 1);
            CHECK(plays == 0);
            plugin_id = run.id;
            REQUIRE(plugin_id != form_id);
            CHECK(contract_log().settings_created == 1);
            // With both windows open: one Apply that works and one that does not.
            form.settings->select(format::AudioMidiSetting::buffer_size, 1);
            CHECK(form.settings->apply());
            settings.works = false;
            form.settings->select(format::AudioMidiSetting::buffer_size, 0);
            CHECK_FALSE(form.settings->apply());
            CHECK(form.settings->rows()[0].selected == 1);
            idles = form.idles;
            // An editor's request reaches the open form, and opens no other.
            CHECK(contract_log().context->host_action({format::HostAction::open_settings}));
        }
        if (frame == 13) {
            CHECK(form.idles > idles);
            CHECK(form.created == 1);
            CHECK(form.context->host_action({format::HostAction::close_editor}));
        }
        if (frame == 16) {
            CHECK(SDL_GetWindowFromID(form_id) == nullptr);
            CHECK(SDL_GetWindowFromID(plugin_id) != nullptr);
            run.id = plugin_id;
            run.key(SDL_SCANCODE_COMMA, SDL_KMOD_CTRL); // from the other settings window
        }
        if (frame == 20) {
            CHECK(form.created == 2);
            CHECK(settings.refreshes == 2);
            run.close_app(); // with both still open
        }
    };
    REQUIRE(run());
    CHECK(run.frames == 20);
    CHECK(given_away == 0);
    CHECK(count_calls("form detach") == 2);
    // The form went before the main editor did.
    REQUIRE_FALSE(contract_log().calls.empty());
    CHECK(contract_log().calls.back() == "destroyed");
    CHECK(contract_log().detached_roles.back() == format::EditorRole::editor);
    CHECK(contract_log().live == 0);
    CHECK(menu == std::vector<std::string>{"Audio/MIDI Settings\xE2\x80\xA6",
                                           "Plain Settings\xE2\x80\xA6", "Quit Plain"});
}

TEST_CASE("an SDL standalone without settings of any kind offers none",
          "[standalone][standalone-sdl-window][settings-form]") {
    Run run;
    std::size_t items = 0;
    run.options.test_on_app_menu = [&](const auto& menu) { items = menu.size(); };
    run.on_frame = [&](int frame) {
        if (frame == 1) {
            run.key(SDL_SCANCODE_COMMA, SDL_KMOD_CTRL);
            CHECK_FALSE(contract_log().context->host_action({format::HostAction::open_settings}));
        }
        if (frame == 4) {
            CHECK(run.id == run.main_id);
            run.close();
        }
    };
    REQUIRE(run());
    CHECK(items == 1); // Quit
}

TEST_CASE("an SDL standalone keeps running when its settings editor cannot open",
          "[standalone][standalone-sdl-window]") {
    Run run;
    contract_config().factory_supports_settings = true;
    run.options.test_open_plugin_settings_frame = 1;
    run.on_frame = [&](int frame) {
        if (frame == 1) // the main editor is in its window by now
            contract_config().attach_succeeds = false;
        if (frame == 6)
            run.close_app();
    };
    REQUIRE(run());
    CHECK(run.frames == 6);
    CHECK(contract_log().settings_created == 1);
    CHECK(contract_log().settings_idles == 0);
    CHECK(contract_log().live == 0);
}

TEST_CASE("the SDL standalone hands each drag to an editor that takes drops",
          "[standalone][standalone-sdl-window]") {
    Run run;
    DropFactory factory;
    run.factory_used = &factory;
    run.scale = 2.0; // positions stay in window units
    const auto seen = [&] { return std::exchange(contract_log().calls, {}); };
    run.on_frame = [&](int frame) {
        if (frame == 1) {
            seen();
            run.drop(SDL_EVENT_DROP_BEGIN);
            run.drop(SDL_EVENT_DROP_POSITION, nullptr, 10, 20);
            run.drop(SDL_EVENT_DROP_POSITION, nullptr, 30, 40);
            run.drop(SDL_EVENT_DROP_FILE, "/a.wav", 30, 40);
            run.drop(SDL_EVENT_DROP_FILE, "/b.wav", 30, 40);
            run.drop(SDL_EVENT_DROP_COMPLETE, nullptr, 30, 40);
        }
        if (frame == 3) {
            CHECK(seen() ==
                  std::vector<std::string>{"move 10,20", "move 30,40", "drop 30,40 /a.wav /b.wav"});
            // Text of three lines is one drop, with nothing left of the last.
            run.drop(SDL_EVENT_DROP_BEGIN);
            for (const char* line : {"one", "two", "three"})
                run.drop(SDL_EVENT_DROP_TEXT, line, 5, 6);
            run.drop(SDL_EVENT_DROP_COMPLETE, nullptr, 5, 6);
        }
        if (frame == 5) {
            CHECK(seen() == std::vector<std::string>{"drop 5,6 text:one\ntwo\nthree"});
            run.drop(SDL_EVENT_DROP_BEGIN);
            run.drop(SDL_EVENT_DROP_FILE, "/discarded.wav", 9, 10);
            run.drop(SDL_EVENT_DROP_TEXT, "kept", 9, 10);
            run.drop(SDL_EVENT_DROP_COMPLETE, nullptr, 9, 10);
            // A drag that leaves, and one over another window.
            run.drop(SDL_EVENT_DROP_BEGIN);
            run.drop(SDL_EVENT_DROP_POSITION, nullptr, 1, 2);
            run.drop(SDL_EVENT_DROP_COMPLETE);
            run.id += 1000;
            run.drop(SDL_EVENT_DROP_POSITION, nullptr, 3, 4);
            run.id = run.main_id;
        }
        if (frame == 7) {
            CHECK(seen() == std::vector<std::string>{"drop 9,10 text:kept", "move 1,2", "left"});
            run.drop(SDL_EVENT_DROP_BEGIN);
            run.drop(SDL_EVENT_DROP_TEXT, "discarded", 8, 9);
            run.drop(SDL_EVENT_DROP_FILE, "/kept.wav", 8, 9);
            run.drop(SDL_EVENT_DROP_COMPLETE, nullptr, 8, 9);
            run.drop(SDL_EVENT_DROP_BEGIN);
            run.drop(SDL_EVENT_DROP_POSITION, nullptr, 7, 8);
        }
        if (frame == 9) {
            CHECK(seen() == std::vector<std::string>{"drop 8,9 /kept.wav", "move 7,8"});
            run.close_app(); // in the middle of a drag
        }
    };
    REQUIRE(run());
    CHECK(count_calls("left") == 1);
    CHECK(index_of("left") < index_of("detach"));
}

TEST_CASE("the SDL standalone's settings window takes its own drops and no lost ones",
          "[standalone][standalone-sdl-window]") {
    Run run;
    DropFactory factory;
    run.factory_used = &factory;
    run.options.test_open_plugin_settings_frame = 1;
    run.on_frame = [&](int frame) {
        if (frame == 4) {
            REQUIRE(run.id != run.main_id);
            contract_log().calls.clear();
            // The first drag never ends; its file must not join the second.
            run.drop(SDL_EVENT_DROP_BEGIN);
            run.drop(SDL_EVENT_DROP_FILE, "/lost.wav", 1, 2);
            run.drop(SDL_EVENT_DROP_POSITION, nullptr, 1, 2);
            run.drop(SDL_EVENT_DROP_BEGIN);
            run.drop(SDL_EVENT_DROP_FILE, "/a.wav", 3, 4);
            run.drop(SDL_EVENT_DROP_COMPLETE, nullptr, 3, 4);
        }
        if (frame == 6) {
            CHECK(contract_log().calls == std::vector<std::string>{"settings move 1,2",
                                                                   "settings left",
                                                                   "settings drop 3,4 /a.wav"});
            run.close_app();
        }
    };
    REQUIRE(run());
}

TEST_CASE("an SDL standalone editor without the drop interface hears nothing of a drag",
          "[standalone][standalone-sdl-window]") {
    Run run;
    run.on_frame = [&](int frame) {
        if (frame == 1) {
            contract_log().calls.clear();
            run.drop(SDL_EVENT_DROP_BEGIN);
            run.drop(SDL_EVENT_DROP_POSITION, nullptr, 10, 20);
            run.drop(SDL_EVENT_DROP_FILE, "/a.wav", 10, 20);
            run.drop(SDL_EVENT_DROP_COMPLETE, nullptr, 10, 20);
        }
        if (frame == 4) {
            CHECK(contract_log().calls.empty());
            run.close();
        }
    };
    REQUIRE(run());
    CHECK(run.frames == 4);
    CHECK(count_calls("detach") == 1);
}

TEST_CASE("a headless SDL standalone run captures its frame and ends",
          "[standalone][standalone-sdl-window]") {
    const auto path =
        std::filesystem::temp_directory_path() / "pulp-standalone-sdl-window-capture.png";
    std::filesystem::remove(path);
    Run run;
    run.options.headless = true;
    run.options.screenshot_path = path.string();
    run.options.screenshot_frame_delay = 3;
    int dumps = 0;
    run.options.on_headless_dump = [&] { ++dumps; };
    run.on_frame = [&](int) { CHECK((SDL_GetWindowFlags(run.window) & SDL_WINDOW_HIDDEN) != 0); };
    REQUIRE(run());
    CHECK(run.frames < 10);
    CHECK(dumps == 1);
    CHECK(contract_log().offscreen_editors == 1);
    CHECK_FALSE(contract_log().saw("visible:on"));
    CHECK(std::filesystem::file_size(path) == test_support::recorded_frame_png().size());
    std::filesystem::remove(path);

    // A close request ends a headless run too, before any capture.
    Run closed;
    closed.options.headless = true;
    closed.options.screenshot_path = path.string();
    closed.options.screenshot_frame_delay = 100;
    closed.on_frame = [&](int frame) {
        if (frame == 2)
            closed.close();
    };
    closed();
    CHECK(closed.frames == 2);
    CHECK_FALSE(std::filesystem::exists(path));

    // Nothing to capture is a failure, and so is having nowhere to write it.
    Run blind;
    contract_config().captures_frames = false;
    blind.options.headless = true;
    blind.options.screenshot_path = path.string();
    blind.options.screenshot_frame_delay = 1;
    CHECK_FALSE(blind());
    Run nowhere;
    nowhere.options.headless = true;
    CHECK_FALSE(nowhere());
    Run typing;
    typing.options.headless = true;
    typing.options.screenshot_path = path.string();
    typing.options.key_steps.resize(1);
    CHECK_FALSE(typing());
}

TEST_CASE("an SDL standalone editor that is not built or not attached fails the run",
          "[standalone][standalone-sdl-window]") {
    Run unbuilt;
    contract_config().factory_builds_editor = false;
    CHECK_FALSE(unbuilt());
    CHECK(unbuilt.window == nullptr);

    Run unattached;
    contract_config().attach_succeeds = false;
    CHECK_FALSE(unattached());
    CHECK(unattached.frames == 0);
    CHECK(contract_log().live == 0);
}

#if !defined(__APPLE__)
TEST_CASE("the standalone opens contract editors on this platform",
          "[standalone][standalone-sdl-window]") {
    CHECK(format::detail::standalone_contract_editor_supported());
}
#endif
