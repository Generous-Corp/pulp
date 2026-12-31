#pragma once

#include <cstddef>

#include <pulp/view/pending_damage.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/view_lifecycle.hpp>
#include <memory>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include <pulp/platform/gpu_fwd.hpp>

namespace pulp::view {

class NativeViewHost;

namespace detail {
/// Observer list behind PluginViewHost::observe_gpu_surface(). Held by
/// shared_ptr in the host and weak_ptr in each subscription, so neither
/// destruction order is a use-after-free.
class GpuSurfaceObserverRegistry;

/// A lite editor binary (pulp_add_plugin LITE_EDITOR) is built without the GPU
/// host. When its editor asks for one anyway (a scripted UI, or a view whose
/// requires_gpu_host() is true), PluginViewHost::create notes the request here
/// and opens the CoreGraphics host. The first request in the process logs a
/// warning naming the fix; every request is counted. Returns true for the
/// request that logged.
bool note_lite_host_gpu_request();
/// Requests noted by note_lite_host_gpu_request() in this process.
std::size_t lite_host_gpu_request_count() noexcept;
}  // namespace detail

// Platform-specific handle types
#ifdef __APPLE__
using NativeViewHandle = void*; // NSView* (macOS) or UIView* (iOS)
#elif defined(_WIN32)
using NativeViewHandle = void*; // HWND
#else
using NativeViewHandle = void*; // X11 Window or nullptr
#endif

/// The background a plug-in editor host paints when the plug-in has not
/// declared its own (`Processor::editor_background()`): RGB 30,30,46, which is
/// also `Theme::dark()`'s `bg.primary`. See `PluginViewHost::Options::background_rgb`.
inline constexpr std::uint32_t kEditorHostClearRgb = 0x1E1E2E;

// Channel spellings of the same default. Every Pulp host -- the standalone
// window hosts and all four plug-in editor hosts -- seeds this opaque dark
// background so no clear/undefined composite flashes before the first GPU
// frame lands, and so the letterbox bars around a design viewport match the
// editor rather than the DAW's own window content. It is defined here, beside
// the packed value, because the standalone window hosts in view-core and the
// plug-in editor hosts in the Pulp-kept layer both paint it; macOS derives its
// NSColor and CGColor spellings from these (window_host_mac_internal.hpp).
inline constexpr std::uint8_t kEditorHostClearR = (kEditorHostClearRgb >> 16) & 0xff;
inline constexpr std::uint8_t kEditorHostClearG = (kEditorHostClearRgb >> 8) & 0xff;
inline constexpr std::uint8_t kEditorHostClearB = kEditorHostClearRgb & 0xff;

// Hosts a View tree inside a DAW plugin window
// Creates a platform-native child view that paints the widget hierarchy
class PluginViewHost {
public:
    struct Size {
        uint32_t width = 400;
        uint32_t height = 300;
    };

    /// How a host presents finished frames (WAH-13).
    ///
    /// This was an unexplained `cfg.vsync = false` buried in the Windows host
    /// and an unexplained `true` elsewhere. Two different hosts had two
    /// different answers with no shared statement of WHY, which is how a
    /// measured fix in one place fails to reach the other.
    enum class PresentPolicy {
        /// Block until the display's next refresh (Fifo). Correct for a host
        /// that OWNS its frame loop — a standalone window driven by a display
        /// link, where pacing to the refresh is the point.
        vsync,
        /// Do not block on acquire (Mailbox, then Immediate, then Fifo).
        /// Correct for an EMBEDDED editor: it renders synchronously from the
        /// DAW's paint message, on the DAW's UI thread, and the DAW already
        /// composites at its own cadence. Blocking there stalls the message
        /// pump that delivers further input.
        ///
        /// Measured on the REAPER VM during a knob drag (Perfetto): the frame's
        /// own work was ~2 ms (paint ~1 ms, submit ~1 ms, present ~0.1 ms)
        /// while whole frames took 19-45 ms — the difference was all acquire.
        /// Seven frames were produced across eight drag sweeps.
        ///
        /// On macOS this does not currently avoid vsync pacing: Dawn's Metal
        /// swapchain can only toggle `CAMetalLayer.displaySyncEnabled`, and
        /// Mailbox leaves it on exactly as Fifo does, so the preferred
        /// Mailbox still waits for a free drawable in acquire.
        nonblocking,
    };

