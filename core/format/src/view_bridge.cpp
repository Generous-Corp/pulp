#include <chrono>
#include <optional>
#include <thread>
#include <utility>
#include <pulp/format/editor_assets.hpp>
#include <pulp/format/editor_idle_pump.hpp>
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/editor_ui.hpp>
#include <pulp/format/view_bridge.hpp>
#include <pulp/format/editor_owner.hpp>
#include <pulp/runtime/exceptions.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/scope_guard.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/view/design_frame_view.hpp>
#include <pulp/view/frame_clock.hpp>
#include <pulp/view/host_param_surface.hpp>
#include <pulp/view/scripted_ui.hpp>
#include <pulp/view/scripted_ui_prewarm.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/view_lifecycle.hpp>
#include <pulp/view/widget_bridge.hpp>
#include <pulp/view/register_audio_widgets.hpp>

namespace pulp::format {

namespace detail {
// The view half of editor prewarm at instantiation: format adapters (which
// live in format-core and cannot reach the view layer) hand a processor's
// EditorPrewarm here; it copies it and queues it on the view layer's
// background worker.
void view_editor_prewarm_scheduler(const Processor::EditorPrewarm& request) {
    view::ScriptedUiPrewarmRequest copy;
    copy.scripts.reserve(request.scripts.size());
    for (const auto script : request.scripts) copy.scripts.emplace_back(script);
    copy.materialized_documents.reserve(request.materialized_documents.size());
    for (const auto document : request.materialized_documents)
        copy.materialized_documents.emplace_back(document);
    // Through the runtime's slot, not prewarm_scripted_ui() itself: naming it
    // here would link the script runtime into every plug-in with an editor.
    if (auto run = view::scripted_ui_prewarm_runner().load(std::memory_order_acquire))
        run(std::move(copy));
}
}  // namespace detail

namespace {

// Installed when this translation unit is loaded, which every editor-capable
// plug-in does because its editor uses ViewBridge.
[[maybe_unused]] const bool g_editor_prewarm_scheduler_installed = [] {
    set_editor_prewarm_scheduler(&detail::view_editor_prewarm_scheduler);
    return true;
}();


std::unique_ptr<view::View> safe_create_view(Processor& processor) noexcept {
    PULP_TRY { return processor.create_view(); }
    PULP_CATCH_ALL { return nullptr; }
}

view::ScriptedUiSession* safe_active_scripted_ui(Processor& processor) noexcept {
    PULP_TRY { return processor.active_scripted_ui(); }
    PULP_CATCH_ALL { return nullptr; }
}

bool safe_supports_in_place_scripted_ui_reload(Processor& processor) noexcept {
    PULP_TRY { return processor.supports_in_place_scripted_ui_reload(); }
    PULP_CATCH_ALL { return false; }
}

// The processor's plug-in id, or empty when its descriptor cannot be read.
std::string safe_plugin_id(Processor& processor) noexcept {
    PULP_TRY {
        return processor.descriptor().bundle_id;
    }
    PULP_CATCH_ALL {
        return {};
    }
}

ViewSize safe_view_size(Processor& processor) noexcept {
    PULP_TRY { return processor.view_size(); }
    PULP_CATCH_ALL { return {}; }
}

std::uint32_t pack_rgb(const canvas::Color& c) noexcept {
    const auto channel = [](float v) -> std::uint32_t {
        const float clamped = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
        return static_cast<std::uint32_t>(clamped * 255.0f + 0.5f);
    };
    return (channel(c.r) << 16) | (channel(c.g) << 8) | channel(c.b);
}

// Pull host values into every DesignFrameView at or below `v`. Walks the LIVE
// tree rather than a cached pointer list: a cached list would dangle whenever a
// view is removed (editor reload transplants children), and a dangling
// DesignFrameView* here is a use-after-free inside a DAW's UI tick.
//
std::size_t sync_design_frames(view::View* v) {
    if (!v) return 0;
    std::size_t synced = 0;
    if (v->runtime_view_kind() == view::RuntimeViewKind::design_frame) {
        static_cast<view::DesignFrameView*>(v)->sync_from_host_params();
        ++synced;
    }
    for (std::size_t i = 0; i < v->child_count(); ++i)
        synced += sync_design_frames(v->child_at(i));
    return synced;
}

// Tells every EditorOwnerObserver in an editor's trees that its owner is gone.
template <typename Secondaries>
void tell_owner_released(view::View* root, const Secondaries& secondaries) noexcept {
    // Collect first, then deliver: the callback contract forbids changing the
    // tree, and a stable list keeps a careless callback from skipping views.
    std::vector<view::View*> views;
    PULP_TRY {
        const auto collect = [&views](auto& self, view::View* v) -> void {
            if (!v)
                return;
            views.push_back(v);
            for (std::size_t i = 0; i < v->child_count(); ++i)
                self(self, v->child_at(i));
        };
        collect(collect, root);
        for (auto& s : secondaries)
            collect(collect, s.view.get());
    }
    PULP_CATCH_ALL {}
    for (auto* v : views) {
        auto* observer = dynamic_cast<EditorOwnerObserver*>(v);
        if (!observer)
            continue;
        PULP_TRY {
            observer->on_owner_released();
        }
        PULP_CATCH_ALL {}
    }
}

// The views of a closed editor until the call that it was closed in returns.
// The owner may end before that. The bridge no longer knows these views then,
// so they are told from here, while the owner still exists if it retires on
// this thread, and otherwise before they are destroyed. A bridge without
// a token uses its own, whose end is not the owner's unless that was announced.
template <typename Secondaries> class ClosedViews {
  public:
    ClosedViews(std::unique_ptr<view::View>& root, Secondaries& secondaries,
                runtime::AliveToken::Handle owner, bool bridge_token, bool told)
        : owner_(std::move(owner)), told_(told) {
        runtime::AliveToken::on_retire(
            owner_, this, [this, bridge_token, thread = std::this_thread::get_id()] {
                // Only the bridge ends: there is nothing to tell.
                told_ |= bridge_token && runtime::AliveToken::is_alive(owner_);
                if (std::this_thread::get_id() == thread)
                    tell();
            });
        // Last, so that a failure above leaves the views where they are.
        root_ = std::move(root);
        secondaries_ = std::exchange(secondaries, {});
    }
    ~ClosedViews() {
        runtime::AliveToken::cancel_on_retire(owner_, this);
        if (!runtime::AliveToken::is_alive(owner_))
            tell();
    }
    ClosedViews(const ClosedViews&) = delete;
    ClosedViews& operator=(const ClosedViews&) = delete;

  private:
    void tell() noexcept {
        if (!std::exchange(told_, true))
            tell_owner_released(root_.get(), secondaries_);
    }

    Secondaries secondaries_;
    std::unique_ptr<view::View> root_; // destroyed first
    runtime::AliveToken::Handle owner_;
    bool told_;
};

} // namespace

std::uint32_t resolve_editor_background(const Processor& processor,
                                        const view::View* root) noexcept {
    PULP_TRY {
        if (auto declared = processor.editor_background())
            return *declared & 0xFFFFFFu;
    }
    PULP_CATCH_ALL {}
    if (root) {
        PULP_TRY {
            if (auto themed = root->theme().color("bg.primary"))
                return pack_rgb(*themed);
        }
        PULP_CATCH_ALL {}
    }
    return view::kEditorHostClearRgb;
}

ViewBridge::ViewBridge(Processor& processor, state::StateStore& store)
    : ViewBridge(processor, store, Options{}) {}

ViewBridge::ViewBridge(Processor& processor, state::StateStore& store, Options options)
    : ViewBridge(processor, store, {}, options) {}

ViewBridge::ViewBridge(Processor& processor, state::StateStore& store,
                       runtime::AliveToken::Handle owner_alive)
    : ViewBridge(processor, store, std::move(owner_alive), Options{}) {}

ViewBridge::ViewBridge(Processor& processor, state::StateStore& store,
                       runtime::AliveToken::Handle owner_alive, Options options)
    : processor_(processor),
      store_(store),
      options_(options),
      supports_editor_reload_(processor.supports_editor_reload()),
      owner_alive_(owner_alive ? std::move(owner_alive)
                               : local_owner_alive_.capture()),
      last_state_restore_revision_(store.state_restore_revision()),
      size_hints_(safe_view_size(processor)) {
    width_ = size_hints_.preferred_width;
    height_ = size_hints_.preferred_height;
}

ViewBridge::~ViewBridge() {
    // Flip liveness FIRST so a display-link idle pump that races this teardown
    // (or a stale pump left on a host after a bridge replacement) reads false and
    // no-ops before we tear down the store / scripted session in close(). Guard
    // against a moved-from bridge (alive_ would be null). NOTE: the pump's
    // check-then-use is only safe because both the pump and this teardown run on
    // the host main thread — the token makes the no-op DECISION safe, not a
    // cross-thread deref of bridge_ptr.
    if (alive_) alive_->store(false, std::memory_order_release);
    close();
}

bool ViewBridge::open(std::string* error) {
    view::register_audio_widgets();
    if (!owner_is_alive()) {
        if (error) *error = "ViewBridge: processor owner has been destroyed";
        return false;
    }
    if (view_raw_) return true;
    last_error_.clear();

    // A host-embedded editor returns its view before the scripted document is
    // evaluated: the host is blocked in this call and shows nothing of the
    // editor until it returns. Covers the default scripted editor below and a
    // processor-built editor that loads its session with load_deferrable(); a
    // processor that calls plain load() here is warned once when it blocks.
    std::optional<view::ScopedDeferredDocumentLoad> defer_document_load;
    if (options_.defer_document_load) defer_document_load.emplace();

    // First chance: let the processor supply a fully custom view.
    auto custom = safe_create_view(processor_);
    if (custom) {
        view_ = std::move(custom);
        if (safe_active_scripted_ui(processor_)) {
            in_place_scripted_ui_reload_ =
                safe_supports_in_place_scripted_ui_reload(processor_);
            uses_script_ui_ = true;
        }
    } else {
        // Fall back to the scripted-UI or AutoUi default.
        auto value_channel_access =
            processor_value_channel_access(processor_, owner_alive_);
        // The editor assets declared for this plug-in: its keyed bundle entry
        // when it has one, otherwise the binary's own registration. The id also
        // keys an embedded editor's persisted stores.
        const std::string plugin_id = safe_plugin_id(processor_);
        const auto assets = editor_assets_for(plugin_id.empty() ? nullptr : plugin_id.c_str());
        auto instance =
            build_editor_ui_for_assets(assets, store_, options_.enable_hot_reload, &last_error_,
                                       std::move(value_channel_access), plugin_id);
        if (!instance.root) {
            if (error) *error = last_error_.empty() ? "ViewBridge: failed to build editor UI" : last_error_;
            return false;
        }
        view_ = std::move(instance.root);
        scripted_ui_ = std::move(instance.scripted_ui);
        uses_script_ui_ = instance.uses_script_ui;
        // Neither a custom create_view() nor a scripted UI supplied the tree, so
        // build_editor_ui() fell through to AutoUi. That's the one editor whose
        // fitting size we can derive from the store (see below).
        uses_auto_ui_ = !instance.uses_script_ui;
    }
    view_raw_ = view_.get();
    // Resolved now, before any adapter builds its host: the host paints this
    // under the tree from its very first frame, while the document may still
    // be pending (view-first opening).
    editor_background_rgb_ = resolve_editor_background(processor_, view_raw_);

    // Tell the scripted editor where it lives, so a document can keep its
    // plain-key global shortcuts standalone-only (see EditorHostKind).
    if (view::ScriptedEditorSession* session = scripted_ui()) {
        session->set_host_kind(
            processor_.editor_host_kind() == EditorHostKind::standalone
                ? "standalone" : "plugin");
    }

    // Install the runtime host surfaces on the fresh tree. Without this,
    // View::host_params() is null for every view Pulp itself builds, and an
    // imported design that opted into route_changes_to_host_params(true) turns
    // its knobs against nothing. The surface resolves a design param_key to the
    // store parameter whose ParamInfo::name matches it.
    host_param_surface_ =
        std::make_unique<view::StateStoreHostParamSurface>(store_, owner_alive_);
    view_raw_->set_host_params(host_param_surface_.get());
    view_raw_->set_host_actions(host_actions_);

    size_hints_ = safe_view_size(processor_);
    // Has the processor declared its OWN size? Three ways it can:
    //   - a DESIGN_WIDTH/HEIGHT import or a view_size() override → min/aspect set;
    //   - an editor_size() override → preferred differs from the SDK default.
    // Only when none of those hold (bare {400,300}, no bounds) is the size the
    // untouched default that AutoUi should fill in. This deliberately leaves any
    // explicit editor_size() choice — even one that would clip — to the plugin.
    constexpr uint32_t kDefaultPreferredWidth = 400;   // Processor::editor_size()
    constexpr uint32_t kDefaultPreferredHeight = 300;  // default, in processor.hpp
    const bool size_unset = size_hints_.min_width == 0 &&
                            size_hints_.min_height == 0 &&
                            size_hints_.aspect_ratio <= 0.0 &&
                            size_hints_.preferred_width == kDefaultPreferredWidth &&
                            size_hints_.preferred_height == kDefaultPreferredHeight;
    if (uses_auto_ui_ && size_unset) {
        // The AutoUi default editor is the one tree whose fitting size we can
        // compute from the store. Adopt it and derive resizable min/max +
        // aspect via view_size_from_design(), so should_pin_design_viewport()
        // engages the pin + aspect lock: the generated knob grid opens large
        // enough to show every parameter and then scales uniformly (min-clamped
        // so nothing truncates) instead of clipping its top row. A processor
        // that declared any explicit size keeps it — this only fills the default.
        const auto fit = view::AutoUi::preferred_size(store_);
        size_hints_ = view_size_from_design(fit.width, fit.height);
    } else if (view_ && !uses_script_ui_) {
        // A NATIVE create_view() already computed its own layout bounds; make the
        // host window match them exactly so the editor's own edge padding is never
        // clipped (otherwise a plugin that doesn't declare DESIGN_WIDTH/HEIGHT gets
        // the default window size, which can be narrower than the laid-out editor —
        // the right column + padding then fall off the right/bottom edge). Scripted
        // UIs keep the processor-declared view_size(). This is SDK-level: every
        // native editor is sized correctly without per-plugin hardcoding.
        const auto b = view_->bounds();
        if (b.width > 0.0f && b.height > 0.0f) {
            size_hints_.preferred_width = static_cast<uint32_t>(b.width + 0.5f);
            size_hints_.preferred_height = static_cast<uint32_t>(b.height + 0.5f);
        }
    }
    width_ = size_hints_.preferred_width;
    height_ = size_hints_.preferred_height;
    attached_ = false;
    released_ = false;
    last_reload_generation_ = processor_.editor_reload_generation();
    return true;
}

bool ViewBridge::poll_state_restore() {
    if (!owner_is_alive() || !view_raw_) return false;
    const auto revision = store_.state_restore_revision();
    if (revision == last_state_restore_revision_) return false;
    last_state_restore_revision_ = revision;
    store_.reconcile_restore_listeners();
    return true;
}

bool ViewBridge::poll_editor_reload() {
    // supports_editor_reload() is a static property of the processor, cached at
    // construction. The idle pump that calls this runs from the display link and
    // can fire after the host has freed the Processor while the editor bridge is
    // still alive (in AU the audio unit and the view controller have independent,
    // host-ordered lifetimes) -- so the pump must never make a virtual call on
    // processor_ for the common non-reload case. This crashed the AU embedded in
    // Ableton Live: EXC_BAD_ACCESS in this call on a dangling processor_.
    if (!owner_is_alive() || !view_raw_ || !supports_editor_reload_) return false;
    // False from the rebuild may also mean that the new script closed the
    // editor, so nothing of this bridge is used after it.
    const uint64_t gen = processor_.editor_reload_generation();
    if (gen == last_reload_generation_) return false;
    // Consume the generation only on a SUCCESSFUL rebuild. If create_view()
    // returns null transiently, leave last_reload_generation_ so the next tick
    // retries instead of stranding the stale UI until another swap.
    if (rebuild_primary_view()) {
        last_reload_generation_ = gen;
        return true;
    }
    return false;
}

bool ViewBridge::rebuild_primary_view() {
    if (!owner_is_alive() || !view_raw_) return false;
    // The new editor's script runs below. The host may close the editor from it,
    // and may destroy this bridge and the instance too.
    const view::EditorCallScope call;
    const auto alive = alive_;
    const auto* root = view_raw_;
    const auto closed = [&] {
        return !alive->load(std::memory_order_acquire) || view_raw_ != root || !owner_is_alive();
    };
    // A custom processor-owned ScriptedUiSession already owns the live root,
    // inspector bridge, and GPU-surface attachment. Reload it in place instead
    // of calling create_view(), which would replace the session and strand raw
    // host subscriptions on the destroyed instance. Keep this mode cached from
    // open() so a failed reload cannot change the retry path.
    if (in_place_scripted_ui_reload_) {
        std::string reload_error;
        bool reloaded = false;
        PULP_TRY { reloaded = processor_.reload_active_scripted_ui_in_place(&reload_error); }
        PULP_CATCH_ALL { return false; }
        if (closed())
            return false;
        if (!reloaded) {
            last_error_ = reload_error;
            return false;
        }
        size_hints_ = safe_view_size(processor_);
        width_ = size_hints_.preferred_width;
        height_ = size_hints_.preferred_height;
        return true;
    }
    // Re-run create_view() on the (hot-swapped) processor to get the new editor.
    auto fresh = safe_create_view(processor_);
    if (closed()) {
        view::EditorCallScope::release(std::move(fresh));
        return false;
    }
    if (!fresh) return false;

    // Transplant the fresh content into the SAME root View object the host holds
    // by reference — so the open editor updates in place (no re-attach, works for
    // both the CoreGraphics and GPU hosts). Move children over and mirror the
    // root's background; a P0.2 "hold last frame" is implicit — the host keeps
    // painting the stable root, which now carries the new content.
    while (view_raw_->child_count() > 0) {
        view_raw_->remove_child(view_raw_->child_at(view_raw_->child_count() - 1));
    }
    std::vector<view::View*> order;
    order.reserve(fresh->child_count());
    for (size_t i = 0; i < fresh->child_count(); ++i) order.push_back(fresh->child_at(i));
    for (view::View* child : order) {
        if (auto owned = fresh->remove_child(child)) view_raw_->add_child(std::move(owned));
    }
    if (fresh->has_background_color()) {
        view_raw_->set_background_color(fresh->background_color());
    } else {
        view_raw_->clear_background_color();
    }
    // Carry the new editor's ROOT layout too (not just children + background) — a
    // reloaded editor may change root flex / layout-mode (review 3.1). NOTE: a
    // root-level event handler set on the root inside create_view() is NOT carried
    // (std::function handlers can't be generically transplanted) — attach handlers
    // to child views, or re-instantiate the plugin, if the root must own one.
    view_raw_->flex() = fresh->flex();
    view_raw_->set_layout_mode(fresh->layout_mode());
    view_raw_->invalidate_layout();

    // Refresh size hints (the new editor may prefer a different size). NOTE: the
    // host owns the window; a preferred-size CHANGE across reload is not renotified
    // to the host here (review 3.2, LOW) — the editor lays out to the host's current
    // size, and a size change needs a re-instantiate for now.
    size_hints_ = safe_view_size(processor_);
    width_ = size_hints_.preferred_width;
    height_ = size_hints_.preferred_height;
    return true;
}

bool ViewBridge::prepare_first_frame(view::PluginViewHost& host) {
    // The start of an editor open, for a trace that compares editor stacks:
    // every format calls this as it attaches the editor, content-first or not.
    // The host marks the other end with `editor_first_present`.
    PULP_TRACE_INSTANT("render", "editor_attach_begin");
    // View-first keeps the previous order exactly: the display link paints the
    // first frame once the host shows the view.
    if (!view_raw_ || !options_.content_first_open)
        return false;
    PULP_TRACE_SCOPE_NAMED("render", "editor_first_frame");
    // The document may close the editor while it loads.
    const view::EditorCallScope call;
    const auto alive = alive_;
    const auto closed = [&] { return !alive->load(std::memory_order_acquire) || !view_raw_; };
    {
        if (view::ScriptedEditorSession* session = scripted_ui();
            session && session->document_load_pending()) {
            std::string load_error;
            // Reports through the session's loaded callback either way; a
            // failure leaves the root to the processor's fail-closed path.
            if (!session->complete_pending_load(&load_error)) {
                runtime::log_error("Editor document failed to load: {}", load_error);
            }
            if (closed())
                return false;
        }
        // The idle pump is what the display link runs per frame: store
        // listeners, a pending state restore, and the session's frame
        // callbacks (timers, requestAnimationFrame, settle rounds).
        PULP_TRACE_SCOPE_NAMED("render", "editor_first_frame_settle");
        const auto pump = make_editor_idle_pump(*this);
        const auto started = std::chrono::steady_clock::now();
        for (int round = 0; round < kFirstFrameSettleRounds; ++round) {
            view::ScriptedEditorSession* session = scripted_ui();
            if (!session || !session->settling())
                break;
            if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                          started)
                    .count() >= kFirstFrameSettleBudgetMs)
                break;
            pump();
            if (closed())
                return false;
        }
    }
    return host.present_first_frame();
}

