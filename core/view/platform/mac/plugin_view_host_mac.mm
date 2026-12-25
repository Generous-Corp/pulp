#include <pulp/view/plugin_view_host.hpp>

#include <TargetConditionals.h>
#include "mac_gpu_host_config.h"
#if TARGET_OS_OSX

// Per-binary-unique ObjC class names (renames PulpPluginView / PulpGpuPluginView
// / PulpAccessibilityElement when a shipped binary defines
// PULP_VIEW_OBJC_SUFFIX). Must precede the first reference to those classes.
#include "pulp_mac_objc_names.h"
#include "accessibility_mac_host_lifetime.hpp"

#import <Cocoa/Cocoa.h>
#include <pulp/canvas/cg_canvas.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/view/accessibility.hpp>
#include <pulp/view/continuous_frames.hpp> // needs_continuous_frames (CPU + GPU host repaint gate)
#include <pulp/view/host_drag_coalescer.hpp> // per-presented-frame drag coalescing
#include <pulp/view/input_events.hpp>
#include "../../src/pending_resize.hpp"
#include <pulp/view/modal.hpp>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <pulp/view/overlay_dismissal.hpp>
#include <pulp/view/platform/ns_role_mapping.hpp>
#include <pulp/view/pointer_dispatch.hpp> // dispatch_context_menu (no-Skia builds too)
#include <pulp/view/script_event_dispatch.hpp>
#include <pulp/view/text_editor.hpp> // focus-release affordance: single-line check
#include <pulp/view/ui_components.hpp>
#include <pulp/view/widgets.hpp>
#include <pulp/view/window_host.hpp> // compute_design_viewport_transform
// CoreVideo is used unconditionally now: the CPU (CoreGraphics, no-Skia)
// plugin host also drives a CVDisplayLink for continuous frames + the idle
// pump, not just the GPU host. Must be outside the PULP_HAS_SKIA guard.
#import <CoreVideo/CVDisplayLink.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>

#include <functional>
#include <iostream>
#include <memory>
#include <mutex>

// Reuse the standalone window host's coordinate/event helpers (to_local,
// view_is_in_tree, modifiers_from_ns_flags) — same pulp-view-core lib.
#include "plugin_view_host_mac_script_keys.hpp"
#include "window_host_mac_internal.hpp"

// The host frame pump drives BOTH the Core Graphics and the Skia paths (the CG
// host owns a HostFramePump member and calls should_dispatch_host_frame /
// begin_host_frame / advance_host_frame), so these must not sit behind
// PULP_HAS_SKIA — a non-Skia build would not see the type.
#include <pulp/view/frame_clock.hpp>
#include <pulp/view/host_frame_pump.hpp>
#include <pulp/view/hover_cursor.hpp>
#include <pulp/view/plugin_key_routing.hpp>

#ifdef PULP_HAS_SKIA
#include <pulp/render/gpu_surface.hpp>
#include <pulp/render/skia_surface.hpp>
#include <pulp/view/widgets.hpp>
#include <pulp/view/ui_components.hpp>
#include "window_host_mac_capture.h"  // mac_capture::encode_rgba_to_png
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <CoreVideo/CVDisplayLink.h>
#import <Metal/Metal.h>
#endif

// Forward declaration for the macOS NSAccessibility bridge defined in
// text_accessibility_macos.mm. Lets PulpPluginView merge text-a11y
// elements into -accessibilityChildren without pulling the whole
// scaffold header transitively.
namespace pulp::view {
NSArray* pulp_text_accessibility_all_elements_macos();
}

extern "C" void pulp_mac_plugin_text_input_client_category_anchor();

// ── PulpPluginView: NSView subclass for DAW embedding ────────────────────────
// Interface shared with the text-input and drag-drop categories.
#include "plugin_view_host_mac_view.h"

// ── Accessibility element wrapping a Pulp View ──────────────────────────────

@interface PulpAccessibilityElement : NSAccessibilityElement {
@private
    pulp::view::ViewCapture _viewCapture;
    pulp::view::View* _rootView;
    std::weak_ptr<const std::uint64_t> _rootLifetime;
    std::weak_ptr<const std::uint8_t> _hostLifetime;
    PulpPluginView* _hostView;  // non-owning; guarded by _hostLifetime
}
- (void)captureView:(pulp::view::View*)view host:(PulpPluginView*)host;
- (pulp::view::View*)liveView;
@end

@implementation PulpAccessibilityElement
- (void)captureView:(pulp::view::View*)view host:(PulpPluginView*)host {
    _viewCapture.set(view);
    _rootView = host ? host.rootView : nullptr;
    _rootLifetime = _rootView
                        ? _rootView->import_binding_lifetime_token()
                        : std::weak_ptr<const std::uint64_t>{};
    _hostLifetime = pulp::view::capture_accessibility_host_lifetime(host);
    _hostView = host;
}

- (pulp::view::View*)liveView {
    // AppKit may retain this element after the plug-in NSView is gone. Reject
    // that case from the root's weak lifetime token before messaging the
    // unretained native host or dereferencing either cached C++ pointer.
    if (!_rootView || _rootLifetime.expired() || _hostLifetime.expired())
        return nullptr;
    return _viewCapture.live_in(*_rootView);
}

- (NSAccessibilityRole)accessibilityRole {
    auto* view = [self liveView];
    if (!view) return NSAccessibilityGroupRole;
    // Shared table with the standalone window host — see
    // platform/ns_role_mapping.hpp. Views with AccessRole::none never reach
    // here (collectAccessibleChildren: skips them).
    return pulp::view::ns_role_for_access_role(view->access_role());
}

- (NSString*)accessibilityLabel {
    auto* view = [self liveView];
    if (!view || view->access_label().empty()) return nil;
    return [NSString stringWithUTF8String:view->access_label().c_str()];
}

- (id)accessibilityValue {
    auto* view = [self liveView];
    if (!view) return nil;
    // Same shared resolver as the standalone window host
    // (accessibility_mac.mm): value interface → text interface → access_value.
    const std::string value = pulp::view::accessibility_value_string(*view);
    if (value.empty()) return nil;
    return [NSString stringWithUTF8String:value.c_str()];
}

- (NSRect)accessibilityFrame {
    auto* view = [self liveView];
    PulpPluginView* host = _hostView;
    if (!view || !host) return NSZeroRect;
    auto b = view->bounds();
    NSRect localRect = NSMakeRect(b.x, b.y, b.width, b.height);
    return [host convertRect:localRect toView:nil];
}

- (BOOL)isAccessibilityElement { return [self liveView] != nullptr; }
@end

