#include "bridge_dispatch.hpp"

#include "js_trace_scopes.hpp"

#include <pulp/view/view_lifecycle.hpp>
#include <pulp/view/widget_bridge.hpp>
#include <pulp/runtime/trace.hpp>

#include <choc/text/choc_JSON.h>

#include <exception>
#include <iostream>

namespace pulp::view {

namespace {

// MSVC caps a single string literal at 16380 bytes (C2026), and the ARM64
// cross-compiler enforces the cap where the x64 host compiler does not, so an
// over-long literal breaks only the windows-arm64 build. The dispatch prelude
// is therefore stored in parts joined by dispatch_prelude_js(); keep each part
// well under the cap when adding to it.
constexpr const char* kDispatchPrelude = R"(
var __callbacks__ = {};
var __nativeRegistered__ = {};
var __pulpEventPropagation__ = {};
var __pulpEventPropagationOrder__ = [];

function __pulpPropagationKey__(eventName, args) {
    var data = args && args.length ? args[0] : null;
    var token = data && typeof data === 'object'
        ? data.__pulpDispatchToken
        : 0;
    return (typeof token === 'number' && token > 0)
        ? String(token) + ':' + eventName
        : '';
}

function __pulpPropagationLevel__(result) {
    var level = result && typeof result === 'object'
        ? result.__pulpEventPropagation
        : 0;
    return level === 2 ? 2 : level === 1 ? 1 : 0;
}

function __pulpRememberPropagation__(key, level) {
    if (!key || level <= 0) return;
    if (!Object.prototype.hasOwnProperty.call(__pulpEventPropagation__, key)) {
        __pulpEventPropagationOrder__.push(key);
    }
    if ((__pulpEventPropagation__[key] || 0) < level) {
        __pulpEventPropagation__[key] = level;
    }
    // Native dispatch tokens are monotonic, so old entries can never affect a
    // later delivery. Bound retained state for long-running editor sessions.
    while (__pulpEventPropagationOrder__.length > 128) {
        delete __pulpEventPropagation__[__pulpEventPropagationOrder__.shift()];
    }
}
// One report for every handler error the dispatch catches. The text keeps the
// error's own message (QuickJS's e.stack holds only the frames, so reporting
// the stack alone dropped "stack overflow" and every other message), and it is
// built so a thrown value without a toString (Object.create(null)) still
// reports instead of throwing again. The count and last text make an error
// visible even with no __dispatchError__ hook installed. console.error then
// prints it, once per distinct text and again every 100th repeat, so a handler
// that throws on every pointermove reports without flooding the console.
var __pulpDispatchErrorCount__ = 0;
var __pulpLastDispatchError__ = '';
var __pulpDispatchErrorRepeats__ = 0;
function __pulpDispatchErrorText__(e) {
    var head;
    try { head = String(e); } catch (_) { head = Object.prototype.toString.call(e); }
    var stack = '';
    try { stack = e && e.stack ? '\n' + e.stack : ''; } catch (_) {}
    return head + stack;
}
function __pulpReportDispatchError__(id, eventName, e) {
    var text = __pulpDispatchErrorText__(e);
    ++__pulpDispatchErrorCount__;
    var repeat = text === __pulpLastDispatchError__;
    __pulpDispatchErrorRepeats__ = repeat ? __pulpDispatchErrorRepeats__ + 1 : 0;
    __pulpLastDispatchError__ = text;
    if (typeof __dispatchError__ === 'function') { __dispatchError__(id, eventName, text); return; }
    if (typeof console === 'undefined' || !console.error) return;
    if (!repeat)
        console.error('dispatch ' + String(eventName) + ' on ' + String(id) + ': ' + text);
    else if (__pulpDispatchErrorRepeats__ % 100 === 0)
        console.error('dispatch ' + String(eventName) + ' on ' + String(id) + ': ' + text
                      + ' (repeated ' + __pulpDispatchErrorRepeats__ + ' more times)');
}
//
// Fan out events targeting the synthetic '__global__' id into
// window._listeners[eventName] — `window.addEventListener('keydown',
// fn)` is the standard DOM API, but without this fan-out the native
// keydown only fed __callbacks__['__global__:keydown'] (a per-id
// channel nothing subscribes to). With it, Spectr-style global key
// listeners just work.
function __pulpDispatchCallbackOnlyUnbatched__(id, eventName) {
    var args = Array.prototype.slice.call(arguments, 2);
    var propagationKey = __pulpPropagationKey__(eventName, args);
    var priorLevel = propagationKey
        ? (__pulpEventPropagation__[propagationKey] || 0)
        : 0;
    if (priorLevel > 0) return priorLevel;
    var key = id + ':' + eventName;
    var cb = __callbacks__[key];
    // The React host keeps the current closure in its own registry so a
    // retained DOM/materialized node can survive native subtree replacement.
    // If native callback cleanup ran during that replacement, recover the
    // live handler from the authoritative React registry instead of dropping
    // the first semantic event delivered before listener replay.
    if (!cb && typeof globalThis !== 'undefined'
        && globalThis.__pulpReactEventCallbacks__ instanceof Map) {
        cb = globalThis.__pulpReactEventCallbacks__.get(key);
    }
    var level = 0;
    if (cb) {
        // Keep handler exceptions inside the JS dispatch boundary. If a React
        // handler throws out of evaluate(), it can unwind the C++ caller and
        // kill requestAnimationFrame's self-rescheduling chain. Surface the
        // error via __dispatchError__ if defined so handlers can throw without
        // halting the frame loop.
        try { level = __pulpPropagationLevel__(cb.apply(null, args)); }
        catch (e) {
            __pulpReportDispatchError__(id, eventName, e);
        }
    }
    __pulpRememberPropagation__(propagationKey, level);
    return level;
}
function __pulpDispatchUnbatched__(id, eventName) {
    var args = Array.prototype.slice.call(arguments, 2);
    var callbackPropagation = __pulpDispatchCallbackOnlyUnbatched__.apply(null, arguments);
    if (id === '__global__' && typeof window !== 'undefined' && window._listeners) {
        var list = window._listeners[eventName];
        if (list && list.length) {
            var ev = args && args.length ? args[0] : {};
            if (ev && typeof ev === 'object') {
                ev.type = eventName;
                if (typeof ev.preventDefault !== 'function') ev.preventDefault = function() { this.defaultPrevented = true; };
                if (typeof ev.stopPropagation !== 'function') ev.stopPropagation = function() {};
            }
            for (var i = 0; i < list.length; i++) {
                try { list[i](ev); }
                catch (e) {
                    __pulpReportDispatchError__(id, eventName, e);
                }
            }
        }
    }
    // Fan out to document-level listeners. React click-outside patterns
    // (`document.addEventListener('mousedown', onDoc)`) are the common
    // close-the-popover idiom; the framework fires synthetic outside-click
    // events on Esc / overlay dismiss through this path, so any React popover
    // using the pattern closes without per-app wiring.
    if (id === 'document' && typeof document !== 'undefined' && document.dispatchEvent) {
        var devt = args && args.length ? args[0] : {};
        if (devt && typeof devt === 'object') {
            devt.type = eventName;
            document.dispatchEvent(devt);
        }
    }
    // For pointer/mouse/click events, also call dispatchEvent on the JS Element
    // for `id`. This bypasses the single-slot __callbacks__[id:event] table
    // that _registerNativeEvent can clobber when React-DOM calls
    // element.addEventListener(...). Without this, native platform events fire
    // the low-level on() callback but never re-enter the DOM bubble walk where
    // React-DOM's delegated root listener lives.
    if (typeof __nativeElements__ !== 'undefined' &&
        (eventName === 'focus' || eventName === 'blur') &&
        typeof __pulpApplyNativeFocus__ === 'function') {
        var focusEl = __nativeElements__[id];
        if (focusEl) {
            try { __pulpApplyNativeFocus__(focusEl, eventName === 'focus', args.length ? args[0] : {}); }
            catch (e) { __pulpReportDispatchError__(id, eventName, e); }
        }
    }
    if (typeof __nativeElements__ !== 'undefined') {
        var el = __nativeElements__[id];
        // Materialized-state upgrades may replace a native View subtree while
        // retaining the corresponding live DOM nodes. The cleanup correctly
        // retires stale callbacks, but older upgrade paths can temporarily
        // drop the native-id map entry before the retained node is appended
        // again. Recover by identity from the live document so semantic
        // events such as `dismiss` are never lost during that bounded seam.
        if (!el && typeof document !== 'undefined' && document.querySelectorAll) {
            var liveNodes = document.querySelectorAll('*');
            for (var ni = 0; ni < liveNodes.length; ++ni) {
                if (liveNodes[ni] && liveNodes[ni]._id === id) {
                    el = liveNodes[ni];
                    __nativeElements__[id] = el;
                    break;
                }
            }
        }
        if (typeof globalThis.__pulpDispatchHits__ === 'undefined') globalThis.__pulpDispatchHits__ = { byType: {}, missingElement: 0, dispatched: 0, rootListenersFired: 0, lastErr: null, total: 0 };
        var stats = globalThis.__pulpDispatchHits__;
        stats.total = (stats.total || 0) + 1;
        if (el && el.dispatchEvent &&
            /^(pointerdown|pointermove|pointerup|pointercancel|click|mousedown|mousemove|mouseup|wheel|dismiss)$/.test(eventName)) {
            stats.byType[eventName] = (stats.byType[eventName] || 0) + 1;
            try {
                var data = args && args.length ? args[0] : {};
                // Older wheel producers supplied positional (dx, dy) values.
                // Normalize them here, at the sole DOM dispatch path, rather
                // than dispatching once from the registered callback and once
                // again from this generic element fan-out.
                if (eventName === 'wheel' && (typeof data !== 'object' || data === null)) {
                    data = { deltaX: data || 0, deltaY: (args && args.length > 1 ? args[1] : 0) || 0 };
                }
                var ev = (typeof _makeEvent === 'function')
                    ? _makeEvent(eventName, el, data || {})
                    : {
                        type: eventName, target: el, currentTarget: el,
                        bubbles: true, cancelable: true,
                        clientX: (data && data.clientX) || 0,
                        clientY: (data && data.clientY) || 0,
                        button: (data && data.button) || 0,
                        buttons: (data && data.buttons !== undefined) ? data.buttons
                            : (eventName === 'pointerup' || eventName === 'mouseup') ? 0 : 1,
                        pointerId: (data && data.pointerId) || 0,
                        pointerType: (data && data.pointerType) || 'mouse',
                        isPrimary: true,
                        preventDefault: function () { this.defaultPrevented = true; },
                        stopPropagation: function () { this._stopped = true; },
                        stopImmediatePropagation: function () {
                            this._stopped = true;
                            this._stoppedImmediate = true;
                        }
                    };
                // A direct @pulp/react handler runs before this web-compat
                // target fan-out. stopPropagation still permits other target
                // listeners; stopImmediatePropagation suppresses them too.
                if (callbackPropagation === 1) ev._stopped = true;
                else if (callbackPropagation === 2) {
                    ev._stopped = true;
                    ev._stoppedImmediate = true;
                }
                // Pre-dispatch instrumentation: confirm event reaches root.
                var pathLen = 0;
                var rootInPath = false;
                var p = el;
                while (p) { pathLen++; if (p._id === '__root__') rootInPath = true; p = p._parentElement; }
                var rootListeners = (typeof __eventListeners__ !== 'undefined' && __eventListeners__['__root__'] && __eventListeners__['__root__'][eventName]) ? __eventListeners__['__root__'][eventName].length : 0;
                stats.lastPathLen = pathLen;
                stats.lastRootInPath = rootInPath;
                stats.lastRootListeners = rootListeners;
                // Verbose dispatch log is gated on __spectrLog being present.
                if (eventName === 'pointerdown' || eventName === 'mousedown' || eventName === 'click') {
                    if (typeof __spectrLog === 'function') {
                        __spectrLog('[disp] ' + eventName + ' id=' + id + ' pathLen=' + pathLen + ' rootInPath=' + rootInPath + ' rootListeners=' + rootListeners);
                    }
                }
                if (callbackPropagation !== 2) {
                    el.dispatchEvent(ev);
                    stats.dispatched = (stats.dispatched || 0) + 1;
                }
                var propagationKey = __pulpPropagationKey__(eventName, args);
                var observedPropagation = callbackPropagation;
                if (ev._stoppedImmediate) observedPropagation = 2;
                else if (ev._stopped && observedPropagation < 1) observedPropagation = 1;
                __pulpRememberPropagation__(propagationKey, observedPropagation);
                // Fan the bubbling pointer event to document-level listeners.
                // In a real DOM, document is the top of the bubble path, but
                // here `document` is a separate object with its own listener
                // map that the element bubble (_parentElement chain) never
                // reaches. Code that does `ownerDocument.addEventListener(
                // 'pointermove'/'pointerup', ...)` therefore never fires —
                // notably Three.js OrbitControls, which on pointerdown MOVES its
                // drag/pinch move+up listeners onto the document. Without this
                // fan-out OrbitControls receives the initial pointerdown on the
                // canvas but no subsequent moves, so touch orbit/pinch is inert.
                // Only pointer events are fanned; the separately delivered
                // mouse event stays element-only to preserve document-mouse
                // semantics.
                if (typeof document !== 'undefined' && document.dispatchEvent &&
                    !ev._stopped &&
                    /^(pointerdown|pointermove|pointerup|pointercancel)$/.test(eventName)) {
                    document.dispatchEvent(ev);
                }
                // Pointer registrars emit the corresponding mouse event as a
                // separate bridge dispatch so direct @pulp/react listeners and
                // web-compat share one source. Do not synthesize it again here.
            } catch (e) {
                stats.lastErr = __pulpDispatchErrorText__(e).slice(0, 200);
                __pulpReportDispatchError__(id, eventName, e);
            }
        } else if (!el) {
            stats.missingElement = (stats.missingElement || 0) + 1;
        }
    }
}
)";

constexpr const char* kDispatchBatchPrelude = R"(
// A native widget event is one commit boundary, as a frame or timer callback
// is: everything it reaches (the direct handler, the window/document fan-out and
// the DOM bubble walk) runs inside the UI framework's batching hook, so the
// several state updates a click handler makes commit once, when the outermost
// dispatch returns. A dispatch made from inside a handler joins the batch that
// is already open instead of opening its own. __pulpRunHostCallback__ belongs
// to the runtime API registrar, which a view-core-only consumer may not
// install; without it the handlers run unbatched.
//
// When the outermost dispatch's batch has committed, the UI framework's
// __pulpAfterDiscreteDispatch__ hook runs, so it sees the props the handlers'
// state produced. A controlled control uses it to put a rejected edit back.
var __pulpDispatchDepth__ = 0;
function __pulpRunDispatchBatch__(body, args) {
    var outermost = __pulpDispatchDepth__ === 0;
    var result;
    ++__pulpDispatchDepth__;
    try {
        if (outermost && typeof __pulpRunHostCallback__ === 'function')
            __pulpRunHostCallback__(function() { result = body.apply(null, args); });
        else
            result = body.apply(null, args);
    } catch (e) {
        // The batch commits as the hook returns, outside the handlers' own
        // try/catch, so an error raised while committing surfaces here.
        __pulpReportDispatchError__(args[0], args[1], e);
    } finally {
        --__pulpDispatchDepth__;
    }
    if (outermost && typeof __pulpAfterDiscreteDispatch__ === 'function') {
        try { __pulpAfterDiscreteDispatch__(args[0], args[1]); }
        catch (e) { __pulpReportDispatchError__(args[0], args[1], e); }
    }
    return result;
}
// A handler that dispatches an event its own handler answers re-enters without
// end. QuickJS's stack check turns that into a catchable error where it is
// compiled in, but CHOC omits it under MSVC, so the same script exhausts the C
// stack and kills the host there. Real nesting (a key that clicks, a click that
// focuses) is a handful of levels; past the cap the dispatch is refused and
// reported like any other handler error, on every platform.
var __pulpMaxDispatchDepth__ = 32;
function __pulpDispatchTooDeep__(id, eventName) {
    if (__pulpDispatchDepth__ < __pulpMaxDispatchDepth__) return false;
    __pulpReportDispatchError__(id, eventName,
        new Error('dispatch nested more than ' + __pulpMaxDispatchDepth__ + ' levels deep'));
    return true;
}
// A dispatch made inside an open batch already joins it, so it runs the body
// here instead of through __pulpRunDispatchBatch__: each nesting level (a key
// that clicks, a click that focuses) then costs one frame instead of three,
// which matters under QuickJS's stack limit. Depth and error containment are
// the same as the batched path.
function __dispatchCallbackOnly__(id, eventName) {
    if (__pulpDispatchDepth__ > 0) {
        if (__pulpDispatchTooDeep__(id, eventName)) return 0;
        ++__pulpDispatchDepth__;
        try { return __pulpDispatchCallbackOnlyUnbatched__.apply(null, arguments) || 0; }
        catch (e) { __pulpReportDispatchError__(id, eventName, e); return 0; }
        finally { --__pulpDispatchDepth__; }
    }
    return __pulpRunDispatchBatch__(__pulpDispatchCallbackOnlyUnbatched__, arguments) || 0;
}
function __dispatch__(id, eventName) {
    if (__pulpDispatchDepth__ > 0) {
        if (__pulpDispatchTooDeep__(id, eventName)) return undefined;
        ++__pulpDispatchDepth__;
        try { return __pulpDispatchUnbatched__.apply(null, arguments); }
        catch (e) { __pulpReportDispatchError__(id, eventName, e); return undefined; }
        finally { --__pulpDispatchDepth__; }
    }
    return __pulpRunDispatchBatch__(__pulpDispatchUnbatched__, arguments);
}
)";

} // namespace

