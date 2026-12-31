#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include "support/portable_env.hpp"
#include "support/unique_temp_dir.hpp"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <pulp/canvas/canvas.hpp>
#include <pulp/format/detail/au_v2_editor_resize.hpp>
#include <pulp/format/editor_assets.hpp>
#include <pulp/format/editor_idle_pump.hpp>
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/editor_ui.hpp>
#include <pulp/format/gpu_host_select.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/format/editor_owner.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/format/view_bridge.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/runtime/trace_session.hpp>
#include <pulp/state/listener_token.hpp>
#include <pulp/state/store.hpp>
#include <pulp/view/auto_ui.hpp>
#include <pulp/view/design_frame_view.hpp>
#include <pulp/view/host_param_surface.hpp>
#include <pulp/view/parameter_binding.hpp>
#include <pulp/view/scripted_ui.hpp>
#include <pulp/view/scripted_ui_prewarm.hpp>
#include <pulp/view/ui_components.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/widget_bridge.hpp>
#include <pulp/view/widgets.hpp>
#include <pulp/view/window_host.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef PULP_REPO_ROOT
#define PULP_REPO_ROOT "."
#endif

using namespace pulp;

namespace {

using pulp::test::set_env_var;
using pulp::test::unset_env_var;

class ScopedEnvVar {
public:
    explicit ScopedEnvVar(const char* name)
        : name_(name) {
        if (const char* value = std::getenv(name)) previous_ = value;
    }

    ~ScopedEnvVar() {
        if (previous_) {
            static_cast<void>(set_env_var(name_.c_str(), previous_->c_str()));
        } else {
            static_cast<void>(unset_env_var(name_.c_str()));
        }
    }

    void set(const char* value) const {
        REQUIRE(set_env_var(name_.c_str(), value) == 0);
    }

    void unset() const {
        REQUIRE(unset_env_var(name_.c_str()) == 0);
    }

private:
    std::string name_;
    std::optional<std::string> previous_;
};

class CountingWindowHost final : public view::WindowHost {
public:
    void show() override {}
    void hide() override {}
    bool is_visible() const override { return true; }
    void repaint() override { ++repaint_count; }
    void set_close_callback(std::function<void()>) override {}
    void run_event_loop() override {}

    int repaint_count = 0;
};

class StubProcessor : public format::Processor {
public:
    int opened_count = 0;
    int closed_count = 0;
    int resize_count = 0;
    uint32_t last_w = 0, last_h = 0;
    std::unique_ptr<view::View> custom_view;

    format::PluginDescriptor descriptor() const override {
        return {"Stub", "Acme", "com.acme.stub", "1.0.0", format::PluginCategory::Effect};
    }
    void define_parameters(state::StateStore& s) override {
        s.add_parameter({1, "Gain", "dB", {-60.0f, 12.0f, 0.0f}});
    }
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&,
                 const format::ProcessContext&) override {}

    format::ViewSize view_size() const override {
        return {480, 320, 320, 240, 1024, 768};
    }

    std::unique_ptr<view::View> create_view() override {
        return std::move(custom_view);
    }

    void on_view_opened(view::View&) override { ++opened_count; }
    void on_view_closed(view::View&) override { ++closed_count; }
    void on_view_resized(view::View&, uint32_t w, uint32_t h) override {
        ++resize_count;
        last_w = w;
        last_h = h;
    }
};

class BoundControlsView final : public view::View {
public:
    explicit BoundControlsView(state::StateStore& store) {
        auto knob = std::make_unique<view::Knob>();
        knob_ = knob.get();
        bindings_.push_back(view::bind_parameter(*knob_, store, 1));
        add_child(std::move(knob));

        auto fader = std::make_unique<view::Fader>();
        fader_ = fader.get();
        bindings_.push_back(view::bind_parameter(*fader_, store, 1));
        add_child(std::move(fader));
    }

    view::Knob* knob_ = nullptr;
    view::Fader* fader_ = nullptr;
    std::vector<view::ParameterBinding> bindings_;
};

class MultiBoundProcessor final : public StubProcessor {
public:
    std::unique_ptr<view::View> create_view() override {
        auto controls = std::make_unique<BoundControlsView>(state());
        views.push_back(controls.get());
        return controls;
    }

    std::vector<BoundControlsView*> views;
};

class ScriptedCustomViewProcessor : public StubProcessor {
public:
    view::ScriptedUiSession* active_scripted_ui() override {
        return scripted_session.get();
    }

    const view::ScriptedUiSession* active_scripted_ui() const override {
        return scripted_session.get();
    }

    std::unique_ptr<view::View> create_view() override {
        auto root = std::make_unique<view::View>();
        scripted_session = std::make_unique<view::ScriptedUiSession>(
            *root, state(), view::ScriptedUiOptions{});
        return root;
    }

    std::unique_ptr<view::ScriptedUiSession> scripted_session;
};

class ThrowingInPlaceOptInProcessor final : public ScriptedCustomViewProcessor {
public:
    bool supports_in_place_scripted_ui_reload() const override {
        throw std::runtime_error("fixture opt-in failure");
    }
};

// Uses the AutoUi default editor with NO processor-declared size (unlike
// StubProcessor, which overrides view_size()). Exercises the seam where the
// bridge adopts AutoUi's fitting size and makes the editor proportionally
// resizable.
class DefaultAutoUiProcessor : public StubProcessor {
public:
    int param_count = 7;
    void define_parameters(state::StateStore& s) override {
        for (int i = 1; i <= param_count; ++i) {
            s.add_parameter({static_cast<uint32_t>(i), "P" + std::to_string(i),
                             "", {0.0f, 1.0f, 0.5f}});
        }
    }
    // Fall through to the SDK default (no explicit size) so AutoUi fills it in.
    format::ViewSize view_size() const override {
        return format::Processor::view_size();
    }
};

// Uses AutoUi but declares a custom editor_size(). The SDK default view_size()
// surfaces that as a non-default preferred with no min/aspect — the bridge must
// treat it as an explicit choice and NOT substitute the AutoUi fit.
class CustomEditorSizeProcessor : public DefaultAutoUiProcessor {
public:
    std::pair<uint32_t, uint32_t> editor_size() const override { return {520, 360}; }
};

} // namespace

TEST_CASE("ViewBridge sizes the AutoUi default editor to fit its parameters",
          "[view_bridge][auto_ui]") {
    DefaultAutoUiProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    const auto fit = view::AutoUi::preferred_size(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    bridge.notify_attached();

    const auto& hints = bridge.size_hints();
    // Preferred adopts the AutoUi fit — opens large enough to show all 7 knobs.
    CHECK(hints.preferred_width == fit.width);
    CHECK(hints.preferred_height == fit.height);
    CHECK(bridge.width() == fit.width);
    CHECK(bridge.height() == fit.height);
    // Derived bounds make it resizable + aspect-locked, so the adapters pin the
    // design viewport and the grid scales uniformly (min-clamped, no truncation).
    CHECK(hints.min_width > 0);
    CHECK(hints.min_height > 0);
    CHECK(hints.aspect_ratio > 0.0);
    CHECK(format::should_pin_design_viewport(hints));

    bridge.close();
}

TEST_CASE("ViewBridge keeps a processor-declared size over the AutoUi fit",
          "[view_bridge][auto_ui]") {
    // StubProcessor uses AutoUi (create_view returns null) but declares an
    // explicit view_size() with min/max bounds. That declaration must win — the
    // AutoUi fit only fills the otherwise-unset default.
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    const auto& hints = bridge.size_hints();
    CHECK(hints.preferred_width == 480);
    CHECK(hints.preferred_height == 320);
    CHECK(hints.min_width == 320);
    CHECK(hints.max_width == 1024);
    bridge.close();
}

TEST_CASE("responsive viewport policy preserves aspect lock without pinning",
          "[view_bridge][resize][responsive]") {
    format::ViewSize hints{
        990, 645, 792, 516, 2640, 1720, 1320.0 / 860.0, 1320, 860,
    };
    hints.viewport_policy = format::ViewportPolicy::Responsive;

    CHECK_FALSE(format::should_pin_design_viewport(hints));
    CHECK(format::should_lock_view_aspect(hints));
    CHECK(hints.aspect_ratio == Catch::Approx(1320.0 / 860.0));
    // Authored dimensions remain available as provenance; Responsive means
    // hosts must not use them as a paint transform.
    CHECK(format::design_viewport_width(hints) == 1320);
    CHECK(format::design_viewport_height(hints) == 860);
}

TEST_CASE("fixed viewport policy can pin independently of aspect locking",
          "[view_bridge][resize][viewport-policy]") {
    format::ViewSize hints{990, 645, 792, 516, 2640, 1720, 0.0, 1320, 860};
    hints.viewport_policy = format::ViewportPolicy::FixedDesign;

    CHECK(format::should_pin_design_viewport(hints));
    CHECK_FALSE(format::should_lock_view_aspect(hints));
}

TEST_CASE("ViewBridge re-applies the AutoUi fit on close + reopen",
          "[view_bridge][auto_ui]") {
    // Daniel's exact repro: the default editor fit correctly on the FIRST open,
    // then reset/clipped on a later close + reopen. The fit is recomputed each
    // open() (gated on the untouched-default size), so it must re-apply
    // identically on the second open — not silently drop back to 400x300.
    DefaultAutoUiProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);
    const auto fit = view::AutoUi::preferred_size(store);

    format::ViewBridge bridge(p, store);

    auto assert_fitted = [&](const char* which) {
        INFO(which);
        const auto& h = bridge.size_hints();
        CHECK(h.preferred_width == fit.width);
        CHECK(h.preferred_height == fit.height);
        CHECK(h.min_width > 0);
        CHECK(h.min_height > 0);
        CHECK(h.aspect_ratio > 0.0);
        CHECK(format::should_pin_design_viewport(h));
    };

    REQUIRE(bridge.open());
    bridge.notify_attached();
    assert_fitted("first open");
    bridge.close();

    // Second open — the failure Daniel saw was here.
    REQUIRE(bridge.open());
    bridge.notify_attached();
    assert_fitted("second open");

    // Layout probe on the REOPENED view: at the design size the content fits
    // (no scroll needed → nothing clipped) and the first tile sits at the scroll
    // origin, reachable.
    auto* root = bridge.view();
    REQUIRE(root != nullptr);
    root->set_bounds({0.0f, 0.0f, static_cast<float>(fit.width),
                      static_cast<float>(fit.height)});
    root->layout_children();
    auto* body = dynamic_cast<view::ScrollView*>(root->child_at(1));
    REQUIRE(body != nullptr);
    CHECK(body->content_size().height <= body->local_bounds().height + 1.0f);
    auto* grid = body->child_at(0);
    REQUIRE(grid->child_count() == p.param_count);
    CHECK(grid->child_at(0)->bounds().y >= -0.5f);
    CHECK(grid->child_at(0)->bounds().y < 1.0f);
    bridge.close();
}

TEST_CASE("ViewBridge keeps a custom editor_size() over the AutoUi fit",
          "[view_bridge][auto_ui]") {
    CustomEditorSizeProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    const auto& hints = bridge.size_hints();
    // The explicit 520x360 wins; AutoUi does not override it.
    CHECK(hints.preferred_width == 520);
    CHECK(hints.preferred_height == 360);
    bridge.close();
}

TEST_CASE("ViewBridge falls back to AutoUi when create_view returns nullptr", "[view_bridge]") {
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE_FALSE(bridge.is_open());
    REQUIRE(bridge.view_count() == 0);
    REQUIRE(bridge.size_hints().preferred_width == 480);
    REQUIRE(bridge.size_hints().min_height == 240);

    std::string err;
    REQUIRE(bridge.open(&err));
    bridge.notify_attached();
    REQUIRE(bridge.is_open());
    REQUIRE(bridge.view() != nullptr);
    REQUIRE(bridge.view_count() == 1);
    REQUIRE(p.opened_count == 1);

    bridge.resize(600, 400);
    REQUIRE(p.resize_count == 1);
    REQUIRE(p.last_w == 600);
    REQUIRE(p.last_h == 400);
    REQUIRE(bridge.width() == 600);

    bridge.close();
    REQUIRE_FALSE(bridge.is_open());
    REQUIRE(p.closed_count == 1);
}

TEST_CASE("ViewBridge honors custom create_view()", "[view_bridge]") {
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);
    auto custom = std::make_unique<view::View>();
    auto* raw = custom.get();
    p.custom_view = std::move(custom);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    bridge.notify_attached();
    REQUIRE(bridge.view() == raw);
    REQUIRE_FALSE(bridge.uses_script_ui());
}

TEST_CASE("ViewBridge detects processor-owned scripted custom views",
          "[view_bridge][scripted-ui]") {
    // The store is declared first so it outlives the processor. A
    // ScriptedUiSession holds a StateStore& and flushes deferred gesture
    // releases through it while being destroyed, and the session is owned by
    // the PROCESSOR — so a processor declared first is destroyed last and
    // flushes through a store whose scope has already ended.
    state::StateStore store;
    ScriptedCustomViewProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    REQUIRE(bridge.uses_script_ui());
    REQUIRE(p.scripted_session != nullptr);
    REQUIRE(bridge.scripted_ui() == p.scripted_session.get());

    const auto& const_bridge = bridge;
    REQUIRE(const_bridge.scripted_ui() == p.scripted_session.get());
}

TEST_CASE("ViewBridge contains throwing scripted reload opt-in callbacks",
          "[view_bridge][scripted-ui][exceptions]") {
    // Store before processor: the scripted session this processor owns
    // outlives the processor's own members and reaches the store from its
    // destructor.
    state::StateStore store;
    ThrowingInPlaceOptInProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    REQUIRE(bridge.uses_script_ui());
    REQUIRE(bridge.scripted_ui() == p.scripted_session.get());
}

TEST_CASE("ViewBridge tells a scripted editor whether it is hosted or standalone",
          "[view_bridge][scripted-ui][keyboard]") {
    state::StateStore store;
    ScriptedCustomViewProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);

    // The session keeps the declaration and hands it to every realm it
    // builds (pinned in test_scripted_ui.cpp); this fixture never loads one.
    auto host_kind = [&p] {
        REQUIRE(p.scripted_session != nullptr);
        return p.scripted_session->host_kind();
    };

    SECTION("a plug-in adapter's processor reads as plugin") {
        REQUIRE(p.editor_host_kind() == format::EditorHostKind::plugin);
        format::ViewBridge bridge(p, store);
        REQUIRE(bridge.open());
        CHECK(host_kind() == "plugin");
    }

    SECTION("the standalone app's processor reads as standalone") {
        p.set_editor_host_kind(format::EditorHostKind::standalone);
        REQUIRE(p.editor_host_kind() == format::EditorHostKind::standalone);
        format::ViewBridge bridge(p, store);
        REQUIRE(bridge.open());
        CHECK(host_kind() == "standalone");
    }
}

namespace {

// A processor whose editor is a scripted document loaded view-first, the way
// a captured/imported editor should open in a plug-in host.
class DeferredScriptEditorProcessor final : public StubProcessor {
public:
    std::filesystem::path script_path;
    bool enable_runtime_import = false;
    int loaded_callbacks = 0;
    bool last_loaded = false;

    view::ScriptedUiSession* active_scripted_ui() override { return session.get(); }
    const view::ScriptedUiSession* active_scripted_ui() const override {
        return session.get();
    }

