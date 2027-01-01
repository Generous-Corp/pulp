// First, so this file proves the header compiles on its own, as a generated
// editor package includes it.
#include <pulp/runtime/interaction_event.hpp>
#include <pulp/runtime/interaction_router.hpp>
#include <pulp/vellum/auto_ui.hpp>
#include <pulp/vellum/detail/view_automation.hpp>
#include <pulp/vellum/editor.hpp>
#include <pulp/vellum/interaction_adapter.hpp>
#include <pulp/vellum/view_editor.hpp>
#include "tpl_effect_view.hpp"
#include "tpl_instrument_view.hpp"

#include <catch2/catch_approx.hpp>
#include <choc/text/choc_JSON.h>
#include <catch2/catch_test_macros.hpp>

#include <pulp/dataplane/value_channel_set.hpp>
#include <pulp/dataplane/value_source.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/editor_host.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/runtime/log_sink.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/runtime/trace_session.hpp>
#include <pulp/state/store.hpp>

#include <vellum/graphics/dawn_bootstrap.hpp>
#include <vellum/value/param_model.hpp>
#include <vellum/view/plugin_view_host.hpp>
#include <vellum/view/ui_components.hpp>
#include <vellum/view/view.hpp>
#include <vellum/view/widgets.hpp>
#if defined(PULP_TEST_VELLUM_SCRIPTED_UI)
#include <vellum/view/pointer_dispatch.hpp>
#include <vellum/view/scripted_ui.hpp>
#include <vellum/view/widgets.hpp>
#endif

#if defined(PULP_TEST_VELLUM_SCRIPTED_EDITOR)
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/editor_assets.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/vellum/scripted_editor.hpp>
#endif

#if defined(PULP_TEST_VELLUM_SCRIPTED_AUDIO)
#include <pulp/vellum_audio/audio_widgets.hpp>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <span>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Context final : public pulp::format::EditorContext {
  public:
    explicit Context(pulp::format::ParamPort& params, pulp::format::VisualPort* visuals = nullptr)
        : params_(params), visuals_(visuals) {}
    pulp::format::ParamPort& params() override {
        return params_;
    }
    pulp::format::VisualPort* visuals() override {
        return visuals_;
    }
    bool request_resize(const pulp::format::EditorSize& size) override {
        ++resize_requests;
        requested_size = size;
        return accept_resize;
    }
    bool host_action(const pulp::format::HostActionRequest&) override {
        return false;
    }
    pulp::format::EditorHostKind host_kind() const override {
        return pulp::format::EditorHostKind::plugin;
    }
    void* query_extension(std::string_view id) override {
        if (offscreen && id == pulp::format::editor_offscreen_extension_id)
            return this;
        return nullptr;
    }

    int resize_requests = 0;
    pulp::format::EditorSize requested_size;
    bool accept_resize = false;
    /// Answer the offscreen extension, as a host that never shows the window.
    bool offscreen = false;

  private:
    pulp::format::ParamPort& params_;
    pulp::format::VisualPort* visuals_;
};

class Processor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    bool supports_editor_reload() const override {
        return reloadable;
    }
    std::uint64_t editor_reload_generation() const override {
        return generation;
    }

    bool reloadable = false;
    std::uint64_t generation = 0;
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    std::optional<std::uint32_t> editor_background() const override {
        return background;
    }

    std::optional<std::uint32_t> background;
};

class TestView final : public ::vellum::view::View {
  public:
    explicit TestView(pulp::vellum::EditorEnv& env) {
        auto gain = env.params.resolve("Gain");
        subscription_ =
            env.params.subscribe([this, gain](::vellum::value::ParamHandle handle, double value) {
                if (handle == gain)
                    observed = value;
            });
    }

    double observed = -1.0;

  private:
    ::vellum::value::Subscription subscription_;
};

class Fixture {
  public:
    pulp::state::StateStore store;
    std::unique_ptr<pulp::format::StateStoreParamPort> port;
    std::unique_ptr<pulp::vellum::ParamPortModel> model;

    Fixture() {
        pulp::state::ParamInfo info;
        info.id = 1;
        info.name = "Gain";
        info.range = {0.0f, 1.0f, 0.5f};
        store.add_parameter(info);
        port = std::make_unique<pulp::format::StateStoreParamPort>(store);
        model = std::make_unique<pulp::vellum::ParamPortModel>(*port);
    }
};

class StubHost final : public ::vellum::view::PluginViewHost {
  public:
    explicit StubHost(Size size = {}) : size_(size) {}

    ::vellum::view::NativeViewHandle native_handle() override {
        return this;
    }
    void attach_to_parent(::vellum::view::NativeViewHandle parent) override {
        attached_ = parent == this;
    }
    bool is_attached() const noexcept override {
        return attached_;
    }
    void detach() override {
        attached_ = false;
    }
    void repaint() override {
        ++repaint_calls;
    }
    bool present_first_frame() override {
        ++present_first_frame_calls;
        return present_first_frame_result;
    }
    std::vector<std::uint8_t> capture_back_buffer_png() override {
        ++capture_back_buffer_calls;
        return capture_bytes;
    }
    void set_size(uint32_t width, uint32_t height) override {
        size_ = {width, height};
    }
    Size get_size() const override {
        return size_;
    }
    void set_design_viewport(float width, float height) override {
        ++design_viewport_calls;
        design_width = width;
        design_height = height;
    }
    void set_fixed_aspect_ratio(float ratio) override {
        ++fixed_aspect_calls;
        aspect_ratio = ratio;
    }
    void resume_presentation() {
        ++resume_presentation_calls;
        if constexpr (requires(PluginViewHost& host) { host.resume_presentation(); })
            PluginViewHost::resume_presentation();
    }
    bool presentation_allowed() const noexcept {
        if constexpr (requires(const StubHost& host) { host.root_presentation_allowed(); })
            return root_presentation_allowed();
        return true;
    }

    // The callback may destroy this host, so nothing here follows it.
    void advance_frame(double timestamp_seconds) override {
        frame_times.push_back(timestamp_seconds);
        repaints_at_frame = repaint_calls;
        if (const auto callback = on_advance_frame)
            callback();
    }

    std::vector<double> frame_times;
    int repaints_at_frame = 0;
    std::function<void()> on_advance_frame;
    int resume_presentation_calls = 0;
    int design_viewport_calls = 0;
    int fixed_aspect_calls = 0;
    int repaint_calls = 0;
    int present_first_frame_calls = 0;
    int capture_back_buffer_calls = 0;
    bool present_first_frame_result = true;
    std::vector<std::uint8_t> capture_bytes = {0x89, 'P', 'N', 'G'};
    float design_width = 0;
    float design_height = 0;
    float aspect_ratio = 0;

  private:
    Size size_;
    bool attached_ = false;
};

// Records which host the root points at when its host starts being destroyed.
class RecordingHost final : public ::vellum::view::PluginViewHost {
  public:
    RecordingHost(::vellum::view::View& root, ::vellum::view::PluginViewHost** seen)
        : root_(root), seen_(seen) {}
    ~RecordingHost() override {
        *seen_ = root_.plugin_view_host();
    }
    ::vellum::view::NativeViewHandle native_handle() override {
        return this;
    }
    void attach_to_parent(::vellum::view::NativeViewHandle) override {}
    void detach() override {}
    void repaint() override {}
    void set_size(uint32_t, uint32_t) override {}
    Size get_size() const override {
        return {};
    }

  private:
    ::vellum::view::View& root_;
    ::vellum::view::PluginViewHost** seen_;
};

class EmptyView final : public ::vellum::view::View {
  public:
    explicit EmptyView(pulp::vellum::EditorEnv&) {}
};

// A root drawn only in 2D, which asks to be painted on the CPU.
class CpuPaintView final : public ::vellum::view::View {
  public:
    explicit CpuPaintView(pulp::vellum::EditorEnv&) {}
    static bool editor_paints_on_cpu() {
        return true;
    }
};

// Counts the editor's idle ticks and records the bounds it was laid out to.
int g_idle_ticks = 0;
float g_idle_width = 0.0f;
float g_idle_height = 0.0f;

class IdleProbeView final : public ::vellum::view::View {
  public:
    explicit IdleProbeView(pulp::vellum::EditorEnv&) {}
    void editor_idle() {
        ++g_idle_ticks;
        g_idle_width = bounds().width;
        g_idle_height = bounds().height;
    }
};

// Clears any factory a test registers, even when an assertion stops it early.
struct FactoryReset {
    ~FactoryReset() {
        ::vellum::view::PluginViewHost::clear_factory();
    }
};

struct LifecycleProbe {
    int opens = 0;
    int closes = 0;
    int ticks = 0;
    bool host_attached_at_open = false;
    bool host_attached_at_close = false;
    int presents_at_open = -1;
};

class HookView : public ::vellum::view::View {
  public:
    explicit HookView(pulp::vellum::EditorEnv& env) : env(env) {}
    HookView(pulp::vellum::EditorEnv& env, pulp::format::Processor& processor)
        : env(env), processor(&processor) {}

    static pulp::format::EditorSize preferred_editor_size() {
        return {532, 316, 1.0};
    }

    void editor_opened() {
        ++lifecycle->opens;
        lifecycle->host_attached_at_open = plugin_view_host()->is_attached();
        if (auto* stub = dynamic_cast<StubHost*>(plugin_view_host()))
            lifecycle->presents_at_open = stub->present_first_frame_calls;
    }
    void editor_closing() {
        ++lifecycle->closes;
        lifecycle->host_attached_at_close = plugin_view_host()->is_attached();
    }
    void editor_idle() {
        ++lifecycle->ticks;
    }

    pulp::vellum::EditorEnv& env;
    pulp::format::Processor* processor = nullptr;
    LifecycleProbe* lifecycle = nullptr;
};

template <bool HasDesign = true> class SizedHookView final : public HookView {
  public:
    using HookView::HookView;

    pulp::format::ViewSize editor_view_size() const {
        return {.preferred_width = 990,
                .preferred_height = 645,
                .min_width = 792,
                .min_height = 516,
                .max_width = 2640,
                .max_height = 1720,
                .aspect_ratio = 1320.0 / 860,
                .design_width = HasDesign ? 1320u : 0u,
                .design_height = HasDesign ? 860u : 0u};
    }
};

template <typename Root = HookView> struct HookFixture {
    using PluginViewHost = ::vellum::view::PluginViewHost;

    FactoryReset reset;
    Fixture fixture;
    Context context{*fixture.port};
    Processor processor;
    LifecycleProbe lifecycle;
    Root* root = nullptr;
    StubHost* host = nullptr;
    std::unique_ptr<pulp::format::Editor> editor;

    explicit HookFixture(pulp::format::VisualPort* visuals = nullptr)
        : context(*fixture.port, visuals) {
        PluginViewHost::set_factory(
            [this](::vellum::view::View& view, const PluginViewHost::Options& options) {
                root = &static_cast<Root&>(view);
                root->lifecycle = &lifecycle;
                auto stub = std::make_unique<StubHost>(options.size);
                host = stub.get();
                return stub;
            });
        pulp::vellum::EditorFactory<Root> factory;
        editor = factory.create(processor, context, pulp::format::EditorRole::editor);
        REQUIRE(host != nullptr);
    }

    pulp::format::NativeParent parent() const {
        return {.kind = pulp::format::NativeParentKind::cocoa_view, .handle = host};
    }
};

} // namespace

TEST_CASE("Vellum editor reports a Dawn bootstrap failure on attach",
          "[pulp-vellum][.bootstrap-failure]") {
    using namespace ::vellum::graphics;
    const DawnBootstrap incompatible{
        .abi_version = kDawnBootstrapAbiVersion,
        .callback = +[](const DawnBootstrapRequest&, void*,
                        std::string*) { return DawnBootstrapResult::ready; },
    };
    // This registration owns the process, so CTest runs this case on its own.
    REQUIRE(register_dawn_bootstrap(incompatible, "test-incompatible-revision", nullptr));
    std::string reason;
    REQUIRE_FALSE(::vellum::app_host::register_native_dawn_bootstrap(&reason));
    REQUIRE_FALSE(reason.empty());

    pulp::runtime::CaptureLogSink capture;
    pulp::runtime::ScopedLogSink log(capture.sink());
    FactoryReset reset;
    int hosts_created = 0;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options&) {
            ++hosts_created;
            return std::make_unique<StubHost>();
        });
    Fixture fixture;
    Context context(*fixture.port);
    Processor processor;
    pulp::vellum::EditorFactory<EmptyView> factory;
    for (int i = 0; i < 2; ++i) {
        auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
        REQUIRE(editor);
        CHECK_FALSE(editor->attach({.kind = pulp::format::NativeParentKind::none}));
        CHECK_FALSE(editor->attach(
            {.kind = pulp::format::NativeParentKind::cocoa_view, .handle = &context}));
        const auto attach_error = []<typename Editor>(const Editor& failed) -> std::string_view {
            if constexpr (requires { failed.attach_error(); })
                return failed.attach_error();
            return {};
        };
        CHECK(attach_error(*editor) == reason);
    }
    CHECK(hosts_created == 0);
    const auto errors = capture.records_at_least(pulp::runtime::LogLevel::Error);
    REQUIRE(errors.size() == 1);
    CHECK(errors.front().message.find(reason) != std::string::npos);

    // A root painted on the CPU needs no Dawn proc table, so the same refused
    // bootstrap does not stop it from opening.
    pulp::vellum::EditorFactory<CpuPaintView> cpu_factory;
    auto cpu_editor = cpu_factory.create(processor, context, pulp::format::EditorRole::editor);
    REQUIRE(cpu_editor);
    CHECK(hosts_created == 1);
}

TEST_CASE("A Vellum root that paints on the CPU gets a host with no GPU", "[pulp-vellum][editor]") {
    FactoryReset reset;
    std::optional<bool> use_gpu;
    std::optional<bool> root_requires_gpu;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View& root, const ::vellum::view::PluginViewHost::Options& options) {
            use_gpu = options.use_gpu;
            root_requires_gpu = root.requires_gpu_host();
            return std::make_unique<StubHost>();
        });
    Fixture fixture;
    Context context(*fixture.port);
    Processor processor;

    SECTION("the CPU root") {
        pulp::vellum::EditorFactory<CpuPaintView> factory;
        auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
        REQUIRE(editor);
        REQUIRE(use_gpu.has_value());
        CHECK_FALSE(*use_gpu);
        CHECK_FALSE(*root_requires_gpu);
    }
    SECTION("a root without the opt-in keeps the GPU host") {
        pulp::vellum::EditorFactory<EmptyView> factory;
        auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
        REQUIRE(editor);
        REQUIRE(use_gpu.has_value());
        CHECK(*use_gpu);
        CHECK(*root_requires_gpu);
    }
}

TEST_CASE("Vellum editor factory supports editor and inspector roles", "[pulp-vellum][editor]") {
    Fixture fixture;
    Context context(*fixture.port);
    Processor processor;
    pulp::vellum::EditorFactory<TestView> factory;

    REQUIRE(factory.supports(pulp::format::EditorRole::editor));
    REQUIRE(factory.supports(pulp::format::EditorRole::inspector));
    REQUIRE_FALSE(factory.supports(pulp::format::EditorRole::settings));
    REQUIRE(factory.create(processor, context, pulp::format::EditorRole::settings) == nullptr);

    auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
    REQUIRE(editor);
    CHECK(editor->size().width == 400);
    CHECK(editor->size().height == 300);
    REQUIRE(editor->attach({.kind = pulp::format::NativeParentKind::none}));
    REQUIRE(editor->size_hints().preferred_width == editor->size().width);
    REQUIRE(editor->size_hints().preferred_height == editor->size().height);
    REQUIRE(editor->set_size({640, 480, 2.0}));
    CHECK(editor->size().width == 640);
    CHECK(editor->size().height == 480);
    CHECK(editor->size_hints().preferred_width == 640);
    CHECK(editor->size_hints().preferred_height == 480);

    editor->invalidate();
    editor.reset();
}

TEST_CASE("Vellum editor attaches to an X11 parent by its window id", "[pulp-vellum][editor]") {
    using pulp::format::NativeParentKind;
    FactoryReset reset;
    StubHost* host = nullptr;
    ::vellum::view::PluginViewHost::set_factory(
        [&](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options& options) {
            auto stub = std::make_unique<StubHost>(options.size);
            host = stub.get();
            return stub;
        });
    Fixture fixture;
    Context context(*fixture.port);
    Processor processor;
    pulp::vellum::EditorFactory<EmptyView> factory;
    auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
    REQUIRE(editor);
    REQUIRE(host != nullptr);
    REQUIRE(editor->supports_parent(NativeParentKind::x11_window));

    // StubHost attaches only to its own address, so that address stands in for
    // the window id. Id 0 is no window, whatever the unused handle holds.
    CHECK_FALSE(editor->attach({.kind = NativeParentKind::x11_window}));
    CHECK_FALSE(editor->attach({.kind = NativeParentKind::x11_window, .handle = host}));
    CHECK_FALSE(host->is_attached());
    // The other kinds still need a handle; an id does not replace it.
    const auto id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(host));
    CHECK_FALSE(editor->attach({.kind = NativeParentKind::win32_window, .window_id = id}));
    CHECK_FALSE(host->is_attached());

    CHECK(editor->attach({.kind = NativeParentKind::x11_window, .window_id = id}));
    CHECK(host->is_attached());
    editor->detach();
    CHECK_FALSE(host->is_attached());
}

TEST_CASE("Vellum view observes a bridged parameter after the UI pump", "[pulp-vellum][editor]") {
    Fixture fixture;
    Context context(*fixture.port);
    pulp::vellum::EditorEnv env{context, *fixture.model};
    TestView view(env);

    fixture.store.set_value_rt(1, 0.75f);
    fixture.store.pump_listeners();
    fixture.store.reconcile_restore_listeners();
    REQUIRE(view.observed == 0.75);
}

TEST_CASE("PluginViewHost::create() gives a Vellum view a native editor host",
          "[pulp-vellum][editor][host]") {
    using ::vellum::view::PluginViewHost;
    ::vellum::view::View root;
    PluginViewHost::Options options;
    options.size = {320, 200};
    options.use_gpu = true;
    REQUIRE(pulp::vellum::register_editor_dawn_bootstrap("com.pulp.test-vellum"));
    auto host = PluginViewHost::create(root, options);

    REQUIRE(host != nullptr);
    CHECK(root.plugin_view_host() == host.get());
    CHECK(host->native_handle() != nullptr);
    CHECK(host->is_gpu_backed());
    CHECK(host->get_size().width == 320);
    CHECK(host->get_size().height == 200);
    host->set_size(640, 480);
    CHECK(host->get_size().width == 640);
    CHECK(host->get_size().height == 480);
    // The host paints the tree into its layer before it is ever shown.
    CHECK(host->present_first_frame());
    CHECK_FALSE(host->capture_back_buffer_png().empty());

    // A second host is a native parent the first can attach to.
    ::vellum::view::View parent_root;
    auto parent = PluginViewHost::create(parent_root, PluginViewHost::Size{800, 600});
    REQUIRE(parent != nullptr);
    CHECK_FALSE(host->is_attached());
    CHECK(host->try_attach_to_parent(parent->native_handle()));
    host->detach();
    CHECK_FALSE(host->is_attached());

    host.reset();
    CHECK(root.plugin_view_host() == nullptr);
}

TEST_CASE("A registered PluginViewHost factory wins over the platform host",
          "[pulp-vellum][editor][host]") {
    using ::vellum::view::PluginViewHost;
    FactoryReset reset;
    StubHost* made = nullptr;
    PluginViewHost::set_factory([&made](::vellum::view::View&, const PluginViewHost::Options&) {
        auto stub = std::make_unique<StubHost>();
        made = stub.get();
        return std::unique_ptr<PluginViewHost>(std::move(stub));
    });
    REQUIRE(PluginViewHost::has_factory());

    ::vellum::view::View root;
    auto host = PluginViewHost::create(root, PluginViewHost::Size{100, 100});
    REQUIRE(host != nullptr);
    CHECK(host.get() == made);
    CHECK(root.plugin_view_host() == made);

    PluginViewHost::clear_factory();
    CHECK_FALSE(PluginViewHost::has_factory());
}

TEST_CASE("A Vellum editor attaches to a native parent view", "[pulp-vellum][editor][host]") {
#if !defined(__APPLE__)
    SKIP("Vellum's SDK ships its GPU plug-in view host on macOS only");
#endif
    Fixture fixture;
    Context context(*fixture.port);
    Processor processor;
    pulp::vellum::EditorFactory<TestView> factory;
    auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
    REQUIRE(editor);

    ::vellum::view::View parent_root;
    auto parent = ::vellum::view::PluginViewHost::create(
        parent_root, ::vellum::view::PluginViewHost::Size{800, 600});
    REQUIRE(parent != nullptr);
    CHECK(editor->attach(
        {.kind = pulp::format::NativeParentKind::cocoa_view, .handle = parent->native_handle()}));
    editor->detach();
    editor->invalidate();
}

