// test_vst3_contract_editor.cpp — the VST3 adapter opening a processor's
// editor through the editor-host contract.
//
// A processor that returns an editor factory gets a ContractPlugView from
// createView(); a processor without one keeps the create_view() path
// (make_plug_view(), defined below as a marker). The editor here records every
// contract call, so each test asserts what the host's IPlugView calls became,
// and a recording IComponentHandler shows the gesture stream the host saw.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <pulp/events/main_thread_dispatcher.hpp>
#include <pulp/format/editor_host.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/vst3_adapter.hpp>
#include "support/manual_snap_timer.hpp"
#include "support/scoped_host_pixel_units.hpp"
#include <pulp/format/vst3_contract_view.hpp>
#include <pulp/platform/main_thread.hpp>
#include <pulp/state/store.hpp>

#include <pluginterfaces/base/keycodes.h>
#include <pluginterfaces/gui/iplugviewcontentscalesupport.h>
#include <pluginterfaces/vst/ivsteditcontroller.h>
#include <pluginterfaces/vst/ivsthostapplication.h>
#include <public.sdk/source/common/pluginview.h>

#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <pulp/format/detail/main_thread_timer.hpp>

using pulp::format::Editor;
using pulp::format::EditorContext;
using pulp::format::EditorFactory;
using pulp::format::EditorKey;
using pulp::format::EditorKeyEvent;
using pulp::format::EditorRole;
using pulp::format::EditorSize;
using pulp::format::KeyDisposition;
using pulp::format::NativeParent;
using pulp::format::NativeParentKind;
using pulp::format::ViewSize;
using pulp::format::vst3::ContractPlugView;
using pulp::format::vst3::PulpVst3Processor;
using pulp::test_support::ScopedManualSnapTimer;

namespace {

constexpr pulp::state::ParamID kGain = 1;

/// Everything the contract editors did, in order.
struct EditorLog {
    std::vector<std::string> calls;
    void* parent_handle = nullptr;
    EditorContext* context = nullptr;
    int idles = 0;
    double last_scale = 0.0;
    int live = 0;
    /// The parameter's value after EditorConfig::write_on_close wrote it.
    std::optional<float> value_written_on_close;

    bool saw(const std::string& call) const {
        for (const auto& c : calls)
            if (c == call)
                return true;
        return false;
    }
};
EditorLog g_log;

/// How the next editors and factory behave.
struct EditorConfig {
    bool attach_succeeds = true;
    bool fixed_size = false;
    bool default_hints = false;
    bool free_aspect = false;
    bool identity_adjust = false;
    bool factory_builds_editor = true;
    bool factory_supports_editor = true;
    /// The scale of the editor's own window: before and after it is attached.
    double window_scale = 1.0;
    double attached_scale = 0.0;
    /// Write 0 to the gain while detaching, as a momentary button does when the
    /// press it still holds is cancelled.
    bool write_on_close = false;
};
EditorConfig g_config;

class RecordingEditor final : public Editor {
  public:
    explicit RecordingEditor(EditorContext& context) : context_(context) {
        g_log.context = &context;
        ++g_log.live;
    }
    ~RecordingEditor() override {
        --g_log.live;
        g_log.calls.push_back("destroyed");
    }

    bool supports_parent(NativeParentKind kind) const override {
        return kind != NativeParentKind::none;
    }
    bool attach(const NativeParent& parent) override {
        g_log.calls.push_back(parent.kind == NativeParentKind::cocoa_view ? "attach:cocoa_view"
                                                                          : "attach:other");
        g_log.parent_handle = parent.handle;
        if (g_config.attached_scale > 0.0)
            size_.scale = g_config.attached_scale;
        return g_config.attach_succeeds;
    }
    void focus_changed(bool focused) override {
        g_log.calls.push_back(focused ? "focus:on" : "focus:off");
    }
    void detach() override {
        g_log.calls.push_back("detach");
        if (g_config.write_on_close) {
            context_.params().set(kGain, 0.0f);
            g_log.value_written_on_close = context_.params().get(kGain);
        }
    }
    void invalidate() override {
        g_log.calls.push_back("invalidate");
    }
    EditorSize size() const override {
        return size_;
    }
    bool set_size(const EditorSize& size) override {
        // An undersized window is refused.
        if (size.width < 200 || size.height < 150)
            return false;
        size_ = size;
        g_log.last_scale = size.scale;
        g_log.calls.push_back("set_size:" + std::to_string(size.width) + "x" +
                              std::to_string(size.height));
        return true;
    }
    ViewSize size_hints() const override {
        ViewSize hints;
        hints.preferred_width = 400;
        hints.preferred_height = 300;
        hints.min_width = 200;
        hints.min_height = 150;
        hints.max_width = 800;
        hints.max_height = 600;
        hints.aspect_ratio = g_config.free_aspect ? 0.0 : 4.0 / 3.0;
        if (g_config.default_hints) {
            hints.min_width = hints.min_height = 0;
            hints.max_width = hints.max_height = 0;
            hints.aspect_ratio = 0.0;
        }
        if (g_config.fixed_size) {
            hints.min_width = hints.max_width = 400;
            hints.min_height = hints.max_height = 300;
        }
        return hints;
    }
    EditorSize adjust_size(const EditorSize& proposed) const override {
        if (g_config.identity_adjust)
            return proposed;
        // Holds 4:3.
        EditorSize adjusted = proposed;
        adjusted.height = proposed.width * 3 / 4;
        return adjusted;
    }
    void idle() override {
        ++g_log.idles;
    }
    KeyDisposition offer_key(const EditorKeyEvent& event) override {
        if (event.key == EditorKey::space) {
            g_log.calls.push_back("offer:space");
            return KeyDisposition::forward;
        }
        g_log.calls.push_back("offer:char");
        return KeyDisposition::consumed;
    }

  private:
    EditorContext& context_;
    EditorSize size_{400, 300, g_config.window_scale};
};

class RecordingFactory final : public EditorFactory {
  public:
    bool supports(EditorRole role) const override {
        return role == EditorRole::editor && g_config.factory_supports_editor;
    }
    std::unique_ptr<Editor> create(pulp::format::Processor&, EditorContext& context,
                                   EditorRole role) override {
        if (role != EditorRole::editor || !g_config.factory_builds_editor)
            return nullptr;
        return std::make_unique<RecordingEditor>(context);
    }
};

class GainProcessor : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Contract Gain";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.vst3-contract-editor";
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
};

class ContractProcessor final : public GainProcessor {
  public:
    EditorFactory* editor_factory() override {
        return &factory_;
    }

  private:
    RecordingFactory factory_;
};

std::unique_ptr<pulp::format::Processor> create_contract_processor() {
    return std::make_unique<ContractProcessor>();
}
std::unique_ptr<pulp::format::Processor> create_plain_processor() {
    return std::make_unique<GainProcessor>();
}

// The create_view() path's view, as a marker this test can recognise.
class LegacyMarkerView final : public Steinberg::CPluginView {
  public:
    LegacyMarkerView() : CPluginView(nullptr) {}
};
int g_legacy_views = 0;

