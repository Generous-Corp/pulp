#include <pulp/format/contract_editor_session.hpp>

#include <pulp/format/detail/editor_size_constraint.hpp>
#include <pulp/format/detail/main_thread_timer.hpp>
#include <pulp/format/native_surface_host.hpp>

#include <pulp/format/processor.hpp>
#include <pulp/platform/view_fill.hpp>
#include <pulp/format/value_channel_visual_port.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/state/store.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <optional>
#include <thread>
#include <utility>

namespace pulp::format {

namespace {

ContractEditorSession::SnapTimerFactory& snap_timer_factory() {
    static ContractEditorSession::SnapTimerFactory factory;
    return factory;
}

// The default snap timer: a main-thread timer that fires once.
class MainThreadSnapTimer final : public ContractEditorSession::SnapTimer {
  public:
    void start(int delay_ms, std::function<void()> fire) override {
        timer_.start(delay_ms, std::move(fire));
    }
    void stop() override {
        timer_.stop();
    }

  private:
    detail::MainThreadTimer timer_;
};

// The editor's view of the processor's value channels, cut when the owner
// goes away. A read registers itself before it looks at the channels, and
// disconnect() waits for registered reads to finish, so once disconnect()
// returns nothing reads the processor's sources again, even if the processor
// is destroyed on another thread right after. Reads stay lock-free.
class SessionVisualPort final : public VisualPort {
  public:
    explicit SessionVisualPort(std::unique_ptr<ValueChannelVisualPort> inner)
        : inner_(std::move(inner)) {}

    // Waits for every registered read to finish, with no time limit, the same
    // policy as StateStoreParamPort::disconnect(): a host that disposes of the
    // plug-in off the main thread can wait here, but returning earlier would
    // let a descheduled read touch the sources after the processor is gone. A
    // read takes no lock and cannot block, and disconnect() never runs inside a
    // read on the same thread, so the wait ends.
    void disconnect() noexcept {
        connected_.store(false);
        const auto slow = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        bool reported = false;
        while (readers_.load() != 0) {
            if (!reported && std::chrono::steady_clock::now() > slow) {
                runtime::log_error("editor host: a visual read is still running while its owner "
                                   "goes away; waiting for it");
                reported = true;
            }
            std::this_thread::yield();
        }
    }

    std::size_t channel_count() const noexcept override {
        Read read(*this);
        return read ? inner_->channel_count() : 0;
    }
    VisualChannelInfo channel(std::size_t index) const noexcept override {
        // The info's strings live in the processor's channel set.
        Read read(*this);
        return read ? inner_->channel(index) : VisualChannelInfo{};
    }
    bool read_scalar(std::size_t index, float& value) noexcept override {
        Read read(*this);
        return read && inner_->read_scalar(index, value);
    }
    std::size_t read_meter(std::size_t index, std::span<float> rms,
                           std::span<float> peak) noexcept override {
        Read read(*this);
        return read ? inner_->read_meter(index, rms, peak) : 0;
    }
    std::size_t read_vector(std::size_t index, std::span<float> samples) noexcept override {
        Read read(*this);
        return read ? inner_->read_vector(index, samples) : 0;
    }
    std::size_t read_events(std::size_t index, std::span<VisualEvent> events) noexcept override {
        Read read(*this);
        return read ? inner_->read_events(index, events) : 0;
    }
    std::uint32_t publish_count(std::size_t index) const noexcept override {
        Read read(*this);
        return read ? inner_->publish_count(index) : 0;
    }

  private:
    class Read {
      public:
        explicit Read(const SessionVisualPort& port) noexcept : port_(port) {
            port_.readers_.fetch_add(1);
            ok_ = port_.connected_.load();
        }
        ~Read() {
            port_.readers_.fetch_sub(1);
        }
        explicit operator bool() const noexcept {
            return ok_;
        }

      private:
        const SessionVisualPort& port_;
        bool ok_ = false;
    };

