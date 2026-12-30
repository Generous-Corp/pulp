// test_standalone_contract_editor.mm — the standalone app opening a
// processor's editor through the editor-host contract (headless).
//
// Every run is a screenshot-only launch: the window is never shown and no
// audio device is created (StandaloneConfig::screenshot_path with headless).
// The editor records every contract call and reports a fixed one-pixel PNG as
// its captured frame.

#include <catch2/catch_test_macros.hpp>

#import <AppKit/AppKit.h>

#include "support/recording_contract_editor.hpp"

#include <pulp/format/app_updates.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/detail/standalone_contract_editor.hpp>
#include <pulp/format/detail/standalone_key_driver.hpp>
#include <pulp/format/detail/standalone_test_hooks.hpp>
#include <pulp/format/standalone.hpp>
#include <pulp/format/standalone_panel.hpp>
#include <pulp/state/store.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

using pulp::test_support::contract_config;
using pulp::test_support::contract_log;
using pulp::test_support::EditorEnvironment;
using pulp::test_support::RecordingContractFactory;
using pulp::test_support::reset_contract_recording;

// The contract window's test controls live in detail::StandaloneTestHooks,
// not in the public StandaloneConfig an app fills in.
template <class C>
concept ConfigCarriesWindowTestHooks = requires(C c) {
    c.test_open_plugin_settings_frame;
} || requires(C c) { c.test_update_service; } || requires(C c) { c.test_on_app_menu; };
static_assert(!ConfigCarriesWindowTestHooks<pulp::format::StandaloneConfig>,
              "StandaloneConfig must not carry the contract window's test hooks");

namespace {

constexpr pulp::state::ParamID kGain = 1;

class ContractProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Contract Standalone";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.standalone-contract-editor";
        d.version = "1.0.0";
        d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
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
    void process(pulp::audio::BufferView<float>& out, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        out.clear();
    }
    pulp::format::EditorFactory* editor_factory() override {
        return &factory_;
    }

  private:
    RecordingContractFactory factory_;
};

std::unique_ptr<pulp::format::Processor> create_contract_processor() {
    return std::make_unique<ContractProcessor>();
}

std::string temp_png(const char* name) {
    const auto dir = std::filesystem::temp_directory_path();
    return (dir / (std::string(name) + "-" + std::to_string(::getpid()) + ".png")).string();
}

std::vector<unsigned char> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

pulp::format::StandaloneConfig headless_config(const std::string& png) {
    pulp::format::StandaloneConfig config;
    config.headless = true;
    config.screenshot_path = png;
    config.screenshot_frame_delay = 3;
    config.persist_settings = false;
    config.show_settings_tab = false;
    return config;
}

} // namespace

TEST_CASE("the standalone app hosts a contract editor headless and captures its frame",
          "[standalone][editor-host][standalone-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    const auto png = temp_png("pulp-standalone-contract");
    std::filesystem::remove(png);

    pulp::format::StandaloneApp app(create_contract_processor);
    auto config = headless_config(png);
    // Space is the standalone's transport key; "a" is the editor's.
    config.test_key_sequence = "space,a";
    config.test_key_frame_delay = 2;
    app.set_config(config);
    REQUIRE(app.run_with_editor(false));

    // A screenshot-only launch: no audio device was created.
    REQUIRE(app.audio_skipped_for_capture());

    // The editor ran in the window, was ticked, captured, then detached.
    REQUIRE(contract_log().saw("attach:cocoa_view"));
    REQUIRE(contract_log().idles > 0);
    REQUIRE(contract_log().saw("capture"));
    REQUIRE(contract_log().saw("detach"));
    REQUIRE_FALSE(contract_log().saw("invalidate"));
    REQUIRE(contract_log().live == 0);

    // The captured frame is what the editor produced.
    REQUIRE(read_file(png) ==
            std::vector<unsigned char>(pulp::test_support::recorded_frame_png().begin(),
                                       pulp::test_support::recorded_frame_png().end()));
    std::filesystem::remove(png);

    // Space was offered, forwarded, and reached the transport; "a" was the
    // editor's and stopped there.
    REQUIRE(contract_log().saw("offer:space"));
    REQUIRE(contract_log().saw("offer:char"));
    // The transport starts playing; one Space stopped it.
    REQUIRE_FALSE(app.test_input_host().commanded_playing());
}

TEST_CASE("a headless standalone asks its contract editors to render offscreen",
          "[standalone][editor-host][standalone-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    const auto png = temp_png("pulp-standalone-contract-offscreen");
    std::filesystem::remove(png);

    pulp::format::StandaloneApp app(create_contract_processor);
    app.set_test_hooks({.open_plugin_settings_frame = 1});
    app.set_config(headless_config(png));
    REQUIRE(app.run_with_editor(false));
    std::filesystem::remove(png);

    // The window is never shown, so neither the main editor nor the plug-in's
    // settings editor may build a presentable surface.
    REQUIRE(contract_log().settings_created == 1);
    REQUIRE(contract_log().offscreen_editors == 2);
    REQUIRE(contract_log().presentable_editors == 0);
}

@interface PulpTestEditorInputView : NSView {
  @public
    int presses;
    int releases;
}
@end

@implementation PulpTestEditorInputView
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (void)keyDown:(NSEvent*)event {
    if ([event.characters isEqualToString:@"a"])
        ++presses;
}
- (void)keyUp:(NSEvent*)event {
    if ([event.characters isEqualToString:@"a"])
        ++releases;
}
@end

TEST_CASE("a standalone contract window preserves the editor's initial keyboard focus",
          "[standalone][editor-host][standalone-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    const auto png = temp_png("pulp-standalone-contract-focus");
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.headless = true;
    options.screenshot_path = png;
    options.key_frame_delay = 1;
    options.key_steps = {{pulp::format::detail::SequenceKey::a, 0, "a"}};
    PulpTestEditorInputView* editor_input = nil;
    int presses = 0;
    int releases = 0;
    bool editor_took_focus = false;
    bool host_preserved_focus = false;
    contract_config().on_attach = [&](pulp::format::EditorRole) {
        auto* parent = static_cast<NSView*>(contract_log().parent_handle);
        editor_input =
            [[[PulpTestEditorInputView alloc] initWithFrame:NSMakeRect(0, 0, 100, 24)] autorelease];
        [parent addSubview:editor_input];
        editor_took_focus = [parent.window makeFirstResponder:editor_input];
    };
    options.on_window_ready = [&](void* native) {
        auto* window = static_cast<NSWindow*>(native);
        host_preserved_focus = window.firstResponder == editor_input;
    };
    options.on_headless_dump = [&] {
        presses = editor_input->presses;
        releases = editor_input->releases;
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    std::filesystem::remove(png);
    reset_contract_recording();
    REQUIRE(ran);
    REQUIRE(editor_took_focus);
    REQUIRE(host_preserved_focus);
    REQUIRE(presses == 1);
    REQUIRE(releases == 1);
}

TEST_CASE("a standalone contract editor follows the window's size and scale",
          "[standalone][editor-host][standalone-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    const auto png = temp_png("pulp-standalone-contract-size");
    pulp::format::StandaloneApp app(create_contract_processor);
    app.set_config(headless_config(png));
    REQUIRE(app.run_with_editor(false));
    // The window took the editor's own size and passed its backing scale.
    REQUIRE(contract_log().last_scale >= 1.0);
    // Without a Space the transport keeps playing (the control for the
    // Space test above).
    REQUIRE(app.test_input_host().commanded_playing());
    std::filesystem::remove(png);
}

TEST_CASE("a headless standalone contract editor without frame capture fails closed",
          "[standalone][editor-host][standalone-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().captures_frames = false;
    const auto png = temp_png("pulp-standalone-contract-nocapture");
    std::filesystem::remove(png);

    pulp::format::StandaloneApp app(create_contract_processor);
    app.set_config(headless_config(png));
    REQUIRE_FALSE(app.run_with_editor(false));
    REQUIRE_FALSE(std::filesystem::exists(png));
    // Closed in order even so.
    REQUIRE(contract_log().saw("detach"));
    REQUIRE(contract_log().live == 0);
    reset_contract_recording();
}

// The editor reads its host kind from the processor, and a plug-in host's
// editor shares the keyboard with the DAW. The standalone window must never
// hand its editor a plug-in host kind, even when the caller published no
// runtime context.
TEST_CASE("a standalone contract window marks a processor without a runtime context standalone",
          "[standalone][editor-host][standalone-contract][host-kind]") {
    EditorEnvironment env;
    reset_contract_recording();
    const auto png = temp_png("pulp-standalone-contract-host-kind");
    std::filesystem::remove(png);
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    REQUIRE_FALSE(processor.has_runtime_context());

    pulp::format::detail::StandaloneContractEditorOptions options;
    options.headless = true;
    options.screenshot_path = png;
    options.screenshot_frame_delay = 3;
    REQUIRE(pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options));
    std::filesystem::remove(png);

    CHECK(processor.editor_host_kind() == pulp::format::EditorHostKind::standalone);
    REQUIRE(contract_log().host_kinds.size() == 1);
    CHECK(contract_log().host_kinds.front() == pulp::format::EditorHostKind::standalone);
}

