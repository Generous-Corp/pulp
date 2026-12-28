// test_clap_contract_editor.cpp — the CLAP adapter opening a processor's
// editor through the editor-host contract, in a view-free build.
//
// Built without PULP_CLAP_GUI and linked against pulp-format-clap-core, the way
// a `pulp_add_plugin(... UI <package>)` plug-in is, so the only GUI extension
// the plug-in can offer is the contract one. The editor records every contract
// call, and a fake host records the param events, resize requests, dirty marks
// and timers the plug-in sends it.

#include <catch2/catch_test_macros.hpp>

#include <chrono>

#include "support/recording_contract_editor.hpp"

#include <pulp/format/clap_adapter.hpp>
#include <pulp/format/clap_editor_automation.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/detail/main_thread_timer.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/platform/main_thread.hpp>
#include <pulp/state/store.hpp>

#include <clap/clap.h>
#include <clap/ext/gui.h>
#include <clap/ext/params.h>
#include <clap/ext/state.h>
#include <clap/ext/posix-fd-support.h>
#include <clap/ext/thread-check.h>
#include <clap/ext/timer-support.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using pulp::test_support::contract_config;
using pulp::test_support::contract_log;
using pulp::test_support::EditorEnvironment;
using pulp::test_support::MainLoop;
using pulp::test_support::RecordingContractFactory;
using pulp::test_support::reset_contract_recording;
using pulp::test_support::ScopedManualSnapTimer;

namespace {

constexpr pulp::state::ParamID kGain = 1;
bool g_processor_has_factory = true;
bool g_flag_dirty_on_restore = false;
int g_restores = 0;
bool g_flag_dirty_on_teardown = false;
bool g_flag_dirty_in_process = false;
// Runs inside on_non_realtime_tick(), which state.load calls once rendering is
// allowed again.
std::function<void()> g_during_tick;

class ContractProcessor final : public pulp::format::Processor {
  public:
    pulp::format::PluginDescriptor descriptor() const override {
        pulp::format::PluginDescriptor d;
        d.name = "Contract CLAP";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.clap-contract-editor";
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
        if (g_flag_dirty_in_process)
            flag_state_dirty();
    }
    void on_non_realtime_tick() override {
        if (g_during_tick)
            g_during_tick();
    }
    pulp::format::EditorFactory* editor_factory() override {
        return has_factory_ ? &factory_ : nullptr;
    }
    ~ContractProcessor() override {
        if (g_flag_dirty_on_teardown)
            flag_state_dirty();
    }
    void release() override {
        if (g_flag_dirty_on_teardown)
            flag_state_dirty();
    }
    std::vector<std::uint8_t> serialize_plugin_state() const override {
        return {'s'};
    }
    bool deserialize_plugin_state(std::span<const std::uint8_t>) override {
        ++g_restores;
        if (g_flag_dirty_on_restore)
            flag_state_dirty();
        return true;
    }

  private:
    bool has_factory_ = g_processor_has_factory;
    RecordingContractFactory factory_;
};

std::unique_ptr<pulp::format::Processor> create_contract_processor() {
    return std::make_unique<ContractProcessor>();
}

} // namespace

#include <pulp/format/clap_entry.hpp>
PULP_CLAP_PLUGIN(create_contract_processor)

namespace {

// Holds one copy of each CLAP event it is given.
struct CapturedEvents {
    struct alignas(std::max_align_t) Bytes {
        std::array<std::byte, sizeof(clap_event_param_value_t)> data{};
    };
    std::vector<Bytes> events;
    clap_output_events_t api{};

    CapturedEvents() {
        api.ctx = this;
        api.try_push = [](const clap_output_events_t* out, const clap_event_header_t* event) {
            auto* self = static_cast<CapturedEvents*>(out->ctx);
            if (event->size > sizeof(Bytes::data))
                return false;
            self->events.emplace_back();
            std::memcpy(self->events.back().data.data(), event, event->size);
            return true;
        };
    }
    std::string stream() const {
        std::string s;
        for (const auto& e : events) {
            const auto* h = reinterpret_cast<const clap_event_header_t*>(e.data.data());
            if (h->type == CLAP_EVENT_PARAM_GESTURE_BEGIN)
                s += "B ";
            else if (h->type == CLAP_EVENT_PARAM_GESTURE_END)
                s += "E ";
            else if (h->type == CLAP_EVENT_PARAM_VALUE)
                s += "V ";
        }
        return s;
    }
};

// A CLAP host with params, gui, state and (optionally) timer-support.
struct FakeHost {
    clap_host_t host{};
    clap_host_params_t params{};
    clap_host_gui_t gui{};
    clap_host_state_t state{};
    clap_host_timer_support_t timers{};
    clap_host_posix_fd_support_t fds{};
    clap_host_thread_check_t thread_check{};
    bool offers_timers = false;
    // When set, the host offers clap.thread-check and reports this answer.
    std::optional<bool> on_main_thread;
    bool offers_fds = false;
    std::vector<int> live_fds;
    bool refuse_timers = false;
    bool accept_resize = true;
    bool inside_host_call = false;
    int requests_inside_host_call = 0;
    std::vector<std::string> resize_requests;
    int dirty_marks = 0;
    std::vector<clap_id> live_timers;
    clap_id next_timer = 7;
    std::uint32_t last_period = 0;

