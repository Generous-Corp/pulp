// test_plugin_view_host_key_focus.mm — host keyboard-etiquette, part 2.
//
// Part 1 (acceptsFirstResponder gated on View::focused_input_) stopped the
// editor from stealing the host window's keyboard on every click. This file
// pins the two follow-up contracts that make TEXT INPUT (type-in fields)
// host-polite as well:
//
//  1. RESTORE, don't drop: when a widget releases text-input focus, the
//     window's first responder must return to the host view that held it
//     BEFORE the claim — not to nil. Handing nil leaves hosts like Logic
//     with dead keyboard routing (Musical Typing stays silent after a
//     type-in commit until the user resets the track).
//  2. The HOST's grab wins: if the host moves first responder away while a
//     widget still holds the input slot (user clicked a host control with a
//     type-in open), the widget's text input must END — slot cleared,
//     on_focus_changed(false) delivered so the editing UI can commit —
//     instead of acceptsFirstResponder staying true and re-stealing the
//     keyboard on the next event.
//
// Also covers the MRC-safety contract of the saved prior responder: it is
// validated BY IDENTITY against the window's live view tree before restore,
// so a responder that left the window degrades to nil instead of a dangling
// objc_msgSend.
//
// Mac CPU host only (the GPU view class shares the same helper functions
// and mirrors the same overrides in plugin_view_host_mac.mm).

#include <catch2/catch_test_macros.hpp>

#include <pulp/canvas/canvas.hpp>
#include <pulp/view/modal.hpp>
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/pointer_dispatch.hpp>
#include <pulp/view/text_editor.hpp>
#include <pulp/view/ui_components.hpp>
#include <pulp/view/view.hpp>

#if defined(__APPLE__)
#include <atomic>
#include <functional>
#include <memory>
#include <vector>
#include <new>
#include <stdexcept>

#import <Cocoa/Cocoa.h>
#include <objc/message.h>
#include <objc/runtime.h>

using namespace pulp::view;

// Stand-in for the host's own key-routing view (the responder Logic's
// Musical Typing depends on).
@interface PulpTestHostField : NSView
@end
@implementation PulpTestHostField
- (BOOL)acceptsFirstResponder {
    return YES;
}
@end

// The DAW's own view, one level up from the embedded editor. Counting what
// lands here is the only way to tell "the editor consumed it" apart from
// "the editor dropped it" — both look identical from inside the editor, and
// only one of them kills the host's spacebar.
@interface PulpTestForwardRecorder : NSView
@property(nonatomic, assign) int forwardedKeyDowns;
@end
@implementation PulpTestForwardRecorder
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (void)keyDown:(NSEvent*)event {
    (void)event;
    _forwardedKeyDowns++;
}
@end

// A DAW view that offers key equivalents to its subviews (the plug-in editor)
// first, then claims Space and Return for its transport, and records keys.
@interface PulpTestTransportHost : NSView
@property(nonatomic, assign) int forwardedKeyDowns;
@property(nonatomic, assign) int claimed;
@property(nonatomic, strong) NSView* redirectTo; // takes the keyboard here on a key
@end
@implementation PulpTestTransportHost
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (void)keyDown:(NSEvent*)event {
    (void)event;
    _forwardedKeyDowns++;
    if (_redirectTo)
        [self.window makeFirstResponder:_redirectTo];
}
- (BOOL)performKeyEquivalent:(NSEvent*)event {
    if ([super performKeyEquivalent:event])
        return YES;
    if (event.keyCode == 49 || event.keyCode == 36) {
        _claimed++;
        return YES;
    }
    return NO;
}
@end

// A DAW view that, while handling a forwarded key, moves the keyboard to one of
// its own controls (a host shortcut that focuses a host field).
@interface PulpTestRedirectingHost : NSView
@property(nonatomic, assign) int forwardedKeyDowns;
@property(nonatomic, strong) NSView* redirectTo;
@property(nonatomic, copy) void (^afterRedirect)(void); // runs inside the DAW's handler
@end
@implementation PulpTestRedirectingHost
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (void)keyDown:(NSEvent*)event {
    (void)event;
    _forwardedKeyDowns++;
    if (_redirectTo)
        [self.window makeFirstResponder:_redirectTo];
    if (_afterRedirect)
        _afterRedirect();
}
@end

// The focus-sync entry point is an internal method on the embedded NSView;
// declare it so the test can drive the exact code path mouseDown/mouseUp/
// keyDown use, without synthesizing NSEvents.
// Attached to a view as an associated object; its dealloc records that the view
// it was attached to has been freed.
static bool g_pulp_test_view_freed = false;
@interface PulpTestDeallocWitness : NSObject
@end
@implementation PulpTestDeallocWitness
- (void)dealloc {
    g_pulp_test_view_freed = true;
    [super dealloc];
}
@end

@interface NSView (PulpKeyFocusTestHooks)
- (void)syncKeyFocus;
@end

namespace {

class FocusRecordingView : public View {
public:
    void paint(pulp::canvas::Canvas&) override {}
    void on_focus_changed(bool gained) override {
        View::on_focus_changed(gained);
        if (!gained) ++lost_count;
    }
    // The editor grabs the DAW keyboard ONLY for a focused TEXT field. Defaults
    // true so the existing contract tests model a type-in; flip to false to model
    // an ordinary focused non-text widget. An open ComboBox has a separate,
    // temporary navigation-input capability covered below.
    bool accepts_text_input() const override { return text_input; }
    bool text_input = true;
    int lost_count = 0;
};

class FocusRecordingTextEditor : public TextEditor {
public:
    void on_focus_changed(bool gained) override {
        TextEditor::on_focus_changed(gained);
        if (!gained) ++lost_count;
    }
    int lost_count = 0;
};

class BlurMutatingTextEditor : public TextEditor {
public:
    View* root = nullptr;
    View* remove_on_blur = nullptr;
    std::unique_ptr<View> removed;
    bool throw_on_blur = false;

    void on_focus_changed(bool gained) override {
        TextEditor::on_focus_changed(gained);
        if (!gained && root && remove_on_blur && !removed)
            removed = root->remove_child(remove_on_blur);
        if (!gained && throw_on_blur)
            throw std::runtime_error("blur callback failed");
    }
};

class ReusedAddressTextEditor : public FocusRecordingTextEditor {
public:
    static void* operator new(std::size_t size);
    static void operator delete(void* ptr) noexcept;
    static std::function<void()>& key_event_hook() {
        static std::function<void()> hook;
        return hook;
    }
    static bool& decline_tab_after_hook() {
        static bool decline = false;
        return decline;
    }

    bool on_key_event(const KeyEvent& e) override {
        auto& hook = key_event_hook();
        if (hook && e.is_down && (e.key == KeyCode::enter || e.key == KeyCode::tab)) {
            hook();
            return !(e.key == KeyCode::tab && decline_tab_after_hook());
        }
        return FocusRecordingTextEditor::on_key_event(e);
    }
};

alignas(ReusedAddressTextEditor) unsigned char
    reused_text_editor_storage[sizeof(ReusedAddressTextEditor)];
bool reused_text_editor_in_use = false;

void* ReusedAddressTextEditor::operator new(std::size_t size) {
    if (reused_text_editor_in_use || size > sizeof(reused_text_editor_storage))
        throw std::bad_alloc();
    reused_text_editor_in_use = true;
    return reused_text_editor_storage;
}

void ReusedAddressTextEditor::operator delete(void* ptr) noexcept {
    if (ptr == reused_text_editor_storage)
        reused_text_editor_in_use = false;
}

// A focused text field whose consumption answers the test dictates, so a case
// can pin what happens to a key the field DECLINED: the half that breaks.
// A text field that runs `on_close` on ⌘W and then declines the chord.
class DecliningClosingField : public View {
  public:
    void paint(pulp::canvas::Canvas&) override {}
    bool accepts_text_input() const override {
        return true;
    }
    bool on_key_event(const KeyEvent& e) override {
        if (e.is_down && e.key == KeyCode::w && on_close)
            on_close();
        return false;
    }
    std::function<void()> on_close;
};

// A text field that takes ⌘W and runs `on_close` while handling it.
class ClosingTextInputView : public View {
  public:
    void paint(pulp::canvas::Canvas&) override {}
    bool accepts_text_input() const override {
        return true;
    }
    bool on_key_event(const KeyEvent& e) override {
        if (!e.is_down || e.key != KeyCode::w || (e.modifiers & pulp::view::kModCmd) == 0)
            return false;
        ++closes;
        if (on_close)
            on_close();
        return true;
    }
    std::function<void()> on_close;
    int closes = 0;
};

class ScriptedTextInputView : public View {
  public:
    void paint(pulp::canvas::Canvas&) override {}
    bool accepts_text_input() const override {
        return true;
    }
    bool on_key_event(const KeyEvent& e) override {
        return e.key == claims && e.modifiers == claims_modifiers;
    }
    KeyCode claims = KeyCode::unknown;
    std::uint16_t claims_modifiers = 0;
};

class TeardownOnBlurInputView : public ScriptedTextInputView {
  public:
    std::function<void()> on_blur;

    void on_focus_changed(bool gained) override {
        View::on_focus_changed(gained);
        if (!gained && on_blur)
            on_blur();
    }
};

struct FocusGuard {
    FocusGuard() { View::focused_input_ = nullptr; }
    ~FocusGuard() { View::focused_input_ = nullptr; }
};

NSView* find_view_with_class_name(NSView* parent, NSString* class_name) {
    for (NSView* sub in parent.subviews) {
        if ([NSStringFromClass(sub.class) isEqualToString:class_name])
            return sub;
        NSView* nested = find_view_with_class_name(sub, class_name);
        if (nested) return nested;
    }
    return nil;
}

NSView* find_pulp_plugin_view(NSView* parent) {
    return find_view_with_class_name(parent, @"PulpPluginView");
}

NSEvent* make_key_event(unsigned short keyCode,
                        NSEventModifierFlags mods,
                        NSString* chars);

}  // namespace