TEST_CASE("a standalone contract window refuses a processor whose context names a plug-in host",
          "[standalone][editor-host][standalone-contract][host-kind]") {
    EditorEnvironment env;
    reset_contract_recording();
    const auto png = temp_png("pulp-standalone-contract-plugin-kind");
    std::filesystem::remove(png);
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::RuntimeContext context;
    context.format = pulp::format::WrapperFormat::clap;
    context.embedding = pulp::format::Embedding::plugin;
    processor.set_runtime_context(context);

    pulp::format::detail::StandaloneContractEditorOptions options;
    options.headless = true;
    options.screenshot_path = png;
    options.screenshot_frame_delay = 3;
    CHECK_FALSE(pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options));
    CHECK_FALSE(std::filesystem::exists(png));
    // Refused before any editor was built, and the context was not rewritten.
    CHECK(contract_log().host_kinds.empty());
    CHECK(processor.editor_host_kind() == pulp::format::EditorHostKind::plugin);
}

// The session itself passes the processor's kind through, so a plug-in
// context still reaches a plug-in editor as one (the control for the two
// cases above).
TEST_CASE("a contract editor session reports a plug-in processor's host kind as plugin",
          "[standalone][editor-host][standalone-contract][host-kind]") {
    EditorEnvironment env;
    reset_contract_recording();
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::RuntimeContext context;
    context.format = pulp::format::WrapperFormat::clap;
    context.embedding = pulp::format::Embedding::plugin;
    processor.set_runtime_context(context);

    auto session = pulp::format::ContractEditorSession::create(processor, store,
                                                               *processor.editor_factory(), {});
    REQUIRE(session);
    REQUIRE(contract_log().host_kinds.size() == 1);
    CHECK(contract_log().host_kinds.front() == pulp::format::EditorHostKind::plugin);
}

#if PULP_ENABLE_AUDIO_PROBES
TEST_CASE("a headless standalone contract editor writes the audio probe and scope dumps",
          "[standalone][editor-host][standalone-contract]") {
    // The null device renders in real time through no platform audio API, so
    // the readouts see the live render path without reaching a speaker.
    struct NullAudioDevice {
        NullAudioDevice() {
            if (const char* value = std::getenv("PULP_AUDIO_DEVICE"))
                previous = value;
            ::setenv("PULP_AUDIO_DEVICE", "null", 1);
        }
        ~NullAudioDevice() {
            if (previous)
                ::setenv("PULP_AUDIO_DEVICE", previous->c_str(), 1);
            else
                ::unsetenv("PULP_AUDIO_DEVICE");
        }
        std::optional<std::string> previous;
    } null_device;
    EditorEnvironment env;
    reset_contract_recording();
    const auto dir = std::filesystem::temp_directory_path() /
                     ("pulp-standalone-contract-dumps-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto probe = dir / "probe.json";
    const auto scope = dir / "scope.json";

    pulp::format::StandaloneApp app(create_contract_processor);
    pulp::format::StandaloneConfig config;
    config.headless = true;
    config.screenshot_frame_delay = 10;
    config.persist_settings = false;
    config.show_settings_tab = false;
    config.audio_probe_json_path = probe.string();
    config.audio_scope_json_path = scope.string();
    app.set_config(config);
    // No screenshot path: the dumps alone are a complete headless run.
    REQUIRE(app.run_with_editor(false));
    REQUIRE_FALSE(app.audio_skipped_for_capture());
    REQUIRE_FALSE(contract_log().saw("capture"));
    REQUIRE(contract_log().saw("detach"));
    REQUIRE(contract_log().live == 0);

    const auto text = [](const std::filesystem::path& path) {
        const auto bytes = read_file(path.string());
        return std::string(bytes.begin(), bytes.end());
    };
    const auto probe_json = text(probe);
    INFO(probe_json);
    REQUIRE(probe_json.find("\"stage\"") != std::string::npos);
    REQUIRE(probe_json.find("\"sample_rate\"") != std::string::npos);
    REQUIRE_FALSE(text(scope).empty());
    std::filesystem::remove_all(dir);
    reset_contract_recording();
}
#endif

TEST_CASE("a standalone contract editor that will not build or attach fails the run",
          "[standalone][editor-host][standalone-contract]") {
    EditorEnvironment env;
    const auto png = temp_png("pulp-standalone-contract-refused");
    {
        reset_contract_recording();
        contract_config().factory_builds_editor = false;
        pulp::format::StandaloneApp app(create_contract_processor);
        app.set_config(headless_config(png));
        REQUIRE_FALSE(app.run_with_editor(false));
    }
    {
        reset_contract_recording();
        contract_config().attach_succeeds = false;
        pulp::format::StandaloneApp app(create_contract_processor);
        app.set_config(headless_config(png));
        REQUIRE_FALSE(app.run_with_editor(false));
        REQUIRE(contract_log().live == 0);
    }
    {
        reset_contract_recording();
        pulp::format::StandaloneApp app(create_contract_processor);
        auto config = headless_config(png);
        config.test_key_sequence = "not-a-key";
        app.set_config(config);
        REQUIRE_FALSE(app.run_with_editor(false));
    }
    reset_contract_recording();
    REQUIRE_FALSE(std::filesystem::exists(png));
}

namespace {

// Runs the standalone contract window headless, hands the native window to
// `on_window`, and calls `on_frame` once from the window's loop.
bool run_window(double screen_width, double screen_height, std::function<void(NSWindow*)> on_window,
                std::function<void(NSWindow*)> on_frame) {
    const auto png = temp_png("pulp-standalone-contract-window");
    pulp::format::StandaloneApp app(create_contract_processor);
    auto config = headless_config(png);
    config.test_screen_visible_width = screen_width;
    config.test_screen_visible_height = screen_height;
    NSWindow* window = nil;
    bool framed = false;
    config.test_on_editor_window = [&](void* native) {
        window = (NSWindow*)native;
        if (on_window)
            on_window(window);
    };
    config.test_on_editor_frame = [&] {
        if (!framed && window != nil && on_frame) {
            framed = true;
            on_frame(window);
        }
    };
    app.set_config(config);
    const bool ok = app.run_with_editor(false);
    std::filesystem::remove(png);
    return ok;
}

NSSize content_after_drag(NSWindow* window, double frame_width, double frame_height) {
    const NSSize frame = [window.delegate windowWillResize:window
                                                    toSize:NSMakeSize(frame_width, frame_height)];
    return [window contentRectForFrameRect:NSMakeRect(0, 0, frame.width, frame.height)].size;
}

} // namespace

TEST_CASE("a standalone contract window holds the editor's aspect and limits while it is dragged",
          "[standalone][editor-host][standalone-contract][resize-hints]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().identity_adjust = true; // the window alone enforces the hints
    bool ran = false;
    REQUIRE(run_window(0, 0, nullptr, [&](NSWindow* window) {
        ran = true;
        for (const NSSize drag :
             {NSMakeSize(1000, 400), NSMakeSize(500, 900), NSMakeSize(640, 520)}) {
            const NSSize content = content_after_drag(window, drag.width, drag.height);
            // 4:3 to within a pixel, inside 200x150 .. 800x600.
            REQUIRE(std::abs(content.width - content.height * 4.0 / 3.0) <= 1.0);
            REQUIRE(content.width >= 200);
            REQUIRE(content.width <= 800);
            REQUIRE(content.height <= 600);
        }
        // A programmatic resize (no drag, so no delegate call) is held to the
        // same aspect once its sizes settle.
        [window setContentSize:NSMakeSize(1000, 400)];
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.4]];
        const NSSize set = window.contentView.frame.size;
        REQUIRE(std::abs(set.width - set.height * 4.0 / 3.0) <= 1.0);
        REQUIRE(set.width <= 800);
        const NSSize big = content_after_drag(window, 3000, 3000);
        REQUIRE(big.width == 800);
        REQUIRE(big.height == 600);
    }));
    REQUIRE(ran);
}