    FakeHost() {
        host.clap_version = CLAP_VERSION;
        host.host_data = this;
        host.name = "Pulp contract editor test host";
        host.vendor = "Pulp";
        host.url = "https://pulp.audio";
        host.version = "1";
        host.get_extension = [](const clap_host_t* h, const char* id) -> const void* {
            auto* self = static_cast<FakeHost*>(h->host_data);
            if (std::strcmp(id, CLAP_EXT_PARAMS) == 0)
                return &self->params;
            if (std::strcmp(id, CLAP_EXT_GUI) == 0)
                return &self->gui;
            if (std::strcmp(id, CLAP_EXT_STATE) == 0)
                return &self->state;
            if (std::strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0)
                return self->offers_timers ? &self->timers : nullptr;
            if (std::strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT) == 0)
                return self->offers_fds ? &self->fds : nullptr;
            if (std::strcmp(id, CLAP_EXT_THREAD_CHECK) == 0)
                return self->on_main_thread.has_value() ? &self->thread_check : nullptr;
            return nullptr;
        };
        thread_check.is_main_thread = [](const clap_host_t* h) {
            return *static_cast<FakeHost*>(h->host_data)->on_main_thread;
        };
        thread_check.is_audio_thread = [](const clap_host_t* h) {
            return !*static_cast<FakeHost*>(h->host_data)->on_main_thread;
        };
        host.request_restart = [](const clap_host_t*) {};
        host.request_process = [](const clap_host_t*) {};
        host.request_callback = [](const clap_host_t*) {};
        params.rescan = [](const clap_host_t*, clap_param_rescan_flags) {};
        params.clear = [](const clap_host_t*, clap_id, clap_param_clear_flags) {};
        params.request_flush = [](const clap_host_t*) {};
        gui.resize_hints_changed = [](const clap_host_t*) {};
        gui.request_resize = [](const clap_host_t* h, uint32_t w, uint32_t hh) {
            auto* self = static_cast<FakeHost*>(h->host_data);
            self->resize_requests.push_back(std::to_string(w) + "x" + std::to_string(hh));
            if (self->inside_host_call)
                ++self->requests_inside_host_call;
            return self->accept_resize;
        };
        gui.request_show = [](const clap_host_t*) { return false; };
        gui.request_hide = [](const clap_host_t*) { return false; };
        gui.closed = [](const clap_host_t*, bool) {};
        state.mark_dirty = [](const clap_host_t* h) {
            ++static_cast<FakeHost*>(h->host_data)->dirty_marks;
        };
        timers.register_timer = [](const clap_host_t* h, uint32_t period_ms, clap_id* id) {
            auto* self = static_cast<FakeHost*>(h->host_data);
            self->last_period = period_ms;
            if (self->refuse_timers)
                return false;
            *id = self->next_timer++;
            self->live_timers.push_back(*id);
            return true;
        };
        fds.register_fd = [](const clap_host_t* h, int fd, clap_posix_fd_flags_t) {
            static_cast<FakeHost*>(h->host_data)->live_fds.push_back(fd);
            return true;
        };
        fds.modify_fd = [](const clap_host_t*, int, clap_posix_fd_flags_t) { return true; };
        fds.unregister_fd = [](const clap_host_t* h, int fd) {
            auto& live = static_cast<FakeHost*>(h->host_data)->live_fds;
            for (auto it = live.begin(); it != live.end(); ++it)
                if (*it == fd) {
                    live.erase(it);
                    return true;
                }
            return false;
        };
        timers.unregister_timer = [](const clap_host_t* h, clap_id id) {
            auto* self = static_cast<FakeHost*>(h->host_data);
            for (auto it = self->live_timers.begin(); it != self->live_timers.end(); ++it) {
                if (*it == id) {
                    self->live_timers.erase(it);
                    return true;
                }
            }
            return false;
        };
    }
};

struct OpenPlugin {
    const clap_plugin_t* plugin = nullptr;
    const clap_plugin_gui_t* gui = nullptr;
    const clap_plugin_params_t* params = nullptr;