view::ScriptedUiSession* ViewBridge::scripted_ui() {
    if (scripted_ui_) return scripted_ui_.get();
    if (!owner_is_alive()) return nullptr;  // host freed the owner
    return safe_active_scripted_ui(processor_);
}

const view::ScriptedUiSession* ViewBridge::scripted_ui() const {
    if (scripted_ui_) return scripted_ui_.get();
    if (!owner_is_alive()) return nullptr;
    PULP_TRY { return processor_.active_scripted_ui(); }
    PULP_CATCH_ALL { return nullptr; }
}

void ViewBridge::visit_scripted_ui(
    const std::function<void(view::ScriptedUiSession*)>& visitor) {
    if (!visitor) return;
    if (scripted_ui_) {
        visitor(scripted_ui_.get());
        return;
    }
    if (!owner_is_alive()) {
        visitor(nullptr);
        return;
    }
    processor_.visit_active_scripted_ui(visitor);
}

void ViewBridge::visit_scripted_ui(
    const std::function<void(const view::ScriptedUiSession*)>& visitor) const {
    if (!visitor) return;
    if (scripted_ui_) {
        visitor(scripted_ui_.get());
        return;
    }
    if (!owner_is_alive()) {
        visitor(nullptr);
        return;
    }
    static_cast<const Processor&>(processor_).visit_active_scripted_ui(visitor);
}

