#pragma once

#include <atomic>
#include <cstdlib>
#include <functional>
#include <memory>
#include <pulp/format/editor_ui_source.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/runtime/alive_token.hpp>
#include <pulp/view/plugin_view_host.hpp>
#include <pulp/view/view.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::view {
class ScriptedUiSession;
} // namespace pulp::view

namespace pulp::format {

/// Whether a DAW-hosted editor opens content-first (the default) or view-first.
/// `PULP_EDITOR_OPEN=view-first` in the host's environment selects view-first,
/// for an A/B of the two or a host that must not block in its view-creation
/// call. Read once per editor open.
inline bool editor_content_first_open_enabled() {
    const char* v = std::getenv("PULP_EDITOR_OPEN");
    return !(v && std::string_view(v) == "view-first");
}

/// Role of a view attached to a ViewBridge. The primary editor is
/// `Editor`; auxiliary inspector panels attach as secondary views with
/// the `Inspector` role.
enum class ViewRole {
    Editor,
    Inspector,
};

/// Manages editor-view lifecycle for a single `Processor` across all
/// plugin formats. A ViewBridge owns the constructed view tree, tracks
/// its attached/detached state, and dispatches lifecycle callbacks
/// (`on_view_opened`, `on_view_closed`, `on_view_resized`) to the
/// processor.
///
/// One processor can have multiple ViewBridges (multi-view):
/// each host editor window and inspector own their own primary View
/// instance. Parameter binding is shared
/// through the processor's `StateStore`, so all attached views stay in
/// sync automatically.
///
/// Construction is cheap — no view is built until `open()` is called.
/// Destruction closes the view if it is still open.
/// Resolve an editor's background (0xRRGGBB): the processor's declared
/// `editor_background()`, else `root`'s theme `bg.primary`, else
/// `view::kEditorHostClearRgb`. A throwing override falls through to the next
/// source rather than failing the editor open.
std::uint32_t resolve_editor_background(const Processor& processor,
                                        const view::View* root) noexcept;

class ViewBridge {
public:
    struct Options {
        bool enable_hot_reload = false;  ///< Poll scripted UI + theme.json for changes
        ViewRole role = ViewRole::Editor;
        /// Return the view before evaluating its scripted document (see
        /// view::ScopedDeferredDocumentLoad). open() then builds a correctly
        /// sized root in milliseconds and the document mounts on the editor's
        /// second idle tick. On for every host-embedded editor, where the host
        /// is blocked in its view-creation call; off for the standalone and
        /// for harnesses that inspect the mounted tree right after open().
        bool defer_document_load = false;

        /// Hand the host an editor whose first frame is already the settled
        /// document (see `prepare_first_frame()`). A view-first open shows the
        /// host's window with the editor's empty background for as long as the
        /// document takes to mount, and the window opening on that empty frame
        /// reads as three stages: small (the window's open animation), the
        /// right size but empty, then the UI. Content-first finishes the
        /// deferred mount inside the view-creation call instead, so the host
        /// window appears with the UI in it. On for every host-embedded editor;
        /// `PULP_EDITOR_OPEN=view-first` turns it off.
        bool content_first_open = false;

        /// Options for a primary editor embedded in a host: hot reload follows
        /// the developer's `PULP_DEV_HOT_RELOAD` opt-in, role is Editor.
        ///
        /// Every format adapter builds its editor from this rather than
        /// assembling the struct itself. Hand-assembly is what let VST3 and CLAP
        /// diverge: they used the no-Options constructor, so a sweep over call
        /// sites that named the field did not reach them and their editors never
        /// honoured the flag. One definition means a new adapter cannot silently
        /// omit an option, and a new option lands in exactly one place.
        ///
        /// The standalone host deliberately does NOT use this — it forces hot
        /// reload on unconditionally because it is itself the dev tool.
        static Options hosted_editor() {
            return Options{.enable_hot_reload = dev_editor_hot_reload_enabled(),
                           .role = ViewRole::Editor,
                           .defer_document_load = true,
                           .content_first_open = editor_content_first_open_enabled()};
        }
    };

    ViewBridge(Processor& processor, state::StateStore& store);
    ViewBridge(Processor& processor, state::StateStore& store, Options options);
    ViewBridge(Processor& processor, state::StateStore& store,
               runtime::AliveToken::Handle owner_alive);
    ViewBridge(Processor& processor, state::StateStore& store,
               runtime::AliveToken::Handle owner_alive, Options options);
    ~ViewBridge();

    ViewBridge(const ViewBridge&) = delete;
    ViewBridge& operator=(const ViewBridge&) = delete;

