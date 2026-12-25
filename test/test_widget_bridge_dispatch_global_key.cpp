// Pin WidgetBridge::dispatch_global_key.
//
// Architecture in brief:
//
//   Every live WidgetBridge auto-registers itself in a static set in its
//   ctor (and unregisters in its dtor). The macOS platform host
//   (window_host_mac.mm) calls the core script_events global-key hook
//   from both keyDown: and performKeyEquivalent:. The script target
//   registers WidgetBridge::dispatch_global_key with that hook, fanning
//   the event out to every live bridge's forward_key_event. That delivers:
//
//     1. `registerShortcut(key, mods, callback)` matches → JS callback fires.
//     2. Unconditional `__dispatch__('__global__', 'keydown', {...})` →
//        `window.addEventListener('keydown', ...)` listeners fire.
//
//   This means any app that uses @pulp/react / WidgetBridge (Spectr,
//   design-tool, any future Pulp standalone) gets keyboard delivery
//   without each app having to install its own View::on_global_key
//   lambda.
//
// What this test pins:
//
//   - Two live bridges → one dispatch_global_key call hits both.
//   - A bridge that goes out of scope is automatically removed from
//     the set (the static set's correctness depends on dtor cleanup;
//     a leaked entry would crash on the next dispatch).
//   - The dispatched key actually reaches a JS-registered shortcut
//     callback and a window.addEventListener('keydown',...) listener.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <pulp/view/widget_bridge.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/view_lifecycle.hpp>
#include <pulp/view/script_engine.hpp>
#include <pulp/view/script_event_dispatch.hpp>
#include <pulp/view/input_events.hpp>
#include <pulp/state/store.hpp>

#include <functional>
#include <memory>
#include <utility>
#include <vector>

TEST_CASE("WidgetBridge::dispatch_global_key fans out to every live bridge",
          "[view][widget-bridge][keyboard][wireup][2128]") {
    using namespace pulp::view;
    using pulp::state::StateStore;

    ScriptEngine engine_a;
    View root_a;
    StateStore store_a;
    WidgetBridge bridge_a(engine_a, root_a, store_a);

    ScriptEngine engine_b;
    View root_b;
    StateStore store_b;
    WidgetBridge bridge_b(engine_b, root_b, store_b);

    // Each bridge installs its own listener so we can distinguish
    // delivery to bridge A from delivery to bridge B.
    bridge_a.load_script(R"JS(
        var aEvents = [];
        window.addEventListener('keydown', function(e) {
            aEvents.push(e.key + '|' + (e.metaKey?'M':'-'));
        });
        var aSettings = 0;
        function openSettingsA() { aSettings++; }
        registerShortcut(44, 16, 'openSettingsA');  // Cmd+,
        function aEventCount() { return aEvents.length; }
        function aEventAt(i) { return aEvents[i] || ''; }
        function aSettingsCount() { return aSettings; }
    )JS");

    bridge_b.load_script(R"JS(
        var bEvents = [];
        window.addEventListener('keydown', function(e) {
            bEvents.push(e.key + '|' + (e.metaKey?'M':'-'));
        });
        function bEventCount() { return bEvents.length; }
        function bEventAt(i) { return bEvents[i] || ''; }
    )JS");

    auto a_count = [&] { return engine_a.evaluate("aEventCount()").getWithDefault<int>(-1); };
    auto a_settings = [&] { return engine_a.evaluate("aSettingsCount()").getWithDefault<int>(-1); };
    auto b_count = [&] { return engine_b.evaluate("bEventCount()").getWithDefault<int>(-1); };

    REQUIRE(a_count() == 0);
    REQUIRE(a_settings() == 0);
    REQUIRE(b_count() == 0);

    // ── Two checks in one fan-out ─────────────────────────────────────
    // Cmd+, dispatched once. Bridge A has a registerShortcut(44, kModCmd)
    // that matches → openSettingsA() fires AND consumes the dispatch (no
    // window listener fan-out from A). Bridge B has no matching shortcut
    // so it falls through to its window.addEventListener listener with
    // the W3C-escaped key string + metaKey:true.
    WidgetBridge::dispatch_global_key(',', kModCmd, /*is_down=*/true);

    REQUIRE(a_settings() == 1);
    REQUIRE(a_count() == 0);
    REQUIRE(b_count() == 1);
    // The native settings chord must reach script listeners with the same
    // printable key value that a browser KeyboardEvent exposes.
    REQUIRE(engine_b.evaluate("bEventAt(0)").toString() == ",|M");

    // Now fire a mapped key ('s') to confirm string translation works
    // and that a SECOND dispatch lands on each bridge independently.
    WidgetBridge::dispatch_global_key('s', 0, /*is_down=*/true);
    REQUIRE(a_settings() == 1);  // unchanged — no 's' shortcut on A
    REQUIRE(a_count() == 1);     // A's window listener fires (no shortcut match)
    REQUIRE(b_count() == 2);
    REQUIRE(engine_b.evaluate("bEventAt(1)").toString() == "s|-");
}