void ViewBridge::notify_attached() {
    if (!view_raw_ || attached_) return;
    attached_ = true;
    if (owner_is_alive()) {
        PULP_TRY { processor_.on_view_opened(*view_raw_); }
        PULP_CATCH_ALL {}
    }
}

std::unique_ptr<view::View> ViewBridge::release_view() {
    if (!view_ || released_) return nullptr;
    released_ = true;
    return std::move(view_);  // view_raw_ stays valid so lifecycle keeps dispatching
}

void ViewBridge::pump_store_listeners() {
    if (!owner_is_alive()) return;
    PULP_TRACE_SCOPE_NAMED("state", "editor_pump_listeners");
    // A listener may edit a parameter, and the host may close the editor then.
    const auto alive = alive_;
    store_.pump_listeners();
    if (alive->load(std::memory_order_acquire))
        sync_design_frames_from_host();
}

std::size_t ViewBridge::sync_design_frames_from_host() {
    if (!view_raw_) return 0;   // not open: nothing to pull into
    std::size_t synced = sync_design_frames(view_raw_);
    for (auto& s : secondaries_)
        synced += sync_design_frames(s.view.get());
    return synced;
}

bool ViewBridge::notify_owner_released() noexcept {
    if (owner_is_alive() || owner_release_notified_ || !view_raw_)
        return false;
    owner_release_notified_ = true;
    tell_owner_released(view_raw_, secondaries_);
    return true;
}

