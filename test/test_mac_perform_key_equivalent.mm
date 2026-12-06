// pulp #2128 follow-up — pin the macOS performKeyEquivalent: route.
//
// Without the override added in window_host_mac.mm, every Cmd-modified
// shortcut chord (Cmd+,, Cmd+S, Cmd+?) is consumed by NSResponder's
// default first-responder chain (menu items) and never reaches keyDown:
// or the WidgetBridge's shortcut + __dispatch__('__global__','keydown')
// path. The override routes the chord into rootView->on_global_key,
// which the design-tool main installs as a hook into
// WidgetBridge::forward_key_event.
//
// This test:
//  1. Creates a PulpView with a rootView whose on_global_key counts hits.
//  2. Synthesizes a Cmd+, NSEvent and calls -performKeyEquivalent: on
//     the view directly — exactly what AppKit does when the user presses
//     Cmd+, in the live window.
//  3. Asserts the on_global_key callback fired AND received the
//     (key=',', mods=kModCmd) event the lambda forwards into the bridge.
//
// The override honors consumption. A chord the root hook claims (on_global_key
// returns true — e.g. CommandRegistry::dispatch_key_event found a handler)
// returns YES and is NOT also fanned out to the script global-key dispatcher
// (no double-fire). An unconsumed chord keeps the original additive behavior:
// script fan-out runs and the override returns NO so AppKit menu shortcuts
// (Cmd+W, Cmd+Q) still work. The cases below pin both sides.

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <catch2/catch_test_macros.hpp>
#include <pulp/platform/clipboard.hpp>
#include <pulp/view/command_registry.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/input_events.hpp>
#include <pulp/view/script_event_dispatch.hpp>
#include <pulp/view/text_editor.hpp>
#include <pulp/view/script_engine.hpp>
#include <pulp/view/widget_bridge.hpp>
#include <pulp/state/store.hpp>

#include <memory>

// PulpView interface — the Obj-C class window_host_mac.mm declares.
// We don't link against it directly (it's bundled into pulp::view); the
// runtime lookup via NSClassFromString is sufficient for this test.
@interface PulpView : NSView
@property (nonatomic, assign) pulp::view::View* rootView;
- (void)prepareForTeardown;
@end

// The embedded plugin editor view (what AU/VST3/CLAP hosts instantiate) — distinct
// from PulpView (the standalone window host). This is the class whose
// performKeyEquivalent: must win the spacebar for a focused text field so REAPER /
// Logic don't steal it for transport.
@interface PulpPluginView : NSView
@property (nonatomic, assign) pulp::view::View* rootView;
@end

namespace {

class TestRoot : public pulp::view::View {
public:
    void paint(pulp::canvas::Canvas&) override {}
};

// GlobalKeyDispatcher is a plain function pointer, so the script-dispatch
// spy needs file statics. Each test that installs it resets the slot to
// nullptr afterwards — the pre-test state in this binary (no WidgetBridge
// is ever created here, so nothing else writes the slot).
int g_script_hits = 0;
void counting_script_dispatcher(int, uint16_t, bool) { ++g_script_hits; }

NSEvent* make_cmd_comma_event() {
    // NSEvent.keyCode 43 == comma on US keyboards; characters "," so the
    // bridge sees the right key string if it routes through
    // forward_key_event.
    return [NSEvent keyEventWithType:NSEventTypeKeyDown
                            location:NSZeroPoint
                       modifierFlags:NSEventModifierFlagCommand
                           timestamp:0
                        windowNumber:0
                             context:nil
                          characters:@","
         charactersIgnoringModifiers:@","
                           isARepeat:NO
                             keyCode:43];
}

NSEvent* make_tab_event(NSUInteger modifier_flags = 0) {
    return [NSEvent keyEventWithType:NSEventTypeKeyDown
                            location:NSZeroPoint
                       modifierFlags:modifier_flags
                           timestamp:0
                        windowNumber:0
                             context:nil
                          characters:@"\t"
         charactersIgnoringModifiers:@"\t"
                           isARepeat:NO
                             keyCode:48];
}

NSEvent* make_down_event() {
    return [NSEvent keyEventWithType:NSEventTypeKeyDown
                            location:NSZeroPoint
                       modifierFlags:0
                           timestamp:0
                        windowNumber:0
                             context:nil
                          characters:@"\uF701"
         charactersIgnoringModifiers:@"\uF701"
                           isARepeat:NO
                             keyCode:125];
}

NSEvent* make_cmd_shift_option_v_event() {
    return [NSEvent keyEventWithType:NSEventTypeKeyDown
                            location:NSZeroPoint
                       modifierFlags:(NSEventModifierFlagCommand
                                      | NSEventModifierFlagShift
                                      | NSEventModifierFlagOption)
                           timestamp:0
                        windowNumber:0
                             context:nil
                          characters:@"V"
         charactersIgnoringModifiers:@"v"
                           isARepeat:NO
                             keyCode:9];
}

// A PulpView over a root that lives on the test's stack. The holder tears the
// view down (its animation timer and rootView) when the test ends, before the
// root goes: a key or pointer event can start the view's animation timer, and
// that timer keeps the view alive and would otherwise tick a freed root when a
// later test runs the run loop. Declare the holder after the root.
class PulpViewHolder {
  public:
    explicit PulpViewHolder(PulpView* view) : view_(view) {}
    ~PulpViewHolder() {
        [view_ prepareForTeardown];
    }
    PulpViewHolder(const PulpViewHolder&) = delete;
    PulpViewHolder& operator=(const PulpViewHolder&) = delete;
    PulpView* get() const {
        return view_;
    }

