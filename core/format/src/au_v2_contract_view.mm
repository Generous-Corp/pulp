// AU v2 Cocoa view factory for a processor that supplies an editor factory
// (`Processor::editor_factory()`, see pulp/format/editor_host.hpp).
//
// pulp_add_plugin compiles this into the *_AU module of a plug-in that
// declares `UI <package>`. Such a plug-in links no Pulp view layer (UI implies
// NO_EDITOR), so this file names no view, canvas or render type: the editor
// is the UI package's, opened through a ContractEditorSession.
//
// The host finds the factory through kAudioUnitProperty_CocoaUI and asks it
// for a view. The factory returns a container NSView that owns the session;
// the editor is attached into that container at once, so the container is the
// editor's NativeParent for its whole life. The mapping:
//
//   uiViewForAudioUnit:withSize:   -> a session (factory create) attached to
//                                     the container, sized to the editor
//   container -setFrameSize:       -> Editor::set_size() (the host resized it;
//                                     a resizable editor's limits and locked aspect
//                                     are applied to the frame first)
//   container backing scale change -> Editor::set_size() with the new scale
//   container moves into / out of a window -> Editor::visibility_changed()
//   key events reaching the container -> Editor::offer_key(); a forwarded key
//                                     continues up the responder chain to the
//                                     host, so Space stays its transport key
//   container deallocates          -> every gesture released, Editor::detach()
//   AU instance disposed first     -> its ContractSessionRegistry closes the
//                                     editor in order (gestures released,
//                                     Editor::detach(), destroyed); the
//                                     container is still alive, so the editor
//                                     is never invalidated here. Disposed off
//                                     the main thread, the gestures are
//                                     released and the store cut at once and
//                                     the close is posted to the main thread,
//                                     never waited for. Cutting the store does
//                                     wait for a parameter call already running
//                                     on the main thread, so a host that
//                                     disposes off the main thread while holding
//                                     a lock that call needs would hang (AU's
//                                     threading model already rules that out);
//                                     such a wait is logged after a second
//
// Idle runs from the session's own main-thread timer. Edits go through the session's StateStoreParamPort
// into the AU instance's store, which the adapter already reports to the host.
//
// Class names are per plug-in (PULP_AU_CONTRACT_VIEW_FACTORY_CLASS and
// PULP_AU_CONTRACT_HOST_VIEW_CLASS, set by pulp_add_plugin): Objective-C class
// names are process-global, so two Pulp AUs in one host must not share them.

#import <AudioToolbox/AudioToolbox.h>
#import <AudioUnit/AUCocoaUIView.h>
#import <Cocoa/Cocoa.h>

#include <pulp/format/au_v2_common.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/detail/appkit_contract_key.hpp>
#include <pulp/format/detail/au_resize_trace.hpp>
#include <pulp/format/detail/au_v2_resize_accept.hpp>
#include <pulp/format/detail/editor_environment.hpp>
#include <pulp/format/detail/editor_size_constraint.hpp>
#include <pulp/format/host_quirks.hpp>
#include <pulp/format/host_version.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/runtime/log.hpp>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#ifndef PULP_AU_CONTRACT_VIEW_FACTORY_CLASS
#define PULP_AU_CONTRACT_VIEW_FACTORY_CLASS PulpAUContractViewFactory
#endif
#ifndef PULP_AU_CONTRACT_HOST_VIEW_CLASS
#define PULP_AU_CONTRACT_HOST_VIEW_CLASS PulpAUContractHostView
#endif
#define PULP_AU_CONTRACT_STRINGIFY_IMPL(x) #x
#define PULP_AU_CONTRACT_STRINGIFY(x) PULP_AU_CONTRACT_STRINGIFY_IMPL(x)