    explicit OpenPlugin(FakeHost& host) {
        REQUIRE(clap_entry.init("test"));
        auto* factory = static_cast<const clap_plugin_factory_t*>(
            clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
        auto* desc = factory->get_plugin_descriptor(factory, 0);
        plugin = factory->create_plugin(factory, &host.host, desc->id);
        REQUIRE(plugin != nullptr);
        REQUIRE(plugin->init(plugin));
        gui = static_cast<const clap_plugin_gui_t*>(plugin->get_extension(plugin, CLAP_EXT_GUI));
        params = static_cast<const clap_plugin_params_t*>(
            plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    }
    ~OpenPlugin() {
        if (plugin != nullptr)
            plugin->destroy(plugin);
    }
    void destroy() {
        plugin->destroy(plugin);
        plugin = nullptr;
    }
    pulp::state::StateStore& store() const {
        return static_cast<pulp::format::clap_adapter::PulpClapPlugin*>(plugin->plugin_data)->store;
    }
};

int g_fake_view = 0;
clap_window_t fake_window() {
    clap_window_t window{};
#if defined(__APPLE__)
    window.api = CLAP_WINDOW_API_COCOA;
    window.cocoa = &g_fake_view;
#elif defined(_WIN32)
    window.api = CLAP_WINDOW_API_WIN32;
    window.win32 = &g_fake_view;
#else
    window.api = CLAP_WINDOW_API_X11;
    window.x11 = 42;
#endif
    return window;
}

const char* platform_api() {
#if defined(__APPLE__)
    return CLAP_WINDOW_API_COCOA;
#elif defined(_WIN32)
    return CLAP_WINDOW_API_WIN32;
#else
    return CLAP_WINDOW_API_X11;
#endif
}

} // namespace

TEST_CASE("CLAP marks its state dirty with the editor closed", "[clap][state-dirty]") {
    reset_contract_recording();
    g_processor_has_factory = false;
    MainLoop loop;
    static int callbacks = 0;
    callbacks = 0;
    FakeHost host;
    host.host.request_callback = [](const clap_host_t*) { ++callbacks; };
    OpenPlugin p(host);
    auto& processor =
        *static_cast<pulp::format::clap_adapter::PulpClapPlugin*>(p.plugin->plugin_data)->processor;
    CHECK(host.dirty_marks == 0);

    // Raised off the main thread, with the plug-in not processing: the poll
    // asks for the callback, and the callback marks the project once.
    std::thread([&] {
        processor.flag_state_dirty();
        processor.flag_state_dirty();
    }).join();
    REQUIRE(loop.run_until([] { return callbacks > 0; }));
    CHECK(host.dirty_marks == 0); // only on_main_thread talks to the host
    p.plugin->on_main_thread(p.plugin);
    p.plugin->on_main_thread(p.plugin);
    CHECK(host.dirty_marks == 1);

    // Teardown with a change waiting and more raised from release() and the
    // destructor: nothing is asked of the host.
    processor.flag_state_dirty();
    g_flag_dirty_on_teardown = true;
    const int before = callbacks;
    p.destroy();
    g_flag_dirty_on_teardown = false;
    loop.run_for(0.3);
    CHECK(callbacks == before);
    CHECK(host.dirty_marks == 1);
}

namespace {

// One block, as a CLAP host's audio thread runs it.
void render_block(const clap_plugin_t* plugin) {
    std::array<float, 64> silence{};
    std::array<float, 64> left{};
    std::array<float, 64> right{};
    float* in[2] = {silence.data(), silence.data()};
    float* out[2] = {left.data(), right.data()};
    clap_audio_buffer_t input{};
    input.data32 = in;
    input.channel_count = 2;
    clap_audio_buffer_t output{};
    output.data32 = out;
    output.channel_count = 2;
    clap_process_t block{};
    block.frames_count = 64;
    block.audio_inputs = &input;
    block.audio_inputs_count = 1;
    block.audio_outputs = &output;
    block.audio_outputs_count = 1;
    plugin->process(plugin, &block);
}

struct Rendering {
    const clap_plugin_t* plugin;
    explicit Rendering(const clap_plugin_t* p) : plugin(p) {
        REQUIRE(plugin->activate(plugin, 48000.0, 1, 64));
        REQUIRE(plugin->start_processing(plugin));
    }
    ~Rendering() {
        g_flag_dirty_in_process = false;
        g_during_tick = nullptr;
        plugin->stop_processing(plugin);
        plugin->deactivate(plugin);
    }
};

} // namespace

TEST_CASE("CLAP asks for its dirty callback from process() when nothing polls",
          "[clap][state-dirty]") {
    reset_contract_recording();
    g_processor_has_factory = false;
    static int callbacks = 0;
    FakeHost host;
    host.host.request_callback = [](const clap_host_t*) { ++callbacks; };
    OpenPlugin p(host);
    Rendering rendering(p.plugin);

    // No main loop runs in this case, so the poll cannot deliver anything, as
    // on a platform without a main-thread dispatcher backend.
    callbacks = 0;
    render_block(p.plugin);
    REQUIRE(callbacks == 0);
    g_flag_dirty_in_process = true;
    render_block(p.plugin);
    g_flag_dirty_in_process = false;
    CHECK(callbacks == 1);
    CHECK(host.dirty_marks == 0); // never from process()
    p.plugin->on_main_thread(p.plugin);
    p.plugin->on_main_thread(p.plugin);
    CHECK(host.dirty_marks == 1);
    render_block(p.plugin);
    CHECK(callbacks == 1);
}

TEST_CASE("CLAP state loads leave the dirty flag alone", "[clap][state-dirty]") {
    reset_contract_recording();
    g_processor_has_factory = false;
    FakeHost host;
    OpenPlugin p(host);
    auto& processor =
        *static_cast<pulp::format::clap_adapter::PulpClapPlugin*>(p.plugin->plugin_data)->processor;
    const auto* state =
        static_cast<const clap_plugin_state_t*>(p.plugin->get_extension(p.plugin, CLAP_EXT_STATE));
    REQUIRE(state != nullptr);

    std::vector<std::uint8_t> bytes;
    clap_ostream_t out{&bytes, [](const clap_ostream_t* s, const void* data, uint64_t n) {
                           auto* to = static_cast<std::vector<std::uint8_t>*>(s->ctx);
                           const auto* from = static_cast<const std::uint8_t*>(data);
                           to->insert(to->end(), from, from + n);
                           return static_cast<int64_t>(n);
                       }};
    REQUIRE(state->save(p.plugin, &out));
    struct Reader {
        const std::vector<std::uint8_t>* bytes;
        std::size_t at = 0;
    } reader{&bytes};
    clap_istream_t in{&reader, [](const clap_istream_t* s, void* data, uint64_t n) {
                          auto* from = static_cast<Reader*>(s->ctx);
                          const auto count =
                              std::min<std::size_t>(n, from->bytes->size() - from->at);
                          std::memcpy(data, from->bytes->data() + from->at, count);
                          from->at += count;
                          return static_cast<int64_t>(count);
                      }};
    REQUIRE(state->load(p.plugin, &in));
    REQUIRE(g_restores == 1);
    p.plugin->on_main_thread(p.plugin);
    CHECK(host.dirty_marks == 0);

    // An edit still waiting when a load begins is reported after it.
    processor.flag_state_dirty();
    reader = {&bytes};
    REQUIRE(state->load(p.plugin, &in));
    p.plugin->on_main_thread(p.plugin);
    p.plugin->on_main_thread(p.plugin);
    CHECK(host.dirty_marks == 1);
    // So is a flag the processor raises for the load itself.
    g_flag_dirty_on_restore = true;
    reader = {&bytes};
    REQUIRE(state->load(p.plugin, &in));
    g_flag_dirty_on_restore = false;
    p.plugin->on_main_thread(p.plugin);
    CHECK(host.dirty_marks == 2);
    host.dirty_marks = 0;

    // A refused load keeps an edit that had not been reported yet.
    processor.flag_state_dirty();
    bytes.assign(8, 0xFF);
    reader = {&bytes};
    REQUIRE_FALSE(state->load(p.plugin, &in));
    p.plugin->on_main_thread(p.plugin);
    CHECK(host.dirty_marks == 1);

    // So is an edit made by rendering while a load finishes, whether the load is
    // taken or refused.
    Rendering rendering(p.plugin);
    p.plugin->on_main_thread(p.plugin);
    host.dirty_marks = 0;
    g_flag_dirty_in_process = true;
    g_during_tick = [&] { std::thread([&] { render_block(p.plugin); }).join(); };
    reader = {&bytes};
    REQUIRE_FALSE(state->load(p.plugin, &in));
    g_during_tick = nullptr;
    p.plugin->on_main_thread(p.plugin);
    CHECK(host.dirty_marks == 1);
    bytes.clear();
    REQUIRE(state->save(p.plugin, &out));
    g_during_tick = [&] { std::thread([&] { render_block(p.plugin); }).join(); };
    reader = {&bytes};
    REQUIRE(state->load(p.plugin, &in));
    g_during_tick = nullptr;
    p.plugin->on_main_thread(p.plugin);
    CHECK(host.dirty_marks == 2);
}

TEST_CASE("CLAP opens, sizes and closes a contract editor, twice",
          "[clap][editor-host][clap-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    OpenPlugin p(host);
    REQUIRE(p.gui != nullptr);

    REQUIRE(p.gui->is_api_supported(p.plugin, platform_api(), false));
    REQUIRE_FALSE(p.gui->is_api_supported(p.plugin, platform_api(), true));
    REQUIRE_FALSE(p.gui->is_api_supported(p.plugin, "not-a-window-api", false));
    const char* api = nullptr;
    bool floating = true;
    REQUIRE(p.gui->get_preferred_api(p.plugin, &api, &floating));
    REQUIRE(std::strcmp(api, platform_api()) == 0);
    REQUIRE_FALSE(floating);

    REQUIRE_FALSE(p.gui->create(p.plugin, platform_api(), true));
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    REQUIRE_FALSE(p.gui->create(p.plugin, platform_api(), false)); // already open

    uint32_t w = 0, h = 0;
    REQUIRE(p.gui->get_size(p.plugin, &w, &h));
    REQUIRE(w == 400);
    REQUIRE(h == 300);
    // An in-process host reaches the open editor through its session.
    auto* session = pulp::format::clap_adapter::contract_gui_session(p.plugin);
    REQUIRE(session != nullptr);
    REQUIRE(session->editor() != nullptr);

    const auto window = fake_window();
    REQUIRE(p.gui->set_parent(p.plugin, &window));
#if defined(__APPLE__)
    REQUIRE(contract_log().saw("attach:cocoa_view"));
    REQUIRE(contract_log().parent_handle == &g_fake_view);
#endif
    REQUIRE(p.gui->show(p.plugin));
    REQUIRE(contract_log().saw("visible:on"));

    // Size negotiation: 4:3, clamped to the editor's bounds.
    REQUIRE(p.gui->can_resize(p.plugin));
    clap_gui_resize_hints_t hints{};
    REQUIRE(p.gui->get_resize_hints(p.plugin, &hints));
    REQUIRE(hints.can_resize_horizontally);
    REQUIRE(hints.can_resize_vertically);
    REQUIRE(hints.preserve_aspect_ratio);
    REQUIRE(hints.aspect_ratio_width == 400);
    REQUIRE(hints.aspect_ratio_height == 300);
    w = 1000;
    h = 1000;
    REQUIRE(p.gui->adjust_size(p.plugin, &w, &h));
    REQUIRE(w == 800);
    REQUIRE(h == 600);
    REQUIRE(p.gui->set_size(p.plugin, 640, 480));
    REQUIRE(contract_log().saw("set_size:640x480"));
    // An undersized host size is brought up to the editor's minimum.
    REQUIRE(p.gui->set_size(p.plugin, 100, 100));
    REQUIRE(contract_log().saw("set_size:200x150"));
    REQUIRE(p.gui->get_size(p.plugin, &w, &h));
    REQUIRE(w == 200);
    REQUIRE(h == 150);

    // The host's scale reaches the editor's size and survives a resize.
    REQUIRE(p.gui->set_scale(p.plugin, 2.0));
    REQUIRE(contract_log().last_scale == 2.0);
    REQUIRE(p.gui->set_size(p.plugin, 720, 540));
    REQUIRE(contract_log().last_scale == 2.0);
    REQUIRE_FALSE(p.gui->set_scale(p.plugin, 0.0));

    // A drag through the contract's port reaches the host as CLAP param
    // events, and closing the editor mid-drag still ends the gesture.
    auto& port = contract_log().context->params();
    port.begin(kGain);
    port.set(kGain, 0.75f);
    REQUIRE(p.gui->hide(p.plugin));
    REQUIRE(contract_log().saw("visible:off"));
    p.gui->destroy(p.plugin);
    REQUIRE(contract_log().saw("detach"));
    REQUIRE_FALSE(contract_log().saw("invalidate"));
    REQUIRE(contract_log().live == 0);
    REQUIRE(p.store().open_gesture_count() == 0);
    CapturedEvents out;
    p.params->flush(p.plugin, nullptr, &out.api);
    REQUIRE(out.stream() == "B V E ");

    // Reopen: a fresh editor reads the value the first one set.
    contract_log().calls.clear();
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    REQUIRE(contract_log().context->params().get(kGain) == 0.75f);
    p.gui->destroy(p.plugin);
    REQUIRE(contract_log().live == 0);
    REQUIRE(p.store().open_gesture_count() == 0);

    // Calls with no editor open are refused.
    REQUIRE(pulp::format::clap_adapter::contract_gui_session(p.plugin) == nullptr);
    REQUIRE_FALSE(p.gui->get_size(p.plugin, &w, &h));
    REQUIRE_FALSE(p.gui->set_parent(p.plugin, &window));
    REQUIRE_FALSE(p.gui->show(p.plugin));
}

TEST_CASE("a CLAP contract editor reaches its host through the context",
          "[clap][editor-host][clap-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    OpenPlugin p(host);
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    auto& context = *contract_log().context;

    REQUIRE(context.request_resize({500, 375, 1.0}));
    REQUIRE(host.resize_requests == std::vector<std::string>{"500x375"});
    host.accept_resize = false;
    REQUIRE_FALSE(context.request_resize({600, 450, 1.0}));

    pulp::format::HostActionRequest dirty;
    dirty.action = pulp::format::HostAction::mark_state_dirty;
    REQUIRE(context.host_action(dirty));
    REQUIRE(host.dirty_marks == 1);
    pulp::format::HostActionRequest close;
    close.action = pulp::format::HostAction::close_editor;
    REQUIRE_FALSE(context.host_action(close));
    REQUIRE(context.host_kind() == pulp::format::EditorHostKind::plugin);

    p.gui->destroy(p.plugin);
}

TEST_CASE("a CLAP contract editor ticks from the host's timer while attached",
          "[clap][editor-host][clap-contract][idle]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    host.offers_timers = true;
    OpenPlugin p(host);
    auto* timer = static_cast<const clap_plugin_timer_support_t*>(
        p.plugin->get_extension(p.plugin, CLAP_EXT_TIMER_SUPPORT));
    REQUIRE(timer != nullptr);

    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    REQUIRE(host.live_timers.empty());
    const auto window = fake_window();
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    REQUIRE(host.live_timers.size() == 1);
    REQUIRE(host.last_period == pulp::format::ContractEditorSession::kIdleIntervalMs);
    const clap_id id = host.live_timers.front();

    timer->on_timer(p.plugin, id);
    timer->on_timer(p.plugin, id);
    timer->on_timer(p.plugin, id + 100); // someone else's timer
    REQUIRE(contract_log().idles == 2);

    p.gui->destroy(p.plugin);
    REQUIRE(host.live_timers.empty());
    timer->on_timer(p.plugin, id);
    REQUIRE(contract_log().idles == 2);
}

TEST_CASE("a CLAP contract editor without host timers ticks only while attached",
          "[clap][editor-host][clap-contract][idle]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    OpenPlugin p(host);
    MainLoop loop;

    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    loop.run_for(0.1);
    REQUIRE(contract_log().idles == 0);

    const auto window = fake_window();
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    REQUIRE(loop.run_until([] { return contract_log().idles >= 3; }));

    p.gui->destroy(p.plugin);
    const int at_destroy = contract_log().idles;
    loop.run_for(0.1);
    REQUIRE(contract_log().idles == at_destroy);
}

TEST_CASE("a CLAP contract editor ticks itself when the host refuses its timer",
          "[clap][editor-host][clap-contract][idle]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    host.offers_timers = true;
    host.refuse_timers = true;
    OpenPlugin p(host);
    MainLoop loop;

    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    const auto window = fake_window();
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    REQUIRE(host.live_timers.empty());
    REQUIRE(loop.run_until([] { return contract_log().idles >= 2; }));

    p.gui->destroy(p.plugin);
    const int at_destroy = contract_log().idles;
    loop.run_for(0.1);
    REQUIRE(contract_log().idles == at_destroy);
}

TEST_CASE("destroying a CLAP plug-in with its contract editor open invalidates it first",
          "[clap][editor-host][clap-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    host.offers_timers = true;
    OpenPlugin p(host);
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    const auto window = fake_window();
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    contract_log().context->params().begin(kGain);
    REQUIRE(host.live_timers.size() == 1);
    contract_config().write_on_close = kGain;

    // The host never called gui destroy(): the editor is invalidated (its
    // window is going away) and destroyed before the processor, and the timer
    // is given back.
    p.destroy();
    REQUIRE(contract_log().saw("invalidate"));
    REQUIRE_FALSE(contract_log().saw("detach"));
    REQUIRE(contract_log().live == 0);
    REQUIRE(host.live_timers.empty());
    // The processor and its parameters were still there while it closed.
    REQUIRE(contract_log().closed_after_owner == 0);
    REQUIRE(contract_log().value_written_on_close == 0.0f);
}

TEST_CASE("a CLAP contract editor refuses what it cannot do",
          "[clap][editor-host][clap-contract]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    OpenPlugin p(host);

    contract_config().factory_builds_editor = false;
    REQUIRE_FALSE(p.gui->create(p.plugin, platform_api(), false));
    contract_config() = {};
    contract_config().factory_supports_editor = false;
    REQUIRE_FALSE(p.gui->create(p.plugin, platform_api(), false));
    contract_config() = {};

    contract_config().fixed_size = true;
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    REQUIRE_FALSE(p.gui->can_resize(p.plugin));
    clap_gui_resize_hints_t hints{};
    REQUIRE(p.gui->get_resize_hints(p.plugin, &hints));
    REQUIRE_FALSE(hints.can_resize_horizontally);
    REQUIRE_FALSE(hints.preserve_aspect_ratio);
    REQUIRE_FALSE(p.gui->set_transient(p.plugin, nullptr));
    p.gui->suggest_title(p.plugin, "ignored");

    clap_window_t wrong{};
    wrong.api = "not-a-window-api";
    REQUIRE_FALSE(p.gui->set_parent(p.plugin, &wrong));
    REQUIRE_FALSE(p.gui->set_parent(p.plugin, nullptr));
    contract_config().attach_succeeds = false;
    const auto window = fake_window();
    REQUIRE_FALSE(p.gui->set_parent(p.plugin, &window));
    contract_config().attach_succeeds = true;
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    REQUIRE_FALSE(p.gui->set_parent(p.plugin, &window)); // already attached
    p.gui->destroy(p.plugin);
}

TEST_CASE("CLAP offers the contract GUI only to a processor with an editor factory",
          "[clap][editor-host][clap-contract]") {
    reset_contract_recording();
    FakeHost host;
    {
        EditorEnvironment env;
        g_processor_has_factory = false;
        OpenPlugin p(host);
        // This build has no create_view() GUI, so there is none at all.
        REQUIRE(p.gui == nullptr);
        REQUIRE(p.plugin->get_extension(p.plugin, CLAP_EXT_TIMER_SUPPORT) == nullptr);
    }
    {
        g_processor_has_factory = true;
        EditorEnvironment env;
        pulp::test_support::ScopedEnvUnset clear_ci("CI");
#if defined(_WIN32)
        _putenv_s("CI", "1");
#else
        ::setenv("CI", "1", 1);
#endif
        OpenPlugin p(host);
        // Editors are refused in CI, as the create_view() GUI is.
        REQUIRE(p.gui == nullptr);
    }
#if PULP_TEST_EDITOR_NEEDS_DISPLAY
    {
        g_processor_has_factory = true;
        EditorEnvironment env;
        pulp::test_support::ScopedEnvUnset no_display("DISPLAY");
        OpenPlugin p(host);
        // No display server to open a window on.
        REQUIRE(p.gui == nullptr);
    }
#endif
    {
        // The control: the same plug-in with editors allowed offers the GUI.
        g_processor_has_factory = true;
        EditorEnvironment env;
        OpenPlugin p(host);
        REQUIRE(p.gui != nullptr);
    }
    g_processor_has_factory = true;
}

TEST_CASE("a CLAP contract editor applies its declared aspect and bounds",
          "[clap][editor-host][clap-contract][resize-hints]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    contract_config() = {};
    contract_config().identity_adjust = true; // the session alone enforces the hints
    FakeHost host;
    OpenPlugin p(host);
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));

    REQUIRE(p.gui->can_resize(p.plugin));
    clap_gui_resize_hints_t hints{};
    REQUIRE(p.gui->get_resize_hints(p.plugin, &hints));
    REQUIRE(hints.preserve_aspect_ratio);

    uint32_t w = 1000, h = 1000;
    REQUIRE(p.gui->adjust_size(p.plugin, &w, &h));
    REQUIRE(w == 800);
    REQUIRE(h == 600);
    w = 640;
    h = 300;
    REQUIRE(p.gui->adjust_size(p.plugin, &w, &h));
    REQUIRE(w == 400);
    REQUIRE(h == 300);
    w = 100;
    h = 100;
    REQUIRE(p.gui->adjust_size(p.plugin, &w, &h));
    REQUIRE(w == 200);
    REQUIRE(h == 150);
    p.gui->destroy(p.plugin);

    SECTION("without an aspect, each axis is clamped on its own") {
        contract_config().free_aspect = true;
        REQUIRE(p.gui->create(p.plugin, platform_api(), false));
        REQUIRE(p.gui->get_resize_hints(p.plugin, &hints));
        REQUIRE_FALSE(hints.preserve_aspect_ratio);
        w = 1000;
        h = 100;
        REQUIRE(p.gui->adjust_size(p.plugin, &w, &h));
        REQUIRE(w == 800);
        REQUIRE(h == 150);
        p.gui->destroy(p.plugin);
    }
    SECTION("an editor with default hints is fixed-size") {
        contract_config().default_hints = true;
        REQUIRE(p.gui->create(p.plugin, platform_api(), false));
        REQUIRE_FALSE(p.gui->can_resize(p.plugin));
        REQUIRE(p.gui->get_resize_hints(p.plugin, &hints));
        REQUIRE_FALSE(hints.can_resize_horizontally);
        REQUIRE_FALSE(hints.can_resize_vertically);
        w = 900;
        h = 900;
        REQUIRE(p.gui->adjust_size(p.plugin, &w, &h));
        REQUIRE(w == 400);
        REQUIRE(h == 300);
        p.gui->destroy(p.plugin);
    }
    contract_config() = {};
}