TEST_CASE("WidgetBridge auto-unregisters from all_bridges_ on destruction",
          "[view][widget-bridge][keyboard][wireup][2128]") {
    using namespace pulp::view;
    using pulp::state::StateStore;

    ScriptEngine engine_keep;
    View root_keep;
    StateStore store_keep;
    WidgetBridge keeper(engine_keep, root_keep, store_keep);

    keeper.load_script(R"JS(
        var events = [];
        window.addEventListener('keydown', function(e) { events.push(e.key); });
        function evCount() { return events.length; }
    )JS");
    auto keeper_count = [&] {
        return engine_keep.evaluate("evCount()").getWithDefault<int>(-1);
    };

    // Inner scope: an ephemeral bridge that must auto-unregister.
    {
        ScriptEngine engine_eph;
        View root_eph;
        StateStore store_eph;
        WidgetBridge ephemeral(engine_eph, root_eph, store_eph);
        ephemeral.load_script(R"JS(
            var ephEvents = [];
            window.addEventListener('keydown', function(e) { ephEvents.push(e.key); });
            function ephCount() { return ephEvents.length; }
        )JS");

        WidgetBridge::dispatch_global_key('a', 0, /*is_down=*/true);

        REQUIRE(keeper_count() == 1);
        REQUIRE(engine_eph.evaluate("ephCount()").getWithDefault<int>(-1) == 1);
    }  // ephemeral's dtor must remove it from all_bridges_ here.

    // Post-destruction: dispatch must not crash on a freed bridge.
    // If the dtor failed to unregister, this would invoke
    // forward_key_event on a dangling pointer — UB, but most often a
    // crash under ASan or a wrong-result under release.
    WidgetBridge::dispatch_global_key('b', 0, /*is_down=*/true);
    REQUIRE(keeper_count() == 2);
}

TEST_CASE("dispatch_global_key respects is_down filtering at the per-bridge level",
          "[view][widget-bridge][keyboard][wireup][2128]") {
    // forward_key_event early-returns on key-up to match the existing
    // contract (only keydown dispatches). dispatch_global_key forwards
    // is_down as-is, so a key-up dispatch reaches every bridge but
    // each one drops it. Pin that contract here so a future change to
    // the early-return has to be deliberate.
    using namespace pulp::view;
    using pulp::state::StateStore;

    ScriptEngine engine;
    View root;
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"JS(
        var events = [];
        window.addEventListener('keydown', function(e) { events.push(e.key); });
        function count() { return events.length; }
    )JS");
    auto count = [&] { return engine.evaluate("count()").getWithDefault<int>(-1); };

    WidgetBridge::dispatch_global_key('s', 0, /*is_down=*/false);
    REQUIRE(count() == 0);

    WidgetBridge::dispatch_global_key('s', 0, /*is_down=*/true);
    REQUIRE(count() == 1);
}

TEST_CASE("core script global-key dispatcher reaches the WidgetBridge fan-out",
          "[view][widget-bridge][keyboard][wireup][2128]") {
    using namespace pulp::view;
    using pulp::state::StateStore;

    ScriptEngine engine;
    View root;
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    bridge.load_script(R"JS(
        var events = [];
        window.addEventListener('keydown', function(e) { events.push(e.key); });
        function count() { return events.length; }
        function at(i) { return events[i] || ''; }
    )JS");

    script_events::dispatch_global_key('s', 0, /*is_down=*/true);

    REQUIRE(engine.evaluate("count()").getWithDefault<int>(-1) == 1);
    REQUIRE(engine.evaluate("at(0)").toString() == "s");
}

