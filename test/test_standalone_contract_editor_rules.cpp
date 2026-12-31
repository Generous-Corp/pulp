// test_standalone_contract_editor_rules.cpp: what every native window of the
// contract-editor standalone decides the same way, checked without a window:
// the app menu's items and the size the editor opens at on a small screen.

#include <catch2/catch_test_macros.hpp>

#include "standalone_contract_editor_rules.hpp"

#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using namespace pulp;
using format::detail::build_standalone_menu;
using format::detail::fit_standalone_editor;
using format::detail::StandaloneContractEditorOptions;
using format::detail::StandaloneContractMenuItem;
using Role = StandaloneContractMenuItem::Role;

namespace {

class CountingPanel final : public format::StandalonePanel {
  public:
    CountingPanel(std::string title, char shortcut)
        : title_(std::move(title)), shortcut_(shortcut) {}
    int toggles = 0;

    std::string menu_title() const override {
        return title_;
    }
    char shortcut() const override {
        return shortcut_;
    }
    bool toggle() override {
        ++toggles;
        return true;
    }
    bool is_visible() const override {
        return false;
    }
    void set_primary_window(void*) override {}
    void drain_midi_into(midi::MidiBuffer&, int) noexcept override {}
    void shutdown() noexcept override {}

  private:
    std::string title_;
    char shortcut_;
};

std::vector<Role> roles(const std::vector<StandaloneContractMenuItem>& items) {
    std::vector<Role> out;
    for (const auto& item : items)
        out.push_back(item.role);
    return out;
}

// The size a 400x300 editor opens at. It holds 4:3 and is never under 200x150.
struct Opening {
    std::uint32_t width = 400;
    std::uint32_t height = 300;
    bool changed = false;
};
Opening open_in(double visible_width, double visible_height, double chrome_width,
                double chrome_height) {
    format::ViewSize hints;
    hints.min_width = 200;
    hints.min_height = 150;
    hints.max_width = 800;
    hints.max_height = 600;
    hints.aspect_ratio = 4.0 / 3.0;
    Opening size;
    size.changed = fit_standalone_editor(hints, size.width, size.height, visible_width,
                                         visible_height, chrome_width, chrome_height);
    return size;
}

} // namespace

TEST_CASE("the standalone menu lists every offered item in order",
          "[standalone][standalone-editor-rules]") {
    CountingPanel typing("Musical Typing", 'k');
    CountingPanel plain("Scope", 0);
    int updates = 0, audio = 0, plugin = 0, closed = 0;
    StandaloneContractEditorOptions options;
    options.on_check_for_updates = [&] { ++updates; };
    options.on_open_settings = [&] {
        ++audio;
        return true;
    };
    options.panels = {&typing, &plain};

    const auto items = build_standalone_menu(
        options, /*plugin_settings=*/true, "Synth",
        {.open_plugin_settings = [&] { ++plugin; }, .close_window = [&] { ++closed; }});
    REQUIRE(roles(items) == std::vector<Role>{Role::updates, Role::audio_settings,
                                              Role::plugin_settings, Role::panel, Role::panel,
                                              Role::quit});
    CHECK(items[0].title == "Check for Updates\xE2\x80\xA6");
    CHECK(items[0].key.empty());
    CHECK(items[1].title == "Audio/MIDI Settings\xE2\x80\xA6");
    CHECK(items[1].key == ",");
    CHECK_FALSE(items[1].option_modifier);
    CHECK(items[2].title == "Synth Settings\xE2\x80\xA6");
    CHECK(items[2].key == ",");
    CHECK(items[2].option_modifier);
    CHECK(items[3].title == "Musical Typing");
    CHECK(items[3].key == "k");
    // A panel without a shortcut has no key, not a key of one zero byte.
    CHECK(items[4].key.empty());
    CHECK(items[5].title == "Quit Synth");
    CHECK(items[5].key == "q");

    for (const auto& item : items) {
        REQUIRE(static_cast<bool>(item.action));
        item.action();
    }
    CHECK(updates == 1);
    CHECK(audio == 1);
    CHECK(plugin == 1);
    CHECK(typing.toggles == 1);
    CHECK(plain.toggles == 1);
    CHECK(closed == 1);
}

TEST_CASE("the standalone menu holds only Quit when nothing else is offered",
          "[standalone][standalone-editor-rules]") {
    const auto items = build_standalone_menu({}, /*plugin_settings=*/false, "Synth", {});
    CHECK(roles(items) == std::vector<Role>{Role::quit});
}

TEST_CASE("a standalone editor opens inside the screen less the window's frame",
          "[standalone][standalone-editor-rules]") {
    // 320x260 of screen less a 0x20 title bar leaves 320x240: exactly 4:3.
    const auto fitted = open_in(320, 260, 0, 20);
    CHECK(fitted.changed);
    CHECK(fitted.width == 320);
    CHECK(fitted.height == 240);

    // The editor alone would fit a 400x300 screen. With a frame it does not.
    CHECK_FALSE(open_in(400, 300, 0, 0).changed);
    const auto framed = open_in(400, 300, 0, 30);
    CHECK(framed.changed);
    CHECK(framed.height <= 270);
    CHECK(std::abs(framed.width - framed.height * 4.0 / 3.0) <= 1.0);
    CHECK(open_in(400, 300, 40, 0).width <= 360);
}

TEST_CASE("a standalone editor keeps its size when it fits or no screen is known",
          "[standalone][standalone-editor-rules]") {
    for (const auto size : {open_in(1920, 1080, 0, 30), open_in(0, 0, 0, 30)}) {
        CHECK_FALSE(size.changed);
        CHECK(size.width == 400);
        CHECK(size.height == 300);
    }
}