    struct Options {
        Size size = {400, 300};
        bool use_gpu = false;  ///< Use GPU rendering (Dawn/Skia Graphite) instead of CoreGraphics

        /// Presentation policy for this host. Embedded plug-in editors default
        /// to `nonblocking` because that is what every plug-in host IS; a
        /// standalone window host overrides to `vsync`.
        PresentPolicy present_policy = PresentPolicy::nonblocking;

        /// Enable GPU timing instrumentation (Dawn timestamp queries).
        ///
        /// OFF by default, and that default is load-bearing. Dawn gates
        /// `writeTimestamp` behind the `allow_unsafe_apis` toggle, so
        /// requesting timestamps silently relaxes the device's validation
        /// posture for ORDINARY RENDERING. Enabling a diagnostic must be a
        /// decision, not a side effect of the adapter happening to advertise a
        /// feature.
        bool enable_gpu_timing = false;

        /// The editor's own background, 0xRRGGBB. The host paints it wherever
        /// the view tree does not: the native layer before the first frame,
        /// every frame before the editor's document has mounted, and the
        /// letterbox bars around a pinned design viewport. Format adapters fill
        /// it from `ViewBridge::editor_background_rgb()`, so the first thing a
        /// DAW shows is the plug-in's own colour rather than a framework
        /// default.
        std::uint32_t background_rgb = kEditorHostClearRgb;
    };

    // Create a plugin view host for the given view tree.
    //
    // create(), set_factory(), clear_factory(), has_factory(), and
    // register_platform_plugin_view_host() are declared here but DEFINED in pulp-view-tooling,
    // together with the platform hosts. A target
    // that links only pulp-view-core can subclass PluginViewHost but cannot create one.
    //
    // Platform support:
    //   - macOS: NSView-backed impl in plugin_view_host_mac.mm, including
    //     native child-view attach/bounds/detach.
    //   - iOS: UIView-backed impl in plugin_view_host_ios.mm, including
    //     native child-view attach/bounds/detach.
    //   - Windows/Linux: native child-window hosts are registered on demand.
    //   - Android or custom hosts: host app registers a factory via
    //     set_factory(). Without a factory, create() returns nullptr
    //     explicitly.
    static std::unique_ptr<PluginViewHost> create(View& root, Size size);
    static std::unique_ptr<PluginViewHost> create(View& root, const Options& options);

    // Host-registered factory. Installed by built-in platform hosts or by
    // embedding apps on targets without a built-in host.
    using Factory = std::function<std::unique_ptr<PluginViewHost>(
        View& root, const Options& options)>;
    static void set_factory(Factory factory);
    static void clear_factory();
    static bool has_factory();

    /// Out-of-line, and NOT trivial: it clears the back-pointer of every
    /// NativeViewHost still attached to this host. See the registry at the
    /// bottom of this class.
    virtual ~PluginViewHost();

    // Get the native view handle to pass to the DAW host. A non-null host view
    // does not by itself guarantee that this host can also embed other native
    // child views; callers must branch on attach_native_child_view().
    virtual NativeViewHandle native_handle() = 0;

