// A host may close an editor from inside one of the editor's own calls, for
// example in the callback of a parameter that the editor's script just set.
// Without a memory checker these cases can pass by luck, so run them under
// AddressSanitizer or Guard Malloc when changing the code they cover.

#include "support/unique_temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <pulp/format/editor_idle_pump.hpp>
#include <pulp/format/editor_owner.hpp>
#include <pulp/format/host_parameter_edit.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/view_bridge.hpp>
#include <pulp/runtime/alive_token.hpp>
#include <pulp/state/store.hpp>
#include <pulp/view/frame_clock.hpp>
#include <pulp/view/host_frame_pump.hpp>
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/pointer_dispatch.hpp>
#include <pulp/view/script_event_dispatch.hpp>
#include <pulp/view/scripted_ui.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/view_lifecycle.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>

using namespace pulp;

namespace {

constexpr state::ParamID kGain = 1;
constexpr state::ParamID kMode = 2;

// Every handler goes on after its first setParam, which is where the host
// closes the editor.
constexpr const char* kScript = R"JS(
createPanel('page', '');
setFlex('page', 'width', 200);
setFlex('page', 'height', 100);
registerPointer('page');
function edit() { setParam('Gain', 1); setParam('Gain', 0.25); createLabel('late', 'x', 'page'); }
on('page', 'pointerdown', edit);
on('document', 'keydown', edit);
onParamChanged('Mode', function (p) { if (p.value > 0.7) edit(); });
var timer = false;
onParamChanged('Mode', function (p) {
    if (p.value > 0.2 && p.value < 0.4 && !timer) { timer = true; setTimeout(edit, 1); }
});
)JS";

// Edits while it is being evaluated.
constexpr const char* kLoadingScript = R"JS(
createPanel('page', '');
setParam('Gain', 1); setParam('Gain', 0.25); createLabel('late', 'x', 'page');
)JS";

int g_views = 0;
// Views told that their plug-in is gone, and views destroyed after that.
int g_told = 0;
int g_destroyed_told = 0;
// Whether the last frame ran to its end.
bool g_frame_finished = false;

class CountedView final : public view::View, public format::EditorOwnerObserver {
  public:
    CountedView() {
        ++g_views;
    }
    ~CountedView() override {
        --g_views;
        g_destroyed_told += told_;
    }
    void on_owner_released() override {
        ++g_told;
        told_ = true;
    }
    void advance_animations(float dt) override {
        View::advance_animations(dt);
        if (const auto run = std::exchange(on_advance, {}))
            run();
    }
    static inline std::function<void()> on_advance;

  private:
    bool told_ = false;
};

class ScriptedProcessor final : public format::Processor {
  public:
    explicit ScriptedProcessor(std::filesystem::path script) : script_(std::move(script)) {}

    std::function<void()> on_resized;
    int closed = 0;
    // Evaluate the script on the second frame, as an editor in a DAW does.
    bool deferred = false;
    // A reload replaces the script, in the live session or with a new view.
    bool in_place = false;
    std::uint64_t generation = 0;
    void replace_script(const char* script) {
        script_.replace_filename("next.js");
        std::ofstream(script_) << script;
        ++generation;
    }

    format::PluginDescriptor descriptor() const override {
        return {"Close", "Pulp", "com.pulp.close", "1.0.0", format::PluginCategory::Effect};
    }
    void define_parameters(state::StateStore& store) override {
        store.add_parameter({kGain, "Gain", "", {0.0f, 1.0f, 0.0f}});
        store.add_parameter({kMode, "Mode", "", {0.0f, 1.0f, 0.0f}});
    }
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const format::ProcessContext&) override {}
    format::ViewSize view_size() const override {
        return {200, 100, 100, 50, 400, 200};
    }

    bool supports_editor_reload() const override {
        return true;
    }
    std::uint64_t editor_reload_generation() const override {
        return generation;
    }
    bool supports_in_place_scripted_ui_reload() const override {
        return in_place;
    }
    bool reload_active_scripted_ui_in_place(std::string* error) override {
        return session_->reload_from(script_, error);
    }

    view::ScriptedUiSession* active_scripted_ui() override {
        return session_.get();
    }
    const view::ScriptedUiSession* active_scripted_ui() const override {
        return session_.get();
    }
    std::unique_ptr<view::View> create_view() override {
        auto root = std::make_unique<CountedView>();
        root->set_bounds({0, 0, 200, 100});
        session_ = std::make_unique<view::ScriptedUiSession>(
            *root, state(),
            view::ScriptedUiOptions{
                .script_path = script_, .enable_hot_reload = false, .enable_theme_reload = false});
        if (!deferred)
            return session_->load() ? std::move(root) : nullptr;
        const view::ScopedDeferredDocumentLoad hosted;
        return session_->load_deferrable() ? std::move(root) : nullptr;
    }
    void on_view_closed(view::View&) override {
        ++closed;
        session_.reset();
    }
    void on_view_resized(view::View&, uint32_t, uint32_t) override {
        if (const auto notify = on_resized)
            notify();
    }

  private:
    std::filesystem::path script_;
    std::unique_ptr<view::ScriptedUiSession> session_;
};

