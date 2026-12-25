#include <pulp/format/vst3_contract_view.hpp>

#include <pulp/format/processor.hpp>
#include <pulp/format/vst3_adapter.hpp>
#include <pulp/state/store.hpp>

#include <pluginterfaces/base/keycodes.h>

#if defined(__linux__)
#include "host_run_loop_lease.hpp"
#include "vst3_host_run_loop.hpp"
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>

namespace pulp::format::vst3 {

using namespace Steinberg;

#if defined(__linux__)
struct HostRunLoopLeaseBox {
    explicit HostRunLoopLeaseBox(platform::HostRunLoop& loop) : lease(loop) {}
    detail::HostRunLoopLease lease;
};
#endif

ContractPlugView* ContractPlugView::create(PulpVst3Processor& owner, Processor& processor,
                                           state::StateStore& store, EditorFactory& factory,
                                           HostActionHandler host_action) {
    auto* view = new ContractPlugView(owner);
    ContractEditorSession::HostHooks hooks;
    hooks.request_resize = [view](const EditorSize& size) {
        if (view->plugFrame == nullptr)
            return false;
        const double scale = view->session_ ? view->session_->size().scale : size.scale;
        return view->pixels_.request(
            {size.width, size.height}, scale, [view](detail::PixelSize px) {
                ViewRect rect(0, 0, static_cast<int32>(px.width), static_cast<int32>(px.height));
                return view->plugFrame->resizeView(view, &rect) == kResultTrue;
            });
    };
    // Fit the editor into the window the host keeps instead of letting it be
    // clipped.
    hooks.correction_refused = [view] {
        auto fits = view->pixels_.fit_window(view->session_->size().scale);
        bool snapped = false;
        if (fits)
            view->session_->set_host_size(fits->width, fits->height, snapped);
    };
    hooks.host_action = std::move(host_action);
    view->session_ = ContractEditorSession::create(processor, store, factory, std::move(hooks));
    if (!view->session_) {
        view->owner_ = nullptr;
        view->release();
        return nullptr;
    }
    const auto size = view->session_->size();
    const auto px = view->pixels_.to_host({size.width, size.height}, size.scale);
    view->rect = ViewRect(0, 0, static_cast<int32>(px.width), static_cast<int32>(px.height));
    return view;
}

ContractPlugView::ContractPlugView(PulpVst3Processor& owner)
    : CPluginView(nullptr), owner_(&owner) {}

ContractPlugView::~ContractPlugView() {
    // Destroying the session invalidates an editor the host never detached.
    session_.reset();
#if defined(__linux__)
    run_loop_lease_.reset();
    run_loop_.reset();
#endif
    if (owner_ != nullptr)
        owner_->forget_contract_view(this);
}

void ContractPlugView::owner_terminated() {
    // The host still holds this view, so its NSView is alive: close the editor
    // in order rather than invalidating it.
    if (session_)
        session_->close_for_owner();
    owner_ = nullptr;
}

NativeParentKind ContractPlugView::parent_kind(FIDString type) {
    if (type == nullptr)
        return NativeParentKind::none;
    if (std::strcmp(type, kPlatformTypeNSView) == 0)
        return NativeParentKind::cocoa_view;
    if (std::strcmp(type, kPlatformTypeUIView) == 0)
        return NativeParentKind::uikit_view;
    if (std::strcmp(type, kPlatformTypeHWND) == 0)
        return NativeParentKind::win32_window;
    if (std::strcmp(type, kPlatformTypeX11EmbedWindowID) == 0)
        return NativeParentKind::x11_window;
    return NativeParentKind::none;
}

tresult PLUGIN_API ContractPlugView::isPlatformTypeSupported(FIDString type) {
    const auto kind = parent_kind(type);
    if (editor() == nullptr || kind == NativeParentKind::none)
        return kResultFalse;
    return editor()->supports_parent(kind) ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API ContractPlugView::attached(void* parent, FIDString type) {
    const auto kind = parent_kind(type);
    if (!session_ || parent == nullptr || kind == NativeParentKind::none)
        return kResultFalse;
    NativeParent native;
    native.kind = kind;
    if (kind == NativeParentKind::x11_window)
        native.window_id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(parent));
    else
        native.handle = parent;
    if (!session_->attach(native))
        return kResultFalse;
    // The window the editor is in now may have another scale than the one it
    // reported a size at.
    ask_for_current_pixels();
    return CPluginView::attached(parent, type);
}

tresult PLUGIN_API ContractPlugView::setFrame(IPlugFrame* frame) {
#if defined(__linux__)
    // A frame brings its own run loop: let go of the previous one first (this
    // stops the editor's posts and timers under it), then lend the new one.
    run_loop_lease_.reset();
    run_loop_.reset();
#endif
    const auto result = CPluginView::setFrame(frame);
#if defined(__linux__)
    if (frame != nullptr) {
        if (auto loop = HostRunLoop::from_frame(frame)) {
            run_loop_ = std::move(loop);
            run_loop_lease_ = std::make_unique<HostRunLoopLeaseBox>(*run_loop_);
        }
    }
#endif
    return result;
}

tresult PLUGIN_API ContractPlugView::removed() {
    if (session_)
        session_->detach();
    pixels_.reset();
    return CPluginView::removed();
}

EditorKeyEvent ContractPlugView::key_event(char16 key, int16 key_code, int16 modifiers,
                                           bool is_down) {
    EditorKeyEvent event;
    event.is_down = is_down;
    switch (key_code) {
    case KEY_SPACE:
        event.key = EditorKey::space;
        break;
    case KEY_RETURN:
    case KEY_ENTER:
        event.key = EditorKey::enter;
        break;
    case KEY_TAB:
        event.key = EditorKey::tab;
        break;
    case KEY_BACK:
        event.key = EditorKey::backspace;
        break;
    case KEY_ESCAPE:
        event.key = EditorKey::escape;
        break;
    case KEY_DELETE:
        event.key = EditorKey::delete_forward;
        break;
    case KEY_LEFT:
        event.key = EditorKey::left;
        break;
    case KEY_RIGHT:
        event.key = EditorKey::right;
        break;
    case KEY_UP:
        event.key = EditorKey::up;
        break;
    case KEY_DOWN:
        event.key = EditorKey::down;
        break;
    case KEY_HOME:
        event.key = EditorKey::home;
        break;
    case KEY_END:
        event.key = EditorKey::end;
        break;
    case KEY_PAGEUP:
        event.key = EditorKey::page_up;
        break;
    case KEY_PAGEDOWN:
        event.key = EditorKey::page_down;
        break;
    default:
        break;
    }
    if (key == static_cast<char16>(u' '))
        event.key = EditorKey::space;
    if (key != 0)
        event.character = static_cast<char32_t>(key);
    else if (event.key == EditorKey::space)
        event.character = U' ';

    std::uint8_t mods = 0;
    if ((modifiers & kShiftKey) != 0)
        mods |= editor_modifier_shift;
    if ((modifiers & kAlternateKey) != 0)
        mods |= editor_modifier_alt;
    // VST3's kCommandKey is Command on macOS and Ctrl on Windows and Linux;
    // kControlKey is the macOS Control key.
#if defined(__APPLE__)
    if ((modifiers & kCommandKey) != 0)
        mods |= editor_modifier_command;
#else
    if ((modifiers & kCommandKey) != 0)
        mods |= editor_modifier_control;
#endif
    if ((modifiers & kControlKey) != 0)
        mods |= editor_modifier_control;
    event.modifiers = mods;
    return event;
}

tresult ContractPlugView::offer(const EditorKeyEvent& event) {
    // kResultFalse hands the key back to the host: Space then reaches the
    // host's transport, which is what forward means.
    if (!session_)
        return kResultFalse;
    return session_->offer_key(event) == KeyDisposition::consumed ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API ContractPlugView::onKeyDown(char16 key, int16 keyCode, int16 modifiers) {
    return offer(key_event(key, keyCode, modifiers, true));
}

tresult PLUGIN_API ContractPlugView::onKeyUp(char16 key, int16 keyCode, int16 modifiers) {
    return offer(key_event(key, keyCode, modifiers, false));
}

tresult PLUGIN_API ContractPlugView::getSize(ViewRect* size) {
    if (size == nullptr)
        return kInvalidArgument;
    if (editor() == nullptr)
        return kResultFalse;
    const auto s = session_->size();
    const auto px = pixels_.report({s.width, s.height}, s.scale);
    *size = ViewRect(0, 0, static_cast<int32>(px.width), static_cast<int32>(px.height));
    return kResultTrue;
}

tresult PLUGIN_API ContractPlugView::onSize(ViewRect* newSize) {
    if (newSize == nullptr)
        return kInvalidArgument;
    if (!session_ || newSize->getWidth() <= 0 || newSize->getHeight() <= 0)
        return kResultFalse;
    // A host that lets the user drag its window frame may call onSize without
    // asking checkSizeConstraint. The editor still gets a size inside its
    // limits and aspect; once the host's sizes settle the session asks the
    // host for that size back (resizeView), so the window does not keep a
    // margin the editor never paints.
    detail::PixelSize px{static_cast<std::uint32_t>(newSize->getWidth()),
                         static_cast<std::uint32_t>(newSize->getHeight())};
    const double scale = session_->size().scale;
    const auto proposed = pixels_.to_logical(px, scale);
    auto taken = proposed;
    bool snapped = false;
    // The host's window, even when the editor takes less of it. Recorded first,
    // because the editor may ask for another one while it takes this size.
    pixels_.agree(proposed, px, scale);
    if (!session_->set_host_size(taken.width, taken.height, snapped))
        return kResultFalse;
    px = pixels_.to_host(taken, scale);
    ViewRect applied(0, 0, static_cast<int32>(px.width), static_cast<int32>(px.height));
    const auto result = CPluginView::onSize(&applied);
    return result;
}

tresult PLUGIN_API ContractPlugView::setContentScaleFactor(ScaleFactor factor) {
    if (!session_ || !session_->set_scale(static_cast<double>(factor)))
        return kResultFalse;
    ask_for_current_pixels();
    return kResultTrue;
}

void ContractPlugView::ask_for_current_pixels() {
    if (pixels_.stale(session_->size().scale))
        session_->request_current_size();
}

tresult PLUGIN_API ContractPlugView::onFocus(TBool state) {
    if (editor() == nullptr)
        return kResultFalse;
    session_->focus_changed(state != 0);
    return kResultTrue;
}

tresult PLUGIN_API ContractPlugView::canResize() {
    return session_ && session_->resizable() ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API ContractPlugView::checkSizeConstraint(ViewRect* rect) {
    if (rect == nullptr)
        return kInvalidArgument;
    if (!session_ || rect->getWidth() <= 0 || rect->getHeight() <= 0)
        return kResultFalse;
    detail::PixelSize px{static_cast<std::uint32_t>(rect->getWidth()),
                         static_cast<std::uint32_t>(rect->getHeight())};
    if (!pixels_.fit(px, session_->size().scale,
                     [this](auto& w, auto& h) { return session_->constrain(w, h); }))
        return kResultFalse;
    rect->right = rect->left + static_cast<int32>(px.width);
    rect->bottom = rect->top + static_cast<int32>(px.height);
    return kResultTrue;
}

} // namespace pulp::format::vst3
