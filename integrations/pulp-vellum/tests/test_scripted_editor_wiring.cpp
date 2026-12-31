#include "../src/scripted_editor_root.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <functional>
#include <vellum/view/pointer_dispatch.hpp>
#include <vellum/view/scripted_editor_session.hpp>
#include <pulp/events/main_thread_dispatcher.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/editor_assets.hpp>
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/runtime/log_sink.hpp>
#include <pulp/vellum/scripted_editor.hpp>
#include <vellum/view/scripted_ui_prewarm.hpp>

#include "support/portable_env.hpp"
#include "support/unique_temp_dir.hpp"

#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
std::vector<::vellum::view::ScriptedUiPrewarmRequest> prewarm_requests;
}

// Replace only the external scheduler, in this executable. The Pulp library's
// static registration, format-core request gate and payload conversion are real.
namespace vellum::view {
void prewarm_scripted_ui(ScriptedUiPrewarmRequest request) {
    prewarm_requests.push_back(std::move(request));
}
} // namespace vellum::view

namespace {
class Processor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor descriptor;
        descriptor.bundle_id = bundle_id;
        descriptor.name = "Scripted wiring";
        return descriptor;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    pulp::format::ViewSize view_size() const override {
        return sizing;
    }
    bool supports_editor_reload() const override {
        return reloadable;
    }
    std::uint64_t editor_reload_generation() const override {
        return generation;
    }
    pulp::format::ViewSize sizing;
    bool reloadable = false;
    std::uint64_t generation = 0;
    std::string bundle_id = "test.vellum.scripted-wiring";
    EditorPrewarm editor_prewarm() const override {
        return {{"first script", "second script"}, {"first document", "second document"}};
    }
};

class Context final : public pulp::format::EditorContext {
  public:
    explicit Context(pulp::format::ParamPort& port,
                     pulp::format::EditorHostKind kind = pulp::format::EditorHostKind::plugin)
        : port_(port), kind_(kind) {}
    pulp::format::ParamPort& params() override {
        return port_;
    }
    pulp::format::VisualPort* visuals() override {
        return nullptr;
    }
    bool request_resize(const pulp::format::EditorSize&) override {
        return false;
    }
    bool host_action(const pulp::format::HostActionRequest&) override {
        return false;
    }
    pulp::format::EditorHostKind host_kind() const override {
        return kind_;
    }

  private:
    pulp::format::ParamPort& port_;
    pulp::format::EditorHostKind kind_;
};

struct RecordingSession {
    static inline std::vector<::vellum::render::GpuSurface*> attachments;
    static inline std::optional<::vellum::view::ScriptedUiOptions> options;
    static inline std::string host_kind;
    static inline bool load_succeeds = true;
    static inline bool reload_succeeds = true;
    static inline int reloads = 0;
    RecordingSession(::vellum::view::View&, ::vellum::value::ParamModel&,
                     ::vellum::view::ScriptedUiOptions opened_with) {
        options = std::move(opened_with);
    }
    void set_host_kind(const char* kind) {
        host_kind = kind;
    }
    bool load(std::string* error) {
        if (!load_succeeds && error)
            *error = "no such script";
        return load_succeeds;
    }
    const char* script_label() const {
        return "recording session";
    }
    bool reload(std::string* error = nullptr) {
        ++reloads;
        if (!reload_succeeds && error)
            *error = "script refused";
        return reload_succeeds;
    }
    void poll() {}
    void attach_gpu_surface(::vellum::render::GpuSurface* surface) {
        attachments.push_back(surface);
    }
};

// Runs inside each call that a host or a root gets, with a letter for the call.
std::function<void(char)> on_editor_call;
void editor_call(char call) {
    if (const auto run = on_editor_call)
        run(call);
}

class RecordingHost final : public ::vellum::view::PluginViewHost {
  public:
    // With a root, the host holds a press on that root's first view and ends it
    // as a real host does: with the motion it still has when it detaches, and
    // with a cancel then or when it is destroyed.
    explicit RecordingHost(::vellum::view::View* root = nullptr) : root_(root) {
        if (root_ != nullptr)
            pressed_.set(root_->child_at(0));
    }
    ~RecordingHost() override {
        if (root_ == nullptr)
            return;
        cancel_press();
        children_at_death = static_cast<int>(root_->child_count());
    }
    bool present_first_frame() override {
        editor_call('f');
        return true;
    }
    void resume_presentation() override {
        editor_call('r');
    }
    std::vector<uint8_t> capture_back_buffer_png() override {
        return {1};
    }
    void publish(::vellum::render::GpuSurface* surface) {
        publish_gpu_surface(surface, surface ? GpuSurfaceState::ready : GpuSurfaceState::pending);
    }
    ::vellum::view::NativeViewHandle native_handle() override {
        return this;
    }
    void attach_to_parent(::vellum::view::NativeViewHandle parent) override {
        attached = parent == this;
        editor_call('a');
    }
    bool is_attached() const noexcept override {
        return attached;
    }
    void detach() override {
        if (root_ != nullptr) {
            if (auto* target = pressed_.live_in(*root_))
                ::vellum::view::deliver_mouse_drag(*root_, target, {2, 2}, 0, 1);
            cancel_press();
        }
        attached = false;
        editor_call('d');
    }
    void repaint() override {}
    void release_gpu_caches() override {
        ++cache_releases;
    }
    void set_size(uint32_t, uint32_t) override {
        editor_call('z');
    }
    Size get_size() const override {
        return {};
    }
    void set_design_viewport(float width, float height) override {
        design_width = width;
        design_height = height;
    }
    void set_fixed_aspect_ratio(float ratio) override {
        aspect_ratio = ratio;
    }
    float design_width = 0;
    float design_height = 0;
    float aspect_ratio = 0;
    int cache_releases = 0;
    bool attached = false;
    static inline int children_at_death = -1;

  private:
    void cancel_press() {
        auto* const target = pressed_.live_in(*root_);
        pressed_.reset();
        if (target != nullptr)
            ::vellum::view::deliver_mouse_cancel(*root_, target, {2, 2}, 0, 1,
                                                 ::vellum::view::MouseButton::left);
    }
    ::vellum::view::View* root_;
    ::vellum::view::ViewCapture pressed_;
};