// ── Shared mouse-input dispatch for embedded plugin views ────────────────────
//
// Both PulpPluginView (CPU) and PulpGpuPluginView (GPU) embed a Pulp View tree
// in a DAW editor window and must route native mouse events into it. This is
// the same hit_test → on_mouse_event + on_mouse_down/drag/up + W3C pointer/drag
// bubbling that the standalone MacGpuWindowHost's PulpView does — without it the
// editor paints but swallows every click (the bug seen in Logic). Kept as free
// functions so the two ObjC view classes share one implementation.
namespace {

pulp::view::Point pulp_plugin_local_point(NSView* self, NSEvent* event) {
    NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    // NSView is not flipped (both plugin views return isFlipped NO): Y=0 is the
    // bottom, so flip into the view tree's top-down space.
    const float h = static_cast<float>(self.bounds.size.height);
    return pulp::view::Point{static_cast<float>(p.x), h - static_cast<float>(p.y)};
}

// Forward declaration (defined below): the currently-focused input widget IF it
// belongs to `root`'s tree, else nullptr. Used by the mouse-down focus protocol.
static pulp::view::View* pulp_focus_under_root(pulp::view::View* root);
static pulp::view::View* pulp_plugin_cancel_marked_text_and_revalidate(
    pulp::view::View* root, NSView* host, pulp::view::View* view);
static pulp::view::View* pulp_live_root(NSView* view);

// Dispatched handlers (on_click / on_mouse_* / on_pointer_event / on_drag) are
// std::function callbacks — for a scripted UI they reach into the JS bridge and
// CAN throw. If a C++ exception unwinds out of these functions it crosses the
// AppKit ObjC frame that delivered the event → undefined behavior / host crash.
// Wrap each dispatch in try/catch, exactly as the standalone PulpView mouse
// handlers do (window_host_mac.mm), so a throwing handler is contained.

// The open ComboBox dropdown under `pt` (root coords), or null. Scoped to THIS
// editor's root. Several Pulp plugins can be open in one AU hosting-service
// process; the process-wide `active_popup_` mirror would hand this editor's
// click/wheel/hover to another plugin's open dropdown whenever the rects
// overlap, and would leave the drag capture pointing into a tree this host does
// not own.
pulp::view::ComboBox* pulp_plugin_open_popup_at(pulp::view::View* root,
                                                pulp::view::Point pt) {
    if (!root) return nullptr;
    auto* combo = pulp::view::enabled_open_popup_in(*root);
    if (!combo) return nullptr;
    float ddx = 0, ddy = 0, ddw = 0, ddh = 0;
    if (!combo->dropdown_window_rect(ddx, ddy, ddw, ddh)) return nullptr;
    if (pt.x < ddx || pt.x > ddx + ddw || pt.y < ddy || pt.y > ddy + ddh) return nullptr;
    return combo;
}

// Route an event at window-point `pt` to an open ComboBox popup when the point
// falls inside its (flip/scroll/clamp-aware) menu rect. The dropdown paints as an
// overlay OVER sibling views, so a plain hit_test lands on the sibling
// underneath — this mirrors the standalone host's active_popup_ bypass so
// dropdown selection + wheel-scroll work in an EMBEDDED plugin editor (Logic/AU
// etc.), not just the standalone window. `configure` fills the event-specific
// fields. Returns whether the event was routed. Target liveness is reported
// separately through `capture`; a handled event must never fall through merely
// because its callback removed the combo.
bool pulp_plugin_route_to_open_popup(
    pulp::view::View* root, pulp::view::Point pt,
    const std::function<void(pulp::view::MouseEvent&)>& configure,
    pulp::view::ViewCapture* capture = nullptr) {
    auto* combo = pulp_plugin_open_popup_at(root, pt);
    if (!combo) return false;
    pulp::view::MouseEvent me;
    me.position = pulp::view::mac_geometry::to_local(pt, combo, root);
    me.window_position = pt;
    configure(me);
    if (capture) capture->set(combo);
    try {
        combo->on_mouse_event(me);
    } catch (...) {
        // Publishing before dispatch makes removal re-entrancy safe, but a
        // failed press never completed and must not leave a drag captured.
        if (capture) capture->reset();
        throw;
    }
    if (capture && !capture->live_in(*root)) capture->reset();
    return true;
}

void pulp_plugin_mouse_down(NSView* host, pulp::view::View* root, NSEvent* event,
                            pulp::view::Point pt, pulp::view::ViewCapture* drag_target) {
  try {
    if (!root) return;
    // Route a click inside an open dropdown to the combo BEFORE hit_test (which
    // would otherwise land on the sibling view the menu overlays).
    if (pulp_plugin_route_to_open_popup(
            root, pt, [&](pulp::view::MouseEvent& me) {
                me.button = pulp::view::MouseButton::left;
                me.modifiers = pulp::view::mac_geometry::modifiers_from_ns_flags(
                    event.modifierFlags);
                me.is_down = true;
                me.phase = pulp::view::MousePhase::press;
                me.click_count = static_cast<int>(event.clickCount);
            }, drag_target)) {
        return;
    }

    // Generalized overlay routing, in the same slot the standalone host runs
    // it: after the ComboBox popup path and before the regular hit_test. A
    // React / imported-design popover claims `View::active_overlay_`, which
    // this host previously never consulted — so clicking outside such a
    // dropdown inside a DAW editor never closed it, while the identical UI
    // dismissed correctly in the standalone app.
    {
        const auto overlay_press = pulp::view::route_press_to_active_overlay(
            *root, pt);
        if (overlay_press.consume_press) {
            drag_target->reset();
            return;
        }
        if (overlay_press.routing == pulp::view::OverlayPressRouting::routed) {
            drag_target->set(overlay_press.target);
            pulp::view::ComboBox::notify_global_click(drag_target->live_in(*root));
            // Match the ordinary plug-in press path: native IME teardown must
            // happen before focus transfer. The callback may synchronously
            // rebuild the overlay, so resolve through the root-owned overlay
            // slot again instead of retaining the pre-callback target.
            if (auto* te = dynamic_cast<pulp::view::TextEditor*>(
                    pulp_focus_under_root(root));
                te && te->has_marked_text()) {
                pulp_plugin_cancel_marked_text_and_revalidate(root, host, te);
                const auto refreshed = pulp::view::route_press_to_active_overlay(
                    *root, pt);
                if (refreshed.routing !=
                    pulp::view::OverlayPressRouting::routed) {
                    drag_target->reset();
                    return;
                }
                drag_target->set(refreshed.target);
            }
            auto* target = drag_target->live_in(*root);
            if (!target ||
                !pulp::view::transfer_input_focus(*root, target, pulp::view::FocusCause::pointer)) {
                drag_target->reset();
                return;
            }
            // bubble=false matches the standalone host's overlay path, which
            // has never bubbled pointerdown to ancestors from inside an
            // overlay. Unifying that is a separate, deliberate decision.
            if (!pulp::view::deliver_mouse_down(
                    *root, drag_target->live_in(*root), pt,
                    pulp::view::mac_geometry::modifiers_from_ns_flags(
                        event.modifierFlags),
                    static_cast<int>(event.clickCount), /*bubble=*/false))
                drag_target->reset();
            return;
        }
        // A click-through dismissal, not_hittable, and no_overlay fall through
        // to the regular path below. Consuming overlays returned above.
    }

    pulp::view::MouseEvent gesture_event;
    gesture_event.position = pt;
    gesture_event.window_position = pt;
    gesture_event.button = pulp::view::MouseButton::left;
    gesture_event.modifiers = pulp::view::mac_geometry::modifiers_from_ns_flags(
        event.modifierFlags);
    gesture_event.is_down = true;
    gesture_event.phase = pulp::view::MousePhase::press;
    gesture_event.click_count = static_cast<int>(event.clickCount);
    if (pulp::view::should_yield_to_gesture(*root, gesture_event)) {
        drag_target->reset();
        return;
    }

    drag_target->set(root->hit_test(pt));
    pulp::view::ComboBox::notify_global_click(drag_target->live_in(*root));
    if (!drag_target->live_in(*root)) return;
    using namespace pulp::view::mac_geometry;
    // Cancel marked text through the native host first, then use the shared
    // focus protocol. Focus callbacks may synchronously replace either the
    // target or the current focus owner, so all later work resolves captures.
    {
        auto* prev = pulp_focus_under_root(root);
        if (auto* te = dynamic_cast<pulp::view::TextEditor*>(prev); te && te->has_marked_text()) {
            pulp_plugin_cancel_marked_text_and_revalidate(root, host, prev);
            drag_target->set(root->hit_test(pt));
            if (!drag_target->live_in(*root)) return;
        }
        auto* target = drag_target->live_in(*root);
        if (!target ||
            !pulp::view::transfer_input_focus(*root, target, pulp::view::FocusCause::pointer)) {
            drag_target->reset();
            return;
        }
    }

    // Delivery — modern press, legacy on_mouse_down, and the W3C pointerdown
    // bubble to registerPointer ancestors — is the portable
    // pulp::view::deliver_mouse_down, shared with the standalone host, with
    // per-hop liveness re-checks (the plug-in path previously delivered the
    // legacy channel without re-validating after the modern handler could have
    // unmounted the target — a latent UAF the shared verb closes). Clear the
    // captured target if a handler unmounted it mid-dispatch.
    if (!pulp::view::deliver_mouse_down(*root, drag_target->live_in(*root), pt,
                                        modifiers_from_ns_flags(event.modifierFlags),
                                        static_cast<int>(event.clickCount))) {
        drag_target->reset();
    } else if (auto* target = drag_target->live_in(*root)) {
        // A press handler can switch grab -> grabbing. AppKit does not send a
        // cursorUpdate while this view owns the drag, so publish the captured
        // view's post-handler style at each pointer phase.
        set_ns_cursor_for_style(target->cursor());
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[plugin-view-host] mouseDown handler threw: %s\n", e.what());
  } catch (...) {
    std::fprintf(stderr, "[plugin-view-host] mouseDown handler threw (unknown)\n");
  }
}

// Thin null-guard over the portable verb. The routing decision itself —
// including honoring OverlayPressTarget::consume_press, so a right-click that
// dismisses a consuming popover cannot ALSO open a context menu on the control
// underneath — lives in pulp::view::route_context_press, where it is shared and
// headlessly testable (see test_overlay_routing.cpp).
pulp::view::ContextPressResult pulp_plugin_context_press(
    pulp::view::View* root, pulp::view::Point point) {
    if (!root) return {};
    return pulp::view::route_context_press(*root, point);
}

// Delivery half of a drag tick, shared by the immediate (fail-safe) path and
// by the per-presented-frame flush. The captured target is re-resolved HERE,
// not by the caller, so a view unmounted between submit and flush is handled
// by the same liveness check on both paths rather than by two of them.
//
// Routing itself is the portable pulp::view::deliver_mouse_drag (shared with
// the window host, and headlessly testable) — see pointer_dispatch.hpp for the
// ordering contract.
void pulp_plugin_deliver_drag(pulp::view::View* root, const pulp::view::PointerSample& sample,
                              pulp::view::ViewCapture* drag_target) {
    try {
        if (!root || !drag_target)
            return;
        auto* live_target = drag_target->live_in(*root);
        if (!live_target)
            return;
        pulp::view::deliver_mouse_drag(*root, live_target, sample.position, sample.modifiers,
                                       sample.click_count, sample.button, sample.pointer);
        if (auto* target = drag_target->live_in(*root))
            pulp::view::mac_geometry::set_ns_cursor_for_style(target->cursor());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[plugin-view-host] drag delivery threw: %s\n", e.what());
    } catch (...) {
        std::fprintf(stderr, "[plugin-view-host] drag delivery threw (unknown)\n");
    }
}

// Build the deliver callback a HostDragCoalescer hands each released sample.
pulp::view::HostDragCoalescer::Deliver
pulp_plugin_drag_deliverer(pulp::view::View* root, pulp::view::ViewCapture* drag_target) {
    return [root, drag_target](const pulp::view::PointerSample& s) {
        pulp_plugin_deliver_drag(root, s, drag_target);
    };
}

// `event` supplies the modifier flags and click count the drag carries. They
// used to be dropped on the floor: the drag phase was delivered on the legacy
// `on_mouse_drag(Point)` channel ONLY, so a view could read Shift/Cmd on press
// and on release but never DURING the drag.
//
// The sample is HELD for the next presented frame rather than delivered now
// (see host_drag_coalescer.hpp). Returns whether the caller should arm the
// frame driver: exactly once per held run, not once per raw AppKit event. One
// signal per frame keeps the frame driver's dispatch gate open, which is all a
// flush needs (what the flushed motion changes repaints itself); one per
// sample is precisely the O(events) cost coalescing exists to remove.
bool pulp_plugin_mouse_drag(pulp::view::View* root, NSEvent* event, pulp::view::Point pt,
                            pulp::view::ViewCapture* drag_target,
                            pulp::view::HostDragCoalescer* coalescer) {
    try {
        using namespace pulp::view::mac_geometry;
        if (!root)
            return false;
        const uint16_t mods = modifiers_from_ns_flags(event.modifierFlags);
        pulp::view::MouseEvent gesture_event;
        gesture_event.position = pt;
        gesture_event.window_position = pt;
        gesture_event.button = pulp::view::MouseButton::left;
        gesture_event.modifiers = mods;
        gesture_event.is_down = true;
        gesture_event.phase = pulp::view::MousePhase::drag;
        if (!drag_target->live_in(*root))
            drag_target->reset();
        if (pulp::view::should_yield_to_gesture(*root, gesture_event)) {
            // Claim landed mid-drag: hand the pointer to the gesture, but close the
            // bracket the delivered press opened, and drop the target so the widget
            // cannot silently resume dragging (with a position jump) if the gesture
            // later goes terminal.
            //
            // FLUSH BEFORE THE HANDOFF, and specifically before the capture is
            // reset below. The handoff CLOSES this target's bracket; motion held
            // from before the claim belongs inside it, so it has to be delivered
            // while the capture still resolves. Flushing after the reset would drop
            // it; not flushing would strand it until a later frame delivered it to
            // a target whose gesture had already ended.
            if (coalescer)
                coalescer->flush_frame(pulp_plugin_drag_deliverer(root, drag_target));
            auto* handoff_target = drag_target->live_in(*root);
            drag_target->reset();
            pulp::view::deliver_gesture_handoff(*root, handoff_target, pt, mods,
                                                static_cast<int>(event.clickCount));
            return true;
        }
        pulp::view::PointerSample sample;
        sample.position = pt;
        sample.modifiers = mods;
        sample.click_count = static_cast<int>(event.clickCount);
        sample.phase = pulp::view::MousePhase::drag;
        sample.button = pulp::view::MouseButton::left;
        sample.pointer.movement_x = static_cast<float>(event.deltaX);
        // Preserve the established macOS relative-input contract: AppKit's raw
        // deltaY is already the signed movement Pulp widgets consume. Negating it
        // here makes bottom-right resize handles shrink on a physical downward
        // drag and disagrees with MacWindowHost's relative-mouse path.
        sample.pointer.movement_y = static_cast<float>(event.deltaY);
        sample.pointer.has_movement_delta = true;
        if (!coalescer) {
            pulp_plugin_deliver_drag(root, sample, drag_target);
            return true;
        }
        return coalescer->submit(sample, pulp_plugin_drag_deliverer(root, drag_target)).arm_repaint;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[plugin-view-host] mouseDragged handler threw: %s\n", e.what());
        return true;
    } catch (...) {
        std::fprintf(stderr, "[plugin-view-host] mouseDragged handler threw (unknown)\n");
        return true;
    }
}

void pulp_plugin_mouse_up(pulp::view::View* root, NSEvent* event, pulp::view::Point pt,
                          pulp::view::ViewCapture* drag_target,
                          pulp::view::HostDragCoalescer* coalescer) {
    try {
        using namespace pulp::view::mac_geometry;
        if (!root)
            return;
        // A release must never reach a handler before the motion that preceded it,
        // and must never swallow it. Flush FIRST — ahead of the gesture-yield check
        // below — so every consumer sees the same order regardless of which path
        // claims the release. A widget whose gesture protocol rejects a terminal
        // that arrives without its preceding motion then fails loudly rather than
        // silently.
        if (coalescer)
            coalescer->flush_frame(pulp_plugin_drag_deliverer(root, drag_target));
        pulp::view::MouseEvent gesture_event;
        gesture_event.position = pt;
        gesture_event.window_position = pt;
        gesture_event.button = pulp::view::MouseButton::left;
        gesture_event.modifiers = modifiers_from_ns_flags(event.modifierFlags);
        gesture_event.is_down = false;
        gesture_event.phase = pulp::view::MousePhase::release;
        gesture_event.click_count = static_cast<int>(event.clickCount);
        if (!drag_target->live_in(*root))
            drag_target->reset();
        if (pulp::view::should_yield_to_gesture(*root, gesture_event)) {
            // A recognizer can only claim on this release (a double-tap reaches
            // `ended` on the SECOND release), by which point the press was already
            // delivered — the widget is mid-gesture. Dropping the up here leaves
            // that bracket open: Knob::on_mouse_down fired on_gesture_begin and
            // enabled relative-mouse mode, and only on_mouse_up clears them, so the
            // host keeps beginEdit open with no endEdit and the DAW holds an
            // automation touch. Close it before bailing.
            auto* handoff_target = drag_target->live_in(*root);
            drag_target->reset();
            pulp::view::deliver_gesture_handoff(*root, handoff_target, pt,
                                                modifiers_from_ns_flags(event.modifierFlags),
                                                static_cast<int>(event.clickCount));
            return;
        }
        auto* live_target = drag_target->live_in(*root);
        if (!live_target)
            return;
        // Routing — legacy up, modern release, the W3C pointerup bubble, and the
        // same-target click-suppression decision — is the portable
        // pulp::view::deliver_mouse_up, shared with the standalone host. The plug-in
        // host fires the click SYNCHRONOUSLY (no deferred liveness token) and has no
        // global-click report; both differences live entirely in this fire_click
        // hook, so the routing stays identical across hosts.
        pulp::view::MouseUpHost up_host;
        up_host.fire_click = [](const std::function<void()>& click_handler,
                                const std::string& /*clicked_id*/, uint16_t /*mods*/) {
            if (click_handler)
                click_handler();
        };
        pulp::view::deliver_mouse_up(*root, live_target, pt,
                                     modifiers_from_ns_flags(event.modifierFlags),
                                     static_cast<int>(event.clickCount), up_host);
        if (auto* target = drag_target->live_in(*root))
            set_ns_cursor_for_style(target->cursor());
        drag_target->reset();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[plugin-view-host] mouseUp handler threw: %s\n", e.what());
        if (drag_target)
            drag_target->reset();
    } catch (...) {
        std::fprintf(stderr, "[plugin-view-host] mouseUp handler threw (unknown)\n");
        if (drag_target)
            drag_target->reset();
    }
}

void pulp_plugin_wheel(pulp::view::View* root, pulp::view::Point pt, NSEvent* event) {
  try {
    if (!root) return;
    // Routing (popup bypass, empty-pane scroll fallback, value-widget step, W3C
    // wheel bubble) lives in the portable pulp::view::deliver_mouse_wheel shared
    // with the standalone window host — see pointer_dispatch.hpp for the
    // precedence contract. The embedded plugin host drives its own CVDisplayLink
    // frame pump, so no request_repaint hook is needed (empty = no-op).
    // A classic wheel reports line counts, a trackpad points; the view needs
    // the difference to size its scroll step.
    pulp::view::WheelAttributes attributes;
    attributes.modifiers = pulp::view::mac_geometry::modifiers_from_ns_flags(event.modifierFlags);
    attributes.precise = event.hasPreciseScrollingDeltas;
    pulp::view::deliver_mouse_wheel(*root, pt, static_cast<float>(event.scrollingDeltaX),
                                    static_cast<float>(-event.scrollingDeltaY), attributes,
                                    /*host=*/{});
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[plugin-view-host] scrollWheel handler threw: %s\n", e.what());
  } catch (...) {
    std::fprintf(stderr, "[plugin-view-host] scrollWheel handler threw (unknown)\n");
  }
}

// Route a keyDown to the currently focused input widget — the embedded analog of
// the standalone PulpView's key handling (window_host_mac.mm). Without this an
// embedded TextEditor (e.g. an imported search field) never receives typing: the
// host NSView is first responder but had no keyDown:, so characters were dropped.
// A click already sets focus (claim_input_focus in mouseDown). Returns true when
// a focused input consumed the event, so the caller only falls through to
// [super keyDown:] (host menu shortcuts etc.) when nothing was focused.
// The input-focus slot (`View::focused_input_`) is a process-GLOBAL static, so
// in a host with two Pulp plugin editors open at once it may point into a
// DIFFERENT editor's view tree. Every focus decision here must be scoped to
// THIS NSView's embedded root, or editor B steals/ misroutes the keyboard when
// editor A holds focus. Returns the focused view only when it is `root` or a
// descendant of it; nullptr otherwise. The static is auto-cleared by ~View
// (#1708), so the pointer is never stale.
static pulp::view::View* pulp_focus_under_root(pulp::view::View* root) {
    auto* fv = pulp::view::View::focused_input_;
    if (!fv || !root) return nullptr;
    for (pulp::view::View* v = fv; v != nullptr; v = v->parent())
        if (v == root) return fv;
    return nullptr;
}

struct PulpFocusIdentity {
    pulp::view::View* view = nullptr;
    std::uint64_t instance_id = 0;
    std::weak_ptr<const std::uint64_t> lifetime;

    bool matches(pulp::view::View* current) const {
        return current && current == view && !lifetime.expired() &&
               current->import_binding_instance_id() == instance_id;
    }
};

PulpFocusIdentity pulp_focus_identity(pulp::view::View* view) {
    return {
        .view = view,
        .instance_id = view ? view->import_binding_instance_id() : 0,
        .lifetime = view ? view->import_binding_lifetime_token()
                         : std::weak_ptr<const std::uint64_t>{},
    };
}

pulp::view::View* pulp_plugin_cancel_marked_text_and_revalidate(pulp::view::View* root,
                                                                NSView* host,
                                                                pulp::view::View* view) {
    if (!view) return nullptr;
    auto identity = pulp_focus_identity(view);
    if (auto* te = dynamic_cast<pulp::view::TextEditor*>(view); te && te->has_marked_text()) {
        try {
            te->set_marked_text("", 0, 0);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[plugin-view-host] IME marked-text cancellation threw: %s\n",
                         e.what());
        } catch (...) {
            std::fprintf(stderr, "[plugin-view-host] IME marked-text cancellation threw (unknown)\n");
        }
        if (host) [[host inputContext] discardMarkedText];
        auto* current = pulp_focus_under_root(root);
        if (!identity.matches(current)) return nullptr;
        return current;
    }
    return view;
}

// Text input and the separately bounded navigation-input capability are the
// only reasons an embedded editor may borrow the DAW keyboard. Mere
// focusability is never sufficient: it would steal transport and Musical
// Typing after an ordinary control click.
static bool pulp_text_input_focused_under_root(pulp::view::View* root) {
    auto* fv = pulp_focus_under_root(root);
    return fv != nullptr && fv->accepts_text_input();
}

static bool pulp_key_input_focused_under_root(pulp::view::View* root) {
    auto* fv = pulp_focus_under_root(root);
    return fv != nullptr &&
           (fv->accepts_text_input() || fv->accepts_navigation_input());
}

// Whether this editor should hold the DAW's keyboard right now.
//
// Focus is one reason; an overlay that owns the keyboard is the other. A
// modal, an open dropdown, or a popover the author declared as one is an
// active bounded interaction that owns Escape — and with nothing focused the
// editor is not first responder, so without this the Escape that closes it
// never arrives and the popover can only be dismissed with the mouse. The
// borrow is exactly as long as that overlay is open: -keyDown: re-syncs
// afterwards, so dismissing it hands the keyboard straight back. Keys the
// editor does not consume are forwarded to the host, so transport keys keep
// working meanwhile. What does and does not qualify — and why a bare claim
// does not — is pulp::view::root_overlay_owns_keyboard's contract.
static bool pulp_editor_should_hold_keyboard(pulp::view::View* root) {
    if (pulp_key_input_focused_under_root(root)) return true;
    return root != nullptr && pulp::view::root_overlay_owns_keyboard(*root);
}

bool pulp_plugin_event_has_private_use_function_character(NSEvent* event) {
    NSString* chars = event.charactersIgnoringModifiers;
    if (!chars) chars = event.characters;
    for (NSUInteger i = 0; i < chars.length; ++i) {
        const unichar ch = [chars characterAtIndex:i];
        if (ch >= 0xF700 && ch <= 0xF8FF) return true;
    }
    return false;
}

// The topmost ModalOverlay on screen under `view`, or nullptr. Topmost = last
// child wins, depth first, as it is painted; a hidden subtree is not on screen.
static pulp::view::ModalOverlay* pulp_topmost_modal_overlay(pulp::view::View* view) {
    if (view == nullptr || !view->visible())
        return nullptr;
    for (std::size_t i = view->child_count(); i > 0; --i)
        if (auto* modal = pulp_topmost_modal_overlay(view->child_at(i - 1)))
            return modal;
    return dynamic_cast<pulp::view::ModalOverlay*>(view);
}

// The open dialog under `root`, or nullptr: a ModalOverlay, or the active
// claimed overlay whose accessible role is dialog (role="dialog" or
// role="alertdialog"), the same definition overlay dismissal uses.
static pulp::view::View* pulp_open_dialog(pulp::view::View* root) {
    if (root == nullptr)
        return nullptr;
    if (auto* modal = pulp_topmost_modal_overlay(root))
        return modal;
    return pulp::view::keyboard_dialog_overlay(*root);
}

// The dialog that governs the keyboard, or nullptr when an open menu or a
// focused navigation view has it instead.
static bool pulp_is_inside(pulp::view::View* view, pulp::view::View* ancestor);

static pulp::view::View* pulp_dialog_holding_keys(pulp::view::View* root, pulp::view::View* focus) {
    auto* dialog = pulp_open_dialog(root);
    if (dialog == nullptr)
        return nullptr;
    // A menu or navigation view inside the dialog takes the menu rule while it
    // is open. One behind the dialog is inert and never takes the keys.
    // active_popup_in answers for the whole tree, so check containment here.
    if (pulp_is_inside(pulp::view::ComboBox::active_popup_in(*root), dialog) ||
        (focus != nullptr && !focus->accepts_text_input() && focus->accepts_navigation_input() &&
         pulp_is_inside(focus, dialog)))
        return nullptr;
    return dialog;
}

static bool pulp_is_inside(pulp::view::View* view, pulp::view::View* ancestor) {
    for (auto* v = view; v != nullptr; v = v->parent())
        if (v == ancestor)
            return true;
    return false;
}

// The keys a dialog keeps while the user works in it: Tab and Shift-Tab move
// between its controls, Space and Enter press the focused one, Escape dismisses
// it and the arrows adjust or move. No chord is kept. Every other key, Musical
// Typing included, goes to the DAW. An open menu (inside the dialog or not) and
// a focused navigation view keep their narrower navigation set.
static bool pulp_modal_dialog_key(const pulp::view::KeyEvent& key) {
    constexpr std::uint16_t kChordModifiers =
        pulp::view::kModCtrl | pulp::view::kModAlt | pulp::view::kModMeta | pulp::view::kModCmd;
    if ((key.modifiers & kChordModifiers) != 0)
        return false;
    using pulp::view::KeyCode;
    return key.key == KeyCode::tab || key.key == KeyCode::space || key.key == KeyCode::enter ||
           key.key == KeyCode::escape || key.key == KeyCode::left || key.key == KeyCode::right ||
           key.key == KeyCode::up || key.key == KeyCode::down;
}

// Tab or Shift-Tab while a dialog holds the keys. The focused control inside the
// dialog (a text field included) is offered the key first. If it declines,
// focus moves to the dialog's next or previous control, wrapping inside it. A
// control focused behind the dialog is never offered the key: focus moves into
// the dialog. The focus is read again after the control's handler runs, so a
// handler that moved focus keeps its move and a removed control is never used.
static bool pulp_dialog_tab(NSView* host, pulp::view::View& root, pulp::view::View* dialog,
                            const pulp::view::KeyEvent& key) {
    auto* current = pulp_focus_under_root(&root);
    pulp::view::View* from = nullptr;
    if (pulp_is_inside(current, dialog)) {
        const auto offered = pulp_focus_identity(current);
        if (pulp::view::deliver_key_event(*current, key))
            return pulp_live_root(host) == &root;
        // A handler may tear down the editor synchronously. Do not touch the
        // old root (or the old dialog) after that callback returns.
        if (pulp_live_root(host) != &root)
            return false;
        // Compare by identity, not address: a handler that destroyed the
        // control and focused a replacement at the same address has moved the
        // focus, and that move stands.
        auto* after = pulp_focus_under_root(&root);
        if (after != nullptr && !offered.matches(after))
            return true;
        dialog = pulp_dialog_holding_keys(&root, after);
        if (dialog == nullptr)
            return true;
        from = pulp_is_inside(after, dialog) ? after : nullptr;
    }
    const bool backwards = (key.modifiers & pulp::view::kModShift) != 0;
    auto* next = backwards ? pulp::view::View::focus_prev(*dialog, from)
                           : pulp::view::View::focus_next(*dialog, from);
    if (next != nullptr)
        pulp::view::transfer_input_focus(root, next, pulp::view::FocusCause::keyboard);
    return pulp_live_root(host) == &root;
}

// Set while the DAW has taken the keyboard from this editor (it moved first
// responder to its own view). An open overlay alone then no longer pulls the
// keyboard back; a new press inside the editor ends it. Kept on the NSView so
// the CPU and GPU editor views share it.
static char kPulpHostTookKeyboardKey = 0;

struct PulpSuppressedOverlay {
    pulp::view::View* view;
    std::uint64_t instance_id;
};

// The view that holds the editor's keyboard on its own, with nothing focused
// (a shown popover, an open dropdown or a visible modal), as the shared
// overlay policy decides it.
static pulp::view::View* pulp_keyboard_owner(pulp::view::View* root) {
    return root != nullptr ? pulp::view::keyboard_owning_overlay(*root) : nullptr;
}

static void pulp_set_host_took_keyboard(NSView* view, pulp::view::View* root, bool took) {
    if (!took) {
        objc_setAssociatedObject(view, &kPulpHostTookKeyboardKey, nil,
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return;
    }
    auto* overlay = pulp_keyboard_owner(root);
    if (overlay == nullptr) {
        objc_setAssociatedObject(view, &kPulpHostTookKeyboardKey, nil,
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return;
    }
    const PulpSuppressedOverlay suppressed{overlay, overlay->import_binding_instance_id()};
    objc_setAssociatedObject(view, &kPulpHostTookKeyboardKey,
                             [NSData dataWithBytes:&suppressed length:sizeof(suppressed)],
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static bool pulp_host_took_keyboard(NSView* view, pulp::view::View* root) {
    NSData* data = objc_getAssociatedObject(view, &kPulpHostTookKeyboardKey);
    if (data == nil || data.length != sizeof(PulpSuppressedOverlay))
        return false;
    PulpSuppressedOverlay suppressed{};
    [data getBytes:&suppressed length:sizeof(suppressed)];
    // The DAW's grab outlasts only the view that owned the keyboard when the
    // DAW took it. Once that view stops owning it (closed, hidden, replaced),
    // the next owner may borrow the keyboard again.
    auto* active = pulp_keyboard_owner(root);
    if (active == nullptr || active != suppressed.view ||
        active->import_binding_instance_id() != suppressed.instance_id) {
        objc_setAssociatedObject(view, &kPulpHostTookKeyboardKey, nil,
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return false;
    }
    return true;
}

// Whether this editor view should hold the DAW keyboard right now: a focused
// text or navigation view always, an open overlay unless the DAW has since
// taken the keyboard.
static bool pulp_view_should_hold_keyboard(NSView* view, pulp::view::View* root) {
    if (pulp_key_input_focused_under_root(root))
        return true;
    return root != nullptr && !pulp_host_took_keyboard(view, root) &&
           pulp::view::root_overlay_owns_keyboard(*root);
}

// A dialog key offered as a key equivalent while a dialog holds this editor's
// keyboard. A DAW may claim Space or Return there for its transport before the
// key reaches keyDown:, so the editor takes it first.
static bool pulp_dialog_key_equivalent(NSView* host, pulp::view::View* root, NSEvent* event) {
    if (root == nullptr || host.window.firstResponder != host)
        return false;
    if ((event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) != 0)
        return false;
    auto* focus = pulp_focus_under_root(root);
    auto* dialog = pulp_dialog_holding_keys(root, focus);
    if (dialog == nullptr)
        return false;
    const bool focus_in_dialog = focus != nullptr && pulp_is_inside(focus, dialog);
    if (focus_in_dialog && focus->accepts_text_input())
        return false;
    pulp::view::KeyEvent key;
    key.key = pulp::view::mac_geometry::key_code_from_ns(event.keyCode);
    key.modifiers = pulp::view::mac_geometry::modifiers_from_ns_flags(event.modifierFlags);
    return pulp_modal_dialog_key(key);
}

bool pulp_plugin_key_down(NSView* host, pulp::view::View* root, NSEvent* event,
                          pulp::view::PluginScriptKeys& script_keys) {
    try {
        if (!root)
            return false;

        pulp::view::PluginKeyOffer offer;
        offer.key.key = pulp::view::mac_geometry::key_code_from_ns(event.keyCode);
        offer.key.modifiers =
            pulp::view::mac_geometry::modifiers_from_ns_flags(event.modifierFlags);
        offer.key.is_down = true;
        offer.key.is_repeat = event.isARepeat;
        // AppKit's 0xF700-0xF8FF private-use range is how a function / arrow key
        // arrives; such a key carries no character, so a text field that declines
        // it has genuinely not consumed it.
        offer.is_function_key = pulp_plugin_event_has_private_use_function_character(event);
        // The root's global hook belongs to -performKeyEquivalent: on this
        // platform: AppKit offers every key-down there BEFORE -keyDown:, so
        // consulting it from both would fire an editor-wide shortcut (and the
        // script keydown listener behind it) twice for one press. So
        // `offer_global_hook` stays off here.
        //
        // Remember who held focus BEFORE the policy runs: on_key_event can commit
        // and blur (Return on a single-line field), and the identity check below
        // is what tells a moved focus apart from a stale pointer.
        auto* fv = pulp_focus_under_root(root);
        // A dialog owns Tab and Shift-Tab, for a text field inside it too, and
        // the content behind it is inert: a control, text field or menu
        // focused there is never offered any key. The dialog's own keys stop
        // here; every other key goes to the DAW. Escape still goes through the
        // policy, which dismisses the dialog.
        auto* dialog = pulp_dialog_holding_keys(root, fv);
        // Containment does not depend on who owns the navigation keys: a menu
        // open inside the dialog leaves a field behind the dialog just as inert.
        auto* open_dialog = pulp_open_dialog(root);
        const bool behind_dialog =
            open_dialog != nullptr && fv != nullptr && !pulp_is_inside(fv, open_dialog);

        // An open IME composition owns the key outright, unless its field is
        // behind a dialog. Dialog containment wins before either native text
        // input or command routing so background content stays inert.
        if (!behind_dialog) {
            if (auto* composing = fv) {
                if (auto* te = dynamic_cast<pulp::view::TextEditor*>(composing);
                    te && te->has_marked_text()) {
                    [host interpretKeyEvents:@[ event ]];
                    if (pulp_live_root(host) == root)
                        root->request_repaint();
                    return true;
                }
            }
        }
        if (dialog != nullptr && pulp_modal_dialog_key(offer.key)) {
            if (offer.key.key == pulp::view::KeyCode::tab) {
                if (pulp_dialog_tab(host, *root, dialog, offer.key) && pulp_live_root(host) == root)
                    root->request_repaint();
                return true;
            }
            if ((behind_dialog || fv == nullptr) && offer.key.key != pulp::view::KeyCode::escape) {
                if (pulp_live_root(host) == root)
                    root->request_repaint();
                return true;
            }
        }
        if (behind_dialog && offer.key.key != pulp::view::KeyCode::escape) {
            // A menu open inside the dialog still answers its navigation keys.
            auto* popup = pulp::view::ComboBox::active_popup_in(*root);
            if (popup != nullptr && pulp_is_inside(popup, open_dialog) &&
                pulp::view::is_plugin_navigation_key(offer.key.key, offer.key.modifiers)) {
                pulp::view::deliver_key_event(*popup, offer.key);
                if (pulp_live_root(host) == root)
                    root->request_repaint();
                return true;
            }
            if (pulp_modal_dialog_key(offer.key)) {
                if (pulp_live_root(host) == root)
                    root->request_repaint();
                return true;
            }
            return false;
        }
        const bool text_focused = fv != nullptr && fv->accepts_text_input();
        const bool nav_focused = fv != nullptr && !text_focused && fv->accepts_navigation_input();
        const auto handled_focus = pulp_focus_identity(fv);

        // Who consumes this key is the shared policy's answer, not this host's:
        // overlay Escape, then the focused view. Anything neither claimed is
        // the DAW's.
        const auto disposition = pulp::view::route_plugin_key(*root, offer);
        // Overlay callbacks can synchronously tear down the editor (Escape is
        // the common case). Never inspect focus or repaint through the old
        // root after dispatch returns.
        if (pulp_live_root(host) != root)
            return true;

        // A dialog keeps the keys that operate it even when the focused control
        // declined them.
        if (dialog != nullptr && !text_focused && pulp_modal_dialog_key(offer.key) &&
            disposition == pulp::view::PluginKeyDisposition::forward_to_host) {
            if (pulp_live_root(host) == root)
                root->request_repaint();
            return true;
        }

        if (!text_focused) {
            if (disposition == pulp::view::PluginKeyDisposition::forward_to_host) {
                // A scripted document that claimed navigation focus answers last,
                // through the per-press de-duplicating dispatcher (AppKit offers
                // one press to both performKeyEquivalent: and keyDown:).
                if (nav_focused)
                    return script_keys.dispatch(root, event);
                // A view holding the focus slot while claiming NEITHER keyboard
                // is not why this editor has the key. With no open overlay,
                // acceptsFirstResponder is false for it, so the DAW already
                // owns the keyboard and there is nothing to hand back. While an
                // overlay holds the keyboard for Escape, though, this editor IS
                // the first responder, and a key nobody claimed (Musical
                // Typing, Space for transport) must go on to the DAW.
                if (fv != nullptr && !pulp_editor_should_hold_keyboard(root)) {
                    root->request_repaint();
                    return true;
                }
                return false;
            }
            root->request_repaint();
            return true;
        }

        // ── A text field holds focus ────────────────────────────────────────
        // A key it declined that cannot be text — a Command/Control chord, a
        // function key — is NOT consumed. Reporting it handled here is what
        // makes host shortcuts and F-key transport die for as long as a type-in
        // happens to be open, which reads as "the plugin ate my keyboard".
        if (disposition == pulp::view::PluginKeyDisposition::forward_to_host)
            return false;

        fv = pulp_focus_under_root(root);
        if (!handled_focus.matches(fv)) {
            root->request_repaint();
            return true;
        }

        // Text insertion is offered to AppKit's text input manager so dead keys and
        // IME composition reach insertText:/setMarkedText:. Tab is excluded because
        // it is the focus-release affordance below, never a literal tab character.
        if (disposition == pulp::view::PluginKeyDisposition::insert_as_text &&
            offer.key.key != pulp::view::KeyCode::tab) {
            [host interpretKeyEvents:@[ event ]];
            fv = pulp_focus_under_root(root);
            if (!handled_focus.matches(fv)) {
                root->request_repaint();
                return true;
            }
        }
        // Focus-release affordance — hand the keyboard back to the DAW. While a text
        // field holds focus the editor view is first responder, so transport keys
        // (Space, R, …) go to the field, not the host. Escape blurs a focused TEXT
        // EDITOR; Tab/Return blur a single-line one (Return having just committed via
        // on_return). Once focus clears, syncKeyFocus / the forward path hands the
        // keyboard back so DAW shortcuts work again until the field is re-focused.
        // Scoped to TextEditor so a focusable NON-text widget (e.g. a custom view
        // that uses Escape for its own purpose) is never force-blurred out from
        // under itself. (pulp: AU hosted-view key routing.)
        if (auto* te = dynamic_cast<pulp::view::TextEditor*>(fv)) {
            const bool blur = (offer.key.key == pulp::view::KeyCode::escape) ||
                              (!te->multi_line && (offer.key.key == pulp::view::KeyCode::tab ||
                                                   offer.key.key == pulp::view::KeyCode::enter));
            if (blur) {
                auto* current = pulp_plugin_cancel_marked_text_and_revalidate(root, host, te);
                if (current) {
                    current->release_input_focus();
                    current->on_focus_changed(false);
                }
            }
        }
        root->request_repaint();
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[plugin-view-host] keyDown handler threw: %s\n", e.what());
        return true; // swallow; don't beep/propagate a half-handled key
    } catch (...) {
        std::fprintf(stderr, "[plugin-view-host] keyDown handler threw (unknown)\n");
        return true;
    }
}

// The host window's previous first responder, restored when a pulp widget
// releases text-input focus. Built without ARC and holding NO ownership: the
// saved pointer is NEVER dereferenced: it is re-found BY IDENTITY in the
// window's current view tree before use, so a responder freed while we held
// the keyboard degrades to nil (the window) instead of a dangling send. The
// restore matters: handing focus to nil instead of back to the host's own
// view leaves hosts like Logic with dead keyboard routing (Musical Typing
// stays silent after a type-in commit until the user resets the track).
static NSResponder* pulp_plugin_live_prior_responder(NSResponder* saved, NSWindow* win) {
    if (win.contentView == nil) return nil;
    // Nothing worth restoring, but NOT nothing to restore TO. Handing the
    // keyboard to nil makes the window itself first responder, and a window is
    // the end of the line: Logic's Musical Typing never sees the key. That is
    // invisible while the editor is backgrounded (the host's own window is key
    // and routes normally) and dead the moment it comes forward, which is
    // exactly how it was reported.
    //
    // `saved == win` is the common way in: foreground the editor with nothing
    // focused, click the composer, and the responder captured at grab time IS
    // the window. Falling back to the host's content view puts the keyboard
    // back inside the host's own responder chain instead of at its end.
    if (saved == nil || saved == (NSResponder*)win) return win.contentView;
    NSMutableArray<NSView*>* stack = [NSMutableArray arrayWithObject:win.contentView];
    while (stack.count > 0) {
        NSView* v = stack.lastObject;
        [stack removeLastObject];
        if (v == (NSView*)saved) return saved;
        [stack addObjectsFromArray:v.subviews];
    }
    // The saved responder is gone from the tree (the host tore down whatever
    // held it). Same rule as above: hand the keyboard back into the host's
    // chain, never to the window.
    return win.contentView;
}

// The editor view whose forwarded key the DAW is handling right now, or nil.
// While the DAW handles it, a focus sync for that view must not take the
// keyboard back: the DAW may be moving it to one of its own controls.
static NSView* g_pulp_key_forwarding_view = nil;

// The editor view that is handing the keyboard back to the DAW on its own (a
// field blurred, a popover closed), or nil. That is not the DAW taking it.
static NSView* g_pulp_self_release_view = nil;

struct PulpScopedViewMarker {
    PulpScopedViewMarker(NSView* __strong& slot, NSView* view) : slot_(slot), prior_(slot) {
        slot_ = view;
    }
    ~PulpScopedViewMarker() {
        slot_ = prior_;
    }
    NSView* __strong& slot_;
    NSView* prior_;
};

// Keep CPU and GPU embedded views on one responder-transfer contract. A text
// field temporarily borrows first responder from the host; when it releases,
// restore the same still-live host view instead of dropping the window to nil.
// An explicit host grab still wins through -resignFirstResponder, which clears
// `prior` before ending the widget's text input.
static void pulp_plugin_sync_key_focus(NSView* host,
                                       pulp::view::View* root,
                                       NSResponder*& prior) {
    NSWindow* win = host.window;
    if (!win) return;
    if (g_pulp_key_forwarding_view == host)
        return; // the DAW is handling our key
    const bool wants = pulp_view_should_hold_keyboard(host, root);
    if (wants && win.firstResponder != host) {
        prior = win.firstResponder;
        [win makeFirstResponder:host];
    } else if (!wants && win.firstResponder == host) {
        NSResponder* restore = pulp_plugin_live_prior_responder(prior, win);
        prior = nil;
        PulpScopedViewMarker releasing(g_pulp_self_release_view, host);
        [win makeFirstResponder:restore];
    }
}

// End the focused widget's text input because the HOST moved the keyboard
// away (the user clicked a host control while a type-in was open). Clearing
// the slot first makes the widget's own release_input_focus() a no-op, so
// the on_focus_changed notification can commit/close its editing UI without
// recursing. Returns true when a widget was actually ended (repaint needed).
// Scoped to `root`: a resignFirstResponder on THIS editor must never end a
// type-in owned by another open plugin editor (focused_input_ is global).
static bool pulp_plugin_end_key_input(NSView* host, pulp::view::View* root) {
    auto* fv = pulp_focus_under_root(root);
    if (!fv) return false;
    fv = pulp_plugin_cancel_marked_text_and_revalidate(root, host, fv);
    if (!fv) fv = pulp_focus_under_root(root);
    if (!fv) return true;
    fv->release_input_focus();
    try {
        fv->on_focus_changed(false);
    } catch (...) {
        std::fprintf(stderr, "[plugin-view-host] on_focus_changed(false) threw\n");
    }
    return true;
}

// Route a Cmd-chord (⌘A / ⌘C / ⌘V / ⌘X / ⌘Z …) to the focused editor. macOS
// delivers command-key equivalents through performKeyEquivalent: BEFORE keyDown:
// — without this override the host (e.g. Logic) consumes ⌘A as its own
// "Select All" and the embedded field never sees it, so select-all/copy/paste
// appear dead in the plugin (pulp: AU hosted-view key routing). Scoped to THIS
// editor's tree (focused_input_ is process-global). Returns true when consumed.
bool pulp_plugin_key_equivalent(NSView* host, pulp::view::View* root, NSEvent* event) {
    try {
        if (!root)
            return false;
        // Only intercept actual command chords; let everything else flow normally
        // so host menu shortcuts (⌘W, ⌘Q, ⌘S) keep working.
        if ((event.modifierFlags & NSEventModifierFlagCommand) == 0)
            return false;
        auto* focus = pulp_focus_under_root(root);
        if (auto* dialog = pulp_open_dialog(root);
            dialog != nullptr && focus != nullptr && !pulp_is_inside(focus, dialog))
            return false;
        pulp::view::KeyEvent ke;
        ke.key = pulp::view::mac_geometry::key_code_from_ns(event.keyCode);
        ke.modifiers = pulp::view::mac_geometry::modifiers_from_ns_flags(event.modifierFlags);
        ke.is_down = true;
        ke.is_repeat = event.isARepeat;
        if (auto* fv = focus; fv && fv->accepts_text_input()) {
            if (pulp::view::deliver_key_event(*fv, ke)) {
                // The field's handler may have closed the editor: repaint only a
                // root the view still shows.
                if (pulp_live_root(host) == root)
                    root->request_repaint();
                return true;
            }
            // A field that closed the editor and declined still acted on the
            // chord: the DAW must not act on it too.
            if (pulp_live_root(host) != root)
                return true;
        }
        // The focused view declined. A framework-level global hook (e.g. a
        // CommandRegistry carrying the open-settings convention
        // (kCommandOpenSettings, Cmd+,)) sees the chord next. The DAW owns the
        // keyboard: a chord no view and no hook claims returns false here and
        // forwards to the host unchanged, so an app that never registered a
        // settings command changes nothing about what the host receives.
        // The hook lives on the root it may close, so call a copy of it.
        if (auto hook = root->on_global_key) {
            const bool handled = hook(ke);
            // A hook that closed the editor acted on the chord, whatever it
            // returned, exactly as a field that closes it does.
            if (pulp_live_root(host) != root)
                return true;
            if (handled) {
                root->request_repaint();
                return true;
            }
        }
        return false;
    } catch (...) {
        std::fprintf(stderr, "[plugin-view-host] performKeyEquivalent handler threw\n");
        return false;
    }
}

// Set the macOS cursor from the view under `local` (root coords). Use the same
// complete mapping as the standalone host so diagonal resize, grab/grabbing,
// invisible, and CSS-backed styles cannot silently degrade in a plug-in view.
void pulp_plugin_apply_hover_cursor(pulp::view::View* root, pulp::view::Point local,
                                    pulp::view::HoverCursorTracker* tracker) {
  try {
    if (!root) return;
    // Remember the position so the frame path can re-resolve after content
    // moves under a pointer that never moves again.
    if (tracker) tracker->set_pointer(local);
    // Route hover over an OPEN dropdown to the combo so every row highlights:
    // the menu overlays sibling views, so a plain hit_test/simulate_hover would
    // land on the sibling under the lower rows and they'd never highlight.
    if (pulp_plugin_route_to_open_popup(
            root, local, [&](pulp::view::MouseEvent&) {})) {
        pulp::view::mac_geometry::set_ns_cursor_for_style(
            pulp::view::View::CursorStyle::default_);
        if (tracker)
            tracker->note_published(pulp::view::View::CursorStyle::default_);
        return;
    }
    // Same hover delivery the standalone host uses: hover state, then the JS
    // `pointermove` a scripted UI binds its cursor decision to. A bare
    // `simulate_hover` runs no JavaScript, so a hosted scripted editor only
    // revised its cursor once a button went down.
    pulp::view::deliver_hover_move(*root, local);
    const auto style = pulp::view::hover_cursor_at(*root, local);
    pulp::view::mac_geometry::set_ns_cursor_for_style(style);
    if (tracker) tracker->note_published(style);
  } catch (...) {
    // A cursor update must never take down the host process.
  }
}

// Re-resolve the cursor at the pointer position `tracker` remembers and publish
// it only when it changed. Driven from the editor's display link so a layout
// pass that slides a different widget under a STATIONARY pointer updates the
// cursor: AppKit re-asks on pointer motion only, so without this the stale
// cursor stays until the next move or click.
// An attached native child (a WKWebView, a hosted editor) is not in the Pulp
// View tree and picks its own cursor, but the editor's tracking area is not
// occluded by subviews, so -mouseMoved:/-cursorUpdate: still arrive over it.
// Publishing a Pulp-tree answer there sets the arrow on every button-less move
// and wipes the child's choice, which reads as "the cursor only changes after a
// mouse down": the drag path publishes the captured cursor instead, and no
// -mouseMoved: arrives mid-drag. Record ownership in `flag` so the display
// link's frame path can skip too, and report it.
bool pulp_plugin_note_native_child(NSView* view, NSEvent* event, BOOL* flag) {
  const bool owned = pulp::view::mac_geometry::native_child_owns_window_point(
      view, event.locationInWindow);
  if (flag) *flag = owned ? YES : NO;
  return owned;
}

void pulp_plugin_refresh_hover_cursor(pulp::view::View* root,
                                      pulp::view::HoverCursorTracker* tracker) {
  try {
    if (!root || !tracker) return;
    if (auto changed = tracker->poll(*root))
        pulp::view::mac_geometry::set_ns_cursor_for_style(*changed);
  } catch (...) {
    // A cursor update must never take down the host process.
  }
}

// Re-resolve the cursor while a right or middle button is held, and on its
// release. AppKit delivers no -mouseMoved: while any button is down, so without
// this the cursor stayed whatever it was when the button went down -- over the
// context menu that press just opened, the cursor of the view it was opened on.
// Cursor only: nothing is dispatched to the tree or to script, so a held
// non-primary button reaches the editor exactly as it did before.
void pulp_plugin_apply_held_button_cursor(NSView* view, NSEvent* event,
                                          pulp::view::View* root,
                                          pulp::view::Point local,
                                          pulp::view::HoverCursorTracker* tracker,
                                          BOOL* over_native_child) {
  try {
    if (!root || pulp_plugin_note_native_child(view, event, over_native_child)) return;
    if (tracker) tracker->set_pointer(local);
    const auto style = pulp_plugin_open_popup_at(root, local)
                           ? pulp::view::View::CursorStyle::default_
                           : pulp::view::hover_cursor_at(*root, local);
    pulp::view::mac_geometry::set_ns_cursor_for_style(style);
    if (tracker) tracker->note_published(style);
  } catch (...) {
    // A cursor update must never take down the host process.
  }
}

// Keeps `view` alive until the current event or frame is over. A handler may
// close the editor, which gives up the last reference to its view while the
// view's own method is still running.
static void pulp_keep_view_for_this_event(NSView* view) {
#if !__has_feature(objc_arc)
    [[view retain] autorelease];
#else
    (void)view;
#endif
}

// The editor view that is briefly handing first responder to the host's view in
// pulp_plugin_forward_key_to_host, or nil. That handoff is not the host taking
// the keyboard, so that view's resignFirstResponder must not end its focused
// widget's input or forget the responder to restore. Scoped to the one view and
// restored on exit, so a nested handoff never clears an outer one's marker.
static NSView* g_pulp_key_handoff_view = nil;

struct PulpForwardingHandoff {
    explicit PulpForwardingHandoff(NSView* view) : prior(g_pulp_key_handoff_view) {
        g_pulp_key_handoff_view = view;
    }
    ~PulpForwardingHandoff() {
        g_pulp_key_handoff_view = prior;
    }
    NSView* prior;
};

// Forward a key the plugin did NOT consume to the DAW host, so transport keys
// (Space = play/stop, R = record, …) keep working while a plugin editor is
// frontmost. The DAW embeds our editor as a SUBVIEW of its own container view
// in the SAME window, so we hand the key into the host's responder chain via
// that parent view: make the host view first responder, deliver the key, then
// take first responder back so the editor keeps receiving keys. (Forwarding to
// NSApp.mainWindow instead (a DIFFERENT window) does NOT work: Logic ignores
// it; the in-window superview is the correct target.) Returns true when the
// event was handed off.
// The editor root an editor view shows now, or nullptr once the editor behind
// it is gone. Read from the view each time: a DAW callback can destroy the
// editor (which clears rootView) while the NSView itself stays alive.
static pulp::view::View* pulp_live_root(NSView* view) {
    if (![view respondsToSelector:@selector(rootView)])
        return nullptr;
    return reinterpret_cast<pulp::view::View* (*)(id, SEL)>(objc_msgSend)(view,
                                                                          @selector(rootView));
}

static bool pulp_plugin_forward_key_to_host(NSView* self, NSEvent* event) {
    // Re-entrancy guard scoped to the IN-FLIGHT event (by timestamp), not a
    // blanket flag: delivering to the host can bounce the same event back through
    // our keyDown:, which we must not re-forward. But if [host_view keyDown:]
    // spins a nested event loop (host opens a modal in response to the key),
    // UNRELATED later keys must still flow; a blanket bool would drop them until
    // the loop unwinds. Comparing the event timestamp blocks only the same event.
    static NSTimeInterval s_forwarding_ts = -1.0;
    const NSTimeInterval ts = event.timestamp;
    if (ts == s_forwarding_ts)
        return false;
    const NSTimeInterval prev_ts = s_forwarding_ts;
    @try {
        NSView* host_view = self.superview;
        NSWindow* win = self.window;
        if (host_view == nil || win == nil)
            return false;
        // The DAW's handler may release the editor view; keep it alive until
        // this forward returns.
#if !__has_feature(objc_arc)
        [[self retain] autorelease];
#endif
        NSView* keep_alive = self;
        (void)keep_alive;
        s_forwarding_ts = ts;
        NSResponder* baseline = nil;
        {
            // From the handoff until the DAW has handled the key, a focus sync
            // for this view must not take the keyboard back.
            PulpScopedViewMarker forwarding(g_pulp_key_forwarding_view, self);
            {
                PulpForwardingHandoff handoff(self);
                [win makeFirstResponder:host_view];
            }
            // Whatever holds first responder now is the baseline: the host's
            // view, or still this view if the host's view refused it.
            baseline = win.firstResponder;
            [host_view keyDown:event];
        }
        // Take the keyboard back only if the host left it where the handoff put
        // it. A host that moved it to one of its own controls while handling the
        // key has taken the keyboard: end the editor's input as any host grab
        // does, and keep an open overlay from pulling it back.
        if (self.superview != nil && self.window != nil) {
            if (self.window.firstResponder == baseline) {
                if (baseline != self)
                    [self.window makeFirstResponder:self];
            } else if (self.window.firstResponder != self) {
                if (auto* root = pulp_live_root(self)) {
                    pulp_set_host_took_keyboard(self, root, true);
                    pulp_plugin_end_key_input(self, root);
                    // Focus-loss callbacks can tear down the C++ root while
                    // retaining this native view. Reacquire the live root
                    // before touching it after cleanup.
                    if (self.superview != nil && self.window != nil && pulp_live_root(self) == root)
                        root->request_repaint();
                } else {
                    pulp_set_host_took_keyboard(self, nullptr, false);
                }
                [self setNeedsDisplay:YES];
            }
        }
        s_forwarding_ts = prev_ts;
        return true;
    } @catch (...) {
        s_forwarding_ts = prev_ts;
        // Never let a forwarding attempt crash the host.
    }
    return false;
}

} // namespace

@implementation PulpPluginView {
    pulp::view::PluginScriptKeys _scriptKeys;
    pulp::view::ViewCapture _dragTarget;
    NSResponder* _priorResponder;   // identity-validated before use, never deref'd
    NSTrackingArea* _trackingArea;  // hover tracking for the i-beam over text fields
    // Last pointer position + last published cursor style, so the frame
    // path can re-publish when the content under a still pointer changes.
    pulp::view::HoverCursorTracker _hoverCursor;
    // Set on every pointer event an attached native child owns; the frame path
    // reads it rather than re-hit-testing a root-space point it cannot convert
    // back once a design viewport is in effect.
    BOOL _pointerOverNativeChild;
    // Holds raw AppKit drag motion between presented frames. Ordering rules and
    // the fail-safe live in the shared type, not here.
    pulp::view::HostDragCoalescer _dragCoalescer;
}

- (void)dealloc {
    // The editor owner's teardown runs first, while the view is still whole.
    void (^handler)(void) = _pulpWillDeallocHandler;
    _pulpWillDeallocHandler = nil;
    if (handler)
        handler();
#if !__has_feature(objc_arc)
    // Compiled without ARC: the view's own references go with it.
    [handler release];
    [_trackingArea release];
    self.onResize = nil;
    self.onWindowChange = nil;
    self.onNeedsDisplay = nil;
    self.pointTransform = nil;
    [super dealloc];
#endif
}

- (BOOL)isFlipped { return NO; }
// A press that lands while the editor's window is not key must still act on the
// control under it. AppKit withholds that press from any view answering NO here
// (NSView's default), so the first click after the user touched anything else
// in the DAW -- the track list, the transport, another plug-in -- only made the
// editor window key, and the retry somewhere else on the control worked. That
// reads as a control that responds on one part of it and not another. A DAW
// editor is an instrument surface, not a document window: the click is the
// interaction. The standalone PulpView keeps AppKit's default on purpose (see
// window_host_mac.mm), so this is scoped to the two plug-in host views.
- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    (void)event;
    return YES;
}
// Document shortcuts are offered through key equivalents without borrowing
// first responder. Native text/navigation interactions borrow it temporarily;
// unconsumed keyDown events still return to the DAW's responder chain.
- (BOOL)acceptsFirstResponder {
    // Borrow the keyboard only for text entry, an explicitly active bounded
    // navigation interaction, or an overlay that owns Escape. Mere
    // focusability never takes it from the DAW.
    return pulp_view_should_hold_keyboard(self, self.rootView);
}
- (void)syncKeyFocus {
    pulp_plugin_sync_key_focus(self, self.rootView, _priorResponder);
}
// The host moved the keyboard elsewhere (click on a host control, window
// switching) while a widget still held text-input focus: close that text
// input instead of silently re-claiming on the next event — the host's grab
// wins. Without this an open type-in left behind keeps acceptsFirstResponder
// true and steals the keyboard back, which reads as "the plugin killed
// Musical Typing again".
- (BOOL)resignFirstResponder {
    if (g_pulp_key_handoff_view == self)
        return [super resignFirstResponder];
    if (g_pulp_self_release_view != self)
        pulp_set_host_took_keyboard(self, self.rootView, true);
    _priorResponder = nil;  // the host chose a new responder; nothing to restore
    if (pulp_plugin_end_key_input(self, self.rootView)) [self setNeedsDisplay:YES];
    return [super resignFirstResponder];
}
// A modifier key went down or up with no other key: tell the focused view and
// any view a pointer press is captured by (Shift pressed mid-drag).
- (void)flagsChanged:(NSEvent*)event {
    if (self.rootView &&
        pulp::view::deliver_modifier_keys_changed(
            *self.rootView, pulp::view::mac_geometry::modifiers_from_ns_flags(event.modifierFlags)))
        [self setNeedsDisplay:YES];
    [super flagsChanged:event];
}
- (void)keyDown:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    if (!pulp_plugin_key_down(self, self.rootView, event, _scriptKeys) &&
        !_scriptKeys.dispatch(self.rootView, event)) {
        // No focused field consumed it — try to hand it to the DAW host
        // (transport keys), then fall back to the normal responder chain.
        if (!pulp_plugin_forward_key_to_host(self, event)) {
            [super keyDown:event];
            // The forward couldn't run (no host superview to hand off to — e.g.
            // an out-of-process view-service host). Don't hold the keyboard
            // hostage: with no field focused, resign first responder so the
            // window's normal responder chain / the host receive later keys,
            // instead of every key dead-ending at this editor.
            if (pulp_focus_under_root(self.rootView) == nullptr &&
                self.window.firstResponder == self)
                [self.window makeFirstResponder:nil];
        }
    }
    [self syncKeyFocus];  // commit/escape may have ended text input — release
}
// Cmd-chords (⌘A/⌘C/⌘V/⌘X/⌘Z) arrive here BEFORE keyDown:; route them to the
// focused editor so the host doesn't swallow them. See pulp_plugin_key_equivalent.
- (BOOL)performKeyEquivalent:(NSEvent*)event {
#if !__has_feature(objc_arc)
    [[self retain] autorelease]; // a shortcut may close the editor that owns this view
#endif
    if (pulp_plugin_key_equivalent(self, self.rootView, event)) {
        [self setNeedsDisplay:YES];
        return YES;
    }
    if (pulp_dialog_key_equivalent(self, self.rootView, event)) {
        [self keyDown:event];
        return YES;
    }
    // A focused text field must ALSO win plain printable keys the host otherwise
    // claims for transport — most importantly Space (play/stop), also Return, etc.
    // Like Cmd-chords, these arrive via performKeyEquivalent: BEFORE keyDown:, so a
    // host (REAPER/Logic/Live) grabs the spacebar and the typed space never reaches
    // the field. Route them through the same key path here and report handled so the
    // host never sees them. Gated on pulp_text_input_focused_under_root, so with no
    // text field focused the key falls through to the DAW for transport + Musical
    // Typing; the cmd/ctrl guard leaves real host shortcuts alone. (pulp: AU
    // hosted-view key routing — the "DAW eats the spacebar" fix.)
    const NSEventModifierFlags pulp_cmd_ctrl =
        NSEventModifierFlagCommand | NSEventModifierFlagControl;
    if ((event.modifierFlags & pulp_cmd_ctrl) == 0 &&
        pulp_text_input_focused_under_root(self.rootView) &&
        pulp_plugin_key_down(self, self.rootView, event, _scriptKeys)) {
        [self setNeedsDisplay:YES];
        return YES;
    }
    if (_scriptKeys.dispatch(self.rootView, event))
        return YES;
    return [super performKeyEquivalent:event];
}
// Resolve a window-space event into root-view coords, applying the inverse
// design-viewport transform when set so hit_test runs against design-space
// coords. Identity when pointTransform is nil.
- (pulp::view::Point)localPoint:(NSEvent*)event {
    auto pt = pulp_plugin_local_point(self, event);
    if (self.pointTransform) pt = self.pointTransform(pt);
    return pt;
}
// Hover tracking so the cursor becomes an i-beam over a text field. The
// tracking rect auto-follows the view bounds (NSTrackingInVisibleRect).
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) {
        [self removeTrackingArea:_trackingArea];
#if !__has_feature(objc_arc)
        [_trackingArea release];
#endif
        _trackingArea = nil;
    }
    _trackingArea = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:(NSTrackingMouseMoved | NSTrackingActiveInKeyWindow |
                      NSTrackingInVisibleRect | NSTrackingCursorUpdate |
                      NSTrackingMouseEnteredAndExited)
               owner:self
            userInfo:nil];
    [self addTrackingArea:_trackingArea];
}
- (void)mouseMoved:(NSEvent*)event {
    if (!self.rootView) return;
    if (pulp_plugin_note_native_child(self, event, &_pointerOverNativeChild)) return;
    pulp_plugin_apply_hover_cursor(self.rootView, [self localPoint:event], &_hoverCursor);
}
- (void)cursorUpdate:(NSEvent*)event {
    if (self.rootView
        && !pulp_plugin_note_native_child(self, event, &_pointerOverNativeChild))
        pulp_plugin_apply_hover_cursor(self.rootView, [self localPoint:event], &_hoverCursor);
    else [super cursorUpdate:event];
}
- (void)mouseExited:(NSEvent*)event {
    // Pointer is off the editor: stop re-resolving for it, and make the first
    // resolve after it returns publish unconditionally.
    _hoverCursor.clear_pointer();
    _pointerOverNativeChild = NO;
    [super mouseExited:event];
}
// Re-ask what the cursor should be under a pointer that has not moved. Called
// once per rendered frame by the editor's display link.
- (void)refreshHoverCursor {
    if (_pointerOverNativeChild) return;
    pulp_plugin_refresh_hover_cursor(self.rootView, &_hoverCursor);
}
- (void)mouseDown:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    if (!self.rootView) return;
    pulp_set_host_took_keyboard(self, self.rootView,
                                false); // a press in the editor is a new interaction
    pulp_plugin_mouse_down(self, self.rootView, event, [self localPoint:event], &_dragTarget);
    [self setNeedsDisplay:YES];
    [self syncKeyFocus];
}