TEST_CASE("PluginViewHost (mac CPU) — the editor takes the keyboard only while a "
          "field is focused; a host grab still ends text input",
          "[plugin-view-host][key-focus][mac][cpu]") {
    @autoreleasepool {
        FocusGuard guard;

        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 600)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — key-focus contract test skipped.");
        }

        FocusRecordingView root;
        PluginViewHost::Options opts;
        opts.size = {800u, 600u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)window.contentView);

        NSView* pulp_view = find_pulp_plugin_view(window.contentView);
        REQUIRE(pulp_view != nil);
        REQUIRE([pulp_view respondsToSelector:@selector(syncKeyFocus)]);

        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [window.contentView addSubview:host_field];
        REQUIRE([window makeFirstResponder:host_field]);
        REQUIRE(window.firstResponder == host_field);

        SECTION("claim takes the keyboard; release HANDS IT BACK to the host so DAW "
                "transport / Musical Typing resume") {
            root.claim_input_focus();
            [pulp_view syncKeyFocus];
            REQUIRE(window.firstResponder == pulp_view);
            REQUIRE([pulp_view acceptsFirstResponder]);  // a field is focused

            root.release_input_focus();
            [pulp_view syncKeyFocus];
            // Contract: with no field focused the editor restores the responder
            // that routed the DAW keyboard before the type-in. `nil` is not enough:
            // Logic's Musical Typing remains silent until its responder is restored.
            REQUIRE(window.firstResponder == host_field);
            REQUIRE_FALSE([pulp_view acceptsFirstResponder]);
        }

        SECTION("host re-grab while a widget holds the slot ends its text "
                "input instead of re-stealing") {
            root.claim_input_focus();
            [pulp_view syncKeyFocus];
            REQUIRE(window.firstResponder == pulp_view);
            REQUIRE(root.lost_count == 0);

            // The host takes the keyboard back (user clicked a host control).
            REQUIRE([window makeFirstResponder:host_field]);
            REQUIRE(window.firstResponder == host_field);

            // resignFirstResponder must have ended the widget's text input:
            // slot cleared, focus-lost delivered (the widget commits its
            // type-in there). With no field focused the view no longer accepts
            // first responder, so the DAW keeps the keyboard.
            REQUIRE(View::focused_input_ == nullptr);
            REQUIRE(root.lost_count == 1);
            REQUIRE_FALSE([pulp_view acceptsFirstResponder]);  // no field focused
        }

        SECTION("the host can still reclaim the keyboard explicitly (clicks its "
                "own control) — the editor does not fight it") {
            root.claim_input_focus();
            [pulp_view syncKeyFocus];
            REQUIRE(window.firstResponder == pulp_view);

            // Host makes one of its own views first responder. The editor must
            // let it (it only re-grabs on a fresh focus interaction), so the
            // host keeps the keyboard.
            REQUIRE([window makeFirstResponder:host_field]);
            root.release_input_focus();
            [pulp_view syncKeyFocus];  // wants=false → no grab, no fight
            REQUIRE(window.firstResponder == host_field);
        }

        host->detach();
        host.reset();
        [window close];
    }
}

// The event-independent focus-sync contract. syncKeyFocus is invoked on every
// discrete key/mouse event AND — the fix this pins — on the host's frame tick
// (the CVDisplayLink main-thread block in MacPluginViewHost / MacGpuPluginViewHost).
// That extra cadence matters when the focus slot clears WITHOUT a following
// event: a generation that FAILS (the JS pump releases the prompt field but no
// key/mouse event follows) or any programmatic blur. Without a tick-driven sync
// the editor stays first responder after such a clear and swallows the DAW's
// Musical Typing until close/reopen. Here we clear the slot PROGRAMMATICALLY (no
// NSEvent) and prove the actual CPU host frame tick resigns first responder and
// hands the keyboard back. A no-op idle callback deliberately holds the
// display-link gate open; pumping the main run loop lets its queued tick run.
// This makes the regression test discriminate the call-site wiring: deleting
// the frame-tick sync leaves the editor stuck and fails the assertion below.
// The GPU host mirrors the identical override and call site.
TEST_CASE("PluginViewHost (mac CPU) — a programmatic focus clear (no event) "
          "hands the keyboard back on the next syncKeyFocus tick",
          "[plugin-view-host][key-focus][mac][cpu][frame-tick]") {
    @autoreleasepool {
        FocusGuard guard;

        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — frame-tick focus-sync test skipped.");
        }

        FocusRecordingView root;
        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)window.contentView);
        std::atomic<int> frame_ticks{0};
        host->set_idle_callback([&] {
            frame_ticks.fetch_add(1, std::memory_order_relaxed);
        });

        NSView* pulp_view = find_pulp_plugin_view(window.contentView);
        REQUIRE(pulp_view != nil);

        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [window.contentView addSubview:host_field];
        REQUIRE([window makeFirstResponder:host_field]);

        // A text field is focused and the editor holds first responder — the
        // mid-type state right before a doomed generation resolves.
        root.claim_input_focus();
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == pulp_view);  // positive control: keyboard held
        REQUIRE([pulp_view acceptsFirstResponder]);

        // The generation FAILS: the slot is released programmatically, with NO
        // key/mouse event delivered. First responder is UNCHANGED at this instant
        // (the editor still holds it) — exactly the stuck state the old,
        // event-only sync left behind.
        root.release_input_focus();
        REQUIRE(View::focused_input_ == nullptr);
        REQUIRE(window.firstResponder == pulp_view);   // still stuck pre-tick

        // Let the display-link callback queue and execute a main-thread frame
        // tick. No key/mouse event and no direct syncKeyFocus call occurs here.
        const int ticks_before_release =
            frame_ticks.load(std::memory_order_relaxed);
        NSDate* deadline = [NSDate dateWithTimeIntervalSinceNow:1.0];
        while (window.firstResponder == pulp_view &&
               deadline.timeIntervalSinceNow > 0.0) {
            [[NSRunLoop mainRunLoop]
                runMode:NSDefaultRunLoopMode
                beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        if (frame_ticks.load(std::memory_order_relaxed) == ticks_before_release) {
            SUCCEED("No active CVDisplayLink — frame-tick focus-sync test skipped.");
            host->detach();
            host.reset();
            [window close];
            return;
        }
        REQUIRE(window.firstResponder == host_field);
        REQUIRE_FALSE([pulp_view acceptsFirstResponder]);

        host->detach();
        host.reset();
        [window close];
    }
}

// A focused NON-text widget (a closed ComboBox, a focusable container/root)
// must NOT make the editor grab the DAW keyboard — only a real text type-in
// does. Regression: clicking the sampler's Direction/Loop dropdown focused a
// focusable control, which left the editor first responder and swallowed every
// later key, so Logic transport (Space/R) AND Musical Typing (QWERTY → notes)
// died until the user clicked away. Pins acceptsFirstResponder/syncKeyFocus to
// an explicit input capability, not mere focusability.
TEST_CASE("PluginViewHost (mac CPU) — a focused non-text widget does NOT steal "
          "the DAW keyboard",
          "[plugin-view-host][key-focus][mac][cpu][non-text-focus]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 600)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — non-text-focus contract test skipped.");
        }

        FocusRecordingView root;
        PluginViewHost::Options opts;
        opts.size = {800u, 600u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)window.contentView);

        NSView* pulp_view = find_pulp_plugin_view(window.contentView);
        REQUIRE(pulp_view != nil);

        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [window.contentView addSubview:host_field];
        REQUIRE([window makeFirstResponder:host_field]);

        // Model clicking a focusable NON-text widget (e.g. the Direction dropdown):
        // it claims the focus slot, but accepts_text_input() is false.
        root.text_input = false;
        root.claim_input_focus();
        [pulp_view syncKeyFocus];
        // The editor must NOT take the keyboard — the host keeps it (transport keys
        // + Musical Typing keep working).
        REQUIRE_FALSE([pulp_view acceptsFirstResponder]);
        REQUIRE(window.firstResponder == host_field);

        // Flipping the same focused widget to a text field DOES grab — proving the
        // gate is the text-input capability, not the focus slot alone.
        root.text_input = true;
        [pulp_view syncKeyFocus];
        REQUIRE([pulp_view acceptsFirstResponder]);
        REQUIRE(window.firstResponder == pulp_view);

        root.release_input_focus();
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == host_field);
        host->detach();
        host.reset();
        [window close];
    }
}

TEST_CASE("PluginViewHost (mac CPU) — an open ComboBox borrows navigation keys "
          "and releases the DAW keyboard on close",
          "[plugin-view-host][key-focus][mac][cpu][combo]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 600)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — ComboBox navigation contract test skipped.");
        }

        View root;
        root.set_bounds({0, 0, 800, 600});
        auto owned = std::make_unique<ComboBox>();
        auto* combo = owned.get();
        combo->set_bounds({10, 10, 160, 24});
        combo->set_items({"A", "B", "C"});
        root.add_child(std::move(owned));

        PluginViewHost::Options opts;
        opts.size = {800u, 600u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)window.contentView);
        NSView* pulp_view = find_pulp_plugin_view(window.contentView);
        REQUIRE(pulp_view != nil);

        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [window.contentView addSubview:host_field];
        REQUIRE([window makeFirstResponder:host_field]);

        KeyEvent open{.key = KeyCode::enter, .is_down = true};
        REQUIRE(combo->on_key_event(open));
        [pulp_view syncKeyFocus];
        REQUIRE([pulp_view acceptsFirstResponder]);
        REQUIRE(window.firstResponder == pulp_view);

        [pulp_view keyDown:make_key_event(119, 0, @"")];  // End
        REQUIRE(combo->hovered_index() == 2);
        [pulp_view keyDown:make_key_event(36, 0, @"\r")];  // Return
        REQUIRE(combo->selected() == 2);
        REQUIRE_FALSE(combo->is_open());
        REQUIRE(window.firstResponder == host_field);

        host->detach();
        host.reset();
        [window close];
    }
}

// Two plugin editors open in one host process (e.g. two instances of the same
// plug-in). `View::focused_input_` is process-global, so the focus decisions
// must be scoped to each editor's OWN root — otherwise editor B steals or
// misroutes the keyboard when editor A holds a focused text field. This pins
// the root-scoping (`pulp_focus_under_root`).
TEST_CASE("PluginViewHost (mac CPU) — focus is scoped per editor; a second "
          "open editor neither accepts nor ends the first editor's focus",
          "[plugin-view-host][key-focus][mac][cpu][multi-editor]") {
    @autoreleasepool {
        FocusGuard guard;

        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 600)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — multi-editor focus test skipped.");
        }

        NSView* containerA =
            [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 400, 600)];
        NSView* containerB =
            [[NSView alloc] initWithFrame:NSMakeRect(400, 0, 400, 600)];
        [window.contentView addSubview:containerA];
        [window.contentView addSubview:containerB];

        FocusRecordingView rootA;
        FocusRecordingView rootB;
        PluginViewHost::Options opts;
        opts.size = {400u, 600u};
        opts.use_gpu = false;
        auto hostA = PluginViewHost::create(rootA, opts);
        auto hostB = PluginViewHost::create(rootB, opts);
        REQUIRE(hostA != nullptr);
        REQUIRE(hostB != nullptr);
        hostA->attach_to_parent((__bridge void*)containerA);
        hostB->attach_to_parent((__bridge void*)containerB);

        NSView* viewA = find_pulp_plugin_view(containerA);
        NSView* viewB = find_pulp_plugin_view(containerB);
        REQUIRE(viewA != nil);
        REQUIRE(viewB != nil);
        REQUIRE(viewA != viewB);

        // Focus a text widget in editor A only.
        rootA.claim_input_focus();
        REQUIRE(View::focused_input_ == &rootA);

        // An editor accepts first responder ONLY when its OWN tree holds the focused
        // text-input slot. focused_input_ is under editor A, so only A accepts it;
        // editor B (no focused field) leaves the keyboard with the DAW.
        REQUIRE([viewA acceptsFirstResponder]);
        REQUIRE_FALSE([viewB acceptsFirstResponder]);

        // Editor B syncing focus must not steal first responder; editor A's does.
        [viewB syncKeyFocus];
        REQUIRE(window.firstResponder != viewB);
        [viewA syncKeyFocus];
        REQUIRE(window.firstResponder == viewA);

        // Editor B resigning first responder must NOT end editor A's text input
        // (pulp_plugin_end_key_input is root-scoped).
        [viewB resignFirstResponder];
        REQUIRE(View::focused_input_ == &rootA);
        REQUIRE(rootA.lost_count == 0);

        hostA->detach();
        hostB->detach();
        hostA.reset();
        hostB.reset();
        [window close];
    }
}