    std::unique_ptr<view::View> create_view() override {
        auto root = std::make_unique<view::View>();
        root->set_bounds({0, 0, 480, 320});
        session = std::make_unique<view::ScriptedUiSession>(
            *root, state(),
            view::ScriptedUiOptions{.script_path = script_path,
                                    .enable_hot_reload = false,
                                    .enable_theme_reload = false,
                                    .enable_runtime_import = enable_runtime_import});
        session->set_document_loaded_callback(
            [this](bool loaded, const std::string&) {
                ++loaded_callbacks;
                last_loaded = loaded;
            });
        if (!session->load_deferrable()) return nullptr;
        return root;
    }

    std::unique_ptr<view::ScriptedUiSession> session;
};

std::filesystem::path write_editor_script(const char* stem, const std::string& code) {
    const auto dir = pulp::test::make_unique_temp_dir(stem);
    std::ofstream(dir / "main.js") << code;
    return dir / "main.js";
}

} // namespace

TEST_CASE("Editor open: a hosted editor returns its view before evaluating the document",
          "[view_bridge][scripted-ui][editor-open]") {
    state::StateStore store;
    DeferredScriptEditorProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);
    p.script_path = write_editor_script("pulp-editor-open-gate",
                                        "createLabel('status', 'mounted', '');\n");

    REQUIRE(format::ViewBridge::Options::hosted_editor().defer_document_load);
    format::ViewBridge bridge(p, store, format::ViewBridge::Options::hosted_editor());
    const auto opened = std::chrono::steady_clock::now();
    REQUIRE(bridge.open());
    const auto open_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - opened).count();

    // The deterministic budget: nothing of the document ran inside open().
    REQUIRE(p.session != nullptr);
    CHECK(p.session->document_load_pending());
    CHECK(p.session->bridge() == nullptr);
    CHECK(p.loaded_callbacks == 0);
    // The host's size is known without the document.
    CHECK(bridge.width() == 480);
    CHECK(bridge.height() == 320);

    // First idle tick paints the empty editor; the second mounts the document,
    // on the live realm only.
    auto pump = format::make_editor_idle_pump(bridge);
    pump();
    CHECK(p.session->document_load_pending());
    pump();
    CHECK_FALSE(p.session->document_load_pending());
    REQUIRE(p.session->bridge() != nullptr);
    CHECK(p.session->bridge()->widget("status") != nullptr);
    CHECK(p.loaded_callbacks == 1);
    CHECK(p.last_loaded);
    CHECK(p.session->probe_realm_evaluations() == 0);
    // Tracked, not gated: wall time is host-dependent.
    UNSCOPED_INFO("hosted editor open() returned in " << open_ms << " ms");

    std::filesystem::remove_all(p.script_path.parent_path());
}

namespace {

// A view-first scripted editor that declares its own background, the way a
// captured design with a dark page should.
class DeclaredBackgroundEditorProcessor final : public StubProcessor {
public:
    std::filesystem::path script_path;
    std::optional<std::uint32_t> background;
    bool throw_on_background = false;

    std::optional<std::uint32_t> editor_background() const override {
        if (throw_on_background) throw std::runtime_error("no background");
        return background;
    }
    view::ScriptedUiSession* active_scripted_ui() override { return session.get(); }
    const view::ScriptedUiSession* active_scripted_ui() const override {
        return session.get();
    }
    std::unique_ptr<view::View> create_view() override {
        auto root = std::make_unique<view::View>();
        root->set_bounds({0, 0, 480, 320});
        session = std::make_unique<view::ScriptedUiSession>(
            *root, state(),
            view::ScriptedUiOptions{.script_path = script_path,
                                    .enable_hot_reload = false,
                                    .enable_theme_reload = false});
        if (!session->load_deferrable()) return nullptr;
        return root;
    }

    std::unique_ptr<view::ScriptedUiSession> session;
};

}  // namespace

TEST_CASE("Editor open: the host is handed the plug-in's own background before the document",
          "[view_bridge][scripted-ui][editor-open][first-frame]") {
    state::StateStore store;
    DeclaredBackgroundEditorProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);
    p.script_path = write_editor_script("pulp-editor-first-frame",
                                        "createLabel('status', 'mounted', '');\n");
    p.background = 0x05070A;

    format::ViewBridge bridge(p, store, format::ViewBridge::Options::hosted_editor());
    REQUIRE(bridge.open());
    // Resolved inside open(), while the document is still pending — which is
    // exactly when the host paints nothing but this colour.
    REQUIRE(p.session->document_load_pending());
    CHECK(bridge.view()->child_count() == 0);
    CHECK(bridge.editor_background_rgb() == 0x05070A);

    // Every adapter builds its host options through one helper; the colour
    // must survive it, or that format opens on the framework default.
    format::GpuHostDecision gpu;
    gpu.use_gpu = true;
    const auto opts = format::editor_host_options(bridge, gpu, {480, 320});
    CHECK(opts.background_rgb == 0x05070A);
    CHECK(opts.use_gpu);
    CHECK(opts.size.width == 480);
    CHECK(opts.size.height == 320);

    // Only the low 24 bits are a colour.
    p.background = 0xFF112233;
    format::ViewBridge masked(p, store, format::ViewBridge::Options::hosted_editor());
    REQUIRE(masked.open());
    CHECK(masked.editor_background_rgb() == 0x112233);

    std::filesystem::remove_all(p.script_path.parent_path());
}

TEST_CASE("Editor background falls back to the root theme, then the host default",
          "[view_bridge][first-frame]") {
    StubProcessor undeclared;
    // No declaration and no root: the documented host default.
    CHECK(format::resolve_editor_background(undeclared, nullptr) ==
          view::kEditorHostClearRgb);

    // A native editor paints its theme's bg.primary; that is its background.
    view::View root;
    auto theme = view::Theme::dark();
    theme.colors["bg.primary"] = canvas::Color::hex(0x203040);
    root.set_theme(theme);
    CHECK(format::resolve_editor_background(undeclared, &root) == 0x203040);

    // A declaration wins over the theme.
    DeclaredBackgroundEditorProcessor declared;
    declared.background = 0x05070A;
    CHECK(format::resolve_editor_background(declared, &root) == 0x05070A);

    // A throwing override never fails the open; it falls through.
    declared.throw_on_background = true;
    CHECK(format::resolve_editor_background(declared, &root) == 0x203040);
}

namespace {

// A host that records what the editor held when it was asked for its first
// frame: content-first means that frame is the mounted document.
class FirstFrameRecordingHost final : public view::PluginViewHost {
  public:
    std::function<void()> on_first_frame;
    int first_frame_requests = 0;

    view::NativeViewHandle native_handle() override {
        return nullptr;
    }
    void attach_to_parent(view::NativeViewHandle) override {}
    void detach() override {}
    void repaint() override {}
    void set_size(uint32_t w, uint32_t h) override {
        size_ = {w, h};
    }
    Size get_size() const override {
        return size_;
    }
    bool present_first_frame() override {
        ++first_frame_requests;
        if (on_first_frame)
            on_first_frame();
        return true;
    }

  private:
    Size size_{480, 320};
};

} // namespace

namespace {

// A plug-in that declares what its editor evaluates on open.
class PrewarmingProcessor : public StubProcessor {
public:
    std::string bundle_id = "com.acme.prewarm";
    bool editor = true;
    int prewarm_asks = 0;
    format::PluginDescriptor descriptor() const override {
        return {"Prewarm", "Acme", bundle_id, "1.0.0", format::PluginCategory::Effect};
    }
    bool has_editor() const override { return editor; }
    EditorPrewarm editor_prewarm() const override {
        ++const_cast<PrewarmingProcessor*>(this)->prewarm_asks;
        static const std::string runtime = [] {
            std::string code = "var __prewarmHook = 0;\n";
            while (code.size() < 8 * 1024) code += "__prewarmHook += 1; // editor runtime stand-in\n";
            return code;
        }();
        return {{runtime}, {}};
    }
};

std::vector<std::string> g_scheduled_scripts;
void record_prewarm(const format::Processor::EditorPrewarm& request) {
    for (const auto script : request.scripts) g_scheduled_scripts.emplace_back(script);
}

} // namespace

TEST_CASE("Editor prewarm: an instantiated plug-in's editor scripts are requested once per bundle",
          "[view_bridge][editor-open][editor-prewarm]") {
    // Adapters call request_editor_prewarm() when a host instantiates the
    // plug-in; it must reach the scheduler once per plug-in per process, and
    // never when the environment blocks editors or the plug-in has none.
    ScopedEnvVar ci("CI"), headless("PULP_HEADLESS"), test_mode("PULP_TEST_MODE"),
        disabled("PULP_DISABLE_PLUGIN_EDITOR"), prewarm("PULP_EDITOR_PREWARM"),
        display("DISPLAY"), wayland("WAYLAND_DISPLAY");
    ci.unset(); headless.unset(); test_mode.unset(); disabled.unset(); prewarm.unset();
    // On Linux an editor needs a display server; a headless runner has none,
    // which correctly blocks editors (and so their prewarm). Stand one in, as
    // a desktop session would provide.
    display.set(":0");
    format::detail::reset_editor_prewarm_requests_for_tests();
    g_scheduled_scripts.clear();
    format::set_editor_prewarm_scheduler(&record_prewarm);

    PrewarmingProcessor first;
    CHECK(format::request_editor_prewarm(first));
    REQUIRE(g_scheduled_scripts.size() == 1);
    CHECK(g_scheduled_scripts[0].rfind("var __prewarmHook", 0) == 0);

    // A second instance of the same plug-in is not asked again.
    PrewarmingProcessor second;
    CHECK_FALSE(format::request_editor_prewarm(second));
    CHECK(second.prewarm_asks == 0);
    CHECK(g_scheduled_scripts.size() == 1);

    // A plug-in without an editor, and any plug-in under a headless/CI
    // environment or PULP_EDITOR_PREWARM=0, is never asked.
    PrewarmingProcessor no_editor;
    no_editor.bundle_id = "com.acme.no-editor";
    no_editor.editor = false;
    CHECK_FALSE(format::request_editor_prewarm(no_editor));
    CHECK(no_editor.prewarm_asks == 0);
    PrewarmingProcessor in_ci;
    in_ci.bundle_id = "com.acme.in-ci";
    ci.set("1");
    CHECK_FALSE(format::request_editor_prewarm(in_ci));
    ci.unset();
    prewarm.set("0");
    CHECK_FALSE(format::request_editor_prewarm(in_ci));
    prewarm.unset();
#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    // Without a display server no editor can open, so nothing is prewarmed.
    display.unset();
    wayland.unset();
    CHECK_FALSE(format::request_editor_prewarm(in_ci));
    display.set(":0");
#endif
    CHECK(in_ci.prewarm_asks == 0);
    CHECK(g_scheduled_scripts.size() == 1);

    // Restore the view layer's scheduler: the request reaches the background
    // worker, which compiles the declared script into the bytecode cache.
    format::set_editor_prewarm_scheduler(nullptr);
    CHECK_FALSE(format::request_editor_prewarm(in_ci));
    format::detail::reset_editor_prewarm_requests_for_tests();
    view::clear_script_bytecode_cache();
    format::set_editor_prewarm_scheduler(&format::detail::view_editor_prewarm_scheduler);
    PrewarmingProcessor viewed;
    viewed.bundle_id = "com.acme.viewed";
    const auto before = view::scripted_ui_prewarm_stats();
    CHECK(format::request_editor_prewarm(viewed));
    REQUIRE(view::wait_for_scripted_ui_prewarm(std::chrono::seconds(20)));
#if defined(_WIN32)
    // Windows deliberately keeps prewarm off until the plug-in module has an
    // unload-safe lifecycle callback. The editor path remains functional and
    // compiles on first open instead of starting an unload-sensitive worker.
    CHECK(view::scripted_ui_prewarm_stats().scripts_compiled == before.scripts_compiled);
    CHECK_FALSE(view::script_bytecode_cached(
        view::WidgetBridge::loaded_script_source(std::string(viewed.editor_prewarm().scripts[0]))));
#else
    CHECK(view::scripted_ui_prewarm_stats().scripts_compiled == before.scripts_compiled + 1);
    CHECK(view::script_bytecode_cached(
        view::WidgetBridge::loaded_script_source(std::string(viewed.editor_prewarm().scripts[0]))));
#endif
    format::detail::reset_editor_prewarm_requests_for_tests();
    view::clear_script_bytecode_cache();
}

TEST_CASE("Editor close: a processor's session is released before an unattached root is destroyed",
          "[view_bridge][scripted-ui][editor-open][lifetime]") {
    // The processor owns its ScriptedUiSession and drops it in
    // on_view_closed(), which never runs for a view that was opened but not
    // attached (a failed host attach). The bridge destroys that root anyway,
    // so it must retire the session's realm first: otherwise the session
    // outlives the root it borrows and its teardown writes into freed memory
    // (heap-use-after-free in WidgetBridge::quarantine_realm under ASan).
    state::StateStore store;
    DeferredScriptEditorProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);
    p.script_path =
        write_editor_script("pulp-editor-unattached-close", "createLabel('status', 'mounted', '');\n");
    {
        auto options = format::ViewBridge::Options::hosted_editor();
        options.content_first_open = true;
        format::ViewBridge bridge(p, store, options);
        REQUIRE(bridge.open());
        FirstFrameRecordingHost host;
        REQUIRE(bridge.prepare_first_frame(host));
        REQUIRE(p.session->bridge() != nullptr);
        bridge.close();  // never attached: on_view_closed() does not run
        CHECK(p.closed_count == 0);
        // The realm is gone with the root, and the session refuses to remount.
        CHECK(p.session->bridge() == nullptr);
        CHECK_FALSE(p.session->load());
    }
    p.session.reset();  // destroying the inert session touches nothing freed
    std::filesystem::remove_all(p.script_path.parent_path());
}

TEST_CASE("Editor open: hosted editors open content-first unless PULP_EDITOR_OPEN=view-first",
          "[view_bridge][scripted-ui][editor-open][content-first]") {
    const char* saved = std::getenv("PULP_EDITOR_OPEN");
    const std::string saved_value = saved ? saved : "";
    unset_env_var("PULP_EDITOR_OPEN");
    CHECK(format::ViewBridge::Options::hosted_editor().content_first_open);
    CHECK(format::ViewBridge::Options::hosted_editor().defer_document_load);
    set_env_var("PULP_EDITOR_OPEN", "view-first");
    CHECK_FALSE(format::ViewBridge::Options::hosted_editor().content_first_open);
    set_env_var("PULP_EDITOR_OPEN", "content-first");
    CHECK(format::ViewBridge::Options::hosted_editor().content_first_open);
    // Standalone and harness bridges never ask a host to present anything.
    CHECK_FALSE(format::ViewBridge::Options{}.content_first_open);
    if (saved)
        set_env_var("PULP_EDITOR_OPEN", saved_value.c_str());
    else
        unset_env_var("PULP_EDITOR_OPEN");
}

