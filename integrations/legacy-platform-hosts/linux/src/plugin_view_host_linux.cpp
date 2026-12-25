// Linux (X11) PluginViewHost — native child-window editor host for the
// foreign-host embed SDK + the VST3/CLAP adapters on Linux. Mirrors the
// macOS/Windows hosts (NSView/HWND -> X11 child Window).
//
// Render paths (one class):
//   - GPU: a Dawn surface built from the child X11 window via the typed
//     GpuSurface::X11NativeHandle (Display* + Window), wrapped by SkiaSurface.
//     Requires a working WebGPU/Vulkan backend; absent one, is_gpu_backed() is
//     false and the host falls back to:
//   - CPU raster present: Skia raster -> XImage -> XPutImage, so a live child
//     window shows real content even with no GPU (llvmpipe-free).
//   - Headless capture: capture_back_buffer_png() always works via Skia raster
//     — the VM-verifiable proof that needs no X server at all for the pixels
//     (the embed's render_to_rgba path is the primary VM proof; this host's
//     capture is the live-window analog).
//
// X11 caveats: a bare Window id is not enough for Dawn — we keep a Display*.
// We open our own connection with XOpenDisplay(nullptr) for the
// proof-level path; robust DAW interop would take the host's Display from the
// format adapter. There is no internal event loop here — the host pumps its own
// X connection; we only create/reparent/map/blit on the UI thread. Visual is
// CopyFromParent so colormap/depth match the parent.

#include <algorithm>
#include <pulp/view/drag_drop.hpp>
#include <pulp/view/host_frame_pump.hpp>
#include <pulp/view/hover_cursor.hpp>
#include <pulp/view/plugin_frame_renderer.hpp> // shared with the Windows host
#include <pulp/view/plugin_key_routing.hpp>
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/pointer_dispatch.hpp>
#include <pulp/view/repaint_damage.hpp> // compute_effective_damage (platform-free)
#include <pulp/view/ui_components.hpp>
#include <pulp/view/window_host.hpp>

#include "xdnd_parse.hpp"
#include "x11_resize_echo.hpp"

#ifdef PULP_HAS_SKIA
#include <pulp/render/gpu_surface.hpp>
#include <pulp/render/skia_surface.hpp>
#include <pulp/canvas/skia_canvas.hpp>
#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkData.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkSurface.h"
#include "include/encode/SkPngEncoder.h"
#endif

#include <pulp/runtime/log.hpp>
#include <pulp/runtime/trace.hpp>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xresource.h> // Xrm*: Xft.dpi lookup for HiDPI scale (L9)
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>

#include <atomic>
#include <chrono> // XDND source drag deadline
#include <cmath>
#include <cstdint>
#include <cstdlib> // atof, malloc/free
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h> // usleep (XDND source poll loop)
#include <utility>
#include <vector>

namespace pulp::view {

namespace {

class X11PluginViewHost : public PluginViewHost {
public:
    X11PluginViewHost(View& root, const Options& options)
        : root_(root), size_(options.size), options_(options) {
        // The editor tree owns no clock of its own. The embedding adapter's
        // UI-thread callback advances this host's clock below.
        root_.set_frame_clock(&frame_clock_);
#ifdef PULP_HAS_SKIA
        // This host builds its surface in the constructor (unlike Windows,
        // which must wait for reparenting), but the window between here and
        // init_gpu() is still a legitimate "not yet" rather than "never".
        mark_gpu_surface_pending();
#endif
        // Our own X connection (proof-level). Xlib must be touched from a single
        // thread; this host is created and driven on the UI thread.
        display_ = XOpenDisplay(nullptr);
        if (!display_) {
            runtime::log_warn("X11PluginViewHost: XOpenDisplay(nullptr) failed "
                              "(no DISPLAY?) — headless capture only");
            return;
        }
        screen_ = DefaultScreen(display_);
        Window root_win = RootWindow(display_, screen_);
        // Create the child as a child of the root for now; reparented to the
        // DAW's editor window in attach_to_parent(). CopyFromParent matches the
        // parent's visual/depth/colormap.
        // The window background is what X shows before the first frame, so it
        // is the editor's own background. On a 24/32-bit TrueColor default
        // visual a pixel value IS 0xRRGGBB; anything else keeps black rather
        // than guess a colormap entry.
        const unsigned long background_pixel =
            DefaultDepth(display_, screen_) >= 24
                ? static_cast<unsigned long>(options_.background_rgb & 0xFFFFFFu)
                : BlackPixel(display_, screen_);
        scale_ = detect_dpi_scale(display_);
        child_ = XCreateSimpleWindow(display_, root_win, 0, 0, pixel_w(), pixel_h(), 0,
                                     BlackPixel(display_, screen_), background_pixel);
        if (!child_) {
            runtime::log_warn("X11PluginViewHost: XCreateSimpleWindow failed");
            return;
        }
        // PropertyChangeMask is needed so the SelectionNotify path can read
        // back the XdndSelection property the source writes; StructureNotify +
        // Exposure keep the existing repaint/reparent behavior.
        XSelectInput(display_, child_,
                     ExposureMask | StructureNotifyMask | PropertyChangeMask | ButtonPressMask |
                         ButtonReleaseMask | PointerMotionMask | EnterWindowMask | LeaveWindowMask |
                         KeyPressMask | KeyReleaseMask | FocusChangeMask);
        gc_ = XCreateGC(display_, child_, 0, nullptr);
        init_xdnd();
        XFlush(display_);
#ifdef PULP_HAS_SKIA
        // This opt-in seam keeps the editor on the CPU raster path, so a test
        // that holds an X server grab can drive set_size() without the GPU
        // surfaces making X round trips under it. It is inert unless a test
        // sets the variable.
        const char* cpu_only = std::getenv("PULP_TEST_X11_HOST_CPU_ONLY");
        if (!(cpu_only && std::strcmp(cpu_only, "1") == 0))
            init_gpu(static_cast<float>(size_.width), static_cast<float>(size_.height));
        // Fresh editor session: the recreate budget starts clean. Deliberately
        // NOT inside init_gpu(), which the mid-session recreate path also
        // calls — resetting there would let a surface that rebuilds cleanly but
        // never presents recreate forever instead of falling back to raster.
        if (gpu_surface_ && skia_surface_) frame_renderer_.note_surfaces_created();
#endif
    }

    ~X11PluginViewHost() override {
        frame_pump_.suspend();
        root_.set_frame_clock(nullptr);
        if (display_ && pointer_grabbed_) {
            XUngrabPointer(display_, CurrentTime);
            XFlush(display_);
            pointer_grabbed_ = false;
        }
        root_.set_plugin_view_host(nullptr);
#ifdef PULP_HAS_SKIA
        // Publish the teardown before the surfaces die, so a consumer holding
        // the raw pointer drops it here instead of on its next frame. This host
        // is going away for good, hence `unavailable`.
        release_gpu_surfaces(GpuSurfaceState::unavailable);
#endif
        if (display_) {
            restore_keyboard_focus();
            if (cursor_)
                XFreeCursor(display_, cursor_);
            if (gc_) XFreeGC(display_, gc_);
            if (child_) XDestroyWindow(display_, child_);
            XFlush(display_);
            XCloseDisplay(display_);
            display_ = nullptr;
        }
    }

    // native_handle returns the X11 Window id cast to void* (the cross-format
    // convention used by clap_entry/vst3 on Linux, which pass only the Window).
    NativeViewHandle native_handle() override {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(child_));
    }

    void attach_to_parent(NativeViewHandle parent) override {
        if (!display_ || !child_) return;
        Window parent_win = static_cast<Window>(reinterpret_cast<uintptr_t>(parent));
        if (!parent_win) return;
        XReparentWindow(display_, child_, parent_win, 0, 0);
        XResizeWindow(display_, child_, pixel_w(), pixel_h());
        XMapWindow(display_, child_);
        XFlush(display_);
        attached_.store(true, std::memory_order_release);
        frame_pump_.suspend();
        continuous_frames_ = false;
        needs_repaint_ = true;
        repaint();
    }