std::string dispatch_prelude_js() {
    return std::string(kDispatchPrelude) + kDispatchBatchPrelude;
}

void BridgeCallbackState::retire_dispatch() noexcept {
    std::lock_guard<std::recursive_mutex> lock(dispatch_mutex_);
    alive.store(false, std::memory_order_release);
    // A callback closure can outlive its bridge. Drop the root so a late
    // dispatch raises no gate on a tree this bridge no longer serves.
    dispatch_root_ = nullptr;
}

BridgeCallbackScope::BridgeCallbackScope(
    const std::shared_ptr<BridgeCallbackState>& state) noexcept
    : state_(state) {
    if (!state_) return;
    if (View* root = state_->dispatch_root())
        lease_.emplace(*root, DispatchLease::Drain::deferred);
}

BridgeCallbackScope::~BridgeCallbackScope() = default;

std::string js_string_literal(std::string_view text) {
    return choc::json::toString(choc::value::createString(std::string(text)), false);
}

void safe_dispatch_eval(const std::shared_ptr<BridgeCallbackState>& alive,
                        ScriptEngine* engine,
                        const std::string& js,
                        const char* context) {
    PULP_TRACE_SCOPE_NAMED("js", "dom_event_dispatch");
    if (!alive || engine == nullptr) return;
    // The handler may close the editor. That frees the views, and with them the
    // closure `alive` belongs to, so hold a copy; and the engine, so keep it
    // until the script has returned even if the caller opened no scope.
    const auto state = alive;
    EditorCallScope call;
    std::lock_guard<std::recursive_mutex> lock(state->dispatch_mutex());
    if (!state->load(std::memory_order_acquire) || !state->engine_alive())
        return;
    try {
        if (!static_cast<bool>(*engine)) return;
        {
            PULP_TRACE_SCOPE_NAMED("js", "dom_event_evaluate");
            engine->evaluate(js);
            // A handler that returned with spans still open would nest every
            // later slice under them. Close them here, loudly.
            js_trace::force_close_open_scopes(context);
        }
        // Pump microtasks so React setState commits (and any queueMicrotask /
        // Promise.then continuations scheduled by the handler) before the next
        // event arrives. Without this, drag-style interactions see stale state
        // on the immediately-following pointermove and silently bail.
        {
            PULP_TRACE_SCOPE_NAMED("js", "dom_event_microtask_pump");
            engine->pump_message_loop();
            js_trace::force_close_open_scopes(context);
        }
    } catch (const std::exception& e) {
        std::cerr << "WidgetBridge " << context << " error: " << e.what() << "\n";
    } catch (...) {
        std::cerr << "WidgetBridge " << context << " error: unknown exception\n";
    }
}

