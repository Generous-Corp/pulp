// macOS host for a standalone app's contract editor
// (detail/standalone_contract_editor.hpp): one NSWindow whose content view is
// the editor's parent, driven by a plain event loop that also ticks the editor.

#include <pulp/platform/test_visibility.hpp>
#include <pulp/format/detail/standalone_contract_editor.hpp>

#include <TargetConditionals.h>

#if TARGET_OS_OSX

#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/detail/appkit_contract_key.hpp>
#include <pulp/format/detail/editor_size_constraint.hpp>
#include <pulp/format/detail/standalone_key_driver.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/standalone_panel.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/state/store.hpp>

#import <AppKit/AppKit.h>

#include <cmath>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

// The window's content view: the editor's parent. It forwards host resizes to
// the session, offers keys before the host acts on them, and toggles the
// standalone's panels on their shortcuts.
@interface PulpStandaloneContractView : NSView {
    pulp::format::ContractEditorSession* _session;
    std::function<void()> _onTransportKey;
    std::vector<pulp::format::StandalonePanel*> _panels;
    bool _applyingEditorSize;
}
- (void)setSession:(pulp::format::ContractEditorSession*)session
    onTransportKey:(std::function<void()>)onTransportKey;
- (void)setPanels:(std::vector<pulp::format::StandalonePanel*>)panels;
- (bool)applyEditorSize:(NSSize)size;
@end

@implementation PulpStandaloneContractView

- (void)setSession:(pulp::format::ContractEditorSession*)session
    onTransportKey:(std::function<void()>)onTransportKey {
    _session = session;
    _onTransportKey = std::move(onTransportKey);
}

- (void)setPanels:(std::vector<pulp::format::StandalonePanel*>)panels {
    _panels = std::move(panels);
}

// A panel's shortcut is Command plus its letter, with no other modifier.
// AppKit offers a Command chord here before keyDown:, and a window without a
// menu (headless) has nothing else that would see it.
- (BOOL)performKeyEquivalent:(NSEvent*)event {
    if (event.type == NSEventTypeKeyDown && !event.isARepeat && !_panels.empty()) {
        const auto flags = event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask &
                           (NSEventModifierFlagCommand | NSEventModifierFlagShift |
                            NSEventModifierFlagControl | NSEventModifierFlagOption);
        NSString* chars = event.charactersIgnoringModifiers.lowercaseString;
        if (flags == NSEventModifierFlagCommand && chars.length == 1) {
            const unichar typed = [chars characterAtIndex:0];
            for (auto* panel : _panels) {
                if (panel != nullptr && panel->shortcut() != 0 &&
                    typed == static_cast<unichar>(panel->shortcut())) {
                    panel->toggle();
                    return YES;
                }
            }
        }
    }
    return [super performKeyEquivalent:event];
}

- (BOOL)isFlipped {
    return YES;
}

- (BOOL)acceptsFirstResponder {
    return YES;
}

- (bool)applyEditorSize:(NSSize)size {
    if (_session == nullptr || self.window == nil)
        return false;
    auto width = static_cast<std::uint32_t>(size.width);
    auto height = static_cast<std::uint32_t>(size.height);
    bool snapped = false;
    // Deliver the editor-origin acknowledgment before changing the window.
    // Refusal leaves both the native window and the editor at their old size.
    if (!_session->set_host_size(width, height, snapped))
        return false;
    _applyingEditorSize = true;
    [self.window setContentSize:NSMakeSize(width, height)];
    _applyingEditorSize = false;
    return true;
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    if (_applyingEditorSize || _session == nullptr || newSize.width < 1.0 || newSize.height < 1.0)
        return;
    auto width = static_cast<std::uint32_t>(newSize.width);
    auto height = static_cast<std::uint32_t>(newSize.height);
    // A size the window took without a drag (a programmatic resize, full
    // screen, a restored frame) still goes through the editor's limits and
    // aspect: the editor takes the constrained size now, and the window is
    // brought there through the session's snapped-size request once the
    // window's sizes settle.
    if (_session->editor() != nullptr) {
        bool snapped = false;
        _session->set_host_size(width, height, snapped);
    } else {
        _session->set_size(width, height);
    }
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    if (_session != nullptr && self.window != nil)
        _session->set_scale(self.window.backingScaleFactor);
}