    bool is_attached() const noexcept override {
        return attached_.load(std::memory_order_acquire);
    }

    void detach() override {
        if (!display_ || !child_) return;
        if (pointer_grabbed_) {
            XUngrabPointer(display_, CurrentTime);
            XFlush(display_);
            pointer_grabbed_ = false;
        }
        restore_keyboard_focus();
        pointer_capture_.reset();
        pointer_button_ = MouseButton::none;
        XUnmapWindow(display_, child_);
        Window root_win = RootWindow(display_, screen_);
        XReparentWindow(display_, child_, root_win, 0, 0);
        XFlush(display_);
        attached_.store(false, std::memory_order_release);
        frame_pump_.suspend();
        continuous_frames_ = false;
        needs_repaint_ = true;
    }

    void repaint() override {
        needs_repaint_ = true;
        // Service drag-and-drop on our own X connection. The standalone host
        // repaints ~each frame, so this is the steady-state XDND pump; a
        // DAW-embedded driver can also call pump_x_events() directly.
        if (drain_x_events())
            needs_repaint_ = true;
        if (!in_frame_tick_)
            paint_now();
    }

    void advance_frame(double timestamp_seconds) override {
        PULP_TRACE_SCOPE_NAMED_ARGS("render", "linux_host_frame", "attached",
                                    attached_.load(std::memory_order_acquire), "continuous",
                                    continuous_frames_, "needs_repaint", needs_repaint_);
        // Timer callbacks can already be queued when a CLAP/VST3 editor is
        // removed. Check attachment at dispatch time so no detached tree is
        // walked or painted.
        if (!attached_.load(std::memory_order_acquire)) {
            frame_pump_.suspend();
            continuous_frames_ = false;
            return;
        }

        // Keep the X11 connection responsive on the same UI thread as the
        // adapter callback. A skipped frame is recorded by HostFramePump so a
        // later animation starts with one nominal frame rather than idle time.
        in_frame_tick_ = true;
        if (drain_x_events())
            needs_repaint_ = true;
        if (!should_dispatch_host_frame(frame_pump_, needs_repaint_, continuous_frames_,
                                        static_cast<bool>(idle_callback_))) {
            in_frame_tick_ = false;
            return;
        }

        // Scripted UI polling belongs to the adapter-owned callback cadence,
        // not to a renderer worker. Run it once before sampling damage so a
        // poll-triggered repaint is included in this tick.
        if (idle_callback_)
            idle_callback_();
        const bool dirty = needs_repaint_;
        needs_repaint_ = false;
        const auto tick =
            begin_host_frame(&root_, frame_clock_, frame_pump_, timestamp_seconds, dirty);
        if (tick.should_render) {
            advance_host_frame(&root_, frame_clock_, tick.dt);
            in_frame_tick_ = false;
            paint_now(/*run_idle_callback=*/false);
        } else {
            in_frame_tick_ = false;
        }
        // A subscriber/animation may have started or stopped during advance.
        // Re-evaluate after the tick so the next callback is gated correctly.
        continuous_frames_ =
            frame_clock_.has_active_subscribers() || needs_continuous_frames(&root_);
    }

    // The paint half of repaint(), without the event pump, so the pump itself
    // can repaint after a host-driven resize.
    void paint_now(bool run_idle_callback = true) {
#ifdef PULP_HAS_SKIA
        if (gpu_surface_ && skia_surface_) {
            render_frame_gpu(nullptr, nullptr, nullptr, run_idle_callback);
            return;
        }
        // No GPU: present a raster frame into the live window if attached.
        if (display_ && child_ && attached_.load(std::memory_order_acquire)) {
            present_raster(run_idle_callback);
        }
#endif
    }

    void set_size(uint32_t width, uint32_t height) override {
        size_ = {width, height};
        physical_w_ = physical_h_ = 0; // a logical size: derive the pixels
        size_window();
#ifdef PULP_HAS_SKIA
        // The window and the GPU surface are PHYSICAL pixels (logical × scale);
        // SkiaSurface takes LOGICAL dims + the scale factor (mirrors
        // MacGpuWindowHost / the Win host).
        if (gpu_surface_) gpu_surface_->resize(pixel_w(), pixel_h());
        if (skia_surface_) skia_surface_->resize(width, height, scale_);
#endif
        // repaint() drains X events before it paints, so this call can
        // re-enter. Anything the server sent before this XResizeWindow,
        // including the echo of an earlier set_size() and a host resize this
        // one supersedes, is stale and dropped (see X11ResizeEcho). A host
        // resize after it is applied by the drain, and its resize callback may
        // call set_size() again from inside this one. The nested call finishes
        // (window, surfaces, paint) before this one paints, and both paint
        // size_, so the last size set wins.
        repaint();
    }

    Size get_size() const override { return size_; }

    // ── HiDPI scale seam (L9) ────────────────────────────────────────────
    float scale_factor() const override { return scale_; }

    void set_scale_factor(float scale) override {
        if (scale <= 0.0f) return;  // ignore non-positive; keep current scale
        if (scale == scale_) return;
        scale_ = scale;
        // Same logical size, another number of pixels.
        physical_w_ = physical_h_ = 0;
        size_window();
#ifdef PULP_HAS_SKIA
        if (gpu_surface_) gpu_surface_->resize(pixel_w(), pixel_h());
        if (skia_surface_) skia_surface_->resize(size_.width, size_.height, scale_);
#endif
        repaint();
    }

    bool is_gpu_backed() const override {
#ifdef PULP_HAS_SKIA
        return gpu_surface_ != nullptr && skia_surface_ != nullptr &&
               skia_surface_->is_available();
#else
        return false;
#endif
    }

#ifdef PULP_HAS_SKIA
    render::GpuSurface* gpu_surface() const override { return gpu_surface_.get(); }

    GpuCacheUsage gpu_cache_usage() const override {
        if (!skia_surface_)
            return {};
        const auto bytes = skia_surface_->gpu_cache_bytes();
        return {bytes.budgeted, bytes.purgeable};
    }

    void release_gpu_caches() override {
        if (skia_surface_)
            skia_surface_->trim_gpu_resources(render::SkiaSurface::TrimLevel::everything());
    }
#endif

    void set_idle_callback(std::function<void()> cb) override {
        idle_callback_ = std::move(cb);
    }

    void set_resize_callback(std::function<void(uint32_t, uint32_t)> cb) override {
        resize_cb_ = std::move(cb);
    }

    std::vector<uint8_t> capture_back_buffer_png() override {
#ifdef PULP_HAS_SKIA
        if (gpu_surface_ && skia_surface_) {
            std::vector<uint8_t> pixels;
            uint32_t pw = 0, ph = 0;
            if (render_frame_gpu(&pixels, &pw, &ph) && !pixels.empty())
                return encode_rgba_png(pixels, pw, ph);
        }
        uint32_t pw = 0, ph = 0;
        auto pixels = raster_render(&pw, &ph);
        if (pixels.empty()) return {};
        return encode_rgba_png(pixels, pw, ph);
#else
        return {};
#endif
    }

    void set_design_viewport(float design_w, float design_h) override {
        design_viewport_w_ = design_w;
        design_viewport_h_ = design_h;
        repaint();
    }

    void set_design_viewport_top_align(bool top_align) override {
        design_top_align_ = top_align;
        repaint();
    }

    void set_fixed_aspect_ratio(float ratio) override { fixed_aspect_ratio_ = ratio; }

