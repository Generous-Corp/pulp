// After any resize the editor's native view fills the host's view exactly,
// whoever set the size first. A VST3 or CLAP host states a size (onSize,
// set_size) and also resizes its own view, in either order; an editor view
// that additionally tracked its parent by autoresizing took the last step
// twice.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#import <AppKit/AppKit.h>

#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/state/store.hpp>
#include <pulp/vellum/editor.hpp>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
// Runs once, inside the next size that a LayoutView takes.
std::function<void()> on_layout;
} // namespace

// Lays out in setFrameSize:, as an editor's native view does.
@interface LayoutView : NSView
@end
@implementation LayoutView
- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    if (const auto run = std::exchange(on_layout, {})) {
        [[self retain] autorelease];
        run();
    }
}
@end

namespace {

class Root final : public ::vellum::view::View {
  public:
    explicit Root(pulp::vellum::EditorEnv&) {}
    pulp::format::ViewSize editor_view_size() const {
        return {.preferred_width = 1000,
                .preferred_height = 620,
                .min_width = 760,
                .min_height = 420,
                .max_width = 2400,
                .max_height = 1600};
    }
    bool editor_paints_on_cpu() const {
        return true;
    }
};

class Processor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Fill";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.editor-fill";
        d.version = "1.0.0";
        return d;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
};

struct HostSize {
    std::uint32_t width;
    std::uint32_t height;
};

// An editor whose limits, view and answers the test controls.
class FakeEditor final : public pulp::format::Editor, public pulp::format::EditorNativeView {
  public:
    explicit FakeEditor(pulp::format::EditorContext& context) : context(context) {}
    ~FakeEditor() override {
        detach();
    }
    bool supports_parent(pulp::format::NativeParentKind) const override {
        return true;
    }
    bool attach(const pulp::format::NativeParent& parent) override {
        parent_ = (__bridge NSView*)parent.handle;
        add_view();
        return true;
    }
    void detach() override {
        [view_ removeFromSuperview];
        [view_ release];
        view_ = nil;
    }
    void invalidate() override {
        detach();
    }
    pulp::format::EditorSize size() const override {
        return size_;
    }
    bool set_size(const pulp::format::EditorSize& size) override {
        if (refuse)
            return false;
        size_ = clamped(size);
        if (const auto run = std::exchange(on_set_size, {})) {
            run(); // may destroy this editor
            return false;
        }
        return true;
    }
    pulp::format::ViewSize size_hints() const override {
        return {.preferred_width = 1000,
                .preferred_height = 620,
                .min_width = 100,
                .min_height = 100,
                .max_width = max_width,
                .max_height = max_height};
    }
    void* native_view() const noexcept override {
        return (__bridge void*)view_;
    }
    // A reload happens inside idle(), as the reloadable shell's does.
    void idle() override {
        if (shrink)
            size_ = clamped(size_);
        if (!reload)
            return;
        reload = false;
        NSView* const old = view_;
        add_view();
        [old removeFromSuperview];
        [old release];
        size_ = clamped(size_);
    }

    pulp::format::EditorContext& context;
    std::uint32_t max_width = 2400;
    std::uint32_t max_height = 1600;
    bool refuse = false;
    bool reload = false;
    bool shrink = false;
    double stale_width = 0; // how much narrower than the editor a new view starts
    std::function<void()> on_set_size;

  private:
    void add_view() {
        view_ = [[LayoutView alloc]
            initWithFrame:NSMakeRect(0, 0, size_.width - stale_width, size_.height)];
        [parent_ addSubview:view_];
    }
    pulp::format::EditorSize clamped(pulp::format::EditorSize size) const {
        size.width = std::min(size.width, max_width);
        size.height = std::min(size.height, max_height);
        return size;
    }
    pulp::format::EditorSize size_{1000, 620, 1.0};
    NSView* parent_ = nil;
    NSView* view_ = nil;
};

class FakeFactory final : public pulp::format::EditorFactory {
  public:
    bool supports(pulp::format::EditorRole) const override {
        return true;
    }
    std::unique_ptr<pulp::format::Editor> create(pulp::format::Processor&,
                                                 pulp::format::EditorContext& context,
                                                 pulp::format::EditorRole) override {
        auto editor = std::make_unique<FakeEditor>(context);
        last = editor.get();
        return editor;
    }
    FakeEditor* last = nullptr;
};

