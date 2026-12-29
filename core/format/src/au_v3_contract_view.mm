// The AU v3 contract view; see au_v3_contract_view.h.
//
// Compiled into the AU v3 framework (macOS) and the AU v3 extension (iOS)
// beside the view controllers, and names no view, canvas or render type: the
// editor is the UI package's, opened through a ContractEditorSession.

#if __has_feature(objc_arc)
#error "au_v3_contract_view.mm is manual reference counting; do not compile it with -fobjc-arc"
#endif

#include "au_v3_contract_view.h"

#include <pulp/format/detail/main_thread_timer.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/runtime/log.hpp>

#if TARGET_OS_OSX
#include <pulp/format/detail/appkit_contract_key.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>

@implementation PULP_AUV3_CONTRACT_VIEW_CLASS {
    std::shared_ptr<pulp::format::ContractEditorSession> _session;
    PulpAUv3ContractResizeRequest _resizeRequest;
    // True while the editor is moving this view's frame, so the change is not
    // echoed back to it as a host resize.
    BOOL _applyingEditorSize;
    // The last scale handed to the editor, so a scale change is noticed on
    // layout (UIKit's trait callbacks are deprecated for this).
    CGFloat _pushedScale;
}

+ (instancetype)openViewForProcessor:(pulp::format::Processor*)processor
                               store:(pulp::state::StateStore*)store
                            registry:(pulp::format::ContractSessionRegistry*)registry
                       resizeRequest:(PulpAUv3ContractResizeRequest)resizeRequest {
    if (processor == nullptr || store == nullptr)
        return nil;
    auto* factory = processor->editor_factory();
    if (factory == nullptr)
        return nil;

    PULP_AUV3_CONTRACT_VIEW_CLASS* view = [[self alloc] initWithFrame:CGRectZero];
    view->_resizeRequest = [resizeRequest copy];

    pulp::format::ContractEditorSession::HostHooks hooks;
#if TARGET_OS_OSX
    // Keys reach this view from AppKit, after its key-equivalent pass has
    // already shown them to the editor's own view.
    hooks.keys_after_native_pass = true;
#endif
    // The view owns the session, so it outlives every hook call.
    // BOOL is not bool on Intel Macs, so the return type is stated.
    hooks.request_resize = [view](const pulp::format::EditorSize& requested) -> bool {
        if (view->_resizeRequest == nil)
            return false;
        // The host may drop the view, or close it, while it resizes.
        [[view retain] autorelease];
        return [view requestEditorSize:CGSizeMake(requested.width, requested.height)];
    };
    // Same route as a processor's own flag: the adapter tells the host.
    hooks.host_action = [processor](const pulp::format::HostActionRequest& request) {
        if (request.action != pulp::format::HostAction::mark_state_dirty)
            return false;
        processor->flag_state_dirty();
        return true;
    };
    auto session =
        pulp::format::ContractEditorSession::create(*processor, *store, *factory, std::move(hooks));
    if (!session) {
        [view release];
        return nil;
    }
    // Shared: the audio unit's registry may hold the session past this view
    // while it closes the editor on the main thread.
    view->_session = std::shared_ptr<pulp::format::ContractEditorSession>(std::move(session));
    [view applyEditorSize];

    pulp::format::NativeParent parent;
#if TARGET_OS_OSX
    parent.kind = pulp::format::NativeParentKind::cocoa_view;
#else
    parent.kind = pulp::format::NativeParentKind::uikit_view;
#endif
    parent.handle = (__bridge void*)view;
    if (!view->_session->attach(parent)) {
        pulp::runtime::log_error("AU v3 editor: the editor did not attach to its view");
        [view closeEditor];
        [view release];
        return nil;
    }
    // The editor may report its size only once attached.
    [view applyEditorSize];
    if (registry != nullptr)
        view->_session->register_with(*registry);
    return [view autorelease];
}

- (pulp::format::ContractEditorSession*)session {
    return _session.get();
}

- (pulp::format::EditorAutomation*)editorAutomation {
    if (!_session || _session->editor() == nullptr)
        return nullptr;
    return _session->editor()->automation();
}

- (void)closeEditor {
    // First: a view that is closing answers no resize request.
    [_resizeRequest release];
    _resizeRequest = nil;
    if (const auto session = std::move(_session))
        session->detach();
}

- (void)dealloc {
    [self closeEditor];
    [super dealloc];
}

#pragma mark Sizing

// Move this view to the editor's size without echoing the change back to it.
- (void)applyEditorSize {
    if (!_session || _session->editor() == nullptr)
        return;
    const auto size = _session->size();
    [self setFrameWithoutEcho:CGSizeMake(size.width, size.height)];
}

