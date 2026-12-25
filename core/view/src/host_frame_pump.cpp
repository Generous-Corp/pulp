#include <pulp/view/host_frame_pump.hpp>

#include <pulp/view/view.hpp>

#include <memory>

namespace pulp::view {

namespace {

// Whether a callback closed the editor that this frame runs on. Closing takes
// the root off its clock, or destroys the clock with the host.
class ClosedInFrame {
  public:
    ClosedInFrame(const View* root, const FrameClock& clock)
        : root_(root), clock_(root ? root->frame_clock() : nullptr),
          alive_(clock.liveness_token()) {}
    bool operator()() const {
        return alive_.expired() || (root_ && root_->frame_clock() != clock_);
    }

  private:
    const View* root_;
    const FrameClock* clock_;
    std::weak_ptr<const void> alive_;
};

// False when `closed` said, after one view's step, that the editor is gone.
template <typename Closed> bool advance_tree(View* view, float dt, const Closed& closed) {
    if (!view)
        return true;
    // Per-widget non-CSS animation state (virtual; base is a no-op).
    view->advance_animations(dt);
    if (closed())
        return false;
    // CSS animations (animation-play-state: paused is handled inside).
    view->tick_animations(dt);
    if (closed())
        return false;
    for (std::size_t i = 0; i < view->child_count(); ++i)
        if (!advance_tree(view->child_at(i), dt, closed))
            return false;
    return true;
}

} // namespace

float HostFramePump::measure(double now_seconds) {
    // A vsync the host declined to dispatch (see should_dispatch_host_frame) is a
    // vsync we never measured, so `last_` is stale by however long the tree was
    // idle. That gap is idle time, not animation time — at ANY scale, not just
    // beyond the wake threshold. Consume the flag and resume.
    const bool skipped = skipped_.exchange(false, std::memory_order_acq_rel);
    if (!have_last_ || skipped) {
        // First frame, the first frame after suspend(), or the first frame after
        // the host idled: there is no usable previous presentation timestamp.
        // Re-base and hand out one nominal frame.
        have_last_ = true;
        last_ = now_seconds;
        ++resumes_;
        return nominal_dt_;
    }

    const double raw = now_seconds - last_;
    last_ = now_seconds;

    // Duplicate / coalesced callback, or a source that went backwards. Advancing
    // by a negative dt would rewind the shader clock; advancing by a fabricated
    // positive one would invent time. Neither: this frame took no time.
    if (!(raw > 0.0)) return 0.0f;

    if (raw > static_cast<double>(wake_threshold_)) {
        // Too big to be a slow frame — the host stopped pumping (idle at 0 fps,
        // occluded, suspended). Treat as a resume: one nominal frame, re-based.
        ++resumes_;
        return nominal_dt_;
    }

    // Slow or dropped frames pass through RAW so integrators track wall time.
    return static_cast<float>(raw);
}

void HostFramePump::suspend() {
    have_last_ = false;
}

bool should_dispatch_host_frame(HostFramePump& pump, bool needs_repaint,
                                bool continuous, bool has_idle_callback) {
    if (needs_repaint || continuous || has_idle_callback) return true;
    pump.note_frame_skipped();
    return false;
}

void HostFramePump::set_nominal_dt(float dt) {
    if (dt > 0.0f) nominal_dt_ = dt;
}

void HostFramePump::set_wake_threshold(float seconds) {
    if (seconds > 0.0f) wake_threshold_ = seconds;
}

void HostFramePump::reset() {
    last_ = 0;
    have_last_ = false;
    nominal_dt_ = kDefaultNominalDt;
    wake_threshold_ = kDefaultWakeThreshold;
    resumes_ = 0;
    skipped_.store(false, std::memory_order_release);
}

HostFrameTick begin_host_frame(View* root, FrameClock& clock, HostFramePump& pump,
                               double now_seconds, bool needs_repaint) {
    HostFrameTick tick;
    const std::uint64_t resumes_before = pump.resumes();
    tick.dt = pump.measure(now_seconds);
    tick.resumed = pump.resumes() != resumes_before;

    // Activity probes run every host tick, BEFORE the repaint decision, and never
    // imply a repaint themselves — a probe that flips a liveness flag right now
    // is reflected in this tick's decision.
    const ClosedInFrame closed(root, clock);
    clock.pump_activity(tick.dt);
    if (closed()) {
        tick.closed = true;
        return tick;
    }

    // Two answers, because they drive two different things. `animating` (the
    // tree paints new pixels every frame on its own) decides whether the frame
    // composites without a repaint request; `continuous` (that, or a live render
    // subscriber) only keeps the clock ticking. A source-bound meter is a
    // subscriber for as long as it is bound, so folding the two together made
    // every editor with a meter composite the whole surface at the display rate
    // through silence.
    tick.animating = needs_continuous_frames(root);
    tick.continuous = tick.animating || clock.has_active_subscribers();
    tick.should_render = needs_repaint || tick.continuous;
    return tick;
}

bool advance_host_frame(View* root, FrameClock& clock, float dt) {
    const ClosedInFrame closed(root, clock);
    clock.tick(dt);
    if (closed())
        return false;
    if (!root)
        return true;
    root->advance_gesture_recognizers();
    if (closed())
        return false;
    return advance_tree(root, dt, closed);
}

void advance_widget_animations(View* view, float dt) {
    static_cast<void>(advance_tree(view, dt, [] { return false; }));
}

} // namespace pulp::view
