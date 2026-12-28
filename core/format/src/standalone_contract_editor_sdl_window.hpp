#pragma once

// The contract-editor standalone's window on Windows and desktop Linux: an SDL
// window whose native handle is the editor's parent. The editor's own child
// window draws and takes the mouse, the text and most keys; this window sizes
// it, ticks it, and acts on the keys the editor leaves to the app.
//
// Private to core/format. No view, canvas or render type appears here.

#include <pulp/format/detail/standalone_contract_editor.hpp>
#include <pulp/format/editor_host.hpp>

#include <SDL3/SDL.h>

#include <functional>
#include <string>

namespace pulp::format::detail {

/// What a test replaces to run the window without a real display.
struct SdlStandaloneSeams {
    /// The SDL video driver to require. Empty: "x11" on Linux, whose window id
    /// is what an editor can attach to, and SDL's own choice elsewhere.
    std::string video_driver;
    /// The window as an editor's parent. Empty: its HWND or X11 window.
    std::function<NativeParent(SDL_Window*)> native_parent;
    /// Synchronize the SDL window before exposing it as a native parent.
    std::function<bool(SDL_Window*)> sync_window = SDL_SyncWindow;
    std::function<SDL_WindowFlags(SDL_Window*)> window_flags = SDL_GetWindowFlags;
    std::function<bool(SDL_Window*)> restore_window = SDL_RestoreWindow;
    std::function<bool(SDL_Window*)> raise_window = SDL_RaiseWindow;
    /// SDL window units per editor unit. Empty: the window's DPI on Windows,
    /// where SDL measures in pixels and an editor in logical units, else 1.
    std::function<double(SDL_Window*)> window_scale;
};

/// `run_standalone_contract_editor()` over SDL. `options.on_window_ready` gets
/// the `SDL_Window*`.
bool run_sdl_contract_editor(Processor& processor, state::StateStore& store, EditorFactory& factory,
                             const StandaloneContractEditorOptions& options,
                             const SdlStandaloneSeams& seams = {});

} // namespace pulp::format::detail