TEST_CASE("a standalone contract window follows a one-edge drag at the editor's aspect",
          "[standalone][editor-host][standalone-contract][resize-hints]") {
    // Dragging one edge of a window with a locked aspect moves that edge, and
    // the other dimension follows it, as AppKit does for a window with a
    // content aspect ratio. Fitting the drag inside the aspect instead would
    // keep the unchanged dimension and pull the dragged edge back, so a
    // window could only be resized from a corner.
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().identity_adjust = true;
    bool ran = false;
    REQUIRE(run_window(0, 0, nullptr, [&](NSWindow* window) {
        ran = true;
        const NSSize start = window.contentView.frame.size;
        const NSSize frame = window.frame.size;
        const auto aspect_held = [](NSSize s) {
            return std::abs(s.width - s.height * 4.0 / 3.0) <= 1.0;
        };
        REQUIRE(aspect_held(start));
        // Control: the start leaves room to grow and shrink on either axis.
        REQUIRE(start.width + 100 <= 800);
        REQUIRE(start.width - 100 >= 200);

        const NSSize wider = content_after_drag(window, frame.width + 100, frame.height);
        INFO("right edge +100: " << wider.width << "x" << wider.height);
        CHECK(aspect_held(wider));
        CHECK(std::abs(wider.width - (start.width + 100)) <= 1.0);

        const NSSize taller = content_after_drag(window, frame.width, frame.height + 75);
        INFO("bottom edge +75: " << taller.width << "x" << taller.height);
        CHECK(aspect_held(taller));
        CHECK(std::abs(taller.height - (start.height + 75)) <= 1.0);

        const NSSize narrower = content_after_drag(window, frame.width - 100, frame.height);
        INFO("right edge -100: " << narrower.width << "x" << narrower.height);
        CHECK(aspect_held(narrower));
        CHECK(std::abs(narrower.width - (start.width - 100)) <= 1.0);

        // A one-edge drag past the limits stops at them, still at the aspect.
        const NSSize widest = content_after_drag(window, frame.width + 2000, frame.height);
        CHECK(widest.width == 800);
        CHECK(widest.height == 600);
    }));
    REQUIRE(ran);
}

TEST_CASE(
    "a standalone contract window leaves an editor with default hints at the size it asked for",
    "[standalone][editor-host][standalone-contract][resize-hints]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().identity_adjust = true;
    contract_config().default_hints = true;
    bool ran = false;
    REQUIRE(run_window(0, 0, nullptr, [&](NSWindow* window) {
        ran = true;
        REQUIRE_FALSE((window.styleMask & NSWindowStyleMaskResizable) != 0);
        // Control for the test above: a fixed-size editor is not snapped.
        const NSSize content = content_after_drag(window, 1000, 400);
        REQUIRE(content.width == 1000);
    }));
    REQUIRE(ran);
}

TEST_CASE("a standalone contract window opens inside a small screen at the editor's aspect",
          "[standalone][editor-host][standalone-contract][resize-hints]") {
    EditorEnvironment env;
    reset_contract_recording();
    NSSize opened{};
    REQUIRE(run_window(300, 250, nullptr, [&](NSWindow* window) {
        opened = window.contentView.frame.size;
        REQUIRE(window.frame.size.width <= 300);
        REQUIRE(window.frame.size.height <= 250);
    }));
    REQUIRE(opened.width < 400);
    REQUIRE(opened.width >= 200);
    REQUIRE(std::abs(opened.width - opened.height * 4.0 / 3.0) <= 1.0);

    // Control: with no injected screen the editor opens at its own size.
    reset_contract_recording();
    NSSize full{};
    REQUIRE(
        run_window(0, 0, nullptr, [&](NSWindow* window) { full = window.contentView.frame.size; }));
    REQUIRE(full.width == 400);
    REQUIRE(full.height == 300);
}

TEST_CASE("standalone acknowledges editor requests and rejects refused sizes",
          "[standalone][editor-host][resize-ack]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().default_hints = true;
    pulp::test_support::ScopedManualSnapTimer settle;
    bool ran = false;
    REQUIRE(run_window(0, 0, nullptr, [&](NSWindow* window) {
        ran = true;
        REQUIRE(contract_log().context->request_resize({640, 480, 1.0}));
        REQUIRE(contract_log().saw("set_size:640x480"));
        REQUIRE(window.contentView.frame.size.width == 640);
        REQUIRE(window.contentView.frame.size.height == 480);
        REQUIRE_FALSE(settle.armed());
        // RecordingContractEditor refuses sizes below 200x150.
        REQUIRE_FALSE(contract_log().context->request_resize({100, 100, 1.0}));
        REQUIRE(window.contentView.frame.size.width == 640);
        REQUIRE(window.contentView.frame.size.height == 480);
    }));
    REQUIRE(ran);
}

TEST_CASE("standalone editor requests supersede a pending host correction",
          "[standalone][editor-host][resize-ack]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().identity_adjust = true;
    pulp::test_support::ScopedManualSnapTimer settle;
    bool ran = false;
    REQUIRE(run_window(0, 0, nullptr, [&](NSWindow* window) {
        ran = true;
        [window setContentSize:NSMakeSize(900, 500)];
        REQUIRE(settle.armed());
        REQUIRE(contract_log().context->request_resize({640, 480, 1.0}));
        REQUIRE_FALSE(settle.armed());
        settle.fire();
        REQUIRE(window.contentView.frame.size.width == 640);
        REQUIRE(window.contentView.frame.size.height == 480);
        REQUIRE(contract_log().saw("set_size:640x480"));
    }));
    REQUIRE(ran);
}

TEST_CASE("an editor's open_settings host action reaches the registered settings opener",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    reset_contract_recording();
    const auto png = temp_png("pulp-standalone-settings-action");
    std::filesystem::remove(png);

    pulp::format::StandaloneApp app(create_contract_processor);
    int opened = 0;
    pulp::format::StandaloneApp* seen_app = nullptr;
    app.set_settings_window_opener([&](pulp::format::StandaloneApp& a) {
        ++opened;
        seen_app = &a;
        return true;
    });

    auto config = headless_config(png);
    bool requested = false;
    bool accepted = false;
    config.test_on_editor_frame = [&] {
        if (requested || contract_log().context == nullptr)
            return;
        requested = true;
        pulp::format::HostActionRequest request;
        request.action = pulp::format::HostAction::open_settings;
        accepted = contract_log().context->host_action(request);
    };
    app.set_config(config);
    REQUIRE(app.run_with_editor(false));

    REQUIRE(requested);
    REQUIRE(accepted);
    REQUIRE(opened == 1);
    REQUIRE(seen_app == &app);
    std::filesystem::remove(png);
}

TEST_CASE("open_settings_window uses the registered opener and reports its result",
          "[standalone][settings]") {
    pulp::format::StandaloneApp app(create_contract_processor);
    bool answer = false;
    int calls = 0;
    app.set_settings_window_opener([&](pulp::format::StandaloneApp&) {
        ++calls;
        return answer;
    });
    REQUIRE_FALSE(app.open_settings_window());
    answer = true;
    REQUIRE(app.open_settings_window());
    REQUIRE(calls == 2);
}

namespace pulp::format::detail {
void restore_standalone_settings_focus(NSApplication* application, NSInteger window_number);
}

@interface PulpSettingsFocusTestWindow : NSObject
@property(nonatomic, getter=isVisible) BOOL visible;
@property(nonatomic) NSInteger receivedFocus;
@end

@implementation PulpSettingsFocusTestWindow
- (void)makeKeyWindow {
    ++self.receivedFocus;
}
@end

@interface PulpSettingsFocusTestApplication : NSObject
@property(nonatomic, getter=isActive) BOOL active;
@property(nonatomic, assign) id keyWindow;
@property(nonatomic, assign) PulpSettingsFocusTestWindow* previousWindow;
@end

@implementation PulpSettingsFocusTestApplication
- (id)windowWithWindowNumber:(NSInteger)windowNumber {
    return windowNumber == 42 ? self.previousWindow : nil;
}
@end

TEST_CASE("closing native Audio/MIDI settings restores focus when the app has no key window",
          "[standalone][settings]") {
    using pulp::format::detail::restore_standalone_settings_focus;
    @autoreleasepool {
        auto* application = [[[PulpSettingsFocusTestApplication alloc] init] autorelease];
        auto* editor = [[[PulpSettingsFocusTestWindow alloc] init] autorelease];
        application.previousWindow = editor;
        editor.visible = YES;
        SECTION("the visible editor regains focus") {
            application.active = YES;
            restore_standalone_settings_focus((NSApplication*)application, 42);
            CHECK(editor.receivedFocus == 1);
        }
        SECTION("another key window keeps focus") {
            application.active = YES;
            application.keyWindow = editor;
            restore_standalone_settings_focus((NSApplication*)application, 42);
            CHECK(editor.receivedFocus == 0);
        }
        SECTION("an inactive app leaves the desktop focus alone") {
            restore_standalone_settings_focus((NSApplication*)application, 42);
            CHECK(editor.receivedFocus == 0);
        }
        SECTION("a hidden or closed editor does not take focus") {
            application.active = YES;
            editor.visible = NO;
            restore_standalone_settings_focus((NSApplication*)application, 42);
            restore_standalone_settings_focus((NSApplication*)application, 43);
            CHECK(editor.receivedFocus == 0);
        }
    }
}