    // Drain pending X events on our own connection and run the XDND target
    // protocol (drag-and-drop from another X client onto the editor child
    // window). There is no internal event loop in this host, so a driver must
    // call this — the standalone Linux GPU host pumps it each frame via
    // repaint(), and a DAW-embedded host can call it from its editor idle hook.
    // Honest no-op when display_/child_ are null (headless capture mode).
    //
    // It also reconciles a host-driven resize. A DAW that resizes the editor
    // with XResizeWindow on its own connection never calls set_size(); the
    // ConfigureNotify is the only signal. Until it is handled the surfaces
    // stay at the old size, and the Vulkan swapchain keeps scaling that old
    // size onto the window every frame, a stretch that lasts until something
    // else resizes the editor. Only the last ConfigureNotify of a drain
    // counts, so a burst of drag events costs one resize and one callback.
    void pump_x_events() override {
        if (drain_x_events())
            paint_now();
    }

    // The drain behind pump_x_events() and repaint(). Returns whether a
    // host-driven resize was applied, so the caller can paint it.
    bool drain_x_events() {
        if (!display_ || !child_)
            return false;
        uint32_t configured_w = 0, configured_h = 0;
        while (XPending(display_) > 0) {
            XEvent ev;
            XNextEvent(display_, &ev);
            switch (ev.type) {
            case KeyPress:
            case KeyRelease:
                handle_popup_key(ev.xkey);
                break;
            case FocusOut:
                if (restored_focus_serial_ != 0 && ev.xfocus.serial == restored_focus_serial_) {
                    restored_focus_serial_ = 0;
                    break;
                }
                if (ev.xfocus.mode == NotifyNormal) {
                    // Moving focus from an ancestor to this child can queue
                    // FocusOut/FocusIn on the child too (NotifyPointer). Only
                    // cancel input if focus has actually left this editor.
                    Window current = None;
                    int revert = 0;
                    XGetInputFocus(display_, &current, &revert);
                    if (current == child_)
                        break;
                    keyboard_focus_owned_ = false;
                    ComboBox::close_active_popup(root_);
                    auto* target = pointer_capture_.live_in(root_);
                    pointer_capture_.reset();
                    const auto button = std::exchange(pointer_button_, MouseButton::none);
                    if (target)
                        deliver_mouse_cancel(root_, target, hover_cursor_.pointer(), 0, 1, button);
                    if (pointer_grabbed_) {
                        XUngrabPointer(display_, CurrentTime);
                        pointer_grabbed_ = false;
                    }
                }
                break;
            case ButtonPress:
                handle_pointer_press(ev.xbutton);
                sync_popup_keyboard_focus();
                break;
            case ButtonRelease:
                handle_pointer_release(ev.xbutton);
                sync_popup_keyboard_focus();
                break;
            case MotionNotify:
                handle_pointer_motion(ev.xmotion);
                break;
            case EnterNotify:
                handle_pointer_hover(ev.xcrossing.x, ev.xcrossing.y, ev.xcrossing.state);
                break;
            case LeaveNotify:
                // Keep the capture alive during a drag that leaves the child;
                // the next motion/release still belongs to this editor. A
                // non-drag leave only clears the hover state.
                if (!pointer_capture_.has_value()) {
                    deliver_hover_move(root_, {-1.0f, -1.0f}, 0);
                    hover_cursor_.clear_pointer();
                    XUndefineCursor(display_, child_);
                }
                break;
            case ClientMessage:
                handle_client_message(ev.xclient);
                break;
            case SelectionNotify:
                handle_selection_notify(ev.xselection);
                break;
            case ConfigureNotify:
                if (ev.xconfigure.window == child_ &&
                    !resize_echo_.is_stale(ev.xconfigure.serial)) {
                    configured_w = static_cast<uint32_t>(ev.xconfigure.width);
                    configured_h = static_cast<uint32_t>(ev.xconfigure.height);
                }
                break;
            default:
                break;
            }
        }
        publish_cursor();
        return configured_w != 0 && configured_h != 0 &&
               handle_configure(configured_w, configured_h);
    }

    void restore_keyboard_focus() {
        if (!keyboard_focus_owned_)
            return;
        keyboard_focus_owned_ = false;
        Window current = None;
        int revert = 0;
        XGetInputFocus(display_, &current, &revert);
        if (current == child_) {
            restored_focus_serial_ = NextRequest(display_);
            XSetInputFocus(display_, previous_keyboard_focus_, previous_focus_revert_, CurrentTime);
        }
        XFlush(display_);
    }

    void sync_popup_keyboard_focus() {
        if (!enabled_open_popup_in(root_)) {
            restore_keyboard_focus();
            return;
        }
        if (keyboard_focus_owned_)
            return;
        XGetInputFocus(display_, &previous_keyboard_focus_, &previous_focus_revert_);
        if (previous_keyboard_focus_ == child_)
            return;
        keyboard_focus_owned_ = true;
        XSetInputFocus(display_, child_, RevertToParent, CurrentTime);
        XFlush(display_);
    }

    // Popup keyboard eligibility is separate from focus-restoration ownership:
    // the DAW may already have focused child_ (nothing to restore), and keys
    // still belong to an open popup.
    bool popup_accepts_keys() {
        if (!enabled_open_popup_in(root_))
            return false;
        if (keyboard_focus_owned_)
            return true;
        Window current = None;
        int revert = 0;
        XGetInputFocus(display_, &current, &revert);
        return current == child_;
    }

    // Where declined keys go: the DAW window we borrowed focus from, else the
    // parent of the editor window (child_ already focused, or PointerRoot).
    Window key_forward_target() {
        if (keyboard_focus_owned_ && previous_keyboard_focus_ != None &&
            previous_keyboard_focus_ != PointerRoot && previous_keyboard_focus_ != child_)
            return previous_keyboard_focus_;
        Window root_ret = None, parent = None, *children = nullptr;
        unsigned int count = 0;
        if (XQueryTree(display_, child_, &root_ret, &parent, &children, &count) != 0 && children)
            XFree(children);
        return parent;
    }

    void handle_popup_key(XKeyEvent event) {
        if (!popup_accepts_keys())
            return;
        KeyCode key = KeyCode::unknown;
        switch (XLookupKeysym(&event, 0)) {
        case XK_Up:
            key = KeyCode::up;
            break;
        case XK_Down:
            key = KeyCode::down;
            break;
        case XK_Left:
            key = KeyCode::left;
            break;
        case XK_Right:
            key = KeyCode::right;
            break;
        case XK_Home:
            key = KeyCode::home;
            break;
        case XK_End:
            key = KeyCode::end_;
            break;
        case XK_Return:
        case XK_KP_Enter:
            key = KeyCode::enter;
            break;
        case XK_Escape:
            key = KeyCode::escape;
            break;
        default:
            break;
        }
        const Window previous = key_forward_target();
        const auto disposition = route_plugin_key(
            root_,
            {{key, pointer_modifiers(event.state), event.type == KeyPress, false}, true, false});
        if (disposition == PluginKeyDisposition::forward_to_host && previous != None &&
            previous != PointerRoot && previous != child_) {
            XEvent forwarded{};
            forwarded.xkey = event;
            forwarded.xkey.window = previous;
            XSendEvent(display_, previous, True,
                       event.type == KeyPress ? KeyPressMask : KeyReleaseMask, &forwarded);
        }
        sync_popup_keyboard_focus();
        XFlush(display_);
    }