TEST_CASE("A Vellum editor clears the root's host pointer before freeing the host",
          "[pulp-vellum][editor][host]") {
    using ::vellum::view::PluginViewHost;
    FactoryReset reset;
    // The root is destroyed after its host, and its teardown can still request
    // a repaint, so the root must stop pointing at the host first. A platform
    // host is not required to clear that pointer, so the editor does.
    PluginViewHost* made = nullptr;
    PluginViewHost* seen = nullptr;
    PluginViewHost::set_factory(
        [&made, &seen](::vellum::view::View& root, const PluginViewHost::Options&) {
            auto host = std::make_unique<RecordingHost>(root, &seen);
            made = host.get();
            return std::unique_ptr<PluginViewHost>(std::move(host));
        });

    Fixture fixture;
    Context context(*fixture.port);
    Processor processor;
    pulp::vellum::EditorFactory<EmptyView> factory;
    auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
    REQUIRE(editor);
    REQUIRE(made != nullptr);
    seen = made;
    editor.reset();
    CHECK(seen == nullptr);
}

TEST_CASE("A Vellum editor lays out its root and ticks it on idle", "[pulp-vellum][editor][host]") {
    using ::vellum::view::PluginViewHost;
    FactoryReset reset;
    PluginViewHost::set_factory([](::vellum::view::View&, const PluginViewHost::Options&) {
        return std::unique_ptr<PluginViewHost>(std::make_unique<StubHost>());
    });
    g_idle_ticks = 0;

    Fixture fixture;
    Context context(*fixture.port);
    Processor processor;
    pulp::vellum::EditorFactory<IdleProbeView> factory;
    auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
    REQUIRE(editor);
    CHECK(g_idle_ticks == 0);

    editor->idle();
    CHECK(g_idle_ticks == 1);
    CHECK(g_idle_width == editor->size().width);
    CHECK(g_idle_height == editor->size().height);

    REQUIRE(editor->set_size({640, 480, 1.0}));
    editor->idle();
    CHECK(g_idle_ticks == 2);
    CHECK(g_idle_width == 640.0f);
    CHECK(g_idle_height == 480.0f);
}

TEST_CASE("A Vellum editor captures through its PluginViewHost", "[pulp-vellum][editor][capture]") {
    HookFixture f;
    auto* automation = f.editor->automation();
    REQUIRE(automation != nullptr);

    std::vector<std::uint8_t> png;
    REQUIRE(automation->capture_png(png));
    CHECK(png == f.host->capture_bytes);
    CHECK(f.host->present_first_frame_calls == 1);
    CHECK(f.host->capture_back_buffer_calls == 1);
}

TEST_CASE("A Vellum root can opt into processor access", "[pulp-vellum][editor][processor-hook]") {
    HookFixture f;
    CHECK(f.root->processor == &f.processor);
    CHECK(&f.root->env.context == &f.context);
}

TEST_CASE("A Vellum root supplies the initial size and requests host resizing",
          "[pulp-vellum][editor][resize-hook]") {
    HookFixture f;
    CHECK(f.editor->size().width == 532);
    CHECK(f.editor->size().height == 316);
    CHECK(f.editor->size_hints().preferred_width == 532);
    CHECK(f.editor->size_hints().preferred_height == 316);
    CHECK(f.host->get_size().width == 532);
    CHECK(f.host->get_size().height == 316);
    CHECK(f.root->bounds().width == 532.0f);
    CHECK(f.root->bounds().height == 316.0f);

    REQUIRE(f.editor->attach(f.parent()));
    CHECK_FALSE(f.root->env.request_resize({700, 530, 1.5}));
    CHECK(f.context.resize_requests == 1);
    f.context.accept_resize = true;
    REQUIRE(f.root->env.request_resize({700, 530, 1.5}));
    CHECK(f.context.resize_requests == 2);
    CHECK(f.context.requested_size.width == 700);
    CHECK(f.context.requested_size.height == 530);
    CHECK(f.context.requested_size.scale == 1.5);
    CHECK(f.editor->size().width == 532);
    REQUIRE(f.editor->set_size(f.context.requested_size));
    CHECK(f.host->get_size().width == 700);
    CHECK(f.root->bounds().height == 530.0f);

    f.editor->detach();
    CHECK_FALSE(f.root->env.request_resize({700, 530, 1.5}));
    CHECK(f.context.resize_requests == 2);
}

TEST_CASE("Vellum reports the root's declared size hints", "[pulp-vellum][editor][size-hints]") {
    HookFixture<SizedHookView<>> f;
    REQUIRE(f.editor->set_size({1320, 860, 1.0}));
    const auto hints = f.editor->size_hints();
    CHECK(hints.preferred_width == 990);
    CHECK(hints.preferred_height == 645);
    CHECK(hints.min_width == 792);
    CHECK(hints.min_height == 516);
    CHECK(hints.max_width == 2640);
    CHECK(hints.max_height == 1720);
    CHECK(hints.aspect_ratio == Catch::Approx(1320.0 / 860));
    CHECK(hints.design_width == 1320);
    CHECK(hints.design_height == 860);
}

TEST_CASE("Vellum opens at the root's declared preferred size",
          "[pulp-vellum][editor][initial-size]") {
    HookFixture<SizedHookView<>> f;
    CHECK(f.editor->size().width == 990);
    CHECK(f.editor->size().height == 645);
    CHECK(f.host->get_size().width == 990);
    CHECK(f.host->get_size().height == 645);
}

TEST_CASE("Vellum passes the declared design viewport and aspect to the host",
          "[pulp-vellum][editor][host-viewport]") {
    HookFixture<SizedHookView<>> f;
    CHECK(f.host->design_viewport_calls == 1);
    CHECK(f.host->design_width == 1320.0f);
    CHECK(f.host->design_height == 860.0f);
    CHECK(f.host->fixed_aspect_calls == 1);
    CHECK(f.host->aspect_ratio == Catch::Approx(1320.0 / 860));
}

TEST_CASE("Vellum lays out the root at its design size through host resizes",
          "[pulp-vellum][editor][design-layout]") {
    HookFixture<SizedHookView<>> f;
    CHECK(f.root->bounds().width == 1320.0f);
    CHECK(f.root->bounds().height == 860.0f);
    REQUIRE(f.editor->set_size({1584, 1032, 1.0}));
    CHECK(f.host->get_size().width == 1584);
    CHECK(f.host->get_size().height == 1032);
    CHECK(f.root->bounds().width == 1320.0f);
    CHECK(f.root->bounds().height == 860.0f);
}

// A sized root with a child, counting the layout passes run over it.
template <bool HasDesign> class LayoutCountingView final : public HookView {
  public:
    explicit LayoutCountingView(pulp::vellum::EditorEnv& env) : HookView(env) {
        auto child = std::make_unique<::vellum::view::View>();
        child->flex().flex_grow = 1;
        add_child(std::move(child));
    }

    pulp::format::ViewSize editor_view_size() const {
        return {.preferred_width = 990,
                .preferred_height = 645,
                .min_width = 792,
                .min_height = 516,
                .max_width = 2640,
                .max_height = 1720,
                .aspect_ratio = 1320.0 / 860,
                .design_width = HasDesign ? 1320u : 0u,
                .design_height = HasDesign ? 860u : 0u};
    }

    void layout_children() override {
        ++passes;
        HookView::layout_children();
    }

    int passes = 0;
};

TEST_CASE("A live resize under a design viewport lays the root out only when it changed",
          "[pulp-vellum][editor][design-layout]") {
    HookFixture<LayoutCountingView<true>> f;
    // The open laid the root out at its design size.
    CHECK(f.root->passes >= 1);
    CHECK(f.root->child_at(0)->bounds().width == 1320.0f);

    // Thirty host sizes, as a DAW dragging the editor's edge: the root keeps
    // its authored box, so no step lays it out again.
    const int opened = f.root->passes;
    for (uint32_t step = 1; step <= 30; ++step)
        REQUIRE(f.editor->set_size({990 + step * 10, 645 + step * 6, 1.0}));
    // Control: the steps reached the host.
    CHECK(f.host->get_size().width > 1200);
    CHECK(f.root->passes == opened);
    CHECK(f.root->bounds().width == 1320.0f);

    // A layout change since the last pass still gets one at the next step.
    f.root->child_at(0)->invalidate_layout();
    REQUIRE(f.editor->set_size({1300, 846, 1.0}));
    CHECK(f.root->passes == opened + 1);
}

TEST_CASE("A live resize without a design viewport lays the root out at every new size",
          "[pulp-vellum][editor][responsive-layout]") {
    HookFixture<LayoutCountingView<false>> f;
    const int opened = f.root->passes;
    REQUIRE(f.editor->set_size({1000, 700, 1.0}));
    REQUIRE(f.editor->set_size({1100, 760, 1.0}));
    CHECK(f.root->passes == opened + 2);
    CHECK(f.root->child_at(0)->bounds().width == 1100.0f);
    // The same size again changes nothing.
    REQUIRE(f.editor->set_size({1100, 760, 1.0}));
    CHECK(f.root->passes == opened + 2);
}

TEST_CASE("Vellum constrains host resizes to the root's size hints",
          "[pulp-vellum][editor][host-constraints]") {
    HookFixture<SizedHookView<>> f;
    auto check_size = [&](pulp::format::EditorSize request, uint32_t width, uint32_t height) {
        REQUIRE(f.editor->set_size(request));
        CHECK(f.editor->size().width == width);
        CHECK(f.editor->size().height == height);
        CHECK(f.editor->size().scale == request.scale);
        CHECK(f.host->get_size().width == width);
        CHECK(f.host->get_size().height == height);
    };
    check_size({400, 300, 1.0}, 792, 516);
    check_size({3000, 2000, 1.0}, 2640, 1720);
    check_size({1320, 1000, 1.5}, 1320, 860);
}

TEST_CASE("Vellum constrains root resize requests before they reach the host",
          "[pulp-vellum][editor][request-constraints]") {
    HookFixture<SizedHookView<>> f;
    REQUIRE(f.editor->attach(f.parent()));
    CHECK_FALSE(f.root->env.request_resize({3000, 2000, 1.5}));
    CHECK(f.context.resize_requests == 1);
    CHECK(f.context.requested_size.width == 2640);
    CHECK(f.context.requested_size.height == 1720);

    f.editor->detach();
    REQUIRE(f.editor->attach(f.parent()));
    f.context.accept_resize = true;
    REQUIRE(f.root->env.request_resize({400, 300, 1.5}));
    CHECK(f.context.resize_requests == 2);
    CHECK(f.context.requested_size.width == 792);
    CHECK(f.context.requested_size.height == 516);
    CHECK(f.context.requested_size.scale == 1.5);
    CHECK(f.editor->size().width == 990);
}

TEST_CASE("A Vellum root with size hints but no design size still follows host bounds",
          "[pulp-vellum][editor][responsive-layout]") {
    HookFixture<SizedHookView<false>> f;
    CHECK(f.host->design_viewport_calls == 0);
    CHECK(f.host->fixed_aspect_calls == 0);
    REQUIRE(f.editor->set_size({1320, 950, 1.0}));
    CHECK(f.root->bounds().width == 1320.0f);
    CHECK(f.root->bounds().height == 860.0f);
}

TEST_CASE("Vellum preserves legacy sizing without the size contract hook",
          "[pulp-vellum][editor][legacy-sizing]") {
    HookFixture f;
    CHECK(f.editor->size().width == 532);
    CHECK(f.editor->size().height == 316);
    CHECK(f.host->design_viewport_calls == 0);
    CHECK(f.host->fixed_aspect_calls == 0);
    REQUIRE(f.editor->set_size({701, 319, 1.5}));
    const auto hints = f.editor->size_hints();
    CHECK(hints.preferred_width == 701);
    CHECK(hints.preferred_height == 319);
    CHECK(hints.min_width == 1);
    CHECK(hints.min_height == 1);
    CHECK(hints.max_width == 0);
    CHECK(hints.max_height == 0);
    CHECK(hints.aspect_ratio == 0);
    CHECK(f.root->bounds().width == 701.0f);
    CHECK(f.root->bounds().height == 319.0f);
}

TEST_CASE("A Vellum root receives lifecycle callbacks at native attachment edges",
          "[pulp-vellum][editor][lifecycle-hook]") {
    HookFixture f;
    f.editor->detach();
    CHECK(f.editor->attach({.kind = pulp::format::NativeParentKind::none}));
    CHECK_FALSE(
        f.editor->attach({.kind = pulp::format::NativeParentKind::cocoa_view, .handle = &f}));
    CHECK(f.lifecycle.opens == 0);
    CHECK(f.lifecycle.closes == 0);
    REQUIRE(f.editor->attach(f.parent()));
    CHECK_FALSE(f.editor->attach(f.parent()));
    CHECK(f.lifecycle.opens == 1);
    CHECK(f.lifecycle.host_attached_at_open);
    f.editor->idle();
    CHECK(f.lifecycle.ticks == 1);

    f.editor->detach();
    f.editor->detach();
    CHECK(f.lifecycle.closes == 1);
    CHECK(f.lifecycle.host_attached_at_close);
    CHECK_FALSE(f.host->is_attached());
    f.editor->idle();
    CHECK(f.lifecycle.ticks == 1);

    REQUIRE(f.editor->attach(f.parent()));
    CHECK(f.lifecycle.opens == 2);
    f.editor->invalidate();
    CHECK(f.lifecycle.closes == 2);
    CHECK(f.root->plugin_view_host() == nullptr);
    f.editor->idle();
    CHECK(f.lifecycle.ticks == 1);
    CHECK_FALSE(f.editor->set_size({640, 480, 1.0}));
    f.editor.reset();
    CHECK(f.lifecycle.closes == 2);
}

// The host painted the tree it had when it parented the view; a root's open
// callback can change that tree, so the editor presents again before attach
// returns, and the host shows the opened tree first.
TEST_CASE("A Vellum editor presents the opened tree before attach returns",
          "[pulp-vellum][editor][lifecycle-hook][first-frame]") {
    HookFixture f;
    REQUIRE(f.editor->attach(f.parent()));
    CHECK(f.lifecycle.opens == 1);
    CHECK(f.lifecycle.presents_at_open == 0);
    CHECK(f.host->present_first_frame_calls == 1);
}