  private:
    PulpView* view_;
};

PulpViewHolder make_pulp_view(pulp::view::View* root) {
    // Instantiate PulpView at runtime (class is registered by the static
    // initializer in window_host_mac.mm — pulp::view static linkage pulls
    // it in via the link line). nil when the class isn't registered, in
    // which case callers skip rather than false-fail.
    Class cls = NSClassFromString(@"PulpView");
    if (cls == nil)
        return PulpViewHolder(nil);
    PulpView* view =
        [[(PulpView*)[cls alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)] autorelease];
    view.rootView = root;
    return PulpViewHolder(view);
}

// Swaps in a script key dispatcher for one test and puts back whatever was
// installed before it (normally WidgetBridge's), so no later test runs
// without script key dispatch.
class ScopedScriptKeyDispatcher {
  public:
    explicit ScopedScriptKeyDispatcher(pulp::view::script_events::GlobalKeyDispatcher dispatcher)
        : previous_(pulp::view::script_events::set_global_key_dispatcher(dispatcher)) {}
    ~ScopedScriptKeyDispatcher() {
        pulp::view::script_events::set_global_key_dispatcher(previous_);
    }
    ScopedScriptKeyDispatcher(const ScopedScriptKeyDispatcher&) = delete;
    ScopedScriptKeyDispatcher& operator=(const ScopedScriptKeyDispatcher&) = delete;

  private:
    pulp::view::script_events::GlobalKeyDispatcher previous_;
};

// keyCode 49 == kVK_Space — the key hosts bind to transport (play/stop), so it
// arrives via performKeyEquivalent: before keyDown:.
NSEvent* make_space_event() {
    return [NSEvent keyEventWithType:NSEventTypeKeyDown
                            location:NSZeroPoint
                       modifierFlags:0
                           timestamp:0
                        windowNumber:0
                             context:nil
                          characters:@" "
         charactersIgnoringModifiers:@" "
                           isARepeat:NO
                             keyCode:49];
}

PulpPluginView* make_pulp_plugin_view(pulp::view::View* root) {
    Class cls = NSClassFromString(@"PulpPluginView");
    if (cls == nil) return nil;
    PulpPluginView* view =
        [[(PulpPluginView*)[cls alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)] autorelease];
    view.rootView = root;
    return view;
}

}  // namespace

TEST_CASE("standalone keyDown routes a claimed materialized navigation root",
          "[mac][platform][keyboard][navigation-focus]") {
    using namespace pulp::view;

    TestRoot root;
    pulp::state::StateStore store;
    ScriptEngine engine;
    WidgetBridge bridge(engine, root, store);
    bridge.load_script(R"JS(
        var navigation_hits = 0;
        document.addEventListener('keydown', function (event) {
            if (event.key === 'ArrowDown') {
                navigation_hits += 1;
                event.preventDefault();
            }
        });
        claimDocumentNavigationFocus();
    )JS");
    REQUIRE(root.accepts_navigation_input());

    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    REQUIRE(view != nil);
    [view keyDown:make_down_event()];

    REQUIRE(engine.evaluate("navigation_hits").getWithDefault<int>(0) == 1);
}

