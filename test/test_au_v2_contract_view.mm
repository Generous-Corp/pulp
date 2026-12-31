// test_au_v2_contract_view.mm — the AU v2 Cocoa view factory for a processor
// that supplies an editor factory (au_v2_contract_view.mm).
//
// The view module is compiled into this test with test-unique class names. A
// fake Audio Unit answers only the private editor-context property, which is
// all the factory reads, and carries a ContractSessionRegistry the way the AU
// adapters do. The editor records every contract call.

#include <catch2/catch_test_macros.hpp>

#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AudioUnit/AUCocoaUIView.h>

#include "support/recording_contract_editor.hpp"
#include "support/state_keeper_scenarios.hpp"

#include <pulp/format/au_v2_common.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/detail/au_resize_trace.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/runtime/alive_token.hpp>
#include <pulp/state/store.hpp>

#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace pulp::format::au {
void set_contract_resize_follows_container_for_testing(std::optional<bool> follows);
EditorKeyEvent contract_key_event(unsigned short key_code, NSString* characters,
                                  NSEventModifierFlags flags, bool is_down, bool is_repeat);
}

using pulp::test_support::contract_config;
using pulp::test_support::contract_log;
using pulp::test_support::EditorEnvironment;
using pulp::test_support::MainLoop;
using pulp::test_support::RecordingContractFactory;
using pulp::test_support::reset_contract_recording;
using pulp::test_support::ScopedManualSnapTimer;

namespace {

constexpr pulp::state::ParamID kGain = 1;

class ContractProcessor final : public pulp::test::StateKeeperProcessor {
  public:
    explicit ContractProcessor(bool has_factory) : has_factory_(has_factory) {}
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Contract AU";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.au-contract-view";
        d.version = "1.0.0";
        return d;
    }
    void define_parameters(pulp::state::StateStore& store) override {
        pulp::state::ParamInfo info;
        info.id = kGain;
        info.name = "Gain";
        info.range = {0.0f, 1.0f, 0.5f};
        store.add_parameter(info);
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    pulp::format::EditorFactory* editor_factory() override {
        return has_factory_ ? &factory_ : nullptr;
    }
    std::optional<std::uint32_t> editor_background() const override {
        return background;
    }

    std::optional<std::uint32_t> background;

  private:
    bool has_factory_;
    RecordingContractFactory factory_;
};

// What an AU adapter instance holds for its editors, declared in the same
// order: the store, the processor, then the session registry.
struct FakeInstance {
    pulp::state::StateStore store;
    std::unique_ptr<ContractProcessor> processor;
    pulp::format::plugin_state_io::StateKeeper keeper;
    pulp::runtime::AliveToken alive;
    std::unique_ptr<pulp::format::ContractSessionRegistry> sessions =
        std::make_unique<pulp::format::ContractSessionRegistry>();

    explicit FakeInstance(bool has_factory)
        : processor(std::make_unique<ContractProcessor>(has_factory)) {
        processor->set_state_store(&store);
        processor->define_parameters(store);
    }
};
FakeInstance* g_instance = nullptr;

struct FakeAU {
    AudioComponentPlugInInterface iface{};
};

OSStatus fake_get_property(void*, AudioUnitPropertyID id, AudioUnitScope, AudioUnitElement,
                           void* out, UInt32* io_size) {
    if (id != pulp::format::au::kPulpEditorContextProperty || !out || !io_size ||
        *io_size < sizeof(pulp::format::au::PulpEditorContext) || g_instance == nullptr)
        return kAudioUnitErr_InvalidProperty;
    auto* ctx = static_cast<pulp::format::au::PulpEditorContext*>(out);
    ctx->processor = g_instance->processor.get();
    ctx->store = &g_instance->store;
    ctx->owner_alive = g_instance->alive.capture();
    ctx->contract_sessions = g_instance->sessions.get();
    ctx->state_keeper = &g_instance->keeper;
    *io_size = sizeof(*ctx);
    return noErr;
}
OSStatus fake_open(void*, AudioComponentInstance) {
    return noErr;
}
OSStatus fake_close(void* self) {
    delete static_cast<FakeAU*>(self);
    return noErr;
}
AudioComponentMethod fake_lookup(SInt16 selector) {
    if (selector == kAudioUnitGetPropertySelect)
        return reinterpret_cast<AudioComponentMethod>(&fake_get_property);
    return nullptr;
}
AudioComponentPlugInInterface* fake_factory(const AudioComponentDescription*) {
    auto* au = new FakeAU;
    au->iface.Open = fake_open;
    au->iface.Close = fake_close;
    au->iface.Lookup = fake_lookup;
    return &au->iface;
}

AudioUnit fake_audio_unit() {
    static AudioComponent comp = [] {
        AudioComponentDescription desc{kAudioUnitType_Effect, 'CtVw', 'PlTs', 0, 0};
        return AudioComponentRegister(&desc, CFSTR("Pulp: contract view test"), 1, fake_factory);
    }();
    AudioUnit au = nullptr;
    REQUIRE(comp != nullptr);
    REQUIRE(AudioComponentInstanceNew(comp, &au) == noErr);
    return au;
}

NSView* open_view(AudioUnit au) {
    Class factory_class = NSClassFromString(@"PulpAUContractViewFactory_Test");
    REQUIRE(factory_class != nil);
    id<AUCocoaUIBase> factory = [[factory_class alloc] init];
    NSView* view = [factory uiViewForAudioUnit:au withSize:NSMakeSize(480, 320)];
    [factory release];
    return view;
}

NSWindow* make_window() {
    NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(-20000, -20000, 800, 600)
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    window.releasedWhenClosed = NO;
    return window;
}

NSEvent* key_event(NSEventType type, unsigned short code, NSString* chars,
                   NSEventModifierFlags modifiers = 0) {
    return [NSEvent keyEventWithType:type
                            location:NSZeroPoint
                       modifierFlags:modifiers
                           timestamp:0
                        windowNumber:0
                             context:nil
                          characters:chars
         charactersIgnoringModifiers:chars
                           isARepeat:NO
                             keyCode:code];
}

} // namespace

TEST_CASE("AU v2 advertises the contract view factory under its unique name",
          "[auv2][editor-host][au-contract]") {
    using namespace pulp::format::au;
    REQUIRE(g_cocoa_view_info_filler != nullptr);
    AudioUnitCocoaViewInfo info{};
    REQUIRE(g_cocoa_view_info_filler(&info));
    REQUIRE(info.mCocoaAUViewBundleLocation != nullptr);
    NSString* name = (__bridge NSString*)info.mCocoaAUViewClass[0];
    REQUIRE([name isEqualToString:@"PulpAUContractViewFactory_Test"]);
    Class cls = NSClassFromString(name);
    REQUIRE(cls != nil);
    REQUIRE([cls conformsToProtocol:@protocol(AUCocoaUIBase)]);
    CFRelease(info.mCocoaAUViewBundleLocation);
    CFRelease(info.mCocoaAUViewClass[0]);
}

TEST_CASE("AU v2 counts a window only when its contract editor opened",
          "[auv2][editor-host][au-contract][state-keeper]") {
    EditorEnvironment env;
    reset_contract_recording();
    const int failure = GENERATE(0, 1, 2);
    contract_config().factory_builds_editor = failure != 1;
    contract_config().attach_succeeds = failure != 2;
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    pulp::test::check_state_keeper_window(instance.keeper, instance.store, *instance.processor,
                                          failure == 0, [&] {
                                              @autoreleasepool {
                                                  CHECK((open_view(au) != nil) == (failure == 0));
                                              }
                                          });
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
    reset_contract_recording();
}