// True when the editor or the host took the key.
- (bool)offer:(NSEvent*)event down:(bool)down {
    if (_session == nullptr)
        return false;
    const auto key = pulp::format::detail::appkit_contract_key_event(
        event.keyCode, event.charactersIgnoringModifiers, event.modifierFlags, down,
        down && event.isARepeat);
    if (_session->offer_key(key) == pulp::format::KeyDisposition::consumed)
        return true;
    // Forwarded: the host's own shortcuts. Space is the transport key.
    if (key.key == pulp::format::EditorKey::space && key.modifiers == 0) {
        if (down && !key.is_repeat && _onTransportKey)
            _onTransportKey();
        return true;
    }
    return false;
}

- (void)keyDown:(NSEvent*)event {
    if (![self offer:event down:true])
        [super keyDown:event];
}

- (void)keyUp:(NSEvent*)event {
    if (![self offer:event down:false])
        [super keyUp:event];
}

@end

// Ends the loop when the user closes the window, and holds a live resize to
// the editor's limits and locked aspect.
@interface PulpStandaloneContractWindowDelegate : NSObject <NSWindowDelegate> {
  @public
    bool closed;
    pulp::format::ContractEditorSession* session;
}
@end

@implementation PulpStandaloneContractWindowDelegate
- (NSSize)windowWillResize:(NSWindow*)sender toSize:(NSSize)frameSize {
    if (session == nullptr || session->editor() == nullptr || !session->resizable())
        return frameSize;
    const NSRect content =
        [sender contentRectForFrameRect:NSMakeRect(0, 0, frameSize.width, frameSize.height)];
    if (content.size.width < 1.0 || content.size.height < 1.0)
        return frameSize;
    auto width = static_cast<std::uint32_t>(std::lround(content.size.width));
    auto height = static_cast<std::uint32_t>(std::lround(content.size.height));
    // With a locked aspect the edge being dragged leads and the other
    // dimension follows it, as AppKit does for a window with a content aspect
    // ratio. Fitting the drag inside the aspect would keep the dimension that
    // did not move and pull the dragged edge back, so a one-edge drag could
    // never grow the window.
    const double aspect = session->size_hints().aspect_ratio;
    if (aspect > 0.0) {
        const NSSize current = sender.contentView.frame.size;
        const double width_change =
            current.width > 0.0 ? std::abs(content.size.width - current.width) / current.width
                                : 0.0;
        const double height_change =
            current.height > 0.0 ? std::abs(content.size.height - current.height) / current.height
                                 : 0.0;
        if (width_change >= height_change)
            height = static_cast<std::uint32_t>(std::max(1L, std::lround(width / aspect)));
        else
            width = static_cast<std::uint32_t>(std::max(1L, std::lround(height * aspect)));
    }
    if (!session->constrain(width, height))
        return frameSize;
    return [sender frameRectForContentRect:NSMakeRect(0, 0, width, height)].size;
}

- (void)windowWillClose:(NSNotification*)notification {
    (void)notification;
    closed = true;
}
@end

// What the menu model needs from objects that exist only after the window
// does: the editor window Quit closes, and the plug-in settings opener. The
// model is built from the options and factory alone and binds these later, so
// it can exist before the app finishes launching.
struct PulpStandaloneMenuLateBound {
    NSWindow* window = nil;
    std::function<bool()> open_plugin_settings;
};

// The target of the app menu's items: each item's tag indexes the menu model.
@interface PulpStandaloneContractMenuTarget : NSObject {
  @public
    std::vector<pulp::format::detail::StandaloneContractMenuItem> items;
    std::shared_ptr<PulpStandaloneMenuLateBound> late;
}
- (void)invokeItem:(NSMenuItem*)sender;
// The settings items keep their own selectors, which a menu-path test and an
// application's menu validation find them by; they run the same model action.
- (void)openSettings:(NSMenuItem*)sender;
- (void)openPluginSettings:(NSMenuItem*)sender;
- (void)closeEditor:(NSMenuItem*)sender;
- (void)togglePanel:(NSMenuItem*)sender;
@end