TEST_CASE("a CLAP host that calls set_size without adjust_size gets the snapped size asked back "
          "once its sizes settle",
          "[clap][editor-host][clap-contract][resize-hints]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    contract_config() = {};
    contract_config().identity_adjust = true; // the session alone enforces the hints
    ScopedManualSnapTimer settle;
    FakeHost host;
    OpenPlugin p(host);
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    const auto window = fake_window();
    REQUIRE(p.gui->set_parent(p.plugin, &window));

    // Off the 4:3 aspect: the editor takes the 4:3 box inside it at once, and
    // nothing is asked of the host from inside its own call.
    host.inside_host_call = true;
    REQUIRE(p.gui->set_size(p.plugin, 900, 500));
    host.inside_host_call = false;
    REQUIRE(host.resize_requests.empty());
    REQUIRE(contract_log().saw("set_size:667x500"));
    REQUIRE(settle.armed());
    REQUIRE(settle.delay_ms() == pulp::format::ContractEditorSession::kSnapSettleMs);

    // A drag of 30 more sizes asks for nothing while it keeps coming.
    for (int i = 0; i < 30; ++i) {
        host.inside_host_call = true;
        REQUIRE(p.gui->set_size(p.plugin, 900 + i, 500));
        host.inside_host_call = false;
    }
    REQUIRE(settle.starts() == 31);
    REQUIRE(host.resize_requests.empty());

    // The sizes stop: the last snapped size is asked back once, from the
    // settle timer.
    settle.fire();
    REQUIRE(host.resize_requests == std::vector<std::string>{"667x500"});
    REQUIRE(host.requests_inside_host_call == 0);
    settle.fire();
    REQUIRE(host.resize_requests.size() == 1);

    // A host that refuses the request leaves the editor on its aspect.
    host.accept_resize = false;
    host.resize_requests.clear();
    REQUIRE(p.gui->set_size(p.plugin, 700, 300));
    REQUIRE(contract_log().saw("set_size:400x300"));
    settle.fire();
    REQUIRE(host.resize_requests == std::vector<std::string>{"400x300"});
    host.accept_resize = true;

    // One pixel off the aspect is not asked back, but the editor still gets
    // the constrained size, never one outside its limits; on the aspect asks
    // for nothing.
    host.resize_requests.clear();
    REQUIRE(p.gui->set_size(p.plugin, 640, 481));
    REQUIRE(contract_log().saw("set_size:640x480"));
    REQUIRE_FALSE(settle.armed());
    REQUIRE(p.gui->set_size(p.plugin, 199, 150));
    REQUIRE(contract_log().saw("set_size:200x150"));
    REQUIRE_FALSE(contract_log().saw("set_size:199x150"));
    REQUIRE(p.gui->set_size(p.plugin, 801, 601));
    REQUIRE(contract_log().saw("set_size:800x600"));
    REQUIRE_FALSE(contract_log().saw("set_size:801x601"));
    REQUIRE_FALSE(settle.armed());
    REQUIRE(p.gui->set_size(p.plugin, 640, 480));
    settle.fire();
    REQUIRE(host.resize_requests.empty());
    p.gui->destroy(p.plugin);

    // Control: a fixed-size editor takes no host size and is told nothing; the
    // host is asked for the editor's own size.
    contract_config().default_hints = true;
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    const auto calls_before = contract_log().calls.size();
    REQUIRE(p.gui->set_size(p.plugin, 700, 300));
    REQUIRE(contract_log().calls.size() == calls_before);
    REQUIRE(host.resize_requests.empty());
    settle.fire();
    REQUIRE(host.resize_requests == std::vector<std::string>{"400x300"});
    p.gui->destroy(p.plugin);
    contract_config() = {};
}