struct FactoryReset {
    ~FactoryReset() {
        on_editor_call = {};
        ::vellum::view::PluginViewHost::clear_factory();
    }
};
} // namespace

TEST_CASE("Scripted root forwards surface replacement and unsubscribes on close",
          "[pulp-vellum][scripted-wiring][surface]") {
    FactoryReset reset;
    RecordingSession::attachments.clear();
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port(store);
    Context context(port);
    Processor processor;
    RecordingHost* host = nullptr;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            auto result = std::make_unique<RecordingHost>();
            host = result.get();
            return result;
        });
    using Root = pulp::vellum::detail::ScriptedEditorRoot<RecordingSession>;
    pulp::vellum::Editor<Root> editor(context, processor);
    REQUIRE(host);
    // Opaque identities: the recording session never dereferences GPU objects.
    int first_identity = 0, second_identity = 0;
    auto* first = reinterpret_cast<::vellum::render::GpuSurface*>(&first_identity);
    auto* second = reinterpret_cast<::vellum::render::GpuSurface*>(&second_identity);
    host->publish(first);
    REQUIRE(RecordingSession::attachments.empty());
    const pulp::format::NativeParent parent{.kind = pulp::format::NativeParentKind::cocoa_view,
                                            .handle = host};
    REQUIRE(editor.attach(parent));
    REQUIRE(RecordingSession::attachments == std::vector{first});
    host->publish(second);
    REQUIRE(RecordingSession::attachments == std::vector{first, second});
    editor.detach();
    REQUIRE(RecordingSession::attachments ==
            std::vector<::vellum::render::GpuSurface*>{first, second, nullptr});
    host->publish(first);
    REQUIRE(RecordingSession::attachments.size() == 3);
    REQUIRE(editor.attach(parent));
    REQUIRE(RecordingSession::attachments.back() == first);
    REQUIRE(RecordingSession::attachments.size() == 4);
    host->publish(second);
    REQUIRE(RecordingSession::attachments.back() == second);
    REQUIRE(RecordingSession::attachments.size() == 5);
    editor.detach();
    REQUIRE(RecordingSession::attachments.back() == nullptr);
    REQUIRE(RecordingSession::attachments.size() == 6);
    host->publish(nullptr);
    REQUIRE(RecordingSession::attachments.size() == 6);
}

namespace {

constexpr pulp::state::ParamID kGain = 1;
constexpr pulp::state::ParamID kMix = 2;

// Writes Mix from each of the calls an editor gets, and goes on using what it
// was given after the write has returned.
class WritingRoot final : public ::vellum::view::View {
  public:
    explicit WritingRoot(pulp::vellum::EditorEnv& env)
        : env_(env), gain_(env.params.resolve("Gain")), mix_(env.params.resolve("Mix")) {
        ++live;
        changes_ = env.params.subscribe([this](auto param, double) {
            if (param == gain_)
                write('p');
        });
    }
    ~WritingRoot() override {
        // The model is still there, and finds nothing once it is cut off.
        env_.params.begin(mix_);
        env_.params.end(mix_);
        --live;
    }
    void editor_opened() {
        write('o');
    }
    void editor_idle() {
        write('i');
    }

    static inline int live = 0;
    static inline char write_in = 0;

  private:
    void write(char call) {
        if (call != write_in)
            return;
        env_.params.set_normalized(mix_, 1.0);
        env_.params.set_normalized(mix_, 0.5);
        (void)env_.params.normalized(mix_);
        (void)env_.request_resize({200, 100, 1.0});
        request_repaint();
    }

    pulp::vellum::EditorEnv& env_;
    ::vellum::value::ParamHandle gain_;
    ::vellum::value::ParamHandle mix_;
    ::vellum::value::Subscription changes_;
};

} // namespace

TEST_CASE("A host may close the editor in the callback of an edit the editor makes",
          "[pulp-vellum][scripted-wiring][close-in-call]") {
    const char call = GENERATE('i', 'o', 'p');
    const bool with_plugin = GENERATE(false, true);
    CAPTURE(call, with_plugin);
    FactoryReset reset;
    auto store = std::make_unique<pulp::state::StateStore>();
    for (const auto& [id, name] : {std::pair{kGain, "Gain"}, std::pair{kMix, "Mix"}}) {
        pulp::state::ParamInfo info;
        info.id = id;
        info.name = name;
        info.range = {0.0f, 1.0f, 0.0f};
        store->add_parameter(info);
    }
    auto port = std::make_unique<pulp::format::StateStoreParamPort>(*store);
    auto context = std::make_unique<Context>(*port);
    Processor processor;
    RecordingHost* host = nullptr;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            auto result = std::make_unique<RecordingHost>();
            host = result.get();
            return result;
        });
    using Editor = pulp::vellum::Editor<WritingRoot>;
    REQUIRE(WritingRoot::live == 0);
    WritingRoot::write_in = call;
    auto editor = std::make_unique<Editor>(*context, processor);
    REQUIRE(host);

    int begins = 0;
    int live_when_closed = -1;
    store->set_gesture_callbacks(
        [&](pulp::state::ParamID) {
            if (++begins > 1)
                return;
            editor.reset();
            live_when_closed = WritingRoot::live;
            context.reset();
            // The order a session uses: the port lets go of the store first.
            port->disconnect();
            port.reset();
            if (with_plugin)
                store.reset();
        },
        {});
    const pulp::format::NativeParent parent{.kind = pulp::format::NativeParentKind::cocoa_view,
                                            .handle = host};
    auto* const raw = editor.get();
    const bool attached = raw->attach(parent);
    CHECK(attached == (call != 'o'));
    if (call == 'i') {
        raw->idle();
    } else if (call == 'p') {
        auto* const raw_store = store.get();
        store->set_value_rt(kGain, 1.0f);
        raw_store->pump_listeners();
    }
    CHECK(editor == nullptr);
    // One write reached the host. The tree outlived it, and only it.
    CHECK(begins == 1);
    CHECK(live_when_closed == 1);
    CHECK(WritingRoot::live == 0);
}

