// One scripted editor per plug-in format, opened through the real CLAP and VST3
// code in a real X11 window, and followed from open to close.
//
// The test is the host. It turns only the timers and descriptors the plug-in
// registered with it, so an editor that nothing drives shows nothing. Every
// step is read from the X server's own picture of the window, which draws
// nothing by itself.
//
// Colour of the page: red is the Gain parameter, green turns on when a script
// timer fires, blue is constant. A click on the page sets Gain to 1.
//
// Needs an X server. Without one the cases fail, because a skip would hide the
// whole route. ctest runs them under xvfb-run. Only a
// Linux build with Vellum's UI has this test.

#include <catch2/catch_test_macros.hpp>

#include <pulp/format/clap_contract_gui.hpp>
#include <pulp/format/clap_entry.hpp>
#include <pulp/format/contract_editor_session.hpp>
#include <pulp/format/editor_assets.hpp>
#include <pulp/format/editor_package.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/registry.hpp>
#include <pulp/format/vst3_adapter.hpp>
#include <pulp/format/vst3_contract_view.hpp>
#include <pulp/state/store.hpp>
#include <pulp/vellum/scripted_editor.hpp>

#include "support/recording_contract_editor.hpp"

#include <pluginterfaces/gui/iplugview.h>
#include <pluginterfaces/vst/ivsteditcontroller.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <poll.h>

// Last: Xlib defines None, Bool and Status as macros.
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>

using namespace pulp;

namespace {

using Clock = std::chrono::steady_clock;

constexpr state::ParamID kGain = 1;
constexpr int kWidth = 480;
constexpr int kHeight = 320;
constexpr int kBlue = 40;

// layout() asks for a frame: a style set in a handler does not in every
// supported Vellum release.
constexpr const char kScript[] = R"JS(
createCol('page', '');
setFlex('page', 'flex_grow', 1);
var red = 0, green = 0;
function hex(v) { return ('0' + v.toString(16)).slice(-2); }
function show() { setBackground('page', '#' + hex(red) + hex(green) + '28'); layout(); }
onParamChanged('Gain', function (p) { red = Math.round(p.value * 255); show(); });
on('page', 'pointerdown', function () { setParam('Gain', 1); });
setTimeout(function () { green = 255; show(); }, 150);
show();
)JS";

class ScriptedProcessor final : public format::Processor {
  public:
    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor d;
        d.name = "Editor formats";
        d.manufacturer = "Pulp";
        d.bundle_id = "dev.pulp.test.editor-formats-x11";
        d.version = "1.0.0";
        d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
        return d;
    }
    void define_parameters(state::StateStore& store) override {
        store.add_parameter({kGain, "Gain", "", {0.0f, 1.0f, 0.0f}});
    }
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const format::ProcessContext&) override {}
    format::ViewSize view_size() const override {
        return {kWidth, kHeight, 240, 160, 1920, 1280};
    }
};

std::unique_ptr<format::Processor> create_scripted() {
    return std::make_unique<ScriptedProcessor>();
}

// The host's loop: what the plug-in registered, and nothing else.
class HostLoop {
  public:
    void add_timer(const void* key, std::uint64_t id, std::uint64_t ms,
                   std::function<void()> fire) {
        const auto period = std::chrono::milliseconds(std::max<std::uint64_t>(ms, 1));
        timers_.push_back({key, id, period, Clock::now() + period, std::move(fire)});
    }
    bool remove_timer(const void* key, std::uint64_t id) {
        return std::erase_if(timers_, [&](const Timer& t) { return t.key == key && t.id == id; }) >
               0;
    }
    void add_fd(const void* key, int fd, std::function<void()> fire) {
        fds_.push_back({key, fd, std::move(fire)});
    }
    bool remove_fd(const void* key, int fd) {
        return std::erase_if(fds_, [&](const Watch& w) {
                   return w.key == key && (fd < 0 || w.fd == fd);
               }) > 0;
    }
    bool empty() const {
        return timers_.empty() && fds_.empty();
    }
    void run_for(std::chrono::milliseconds span) {
        const auto end = Clock::now() + span;
        while (Clock::now() < end)
            turn();
    }

  private:
    struct Timer {
        const void* key;
        std::uint64_t id;
        std::chrono::milliseconds period;
        Clock::time_point due;
        std::function<void()> fire;
    };
    struct Watch {
        const void* key;
        int fd;
        std::function<void()> fire;
    };