TEST_CASE("a CLAP host's off-aspect size is asked back on the real main loop",
          "[clap][editor-host][clap-contract][resize-hints][wallclock]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    contract_config() = {};
    contract_config().identity_adjust = true;
    FakeHost host;
    OpenPlugin p(host);
    MainLoop loop;
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    const auto window = fake_window();
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    host.inside_host_call = true;
    REQUIRE(p.gui->set_size(p.plugin, 900, 500));
    host.inside_host_call = false;
    // Only the positive half is timed: the request arrives, from the main loop.
    REQUIRE(loop.run_until([&] { return !host.resize_requests.empty(); }));
    REQUIRE(host.resize_requests.front() == "667x500");
    REQUIRE(host.requests_inside_host_call == 0);
    p.gui->destroy(p.plugin);
    contract_config() = {};
}

TEST_CASE("CLAP acknowledges editor-origin resizing with fixed user sizing",
          "[clap][editor-host][resize-ack]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    contract_config().default_hints = true;
    ScopedManualSnapTimer settle;
    FakeHost host;
    OpenPlugin p(host);
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    const auto window = fake_window();
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    auto* session = pulp::format::clap_adapter::contract_gui_session(p.plugin);
    REQUIRE(contract_log().context->request_resize({600, 450, 1.0}));
    REQUIRE(session->size().width == 400); // acceptance is not acknowledgment
    // A refused replacement cannot erase an earlier accepted request.
    host.accept_resize = false;
    REQUIRE_FALSE(contract_log().context->request_resize({700, 525, 1.0}));
    host.accept_resize = true;
    REQUIRE(p.gui->set_size(p.plugin, 600, 450));
    REQUIRE(session->size().width == 600);
    REQUIRE(session->size().height == 450);
    REQUIRE(contract_log().saw("set_size:600x450"));
    REQUIRE_FALSE(settle.armed());
    // Consumed once: an unsolicited resize remains fixed, even at an old size.
    REQUIRE(p.gui->set_size(p.plugin, 400, 300));
    REQUIRE(session->size().width == 600);
    settle.fire();
    REQUIRE(host.resize_requests.back() == "600x450");
    host.accept_resize = false;
    REQUIRE_FALSE(contract_log().context->request_resize({700, 525, 1.0}));
    REQUIRE(p.gui->set_size(p.plugin, 700, 525));
    REQUIRE(session->size().width == 600);
    p.gui->destroy(p.plugin);
}