TEST_CASE("AU v2 fits an oversized fixed-design editor before attaching it",
          "[auv2][editor-host][au-contract]") {
    using namespace pulp::format;
    EditorEnvironment env;
    const NSRect visible = [NSScreen mainScreen].visibleFrame;
    if (visible.size.width < 400 || visible.size.height < 300)
        SKIP("Test requires a macOS display");

    reset_contract_recording();
    const auto width = static_cast<std::uint32_t>(visible.size.width) + 400;
    contract_config().initial_size = {width, width, 1.0};
    contract_config().identity_adjust = true;
    ViewSize hints;
    hints.preferred_width = hints.preferred_height = width;
    hints.min_width = 200;
    hints.min_height = 150;
    hints.aspect_ratio = 1.0;
    hints.viewport_policy = ViewportPolicy::FixedDesign;
    contract_config().size_hints_override = hints;

    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSSize mountedSize = NSZeroSize;
    @autoreleasepool {
        NSView* view = open_view(au);
        if (view != nil)
            mountedSize = view.frame.size;
    }
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
    reset_contract_recording();

    CHECK(mountedSize.width > 200);
    CHECK(mountedSize.width == mountedSize.height);
    CHECK(mountedSize.width <= visible.size.width);
    CHECK(mountedSize.height < visible.size.height);
}

TEST_CASE("AU v2 opens, sizes and closes a contract editor, twice",
          "[auv2][editor-host][au-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    ScopedManualSnapTimer settle;
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();

    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        // Sized to the editor, which is attached into this container.
        REQUIRE(view.frame.size.width == 400);
        REQUIRE(view.frame.size.height == 300);
        REQUIRE(contract_log().saw("attach:cocoa_view"));
        REQUIRE(contract_log().parent_handle == (__bridge void*)view);
        REQUIRE(instance.sessions->size() == 1);
        // An in-process host reaches the open editor through the view's
        // session; any other view has none.
        auto* session = pulp::format::au::contract_view_session((__bridge void*)view);
        REQUIRE(session != nullptr);
        REQUIRE(session->editor() != nullptr);
        // Its keys arrive after AppKit's key-equivalent pass, and it says so.
        REQUIRE(contract_log().context->query_extension(
                    pulp::format::editor_keys_after_native_pass_extension_id) != nullptr);
        NSView* other = [[NSView alloc] initWithFrame:NSZeroRect];
        REQUIRE(pulp::format::au::contract_view_session((__bridge void*)other) == nullptr);
        [other release];
        REQUIRE(pulp::format::au::contract_view_session(nullptr) == nullptr);

        [window.contentView addSubview:view];
        REQUIRE(contract_log().saw("visible:on"));

        // The host resizes the view; an undersized frame is moved up to the
        // editor's minimum.
        [view setFrameSize:NSMakeSize(640, 480)];
        REQUIRE(contract_log().saw("set_size:640x480"));
        const auto calls = contract_log().calls.size();
        [view setFrameSize:NSMakeSize(100, 100)];
        // The editor takes the size inside its bounds at once; the frame is
        // brought there once the host's sizes settle.
        REQUIRE(contract_log().saw("set_size:200x150"));
        settle.fire();
        REQUIRE(view.frame.size.width == 200);
        REQUIRE(view.frame.size.height == 150);
        REQUIRE(contract_log().calls.size() > calls);
        [view setFrameSize:NSMakeSize(640, 480)];

        // The window's backing scale reaches the editor's size.
        [view viewDidChangeBackingProperties];
        REQUIRE(contract_log().last_scale == window.backingScaleFactor);

        // An editor resize request moves the container's frame.
        REQUIRE(contract_log().context->request_resize({720, 540, 1.0}));
        REQUIRE(view.frame.size.width == 720);
        REQUIRE(view.frame.size.height == 540);
        // The editor's "mark unsaved" request reaches the adapter's flag.
        REQUIRE_FALSE(instance.processor->state_dirty_pending());
        REQUIRE(contract_log().context->host_action({pulp::format::HostAction::mark_state_dirty}));
        REQUIRE(instance.processor->consume_state_dirty_flag());

        // Keys reaching the container: Space is offered and continues to the
        // host; a key the editor consumes stops here.
        [view keyDown:key_event(NSEventTypeKeyDown, 49, @" ")];
        REQUIRE(contract_log().saw("offer:space"));
        [view keyDown:key_event(NSEventTypeKeyDown, 0, @"a")];
        REQUIRE(contract_log().saw("offer:char"));

        // A drag through the port, then the host closes the editor mid-drag.
        auto& port = contract_log().context->params();
        port.begin(kGain);
        port.set(kGain, 0.75f);
        REQUIRE(instance.store.open_gesture_count() == 1);
        [view removeFromSuperview];
        REQUIRE(contract_log().saw("visible:off"));
        [view release];
    }
    REQUIRE(contract_log().saw("detach"));
    REQUIRE_FALSE(contract_log().saw("invalidate"));
    REQUIRE(contract_log().live == 0);
    REQUIRE(instance.store.open_gesture_count() == 0);
    REQUIRE(instance.sessions->size() == 0);

    // Reopen: a fresh editor reads the value the first one set.
    contract_log().calls.clear();
    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        REQUIRE(contract_log().context->params().get(kGain) == 0.75f);
        [view release];
    }
    REQUIRE(contract_log().live == 0);

    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE(
    "an AU v2 contract view snaps a host resize to the editor's declared hints once it settles",
    "[auv2][editor-host][au-contract][resize-hints]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config() = {};
    ScopedManualSnapTimer settle;
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();
    @autoreleasepool {
        contract_config().identity_adjust = true; // the view alone enforces the hints
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [window.contentView addSubview:view];

        // The editor takes the constrained size at once; the frame is the
        // host's until the sizes settle.
        [view setFrameSize:NSMakeSize(1000, 1000)];
        REQUIRE(view.frame.size.width == 1000);
        REQUIRE(contract_log().saw("set_size:800x600"));
        REQUIRE(settle.armed());
        settle.fire();
        REQUIRE(view.frame.size.width == 800);
        REQUIRE(view.frame.size.height == 600);

        // A burst of sizes moves the frame once, after the last.
        const int starts = settle.starts();
        for (int i = 0; i < 30; ++i)
            [view setFrameSize:NSMakeSize(900 + i, 500)];
        REQUIRE(settle.starts() >= starts + 30);
        REQUIRE(view.frame.size.width == 929);
        settle.fire();
        REQUIRE(view.frame.size.width == 667);
        REQUIRE(view.frame.size.height == 500);
        [view release];
    }
    contract_config() = {};
    contract_config().identity_adjust = true;
    contract_config().default_hints = true;
    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [window.contentView addSubview:view];
        // A fixed-size editor takes no host size: it is told nothing and the
        // frame returns to its size.
        const auto calls = contract_log().calls.size();
        [view setFrameSize:NSMakeSize(900, 700)];
        REQUIRE(view.frame.size.width == 900);
        REQUIRE(contract_log().calls.size() == calls);
        settle.fire();
        REQUIRE(view.frame.size.width == 400);
        REQUIRE(view.frame.size.height == 300);
        [view release];
    }
    contract_config() = {};
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE("an AU v2 contract editor ticks only while its view lives",
          "[auv2][editor-host][au-contract][idle]") {
    EditorEnvironment env;
    reset_contract_recording();
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    MainLoop loop;

    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        REQUIRE(loop.run_until([] { return contract_log().idles >= 3; }));
        [view release];
    }
    const int at_release = contract_log().idles;
    loop.run_for(0.1);
    REQUIRE(contract_log().idles == at_release);

    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE("disposing the AU instance closes a contract editor its view still holds",
          "[auv2][editor-host][au-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    auto instance = std::make_unique<FakeInstance>(true);
    g_instance = instance.get();
    AudioUnit au = fake_audio_unit();
    MainLoop loop;

    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        contract_log().context->params().begin(kGain);
        REQUIRE(instance->store.open_gesture_count() == 1);

        // The adapter's registry goes before its processor (member order).
        // The host still holds the view, so the editor detaches from it in
        // order rather than being invalidated.
        instance->sessions.reset();
        REQUIRE(contract_log().saw("detach"));
        REQUIRE_FALSE(contract_log().saw("invalidate"));
        REQUIRE(contract_log().live == 0);
        REQUIRE(instance->store.open_gesture_count() == 0);
        instance.reset();
        g_instance = nullptr;

        // The view outlives its instance: resizing, ticking and releasing it
        // touch nothing that is gone, and the editor is not detached twice.
        const auto calls = contract_log().calls.size();
        [view setFrameSize:NSMakeSize(500, 400)];
        loop.run_for(0.1);
        REQUIRE(contract_log().idles == 0);
        [view release];
        REQUIRE(contract_log().calls.size() == calls);
    }
    AudioComponentInstanceDispose(au);
}

