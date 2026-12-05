// A closed plug-in editor releases its view and the view's layer.
//
// The macOS plug-in hosts compile without ARC. A host that never releases the
// view it allocated keeps the view, its layer and, for the GPU host, the
// CAMetalLayer's drawables alive after the editor closes, so every reopen adds
// one more. The layer is the proof a view was freed: a view whose retain
// count reaches zero reads nil through a weak reference even when it is never
// deallocated, but only a deallocated view releases its layer.
//
// Once a CAMetalLayer has presented a drawable, Core Animation can hold it
// from an implicit transaction on a dispatch worker thread until that thread
// exits, which no host code controls. The GPU layer is therefore checked on
// an editor that has not presented, and a presenting editor is checked for
// what the host owns: it reopens, presents again and releases its view.
// No window is ordered in.

#include <TargetConditionals.h>

#if TARGET_OS_OSX

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

#include <catch2/catch_test_macros.hpp>
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/view.hpp>

#include <memory>

using namespace pulp::view;

namespace {

constexpr int kOpens = 3;

std::unique_ptr<PluginViewHost> make_host(View& root, bool use_gpu) {
    PluginViewHost::Options o;
    o.size = {64, 40};
    o.use_gpu = use_gpu;
    return PluginViewHost::create(root, o);
}

NSWindow* hidden_window() {
    // Never ordered in: nothing reaches the screen.
    NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 64, 40)
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    window.releasedWhenClosed = NO;
    return window;
}

// Lets queued main-queue work and Core Animation commits run.
void drain_main_queue() {
    for (int i = 0; i < 5; ++i) {
        @autoreleasepool {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
    }
}

struct Closed {
    __weak NSView* view = nil;
    __weak CALayer* layer = nil;
    bool ran = false;
};

enum class Use { cpu, gpu_unattached, gpu_presenting };

Closed open_and_close(Use use, bool detach_first) {
    Closed out;
    @autoreleasepool {
        View root;
        auto host = make_host(root, use != Use::cpu);
        REQUIRE(host);
        if (use != Use::cpu && host->gpu_surface() == nullptr)
            return out;
        NSView* view = (__bridge NSView*)host->native_handle();
        REQUIRE(view != nil);
        view.wantsLayer = YES;
        out.view = view;
        out.layer = view.layer;
        REQUIRE(out.layer != nil);
        NSWindow* window = hidden_window();
        if (use != Use::gpu_unattached) {
            host->attach_to_parent((__bridge void*)window.contentView);
            if (use == Use::gpu_presenting)
                CHECK(host->present_first_frame());
            if (detach_first)
                host->detach();
        }
        host.reset();
        CHECK(window.contentView.subviews.count == 0);
        view = nil;
        [window close];
        out.ran = true;
    }
    drain_main_queue();
    return out;
}

} // namespace

TEST_CASE("CPU plug-in host: closing the editor releases its view and layer on every reopen",
          "[plugin-view-host][teardown][macos]") {
    [NSApplication sharedApplication];
    for (int i = 0; i < kOpens; ++i) {
        const auto closed = open_and_close(Use::cpu, /*detach_first=*/true);
        REQUIRE(closed.ran);
        CHECK(closed.view == nil);
        CHECK(closed.layer == nil);
    }
}

TEST_CASE("CPU plug-in host: destroying an attached editor releases its view and layer",
          "[plugin-view-host][teardown][macos]") {
    [NSApplication sharedApplication];
    const auto closed = open_and_close(Use::cpu, /*detach_first=*/false);
    REQUIRE(closed.ran);
    CHECK(closed.view == nil);
    CHECK(closed.layer == nil);
}

#ifdef PULP_HAS_SKIA
TEST_CASE("GPU plug-in host: closing an editor releases its view and CAMetalLayer",
          "[plugin-view-host][teardown][macos][gpu]") {
    [NSApplication sharedApplication];
    for (int i = 0; i < kOpens; ++i) {
        const auto closed = open_and_close(Use::gpu_unattached, /*detach_first=*/true);
        if (!closed.ran)
            SKIP("no Dawn/Metal adapter in this process");
        CHECK(closed.view == nil);
        CHECK(closed.layer == nil);
    }
}

TEST_CASE("GPU plug-in host: a closed editor gives up its layer's drawables",
          "[plugin-view-host][teardown][macos][gpu]") {
    // Whoever still holds the layer after close (Core Animation, or a host
    // that kept the view) holds an empty one-pixel layer, not the editor's
    // drawables.
    [NSApplication sharedApplication];
    CAMetalLayer* held = nil;
    @autoreleasepool {
        View root;
        auto host = make_host(root, /*use_gpu=*/true);
        REQUIRE(host);
        if (host->gpu_surface() == nullptr)
            SKIP("no Dawn/Metal adapter in this process");
        NSWindow* window = hidden_window();
        held = (CAMetalLayer*)((__bridge NSView*)host->native_handle()).layer;
        REQUIRE([held isKindOfClass:[CAMetalLayer class]]);
        host->attach_to_parent((__bridge void*)window.contentView);
        CHECK(host->present_first_frame());
        CHECK(held.drawableSize.width > 1);
        host->detach();
        host.reset();
        [window close];
    }
    drain_main_queue();
    CHECK(held.contents == nil);
    CHECK(held.drawableSize.width == 1);
    CHECK(held.drawableSize.height == 1);
}

TEST_CASE("GPU plug-in host: a presenting editor reopens and releases its view",
          "[plugin-view-host][teardown][macos][gpu]") {
    [NSApplication sharedApplication];
    for (int detach_first : {1, 0}) {
        for (int i = 0; i < kOpens; ++i) {
            const auto closed = open_and_close(Use::gpu_presenting, detach_first != 0);
            if (!closed.ran)
                SKIP("no Dawn/Metal adapter in this process");
            CHECK(closed.view == nil);
        }
    }
}
#endif

#endif // TARGET_OS_OSX
