// VST3 IPlugView implementation
// Creates AutoUi editor view and embeds it in the DAW's window via PluginViewHost.
// Platform-specific rendering is handled by PluginViewHost (CoreGraphics on macOS).

#ifdef PULP_VST3_GUI

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <pluginterfaces/base/keycodes.h>
#include <pulp/runtime/trace.hpp>
#include <pulp/format/editor_idle_pump.hpp>
#include <pulp/format/gpu_host_select.hpp>
#include <pulp/format/vst3_adapter.hpp>
#include <pulp/format/vst3_plug_view.hpp>
#include <pulp/platform/view_fill.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/view/input_events.hpp>
#include <pulp/view/plugin_key_routing.hpp>
#include <pulp/view/text_editor.hpp>
#include <utility>

namespace pulp::format::vst3 {

using namespace Steinberg;

#if defined(__linux__)
namespace {

double valid_scale(double scale) noexcept {
    return scale > 0.0 && std::isfinite(scale) ? scale : 1.0;
}

uint32_t logical_to_pixels(uint32_t value, double scale) noexcept {
    if (value == 0)
        return 0;
    const auto scaled = std::llround(static_cast<double>(value) * valid_scale(scale));
    if (scaled <= 0)
        return 1;
    const auto max = static_cast<long long>(std::numeric_limits<uint32_t>::max());
    return static_cast<uint32_t>(scaled > max ? max : scaled);
}

uint32_t pixels_to_logical(uint32_t value, double scale) noexcept {
    if (value == 0)
        return 0;
    const auto unscaled = std::llround(static_cast<double>(value) / valid_scale(scale));
    if (unscaled <= 0)
        return 1;
    const auto max = static_cast<long long>(std::numeric_limits<uint32_t>::max());
    return static_cast<uint32_t>(unscaled > max ? max : unscaled);
}

} // namespace
#endif

#if defined(__linux__)
// VST3 3.6.8's Linux contract gives the plug-in an IRunLoop through the host's
// IPlugFrame. The timer callback is therefore host-owned and UI-thread bound;
// it is the timestamp source for PluginViewHost::advance_frame(). A host that
// does not expose IRunLoop remains static/input-driven, with no fallback worker
// or fabricated 60 Hz clock.
class PulpPlugView::LinuxFrameTimer final : public Linux::ITimerHandler {
  public:
    explicit LinuxFrameTimer(PulpPlugView& owner) : owner_(&owner) {}

    void PLUGIN_API onTimer() override {
        if (owner_)
            owner_->on_linux_frame_timer();
    }

    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (!obj)
            return kInvalidArgument;
        *obj = nullptr;
        if (FUnknownPrivate::iidEqual(iid, Linux::ITimerHandler::iid) ||
            FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
            *obj = static_cast<Linux::ITimerHandler*>(this);
            addRef();
            return kResultTrue;
        }
        return kNoInterface;
    }

    uint32 PLUGIN_API addRef() override {
        return 1;
    }
    uint32 PLUGIN_API release() override {
        return 1;
    }

    void clear_owner() {
        owner_ = nullptr;
    }

  private:
    PulpPlugView* owner_ = nullptr;
};
#endif

// Keeps the concrete editor type out of vst3_adapter.cpp, so the audio
// adapter compiles without pulp/view on its include path. Declared in
// vst3_adapter.hpp.
IPlugView* make_plug_view(Processor& processor, state::StateStore& store,
                          runtime::AliveToken::Handle owner_alive,
                          std::shared_ptr<RememberedEditorSize> remembered) {
    return new PulpPlugView(processor, store, std::move(owner_alive), std::move(remembered));
}