TEST_CASE("disposing the AU instance off the main thread cuts the store at once and closes "
          "the editor on the main thread later",
          "[auv2][editor-host][au-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    auto instance = std::make_unique<FakeInstance>(true);
    g_instance = instance.get();
    AudioUnit au = fake_audio_unit();
    MainLoop loop;

    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        auto& params = contract_log().context->params();
        params.begin(kGain);
        REQUIRE(instance->store.open_gesture_count() == 1);

        // The disposing thread does not wait for the main thread. If it did,
        // the timed wait below gives up, and the main loop then lets it finish
        // so it can be joined before the test fails.
        dispatch_semaphore_t disposed = dispatch_semaphore_create(0);
        std::thread disposer([&] {
            instance->sessions.reset();
            dispatch_semaphore_signal(disposed);
        });
        const bool finished =
            dispatch_semaphore_wait(
                disposed,
                dispatch_time(DISPATCH_TIME_NOW, 3 * static_cast<int64_t>(NSEC_PER_SEC))) == 0;
        if (!finished)
            loop.run_until([] { return contract_log().live == 0; });
        disposer.join();
        dispatch_release(disposed);
        REQUIRE(finished);

        // Done on the disposing thread: every gesture released and the port
        // cut from the store, so the store may go before the editor closes.
        REQUIRE(instance->store.open_gesture_count() == 0);
        // The parameter list is the port's own copy and stays readable.
        REQUIRE(params.info(kGain) != nullptr);
        params.begin(kGain);
        REQUIRE(instance->store.open_gesture_count() == 0);
        contract_config().write_on_close = kGain;
        // The editor itself is still open: it closes on the main thread.
        REQUIRE_FALSE(contract_log().saw("detach"));
        REQUIRE(contract_log().live == 1);

        instance.reset();
        g_instance = nullptr;
        REQUIRE(loop.run_until([] { return contract_log().live == 0; }));
        REQUIRE(contract_log().saw("detach"));
        REQUIRE_FALSE(contract_log().saw("invalidate"));
        REQUIRE(contract_log().off_main_thread_calls == 0);
        // Only here has the processor gone first, and the write it makes while
        // closing is refused instead of reaching the destroyed store.
        REQUIRE(contract_log().closed_after_owner == 1);
        REQUIRE(contract_log().value_written_on_close == 0.0f);
        const auto calls = contract_log().calls.size();
        [view release];
        REQUIRE(contract_log().calls.size() == calls);
    }
    AudioComponentInstanceDispose(au);
}

TEST_CASE("disposing the AU instance off the main thread never waits for a blocked main thread",
          "[auv2][editor-host][au-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    auto instance = std::make_unique<FakeInstance>(true);
    g_instance = instance.get();
    AudioUnit au = fake_audio_unit();
    MainLoop loop;

    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);

        // A host whose main thread blocks until its worker has disposed of the
        // instance. Waiting for the main thread on that worker would hang both.
        dispatch_semaphore_t disposed = dispatch_semaphore_create(0);
        std::thread disposer([&] {
            instance->sessions.reset();
            dispatch_semaphore_signal(disposed);
        });
        const bool finished =
            dispatch_semaphore_wait(
                disposed,
                dispatch_time(DISPATCH_TIME_NOW, 3 * static_cast<int64_t>(NSEC_PER_SEC))) == 0;
        // Run the main loop either way, so a waiting worker can finish and be
        // joined before the verdict.
        loop.run_until([] { return contract_log().live == 0; });
        disposer.join();
        dispatch_release(disposed);
        CHECK(finished);

        REQUIRE(contract_log().saw("detach"));
        REQUIRE(contract_log().live == 0);
        REQUIRE(contract_log().off_main_thread_calls == 0);
        instance.reset();
        g_instance = nullptr;
        [view release];
    }
    AudioComponentInstanceDispose(au);
}