// What a host frees when it destroys the plug-in.
struct Instance {
    explicit Instance(const std::filesystem::path& script, std::function<void()> on_edit,
                      std::function<void()> on_end)
        : processor(script),
          edits(store, {.begin = {},
                        // Mode is the host's own parameter here; only an edit of Gain is
                        // the editor's.
                        .value =
                            [on_edit = std::move(on_edit)](state::ParamID id, float, float) {
                                if (id == kGain)
                                    on_edit();
                            },
                        .end = [on_end = std::move(on_end)](state::ParamID) { on_end(); }}) {
        processor.set_state_store(&store);
        processor.define_parameters(store);
    }
    state::StateStore store;
    ScriptedProcessor processor;
    format::HostParameterEditBridge edits;
    runtime::AliveToken alive;
};

// Stands in for the native plug-in window: it owns the frame clock and makes
// the calls into the editor that a DAW's events cause.
class FakeWindow final : public view::PluginViewHost {
  public:
    explicit FakeWindow(view::View& root) : root_(root) {
        root_.set_frame_clock(&clock);
        root_.set_plugin_view_host(this);
    }
    ~FakeWindow() override {
        root_.set_plugin_view_host(nullptr);
        root_.set_frame_clock(nullptr);
    }
    view::NativeViewHandle native_handle() override {
        return nullptr;
    }
    void attach_to_parent(view::NativeViewHandle) override {
        attached = true;
    }
    void detach() override {
        attached = false;
    }
    void repaint() override {}
    void set_size(uint32_t w, uint32_t h) override {
        size_ = {w, h};
        if (const auto notify = on_resize_)
            notify(w, h);
    }
    Size get_size() const override {
        return size_;
    }
    void set_resize_callback(std::function<void(uint32_t, uint32_t)> callback) override {
        on_resize_ = std::move(callback);
    }
    void set_idle_callback(std::function<void()> callback) override {
        on_idle_ = std::move(callback);
    }

    void press() {
        const view::EditorCallScope call;
        root_.layout_children_if_needed();
        auto* target = root_.hit_test({20, 20});
        REQUIRE(target != nullptr);
        view::deliver_mouse_down(root_, target, {20, 20}, 0);
    }
    void frame() {
        const view::EditorCallScope call;
        if (const auto idle = on_idle_)
            idle();
        if (!attached)
            return;
        root_.layout_children_if_needed();
        now_ += 1.0 / 60.0;
        const auto tick = view::begin_host_frame(&root_, clock, pump_, now_, true);
        g_frame_finished = !tick.closed && view::advance_host_frame(&root_, clock, tick.dt);
    }

    view::FrameClock clock;
    bool attached = true;

  private:
    view::View& root_;
    view::HostFramePump pump_;
    double now_ = 1.0;
    Size size_{200, 100};
    std::function<void(uint32_t, uint32_t)> on_resize_;
    std::function<void()> on_idle_;
};

class Daw {
  public:
    explicit Daw(const char* script = kScript)
        : script_(test::make_unique_temp_dir("pulp-close-inside-call") / "main.js") {
        std::ofstream(script_) << script;
        instance = std::make_unique<Instance>(
            script_, [this] { edited(); },
            [this] {
                if (const auto run = std::exchange(on_end, {}))
                    run();
            });
    }
    ~Daw() {
        close();
        instance.reset();
        std::filesystem::remove_all(script_.parent_path());
    }