    // Begin a native OUTBOUND file drag from this host's window (drag audio out
    // to Finder/Explorer, a Canvas, another app). Default: unsupported → false.
    //
    // This is the host-owned drag path, distinct from the free function
    // `begin_file_drag(native_view, request)` in drag_drop.hpp. macOS leaves
    // this at the default and uses the free NSDraggingSession backend via
    // native_handle(); Windows (OLE IDataObject/DoDragDrop) and Linux (XDND)
    // override it because their drag needs host-owned native state — the HWND,
    // or the Display* connection plus the interned Xdnd atoms — that the free
    // function does not receive. `View::start_file_drag()` tries this first and
    // only falls back to the free backend when it returns false. Call
    // synchronously from within the pointer interaction that initiates the drag.
    virtual bool start_file_drag(const FileDragRequest& request) {
        (void)request;
        return false;
    }

    // Attach this view to a parent native view (the DAW's editor window)
    virtual void attach_to_parent(NativeViewHandle parent) = 0;

    // Attempt to attach to `parent` and report whether this host ended up
    // attached. The default composes the existing `attach_to_parent()` command
    // with the `is_attached()` query, so every host gets a success signal for
    // free; a host can override to report a more precise outcome. Foreign-host
    // embedders (the flat-C embedding SDK) use this to decide whether to fire
    // `ViewBridge::notify_attached()` — they must NOT fire it when attach failed,
    // or the editor open/close lifecycle goes unbalanced. Call on the UI thread.
    [[nodiscard]] virtual bool try_attach_to_parent(NativeViewHandle parent) {
        attach_to_parent(parent);
        return is_attached();
    }

    // True when this host's native view is currently parented (i.e. attach
    // succeeded and detach has not run). Default is conservative: a host that
    // has not opted into attachment observability reports false, so callers
    // never treat an unknown host as attached. Apple hosts override this to
    // reflect the real native view-hierarchy state. Query on the UI thread.
    virtual bool is_attached() const noexcept { return false; }

    // Detach from parent
    virtual void detach() = 0;

    /// End an editor's host: its callbacks stop and it leaves its native parent
    /// now. It is destroyed at once too, unless this runs inside one of the
    /// host's own calls (an input event, a frame); then it is destroyed when
    /// that call has returned (`EditorCallScope`). Call this before the root
    /// view is released.
    static void close(std::unique_ptr<PluginViewHost> host) {
        if (!host)
            return;
        host->set_resize_callback({});
        host->detach();
        host->set_idle_callback({});
        EditorCallScope::release(std::move(host));
    }

    // Request a repaint (call when parameters change)
    virtual void repaint() = 0;

    // Present one frame of the current tree NOW, before the host shows the
    // view, so the first thing it composites is that frame rather than the
    // backing layer's colour. `ViewBridge::prepare_first_frame()` calls this
    // once the document is mounted (content-first open). A host that can paint
    // before its first display pass (the macOS GPU host draws into its
    // CAMetalLayer) does so and returns true; the macOS GPU host waits when
    // its view has no window yet, presents the frame as the view joins one, at
    // that window's scale, and returns false. A host that only paints from the
    // platform's display pass marks itself dirty, so that first pass draws the
    // tree, and returns false. Main thread only.
    virtual bool present_first_frame() {
        repaint();
        return false;
    }

    // ── Bounded repaint damage ──────────────────────────────────────────
    //
    // Mirrors WindowHost's pending-damage surface so `View::request_repaint(Rect)`
    // has somewhere to put a bounded rect on the PLUG-IN path. Without this the
    // producer discarded the rect and fell back to a full repaint, which made
    // partial repaint unreachable for every plug-in editor on every platform.
    //
    // Damage only ever SHRINKS a repaint (see PendingDamage), so a host that
    // ignores these is still correct — it just always repaints in full.
    void mark_dirty_region(const Rect& root_rect) {
        damage_.mark(root_rect);
        repaint();
    }
    void mark_dirty_full() {
        damage_.mark_full();
        repaint();
    }
    /// A frame without damage (see WindowHost::request_frame()). A host that
    /// paints from repaint() needs nothing more; a recorder can tell it apart
    /// from a whole-surface request by overriding it.
    virtual void request_frame() {
        repaint();
    }
    bool pending_repaint_is_full() const { return damage_.is_full(); }
    bool has_pending_dirty_bounds() const { return damage_.has_bounds(); }
    Rect pending_dirty_bounds() const { return damage_.bounds(); }
    /// Host calls this once the frame is painted and submitted.
    void clear_pending_dirty() { damage_.clear(); }

protected:
    PendingDamage damage_;

public:

    // Resize
    virtual void set_size(uint32_t width, uint32_t height) = 0;
    virtual Size get_size() const = 0;

    // True only when this host is rendering through the GPU (Dawn/Skia
    // Graphite) pipeline AND GPU initialization succeeded. CoreGraphics
    // CPU hosts return false, and a GPU host that failed to initialize
    // Dawn/Skia and fell back to CPU also returns false. Adapters read
    // this after create() to scream when a GPU/scripted editor view
    // silently took the CPU path (see `format/gpu_host_select.hpp`).
    virtual bool is_gpu_backed() const { return false; }

    // Mirrors WindowHost::gpu_surface() (window_host.hpp:142). Returns the
    // host's live wgpu::Surface backing, or nullptr when the host is CPU,
    // when GPU init failed, or when no surface has been allocated yet.
    //
    // This is the input port for the JS-side `navigator.gpu` /
    // `canvas.getContext('webgpu')` bridge: WidgetBridge captures this
    // pointer at construction (or via a later attach call) and forwards it
    // to __describeNativeAdapterImpl / __createNativeAdapterImpl /
    // __gpuCanvasConfigureImpl. Without a real surface here, those native
    // impls return mocks and JS-rendered 3D output is black.
    //
    // PREFER observe_gpu_surface() over polling this. A one-shot read is only
    // correct on hosts that build their surface in the constructor (Apple,
    // Linux); the Windows host cannot create its Dawn surface until the HWND
    // has its final parent and style, so a read taken at editor-open time is
    // legitimately null and never becomes non-null on its own.
    //
    // Lifetime: the GpuSurface is owned by the PluginViewHost. Consumers
    // capture the raw pointer; the WidgetBridge must be destroyed before
    // the host.
    virtual render::GpuSurface* gpu_surface() const { return nullptr; }

    /// Bytes held by this host's GPU resource caches: `budgeted` against
    /// Skia's budget, `purgeable` what a trim can return. Zero on a host with
    /// no GPU surface yet, or a CPU host.
    struct GpuCacheUsage {
        std::size_t budgeted = 0;
        std::size_t purgeable = 0;
    };
    virtual GpuCacheUsage gpu_cache_usage() const {
        return {};
    }

    /// Return every GPU cache resource nothing references to the device. A
    /// format adapter calls this when the host hides the editor without
    /// closing it (CLAP gui_hide, an AU view leaving its window), so a hidden
    /// editor stops holding GPU memory it is not drawing with. The surfaces
    /// stay, so showing the editor again repaints without recreating them.
    /// Call it on the thread that renders, between frames. A no-op on a host
    /// with no GPU surface yet, and on CPU hosts.
    virtual void release_gpu_caches() {}

    // ── GPU-surface lifecycle ───────────────────────────────────────────
    //
    // Whether a host HAS a GPU surface is a three-state answer, and the two
    // "no" states need opposite reactions from a consumer:
    //
    //   pending      — this host intends to create one but has not yet. The
    //                  null from gpu_surface() means "not yet", so a consumer
    //                  must wait rather than conclude anything. Windows sits
    //                  here between create() and attach_to_parent().
    //   ready        — the surface is live; gpu_surface() is non-null.
    //   unavailable  — there will be no surface: a CPU host, or GPU init that
    //                  failed. This is the ONLY state in which a "silently fell
    //                  back to CPU" diagnostic is true.
    //
    // Collapsing pending into unavailable is what made the Windows editor log
    // `gpu-init-failed falling_back=cpu` on every open while actually running
    // on the GPU, and what left the scripted UI holding the null it sampled
    // before attach.
    enum class GpuSurfaceState : uint8_t { pending, ready, unavailable };