    void publish_cursor() {
        const auto style = hover_cursor_.poll(root_);
        if (!style)
            return;
        unsigned shape = XC_left_ptr;
        switch (*style) {
        case View::CursorStyle::pointer:
            shape = XC_hand2;
            break;
        case View::CursorStyle::crosshair:
            shape = XC_crosshair;
            break;
        case View::CursorStyle::text:
            shape = XC_xterm;
            break;
        case View::CursorStyle::grab:
        case View::CursorStyle::grabbing:
        case View::CursorStyle::multi_directional_resize:
            shape = XC_fleur;
            break;
        case View::CursorStyle::not_allowed:
            shape = XC_X_cursor;
            break;
        case View::CursorStyle::horizontal_resize:
            shape = XC_sb_h_double_arrow;
            break;
        case View::CursorStyle::vertical_resize:
            shape = XC_sb_v_double_arrow;
            break;
        case View::CursorStyle::top_left_resize:
        case View::CursorStyle::bottom_right_resize:
            shape = XC_bottom_right_corner;
            break;
        case View::CursorStyle::top_right_resize:
        case View::CursorStyle::bottom_left_resize:
            shape = XC_bottom_left_corner;
            break;
        default:
            break;
        }
        Cursor next = None;
        if (*style == View::CursorStyle::invisible) {
            const char transparent[] = {0};
            const Pixmap bitmap = XCreateBitmapFromData(display_, child_, transparent, 1, 1);
            if (bitmap) {
                XColor color{};
                next = XCreatePixmapCursor(display_, bitmap, bitmap, &color, &color, 0, 0);
                XFreePixmap(display_, bitmap);
            }
        } else {
            next = XCreateFontCursor(display_, shape);
        }
        if (!next)
            return;
        XDefineCursor(display_, child_, next);
        if (cursor_)
            XFreeCursor(display_, cursor_);
        cursor_ = next;
        XFlush(display_);
    }

    static uint16_t pointer_modifiers(unsigned state) {
        uint16_t modifiers = kModNone;
        if (state & ShiftMask)
            modifiers |= kModShift;
        if (state & ControlMask)
            modifiers |= kModCtrl;
        if (state & Mod1Mask)
            modifiers |= kModAlt;
        if (state & Mod4Mask)
            modifiers |= kModMeta;
        return modifiers;
    }

    Point pointer_point(int x, int y) const {
        const float scale = scale_ > 0.0f ? scale_ : 1.0f;
        return window_to_root_point({static_cast<float>(x) / scale, static_cast<float>(y) / scale});
    }

    static MouseButton pointer_button(unsigned button) {
        switch (button) {
        case Button1:
            return MouseButton::left;
        case Button2:
            return MouseButton::middle;
        case Button3:
            return MouseButton::right;
        default:
            return MouseButton::none;
        }
    }

    void handle_pointer_hover(int x, int y, unsigned state) {
        const auto point = pointer_point(x, y);
        hover_cursor_.set_pointer(point);
        deliver_hover_move(root_, point, pointer_modifiers(state));
    }

    void handle_pointer_press(const XButtonEvent& event) {
        // X11 wheel steps arrive as synthetic button presses, not as a
        // press/release gesture. Route them through the shared wheel path and
        // never leave a stale pointer capture behind.
        if (event.button == Button4 || event.button == Button5) {
            WheelHost wheel_host;
            deliver_mouse_wheel(root_, pointer_point(event.x, event.y), 0.0f,
                                event.button == Button4 ? -1.0f : 1.0f,
                                pointer_modifiers(event.state), wheel_host);
            return;
        }
        const auto button = pointer_button(event.button);
        if (button == MouseButton::none)
            return;
        const Point point = pointer_point(event.x, event.y);
        hover_cursor_.set_pointer(point);
        auto* target = root_.hit_test(point);
        if (auto* combo = enabled_open_popup_in(root_)) {
            float x = 0, y = 0, w = 0, h = 0;
            if (combo->dropdown_window_rect(x, y, w, h) && Rect{x, y, w, h}.contains(point))
                target = combo;
        }
        pointer_capture_.reset();
        pointer_button_ = button;
        if (!target || !transfer_input_focus(root_, target)) {
            pointer_button_ = MouseButton::none;
            return;
        }
        pointer_capture_.set(target);
        // A nested DAW editor wrapper may own the pointer immediately after a
        // press. Grab it from the child once the view tree accepts the target
        // so motion/release remain in this editor while the pointer leaves the
        // child during a drag.
        if (display_ &&
            XGrabPointer(display_, child_, True,
                         ButtonPressMask | ButtonReleaseMask | PointerMotionMask, GrabModeAsync,
                         GrabModeAsync, None, None, event.time) == GrabSuccess) {
            pointer_grabbed_ = true;
        }
        if (!deliver_mouse_down(root_, pointer_capture_.live_in(root_), point,
                                pointer_modifiers(event.state), 1, true, button))
            pointer_capture_.reset();
        if (!pointer_capture_.has_value() && pointer_grabbed_) {
            XUngrabPointer(display_, event.time);
            XFlush(display_);
            pointer_grabbed_ = false;
            pointer_button_ = MouseButton::none;
        }
    }

    void handle_pointer_motion(const XMotionEvent& event) {
        const Point point = pointer_point(event.x, event.y);
        hover_cursor_.set_pointer(point);
        const auto modifiers = pointer_modifiers(event.state);
        if (auto* target = pointer_capture_.live_in(root_)) {
            deliver_mouse_drag(root_, target, point, modifiers, 1, pointer_button_,
                               PointerAttributes{});
            return;
        }
        deliver_hover_move(root_, point, modifiers);
    }

    void handle_pointer_release(const XButtonEvent& event) {
        const auto button = pointer_button(event.button);
        if (button == MouseButton::none)
            return;
        auto* target = pointer_capture_.live_in(root_);
        if (!target) {
            pointer_capture_.reset();
            pointer_button_ = MouseButton::none;
            if (display_ && pointer_grabbed_) {
                XUngrabPointer(display_, event.time);
                XFlush(display_);
                pointer_grabbed_ = false;
            }
            return;
        }
        MouseUpHost host;
        if (button == MouseButton::left) {
            host.fire_click = [](const std::function<void()>& click_handler, const std::string&,
                                 uint16_t) {
                if (click_handler)
                    click_handler();
            };
        }
        deliver_mouse_up(root_, target, pointer_point(event.x, event.y),
                         pointer_modifiers(event.state), 1, host, button, PointerAttributes{});
        pointer_capture_.reset();
        pointer_button_ = MouseButton::none;
        if (display_ && pointer_grabbed_) {
            XUngrabPointer(display_, event.time);
            XFlush(display_);
            pointer_grabbed_ = false;
        }
    }

    // Mirror set_size()'s surface sizing for a size the host already applied
    // to the window, without the XResizeWindow. The event is in PHYSICAL
    // pixels. Our own set_size() comes back as a ConfigureNotify at the size it
    // set, which is a no-op here.
    bool handle_configure(uint32_t physical_w, uint32_t physical_h) {
        if (physical_w == pixel_w() && physical_h == pixel_h())
            return false;
        const auto logical = [this](uint32_t px) {
            return std::max(1u, static_cast<uint32_t>(static_cast<float>(px) / scale_ + 0.5f));
        };
        const uint32_t width = logical(physical_w);
        const uint32_t height = logical(physical_h);
        // Two window widths can be one logical width (1000 and 1001 px are both
        // 667 at 1.5x): the surfaces follow the window, but only a logical
        // change is news to the processor.
        const bool logical_changed = width != size_.width || height != size_.height;
        size_ = {width, height};
        physical_w_ = physical_w;
        physical_h_ = physical_h;
#ifdef PULP_HAS_SKIA
        if (gpu_surface_)
            gpu_surface_->resize(pixel_w(), pixel_h());
        if (skia_surface_)
            skia_surface_->resize(width, height, scale_);
#endif
        if (logical_changed && resize_cb_)
            resize_cb_(width, height);
        return true;
    }

    Point window_to_root_point(Point pt) const override {
        float sx, sy, tx, ty;
        if (!WindowHost::compute_design_viewport_transform(
                static_cast<float>(size_.width), static_cast<float>(size_.height),
                design_viewport_w_, design_viewport_h_, sx, sy, tx, ty,
                design_top_align_)) {
            return pt;
        }
        if (sx <= 0.0f || sy <= 0.0f) return pt;
        return {(pt.x - tx) / sx, (pt.y - ty) / sy};
    }

