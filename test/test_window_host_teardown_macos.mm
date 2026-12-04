// A destroyed standalone window host releases its window, view and layer.
//
// The macOS window hosts compile without ARC. A host that never releases the
// window, view and delegate it allocated, or a view whose dealloc never
// reaches [super dealloc], keeps the view, its layer and, for the GPU host,
// the CAMetalLayer's drawables alive after the window closes, so every window
// opened and closed (an inspector, a secondary window) adds one more. The
// layer is the proof a view was freed: a view whose retain count reaches zero
// reads nil through a weak reference even when it is never deallocated, but
// only a deallocated view releases its layer.
//
// Once a CAMetalLayer has presented, Core Animation can hold it from an
// implicit transaction on a dispatch worker thread until that thread exits,
// which no host code controls. The GPU layer is therefore checked on a window
// that has not rendered, and a rendering window is checked for what the host
// owns: its view and window are released and a still-held layer has given up
// its drawables. No window is ordered in.

#include <TargetConditionals.h>

#if TARGET_OS_OSX

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

#include <catch2/catch_test_macros.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/window_host.hpp>

#include <memory>

using namespace pulp::view;

namespace {

constexpr int kOpens = 3;

WindowOptions hidden_options(bool use_gpu) {
    WindowOptions o;
    o.title = "teardown";
    o.width = 64;
    o.height = 40;
    o.use_gpu = use_gpu;
    o.initially_hidden = true; // never on screen, never activates
    return o;
}

// Lets queued main-queue work, autorelease pools and Core Animation commits run.
void drain_main_queue() {
    for (int i = 0; i < 5; ++i) {
        @autoreleasepool {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
    }
}

struct Closed {
    __weak NSWindow* window = nil;
    __weak NSView* view = nil;
    __weak CALayer* layer = nil;
    bool ran = false;
};

enum class Use { cpu, gpu_unrendered, gpu_rendered };

Closed open_and_destroy(Use use) {
    Closed out;
    @autoreleasepool {
        View root;
        auto host = WindowHost::create(root, hidden_options(use != Use::cpu));
        REQUIRE(host);
        if (use != Use::cpu && !host->is_gpu_backed())
            return out;
        NSWindow* window = (__bridge NSWindow*)host->native_window_handle();
        NSView* view = (__bridge NSView*)host->native_content_view_handle();
        REQUIRE(window != nil);
        REQUIRE(view != nil);
        view.wantsLayer = YES;
        out.window = window;
        out.view = view;
        out.layer = view.layer;
        REQUIRE(out.layer != nil);
        if (use == Use::gpu_rendered)
            CHECK_FALSE(host->capture_back_buffer_png().empty());
        window = nil;
        view = nil;
        host.reset();
        out.ran = true;
    }
    drain_main_queue();
    return out;
}

} // namespace

TEST_CASE("CPU window host: destroying the host releases its window, view and layer",
          "[window-host][teardown][macos]") {
    [NSApplication sharedApplication];
    for (int i = 0; i < kOpens; ++i) {
        const auto closed = open_and_destroy(Use::cpu);
        REQUIRE(closed.ran);
        CHECK(closed.view == nil);
        CHECK(closed.layer == nil);
        CHECK(closed.window == nil);
    }
}

#ifdef PULP_HAS_SKIA
TEST_CASE("GPU window host: destroying the host releases its window, view and CAMetalLayer",
          "[window-host][teardown][macos][gpu]") {
    [NSApplication sharedApplication];
    for (int i = 0; i < kOpens; ++i) {
        const auto closed = open_and_destroy(Use::gpu_unrendered);
        if (!closed.ran)
            SKIP("no Dawn/Metal adapter in this process");
        CHECK(closed.view == nil);
        CHECK(closed.layer == nil);
        CHECK(closed.window == nil);
    }
}

TEST_CASE("GPU window host: a window that rendered releases its window and view",
          "[window-host][teardown][macos][gpu]") {
    [NSApplication sharedApplication];
    for (int i = 0; i < kOpens; ++i) {
        const auto closed = open_and_destroy(Use::gpu_rendered);
        if (!closed.ran)
            SKIP("no Dawn/Metal adapter in this process");
        CHECK(closed.view == nil);
        CHECK(closed.window == nil);
    }
}

TEST_CASE("GPU window host: a destroyed host gives up its layer's drawables",
          "[window-host][teardown][macos][gpu]") {
    // Whoever still holds the layer after the host is gone (Core Animation, or
    // code that kept the view) holds an empty one-pixel layer, not the
    // window's drawables.
    [NSApplication sharedApplication];
    CAMetalLayer* held = nil;
    @autoreleasepool {
        View root;
        auto host = WindowHost::create(root, hidden_options(true));
        REQUIRE(host);
        if (!host->is_gpu_backed())
            SKIP("no Dawn/Metal adapter in this process");
        held = (CAMetalLayer*)((__bridge NSView*)host->native_content_view_handle()).layer;
        REQUIRE([held isKindOfClass:[CAMetalLayer class]]);
        CHECK_FALSE(host->capture_back_buffer_png().empty());
        CHECK(held.drawableSize.width > 1);
        host.reset();
    }
    drain_main_queue();
    CHECK(held.contents == nil);
    CHECK(held.drawableSize.width == 1);
    CHECK(held.drawableSize.height == 1);
}
#endif

#endif // TARGET_OS_OSX
