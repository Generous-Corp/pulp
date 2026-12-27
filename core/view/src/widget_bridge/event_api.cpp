// widget_bridge/event_api.cpp - event registrations for WidgetBridge, the key
// and document events that reach every live bridge, and native messages.

#include <pulp/view/widget_bridge.hpp>
#include "api_registry.hpp"
#include "bridge_dispatch.hpp"
#include "../pointer_dispatch_internal.hpp"
#include <pulp/view/pointer_dispatch.hpp>

#include <pulp/view/gesture.hpp>
#include <pulp/view/input_events.hpp>
#include <pulp/view/view_lifecycle.hpp>
#include <pulp/platform/popup_menu.hpp>
#include <pulp/runtime/log.hpp>

#include <choc/text/choc_JSON.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace pulp::view {

namespace {

Point local_to_root(const View* view, Point point) {
    for (auto* cur = view; cur; cur = cur->parent()) {
        point.x += cur->bounds().x;
        point.y += cur->bounds().y;
    }
    return point;
}

std::string point_payload(const View* owner, Point local) {
    const Point root = local_to_root(owner, local);
    return "clientX:" + std::to_string(root.x) + "," +
           "clientY:" + std::to_string(root.y) + "," +
           "offsetX:" + std::to_string(local.x) + "," +
           "offsetY:" + std::to_string(local.y);
}

// `,__pulpWheelBoundary:"<id>"` while the wheel being dispatched resolved
// inside an open overlay, else nothing. __dispatch__ hands it to the DOM
// bubble, which then stops at that element (overlay containment).
std::string wheel_boundary_member() {
    const auto* id = detail::wheel_boundary_id();
    if (!id) return {};
    return ",__pulpWheelBoundary:" + js_string_literal(*id);
}

std::string wheel_payload(const MouseEvent& event) {
    return std::string{"{"} +
           "deltaX:" + std::to_string(event.scroll_delta_x) + "," +
           "deltaY:" + std::to_string(event.scroll_delta_y) + "," +
           "clientX:" + std::to_string(event.window_position.x) + "," +
           "clientY:" + std::to_string(event.window_position.y) + "," +
           "ctrlKey:" + (event.isCtrlDown() ? "true" : "false") + "," +
           "shiftKey:" + (event.isShiftDown() ? "true" : "false") + "," +
           "altKey:" + (event.isAltDown() ? "true" : "false") + "," +
           "metaKey:" + ((event.isCmdDown() || event.isMetaDown())
                              ? "true" : "false") +
           wheel_boundary_member() +
           "}";
}

std::string pointer_payload(const MouseEvent& event, bool moving) {
    int button = 0;
    switch (event.button) {
        case MouseButton::left:   button = 0; break;
        case MouseButton::middle: button = 1; break;
        case MouseButton::right:  button = 2; break;
        case MouseButton::none:   button = 0; break;
    }
    return std::string{"{"} +
           "__pulpDispatchToken:" +
               std::to_string(detail::dom_pointer_token()) + "," +
           "clientX:" + std::to_string(event.window_position.x) + "," +
           "clientY:" + std::to_string(event.window_position.y) + "," +
           "offsetX:" + std::to_string(event.position.x) + "," +
           "offsetY:" + std::to_string(event.position.y) + "," +
           "pointerId:" + std::to_string(event.pointer_id) + "," +
           "pointerType:'" + std::string(event.pointerTypeString()) + "'," +
           "isPrimary:" + (event.isPrimary() ? "true" : "false") + "," +
           "pressure:" + std::to_string(event.pressure) + "," +
           "altitudeAngle:" + std::to_string(event.altitude_angle) + "," +
           "azimuthAngle:" + std::to_string(event.azimuth_angle) + "," +
           "button:" + std::to_string(button) + "," +
           // DOM `buttons` is "is a button held right now", which is exactly
           // what is_down carries: true through press and drag, false on a
           // hover and on release. It used to be read off `moving`, which
           // reported 1 for a plain hover — the exact bit a script tests to
           // tell "dragging" from "hovering" (grabbing vs grab) — and 0 on
           // pointerdown, where a button demonstrably IS held.
           "buttons:" + (event.is_down ? "1" : "0") + "," +
           "ctrlKey:" + (event.isCtrlDown() ? "true" : "false") + "," +
           "shiftKey:" + (event.isShiftDown() ? "true" : "false") + "," +
           "altKey:" + (event.isAltDown() ? "true" : "false") + "," +
           "metaKey:" + ((event.isCmdDown() || event.isMetaDown())
                              ? "true" : "false") +
           "}";
}

void dispatch_gesture_js(const std::shared_ptr<BridgeCallbackState>& alive,
                         ScriptEngine* engine,
                         const std::string& id,
                         const std::string& event_name,
                         const std::string& data) {
    dispatch_event(alive, engine, id, event_name, "{" + data + "}");
}

} // namespace