    std::unique_ptr<ValueChannelVisualPort> inner_;
    mutable std::atomic<int> readers_{0};
    std::atomic<bool> connected_{true};
};

// The port a session offers its editor: one over the processor's value
// channels, or null when it declares none. A processor that hands its
// channels out only under a lease (visit_value_channels(), the reloadable
// shell) can replace them on a reload, and the port resolves its channels
// once, so that editor gets no port rather than one that could dangle.
std::unique_ptr<SessionVisualPort> make_visual_port(Processor& processor) {
    if (auto* channels = processor.value_channels()) {
        auto inner = std::make_unique<ValueChannelVisualPort>(channels);
        if (inner->channel_count() == 0)
            return nullptr;
        return std::make_unique<SessionVisualPort>(std::move(inner));
    }
    bool leased = false;
    processor.visit_value_channels(
        [&](view::ValueChannelSet* channels) { leased = channels != nullptr; });
    if (leased) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true))
            runtime::log_info("editor host: this processor's value channels can be replaced by a "
                              "reload, so its editor gets no visual port");
    }
    return nullptr;
}

} // namespace

void ContractEditorSession::set_snap_timer_factory_for_testing(SnapTimerFactory factory) {
    snap_timer_factory() = std::move(factory);
}

class ContractEditorSession::Context final : public EditorContext {
  public:
    Context(ContractEditorSession& session, ParamPort& port, EditorHostKind kind, HostHooks hooks,
            std::unique_ptr<SessionVisualPort> visuals)
        : session_(session), port_(port), kind_(kind), hooks_(std::move(hooks)),
          visuals_(std::move(visuals)) {}

    ParamPort& params() override {
        return port_;
    }
    VisualPort* visuals() override {
        return visuals_.get();
    }
    bool request_resize(const EditorSize& size) override {
        if (owner_gone_.load() || !hooks_.request_resize || size.width == 0 || size.height == 0)
            return false;
        // Install before calling the host: VST3 and AU may acknowledge inside
        // the hook, while CLAP can acknowledge later through set_size.
        const auto previous_request = pending_resize_;
        const auto request_id = ++resize_request_id_;
        pending_resize_ = size;
        session_.cancel_snap_request();
        // The host may close the editor in the hook, and this context goes with
        // it, also when the session stays.
        const std::weak_ptr<const bool> alive = alive_;
        const auto request = hooks_.request_resize;
        const bool accepted = request(size);
        if (alive.expired())
            return false;
        if (!accepted && resize_request_id_ == request_id)
            pending_resize_ = previous_request;
        return accepted;
    }
    bool acknowledge_resize(std::uint32_t width, std::uint32_t height) {
        if (!pending_resize_ || pending_resize_->width != width ||
            pending_resize_->height != height)
            return false;
        pending_resize_.reset();
        return true;
    }
    bool has_pending_resize(std::uint32_t width, std::uint32_t height) const {
        return pending_resize_ && pending_resize_->width == width &&
               pending_resize_->height == height;
    }
    const std::optional<EditorSize>& pending_resize() const {
        return pending_resize_;
    }
    void cancel_resize_request() {
        ++resize_request_id_;
        pending_resize_.reset();
    }
    bool request_correction(const EditorSize& size) {
        // The editor already took this size. A correction is not a new
        // editor-origin request and must not grant a future resize exemption.
        const auto request = hooks_.request_resize;
        return !owner_gone_.load() && request && request(size);
    }
    bool host_action(const HostActionRequest& request) override {
        if (owner_gone_.load())
            return false;
        const auto act = hooks_.host_action;
        return act ? act(request) : false;
    }
    void owner_gone() {
        owner_gone_.store(true);
        if (visuals_)
            visuals_->disconnect();
    }
    EditorHostKind host_kind() const override {
        return kind_;
    }
    void* query_extension(std::string_view id) override {
        if (id == native_surface_extension_id)
            return as_extension(native_surface_);
        if (id == editor_keys_after_native_pass_extension_id)
            return hooks_.keys_after_native_pass ? &hooks_ : nullptr;
        if (id == editor_offscreen_extension_id)
            return hooks_.offscreen ? &hooks_ : nullptr;
        if (owner_gone_.load() || !hooks_.extension)
            return nullptr;
        return hooks_.extension(id);
    }
    NativeSurfaceHostState& native_surface() {
        return native_surface_;
    }

  private:
    ContractEditorSession& session_;
    std::optional<EditorSize> pending_resize_;
    std::uint64_t resize_request_id_ = 0;
    ParamPort& port_;
    EditorHostKind kind_;
    HostHooks hooks_;
    NativeSurfaceHostState native_surface_;
    std::unique_ptr<SessionVisualPort> visuals_;
    std::atomic<bool> owner_gone_{false};
    std::shared_ptr<const bool> alive_ = std::make_shared<const bool>(true);
};