// ── Hosted text-input key routing ────────────────────────────────────────────
//
// The embedded (AU/DAW) view must route keys like the standalone host does:
//   • arrow keys NAVIGATE — they must NOT also be inserted as text. macOS
//     reports arrows as private-use codepoints (0xF700–0xF8FF), so a naive
//     "insert event.characters" path types tofu (□) into the field on every
//     arrow press (the bug that motivated this file's key-routing fixes).
//   • Shift+arrow EXTENDS the selection.
//   • Printable keys insert.
//   • ⌘A / ⌘C / ⌘V / ⌘X / ⌘Z arrive via performKeyEquivalent: (the host eats
//     them otherwise) and must reach the focused editor — here, ⌘A select-all.
//
// Driven through the real -keyDown:/-performKeyEquivalent: overrides with
// synthesized NSEvents, so this pins the actual hosted-view code path headless,
// with no DAW.
namespace {

NSEvent* make_key_event(unsigned short keyCode,
                        NSEventModifierFlags mods,
                        NSString* chars) {
    return [NSEvent keyEventWithType:NSEventTypeKeyDown
                           location:NSZeroPoint
                      modifierFlags:mods
                          timestamp:0
                       windowNumber:0
                            context:nil
                         characters:chars
        charactersIgnoringModifiers:chars
                          isARepeat:NO
                            keyCode:keyCode];
}

// macOS function-key codepoints (what -[NSEvent characters] returns for arrows).
constexpr unichar kNSLeftArrow = 0xF702;
constexpr unichar kNSRightArrow = 0xF703;
constexpr unichar kNSF1 = 0xF704;

}  // namespace

TEST_CASE("PluginViewHost (mac CPU) — hosted key routing: arrows navigate "
          "without inserting tofu, ⌘A selects all, printable keys insert",
          "[plugin-view-host][key-routing][mac][cpu]") {
    @autoreleasepool {
        FocusGuard guard;

        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — hosted key-routing test skipped.");
        }

        View root;
        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)window.contentView);

        NSView* pulp_view = find_pulp_plugin_view(window.contentView);
        REQUIRE(pulp_view != nil);

        // A focused single-line editor inside the host's root tree.
        auto editor_owned = std::make_unique<ReusedAddressTextEditor>();
        ReusedAddressTextEditor* editor = editor_owned.get();
        editor->set_text("abc");
        root.add_child(std::move(editor_owned));
        editor->claim_input_focus();
        editor->set_caret_pos(0);
        REQUIRE(View::focused_input_ == editor);

        SECTION("right arrow moves the caret and inserts NO character") {
            [pulp_view keyDown:make_key_event(
                124, 0,
                [NSString stringWithCharacters:&kNSRightArrow length:1])];
            // The bug: the arrow's private-use codepoint got inserted as text.
            REQUIRE(editor->text() == "abc");
            REQUIRE(editor->caret_pos() == 1);
            REQUIRE_FALSE(editor->has_selection());
        }

        SECTION("shift+right extends the selection, still no insertion") {
            [pulp_view keyDown:make_key_event(
                124, NSEventModifierFlagShift,
                [NSString stringWithCharacters:&kNSRightArrow length:1])];
            REQUIRE(editor->text() == "abc");
            REQUIRE(editor->has_selection());
        }

        SECTION("left arrow at start stays put and inserts nothing") {
            [pulp_view keyDown:make_key_event(
                123, 0,
                [NSString stringWithCharacters:&kNSLeftArrow length:1])];
            REQUIRE(editor->text() == "abc");
            REQUIRE(editor->caret_pos() == 0);
        }

        SECTION("printable key inserts text") {
            editor->set_caret_pos(3);  // end
            [pulp_view keyDown:make_key_event(7, 0, @"x")];  // keyCode 7 = 'x'
            REQUIRE(editor->text() == "abcx");
        }

        SECTION("Tab moves focus without inserting a tab character") {
            editor->set_caret_pos(3);
            [pulp_view keyDown:make_key_event(48, 0, @"\t")];  // 48 = Tab
            REQUIRE(editor->text() == "abc");
            REQUIRE(View::focused_input_ == nullptr);
            REQUIRE(editor->lost_count == 1);
        }

        SECTION("unhandled function key inserts no private-use character") {
            editor->set_caret_pos(3);
            [pulp_view keyDown:make_key_event(
                122, 0,
                [NSString stringWithCharacters:&kNSF1 length:1])];
            REQUIRE(editor->text() == "abc");
            REQUIRE(editor->caret_pos() == 3);
        }

        SECTION("printable key revalidates focus after synchronous text teardown") {
            bool removed = false;
            editor->on_change = [&](const std::string&) {
                if (removed) return;
                removed = true;
                auto removed_child = root.remove_child(editor);
                removed_child.reset();
            };
            editor->set_caret_pos(3);
            [pulp_view keyDown:make_key_event(7, 0, @"x")];  // keyCode 7 = 'x'
            REQUIRE(removed);
            REQUIRE(root.child_count() == 0);
            REQUIRE(View::focused_input_ == nullptr);
        }

        SECTION("Return revalidates focus after synchronous command teardown") {
            std::unique_ptr<View> detached;
            editor->on_return = [&](const std::string&) {
                View::focused_input_ = nullptr;
                detached = root.remove_child(editor);
            };
            [pulp_view keyDown:make_key_event(36, 0, @"\r")];  // 36 = Return
            REQUIRE(detached != nullptr);
            REQUIRE(editor->lost_count == 0);
            REQUIRE(View::focused_input_ == nullptr);
        }

        SECTION("Return callback can transfer focus without blurring replacement") {
            auto next_owned = std::make_unique<FocusRecordingTextEditor>();
            FocusRecordingTextEditor* next = next_owned.get();
            root.add_child(std::move(next_owned));
            editor->on_return = [&](const std::string&) {
                editor->on_focus_changed(false);
                editor->release_input_focus();
                next->on_focus_changed(true);
                next->claim_input_focus();
            };
            [pulp_view keyDown:make_key_event(36, 0, @"\r")];  // 36 = Return
            REQUIRE(View::focused_input_ == next);
            REQUIRE(next->lost_count == 0);
            REQUIRE(next->has_focus());
        }

        SECTION("Return teardown plus same-address replacement keeps replacement focused") {
            ReusedAddressTextEditor* replacement = nullptr;
            bool same_address = false;
            ReusedAddressTextEditor::key_event_hook() = [&] {
                auto removed = root.remove_child(editor);
                removed.reset();
                auto replacement_owned = std::make_unique<ReusedAddressTextEditor>();
                replacement = replacement_owned.get();
                same_address = replacement == editor;
                root.add_child(std::move(replacement_owned));
                replacement->on_focus_changed(true);
                replacement->claim_input_focus();
            };
            [pulp_view keyDown:make_key_event(36, 0, @"\r")];  // 36 = Return
            ReusedAddressTextEditor::key_event_hook() = {};
            REQUIRE(same_address);
            REQUIRE(View::focused_input_ == replacement);
            REQUIRE(replacement->lost_count == 0);
            REQUIRE(replacement->has_focus());
        }

        SECTION("⌘A selects all via performKeyEquivalent") {
            editor->set_caret_pos(0);
            NSEvent* cmd_a =
                make_key_event(0, NSEventModifierFlagCommand, @"a");  // 0 = 'a'
            REQUIRE([pulp_view performKeyEquivalent:cmd_a] == YES);
            REQUIRE(editor->has_selection());
            auto [start, end] = editor->selection_range();
            REQUIRE(start == 0);
            REQUIRE(end == 3);
        }

        host->detach();
        host.reset();
        [window close];
    }
}

// A View whose on_key_event records every key it is asked to handle — a stand-in
// for an editor that might wire musical typing on on_key_event.
namespace {
struct NoteCaptureRoot : public pulp::view::View {
    std::vector<pulp::view::KeyCode> seen;
    bool on_key_event(const pulp::view::KeyEvent& e) override {
        if (e.is_down) seen.push_back(e.key);
        return e.is_down && e.key == pulp::view::KeyCode::a;
    }
};
}  // namespace

// Plugin contract: with NO focused input widget, a keystroke must NOT reach the
// editor root's on_key_event — the editor isn't first responder, so the DAW keeps
// the keyboard (transport keys + Musical Typing). A plugin must never route the
// bare computer keyboard into its own handling. (The standalone drives QWERTY
// musical typing through a different window host.)
TEST_CASE("PluginViewHost (mac CPU) — unfocused keys stay with the DAW, not the "
          "editor root",
          "[plugin-view-host][key-routing][mac][cpu]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — hosted root-key test skipped.");
        }
        NoteCaptureRoot root;
        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)window.contentView);
        NSView* pulp_view = find_pulp_plugin_view(window.contentView);
        REQUIRE(pulp_view != nil);
        REQUIRE(View::focused_input_ == nullptr);          // nothing focused
        REQUIRE_FALSE([pulp_view acceptsFirstResponder]);  // ...so we don't take keys

        // Even if a key is delivered, with nothing focused pulp_plugin_key_down must
        // NOT dispatch it to the editor root — it returns it to the host.
        [pulp_view keyDown:make_key_event(0, 0, @"a")];
        REQUIRE(root.seen.empty());

        host->detach();
        host.reset();
        [window close];
    }
}

// ── Focus affordance + release ───────────────────────────────────────────────
//
// Two host-keyboard-etiquette contracts the embedded view must honor:
//   #1 A click that focuses a text field must set its VISUAL focus state
//      (has_focus() → highlight border + blinking caret), not only route text.
//      The old path called claim_input_focus() alone, so a DAW-embedded field
//      took typing but showed no highlight/caret.
//   #3 Escape (any input) and Tab/Return (single-line) must BLUR the field so
//      focus_input clears — the host view then hands the keyboard back and DAW
//      transport keys (Space/R) work again until the field is re-focused.
namespace {

NSEvent* make_left_mouse_down(NSPoint loc) {
    return [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown
                             location:loc
                        modifierFlags:0
                            timestamp:0
                         windowNumber:0
                              context:nil
                          eventNumber:0
                           clickCount:1
                             pressure:1.0];
}

}  // namespace