- (void)setCoalescePointerInput:(BOOL)enabled {
    _dragCoalescer.set_frame_driver_running(
        enabled ? true : false, pulp_plugin_drag_deliverer(self.rootView, &_dragTarget));
}
- (void)flushCoalescedPointerInput {
    pulp_keep_view_for_this_event(self);
    _dragCoalescer.flush_frame(pulp_plugin_drag_deliverer(self.rootView, &_dragTarget));
}
- (void)discardCoalescedPointerInput {
    _dragCoalescer.discard();
}
- (BOOL)coalescingPointerInput {
    return _dragCoalescer.frame_driver_running() ? YES : NO;
}
- (void)mouseDragged:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    // Held motion only needs the display link's dispatch gate opened: the next
    // tick delivers it, and whatever it moves asks for its own (bounded)
    // repaint. Marking the whole view here re-rasterized the editor at the
    // pointer's event rate, on top of the frame that drew the drag.
    if (pulp_plugin_mouse_drag(self.rootView, event, [self localPoint:event], &_dragTarget,
                               &_dragCoalescer) &&
        self.onNeedsDisplay)
        self.onNeedsDisplay();
}
- (void)mouseUp:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    pulp_plugin_mouse_up(self.rootView, event, [self localPoint:event], &_dragTarget,
                         &_dragCoalescer);
    [self setNeedsDisplay:YES];
    [self syncKeyFocus];  // a tap may have entered (or left) type-in
}
// A plugin editor previously had no right-button path at all: mouseDown: hardcodes
// MouseButton::left, and there was no rightMouseDown:, so a right-click inside a
// DAW reached no view. TextEditor's own context menu and every JS onContextMenu
// handler were dead in-host while working in the standalone.
- (void)rightMouseDown:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    @try {
        try {
            if (!self.rootView) {
                [super rightMouseDown:event];
                return;
            }
            const auto result = pulp_plugin_context_press(self.rootView, [self localPoint:event]);
            if (result.handled || result.overlay_dismissed)
                [self setNeedsDisplay:YES];
            if (!result.handled)
                [super rightMouseDown:event]; // let the host show its own menu
        } catch (const std::exception& e) {
            std::cerr << "PulpPluginView rightMouseDown error: " << e.what() << "\n";
        } catch (...) {
            std::cerr << "PulpPluginView rightMouseDown error: unknown exception\n";
        }
    } @catch (NSException* exception) {
        std::cerr << "PulpPluginView rightMouseDown NSException: " << [[exception name] UTF8String]
                  << "\n";
    }
}
- (void)rightMouseDragged:(NSEvent*)event {
    pulp_plugin_apply_held_button_cursor(self, event, self.rootView, [self localPoint:event],
                                         &_hoverCursor, &_pointerOverNativeChild);
    [super rightMouseDragged:event];
}
- (void)rightMouseUp:(NSEvent*)event {
    pulp_plugin_apply_held_button_cursor(self, event, self.rootView, [self localPoint:event],
                                         &_hoverCursor, &_pointerOverNativeChild);
    [super rightMouseUp:event];
}
- (void)otherMouseDragged:(NSEvent*)event {
    pulp_plugin_apply_held_button_cursor(self, event, self.rootView, [self localPoint:event],
                                         &_hoverCursor, &_pointerOverNativeChild);
    [super otherMouseDragged:event];
}
- (void)otherMouseUp:(NSEvent*)event {
    pulp_plugin_apply_held_button_cursor(self, event, self.rootView, [self localPoint:event],
                                         &_hoverCursor, &_pointerOverNativeChild);
    [super otherMouseUp:event];
}
- (void)scrollWheel:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    if (!self.rootView) return;
    pulp_plugin_wheel(self.rootView, [self localPoint:event], event);
    [self setNeedsDisplay:YES];
}
- (BOOL)isAccessibilityElement { return YES; }
- (NSAccessibilityRole)accessibilityRole { return NSAccessibilityGroupRole; }
- (NSString*)accessibilityLabel { return @"Plugin UI"; }