class ScopedEnvUnset {
  public:
    explicit ScopedEnvUnset(const char* name) : name_(name) {
        if (const char* prev = std::getenv(name))
            prev_ = std::string(prev);
#if defined(_WIN32)
        _putenv_s(name_.c_str(), "");
#else
        ::unsetenv(name_.c_str());
#endif
    }
    ~ScopedEnvUnset() {
        if (!prev_)
            return;
#if defined(_WIN32)
        _putenv_s(name_.c_str(), prev_->c_str());
#else
        ::setenv(name_.c_str(), prev_->c_str(), 1);
#endif
    }

  private:
    std::string name_;
    std::optional<std::string> prev_;
};

// Set `name` to `value` for one scope, then put back what was there (unset
// included).
class ScopedEnvSet {
  public:
    ScopedEnvSet(const char* name, const char* value) : name_(name) {
        if (const char* prev = std::getenv(name))
            prev_ = std::string(prev);
#if defined(_WIN32)
        _putenv_s(name_.c_str(), value);
#else
        ::setenv(name_.c_str(), value, 1);
#endif
    }
    ~ScopedEnvSet() {
#if defined(_WIN32)
        _putenv_s(name_.c_str(), prev_ ? prev_->c_str() : "");
#else
        if (prev_)
            ::setenv(name_.c_str(), prev_->c_str(), 1);
        else
            ::unsetenv(name_.c_str());
#endif
    }

  private:
    std::string name_;
    std::optional<std::string> prev_;
};

#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define PULP_TEST_NEEDS_DISPLAY 1
#else
#define PULP_TEST_NEEDS_DISPLAY 0
#endif

// Editors are refused in CI and headless environments (on X11 platforms, also
// without a display); these tests open one. The editors record calls and
// never reach a display server, so a placeholder DISPLAY is enough.
struct EditorEnvironment {
    ScopedEnvUnset disable_editor{"PULP_DISABLE_PLUGIN_EDITOR"};
    ScopedEnvUnset headless{"PULP_HEADLESS"};
    ScopedEnvUnset test_mode{"PULP_TEST_MODE"};
    ScopedEnvUnset ci{"CI"};
#if PULP_TEST_NEEDS_DISPLAY
    ScopedEnvSet display{"DISPLAY", ":99"};
    ScopedEnvUnset wayland{"WAYLAND_DISPLAY"};
#endif
};

