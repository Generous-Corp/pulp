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

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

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
    __weak id delegate = nil;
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
        out.delegate = window.delegate;
        REQUIRE(out.delegate != nil);
        out.window = window;
        out.view = view;
        out.layer = view.layer;
        REQUIRE(out.layer != nil);
        if (use == Use::gpu_rendered) {
            CHECK_FALSE(host->capture_back_buffer_png().empty());
            if (host->supports_gpu_submission_evidence())
                CHECK(host->last_frame_gpu_submission_observed());
        }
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
        CHECK(closed.delegate == nil);
    }
}

TEST_CASE("CPU window host: the window delegate releases its callback blocks",
          "[window-host][teardown][macos]") {
    // The delegate holds copied blocks that capture the host; releasing the
    // delegate must release them too. A sentinel captured by one shows it.
    [NSApplication sharedApplication];
    __weak NSObject* captured = nil;
    @autoreleasepool {
        View root;
        auto host = WindowHost::create(root, hidden_options(false));
        REQUIRE(host);
        id delegate = ((__bridge NSWindow*)host->native_window_handle()).delegate;
        REQUIRE(delegate != nil);
        NSObject* sentinel = [NSObject new];
        captured = sentinel;
        void (^resize)(float, float) = ^(float, float) {
          (void)sentinel;
        };
        [delegate setValue:resize forKey:@"onResize"];
        sentinel = nil;
        resize = nil;
        delegate = nil;
        REQUIRE(captured != nil);
        host.reset();
    }
    drain_main_queue();
    CHECK(captured == nil);
}

TEST_CASE("CPU window host: a replaced tracking area is released",
          "[window-host][teardown][macos]") {
    [NSApplication sharedApplication];
    View root;
    auto host = WindowHost::create(root, hidden_options(false));
    REQUIRE(host);
    NSView* view = (__bridge NSView*)host->native_content_view_handle();
    REQUIRE(view != nil);
    __weak NSTrackingArea* replaced = nil;
    @autoreleasepool {
        [view updateTrackingAreas];
        replaced = [view valueForKey:@"trackingArea"];
        REQUIRE(replaced != nil);
        [view updateTrackingAreas];
        CHECK([view valueForKey:@"trackingArea"] != replaced);
    }
    drain_main_queue();
    CHECK(replaced == nil);
}

TEST_CASE("CPU window host: a delegate that outlives its host has no host callbacks left",
          "[window-host][teardown][macos]") {
    // The close and resize blocks capture the host; a delegate someone else
    // still holds must not call into a destroyed one.
    [NSApplication sharedApplication];
    id kept = nil;
    @autoreleasepool {
        View root;
        auto host = WindowHost::create(root, hidden_options(false));
        REQUIRE(host);
        host->set_close_callback([] {});
        kept = ((__bridge NSWindow*)host->native_window_handle()).delegate;
        REQUIRE(kept != nil);
        REQUIRE([kept valueForKey:@"onResize"] != nil);
        REQUIRE([kept valueForKey:@"onClose"] != nil);
        host.reset();
    }
    drain_main_queue();
    CHECK([kept valueForKey:@"onResize"] == nil);
    CHECK([kept valueForKey:@"onClose"] == nil);
}