#if defined(PULP_TEST_VELLUM_SCRIPTED_UI)
TEST_CASE("Vellum native messages are scoped to the editor attachment that registered them",
          "[pulp-vellum][editor][message-hook]") {
    HookFixture f;
    auto retained_env = f.root->env;
    // Keep an independent scripted root alive so a delivery can be attempted
    // even after the editor that supplied its handler is destroyed.
    ::vellum::view::View script_root;
    ::vellum::view::ScriptedUiSession session(script_root, *f.fixture.model, {.script_source = R"JS(
            function pingEditor() {
                createLabel('response', editorMessage('{"type":"ping"}'), '');
            }
        )JS"});
    int calls = 0;
    auto register_handler = [&](const pulp::vellum::EditorEnv& env) {
        session.attach_native_message_handler(
            "editorMessage", env.native_message_handler([&calls](std::string_view json) {
                ++calls;
                CHECK(json == R"({"type":"ping"})");
                return R"({"ok":true,"type":"pong"})";
            }));
    };
    auto response = [&] {
        std::string error;
        const int calls_before_load = calls;
        const bool loaded = session.load(&error);
        INFO(error);
        REQUIRE(loaded);
        CHECK(calls == calls_before_load);
        REQUIRE(session.bridge() != nullptr);
        session.bridge()->load_script("pingEditor();");
        auto* label = dynamic_cast<::vellum::view::Label*>(session.bridge()->widget("response"));
        REQUIRE(label != nullptr);
        return std::string(label->text());
    };

    register_handler(f.root->env);
    CHECK(response() == R"({"ok":true,"type":"pong"})");
    CHECK(calls == 1);
    REQUIRE(f.editor->attach(f.parent()));
    f.editor->detach();
    REQUIRE(f.editor->attach(f.parent()));
    CHECK(response() == R"({"ok":false,"error":"editor message handler unavailable"})");
    CHECK(calls == 1);
    register_handler(f.root->env);
    CHECK(response() == R"({"ok":true,"type":"pong"})");
    CHECK(calls == 2);
    f.editor.reset();
    CHECK(response() == R"({"ok":false,"error":"editor message handler unavailable"})");
    CHECK(calls == 2);
    CHECK_FALSE(retained_env.request_resize({600, 400, 1.0}));
    CHECK(f.context.resize_requests == 0);
    session.detach_native_message_handler("editorMessage");
}
#endif

#if defined(PULP_TEST_VELLUM_SCRIPTED_UI)
// A scripted control that sets a parameter on every pointer move and opens no
// gesture of its own. The host must still hear one gesture for the whole drag,
// not one per value: a DAW in Touch or Latch mode records each begin/end pair
// as a separate automation pass.
TEST_CASE("A bare scripted drag in a Vellum editor reaches the host as one gesture",
          "[pulp-vellum][editor][scripted][gesture]") {
    Fixture fixture;
    std::vector<std::string> edges;
    fixture.store.set_gesture_callbacks(
        [&](pulp::state::ParamID id) { edges.push_back("B" + std::to_string(id)); },
        [&](pulp::state::ParamID id) { edges.push_back("E" + std::to_string(id)); });
    ::vellum::view::View root;
    root.set_bounds({0, 0, 200, 200});
    ::vellum::view::ScriptedUiSession session(root, *fixture.model, {.script_source = R"JS(
            createPanel('pad', '');
            globalThis.moves = 0;
            on('pad', 'pointerdown', function () {});
            on('pad', 'pointermove', function () { moves += 1; setParam('Gain', moves / 10); });
        )JS"});
    std::string error;
    const bool loaded = session.load(&error);
    INFO(error);
    REQUIRE(loaded);
    REQUIRE(session.bridge() != nullptr);
    auto* pad = session.bridge()->widget("pad");
    REQUIRE(pad != nullptr);
    pad->set_bounds({0, 0, 200, 200});

    using ::vellum::view::MouseButton;
    ::vellum::view::PointerAttributes pointer;
    ::vellum::view::deliver_mouse_down(root, pad, {20, 20}, 0, 1, true, MouseButton::left, {},
                                       pointer);
    for (int i = 1; i <= 8; ++i)
        ::vellum::view::deliver_mouse_drag(root, pad, {20.0f + i, 20.0f}, 0, 1, MouseButton::left,
                                           pointer);
    // Every move wrote the parameter (control: the drag reached the script).
    CHECK(fixture.store.get_value(1) == Catch::Approx(0.8f));
    CHECK(edges == std::vector<std::string>{"B1"});
    ::vellum::view::deliver_mouse_up(root, pad, {28, 20}, 0, 1, {}, MouseButton::left);
    CHECK(edges == std::vector<std::string>{"B1", "E1"});

    // With no pointer down, a script write is still a bracketed one-shot edit.
    edges.clear();
    session.bridge()->load_script("setParam('Gain', 0.25);");
    CHECK(fixture.store.get_value(1) == Catch::Approx(0.25f));
    CHECK(edges == std::vector<std::string>{"B1", "E1"});
}
#endif

#if defined(PULP_TEST_VELLUM_SCRIPTED_EDITOR)
namespace {

template <typename Widget>
Widget* find_widget(::vellum::view::View& view, std::string_view id = {}) {
    if (auto* widget = dynamic_cast<Widget*>(&view); widget && (id.empty() || view.id() == id))
        return widget;
    for (std::size_t i = 0; i < view.child_count(); ++i) {
        if (auto* widget = find_widget<Widget>(*view.child_at(i), id))
            return widget;
    }
    return nullptr;
}

} // namespace

TEST_CASE("Vellum scripted editor mounts and exchanges parameters through the host session",
          "[pulp-vellum][editor][scripted-editor]") {
    using pulp::format::ContractEditorSession;
    using ::vellum::view::PluginViewHost;
    FactoryReset reset;
    Fixture fixture;
    Processor processor;
    processor.set_state_store(&fixture.store);
    processor.reloadable = true;
    int gesture_begins = 0;
    int gesture_ends = 0;
    fixture.store.set_gesture_callbacks(
        [&](pulp::state::ParamID id) {
            if (id == 1)
                ++gesture_begins;
        },
        [&](pulp::state::ParamID id) {
            if (id == 1)
                ++gesture_ends;
        });

    ::vellum::view::View* root = nullptr;
    StubHost* host = nullptr;
    PluginViewHost::set_factory(
        [&](::vellum::view::View& view, const PluginViewHost::Options& options) {
            root = &view;
            auto stub = std::make_unique<StubHost>(options.size);
            host = stub.get();
            return stub;
        });
    REQUIRE(pulp::format::embeds_editor_script(pulp::format::registered_editor_assets()));
    auto session = ContractEditorSession::create(processor, fixture.store,
                                                 *pulp::vellum::scripted_editor_factory(), {},
                                                 ContractEditorSession::IdleSource::host_driven);
    REQUIRE(session);
    REQUIRE(root);
    REQUIRE(host);
    REQUIRE(session->attach({.kind = pulp::format::NativeParentKind::cocoa_view, .handle = host}));
    auto* knob = find_widget<::vellum::view::Knob>(*root);
    REQUIRE(knob);
    REQUIRE(knob->value() == Catch::Approx(0.5f));

    fixture.store.set_value_rt(1, 0.25f);
    CHECK(knob->value() == Catch::Approx(0.5f));
    session->tick();
    REQUIRE(knob->value() == Catch::Approx(0.25f));
    const auto saved = pulp::format::plugin_state_io::serialize(fixture.store, processor);

    knob->on_mouse_down({24, 32});
    knob->on_mouse_drag({24, 8});
    knob->on_mouse_up({24, 8});
    REQUIRE(fixture.store.get_normalized(1) > 0.25f);
    CHECK(fixture.store.get_normalized(1) == Catch::Approx(knob->value()));
    CHECK(gesture_begins == 1);
    CHECK(gesture_ends == 1);

    REQUIRE(pulp::format::plugin_state_io::deserialize(saved, fixture.store, processor));
    CHECK(knob->value() > 0.25f);
    session->tick();
    CHECK(knob->value() == Catch::Approx(0.25f));

    auto initial_value = [&] {
        const auto* label = find_widget<::vellum::view::Label>(*root);
        REQUIRE(label);
        return std::string(label->text());
    };
    CHECK(initial_value() == "0.5");
    ++processor.generation;
    session->tick();
    CHECK(initial_value() == "0.25");
}
#endif

namespace {

class TestVisualPort final : public pulp::format::VisualPort {
  public:
    std::size_t channel_count() const noexcept override {
        return 5;
    }

    pulp::format::VisualChannelInfo channel(std::size_t index) const noexcept override {
        using Shape = pulp::format::VisualChannelShape;
        constexpr std::array channels{
            pulp::format::VisualChannelInfo{"input-spectrum", {}, Shape::vector, 0.0f},
            pulp::format::VisualChannelInfo{"aux", {}, Shape::scalar, 0.0f},
            pulp::format::VisualChannelInfo{"input-meter", {}, Shape::meter, 0.0f},
            pulp::format::VisualChannelInfo{"meter", {}, Shape::meter, 0.0f},
            pulp::format::VisualChannelInfo{"scope", {}, Shape::vector, 0.0f},
        };
        return channels[index];
    }

    bool read_scalar(std::size_t, float&) noexcept override {
        return false;
    }

    std::size_t read_meter(std::size_t index, std::span<float> rms,
                           std::span<float> peak) noexcept override {
        if ((index != 2 && index != 3) || rms.empty() || peak.empty())
            return 0;
        rms.front() = index == 3 ? level : 0.125f;
        peak.front() = rms.front() + 0.2f;
        return 1;
    }

    std::size_t read_vector(std::size_t index, std::span<float> values) noexcept override {
        if ((index != 0 && index != 4) || values.size() < bins.size())
            return 0;
        std::copy(bins.begin(), bins.end(), values.begin());
        return index == 4 ? bins.size() : 1;
    }

    std::size_t read_events(std::size_t, std::span<pulp::format::VisualEvent>) noexcept override {
        return 0;
    }

    std::uint32_t publish_count(std::size_t index) const noexcept override {
        return index < channel_count() && index != 1 ? frame : 0;
    }

    float level = 0.0f;
    std::uint32_t frame = 0;
    std::array<float, 3> bins{-60.0f, -24.0f, -6.0f};
};

} // namespace

TEST_CASE("Vellum editor idle repaints for visual publishes and preserves view damage",
          "[pulp-vellum][editor][idle-damage]") {
    TestVisualPort visual_port;
    HookFixture fixture(&visual_port);
    REQUIRE(fixture.editor->attach(fixture.parent()));
    fixture.host->clear_pending_dirty();
    fixture.host->repaint_calls = 0;

    for (int i = 0; i < 60; ++i)
        fixture.editor->idle();
    CHECK(fixture.lifecycle.ticks == 60);
    CHECK(fixture.host->repaint_calls == 0);

    fixture.host->repaint_calls = 0;
    visual_port.level = 0.5f;
    ++visual_port.frame;
    fixture.editor->idle();
    CHECK(fixture.host->repaint_calls == 1);
    fixture.editor->idle();
    CHECK(fixture.host->repaint_calls == 1);

    fixture.host->repaint_calls = 0;
    fixture.host->mark_dirty_region({1, 2, 3, 4});
    REQUIRE(fixture.host->has_pending_dirty_bounds());
    CHECK(fixture.host->repaint_calls == 1);
    fixture.editor->idle();
    CHECK(fixture.host->repaint_calls == 1);
    CHECK(fixture.host->pending_dirty_bounds().width == 3.0f);
}

TEST_CASE("Vellum editor idle drives the host's frames in an X11 parent",
          "[pulp-vellum][editor][idle-frames]") {
    using pulp::format::NativeParentKind;
    TestVisualPort visual_port;
    HookFixture fixture(&visual_port);
    StubHost& host = *fixture.host;
    // StubHost attaches only to its own address, so that stands in for the id.
    const auto id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&host));

    // Not attached: no frame.
    fixture.editor->idle();
    CHECK(host.frame_times.empty());

    REQUIRE(fixture.editor->attach({.kind = NativeParentKind::x11_window, .window_id = id}));
    fixture.editor->idle();
    fixture.editor->idle();
    REQUIRE(host.frame_times.size() == 2);
    CHECK(host.frame_times[0] > 0.0);
    CHECK(host.frame_times[1] >= host.frame_times[0]);

    // A publish asks for its frame before the tick that paints it.
    host.repaint_calls = 0;
    ++visual_port.frame;
    fixture.editor->idle();
    REQUIRE(host.frame_times.size() == 3);
    CHECK(host.repaints_at_frame == 1);

    fixture.editor->detach();
    fixture.editor->idle();
    CHECK(host.frame_times.size() == 3);

    // A host with its own display loop is not driven a second time.
    REQUIRE(fixture.editor->attach({.kind = NativeParentKind::cocoa_view, .handle = &host}));
    fixture.editor->idle();
    CHECK(host.frame_times.size() == 3);
}

TEST_CASE("Vellum editor may be destroyed by the X11 frame it drives",
          "[pulp-vellum][editor][idle-frames]") {
    HookFixture fixture;
    const auto id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(fixture.host));
    REQUIRE(fixture.editor->attach(
        {.kind = pulp::format::NativeParentKind::x11_window, .window_id = id}));
    int frames = 0;
    fixture.host->on_advance_frame = [&] {
        ++frames;
        fixture.editor.reset();
    };
    fixture.editor->idle();
    CHECK(frames == 1);
    CHECK(fixture.editor == nullptr);
    CHECK(fixture.lifecycle.closes == 1);
}

TEST_CASE("Vellum editor in a host session asks for a frame when the processor publishes",
          "[pulp-vellum][editor][idle-damage]") {
    // The whole host path: the format adapters' shared session gives the
    // editor a visual port over the processor's channels, and the editor's
    // idle tick turns a publish into exactly one frame request.
    class MeteredProcessor final : public pulp::format::Processor {
      public:
        MeteredProcessor() {
            meter = channels.declare_meter("level");
        }
        pulp::format::PluginDescriptor descriptor() const override {
            return {};
        }
        void define_parameters(pulp::state::StateStore&) override {}
        void prepare(const pulp::format::PrepareContext&) override {}
        void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                     pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                     const pulp::format::ProcessContext&) override {}
        pulp::dataplane::ValueChannelSet* value_channels() override {
            return &channels;
        }
        pulp::dataplane::ValueChannelSet channels;
        pulp::dataplane::MeterSource* meter = nullptr;
    };

    using ::vellum::view::PluginViewHost;
    FactoryReset reset;
    StubHost* host = nullptr;
    PluginViewHost::set_factory([&](::vellum::view::View&, const PluginViewHost::Options& options) {
        auto stub = std::make_unique<StubHost>(options.size);
        host = stub.get();
        return stub;
    });
    Fixture fixture;
    MeteredProcessor processor;
    pulp::vellum::EditorFactory<EmptyView> factory;
    auto session = pulp::format::ContractEditorSession::create(
        processor, fixture.store, factory, {},
        pulp::format::ContractEditorSession::IdleSource::host_driven);
    REQUIRE(session);
    REQUIRE(host != nullptr);
    REQUIRE(session->attach({.kind = pulp::format::NativeParentKind::cocoa_view, .handle = host}));
    host->clear_pending_dirty();
    host->repaint_calls = 0;

    for (int i = 0; i < 30; ++i)
        session->tick();
    CHECK(host->repaint_calls == 0);

    pulp::dataplane::MeterFrame frame;
    frame.channels = 1;
    frame.peak[0] = 0.5f;
    processor.meter->publish(frame);
    session->tick();
    CHECK(host->repaint_calls == 1);
    session->tick();
    CHECK(host->repaint_calls == 1);
    session->close_for_owner();
}

#if defined(PULP_TEST_VELLUM_SCRIPTED_AUDIO)
TEST_CASE("Vellum scripted editor samples its own visual feed on idle",
          "[pulp-vellum][editor][scripted-editor]") {
    using pulp::vellum_audio::AnalyzerScope;
    using pulp::vellum_audio::LevelMeter;
    using ::vellum::view::PluginViewHost;
    FactoryReset reset;
    ::vellum::view::View* root = nullptr;
    PluginViewHost::set_factory(
        [&](::vellum::view::View& view, const PluginViewHost::Options& options) {
            root = &view;
            return std::make_unique<StubHost>(options.size);
        });

    Fixture first, second;
    TestVisualPort first_port, second_port;
    Context first_context{*first.port, &first_port};
    Context second_context{*second.port, &second_port};
    Processor first_processor, second_processor;
    first_processor.reloadable = true;
    auto& factory = *pulp::vellum::scripted_editor_factory();
    auto first_editor =
        factory.create(first_processor, first_context, pulp::format::EditorRole::editor);
    REQUIRE(first_editor);
    REQUIRE(root);
    auto& first_root = *root;
    auto second_editor =
        factory.create(second_processor, second_context, pulp::format::EditorRole::editor);
    REQUIRE(second_editor);
    REQUIRE(root != &first_root);
    REQUIRE(first_editor->attach({.kind = pulp::format::NativeParentKind::none}));
    REQUIRE(second_editor->attach({.kind = pulp::format::NativeParentKind::none}));

    first_port.level = 0.55f;
    ++first_port.frame;
    second_port.level = 0.25f;
    ++second_port.frame;
    first_editor->idle();
    second_editor->idle();

    const auto require_widgets = [](::vellum::view::View& view, float level) {
        const auto* meter = find_widget<LevelMeter>(view, "meter");
        const auto* default_meter = find_widget<LevelMeter>(view, "default-meter");
        const auto* scope = find_widget<AnalyzerScope>(view);
        REQUIRE(meter);
        REQUIRE(default_meter);
        REQUIRE(scope);
        CHECK(meter->rms() == Catch::Approx(level));
        CHECK(meter->peak() == Catch::Approx(level + 0.2f));
        CHECK(default_meter->rms() == Catch::Approx(0.125f));
        CHECK(scope->column_count() == 3);
        CHECK_FALSE(meter->stale());
        CHECK_FALSE(scope->stale());
    };
    require_widgets(first_root, first_port.level);
    require_widgets(*root, second_port.level);

    first_port.level = 0.65f;
    ++first_port.frame;
    ++first_processor.generation;
    second_editor.reset();
    first_editor->idle();
    require_widgets(first_root, first_port.level);
}
#endif

TEST_CASE("Vellum editor host opens on the plug-in's declared editor colour",
          "[pulp-vellum][editor][host]") {
    using ::vellum::view::PluginViewHost;
    FactoryReset reset;
    std::optional<std::uint32_t> seen;
    PluginViewHost::set_factory(
        [&seen](::vellum::view::View&, const PluginViewHost::Options& options) {
            seen = options.background_rgb;
            return std::unique_ptr<PluginViewHost>(std::make_unique<StubHost>(options.size));
        });
    Fixture fixture;
    Context context(*fixture.port);
    pulp::vellum::EditorFactory<TestView> factory;

    SECTION("a declared colour reaches the host") {
        Processor processor;
        processor.background = 0x05070A;
        auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
        REQUIRE(editor);
        REQUIRE(seen.has_value());
        CHECK(*seen == 0x05070Au);
    }
    SECTION("no declared colour keeps the host default") {
        Processor processor;
        auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
        REQUIRE(editor);
        REQUIRE(seen.has_value());
        CHECK(*seen == ::vellum::view::kEditorHostClearRgb);
    }
}

namespace {
template <typename Options>
constexpr bool kHostTakesOffscreen = requires(Options& o) { o.offscreen = true; };

// The installed SDK's answer, read through a template so a host without the
// option still compiles.
template <typename Options> bool requested_offscreen(const Options& options) {
    if constexpr (kHostTakesOffscreen<Options>)
        return options.offscreen;
    else
        return false;
}

struct OptionsWithOffscreen {
    bool offscreen = false;
};
struct OptionsWithoutOffscreen {};
} // namespace

TEST_CASE("Vellum asks a host that has the option for an offscreen surface",
          "[pulp-vellum][editor][host][offscreen]") {
    OptionsWithOffscreen with;
    CHECK(pulp::vellum::detail::request_offscreen_host(with));
    CHECK(with.offscreen);
    OptionsWithoutOffscreen without;
    CHECK_FALSE(pulp::vellum::detail::request_offscreen_host(without));
}

namespace {
struct OptionsWithCallerPresents {
    bool caller_presents_first_frame = false;
};
} // namespace

TEST_CASE("Vellum asks a host that has the option to leave the open frame to attach",
          "[pulp-vellum][editor][host][first-frame]") {
    OptionsWithCallerPresents with;
    CHECK(pulp::vellum::detail::request_caller_presents_first_frame(with, true));
    CHECK(with.caller_presents_first_frame);
    // A deferred root keeps the host's own deferral and paints nothing early.
    CHECK(pulp::vellum::detail::request_caller_presents_first_frame(with, false));
    CHECK_FALSE(with.caller_presents_first_frame);
    OptionsWithoutOffscreen without;
    CHECK_FALSE(pulp::vellum::detail::request_caller_presents_first_frame(without, true));
}

TEST_CASE("Vellum editor host renders offscreen when its window is never shown",
          "[pulp-vellum][editor][host][offscreen]") {
    using ::vellum::view::PluginViewHost;
    if (!kHostTakesOffscreen<PluginViewHost::Options>) {
        SKIP("this Vellum SDK's PluginViewHost has no offscreen option");
    } else {
        FactoryReset reset;
        std::optional<bool> seen;
        PluginViewHost::set_factory(
            [&seen](::vellum::view::View&, const PluginViewHost::Options& options) {
                seen = requested_offscreen(options);
                return std::unique_ptr<PluginViewHost>(std::make_unique<StubHost>(options.size));
            });
        Fixture fixture;
        Context context(*fixture.port);
        pulp::vellum::EditorFactory<TestView> factory;
        Processor processor;

        SECTION("a host that never shows the window gets an offscreen surface") {
            context.offscreen = true;
            auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
            REQUIRE(editor);
            REQUIRE(seen.has_value());
            CHECK(*seen);
        }
        SECTION("a host that may show the window keeps a presentable surface") {
            auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
            REQUIRE(editor);
            REQUIRE(seen.has_value());
            CHECK_FALSE(*seen);
        }
    }
}

class InteractionView final : public ::vellum::view::View {
  public:
    InteractionView() = default;

    void on_mouse_event(const ::vellum::view::MouseEvent& event) override {
        events.push_back(event);
    }

    std::vector<::vellum::view::MouseEvent> events;
};

TEST_CASE("runtime interactions route in sequence order and reject stale epochs",
          "[pulp-vellum][interaction]") {
    InteractionView view;
    pulp::vellum::InteractionAdapter adapter;
    pulp::runtime::InteractionBatch<> batch;
    batch.append({.epoch = 4,
                  .sequence = 2,
                  .object_id = 7,
                  .phase = pulp::runtime::InteractionPhase::move,
                  .x = 2.0f});
    batch.append({.epoch = 4,
                  .sequence = 1,
                  .object_id = 7,
                  .phase = pulp::runtime::InteractionPhase::press,
                  .x = 1.0f});
    REQUIRE(adapter.deliver(view, batch));
    REQUIRE(view.events.size() == 2);
    REQUIRE(view.events[0].phase == ::vellum::view::MousePhase::press);
    REQUIRE(view.events[1].phase == ::vellum::view::MousePhase::drag);

    pulp::runtime::InteractionBatch<> stale;
    stale.append({.epoch = 3,
                  .sequence = 3,
                  .object_id = 7,
                  .phase = pulp::runtime::InteractionPhase::release,
                  .x = 3.0f});
    REQUIRE_FALSE(adapter.deliver(view, stale));
    REQUIRE(view.events.size() == 2);
}

TEST_CASE("runtime interaction batch routes only the first event's source",
          "[pulp-vellum][interaction]") {
    InteractionView view;
    pulp::vellum::InteractionAdapter adapter;
    pulp::runtime::InteractionBatch<> batch;
    batch.append({.source_id = 1,
                  .epoch = 1,
                  .sequence = 1,
                  .object_id = 5,
                  .phase = pulp::runtime::InteractionPhase::press,
                  .x = 1.0f});
    batch.append({.source_id = 2,
                  .epoch = 1,
                  .sequence = 2,
                  .object_id = 6,
                  .phase = pulp::runtime::InteractionPhase::press,
                  .x = 2.0f});
    batch.append({.source_id = 1,
                  .epoch = 1,
                  .sequence = 3,
                  .object_id = 5,
                  .phase = pulp::runtime::InteractionPhase::move,
                  .x = 3.0f});
    REQUIRE(adapter.deliver(view, batch));
    REQUIRE(view.events.size() == 2);
    REQUIRE(view.events[0].phase == ::vellum::view::MousePhase::press);
    REQUIRE(view.events[1].phase == ::vellum::view::MousePhase::drag);

    pulp::runtime::InteractionBatch<> only_other;
    only_other.append({.source_id = 2,
                       .epoch = 1,
                       .sequence = 4,
                       .object_id = 6,
                       .phase = pulp::runtime::InteractionPhase::move,
                       .x = 4.0f});
    REQUIRE_FALSE(adapter.deliver(view, only_other));
    REQUIRE(view.events.size() == 2);
}

TEST_CASE("runtime interactions keep object pointers independent and cancel them",
          "[pulp-vellum][interaction]") {
    InteractionView view;
    pulp::vellum::InteractionAdapter adapter;
    pulp::runtime::InteractionBatch<> batch;
    batch.append({.epoch = 1,
                  .sequence = 1,
                  .object_id = 10,
                  .phase = pulp::runtime::InteractionPhase::press,
                  .x = 1.0f});
    batch.append({.epoch = 1,
                  .sequence = 2,
                  .object_id = 11,
                  .phase = pulp::runtime::InteractionPhase::press,
                  .x = 2.0f});
    batch.append({.epoch = 1,
                  .sequence = 3,
                  .object_id = 10,
                  .phase = pulp::runtime::InteractionPhase::cancel,
                  .x = 3.0f});
    REQUIRE(adapter.deliver(view, batch));
    REQUIRE(view.events.size() == 3);
    REQUIRE(view.events[0].pointer_id != view.events[1].pointer_id);
    REQUIRE(view.events[2].is_cancelled);

    pulp::runtime::InteractionBatch<> after_cancel;
    after_cancel.append({.epoch = 1,
                         .sequence = 4,
                         .object_id = 10,
                         .phase = pulp::runtime::InteractionPhase::move,
                         .x = 4.0f});
    REQUIRE_FALSE(adapter.deliver(view, after_cancel));
    REQUIRE(view.events.size() == 3);
}

