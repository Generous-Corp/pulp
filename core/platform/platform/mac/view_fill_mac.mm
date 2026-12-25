#include <pulp/platform/view_fill.hpp>

#import <AppKit/AppKit.h>

namespace pulp::platform {

namespace {

class MacSuperviewFill final : public SuperviewFill {
  public:
    MacSuperviewFill(NSView* view, NSView* superview)
        : view_(CFRetain((__bridge CFTypeRef)view)) {
        view.autoresizingMask = NSViewNotSizable;
        superview.postsFrameChangedNotifications = YES;
        NSView* filled = view; // retained through view_ while observing
#if __has_feature(objc_arc)
        __unsafe_unretained NSView* target = filled;
#else
        __block NSView* target = filled; // not retained by the block
#endif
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
        token_ = CFRetain((__bridge CFTypeRef)token);
    }
    ~MacSuperviewFill() override {
        [[NSNotificationCenter defaultCenter] removeObserver:(__bridge id)token_];
        CFRelease(token_);
        CFRelease(view_);
    }

  private:
    // Held with CFRetain, so this file builds with or without ARC.
    CFTypeRef view_ = nullptr;
    CFTypeRef token_ = nullptr;
};

} // namespace

std::unique_ptr<SuperviewFill> fill_superview_on_resize(void* view) {
    NSView* target = (__bridge NSView*)view;
    if (target == nil || target.superview == nil)
        return nullptr;
    return std::make_unique<MacSuperviewFill>(target, target.superview);
}

} // namespace pulp::platform
