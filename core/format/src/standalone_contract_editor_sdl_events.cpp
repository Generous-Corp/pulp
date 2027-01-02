#include "standalone_contract_editor_sdl_events.hpp"

#include <pulp/format/contract_editor_session.hpp>
#include <pulp/runtime/log.hpp>

#include <algorithm>
#include <deque>
#include <fstream>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace pulp::format::detail {

// ── Main-thread tasks ────────────────────────────────────────────────────────

struct SdlMainThreadTasks::Queue {
    struct Entry {
        Clock::time_point due;
        bool delayed = false;
        events::Task task;
    };
    std::mutex mutex;
    std::deque<Entry> entries;
    bool accepting = true;

    bool post(events::Task task, int delay_ms) {
        if (!task)
            return false;
        std::lock_guard lock(mutex);
        if (!accepting)
            return false;
        const bool delayed = delay_ms > 0;
        const auto due = Clock::now() + std::chrono::milliseconds(delayed ? delay_ms : 0);
        // Kept in due order; equal times keep the order they were posted in.
        const auto at =
            std::upper_bound(entries.begin(), entries.end(), due,
                             [](Clock::time_point t, const Entry& e) { return t < e.due; });
        entries.insert(at, Entry{due, delayed, std::move(task)});
        return true;
    }
};

SdlMainThreadTasks::SdlMainThreadTasks() : queue_(std::make_shared<Queue>()) {
    token_ = events::MainThreadDispatcher::register_backend({
        [queue = queue_](events::Task task) { return queue->post(std::move(task), 0); },
        [main = std::this_thread::get_id()] { return std::this_thread::get_id() == main; },
        [queue = queue_](events::Task task, int delay_ms) {
            return queue->post(std::move(task), delay_ms);
        },
    });
}

SdlMainThreadTasks::~SdlMainThreadTasks() {
    events::MainThreadDispatcher::unregister_backend(token_);
    std::deque<Queue::Entry> left;
    {
        std::lock_guard lock(queue_->mutex);
        queue_->accepting = false;
        left.swap(queue_->entries);
    }
    for (auto& entry : left)
        if (!entry.delayed)
            entry.task();
}

void SdlMainThreadTasks::run_due(Clock::time_point now) {
    std::vector<events::Task> due;
    {
        std::lock_guard lock(queue_->mutex);
        while (!queue_->entries.empty() && queue_->entries.front().due <= now) {
            due.push_back(std::move(queue_->entries.front().task));
            queue_->entries.pop_front();
        }
    }
    for (auto& task : due)
        task();
}

// ── The loop ─────────────────────────────────────────────────────────────────

void sdl_pump_until(SdlMainThreadTasks::Clock::time_point frame_end, const bool& closed,
                    const std::function<void(const SDL_Event&)>& handle) {
    using std::chrono::milliseconds;
    while (!closed) {
        const auto left =
            std::chrono::ceil<milliseconds>(frame_end - SdlMainThreadTasks::Clock::now()).count();
        SDL_Event event;
        const bool got = left > 0 ? SDL_WaitEventTimeout(&event, static_cast<Sint32>(left))
                                  : SDL_PollEvent(&event);
        if (got)
            handle(event);
        else if (left <= 0)
            return;
    }
}