void safe_dispatch_eval(ScriptEngine& engine, const std::string& js, const char* context) {
    // The no-flag path targets a known-valid engine reference; delegate through
    // an always-alive flag so both overloads share one implementation.
    static const auto always_alive =
        std::make_shared<BridgeCallbackState>(nullptr);
    safe_dispatch_eval(always_alive, &engine, js, context);
}

void dispatch_event(const std::shared_ptr<BridgeCallbackState>& alive,
                    ScriptEngine* engine,
                    std::string_view id,
                    const std::string& event_name,
                    std::string_view payload_expr) {
    std::string js = "__dispatch__(" + js_string_literal(id) + ", '" + event_name + "', ";
    js.append(payload_expr.data(), payload_expr.size());
    js += ")";
    safe_dispatch_eval(alive, engine, js, event_name.c_str());
}

void dispatch_event(ScriptEngine& engine,
                    std::string_view id,
                    const std::string& event_name,
                    std::string_view payload_expr) {
    static const auto always_alive =
        std::make_shared<BridgeCallbackState>(nullptr);
    dispatch_event(always_alive, &engine, id, event_name, payload_expr);
}

void dispatch_callback_only(const std::shared_ptr<BridgeCallbackState>& alive,
                            ScriptEngine* engine,
                            std::string_view id,
                            const std::string& event_name,
                            std::string_view payload_expr) {
    std::string js = "__dispatchCallbackOnly__(" + js_string_literal(id) +
                     ", '" + event_name + "', ";
    js.append(payload_expr.data(), payload_expr.size());
    js += ")";
    safe_dispatch_eval(alive, engine, js, event_name.c_str());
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
        // not the claim — the hook reports "handled" only when a JS listener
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
    // verbatim. Call sites MUST pass trusted literals only — never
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

} // namespace pulp::view