TEST_CASE("one unclaimed arrow press reaches a script listener once",
          "[mac][platform][keyboard][navigation-focus]") {
    using namespace pulp::view;

    // AppKit offers a key down to performKeyEquivalent: before sending
    // keyDown:. Only a Command chord is exclusive to that first offer --
    // a plain key always arrives again through keyDown:. Fanning an
    // unmodified key out to the script layer from both entry points makes
    // one physical press read as two, which is what opens a listbox on its
    // second item and skips every other item thereafter. The navigation
    // claim cannot cover this case: the press that opens the menu happens
    // before any claim exists.
    TestRoot root;
    pulp::state::StateStore store;
    ScriptEngine engine;
    WidgetBridge bridge(engine, root, store);
    bridge.load_script(R"JS(
        var window_hits = 0;
        var doc_hits = 0;
        window.addEventListener('keydown', function (e) {
            if (e.key === 'ArrowDown') window_hits += 1;
        });
        document.addEventListener('keydown', function (e) {
            if (e.key === 'ArrowDown') doc_hits += 1;
        });
    )JS");

    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    if (view == nil) { WARN("PulpView not registered; skipping"); return; }
    REQUIRE_FALSE(root.accepts_navigation_input());

    BOOL claimed = [view performKeyEquivalent:make_down_event()];
    if (!claimed) [view keyDown:make_down_event()];

    // CONTROL: the press must land at all. A zero here would mean this
    // harness cannot observe delivery, and the counts below would be
    // satisfied by a dead channel rather than by correct routing.
    REQUIRE(engine.evaluate("window_hits").getWithDefault<int>(0) > 0);

    CHECK(engine.evaluate("window_hits").getWithDefault<int>(0) == 1);
    CHECK(engine.evaluate("doc_hits").getWithDefault<int>(0) == 1);
}

TEST_CASE("a Command chord still reaches script listeners through pKE",
          "[mac][platform][keyboard][navigation-focus]") {
    using namespace pulp::view;

    // A Command chord never arrives via keyDown:, so performKeyEquivalent:
    // is its only route to the script layer. This is the reason the
    // override fans out at all, and it must survive the plain-key gate.
    TestRoot root;
    pulp::state::StateStore store;
    ScriptEngine engine;
    WidgetBridge bridge(engine, root, store);
    bridge.load_script(R"JS(
        var chord_hits = 0;
        window.addEventListener('keydown', function (e) {
            if (e.metaKey) chord_hits += 1;
        });
    )JS");

    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    if (view == nil) { WARN("PulpView not registered; skipping"); return; }

    [view performKeyEquivalent:make_cmd_shift_option_v_event()];
    CHECK(engine.evaluate("chord_hits").getWithDefault<int>(0) == 1);
}

TEST_CASE("performKeyEquivalent: routes Cmd-modified chord to rootView->on_global_key",
          "[mac][platform][keyboard][wireup][2128]") {
    using namespace pulp::view;

    // 1. Build the same arrangement design-tool's main builds.
    TestRoot root;
    int hits = 0;
    KeyCode last_key = KeyCode::unknown;
    uint16_t last_mods = 0;
    bool last_is_down = false;
    root.on_global_key = [&](const KeyEvent& e) -> bool {
        ++hits;
        last_key = e.key;
        last_mods = e.modifiers;
        last_is_down = e.is_down;
        return false;
    };

    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    if (view == nil) {
        WARN("PulpView class not registered — skipping platform test "
             "(expected when pulp::view isn't linked in)");
        return;
    }

    // The whole point: AppKit calls -performKeyEquivalent: for any chord
    // with Cmd held. PulpView's override must route the chord into
    // rootView->on_global_key instead of letting the responder chain consume
    // it. Spy on the script fan-out too: an
    // UNCONSUMED chord must keep the additive behavior — script dispatch
    // fires AND the override returns NO so menu shortcuts still work.
    g_script_hits = 0;
    BOOL handled = NO;
    {
        ScopedScriptKeyDispatcher spy(&counting_script_dispatcher);
        handled = [view performKeyEquivalent:make_cmd_comma_event()];
    }

    REQUIRE(handled == NO);
    REQUIRE(hits == 1);
    REQUIRE(g_script_hits == 1);
    REQUIRE(last_is_down == true);
    REQUIRE((last_mods & kModCmd) != 0);
    // Comma's W3C key form. The bridge translates keyCode==',' (ASCII 44)
    // by the same path, but here we only assert the rootView callback
    // received the chord — the forward_key_event → JS dispatch chain is
    // covered by test_platform_key_wireup.cpp.
}