- (NSArray*)accessibilityChildren {
    NSMutableArray* children = [NSMutableArray array];
    if (self.rootView) {
        [self collectAccessibleChildren:self.rootView into:children];
    }
    // Merge any TextAccessibilityNodes registered through the
    // cross-platform text-a11y scaffold. The Pulp-View-role tree above
    // and the text registry are independent surfaces; without this
    // merge the registry would be a private map and VoiceOver would
    // never discover painted text registered via
    // register_text_accessibility_node().
    NSArray* text_elements = pulp::view::pulp_text_accessibility_all_elements_macos();
    for (NSAccessibilityElement* el in text_elements) {
        [el setAccessibilityParent:self];
        [children addObject:el];
    }
    return children;
}

- (void)collectAccessibleChildren:(pulp::view::View*)view into:(NSMutableArray*)array {
    if (!view || !view->visible()) return;
    if (pulp::view::is_accessibility_element(*view)) {
        PulpAccessibilityElement* elem = [PulpAccessibilityElement new];
        [elem captureView:view host:self];
        [elem setAccessibilityParent:self];
        [array addObject:elem];
    }
    for (size_t i = 0; i < view->child_count(); ++i) {
        [self collectAccessibleChildren:view->child_at(i) into:array];
    }
}

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) _backgroundRGB = pulp::view::kEditorHostClearRgb;
    return self;
}

- (void)drawRect:(NSRect)dirtyRect {
    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    NSRect bounds = self.bounds;
    const float bw = static_cast<float>(bounds.size.width);
    const float bh = static_cast<float>(bounds.size.height);

    pulp::canvas::CoreGraphicsCanvas canvas(ctx, bw, bh);

    // Clear at host bounds with the editor's own background: it is the whole
    // frame until the document mounts, and the letterbox bars after.
    canvas.set_fill_color(pulp::canvas::Color::hex(self.backgroundRGB));
    canvas.fill_rect(0, 0, bw, bh);

    if (!self.rootView) return;

    // An exception escaping drawRect: is FATAL to the entire hosting process:
    // AppKit's _crashOnException kills it, and in a DAW's shared AU sandbox
    // (Logic's AUHostingService) that takes down EVERY plugin in the process —
    // observed live as "adjusting one plugin kills the instrument's audio until
    // it is reopened". Painting one bad frame is always preferable; catch, log
    // once, and keep the process alive.
    @try {
        // Design viewport: pin root at design size, apply translate+scale
        // before paint_all so content renders proportionally. Otherwise lay
        // out at host bounds. Mirrors WindowHost paint_scene.
        float sx, sy, tx, ty;
        const bool has_viewport = self.designW > 0.0f && self.designH > 0.0f &&
            pulp::view::WindowHost::compute_design_viewport_transform(
                bw, bh, self.designW, self.designH, sx, sy, tx, ty);

        if (has_viewport) {
            self.rootView->set_bounds({0, 0, self.designW, self.designH});
            // Every repaint lands here (a meter tick, a knob drag): lay out
            // only when geometry actually changed, as the GPU host does.
            self.rootView->layout_children_if_needed();
            const int saved = canvas.save_count();
            canvas.save();
            canvas.translate(tx, ty);
            canvas.scale(sx, sy);
            self.rootView->paint_all(canvas);
            // paint_overlays MUST run inside the design transform — overlays
            // (ComboBox dropdowns, inspector layer) draw in ROOT coordinates,
            // and mouse input inverse-maps window→root via pointTransform
            // before hit_test. Painting them outside the transform would put
            // them at root coords in window space → visually misaligned and
            // non-clickable at any host size that isn't exactly design size.
            // Matches the standalone host.
            pulp::view::View::paint_overlays(canvas, self.rootView);
            canvas.restore_to_count(saved);
        } else {
            self.rootView->set_bounds({0, 0, bw, bh});
            self.rootView->layout_children_if_needed();
            self.rootView->paint_all(canvas);
            pulp::view::View::paint_overlays(canvas, self.rootView);
        }
    } @catch (NSException* e) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            pulp::runtime::log_error(
                "[plugin-view] exception during editor paint (suppressed to keep "
                "the host process alive): {} — {}",
                e.name.UTF8String ? e.name.UTF8String : "?",
                e.reason.UTF8String ? e.reason.UTF8String : "?");
        }
    }
}

// Every dirty signal in this file goes through -setNeedsDisplay: — the event
// handlers, the host's repaint()/set_size(), and AppKit's own invalidations.
// Tapping it here is what lets the display-link callback gate on an atomic
// instead of dispatching a tree walk to the main thread every vsync.
- (void)setNeedsDisplay:(BOOL)flag {
    [super setNeedsDisplay:flag];
    if (flag && self.onNeedsDisplay) self.onNeedsDisplay();
}

// A bounded repaint (a meter's own rect) arrives here instead; it must open
// the same gate.
- (void)setNeedsDisplayInRect:(NSRect)rect {
    [super setNeedsDisplayInRect:rect];
    if (self.onNeedsDisplay)
        self.onNeedsDisplay();
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    if (self.onWindowChange) self.onWindowChange();
    if (self.window) {
        // Accept dragged files/text so the editor's drop targets work when hosted
        // in a DAW (the NSDraggingDestination behavior lives in
        // plugin_view_host_mac_drag.mm).
        pulp::view::mac_host::register_hosted_drag_types(self);
        // The hover tracking area installed in -updateTrackingAreas carries
        // NSTrackingMouseMoved, but a tracking area only fans -mouseMoved: out to
        // its owner when the window itself accepts mouse-moved events, and NSWindow
        // defaults that flag to NO. This window is owned by the host (a DAW, or an
        // embedding plug-in framework), not by Pulp, so nothing sets the flag for us and
        // -mouseMoved: never arrives — CSS :hover / on_hover_enter / on_hover_leave
        // stay dead in a hosted editor even though the same tree hovers correctly in
        // the standalone window. Opt the host window into mouse-moved delivery so the
        // shared -mouseMoved: -> simulate_hover path reaches the view tree, matching
        // what the standalone window host does (window_host_mac.mm).
        self.window.acceptsMouseMovedEvents = YES;
    }
    [self setNeedsDisplay:YES];
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    if (self.onResize) {
        self.onResize(static_cast<uint32_t>(newSize.width),
                      static_cast<uint32_t>(newSize.height));
    }
}

@end

// Child-view attach/detach/reposition reuse the shared mac_geometry helpers
// (window_host_mac_geometry.mm) so the coordinate-flip math lives in exactly
// one place — see window_host_mac_internal.hpp (included above). The plugin-host
// overrides below forward to them directly.

// Native-child clip masking reuses the shared mac_geometry helper
// (clip_child_view_in_host, window_host_mac_geometry.mm) so the coordinate-flip
// math lives in exactly one place — see window_host_mac_internal.hpp (included
// above). The two plugin-host overrides below forward to it directly.

// ── MacPluginViewHost ────────────────────────────────────────────────────────

namespace pulp::view {

// Both plugin hosts drive frames through the shared frame-pump contract
// (host_frame_pump.hpp): begin_host_frame() measures the dt from the display
// link's own presentation timestamp, pumps the activity probes, and reports
// whether the frame composites; advance_host_frame() then advances the
// FrameClock, the widget animations, and the CSS timelines by that ONE dt.

class MacPluginViewHost : public PluginViewHost {
public:
    MacPluginViewHost(View& root, Size size,
                      std::uint32_t background_rgb = kEditorHostClearRgb)
        : root_(root), size_(size) {
        @autoreleasepool {
            pulp_mac_plugin_text_input_client_category_anchor();
            // Parity with the GPU plugin host: the CPU editor path owns a
            // FrameClock too, so FrameClock subscribers (and anything reading
            // frame_clock()->time(), e.g. shader time) actually advance.
            root_.set_frame_clock(&frame_clock_);
            NSRect frame = NSMakeRect(0, 0, size.width, size.height);
            view_ = [[PulpPluginView alloc] initWithFrame:frame];
            view_.backgroundRGB = background_rgb;
            view_.rootView = &root_;
            view_.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            view_.onResize = ^(uint32_t w, uint32_t h) {
                this->on_native_frame_changed(w, h);
            };
            // Start/stop the CPU frame driver as the view enters/leaves a
            // window (cleared in the destructor before `this` is freed).
            view_.onWindowChange = ^{ this->update_render_link(); };
            // Mirror every dirty signal into the link-thread-readable flag that
            // re-opens the vsync gate. Captures the shared state, NOT `this`, so
            // a late AppKit invalidation after teardown cannot touch freed memory.
            auto state = link_state_;
            view_.onNeedsDisplay = ^{
                state->needs_repaint.store(true, std::memory_order_relaxed);
            };
        }
    }