TEST_CASE("PluginViewHost (mac CPU) — a click sets the field's visual focus "
          "(has_focus), and Escape/Return blur it to return the keyboard",
          "[plugin-view-host][focus-affordance][mac][cpu]") {
    @autoreleasepool {
        FocusGuard guard;

        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — focus-affordance test skipped.");
        }

        View root;
        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)window.contentView);
        NSView* pulp_view = find_pulp_plugin_view(window.contentView);
        REQUIRE(pulp_view != nil);

        // A single-line editor filling the root so any in-bounds click hits it.
        auto editor_owned = std::make_unique<BlurMutatingTextEditor>();
        BlurMutatingTextEditor* editor = editor_owned.get();
        editor->multi_line = false;
        editor->set_text("hello");
        editor->set_bounds({0, 0, 400, 200});
        root.add_child(std::move(editor_owned));

        SECTION("#1 click focuses the field — has_focus() becomes true") {
            REQUIRE_FALSE(editor->has_focus());
            [pulp_view mouseDown:make_left_mouse_down(NSMakePoint(200, 100))];
            REQUIRE(View::focused_input_ == editor);  // text routing
            REQUIRE(editor->has_focus());             // visual: border + caret
        }

        SECTION("#3 Escape blurs the focused field → keyboard returns to host") {
            editor->on_focus_changed(true);
            editor->claim_input_focus();
            REQUIRE(editor->has_focus());
            [pulp_view keyDown:make_key_event(53, 0, @"\x1b")];  // 53 = Escape
            REQUIRE_FALSE(editor->has_focus());
            REQUIRE(View::focused_input_ == nullptr);
        }

        SECTION("#3 Escape clears focus before a throwing blur callback") {
            editor->on_focus_changed(true);
            editor->claim_input_focus();
            editor->throw_on_blur = true;
            [pulp_view keyDown:make_key_event(53, 0, @"\x1b")];  // 53 = Escape
            REQUIRE(View::focused_input_ == nullptr);
        }

        SECTION("#3 Return blurs a single-line field but NOT a multi-line one") {
            editor->on_focus_changed(true);
            editor->claim_input_focus();
            [pulp_view keyDown:make_key_event(36, 0, @"\r")];  // 36 = Return
            REQUIRE_FALSE(editor->has_focus());  // single-line: committed + blurred

            // Multi-line editor: Return inserts a newline, focus is retained.
            auto ml_owned = std::make_unique<TextEditor>();
            TextEditor* ml = ml_owned.get();
            ml->multi_line = true;
            ml->set_bounds({0, 0, 400, 200});
            root.add_child(std::move(ml_owned));
            ml->on_focus_changed(true);
            ml->claim_input_focus();
            [pulp_view keyDown:make_key_event(36, 0, @"\r")];
            REQUIRE(ml->has_focus());  // multi-line keeps focus on Return
        }

        SECTION("#3 Escape does NOT force-blur a non-text focusable widget") {
            // A focusable NON-TextEditor view (e.g. a custom control that uses
            // Escape for its own purpose) must keep focus on Escape — only text
            // editors are force-blurred for the keyboard hand-back.
            struct FocusableView : View { void paint(pulp::canvas::Canvas&) override {} };
            auto fv_owned = std::make_unique<FocusableView>();
            View* fv = fv_owned.get();
            fv->set_focusable(true);
            fv->set_bounds({0, 0, 400, 200});
            root.add_child(std::move(fv_owned));
            fv->on_focus_changed(true);
            fv->claim_input_focus();
            REQUIRE(View::focused_input_ == fv);
            [pulp_view keyDown:make_key_event(53, 0, @"\x1b")];  // 53 = Escape
            REQUIRE(fv->has_focus());                 // not force-blurred
            REQUIRE(View::focused_input_ == fv);
        }

        SECTION("#3 click focus transfer revalidates target after blur callback") {
            editor->set_bounds({0, 0, 180, 200});
            auto target_owned = std::make_unique<FocusRecordingTextEditor>();
            FocusRecordingTextEditor* target = target_owned.get();
            target->set_bounds({200, 0, 200, 200});
            root.add_child(std::move(target_owned));
            editor->root = &root;
            editor->remove_on_blur = target;
            editor->on_focus_changed(true);
            editor->claim_input_focus();
            [pulp_view mouseDown:make_left_mouse_down(NSMakePoint(300, 100))];
            REQUIRE(editor->removed != nullptr);
            REQUIRE_FALSE(target->has_focus());
            REQUIRE(View::focused_input_ == nullptr);
        }

        host->detach();
        host.reset();
        [window close];
    }
}

// ── Overlay Escape reachability ─────────────────────────────────────────────
//
// A `<View overlay>` popover claims the overlay slot but focuses nothing, so
// the editor was not first responder and Escape never reached -keyDown: at
// all — the popover could only be dismissed with the mouse inside a DAW. The
// editor now borrows the keyboard for exactly as long as a dismissible
// overlay is open, and hands it back the moment one closes.

TEST_CASE("PluginViewHost (mac CPU) — Escape dismisses a claimed overlay and "
          "returns the keyboard",
          "[plugin-view-host][overlay][escape][mac][cpu]") {
    @autoreleasepool {
        FocusGuard guard;

        NSWindow* window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                        styleMask:NSWindowStyleMaskBorderless
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — overlay Escape test skipped.");
        }

        View root;
        root.set_bounds({0, 0, 400, 200});
        auto popover_owned = std::make_unique<FocusRecordingView>();
        auto* popover = popover_owned.get();
        // Not a text field and not navigation-capable: claiming the overlay is
        // the ONLY reason the editor may hold the keyboard here.
        popover->text_input = false;
        popover->set_bounds({100, 50, 120, 80});
        root.add_child(std::move(popover_owned));

        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)window.contentView);
        NSView* pulp_view = find_pulp_plugin_view(window.contentView);
        REQUIRE(pulp_view != nil);

        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [window.contentView addSubview:host_field];
        REQUIRE([window makeFirstResponder:host_field]);

        // Nothing focused and no overlay: the DAW keeps the keyboard.
        REQUIRE_FALSE([pulp_view acceptsFirstResponder]);

        int dismissed = 0;
        popover->on_overlay_dismissed = [&dismissed] { ++dismissed; };

        // A bare claim is not enough. The web-compat CSS-shape heuristic
        // claims on an inference that can fire on a decorative box, and such
        // a box can hold the slot for the editor's whole lifetime, and holding
        // the DAW keyboard that long is indistinguishable from stealing it.
        popover->claim_overlay();
        [pulp_view syncKeyFocus];
        REQUIRE_FALSE([pulp_view acceptsFirstResponder]);
        REQUIRE(window.firstResponder == host_field);

        // Declaring the view a popover (what `<View overlay>` and
        // data-overlay="true" both do) is the statement that qualifies.
        popover->set_overlay_consumes_outside_click(true);
        [pulp_view syncKeyFocus];
        REQUIRE([pulp_view acceptsFirstResponder]);
        REQUIRE(window.firstResponder == pulp_view);

        [pulp_view keyDown:make_key_event(53, 0, @"\x1b")];  // 53 = Escape
        REQUIRE(dismissed == 1);
        REQUIRE(root.interaction().active_overlay == nullptr);

        // -keyDown: re-syncs, so the keyboard goes straight back to the host.
        REQUIRE_FALSE([pulp_view acceptsFirstResponder]);
        REQUIRE(window.firstResponder == host_field);

        host->detach();
        host.reset();
        [window close];
    }
}

// A Command shortcut that closes the editor (the focused field's handler, or
// the editor-wide hook a command registry installs) clears the view's root
// before it returns, as the GPU host's teardown does. The shortcut path must not
// repaint through the root it no longer shows: that root may already be freed.
TEST_CASE("PluginViewHost (mac CPU) — a Command shortcut that closes the editor "
          "leaves its old root alone",
          "[plugin-view-host][key-focus][mac][cpu][lifetime]") {
    @autoreleasepool {
        for (const bool from_field : {true, false}) {
            FocusGuard guard;
            NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                           styleMask:NSWindowStyleMaskBorderless
                                                             backing:NSBackingStoreBuffered
                                                               defer:NO];
            if (!window || !window.contentView) {
                SKIP("No Cocoa window — closing-shortcut test skipped.");
            }
            PulpTestForwardRecorder* daw =
                [[PulpTestForwardRecorder alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
            window.contentView = daw;

            View root;
            root.set_bounds({0, 0, 400, 200});
            auto field_owned = std::make_unique<ScriptedTextInputView>();
            auto* field = field_owned.get();
            field->set_bounds({10, 10, 200, 40});
            root.add_child(std::move(field_owned));

            PluginViewHost::Options opts;
            opts.size = {400u, 200u};
            opts.use_gpu = false;
            auto host = PluginViewHost::create(root, opts);
            REQUIRE(host != nullptr);
            host->attach_to_parent((__bridge void*)daw);
            NSView* pulp_view = find_pulp_plugin_view(daw);
            REQUIRE(pulp_view != nil);
            field->claim_input_focus();
            [pulp_view syncKeyFocus];
            REQUIRE(window.firstResponder == pulp_view);

            auto close_editor = [pulp_view] {
                reinterpret_cast<void (*)(id, SEL, View*)>(objc_msgSend)(
                    pulp_view, @selector(setRootView:), nullptr);
            };
            ClosingTextInputView* closer = nullptr;
            if (from_field) {
                // The field takes ⌘W and closes the editor while handling it.
                auto replacement = std::make_unique<ClosingTextInputView>();
                closer = replacement.get();
                closer->set_bounds({10, 60, 200, 40});
                closer->on_close = close_editor;
                root.add_child(std::move(replacement));
                closer->claim_input_focus();
            } else {
                // The field declines; the editor-wide hook takes ⌘W and closes.
                root.on_global_key = [close_editor](const KeyEvent& e) {
                    if (e.key != KeyCode::w)
                        return false;
                    close_editor();
                    return true;
                };
            }

            const auto repaints = View::damage_request_count();
            NSEvent* chord = make_key_event(13, NSEventModifierFlagCommand, @"w");
            CHECK([pulp_view performKeyEquivalent:chord]);
            CHECK(View::damage_request_count() == repaints);
            if (closer != nullptr)
                CHECK(closer->closes == 1);

            reinterpret_cast<void (*)(id, SEL, View*)>(objc_msgSend)(
                pulp_view, @selector(setRootView:), &root);
            root.on_global_key = {};
            host->detach();
            host.reset();
            [window close];
        }
    }
}

// State the next case's hook reads through globals, never through its own
// captures: the hook clears the stored hook while it runs.
std::weak_ptr<int> g_hook_witness;
View* g_hook_root = nullptr;
bool g_hook_alive_after_clear = false;

// The editor-wide hook clears itself (a command registry tearing down) while it
// runs. The shortcut path must call a copy, so the running callable and what it
// captured stay alive until it returns.
TEST_CASE("PluginViewHost (mac CPU) — a Command hook that clears itself stays "
          "alive until it returns",
          "[plugin-view-host][key-focus][mac][cpu][lifetime]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — self-clearing hook test skipped.");
        }
        PulpTestForwardRecorder* daw =
            [[PulpTestForwardRecorder alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
        window.contentView = daw;
        View root;
        root.set_bounds({0, 0, 400, 200});
        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);

        {
            auto token = std::make_shared<int>(1);
            g_hook_witness = token;
            g_hook_root = &root;
            g_hook_alive_after_clear = false;
            root.on_global_key = [token](const KeyEvent&) {
                g_hook_root->on_global_key = {};
                g_hook_alive_after_clear = !g_hook_witness.expired();
                return true;
            };
        }
        REQUIRE_FALSE(g_hook_witness.expired());
        CHECK(
            [pulp_view performKeyEquivalent:make_key_event(13, NSEventModifierFlagCommand, @"w")]);
        CHECK(g_hook_alive_after_clear);
        CHECK(g_hook_witness.expired()); // released once the call returned
        CHECK(!root.on_global_key);

        host->detach();
        host.reset();
        [window close];
    }
}