class HostApp final : public Steinberg::Vst::IHostApplication {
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

// The host's side of the gesture path, rendered as "B1 V1 E1".
class HostEdits final : public Steinberg::Vst::IComponentHandler,
                        public Steinberg::Vst::IComponentHandler2 {
  public:
    Steinberg::tresult PLUGIN_API setDirty(Steinberg::TBool state) override {
        dirty = state != 0;
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API requestOpenEditor(Steinberg::FIDString) override {
        return Steinberg::kNotImplemented;
    }
    Steinberg::tresult PLUGIN_API startGroupEdit() override {
        return Steinberg::kNotImplemented;
    }
    Steinberg::tresult PLUGIN_API finishGroupEdit() override {
        return Steinberg::kNotImplemented;
    }
    Steinberg::tresult PLUGIN_API beginEdit(Steinberg::Vst::ParamID id) override {
        stream += "B" + std::to_string(id) + " ";
        ++open;
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API performEdit(Steinberg::Vst::ParamID id,
                                              Steinberg::Vst::ParamValue) override {
        stream += "V" + std::to_string(id) + " ";
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API endEdit(Steinberg::Vst::ParamID id) override {
        stream += "E" + std::to_string(id) + " ";
        --open;
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API restartComponent(Steinberg::int32) override {
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
        if (Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::Vst::IComponentHandler2::iid)) {
            *obj = static_cast<Steinberg::Vst::IComponentHandler2*>(this);
            return Steinberg::kResultTrue;
        }
        if (Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::Vst::IComponentHandler::iid) ||
            Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::FUnknown::iid)) {
            *obj = static_cast<Steinberg::Vst::IComponentHandler*>(this);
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

    std::string stream;
    int open = 0;
    bool dirty = false;
};

// Any non-null pointer stands in for the host's NSView: the adapter forwards
// it to the editor untouched.
int g_fake_parent = 0;
void* fake_parent() {
    return &g_fake_parent;
}

ContractPlugView* open_contract_view(PulpVst3Processor& processor) {
    auto* raw = processor.createView(Steinberg::Vst::ViewType::kEditor);
    REQUIRE(raw != nullptr);
    auto* view = dynamic_cast<ContractPlugView*>(raw);
    REQUIRE(view != nullptr);
    return view;
}

} // namespace

namespace pulp::format::vst3 {

Steinberg::IPlugView* make_plug_view(Processor&, state::StateStore&, runtime::AliveToken::Handle) {
    ++g_legacy_views;
    return new LegacyMarkerView();
}

} // namespace pulp::format::vst3

TEST_CASE("VST3 opens, resizes and closes a contract editor, twice",
          "[vst3][editor-host][vst3-contract]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    g_legacy_views = 0;
    HostApp host_app;
    HostEdits host;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    REQUIRE(processor.setComponentHandler(&host) == Steinberg::kResultOk);

    auto* view = open_contract_view(processor);
    REQUIRE(g_legacy_views == 0);

    // Size before attach: the editor's own size.
    Steinberg::ViewRect rect;
    REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
    REQUIRE(rect.getWidth() == 400);
    REQUIRE(rect.getHeight() == 300);

    REQUIRE(view->isPlatformTypeSupported(Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(view->isPlatformTypeSupported("not-a-platform") == Steinberg::kResultFalse);
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(g_log.saw("attach:cocoa_view"));
    REQUIRE(g_log.parent_handle == fake_parent());
    // onKeyDown is the press's only delivery, outside the native event path.
    REQUIRE(g_log.context->query_extension(
                pulp::format::editor_keys_after_native_pass_extension_id) == nullptr);

    // Size negotiation: 4:3, clamped to the editor's bounds.
    REQUIRE(view->canResize() == Steinberg::kResultTrue);
    Steinberg::ViewRect proposed(0, 0, 1000, 1000);
    REQUIRE(view->checkSizeConstraint(&proposed) == Steinberg::kResultTrue);
    REQUIRE(proposed.getWidth() == 800);
    REQUIRE(proposed.getHeight() == 600);
    Steinberg::ViewRect resized(0, 0, 640, 480);
    REQUIRE(view->onSize(&resized) == Steinberg::kResultTrue);
    REQUIRE(g_log.saw("set_size:640x480"));
    // An undersized host size is brought up to the editor's minimum.
    Steinberg::ViewRect tiny(0, 0, 100, 100);
    REQUIRE(view->onSize(&tiny) == Steinberg::kResultTrue);
    REQUIRE(g_log.saw("set_size:200x150"));
    REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
    REQUIRE(rect.getWidth() == 200);
    REQUIRE(rect.getHeight() == 150);

    // Space is offered and forwarded, so the host keeps its transport key;
    // a key the editor consumes is reported as handled.
    REQUIRE(view->onKeyDown(u' ', Steinberg::KEY_SPACE, 0) == Steinberg::kResultFalse);
    REQUIRE(g_log.saw("offer:space"));
    REQUIRE(view->onKeyDown(u'a', 0, 0) == Steinberg::kResultTrue);

    // A drag through the contract's port reaches the host as one gesture, and
    // closing the window mid-drag still ends it.
    auto& params = g_log.context->params();
    params.begin(kGain);
    params.set(kGain, 0.75f);
    REQUIRE(host.open == 1);
    REQUIRE(view->removed() == Steinberg::kResultOk);
    REQUIRE(g_log.saw("detach"));
    REQUIRE(host.open == 0);
    REQUIRE(host.stream.rfind("B1 ", 0) == 0);
    REQUIRE(host.stream.find("E1 ") != std::string::npos);
    view->release();
    REQUIRE(g_log.live == 0);

    // Reopen: a fresh editor sees the value the first one set.
    g_log.calls.clear();
    view = open_contract_view(processor);
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(g_log.context->params().get(kGain) == 0.75f);
    REQUIRE(view->removed() == Steinberg::kResultOk);
    view->release();
    REQUIRE(g_log.live == 0);
    REQUIRE(host.open == 0);
    REQUIRE_FALSE(g_log.saw("invalidate"));

    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("VST3 terminate closes a contract editor the host still holds",
          "[vst3][editor-host][vst3-contract]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    HostApp host_app;
    HostEdits host;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    REQUIRE(processor.setComponentHandler(&host) == Steinberg::kResultOk);

    auto* view = open_contract_view(processor);
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    g_log.context->params().begin(kGain);
    REQUIRE(host.open == 1);

    // The host tears the component down before the view, with its window
    // still open: the gesture is ended, the editor detaches in order (it is
    // not told its window is gone, because it is not) and is destroyed while
    // the processor that owns its factory still exists.
    g_config.write_on_close = true;
    host.stream.clear();
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
    // A write made while closing reaches a live store, as a complete edit.
    REQUIRE(g_log.value_written_on_close == 0.0f);
    REQUIRE(host.stream.find("V1 ") != std::string::npos);
    REQUIRE(host.stream.ends_with("E1 "));
    REQUIRE(g_log.saw("detach"));
    REQUIRE_FALSE(g_log.saw("invalidate"));
    REQUIRE(g_log.live == 0);
    REQUIRE(host.open == 0);
    REQUIRE(view->editor() == nullptr);

    // Every later call on the orphaned view is a harmless refusal.
    Steinberg::ViewRect rect;
    REQUIRE(view->getSize(&rect) == Steinberg::kResultFalse);
    REQUIRE(view->onKeyDown(u' ', Steinberg::KEY_SPACE, 0) == Steinberg::kResultFalse);
    view->removed();
    view->release();
}

TEST_CASE("VST3 opens no contract editor where editors are refused",
          "[vst3][editor-host][vst3-contract]") {
    g_log = {};
    g_config = {};
    g_legacy_views = 0;
    HostApp host_app;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);

    SECTION("a headless process") {
        EditorEnvironment env;
        ScopedEnvSet headless("PULP_HEADLESS", "1");
        REQUIRE(processor.createView(Steinberg::Vst::ViewType::kEditor) == nullptr);
    }
#if PULP_TEST_NEEDS_DISPLAY
    SECTION("no display") {
        EditorEnvironment env;
        ScopedEnvUnset display("DISPLAY");
        REQUIRE(processor.createView(Steinberg::Vst::ViewType::kEditor) == nullptr);
    }
#endif
    SECTION("the control: the same process with editors allowed opens one") {
        EditorEnvironment env;
        auto* raw = processor.createView(Steinberg::Vst::ViewType::kEditor);
        REQUIRE(dynamic_cast<ContractPlugView*>(raw) != nullptr);
        raw->release();
    }
    REQUIRE(g_log.live == 0);
    REQUIRE(g_legacy_views == 0);
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("VST3 keeps create_view() for a processor without an editor factory",
          "[vst3][editor-host][vst3-contract]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    g_legacy_views = 0;
    HostApp host_app;
    PulpVst3Processor processor(create_plain_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);

    auto* raw = processor.createView(Steinberg::Vst::ViewType::kEditor);
    REQUIRE(raw != nullptr);
    REQUIRE(dynamic_cast<ContractPlugView*>(raw) == nullptr);
    REQUIRE(g_legacy_views == 1);
    REQUIRE(g_log.live == 0);
    raw->release();
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("VST3 key callbacks map to the contract's key events",
          "[vst3][editor-host][vst3-contract]") {
    auto space =
        ContractPlugView::key_event(u' ', Steinberg::KEY_SPACE, Steinberg::kShiftKey, true);
    REQUIRE(space.key == EditorKey::space);
    REQUIRE(space.character == U' ');
    REQUIRE(space.modifiers == pulp::format::editor_modifier_shift);
    REQUIRE(space.is_down);

    auto escape = ContractPlugView::key_event(0, Steinberg::KEY_ESCAPE, 0, false);
    REQUIRE(escape.key == EditorKey::escape);
    REQUIRE(escape.character == 0);
    REQUIRE_FALSE(escape.is_down);

    REQUIRE(ContractPlugView::parent_kind(Steinberg::kPlatformTypeNSView) ==
            NativeParentKind::cocoa_view);
    REQUIRE(ContractPlugView::parent_kind(Steinberg::kPlatformTypeHWND) ==
            NativeParentKind::win32_window);
    REQUIRE(ContractPlugView::parent_kind("unknown") == NativeParentKind::none);
}

namespace {

// The host's window frame: records resize requests and answers them.
class HostFrame final : public Steinberg::IPlugFrame {
  public:
    Steinberg::tresult PLUGIN_API resizeView(Steinberg::IPlugView* view,
                                             Steinberg::ViewRect* rect) override {
        requests.push_back(std::to_string(rect->getWidth()) + "x" +
                           std::to_string(rect->getHeight()));
        if (inside_host_call)
            ++requests_inside_host_call;
        if (during_resize)
            during_resize();
        if (!accept)
            return Steinberg::kResultFalse;
        if (negotiate) {
            // A host that checks the size constraint inside resizeView.
            Steinberg::ViewRect negotiated = *rect;
            if (view->checkSizeConstraint(&negotiated) != Steinberg::kResultTrue)
                return Steinberg::kResultFalse;
            *rect = negotiated;
        }
        view->onSize(rect);
        return Steinberg::kResultTrue;
    }
    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
        if (Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::IPlugFrame::iid) ||
            Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::FUnknown::iid)) {
            *obj = static_cast<Steinberg::IPlugFrame*>(this);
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

    bool accept = true;
    /// What the host does inside resizeView before it answers.
    std::function<void()> during_resize;
    bool negotiate = false;
    std::vector<std::string> requests;
    int requests_inside_host_call = 0;
    /// True while the test is inside a call it makes as the host.
    static inline bool inside_host_call = false;
};

} // namespace

TEST_CASE("a VST3 contract editor reaches its host through the context",
          "[vst3][editor-host][vst3-contract]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    HostApp host_app;
    HostEdits host;
    HostFrame frame;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    REQUIRE(processor.setComponentHandler(&host) == Steinberg::kResultOk);

    auto* view = open_contract_view(processor);
    auto& context = *g_log.context;
    REQUIRE(context.visuals() == nullptr);
    REQUIRE(context.host_kind() == pulp::format::EditorHostKind::plugin);

    // No frame yet: the host cannot resize.
    REQUIRE_FALSE(context.request_resize({500, 375, 1.0}));
    REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(context.request_resize({500, 375, 1.0}));
    REQUIRE(frame.requests == std::vector<std::string>{"500x375"});
    REQUIRE(g_log.saw("set_size:500x375"));
    frame.accept = false;
    REQUIRE_FALSE(context.request_resize({600, 450, 1.0}));
    REQUIRE_FALSE(context.request_resize({0, 450, 1.0}));

    // Host actions: a dirty project reaches IComponentHandler2; the others
    // have no VST3 call and are declined.
    pulp::format::HostActionRequest dirty;
    dirty.action = pulp::format::HostAction::mark_state_dirty;
    REQUIRE(context.host_action(dirty));
    REQUIRE(host.dirty);
    pulp::format::HostActionRequest close;
    close.action = pulp::format::HostAction::close_editor;
    REQUIRE_FALSE(context.host_action(close));

    // Focus and key releases reach the editor too.
    REQUIRE(view->onFocus(true) == Steinberg::kResultTrue);
    REQUIRE(g_log.saw("focus:on"));
    REQUIRE(view->onKeyUp(u' ', Steinberg::KEY_SPACE, 0) == Steinberg::kResultFalse);

    REQUIRE(view->removed() == Steinberg::kResultOk);
    view->setFrame(nullptr);
    view->release();
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("a VST3 contract view refuses what its editor cannot do",
          "[vst3][editor-host][vst3-contract]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    HostApp host_app;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);

    // A factory that builds no editor, or does not offer the editor role,
    // gives the host no view at all.
    g_config.factory_builds_editor = false;
    REQUIRE(processor.createView(Steinberg::Vst::ViewType::kEditor) == nullptr);
    g_config = {};
    g_config.factory_supports_editor = false;
    REQUIRE(processor.createView(Steinberg::Vst::ViewType::kEditor) == nullptr);
    g_config = {};

    // A fixed-size editor is not resizable.
    g_config.fixed_size = true;
    auto* view = open_contract_view(processor);
    REQUIRE(view->canResize() == Steinberg::kResultFalse);

    // Bad arguments and unknown platforms are refused without touching the
    // editor.
    REQUIRE(view->getSize(nullptr) == Steinberg::kInvalidArgument);
    REQUIRE(view->onSize(nullptr) == Steinberg::kInvalidArgument);
    REQUIRE(view->checkSizeConstraint(nullptr) == Steinberg::kInvalidArgument);
    Steinberg::ViewRect empty(0, 0, 0, 0);
    REQUIRE(view->onSize(&empty) == Steinberg::kResultFalse);
    REQUIRE(view->checkSizeConstraint(&empty) == Steinberg::kResultFalse);
    REQUIRE(view->attached(fake_parent(), "not-a-platform") == Steinberg::kResultFalse);
    REQUIRE(view->attached(nullptr, Steinberg::kPlatformTypeNSView) == Steinberg::kResultFalse);
    // Keys before attach are the host's.
    REQUIRE(view->onKeyDown(u'a', 0, 0) == Steinberg::kResultFalse);

    // An editor that will not attach leaves the view unattached.
    g_config.attach_succeeds = false;
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultFalse);
    g_config.attach_succeeds = true;
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    // A second attach without removed() is refused.
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultFalse);

    // A host that releases the view without removed() has destroyed the
    // window already: the editor is invalidated, not detached.
    view->release();
    REQUIRE(g_log.saw("invalidate"));
    REQUIRE_FALSE(g_log.saw("detach"));
    REQUIRE(g_log.live == 0);
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("every VST3 key and platform type maps to the contract",
          "[vst3][editor-host][vst3-contract]") {
    struct Case {
        Steinberg::int16 code;
        EditorKey key;
    };
    const Case cases[] = {
        {Steinberg::KEY_RETURN, EditorKey::enter},
        {Steinberg::KEY_ENTER, EditorKey::enter},
        {Steinberg::KEY_TAB, EditorKey::tab},
        {Steinberg::KEY_BACK, EditorKey::backspace},
        {Steinberg::KEY_ESCAPE, EditorKey::escape},
        {Steinberg::KEY_DELETE, EditorKey::delete_forward},
        {Steinberg::KEY_LEFT, EditorKey::left},
        {Steinberg::KEY_RIGHT, EditorKey::right},
        {Steinberg::KEY_UP, EditorKey::up},
        {Steinberg::KEY_DOWN, EditorKey::down},
        {Steinberg::KEY_HOME, EditorKey::home},
        {Steinberg::KEY_END, EditorKey::end},
        {Steinberg::KEY_PAGEUP, EditorKey::page_up},
        {Steinberg::KEY_PAGEDOWN, EditorKey::page_down},
        {0, EditorKey::none},
    };
    for (const auto& c : cases) {
        CAPTURE(c.code);
        REQUIRE(ContractPlugView::key_event(0, c.code, 0, true).key == c.key);
    }

    const auto alt = ContractPlugView::key_event(u'x', 0, Steinberg::kAlternateKey, true);
    REQUIRE(alt.character == U'x');
    REQUIRE(alt.modifiers == pulp::format::editor_modifier_alt);
    REQUIRE(ContractPlugView::key_event(0, 0, Steinberg::kControlKey, true).modifiers ==
            pulp::format::editor_modifier_control);
#if defined(__APPLE__)
    REQUIRE(ContractPlugView::key_event(0, 0, Steinberg::kCommandKey, true).modifiers ==
            pulp::format::editor_modifier_command);
#else
    REQUIRE(ContractPlugView::key_event(0, 0, Steinberg::kCommandKey, true).modifiers ==
            pulp::format::editor_modifier_control);
#endif

    REQUIRE(ContractPlugView::parent_kind(Steinberg::kPlatformTypeUIView) ==
            NativeParentKind::uikit_view);
    REQUIRE(ContractPlugView::parent_kind(Steinberg::kPlatformTypeX11EmbedWindowID) ==
            NativeParentKind::x11_window);
    REQUIRE(ContractPlugView::parent_kind(nullptr) == NativeParentKind::none);
}

namespace {

// The main thread's event loop, where the idle timer fires: a dispatch timer
// source on Apple platforms, a chain of main-thread posts elsewhere (run here
// through a queued backend).
class MainLoop {
  public:
#if !defined(__APPLE__)
    MainLoop() {
        pulp::events::MainThreadDispatcher::Backend backend;
        backend.post = [this](pulp::events::Task task) {
            tasks_.push_back(std::move(task));
            return true;
        };
        backend.is_main_thread = [] { return true; };
        backend.post_after = [this](pulp::events::Task task, int) {
            tasks_.push_back(std::move(task));
            return true;
        };
        token_ = pulp::events::MainThreadDispatcher::register_backend(std::move(backend));
    }
    ~MainLoop() {
        pulp::events::MainThreadDispatcher::unregister_backend(token_);
    }
#endif

    /// Run the loop for about `seconds`.
    void run_for(double seconds) {
#if defined(__APPLE__)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
#else
        const int passes = static_cast<int>(seconds * 1000.0 / ContractPlugView::kIdleIntervalMs);
        for (int i = 0; i < passes; ++i) {
            auto batch = std::move(tasks_);
            tasks_.clear();
            for (auto& task : batch)
                task();
        }
#endif
    }

    /// Run the loop until `done()` holds, for at most `seconds`.
    template <typename Done> bool run_until(Done done, double seconds = 2.0) {
        for (double waited = 0.0; waited < seconds; waited += 0.02) {
            if (done())
                return true;
            run_for(0.02);
        }
        return done();
    }

  private:
#if !defined(__APPLE__)
    std::vector<pulp::events::Task> tasks_;
    pulp::events::MainThreadDispatcher::Token token_ = 0;
#endif
};

} // namespace

TEST_CASE("a VST3 contract editor ticks only while attached",
          "[vst3][editor-host][vst3-contract][idle]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    HostApp host_app;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    // Constructed after initialize() so its backend, where there is one, is the
    // active one.
    MainLoop loop;

    auto* view = open_contract_view(processor);
    loop.run_for(0.1);
    REQUIRE(g_log.idles == 0);

    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(loop.run_until([] { return g_log.idles >= 3; }));

    // removed(): the timer stops; nothing ticks afterwards.
    REQUIRE(view->removed() == Steinberg::kResultOk);
    const int after_removed = g_log.idles;
    loop.run_for(0.1);
    REQUIRE(g_log.idles == after_removed);

    // Attached again, it ticks again.
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(loop.run_until([after_removed] { return g_log.idles > after_removed; }));

    // Released without removed(): invalidated, and the timer never ticks the
    // destroyed view.
    view->release();
    REQUIRE(g_log.saw("invalidate"));
    const int after_release = g_log.idles;
    loop.run_for(0.1);
    REQUIRE(g_log.idles == after_release);

    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("a VST3 contract editor never ticks after terminate",
          "[vst3][editor-host][vst3-contract][idle]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    HostApp host_app;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    MainLoop loop;

    auto* view = open_contract_view(processor);
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(loop.run_until([] { return g_log.idles >= 1; }));

    REQUIRE(processor.terminate() == Steinberg::kResultOk);
    const int after_terminate = g_log.idles;
    loop.run_for(0.1);
    REQUIRE(g_log.idles == after_terminate);

    view->removed();
    view->release();
    loop.run_for(0.1);
    REQUIRE(g_log.idles == after_terminate);
}

TEST_CASE("the host's content scale reaches the contract editor's size",
          "[vst3][editor-host][vst3-contract][scale]") {
    using pulp::format::detail::HostPixelUnits;
    const auto units = GENERATE(HostPixelUnits::logical, HostPixelUnits::physical);
    pulp::test_support::ScopedHostPixelUnits host_units(units);
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    HostApp host_app;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);

    auto* view = open_contract_view(processor);
    Steinberg::FUnknownPtr<Steinberg::IPlugViewContentScaleSupport> scale_support(
        static_cast<Steinberg::IPlugView*>(view));
    REQUIRE(scale_support);

    REQUIRE(scale_support->setContentScaleFactor(2.0f) == Steinberg::kResultTrue);
    REQUIRE(g_log.last_scale == 2.0);
    REQUIRE(g_log.saw("set_size:400x300"));

    // A later host resize keeps the scale. In physical pixels at 200% the
    // editor gets half the host's numbers.
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    const int pixels = units == HostPixelUnits::physical ? 2 : 1;
    Steinberg::ViewRect resized(0, 0, 640 * pixels, 480 * pixels);
    REQUIRE(view->onSize(&resized) == Steinberg::kResultTrue);
    REQUIRE(g_log.saw("set_size:640x480"));
    REQUIRE(g_log.last_scale == 2.0);

    REQUIRE(scale_support->setContentScaleFactor(1.5f) == Steinberg::kResultTrue);
    REQUIRE(g_log.last_scale == 1.5);
    REQUIRE(scale_support->setContentScaleFactor(0.0f) == Steinberg::kResultFalse);
    REQUIRE(g_log.last_scale == 1.5);

    REQUIRE(view->removed() == Steinberg::kResultOk);
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
    // With the editor gone the host's scale has nowhere to go.
    REQUIRE(scale_support->setContentScaleFactor(2.0f) == Steinberg::kResultFalse);
    view->release();
}

namespace {

Steinberg::ViewRect constrained(ContractPlugView* view, int w, int h) {
    Steinberg::ViewRect rect(0, 0, w, h);
    REQUIRE(view->checkSizeConstraint(&rect) == Steinberg::kResultTrue);
    return rect;
}

} // namespace

TEST_CASE("a VST3 contract view applies the editor's declared aspect and bounds",
          "[vst3][editor-host][vst3-contract][resize-hints]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    g_config.identity_adjust = true; // the session alone enforces the hints
    HostApp host_app;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    auto* view = open_contract_view(processor);

    REQUIRE(view->canResize() == Steinberg::kResultTrue);
    // Too big in both axes: the largest 4:3 box inside the bounds.
    auto r = constrained(view, 1000, 1000);
    REQUIRE(r.getWidth() == 800);
    REQUIRE(r.getHeight() == 600);
    // Wide request: the height decides.
    r = constrained(view, 640, 300);
    REQUIRE(r.getWidth() == 400);
    REQUIRE(r.getHeight() == 300);
    // Tall request: the width decides.
    r = constrained(view, 480, 900);
    REQUIRE(r.getWidth() == 480);
    REQUIRE(r.getHeight() == 360);
    // Under the minimum: moved up without leaving 4:3.
    r = constrained(view, 100, 100);
    REQUIRE(r.getWidth() == 200);
    REQUIRE(r.getHeight() == 150);
    view->release();

    SECTION("without an aspect, each axis is clamped on its own") {
        g_config.free_aspect = true;
        auto* free_view = open_contract_view(processor);
        REQUIRE(free_view->canResize() == Steinberg::kResultTrue);
        auto fr = constrained(free_view, 1000, 100);
        REQUIRE(fr.getWidth() == 800);
        REQUIRE(fr.getHeight() == 150);
        free_view->release();
    }
    SECTION("an editor with default hints is fixed-size") {
        g_config.default_hints = true;
        auto* fixed_view = open_contract_view(processor);
        REQUIRE(fixed_view->canResize() == Steinberg::kResultFalse);
        auto fr = constrained(fixed_view, 900, 900);
        REQUIRE(fr.getWidth() == 400);
        REQUIRE(fr.getHeight() == 300);
        fixed_view->release();
    }
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE(
    "a VST3 host that calls onSize without checkSizeConstraint gets the snapped size asked back "
    "once its sizes settle",
    "[vst3][editor-host][vst3-contract][resize-hints]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    g_config.identity_adjust = true; // the session alone enforces the hints
    ScopedManualSnapTimer settle;
    HostApp host_app;
    HostFrame frame;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    auto* view = open_contract_view(processor);
    REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);

    // Off the 4:3 aspect: the editor takes the 4:3 box inside it at once, and
    // nothing is asked of the host from inside its own call.
    Steinberg::ViewRect off_aspect(0, 0, 900, 500);
    HostFrame::inside_host_call = true;
    REQUIRE(view->onSize(&off_aspect) == Steinberg::kResultTrue);
    HostFrame::inside_host_call = false;
    REQUIRE(frame.requests.empty());
    REQUIRE(g_log.saw("set_size:667x500"));
    REQUIRE(settle.armed());
    REQUIRE(settle.delay_ms() == pulp::format::ContractEditorSession::kSnapSettleMs);

    // A drag of 30 more sizes: every one re-arms the settle timer, and the
    // host is asked for nothing while they keep coming.
    for (int i = 0; i < 30; ++i) {
        Steinberg::ViewRect drag(0, 0, 900 + i, 500);
        HostFrame::inside_host_call = true;
        REQUIRE(view->onSize(&drag) == Steinberg::kResultTrue);
        HostFrame::inside_host_call = false;
    }
    REQUIRE(settle.starts() == 31);
    REQUIRE(frame.requests.empty());
    REQUIRE(frame.requests_inside_host_call == 0);

    // The sizes stop: the last snapped size is asked back, once, from the
    // settle timer and not from a host call.
    settle.fire();
    REQUIRE(frame.requests == std::vector<std::string>{"667x500"});
    REQUIRE(frame.requests_inside_host_call == 0);
    REQUIRE_FALSE(settle.armed());
    settle.fire();
    REQUIRE(frame.requests.size() == 1);

    // A host that refuses the request leaves the editor on its aspect.
    frame.accept = false;
    frame.requests.clear();
    Steinberg::ViewRect again(0, 0, 700, 300);
    REQUIRE(view->onSize(&again) == Steinberg::kResultTrue);
    REQUIRE(g_log.saw("set_size:400x300"));
    settle.fire();
    REQUIRE(frame.requests == std::vector<std::string>{"400x300"});
    frame.accept = true;

    // One pixel off the aspect is rounding: the editor still gets the
    // constrained size, and nothing is asked back.
    frame.requests.clear();
    Steinberg::ViewRect one_off(0, 0, 640, 481);
    REQUIRE(view->onSize(&one_off) == Steinberg::kResultTrue);
    REQUIRE(g_log.saw("set_size:640x480"));
    REQUIRE_FALSE(settle.armed());
    // One pixel outside the limits: the editor is never handed it.
    Steinberg::ViewRect under_min(0, 0, 199, 150);
    REQUIRE(view->onSize(&under_min) == Steinberg::kResultTrue);
    REQUIRE(g_log.saw("set_size:200x150"));
    REQUIRE_FALSE(g_log.saw("set_size:199x150"));
    REQUIRE_FALSE(settle.armed());
    Steinberg::ViewRect over_max(0, 0, 801, 601);
    REQUIRE(view->onSize(&over_max) == Steinberg::kResultTrue);
    REQUIRE(g_log.saw("set_size:800x600"));
    REQUIRE_FALSE(g_log.saw("set_size:801x601"));
    REQUIRE_FALSE(settle.armed());
    settle.fire();
    REQUIRE(frame.requests.empty());

    // A snapped size followed by one that fits cancels the request.
    Steinberg::ViewRect off_again(0, 0, 700, 300);
    Steinberg::ViewRect on_aspect(0, 0, 640, 480);
    REQUIRE(view->onSize(&off_again) == Steinberg::kResultTrue);
    REQUIRE(settle.armed());
    REQUIRE(view->onSize(&on_aspect) == Steinberg::kResultTrue);
    REQUIRE_FALSE(settle.armed());
    settle.fire();
    REQUIRE(frame.requests.empty());

    // A request still pending when the view is removed is never made.
    REQUIRE(view->onSize(&off_again) == Steinberg::kResultTrue);
    REQUIRE(view->removed() == Steinberg::kResultOk);
    settle.fire();
    REQUIRE(frame.requests.empty());
    view->setFrame(nullptr);
    view->release();

    // Control: a fixed-size editor takes no host size and is told nothing; the
    // host is asked for the editor's own size.
    g_config.default_hints = true;
    auto* fixed = open_contract_view(processor);
    fixed->setFrame(&frame);
    REQUIRE(fixed->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    Steinberg::ViewRect fixed_size(0, 0, 700, 300);
    const auto calls_before = g_log.calls.size();
    REQUIRE(fixed->onSize(&fixed_size) == Steinberg::kResultTrue);
    REQUIRE(g_log.calls.size() == calls_before);
    REQUIRE(frame.requests.empty());
    settle.fire();
    REQUIRE(frame.requests == std::vector<std::string>{"400x300"});
    REQUIRE(fixed->removed() == Steinberg::kResultOk);
    fixed->setFrame(nullptr);
    fixed->release();
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("a VST3 host's off-aspect size is asked back on the real main loop",
          "[vst3][editor-host][vst3-contract][resize-hints][wallclock]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    g_config.identity_adjust = true;
    HostApp host_app;
    HostFrame frame;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    MainLoop loop;
    auto* view = open_contract_view(processor);
    REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    Steinberg::ViewRect off_aspect(0, 0, 900, 500);
    REQUIRE(view->onSize(&off_aspect) == Steinberg::kResultTrue);
    // Only the positive half is timed: the request arrives, from the main loop.
    REQUIRE(loop.run_until([&] { return !frame.requests.empty(); }));
    REQUIRE(frame.requests.front() == "667x500");
    REQUIRE(frame.requests_inside_host_call == 0);
    REQUIRE(view->removed() == Steinberg::kResultOk);
    view->setFrame(nullptr);
    view->release();
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("VST3 synchronously acknowledges a fixed editor's resize request",
          "[vst3][editor-host][resize-ack]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    g_config.default_hints = true;
    ScopedManualSnapTimer settle;
    HostApp host_app;
    HostFrame frame;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    auto* view = open_contract_view(processor);
    REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(g_log.context->request_resize({600, 450, 1.0}));
    REQUIRE(g_log.saw("set_size:600x450"));
    REQUIRE_FALSE(settle.armed());
    Steinberg::ViewRect rect;
    REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
    REQUIRE(rect.getWidth() == 600);
    REQUIRE(rect.getHeight() == 450);
    REQUIRE(view->removed() == Steinberg::kResultTrue);
    view->release();
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("a fixed editor's requested size survives host constraint negotiation",
          "[vst3][editor-host][resize-ack]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    g_config.default_hints = true;
    ScopedManualSnapTimer settle;
    HostApp host_app;
    HostFrame frame;
    frame.negotiate = true;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    auto* view = open_contract_view(processor);
    REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
            Steinberg::kResultTrue);
    REQUIRE(g_log.context->request_resize({600, 450, 1.0}));
    REQUIRE(g_log.saw("set_size:600x450"));
    // Not an exemption for anything else: an unsolicited proposal stays fixed.
    Steinberg::ViewRect other(0, 0, 700, 525);
    REQUIRE(view->checkSizeConstraint(&other) == Steinberg::kResultTrue);
    REQUIRE(other.getWidth() == 600);
    REQUIRE(other.getHeight() == 450);
    REQUIRE(view->removed() == Steinberg::kResultTrue);
    view->release();
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

#if defined(__linux__)

namespace {

// A host's IRunLoop that does nothing until the test turns it by hand.
class FakeVst3RunLoop final : public Steinberg::Linux::IRunLoop {
  public:
    Steinberg::tresult PLUGIN_API registerEventHandler(
        Steinberg::Linux::IEventHandler* handler, Steinberg::Linux::FileDescriptor fd) override {
        handlers.push_back({handler, fd});
        return Steinberg::kResultTrue;
    }
    Steinberg::tresult PLUGIN_API
    unregisterEventHandler(Steinberg::Linux::IEventHandler* handler) override {
        for (auto it = handlers.begin(); it != handlers.end(); ++it)
            if (it->first == handler) {
                handlers.erase(it);
                return Steinberg::kResultTrue;
            }
        return Steinberg::kResultFalse;
    }
    Steinberg::tresult PLUGIN_API registerTimer(Steinberg::Linux::ITimerHandler* handler,
                                                Steinberg::Linux::TimerInterval ms) override {
        timers.push_back({handler, ms});
        return Steinberg::kResultTrue;
    }
    Steinberg::tresult PLUGIN_API
    unregisterTimer(Steinberg::Linux::ITimerHandler* handler) override {
        for (auto it = timers.begin(); it != timers.end(); ++it)
            if (it->first == handler) {
                timers.erase(it);
                return Steinberg::kResultTrue;
            }
        return Steinberg::kResultFalse;
    }
    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
        if (Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::Linux::IRunLoop::iid) ||
            Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::FUnknown::iid)) {
            *obj = static_cast<Steinberg::Linux::IRunLoop*>(this);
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

    void fire_timers() {
        auto copy = timers;
        for (auto& entry : copy)
            entry.first->onTimer();
    }

    std::vector<std::pair<Steinberg::Linux::IEventHandler*, int>> handlers;
    std::vector<std::pair<Steinberg::Linux::ITimerHandler*, std::uint64_t>> timers;
};

class FakeVst3Frame final : public Steinberg::IPlugFrame {
  public:
    explicit FakeVst3Frame(FakeVst3RunLoop* run_loop) : run_loop_(run_loop) {}
    Steinberg::tresult PLUGIN_API resizeView(Steinberg::IPlugView*, Steinberg::ViewRect*) override {
        return Steinberg::kResultTrue;
    }
    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
        if (run_loop_ != nullptr &&
            Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::Linux::IRunLoop::iid)) {
            *obj = static_cast<Steinberg::Linux::IRunLoop*>(run_loop_);
            return Steinberg::kResultTrue;
        }
        if (Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::IPlugFrame::iid) ||
            Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::FUnknown::iid)) {
            *obj = static_cast<Steinberg::IPlugFrame*>(this);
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

  private:
    FakeVst3RunLoop* run_loop_;
};

} // namespace

TEST_CASE("a VST3 contract editor runs its idle tick and posts through the host's IRunLoop",
          "[vst3][editor-host][vst3-contract][idle][host-run-loop]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    HostApp host_app;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    REQUIRE_FALSE(pulp::platform::main_thread_supported());

    FakeVst3RunLoop run_loop;
    FakeVst3Frame frame(&run_loop);
    auto* view = open_contract_view(processor);

    // The frame brings the host's loop; the platform layer lends it to the
    // editor's posts and timers, and watches one descriptor for wake-ups.
    REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
    REQUIRE(pulp::platform::main_thread_supported());
    REQUIRE(run_loop.timers.empty());

    REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeX11EmbedWindowID) ==
            Steinberg::kResultTrue);
    // The idle tick is the host's timer, at the session's interval, and runs
    // only when the host turns its loop.
    REQUIRE(run_loop.timers.size() == 1);
    REQUIRE(run_loop.timers[0].second == ContractPlugView::kIdleIntervalMs);
    REQUIRE(g_log.idles == 0);
    run_loop.fire_timers();
    run_loop.fire_timers();
    REQUIRE(g_log.idles == 2);

    // Work posted from another thread runs on this thread when the host's
    // descriptor watch fires.
    REQUIRE_FALSE(run_loop.handlers.empty());
    std::thread::id ran_on;
    std::function<void()> task = [&] { ran_on = std::this_thread::get_id(); };
    bool posted = false;
    std::thread worker([&] { posted = pulp::format::detail::post_to_main_thread(task); });
    worker.join();
    REQUIRE(posted);
    REQUIRE(ran_on == std::thread::id{});
    for (auto& entry : run_loop.handlers)
        entry.first->onFDIsSet(entry.second);
    REQUIRE(ran_on == std::this_thread::get_id());

    // removed(): the idle timer goes; the loop stays lent while the frame is.
    REQUIRE(view->removed() == Steinberg::kResultOk);
    REQUIRE(run_loop.timers.empty());
    run_loop.fire_timers();
    REQUIRE(g_log.idles == 2);

    // The frame going away withdraws every registration the host holds.
    REQUIRE(view->setFrame(nullptr) == Steinberg::kResultTrue);
    REQUIRE(run_loop.handlers.empty());
    REQUIRE(run_loop.timers.empty());
    REQUIRE_FALSE(pulp::platform::main_thread_supported());
    std::function<void()> late = [] {};
    REQUIRE_FALSE(pulp::format::detail::post_to_main_thread(late));

    view->release();
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

TEST_CASE("a VST3 host without an IRunLoop leaves the editor's posts refused",
          "[vst3][editor-host][vst3-contract][host-run-loop]") {
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    HostApp host_app;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);

    FakeVst3Frame frame(nullptr);
    auto* view = open_contract_view(processor);
    REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
    REQUIRE_FALSE(pulp::platform::main_thread_supported());
    std::function<void()> task = [] {};
    REQUIRE_FALSE(pulp::format::detail::post_to_main_thread(task));
    view->release();
    REQUIRE(processor.terminate() == Steinberg::kResultOk);
}

#endif // __linux__

TEST_CASE("a VST3 host's physical sizes reach the editor as logical ones",
          "[vst3][editor-host][vst3-contract][scale]") {
    using pulp::format::detail::HostPixelUnits;
    using pulp::test_support::ScopedHostPixelUnits;
    EditorEnvironment env;
    g_log = {};
    g_config = {};
    ScopedManualSnapTimer settle;
    HostApp host_app;
    HostFrame frame;
    PulpVst3Processor processor(create_contract_processor);
    REQUIRE(processor.initialize(&host_app) == Steinberg::kResultOk);
    Steinberg::ViewRect rect;
    const auto is = [&rect](int w, int h) { return rect.getWidth() == w && rect.getHeight() == h; };
    const auto close = [&](ContractPlugView* view) {
        view->removed();
        view->setFrame(nullptr);
        view->release();
        REQUIRE(processor.terminate() == Steinberg::kResultOk);
    };

    SECTION("at 100% nothing changes") {
        ScopedHostPixelUnits physical(HostPixelUnits::physical);
        auto* view = open_contract_view(processor);
        REQUIRE(view->setContentScaleFactor(1.0f) == Steinberg::kResultTrue);
        REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(is(400, 300));
        Steinberg::ViewRect resized(0, 0, 640, 480);
        REQUIRE(view->onSize(&resized) == Steinberg::kResultTrue);
        REQUIRE(g_log.saw("set_size:640x480"));
        close(view);
    }
    SECTION("at 150% named by the host") {
        ScopedHostPixelUnits physical(HostPixelUnits::physical);
        auto* view = open_contract_view(processor);
        REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
        REQUIRE(view->setContentScaleFactor(1.5f) == Steinberg::kResultTrue);
        REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(is(600, 450));
        REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
                Steinberg::kResultTrue);
        REQUIRE_FALSE(settle.armed());

        rect = {0, 0, 3000, 3000};
        REQUIRE(view->checkSizeConstraint(&rect) == Steinberg::kResultTrue);
        REQUIRE(is(1200, 900));
        rect = {0, 0, 1000, 750};
        REQUIRE(view->checkSizeConstraint(&rect) == Steinberg::kResultTrue);
        REQUIRE(is(1000, 750));
        REQUIRE(view->onSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(g_log.saw("set_size:667x500"));
        REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(is(1000, 750));

        REQUIRE(g_log.context->request_resize({500, 375, 1.0}));
        REQUIRE(frame.requests == std::vector<std::string>{"750x563"});
        REQUIRE(g_log.saw("set_size:500x375"));

        frame.requests.clear();
        REQUIRE(view->setContentScaleFactor(2.0f) == Steinberg::kResultTrue);
        REQUIRE(frame.requests.empty());
        settle.fire();
        REQUIRE(frame.requests == std::vector<std::string>{"1000x750"});

        rect = {0, 0, 1200, 900};
        REQUIRE(view->onSize(&rect) == Steinberg::kResultTrue);
        frame.accept = false;
        REQUIRE(view->setContentScaleFactor(3.0f) == Steinberg::kResultTrue);
        g_log.calls.clear();
        settle.fire();
        REQUIRE(frame.requests.back() == "1800x1350");
        REQUIRE(g_log.saw("set_size:400x300"));
        REQUIRE_FALSE(settle.armed());

        // It is the window's size that counts, not the size the editor took in it.
        rect = {0, 0, 960, 1200};
        REQUIRE(view->onSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(view->setContentScaleFactor(2.0f) == Steinberg::kResultTrue);
        g_log.calls.clear();
        settle.fire();
        REQUIRE(g_log.saw("set_size:480x360"));

        // A host may release the view inside the call and then refuse.
        REQUIRE(view->setContentScaleFactor(3.0f) == Steinberg::kResultTrue);
        const int live = g_log.live;
        frame.during_resize = [&] { close(view); };
        g_log.calls.clear();
        settle.fire();
        REQUIRE(g_log.live == live - 1);
        REQUIRE_FALSE(g_log.saw("set_size:320x240"));
    }
    SECTION("the host terminates the plug-in while the editor asks for a size") {
        ScopedHostPixelUnits physical(HostPixelUnits::physical);
        auto* view = open_contract_view(processor);
        REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
        REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
                Steinberg::kResultTrue);
        REQUIRE(view->setContentScaleFactor(1.5f) == Steinberg::kResultTrue);
        REQUIRE(settle.armed());
        frame.accept = false;
        frame.during_resize = [&] { REQUIRE(processor.terminate() == Steinberg::kResultOk); };
        REQUIRE_FALSE(g_log.context->request_resize({500, 375, 1.0}));
        REQUIRE(g_log.live == 0);
        REQUIRE_FALSE(settle.armed());
        view->removed();
        view->setFrame(nullptr);
        view->release();
    }
    SECTION("at 150% known only from the editor's own window") {
        ScopedHostPixelUnits physical(HostPixelUnits::physical);
        g_config.window_scale = 1.5;
        auto* view = open_contract_view(processor);
        REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(is(600, 450));
        close(view);
    }
    SECTION("a scale the window has only once attached is asked for") {
        ScopedHostPixelUnits physical(HostPixelUnits::physical);
        g_config.attached_scale = 1.5;
        auto* view = open_contract_view(processor);
        REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
        REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(is(400, 300));
        REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
                Steinberg::kResultTrue);
        REQUIRE(frame.requests.empty());
        REQUIRE(settle.armed());
        settle.fire();
        REQUIRE(frame.requests == std::vector<std::string>{"600x450"});

        // A closed view has no window left to correct at a new scale.
        view->removed();
        REQUIRE(view->setContentScaleFactor(2.0f) == Steinberg::kResultTrue);
        REQUIRE_FALSE(settle.armed());
        REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(is(800, 600));
        // The host makes the next window from that answer. It has the first
        // window's scale again, so it is too large, not the size asked for then.
        frame.requests.clear();
        REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
                Steinberg::kResultTrue);
        REQUIRE(settle.armed());
        settle.fire();
        REQUIRE(frame.requests == std::vector<std::string>{"600x450"});
        close(view);
    }
    SECTION("a fixed-size editor's own request survives rounding") {
        ScopedHostPixelUnits physical(HostPixelUnits::physical);
        const float scale = GENERATE(0.5f, 1.5f);
        CAPTURE(scale);
        g_config.default_hints = true;
        auto* view = open_contract_view(processor);
        REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
        REQUIRE(view->setContentScaleFactor(scale) == Steinberg::kResultTrue);
        REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
                Steinberg::kResultTrue);
        frame.negotiate = true;
        REQUIRE(g_log.context->request_resize({601, 401, 1.0}));
        REQUIRE(g_log.saw("set_size:601x401"));
        close(view);
    }
    SECTION("a Cocoa host's sizes stay logical at any scale") {
        ScopedHostPixelUnits logical(HostPixelUnits::logical);
        auto* view = open_contract_view(processor);
        REQUIRE(view->attached(fake_parent(), Steinberg::kPlatformTypeNSView) ==
                Steinberg::kResultTrue);
        REQUIRE(view->setContentScaleFactor(1.5f) == Steinberg::kResultTrue);
        REQUIRE_FALSE(settle.armed());
        REQUIRE(view->getSize(&rect) == Steinberg::kResultTrue);
        REQUIRE(is(400, 300));
        Steinberg::ViewRect resized(0, 0, 640, 480);
        REQUIRE(view->onSize(&resized) == Steinberg::kResultTrue);
        REQUIRE(g_log.saw("set_size:640x480"));
        close(view);
    }
    g_config = {};
}