- (void)setFrameWithoutEcho:(CGSize)size {
    const BOOL previous = _applyingEditorSize;
    _applyingEditorSize = YES;
#if TARGET_OS_OSX
    [super setFrameSize:NSSizeFromCGSize(size)];
#else
    CGRect frame = self.frame;
    frame.size = size;
    self.frame = frame;
#endif
    _applyingEditorSize = previous;
}

// The editor asks the host to resize (or the session asks for the size it
// snapped a host size to). AU v3 has no accept or refuse callback: the
// controller publishes preferredContentSize and resizes its own view, and the
// host follows. Refused (false) when the controller has none to ask. The
// session records an editor-origin request before this runs and cancels any
// pending snapped-size request, so a newer request always supersedes an older
// one.
- (BOOL)requestEditorSize:(CGSize)size {
    if (!pulp::format::detail::is_main_thread() || !_resizeRequest || size.width < 1.0 ||
        size.height < 1.0)
        return NO;
    const BOOL previous = _applyingEditorSize;
    _applyingEditorSize = YES;
    // Kept while it runs: the host may close this view in it.
    PulpAUv3ContractResizeRequest request = [_resizeRequest retain];
    const BOOL accepted = request(size);
    [request release];
    _applyingEditorSize = previous;
    if (accepted) {
        // The host decides the view's size: follow its container once it has
        // one, so a request the host has not followed yet never leaves this
        // view bigger or smaller than its parent. Without a parent, take the
        // requested size.
        if (self.superview != nil)
            [self setFrameWithoutEcho:self.superview.bounds.size];
        else
            [self setFrameWithoutEcho:size];
        // The frame reached the requested size: the host's acknowledgment, so
        // the editor takes the size it asked for. A host that has not followed
        // yet acknowledges through hostResizedTo: when it does.
        const CGSize now = self.frame.size;
        if (_session && now.width == size.width && now.height == size.height)
            [self takeHostSize:now];
    }
    return accepted;
}

// A size the host chose, without asking the editor first. The session gives the
// editor the size inside its limits at once, takes an acknowledged editor
// request as is, and asks the host for the snapped size (through the
// request_resize hook) only after the host has stopped resizing, so a live drag
// is never fought. A fixed-size editor takes no host size.
- (void)takeHostSize:(CGSize)size {
    if (!_session)
        return;
    auto width = static_cast<std::uint32_t>(size.width);
    auto height = static_cast<std::uint32_t>(size.height);
    if (_session->editor() == nullptr) {
        _session->set_size(width, height);
        return;
    }
    bool snapped = false;
    _session->set_host_size(width, height, snapped);
}

- (void)hostResizedTo:(CGSize)size {
    if (_applyingEditorSize || !_session || size.width < 1.0 || size.height < 1.0)
        return;
    [self takeHostSize:size];
}

- (void)pushScale {
    if (!_session || self.window == nil)
        return;
#if TARGET_OS_OSX
    _session->set_scale(self.window.backingScaleFactor);
#else
    const CGFloat scale = self.window.screen.scale;
    if (scale > 0.0 && scale != _pushedScale) {
        _pushedScale = scale;
        _session->set_scale(scale);
    }
#endif
}

#if TARGET_OS_OSX

- (BOOL)isFlipped {
    return YES;
}

// The view takes keys (keyDown:/keyUp: below), so it can be the window's first
// responder; a key the editor declines continues up the responder chain.
- (BOOL)acceptsFirstResponder {
    return YES;
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    [self hostResizedTo:NSSizeToCGSize(newSize)];
}

- (void)viewWillMoveToWindow:(NSWindow*)window {
    [super viewWillMoveToWindow:window];
    if (_session)
        _session->visibility_changed(window != nil);
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    [self pushScale];
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    [self pushScale];
}

- (BOOL)offerKey:(NSEvent*)event down:(BOOL)down {
    if (!_session)
        return NO;
    const auto key = pulp::format::detail::appkit_contract_key_event(
        event.keyCode, event.charactersIgnoringModifiers, event.modifierFlags, down,
        down && event.isARepeat);
    return _session->offer_key(key) == pulp::format::KeyDisposition::consumed;
}

- (void)keyDown:(NSEvent*)event {
    if (![self offerKey:event down:YES])
        [super keyDown:event]; // up the responder chain to the host
}

- (void)keyUp:(NSEvent*)event {
    if (![self offerKey:event down:NO])
        [super keyUp:event];
}

#else // iOS

- (void)layoutSubviews {
    [super layoutSubviews];
    [self hostResizedTo:self.bounds.size];
    [self pushScale];
}

- (void)willMoveToWindow:(UIWindow*)window {
    [super willMoveToWindow:window];
    if (_session)
        _session->visibility_changed(window != nil);
}

- (void)didMoveToWindow {
    [super didMoveToWindow];
    [self pushScale];
}

#endif

@end
