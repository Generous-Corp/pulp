// Per-binary-unique ObjC class names (see header).
#include "pulp_mac_objc_names.h"
// window_host_mac_geometry.mm — geometry, coordinate, and event-
// translation helpers extracted from window_host_mac.mm.
//
// These are free functions / former file-local statics
// that do NOT touch PulpView ivars or any Obj-C instance state — pure
// coordinate math, NSEvent→Pulp event translation, View tree walks, and
// NSWindow / NSView configuration. The PulpView @implementation block,
// its ivars, and its category/delegate methods stay in
// window_host_mac.mm.
//
// Declarations: window_host_mac_internal.hpp (private; not in any
// public include tree). Only consumed by window_host_mac.mm.

#include "window_host_mac_internal.hpp"

#include <TargetConditionals.h>
#if TARGET_OS_OSX

#include <pulp/view/view.hpp>
#include <pulp/view/pointer_dispatch.hpp>  // should_yield_to_gesture
#include <pulp/view/ui_components.hpp>  // ScrollView (scroll-offset in to_local)
#include <pulp/view/widgets.hpp>
#include <pulp/view/modal.hpp>
#include <pulp/view/window_host.hpp>
#include <pulp/view/window_manager.hpp>

#import <Cocoa/Cocoa.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

// ── Cursor hide/unhide balance ───────────────────────────────────────────────
// NSCursor hide/unhide calls are reference-counted by AppKit, so we must track
// our own hidden state and always unhide before setting a different cursor.
bool s_cursor_hidden = false;

// ── Diagonal resize cursor ───────────────────────────────────────────────────
// AppKit exposes no PUBLIC diagonal corner-resize cursor, but NSCursor carries
// the private `_windowResizeNorthWestSouthEastCursor` (↖↘) and
// `_windowResizeNorthEastSouthWestCursor` (↗↙) selectors that NSWindow itself
// uses for corner resizing. We reach them via respondsToSelector so a future
// SDK that renames/removes them degrades to a crosshair instead of crashing.
// `nwse == YES` → the ↖↘ (TL/BR) variant; NO → the ↗↙ (TR/BL) variant.
NSCursor* diagonal_resize_cursor(BOOL nwse) {
    SEL sel = nwse
        ? NSSelectorFromString(@"_windowResizeNorthWestSouthEastCursor")
        : NSSelectorFromString(@"_windowResizeNorthEastSouthWestCursor");
    if ([NSCursor respondsToSelector:sel]) {
        id cur = [NSCursor performSelector:sel];
        if ([cur isKindOfClass:[NSCursor class]]) return (NSCursor*)cur;
    }
    return [NSCursor crosshairCursor];
}

}  // namespace

