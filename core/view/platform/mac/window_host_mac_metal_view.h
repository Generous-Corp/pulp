#pragma once

#include <TargetConditionals.h>
#if TARGET_OS_OSX && defined(__OBJC__) && defined(PULP_HAS_SKIA)

#include "window_host_mac_view.h"

#import <QuartzCore/CAMetalLayer.h>

// Private CAMetalLayer-backed view used only by MacGpuWindowHost. Its
// implementation is separate because it owns no host state or PulpView ivars.
@interface PulpMetalView : PulpView
@property(nonatomic, readonly) CAMetalLayer* metalLayer;
@property(nonatomic, copy) dispatch_block_t repaintBlock;
@property(nonatomic, copy) dispatch_block_t backingChangedBlock;
@property(nonatomic) BOOL pulpLiveResizeActive;
@property(nonatomic) NSUInteger resizeCoverGeneration;
// Clear the layer's contents and shrink its drawables to one pixel. Core
// Animation can keep a layer that has presented alive from a worker thread's
// transaction after the view lets go of it; a held layer then pins no
// window-sized surfaces. The host calls it at teardown.
- (void)releaseDrawables;
- (void)releaseResizeCoverAfterPresent;
@end

#endif // TARGET_OS_OSX && defined(__OBJC__) && defined(PULP_HAS_SKIA)