TEST_CASE("Command-W closes the native Audio/MIDI settings and nothing else does",
          "[standalone][settings]") {
    [NSApplication sharedApplication];
    @autoreleasepool {
        pulp::format::StandaloneApp app(create_contract_processor);
        REQUIRE(app.open_settings_window());

        NSWindow* settings = nil;
        for (NSWindow* window in NSApp.windows) {
            if ([window.title isEqualToString:@"Audio/MIDI Settings"] && window.delegate != nil) {
                settings = window;
                break;
            }
        }
        REQUIRE(settings != nil);

        __block int closes = 0;
        id observer =
            [NSNotificationCenter.defaultCenter addObserverForName:NSWindowWillCloseNotification
                                                            object:settings
                                                             queue:nil
                                                        usingBlock:^(NSNotification*) {
                                                          ++closes;
                                                        }];
        const auto press = [&](NSString* key, NSEventModifierFlags flags, BOOL repeat) {
            NSEvent* event = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                              location:NSZeroPoint
                                         modifierFlags:flags
                                             timestamp:0
                                          windowNumber:settings.windowNumber
                                               context:nil
                                            characters:key
                           charactersIgnoringModifiers:key
                                             isARepeat:repeat
                                               keyCode:13];
            return [settings performKeyEquivalent:event];
        };

        CHECK_FALSE(press(@"w", 0, NO));
        CHECK_FALSE(press(@"W", NSEventModifierFlagCommand | NSEventModifierFlagShift, NO));
        CHECK_FALSE(press(@"w", NSEventModifierFlagCommand | NSEventModifierFlagOption, NO));

        // A held Command-W must not close the window a second time.
        CHECK_FALSE(press(@"w", NSEventModifierFlagCommand, YES));
        CHECK(closes == 0);

        // Caps Lock changes the letter's case, not the shortcut.
        SECTION("plain") {
            CHECK(press(@"w", NSEventModifierFlagCommand, NO));
        }
        SECTION("with Caps Lock on") {
            CHECK(press(@"W", NSEventModifierFlagCommand | NSEventModifierFlagCapsLock, NO));
        }
        CHECK(closes == 1);
        [NSNotificationCenter.defaultCenter removeObserver:observer];
    }
}

TEST_CASE("native Audio/MIDI settings align values and inset the footer",
          "[standalone][settings]") {
    [NSApplication sharedApplication];
    pulp::format::StandaloneApp app(create_contract_processor);
    REQUIRE(app.open_settings_window());

    NSWindow* settings = nil;
    for (NSWindow* window in NSApp.windows) {
        if ([window.title isEqualToString:@"Audio/MIDI Settings"]) {
            settings = window;
            break;
        }
    }
    REQUIRE(settings != nil);
    NSView* content = settings.contentView;
    [content layoutSubtreeIfNeeded];
    NSStackView* column = (NSStackView*)(
        [content isKindOfClass:NSStackView.class] ? content : content.subviews.firstObject);
    REQUIRE([column isKindOfClass:NSStackView.class]);
    NSArray<NSView*>* rows = column.arrangedSubviews;
    REQUIRE(rows.count == 7);
    NSStackView* output = (NSStackView*)rows[0];
    NSStackView* latency = (NSStackView*)rows[5];
    NSStackView* buttons = (NSStackView*)rows[6];
    // Auto Layout lines up alignment rectangles, which are what the user sees. A
    // control's frame can reach past its alignment rectangle by a margin that
    // differs between control classes and macOS appearances (on macOS 15 a push
    // button's is wider than a pop-up's), so frame edges do not compare.
    auto aligned_in_content = [content](NSView* view) {
        return [content convertRect:[view alignmentRectForFrame:view.frame]
                           fromView:view.superview];
    };
    auto frame_in_content = [content](NSView* view) {
        return [content convertRect:view.frame fromView:view.superview];
    };

    NSView* selector_view = output.arrangedSubviews.lastObject;
    NSView* apply_view = buttons.arrangedSubviews.lastObject;
    const NSRect selector = aligned_in_content(selector_view);
    const NSRect readout = aligned_in_content(latency.arrangedSubviews.lastObject);
    const NSRect apply = aligned_in_content(apply_view);
    INFO("right edges: window=" << NSMaxX(content.bounds) << " output=" << NSMaxX(selector)
                                << " footer=" << NSMaxX(aligned_in_content(buttons))
                                << " apply=" << NSMaxX(apply));
    INFO("right frame edges: output=" << NSMaxX(frame_in_content(selector_view))
                                      << " apply=" << NSMaxX(frame_in_content(apply_view)));
    CHECK(std::abs(NSMinX(readout) - NSMinX(selector)) < 1.0);
    CHECK(std::abs(NSMaxX(apply) - NSMaxX(selector)) < 1.0);
    CHECK(NSMaxX(content.bounds) - NSMaxX(apply) >= 19.0);
}

namespace {

struct ShortcutPanelRecord {
    int toggles = 0;
    void* window_while_running = nullptr;
    bool window_cleared = false;
};
ShortcutPanelRecord shortcut_record;

class ShortcutPanel final : public pulp::format::StandalonePanel {
  public:
    std::string menu_title() const override {
        return "Shortcut Panel";
    }
    char shortcut() const override {
        return 'k';
    }
    bool toggle() override {
        ++shortcut_record.toggles;
        return true;
    }
    bool is_visible() const override {
        return false;
    }
    void set_primary_window(void* native_window) override {
        if (native_window != nullptr)
            shortcut_record.window_while_running = native_window;
        else if (shortcut_record.window_while_running != nullptr)
            shortcut_record.window_cleared = true;
    }
    void drain_midi_into(pulp::midi::MidiBuffer&, int) noexcept override {}
    void shutdown() noexcept override {}
};

std::unique_ptr<pulp::format::StandalonePanel>
make_shortcut_panel(const pulp::format::StandalonePanelContext&) {
    return std::make_unique<ShortcutPanel>();
}

} // namespace

TEST_CASE("a standalone panel toggles on its Command shortcut from the editor window",
          "[standalone][editor-host][standalone-contract][standalone-panel]") {
    EditorEnvironment env;
    reset_contract_recording();
    pulp::format::detail::reset_standalone_panel_factories_for_testing();
    REQUIRE(pulp::format::detail::install_standalone_panel_factory(&make_shortcut_panel));
    shortcut_record = {};
    const auto png = temp_png("pulp-standalone-contract-panel");
    std::filesystem::remove(png);

    pulp::format::StandaloneApp app(create_contract_processor);
    auto config = headless_config(png);
    // Cmd+K toggles the panel twice; Shift+Cmd+K and a bare "k" do not, and
    // the bare "k" is the editor's.
    config.test_key_sequence = "cmd+k,cmd+shift+k,k,cmd+k";
    config.test_key_frame_delay = 2;
    app.set_config(config);
    const bool ran = app.run_with_editor(false);
    pulp::format::detail::reset_standalone_panel_factories_for_testing();
    std::filesystem::remove(png);
    REQUIRE(ran);

    CHECK(shortcut_record.toggles == 2);
    CHECK(contract_log().saw("offer:char"));
    // The panel was handed the editor window, and let go of it at close.
    CHECK(shortcut_record.window_while_running != nullptr);
    CHECK(shortcut_record.window_cleared);
}

TEST_CASE("a standalone contract window opens the plug-in's settings editor in its own window",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    const auto png = temp_png("pulp-standalone-plugin-settings");
    std::filesystem::remove(png);

    pulp::format::StandaloneApp app(create_contract_processor);
    auto config = headless_config(png);
    app.set_test_hooks({.open_plugin_settings_frame = 1});
    int max_live = 0;
    config.test_on_editor_frame = [&] { max_live = std::max(max_live, contract_log().live); };
    app.set_config(config);
    REQUIRE(app.run_with_editor(false));

    // A settings-role editor was built, attached beside the main editor and
    // ticked with it, then both detached in order before the run ended.
    REQUIRE(contract_log().settings_created == 1);
    REQUIRE(max_live == 2);
    int attaches = 0;
    int detaches = 0;
    for (const auto& call : contract_log().calls) {
        attaches += call == "attach:cocoa_view";
        detaches += call == "detach";
    }
    REQUIRE(attaches == 2);
    REQUIRE(detaches == 2);
    REQUIRE(contract_log().editor_idles > 0);
    REQUIRE(contract_log().settings_idles > 0);
    REQUIRE((contract_log().detached_roles ==
             std::vector<pulp::format::EditorRole>{pulp::format::EditorRole::settings,
                                                   pulp::format::EditorRole::editor}));
    REQUIRE_FALSE(contract_log().saw("invalidate"));
    REQUIRE(contract_log().live == 0);
    std::filesystem::remove(png);
}