@implementation PulpStandaloneContractMenuTarget
// The plug-in settings item is enabled only while its action is armed.
- (BOOL)validateMenuItem:(NSMenuItem*)item {
    const auto index = static_cast<std::size_t>(item.tag);
    if (index < items.size() &&
        items[index].role ==
            pulp::format::detail::StandaloneContractMenuItem::Role::plugin_settings)
        return late != nullptr && static_cast<bool>(late->open_plugin_settings);
    return YES;
}
- (void)invokeItem:(NSMenuItem*)sender {
    const auto index = static_cast<std::size_t>(sender.tag);
    if (index < items.size() && items[index].action)
        items[index].action();
}
- (void)openSettings:(NSMenuItem*)sender {
    [self invokeItem:sender];
}
- (void)openPluginSettings:(NSMenuItem*)sender {
    [self invokeItem:sender];
}
- (void)closeEditor:(NSMenuItem*)sender {
    [self invokeItem:sender];
}
- (void)togglePanel:(NSMenuItem*)sender {
    [self invokeItem:sender];
}
@end

namespace pulp::format::detail {

namespace {

// The menu AppKit put in place the last time a standalone removed its own.
// After launch, -setMainMenu:nil does not leave the app without a menu: AppKit
// installs its default one. A later run in the same process recognises that
// exact menu as unowned, not as one an embedding app set.
NSMenu* g_menu_after_release = nil;

bool main_menu_unowned() {
    NSMenu* menu = [NSApp mainMenu];
    return menu == nil || menu == g_menu_after_release;
}

// Open inside the screen: shrink an oversized editor, keeping its aspect and
// limits, by the room left after the window chrome. Zero visible dimensions
// read the main screen's visible frame. Returns the session's size after.
EditorSize fit_session_to_screen(ContractEditorSession& session, NSWindowStyleMask style,
                                 double visible_width, double visible_height) {
    auto size = session.size();
    if (visible_width <= 0.0 || visible_height <= 0.0) {
        const NSRect visible = [NSScreen mainScreen].visibleFrame;
        visible_width = visible.size.width;
        visible_height = visible.size.height;
    }
    const NSRect chrome = [NSWindow frameRectForContentRect:NSMakeRect(0, 0, 100, 100)
                                                  styleMask:style];
    const double room_width = visible_width - (chrome.size.width - 100.0);
    const double room_height = visible_height - (chrome.size.height - 100.0);
    if (room_width >= 1.0 && room_height >= 1.0) {
        auto width = size.width;
        auto height = size.height;
        fit_size_to_area(session.size_hints(), width, height,
                         static_cast<std::uint32_t>(room_width),
                         static_cast<std::uint32_t>(room_height));
        if (width != size.width || height != size.height) {
            session.set_size(width, height);
            size = session.size();
        }
    }
    return size;
}

// The editor's size limits, as the window's content limits.
void apply_content_limits(NSWindow* window, const ViewSize& hints) {
    if (hints.min_width > 0 && hints.min_height > 0)
        window.contentMinSize = NSMakeSize(hints.min_width, hints.min_height);
    if (hints.max_width > 0 && hints.max_height > 0)
        window.contentMaxSize = NSMakeSize(hints.max_width, hints.max_height);
}

// The app menu as a model: "Check for Updates…" when the updater offers it,
// "Audio/MIDI Settings…" (Cmd+,), "<name> Settings…" (Cmd+Option+,) for the
// plug-in's settings editor, one item per panel on its shortcut, and a Quit
// that closes the editor window, so the editor detaches in order. Built for
// every run, headless included, so a test reads the same items the window
// installs. The window and the settings opener are bound through `late` once
// they exist, so this can run before the app finishes launching.
std::vector<StandaloneContractMenuItem>
build_app_menu_model(const StandaloneContractEditorOptions& options, bool plugin_settings,
                     const std::string& name, std::shared_ptr<PulpStandaloneMenuLateBound> late) {
    std::vector<StandaloneContractMenuItem> items;
    if (options.on_check_for_updates)
        items.push_back({StandaloneContractMenuItem::Role::updates, "Check for Updates\u2026", "",
                         false, options.on_check_for_updates});
    if (options.on_open_settings) {
        auto open = options.on_open_settings;
        items.push_back({StandaloneContractMenuItem::Role::audio_settings,
                         "Audio/MIDI Settings\u2026", ",", false, [open] { open(); }});
    }
    if (plugin_settings)
        items.push_back({StandaloneContractMenuItem::Role::plugin_settings,
                         name + " Settings\u2026", ",", true, [late] {
                             if (late->open_plugin_settings)
                                 late->open_plugin_settings();
                         }});
    for (auto* panel : options.panels)
        items.push_back({StandaloneContractMenuItem::Role::panel, panel->menu_title(),
                         std::string(1, panel->shortcut()), false, [panel] { panel->toggle(); }});
    items.push_back({StandaloneContractMenuItem::Role::quit, "Quit " + name, "q", false,
                     [late] { [late->window performClose:nil]; }});
    return items;
}

SEL menu_selector(StandaloneContractMenuItem::Role role) {
    switch (role) {
    case StandaloneContractMenuItem::Role::audio_settings:
        return @selector(openSettings:);
    case StandaloneContractMenuItem::Role::plugin_settings:
        return @selector(openPluginSettings:);
    case StandaloneContractMenuItem::Role::quit:
        return @selector(closeEditor:);
    case StandaloneContractMenuItem::Role::panel:
        return @selector(togglePanel:);
    default:
        return @selector(invokeItem:);
    }
}

// Install the model as the app's main menu.
//
// Returns the installed menu bar, or nil when the process already has a main
// menu: an application that embeds the standalone and set its own menu keeps
// it, even an empty one it fills lazily. It must run before -finishLaunching,
// because a regular-policy app with no main menu by then gets AppKit's default
// one-item menu, which would read here as an application-owned menu.
// `replace_existing` is the test hook that installs it over whatever menu the
// process has.
NSMenu* install_app_menu(PulpStandaloneContractMenuTarget* target, NSString* title,
                         bool replace_existing) {
    if (!replace_existing && !main_menu_unowned())
        return nil;
    NSMenu* bar = [[[NSMenu alloc] init] autorelease];
    NSMenuItem* appItem = [[[NSMenuItem alloc] init] autorelease];
    [bar addItem:appItem];
    NSMenu* appMenu = [[[NSMenu alloc] initWithTitle:title] autorelease];
    for (std::size_t i = 0; i < target->items.size(); ++i) {
        const auto& model = target->items[i];
        using Role = StandaloneContractMenuItem::Role;
        // Quit sits below a separator.
        if (model.role == Role::quit && i > 0)
            [appMenu addItem:[NSMenuItem separatorItem]];
        NSMenuItem* item = [[[NSMenuItem alloc]
            initWithTitle:[NSString stringWithUTF8String:model.title.c_str()]
                   action:menu_selector(model.role)
            keyEquivalent:[NSString stringWithUTF8String:model.key.c_str()]] autorelease];
        if (model.option_modifier)
            item.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagOption;
        item.tag = static_cast<NSInteger>(i);
        item.target = target;
        [appMenu addItem:item];
        // So does the updater's item from the settings and panels after it.
        if (model.role == Role::updates && i + 1 < target->items.size() &&
            target->items[i + 1].role != Role::quit)
            [appMenu addItem:[NSMenuItem separatorItem]];
    }
    appItem.submenu = appMenu;
    [NSApp setMainMenu:bar];
    return bar;
}

// Owns the standalone's app menu for one run. Removes the menu on every exit
// path, but only while it is still the main menu: an application that set
// its own menu during the run keeps it.
struct AppMenuInstallation {
    PulpStandaloneContractMenuTarget* target = nil;
    NSMenu* bar = nil;