    // Reported to observers on every transition, and readable directly.
    struct GpuSurfaceStatus {
        render::GpuSurface* surface = nullptr;  ///< non-null iff state==ready
        GpuSurfaceState state = GpuSurfaceState::unavailable;
    };

    // Called on the UI thread whenever the host's surface status changes, and
    // once immediately on subscription with the current status.
    using GpuSurfaceObserver = std::function<void(const GpuSurfaceStatus&)>;

    // RAII subscription. Destroying (or reset()ing) it guarantees the observer
    // is never invoked again — including from the host's own destructor, which
    // publishes `unavailable` to whoever is still subscribed. Safe in either
    // destruction order: the subscription holds a weak reference to the host's
    // observer registry, so outliving the host is inert rather than a
    // use-after-free.
    class GpuSurfaceSubscription {
    public:
        GpuSurfaceSubscription() = default;
        GpuSurfaceSubscription(const GpuSurfaceSubscription&) = delete;
        GpuSurfaceSubscription& operator=(const GpuSurfaceSubscription&) = delete;
        GpuSurfaceSubscription(GpuSurfaceSubscription&& other) noexcept
            : registry_(std::move(other.registry_)), id_(other.id_) {
            other.registry_.reset();
            other.id_ = 0;
        }
        GpuSurfaceSubscription& operator=(GpuSurfaceSubscription&& other) noexcept {
            if (this != &other) {
                reset();
                registry_ = std::move(other.registry_);
                id_ = other.id_;
                other.registry_.reset();
                other.id_ = 0;
            }
            return *this;
        }
        ~GpuSurfaceSubscription() { reset(); }

        void reset() noexcept;
        bool active() const noexcept { return id_ != 0 && !registry_.expired(); }
        explicit operator bool() const noexcept { return active(); }

    private:
        friend class PluginViewHost;
        GpuSurfaceSubscription(std::weak_ptr<detail::GpuSurfaceObserverRegistry> r,
                               std::uint64_t id)
            : registry_(std::move(r)), id_(id) {}

        std::weak_ptr<detail::GpuSurfaceObserverRegistry> registry_;
        std::uint64_t id_ = 0;
    };

    // Current surface status. Non-virtual: every host publishes through
    // publish_gpu_surface(), so this is one stored answer rather than a
    // per-host convention.
    GpuSurfaceStatus gpu_surface_status() const noexcept { return gpu_status_; }
    GpuSurfaceState gpu_surface_state() const noexcept { return gpu_status_.state; }

    // Subscribe to surface transitions. `observer` fires immediately with the
    // current status (so a late subscriber is never stuck on a state it
    // missed), then on each change. UI thread only — the host publishes from
    // attach/detach/destroy, which are UI-thread operations.
    [[nodiscard]] GpuSurfaceSubscription observe_gpu_surface(
        GpuSurfaceObserver observer);

protected:
    // Hosts call this after creating, replacing, or tearing down their surface.
    // Publishing `ready` with a null pointer, or a non-null pointer with any
    // other state, is a programming error and is normalized to `unavailable`.
    // Re-publishing an identical status is a no-op, so a host may call it
    // defensively.
    void publish_gpu_surface(render::GpuSurface* surface, GpuSurfaceState state);

    // Shorthand for "this host will create a GPU surface later". Call from a
    // GPU-capable host's constructor so pre-creation nulls read as `pending`.
    void mark_gpu_surface_pending() {
        publish_gpu_surface(nullptr, GpuSurfaceState::pending);
    }

public:

    // Native-frame resize notification. AU v2 has no host size callback — the
    // DAW resizes the returned NSView directly. Hosts invoke this callback
    // when their native view's frame changes (after they have already resized
    // their own surfaces) so the adapter can forward to `ViewBridge::resize`
    // (fires Processor::on_view_resized). VST3/CLAP drive resize through their
    // own host size callbacks and don't need this. Default no-op.
    virtual void set_resize_callback(std::function<void(uint32_t, uint32_t)> cb) {
        (void) cb;
    }

    // Per-vsync idle pump. GPU hosts invoke this callback once per display
    // link tick (before rendering) so a scripted UI's `ScriptedUiSession::poll()`
    // — async results, timers, requestAnimationFrame — keeps running while
    // the editor is embedded. CPU hosts ignore it. Default no-op.
    virtual void set_idle_callback(std::function<void()> callback) {
        (void) callback;
    }

    // Advance one host-owned frame at a monotonic presentation timestamp.
    // Embedded hosts (CLAP timer support, VST3 Linux IRunLoop, or another
    // format-owned UI callback) call this on their UI thread. The concrete
    // host owns its FrameClock/HostFramePump and gates detached/hidden views;
    // the default keeps foreign hosts that cannot schedule frames honest.
    virtual void advance_frame(double timestamp_seconds) {
        (void)timestamp_seconds;
    }

    // Capture the host's current back buffer as a PNG (mirrors
    // `WindowHost::capture_back_buffer_png`, issue #2001). GPU hosts read
    // back the rendered Skia frame via `SkiaSurface::read_current_rgba`;
    // hosts that cannot capture return an empty vector. Used by the
    // embedded-editor host smoke tests.
    virtual std::vector<uint8_t> capture_back_buffer_png() { return {}; }

    // Attach/detach a native child view inside the plugin editor host.
    // Coordinates use Pulp's top-left origin convention, matching WindowHost.
    // Returning false is the canonical unsupported/rejected signal. Non-Apple
    // factory-backed hosts that support native child embedding must override
    // all three methods and should keep attachment state in the concrete host.
    virtual bool attach_native_child_view(NativeViewHandle child_view,
                                          float x,
                                          float y,
                                          float width,
                                          float height) {
        (void) child_view;
        (void) x;
        (void) y;
        (void) width;
        (void) height;
        return false;
    }
    virtual bool set_native_child_view_bounds(NativeViewHandle child_view,
                                              float x,
                                              float y,
                                              float width,
                                              float height) {
        (void) child_view;
        (void) x;
        (void) y;
        (void) width;
        (void) height;
        return false;
    }
    virtual void detach_native_child_view(NativeViewHandle child_view) {
        (void) child_view;
    }

    // Clip an attached native child to `(x, y, width, height)` — the visible
    // sub-rectangle expressed in the child's OWN [0,0,frame_w,frame_h] box, in
    // Pulp's top-left origin convention (same units as
    // set_native_child_view_bounds). The host masks the native view to that rect
    // (e.g. a CALayer mask on Apple) so a child inside a scroll region does not
    // spill past the viewport; masking preserves the child's content size rather
    // than reflowing it by resizing the frame. When has_clip is false, any
    // existing clip is removed. Returns false when unsupported or when the child
    // is not attached to this host. Default: no-op unsupported.
    virtual bool set_native_child_view_clip(NativeViewHandle child_view,
                                            bool has_clip,
                                            float x,
                                            float y,
                                            float width,
                                            float height) {
        (void) child_view;
        (void) has_clip;
        (void) x;
        (void) y;
        (void) width;
        (void) height;
        return false;
    }

    // Pump any pending native drag-and-drop (and related) events on a host
    // that owns its own platform connection. The Linux X11 host overrides this
    // to drain its X connection and run the XDND target protocol (XdndEnter /
    // Position / Drop), routing drops into the view tree via the shared
    // dispatch core. Hosts driven by a host-owned event loop (Apple, the SDL
    // standalone) do not need it. Default no-op. Call on the UI thread; a
    // driver (standalone host idle, or a DAW editor idle hook) invokes it
    // periodically so drags onto the embedded editor are serviced.
    virtual void pump_x_events() {}

