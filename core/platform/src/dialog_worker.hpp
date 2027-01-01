#pragma once

// A thread that shows one blocking native dialog for an asynchronous call.

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <combaseapi.h>
#endif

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
#if defined(_WIN32)
        wait_answering_calls(thread_.native_handle());
#endif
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
#if defined(_WIN32)
    // The dialog re-enables and activates its owner as it closes, which sends
    // messages to the thread waiting here, and a shell extension it loaded may
    // call a COM object that lives on this thread. Answer both, or neither
    // thread moves again.
    static void wait_answering_calls(HANDLE thread) {
        APTTYPE type{};
        APTTYPEQUALIFIER qualifier{};
        const bool apartment = SUCCEEDED(CoGetApartmentType(&type, &qualifier)) &&
                               (type == APTTYPE_STA || type == APTTYPE_MAINSTA);
        // COM calls to an apartment are posted messages that only COM's own wait
        // serves; it answers sent messages too. The host's other posted messages
        // stay queued, so it cannot re-enter an editor that is being destroyed.
        DWORD index = 0;
        if (apartment && SUCCEEDED(CoWaitForMultipleHandles(COWAIT_DISPATCH_CALLS, INFINITE, 1,
                                                            &thread, &index)))
            return;
        while (MsgWaitForMultipleObjects(1, &thread, FALSE, INFINITE, QS_SENDMESSAGE) ==
               WAIT_OBJECT_0 + 1) {
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
    }
#endif

    DialogCancelFlag cancelled_{false}; // before thread_, which reads it
    std::thread thread_;
};

} // namespace pulp::platform::detail