TEST_CASE("tracker router adapter scales events and cancels each consumer once",
          "[pulp-vellum][interaction]") {
    InteractionView view;
    pulp::vellum::InteractionAdapter adapter;
    adapter.set_view_metrics(100.0f, 80.0f, 2.0f);
    pulp::runtime::InteractionRouter<8, 8> router;
    REQUIRE(router.publish({.source_id = 5,
                            .epoch = 1,
                            .sequence = 1,
                            .object_id = 3,
                            .phase = pulp::runtime::InteractionPhase::press,
                            .x = .25f,
                            .y = .5f}));
    REQUIRE(router.publish({.source_id = 5,
                            .epoch = 2,
                            .sequence = 1,
                            .object_id = 4,
                            .phase = pulp::runtime::InteractionPhase::press,
                            .x = .75f,
                            .y = .25f}));
    pulp::runtime::InteractionBatch<8> batch;
    pulp::runtime::InteractionEvent event{};
    while (router.try_pop_ui(event))
        REQUIRE(batch.append(event));
    REQUIRE(adapter.deliver(view, batch));
    REQUIRE(view.events.size() == 3);
    CHECK(view.events[0].phase == ::vellum::view::MousePhase::press);
    CHECK(view.events[1].is_cancelled);
    CHECK(view.events[2].position.x == Catch::Approx(150.0f));
    CHECK(view.events[2].position.y == Catch::Approx(40.0f));

    std::size_t audio_cancels = 0;
    while (router.try_pop_audio(event))
        audio_cancels += event.phase == pulp::runtime::InteractionPhase::cancel;
    CHECK(audio_cancels == 1);
}

TEST_CASE("runtime interaction batch remains bounded", "[pulp-vellum][interaction]") {
    pulp::runtime::InteractionBatch<2> batch;
    REQUIRE(batch.append({}));
    REQUIRE(batch.append({}));
    REQUIRE_FALSE(batch.append({}));
    REQUIRE(batch.count == 2);
}

TEST_CASE("runtime interaction coordinates scale to Vellum backing pixels",
          "[pulp-vellum][interaction]") {
    InteractionView view;
    pulp::vellum::InteractionAdapter adapter;
    adapter.set_view_metrics(200.0f, 100.0f, 2.0f);
    pulp::runtime::InteractionBatch<> batch;
    batch.append({.source_id = 9,
                  .epoch = 1,
                  .sequence = 1,
                  .object_id = 21,
                  .phase = pulp::runtime::InteractionPhase::press,
                  .x = 0.25f,
                  .y = 0.5f});
    REQUIRE(adapter.deliver(view, batch));
    REQUIRE(view.events.size() == 1);
    CHECK(view.events[0].position.x == Catch::Approx(100.0f));
    CHECK(view.events[0].position.y == Catch::Approx(100.0f));

    pulp::runtime::InteractionBatch<> release;
    release.append({.source_id = 9,
                    .epoch = 1,
                    .sequence = 2,
                    .object_id = 21,
                    .phase = pulp::runtime::InteractionPhase::release,
                    .x = 0.25f,
                    .y = 0.5f});
    REQUIRE(adapter.deliver(view, release));

    pulp::runtime::InteractionBatch<> recycled;
    recycled.append({.source_id = 9,
                     .epoch = 1,
                     .sequence = 3,
                     .object_id = 22,
                     .phase = pulp::runtime::InteractionPhase::press,
                     .x = 0.1f,
                     .y = 0.1f});
    REQUIRE(adapter.deliver(view, recycled));
    REQUIRE(view.events.size() == 3);
    CHECK(view.events[2].pointer_id == view.events[0].pointer_id);
}

// ── A CLAP host opening a Vellum editor ─────────────────────────────────────
//
// The CLAP entry offers a factory-backed processor the view-free contract GUI
// (clap_contract_gui.cpp), which drives a pulp::vellum::Editor and the Vellum
// PluginViewHost it owns. Each case stands in for the host and calls the
// clap_plugin_gui functions a host calls, then checks what the Vellum root and
// its host saw. The plug-in is built without PULP_CLAP_GUI and links
// pulp-format-clap-core, the way a `UI <package>` plug-in is. Rendering stays
// offscreen: the parent is another Vellum host's native view, never shown.

#if defined(PULP_TEST_VELLUM_CLAP)

#include <pulp/format/clap_adapter.hpp>
#include <pulp/format/clap_contract_gui.hpp>
#include <pulp/format/editor_automation_requests.hpp>

#include <clap/clap.h>
#include <clap/ext/gui.h>
#include <vellum/view/parameter_binding.hpp>
#include <clap/ext/params.h>
#include <clap/ext/timer-support.h>

#include <cstdlib>
#include <cstring>
#include <string>

namespace clap_cases {

using PluginViewHost = ::vellum::view::PluginViewHost;

/// What the root saw, reset by each case.
struct ClapRootLog {
    int opens = 0;
    int closes = 0;
    ::vellum::view::View* root = nullptr;
    /// Set before create(): the root holds a "gain" knob bound to parameter 1.
    bool gain_knob = false;
};
ClapRootLog g_clap_root;

/// An aspect-locked root that counts its attachment edges.
class ClapRootView final : public ::vellum::view::View {
  public:
    explicit ClapRootView(pulp::vellum::EditorEnv& env) {
        g_clap_root.root = this;
        if (g_clap_root.gain_knob) {
            auto knob = std::make_unique<::vellum::view::Knob>();
            knob->set_id("gain");
            // The editor lays the root out, so the knob is placed by its style.
            knob->set_position(::vellum::view::View::Position::absolute);
            knob->set_left(160);
            knob->set_top(110);
            knob->flex().preferred_width = 80;
            knob->flex().preferred_height = 80;
            bindings_.push_back(
                ::vellum::view::bind_parameter(*knob, env.params, env.params.resolve("1")));
            add_child(std::move(knob));
        }
    }
    ~ClapRootView() override {
        g_clap_root.root = nullptr;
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
        ++g_clap_root.opens;
    }
    void editor_closing() {
        ++g_clap_root.closes;
    }

  private:
    std::vector<::vellum::view::ParameterBinding> bindings_;
};

class ClapRootProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Vellum CLAP Editor";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.clap-vellum-editor";
        d.version = "1.0.0";
        d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
        return d;
    }
    void define_parameters(pulp::state::StateStore& store) override {
        pulp::state::ParamInfo info;
        info.id = 1;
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
        return pulp::vellum::editor_factory<ClapRootView>();
    }
};

std::unique_ptr<pulp::format::Processor> create_clap_root_processor() {
    return std::make_unique<ClapRootProcessor>();
}

} // namespace clap_cases

#include <pulp/format/clap_entry.hpp>
PULP_CLAP_PLUGIN(clap_cases::create_clap_root_processor)

namespace clap_cases {

// A host with params, gui and, when asked, timer-support.
struct ClapHost {
    clap_host_t host{};
    clap_host_params_t params{};
    clap_host_gui_t gui{};
    clap_host_timer_support_t timers{};
    bool offers_timers = false;
    std::vector<clap_id> live_timers;
    clap_id next_timer = 7;

    ClapHost() {
        host.clap_version = CLAP_VERSION;
        host.host_data = this;
        host.name = "Pulp Vellum editor test host";
        host.vendor = "Pulp";
        host.url = "https://pulp.audio";
        host.version = "1";
        host.get_extension = [](const clap_host_t* h, const char* id) -> const void* {
            auto* self = static_cast<ClapHost*>(h->host_data);
            if (std::strcmp(id, CLAP_EXT_PARAMS) == 0)
                return &self->params;
            if (std::strcmp(id, CLAP_EXT_GUI) == 0)
                return &self->gui;
            if (std::strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0)
                return self->offers_timers ? &self->timers : nullptr;
            return nullptr;
        };
        host.request_restart = [](const clap_host_t*) {};
        host.request_process = [](const clap_host_t*) {};
        host.request_callback = [](const clap_host_t*) {};
        params.rescan = [](const clap_host_t*, clap_param_rescan_flags) {};
        params.clear = [](const clap_host_t*, clap_id, clap_param_clear_flags) {};
        params.request_flush = [](const clap_host_t*) {};
        gui.resize_hints_changed = [](const clap_host_t*) {};
        gui.request_resize = [](const clap_host_t*, uint32_t, uint32_t) { return true; };
        gui.request_show = [](const clap_host_t*) { return false; };
        gui.request_hide = [](const clap_host_t*) { return false; };
        gui.closed = [](const clap_host_t*, bool) {};
        timers.register_timer = [](const clap_host_t* h, uint32_t, clap_id* id) {
            auto* self = static_cast<ClapHost*>(h->host_data);
            *id = self->next_timer++;
            self->live_timers.push_back(*id);
            return true;
        };
        timers.unregister_timer = [](const clap_host_t* h, clap_id id) {
            auto& live = static_cast<ClapHost*>(h->host_data)->live_timers;
            for (auto it = live.begin(); it != live.end(); ++it)
                if (*it == id) {
                    live.erase(it);
                    return true;
                }
            return false;
        };
    }
};

// Unset an environment variable for one scope, then put back what was there.
class ClapScopedEnvUnset {
  public:
    explicit ClapScopedEnvUnset(const char* name) : name_(name) {
        if (const char* prev = std::getenv(name))
            prev_ = std::string(prev);
        ::unsetenv(name_.c_str());
    }
    ~ClapScopedEnvUnset() {
        if (prev_)
            ::setenv(name_.c_str(), prev_->c_str(), 1);
    }

  private:
    std::string name_;
    std::optional<std::string> prev_;
};

// The contract GUI is withheld in CI and headless environments; these cases
// open an editor offscreen.
struct ClapEditorEnvironment {
    ClapScopedEnvUnset disable_editor{"PULP_DISABLE_PLUGIN_EDITOR"};
    ClapScopedEnvUnset headless{"PULP_HEADLESS"};
    ClapScopedEnvUnset test_mode{"PULP_TEST_MODE"};
    ClapScopedEnvUnset ci{"CI"};
};

// Clears any host factory a case registers, even when an assertion stops it.
struct ClapFactoryReset {
    ~ClapFactoryReset() {
        PluginViewHost::clear_factory();
    }
};

// A host whose native view never accepts a parent.
class ClapRefusingHost final : public PluginViewHost {
  public:
    explicit ClapRefusingHost(Size size) : size_(size) {}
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

/// One initialized plug-in instance, its GUI extension and an offscreen parent.
struct ClapFixture {
    ClapEditorEnvironment env;
    ClapHost host;
    const clap_plugin_t* plugin = nullptr;
    const clap_plugin_gui_t* gui = nullptr;
    ::vellum::view::View parent_root;
    std::unique_ptr<PluginViewHost> parent;