ContractSessionRegistry::~ContractSessionRegistry() {
    close_all();
}

std::size_t ContractSessionRegistry::size() const {
    std::lock_guard lock(mutex_);
    std::size_t live = 0;
    for (const auto& weak : sessions_)
        if (!weak.expired())
            ++live;
    return live;
}

void ContractSessionRegistry::close_all() {
    std::vector<std::shared_ptr<ContractEditorSession>> live;
    {
        std::lock_guard lock(mutex_);
        for (const auto& weak : sessions_)
            if (auto session = weak.lock())
                live.push_back(std::move(session));
        sessions_.clear();
    }
    if (live.empty())
        return;
    if (detail::is_main_thread()) {
        for (const auto& session : live)
            session->close_for_owner();
        return;
    }
    // Off the main thread: never wait for it (a host's main thread may be
    // waiting for this one). Cut every session from the store now, while it
    // still exists, then close the editors on the main thread later. The
    // posted task holds the sessions, so the last reference drops there.
    for (const auto& session : live)
        session->disconnect_owner();
    // The posted task owns the only references, so this thread never drops
    // the last one (which would destroy an editor here).
    std::function<void()> close = [sessions = std::move(live)]() mutable {
        for (const auto& session : sessions)
            session->close_for_owner();
        sessions.clear();
    };
    if (!detail::post_to_main_thread(close)) {
        runtime::log_error("editor host: no main thread to close an editor on; closing it here");
        close();
    }
}

bool ContractEditorSession::register_with(ContractSessionRegistry& registry) {
    auto self = weak_from_this();
    if (self.expired()) {
        runtime::log_error("editor host: only a shared session can register for its owner");
        return false;
    }
    std::lock_guard lock(registry.mutex_);
    auto& sessions = registry.sessions_;
    sessions.erase(std::remove_if(sessions.begin(), sessions.end(),
                                  [](const auto& weak) { return weak.expired(); }),
                   sessions.end());
    sessions.push_back(std::move(self));
    return true;
}

void ContractEditorSession::disconnect_owner() {
    owner_gone_.store(true);
    if (port_)
        port_->disconnect();
    if (context_)
        context_->owner_gone();
}

std::unique_ptr<ContractEditorSession>
ContractEditorSession::create(Processor& processor, state::StateStore& store,
                              EditorFactory& factory, HostHooks hooks, IdleSource idle,
                              EditorRole role) {
    if (!factory.supports(role))
        return nullptr;
    std::unique_ptr<ContractEditorSession> session(
        new ContractEditorSession(processor, store, std::move(hooks), idle));
    try {
        session->editor_ = factory.create(processor, *session->context_, role);
    } catch (const std::exception& error) {
        runtime::log_error("editor host: editor factory threw: {}", error.what());
        return nullptr;
    } catch (...) {
        runtime::log_error("editor host: editor factory threw an unknown exception");
        return nullptr;
    }
    if (!session->editor_) {
        runtime::log_error("editor host: the editor factory built no editor");
        return nullptr;
    }
    return session;
}

ContractEditorSession::ContractEditorSession(Processor& processor, state::StateStore& store,
                                             HostHooks hooks, IdleSource idle)
    : idle_source_(idle), store_(store), host_states_every_size_(hooks.host_states_every_size),
      host_sizes_parent_view_(hooks.host_sizes_parent_view),
      port_(std::make_unique<StateStoreParamPort>(store)),
      context_(std::make_unique<Context>(*this, *port_, processor.editor_host_kind(),
                                         std::move(hooks), make_visual_port(processor))),
      snap_timer_(snap_timer_factory() ? snap_timer_factory()()
                                       : std::make_unique<MainThreadSnapTimer>()) {}

ContractEditorSession::~ContractEditorSession() {
    unfill_parent();
    stop_idle();
    cancel_snap_request();
    // Destroyed while attached: the host tore its window down without an
    // orderly detach.
    if (editor_ && attached_)
        editor_->invalidate();
    editor_.reset();
    context_.reset();
    port_.reset();
}

void ContractEditorSession::start_idle() {
    stop_idle();
    if (idle_source_ != IdleSource::self_paced)
        return;
    if (!idle_timer_.start(kIdleIntervalMs, [this] { tick(); }))
        runtime::log_error("editor host: no main-thread timer for the editor's idle tick");
}

void ContractEditorSession::stop_idle() {
    idle_timer_.stop();
}