void BridgeRegistrars::register_hover_event_api(WidgetBridge& self) {
    BridgeApiContext api{self.engine_};

    // registerHover(id) - enables "mouseenter"/"mouseleave" JS callbacks (CSS :hover).
    register_bridge_function(api, "registerHover", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end()) {
            auto alive = self.callback_alive_;
            auto* engine = &self.engine_;
            it->second->on_hover_enter = [alive, engine, id]() {
                BridgeCallbackScope scope(alive);
                dispatch_event(alive, engine, id, "mouseenter", "0");
            };
            it->second->on_hover_leave = [alive, engine, id]() {
                BridgeCallbackScope scope(alive);
                dispatch_event(alive, engine, id, "mouseleave", "0");
            };
        }
        return choc::value::Value();
    });
}

void BridgeRegistrars::register_pointer_event_api(WidgetBridge& self) {
    BridgeApiContext api{self.engine_};

    // registerClick(id) - enables "click" event dispatch for any widget.
    register_bridge_function(api, "registerClick", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end()) {
            auto alive = self.callback_alive_;
            auto* engine = &self.engine_;
            it->second->on_click = [alive, engine, id]() {
                BridgeCallbackScope scope(alive);
                dispatch_event(alive, engine, id, "click", "0");
            };
        }
        return choc::value::Value();
    });

    // claimOverlay(id, consume, parentId, anchorId) / releaseOverlay(id) -
    // generalized overlay click routing.
    //
    // `anchorId` names the control that OPENED this overlay. A press on it
    // while the overlay is open closes the overlay and is spent on the close,
    // so a dropdown button toggles instead of closing and reopening on the
    // same press. A press-opened overlay learns its anchor without it (see
    // `View::set_overlay_anchor`); name it when the overlay opened some other
    // way, such as from the keyboard. An id that does not resolve leaves the
    // anchor as it was.
    //
    // `parentId` names the already-open overlay this one STACKS ON. A submenu
    // placed to escape its menu's box is lifted out of that menu's subtree
    // (`position: fixed`, a portal, a returned fragment), so it is a sibling of
    // the menu it belongs to; without a name it reads as a rival and the menu
    // underneath is dismissed together with the submenu's own rows. An id that
    // does not resolve to a live widget passes `nullptr`, which is exactly the
    // undeclared claim - a stale or misspelled name can only ever be MORE
    // conservative, never a way to nest on something the author did not name.
    register_bridge_function(api, "claimOverlay", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end() && it->second) {
            // Install a JS-visible dismiss callback so React overlay consumers
            // can flip setOpen(false) when the framework dismisses the overlay.
            auto alive = self.callback_alive_;
            auto* engine = &self.engine_;
            it->second->on_overlay_dismissed = [alive, engine, id]() {
                BridgeCallbackScope scope(alive);
                dispatch_event(alive, engine, id, "dismiss", "0");
            };
            const View* stacks_on = nullptr;
            if (args.size() > 2) {
                auto parent_id = args.get<std::string>(2, "");
                if (!parent_id.empty() && parent_id != id) {
                    auto parent = self.widgets_.find(parent_id);
                    if (parent != self.widgets_.end())
                        stacks_on = parent->second.view;
                }
            }
            if (args.size() > 3) {
                auto anchor_id = args.get<std::string>(3, "");
                if (!anchor_id.empty() && anchor_id != id) {
                    auto anchor = self.widgets_.find(anchor_id);
                    if (anchor != self.widgets_.end() && anchor->second)
                        it->second->set_overlay_anchor(anchor->second.view);
                }
            }
            it->second->claim_overlay(stacks_on);
            it->second->set_overlay_consumes_outside_click(
                args.size() > 1 && args.get<bool>(1, false));
        }
        return choc::value::Value();
    });
    // setOverlayTrigger(id, flag) - mark a control that OPENS an overlay.
    // A press on one while a different overlay is open means "switch menus",
    // so the dismissal policy delivers that press to the trigger instead of
    // spending it on the close. Ordinary content is never marked, or clicking
    // away from a menu would also operate whatever sits under the click.
    register_bridge_function(api, "setOverlayTrigger", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end() && it->second)
            it->second->set_overlay_trigger(args.get<bool>(1, true));
        return choc::value::Value();
    });
    register_bridge_function(api, "releaseOverlay", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end() && it->second) {
            // JS-driven release, typically React unmount. Clear the dismiss
            // callback first so a later ESC/outside-click cannot re-fire it.
            it->second->on_overlay_dismissed = nullptr;
            it->second->release_overlay();
        }
        return choc::value::Value();
    });

    // A materialized document may borrow host navigation only while a bounded
    // interaction (for example, a custom listbox) is open. The claim is scoped
    // to this bridge's root and transfers any prior text focus through the
    // canonical blur/commit path. Key delivery still returns handled only when
    // the document listener calls preventDefault().
    register_bridge_function(
        api, "claimDocumentNavigationFocus",
        [&self](choc::javascript::ArgumentList) {
            return choc::value::createBool(
                self.claim_document_navigation_focus());
        });
    register_bridge_function(
        api, "releaseDocumentNavigationFocus",
        [&self](choc::javascript::ArgumentList) {
            self.release_document_navigation_focus();
            return choc::value::Value();
        });

    // setFocus(id) - give the native view behind `id` keyboard focus, the
    // same way a pointer press on it does: transfer_input_focus() blurs the
    // previous holder in this root (commit / blur callbacks included), runs
    // the gain hook, and only then publishes the root focus slot that the
    // window hosts read for key and text delivery. A view that could not take
    // focus from a click is refused here too - not focusable, disabled, or
    // hidden (itself or an ancestor) - and the current focus is left alone,
    // as `element.focus()` on an unfocusable element does in a browser.
    // Returns true when the view holds focus afterwards.
    register_bridge_function(api, "setFocus", [&self](choc::javascript::ArgumentList args) {
        View* view = self.widget(args.get<std::string>(0, ""));
        if (!view || !view->focusable() || !view->effectively_enabled())
            return choc::value::createBool(false);
        for (View* cur = view; cur && cur != &self.root_; cur = cur->parent()) {
            if (!cur->visible()) return choc::value::createBool(false);
        }
        if (focused_input_under_root(self.root_) == view)
            return choc::value::createBool(true);
        return choc::value::createBool(transfer_input_focus(self.root_, view));
    });
    // clearFocus(id) - blur `id` if, and only if, it holds this root's focus.
    // A stale blur for a view that already lost focus must not knock focus
    // off whichever view took it since. Returns true when focus was removed.
    register_bridge_function(api, "clearFocus", [&self](choc::javascript::ArgumentList args) {
        View* view = self.widget(args.get<std::string>(0, ""));
        if (!view || focused_input_under_root(self.root_) != view)
            return choc::value::createBool(false);
        transfer_input_focus(self.root_, nullptr);
        return choc::value::createBool(
            focused_input_under_root(self.root_) != view);
    });

    // registerPointer(id) - enables pointer event dispatch for a widget.
    register_bridge_function(api, "registerPointer", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        // Idempotency: re-renders re-issue registerPointer for the same id.
        // Without this gate each call wraps the previous on_pointer_event,
        // stacking N lambdas and multiplying dispatch cost by render count.
        if (!self.claim_pointer_registration(id)) {
            return choc::value::Value();
        }
        if (const char* dbg = std::getenv("PULP_DEBUG_POINTER"); dbg && *dbg) {
            std::cerr << "[bridge] registerPointer id=" << id << " widgets_.has=" << (self.widgets_.count(id) ? "yes" : "NO") << "\n";
        }
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end()) {
            auto* w = it->second.view;
            auto alive = self.callback_alive_;
            auto* engine = &self.engine_;
            auto previous_pointer = w->on_pointer_event;
            w->on_pointer_event =
                [w, previous_pointer](const MouseEvent& me) {
                    if (previous_pointer) previous_pointer(me);
                    // Platform delivery owns the target-to-root DOM walk under
                    // one token. Preserve the historical direct
                    // View::on_mouse_event seam used by hosts and tests without
                    // entering that walk a second time.
                    if (detail::dom_pointer_token() != 0) return;
                    detail::ScopedDomPointerToken dispatch_token;
                    const bool moving = me.phase == MousePhase::drag ||
                                        me.phase == MousePhase::hover;
                    auto callback = moving ? w->on_dom_pointer_move_event
                                           : w->on_dom_pointer_event;
                    if (callback) callback(me, true);
                };
            w->on_dom_pointer_event =
                [alive, engine, id](const MouseEvent& me, bool is_dom_origin) {
                    BridgeCallbackScope scope(alive);
                    if (me.is_wheel || me.phase == MousePhase::drag ||
                        me.phase == MousePhase::hover)
                        return;

                    std::string type = me.is_down ? "pointerdown" : "pointerup";
                    if (me.is_cancelled) type = "pointercancel";
                    const auto data = pointer_payload(me, false);
                    if (is_dom_origin)
                        dispatch_event(alive, engine, id, type, data);
                    else
                        dispatch_callback_only(alive, engine, id, type, data);

                    std::string mouse_type;
                    if (type == "pointerdown") mouse_type = "mousedown";
                    else if (type == "pointerup" || type == "pointercancel")
                        mouse_type = "mouseup";
                    if (!mouse_type.empty()) {
                        if (is_dom_origin)
                            dispatch_event(alive, engine, id, mouse_type, data);
                        else
                            dispatch_callback_only(alive, engine, id, mouse_type, data);
                        if (is_dom_origin)
                            dispatch_event(alive, engine, "__global__", mouse_type, data);
                    }
                };

            w->on_dom_pointer_move_event =
                [alive, engine, id](const MouseEvent& me, bool is_dom_origin) {
                    BridgeCallbackScope scope(alive);
                    const auto data = pointer_payload(me, true);
                    if (is_dom_origin) {
                        dispatch_event(alive, engine, id, "pointermove", data);
                        dispatch_event(alive, engine, id, "mousemove", data);
                    } else {
                        dispatch_callback_only(alive, engine, id, "pointermove", data);
                        dispatch_callback_only(alive, engine, id, "mousemove", data);
                    }
                    if (is_dom_origin)
                        dispatch_event(alive, engine, "__global__", "mousemove", data);
                };
        }
        return choc::value::Value();
    });

    // registerGesture(id) - enables gesture event dispatch for a widget.
    register_bridge_function(api, "registerGesture", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end()) {
            auto alive = self.callback_alive_;
            auto* engine = &self.engine_;
            it->second->on_gesture_cb = [alive, engine, id](const GestureEvent& ge) {
                BridgeCallbackScope scope(alive);
                std::string type;
                switch (ge.phase) {
                    case GesturePhase::began:     type = "gesturestart"; break;
                    case GesturePhase::ended:     type = "gestureend"; break;
                    case GesturePhase::cancelled: type = "gestureend"; break;
                    default:                      type = "gesturechange"; break;
                }
                std::string data = "{"
                    "scale:" + std::to_string(ge.scale) + ","
                    "rotation:" + std::to_string(ge.rotation) + ","
                    "clientX:" + std::to_string(ge.position.x) + ","
                    "clientY:" + std::to_string(ge.position.y) +
                    "}";
                dispatch_event(alive, engine, id, type, data);
            };
        }
        return choc::value::Value();
    });

    auto add_recognizer_once = [&self](
            const std::string& id,
            const std::string& key,
            std::unique_ptr<GestureRecognizer> recognizer) {
        if (!recognizer) return;
        auto it = self.widgets_.find(id);
        if (it == self.widgets_.end() || !it->second)
            return;
        if (!self.claim_gesture_registration(id, key))
            return;
        it->second->add_gesture_recognizer(std::move(recognizer));
    };

    auto allow_pinch_rotate_simultaneous = [&self](const std::string& id) {
        auto it = self.widgets_.find(id);
        if (it == self.widgets_.end() || !it->second) return;
        PinchRecognizer* pinch = nullptr;
        RotateRecognizer* rotate = nullptr;
        const size_t count = it->second->gesture_recognizer_count();
        for (size_t i = 0; i < count; ++i) {
            auto* recognizer = it->second->gesture_recognizer_at(i);
            if (!recognizer) continue;
            if (!pinch) pinch = dynamic_cast<PinchRecognizer*>(recognizer);
            if (!rotate) rotate = dynamic_cast<RotateRecognizer*>(recognizer);
        }
        if (pinch && rotate)
            pinch->allow_simultaneous_with(*rotate);
    };

    register_bridge_function(api, "registerTapGesture", [&self, add_recognizer_once](choc::javascript::ArgumentList args) mutable {
        auto id = args.get<std::string>(0, "");
        auto tap = std::make_unique<TapRecognizer>(1);
        auto alive = self.callback_alive_;
        auto* engine = &self.engine_;
        tap->on_ended = [alive, engine, id](GestureRecognizer& recognizer) {
            BridgeCallbackScope scope(alive);
            auto& tap_ref = static_cast<TapRecognizer&>(recognizer);
            dispatch_gesture_js(alive, engine, id, "tap",
                point_payload(recognizer.owner(), tap_ref.position()) + ",tapCount:1");
        };
        add_recognizer_once(id, "tap", std::move(tap));
        return choc::value::Value();
    });

    register_bridge_function(api, "registerDoubleTapGesture", [&self, add_recognizer_once](choc::javascript::ArgumentList args) mutable {
        auto id = args.get<std::string>(0, "");
        auto tap = std::make_unique<TapRecognizer>(2);
        auto alive = self.callback_alive_;
        auto* engine = &self.engine_;
        tap->on_ended = [alive, engine, id](GestureRecognizer& recognizer) {
            BridgeCallbackScope scope(alive);
            auto& tap_ref = static_cast<TapRecognizer&>(recognizer);
            dispatch_gesture_js(alive, engine, id, "doubletap",
                point_payload(recognizer.owner(), tap_ref.position()) + ",tapCount:2");
        };
        add_recognizer_once(id, "doubletap", std::move(tap));
        return choc::value::Value();
    });

    register_bridge_function(api, "registerLongPressGesture", [&self, add_recognizer_once](choc::javascript::ArgumentList args) mutable {
        auto id = args.get<std::string>(0, "");
        auto long_press = std::make_unique<LongPressRecognizer>();
        auto alive = self.callback_alive_;
        auto* engine = &self.engine_;
        long_press->on_began = [alive, engine, id](GestureRecognizer& recognizer) {
            BridgeCallbackScope scope(alive);
            auto& long_press_ref = static_cast<LongPressRecognizer&>(recognizer);
            dispatch_gesture_js(alive, engine, id, "longpress",
                point_payload(recognizer.owner(), long_press_ref.position()));
        };
        add_recognizer_once(id, "longpress", std::move(long_press));
        return choc::value::Value();
    });

    register_bridge_function(api, "registerPanGesture", [&self, add_recognizer_once](choc::javascript::ArgumentList args) mutable {
        auto id = args.get<std::string>(0, "");
        auto pan = std::make_unique<PanRecognizer>();
        auto alive = self.callback_alive_;
        auto* engine = &self.engine_;
        auto dispatch_pan = [alive, engine, id](const char* event_name,
                                                GestureRecognizer& recognizer) {
            BridgeCallbackScope scope(alive);
            auto& pan_ref = static_cast<PanRecognizer&>(recognizer);
            const auto t = pan_ref.translation();
            const auto v = pan_ref.velocity();
            dispatch_gesture_js(alive, engine, id, event_name,
                "translationX:" + std::to_string(t.x) + "," +
                "translationY:" + std::to_string(t.y) + "," +
                "velocityX:" + std::to_string(v.x) + "," +
                "velocityY:" + std::to_string(v.y));
        };
        pan->on_began = [dispatch_pan](GestureRecognizer& recognizer) {
            dispatch_pan("panstart", recognizer);
        };
        pan->on_changed = [dispatch_pan](GestureRecognizer& recognizer) {
            dispatch_pan("panchange", recognizer);
        };
        pan->on_ended = [dispatch_pan](GestureRecognizer& recognizer) {
            dispatch_pan("panend", recognizer);
        };
        add_recognizer_once(id, "pan", std::move(pan));
        return choc::value::Value();
    });

    register_bridge_function(api, "registerSwipeGesture", [&self, add_recognizer_once](choc::javascript::ArgumentList args) mutable {
        auto id = args.get<std::string>(0, "");
        auto swipe = std::make_unique<SwipeRecognizer>();
        auto alive = self.callback_alive_;
        auto* engine = &self.engine_;
        swipe->on_ended = [alive, engine, id](GestureRecognizer& recognizer) {
            BridgeCallbackScope scope(alive);
            auto& swipe_ref = static_cast<SwipeRecognizer&>(recognizer);
            const auto t = swipe_ref.translation();
            const auto v = swipe_ref.velocity();
            dispatch_gesture_js(alive, engine, id, "swipe",
                "translationX:" + std::to_string(t.x) + "," +
                "translationY:" + std::to_string(t.y) + "," +
                "velocityX:" + std::to_string(v.x) + "," +
                "velocityY:" + std::to_string(v.y));
        };
        add_recognizer_once(id, "swipe", std::move(swipe));
        return choc::value::Value();
    });

    register_bridge_function(api, "registerFlingGesture", [&self, add_recognizer_once](choc::javascript::ArgumentList args) mutable {
        auto id = args.get<std::string>(0, "");
        auto fling = std::make_unique<FlingRecognizer>();
        auto alive = self.callback_alive_;
        auto* engine = &self.engine_;
        fling->on_ended = [alive, engine, id](GestureRecognizer& recognizer) {
            BridgeCallbackScope scope(alive);
            auto& fling_ref = static_cast<FlingRecognizer&>(recognizer);
            const auto t = fling_ref.translation();
            const auto v = fling_ref.velocity();
            dispatch_gesture_js(alive, engine, id, "fling",
                "translationX:" + std::to_string(t.x) + "," +
                "translationY:" + std::to_string(t.y) + "," +
                "velocityX:" + std::to_string(v.x) + "," +
                "velocityY:" + std::to_string(v.y));
        };
        add_recognizer_once(id, "fling", std::move(fling));
        return choc::value::Value();
    });

    register_bridge_function(api, "registerPinchGesture", [&self, add_recognizer_once, allow_pinch_rotate_simultaneous](choc::javascript::ArgumentList args) mutable {
        auto id = args.get<std::string>(0, "");
        auto pinch = std::make_unique<PinchRecognizer>();
        auto alive = self.callback_alive_;
        auto* engine = &self.engine_;
        auto dispatch_pinch = [alive, engine, id](const char* event_name,
                                                  GestureRecognizer& recognizer) {
            BridgeCallbackScope scope(alive);
            auto& pinch_ref = static_cast<PinchRecognizer&>(recognizer);
            dispatch_gesture_js(alive, engine, id, event_name,
                point_payload(recognizer.owner(), pinch_ref.center()) + "," +
                "scale:" + std::to_string(pinch_ref.scale()) + "," +
                "deltaScale:" + std::to_string(pinch_ref.delta_scale()));
        };
        pinch->on_began = [dispatch_pinch](GestureRecognizer& recognizer) {
            dispatch_pinch("pinchstart", recognizer);
        };
        pinch->on_changed = [dispatch_pinch](GestureRecognizer& recognizer) {
            dispatch_pinch("pinchchange", recognizer);
        };
        pinch->on_ended = [dispatch_pinch](GestureRecognizer& recognizer) {
            dispatch_pinch("pinchend", recognizer);
        };
        add_recognizer_once(id, "pinch", std::move(pinch));
        allow_pinch_rotate_simultaneous(id);
        return choc::value::Value();
    });

    register_bridge_function(api, "registerRotateGesture", [&self, add_recognizer_once, allow_pinch_rotate_simultaneous](choc::javascript::ArgumentList args) mutable {
        auto id = args.get<std::string>(0, "");
        auto rotate = std::make_unique<RotateRecognizer>();
        auto alive = self.callback_alive_;
        auto* engine = &self.engine_;
        auto dispatch_rotate = [alive, engine, id](const char* event_name,
                                                   GestureRecognizer& recognizer) {
            BridgeCallbackScope scope(alive);
            auto& rotate_ref = static_cast<RotateRecognizer&>(recognizer);
            dispatch_gesture_js(alive, engine, id, event_name,
                point_payload(recognizer.owner(), rotate_ref.center()) + "," +
                "rotation:" + std::to_string(rotate_ref.rotation()) + "," +
                "deltaRotation:" + std::to_string(rotate_ref.delta_rotation()));
        };
        rotate->on_began = [dispatch_rotate](GestureRecognizer& recognizer) {
            dispatch_rotate("rotatestart", recognizer);
        };
        rotate->on_changed = [dispatch_rotate](GestureRecognizer& recognizer) {
            dispatch_rotate("rotatechange", recognizer);
        };
        rotate->on_ended = [dispatch_rotate](GestureRecognizer& recognizer) {
            dispatch_rotate("rotateend", recognizer);
        };
        add_recognizer_once(id, "rotate", std::move(rotate));
        allow_pinch_rotate_simultaneous(id);
        return choc::value::Value();
    });

    // nativeSetPointerCapture(id, pointerId).
    register_bridge_function(api, "nativeSetPointerCapture", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto pointerId = static_cast<int>(args.get<double>(1, 0));
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end()) {
            it->second->set_pointer_capture(pointerId);
            dispatch_event(self.engine_, id, "gotpointercapture",
                           "{pointerId:" + std::to_string(pointerId) + "}");
        }
        return choc::value::Value();
    });

    // nativeReleasePointerCapture(id, pointerId).
    register_bridge_function(api, "nativeReleasePointerCapture", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto pointerId = static_cast<int>(args.get<double>(1, 0));
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end()) {
            it->second->release_pointer_capture(pointerId);
            dispatch_event(self.engine_, id, "lostpointercapture",
                           "{pointerId:" + std::to_string(pointerId) + "}");
        }
        return choc::value::Value();
    });

    // enableInspectClick() - sets up Cmd+click detection on all registered widgets.
    register_bridge_function(api, "enableInspectClick", [&self](choc::javascript::ArgumentList) {
        auto alive = self.callback_alive_;
        auto* engine = &self.engine_;
        self.root_.on_global_click = [alive, engine](const std::string& id, uint16_t mods) {
            BridgeCallbackScope scope(alive);
            bool cmd = (mods & (0x10 | 0x08)) != 0;
            if (cmd) {
                dispatch_event(alive, engine, "__inspect__", "click", js_string_literal(id));
            }
        };
        return choc::value::Value();
    });
}