    explicit ClapFixture(bool offers_timers = false) {
        g_clap_root = {};
        host.offers_timers = offers_timers;
        REQUIRE(clap_entry.init("test"));
        auto* factory = static_cast<const clap_plugin_factory_t*>(
            clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
        REQUIRE(factory != nullptr);
        auto* desc = factory->get_plugin_descriptor(factory, 0);
        plugin = factory->create_plugin(factory, &host.host, desc->id);
        REQUIRE(plugin != nullptr);
        REQUIRE(plugin->init(plugin));
        gui = static_cast<const clap_plugin_gui_t*>(plugin->get_extension(plugin, CLAP_EXT_GUI));
        REQUIRE(gui != nullptr);
    }
    ~ClapFixture() {
        if (plugin != nullptr)
            plugin->destroy(plugin);
        clap_entry.deinit();
    }

    // A second Vellum host stands in for the host's NSView.
    clap_window_t window() {
        if (!parent) {
            parent = PluginViewHost::create(parent_root, PluginViewHost::Size{800, 600});
            REQUIRE(parent != nullptr);
        }
        clap_window_t w{};
        w.api = CLAP_WINDOW_API_COCOA;
        w.cocoa = parent->native_handle();
        return w;
    }
    // Any non-null pointer for a host whose view never attaches.
    clap_window_t stand_in_window() {
        static int stand_in = 0;
        clap_window_t w{};
        w.api = CLAP_WINDOW_API_COCOA;
        w.cocoa = &stand_in;
        return w;
    }
};

} // namespace clap_cases

using namespace clap_cases;

TEST_CASE("A CLAP host opens, sizes and closes a Vellum editor",
          "[pulp-vellum][clap][editor-host]") {
#if !defined(__APPLE__)
    SKIP("Vellum's SDK ships its GPU plug-in view host on macOS only");
#endif
    ClapFixture fx;
    REQUIRE(fx.gui->is_api_supported(fx.plugin, CLAP_WINDOW_API_COCOA, false));
    REQUIRE(fx.gui->create(fx.plugin, CLAP_WINDOW_API_COCOA, false));
    REQUIRE(g_clap_root.root != nullptr);
    auto* host = g_clap_root.root->plugin_view_host();
    REQUIRE(host != nullptr);

    // Before attach: the root's declared preferred size.
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    REQUIRE(fx.gui->get_size(fx.plugin, &width, &height));
    CHECK(width == 400);
    CHECK(height == 300);

    const auto window = fx.window();
    REQUIRE(fx.gui->set_parent(fx.plugin, &window));
    CHECK(g_clap_root.opens == 1);
    CHECK(host->is_attached());

    // The declared hints drive resize negotiation: 4:3 inside [min, max].
    REQUIRE(fx.gui->can_resize(fx.plugin));
    width = 1000;
    height = 1000;
    REQUIRE(fx.gui->adjust_size(fx.plugin, &width, &height));
    CHECK(width == 800);
    CHECK(height == 600);
    REQUIRE(fx.gui->set_size(fx.plugin, 640, 480));
    REQUIRE(fx.gui->get_size(fx.plugin, &width, &height));
    CHECK(width == 640);
    CHECK(height == 480);
    CHECK(host->get_size().width == 640);
    CHECK(host->get_size().height == 480);

    CHECK(fx.gui->show(fx.plugin));
    CHECK(fx.gui->hide(fx.plugin));
    fx.gui->destroy(fx.plugin);
    CHECK(g_clap_root.closes == 1);
    CHECK(g_clap_root.root == nullptr);
}

namespace clap_cases {

// The order of the parameter gesture and value events a flush hands the host.
std::string flushed_param_events(const clap_plugin_t* plugin) {
    struct Out {
        std::string stream;
        clap_output_events_t api{};
    } out;
    out.api.ctx = &out;
    out.api.try_push = [](const clap_output_events_t* list, const clap_event_header_t* event) {
        auto& stream = static_cast<Out*>(list->ctx)->stream;
        if (event->type == CLAP_EVENT_PARAM_GESTURE_BEGIN)
            stream += "B ";
        else if (event->type == CLAP_EVENT_PARAM_GESTURE_END)
            stream += "E ";
        else if (event->type == CLAP_EVENT_PARAM_VALUE)
            stream += "V ";
        return true;
    };
    const auto* params =
        static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    REQUIRE(params != nullptr);
    params->flush(plugin, nullptr, &out.api);
    return out.stream;
}

double clap_param_value(const clap_plugin_t* plugin, clap_id id) {
    const auto* params =
        static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    double value = -1.0;
    REQUIRE(params->get_value(plugin, id, &value));
    return value;
}

} // namespace clap_cases

TEST_CASE("Automation drags a CLAP Vellum editor's knob through one parameter gesture",
          "[pulp-vellum][clap][editor-automation]") {
#if !defined(__APPLE__)
    SKIP("Vellum's SDK ships its GPU plug-in view host on macOS only");
#endif
    ClapFixture fx;
    g_clap_root.gain_knob = true;
    REQUIRE(fx.gui->create(fx.plugin, CLAP_WINDOW_API_COCOA, false));
    const auto window = fx.window();
    REQUIRE(fx.gui->set_parent(fx.plugin, &window));
    auto* session = pulp::format::clap_adapter::contract_gui_session(fx.plugin);
    REQUIRE(session != nullptr);
    REQUIRE(session->editor() != nullptr);
    auto* requests = pulp::format::automation_requests_of(session->editor()->automation());
    REQUIRE(requests != nullptr);

    // The tree names the knob and where a pointer reaches it.
    const auto tree = requests->observe_request("{\"what\":\"tree\"}");
    REQUIRE(tree.status == pulp::format::AutomationStatus::ok);
    const auto reply = choc::json::parse(tree.reply_json);
    CHECK(reply["schema"].getWithDefault<std::string>("") == "pulp.editor-automation.tree/1");
    std::optional<choc::value::Value> gain;
    for (uint32_t i = 0; i < reply["nodes"].size(); ++i)
        if (reply["nodes"][i]["id"].getWithDefault<std::string>("") == "gain")
            gain = choc::value::Value(reply["nodes"][i]);
    REQUIRE(gain.has_value());
    CHECK((*gain)["kind"].getWithDefault<std::string>("") == "knob");
    CHECK((*gain)["hittable"].getWithDefault<bool>(false));
    const double cx =
        (*gain)["x"].getWithDefault<double>(0) + (*gain)["width"].getWithDefault<double>(0) / 2;
    const double cy =
        (*gain)["y"].getWithDefault<double>(0) + (*gain)["height"].getWithDefault<double>(0) / 2;

    // A drag up from its centre turns the parameter, inside one host gesture.
    const double before = clap_param_value(fx.plugin, 1);
    CHECK(flushed_param_events(fx.plugin).empty());
    const auto drag = requests->input_request(
        "{\"type\":\"drag\",\"from\":[" + std::to_string(cx) + "," + std::to_string(cy) +
        "],\"to\":[" + std::to_string(cx) + "," + std::to_string(cy - 60) + "],\"steps\":12}");
    REQUIRE(drag.status == pulp::format::AutomationStatus::ok);
    const auto hit = choc::json::parse(drag.reply_json);
    CHECK(hit["schema"].getWithDefault<std::string>("") == "pulp.editor-automation.input/1");
    CHECK(hit["hit"]["id"].getWithDefault<std::string>("") == "gain");
    CHECK(hit["hit"]["kind"].getWithDefault<std::string>("") == "knob");
    CHECK(clap_param_value(fx.plugin, 1) > before + 0.05);
    const auto events = flushed_param_events(fx.plugin);
    INFO(events);
    CHECK(events.rfind("B V ", 0) == 0);
    CHECK(events.size() >= 6);
    CHECK(events.compare(events.size() - 2, 2, "E ") == 0);

    // A drag that starts outside the editor reaches nothing and changes nothing.
    const double settled = clap_param_value(fx.plugin, 1);
    const auto miss =
        requests->input_request("{\"type\":\"drag\",\"from\":[900,900],\"to\":[900,800]}");
    CHECK(miss.status == pulp::format::AutomationStatus::missed);
    CHECK(clap_param_value(fx.plugin, 1) == settled);
    CHECK(flushed_param_events(fx.plugin).empty());

    // A press left open keeps the host's gesture open until the editor closes.
    const auto press = requests->input_request(
        "{\"type\":\"pointer\",\"phase\":\"down\",\"id\":\"gain\",\"at\":[" + std::to_string(cx) +
        "," + std::to_string(cy) + "]}");
    REQUIRE(press.status == pulp::format::AutomationStatus::ok);
    CHECK(flushed_param_events(fx.plugin) == "B ");

    fx.gui->destroy(fx.plugin);
    CHECK(flushed_param_events(fx.plugin) == "E ");
    CHECK(pulp::format::clap_adapter::contract_gui_session(fx.plugin) == nullptr);
}

TEST_CASE("A CLAP Vellum editor uses the host's timer only when the host offers one",
          "[pulp-vellum][clap][editor-host][timer]") {
#if !defined(__APPLE__)
    SKIP("Vellum's SDK ships its GPU plug-in view host on macOS only");
#endif
    SECTION("with timer-support") {
        ClapFixture fx(/*offers_timers=*/true);
        REQUIRE(fx.gui->create(fx.plugin, CLAP_WINDOW_API_COCOA, false));
        const auto window = fx.window();
        REQUIRE(fx.gui->set_parent(fx.plugin, &window));
        CHECK(fx.host.live_timers.size() == 1);
        fx.gui->destroy(fx.plugin);
        CHECK(fx.host.live_timers.empty());
    }
    SECTION("without timer-support") {
        ClapFixture fx(/*offers_timers=*/false);
        REQUIRE(fx.gui->create(fx.plugin, CLAP_WINDOW_API_COCOA, false));
        const auto window = fx.window();
        REQUIRE(fx.gui->set_parent(fx.plugin, &window));
        CHECK(g_clap_root.opens == 1);
        CHECK(fx.host.live_timers.empty());
        fx.gui->destroy(fx.plugin);
        CHECK(g_clap_root.closes == 1);
    }
}

TEST_CASE("A CLAP host gets no Vellum editor when the view host cannot be created",
          "[pulp-vellum][clap][editor-host][negative]") {
    ClapFactoryReset reset;
    PluginViewHost::set_factory(
        [](::vellum::view::View&,
           const PluginViewHost::Options&) -> std::unique_ptr<PluginViewHost> { return nullptr; });
    ClapFixture fx;
    REQUIRE(fx.gui->create(fx.plugin, CLAP_WINDOW_API_COCOA, false));
    const auto window = fx.stand_in_window();
    CHECK_FALSE(fx.gui->set_parent(fx.plugin, &window));
    CHECK(g_clap_root.opens == 0);
    fx.gui->destroy(fx.plugin);
    CHECK(g_clap_root.closes == 0);
}

TEST_CASE("A CLAP host whose parent refuses the Vellum view never opens the editor",
          "[pulp-vellum][clap][editor-host][negative]") {
    ClapFactoryReset reset;
    ClapRefusingHost* made = nullptr;
    PluginViewHost::set_factory(
        [&made](::vellum::view::View&, const PluginViewHost::Options& options) {
            auto host = std::make_unique<ClapRefusingHost>(options.size);
            made = host.get();
            return std::unique_ptr<PluginViewHost>(std::move(host));
        });
    ClapFixture fx;
    REQUIRE(fx.gui->create(fx.plugin, CLAP_WINDOW_API_COCOA, false));
    REQUIRE(made != nullptr);
    const auto window = fx.stand_in_window();
    CHECK_FALSE(fx.gui->set_parent(fx.plugin, &window));
    CHECK(g_clap_root.opens == 0);
    fx.gui->destroy(fx.plugin);
    CHECK(g_clap_root.closes == 0);
}

#endif // PULP_TEST_VELLUM_CLAP

namespace {

// A root that opts into content-first presentation and reports when its
// content is ready, with a test-controlled timeout.
bool g_content_ready = false;
std::chrono::milliseconds g_presentation_timeout{60'000};

class DeferredView final : public ::vellum::view::View {
  public:
    explicit DeferredView(pulp::vellum::EditorEnv&) {}
    static bool editor_defers_presentation() {
        return true;
    }
    bool editor_content_ready() const {
        return g_content_ready;
    }
    std::chrono::milliseconds editor_presentation_timeout() const {
        return g_presentation_timeout;
    }
};

// A deferring root with no readiness hook: its content is there at attach.
class DeferredNativeView final : public ::vellum::view::View {
  public:
    explicit DeferredNativeView(pulp::vellum::EditorEnv&) {}
    static bool editor_defers_presentation() {
        return true;
    }
};

class EditorOpenedView final : public ::vellum::view::View {
  public:
    explicit EditorOpenedView(pulp::vellum::EditorEnv&) {}
    void editor_opened() {}
};

class DeferredEditorOpenedView final : public ::vellum::view::View {
  public:
    explicit DeferredEditorOpenedView(pulp::vellum::EditorEnv&) {}
    static bool editor_defers_presentation() {
        return true;
    }
    void editor_opened() {}
};

template <typename Root> struct PresentationFixture {
    using PluginViewHost = ::vellum::view::PluginViewHost;

    FactoryReset reset;
    Fixture fixture;
    Context context{*fixture.port};
    Processor processor;
    StubHost* host = nullptr;
    std::optional<bool> deferred;
    std::optional<bool> caller_presents_first_frame;
    std::unique_ptr<pulp::format::Editor> editor;

    template <typename Options>
    static std::optional<bool> requested_caller_presents_first_frame(const Options& options) {
        if constexpr (requires(const Options& o) { o.caller_presents_first_frame; })
            return options.caller_presents_first_frame;
        else
            return std::nullopt;
    }

    PresentationFixture() {
        PluginViewHost::set_factory(
            [this](::vellum::view::View&, const PluginViewHost::Options& options) {
                if constexpr (requires(const PluginViewHost::Options& o) { o.defer_presentation; })
                    deferred = options.defer_presentation;
                else
                    deferred = false;
                caller_presents_first_frame = requested_caller_presents_first_frame(options);
                auto stub = std::make_unique<StubHost>(options.size);
                host = stub.get();
                return stub;
            });
        pulp::vellum::EditorFactory<Root> factory;
        editor = factory.create(processor, context, pulp::format::EditorRole::editor);
        REQUIRE(host != nullptr);
    }

    bool attach() {
        return editor->attach({.kind = pulp::format::NativeParentKind::cocoa_view, .handle = host});
    }
};

struct PresentationGlobals {
    PresentationGlobals() {
        g_content_ready = false;
        g_presentation_timeout = std::chrono::milliseconds{60'000};
    }
    ~PresentationGlobals() {
        g_content_ready = false;
        g_presentation_timeout = std::chrono::milliseconds{60'000};
    }
};

constexpr bool has_presentation_api() {
    return requires(::vellum::view::PluginViewHost& host) { host.resume_presentation(); }&&
        requires(::vellum::view::PluginViewHost::Options & options)
    {
        options.defer_presentation = true;
    };
}

} // namespace

TEST_CASE("A Vellum root that defers presentation presents nothing until its content is ready",
          "[pulp-vellum][editor][presentation]") {
    if constexpr (!has_presentation_api())
        SKIP("installed Vellum SDK has no deferred-presentation host API");
    PresentationGlobals globals;
    PresentationFixture<DeferredView> f;
    REQUIRE(f.deferred == std::optional<bool>{true});
    REQUIRE(f.attach());

    // Attached and ticking, but not ready: the host keeps its native layer.
    for (int i = 0; i < 5; ++i)
        f.editor->idle();
    CHECK(f.host->resume_presentation_calls == 0);
    CHECK(f.host->present_first_frame_calls == 0);
    CHECK_FALSE(f.host->presentation_allowed());

    // Ready: the host presents, exactly once.
    g_content_ready = true;
    f.editor->idle();
    CHECK(f.host->resume_presentation_calls == 1);
    CHECK(f.host->presentation_allowed());
    f.editor->idle();
    CHECK(f.host->resume_presentation_calls == 1);

    // A later attach does not defer again.
    f.editor->detach();
    REQUIRE(f.attach());
    f.editor->idle();
    CHECK(f.host->resume_presentation_calls == 1);
}

TEST_CASE("A deferred Vellum root that never reports ready still presents after its timeout",
          "[pulp-vellum][editor][presentation]") {
    if constexpr (!has_presentation_api())
        SKIP("installed Vellum SDK has no deferred-presentation host API");
    PresentationGlobals globals;
    g_presentation_timeout = std::chrono::milliseconds{0};
    PresentationFixture<DeferredView> f;
    REQUIRE(f.attach());
    // The timeout runs from idle, never from attach itself.
    CHECK(f.host->resume_presentation_calls == 0);
    f.editor->idle();
    CHECK(f.host->resume_presentation_calls == 1);
}

TEST_CASE("A detached deferred Vellum root does not present from a stale timeout",
          "[pulp-vellum][editor][presentation]") {
    if constexpr (!has_presentation_api())
        SKIP("installed Vellum SDK has no deferred-presentation host API");
    PresentationGlobals globals;
    g_presentation_timeout = std::chrono::milliseconds{0};
    PresentationFixture<DeferredView> f;
    REQUIRE(f.attach());
    f.editor->detach();
    f.editor->idle();
    CHECK(f.host->resume_presentation_calls == 0);
}

TEST_CASE("A deferring Vellum root without a readiness hook presents at attach",
          "[pulp-vellum][editor][presentation]") {
    if constexpr (!has_presentation_api())
        SKIP("installed Vellum SDK has no deferred-presentation host API");
    PresentationFixture<DeferredNativeView> f;
    REQUIRE(f.deferred == std::optional<bool>{true});
    CHECK(f.host->resume_presentation_calls == 0);
    REQUIRE(f.attach());
    CHECK(f.host->resume_presentation_calls == 1);
}

TEST_CASE("A Vellum root that does not opt in keeps immediate presentation",
          "[pulp-vellum][editor][presentation]") {
    if constexpr (!has_presentation_api())
        SKIP("installed Vellum SDK has no deferred-presentation host API");
    PresentationFixture<TestView> f;
    REQUIRE(f.deferred == std::optional<bool>{false});
    REQUIRE(f.attach());
    f.editor->idle();
    CHECK(f.host->resume_presentation_calls == 0);
    CHECK(f.host->presentation_allowed());
}

TEST_CASE("A Vellum editor sets caller-first presentation for editor_opened roots",
          "[pulp-vellum][editor][presentation][first-frame]") {
    PresentationFixture<EditorOpenedView> f;
    if (!f.caller_presents_first_frame)
        SKIP("installed Vellum SDK has no caller-first presentation option");
    CHECK(*f.caller_presents_first_frame);
    REQUIRE(f.attach());
}

TEST_CASE("A deferred editor_opened root leaves first presentation to the host",
          "[pulp-vellum][editor][presentation][first-frame]") {
    if constexpr (!has_presentation_api())
        SKIP("installed Vellum SDK has no deferred-presentation host API");
    PresentationFixture<DeferredEditorOpenedView> f;
    if (!f.caller_presents_first_frame)
        SKIP("installed Vellum SDK has no caller-first presentation option");
    REQUIRE(f.deferred == std::optional<bool>{true});
    CHECK_FALSE(*f.caller_presents_first_frame);
    REQUIRE(f.attach());
}

namespace {
// The bytes of a trace recorded around @p open, or nullopt when tracing is
// compiled out (the macros are then no-ops and no session starts).
template <typename Open>
std::optional<std::string> trace_bytes_around(const char* file_name, Open&& open) {
    const auto out = std::filesystem::temp_directory_path() / file_name;
    std::error_code ec;
    std::filesystem::remove(out, ec);
    const bool started = pulp::runtime::Tracing::start({}, out.string());
    open();
    const auto stopped = pulp::runtime::Tracing::stop();
    if (!pulp::runtime::kTracingEnabled) {
        REQUIRE_FALSE(started);
        return std::nullopt;
    }
    REQUIRE(started);
    REQUIRE(stopped.ok);
    std::ifstream in(stopped.path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
} // namespace

// A trace comparing editor stacks measures an open from `editor_attach_begin`
// to the host's `editor_first_present`; the Vellum editor marks the start.
TEST_CASE("A Vellum editor's attach marks editor_attach_begin in a trace",
          "[pulp-vellum][editor][trace]") {
    PresentationFixture<DeferredNativeView> f;
    const auto bytes =
        trace_bytes_around("pulp-vellum-attach-begin.pftrace", [&] { REQUIRE(f.attach()); });
    if (!bytes) {
        SUCCEED("tracing is compiled out: the mark is a no-op");
        return;
    }
    CHECK(bytes->find("editor_attach_begin") != std::string::npos);
    // editor_first_frame times Pulp-UI's synchronous content-first open, which
    // the Vellum editor does not do, so its attach must not claim it.
    CHECK(bytes->find("editor_first_frame") == std::string::npos);
    // Control: a session with the editor already open carries no new mark.
    const auto idle = trace_bytes_around("pulp-vellum-attach-idle.pftrace",
                                         [] { PULP_TRACE_INSTANT("render", "control_instant"); });
    REQUIRE(idle);
    CHECK(idle->find("control_instant") != std::string::npos);
    CHECK(idle->find("editor_attach_begin") == std::string::npos);
}

namespace {
// A root whose open callback lets the editor present the opened tree before
// attach returns, as a plug-in editor's does.
class OpenedView final : public ::vellum::view::View {
  public:
    explicit OpenedView(pulp::vellum::EditorEnv&) {}
    void editor_opened() {}
};
} // namespace

// One trace holds an editor open end to end: the Vellum editor's attach marks
// `editor_attach_begin` from this image, and the Vellum host marks
// `editor_first_present` from the Vellum libraries. Both reach the one session
// only when Pulp traces through the Vellum foundation's Perfetto; a Perfetto of
// this image's own would take the attach mark into a runtime nobody started.
TEST_CASE("One trace holds a Vellum editor's attach and its first present",
          "[pulp-vellum][editor][trace]") {
#if !defined(PULP_TRACING_EXTERNAL_RUNTIME) || !PULP_TRACING_EXTERNAL_RUNTIME || !defined(__APPLE__)
    SKIP("needs a macOS tracing build that traces through a tracing Vellum SDK");
#else
    REQUIRE(pulp::vellum::register_editor_dawn_bootstrap("com.pulp.test-vellum"));
    Fixture fixture;
    Context context(*fixture.port);
    context.offscreen = true;
    Processor processor;
    pulp::vellum::EditorFactory<OpenedView> factory;
    auto editor = factory.create(processor, context, pulp::format::EditorRole::editor);
    REQUIRE(editor);
    ::vellum::view::View parent_root;
    auto parent = ::vellum::view::PluginViewHost::create(
        parent_root, ::vellum::view::PluginViewHost::Size{400, 300});
    REQUIRE(parent != nullptr);

    const auto bytes = trace_bytes_around("pulp-vellum-open-end-to-end.pftrace", [&] {
        REQUIRE(editor->attach({.kind = pulp::format::NativeParentKind::cocoa_view,
                                .handle = parent->native_handle()}));
        editor->idle();
    });
    REQUIRE(bytes);
    CHECK(bytes->find("editor_attach_begin") != std::string::npos);
    CHECK(bytes->find("editor_first_present") != std::string::npos);
    editor->detach();
    editor->invalidate();
#endif
}

// ── A VST3 host opening a Vellum editor ─────────────────────────────────────
//
// PulpVst3Processor::createView() returns the view-free ContractPlugView,
// which drives a pulp::vellum::Editor and the Vellum PluginViewHost it owns.
// Each case stands in for the DAW and calls the IPlugView methods a host
// calls, then checks what the Vellum root and its host saw. Rendering stays
// offscreen: the parent is another Vellum host's native view, never shown.

#if defined(PULP_TEST_VELLUM_VST3)

#include <pulp/format/vst3_adapter.hpp>
#include <pulp/format/vst3_contract_view.hpp>

#include <pluginterfaces/base/keycodes.h>
#include <pluginterfaces/vst/ivsthostapplication.h>
#include <public.sdk/source/common/pluginview.h>

#include <vellum/view/text_editor.hpp>

#if defined(__APPLE__)
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#endif

#include <cstdlib>
#include <fstream>
#include <string>

using pulp::format::vst3::ContractPlugView;
using pulp::format::vst3::PulpVst3Processor;

namespace vst3_cases {

using PluginViewHost = ::vellum::view::PluginViewHost;

/// What the root saw, reset by each case.
struct Vst3RootLog {
    int opens = 0;
    int closes = 0;
    ::vellum::view::View* root = nullptr;
    ::vellum::view::TextEditor* field = nullptr;
};
Vst3RootLog g_vst3_root;

/// An aspect-locked root with one text field.
class Vst3FieldView final : public ::vellum::view::View {
  public:
    explicit Vst3FieldView(pulp::vellum::EditorEnv&) {
        auto field = std::make_unique<::vellum::view::TextEditor>();
        g_vst3_root.field = field.get();
        add_child(std::move(field));
        g_vst3_root.root = this;
    }
    ~Vst3FieldView() override {
        g_vst3_root.root = nullptr;
        g_vst3_root.field = nullptr;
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
        ++g_vst3_root.opens;
    }
    void editor_closing() {
        ++g_vst3_root.closes;
    }
};

class Vst3FieldProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Vellum VST3 Editor";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.vst3-vellum-editor";
        d.version = "1.0.0";
        d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
        return d;
    }
    void define_parameters(pulp::state::StateStore& store) override {
        pulp::state::ParamInfo info;
        info.id = 1;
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
        return pulp::vellum::editor_factory<Vst3FieldView>();
    }
};

std::unique_ptr<pulp::format::Processor> create_vst3_field_processor() {
    return std::make_unique<Vst3FieldProcessor>();
}

class Vst3HostApp final : public Steinberg::Vst::IHostApplication {
  public:
    Steinberg::tresult PLUGIN_API getName(Steinberg::Vst::String128 name) override {
        name[0] = 0;
        return Steinberg::kResultTrue;
    }
    Steinberg::tresult PLUGIN_API createInstance(Steinberg::TUID, Steinberg::TUID,
                                                 void** obj) override {
        if (obj)
            *obj = nullptr;
        return Steinberg::kNotImplemented;
    }
    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
        if (Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::Vst::IHostApplication::iid) ||
            Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::FUnknown::iid)) {
            *obj = static_cast<Steinberg::Vst::IHostApplication*>(this);
            return Steinberg::kResultTrue;
        }
        *obj = nullptr;
        return Steinberg::kNoInterface;
    }
    Steinberg::uint32 PLUGIN_API addRef() override {
        return 1;
    }
    Steinberg::uint32 PLUGIN_API release() override {
        return 1;
    }
};

// Unset an environment variable for one scope, then put back what was there.
class Vst3ScopedEnvUnset {
  public:
    explicit Vst3ScopedEnvUnset(const char* name) : name_(name) {
        if (const char* prev = std::getenv(name))
            prev_ = std::string(prev);
        ::unsetenv(name_.c_str());
    }
    ~Vst3ScopedEnvUnset() {
        if (prev_)
            ::setenv(name_.c_str(), prev_->c_str(), 1);
    }

  private:
    std::string name_;
    std::optional<std::string> prev_;
};

// createView() refuses editors in CI and headless environments; these cases
// open one offscreen.
struct Vst3EditorEnvironment {
    Vst3ScopedEnvUnset disable_editor{"PULP_DISABLE_PLUGIN_EDITOR"};
    Vst3ScopedEnvUnset headless{"PULP_HEADLESS"};
    Vst3ScopedEnvUnset test_mode{"PULP_TEST_MODE"};
    Vst3ScopedEnvUnset ci{"CI"};
};

// Clears any host factory a case registers, even when an assertion stops it.
struct Vst3FactoryReset {
    ~Vst3FactoryReset() {
        PluginViewHost::clear_factory();
    }
};

// Both focus slots are process-global; leave them clear between cases.
struct Vst3FocusReset {
    Vst3FocusReset() {
        ::vellum::view::View::focused_input_ = nullptr;
        ::vellum::view::View::active_overlay_ = nullptr;
    }
    ~Vst3FocusReset() {
        ::vellum::view::View::focused_input_ = nullptr;
        ::vellum::view::View::active_overlay_ = nullptr;
    }
};

// A host whose native view never accepts a parent.
class Vst3RefusingHost final : public PluginViewHost {
  public:
    explicit Vst3RefusingHost(Size size) : size_(size) {}
    ::vellum::view::NativeViewHandle native_handle() override {
        return this;
    }
    void attach_to_parent(::vellum::view::NativeViewHandle) override {}
    bool is_attached() const noexcept override {
        return false;
    }
    void detach() override {
        ++detaches;
    }
    void repaint() override {}
    void set_size(uint32_t width, uint32_t height) override {
        size_ = {width, height};
    }
    Size get_size() const override {
        return size_;
    }

    int detaches = 0;

  private:
    Size size_;
};

/// The adapter, its host-side objects and the offscreen parent view.
struct Vst3Fixture {
    Vst3EditorEnvironment env;
    Vst3FocusReset focus;
    Vst3HostApp host_app;
    PulpVst3Processor processor{create_vst3_field_processor};
    ::vellum::view::View parent_root;
    std::unique_ptr<PluginViewHost> parent;

    Vst3Fixture() {
        g_vst3_root = {};
        REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    }
    ~Vst3Fixture() {
        processor.terminate();
    }

    // A second Vellum host stands in for the DAW's NSView.
    void* native_parent() {
        if (!parent) {
            parent = PluginViewHost::create(parent_root, PluginViewHost::Size{800, 600});
            REQUIRE(parent != nullptr);
        }
        return parent->native_handle();
    }

