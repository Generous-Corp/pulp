// Non-Apple PluginViewHost factory registration + headless capture proof
// (#3329 Win/Linux parity). On Windows/Linux the platform host registers itself
// via register_platform_plugin_view_host(), so PluginViewHost::create() returns
// a real host without the caller installing a factory. Even with no display
// server (headless CI VM), the host degrades to a capture-only mode whose
// capture_back_buffer_png() still produces a valid frame via Skia raster.
//
// This test is built only on a non-Apple build that has a native platform host
// (PULP_TEST_HAS_PLATFORM_PLUGIN_VIEW_HOST, set from CMake). Apple has built-in
// NSView/UIView hosts and a different capture contract, so it is excluded.

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <pulp/view/drag_drop.hpp>
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/theme.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/widgets.hpp>

#if defined(PULP_TEST_HAS_X11)
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <pulp/view/ui_components.hpp>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#endif

#if defined(_WIN32)
// WIN32_LEAN_AND_MEAN + NOMINMAX guarded before <windows.h> (SendMessageW,
// WM_SIZE, MAKELPARAM, GetClientRect).
#include <cstdint>
#include <pulp/platform/win32_sane.hpp>
#include <utility>
#include <vector>
#endif

using namespace pulp::view;

TEST_CASE("register_platform_plugin_view_host installs a factory",
          "[view][plugin-view-host][factory]") {
    register_platform_plugin_view_host();
    REQUIRE(PluginViewHost::has_factory());
}

TEST_CASE("PluginViewHost::create returns a native host with headless capture",
          "[view][plugin-view-host][create]") {
    View root;
    root.set_theme(Theme::dark());
    auto knob = std::make_unique<Knob>();
    knob->set_bounds({8, 8, 48, 48});
    knob->set_value(0.5f);
    root.add_child(std::move(knob));

    PluginViewHost::Options opts;
    opts.size = {64, 64};
    opts.use_gpu = true; // host falls back to raster capture if GPU/display absent
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);

    auto size = host->get_size();
    REQUIRE(size.width == 64);
    REQUIRE(size.height == 64);

    // Headless capture must yield a valid PNG even with no display server /
    // no GPU — the deterministic frame the foreign-host embed smoke relies on.
    auto png = host->capture_back_buffer_png();
    REQUIRE_FALSE(png.empty());
    REQUIRE(png.size() > 8);
    REQUIRE(png[0] == 0x89); // PNG magic
    REQUIRE(png[1] == 'P');
}

#if defined(PULP_TEST_HAS_X11)

namespace {

// A display, or a skip, or a failure. With no display these cases cannot run
// and a bare return would record a pass, so they SKIP. Where the build wires
// them through xvfb-run (test/cmake/script_canvas_render_tests.cmake), it
// also sets PULP_TEST_REQUIRE_X11_DISPLAY, and a missing display there means
// the wiring broke: that fails instead of skipping.
Display* open_test_display(const char* what) {
    Display* display = XOpenDisplay(nullptr);
    if (!display) {
        const char* required = std::getenv("PULP_TEST_REQUIRE_X11_DISPLAY");
        if (required && *required == '1')
            FAIL("no X display although this build runs X11 tests under xvfb-run");
        SKIP(std::string("no X display (run under xvfb-run): ") + what + " skipped");
    }
    return display;
}

} // namespace