TEST_CASE("Editor open: content-first mounts the document before the host's first frame",
          "[view_bridge][scripted-ui][editor-open][content-first]") {
    state::StateStore store;
    DeferredScriptEditorProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);
    p.script_path =
        write_editor_script("pulp-editor-content-first", "createLabel('status', 'mounted', '');\n");

    auto options = format::ViewBridge::Options::hosted_editor();
    options.content_first_open = true;
    format::ViewBridge bridge(p, store, options);
    REQUIRE(bridge.open());
    // open() itself is still cheap: the host gets its size without the document.
    REQUIRE(p.session->document_load_pending());
    CHECK(p.loaded_callbacks == 0);

    FirstFrameRecordingHost host;
    bool mounted_at_first_frame = false;
    host.on_first_frame = [&] {
        mounted_at_first_frame = !p.session->document_load_pending() &&
                                 p.session->bridge() != nullptr &&
                                 p.session->bridge()->widget("status") != nullptr;
    };
    CHECK(bridge.prepare_first_frame(host));
    CHECK(host.first_frame_requests == 1);
    CHECK(mounted_at_first_frame);
    CHECK(p.loaded_callbacks == 1);
    CHECK(p.last_loaded);
    // Mounted once, on the live realm only, and the idle ticks that follow do
    // not mount it again.
    CHECK(p.session->probe_realm_evaluations() == 0);
    auto pump = format::make_editor_idle_pump(bridge);
    pump();
    pump();
    CHECK(p.loaded_callbacks == 1);

    std::filesystem::remove_all(p.script_path.parent_path());
}

TEST_CASE("Editor open: content-first serves the document's settle rounds before the first frame",
          "[view_bridge][scripted-ui][editor-open][content-first]") {
    state::StateStore store;
    DeferredScriptEditorProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);
    p.enable_runtime_import = true;
    // A document whose last commit lands two frames after the mount, the way
    // a React root finishes in an effect: the load itself drains the first
    // animation frame, which asks the host to settle and schedules the commit
    // on the next one. Only the host's frames can deliver it.
    p.script_path = write_editor_script(
        "pulp-editor-content-first-settle",
        "createLabel('status', 'mounted', '');\n"
        "if (typeof __pulpRuntimeSettle__ !== 'function') createLabel('no-settle-api', '', '');\n"
        "requestAnimationFrame(function () {\n"
        "  if (typeof __pulpRuntimeSettle__ === 'function') __pulpRuntimeSettle__(3);\n"
        "  requestAnimationFrame(function () { createLabel('late', 'settled', ''); });\n"
        "});\n");

    auto options = format::ViewBridge::Options::hosted_editor();
    options.content_first_open = true;
    format::ViewBridge bridge(p, store, options);
    REQUIRE(bridge.open());

    FirstFrameRecordingHost host;
    bool late_at_first_frame = false;
    bool settling_at_first_frame = true;
    host.on_first_frame = [&] {
        auto* wb = p.session->bridge();
        late_at_first_frame = wb != nullptr && wb->widget("late") != nullptr;
        settling_at_first_frame = p.session->settling();
    };
    REQUIRE(bridge.prepare_first_frame(host));
    REQUIRE(p.session->bridge() != nullptr);
    if (p.session->bridge()->widget("no-settle-api") != nullptr)
        SKIP("this build has no runtime-import settle API");
    // The commit queued for the next frame is in the first frame, and nothing
    // was left to settle when the host painted it.
    CHECK(late_at_first_frame);
    CHECK_FALSE(settling_at_first_frame);

    std::filesystem::remove_all(p.script_path.parent_path());
}

namespace {
// The bytes of a trace recorded around @p open, or nullopt when tracing is
// compiled out (the macros are then no-ops and no session starts).
template <typename Open>
std::optional<std::string> trace_bytes_around(const char* file_name, Open&& open) {
    const auto out = std::filesystem::temp_directory_path() / file_name;
    std::error_code ec;
    std::filesystem::remove(out, ec);
    const bool started = pulp::runtime::Tracing::start({}, out.string());
    open();
    const auto stopped = pulp::runtime::Tracing::stop();
    if (!pulp::runtime::kTracingEnabled) {
        REQUIRE_FALSE(started);
        return std::nullopt;
    }
    REQUIRE(started);
    REQUIRE(stopped.ok);
    std::ifstream in(stopped.path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
} // namespace

// A trace comparing editor stacks measures an open from `editor_attach_begin`
// to the host's `editor_first_present`; every attach marks the start, whether
// it opens content-first or view-first.
TEST_CASE("Editor open: attaching marks editor_attach_begin in a trace",
          "[view_bridge][scripted-ui][editor-open][trace]") {
    for (const bool content_first : {true, false}) {
        DYNAMIC_SECTION((content_first ? "content-first" : "view-first")) {
            state::StateStore store;
            DeferredScriptEditorProcessor p;
            p.set_state_store(&store);
            p.define_parameters(store);
            p.script_path = write_editor_script("pulp-editor-attach-trace",
                                                "createLabel('status', 'mounted', '');\n");
            auto options = format::ViewBridge::Options::hosted_editor();
            options.content_first_open = content_first;
            format::ViewBridge bridge(p, store, options);
            REQUIRE(bridge.open());
            FirstFrameRecordingHost host;
            const auto bytes = trace_bytes_around("pulp-editor-attach-begin.pftrace",
                                                  [&] { (void)bridge.prepare_first_frame(host); });
            if (!bytes) {
                SUCCEED("tracing is compiled out: the marks are no-ops");
            } else {
                CHECK(bytes->find("editor_attach_begin") != std::string::npos);
            }
            // Control: the same session with no attach carries no mark.
            const auto idle = trace_bytes_around("pulp-editor-attach-idle.pftrace", [] {
                PULP_TRACE_INSTANT("render", "control_instant");
            });
            if (idle) {
                CHECK(idle->find("control_instant") != std::string::npos);
                CHECK(idle->find("editor_attach_begin") == std::string::npos);
            }
            std::filesystem::remove_all(p.script_path.parent_path());
        }
    }
}

TEST_CASE("Editor open: view-first leaves the document to the idle tick",
          "[view_bridge][scripted-ui][editor-open][content-first]") {
    state::StateStore store;
    DeferredScriptEditorProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);
    p.script_path =
        write_editor_script("pulp-editor-view-first", "createLabel('status', 'mounted', '');\n");

    auto options = format::ViewBridge::Options::hosted_editor();
    options.content_first_open = false;
    format::ViewBridge bridge(p, store, options);
    REQUIRE(bridge.open());
    FirstFrameRecordingHost host;
    // Nothing is mounted or presented out of turn: the display link paints the
    // empty editor first, as before.
    CHECK_FALSE(bridge.prepare_first_frame(host));
    CHECK(host.first_frame_requests == 0);
    CHECK(p.session->document_load_pending());
    CHECK(p.loaded_callbacks == 0);
    // ... and the idle tick still mounts it, on the second tick as before.
    auto pump = format::make_editor_idle_pump(bridge);
    pump();
    pump();
    CHECK(p.loaded_callbacks == 1);

    std::filesystem::remove_all(p.script_path.parent_path());
}

TEST_CASE("Editor open: standalone and harness bridges keep the synchronous load",
          "[view_bridge][scripted-ui][editor-open]") {
    state::StateStore store;
    DeferredScriptEditorProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);
    p.script_path = write_editor_script("pulp-editor-open-sync",
                                        "createLabel('status', 'mounted', '');\n");

    CHECK_FALSE(format::ViewBridge::Options{}.defer_document_load);
    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    CHECK_FALSE(p.session->document_load_pending());
    REQUIRE(p.session->bridge() != nullptr);
    CHECK(p.session->bridge()->widget("status") != nullptr);
    CHECK(p.loaded_callbacks == 1);

    std::filesystem::remove_all(p.script_path.parent_path());
}

TEST_CASE("Editor open: a deferred document that fails reports it from the idle tick",
          "[view_bridge][scripted-ui][editor-open]") {
    state::StateStore store;
    DeferredScriptEditorProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);
    p.script_path = write_editor_script(
        "pulp-editor-open-fail",
        "createLabel('partial', 'half', '');\nthrow new Error('broken');\n");

    format::ViewBridge bridge(p, store, format::ViewBridge::Options::hosted_editor());
    REQUIRE(bridge.open());
    auto* root = bridge.view();
    REQUIRE(root != nullptr);
    const auto children_before = root->child_count();
    auto pump = format::make_editor_idle_pump(bridge);
    pump();
    pump();
    CHECK(p.loaded_callbacks == 1);
    CHECK_FALSE(p.last_loaded);
    CHECK(root->child_count() == children_before);

    std::filesystem::remove_all(p.script_path.parent_path());
}

TEST_CASE("Editor open: a missing script still fails inside open()",
          "[view_bridge][scripted-ui][editor-open]") {
    state::StateStore store;
    DeferredScriptEditorProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);
    p.script_path = std::filesystem::temp_directory_path() / "pulp-no-such-editor.js";

    format::ViewBridge bridge(p, store, format::ViewBridge::Options::hosted_editor());
    // create_view() returns null when load_deferrable() refuses, so open()
    // falls back to the AutoUi editor instead of a blank deferred root.
    REQUIRE(bridge.open());
    CHECK_FALSE(bridge.uses_script_ui());
}

namespace {

// Installs the scripted editor builder the way a UI_SCRIPT target's generated
// source does, and restores the builder slot, the binary-wide editor assets
// and the keyed registry a case changed.
struct EditorAssetsScope {
    format::ScriptedEditorBuilder saved_builder = format::scripted_editor_builder_slot().load();
    EditorAssetsScope() {
        format::install_scripted_editor_builder();
    }
    ~EditorAssetsScope() {
        format::scripted_editor_builder_slot().store(saved_builder);
        format::reset_editor_assets_for_testing();
        format::reset_registry_for_testing();
    }
};

} // namespace

TEST_CASE("ViewBridge builds the scripted editor the plug-in binary registers",
          "[view_bridge][scripted-ui][editor-assets]") {
    EditorAssetsScope scope;
    const std::string script = write_editor_script("pulp-editor-assets-binary",
                                                   "createLabel('status', 'registered', '');\n")
                                   .string();

    state::StateStore store;
    StubProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);

    // Nothing registered: the plug-in's editor is AutoUi.
    {
        format::ViewBridge bridge(p, store);
        REQUIRE(bridge.open());
        CHECK_FALSE(bridge.uses_script_ui());
        CHECK(std::string(format::decide_gpu_host(bridge).mode) == "autoui");
    }

    // The per-target registration source records the UI_SCRIPT path at static
    // init; every adapter's ViewBridge then builds the scripted editor from it.
    format::register_editor_assets({script.c_str(), nullptr, nullptr});
    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    CHECK(bridge.uses_script_ui());
    REQUIRE(bridge.scripted_ui() != nullptr);
    const auto decision = format::decide_gpu_host(bridge);
    CHECK(std::string(decision.mode) == "scripted");
    CHECK(decision.wants_gpu);
}

TEST_CASE("A declared script without the scripted editor builder opens AutoUi and says why",
          "[view_bridge][scripted-ui][editor-assets]") {
    EditorAssetsScope scope;
    const std::string script = write_editor_script("pulp-editor-assets-no-builder",
                                                   "createLabel('status', 'unreachable', '');\n")
                                   .string();
    format::register_editor_assets({script.c_str(), nullptr, nullptr});

    state::StateStore store;
    StubProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);

    // Control: with the builder installed, the same declaration is scripted.
    {
        format::ViewBridge bridge(p, store);
        REQUIRE(bridge.open());
        CHECK(bridge.uses_script_ui());
    }

    // A binary that never calls install_scripted_editor_builder() does not
    // link the script runtime, so it cannot build the session.
    format::scripted_editor_builder_slot().store(nullptr);
    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    CHECK_FALSE(bridge.uses_script_ui());
    CHECK(bridge.scripted_ui() == nullptr);
    CHECK(std::string(format::decide_gpu_host(bridge).mode) == "autoui");
    CHECK(bridge.last_error().find("install_scripted_editor_builder") != std::string::npos);
}

TEST_CASE("A bundle entry's editor assets apply to its own plug-in only",
          "[view_bridge][scripted-ui][editor-assets]") {
    EditorAssetsScope scope;
    const std::string script =
        write_editor_script("pulp-editor-assets-keyed", "createLabel('status', 'keyed', '');\n")
            .string();
    format::register_plugin(format::PluginRegistration{
        .id = "com.acme.stub",
        .factory = nullptr,
        .ui_script = script.c_str(),
    });

    CHECK(std::string(format::editor_assets_for("com.acme.stub").script_path) == script);
    CHECK(format::editor_assets_for("com.acme.other").script_path == nullptr);

    state::StateStore store;
    StubProcessor stub; // bundle id com.acme.stub
    stub.set_state_store(&store);
    stub.define_parameters(store);
    format::ViewBridge keyed(stub, store);
    REQUIRE(keyed.open());
    CHECK(keyed.uses_script_ui());

    // A keyed entry that declares nothing falls back to the binary-wide record.
    format::register_plugin(format::PluginRegistration{.id = "com.acme.bare", .factory = nullptr});
    format::register_editor_assets({script.c_str(), nullptr, nullptr});
    CHECK(std::string(format::editor_assets_for("com.acme.bare").script_path) == script);
}

TEST_CASE("Processor scripted UI accessors default to null", "[view_bridge][scripted-ui]") {
    StubProcessor p;
    REQUIRE(p.active_scripted_ui() == nullptr);

    const auto& const_processor = p;
    REQUIRE(const_processor.active_scripted_ui() == nullptr);
}

TEST_CASE("ViewBridge primary helpers are idempotent and role-aware",
          "[view_bridge][issue-493]") {
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    auto custom = std::make_unique<view::View>();
    auto* raw = custom.get();
    p.custom_view = std::move(custom);

    format::ViewBridge::Options options;
    options.role = format::ViewRole::Inspector;
    format::ViewBridge bridge(p, store, options);

    REQUIRE(bridge.role() == format::ViewRole::Inspector);
    REQUIRE(bridge.view_at(0) == nullptr);
    REQUIRE(bridge.role_at(0) == format::ViewRole::Editor);

    REQUIRE(bridge.open());
    REQUIRE(bridge.view() == raw);
    REQUIRE(bridge.view_count() == 1);
    REQUIRE(bridge.role_at(0) == format::ViewRole::Inspector);
    REQUIRE(bridge.view_at(1) == nullptr);
    REQUIRE(bridge.role_at(1) == format::ViewRole::Editor);

    p.custom_view = std::make_unique<view::View>();
    REQUIRE(bridge.open());
    REQUIRE(bridge.view() == raw);
    REQUIRE(p.custom_view != nullptr);

    auto released = bridge.release_view();
    REQUIRE(released.get() == raw);
    REQUIRE(bridge.view() == raw);
    REQUIRE(bridge.view_count() == 1);

    auto second_release = bridge.release_view();
    REQUIRE(second_release == nullptr);

    bridge.close();
    REQUIRE_FALSE(bridge.is_open());
    REQUIRE(bridge.view_count() == 0);
    REQUIRE(p.closed_count == 0);
}

TEST_CASE("ViewBridge supports secondary views", "[view_bridge]") {
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    bridge.notify_attached();
    REQUIRE(bridge.view_count() == 1);

    auto inspector = std::make_unique<view::View>();
    auto* insp = bridge.attach_secondary_view(std::move(inspector), format::ViewRole::Inspector);
    REQUIRE(insp != nullptr);
    REQUIRE(bridge.view_count() == 2);
    REQUIRE(bridge.view_at(0) == bridge.view());
    REQUIRE(bridge.view_at(1) == insp);
    REQUIRE(bridge.role_at(1) == format::ViewRole::Inspector);

    REQUIRE(bridge.detach_secondary_view(insp));
    REQUIRE(bridge.view_count() == 1);
    REQUIRE_FALSE(bridge.detach_secondary_view(insp));
}