TEST_CASE("an AU v2 contract container shows the plug-in's declared editor colour",
          "[auv2][editor-host][au-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    ScopedManualSnapTimer settle;

    SECTION("a declared colour backs the container before the first frame") {
        FakeInstance instance(true);
        instance.processor->background = 0x05070A;
        g_instance = &instance;
        AudioUnit au = fake_audio_unit();
        @autoreleasepool {
            NSView* view = [open_view(au) retain];
            REQUIRE(view != nil);
            REQUIRE(view.layer != nil);
            NSColor* colour = [NSColor colorWithCGColor:view.layer.backgroundColor];
            REQUIRE(colour != nil);
            NSColor* srgb = [colour colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
            REQUIRE(srgb != nil);
            CHECK(static_cast<int>(srgb.redComponent * 255.0 + 0.5) == 0x05);
            CHECK(static_cast<int>(srgb.greenComponent * 255.0 + 0.5) == 0x07);
            CHECK(static_cast<int>(srgb.blueComponent * 255.0 + 0.5) == 0x0A);
            CHECK(srgb.alphaComponent == 1.0);
            [view release];
        }
        AudioComponentInstanceDispose(au);
        g_instance = nullptr;
    }

    SECTION("no declared colour leaves the container's backing alone") {
        FakeInstance instance(true);
        g_instance = &instance;
        AudioUnit au = fake_audio_unit();
        @autoreleasepool {
            NSView* view = [open_view(au) retain];
            REQUIRE(view != nil);
            CHECK((view.layer == nil || view.layer.backgroundColor == nullptr));
            [view release];
        }
        AudioComponentInstanceDispose(au);
        g_instance = nullptr;
    }
}

TEST_CASE("AU v2 serves no contract view without an editor factory or in CI",
          "[auv2][editor-host][au-contract]") {
    reset_contract_recording();
    AudioUnit au = fake_audio_unit();
    {
        EditorEnvironment env;
        FakeInstance instance(false);
        g_instance = &instance;
        @autoreleasepool {
            REQUIRE(open_view(au) == nil);
        }
    }
    {
        EditorEnvironment env;
        FakeInstance instance(true);
        g_instance = &instance;
        contract_config().factory_builds_editor = false;
        @autoreleasepool {
            REQUIRE(open_view(au) == nil);
        }
        contract_config() = {};
        contract_config().attach_succeeds = false;
        @autoreleasepool {
            REQUIRE(open_view(au) == nil);
        }
        REQUIRE(contract_log().live == 0);
        contract_config() = {};
        ::setenv("CI", "1", 1);
        @autoreleasepool {
            REQUIRE(open_view(au) == nil);
        }
    }
    g_instance = nullptr;
    AudioComponentInstanceDispose(au);
}

TEST_CASE("AppKit key events map to the contract's key events",
          "[auv2][editor-host][au-contract]") {
    using pulp::format::EditorKey;
    using pulp::format::au::contract_key_event;
    const auto space = contract_key_event(49, @" ", NSEventModifierFlagShift, true, false);
    REQUIRE(space.key == EditorKey::space);
    REQUIRE(space.character == U' ');
    REQUIRE(space.modifiers == pulp::format::editor_modifier_shift);

    struct Case {
        unsigned short code;
        EditorKey key;
    };
    const Case cases[] = {
        {36, EditorKey::enter},     {76, EditorKey::enter},      {48, EditorKey::tab},
        {51, EditorKey::backspace}, {53, EditorKey::escape},     {117, EditorKey::delete_forward},
        {123, EditorKey::left},     {124, EditorKey::right},     {125, EditorKey::down},
        {126, EditorKey::up},       {115, EditorKey::home},      {119, EditorKey::end},
        {116, EditorKey::page_up},  {121, EditorKey::page_down}, {0, EditorKey::none}};
    for (const auto& c : cases) {
        CAPTURE(c.code);
        REQUIRE(contract_key_event(c.code, @"", 0, true, false).key == c.key);
    }
    const auto chord = contract_key_event(0, @"a",
                                          NSEventModifierFlagCommand | NSEventModifierFlagOption |
                                              NSEventModifierFlagControl,
                                          false, false);
    REQUIRE(chord.character == U'a');
    REQUIRE_FALSE(chord.is_down);
    REQUIRE(chord.modifiers ==
            (pulp::format::editor_modifier_command | pulp::format::editor_modifier_alt |
             pulp::format::editor_modifier_control));
    // A function key's private-use code point is not text.
    const unichar f1 = 0xF704;
    REQUIRE(contract_key_event(122, [NSString stringWithCharacters:&f1 length:1], 0, true, false)
                .character == 0);
}

TEST_CASE("AU v2 acknowledges a fixed editor's resize request", "[auv2][editor-host][resize-ack]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().default_hints = true;
    ScopedManualSnapTimer settle;
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        REQUIRE(contract_log().context->request_resize({600, 450, 1.0}));
        REQUIRE(contract_log().saw("set_size:600x450"));
        REQUIRE(view.frame.size.width == 600);
        REQUIRE(view.frame.size.height == 450);
        REQUIRE_FALSE(settle.armed());
        [view release];
    }
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE("AU v2 reports a refused editor resize request and leaves the frame alone",
          "[auv2][editor-host][resize-ack]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().default_hints = true;
    ScopedManualSnapTimer settle;
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        // The recording editor refuses anything under 200x150.
        REQUIRE_FALSE(contract_log().context->request_resize({100, 100, 1.0}));
        REQUIRE(view.frame.size.width == 400);
        REQUIRE(view.frame.size.height == 300);
        // The refusal left no pending request behind to acknowledge later.
        REQUIRE(contract_log().context->request_resize({600, 450, 1.0}));
        REQUIRE(view.frame.size.width == 600);
        [view release];
    }
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE("AppKit key events carry an astral character whole and drop a lone surrogate",
          "[auv2][editor-host][au-contract]") {
    using pulp::format::au::contract_key_event;
    // U+1F600 arrives from AppKit as a UTF-16 pair.
    NSString* emoji = @"\U0001F600";
    REQUIRE(emoji.length == 2);
    REQUIRE(contract_key_event(0, emoji, 0, true, false).character == char32_t{0x1F600});
    // A high surrogate with no low one, a low one alone, and a reversed pair
    // are not scalar values: they type nothing.
    const unichar high = 0xD83D;
    const unichar low = 0xDE00;
    REQUIRE(contract_key_event(0, [NSString stringWithCharacters:&high length:1], 0, true, false)
                .character == 0);
    REQUIRE(contract_key_event(0, [NSString stringWithCharacters:&low length:1], 0, true, false)
                .character == 0);
    const unichar reversed[2] = {low, high};
    REQUIRE(contract_key_event(0, [NSString stringWithCharacters:reversed length:2], 0, true, false)
                .character == 0);
    // A high surrogate followed by a non-surrogate is dropped too.
    const unichar broken[2] = {high, u'a'};
    REQUIRE(contract_key_event(0, [NSString stringWithCharacters:broken length:2], 0, true, false)
                .character == 0);
}

TEST_CASE("an AU v2 contract editor's resize request is guarded and rolled back when refused",
          "[auv2][editor-host][au-contract][resize-request]") {
    EditorEnvironment env;
    reset_contract_recording();
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();
    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [window.contentView addSubview:view];
        auto* context = contract_log().context;
        REQUIRE(context != nullptr);

        // Accepted: the frame and the editor both take the size.
        REQUIRE(context->request_resize({600, 450, 1.0}));
        REQUIRE(view.frame.size.width == 600);
        REQUIRE(view.frame.size.height == 450);
        REQUIRE(contract_log().saw("set_size:600x450"));

        // The editor refuses a size under its own minimum: the frame goes back.
        const auto kept = view.frame.size;
        REQUIRE_FALSE(context->request_resize({100, 100, 1.0}));
        REQUIRE(view.frame.size.width == kept.width);
        REQUIRE(view.frame.size.height == kept.height);

        // An editor that refuses a size its limits allow: the frame goes back
        // and the editor is told it kept its size.
        contract_config().refuse_set_size = true;
        REQUIRE_FALSE(context->request_resize({640, 480, 1.0}));
        contract_config().refuse_set_size = false;
        REQUIRE(view.frame.size.width == kept.width);
        REQUIRE(view.frame.size.height == kept.height);

        // A request for the size both the frame and the editor already have is
        // accepted without a change.
        REQUIRE(context->request_resize({600, 450, 1.0}));
        REQUIRE(view.frame.size.width == 600);

        // Zero is refused.
        REQUIRE_FALSE(context->request_resize({0, 450, 1.0}));
        [view release];
    }
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE("an AU v2 contract editor's resize request is refused off the main thread",
          "[auv2][editor-host][au-contract][resize-request]") {
    EditorEnvironment env;
    reset_contract_recording();
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();
    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [window.contentView addSubview:view];
        const auto frame = view.frame.size;
        bool accepted = true;
        std::thread([&] {
            accepted = contract_log().context->request_resize({640, 480, 1.0});
        }).join();
        REQUIRE_FALSE(accepted);
        REQUIRE(view.frame.size.width == frame.width);
        REQUIRE(view.frame.size.height == frame.height);
        // Control: the same request on the main thread is accepted.
        REQUIRE(contract_log().context->request_resize({640, 480, 1.0}));
        REQUIRE(view.frame.size.width == 640);
        [view release];
    }
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE("an AU v2 contract editor cannot start a resize from inside the resize it is handling",
          "[auv2][editor-host][au-contract][resize-request]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().resize_inside_set_size = true;
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();
    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [window.contentView addSubview:view];
        // Joining the window already told the editor its scale: only the
        // request made inside the resize below counts.
        contract_log().nested_resize_result.reset();
        REQUIRE(contract_log().context->request_resize({600, 450, 1.0}));
        REQUIRE(contract_log().nested_resize_result.has_value());
        REQUIRE_FALSE(*contract_log().nested_resize_result);
        REQUIRE(view.frame.size.width == 600);
        REQUIRE(view.frame.size.height == 450);
        [view release];
    }
    contract_config() = {};
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE(
    "an AU v2 contract editor's resize request is not accepted just because the frame matches",
    "[auv2][editor-host][au-contract][resize-request]") {
    EditorEnvironment env;
    reset_contract_recording();
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();
    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [window.contentView addSubview:view];
        auto* context = contract_log().context;
        REQUIRE(context->request_resize({600, 450, 1.0}));
        // The editor now refuses every size while the host moves the frame to
        // 640x480: the frame and the request match, the editor does not.
        contract_config().refuse_set_size = true;
        [view setFrameSize:NSMakeSize(640, 480)];
        REQUIRE(view.frame.size.width == 640);
        REQUIRE_FALSE(context->request_resize({640, 480, 1.0}));
        // The frame follows the editor, which kept 600x450.
        REQUIRE(view.frame.size.width == 600);
        REQUIRE(view.frame.size.height == 450);
        [view release];
    }
    contract_config() = {};
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

// Forces the host-follows-container answer for one scope and restores host
// detection in the destructor, so a failing assertion cannot leak it.
struct ScopedFollowContainer {
    explicit ScopedFollowContainer(bool follows) {
        pulp::format::au::set_contract_resize_follows_container_for_testing(follows);
    }
    ~ScopedFollowContainer() {
        pulp::format::au::set_contract_resize_follows_container_for_testing(std::nullopt);
    }
    ScopedFollowContainer(const ScopedFollowContainer&) = delete;
    ScopedFollowContainer& operator=(const ScopedFollowContainer&) = delete;
};

// A container that resizes itself to match its subview, the way Logic does.
static bool g_container_shifts_origin = false;
@interface PulpTestFollowingContainer : NSView
@end
@implementation PulpTestFollowingContainer
- (void)didAddSubview:(NSView*)subview {
    [super didAddSubview:subview];
    subview.postsFrameChangedNotifications = YES;
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(subviewResized:)
                                                 name:NSViewFrameDidChangeNotification
                                               object:subview];
}
- (void)subviewResized:(NSNotification*)note {
    NSView* subview = note.object;
    [self setFrameSize:subview.frame.size];
    if (g_container_shifts_origin && subview.frame.size.width == 640)
        [subview setFrameOrigin:NSMakePoint(5, 0)];
}
- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [super dealloc];
}
@end