TEST_CASE("core root-key dispatcher reaches only the matching WidgetBridge",
          "[view][widget-bridge][keyboard][wireup]") {
    using namespace pulp::view;
    using pulp::state::StateStore;

    ScriptEngine engine_a;
    View root_a;
    StateStore store_a;
    WidgetBridge bridge_a(engine_a, root_a, store_a);
    bridge_a.load_script(R"JS(
        var events = [];
        window.addEventListener('keydown', function(e) {
            events.push(e.key);
            e.preventDefault();
        });
        function count() { return events.length; }
    )JS");

    ScriptEngine engine_b;
    View root_b;
    StateStore store_b;
    WidgetBridge bridge_b(engine_b, root_b, store_b);
    bridge_b.load_script(R"JS(
        var events = [];
        window.addEventListener('keydown', function(e) { events.push(e.key); });
        function count() { return events.length; }
    )JS");

    REQUIRE(script_events::dispatch_key_for_root(
        root_a, static_cast<int>(KeyCode::down), 0, /*is_down=*/true));
    REQUIRE(engine_a.evaluate("count()").getWithDefault<int>(-1) == 1);
    REQUIRE(engine_b.evaluate("count()").getWithDefault<int>(-1) == 0);
}

TEST_CASE("the global fan-out suppresses only a press the bridge was offered",
          "[view][widget-bridge][keyboard][navigation]") {
    // A bridge that lends its root to a materialized document gets arrow keys
    // twice when the host offers the press through the navigation-claim hook
    // and then fans the same press out globally: an open listbox advances two
    // items per press, so half its entries are unreachable. Suppressing on the
    // claim alone is the wrong cure — the hook reports "handled" only when a JS
    // listener called preventDefault(), and host key paths that never invoke
    // the hook arrive at the fan-out having offered nothing, so a claim-keyed
    // skip drops those presses outright and the arrows go dead. The
    // discriminator has to be the offer, not the claim.
    using namespace pulp::view;
    using pulp::state::StateStore;

    ScriptEngine engine;
    View root;
    StateStore store;
    WidgetBridge bridge(engine, root, store);

    // No preventDefault: this listener is the "JS saw it but did not consume
    // it" case, which is exactly what the claim-keyed skip could not tell
    // apart from "JS never saw it".
    bridge.load_script(R"JS(
        var events = [];
        window.addEventListener('keydown', function(e) { events.push(e.key); });
        function count() { return events.length; }
    )JS");
    auto count = [&] { return engine.evaluate("count()").getWithDefault<int>(-1); };

    const int down = static_cast<int>(KeyCode::down);
    REQUIRE(engine.evaluate("claimDocumentNavigationFocus()")
                .getWithDefault<bool>(false));

    auto offer = [&] {
        KeyEvent ev;
        ev.key = KeyCode::down;
        ev.modifiers = 0;
        ev.is_down = true;
        REQUIRE(static_cast<bool>(root.on_navigation_key));
        root.on_navigation_key(ev);
    };

    SECTION("an offered press is delivered once, not twice") {
        offer();
        const int after_offer = count();
        // Control: the offer itself reached the listener, so a flat count
        // across the fan-out below means suppression, not a dead script.
        REQUIRE(after_offer == 1);

        WidgetBridge::dispatch_global_key(down, 0, /*is_down=*/true);
        CHECK(count() == 1);
    }

    SECTION("a press the hook never offered is still delivered") {
        // The claim is held, but this press did not come through the hook.
        WidgetBridge::dispatch_global_key(down, 0, /*is_down=*/true);
        CHECK(count() == 1);
    }

    SECTION("the stamp is consumed, so the next press is not swallowed") {
        offer();
        WidgetBridge::dispatch_global_key(down, 0, /*is_down=*/true);
        REQUIRE(count() == 1);

        // A second, identical press with no offer behind it must land.
        WidgetBridge::dispatch_global_key(down, 0, /*is_down=*/true);
        CHECK(count() == 2);
    }

    SECTION("releasing the claim drops any pending stamp") {
        offer();
        REQUIRE(count() == 1);
        engine.evaluate("releaseDocumentNavigationFocus()");

        WidgetBridge::dispatch_global_key(down, 0, /*is_down=*/true);
        CHECK(count() == 2);
    }
}

