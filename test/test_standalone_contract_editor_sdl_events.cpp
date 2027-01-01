// test_standalone_contract_editor_sdl_events.cpp: the contract-editor standalone's SDL loop
// without a window: its main-thread task queue, SDL keys as contract keys, and
// which keys the app acts on itself.

#include <catch2/catch_test_macros.hpp>

#include "standalone_contract_editor_sdl_events.hpp"
#include "standalone_contract_editor_sdl_platform.hpp"
#include "support/plain_contract_processor.hpp"
#include "support/recording_contract_editor.hpp"

#include <pulp/format/contract_editor_session.hpp>
#include <pulp/state/store.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace pulp;
using namespace std::chrono_literals;
using format::detail::SdlAppKeys;
using format::detail::SdlMainThreadTasks;
using test_support::contract_log;
using Role = format::detail::StandaloneContractMenuItem::Role;

namespace {

format::EditorKeyEvent press(char32_t character, std::uint8_t modifiers) {
    format::EditorKeyEvent event;
    event.character = character;
    event.modifiers = modifiers;
    if (character == U' ')
        event.key = format::EditorKey::space;
    return event;
}

} // namespace

TEST_CASE("a delayed main-thread task never runs early and work after the end is refused",
          "[standalone][standalone-sdl-events]") {
    using events::MainThreadDispatcher;
    std::vector<std::string> ran;
    {
        SdlMainThreadTasks tasks;
        const auto start = SdlMainThreadTasks::Clock::now();
        REQUIRE(MainThreadDispatcher::call_async_after([&] { ran.push_back("late"); }, 60000));
        REQUIRE(MainThreadDispatcher::call_async_after([&] { ran.push_back("soon"); }, 1000));
        REQUIRE(MainThreadDispatcher::call_async([&] {
            ran.push_back("now");
            MainThreadDispatcher::call_async([&] { ran.push_back("next"); });
        }));
        CHECK(MainThreadDispatcher::is_main_thread());

        tasks.run_due();
        CHECK(ran == std::vector<std::string>{"now"});
        tasks.run_due();
        CHECK(ran == std::vector<std::string>{"now", "next"});
        tasks.run_due(start + 999ms);
        CHECK(ran.size() == 2);
        tasks.run_due(start + 30s);
        CHECK(ran.back() == "soon");

        bool off_main = true;
        std::thread([&] { off_main = !MainThreadDispatcher::is_main_thread(); }).join();
        CHECK(off_main);
        REQUIRE(MainThreadDispatcher::call_async([&] { ran.push_back("at end"); }));
    }
    // What was due is run at the end; what was still waiting is dropped.
    CHECK(ran == std::vector<std::string>{"now", "next", "soon", "at end"});
    CHECK_FALSE(MainThreadDispatcher::has_backend());
}

TEST_CASE("a flood of events cannot keep the SDL standalone from its next tick",
          "[standalone][standalone-sdl-events]") {
    format::detail::SdlVideo video("dummy");
    REQUIRE(video.ok());
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    const auto push = [] {
        SDL_Event event{.type = SDL_EVENT_USER};
        SDL_PushEvent(&event);
    };
    bool closed = false;
    int handled = 0;
    const auto late = SdlMainThreadTasks::Clock::now() - 1s;

    // A late frame still takes everything that was waiting.
    for (int i = 0; i < 200; ++i)
        push();
    format::detail::sdl_pump_until(late, closed, [&](const SDL_Event&) { ++handled; });
    CHECK(handled == 200);

    // Each event brings another. `closed` only ends a run that has failed.
    handled = 0;
    push();
    format::detail::sdl_pump_until(late, closed, [&](const SDL_Event&) {
        push();
        closed = ++handled > 100000;
    });
    CHECK_FALSE(closed);
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
}