TEST_CASE("ViewBridge secondary helpers handle nulls, bounds, and close cleanup",
          "[view_bridge][issue-493]") {
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.attach_secondary_view(nullptr, format::ViewRole::Inspector) == nullptr);
    REQUIRE(bridge.view_count() == 0);

    REQUIRE(bridge.open());
    auto* primary = bridge.view();

    auto secondary = std::make_unique<view::View>();
    auto* secondary_raw = secondary.get();
    auto* attached = bridge.attach_secondary_view(std::move(secondary), format::ViewRole::Inspector);
    REQUIRE(attached == secondary_raw);
    REQUIRE(bridge.view_count() == 2);
    REQUIRE(bridge.view_at(0) == primary);
    REQUIRE(bridge.view_at(1) == secondary_raw);
    REQUIRE(bridge.role_at(1) == format::ViewRole::Inspector);
    REQUIRE(bridge.view_at(2) == nullptr);
    REQUIRE(bridge.role_at(2) == format::ViewRole::Editor);
    REQUIRE_FALSE(bridge.detach_secondary_view(nullptr));

    bridge.close();
    REQUIRE_FALSE(bridge.is_open());
    REQUIRE(bridge.view_count() == 0);
    REQUIRE(bridge.view_at(0) == nullptr);
    REQUIRE(bridge.role_at(0) == format::ViewRole::Editor);
    REQUIRE_FALSE(bridge.detach_secondary_view(secondary_raw));
}

TEST_CASE("ViewBridge defers on_view_opened until notify_attached", "[view_bridge]") {
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    // open() must NOT fire on_view_opened — only notify_attached() does.
    REQUIRE(p.opened_count == 0);

    // Resize before attach is a no-op for lifecycle (no on_view_resized dispatched).
    bridge.resize(500, 300);
    REQUIRE(p.resize_count == 0);

    bridge.notify_attached();
    REQUIRE(p.opened_count == 1);

    // Second notify_attached is idempotent.
    bridge.notify_attached();
    REQUIRE(p.opened_count == 1);

    bridge.resize(600, 400);
    REQUIRE(p.resize_count == 1);

    bridge.close();
    REQUIRE(p.closed_count == 1);
}

TEST_CASE("ViewBridge stores detached resize state and resets on reopen",
          "[view_bridge]") {
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.width() == 480);
    REQUIRE(bridge.height() == 320);

    bridge.resize(700, 500);
    REQUIRE(bridge.width() == 700);
    REQUIRE(bridge.height() == 500);
    REQUIRE(p.resize_count == 0);

    REQUIRE(bridge.open());
    REQUIRE(bridge.width() == 480);
    REQUIRE(bridge.height() == 320);

    bridge.resize(900, 600);
    REQUIRE(bridge.width() == 900);
    REQUIRE(bridge.height() == 600);
    REQUIRE(p.resize_count == 0);

    bridge.notify_attached();
    bridge.resize(1024, 768);
    REQUIRE(p.resize_count == 1);
    REQUIRE(p.last_w == 1024);
    REQUIRE(p.last_h == 768);

    bridge.close();
    REQUIRE(bridge.width() == 1024);
    REQUIRE(bridge.height() == 768);

    REQUIRE(bridge.open());
    REQUIRE(bridge.width() == 480);
    REQUIRE(bridge.height() == 320);
}

TEST_CASE("ViewBridge close without attach does not fire on_view_closed", "[view_bridge]") {
    // Simulates: adapter called open(), then host attach failed, so
    // notify_attached() was never invoked. close() must NOT fire
    // on_view_closed because on_view_opened never fired — keeps
    // open/close dispatch balanced.
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    REQUIRE(p.opened_count == 0);

    bridge.close();
    REQUIRE(p.closed_count == 0);
}

// Simulates each format adapter's call sequence against ViewBridge and
// asserts the same on_view_opened → on_view_resized* → on_view_closed
// ordering fires regardless of which adapter-specific flow is used.
// These are unit-level cross-format invariants; the real cross-host
// harness (loading .vst3/.clap/.component bundles) is a separate track
// documented in the planning next-features file.
TEST_CASE("ViewBridge cross-format lifecycle invariants", "[view_bridge][cross_format]") {
    auto run_scenario = [](std::function<void(format::ViewBridge&, StubProcessor&)> adapter_flow,
                           int expected_opened, int expected_closed, int expected_resized) {
        StubProcessor p;
        state::StateStore store;
        p.set_state_store(&store);
        p.define_parameters(store);
        format::ViewBridge bridge(p, store);
        adapter_flow(bridge, p);
        REQUIRE(p.opened_count == expected_opened);
        REQUIRE(p.closed_count == expected_closed);
        REQUIRE(p.resize_count == expected_resized);
    };

    SECTION("VST3-style: attached → resize → removed") {
        run_scenario([](format::ViewBridge& b, StubProcessor&) {
            REQUIRE(b.open());
            b.notify_attached();     // CPluginView::attached success
            b.resize(700, 500);      // CPluginView::onSize
            b.close();               // CPluginView::removed
        }, 1, 1, 1);
    }

    SECTION("CLAP-style: gui_create → gui_set_parent → gui_set_size → gui_destroy") {
        run_scenario([](format::ViewBridge& b, StubProcessor&) {
            REQUIRE(b.open());       // gui_create
            b.notify_attached();     // gui_set_parent succeeded on supported API
            b.resize(1000, 600);     // gui_set_size
            b.close();               // gui_destroy
        }, 1, 1, 1);
    }

    SECTION("AU v2-style: uiViewForAudioUnit → dealloc") {
        run_scenario([](format::ViewBridge& b, StubProcessor&) {
            REQUIRE(b.open());
            b.notify_attached();     // PluginViewHost attached to NSView
            b.close();               // owner dealloc
        }, 1, 1, 0);
    }

    SECTION("AU v3-style: viewDidLoad → viewDidLayoutSubviews → dealloc") {
        run_scenario([](format::ViewBridge& b, StubProcessor&) {
            REQUIRE(b.open());
            b.notify_attached();     // PluginViewHost::attach_to_parent in viewDidLoad
            b.resize(500, 375);      // viewDidLayoutSubviews
            b.resize(600, 450);
            b.close();               // dealloc
        }, 1, 1, 2);
    }

    SECTION("Standalone-style: open → release_view → notify_attached → close") {
        StubProcessor p;
        state::StateStore store;
        p.set_state_store(&store);
        p.define_parameters(store);
        format::ViewBridge bridge(p, store);

        REQUIRE(bridge.open());
        auto released = bridge.release_view();
        REQUIRE(released != nullptr);
        REQUIRE(bridge.view() == released.get());   // raw ptr retained
        bridge.notify_attached();
        bridge.resize(820, 640);
        REQUIRE(p.resize_count == 1);
        bridge.close();
        REQUIRE(p.opened_count == 1);
        REQUIRE(p.closed_count == 1);
        // Caller still owns `released` here; bridge no longer touches it.
    }

    SECTION("Failed-attach: open → close (no on_view_opened)") {
        run_scenario([](format::ViewBridge& b, StubProcessor&) {
            REQUIRE(b.open());
            // Adapter's attach_to_parent / CPluginView::attached returned failure
            // — notify_attached was never called.
            b.close();
        }, 0, 0, 0);
    }
}

TEST_CASE("ViewBridge destructor closes view", "[view_bridge]") {
    StubProcessor p;
    state::StateStore store;
    p.set_state_store(&store);
    p.define_parameters(store);

    {
        format::ViewBridge bridge(p, store);
        REQUIRE(bridge.open());
        bridge.notify_attached();
        REQUIRE(p.opened_count == 1);
    }
    REQUIRE(p.closed_count == 1);
}

TEST_CASE("ViewBridge idle pump reconciles bound widgets after state restore",
          "[view_bridge][state-restore][repaint]") {
    StubProcessor processor;
    state::StateStore store;
    processor.set_state_store(&store);
    processor.define_parameters(store);
    auto controls = std::make_unique<BoundControlsView>(store);
    auto* knob = controls->knob_;
    auto* fader = controls->fader_;
    processor.custom_view = std::move(controls);

    format::ViewBridge bridge(processor, store);
    REQUIRE(bridge.open());
    bridge.notify_attached();
    CountingWindowHost host;
    bridge.view()->set_window_host(&host);

    store.set_value(1, -12.0f);
    const auto preset =
        format::plugin_state_io::serialize(store, processor);
    store.set_value(1, 6.0f);
    REQUIRE(knob->value() == Catch::Approx(store.get_normalized(1)));
    REQUIRE(fader->value() == Catch::Approx(store.get_normalized(1)));
    const auto revision = store.state_restore_revision();
    host.repaint_count = 0;

    REQUIRE(format::plugin_state_io::deserialize(
        preset, store, processor));
    REQUIRE(store.state_restore_revision() == revision + 1);
    REQUIRE(host.repaint_count == 0);
    REQUIRE(knob->value() != Catch::Approx(store.get_normalized(1)));
    REQUIRE(fader->value() != Catch::Approx(store.get_normalized(1)));

    int audio_callbacks = 0;
    auto audio_listener = store.add_audio_listener(
        [&audio_callbacks](state::ParamID, float) { ++audio_callbacks; });

    state::ListenerToken removed_listener;
    int removed_callbacks = 0;
    auto removing_listener = store.add_listener(
        [&removed_listener](state::ParamID, float) {
            removed_listener.reset();
        },
        state::ListenerThread::Main,
        state::ListenerRestoreBehavior::Reconcile);
    removed_listener = store.add_listener(
        [&removed_callbacks](state::ParamID, float) { ++removed_callbacks; },
        state::ListenerThread::Main,
        state::ListenerRestoreBehavior::Reconcile);

    auto pump = format::make_editor_idle_pump(bridge);
    pump();
    REQUIRE(host.repaint_count > 0);
    REQUIRE(knob->value() == Catch::Approx(store.get_normalized(1)));
    REQUIRE(fader->value() == Catch::Approx(store.get_normalized(1)));
    REQUIRE(audio_callbacks == 0);
    REQUIRE(removed_callbacks == 0);
    const auto repaint_count = host.repaint_count;
    pump();
    REQUIRE(host.repaint_count == repaint_count);
}

TEST_CASE("shared StateStore reconciles one restore once across ViewBridges",
          "[view_bridge][state-restore][multi-view]") {
    MultiBoundProcessor processor;
    state::StateStore store;
    processor.set_state_store(&store);
    processor.define_parameters(store);

    format::ViewBridge first(processor, store);
    format::ViewBridge second(processor, store);
    REQUIRE(first.open());
    REQUIRE(second.open());
    REQUIRE(processor.views.size() == 2);

    CountingWindowHost first_host;
    CountingWindowHost second_host;
    first.view()->set_window_host(&first_host);
    second.view()->set_window_host(&second_host);

    store.set_value(1, -18.0f);
    const auto preset = store.serialize();
    store.set_value(1, 6.0f);

    int restore_callbacks = 0;
    const auto restore_probe = store.add_listener(
        [&restore_callbacks](state::ParamID, float) {
            ++restore_callbacks;
        },
        state::ListenerThread::Main,
        state::ListenerRestoreBehavior::Reconcile);
    int ordinary_callbacks = 0;
    const auto ordinary_probe = store.add_listener(
        [&ordinary_callbacks](state::ParamID, float) {
            ++ordinary_callbacks;
        },
        state::ListenerThread::Main);

    first_host.repaint_count = 0;
    second_host.repaint_count = 0;
    REQUIRE(store.deserialize(preset));
    auto first_pump = format::make_editor_idle_pump(first);
    auto second_pump = format::make_editor_idle_pump(second);
    first_pump();

    REQUIRE(restore_callbacks == 1);
    REQUIRE(ordinary_callbacks == 0);
    for (const auto* controls : processor.views) {
        REQUIRE(controls->knob_->value()
                == Catch::Approx(store.get_normalized(1)));
        REQUIRE(controls->fader_->value()
                == Catch::Approx(store.get_normalized(1)));
    }
    REQUIRE(first_host.repaint_count > 0);
    REQUIRE(second_host.repaint_count > 0);

    const auto second_repaints_before_own_pump = second_host.repaint_count;
    second_pump();
    REQUIRE(restore_callbacks == 1);
    REQUIRE(ordinary_callbacks == 0);
    REQUIRE(second_host.repaint_count > second_repaints_before_own_pump);
}

TEST_CASE("ViewBridge tolerates the host freeing the Processor before the bridge",
          "[view_bridge][crash][lifecycle]") {
    // AU gives the audio unit (the Processor) and the view controller (which
    // owns this bridge) independent, host-ordered lifetimes. Ableton Live 12
    // freed the Processor while the editor bridge was still alive and its
    // display-link idle pump was firing -> EXC_BAD_ACCESS inside the pump. Every
    // processor_ dereference reachable from the pump or teardown must become a
    // no-op once the adapter reports the Processor gone. Under a sanitizer build
    // this is a heap-use-after-free if any deref is left unguarded -- which is
    // how this class of bug is caught, and why the earlier idle-pump test (which
    // only freed the BRIDGE) missed it.
    state::StateStore store;
    auto proc = std::make_unique<StubProcessor>();
    proc->set_state_store(&store);
    proc->define_parameters(store);

    format::ViewBridge bridge(*proc, store);
    REQUIRE(bridge.open());
    bridge.notify_attached();  // editor open + attached, as in a host

    auto pump = format::make_editor_idle_pump(bridge);

    // The adapter's contract: signal death BEFORE freeing the Processor.
    bridge.notify_processor_destroyed();
    proc.reset();  // Processor gone; bridge + store still alive

    // A display-link idle tick fires after the Processor is gone. Every path the
    // pump touches -- poll_editor_reload, scripted_ui -- must be a no-op.
    pump();
    REQUIRE_FALSE(bridge.poll_editor_reload());
    REQUIRE(bridge.scripted_ui() == nullptr);
    // ~ViewBridge runs at scope exit: close() must not call on_view_closed on the
    // freed Processor either.
}

// item 1.3: in-DAW editors enable scripted-UI hot reload only when the developer
// opts in via PULP_DEV_HOT_RELOAD; default (unset) is OFF so a shipping plugin
// never watches + reloads from disk inside a host.
TEST_CASE("dev_editor_hot_reload_enabled honors PULP_DEV_HOT_RELOAD", "[format][view-bridge][issue-1-3]") {
    ScopedEnvVar hot_reload("PULP_DEV_HOT_RELOAD");
    struct Reset {
        ~Reset() {
            format::reset_editor_assets_for_testing();
        }
    } reset;

    // A release build of the plug-in registers no variable, so none is read.
    format::reset_editor_assets_for_testing();
    hot_reload.set("1");
    CHECK_FALSE(format::dev_editor_hot_reload_enabled());

    format::register_dev_hot_reload_env("PULP_DEV_HOT_RELOAD");
    hot_reload.unset();
    CHECK_FALSE(format::dev_editor_hot_reload_enabled());     // default OFF

    for (const char* on : {"1", "true", "yes", "T", "Y"}) {
        hot_reload.set(on);
        CHECK(format::dev_editor_hot_reload_enabled());
    }
    for (const char* off : {"0", "false", "no", ""}) {
        hot_reload.set(off);
        CHECK_FALSE(format::dev_editor_hot_reload_enabled());
    }
}