PulpPlugView::PulpPlugView(Processor& processor, state::StateStore& store,
                           runtime::AliveToken::Handle owner_alive,
                           std::shared_ptr<RememberedEditorSize> remembered)
    : CPluginView(nullptr), processor_(processor), store_(store),
      bridge_(processor, store, std::move(owner_alive), ViewBridge::Options::hosted_editor()),
      remembered_(std::move(remembered)) {
    // The remembered size only seeds a new view: from here on the view owns its
    // size, whatever other views of this processor are given.
    if (remembered_ && remembered_->width != 0 && remembered_->height != 0)
        current_size_ = {remembered_->width, remembered_->height};
    const auto size = initial_size();
    ViewRect r(0, 0, static_cast<int32>(size.first), static_cast<int32>(size.second));
    setRect(r);
}

std::pair<uint32_t, uint32_t> PulpPlugView::initial_size() const {
    if (current_size_.first != 0 && current_size_.second != 0)
        return current_size_;
    const auto& hints = bridge_.size_hints();
    return {hints.preferred_width, hints.preferred_height};
}

PulpPlugView::~PulpPlugView() {
    unregister_linux_frame_timer();
}

tresult PLUGIN_API PulpPlugView::setFrame(IPlugFrame* frame) {
#if defined(__linux__)
    // Hosts commonly clear the frame before removed(). Unregister first so a
    // queued IRunLoop callback cannot retain this view while its IPlugFrame
    // is being released; a replacement frame starts a fresh registration.
    if (linux_timer_registered_)
        unregister_linux_frame_timer();
#endif
    const auto result = CPluginView::setFrame(frame);
#if defined(__linux__)
    if (result == kResultTrue && editor_host_ && isAttached())
        register_linux_frame_timer();
#endif
    return result;
}

#if defined(__linux__)
void PulpPlugView::register_linux_frame_timer() {
    if (linux_timer_registered_ || !plugFrame)
        return;

    void* queried = nullptr;
    if (plugFrame->queryInterface(Linux::IRunLoop::iid, &queried) != kResultTrue ||
        queried == nullptr) {
        runtime::log_warn("VST3 editor: host IRunLoop unavailable; "
                          "continuous animation disabled");
        return;
    }
    linux_run_loop_ = static_cast<Linux::IRunLoop*>(queried);
    if (!linux_frame_timer_)
        linux_frame_timer_ = std::make_unique<LinuxFrameTimer>(*this);
    if (linux_run_loop_->registerTimer(linux_frame_timer_.get(), 16) != kResultTrue) {
        runtime::log_warn("VST3 editor: host IRunLoop refused the 16 ms frame timer; "
                          "continuous animation disabled");
        linux_run_loop_->release();
        linux_run_loop_ = nullptr;
        return;
    }
    linux_timer_registered_ = true;
}

void PulpPlugView::unregister_linux_frame_timer() {
    if (linux_frame_timer_)
        linux_frame_timer_->clear_owner();
    if (linux_run_loop_) {
        if (linux_timer_registered_ && linux_frame_timer_)
            linux_run_loop_->unregisterTimer(linux_frame_timer_.get());
        linux_timer_registered_ = false;
        linux_run_loop_->release();
        linux_run_loop_ = nullptr;
    }
    linux_frame_timer_.reset();
}

void PulpPlugView::on_linux_frame_timer() {
    if (!editor_host_ || !isAttached())
        return;
    const double now =
        std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    editor_host_->advance_frame(now);
}
#endif

tresult PLUGIN_API PulpPlugView::isPlatformTypeSupported(FIDString type) {
#ifdef __APPLE__
    if (strcmp(type, kPlatformTypeNSView) == 0) return kResultTrue;
#elif defined(_WIN32)
    if (strcmp(type, kPlatformTypeHWND) == 0) return kResultTrue;
#elif defined(__linux__)
    if (strcmp(type, kPlatformTypeX11EmbedWindowID) == 0) return kResultTrue;
#endif
    return kResultFalse;
}