    // ── Design viewport (mirrors WindowHost::set_design_viewport) ────────
    //
    // Constrain editor resize to a fixed aspect ratio. Plugin hosts do not
    // own the OS window — the DAW does — so the host does not enforce the
    // aspect itself. Per-format resize-hint paths drive enforcement (CLAP
    // `gui_get_resize_hints.preserve_aspect_ratio`, VST3
    // `checkSizeConstraint`). Stored here purely for API parity with
    // `WindowHost` and so adapters can query it. Default no-op.
    virtual void set_fixed_aspect_ratio(float ratio) { (void)ratio; }

    // Set a fixed "design viewport". When set, the root view's bounds are
    // pinned to (design_w x design_h) and paint applies an aspect-correct
    // scale + letterbox translate to fit the current host size. Mouse
    // coordinates receive the inverse transform before hit-test. Pass
    // (0, 0) to disable.
    //
    // This mirrors `WindowHost::set_design_viewport` (see that method's
    // docs for the design rationale, pulp #59/#63/#64/#65) so that an
    // editor that already paints correctly in the standalone window host
    // paints identically when embedded by a DAW. Default no-op for hosts
    // that do not implement design-viewport scaling.
    virtual void set_design_viewport(float design_w, float design_h) {
        (void)design_w;
        (void)design_h;
    }

    // Anchor the design viewport to the TOP of the host pane instead of
    // centering it vertically (horizontal centering unchanged). The AU v3
    // editor opts in so a fixed-aspect design in a taller host pane (REAPER's
    // FX-chain pane, where AU can't negotiate the pane aspect like CLAP/VST3)
    // reads like CLAP/VST3 — content at the top with the slack as a single
    // bottom strip — instead of floating centered between two bands. Default
    // no-op / centered for every other host + format.
    virtual void set_design_viewport_top_align(bool top_align) {
        (void)top_align;
    }

    // Inverse-map a host-space point (e.g. mouse coords in host logical
    // pixels) into root-view space using the active design-viewport
    // transform. Identity when no design viewport is set. Exposed so
    // native event handlers AND unit tests can exercise the same
    // inverse-transform path without needing AppKit / UIKit event
    // delivery.
    //
    // The input is in host *logical* coordinates (DPI-independent points),
    // matching the view tree's coordinate space. Platforms whose OS delivers
    // input in physical pixels (Windows/Linux) divide by scale_factor() before
    // calling this, so the design-viewport math stays purely logical and
    // composes with HiDPI scale without double-counting it.
    virtual Point window_to_root_point(Point pt) const { return pt; }

    // Report the active design-viewport transform that maps ROOT (design-space)
    // coordinates to HOST (window-space) coordinates:
    //   x' = x*sx + tx,  y' = y*sy + ty,  w' = w*sx,  h' = h*sy
    // Returns true and fills the outputs when a design viewport is active;
    // returns false (identity — outputs untouched) when no viewport is set.
    //
    // This is the FORWARD companion to `window_to_root_point()`'s inverse map.
    // `NativeViewHost` uses it to place an embedded native child at the same
    // letterbox-scaled position + size as the surrounding Pulp widgets, so a
    // tree mixing Pulp widgets and a native child stays pixel-aligned under a
    // design viewport (paint scales the Pulp side; without this the native
    // child would be pushed at raw design coords and drift on any off-size DAW
    // pane). Default: no viewport → false. Only the mac plugin hosts and the
    // GPU window host (the hosts that actually scale paint) override it.
    virtual bool design_viewport_transform(float& sx, float& sy,
                                           float& tx, float& ty) const {
        (void)sx; (void)sy; (void)tx; (void)ty;
        return false;
    }