    ContractPlugView* create_view() {
        auto* raw = processor.createView(Steinberg::Vst::ViewType::kEditor);
        REQUIRE(raw != nullptr);
        auto* view = dynamic_cast<ContractPlugView*>(raw);
        REQUIRE(view != nullptr);
        return view;
    }
};

Steinberg::tresult press(ContractPlugView& view, Steinberg::char16 key, Steinberg::int16 code,
                         Steinberg::int16 modifiers = 0) {
    return view.onKeyDown(key, code, modifiers);
}

/// A PNG decoded to 8-bit sRGB RGBA, rows top to bottom.
struct DecodedPng {
    std::size_t width = 0;
    std::size_t height = 0;
    std::vector<std::uint8_t> rgba;
};

DecodedPng decode_png_rgba(const std::vector<std::uint8_t>& png) {
    DecodedPng out;
#if defined(__APPLE__)
    CFDataRef data = CFDataCreate(nullptr, png.data(), static_cast<CFIndex>(png.size()));
    CGImageSourceRef source = CGImageSourceCreateWithData(data, nullptr);
    CFRelease(data);
    if (!source)
        return out;
    CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    CFRelease(source);
    if (!image)
        return out;
    out.width = CGImageGetWidth(image);
    out.height = CGImageGetHeight(image);
    out.rgba.resize(out.width * out.height * 4);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context =
        CGBitmapContextCreate(out.rgba.data(), out.width, out.height, 8, out.width * 4, space,
                              kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(space);
    CGContextDrawImage(context, CGRectMake(0, 0, out.width, out.height), image);
    CGContextRelease(context);
    CGImageRelease(image);
#else
    (void)png;
#endif
    return out;
}

} // namespace vst3_cases

using namespace vst3_cases;

namespace pulp::format::vst3 {

// The create_view() path is not part of this test; a processor here always
// supplies an editor factory, so this is never reached.
Steinberg::IPlugView* make_plug_view(Processor&, state::StateStore&, runtime::AliveToken::Handle,
                                     std::shared_ptr<RememberedEditorSize>) {
    FAIL("a Vellum editor never takes the create_view() path");
    return nullptr;
}

} // namespace pulp::format::vst3

TEST_CASE("A VST3 host opens, sizes and closes a Vellum editor",
          "[pulp-vellum][vst3][editor-host]") {
#if !defined(__APPLE__)
    SKIP("Vellum's SDK ships its GPU plug-in view host on macOS only");
#endif
    Vst3Fixture fx;
    auto* view = fx.create_view();
    REQUIRE(g_vst3_root.root != nullptr);
    auto* host = g_vst3_root.root->plugin_view_host();
    REQUIRE(host != nullptr);

    // Before attach: the root's declared preferred size.
    Steinberg::ViewRect rect;
    REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
    CHECK(rect.getWidth() == 400);
    CHECK(rect.getHeight() == 300);

    REQUIRE(view->attached(fx.native_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    CHECK(g_vst3_root.opens == 1);
    CHECK(host->is_attached());

    // The declared hints drive resize negotiation: 4:3 inside [min, max].
    REQUIRE(view->canResize() == Steinberg::kResultTrue);
    Steinberg::ViewRect proposed(0, 0, 1000, 1000);
    REQUIRE(view->checkSizeConstraint(&proposed) == Steinberg::kResultTrue);
    CHECK(proposed.getWidth() == 800);
    CHECK(proposed.getHeight() == 600);
    Steinberg::ViewRect resized(0, 0, 640, 480);
    REQUIRE(view->onSize(&resized) == Steinberg::kResultTrue);
    REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
    CHECK(rect.getWidth() == 640);
    CHECK(rect.getHeight() == 480);
    CHECK(host->get_size().width == 640);
    CHECK(host->get_size().height == 480);

    REQUIRE(view->removed() == Steinberg::kResultTrue);
    CHECK(g_vst3_root.closes == 1);
    CHECK_FALSE(host->is_attached());
    view->release();
}

TEST_CASE("A VST3 host's Vellum editor paints its root through the macOS view host",
          "[pulp-vellum][vst3][editor-host][capture]") {
#if !defined(__APPLE__)
    SKIP("Vellum's SDK ships its GPU plug-in view host on macOS only");
#endif
    Vst3Fixture fx;
    auto* view = fx.create_view();
    REQUIRE(g_vst3_root.root != nullptr);
    // A colour no default theme paints, so a match proves the root's own paint.
    g_vst3_root.root->set_background_color(::vellum::canvas::Color::rgba8(0x1e, 0x90, 0xff));
    REQUIRE(view->attached(fx.native_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    auto* host = g_vst3_root.root->plugin_view_host();
    REQUIRE(host != nullptr);
    CHECK(host->is_gpu_backed());
    host->present_first_frame();

    const auto png = host->capture_back_buffer_png();
    REQUIRE_FALSE(png.empty());
    if (const char* out = std::getenv("PULP_VELLUM_HOST_CAPTURE_PNG"))
        std::ofstream(out, std::ios::binary)
            .write(reinterpret_cast<const char*>(png.data()),
                   static_cast<std::streamsize>(png.size()));
    const auto image = vst3_cases::decode_png_rgba(png);
    REQUIRE(image.width > 0);
    // The back buffer is in device pixels: at least the editor's 400x300.
    CHECK(image.width >= 400);
    CHECK(image.height >= 300);
    // Sample the lower right quarter, away from the text field the root lays
    // out along its top edge.
    const std::size_t at = ((image.height * 3 / 4) * image.width + image.width * 3 / 4) * 4;
    REQUIRE(at + 3 < image.rgba.size());
    INFO("rgba " << int(image.rgba[at]) << "," << int(image.rgba[at + 1]) << ","
                 << int(image.rgba[at + 2]) << "," << int(image.rgba[at + 3]));
    CHECK(image.rgba[at] == 0x1e);
    CHECK(image.rgba[at + 1] == 0x90);
    CHECK(image.rgba[at + 2] == 0xff);
    CHECK(image.rgba[at + 3] == 0xff);

    REQUIRE(view->removed() == Steinberg::kResultTrue);
    view->release();
}

TEST_CASE("A VST3 host's Space reaches a focused Vellum text field and nothing else",
          "[pulp-vellum][vst3][editor-host][keys]") {
#if !defined(__APPLE__)
    SKIP("Vellum's SDK ships its GPU plug-in view host on macOS only");
#endif
    Vst3Fixture fx;
    auto* view = fx.create_view();
    REQUIRE(view->attached(fx.native_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(g_vst3_root.field != nullptr);

    // Nothing focused: Space stays the host's transport key.
    CHECK(press(*view, u' ', Steinberg::KEY_SPACE) == Steinberg::kResultFalse);
    CHECK(g_vst3_root.field->get_text().empty());

    g_vst3_root.field->claim_input_focus();
    // A focused field takes Space as text, and the host does not also act on it.
    CHECK(press(*view, u' ', Steinberg::KEY_SPACE) == Steinberg::kResultTrue);
    CHECK(g_vst3_root.field->get_text() == " ");
    CHECK(press(*view, u' ', Steinberg::KEY_SPACE, Steinberg::kShiftKey) == Steinberg::kResultTrue);
    CHECK(g_vst3_root.field->get_text() == "  ");
    // The release, a Command chord and any other key stay with the host or
    // the native view's own key path.
    CHECK(view->onKeyUp(u' ', Steinberg::KEY_SPACE, 0) == Steinberg::kResultFalse);
    CHECK(press(*view, u' ', Steinberg::KEY_SPACE, Steinberg::kCommandKey) ==
          Steinberg::kResultFalse);
    CHECK(press(*view, u'a', 0) == Steinberg::kResultFalse);
    CHECK(g_vst3_root.field->get_text() == "  ");

    REQUIRE(view->removed() == Steinberg::kResultTrue);
    view->release();
}

TEST_CASE("A VST3 host gets no Vellum editor when the view host cannot be created",
          "[pulp-vellum][vst3][editor-host][negative]") {
    Vst3FactoryReset reset;
    PluginViewHost::set_factory(
        [](::vellum::view::View&,
           const PluginViewHost::Options&) -> std::unique_ptr<PluginViewHost> { return nullptr; });
    Vst3Fixture fx;
    auto* view = fx.create_view();
    int parent_stand_in = 0;
    CHECK(view->attached(&parent_stand_in, Steinberg::kPlatformTypeNSView) ==
          Steinberg::kResultFalse);
    CHECK(g_vst3_root.opens == 0);
    view->removed();
    CHECK(g_vst3_root.closes == 0);
    view->release();
}

TEST_CASE("A VST3 host whose parent refuses the Vellum view never opens the editor",
          "[pulp-vellum][vst3][editor-host][negative]") {
    Vst3FactoryReset reset;
    Vst3RefusingHost* made = nullptr;
    PluginViewHost::set_factory(
        [&made](::vellum::view::View&, const PluginViewHost::Options& options) {
            auto host = std::make_unique<Vst3RefusingHost>(options.size);
            made = host.get();
            return std::unique_ptr<PluginViewHost>(std::move(host));
        });
    Vst3Fixture fx;
    auto* view = fx.create_view();
    REQUIRE(made != nullptr);
    int parent_stand_in = 0;
    CHECK(view->attached(&parent_stand_in, Steinberg::kPlatformTypeNSView) ==
          Steinberg::kResultFalse);
    CHECK(g_vst3_root.opens == 0);
    // Nothing opened, so nothing closes; a later removed() is not a second close.
    view->removed();
    CHECK(g_vst3_root.closes == 0);
    view->release();
}

#endif // PULP_TEST_VELLUM_VST3

// AutoUi on Vellum views: the generated editor over a processor's parameters.
namespace {

struct AutoUiFixture {
    pulp::state::StateStore store;
    std::unique_ptr<pulp::format::StateStoreParamPort> port;
    std::unique_ptr<pulp::vellum::ParamPortModel> model;

    void add(pulp::state::ParamID id, std::string name, std::string unit,
             pulp::state::ParamRange range, int group = 0) {
        pulp::state::ParamInfo info;
        info.id = id;
        info.name = std::move(name);
        info.unit = std::move(unit);
        info.range = range;
        info.group_id = group;
        store.add_parameter(info);
    }
    // The port snapshots the parameter list, so it is made after they are.
    std::unique_ptr<::vellum::view::View> build() {
        port = std::make_unique<pulp::format::StateStoreParamPort>(store);
        model = std::make_unique<pulp::vellum::ParamPortModel>(*port);
        return pulp::vellum::AutoUi::build(*port, *model);
    }
};

template <typename Widget> Widget* auto_ui_widget(::vellum::view::View& view, std::string_view id) {
    if (view.id() == id)
        if (auto* widget = dynamic_cast<Widget*>(&view))
            return widget;
    for (std::size_t i = 0; i < view.child_count(); ++i)
        if (auto* widget = auto_ui_widget<Widget>(*view.child_at(i), id))
            return widget;
    return nullptr;
}

} // namespace

TEST_CASE("Vellum AutoUi builds a knob tile per parameter with its rows below the dial",
          "[pulp-vellum][auto-ui]") {
    using namespace ::vellum::view;
    AutoUiFixture fixture;
    fixture.add(1, "Gain", "dB", {-60.0f, 12.0f, 0.0f});
    fixture.add(2, "Mix", "%", {0.0f, 100.0f, 100.0f});
    fixture.add(3, "Bypass", "", {0.0f, 1.0f, 0.0f, 1.0f});
    auto root = fixture.build();
    REQUIRE(root);

    // root: [title, body]; body: [grid]; grid: one tile per parameter.
    REQUIRE(root->child_count() == 2);
    auto* body = root->child_at(1);
    REQUIRE(body->child_count() == 1);
    auto* grid = body->child_at(0);
    REQUIRE(grid->child_count() == 3);

    auto* gain_tile = grid->child_at(0);
    REQUIRE(gain_tile->child_count() == 3);
    auto* gain = dynamic_cast<Knob*>(gain_tile->child_at(0));
    REQUIRE(gain);
    CHECK_FALSE(gain->show_label());
    CHECK_FALSE(gain->show_value());
    auto* name = dynamic_cast<Label*>(gain_tile->child_at(1));
    auto* value = dynamic_cast<Label*>(gain_tile->child_at(2));
    REQUIRE(name);
    REQUIRE(value);
    CHECK(name->text() == "Gain");
    CHECK(value->text() == "0.00 dB");
    CHECK(auto_ui_widget<Toggle>(*root, "Bypass") != nullptr);
}

TEST_CASE("Vellum AutoUi opens large enough to fit every parameter",
          "[pulp-vellum][auto-ui][fit]") {
    using namespace ::vellum::view;
    for (std::size_t n :
         {std::size_t{1}, std::size_t{4}, std::size_t{7}, std::size_t{16}, std::size_t{32}}) {
        AutoUiFixture fixture;
        for (std::size_t i = 1; i <= n; ++i)
            fixture.add(static_cast<pulp::state::ParamID>(i), "P" + std::to_string(i), "",
                        {0.0f, 1.0f, 0.5f});
        auto root = fixture.build();
        const auto fit = pulp::vellum::AutoUi::preferred_size(*fixture.port);
        INFO("n=" << n << " fit=" << fit.width << "x" << fit.height);
        CHECK(fit.width >= 320);
        CHECK(fit.height >= 240);
        root->set_bounds(
            {0.0f, 0.0f, static_cast<float>(fit.width), static_cast<float>(fit.height)});
        root->layout_children();
        auto* body = dynamic_cast<ScrollView*>(root->child_at(1));
        REQUIRE(body);
        CHECK(body->content_size().height <= body->local_bounds().height + 1.0f);
        CHECK_FALSE(body->wants_wheel_scroll());
        CHECK(auto_ui_widget<Knob>(*root, "P" + std::to_string(n)) != nullptr);
    }
}

TEST_CASE("Vellum AutoUi takes any size where the host fixes the area",
          "[pulp-vellum][auto-ui][fit]") {
    using pulp::vellum::detail::auto_ui::generated_editor_size;
    constexpr auto desktop = generated_editor_size({320, 302}, false);
    STATIC_REQUIRE(desktop.max_width == 640);
    STATIC_REQUIRE(desktop.max_height == 604);
    STATIC_REQUIRE(desktop.aspect_ratio > 1.0);

    // An iPad gives the editor far more than twice its design size.
    constexpr auto ios = generated_editor_size({320, 302}, true);
    STATIC_REQUIRE(ios.preferred_width == 320);
    STATIC_REQUIRE(ios.preferred_height == 302);
    std::uint32_t width = 1000;
    std::uint32_t height = 1068;
    REQUIRE(pulp::format::detail::constrain_to_hints(ios, width, height));
    CHECK(width == 1000);
    CHECK(height == 1068);

    // A declared maximum is the processor's own size, whatever else is default.
    using pulp::vellum::detail::auto_ui::keeps_default_size;
    STATIC_REQUIRE(keeps_default_size({}));
    constexpr pulp::format::ViewSize wide{.max_width = 480};
    constexpr pulp::format::ViewSize high{.max_height = 480};
    STATIC_REQUIRE_FALSE(keeps_default_size(wide));
    STATIC_REQUIRE_FALSE(keeps_default_size(high));
    constexpr pulp::format::ViewSize designed{.design_width = 800, .design_height = 600};
    STATIC_REQUIRE_FALSE(keeps_default_size(designed));
}

TEST_CASE("Vellum AutoUi shows registered groups as sections and keeps the rest in Other",
          "[pulp-vellum][auto-ui][groups]") {
    using namespace ::vellum::view;
    AutoUiFixture fixture;
    fixture.store.add_group({1, "Registered", 0});
    fixture.add(1, "Registered param", "", {0.0f, 1.0f, 0.5f}, 1);
    fixture.add(2, "Unknown group param", "", {0.0f, 1.0f, 0.5f}, 999);
    fixture.add(3, "Ungrouped param", "", {0.0f, 1.0f, 0.5f});
    auto root = fixture.build();
    root->set_bounds({0, 0, 400, 300});
    root->layout_children();

    auto* body = dynamic_cast<ScrollView*>(root->child_at(1));
    REQUIRE(body);
    REQUIRE(body->child_count() == 1);
    auto* content = body->child_at(0);
    REQUIRE(content->child_count() == 2);
    auto* registered = dynamic_cast<GroupBox*>(content->child_at(0));
    auto* other = dynamic_cast<GroupBox*>(content->child_at(1));
    REQUIRE(registered);
    REQUIRE(other);
    CHECK(registered->title() == "Registered");
    CHECK(other->title() == "Other");
    CHECK(auto_ui_widget<Knob>(*root, "Unknown group param") != nullptr);
    CHECK(auto_ui_widget<Knob>(*root, "Ungrouped param") != nullptr);
}

TEST_CASE("Vellum AutoUi controls write back through one host gesture each",
          "[pulp-vellum][auto-ui][gesture]") {
    using namespace ::vellum::view;
    AutoUiFixture fixture;
    fixture.add(1, "Frequency", "Hz", {55.0f, 1760.0f, 440.0f});
    fixture.add(2, "Bypass", "", {0.0f, 1.0f, 0.0f, 1.0f});
    std::vector<pulp::state::ParamID> begins;
    std::vector<pulp::state::ParamID> ends;
    fixture.store.set_gesture_callbacks([&](pulp::state::ParamID id) { begins.push_back(id); },
                                        [&](pulp::state::ParamID id) { ends.push_back(id); });
    auto root = fixture.build();
    auto* frequency = auto_ui_widget<Knob>(*root, "Frequency");
    auto* bypass = auto_ui_widget<Toggle>(*root, "Bypass");
    REQUIRE(frequency);
    REQUIRE(bypass);
    REQUIRE(frequency->on_gesture_begin);
    REQUIRE(frequency->on_gesture_end);

    frequency->on_gesture_begin();
    frequency->on_change(0.75f);
    frequency->on_change(0.80f);
    frequency->on_gesture_end();
    bypass->on_toggle(true);

    CHECK(fixture.store.get_normalized(1) == Catch::Approx(0.80f).margin(0.001f));
    CHECK(fixture.store.get_normalized(2) == Catch::Approx(1.0f).margin(0.001f));
    CHECK(begins == std::vector<pulp::state::ParamID>{1, 2});
    CHECK(ends == std::vector<pulp::state::ParamID>{1, 2});
    CHECK(fixture.store.open_gesture_count() == 0);
}

TEST_CASE("Vellum AutoUi knobs and value rows follow automation", "[pulp-vellum][auto-ui]") {
    using namespace ::vellum::view;
    AutoUiFixture fixture;
    fixture.add(7, "Cutoff", "Hz", {0.0f, 100.0f, 50.0f});
    auto root = fixture.build();
    auto* knob = auto_ui_widget<Knob>(*root, "Cutoff");
    REQUIRE(knob);
    std::vector<pulp::state::ParamID> begins;
    fixture.store.set_gesture_callbacks([&](pulp::state::ParamID id) { begins.push_back(id); },
                                        [](pulp::state::ParamID) {});

    fixture.store.set_value(7, 80.0f);
    fixture.store.pump_listeners();
    CHECK(knob->value() == Catch::Approx(0.8f).margin(1e-5f));
    auto* tile = knob->parent();
    REQUIRE(tile);
    auto* row = dynamic_cast<Label*>(tile->child_at(2));
    REQUIRE(row);
    CHECK(row->text() == "80.0 Hz");
    // Automation is not an edit: nothing opened a gesture.
    CHECK(begins.empty());
}

TEST_CASE("Vellum AutoUi editor opens at the fit size unless the processor declares one",
          "[pulp-vellum][auto-ui][editor]") {
    struct SizedProcessor final : public pulp::format::Processor {
        pulp::format::PluginDescriptor descriptor() const override {
            return {};
        }
        void define_parameters(pulp::state::StateStore&) override {}
        void prepare(const pulp::format::PrepareContext&) override {}
        void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                     pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                     const pulp::format::ProcessContext&) override {}
        std::pair<uint32_t, uint32_t> editor_size() const override {
            return declared;
        }
        std::pair<uint32_t, uint32_t> declared{400, 300};
    };
    FactoryReset reset;
    ::vellum::view::PluginViewHost::set_factory(
        [](::vellum::view::View&, const ::vellum::view::PluginViewHost::Options& options) {
            return std::make_unique<StubHost>(options.size);
        });
    AutoUiFixture fixture;
    for (pulp::state::ParamID id = 1; id <= 16; ++id)
        fixture.add(id, "P" + std::to_string(id), "", {0.0f, 1.0f, 0.5f});
    fixture.port = std::make_unique<pulp::format::StateStoreParamPort>(fixture.store);
    Context context(*fixture.port);
    const auto fit = pulp::vellum::AutoUi::preferred_size(*fixture.port);
    REQUIRE((fit.width != 400 || fit.height != 300));
    auto* factory = pulp::vellum::auto_ui_editor_factory();
    REQUIRE(factory);

    SizedProcessor by_default;
    auto fitted = factory->create(by_default, context, pulp::format::EditorRole::editor);
    REQUIRE(fitted);
    CHECK(fitted->size().width == fit.width);
    CHECK(fitted->size().height == fit.height);
    CHECK(fitted->size_hints().aspect_ratio > 0.0);

    SizedProcessor declared;
    declared.declared = {500, 260};
    auto kept = factory->create(declared, context, pulp::format::EditorRole::editor);
    REQUIRE(kept);
    CHECK(kept->size().width == 500);
    CHECK(kept->size().height == 260);
}

// ── ViewEditorFactory: a create_view()-shaped tree on the editor-host contract ──
// Its own namespace: the fixtures above use the same short names.
namespace view_editor_test {

using pulp::format::EditorRole;
using pulp::format::NativeParent;
using pulp::format::NativeParentKind;
using PluginViewHost = ::vellum::view::PluginViewHost;

class Context final : public pulp::format::EditorContext {
  public:
    explicit Context(pulp::format::ParamPort& params) : params_(params) {}
    pulp::format::ParamPort& params() override {
        return params_;
    }
    pulp::format::VisualPort* visuals() override {
        return nullptr;
    }
    bool request_resize(const pulp::format::EditorSize& size) override {
        ++resize_requests;
        requested = size;
        return accept_resize;
    }
    bool host_action(const pulp::format::HostActionRequest&) override {
        return false;
    }
    pulp::format::EditorHostKind host_kind() const override {
        return pulp::format::EditorHostKind::plugin;
    }

    int resize_requests = 0;
    pulp::format::EditorSize requested;
    bool accept_resize = true;

  private:
    pulp::format::ParamPort& params_;
};

class Processor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    pulp::format::ViewSize view_size() const override {
        return hints;
    }

    pulp::format::ViewSize hints{.preferred_width = 640, .preferred_height = 360};
};

class StubHost final : public PluginViewHost {
  public:
    explicit StubHost(Size size) : size_(size) {}
    ::vellum::view::NativeViewHandle native_handle() override {
        return this;
    }
    void attach_to_parent(::vellum::view::NativeViewHandle parent) override {
        attached_ = parent == this;
    }
    bool is_attached() const noexcept override {
        return attached_;
    }
    void detach() override {
        attached_ = false;
    }
    void repaint() override {}
    void set_size(uint32_t width, uint32_t height) override {
        size_ = {width, height};
    }
    Size get_size() const override {
        return size_;
    }

  private:
    Size size_;
    bool attached_ = false;
};

struct Events {
    int opened = 0;
    int closing = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> resized;
    int open_gestures_at_closing = -1;
    ::vellum::view::View* last_view = nullptr;
    std::vector<::vellum::view::View*> open_views;
};

// Every role the factory builds gets this tree; tests count what it sees.
class PluginView final : public ::vellum::view::View {};

struct Fixture {
    pulp::state::StateStore store;
    Processor processor;
    std::unique_ptr<pulp::format::StateStoreParamPort> port;
    std::unique_ptr<Context> context;
    Events events;
    int makes = 0;
    bool make_null = false;
    StubHost* host = nullptr;

    Fixture() {
        pulp::state::ParamInfo info;
        info.id = 1;
        info.name = "Gain";
        info.range = {0.0f, 1.0f, 0.5f};
        store.add_parameter(info);
        processor.set_state_store(&store);
        port = std::make_unique<pulp::format::StateStoreParamPort>(store);
        context = std::make_unique<Context>(*port);
        PluginViewHost::set_factory(
            [this](::vellum::view::View&, const PluginViewHost::Options& options) {
                auto stub = std::make_unique<StubHost>(options.size);
                host = stub.get();
                return stub;
            });
    }
    ~Fixture() {
        PluginViewHost::clear_factory();
    }

    pulp::vellum::ViewEditorFactory factory() {
        pulp::vellum::ViewEditorHooks hooks;
        hooks.opened = [this](pulp::format::Processor& p, ::vellum::view::View& v) {
            CHECK(&p == &processor);
            ++events.opened;
            events.last_view = &v;
            events.open_views.push_back(&v);
        };
        hooks.resized = [this](pulp::format::Processor&, ::vellum::view::View&, std::uint32_t w,
                               std::uint32_t h) { events.resized.emplace_back(w, h); };
        hooks.closing = [this](pulp::format::Processor&, ::vellum::view::View& v) {
            ++events.closing;
            events.open_gestures_at_closing = static_cast<int>(store.open_gesture_count());
            // The view that closes is one that opened and has not closed yet.
            auto it = std::find(events.open_views.begin(), events.open_views.end(), &v);
            CHECK(it != events.open_views.end());
            if (it != events.open_views.end())
                events.open_views.erase(it);
        };
        return pulp::vellum::ViewEditorFactory(
            [this](pulp::format::Processor&, EditorRole) -> std::unique_ptr<::vellum::view::View> {
                ++makes;
                if (make_null)
                    return nullptr;
                return std::make_unique<PluginView>();
            },
            std::move(hooks));
    }

    NativeParent parent() const {
        return {.kind = NativeParentKind::cocoa_view, .handle = host};
    }
};

TEST_CASE("A view editor builds its view at create and reports no editor for a null view",
          "[pulp-vellum][view-editor]") {
    Fixture f;
    auto factory = f.factory();
    CHECK(factory.supports(EditorRole::editor));
    CHECK(factory.supports(EditorRole::inspector));
    CHECK_FALSE(factory.supports(EditorRole::settings));
    CHECK(factory.create(f.processor, *f.context, EditorRole::settings) == nullptr);
    CHECK(f.makes == 0);

    f.make_null = true;
    CHECK(factory.create(f.processor, *f.context, EditorRole::editor) == nullptr);
    CHECK(f.makes == 1);

    f.make_null = false;
    auto editor = factory.create(f.processor, *f.context, EditorRole::editor);
    REQUIRE(editor != nullptr);
    CHECK(f.makes == 2);
    CHECK(f.events.opened == 0);
}

TEST_CASE("A view editor fires opened only at a native attach, and closing once per attach",
          "[pulp-vellum][view-editor][lifecycle]") {
    Fixture f;
    auto factory = f.factory();
    auto editor = factory.create(f.processor, *f.context, EditorRole::editor);
    REQUIRE(editor != nullptr);
    REQUIRE(f.host != nullptr);

    // Offscreen attach and a failed attach open nothing.
    CHECK(editor->attach({.kind = NativeParentKind::none}));
    CHECK_FALSE(editor->attach({.kind = NativeParentKind::cocoa_view, .handle = &f}));
    CHECK(f.events.opened == 0);
    editor->detach();
    CHECK(f.events.closing == 0);

    REQUIRE(editor->attach(f.parent()));
    CHECK(f.events.opened == 1);
    REQUIRE(f.events.last_view != nullptr);
    editor->detach();
    editor->detach();
    CHECK(f.events.closing == 1);

    REQUIRE(editor->attach(f.parent()));
    CHECK(f.events.opened == 2);
    editor->invalidate();
    CHECK(f.events.closing == 2);
    editor.reset();
    CHECK(f.events.closing == 2);
}

TEST_CASE("A view editor takes its size hints from the processor and reports resizes",
          "[pulp-vellum][view-editor][size]") {
    Fixture f;
    f.processor.hints = {.preferred_width = 640,
                         .preferred_height = 360,
                         .min_width = 320,
                         .min_height = 180,
                         .max_width = 1280,
                         .max_height = 720};
    auto factory = f.factory();
    auto editor = factory.create(f.processor, *f.context, EditorRole::editor);
    REQUIRE(editor != nullptr);
    const auto hints = editor->size_hints();
    CHECK(hints.preferred_width == 640);
    CHECK(hints.min_width == 320);
    CHECK(hints.max_height == 720);
    CHECK(editor->size().width == 640);
    CHECK(editor->size().height == 360);

    // Before attach a size change opens nothing and reports nothing.
    CHECK(editor->set_size({700, 400, 2.0}));
    CHECK(f.events.resized.empty());

    REQUIRE(editor->attach(f.parent()));
    CHECK(editor->set_size({800, 450, 2.0}));
    CHECK(editor->size().scale == 2.0);
    // Clamped to the processor's maximum.
    CHECK(editor->set_size({4000, 4000, 2.0}));
    REQUIRE(f.events.resized.size() == 2);
    CHECK(f.events.resized[0] == std::pair<std::uint32_t, std::uint32_t>{800, 450});
    CHECK(f.events.resized[1] == std::pair<std::uint32_t, std::uint32_t>{1280, 720});
    // The plug-in view fills the editor, both axes.
    CHECK(f.events.last_view->bounds().width == 1280.0f);
    CHECK(f.events.last_view->bounds().height == 720.0f);
}

TEST_CASE("A view editor releases gestures the view opened on the store directly",
          "[pulp-vellum][view-editor][gestures]") {
    Fixture f;
    auto factory = f.factory();
    auto editor = factory.create(f.processor, *f.context, EditorRole::editor);
    REQUIRE(editor != nullptr);
    REQUIRE(editor->attach(f.parent()));
    f.store.begin_gesture(1);
    REQUIRE(f.store.open_gesture_count() == 1);
    editor->detach();
    CHECK(f.events.closing == 1);
    CHECK(f.events.open_gestures_at_closing == 0);
    CHECK(f.store.open_gesture_count() == 0);
}

TEST_CASE("A view editor does not reach the processor once its port is disconnected",
          "[pulp-vellum][view-editor][owner]") {
    Fixture f;
    auto factory = f.factory();
    auto editor = factory.create(f.processor, *f.context, EditorRole::editor);
    REQUIRE(editor != nullptr);
    REQUIRE(editor->attach(f.parent()));
    f.store.begin_gesture(1);
    f.port->disconnect();
    CHECK(editor->set_size({500, 300, 1.0}));
    editor->invalidate();
    editor.reset();
    CHECK(f.events.opened == 1);
    CHECK(f.events.closing == 0);
    CHECK(f.events.resized.empty());
    // The store is not touched either: the gesture the store holds stays open.
    CHECK(f.store.open_gesture_count() == 1);
    f.store.release_open_gestures();
}

TEST_CASE("One view editor factory serves several editors at once",
          "[pulp-vellum][view-editor][roles]") {
    Fixture f;
    auto factory = f.factory();
    auto main = factory.create(f.processor, *f.context, EditorRole::editor);
    auto* main_host = f.host;
    auto inspector = factory.create(f.processor, *f.context, EditorRole::inspector);
    auto* inspector_host = f.host;
    REQUIRE(main != nullptr);
    REQUIRE(inspector != nullptr);
    REQUIRE(main_host != inspector_host);
    REQUIRE(main->attach({.kind = NativeParentKind::cocoa_view, .handle = main_host}));
    REQUIRE(inspector->attach({.kind = NativeParentKind::cocoa_view, .handle = inspector_host}));
    CHECK(f.events.opened == 2);
    inspector->detach();
    CHECK(f.events.closing == 1);
    main->detach();
    CHECK(f.events.closing == 2);
}

TEST_CASE("A view editor keeps its hooks after the factory that made it is destroyed",
          "[pulp-vellum][view-editor][lifetime]") {
    Fixture f;
    auto token = std::make_shared<int>(0);
    std::weak_ptr<int> alive = token;
    auto factory = std::make_unique<pulp::vellum::ViewEditorFactory>(
        [](pulp::format::Processor&, EditorRole) -> std::unique_ptr<::vellum::view::View> {
            return std::make_unique<PluginView>();
        },
        pulp::vellum::ViewEditorHooks{
            .opened = [token](pulp::format::Processor&, ::vellum::view::View&) { ++*token; },
            .closing = [token](pulp::format::Processor&, ::vellum::view::View&) { ++*token; }});
    auto editor = factory->create(f.processor, *f.context, EditorRole::editor);
    REQUIRE(editor != nullptr);
    factory.reset();
    token.reset();
    // The editor, not the factory, now owns the callbacks' captures.
    REQUIRE_FALSE(alive.expired());
    REQUIRE(editor->attach(f.parent()));
    editor->detach();
    CHECK(*alive.lock() == 2);
    editor.reset();
    CHECK(alive.expired());
}

// A view below the hosted root that mirrors outside state on each tick.
class IdleCounter final : public ::vellum::view::View, public pulp::vellum::EditorIdleTarget {
  public:
    void editor_idle() override {
        ++ticks;
    }
    int ticks = 0;
};

TEST_CASE("A view editor ticks every idle target in the hosted tree while attached",
          "[pulp-vellum][view-editor][idle]") {
    Fixture f;
    IdleCounter* nested = nullptr;
    pulp::vellum::ViewEditorFactory factory(
        [&](pulp::format::Processor&, EditorRole) -> std::unique_ptr<::vellum::view::View> {
            auto panel = std::make_unique<PluginView>();
            auto box = std::make_unique<PluginView>();
            auto counter = std::make_unique<IdleCounter>();
            nested = counter.get();
            box->add_child(std::move(counter));
            panel->add_child(std::move(box));
            return panel;
        });
    auto editor = factory.create(f.processor, *f.context, EditorRole::editor);
    REQUIRE(editor != nullptr);
    REQUIRE(nested != nullptr);
    editor->idle();
    CHECK(nested->ticks == 0); // not attached yet
    REQUIRE(editor->attach(f.parent()));
    editor->idle();
    editor->idle();
    CHECK(nested->ticks == 2);
    editor->detach();
    editor->idle();
    CHECK(nested->ticks == 2);
}

} // namespace view_editor_test

namespace automation_cases {

using pulp::format::AutomationStatus;
using pulp::vellum::detail::HeldPress;
using pulp::vellum::detail::observe_view_tree;

// A request that needs no press held from an earlier one.
pulp::format::AutomationResult inject_view_input(::vellum::view::View& root,
                                                 std::string_view request) {
    HeldPress held;
    return pulp::vellum::detail::inject_view_input(root, request, held);
}

// The tree node whose id is `id`; fails the case when there is none.
choc::value::Value node_with_id(::vellum::view::View& root, std::string_view id) {
    const auto result = observe_view_tree(root, "");
    REQUIRE(result.status == AutomationStatus::ok);
    const auto reply = choc::json::parse(result.reply_json);
    for (uint32_t i = 0; i < reply["nodes"].size(); ++i)
        if (reply["nodes"][i]["id"].getWithDefault<std::string>("") == id)
            return choc::value::Value(reply["nodes"][i]);
    FAIL("no node " << id);
    return {};
}

std::string point(double x, double y) {
    return "[" + std::to_string(x) + "," + std::to_string(y) + "]";
}

// Drags up 60 points from the centre the tree reports for `id`, and returns
// the status and the id the input reached.
std::pair<AutomationStatus, std::string> drag_centre_up(::vellum::view::View& root,
                                                        std::string_view id) {
    const auto node = node_with_id(root, id);
    const double cx =
        node["x"].getWithDefault<double>(0) + node["width"].getWithDefault<double>(0) / 2;
    const double cy =
        node["y"].getWithDefault<double>(0) + node["height"].getWithDefault<double>(0) / 2;
    const auto result =
        inject_view_input(root, "{\"type\":\"drag\",\"from\":" + point(cx, cy) +
                                    ",\"to\":" + point(cx, cy - 60) + ",\"steps\":12}");
    if (result.status != AutomationStatus::ok)
        return {result.status, result.error};
    const auto reply = choc::json::parse(result.reply_json);
    return {result.status, reply["hit"]["id"].getWithDefault<std::string>("")};
}

std::unique_ptr<::vellum::view::Knob> make_knob(std::string id, ::vellum::view::Rect bounds) {
    auto knob = std::make_unique<::vellum::view::Knob>();
    knob->set_id(std::move(id));
    knob->set_bounds(bounds);
    return knob;
}

} // namespace automation_cases

TEST_CASE("Vellum editor automation reports the element tree and drags a control",
          "[pulp-vellum][editor-automation]") {
    using namespace ::vellum::view;
    using namespace automation_cases;
    View root;
    root.set_bounds({0, 0, 300, 200});
    auto knob = make_knob("gain", {100, 50, 80, 80});
    knob->set_label("Gain");
    auto* gain = knob.get();
    root.add_child(std::move(knob));
    auto label = std::make_unique<Label>("Title");
    label->set_id("title");
    label->set_bounds({10, 10, 120, 20});
    root.add_child(std::move(label));

    const auto tree = observe_view_tree(root, "{\"what\":\"tree\"}");
    REQUIRE(tree.status == AutomationStatus::ok);
    const auto reply = choc::json::parse(tree.reply_json);
    CHECK(reply["schema"].getWithDefault<std::string>("") == "pulp.editor-automation.tree/1");
    const auto node = node_with_id(root, "gain");
    CHECK(node["kind"].getWithDefault<std::string>("") == "knob");
    CHECK(node["label"].getWithDefault<std::string>("") == "Gain");
    CHECK(node["x"].getWithDefault<double>(-1) == Catch::Approx(100));
    CHECK(node["y"].getWithDefault<double>(-1) == Catch::Approx(50));
    CHECK(node["width"].getWithDefault<double>(-1) == Catch::Approx(80));
    CHECK(node["visible"].getWithDefault<bool>(false));
    CHECK(node["enabled"].getWithDefault<bool>(false));
    CHECK(node["hittable"].getWithDefault<bool>(false));
    CHECK(node_with_id(root, "title")["text"].getWithDefault<std::string>("") == "Title");
    // The empty query is the tree too.
    const auto again = observe_view_tree(root, "");
    CHECK(again.reply_json == tree.reply_json);

    const float before = gain->value();
    const auto [status, hit] = drag_centre_up(root, "gain");
    CHECK(status == AutomationStatus::ok);
    CHECK(hit == "gain");
    CHECK(gain->value() > before);
}

TEST_CASE("Vellum editor automation refuses malformed and out-of-range requests and applies "
          "nothing",
          "[pulp-vellum][editor-automation]") {
    using namespace ::vellum::view;
    using namespace automation_cases;
    View root;
    root.set_bounds({0, 0, 300, 200});
    auto knob = make_knob("gain", {100, 50, 80, 80});
    auto* gain = knob.get();
    root.add_child(std::move(knob));
    const float before = gain->value();

    struct Case {
        const char* request;
        AutomationStatus status;
        const char* says;
    };
    const Case cases[] = {
        {"not json", AutomationStatus::bad_request, "not JSON"},
        {"[1,2]", AutomationStatus::bad_request, "has no type"},
        {"{\"type\":3}", AutomationStatus::bad_request, "not a string"},
        {"{\"type\":\"zoom\"}", AutomationStatus::unknown_request, "unknown input type 'zoom'"},
        {"{\"type\":\"drag\"}", AutomationStatus::bad_request, "missing \"from\""},
        {"{\"type\":\"click\",\"at\":[\"a\",null]}", AutomationStatus::bad_request,
         "two finite numbers"},
        {"{\"type\":\"click\",\"at\":[140]}", AutomationStatus::bad_request, "two finite numbers"},
        {"{\"type\":\"click\",\"at\":[1e9,90]}", AutomationStatus::bad_request, "out of range"},
        {"{\"type\":\"click\",\"at\":[140,90],\"modifiers\":\"shift\"}",
         AutomationStatus::bad_request, "no member \"modifiers\""},
        {"{\"type\":\"drag\",\"from\":[140,90],\"to\":[140,20],\"steps\":0}",
         AutomationStatus::bad_request, "\"steps\" must be an integer from 1 to 1000"},
        {"{\"type\":\"drag\",\"from\":[140,90],\"to\":[140,20],\"steps\":-4}",
         AutomationStatus::bad_request, "\"steps\""},
        {"{\"type\":\"drag\",\"from\":[140,90],\"to\":[140,20],\"steps\":2000000000}",
         AutomationStatus::bad_request, "\"steps\""},
        {"{\"type\":\"drag\",\"from\":[140,90],\"to\":[140,20],\"steps\":2.5}",
         AutomationStatus::bad_request, "\"steps\""},
        {"{\"type\":\"drag\",\"from\":[140,90],\"to\":[140,20],\"steps\":\"9\"}",
         AutomationStatus::bad_request, "\"steps\""},
        // Outside the root: nothing takes it.
        {"{\"type\":\"drag\",\"from\":[900,90],\"to\":[900,20]}", AutomationStatus::missed,
         "nothing that takes input"},
    };
    for (const auto& c : cases) {
        INFO(c.request);
        const auto result = inject_view_input(root, c.request);
        CHECK(result.status == c.status);
        CHECK(result.error.find(c.says) != std::string::npos);
        CHECK(result.reply_json.empty());
        CHECK(gain->value() == before);
    }

    // The largest step count is accepted.
    const auto longest = inject_view_input(
        root, "{\"type\":\"drag\",\"from\":[140,90],\"to\":[140,20],\"steps\":1000}");
    CHECK(longest.status == AutomationStatus::ok);
    CHECK(gain->value() > before);

    // Queries: only the tree, only `what`.
    CHECK(observe_view_tree(root, "{\"what\":\"focus\"}").status ==
          AutomationStatus::unknown_request);
    CHECK(observe_view_tree(root, "{\"what\":\"tree\",\"depth\":2}").status ==
          AutomationStatus::bad_request);
    CHECK(observe_view_tree(root, "{\"what\":7}").status == AutomationStatus::bad_request);
    CHECK(observe_view_tree(root, "nope").status == AutomationStatus::bad_request);
}

TEST_CASE("Vellum editor automation holds a pointer press between requests",
          "[pulp-vellum][editor-automation]") {
    using namespace ::vellum::view;
    using namespace automation_cases;
    View root;
    root.set_bounds({0, 0, 300, 200});
    auto knob = make_knob("gain", {100, 50, 80, 80});
    auto* gain = knob.get();
    root.add_child(std::move(knob));
    int began = 0, ended = 0, clicks = 0;
    gain->on_gesture_begin = [&] { ++began; };
    gain->on_gesture_end = [&] { ++ended; };
    auto plain = std::make_unique<View>();
    plain->set_id("button");
    plain->set_bounds({10, 10, 40, 40});
    plain->on_click = [&] { ++clicks; };
    root.add_child(std::move(plain));

    HeldPress held;
    const auto send = [&](std::string_view request) {
        return pulp::vellum::detail::inject_view_input(root, request, held);
    };
    const auto is_held = [](const pulp::format::AutomationResult& result) {
        INFO(result.error);
        REQUIRE(result.status == AutomationStatus::ok);
        return choc::json::parse(result.reply_json)["held"].getWithDefault<bool>(false);
    };
    constexpr auto down_gain =
        "{\"type\":\"pointer\",\"phase\":\"down\",\"id\":\"gain\",\"at\":[140,90]}";
    constexpr auto move_up =
        "{\"type\":\"pointer\",\"phase\":\"move\",\"id\":\"gain\",\"at\":[140,40]}";
    constexpr auto cancel = "{\"type\":\"pointer\",\"phase\":\"cancel\"}";

    SECTION("a move turns the knob, and only up ends its gesture") {
        const float before = gain->value();
        CHECK(is_held(send(down_gain)));
        CHECK(is_held(send(move_up)));
        CHECK(gain->value() > before);
        CHECK(began == 1);
        CHECK(ended == 0);
        // Nothing else may press meanwhile.
        CHECK(send(down_gain).status == AutomationStatus::refused);
        CHECK(send("{\"type\":\"click\",\"at\":[30,30]}").status == AutomationStatus::refused);
        CHECK(clicks == 0);
        CHECK(
            send("{\"type\":\"pointer\",\"phase\":\"up\",\"id\":\"button\",\"at\":[1,1]}").status ==
            AutomationStatus::bad_request);
        CHECK_FALSE(is_held(send("{\"type\":\"pointer\",\"phase\":\"up\",\"at\":[140,40]}")));
        CHECK(ended == 1);
        CHECK(send(move_up).status == AutomationStatus::refused);
        CHECK(send(cancel).status == AutomationStatus::refused);
    }
    SECTION("up clicks the pressed view and cancel does not") {
        constexpr auto down_button =
            "{\"type\":\"pointer\",\"phase\":\"down\",\"id\":\"button\",\"at\":[30,30]}";
        CHECK(is_held(send(down_button)));
        CHECK_FALSE(is_held(send("{\"type\":\"pointer\",\"phase\":\"up\",\"at\":[30,30]}")));
        CHECK(clicks == 1);
        CHECK(is_held(send(down_button)));
        CHECK_FALSE(is_held(send(cancel)));
        CHECK(clicks == 1);
    }
    SECTION("closing the editor ends the gesture") {
        CHECK(is_held(send(down_gain)));
        pulp::vellum::detail::cancel_held_press(root, held);
        CHECK(ended == 1);
        pulp::vellum::detail::cancel_held_press(root, held);
        CHECK(ended == 1);
    }
    SECTION("a pressed view that leaves the tree ends the press") {
        CHECK(is_held(send(down_gain)));
        auto removed = root.remove_child(gain);
        CHECK(send(move_up).status == AutomationStatus::missed);
        CHECK_FALSE(held.target.has_value());
        CHECK(is_held(send("{\"type\":\"pointer\",\"phase\":\"down\",\"at\":[30,30]}")));
    }
    SECTION("down reaches exactly the named view or applies nothing") {
        auto twin = make_knob("gain", {200, 50, 40, 40});
        const auto miss = [&](const char* request, const char* says) {
            const auto result = send(request);
            CHECK(result.status == AutomationStatus::missed);
            INFO(result.error);
            CHECK(result.error.find(says) != std::string::npos);
        };
        miss("{\"type\":\"pointer\",\"phase\":\"down\",\"id\":\"gain\",\"at\":[30,30]}",
             "does not reach");
        miss("{\"type\":\"pointer\",\"phase\":\"down\",\"id\":\"nope\",\"at\":[30,30]}",
             "no view has");
        root.add_child(std::move(twin));
        miss(down_gain, "2 views have");
        CHECK(began == 0);
        CHECK(clicks == 0);
        CHECK_FALSE(held.target.has_value());
    }
    SECTION("malformed requests apply nothing") {
        for (const char* request :
             {"{\"type\":\"pointer\",\"at\":[140,90]}", "{\"type\":\"pointer\",\"phase\":\"down\"}",
              "{\"type\":\"pointer\",\"phase\":\"down\",\"at\":[140,90],\"id\":7}",
              "{\"type\":\"pointer\",\"phase\":\"down\",\"at\":[140,90],\"button\":\"side\"}",
              "{\"type\":\"pointer\",\"phase\":\"move\",\"at\":[140,90],\"button\":\"left\"}",
              "{\"type\":\"pointer\",\"phase\":\"cancel\",\"at\":[140,90]}"}) {
            INFO(request);
            CHECK(send(request).status == AutomationStatus::bad_request);
        }
        CHECK(send("{\"type\":\"pointer\",\"phase\":\"hover\",\"at\":[1,1]}").status ==
              AutomationStatus::unknown_request);
        CHECK(began == 0);
    }
}

TEST_CASE("Vellum editor automation reads one view's subtree and the tree's generation",
          "[pulp-vellum][editor-automation]") {
    using namespace ::vellum::view;
    using namespace automation_cases;
    View root;
    root.set_id("root");
    root.set_bounds({0, 0, 300, 200});
    auto panel = std::make_unique<View>();
    panel->set_id("panel");
    panel->set_bounds({20, 30, 200, 150});
    panel->add_child(make_knob("gain", {10, 10, 80, 80}));
    root.add_child(std::move(panel));
    root.add_child(make_knob("mix", {230, 10, 40, 40}));

    const auto read = [&](std::string_view query) {
        const auto result = observe_view_tree(root, query);
        REQUIRE(result.status == AutomationStatus::ok);
        return choc::json::parse(result.reply_json);
    };
    const auto whole = read("");
    REQUIRE(whole["nodes"].size() == 4);
    CHECK(whole["nodes"][2]["id"].getWithDefault<std::string>("") == "gain");
    CHECK(whole["nodes"][2]["depth"].getWithDefault<int>(-1) == 2);
    CHECK(whole["nodes"][3]["depth"].getWithDefault<int>(-1) == 1);

    const auto part = read("{\"what\":\"tree\",\"id\":\"panel\"}");
    REQUIRE(part["nodes"].size() == 2);
    CHECK(part["nodes"][0]["depth"].getWithDefault<int>(-1) == 0);
    CHECK(part["nodes"][1]["id"].getWithDefault<std::string>("") == "gain");
    CHECK(part["nodes"][1]["x"].getWithDefault<double>(0) == 30.0); // the root's space
    CHECK(observe_view_tree(root, "{\"what\":\"tree\",\"id\":\"nope\"}").status ==
          AutomationStatus::missed);
    CHECK(observe_view_tree(root, "{\"what\":\"tree\",\"id\":3}").status ==
          AutomationStatus::bad_request);

    const auto generation = [&] { return read("")["generation"].getWithDefault<std::int64_t>(-1); };
    const auto first = generation();
    CHECK(first >= 0);
    CHECK(generation() == first);
    root.add_child(make_knob("late", {230, 60, 40, 40}));
    CHECK(generation() != first);
}

TEST_CASE("Vellum editor automation takes a press while another view animates",
          "[pulp-vellum][editor-automation]") {
    using namespace ::vellum::view;
    using namespace automation_cases;
    View root;
    root.set_bounds({0, 0, 300, 200});
    root.add_child(make_knob("gain", {100, 50, 80, 80}));
    auto moving = std::make_unique<View>();
    auto* bar = moving.get();
    bar->set_bounds({0, 180, 10, 10});
    root.add_child(std::move(moving));

    const auto generation = [&] {
        const auto result = observe_view_tree(root, "");
        REQUIRE(result.status == AutomationStatus::ok);
        return choc::json::parse(result.reply_json)["generation"].getWithDefault<std::int64_t>(-1);
    };
    // Every request is made against a tree older than the one it is applied to.
    HeldPress held;
    float frame = 0;
    for (const char* request :
         {"{\"type\":\"pointer\",\"phase\":\"down\",\"id\":\"gain\",\"at\":[140,90]}",
          "{\"type\":\"pointer\",\"phase\":\"move\",\"at\":[140,40]}",
          "{\"type\":\"pointer\",\"phase\":\"up\",\"at\":[140,40]}"}) {
        const auto seen = generation();
        bar->set_bounds({++frame, 180, 10, 10});
        CHECK(generation() != seen);
        INFO(request);
        CHECK(pulp::vellum::detail::inject_view_input(root, request, held).status ==
              AutomationStatus::ok);
    }
    CHECK_FALSE(held.target.has_value());
}

TEST_CASE("Vellum editor automation skips hidden and disabled controls",
          "[pulp-vellum][editor-automation]") {
    using namespace ::vellum::view;
    using namespace automation_cases;
    View root;
    root.set_bounds({0, 0, 300, 200});
    root.set_pointer_events(View::PointerEvents::box_none); // empty space takes no input
    auto hidden = make_knob("hidden", {10, 10, 80, 80});
    hidden->set_visible(false);
    auto* hidden_knob = hidden.get();
    root.add_child(std::move(hidden));
    auto disabled = make_knob("disabled", {120, 10, 80, 80});
    disabled->set_enabled(false);
    auto* disabled_knob = disabled.get();
    root.add_child(std::move(disabled));

    auto node = node_with_id(root, "hidden");
    CHECK_FALSE(node["visible"].getWithDefault<bool>(true));
    CHECK_FALSE(node["hittable"].getWithDefault<bool>(true));
    node = node_with_id(root, "disabled");
    CHECK_FALSE(node["enabled"].getWithDefault<bool>(true));
    CHECK_FALSE(node["hittable"].getWithDefault<bool>(true));

    const float hidden_before = hidden_knob->value();
    const float disabled_before = disabled_knob->value();
    CHECK(drag_centre_up(root, "hidden").first == AutomationStatus::missed);
    CHECK(drag_centre_up(root, "disabled").first == AutomationStatus::missed);
    CHECK(hidden_knob->value() == hidden_before);
    CHECK(disabled_knob->value() == disabled_before);
}

TEST_CASE("Vellum editor automation reports a scaled or scrolled control where a pointer "
          "reaches it",
          "[pulp-vellum][editor-automation]") {
    using namespace ::vellum::view;
    using namespace automation_cases;

    SECTION("under a scaled container") {
        View root;
        root.set_bounds({0, 0, 400, 400});
        auto panel = std::make_unique<View>();
        panel->set_bounds({50, 50, 200, 200});
        panel->set_transform_origin(0.0f, 0.0f);
        panel->set_scale(1.5f);
        auto knob = make_knob("gain", {100, 100, 60, 60});
        auto* gain = knob.get();
        panel->add_child(std::move(knob));
        root.add_child(std::move(panel));

        // Painted at 50 + 1.5 * 100 = 200, 1.5 * 60 = 90 wide.
        const auto node = node_with_id(root, "gain");
        CHECK(node["x"].getWithDefault<double>(-1) == Catch::Approx(200));
        CHECK(node["y"].getWithDefault<double>(-1) == Catch::Approx(200));
        CHECK(node["width"].getWithDefault<double>(-1) == Catch::Approx(90));
        CHECK(node["hittable"].getWithDefault<bool>(false));
        const float before = gain->value();
        const auto [status, hit] = drag_centre_up(root, "gain");
        CHECK(status == AutomationStatus::ok);
        CHECK(hit == "gain");
        CHECK(gain->value() > before);
    }

    SECTION("inside a scrolled container") {
        View root;
        root.set_bounds({0, 0, 400, 400});
        auto scroller = std::make_unique<View>();
        scroller->set_bounds({0, 0, 400, 200});
        scroller->set_overflow(View::Overflow::scroll);
        auto content = std::make_unique<View>();
        content->set_bounds({0, 0, 400, 1000});
        auto knob = make_knob("gain", {100, 300, 60, 60});
        auto* gain = knob.get();
        content->add_child(std::move(knob));
        auto* content_view = content.get();
        scroller->add_child(std::move(content));
        auto* scroll = scroller.get();
        root.add_child(std::move(scroller));
        (void)content_view;
        REQUIRE(scroll->set_scroll_offset(0.0f, 200.0f));

        // Scrolled up by 200: drawn at y = 100.
        const auto node = node_with_id(root, "gain");
        CHECK(node["y"].getWithDefault<double>(-1) == Catch::Approx(100));
        CHECK(node["hittable"].getWithDefault<bool>(false));
        const float before = gain->value();
        const auto [status, hit] = drag_centre_up(root, "gain");
        CHECK(status == AutomationStatus::ok);
        CHECK(hit == "gain");
        CHECK(gain->value() > before);
    }
}

#if defined(PULP_TEST_VELLUM_SCRIPTED_UI)
// An editor package built on editor_factory<> has its processor's editor prewarm
// serviced by Vellum's worker with no scripted-editor package linked in: the
// scheduler is installed by editor.hpp, in this image, and the worker and its
// counters live in the Vellum view library.
#include <vellum/view/scripted_ui_prewarm.hpp>
#include "support/portable_env.hpp"
namespace {

// Larger than the bytecode cache's size floor, and unique to this test.
std::string prewarmed_script() {
    std::string source = "var prewarmedByEditorFactory = 1;\n";
    for (int i = 0; i < 400; ++i)
        source += "function editorFactoryPrewarm" + std::to_string(i) + "(a, b) { return a + b + " +
                  std::to_string(i) + "; }\n";
    return source;
}

class PrewarmProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor descriptor;
        descriptor.bundle_id = "test.vellum.editor-factory-prewarm";
        descriptor.name = "Editor factory prewarm";
        return descriptor;
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    EditorPrewarm editor_prewarm() const override {
        return {{script}, {}};
    }
    std::string script = prewarmed_script();
};

} // namespace

TEST_CASE("An editor-factory package has its editor prewarm serviced off the main thread",
          "[pulp-vellum][editor-prewarm]") {
    // Format-core declines a prewarm in CI, headless and test environments.
    for (const char* name : {"CI", "PULP_HEADLESS", "PULP_TEST_MODE", "PULP_DISABLE_PLUGIN_EDITOR"})
        pulp::test::set_env_var(name, "0");
    pulp::test::set_env_var("PULP_EDITOR_PREWARM", "1");
    pulp::test::set_env_var("DISPLAY", ":0");
    pulp::format::detail::reset_editor_prewarm_requests_for_tests();
    PrewarmProcessor processor;
    const auto before = ::vellum::view::scripted_ui_prewarm_stats();

    // The request a CLAP/VST3/AU adapter makes at instantiation. Nothing in
    // this executable links the scripted editor package or creates a factory.
    REQUIRE(pulp::format::request_editor_prewarm(processor));

    REQUIRE(::vellum::view::wait_for_scripted_ui_prewarm(std::chrono::seconds(20)));
    const auto after = ::vellum::view::scripted_ui_prewarm_stats();
    CHECK(after.requests == before.requests + 1);
    CHECK(after.scripts_compiled == before.scripts_compiled + 1);
}
#endif

// ── `pulp create --ui vellum` editor views ──────────────────────────────────
//
// The generated editor views, expanded from their templates
// (integrations/pulp-vellum/tests/CMakeLists.txt) and driven through the
// editor's idle tick with a meter feed: the output bar moves with sound, asks
// for no repaint while the reading is unchanged, and clears on the final quiet
// reading.

namespace create_template_view {

class TemplateContext final : public pulp::format::EditorContext {
  public:
    explicit TemplateContext(pulp::format::ParamPort& params) : params_(params) {}
    pulp::format::ParamPort& params() override {
        return params_;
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
    pulp::format::ParamPort& params_;
};

// One stereo meter channel called "output", published by hand.
class MeterFeed final : public ::vellum::value::ValueFeed {
  public:
    void publish(float peak) {
        peak_ = peak;
        ++count_;
    }

    std::size_t channel_count() const noexcept override {
        return 1;
    }
    ::vellum::value::ChannelInfo channel(std::size_t) const noexcept override {
        return {"output", "", ::vellum::value::ChannelShape::meter, 0.0f};
    }
    bool read_scalar(std::size_t, float&) noexcept override {
        return false;
    }
    std::size_t read_meter(std::size_t index, std::span<float> rms,
                           std::span<float> peak) noexcept override {
        if (index != 0 || count_ == 0)
            return 0;
        for (std::size_t ch = 0; ch < 2; ++ch) {
            if (ch < rms.size())
                rms[ch] = peak_ * 0.7f;
            if (ch < peak.size())
                peak[ch] = peak_;
        }
        return 2;
    }
    std::size_t read_vector(std::size_t, std::span<float>) noexcept override {
        return 0;
    }
    std::size_t read_events(std::size_t,
                            std::span<::vellum::value::ChannelEvent>) noexcept override {
        return 0;
    }
    std::uint32_t publish_count(std::size_t index) const noexcept override {
        return index == 0 ? count_ : 0;
    }

  private:
    float peak_ = 0.0f;
    std::uint32_t count_ = 0;
};

struct Params {
    pulp::state::StateStore store;
    std::unique_ptr<pulp::format::StateStoreParamPort> port;
    std::unique_ptr<pulp::vellum::ParamPortModel> model;

    explicit Params(const char* name) {
        pulp::state::ParamInfo info;
        info.id = 1;
        info.name = name;
        info.range = {0.0f, 100.0f, 100.0f};
        store.add_parameter(info);
        port = std::make_unique<pulp::format::StateStoreParamPort>(store);
        model = std::make_unique<pulp::vellum::ParamPortModel>(*port);
    }
};

std::uint64_t repaint_requests() {
    return ::vellum::view::View::damage_request_count();
}

template <typename RootView> void check_meter_idle(const char* param) {
    Params params(param);
    TemplateContext context(*params.port);
    MeterFeed feed;
    pulp::vellum::EditorEnv env{context, *params.model, &feed};
    RootView view(env);
    auto& meter = view.output_meter();

    // Nothing published yet: idle draws nothing.
    auto before = repaint_requests();
    view.editor_idle();
    CHECK(meter.level() == 0.0f);
    CHECK(repaint_requests() == before);

    // Sound moves the bar and asks for a repaint.
    feed.publish(0.5f);
    before = repaint_requests();
    view.editor_idle();
    const float level = meter.level();
    CHECK(level > 0.0f);
    CHECK(repaint_requests() > before);

    // The same reading, republished, stays clean. (The processor's deadband,
    // not the view, drops readings too close to move the bar.)
    before = repaint_requests();
    view.editor_idle();
    feed.publish(0.5f);
    view.editor_idle();
    CHECK(meter.level() == level);
    CHECK(repaint_requests() == before);

    // The final quiet reading clears the bar, once.
    feed.publish(0.0f);
    before = repaint_requests();
    view.editor_idle();
    CHECK(meter.level() == 0.0f);
    CHECK(repaint_requests() > before);
    before = repaint_requests();
    view.editor_idle();
    CHECK(repaint_requests() == before);
}

template <typename RootView> void check_no_visuals(const char* param) {
    // A host may open the editor without a visual feed.
    Params params(param);
    TemplateContext context(*params.port);
    pulp::vellum::EditorEnv env{context, *params.model};
    RootView view(env);
    const auto before = repaint_requests();
    view.editor_idle();
    CHECK(view.output_meter().level() == 0.0f);
    CHECK(repaint_requests() == before);
}

} // namespace create_template_view

TEST_CASE("create effect --ui vellum: the output meter repaints only when it moves",
          "[create-template][pulp-vellum][editor]") {
    create_template_view::check_meter_idle<tpl_effect::Tpl_effectView>("Mix");
    create_template_view::check_no_visuals<tpl_effect::Tpl_effectView>("Mix");
}

TEST_CASE("create instrument --ui vellum: the output meter repaints only when it moves",
          "[create-template][pulp-vellum][editor]") {
    create_template_view::check_meter_idle<tpl_instrument::Tpl_instrumentView>("Gain");
    create_template_view::check_no_visuals<tpl_instrument::Tpl_instrumentView>("Gain");
}
