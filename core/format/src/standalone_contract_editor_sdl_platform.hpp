#pragma once

// The contract-editor standalone's SDL display, native window handles and entry
// point.
// Private to core/format.

#include <SDL3/SDL.h>

#include <string>

namespace pulp::format {
class EditorFactory;
class Processor;
struct NativeParent;
}

namespace pulp::state {
class StateStore;
}

namespace pulp::format::detail {

struct StandaloneContractEditorOptions;

/// `run_standalone_contract_editor()` over SDL on the real display. It is
/// declared here so that its caller does not compile the editor headers.
bool run_sdl_contract_editor(Processor& processor, state::StateStore& store, EditorFactory& factory,
                             const StandaloneContractEditorOptions& options);

/// SDL's video subsystem for one run, on the required driver.
class SdlVideo {
  public:
    /// `driver` is the SDL video driver to require. Empty: "x11" on Linux, whose
    /// window id is what an editor can attach to, and SDL's own choice elsewhere.
    explicit SdlVideo(std::string driver);
    /// Gives back only this object's use of SDL.
    ~SdlVideo();
    SdlVideo(const SdlVideo&) = delete;
    SdlVideo& operator=(const SdlVideo&) = delete;

    bool ok() const {
        return ok_;
    }

  private:
#if defined(_WIN32)
    bool registered_ = false;
#endif
    bool started_ = false;
    bool ok_ = false;
};

/// The window as an editor's parent: its HWND or X11 window. `none` when SDL
/// runs on a driver that has neither.
NativeParent sdl_native_parent(SDL_Window* window);

/// SDL window units per editor unit: the window's DPI on Windows, where SDL
/// measures in pixels and an editor in logical units, else 1.
double sdl_window_scale(SDL_Window* window);

/// The native window as the pointer a tool window is handed.
void* sdl_panel_window(const NativeParent& parent);

} // namespace pulp::format::detail