    AppMenuInstallation() = default;
    AppMenuInstallation(const AppMenuInstallation&) = delete;
    AppMenuInstallation& operator=(const AppMenuInstallation&) = delete;

    ~AppMenuInstallation() {
        if (bar != nil && [NSApp mainMenu] == bar) {
            [NSApp setMainMenu:nil];
            NSMenu* replacement = [NSApp mainMenu];
            if (replacement != g_menu_after_release) {
                [g_menu_after_release release];
                g_menu_after_release = [replacement retain];
            }
        }
        if (target != nil) {
            target->items.clear();
            target->late.reset();
            [target release];
        }
    }
};

// The plug-in's own settings (EditorRole::settings) in a second window. Opened
// on demand; the editor window's loop ticks it and closes it before the main
// editor detaches. Headless runs build it without ever showing it.
class PluginSettingsWindow {
  public:
    PluginSettingsWindow(Processor& processor, state::StateStore& store, EditorFactory& factory,
                         std::string title, bool headless, std::function<bool()> open_host_settings,
                         double screen_visible_width, double screen_visible_height)
        : processor_(processor), store_(store), factory_(factory), title_(std::move(title)),
          headless_(headless), open_host_settings_(std::move(open_host_settings)),
          screen_visible_width_(screen_visible_width),
          screen_visible_height_(screen_visible_height) {}
    ~PluginSettingsWindow() {
        close();
    }