    /// Build the view. Returns false if view construction failed; inspect
    /// `last_error()` for details. Calling `open()` on an already-open
    /// bridge is a no-op that returns true.
    ///
    /// `on_view_opened` is **not** fired here. The adapter must call
    /// `notify_attached()` once the view has been attached to its host
    /// parent window. This split avoids firing `on_view_opened` before
    /// the host attach step succeeds.
    bool open(std::string* error = nullptr);

    /// Content-first open: make `host`'s first frame the settled document.
    /// Every adapter calls this once its host exists, the GPU surface is bound
    /// and the view is attached (or, for AU v2, right before the factory
    /// returns the view). With `Options::content_first_open` it
    ///
    ///   1. evaluates a document `open()` deferred (`ScopedDeferredDocumentLoad`)
    ///      now, after the host and its GPU surface exist, so the document sees
    ///      the same environment it would on its deferred idle tick;
    ///   2. pumps the editor's idle work while the document asks for settle
    ///      rounds (`ScriptedUiSession::settling()`), at most
    ///      `kFirstFrameSettleRounds` rounds and `kFirstFrameSettleBudgetMs`;
    ///   3. asks the host to present that frame now
    ///      (`PluginViewHost::present_first_frame()`), so the view's layer holds
    ///      the UI before the host composites it.
    ///
    /// A document that fails to mount reports through its loaded callback as
    /// it would from the idle tick, and the host presents whatever the root
    /// holds (a fallback editor, or the editor's background). For an editor
    /// with no pending document only step 3 runs. Without the option it does
    /// nothing: the display link paints the first frame once the host shows
    /// the view, as before. Returns true when the host presented a frame.
    /// Main thread only.
    bool prepare_first_frame(view::PluginViewHost& host);

    static constexpr int kFirstFrameSettleRounds = 8;
    static constexpr double kFirstFrameSettleBudgetMs = 120.0;

    /// Fire `on_view_opened(view)` — called by the adapter once the
    /// view has been attached to its native parent. Idempotent: a
    /// second call after successful attach is a no-op.
    void notify_attached();

    /// Transfer ownership of the primary view to the caller while
    /// preserving the bridge's lifecycle dispatch. After `release_view()`:
    ///
    ///   - Ownership of the `view::View` passes to the caller (typically
    ///     because a container widget like `TabPanel::add_tab` needs a
    ///     `unique_ptr`).
    ///   - `view()` still returns the raw pointer so `resize()`,
    ///     `notify_attached()`, and `close()` continue to dispatch
    ///     `Processor::on_view_*` callbacks on the released view.
    ///   - The caller **must keep the view alive at least until**
    ///     `ViewBridge::close()` has been called (or the bridge
    ///     destroys), otherwise lifecycle dispatch will touch freed
    ///     memory.
    ///   - Returns `nullptr` if the bridge is not open or the view was
    ///     already released.
    std::unique_ptr<view::View> release_view();

    /// Destroy the view. Fires `on_view_closed` only if
    /// `notify_attached()` previously fired, so open/close dispatch
    /// stays balanced even when host attachment failed after `open()`.
    /// No-op if not open.
    ///
    /// The host may call back into close() from it, and may destroy the instance
    /// there: what is left is then closed before the owner goes, and this call
    /// returns. The bridge itself must live until close() returns.
    void close();

    /// Close an editor and end its bridge: at once, or when the editor's own
    /// call that this runs in has returned (`EditorCallScope`). Move the bridge
    /// out of its owner into this call, and use nothing of the owner afterwards
    /// without checking that it is still there.
    static void close(std::unique_ptr<ViewBridge> bridge);

    /// Close the editor because its owner is about to be destroyed while a
    /// released view tree (`release_view()`) may keep being painted. Runs
    /// close() in an order that loses neither notification: `on_view_closed`
    /// and the Processor-side teardown first, while the owner is alive; then
    /// the owner token retires and every EditorOwnerObserver view hears
    /// `on_owner_released()` while the tree is still reachable; then the rest
    /// of close(). Plain close() followed by notify_processor_destroyed()
    /// drops the observer notification, because close() forgets the tree
    /// while the owner is still alive. Main thread only. No-op if not open
    /// (the owner token still retires).
    void close_before_owner_destroyed();

    /// Notify the bridge that the host resized the editor. Dispatches
    /// `on_view_resized` and stores the new size.
    void resize(uint32_t width, uint32_t height);