void BridgeRegistrars::register_wheel_event_api(WidgetBridge& self) {
    BridgeApiContext api{self.engine_};

    // registerWheel(id) - enable wheel event dispatch for scroll/zoom.
    register_bridge_function(api, "registerWheel", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        // Idempotency: re-renders re-issue registerWheel for the same id.
        // Without this gate each call wraps the previous on_pointer_event,
        // stacking N lambdas and multiplying dispatch cost by render count.
        if (!self.claim_wheel_registration(id)) {
            return choc::value::Value();
        }
        auto it = self.widgets_.find(id);
        if (it != self.widgets_.end()) {
            auto* w = it->second.view;
            auto alive = self.callback_alive_;
            auto* engine = &self.engine_;
            w->on_dom_wheel_event =
                [alive, engine, id](const MouseEvent& me, bool is_dom_origin) {
                    BridgeCallbackScope scope(alive);
                    if (is_dom_origin) {
                        dispatch_event(alive, engine, id, "wheel",
                                       wheel_payload(me));
                    } else {
                        dispatch_callback_only(alive, engine, id, "wheel",
                                               wheel_payload(me));
                    }
                };
        }
        return choc::value::Value();
    });
}

void BridgeRegistrars::register_context_menu_event_api(WidgetBridge& self) {
    BridgeApiContext api{self.engine_};

    // registerContextMenu(id, callbackName)
    register_bridge_function(api, "registerContextMenu", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto cb = args.get<std::string>(1, "");
        auto* v = self.widget(id);
        if (v && !cb.empty()) {
            auto alive = self.callback_alive_;
            auto* engine = &self.engine_;
            v->on_context_menu = [alive, engine, cb](Point pos) {
                BridgeCallbackScope scope(alive);
                safe_dispatch_eval(alive, engine,
                    cb + "(" + std::to_string(pos.x) + "," + std::to_string(pos.y) + ")",
                    "context menu");
            };
        }
        return choc::value::Value();
    });

    // showContextMenu(itemsJSON, x, y) -> selected id or -1.
    register_bridge_function(api, "showContextMenu", [](choc::javascript::ArgumentList args) {
        auto json = args.get<std::string>(0, "");
        auto x = args.get<double>(1, 0);
        auto y = args.get<double>(2, 0);

        platform::PopupMenu menu;
        try {
            auto items = choc::json::parse(json);
            if (items.isArray()) {
                for (uint32_t i = 0; i < items.size(); ++i) {
                    auto item = items[i];
                    bool sep = false;
                    if (item.hasObjectMember("separator")) {
                        sep = item["separator"].getWithDefault(false);
                    }
                    if (sep) {
                        menu.add_separator();
                    } else {
                        int id = item["id"].getWithDefault(0);
                        std::string label;
                        if (item.hasObjectMember("label"))
                            label = item["label"].getWithDefault(std::string(""));
                        bool enabled = item.hasObjectMember("enabled") ? item["enabled"].getWithDefault(true) : true;
                        bool checked = item.hasObjectMember("checked") ? item["checked"].getWithDefault(false) : false;
                        menu.add_item(id, label, enabled, checked);
                    }
                }
            }
        } catch (...) {}
        auto result = menu.show(static_cast<float>(x), static_cast<float>(y));
        return choc::value::createInt32(result.value_or(-1));
    });

    // registerShortcut(key, modifiers, callbackName)
    register_bridge_function(api, "registerShortcut", [&self](choc::javascript::ArgumentList args) {
        auto key = args.get<int>(0, 0);
        auto mods = args.get<int>(1, 0);
        auto cb = args.get<std::string>(2, "");
        if (!cb.empty()) {
            self.shortcuts_.push_back({static_cast<KeyCode>(key),
                                  static_cast<uint16_t>(mods), cb});
        }
        return choc::value::Value();
    });
}