    // Outbound file drag (XDND source). The host owns its child window, so it can
    // be a standard XDND source — the X11 analogue of the macOS NSDraggingSession
    // and the Windows OLE DoDragDrop producers. Self-contained: grabs the pointer
    // and runs the XDND handshake until the drop completes or cancels.
    bool start_file_drag(const FileDragRequest& request) override {
        return run_xdnd_source(request);
    }

private:
    View& root_;
    Size size_;        // LOGICAL (DPI-independent) size; layout coordinate space
    // Presentation + diagnostics policy from the caller (WAH-13), shared
    // verbatim with the Windows host.
    Options options_{};
    Display* display_ = nullptr;
    int screen_ = 0;
    Window child_ = 0;
    GC gc_ = nullptr;
    std::atomic<bool> attached_{false};
    std::function<void()> idle_callback_;
    FrameClock frame_clock_;
    HostFramePump frame_pump_;
    bool needs_repaint_ = true;
    bool continuous_frames_ = false;
    bool in_frame_tick_ = false;
    bool keyboard_focus_owned_ = false;
    unsigned long restored_focus_serial_ = 0;
    Window previous_keyboard_focus_ = None;
    int previous_focus_revert_ = RevertToParent;
    HoverCursorTracker hover_cursor_;
    Cursor cursor_ = None;
    ViewCapture pointer_capture_;
    MouseButton pointer_button_ = MouseButton::none;
    bool pointer_grabbed_ = false;
    std::function<void(uint32_t, uint32_t)> resize_cb_;
    X11ResizeEcho resize_echo_;
    float design_viewport_w_ = 0.0f;
    float design_viewport_h_ = 0.0f;
    float fixed_aspect_ratio_ = 0.0f;
    bool design_top_align_ = false;
    float scale_ = 1.0f;  // HiDPI: logical→physical-pixel factor
    // The window's exact size while the DAW chose it; 0 derives it from size_.
    uint32_t physical_w_ = 0;
    uint32_t physical_h_ = 0;
    // FU-2: clip the repaint to the damaged rect against a retained scene.
    bool partial_repaint_enabled_ = false;

    // The size/scale/viewport this frame paints against. Shared shape with the
    // Windows host so both feed the same renderer.
    FrameGeometry frame_geometry() const {
        FrameGeometry g;
        g.width = static_cast<float>(size_.width);
        g.height = static_cast<float>(size_.height);
        if (physical_w_ != 0 && physical_h_ != 0) {
            // Paint the logical size the window really has (666.67 at 1.5x for
            // 1000 px), so the frame covers every physical pixel.
            g.physical_width = physical_w_;
            g.physical_height = physical_h_;
            g.width = static_cast<float>(physical_w_) / scale_;
            g.height = static_cast<float>(physical_h_) / scale_;
        }
        g.scale = scale_;
        g.design_width = design_viewport_w_;
        g.design_height = design_viewport_h_;
        g.design_top_align = design_top_align_;
        g.background_rgb = options_.background_rgb;
        return g;
    }

    // Physical pixel dimensions, from the geometry every frame is painted at,
    // so the window, the surfaces and the raster frame cannot disagree.
    uint32_t pixel_w() const {
        return frame_geometry().pixel_width();
    }
    uint32_t pixel_h() const {
        return frame_geometry().pixel_height();
    }

    // Give the window the pixels the frame has.
    void size_window() {
        if (!display_ || !child_)
            return;
        resize_echo_.note_self_resize(NextRequest(display_));
        XResizeWindow(display_, child_, pixel_w(), pixel_h());
        XFlush(display_);
    }

    // The desktop's scale: Xft.dpi / 96 from the X resource database, which is
    // what GTK, Qt and the desktops honor, else 1. The monitor's millimetres
    // are not used: no toolkit sizes windows by them, and this scale sizes the
    // editor's window. A host can always override it via set_scale_factor().
    static float detect_dpi_scale(Display* display) {
        if (char* rms = XResourceManagerString(display)) {
            XrmDatabase db = XrmGetStringDatabase(rms);
            if (db) {
                char* type = nullptr;
                XrmValue val{};
                float dpi = 0.0f;
                if (XrmGetResource(db, "Xft.dpi", "Xft.Dpi", &type, &val) &&
                    val.addr) {
                    dpi = static_cast<float>(atof(val.addr));
                }
                XrmDestroyDatabase(db);
                if (dpi > 0.0f) return sane_scale(dpi / 96.0f);
            }
        }
        return 1.0f;
    }

    // Clamp the detected scale to a reasonable HiDPI band so a bogus Xft.dpi
    // can't produce a 0.2× or 10× surface. Host overrides via
    // set_scale_factor() are NOT clamped.
    static float sane_scale(float s) {
        if (s < 0.5f) return 1.0f;   // implausibly small → assume unset
        if (s > 4.0f) return 4.0f;   // cap extreme values
        return s;
    }

    // ── XDND (X11 drag-and-drop) target state ────────────────────────────
    // Atoms interned once in init_xdnd(). 0 (None) until interned.
    Atom xa_XdndAware_ = 0;
    Atom xa_XdndEnter_ = 0;
    Atom xa_XdndPosition_ = 0;
    Atom xa_XdndStatus_ = 0;
    Atom xa_XdndLeave_ = 0;
    Atom xa_XdndDrop_ = 0;
    Atom xa_XdndFinished_ = 0;
    Atom xa_XdndSelection_ = 0;
    Atom xa_XdndActionCopy_ = 0;
    Atom xa_XdndTypeList_ = 0;
    Atom xa_text_uri_list_ = 0;
    Atom xa_UTF8_STRING_ = 0;
    Atom xa_pulp_xdnd_prop_ = 0;  // our property the selection lands in

    // Per-drag hover state owned by this host (one in-flight pointer), routed
    // through the shared dispatch core — never a process global.
    DragSession drag_session_;

    // In-flight XDND source/transfer state, valid between XdndEnter and the
    // XdndFinished we send after a drop. Reset on Leave / after Finished.
    Window xdnd_source_ = 0;          // the source client's window
    int xdnd_source_version_ = 0;     // min(our v5, source's advertised version)
    Atom xdnd_chosen_type_ = 0;       // type we asked the source to convert to
    int xdnd_drop_root_x_ = 0;        // last XdndPosition pointer (root coords)
    int xdnd_drop_root_y_ = 0;
    bool xdnd_drop_pending_ = false;  // awaiting SelectionNotify after XdndDrop

    // Intern the XDND atoms and advertise the child window as an XDND-aware
    // target (version 5). Safe no-op without display_/child_.
    // ── Outbound XDND drag source ────────────────────────────────────────────
    // Read a window's advertised XdndAware protocol version (0 if not aware).
    int xdnd_aware_version(Window w) const {
        Atom type = None; int fmt = 0; unsigned long n = 0, after = 0;
        unsigned char* data = nullptr;
        int ver = 0;
        if (XGetWindowProperty(display_, w, xa_XdndAware_, 0, 1, False, AnyPropertyType,
                               &type, &fmt, &n, &after, &data) == Success) {
            if (data && type != None && fmt == 32 && n >= 1)
                ver = static_cast<int>(reinterpret_cast<long*>(data)[0]);
        }
        if (data) XFree(data);
        return ver;
    }

    // The XdndAware target under a root-space pointer: descend to the deepest
    // window, then walk up until an XdndAware ancestor is found.
    Window xdnd_target_at(int rx, int ry, int* version_out) const {
        Window root = RootWindow(display_, screen_);
        Window cur = root, child = root;
        int wx = 0, wy = 0;
        while (child != None &&
               XTranslateCoordinates(display_, root, cur, rx, ry, &wx, &wy, &child)) {
            if (child == None) break;
            cur = child;
        }
        for (Window w = cur; w != None;) {
            int ver = xdnd_aware_version(w);
            if (ver > 0) { if (version_out) *version_out = ver < 5 ? ver : 5; return w; }
            Window r = 0, parent = 0, *kids = nullptr; unsigned int nk = 0;
            if (!XQueryTree(display_, w, &r, &parent, &kids, &nk)) break;
            if (kids) XFree(kids);
            if (w == r || parent == None) break;
            w = parent;
        }
        return None;
    }

