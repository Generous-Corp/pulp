// After any resize the editor's native view fills the host's view exactly,
// whoever set the size first. A VST3 or CLAP host states a size (onSize,
// set_size) and also resizes its own view, in either order; an editor view
// that additionally tracked its parent by autoresizing took the last step
// twice.

#include <catch2/catch_test_macros.hpp>

#import <AppKit/AppKit.h>

#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/state/store.hpp>
#include <pulp/vellum/editor.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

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

struct Host {
    pulp::state::StateStore store;
    Processor processor;
    NSWindow* window = nil;
    NSView* parent = nil;
    std::unique_ptr<pulp::format::ContractEditorSession> session;

    explicit Host(HostSize initial_parent, bool states_every_size = true,
                  std::optional<HostSize> pre_attach_size = std::nullopt) {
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
        session = pulp::format::ContractEditorSession::create(
            processor, store, *pulp::vellum::editor_factory<Root>(), std::move(hooks));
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
