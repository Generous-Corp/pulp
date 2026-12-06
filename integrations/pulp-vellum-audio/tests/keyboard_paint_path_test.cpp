// The musical typing keyboard requires the GPU host on its own view, not on
// the root. An editor that embeds it in a root that does not need the GPU gets
// a host on the CPU path, which must draw it as the GPU host does: the same
// keys, labels and pressed state.

#include <catch2/catch_test_macros.hpp>

#include <pulp/vellum_audio/musical_typing_keyboard.hpp>

#include <vellum/graphics/dawn_native_bootstrap.hpp>
#include <vellum/view/input_events.hpp>
#include <vellum/view/plugin_view_host.hpp>
#include <vellum/view/view.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

// PNG to tightly packed RGBA (keyboard_png_decode_mac.cpp, kept apart so the
// system image headers stay out of this file's namespace).
bool pulp_test_decode_png_rgba(const std::vector<std::uint8_t>& png,
                               std::vector<std::uint8_t>& rgba, std::size_t& width,
                               std::size_t& height);

using namespace pulp::vellum_audio;
using ::vellum::view::KeyCode;
using ::vellum::view::KeyEvent;
using ::vellum::view::View;

namespace {
void refit(MusicalTypingKeyboard& kb) {
    kb.set_bounds({0, 0, kb.panel_width(), kb.panel_height()});
}
// RGBA pixels of a PNG, via ImageIO.
struct Rgba {
    std::vector<std::uint8_t> px;
    std::size_t w = 0, h = 0;
};
Rgba decode(const std::vector<std::uint8_t>& png) {
    Rgba out;
    if (!pulp_test_decode_png_rgba(png, out.px, out.w, out.h))
        out = {};
    return out;
}
// Share of pixels whose largest channel difference exceeds 8.
double share_over_8(const Rgba& a, const Rgba& b) {
    if (a.px.empty() || a.w != b.w || a.h != b.h)
        return 1.0;
    std::size_t over = 0;
    for (std::size_t i = 0; i < a.px.size(); i += 4) {
        int m = 0;
        for (int c = 0; c < 3; ++c)
            m = std::max(m, std::abs(int(a.px[i + c]) - int(b.px[i + c])));
        if (m > 8)
            ++over;
    }
    return double(over) / double(a.w * a.h);
}
// The keyboard inside a root that does not itself need the GPU, as an editor
// would embed it, captured from a host on the CPU path or the GPU host.
struct HostedKeyboard {
    View root;
    MusicalTypingKeyboard* kb = nullptr;
    std::unique_ptr<::vellum::view::PluginViewHost> host;
    explicit HostedKeyboard(bool use_gpu) {
        auto owned = std::make_unique<MusicalTypingKeyboard>();
        kb = owned.get();
        refit(*kb);
        root.add_child(std::move(owned));
        root.set_bounds({0, 0, kb->panel_width(), kb->panel_height()});
        ::vellum::view::PluginViewHost::Options options;
        options.size = {static_cast<std::uint32_t>(kb->panel_width()),
                        static_cast<std::uint32_t>(kb->panel_height())};
        options.use_gpu = use_gpu;
        host = ::vellum::view::PluginViewHost::create(root, options);
    }
    Rgba capture(const char* name) {
        auto png = host->capture_back_buffer_png();
        if (const char* dir = std::getenv("PULP_TEST_KEYBOARD_PNG_DIR"))
            std::ofstream(std::string(dir) + "/" + name + ".png", std::ios::binary)
                .write(reinterpret_cast<const char*>(png.data()),
                       static_cast<std::streamsize>(png.size()));
        return decode(png);
    }
};
} // namespace

// The keyboard requires the GPU host only on its own view, not the root, so an
// editor that embeds it in a root that does not need the GPU paints it on the
// CPU path. It draws there as it does on the GPU: same keys, labels and pressed
// state, within the edge anti-aliasing the two rasterizers differ by.
TEST_CASE("MusicalTypingKeyboard draws the same on the CPU path as on the GPU host",
          "[musical-typing][paint-path]") {
    std::string error;
    if (!::vellum::app_host::register_native_dawn_bootstrap(&error))
        SKIP("Dawn bootstrap unavailable: " << error);
    HostedKeyboard gpu(true), cpu(false);
    REQUIRE(gpu.host);
    REQUIRE(cpu.host);
    if (gpu.host->gpu_surface() == nullptr)
        SKIP("no GPU for the reference render");
    // A Vellum whose plug-in host has no CPU path paints both on the GPU.
    if (cpu.host->gpu_surface() != nullptr)
        SKIP("this Vellum's plug-in host has no CPU paint path");

    const Rgba g = gpu.capture("keyboard-gpu");
    const Rgba c = cpu.capture("keyboard-cpu");
    REQUIRE(!g.px.empty());
    REQUIRE(g.w == c.w);
    REQUIRE(g.h == c.h);
    const double idle = share_over_8(g, c);
    INFO("idle: CPU vs GPU, share of pixels over 8: " << idle);
    CHECK(idle <= 0.04);

    // A pressed key shows on both paths, and both show the same press.
    KeyEvent down{};
    down.key = KeyCode::a;
    down.is_down = true;
    gpu.kb->on_key_event(down);
    cpu.kb->on_key_event(down);
    const Rgba gp = gpu.capture("keyboard-gpu-pressed");
    const Rgba cp = cpu.capture("keyboard-cpu-pressed");
    CHECK(share_over_8(g, gp) > 0.0005); // control: the press changed the GPU frame
    CHECK(share_over_8(c, cp) > 0.0005); // and the CPU frame
    const double pressed = share_over_8(gp, cp);
    INFO("pressed: CPU vs GPU, share of pixels over 8: " << pressed);
    CHECK(pressed <= 0.04);

    // Control: the tolerance tells a different keyboard state apart. The CPU
    // idle frame against the GPU pressed frame differs by the press.
    CHECK(share_over_8(c, gp) > share_over_8(cp, gp));
}