    /// The owning adapter MUST call this before the referenced `Processor` is
    /// destroyed when the two have independent lifetimes (AU: the audio unit and
    /// the view controller). After this, the bridge never dereferences
    /// `processor_` again -- the idle pump and teardown become processor-free
    /// no-ops -- so a display-link tick or `~ViewBridge` that races the
    /// Processor's death cannot use-after-free it. Idempotent; safe on the main
    /// thread only (same as the pump and teardown).
    void notify_processor_destroyed() noexcept {
        if (owner_alive_) owner_alive_->store(false, std::memory_order_release);
        notify_owner_released();
    }

    /// Tell every view in the editor tree that the plug-in instance owning it
    /// is gone, by calling EditorOwnerObserver::on_owner_released() on each
    /// view that implements it (editor_owner.hpp), root first.
    /// Delivered at most once per open editor, and only once the owner has
    /// retired: a no-op while it is alive, after the first delivery, and with
    /// no editor open. The editor idle pump calls this on its first tick after
    /// the owner retires, and notify_processor_destroyed() and close() call it
    /// as well, so a tree that outlives its instance hears it on the main
    /// thread before anything tears it down. Main thread only. Returns whether
    /// this call delivered the notification.
    bool notify_owner_released() noexcept;

    /// Whether the adapter instance that owns both Processor and StateStore is
    /// still alive. Unlike alive_token(), this fails closed as soon as the
    /// adapter begins teardown, even if the host keeps the editor bridge alive.
    bool owner_is_alive() const noexcept {
        return runtime::AliveToken::is_alive(owner_alive_);
    }

    /// Update the editor's PREFERRED size (and derived aspect ratio) after the
    /// plugin requested an editor-initiated resize to a new natural size (see
    /// `Processor::request_editor_resize`). Recomputes `size_hints_`'s
    /// preferred_width/height and aspect_ratio from (w, h), preserving the
    /// declared min/max resize envelope. Returns false (without mutation) when
    /// either dimension is zero or falls outside a non-zero bound. Per-format
    /// resize-hint reporting (CLAP `gui_get_resize_hints` / `gui_get_size`,
    /// VST3 `checkSizeConstraint`) then tracks the new aspect instead of
    /// snapping the window back to the old one. Zero min/max values retain
    /// their special meanings (fixed/unbounded).
    /// No-op when either dimension is zero. Does NOT fire `on_view_resized`
    /// (that is the host→plugin direction, dispatched by `resize()`).
    bool set_preferred_size(uint32_t width, uint32_t height);

    /// Live editor reload (live-swap 1.9). When the processor supports editor
    /// reload (`Processor::supports_editor_reload()`), the editor idle tick calls
    /// this each frame; it compares `Processor::editor_reload_generation()` to the
    /// last seen value and, on a change, rebuilds the OPEN editor in place by
    /// re-calling `create_view()` on the (now hot-swapped) processor and
    /// transplanting its content into the SAME root `View` the host references —
    /// so a DAW sees the editor update live without re-instantiating the plugin.
    /// Returns true if a rebuild happened (the caller should then relayout +
    /// repaint the host). No-op (returns false) for processors that don't support
    /// editor reload, when not open, or when the generation is unchanged.
    bool poll_editor_reload();

    /// Force a rebuild of the open primary view from `create_view()` now,
    /// transplanting the fresh content (children + background) into the stable
    /// root `View`. Returns false if not open or `create_view()` yields nothing.
    /// Normally driven by `poll_editor_reload()`; exposed for tests. NOTE: the
    /// root `View` OBJECT is preserved (the host holds it by reference); a logic
    /// whose `create_view()` returns a CUSTOM `View` subclass with root-level
    /// paint/behavior gets its children + background refreshed but not the root
    /// subclass identity — sufficient for container-root editors (the common case).
    bool rebuild_primary_view();

    bool is_open() const { return view_raw_ != nullptr; }
    ViewRole role() const { return options_.role; }
    view::View* view() { return view_raw_; }
    const view::View* view() const { return view_raw_; }

    bool uses_script_ui() const { return uses_script_ui_; }

    /// The runtime host-parameter surface installed on the open view tree.
    ///
    /// A view built by `create_view()` — in particular an imported
    /// `DesignFrameView` with `route_changes_to_host_params(true)` — resolves
    /// its `param_key`s against `View::host_params()`. `open()` installs this
    /// StateStore-backed surface on the tree, so those views drive the
    /// processor's parameters with no per-plugin wiring: keys resolve to the
    /// store parameter whose `ParamInfo::name` matches (the convention the
    /// design-param generator already emits).
    ///
    /// This is the ONLY writer the routed path uses. A consumer that ALSO
    /// forwards `DesignFrameView::on_element_changed` into the same store would
    /// deliver each gesture twice; wire one or the other, never both (see
    /// `routes_changes_to_host_params()`).
    ///
    /// Null before `open()` / after `close()`.
    view::HostParamSurface* host_params();

