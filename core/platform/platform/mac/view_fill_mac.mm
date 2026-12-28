#include <pulp/platform/view_fill.hpp>

#import <AppKit/AppKit.h>

#include <cmath>
#include <memory>

namespace pulp::platform {

namespace {

class MacSuperviewFill final : public SuperviewFill {
  public:
    MacSuperviewFill(NSView* view, NSView* superview, bool fill)
        : view_(CFRetain((__bridge CFTypeRef)view)) {
        if (fill)
            view.autoresizingMask = NSViewNotSizable;
        superview.postsFrameChangedNotifications = YES;
        NSView* filled = view;          // retained through view_ while observing
        MacSuperviewFill* owner = this; // its observer is removed before this goes away
#if __has_feature(objc_arc)
        __unsafe_unretained NSView* target = filled;
#else
        __block NSView* target = filled; // not retained by the block
#endif
        if (fill) {
            id token = [[NSNotificationCenter defaultCenter]
                addObserverForName:NSViewFrameDidChangeNotification
                            object:superview
                             queue:nil
                        usingBlock:^(NSNotification* note) {
                          NSView* parent = note.object;
                          // Moved elsewhere, or not laid out yet: leave it alone.
                          if (target.superview != parent || parent.bounds.size.width < 1.0 ||
                              parent.bounds.size.height < 1.0)
                              return;
                          if (owner->restores_host_frame(parent, target)) {
                              return;
                          }
                          if (!NSEqualRects(target.frame, parent.bounds))
                              target.frame = parent.bounds;
                        }];
            parent_token_ = CFRetain((__bridge CFTypeRef)token);
        }
        view.postsFrameChangedNotifications = YES;
        MacSuperviewFill* fit = this;
        id token = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSViewFrameDidChangeNotification
                        object:view
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      fit->hang_from_top();
                    }];
        view_token_ = CFRetain((__bridge CFTypeRef)token);
    }
    ~MacSuperviewFill() override {
        for (CFTypeRef token : {parent_token_, view_token_}) {
            if (token == nullptr)
                continue;
            [[NSNotificationCenter defaultCenter] removeObserver:(__bridge id)token];
            CFRelease(token);
        }
        CFRelease(view_);
    }

    void set_larger_than_host(bool larger) override {
        larger_ = larger;
        if (larger) {
            hang_from_top();
        } else if (hanging_) {
            hanging_ = false;
            NSView* view = (__bridge NSView*)view_;
            [view setFrameOrigin:view.superview.bounds.origin];
        }
    }

    void set_host_size(std::uint32_t host_width, std::uint32_t host_height,
                       std::uint32_t editor_width, std::uint32_t editor_height) override {
        last_host_size_ = NSMakeSize(host_width, host_height);
        last_editor_size_ = NSMakeSize(editor_width, editor_height);
        has_last_host_size_ = true;
        size_view_to_editor((__bridge NSView*)view_);
    }

  private:
    bool restores_host_frame(NSView* parent, NSView* view) {
        const auto same_size = [](NSSize lhs, NSSize rhs) {
            return std::abs(lhs.width - rhs.width) <= 1.0 &&
                   std::abs(lhs.height - rhs.height) <= 1.0;
        };
        if (!has_last_host_size_ || !same_size(parent.bounds.size, last_host_size_))
            return false;
        size_view_to_editor(view);
        return true;
    }

    // The view lays its editor out in setFrameSize:, and the host may close the
    // editor there, which destroys this.
    void size_view_to_editor(NSView* view) {
        const std::weak_ptr<const bool> alive = alive_;
        if (view != nil && !NSEqualSizes(view.frame.size, last_editor_size_))
            [view setFrameSize:last_editor_size_];
        if (!alive.expired())
            hang_from_top();
    }

    void hang_from_top() {
        NSView* view = (__bridge NSView*)view_;
        NSView* parent = view.superview;
        // A flipped superview already puts the origin at its top.
        if (!larger_ || parent == nil || parent.isFlipped || parent.bounds.size.height < 1.0)
            return;
        const CGFloat spare = parent.bounds.size.height - view.frame.size.height;
        const CGFloat y = parent.bounds.origin.y + (spare < 0.0 ? spare : 0.0);
        if (view.frame.origin.y == y)
            return;
        hanging_ = spare < 0.0;
        [view setFrameOrigin:NSMakePoint(view.frame.origin.x, y)];
    }

    // Held with CFRetain, so this file builds with or without ARC.
    CFTypeRef view_ = nullptr;
    CFTypeRef parent_token_ = nullptr;
    CFTypeRef view_token_ = nullptr;
    bool larger_ = false;
    bool hanging_ = false;
    NSSize last_host_size_ = NSZeroSize;
    NSSize last_editor_size_ = NSZeroSize;
    bool has_last_host_size_ = false;
    std::shared_ptr<const bool> alive_ = std::make_shared<const bool>(true);
};

} // namespace

std::unique_ptr<SuperviewFill> fill_superview_on_resize(void* view, bool fill) {
    NSView* target = (__bridge NSView*)view;
    if (target == nil || target.superview == nil)
        return nullptr;
    return std::make_unique<MacSuperviewFill>(target, target.superview, fill);
}

} // namespace pulp::platform