TEST_CASE("an SDL key becomes the contract's key event", "[standalone][standalone-sdl-events]") {
    using format::detail::sdl_contract_key_event;
    REQUIRE(SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy"));
    REQUIRE(SDL_InitSubSystem(SDL_INIT_VIDEO));
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    const auto make = [](SDL_Scancode scancode, SDL_Keymod mod) {
        SDL_KeyboardEvent key{};
        key.scancode = scancode;
        key.key = SDL_GetKeyFromScancode(scancode, SDL_KMOD_NONE, false);
        key.mod = mod;
        key.down = true;
        return sdl_contract_key_event(key);
    };
    const auto a = make(SDL_SCANCODE_A, SDL_KMOD_NONE);
    CHECK(a.key == format::EditorKey::none);
    CHECK(a.character == U'a');
    CHECK(a.physical_key == SDL_SCANCODE_A + 1u);
    const auto shifted = make(SDL_SCANCODE_A, SDL_KMOD_LSHIFT);
    CHECK(shifted.character == U'A');
    CHECK(shifted.modifiers == format::editor_modifier_shift);
    CHECK(shifted.physical_key == a.physical_key);
    const auto left = make(SDL_SCANCODE_LEFT, SDL_KMOD_RCTRL | SDL_KMOD_LALT | SDL_KMOD_LGUI);
    CHECK(left.key == format::EditorKey::left);
    CHECK(left.character == 0);
    CHECK(left.modifiers == (format::editor_modifier_control | format::editor_modifier_alt |
                             format::editor_modifier_command));
    CHECK(make(SDL_SCANCODE_SPACE, SDL_KMOD_NONE).character == U' ');
    CHECK(make(SDL_SCANCODE_F5, SDL_KMOD_NONE).character == 0);
    CHECK(make(SDL_SCANCODE_DELETE, SDL_KMOD_NONE).character == 0);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

TEST_CASE("the SDL standalone takes Space and the menu shortcuts and leaves every other key",
          "[standalone][standalone-sdl-events]") {
    test_support::reset_contract_recording();
    test_support::PlainContractProcessor processor;
    state::StateStore store;
    test_support::RecordingContractFactory factory;
    auto session = format::ContractEditorSession::create(
        processor, store, factory, {}, format::ContractEditorSession::IdleSource::host_driven);
    REQUIRE(session);
    format::NativeParent parent;
    parent.kind = format::NativeParentKind::x11_window;
    parent.window_id = 1;
    REQUIRE(session->attach(parent));

    int plays = 0;
    bool closed = false;
    std::vector<std::string> ran;
    const auto item = [&](Role role, std::string title, std::string key, bool alt = false) {
        return format::detail::StandaloneContractMenuItem{role, title, std::move(key), alt,
                                                          [&ran, title] { ran.push_back(title); }};
    };
    auto first = item(Role::audio_settings, "audio", ",");
    first.action = [&] {
        ran.push_back("audio");
        closed = true;
    };
    SdlAppKeys keys({item(Role::updates, "updates", ""), first,
                     item(Role::plugin_settings, "plugin", ",", true),
                     item(Role::panel, "panel", "k"), item(Role::quit, "quit", "q")},
                    [&] { ++plays; });
    constexpr auto ctrl = format::editor_modifier_control;
    constexpr auto alt = format::editor_modifier_alt;
    constexpr auto shift = format::editor_modifier_shift;
    const auto take = [&](format::EditorKeyEvent event, bool alt_graph = false) {
        return keys.take(session.get(), event, event.character, alt_graph);
    };

    // Space: the editor is asked for the press, the repeats and the release,
    // and only the press plays.
    auto space = press(U' ', 0);
    CHECK(take(space));
    space.is_repeat = true;
    CHECK(take(space));
    space.is_repeat = false;
    space.is_down = false;
    CHECK(take(space));
    CHECK(plays == 1);
    CHECK(std::ranges::count(contract_log().calls, "offer:space") == 3);
    CHECK_FALSE(take(press(U' ', ctrl)));
    // From a settings window it is that window's.
    CHECK_FALSE(keys.take(nullptr, press(U' ', 0), U' ', false));
    CHECK(plays == 1);

    // Not the app's: no modifier, another modifier, AltGr, a release, no
    // character, Quit's key.
    CHECK_FALSE(take(press(U'k', 0)));
    CHECK_FALSE(take(press(U'k', ctrl | shift)));
    CHECK_FALSE(take(press(U',', ctrl | alt), /*alt_graph=*/true));
    auto release = press(U'k', ctrl);
    release.is_down = false;
    CHECK_FALSE(take(release));
    CHECK_FALSE(take(press(0, ctrl)));
    CHECK_FALSE(take(press(U'q', ctrl)));
    // The app's keys are never offered to the editor, nor the others by it.
    CHECK(std::ranges::count(contract_log().calls, "offer:char") == 0);
    keys.run_pending(closed);
    CHECK(ran.empty());

    // Items run later, in order. A held key runs its item once.
    CHECK(take(press(U'K', ctrl)));
    auto held = press(U'k', ctrl);
    held.is_repeat = true;
    CHECK(take(held));
    CHECK(take(press(U',', ctrl | alt)));
    CHECK(ran.empty());
    keys.run_pending(closed);
    CHECK(ran == std::vector<std::string>{"panel", "plugin"});
    keys.run_pending(closed);
    CHECK(ran.size() == 2);

    // Nothing runs after an item has closed the app.
    CHECK(take(press(U',', ctrl)));
    CHECK(take(press(U'k', ctrl)));
    keys.run_pending(closed);
    CHECK(ran == std::vector<std::string>{"panel", "plugin", "audio"});
    session->detach();
}

TEST_CASE("native child key callbacks defer SDL live frames",
          "[standalone][standalone-sdl-events]") {
    format::detail::SdlVideo video("dummy");
    REQUIRE(video.ok());
    test_support::reset_contract_recording();
    test_support::PlainContractProcessor processor;
    state::StateStore store;
    test_support::RecordingContractFactory factory;
    auto session = format::ContractEditorSession::create(
        processor, store, factory, {}, format::ContractEditorSession::IdleSource::host_driven);
    REQUIRE(session);
    REQUIRE(session->attach({.kind = format::NativeParentKind::x11_window, .window_id = 1}));
    int frames = 0;
    bool waiting = true;
    const format::detail::SdlLiveFrames live(waiting, [&](SDL_WindowID) { ++frames; });
    const auto expose = [&] {
        SDL_Event event{.type = SDL_EVENT_WINDOW_EXPOSED};
        event.window.data1 = 1;
        REQUIRE(SDL_PushEvent(&event));
    };
    test_support::contract_config().on_offer_key = expose;
    int transports = 0;
    SdlAppKeys keys({}, [&] {
        ++transports;
        expose();
    });
    auto space = press(U' ', 0);
    space.is_down = true;
    int delivered = 0;
    const auto deliver = [&] {
        ++delivered;
        expose();
    };
    expose();
    REQUIRE(frames == 1);
    format::detail::sdl_child_key(session.get(), keys, space, U' ', false, waiting, deliver);
    CHECK(delivered == 0);
    CHECK(transports == 1);
    CHECK(contract_log().calls.back() == "offer:space");
    CHECK(frames == 1);
    CHECK(waiting);
    expose();
    CHECK(frames == 2);
    waiting = false;
    format::detail::sdl_child_key(session.get(), keys, space, U' ', false, waiting, deliver);
    CHECK(delivered == 0);
    CHECK_FALSE(waiting);
    CHECK(frames == 2);

    // A key the app does not take reaches the child's own code, which may expose
    // a window too. In a settings window that includes Space.
    waiting = true;
    const auto calls = contract_log().calls.size();
    format::detail::sdl_child_key(session.get(), keys, press(U'q', 0), U'q', false, waiting,
                                  deliver);
    CHECK(delivered == 1);
    format::detail::sdl_child_key(nullptr, keys, press(U'q', 0), U'q', false, waiting, deliver);
    format::detail::sdl_child_key(nullptr, keys, space, U' ', false, waiting, deliver);
    CHECK(delivered == 3);
    format::detail::sdl_enter_editor(waiting, deliver);
    CHECK(delivered == 4);
    CHECK(contract_log().calls.size() == calls);
    CHECK(transports == 2);
    CHECK(frames == 2);
    CHECK(waiting);
    expose();
    CHECK(frames == 3);
    test_support::contract_config().on_offer_key = {};
    session->detach();
}

TEST_CASE("the SDL standalone leaves the editing shortcuts to the editor",
          "[standalone][standalone-sdl-events]") {
    test_support::reset_contract_recording();
    test_support::PlainContractProcessor processor;
    state::StateStore store;
    test_support::RecordingContractFactory factory;
    auto session = format::ContractEditorSession::create(
        processor, store, factory, {}, format::ContractEditorSession::IdleSource::host_driven);
    REQUIRE(session);
    int ran = 0;
    std::vector<format::detail::StandaloneContractMenuItem> items;
    for (const std::string key : {"a", "C", "v", "x", "y", "Z", "k"})
        items.push_back({Role::panel, key, key, false, [&ran] { ++ran; }});
    items.push_back({Role::panel, "with alt", "c", true, [&ran] { ++ran; }});
    SdlAppKeys keys(std::move(items), {});
    for (const char32_t letter : U"acvxyz")
        if (letter != 0)
            CHECK_FALSE(keys.take(session.get(), press(letter, format::editor_modifier_control),
                                  letter, false));
    CHECK(keys.take(session.get(), press(U'k', format::editor_modifier_control), U'k', false));
    CHECK(keys.take(session.get(),
                    press(U'c', format::editor_modifier_control | format::editor_modifier_alt),
                    U'c', false));
    bool closed = false;
    keys.run_pending(closed);
    CHECK(ran == 2);
    // The menu model says so too.
    for (std::size_t i = 0; i < 6; ++i)
        CHECK(keys.items()[i].key.empty());
    CHECK(keys.items()[6].key == "k");
    CHECK(keys.items()[7].key == "c");
}

TEST_CASE("the SDL standalone opens only the display it needs and gives back only its own use",
          "[standalone][standalone-sdl-events]") {
    using format::detail::SdlVideo;
    CHECK_FALSE(SdlVideo("no-such-driver").ok());
    CHECK(SDL_WasInit(SDL_INIT_VIDEO) == 0);
    {
        SdlVideo video("dummy");
        REQUIRE(video.ok());
        // The rest of the process keeps its own choice of driver.
        CHECK(SDL_GetHint(SDL_HINT_VIDEO_DRIVER) == nullptr);
        // SDL already running on another driver cannot stand in for this one.
        CHECK_FALSE(SdlVideo("x11").ok());
        CHECK(SDL_WasInit(SDL_INIT_VIDEO) != 0);

        // A window of a driver with no native handle is no editor's parent.
        SDL_Window* window = SDL_CreateWindow("", 100, 100, SDL_WINDOW_HIDDEN);
        REQUIRE(window != nullptr);
        CHECK(format::detail::sdl_native_parent(window).kind == format::NativeParentKind::none);
        CHECK(format::detail::sdl_window_scale(window) == 1.0);
        SDL_DestroyWindow(window);
    }
    CHECK(SDL_WasInit(SDL_INIT_VIDEO) == 0);
}