namespace pulp::format::au {

#if defined(PULP_AU_V2_TEST_HOOKS)
namespace {
std::optional<bool> g_follow_container_override;
}
#endif

/// Whether this host resizes the editor view's enclosing container to match
/// the view (Logic).
bool contract_resize_follows_container() {
#if defined(PULP_AU_V2_TEST_HOOKS)
    if (g_follow_container_override)
        return *g_follow_container_override;
#endif
    static const bool follows = [] {
        const auto info = pulp::format::detect_host_info();
        return pulp::format::resolved_quirks(info.type, info.version).logic_au_v2_container_resize;
    }();
    return follows;
}

#if defined(PULP_AU_V2_TEST_HOOKS)
/// Test seam: force `contract_resize_follows_container()`; nullopt restores
/// host detection. Compiled only into test targets, never into a plug-in.
void set_contract_resize_follows_container_for_testing(std::optional<bool> follows) {
    g_follow_container_override = follows;
}
#endif

/// The contract's key event for an AppKit key event.
EditorKeyEvent contract_key_event(unsigned short key_code, NSString* characters,
                                  NSEventModifierFlags flags, bool is_down, bool is_repeat) {
    return detail::appkit_contract_key_event(key_code, characters, flags, is_down, is_repeat);
}

} // namespace pulp::format::au

namespace {

// Marks a change of the view's own frame. A host whose container follows the
// view resizes that container inside the change, and following it back would
// apply the change again, without end.
class HoldFrame {
  public:
    explicit HoldFrame(bool& held) : held_(held), before_(held) {
        held_ = true;
    }
    ~HoldFrame() {
        held_ = before_;
    }
    HoldFrame(const HoldFrame&) = delete;
    HoldFrame& operator=(const HoldFrame&) = delete;

  private:
    bool& held_;
    bool before_;
};

constexpr NSAutoresizingMaskOptions kFollowsContainer = NSViewWidthSizable | NSViewHeightSizable;

} // namespace

// The container the host embeds. It owns the session; the editor draws into it.
@interface PULP_AU_CONTRACT_HOST_VIEW_CLASS : NSView {
    std::shared_ptr<pulp::format::ContractEditorSession> _session;
    bool _applyingEditorSize;
    bool _editorResizeActive;
    bool _frameHeld;       // the view's own frame is changing: do not follow the container
    bool _containerResize; // the container's change sets the frame, not the host
    // The size that follows the container. The editor's limits can keep the
    // frame larger or smaller; the container's changes count from this one, so
    // a container that shrinks below the limits and grows back fits again.
    NSSize _followedSize;
    unsigned _hostFrameCount; // host-made frame changes, for the resize trace
}
- (void)adoptSession:(std::shared_ptr<pulp::format::ContractEditorSession>)session;
- (pulp::format::ContractEditorSession*)session;
- (void)applyEditorSize;
- (bool)requestEditorSize:(const pulp::format::EditorSize&)requested;
@end

@implementation PULP_AU_CONTRACT_HOST_VIEW_CLASS

- (void)adoptSession:(std::shared_ptr<pulp::format::ContractEditorSession>)session {
    _session = std::move(session);
}

- (pulp::format::ContractEditorSession*)session {
    return _session.get();
}

- (BOOL)isFlipped {
    return YES;
}

// Size the container to the editor without echoing the change back to it.
- (void)applyEditorSize {
    if (!_session || _session->editor() == nullptr)
        return;
    const auto size = _session->size();
    PULP_AU_RESIZE_TRACE("contract apply-editor-size view=%p %ux%u (frame was %.0fx%.0f)",
                         (__bridge void*)self, size.width, size.height, self.frame.size.width,
                         self.frame.size.height);
    _applyingEditorSize = true;
    [super setFrameSize:NSMakeSize(size.width, size.height)];
    _applyingEditorSize = false;
    _followedSize = self.frame.size;
}

- (void)resizeWithOldSuperviewSize:(NSSize)oldSize {
    // A host that chose another mask gets AppKit's own rule for it.
    if (self.autoresizingMask != kFollowsContainer) {
        if (!_frameHeld)
            [super resizeWithOldSuperviewSize:oldSize];
        return;
    }
    const NSSize size = self.superview.bounds.size;
    _followedSize.width += size.width - oldSize.width;
    _followedSize.height += size.height - oldSize.height;
    if (_frameHeld)
        return;
    _containerResize = true;
    [self setFrameSize:NSMakeSize(std::max(_followedSize.width, 0.0),
                                  std::max(_followedSize.height, 0.0))];
    _containerResize = false;
}