    ~MacPluginViewHost() override {
        // Stop the frame driver before anything it captures is freed. The
        // shared token is flipped first so any block already in flight on the
        // main queue (or a reentrant one) bails out before touching `this`.
        link_state_->alive.store(false, std::memory_order_release);
        // Drop held motion rather than delivering it: the drag target may
        // already be unmounted, and a teardown is not a frame.
        [view_ discardCoalescedPointerInput];
        stop_render_link();
        root_.set_frame_clock(nullptr);
        root_.set_plugin_view_host(nullptr);
        // CRITICAL: clear pointTransform BEFORE the host C++ object is freed.
        // The block captures `this` by raw pointer. If the DAW retains the
        // NSView after host disposal (it routinely does — `attach_to_parent`
        // hands the view to the DAW's view hierarchy), a later mouseDown:
        // would invoke the block on freed memory → host crash. Mirrors the
        // #2502 deferred-click teardown pattern.
        @autoreleasepool {
            view_.rootView = nullptr;
            view_.pointTransform = nil;
            view_.onResize = nil;
            view_.onWindowChange = nil;
            view_.onNeedsDisplay = nil;
        }
        detach();
#if !__has_feature(objc_arc)
        // The constructor's alloc is this host's reference; without the
        // release the view outlives the editor.
        [view_ release];
#endif
        view_ = nil;
    }

    NativeViewHandle native_handle() override {
        return (__bridge void*)view_;
    }

    void attach_to_parent(NativeViewHandle parent) override {
        @autoreleasepool {
            NSView* parent_view = (__bridge NSView*)parent;
            if (parent_view && view_) {
                [parent_view addSubview:view_];
                [view_ setNeedsDisplay:YES];
                // That whole-view mark is the first frame's full repaint, so
                // the next bounded request can stay bounded.
                damage_.clear();
            }
        }
    }

    bool is_attached() const noexcept override {
        // Truthful native check: the view is parented iff it sits in a view
        // hierarchy. `attach_to_parent` only ever adds `view_` to the supplied
        // parent, so a non-nil superview means the attach took.
        return view_ != nil && view_.superview != nil;
    }

    void detach() override {
        @autoreleasepool {
            if (view_) {
                [view_ removeFromSuperview];
            }
        }
        // Removed from its window → no more frames needed. (viewDidMoveToWindow
        // also fires onWindowChange, but stop explicitly so a host that detaches
        // without a window transition still releases the link.)
        stop_render_link();
    }

    void repaint() override {
        // A plain repaint() carries no damage of its own: it is whole-view.
        if (!damage_.is_full() && !damage_.has_bounds())
            damage_.mark_full();
        if (in_idle_half_ || render_link_.is_open()) {
            // While the display link runs, a request waits for its paint half
            // as damage. Marking the view now would let AppKit's own display
            // pass, which runs before the main queue drains again, draw it
            // ahead of a host resize queued meanwhile (the idle work, the
            // document mount above all); and it would re-rasterize at the end
            // of every run-loop turn that carries a request, so a 120 Hz
            // automation stream or pointer drag redrew at the event rate. A
            // bounded request (a knob following automation) stays bounded.
            link_state_->needs_repaint.store(true, std::memory_order_relaxed);
            return;
        }
        invalidate_pending_damage();
    }

    // The content-first frame goes to AppKit now rather than at the next tick:
    // this is the host asking to see the mounted document, so it must not wait
    // a vsync behind the deferral above.
    bool present_first_frame() override {
        damage_.mark_full();
        invalidate_pending_damage();
        return false;
    }

    // Hand the pending damage to AppKit. A bounded request
    // (View::request_repaint(Rect) -> mark_dirty_region) invalidates only its
    // rect, so AppKit re-rasterizes that region of the backing store instead of
    // the whole editor. Several requests in one frame union into one rect,
    // which is also what AppKit does with several -setNeedsDisplayInRect:
    // calls on a layer-backed view. AppKit keeps the region until it draws, so
    // the damage is taken here.
    void invalidate_pending_damage() {
        const auto damage = damage_.take();
        if (!damage.is_full() && !damage.has_bounds())
            return; // nothing pending
        @autoreleasepool {
            if (damage.is_bounded())
                [view_ setNeedsDisplayInRect:view_rect_for_root_rect(damage.bounds())];
            else
                [view_ setNeedsDisplay:YES];
        }
    }

    // Root-space rect -> this NSView's (unflipped) coordinates, through the
    // same design-viewport transform drawRect: paints with, outset by a pixel
    // so antialiased edges are re-cleared.
    NSRect view_rect_for_root_rect(const Rect& r) const {
        const NSRect b = view_.bounds;
        const float bw = static_cast<float>(b.size.width);
        const float bh = static_cast<float>(b.size.height);
        float sx = 1.0f, sy = 1.0f, tx = 0.0f, ty = 0.0f;
        if (view_.designW > 0.0f && view_.designH > 0.0f &&
            !WindowHost::compute_design_viewport_transform(bw, bh, view_.designW, view_.designH, sx,
                                                           sy, tx, ty)) {
            return b;
        }
        const CGFloat x = r.x * sx + tx - 1.0;
        const CGFloat top = r.y * sy + ty - 1.0;
        const CGFloat w = r.width * sx + 2.0;
        const CGFloat h = r.height * sy + 2.0;
        return NSIntegralRect(NSMakeRect(x, bh - (top + h), w, h));
    }

    // The CPU host repaints only on input (setNeedsDisplay) by default, which
    // strands live content (a spectrum that animates, values that track host
    // automation, a blinking caret, a widget hover fade) and the idle callback
    // that drains the store's automation listeners. So while the editor is in a
    // window, run a CVDisplayLink that — for each vsync worth dispatching — runs
    // the idle callback if there is one, advances the FrameClock / widget / CSS
    // animations, and marks the CPU view dirty while any view needs continuous
    // frames. "Worth dispatching" is decided on the LINK THREAD from three
    // atomics (dirty / animating / scripted), so a static native editor inside a
    // DAW does zero main-thread work per vsync. Lifecycle-tied + reentrancy-safe
    // to match MacGpuPluginViewHost.
    void set_idle_callback(std::function<void()> callback) override {
        idle_cb_ = std::move(callback);
        // A scripted editor's idle pump (rAF / timers / async results) must run
        // every vsync regardless of native dirtiness, so it holds the gate open.
        link_state_->has_idle_callback.store(static_cast<bool>(idle_cb_),
                                             std::memory_order_release);
        // The window-change hook starts the link on attach; if the view is
        // already in a window (e.g. AU returned it then the DAW attached it
        // before this call), reconcile now.
        update_render_link();
    }

    // Start iff in a window; stop otherwise. Idempotent. See
    // plugin_view_wants_render_link() for why an idle callback is NOT required.
    void update_render_link() {
        if (pulp::view::mac_frame_timing::plugin_view_wants_render_link(
                view_ != nil, view_ != nil && view_.window != nil))
            start_render_link();
        else
            stop_render_link();
    }
    void start_render_link() {
        if (!render_link_.open(&render_link_callback, this)) return;
        // A frame driver is now running, so drag motion may be HELD until the
        // next presented frame. The opt-in belongs to "a driver is running",
        // not to this function — see the flush in render_link_callback, which
        // is the only thing that releases it.
        [view_ setCoalescePointerInput:YES];
        // Arm coalescing before the display link can deliver its first tick.
        // Resuming first creates a race where that callback sees coalescing
        // disabled and dispatches the initial drag burst one event at a time.
        render_link_.resume();
        if (const float nominal = render_link_.nominal_dt(); nominal > 0.0f) {
            frame_pump_.set_nominal_dt(nominal);
        }
        // The editor was not being pumped while the link was stopped; the next
        // frame is a resume, not a multi-second frame.
        frame_pump_.suspend();
    }
    void stop_render_link() {
        // Clear the opt-in (which flushes) BEFORE the link stops, so held
        // motion is delivered by something that is still running and a later
        // sample takes the immediate fail-safe path instead of joining a batch
        // nobody is left to release.
        [view_ setCoalescePointerInput:NO];
        frame_pump_.suspend();
        render_link_.stop();   // Stop is synchronous: no callback after this
    }

    static CVReturn render_link_callback(CVDisplayLinkRef, const CVTimeStamp*,
                                         const CVTimeStamp* output_time, CVOptionFlags,
                                         CVOptionFlags*, void* ctx) {
        auto* self = static_cast<MacPluginViewHost*>(ctx);
        // The link's own presentation timestamp — captured on the link thread,
        // consumed on main. See mac_frame_timing::display_link_seconds.
        const double frame_time =
            pulp::view::mac_frame_timing::display_link_seconds(output_time);
        // Capture the shared liveness/queue token: it outlives `self`, so the
        // dispatched block never touches a freed host.
        auto state = self->link_state_;
        if (!state->alive.load(std::memory_order_acquire)) return kCVReturnSuccess;

        // Gate on the LINK THREAD — parity with the GPU hosts, and the whole
        // reason a native (unscripted) editor can now run a link at all. The
        // link keeps firing at the display's refresh rate even when the editor
        // is completely static; without this, every one of those vsyncs would
        // dispatch_async to the main thread of someone's DAW and walk the entire
        // view tree (needs_continuous_frames) 60-120x/sec to conclude nothing
        // changed. A skipped vsync is a vsync the pump never measured, so
        // should_dispatch_host_frame records it and the next real frame resumes
        // at one nominal frame instead of measuring the whole idle gap.
        if (!pulp::view::should_dispatch_host_frame(
                self->frame_pump_,
                state->needs_repaint.load(std::memory_order_relaxed),
                state->continuous.load(std::memory_order_relaxed),
                state->has_idle_callback.load(std::memory_order_acquire)))
            return kCVReturnSuccess;

        bool expected = false;
        if (!state->queued.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel, std::memory_order_relaxed))
            return kCVReturnSuccess;  // a tick is already queued this vsync
        dispatch_async(dispatch_get_main_queue(), ^{
            @autoreleasepool {
                if (!state->alive.load(std::memory_order_acquire)) {
                    state->queued.store(false, std::memory_order_release);
                    return;
                }
                // Release drag motion held since the last frame, BEFORE the
                // idle pump and before the frame decision below.
                //
                // Before the idle pump: a JS rAF callback that reads pointer
                // state must see THIS frame's position, not the previous one.
                //
                // Before the frame decision: a frame that decides not to paint
                // must still release input, or latency grows without bound
                // while the editor is visually idle.
                //
                // DETECTION. Reaching this block means a frame driver is
                // running, so the view must be holding motion. If it is not,
                // coalescing has silently degraded to per-event dispatch — the
                // fail-safe restores the OLD behaviour, so there is no crash,
                // no red test and no log, and the only symptom is the old frame
                // rate. That is how the standalone host lost it once; state the
                // invariant out loud instead of rediscovering it.
                if (self->view_ && ![self->view_ coalescingPointerInput]) {
                    static std::once_flag warned_no_coalescing;
                    std::call_once(warned_no_coalescing, [] {
                        std::fprintf(stderr, "[plugin-view-host] pointer coalescing is OFF "
                                             "while a frame driver is running — drag motion "
                                             "will dispatch per event.\n");
                    });
                }
                [self->view_ flushCoalescedPointerInput];
                // The motion may have closed the editor, which frees `self`.
                if (!state->alive.load(std::memory_order_acquire))
                    return;
                // Copy the idle callback locally so running it can't free the
                // std::function out from under its own call; then drain
                // host-automation listeners to the UI (bind_parameter widgets
                // repaint themselves via request_repaint on change).
                std::function<void()> idle = self->idle_cb_;
                self->in_idle_half_ = true;
                if (idle) idle();
                // Idle work (store pump / scripted poll) can reentrantly close
                // the editor → ~host sets alive=false and frees `self`. Re-check
                // before touching ANY self member; the queue flag lives on the
                // shared state, so leaving it set after teardown is harmless
                // (the link is already stopped, no further callbacks fire).
                if (!state->alive.load(std::memory_order_acquire)) return;
                self->in_idle_half_ = false;
                // Paint in a later main-queue turn than the idle work, so host
                // geometry queued behind it lands first (see the GPU host's
                // display_link_callback). `queued` stays set across the hop.
                // Repaints the idle work asked for were held back (repaint()),
                // so AppKit's own display pass cannot draw them in between.
                dispatch_async(dispatch_get_main_queue(), ^{
                    @autoreleasepool {
                        if (!state->alive.load(std::memory_order_acquire)) {
                            state->queued.store(false, std::memory_order_release);
                            return;
                        }
                        self->paint_tick(frame_time);
                    }
                });
            }
        });
        return kCVReturnSuccess;
    }

    // The paint half of a render-link tick, one main-queue turn after its idle
    // half. Releases the link's `queued` flag on every path.
    void paint_tick(double frame_time) {
        auto& link = *link_state_;
        // Frame-tick focus reconciliation — the event-independent cadence.
        // syncKeyFocus is only called on discrete key/mouse events, so a
        // focus slot that clears WITHOUT a following event (a failed/rejected
        // generation, a programmatic blur) would leave the editor NSView
        // first responder, swallowing the DAW's Musical Typing letter keys
        // until close/reopen. Running it every tick hands the keyboard back
        // on the next vsync. Cheap + idempotent: syncKeyFocus only touches
        // first responder on a transition (makeFirstResponder:nil when no
        // pulp text field is focused and we still hold it; makeFirstResponder:
        // self when one is focused and we don't), guarded so a steady state
        // is a no-op. Runs after idle() so a focus change the JS pump made
        // this frame is reflected immediately.
        if (view_) [view_ syncKeyFocus];
        // Consume the dirty flag AFTER the idle callback, so a repaint it
        // requested lands in THIS frame; anything that dirties the view
        // later (during the advance below) re-arms it for the next one.
        const bool dirty =
            link.needs_repaint.exchange(false, std::memory_order_relaxed);
        const auto tick = pulp::view::begin_host_frame(
            &root_, frame_clock_, frame_pump_, frame_time,
            dirty);
        // begin_host_frame() runs the FrameClock activity channel
        // (clock.pump_activity) BEFORE `dirty` could reflect it. An
        // activity probe can call request_repaint() from there — the Forge
        // generation chrome rides that channel to drain build progress into
        // the tree (its poll() is the one driver that provably ticks in an
        // embedded editor). That dirty was sampled too late for `tick`, so
        // fold it in here or the frame it dirtied would wait a whole vsync.
        const bool dirtied_during_tick =
            link.needs_repaint.exchange(false, std::memory_order_relaxed);
        // Publish the tree's liveness for the next vsync's gate.
        link.continuous.store(tick.continuous, std::memory_order_relaxed);
        if (tick.should_render || dirtied_during_tick) {
            if (tick.should_render)
                pulp::view::advance_host_frame(&root_, frame_clock_, tick.dt);
            // The frame that moved content under a stationary pointer is
            // the only chance to update the cursor: AppKit re-asks on
            // pointer motion, never because the content moved.
            [view_ refreshHoverCursor];
            if (view_) {
                // An ANIMATING tree re-arms the dirty flag so the gate stays
                // open for the settling frame after the last animation one.
                // A dirty-ONLY frame must NOT re-mark here — that would feed
                // needs_repaint through -setNeedsDisplay: forever (an ungated
                // link with extra steps). Nor may a frame that ticked only for
                // a live clock subscriber: a bound meter in silence would
                // repaint the whole editor every vsync. A subscriber whose
                // content moved already marked the view while it advanced.
                if (tick.animating)
                    [view_ setNeedsDisplay:YES];
                // The requests this frame collected (repaint() defers them
                // while the link runs). Marking the view re-arms the gate
                // through -setNeedsDisplay:; this frame draws them, so the
                // next vsync must not be dispatched for them again.
                {
                    const bool armed = link.needs_repaint.load(std::memory_order_relaxed);
                    invalidate_pending_damage();
                    link.needs_repaint.store(armed, std::memory_order_relaxed);
                }
                // DRIVE the paint from the display-link tick — the CPU
                // analogue of the GPU host presenting from render_frame().
                // AppKit only services a pending -setNeedsDisplay: on its
                // OWN display pass, and Logic's OUT-OF-PROCESS AU host
                // (AUHostingServiceXPC) does not reliably run that pass for a
                // remote-hosted view: after the first paint, every later
                // request_repaint() marks the view dirty but it is never
                // drawn — progress freezes mid-generation, knob drags don't
                // move, and the tree only shows its real state on close +
                // reopen (a fresh view gets one initial paint). displayIfNeeded
                // flushes any pending needs-display region NOW, on the pump's
                // cadence, closing that gap. In-process hosts (REAPER,
                // standalone) are unaffected: the region was already going to
                // paint; this just paints it a few ms earlier on the same
                // frame. Safe when the view is windowless (AppKit no-ops) and
                // guarded by the alive checks above.
                [view_ displayIfNeeded];
            }
        }
        link.queued.store(false, std::memory_order_release);
    }

    void set_size(uint32_t width, uint32_t height) override {
        size_ = {width, height};
        @autoreleasepool {
            [view_ setFrameSize:NSMakeSize(width, height)];
            [view_ setNeedsDisplay:YES];
            damage_.clear(); // covered by the whole-view mark above
        }
    }

    Size get_size() const override {
        return size_;
    }

    void set_resize_callback(std::function<void(uint32_t, uint32_t)> cb) override {
        resize_cb_ = std::move(cb);
    }

    bool attach_native_child_view(NativeViewHandle child_view,
                                  float x,
                                  float y,
                                  float width,
                                  float height) override {
        return mac_geometry::attach_child_view_to_host(view_, child_view, x, y,
                                                       width, height);
    }

    bool set_native_child_view_bounds(NativeViewHandle child_view,
                                      float x,
                                      float y,
                                      float width,
                                      float height) override {
        return mac_geometry::set_child_view_bounds_in_host(view_, child_view, x, y,
                                                           width, height);
    }

    void detach_native_child_view(NativeViewHandle child_view) override {
        mac_geometry::detach_child_view_from_host(view_, child_view);
    }

    bool set_native_child_view_clip(NativeViewHandle child_view,
                                    bool has_clip,
                                    float x,
                                    float y,
                                    float width,
                                    float height) override {
        return mac_geometry::clip_child_view_in_host(view_, child_view, has_clip,
                                                     x, y, width, height);
    }

    void set_fixed_aspect_ratio(float ratio) override {
        // Plugin hosts don't own the OS window — DAW enforces the aspect
        // via the per-format resize-hint path. Stored for API parity.
        fixed_aspect_ratio_ = ratio;
    }

    void set_design_viewport(float design_w, float design_h) override {
        design_viewport_w_ = design_w;
        design_viewport_h_ = design_h;
        @autoreleasepool {
            view_.designW = design_w;
            view_.designH = design_h;
            view_.designTopAlign = design_top_align_;
            if (design_w > 0.0f && design_h > 0.0f) {
                __block MacPluginViewHost* host = this;
                view_.pointTransform = ^pulp::view::Point(pulp::view::Point pt) {
                    return host->window_to_root_point(pt);
                };
            } else {
                view_.pointTransform = nil;
            }
            [view_ setNeedsDisplay:YES];
        }
    }

    Point window_to_root_point(Point pt) const override {
        // One shared inverse (WAH-10). This was byte-identical in the two
        // macOS plug-in hosts, the iOS host and the Windows host; four copies
        // of an inverse letterbox transform is four chances to drift from the
        // paint-side transform, and that drift shows up as clicks landing on
        // the wrong control rather than as an obvious coordinate bug.
        return WindowHost::design_viewport_window_to_root(
            pt, static_cast<float>(size_.width), static_cast<float>(size_.height),
            design_viewport_w_, design_viewport_h_, design_top_align_);
    }

    // Forward design->host transform for embedded native children. The CPU
    // NSView paint centers the design surface (no top-align setter), so this
    // matches the paint transform exactly.
    bool design_viewport_transform(float& sx, float& sy,
                                   float& tx, float& ty) const override {
        if (design_viewport_w_ <= 0.0f || design_viewport_h_ <= 0.0f)
            return false;
        return WindowHost::compute_design_viewport_transform(
            static_cast<float>(size_.width), static_cast<float>(size_.height),
            design_viewport_w_, design_viewport_h_, sx, sy, tx, ty,
            design_top_align_);
    }

    void on_native_frame_changed(uint32_t w, uint32_t h) {
        if (w == size_.width && h == size_.height) return;
        if (w == 0 || h == 0) return;
        set_size(w, h);
        if (resize_cb_) resize_cb_(w, h);
    }

private:
    View& root_;
    FrameClock frame_clock_;
    HostFramePump frame_pump_;
    Size size_;
    PulpPluginView* view_ = nil;
    std::function<void(uint32_t, uint32_t)> resize_cb_;
    // Continuous-frame driver for the CPU (non-GPU) editor path.
    std::function<void()> idle_cb_;
    pulp::view::mac_frame_timing::MacDisplayLinkDriver render_link_;
    // Shared liveness + per-vsync queue flag. Lives in a shared_ptr so the
    // CVDisplayLink callback's main-queue block can outlive the host without
    // touching freed memory.
    struct FrameLink {
        std::atomic<bool> alive{true};
        std::atomic<bool> queued{false};
        // The three inputs to the link-thread vsync gate (should_dispatch_host_frame).
        // They live here rather than on the host so the link callback and the
        // -setNeedsDisplay: hook can read/write them without a host pointer.
        //   needs_repaint — host dirty flag; set by -setNeedsDisplay: (input,
        //                   request_repaint, resize), consumed by the frame.
        //                   Starts true: the first mount frame must run.
        //   continuous    — did the last dispatched frame report an animating tree?
        //   has_idle_callback — a scripted editor's pump must run every vsync.
        std::atomic<bool> needs_repaint{true};
        std::atomic<bool> continuous{false};
        std::atomic<bool> has_idle_callback{false};
    };
    std::shared_ptr<FrameLink> link_state_ = std::make_shared<FrameLink>();
    // True while the render link runs the idle callback; a repaint() requested
    // then is held as damage for that tick's paint half.
    bool in_idle_half_ = false;