    // Answers whether the main window is closing: settings never (re)open
    // then, whichever path (menu, queued reopen, test frame) asks.
    void set_main_closing(std::function<bool()> main_closing) {
        main_closing_ = std::move(main_closing);
    }

    // Open it, or bring it forward when it is already open. False when the
    // factory builds no settings editor or it does not attach.
    bool open() {
        if (opening_ || (main_closing_ && main_closing_()))
            return false;
        // The old window is closing: the user closed it and the loop has not
        // reaped it yet, or it is detaching now. The request may come from
        // inside one of its editor's callbacks, so never destroy that session
        // here; the next tick() finishes the close and then reopens.
        if (closing_ || (window_ != nil && delegate_->closed)) {
            reopen_requested_ = true;
            return true;
        }
        if (window_ != nil) {
            if (!headless_)
                [window_ makeKeyAndOrderFront:nil];
            return true;
        }
        // Factory and attach callbacks may pump AppKit before the window is
        // ready. Do not let a nested action replace the session being opened.
        opening_ = true;
        struct OpeningGuard {
            bool& opening;
            ~OpeningGuard() {
                opening = false;
            }
        } opening_guard{opening_};
        ContractEditorSession::HostHooks hooks;
        hooks.keys_after_native_pass = true;
        hooks.offscreen = headless_;
        hooks.request_resize = [this](const EditorSize& size) {
            if (content_ == nil)
                return false;
            return [content_ applyEditorSize:NSMakeSize(size.width, size.height)];
        };
        hooks.host_action = [this](const HostActionRequest& request) {
            if (request.action == HostAction::open_settings)
                return open_host_settings_ ? open_host_settings_() : false;
            if (request.action != HostAction::close_editor || window_ == nil)
                return false;
            // Asked while opening (attach, scale or visibility): the window is
            // not presented, so just mark it closed for tick() to reap.
            if (opening_) {
                delegate_->closed = true;
                return true;
            }
            [window_ performClose:nil];
            return true;
        };
        session_ = ContractEditorSession::create(processor_, store_, factory_, std::move(hooks),
                                                 ContractEditorSession::IdleSource::host_driven,
                                                 EditorRole::settings);
        if (!session_) {
            runtime::log_error("Standalone: the editor factory built no settings editor");
            return false;
        }
        // Every editor callback while opening (factory, screen-fit resize,
        // attach, scale, visibility) can quit the app; recheck after each.
        const auto main_closed = [this] { return main_closing_ && main_closing_(); };
        if (main_closed()) {
            session_.reset();
            return false;
        }
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable;
        if (session_->resizable())
            style |= NSWindowStyleMaskResizable;
        const auto size =
            fit_session_to_screen(*session_, style, screen_visible_width_, screen_visible_height_);
        if (main_closed()) {
            session_.reset();
            return false;
        }
        const auto hints = session_->size_hints();
        window_ = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, size.width, size.height)
                                              styleMask:style
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
        window_.releasedWhenClosed = NO;
        window_.title = [NSString stringWithUTF8String:title_.c_str()];
        apply_content_limits(window_, hints);
        content_ = [[PulpStandaloneContractView alloc]
            initWithFrame:NSMakeRect(0, 0, size.width, size.height)];
        window_.contentView = content_;
        delegate_ = [[PulpStandaloneContractWindowDelegate alloc] init];
        delegate_->session = session_.get();
        window_.delegate = delegate_;
        NativeParent parent;
        parent.kind = NativeParentKind::cocoa_view;
        parent.handle = (__bridge void*)content_;
        if (!session_->attach(parent)) {
            runtime::log_error("Standalone: the settings editor did not attach");
            close();
            return false;
        }
        [content_ setSession:session_.get() onTransportKey:{}];
        // An editor that closed either window while opening (attach, scale or
        // visibility, any of which can quit the app) gets no further callback
        // before its teardown, and its window is never presented.
        const auto may_continue = [this, &main_closed] {
            return !delegate_->closed && !main_closed();
        };
        if (!may_continue())
            return true;
        session_->set_scale(window_.backingScaleFactor);
        if (!headless_ && may_continue()) {
            shown_ = true;
            session_->visibility_changed(true);
            if (may_continue()) {
                [window_ center];
                pulp::platform::order_in_window(window_);
            }
        }
        return true;
    }