namespace {

// Reports every call that an editor makes to its root.
template <bool Defers> class CalledRoot final : public ::vellum::view::View {
  public:
    explicit CalledRoot(pulp::vellum::EditorEnv&) {}
    void editor_opened() {
        editor_call('o');
    }
    void editor_idle() {
        editor_call('i');
    }
    void editor_closing() {
        editor_call('c');
        request_repaint();
    }
    bool editor_defers_presentation() const {
        return Defers;
    }
    bool editor_content_ready() {
        const bool ready = content_ready;
        editor_call('q');
        return ready;
    }
    static inline bool content_ready = true;
};

int calls_that_destroyed = 0;

// Destroys the editor in the first `at` of each thing a host asks of it.
template <typename Root> void destroy_in(char at) {
    for (const char asked : {'a', 'i', 's', 'p', 'd', 'x'}) {
        CAPTURE(at, asked);
        FactoryReset reset;
        on_editor_call = {};
        pulp::state::StateStore store;
        pulp::format::StateStoreParamPort port(store);
        Context context(port);
        Processor processor;
        RecordingHost* host = nullptr;
        ::vellum::view::PluginViewHost::set_factory(
            [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
                auto result = std::make_unique<RecordingHost>();
                host = result.get();
                return result;
            });
        // Idle ends a deferred open that attach() has left.
        Root::content_ready = asked != 'i';
        auto editor = std::make_unique<pulp::vellum::Editor<Root>>(context, processor);
        REQUIRE(host);
        auto* const raw = editor.get();
        bool destroyed = false;
        const auto arm = [&] {
            on_editor_call = [&](char call) {
                if (call != at || !editor)
                    return;
                destroyed = true;
                editor.reset();
            };
        };
        const pulp::format::NativeParent parent{.kind = pulp::format::NativeParentKind::cocoa_view,
                                                .handle = host};
        if (asked == 'a')
            arm();
        const bool attached = raw->attach(parent);
        CHECK(attached == !destroyed);
        if (asked != 'a')
            arm();
        Root::content_ready = true;
        std::vector<std::uint8_t> png;
        // The call changes `destroyed`, so its answer is stored before the check.
        if (asked == 'i') {
            raw->idle();
        } else if (asked == 's') {
            const bool resized = raw->set_size({320, 200, 1.0});
            CHECK(resized == !destroyed);
        } else if (asked == 'p') {
            const bool captured = raw->automation()->capture_png(png);
            CHECK(captured == !destroyed);
        } else if (asked == 'd') {
            raw->detach();
        } else if (asked == 'x') {
            raw->invalidate();
        }
        CHECK((editor == nullptr) == destroyed);
        calls_that_destroyed += destroyed;
        on_editor_call = {};
    }
}

} // namespace

TEST_CASE("A host may close the editor in any of its calls",
          "[pulp-vellum][scripted-wiring][close-in-call]") {
    const char at = GENERATE('a', 'f', 'o', 'i', 'c', 'd', 'q', 'r', 'z');
    calls_that_destroyed = 0;
    destroy_in<CalledRoot<false>>(at);
    destroy_in<CalledRoot<true>>(at);
    CHECK(calls_that_destroyed > 0);
}

namespace {

// Reports when it leaves the tree, and counts the input it gets.
class LeavingView final : public ::vellum::view::View {
  public:
    LeavingView() {
        ++live;
    }
    ~LeavingView() override {
        --live;
    }
    void on_detached() override {
        editor_call('l');
    }
    void on_mouse_drag(::vellum::view::Point) override {
        ++inputs;
    }
    void on_mouse_cancel(::vellum::view::Point) override {
        ++inputs;
    }
    static inline int live = 0;
    static inline int inputs = 0;
};

class LeavingRoot final : public ::vellum::view::View {
  public:
    explicit LeavingRoot(pulp::vellum::EditorEnv&) {
        for (int i = 0; i < views; ++i)
            add_child(std::make_unique<LeavingView>());
    }
    void editor_closing() {
        editor_call('c');
    }
    static constexpr int views = 3;
};

} // namespace

// An editor whose plug-in is gone takes its views out of the tree before it
// detaches, so that they get no more input. The root's editor_closing(), or a
// view that leaves, may end the editor before all of them are out.
TEST_CASE("An editor that ends while it closes leaves no view behind for the host's input",
          "[pulp-vellum][scripted-wiring][close-in-call]") {
    const char asked = GENERATE('d', 'x', 'n');
    // Which view that leaves destroys the editor; 0 is editor_closing().
    const int leaving = GENERATE(0, 1, 2, 3);
    CAPTURE(asked, leaving);
    FactoryReset reset;
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port(store);
    Context context(port);
    Processor processor;
    RecordingHost* host = nullptr;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View& root, const ::vellum::view::PluginViewHost::Options&) {
            auto result = std::make_unique<RecordingHost>(&root);
            host = result.get();
            return result;
        });
    REQUIRE(LeavingView::live == 0);
    LeavingView::inputs = 0;
    RecordingHost::children_at_death = -1;
    auto editor = std::make_unique<pulp::vellum::Editor<LeavingRoot>>(context, processor);
    REQUIRE(host);
    REQUIRE(editor->attach({.kind = pulp::format::NativeParentKind::cocoa_view, .handle = host}));
    if (asked == 'n') {
        // The plug-in is still there, so the press ends in its view. This shows
        // that the checks below can see input that arrives.
        editor.reset();
        CHECK(RecordingHost::children_at_death == LeavingRoot::views);
        CHECK(LeavingView::inputs > 0);
        return;
    }
    int left = 0;
    int live_when_destroyed = -1;
    on_editor_call = [&](char call) {
        if (!editor || (leaving == 0 ? call != 'c' : call != 'l' || ++left != leaving))
            return;
        editor.reset();
        live_when_destroyed = LeavingView::live;
    };
    port.disconnect();
    auto* const raw = editor.get();
    if (asked == 'd')
        raw->detach();
    else
        raw->invalidate();
    CHECK(editor == nullptr);
    // Every view outlived the editor, and none outlived the call.
    CHECK(live_when_destroyed == LeavingRoot::views);
    CHECK(LeavingView::live == 0);
    // The host found no view to send the end of its press to.
    CHECK(RecordingHost::children_at_death == 0);
    CHECK(LeavingView::inputs == 0);
}