    /// Install the command channel a routed view's `Kind::action` clicks reach
    /// (`route_actions_to_host(true)` → `View::host_actions()`). Pulp has no
    /// native action backing — the destination is host-defined — so this stays
    /// caller-supplied and is null by default. The surface must outlive the
    /// open view. Applied immediately when the bridge is already open.
    void set_host_actions(view::HostActionSurface* actions);
    view::HostActionSurface* host_actions() const { return host_actions_; }

    /// Cross-thread liveness token. Set true at construction, false in the
    /// destructor. A callback that outlives or races this bridge — the GPU
    /// display-link scripted-idle pump is dispatched to the main queue and can
    /// run after the bridge is replaced (host view reload) or freed (teardown
    /// ordering / stop-doesn't-join races) — copies this shared token and
    /// no-ops when it reads false, instead of dereferencing a freed bridge.
    const std::shared_ptr<std::atomic<bool>>& alive_token() const { return alive_; }

    /// Access the scripted UI session, if the primary view was built from
    /// a JS script. This includes the framework-owned script the plug-in declares
    /// (`UI_SCRIPT`, see editor_assets.hpp) and custom processors that expose a session through
    /// `Processor::active_scripted_ui()`.
    view::ScriptedUiSession* scripted_ui();
    const view::ScriptedUiSession* scripted_ui() const;

    /// Borrow the active scripted UI only for the duration of `visitor`.
    /// Processor-owned sessions are visited under the processor's lifetime
    /// discipline; framework-owned sessions are already owned by this bridge.
    void visit_scripted_ui(
        const std::function<void(view::ScriptedUiSession*)>& visitor);
    void visit_scripted_ui(
        const std::function<void(const view::ScriptedUiSession*)>& visitor) const;

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    const ViewSize& size_hints() const { return size_hints_; }

    /// The editor's background as 0xRRGGBB, resolved when `open()` builds the
    /// view: `Processor::editor_background()` when the plug-in declares one,
    /// else the root view's theme `bg.primary`, else
    /// `view::kEditorHostClearRgb`. Format adapters pass it to the editor host
    /// (`PluginViewHost::Options::background_rgb`) so the frames a host shows
    /// before the document mounts are the plug-in's own colour.
    std::uint32_t editor_background_rgb() const { return editor_background_rgb_; }

    const std::string& last_error() const { return last_error_; }

    /// Attach a secondary inspector view to this bridge.
    /// The bridge takes ownership. Returns a non-owning pointer the caller
    /// can use to reference the attached view. Multiple secondary views
    /// may share the same role.
    view::View* attach_secondary_view(std::unique_ptr<view::View> view, ViewRole role);

    /// Detach and destroy a previously-attached secondary view. Returns
    /// true if the view was found and removed.
    bool detach_secondary_view(view::View* view);

    /// Total number of attached views (primary + secondary). Zero when
    /// not open and no secondaries are attached.
    size_t view_count() const;

    /// Access an attached view by index. Index 0 is the primary view
    /// (if open); indices >=1 are secondary views in attach order.
    /// Returns nullptr if index is out of range.
    view::View* view_at(size_t index);

    /// Role of the view at `index`. Returns `Editor` when out of range.
    ViewRole role_at(size_t index) const;

private:
    /// Consume a successful StateStore deserialize edge on the editor's
    /// main-thread idle tick, reconciling Main listeners with the restored
    /// parameter snapshot. Returns true once per edge while the bridge is open;
    /// the caller schedules the repaint.
    bool poll_state_restore();

    /// Pump every owner-backed host-to-UI path while the adapter owner is
    /// alive. This guards both the StateStore and the routed design surface;
    /// either may otherwise retain references past Processor teardown.
    void pump_store_listeners();

    /// Pull host parameter values into every `DesignFrameView` in the open tree
    /// (`sync_from_host_params()` on each), and return how many were synced.
    ///
    /// This is the host->UI half of the routed design path. `bind_parameter`
    /// widgets follow host automation by registering a store listener, which
    /// `pump_listeners()` drains; a `DesignFrameView` resolves its `param_key`s
    /// against the abstract `HostParamSurface` instead and registers no
    /// listener, so it has no such channel and must be pulled. Without this an
    /// imported design's controls drive the host but never follow it: a knob
    /// stays put under automation playback or a host-side edit.
    ///
    /// UI thread only — it mutates view state and requests repaints. The editor
    /// The guarded owner-backed pump calls it after `pump_listeners()`.
    /// The push is silent (`set_element_value` writes the element directly and
    /// does not re-emit), so it cannot echo back into the surface.
    ///
    /// Deliberately NOT public: the pump is the only production caller, and how
    /// a frame gets its host value is an implementation detail of the bridge,
    /// not a contract a plugin or adapter should reach for. A view-side
    /// enrolment registry could retire this walk entirely; keeping it internal
    /// means that swap stays a refactor rather than an API deprecation.
    std::size_t sync_design_frames_from_host();