void ContractEditorSession::use_self_paced_idle() {
    idle_source_ = IdleSource::self_paced;
    if (attached_)
        start_idle();
}

bool ContractEditorSession::attach(const NativeParent& parent) {
    if (!editor_ || attached_ || parent.kind == NativeParentKind::none)
        return false;
    if (parent.handle == nullptr && parent.window_id == 0)
        return false;
    if (port_)
        port_->refuse_edits(false);
    if (!editor_->attach(parent)) {
        runtime::log_error("editor host: the editor did not attach to the host window");
        return false;
    }
    // A new attach starts visible: the surface a previous attach hid is gone,
    // and a host that attaches a hidden editor says so with visibility_changed.
    visible_ = true;
    attached_ = true;
    // Placing the view lays the editor out, and the host may close it there.
    const std::weak_ptr<const bool> alive = alive_;
    fill_parent();
    if (alive.expired() || !editor_)
        return false;
    start_idle();
    return true;
}

// The frame follows the editor's size as it is now, never the size that was
// asked of it: an editor may clamp a request or refuse it.
void ContractEditorSession::place_in_parent() {
    if (!fill_ || !has_host_size_)
        return;
    const auto editor = size();
    if (editor.width == 0 || editor.height == 0)
        return;
    fill_->set_larger_than_host(editor.width > host_width_ + 1 || editor.height > host_height_ + 1);
    fill_->set_host_size(host_width_, host_height_, editor.width, editor.height);
}

// The editor's view can be replaced under the session (a logic reload), so
// this also runs on every tick.
void ContractEditorSession::fill_parent() {
    if (!attached_ || !(host_states_every_size_ || host_sizes_parent_view_))
        return;
    const auto* native = dynamic_cast<const EditorNativeView*>(editor_.get());
    void* const view = native != nullptr ? native->native_view() : nullptr;
    if (view == filled_view_)
        return;
    unfill_parent();
    // A host that states every size has the view filling its own; elsewhere
    // the view sizes as it did and this only keeps its top in place.
    fill_ = platform::fill_superview_on_resize(view, host_states_every_size_);
    if (fill_) {
        filled_view_ = view;
        place_in_parent();
    }
}

void ContractEditorSession::unfill_parent() {
    fill_.reset();
    filled_view_ = nullptr;
}

void ContractEditorSession::detach() {
    unfill_parent();
    if (context_)
        context_->cancel_resize_request();
    stop_idle();
    cancel_snap_request();
    // Closing the window mid-drag must still balance every begin. The host may
    // destroy the plug-in in the callback of such an end.
    const std::weak_ptr<const bool> alive = alive_;
    if (port_)
        port_->release_all();
    if (alive.expired())
        return;
    if (editor_ && attached_)
        editor_->detach();
    if (alive.expired())
        return;
    // The editor may write while it detaches, as a control does whose press is
    // cancelled. Input that was already queued comes later and edits nothing.
    if (port_ && attached_)
        port_->refuse_edits(true);
    visible_ = true;
    attached_ = false;
}

void ContractEditorSession::close_for_owner() {
    // detach() stops the tick, releases every gesture and detaches the editor
    // from the window the host still owns.
    const std::weak_ptr<const bool> alive = alive_;
    detach();
    if (alive.expired())
        return;
    destroy_editor();
}

void ContractEditorSession::invalidate() {
    unfill_parent();
    stop_idle();
    cancel_snap_request();
    // As in detach(): every gesture ends first, while the session is whole.
    const std::weak_ptr<const bool> alive = alive_;
    if (port_)
        port_->release_all();
    if (alive.expired())
        return;
    if (editor_)
        editor_->invalidate();
    if (alive.expired())
        return;
    visible_ = true;
    attached_ = false;
    destroy_editor();
}

void ContractEditorSession::destroy_editor() {
    unfill_parent();
    cancel_snap_request();
    editor_.reset();
    context_.reset();
    // Destroying the port releases every gesture it still holds.
    port_.reset();
}