    void xdnd_send(Window target, Atom message, long d0, long d1, long d2,
                   long d3, long d4) const {
        XEvent e{};
        e.xclient.type = ClientMessage;
        e.xclient.display = display_;
        e.xclient.window = target;
        e.xclient.message_type = message;
        e.xclient.format = 32;
        e.xclient.data.l[0] = d0; e.xclient.data.l[1] = d1; e.xclient.data.l[2] = d2;
        e.xclient.data.l[3] = d3; e.xclient.data.l[4] = d4;
        XSendEvent(display_, target, False, NoEventMask, &e);
    }

    // Serve our text/uri-list payload to a target that requested the selection.
    void xdnd_serve_selection(const XSelectionRequestEvent& req,
                              const std::string& uri_list) const {
        XEvent note{};
        note.xselection.type = SelectionNotify;
        note.xselection.display = req.display;
        note.xselection.requestor = req.requestor;
        note.xselection.selection = req.selection;
        note.xselection.target = req.target;
        note.xselection.time = req.time;
        note.xselection.property = None;
        if (req.target == xa_text_uri_list_ && req.property != None) {
            XChangeProperty(display_, req.requestor, req.property, req.target, 8,
                            PropModeReplace,
                            reinterpret_cast<const unsigned char*>(uri_list.data()),
                            static_cast<int>(uri_list.size()));
            note.xselection.property = req.property;
        }
        XSendEvent(display_, req.requestor, False, NoEventMask, &note);
    }

    // Run the XDND source handshake until the drop commits or cancels. Bounded by
    // a wall-clock deadline so a buggy/unresponsive target can never wedge the
    // grabbed pointer. Returns true if a target accepted the drop.
    bool run_xdnd_source(const FileDragRequest& request) {
        if (!display_ || !child_ || request.file_paths.empty()) return false;
        const std::string uri_list = xdnd::build_uri_list(request.file_paths);
        if (uri_list.empty()) return false;

        XSetSelectionOwner(display_, xa_XdndSelection_, child_, CurrentTime);
        if (XGetSelectionOwner(display_, xa_XdndSelection_) != child_) return false;

        if (XGrabPointer(display_, child_, True,
                         ButtonReleaseMask | PointerMotionMask,
                         GrabModeAsync, GrabModeAsync, None, None,
                         CurrentTime) != GrabSuccess) {
            return false;
        }

        Window target = None;
        int target_ver = 0;
        bool accepted = false;  // last XdndStatus accept bit
        bool dropped = false;   // we have sent XdndDrop
        bool result = false;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(60);

        XEvent ev;
        while (std::chrono::steady_clock::now() < deadline) {
            if (XPending(display_) == 0) { usleep(2000); continue; }
            XNextEvent(display_, &ev);

            if (ev.type == MotionNotify && !dropped) {
                const int rx = ev.xmotion.x_root, ry = ev.xmotion.y_root;
                int ver = 0;
                const Window t = xdnd_target_at(rx, ry, &ver);
                if (t != target) {
                    if (target != None)
                        xdnd_send(target, xa_XdndLeave_,
                                  static_cast<long>(child_), 0, 0, 0, 0);
                    target = t; target_ver = ver; accepted = false;
                    if (target != None)
                        xdnd_send(target, xa_XdndEnter_, static_cast<long>(child_),
                                  (static_cast<long>(target_ver) << 24),
                                  static_cast<long>(xa_text_uri_list_), 0, 0);
                }
                if (target != None)
                    xdnd_send(target, xa_XdndPosition_, static_cast<long>(child_), 0,
                              (rx << 16) | (ry & 0xFFFF),
                              static_cast<long>(ev.xmotion.time),
                              static_cast<long>(xa_XdndActionCopy_));
            } else if (ev.type == ClientMessage) {
                if (ev.xclient.message_type == xa_XdndStatus_) {
                    accepted = (ev.xclient.data.l[1] & 1L) != 0;
                } else if (ev.xclient.message_type == xa_XdndFinished_) {
                    result = dropped && (ev.xclient.data.l[1] & 1L) != 0;
                    break;
                }
            } else if (ev.type == SelectionRequest) {
                if (ev.xselectionrequest.selection == xa_XdndSelection_)
                    xdnd_serve_selection(ev.xselectionrequest, uri_list);
            } else if (ev.type == ButtonRelease && ev.xbutton.button == Button1) {
                if (target != None && accepted) {
                    xdnd_send(target, xa_XdndDrop_, static_cast<long>(child_), 0,
                              static_cast<long>(ev.xbutton.time), 0, 0);
                    dropped = true;  // keep pumping for the serve + XdndFinished
                } else {
                    if (target != None)
                        xdnd_send(target, xa_XdndLeave_,
                                  static_cast<long>(child_), 0, 0, 0, 0);
                    break;
                }
            }
        }

        XUngrabPointer(display_, CurrentTime);
        // Relinquish XdndSelection ownership now the drag is over. The success
        // path has already served the requestor before XdndFinished arrives, so
        // dropping ownership here is safe; the timeout/cancel paths would
        // otherwise leak ownership until the next drag re-claims it. (xdnd_target_at
        // already validates XdndAware before XdndEnter, so no stray enter reaches
        // a non-XDND app.)
        XSetSelectionOwner(display_, xa_XdndSelection_, None, CurrentTime);
        XFlush(display_);
        return result;
    }

    void init_xdnd() {
        if (!display_ || !child_) return;
        xa_XdndAware_ = XInternAtom(display_, "XdndAware", False);
        xa_XdndEnter_ = XInternAtom(display_, "XdndEnter", False);
        xa_XdndPosition_ = XInternAtom(display_, "XdndPosition", False);
        xa_XdndStatus_ = XInternAtom(display_, "XdndStatus", False);
        xa_XdndLeave_ = XInternAtom(display_, "XdndLeave", False);
        xa_XdndDrop_ = XInternAtom(display_, "XdndDrop", False);
        xa_XdndFinished_ = XInternAtom(display_, "XdndFinished", False);
        xa_XdndSelection_ = XInternAtom(display_, "XdndSelection", False);
        xa_XdndActionCopy_ = XInternAtom(display_, "XdndActionCopy", False);
        xa_XdndTypeList_ = XInternAtom(display_, "XdndTypeList", False);
        xa_text_uri_list_ = XInternAtom(display_, "text/uri-list", False);
        xa_UTF8_STRING_ = XInternAtom(display_, "UTF8_STRING", False);
        xa_pulp_xdnd_prop_ = XInternAtom(display_, "PULP_XDND_SELECTION", False);

        // Advertise XDND v5 support on the child window.
        const long version = 5;
        XChangeProperty(display_, child_, xa_XdndAware_, XA_ATOM, 32,
                        PropModeReplace,
                        reinterpret_cast<const unsigned char*>(&version), 1);
    }

    // Read the absolute (root-window) origin of the child window so XdndPosition
    // root coordinates can be converted to child-local coordinates.
    void child_root_origin(int& x, int& y) const {
        x = 0;
        y = 0;
        if (!display_ || !child_) return;
        Window root_win = RootWindow(display_, screen_);
        Window dummy_child = 0;
        int rx = 0, ry = 0;
        if (XTranslateCoordinates(display_, child_, root_win, 0, 0, &rx, &ry,
                                  &dummy_child)) {
            x = rx;
            y = ry;
        }
    }