// A focused field that closes the editor and declines the chord, or a hook
// that closes it and declines: the editor acted on the chord, so it is reported
// handled, and the old root's hook is never called after the editor closed.
TEST_CASE("PluginViewHost (mac CPU) — a Command shortcut that closes the editor "
          "and declines is still handled",
          "[plugin-view-host][key-focus][mac][cpu][lifetime]") {
    @autoreleasepool {
        for (const bool from_field : {true, false}) {
            FocusGuard guard;
            NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                           styleMask:NSWindowStyleMaskBorderless
                                                             backing:NSBackingStoreBuffered
                                                               defer:NO];
            if (!window || !window.contentView) {
                SKIP("No Cocoa window — close-and-decline test skipped.");
            }
            PulpTestForwardRecorder* daw =
                [[PulpTestForwardRecorder alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
            window.contentView = daw;
            View root;
            root.set_bounds({0, 0, 400, 200});
            auto field_owned = std::make_unique<DecliningClosingField>();
            auto* field = field_owned.get();
            field->set_bounds({10, 10, 200, 40});
            root.add_child(std::move(field_owned));
            PluginViewHost::Options opts;
            opts.size = {400u, 200u};
            opts.use_gpu = false;
            auto host = PluginViewHost::create(root, opts);
            REQUIRE(host != nullptr);
            host->attach_to_parent((__bridge void*)daw);
            NSView* pulp_view = find_pulp_plugin_view(daw);
            REQUIRE(pulp_view != nil);

            auto close_editor = [pulp_view] {
                reinterpret_cast<void (*)(id, SEL, View*)>(objc_msgSend)(
                    pulp_view, @selector(setRootView:), nullptr);
            };
            int hook_calls = 0;
            if (from_field) {
                field->on_close = close_editor;
                field->claim_input_focus();
                root.on_global_key = [&hook_calls](const KeyEvent&) {
                    ++hook_calls;
                    return true;
                };
            } else {
                root.on_global_key = [&hook_calls, close_editor](const KeyEvent&) {
                    ++hook_calls;
                    close_editor();
                    return false;
                };
            }
            const auto repaints = View::damage_request_count();
            CHECK([pulp_view
                performKeyEquivalent:make_key_event(13, NSEventModifierFlagCommand, @"w")]);
            CHECK(hook_calls == (from_field ? 0 : 1));
            CHECK(View::damage_request_count() == repaints);

            reinterpret_cast<void (*)(id, SEL, View*)>(objc_msgSend)(
                pulp_view, @selector(setRootView:), &root);
            root.on_global_key = {};
            host->detach();
            host.reset();
            [window close];
        }
    }
}

// The hook closes the editor by destroying its host, which detaches and releases
// the native view. Nothing but the shortcut path keeps the view alive, so it
// must keep itself alive until -performKeyEquivalent: returns.
TEST_CASE("PluginViewHost (mac CPU) — the editor view survives a Command "
          "shortcut that destroys its host",
          "[plugin-view-host][key-focus][mac][cpu][lifetime]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — host-destroying shortcut test skipped.");
        }
        PulpTestForwardRecorder* daw =
            [[PulpTestForwardRecorder alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
        window.contentView = daw;
        View root;
        root.set_bounds({0, 0, 400, 200});
        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = nil;
        @autoreleasepool {
            // Looked up inside its own pool, so no autoreleased array of
            // subviews is left holding the view.
            pulp_view = find_pulp_plugin_view(daw);
        }
        REQUIRE(pulp_view != nil);
        static char witness_key = 0;
        PulpTestDeallocWitness* witness = [[PulpTestDeallocWitness alloc] init];
        objc_setAssociatedObject(pulp_view, &witness_key, witness, OBJC_ASSOCIATION_RETAIN);
        [witness release];

        root.on_global_key = [&host](const KeyEvent&) {
            host.reset();
            return true;
        };
        g_pulp_test_view_freed = false;
        bool alive_when_returned = false;
        @autoreleasepool {
            NSEvent* chord = make_key_event(13, NSEventModifierFlagCommand, @"w");
            CHECK([pulp_view performKeyEquivalent:chord]);
            alive_when_returned = !g_pulp_test_view_freed;
        }
        CHECK(host == nullptr);
        CHECK(alive_when_returned);
        CHECK(g_pulp_test_view_freed); // released once the event was handled
        root.on_global_key = {};
        [window close];
    }
}

// The DAW takes the keyboard while handling a key the editor handed it: it
// moves first responder to one of its own controls. That is a host grab like a
// click on a host control, so the editor must not take the keyboard back after
// the forward, and its field's input ends.
TEST_CASE("PluginViewHost (mac CPU) — a host that moves the keyboard while "
          "handling a forwarded key keeps it",
          "[plugin-view-host][key-focus][mac][cpu][host-forward]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — host redirect test skipped.");
        }
        PulpTestRedirectingHost* daw =
            [[PulpTestRedirectingHost alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
        window.contentView = daw;
        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [daw addSubview:host_field];

        View root;
        root.set_bounds({0, 0, 400, 200});
        auto field_owned = std::make_unique<ScriptedTextInputView>();
        auto* field = field_owned.get();
        field->set_bounds({10, 10, 200, 40});
        root.add_child(std::move(field_owned));

        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);

        field->claim_input_focus();
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == pulp_view);

        // A passive host: the field keeps focus and the editor the keyboard.
        [pulp_view keyDown:make_key_event(1, NSEventModifierFlagCommand, @"s")];
        REQUIRE(daw.forwardedKeyDowns == 1);
        CHECK(View::focused_input_ == field);
        CHECK(window.firstResponder == pulp_view);

        // The host moves the keyboard to its own control while handling ⌘F.
        daw.redirectTo = host_field;
        [pulp_view keyDown:make_key_event(3, NSEventModifierFlagCommand, @"f")];
        REQUIRE(daw.forwardedKeyDowns == 2);
        CHECK(window.firstResponder == host_field);
        CHECK(View::focused_input_ == nullptr);
        CHECK_FALSE([pulp_view acceptsFirstResponder]);
        [pulp_view syncKeyFocus];
        CHECK(window.firstResponder == host_field);

        host->detach();
        host.reset();
        [window close];
    }
}

TEST_CASE("PluginViewHost (mac CPU) — host-grab cleanup skips repaint after "
          "host teardown",
          "[plugin-view-host][key-focus][mac][cpu][host-forward][lifetime]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — host teardown test skipped.");
        }
        PulpTestRedirectingHost* daw =
            [[PulpTestRedirectingHost alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
        window.contentView = daw;
        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [daw addSubview:host_field];

        View root;
        root.set_bounds({0, 0, 400, 200});
        auto field_owned = std::make_unique<TeardownOnBlurInputView>();
        auto* field = field_owned.get();
        field->set_bounds({10, 10, 200, 40});
        root.add_child(std::move(field_owned));

        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);

        field->claim_input_focus();
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == pulp_view);

        // Destroying the host in the blur callback clears the native root
        // while AppKit retains the embedded view. The forwarding cleanup must
        // not repaint through the stale C++ root after that point.
        bool tore_down = false;
        field->on_blur = [&] {
            tore_down = true;
            host.reset();
        };
        daw.redirectTo = host_field;
        const auto repaint_count = View::damage_request_count();
        [pulp_view keyDown:make_key_event(3, NSEventModifierFlagCommand, @"f")];
        REQUIRE(tore_down);
        CHECK(window.firstResponder == host_field);
        CHECK(View::focused_input_ == nullptr);
        CHECK(View::damage_request_count() == repaint_count);
        CHECK([pulp_view superview] == nil);

        [window close];
    }
}

// The focus-loss callback clears the editor's root (as the GPU host's teardown
// does) while the native view stays attached and the old root stays alive. The
// cleanup after the DAW's grab must not repaint through that root: only the
// root check can stop it here, because the view is still in the window.
TEST_CASE("PluginViewHost (mac CPU) — host-grab cleanup skips repaint through a "
          "root the view no longer shows",
          "[plugin-view-host][key-focus][mac][cpu][host-forward][lifetime]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — cleared-root test skipped.");
        }
        PulpTestRedirectingHost* daw =
            [[PulpTestRedirectingHost alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
        window.contentView = daw;
        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [daw addSubview:host_field];

        View root;
        root.set_bounds({0, 0, 400, 200});
        auto field_owned = std::make_unique<TeardownOnBlurInputView>();
        auto* field = field_owned.get();
        field->set_bounds({10, 10, 200, 40});
        root.add_child(std::move(field_owned));

        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);
        field->claim_input_focus();
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == pulp_view);

        field->on_blur = [pulp_view] {
            reinterpret_cast<void (*)(id, SEL, View*)>(objc_msgSend)(
                pulp_view, @selector(setRootView:), nullptr);
        };
        daw.redirectTo = host_field;
        const auto repaint_count = View::damage_request_count();
        [pulp_view keyDown:make_key_event(3, NSEventModifierFlagCommand, @"f")];
        CHECK(window.firstResponder == host_field);
        CHECK([pulp_view superview] == daw);
        CHECK(View::damage_request_count() == repaint_count);

        reinterpret_cast<void (*)(id, SEL, View*)>(objc_msgSend)(pulp_view, @selector(setRootView:),
                                                                 &root);
        host->detach();
        host.reset();
        [window close];
    }
}

// A button in a dialog: Space and Enter press it, and it takes no other key.
class DialogButton : public View {
  public:
    void paint(pulp::canvas::Canvas&) override {}
    bool on_key_event(const KeyEvent& e) override {
        if (e.is_down && (e.key == KeyCode::space || e.key == KeyCode::enter)) {
            ++presses;
            return true;
        }
        return false;
    }
    int presses = 0;
};

// A modal dialog is something the user works in, so it keeps the keys that
// operate it: Tab and Shift-Tab move between its controls and wrap inside it,
// Space presses one, Escape dismisses it. Every other key, Musical Typing
// included, still reaches the DAW.
// The same host grab with a declared popover open: the popover's claim on the
// keyboard must not pull it back from the DAW on the next focus sync.
TEST_CASE("PluginViewHost (mac CPU) — a host that takes the keyboard keeps it "
          "while a popover is open",
          "[plugin-view-host][key-focus][mac][cpu][host-forward][overlay]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — popover redirect test skipped.");
        }
        PulpTestRedirectingHost* daw =
            [[PulpTestRedirectingHost alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
        window.contentView = daw;
        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [daw addSubview:host_field];

        View root;
        root.set_bounds({0, 0, 400, 200});
        auto popover_owned = std::make_unique<FocusRecordingView>();
        auto* popover = popover_owned.get();
        popover->text_input = false;
        popover->set_bounds({100, 50, 200, 120});
        auto field_owned = std::make_unique<ScriptedTextInputView>();
        auto* field = field_owned.get();
        field->set_bounds({10, 10, 150, 30});
        popover->add_child(std::move(field_owned));
        root.add_child(std::move(popover_owned));

        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);

        popover->claim_overlay();
        popover->set_overlay_consumes_outside_click(true);
        field->claim_input_focus();
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == pulp_view);

        daw.redirectTo = host_field;
        [pulp_view keyDown:make_key_event(3, NSEventModifierFlagCommand, @"f")];
        REQUIRE(daw.forwardedKeyDowns == 1);
        CHECK(window.firstResponder == host_field);
        CHECK(View::focused_input_ == nullptr);
        CHECK_FALSE([pulp_view acceptsFirstResponder]);
        [pulp_view syncKeyFocus];
        CHECK(window.firstResponder == host_field);

        // A real host grab suppresses only the overlay that was displaced. A
        // later dialog opened by a shortcut must be allowed to claim Escape.
        popover->release_overlay();
        auto replacement_overlay_owned = std::make_unique<FocusRecordingView>();
        auto* replacement_overlay = replacement_overlay_owned.get();
        replacement_overlay->text_input = false;
        replacement_overlay->set_overlay_consumes_outside_click(true);
        root.add_child(std::move(replacement_overlay_owned));
        replacement_overlay->claim_overlay();
        [pulp_view syncKeyFocus];
        CHECK(window.firstResponder == pulp_view);

        host->detach();
        host.reset();
        [window close];
    }
}