namespace {

class PressedView final : public ::vellum::view::View {
  public:
    void on_mouse_down(::vellum::view::Point) override {
        ++presses;
        editor_call('m');
    }
    void on_mouse_cancel(::vellum::view::Point) override {
        ++cancels;
        editor_call('n');
    }
    static inline int presses = 0;
    static inline int cancels = 0;
};

class PressedRoot final : public ::vellum::view::View {
  public:
    explicit PressedRoot(pulp::vellum::EditorEnv&) {
        auto view = std::make_unique<PressedView>();
        view->flex().flex_grow = 1;
        add_child(std::move(view));
    }
};

} // namespace

// An automation request can leave a press open, and closing the editor cancels
// it. The pressed view may end the editor in either call.
TEST_CASE("An automation press or its cancel may close the editor",
          "[pulp-vellum][scripted-wiring][close-in-call]") {
    const char at = GENERATE('m', 'n', '-');
    const char asked = GENERATE('d', 'x');
    const bool plugin_gone = GENERATE(false, true);
    CAPTURE(at, asked, plugin_gone);
    FactoryReset reset;
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port(store);
    Context context(port);
    Processor processor;
    RecordingHost* host = nullptr;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            auto result = std::make_unique<RecordingHost>();
            host = result.get();
            return result;
        });
    PressedView::presses = PressedView::cancels = 0;
    auto editor = std::make_unique<pulp::vellum::Editor<PressedRoot>>(context, processor);
    REQUIRE(host);
    REQUIRE(editor->attach({.kind = pulp::format::NativeParentKind::cocoa_view, .handle = host}));
    auto* const raw = editor.get();
    on_editor_call = [&](char call) {
        if (call == at)
            editor.reset();
    };
    auto* const requests = dynamic_cast<pulp::format::EditorAutomationRequests*>(raw->automation());
    REQUIRE(requests);
    const auto down =
        requests->input_request("{\"type\":\"pointer\",\"phase\":\"down\",\"at\":[10,10]}");
    CHECK(down.status == pulp::format::AutomationStatus::ok);
    CHECK(PressedView::presses == 1);
    if (at == 'm') {
        CHECK(editor == nullptr);
        CHECK(PressedView::cancels == 1);
        on_editor_call = {};
        return;
    }
    REQUIRE(editor);
    if (plugin_gone)
        port.disconnect();
    if (asked == 'd')
        raw->detach();
    else
        raw->invalidate();
    // A view whose plug-in is gone hears nothing of its press.
    CHECK(PressedView::cancels == (plugin_gone ? 0 : 1));
    CHECK((editor == nullptr) == (at == 'n' && !plugin_gone));
    on_editor_call = {};
}

TEST_CASE("A host resize that ends the session stops there",
          "[pulp-vellum][scripted-wiring][close-in-call]") {
    FactoryReset reset;
    ::vellum::view::PluginViewHost::set_factory(
        [](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            return std::make_unique<RecordingHost>();
        });
    pulp::state::StateStore store;
    Processor processor;
    pulp::vellum::EditorFactory<CalledRoot<false>> factory;
    auto session = pulp::format::ContractEditorSession::create(
        processor, store, factory, {},
        pulp::format::ContractEditorSession::IdleSource::host_driven);
    REQUIRE(session);
    on_editor_call = [&](char call) {
        if (call == 'z')
            session.reset();
    };
    std::uint32_t width = 320;
    std::uint32_t height = 200;
    bool snapped = false;
    CHECK_FALSE(session->set_host_size(width, height, snapped));
    CHECK(session == nullptr);
}

TEST_CASE("Scripted root logs its mode when it opens", "[pulp-vellum][scripted-wiring][log]") {
    FactoryReset reset;
    pulp::runtime::CaptureLogSink capture;
    pulp::runtime::ScopedLogSink scoped(capture);
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port(store);
    Context context(port);
    Processor processor;
    RecordingHost* host = nullptr;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            auto result = std::make_unique<RecordingHost>();
            host = result.get();
            return result;
        });
    using Root = pulp::vellum::detail::ScriptedEditorRoot<RecordingSession>;
    pulp::vellum::Editor<Root> editor(context, processor);
    REQUIRE(host);
    // A host test reads this line to tell the scripted editor from a
    // generated one. It is logged on attach, not at construction.
    CHECK_FALSE(capture.contains("mode=scripted"));
    const pulp::format::NativeParent parent{.kind = pulp::format::NativeParentKind::cocoa_view,
                                            .handle = host};
    REQUIRE(editor.attach(parent));
    CHECK(capture.contains("Vellum editor: opened 'recording session' (mode=scripted, gpu=true)"));
    editor.detach();
}

TEST_CASE("Scripted root tries a refused reload once per change and reports it once",
          "[pulp-vellum][scripted-wiring][reload]") {
    FactoryReset reset;
    pulp::runtime::CaptureLogSink capture;
    pulp::runtime::ScopedLogSink scoped(capture);
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port(store);
    Context context(port);
    Processor processor;
    processor.reloadable = true;
    RecordingHost* host = nullptr;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            auto result = std::make_unique<RecordingHost>();
            host = result.get();
            return result;
        });
    using Root = pulp::vellum::detail::ScriptedEditorRoot<RecordingSession>;
    pulp::vellum::Editor<Root> editor(context, processor);
    REQUIRE(host);
    const pulp::format::NativeParent parent{.kind = pulp::format::NativeParentKind::cocoa_view,
                                            .handle = host};
    REQUIRE(editor.attach(parent));
    const auto tick = [&] {
        for (int i = 0; i < 3; ++i)
            editor.idle();
    };
    const auto errors = [&] {
        int count = 0;
        for (const auto& entry : capture.records())
            count += entry.message.find("failed to reload: script refused") != std::string::npos;
        return count;
    };
    RecordingSession::reloads = 0;
    tick();
    CHECK(RecordingSession::reloads == 0);

    RecordingSession::reload_succeeds = false;
    processor.generation = 1;
    tick();
    CHECK(RecordingSession::reloads == 1);
    CHECK(errors() == 1);

    // The next change is tried again, and reported again if it is refused.
    processor.generation = 2;
    tick();
    CHECK(RecordingSession::reloads == 2);
    CHECK(errors() == 2);

    RecordingSession::reload_succeeds = true;
    processor.generation = 3;
    tick();
    CHECK(RecordingSession::reloads == 3);
    CHECK(errors() == 2);
    editor.detach();
}