void BridgeRegistrars::register_drop_event_api(WidgetBridge& self) {
    BridgeApiContext api{self.engine_};

    // Drag-and-drop: register JS callback for file/text drops.
    register_bridge_function(api, "registerDrop", [&self](choc::javascript::ArgumentList args) {
        auto id = args.get<std::string>(0, "");
        auto cb = args.get<std::string>(1, "");
        auto* v = self.widget(id);
        if (v && !cb.empty()) {
            auto alive = self.callback_alive_;
            auto* engine = &self.engine_;
            v->on_drop = [alive, engine, cb](const std::string& type, const std::string& data, float x, float y) {
                BridgeCallbackScope scope(alive);
                // Dropped text is attacker-chosen; a full JS string literal
                // keeps a quote or backslash in it from closing the literal.
                safe_dispatch_eval(alive, engine,
                                   cb + "(" + js_string_literal(type) + "," +
                                       js_string_literal(data) + "," + std::to_string(x) + "," +
                                       std::to_string(y) + ")",
                                   "drop");
            };
        }
        return choc::value::Value();
    });
}

std::recursive_mutex& all_bridges_mutex() {
    static std::recursive_mutex m;
    return m;
}

std::unordered_set<WidgetBridge*>& all_bridges_set() {
    static std::unordered_set<WidgetBridge*> set;
    return set;
}