    void open() {
        bridge = std::make_unique<format::ViewBridge>(instance->processor, instance->store,
                                                      instance->alive.capture());
        REQUIRE(bridge->open());
        window = std::make_unique<FakeWindow>(*bridge->view());
        window->set_idle_callback(format::make_editor_idle_pump(*bridge));
        window->set_resize_callback(
            [b = bridge.get()](uint32_t w, uint32_t h) { b->resize(w, h); });
        bridge->notify_attached();
        window->frame();
    }
    // The order the format adapters use.
    void close() {
        view::PluginViewHost::close(std::move(window));
        if (bridge_is_a_member && bridge) {
            bridge->close();
            bridge.reset();
        }
        format::ViewBridge::close(std::move(bridge));
    }

    void edited() {
        ++edits;
        if (const auto run = std::exchange(on_edit, {}))
            run();
    }

    std::unique_ptr<Instance> instance;
    std::unique_ptr<format::ViewBridge> bridge;
    std::unique_ptr<FakeWindow> window;
    std::function<void()> on_edit;
    std::function<void()> on_end;
    int edits = 0;
    // As in the VST3 view, which goes with the bridge when the host releases it.
    bool bridge_is_a_member = false;

  private:
    std::filesystem::path script_;
};

enum class From {
    press,
    key,
    root_key,
    parameter,
    listener,
    timer,
    frame_callback,
    activity,
    animation,
    resize
};
enum class Then { nothing, reopen, reopen_and_close, destroy_instance };

// Makes one call into the open editor that ends in `daw.on_edit`.
void run_call(Daw& daw, From from) {
    // The window may be destroyed by the call; nothing here uses it afterwards.
    auto& window = *daw.window;
    switch (from) {
    case From::press:
        window.press();
        return;
    case From::key:
        view::script_events::dispatch_global_key('a', 0, true);
        return;
    case From::root_key:
        view::script_events::dispatch_key_for_root(*daw.bridge->view(), 'a', 0, true);
        return;
    case From::parameter:
        daw.instance->store.set_value(kMode, 1.0f);
        window.frame();
        return;
    case From::listener: {
        const auto token = daw.instance->store.add_listener(
            [&daw](state::ParamID id, float) {
                if (id == kMode)
                    daw.edited();
            },
            state::ListenerThread::Main);
        // Queued, so that the editor's own frame delivers it.
        daw.instance->store.set_value_rt(kMode, 0.5f);
        window.frame();
        return;
    }
    case From::timer:
        daw.instance->store.set_value(kMode, 0.3f);
        window.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        window.frame();
        return;
    case From::frame_callback:
        window.clock.subscribe([&daw](float) {
            daw.edited();
            return true;
        });
        window.frame();
        return;
    case From::activity:
        window.clock.subscribe_activity([&daw](float) { daw.edited(); });
        window.frame();
        return;
    case From::animation:
        CountedView::on_advance = [&daw] { daw.edited(); };
        window.frame();
        return;
    case From::resize: {
        daw.instance->processor.on_resized = [&daw] { daw.edited(); };
        const view::EditorCallScope call;
        window.set_size(300, 150);
        return;
    }
    }
}

} // namespace