TEST_CASE("performKeyEquivalent: consumed chord returns YES and does not double-fire",
          "[mac][platform][keyboard][wireup][commands]") {
    using namespace pulp::view;

    // The shell-owned CommandRegistry path installs on_global_key via
    // route_global_keys(); a claimed chord returns true. Model that with
    // a consuming lambda — the contract under test is the override's
    // response to consumption, not the registry lookup itself (pinned by
    // test_command_registry.cpp).
    TestRoot root;
    int hits = 0;
    root.on_global_key = [&](const KeyEvent&) -> bool {
        ++hits;
        return true;
    };

    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    if (view == nil) return;

    g_script_hits = 0;
    BOOL handled = NO;
    {
        ScopedScriptKeyDispatcher spy(&counting_script_dispatcher);
        handled = [view performKeyEquivalent:make_cmd_comma_event()];
    }

    // Consumed: YES stops AppKit's menu fallthrough; the script fan-out
    // is skipped so the same chord can't fire a JS 'keydown' too.
    REQUIRE(handled == YES);
    REQUIRE(hits == 1);
    REQUIRE(g_script_hits == 0);
}

TEST_CASE("performKeyEquivalent: no-op when rootView->on_global_key is null",
          "[mac][platform][keyboard][wireup][2128]") {
    // Defensive: the override must early-return when no hook is
    // installed (e.g., embedding contexts that drive their own key
    // routing). Otherwise we'd crash on null deref.
    using namespace pulp::view;

    TestRoot root;
    // root.on_global_key intentionally left null.

    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    if (view == nil) return;

    // Should not crash; should return NO so AppKit's default chain runs,
    // and the additive script fan-out must still happen.
    g_script_hits = 0;
    BOOL handled = NO;
    {
        ScopedScriptKeyDispatcher spy(&counting_script_dispatcher);
        handled = [view performKeyEquivalent:make_cmd_comma_event()];
    }
    REQUIRE(handled == NO);
    REQUIRE(g_script_hits == 1);
}

TEST_CASE("PulpView advertises NSTextInputClient protocol conformance",
          "[mac][platform][keyboard][text_input]") {
    using namespace pulp::view;

    TestRoot root;
    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    if (view == nil) return;

    REQUIRE([view conformsToProtocol:@protocol(NSTextInputClient)] == YES);
}

TEST_CASE("performKeyEquivalent: focused TextEditor handles paste-and-match-style before globals",
          "[mac][platform][keyboard][text_editor][clipboard]") {
    using namespace pulp::view;

    TestRoot root;
    root.set_bounds({0, 0, 320, 120});
    int global_hits = 0;
    root.on_global_key = [&](const KeyEvent&) {
        ++global_hits;
        return false;
    };

    auto editor_owned = std::make_unique<TextEditor>();
    auto* editor = editor_owned.get();
    editor->set_bounds({0, 0, 160, 32});
    editor->set_text("a");
    editor->set_caret_pos(static_cast<int>(editor->text().size()));
    root.add_child(std::move(editor_owned));

    editor->on_focus_changed(true);
    editor->claim_input_focus();
    pulp::platform::Clipboard::set_text("b");

    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    if (view == nil) return;

    g_script_hits = 0;
    BOOL handled = NO;
    {
        ScopedScriptKeyDispatcher spy(&counting_script_dispatcher);
        handled = [view performKeyEquivalent:make_cmd_shift_option_v_event()];
    }

    REQUIRE(handled == YES);
    REQUIRE(editor->text() == "ab");
    REQUIRE(global_hits == 0);
    REQUIRE(g_script_hits == 0);
}