TEST_CASE("an editor request cancels an older CLAP correction before acknowledgment",
          "[clap][editor-host][resize-ack]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    contract_config().identity_adjust = true;
    ScopedManualSnapTimer settle;
    FakeHost host;
    OpenPlugin p(host);
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    const auto window = fake_window();
    REQUIRE(p.gui->set_parent(p.plugin, &window));
    REQUIRE(p.gui->set_size(p.plugin, 900, 500));
    REQUIRE(settle.armed());
    REQUIRE(contract_log().context->request_resize({640, 480, 1.0}));
    REQUIRE_FALSE(settle.armed());
    settle.fire();
    REQUIRE(host.resize_requests == std::vector<std::string>{"640x480"});
    REQUIRE(p.gui->set_size(p.plugin, 640, 480));
    p.gui->destroy(p.plugin);
}

#if !defined(__APPLE__)

TEST_CASE("a CLAP contract editor's posts and timers run through the host's timers and fds",
          "[clap][editor-host][clap-contract][host-run-loop]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    host.offers_timers = true;
    host.offers_fds = true;
    OpenPlugin p(host);
    auto* timer = static_cast<const clap_plugin_timer_support_t*>(
        p.plugin->get_extension(p.plugin, CLAP_EXT_TIMER_SUPPORT));
    auto* fd_ext = static_cast<const clap_plugin_posix_fd_support_t*>(
        p.plugin->get_extension(p.plugin, CLAP_EXT_POSIX_FD_SUPPORT));
    REQUIRE(timer != nullptr);
    REQUIRE(fd_ext != nullptr);
    REQUIRE_FALSE(pulp::platform::main_thread_supported());

    // Opening the GUI lends the host's loop; its wake descriptor is watched.
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    REQUIRE(pulp::platform::main_thread_supported());
    REQUIRE(host.live_fds.size() == 1);
    const int wake_fd = host.live_fds.front();

    // A post from another thread waits for the host to report the descriptor.
    std::thread::id ran_on;
    std::function<void()> task = [&] { ran_on = std::this_thread::get_id(); };
    bool posted = false;
    std::thread worker([&] { posted = pulp::format::detail::post_to_main_thread(task); });
    worker.join();
    REQUIRE(posted);
    REQUIRE(ran_on == std::thread::id{});
    fd_ext->on_fd(p.plugin, wake_fd + 1000, CLAP_POSIX_FD_READ); // someone else's descriptor
    REQUIRE(ran_on == std::thread::id{});
    fd_ext->on_fd(p.plugin, wake_fd, CLAP_POSIX_FD_READ);
    REQUIRE(ran_on == std::this_thread::get_id());

    // A platform timer an editor makes is one of the host's timers.
    pulp::platform::MainThreadScope scope;
    int fires = 0;
    pulp::platform::MainThreadTimer ticker(scope, [&] { ++fires; });
    ticker.fire_every(std::chrono::milliseconds(20));
    REQUIRE(host.live_timers.size() == 1);
    REQUIRE(host.last_period == 20);
    const clap_id id = host.live_timers.front();
    timer->on_timer(p.plugin, id);
    timer->on_timer(p.plugin, id);
    REQUIRE(fires == 2);

    // Closing the GUI withdraws the loop and every registration under it.
    p.gui->destroy(p.plugin);
    REQUIRE(host.live_fds.empty());
    REQUIRE(host.live_timers.empty());
    REQUIRE_FALSE(pulp::platform::main_thread_supported());
    REQUIRE_FALSE(ticker.pending());
    std::function<void()> late = [] {};
    REQUIRE_FALSE(pulp::format::detail::post_to_main_thread(late));
}