    bool is_open() const {
        return window_ != nil;
    }

    // One frame: tick while open, and close once the user closed the window.
    void tick() {
        if (window_ == nil)
            return;
        if (delegate_->closed) {
            close();
            if (reopen_requested_) {
                reopen_requested_ = false;
                open();
            }
            return;
        }
        session_->tick();
    }

    // An orderly close: the window still exists while the editor detaches.
    void close() {
        if (window_ == nil || closing_)
            return;
        closing_ = true;
        struct ClosingGuard {
            bool& closing;
            ~ClosingGuard() {
                closing = false;
            }
        } closing_guard{closing_};
        // Stop AppKit forwarding keys and resizes first: the callbacks below
        // can pump events. The view stays alive as the parent until detach.
        [content_ setSession:nullptr onTransportKey:{}];
        delegate_->session = nullptr;
        if (session_) {
            if (shown_)
                session_->visibility_changed(false);
            shown_ = false;
            session_->detach();
        }
        session_.reset();
        window_.delegate = nil;
        [delegate_ release];
        delegate_ = nil;
        [content_ release];
        content_ = nil;
        [window_ orderOut:nil];
        [window_ release];
        window_ = nil;
    }

  private:
    Processor& processor_;
    state::StateStore& store_;
    EditorFactory& factory_;
    std::string title_;
    bool headless_;
    std::function<bool()> open_host_settings_;
    double screen_visible_width_;
    double screen_visible_height_;
    std::function<bool()> main_closing_;
    bool opening_ = false;
    bool closing_ = false;
    bool shown_ = false;
    bool reopen_requested_ = false;
    std::unique_ptr<ContractEditorSession> session_;
    NSWindow* window_ = nil;
    PulpStandaloneContractView* content_ = nil;
    PulpStandaloneContractWindowDelegate* delegate_ = nil;
};

bool write_file(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

// One pass of the event loop: dispatch whatever arrived within ~a frame.
void pump_one_frame() {
    @autoreleasepool {
        NSDate* until = [NSDate dateWithTimeIntervalSinceNow:1.0 / 60.0];
        while (NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                   untilDate:until
                                                      inMode:NSDefaultRunLoopMode
                                                     dequeue:YES]) {
            [NSApp sendEvent:event];
            until = [NSDate distantPast];
        }
    }
}

} // namespace

bool standalone_contract_editor_supported() {
    return true;
}

bool standalone_text_input_has_focus() {
    for (NSWindow* window in [NSApp windows]) {
        // An editing NSTextField or NSTextView holds the field editor (an NSText).
        NSResponder* responder = window.firstResponder;
        if ([responder isKindOfClass:[NSText class]] && static_cast<NSText*>(responder).editable)
            return true;
    }
    return false;
}

