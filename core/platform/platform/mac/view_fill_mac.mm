#include <pulp/platform/view_fill.hpp>

#import <AppKit/AppKit.h>

namespace pulp::platform {

namespace {

class MacSuperviewFill final : public SuperviewFill {
  public:
    MacSuperviewFill(NSView* view, NSView* superview, bool fill)
        : view_(CFRetain((__bridge CFTypeRef)view)) {
        if (fill)
            view.autoresizingMask = NSViewNotSizable;
        superview.postsFrameChangedNotifications = YES;
        NSView* filled = view; // retained through view_ while observing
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
                          if (!NSEqualRects(target.frame, parent.bounds))
                              target.frame = parent.bounds;
                        }];
            parent_token_ = CFRetain((__bridge CFTypeRef)token);
        }
        view.postsFrameChangedNotifications = YES;
        MacSuperviewFill* fit = this; // its observer is removed before this goes away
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

  private:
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
};

} // namespace

std::unique_ptr<SuperviewFill> fill_superview_on_resize(void* view, bool fill) {
    NSView* target = (__bridge NSView*)view;
    if (target == nil || target.superview == nil)
        return nullptr;
    return std::make_unique<MacSuperviewFill>(target, target.superview, fill);
}

} // namespace pulp::platform