    // Map an XdndPosition root point to the root-view coordinate space the
    // dispatch core expects: root → child-local (subtract child origin) →
    // window_to_root_point (design-viewport inverse). Mirrors the mac producer.
    Point xdnd_root_to_view(int root_x, int root_y) const {
        int ox = 0, oy = 0;
        child_root_origin(ox, oy);
        Point local = xdnd::root_to_child_local(root_x, root_y, ox, oy);
        // X11 reports physical pixels; window_to_root_point() expects logical
        // coordinates, so divide by the HiDPI scale first (mirrors the Win
        // host's ScreenToClient ÷ scale path). At scale 1.0 this is a no-op.
        const float s = scale_ > 0.0f ? scale_ : 1.0f;
        return window_to_root_point({local.x / s, local.y / s});
    }

    // Read the source's offered types. XdndEnter packs up to 3 types inline
    // (data.l[2..4]); when the low bit of data.l[1] is set, the full list lives
    // in the XdndTypeList property on the source window.
    std::vector<Atom> read_offered_types(const XClientMessageEvent& msg) {
        std::vector<Atom> types;
        const bool more = (msg.data.l[1] & 1) != 0;
        if (more) {
            Window source = static_cast<Window>(msg.data.l[0]);
            Atom actual_type = 0;
            int actual_format = 0;
            unsigned long nitems = 0, bytes_after = 0;
            unsigned char* prop = nullptr;
            if (XGetWindowProperty(display_, source, xa_XdndTypeList_, 0, 1024,
                                   False, XA_ATOM, &actual_type, &actual_format,
                                   &nitems, &bytes_after, &prop) == Success &&
                prop) {
                const Atom* atoms = reinterpret_cast<const Atom*>(prop);
                for (unsigned long i = 0; i < nitems; ++i) types.push_back(atoms[i]);
                XFree(prop);
            }
        } else {
            for (int i = 2; i <= 4; ++i) {
                Atom a = static_cast<Atom>(msg.data.l[i]);
                if (a != None) types.push_back(a);
            }
        }
        return types;
    }

    // Pick the best target type from the offered list: prefer files
    // (text/uri-list), fall back to UTF8 text. None (0) if neither is offered.
    Atom choose_type(const std::vector<Atom>& offered) const {
        for (Atom a : offered)
            if (a == xa_text_uri_list_) return xa_text_uri_list_;
        for (Atom a : offered)
            if (a == xa_UTF8_STRING_) return xa_UTF8_STRING_;
        return None;
    }

    void send_xdnd_status(Window source, bool accept) {
        XEvent reply;
        std::memset(&reply, 0, sizeof(reply));
        reply.xclient.type = ClientMessage;
        reply.xclient.display = display_;
        reply.xclient.window = source;
        reply.xclient.message_type = xa_XdndStatus_;
        reply.xclient.format = 32;
        reply.xclient.data.l[0] = static_cast<long>(child_);
        // bit0: accept; bit1: send XdndPosition for every motion (we set it so
        // we keep getting position updates for hover feedback).
        reply.xclient.data.l[1] = accept ? 3 : 0;
        reply.xclient.data.l[2] = 0;  // empty rect → always send Position
        reply.xclient.data.l[3] = 0;
        reply.xclient.data.l[4] =
            accept ? static_cast<long>(xa_XdndActionCopy_) : 0;
        XSendEvent(display_, source, False, NoEventMask, &reply);
        XFlush(display_);
    }

    void send_xdnd_finished(Window source, bool accepted) {
        XEvent reply;
        std::memset(&reply, 0, sizeof(reply));
        reply.xclient.type = ClientMessage;
        reply.xclient.display = display_;
        reply.xclient.window = source;
        reply.xclient.message_type = xa_XdndFinished_;
        reply.xclient.format = 32;
        reply.xclient.data.l[0] = static_cast<long>(child_);
        // v5: bit0 = accepted; data.l[2] = action performed.
        reply.xclient.data.l[1] = accepted ? 1 : 0;
        reply.xclient.data.l[2] =
            accepted ? static_cast<long>(xa_XdndActionCopy_) : 0;
        XSendEvent(display_, source, False, NoEventMask, &reply);
        XFlush(display_);
    }

    void reset_xdnd_drag() {
        xdnd_source_ = 0;
        xdnd_source_version_ = 0;
        xdnd_chosen_type_ = 0;
        xdnd_drop_pending_ = false;
        dispatch_drag_exit(root_, drag_session_);
    }

    void handle_client_message(const XClientMessageEvent& msg) {
        if (msg.message_type == xa_XdndEnter_) {
            xdnd_source_ = static_cast<Window>(msg.data.l[0]);
            xdnd_source_version_ =
                static_cast<int>((msg.data.l[1] >> 24) & 0xff);
            auto offered = read_offered_types(msg);
            xdnd_chosen_type_ = choose_type(offered);
            return;
        }
        if (msg.message_type == xa_XdndPosition_) {
            Window source = static_cast<Window>(msg.data.l[0]);
            xdnd_drop_root_x_ = static_cast<int>((msg.data.l[2] >> 16) & 0xffff);
            xdnd_drop_root_y_ = static_cast<int>(msg.data.l[2] & 0xffff);
            const bool can_accept = xdnd_chosen_type_ != None;
            if (can_accept) {
                // Hover feedback through the shared dispatch core. The data's
                // concrete payload isn't known until the drop, so feed a typed
                // shell (files vs text) so DropReceivers can highlight.
                DropData hover;
                hover.type = (xdnd_chosen_type_ == xa_text_uri_list_)
                                 ? DropData::Type::files
                                 : DropData::Type::text;
                dispatch_drag_move(root_, drag_session_, hover,
                                   xdnd_root_to_view(xdnd_drop_root_x_,
                                                     xdnd_drop_root_y_));
            }
            send_xdnd_status(source, can_accept);
            return;
        }
        if (msg.message_type == xa_XdndLeave_) {
            reset_xdnd_drag();
            return;
        }
        if (msg.message_type == xa_XdndDrop_) {
            Window source = static_cast<Window>(msg.data.l[0]);
            if (xdnd_chosen_type_ == None) {
                // Nothing droppable was offered — finish without accepting.
                send_xdnd_finished(source, false);
                reset_xdnd_drag();
                return;
            }
            xdnd_drop_pending_ = true;
            Time t = (xdnd_source_version_ >= 1)
                         ? static_cast<Time>(msg.data.l[2])
                         : CurrentTime;
            // Ask the source to convert the selection to our chosen type; the
            // payload arrives later as a SelectionNotify.
            XConvertSelection(display_, xa_XdndSelection_, xdnd_chosen_type_,
                              xa_pulp_xdnd_prop_, child_, t);
            XFlush(display_);
            return;
        }
    }

    void handle_selection_notify(const XSelectionEvent& sel) {
        if (!xdnd_drop_pending_) return;
        if (sel.property == None) {
            // Source failed to convert — finish unaccepted.
            if (xdnd_source_) send_xdnd_finished(xdnd_source_, false);
            reset_xdnd_drag();
            return;
        }

        Atom actual_type = 0;
        int actual_format = 0;
        unsigned long nitems = 0, bytes_after = 0;
        unsigned char* prop = nullptr;
        std::string payload;
        if (XGetWindowProperty(display_, child_, sel.property, 0, 0x7fffffff,
                               True /* delete */, AnyPropertyType, &actual_type,
                               &actual_format, &nitems, &bytes_after,
                               &prop) == Success &&
            prop) {
            payload.assign(reinterpret_cast<const char*>(prop),
                           static_cast<size_t>(nitems));
            XFree(prop);
        }

        DropData data;
        if (xdnd_chosen_type_ == xa_text_uri_list_) {
            data.type = DropData::Type::files;
            data.file_paths = xdnd::parse_uri_list(payload);
        } else {
            data.type = DropData::Type::text;
            data.text = payload;
        }

        const bool consumed = dispatch_drop(
            root_, drag_session_, data,
            xdnd_root_to_view(xdnd_drop_root_x_, xdnd_drop_root_y_));

        if (xdnd_source_) send_xdnd_finished(xdnd_source_, consumed);
        reset_xdnd_drag();
    }

#ifdef PULP_HAS_SKIA
    std::unique_ptr<render::GpuSurface> gpu_surface_;
    std::unique_ptr<render::SkiaSurface> skia_surface_;
    render::GpuSurface::X11NativeHandle x11_handle_{};
    PluginFrameRenderer frame_renderer_;