TEST_CASE("PulpView keyDown offers Tab to focused TextEditor before focus traversal",
          "[mac][platform][keyboard][text_editor][tab]") {
    using namespace pulp::view;

    TestRoot root;
    root.set_bounds({0, 0, 320, 120});

    auto editor_owned = std::make_unique<TextEditor>();
    auto* editor = editor_owned.get();
    editor->set_bounds({0, 0, 160, 32});
    editor->set_text("a");
    editor->set_caret_pos(static_cast<int>(editor->text().size()));
    editor->tab_behavior = TextEditor::TabBehavior::insert_tab;
    root.add_child(std::move(editor_owned));

    editor->on_focus_changed(true);
    editor->claim_input_focus();

    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    if (view == nil) return;

    [view keyDown:make_tab_event()];
    REQUIRE(editor->text() == "a\t");
    REQUIRE(editor->has_focus());
}

TEST_CASE("PulpView keyDown still traverses focus when TextEditor leaves Tab unhandled",
          "[mac][platform][keyboard][text_editor][tab]") {
    using namespace pulp::view;

    TestRoot root;
    root.set_bounds({0, 0, 320, 120});

    auto first_owned = std::make_unique<TextEditor>();
    auto* first = first_owned.get();
    first->set_bounds({0, 0, 120, 32});
    first->set_text("first");

    auto second_owned = std::make_unique<TextEditor>();
    auto* second = second_owned.get();
    second->set_bounds({0, 40, 120, 32});
    second->set_text("second");

    root.add_child(std::move(first_owned));
    root.add_child(std::move(second_owned));

    first->on_focus_changed(true);
    first->claim_input_focus();

    auto view_holder = make_pulp_view(&root);
    PulpView* view = view_holder.get();
    if (view == nil) return;

    [view keyDown:make_tab_event()];
    REQUIRE_FALSE(first->has_focus());
    REQUIRE(second->has_focus());
    REQUIRE(pulp::view::View::focused_input_ == second);
}

// The DAW-spacebar fix, on the EMBEDDED plugin view (what REAPER/Logic/Live host).
// A host binds the spacebar to transport (play/stop), and macOS routes it through
// performKeyEquivalent: BEFORE keyDown:. With a text field focused, the plugin view
// must consume it there and return YES, or the host steals it and the typed space
// never reaches the field. Pre-fix, PulpPluginView::performKeyEquivalent only
// handled Cmd-chords and returned NO for a plain space — this pins the fix.
TEST_CASE("PulpPluginView performKeyEquivalent: focused TextEditor consumes the spacebar",
          "[mac][platform][keyboard][plugin][text][daw-transport]") {
    using namespace pulp::view;

    TestRoot root;
    root.set_bounds({0, 0, 320, 120});
    int global_hits = 0;
    root.on_global_key = [&](const KeyEvent&) { ++global_hits; return false; };

    auto editor_owned = std::make_unique<TextEditor>();
    auto* editor = editor_owned.get();
    editor->set_bounds({0, 0, 160, 32});
    editor->set_text("hi");
    editor->set_caret_pos(static_cast<int>(editor->text().size()));
    root.add_child(std::move(editor_owned));
    editor->on_focus_changed(true);
    editor->claim_input_focus();

    PulpPluginView* view = make_pulp_plugin_view(&root);
    if (view == nil) {
        editor->release_input_focus();
        WARN("PulpPluginView class not registered — skipping platform test");
        return;
    }

    BOOL handled = [view performKeyEquivalent:make_space_event()];
    editor->release_input_focus();

    // Consumed here → AppKit stops, so the host's transport shortcut never fires
    // and the space stayed inside the plugin instead of leaking to a global.
    REQUIRE(handled == YES);
    REQUIRE(global_hits == 0);
}

