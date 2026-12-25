#pragma once

// A thread that shows one blocking native dialog for an asynchronous call.

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

namespace pulp::platform::detail {

using DialogCancelFlag = std::atomic<bool>;

/// Runs `show` on its own thread, so the host's UI thread keeps running while
/// the dialog is up. Destroying the worker closes the dialog and waits for the
/// thread: a plug-in's binary may be unloaded once its editor is gone, and no
/// thread may still run code from it then. `show` must watch the flag.
class DialogWorker {
  public:
    explicit DialogWorker(std::function<void(const DialogCancelFlag&)> show)
        : thread_([this, show = std::move(show)] { show(cancelled_); }) {}

    ~DialogWorker() {
        cancel();
        // The scope that opened the dialog owns this object and is destroyed on
        // the main thread, so this is a safety net: a thread cannot join itself.
        if (thread_.get_id() == std::this_thread::get_id()) {
            thread_.detach();
            return;
        }
        thread_.join();
    }

    DialogWorker(const DialogWorker&) = delete;
    DialogWorker& operator=(const DialogWorker&) = delete;

    void cancel() {
        // Nothing else is published with the flag, so the order is relaxed.
        cancelled_.store(true, std::memory_order_relaxed);
    }

    /// The closer a presenter returns: it owns the worker.
    static std::function<void()> closer(std::function<void(const DialogCancelFlag&)> show) {
        auto worker = std::make_shared<DialogWorker>(std::move(show));
        return [worker] { worker->cancel(); };
    }

  private:
    DialogCancelFlag cancelled_{false}; // before thread_, which reads it
    std::thread thread_;
};

} // namespace pulp::platform::detail