TEST_CASE("Format-core prewarm reaches the Vellum scheduler with both payload lists",
          "[pulp-vellum][scripted-wiring][prewarm]") {
    // Referencing the public factory pulls the production registration object
    // out of its archive; the test must not install the scheduler itself.
    REQUIRE(pulp::vellum::scripted_editor_factory());
    pulp::format::detail::reset_editor_prewarm_requests_for_tests();
    prewarm_requests.clear();
    Processor processor;
    REQUIRE(pulp::format::request_editor_prewarm(processor));
    REQUIRE(prewarm_requests.size() == 1);
    CHECK(prewarm_requests[0].scripts == std::vector<std::string>{"first script", "second script"});
    CHECK(prewarm_requests[0].materialized_documents ==
          std::vector<std::string>{"first document", "second document"});
    CHECK_FALSE(pulp::format::request_editor_prewarm(processor));
    CHECK(prewarm_requests.size() == 1);
}

TEST_CASE("Hiding an editor returns its unused GPU memory", "[pulp-vellum][scripted-wiring]") {
    FactoryReset reset;
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port(store);
    Context context(port);
    Processor processor;
    RecordingHost* host = nullptr;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            auto result = std::make_unique<RecordingHost>();
            host = result.get();
            return result;
        });
    using Root = pulp::vellum::detail::ScriptedEditorRoot<RecordingSession>;
    pulp::vellum::Editor<Root> editor(context, processor);
    REQUIRE(host);
    pulp::format::Editor& contract = editor; // as CLAP's hide call reaches it
    contract.visibility_changed(true);
    CHECK(host->cache_releases == 0);
    contract.visibility_changed(false);
    CHECK(host->cache_releases == 1);
    editor.invalidate(); // no host any more
    contract.visibility_changed(false);
}

TEST_CASE("Scripted root preserves processor resize bounds and design viewport",
          "[pulp-vellum][scripted-wiring][sizing]") {
    FactoryReset reset;
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port(store);
    Context context(port);
    Processor processor;
    processor.sizing = {.preferred_width = 600,
                        .preferred_height = 400,
                        .min_width = 300,
                        .min_height = 200,
                        .max_width = 1200,
                        .max_height = 800,
                        .aspect_ratio = 1.5,
                        .design_width = 900,
                        .design_height = 600};
    RecordingHost* host = nullptr;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            auto result = std::make_unique<RecordingHost>();
            host = result.get();
            return result;
        });
    using Root = pulp::vellum::detail::ScriptedEditorRoot<RecordingSession>;
    pulp::vellum::Editor<Root> editor(context, processor);
    REQUIRE(host);
    CHECK(editor.size().width == 600);
    CHECK(editor.size().height == 400);
    const auto hints = editor.size_hints();
    CHECK(hints.min_width == 300);
    CHECK(hints.min_height == 200);
    CHECK(hints.max_width == 1200);
    CHECK(hints.max_height == 800);
    CHECK(hints.aspect_ratio == 1.5);
    CHECK(hints.design_width == 900);
    CHECK(hints.design_height == 600);
    CHECK(host->design_width == 900);
    CHECK(host->design_height == 600);
    CHECK(host->aspect_ratio == 1.5);
    REQUIRE(editor.set_size({150, 100, 1.0}));
    CHECK(editor.size().width == 300);
    CHECK(editor.size().height == 200);
    REQUIRE(editor.set_size({1800, 1200, 1.0}));
    CHECK(editor.size().width == 1200);
    CHECK(editor.size().height == 800);
}

namespace {

constexpr unsigned char kEmbeddedScript[] = "createLabel('status', 'embedded', '');\n";

// The binary-wide editor record a UI_SCRIPT target registers, plus the on-disk
// copy a dev build also records, cleared again when the case ends.
struct RegisteredEditorScript {
    pulp::test::ScopedTempDir dir{"pulp-vellum-scripted-assets"};
    std::string dev_path = (dir.path / "main.js").string();
    std::optional<std::string> saved_hot_reload;

    RegisteredEditorScript() {
        std::ofstream(dev_path) << "createLabel('status', 'disk', '');\n";
        if (const char* value = std::getenv("PULP_DEV_HOT_RELOAD"))
            saved_hot_reload = value;
        pulp::test::unset_env_var("PULP_DEV_HOT_RELOAD");
        pulp::format::EditorAssets assets;
        assets.script_path = dev_path.c_str();
        assets.script_name = "main.js";
        assets.script = kEmbeddedScript;
        assets.script_size = sizeof(kEmbeddedScript) - 1;
        pulp::format::register_editor_assets(assets);
        pulp::format::register_dev_hot_reload_env("PULP_DEV_HOT_RELOAD");
        RecordingSession::options.reset();
        RecordingSession::host_kind.clear();
    }
    ~RegisteredEditorScript() {
        pulp::format::reset_editor_assets_for_testing();
        pulp::format::reset_registry_for_testing();
        if (saved_hot_reload)
            pulp::test::set_env_var("PULP_DEV_HOT_RELOAD", saved_hot_reload->c_str());
        else
            pulp::test::unset_env_var("PULP_DEV_HOT_RELOAD");
    }
};

// Opens the scripted root the way a format adapter does and returns the
// options its script session was built with.
::vellum::view::ScriptedUiOptions open_scripted_root(Processor& processor,
                                                     pulp::format::EditorHostKind kind) {
    FactoryReset reset;
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port(store);
    Context context(port, kind);
    ::vellum::view::PluginViewHost::set_factory(
        [](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            return std::make_unique<RecordingHost>();
        });
    using Root = pulp::vellum::detail::ScriptedEditorRoot<RecordingSession>;
    pulp::vellum::Editor<Root> editor(context, processor);
    REQUIRE(RecordingSession::options);
    return *RecordingSession::options;
}

} // namespace

TEST_CASE("Scripted root evaluates the embedded script in a plug-in host",
          "[pulp-vellum][scripted-wiring][editor-assets]") {
    RegisteredEditorScript registered;
    Processor processor;
    const auto options = open_scripted_root(processor, pulp::format::EditorHostKind::plugin);
    CHECK(RecordingSession::host_kind == "plugin");
    CHECK(options.script_source == reinterpret_cast<const char*>(kEmbeddedScript));
    CHECK(options.script_name == "main.js");
    CHECK(options.script_path.empty());
    CHECK_FALSE(options.enable_hot_reload);
    CHECK(options.storage_identity == "test.vellum.scripted-wiring/main.js");
}