TEST_CASE("a standalone settings editor opens inside the screen and reaches the host's settings",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    contract_config().initial_size = {800, 600, 1.0};
    const auto png = temp_png("pulp-standalone-plugin-settings-fit");
    std::filesystem::remove(png);

    pulp::format::StandaloneApp app(create_contract_processor);
    int opened = 0;
    app.set_settings_window_opener([&](pulp::format::StandaloneApp&) {
        ++opened;
        return true;
    });
    auto config = headless_config(png);
    // Room for a 400x300 content area once the title bar is taken off.
    config.test_screen_visible_width = 400;
    config.test_screen_visible_height = 300 + 60;
    app.set_test_hooks({.open_plugin_settings_frame = 1});
    bool requested = false;
    bool accepted = false;
    NSSize settings_content = NSZeroSize;
    NSSize settings_min = NSZeroSize;
    config.test_on_editor_frame = [&] {
        if (requested || contract_log().settings_created != 1 || contract_log().context == nullptr)
            return;
        requested = true;
        // The newest context is the settings editor's.
        pulp::format::HostActionRequest request;
        request.action = pulp::format::HostAction::open_settings;
        accepted = contract_log().context->host_action(request);
        for (NSWindow* window in [NSApp windows]) {
            if ([window.title hasSuffix:@" Settings"]) {
                settings_content = [window contentRectForFrameRect:window.frame].size;
                settings_min = window.contentMinSize;
            }
        }
    };
    app.set_config(config);
    REQUIRE(app.run_with_editor(false));
    std::filesystem::remove(png);

    REQUIRE(requested);
    REQUIRE(accepted);
    REQUIRE(opened == 1);
    // Shrunk from 800x600 to fit, keeping 4:3 and the 200x150 minimum.
    REQUIRE(settings_content.width <= 400.0);
    REQUIRE(settings_content.height <= 300.0 + 60.0);
    REQUIRE(settings_content.width < 800.0);
    REQUIRE(std::abs(settings_content.width * 3.0 - settings_content.height * 4.0) <= 4.0);
    REQUIRE(settings_min.width == 200.0);
    REQUIRE(settings_min.height == 150.0);
}