TEST_CASE("a CLAP host without descriptor watches still runs an editor's own timers",
          "[clap][editor-host][clap-contract][host-run-loop]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    host.offers_timers = true;
    OpenPlugin p(host);
    auto* timer = static_cast<const clap_plugin_timer_support_t*>(
        p.plugin->get_extension(p.plugin, CLAP_EXT_TIMER_SUPPORT));

    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    // No watch: the process-wide post scope is not opened, so the host's
    // timers are untouched until an editor makes a scope of its own.
    REQUIRE(host.live_timers.empty());
    REQUIRE(pulp::platform::main_thread_supported());
    std::function<void()> task = [] {};
    REQUIRE_FALSE(pulp::format::detail::post_to_main_thread(task));

    int ran = 0;
    pulp::platform::MainThreadScope scope;
    REQUIRE(host.live_timers.size() == 1); // its wake-up poll
    scope.post([&] { ++ran; });
    timer->on_timer(p.plugin, host.live_timers.front());
    REQUIRE(ran == 1);
    p.gui->destroy(p.plugin);
}

TEST_CASE("a CLAP host without timers leaves the platform layer without a loop",
          "[clap][editor-host][clap-contract][host-run-loop]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    OpenPlugin p(host);
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    REQUIRE_FALSE(pulp::platform::main_thread_supported());
    pulp::platform::MainThreadScope scope;
#if defined(_WIN32)
    // Windows falls back to a message window on this thread.
    REQUIRE(scope.post([] {}));
#else
    REQUIRE_FALSE(scope.post([] {}));
#endif
    p.gui->destroy(p.plugin);
}

#endif

#if defined(PULP_EDITOR_AUTOMATION_EXTENSION)

namespace {

std::uint32_t big_endian_u32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) |
           std::uint32_t{p[3]};
}

} // namespace

TEST_CASE("the editor-automation extension captures the open editor as PNG",
          "[clap][editor-host][clap-contract][editor-automation]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    OpenPlugin p(host);
    REQUIRE(p.gui != nullptr);

    const auto* ext = static_cast<const pulp_clap_plugin_editor_automation_t*>(
        p.plugin->get_extension(p.plugin, PULP_CLAP_EXT_EDITOR_AUTOMATION));
    REQUIRE(ext != nullptr);
    REQUIRE(ext->capture_png != nullptr);
    REQUIRE(ext->free_png != nullptr);

    // No editor yet: nothing to capture. The outputs start as stale sentinels
    // and come back nulled, so a host may free them unconditionally.
    std::uint8_t* data = reinterpret_cast<std::uint8_t*>(0x1);
    std::size_t size = 42;
    REQUIRE_FALSE(ext->capture_png(p.plugin, &data, &size));
    REQUIRE(data == nullptr);
    REQUIRE(size == 0);

    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    REQUIRE(ext->capture_png(p.plugin, &data, &size));
    REQUIRE(data != nullptr);
    REQUIRE(size > 33);
    static const std::uint8_t signature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    REQUIRE(std::memcmp(data, signature, 8) == 0);
    REQUIRE(std::memcmp(data + 12, "IHDR", 4) == 0);
    // The recording editor's frame is the 1x1 PNG in recording_contract_editor.hpp.
    REQUIRE(big_endian_u32(data + 16) == 1);
    REQUIRE(big_endian_u32(data + 20) == 1);
    REQUIRE(contract_log().saw("capture"));
    ext->free_png(p.plugin, data);

    p.gui->destroy(p.plugin);
    data = reinterpret_cast<std::uint8_t*>(0x1);
    size = 42;
    REQUIRE_FALSE(ext->capture_png(p.plugin, &data, &size));
    REQUIRE(data == nullptr);
    REQUIRE(size == 0);
}

namespace {
// The /2 table of `plugin`, which the opt-in build offers.
const pulp_clap_plugin_editor_automation_2_t* automation_2(const clap_plugin_t* plugin) {
    return static_cast<const pulp_clap_plugin_editor_automation_2_t*>(
        plugin->get_extension(plugin, PULP_CLAP_EXT_EDITOR_AUTOMATION_2));
}

// Runs one /2 call through `call` and returns its status, reply and error,
// releasing both strings.
struct AutomationCall {
    int32_t status = -1;
    std::optional<std::string> reply;
    std::optional<std::string> error;
};
template <class Call>
AutomationCall run_automation(const pulp_clap_plugin_editor_automation_2_t* ext,
                              const clap_plugin_t* plugin, Call call) {
    // Out-parameters start as garbage: the call must set them.
    char* reply = reinterpret_cast<char*>(0x1);
    char* error = reinterpret_cast<char*>(0x1);
    AutomationCall out;
    out.status = call(&reply, &error);
    REQUIRE(reply != reinterpret_cast<char*>(0x1));
    REQUIRE(error != reinterpret_cast<char*>(0x1));
    if (reply != nullptr)
        out.reply = reply;
    if (error != nullptr)
        out.error = error;
    ext->free_text(plugin, reply);
    ext->free_text(plugin, error);
    return out;
}
} // namespace

