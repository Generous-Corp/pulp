#include "standalone_contract_editor_sdl_platform.hpp"

#include <pulp/format/editor_host.hpp>
#include <pulp/runtime/log.hpp>

#include <cstdint>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// Before SDL_main.h, which would otherwise rename main().
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#endif

namespace pulp::format::detail {

SdlVideo::SdlVideo(std::string driver) {
#if defined(__linux__)
    if (driver.empty())
        driver = "x11";
#endif
#if defined(_WIN32)
    // Its own window class name: a UI library in the same app may carry a
    // second copy of SDL, whose default class name would be the same.
    registered_ = SDL_RegisterApp("PulpStandaloneWindow", 0, nullptr);
#endif
    if (!driver.empty())
        SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, driver.c_str(), SDL_HINT_OVERRIDE);
    started_ = SDL_InitSubSystem(SDL_INIT_VIDEO);
    const std::string error = started_ ? "" : SDL_GetError();
    if (!driver.empty())
        SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    const char* current = started_ ? SDL_GetCurrentVideoDriver() : nullptr;
    ok_ = started_ && (driver.empty() || (current != nullptr && driver == current));
    if (ok_)
        return;
    if (driver == "x11")
        runtime::log_error("Standalone: the editor window needs an X11 display, and none could "
                           "be opened ({}). On a Wayland desktop, install and enable XWayland",
                           started_ ? "SDL is already using another display system" : error);
    else
        runtime::log_error("Standalone: SDL could not open a display ({})", error);
}

SdlVideo::~SdlVideo() {
    // Only this run's reference: the rest of the process may use SDL too.
    if (started_)
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
#if defined(_WIN32)
    if (registered_)
        SDL_UnregisterApp();
#endif
}

NativeParent sdl_native_parent(SDL_Window* window) {
    NativeParent parent;
    [[maybe_unused]] const auto properties = SDL_GetWindowProperties(window);
#if defined(_WIN32)
    parent.handle = SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (parent.handle != nullptr)
        parent.kind = NativeParentKind::win32_window;
#elif defined(__linux__)
    parent.window_id = static_cast<std::uint64_t>(
        SDL_GetNumberProperty(properties, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    if (parent.window_id != 0)
        parent.kind = NativeParentKind::x11_window;
#endif
    return parent;
}

double sdl_window_scale([[maybe_unused]] SDL_Window* window) {
#if defined(_WIN32)
    const auto parent = sdl_native_parent(window);
    const UINT dpi =
        parent.handle != nullptr ? GetDpiForWindow(static_cast<HWND>(parent.handle)) : 0;
    if (dpi != 0)
        return dpi / 96.0;
#endif
    return 1.0;
}

void* sdl_panel_window(const NativeParent& parent) {
    if (parent.handle != nullptr)
        return parent.handle;
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(parent.window_id));
}

} // namespace pulp::format::detail