    // A callback may add or remove any registration, so each is looked up again
    // before it runs.
    void turn() {
        std::vector<pollfd> polled;
        for (const auto& watch : fds_)
            polled.push_back({watch.fd, POLLIN, 0});
        ::poll(polled.data(), polled.size(), 2);
        for (const auto& entry : polled) {
            if ((entry.revents & (POLLIN | POLLERR | POLLHUP)) == 0)
                continue;
            const auto it = std::find_if(fds_.begin(), fds_.end(),
                                         [&](const Watch& w) { return w.fd == entry.fd; });
            if (it != fds_.end()) {
                const auto fire = it->fire;
                fire();
            }
        }
        const auto now = Clock::now();
        std::vector<std::pair<const void*, std::uint64_t>> due;
        for (auto& timer : timers_) {
            if (timer.due > now)
                continue;
            timer.due = now + timer.period;
            due.emplace_back(timer.key, timer.id);
        }
        for (const auto& [key, id] : due) {
            const auto it = std::find_if(timers_.begin(), timers_.end(), [&](const Timer& t) {
                return t.key == key && t.id == id;
            });
            if (it != timers_.end()) {
                const auto fire = it->fire;
                fire();
            }
        }
    }

    std::vector<Timer> timers_;
    std::vector<Watch> fds_;
};

int g_x_errors = 0;
int count_x_error(Display*, XErrorEvent*) {
    ++g_x_errors;
    return 0;
}

struct Rgb {
    int r = -1, g = -1, b = -1;
};

struct Picture {
    Rgb first, last;
};

constexpr int kAnyGreen = -1;

bool is_colour(const Rgb& pixel, int r, int g) {
    const auto close = [](int a, int b) { return std::abs(a - b) <= 4; };
    const bool green =
        g == kAnyGreen ? close(pixel.g, 0) || close(pixel.g, 255) : close(pixel.g, g);
    return close(pixel.r, r) && green && close(pixel.b, kBlue);
}

// The host's window, with its own connection to the X server.
class HostWindow {
  public:
    HostWindow() {
        // Direct execution must opt in before it can send input to a desktop.
        const char* allow_input = std::getenv("PULP_X11_TEST_ALLOW_INPUT");
        REQUIRE(allow_input != nullptr);
        REQUIRE(std::strcmp(allow_input, "1") == 0);
        g_x_errors = 0;
        display_ = XOpenDisplay(nullptr);
        REQUIRE(display_ != nullptr); // no X server: a failure, never a skip
        previous_handler_ = XSetErrorHandler(count_x_error);
        window_ = XCreateSimpleWindow(display_, DefaultRootWindow(display_), 20, 20, kWidth,
                                      kHeight, 0, 0, 0);
        XSelectInput(display_, window_, StructureNotifyMask);
        set_mapped(true);
    }
    ~HostWindow() {
        XDestroyWindow(display_, window_);
        XSync(display_, False);
        XSetErrorHandler(previous_handler_);
        XCloseDisplay(display_);
    }
    HostWindow(const HostWindow&) = delete;
    HostWindow& operator=(const HostWindow&) = delete;

    unsigned long id() const {
        return window_;
    }

    // Takes the window off the screen, or puts it back on top.
    void set_mapped(bool mapped) {
        // A window manager that is still starting can lose the request, so it is
        // repeated, and the wait ends.
        const auto end = Clock::now() + std::chrono::seconds(20);
        auto ask = Clock::now();
        bool done = false;
        while (!done && Clock::now() < end) {
            if (Clock::now() >= ask) {
                if (mapped)
                    XMapRaised(display_, window_);
                else
                    XUnmapWindow(display_, window_);
                XSync(display_, False);
                ask += std::chrono::seconds(1);
            }
            XEvent event;
            done = XCheckTypedWindowEvent(display_, window_, mapped ? MapNotify : UnmapNotify,
                                          &event) != False;
            if (!done)
                ::poll(nullptr, 0, 5);
        }
        INFO("the window manager did not " << (mapped ? "show" : "hide") << " the window");
        REQUIRE(done);
    }

    void resize(int width, int height) {
        width_ = width;
        height_ = height;
        XResizeWindow(display_, window_, static_cast<unsigned>(width),
                      static_cast<unsigned>(height));
        XSync(display_, False);
    }