TEST_CASE("CPU window host: a close callback that destroys its host keeps the closing window "
          "and delegate alive until the delegate returns",
          "[window-host][teardown][macos]") {
    // The delegate keeps using itself and the closing window after the close
    // callback returns. The test holds neither, so a callback that destroys
    // the host would free them mid-call unless the delegate retains both. The
    // weak references, read inside the callback once the host is gone, show
    // whether they are still alive.
    [NSApplication sharedApplication];
    struct Observed {
        __weak id delegate = nil;
        __weak NSWindow* window = nil;
        bool called = false;
        bool delegate_alive = false;
        bool window_alive = false;
    } observed;
    View root; // outlives the host, which detaches from it on destruction
    std::unique_ptr<WindowHost> host;
    __unsafe_unretained id delegate = nil;
    __unsafe_unretained NSWindow* window = nil;
    @autoreleasepool {
        auto options = hidden_options(false);
        options.secondary_window = true; // closing it does not stop the app
        host = WindowHost::create(root, options);
        REQUIRE(host);
        window = (__bridge NSWindow*)host->native_window_handle();
        REQUIRE(window != nil);
        delegate = window.delegate;
        REQUIRE(delegate != nil);
        observed.delegate = delegate;
        observed.window = window;
        auto* owner = &host;
        auto* seen = &observed;
        host->set_close_callback([owner, seen] {
            // This callable is destroyed with the host; use only locals after.
            auto* h = owner;
            auto* o = seen;
            @autoreleasepool {
                h->reset();
            }
            o->called = true;
            o->delegate_alive = o->delegate != nil;
            o->window_alive = o->window != nil;
        });
    }
    drain_main_queue();
    REQUIRE(observed.delegate != nil);
    // Called through the runtime with unretained arguments, as AppKit would.
    @autoreleasepool {
        const BOOL should_close = reinterpret_cast<BOOL (*)(id, SEL, NSWindow*)>(objc_msgSend)(
            delegate, @selector(windowShouldClose:), window);
        CHECK(should_close);
    }
    REQUIRE(observed.called);
    CHECK(host == nullptr);
    CHECK(observed.delegate_alive);
    CHECK(observed.window_alive);
    drain_main_queue();
    CHECK(observed.delegate == nil);
    CHECK(observed.window == nil);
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
        CHECK(closed.delegate == nil);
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
        CHECK(closed.delegate == nil);
    }
}

TEST_CASE("GPU window host: a view that outlives its host has no host callbacks left",
          "[window-host][teardown][macos][gpu]") {
    // The repaint and backing-change blocks capture the host; a view someone
    // else still holds must not call into a destroyed one.
    [NSApplication sharedApplication];
    NSView* kept = nil;
    @autoreleasepool {
        View root;
        auto host = WindowHost::create(root, hidden_options(true));
        REQUIRE(host);
        if (!host->is_gpu_backed())
            SKIP("no Dawn/Metal adapter in this process");
        kept = (__bridge NSView*)host->native_content_view_handle();
        REQUIRE([kept valueForKey:@"backingChangedBlock"] != nil);
        host.reset();
    }
    drain_main_queue();
    CHECK([kept valueForKey:@"backingChangedBlock"] == nil);
    CHECK([kept valueForKey:@"repaintBlock"] == nil);
}