TEST_CASE("Scripted root reads the dev build's script file only when it hot reloads",
          "[pulp-vellum][scripted-wiring][editor-assets]") {
    RegisteredEditorScript registered;
    Processor processor;

    SECTION("the standalone app is the dev tool and always reloads") {
        const auto options =
            open_scripted_root(processor, pulp::format::EditorHostKind::standalone);
        CHECK(RecordingSession::host_kind == "standalone");
        CHECK(options.enable_hot_reload);
        CHECK(options.script_source.empty());
        CHECK(options.script_path == std::filesystem::path(registered.dev_path));
    }
    SECTION("a plug-in host reloads when the developer exports PULP_DEV_HOT_RELOAD") {
        REQUIRE(pulp::test::set_env_var("PULP_DEV_HOT_RELOAD", "1") == 0);
        const auto options = open_scripted_root(processor, pulp::format::EditorHostKind::plugin);
        CHECK(RecordingSession::host_kind == "plugin");
        CHECK(options.enable_hot_reload);
        CHECK(options.script_path == std::filesystem::path(registered.dev_path));
    }
    SECTION("a reloading editor keeps the embedded script once the file is gone") {
        std::filesystem::remove(registered.dev_path);
        const auto options =
            open_scripted_root(processor, pulp::format::EditorHostKind::standalone);
        CHECK(options.enable_hot_reload);
        CHECK(options.script_source == reinterpret_cast<const char*>(kEmbeddedScript));
        CHECK(options.script_path.empty());
    }
}

TEST_CASE("Scripted root opens the editor its own bundle entry registered",
          "[pulp-vellum][scripted-wiring][editor-assets]") {
    RegisteredEditorScript registered;
    const auto keyed_path = (registered.dir.path / "keyed.js").string();
    std::ofstream(keyed_path) << "createLabel('status', 'keyed', '');\n";
    pulp::format::register_plugin(pulp::format::PluginRegistration{
        .id = "test.vellum.keyed",
        .factory = nullptr,
        .ui_script = keyed_path.c_str(),
    });

    Processor keyed;
    keyed.bundle_id = "test.vellum.keyed";
    const auto keyed_options = open_scripted_root(keyed, pulp::format::EditorHostKind::plugin);
    CHECK(keyed_options.script_path == std::filesystem::path(keyed_path));
    CHECK(keyed_options.script_source.empty());

    // Another plug-in in the same image falls back to the binary-wide record.
    Processor other;
    other.bundle_id = "test.vellum.other";
    const auto other_options = open_scripted_root(other, pulp::format::EditorHostKind::plugin);
    CHECK(other_options.script_source == reinterpret_cast<const char*>(kEmbeddedScript));
    CHECK(other_options.storage_identity == "test.vellum.other/main.js");
}

TEST_CASE("A scripted editor whose script does not load opens no editor",
          "[pulp-vellum][scripted-wiring][editor-open]") {
    FactoryReset reset;
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port(store);
    Context context(port);
    Processor processor;
    int hosts_created = 0;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            ++hosts_created;
            return std::make_unique<RecordingHost>();
        });
    using Root = pulp::vellum::detail::ScriptedEditorRoot<RecordingSession>;
    pulp::vellum::EditorFactory<Root> factory;

    RecordingSession::load_succeeds = false;
    auto failed = factory.create(processor, context, pulp::format::EditorRole::editor);
    RecordingSession::load_succeeds = true;
    CHECK(failed == nullptr);
    CHECK(hosts_created == 0);

    auto opened = factory.create(processor, context, pulp::format::EditorRole::editor);
    CHECK(opened != nullptr);
    CHECK(hosts_created == 1);
}

// pulp::vellum::Editor's first-frame settle: attach presents and returns, and
// one main-thread task then evaluates the root's pending document, runs its
// settle rounds back to back and presents again. A recording host stands in
// for Vellum's, and a recording dispatcher backend holds the task until the
// test runs it.
namespace {

class SettleProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor descriptor;
        descriptor.bundle_id = "test.vellum.first-frame-settle";
        descriptor.name = "First-frame settle";
        return descriptor;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
};

class SettleContext final : public pulp::format::EditorContext {
  public:
    explicit SettleContext(pulp::format::ParamPort& port) : port_(port) {}
    pulp::format::ParamPort& params() override {
        return port_;
    }
    pulp::format::VisualPort* visuals() override {
        return nullptr;
    }
    bool request_resize(const pulp::format::EditorSize&) override {
        return false;
    }
    bool host_action(const pulp::format::HostActionRequest&) override {
        return false;
    }
    pulp::format::EditorHostKind host_kind() const override {
        return pulp::format::EditorHostKind::plugin;
    }

  private:
    pulp::format::ParamPort& port_;
};

// A document that is pending at attach and owes `rounds_owed` settle rounds
// once evaluated. Every call is counted, so a test can tell what ran when.
class SettleSession final : public ::vellum::view::ScriptedEditorSession {
  public:
    bool pending = true;
    int rounds_owed = 3;
    int loads = 0;
    int polls = 0;
    bool document_load_pending() const noexcept override {
        return pending;
    }
    bool borrows_root(const ::vellum::view::View&) const noexcept override {
        return false;
    }
    int evaluated_on_poll = 0;
    bool load_ok = true;
    // Run inside complete_pending_load() and poll(): script that closes the
    // editor or swaps the session.
    std::function<void()> on_load;
    std::function<void()> on_poll;
    // As ScriptedUiSession: a poll evaluates a deferred document, and each
    // later poll serves one settle round.
    bool poll(std::string* = nullptr) override {
        ++polls;
        if (on_poll)
            on_poll();
        if (pending) {
            pending = false;
            ++evaluated_on_poll;
        } else if (rounds_owed > 0) {
            --rounds_owed;
        }
        return true;
    }
    bool settling() const noexcept override {
        return !pending && rounds_owed > 0;
    }
    bool complete_pending_load(std::string* error = nullptr) override {
        ++loads;
        pending = false;
        if (on_load)
            on_load();
        if (!load_ok && error)
            *error = "document threw";
        return load_ok;
    }
    void release_root() noexcept override {}
    void set_host_kind(std::string) override {}
    void attach_gpu_surface(::vellum::render::GpuSurface*) override {}
};