// AppKit may tell the host about the change only at the end of setFrame:.
- (void)setFrame:(NSRect)newFrame {
    const HoldFrame hold(_frameHeld);
    [super setFrame:newFrame];
    _followedSize = self.frame.size;
}

// A host that resizes the view by hand never asks the editor first (AU v2 has
// no size negotiation). The editor gets a size inside its limits and aspect at
// once; the frame itself is moved there by the session's snapped-size request
// (a setFrameSize: through the request_resize hook) only after the host has
// stopped resizing it, so a live drag is never fought. A fixed-size editor
// takes no host size: the frame returns to its size the same way.
- (void)setFrameSize:(NSSize)newSize {
    {
        const HoldFrame hold(_frameHeld);
        [super setFrameSize:newSize];
    }
    if (!_applyingEditorSize && !_containerResize)
        _followedSize = newSize;
    if (_applyingEditorSize || !_session || newSize.width < 1.0 || newSize.height < 1.0)
        return;
    ++_hostFrameCount;
    auto width = static_cast<std::uint32_t>(newSize.width);
    auto height = static_cast<std::uint32_t>(newSize.height);
    if (_session->editor() == nullptr) {
        _session->set_size(width, height);
        return;
    }
    bool snapped = false;
    _session->set_host_size(width, height, snapped);
    PULP_AU_RESIZE_TRACE("contract host-frame#%u view=%p host=%.0fx%.0f editor=%ux%u snap=%d "
                         "window=%d superview=%.0fx%.0f",
                         _hostFrameCount, (__bridge void*)self, newSize.width, newSize.height,
                         width, height, snapped ? 1 : 0, self.window != nil ? 1 : 0,
                         self.superview.frame.size.width, self.superview.frame.size.height);
}