void ViewBridge::close() {
    close_impl(false);
}

void ViewBridge::close(std::unique_ptr<ViewBridge> bridge) {
    if (!bridge)
        return;
    bridge->close();
    view::EditorCallScope::release(std::move(bridge));
}

void ViewBridge::close_before_owner_destroyed() {
    close_impl(true);
}

void ViewBridge::close_impl(bool retire_owner) {
    if (!view_raw_) {
        if (retire_owner && owner_alive_)
            owner_alive_->store(false, std::memory_order_release);
        return;
    }
    const bool inside_editor_call = view::EditorCallScope::active();
    // Ending the open gestures calls the host, which may close the editor again,
    // release this bridge or destroy the instance. The inner close then does
    // what is left, this one stops, and the scope keeps the tree until here.
    const view::EditorCallScope call;
    const auto alive = alive_;
    const bool destroying = !alive->load(std::memory_order_acquire);
    const auto owner = owner_alive_;
    runtime::AliveToken::on_retire(owner, &alive,
                                   [this, alive, destroying, thread = std::this_thread::get_id()] {
                                       if (std::this_thread::get_id() == thread &&
                                           (destroying || alive->load(std::memory_order_acquire)))
                                           close_impl(false);
                                   });
    const runtime::ScopeGuard cancel([&] { runtime::AliveToken::cancel_on_retire(owner, &alive); });
    // The scope keeps this root, so an editor that the host opens on this bridge
    // meanwhile has another address.
    const auto* root = view_raw_;
    const auto done_by_inner_close = [&] {
        if ((destroying || alive->load(std::memory_order_acquire)) && view_raw_ == root)
            return false;
        if (retire_owner && owner)
            owner->store(false, std::memory_order_release);
        return true;
    };
    // A tree that outlived its owner hears so before it is torn down.
    notify_owner_released();
    if (std::exchange(attached_, false) && owner_is_alive()) {
        PULP_TRY {
            processor_.on_view_closed(*view_raw_);
        }
        PULP_CATCH_ALL {}
        if (done_by_inner_close())
            return;
    }
    // Closed from inside one of the editor's own calls, the tree stays until that
    // call returns. The frame that is running on it, if any, ends here. A
    // released view goes on living, on the clock of the window that has it now.
    if (!released_ && inside_editor_call)
        view_raw_->set_frame_clock(nullptr);
    // Detach the surfaces from the tree BEFORE dropping either. A released view
    // (release_view()) outlives this bridge's surface, so leaving the pointer in
    // place would dangle.
    view_raw_->set_host_params(nullptr);
    view_raw_->set_host_actions(nullptr);
    for (auto& s : secondaries_)
        if (s.view) { s.view->set_host_params(nullptr); s.view->set_host_actions(nullptr); }

    if (auto session = std::move(scripted_ui_)) {
        session->release_root();
        view::EditorCallScope::release(std::move(session));
        if (done_by_inner_close())
            return;
    }
    // A processor-built editor's session borrows this root, and the processor
    // only drops it in on_view_closed() -- which never ran for a view that was
    // opened but not attached (a failed host attach, a harness). Retire its
    // realm before the root goes, unless the root was released to a new owner.
    // Only while the processor lives: once it is gone, so is its session.
    if (!released_ && owner_is_alive()) {
        if (view::ScriptedEditorSession* session = safe_active_scripted_ui(processor_);
            session && session->borrows_root(*view_raw_)) {
            session->release_root();
            if (done_by_inner_close())
                return;
        }
    }
    // The owner is about to go and a released tree may outlive it: retire the
    // token, then tell the tree while view_raw_ still reaches it.
    if (retire_owner) {
        if (owner_alive_)
            owner_alive_->store(false, std::memory_order_release);
        notify_owner_released();
    }
    PULP_TRY {
        view::EditorCallScope::release(std::make_unique<ClosedViews<decltype(secondaries_)>>(
            view_, secondaries_, owner_alive_, owner_alive_ == local_owner_alive_.capture(),
            owner_release_notified_));
    }
    PULP_CATCH_ALL {
        // Out of memory: destroyed at once.
        view_.reset();
        secondaries_.clear();
    }
    view::EditorCallScope::release(std::move(host_param_surface_));
    view_raw_ = nullptr;
    in_place_scripted_ui_reload_ = false;
    uses_script_ui_ = false;
    uses_auto_ui_ = false;
    released_ = false;
    owner_release_notified_ = false;
}