// Every host-embedded editor derives its Options from this one factory, so the
// developer opt-in reaches all of them and a new option lands in one place.
TEST_CASE("ViewBridge::Options::hosted_editor tracks the developer opt-in",
          "[format][view-bridge][hot-reload]") {
    ScopedEnvVar hot_reload("PULP_DEV_HOT_RELOAD");
    format::register_dev_hot_reload_env("PULP_DEV_HOT_RELOAD");
    struct Reset {
        ~Reset() {
            format::reset_editor_assets_for_testing();
        }
    } reset;

    hot_reload.unset();
    CHECK_FALSE(format::ViewBridge::Options::hosted_editor().enable_hot_reload);

    hot_reload.set("1");
    CHECK(format::ViewBridge::Options::hosted_editor().enable_hot_reload);

    // The role is what makes this the *primary editor* factory; an auxiliary
    // panel must not silently pick it up.
    CHECK(format::ViewBridge::Options::hosted_editor().role == format::ViewRole::Editor);
}

// Structural guard. VST3 and CLAP shipped without scripted-UI hot reload because
// they built their ViewBridge from the no-Options constructor, so a sweep over
// call sites that named `enable_hot_reload` never reached them. Grepping for a
// field name cannot find a call site that omits it — so assert the positive
// instead: every format adapter that embeds an editor in a host constructs its
// bridge from Options::hosted_editor().
//
// The standalone host is the one deliberate exception: it forces hot reload on
// unconditionally because it is itself the dev tool.
TEST_CASE("every hosted format adapter builds its editor from hosted_editor()",
          "[format][view-bridge][hot-reload]") {
    namespace fs = std::filesystem;
    const fs::path repo_root{PULP_REPO_ROOT};

    struct AdapterSource {
        const char* path;
        const char* why;
    };
    // Each of these constructs a ViewBridge for an editor embedded in a host.
    // Adding a new format adapter with an editor means adding it here.
    const AdapterSource hosted[] = {
        {"core/format/src/clap_adapter.cpp", "CLAP gui_create"},
        {"core/format/src/vst3_plug_view.cpp", "VST3 IPlugView"},
        {"core/format/src/au_view_controller_mac.mm", "AU v3 macOS"},
        {"integrations/legacy-platform-hosts/ios/src/au_view_controller_ios.mm", "AU v3 iOS"},
        {"core/format/src/au_v2_cocoa_view.mm", "AU v2 Cocoa"},
        {"core/format/src/aax_effect_gui.cpp", "AAX effect GUI"},
    };

    for (const auto& adapter : hosted) {
        const auto path = repo_root / adapter.path;
        INFO("hosted adapter: " << adapter.why << " (" << adapter.path << ")");
        REQUIRE(fs::exists(path));

        std::ifstream in(path);
        REQUIRE(in.good());
        const std::string source{std::istreambuf_iterator<char>(in),
                                 std::istreambuf_iterator<char>()};

        // Positive: it uses the shared factory.
        INFO("does not construct its ViewBridge from Options::hosted_editor()");
        CHECK(source.find("Options::hosted_editor()") != std::string::npos);

        // Negative: it does not hand-assemble the flag, which is how the two
        // adapters drifted in the first place.
        INFO("hand-assembles enable_hot_reload instead of using the factory");
        CHECK(source.find("enable_hot_reload") == std::string::npos);
    }

    // Negative control: prove the scan can actually observe the thing it
    // asserts. The standalone view layer genuinely does hand-assemble the flag, so a
    // scan that reports "clean" for it is a scan that is not reading anything.
    const auto standalone = repo_root / "core/format/src/standalone_view_layer.cpp";
    REQUIRE(fs::exists(standalone));
    std::ifstream standalone_in(standalone);
    REQUIRE(standalone_in.good());
    const std::string standalone_source{std::istreambuf_iterator<char>(standalone_in),
                                        std::istreambuf_iterator<char>()};
    INFO("standalone no longer hand-assembles Options — the scan above proves nothing");
    CHECK(standalone_source.find("enable_hot_reload") != std::string::npos);
}

// ── Live editor reload (live-swap 1.9) ───────────────────────────────────────
// A processor whose editor rebuilds in place when its logic hot-swaps: it
// reports supports_editor_reload() and bumps editor_reload_generation(), and its
// create_view() returns different content per "variant". The ViewBridge must
// rebuild the OPEN editor into the SAME root View object (the host holds it by
// reference) when poll_editor_reload() sees the generation change.
namespace {
class ReloadingStubProcessor : public StubProcessor {
public:
    std::uint64_t gen = 0;
    int variant = 0;  // 0 = A (blue/"A"), 1 = B (red/"B")

    bool supports_editor_reload() const override { return true; }
    std::uint64_t editor_reload_generation() const override { return gen; }

    std::unique_ptr<view::View> create_view() override {
        auto root = std::make_unique<view::View>();
        if (variant == 0) {
            root->set_background_color(canvas::Color::rgba8(0, 0, 255, 255));  // blue
            root->add_child(std::make_unique<view::Label>("A"));
        } else {
            root->set_background_color(canvas::Color::rgba8(255, 0, 0, 255));  // red
            root->add_child(std::make_unique<view::Label>("B"));
        }
        return root;
    }

    // Simulate a hot-swap: new logic content + a bumped generation.
    void hot_swap_to(int v) { variant = v; ++gen; }
};

class LegacyReloadingScriptedProcessor final : public ScriptedCustomViewProcessor {
public:
    std::uint64_t generation = 0;
    int create_count = 0;

    bool supports_editor_reload() const override { return true; }
    std::uint64_t editor_reload_generation() const override { return generation; }
    std::unique_ptr<view::View> create_view() override {
        ++create_count;
        return ScriptedCustomViewProcessor::create_view();
    }
    void on_view_closed(view::View&) override { scripted_session.reset(); }
};

class ReloadingScriptedProcessor final : public StubProcessor {
public:
    explicit ReloadingScriptedProcessor(std::filesystem::path script_path)
        : script_path(std::move(script_path)) {}

    std::uint64_t generation = 0;
    int create_count = 0;
    bool allow_in_place_reload = false;
    std::filesystem::path script_path;
    std::unique_ptr<view::ScriptedUiSession> session;

    bool supports_editor_reload() const override { return true; }
    std::uint64_t editor_reload_generation() const override { return generation; }
    bool supports_in_place_scripted_ui_reload() const override { return true; }
    bool reload_active_scripted_ui_in_place(std::string* error) override {
        return allow_in_place_reload && session != nullptr && session->reload(error);
    }
    view::ScriptedUiSession* active_scripted_ui() override { return session.get(); }
    const view::ScriptedUiSession* active_scripted_ui() const override {
        return session.get();
    }
    std::unique_ptr<view::View> create_view() override {
        ++create_count;
        auto root = std::make_unique<view::View>();
        session = std::make_unique<view::ScriptedUiSession>(
            *root, state(), view::ScriptedUiOptions{.script_path = script_path});
        std::string error;
        if (!session->load(&error)) return nullptr;
        return root;
    }
    void on_view_closed(view::View&) override { session.reset(); }
};
}  // namespace

TEST_CASE("ViewBridge rebuilds the open editor in place on reload", "[view_bridge][reload][issue-1_9]") {
    state::StateStore store;
    ReloadingStubProcessor proc;
    proc.define_parameters(store);

    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());

    view::View* root = bridge.view();  // the stable root the host references
    REQUIRE(root != nullptr);
    REQUIRE(root->child_count() == 1);
    REQUIRE(root->has_background_color());
    const auto bg_a = root->background_color();
    auto* label_a = dynamic_cast<view::Label*>(root->child_at(0));
    REQUIRE(label_a != nullptr);
    REQUIRE(label_a->text() == "A");

    // No reload yet → poll is a no-op and the view is untouched.
    REQUIRE_FALSE(bridge.poll_editor_reload());
    REQUIRE(bridge.view() == root);
    REQUIRE(dynamic_cast<view::Label*>(root->child_at(0))->text() == "A");

    // Hot-swap the logic (new create_view content + bumped generation).
    proc.hot_swap_to(1);
    REQUIRE(bridge.poll_editor_reload());  // a rebuild happened

    // SAME root object (the host's View& stays valid) but NEW content.
    REQUIRE(bridge.view() == root);
    REQUIRE(root->child_count() == 1);
    auto* label_b = dynamic_cast<view::Label*>(root->child_at(0));
    REQUIRE(label_b != nullptr);
    REQUIRE(label_b->text() == "B");
    const auto bg_b = root->background_color();
    REQUIRE((bg_b.r != bg_a.r || bg_b.b != bg_a.b));  // background changed (blue → red)

    // Idempotent: a second poll with no further generation change is a no-op.
    REQUIRE_FALSE(bridge.poll_editor_reload());
    REQUIRE(dynamic_cast<view::Label*>(root->child_at(0))->text() == "B");
}

TEST_CASE("ViewBridge reloads processor-owned scripted sessions in place",
          "[view_bridge][reload][scripted-ui]") {
    const auto temp_dir = pulp::test::make_unique_temp_dir("pulp-view-bridge-scripted-reload");
    struct TempDirCleanup {
        std::filesystem::path path;
        ~TempDirCleanup() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } cleanup{temp_dir};
    REQUIRE(std::filesystem::is_directory(temp_dir));
    const auto script_path = temp_dir / "ui.js";
    {
        std::ofstream script(script_path);
        script << R"(createLabel("reload-label", "before", "root");)";
        REQUIRE(script.good());
    }

    state::StateStore store;
    ReloadingScriptedProcessor proc(script_path);
    proc.set_state_store(&store);
    proc.define_parameters(store);
    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());
    bridge.notify_attached();
    auto* stable_root = bridge.view();
    auto* stable_session = proc.session.get();
    REQUIRE(stable_root != nullptr);
    REQUIRE(stable_session != nullptr);
    REQUIRE(proc.create_count == 1);
    REQUIRE(stable_root->child_count() == 1);
    REQUIRE(dynamic_cast<view::Label*>(stable_root->child_at(0))->text()
            == "before");

    {
        std::ofstream script(script_path, std::ios::trunc);
        script << R"(createLabel("reload-label", "after", "root");)";
        REQUIRE(script.good());
    }
    ++proc.generation;
    REQUIRE_FALSE(bridge.poll_editor_reload());
    REQUIRE(proc.create_count == 1);
    REQUIRE(proc.session.get() == stable_session);
    proc.allow_in_place_reload = true;
    REQUIRE(bridge.poll_editor_reload());
    REQUIRE(proc.create_count == 1);
    REQUIRE(bridge.view() == stable_root);
    REQUIRE(proc.session.get() == stable_session);
    REQUIRE(proc.active_scripted_ui() == bridge.scripted_ui());
    REQUIRE(stable_root->child_count() == 1);
    REQUIRE(dynamic_cast<view::Label*>(stable_root->child_at(0))->text()
            == "after");
    bridge.close();
    REQUIRE(proc.session == nullptr);
}

TEST_CASE("ViewBridge keeps legacy scripted processors on create-view reload",
          "[view_bridge][reload][scripted-ui]") {
    state::StateStore store;
    LegacyReloadingScriptedProcessor proc;
    proc.set_state_store(&store);
    proc.define_parameters(store);
    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());
    bridge.notify_attached();
    auto* stable_root = bridge.view();
    REQUIRE(stable_root != nullptr);
    REQUIRE(proc.create_count == 1);

    ++proc.generation;
    REQUIRE(bridge.poll_editor_reload());
    REQUIRE(bridge.view() == stable_root);
    REQUIRE(proc.create_count == 2);
    bridge.close();
    REQUIRE(proc.scripted_session == nullptr);
}

TEST_CASE("ViewBridge editor reload is inert for a normal processor", "[view_bridge][reload][issue-1_9]") {
    state::StateStore store;
    StubProcessor proc;  // supports_editor_reload() == false by default
    proc.define_parameters(store);
    proc.custom_view = std::make_unique<view::View>();

    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());
    // A non-reloadable processor never rebuilds — poll is always false, no wrapper.
    REQUIRE_FALSE(bridge.poll_editor_reload());
    REQUIRE_FALSE(bridge.poll_editor_reload());
}

TEST_CASE("processor value-channel access fails closed after owner destruction",
          "[view_bridge][value-channel][owner-lifetime][lifecycle]") {
    runtime::AliveToken owner_alive;
    view::ValueChannelAccess access;
    int processor_visits = 0;

    struct ChannelProcessor final : StubProcessor {
        explicit ChannelProcessor(int& visits) : visits_(visits) {
            channels_.declare_meter("level");
        }
        void visit_value_channels(
            const std::function<void(view::ValueChannelSet*)>& visitor) override {
            ++visits_;
            visitor(&channels_);
        }
        int& visits_;
        view::ValueChannelSet channels_;
    };

    {
        ChannelProcessor processor(processor_visits);
        access = format::processor_value_channel_access(
            processor, owner_alive.capture());
        bool saw_channels = false;
        access([&](view::ValueChannelSet* channels) {
            saw_channels = channels != nullptr;
        });
        CHECK(saw_channels);
        CHECK(processor_visits == 1);

        // The owner contract retires the token before releasing Processor.
        owner_alive.retire();
    }

    bool saw_channels_after_destruction = true;
    access([&](view::ValueChannelSet* channels) {
        saw_channels_after_destruction = channels != nullptr;
    });
    CHECK_FALSE(saw_channels_after_destruction);
    CHECK(processor_visits == 1);
}

// Regression: the GPU display-link scripted-idle pump is dispatched to the main
// queue and can run AFTER its ViewBridge is destroyed — a host reloading the
// embedded view replaces the bridge while the host still holds the pump, and
// CVDisplayLinkStop does not join an in-flight callback. Before the bridge
// liveness token, the pump dereferenced the freed bridge (store()/scripted_ui())
// → EXC_BAD_ACCESS crash embedding the AU in Ableton Live. The pump must now
// read the token and no-op once the bridge is gone.
TEST_CASE("editor idle pump no-ops after its bridge is destroyed (no UAF)",
          "[view_bridge][idle-pump][crash]") {
    StubProcessor p;
    state::StateStore store;
    auto bridge = std::make_unique<format::ViewBridge>(p, store);
    auto pump = format::make_editor_idle_pump(*bridge);
    pump();                 // bridge alive: safe
    bridge.reset();         // destroy the bridge out from under the pump
    pump();                 // must NOT touch the freed bridge — token is false
    SUCCEED("idle pump no-oped after the bridge was destroyed");
}

// The AU/VST3/CLAP instance owns both Processor and StateStore, while a host may
// retain its editor after destroying that instance. The bridge itself is still
// alive in this ordering, so its bridge-lifetime token cannot protect the store.
// The adapter-owned token must fail closed before either referenced object dies.
TEST_CASE("editor idle pump no-ops after its processor owner is destroyed",
          "[view_bridge][idle-pump][crash][owner-lifetime][lifecycle]") {
    struct Owner {
        state::StateStore store;
        StubProcessor processor;
        runtime::AliveToken alive;  // destroyed first; declared last
    };

    auto owner = std::make_unique<Owner>();
    auto bridge = std::make_unique<format::ViewBridge>(
        owner->processor, owner->store, owner->alive.capture());
    auto pump = format::make_editor_idle_pump(*bridge);

    pump();
    owner.reset();  // Processor + StateStore are now dangling bridge references.
    pump();         // must reject the entire owner-facing tick before either use
    REQUIRE_FALSE(bridge->owner_is_alive());
    REQUIRE_FALSE(bridge->open());
    bridge.reset(); // teardown must also avoid Processor lifecycle callbacks
}