TEST_CASE("an AU v2 contract editor's resize request checks the host's container when the host "
          "follows it",
          "[auv2][editor-host][au-contract][resize-request]") {
    EditorEnvironment env;
    reset_contract_recording();
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();
    ScopedFollowContainer follow(true);
    @autoreleasepool {
        // A container that does not follow: the request is rolled back.
        NSView* still = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
        [window.contentView addSubview:still];
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [still addSubview:view];
        const auto kept = view.frame.size;
        auto* session = pulp::format::au::contract_view_session(view);
        REQUIRE(session != nullptr);
        // The host can shrink the frame below the editor's limits without
        // changing the editor. A refused request must restore the editor's
        // captured size, not the mismatched host frame.
        [view setFrameOrigin:NSMakePoint(7, 9)];
        contract_config().refuse_set_size = true;
        [view setFrameSize:NSMakeSize(100, 100)];
        contract_config().refuse_set_size = false;
        REQUIRE(view.frame.size.width == 100);
        REQUIRE(session->size().width == 400);
        REQUIRE(session->size().height == 300);
        REQUIRE_FALSE(contract_log().context->request_resize({640, 480, 1.0}));
        REQUIRE(session->size().width == 400);
        REQUIRE(session->size().height == 300);
        REQUIRE(view.frame.size.width == 400);
        REQUIRE(view.frame.size.height == 300);
        REQUIRE(view.frame.origin.x == 7);
        REQUIRE(view.frame.origin.y == 9);
        REQUIRE(still.frame.size.width == 400);
        REQUIRE(still.frame.size.height == 300);
        REQUIRE_FALSE(contract_log().context->request_resize({640, 480, 1.0}));
        REQUIRE(view.frame.size.width == kept.width);
        REQUIRE(view.frame.size.height == kept.height);
        REQUIRE(still.frame.size.width == 400);
        // The view and the editor already at the requested size inside a
        // container of another size: not accepted, since the container has not
        // followed.
        [view setFrameSize:NSMakeSize(640, 480)];
        REQUIRE(view.frame.size.width == 640);
        REQUIRE(still.frame.size.width == 400);
        REQUIRE_FALSE(contract_log().context->request_resize({640, 480, 1.0}));
        // Control: once the container matches, the same request is accepted.
        [still setFrameSize:NSMakeSize(640, 480)];
        REQUIRE(contract_log().context->request_resize({640, 480, 1.0}));
        [view removeFromSuperview];
        [view release];
        [still release];
    }
    reset_contract_recording();
    @autoreleasepool {
        // A container that follows the view: the request is accepted.
        PulpTestFollowingContainer* following =
            [[PulpTestFollowingContainer alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
        [window.contentView addSubview:following];
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [following addSubview:view];
        REQUIRE(contract_log().context->request_resize({640, 480, 1.0}));
        REQUIRE(view.frame.size.width == 640);
        REQUIRE(following.frame.size.width == 640);
        [view removeFromSuperview];
        [view release];
        [following release];
    }
    reset_contract_recording();
    @autoreleasepool {
        // A container that follows the size but moves the view's origin: the
        // request is rolled back and the frame is restored in full.
        g_container_shifts_origin = true;
        PulpTestFollowingContainer* shifting =
            [[PulpTestFollowingContainer alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
        [window.contentView addSubview:shifting];
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [shifting addSubview:view];
        const auto before = view.frame;
        REQUIRE_FALSE(contract_log().context->request_resize({640, 480, 1.0}));
        REQUIRE(view.frame.origin.x == before.origin.x);
        REQUIRE(view.frame.size.width == before.size.width);
        g_container_shifts_origin = false;
        [shifting setFrameSize:NSMakeSize(500, 375)];
        REQUIRE(NSEqualSizes(view.frame.size, NSMakeSize(500, 375)));
        [view removeFromSuperview];
        [view release];
        [shifting release];
    }
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE("an AU v2 contract editor takes one resize from a host, whichever view the host resizes",
          "[auv2][editor-host][au-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();
    // `act` resizes something; the editor must hear one size, once. The sizes
    // keep the test editor's 4:3 aspect, so none is adjusted.
    const auto one_resize = [](const char* size, const std::function<void()>& act) {
        contract_log().calls.clear();
        act();
        std::vector<std::string> sizes;
        for (const auto& call : contract_log().calls)
            if (call.starts_with("set_size:"))
                sizes.push_back(call);
        CHECK(sizes == std::vector<std::string>{std::string("set_size:") + size});
    };
    for (const bool container_follows : {false, true}) {
        INFO("the host's container follows the view: " << container_follows);
        ScopedFollowContainer follow(container_follows);
        @autoreleasepool {
            Class container_class =
                container_follows ? [PulpTestFollowingContainer class] : [NSView class];
            NSView* container = [[container_class alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
            [window.contentView addSubview:container];
            NSView* view = [open_view(au) retain];
            REQUIRE(view != nil);
            REQUIRE(NSEqualSizes(view.frame.size, NSMakeSize(400, 300)));
            [container addSubview:view];

            // The host resizes only the container, as Logic can.
            one_resize("500x375", [&] { [container setFrameSize:NSMakeSize(500, 375)]; });
            CHECK(NSEqualRects(view.frame, NSMakeRect(0, 0, 500, 375)));

            // The host resizes the view itself, by either setter.
            const auto container_size = [&](CGFloat w, CGFloat h) {
                return container_follows ? NSMakeSize(w, h) : NSMakeSize(500, 375);
            };
            one_resize("520x390", [&] { [view setFrameSize:NSMakeSize(520, 390)]; });
            CHECK(NSEqualSizes(view.frame.size, NSMakeSize(520, 390)));
            CHECK(NSEqualSizes(container.frame.size, container_size(520, 390)));
            one_resize("540x405", [&] { [view setFrame:NSMakeRect(0, 0, 540, 405)]; });
            CHECK(NSEqualSizes(view.frame.size, NSMakeSize(540, 405)));
            CHECK(NSEqualSizes(container.frame.size, container_size(540, 405)));

            // The editor asks for a size of its own.
            one_resize("480x360",
                       [&] { CHECK(contract_log().context->request_resize({480, 360, 1.0})); });
            CHECK(NSEqualSizes(view.frame.size, NSMakeSize(480, 360)));
            CHECK(NSEqualSizes(container.frame.size, container_size(480, 360)));

            // The view still follows its container after all of that.
            const NSSize before = container.frame.size;
            one_resize("520x390", [&] {
                [container setFrameSize:NSMakeSize(before.width + 40, before.height + 30)];
            });
            CHECK(NSEqualSizes(view.frame.size, NSMakeSize(520, 390)));

            [view removeFromSuperview];
            [view release];
            [container removeFromSuperview];
            [container release];
        }
        reset_contract_recording();
    }
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE("an AU v2 contract editor fits its container again after the container was too small",
          "[auv2][editor-host][au-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    ScopedManualSnapTimer settle;
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();
    for (const bool container_follows : {false, true}) {
        INFO("the host's container follows the view: " << container_follows);
        ScopedFollowContainer follow(container_follows);
        @autoreleasepool {
            Class container_class =
                container_follows ? [PulpTestFollowingContainer class] : [NSView class];
            NSView* container = [[container_class alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
            [window.contentView addSubview:container];
            NSView* view = [open_view(au) retain];
            REQUIRE(view != nil);
            [container addSubview:view];

            // Below the editor's 200x150 minimum: the view keeps the minimum.
            [container setFrameSize:NSMakeSize(120, 90)];
            settle.fire();
            CHECK(NSEqualSizes(view.frame.size, NSMakeSize(200, 150)));
            [container setFrameSize:NSMakeSize(400, 300)];
            CHECK(NSEqualSizes(view.frame.size, NSMakeSize(400, 300)));

            // A request refused while the container is too small changes
            // nothing about the size that follows the container.
            if (!container_follows) {
                ScopedFollowContainer strict(true);
                [container setFrameSize:NSMakeSize(120, 90)];
                settle.fire();
                REQUIRE_FALSE(contract_log().context->request_resize({640, 480, 1.0}));
                CHECK(NSEqualSizes(view.frame.size, NSMakeSize(200, 150)));
                [container setFrameSize:NSMakeSize(400, 300)];
                CHECK(NSEqualSizes(view.frame.size, NSMakeSize(400, 300)));
            }

            // Nothing left of it, and back.
            [container setFrameSize:NSZeroSize];
            [container setFrameSize:NSMakeSize(480, 360)];
            CHECK(NSEqualSizes(view.frame.size, NSMakeSize(480, 360)));

            // Another shape than the editor's 4:3: the view keeps its own, and
            // fits the container again as soon as that has the shape.
            [container setFrameSize:NSMakeSize(480, 300)];
            settle.fire();
            CHECK_FALSE(NSEqualSizes(view.frame.size, NSMakeSize(480, 300)));
            [container setFrameSize:NSMakeSize(520, 390)];
            CHECK(NSEqualSizes(view.frame.size, NSMakeSize(520, 390)));

            // A host that chose another mask keeps AppKit's rule for it.
            view.autoresizingMask = NSViewNotSizable;
            [container setFrameSize:NSMakeSize(400, 300)];
            CHECK(NSEqualSizes(view.frame.size, NSMakeSize(520, 390)));

            [view removeFromSuperview];
            [view release];
            [container removeFromSuperview];
            [container release];
        }
        reset_contract_recording();
    }
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

TEST_CASE("the container-follow test seam is found by the lookup the shipping check uses",
          "[auv2][editor-host][au-contract][shipping]") {
    CHECK(dlsym(RTLD_DEFAULT, "_ZN4pulp6format2au49set_contract_resize_follows_container_for_"
                              "testingENSt3__18optionalIbEE") != nullptr);
}

TEST_CASE(
    "an AU v2 editor's own resize request is acknowledged once, then limits apply to the host",
    "[auv2][editor-host][au-contract][resize-request]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().identity_adjust = true;
    ScopedManualSnapTimer settle;
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    NSWindow* window = make_window();
    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        [window.contentView addSubview:view];
        auto* session = pulp::format::au::contract_view_session(view);
        REQUIRE(session != nullptr);
        // The editor asks for a size over its own maximum (800x600): it asked,
        // so it is acknowledged and taken as is.
        REQUIRE(contract_log().context->request_resize({900, 700, 1.0}));
        REQUIRE(session->size().width == 900);
        REQUIRE_FALSE(session->has_pending_resize(900, 700));
        REQUIRE(view.frame.size.width == 900);
        // The acknowledgment was used up: the host sending the same size is a
        // host size again, and the editor's limits apply.
        [view setFrameSize:NSMakeSize(901, 700)];
        [view setFrameSize:NSMakeSize(900, 700)];
        REQUIRE(session->size().width == 800);
        [view release];
    }
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

namespace {

// A fresh directory standing in for the user's home.
std::string make_trace_home() {
    NSString* dir =
        [NSTemporaryDirectory() stringByAppendingPathComponent:[[NSUUID UUID] UUIDString]];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:nil];
    return dir.UTF8String;
}

std::string read_file(const std::string& path) {
    std::ifstream in(path);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

struct TraceOverrideReset {
    ~TraceOverrideReset() {
        pulp::format::detail::set_au_resize_trace_for_testing(std::nullopt);
    }
};

} // namespace

TEST_CASE("the AU resize trace is off by default and on with its touch file or variable",
          "[auv2][editor-host][au-contract][resize-trace]") {
    using pulp::format::detail::resolve_au_resize_trace;
    const auto home = make_trace_home();

    auto off = resolve_au_resize_trace(nullptr, home);
    CHECK_FALSE(off.enabled);
    CHECK(off.log_path.empty());
    CHECK_FALSE(resolve_au_resize_trace("0", home).enabled);
    CHECK_FALSE(resolve_au_resize_trace("", home).enabled);

    auto by_env = resolve_au_resize_trace("1", home);
    CHECK(by_env.enabled);
    CHECK(by_env.log_path == home + "/Library/Logs/Pulp/au-resize-trace.log");

    // The touch file alone turns it on: an out-of-process host never passes
    // the shell's environment to the plug-in.
    std::ofstream(home + "/Library/Logs/Pulp/au-resize-trace.enabled").put('\n');
    auto by_file = resolve_au_resize_trace(nullptr, home);
    CHECK(by_file.enabled);
    CHECK(by_file.log_path == home + "/Library/Logs/Pulp/au-resize-trace.log");
}

TEST_CASE("the AU resize trace log appends and rolls over at its cap",
          "[auv2][editor-host][au-contract][resize-trace]") {
    const auto path = make_trace_home() + "/trace.log";
    const std::string line(40, 'x');
    for (int i = 0; i < 3; ++i)
        pulp::format::detail::au_resize_trace_append(path, line + "\n", 100);
    CHECK(read_file(path).size() == 41);
    CHECK(read_file(path + ".1").size() == 82);
}

TEST_CASE("an AU v2 contract view traces its returned frame and host frames only when enabled",
          "[auv2][editor-host][au-contract][resize-trace]") {
    EditorEnvironment env;
    reset_contract_recording();
    ScopedManualSnapTimer settle;
    FakeInstance instance(true);
    g_instance = &instance;
    AudioUnit au = fake_audio_unit();
    TraceOverrideReset reset;
    const auto log = make_trace_home() + "/au-resize-trace.log";

    // Off: nothing is written.
    pulp::format::detail::set_au_resize_trace_for_testing(
        pulp::format::detail::AuResizeTraceConfig{false, log});
    @autoreleasepool {
        NSView* view = open_view(au);
        REQUIRE(view != nil);
        [view setFrameSize:NSMakeSize(640, 480)];
    }
    CHECK(read_file(log).empty());

    // On: the frame the factory returns, the host's first frame and the
    // editor's request are each one line.
    pulp::format::detail::set_au_resize_trace_for_testing(
        pulp::format::detail::AuResizeTraceConfig{true, log});
    @autoreleasepool {
        NSView* view = open_view(au);
        REQUIRE(view != nil);
        [view setFrameSize:NSMakeSize(640, 480)];
        REQUIRE(contract_log().context->request_resize({720, 540, 1.0}));
    }
    const auto text = read_file(log);
    CHECK(text.find("contract returned view=") != std::string::npos);
    CHECK(text.find("frame=400x300") != std::string::npos);
    CHECK(text.find("contract host-frame#1 ") != std::string::npos);
    CHECK(text.find("host=640x480") != std::string::npos);
    CHECK(text.find("contract request view=") != std::string::npos);
    CHECK(text.find("720x540") != std::string::npos);
    CHECK(text.find("[pulp-auv2-resize]") != std::string::npos);
    AudioComponentInstanceDispose(au);
    g_instance = nullptr;
}

// ── An AU v2 host opening a Vellum editor ───────────────────────────────────
//
// The same factory, built into a second executable that links Pulp's Vellum
// bridge: a processor whose editor factory is pulp::vellum's, so the session
// drives a pulp::vellum::Editor and the Vellum PluginViewHost it owns. The
// editor attaches into the factory's container at once, so no window is
// needed. Only these cases run in that executable.

#if defined(PULP_TEST_AU_VELLUM)

#include <pulp/vellum/editor.hpp>

#include <vellum/view/input_events.hpp>
#include <vellum/view/plugin_view_host.hpp>
#include <vellum/view/text_editor.hpp>
#include <vellum/view/view.hpp>

namespace {

/// What the Vellum root saw, reset by each case.
struct AuRootLog {
    int opens = 0;
    int closes = 0;
    ::vellum::view::View* root = nullptr;
    ::vellum::view::TextEditor* field = nullptr;
};
AuRootLog g_au_root;

/// An aspect-locked root with one text field.
class AuRootView final : public ::vellum::view::View {
  public:
    explicit AuRootView(pulp::vellum::EditorEnv&) {
        auto field = std::make_unique<::vellum::view::TextEditor>();
        g_au_root.field = field.get();
        add_child(std::move(field));
        g_au_root.root = this;
    }
    ~AuRootView() override {
        g_au_root.root = nullptr;
        g_au_root.field = nullptr;
    }
    pulp::format::ViewSize editor_view_size() const {
        return {.preferred_width = 400,
                .preferred_height = 300,
                .min_width = 200,
                .min_height = 150,
                .max_width = 800,
                .max_height = 600,
                .aspect_ratio = 4.0 / 3.0};
    }
    void editor_opened() {
        ++g_au_root.opens;
    }
    void editor_closing() {
        ++g_au_root.closes;
    }
};

class AuVellumProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Vellum AU";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.au-vellum-editor";
        d.version = "1.0.0";
        return d;
    }
    void define_parameters(pulp::state::StateStore& store) override {
        pulp::state::ParamInfo info;
        info.id = kGain;
        info.name = "Gain";
        info.range = {0.0f, 1.0f, 0.5f};
        store.add_parameter(info);
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    pulp::format::EditorFactory* editor_factory() override {
        return pulp::vellum::editor_factory<AuRootView>();
    }
};

struct VellumInstance {
    pulp::state::StateStore store;
    std::unique_ptr<AuVellumProcessor> processor = std::make_unique<AuVellumProcessor>();
    pulp::runtime::AliveToken alive;
    std::unique_ptr<pulp::format::ContractSessionRegistry> sessions =
        std::make_unique<pulp::format::ContractSessionRegistry>();

    VellumInstance() {
        processor->set_state_store(&store);
        processor->define_parameters(store);
    }
};
VellumInstance* g_vellum_instance = nullptr;

OSStatus vellum_get_property(void*, AudioUnitPropertyID id, AudioUnitScope, AudioUnitElement,
                             void* out, UInt32* io_size) {
    if (id != pulp::format::au::kPulpEditorContextProperty || !out || !io_size ||
        *io_size < sizeof(pulp::format::au::PulpEditorContext) || g_vellum_instance == nullptr)
        return kAudioUnitErr_InvalidProperty;
    auto* ctx = static_cast<pulp::format::au::PulpEditorContext*>(out);
    ctx->processor = g_vellum_instance->processor.get();
    ctx->store = &g_vellum_instance->store;
    ctx->owner_alive = g_vellum_instance->alive.capture();
    ctx->contract_sessions = g_vellum_instance->sessions.get();
    *io_size = sizeof(*ctx);
    return noErr;
}
AudioComponentMethod vellum_lookup(SInt16 selector) {
    if (selector == kAudioUnitGetPropertySelect)
        return reinterpret_cast<AudioComponentMethod>(&vellum_get_property);
    return nullptr;
}
AudioComponentPlugInInterface* vellum_factory(const AudioComponentDescription*) {
    auto* au = new FakeAU;
    au->iface.Open = fake_open;
    au->iface.Close = fake_close;
    au->iface.Lookup = vellum_lookup;
    return &au->iface;
}
AudioUnit vellum_audio_unit() {
    static AudioComponent comp = [] {
        AudioComponentDescription desc{kAudioUnitType_Effect, 'VlVw', 'PlTs', 0, 0};
        return AudioComponentRegister(&desc, CFSTR("Pulp: Vellum view test"), 1, vellum_factory);
    }();
    AudioUnit au = nullptr;
    REQUIRE(comp != nullptr);
    REQUIRE(AudioComponentInstanceNew(comp, &au) == noErr);
    return au;
}

// Clears any host factory a case registers, even when an assertion stops it.
struct AuFactoryReset {
    ~AuFactoryReset() {
        ::vellum::view::PluginViewHost::clear_factory();
    }
};

// Both focus slots are process-global; leave them clear between cases.
struct AuFocusReset {
    AuFocusReset() {
        ::vellum::view::View::focused_input_ = nullptr;
        ::vellum::view::View::active_overlay_ = nullptr;
    }
    ~AuFocusReset() {
        ::vellum::view::View::focused_input_ = nullptr;
        ::vellum::view::View::active_overlay_ = nullptr;
    }
};

// A host whose native view never accepts a parent.
class AuRefusingHost final : public ::vellum::view::PluginViewHost {
  public:
    explicit AuRefusingHost(Size size) : size_(size) {}
    ::vellum::view::NativeViewHandle native_handle() override {
        return this;
    }
    void attach_to_parent(::vellum::view::NativeViewHandle) override {}
    bool is_attached() const noexcept override {
        return false;
    }
    void detach() override {}
    void repaint() override {}
    void set_size(uint32_t width, uint32_t height) override {
        size_ = {width, height};
    }
    Size get_size() const override {
        return size_;
    }

  private:
    Size size_;
};

} // namespace

TEST_CASE("AU v2 opens, sizes and closes a Vellum editor", "[auv2][vellum][editor-host]") {
    EditorEnvironment env;
    AuFocusReset focus;
    g_au_root = {};
    VellumInstance instance;
    g_vellum_instance = &instance;
    AudioUnit au = vellum_audio_unit();

    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        // The editor is attached into the container the factory returns, at
        // the root's declared size.
        CHECK(g_au_root.opens == 1);
        REQUIRE(g_au_root.root != nullptr);
        auto* host = g_au_root.root->plugin_view_host();
        REQUIRE(host != nullptr);
        CHECK(host->is_attached());
        CHECK(view.frame.size.width == 400);
        CHECK(view.frame.size.height == 300);
        auto* session = pulp::format::au::contract_view_session((__bridge void*)view);
        REQUIRE(session != nullptr);
        REQUIRE(session->editor() != nullptr);

        // The host resizes the container; the Vellum host follows.
        [view setFrameSize:NSMakeSize(640, 480)];
        CHECK(session->editor()->size().width == 640);
        CHECK(session->editor()->size().height == 480);
        CHECK(host->get_size().width == 640);
        CHECK(host->get_size().height == 480);
        // A backing-scale change reaches the editor at the same logical size.
        REQUIRE(session->set_scale(2.0));
        CHECK(session->editor()->size().scale == 2.0);
        CHECK(host->get_size().width == 640);

        [view release];
    }
    CHECK(g_au_root.closes == 1);
    CHECK(instance.sessions->size() == 0);
    AudioComponentInstanceDispose(au);
    g_vellum_instance = nullptr;
}

TEST_CASE("AU v2 hands Space from its container to a focused Vellum text field",
          "[auv2][vellum][editor-host][keys]") {
    EditorEnvironment env;
    AuFocusReset focus;
    g_au_root = {};
    VellumInstance instance;
    g_vellum_instance = &instance;
    AudioUnit au = vellum_audio_unit();

    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        REQUIRE(g_au_root.field != nullptr);
        // Nothing focused: the container forwards Space to the host.
        [view keyDown:key_event(NSEventTypeKeyDown, 49, @" ")];
        CHECK(g_au_root.field->get_text().empty());
        g_au_root.field->claim_input_focus();
        [view keyDown:key_event(NSEventTypeKeyDown, 49, @" ")];
        CHECK(g_au_root.field->get_text() == " ");
        // Any other key reaching the container stays with the host.
        [view keyDown:key_event(NSEventTypeKeyDown, 0, @"a")];
        CHECK(g_au_root.field->get_text() == " ");
        [view release];
    }
    AudioComponentInstanceDispose(au);
    g_vellum_instance = nullptr;
}

// A plug-in editor shares the keyboard with its DAW: a bare key
// continues to the host and never reaches the root's global hook, while a
// Command chord reaches the hook exactly once per press.
TEST_CASE("AU v2 leaves bare keys to the host and offers a Command chord to the global hook once",
          "[auv2][vellum][editor-host][keys][global-hook]") {
    EditorEnvironment env;
    AuFocusReset focus;
    g_au_root = {};
    VellumInstance instance;
    g_vellum_instance = &instance;
    AudioUnit au = vellum_audio_unit();
    // Never ordered in: it only gives AppKit a first responder.
    NSWindow* window = make_window();

    @autoreleasepool {
        NSView* view = [open_view(au) retain];
        REQUIRE(view != nil);
        REQUIRE(g_au_root.root != nullptr);
        auto* host = g_au_root.root->plugin_view_host();
        REQUIRE(host != nullptr);
        NSView* editor_view = (__bridge NSView*)host->native_handle();
        REQUIRE(editor_view.superview == view);
        [window.contentView addSubview:view];

        int hook_offers = 0;
        g_au_root.root->on_global_key = [&hook_offers](const ::vellum::view::KeyEvent&) {
            ++hook_offers;
            return false;
        };
        NSEvent* space = key_event(NSEventTypeKeyDown, 49, @" ");
        NSEvent* chord = key_event(NSEventTypeKeyDown, 40, @"k", NSEventModifierFlagCommand);

        // With no text field focused the editor does not take the keyboard.
        CHECK_FALSE([editor_view acceptsFirstResponder]);
        // The window dispatches each press the way AppKit does: the
        // key-equivalent pass over the view tree, then keyDown: to the first
        // responder, the container the DAW gave the keyboard to.
        REQUIRE([window makeFirstResponder:view]);
        SECTION("a bare key is not offered to the hook") {
            [window sendEvent:space];
            CHECK(hook_offers == 0);
        }
        SECTION("a Command chord is offered once") {
            [window sendEvent:chord];
            CHECK(hook_offers == 1);
        }

        g_au_root.root->on_global_key = nullptr;
        [view removeFromSuperview];
        [view release];
    }
    [window close];
    [window release];
    AudioComponentInstanceDispose(au);
    g_vellum_instance = nullptr;
}

TEST_CASE("AU v2 returns no view when the Vellum host cannot be created",
          "[auv2][vellum][editor-host][negative]") {
    EditorEnvironment env;
    AuFactoryReset reset;
    ::vellum::view::PluginViewHost::set_factory(
        [](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&)
            -> std::unique_ptr<::vellum::view::PluginViewHost> { return nullptr; });
    g_au_root = {};
    VellumInstance instance;
    g_vellum_instance = &instance;
    AudioUnit au = vellum_audio_unit();
    @autoreleasepool {
        CHECK(open_view(au) == nil);
    }
    CHECK(g_au_root.opens == 0);
    CHECK(g_au_root.closes == 0);
    AudioComponentInstanceDispose(au);
    g_vellum_instance = nullptr;
}

TEST_CASE("AU v2 returns no view when the Vellum view refuses its container",
          "[auv2][vellum][editor-host][negative]") {
    EditorEnvironment env;
    AuFactoryReset reset;
    ::vellum::view::PluginViewHost::set_factory(
        [](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options& options) {
            return std::unique_ptr<::vellum::view::PluginViewHost>(
                std::make_unique<AuRefusingHost>(options.size));
        });
    g_au_root = {};
    VellumInstance instance;
    g_vellum_instance = &instance;
    AudioUnit au = vellum_audio_unit();
    @autoreleasepool {
        CHECK(open_view(au) == nil);
    }
    CHECK(g_au_root.opens == 0);
    CHECK(g_au_root.closes == 0);
    AudioComponentInstanceDispose(au);
    g_vellum_instance = nullptr;
}

#endif // PULP_TEST_AU_VELLUM