TEST_CASE("X11 plugin host routes pointer input through nested editor windows",
          "[view][plugin-view-host][input][linux]") {
    Display* daw = open_test_display("nested pointer routing");

    class InputProbe final : public View {
      public:
        bool wants_mouse_input() const override {
            return true;
        }
        void on_mouse_event(const MouseEvent& event) override {
            events.push_back(event);
        }
        std::vector<MouseEvent> events;
    };

    View root;
    root.set_bounds({0, 0, 200, 150});
    auto probe_owned = std::make_unique<InputProbe>();
    auto* probe = probe_owned.get();
    probe->set_bounds({0, 0, 200, 150});
    probe->flex().flex_grow = 1.0f;
    root.add_child(std::move(probe_owned));
    register_platform_plugin_view_host();

    PluginViewHost::Options opts;
    opts.size = {200, 150};
    opts.use_gpu = false;
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host);

    const Window x_root = DefaultRootWindow(daw);
    const Window outer = XCreateSimpleWindow(daw, x_root, 20, 20, 260, 210, 0, 0, 0);
    const Window inner = XCreateSimpleWindow(daw, outer, 15, 10, 220, 170, 0, 0, 0);
    XMapWindow(daw, outer);
    XMapWindow(daw, inner);
    XSync(daw, False);
    host->attach_to_parent(reinterpret_cast<void*>(static_cast<uintptr_t>(inner)));
    const Window child = static_cast<Window>(reinterpret_cast<uintptr_t>(host->native_handle()));
    REQUIRE(child != 0);

    bool viewable = false;
    for (int i = 0; i < 200 && !viewable; ++i) {
        XWindowAttributes attrs{};
        viewable = XGetWindowAttributes(daw, child, &attrs) && attrs.map_state == IsViewable;
        if (!viewable) {
            host->pump_x_events();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    REQUIRE(viewable);

    auto send_button = [&](int type, int x, int y, unsigned state = 0) {
        XEvent event{};
        event.xbutton.type = type;
        event.xbutton.display = daw;
        event.xbutton.window = child;
        event.xbutton.root = x_root;
        event.xbutton.button = Button1;
        event.xbutton.x = x;
        event.xbutton.y = y;
        event.xbutton.state = state;
        event.xbutton.same_screen = True;
        REQUIRE(XSendEvent(daw, child, False,
                           type == ButtonPress ? ButtonPressMask : ButtonReleaseMask, &event));
        XSync(daw, False);
    };
    auto send_motion = [&](int x, int y, unsigned state) {
        XEvent event{};
        event.xmotion.type = MotionNotify;
        event.xmotion.display = daw;
        event.xmotion.window = child;
        event.xmotion.root = x_root;
        event.xmotion.x = x;
        event.xmotion.y = y;
        event.xmotion.state = state;
        event.xmotion.same_screen = True;
        REQUIRE(XSendEvent(daw, child, False, PointerMotionMask, &event));
        XSync(daw, False);
    };
    auto pump_until = [&](size_t count) {
        for (int i = 0; i < 100 && probe->events.size() < count; ++i) {
            host->pump_x_events();
            if (probe->events.size() < count)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(probe->events.size() >= count);
    };

    send_button(ButtonPress, 30, 40, ShiftMask);
    pump_until(1);
    CHECK(probe->events.front().phase == MousePhase::press);
    // X events use physical pixels; the editor receives logical coordinates.
    // Xvfb's reported DPI need not be exactly 96 even with -dpi 96.
    const float input_scale = host->scale_factor();
    REQUIRE(input_scale > 0.0f);
    CHECK(probe->events.front().position.x == 30.0f / input_scale);
    CHECK(probe->events.front().position.y == 40.0f / input_scale);
    CHECK(probe->events.front().modifiers == kModShift);

    // The motion is outside the child; XGrabPointer must keep it routed to the
    // host while the nested DAW wrapper remains the native parent.
    send_motion(-20, 60, Button1Mask | ControlMask);
    pump_until(2);
    CHECK(probe->events.back().phase == MousePhase::drag);
    CHECK(probe->events.back().position.x == -20.0f / input_scale);
    CHECK(probe->events.back().position.y == 60.0f / input_scale);
    CHECK(probe->events.back().modifiers == kModCtrl);

    send_button(ButtonRelease, -20, 60, Button1Mask);
    pump_until(3);
    CHECK(probe->events.back().phase == MousePhase::release);

    host->detach();
    XDestroyWindow(daw, inner);
    XDestroyWindow(daw, outer);
    XCloseDisplay(daw);
}

// ── XDND synthetic-source handshake (Linux X11 target, #3645) ────────────────
//
// The X11 plugin host advertises an XDND target on its child window and runs the
// XdndEnter / XdndPosition / XdndDrop protocol in pump_x_events(), routing the
// resolved payload into the shared dispatch core (dispatch_drop). This test acts
// as an XDND *source* from a second X connection: it owns the XdndSelection with
// a `text/uri-list` payload, sends the protocol ClientMessages to the host's
// child window, services the host's XConvertSelection (SelectionRequest), and
// asserts the host fired dispatch_drop with the expected path AND sent back an
// XdndFinished. Requires a display server (xvfb-run); skips cleanly otherwise.

namespace {

// A DropReceiver that records the last accepted drop so the test can assert the
// host routed the XDND payload through the dispatch core.
class RecordingDropZone : public pulp::view::View, public pulp::view::DropReceiver {
  public:
    void on_mouse_down(pulp::view::Point point) override {
        ++pointer_downs;
        last_pointer = point;
    }
    void on_mouse_drag(pulp::view::Point point) override {
        ++pointer_drags;
        last_pointer = point;
    }
    void on_mouse_up(pulp::view::Point point) override {
        ++pointer_ups;
        last_pointer = point;
    }
    bool accept_drop(const pulp::view::DropData& data, pulp::view::Point point) override {
        last = data;
        last_point = point;
        drops += 1;
        return true; // consume
    }
    pulp::view::DropData last;
    pulp::view::Point last_point{};
    pulp::view::Point last_pointer{};
    int pointer_downs = 0;
    int pointer_drags = 0;
    int pointer_ups = 0;
    int drops = 0;
};

void send_client_message(Display* dpy, Window target, Window source, Atom type, long d0, long d1,
                         long d2, long d3, long d4) {
    XEvent ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.display = dpy;
    ev.xclient.window = target;
    ev.xclient.message_type = type;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = source ? static_cast<long>(source) : d0;
    ev.xclient.data.l[1] = d1;
    ev.xclient.data.l[2] = d2;
    ev.xclient.data.l[3] = d3;
    ev.xclient.data.l[4] = d4;
    XSendEvent(dpy, target, False, NoEventMask, &ev);
    XFlush(dpy);
}

void send_pointer_event(Display* dpy, Window target, int type, int x, int y,
                        unsigned button = Button1) {
    XEvent ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.xbutton.display = dpy;
    ev.xbutton.window = target;
    ev.xbutton.root = DefaultRootWindow(dpy);
    ev.xbutton.subwindow = None;
    ev.xbutton.time = CurrentTime;
    ev.xbutton.x = x;
    ev.xbutton.y = y;
    ev.xbutton.state = type == MotionNotify ? Button1Mask : 0;
    ev.xbutton.button = button;
    ev.xbutton.same_screen = True;
    const long mask = type == MotionNotify
                          ? PointerMotionMask
                          : (type == ButtonPress ? ButtonPressMask : ButtonReleaseMask);
    XSendEvent(dpy, target, False, mask, &ev);
    XSync(dpy, False);
}

} // namespace

TEST_CASE("X11 plugin host runs the XDND target handshake into dispatch_drop",
          "[view][plugin-view-host][xdnd][linux]") {
    Display* src = open_test_display("XDND handshake");

    // Build the host with a recording drop zone covering the whole surface.
    // The host re-runs a Yoga layout pass on every paint (attach_to_parent ->
    // repaint -> paint_scene -> layout_children), so a manually-set bounds on a
    // child does NOT survive — a default flex child with no sizing collapses to
    // zero on the main axis. Give the zone flex_grow:1 so Yoga sizes it to fill
    // the root's 200x150; otherwise the drop point hit-tests the (zero-height)
    // zone, misses it, and dispatch_drop never reaches the receiver.
    pulp::view::View root;
    root.set_bounds({0, 0, 200, 150});
    auto zone_owned = std::make_unique<RecordingDropZone>();
    RecordingDropZone* zone = zone_owned.get();
    zone->set_bounds({0, 0, 200, 150});
    zone->flex().flex_grow = 1.0f; // fill the root's column main axis after layout
    root.add_child(std::move(zone_owned));

    pulp::view::register_platform_plugin_view_host();
    pulp::view::PluginViewHost::Options opts;
    opts.size = {200, 150};
    opts.use_gpu = false;
    auto host = pulp::view::PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);

    // Parent the child below two nested X11 windows. Pointer events are
    // child-local while XDND positions are root-relative; this topology catches
    // accidental parent-space mixing.
    Window x_root = DefaultRootWindow(src);
    Window outer = XCreateSimpleWindow(src, x_root, 17, 23, 300, 250, 0, 0, 0);
    Window inner = XCreateSimpleWindow(src, outer, 11, 13, 240, 190, 0, 0, 0);
    XMapWindow(src, outer);
    XMapWindow(src, inner);
    // The host reparents from another connection; flushing does not establish
    // that the server has created these parent windows yet.
    XSync(src, False);
    host->attach_to_parent(reinterpret_cast<void*>(static_cast<uintptr_t>(inner)));
    Window child = static_cast<Window>(reinterpret_cast<uintptr_t>(host->native_handle()));
    REQUIRE(child != 0);

    host->set_scale_factor(1.0f);
    auto pump_until = [&](int expected, const int& observed) {
        for (int i = 0; i < 100 && observed < expected; ++i) {
            host->pump_x_events();
            if (observed < expected)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(observed == expected);
    };
    constexpr int child_local_x = 40;
    constexpr int child_local_y = 30;
    send_pointer_event(src, child, ButtonPress, child_local_x, child_local_y);
    pump_until(1, zone->pointer_downs);
    send_pointer_event(src, child, MotionNotify, child_local_x + 15, child_local_y + 5);
    pump_until(1, zone->pointer_drags);
    send_pointer_event(src, child, ButtonRelease, child_local_x + 15, child_local_y + 5);
    pump_until(1, zone->pointer_ups);
    CHECK(zone->pointer_downs == 1);
    CHECK(zone->pointer_drags == 1);
    CHECK(zone->pointer_ups == 1);
    CHECK(zone->last_pointer.x == static_cast<float>(child_local_x + 15));
    CHECK(zone->last_pointer.y == static_cast<float>(child_local_y + 5));

    int child_root_x = 0;
    int child_root_y = 0;
    Window translated_child = 0;
    REQUIRE(XTranslateCoordinates(src, child, x_root, 0, 0, &child_root_x, &child_root_y,
                                  &translated_child));

    // Verify the host advertised XdndAware on the child window.
    Atom xa_aware = XInternAtom(src, "XdndAware", False);
    {
        Atom actual = 0;
        int fmt = 0;
        unsigned long n = 0, after = 0;
        unsigned char* prop = nullptr;
        // Poll briefly: the host sets the property on its own connection.
        int version = 0;
        for (int i = 0; i < 50 && version == 0; ++i) {
            if (XGetWindowProperty(src, child, xa_aware, 0, 1, False, XA_ATOM, &actual, &fmt, &n,
                                   &after, &prop) == Success &&
                prop && n >= 1) {
                version = static_cast<int>(reinterpret_cast<unsigned long*>(prop)[0]);
            }
            if (prop) {
                XFree(prop);
                prop = nullptr;
            }
            if (version == 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(version >= 5);
    }

    // Source window that owns the XdndSelection and carries the uri-list.
    Window source = XCreateSimpleWindow(src, x_root, 0, 0, 1, 1, 0, 0, 0);
    Atom xa_selection = XInternAtom(src, "XdndSelection", False);
    Atom xa_uri_list = XInternAtom(src, "text/uri-list", False);
    Atom xa_enter = XInternAtom(src, "XdndEnter", False);
    Atom xa_position = XInternAtom(src, "XdndPosition", False);
    Atom xa_drop = XInternAtom(src, "XdndDrop", False);
    Atom xa_status = XInternAtom(src, "XdndStatus", False);
    Atom xa_finished = XInternAtom(src, "XdndFinished", False);
    const std::string payload = "file:///tmp/dropped%20sample.wav\r\n";

    XSetSelectionOwner(src, xa_selection, source, CurrentTime);
    REQUIRE(XGetSelectionOwner(src, xa_selection) == source);

    // XdndEnter: version 5 in the top byte of data.l[1], single inline type.
    send_client_message(src, child, source, xa_enter, 0, (5L << 24), static_cast<long>(xa_uri_list),
                        0, 0);
    // XdndPosition is root-space. Add the child origin so the host must
    // subtract both nested-window offsets before dispatching (40,30) locally.
    const long root_x = child_root_x + child_local_x;
    const long root_y = child_root_y + child_local_y;
    send_client_message(src, child, source, xa_position, 0, 0, (root_x << 16) | root_y, CurrentTime,
                        static_cast<long>(XInternAtom(src, "XdndActionCopy", False)));

    // Drive the host until it replies XdndStatus (accept) for the position.
    bool got_status = false;
    auto pump_both = [&](int rounds) {
        for (int i = 0; i < rounds; ++i) {
            host->pump_x_events();
            while (XPending(src) > 0) {
                XEvent ev;
                XNextEvent(src, &ev);
                if (ev.type == ClientMessage && ev.xclient.message_type == xa_status &&
                    (ev.xclient.data.l[1] & 1)) {
                    got_status = true;
                } else if (ev.type == ClientMessage && ev.xclient.message_type == xa_finished) {
                    // recorded below
                } else if (ev.type == SelectionRequest) {
                    // Service the host's XConvertSelection: write the payload to
                    // the requested property, then notify.
                    XSelectionRequestEvent& rq = ev.xselectionrequest;
                    XChangeProperty(src, rq.requestor, rq.property, rq.target, 8, PropModeReplace,
                                    reinterpret_cast<const unsigned char*>(payload.data()),
                                    static_cast<int>(payload.size()));
                    XEvent note;
                    std::memset(&note, 0, sizeof(note));
                    note.xselection.type = SelectionNotify;
                    note.xselection.requestor = rq.requestor;
                    note.xselection.selection = rq.selection;
                    note.xselection.target = rq.target;
                    note.xselection.property = rq.property;
                    note.xselection.time = rq.time;
                    XSendEvent(src, rq.requestor, False, NoEventMask, &note);
                    XFlush(src);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    pump_both(40);
    CHECK(got_status);

    // XdndDrop: triggers the host's XConvertSelection. data.l[2] is the time.
    bool got_finished = false;
    send_client_message(src, child, source, xa_drop, 0, 0, CurrentTime, 0, 0);
    for (int i = 0; i < 60 && zone->drops == 0; ++i) {
        host->pump_x_events();
        while (XPending(src) > 0) {
            XEvent ev;
            XNextEvent(src, &ev);
            if (ev.type == SelectionRequest) {
                XSelectionRequestEvent& rq = ev.xselectionrequest;
                XChangeProperty(src, rq.requestor, rq.property, rq.target, 8, PropModeReplace,
                                reinterpret_cast<const unsigned char*>(payload.data()),
                                static_cast<int>(payload.size()));
                XEvent note;
                std::memset(&note, 0, sizeof(note));
                note.xselection.type = SelectionNotify;
                note.xselection.requestor = rq.requestor;
                note.xselection.selection = rq.selection;
                note.xselection.target = rq.target;
                note.xselection.property = rq.property;
                note.xselection.time = rq.time;
                XSendEvent(src, rq.requestor, False, NoEventMask, &note);
                XFlush(src);
            } else if (ev.type == ClientMessage && ev.xclient.message_type == xa_finished) {
                got_finished = true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // Drain any trailing XdndFinished.
    for (int i = 0; i < 20 && !got_finished; ++i) {
        host->pump_x_events();
        while (XPending(src) > 0) {
            XEvent ev;
            XNextEvent(src, &ev);
            if (ev.type == ClientMessage && ev.xclient.message_type == xa_finished)
                got_finished = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    REQUIRE(zone->drops == 1);
    REQUIRE(zone->last.type == pulp::view::DropData::Type::files);
    REQUIRE(zone->last.file_paths.size() == 1);
    CHECK(zone->last.file_paths[0] == "/tmp/dropped sample.wav");
    CHECK(zone->last_point.x == static_cast<float>(child_local_x));
    CHECK(zone->last_point.y == static_cast<float>(child_local_y));
    CHECK(got_finished);

    host.reset();
    XDestroyWindow(src, inner);
    XDestroyWindow(src, outer);
    XDestroyWindow(src, source);
    XCloseDisplay(src);
}

// A DAW resizes the embedded editor with XResizeWindow on its own X
// connection and never calls set_size(). The ConfigureNotify on the editor's
// child window is the only signal, and pump_x_events() must act on it: until
// it does the surfaces stay at the old size and the swapchain scales that
// size onto the window every frame.
TEST_CASE("X11 plugin host follows a resize the host applied to its window",
          "[view][plugin-view-host][resize][linux]") {
    Display* daw = open_test_display("ConfigureNotify check");
    pulp::view::View root;
    pulp::view::register_platform_plugin_view_host();
    pulp::view::PluginViewHost::Options opts;
    opts.size = {200, 150};
    opts.use_gpu = false;
    auto host = pulp::view::PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    host->set_scale_factor(1.0f); // the desktop's Xft.dpi is not under test
    host->attach_to_parent(reinterpret_cast<void*>(static_cast<uintptr_t>(DefaultRootWindow(daw))));
    Window child = static_cast<Window>(reinterpret_cast<uintptr_t>(host->native_handle()));
    REQUIRE(child != 0);
    // The X server orders requests within one connection, not across two. The
    // attach's own XResizeWindow and XMapWindow went out on the editor's
    // connection; until the server has processed them, a resize from the DAW
    // connection can land first and be undone by the attach. The window turning
    // viewable proves the attach's requests, the resize before the map
    // included, are done. Running out of time is a failure, not a reason to
    // carry on into the race this wait exists to avoid. The budget is 5 s:
    // xvfb on a loaded CI runner can be slow, and a passing run stops at the
    // first poll that sees the window.
    bool viewable = false;
    for (int i = 0; i < 1000 && !viewable; ++i) {
        XWindowAttributes attrs{};
        viewable = XGetWindowAttributes(daw, child, &attrs) && attrs.map_state == IsViewable;
        if (!viewable) {
            host->pump_x_events();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    REQUIRE(viewable);
    host->pump_x_events(); // drain the attach's own events

    std::vector<std::pair<uint32_t, uint32_t>> notified;
    host->set_resize_callback([&](uint32_t w, uint32_t h) { notified.emplace_back(w, h); });

    // A drag: several sizes land before the editor's next pump.
    for (unsigned i = 1; i <= 5; ++i)
        XResizeWindow(daw, child, 300 + i, 220);
    XSync(daw, False);
    for (int i = 0; i < 100 && host->get_size().width != 305; ++i) {
        host->pump_x_events();
        if (host->get_size().width != 305)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(host->get_size().width == 305);
    CHECK(host->get_size().height == 220);
    REQUIRE_FALSE(notified.empty());
    CHECK(notified.back() == std::make_pair(305u, 220u));
    const auto calls = notified.size();

    // The frame is the window's new size.
    const auto png = host->capture_back_buffer_png();
    REQUIRE(png.size() >= 24);
    auto be32 = [&](size_t at) {
        return (uint32_t(png[at]) << 24) | (uint32_t(png[at + 1]) << 16) |
               (uint32_t(png[at + 2]) << 8) | uint32_t(png[at + 3]);
    };
    CHECK(be32(16) == 305u);
    CHECK(be32(20) == 220u);

    // The editor's own set_size() echoes back as a ConfigureNotify at the size
    // it set; that is not a host resize and notifies nothing.
    host->set_size(320, 240);
    XSync(daw, False);
    for (int i = 0; i < 20; ++i) {
        host->pump_x_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(notified.size() == calls);
    CHECK(host->get_size().width == 320);

    host.reset();
    XCloseDisplay(daw);
}

// The window is physical pixels and the public size logical: a window left at
// the logical size shows a 900x600 frame through a 600x400 hole at 150%.
TEST_CASE("X11 plugin host sizes its window in physical pixels",
          "[view][plugin-view-host][resize][hidpi][linux]") {
    Display* daw = open_test_display("physical window size check");
    setenv("PULP_TEST_X11_HOST_CPU_ONLY", "1", 1);
    pulp::view::View root;
    pulp::view::register_platform_plugin_view_host();
    pulp::view::PluginViewHost::Options opts;
    opts.size = {640, 480};
    opts.use_gpu = false;
    auto host = pulp::view::PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    const Window child = static_cast<Window>(reinterpret_cast<uintptr_t>(host->native_handle()));
    REQUIRE(child != 0);
    int notified = 0;
    host->set_resize_callback([&](uint32_t, uint32_t) { ++notified; });

    const auto window_is = [&](unsigned want_w, unsigned want_h) {
        unsigned int w = 0, h = 0, border = 0, depth = 0;
        for (int i = 0; i < 200; ++i) {
            host->pump_x_events();
            Window root_return = 0;
            int x = 0, y = 0;
            XGetGeometry(daw, child, &root_return, &x, &y, &w, &h, &border, &depth);
            if (w == want_w && h == want_h)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(w == want_w);
        CHECK(h == want_h);
    };
    const auto frame_is = [&](uint32_t w, uint32_t h) {
        const auto png = host->capture_back_buffer_png();
        REQUIRE(png.size() >= 24);
        const auto be32 = [&](size_t at) {
            return (uint32_t(png[at]) << 24) | (uint32_t(png[at + 1]) << 16) |
                   (uint32_t(png[at + 2]) << 8) | uint32_t(png[at + 3]);
        };
        CHECK(be32(16) == w);
        CHECK(be32(20) == h);
    };

    for (const float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        CAPTURE(scale);
        host->set_scale_factor(scale);
        host->set_size(600, 400);
        window_is(static_cast<unsigned>(600 * scale), static_cast<unsigned>(400 * scale));
        frame_is(static_cast<uint32_t>(600 * scale), static_cast<uint32_t>(400 * scale));
        CHECK(host->get_size().width == 600);
        CHECK(host->get_size().height == 400);
        CHECK(notified == 0);
    }
    // A new scale alone resizes the window, and attaching keeps it.
    host->set_scale_factor(1.5f);
    window_is(900, 600);
    host->attach_to_parent(reinterpret_cast<void*>(static_cast<uintptr_t>(DefaultRootWindow(daw))));
    window_is(900, 600);
    CHECK(notified == 0);

    // The DAW's own size is physical too. 1001 and 1000 px are both 667
    // logical: the frame follows each, the processor hears of one.
    XResizeWindow(daw, child, 1001, 751);
    XSync(daw, False);
    window_is(1001, 751);
    for (int i = 0; i < 200 && host->get_size().width != 667; ++i) {
        host->pump_x_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(host->get_size().width == 667);
    CHECK(host->get_size().height == 501);
    CHECK(notified == 1);
    frame_is(1001, 751);
    XResizeWindow(daw, child, 1000, 751);
    XSync(daw, False);
    window_is(1000, 751);
    for (int i = 0; i < 20; ++i) {
        host->pump_x_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(notified == 1);
    frame_is(1000, 751);

    host.reset();
    unsetenv("PULP_TEST_X11_HOST_CPU_ONLY");
    XCloseDisplay(daw);
}

// set_size() only flushes its XResizeWindow, so the ConfigureNotify of an
// earlier size can still be queued when the next set_size() drains events.
// That stale echo must not put the editor back to the earlier size. The DAW's
// connection makes it deterministic: a ConfigureNotify it sends and syncs
// reaches the editor with a serial older than the editor's next request, and
// holding a server grab while that set_size() drains keeps the real echo of
// the new size from arriving in the same drain and masking the revert.
// Nothing the editor does under the grab may wait on the server, or the case
// deadlocks: it runs CPU-only (PULP_TEST_X11_HOST_CPU_ONLY, because the GPU
// surfaces make X round trips on resize and paint) and stays unattached (an
// attached raster editor would write its frame).
TEST_CASE("X11 plugin host ignores a stale echo of an earlier resize",
          "[view][plugin-view-host][resize][linux]") {
    Display* daw = open_test_display("stale ConfigureNotify check");
    setenv("PULP_TEST_X11_HOST_CPU_ONLY", "1", 1);
    pulp::view::View root;
    pulp::view::register_platform_plugin_view_host();
    pulp::view::PluginViewHost::Options opts;
    opts.size = {200, 150};
    opts.use_gpu = false;
    auto host = pulp::view::PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    Window child = static_cast<Window>(reinterpret_cast<uintptr_t>(host->native_handle()));
    REQUIRE(child != 0);
    host->set_size(300, 220);
    XSync(daw, False);
    for (int i = 0; i < 20; ++i) {
        host->pump_x_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(host->get_size().width == 300);

    std::vector<std::pair<uint32_t, uint32_t>> notified;
    host->set_resize_callback([&](uint32_t w, uint32_t h) { notified.emplace_back(w, h); });

    // The echo of the 300 x 220 resize, queued before the next set_size().
    XEvent echo{};
    echo.xconfigure.type = ConfigureNotify;
    echo.xconfigure.display = daw;
    echo.xconfigure.event = child;
    echo.xconfigure.window = child;
    echo.xconfigure.width = 300;
    echo.xconfigure.height = 220;
    REQUIRE(XSendEvent(daw, child, False, StructureNotifyMask, &echo) != 0);
    XSync(daw, False);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    XGrabServer(daw);
    XSync(daw, False);
    host->set_size(400, 260); // drains the stale echo; its own echo waits
    XUngrabServer(daw);
    XSync(daw, False);
    for (int i = 0; i < 20; ++i) {
        host->pump_x_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(host->get_size().width == 400);
    CHECK(host->get_size().height == 260);
    CHECK(notified.empty());
    Window root_return = 0;
    int x = 0, y = 0;
    unsigned int w = 0, h = 0, border = 0, depth = 0;
    REQUIRE(XGetGeometry(daw, child, &root_return, &x, &y, &w, &h, &border, &depth) != 0);
    CHECK(w == 400u);
    CHECK(h == 260u);

    host.reset();
    unsetenv("PULP_TEST_X11_HOST_CPU_ONLY");
    XCloseDisplay(daw);
}

TEST_CASE("X11 popup keyboard navigation restores DAW focus and forwards transport",
          "[view][plugin-view-host][input][keyboard][linux]") {
    // This fixture proves X input/focus, including on Xvfb servers without
    // Vulkan presentation. GPU rendering has separate host coverage.
    struct CpuOnly {
        std::string previous;
        bool had_previous = false;
        CpuOnly() {
            if (const char* value = std::getenv("PULP_TEST_X11_HOST_CPU_ONLY")) {
                had_previous = true;
                previous = value;
            }
            setenv("PULP_TEST_X11_HOST_CPU_ONLY", "1", 1);
        }
        ~CpuOnly() {
            if (had_previous)
                setenv("PULP_TEST_X11_HOST_CPU_ONLY", previous.c_str(), 1);
            else
                unsetenv("PULP_TEST_X11_HOST_CPU_ONLY");
        }
    } cpu_only;
    for (const float scale : {1.0f, 2.0f}) {
        CAPTURE(scale);
        Display* daw = open_test_display("popup keyboard routing");
        class FixedRoot : public View {
            void layout_children() override {}
        } root;
        root.set_bounds({0, 0, 400, 300});
        auto owned = std::make_unique<ComboBox>();
        auto* combo = owned.get();
        combo->set_bounds({20, 20, 120, 30});
        combo->set_items({"One", "Two", "Three"});
        root.add_child(std::move(owned));
        register_platform_plugin_view_host();
        PluginViewHost::Options options;
        options.size = {400, 300};
        options.use_gpu = false;
        auto host = PluginViewHost::create(root, options);
        REQUIRE(host);
        host->set_scale_factor(scale); // deliberate scale; pointer coords are physical
        const Window outer =
            XCreateSimpleWindow(daw, DefaultRootWindow(daw), 0, 0, 400, 300, 0, 0, 0);
        XSelectInput(daw, outer, KeyPressMask | KeyReleaseMask);
        XMapWindow(daw, outer);
        XSync(daw, False);
        host->attach_to_parent(reinterpret_cast<void*>(static_cast<uintptr_t>(outer)));
        const Window child =
            static_cast<Window>(reinterpret_cast<uintptr_t>(host->native_handle()));
        XSync(daw, False);
        XSetInputFocus(daw, outer, RevertToParent, CurrentTime);
        XSync(daw, False);
        auto pump_until = [&](auto predicate) {
            for (int i = 0; i < 100 && !predicate(); ++i) {
                host->pump_x_events();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            REQUIRE(predicate());
        };
        auto click = [&] {
            for (int type : {ButtonPress, ButtonRelease}) {
                XEvent event{};
                event.xbutton.type = type;
                event.xbutton.display = daw;
                event.xbutton.window = child;
                event.xbutton.root = DefaultRootWindow(daw);
                event.xbutton.button = Button1;
                event.xbutton.x = static_cast<int>(40 * scale);
                event.xbutton.y = static_cast<int>(35 * scale);
                event.xbutton.same_screen = True;
                REQUIRE(XSendEvent(daw, child, False,
                                   type == ButtonPress ? ButtonPressMask : ButtonReleaseMask,
                                   &event));
            }
            XSync(daw, False);
        };
        auto key = [&](KeySym symbol) {
            XEvent event{};
            event.xkey.type = KeyPress;
            event.xkey.display = daw;
            event.xkey.window = child;
            event.xkey.root = DefaultRootWindow(daw);
            event.xkey.keycode = XKeysymToKeycode(daw, symbol);
            event.xkey.same_screen = True;
            REQUIRE(XSendEvent(daw, child, False, KeyPressMask, &event));
            XSync(daw, False);
        };
        INFO("combo bounds " << combo->bounds().x << "," << combo->bounds().y << ","
                             << combo->bounds().width << "," << combo->bounds().height);
        INFO("root hit " << (root.hit_test({40, 35}) == combo));
        click();
        pump_until([&] { return combo->is_open(); });
        Window focus = None;
        int revert = 0;
        XGetInputFocus(daw, &focus, &revert);
        REQUIRE(focus == child);
        key(XK_Down);
        pump_until([&] { return combo->hovered_index() == 1; });
        key(XK_Return);
        pump_until([&] { return !combo->is_open(); });
        CHECK(combo->selected() == 1);
        XGetInputFocus(daw, &focus, &revert);
        CHECK(focus == outer);
        click();
        pump_until([&] { return combo->is_open(); });
        key(XK_space);
        pump_until([&] {
            XSync(daw, False);
            return XPending(daw) > 0;
        });
        XEvent forwarded{};
        XNextEvent(daw, &forwarded);
        CHECK(forwarded.type == KeyPress);
        CHECK(forwarded.xkey.window == outer);
        CHECK(XLookupKeysym(&forwarded.xkey, 0) == XK_space);
        REQUIRE(combo->is_open());
        key(XK_Escape);
        pump_until([&] { return !combo->is_open(); });
        CHECK(combo->selected() == 1);
        XGetInputFocus(daw, &focus, &revert);
        CHECK(focus == outer);
        click();
        pump_until([&] { return combo->is_open(); });
        XSetInputFocus(daw, outer, RevertToParent, CurrentTime);
        XSync(daw, False);
        pump_until([&] { return !combo->is_open(); });
        CHECK(combo->selected() == 1);
        // DAW already focused the editor window: nothing to borrow or restore,
        // but an open popup must still receive its navigation keys.
        XSetInputFocus(daw, child, RevertToParent, CurrentTime);
        XSync(daw, False);
        click();
        pump_until([&] { return combo->is_open(); });
        key(XK_Down);
        pump_until([&] { return combo->hovered_index() == 2; });
        key(XK_Escape);
        pump_until([&] { return !combo->is_open(); });
        XGetInputFocus(daw, &focus, &revert);
        CHECK(focus == child);
        host.reset();
        XDestroyWindow(daw, outer);
        XCloseDisplay(daw);
    }
}

#endif // PULP_TEST_HAS_X11

#if defined(_WIN32)

TEST_CASE("Windows plugin host sizes its HWND in physical pixels",
          "[view][plugin-view-host][resize][hidpi][windows]") {
    View root;
    struct ParentWindow {
        HWND hwnd = CreateWindowExW(0, L"STATIC", L"Pulp DPI test", WS_POPUP, 0, 0, 1200, 900,
                                    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ~ParentWindow() {
            if (hwnd)
                DestroyWindow(hwnd);
        }
    } parent;
    REQUIRE(parent.hwnd != nullptr);
    register_platform_plugin_view_host();
    PluginViewHost::Options opts;
    opts.size = {640, 480};
    opts.use_gpu = false; // native geometry must work without an adapter
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    auto hwnd = static_cast<HWND>(host->native_handle());
    REQUIRE(hwnd != nullptr);
    int notified = 0;
    host->set_resize_callback([&](uint32_t, uint32_t) { ++notified; });

    for (float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        CAPTURE(scale);
        host->set_scale_factor(scale);
        host->set_size(600, 400);
        RECT client{};
        REQUIRE(GetClientRect(hwnd, &client));
        CHECK(client.right - client.left == static_cast<LONG>(600 * scale));
        CHECK(client.bottom - client.top == static_cast<LONG>(400 * scale));
        CHECK(host->get_size().width == 600);
        CHECK(host->get_size().height == 400);
        CHECK(notified == 0); // self-driven WM_SIZE must remain suppressed
    }

    // Reparenting must preserve that physical size rather than reverting to
    // logical dimensions before the first DAW frame.
    host->set_scale_factor(1.5f);
    host->set_size(600, 400);
    REQUIRE(host->try_attach_to_parent(parent.hwnd));
    RECT attached{};
    REQUIRE(GetClientRect(hwnd, &attached));
    CHECK(attached.right - attached.left == 900);
    CHECK(attached.bottom - attached.top == 600);
    CHECK(host->get_size().width == 600);
    CHECK(host->get_size().height == 400);
    CHECK(notified == 0);
}

// ── Windows editor WM_SIZE reconcile (host-driven resize) ────────────────────
//
// A DAW resizes the editor container, which resizes our child HWND and posts
// WM_SIZE. The host must convert the physical client size to logical units,
// update get_size(), resize its surfaces, and fire the resize callback — the
// Windows analogue of the macOS -setFrameSize: -> on_native_frame_changed path.
// This test drives WM_SIZE directly via SendMessage (a synchronous, same-thread
// wndproc call — no DAW needed) and asserts the reconcile happened, was
// deduplicated, and did NOT recurse into a SetWindowPos on our own HWND.
TEST_CASE("Windows plugin host reconciles a WM_SIZE host resize",
          "[view][plugin-view-host][resize][windows]") {
    View root;
    root.set_theme(Theme::dark());
    auto knob = std::make_unique<Knob>();
    knob->set_bounds({8, 8, 48, 48});
    root.add_child(std::move(knob));

    register_platform_plugin_view_host();
    PluginViewHost::Options opts;
    opts.size = {64, 64};
    opts.use_gpu = true; // may degrade to raster-only on a GPU-less runner
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    REQUIRE(host->get_size().width == 64);
    REQUIRE(host->get_size().height == 64);

    auto hwnd = static_cast<HWND>(host->native_handle());
    REQUIRE(hwnd != nullptr);

    // Client rect of the freshly-created (unparented) window. handle_wm_size()
    // must never SetWindowPos, so this must stay unchanged after the reconcile —
    // the proof that the reconcile path doesn't recurse through set_size().
    RECT rc_before{};
    REQUIRE(GetClientRect(hwnd, &rc_before));

    // Capture the resize callback: assert it fires once with the reconciled
    // LOGICAL size.
    uint32_t cb_w = 0, cb_h = 0;
    int cb_count = 0;
    host->set_resize_callback([&](uint32_t w, uint32_t h) {
        cb_w = w;
        cb_h = h;
        ++cb_count;
    });

    const float scale = host->scale_factor();
    REQUIRE(scale > 0.0f);

    // Target a LOGICAL size distinct from the initial 64x64, and send the
    // matching PHYSICAL client size the way a host-driven resize would. Deriving
    // physical from the live scale keeps the test correct at 100% / 125% / 150% /
    // 200% DPI runners alike.
    const uint32_t target_logical_w = 200;
    const uint32_t target_logical_h = 150;
    const auto phys_w = static_cast<uint32_t>(target_logical_w * scale + 0.5f);
    const auto phys_h = static_cast<uint32_t>(target_logical_h * scale + 0.5f);

    // SIZE_RESTORED (0) is a normal (non-minimize) resize; lParam packs width in
    // the low word and height in the high word.
    SendMessageW(hwnd, WM_SIZE, SIZE_RESTORED, static_cast<LPARAM>(MAKELPARAM(phys_w, phys_h)));

    auto sz = host->get_size();
    CHECK(sz.width == target_logical_w);
    CHECK(sz.height == target_logical_h);
    CHECK(cb_count == 1);
    CHECK(cb_w == sz.width);
    CHECK(cb_h == sz.height);

    // A redundant WM_SIZE at the SAME size is a no-op (no second callback).
    SendMessageW(hwnd, WM_SIZE, SIZE_RESTORED, static_cast<LPARAM>(MAKELPARAM(phys_w, phys_h)));
    CHECK(cb_count == 1);

    // A minimize (SIZE_MINIMIZED / 0x0 client) is ignored, size unchanged.
    SendMessageW(hwnd, WM_SIZE, SIZE_MINIMIZED, 0);
    CHECK(cb_count == 1);
    CHECK(host->get_size().width == target_logical_w);

    // The reconcile did NOT resize our own HWND (no SetWindowPos recursion):
    // the client rect is exactly what it was before the synthetic WM_SIZE.
    RECT rc_after{};
    REQUIRE(GetClientRect(hwnd, &rc_after));
    CHECK((rc_after.right - rc_after.left) == (rc_before.right - rc_before.left));
    CHECK((rc_after.bottom - rc_after.top) == (rc_before.bottom - rc_before.top));

    // GPU portion — soft-skip when no Dawn adapter/device is available (a
    // headless CI runner often lacks a usable D3D device). When the GPU path is
    // live, the swapchain was reconfigured through the same set_size surface
    // path; a non-null surface handle is the compile-safe assertion here (the
    // exact dims live behind pulp::render, a PRIVATE dep not on this target's
    // include path).
    if (host->is_gpu_backed()) {
        CHECK(host->gpu_surface() != nullptr);
    } else {
        WARN("no GPU adapter/device (headless CI) — GPU swapchain check skipped");
    }
}

namespace {

// Width and height from a PNG's IHDR chunk (big-endian, bytes 16..23).
bool png_size(const std::vector<uint8_t>& png, uint32_t& w, uint32_t& h) {
    if (png.size() < 24)
        return false;
    auto be32 = [&](size_t at) {
        return (uint32_t(png[at]) << 24) | (uint32_t(png[at + 1]) << 16) |
               (uint32_t(png[at + 2]) << 8) | uint32_t(png[at + 3]);
    };
    w = be32(16);
    h = be32(20);
    return true;
}

} // namespace

// At a fractional scale a client width does not survive the trip through
// logical units: 1001 px at 1.5x is 667 logical, and 667 x 1.5 is 1000. The
// frame must be the client rect's own size, or it is stretched over the
// window by a pixel and every frame is blurred.
TEST_CASE("Windows plugin host frames a fractional-DPI client at its exact pixel size",
          "[view][plugin-view-host][resize][hidpi][windows]") {
    View root;
    root.set_theme(Theme::dark());
    register_platform_plugin_view_host();
    PluginViewHost::Options opts;
    opts.size = {64, 64};
    opts.use_gpu = true; // may degrade to raster-only on a GPU-less runner
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    host->set_scale_factor(1.5f);
    REQUIRE(host->scale_factor() == 1.5f);
    auto hwnd = static_cast<HWND>(host->native_handle());
    REQUIRE(hwnd != nullptr);

    int notified = 0;
    host->set_resize_callback([&](uint32_t, uint32_t) { ++notified; });

    SendMessageW(hwnd, WM_SIZE, SIZE_RESTORED, static_cast<LPARAM>(MAKELPARAM(1001, 751)));
    CHECK(host->get_size().width == 667);
    CHECK(host->get_size().height == 501);
    CHECK(notified == 1);
    uint32_t w = 0, h = 0;
    REQUIRE(png_size(host->capture_back_buffer_png(), w, h));
    CHECK(w == 1001);
    CHECK(h == 751);

    // 1000 px is also 667 logical. The frame still follows the client rect,
    // and the processor, whose logical size did not change, hears nothing.
    SendMessageW(hwnd, WM_SIZE, SIZE_RESTORED, static_cast<LPARAM>(MAKELPARAM(1000, 751)));
    CHECK(notified == 1);
    REQUIRE(png_size(host->capture_back_buffer_png(), w, h));
    CHECK(w == 1000);
    CHECK(h == 751);
}

// A resize callback can resize the editor again: here the callback's own
// WM_SIZE arrives while it runs, on an unattached editor that delivers at
// once. The second size is delivered after the first callback returns, never
// from inside it.
TEST_CASE("Windows plugin host does not re-enter its resize callback",
          "[view][plugin-view-host][resize][windows]") {
    View root;
    root.set_theme(Theme::dark());
    register_platform_plugin_view_host();
    PluginViewHost::Options opts;
    opts.size = {64, 64};
    opts.use_gpu = true; // may degrade to raster-only on a GPU-less runner
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    auto hwnd = static_cast<HWND>(host->native_handle());
    REQUIRE(hwnd != nullptr);
    const float scale = host->scale_factor();
    const auto send_logical = [&](uint32_t w, uint32_t h) {
        const auto pw = static_cast<uint32_t>(w * scale + 0.5f);
        const auto ph = static_cast<uint32_t>(h * scale + 0.5f);
        SendMessageW(hwnd, WM_SIZE, SIZE_RESTORED, static_cast<LPARAM>(MAKELPARAM(pw, ph)));
    };

    std::vector<std::pair<uint32_t, uint32_t>> notified;
    int depth = 0, max_depth = 0;
    host->set_resize_callback([&](uint32_t w, uint32_t h) {
        ++depth;
        max_depth = depth > max_depth ? depth : max_depth;
        notified.emplace_back(w, h);
        if (notified.size() == 1)
            send_logical(180, 120);
        --depth;
    });
    send_logical(200, 150);
    CHECK(max_depth == 1);
    REQUIRE(notified.size() == 2);
    CHECK(notified[0] == std::make_pair(200u, 150u));
    CHECK(notified[1] == std::make_pair(180u, 120u));
    CHECK(host->get_size().width == 180);
}

// A DAW drag resizes the attached editor once per mouse move. The processor
// hears about it once per frame, from the frame timer, with the last size.
TEST_CASE("Windows attached editor notifies a WM_SIZE flood once per frame",
          "[view][plugin-view-host][resize][windows]") {
    struct ParentWindow {
        HWND hwnd =
            CreateWindowExW(0, L"STATIC", L"Pulp resize coalescing", WS_OVERLAPPEDWINDOW, 0, 0, 512,
                            512, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ~ParentWindow() {
            if (hwnd)
                DestroyWindow(hwnd);
        }
    } parent;
    REQUIRE(parent.hwnd != nullptr);

    View root;
    root.set_theme(Theme::dark());
    register_platform_plugin_view_host();
    PluginViewHost::Options opts;
    opts.size = {64, 64};
    opts.use_gpu = true; // may degrade to raster-only on a GPU-less runner
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    host->attach_to_parent(parent.hwnd);
    REQUIRE(host->is_attached());

    const auto child = static_cast<HWND>(host->native_handle());
    REQUIRE(child != nullptr);
    const auto dispatch_frame_timer = [&] {
        const auto deadline = GetTickCount64() + 1000;
        MSG msg{};
        while (GetTickCount64() < deadline) {
            if (PeekMessageW(&msg, child, WM_TIMER, WM_TIMER, PM_REMOVE)) {
                DispatchMessageW(&msg);
                return true;
            }
            Sleep(1);
        }
        return false;
    };

    std::vector<std::pair<uint32_t, uint32_t>> notified;
    host->set_resize_callback([&](uint32_t w, uint32_t h) { notified.emplace_back(w, h); });
    const float scale = host->scale_factor();
    REQUIRE(scale > 0.0f);
    const auto send_logical = [&](uint32_t w, uint32_t h) {
        const auto pw = static_cast<uint32_t>(w * scale + 0.5f);
        const auto ph = static_cast<uint32_t>(h * scale + 0.5f);
        SendMessageW(child, WM_SIZE, SIZE_RESTORED, static_cast<LPARAM>(MAKELPARAM(pw, ph)));
    };

    for (uint32_t i = 1; i <= 60; ++i)
        send_logical(100 + i, 80);
    CHECK(notified.empty());
    REQUIRE(dispatch_frame_timer());
    REQUIRE(notified.size() == 1);
    CHECK(notified.back() == std::make_pair(160u, 80u));
    CHECK(host->get_size().width == 160);

    // A frame with no resize notifies nothing.
    host->repaint();
    REQUIRE(dispatch_frame_timer());
    CHECK(notified.size() == 1);
    host->detach();
}

TEST_CASE("Windows attached editor requires detach before changing parent",
          "[view][plugin-view-host][repaint][windows]") {
    struct TimerFailureSeamReset {
        ~TimerFailureSeamReset() {
            SetEnvironmentVariableW(L"PULP_TEST_FORCE_WIN_FRAME_TIMER_FAILURE", nullptr);
        }
    } reset_seam;
    REQUIRE(SetEnvironmentVariableW(L"PULP_TEST_FORCE_WIN_FRAME_TIMER_FAILURE", nullptr));
    struct ParentWindow {
        HWND hwnd =
            CreateWindowExW(0, L"STATIC", L"Pulp repeated attachment", WS_OVERLAPPEDWINDOW, 0, 0,
                            128, 128, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ~ParentWindow() {
            if (hwnd)
                DestroyWindow(hwnd);
        }
    } first_parent, second_parent;
    REQUIRE(first_parent.hwnd != nullptr);
    REQUIRE(second_parent.hwnd != nullptr);
    ShowWindow(first_parent.hwnd, SW_SHOWNOACTIVATE);
    ShowWindow(second_parent.hwnd, SW_SHOWNOACTIVATE);

    View root;
    root.set_bounds({0, 0, 64, 64});
    root.set_theme(Theme::dark());
    register_platform_plugin_view_host();
    PluginViewHost::Options opts;
    opts.size = {64, 64};
    opts.use_gpu = true;
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    const HWND child = static_cast<HWND>(host->native_handle());
    REQUIRE(child != nullptr);
    REQUIRE(host->try_attach_to_parent(first_parent.hwnd));
    REQUIRE(IsWindowVisible(child));
    const auto original_style = GetWindowLongPtrW(child, GWL_STYLE);
    const auto original_surface = host->gpu_surface_status();
    const bool had_gpu = host->is_gpu_backed();
    if (had_gpu) {
        REQUIRE(original_surface.state == PluginViewHost::GpuSurfaceState::ready);
        REQUIRE(original_surface.surface != nullptr);
    } else {
        SKIP("Dawn GPU unavailable: repeated-attachment GPU lifetime checks unavailable");
    }
    int surface_notifications = 0;
    auto subscription = host->observe_gpu_surface(
        [&](const PluginViewHost::GpuSurfaceStatus&) { ++surface_notifications; });
    REQUIRE(surface_notifications == 1);
    REQUIRE(root.frame_clock() != nullptr);
    root.set_continuous_repaint(true);
    REQUIRE(ValidateRect(child, nullptr));
    MSG frame_timer{};
    while (PeekMessageW(&frame_timer, child, WM_TIMER, WM_TIMER, PM_REMOVE)) {
    }
    const auto frames_before_repeat = root.frame_clock()->frame();

    const auto check_preserved_attachment = [&] {
        CHECK(host->is_attached());
        CHECK(GetParent(child) == first_parent.hwnd);
        CHECK(GetWindowLongPtrW(child, GWL_STYLE) == original_style);
        CHECK(IsWindowVisible(child));
        CHECK_FALSE(GetUpdateRect(child, nullptr, FALSE));
        CHECK(root.frame_clock()->frame() == frames_before_repeat);
        CHECK(host->gpu_surface_status().state == original_surface.state);
        CHECK(host->gpu_surface_status().surface == original_surface.surface);
        CHECK(surface_notifications == 1);
    };
    for (int force_timer_failure = 0; force_timer_failure != 2; ++force_timer_failure) {
        INFO("new timer installation forced to fail: " << force_timer_failure);
        REQUIRE(SetEnvironmentVariableW(L"PULP_TEST_FORCE_WIN_FRAME_TIMER_FAILURE",
                                        force_timer_failure ? L"1" : nullptr));
        REQUIRE(host->try_attach_to_parent(first_parent.hwnd));
        check_preserved_attachment();
        host->attach_to_parent(first_parent.hwnd);
        check_preserved_attachment();
        REQUIRE_FALSE(host->try_attach_to_parent(second_parent.hwnd));
        check_preserved_attachment();
        host->attach_to_parent(second_parent.hwnd);
        check_preserved_attachment();
        REQUIRE_FALSE(host->try_attach_to_parent(nullptr));
        check_preserved_attachment();
    }

    // New timer installation is still refused. Delivery after draining the
    // queue proves that the existing attachment kept its installed timer.
    bool timer_received = false;
    const auto timer_deadline = GetTickCount64() + 2000;
    while (!timer_received && GetTickCount64() < timer_deadline) {
        if (PeekMessageW(&frame_timer, child, WM_TIMER, WM_TIMER, PM_REMOVE) &&
            frame_timer.wParam == 1) {
            timer_received = true;
            DispatchMessageW(&frame_timer);
        } else {
            MsgWaitForMultipleObjectsEx(0, nullptr, 20, QS_TIMER, MWMO_INPUTAVAILABLE);
        }
    }
    REQUIRE(timer_received);
    CHECK(root.frame_clock()->frame() == frames_before_repeat + 1);

    host->detach();
    REQUIRE_FALSE(host->is_attached());
    CHECK(GetParent(child) == nullptr);
    if (had_gpu) {
        CHECK(host->gpu_surface_state() == PluginViewHost::GpuSurfaceState::pending);
        CHECK(host->gpu_surface() == nullptr);
        CHECK(surface_notifications == 2);
    }
    // Once detached, a fresh attachment must install a new timer and may fail.
    REQUIRE_FALSE(host->try_attach_to_parent(second_parent.hwnd));
    CHECK_FALSE(host->is_attached());
    CHECK(GetParent(child) == nullptr);
    REQUIRE(SetEnvironmentVariableW(L"PULP_TEST_FORCE_WIN_FRAME_TIMER_FAILURE", nullptr));
    REQUIRE(host->try_attach_to_parent(second_parent.hwnd));
    CHECK(GetParent(child) == second_parent.hwnd);
    CHECK(IsWindowVisible(child));
    if (had_gpu) {
        CHECK(host->is_gpu_backed());
        CHECK(host->gpu_surface_state() == PluginViewHost::GpuSurfaceState::ready);
        CHECK(host->gpu_surface() != nullptr);
        CHECK(surface_notifications == 3);
    }
    host->detach();
}

// The real HWND/Dawn host must not recurse when scripted idle work requests a
// repaint during a frame. An attached repaint is consumed by WM_TIMER; the
// nested request survives for the next timer tick. This uses the production
// host and a real GPU surface, rather than a fake invalidation counter.
TEST_CASE("Windows attached GPU editor coalesces scripted repaint requests",
          "[view][plugin-view-host][repaint][windows][gpu]") {
    struct ParentWindow {
        HWND hwnd =
            CreateWindowExW(0, L"STATIC", L"Pulp repaint regression", WS_OVERLAPPEDWINDOW, 0, 0,
                            128, 128, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ~ParentWindow() {
            if (hwnd)
                DestroyWindow(hwnd);
        }
    } parent;
    REQUIRE(parent.hwnd != nullptr);

    View root;
    root.set_bounds({0, 0, 64, 64});
    root.set_theme(Theme::dark());
    register_platform_plugin_view_host();
    int idle_calls = 0;
    bool requested_inside_idle = false;
    PluginViewHost::Options opts;
    opts.size = {64, 64};
    opts.use_gpu = true;
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);
    host->attach_to_parent(parent.hwnd);
    REQUIRE(host->is_attached());
    // Repeated attachment to the same HWND is an idempotent no-op.
    host->attach_to_parent(parent.hwnd);
    CHECK(host->is_attached());
    if (!host->is_gpu_backed())
        SKIP("Dawn GPU unavailable: this regression requires a real GPU-backed HWND");

    const auto child = static_cast<HWND>(host->native_handle());
    REQUIRE(child != nullptr);
    const auto dispatch_frame_timer = [&] {
        const auto deadline = GetTickCount64() + 1000;
        MSG msg{};
        while (GetTickCount64() < deadline) {
            if (PeekMessageW(&msg, child, WM_TIMER, WM_TIMER, PM_REMOVE)) {
                DispatchMessageW(&msg);
                return true;
            }
            Sleep(1);
        }
        return false;
    };
    ValidateRect(child, nullptr);
    host->set_idle_callback([&] { ++idle_calls; });
    for (int i = 0; i != 32; ++i)
        host->repaint();
    CHECK(idle_calls == 0);
    CHECK(GetUpdateRect(child, nullptr, FALSE) == 0);
    REQUIRE(dispatch_frame_timer());
    CHECK(idle_calls == 1);

    idle_calls = 0;
    host->set_idle_callback([&] {
        ++idle_calls;
        if (!requested_inside_idle) {
            requested_inside_idle = true;
            host->repaint();
        }
    });
    host->repaint();
    CHECK(idle_calls == 0);
    REQUIRE(dispatch_frame_timer());
    CHECK(requested_inside_idle);
    CHECK(idle_calls == 1);
    CHECK(GetUpdateRect(child, nullptr, FALSE) == 0);
    REQUIRE(dispatch_frame_timer());
    CHECK(idle_calls == 2);
    host->set_idle_callback({});
    host->detach();
}

TEST_CASE("Windows attached GPU editor retries a forced frame failure",
          "[view][plugin-view-host][repaint][windows][frame]") {
    struct ParentWindow {
        HWND hwnd =
            CreateWindowExW(0, L"STATIC", L"Pulp frame failure regression", WS_OVERLAPPEDWINDOW, 0,
                            0, 128, 128, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ~ParentWindow() {
            if (hwnd)
                DestroyWindow(hwnd);
        }
    } parent;
    REQUIRE(parent.hwnd != nullptr);

    View root;
    root.set_bounds({0, 0, 64, 64});
    root.set_theme(Theme::dark());
    register_platform_plugin_view_host();
    PluginViewHost::Options opts;
    opts.size = {64, 64};
    opts.use_gpu = true;
    _putenv_s("PULP_TEST_FORCE_WIN_FRAME_FAILURE", "1");
    auto host = PluginViewHost::create(root, opts);
    REQUIRE(host != nullptr);

    auto host_window = static_cast<HWND>(host->native_handle());
    host->attach_to_parent(parent.hwnd);
    REQUIRE(host->is_attached());
    REQUIRE(GetParent(host_window) == parent.hwnd);
    host->repaint();
    MSG msg{};
    REQUIRE(PeekMessageW(&msg, host_window, WM_TIMER, WM_TIMER, PM_REMOVE));
    DispatchMessageW(&msg);
    CHECK(host->is_attached());
    CHECK(root.frame_clock()->frame() > 0);

    // The failed frame preserved its dirty state; clearing the production hook
    // lets the next timer tick render the pending frame successfully.
    _putenv_s("PULP_TEST_FORCE_WIN_FRAME_FAILURE", "");
    host->repaint();
    REQUIRE(PeekMessageW(&msg, host_window, WM_TIMER, WM_TIMER, PM_REMOVE));
    DispatchMessageW(&msg);
    auto png = host->capture_back_buffer_png();
    REQUIRE_FALSE(png.empty());
    _putenv_s("PULP_TEST_FORCE_WIN_FRAME_FAILURE", "");
    host->detach();
}

#endif // _WIN32