bool run_standalone_contract_editor(Processor& processor, state::StateStore& store,
                                    EditorFactory& factory,
                                    const StandaloneContractEditorOptions& options) {
    if (options.headless && options.screenshot_path.empty() && !options.on_headless_dump) {
        runtime::log_error("Standalone: a headless contract editor needs a screenshot path");
        return false;
    }
    // The editor asks its host kind of the processor, and a plug-in host shares
    // the keyboard with its DAW. This window is the standalone app's editor
    // host, so a processor with no published context is marked standalone, and
    // one whose context names a plug-in host is refused rather than run with
    // plug-in key delivery.
    if (!processor.has_runtime_context())
        processor.set_editor_host_kind(EditorHostKind::standalone);
    if (processor.editor_host_kind() != EditorHostKind::standalone) {
        runtime::log_error(
            "Standalone: the processor's runtime context is not the standalone app's");
        return false;
    }

    [NSApplication sharedApplication];
    AppMenuInstallation app_menu;
    auto menu_late = std::make_shared<PulpStandaloneMenuLateBound>();
    auto menu_items = build_app_menu_model(options, factory.supports(EditorRole::settings),
                                           processor.descriptor().name, menu_late);
    if (options.test_on_app_menu)
        options.test_on_app_menu(menu_items);
    if (!options.headless) {
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        // A Quit alone is no reason to take over the app's menu.
        if (menu_items.size() > 1) {
            app_menu.target = [[PulpStandaloneContractMenuTarget alloc] init];
            app_menu.target->items = std::move(menu_items);
            app_menu.target->late = menu_late;
            app_menu.bar = install_app_menu(
                app_menu.target,
                [NSString stringWithUTF8String:processor.descriptor().name.c_str()],
                options.test_replace_main_menu);
        }
        [NSApp finishLaunching];
    }

    NSWindow* window = nil;
    PulpStandaloneContractView* content = nil;

    ContractEditorSession::HostHooks hooks;
    // Keys reach the content view from AppKit, after its key-equivalent pass
    // has already shown them to the editor's own view.
    hooks.keys_after_native_pass = true;
    // A headless run never orders its windows in, so the editor needs no
    // presentable surface.
    hooks.offscreen = options.headless;
    hooks.request_resize = [&content](const EditorSize& size) {
        if (content == nil)
            return false;
        return [content applyEditorSize:NSMakeSize(size.width, size.height)];
    };
    hooks.host_action = [&window, &options](const HostActionRequest& request) {
        if (request.action == HostAction::open_settings)
            return options.on_open_settings ? options.on_open_settings() : false;
        if (request.action != HostAction::close_editor || window == nil)
            return false;
        [window performClose:nil];
        return true;
    };
    // The window drives the tick, so there is no second clock to stop.
    auto session = ContractEditorSession::create(processor, store, factory, std::move(hooks),
                                                 ContractEditorSession::IdleSource::host_driven);
    if (!session) {
        runtime::log_error("Standalone: the editor factory built no editor");
        return false;
    }

    NSWindowStyleMask style =
        NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable;
    if (session->resizable())
        style |= NSWindowStyleMaskResizable;
    const auto size = fit_session_to_screen(*session, style, options.screen_visible_width,
                                            options.screen_visible_height);
    window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, size.width, size.height)
                                         styleMask:style
                                           backing:NSBackingStoreBuffered
                                             defer:NO];
    window.releasedWhenClosed = NO;
    window.title = [NSString stringWithUTF8String:options.title.c_str()];
    apply_content_limits(window, session->size_hints());

    content = [[PulpStandaloneContractView alloc]
        initWithFrame:NSMakeRect(0, 0, size.width, size.height)];
    window.contentView = content;
    [content release];
    // Give contract-only editors a default before allowing the attached
    // native editor to choose a responder of its own.
    [window makeFirstResponder:content];
    PulpStandaloneContractWindowDelegate* delegate =
        [[PulpStandaloneContractWindowDelegate alloc] init];
    delegate->session = session.get();
    window.delegate = delegate;

    NativeParent parent;
    parent.kind = NativeParentKind::cocoa_view;
    parent.handle = (__bridge void*)content;
    if (!session->attach(parent)) {
        window.delegate = nil;
        [delegate release];
        [window release];
        return false;
    }
    [content setSession:session.get() onTransportKey:options.on_transport_key];
    [content setPanels:options.panels];
    for (auto* panel : options.panels)
        panel->set_primary_window((__bridge void*)window);
    session->set_scale(window.backingScaleFactor);
    menu_late->window = window;
    if (options.on_window_ready)
        options.on_window_ready((__bridge void*)window);
    // The plug-in's own settings, when its factory offers a settings editor.
    std::unique_ptr<PluginSettingsWindow> plugin_settings;
    if (factory.supports(EditorRole::settings)) {
        plugin_settings = std::make_unique<PluginSettingsWindow>(
            processor, store, factory, processor.descriptor().name + " Settings", options.headless,
            options.on_open_settings, options.screen_visible_width, options.screen_visible_height);
        // Never (re)open settings once the main window is closing.
        plugin_settings->set_main_closing(
            [delegate] { return static_cast<bool>(delegate->closed); });
    }
    if (plugin_settings) {
        auto* settings_window = plugin_settings.get();
        menu_late->open_plugin_settings = [settings_window] { return settings_window->open(); };
    }

    if (!options.headless) {
        session->visibility_changed(true);
        [window center];
        pulp::platform::order_in_window(window);
        pulp::platform::activate_app_for_window();
    }

    bool ok = true;
    int frame = 0;
    std::size_t next_key = 0;
    const int key_delay = options.key_frame_delay > 0 ? options.key_frame_delay : 1;
    int capture_frame = -1;
    while (!delegate->closed) {
        pump_one_frame();
        // The main window closed during this pump: shut down without ticking
        // either editor, so a settings close cannot reopen settings first.
        if (delegate->closed)
            break;
        session->tick();
        // The main editor's idle can close the main window: then settings get
        // no further callback before shutdown.
        if (plugin_settings && !delegate->closed) {
            if (frame == options.test_open_plugin_settings_frame)
                plugin_settings->open();
            // Opening can close the main window too.
            if (!delegate->closed)
                plugin_settings->tick();
        }
        if (options.on_idle)
            options.on_idle();
        ++frame;
        if (!options.headless)
            continue;
        if (next_key < options.key_steps.size()) {
            if (frame >= key_delay * static_cast<int>(next_key + 1)) {
                if (!deliver_synthetic_key((__bridge void*)content, options.key_steps[next_key])) {
                    runtime::log_error("Standalone: could not deliver key '{}'",
                                       options.key_steps[next_key].label);
                    ok = false;
                    break;
                }
                ++next_key;
            }
            continue;
        }
        if (capture_frame < 0)
            capture_frame =
                frame + (options.screenshot_frame_delay > 0 ? options.screenshot_frame_delay : 1);
        if (frame < capture_frame)
            continue;
        if (options.on_headless_dump)
            options.on_headless_dump();
        if (options.screenshot_path.empty())
            break;
        std::vector<std::uint8_t> png;
        auto* editor = session->editor();
        auto* automation = editor != nullptr ? editor->automation() : nullptr;
        if (automation == nullptr || !automation->capture_png(png) || png.empty()) {
            runtime::log_error("Standalone: the editor offers no frame capture");
            ok = false;
        } else if (!write_file(options.screenshot_path, png)) {
            runtime::log_error("Standalone: could not write {}", options.screenshot_path);
            ok = false;
        } else {
            runtime::log_info("Standalone: wrote {}", options.screenshot_path);
        }
        break;
    }

    // Editor callbacks can reenter AppKit during either detach. Disarm the
    // menu before destroying the object captured by its action.
    menu_late->open_plugin_settings = {};
    // The settings editor goes first, while the main editor is still attached.
    plugin_settings.reset();
    // An orderly close: the window still exists while the editor detaches.
    if (!options.headless)
        session->visibility_changed(false);
    session->detach();
    [content setSession:nullptr onTransportKey:{}];
    [content setPanels:{}];
    for (auto* panel : options.panels)
        panel->set_primary_window(nullptr);
    delegate->session = nullptr;
    session.reset();
    window.delegate = nil;
    [delegate release];
    menu_late->window = nil;
    [window orderOut:nil];
    [window release];
    return ok;
}

} // namespace pulp::format::detail

#else // TARGET_OS_OSX

#include <pulp/runtime/log.hpp>

namespace pulp::format::detail {

bool standalone_contract_editor_supported() {
    return false;
}

bool standalone_text_input_has_focus() {
    return false;
}

bool run_standalone_contract_editor(Processor&, state::StateStore&, EditorFactory&,
                                    const StandaloneContractEditorOptions&) {
    runtime::log_error("Standalone: this platform cannot host an editor-host contract editor yet");
    return false;
}

} // namespace pulp::format::detail

#endif // TARGET_OS_OSX