    // Design viewport: when (>0, >0) root paints at design size and the
    // canvas applies translate+scale to fit the host bounds. Mouse coords
    // are inverse-mapped via window_to_root_point().
    float design_viewport_w_ = 0.0f;
    float design_viewport_h_ = 0.0f;
    float fixed_aspect_ratio_ = 0.0f;
    // CPU-host fallback stays vertically CENTERED (no setter override). The
    // member exists only so window_to_root_point's shared call compiles; the
    // CPU NSView paint also centers, so paint + input stay consistent.
    bool design_top_align_ = false;
};

} // namespace pulp::view (close for ObjC declarations)

// ── MacGpuPluginViewHost (Dawn/Skia Graphite) ────────────────────────────────

#if PULP_VIEW_MAC_GPU_HOST

// Interface in plugin_view_host_mac_view.h, beside PulpPluginView.
// Metal drops its last reference to a presented drawable from the command
// buffer's scheduled handler, on a dispatch worker thread, and the drawable's
// release touches its layer there. That opens an implicit Core Animation
// transaction on a thread with no run loop: it is never committed, and it
// keeps the layer, and the surfaces of its drawables, alive until the worker
// exits, which a busy process may never let happen. Every closed editor left
// one such layer behind. The drawable's presented handler runs on that same
// worker after the release, so it commits the transaction there.
//
// The handler must not flush on the main thread. Metal can run the handler
// there, and flushing there can crash the host during a resize. The main run
// loop commits that thread's transaction itself; worker threads have no run
// loop to commit for them.
namespace {

id<CAMetalDrawable> next_drawable_committing_on_present(id self, SEL cmd) {
    objc_super super_layer{self, [CAMetalLayer class]};
    id<CAMetalDrawable> drawable =
        reinterpret_cast<id (*)(objc_super*, SEL)>(objc_msgSendSuper)(&super_layer, cmd);
    // The handler captures nothing, so it cannot keep the drawable alive.
    [drawable addPresentedHandler:^(id<MTLDrawable>) {
      if (pthread_main_np() == 0)
          [CATransaction flush];
    }];
    return drawable;
}

// One class per image: the name carries this image's address of the method,
// so two plug-ins' copies of this file never register the same class.
Class gpu_plugin_layer_class() {
    static Class cls = [] {
        char name[96];
        std::snprintf(name, sizeof name, "PulpGpuPluginLayer_%p",
                      reinterpret_cast<void*>(&next_drawable_committing_on_present));
        if (Class existing = objc_getClass(name))
            return existing;
        Class c = objc_allocateClassPair([CAMetalLayer class], name, 0);
        class_addMethod(c, @selector(nextDrawable),
                        reinterpret_cast<IMP>(next_drawable_committing_on_present), "@@:");
        objc_registerClassPair(c);
        return c;
    }();
    return cls;
}

} // namespace

@implementation PulpGpuPluginView {
    pulp::view::PluginScriptKeys _scriptKeys;
    pulp::view::ViewCapture _dragTarget;
    NSResponder* _priorResponder;   // identity-validated before use, never deref'd
    NSTrackingArea* _trackingArea;  // hover tracking for the i-beam over text fields
    // Last pointer position + last published cursor style, so the frame
    // path can re-publish when the content under a still pointer changes.
    pulp::view::HoverCursorTracker _hoverCursor;
    // Set on every pointer event an attached native child owns; the frame path
    // reads it rather than re-hit-testing a root-space point it cannot convert
    // back once a design viewport is in effect.
    BOOL _pointerOverNativeChild;
    // Holds raw AppKit drag motion between presented frames. Ordering rules and
    // the fail-safe live in the shared type, not here.
    pulp::view::HostDragCoalescer _dragCoalescer;
}

- (void)dealloc {
    // The editor owner's teardown runs first, while the view is still whole.
    void (^handler)(void) = _pulpWillDeallocHandler;
    _pulpWillDeallocHandler = nil;
    if (handler)
        handler();
#if !__has_feature(objc_arc)
    // Compiled without ARC: the view's own references go with it.
    [handler release];
    [_trackingArea release];
    self.onResize = nil;
    self.onWindowChange = nil;
    self.onBackingChange = nil;
    self.onHide = nil;
    self.pointTransform = nil;
    [super dealloc];
#endif
}

// A press in a non-key editor window acts on the control under it. See
// PulpPluginView::acceptsFirstMouse:.
- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    (void)event;
    return YES;
}

// Match the CPU host's bounded responder ownership and consume-or-forward routing.
- (BOOL)acceptsFirstResponder {
    // Same bounded text / navigation / keyboard-owning-overlay contract as
    // the CPU plugin view.
    return pulp_view_should_hold_keyboard(self, self.rootView);
}
- (void)syncKeyFocus {
    pulp_plugin_sync_key_focus(self, self.rootView, _priorResponder);
}
// Host took the keyboard while a type-in was open: close it, don't re-claim.
// See PulpPluginView::resignFirstResponder.
- (BOOL)resignFirstResponder {
    if (g_pulp_key_handoff_view == self)
        return [super resignFirstResponder];
    if (g_pulp_self_release_view != self)
        pulp_set_host_took_keyboard(self, self.rootView, true);
    _priorResponder = nil;
    if (pulp_plugin_end_key_input(self, self.rootView) && self.rootView)
        self.rootView->request_repaint();
    return [super resignFirstResponder];
}
// A modifier key went down or up with no other key: tell the focused view and
// any view a pointer press is captured by (Shift pressed mid-drag).
- (void)flagsChanged:(NSEvent*)event {
    if (self.rootView &&
        pulp::view::deliver_modifier_keys_changed(
            *self.rootView, pulp::view::mac_geometry::modifiers_from_ns_flags(event.modifierFlags)))
        [self setNeedsDisplay:YES];
    [super flagsChanged:event];
}
- (void)keyDown:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    if (!pulp_plugin_key_down(self, self.rootView, event, _scriptKeys) &&
        !_scriptKeys.dispatch(self.rootView, event)) {
        // No focused field consumed it — try to hand it to the DAW host
        // (transport keys), then fall back to the normal responder chain.
        if (!pulp_plugin_forward_key_to_host(self, event)) {
            [super keyDown:event];
            // The forward couldn't run (no host superview to hand off to — e.g.
            // an out-of-process view-service host). Don't hold the keyboard
            // hostage: with no field focused, resign first responder so the
            // window's normal responder chain / the host receive later keys,
            // instead of every key dead-ending at this editor.
            if (pulp_focus_under_root(self.rootView) == nullptr &&
                self.window.firstResponder == self)
                [self.window makeFirstResponder:nil];
        }
    }
    [self syncKeyFocus];
}
// Cmd-chords (⌘A/⌘C/⌘V/⌘X/⌘Z) arrive here BEFORE keyDown:; route them to the
// focused editor so the host doesn't swallow them. See pulp_plugin_key_equivalent.
- (BOOL)performKeyEquivalent:(NSEvent*)event {
#if !__has_feature(objc_arc)
    [[self retain] autorelease]; // a shortcut may close the editor that owns this view
#endif
    if (pulp_plugin_key_equivalent(self, self.rootView, event)) {
        self.rootView ? self.rootView->request_repaint() : (void)0;
        return YES;
    }
    if (pulp_dialog_key_equivalent(self, self.rootView, event)) {
        [self keyDown:event];
        return YES;
    }
    // See PulpPluginView::performKeyEquivalent: — a focused text field must win
    // plain printable keys (Space/Return) the host claims for transport, since they
    // arrive here before keyDown:. Gated on a text field actually being focused so
    // transport + Musical Typing keep working when not typing. (pulp: the "DAW eats
    // the spacebar" fix.)
    const NSEventModifierFlags pulp_cmd_ctrl =
        NSEventModifierFlagCommand | NSEventModifierFlagControl;
    if ((event.modifierFlags & pulp_cmd_ctrl) == 0 &&
        pulp_text_input_focused_under_root(self.rootView) &&
        pulp_plugin_key_down(self, self.rootView, event, _scriptKeys)) {
        self.rootView ? self.rootView->request_repaint() : (void)0;
        return YES;
    }
    if (_scriptKeys.dispatch(self.rootView, event))
        return YES;
    return [super performKeyEquivalent:event];
}
// Resolve a window-space event into root-view coords, applying the inverse
// design-viewport transform when set.
- (pulp::view::Point)localPoint:(NSEvent*)event {
    auto pt = pulp_plugin_local_point(self, event);
    if (self.pointTransform) pt = self.pointTransform(pt);
    return pt;
}
// Hover tracking so the cursor becomes an i-beam over a text field. The
// tracking rect auto-follows the view bounds (NSTrackingInVisibleRect).
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) {
        [self removeTrackingArea:_trackingArea];
#if !__has_feature(objc_arc)
        [_trackingArea release];
#endif
        _trackingArea = nil;
    }
    _trackingArea = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:(NSTrackingMouseMoved | NSTrackingActiveInKeyWindow |
                      NSTrackingInVisibleRect | NSTrackingCursorUpdate |
                      NSTrackingMouseEnteredAndExited)
               owner:self
            userInfo:nil];
    [self addTrackingArea:_trackingArea];
}
- (void)mouseMoved:(NSEvent*)event {
    if (!self.rootView) return;
    if (pulp_plugin_note_native_child(self, event, &_pointerOverNativeChild)) return;
    pulp_plugin_apply_hover_cursor(self.rootView, [self localPoint:event], &_hoverCursor);
}
- (void)cursorUpdate:(NSEvent*)event {
    if (self.rootView
        && !pulp_plugin_note_native_child(self, event, &_pointerOverNativeChild))
        pulp_plugin_apply_hover_cursor(self.rootView, [self localPoint:event], &_hoverCursor);
    else [super cursorUpdate:event];
}
- (void)mouseExited:(NSEvent*)event {
    // Pointer is off the editor: stop re-resolving for it, and make the first
    // resolve after it returns publish unconditionally.
    _hoverCursor.clear_pointer();
    _pointerOverNativeChild = NO;
    [super mouseExited:event];
}
// Re-ask what the cursor should be under a pointer that has not moved. Called
// once per rendered frame by the editor's display link.
- (void)refreshHoverCursor {
    if (_pointerOverNativeChild) return;
    pulp_plugin_refresh_hover_cursor(self.rootView, &_hoverCursor);
}
- (void)mouseDown:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    if (!self.rootView) return;
    pulp_set_host_took_keyboard(self, self.rootView,
                                false); // a press in the editor is a new interaction
    pulp_plugin_mouse_down(self, self.rootView, event, [self localPoint:event], &_dragTarget);
    if (self.rootView) self.rootView->request_repaint();
    [self syncKeyFocus];
}
- (void)rightMouseDown:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    @try {
        try {
            if (!self.rootView) {
                [super rightMouseDown:event];
                return;
            }
            const auto result = pulp_plugin_context_press(self.rootView, [self localPoint:event]);
            if (self.rootView && (result.handled || result.overlay_dismissed))
                self.rootView->request_repaint();
            if (!result.handled)
                [super rightMouseDown:event];
        } catch (const std::exception& e) {
            std::cerr << "PulpGpuPluginView rightMouseDown error: " << e.what() << "\n";
        } catch (...) {
            std::cerr << "PulpGpuPluginView rightMouseDown error: unknown exception\n";
        }
    } @catch (NSException* exception) {
        std::cerr << "PulpGpuPluginView rightMouseDown NSException: " <<
            [[exception name] UTF8String] << "\n";
    }
}

- (void)setCoalescePointerInput:(BOOL)enabled {
    _dragCoalescer.set_frame_driver_running(
        enabled ? true : false, pulp_plugin_drag_deliverer(self.rootView, &_dragTarget));
}
- (void)flushCoalescedPointerInput {
    pulp_keep_view_for_this_event(self);
    _dragCoalescer.flush_frame(pulp_plugin_drag_deliverer(self.rootView, &_dragTarget));
}
- (void)discardCoalescedPointerInput {
    _dragCoalescer.discard();
}
- (BOOL)coalescingPointerInput {
    return _dragCoalescer.frame_driver_running() ? YES : NO;
}
- (void)mouseDragged:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    // One repaint per HELD RUN, not per raw AppKit event. It marks the editor
    // dirty AND keeps the display link's dispatch gate open, so a flush is
    // guaranteed to come; issuing one per sample is the O(events) cost this
    // exists to remove.
    if (pulp_plugin_mouse_drag(self.rootView, event, [self localPoint:event], &_dragTarget,
                               &_dragCoalescer)) {
        if (self.rootView)
            self.rootView->request_repaint();
    }
}
- (void)mouseUp:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    pulp_plugin_mouse_up(self.rootView, event, [self localPoint:event], &_dragTarget,
                         &_dragCoalescer);
    if (self.rootView) self.rootView->request_repaint();
    [self syncKeyFocus];
}
- (void)rightMouseDragged:(NSEvent*)event {
    pulp_plugin_apply_held_button_cursor(self, event, self.rootView, [self localPoint:event],
                                         &_hoverCursor, &_pointerOverNativeChild);
    [super rightMouseDragged:event];
}
- (void)rightMouseUp:(NSEvent*)event {
    pulp_plugin_apply_held_button_cursor(self, event, self.rootView, [self localPoint:event],
                                         &_hoverCursor, &_pointerOverNativeChild);
    [super rightMouseUp:event];
}
- (void)otherMouseDragged:(NSEvent*)event {
    pulp_plugin_apply_held_button_cursor(self, event, self.rootView, [self localPoint:event],
                                         &_hoverCursor, &_pointerOverNativeChild);
    [super otherMouseDragged:event];
}
- (void)otherMouseUp:(NSEvent*)event {
    pulp_plugin_apply_held_button_cursor(self, event, self.rootView, [self localPoint:event],
                                         &_hoverCursor, &_pointerOverNativeChild);
    [super otherMouseUp:event];
}
- (void)scrollWheel:(NSEvent*)event {
    pulp_keep_view_for_this_event(self);
    if (!self.rootView) return;
    pulp_plugin_wheel(self.rootView, [self localPoint:event], event);
    if (self.rootView) self.rootView->request_repaint();
}

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        // Follow the host's editor-container resize. AU v2 hosts (and VST3/CLAP
        // when they resize the parent) move our frame; flexible autoresizing
        // makes -setFrameSize: fire, which resizes the surfaces + relays out.
        self.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

        // BLACK-SCREEN ROOT CAUSE (pulp foreign-host-embed): a foreign DAW host
        // that embeds us adds our NSView as a subview of *its own* layer-backed
        // content view (common for hosts whose editor wrapper is layer-backed).
        // Per Apple's NSView docs,
        // "Creating a layer-backed view implicitly causes the entire view
        // hierarchy under that view to become layer-backed." So AppKit forces
        // THIS view layer-backed and — if we merely assign `self.layer` in init
        // — wraps our content in an AppKit-owned `NSViewBackingLayer` and demotes
        // our CAMetalLayer to a *sublayer*. Dawn presents into the CAMetalLayer
        // every vsync (the GPU renders correct, non-black frames — proven via
        // the env-gated live-stat readback), but the demoted sublayer's
        // presented drawable is not what the window server composites → the
        // editor stays BLACK on screen while headless capture looks perfect.
        //
        // The robust fix is to make our CAMetalLayer the view's genuine BACKING
        // layer by returning it from -makeBackingLayer (the documented hook
        // AppKit calls to create the backing layer). This survives forced
        // layer-backing under any foreign parent: our CAMetalLayer IS the
        // backing layer, never a wrapped sublayer. (This is the standard
        // backing-layer hook for a Metal-backed NSView.) Trigger it now by
        // requesting layer-backing; AppKit calls -makeBackingLayer synchronously.
        _backgroundRGB = pulp::view::kEditorHostClearRgb;
        self.wantsLayer = YES;
        // Between a resize and the frame that draws it, the layer keeps
        // showing the last frame at its own pixel size, anchored like the
        // view's content, rather than stretched into the new bounds. Only an
        // area the view grew into shows the background, for at most that one
        // frame. AppKit owns a layer-backed view's contentsGravity and sets it
        // from this placement, so the layer's own property would not stick.
        self.layerContentsPlacement = NSViewLayerContentsPlacementTopLeft;
    }
    return self;
}

// AppKit calls this to create the view's backing layer (on first
// `wantsLayer = YES`, and again if the view is forced layer-backed by a
// layer-backed ancestor). Returning our configured CAMetalLayer guarantees it
// is the view's real backing layer in every embedding, not a demoted sublayer.
- (CALayer*)makeBackingLayer {
    CAMetalLayer* layer = [gpu_plugin_layer_class() layer];
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    layer.device = device;
#if !__has_feature(objc_arc)
    // MTLCreateSystemDefaultDevice returns a +1 reference; the layer holds its own.
    [device release];
#endif
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    // framebufferOnly = NO so the embedded back buffer can be read back for
    // headless capture (`capture_back_buffer_png`) — matches MacGpuWindowHost.
    layer.framebufferOnly = NO;
    CGFloat scale = self.window ? self.window.backingScaleFactor
                                : [NSScreen mainScreen].backingScaleFactor;
    layer.contentsScale = scale;
    layer.drawableSize = CGSizeMake(self.bounds.size.width * scale,
                                    self.bounds.size.height * scale);

    // Opaque + seeded background, mirroring the standalone
    // PulpMetalView, so there is no clear/undefined composite while the foreign
    // host reparents and relayers the view. The seed is the editor's own
    // background (-setBackgroundRGB: recolours it as soon as the host knows
    // it): this colour is all a DAW shows between the view joining its window
    // and the first Metal frame.
    layer.opaque = YES;
    CGColorRef seed = pulp::view::mac_host::cg_color_from_rgb(_backgroundRGB);
    layer.backgroundColor = seed;
    CGColorRelease(seed);

    _metalLayer = layer;
    return layer;
}

- (void)setBackgroundRGB:(uint32_t)rgb {
    _backgroundRGB = rgb & 0xFFFFFFu;
    if (!_metalLayer) return;
    CGColorRef color = pulp::view::mac_host::cg_color_from_rgb(_backgroundRGB);
    _metalLayer.backgroundColor = color;
    CGColorRelease(color);
}

// pulp #1382 — `wantsUpdateLayer = YES` puts AppKit on the layer-update path
// (calls -updateLayer instead of -drawRect:) and stops it from auto-clearing
// the backing layer between updates, so the most-recent Metal frame stays
// presented until the next display-link tick. Matches PulpMetalView.
- (BOOL)wantsUpdateLayer { return YES; }

// No-op: Metal frames are produced by MacGpuPluginViewHost::render_frame off
// the display link, NOT inside AppKit's update cycle. We only need these to
// exist so AppKit honors wantsUpdateLayer and skips its own paint pipeline.
- (void)updateLayer {}
- (void)drawRect:(NSRect)dirtyRect { (void)dirtyRect; }

- (BOOL)isFlipped { return NO; }

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    CGFloat scale = self.window ? self.window.backingScaleFactor
                                : [NSScreen mainScreen].backingScaleFactor;
    self.metalLayer.contentsScale = scale;
    // The drawable size is the swapchain's, set when the next frame configures
    // it. Setting it here emptied the layer on every size event of a drag, so
    // the host composited the background until that frame.
    // AU v2 resizes this NSView directly (no host size callback). Notify the
    // host; it resizes surfaces and forwards to ViewBridge::resize. The host
    // guards against re-entrancy when *it* drove the frame change.
    if (self.onResize) {
        self.onResize(static_cast<uint32_t>(newSize.width),
                      static_cast<uint32_t>(newSize.height));
    }
}

// Start/stop the display link when the view joins or leaves a window. This is
// the embeddable equivalent of the standalone host starting its link in the
// constructor — the wrapper attach paths don't render until this fires.
- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    if (self.onWindowChange) self.onWindowChange();
    if (self.window) {
        // Accept dragged files/text when hosted in a DAW (drop dispatch lives in
        // plugin_view_host_mac_drag.mm) — same as the CPU host above and the
        // standalone PulpView.
        pulp::view::mac_host::register_hosted_drag_types(self);
        // Opt the host-owned window into mouse-moved delivery so the hover tracking
        // area's -mouseMoved: -> simulate_hover path fires in a hosted editor. See
        // the identical note in PulpPluginView above: a tracking area only receives
        // -mouseMoved: when the window accepts those events, and a foreign host's
        // window defaults the flag to NO.
        self.window.acceptsMouseMovedEvents = YES;
    }
}

- (void)viewDidHide {
    [super viewDidHide];
    if (self.onHide)
        self.onHide();
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    CGFloat scale = self.window ? self.window.backingScaleFactor
                                : [NSScreen mainScreen].backingScaleFactor;
    self.metalLayer.contentsScale = scale;
    // The host re-sizes the swapchain at the new scale; the next frame sets
    // the drawable size.
    if (self.onBackingChange) self.onBackingChange();
}

// Accessibility
- (BOOL)isAccessibilityElement { return YES; }
- (NSAccessibilityRole)accessibilityRole { return NSAccessibilityGroupRole; }
- (NSString*)accessibilityLabel { return @"Plugin UI"; }

@end