TEST_CASE("GPU window host: each view gives back the Metal device reference it took",
          "[window-host][teardown][macos][gpu]") {
    [NSApplication sharedApplication];
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (device == nil)
        SKIP("no Metal device");
    // One host first, so anything created once per process is already held.
    if (!open_and_destroy(Use::gpu_unrendered).ran)
        SKIP("no Dawn/Metal adapter in this process");
    // Metal and Dawn take and drop their own references to the shared device,
    // so the count drifts by one or two either way. A view that keeps the
    // reference it took adds one per view: across 8 views that is 8.
    constexpr int kViews = 8;
    // -retainCount, asked through the runtime because ARC forbids naming it.
    auto retain_count = [&] {
        return reinterpret_cast<NSUInteger (*)(id, SEL)>(objc_msgSend)(
            device, sel_registerName("retainCount"));
    };
    const auto before = static_cast<long>(retain_count());
    for (int i = 0; i < kViews; ++i)
        REQUIRE(open_and_destroy(Use::gpu_unrendered).ran);
    const long grown = static_cast<long>(retain_count()) - before;
    INFO("device retain count grew by " << grown << " across " << kViews << " views");
    CHECK(grown <= 2);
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

TEST_CASE("GPU window host: the view's initial background color is not leaked",
          "[window-host][teardown][macos][gpu]") {
    // The view seeds its layer with a created color in its initializer, before
    // any host sets a background. The view is made directly so that color is
    // what the layer holds when it is read.
    [NSApplication sharedApplication];
    Class metal_view_class = Nil;
    @autoreleasepool {
        View root;
        auto host = WindowHost::create(root, hidden_options(true));
        REQUIRE(host);
        if (!host->is_gpu_backed())
            SKIP("no Dawn/Metal adapter in this process");
        metal_view_class = [(__bridge NSView*)host->native_content_view_handle() class];
        host.reset();
    }
    REQUIRE(metal_view_class != Nil);
    CGColorRef seeded = nullptr;
    @autoreleasepool {
        NSView* view = [[metal_view_class alloc] initWithFrame:NSMakeRect(0, 0, 64, 40)];
        REQUIRE(view != nil);
        seeded = view.layer.backgroundColor;
        REQUIRE(seeded != nullptr);
        // Hold it while a distinct color replaces it and the view goes away, so
        // a reference the initializer never gave back is still counted after.
        CFRetain(seeded);
        [CATransaction begin];
        [CATransaction setDisableActions:YES]; // no animation holds the old color
        [view setValue:@(0x123456u) forKey:@"backgroundRGB"];
        [CATransaction commit];
        REQUIRE(view.layer.backgroundColor != seeded);
        view = nil;
    }
    drain_main_queue();
    const auto remaining = CFGetRetainCount(seeded);
    INFO("initial background color retain count after the view is gone: " << remaining);
    CHECK(remaining == 1); // this test's explicit retain is the only owner
    CFRelease(seeded);
}

namespace {

std::atomic<int> g_drawables{0};
std::atomic<int> g_presented_handlers{0};
std::atomic<int> g_presented_flushes{0};
thread_local bool g_in_presented_handler = false;
// The calling thread's own flushes, and the last presented handler registered.
thread_local int t_flushes = 0;
MTLDrawablePresentedHandler g_last_presented_handler = nil;

// Counts every drawable a CAMetalLayer hands out and every presented handler a
// drawable registers, by wrapping the two methods for this object's lifetime.
// The wrappers only count and call through; the destructor puts the original
// implementations back so no other test runs with them, and leaves the
// wrappers themselves allocated for any call still running on another thread.
class DrawableCounters {
  public:
    DrawableCounters() {
        Class drawable_class = NSClassFromString(@"CAMetalDrawable");
        add_ = drawable_class
                   ? class_getInstanceMethod(drawable_class, @selector(addPresentedHandler:))
                   : nullptr;
        next_ = class_getInstanceMethod([CAMetalLayer class], @selector(nextDrawable));
        flush_ = class_getClassMethod([CATransaction class], @selector(flush));
        if (add_ == nullptr || next_ == nullptr || flush_ == nullptr)
            return;
        using AddFn = void (*)(id, SEL, MTLDrawablePresentedHandler);
        using NextFn = id (*)(id, SEL);
        using FlushFn = void (*)(id, SEL);
        original_add_ = method_getImplementation(add_);
        original_next_ = method_getImplementation(next_);
        original_flush_ = method_getImplementation(flush_);
        auto add = reinterpret_cast<AddFn>(original_add_);
        auto next = reinterpret_cast<NextFn>(original_next_);
        auto flush = reinterpret_cast<FlushFn>(original_flush_);
        add_block_ = imp_implementationWithBlock(^(id self, MTLDrawablePresentedHandler handler) {
          ++g_presented_handlers;
          g_last_presented_handler = [handler copy];
          MTLDrawablePresentedHandler observed = ^(id drawable) {
            g_in_presented_handler = true;
            handler(drawable);
            g_in_presented_handler = false;
          };
          add(self, @selector(addPresentedHandler:), observed);
        });
        next_block_ = imp_implementationWithBlock(^id(id self) {
          id drawable = next(self, @selector(nextDrawable));
          if (drawable)
              ++g_drawables;
          return drawable;
        });
        flush_block_ = imp_implementationWithBlock(^(id self) {
          ++t_flushes;
          if (g_in_presented_handler)
              ++g_presented_flushes;
          flush(self, @selector(flush));
        });
        method_setImplementation(add_, add_block_);
        method_setImplementation(next_, next_block_);
        method_setImplementation(flush_, flush_block_);
    }
    ~DrawableCounters() {
        if (original_add_)
            method_setImplementation(add_, original_add_);
        if (original_next_)
            method_setImplementation(next_, original_next_);
        if (original_flush_)
            method_setImplementation(flush_, original_flush_);
        g_last_presented_handler = nil;
        // The wrapper IMPs are deliberately never freed: a Metal worker can
        // still be inside one after the originals are back, and freeing it
        // would pull the code out from under that call.
    }
    DrawableCounters(const DrawableCounters&) = delete;
    DrawableCounters& operator=(const DrawableCounters&) = delete;
    bool installed() const {
        return original_add_ != nullptr && original_next_ != nullptr && original_flush_ != nullptr;
    }

  private:
    Method add_ = nullptr;
    Method next_ = nullptr;
    Method flush_ = nullptr;
    IMP original_add_ = nullptr;
    IMP original_next_ = nullptr;
    IMP original_flush_ = nullptr;
    IMP add_block_ = nullptr;
    IMP next_block_ = nullptr;
    IMP flush_block_ = nullptr;
};

} // namespace

TEST_CASE("GPU window host: every drawable it presents flushes Core Animation when presented",
          "[window-host][teardown][macos][gpu]") {
    // Metal releases a presented drawable on a notification-queue worker, which
    // opens an implicit Core Animation transaction there that nothing commits
    // and that keeps the layer alive until the worker exits. The layer
    // registers a presented handler on every drawable it hands out, which
    // flushes that transaction. The leak itself needs Metal's notification
    // queue and does not reproduce in a quiet test process, so the hook is
    // what is checked.
    [NSApplication sharedApplication];
    DrawableCounters counters;
    if (!counters.installed())
        SKIP("CAMetalDrawable's presented-handler method is not reachable here");
    @autoreleasepool {
        View root;
        auto host = WindowHost::create(root, hidden_options(true));
        REQUIRE(host);
        if (!host->is_gpu_backed())
            SKIP("no Dawn/Metal adapter in this process");
        const int drawables_before = g_drawables.load();
        const int handlers_before = g_presented_handlers.load();
        for (int i = 0; i < kOpens; ++i)
            CHECK_FALSE(host->capture_back_buffer_png().empty());
        const int drawables = g_drawables.load() - drawables_before;
        const int handlers = g_presented_handlers.load() - handlers_before;
        INFO("drawables " << drawables << ", presented handlers " << handlers);
        REQUIRE(drawables > 0); // the control: frames really took drawables
        CHECK(handlers >= drawables);
        host.reset();
    }
    for (int i = 0; i < 50 && g_presented_flushes.load() == 0; ++i) {
        drain_main_queue();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(g_presented_flushes.load() > 0);
}

TEST_CASE("GPU window host: a presented handler does not flush Core Animation on the main thread",
          "[window-host][resize][macos][gpu]") {
    // Metal can run the handler on the main thread; flushing there can crash the
    // host during a resize. Worker threads have no run loop to commit for them.
    [NSApplication sharedApplication];
    if (MTLCreateSystemDefaultDevice() == nil)
        SKIP("no Metal device in this process");
    DrawableCounters counters;
    REQUIRE(counters.installed());
    View root;
    auto host = WindowHost::create(root, hidden_options(true));
    REQUIRE(host);
    // With a Metal device the window must get its GPU host.
    REQUIRE(host->is_gpu_backed());
    CAMetalLayer* layer =
        (CAMetalLayer*)((__bridge NSView*)host->native_content_view_handle()).layer;
    REQUIRE([layer isKindOfClass:[CAMetalLayer class]]);
    g_last_presented_handler = nil;
    @autoreleasepool {
        REQUIRE([layer nextDrawable] != nil);
    }
    MTLDrawablePresentedHandler handler = g_last_presented_handler;
    REQUIRE(handler != nil);

    t_flushes = 0;
    handler(nil);
    CHECK(t_flushes == 0);
    int on_worker = 0;
    std::thread([&] {
        handler(nil);
        on_worker = t_flushes;
    }).join();
    CHECK(on_worker == 1);
}

namespace {

// Counts paints, and counts the ones that land after its owner released it.
struct PaintProbe : View {
    std::atomic<int> paints{0};
    std::atomic<bool> released{false};
    std::atomic<int> paints_after_release{0};
    void paint(pulp::canvas::Canvas&) override {
        ++paints;
        if (released.load())
            ++paints_after_release;
    }
};

void stop_app_from_queue() {
    // Same idiom as production's request_cocoa_app_stop().
    [NSApp stop:nil];
    NSEvent* wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                       location:NSZeroPoint
                                  modifierFlags:0
                                      timestamp:0
                                   windowNumber:0
                                        context:nil
                                        subtype:0
                                          data1:0
                                          data2:0];
    [NSApp postEvent:wake atStart:NO];
}

} // namespace

TEST_CASE("GPU window host: no frame is painted after the close callback has run",
          "[window-host][teardown][macos][gpu]") {
    [NSApplication sharedApplication];
    PaintProbe root;
    auto options = hidden_options(true);
    options.secondary_window = true; // closing it leaves the app loop to the test
    auto host = WindowHost::create(root, options);
    REQUIRE(host);
    if (!host->is_gpu_backed())
        SKIP("no Dawn/Metal adapter in this process");

    // The close callback releases the tree's owner, as a standalone's does.
    host->set_close_callback([&root] { root.released = true; });
    id delegate = ((__bridge NSWindow*)host->native_window_handle()).delegate;
    NSWindow* window = (__bridge NSWindow*)host->native_window_handle();
    REQUIRE(delegate != nil);

    // A repaint request every 20 ms keeps the frame gate open, so only a host
    // that stopped its frame sources can stay quiet.
    WindowHost* raw = host.get();
    PaintProbe* probe = &root;
    NSTimer* requests = [NSTimer scheduledTimerWithTimeInterval:0.02
                                                        repeats:YES
                                                          block:^(NSTimer*) {
                                                            raw->repaint();
                                                          }];

    __block int paints_at_close = -1;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC), dispatch_get_main_queue(),
                   ^{
                     paints_at_close = probe->paints.load();
                     reinterpret_cast<BOOL (*)(id, SEL, NSWindow*)>(objc_msgSend)(
                         delegate, @selector(windowShouldClose:), window);
                   });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1200 * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), ^{
                     [requests invalidate];
                     stop_app_from_queue();
                   });
    host->run_event_loop_until([] { return true; });
    [requests invalidate];
    drain_main_queue();

    REQUIRE(root.released.load());
    // Control: the same instrument saw frames paint while the window was open.
    INFO("paints before close " << paints_at_close << ", total " << root.paints.load());
    REQUIRE(paints_at_close > 0);
    CHECK(root.paints.load() == paints_at_close);
    CHECK(root.paints_after_release.load() == 0);

    // Control in the other direction: entering the event loop again drives
    // frames for the same window, so the quiet above was the close's doing.
    root.released = false;
    NSTimer* again = [NSTimer scheduledTimerWithTimeInterval:0.02
                                                     repeats:YES
                                                       block:^(NSTimer*) {
                                                         raw->repaint();
                                                       }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC), dispatch_get_main_queue(),
                   ^{
                     [again invalidate];
                     stop_app_from_queue();
                   });
    host->run_event_loop_until([] { return true; });
    [again invalidate];
    drain_main_queue();
    CHECK(root.paints.load() > paints_at_close);
}
#endif

#endif // TARGET_OS_OSX