// Hosts are allowed to release the format instance, editor, native host, and
// queued idle callback in different orders. Exercise every independently-owned
// participant instead of pinning only the owner-first ordering that originally
// crashed Ableton. The explicit retire() mirrors the format adapters' teardown
// contract: no referenced Processor/StateStore object may die while the shared
// owner token still reports live.
TEST_CASE("scripted editor teardown-order matrix rejects every stale callback",
          "[view_bridge][idle-pump][crash][owner-lifetime][lifecycle][matrix]") {
    struct Fixture {
        runtime::AliveToken owner_alive;
        std::unique_ptr<StubProcessor> processor = std::make_unique<StubProcessor>();
        std::unique_ptr<state::StateStore> store =
            std::make_unique<state::StateStore>();
        std::unique_ptr<format::ViewBridge> bridge =
            std::make_unique<format::ViewBridge>(
                *processor, *store, owner_alive.capture());
        std::function<void()> pump = format::make_editor_idle_pump(*bridge);

        void retire_owner() { owner_alive.retire(); }
    };

    SECTION("processor first") {
        Fixture f;
        f.pump();
        f.retire_owner();
        f.processor.reset();
        f.pump();
        REQUIRE_FALSE(f.bridge->owner_is_alive());
        f.bridge.reset();
        f.store.reset();
    }

    SECTION("store first") {
        Fixture f;
        f.pump();
        f.retire_owner();
        f.store.reset();
        f.pump();
        REQUIRE_FALSE(f.bridge->owner_is_alive());
        f.bridge.reset();
        f.processor.reset();
    }

    SECTION("processor and store owner first") {
        Fixture f;
        f.pump();
        f.retire_owner();
        f.processor.reset();
        f.store.reset();
        f.pump();
        REQUIRE_FALSE(f.bridge->open());
        f.bridge.reset();
    }

    SECTION("view bridge first") {
        Fixture f;
        f.pump();
        f.bridge.reset();
        f.pump();
        f.retire_owner();
        f.processor.reset();
        f.store.reset();
    }

    SECTION("native host callback first") {
        Fixture f;
        f.pump();
        f.pump = {};
        f.bridge.reset();
        f.retire_owner();
        f.processor.reset();
        f.store.reset();
        SUCCEED("native host released its callback before every referenced owner");
    }
}

// A view tree can outlive the instance that owns it. Each observer view hears
// EditorOwnerObserver::on_owner_released() exactly once, on the main thread,
// before anything tears the tree down, and never while the owner is alive.
namespace {
struct OwnerReleaseCounts {
    int released = 0;
    int destroyed = 0;
};
class OwnerReleaseView : public view::View, public format::EditorOwnerObserver {
  public:
    explicit OwnerReleaseView(OwnerReleaseCounts& counts) : counts_(counts) {}
    ~OwnerReleaseView() override {
        ++counts_.destroyed;
    }
    void on_owner_released() override {
        ++counts_.released;
    }

  private:
    OwnerReleaseCounts& counts_;
};
std::unique_ptr<view::View> owner_release_tree(OwnerReleaseCounts& counts) {
    auto root = std::make_unique<OwnerReleaseView>(counts);
    auto group = std::make_unique<OwnerReleaseView>(counts);
    group->add_child(std::make_unique<OwnerReleaseView>(counts));
    root->add_child(std::move(group));
    return root;
}
} // namespace

TEST_CASE("editor tree hears its owner go exactly once, before teardown",
          "[view_bridge][idle-pump][owner-lifetime][lifecycle]") {
    OwnerReleaseCounts counts;
    runtime::AliveToken owner_alive;
    auto processor = std::make_unique<StubProcessor>();
    auto store = std::make_unique<state::StateStore>();
    processor->define_parameters(*store);
    processor->custom_view = owner_release_tree(counts);
    auto bridge = std::make_unique<format::ViewBridge>(*processor, *store, owner_alive.capture());
    REQUIRE(bridge->open());
    bridge->notify_attached();
    auto pump = format::make_editor_idle_pump(*bridge);
    pump();
    CHECK_FALSE(bridge->notify_owner_released()); // owner alive: nothing to say
    CHECK(counts.released == 0);

    SECTION("the idle pump delivers it on the first tick after the owner retires") {
        owner_alive.retire();
        processor.reset();
        store.reset();
        pump();
        CHECK(counts.released == 3);
        pump();
        CHECK_FALSE(bridge->notify_owner_released());
        bridge.reset(); // teardown neither repeats it nor calls the dead owner
        CHECK(counts.released == 3);
        CHECK(counts.destroyed == 3);
    }

    SECTION("close delivers it when no tick ran first") {
        owner_alive.retire();
        processor.reset();
        store.reset();
        bridge->close();
        CHECK(counts.released == 3);
        CHECK(counts.destroyed == 3);
    }

    SECTION("an adapter that knows first delivers it before the processor dies") {
        int closed_before = processor->closed_count;
        bridge->notify_processor_destroyed();
        CHECK(counts.released == 3);
        CHECK(processor->closed_count == closed_before);
        processor.reset();
        store.reset();
        pump();
        bridge.reset();
        CHECK(counts.released == 3);
        CHECK(counts.destroyed == 3);
    }

    SECTION("closing before the owner is destroyed closes, then tells the tree") {
        bridge->close_before_owner_destroyed();
        CHECK(processor->closed_count == 1);
        CHECK(counts.released == 3);
        CHECK(counts.destroyed == 3);
        CHECK_FALSE(bridge->owner_is_alive());
        processor.reset();
        store.reset();
        pump();
        bridge.reset();
        CHECK(counts.released == 3);
    }

    SECTION("a tree closed while its owner lives never hears it") {
        bridge->close();
        CHECK(processor->closed_count == 1);
        CHECK(counts.released == 0);
        CHECK(counts.destroyed == 3);
        owner_alive.retire();
        pump();
        CHECK(counts.released == 0);
    }
}

// ── Runtime host-parameter surface (W3) ──────────────────────────────────────
//
// An imported design turns its knobs against `View::host_params()`. Nothing in
// production ever installed one, so `route_changes_to_host_params(true)` — which
// the importer emits for every bound control — resolved to a null surface and
// the control drove nothing. ViewBridge is the SDK's own view owner, so it is
// where the StateStore-backed surface belongs: every native Pulp editor now gets
// it with no per-plugin wiring.
//
// Exactly-once matters here. The surface is the ONLY writer on the routed path;
// a consumer that ALSO forwarded on_element_changed into the same store would
// double every gesture. These tests pin one write and one gesture bracket.

namespace {

// A processor whose editor is a faithful-import-shaped DesignFrameView: one knob
// bound to param_key "gain", routing its changes to the host-param surface.
class RoutedFrameProcessor : public format::Processor {
public:
    format::PluginDescriptor descriptor() const override {
        return {"RoutedFrame", "Acme", "com.acme.routed", "1.0.0",
                format::PluginCategory::Effect};
    }
    // The design's param_key ("gain") is matched against ParamInfo::name — the
    // convention the design-param generator already emits.
    void define_parameters(state::StateStore& s) override {
        s.add_parameter({1, "gain", "", {0.0f, 1.0f, 0.0f}});
    }
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&,
                 const format::ProcessContext&) override {}

    std::unique_ptr<view::View> create_view() override {
        const std::string svg =
            R"(<svg width="100" height="100"><rect x="0" y="0" width="100" height="100"/></svg>)";
        view::DesignFrameElement knob;
        knob.kind = view::DesignFrameElement::Kind::knob;
        knob.x = 10; knob.y = 10; knob.w = 20; knob.h = 20;
        knob.cx = 20; knob.cy = 20; knob.hit_radius = 20.0f;
        knob.value = 0.0f;
        knob.param_key = "gain";
        auto frame = std::make_unique<view::DesignFrameView>(svg, std::vector{knob},
                                                             0, 0, 100, 100);
        frame->route_changes_to_host_params(true);   // what the importer emits
        frame->set_bounds({0, 0, 100, 100});
        last_frame = frame.get();
        return frame;
    }

    view::DesignFrameView* last_frame = nullptr;
};

}  // namespace

TEST_CASE("ViewBridge installs a StateStore-backed host-param surface on the view",
          "[view-bridge][host-param]") {
    RoutedFrameProcessor proc;
    state::StateStore store;
    proc.define_parameters(store);
    format::ViewBridge bridge(proc, store);

    REQUIRE(bridge.host_params() == nullptr);   // nothing before open()
    REQUIRE(bridge.open());
    REQUIRE(bridge.view() != nullptr);

    // The tree can now resolve design keys against the processor's parameters.
    REQUIRE(bridge.host_params() != nullptr);
    REQUIRE(bridge.view()->host_params() == bridge.host_params());
    CHECK(bridge.host_params()->has_param("gain"));
    CHECK_FALSE(bridge.host_params()->has_param("nope"));

    // ...and it is detached before the view dies, so nothing dangles.
    bridge.close();
    CHECK(bridge.host_params() == nullptr);
}

TEST_CASE("routed host-param UI fails closed after its owner is destroyed",
          "[view-bridge][host-param][crash][owner-lifetime][lifecycle]") {
    struct Owner {
        state::StateStore store;
        RoutedFrameProcessor processor;
        runtime::AliveToken alive;  // retires before processor/store destruct
    };

    auto owner = std::make_unique<Owner>();
    owner->processor.define_parameters(owner->store);
    auto bridge = std::make_unique<format::ViewBridge>(
        owner->processor, owner->store, owner->alive.capture());
    REQUIRE(bridge->open());

    auto* frame = owner->processor.last_frame;
    auto* surface = bridge->host_params();
    REQUIRE(frame != nullptr);
    REQUIRE(surface != nullptr);
    REQUIRE(surface->has_param("gain"));

    owner.reset();  // frame + surface remain, their Processor/StateStore do not

    CHECK_FALSE(surface->has_param("gain"));
    CHECK(surface->get_param("gain") == 0.0);
    CHECK(surface->param_display_text("gain", 0.5).empty());
    surface->begin_gesture("gain");
    surface->set_param("gain", 0.75);
    surface->end_gesture("gain");
    frame->simulate_drag({20, 20}, {20, 5});

    bridge.reset();
}

TEST_CASE("a routed design control drives the store exactly once per gesture",
          "[view-bridge][host-param]") {
    RoutedFrameProcessor proc;
    state::StateStore store;
    proc.define_parameters(store);

    int writes = 0, begins = 0, ends = 0;
    auto token = store.add_listener([&](state::ParamID id, float) {
                                        if (id == 1) ++writes;
                                    },
                                    state::ListenerThread::Main);
    store.set_gesture_callbacks([&](state::ParamID id) { if (id == 1) ++begins; },
                                [&](state::ParamID id) { if (id == 1) ++ends; });

    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());
    REQUIRE(proc.last_frame != nullptr);

    // One user gesture on the knob: press at its center, drag up, release.
    proc.last_frame->simulate_drag({20, 20}, {20, 5});

    CHECK(begins == 1);                  // exactly one undo group opened
    CHECK(ends == 1);                    // ...and closed
    CHECK(writes >= 1);                  // the drag reached the processor's param
    CHECK(store.get_normalized(1) > 0.0f);

    // Exactly-once, stated as the thing that actually breaks: a second writer on
    // the same gesture would show up as a doubled gesture bracket.
    CHECK(begins == ends);
    CHECK(begins != 2);
}

TEST_CASE("a routed control degrades to local state when the key is unknown",
          "[view-bridge][host-param]") {
    // A design control whose param_key the processor does not declare must not
    // fabricate a parameter or crash — it just drives its own visual.
    RoutedFrameProcessor proc;
    state::StateStore store;                 // deliberately EMPTY: no "gain" param
    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());
    REQUIRE(bridge.host_params() != nullptr);
    CHECK_FALSE(bridge.host_params()->has_param("gain"));

    proc.last_frame->simulate_drag({20, 20}, {20, 5});
    CHECK(proc.last_frame->element_value(0) > 0.0f);   // the control still moved
}


// ── Host -> UI: pulling host values into an imported design ──────────────────
//
// The mirror image of the routed-gesture tests above, and the half that was
// missing: `route_changes_to_host_params(true)` drove the store, but nothing
// ever pulled the store back into the view, so an imported design's controls
// did not follow automation playback or a host-side edit. A `bind_parameter`
// widget follows the host by registering a store listener that
// `pump_listeners()` drains; a DesignFrameView binds through the abstract
// HostParamSurface and registers no listener, so the editor pump must pull it.

namespace {

// A design whose bound frame is NESTED under a container root — the shape the
// importer actually emits (a frame inside a layout), not a bare frame root.
class NestedFrameProcessor : public format::Processor {
public:
    format::PluginDescriptor descriptor() const override {
        return {"NestedFrame", "Acme", "com.acme.nested", "1.0.0",
                format::PluginCategory::Effect};
    }
    void define_parameters(state::StateStore& s) override {
        s.add_parameter({1, "gain", "", {0.0f, 1.0f, 0.0f}});
    }
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&,
                 const format::ProcessContext&) override {}

    std::unique_ptr<view::View> create_view() override {
        const std::string svg =
            R"(<svg width="100" height="100"><rect x="0" y="0" width="100" height="100"/></svg>)";
        view::DesignFrameElement knob;
        knob.kind = view::DesignFrameElement::Kind::knob;
        knob.x = 10; knob.y = 10; knob.w = 20; knob.h = 20;
        knob.cx = 20; knob.cy = 20; knob.hit_radius = 20.0f;
        knob.value = 0.0f;
        knob.param_key = "gain";
        auto frame = std::make_unique<view::DesignFrameView>(svg, std::vector{knob},
                                                             0, 0, 100, 100);
        frame->route_changes_to_host_params(true);
        frame->set_bounds({0, 0, 100, 100});
        last_frame = frame.get();

        auto root = std::make_unique<view::View>();
        root->set_bounds({0, 0, 100, 100});
        auto mid = std::make_unique<view::View>();   // an extra level of nesting
        mid->add_child(std::move(frame));
        root->add_child(std::move(mid));
        return root;
    }

    view::DesignFrameView* last_frame = nullptr;
};

}  // namespace

// Friend accessor: reaches ViewBridge's private host-pull seam. The pull is not
// public API — the editor idle pump is its only production caller — so a test
// that wants the synced COUNT (rather than the observable effect the pump
// tests assert) goes through here. Declared a friend in view_bridge.hpp;
// mirrors the StandaloneRenderTestAccess precedent.
namespace pulp::format {
struct ViewBridgeTestAccess {
    static std::size_t sync_design_frames_from_host(ViewBridge& bridge) {
        return bridge.sync_design_frames_from_host();
    }
};
}  // namespace pulp::format

