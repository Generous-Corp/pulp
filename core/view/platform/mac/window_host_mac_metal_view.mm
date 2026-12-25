// window_host_mac_metal_view.mm — CAMetalLayer-backed NSView seam for the
// standalone GPU host. It deliberately owns no MacGpuWindowHost state.

#include "window_host_mac_metal_view.h"
#include "mac_gpu_host_config.h"
#include "window_host_mac_internal.hpp"

#if TARGET_OS_OSX && PULP_VIEW_MAC_GPU_HOST

#include <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <pthread.h>

// The view's backing layer. Metal releases a presented drawable from a worker
// on its notification queue, which opens an implicit Core Animation transaction
// there that nothing commits, and that transaction keeps the layer alive until
// the worker thread exits. The drawable's presented handler runs afterwards on
// the same worker, so flushing there commits it.
//
// The handler must not flush on the main thread. Metal can run the handler
// there, and flushing there can crash the host during a resize. The main run
// loop commits that thread's transaction itself; worker threads have no run
// loop to commit for them.
@interface PulpMetalLayer : CAMetalLayer
@end

@implementation PulpMetalLayer
- (id<CAMetalDrawable>)nextDrawable {
    id<CAMetalDrawable> drawable = [super nextDrawable];
    [drawable addPresentedHandler:^(id<MTLDrawable>) {
      if (pthread_main_np() == 0)
          [CATransaction flush];
    }];
    return drawable;
}
@end

@implementation PulpMetalView

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        self.hostOwnsRootLayout = YES;
        self.wantsLayer = YES;

        CAMetalLayer* layer = [PulpMetalLayer layer];
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        layer.device = device;
#if !__has_feature(objc_arc)
        // MTLCreateSystemDefaultDevice returns a +1 reference; the layer holds its own.
        [device release];
#endif
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        CGFloat scale =
            self.window ? self.window.backingScaleFactor : [NSScreen mainScreen].backingScaleFactor;
        layer.contentsScale = scale;
        CGSize backing = NSMakeSize(frame.size.width * scale, frame.size.height * scale);
        layer.drawableSize = backing;

        layer.opaque = YES;
        CGColorRef clear = pulp::view::mac_host::cg_host_clear_color(); // created: +1
        layer.backgroundColor = clear;
        CGColorRelease(clear);
        layer.contentsGravity = kCAGravityTopLeft;

        self.layer = layer;
        _metalLayer = layer;
    }
    return self;
}

- (BOOL)wantsUpdateLayer {
    return YES;
}

// The backing layer shows this colour until the first Metal frame lands and
// whenever a resize empties the drawable, so it follows the window's declared
// background rather than staying at the framework default seeded in -init.
- (void)setBackgroundRGB:(uint32_t)rgb {
    [super setBackgroundRGB:rgb];
    CGColorRef color = pulp::view::mac_host::cg_color_from_rgb(rgb);
    _metalLayer.backgroundColor = color;
    CGColorRelease(color);
}

- (void)updateLayer {
    // Metal frames are produced by MacGpuWindowHost::render_frame from its
    // display-link callback; AppKit must not paint over the retained layer.
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
}

- (void)setNeedsDisplay:(BOOL)needsDisplay {
    [super setNeedsDisplay:needsDisplay];
    if (needsDisplay && self.repaintBlock)
        self.repaintBlock();
}

- (void)setFrameSize:(NSSize)newSize {
    const NSSize oldSize = self.frame.size;
    self.resizeCoverGeneration += 1;
    const BOOL expandingLiveResize =
        (self.inLiveResize || self.pulpLiveResizeActive) &&
        (newSize.width > oldSize.width || newSize.height > oldSize.height);
    const BOOL unchangedLiveResize = (self.inLiveResize || self.pulpLiveResizeActive) &&
                                     newSize.width == oldSize.width &&
                                     newSize.height == oldSize.height;
    if (expandingLiveResize) {
        self.metalLayer.contentsGravity = kCAGravityResize;
    } else if (!unchangedLiveResize) {
        self.metalLayer.contentsGravity = kCAGravityTopLeft;
    }
    [super setFrameSize:newSize];
    CGFloat scale =
        self.window ? self.window.backingScaleFactor : [NSScreen mainScreen].backingScaleFactor;
    self.metalLayer.contentsScale = scale;
    self.metalLayer.drawableSize = CGSizeMake(newSize.width * scale, newSize.height * scale);
}

- (void)viewWillStartLiveResize {
    [super viewWillStartLiveResize];
    self.pulpLiveResizeActive = YES;
}

- (void)viewDidEndLiveResize {
    [super viewDidEndLiveResize];
    self.pulpLiveResizeActive = NO;
    [self releaseResizeCoverAfterPresent];
}

- (void)releaseResizeCoverAfterPresent {
    const NSUInteger generation = self.resizeCoverGeneration;
    PulpMetalView* view = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 64 * NSEC_PER_MSEC), dispatch_get_main_queue(),
                   ^{
                     if (view.resizeCoverGeneration == generation)
                         view.metalLayer.contentsGravity = kCAGravityTopLeft;
                   });
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    CGFloat scale =
        self.window ? self.window.backingScaleFactor : [NSScreen mainScreen].backingScaleFactor;
    self.metalLayer.contentsScale = scale;
    CGSize backing = CGSizeMake(self.bounds.size.width * scale, self.bounds.size.height * scale);
    self.metalLayer.drawableSize = backing;
    if (self.backingChangedBlock)
        self.backingChangedBlock();
}

- (void)releaseDrawables {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _metalLayer.contents = nil;
    _metalLayer.drawableSize = CGSizeMake(1, 1);
    [CATransaction commit];
}

#if !__has_feature(objc_arc)
// Compiled without ARC: release the copied blocks; PulpView's dealloc releases
// the rest and frees the view.
- (void)dealloc {
    self.repaintBlock = nil;
    self.backingChangedBlock = nil;
    [super dealloc];
}
#endif

@end

#endif // TARGET_OS_OSX && PULP_VIEW_MAC_GPU_HOST