// The DAW moves the keyboard to its own control while handling a forwarded key
// and, still inside its handler, something asks the editor to sync its focus.
// The open popover and the preserved field must not pull the keyboard back.
TEST_CASE("PluginViewHost (mac CPU) — a focus sync inside the DAW's handler does "
          "not take the keyboard back",
          "[plugin-view-host][key-focus][mac][cpu][host-forward][overlay]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — re-entrant sync test skipped.");
        }
        PulpTestRedirectingHost* daw =
            [[PulpTestRedirectingHost alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
        window.contentView = daw;
        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [daw addSubview:host_field];

        View root_view;
        View* root = &root_view;
        root->set_bounds({0, 0, 400, 200});
        auto popover_owned = std::make_unique<FocusRecordingView>();
        auto* popover = popover_owned.get();
        popover->text_input = false;
        popover->set_bounds({100, 50, 200, 120});
        auto field_owned = std::make_unique<ScriptedTextInputView>();
        auto* field = field_owned.get();
        field->set_bounds({10, 10, 150, 30});
        popover->add_child(std::move(field_owned));
        root->add_child(std::move(popover_owned));

        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(*root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);
        popover->claim_overlay();
        popover->set_overlay_consumes_outside_click(true);
        field->claim_input_focus();
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == pulp_view);

        daw.redirectTo = host_field;
        daw.afterRedirect = ^{
          [pulp_view syncKeyFocus];
        };
        [pulp_view keyDown:make_key_event(3, NSEventModifierFlagCommand, @"f")];
        CHECK(daw.forwardedKeyDowns == 1);
        CHECK(window.firstResponder == host_field);
        [pulp_view syncKeyFocus];
        CHECK(window.firstResponder == host_field);

        host->detach();
        host.reset();
        [window close];
    }
}

// A dialog control that declines every key, counting what it was offered.
class DecliningControl : public View {
  public:
    void paint(pulp::canvas::Canvas&) override {}
    bool on_key_event(const KeyEvent& e) override {
        if (e.is_down)
            ++offered;
        return false;
    }
    int offered = 0;
};

// A control that acts on every key it is offered.
class EagerControl : public View {
  public:
    void paint(pulp::canvas::Canvas&) override {}
    bool on_key_event(const KeyEvent& e) override {
        if (e.is_down)
            ++taken;
        return true;
    }
    int taken = 0;
};

std::vector<std::unique_ptr<View>>& removed_views() {
    static std::vector<std::unique_ptr<View>> views;
    return views;
}

// A dialog control whose Tab handler removes it from the dialog and declines.
class SelfRemovingControl : public View {
  public:
    void paint(pulp::canvas::Canvas&) override {}
    bool on_key_event(const KeyEvent& e) override {
        if (e.is_down && e.key == KeyCode::tab && parent() != nullptr) {
            left = true;
            removed_views().push_back(parent()->remove_child(this));
        }
        return false;
    }
    bool left = false;
};

// One editor in a borderless window over a DAW view, with a ModalOverlay
// holding the given controls left to right.
struct DialogFixture {
    NSWindow* window = nil;
    PulpTestTransportHost* daw = nil;
    View root;
    ModalOverlay* dialog = nullptr;
    std::unique_ptr<PluginViewHost> host;
    NSView* view = nil;