namespace {
// Calls `deliver` for every bridge that is live now and still live at its turn:
// a handler may close its editor, or open another, which changes the set. The
// caller holds the lock and an EditorCallScope, which keeps a closed bridge.
template <typename Deliver> void for_each_live_bridge(Deliver&& deliver) {
    const auto& live = all_bridges_set();
    const std::vector<WidgetBridge*> at_start(live.begin(), live.end());
    for (auto* bridge : at_start)
        if (live.contains(bridge))
            deliver(*bridge);
}
} // namespace

void WidgetBridge::dispatch_global_key(int key_code, uint16_t modifiers, bool is_down) {
    const EditorCallScope call;
    // Hold the registry lock for the entire fan-out. Copying raw pointers
    // under lock and then iterating unlocked can UAF if a bridge is destroyed
    // on another thread between snapshot and dispatch. recursive_mutex
    // tolerates same-thread reentry.
    std::lock_guard<std::recursive_mutex> lock(all_bridges_mutex());
    for_each_live_bridge([&](WidgetBridge& b) {
        // A bridge that was already offered THIS press through the
        // navigation-claim hook must not receive it twice: an open listbox
        // would advance two items per arrow and half its entries become
        // unreachable. But the offer is what makes the delivery a duplicate,
        // not the claim: the hook reports "handled" only when a JS listener
        // called `preventDefault()`, and host key paths that return before
        // reaching the hook arrive here having offered nothing. Suppressing on
        // the claim alone drops those keys outright, so match and consume the
        // recorded offer instead. Unmatched presses still deliver.
        auto& offer = b.last_navigation_offer_;
        if (offer.pending && offer.key_code == key_code && offer.modifiers == modifiers &&
            offer.is_down == is_down) {
            offer.pending = false;
            return;
        }
        b.forward_key_event(key_code, modifiers, is_down);
    });
}

