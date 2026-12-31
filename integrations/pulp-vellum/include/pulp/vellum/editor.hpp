#pragma once

/// @file
/// Editor-host glue for a Vellum `view::View` tree.
///
/// A plug-in editor type derives from `vellum::view::View` and accepts an
/// `EditorEnv&` or `(EditorEnv&, format::Processor&)` in its constructor.
/// It can return a `format::ViewSize` from `editor_view_size()` to declare
/// resize constraints and an authored viewport.
/// Each window has its own `ParamPortModel` for subscriptions and gesture
/// lifetime while all edits still use Pulp's existing parameter bridge.
///
/// Content-first presentation is opt-in. A root that returns true from
/// `editor_defers_presentation()` opens with the host's native layer showing
/// the plug-in's editor colour and no frame presented. The host presents once
/// the root is ready: at attach for a root without `editor_content_ready()`,
/// otherwise on the first idle tick where it returns true, and never later than
/// `editor_presentation_timeout()` (default 500 ms) after attach.
///
/// Painting on the CPU is opt-in too. A root that returns true from
/// `editor_paints_on_cpu()` is drawn with Skia's raster backend into the host
/// layer, and the editor creates no Metal or Dawn device. It suits a root that
/// draws only 2D content (paths, text, images, SVG); a root that hosts GPU
/// content (a WebGPU or 3D view) keeps the GPU host.

// Set on Windows, where Vellum's libraries exist in Release only
// (_pulp_vellum_check_msvc_runtime in PulpVellumEditorPackage.cmake).
#ifdef PULP_VELLUM_NO_DEBUG_LIBRARIES
#error "This Vellum package has no debug libraries. Build Release, or RelWithDebInfo for debug information."
#endif

#include <pulp/format/editor_automation_requests.hpp>
#include <pulp/format/editor_host.hpp>
#include <pulp/format/editor_package.hpp>
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/events/main_thread_dispatcher.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/vellum/detail/view_automation.hpp>
#include <pulp/vellum/editor_env.hpp>
#include <pulp/vellum/editor_keys.hpp>
#include <pulp/vellum/first_frame_settle.hpp>
#include <pulp/vellum/param_port_model.hpp>
#include <pulp/vellum/visual_port_feed.hpp>

