// Bridge animation API tests. Covers the bridge ↔ MotionEngine plumbing
// for setMotionToken, animate(), the Web Animations API surface
// (Element.animate(...) / KeyframeEffect), motion provenance, and the
// pulp-motion-bench harness output.

#include "../core/view/src/widget_bridge/bridge_dispatch.hpp"
#include "support/address_sanitizer_build.hpp"
#include "support/unique_temp_dir.hpp"
#include "support/unoptimised_build.hpp"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <pulp/canvas/canvas.hpp>
#include <pulp/canvas/view_effect.hpp>
#include <pulp/view/asset_manager.hpp>
#include <pulp/view/canvas_widget.hpp>
#include <pulp/view/frame_cost_probe.hpp>
#include <pulp/view/modal.hpp>
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/pointer_dispatch.hpp>
#include <pulp/view/svg_path_widget.hpp>
#include <pulp/view/text_editor.hpp>
#include <pulp/view/theme.hpp>
#include <pulp/view/ui_components.hpp>
#include <pulp/view/widget_bridge.hpp>
#include <pulp/view/widgets.hpp>
#include <pulp/view/window_host.hpp>
#include <thread>
#if __has_include(<sanitizer/asan_interface.h>)
#include <sanitizer/asan_interface.h>
#endif

using namespace pulp::view;
using namespace pulp::state;
using Catch::Matchers::WithinAbs;

static std::string trim_crlf(std::string value) {
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r'))
        value.pop_back();
    return value;
}

static std::string js_single_quoted(std::string value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (char c : value) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\'': out += "\\'"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out += c; break;
        }
    }
    return out;
}

static bool wait_for_async_result(WidgetBridge& bridge, const std::function<bool()>& done) {
#if defined(_WIN32)
    constexpr int attempts = 300;
#else
    constexpr int attempts = 50;
#endif
    for (int i = 0; i < attempts; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        bridge.poll_async_results();
        if (done()) return true;
    }
    return done();
}

// ── Bridge animation API tests ──────────────────────────────────────────────

TEST_CASE("WidgetBridge setMotionToken from JS", "[view][bridge][animation]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    root.set_theme(Theme::dark());
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script("setMotionToken('motion.duration.fast', 0.5)");

    auto val = root.theme().dimension("motion.duration.fast");
    REQUIRE(val.has_value());
    REQUIRE_THAT(val.value(), WithinAbs(0.5, 0.001));
}

TEST_CASE("WidgetBridge getMotionToken from JS", "[view][bridge][animation]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    root.set_theme(Theme::dark());
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    auto result = engine.evaluate("getMotionToken('motion.duration.fast')");
    REQUIRE(result.getWithDefault<double>(0) > 0.0);
}

TEST_CASE("WidgetBridge setVisible from JS", "[view][bridge][animation]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script("createKnob('gain', 10, 10, 48, 48)");
    auto* w = bridge.widget("gain");
    REQUIRE(w->visible());

    bridge.load_script("setVisible('gain', 0)");
    REQUIRE_FALSE(w->visible());

    bridge.load_script("setVisible('gain', 1)");
    REQUIRE(w->visible());
}

TEST_CASE("WidgetBridge removeWidget from JS", "[view][bridge][animation]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script("createKnob('gain', 10, 10, 48, 48)");
    REQUIRE(root.child_count() == 1);
    REQUIRE(bridge.widget("gain") != nullptr);

    bridge.load_script("removeWidget('gain')");
    REQUIRE(root.child_count() == 0);
    REQUIRE(bridge.widget("gain") == nullptr);
}

TEST_CASE("WidgetBridge ComboBox selection survives applyTokenDiff in select handler", "[view][bridge][combo]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    root.set_theme(Theme::dark());
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        createCombo('harmony', '');
        setItems('harmony', ['Monochromatic', 'Analogous', 'Complementary']);
        on('harmony', 'select', function(idx) {
            setSelected('harmony', idx);
            applyTokenDiff('{"colors":{"accent.primary":"#ff0000"}}');
        });
    )");

    auto* combo = dynamic_cast<ComboBox*>(bridge.widget("harmony"));
    REQUIRE(combo != nullptr);
    REQUIRE(combo->selected() == 0);
    auto* original_ptr = combo;

    combo->set_bounds({0, 0, 140, 120});

    MouseEvent open_click;
    open_click.position = {70, 14};
    open_click.is_down = true;
    combo->on_mouse_event(open_click);

    MouseEvent select_click;
    select_click.position = {70, 54};
    select_click.is_down = true;
    combo->on_mouse_event(select_click);

    auto* combo_after = dynamic_cast<ComboBox*>(bridge.widget("harmony"));
    REQUIRE(combo_after == original_ptr);
    REQUIRE(combo_after->selected() == 1);
    REQUIRE(combo_after->selected_text() == "Analogous");
}

TEST_CASE("WidgetBridge setSelected updates ComboBox without firing select handler", "[view][bridge][combo]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    root.set_theme(Theme::dark());
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var select_count = 0;
        createCombo('harmony', '');
        setItems('harmony', ['Monochromatic', 'Analogous', 'Complementary']);
        on('harmony', 'select', function(idx) { select_count++; });
    )");

    auto* combo = dynamic_cast<ComboBox*>(bridge.widget("harmony"));
    REQUIRE(combo != nullptr);
    REQUIRE(combo->selected_text() == "Monochromatic");

    bridge.load_script("setSelected('harmony', 1)");

    REQUIRE(combo->selected() == 1);
    REQUIRE(combo->selected_text() == "Analogous");
    REQUIRE(engine.evaluate("select_count").getWithDefault<int>(-1) == 0);
}

TEST_CASE("WidgetBridge shader and schema APIs apply to knob, fader, and toggle", "[view][bridge][style]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        createKnob('gain', 10, 10, 48, 48);
        createFader('volume', 70, 10, 24, 120, 'vertical');
        createToggle('bypass', 110, 10, 50, 30);
        globalThis.gainShader =
            setWidgetShader('gain', 'half4 main(float2 coord) { return half4(1); }');
        globalThis.volumeShader =
            setWidgetShader('volume', 'half4 main(float2 coord) { return half4(1); }');
        globalThis.bypassShader =
            setWidgetShader('bypass', 'half4 main(float2 coord) { return half4(1); }');
        setWidgetSchema('gain', '{"elements":[{"type":"circle","radius":"20%","color":"accent.primary"}]}');
        setWidgetSchema('volume', '{"elements":[{"type":"rect","cornerRadius":"4","color":"control.fill"}]}');
        setWidgetSchema('bypass', '{"elements":[{"type":"rect","cornerRadius":"10","color":"control.track"}]}');
    )");

    auto* knob = dynamic_cast<Knob*>(bridge.widget("gain"));
    auto* fader = dynamic_cast<Fader*>(bridge.widget("volume"));
    auto* toggle = dynamic_cast<Toggle*>(bridge.widget("bypass"));
    REQUIRE(knob != nullptr);
    REQUIRE(fader != nullptr);
    REQUIRE(toggle != nullptr);

#ifdef PULP_HAS_SKIA
    REQUIRE(engine.evaluate("gainShader.success").getWithDefault<bool>(false));
    REQUIRE(engine.evaluate("volumeShader.success").getWithDefault<bool>(false));
    REQUIRE(engine.evaluate("bypassShader.success").getWithDefault<bool>(false));
    REQUIRE(knob->has_custom_shader());
    REQUIRE(fader->has_custom_shader());
    REQUIRE(toggle->has_custom_shader());
#else
    REQUIRE_FALSE(engine.evaluate("gainShader.success").getWithDefault<bool>(true));
    REQUIRE_FALSE(engine.evaluate("volumeShader.success").getWithDefault<bool>(true));
    REQUIRE_FALSE(engine.evaluate("bypassShader.success").getWithDefault<bool>(true));
    REQUIRE_FALSE(engine.evaluate("gainShader.error").toString().empty());
    REQUIRE_FALSE(engine.evaluate("volumeShader.error").toString().empty());
    REQUIRE_FALSE(engine.evaluate("bypassShader.error").toString().empty());
    REQUIRE_FALSE(knob->has_custom_shader());
    REQUIRE_FALSE(fader->has_custom_shader());
    REQUIRE_FALSE(toggle->has_custom_shader());
#endif
    REQUIRE_FALSE(knob->widget_schema().empty());
    REQUIRE_FALSE(fader->widget_schema().empty());
    REQUIRE_FALSE(toggle->widget_schema().empty());

    bridge.load_script(R"(
        clearWidgetShader('gain');
        clearWidgetShader('volume');
        clearWidgetShader('bypass');
        clearWidgetSchema('gain');
        clearWidgetSchema('volume');
        clearWidgetSchema('bypass');
    )");

    REQUIRE_FALSE(knob->has_custom_shader());
    REQUIRE_FALSE(fader->has_custom_shader());
    REQUIRE_FALSE(toggle->has_custom_shader());
    REQUIRE(knob->widget_schema().empty());
    REQUIRE(fader->widget_schema().empty());
    REQUIRE(toggle->widget_schema().empty());
}