bool WidgetBridge::dispatch_key_for_root(View& root, int key_code, uint16_t modifiers,
                                         bool is_down) {
    const EditorCallScope call;
    std::lock_guard<std::recursive_mutex> lock(all_bridges_mutex());
    bool handled = false;
    for_each_live_bridge([&](WidgetBridge& bridge) {
        if (&bridge.root_ == &root)
            handled =
                bridge.forward_key_event_handled(key_code, modifiers, is_down, &root) || handled;
    });
    // Escape dismissal is a framework default, not a platform-host detail.
    // Script handlers run first so they can update product state themselves;
    // the semantic overlay claim is then retired unconditionally. This also
    // covers React state updates that do not commit until the next host pump,
    // where relying on `defaultPrevented` alone would leave a stale native
    // claim alive for another frame (or indefinitely in a quiescent host).
    if (is_down && key_code == static_cast<int>(KeyCode::escape)) {
        if (auto* overlay = root.interaction().active_overlay) {
            overlay->dismiss_claimed_overlay();
            handled = true;
        }
    }
    return handled;
}

void WidgetBridge::dispatch_document_event(const std::string& event_type,
                                           const std::string& event_json_literal) {
    // FOOTGUN: both arguments are concatenated into a JS expression
    // verbatim. Call sites MUST pass trusted literals only, never
    // user-provided or untrusted strings. Current callers
    // (window_host_mac.mm Esc handler) pass hardcoded "mousedown" /
    // "pointerdown" + a hardcoded literal "{clientX:-1,clientY:-1,
    // target:null}". If a future call site needs runtime values,
    // build the JSON via a serializer and re-validate this contract.
    //
    // Same lifetime-safety rationale as dispatch_global_key above: hold the
    // lock through iteration.
    const std::string js =
        "__dispatch__('document', '" + event_type + "', " + event_json_literal + ")";
    const EditorCallScope call;
    std::lock_guard<std::recursive_mutex> lock(all_bridges_mutex());
    for_each_live_bridge([&](WidgetBridge& b) { b.engine_.evaluate(js); });
}

