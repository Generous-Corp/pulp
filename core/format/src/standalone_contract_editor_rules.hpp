#pragma once

// What every native window that hosts a standalone's contract editor decides
// the same way, whatever toolkit draws the window: which items the app menu
// holds, and how large the editor opens on a given screen. The platform file
// supplies the window and calls these. Private to core/format; no toolkit,
// view, canvas or render type appears here.

#include <pulp/format/detail/editor_size_constraint.hpp>
#include <pulp/format/detail/standalone_contract_editor.hpp>
#include <pulp/format/standalone_panel.hpp>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace pulp::format::detail {

// The SDL host builds its own opener for an installed form. Giving it an
// opener that cannot show a window would advertise a dead menu item.
inline void configure_standalone_settings(StandaloneContractEditorOptions& options,
                                          bool has_app_opener, bool native_window_supported,
                                          EditorFactory* form, AudioMidiSettings& host,
                                          std::function<bool()> open_window) {
    if (has_app_opener || native_window_supported) {
        options.on_open_settings = std::move(open_window);
    } else if (form) {
        options.settings_form = form;
        options.settings_form_host = &host;
    }
}

/// The menu actions only the native window can carry out. The menu is built
/// before the window exists, so each one looks its window up when it is called.
struct StandaloneWindowActions {
    std::function<void()> open_plugin_settings;
    std::function<void()> close_window;
};

/// The app menu as a model: "Check for Updates…" when the updater offers it,
/// "Audio/MIDI Settings…" (main modifier and comma), "<name> Settings…" (with
/// Option or Alt as well) for the plug-in's settings editor, one item per panel
/// on its shortcut, and a Quit that closes the editor window, so the editor
/// detaches in order. Built for every run, headless included, so a test reads
/// the same items the window installs.
inline std::vector<StandaloneContractMenuItem>
build_standalone_menu(const StandaloneContractEditorOptions& options, bool plugin_settings,
                      const std::string& name, StandaloneWindowActions actions) {
    using Role = StandaloneContractMenuItem::Role;
    // Spelled as bytes: a compiler told of no source encoding, as on Windows, may
    // write the character itself in the system's code page.
    const std::string ellipsis = "\xE2\x80\xA6";
    std::vector<StandaloneContractMenuItem> items;
    if (options.on_check_for_updates)
        items.push_back({Role::updates, "Check for Updates" + ellipsis, "", false,
                         options.on_check_for_updates});
    if (options.on_open_settings)
        items.push_back({Role::audio_settings, "Audio/MIDI Settings" + ellipsis, ",", false,
                         [open = options.on_open_settings] { open(); }});
    if (plugin_settings)
        items.push_back({Role::plugin_settings, name + " Settings" + ellipsis, ",", true,
                         std::move(actions.open_plugin_settings)});
    for (auto* panel : options.panels) {
        const char shortcut = panel->shortcut();
        items.push_back({Role::panel, panel->menu_title(),
                         shortcut != 0 ? std::string(1, shortcut) : std::string(), false,
                         [panel] { panel->toggle(); }});
    }
    items.push_back({Role::quit, "Quit " + name, "q", false, std::move(actions.close_window)});
    return items;
}

/// Open inside the screen: shrink an oversized editor, keeping its aspect and
/// limits, to the usable screen area less the window's own frame. True when it
/// changed `width` or `height`. All sizes are in the editor's units.
inline bool fit_standalone_editor(const ViewSize& hints, std::uint32_t& width,
                                  std::uint32_t& height, double visible_width,
                                  double visible_height, double chrome_width,
                                  double chrome_height) {
    const double room_width = visible_width - chrome_width;
    const double room_height = visible_height - chrome_height;
    if (room_width < 1.0 || room_height < 1.0)
        return false;
    const auto asked = std::pair{width, height};
    fit_size_to_area(hints, width, height, static_cast<std::uint32_t>(room_width),
                     static_cast<std::uint32_t>(room_height));
    return asked != std::pair{width, height};
}

} // namespace pulp::format::detail