    // What the server shows, the editor's window included.
    Picture picture() const {
        Picture out;
        XImage* image = XGetImage(display_, window_, 0, 0, static_cast<unsigned>(width_),
                                  static_cast<unsigned>(height_), AllPlanes, ZPixmap);
        if (image == nullptr)
            return out;
        const auto pixel = [&](int x, int y) {
            const unsigned long value = XGetPixel(image, x, y);
            const auto channel = [&](unsigned long mask) {
                if (mask == 0)
                    return -1;
                return static_cast<int>((value & mask) / (mask & (~mask + 1)));
            };
            return Rgb{channel(image->red_mask), channel(image->green_mask),
                       channel(image->blue_mask)};
        };
        out.first = pixel(4, 4);
        out.last = pixel(width_ - 5, height_ - 5);
        XDestroyImage(image);
        return out;
    }

    // The size of the editor's window, or 0x0 when the host window is empty.
    std::pair<int, int> editor_size() const {
        Window root = 0, parent = 0;
        Window* children = nullptr;
        unsigned count = 0;
        std::pair<int, int> size{0, 0};
        if (XQueryTree(display_, window_, &root, &parent, &children, &count) != 0 && count > 0) {
            XWindowAttributes attributes{};
            if (XGetWindowAttributes(display_, children[0], &attributes) != 0)
                size = {attributes.width, attributes.height};
        }
        if (children != nullptr)
            XFree(children);
        return size;
    }

    // A real press and release in the middle of the window.
    void click() const {
        Window child = 0;
        int x = 0, y = 0;
        XTranslateCoordinates(display_, window_, DefaultRootWindow(display_), width_ / 2,
                              height_ / 2, &x, &y, &child);
        XTestFakeMotionEvent(display_, -1, x, y, CurrentTime);
        XTestFakeButtonEvent(display_, 1, True, CurrentTime);
        XTestFakeButtonEvent(display_, 1, False, CurrentTime);
        XSync(display_, False);
    }

  private:
    Display* display_ = nullptr;
    Window window_ = 0;
    int width_ = kWidth;
    int height_ = kHeight;
    XErrorHandler previous_handler_ = nullptr;
};

// One format's side of the session.
struct HostSide {
    const char* format = "";
    HostLoop* loop = nullptr;
    HostWindow* window = nullptr;
    std::function<void(double)> set_parameter;
    std::function<void()> save_state;
    std::function<bool()> restore_state;
    std::function<void(int, int)> resize;
    /// CLAP hides an editor with a call and leaves its window mapped. VST3 has
    /// no such call: its host takes its own window off the screen.
    std::function<bool(bool)> set_visible;
    /// The value the host last heard from the editor, or a negative number.
    std::function<double()> heard;
    /// Close the editor from inside the host's next parameter callback.
    std::function<void()> close_on_next_edit;
    std::function<bool()> closed;
};

void run_session(const HostSide& side) {
    INFO("format: " << side.format);
    // Turns the host's loop until the window shows the colour, or ten seconds:
    // the job draws on the processor.
    const auto shows = [&](const char* what, int r, int g) {
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        Picture picture;
        bool shown = false;
        while (!shown && Clock::now() < deadline) {
            side.loop->run_for(std::chrono::milliseconds(50));
            picture = side.window->picture();
            shown = is_colour(picture.first, r, g) && is_colour(picture.last, r, g);
        }
        INFO(what);
        CAPTURE(picture.first.r, picture.first.g, picture.first.b, picture.last.r, picture.last.g,
                picture.last.b);
        CHECK(shown);
        return shown;
    };

    REQUIRE(shows("the editor opens", 0, kAnyGreen));
    CHECK(side.window->editor_size() == std::pair{kWidth, kHeight});
    side.set_parameter(0.4);
    shows("the host moves the parameter", 102, kAnyGreen);
    side.save_state();
    shows("the script timer fires", 102, 255);
    side.set_parameter(0.8);
    shows("the host moves the parameter again", 204, 255);
    CHECK(side.restore_state());
    shows("the host restores the state", 102, 255);
    side.resize(700, 500);
    shows("the host resizes from outside", 102, 255);
    CHECK(side.window->editor_size() == std::pair{700, 500});

    CHECK(side.set_visible(false));
    side.set_parameter(0.6);
    side.loop->run_for(std::chrono::milliseconds(300));
    CHECK(side.set_visible(true));
    shows("the host shows the editor it changed while hidden", 153, 255);

    side.window->click();
    shows("the user clicks the page", 255, 255);
    CHECK(side.heard() == 1.0);

    // Closing inside the click's own callback destroys the editor under the
    // frame that delivered the click.
    side.set_parameter(0.4);
    shows("the host moves the parameter before the close", 102, 255);
    side.close_on_next_edit();
    side.window->click();
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    while (!side.closed() && Clock::now() < deadline)
        side.loop->run_for(std::chrono::milliseconds(20));
    REQUIRE(side.closed());
    side.loop->run_for(std::chrono::milliseconds(200));
    CHECK(side.window->editor_size() == std::pair{0, 0});
    side.set_parameter(0.7);
    side.loop->run_for(std::chrono::milliseconds(50));
    CHECK(g_x_errors == 0);
}