static void invoke_or_throw(ScriptEngine& engine, std::string_view receiver, std::string_view type,
                            const choc::value::Value& payload, std::string_view id,
                            std::string_view context) {
    const std::string label =
        context.empty() ? std::string{"native message dispatch"} : std::string{context};
    try {
        engine.invoke(receiver, std::string{type}, payload, std::string{id});
    } catch (const choc::javascript::Error& e) {
        runtime::log_error("PULP_INVOKE_THROW: name={} receiver={} choc_error={}", label, receiver,
                           e.what());
        throw std::runtime_error("failed to invoke " + label + ": " + e.what());
    } catch (const std::exception& e) {
        runtime::log_error("PULP_INVOKE_THROW: name={} receiver={} std_error={}", label, receiver,
                           e.what());
        throw std::runtime_error("failed to invoke " + label + ": " + e.what());
    } catch (...) {
        runtime::log_error("PULP_INVOKE_THROW: name={} receiver={} unknown_exception", label,
                           receiver);
        throw std::runtime_error("failed to invoke " + label + ": unknown exception");
    }
}

void WidgetBridge::dispatch_native_message(std::string_view receiver, std::string_view type,
                                           const choc::value::Value& payload, std::string_view id,
                                           std::string_view context) {
    if (receiver.empty()) {
        throw std::invalid_argument("native message receiver must not be empty");
    }
    // The receiver may close the editor. That releases this bridge and its
    // engine, so keep them until this call returns.
    const EditorCallScope call;
    if (engine_.closed())
        return;
    const auto repaint_generation_before = repaint_request_generation_;
    const DamageLedger ledger = damage_ledger();
    invoke_or_throw(engine_, receiver, type, payload, id, context);
    engine_.pump_message_loop();
    // Closed: the views may be gone.
    if (engine_.closed())
        return;
    if (repaint_request_generation_ == repaint_generation_before)
        request_repaint_after(ledger);
}

} // namespace pulp::view