    bool open(std::vector<std::unique_ptr<View>> controls) {
        window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
                                             styleMask:NSWindowStyleMaskBorderless
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
        if (!window || !window.contentView)
            return false;
        daw = [[PulpTestTransportHost alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
        window.contentView = daw;
        root.set_bounds({0, 0, 400, 300});
        auto modal = std::make_unique<ModalOverlay>();
        dialog = modal.get();
        modal->set_bounds({0, 0, 400, 300});
        float x = 40;
        for (auto& c : controls) {
            c->set_focusable(true);
            c->set_bounds({x, 120, 90, 30});
            x += 110;
            modal->add_child(std::move(c));
        }
        root.add_child(std::move(modal));
        PluginViewHost::Options opts;
        opts.size = {400u, 300u};
        opts.use_gpu = false;
        host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        view = find_pulp_plugin_view(daw);
        REQUIRE(view != nil);
        return true;
    }

    // One press as AppKit delivers it: key equivalents down the hierarchy,
    // then keyDown: to the first responder when nobody claimed it.
    void press(unsigned short code, NSString* chars, NSEventModifierFlags mods = 0) {
        NSEvent* e = make_key_event(code, mods, chars);
        if (![window performKeyEquivalent:e])
            [window.firstResponder keyDown:e];
    }

    ~DialogFixture() {
        if (host) {
            host->detach();
            host.reset();
        }
        [window close];
    }
};

TEST_CASE("PluginViewHost (mac CPU) — modal Tab keeps a same-address replacement focused",
          "[plugin-view-host][key-focus][mac][cpu][modal][lifetime]") {
    @autoreleasepool {
        FocusGuard guard;
        auto editor_owned = std::make_unique<ReusedAddressTextEditor>();
        auto* editor = editor_owned.get();
        std::vector<std::unique_ptr<View>> controls;
        controls.push_back(std::move(editor_owned));
        controls.push_back(std::make_unique<DialogButton>());
        DialogFixture f;
        if (!f.open(std::move(controls))) {
            if (f.window == nil || f.window.contentView == nil)
                SKIP("No Cocoa window — modal same-address test skipped.");
            FAIL("PluginViewHost setup failed in modal same-address test");
        }

        ReusedAddressTextEditor* replacement = nullptr;
        bool same_address = false;
        ReusedAddressTextEditor::key_event_hook() = [&] {
            auto removed = f.dialog->remove_child(editor);
            removed.reset();
            auto replacement_owned = std::make_unique<ReusedAddressTextEditor>();
            replacement = replacement_owned.get();
            same_address = replacement == editor;
            replacement->set_focusable(true);
            replacement->set_bounds({40, 120, 90, 30});
            f.dialog->add_child(std::move(replacement_owned));
            replacement->on_focus_changed(true);
            replacement->claim_input_focus();
        };
        ReusedAddressTextEditor::decline_tab_after_hook() = true;
        editor->claim_input_focus();
        [f.view syncKeyFocus];
        REQUIRE(f.window != nil);
        f.press(48, @"\t");
        ReusedAddressTextEditor::key_event_hook() = {};
        ReusedAddressTextEditor::decline_tab_after_hook() = false;
        REQUIRE(same_address);
        REQUIRE(replacement != nullptr);
        CHECK(View::focused_input_ == replacement);
        CHECK(replacement->has_focus());
        CHECK(replacement->lost_count == 0);
    }
}

// A text field or an open menu left focused behind a dialog is as inert as the
// rest of the content behind it: no key reaches it, Tab moves the focus into
// the dialog, and Musical Typing keys reach the DAW instead of being typed.
TEST_CASE("PluginViewHost (mac CPU) — a field or menu focused behind a dialog is "
          "inert",
          "[plugin-view-host][key-focus][mac][cpu][modal]") {
    @autoreleasepool {
        for (const bool menu : {false, true}) {
            FocusGuard guard;
            std::vector<std::unique_ptr<View>> controls;
            controls.push_back(std::make_unique<DialogButton>());
            View* first = controls.back().get();
            controls.push_back(std::make_unique<DialogButton>());
            DialogFixture f;
            if (!f.open(std::move(controls))) {
                if (f.window == nil || f.window.contentView == nil)
                    SKIP("No Cocoa window — background focus test skipped.");
                FAIL("PluginViewHost setup failed in background focus test");
            }
            // Behind the dialog in paint order: insert under the dialog.
            auto field_owned = std::make_unique<TextEditor>();
            auto* field = field_owned.get();
            field->set_bounds({10, 10, 150, 30});
            auto combo_owned = std::make_unique<ComboBox>();
            auto* combo = combo_owned.get();
            combo->set_bounds({200, 10, 150, 24});
            combo->set_items({"A", "B", "C"});
            combo->set_focusable(true);
            auto dialog_owned = f.root.remove_child(f.dialog);
            f.root.add_child(std::move(field_owned));
            f.root.add_child(std::move(combo_owned));
            f.root.add_child(std::move(dialog_owned));
            if (menu) {
                pulp::view::transfer_input_focus(f.root, combo);
                KeyEvent open{.key = KeyCode::enter, .is_down = true};
                REQUIRE(combo->on_key_event(open));
            } else {
                pulp::view::transfer_input_focus(f.root, field);
            }
            const int selected_before = combo->selected();
            [f.view syncKeyFocus];
            REQUIRE(f.window.firstResponder == f.view);

            f.press(49, @" ");
            f.press(36, @"\r");
            f.press(125, [NSString stringWithFormat:@"%C", (unichar)NSDownArrowFunctionKey]);
            CHECK(f.daw.forwardedKeyDowns == 0);
            CHECK(f.daw.claimed == 0);
            CHECK(field->text().empty());
            CHECK(combo->selected() == selected_before);

            // Marked (IME composition) text lives in the field's text(), so the
            // inert field must keep exactly the composition it already had.
            const std::string expected_text = menu ? "" : "composing";
            if (!menu) {
                field->set_marked_text("composing", 0, 0);
                f.press(0, @"a");
                CHECK(field->has_marked_text());
                CHECK(field->text() == expected_text);
                f.press(0, @"a", NSEventModifierFlagCommand);
                CHECK(field->has_marked_text());
                CHECK(field->text() == expected_text);
            }
            f.press(0, @"a");
            CHECK(f.daw.forwardedKeyDowns == (menu ? 1 : 3));
            CHECK(field->text() == expected_text);

            f.press(48, @"\t");
            CHECK(View::focused_input_ == first);
        }
    }
}

// A text field that takes every key it is offered, counting them.
class CountingTextInput : public View {
  public:
    void paint(pulp::canvas::Canvas&) override {}
    bool accepts_text_input() const override {
        return true;
    }
    bool on_key_event(const KeyEvent& e) override {
        if (e.is_down)
            ++taken;
        return true;
    }
    int taken = 0;
};

// A menu open inside the dialog owns the navigation keys, but a text field
// focused behind the dialog stays inert all the same: no plain key, no Command
// chord and no composition reaches it, the menu still moves with the arrows,
// and Musical Typing reaches the DAW.
TEST_CASE("PluginViewHost (mac CPU) — a field behind a dialog stays inert while "
          "a menu inside the dialog is open",
          "[plugin-view-host][key-focus][mac][cpu][modal]") {
    @autoreleasepool {
        FocusGuard guard;
        std::vector<std::unique_ptr<View>> controls;
        controls.push_back(std::make_unique<ComboBox>());
        auto* combo = static_cast<ComboBox*>(controls.back().get());
        combo->set_items({"A", "B", "C"});
        DialogFixture f;
        if (!f.open(std::move(controls))) {
            if (f.window == nil || f.window.contentView == nil)
                SKIP("No Cocoa window — menu-in-dialog test skipped.");
            FAIL("PluginViewHost setup failed in menu-in-dialog test");
        }
        auto field_owned = std::make_unique<CountingTextInput>();
        auto* field = field_owned.get();
        field->set_bounds({10, 10, 150, 30});
        auto dialog_owned = f.root.remove_child(f.dialog);
        f.root.add_child(std::move(field_owned));
        f.root.add_child(std::move(dialog_owned));

        // The menu opens, then the field behind the dialog claims the focus
        // slot directly (as a script's focus() does), which leaves the menu
        // open. A user-driven focus move would close it.
        KeyEvent open{.key = KeyCode::enter, .is_down = true};
        REQUIRE(combo->on_key_event(open));
        field->claim_input_focus();
        REQUIRE(combo->is_open());
        REQUIRE(View::focused_input_ == field);
        [f.view syncKeyFocus];
        REQUIRE(f.window.firstResponder == f.view);

        f.press(0, @"a");
        f.press(0, @"a", NSEventModifierFlagCommand);
        f.press(49, @" ");
        CHECK(field->taken == 0);
        CHECK(f.daw.forwardedKeyDowns >= 1);
        const int hovered = combo->hovered_index();
        f.press(125, [NSString stringWithFormat:@"%C", (unichar)NSDownArrowFunctionKey]);
        CHECK(combo->hovered_index() != hovered);
        CHECK(field->taken == 0);
    }
}

// The DAW takes the keyboard while a ModalOverlay that never claimed the root's
// overlay slot is open. The modal is what kept the keyboard, so the grab must
// outlast it: the editor does not take the keyboard back on the next sync.
TEST_CASE("PluginViewHost (mac CPU) — a host grab outlasts an unclaimed modal",
          "[plugin-view-host][key-focus][mac][cpu][modal][host-forward]") {
    @autoreleasepool {
        FocusGuard guard;
        std::vector<std::unique_ptr<View>> controls;
        controls.push_back(std::make_unique<DialogButton>());
        View* button = controls.back().get();
        DialogFixture f;
        if (!f.open(std::move(controls))) {
            if (f.window == nil || f.window.contentView == nil)
                SKIP("No Cocoa window — unclaimed modal grab test skipped.");
            FAIL("PluginViewHost setup failed in unclaimed modal grab test");
        }
        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [f.daw addSubview:host_field];
        REQUIRE(f.root.interaction().active_overlay == nullptr);
        pulp::view::transfer_input_focus(f.root, button);
        [f.view syncKeyFocus];
        REQUIRE(f.window.firstResponder == f.view);

        // The DAW moves the keyboard to its own field while handling a key the
        // dialog does not keep.
        f.daw.redirectTo = host_field;
        [f.window.firstResponder keyDown:make_key_event(0, 0, @"a")];
        CHECK(f.daw.forwardedKeyDowns == 1);
        CHECK(f.window.firstResponder == host_field);
        [f.view syncKeyFocus];
        CHECK(f.window.firstResponder == host_field);
    }
}

// A popover that stays mounted while hidden loses the DAW's grab when it closes:
// after the DAW took the keyboard, hiding the popover and showing it again lets
// it borrow the keyboard for Escape.
TEST_CASE("PluginViewHost (mac CPU) — a popover reopened after a host grab can "
          "take the keyboard again",
          "[plugin-view-host][key-focus][mac][cpu][overlay][host-forward]") {
    @autoreleasepool {
        FocusGuard guard;
        DialogFixture f;
        if (!f.open({})) {
            if (f.window == nil || f.window.contentView == nil)
                SKIP("No Cocoa window — popover reopen test skipped.");
            FAIL("PluginViewHost setup failed in popover reopen test");
        }
        auto removed = f.root.remove_child(f.dialog);
        f.dialog = nullptr;
        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [f.daw addSubview:host_field];

        auto popover_owned = std::make_unique<FocusRecordingView>();
        auto* popover = popover_owned.get();
        popover->text_input = false;
        popover->set_bounds({50, 50, 200, 100});
        f.root.add_child(std::move(popover_owned));
        popover->claim_overlay();
        popover->set_overlay_consumes_outside_click(true);
        [f.view syncKeyFocus];
        REQUIRE(f.window.firstResponder == f.view);

        // The DAW takes the keyboard (a click on one of its own controls).
        REQUIRE([f.window makeFirstResponder:host_field]);
        [f.view syncKeyFocus];
        REQUIRE(f.window.firstResponder == host_field);

        // Closed but still mounted, then a frame runs.
        popover->set_visible(false);
        [f.view syncKeyFocus];
        CHECK(f.window.firstResponder == host_field);

        // Opened again: it may borrow the keyboard for Escape.
        popover->set_visible(true);
        [f.view syncKeyFocus];
        CHECK(f.window.firstResponder == f.view);
    }
}

// A dialog built in a scripted UI is a claimed popover whose role is dialog,
// not a ModalOverlay. It gets the same keys: Tab moves and wraps inside it,
// Space stays with it even from a DAW that claims transport keys, and Musical
// Typing reaches the DAW.
TEST_CASE("PluginViewHost (mac CPU) — a dialog-role popover keeps Tab and Space",
          "[plugin-view-host][key-focus][mac][cpu][modal][overlay]") {
    @autoreleasepool {
        FocusGuard guard;
        DialogFixture f;
        if (!f.open({})) {
            if (f.window == nil || f.window.contentView == nil)
                SKIP("No Cocoa window — dialog-role popover test skipped.");
            FAIL("PluginViewHost setup failed in dialog-role popover test");
        }
        auto removed = f.root.remove_child(f.dialog);
        f.dialog = nullptr;
        auto popover_owned = std::make_unique<FocusRecordingView>();
        auto* popover = popover_owned.get();
        popover->text_input = false;
        popover->set_bounds({50, 50, 300, 200});
        std::vector<DialogButton*> buttons;
        for (int i = 0; i < 2; ++i) {
            auto b = std::make_unique<DialogButton>();
            b->set_focusable(true);
            b->set_bounds({20.0f + 110.0f * i, 20, 90, 30});
            buttons.push_back(b.get());
            popover->add_child(std::move(b));
        }
        f.root.add_child(std::move(popover_owned));
        popover->set_access_role(View::AccessRole::dialog);
        popover->claim_overlay();
        popover->set_overlay_consumes_outside_click(true);
        pulp::view::transfer_input_focus(f.root, buttons[0]);
        [f.view syncKeyFocus];
        REQUIRE(f.window.firstResponder == f.view);

        f.press(48, @"\t");
        CHECK(View::focused_input_ == buttons[1]);
        f.press(48, @"\t");
        CHECK(View::focused_input_ == buttons[0]);
        f.press(49, @" ");
        CHECK(buttons[0]->presses == 1);
        CHECK(f.daw.claimed == 0);
        CHECK(f.daw.forwardedKeyDowns == 0);
        f.press(13, @"w");
        CHECK(f.daw.forwardedKeyDowns == 1);
    }
}

// The editor giving the keyboard back on its own (Escape closes a popover) is
// not the DAW taking it: a dialog opened afterwards by a shortcut still takes
// the keyboard.
TEST_CASE("PluginViewHost (mac CPU) — handing the keyboard back after a popover "
          "closes does not block the next dialog",
          "[plugin-view-host][key-focus][mac][cpu][overlay]") {
    @autoreleasepool {
        FocusGuard guard;
        DialogFixture f;
        if (!f.open({})) {
            if (f.window == nil || f.window.contentView == nil)
                SKIP("No Cocoa window — popover reopen test skipped.");
            FAIL("PluginViewHost setup failed in popover reopen test");
        }
        PulpTestHostField* host_field =
            [[PulpTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
        [f.daw addSubview:host_field];
        auto removed = f.root.remove_child(f.dialog);
        f.dialog = nullptr;
        REQUIRE([f.window makeFirstResponder:host_field]);

        auto popover_owned = std::make_unique<FocusRecordingView>();
        auto* popover = popover_owned.get();
        popover->text_input = false;
        popover->set_bounds({50, 50, 200, 100});
        f.root.add_child(std::move(popover_owned));
        popover->claim_overlay();
        popover->set_overlay_consumes_outside_click(true);
        [f.view syncKeyFocus];
        REQUIRE(f.window.firstResponder == f.view);

        [f.view keyDown:make_key_event(53, 0, @"\x1b")]; // Escape closes it
        REQUIRE(f.root.interaction().active_overlay == nullptr);
        REQUIRE(f.window.firstResponder == host_field);

        // A shortcut opens a dialog: the editor takes the keyboard for it.
        auto dialog_owned = std::make_unique<FocusRecordingView>();
        auto* dialog = dialog_owned.get();
        dialog->text_input = false;
        dialog->set_bounds({50, 50, 200, 100});
        f.root.add_child(std::move(dialog_owned));
        dialog->set_access_role(View::AccessRole::dialog);
        dialog->claim_overlay();
        dialog->set_overlay_consumes_outside_click(true);
        [f.view syncKeyFocus];
        CHECK(f.window.firstResponder == f.view);
    }
}

// The dialog keeps Space, Return and the arrows even when its focused control
// declines them, and even from a DAW that claims Space and Return as key
// equivalents before keyDown:. A control that acts on Space acts once.
TEST_CASE("PluginViewHost (mac CPU) — a dialog keeps its keys from a DAW that "
          "claims transport keys",
          "[plugin-view-host][key-focus][mac][cpu][modal][host-forward]") {
    @autoreleasepool {
        FocusGuard guard;
        std::vector<std::unique_ptr<View>> controls;
        controls.push_back(std::make_unique<DecliningControl>());
        auto* declining = static_cast<DecliningControl*>(controls.back().get());
        controls.push_back(std::make_unique<DialogButton>());
        auto* button = static_cast<DialogButton*>(controls.back().get());
        DialogFixture f;
        if (!f.open(std::move(controls))) {
            if (f.window == nil || f.window.contentView == nil)
                SKIP("No Cocoa window — dialog transport test skipped.");
            FAIL("PluginViewHost setup failed in dialog transport test");
        }
        pulp::view::transfer_input_focus(f.root, declining);
        [f.view syncKeyFocus];
        REQUIRE(f.window.firstResponder == f.view);

        f.press(49, @" ");
        f.press(36, @"\r");
        f.press(125, [NSString stringWithFormat:@"%C", (unichar)NSDownArrowFunctionKey]);
        f.press(123, [NSString stringWithFormat:@"%C", (unichar)NSLeftArrowFunctionKey]);
        CHECK(declining->offered == 4);
        CHECK(f.daw.forwardedKeyDowns == 0);
        CHECK(f.daw.claimed == 0);

        pulp::view::transfer_input_focus(f.root, button);
        f.press(49, @" ");
        CHECK(button->presses == 1);
        CHECK(f.daw.claimed == 0);

        f.press(13, @"w");
        CHECK(f.daw.forwardedKeyDowns == 1);
    }
}

// Tab from a text field inside a dialog moves to the dialog's next control and
// wraps back to the field, instead of only blurring it.
TEST_CASE("PluginViewHost (mac CPU) — Tab moves between a dialog's text field "
          "and its controls",
          "[plugin-view-host][key-focus][mac][cpu][modal]") {
    @autoreleasepool {
        FocusGuard guard;
        std::vector<std::unique_ptr<View>> controls;
        controls.push_back(std::make_unique<TextEditor>());
        View* field = controls.back().get();
        controls.push_back(std::make_unique<DialogButton>());
        View* button = controls.back().get();
        DialogFixture f;
        if (!f.open(std::move(controls))) {
            if (f.window == nil || f.window.contentView == nil)
                SKIP("No Cocoa window — dialog text field test skipped.");
            FAIL("PluginViewHost setup failed in dialog text field test");
        }
        pulp::view::transfer_input_focus(f.root, field);
        [f.view syncKeyFocus];
        REQUIRE(f.window.firstResponder == f.view);

        f.press(48, @"\t");
        CHECK(View::focused_input_ == button);
        f.press(48, @"\t");
        CHECK(View::focused_input_ == field);
        f.press(48, @"\x19", NSEventModifierFlagShift);
        CHECK(View::focused_input_ == button);
        CHECK(f.daw.forwardedKeyDowns == 0);
    }
}

// A control focused behind a dialog is inert: Tab moves focus into the dialog
// and the dialog's keys never reach it. A control that removes itself while
// handling Tab is not touched again; focus moves to one still in the dialog.
TEST_CASE("PluginViewHost (mac CPU) — a dialog takes Tab from behind it and "
          "survives a control that removes itself",
          "[plugin-view-host][key-focus][mac][cpu][modal]") {
    @autoreleasepool {
        FocusGuard guard;
        std::vector<std::unique_ptr<View>> controls;
        controls.push_back(std::make_unique<SelfRemovingControl>());
        auto* leaving = static_cast<SelfRemovingControl*>(controls.back().get());
        controls.push_back(std::make_unique<DialogButton>());
        View* staying = controls.back().get();
        DialogFixture f;
        if (!f.open(std::move(controls))) {
            if (f.window == nil || f.window.contentView == nil)
                SKIP("No Cocoa window — dialog focus test skipped.");
            FAIL("PluginViewHost setup failed in dialog focus test");
        }
        auto behind_owned = std::make_unique<EagerControl>();
        auto* behind = behind_owned.get();
        behind->set_focusable(true);
        behind->set_bounds({10, 250, 40, 30});
        f.root.add_child(std::move(behind_owned));
        pulp::view::transfer_input_focus(f.root, behind);
        [f.view syncKeyFocus];
        REQUIRE(f.window.firstResponder == f.view);

        f.press(49, @" ");
        f.press(48, @"\t");
        CHECK(behind->taken == 0);
        CHECK(View::focused_input_ == leaving);

        f.press(48, @"\t");
        CHECK(leaving->left);
        CHECK(View::focused_input_ == staying);
        CHECK(f.daw.forwardedKeyDowns == 0);
    }
}

TEST_CASE("PluginViewHost (mac CPU) — a modal dialog keeps Tab, Space and Escape "
          "and hands the DAW every other key",
          "[plugin-view-host][key-focus][mac][cpu][modal][host-forward]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — modal key test skipped.");
        }
        PulpTestForwardRecorder* daw =
            [[PulpTestForwardRecorder alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
        window.contentView = daw;

        View root;
        root.set_bounds({0, 0, 400, 300});
        auto knob_owned = std::make_unique<DialogButton>();
        knob_owned->set_focusable(true);
        knob_owned->set_bounds({10, 10, 40, 40});
        auto* behind = knob_owned.get();
        root.add_child(std::move(knob_owned));
        bool dismissed = false;
        auto modal_owned = std::make_unique<ModalOverlay>();
        auto* modal = modal_owned.get();
        modal->set_bounds({0, 0, 400, 300});
        modal->on_dismiss = [&dismissed] { dismissed = true; };
        auto first_owned = std::make_unique<DialogButton>();
        auto* first = first_owned.get();
        first->set_focusable(true);
        first->set_bounds({100, 120, 90, 40});
        modal->add_child(std::move(first_owned));
        auto second_owned = std::make_unique<DialogButton>();
        auto* second = second_owned.get();
        second->set_focusable(true);
        second->set_bounds({210, 120, 90, 40});
        modal->add_child(std::move(second_owned));
        root.add_child(std::move(modal_owned));

        PluginViewHost::Options opts;
        opts.size = {400u, 300u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == pulp_view);

        [pulp_view keyDown:make_key_event(0, 0, @"a")];
        [pulp_view keyDown:make_key_event(13, 0, @"w")];
        REQUIRE(daw.forwardedKeyDowns == 2);

        pulp::view::transfer_input_focus(root, first);
        [pulp_view keyDown:make_key_event(48, 0, @"\t")];
        CHECK(View::focused_input_ == second);
        [pulp_view keyDown:make_key_event(48, 0, @"\t")];
        CHECK(View::focused_input_ == first);
        [pulp_view keyDown:make_key_event(48, NSEventModifierFlagShift, @"\x19")];
        CHECK(View::focused_input_ == second);
        [pulp_view keyDown:make_key_event(48, NSEventModifierFlagShift, @"\x19")];
        CHECK(View::focused_input_ == first);
        CHECK(View::focused_input_ != behind);
        CHECK(daw.forwardedKeyDowns == 2);

        [pulp_view keyDown:make_key_event(49, 0, @" ")];
        CHECK(first->presses == 1);
        CHECK(daw.forwardedKeyDowns == 2);

        [pulp_view keyDown:make_key_event(1, 0, @"s")];
        CHECK(daw.forwardedKeyDowns == 3);
        CHECK(View::focused_input_ == first);
        CHECK(window.firstResponder == pulp_view);

        [pulp_view keyDown:make_key_event(53, 0, @"\x1b")];
        CHECK(dismissed);
        CHECK(daw.forwardedKeyDowns == 3);

        host->detach();
        host.reset();
        [window close];
    }
}

// An open menu holds the DAW keyboard for its navigation keys only. Logic's
// Musical Typing keys and Space still reach the DAW while it is open, and the
// menu keeps the arrows.
TEST_CASE("PluginViewHost (mac CPU) — an open ComboBox hands Musical Typing "
          "keys to the DAW and keeps its navigation keys",
          "[plugin-view-host][key-focus][mac][cpu][combo][host-forward]") {
    @autoreleasepool {
        FocusGuard guard;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 600)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — ComboBox key-forwarding test skipped.");
        }
        PulpTestForwardRecorder* daw =
            [[PulpTestForwardRecorder alloc] initWithFrame:NSMakeRect(0, 0, 800, 600)];
        window.contentView = daw;

        View root;
        root.set_bounds({0, 0, 800, 600});
        auto owned = std::make_unique<ComboBox>();
        auto* combo = owned.get();
        combo->set_bounds({10, 10, 160, 24});
        combo->set_items({"A", "B", "C"});
        root.add_child(std::move(owned));

        PluginViewHost::Options opts;
        opts.size = {800u, 600u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);

        KeyEvent open{.key = KeyCode::enter, .is_down = true};
        REQUIRE(combo->on_key_event(open));
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == pulp_view);

        [pulp_view keyDown:make_key_event(0, 0, @"a")];
        [pulp_view keyDown:make_key_event(13, 0, @"w")];
        [pulp_view keyDown:make_key_event(1, 0, @"s")];
        [pulp_view keyDown:make_key_event(49, 0, @" ")];
        REQUIRE(daw.forwardedKeyDowns == 4);
        REQUIRE(combo->is_open());

        [pulp_view keyDown:make_key_event(119, 0, @"")]; // End
        REQUIRE(combo->hovered_index() == 2);
        REQUIRE(daw.forwardedKeyDowns == 4);
        REQUIRE(window.firstResponder == pulp_view);

        host->detach();
        host.reset();
        [window close];
    }
}