    // Tear the surface pair down and tell every consumer BEFORE the objects
    // die. Same contract as the Windows host — consumers hold a raw
    // GpuSurface*, so publishing after the reset would leave a window in which
    // the pointer is dangling but still "current".
    //
    // `next_state` matters: `unavailable` is what the CPU-fallback diagnostic
    // warns on, so a teardown that will rebuild must publish `pending`.
    void release_gpu_surfaces(GpuSurfaceState next_state) {
        publish_gpu_surface(nullptr, next_state);
        skia_surface_.reset();
        gpu_surface_.reset();
    }

    // Rebuild the surface pair in place after a drawable goes bad mid-session.
    void recreate_gpu_surfaces() {
        release_gpu_surfaces(GpuSurfaceState::pending);
        init_gpu(static_cast<float>(size_.width),
                 static_cast<float>(size_.height));
    }

    void init_gpu(float width, float height) {
        if (!display_ || !child_) {
            publish_gpu_surface(nullptr, GpuSurfaceState::unavailable);
            return;
        }
        x11_handle_.display = display_;
        x11_handle_.window = static_cast<unsigned long>(child_);

        FrameGeometry geometry = frame_geometry();
        geometry.width = width;    // the caller may be mid-resize
        geometry.height = height;
        const char* env = std::getenv("PULP_PARTIAL_REPAINT");
        auto surfaces = create_editor_surfaces(
            &x11_handle_, geometry, options_.present_policy,
            options_.enable_gpu_timing, env && env[0] == '1', "X11PluginViewHost");

        // Snapshot validity before moving the owning pointers.  `ok()` checks
        // both surfaces; after the moves the temporary is necessarily empty,
        // which used to turn every successful GPU initialization into a false
        // CPU-fallback report.
        const bool surfaces_ok = surfaces.ok();
        partial_repaint_enabled_ = surfaces.partial_repaint;
        gpu_surface_ = std::move(surfaces.gpu);
        skia_surface_ = std::move(surfaces.skia);
        if (!surfaces_ok) {
            publish_gpu_surface(nullptr, GpuSurfaceState::unavailable);
            return;
        }

        damage_.mark_full();  // a new surface has no previous frame to preserve
        publish_gpu_surface(gpu_surface_.get(), GpuSurfaceState::ready);
    }

    void paint_scene(canvas::Canvas& canvas, const Rect* clip = nullptr) {
        paint_plugin_scene(canvas, root_, frame_geometry(), clip);
    }

    bool render_frame_gpu(std::vector<uint8_t>* cap, uint32_t* cap_w, uint32_t* cap_h,
                          bool run_idle_callback = true) {
        if (!gpu_surface_ || !skia_surface_) return false;

        PluginFrameRenderer::Request request;
        request.root = &root_;
        request.geometry = frame_geometry();
        request.partial_repaint = partial_repaint_enabled_;
        request.idle = run_idle_callback ? idle_callback_ : std::function<void()>{};
        request.capture = cap;
        request.capture_width = cap_w;
        request.capture_height = cap_h;

        const auto frame =
            frame_renderer_.render(*gpu_surface_, *skia_surface_, damage_, request);

        // Identical failure policy to the Windows host, because it is the same
        // code. Only the native reaction differs (X11 has no InvalidateRect;
        // the caller falls through to the raster path on a false return).
        if (frame.should_recreate_surface) {
            runtime::log_warn(
                "X11PluginViewHost: frame did not reach the drawable "
                "(attempt {} of {}); recreating GPU surfaces",
                frame_renderer_.consecutive_recreates(),
                PluginFrameRenderer::kMaxConsecutiveRecreates);
            recreate_gpu_surfaces();
        } else if (frame.gpu_path_exhausted) {
            runtime::log_error(
                "X11PluginViewHost: GPU presentation failed {} times in a row; "
                "falling back to CPU raster for this editor",
                PluginFrameRenderer::kMaxConsecutiveRecreates);
            release_gpu_surfaces(GpuSurfaceState::unavailable);
        }

        if (!frame.reached_output()) return false;
        return cap ? frame.readback_ok : true;
    }

    // Render the scene to RGBA via pure Skia raster (no GPU). The buffer is
    // sized at PHYSICAL pixels (logical × scale) and the logical→pixel scale is
    // applied as a canvas transform, so paint_scene keeps working in logical
    // units — the raster fallback / headless capture is crisp on HiDPI and
    // matches the GPU surface's pixel resolution. out_w/out_h get the pixel
    // dims. Empty on failure.
    std::vector<uint8_t> raster_render(uint32_t* out_w, uint32_t* out_h,
                                       bool run_idle_callback = true) {
        if (run_idle_callback && idle_callback_)
            idle_callback_();
        return raster_plugin_scene_rgba(root_, frame_geometry(), out_w, out_h);
    }

    // Live CPU present: raster the scene, convert RGBA -> the X visual's pixel
    // format (assume 32-bit BGRX TrueColor, the common case), and XPutImage.
    void present_raster(bool run_idle_callback = true) {
        // Same contract as the GPU path: consume the damage for this frame and
        // put it back on any path that does not reach XPutImage, so a failed
        // raster frame does not silently retire a region nobody presented.
        const PendingDamage::Snapshot consumed = damage_.take();
        uint32_t w = 0, h = 0;
        auto rgba = raster_render(&w, &h, run_idle_callback);
        if (rgba.empty()) {
            damage_.restore(consumed);
            return;
        }

        Visual* visual = DefaultVisual(display_, screen_);
        int depth = DefaultDepth(display_, screen_);
        // Build a 32-bit BGRA buffer for XImage (X expects BGRX on little-endian
        // TrueColor visuals). XDestroyImage frees this buffer.
        auto* buf = static_cast<char*>(malloc(static_cast<size_t>(w) * h * 4u));
        if (!buf) {
            damage_.restore(consumed);
            return;
        }
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            uint8_t r = rgba[i * 4 + 0], g = rgba[i * 4 + 1], b = rgba[i * 4 + 2];
            buf[i * 4 + 0] = static_cast<char>(b);
            buf[i * 4 + 1] = static_cast<char>(g);
            buf[i * 4 + 2] = static_cast<char>(r);
            buf[i * 4 + 3] = 0;
        }
        XImage* img = XCreateImage(display_, visual, static_cast<unsigned>(depth),
                                   ZPixmap, 0, buf, w, h, 32, 0);
        if (!img) {
            free(buf);
            damage_.restore(consumed);
            return;
        }
        XPutImage(display_, child_, gc_, img, 0, 0, 0, 0, w, h);
        XFlush(display_);
        XDestroyImage(img);  // frees buf
    }

#endif  // PULP_HAS_SKIA
};

}  // namespace

// Strong definition of the registration hook (the stub's no-op default is
// compiled out via PULP_HAS_PLATFORM_PLUGIN_VIEW_HOST). Idempotent: installs the
// X11 factory only if no factory is already registered.
void register_platform_plugin_view_host() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (PluginViewHost::has_factory()) return;
        PluginViewHost::set_factory(
            [](View& root, const PluginViewHost::Options& opts)
                -> std::unique_ptr<PluginViewHost> {
                return std::make_unique<X11PluginViewHost>(root, opts);
            });
    });
}

}  // namespace pulp::view