    /// The editor idle pump — the sole production caller of the host pull.
    friend std::function<void()> make_editor_idle_pump(ViewBridge&);
    /// Test-only reach-in, mirroring `StandaloneRenderTestAccess`.
    friend struct ViewBridgeTestAccess;
    Processor& processor_;
    state::StateStore& store_;
    Options options_;
    /// Cached at construction: whether the processor supports live editor
    /// reload. The idle pump reads this instead of calling back into
    /// processor_, which may be freed by the host while the editor bridge is
    /// still alive (see poll_editor_reload()).
    bool supports_editor_reload_ = false;
    /// Shared owner lifetime. In AU the audio unit and view controller have
    /// independent host-ordered lifetimes, so both processor_ and store_ can
    /// dangle while the bridge remains alive. Adapter-backed bridges receive
    /// the adapter's token; standalone/test bridges use the local token.
    runtime::AliveToken local_owner_alive_;
    runtime::AliveToken::Handle owner_alive_;

    std::unique_ptr<view::View> view_;
    view::View* view_raw_ = nullptr;  ///< valid even after release_view()
    /// Production backing for View::host_params() — built in open(), detached
    /// from the tree in close() BEFORE the view dies. See host_params().
    std::unique_ptr<view::StateStoreHostParamSurface> host_param_surface_;
    view::HostActionSurface* host_actions_ = nullptr;  ///< caller-owned; may be null
    std::unique_ptr<view::ScriptedUiSession> scripted_ui_;
    /// True when a processor explicitly opts its active scripted session into
    /// in-place reload. Keep the root and host subscriptions stable across
    /// processor generation changes.
    bool in_place_scripted_ui_reload_ = false;
    bool uses_script_ui_ = false;
    bool uses_auto_ui_ = false;  ///< true when the editor is the AutoUi default
    bool attached_ = false;  ///< true between notify_attached() and close()
    bool owner_release_notified_ = false; ///< see notify_owner_released()
    bool released_ = false;  ///< true after release_view() transfers ownership

    /// The delivery half of notify_owner_released(), without its check that the
    /// owner has retired: close() uses it when it keeps the tree for a moment
    /// longer than the owner.
    bool tell_tree_owner_released() noexcept;

    /// close(), optionally retiring the owner and notifying observers after
    /// on_view_closed and before the tree is forgotten.
    void close_impl(bool retire_owner);
    uint64_t last_reload_generation_ = 0;  ///< editor-reload generation last applied (1.9)
    uint64_t last_state_restore_revision_ = 0;
    /// Cross-thread liveness (see alive_token()). Flipped false in ~ViewBridge.
    std::shared_ptr<std::atomic<bool>> alive_ =
        std::make_shared<std::atomic<bool>>(true);

    struct Secondary {
        std::unique_ptr<view::View> view;
        ViewRole role;
    };
    std::vector<Secondary> secondaries_;

    ViewSize size_hints_;
    std::uint32_t editor_background_rgb_ = view::kEditorHostClearRgb;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    std::string last_error_;
};

namespace detail {

/// Internal transaction shared by the CLAP and VST3 adapters. The bridge is
/// updated before `request` because hosts may synchronously query the plugin's
/// new size constraints while handling the request. Refusal restores the prior
/// preferred size and aspect. Live viewport mutation belongs after this
/// function returns true.
template <typename HostRequest>
bool negotiate_preferred_size(ViewBridge& bridge,
                              uint32_t width, uint32_t height,
                              HostRequest&& request) {
    const auto previous = bridge.size_hints();
    if (!bridge.set_preferred_size(width, height)) return false;
    if (request(width, height)) return true;

    // The declared bounds never change in set_preferred_size(), so a preferred
    // size that was valid before the transaction remains valid for rollback.
    bridge.set_preferred_size(previous.preferred_width,
                              previous.preferred_height);
    return false;
}

/// The scheduler pulp-format-view installs for request_editor_prewarm() (see
/// editor_prewarm.hpp): copies the processor's EditorPrewarm and queues it on
/// view::prewarm_scripted_ui()'s background worker.
void view_editor_prewarm_scheduler(const Processor::EditorPrewarm& request);

} // namespace detail

} // namespace pulp::format