struct Host {
    pulp::state::StateStore store;
    Processor processor;
    NSWindow* window = nil;
    NSView* parent = nil;
    std::unique_ptr<pulp::format::ContractEditorSession> session;

    std::function<bool(const pulp::format::EditorSize&)> on_request_resize;

    explicit Host(HostSize initial_parent, bool states_every_size = true,
                  std::optional<HostSize> pre_attach_size = std::nullopt,
                  pulp::format::EditorFactory* factory = nullptr) {
        window = [[NSWindow alloc] initWithContentRect:NSMakeRect(-20000, -20000, 2600, 1700)
                                             styleMask:NSWindowStyleMaskBorderless
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
        window.releasedWhenClosed = NO;
        parent = [[NSView alloc]
            initWithFrame:NSMakeRect(0, 0, initial_parent.width, initial_parent.height)];
        [window.contentView addSubview:parent];
        pulp::format::ContractEditorSession::HostHooks hooks;
        hooks.host_states_every_size = states_every_size;
        hooks.host_sizes_parent_view = !states_every_size;
        hooks.request_resize = [this](const pulp::format::EditorSize& size) {
            return on_request_resize && on_request_resize(size);
        };
        session = pulp::format::ContractEditorSession::create(
            processor, store, factory ? *factory : *pulp::vellum::editor_factory<Root>(),
            std::move(hooks));
        REQUIRE(session);
        if (pre_attach_size) {
            auto size = *pre_attach_size;
            bool snapped = false;
            REQUIRE(session->set_host_size(size.width, size.height, snapped));
        }
        pulp::format::NativeParent native;
        native.kind = pulp::format::NativeParentKind::cocoa_view;
        native.handle = (__bridge void*)parent;
        REQUIRE(session->attach(native));
        REQUIRE(parent.subviews.count == 1);
    }
    ~Host() {
        session.reset();
        [parent removeFromSuperview];
        [parent release];
        [window release];
    }
    void host_resizes_view(HostSize size) {
        [parent setFrameSize:NSMakeSize(size.width, size.height)];
    }
    void host_resizes_view_fractional(CGFloat width, CGFloat height) {
        [parent setFrameSize:NSMakeSize(width, height)];
    }
    /// What VST3 onSize and CLAP set_size reach the session with.
    void host_states_size(HostSize size) {
        bool snapped = false;
        REQUIRE(session->set_host_size(size.width, size.height, snapped));
    }
    /// How far the view's top is above the host view's top; positive means the
    /// top of the editor is cut off.
    double top_cut() const {
        const NSRect f = parent.subviews.firstObject.frame;
        return NSMaxY(f) - parent.bounds.size.height;
    }
    std::string view_frame() const {
        const NSRect f = parent.subviews.firstObject.frame;
        return std::to_string(static_cast<int>(f.origin.x)) + "," +
               std::to_string(static_cast<int>(f.origin.y)) + " " +
               std::to_string(static_cast<int>(f.size.width)) + "x" +
               std::to_string(static_cast<int>(f.size.height));
    }
    NSSize view_size() const {
        return parent.subviews.firstObject.frame.size;
    }
};

std::string filling(HostSize size) {
    return "0,0 " + std::to_string(size.width) + "x" + std::to_string(size.height);
}

} // namespace

TEST_CASE("an editor view fills the host's view in either order of a resize",
          "[editor-host][view-fill]") {
    const std::vector<std::vector<HostSize>> drags = {
        {{1400, 900}},
        {{1100, 660}, {1200, 700}, {1300, 800}, {1400, 900}},
        {{1400, 900}, {900, 500}, {1000, 620}},
    };
    for (const bool view_first : {true, false}) {
        for (const auto& drag : drags) {
            @autoreleasepool {
                Host host({1000, 620});
                for (const HostSize size : drag) {
                    if (view_first) {
                        host.host_resizes_view(size);
                        host.host_states_size(size);
                    } else {
                        host.host_states_size(size);
                        host.host_resizes_view(size);
                    }
                    CAPTURE(view_first, size.width, size.height);
                    CHECK(host.view_frame() == filling(size));
                    CHECK(host.session->size().width == size.width);
                    CHECK(host.session->size().height == size.height);
                }
            }
        }
    }
}