tresult PLUGIN_API PulpPlugView::attached(void* parent, FIDString type) {
    PULP_TRACE_SCOPE_NAMED("lifecycle", "vst3_editor_attached");
    std::string editor_error;
    if (!bridge_.open(&editor_error)) {
        runtime::log_error("VST3 editor: failed to build editor UI ({})", editor_error);
        return kResultFalse;
    }

    const auto& hints = bridge_.size_hints();
    const auto gpu = decide_gpu_host(bridge_);
    const auto [width, height] = initial_size();
    const auto opts = editor_host_options(bridge_, gpu, {width, height});

    editor_host_ = view::PluginViewHost::create(*bridge_.view(), opts);
    if (!editor_host_) {
        runtime::log_error("VST3 editor: PluginViewHost::create() failed");
        bridge_.close();
        return kResultFalse;
    }
#if defined(__linux__)
    if (scale_factor_stated_)
        editor_host_->set_scale_factor(static_cast<float>(scale_factor_));
    else
        scale_factor_ = valid_scale(editor_host_->scale_factor());
#endif
    // Run editor automation, restore/reload, and scripted work per vsync.
    editor_host_->set_idle_callback(make_editor_idle_pump(bridge_));

    // Subscribe to the host's GPU-surface lifecycle BEFORE attaching. On
    // Windows the surface is created inside attach_to_parent(), so a read taken
    // here would be null forever; the subscription picks up that creation (and
    // the matching teardown on removed()) instead. Also owns the CPU-fallback
    // diagnostic, so it can only fire once the state is actually decided.
    gpu_surface_binding_ =
        bind_gpu_surface(*editor_host_, bridge_.scripted_ui(), gpu, "VST3");

    const auto result = editor_host_->try_attach_to_parent(parent)
                            ? CPluginView::attached(parent, type)
                            : kResultFalse;
    if (result != kResultTrue) {
        // Drop the subscription before the session it writes into goes away
        // with bridge_.close().
        gpu_surface_binding_.reset();
        editor_host_->detach();
        editor_host_.reset();
        bridge_.close();
        return result;
    }
    // VST3 states every size through onSize.
    fill_ = platform::fill_superview_on_resize(editor_host_->native_handle());
    if (current_size_.first != 0 && current_size_.second != 0)
        bridge_.resize(current_size_.first, current_size_.second);

    // Linux hosts supply the UI scheduler through IPlugFrame::IRunLoop. The
    // frame may be installed before or after attached(), so setFrame() also
    // retries this registration when a late frame arrives.
    register_linux_frame_timer();

    // Resize contract: the shared should_pin_design_viewport() predicate
    // (plugin_descriptor.hpp) — pin+lock unless the plugin opted into free
    // drag (resizable + aspect_ratio==0), where checkSizeConstraint only
    // clamps min/max and the root reflows via Yoga at the host size.
    //
    // Set AFTER attach succeeds so a failed attach doesn't install the
    // pointTransform block on a host that's about to be destroyed.
    configure_native_viewport(*editor_host_, hints);

    // Editor-INITIATED resize: let the editor ask the DAW to resize the plugin
    // window (e.g. a chrome-hiding mode wanting a smaller shape). The handler
    // publishes the new hints optimistically because a host may synchronously
    // query them from inside IPlugFrame::resizeView. A refusal rolls them back
    // and leaves the viewport untouched. Cleared in removed() before the editor
    // host it captures is destroyed.
    processor_.set_editor_resize_handler(
        this,
        [this](uint32_t w, uint32_t h) -> bool {
            if (!plugFrame) return false;
            // The host may call getSize or onSize from inside resizeView, so
            // the view takes the size first and gives it back on a refusal,
            // unless the host has stated a size of its own meanwhile.
            const auto previous = current_size_;
            const auto sizes_before = host_sizes_;
            current_size_ = {w, h};
            const bool accepted = detail::negotiate_preferred_size(
                bridge_, w, h,
                [this](uint32_t requested_width,
                       uint32_t requested_height) -> bool {
                    Steinberg::ViewRect rect;
                    rect.left = 0;
                    rect.top = 0;
                    rect.right = static_cast<Steinberg::int32>(
#if defined(__linux__)
                        logical_to_pixels(requested_width, scale_factor_)
#else
                        requested_width
#endif
                    );
                    rect.bottom = static_cast<Steinberg::int32>(
#if defined(__linux__)
                        logical_to_pixels(requested_height, scale_factor_)
#else
                        requested_height
#endif
                    );
                    return plugFrame->resizeView(this, &rect) ==
                           Steinberg::kResultTrue;
                });
            const bool host_sized = host_sizes_ != sizes_before;
            if (!accepted) {
                if (!host_sized)
                    current_size_ = previous;
                return false;
            }
            if (!host_sized && remembered_)
                *remembered_ = {w, h};

            if (editor_host_) {
                commit_editor_requested_viewport(
                    *editor_host_, bridge_.size_hints(), w, h);
            }
            return true;
        });

    // Attach succeeded — now fire Processor::on_view_opened.
    bridge_.notify_attached();

    // Content-first: the view's first frame is the mounted document, painted
    // before attached() returns (ViewBridge::prepare_first_frame()).
    bridge_.prepare_first_frame(*editor_host_);

    runtime::log_info("VST3 editor: attached ({}x{}, mode={}, gpu={})",
                      hints.preferred_width, hints.preferred_height,
                      gpu.mode, editor_host_->is_gpu_backed());
    return result;
}