TEST_CASE("host automation moves an imported design's control",
          "[view-bridge][host-param]") {
    RoutedFrameProcessor proc;
    state::StateStore store;
    proc.define_parameters(store);
    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());
    REQUIRE(proc.last_frame != nullptr);
    REQUIRE(proc.last_frame->element_value(0) == Catch::Approx(0.0f));

    // The host automates "gain" — the adapter writes the store from the audio
    // thread, exactly as an automation-playback block would.
    store.set_normalized_rt(1, 0.75f);

    // The production editor idle pump runs on the UI thread.
    auto pump = format::make_editor_idle_pump(bridge);
    pump();

    CHECK(proc.last_frame->element_value(0) == Catch::Approx(0.75f));
}

TEST_CASE("the host pull reaches a design frame nested below the root",
          "[view-bridge][host-param]") {
    // The importer emits the frame inside a container, so a root-only pull
    // would reach nothing in a real imported design.
    NestedFrameProcessor proc;
    state::StateStore store;
    proc.define_parameters(store);
    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());
    REQUIRE(proc.last_frame != nullptr);
    CHECK(proc.last_frame->runtime_view_kind() == view::RuntimeViewKind::design_frame);

    store.set_normalized_rt(1, 0.5f);
    format::make_editor_idle_pump(bridge)();

    CHECK(proc.last_frame->element_value(0) == Catch::Approx(0.5f));
    // ...and reached exactly that one frame, not the containers above it.
    CHECK(format::ViewBridgeTestAccess::sync_design_frames_from_host(bridge) == 1);
}

TEST_CASE("the host pull is silent: it never echoes back as a gesture",
          "[view-bridge][host-param]") {
    // The echo hazard: routing is auto-enabled for every bound imported design,
    // so a pull that re-emitted would drive the surface from the host's own
    // value and fight automation. The push must write the element directly.
    RoutedFrameProcessor proc;
    state::StateStore store;
    proc.define_parameters(store);
    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());

    int changed = 0, begins = 0, ends = 0;
    proc.last_frame->on_element_changed = [&](int, float) { ++changed; };
    proc.last_frame->on_gesture_begin = [&](int) { ++begins; };
    proc.last_frame->on_gesture_end = [&](int) { ++ends; };

    store.set_normalized_rt(1, 0.4f);
    auto pump = format::make_editor_idle_pump(bridge);
    pump();

    CHECK(proc.last_frame->element_value(0) == Catch::Approx(0.4f));
    CHECK(changed == 0);   // a pull is not a user edit
    CHECK(begins == 0);
    CHECK(ends == 0);
}

TEST_CASE("repeated pulls converge and do not drift the host value",
          "[view-bridge][host-param]") {
    // Convergence on the continuous lane, demonstrated rather than argued: a
    // pull that fed its own value back would drift the parameter every frame.
    // The discrete (lossy) lane is swept separately below — a continuous knob
    // cannot fail this by construction, so it is not the interesting case.
    RoutedFrameProcessor proc;
    state::StateStore store;
    proc.define_parameters(store);
    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());

    // A value that does NOT sit on a quantization boundary.
    store.set_normalized_rt(1, 0.3f);
    auto pump = format::make_editor_idle_pump(bridge);
    pump();

    const float settled_view = proc.last_frame->element_value(0);
    const float settled_host = store.get_normalized(1);

    for (int i = 0; i < 200; ++i) pump();   // a few seconds of UI ticks

    CHECK(proc.last_frame->element_value(0) == Catch::Approx(settled_view));
    CHECK(store.get_normalized(1) == Catch::Approx(settled_host));
    CHECK(store.get_normalized(1) == Catch::Approx(0.3f));   // host never moved
}

TEST_CASE("a user gesture still wins while the pull is live",
          "[view-bridge][host-param]") {
    // The pull must not fight the mouse: a gesture writes the store, so the
    // next pull reads back the value the user just set, not a stale one.
    RoutedFrameProcessor proc;
    state::StateStore store;
    proc.define_parameters(store);
    format::ViewBridge bridge(proc, store);
    REQUIRE(bridge.open());
    auto pump = format::make_editor_idle_pump(bridge);
    pump();

    proc.last_frame->simulate_drag({20, 20}, {20, 5});   // user turns the knob up
    const float after_gesture = proc.last_frame->element_value(0);
    REQUIRE(after_gesture > 0.0f);

    pump();   // the pull must agree with the gesture, not undo it
    CHECK(proc.last_frame->element_value(0) == Catch::Approx(after_gesture));
}

namespace {

// A design whose bound control is a DISCRETE dropdown — the lossy lane. Three
// quantizing transforms sit between a user's pick and the value pulled back:
// choice_to_norm (index -> norm), the store's constrain_stored_value (which
// applies an implicit step of 1 to any non-Continuous ParamKind, whether or not
// the range declares a step), and norm_to_choice (norm -> index). A continuous
// knob passes a convergence test by construction; only this lane can fail one.
class DiscreteFrameProcessor : public format::Processor {
public:
    explicit DiscreteFrameProcessor(int options) : options_(options) {}
    format::PluginDescriptor descriptor() const override {
        return {"Discrete", "Acme", "com.acme.discrete", "1.0.0",
                format::PluginCategory::Effect};
    }
    void define_parameters(state::StateStore& s) override {
        state::ParamInfo p;
        p.id = 1;
        p.name = "mode";
        p.range = {0.0f, static_cast<float>(options_ - 1), 0.0f};
        p.kind = state::ParamKind::Enum;   // opts into integer quantization
        s.add_parameter(p);
    }
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&,
                 const format::ProcessContext&) override {}

    std::unique_ptr<view::View> create_view() override {
        view::DesignFrameElement e;
        e.kind = view::DesignFrameElement::Kind::dropdown;
        e.x = 0; e.y = 0; e.w = 40; e.h = 10;
        e.param_key = "mode";
        for (int i = 0; i < options_; ++i) e.options.push_back("opt" + std::to_string(i));
        auto frame = std::make_unique<view::DesignFrameView>(
            R"(<svg width="40" height="10"><rect width="40" height="10"/></svg>)",
            std::vector{e}, 0, 0, 40, 10);
        frame->route_changes_to_host_params(true);
        frame->set_bounds({0, 0, 40, 10});
        last_frame = frame.get();
        return frame;
    }

    int options_;
    view::DesignFrameView* last_frame = nullptr;
};

}  // namespace

TEST_CASE("a discrete pull settles on the host's own value, across the range",
          "[view-bridge][host-param]") {
    // The oracle, swept the way the parameter-mirror lane learned to sweep:
    // option counts x 201 host start points, including values that land
    // BETWEEN options. A continuous knob cannot fail a convergence check by
    // construction; this lane can, because three quantizing hops sit between
    // the host's value and the index the design shows.
    //
    // Two questions, because neither implies the other:
    //   1. does the element settle (stop moving)?
    //   2. does the host stay where it was (the pull writes nothing back)?
    // A pull that echoed a quantized value would satisfy (1) while ratcheting
    // the parameter across the range in (2).
    for (int n : {2, 3, 4, 5, 8, 16}) {
        DiscreteFrameProcessor proc(n);
        state::StateStore store;
        proc.define_parameters(store);
        format::ViewBridge bridge(proc, store);
        REQUIRE(bridge.open());
        auto pump = format::make_editor_idle_pump(bridge);

        for (int step = 0; step <= 200; ++step) {
            const float v = step / 200.0f;
            INFO("options=" << n << " host_norm=" << v);
            store.set_normalized_rt(1, v);
            pump();

            const float host_settled = store.get_normalized(1);
            const float elem_settled = proc.last_frame->element_value(0);

            // The element must show the option the HOST actually holds, not a
            // neighbor: re-deriving the index from the host's own value is the
            // only agreement that matters.
            CHECK(elem_settled == Catch::Approx(host_settled).margin(
                      0.5f / static_cast<float>(n - 1)));

            for (int t = 0; t < 50; ++t) pump();   // hold it for many UI ticks
            CHECK(store.get_normalized(1) == Catch::Approx(host_settled));  // host never moved
            CHECK(proc.last_frame->element_value(0) == Catch::Approx(elem_settled));  // settled
        }
    }
}

// ── Editor-initiated host resize (Processor::request_editor_resize) ──────────

// Without a handler installed (no open editor / a host with no resize path),
// request_editor_resize must be a safe no-op that reports refusal.
TEST_CASE("Processor::request_editor_resize is false with no handler installed",
          "[view_bridge][editor-resize]") {
    StubProcessor p;
    // The handler lives in a side table keyed by `this`; a prior test's
    // Processor could have reused this stack address, so start from a clean slot.
    p.set_editor_resize_handler(nullptr);
    REQUIRE_FALSE(p.request_editor_resize(640, 480));
}

// The adapter installs a handler; the plugin's editor calls
// request_editor_resize and the request forwards (w, h) verbatim and returns
// the host's accept/refuse result. Clearing the handler (editor close) restores
// the no-op refusal.
TEST_CASE("Processor::request_editor_resize forwards to the installed handler",
          "[view_bridge][editor-resize]") {
    StubProcessor p;

    uint32_t seen_w = 0, seen_h = 0;
    int calls = 0;
    p.set_editor_resize_handler([&](uint32_t w, uint32_t h) {
        ++calls;
        seen_w = w;
        seen_h = h;
        return true;  // host accepts
    });

    REQUIRE(p.request_editor_resize(900, 800));
    REQUIRE(calls == 1);
    REQUIRE(seen_w == 900);
    REQUIRE(seen_h == 800);

    // A host that refuses is reported honestly (the editor keeps its size).
    p.set_editor_resize_handler([](uint32_t, uint32_t) { return false; });
    REQUIRE_FALSE(p.request_editor_resize(1280, 800));

    // Cleared on editor close → back to a safe no-op refusal.
    p.set_editor_resize_handler(nullptr);
    REQUIRE_FALSE(p.request_editor_resize(1280, 800));
}

// A processor-level request carries no editor identity. If two host windows
// are open, refusing is safer than resizing the wrong one. Removing either
// owner must leave the other live rather than erasing the shared processor
// slot.
TEST_CASE("Processor resize handlers are isolated per editor owner",
          "[view_bridge][editor-resize]") {
    StubProcessor p;
    int first_owner = 0;
    int second_owner = 0;
    int first_calls = 0;
    int second_calls = 0;

    p.set_editor_resize_handler(&first_owner,
                                [&](uint32_t, uint32_t) {
                                    ++first_calls;
                                    return true;
                                });
    REQUIRE(p.request_editor_resize(640, 480));
    REQUIRE(first_calls == 1);

    p.set_editor_resize_handler(&second_owner,
                                [&](uint32_t, uint32_t) {
                                    ++second_calls;
                                    return true;
                                });
    REQUIRE_FALSE(p.request_editor_resize(800, 600));
    REQUIRE(first_calls == 1);
    REQUIRE(second_calls == 0);

    p.set_editor_resize_handler(&first_owner, nullptr);
    REQUIRE(p.request_editor_resize(800, 600));
    REQUIRE(second_calls == 1);

    p.set_editor_resize_handler(&second_owner, nullptr);
    REQUIRE_FALSE(p.request_editor_resize(800, 600));
}

// Logic can remove a closed AU v2 editor from its window while retaining the
// returned NSView. Reopening then briefly leaves two registered owners even
// though only one editor is attached. The detached retained view must not make
// the live editor look ambiguous; two genuinely attached editors still must.
TEST_CASE("Processor resize routing ignores detached retained editor owners",
          "[view_bridge][editor-resize]") {
    StubProcessor p;
    int old_owner = 0;
    int reopened_owner = 0;
    bool old_attached = true;
    bool reopened_attached = true;
    int old_calls = 0;
    int reopened_calls = 0;

    p.set_editor_resize_handler(
        &old_owner,
        [&](uint32_t, uint32_t) { ++old_calls; return true; },
        [&] { return old_attached; });
    p.set_editor_resize_handler(
        &reopened_owner,
        [&](uint32_t, uint32_t) { ++reopened_calls; return true; },
        [&] { return reopened_attached; });

    // Two visible editors are genuinely ambiguous.
    REQUIRE_FALSE(p.request_editor_resize(900, 700));
    CHECK(old_calls == 0);
    CHECK(reopened_calls == 0);

    // Logic closed the old window but retained its NSView: route the reopen.
    old_attached = false;
    REQUIRE(p.request_editor_resize(900, 700));
    CHECK(old_calls == 0);
    CHECK(reopened_calls == 1);

    // The rule follows attachment, not registration order.
    old_attached = true;
    reopened_attached = false;
    REQUIRE(p.request_editor_resize(800, 600));
    CHECK(old_calls == 1);
    CHECK(reopened_calls == 1);

    old_attached = false;
    REQUIRE_FALSE(p.request_editor_resize(800, 600));

    p.set_editor_resize_handler(&old_owner, nullptr);
    p.set_editor_resize_handler(&reopened_owner, nullptr);
}

// If abnormal teardown skips the adapter's normal handler clear, an allocator
// may later place a new Processor at the same address. Construction must clear
// that stale slot before the replacement can accidentally invoke the old host.
TEST_CASE("Processor construction clears a stale editor-resize handler at a reused address",
          "[view_bridge][editor-resize]") {
    alignas(StubProcessor) std::byte storage[sizeof(StubProcessor)];
    auto* first = new (storage) StubProcessor;
    const void* key = first;
    first->set_editor_resize_handler([](uint32_t, uint32_t) { return true; });
    REQUIRE(pulp::format::detail::editor_resize_handlers().count(key) == 1);

    // Simulate abnormal teardown: no set_editor_resize_handler(nullptr).
    first->~StubProcessor();
    REQUIRE(pulp::format::detail::editor_resize_handlers().count(key) == 1);

    auto* replacement = new (storage) StubProcessor;
    REQUIRE(replacement == key);
    REQUIRE(pulp::format::detail::editor_resize_handlers().count(key) == 0);
    REQUIRE_FALSE(replacement->request_editor_resize(640, 480));
    replacement->~StubProcessor();
}

// A mode switch updates the reported preferred size + aspect while preserving
// the processor's declared drag envelope.
TEST_CASE("ViewBridge::set_preferred_size updates an in-bounds mode size",
          "[view_bridge][editor-resize]") {
    StubProcessor p;  // view_size() = {480,320, 320,240, 1024,768}
    state::StateStore store;
    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());

    const auto& before = bridge.size_hints();
    REQUIRE(before.preferred_width == 480);
    REQUIRE(before.preferred_height == 320);

    REQUIRE(bridge.set_preferred_size(900, 700));
    const auto& after = bridge.size_hints();
    REQUIRE(after.preferred_width == 900);
    REQUIRE(after.preferred_height == 700);
    // Aspect follows the new natural shape.
    REQUIRE(after.aspect_ratio == Catch::Approx(900.0 / 700.0));
    REQUIRE(after.min_width == before.min_width);
    REQUIRE(after.min_height == before.min_height);
    REQUIRE(after.max_width == before.max_width);
    REQUIRE(after.max_height == before.max_height);
    REQUIRE(after.preferred_width >= after.min_width);
    REQUIRE(after.preferred_height >= after.min_height);
    REQUIRE(after.preferred_width <= after.max_width);
    REQUIRE(after.preferred_height <= after.max_height);

    // Out-of-envelope modes are rejected without partial mutation.
    REQUIRE_FALSE(bridge.set_preferred_size(900, 800));
    REQUIRE(bridge.size_hints().preferred_width == 900);
    REQUIRE(bridge.size_hints().preferred_height == 700);
    REQUIRE(bridge.size_hints().aspect_ratio ==
            Catch::Approx(900.0 / 700.0));

    // Zero dimensions are ignored (no accidental collapse).
    REQUIRE_FALSE(bridge.set_preferred_size(0, 500));
    REQUIRE(bridge.size_hints().preferred_width == 900);
    REQUIRE(bridge.size_hints().preferred_height == 700);
}