TEST_CASE("an editor view follows a host that resizes only its own view",
          "[editor-host][view-fill]") {
    @autoreleasepool {
        Host host({1000, 620});
        host.host_resizes_view({1400, 900});
        CHECK(host.view_frame() == filling({1400, 900}));
    }
}

TEST_CASE("an editor view fills a host view that is laid out after the attach",
          "[editor-host][view-fill]") {
    @autoreleasepool {
        Host host({0, 0});
        host.host_resizes_view({1000, 620});
        CHECK(host.view_frame() == filling({1000, 620}));
    }
}

TEST_CASE("below the editor's smallest size the top left corner stays put",
          "[editor-host][view-fill]") {
    // VST3 and CLAP state every size; an Audio Unit host only resizes its view,
    // which is this order with the view left to autoresize.
    struct Case {
        bool states_every_size;
        bool view_first;
    };
    for (const Case c : {Case{true, true}, Case{true, false}, Case{false, true}}) {
        @autoreleasepool {
            Host host({1000, 620}, c.states_every_size);
            const auto resize = [&](HostSize size) {
                if (c.view_first) {
                    host.host_resizes_view(size);
                    host.host_states_size(size);
                } else {
                    host.host_states_size(size);
                    host.host_resizes_view(size);
                }
            };
            CAPTURE(c.states_every_size, c.view_first);
            resize({500, 300});
            CHECK(host.top_cut() == 0.0);
            CHECK(host.view_frame() == "0,-120 760x420");
            resize({1400, 900});
            CHECK(host.view_frame() == filling({1400, 900}));
        }
    }
}

TEST_CASE("an editor view is not moved while a larger size is on its way",
          "[editor-host][view-fill]") {
    @autoreleasepool {
        Host host({1000, 620});
        host.host_states_size({1400, 900}); // the host's view follows later
        CHECK(host.view_frame() == filling({1400, 900}));
        // Above the largest size the view is smaller than its host's and stays.
        host.host_resizes_view({2600, 1700});
        host.host_states_size({2600, 1700});
        CHECK(host.view_frame() == filling({2400, 1600}));
    }
}

TEST_CASE("a constrained editor survives intermediate parent resizes", "[editor-host][view-fill]") {
    @autoreleasepool {
        Host host({1000, 620});
        host.host_states_size({500, 300});
        host.host_resizes_view({700, 400});
        host.host_resizes_view({500, 300});
        CHECK(host.view_frame() == "0,-120 760x420");
    }
}

TEST_CASE("a constrained editor replays its size when attached after negotiation",
          "[editor-host][view-fill]") {
    @autoreleasepool {
        Host host({500, 300}, true, HostSize{500, 300});
        CHECK(host.view_frame() == "0,-120 760x420");
    }
}

TEST_CASE("a constrained editor survives fractional parent bounds", "[editor-host][view-fill]") {
    @autoreleasepool {
        Host host({1000, 620});
        host.host_states_size({500, 300});
        host.host_resizes_view_fractional(500.5, 300.5);
        CHECK(host.view_size().width == 760.0);
        CHECK(host.view_size().height == 420.0);
    }
}

TEST_CASE("a replaced editor view takes the size the new editor can hold",
          "[editor-host][view-fill]") {
    @autoreleasepool {
        FakeFactory factory;
        Host host({1000, 620}, true, std::nullopt, &factory);
        host.host_resizes_view({1400, 900});
        host.host_states_size({1400, 900});
        REQUIRE(host.view_frame() == filling({1400, 900}));
        factory.last->max_width = 1200;
        factory.last->max_height = 800;
        factory.last->reload = true;
        host.session->tick();
        REQUIRE(host.parent.subviews.count == 1);
        CHECK(host.view_size().width == 1200.0);
        CHECK(host.view_size().height == 800.0);
    }
}

TEST_CASE("an editor that clamps its own resize request keeps that size in the frame",
          "[editor-host][view-fill]") {
    @autoreleasepool {
        FakeFactory factory;
        Host host({1000, 620}, true, std::nullopt, &factory);
        factory.last->max_width = 1200;
        factory.last->max_height = 800;
        std::uint32_t reported_width = 0;
        std::uint32_t reported_height = 0;
        bool reported_snapped = false;
        host.on_request_resize = [&](const pulp::format::EditorSize& size) {
            host.host_resizes_view({size.width, size.height});
            std::uint32_t width = size.width;
            std::uint32_t height = size.height;
            bool snapped = false;
            const bool applied = host.session->set_host_size(width, height, snapped);
            reported_width = width;
            reported_height = height;
            reported_snapped = snapped;
            return applied;
        };
        REQUIRE(factory.last->context.request_resize({1400, 900, 1.0}));
        CHECK(reported_width == 1200);
        CHECK(reported_height == 800);
        CHECK(reported_snapped); // the host's window is asked back
        CHECK(host.view_size().width == 1200.0);
        CHECK(host.view_size().height == 800.0);
    }
}