void ContractEditorSession::tick() {
    // Once the owner is gone, draw nothing until the main thread closes the
    // editor: its ports are cut, and a frame would show nothing true.
    const auto open = [this] { return editor_ && attached_ && !owner_gone_.load(); };
    if (!open())
        return;
    // Placing the view, or a listener below, can end in a host callback that
    // closes this editor, or destroys the plug-in with its store.
    const std::weak_ptr<const bool> alive = alive_;
    fill_parent();
    if (alive.expired() || !open())
        return;
    // Audio-thread writes and state restores reach the port's listeners only
    // when the main thread drains them.
    {
        PULP_TRACE_SCOPE_NAMED("state", "editor_pump_listeners");
        store_.pump_listeners();
        if (alive.expired() || !open())
            return;
        store_.reconcile_restore_listeners();
        if (alive.expired() || !open())
            return;
    }
    // A hidden editor draws nothing: the queue above still drains (the audio
    // thread keeps writing and the queue is bounded), but the editor's own
    // tick is skipped until the host shows it again.
    if (!visible_)
        return;
    const auto before = size();
    editor_->idle();
    // A reload happens inside idle(): place what it left before the next
    // frame, also when it kept the view and only its size changed.
    if (alive.expired() || !open())
        return;
    fill_parent();
    if (alive.expired() || !open())
        return;
    if (const auto after = size(); after.width != before.width || after.height != before.height)
        place_in_parent();
}

EditorSize ContractEditorSession::size() const {
    if (!editor_)
        return {};
    auto size = editor_->size();
    if (size.width == 0 || size.height == 0) {
        const auto hints = editor_->size_hints();
        size.width = hints.preferred_width;
        size.height = hints.preferred_height;
    }
    return size;
}

ViewSize ContractEditorSession::size_hints() const {
    return editor_ ? editor_->size_hints() : ViewSize{};
}

bool ContractEditorSession::set_size(std::uint32_t width, std::uint32_t height) {
    if (!editor_ || width == 0 || height == 0)
        return false;
    EditorSize size = editor_->size();
    size.width = width;
    size.height = height;
    return editor_->set_size(size);
}

bool ContractEditorSession::set_scale(double scale) {
    if (!editor_ || !(scale > 0.0))
        return false;
    // The host's word on scale holds whether or not the editor takes the size.
    if (context_)
        context_->native_surface().set_backing_scale(scale);
    // The editor keeps the scale in its size, so a later set_size() carries it.
    EditorSize size = this->size();
    size.scale = scale;
    return editor_->set_size(size);
}

bool ContractEditorSession::resizable() const {
    return editor_ && detail::editor_resizable(editor_->size_hints());
}

bool ContractEditorSession::constrain(std::uint32_t& width, std::uint32_t& height) const {
    if (!editor_ || width == 0 || height == 0)
        return false;
    const auto hints = editor_->size_hints();
    if (!detail::editor_resizable(hints)) {
        // An accepted editor-origin request is the one size a fixed editor
        // will take next: a host that negotiates inside the request (VST3
        // checkSizeConstraint, CLAP adjust_size) must see it, without
        // consuming the acknowledgment that set_host_size matches.
        if (context_ && context_->pending_resize()) {
            const auto& pending = *context_->pending_resize();
            if (pending.width == width && pending.height == height)
                return true;
        }
        // A fixed-size editor has one size, whatever the host proposes.
        const auto fixed = size();
        if (fixed.width == 0 || fixed.height == 0)
            return false;
        width = fixed.width;
        height = fixed.height;
        return true;
    }
    EditorSize proposed = editor_->size();
    proposed.width = width;
    proposed.height = height;
    const auto adjusted = editor_->adjust_size(proposed);
    // The editor's own say first; the declared hints (aspect, min, max) still
    // hold for an editor that does not override adjust_size().
    std::uint32_t w = adjusted.width;
    std::uint32_t h = adjusted.height;
    if (!detail::constrain_to_hints(hints, w, h))
        return false;
    width = w;
    height = h;
    return true;
}

bool ContractEditorSession::has_pending_resize(std::uint32_t width, std::uint32_t height) const {
    return context_ && context_->has_pending_resize(width, height);
}