// The other half: with NO text field focused, performKeyEquivalent: must NOT eat
// the spacebar, so the host keeps transport (play/stop) whenever you aren't typing.
TEST_CASE("PulpPluginView performKeyEquivalent: spacebar passes through with no focused field",
          "[mac][platform][keyboard][plugin][text][daw-transport]") {
    using namespace pulp::view;

    TestRoot root;
    root.set_bounds({0, 0, 320, 120});

    // A TextEditor exists but is deliberately NOT focused — pulp_focus_under_root
    // re-validates by identity against this root, so any stale process-global focus
    // from a prior test does not match here.
    auto editor_owned = std::make_unique<TextEditor>();
    editor_owned->set_bounds({0, 0, 160, 32});
    root.add_child(std::move(editor_owned));

    PulpPluginView* view = make_pulp_plugin_view(&root);
    if (view == nil) return;

    BOOL handled = [view performKeyEquivalent:make_space_event()];
    REQUIRE(handled == NO);  // host still gets the spacebar for transport
}

// ── Open-settings convention (kCommandOpenSettings) through the plugin host ──
//
// The DAW owns the keyboard. The plugin's Cmd-chord route used to stop at the
// focused view, so a framework-level global hook (a CommandRegistry carrying
// the open-settings chord) never fired in an embedded editor. These cases pin
// both halves: a claimed chord is consumed, an unclaimed one forwards.

TEST_CASE("PulpPluginView performKeyEquivalent: a claimed Cmd chord reaches on_global_key",
          "[mac][platform][keyboard][plugin][settings]") {
    using namespace pulp::view;

    TestRoot root;
    int global_hits = 0;
    KeyCode last_key = KeyCode::unknown;
    uint16_t last_mods = 0;
    root.on_global_key = [&](const KeyEvent& e) {
        ++global_hits;
        last_key = e.key;
        last_mods = e.modifiers;
        return true;   // a CommandRegistry that claimed the chord
    };

    PulpPluginView* view = make_pulp_plugin_view(&root);
    if (view == nil) return;

    BOOL handled = [view performKeyEquivalent:make_cmd_comma_event()];

    REQUIRE(handled == YES);
    REQUIRE(global_hits == 1);
    // The chord arrives NAMED: kVK_ANSI_Comma must map to the comma key or
    // no ShortcutMap binding can ever match it.
    REQUIRE(last_key == kKeyComma);
    REQUIRE((last_mods & kModCmd) != 0);
}

TEST_CASE("PulpPluginView performKeyEquivalent: an unclaimed Cmd chord forwards to the DAW",
          "[mac][platform][keyboard][plugin][settings]") {
    using namespace pulp::view;

    TestRoot root;
    int global_hits = 0;
    root.on_global_key = [&](const KeyEvent&) { ++global_hits; return false; };

    PulpPluginView* view = make_pulp_plugin_view(&root);
    if (view == nil) return;

    BOOL handled = [view performKeyEquivalent:make_cmd_comma_event()];

    // The hook saw the chord and declined it; NO keeps the host's own
    // shortcuts (and transport) working exactly as before the fallthrough
    // existed.
    REQUIRE(handled == NO);
    REQUIRE(global_hits == 1);
}

TEST_CASE("PulpPluginView performKeyEquivalent: a focused field declining passes the chord to the global hook",
          "[mac][platform][keyboard][plugin][settings]") {
    using namespace pulp::view;

    TestRoot root;
    root.set_bounds({0, 0, 320, 120});
    int global_hits = 0;
    root.on_global_key = [&](const KeyEvent&) { ++global_hits; return true; };

    auto editor_owned = std::make_unique<TextEditor>();
    auto* editor = editor_owned.get();
    editor->set_bounds({0, 0, 160, 32});
    editor->set_text("hi");
    root.add_child(std::move(editor_owned));
    editor->on_focus_changed(true);
    editor->claim_input_focus();

    PulpPluginView* view = make_pulp_plugin_view(&root);
    if (view == nil) {
        editor->release_input_focus();
        return;
    }

    BOOL handled = [view performKeyEquivalent:make_cmd_comma_event()];
    const std::string text_after = editor->text();
    editor->release_input_focus();

    // The TextEditor has no use for Cmd+, — it declines, the global hook
    // claims, and the field's text is untouched.
    REQUIRE(handled == YES);
    REQUIRE(global_hits == 1);
    REQUIRE(text_after == "hi");
}