namespace pulp::view { // reopen for C++ classes

class MacGpuPluginViewHost : public PluginViewHost {
public:
    MacGpuPluginViewHost(View& root, Size size,
                         std::uint32_t background_rgb = kEditorHostClearRgb)
        : root_(root), size_(size), background_rgb_(background_rgb & 0xFFFFFFu),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        @autoreleasepool {
            pulp_mac_plugin_text_input_client_category_anchor();
            root_.set_frame_clock(&frame_clock_);
            NSRect frame = NSMakeRect(0, 0, size.width, size.height);
            metal_view_ = [[PulpGpuPluginView alloc] initWithFrame:frame];
            // Before the view can join any window: the backing layer's colour
            // is the first thing the window server composites.
            metal_view_.backgroundRGB = background_rgb_;
            metal_view_.rootView = &root_;

            // Wire the embeddable lifecycle hooks. The display link starts
            // when the view joins a window and stops when it leaves; the
            // surfaces re-sync on backing (HiDPI) changes. Captured `this`
            // is safe: the view is owned by this host and torn down in the
            // destructor before `this` dies, and the callbacks are cleared
            // there too.
            metal_view_.onWindowChange = ^{ this->handle_window_change(); };
            metal_view_.onBackingChange = ^{ this->handle_backing_change(); };
            metal_view_.onHide = ^{
              this->release_gpu_caches();
            };
            metal_view_.onResize = ^(uint32_t w, uint32_t h) {
                this->on_native_frame_changed(w, h);
            };

            // This host builds its surface right here, but say "not yet"
            // first so a consumer that observes mid-construction never reads
            // the null as "this editor is CPU".
            mark_gpu_surface_pending();
            init_gpu(static_cast<float>(size.width), static_cast<float>(size.height));
        }
    }

    ~MacGpuPluginViewHost() override {
        // Flip the liveness token FIRST so any display-link block already
        // queued on the main thread becomes a no-op before we free anything
        // (mirrors the #2502 deferred-click token).
        alive_->store(false, std::memory_order_release);
        root_.set_plugin_view_host(nullptr);
        // Drop held motion rather than delivering it: the drag target may
        // already be unmounted, and a teardown is not a frame.
        [metal_view_ discardCoalescedPointerInput];
        stop_display_link();
        // CRITICAL: clear pointTransform BEFORE the host C++ object is freed.
        // The block captures `this` by raw pointer; if the DAW retains the
        // NSView after host disposal, a later mouseDown: would call the
        // block on freed memory → host crash.
        @autoreleasepool {
            metal_view_.pointTransform = nil;
            metal_view_.onWindowChange = nil;
            metal_view_.onBackingChange = nil;
            metal_view_.onHide = nil;
            metal_view_.onResize = nil;
        }
        // Publish the teardown while the surfaces are still alive, so a
        // consumer holding the raw pointer drops it here rather than on its
        // next frame.
        publish_gpu_surface(nullptr, GpuSurfaceState::unavailable);
        skia_surface_.reset();
        gpu_surface_.reset();
        metal_view_.rootView = nullptr;
        root_.set_frame_clock(nullptr);
        @autoreleasepool {
            // Core Animation can keep a layer that has presented alive from a
            // worker thread's transaction after the view lets go of it; give
            // up its drawables now so a held layer pins no editor-sized
            // surfaces.
            if (CAMetalLayer* layer = metal_view_.metalLayer) {
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                layer.contents = nil;
                layer.drawableSize = CGSizeMake(1, 1);
                [CATransaction commit];
            }
            [metal_view_ removeFromSuperview];
        }
#if !__has_feature(objc_arc)
        // The constructor's alloc is this host's reference; without the
        // release the view and its CAMetalLayer outlive the editor.
        [metal_view_ release];
#endif
        metal_view_ = nil;
    }

    NativeViewHandle native_handle() override {
        return (__bridge void*)metal_view_;
    }

    void attach_to_parent(NativeViewHandle parent) override {
        @autoreleasepool {
            NSView* parent_view = (__bridge NSView*)parent;
            if (parent_view && metal_view_) {
                [parent_view addSubview:metal_view_];
                // Display link starts via -viewDidMoveToWindow → handle_window_change().
                needs_repaint_.store(true, std::memory_order_relaxed);
            }
        }
    }

    bool is_attached() const noexcept override {
        return metal_view_ != nil && metal_view_.superview != nil;
    }

    void detach() override {
        stop_display_link();
        @autoreleasepool {
            if (metal_view_) [metal_view_ removeFromSuperview];
        }
    }

    void repaint() override {
        needs_repaint_.store(true, std::memory_order_relaxed);
    }

    // Content-first open: paint and present the mounted tree into the
    // CAMetalLayer now, inside the host's view-creation call, so the first
    // image the window server composites for this view is that frame.
    //
    // An ordinary present loses a race: the drawable presents asynchronously
    // once the GPU finishes it, while the view's insertion (and any geometry
    // flush) reaches the window server with the next Core Animation commit,
    // which can land first and show the backing colour for a vsync. A host
    // whose window is on screen when it attaches (VST3 attached(), CLAP
    // set_parent(), AU v3) lost it on most opens, and out of process
    // AUHostingService, which inserts the AU v2 view right after the factory
    // returns, on about one open in twelve. So the frame is presented WITH the
    // transaction: the GPU work is finished first, and one flush commits the
    // layer's geometry and its first contents together. Skipped once the
    // display link has painted.
    //
    // A view with no window yet does not know the scale it will be shown at,
    // so its frame waits: joining a window takes the window's scale and
    // presents it then, in the same turn as the insertion (see
    // handle_window_change), so the first frame is drawn once, at the scale
    // it is shown at. Nothing composites a view that has no window, so the
    // wait shows nothing in its place.
    bool present_first_frame() override {
        needs_repaint_.store(true, std::memory_order_relaxed);
        if (presented_)
            return false;
        if (!metal_view_.window) {
            first_frame_pending_ = true;
            return false;
        }
        return present_pending_first_frame();
    }

    bool present_pending_first_frame() {
        first_frame_pending_ = false;
        only_first_frame_presented_ = present_with_transaction();
        return only_first_frame_presented_;
    }

    // Present one frame with the Core Animation transaction that carries this
    // view's pending geometry (see present_first_frame).
    bool present_with_transaction() {
        CAMetalLayer* layer = metal_view_.metalLayer;
        // The flush below commits this geometry with the frame; flushing it
        // first would commit an empty (or stale, rescaled) layer ahead of it.
        committed_size_ = size_;
        committed_scale_ = layer.contentsScale;
        layer.presentsWithTransaction = YES;
        sync_before_present_ = true;
        const bool presented = render_frame();
        sync_before_present_ = false;
        [CATransaction flush];
        layer.presentsWithTransaction = NO;
        return presented;
    }

    // A host that sizes the editor right after the content-first frame (a
    // restored or minimum size, a container settling) would otherwise show
    // that frame stretched into the new bounds -- or, when the drawable size
    // changes under it, only the backing colour -- until the display link's
    // first frame. Until the link has painted, a resize is presented right
    // here, with the transaction that carries it. Deferring it to the end of
    // the run-loop turn is not enough out of process: AUHostingService commits
    // the container's intermediate sizes before the turn ends, and about one
    // open in twenty-five showed the backing colour. Nor is skipping a view
    // that has no window yet: a host that resizes its container before
    // showing it composites whatever the layer holds at that moment.
    void present_resize_before_first_link_frame() {
        if (!only_first_frame_presented_ || delivering_resize_)
            return;
        if (size_.width == 0 || size_.height == 0)
            return;
        present_with_transaction();
    }

    void set_size(uint32_t width, uint32_t height) override {
        // Nothing to do once a frame is on screen at this size and scale:
        // AppKit's backing-change notice after a window join lands here with
        // both unchanged, and re-presenting or re-arming a repaint would only
        // draw the same frame again.
        if (presented_ && size_.width == width && size_.height == height &&
            surface_scale_ == target_scale())
            return;
        size_ = {width, height};
        @autoreleasepool {
            [metal_view_ setFrameSize:NSMakeSize(width, height)];
            // Resize parity with the standalone host: GpuSurface in PHYSICAL
            // pixels (logical * scale, matches the CAMetalLayer drawableSize),
            // SkiaSurface in LOGICAL size + scale factor.
            CGFloat scale = metal_view_.metalLayer.contentsScale;
            surface_scale_ = scale;
            if (gpu_surface_) {
                gpu_surface_->resize(static_cast<uint32_t>(width * scale),
                                     static_cast<uint32_t>(height * scale));
            }
            if (skia_surface_) {
                skia_surface_->resize(width, height, static_cast<float>(scale));
            }
        }
        needs_repaint_.store(true, std::memory_order_relaxed);
        present_resize_before_first_link_frame();
    }

    Size get_size() const override { return size_; }

    bool is_gpu_backed() const override {
        return gpu_surface_ != nullptr && skia_surface_ != nullptr &&
               skia_surface_->is_available();
    }

    // Mirrors WindowHost::gpu_surface() so a scripted UI mounted inside an
    // AUv3 / VST3 / CLAP editor can route navigator.gpu /
    // canvas.getContext('webgpu') through the same wgpu::Surface that
    // paints the editor.
    render::GpuSurface* gpu_surface() const override {
        return gpu_surface_.get();
    }

    GpuCacheUsage gpu_cache_usage() const override {
        if (!skia_surface_)
            return {};
        const auto bytes = skia_surface_->gpu_cache_bytes();
        return {bytes.budgeted, bytes.purgeable};
    }

    void release_gpu_caches() override {
        if (skia_surface_)
            skia_surface_->trim_gpu_resources(render::SkiaSurface::TrimLevel::everything());
    }

    void set_idle_callback(std::function<void()> callback) override {
        idle_callback_ = std::move(callback);
        has_idle_callback_.store(static_cast<bool>(idle_callback_),
                                 std::memory_order_release);
    }

    void set_resize_callback(std::function<void(uint32_t, uint32_t)> cb) override {
        resize_cb_ = std::move(cb);
    }

    // Deterministic GPU back-buffer readback for hidden / headless test
    // hosts (mirrors WindowHost::capture_back_buffer_png, issue #2001).
    // Goes straight through render_frame()'s readback path; never shows a
    // window or touches the compositor. Returns {} on failure.
    std::vector<uint8_t> capture_back_buffer_png() override {
        if (!gpu_surface_ || !skia_surface_) return {};
        needs_repaint_.store(true, std::memory_order_relaxed);
        std::vector<uint8_t> pixels;
        uint32_t pixel_w = 0;
        uint32_t pixel_h = 0;
        if (!render_frame(&pixels, &pixel_w, &pixel_h)) return {};
        return pulp::view::mac_capture::encode_rgba_to_png(
            pixels.data(), pixel_w, pixel_h, static_cast<size_t>(pixel_w) * 4u);
    }

    bool attach_native_child_view(NativeViewHandle child_view,
                                  float x,
                                  float y,
                                  float width,
                                  float height) override {
        return mac_geometry::attach_child_view_to_host(metal_view_, child_view, x, y,
                                                       width, height);
    }

    bool set_native_child_view_bounds(NativeViewHandle child_view,
                                      float x,
                                      float y,
                                      float width,
                                      float height) override {
        return mac_geometry::set_child_view_bounds_in_host(metal_view_, child_view,
                                                           x, y, width, height);
    }

    void detach_native_child_view(NativeViewHandle child_view) override {
        mac_geometry::detach_child_view_from_host(metal_view_, child_view);
    }

    bool set_native_child_view_clip(NativeViewHandle child_view,
                                    bool has_clip,
                                    float x,
                                    float y,
                                    float width,
                                    float height) override {
        return mac_geometry::clip_child_view_in_host(metal_view_, child_view,
                                                     has_clip, x, y, width,
                                                     height);
    }

    void set_fixed_aspect_ratio(float ratio) override {
        // Plugin hosts don't own the OS window — DAW enforces via the
        // per-format resize-hint path. Stored for API parity.
        fixed_aspect_ratio_ = ratio;
    }

    void set_design_viewport(float design_w, float design_h) override {
        design_viewport_w_ = design_w;
        design_viewport_h_ = design_h;
        @autoreleasepool {
            metal_view_.designW = design_w;
            metal_view_.designH = design_h;
            metal_view_.designTopAlign = design_top_align_;
            if (design_w > 0.0f && design_h > 0.0f) {
                __block MacGpuPluginViewHost* host = this;
                metal_view_.pointTransform = ^pulp::view::Point(pulp::view::Point pt) {
                    return host->window_to_root_point(pt);
                };
            } else {
                metal_view_.pointTransform = nil;
            }
        }
        needs_repaint_.store(true, std::memory_order_relaxed);
    }

    void set_design_viewport_top_align(bool top_align) override {
        design_top_align_ = top_align;
        @autoreleasepool {
            metal_view_.designTopAlign = top_align;
        }
        needs_repaint_.store(true, std::memory_order_relaxed);
    }

    Point window_to_root_point(Point pt) const override {
        // One shared inverse (WAH-10). This was byte-identical in the two
        // macOS plug-in hosts, the iOS host and the Windows host; four copies
        // of an inverse letterbox transform is four chances to drift from the
        // paint-side transform, and that drift shows up as clicks landing on
        // the wrong control rather than as an obvious coordinate bug.
        return WindowHost::design_viewport_window_to_root(
            pt, static_cast<float>(size_.width), static_cast<float>(size_.height),
            design_viewport_w_, design_viewport_h_, design_top_align_);
    }

    // Forward design->host transform for embedded native children — mirrors
    // paint_scene()'s letterbox scale (design_top_align_ honored).
    bool design_viewport_transform(float& sx, float& sy,
                                   float& tx, float& ty) const override {
        if (design_viewport_w_ <= 0.0f || design_viewport_h_ <= 0.0f)
            return false;
        return WindowHost::compute_design_viewport_transform(
            static_cast<float>(size_.width), static_cast<float>(size_.height),
            design_viewport_w_, design_viewport_h_, sx, sy, tx, ty,
            design_top_align_);
    }

private:
    View& root_;
    Size size_;
    // The editor's own background (Options::background_rgb), 0xRRGGBB.
    std::uint32_t background_rgb_ = kEditorHostClearRgb;
    PulpGpuPluginView* metal_view_ = nil;
    bool design_top_align_ = false;

    std::unique_ptr<render::GpuSurface> gpu_surface_;
    std::unique_ptr<render::SkiaSurface> skia_surface_;
    pulp::view::mac_frame_timing::MacDisplayLinkDriver display_link_;
    FrameClock frame_clock_;
    // Measured-dt source fed by the CVDisplayLink's presentation timestamps.
    HostFramePump frame_pump_;
    std::atomic<bool> needs_repaint_{true};
    std::atomic<bool> continuous_frames_{false};
    // The subset of continuous_frames_ that paints without asking: re-arms
    // needs_repaint_ after a frame (HostFrameTick::animating).
    std::atomic<bool> animating_frames_{false};
    std::atomic<bool> render_dispatch_queued_{false};
    std::function<void()> idle_callback_;
    std::atomic<bool> has_idle_callback_{false};
    std::function<void(uint32_t, uint32_t)> resize_cb_;
    PendingResize pending_resize_;
    bool delivering_resize_ = false;
    // Liveness token captured by the display-link main-thread dispatch
    // blocks. Flipped false in the destructor so a queued block after
    // teardown is a no-op (DAW teardown order is not under our control).
    std::shared_ptr<std::atomic<bool>> alive_;
    int frame_ok_count_ = 0;
    // A frame reached the layer (a capture reads one back and does not).
    bool presented_ = false;
    [[maybe_unused]] int display_link_ticks_ = 0; // env-gated diagnostic counter only
    // Design viewport: when (>0, >0) root paints at design size and the
    // Skia canvas applies translate+scale to fit the host bounds. Mouse
    // coords are inverse-mapped via window_to_root_point().
    float design_viewport_w_ = 0.0f;
    float design_viewport_h_ = 0.0f;
    float fixed_aspect_ratio_ = 0.0f;
    // Layer geometry last committed ahead of a present
    // (commit_layer_geometry_before_present). Zero until the first frame, so
    // the first present commits the view's insertion too.
    Size committed_size_{0, 0};
    CGFloat committed_scale_ = 0.0;
    // The scale the GPU and Skia surfaces were last configured at.
    CGFloat surface_scale_ = 0.0;
    bool sync_before_present_ = false;
    // True from the content-first frame until the display link paints: the
    // only frames on screen are ones this host presented with a transaction.
    bool only_first_frame_presented_ = false;
    // A content-first frame was asked for before the view had a window; the
    // window join presents it.
    bool first_frame_pending_ = false;

    // FIRST-PAINT SIZE matters: the (width,height) this surface is created at
    // becomes the first painted frame's size. In an out-of-process plugin host
    // (notably Logic AU v3) the host may NOT have delivered the editor view's
    // real window size yet at attach time, so creating the surface at the
    // DESIGN size paints an oversized first frame that the host clips/composites
    // into a smaller window until a resize/reopen. Callers embedding this host
    // in such a DAW must defer creation until the view reports a real settled
    // size and pass THAT as the initial size (see
    // core/format/src/au_view_controller_mac.mm `-createViewHostIfReady` and
    // `.agents/skills/auv3/SKILL.md → "Logic OOP first-paint clip"`).
    void init_gpu(float width, float height) {
        gpu_surface_ = render::GpuSurface::create_dawn();
        if (!gpu_surface_) {
            fprintf(stderr, "[plugin-gpu-host] gpu init failed reason=create_dawn_null "
                            "falling_back=cpu-paint\n");
            publish_gpu_surface(nullptr, GpuSurfaceState::unavailable);
            return;
        }

        // Configure GpuSurface at PHYSICAL pixel dimensions to match the
        // CAMetalLayer drawableSize (logical * scale).
        CGFloat scale = metal_view_.metalLayer.contentsScale;
        surface_scale_ = scale;
        uint32_t phys_w = static_cast<uint32_t>(width * scale);
        uint32_t phys_h = static_cast<uint32_t>(height * scale);

        render::GpuSurface::Config gpu_config{};
        gpu_config.width = phys_w;
        gpu_config.height = phys_h;
        gpu_config.native_surface_handle = (__bridge void*)metal_view_.metalLayer;

        if (!gpu_surface_->initialize(gpu_config)) {
            fprintf(stderr, "[plugin-gpu-host] gpu init failed reason=initialize "
                            "falling_back=cpu-paint\n");
            gpu_surface_.reset();
            publish_gpu_surface(nullptr, GpuSurfaceState::unavailable);
            return;
        }

        // SkiaSurface uses LOGICAL dimensions + scale factor.
        render::SkiaSurface::Config skia_config{};
        skia_config.width = static_cast<uint32_t>(width);
        skia_config.height = static_cast<uint32_t>(height);
        skia_config.scale_factor = static_cast<float>(scale);
        skia_surface_ = render::SkiaSurface::create(*gpu_surface_, skia_config);
        if (!skia_surface_) {
            fprintf(stderr, "[plugin-gpu-host] gpu init failed reason=skia_create_null "
                            "falling_back=cpu-paint\n");
            gpu_surface_.reset();
            publish_gpu_surface(nullptr, GpuSurfaceState::unavailable);
            return;
        }
        // The surface is live. Consumers subscribed via observe_gpu_surface()
        // learn about it here rather than having to poll gpu_surface().
        publish_gpu_surface(gpu_surface_.get(), GpuSurfaceState::ready);
        fprintf(stderr, "[plugin-gpu-host] init requested size=%.0fx%.0f scale=%.1f "
                        "gpu=%ux%u\n", width, height, scale, phys_w, phys_h);
    }

    // A resize changes the CAMetalLayer's bounds inside the implicit Core
    // Animation transaction, which the run loop commits only when it is about
    // to sleep. A main thread kept busy (the document mount, back-to-back frame
    // ticks) can go many frames without sleeping, while a drawable reaches the
    // window server as soon as it is presented. A frame drawn at the new size
    // then lands in the layer's OLD committed bounds: the window server scales
    // it into them and the host crops it — out of process (AUHostingService)
    // the editor showed a full-size-looking layout cropped into its smaller
    // window for a frame. Committing the geometry first makes every presented
    // drawable match the bounds it is composited into. Only when the size or
    // scale changed since the last commit; a steady frame costs a compare.
    void commit_layer_geometry_before_present() {
        const CGFloat scale = metal_view_.metalLayer.contentsScale;
        if (size_.width == committed_size_.width && size_.height == committed_size_.height &&
            scale == committed_scale_) {
            return;
        }
        [CATransaction flush];
        committed_size_ = size_;
        committed_scale_ = scale;
    }

    void paint_scene(canvas::Canvas& canvas) {
        const float w = static_cast<float>(size_.width);
        const float h = static_cast<float>(size_.height);

        // The editor's own background first, at host bounds: it is the whole
        // frame until the document mounts (view-first opening) and the
        // letterbox bars after.
        canvas.set_fill_color(pulp::canvas::Color::hex(background_rgb_));
        canvas.fill_rect(0, 0, w, h);

        float sx, sy, tx, ty;
        const bool has_viewport = design_viewport_w_ > 0.0f && design_viewport_h_ > 0.0f &&
            WindowHost::compute_design_viewport_transform(
                w, h, design_viewport_w_, design_viewport_h_, sx, sy, tx, ty,
                design_top_align_);

        if (has_viewport) {
            root_.set_bounds({0, 0, design_viewport_w_, design_viewport_h_});
            root_.layout_children_if_needed();
            const int saved = canvas.save_count();
            canvas.save();
            canvas.translate(tx, ty);
            canvas.scale(sx, sy);
            root_.paint_all(canvas);
            // paint_overlays MUST run inside the design transform —
            // overlays (ComboBox dropdowns, inspector layer) draw in ROOT
            // coords, mouse input inverse-maps window→root before hit_test.
            // Painting outside the transform would visually misalign + make
            // overlays non-clickable at any non-design-size host. Matches
            // the standalone GPU host.
            View::paint_overlays(canvas, &root_);
            canvas.restore_to_count(saved);
        } else {
            root_.set_bounds({0, 0, w, h});
            root_.layout_children_if_needed();
            root_.paint_all(canvas);
            View::paint_overlays(canvas, &root_);
        }
    }