bool ContractEditorSession::set_host_size(std::uint32_t& width, std::uint32_t& height,
                                          bool& snapped) {
    snapped = false;
    if (!editor_ || width == 0 || height == 0)
        return false;
    // The host may close the editor, or destroy this session, while the editor
    // takes a size.
    const std::weak_ptr<const bool> alive = alive_;
    // The parent rectangle is the host's, whatever the editor makes of it.
    has_host_size_ = true;
    host_width_ = width;
    host_height_ = height;
    // User resizing and acknowledgment of an editor's request are distinct.
    // In particular, fixed user sizing still permits editor-driven layout changes.
    if (context_->acknowledge_resize(width, height)) {
        cancel_snap_request();
        if (fill_)
            fill_->set_larger_than_host(false);
        const bool accepted = set_size(width, height);
        if (alive.expired() || !editor_)
            return false;
        place_in_parent();
        if (alive.expired() || !editor_ || !accepted)
            return false;
        // The editor may have clamped its own request: report what it is, and
        // ask the host to take its window back to that.
        if (const auto applied = size(); applied.width != 0 && applied.height != 0) {
            const auto off = [](std::uint32_t a, std::uint32_t b) {
                return (a > b ? a - b : b - a) > 1;
            };
            snapped = off(applied.width, width) || off(applied.height, height);
            width = applied.width;
            height = applied.height;
            if (snapped)
                schedule_snap_request(width, height);
        }
        return true;
    }
    // One pixel is rounding, not a different size: it is never snapped.
    auto differs = [](std::uint32_t a, std::uint32_t b) { return (a > b ? a - b : b - a) > 1; };
    if (!resizable()) {
        // A fixed-size editor has one size, whatever the host sends: it takes
        // nothing, and the host is asked for the size it has.
        const auto fixed = size();
        if (fixed.width == 0 || fixed.height == 0)
            return false;
        snapped = differs(fixed.width, width) || differs(fixed.height, height);
        width = fixed.width;
        height = fixed.height;
        if (snapped)
            schedule_snap_request(width, height);
        else
            cancel_snap_request();
        place_in_parent();
        return !alive.expired() && editor_ != nullptr;
    }
    // The editor always gets the constrained size, even a pixel outside its
    // limits; the tolerance only decides whether the host is asked for it back.
    std::uint32_t w = width;
    std::uint32_t h = height;
    if (!constrain(w, h)) {
        w = width;
        h = height;
    }
    // Before the size is applied, so the view lands in the right place.
    if (fill_)
        fill_->set_larger_than_host(w > width + 1 || h > height + 1);
    const bool accepted = set_size(w, h);
    if (alive.expired() || !editor_)
        return false;
    place_in_parent();
    if (alive.expired() || !editor_ || !accepted)
        return false;
    if (const auto applied = size(); applied.width != 0 && applied.height != 0) {
        w = applied.width;
        h = applied.height;
    }
    snapped = differs(w, width) || differs(h, height);
    width = w;
    height = h;
    if (snapped)
        schedule_snap_request(w, h);
    else
        cancel_snap_request();
    return true;
}

void ContractEditorSession::schedule_snap_request(std::uint32_t width, std::uint32_t height) {
    snap_width_ = width;
    snap_height_ = height;
    // Restarting the timer on every snapped size is the debounce: the request
    // goes out only after the host has been quiet for kSnapSettleMs.
    snap_timer_->start(kSnapSettleMs, [this] {
        snap_timer_->stop();
        if (!context_ || !editor_ || !attached_ || owner_gone_.load())
            return;
        EditorSize size = editor_->size();
        size.width = snap_width_;
        size.height = snap_height_;
        context_->request_correction(size);
    });
}

void ContractEditorSession::cancel_snap_request() {
    if (snap_timer_)
        snap_timer_->stop();
}

KeyDisposition ContractEditorSession::offer_key(const EditorKeyEvent& event) {
    if (!editor_ || !attached_)
        return KeyDisposition::forward;
    return editor_->offer_key(event);
}

void ContractEditorSession::focus_changed(bool focused) {
    if (editor_)
        editor_->focus_changed(focused);
}

void ContractEditorSession::visibility_changed(bool visible) {
    if (context_)
        context_->native_surface().set_visibility(visible ? NativeSurfaceVisibility::visible
                                                          : NativeSurfaceVisibility::hidden);
    const bool changed = visible_ != visible;
    // Hide first, so the editor stops drawing before its idle stops; show
    // last, so the tick that follows finds the editor ready.
    if (!visible)
        visible_ = false;
    const std::weak_ptr<const bool> alive = alive_;
    if (editor_)
        editor_->visibility_changed(visible);
    if (alive.expired())
        return;
    if (visible)
        visible_ = true;
    // Showing ticks at once: whatever changed while hidden (parameters, size,
    // scale) reaches the editor before the first visible frame.
    if (changed && visible && attached_)
        tick();
}

NativeSurfaceHostState* ContractEditorSession::native_surface_host() {
    return context_ ? &context_->native_surface() : nullptr;
}

} // namespace pulp::format