TEST_CASE("standalone settings menu dispatches its shortcut and is disarmed during detach",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSMenu* previous = [[NSApp mainMenu] retain];
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.title = "Contract Standalone";
    NSWindow* window = nil;
    NSMenuItem* item = nil;
    bool shortcut = false;
    bool shortcut_dispatched = false;
    bool invoked = false;
    int detach_dispatches = 0;
    int creation_dispatches = 0;
    int settings_after_detach = -1;
    bool enabled_during_detach = false;
    // A regular-policy process can already hold AppKit's default main menu,
    // which the production path keeps; install over it so the item, its
    // action binding and its shortcut are the standalone's own.
    options.test_replace_main_menu = true;
    options.on_window_ready = [&](void* native) { window = (NSWindow*)native; };
    contract_config().on_create = [&](pulp::format::EditorRole role) {
        if (role == pulp::format::EditorRole::settings && creation_dispatches++ == 0)
            [NSApp sendAction:item.action to:item.target from:item];
    };
    contract_config().on_detach = [&](pulp::format::EditorRole) {
        if (item != nil) {
            enabled_during_detach |= [(id<NSMenuItemValidation>)item.target validateMenuItem:item];
            [NSApp sendAction:item.action to:item.target from:item];
            ++detach_dispatches;
            settings_after_detach = contract_log().settings_created;
        }
    };
    options.on_idle = [&] {
        if (invoked)
            return;
        invoked = true;
        NSMenu* menu = [NSApp mainMenu].itemArray.firstObject.submenu;
        for (NSMenuItem* candidate in menu.itemArray) {
            if (candidate.action == NSSelectorFromString(@"openPluginSettings:"))
                item = candidate;
        }
        if (item != nil) {
            shortcut = [item.keyEquivalent isEqualToString:@","] &&
                       item.keyEquivalentModifierMask ==
                           (NSEventModifierFlagCommand | NSEventModifierFlagOption);
            NSEvent* key = [NSEvent
                           keyEventWithType:NSEventTypeKeyDown
                                   location:NSZeroPoint
                              modifierFlags:NSEventModifierFlagCommand | NSEventModifierFlagOption
                                  timestamp:0
                               windowNumber:window.windowNumber
                                    context:nil
                                 characters:@","
                charactersIgnoringModifiers:@","
                                  isARepeat:NO
                                    keyCode:43];
            shortcut_dispatched = [menu performKeyEquivalent:key];
        }
        [window performClose:nil];
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    contract_config().on_detach = {};
    contract_config().on_create = {};
    [NSApp setMainMenu:previous];
    REQUIRE(ran);
    REQUIRE(invoked);
    REQUIRE(item != nil);
    REQUIRE(shortcut);
    REQUIRE(shortcut_dispatched);
    REQUIRE(contract_log().settings_created == 1);
    REQUIRE(creation_dispatches == 1);
    REQUIRE(detach_dispatches == 2);
    REQUIRE_FALSE(enabled_during_detach);
    REQUIRE(settings_after_detach == 1);

    // The same menu is installed for audio settings, but must omit the
    // plug-in settings action when the factory does not offer that role.
    reset_contract_recording();
    bool unwanted_item = false;
    bool audio_item = false;
    options.on_open_settings = [] { return true; };
    options.on_idle = [&] {
        NSMenu* menu = [NSApp mainMenu].itemArray.firstObject.submenu;
        for (NSMenuItem* candidate in menu.itemArray) {
            unwanted_item |= candidate.action == NSSelectorFromString(@"openPluginSettings:");
            audio_item |= candidate.action == NSSelectorFromString(@"openSettings:");
        }
        [window performClose:nil];
    };
    const bool ran_without_settings = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    [NSApp setMainMenu:previous];
    REQUIRE(ran_without_settings);
    // The standalone's own menu was read: it carries the audio settings item.
    REQUIRE(audio_item);
    REQUIRE_FALSE(unwanted_item);

    // An application-owned menu is kept, including one whose only app menu
    // is still empty because it is filled lazily, while the factory offers
    // the settings role.
    contract_config().factory_supports_settings = true;
    NSMenu* supplied = [[NSMenu alloc] init];
    NSMenuItem* lazy = [supplied addItemWithTitle:@"Existing" action:nil keyEquivalent:@""];
    lazy.submenu = [[[NSMenu alloc] initWithTitle:@"Existing"] autorelease];
    bool kept_supplied_menu = false;
    options.test_replace_main_menu = false;
    options.on_window_ready = [&](void* native) {
        window = (NSWindow*)native;
        [NSApp setMainMenu:supplied];
    };
    options.on_idle = [&] {
        kept_supplied_menu = [NSApp mainMenu] == supplied;
        [window performClose:nil];
    };
    const bool ran_with_supplied_menu = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    [NSApp setMainMenu:previous];
    [supplied release];
    [previous release];
    REQUIRE(ran_with_supplied_menu);
    REQUIRE(kept_supplied_menu);
}

namespace {

// The call the second (settings) editor received right after its attach.
std::string call_after_settings_attach() {
    const auto& calls = contract_log().calls;
    int attaches = 0;
    for (std::size_t i = 0; i + 1 < calls.size(); ++i) {
        if (calls[i] == "attach:cocoa_view" && ++attaches == 2)
            return calls[i + 1];
    }
    return {};
}

} // namespace

TEST_CASE("standalone settings do not reopen once the main window closes",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSMenu* previous = [[NSApp mainMenu] retain];
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.title = "Contract Standalone";
    options.test_replace_main_menu = true;
    options.test_open_plugin_settings_frame = 1;
    NSWindow* window = nil;
    NSMenuItem* item = nil;
    int detach_dispatches = 0;
    bool closed_both = false;
    int frames = 0;
    options.on_window_ready = [&](void* native) { window = (NSWindow*)native; };
    contract_config().on_detach = [&](pulp::format::EditorRole role) {
        if (role == pulp::format::EditorRole::settings && item != nil) {
            [NSApp sendAction:item.action to:item.target from:item];
            ++detach_dispatches;
        }
    };
    options.on_idle = [&] {
        // Bounded: a run where settings never open still ends and fails below.
        if (++frames > 20) {
            [window performClose:nil];
            return;
        }
        if (closed_both || contract_log().settings_created != 1)
            return;
        NSMenu* menu = [NSApp mainMenu].itemArray.firstObject.submenu;
        for (NSMenuItem* candidate in menu.itemArray) {
            if (candidate.action == NSSelectorFromString(@"openPluginSettings:"))
                item = candidate;
        }
        // Both windows close in the same iteration; the settings editor asks
        // to reopen from its detach.
        for (NSWindow* candidate in [NSApp windows]) {
            if ([candidate.title hasSuffix:@" Settings"])
                [candidate performClose:nil];
        }
        [window performClose:nil];
        closed_both = true;
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    contract_config().on_detach = {};
    [NSApp setMainMenu:previous];
    [previous release];
    REQUIRE(ran);
    REQUIRE(closed_both);
    REQUIRE(item != nil);
    REQUIRE(detach_dispatches == 1);
    REQUIRE(contract_log().settings_created == 1);
    REQUIRE(contract_log().live == 0);
}

TEST_CASE("a settings reopen queued by a detach that also closes the main window is dropped",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSMenu* previous = [[NSApp mainMenu] retain];
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.title = "Contract Standalone";
    options.test_replace_main_menu = true;
    options.test_open_plugin_settings_frame = 1;
    NSWindow* window = nil;
    NSMenuItem* item = nil;
    bool armed = false;
    bool queued = false;
    int frames = 0;
    options.on_window_ready = [&](void* native) { window = (NSWindow*)native; };
    contract_config().on_detach = [&](pulp::format::EditorRole role) {
        if (role != pulp::format::EditorRole::settings || !armed)
            return;
        armed = false;
        // Ask to reopen while the main window is still open, then close it
        // before returning.
        queued = [NSApp sendAction:item.action to:item.target from:item];
        [window performClose:nil];
    };
    options.on_idle = [&] {
        if (++frames > 20) {
            [window performClose:nil];
            return;
        }
        if (item != nil || contract_log().settings_created != 1)
            return;
        NSMenu* menu = [NSApp mainMenu].itemArray.firstObject.submenu;
        for (NSMenuItem* candidate in menu.itemArray) {
            if (candidate.action == NSSelectorFromString(@"openPluginSettings:"))
                item = candidate;
        }
        if (item == nil)
            return;
        armed = true;
        for (NSWindow* candidate in [NSApp windows]) {
            if ([candidate.title hasSuffix:@" Settings"])
                [candidate performClose:nil];
        }
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    contract_config().on_detach = {};
    [NSApp setMainMenu:previous];
    [previous release];
    REQUIRE(ran);
    REQUIRE(item != nil);
    REQUIRE(queued);
    REQUIRE(contract_log().settings_created == 1);
    REQUIRE(contract_log().live == 0);
}

TEST_CASE("standalone settings are not attached when opening them closes the main window",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSMenu* previous = [[NSApp mainMenu] retain];
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.title = "Contract Standalone";
    options.test_open_plugin_settings_frame = 1;
    NSWindow* window = nil;
    int frames = 0;
    options.on_window_ready = [&](void* native) { window = (NSWindow*)native; };
    const auto run = [&] {
        options.on_idle = [&] {
            if (++frames > 20)
                [window performClose:nil];
        };
        frames = 0;
        const bool ran = pulp::format::detail::run_standalone_contract_editor(
            processor, store, *processor.editor_factory(), options);
        int attaches = 0;
        for (const auto& call : contract_log().calls)
            attaches += call == "attach:cocoa_view";
        REQUIRE(ran);
        REQUIRE(contract_log().settings_created == 1);
        REQUIRE(attaches == 1);
        REQUIRE(contract_log().settings_idles == 0);
        REQUIRE(contract_log().live == 0);
    };
    // Quit from inside the settings factory.
    contract_config().on_create = [&](pulp::format::EditorRole role) {
        if (role == pulp::format::EditorRole::settings)
            [window performClose:nil];
    };
    run();
    // Quit from inside the screen-fit resize of an oversized settings editor.
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    contract_config().initial_size = {800, 600, 1.0};
    options.screen_visible_width = 400;
    options.screen_visible_height = 300 + 60;
    bool quit_in_resize = false;
    contract_config().on_set_size = [&](pulp::format::EditorRole role) {
        if (role == pulp::format::EditorRole::settings) {
            quit_in_resize = true;
            [window performClose:nil];
        }
    };
    run();
    REQUIRE(quit_in_resize);
    contract_config().on_create = {};
    contract_config().on_set_size = {};
    [NSApp setMainMenu:previous];
    [previous release];
}

TEST_CASE("standalone settings are not shown when the main window closes while they open",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSMenu* previous = [[NSApp mainMenu] retain];
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.title = "Contract Standalone";
    options.test_open_plugin_settings_frame = 1;
    NSWindow* window = nil;
    int frames = 0;
    bool settings_shown = false;
    options.on_window_ready = [&](void* native) { window = (NSWindow*)native; };
    // Quit from inside the settings editor's attach.
    contract_config().on_attach = [&](pulp::format::EditorRole role) {
        if (role == pulp::format::EditorRole::settings)
            [window performClose:nil];
    };
    options.on_idle = [&] {
        for (NSWindow* candidate in [NSApp windows]) {
            if ([candidate.title hasSuffix:@" Settings"] && candidate.visible)
                settings_shown = true;
        }
        if (++frames > 20)
            [window performClose:nil];
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    contract_config().on_attach = {};
    [NSApp setMainMenu:previous];
    [previous release];
    REQUIRE(ran);
    REQUIRE(contract_log().settings_created == 1);
    REQUIRE_FALSE(settings_shown);
    // Nothing but teardown reaches the settings editor after that attach.
    REQUIRE(call_after_settings_attach() == "detach");
    REQUIRE(contract_log().settings_idles == 0);
    int shown = 0;
    for (const auto& call : contract_log().calls)
        shown += call == "visible:on";
    REQUIRE(shown == 1);
    REQUIRE(contract_log().live == 0);
}

TEST_CASE("standalone settings get no idle after the main editor closes the main window",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSMenu* previous = [[NSApp mainMenu] retain];
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.title = "Contract Standalone";
    options.test_open_plugin_settings_frame = 1;
    int host_settings_opened = 0;
    options.on_open_settings = [&] {
        ++host_settings_opened;
        return true;
    };
    NSWindow* window = nil;
    int frames = 0;
    bool main_close_sent = false;
    bool main_close_accepted = false;
    options.on_window_ready = [&](void* native) { window = (NSWindow*)native; };
    contract_config().on_idle = [&](pulp::format::EditorRole role,
                                    pulp::format::EditorContext& context) {
        pulp::format::HostActionRequest request;
        if (role == pulp::format::EditorRole::editor && !main_close_sent &&
            contract_log().settings_created == 1) {
            main_close_sent = true;
            request.action = pulp::format::HostAction::close_editor;
            main_close_accepted = context.host_action(request);
        } else if (role == pulp::format::EditorRole::settings && main_close_sent) {
            request.action = pulp::format::HostAction::open_settings;
            context.host_action(request);
        }
    };
    options.on_idle = [&] {
        if (++frames > 20)
            [window performClose:nil];
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    contract_config().on_idle = {};
    [NSApp setMainMenu:previous];
    [previous release];
    REQUIRE(ran);
    REQUIRE(main_close_sent);
    REQUIRE(main_close_accepted);
    REQUIRE(host_settings_opened == 0);
    REQUIRE(contract_log().live == 0);
}

TEST_CASE("a standalone settings editor that asks to close while opening is never shown",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSMenu* previous = [[NSApp mainMenu] retain];
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    bool close_accepted = false;
    contract_config().on_attach = [&](pulp::format::EditorRole role) {
        if (role != pulp::format::EditorRole::settings || contract_log().context == nullptr)
            return;
        pulp::format::HostActionRequest request;
        request.action = pulp::format::HostAction::close_editor;
        close_accepted = contract_log().context->host_action(request);
    };
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.title = "Contract Standalone";
    options.test_open_plugin_settings_frame = 1;
    NSWindow* window = nil;
    int frames = 0;
    bool settings_shown = false;
    int live_after_open = -1;
    options.on_window_ready = [&](void* native) { window = (NSWindow*)native; };
    options.on_idle = [&] {
        ++frames;
        for (NSWindow* candidate in [NSApp windows]) {
            if ([candidate.title hasSuffix:@" Settings"] && candidate.visible)
                settings_shown = true;
        }
        if (contract_log().settings_created == 1 && live_after_open < 0)
            live_after_open = contract_log().live;
        if (frames == 4)
            [window performClose:nil];
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    contract_config().on_attach = {};
    [NSApp setMainMenu:previous];
    [previous release];
    REQUIRE(ran);
    REQUIRE(close_accepted);
    REQUIRE(contract_log().settings_created == 1);
    // Reaped on the tick right after it opened: only the main editor is live.
    REQUIRE(live_after_open == 1);
    REQUIRE_FALSE(settings_shown);
    REQUIRE(call_after_settings_attach() == "detach");
    REQUIRE(contract_log().settings_idles == 0);
    int shown = 0;
    for (const auto& call : contract_log().calls)
        shown += call == "visible:on";
    REQUIRE(shown == 1);
    REQUIRE((contract_log().detached_roles ==
             std::vector<pulp::format::EditorRole>{pulp::format::EditorRole::settings,
                                                   pulp::format::EditorRole::editor}));
    REQUIRE(contract_log().live == 0);
}

TEST_CASE("standalone settings reopened while their window closes open a fresh window",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSMenu* previous = [[NSApp mainMenu] retain];
    reset_contract_recording();
    contract_config().factory_supports_settings = true;
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.title = "Contract Standalone";
    options.test_replace_main_menu = true;
    NSWindow* window = nil;
    NSMenuItem* item = nil;
    int frame = 0;
    bool reopen_from_detach = false;
    int created_before_detach_reopen = -1;
    int created_after_detach_reopen = -1;
    int created_during_pending_reopen = -1;
    int created_after_pending_reopen = -1;
    bool open_after_pending_reopen = false;
    bool open_after_detach_reopen = false;
    const auto settings_window = [] {
        for (NSWindow* candidate in [NSApp windows]) {
            if ([candidate.title hasSuffix:@" Settings"] && candidate.visible)
                return candidate;
        }
        return (NSWindow*)nil;
    };
    options.on_window_ready = [&](void* native) { window = (NSWindow*)native; };
    contract_config().on_detach = [&](pulp::format::EditorRole role) {
        if (role == pulp::format::EditorRole::settings && reopen_from_detach) {
            reopen_from_detach = false;
            [NSApp sendAction:item.action to:item.target from:item];
        }
    };
    options.on_idle = [&] {
        ++frame;
        if (frame == 1) {
            NSMenu* menu = [NSApp mainMenu].itemArray.firstObject.submenu;
            for (NSMenuItem* candidate in menu.itemArray) {
                if (candidate.action == NSSelectorFromString(@"openPluginSettings:"))
                    item = candidate;
            }
            if (item == nil) {
                [window performClose:nil];
                return;
            }
            [NSApp sendAction:item.action to:item.target from:item];
        } else if (frame == 2) {
            // Closed, but not yet reaped by the loop: the request must not be
            // answered by the closing window, nor destroy its session from
            // inside this callback. The next tick reopens.
            [settings_window() performClose:nil];
            [NSApp sendAction:item.action to:item.target from:item];
            created_during_pending_reopen = contract_log().settings_created;
        } else if (frame == 3) {
            created_after_pending_reopen = contract_log().settings_created;
            open_after_pending_reopen = settings_window() != nil;
            // Reopened from the settings editor's own detach callback.
            created_before_detach_reopen = contract_log().settings_created;
            reopen_from_detach = true;
            [settings_window() performClose:nil];
        } else if (frame == 4) {
            created_after_detach_reopen = contract_log().settings_created;
            open_after_detach_reopen = settings_window() != nil;
            [window performClose:nil];
        }
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    contract_config().on_detach = {};
    [NSApp setMainMenu:previous];
    [previous release];
    REQUIRE(ran);
    REQUIRE(item != nil);
    REQUIRE(created_during_pending_reopen == 1);
    REQUIRE(created_after_pending_reopen == 2);
    REQUIRE(open_after_pending_reopen);
    REQUIRE(created_before_detach_reopen == 2);
    REQUIRE(created_after_detach_reopen == 3);
    REQUIRE(open_after_detach_reopen);
    REQUIRE(contract_log().live == 0);
}

TEST_CASE("a standalone contract window builds no settings editor the factory does not offer",
          "[standalone][editor-host][standalone-contract][settings]") {
    EditorEnvironment env;
    reset_contract_recording();
    const auto png = temp_png("pulp-standalone-no-plugin-settings");
    std::filesystem::remove(png);

    pulp::format::StandaloneApp app(create_contract_processor);
    auto config = headless_config(png);
    app.set_test_hooks({.open_plugin_settings_frame = 1});
    app.set_config(config);
    REQUIRE(app.run_with_editor(false));
    REQUIRE(contract_log().settings_created == 0);
    REQUIRE(contract_log().live == 0);
    std::filesystem::remove(png);
}

namespace {

class CountingUpdateService final : public pulp::format::AppUpdateService {
  public:
    int checks = 0;
    pulp::format::AppUpdateStatus status() const override {
        pulp::format::AppUpdateStatus status;
        status.available = true;
        status.can_check_now = true;
        status.app_name = "Contract Standalone";
        return status;
    }
    bool check_for_updates() override {
        ++checks;
        return true;
    }
    bool set_automatic_checks(bool) override {
        return true;
    }
};

using MenuItem = pulp::format::detail::StandaloneContractMenuItem;
using MenuItems = std::vector<MenuItem>;

const MenuItem* find_item(const MenuItems& items, MenuItem::Role role) {
    for (const auto& item : items)
        if (item.role == role)
            return &item;
    return nullptr;
}

} // namespace

// ── The standalone's app menu ───────────────────────────────────────────────
//
// These run the production launch order: a regular-policy app that finishes
// launching inside run_standalone_contract_editor. The window is ordered in
// transparent and behind everything, and the app is never activated.

namespace {

// The items of the first app menu whose target is the standalone's own.
std::vector<NSMenuItem*> standalone_app_menu_items() {
    std::vector<NSMenuItem*> items;
    Class target_class = NSClassFromString(@"PulpStandaloneContractMenuTarget");
    NSMenu* app_menu = [NSApp mainMenu].itemArray.firstObject.submenu;
    if (target_class == nil || app_menu == nil)
        return items;
    for (NSMenuItem* item in app_menu.itemArray) {
        if ([item.target isKindOfClass:target_class])
            items.push_back(item);
    }
    return items;
}

bool has_title(const std::vector<NSMenuItem*>& items, NSString* title) {
    for (NSMenuItem* item : items) {
        if ([item.title isEqualToString:title])
            return true;
    }
    return false;
}

pulp::format::detail::StandaloneContractEditorOptions app_menu_options(NSWindow** window) {
    pulp::format::detail::StandaloneContractEditorOptions options;
    options.title = "Contract Standalone";
    options.on_open_settings = [] { return true; };
    options.on_window_ready = [window](void* native) { *window = (NSWindow*)native; };
    return options;
}

NSMenu* make_host_menu() {
    NSMenu* bar = [[[NSMenu alloc] init] autorelease];
    NSMenuItem* app = [bar addItemWithTitle:@"Host" action:nil keyEquivalent:@""];
    app.submenu = [[[NSMenu alloc] initWithTitle:@"Host"] autorelease];
    [app.submenu addItemWithTitle:@"Host Item" action:nil keyEquivalent:@""];
    return bar;
}

} // namespace

TEST_CASE("the contract window offers Check for Updates and it drives the update service",
          "[standalone][editor-host][standalone-contract][updater]") {
    EditorEnvironment env;
    reset_contract_recording();
    const auto png = temp_png("pulp-standalone-contract-updater");
    std::filesystem::remove(png);

    auto service = std::make_shared<CountingUpdateService>();
    pulp::format::StandaloneApp app(create_contract_processor);
    auto config = headless_config(png);
    MenuItems items;
    bool saw_service = false;
    app.set_test_hooks({.update_service = service, .on_app_menu = [&](const MenuItems& menu) {
                            items = menu;
                            saw_service = pulp::format::app_update_status().available;
                        }});
    app.set_config(config);
    REQUIRE(app.run_with_editor(false));

    // The service was installed before the editor's menu was built, and does
    // not outlive the window.
    CHECK(saw_service);
    CHECK_FALSE(pulp::format::app_update_status().available);
    const auto* check = find_item(items, MenuItem::Role::updates);
    REQUIRE(check != nullptr);
    CHECK(check->title == "Check for Updates\u2026");
    REQUIRE(static_cast<bool>(check->action));
    // The item runs a check on whatever service is installed.
    pulp::format::set_app_update_service(service);
    check->action();
    CHECK(service->checks == 1);
    pulp::format::set_app_update_service(nullptr);
    // The updater's item comes first and Quit last.
    REQUIRE_FALSE(items.empty());
    CHECK(items.front().role == MenuItem::Role::updates);
    CHECK(items.back().role == MenuItem::Role::quit);
    CHECK(items.back().title == "Quit Contract Standalone");
    std::filesystem::remove(png);
}

TEST_CASE("the contract window offers no Check for Updates when no updater is planned",
          "[standalone][editor-host][standalone-contract][updater]") {
    EditorEnvironment env;
    reset_contract_recording();
    const auto png = temp_png("pulp-standalone-contract-no-updater");
    std::filesystem::remove(png);

    // Headless, with no test service: the plan has no backend.
    pulp::format::StandaloneApp app(create_contract_processor);
    auto config = headless_config(png);
    MenuItems items;
    bool called = false;
    app.set_test_hooks({.on_app_menu = [&](const MenuItems& menu) {
        items = menu;
        called = true;
    }});
    app.set_config(config);
    REQUIRE(app.run_with_editor(false));
    REQUIRE(called);
    CHECK(find_item(items, MenuItem::Role::updates) == nullptr);
    CHECK_FALSE(pulp::format::app_update_status().available);
    std::filesystem::remove(png);
}

TEST_CASE("a standalone launched as a regular app shows its own app menu",
          "[standalone][editor-host][standalone-contract][app-menu]") {
    EditorEnvironment env;
    pulp::test_support::ScopedEnvSet offscreen{"PULP_TEST_OFFSCREEN", "1"};
    reset_contract_recording();
    [NSApplication sharedApplication];
    // Only a process that has not finished launching shows the production
    // order; ctest runs each case in its own process.
    if ([NSApp mainMenu] != nil)
        SKIP("AppKit already finished launching in this process");
    contract_config().factory_supports_settings = true;
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    NSWindow* window = nil;
    auto options = app_menu_options(&window);
    std::vector<NSMenuItem*> items;
    bool inspected = false;
    options.on_idle = [&] {
        if (inspected)
            return;
        inspected = true;
        items = standalone_app_menu_items();
        [window performClose:nil];
    };
    // A second editor run in the same process starts after AppKit has
    // finished launching and holds a menu of its own; it gets the menu too.
    for (int run = 0; run < 2; ++run) {
        CAPTURE(run);
        items.clear();
        inspected = false;
        const bool ran = pulp::format::detail::run_standalone_contract_editor(
            processor, store, *processor.editor_factory(), options);
        REQUIRE(ran);
        REQUIRE(inspected);
        // AppKit's default menu after -finishLaunching has none of these.
        CHECK(has_title(items, @"Audio/MIDI Settings\u2026"));
        CHECK(has_title(items, @"Contract Standalone Settings\u2026"));
        CHECK(has_title(items, @"Quit Contract Standalone"));
        // The standalone removes its menu when its window closes.
        CHECK(standalone_app_menu_items().empty());
    }
}

TEST_CASE("a standalone keeps the main menu an embedding app set before it ran",
          "[standalone][editor-host][standalone-contract][app-menu]") {
    EditorEnvironment env;
    pulp::test_support::ScopedEnvSet offscreen{"PULP_TEST_OFFSCREEN", "1"};
    reset_contract_recording();
    [NSApplication sharedApplication];
    NSMenu* previous = [[NSApp mainMenu] retain];
    NSMenu* host = [make_host_menu() retain];
    [NSApp setMainMenu:host];
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    NSWindow* window = nil;
    auto options = app_menu_options(&window);
    bool inspected = false;
    bool host_menu_while_running = false;
    std::size_t standalone_items = 0;
    options.on_idle = [&] {
        if (inspected)
            return;
        inspected = true;
        host_menu_while_running = [NSApp mainMenu] == host;
        standalone_items = standalone_app_menu_items().size();
        [window performClose:nil];
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    const bool host_menu_after = [NSApp mainMenu] == host;
    [NSApp setMainMenu:previous];
    [previous release];
    [host release];
    REQUIRE(ran);
    REQUIRE(inspected);
    CHECK(host_menu_while_running);
    CHECK(standalone_items == 0);
    CHECK(host_menu_after);
}

TEST_CASE("a standalone leaves a main menu an embedding app set while it ran",
          "[standalone][editor-host][standalone-contract][app-menu]") {
    EditorEnvironment env;
    pulp::test_support::ScopedEnvSet offscreen{"PULP_TEST_OFFSCREEN", "1"};
    reset_contract_recording();
    [NSApplication sharedApplication];
    // Only a process that has not finished launching shows the production
    // order; ctest runs each case in its own process.
    if ([NSApp mainMenu] != nil)
        SKIP("AppKit already finished launching in this process");
    NSMenu* host = [make_host_menu() retain];
    ContractProcessor processor;
    pulp::state::StateStore store;
    processor.define_parameters(store);
    NSWindow* window = nil;
    auto options = app_menu_options(&window);
    // The embedding app replaces the standalone's menu once the window exists.
    bool standalone_menu_before_host = false;
    options.on_window_ready = [&](void* native) {
        window = (NSWindow*)native;
        standalone_menu_before_host = !standalone_app_menu_items().empty();
        [NSApp setMainMenu:host];
    };
    bool inspected = false;
    options.on_idle = [&] {
        if (inspected)
            return;
        inspected = true;
        [window performClose:nil];
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    const bool host_menu_after = [NSApp mainMenu] == host;
    [NSApp setMainMenu:nil];
    [host release];
    REQUIRE(ran);
    REQUIRE(inspected);
    CHECK(standalone_menu_before_host);
    CHECK(host_menu_after);
}

// ── The standalone contract window hosting a Vellum editor ──────────────────
//
// This source built a second time against Pulp's Vellum bridge, over a
// processor whose editor factory is pulp::vellum's. Only these cases run in
// that executable.

#if defined(PULP_TEST_STANDALONE_VELLUM)

#include <pulp/vellum/editor.hpp>

#include <vellum/view/input_events.hpp>
#include <vellum/view/view.hpp>

namespace {

// Offers of each press to the root's global shortcut hook.
int g_hook_offers = 0;

class StandaloneRootView final : public ::vellum::view::View {
  public:
    explicit StandaloneRootView(pulp::vellum::EditorEnv&) {
        on_global_key = [](const ::vellum::view::KeyEvent&) {
            ++g_hook_offers;
            return false;
        };
    }
};

class StandaloneVellumProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Vellum standalone";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.standalone-vellum-editor";
        d.version = "1.0.0";
        return d;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    pulp::format::EditorFactory* editor_factory() override {
        class BothRoles final : public pulp::format::EditorFactory {
          public:
            bool supports(pulp::format::EditorRole role) const override {
                return role == pulp::format::EditorRole::editor ||
                       role == pulp::format::EditorRole::settings;
            }
            std::unique_ptr<pulp::format::Editor> create(pulp::format::Processor& processor,
                                                         pulp::format::EditorContext& context,
                                                         pulp::format::EditorRole role) override {
                if (!supports(role))
                    return nullptr;
                return pulp::vellum::editor_factory<StandaloneRootView>()->create(
                    processor, context, pulp::format::EditorRole::editor);
            }
        };
        static BothRoles factory;
        return &factory;
    }
};

std::unique_ptr<pulp::format::Processor> create_vellum_processor() {
    return std::make_unique<StandaloneVellumProcessor>();
}

} // namespace

// The window's own key harness delivers the press the way AppKit does, the
// key-equivalent pass over the view tree before keyDown:. A window
// -sendEvent: alone would miss that pass, which NSApplication runs first.
TEST_CASE("The standalone contract window offers a Vellum root's global key hook once per press",
          "[standalone][vellum][editor-host][keys][global-hook]") {
    EditorEnvironment env;
    const auto png = temp_png("pulp-standalone-vellum-key-hook");
    std::filesystem::remove(png);
    g_hook_offers = 0;

    pulp::format::StandaloneApp app(create_vellum_processor);
    auto config = headless_config(png); // never ordered in
    config.test_key_sequence = "space";
    config.test_key_frame_delay = 2;
    app.set_config(config);
    REQUIRE(app.run_with_editor(false));
    CHECK(g_hook_offers == 1);
    std::filesystem::remove(png);
}

TEST_CASE("standalone Vellum settings receive each key once",
          "[standalone][vellum][keys][settings]") {
    EditorEnvironment env;
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSMenu* previous = [[NSApp mainMenu] retain];
    g_hook_offers = 0;
    StandaloneVellumProcessor processor;
    pulp::state::StateStore store;
    pulp::format::detail::StandaloneContractEditorOptions options;
    NSWindow* main_window = nil;
    bool sent_main = false;
    bool sent_settings = false;
    options.test_replace_main_menu = true;
    options.on_window_ready = [&](void* native) { main_window = (NSWindow*)native; };
    options.on_idle = [&] {
        const pulp::format::detail::KeySequenceStep step{pulp::format::detail::SequenceKey::space,
                                                         0, "space"};
        if (!sent_main)
            sent_main = pulp::format::detail::deliver_synthetic_key(
                (__bridge void*)main_window.contentView, step);
        NSMenu* menu = [NSApp mainMenu].itemArray.firstObject.submenu;
        for (NSMenuItem* item in menu.itemArray) {
            if (item.action == NSSelectorFromString(@"openPluginSettings:")) {
                [NSApp sendAction:item.action to:item.target from:item];
                break;
            }
        }
        for (NSWindow* window in [NSApp windows]) {
            if ([window.title isEqualToString:@"Vellum standalone Settings"]) {
                sent_settings = pulp::format::detail::deliver_synthetic_key(
                    (__bridge void*)window.contentView, step);
                break;
            }
        }
        [main_window performClose:nil];
    };
    const bool ran = pulp::format::detail::run_standalone_contract_editor(
        processor, store, *processor.editor_factory(), options);
    [NSApp setMainMenu:previous];
    [previous release];
    REQUIRE(ran);
    REQUIRE(sent_main);
    REQUIRE(sent_settings);
    CHECK(g_hook_offers == 2);
}

#endif // PULP_TEST_STANDALONE_VELLUM