namespace pulp::view::mac_geometry {

void set_ns_cursor_hidden(bool hidden) {
    if (hidden) {
        if (!s_cursor_hidden) {
            [NSCursor hide];
            s_cursor_hidden = true;
        }
    } else if (s_cursor_hidden) {
        [NSCursor unhide];
        s_cursor_hidden = false;
    }
}

void set_ns_cursor_for_style(pulp::view::View::CursorStyle style) {
    // Unhide cursor before switching to any non-invisible style
    if (style != pulp::view::View::CursorStyle::invisible) set_ns_cursor_hidden(false);
    switch (style) {
        case pulp::view::View::CursorStyle::pointer:
            [[NSCursor pointingHandCursor] set]; break;
        case pulp::view::View::CursorStyle::crosshair:
            [[NSCursor crosshairCursor] set]; break;
        case pulp::view::View::CursorStyle::text:
            [[NSCursor IBeamCursor] set]; break;
        case pulp::view::View::CursorStyle::grab:
            [[NSCursor openHandCursor] set]; break;
        case pulp::view::View::CursorStyle::grabbing:
            [[NSCursor closedHandCursor] set]; break;
        case pulp::view::View::CursorStyle::not_allowed:
            [[NSCursor operationNotAllowedCursor] set]; break;
        case pulp::view::View::CursorStyle::invisible:
            set_ns_cursor_hidden(true);
            break;
        case pulp::view::View::CursorStyle::horizontal_resize:
            [[NSCursor resizeLeftRightCursor] set]; break;
        case pulp::view::View::CursorStyle::vertical_resize:
            [[NSCursor resizeUpDownCursor] set]; break;
        case pulp::view::View::CursorStyle::top_left_resize:
        case pulp::view::View::CursorStyle::bottom_right_resize:
            // Proper diagonal ↖↘ resize cursor. AppKit ships no public diagonal
            // resize cursor, but the private
            // `_windowResizeNorthWestSouthEastCursor` selector
            // is the standard NSWindow corner-resize arrow.
            // Guard with respondsToSelector and fall back to
            // crosshair if the (undocumented) symbol is gone.
            [diagonal_resize_cursor(YES) set]; break;
        case pulp::view::View::CursorStyle::top_right_resize:
        case pulp::view::View::CursorStyle::bottom_left_resize:
            // Proper diagonal ↗↙
            // resize cursor (private
            // `_windowResizeNorthEastSouthWestCursor`).
            [diagonal_resize_cursor(NO) set]; break;
        case pulp::view::View::CursorStyle::multi_directional_resize:
            [[NSCursor openHandCursor] set]; break;
        // CSS cursor keywords with native NSCursor backings.
        //   alias → dragLinkCursor (macOS 10.6+).
        //   copy → dragCopyCursor (macOS 10.6+).
        //   zoom-in / zoom-out → zoomInCursor / zoomOutCursor
        //     (macOS 10.15+; defensive respondsToSelector
        //     check in case the symbol is weak-linked or
        //     unavailable on the runtime OS).
        //   context-menu → contextualMenuCursor (macOS 10.6+).
        case pulp::view::View::CursorStyle::alias:
            [[NSCursor dragLinkCursor] set]; break;
        case pulp::view::View::CursorStyle::copy:
            [[NSCursor dragCopyCursor] set]; break;
        case pulp::view::View::CursorStyle::zoom_in:
            if ([NSCursor respondsToSelector:@selector(zoomInCursor)]) {
                [[NSCursor performSelector:@selector(zoomInCursor)] set];
            } else {
                [[NSCursor arrowCursor] set];
            }
            break;
        case pulp::view::View::CursorStyle::zoom_out:
            if ([NSCursor respondsToSelector:@selector(zoomOutCursor)]) {
                [[NSCursor performSelector:@selector(zoomOutCursor)] set];
            } else {
                [[NSCursor arrowCursor] set];
            }
            break;
        case pulp::view::View::CursorStyle::context_menu:
            [[NSCursor contextualMenuCursor] set]; break;
        default:
            [[NSCursor arrowCursor] set]; break;
    }
}

void request_app_close(NSWindow* window) {
    NSWindow* target = window != nil ? window : [NSApp keyWindow];
    if (target == nil) target = [NSApp mainWindow];
    if (target != nil) {
        [target performClose:nil];
    } else {
        [NSApp stop:nil];
    }
}

uint16_t modifiers_from_ns_flags(NSEventModifierFlags flags) {
    uint16_t m = 0;
    if (flags & NSEventModifierFlagShift)   m |= pulp::view::kModShift;
    if (flags & NSEventModifierFlagControl) m |= pulp::view::kModCtrl;
    if (flags & NSEventModifierFlagOption)  m |= pulp::view::kModAlt;
    if (flags & NSEventModifierFlagCommand) m |= pulp::view::kModCmd;
    return m;
}

bool mac_should_yield_to_gesture(pulp::view::View* root,
                                 pulp::view::Point pt,
                                 NSEvent* event,
                                 pulp::view::MousePhase phase,
                                 bool is_down) {
    if (!root) return false;
    pulp::view::MouseEvent gesture_event;
    gesture_event.position = pt;
    gesture_event.window_position = pt;
    gesture_event.button = pulp::view::MouseButton::left;
    gesture_event.modifiers = modifiers_from_ns_flags(event.modifierFlags);
    gesture_event.is_down = is_down;
    gesture_event.phase = phase;
    gesture_event.click_count = static_cast<int>(event.clickCount);
    return pulp::view::should_yield_to_gesture(*root, gesture_event);
}

pulp::view::Point to_local(pulp::view::Point pos, pulp::view::View* target, pulp::view::View* root) {
    // pulp-internal #69 — convert window-space `pos` into `target`'s
    // local-pre-scale coordinates, accounting for any ancestor's
    // set_scale transform. The forward render chain is:
    //   visual_pos = sum over ancestors A of (A.bounds * scale_chain_above_A)
    //              + (target_local * scale_chain_above_target)
    // Inverse: walk root→target, peel off each ancestor's offset
    // (scaled by the chain above it), then divide the residual by the
    // final scale_chain to get target-local coords.
    std::vector<pulp::view::View*> chain;
    for (auto* v = target; v && v != root; v = v->parent()) chain.push_back(v);
    // chain is target..root_child. Reverse to root_child..target.
    std::reverse(chain.begin(), chain.end());
    auto local = pos;
    float scale_chain = 1.0f;  // accumulated scale from root down to current ancestor
    // `pos` is already in root-local space, so root's own bounds offset is NOT
    // subtracted — but if root itself is a ScrollView it still paints its
    // children shifted by -scroll (and ScrollView::hit_test adds +scroll), so
    // peel that off here too. Missing this is why dragging a widget jumped once
    // the page (a root ScrollView, as in the Ink & Signal showcase) was
    // scrolled: hit_test found the right target but the dispatched local
    // coordinate was off by the scroll amount.
    if (auto* root_sv = dynamic_cast<pulp::view::ScrollView*>(root)) {
        local.x += root_sv->scroll_x();
        local.y += root_sv->scroll_y();
    }
    for (auto* v : chain) {
        local.x -= v->bounds().x * scale_chain;
        local.y -= v->bounds().y * scale_chain;
        scale_chain *= v->scale();
        // A ScrollView paints its children shifted by -scroll; undo that here
        // so the dispatched local coordinate matches what ScrollView::hit_test
        // (which adds +scroll) used to find the target. Without this, dragging
        // a widget inside a SCROLLED ScrollView landed at the wrong value
        // ("jump"/"can't adjust") — the bug only showed once you scrolled.
        if (auto* sv = dynamic_cast<pulp::view::ScrollView*>(v)) {
            local.x += sv->scroll_x() * scale_chain;
            local.y += sv->scroll_y() * scale_chain;
        }
    }
    if (scale_chain != 0.0f && scale_chain != 1.0f) {
        local.x /= scale_chain;
        local.y /= scale_chain;
    }
    return local;
}

// pulp #992 — confirm a cached View* is still attached to the live tree
// before any dereference. Walks `root` and compares pointers only, so it's
// safe to call with `needle` pointing into freed memory. Returns false if
// `needle` was unparented or destroyed between the cached capture (e.g. at
// mouseDown) and the next event (e.g. mouseUp). Does NOT detect the ABA
// case where memory was freed and reused at the same address — see #992
// follow-up issue if profiling shows that's hit; for now a tree walk
// catches the React-unmount-during-click pattern that actually crashes.
bool view_is_in_tree(pulp::view::View* needle, pulp::view::View* root) {
    if (!needle || !root) return false;
    if (needle == root) return true;
    for (size_t i = 0; i < root->child_count(); ++i) {
        if (view_is_in_tree(needle, root->child_at(i))) return true;
    }
    return false;
}

pulp::view::KeyCode key_code_from_ns(unsigned short code) {
    using KC = pulp::view::KeyCode;
    switch (code) {
        case 0: return KC::a; case 1: return KC::s; case 2: return KC::d;
        case 3: return KC::f; case 4: return KC::h; case 5: return KC::g;
        case 6: return KC::z; case 7: return KC::x; case 8: return KC::c;
        case 9: return KC::v; case 11: return KC::b; case 12: return KC::q;
        case 13: return KC::w; case 14: return KC::e; case 15: return KC::r;
        case 16: return KC::y; case 17: return KC::t; case 31: return KC::o;
        case 32: return KC::u; case 34: return KC::i; case 35: return KC::p;
        case 37: return KC::l; case 38: return KC::j; case 40: return KC::k;
        case 45: return KC::n; case 46: return KC::m;
        // Number row (ANSI virtual keycodes) — needed for the Musical Typing
        // Keyboard's 1/2 pitch-bend + 3–8 modulation keys; without these they
        // arrive as `unknown` and the controls only respond to mouse clicks.
        case 18: return KC::num1; case 19: return KC::num2; case 20: return KC::num3;
        case 21: return KC::num4; case 23: return KC::num5; case 22: return KC::num6;
        case 26: return KC::num7; case 28: return KC::num8; case 25: return KC::num9;
        case 29: return KC::num0;
        // Musical Typing's two top keys past `p` (semitones 16/17). Without these
        // `;` (kVK_ANSI_Semicolon=41) and `'` (kVK_ANSI_Quote=39) arrive as
        // `unknown`, so the physical keys never trigger their on-screen slices.
        case 41: return KC::semicolon; case 39: return KC::apostrophe;
        // kVK_ANSI_Comma=43 — the open-settings chord (Cmd/Ctrl+,) needs the
        // key nameable or the chord arrives as `unknown` and no binding matches.
        case 43: return static_cast<KC>(',');
        case 36: return KC::enter; case 53: return KC::escape;
        case 48: return KC::tab; case 51: return KC::backspace;
        case 117: return KC::delete_;
        case 123: return KC::left; case 124: return KC::right;
        case 125: return KC::down; case 126: return KC::up;
        case 115: return KC::home; case 119: return KC::end_;
        case 116:
            return KC::page_up;
        case 121:
            return KC::page_down;
        case 49: return KC::space;
        // Function keys (kVK_F1..kVK_F12); the virtual keycodes are not in order.
        case 122:
            return KC::f1;
        case 120:
            return KC::f2;
        case 99:
            return KC::f3;
        case 118:
            return KC::f4;
        case 96:
            return KC::f5;
        case 97:
            return KC::f6;
        case 98:
            return KC::f7;
        case 100:
            return KC::f8;
        case 101:
            return KC::f9;
        case 109:
            return KC::f10;
        case 103:
            return KC::f11;
        case 111:
            return KC::f12;
        default: return KC::unknown;
    }
}

void configure_window_type(NSWindow* window, const pulp::view::WindowOptions& options) {
    if (!options.window_type) return;

    using pulp::view::WindowType;
    WindowType type = *options.window_type;

    switch (type) {
        case WindowType::palette:
            // Floating palette: stays above main windows, no taskbar entry
            [window setLevel:NSFloatingWindowLevel];
            [window setHidesOnDeactivate:YES];
            [window setCollectionBehavior:
                NSWindowCollectionBehaviorTransient |
                NSWindowCollectionBehaviorFullScreenAuxiliary];
            break;

        case WindowType::inspector:
            // Inspector: floating, resizable, auxiliary panel
            [window setLevel:NSFloatingWindowLevel];
            [window setHidesOnDeactivate:YES];
            [window setCollectionBehavior:
                NSWindowCollectionBehaviorFullScreenAuxiliary];
            break;

        case WindowType::popup:
            // Popup: above everything, auto-dismiss expected by caller
            [window setLevel:NSPopUpMenuWindowLevel];
            [window setHidesOnDeactivate:YES];
            [window setCollectionBehavior:NSWindowCollectionBehaviorTransient];
            break;

        case WindowType::dialog:
            // Dialog: modal window level, centered
            [window setLevel:NSModalPanelWindowLevel];
            [window center];
            break;

        case WindowType::main:
            // Main: default behavior, no special configuration
            break;
    }

    // Set parent-child relationship if a parent handle was provided
    if (options.parent_native_handle) {
        NSWindow* parent = (__bridge NSWindow*)options.parent_native_handle;
        [parent addChildWindow:window ordered:NSWindowAbove];
    }
}

NSWindow* create_configured_window(const pulp::view::WindowOptions& options) {
    NSRect frame = NSMakeRect(100, 100, options.width, options.height);
    NSWindowStyleMask style = NSWindowStyleMaskTitled
        | NSWindowStyleMaskClosable
        | NSWindowStyleMaskMiniaturizable;
    if (options.resizable)
        style |= NSWindowStyleMaskResizable;

    NSWindow* window = [[NSWindow alloc] initWithContentRect:frame
                                        styleMask:style
                                        backing:NSBackingStoreBuffered
                                        defer:NO];
    [window setReleasedWhenClosed:NO];
    [window setTitle:[NSString stringWithUTF8String:options.title.c_str()]];

    // Apply multi-window type configuration.
    configure_window_type(window, options);

    if (options.min_width > 0 || options.min_height > 0)
        [window setContentMinSize:NSMakeSize(options.min_width, options.min_height)];

    // NSWindow leaves mouse-moved delivery OFF, and -[NSWindow sendEvent:]
    // DROPS NSEventTypeMouseMoved while it is — the event never reaches the
    // content view's -mouseMoved:.
    //
    // Scope, precisely: this gates the sendEvent: route ONLY. Real pointer
    // motion over an NSTrackingArea carrying NSTrackingMouseMoved reaches the
    // area's owner whether or not this flag is set (measured on a live
    // MacGpuWindowHost with the flag pinned NO). So this is NOT what makes
    // ordinary hover work — it is what makes a move PUSHED THROUGH sendEvent:
    // work: a synthesized event, and any window that has no tracking area
    // covering the point.
    //
    // Only the CPU host used to opt in, for no reason anyone recorded. Both
    // window hosts back onto this factory, so the opt-in belongs here rather
    // than in one of them.
    [window setAcceptsMouseMovedEvents:YES];

    // Test runs present into a transparent, click-through window.
    pulp::platform::make_window_invisible_for_test(window);

    return window;
}

void position_window_beside(NSWindow* window, NSWindow* other_window) {
    if (!window || !other_window) return;

    auto other_frame = [other_window frame];
    auto screen_frame = [[other_window screen] visibleFrame];
    auto my_size = [window frame].size;

    // Align top of this window with the top of the other (macOS origin is
    // bottom-left), then clamp vertically to the screen.
    CGFloat target_y = other_frame.origin.y + other_frame.size.height - my_size.height;
    CGFloat screen_bottom = screen_frame.origin.y;
    CGFloat screen_top = screen_frame.origin.y + screen_frame.size.height;
    if (target_y + my_size.height > screen_top) target_y = screen_top - my_size.height;
    if (target_y < screen_bottom) target_y = screen_bottom;

    // Try the right side first; fall back to the left when it would overflow.
    CGFloat right_x = other_frame.origin.x + other_frame.size.width + 8;
    if (right_x + my_size.width <= screen_frame.origin.x + screen_frame.size.width) {
        [window setFrameOrigin:NSMakePoint(right_x, target_y)];
    } else {
        CGFloat left_x = other_frame.origin.x - my_size.width - 8;
        [window setFrameOrigin:NSMakePoint(std::max(left_x, screen_frame.origin.x), target_y)];
    }
}

void detach_and_close_window(NSWindow* window) {
    if (!window) return;
    [window setDelegate:nil];
    [window setReleasedWhenClosed:NO];
    [window close];
}

void release_closed_host_window(NSWindow* window, NSView* content_view, id delegate) {
    @autoreleasepool {
        [window setContentView:nil];
    }
#if !__has_feature(objc_arc)
    [content_view release];
    [window release];
    [delegate release];
#endif
}

NSRect child_view_frame_in_host(NSView* container,
                                float x,
                                float y,
                                float width,
                                float height) {
    if (!container) {
        return NSZeroRect;
    }

    const auto bounds = container.bounds;
    const CGFloat clipped_width = std::max<CGFloat>(0.0, width);
    const CGFloat clipped_height = std::max<CGFloat>(0.0, height);
    const CGFloat cocoa_y = container.isFlipped
        ? y
        : NSHeight(bounds) - y - clipped_height;
    return NSMakeRect(x, cocoa_y, clipped_width, clipped_height);
}

bool attach_child_view_to_host(NSView* container,
                               void* child_view_handle,
                               float x,
                               float y,
                               float width,
                               float height) {
    if (!container || !child_view_handle) {
        return false;
    }

    NSView* child = (__bridge NSView*) child_view_handle;
    if (!child) {
        return false;
    }

    if (child.superview && child.superview != container) {
        [child removeFromSuperview];
    }

    [child setFrame:child_view_frame_in_host(container, x, y, width, height)];

    if (child.superview != container) {
        [container addSubview:child];
    }

    [child setHidden:NO];
    return true;
}

bool set_child_view_bounds_in_host(NSView* container,
                                   void* child_view_handle,
                                   float x,
                                   float y,
                                   float width,
                                   float height) {
    if (!container || !child_view_handle) {
        return false;
    }

    NSView* child = (__bridge NSView*) child_view_handle;
    if (!child || child.superview != container) {
        return false;
    }

    [child setFrame:child_view_frame_in_host(container, x, y, width, height)];
    return true;
}

bool native_child_owns_window_point(NSView* container, NSPoint window_point) {
    if (!container) {
        return false;
    }
    for (NSView* child in container.subviews) {
        if (child.isHidden || child.alphaValue <= 0.0) {
            continue;
        }
        const NSPoint in_child = [child convertPoint:window_point fromView:nil];
        if ([child mouse:in_child inRect:child.bounds]) {
            return true;
        }
    }
    return false;
}

void detach_child_view_from_host(NSView* container, void* child_view_handle) {
    if (!container || !child_view_handle) {
        return;
    }

    NSView* child = (__bridge NSView*) child_view_handle;
    if (child && child.superview == container) {
        [child removeFromSuperview];
    }
}

bool clip_child_view_in_host(NSView* container,
                             void* child_view_handle,
                             bool has_clip,
                             float x,
                             float y,
                             float width,
                             float height) {
    if (!container || !child_view_handle) {
        return false;
    }

    NSView* child = (__bridge NSView*) child_view_handle;
    if (!child || child.superview != container) {
        return false;
    }

    child.wantsLayer = YES;
    CALayer* layer = child.layer;
    if (!layer) {
        return false;
    }

    if (!has_clip) {
        layer.mask = nil;
        return true;
    }

    // Mask geometry lives in the child layer's coordinate space. A non-flipped
    // NSView's layer is bottom-left origin, so convert the top-left local clip;
    // a flipped view (e.g. WKWebView) already matches top-left.
    const CGFloat child_h = child.bounds.size.height;
    const CGFloat mask_y = child.isFlipped ? y : (child_h - (y + height));

    CALayer* mask = layer.mask;
    if (!mask) {
        mask = [CALayer layer];
        mask.backgroundColor = [NSColor blackColor].CGColor;  // opaque = visible
    }
    mask.frame = NSMakeRect(x, mask_y, std::max<CGFloat>(0.0, width),
                            std::max<CGFloat>(0.0, height));
    layer.mask = mask;
    return true;
}

}  // namespace pulp::view::mac_geometry

