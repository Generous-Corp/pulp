#pragma once

// What the contract-editor standalone's SDL loop needs besides a window: the
// main-thread task queue, SDL keys as the contract's keys, and the app's own
// keys (Space and the menu shortcuts), wherever the platform lets them be seen.
//
// Private to core/format. No view, canvas or render type appears here.

#include <pulp/events/main_thread_dispatcher.hpp>
#include <pulp/format/detail/standalone_contract_editor.hpp>
#include <pulp/format/editor_host.hpp>

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pulp::format {
class ContractEditorSession;
}

namespace pulp::format::detail {

/// The main-thread task queue a standalone run offers to
/// `events::MainThreadDispatcher`. A delayed task never runs early: the
/// session's resize timer measures how long the window has been left alone.
class SdlMainThreadTasks {
  public:
    using Clock = std::chrono::steady_clock;

    SdlMainThreadTasks();
    /// Stops taking work, then runs what was posted without a delay, so a
    /// thread waiting on one is released. Delayed tasks still waiting are
    /// dropped.
    ~SdlMainThreadTasks();
    SdlMainThreadTasks(const SdlMainThreadTasks&) = delete;
    SdlMainThreadTasks& operator=(const SdlMainThreadTasks&) = delete;

    /// Run every task due at `now`, in due order. A task posted while they run
    /// waits for the next call.
    void run_due(Clock::time_point now = Clock::now());

  private:
    struct Queue;
    std::shared_ptr<Queue> queue_;
    events::MainThreadDispatcher::Token token_ = 0;
};

/// Handle events until `frame_end`, or until `closed`, so the editor ticks at an
/// even rate however many events arrive. Past `frame_end` it still handles what
/// is waiting, once: SDL ends a poll at the events that came after it began.
void sdl_pump_until(SdlMainThreadTasks::Clock::time_point frame_end, const bool& closed,
                    const std::function<void(const SDL_Event&)>& handle);

/// Write the editor's own capture of its frame to `path` as a PNG. False, with
/// a logged reason, when it offers none or the file cannot be written.
bool sdl_write_editor_frame(ContractEditorSession& session, const std::string& path);

/// An SDL key event as the contract's key event.
EditorKeyEvent sdl_contract_key_event(const SDL_KeyboardEvent& key);

/// The keys the app acts on: Space is the transport key once the editor
/// forwards it, and Ctrl (with Alt for some) plus a menu item's key is that
/// item. There is no menu bar on these platforms, so the shortcut is the only
/// way to an item. Ctrl with A, C, V, X, Y or Z always stays with the editor: it
/// edits text there, so an item that asks for one of them gets no shortcut.
class SdlAppKeys {
  public:
    SdlAppKeys(std::vector<StandaloneContractMenuItem> items, std::function<void()> on_transport);

    /// Act on a key if it is the app's. True when it is: nothing else may act
    /// on it. `session` is the main window's, or null for a key from another of
    /// the app's windows, where Space is no transport key. `base` is the
    /// character of the key without modifiers, 0 for none. `alt_graph` tells
    /// AltGr, which types text, from the Ctrl+Alt some layouts report it as.
    bool take(ContractEditorSession* session, const EditorKeyEvent& event, char32_t base,
              bool alt_graph);

    /// Run the menu items `take()` queued, until one closes the app. They are
    /// queued because an item may open a window, and `take()` may be called
    /// while SDL dispatches a message.
    void run_pending(const bool& closed);

    const std::vector<StandaloneContractMenuItem>& items() const {
        return items_;
    }

  private:
    std::vector<StandaloneContractMenuItem> items_;
    std::function<void()> on_transport_;
    std::vector<std::function<void()>> pending_;
};

/// A key SDL delivers to one of the app's own windows: on Linux what the
/// editor's child window did not use, on Windows only what is typed while that
/// child does not have the keyboard. `main` tells the main window from a
/// settings window.
void sdl_window_key(ContractEditorSession& session, bool main, SdlAppKeys& keys,
                    const SDL_KeyboardEvent& key);

/// Watch exposes sent while SDL is inside a native resize or menu loop.
class SdlLiveFrames {
  public:
    SdlLiveFrames(const bool& waiting, std::function<void(SDL_WindowID)> frame);
    ~SdlLiveFrames();
    SdlLiveFrames(const SdlLiveFrames&) = delete;
    SdlLiveFrames& operator=(const SdlLiveFrames&) = delete;

  private:
    static bool SDLCALL seen(void* self, SDL_Event* event);
    const bool& waiting_;
    std::function<void(SDL_WindowID)> frame_;
};

/// Call into an editor from inside SDL's event pump, with live frames held back:
/// one would enter the editor a second time.
void sdl_enter_editor(bool& waiting, const std::function<void()>& call);

/// A key on its way to an editor's child window: the app's, or handed on with
/// `deliver`. `session` is as for `SdlAppKeys::take()`.
void sdl_child_key(ContractEditorSession* session, SdlAppKeys& keys, const EditorKeyEvent& event,
                   char32_t base, bool alt_graph, bool& waiting,
                   const std::function<void()>& deliver);

#if defined(_WIN32)
/// Takes the app's keys on their way to an editor's child window, which keeps
/// the ones it does not use. It sees each message of this thread before it is
/// translated and dispatched. One at a time: SDL has a single hook, so this one
/// serves every window of the app.
class SdlChildKeyHook {
  public:
    /// The editor whose child window `child` is, and whether it is the main
    /// window's. Null for a window that is none of the app's editors'.
    struct Target {
        ContractEditorSession* session = nullptr;
        bool main = false;
    };
    using Find = std::function<Target(void* child)>;

    SdlChildKeyHook(Find find, SdlAppKeys& keys, bool& waiting);
    ~SdlChildKeyHook();
    SdlChildKeyHook(const SdlChildKeyHook&) = delete;
    SdlChildKeyHook& operator=(const SdlChildKeyHook&) = delete;

  private:
    struct Message;
    Find find_;
    SdlAppKeys& keys_;
    bool& waiting_;
};
#endif

} // namespace pulp::format::detail