TEST_CASE("hostKind() reports where the editor lives, unknown until declared",
          "[view][widget-bridge][keyboard]") {
    using namespace pulp::view;
    ScriptEngine engine;
    View root;
    pulp::state::StateStore store;
    WidgetBridge bridge(engine, root, store);

    CHECK(engine.evaluate("hostKind()").toString() == "unknown");
    bridge.set_host_kind("plugin");
    CHECK(engine.evaluate("hostKind()").toString() == "plugin");
    // Read live, not cached at load: a later declaration is what scripts see.
    bridge.set_host_kind("standalone");
    CHECK(engine.evaluate("hostKind()").toString() == "standalone");
}

// See NEWER_API in tools/scripts/vellum_suite_lane.py.
#ifndef PULP_LANE_VELLUM_LACKS_EDITOR_CALL_SCOPE
namespace {

// An editor whose script calls `on_event` for each key press and each document
// `mousedown`, and counts in `after` how often the script went on from there.
struct ClosableEditor {
    ClosableEditor(int& destroyed_count, std::function<void()> on_event)
        : destroyed(destroyed_count) {
        engine.register_function("onEvent",
                                 [on_event = std::move(on_event)](choc::javascript::ArgumentList) {
                                     on_event();
                                     return choc::value::Value();
                                 });
        bridge.load_script(R"JS(
            var after = 0;
            function handle() { onEvent(); after++; }
            window.addEventListener('keydown', handle);
            document.addEventListener('mousedown', handle);
        )JS");
    }
    ~ClosableEditor() {
        ++destroyed;
    }

    int& destroyed;
    pulp::state::StateStore store;
    pulp::view::View root;
    pulp::view::ScriptEngine engine;
    pulp::view::WidgetBridge bridge{engine, root, store};
};

void send_to_every_editor(bool key) {
    using pulp::view::WidgetBridge;
    if (key)
        WidgetBridge::dispatch_global_key('x', 0, /*is_down=*/true);
    else
        WidgetBridge::dispatch_document_event("mousedown", "{clientX:-1,clientY:-1,target:null}");
}

} // namespace

TEST_CASE("an event that closes every editor reaches only the first",
          "[view][widget-bridge][keyboard][lifetime]") {
    using namespace pulp::view;

    const bool key = GENERATE(true, false);
    int calls = 0, destroyed = 0, destroyed_in_call = -1;
    std::vector<std::unique_ptr<ClosableEditor>> editors;
    const auto close_all = [&] {
        ++calls;
        for (auto& editor : editors) {
            editor->bridge.cut_off_from_owner();
            EditorCallScope::release(std::move(editor));
        }
        editors.clear();
        destroyed_in_call = destroyed;
    };
    for (int i = 0; i < 2; ++i)
        editors.push_back(std::make_unique<ClosableEditor>(destroyed, close_all));

    send_to_every_editor(key);
    CHECK(calls == 1);
    // The script that closed them was still running, so they had to stay.
    CHECK(destroyed_in_call == 0);
    CHECK(destroyed == 2);
}

TEST_CASE("an event is not sent to an editor that another one has destroyed",
          "[view][widget-bridge][keyboard][lifetime]") {
    const bool key = GENERATE(true, false);
    int calls = 0, destroyed = 0;
    std::unique_ptr<ClosableEditor> first, second;
    first = std::make_unique<ClosableEditor>(destroyed, [&] {
        ++calls;
        second.reset();
    });
    second = std::make_unique<ClosableEditor>(destroyed, [&] {
        ++calls;
        first.reset();
    });

    send_to_every_editor(key);
    CHECK(calls == 1);
    CHECK(destroyed == 1);
    // The one that is left finished its handler and still hears events.
    auto& left = first ? first : second;
    REQUIRE(left);
    send_to_every_editor(key);
    CHECK(calls == 2);
    CHECK(left->engine.evaluate("after").getWithDefault<int>(-1) == 2);
}
#endif  // PULP_LANE_VELLUM_LACKS_EDITOR_CALL_SCOPE