// ── PULP_TEST_POINTER_DRAG parsing ───────────────────────────────────────────
//
// Syntax, accepted spellings, and the normalized-coordinate convention are
// documented on the declaration in window_host_mac_internal.hpp. Kept a free
// function so it is reachable from a plain Catch2 test: nothing about parsing
// an env var needs an NSWindow, and the drive it feeds cannot be unit-tested.

namespace pulp::view::mac_test_drag {
namespace {

// Read one comma-separated field. Advances `cursor` past the delimiter.
// Returns false on a malformed/absent field or trailing garbage inside it.
bool take_field(const char*& cursor, double& out, bool& more) {
    if (*cursor == '\0')
        return false;
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(cursor, &end);
    if (end == cursor || errno == ERANGE || !std::isfinite(value))
        return false;
    if (*end == ',') {
        more = true;
        cursor = end + 1;
    } else if (*end == '\0') {
        more = false;
        cursor = end;
    } else {
        return false; // e.g. "0.5x": refuse rather than accept a prefix
    }
    out = value;
    return true;
}

bool is_unit(double v) {
    return v >= 0.0 && v <= 1.0;
}

// Whole positive integers only: "180" yes, "180.5" / "0" / "-3" no.
bool as_count(double v, int max, int& out) {
    if (!(v >= 1.0 && v <= static_cast<double>(max)))
        return false;
    if (v != std::floor(v))
        return false;
    out = static_cast<int>(v);
    return true;
}

} // namespace

Spec parse_test_pointer_drag(const char* env) {
    Spec spec{};
    if (env == nullptr)
        return spec;

    // The two legacy spellings keep their exact historical matching rules:
    // they anchor every measurement taken before the rect form existed, so
    // neither the accepted strings nor the sample paths may move.
    if (std::strcmp(env, "minimap") == 0) {
        spec.mode = Mode::minimap;
        return spec;
    }
    constexpr char kRectPrefix[] = "rect:";
    constexpr size_t kRectPrefixLen = sizeof(kRectPrefix) - 1;
    if (std::strncmp(env, kRectPrefix, kRectPrefixLen) == 0) {
        const char* cursor = env + kRectPrefixLen;
        double field[6] = {};
        bool more = false;
        size_t count = 0;
        for (; count < 6; ++count) {
            if (!take_field(cursor, field[count], more))
                return Spec{};
            if (!more) {
                ++count;
                break;
            }
        }
        if (more)
            return Spec{}; // more than six fields
        if (count != 5 && count != 6)
            return Spec{};
        for (size_t i = 0; i < 4; ++i)
            if (!is_unit(field[i]))
                return Spec{};
        int samples = 0;
        if (!as_count(field[4], 100000, samples))
            return Spec{};
        int repeats = 1;
        if (count == 6 && !as_count(field[5], 1000, repeats))
            return Spec{};
        spec.mode = Mode::rect;
        spec.x0 = field[0];
        spec.y0 = field[1];
        spec.x1 = field[2];
        spec.y1 = field[3];
        spec.samples = samples;
        spec.repeats = repeats;
        return spec;
    }
    if (env[0] == '1')
        spec.mode = Mode::bands;
    return spec;
}

} // namespace pulp::view::mac_test_drag

#endif  // TARGET_OS_OSX