TEST_CASE("an editor may be closed from inside any of its own calls",
          "[view_bridge][close-inside]") {
    const auto from =
        GENERATE(From::press, From::key, From::root_key, From::parameter, From::listener,
                 From::timer, From::frame_callback, From::activity, From::animation, From::resize);
    const auto then =
        GENERATE(Then::nothing, Then::reopen, Then::reopen_and_close, Then::destroy_instance);
    const bool member = GENERATE(false, true);
    CAPTURE(static_cast<int>(from), static_cast<int>(then), member);

    Daw daw;
    daw.bridge_is_a_member = member;
    daw.open();
    REQUIRE(g_views == 1);
    g_told = g_destroyed_told = 0;
    bool closed = false;
    int kept = 0;
    daw.on_edit = [&] {
        auto* processor = &daw.instance->processor;
        daw.close();
        closed = true;
        CHECK(processor->closed == 1);
        if (then == Then::reopen || then == Then::reopen_and_close)
            daw.open();
        if (then == Then::reopen_and_close)
            daw.close();
        // The plug-in is still there, so no view hears that it is gone.
        CHECK(g_told == 0);
        if (then == Then::destroy_instance)
            daw.instance.reset();
        CHECK(g_told == (then == Then::destroy_instance ? 1 : 0));
        kept = g_views;
    };
    run_call(daw, from);

    REQUIRE(closed);
    // Freed only when the call had returned, and then all of it.
    CHECK(kept == (then == Then::reopen || then == Then::reopen_and_close ? 2 : 1));
    CHECK(g_views == (then == Then::reopen ? 1 : 0));
    CHECK(g_told == (then == Then::destroy_instance ? 1 : 0));
    CHECK(g_destroyed_told == g_told);
    // The rest of the script's handler no longer reached the plug-in.
    CHECK(daw.edits == 1);
    // Nor did the rest of the frame run on an editor that is closed.
    if (from == From::frame_callback || from == From::activity || from == From::animation)
        CHECK_FALSE(g_frame_finished);
    if (daw.instance && from != From::listener && from != From::frame_callback &&
        from != From::activity && from != From::animation && from != From::resize)
        CHECK(daw.instance->store.get_value(kGain) == 1.0f);

    if (then == Then::reopen) {
        // The editor opened inside the callback works like any other.
        daw.edits = 0;
        daw.window->press();
        CHECK(daw.edits == 2);
        CHECK(daw.instance->store.get_value(kGain) == 0.25f);
    }
}

TEST_CASE("an editor may be closed by the script that it is loading",
          "[view_bridge][close-inside]") {
    const bool destroy_instance = GENERATE(false, true);
    CAPTURE(destroy_instance);
    Daw daw(kLoadingScript);
    daw.instance->processor.deferred = true;
    daw.open(); // its first frame shows the empty editor
    REQUIRE(daw.edits == 0);
    bool closed = false;
    daw.on_edit = [&] {
        daw.close();
        closed = true;
        if (destroy_instance)
            daw.instance.reset();
        CHECK(g_views == 1);
    };
    daw.window->frame();
    REQUIRE(closed);
    CHECK(g_views == 0);
    CHECK(daw.edits == 1);
}

TEST_CASE("the script of a reload may close the editor", "[view_bridge][close-inside]") {
    const bool in_place = GENERATE(false, true);
    const bool destroy_instance = GENERATE(false, true);
    const bool member = GENERATE(false, true);
    CAPTURE(in_place, destroy_instance, member);
    Daw daw;
    daw.bridge_is_a_member = member;
    daw.instance->processor.in_place = in_place;
    daw.open();
    bool closed = false;
    daw.on_edit = [&] {
        daw.close();
        closed = true;
        if (destroy_instance)
            daw.instance.reset();
    };
    daw.instance->processor.replace_script(kLoadingScript);
    daw.window->frame();
    REQUIRE(closed);
    CHECK(g_views == 0);
    CHECK(daw.edits == 1);
}

TEST_CASE("the end of a gesture may close an editor that is closing",
          "[view_bridge][close-inside]") {
    const bool attached = GENERATE(true, false);
    const bool inside_call = GENERATE(false, true);
    const auto then = GENERATE(Then::nothing, Then::destroy_instance);
    CAPTURE(attached, inside_call, static_cast<int>(then));
    Daw daw;
    if (attached) {
        daw.open();
    } else {
        // Opened, but the host never attached it.
        daw.bridge = std::make_unique<format::ViewBridge>(
            daw.instance->processor, daw.instance->store, daw.instance->alive.capture());
        REQUIRE(daw.bridge->open());
    }
    // The script's gesture ends when its session goes.
    daw.instance->store.acquire_gesture(kGain);
    daw.instance->store.defer_gesture_release(kGain);
    int ends = 0;
    daw.on_end = [&] {
        ++ends;
        daw.close();
        if (then == Then::destroy_instance)
            daw.instance.reset();
        CHECK(g_views == 1);
    };
    const auto* bridge = daw.bridge.get();
    const auto bridge_alive = bridge->alive_token();
    if (inside_call) {
        const view::EditorCallScope call;
        daw.close();
    } else {
        daw.close();
    }
    CHECK(ends == 1);
    CHECK(g_views == 0);
    CHECK_FALSE(bridge_alive->load());
}