// The editor's own resize request. AU v2 has no resize request: the host
// follows the container's frame, so the request is a frame change that counts
// as accepted only when the editor takes the size, the frame ends at exactly
// that size and origin and, under a host that resizes its enclosing container
// to match (Logic), the container does too (detail::resize_request_accepted).
// True always means set_size() followed. Anything else restores the frame's
// origin and the editor's captured size, then reconciles the frame to whatever
// size the editor reports, even if it refuses the restore. A size the editor's
// own limits would change is refused rather than negotiated. Main thread only,
// and never nested. A frame change the host makes while this runs is swallowed.
- (bool)requestEditorSize:(const pulp::format::EditorSize&)requested {
    using pulp::format::detail::FrameSize;
    if (![NSThread isMainThread] || _editorResizeActive || !_session ||
        _session->editor() == nullptr || requested.width == 0 || requested.height == 0)
        return false;
    auto request_width = requested.width;
    auto request_height = requested.height;
    PULP_AU_RESIZE_TRACE("contract request view=%p %ux%u pending=%d frame=%.0fx%.0f",
                         (__bridge void*)self, request_width, request_height,
                         _session->has_pending_resize(request_width, request_height) ? 1 : 0,
                         self.frame.size.width, self.frame.size.height);
    const FrameSize wanted{static_cast<double>(request_width), static_cast<double>(request_height)};
    const NSRect previous = self.frame;
    const auto current = _session->size();
    NSView* container = self.superview;
    const NSRect previous_container = container != nil ? container.frame : NSZeroRect;
    const bool follow_container = pulp::format::au::contract_resize_follows_container();
    // Already at the size: accepted without a change, but by the same rule as
    // a change, so a host whose container does not match is not told yes.
    if (current.width == request_width && current.height == request_height &&
        pulp::format::detail::resize_request_accepted(
            wanted, {previous.size.width, previous.size.height}, true, follow_container,
            container != nil && self.window != nil,
            {previous_container.size.width, previous_container.size.height})) {
        if (_session->has_pending_resize(request_width, request_height)) {
            auto ack_width = request_width;
            auto ack_height = request_height;
            bool snapped = false;
            _session->set_host_size(ack_width, ack_height, snapped);
        }
        return true;
    }

    _editorResizeActive = true;
    const HoldFrame hold(_frameHeld);
    const bool editor_asked = _session->has_pending_resize(request_width, request_height);
    _applyingEditorSize = true;
    [super setFrameSize:NSMakeSize(wanted.width, wanted.height)];
    _applyingEditorSize = false;
    // An editor-origin request is acknowledged to the session (it is exempt
    // from the editor's own limits: the editor asked for this size); anything
    // else is a plain size.
    bool editor_took = false;
    if (_session->has_pending_resize(request_width, request_height)) {
        auto ack_width = request_width;
        auto ack_height = request_height;
        bool snapped = false;
        editor_took = _session->set_host_size(ack_width, ack_height, snapped);
    } else {
        editor_took = _session->set_size(request_width, request_height);
    }
    const NSRect after = self.frame;
    const NSRect after_container = container != nil ? container.frame : NSZeroRect;
    bool accepted = pulp::format::detail::resize_request_accepted(
        wanted, {after.size.width, after.size.height}, editor_took, follow_container,
        container != nil && self.window != nil,
        {after_container.size.width, after_container.size.height});
    if (accepted && follow_container && container != nil && self.window != nil)
        accepted = pulp::format::detail::same_frame_origin({after.origin.x, after.origin.y},
                                                           {previous.origin.x, previous.origin.y});
    if (!accepted) {
        // Restore the host-owned parent first, then this view, so the parent's
        // autoresizing mask cannot move an already-restored child twice.
        if (container != nil && follow_container)
            [container setFrame:previous_container];
        _applyingEditorSize = true;
        [super setFrame:previous];
        _applyingEditorSize = false;
        // A host frame change may have been refused before this request, so
        // the old frame is not necessarily the editor's original size.
        _session->set_size(current.width, current.height);
        const auto kept = _session->size();
        if (kept.width > 0 && kept.height > 0) {
            _applyingEditorSize = true;
            [super setFrameSize:NSMakeSize(kept.width, kept.height)];
            _applyingEditorSize = false;
        }
        // _followedSize keeps its value. It counts container changes, and the
        // container is back where it was (or never moved). The frame can be
        // larger than it: the editor's minimum size while the container is
        // smaller. Taking the frame here would add that difference to the next
        // container change and make the view too large.
    }
    // A size the editor chose is what follows the container from here on. One
    // that only brings the frame inside the editor's limits is not.
    if (accepted && editor_asked)
        _followedSize = self.frame.size;
    _editorResizeActive = false;
    PULP_AU_RESIZE_TRACE("contract request-result view=%p accepted=%d frame=%.0fx%.0f",
                         (__bridge void*)self, accepted ? 1 : 0, self.frame.size.width,
                         self.frame.size.height);
    return accepted;
}

- (void)viewWillMoveToWindow:(NSWindow*)window {
    [super viewWillMoveToWindow:window];
    PULP_AU_RESIZE_TRACE(
        "contract move-to-window view=%p window=%d frame=%.0fx%.0f content=%.0fx%.0f",
        (__bridge void*)self, window != nil ? 1 : 0, self.frame.size.width, self.frame.size.height,
        window.contentView.frame.size.width, window.contentView.frame.size.height);
    if (_session)
        _session->visibility_changed(window != nil);
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    if (_session && self.window != nil)
        _session->set_scale(self.window.backingScaleFactor);
}

- (bool)offerKey:(NSEvent*)event down:(bool)down {
    if (!_session)
        return false;
    const auto key =
        pulp::format::au::contract_key_event(event.keyCode, event.charactersIgnoringModifiers,
                                             event.modifierFlags, down, down && event.isARepeat);
    return _session->offer_key(key) == pulp::format::KeyDisposition::consumed;
}

- (void)keyDown:(NSEvent*)event {
    if (![self offerKey:event down:true])
        [super keyDown:event]; // up the responder chain to the host
}

- (void)keyUp:(NSEvent*)event {
    if (![self offerKey:event down:false])
        [super keyUp:event];
}