TEST_CASE("an editor view keeps the editor's size when the editor refuses the host's",
          "[editor-host][view-fill]") {
    @autoreleasepool {
        FakeFactory factory;
        Host host({1000, 620}, true, std::nullopt, &factory);
        factory.last->refuse = true;
        host.host_resizes_view({1400, 900});
        std::uint32_t width = 1400;
        std::uint32_t height = 900;
        bool snapped = false;
        CHECK_FALSE(host.session->set_host_size(width, height, snapped));
        CHECK(host.view_size().width == 1000.0);
        CHECK(host.view_size().height == 620.0);
    }
}

TEST_CASE("a reload that keeps the view places the editor's new size", "[editor-host][view-fill]") {
    @autoreleasepool {
        FakeFactory factory;
        Host host({1000, 620}, true, std::nullopt, &factory);
        host.host_resizes_view({1400, 900});
        host.host_states_size({1400, 900});
        factory.last->max_width = 1200;
        factory.last->max_height = 800;
        factory.last->shrink = true;
        host.session->tick();
        CHECK(host.view_size().width == 1200.0);
        CHECK(host.view_size().height == 800.0);
    }
}

TEST_CASE("a host may close the editor while it takes a size", "[editor-host][view-fill]") {
    const bool destroy = GENERATE(true, false);
    const bool asked_by_editor = GENERATE(true, false);
    const bool in_layout = GENERATE(true, false);
    CAPTURE(destroy, asked_by_editor, in_layout);
    @autoreleasepool {
        FakeFactory factory;
        Host host({1000, 620}, true, std::nullopt, &factory);
        auto* const session = host.session.get();
        int closes = 0;
        const auto close = [&] {
            ++closes;
            if (destroy)
                host.session.reset();
            else
                host.session->close_for_owner();
        };
        if (in_layout)
            on_layout = close;
        else
            factory.last->on_set_size = close;
        bool taken = true;
        const auto state_size = [&](std::uint32_t width, std::uint32_t height) {
            bool snapped = false;
            return taken = session->set_host_size(width, height, snapped);
        };
        if (asked_by_editor) {
            host.on_request_resize = [&](const pulp::format::EditorSize& size) {
                return state_size(size.width, size.height);
            };
            CHECK_FALSE(factory.last->context.request_resize({1400, 900, 1.0}));
        } else {
            state_size(1400, 900);
        }
        on_layout = {};
        CHECK(closes == 1);
        CHECK_FALSE(taken);
        CHECK(host.parent.subviews.count == 0);
    }
}

TEST_CASE("a host may close the editor while its view is put back in place",
          "[editor-host][view-fill]") {
    const char when = GENERATE('p', 't', 'a'); // parent resize, tick, attach
    CAPTURE(when);
    @autoreleasepool {
        FakeFactory factory;
        Host host({1000, 620}, true, std::nullopt, &factory);
        host.host_states_size({1400, 900});
        auto* const session = host.session.get();
        int closes = 0;
        const auto close = [&] {
            ++closes;
            host.session.reset();
        };
        if (when == 'p') {
            [host.parent.subviews.firstObject setFrameSize:NSMakeSize(900, 600)];
            on_layout = close;
            host.host_resizes_view({1400, 900});
        } else if (when == 't') {
            factory.last->stale_width = 10;
            factory.last->reload = true;
            on_layout = close;
            session->tick();
        } else {
            session->detach();
            factory.last->stale_width = 10;
            pulp::format::NativeParent native;
            native.kind = pulp::format::NativeParentKind::cocoa_view;
            native.handle = (__bridge void*)host.parent;
            on_layout = close;
            CHECK_FALSE(session->attach(native));
        }
        on_layout = {};
        CHECK(closes == 1);
        CHECK(host.parent.subviews.count == 0);
    }
}