    // Render one frame. When capture buffers are supplied, the rendered
    // RGBA back buffer is read back into them (for capture_back_buffer_png).
    bool render_frame(std::vector<uint8_t>* capture_pixels = nullptr,
                      uint32_t* capture_width = nullptr,
                      uint32_t* capture_height = nullptr) {
        if (!gpu_surface_ || !skia_surface_) return false;
        deliver_pending_resize();
        commit_layer_geometry_before_present();
        if (!gpu_surface_->begin_frame()) return false;

        auto* canvas = skia_surface_->begin_frame();
        if (!canvas) {
            gpu_surface_->end_frame();
            return false;
        }

        // One span per presented editor frame; `frame` restarts at 0 for every
        // host, so each editor open starts at a frame-0 span. The first frame
        // showing the document is the first span after that open's
        // `scripted_ui_document_load` ends (trace-analysis, first-frame
        // recipe). `root_children` counts what the root holds: the mounted
        // document adds its tree, chrome a processor adds up front counts too.
        // `width`/`height` are the logical size the frame is laid out at, which
        // must equal the view's bounds and the host's size.
        PULP_TRACE_SCOPE_NAMED_ARGS("render", "plugin_editor_frame",
                                    "frame", static_cast<int64_t>(frame_ok_count_),
                                    "background_rgb", static_cast<int64_t>(background_rgb_),
                                    "root_children",
                                    static_cast<int64_t>(root_.child_count()),
                                    "width", static_cast<int64_t>(size_.width),
                                    "height", static_cast<int64_t>(size_.height));
        if (frame_ok_count_++ == 0) {
            CGFloat scale = metal_view_.metalLayer.contentsScale;
            fprintf(stderr, "[plugin-gpu-host] first frame logical=%ux%u gpu=%ux%u scale=%.1f\n",
                    size_.width, size_.height, gpu_surface_->width(),
                    gpu_surface_->height(), scale);
        }

        paint_scene(*canvas);

        // Two liveness answers (see HostFrameTick::animating): the gate stays
        // open while anything wants clock ticks, but only a tree that paints
        // new pixels on its own re-arms the dirty flag below. A live subscriber
        // that changes what it draws requests its own repaint.
        const bool animating = pulp::view::needs_continuous_frames(&root_);
        animating_frames_.store(animating, std::memory_order_relaxed);
        continuous_frames_.store(animating || frame_clock_.has_active_subscribers(),
                                 std::memory_order_relaxed);

        // PULP_EMBED_GPU_FRAME_STAT — env-gated LIVE display-link present-path
        // pixel proof (NOT the forced capture path). Every Nth on-screen frame,
        // flush the Graphite recording and read the back buffer back, then log a
        // coarse luma / non-black stat. This proves the live present cadence is
        // emitting real, non-black content frame after frame — impossible to
        // confirm with screencapture in a permission-blocked env. Off by default;
        // costs a full GPU readback on the sampled frames only.
#if PULP_DEV_BUILD
        static const int kStatEvery = [] {
            if (const char* e = std::getenv("PULP_EMBED_GPU_FRAME_STAT")) {
                int n = std::atoi(e);
                return n > 0 ? n : 30;
            }
            return 0;
        }();
        // Once-per-run on-screen geometry/visibility proof. A foreign host that
        // embeds us can leave the view at 0x0 (its NSViewComponent wrapper is
        // never sized) or relayer it so the CAMetalLayer is no longer the view's
        // backing layer — both render the editor black even though the GPU emits
        // perfect frames. view_size > 0, not hidden, backing==metal confirms the
        // full on-screen compositing chain is intact (the thing screencapture
        // would otherwise verify).
        if (kStatEvery > 0 && !capture_pixels && frame_ok_count_ == 5) {
            CAMetalLayer* ml = metal_view_.metalLayer;
            CALayer* backing = metal_view_.layer;
            NSRect inWin = [metal_view_ convertRect:metal_view_.bounds toView:nil];
            fprintf(stderr,
                    "[plugin-gpu-host][onscreen] view_size=%.0fx%.0f "
                    "frame_in_window=(%.0f,%.0f %.0fx%.0f) backing_is_metal=%d "
                    "hidden=%d alpha=%.2f has_window=%d\n",
                    metal_view_.bounds.size.width, metal_view_.bounds.size.height,
                    inWin.origin.x, inWin.origin.y, inWin.size.width, inWin.size.height,
                    (backing == ml) ? 1 : 0,
                    metal_view_.hidden ? 1 : 0,
                    (double)metal_view_.alphaValue,
                    metal_view_.window != nil ? 1 : 0);
        }
        if (kStatEvery > 0 && !capture_pixels &&
            (frame_ok_count_ % kStatEvery) == 1) {
            std::vector<uint8_t> px;
            uint32_t pw = 0, ph = 0;
            // read_current_rgba() snaps + submits the in-progress Graphite
            // recording itself before reading, so the readback sees the painted
            // frame rather than a blank/cleared backing.
            if (skia_surface_->read_current_rgba(px, pw, ph) && !px.empty()) {
                double luma_sum = 0.0;
                size_t non_black = 0;
                size_t n = static_cast<size_t>(pw) * ph;
                // Coarse unique-color estimate via a small bucketed signature
                // set (top 3 bits per channel → 512 buckets).
                std::array<bool, 512> seen{};
                size_t unique = 0;
                for (size_t i = 0; i < n; ++i) {
                    uint8_t r = px[i * 4 + 0], g = px[i * 4 + 1], b = px[i * 4 + 2];
                    double l = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                    luma_sum += l;
                    if (r > 8 || g > 8 || b > 8) ++non_black;
                    int bucket = ((r >> 5) << 6) | ((g >> 5) << 3) | (b >> 5);
                    if (!seen[bucket]) { seen[bucket] = true; ++unique; }
                }
                fprintf(stderr,
                        "[plugin-gpu-host][live-stat] frame=%d size=%ux%u "
                        "mean_luma=%.1f non_black=%.1f%% color_buckets=%zu\n",
                        frame_ok_count_, pw, ph,
                        luma_sum / static_cast<double>(n),
                        100.0 * static_cast<double>(non_black) /
                            static_cast<double>(n),
                        unique);
            }
        }
#endif

        bool captured = true;
        if (capture_pixels && capture_width && capture_height) {
            captured = skia_surface_->read_current_rgba(*capture_pixels,
                                                        *capture_width,
                                                        *capture_height);
        }

        skia_surface_->end_frame();
        if (sync_before_present_)
            skia_surface_->wait_for_submitted_work();
        gpu_surface_->end_frame();
        // The end of an editor open, for a trace that compares editor stacks:
        // the first frame this host presents, whether content-first or from
        // the display link. Pairs with `editor_attach_begin`. A capture reads
        // the frame back for a screenshot and is not shown, so it is not one.
        if (!capture_pixels && !presented_) {
            presented_ = true;
            PULP_TRACE_INSTANT("render", "editor_first_present");
        }

        needs_repaint_.store(animating_frames_.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
        return captured;
    }

    static CVReturn display_link_callback(
        CVDisplayLinkRef, const CVTimeStamp*, const CVTimeStamp* output_time,
        CVOptionFlags, CVOptionFlags*, void* context)
    {
        auto* self = static_cast<MacGpuPluginViewHost*>(context);
        const double frame_time =
            pulp::view::mac_frame_timing::display_link_seconds(output_time);
        // Copy the liveness token so the atomic outlives a teardown that
        // races this callback.
        auto alive = self->alive_;
        if (!alive->load(std::memory_order_acquire)) return kCVReturnSuccess;

        // PULP_EMBED_GPU_FRAME_STAT — env-gated proof that the CVDisplayLink is
        // actually ticking in the embedded case. Logs every ~120 vsyncs.
#if PULP_DEV_BUILD
        if (std::getenv("PULP_EMBED_GPU_FRAME_STAT")) {
            int n = ++self->display_link_ticks_;
            if (n == 1 || (n % 120) == 0) {
                fprintf(stderr, "[plugin-gpu-host][dl] display-link tick=%d "
                                "needs_repaint=%d continuous=%d\n",
                        n,
                        self->needs_repaint_.load(std::memory_order_relaxed) ? 1 : 0,
                        self->continuous_frames_.load(std::memory_order_relaxed) ? 1 : 0);
            }
        }
#endif

        // Gate on the link thread — see should_dispatch_host_frame(). A vsync we
        // decline to dispatch is a vsync the pump never measures, so it is
        // recorded as a skip and the next real frame resumes at one nominal
        // frame instead of measuring the whole idle gap. Without that, an editor
        // that idles for 100 ms and is then hovered advances the hover animation
        // by 100 ms on its FIRST frame (an 80 ms fade never plays).
        if (pulp::view::should_dispatch_host_frame(
                self->frame_pump_,
                self->needs_repaint_.load(std::memory_order_relaxed),
                self->continuous_frames_.load(std::memory_order_relaxed),
                self->has_idle_callback_.load(std::memory_order_acquire))) {
            bool expected = false;
            if (!self->render_dispatch_queued_.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel,
                    std::memory_order_relaxed)) {
                return kCVReturnSuccess;  // a render is already queued this vsync
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                @autoreleasepool {
                    if (!alive->load(std::memory_order_acquire)) return;
                    // Release drag motion held since the last frame, BEFORE the
                    // idle pump and before the frame decision below.
                    //
                    // Before the idle pump: a JS rAF callback that reads pointer
                    // state must see THIS frame's position, not the previous one.
                    //
                    // Before the frame decision: a frame that decides not to
                    // paint must still release input, or latency grows without
                    // bound while the editor is visually idle.
                    //
                    // DETECTION — see the identical note in
                    // MacPluginViewHost::render_link_callback. The fail-safe
                    // makes a lost opt-in look correct and merely slow.
                    if (self->metal_view_ && ![self->metal_view_ coalescingPointerInput]) {
                        static std::once_flag warned_no_coalescing;
                        std::call_once(warned_no_coalescing, [] {
                            std::fprintf(stderr, "[plugin-gpu-host] pointer coalescing is OFF "
                                                 "while a frame driver is running — drag motion "
                                                 "will dispatch per event.\n");
                        });
                    }
                    [self->metal_view_ flushCoalescedPointerInput];
                    // The motion may have closed the editor, which frees `self`.
                    if (!alive->load(std::memory_order_acquire))
                        return;
                    // Copy the idle callback locally so running it can't free the
                    // std::function out from under its own call; pump idle
                    // (scripted poll: async results, timers, rAF) FIRST so any
                    // request_repaint it triggers is seen below.
                    std::function<void()> idle = self->idle_callback_;
                    if (idle) idle();
                    // Idle work can reentrantly close the editor → ~host flips
                    // alive=false and frees `self`. Re-check before touching ANY
                    // self member (parity with the CPU host's render_link_callback).
                    if (!alive->load(std::memory_order_acquire)) return;

                    // Paint in a LATER main-queue turn than the idle work. A
                    // host delivers geometry on this thread: an out-of-process
                    // AU host (AUHostingService) applies the size its window
                    // negotiated by sending it here, and the message waits
                    // behind whatever the idle pump is doing — typically the
                    // view-first document mount, hundreds of ms. Painting in
                    // the same turn presented the freshly mounted document at
                    // the size the view had BEFORE that queued resize, and the
                    // host showed it cropped into its smaller window until the
                    // next frame. Re-queueing behind the pending work lets that
                    // resize land first; the frame decision below then sees the
                    // host-negotiated size. Costs one main-queue hop per frame.
                    // render_dispatch_queued_ stays set across the hop, so the
                    // link does not queue a second tick meanwhile.
                    dispatch_async(dispatch_get_main_queue(), ^{
                        @autoreleasepool {
                            if (!alive->load(std::memory_order_acquire)) return;
                            self->paint_tick(frame_time);
                        }
                    });
                }
            });
        }
        return kCVReturnSuccess;
    }

    // The paint half of a display-link tick, one main-queue turn after its
    // idle half (see display_link_callback). Releases render_dispatch_queued_
    // on every path, so the link can queue the next tick.
    void paint_tick(double frame_time) {
        // Frame-tick focus reconciliation — the event-independent cadence
        // (see the identical note in MacPluginViewHost::render_link_callback).
        // Hands the DAW keyboard back the instant the pulp text-input slot
        // clears without a following key/mouse event (a failed/rejected
        // generation, a programmatic blur). Cheap + idempotent: syncKeyFocus
        // only touches first responder on a transition.
        if (metal_view_) [metal_view_ syncKeyFocus];
        // Before the tick, so the editor lays out the frame at the size the
        // processor was told about.
        deliver_pending_resize();

        const auto tick = pulp::view::begin_host_frame(
            &root_, frame_clock_, frame_pump_, frame_time,
            needs_repaint_.load(std::memory_order_relaxed));
        // begin_host_frame() runs the FrameClock activity channel
        // (clock.pump_activity) AFTER the needs_repaint_ snapshot above.
        // An activity probe can dirty the tree from there — the Forge
        // generation chrome rides that channel to drain build progress
        // into the view (request_repaint → repaint() → needs_repaint_).
        // That set is too late for `tick`, so fold it in or the frame it
        // dirtied waits a whole vsync (mid-generation progress lags a
        // frame behind every state change). render_frame() below resets
        // the flag, so it is not double-counted next tick.
        const bool dirtied_during_tick =
            needs_repaint_.load(std::memory_order_relaxed);
        if (!tick.should_render && !dirtied_during_tick) {
            continuous_frames_.store(false, std::memory_order_relaxed);
            render_dispatch_queued_.store(false, std::memory_order_release);
            return;
        }
        if (tick.should_render)
            pulp::view::advance_host_frame(&root_, frame_clock_, tick.dt);
        // The frame that moved content under a stationary pointer is
        // the only chance to update the cursor: AppKit re-asks on
        // pointer motion, never because the content moved.
        [metal_view_ refreshHoverCursor];
        if (tick.animating) {
            needs_repaint_.store(true, std::memory_order_relaxed);
        }
        // A tick that advanced only for a live clock subscriber, which nothing
        // dirtied, presents nothing: the drawable already shows these pixels.
        // The gate stays open so the subscribers keep ticking.
        if (!pulp::view::host_frame_composites(tick,
                                               needs_repaint_.load(std::memory_order_relaxed))) {
            continuous_frames_.store(tick.continuous, std::memory_order_relaxed);
            render_dispatch_queued_.store(false, std::memory_order_release);
            return;
        }
        only_first_frame_presented_ = false;
        render_frame();
        render_dispatch_queued_.store(false, std::memory_order_release);
    }

    // Called when the native NSView frame changed (e.g. AU host resize).
    // Guards re-entrancy: when *we* drove the change via set_size(), size_
    // already matches, so this is a no-op and never recurses through
    // set_size()'s own [metal_view_ setFrameSize:] call.
    void on_native_frame_changed(uint32_t w, uint32_t h) {
        if (w == size_.width && h == size_.height) return;
        if (w == 0 || h == 0) return;
        set_size(w, h);
        // A drag resizes the view per mouse move; the next frame tells the
        // processor once, with the last size. With no display link running
        // there is no next frame, so tell it now.
        pending_resize_.record(w, h);
        if (!display_link_.is_open()) {
            const Size delivered = size_;
            deliver_pending_resize();
            // A size the callback set was not presented while it ran.
            if (size_.width != delivered.width || size_.height != delivered.height)
                present_resize_before_first_link_frame();
        }
    }

    // Runs the host's resize callback for the last size recorded since the
    // previous frame (see PendingResize). A set_size() from inside the
    // callback is painted by the frame that is delivering it, not presented
    // on its own (see present_resize_before_first_link_frame).
    void deliver_pending_resize() {
        if (delivering_resize_)
            return;
        delivering_resize_ = true;
        pending_resize_.deliver([this](uint32_t w, uint32_t h) {
            if (resize_cb_)
                resize_cb_(w, h);
        });
        delivering_resize_ = false;
    }

    void handle_window_change() {
        if (metal_view_.window) {
            // The surfaces were configured in the constructor, before the view
            // had a window, from the main screen's scale; the window's own
            // backing scale is the one to draw at. Joining a window does not
            // always send viewDidChangeBackingProperties.
            sync_backing_scale();
            // The frame presented here is the current one: the display link
            // need not draw it again.
            const bool presented =
                first_frame_pending_ && !presented_ && present_pending_first_frame();
            start_display_link();
            if (!presented)
                needs_repaint_.store(true, std::memory_order_relaxed);
        } else {
            stop_display_link();
        }
    }

    // Take the window's backing scale when the surfaces were configured at
    // another one, and resize them now, so no frame is drawn, and no drawable
    // allocated, at the old scale. Compared with the surfaces' own scale, not
    // the layer's: AppKit can update the layer's contentsScale itself as the
    // view joins the window, without the host hearing about it.
    // The scale the surfaces should be at: the window's once the view has
    // one, else the layer's.
    CGFloat target_scale() const {
        NSWindow* window = metal_view_.window;
        return window ? window.backingScaleFactor : metal_view_.metalLayer.contentsScale;
    }

    void sync_backing_scale() {
        CAMetalLayer* layer = metal_view_.metalLayer;
        NSWindow* window = metal_view_.window;
        if (!layer || !window)
            return;
        const CGFloat scale = window.backingScaleFactor;
        if (!(scale > 0.0) || scale == surface_scale_)
            return;
        layer.contentsScale = scale;
        set_size(size_.width, size_.height);
    }

    void handle_backing_change() {
        // The view already updated its layer's contentsScale; re-sync the
        // surfaces at the new scale, which the next frame configures (and so
        // sets the drawable size), and re-arm a paint.
        set_size(size_.width, size_.height);
    }

    void start_display_link() {
        if (display_link_.is_open()) {
            // Already running; just make sure it's bound to the current screen.
            bind_to_window_screen();
            return;
        }
        // A frame driver is now running, so drag motion may be HELD until the
        // next presented frame. The opt-in belongs to "a driver is running",
        // not to this function — see the flush in display_link_callback, which
        // is the only thing that releases it.
        [metal_view_ setCoalescePointerInput:YES];
        display_link_.open(display_link_callback, this);
        bind_to_window_screen();
        display_link_.resume();
        frame_pump_.suspend();  // the editor was not being pumped: next frame is a resume
    }

    // Bind the display link to the screen the embedded view is actually on,
    // so we render at that display's vsync (the host window may live on a
    // secondary monitor), and re-seed the pump's nominal (first-frame / wake)
    // interval from THAT display — 1/120 on ProMotion, not an assumed 1/60.
    // Seeding lives here, not in start_display_link(), because the editor can be
    // dragged to a display with a different refresh rate while the link runs.
    void bind_to_window_screen() {
        if (!display_link_.is_open()) return;
        NSScreen* screen = metal_view_.window ? metal_view_.window.screen : nil;
        if (!screen) screen = [NSScreen mainScreen];
        NSNumber* num = screen.deviceDescription[@"NSScreenNumber"];
        if (num) {
            display_link_.bind_to_display((CGDirectDisplayID)num.unsignedIntValue);
        }
        if (const float nominal = display_link_.nominal_dt(); nominal > 0.0f) {
            frame_pump_.set_nominal_dt(nominal);
        }
    }

    void stop_display_link() {
        // Clear the opt-in (which flushes) BEFORE the link stops, so held
        // motion is delivered by something that is still running and a later
        // sample takes the immediate fail-safe path instead of joining a batch
        // nobody is left to release.
        [metal_view_ setCoalescePointerInput:NO];
        frame_pump_.suspend();
        display_link_.stop();
    }

    // The widget/CSS animation walk lives in shared code
    // (pulp::view::advance_host_frame → advance_widget_animations), driven from
    // display_link_callback via begin_host_frame(). The continuous-frame
    // predicate is the shared pulp::view::needs_continuous_frames().
};

} // namespace pulp::view (close GPU class block)

#endif // PULP_VIEW_MAC_GPU_HOST

namespace pulp::view { // reopen for factory functions

// ── Factory ──────────────────────────────────────────────────────────────────

std::unique_ptr<PluginViewHost> PluginViewHost::create(View& root, Size size) {
    auto host = std::make_unique<MacPluginViewHost>(root, size);
    root.set_plugin_view_host(host.get());
    return host;
}

std::unique_ptr<PluginViewHost> PluginViewHost::create(View& root, const Options& options) {
#if PULP_VIEW_MAC_GPU_HOST
    if (options.use_gpu) {
        auto host = std::make_unique<MacGpuPluginViewHost>(root, options.size,
                                                           options.background_rgb);
        if (host->is_gpu_backed()) {
            root.set_plugin_view_host(host.get());
            return host;
        }
        // GPU init failed (no Dawn/Metal adapter in this host process) — fall
        // back to the CoreGraphics host so the editor never disappears.
        // The adapter's runtime scream-guard logs the mismatch loudly.
        host.reset();
    }
#else
    // A lite editor binary has no GPU host to give; say so once and open the
    // CoreGraphics host, so the editor still appears.
    if (options.use_gpu)
        detail::note_lite_host_gpu_request();
#endif
    auto host = std::make_unique<MacPluginViewHost>(root, options.size,
                                                    options.background_rgb);
    root.set_plugin_view_host(host.get());
    return host;
}

} // namespace pulp::view

#endif // TARGET_OS_OSX