struct Fixture {
    Fixture() {
        format::register_plugin(create_scripted);
        format::install_plugin_editor_factory_hook(&pulp::vellum::scripted_editor_factory);
        format::EditorAssets assets;
        assets.script_name = "main.js";
        assets.script = reinterpret_cast<const unsigned char*>(kScript);
        assets.script_size = sizeof(kScript) - 1;
        format::register_editor_assets(assets);
    }
    ~Fixture() {
        format::reset_editor_assets_for_testing();
    }
    // An editor is refused in CI and in headless environments. Unlike
    // EditorEnvironment, the display stays the real one.
    test_support::ScopedEnvUnset disable_editor{"PULP_DISABLE_PLUGIN_EDITOR"};
    test_support::ScopedEnvUnset headless{"PULP_HEADLESS"};
    test_support::ScopedEnvUnset test_mode{"PULP_TEST_MODE"};
    test_support::ScopedEnvUnset ci{"CI"};
    test_support::ScopedEnvUnset wayland{"WAYLAND_DISPLAY"};
    HostWindow window;
    HostLoop loop;
};

// ── CLAP ─────────────────────────────────────────────────────────────────

struct ClapHost {
    explicit ClapHost(HostLoop& the_loop) : loop(the_loop) {
        host.clap_version = CLAP_VERSION;
        host.host_data = this;
        host.name = "pulp-test-editor-formats";
        host.vendor = "Pulp";
        host.url = "";
        host.version = "1";
        host.get_extension = [](const clap_host_t* h, const char* id) -> const void* {
            auto& self = of(h);
            if (std::strcmp(id, CLAP_EXT_PARAMS) == 0)
                return &self.params;
            if (std::strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0)
                return &self.timers;
            if (std::strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT) == 0)
                return &self.fds;
            return nullptr;
        };
        host.request_restart = [](const clap_host_t*) {};
        host.request_process = [](const clap_host_t*) {};
        host.request_callback = [](const clap_host_t*) {};
        params.rescan = [](const clap_host_t*, clap_param_rescan_flags) {};
        params.clear = [](const clap_host_t*, clap_id, clap_param_clear_flags) {};
        params.request_flush = [](const clap_host_t* h) {
            auto& self = of(h);
            // Taken out first: the callback closes the editor, and must outlive that.
            if (const auto edit = std::exchange(self.on_edit, {}))
                edit();
        };
        timers.register_timer = [](const clap_host_t* h, uint32_t ms, clap_id* id) {
            auto& self = of(h);
            const clap_id timer = self.next_timer++;
            *id = timer;
            self.loop.add_timer(&self, timer, ms, [&self, timer] {
                self.plugin_timers->on_timer(self.plugin, timer);
            });
            return true;
        };
        timers.unregister_timer = [](const clap_host_t* h, clap_id id) {
            return of(h).loop.remove_timer(&of(h), id);
        };
        fds.register_fd = [](const clap_host_t* h, int fd, clap_posix_fd_flags_t) {
            auto& self = of(h);
            self.loop.add_fd(&self, fd, [&self, fd] {
                self.plugin_fds->on_fd(self.plugin, fd, CLAP_POSIX_FD_READ);
            });
            return true;
        };
        fds.modify_fd = [](const clap_host_t*, int, clap_posix_fd_flags_t) { return true; };
        fds.unregister_fd = [](const clap_host_t* h, int fd) {
            return of(h).loop.remove_fd(&of(h), fd);
        };
    }
    static ClapHost& of(const clap_host_t* h) {
        return *static_cast<ClapHost*>(h->host_data);
    }

    HostLoop& loop;
    clap_host_t host{};
    clap_host_params_t params{};
    clap_host_timer_support_t timers{};
    clap_host_posix_fd_support_t fds{};
    clap_id next_timer = 1;
    const clap_plugin_t* plugin = nullptr;
    const clap_plugin_timer_support_t* plugin_timers = nullptr;
    const clap_plugin_posix_fd_support_t* plugin_fds = nullptr;
    std::function<void()> on_edit;
};