// An open popover holds the DAW keyboard so it can take Escape. A control
// focused inside it that claims neither text nor navigation is not a reason
// to keep any other key: Logic's Musical Typing keys must still reach the DAW,
// and handing them on must not cost the control its focus.
TEST_CASE("PluginViewHost (mac CPU) — an open overlay with a focused control "
          "hands Musical Typing keys to the DAW",
          "[plugin-view-host][key-focus][overlay][mac][cpu][host-forward]") {
    @autoreleasepool {
        FocusGuard guard;

        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — overlay key-forwarding test skipped.");
        }
        PulpTestForwardRecorder* daw =
            [[PulpTestForwardRecorder alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
        window.contentView = daw;

        View root;
        root.set_bounds({0, 0, 400, 200});
        auto popover_owned = std::make_unique<FocusRecordingView>();
        auto* popover = popover_owned.get();
        popover->text_input = false;
        popover->set_bounds({100, 50, 200, 100});
        auto control_owned = std::make_unique<FocusRecordingView>();
        auto* control = control_owned.get();
        control->text_input = false;
        control->set_focusable(true);
        control->set_bounds({10, 10, 60, 30});
        popover->add_child(std::move(control_owned));
        root.add_child(std::move(popover_owned));

        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);

        popover->claim_overlay();
        popover->set_overlay_consumes_outside_click(true);
        control->claim_input_focus();
        [pulp_view syncKeyFocus];
        REQUIRE(window.firstResponder == pulp_view);

        // a, w and s play notes; Space is transport.
        [pulp_view keyDown:make_key_event(0, 0, @"a")];
        [pulp_view keyDown:make_key_event(13, 0, @"w")];
        [pulp_view keyDown:make_key_event(1, 0, @"s")];
        [pulp_view keyDown:make_key_event(49, 0, @" ")];
        REQUIRE(daw.forwardedKeyDowns == 4);
        CHECK(control->lost_count == 0);
        CHECK(View::focused_input_ == control);
        CHECK(window.firstResponder == pulp_view);

        host->detach();
        host.reset();
        [window close];
    }
}

TEST_CASE("PluginViewHost (mac CPU) — keys the editor did not consume reach the DAW",
          "[plugin-view-host][key-focus][mac][cpu][host-forward]") {
    @autoreleasepool {
        FocusGuard guard;

        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 200)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        if (!window || !window.contentView) {
            SKIP("No Cocoa window — key-forwarding contract test skipped.");
        }
        // Stand in for the host view the editor is embedded in, so the
        // forward path has somewhere real to hand a key back to.
        PulpTestForwardRecorder* daw =
            [[PulpTestForwardRecorder alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
        window.contentView = daw;

        View root;
        root.set_bounds({0, 0, 400, 200});
        auto field_owned = std::make_unique<ScriptedTextInputView>();
        auto* field = field_owned.get();
        field->set_bounds({10, 10, 200, 40});
        // The editor's own shortcut. Everything else it declines.
        field->claims = KeyCode::z;
        field->claims_modifiers = pulp::view::kModCmd;
        root.add_child(std::move(field_owned));

        PluginViewHost::Options opts;
        opts.size = {400u, 200u};
        opts.use_gpu = false;
        auto host = PluginViewHost::create(root, opts);
        REQUIRE(host != nullptr);
        host->attach_to_parent((__bridge void*)daw);
        NSView* pulp_view = find_pulp_plugin_view(daw);
        REQUIRE(pulp_view != nil);

        field->claim_input_focus();
        [pulp_view syncKeyFocus];
        REQUIRE([pulp_view acceptsFirstResponder]);

        // ⌘Z is the editor's: it must NOT also reach the host.
        [pulp_view keyDown:make_key_event(6, NSEventModifierFlagCommand, @"z")];
        REQUIRE(daw.forwardedKeyDowns == 0);

        // Space with a field focused is text, so the host must not get it
        // either — this is the one the field genuinely wins.
        [pulp_view keyDown:make_key_event(49, 0, @" ")];
        REQUIRE(daw.forwardedKeyDowns == 0);

        // ⌘S is nobody's here. A text field holding focus is not a licence to
        // swallow every chord: the host owns its own shortcuts, and a key the
        // field declined that cannot be text has nothing left to become.
        [pulp_view keyDown:make_key_event(1, NSEventModifierFlagCommand, @"s")];
        REQUIRE(daw.forwardedKeyDowns == 1);
        // Handing the chord to the host does not end the field's input: it
        // keeps focus and the editor keeps the keyboard for the next key.
        CHECK(View::focused_input_ == field);
        CHECK(window.firstResponder == pulp_view);

        // ⌃Space is a host chord too.
        [pulp_view keyDown:make_key_event(49, NSEventModifierFlagControl, @" ")];
        REQUIRE(daw.forwardedKeyDowns == 2);

        // The one that matters most: with nothing focused, Space is transport.
        field->release_input_focus();
        [pulp_view keyDown:make_key_event(49, 0, @" ")];
        REQUIRE(daw.forwardedKeyDowns == 3);

        host->detach();
        host.reset();
        [window close];
    }
}

#endif  // __APPLE__