void ViewBridge::resize(uint32_t width, uint32_t height) {
    width_ = width;
    height_ = height;
    if (view_raw_ && attached_ && owner_is_alive()) {
        PULP_TRY { processor_.on_view_resized(*view_raw_, width, height); }
        PULP_CATCH_ALL {}
    }
}

bool ViewBridge::set_preferred_size(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return false;
    if ((size_hints_.min_width > 0 && width < size_hints_.min_width) ||
        (size_hints_.min_height > 0 && height < size_hints_.min_height) ||
        (size_hints_.max_width > 0 && width > size_hints_.max_width) ||
        (size_hints_.max_height > 0 && height > size_hints_.max_height)) {
        return false;
    }
    size_hints_.preferred_width = width;
    size_hints_.preferred_height = height;
    size_hints_.aspect_ratio =
        static_cast<double>(width) / static_cast<double>(height);
    return true;
}

view::View* ViewBridge::attach_secondary_view(std::unique_ptr<view::View> v, ViewRole role) {
    if (!v) return nullptr;
    auto* raw = v.get();
    // A secondary inspector view binds against the same
    // parameter store as the primary editor, so it gets the same surfaces.
    raw->set_host_params(host_param_surface_.get());
    raw->set_host_actions(host_actions_);
    secondaries_.push_back({std::move(v), role});
    return raw;
}

view::HostParamSurface* ViewBridge::host_params() { return host_param_surface_.get(); }

void ViewBridge::set_host_actions(view::HostActionSurface* actions) {
    host_actions_ = actions;
    if (view_raw_) view_raw_->set_host_actions(actions);
    for (auto& s : secondaries_)
        if (s.view) s.view->set_host_actions(actions);
}

bool ViewBridge::detach_secondary_view(view::View* target) {
    for (auto it = secondaries_.begin(); it != secondaries_.end(); ++it) {
        if (it->view.get() == target) {
            secondaries_.erase(it);
            return true;
        }
    }
    return false;
}

size_t ViewBridge::view_count() const {
    return (view_raw_ ? 1u : 0u) + secondaries_.size();
}

view::View* ViewBridge::view_at(size_t index) {
    if (view_raw_) {
        if (index == 0) return view_raw_;
        --index;
    }
    if (index < secondaries_.size()) return secondaries_[index].view.get();
    return nullptr;
}

ViewRole ViewBridge::role_at(size_t index) const {
    if (view_raw_) {
        if (index == 0) return options_.role;
        --index;
    }
    if (index < secondaries_.size()) return secondaries_[index].role;
    return ViewRole::Editor;
}

} // namespace pulp::format