TEST_CASE("ViewBridge resize transaction preserves authored coordinates",
          "[view_bridge][editor-resize][viewport]") {
    class AuthoredViewportProcessor final : public StubProcessor {
    public:
        format::ViewSize view_size() const override {
            return format::ViewSize{
                990, 645, 792, 516, 2640, 1720,
                1320.0 / 860.0, 1320, 860,
                format::ViewportPolicy::FixedDesign,
            };
        }
    } processor;
    state::StateStore store;
    format::ViewBridge bridge(processor, store);

    REQUIRE(format::detail::negotiate_preferred_size(
        bridge, 1560, 1016,
        [](uint32_t, uint32_t) { return true; }));
    REQUIRE(bridge.size_hints().preferred_width == 1560);
    REQUIRE(bridge.size_hints().preferred_height == 1016);
    REQUIRE(bridge.size_hints().design_width == 1320);
    REQUIRE(bridge.size_hints().design_height == 860);

    struct RecordingHost {
        float design_width = 0.0f;
        float design_height = 0.0f;
        float aspect_ratio = 0.0f;
        void set_design_viewport(float width, float height) {
            design_width = width;
            design_height = height;
        }
        void set_fixed_aspect_ratio(float ratio) { aspect_ratio = ratio; }
    } host;
    format::commit_editor_requested_viewport(
        host, bridge.size_hints(), 1560, 1016);
    REQUIRE(host.design_width == 1320.0f);
    REQUIRE(host.design_height == 860.0f);
}

TEST_CASE("design-derived Forge bounds contain the 900x800 mode exactly",
          "[view_bridge][editor-resize][forge]") {
    const auto base = format::view_size_from_design(1280, 800, 640, 400);
    REQUIRE(base.min_width == 640);
    REQUIRE(base.min_height == 400);
    REQUIRE(base.max_width == 2560);
    REQUIRE(base.max_height == 1600);

    class ForgeSizeProcessor final : public format::Processor {
    public:
        format::PluginDescriptor descriptor() const override {
            return {"Forge", "Acme", "com.acme.forge", "1.0.0",
                    format::PluginCategory::Effect};
        }
        void define_parameters(state::StateStore&) override {}
        void prepare(const format::PrepareContext&) override {}
        void process(audio::BufferView<float>&,
                     const audio::BufferView<const float>&,
                     midi::MidiBuffer&, midi::MidiBuffer&,
                     const format::ProcessContext&) override {}
        format::ViewSize view_size() const override {
            return format::view_size_from_design(1280, 800, 640, 400);
        }
    } processor;
    state::StateStore store;
    format::ViewBridge bridge(processor, store);
    REQUIRE(bridge.set_preferred_size(900, 800));
    const auto& mode = bridge.size_hints();
    REQUIRE(mode.preferred_width == 900);
    REQUIRE(mode.preferred_height == 800);
    REQUIRE(mode.min_width == base.min_width);
    REQUIRE(mode.min_height == base.min_height);
    REQUIRE(mode.max_width == base.max_width);
    REQUIRE(mode.max_height == base.max_height);
    REQUIRE(mode.aspect_ratio == Catch::Approx(900.0 / 800.0));
}

TEST_CASE("preferred-size host transaction publishes, accepts, and rolls back",
          "[view_bridge][editor-resize][transaction]") {
    StubProcessor p;
    state::StateStore store;
    format::ViewBridge bridge(p, store);

    bool callback_saw_proposed_hints = false;
    REQUIRE(format::detail::negotiate_preferred_size(
        bridge, 900, 700,
        [&](uint32_t w, uint32_t h) {
            callback_saw_proposed_hints =
                w == 900 && h == 700 &&
                bridge.size_hints().preferred_width == 900 &&
                bridge.size_hints().preferred_height == 700 &&
                bridge.size_hints().aspect_ratio ==
                    Catch::Approx(900.0 / 700.0);
            return true;
        }));
    REQUIRE(callback_saw_proposed_hints);
    REQUIRE(bridge.size_hints().preferred_width == 900);
    REQUIRE(bridge.size_hints().preferred_height == 700);

    callback_saw_proposed_hints = false;
    REQUIRE_FALSE(format::detail::negotiate_preferred_size(
        bridge, 800, 600,
        [&](uint32_t, uint32_t) {
            callback_saw_proposed_hints =
                bridge.size_hints().preferred_width == 800 &&
                bridge.size_hints().preferred_height == 600;
            return false;
        }));
    REQUIRE(callback_saw_proposed_hints);
    REQUIRE(bridge.size_hints().preferred_width == 900);
    REQUIRE(bridge.size_hints().preferred_height == 700);
    REQUIRE(bridge.size_hints().aspect_ratio ==
            Catch::Approx(900.0 / 700.0));

    int invalid_request_calls = 0;
    REQUIRE_FALSE(format::detail::negotiate_preferred_size(
        bridge, 900, 800,
        [&](uint32_t, uint32_t) {
            ++invalid_request_calls;
            return true;
        }));
    REQUIRE(invalid_request_calls == 0);
    REQUIRE(bridge.size_hints().preferred_width == 900);
    REQUIRE(bridge.size_hints().preferred_height == 700);
}

TEST_CASE("AU v2 editor resize commits only an exact native Cocoa size",
          "[view_bridge][editor-resize][auv2]") {
    StubProcessor p;
    state::StateStore store;
    format::ViewBridge bridge(p, store);

    int native_calls = 0;
    int viewport_commits = 0;
    int lifetime_leases = 0;
    bool grant_lifetime = true;
    struct LifetimeProbe {
        explicit LifetimeProbe(int& live) : live_(live) { ++live_; }
        ~LifetimeProbe() { --live_; }
        int& live_;
    };
    const void* owner = &native_calls;
    format::au::editor_resize_detail::install_editor_resize_handler(
        p, owner, bridge,
        [&]() -> std::shared_ptr<void> {
            if (!grant_lifetime || lifetime_leases != 0) return {};
            return std::make_shared<LifetimeProbe>(lifetime_leases);
        },
        [&](uint32_t w, uint32_t h) {
            ++native_calls;
            CHECK(lifetime_leases == 1);
            return w == 900 && h == 700;
        },
        [&](uint32_t w, uint32_t h) {
            ++viewport_commits;
            CHECK(lifetime_leases == 1);
            CHECK(w == 900);
            CHECK(h == 700);
        });

    REQUIRE(p.request_editor_resize(900, 700));
    CHECK(native_calls == 1);
    CHECK(viewport_commits == 1);
    CHECK(lifetime_leases == 0);
    CHECK(bridge.size_hints().preferred_width == 900);
    CHECK(bridge.size_hints().preferred_height == 700);

    // Native refusal rolls the bridge back and never re-pins the viewport.
    REQUIRE_FALSE(p.request_editor_resize(800, 600));
    CHECK(native_calls == 2);
    CHECK(viewport_commits == 1);
    CHECK(lifetime_leases == 0);
    CHECK(bridge.size_hints().preferred_width == 900);
    CHECK(bridge.size_hints().preferred_height == 700);

    // A stale/off-thread/reentrant callback that cannot acquire the AU editor
    // lifetime must fail before mutating bridge hints or calling native code.
    grant_lifetime = false;
    REQUIRE_FALSE(p.request_editor_resize(700, 500));
    CHECK(native_calls == 2);
    CHECK(viewport_commits == 1);
    CHECK(lifetime_leases == 0);
    CHECK(bridge.size_hints().preferred_width == 900);
    CHECK(bridge.size_hints().preferred_height == 700);

    p.set_editor_resize_handler(owner, nullptr);
    REQUIRE_FALSE(p.request_editor_resize(900, 700));
}

// ── Toggle parameter gestures ───────────────────────────────────────────────
// ── AU v2 editor geometry ────────────────────────────────────────────────
//
// A Toggle was the one interactive widget wire_callbacks() never handed to
// wire_parameter_gestures(): Knob, Fader and RangeSlider all did, Toggle did
// not. Two things followed, and both are user-visible.
//
// First, a toggle's edit was never bracketed by a host gesture, so a host had
// no undo group and no touch/release for it — a knob's click-drag was recorded
// and a switch's click was not.
//
// Second, and worse: apply_param_binding re-asserts the bound store value onto
// the widget EVERY frame, and its only escape is `w->is_gesture_active()`. A
// Toggle has no drag lifecycle, so that predicate was permanently false and the
// binding could overwrite the click on the very next frame — a switch that
// visibly refused to move.

TEST_CASE("a bound Toggle brackets its click in a host parameter gesture",
          "[view-bridge][host-param]") {
    using namespace pulp::view;
    ScriptEngine engine;
    View root;
    pulp::state::StateStore store;
    store.add_parameter({.id = 1, .name = "freeze", .range = {0.0f, 1.0f, 0.0f, 1.0f}});

    std::vector<std::string> events;
    store.set_gesture_callbacks(
        [&](pulp::state::ParamID id) { events.push_back("begin:" + std::to_string(id)); },
        [&](pulp::state::ParamID id) { events.push_back("end:" + std::to_string(id)); });

    WidgetBridge bridge(engine, root, store);
    bridge.load_script(
        "createToggle('freeze', '');"
        "bindWidgetToParam('freeze', 'freeze');"
        "on('freeze', 'toggle', function (v) { setParam('freeze', v ? 1 : 0); });");

    auto* toggle = dynamic_cast<Toggle*>(bridge.widget("freeze"));
    REQUIRE(toggle != nullptr);

    toggle->on_mouse_down({10.0f, 10.0f});

    // The edit reached the parameter...
    CHECK(toggle->is_on());
    CHECK(store.get_normalized(1) == Catch::Approx(1.0f));
    // ...bracketed by exactly one gesture, and closed.
    CHECK(events == std::vector<std::string>{"begin:1", "end:1"});
    CHECK(store.open_gesture_count() == 0);

    // A second click is its own gesture, not a continuation of the first.
    toggle->on_mouse_down({10.0f, 10.0f});
    CHECK(!toggle->is_on());
    CHECK(store.get_normalized(1) == Catch::Approx(0.0f));
    CHECK(events.size() == 4);
    CHECK(store.open_gesture_count() == 0);
}

TEST_CASE("an unbound Toggle still dispatches without opening a gesture",
          "[view-bridge][host-param]") {
    // No binding means no parameter to bracket. The click must still reach the
    // script rather than being swallowed by the gesture plumbing.
    using namespace pulp::view;
    ScriptEngine engine;
    View root;
    pulp::state::StateStore store;

    int begins = 0;
    store.set_gesture_callbacks([&](pulp::state::ParamID) { ++begins; },
                                [](pulp::state::ParamID) {});

    WidgetBridge bridge(engine, root, store);
    bridge.load_script(
        "var seen = 0;"
        "createToggle('plain', '');"
        "on('plain', 'toggle', function (v) { seen = seen + 1; });");

    auto* toggle = dynamic_cast<Toggle*>(bridge.widget("plain"));
    REQUIRE(toggle != nullptr);
    toggle->on_mouse_down({10.0f, 10.0f});

    CHECK(toggle->is_on());
    CHECK(begins == 0);
    CHECK(store.open_gesture_count() == 0);
}

namespace {

const unsigned char kEmbeddedEditorScript[] =
    "createLabel('status', 'embedded', '');\n"
    "var sidecar = __loadAssetSync__('assets/data.json');\n"
    "createLabel('sidecar', sidecar.ok ? sidecar.text : String(sidecar.status), '');\n";
const unsigned char kEmbeddedEditorSidecar[] = R"({"from":"embedded"})";
const format::EmbeddedEditorFile kEmbeddedEditorFiles[] = {
    {"assets/data.json", kEmbeddedEditorSidecar, sizeof(kEmbeddedEditorSidecar) - 1},
};

format::EditorAssets embedded_editor_assets() {
    format::EditorAssets assets{};
    assets.script_name = "main.js";
    assets.script = kEmbeddedEditorScript;
    assets.script_size = sizeof(kEmbeddedEditorScript) - 1;
    assets.files = kEmbeddedEditorFiles;
    assets.file_count = 1;
    return assets;
}

} // namespace

TEST_CASE("ViewBridge builds the embedded editor the plug-in binary registers",
          "[view_bridge][scripted-ui][editor-assets][embedded]") {
    EditorAssetsScope scope;
    state::StateStore store;
    StubProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);

    // The registration unit of a release build carries the script bytes and
    // no path; every adapter's ViewBridge evaluates them.
    format::register_editor_assets(embedded_editor_assets());
    format::ViewBridge bridge(p, store);
    REQUIRE(bridge.open());
    CHECK(bridge.uses_script_ui());
    REQUIRE(bridge.scripted_ui() != nullptr);
    CHECK(bridge.scripted_ui()->uses_embedded_source());
    CHECK(bridge.scripted_ui()->script_label() == "main.js");
    CHECK(std::string(format::decide_gpu_host(bridge).mode) == "scripted");
    REQUIRE(bridge.scripted_ui()->bridge() != nullptr);
    auto* sidecar = dynamic_cast<view::Label*>(bridge.scripted_ui()->bridge()->widget("sidecar"));
    REQUIRE(sidecar != nullptr);
    CHECK(sidecar->text() == R"({"from":"embedded"})");
    // Persisted stores are keyed by the plug-in, since there is no directory.
    CHECK(bridge.scripted_ui()->bridge()->storage_identity() == "com.acme.stub/main.js");
}

TEST_CASE("ViewBridge honors the dev path only for a hot-reloading editor",
          "[view_bridge][scripted-ui][editor-assets][embedded]") {
    EditorAssetsScope scope;
    const std::string script =
        write_editor_script("pulp-editor-assets-dev-path", "createLabel('status', 'disk', '');\n")
            .string();
    auto assets = embedded_editor_assets();
    assets.script_path = script.c_str();
    format::register_editor_assets(assets);

    state::StateStore store;
    StubProcessor p;
    p.set_state_store(&store);
    p.define_parameters(store);

    SECTION("a hosted editor evaluates the embedded bytes") {
        format::ViewBridge bridge(p, store);
        REQUIRE(bridge.open());
        REQUIRE(bridge.scripted_ui() != nullptr);
        CHECK(bridge.scripted_ui()->uses_embedded_source());
        auto* status = dynamic_cast<view::Label*>(bridge.scripted_ui()->bridge()->widget("status"));
        REQUIRE(status != nullptr);
        CHECK(status->text() == "embedded");
    }
    SECTION("a hot-reloading editor reads the file the dev build points at") {
        format::ViewBridge::Options options;
        options.enable_hot_reload = true;
        format::ViewBridge bridge(p, store, options);
        REQUIRE(bridge.open());
        REQUIRE(bridge.scripted_ui() != nullptr);
        CHECK_FALSE(bridge.scripted_ui()->uses_embedded_source());
        CHECK(bridge.scripted_ui()->script_path() == std::filesystem::path(script));
        auto* status = dynamic_cast<view::Label*>(bridge.scripted_ui()->bridge()->widget("status"));
        REQUIRE(status != nullptr);
        CHECK(status->text() == "disk");
    }
    std::filesystem::remove_all(std::filesystem::path(script).parent_path());
}
