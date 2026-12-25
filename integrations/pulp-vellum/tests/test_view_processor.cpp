// Built with PULP_FORMAT_LEGACY_VIEW=0, as in an SDK whose UI comes from
// Vellum. First, so the header proves it compiles on its own in that mode.
#include <pulp/vellum/view_processor.hpp>

#include <catch2/catch_test_macros.hpp>

#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/editor_host.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/state/store.hpp>

#include <vellum/view/plugin_view_host.hpp>
#include <vellum/view/pointer_dispatch.hpp>
#include <vellum/view/ui_components.hpp>
#include <vellum/view/view.hpp>

#include "../../../test/support/recording_contract_editor.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using pulp::format::EditorRole;
using pulp::format::NativeParentKind;
using PluginViewHost = ::vellum::view::PluginViewHost;

static_assert(!PULP_FORMAT_LEGACY_VIEW, "this test covers the UI-free SDK");

class Context final : public pulp::format::EditorContext {
  public:
    explicit Context(pulp::format::ParamPort& params) : params_(params) {}
    pulp::format::ParamPort& params() override {
        return params_;
    }
    pulp::format::VisualPort* visuals() override {
        return nullptr;
    }
    bool request_resize(const pulp::format::EditorSize&) override {
        return true;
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

class Panel final : public ::vellum::view::View {
  public:
    explicit Panel(int id) : id(id) {}
    int id;
};

// A plug-in as it reads after the migration: the base class is the only
// change from a create_view() plug-in on Pulp's own view layer.
class Plugin final : public pulp::vellum::ViewProcessor<> {
  public:
    explicit Plugin(int id) : id(id) {}

    pulp::format::PluginDescriptor descriptor() const override {
        return {};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    pulp::format::ViewSize view_size() const override {
        return {.preferred_width = 500,
                .preferred_height = 300,
                .min_width = 250,
                .min_height = 150,
                .max_width = 1000,
                .max_height = 600};
    }

    std::unique_ptr<::vellum::view::View> create_view() override {
        ++created;
        return has_editor_view ? std::make_unique<Panel>(id) : nullptr;
    }
    void on_view_opened(::vellum::view::View& view) override {
        ++opened;
        last_opened = static_cast<Panel&>(view).id;
    }
    void on_view_closed(::vellum::view::View&) override {
        ++closed;
    }
    void on_view_resized(::vellum::view::View&, std::uint32_t w, std::uint32_t h) override {
        resized.emplace_back(w, h);
    }

    int id;
    bool has_editor_view = true;
    int created = 0;
    int opened = 0;
    int closed = 0;
    int last_opened = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> resized;
};

// An inspector window is opt-in through create_view(role).
class InspectedPlugin final : public pulp::vellum::ViewProcessor<> {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    std::unique_ptr<::vellum::view::View> create_view() override {
        return std::make_unique<Panel>(1);
    }
    std::unique_ptr<::vellum::view::View> create_view(EditorRole role) override {
        return std::make_unique<Panel>(role == EditorRole::inspector ? 2 : 1);
    }
    bool has_view(EditorRole role) const override {
        return role == EditorRole::editor || role == EditorRole::inspector;
    }
};

// A plug-in whose editor view exists only some of the time says so.
class SometimesPlugin final : public pulp::vellum::ViewProcessor<> {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    std::unique_ptr<::vellum::view::View> create_view() override {
        ++built;
        return available ? std::make_unique<Panel>(5) : nullptr;
    }
    bool has_view(EditorRole role) const override {
        return role == EditorRole::editor && available;
    }
    bool available = false;
    int built = 0;
};

// Settings sections as a create_view() plug-in contributes them.
class SettingsPlugin final : public pulp::vellum::ViewProcessor<> {
  public:
    explicit SettingsPlugin(int sections) : sections(sections) {}
    pulp::format::PluginDescriptor descriptor() const override {
        return {};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    std::unique_ptr<::vellum::view::View> create_view() override {
        return std::make_unique<Panel>(0);
    }
    std::vector<pulp::vellum::ViewSettingsSection> settings_sections() override {
        ++section_builds;
        std::vector<pulp::vellum::ViewSettingsSection> out;
        for (int i = 0; i < sections; ++i)
            out.push_back({"Section " + std::to_string(i), std::make_unique<Panel>(100 + i)});
        return out;
    }
    bool has_settings() const override {
        return sections > 0;
    }
    void on_view_opened(::vellum::view::View& view) override {
        opened_view = &view;
    }

    int sections;
    int section_builds = 0;
    ::vellum::view::View* opened_view = nullptr;
};

struct Host {
    pulp::state::StateStore store;
    pulp::format::StateStoreParamPort port{store};
    Context context{port};
    StubHost* host = nullptr;

    Host() {
        PluginViewHost::set_factory(
            [this](::vellum::view::View&, const PluginViewHost::Options& options) {
                auto stub = std::make_unique<StubHost>(options.size);
                host = stub.get();
                return stub;
            });
    }
    ~Host() {
        PluginViewHost::clear_factory();
    }

    std::unique_ptr<pulp::format::Editor> open(pulp::format::Processor& processor,
                                               EditorRole role = EditorRole::editor) {
        processor.set_state_store(&store);
        auto* factory = processor.editor_factory();
        REQUIRE(factory != nullptr);
        return factory->create(processor, context, role);
    }

    pulp::format::NativeParent parent() const {
        return {.kind = NativeParentKind::cocoa_view, .handle = host};
    }
};

} // namespace

TEST_CASE("A ViewProcessor opens its create_view() tree through its editor factory",
          "[pulp-vellum][view-processor]") {
    Host h;
    Plugin plugin(7);
    auto editor = h.open(plugin);
    REQUIRE(editor != nullptr);
    CHECK(plugin.created == 1);
    CHECK(editor->size_hints().max_width == 1000);

    REQUIRE(editor->attach(h.parent()));
    CHECK(plugin.opened == 1);
    CHECK(plugin.last_opened == 7);
    CHECK(editor->set_size({800, 480, 2.0}));
    REQUIRE(plugin.resized.size() == 1);
    CHECK(plugin.resized[0] == std::pair<std::uint32_t, std::uint32_t>{800, 480});
    editor->detach();
    CHECK(plugin.closed == 1);
}

TEST_CASE("A ViewProcessor whose create_view() returns null has no editor",
          "[pulp-vellum][view-processor]") {
    Host h;
    Plugin plugin(1);
    plugin.has_editor_view = false;
    CHECK(h.open(plugin) == nullptr);
    CHECK(plugin.created == 1);
}

TEST_CASE("A ViewProcessor offers only the roles has_view names, and builds nothing to answer",
          "[pulp-vellum][view-processor][roles]") {
    Host h;
    SometimesPlugin plugin;
    plugin.set_state_store(&h.store);
    auto* factory = plugin.editor_factory();
    REQUIRE(factory != nullptr);
    CHECK_FALSE(factory->supports(EditorRole::editor));
    CHECK_FALSE(factory->supports(EditorRole::inspector));
    CHECK_FALSE(factory->supports(EditorRole::settings));
    CHECK(plugin.built == 0);
    CHECK(factory->create(plugin, h.context, EditorRole::editor) == nullptr);
    CHECK(plugin.built == 0);

    plugin.available = true;
    CHECK(factory->supports(EditorRole::editor));
    CHECK(plugin.built == 0);
    CHECK(factory->create(plugin, h.context, EditorRole::editor) != nullptr);
    CHECK(plugin.built == 1);
}

TEST_CASE("Two ViewProcessors share one factory and each opens its own tree",
          "[pulp-vellum][view-processor]") {
    Host h;
    Plugin first(1);
    Plugin second(2);
    // Each processor owns its factory, as the editor-host contract asks.
    CHECK(first.editor_factory() != second.editor_factory());
    auto a = h.open(first);
    auto* host_a = h.host;
    auto b = h.open(second);
    auto* host_b = h.host;
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    REQUIRE(a->attach({.kind = NativeParentKind::cocoa_view, .handle = host_a}));
    REQUIRE(b->attach({.kind = NativeParentKind::cocoa_view, .handle = host_b}));
    CHECK(first.opened == 1);
    CHECK(first.last_opened == 1);
    CHECK(second.opened == 1);
    CHECK(second.last_opened == 2);
}

TEST_CASE("A ViewProcessor offers an inspector window only when it builds one",
          "[pulp-vellum][view-processor][roles]") {
    Host h;
    Plugin plain(1);
    CHECK(h.open(plain, EditorRole::inspector) == nullptr);
    CHECK(plain.created == 0);

    InspectedPlugin inspected;
    auto main = h.open(inspected, EditorRole::editor);
    auto inspector = h.open(inspected, EditorRole::inspector);
    CHECK(main != nullptr);
    CHECK(inspector != nullptr);
}

TEST_CASE("A ViewProcessor's settings sections are its settings editor",
          "[pulp-vellum][view-processor][settings]") {
    Host h;
    // No sections: the settings role is not offered, and asking builds no view.
    SettingsPlugin none(0);
    CHECK_FALSE(none.editor_factory()->supports(EditorRole::settings));
    CHECK(none.editor_factory()->supports(EditorRole::editor));
    CHECK(none.section_builds == 0);

    SettingsPlugin offered(2);
    CHECK(offered.editor_factory()->supports(EditorRole::settings));
    CHECK(offered.section_builds == 0);

    SettingsPlugin one(1);
    auto single = h.open(one, EditorRole::settings);
    REQUIRE(single != nullptr);
    REQUIRE(single->attach(h.parent()));
    auto* panel = dynamic_cast<Panel*>(one.opened_view);
    REQUIRE(panel != nullptr);
    CHECK(panel->id == 100);
    single->detach();

    SettingsPlugin two(2);
    auto tabs = h.open(two, EditorRole::settings);
    REQUIRE(tabs != nullptr);
    REQUIRE(tabs->attach(h.parent()));
    auto* tab_panel = dynamic_cast<::vellum::view::TabPanel*>(two.opened_view);
    REQUIRE(tab_panel != nullptr);
    CHECK(tab_panel->child_count() == 2);
    tabs->detach();

    // The main editor is unaffected.
    auto editor = h.open(two, EditorRole::editor);
    REQUIRE(editor != nullptr);
    REQUIRE(editor->attach(h.parent()));
    CHECK(dynamic_cast<Panel*>(two.opened_view) != nullptr);
}

// ── Closing after the plug-in instance is gone ──────────────────────────────
//
// A host may dispose of an Audio Unit on a worker thread. The editor then
// closes on the main thread, after the processor and its store are destroyed,
// and Vellum's plug-in view host still sends the views input while it detaches
// and is destroyed.

namespace {

namespace vv = ::vellum::view;

/// What the views under test received, kept outside every object they outlive.
struct HeldLog {
    int presses = 0;
    int drags = 0;
    int cancels = 0;
    int blurs = 0;
    int host_detaches = 0;
    int live_views = 0;
    int views_alive_at_host_death = -1;
};

/// A host that ends a held press the way Vellum's macOS host does: motion it
/// still holds is delivered when it detaches, and the pressed view hears a
/// cancel when the host detaches or is destroyed. The press is held through a
/// ViewCapture, as in the real hosts.
class PressingHost final : public PluginViewHost {
  public:
    PressingHost(vv::View& root, Size size, HeldLog& log) : root_(root), size_(size), log_(log) {}
    ~PressingHost() override {
        cancel_press();
        log_.views_alive_at_host_death = log_.live_views;
    }
    void press(vv::Point at) {
        auto* target = root_.hit_test(at);
        REQUIRE(target != nullptr);
        at_ = at;
        pressed_.set(target);
        vv::deliver_mouse_down(root_, target, at, 0, 1, true, vv::MouseButton::left);
    }

    vv::NativeViewHandle native_handle() override {
        return this;
    }
    void attach_to_parent(vv::NativeViewHandle parent) override {
        attached_ = parent != nullptr;
    }
    bool is_attached() const noexcept override {
        return attached_;
    }
    void detach() override {
        ++log_.host_detaches;
        if (auto* target = pressed_.live_in(root_))
            vv::deliver_mouse_drag(root_, target, {at_.x + 1.0f, at_.y}, 0, 1);
        cancel_press();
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
    void cancel_press() {
        auto* target = pressed_.live_in(root_);
        pressed_.reset();
        if (target != nullptr)
            vv::deliver_mouse_cancel(root_, target, at_, 0, 1, vv::MouseButton::left);
    }

    vv::View& root_;
    Size size_;
    HeldLog& log_;
    vv::ViewCapture pressed_;
    vv::Point at_{};
    bool attached_ = false;
};

constexpr pulp::state::ParamID kHeldGain = 1;

class HeldPlugin;

/// A control that writes the plug-in's store directly, as a create_view() tree
/// may, instead of going through the editor's parameter port.
class HeldControl final : public vv::View {
  public:
    HeldControl(HeldPlugin& plugin, HeldLog& log) : plugin_(plugin), log_(log) {
        set_focusable(true);
        ++log_.live_views;
    }
    ~HeldControl() override {
        --log_.live_views;
    }
    void on_mouse_down(vv::Point) override {
        ++log_.presses;
        touch(1.0f);
    }
    void on_mouse_drag(vv::Point) override {
        ++log_.drags;
        touch(0.75f);
    }
    void on_mouse_cancel(vv::Point) override {
        ++log_.cancels;
        touch(0.0f);
    }
    void on_focus_changed(bool gained) override {
        vv::View::on_focus_changed(gained);
        if (!gained) {
            ++log_.blurs;
            touch(0.0f);
        }
    }
    bool wants_mouse_input() const override {
        return true;
    }

  private:
    void touch(float value);
    HeldPlugin& plugin_;
    HeldLog& log_;
};

class HeldPlugin final : public pulp::vellum::ViewProcessor<> {
  public:
    explicit HeldPlugin(HeldLog& log) : log_(log) {}
    pulp::format::PluginDescriptor descriptor() const override {
        return {};
    }
    void define_parameters(pulp::state::StateStore& store) override {
        pulp::state::ParamInfo info;
        info.id = kHeldGain;
        info.name = "Gain";
        info.range = {0.0f, 1.0f, 0.5f};
        store.add_parameter(info);
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
    std::unique_ptr<vv::View> create_view() override {
        auto panel = std::make_unique<Panel>(1);
        auto control = std::make_unique<HeldControl>(*this, log_);
        control->set_bounds({0, 0, 200, 200});
        control_ = control.get();
        panel->add_child(std::move(control));
        return panel;
    }
    HeldControl* control() const {
        return control_;
    }
    int touches = 0;

  private:
    HeldLog& log_;
    HeldControl* control_ = nullptr;
};

void HeldControl::touch(float value) {
    ++plugin_.touches;
    plugin_.state().set_value(kHeldGain, value);
}

/// What an adapter holds for its editors, in the adapters' member order.
struct HeldInstance {
    pulp::state::StateStore store;
    HeldPlugin plugin;
    std::optional<pulp::format::ContractSessionRegistry> sessions{std::in_place};

    explicit HeldInstance(HeldLog& log) : plugin(log) {
        plugin.set_state_store(&store);
        plugin.define_parameters(store);
    }
};

struct HeldFixture {
    HeldLog log;
    pulp::test_support::MainLoop loop;
    PressingHost* host = nullptr;
    int parent = 0;
    std::unique_ptr<HeldInstance> instance = std::make_unique<HeldInstance>(log);
    std::shared_ptr<pulp::format::ContractEditorSession> session;

    HeldFixture() {
        PluginViewHost::set_factory([this](vv::View& root, const PluginViewHost::Options& options) {
            auto made = std::make_unique<PressingHost>(root, options.size, log);
            host = made.get();
            return made;
        });
        session = pulp::format::ContractEditorSession::create(
            instance->plugin, instance->store, *instance->plugin.editor_factory(), {});
        REQUIRE(session != nullptr);
        REQUIRE(session->attach({.kind = NativeParentKind::cocoa_view, .handle = &parent}));
        REQUIRE(session->register_with(*instance->sessions));
        instance->plugin.control()->parent()->set_bounds({0, 0, 400, 300});
        instance->plugin.control()->set_bounds({0, 0, 200, 200});
        REQUIRE(host != nullptr);
        host->press({20, 20});
        REQUIRE(log.presses == 1);
        REQUIRE(instance->store.get_value(kHeldGain) == 1.0f);
    }
    ~HeldFixture() {
        PluginViewHost::clear_factory();
    }
};

} // namespace

TEST_CASE("A control held when the plug-in instance is disposed of off the main thread gets no "
          "input after the processor is gone",
          "[pulp-vellum][view-processor][owner-gone]") {
    HeldFixture f;
    SECTION("a pressed control") {}
    SECTION("a pressed control that also has the keyboard focus") {
        f.instance->plugin.control()->claim_input_focus();
    }

    std::thread disposer([&f] {
        f.instance->sessions.reset();
        // The store and the processor go before the editor has closed.
        f.instance.reset();
    });
    disposer.join();
    REQUIRE(f.log.live_views == 1);
    std::weak_ptr<pulp::format::ContractEditorSession> closing = f.session;
    f.session.reset();
    REQUIRE(f.loop.run_until([&closing] { return closing.expired(); }));

    CHECK(f.log.host_detaches == 1);
    CHECK(f.log.drags == 0);
    CHECK(f.log.cancels == 0);
    CHECK(f.log.blurs == 0);
    // The views outlive the host, since the root may hold pointers to them.
    CHECK(f.log.views_alive_at_host_death == 1);
    CHECK(f.log.live_views == 0);
}

TEST_CASE("A control held when its editor closes with the processor alive still hears the cancel",
          "[pulp-vellum][view-processor][owner-gone]") {
    HeldFixture f;
    SECTION("the host closes the editor") {
        f.session->detach();
    }
    SECTION("the instance is disposed of on the main thread") {
        f.instance->sessions.reset();
    }
    CHECK(f.log.drags == 1);
    CHECK(f.log.cancels == 1);
    CHECK(f.instance->plugin.touches == 3);
    CHECK(f.instance->store.get_value(kHeldGain) == 0.0f);
    f.session.reset();
    CHECK(f.log.live_views == 0);
}