tresult PLUGIN_API PulpPlugView::removed() {
    fill_.reset();
    // Close the window mid-drag (mouse never lifted) and the host would keep
    // the automation record open forever. Release everything still held before
    // tearing the editor down, so every beginEdit is balanced by an endEdit.
    store_.release_open_gestures();

    // Drop the editor→host resize handler before the editor host it captures.
    processor_.set_editor_resize_handler(this, nullptr);

    unregister_linux_frame_timer();

    // Unsubscribe FIRST: the observer writes into the scripted UI session that
    // bridge_.close() destroys, and the host publishes `unavailable` from both
    // detach() and its destructor. Dropping it here is what makes "no callback
    // after consumer teardown" structural rather than ordering luck.
    gpu_surface_binding_.reset();

    if (editor_host_) {
        editor_host_->detach();
        editor_host_.reset();
    }
    bridge_.close();

    runtime::log_info("VST3 editor: removed");
    return CPluginView::removed();
}

tresult PLUGIN_API PulpPlugView::getSize(ViewRect* size) {
    if (!size) return kInvalidArgument;
    const auto [width, height] = initial_size();
    size->left = 0;
    size->top = 0;
    size->right = static_cast<int32>(
#if defined(__linux__)
        logical_to_pixels(width, scale_factor_)
#else
        width
#endif
    );
    size->bottom = static_cast<int32>(
#if defined(__linux__)
        logical_to_pixels(height, scale_factor_)
#else
        height
#endif
    );
    return kResultTrue;
}