SettleSession* g_session = nullptr; // the session the next root offers
int g_idle_calls = 0;

class SettleRoot final : public ::vellum::view::View {
  public:
    SettleRoot(pulp::vellum::EditorEnv&, pulp::format::Processor&) {}
    pulp::format::ViewSize editor_view_size() const {
        return {};
    }
    void editor_opened() {}
    void editor_idle() {
        ++g_idle_calls;
        if (g_session != nullptr)
            (void)g_session->poll();
    }
    void editor_closing() {}
    ::vellum::view::ScriptedEditorSession* editor_first_frame_session() {
        return g_session;
    }
};

// A root with the session hook and an idle hook, but no editor_opened().
class SettleSessionOnlyRoot final : public ::vellum::view::View {
  public:
    SettleSessionOnlyRoot(pulp::vellum::EditorEnv&, pulp::format::Processor&) {}
    pulp::format::ViewSize editor_view_size() const {
        return {};
    }
    void editor_idle() {
        ++g_idle_calls;
        if (g_session != nullptr)
            (void)g_session->poll();
    }
    ::vellum::view::ScriptedEditorSession* editor_first_frame_session() {
        return g_session;
    }
};

// A root that defers its presentation until its document has settled.
class SettleDeferredRoot final : public ::vellum::view::View {
  public:
    SettleDeferredRoot(pulp::vellum::EditorEnv&, pulp::format::Processor&) {}
    pulp::format::ViewSize editor_view_size() const {
        return {};
    }
    void editor_opened() {}
    void editor_idle() {
        ++g_idle_calls;
        if (g_session != nullptr)
            (void)g_session->poll();
    }
    bool editor_defers_presentation() const {
        return true;
    }
    bool editor_content_ready() const {
        return g_session != nullptr && !g_session->document_load_pending() &&
               !g_session->settling();
    }
    ::vellum::view::ScriptedEditorSession* editor_first_frame_session() {
        return g_session;
    }
};

// A root painted on the CPU that also offers its session.
class SettleCpuRoot final : public ::vellum::view::View {
  public:
    SettleCpuRoot(pulp::vellum::EditorEnv&, pulp::format::Processor&) {}
    pulp::format::ViewSize editor_view_size() const {
        return {};
    }
    static bool editor_paints_on_cpu() {
        return true;
    }
    void editor_opened() {}
    void editor_idle() {
        ++g_idle_calls;
        if (g_session != nullptr)
            (void)g_session->poll();
    }
    ::vellum::view::ScriptedEditorSession* editor_first_frame_session() {
        return g_session;
    }
};

class SettleHost final : public ::vellum::view::PluginViewHost {
  public:
    ::vellum::view::NativeViewHandle native_handle() override {
        return this;
    }
    void attach_to_parent(::vellum::view::NativeViewHandle parent) override {
        attached = parent == this;
    }
    bool is_attached() const noexcept override {
        return attached;
    }
    void detach() override {
        attached = false;
    }
    void repaint() override {}
    void set_size(uint32_t, uint32_t) override {}
    Size get_size() const override {
        return {};
    }
    bool present_first_frame() override {
        ++presents;
        session_settled_at_present.push_back(g_session == nullptr || !g_session->settling());
        return true;
    }
    void resume_presentation() override {
        ++resumes;
    }
    bool attached = false;
    int presents = 0;
    int resumes = 0;
    std::vector<bool> session_settled_at_present;
};

// Holds main-thread tasks until the test runs them.
struct SettleQueuedBackend {
    std::vector<pulp::events::Task> tasks;
    pulp::events::MainThreadDispatcher::Token token = 0;
    explicit SettleQueuedBackend(bool install = true) {
        if (!install)
            return;
        pulp::events::MainThreadDispatcher::Backend backend;
        backend.post = [this](pulp::events::Task task) {
            tasks.push_back(std::move(task));
            return true;
        };
        backend.is_main_thread = [] { return true; };
        token = pulp::events::MainThreadDispatcher::register_backend(std::move(backend));
    }
    ~SettleQueuedBackend() {
        if (token != 0)
            pulp::events::MainThreadDispatcher::unregister_backend(token);
    }
    void run_all() {
        auto pending = std::move(tasks);
        tasks.clear();
        for (auto& task : pending)
            task();
    }
};

struct SettleFixture {
    SettleFixture() {
        ::vellum::view::PluginViewHost::set_factory(
            [this](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options& options) {
                auto result = std::make_unique<SettleHost>();
                host = result.get();
                use_gpu = options.use_gpu;
                defer_presentation = options.defer_presentation;
                return result;
            });
        g_idle_calls = 0;
    }
    ~SettleFixture() {
        ::vellum::view::PluginViewHost::clear_factory();
        g_session = nullptr;
    }
    pulp::format::NativeParent parent() const {
        return {.kind = pulp::format::NativeParentKind::cocoa_view, .handle = host};
    }
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port{store};
    SettleContext context{port};
    SettleProcessor processor;
    SettleHost* host = nullptr;
    bool use_gpu = true;
    bool defer_presentation = false;
};

} // namespace

TEST_CASE("attach returns before the document settles; one main-thread task settles it",
          "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend backend;
    SettleSession session;
    g_session = &session;
    pulp::vellum::Editor<SettleRoot> editor(f.context, f.processor);
    REQUIRE(f.host != nullptr);
    REQUIRE(editor.attach(f.parent()));
    // Attach did not evaluate the document, and left the open's only frame to
    // the settle task.
    CHECK(f.host->presents == 0);
    CHECK(session.loads == 0);
    REQUIRE(backend.tasks.size() == 1);

    backend.run_all();
    // The task evaluated the document, ran its three rounds back to back, and
    // presented the settled document.
    CHECK(session.loads == 1);
    CHECK(session.rounds_owed == 0);
    CHECK(g_idle_calls == 3);
    CHECK(f.host->presents == 1);
    // Every frame the open presented showed the settled document.
    CHECK(f.host->session_settled_at_present.back());
    REQUIRE(f.host->session_settled_at_present.size() == 1);
    CHECK(backend.tasks.empty());
    editor.detach();
}