#include <vellum/view/plugin_view_host.hpp>
#include <vellum/view/scripted_editor_session.hpp>
#if __has_include(<vellum/view/scripted_ui_prewarm.hpp>)
#include <vellum/view/scripted_ui_prewarm.hpp>
#define PULP_VELLUM_EDITOR_HAS_PREWARM 1
#endif
#include <vellum/graphics/dawn_native_bootstrap.hpp>
#include <vellum/view/view.hpp>
#include <vellum/view/view_lifecycle.hpp>

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace pulp::vellum {

#ifdef PULP_VELLUM_EDITOR_HAS_PREWARM
namespace detail {

/// Hand a processor's `editor_prewarm()` to Vellum's background worker, which
/// compiles its scripts and verifies its materialized documents before the
/// editor opens. Format adapters ask for this right after a host instantiates
/// the plug-in, long before any editor factory runs, so the scheduler is
/// installed when the image loads, not when the first editor is created.
PULP_FORMAT_IMAGE_LOCAL inline void
schedule_editor_prewarm(const format::Processor::EditorPrewarm& request) {
    ::vellum::view::prewarm_scripted_ui({
        {request.scripts.begin(), request.scripts.end()},
        {request.materialized_documents.begin(), request.materialized_documents.end()},
    });
}

/// Every image that includes this header gets the scheduler. The scripted
/// editor package installs the same function, so linking both leaves one
/// scheduler, not two.
[[maybe_unused]] PULP_FORMAT_IMAGE_LOCAL inline const bool editor_prewarm_scheduler_installed = [] {
    format::set_editor_prewarm_scheduler(&schedule_editor_prewarm);
    return true;
}();

} // namespace detail
#endif

/// Install Dawn's proc table before Vellum creates the first GPU editor host.
/// The process owns that table; the installed Vellum SDK registers it through
/// its app-host bootstrap, which agrees across plug-ins built on the same Dawn
/// revision. The registration names the plug-in's bundle, so Vellum records
/// which bundle owns the table and its gpu-runtime version, and refuses a later
/// bundle built against a different runtime by name. An empty bundle id (an
/// app or test with none) registers without one. Pulp's own gpu-runtime copy
/// must not be used here: linking it into a plug-in would carry a second Dawn
/// beside the one in Vellum's provider.
PULP_FORMAT_IMAGE_LOCAL inline bool register_editor_dawn_bootstrap(std::string_view bundle_id,
                                                                   std::string* error = nullptr) {
    static std::once_flag once;
    static std::string failure;
    bool log_failure = false;
    std::call_once(once, [&] {
        const bool registered = bundle_id.empty()
                                    ? ::vellum::app_host::register_native_dawn_bootstrap(&failure)
                                    : ::vellum::app_host::register_native_dawn_bootstrap_for_bundle(
                                          bundle_id, &failure);
        if (registered) {
            failure.clear();
        } else {
            if (failure.empty())
                failure = "Vellum did not report a Dawn bootstrap error";
            log_failure = true;
        }
    });
    if (log_failure)
        runtime::log_error("Vellum editor '{}': Dawn bootstrap failed: {}", bundle_id, failure);
    if (error != nullptr)
        *error = failure;
    return failure.empty();
}

namespace detail {
/// Ask a `PluginViewHost` for an offscreen-only GPU surface. True when the
/// installed Vellum host takes the request; an older host has no such option
/// and keeps its presentable surface.
template <typename Options> bool request_offscreen_host(Options& options) {
    if constexpr (requires(Options& o) { o.offscreen = true; }) {
        options.offscreen = true;
        return true;
    } else {
        return false;
    }
}

/// Give a standalone editor the whole keyboard. A plug-in host shares it with
/// the DAW; a standalone app has no DAW to hand keys to, so every
/// key, its global key hook included, stays with the editor. An older host has
/// no such option and keeps its own key delivery.
template <typename Options> bool request_owned_keyboard(Options& options) {
    if constexpr (requires(Options& o) { o.keyboard = Options::Keyboard::owned; }) {
        options.keyboard = Options::Keyboard::owned;
        return true;
    } else {
        return false;
    }
}

/// Have the caller present the open frame (see attach()). True when the
/// installed Vellum host takes the request; an older host paints at attach.
template <typename Options> bool request_caller_presents_first_frame(Options& options, bool on) {
    if constexpr (requires(Options& o) { o.caller_presents_first_frame = true; }) {
        options.caller_presents_first_frame = on;
        return true;
    } else {
        return false;
    }
}
} // namespace detail

/// When an open is followed by a first-frame settle, whether attach skips its
/// own present and leaves the settle's frame as the open's only one. On: the
/// attach frame and the settled frame otherwise reach the screen within one
/// refresh of each other, a frame the host composites and replaces at once.
/// Attach still returns at once; the settle task presents one main-queue turn
/// later, or attach presents itself when no task can be queued.
inline constexpr bool kSkipAttachPresentWhenSettling = true;

template <typename ViewType>
class Editor final : public format::Editor,
                     public format::EditorAttachDiagnostics,
                     public format::EditorNativeView {
    static_assert(std::is_base_of_v<::vellum::view::View, ViewType>,
                  "a Pulp Vellum editor must derive from vellum::view::View");

  public:
    Editor(format::EditorContext& context, std::string bundle_id)
        : Editor(context, bundle_id,
                 [](EditorEnv& env) { return std::make_unique<ViewType>(env); }) {}

    Editor(format::EditorContext& context, format::Processor& processor)
        : Editor(
              context, processor.descriptor().bundle_id,
              [&processor](EditorEnv& env) {
                  if constexpr (std::is_constructible_v<ViewType, EditorEnv&, format::Processor&>)
                      return std::make_unique<ViewType>(env, processor);
                  else
                      return std::make_unique<ViewType>(env);
              },
              processor.editor_background()) {}

  private:
    template <typename MakeRoot>
    Editor(format::EditorContext& context, std::string_view bundle_id, MakeRoot make_root,
           std::optional<std::uint32_t> background = std::nullopt)
        : held_(std::make_unique<Held>(context)),
          keys_after_native_pass_(
              context.query_extension(format::editor_keys_after_native_pass_extension_id) !=
              nullptr) {
        if (auto* visuals = context.visuals()) {
            visual_feed_ = std::make_unique<VisualPortFeed>(*visuals);
            env_.visuals = visual_feed_.get();
            visual_publish_counts_.resize(visual_feed_->channel_count());
            for (std::size_t i = 0; i < visual_publish_counts_.size(); ++i)
                visual_publish_counts_[i] = visual_feed_->publish_count(i);
        }
        root_ = make_root(env_);
        if (failed_to_open())
            return;
        if constexpr (requires(ViewType& view) {
                          { view.editor_view_size() } -> std::convertible_to<format::ViewSize>;
                      }) {
            view_size_ = root_->editor_view_size();
            env_.lifetime_->size_hints = view_size_;
            if (view_size_->preferred_width != 0 && view_size_->preferred_height != 0)
                size_ = {view_size_->preferred_width, view_size_->preferred_height, size_.scale};
        } else if constexpr (requires(ViewType& view) {
                                 {
                                     view.preferred_editor_size()
                                 } -> std::convertible_to<format::EditorSize>;
                             }) {
            const format::EditorSize preferred = root_->preferred_editor_size();
            if (preferred.width != 0 && preferred.height != 0)
                size_ = preferred;
        }
        layout_root();
        // A root that paints on the CPU opens with no GPU stack: no Dawn proc
        // table, device, Graphite context or pipelines, and no wait on a GPU
        // frame when the editor is parented.
        bool paints_on_cpu = false;
        if constexpr (requires(const ViewType& view) {
                          { view.editor_paints_on_cpu() } -> std::convertible_to<bool>;
                      })
            paints_on_cpu = static_cast<const ViewType&>(*root_).editor_paints_on_cpu();
        if (!paints_on_cpu) {
            if (!register_editor_dawn_bootstrap(bundle_id, &bootstrap_error_))
                return;
            root_->set_requires_gpu_host(true);
        }
        ::vellum::view::PluginViewHost::Options options;
        options.size = {size_.width, size_.height};
        options.use_gpu = !paints_on_cpu;
        // A host that never shows the window (a headless capture) needs no
        // presentable surface; the editor renders for frame capture only.
        if (context.query_extension(format::editor_offscreen_extension_id) != nullptr)
            detail::request_offscreen_host(options);
        if (context.host_kind() == format::EditorHostKind::standalone)
            detail::request_owned_keyboard(options);
        if constexpr (
            requires(const ViewType& view) {
                { view.editor_defers_presentation() } -> std::convertible_to<bool>;
            } &&
            requires(::vellum::view::PluginViewHost::Options& o) { o.defer_presentation = true; }) {
            defers_presentation_ =
                static_cast<const ViewType&>(*root_).editor_defers_presentation();
            options.defer_presentation = defers_presentation_;
        }
        // A root that opens in editor_opened() is presented by attach() once
        // it has opened; the host paints nothing when it parents the view, so
        // the open takes one drawable.
        if constexpr (requires(ViewType& view) { view.editor_opened(); })
            detail::request_caller_presents_first_frame(options, !defers_presentation_);
        // The plug-in's declared editor colour is what the host shows before
        // the first frame and wherever the root does not paint.
        if (background)
            options.background_rgb = *background & 0xFFFFFFu;
        host_ = ::vellum::view::PluginViewHost::create(*root_, options);
        if (host_ != nullptr && has_design_viewport()) {
            host_->set_design_viewport(static_cast<float>(view_size_->design_width),
                                       static_cast<float>(view_size_->design_height));
            host_->set_fixed_aspect_ratio(static_cast<float>(view_size_->aspect_ratio));
        }
    }

  public:
    // A host may close the editor from inside one of the editor's own calls, for
    // example in the callback of a parameter its script just set. The window, the
    // parameters and the script are cut off now. The native host and the tree are
    // handed over, so they are destroyed once the outermost such call has
    // returned, or here when there is none. After this the context, the ports,
    // the processor and the host's window may all go away: a root's destructor
    // must not use them.
    //
    // The root goes after the host, and its teardown can still repaint: a
    // ScriptedUiSession quarantines its realm and requests a frame. A host is
    // not required to clear the root's pointer to it, so invalidate() does.
    ~Editor() override {
        detach();
        invalidate();
        // Again here: an invalidate() that is still running has not cut them all
        // off when a callback in it ends this editor.
        (void)cut_off_views();
        *alive_ = false;
        if constexpr (offers_session) {
            if (root_ != nullptr)
                if (::vellum::view::ScriptedEditorSession* session =
                        root_->editor_first_frame_session())
                    session->release_root();
        }
        held_->model.cut_off();
        if (visual_feed_ != nullptr)
            visual_feed_->cut_off();
        // Still here when editor_closing() ended this editor in its own invalidate().
        ::vellum::view::EditorCallScope::release(std::move(host_));
        ::vellum::view::EditorCallScope::release(std::move(held_));
    }

    /// True when the root reports, through an optional
    /// `bool editor_failed_to_open() const`, that it could not build its
    /// content. The factory then returns no editor and no host is created.
    bool failed_to_open() const {
        if constexpr (requires(const ViewType& view) {
                          { view.editor_failed_to_open() } -> std::convertible_to<bool>;
                      })
            return static_cast<const ViewType&>(*root_).editor_failed_to_open();
        else
            return false;
    }

    bool supports_parent(format::NativeParentKind kind) const override {
        return kind == format::NativeParentKind::none ||
               kind == format::NativeParentKind::cocoa_view ||
               kind == format::NativeParentKind::uikit_view ||
               kind == format::NativeParentKind::win32_window ||
               kind == format::NativeParentKind::x11_window;
    }

    bool attach(const format::NativeParent& parent) override {
        if (invalidated_ || !bootstrap_error_.empty())
            return false;
        if (parent.kind == format::NativeParentKind::none)
            return true;
        // Vellum's X11 host takes the parent's window id as the handle value.
        // An X11 parent carries that id in window_id and leaves handle null.
        void* const handle =
            parent.kind == format::NativeParentKind::x11_window
                ? reinterpret_cast<void*>(static_cast<std::uintptr_t>(parent.window_id))
                : parent.handle;
        if (host_ == nullptr || handle == nullptr || !supports_parent(parent.kind) || attached_ ||
            closing_)
            return false;
        // The open runs the root's own code, and the host may close this editor
        // from inside it.
        const ::vellum::view::EditorCallScope call;
        const std::shared_ptr<bool> alive = alive_;
        // The start of an editor open, for a trace that compares editor stacks;
        // Vellum's host marks the other end with `editor_first_present`.
        PULP_TRACE_INSTANT("render", "editor_attach_begin");
        host_detached_ = false;
        if (!host_->try_attach_to_parent(handle) || !*alive || host_ == nullptr)
            return false;
        if (!env_.lifetime_) {
            env_.lifetime_ = std::make_shared<EditorEnv::Attachment>();
            env_.lifetime_->size_hints = view_size_;
        }
        attached_ = true;
        idle_drives_frames_ = parent.kind == format::NativeParentKind::x11_window;
        // No editor_first_frame slices here: they time Pulp-UI's synchronous
        // content-first open, which this editor does not do. An editor open is
        // compared across UI layers from editor_attach_begin above to the
        // host's editor_first_present.
        // Set when attach leaves the open's frame to the first-frame settle.
        bool attach_skipped_present = false;
        if constexpr (requires(ViewType& view) { view.editor_opened(); }) {
            root_->editor_opened();
            if (!*alive || !attached_ || host_ == nullptr)
                return false;
            // Present the opened tree before attach returns. A host that
            // takes caller_presents_first_frame painted nothing when it
            // parented the view, so this is the open's only frame; an older
            // host presented the tree it had then, and this replaces it. A
            // Vellum macOS host that presents its open frames with the Core
            // Animation transaction shows the opened editor first.
            if (!defers_presentation_) {
                attach_skipped_present =
                    kSkipAttachPresentWhenSettling && first_frame_settle_wanted();
                if (!attach_skipped_present)
                    host_->present_first_frame();
                // Presenting lays the tree out, which can run its callbacks.
                if (!*alive || !attached_)
                    return false;
            }
        }
        if (defers_presentation_ && !presentation_resumed_) {
            presentation_pending_ = true;
            attached_at_ = std::chrono::steady_clock::now();
            resume_presentation_when_ready(/*timeout_applies=*/false);
            if (!*alive || !attached_)
                return false;
        }
        // Whether or not the root has editor_opened(), and whether its
        // presentation is deferred: the session hook alone opts in.
        if (first_frame_settle_wanted())
            schedule_first_frame_settle(attach_skipped_present);
        return *alive && attached_;
    }

    void detach() override {
        if (!attached_)
            return;
        const ::vellum::view::EditorCallScope call;
        if (close_attachment() && cut_off_views() && host_ != nullptr) {
            host_detached_ = true;
            host_->detach();
        }
    }

    void invalidate() override {
        if (std::exchange(invalidated_, true))
            return;
        const ::vellum::view::EditorCallScope call;
        if (!close_attachment() || !cut_off_views())
            return;
        if (host_ != nullptr && root_->plugin_view_host() == host_.get())
            root_->set_plugin_view_host(nullptr);
        if (host_ == nullptr)
            return;
        // PluginViewHost::close(), but handed over before it detaches: a callback
        // in that may destroy this editor, and the host has to go before the tree.
        ::vellum::view::PluginViewHost& host = *host_;
        ::vellum::view::EditorCallScope::release(std::move(host_));
        host.set_resize_callback({});
        if (!host_detached_)
            host.detach();
        host.set_idle_callback({});
    }

    format::EditorSize size() const override {
        return size_;
    }

    void* native_view() const noexcept override {
        return host_ != nullptr ? host_->native_handle() : nullptr;
    }

    bool set_size(const format::EditorSize& size) override {
        if (closing_ || invalidated_ || size.width == 0 || size.height == 0)
            return false;
        size_ = size;
        if (view_size_)
            format::detail::clamp_to_hints(*view_size_, size_.width, size_.height);
        const ::vellum::view::EditorCallScope call;
        const std::shared_ptr<bool> alive = alive_;
        layout_root();
        if (!*alive)
            return false;
        if (host_ != nullptr)
            host_->set_size(size_.width, size_.height); // may paint, and call the host
        return *alive;
    }

    format::ViewSize size_hints() const override {
        if (view_size_)
            return *view_size_;
        format::ViewSize hints;
        hints.preferred_width = size_.width;
        hints.preferred_height = size_.height;
        hints.min_width = 1;
        hints.min_height = 1;
        return hints;
    }

    void idle() override {
        if (!env_.lifetime_)
            return;
        const ::vellum::view::EditorCallScope call;
        const std::shared_ptr<bool> alive = alive_;
        // ContractEditorSession pumps ParamPort listeners before this call.
        if constexpr (requires(ViewType& view) { view.editor_idle(); }) {
            if (root_ != nullptr)
                root_->editor_idle();
            if (!*alive)
                return;
        }
        if (host_ == nullptr)
            return;
        if (presentation_pending_)
            resume_presentation_when_ready(/*timeout_applies=*/true);
        if (!*alive || host_ == nullptr)
            return;
        // View damage already marks the frame as needed through PluginViewHost.
        bool published = false;
        for (std::size_t i = 0; i < visual_publish_counts_.size(); ++i) {
            const auto count = visual_feed_->publish_count(i);
            if (std::exchange(visual_publish_counts_[i], count) != count)
                published = true;
        }
        if (published)
            host_->request_frame();
        // Vellum's X11 host has no loop of its own: it reads its input and
        // paints only here. This call may destroy the editor, so it is last.
        if (attached_ && idle_drives_frames_)
            host_->advance_frame(
                std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
                    .count());
    }

    // CLAP hides an editor with a call and leaves its view shown, so the host
    // cannot see it. The next frame allocates again what it needs.
    void visibility_changed(bool visible) override {
        if (!visible && host_ != nullptr)
            host_->release_gpu_caches();
    }

    // Space reaches a focused text field instead of the host's transport;
    // every other key, and Space with nothing to take it, goes back to the
    // host. See editor_keys.hpp.
    format::KeyDisposition offer_key(const format::EditorKeyEvent& event) override {
        if (invalidated_ || root_ == nullptr)
            return format::KeyDisposition::forward;
        const ::vellum::view::EditorCallScope call;
        return offer_editor_key(*root_, event, !keys_after_native_pass_);
    }

    format::EditorAutomation* automation() override {
        return &automation_;
    }

  private:
    std::string_view attach_failure_reason() const noexcept override {
        return bootstrap_error_;
    }

    class Automation final : public format::EditorAutomation,
                             public format::EditorAutomationRequests {
      public:
        explicit Automation(Editor& editor) : editor_(editor) {}

        bool capture_png(std::vector<std::uint8_t>& png) override {
            if (editor_.host_ == nullptr)
                return false;
            const ::vellum::view::EditorCallScope call;
            // Presenting can close the editor, and this object with it.
            const std::shared_ptr<bool> alive = editor_.alive_;
            ::vellum::view::PluginViewHost& host = *editor_.host_;
            if (!host.present_first_frame() || !*alive || editor_.host_ == nullptr)
                return false;
            png = host.capture_back_buffer_png();
            return !png.empty();
        }

        bool observe(std::string_view query_json, std::string& reply_json) override {
            auto result = observe_request(query_json);
            if (result.status != format::AutomationStatus::ok)
                return false;
            reply_json = std::move(result.reply_json);
            return true;
        }

        bool inject_input(std::string_view request_json, std::string& error) override {
            auto result = input_request(request_json);
            if (result.status == format::AutomationStatus::ok)
                return true;
            error = std::move(result.error);
            return false;
        }

        format::AutomationResult observe_request(std::string_view query_json) override {
            if (editor_.root_ == nullptr || editor_.invalidated_)
                return format::AutomationResult::failure(format::AutomationStatus::no_editor,
                                                         "the editor is closed");
            return detail::observe_view_tree(*editor_.root_, query_json);
        }

        format::AutomationResult input_request(std::string_view request_json) override {
            if (editor_.root_ == nullptr || editor_.invalidated_)
                return format::AutomationResult::failure(format::AutomationStatus::no_editor,
                                                         "the editor is closed");
            // The press can destroy the editor, and this object with it.
            const ::vellum::view::EditorCallScope call;
            Held& held = *editor_.held_;
            return detail::inject_view_input(*held.root, request_json, held.press);
        }

      private:
        Editor& editor_;
    };

    // False when a callback in here destroyed this editor.
    [[nodiscard]] bool close_attachment() {
        const std::shared_ptr<bool> alive = alive_;
        // While the parameter bridge is still open, so the gesture it began
        // ends. A view whose processor may be gone hears nothing; see
        // cut_off_views().
        if (root_ != nullptr && env_.owner_reachable())
            detail::cancel_held_press(*root_, held_->press);
        if (!*alive)
            return false;
        held_->press = {};
        ++attach_generation_;
        presentation_pending_ = false;
        if (env_.lifetime_)
            env_.lifetime_->open = false;
        env_.lifetime_.reset();
        if (!std::exchange(attached_, false))
            return true;
        closing_ = true;
        if constexpr (requires(ViewType& view) { view.editor_closing(); })
            root_->editor_closing();
        if (!*alive)
            return false;
        closing_ = false;
        return true;
    }

    // Detaching or destroying the host still sends input to the views: held
    // drag motion, and a cancel for a control that is pressed. A plug-in whose
    // instance was disposed of off the main thread closes its editor after the
    // processor is gone, and those views may reach it. Out of the tree they get
    // neither. They stay alive until the root is destroyed, because the root
    // may hold pointers to them.
    //
    // Still delivered, and able to reach a processor a view uses directly:
    //  - input to the root itself; see EditorEnv::owner_reachable()
    //  - from remove_child(): on_cancelled of a gesture in progress, the end of
    //    a drag that started in a removed view, and on_detached()
    //
    // False when one of those callbacks destroyed this editor. The caller's
    // EditorCallScope keeps `held` until then.
    [[nodiscard]] bool cut_off_views() {
        if (root_ == nullptr || env_.owner_reachable())
            return true;
        const std::shared_ptr<bool> alive = alive_;
        Held& held = *held_;
        while (held.root->child_count() > 0) {
            auto view = held.root->remove_child(held.root->child_at(held.root->child_count() - 1));
            const bool removed = view != nullptr;
            if (removed)
                held.cut_off_views.push_back(std::move(view));
            // Asked first: a callback that destroyed this editor cut the views
            // off itself, this one included.
            if (!*alive)
                return false;
            if (!removed)
                break;
        }
        return true;
    }

    // A scripted root offers its session through an optional
    // `vellum::view::ScriptedEditorSession* editor_first_frame_session()`.
    // When that session's document is still pending or settling after the
    // open's first frame, one main-queue block evaluates it and runs its
    // settle rounds back to back (settle_first_frame()), then presents. The
    // block runs right after the host's set_parent/attach call returns, so the
    // host is not held for it, and the rounds do not wait for display-link
    // frames. An editor that closes first, or reattaches, skips the block. A
    // process with no main-thread backend keeps the idle-driven settle.
    // Whether the open frame is followed by a first-frame settle: the root
    // offers a session, and its document is pending or still settling.
    bool first_frame_settle_wanted() {
        if constexpr (requires(ViewType& view) {
                          {
                              view.editor_first_frame_session()
                          } -> std::convertible_to<::vellum::view::ScriptedEditorSession*>;
                      }) {
            ::vellum::view::ScriptedEditorSession* session = root_->editor_first_frame_session();
            return session != nullptr && (session->document_load_pending() || session->settling());
        } else {
            return false;
        }
    }

    void schedule_first_frame_settle(bool attach_skipped_present) {
        if constexpr (requires(ViewType& view) {
                          {
                              view.editor_first_frame_session()
                          } -> std::convertible_to<::vellum::view::ScriptedEditorSession*>;
                      }) {
            const std::shared_ptr<bool> alive = alive_;
            const std::uint64_t generation = attach_generation_;
            PULP_TRACE_INSTANT("render", "editor_first_frame_settle_scheduled");
            const bool queued = events::MainThreadDispatcher::call_async([this, alive, generation] {
                if (!*alive || generation != attach_generation_)
                    return;
                run_first_frame_settle();
            });
            // No main-thread backend: the idle tick settles the document, and
            // an attach that skipped its present presents now instead.
            if (!queued && attach_skipped_present && host_ != nullptr)
                host_->present_first_frame();
        }
    }

    void run_first_frame_settle() {
        if constexpr (requires(ViewType& view) {
                          {
                              view.editor_first_frame_session()
                          } -> std::convertible_to<::vellum::view::ScriptedEditorSession*>;
                      }) {
            const ::vellum::view::EditorCallScope call;
            const std::shared_ptr<bool> alive = alive_;
            const std::uint64_t generation = attach_generation_;
            // Still the attachment this task was queued for: not destroyed,
            // closed, reattached or closing.
            auto on_this_attach = [&]() -> bool {
                return *alive && generation == attach_generation_ && attached_ && !closing_ &&
                       !invalidated_ && host_ != nullptr && root_ != nullptr;
            };
            if (!on_this_attach())
                return;
            if (::vellum::view::ScriptedEditorSession* session =
                    root_->editor_first_frame_session()) {
                // The settle ends early when the editor closes or its session
                // changes; evaluating the document runs script, which can do
                // either, so that is checked before any round as well.
                auto same_session = [&]() -> bool {
                    return on_this_attach() && root_->editor_first_frame_session() == session;
                };
                // The pump is the idle work a frame runs for this root; a root
                // without editor_idle() is pumped by polling its session. A
                // poll can close the editor: a root's editor_idle() must not
                // touch the root after a poll that did, and the settle checks
                // the attachment again before it does anything more.
                auto pump = [&]() -> bool {
                    if constexpr (requires(ViewType& view) { view.editor_idle(); }) {
                        root_->editor_idle();
                    } else {
                        (void)session->poll();
                    }
                    return same_session();
                };
                FirstFrameSettleResult result;
                {
                    PULP_TRACE_SCOPE_NAMED("render", "editor_first_frame_settle");
                    result = settle_first_frame(*session, pump, first_frame_settle_bounds(),
                                                same_session);
                }
                if (result.load_failed)
                    runtime::log_error("Vellum editor: document failed to load: {}", result.error);
            }
            // However the settle ended, an editor still on this attachment
            // shows its open now: attach may have left that frame to this task.
            if (!on_this_attach())
                return;
            // A deferred root keeps its readiness gate: the settle only
            // brings its content forward, and the gate decides when it shows.
            if (defers_presentation_) {
                if (presentation_pending_)
                    resume_presentation_when_ready(/*timeout_applies=*/false);
                return;
            }
            host_->present_first_frame();
        }
    }

    // May close or destroy this editor, so a caller checks `alive_` afterwards.
    // Ends a deferred open once the root is ready or its timeout has passed.
    // The timeout is measured from attach and checked from idle, so attach
    // itself resumes only a ready root.
    void resume_presentation_when_ready(bool timeout_applies) {
        if (!presentation_pending_ || host_ == nullptr)
            return;
        bool ready = true;
        if constexpr (requires(ViewType& view) {
                          { view.editor_content_ready() } -> std::convertible_to<bool>;
                      }) {
            const std::shared_ptr<bool> alive = alive_;
            ready = static_cast<bool>(root_->editor_content_ready());
            if (!*alive || !presentation_pending_ || host_ == nullptr)
                return;
        }
        if (!ready && timeout_applies) {
            std::chrono::milliseconds timeout{500};
            if constexpr (requires(const ViewType& view) {
                              {
                                  view.editor_presentation_timeout()
                              } -> std::convertible_to<std::chrono::milliseconds>;
                          }) {
                timeout = static_cast<const ViewType&>(*root_).editor_presentation_timeout();
            }
            ready = std::chrono::steady_clock::now() - attached_at_ >= timeout;
            if (ready)
                runtime::log_info("Vellum editor: presenting after a {} ms content timeout",
                                  timeout.count());
        }
        if (!ready)
            return;
        presentation_pending_ = false;
        presentation_resumed_ = true;
        if constexpr (requires(::vellum::view::PluginViewHost& host) {
                          host.resume_presentation();
                      }) {
            host_->resume_presentation();
        }
    }

    bool has_design_viewport() const {
        return view_size_ && view_size_->design_width != 0 && view_size_->design_height != 0;
    }

    void layout_root() {
        if (root_ == nullptr)
            return;
        const bool design = has_design_viewport();
        const auto width = design ? view_size_->design_width : size_.width;
        const auto height = design ? view_size_->design_height : size_.height;
        // Either call can run a callback that destroys this editor. Its caller's
        // EditorCallScope keeps the root.
        ViewType& root = *root_;
        root.set_bounds({0, 0, static_cast<float>(width), static_cast<float>(height)});
        // Under a design viewport the root keeps its authored size at every
        // host size, so a live resize leaves the tree's geometry unchanged and
        // needs no pass; a new root size or any layout change since the last
        // pass still gets one.
        root.layout_children_if_needed();
    }

    // The tree and what it refers to, in one piece so that it can outlive this
    // editor (see ~Editor()). Destroyed in reverse order, the root first.
    struct Held {
        explicit Held(format::EditorContext& context)
            : model(context.params()), env(context, model) {}
        ParamPortModel model;
        std::unique_ptr<VisualPortFeed> visual_feed;
        EditorEnv env;
        // What an automation request left pressed.
        detail::HeldPress press;
        // Views cut_off_views() took out of the root; destroyed after it.
        std::vector<std::unique_ptr<::vellum::view::View>> cut_off_views;
        std::unique_ptr<ViewType> root;
    };
    // Whether the root offers its session (see first_frame_settle_wanted()).
    static constexpr bool offers_session = requires(ViewType& view) {
        {
            view.editor_first_frame_session()
        } -> std::convertible_to<::vellum::view::ScriptedEditorSession*>;
    };

    std::unique_ptr<Held> held_;
    EditorEnv& env_ = held_->env;
    std::unique_ptr<ViewType>& root_ = held_->root;
    std::unique_ptr<VisualPortFeed>& visual_feed_ = held_->visual_feed;
    std::vector<std::uint32_t> visual_publish_counts_;
    std::unique_ptr<::vellum::view::PluginViewHost> host_;
    Automation automation_{*this};
    std::optional<format::ViewSize> view_size_;
    format::EditorSize size_{400, 300, 1.0};
    std::string bootstrap_error_;
    std::chrono::steady_clock::time_point attached_at_{};
    bool defers_presentation_ = false;
    bool presentation_pending_ = false;
    bool presentation_resumed_ = false;
    bool attached_ = false;
    bool host_detached_ = false;
    // The parent is an X11 window, so idle() drives the host's frames.
    bool idle_drives_frames_ = false;
    bool closing_ = false;
    bool invalidated_ = false;
    // Set when the host's key offers follow the native key-equivalent pass,
    // which already offered the root's global hook the press.
    bool keys_after_native_pass_ = false;
    // Lets a queued first-frame settle tell whether this editor still exists
    // and is still on the attach it was scheduled for.
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    std::uint64_t attach_generation_ = 0;
};

template <typename ViewType> class EditorFactory final : public format::EditorFactory {
  public:
    bool supports(format::EditorRole role) const override {
        return role == format::EditorRole::editor || role == format::EditorRole::inspector;
    }

    std::unique_ptr<format::Editor> create(format::Processor& processor,
                                           format::EditorContext& context,
                                           format::EditorRole role) override {
        if (!supports(role))
            return nullptr;
        auto editor = std::make_unique<Editor<ViewType>>(context, processor);
        if (editor->failed_to_open())
            return nullptr;
        return editor;
    }
};

/// Return the image-local factory used by `pulp_add_plugin(... UI <package>)`.
template <typename ViewType> format::EditorFactory* editor_factory() {
    static EditorFactory<ViewType> factory;
    return &factory;
}

} // namespace pulp::vellum
