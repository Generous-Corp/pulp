#pragma once

// A repeating main-thread timer that stops for good.
//
// An editor's idle tick runs code from the plug-in binary on the host's main
// thread. A chain of one-shot posts (MainThreadDispatcher::call_async_after)
// cannot be withdrawn: after the editor closes, one already-queued post still
// runs plug-in code up to an interval later, and a host that unloads the
// bundle right after closing would run unmapped code. This timer is a
// cancellable source instead. On Apple platforms it is a
// platform::MainThreadTimer: a CFRunLoopTimer in the common run-loop modes, so
// it keeps ticking during menu tracking, live resize and modal panels, even
// when that nested loop runs inside a main-queue block. stop() invalidates it,
// after which the run loop calls it no more, and it never interrupts a tick in
// progress because both run on the main thread. Elsewhere it falls back to
// the post chain, which stops ticking at stop() but may still run one guarded
// post.
//
// start() and stop() run on the main thread. stop() from another thread waits
// for the main thread to cancel the source.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

namespace pulp::format::detail {

class MainThreadTimer {
  public:
    MainThreadTimer();
    ~MainThreadTimer();
    MainThreadTimer(const MainThreadTimer&) = delete;
    MainThreadTimer& operator=(const MainThreadTimer&) = delete;

    /// Call `tick` on the main thread every `interval_ms` until stop(). Stops a
    /// running timer first. False when this platform cannot schedule it.
    bool start(int interval_ms, std::function<void()> tick);
    /// Stop ticking. After it returns, `tick` is not called again.
    void stop();
    bool running() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Whether the calling thread is the main thread: the process main thread on
/// Apple platforms, MainThreadDispatcher's answer elsewhere.
bool is_main_thread();

/// Run `fn` on the main thread later and return at once, without waiting for
/// it: a common-mode run-loop source (platform::MainThreadScope) on Apple
/// platforms, so it also runs inside menu tracking and modal panels, and
/// MainThreadDispatcher elsewhere. On
/// success `fn` is taken (left empty), so the posted task owns what it
/// captured and the caller keeps no reference to it. False when nothing can
/// run it (no main-thread backend); `fn` is then left as it was.
bool post_to_main_thread(std::function<void()>& fn);

/// Notices `Processor::flag_state_dirty()` for an adapter, editor open or not.
///
/// The flag is polled on the main thread, so raising it stays one atomic store
/// from any thread and several raises before a poll become one. A poll that
/// finds it raised runs `tick`, which tells the host and clears it with take().
/// After stop() returns, `tick` is not running (unless stop() was called from
/// inside it), will not run again, and the Processor is not touched.
///
/// The poll uses the dispatcher's post chain, not MainThreadTimer: an AU may be
/// destroyed off the main thread, where stopping a timer would wait on it.
///
/// stop() cannot withdraw the delayed block already posted, so its code must
/// outlive the last instance. On Apple it does: dyld never unloads a binary with
/// thread-local variables, which every Pulp plug-in has (test_clap_unload.cpp).
class StateDirtyWatch {
    struct State {
        std::recursive_mutex live; ///< held while `tick` runs
        bool active = false;
        std::function<void()> tick;
        std::mutex dirty; ///< never held across a host call
        std::function<bool()> pending;
        std::function<bool()> consume;
        std::function<void()> raise;
        int restoring = 0;
        std::uint64_t backend = 0;
    };

  public:
    static constexpr int kPollIntervalMs = 100;

    StateDirtyWatch() : state_(std::make_shared<State>()) {}
    ~StateDirtyWatch() {
        stop();
    }
    StateDirtyWatch(const StateDirtyWatch&) = delete;
    StateDirtyWatch& operator=(const StateDirtyWatch&) = delete;

    /// Watch `processor`. A flag already raised while it was being built is
    /// discarded: a new instance has nothing the host has not seen.
    template <typename P> void start(P& processor, std::function<void()> tick) {
        stop();
        state_ = std::make_shared<State>();
        processor.consume_state_dirty_flag();
        state_->pending = [&processor] { return processor.state_dirty_pending(); };
        state_->consume = [&processor] { return processor.consume_state_dirty_flag(); };
        state_->raise = [&processor] { processor.flag_state_dirty(); };
        state_->tick = std::move(tick);
        state_->active = true;
        begin_polls();
    }

    void stop() {
        {
            std::lock_guard<std::recursive_mutex> live(state_->live);
            state_->active = false;
            std::lock_guard<std::mutex> dirty(state_->dirty);
            state_->pending = nullptr;
            state_->consume = nullptr;
            state_->raise = nullptr;
        }
        end_polls();
    }

    /// One check now, on the main thread.
    void poll() {
        poll(*state_);
    }

    /// Clear the flag and report whether the host should hear of it. False
    /// while a restore is running.
    bool take() {
        std::lock_guard<std::mutex> lock(state_->dirty);
        return state_->restoring == 0 && state_->consume && state_->consume();
    }

    /// Held while the host loads state: what a Processor flags while taking it
    /// is not an edit, and reporting it would mark every opened project changed.
    class RestoreScope {
      public:
        explicit RestoreScope(StateDirtyWatch& watch) : state_(watch.state_) {
            std::lock_guard<std::mutex> lock(state_->dirty);
            ++state_->restoring;
            was_pending_ = state_->pending && state_->pending();
        }
        ~RestoreScope() {
            std::lock_guard<std::mutex> lock(state_->dirty);
            if (state_->consume) {
                state_->consume();
                if (failed_ && was_pending_)
                    state_->raise();
            }
            --state_->restoring;
        }
        RestoreScope(const RestoreScope&) = delete;
        RestoreScope& operator=(const RestoreScope&) = delete;

        /// The load was refused, so an edit not yet reported still stands.
        void failed() {
            failed_ = true;
        }

      private:
        std::shared_ptr<State> state_;
        bool was_pending_ = false;
        bool failed_ = false;
    };

  private:
    /// Returns false once stopped.
    static bool poll(State& state) {
        std::lock_guard<std::recursive_mutex> live(state.live);
        if (!state.active)
            return false;
        {
            std::lock_guard<std::mutex> dirty(state.dirty);
            if (state.restoring != 0 || !state.pending || !state.pending())
                return true;
        }
        if (state.tick)
            state.tick(); // may call stop(); the State keeps `tick` alive
        return state.active;
    }

#if defined(__wasm__)
    // No main-thread backend: the adapter's own host callbacks do the work.
    void begin_polls() {}
    void end_polls() {}
#else
    void begin_polls();
    void end_polls();
    static void schedule(const std::shared_ptr<State>& state);
#endif

    std::shared_ptr<State> state_;
};

} // namespace pulp::format::detail