// The ViewEffect system (bloom / vignette / chromatic / custom SkSL) was
// consumed by View::paint_all but had no JS entry point, so app authors could
// not reach it at all. setViewEffect is that entry point.
TEST_CASE("WidgetBridge setViewEffect installs, clears, and rejects bad shaders",
          "[view][bridge][style][effect]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 200, 200});
    root.set_theme(Theme::dark());
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    // Install a bloom effect from JS on the root view.
    auto r1 = engine.evaluate(
        R"(setViewEffect('', '{"type":"bloom","intensity":0.7,"threshold":0.8,"radius":10}'))");
    REQUIRE(r1["success"].getWithDefault<bool>(false));
    REQUIRE(root.effect() != nullptr);

    // Painting the view emits the bloom compositing layer (WI-1 records it).
    {
        pulp::canvas::RecordingCanvas rc;
        root.paint_all(rc);
        REQUIRE(rc.count(pulp::canvas::DrawCommand::Type::save_layer_bloom) >= 1);
    }

    // Clearing with JSON null removes the effect.
    auto r2 = engine.evaluate("setViewEffect('', 'null')");
    REQUIRE(r2["success"].getWithDefault<bool>(false));
    REQUIRE(root.effect() == nullptr);

    // An array installs an EffectChain (one layer per effect).
    auto r3 = engine.evaluate(
        R"(setViewEffect('', '[{"type":"blur","radius":4},{"type":"vignette","intensity":0.6}]'))");
    REQUIRE(r3["success"].getWithDefault<bool>(false));
    REQUIRE(root.effect() != nullptr);

    // An unknown effect type is rejected with an error and leaves the effect
    // unchanged (still the chain).
    auto rbad = engine.evaluate(R"(setViewEffect('', '{"type":"bogus"}'))");
    REQUIRE_FALSE(rbad["success"].getWithDefault<bool>(true));
    REQUIRE_FALSE(rbad["error"].toString().empty());
    REQUIRE(root.effect() != nullptr);

#ifdef PULP_HAS_SKIA
    // An invalid SkSL post-effect is compiled at install time and rejected;
    // the previously-installed effect is untouched.
    auto rsksl_bad = engine.evaluate(
        R"(setViewEffect('', '{"type":"sksl","source":"not valid sksl {{{"}'))");
    REQUIRE_FALSE(rsksl_bad["success"].getWithDefault<bool>(true));
    REQUIRE_FALSE(rsksl_bad["error"].toString().empty());
    REQUIRE(root.effect() != nullptr);

    // A valid SkSL post-effect (declares `uniform shader content`) installs.
    auto rsksl_ok = engine.evaluate(
        R"(setViewEffect('', '{"type":"sksl","source":"uniform shader content; half4 main(float2 xy){ return content.eval(xy); }"}'))");
    REQUIRE(rsksl_ok["success"].getWithDefault<bool>(false));
    REQUIRE(root.effect() != nullptr);

    // The sksl descriptor's ARBITRARY named uniforms and composite blend mode
    // must reach the installed effect (not just the fixed vocabulary).
    auto rsksl_full = engine.evaluate(
        R"(setViewEffect('', '{"type":"sksl","source":"uniform shader content; uniform float boost; half4 main(float2 xy){ return content.eval(xy) * boost; }","uniforms":{"boost":2.0},"blend":"lighter"}'))");
    REQUIRE(rsksl_full["success"].getWithDefault<bool>(false));
    auto eff = std::dynamic_pointer_cast<pulp::canvas::SkslPostEffect>(root.effect());
    REQUIRE(eff != nullptr);
    REQUIRE(eff->blend_mode == pulp::canvas::Canvas::BlendMode::lighter);
    REQUIRE(eff->uniforms.size() == 1);
    REQUIRE(eff->uniforms[0].name == "boost");
    REQUIRE(eff->uniforms[0].v[0] == 2.0f);
#endif
}

TEST_CASE("WidgetBridge Lottie APIs store state on knob, fader, and toggle", "[view][bridge][style]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        createKnob('gain', 10, 10, 48, 48);
        createFader('volume', 70, 10, 24, 120, 'vertical');
        createToggle('bypass', 110, 10, 50, 30);
        setWidgetLottie('gain', '{"v":"5.5.2"}');
        setWidgetLottie('volume', '{"v":"5.5.2"}');
        setWidgetLottie('bypass', '{"v":"5.5.2"}');
        seekWidgetLottie('gain', 0.25);
        seekWidgetLottie('volume', 0.5);
        seekWidgetLottie('bypass', 0.75);
    )");

    auto* knob = dynamic_cast<Knob*>(bridge.widget("gain"));
    auto* fader = dynamic_cast<Fader*>(bridge.widget("volume"));
    auto* toggle = dynamic_cast<Toggle*>(bridge.widget("bypass"));
    REQUIRE(knob != nullptr);
    REQUIRE(fader != nullptr);
    REQUIRE(toggle != nullptr);

    REQUIRE(knob->lottie_json() == "{\"v\":\"5.5.2\"}");
    REQUIRE(fader->lottie_json() == "{\"v\":\"5.5.2\"}");
    REQUIRE(toggle->lottie_json() == "{\"v\":\"5.5.2\"}");
    REQUIRE_THAT(knob->lottie_time(), WithinAbs(0.25f, 0.001f));
    REQUIRE_THAT(fader->lottie_time(), WithinAbs(0.5f, 0.001f));
    REQUIRE_THAT(toggle->lottie_time(), WithinAbs(0.75f, 0.001f));
}

TEST_CASE("WidgetBridge import/export design tokens and AI CLI are scriptable", "[view][bridge][style]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    root.set_theme(Theme::dark());
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        importDesignTokens('{"accent":{"primary":{"$value":"#ff0000"}},"spacing":{"md":{"$value":"12"}}}');
        setAICli('echo test-ai');
    )");

    REQUIRE(root.theme().color("accent.primary").has_value());
    REQUIRE(root.theme().color("accent.primary").value() == color_from_hex(0xFF0000));
    REQUIRE(root.theme().dimension("spacing.md").has_value());
    REQUIRE(root.theme().dimension("spacing.md").value() == 12.0f);
    REQUIRE(engine.evaluate("getAICli()").toString() == "echo test-ai");

    auto exported = engine.evaluate("exportDesignTokens()").toString();
    REQUIRE(exported.find("accent") != std::string::npos);
    REQUIRE(exported.find("#ff0000") != std::string::npos);
}

TEST_CASE("WidgetBridge compileShader accepts standard widget-uniform SkSL", "[view][bridge][style]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var shader_compile = compileShader(`uniform float2 resolution;
uniform float value;
layout(color) uniform float4 accentColor;
layout(color) uniform float4 fillColor;
half4 main(float2 coord) {
  float2 uv = coord / resolution;
  float glow = smoothstep(0.9, 0.2, length(uv - float2(0.5)));
  half3 color = mix(fillColor.rgb, accentColor.rgb, half(value));
  return half4(color * half(glow), half(glow));
}`);
    )");

    const auto success = engine.evaluate("shader_compile.success").getWithDefault<bool>(false);
    const auto error = engine.evaluate("shader_compile.error").toString();

#ifdef PULP_HAS_SKIA
    REQUIRE(success);
    REQUIRE(error.empty());
#else
    REQUIRE_FALSE(success);
    REQUIRE(error == "Skia not available — shader compilation requires GPU build");
#endif
}

TEST_CASE("WidgetBridge execAsync returns results without blocking the caller", "[view][bridge][async]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    const std::string async_cmd =
#if defined(_WIN32)
        "powershell -NoProfile -Command \"[Console]::Out.Write('hello async')\"";
#else
        "printf 'hello async'";
#endif

    bridge.load_script(
        "var async_result = '';\n"
        "on('__async-test__', 'result', function(value) { async_result = value; });\n"
        "execAsync('" + js_single_quoted(async_cmd) + "', '__async-test__');\n");

    REQUIRE(wait_for_async_result(bridge, [&] {
        return trim_crlf(engine.evaluate("async_result").toString()) == "hello async";
    }));
    REQUIRE(trim_crlf(engine.evaluate("async_result").toString()) == "hello async");
}

TEST_CASE("WidgetBridge requestAnimationFrame callbacks continue during poll loop", "[view][bridge][async]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var frame_count = 0;
        function tick() {
            frame_count++;
            if (frame_count < 3) window.requestAnimationFrame(tick);
        }
        window.requestAnimationFrame(tick);
    )");

    bridge.poll_async_results();
    REQUIRE(engine.evaluate("frame_count").getWithDefault<int>(-1) >= 1);

    for (int i = 0; i < 10; ++i) {
        bridge.poll_async_results();
        if (engine.evaluate("frame_count").getWithDefault<int>(-1) >= 3)
            break;
    }

    REQUIRE(engine.evaluate("frame_count").getWithDefault<int>(-1) == 3);
}

TEST_CASE("WidgetBridge native message dispatch is typed and defers requestAnimationFrame",
          "[view][bridge][async]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);
    int repaint_requests = 0;
    bridge.set_repaint_callback([&] { ++repaint_requests; });

    engine.evaluate(R"(
        globalThis.dispatch_raf_count = 0;
        globalThis.dispatch_microtask_count = 0;
        globalThis.acceptNativeMessage = function(type, payload, id) {
            globalThis.dispatch_type = type;
            globalThis.dispatch_payload = payload;
            globalThis.dispatch_id = id;
            Promise.resolve().then(function() { dispatch_microtask_count++; });
            window.requestAnimationFrame(function() { dispatch_raf_count++; });
        };
    )");

    auto payload = choc::value::createObject("NativeMessagePayload");
    payload.addMember("revision", choc::value::createInt32(17));
    payload.addMember("label", choc::value::createString("typed payload"));
    bridge.dispatch_native_message(
        "acceptNativeMessage", "processing_state_live", payload,
        "test-source", "test native message dispatch");

    REQUIRE(engine.evaluate("dispatch_type").toString()
            == "processing_state_live");
    REQUIRE(engine.evaluate("dispatch_payload.revision")
                .getWithDefault<int>(-1) == 17);
    REQUIRE(engine.evaluate("dispatch_payload.label").toString()
            == "typed payload");
    REQUIRE(engine.evaluate("dispatch_id").toString() == "test-source");
    REQUIRE(engine.evaluate("dispatch_microtask_count")
                .getWithDefault<int>(-1) == 1);
    REQUIRE(engine.evaluate("dispatch_raf_count").getWithDefault<int>(-1) == 0);
    REQUIRE(repaint_requests == 1);

    bridge.poll_async_results();
    REQUIRE(engine.evaluate("dispatch_raf_count").getWithDefault<int>(-1) == 1);

    engine.evaluate(R"(
        globalThis.acceptNativeMessageWithoutFrame = function(type, payload, id) {
            globalThis.dispatch_without_frame = payload.revision;
        };
    )");
    const auto repaint_requests_before_fallback = repaint_requests;
    bridge.dispatch_native_message(
        "acceptNativeMessageWithoutFrame", "processing_state_live", payload,
        "test-source", "test native message dispatch fallback");
    REQUIRE(engine.evaluate("dispatch_without_frame").getWithDefault<int>(-1)
            == 17);
    REQUIRE(repaint_requests == repaint_requests_before_fallback + 1);
}

namespace {
// An editor that its owner closes when the script calls closeEditor(). The
// bridge, its engine and then the root are destroyed when the call that the
// script runs in has returned. Until then nothing may look at the root: in an
// AddressSanitizer build reading it is an error.
struct ClosableEditor {
    std::unique_ptr<ScriptEngine> engine = std::make_unique<ScriptEngine>();
    std::unique_ptr<View> root = std::make_unique<View>();
    StateStore store;
    std::unique_ptr<WidgetBridge> bridge;
    int closes = 0;
    int repaints = 0;

    explicit ClosableEditor(const std::string& script) {
        root->set_bounds({0, 0, 400, 300});
        root->set_theme(Theme::dark());
        bridge = std::make_unique<WidgetBridge>(*engine, *root, store);
        engine->register_function("closeEditor", [this](choc::javascript::ArgumentList) {
            close();
            return choc::value::Value();
        });
        bridge->load_script("createCol('page', '');" + script);
        bridge->set_repaint_callback([this] { ++repaints; });
    }
    // Takes the views out early, so that the close itself marks no damage.
    void take_views_out() {
        bridge->force_retire_root_for_owner_teardown();
    }
    void close() {
        ++closes;
        take_views_out();
        bridge->cut_off_from_owner();
#ifdef ASAN_POISON_MEMORY_REGION // does nothing without the sanitizer
        ASAN_POISON_MEMORY_REGION(root.get(), sizeof(View));
        EditorCallScope::release(std::shared_ptr<void>(
            root.get(), [](void* view) { ASAN_UNPOISON_MEMORY_REGION(view, sizeof(View)); }));
#endif
        // The bridge first: its destructor still uses the root.
        EditorCallScope::release(std::move(bridge));
        EditorCallScope::release(std::move(engine));
        EditorCallScope::release(std::move(root));
    }
    void check_closed() const {
        CHECK(closes == 1);
        CHECK(repaints == 0);
        CHECK(root == nullptr);
        CHECK(bridge == nullptr);
        CHECK(engine == nullptr);
    }
};
} // namespace

TEST_CASE("a native message's receiver may close the editor",
          "[view][bridge][native-message][lifetime]") {
    ClosableEditor editor(R"(
        globalThis.restyleAndClose = function() { setBackground('page', '#ff0000'); closeEditor(); };
        globalThis.onlyClose = function() { closeEditor(); };
    )");
    const auto payload = choc::value::createObject("Tick");
    SECTION("after a change to the views") {
        editor.bridge->dispatch_native_message("restyleAndClose", "tick", payload);
    }
    SECTION("without a change to the views") {
        editor.take_views_out();
        editor.bridge->dispatch_native_message("onlyClose", "tick", payload);
    }
    SECTION("and a second message in the same call reaches nobody") {
        const EditorCallScope call;
        WidgetBridge& bridge = *editor.bridge;
        bridge.dispatch_native_message("restyleAndClose", "tick", payload);
        bridge.dispatch_native_message("restyleAndClose", "tick", payload);
    }
    editor.check_closed();
}

TEST_CASE("a polled callback may close the editor",
          "[view][bridge][native-message][async-result][lifetime]") {
    SECTION("a result") {
        ClosableEditor editor(R"(
            __callbacks__['ready:result'] = function() { closeEditor(); };
            queryIndexBuild('lib', ['a', 'b'], 'ready');
        )");
        for (int i = 0; i < 400 && editor.bridge != nullptr; ++i) {
            editor.bridge->poll_async_results();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        editor.check_closed();
    }
    SECTION("a frame callback") {
        ClosableEditor editor("");
        // After the load, which runs the frame callbacks of its own script.
        editor.engine->evaluate("requestAnimationFrame(function() { closeEditor(); }); void 0");
        editor.take_views_out();
        editor.repaints = 0;
        editor.bridge->poll_async_results();
        editor.check_closed();
    }
}

// pulp #1412 — host idle pump must drain timers, not just rAF + async results.
//
// The platform host idle entry point (Mac CVDisplayLink, iOS CADisplayLink,
// Android AChoreographer) is the only thing that drives the bridge per
// vsync when no input event fires. PRs #1400/#1404/#1405 wired the host
// idle to call poll_async_results(), which only drains async-shell
// results and rAF frame callbacks — NOT setTimeout / setInterval. The
// fix routes the host idle through poll_async_results() AND
// service_frame_callbacks() so timers also fire. These tests exercise
// the combined "host idle pump" pattern directly.

namespace {
// Mirrors what the host idle paths now do per-vsync:
//   ScriptedUiSession::poll() → bridge.poll_async_results()
//                              + bridge.service_frame_callbacks()
//   Android android_render_frame() → same pair.
inline void host_idle_pump(WidgetBridge& bridge) {
    bridge.poll_async_results();
    bridge.service_frame_callbacks();
}
}  // namespace

TEST_CASE("WidgetBridge host idle pump fires setTimeout callbacks",
          "[view][bridge][issue-1412]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var fired = 0;
        setTimeout(function () { fired += 1; }, 50);
    )");

    // Before the deadline, the timer must not fire even after several
    // host idle pumps.
    host_idle_pump(bridge);
    REQUIRE(engine.evaluate("fired").getWithDefault<int>(-1) == 0);

    // Walk past the 50ms deadline with the same per-vsync pump the
    // host idle paths run. With only poll_async_results() this loop
    // would never fire `fired += 1` — that's the #1412 bug.
    for (int i = 0; i < 60; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        host_idle_pump(bridge);
        if (engine.evaluate("fired").getWithDefault<int>(-1) >= 1)
            break;
    }

    REQUIRE(engine.evaluate("fired").getWithDefault<int>(-1) == 1);
}

TEST_CASE("WidgetBridge host idle pump fires setInterval callbacks repeatedly",
          "[view][bridge][issue-1412]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var hits = 0;
        var id = setInterval(function () {
            hits += 1;
            if (hits >= 3) clearInterval(id);
        }, 50);
    )");

    // Pump on the same cadence the host idle would, walking ~250ms
    // simulated wall time so the interval re-arms ~3 times.
    for (int i = 0; i < 200; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        host_idle_pump(bridge);
        if (engine.evaluate("hits").getWithDefault<int>(-1) >= 3)
            break;
    }

    REQUIRE(engine.evaluate("hits").getWithDefault<int>(-1) >= 3);
}

// Script time follows an injected clock: a harness that drives frames from a
// fixed schedule gets timers that fire on the frame whose time passes their
// deadline, never on how long the machine took to render.
TEST_CASE("WidgetBridge script timers and performance.now follow an injected time source",
          "[view][bridge][time-source]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    const auto base = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
    auto fake_now = base;
    bridge.set_time_source([&fake_now] { return fake_now; });
    const auto advance = [&](int ms) { fake_now += std::chrono::milliseconds(ms); };

    bridge.load_script(R"(
        var fired = 0;
        var hits = 0;
        var t0 = performance.now();
        setTimeout(function () { fired += 1; }, 50);
        var id = setInterval(function () { hits += 1; if (hits >= 3) clearInterval(id); }, 20);
    )");
    REQUIRE(engine.evaluate("t0").getWithDefault<double>(-1.0) == 0.0);

    // Real time passing does not move script time.
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    host_idle_pump(bridge);
    CHECK(engine.evaluate("fired").getWithDefault<int>(-1) == 0);
    CHECK(engine.evaluate("hits").getWithDefault<int>(-1) == 0);

    advance(49);
    host_idle_pump(bridge);
    CHECK(engine.evaluate("fired").getWithDefault<int>(-1) == 0);
    // One flush fires an overdue interval once and re-arms it past now (60).
    CHECK(engine.evaluate("hits").getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("performance.now()").getWithDefault<double>(-1.0) == 49.0);

    advance(1); // exactly the 50 ms deadline
    host_idle_pump(bridge);
    CHECK(engine.evaluate("fired").getWithDefault<int>(-1) == 1);

    advance(10); // 60 ms: the re-armed interval
    host_idle_pump(bridge);
    CHECK(engine.evaluate("hits").getWithDefault<int>(-1) == 2);
    advance(100); // third tick, then cleared
    host_idle_pump(bridge);
    advance(100);
    host_idle_pump(bridge);
    CHECK(engine.evaluate("hits").getWithDefault<int>(-1) == 3);
    CHECK(engine.evaluate("fired").getWithDefault<int>(-1) == 1);
}

TEST_CASE("WidgetBridge performance.now origin is per bridge", "[view][bridge][time-source]") {
    ScriptEngine engine_a;
    ScriptEngine engine_b;
    View root_a;
    View root_b;
    StateStore store;
    WidgetBridge a(engine_a, root_a, store);
    auto clock = std::chrono::steady_clock::time_point{} + std::chrono::hours(2);
    a.set_time_source([&clock] { return clock; });
    clock += std::chrono::milliseconds(500);
    WidgetBridge b(engine_b, root_b, store);
    b.set_time_source([&clock] { return clock; });
    CHECK(engine_a.evaluate("performance.now()").getWithDefault<double>(-1.0) == 500.0);
    CHECK(engine_b.evaluate("performance.now()").getWithDefault<double>(-1.0) == 0.0);
}

TEST_CASE("WidgetBridge host idle pump drains rAF + setTimeout in same call",
          "[view][bridge][issue-1412]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var raf_count = 0;
        var timer_count = 0;
        window.requestAnimationFrame(function () { raf_count += 1; });
        // 0ms timeout: deadline already in the past by the time the
        // host idle pump runs, so it must fire on the first pump.
        setTimeout(function () { timer_count += 1; }, 0);
    )");

    // A single host idle pump must drain BOTH the rAF callback (via
    // poll_async_results → __flushFrames__) AND the expired timer
    // (via service_frame_callbacks → __flushTimers__).
    host_idle_pump(bridge);

    REQUIRE(engine.evaluate("raf_count").getWithDefault<int>(-1) == 1);
    REQUIRE(engine.evaluate("timer_count").getWithDefault<int>(-1) == 1);
}

TEST_CASE("WidgetBridge runs frame and timer callbacks inside the UI batching hook",
          "[view][bridge][editor-open]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    // A stand-in for React's batchedUpdates: it records how deep inside a
    // batch each callback ran. A frame callback whose state updates should
    // commit once must run at depth 1.
    bridge.load_script(R"(
        var batch_depth = 0;
        var batches = 0;
        globalThis.__pulpBatchUpdates__ = function (fn, arg) {
            batch_depth += 1; batches += 1;
            try { return fn(arg); } finally { batch_depth -= 1; }
        };
        var raf_depth = -1, raf_arg = -1, timer_depth = -1;
        window.requestAnimationFrame(function (now) {
            raf_depth = batch_depth; raf_arg = typeof now;
        });
        setTimeout(function () { timer_depth = batch_depth; }, 0);
    )");
    host_idle_pump(bridge);

    CHECK(engine.evaluate("raf_depth").getWithDefault<int>(-2) == 1);
    // The frame timestamp still reaches the callback through the hook.
    CHECK(engine.evaluate("raf_arg").toString() == "number");
    CHECK(engine.evaluate("timer_depth").getWithDefault<int>(-2) == 1);
    CHECK(engine.evaluate("batches").getWithDefault<int>(-1) == 2);
}

TEST_CASE("WidgetBridge frame and timer callbacks run unbatched without a hook",
          "[view][bridge][editor-open]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var raf_ran = 0, timer_ran = 0;
        window.requestAnimationFrame(function () { raf_ran += 1; });
        setTimeout(function () { timer_ran += 1; }, 0);
    )");
    host_idle_pump(bridge);

    CHECK(engine.evaluate("raf_ran").getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("timer_ran").getWithDefault<int>(-1) == 1);
}

// A stand-in for React's batchedUpdates that counts how many batches opened
// and how deep inside one each listener ran. A native event whose handlers
// make several state updates must run them inside exactly one batch.
static constexpr const char* kCountingBatchHook = R"(
    var batch_depth = 0;
    var batches = 0;
    globalThis.__pulpBatchUpdates__ = function (fn, arg) {
        batch_depth += 1; batches += 1;
        try { return fn(arg); } finally { batch_depth -= 1; }
    };
)";

TEST_CASE("WidgetBridge runs a native widget event inside one UI batch",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(kCountingBatchHook);
    bridge.load_script(R"(
        var seen = [];
        on('w1', 'click', function () {
            seen.push(batch_depth + '/' + __pulpDispatchDepth__);
            if (seen.length === 1) __dispatch__('w1', 'click', {});
        });
    )");

    dispatch_event(engine, "w1", "click", "{}");

    // The handler ran inside the hook, and the dispatch it made from inside
    // itself joined that batch (dispatch depth 2) instead of opening another.
    CHECK(engine.evaluate("seen.join(',')").toString() == "1/1,1/2");
    CHECK(engine.evaluate("batches").getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("__pulpDispatchDepth__").getWithDefault<int>(-1) == 0);
}

TEST_CASE("WidgetBridge reports a handler error even without a dispatch hook",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    // No __dispatchError__ is installed, the case that used to drop the error.
    bridge.load_script(R"(
        on('w1', 'click', function () { throw new RangeError('handler boom'); });
    )");
    REQUIRE(engine.evaluate("typeof __dispatchError__").toString() == "undefined");

    dispatch_event(engine, "w1", "click", "{}");

    CHECK(engine.evaluate("__pulpDispatchErrorCount__").getWithDefault<int>(-1) == 1);
    // The report keeps the error's own message, not only its stack frames.
    CHECK(engine.evaluate("__pulpLastDispatchError__.indexOf('RangeError: handler boom') === 0")
              .getWithDefault<bool>(false));

    // With a hook installed, the hook receives the same text.
    bridge.load_script(R"(
        var hooked = '';
        globalThis.__dispatchError__ = function (id, ev, text) { hooked = id + '|' + ev + '|' + text; };
    )");
    dispatch_event(engine, "w1", "click", "{}");
    CHECK(engine.evaluate("__pulpDispatchErrorCount__").getWithDefault<int>(-1) == 2);
    CHECK(engine.evaluate("hooked.indexOf('w1|click|RangeError: handler boom') === 0")
              .getWithDefault<bool>(false));
}

TEST_CASE("WidgetBridge reports an after-dispatch hook error even without a dispatch hook",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    // The UI framework's post-commit hook throws, and no __dispatchError__ is
    // installed: the error must still be counted and keep its message.
    bridge.load_script(R"(
        on('w1', 'click', function () {});
        globalThis.__pulpAfterDiscreteDispatch__ = function () { throw new RangeError('hook boom'); };
    )");
    REQUIRE(engine.evaluate("typeof __dispatchError__").toString() == "undefined");

    dispatch_event(engine, "w1", "click", "{}");

    CHECK(engine.evaluate("__pulpDispatchErrorCount__").getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("__pulpLastDispatchError__.indexOf('RangeError: hook boom') === 0")
              .getWithDefault<bool>(false));
}

TEST_CASE("WidgetBridge reports a thrown value that has no toString",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        on('w1', 'click', function () { throw Object.create(null); });
    )");
    dispatch_event(engine, "w1", "click", "{}");

    // String() on a null-prototype object throws; the report must not.
    CHECK(engine.evaluate("__pulpDispatchErrorCount__").getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("__pulpLastDispatchError__").toString() == "[object Object]");
}

TEST_CASE("WidgetBridge prints a repeating handler error once per hundred repeats",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var printed = [];
        globalThis.console = globalThis.console || {};
        console.error = function (text) { printed.push(String(text)); };
        on('w1', 'pointermove', function () { throw new Error('move boom'); });
        on('w2', 'pointermove', function () { throw new Error('other boom'); });
    )");
    for (int i = 0; i < 250; ++i)
        dispatch_event(engine, "w1", "pointermove", "{}");

    // Every error is counted; the console sees the first, then every 100th
    // repeat with how many it stood for.
    CHECK(engine.evaluate("__pulpDispatchErrorCount__").getWithDefault<int>(-1) == 250);
    CHECK(engine.evaluate("printed.length").getWithDefault<int>(-1) == 3);
    CHECK(engine.evaluate("printed[2].indexOf('(repeated 200 more times)') > 0")
              .getWithDefault<bool>(false));

    // A different error prints at once.
    dispatch_event(engine, "w2", "pointermove", "{}");
    CHECK(engine.evaluate("printed.length").getWithDefault<int>(-1) == 4);
    CHECK(engine.evaluate("printed[3].indexOf('other boom') > 0").getWithDefault<bool>(false));
}

TEST_CASE("WidgetBridge runs a nested dispatch without another batch frame",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(kCountingBatchHook);
    bridge.load_script(R"(
        var inner_stack = '';
        on('w1', 'click', function () { __dispatch__('w2', 'click', {}); });
        on('w2', 'click', function () { inner_stack = new Error('probe').stack; });
    )");

    dispatch_event(engine, "w1", "click", "{}");

    // Only the outermost dispatch goes through the batch runner; the nested
    // one joins the open batch directly, so a nested chain stays shallow.
    CHECK(engine.evaluate("inner_stack.split('__pulpRunDispatchBatch__').length - 1")
              .getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("batches").getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("__pulpDispatchDepth__").getWithDefault<int>(-1) == 0);

    // A nested dispatch whose own body throws is contained and reported like
    // the batched path, and the depth unwinds.
    bridge.load_script(R"(
        var errors_before = __pulpDispatchErrorCount__;
        var saved = __pulpDispatchUnbatched__;
        on('w3', 'click', function () {
            __pulpDispatchUnbatched__ = function () { throw new Error('body boom'); };
            try { __dispatch__('w4', 'click', {}); } finally { __pulpDispatchUnbatched__ = saved; }
            globalThis.after_nested = true;
        });
    )");
    dispatch_event(engine, "w3", "click", "{}");
    CHECK(engine.evaluate("after_nested === true").getWithDefault<bool>(false));
    CHECK(engine.evaluate("__pulpDispatchErrorCount__ - errors_before").getWithDefault<int>(-1) ==
          1);
    CHECK(engine.evaluate("__pulpLastDispatchError__.indexOf('Error: body boom') === 0")
              .getWithDefault<bool>(false));
    CHECK(engine.evaluate("__pulpDispatchDepth__").getWithDefault<int>(-1) == 0);
}

TEST_CASE("WidgetBridge keeps the propagation level a batched handler returns",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(kCountingBatchHook);
    bridge.load_script(R"(
        var runs = 0;
        on('w1', 'pointerdown', function () {
            runs += 1;
            return { __pulpEventPropagation: 1 };
        });
    )");

    // stopPropagation's level comes back out of the batch.
    CHECK(engine.evaluate("__dispatchCallbackOnly__('w1', 'pointerdown', {})")
              .getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("batches").getWithDefault<int>(-1) == 1);

    // Through the C++ entry the level is remembered against the dispatch
    // token, so a second delivery of the same native event reports it without
    // running the handler again.
    const auto alive = std::make_shared<BridgeCallbackState>(nullptr);
    dispatch_callback_only(alive, &engine, "w1", "pointerdown", "{__pulpDispatchToken: 7}");
    CHECK(engine.evaluate("runs").getWithDefault<int>(-1) == 2);
    CHECK(engine.evaluate("batches").getWithDefault<int>(-1) == 2);
    CHECK(engine
              .evaluate("__dispatchCallbackOnly__('w1', 'pointerdown', "
                        "{__pulpDispatchToken: 7})")
              .getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("runs").getWithDefault<int>(-1) == 2);
}

TEST_CASE("WidgetBridge fans window and document listeners out inside the event batch",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(kCountingBatchHook);
    bridge.load_script(R"(
        var fanout = [];
        window.addEventListener('keydown', function () {
            fanout.push('window:' + batch_depth + '/' + __pulpDispatchDepth__);
        });
        document.addEventListener('mousedown', function () {
            fanout.push('document:' + batch_depth + '/' + __pulpDispatchDepth__);
        });
    )");

    dispatch_event(engine, "__global__", "keydown", "{}");
    dispatch_event(engine, "document", "mousedown", "{}");

    CHECK(engine.evaluate("fanout.join(',')").toString() == "window:1/1,document:1/1");
    CHECK(engine.evaluate("batches").getWithDefault<int>(-1) == 2);
}

TEST_CASE("WidgetBridge runs the after-dispatch hook once the outermost batch returns",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(kCountingBatchHook);
    bridge.load_script(R"(
        var after = [];
        globalThis.__pulpAfterDiscreteDispatch__ = function (id, eventName) {
            after.push(id + ':' + eventName + ':' + batch_depth + '/' + __pulpDispatchDepth__);
        };
        on('w1', 'click', function () {
            if (after.length === 0) __dispatch__('w1', 'click', {});
        });
    )");

    dispatch_event(engine, "w1", "click", "{}");

    // Once for the outer dispatch, after its batch closed; the dispatch made
    // from inside the handler did not run it.
    CHECK(engine.evaluate("after.join(',')").toString() == "w1:click:0/0");
    CHECK(engine.evaluate("batches").getWithDefault<int>(-1) == 1);
}

// Checks why a self-recursive dispatch stopped. The bridge's own depth cap must
// have ended it with runs == cap. The engine's stack check may end it sooner
// only under AddressSanitizer or at -O0, whose larger frames can exhaust the
// stack before the cap, and only when the engine reports a stack overflow. A
// bridge cap that fires early is a bug and must still fail, whatever the build.
// Measured at -O0 with the 1 MB stack limit: a __dispatch__ recursion stops at
// 9 and a __dispatchCallbackOnly__ one at 12, against the cap of 32 that an
// optimised build reaches and must keep reaching.
static void check_depth_cap_stop(ScriptEngine& engine, int runs, int cap) {
    const bool bridge_capped =
        engine.evaluate("__pulpLastDispatchError__.indexOf('dispatch nested more than') >= 0")
            .getWithDefault<bool>(false);
    const bool stack_overflow =
        engine.evaluate("__pulpLastDispatchError__.indexOf('stack overflow') >= 0")
            .getWithDefault<bool>(false);
    CHECK((bridge_capped || stack_overflow));
#if !defined(_WIN32)
    // The stack holds the whole cap here, so the cap is what ended it.
    if (bridge_capped || !(pulp::test::kAddressSanitizerBuild || pulp::test::kUnoptimisedBuild))
        CHECK(runs == cap);
    else
        CHECK(runs < cap);
#else
    (void)runs;
    (void)cap;
#endif
}

TEST_CASE("WidgetBridge refuses a dispatch nested past the depth cap and reports it",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(kCountingBatchHook);
    bridge.load_script(R"(
        var runs = 0;
        var errors_before = __pulpDispatchErrorCount__;
        on('w1', 'click', function () {
            runs += 1;
            __dispatch__('w1', 'click', {});
        });
    )");

    // A handler that re-dispatches its own event would otherwise recurse until
    // the engine's stack check (absent under MSVC) stops it. The cap ends it
    // first where the stack allows the whole cap; where the C stack is smaller
    // (MSVC frames are larger) the engine's own check ends it sooner. Either
    // way the recursion is bounded, reported once, and fully unwound.
    dispatch_event(engine, "w1", "click", "{}");

    const int runs = engine.evaluate("runs").getWithDefault<int>(-1);
    const int cap = engine.evaluate("__pulpMaxDispatchDepth__").getWithDefault<int>(-2);
    CHECK(runs >= 8);
    CHECK(runs <= cap);
    check_depth_cap_stop(engine, runs, cap);
    CHECK(engine.evaluate("__pulpDispatchErrorCount__ - errors_before").getWithDefault<int>(-1) >=
          1);
    CHECK(engine.evaluate("__pulpDispatchDepth__").getWithDefault<int>(-1) == 0);
}

TEST_CASE("WidgetBridge refuses a callback-only dispatch nested past the depth cap",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(kCountingBatchHook);
    bridge.load_script(R"(
        var runs = 0;
        var errors_before = __pulpDispatchErrorCount__;
        on('w1', 'pointerdown', function () {
            runs += 1;
            __dispatchCallbackOnly__('w1', 'pointerdown', {});
        });
    )");

    // The callback-only entry has its own depth guard; self-recursion through
    // it must be bounded, reported, and fully unwound like the __dispatch__ path.
    engine.evaluate("__dispatchCallbackOnly__('w1', 'pointerdown', {})");

    const int runs = engine.evaluate("runs").getWithDefault<int>(-1);
    const int cap = engine.evaluate("__pulpMaxDispatchDepth__").getWithDefault<int>(-2);
    CHECK(runs >= 8);
    CHECK(runs <= cap);
    check_depth_cap_stop(engine, runs, cap);
    CHECK(engine.evaluate("__pulpDispatchErrorCount__ - errors_before").getWithDefault<int>(-1) >=
          1);
    CHECK(engine
              .evaluate("__pulpLastDispatchError__.indexOf('dispatch nested more than') >= 0 || "
                        "__pulpLastDispatchError__.indexOf('stack overflow') >= 0")
              .getWithDefault<bool>(false));
    CHECK(engine.evaluate("__pulpDispatchDepth__").getWithDefault<int>(-1) == 0);
}

TEST_CASE("WidgetBridge after-dispatch value write does not dispatch the change again",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        createKnob('k');
        setValue('k', 0.5);
        var changes = 0;
        on('k', 'change', function () { changes += 1; });
        globalThis.__pulpAfterDiscreteDispatch__ = function (id) { setValue(id, 0.5); };
    )");
    auto* knob = dynamic_cast<Knob*>(bridge.widget("k"));
    REQUIRE(knob != nullptr);

    // A user edit: the knob moves and reports it, and the hook puts the
    // committed value back.
    knob->set_value(0.8f);
    REQUIRE(knob->on_change);
    knob->on_change(0.8f);

    CHECK(knob->value() == Catch::Approx(0.5f));
    CHECK(engine.evaluate("changes").getWithDefault<int>(-1) == 1);
}

TEST_CASE("WidgetBridge native widget events run unbatched without a hook",
          "[view][bridge][event-batch]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var clicks = 0;
        on('w1', 'click', function () { clicks += 1; });
    )");
    dispatch_event(engine, "w1", "click", "{}");

    CHECK(engine.evaluate("clicks").getWithDefault<int>(-1) == 1);
    CHECK(engine.evaluate("__pulpDispatchDepth__").getWithDefault<int>(-1) == 0);
}

TEST_CASE("WidgetBridge poll_async_results alone does NOT fire setTimeout (regression guard)",
          "[view][bridge][issue-1412]") {
    // This test is the inverse of the fix: it asserts the historical
    // behavior that was the actual #1412 bug. It documents WHY the
    // host idle pump can't be just poll_async_results().
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var fired = 0;
        setTimeout(function () { fired += 1; }, 0);
    )");

    // Pump only poll_async_results several times across enough wall
    // time that a 0ms timer would have fired if it were drained.
    for (int i = 0; i < 20; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        bridge.poll_async_results();
    }

    REQUIRE(engine.evaluate("fired").getWithDefault<int>(-1) == 0);

    // Now the full host idle pump must drain it.
    host_idle_pump(bridge);
    REQUIRE(engine.evaluate("fired").getWithDefault<int>(-1) == 1);
}

// A self-rearming requestAnimationFrame — the shape every scripted render loop
// uses — refills the pending-frame queue from inside the drain that is running
// it. Both bridge entry points drain that queue, so an unguarded pair runs the
// same callback twice per host tick and draws the scene twice per display
// period. These cases pin the drain to once per tick while proving it never
// reaches zero, in each of the three ways a host can drive the bridge.
namespace {
inline int draw_count(ScriptEngine& engine) {
    return engine.evaluate("draws").getWithDefault<int>(-1);
}

inline void load_self_rearming_raf(WidgetBridge& bridge) {
    bridge.load_script(R"(
        var draws = 0;
        function render() {
            draws += 1;
            window.requestAnimationFrame(render);
        }
        window.requestAnimationFrame(render);
    )");
}
}  // namespace

TEST_CASE("WidgetBridge host idle pump runs a self-rearming rAF once per tick",
          "[view][bridge][frame-pump]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    load_self_rearming_raf(bridge);
    // Control: the loop must actually be running, otherwise every "once per
    // tick" assertion below would pass trivially on a dead scene.
    REQUIRE(draw_count(engine) >= 1);

    // load_script drains directly rather than through a service pass, so the
    // handshake slot is empty and the first tick may still draw twice. One
    // warm-up pump settles it; the steady state is the contract.
    host_idle_pump(bridge);

    for (int tick = 0; tick < 5; ++tick) {
        const int before = draw_count(engine);
        host_idle_pump(bridge);
        const int drawn = draw_count(engine) - before;
        // Control first: a pump that drains nothing freezes the scene, which is
        // far worse than draining twice. Fail loudly on zero.
        REQUIRE(drawn >= 1);
        REQUIRE(drawn == 1);
    }
}

TEST_CASE("WidgetBridge poll_async_results alone keeps a self-rearming rAF running",
          "[view][bridge][frame-pump]") {
    // A host that drives only the async-result poll still has to draw. This is
    // the liveness proof for the guarded drain: with no service pass to set the
    // handshake, every poll must drain.
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    load_self_rearming_raf(bridge);
    REQUIRE(draw_count(engine) >= 1);

    for (int tick = 0; tick < 5; ++tick) {
        const int before = draw_count(engine);
        bridge.poll_async_results();
        const int drawn = draw_count(engine) - before;
        REQUIRE(drawn >= 1);
        REQUIRE(drawn == 1);
    }
}

TEST_CASE("WidgetBridge service_frame_callbacks alone keeps a self-rearming rAF running",
          "[view][bridge][frame-pump]") {
    // The mirror case: a host that drives only the frame pump.
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    load_self_rearming_raf(bridge);
    REQUIRE(draw_count(engine) >= 1);

    for (int tick = 0; tick < 5; ++tick) {
        const int before = draw_count(engine);
        bridge.service_frame_callbacks();
        const int drawn = draw_count(engine) - before;
        REQUIRE(drawn >= 1);
        REQUIRE(drawn == 1);
    }
}

TEST_CASE("WidgetBridge frame drain resumes on the poll after a service drain",
          "[view][bridge][frame-pump]") {
    // The handshake is a single slot that each poll consumes, so a poll can
    // skip at most once per service drain. Without that bound a host whose
    // cadence changes could stop drawing entirely.
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    load_self_rearming_raf(bridge);
    host_idle_pump(bridge);

    bridge.service_frame_callbacks();
    const int after_service = draw_count(engine);

    // The one permitted skip: this tick's frames were just drawn.
    bridge.poll_async_results();
    REQUIRE(draw_count(engine) == after_service);

    // The slot is consumed, so the very next poll must draw again.
    bridge.poll_async_results();
    REQUIRE(draw_count(engine) == after_service + 1);
}

TEST_CASE("WidgetBridge load_script data pushes defer rAF to the frame once the pump is live",
          "[view][bridge][frame-pump]") {
    // A host that pushes data into the page with load_script several times per
    // tick must not run the page's self-rearming render loop once per push:
    // each extra drain is a full draw outside the frame.
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);
    int repaint_requests = 0;
    bridge.set_repaint_callback([&] { ++repaint_requests; });

    load_self_rearming_raf(bridge);
    REQUIRE(draw_count(engine) >= 1);
    REQUIRE_FALSE(bridge.frame_pump_live());
    host_idle_pump(bridge);
    REQUIRE(bridge.frame_pump_live());

    constexpr int kPushesPerTick = 4;
    for (int tick = 0; tick < 6; ++tick) {
        const int before = draw_count(engine);
        const int repaints_before = repaint_requests;
        for (int push = 0; push < kPushesPerTick; ++push)
            bridge.load_script("var pushed_value = " + std::to_string(push) + ";");
        // The pushes landed but drew nothing, and each one kept a frame
        // requested so the deferred callback cannot stall.
        REQUIRE(engine.evaluate("pushed_value").getWithDefault<int>(-1)
                == kPushesPerTick - 1);
        REQUIRE(draw_count(engine) == before);
        REQUIRE(repaint_requests > repaints_before);

        host_idle_pump(bridge);
        const int drawn = draw_count(engine) - before;
        REQUIRE(drawn >= 1);
        REQUIRE(drawn == 1);
    }

    // A frame the pushed script itself requests runs on the next tick.
    bridge.load_script(
        "var pushed_frame = 0;"
        "window.requestAnimationFrame(function () { pushed_frame += 1; });");
    REQUIRE(engine.evaluate("pushed_frame").getWithDefault<int>(-1) == 0);
    host_idle_pump(bridge);
    REQUIRE(engine.evaluate("pushed_frame").getWithDefault<int>(-1) == 1);
}

TEST_CASE("WidgetBridge load_script flushes rAF before any frame pump runs",
          "[view][bridge][frame-pump]") {
    // Control for the deferral: headless callers and a first load with no
    // frame pump rely on load_script materializing rAF work synchronously.
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    load_self_rearming_raf(bridge);
    REQUIRE(draw_count(engine) == 1);
    for (int push = 0; push < 3; ++push) {
        const int before = draw_count(engine);
        bridge.load_script("var pushed_value = 1;");
        REQUIRE(draw_count(engine) == before + 1);
    }
    // poll_async_results is not a frame pump; it leaves load_script eager.
    bridge.poll_async_results();
    REQUIRE_FALSE(bridge.frame_pump_live());
    const int before = draw_count(engine);
    bridge.load_script("var pushed_value = 2;");
    REQUIRE(draw_count(engine) == before + 1);
}

TEST_CASE("WidgetBridge execAsync preserves JSON-heavy results", "[view][bridge][async]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    const std::string async_json_cmd =
#if defined(_WIN32)
        "cmd /c echo {\"message\":\"hello \\\"shader\\\"\",\"shader\":\"line1\\\\nline2\"}";
#else
        "python3 -c \"import json; print(json.dumps({'message':'hello \\\"shader\\\"','shader':'line1\\\\nline2'}))\"";
#endif

    bridge.load_script(
        "var async_json = '';\n"
        "on('__async-json__', 'result', function(value) { async_json = value; });\n"
        "execAsync('" + js_single_quoted(async_json_cmd) + "', '__async-json__');\n");

    REQUIRE(wait_for_async_result(bridge, [&] {
        return engine.evaluate("async_json").toString().find("\"shader\"") != std::string::npos;
    }));
    auto async_json = engine.evaluate("async_json").toString();
    REQUIRE(async_json.find("\"message\"") != std::string::npos);
    REQUIRE(async_json.find("\"shader\"") != std::string::npos);
    REQUIRE(engine.evaluate("JSON.parse(async_json).message").toString() == "hello \"shader\"");
    auto shader = engine.evaluate("JSON.parse(async_json).shader").toString();
    REQUIRE((shader == std::string("line1\nline2") || shader == std::string("line1\\nline2")));
}

TEST_CASE("WidgetBridge execAsync completion is safe after bridge destruction", "[view][bridge][async][lifetime]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;

    {
        WidgetBridge bridge(engine, root, store);
        const std::string async_cmd =
#if defined(_WIN32)
            "powershell -NoProfile -Command \"Start-Sleep -Milliseconds 25; [Console]::Out.Write('done')\"";
#else
            "sh -c 'sleep 0.025; printf done'";
#endif
        bridge.load_script(
            "on('__async-destroy__', 'result', function(value) { });\n"
            "execAsync('" + js_single_quoted(async_cmd) + "', '__async-destroy__');\n");
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    SUCCEED();
}

TEST_CASE("WidgetBridge timers and storage helpers run through native bridge",
          "[view][bridge][runtime]")
{
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var timer_hits = 0;
        var canceled_hits = 0;
        var interval_hits = 0;

        localStorage.removeItem('pulp-widget-bridge-runtime');
        localStorage.setItem('pulp-widget-bridge-runtime', 'stored-value');

        setTimeout(function () { timer_hits += 1; }, -4);
        var canceled = setTimeout(function () { canceled_hits += 1; }, 25);
        clearTimeout(canceled);

        var interval_id = setInterval(function () {
            interval_hits += 1;
            if (interval_hits >= 2)
                clearInterval(interval_id);
        }, 1);
    )");

    for (int i = 0; i < 20; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        bridge.service_frame_callbacks();
    }

    auto stored = engine.evaluate("localStorage.getItem('pulp-widget-bridge-runtime')");
    REQUIRE(std::string(stored.getWithDefault<std::string_view>("")) == "stored-value");
    REQUIRE(engine.evaluate("timer_hits").getWithDefault<int>(0) == 1);
    REQUIRE(engine.evaluate("canceled_hits").getWithDefault<int>(-1) == 0);
    REQUIRE(engine.evaluate("interval_hits").getWithDefault<int>(0) >= 2);

    bridge.load_script("localStorage.removeItem('pulp-widget-bridge-runtime')");
}

TEST_CASE("WidgetBridge loadAssetSync covers embedded file and missing records",
          "[view][bridge][asset]")
{
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);
    // file:// reads with no asset root are the app-side raw-path posture;
    // the default refuses them (see test_widget_bridge_capabilities.cpp).
    bridge.set_allow_unreviewed_file_paths(true);

    static const char kEmbeddedJson[] = "{\"label\":\"pulp\"}";
    AssetManager::instance().register_embedded(
        "coverage/widget-bridge-runtime.json",
        reinterpret_cast<const uint8_t*>(kEmbeddedJson),
        sizeof(kEmbeddedJson) - 1);

    const auto temp_path =
        std::filesystem::temp_directory_path() / "pulp-widget-bridge-runtime-asset.bin";
    {
        std::ofstream out(temp_path, std::ios::binary);
        const char bytes[] = {'\0', '\1', '\2'};
        out.write(bytes, sizeof(bytes));
    }

    const auto file_url = std::string("file://") + js_single_quoted(temp_path.string());
    bridge.load_script(
        "var embedded_asset = __loadAssetSync__('pulp://coverage/widget-bridge-runtime.json');"
        "var file_asset = __loadAssetSync__('" + file_url + "');"
        "var empty_asset = __loadAssetSync__('');"
        "var missing_asset = __loadAssetSync__('pulp://coverage/missing.txt');");

    REQUIRE(engine.evaluate("embedded_asset.ok").getWithDefault<bool>(false));
    REQUIRE(engine.evaluate("embedded_asset.status").getWithDefault<int>(0) == 200);
    REQUIRE(std::string(engine.evaluate("embedded_asset.contentType").getWithDefault<std::string_view>("")) ==
            "application/json;charset=utf-8");
    REQUIRE(std::string(engine.evaluate("embedded_asset.text").getWithDefault<std::string_view>("")) ==
            kEmbeddedJson);
    REQUIRE_FALSE(
        std::string(engine.evaluate("embedded_asset.base64").getWithDefault<std::string_view>("")).empty());

    REQUIRE(engine.evaluate("file_asset.ok").getWithDefault<bool>(false));
    REQUIRE(engine.evaluate("file_asset.status").getWithDefault<int>(0) == 200);
    REQUIRE(std::string(engine.evaluate("file_asset.contentType").getWithDefault<std::string_view>("")) ==
            "application/octet-stream");
    REQUIRE(std::string(engine.evaluate("file_asset.base64").getWithDefault<std::string_view>("")) == "AAEC");
    REQUIRE(std::string(engine.evaluate("file_asset.text").getWithDefault<std::string_view>("")).empty());

    REQUIRE_FALSE(engine.evaluate("empty_asset.ok").getWithDefault<bool>(true));
    REQUIRE(engine.evaluate("empty_asset.status").getWithDefault<int>(0) == 400);
    REQUIRE_FALSE(engine.evaluate("missing_asset.ok").getWithDefault<bool>(true));
    REQUIRE(engine.evaluate("missing_asset.status").getWithDefault<int>(0) == 404);

    std::filesystem::remove(temp_path);
}

TEST_CASE("WidgetBridge loadAssetSync covers text mime variants and path normalization",
          "[view][bridge][asset]")
{
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);
    bridge.set_allow_unreviewed_file_paths(true); // raw file:// read below

    static const char kEmbeddedCss[] = "body { color: red; }\n";
    static const char kEmbeddedSvg[] = "<svg><path d='M0 0h1v1z'/></svg>";
    AssetManager::instance().register_embedded(
        "coverage/widget-bridge-style.CSS",
        reinterpret_cast<const uint8_t*>(kEmbeddedCss),
        sizeof(kEmbeddedCss) - 1);
    AssetManager::instance().register_embedded(
        "coverage/widget-bridge-icon.svg",
        reinterpret_cast<const uint8_t*>(kEmbeddedSvg),
        sizeof(kEmbeddedSvg) - 1);

    const auto script_path =
        std::filesystem::temp_directory_path() / "pulp-widget-bridge-runtime-asset.mjs";
    {
        std::ofstream out(script_path, std::ios::binary);
        out << "export const value = 3;\n";
    }

    const auto script_url = std::string("file://") + js_single_quoted(script_path.string());
    bridge.load_script(
        "var css_asset = __loadAssetSync__('pulp:////coverage/widget-bridge-style.CSS');"
        "var svg_asset = __loadAssetSync__('coverage/widget-bridge-icon.svg');"
        "var script_asset = __loadAssetSync__('" + script_url + "');");

    REQUIRE(engine.evaluate("css_asset.ok").getWithDefault<bool>(false));
    REQUIRE(std::string(engine.evaluate("css_asset.resolvedPath").getWithDefault<std::string_view>("")) ==
            "coverage/widget-bridge-style.CSS");
    REQUIRE(std::string(engine.evaluate("css_asset.contentType").getWithDefault<std::string_view>("")) ==
            "text/css");
    REQUIRE(std::string(engine.evaluate("css_asset.text").getWithDefault<std::string_view>("")) ==
            kEmbeddedCss);
    REQUIRE_FALSE(
        std::string(engine.evaluate("css_asset.base64").getWithDefault<std::string_view>("")).empty());

    REQUIRE(engine.evaluate("svg_asset.ok").getWithDefault<bool>(false));
    REQUIRE(std::string(engine.evaluate("svg_asset.contentType").getWithDefault<std::string_view>("")) ==
            "image/svg+xml");
    REQUIRE(std::string(engine.evaluate("svg_asset.text").getWithDefault<std::string_view>("")) ==
            kEmbeddedSvg);

    REQUIRE(engine.evaluate("script_asset.ok").getWithDefault<bool>(false));
    REQUIRE(std::string(engine.evaluate("script_asset.contentType").getWithDefault<std::string_view>("")) ==
            "text/javascript");
    REQUIRE(std::string(engine.evaluate("script_asset.text").getWithDefault<std::string_view>("")) ==
            "export const value = 3;\n");

    std::filesystem::remove(script_path);
}

TEST_CASE("WidgetBridge registerDrop dispatches escaped payloads to JS",
          "[view][bridge][dnd]")
{
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var drop_type = '';
        var drop_data = '';
        var drop_x = 0;
        var drop_y = 0;
        function handleDrop(type, data, x, y) {
            drop_type = type;
            drop_data = data;
            drop_x = x;
            drop_y = y;
        }
        createPanel('dropzone', '');
        registerDrop('dropzone', 'handleDrop');
    )");

    auto* dropzone = bridge.widget("dropzone");
    REQUIRE(dropzone != nullptr);
    REQUIRE(static_cast<bool>(dropzone->on_drop));

    dropzone->on_drop("text", "line one\nit's fine", 12.5f, 30.25f);

    REQUIRE(engine.evaluate("drop_type").toString() == "text");
    REQUIRE(engine.evaluate("drop_data").toString() == "line one\nit's fine");
    REQUIRE_THAT(engine.evaluate("drop_x").getWithDefault<double>(0.0),
                 WithinAbs(12.5, 1e-4));
    REQUIRE_THAT(engine.evaluate("drop_y").getWithDefault<double>(0.0),
                 WithinAbs(30.25, 1e-4));

    bridge.load_script("registerDrop('dropzone', '')");
    REQUIRE(static_cast<bool>(dropzone->on_drop));

    bridge.load_script("createPanel('no-drop', ''); registerDrop('no-drop', '')");
    auto* inert = bridge.widget("no-drop");
    REQUIRE(inert != nullptr);
    REQUIRE_FALSE(static_cast<bool>(inert->on_drop));
}

TEST_CASE("WidgetBridge registerContextMenu dispatches native menu position",
          "[view][bridge][context-menu]")
{
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var menu_x = -1;
        var menu_y = -1;
        function handleMenu(x, y) {
            menu_x = x;
            menu_y = y;
        }
        createPanel('menu-target', '');
        registerContextMenu('menu-target', 'handleMenu');
    )");

    auto* target = bridge.widget("menu-target");
    REQUIRE(target != nullptr);
    REQUIRE(static_cast<bool>(target->on_context_menu));

    target->on_context_menu({42.5f, 19.25f});

    REQUIRE_THAT(engine.evaluate("menu_x").getWithDefault<double>(0.0),
                 WithinAbs(42.5, 1e-4));
    REQUIRE_THAT(engine.evaluate("menu_y").getWithDefault<double>(0.0),
                 WithinAbs(19.25, 1e-4));

    bridge.load_script("createPanel('menu-inert', ''); registerContextMenu('menu-inert', '')");
    auto* inert = bridge.widget("menu-inert");
    REQUIRE(inert != nullptr);
    REQUIRE_FALSE(static_cast<bool>(inert->on_context_menu));
}

// The gesture, end to end, at both seams a real right-click crosses.
//
// `on(id, 'contextmenu', fn)` is the EXACT call @pulp/react's prop-applier
// emits for an `onContextMenu` prop (applyEventHandler -> call('on', id,
// eventNameFor(key), callback), and eventNameFor lowercases to 'contextmenu').
// `dispatch_context_menu` is the EXACT function the macOS host reaches from
// -[PulpView rightMouseDown:] via route_context_press. Nothing between them was
// arming the native side: `on()` routed 'click', 'hover', 'pointer', 'gesture'
// and 'wheel' to __ensureNativeRegistered__ and dropped 'contextmenu' on the
// floor, so the callback sat in __callbacks__ with View::on_context_menu null
// and the right-click found no handler. Every React onContextMenu prop in
// every Pulp app was inert -- the same shape as onDoubleClick, which is also
// stored and never armed.
TEST_CASE("on(id,'contextmenu') arms the native right-click dispatch",
          "[view][bridge][context-menu]")
{
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var ctx_calls = 0;
        var ctx_clientX = -1, ctx_clientY = -1;
        var ctx_offsetX = -1, ctx_offsetY = -1;
        var ctx_button = -1, ctx_buttons = -1;
        createPanel('surface', '');
        setPosition('surface', 'absolute');
        setLeft('surface', 40);
        setTop('surface', 25);
        setFlex('surface', 'width', 120);
        setFlex('surface', 'height', 80);
        on('surface', 'contextmenu', function(e) {
            ctx_calls += 1;
            ctx_clientX = e.clientX; ctx_clientY = e.clientY;
            ctx_offsetX = e.offsetX; ctx_offsetY = e.offsetY;
            ctx_button = e.button; ctx_buttons = e.buttons;
        });
    )");

    auto* target = bridge.widget("surface");
    REQUIRE(target != nullptr);
    // The defect in one line: this was null, so the press below returned false.
    REQUIRE(static_cast<bool>(target->on_context_menu));

    // Flush the pending layout, and assert the geometry the coordinate
    // expectations below are built on. Without this the widget still has its
    // zero bounds and the hit test lands on the root, which fails for a reason
    // that has nothing to do with the arming this case is about.
    REQUIRE(engine.evaluate("getLayoutRect('surface').left")
                .getWithDefault<double>(-1.0) == 40.0);
    REQUIRE(engine.evaluate("getLayoutRect('surface').top")
                .getWithDefault<double>(-1.0) == 25.0);
    REQUIRE(root.hit_test({50.0f, 40.0f}) == target);

    // Press at root (50, 40) -- inside the widget, whose origin is (40, 25).
    REQUIRE(dispatch_context_menu(root, {50.0f, 40.0f}));

    REQUIRE(engine.evaluate("ctx_calls").getWithDefault<double>(0.0) == 1.0);
    // clientX/clientY are rebased to the same space getBoundingClientRect()
    // reports, so `e.clientX - rect.left` cancels to the local point. If the
    // callback forwarded the raw local point instead, these would read 10/15.
    REQUIRE_THAT(engine.evaluate("ctx_clientX").getWithDefault<double>(0.0),
                 WithinAbs(50.0, 1e-3));
    REQUIRE_THAT(engine.evaluate("ctx_clientY").getWithDefault<double>(0.0),
                 WithinAbs(40.0, 1e-3));
    // offsetX/offsetY keep the widget-local point, matching pointer_payload.
    REQUIRE_THAT(engine.evaluate("ctx_offsetX").getWithDefault<double>(0.0),
                 WithinAbs(10.0, 1e-3));
    REQUIRE_THAT(engine.evaluate("ctx_offsetY").getWithDefault<double>(0.0),
                 WithinAbs(15.0, 1e-3));
    // A context menu is the secondary button by definition. A handler that
    // gates on `e.button === 2` has to see it.
    REQUIRE(engine.evaluate("ctx_button").getWithDefault<double>(-1.0) == 2.0);
    REQUIRE(engine.evaluate("ctx_buttons").getWithDefault<double>(-1.0) == 2.0);

    // Control: a sibling that never subscribed stays inert, so the arming is
    // attributable to the on() call and not to something arming every widget.
    bridge.load_script(R"(
        createPanel('quiet', '');
        setPosition('quiet', 'absolute');
        setLeft('quiet', 200);
        setTop('quiet', 25);
        setFlex('quiet', 'width', 80);
        setFlex('quiet', 'height', 80);
    )");
    auto* quiet = bridge.widget("quiet");
    REQUIRE(quiet != nullptr);
    REQUIRE_FALSE(static_cast<bool>(quiet->on_context_menu));
    REQUIRE_FALSE(dispatch_context_menu(root, {240.0f, 40.0f}));
    REQUIRE(engine.evaluate("ctx_calls").getWithDefault<double>(0.0) == 1.0);

    // The shape real pages actually have: the listener is on a wrapper and the
    // ink on top is a child (a canvas, an overlay) with no listener of its own.
    // `contextmenu` bubbles in the DOM, so the press must still reach the
    // wrapper. Without the target-to-root walk the hit test stops at the child
    // and the gesture is dropped -- which is the second half of why a
    // right-click did nothing, and is invisible to a test that presses on a
    // childless widget.
    bridge.load_script(R"(
        createPanel('ink', 'surface');
        setPosition('ink', 'absolute');
        setLeft('ink', 0);
        setTop('ink', 0);
        setFlex('ink', 'width', 120);
        setFlex('ink', 'height', 80);
    )");
    auto* ink = bridge.widget("ink");
    REQUIRE(ink != nullptr);
    REQUIRE(ink->parent() == target);
    REQUIRE_FALSE(static_cast<bool>(ink->on_context_menu));
    // Flush the layout the new child is waiting on, and prove it really does
    // cover the press point -- a zero-sized child would leave the hit test on
    // the wrapper and this case would pass without ever exercising the walk.
    REQUIRE(engine.evaluate("getLayoutRect('ink').width")
                .getWithDefault<double>(-1.0) == 120.0);
    REQUIRE(root.hit_test({50.0f, 40.0f}) == ink);

    REQUIRE(dispatch_context_menu(root, {50.0f, 40.0f}));
    REQUIRE(engine.evaluate("ctx_calls").getWithDefault<double>(0.0) == 2.0);
    // Still reported in the WRAPPER's space -- the handler that ran owns the
    // coordinates, not the child the press happened to land on.
    REQUIRE_THAT(engine.evaluate("ctx_offsetX").getWithDefault<double>(0.0),
                 WithinAbs(10.0, 1e-3));
    REQUIRE_THAT(engine.evaluate("ctx_clientX").getWithDefault<double>(0.0),
                 WithinAbs(50.0, 1e-3));
}

TEST_CASE("WidgetBridge loadFont reports existing and missing paths",
          "[view][bridge][font]")
{
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    const auto font_path = pulp::test::unique_temp_path("pulp-widget-bridge-font", ".ttf");
    {
        std::ofstream out(font_path, std::ios::binary);
        out << "fake-font";
    }

    const auto existing = js_single_quoted(font_path.string());
    const auto missing = js_single_quoted((font_path.string() + ".missing"));
    // An absolute path outside every configured root is refused by default,
    // so the probe reports "missing" for a file that exists: the existence
    // oracle is closed unless the host opts into unreviewed paths.
    bridge.load_script("var font_contained = loadFont('" + existing + "');");
    REQUIRE_FALSE(engine.evaluate("font_contained").getWithDefault<bool>(true));

    bridge.set_allow_unreviewed_file_paths(true);
    bridge.load_script(
        "var font_existing = loadFont('" + existing + "');"
        "var font_missing = loadFont('" + missing + "');"
        "var font_empty = loadFont('');");

    REQUIRE(engine.evaluate("font_existing").getWithDefault<bool>(false));
    REQUIRE_FALSE(engine.evaluate("font_missing").getWithDefault<bool>(true));
    REQUIRE_FALSE(engine.evaluate("font_empty").getWithDefault<bool>(true));

    std::error_code ec;
    std::filesystem::remove(font_path, ec);
}

TEST_CASE("WidgetBridge text editor escape dispatches JS handler", "[view][bridge][text]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        var escaped = 0;
        createTextEditor('field', '');
        on('field', 'escape', function() { escaped++; });
    )");

    auto* field = dynamic_cast<TextEditor*>(bridge.widget("field"));
    REQUIRE(field != nullptr);

    KeyEvent esc{};
    esc.is_down = true;
    esc.key = KeyCode::escape;
    REQUIRE(field->on_key_event(esc));
    REQUIRE(engine.evaluate("escaped").getWithDefault<int>(0) == 1);
}

TEST_CASE("WidgetBridge createTextEditor uses SDK TextEditor text navigation",
          "[view][bridge][text][text_editor][integration]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"(
        createTextEditor('field', '');
        setText('field', 'lo-fi jack, tail');
    )");

    auto* field = dynamic_cast<TextEditor*>(bridge.widget("field"));
    REQUIRE(field != nullptr);
    REQUIRE(field->text() == "lo-fi jack, tail");

    field->on_focus_changed(true);
    field->set_caret_pos(static_cast<int>(field->text().size()));

    KeyEvent word_left{};
    word_left.is_down = true;
    word_left.key = KeyCode::left;
#ifdef __APPLE__
    word_left.modifiers = kModAlt;
#else
    word_left.modifiers = kModCtrl;
#endif

    REQUIRE(field->on_key_event(word_left));
    REQUIRE(field->caret_pos() == 12);
    REQUIRE(field->on_key_event(word_left));
    REQUIRE(field->caret_pos() == 6);
    REQUIRE(field->on_key_event(word_left));
    REQUIRE(field->caret_pos() == 0);
}

// A native message whose handler only touches things that mark their own
// damage (an SVG path's `d`) must not add the bridge's whole-surface
// fallback request: the path already asked for its repaint. Anything the
// handler changes WITHOUT marking (a background colour) keeps the
// whole-surface request, which is what makes skipping it safe.
TEST_CASE("Native message dispatch adds no whole-surface damage when the work marked its own",
          "[view][bridge][partial-repaint]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    WidgetBridge bridge(engine, root, store);
    bridge.load_script(R"(
        createCol('box', '');
        setPosition('box', 'absolute'); setLeft('box', 10); setTop('box', 10);
        setFlex('box', 'width', 40); setFlex('box', 'height', 40);
        createSvgPath('needle', 'box');
        setFlex('needle', 'width', 40); setFlex('needle', 'height', 40);
        setSvgStroke('needle', '#ffffff'); setSvgFill('needle', 'none');
        setSvgPath('needle', 'M 5 5 L 10 10');
        globalThis.__step = 0;
        globalThis.moveNeedle = function(type, payload, id) {
            __step++;
            setSvgPath('needle', 'M 5 5 L ' + (10 + __step) + ' 20');
        };
        createLabel('readout', '1/4', 'box');
        setFlex('readout', 'width', 40); setFlex('readout', 'height', 12);
        globalThis.moveNeedleRestyleSame = function(type, payload, id) {
            __step++;
            setSvgPath('needle', 'M 5 5 L ' + (10 + __step) + ' 20');
            setBackground('box', '#202020'); setBorderRadius('box', 4);
            setTextColor('readout', '#cdb4ff');
        };
        globalThis.moveNeedleAndRecolour = function(type, payload, id) {
            __step++;
            setSvgPath('needle', 'M 5 5 L ' + (10 + __step) + ' 20');
            setBackground('box', __step % 2 ? '#202020' : '#303030');
        };
    )",
                       "dispatch-damage");
    root.layout_children();
    // Positive control on the rig: the needle has a size, so its path paints.
    auto* needle = dynamic_cast<SvgPathWidget*>(bridge.widget("needle"));
    REQUIRE(needle != nullptr);
    REQUIRE(needle->paint_extent().width > 0.0f);

    FrameCostProbe probe(root, {400, 300});
    const auto payload = choc::value::createObject("Tick");
    const auto& own = probe.measure(
        [&] { bridge.dispatch_native_message("moveNeedle", "tick", payload, "t", "test"); });
    CHECK(own.repaint_requests > 0);
    CHECK_FALSE(own.full_damage);
    REQUIRE(own.has_bounds);
    CHECK(own.damage.width < 100.0f);
    CHECK(own.damage.height < 100.0f);

    // A handler that changes nothing (it only queues a frame callback) asks
    // for a frame, not for damage: that frame marks what it draws.
    bridge.load_script("globalThis.queueOnly = function(type, payload, id) {"
                       " requestAnimationFrame(function() {}); };",
                       "dispatch-queue");
    const auto& quiet = probe.measure(
        [&] { bridge.dispatch_native_message("queueOnly", "tick", payload, "t", "test"); });
    CHECK_FALSE(quiet.full_damage);
    CHECK(quiet.repaint_requests == 0);
    CHECK(quiet.frame_requests >= 1);

    // A handler that re-applies the style the widgets already carry (a
    // script restyling a label on every step) changed no paint beyond what
    // it marked. The first dispatch applies the style; the rest re-apply it.
    bridge.dispatch_native_message("moveNeedleRestyleSame", "tick", payload, "t", "test");
    const auto& same = probe.measure([&] {
        bridge.dispatch_native_message("moveNeedleRestyleSame", "tick", payload, "t", "test");
    });
    CHECK(same.repaint_requests > 0);
    CHECK_FALSE(same.full_damage);

    // Negative control: an unmarked paint change in the same handler keeps
    // the whole-surface request.
    const auto& mixed = probe.measure([&] {
        bridge.dispatch_native_message("moveNeedleAndRecolour", "tick", payload, "t", "test");
    });
    CHECK(mixed.full_damage);
}

TEST_CASE("bindWidgetToParam shows host modulation on a scripted knob with no other code",
          "[view][bridge][parameter-binding][modulation]") {
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    store.add_parameter({.id = 11, .name = "Drive", .unit = "", .range = {0.0f, 1.0f, 0.5f}});
    WidgetBridge bridge(engine, root, store);
    bridge.load_script("createKnob('drive', ''); bindWidgetToParam('drive', 'Drive');",
                       "bind-once");
    auto* knob = dynamic_cast<Knob*>(bridge.widget("drive"));
    REQUIRE(knob != nullptr);
    bridge.service_frame_callbacks();
    REQUIRE_FALSE(knob->has_modulated_value()); // nothing modulates it

    store.set_mod_offset(11, 0.25f); // a CLAP host's modulation
    bridge.service_frame_callbacks();
    REQUIRE(knob->has_modulated_value());
    REQUIRE(knob->modulated_display_value() == Catch::Approx(0.75f));
    REQUIRE(knob->value() == Catch::Approx(0.5f)); // the base is untouched

    store.set_mod_offset(11, 0.0f);
    bridge.service_frame_callbacks();
    REQUIRE_FALSE(knob->has_modulated_value());
}

TEST_CASE("onParamChanged hands a scripted UI the value playing in one field",
          "[view][bridge][parameter-binding][modulation][bind-all]") {
    // A UI that draws its own control (an SVG knob in React) subscribes once
    // and draws its one indicator from `playing`: a host's modulation by
    // default, the plugin's own published modulation when it opts in, null
    // when nothing modulates the parameter.
    ScriptEngine engine;
    View root;
    root.set_bounds({0, 0, 400, 300});
    StateStore store;
    store.add_parameter({.id = 12, .name = "Mix", .unit = "", .range = {0.0f, 1.0f, 0.5f}});
    WidgetBridge bridge(engine, root, store);
    bridge.load_script("globalThis.__seen = [];"
                       "onParamChanged('Mix', function(p) {"
                       "  __seen.push(p.playing === null ? 'none' : p.playing.toFixed(2)); });",
                       "playing-field");
    const auto seen = [&] {
        return engine.evaluate("__seen.join(',')").getWithDefault<std::string>("");
    };
    bridge.service_frame_callbacks();
    CHECK(seen().empty()); // negative: nothing modulates, nothing is reported

    store.set_mod_offset(12, 0.25f); // a CLAP host
    bridge.service_frame_callbacks();
    CHECK(seen() == "0.75");

    store.set_display_modulation(12, 0.1f); // the plugin's own LFO wins
    bridge.service_frame_callbacks();
    CHECK(seen() == "0.75,0.10");

    store.clear_display_modulation(12);
    store.set_mod_offset(12, 0.0f);
    bridge.service_frame_callbacks();
    CHECK(seen() == "0.75,0.10,none");
}