- (void)dealloc {
    // The host dropped the view: an orderly close, so the container is still
    // a valid parent while the editor detaches.
    // Taken first: a view that is deallocating answers no resize request.
    if (const auto session = std::move(_session))
        session->detach();
    [super dealloc];
}

@end

@interface PULP_AU_CONTRACT_VIEW_FACTORY_CLASS : NSObject <AUCocoaUIBase>
@end

@implementation PULP_AU_CONTRACT_VIEW_FACTORY_CLASS

- (unsigned)interfaceVersion {
    return 0;
}

- (NSView*)uiViewForAudioUnit:(AudioUnit)inAU withSize:(NSSize)inPreferredSize {
    using namespace pulp;
    format::au::PulpEditorContext ctx{};
    UInt32 size = sizeof(ctx);
    const OSStatus status = AudioUnitGetProperty(inAU, format::au::kPulpEditorContextProperty,
                                                 kAudioUnitScope_Global, 0, &ctx, &size);
    if (status != noErr || ctx.processor == nullptr || ctx.store == nullptr) {
        runtime::log_error("AU v2 editor: could not fetch editor context (status={})",
                           static_cast<int>(status));
        return nil;
    }
    auto* factory = ctx.processor->editor_factory();
    if (factory == nullptr)
        return nil;
    if (format::detail::editor_launch_blocked_by_environment()) {
        runtime::log_info("AU v2 editor: disabled in headless/CI/test environment");
        return nil;
    }

    PULP_AU_CONTRACT_HOST_VIEW_CLASS* view =
        [[PULP_AU_CONTRACT_HOST_VIEW_CLASS alloc] initWithFrame:NSZeroRect];
    // A host may resize only the container it put the view in (Logic does).
    view.autoresizingMask = kFollowsContainer;
    // The DAW shows this container before the editor's first frame, so give it
    // the plug-in's declared editor colour rather than a default.
    if (auto rgb = ctx.processor->editor_background()) {
        view.wantsLayer = YES;
        const CGFloat r = ((*rgb >> 16) & 0xff) / 255.0;
        const CGFloat g = ((*rgb >> 8) & 0xff) / 255.0;
        const CGFloat b = (*rgb & 0xff) / 255.0;
        view.layer.backgroundColor = [NSColor colorWithSRGBRed:r green:g blue:b alpha:1.0].CGColor;
    }
    format::ContractEditorSession::HostHooks hooks;
    hooks.host_sizes_parent_view = true;
    // Keys reach the container from AppKit, after its key-equivalent pass has
    // already shown them to the editor's own view.
    hooks.keys_after_native_pass = true;
    // The view owns the session, so it outlives every hook call.
    hooks.request_resize = [view](const format::EditorSize& requested) {
        // AU v2 has no resize request: the host follows the view's frame.
        if ([view session] == nullptr)
            return false;
        // The host may drop the view while it resizes.
        [[view retain] autorelease];
        return [view requestEditorSize:requested];
    };
    // Same route as a processor's own flag: the adapter tells the host.
    hooks.host_action = [processor = ctx.processor](const format::HostActionRequest& request) {
        if (request.action != format::HostAction::mark_state_dirty)
            return false;
        processor->flag_state_dirty();
        return true;
    };
    format::plugin_state_io::WindowAttempt window(ctx.state_keeper, *ctx.store, *ctx.processor);
    auto session = format::ContractEditorSession::create(*ctx.processor, *ctx.store, *factory,
                                                         std::move(hooks));
    if (!session) {
        [view release];
        return nil;
    }
    // Shared: the instance's registry may hold the session past this view
    // while it closes the editor on the main thread.
    // Hosts can propose the size of an empty FX panel (REAPER proposes
    // 486x290). Keep the preferred size for the initial mount, unless a fixed
    // design that supports resizing would overflow the available display.
    const auto hints = session->size_hints();
    if (hints.viewport_policy == format::ViewportPolicy::FixedDesign) {
        const NSRect visible = [NSScreen mainScreen].visibleFrame;
        const NSRect chrome =
            [NSWindow frameRectForContentRect:NSMakeRect(0, 0, 100, 100)
                                    styleMask:NSWindowStyleMaskTitled |
                                              NSWindowStyleMaskUnifiedTitleAndToolbar];
        const double width = visible.size.width - (chrome.size.width - 100.0);
        const double height = visible.size.height - (chrome.size.height - 100.0);
        if (width >= 1.0 && height >= 1.0) {
            const auto preferred = session->size();
            auto fitted = preferred;
            format::detail::fit_size_to_area(hints, fitted.width, fitted.height,
                                             static_cast<std::uint32_t>(width),
                                             static_cast<std::uint32_t>(height));
            if (fitted.width != preferred.width || fitted.height != preferred.height)
                session->set_size(fitted.width, fitted.height);
        }
    }
    [view adoptSession:std::shared_ptr<format::ContractEditorSession>(std::move(session))];
    [view applyEditorSize];
    format::NativeParent parent;
    parent.kind = format::NativeParentKind::cocoa_view;
    parent.handle = (__bridge void*)view;
    if (![view session]->attach(parent)) {
        [view release];
        return nil;
    }
    if (ctx.contract_sessions != nullptr)
        [view session]->register_with(*ctx.contract_sessions);
    window.opened();
    PULP_AU_RESIZE_TRACE("contract returned view=%p frame=%.0fx%.0f host-proposed=%.0fx%.0f",
                         (__bridge void*)view, view.frame.size.width, view.frame.size.height,
                         inPreferredSize.width, inPreferredSize.height);
    return [view autorelease];
}