    // ── HiDPI scale (W8 Windows / L9 Linux) ─────────────────────────────
    //
    // The DPI scale that maps host *logical* coordinates to physical pixels:
    // the editor's view tree is laid out in logical units (a 100pt knob), the
    // GPU/Skia surface is sized at logical × scale physical pixels, and the
    // SkiaSurface applies this factor as a canvas transform at paint so the UI
    // renders crisply on HiDPI displays instead of at 1× (small/blurry).
    //
    // Platform hosts auto-detect the scale from the OS (Windows:
    // GetDpiForWindow; Linux: Xft.dpi / RANDR) and react to live DPI changes
    // (WM_DPICHANGED). set_scale_factor() lets a DAW/host override the detected
    // value (e.g. a per-editor zoom, or when the host owns DPI policy) and
    // makes the scale plumbing testable without a real display. Passing a
    // non-positive value is ignored. Default impl is a no-op getter returning
    // 1.0 (CPU/stub hosts that do not scale).
    virtual void set_scale_factor(float scale) { (void)scale; }
    virtual float scale_factor() const { return 1.0f; }

private:
    // ── Attached-view registry ──────────────────────────────────────────────
    //
    // A NativeViewHost holds a RAW, non-owning pointer back to the host it
    // attached to, and dereferences it in its destructor to detach. Nothing made
    // that safe: if the host dies first, the view derefs a dead object.
    //
    // Every built-in Apple host happens to null the back-reference in its OWN
    // destructor body, which works — but that is a per-subclass convention, not
    // an invariant, and `set_factory` is public API, so a downstream host that
    // implements native-child embedding and forgets that line gets a
    // use-after-free on editor close. The best evidence it is easy to miss: the
    // test fixtures are host subclasses, and they got it wrong.
    //
    // So the BASE destructor now clears every still-attached view's pointer. It
    // deliberately does NOT call detach_native_child_view(): by then the derived
    // object is gone and the call would dispatch to the base default (false), so
    // the real OS detach would silently not happen. The derived destructors keep
    // doing that through their live vtable; this is purely the safety net that
    // makes the pointer invariant structural rather than conventional.
    friend class NativeViewHost;
    void register_native_view(NativeViewHost* view);
    void unregister_native_view(NativeViewHost* view);

    std::vector<NativeViewHost*> attached_native_views_;

    // ── GPU-surface observers ───────────────────────────────────────────────
    //
    // Created lazily on the first observe_gpu_surface(): a host nobody watches
    // pays nothing. The base destructor publishes `unavailable` before the
    // derived surface members are gone, so a consumer that outlives the host
    // still sees the detach edge rather than silently keeping a dead pointer.
    std::shared_ptr<detail::GpuSurfaceObserverRegistry> gpu_observers_;
    GpuSurfaceStatus gpu_status_{};
};

// Install the built-in platform PluginViewHost factory (and matching headless
// screenshot provider) on non-Apple platforms (#3329 Win/Linux parity).
//
// Idempotent and thread-safe: the first call registers the platform factory via
// PluginViewHost::set_factory(); subsequent calls are no-ops. A host that wants
// a custom factory can call PluginViewHost::set_factory() AFTER this and win.
//
// Platform behavior:
//   - Windows (Skia build): registers the native HWND host
//     (plugin_view_host_win.cpp).
//   - Linux (Skia + X11 build): registers the native X11 host
//     (plugin_view_host_linux.cpp).
//   - Apple: no-op (built-in NSView/UIView hosts; no factory needed).
//   - Builds without a platform host: no-op (create() still returns nullptr,
//     but the headless render_to_png/rgba path remains available via Skia).
//
// PluginViewHost::create() calls this automatically on non-Apple platforms
// before consulting the factory, so the foreign-host embed and the VST3/CLAP
// adapters get a working host without the caller doing anything. Exposed
// publicly so a host can force-register early (e.g. before its own
// set_factory()) or in a test.
//
// Defined in pulp-view-tooling, not pulp-view-core, like create() and the
// factory functions above.
void register_platform_plugin_view_host();

} // namespace pulp::view