TEST_CASE("a bridge that is closing may be closed and opened again",
          "[view_bridge][close-inside]") {
    Daw daw;
    daw.open();
    daw.instance->store.acquire_gesture(kGain);
    daw.instance->store.defer_gesture_release(kGain);
    bool reopened = false;
    daw.on_end = [&] {
        daw.bridge->close();
        reopened = daw.bridge->open();
    };
    view::PluginViewHost::close(std::move(daw.window));
    daw.bridge->close();
    CHECK(reopened);
    // The first close ended the first view only.
    CHECK(daw.bridge->view() != nullptr);
    CHECK(g_views == 1);
}

TEST_CASE("the views of a closed editor hear when their plug-in ends later in the call",
          "[view_bridge][close-inside]") {
    enum class End { here, other_thread, announced };
    const auto end = GENERATE(End::here, End::other_thread, End::announced);
    CAPTURE(static_cast<int>(end));
    Daw daw;
    daw.open();
    daw.bridge->attach_secondary_view(std::make_unique<CountedView>(), format::ViewRole::Inspector);
    g_told = g_destroyed_told = 0;
    {
        const view::EditorCallScope call;
        view::PluginViewHost::close(std::move(daw.window));
        daw.bridge->close();
        CHECK(g_told == 0);
        if (end == End::here)
            daw.instance->alive.retire();
        else if (end == End::other_thread)
            std::thread([&] { daw.instance->alive.retire(); }).join();
        else
            daw.bridge->notify_processor_destroyed();
        // Views are only ever told on their own thread.
        CHECK(g_told == (end == End::here ? 2 : 0));
        CHECK(g_views == 2);
    }
    CHECK(g_told == 2);
    CHECK(g_destroyed_told == 2);
    CHECK(g_views == 0);
}

TEST_CASE("the end of a bridge without a token is not the end of its plug-in",
          "[view_bridge][close-inside]") {
    // What the host does before it frees the bridge: c closes the editor, d
    // announces the end of the plug-in and destroys it.
    const std::string steps = GENERATE("", "c", "d", "cd", "dc");
    CAPTURE(steps);
    Daw daw;
    auto& plugin = *daw.instance;
    auto bridge = std::make_unique<format::ViewBridge>(plugin.processor, plugin.store); // as in AAX
    REQUIRE(bridge->open());
    bridge->notify_attached();
    bridge->attach_secondary_view(std::make_unique<CountedView>(), format::ViewRole::Inspector);
    g_told = g_destroyed_told = 0;
    const int told = steps.find('d') == std::string::npos ? 0 : 2;
    {
        const view::EditorCallScope call;
        for (const char step : steps) {
            if (step == 'c') {
                bridge->close();
            } else {
                bridge->notify_processor_destroyed();
                daw.instance.reset();
            }
        }
        bridge.reset();
        CHECK(g_told == told);
        CHECK(g_views == 2);
    }
    CHECK(g_told == told);
    CHECK(g_destroyed_told == told);
    CHECK(g_views == 0);
}

TEST_CASE("a released view keeps its window's clock when its bridge closes inside a call",
          "[view_bridge][close-inside]") {
    Daw daw;
    daw.open();
    const auto root = daw.bridge->release_view();
    REQUIRE(root != nullptr);
    g_told = 0;
    {
        const view::EditorCallScope call;
        daw.bridge->close();
    }
    // The view and its window go on; only the bridge is done with them.
    CHECK(root->frame_clock() == &daw.window->clock);
    CHECK(g_told == 0);
    CHECK(g_views == 1);
    daw.window->frame();
    CHECK(g_frame_finished);
    daw.close();
}

TEST_CASE("an editor closed outside its own calls is freed at once",
          "[view_bridge][close-inside]") {
    Daw daw;
    daw.open();
    daw.window->press();
    CHECK(daw.edits == 2);
    daw.close();
    CHECK(g_views == 0);
}