TEST_CASE("editor-automation/2 reports why it refused, and forwards to the open editor",
          "[clap][editor-host][clap-contract][editor-automation]") {
    EditorEnvironment env;
    reset_contract_recording();
    contract_config().automation_requests = true;
    g_processor_has_factory = true;
    FakeHost host;
    OpenPlugin p(host);
    const auto* ext = automation_2(p.plugin);
    REQUIRE(ext != nullptr);
    auto observe = [&](const char* query) {
        return run_automation(ext, p.plugin, [&](char** reply, char** error) {
            return ext->observe(p.plugin, query, reply, error);
        });
    };
    auto inject = [&](const char* request) {
        return run_automation(ext, p.plugin, [&](char** reply, char** error) {
            return ext->inject_input(p.plugin, request, reply, error);
        });
    };

    // No editor yet: both refuse with NO_EDITOR and a reason, and no reply.
    auto r = observe("{\"what\":\"tree\"}");
    CHECK(r.status == PULP_EDITOR_AUTOMATION_NO_EDITOR);
    CHECK(r.error == "no editor is open");
    CHECK_FALSE(r.reply.has_value());
    r = inject("{\"type\":\"click\"}");
    CHECK(r.status == PULP_EDITOR_AUTOMATION_NO_EDITOR);
    CHECK_FALSE(r.reply.has_value());

    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    r = observe("{\"what\":\"tree\"}");
    CHECK(r.status == PULP_EDITOR_AUTOMATION_OK);
    CHECK(r.reply == "{\"schema\":\"recording\"}");
    CHECK_FALSE(r.error.has_value());
    r = observe("{\"what\":\"focus\"}");
    CHECK(r.status == PULP_EDITOR_AUTOMATION_UNKNOWN_REQUEST);
    CHECK(r.error == "recording editor knows only the tree");
    CHECK_FALSE(r.reply.has_value());

    r = inject("{\"type\":\"click\"}");
    CHECK(r.status == PULP_EDITOR_AUTOMATION_OK);
    CHECK(r.reply == "{\"hit\":{\"id\":\"recorded\"}}");
    r = inject("{\"type\":\"drag\"}");
    CHECK(r.status == PULP_EDITOR_AUTOMATION_MISSED);
    CHECK(r.error == "recording editor: nothing there");

    // An exception inside the editor never reaches the host.
    r = observe("throw");
    CHECK(r.status == PULP_EDITOR_AUTOMATION_INTERNAL_ERROR);
    CHECK(r.error == "recording editor threw");
    r = inject("throw");
    CHECK(r.status == PULP_EDITOR_AUTOMATION_INTERNAL_ERROR);

    // inject_input's reply is optional; observe's is not.
    char* error = nullptr;
    CHECK(ext->inject_input(p.plugin, "{\"type\":\"click\"}", nullptr, &error) ==
          PULP_EDITOR_AUTOMATION_OK);
    CHECK(error == nullptr);
    CHECK(ext->observe(p.plugin, "{\"what\":\"tree\"}", nullptr, &error) ==
          PULP_EDITOR_AUTOMATION_INVALID_ARGUMENT);
    REQUIRE(error != nullptr);
    CHECK(std::string(error) == "reply_json is null");
    ext->free_text(p.plugin, error);
    char* reply = nullptr;
    CHECK(ext->observe(p.plugin, "{\"what\":\"tree\"}", &reply, nullptr) ==
          PULP_EDITOR_AUTOMATION_OK);
    ext->free_text(p.plugin, reply);
    CHECK(ext->observe(nullptr, "{\"what\":\"tree\"}", &reply, nullptr) ==
          PULP_EDITOR_AUTOMATION_INVALID_ARGUMENT);
    CHECK(reply == nullptr);
    ext->free_text(p.plugin, nullptr); // a null string is a no-op

    // A host that says this is not its main thread is refused.
    host.on_main_thread = false;
    r = inject("{\"type\":\"click\"}");
    CHECK(r.status == PULP_EDITOR_AUTOMATION_WRONG_THREAD);
    host.on_main_thread = true;
    CHECK(inject("{\"type\":\"click\"}").status == PULP_EDITOR_AUTOMATION_OK);

    // After the editor is destroyed nothing answers.
    p.gui->destroy(p.plugin);
    CHECK(observe("{\"what\":\"tree\"}").status == PULP_EDITOR_AUTOMATION_NO_EDITOR);
    CHECK(inject("{\"type\":\"click\"}").status == PULP_EDITOR_AUTOMATION_NO_EDITOR);
    CHECK(contract_log().saw("observe-request"));
    CHECK(contract_log().saw("input-request"));
}

TEST_CASE("editor-automation/2 reaches an editor without the status form through observe and "
          "inject_input",
          "[clap][editor-host][clap-contract][editor-automation]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    OpenPlugin p(host);
    const auto* ext = automation_2(p.plugin);
    REQUIRE(ext != nullptr);
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    auto r = run_automation(ext, p.plugin, [&](char** reply, char** error) {
        return ext->observe(p.plugin, "{\"what\":\"tree\"}", reply, error);
    });
    CHECK(r.status == PULP_EDITOR_AUTOMATION_OK);
    CHECK(r.reply == "{\"echo\":{\"what\":\"tree\"}}");
    r = run_automation(ext, p.plugin, [&](char** reply, char** error) {
        return ext->observe(p.plugin, nullptr, reply, error); // null is the empty query
    });
    CHECK(r.status == PULP_EDITOR_AUTOMATION_UNSUPPORTED);
    r = run_automation(ext, p.plugin, [&](char** reply, char** error) {
        return ext->inject_input(p.plugin, "{\"type\":\"zoom\"}", reply, error);
    });
    CHECK(r.status == PULP_EDITOR_AUTOMATION_REFUSED);
    CHECK(r.error == "recording editor refuses {\"type\":\"zoom\"}");
    r = run_automation(ext, p.plugin, [&](char** reply, char** error) {
        return ext->inject_input(p.plugin, "{\"type\":\"click\"}", reply, error);
    });
    CHECK(r.status == PULP_EDITOR_AUTOMATION_OK);
    // The legacy interface cannot name what the input reached: the reply says
    // so with a null `hit` rather than leaving the member out.
    CHECK(r.reply == "{\"schema\": \"pulp.editor-automation.input/1\", \"hit\": null}");
    CHECK(contract_log().saw("observe"));
    CHECK(contract_log().saw("inject"));
    p.gui->destroy(p.plugin);
}

TEST_CASE("the editor-automation extension reports false for an editor that cannot capture",
          "[clap][editor-host][clap-contract][editor-automation]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    contract_config().captures_frames = false;
    FakeHost host;
    OpenPlugin p(host);
    const auto* ext = static_cast<const pulp_clap_plugin_editor_automation_t*>(
        p.plugin->get_extension(p.plugin, PULP_CLAP_EXT_EDITOR_AUTOMATION));
    REQUIRE(ext != nullptr);
    REQUIRE(p.gui->create(p.plugin, platform_api(), false));
    std::uint8_t* data = reinterpret_cast<std::uint8_t*>(0x1);
    std::size_t size = 42;
    REQUIRE_FALSE(ext->capture_png(p.plugin, &data, &size));
    REQUIRE(data == nullptr);
    REQUIRE(size == 0);
}

#else

TEST_CASE("the editor-automation extension is absent unless the build opts in",
          "[clap][editor-host][clap-contract][editor-automation]") {
    EditorEnvironment env;
    reset_contract_recording();
    g_processor_has_factory = true;
    FakeHost host;
    OpenPlugin p(host);
    REQUIRE(p.gui != nullptr); // the GUI is offered, only the seam is not
    REQUIRE(p.plugin->get_extension(p.plugin, "pulp.editor-automation/1") == nullptr);
    REQUIRE(p.plugin->get_extension(p.plugin, "pulp.editor-automation/2") == nullptr);
}

#endif