TEST_CASE("a settled document queues no first-frame settle", "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend backend;
    SettleSession session;
    session.pending = false;
    session.rounds_owed = 0;
    g_session = &session;
    pulp::vellum::Editor<SettleRoot> editor(f.context, f.processor);
    REQUIRE(editor.attach(f.parent()));
    CHECK(f.host->presents == 1);
    CHECK(backend.tasks.empty());
    editor.detach();
}

TEST_CASE("a settle queued for an attach that ended does not run on the next attach",
          "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend backend;
    SettleSession session;
    g_session = &session;
    pulp::vellum::Editor<SettleRoot> editor(f.context, f.processor);
    REQUIRE(editor.attach(f.parent()));
    REQUIRE(backend.tasks.size() == 1);
    editor.detach();
    // The first attach's task is still queued when the editor attaches again.
    REQUIRE(editor.attach(f.parent()));
    REQUIRE(backend.tasks.size() == 2);
    backend.run_all();
    // Only the second attach's task settled and presented: had the first one
    // run on the live attachment, the second would present again.
    CHECK(session.loads == 1);
    CHECK(g_idle_calls == 3);
    CHECK(f.host->presents == 1);
    CHECK(f.host->session_settled_at_present.back());
    editor.detach();
}

TEST_CASE("a destroyed editor is not touched by its queued settle",
          "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend backend;
    SettleSession session;
    g_session = &session;
    {
        pulp::vellum::Editor<SettleRoot> editor(f.context, f.processor);
        REQUIRE(editor.attach(f.parent()));
        REQUIRE(backend.tasks.size() == 1);
    }
    backend.run_all();
    CHECK(session.loads == 0);
    CHECK(g_idle_calls == 0);
}

TEST_CASE("a root that offers only the session hook is settled too",
          "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend backend;
    SettleSession session;
    g_session = &session;
    pulp::vellum::Editor<SettleSessionOnlyRoot> editor(f.context, f.processor);
    REQUIRE(editor.attach(f.parent()));
    // No editor_opened(): the host painted when it parented the view, and the
    // settle is still queued.
    CHECK(f.host->presents == 0);
    REQUIRE(backend.tasks.size() == 1);
    backend.run_all();
    CHECK(session.loads == 1);
    CHECK(session.rounds_owed == 0);
    CHECK(f.host->presents == 1);
    CHECK(f.host->session_settled_at_present.back());
    editor.detach();
}

TEST_CASE("a root that defers presentation is settled, and its gate presents it",
          "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend backend;
    SettleSession session;
    g_session = &session;
    pulp::vellum::Editor<SettleDeferredRoot> editor(f.context, f.processor);
    CHECK(f.defer_presentation);
    REQUIRE(editor.attach(f.parent()));
    // Not ready at attach: nothing presented, presentation still held.
    CHECK(f.host->presents == 0);
    CHECK(f.host->resumes == 0);
    REQUIRE(backend.tasks.size() == 1);
    backend.run_all();
    // The settle made the content ready; the gate, not the settle, showed it.
    CHECK(session.loads == 1);
    CHECK(session.rounds_owed == 0);
    CHECK(f.host->resumes == 1);
    CHECK(f.host->presents == 0);
    editor.detach();
}

TEST_CASE("a root that paints on the CPU is settled on its CPU host",
          "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend backend;
    SettleSession session;
    g_session = &session;
    pulp::vellum::Editor<SettleCpuRoot> editor(f.context, f.processor);
    CHECK_FALSE(f.use_gpu);
    REQUIRE(editor.attach(f.parent()));
    CHECK(f.host->presents == 0);
    REQUIRE(backend.tasks.size() == 1);
    backend.run_all();
    CHECK(session.loads == 1);
    CHECK(session.rounds_owed == 0);
    CHECK(f.host->presents == 1);
    CHECK(f.host->session_settled_at_present.back());
    editor.detach();
}

// Attach left the open's frame to the settle task, so every way the task can
// end while the editor is still attached presents exactly once.
TEST_CASE("the settle task presents the open however the settle ends",
          "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend backend;
    SettleSession session;
    SettleSession other;
    other.pending = false;
    other.rounds_owed = 0;
    g_session = &session;
    pulp::vellum::Editor<SettleRoot> editor(f.context, f.processor);
    REQUIRE(editor.attach(f.parent()));
    REQUIRE(f.host->presents == 0);
    REQUIRE(backend.tasks.size() == 1);

    SECTION("the root holds no session by the time the task runs") {
        g_session = nullptr;
    }
    SECTION("the root's session was replaced before the task runs") {
        g_session = &other;
    }
    SECTION("evaluating the document replaces the session") {
        session.on_load = [&] { g_session = &other; };
    }
    SECTION("the document fails to load") {
        session.load_ok = false;
    }
    SECTION("the document settled before the task runs") {
        session.pending = false;
        session.rounds_owed = 0;
    }
    backend.run_all();
    CHECK(f.host->presents == 1);
    editor.detach();
}

TEST_CASE("an editor closed by its own settle round is not presented",
          "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend backend;
    SettleSession session;
    g_session = &session;
    pulp::vellum::Editor<SettleRoot> editor(f.context, f.processor);
    REQUIRE(editor.attach(f.parent()));
    session.on_poll = [&] { editor.detach(); };
    backend.run_all();
    CHECK(session.loads == 1);
    CHECK(session.polls == 1);
    CHECK(f.host->presents == 0);
}

TEST_CASE("without a main-thread backend the open keeps the idle-driven settle",
          "[pulp-vellum][first-frame][editor]") {
    SettleFixture f;
    SettleQueuedBackend none(/*install=*/false);
    REQUIRE_FALSE(pulp::events::MainThreadDispatcher::has_backend());
    SettleSession session;
    g_session = &session;
    pulp::vellum::Editor<SettleRoot> editor(f.context, f.processor);
    REQUIRE(editor.attach(f.parent()));
    // One open frame either way: attach's own, or, with the attach present
    // skipped, the one attach falls back to when it cannot queue the settle.
    CHECK(f.host->presents == 1);
    CHECK(session.loads == 0);
    // The idle tick then evaluates the document and settles it.
    for (int i = 0; i < 5; ++i)
        editor.idle();
    CHECK(session.evaluated_on_poll == 1);
    CHECK_FALSE(session.document_load_pending());
    CHECK(session.rounds_owed == 0);
    editor.detach();
}