tresult PLUGIN_API PulpPlugView::canResize() {
    // Resizable iff the plugin declares non-zero min bounds — the same
    // convention CLAP's gui_can_resize uses (clap_entry.hpp). A plugin that
    // uses the base-class default (min==0) is fixed-size: report kResultFalse
    // so the host doesn't offer a resize grip. When resizable, checkSizeConstraint()
    // enforces the per-mode constraint (aspect snap when locked, min/max clamp
    // when free).
    const auto& hints = bridge_.size_hints();
    const bool resizable = hints.min_width > 0 && hints.min_height > 0;
    return resizable ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API PulpPlugView::checkSizeConstraint(ViewRect* rect) {
    if (!rect) return kInvalidArgument;
    const auto& hints = bridge_.size_hints();
    if (hints.preferred_width == 0 || hints.preferred_height == 0) {
        return kResultFalse;
    }
    int32 w = rect->getWidth();
    int32 h = rect->getHeight();
    if (w <= 0 || h <= 0) return kResultFalse;
#if defined(__linux__)
    w = static_cast<int32>(pixels_to_logical(static_cast<uint32_t>(w), scale_factor_));
    h = static_cast<int32>(pixels_to_logical(static_cast<uint32_t>(h), scale_factor_));
#endif

    auto clamp = [](int32 v, uint32_t lo, uint32_t hi) {
        if (lo > 0 && v < static_cast<int32>(lo)) v = static_cast<int32>(lo);
        if (hi > 0 && v > static_cast<int32>(hi)) v = static_cast<int32>(hi);
        return v;
    };

    // Free-resize contract: resizable (min>0) with aspect_ratio==0 means "any
    // ratio; drag freely within [min,max]". Clamp each axis independently — NO
    // aspect snap — so the host lets the user pick any box in bounds and the
    // root reflows via Yoga at that size.
    const bool resizable = hints.min_width > 0 && hints.min_height > 0;
    const bool free_resize = resizable && hints.aspect_ratio <= 0.0;
    if (free_resize) {
        w = clamp(w, hints.min_width, hints.max_width);
        h = clamp(h, hints.min_height, hints.max_height);
        rect->right =
            rect->left +
#if defined(__linux__)
            static_cast<int32>(logical_to_pixels(static_cast<uint32_t>(w), scale_factor_));
#else
            w;
#endif
        rect->bottom =
            rect->top +
#if defined(__linux__)
            static_cast<int32>(logical_to_pixels(static_cast<uint32_t>(h), scale_factor_));
#else
            h;
#endif
        return kResultTrue;
    }

    // Snap to the design aspect ratio — pick the largest box at the
    // design aspect that fits within the requested rectangle. Same
    // shape the CLAP gui_adjust_size path lands on, mirroring the
    // standalone host's drag-to-resize behavior.
    const double design_aspect =
        static_cast<double>(hints.preferred_width) /
        static_cast<double>(hints.preferred_height);
    const double req_aspect =
        static_cast<double>(w) / static_cast<double>(h);
    if (req_aspect > design_aspect) {
        w = static_cast<int32>(static_cast<double>(h) * design_aspect + 0.5);
    } else if (req_aspect < design_aspect) {
        h = static_cast<int32>(static_cast<double>(w) / design_aspect + 0.5);
    }

    // Respect plugin min/max constraints when defined (zeros pass through).
    // A naive clamp after the aspect snap would re-introduce off-aspect
    // rects (design 2:1, request (500,1000) snaps to (500,250); a
    // min_height=400 clamp gives (500,400) — no longer 2:1). After any
    // clamp, re-snap by EXPANDING the other dimension to restore the
    // design aspect. Matches the CLAP gui_adjust_size shape. (`clamp` is
    // defined above, shared with the free-resize path.)
    auto resnap = [&]() {
        const double aspect_now = static_cast<double>(w) / static_cast<double>(h);
        if (aspect_now > design_aspect) {
            h = static_cast<int32>(static_cast<double>(w) / design_aspect + 0.5);
        } else if (aspect_now < design_aspect) {
            w = static_cast<int32>(static_cast<double>(h) * design_aspect + 0.5);
        }
    };
    const int32 w_clamped = clamp(w, hints.min_width, hints.max_width);
    if (w_clamped != w) { w = w_clamped; resnap(); }
    const int32 h_clamped = clamp(h, hints.min_height, hints.max_height);
    if (h_clamped != h) { h = h_clamped; resnap(); }

    rect->right = rect->left +
#if defined(__linux__)
                  static_cast<int32>(logical_to_pixels(static_cast<uint32_t>(w), scale_factor_));
#else
                  w;
#endif
    rect->bottom = rect->top +
#if defined(__linux__)
                   static_cast<int32>(logical_to_pixels(static_cast<uint32_t>(h), scale_factor_));
#else
                   h;
#endif
    return kResultTrue;
}

#if defined(__linux__)
tresult PLUGIN_API PulpPlugView::setContentScaleFactor(ScaleFactor factor) {
    if (!(factor > 0.0f) || !std::isfinite(static_cast<double>(factor)))
        return kResultFalse;
    scale_factor_ = static_cast<double>(factor);
    scale_factor_stated_ = true;
    if (editor_host_)
        editor_host_->set_scale_factor(static_cast<float>(scale_factor_));

    // VST3 sizes are physical pixels on Linux. Ask the host to restate the
    // current logical editor size at the new scale while retaining the view's
    // logical layout and remembered size.
    if (plugFrame != nullptr) {
        const auto [width, height] = initial_size();
        ViewRect resized(0, 0, static_cast<int32>(logical_to_pixels(width, scale_factor_)),
                         static_cast<int32>(logical_to_pixels(height, scale_factor_)));
        (void)plugFrame->resizeView(this, &resized);
    }
    return kResultTrue;
}
#endif

tresult PLUGIN_API PulpPlugView::onKeyDown(char16 key, int16 keyCode, int16 modifiers) {
    // REAPER with "send all keyboard input to plug-in" OFF (its default) offers
    // keys through the IPlugView pipeline BEFORE its own accelerator table.
    // Returning kResultFalse for Space is what hands it to transport — the
    // NSView key path (keyDown:/performKeyEquivalent:) never sees the event at
    // all, so no view-host-side routing can save a focused chat field. Space is
    // also the ONLY key REAPER delivers well-formed here (host_quirks:
    // reaper_keyboard_only_space), so the handler is deliberately scoped to it;
    // every other key keeps its existing NSView-path behavior.
    if (key != static_cast<char16>(u' ') && keyCode != KEY_SPACE) return kResultFalse;
    // Cmd/Ctrl-Space is a host/system chord (e.g. Spotlight), never text.
    if ((modifiers & (kCommandKey | kControlKey)) != 0) return kResultFalse;
    view::View* root = bridge_.view();
    if (!root) return kResultFalse;

    // Who consumes it is the shared policy's answer — the same one the macOS
    // NSView seam asks — so an open overlay, a focused non-text widget, and a
    // focused text field all behave identically across formats.
    view::PluginKeyOffer offer;
    offer.key.key = view::KeyCode::space;
    offer.key.modifiers =
        static_cast<std::uint16_t>((modifiers & kShiftKey) != 0 ? view::kModShift : 0);
    offer.key.is_down = true;
    // A single delivery point, so this is the only place the root hook is
    // consulted for this press — unlike the NSView seam, where AppKit offers
    // the same key twice and -performKeyEquivalent: owns the hook.
    offer.offer_global_hook = true;
    switch (view::route_plugin_key(*root, offer)) {
    case view::PluginKeyDisposition::consumed:
        root->request_repaint();
        return kResultTrue;
    case view::PluginKeyDisposition::insert_as_text: {
        // VST3 hands over a key, not a composed character, and there is no IME
        // seam on this path — insert the one character Space stands for.
        auto* te = dynamic_cast<view::TextEditor*>(view::plugin_key_focus(*root));
        if (!te)
            return kResultFalse;
        view::TextInputEvent ev;
        ev.text = " ";
        te->on_text_input(ev);
        root->request_repaint();
        return kResultTrue;
    }
    case view::PluginKeyDisposition::forward_to_host:
        break;
    }
    // Nothing claimed it: the host keeps transport.
    return kResultFalse;
}

tresult PLUGIN_API PulpPlugView::onSize(ViewRect* newSize) {
    if (!newSize) return kInvalidArgument;

    auto result = CPluginView::onSize(newSize);

    const auto host_width = newSize->getWidth();
    const auto host_height = newSize->getHeight();
    if (host_width <= 0 || host_height <= 0)
        return result;
#if defined(__linux__)
    uint32_t w = pixels_to_logical(static_cast<uint32_t>(host_width), scale_factor_);
    uint32_t h = pixels_to_logical(static_cast<uint32_t>(host_height), scale_factor_);
#else
    uint32_t w = static_cast<uint32_t>(host_width);
    uint32_t h = static_cast<uint32_t>(host_height);
#endif
    if (w != 0 && h != 0) {
        current_size_ = {w, h};
        ++host_sizes_;
    }
    bridge_.resize(w, h);
    if (remembered_ && w != 0 && h != 0)
        *remembered_ = {w, h};
    if (editor_host_) {
        editor_host_->set_size(w, h);
        if (fill_)
            fill_->set_host_size(w, h, w, h);
    }

    return result;
}

} // namespace pulp::format::vst3

#endif // PULP_VST3_GUI