struct OneParameterEvent {
    clap_event_param_value event{};
    clap_input_events_t list{};
    explicit OneParameterEvent(double value) {
        event.header = {sizeof(event), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
        event.param_id = kGain;
        event.note_id = event.port_index = event.channel = event.key = -1;
        event.value = value;
        list.ctx = this;
        list.size = [](const clap_input_events_t*) -> uint32_t { return 1; };
        list.get = [](const clap_input_events_t* self, uint32_t) {
            return &static_cast<const OneParameterEvent*>(self->ctx)->event.header;
        };
    }
};

struct ClapBytes {
    std::vector<std::uint8_t> data;
    std::size_t at = 0;
};

} // namespace

PULP_CLAP_PLUGIN(create_scripted)

TEST_CASE("a scripted CLAP editor follows its host in an X11 window",
          "[editor-formats][clap][x11]") {
    Fixture fixture;
    ClapHost host(fixture.loop);
    REQUIRE(clap_entry.init("pulp-test-editor-formats"));
    auto* factory =
        static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    const clap_plugin_t* plugin =
        factory->create_plugin(factory, &host.host, factory->get_plugin_descriptor(factory, 0)->id);
    REQUIRE(plugin != nullptr);
    REQUIRE(plugin->init(plugin));
    const auto extension = [&](const char* id) { return plugin->get_extension(plugin, id); };
    const auto* gui = static_cast<const clap_plugin_gui_t*>(extension(CLAP_EXT_GUI));
    const auto* params = static_cast<const clap_plugin_params_t*>(extension(CLAP_EXT_PARAMS));
    const auto* state = static_cast<const clap_plugin_state_t*>(extension(CLAP_EXT_STATE));
    host.plugin = plugin;
    host.plugin_timers =
        static_cast<const clap_plugin_timer_support_t*>(extension(CLAP_EXT_TIMER_SUPPORT));
    host.plugin_fds =
        static_cast<const clap_plugin_posix_fd_support_t*>(extension(CLAP_EXT_POSIX_FD_SUPPORT));
    REQUIRE(gui != nullptr);
    REQUIRE(params != nullptr);
    REQUIRE(state != nullptr);
    REQUIRE(host.plugin_timers != nullptr);
    REQUIRE(host.plugin_fds != nullptr);

    REQUIRE(gui->create(plugin, CLAP_WINDOW_API_X11, false));
    clap_window_t window{};
    window.api = CLAP_WINDOW_API_X11;
    window.x11 = fixture.window.id();
    REQUIRE(gui->set_parent(plugin, &window));
    REQUIRE(gui->show(plugin));

    ClapBytes saved;
    bool closed = false;
    double heard = -1.0;
    clap_output_events_t from_plugin{};
    from_plugin.ctx = &heard;
    from_plugin.try_push = [](const clap_output_events_t* self, const clap_event_header_t* event) {
        if (event->type == CLAP_EVENT_PARAM_VALUE)
            *static_cast<double*>(self->ctx) =
                reinterpret_cast<const clap_event_param_value*>(event)->value;
        return true;
    };
    HostSide side;
    side.format = "CLAP";
    side.loop = &fixture.loop;
    side.window = &fixture.window;
    side.set_parameter = [&](double value) {
        OneParameterEvent event(value);
        params->flush(plugin, &event.list, &from_plugin);
    };
    side.save_state = [&] {
        clap_ostream_t out{&saved, [](const clap_ostream_t* self, const void* bytes, uint64_t n) {
                               auto& to = *static_cast<ClapBytes*>(self->ctx);
                               const auto* from = static_cast<const std::uint8_t*>(bytes);
                               to.data.insert(to.data.end(), from, from + n);
                               return static_cast<int64_t>(n);
                           }};
        REQUIRE(state->save(plugin, &out));
    };
    side.restore_state = [&] {
        saved.at = 0;
        clap_istream_t in{&saved, [](const clap_istream_t* self, void* bytes, uint64_t n) {
                              auto& from = *static_cast<ClapBytes*>(self->ctx);
                              const auto count =
                                  std::min<std::size_t>(n, from.data.size() - from.at);
                              if (count > 0)
                                  std::memcpy(bytes, from.data.data() + from.at, count);
                              from.at += count;
                              return static_cast<int64_t>(count);
                          }};
        return state->load(plugin, &in);
    };
    side.resize = [&](int w, int h) {
        fixture.window.resize(w, h);
        CHECK(gui->set_size(plugin, static_cast<uint32_t>(w), static_cast<uint32_t>(h)));
    };
    side.set_visible = [&](bool visible) {
        return visible ? gui->show(plugin) : gui->hide(plugin);
    };
    side.heard = [&] {
        clap_input_events_t nothing{};
        nothing.size = [](const clap_input_events_t*) -> uint32_t { return 0; };
        nothing.get = [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* {
            return nullptr;
        };
        params->flush(plugin, &nothing, &from_plugin);
        return heard;
    };
    side.close_on_next_edit = [&] {
        host.on_edit = [&] {
            gui->destroy(plugin);
            closed = true;
        };
    };
    side.closed = [&] { return closed; };
    run_session(side);

    if (!closed)
        gui->destroy(plugin);
    CHECK(fixture.loop.empty());
    plugin->destroy(plugin);
    clap_entry.deinit();
}

// ── VST3 ─────────────────────────────────────────────────────────────────

namespace {

using Steinberg::FUnknownPrivate::iidEqual;

// The host's loop and frame, as a Linux host hands them to IPlugView.
class Vst3Frame final : public Steinberg::IPlugFrame, public Steinberg::Linux::IRunLoop {
  public:
    explicit Vst3Frame(HostLoop& loop) : loop_(loop) {}
    Steinberg::tresult PLUGIN_API resizeView(Steinberg::IPlugView*, Steinberg::ViewRect*) override {
        return Steinberg::kResultFalse;
    }
    Steinberg::tresult PLUGIN_API registerEventHandler(
        Steinberg::Linux::IEventHandler* handler, Steinberg::Linux::FileDescriptor fd) override {
        loop_.add_fd(handler, fd, [handler, fd] { handler->onFDIsSet(fd); });
        return Steinberg::kResultTrue;
    }
    Steinberg::tresult PLUGIN_API
    unregisterEventHandler(Steinberg::Linux::IEventHandler* handler) override {
        return loop_.remove_fd(handler, -1) ? Steinberg::kResultTrue : Steinberg::kResultFalse;
    }
    Steinberg::tresult PLUGIN_API registerTimer(Steinberg::Linux::ITimerHandler* handler,
                                                Steinberg::Linux::TimerInterval ms) override {
        loop_.add_timer(handler, 0, ms, [handler] { handler->onTimer(); });
        return Steinberg::kResultTrue;
    }
    Steinberg::tresult PLUGIN_API
    unregisterTimer(Steinberg::Linux::ITimerHandler* handler) override {
        return loop_.remove_timer(handler, 0) ? Steinberg::kResultTrue : Steinberg::kResultFalse;
    }
    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
        if (iidEqual(iid, Steinberg::Linux::IRunLoop::iid)) {
            *obj = static_cast<Steinberg::Linux::IRunLoop*>(this);
            return Steinberg::kResultTrue;
        }
        if (iidEqual(iid, Steinberg::IPlugFrame::iid) || iidEqual(iid, Steinberg::FUnknown::iid)) {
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
    HostLoop& loop_;
};

// The host application, and the handler that hears the editor's edits.
class Vst3Host final : public Steinberg::Vst::IHostApplication,
                       public Steinberg::Vst::IComponentHandler {
  public:
    double heard = -1.0;
    std::function<void()> on_edit;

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
    Steinberg::tresult PLUGIN_API beginEdit(Steinberg::Vst::ParamID) override {
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API performEdit(Steinberg::Vst::ParamID,
                                              Steinberg::Vst::ParamValue value) override {
        heard = value;
        if (const auto edit = std::exchange(on_edit, {}))
            edit();
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API endEdit(Steinberg::Vst::ParamID) override {
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API restartComponent(Steinberg::int32) override {
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
        if (iidEqual(iid, Steinberg::Vst::IComponentHandler::iid)) {
            *obj = static_cast<Steinberg::Vst::IComponentHandler*>(this);
            return Steinberg::kResultTrue;
        }
        if (iidEqual(iid, Steinberg::Vst::IHostApplication::iid) ||
            iidEqual(iid, Steinberg::FUnknown::iid)) {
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

class Vst3Bytes final : public Steinberg::IBStream {
  public:
    std::vector<std::uint8_t> data;
    std::size_t at = 0;
    Steinberg::tresult PLUGIN_API read(void* to, Steinberg::int32 n,
                                       Steinberg::int32* got) override {
        const auto count =
            std::min<std::size_t>(n < 0 ? 0 : static_cast<std::size_t>(n), data.size() - at);
        if (count > 0)
            std::memcpy(to, data.data() + at, count);
        at += count;
        if (got)
            *got = static_cast<Steinberg::int32>(count);
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API write(void* from, Steinberg::int32 n,
                                        Steinberg::int32* wrote) override {
        const auto* bytes = static_cast<const std::uint8_t*>(from);
        data.insert(data.end(), bytes, bytes + n);
        at = data.size();
        if (wrote)
            *wrote = n;
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API seek(Steinberg::int64 pos, Steinberg::int32 mode,
                                       Steinberg::int64* result) override {
        const auto base = mode == kIBSeekCur   ? static_cast<Steinberg::int64>(at)
                          : mode == kIBSeekEnd ? static_cast<Steinberg::int64>(data.size())
                                               : 0;
        const auto next = base + pos;
        if (next < 0 || next > static_cast<Steinberg::int64>(data.size()))
            return Steinberg::kInvalidArgument;
        at = static_cast<std::size_t>(next);
        if (result)
            *result = next;
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API tell(Steinberg::int64* pos) override {
        *pos = static_cast<Steinberg::int64>(at);
        return Steinberg::kResultOk;
    }
    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID, void** obj) override {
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

} // namespace

TEST_CASE("a scripted VST3 editor follows its host in an X11 window",
          "[editor-formats][vst3][x11]") {
    Fixture fixture;
    Vst3Host host;
    Vst3Frame frame(fixture.loop);
    format::vst3::PulpVst3Processor vst3(create_scripted);
    REQUIRE(vst3.initialize(static_cast<Steinberg::Vst::IHostApplication*>(&host)) ==
            Steinberg::kResultOk);
    REQUIRE(vst3.setComponentHandler(&host) == Steinberg::kResultOk);
    auto* view = dynamic_cast<format::vst3::ContractPlugView*>(
        vst3.createView(Steinberg::Vst::ViewType::kEditor));
    REQUIRE(view != nullptr);
    REQUIRE(view->isPlatformTypeSupported(Steinberg::kPlatformTypeX11EmbedWindowID) ==
            Steinberg::kResultTrue);
    REQUIRE(view->setFrame(&frame) == Steinberg::kResultTrue);
    REQUIRE(view->attached(reinterpret_cast<void*>(fixture.window.id()),
                           Steinberg::kPlatformTypeX11EmbedWindowID) == Steinberg::kResultTrue);

    Vst3Bytes saved;
    bool closed = false;
    HostSide side;
    side.format = "VST3";
    side.loop = &fixture.loop;
    side.window = &fixture.window;
    side.set_parameter = [&](double value) { vst3.setParamNormalized(kGain, value); };
    side.save_state = [&] { REQUIRE(vst3.getState(&saved) == Steinberg::kResultOk); };
    side.restore_state = [&] {
        saved.at = 0;
        return vst3.setState(&saved) == Steinberg::kResultOk;
    };
    side.resize = [&](int w, int h) {
        fixture.window.resize(w, h);
        Steinberg::ViewRect rect(0, 0, w, h);
        CHECK(view->onSize(&rect) == Steinberg::kResultTrue);
    };
    side.set_visible = [&](bool visible) {
        fixture.window.set_mapped(visible);
        return true;
    };
    side.heard = [&] { return host.heard; };
    side.close_on_next_edit = [&] {
        host.on_edit = [&] {
            CHECK(view->removed() == Steinberg::kResultOk);
            closed = true;
        };
    };
    side.closed = [&] { return closed; };
    run_session(side);

    if (!closed)
        view->removed();
    CHECK(view->setFrame(nullptr) == Steinberg::kResultTrue);
    CHECK(fixture.loop.empty());
    view->release();
    vst3.terminate();
}