bool sdl_write_editor_frame(ContractEditorSession& session, const std::string& path) {
    std::vector<std::uint8_t> png;
    auto* editor = session.editor();
    auto* automation = editor != nullptr ? editor->automation() : nullptr;
    if (automation == nullptr || !automation->capture_png(png) || png.empty()) {
        runtime::log_error("Standalone: the editor offers no frame capture");
        return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    out.close();
    if (!out) {
        runtime::log_error("Standalone: could not write {}", path);
        return false;
    }
    runtime::log_info("Standalone: wrote {}", path);
    return true;
}

// ── Keys ─────────────────────────────────────────────────────────────────────

namespace {

EditorKey editor_key(SDL_Keycode code) {
    switch (code) {
    case SDLK_SPACE:
        return EditorKey::space;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
        return EditorKey::enter;
    case SDLK_TAB:
        return EditorKey::tab;
    case SDLK_BACKSPACE:
        return EditorKey::backspace;
    case SDLK_ESCAPE:
        return EditorKey::escape;
    case SDLK_DELETE:
        return EditorKey::delete_forward;
    case SDLK_LEFT:
        return EditorKey::left;
    case SDLK_RIGHT:
        return EditorKey::right;
    case SDLK_UP:
        return EditorKey::up;
    case SDLK_DOWN:
        return EditorKey::down;
    case SDLK_HOME:
        return EditorKey::home;
    case SDLK_END:
        return EditorKey::end;
    case SDLK_PAGEUP:
        return EditorKey::page_up;
    case SDLK_PAGEDOWN:
        return EditorKey::page_down;
    default:
        return EditorKey::none;
    }
}

bool is_text(SDL_Keycode code) {
    return code >= 0x20 && code != 0x7F && (code & (SDLK_SCANCODE_MASK | SDLK_EXTENDED_MASK)) == 0;
}

char32_t lowercase_ascii(char32_t c) {
    return c >= U'A' && c <= U'Z' ? c + 32 : c;
}

} // namespace

EditorKeyEvent sdl_contract_key_event(const SDL_KeyboardEvent& key) {
    EditorKeyEvent event;
    event.key = editor_key(key.key);
    // The character Shift and Caps Lock make of the key, as AppKit reports it.
    const auto shifted = SDL_GetKeyFromScancode(
        key.scancode, static_cast<SDL_Keymod>(key.mod & (SDL_KMOD_SHIFT | SDL_KMOD_CAPS)), false);
    if (event.key == EditorKey::space)
        event.character = U' ';
    else if (is_text(key.key))
        event.character = static_cast<char32_t>(is_text(shifted) ? shifted : key.key);
    if ((key.mod & SDL_KMOD_SHIFT) != 0)
        event.modifiers |= editor_modifier_shift;
    if ((key.mod & SDL_KMOD_CTRL) != 0)
        event.modifiers |= editor_modifier_control;
    if ((key.mod & SDL_KMOD_ALT) != 0)
        event.modifiers |= editor_modifier_alt;
    if ((key.mod & SDL_KMOD_GUI) != 0)
        event.modifiers |= editor_modifier_command;
    event.is_down = key.down;
    event.is_repeat = key.down && key.repeat;
    event.physical_key = static_cast<std::uint32_t>(key.scancode) + 1u;
    return event;
}

SdlAppKeys::SdlAppKeys(std::vector<StandaloneContractMenuItem> items,
                       std::function<void()> on_transport)
    : items_(std::move(items)), on_transport_(std::move(on_transport)) {
    constexpr std::string_view kEditingKeys = "acvxyz";
    for (auto& item : items_) {
        if (item.option_modifier || item.key.size() != 1 ||
            kEditingKeys.find(static_cast<char>(lowercase_ascii(
                static_cast<unsigned char>(item.key[0])))) == std::string_view::npos)
            continue;
        runtime::log_warn("Standalone: \"{}\" gets no shortcut, because Ctrl+{} edits text",
                          item.title, item.key);
        item.key.clear();
    }
}

bool SdlAppKeys::take(ContractEditorSession* session, const EditorKeyEvent& event, char32_t base,
                      bool alt_graph) {
    if (session != nullptr && event.key == EditorKey::space && event.modifiers == 0) {
        if (session->offer_key(event) == KeyDisposition::forward && event.is_down &&
            !event.is_repeat && on_transport_)
            on_transport_();
        return true;
    }
    if (!event.is_down || alt_graph || base == 0)
        return false;
    for (const auto& item : items_) {
        // Closing the app stays with the window's close button, as in the view
        // standalone.
        if (item.role == StandaloneContractMenuItem::Role::quit || item.key.size() != 1)
            continue;
        const int wanted =
            editor_modifier_control | (item.option_modifier ? editor_modifier_alt : 0);
        if (event.modifiers != wanted ||
            lowercase_ascii(base) != static_cast<unsigned char>(item.key[0]))
            continue;
        if (!event.is_repeat && item.action)
            pending_.push_back(item.action);
        return true;
    }
    return false;
}

void SdlAppKeys::run_pending(const bool& closed) {
    for (auto& action : std::exchange(pending_, {}))
        if (!closed)
            action();
}

void sdl_window_key(ContractEditorSession& session, bool main, SdlAppKeys& keys,
                    const SDL_KeyboardEvent& key) {
    const auto event = sdl_contract_key_event(key);
    const char32_t base = is_text(key.key) ? static_cast<char32_t>(key.key) : 0;
    if (!keys.take(main ? &session : nullptr, event, base, (key.mod & SDL_KMOD_MODE) != 0))
        session.offer_key(event);
}

SdlLiveFrames::SdlLiveFrames(const bool& waiting, std::function<void(SDL_WindowID)> frame)
    : waiting_(waiting), frame_(std::move(frame)) {
    SDL_AddEventWatch(&SdlLiveFrames::seen, this);
}

SdlLiveFrames::~SdlLiveFrames() {
    SDL_RemoveEventWatch(&SdlLiveFrames::seen, this);
}

bool SDLCALL SdlLiveFrames::seen(void* self, SDL_Event* event) {
    const auto& live = *static_cast<SdlLiveFrames*>(self);
    // SDL sets data1 to 1 for an expose from its native modal loop.
    if (event->type == SDL_EVENT_WINDOW_EXPOSED && event->window.data1 == 1 && SDL_IsMainThread() &&
        live.waiting_)
        live.frame_(event->window.windowID);
    return true;
}

void sdl_enter_editor(bool& waiting, const std::function<void()>& call) {
    struct RestoreWaiting {
        bool& waiting;
        bool previous;
        ~RestoreWaiting() {
            waiting = previous;
        }
    };
    const RestoreWaiting restore{waiting, std::exchange(waiting, false)};
    call();
}

void sdl_child_key(ContractEditorSession* session, SdlAppKeys& keys, const EditorKeyEvent& event,
                   char32_t base, bool alt_graph, bool& waiting,
                   const std::function<void()>& deliver) {
    sdl_enter_editor(waiting, [&] {
        if (!keys.take(session, event, base, alt_graph))
            deliver();
    });
}

#if defined(_WIN32)
struct SdlChildKeyHook::Message {
    // True leaves the message to SDL. An editor's own keys are delivered here
    // instead, because SDL would deliver them while the app counts as waiting.
    static bool SDLCALL seen(void* self, MSG* msg) {
        if (msg->message < WM_KEYFIRST || msg->message > WM_KEYLAST)
            return true;
        auto& hook = *static_cast<SdlChildKeyHook*>(self);
        const auto target = hook.find_(msg->hwnd);
        if (target.session == nullptr)
            return true;
        const auto deliver = [msg] {
            TranslateMessage(msg);
            DispatchMessageW(msg);
        };
        const bool down = msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN;
        const bool up = msg->message == WM_KEYUP || msg->message == WM_SYSKEYUP;
        // Typed text is no key, and an input method that is composing owns its keys.
        if ((!down && !up) || msg->wParam == VK_PROCESSKEY) {
            sdl_enter_editor(hook.waiting_, deliver);
            return false;
        }
        const auto held = [](int key) { return (GetKeyState(key) & 0x8000) != 0; };
        EditorKeyEvent event;
        if (held(VK_SHIFT))
            event.modifiers |= editor_modifier_shift;
        if (held(VK_CONTROL))
            event.modifiers |= editor_modifier_control;
        if (held(VK_MENU))
            event.modifiers |= editor_modifier_alt;
        if (held(VK_LWIN) || held(VK_RWIN))
            event.modifiers |= editor_modifier_command;
        event.is_down = down;
        event.is_repeat = down && (msg->lParam & (1 << 30)) != 0;
        event.physical_key = static_cast<std::uint32_t>((msg->lParam >> 16) & 0x1FF) + 1u;
        if (msg->wParam == VK_SPACE)
            event.key = EditorKey::space;
        // The top bit marks a dead key.
        const auto base = static_cast<char32_t>(
            MapVirtualKeyW(static_cast<UINT>(msg->wParam), MAPVK_VK_TO_CHAR) & 0x7FFFFFFF);
        event.character = base;
        // A Space from the main window is not delivered even when the editor
        // used it: it has had its one look, and the child would offer it again.
        sdl_child_key(target.main ? target.session : nullptr, hook.keys_, event, base,
                      held(VK_RMENU), hook.waiting_, deliver);
        return false;
    }
};

SdlChildKeyHook::SdlChildKeyHook(Find find, SdlAppKeys& keys, bool& waiting)
    : find_(std::move(find)), keys_(keys), waiting_(waiting) {
    SDL_SetWindowsMessageHook(&Message::seen, this);
}

SdlChildKeyHook::~SdlChildKeyHook() {
    SDL_SetWindowsMessageHook(nullptr, nullptr);
}
#endif

} // namespace pulp::format::detail