@end

namespace pulp::format::au {

ContractEditorSession* contract_view_session(void* ns_view) {
    id view = (__bridge id)ns_view;
    if (view == nil || ![view isKindOfClass:[PULP_AU_CONTRACT_HOST_VIEW_CLASS class]])
        return nullptr;
    auto* session = [(PULP_AU_CONTRACT_HOST_VIEW_CLASS*)view session];
    return session != nullptr && session->editor() != nullptr ? session : nullptr;
}

namespace {

constexpr const char* kContractViewFactoryClassName =
    PULP_AU_CONTRACT_STRINGIFY(PULP_AU_CONTRACT_VIEW_FACTORY_CLASS);

bool fill_contract_cocoa_view_info(void* outData) {
    @autoreleasepool {
        if (outData == nullptr)
            return false;
        auto* info = static_cast<AudioUnitCocoaViewInfo*>(outData);
        Class factory_class = [PULP_AU_CONTRACT_VIEW_FACTORY_CLASS class];
        NSBundle* bundle = factory_class ? [NSBundle bundleForClass:factory_class] : nil;
        if (bundle == nil)
            return false;
        // -[NSBundle bundleURL], not CFBundleCopyBundleURL: the CFBundle path
        // traps under pointer authentication in sandboxed hosts (see
        // au_v2_cocoa_view.mm).
        @try {
            NSURL* url = [bundle bundleURL];
            if (url == nil)
                return false;
            CFStringRef name = CFStringCreateWithCString(
                kCFAllocatorDefault, kContractViewFactoryClassName, kCFStringEncodingUTF8);
            if (name == nullptr)
                return false;
            // The host releases both (+1 retained).
            info->mCocoaAUViewBundleLocation = (CFURLRef)CFBridgingRetain(url);
            info->mCocoaAUViewClass[0] = name;
            return true;
        } @catch (NSException*) {
            return false;
        }
    }
}

// Advertise the factory through the adapters' kAudioUnitProperty_CocoaUI hook.
struct ContractCocoaViewInfoRegistration {
    ContractCocoaViewInfoRegistration() {
        g_cocoa_view_info_filler = &fill_contract_cocoa_view_info;
    }
    ~ContractCocoaViewInfoRegistration() {
        if (g_cocoa_view_info_filler == &fill_contract_cocoa_view_info)
            g_cocoa_view_info_filler = nullptr;
    }
};
ContractCocoaViewInfoRegistration g_register_contract_cocoa_view_info;

} // namespace

} // namespace pulp::format::au
