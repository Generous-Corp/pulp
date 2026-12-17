#pragma once

#include <pulp/host/signal_graph_runtime.hpp>

#include <atomic>
#include <thread>

namespace pulp::host::detail {

struct SignalGraphWorkerPoolTestAccess {
    static void configure(SignalGraph& graph, bool force_inline = false) noexcept {
        graph.worker_pool_.keep_workers_hot_for_test();
        if (force_inline) {
            graph.worker_pool_.set_fallback_join_hook_for_test([](void*) noexcept { return false; },
                                                               nullptr);
            graph.set_audio_workgroup(nullptr);
        } else {
            // The render-context null policy does not depend on scheduling privileges.
            graph.set_audio_workgroup_from_render_context(nullptr);
        }
    }
};

} // namespace pulp::host::detail

namespace pulp::test::mixer {

class WorkerExecution {
  public:
    void record() noexcept {
        if (std::this_thread::get_id() != caller_)
            observed_.store(true, std::memory_order_relaxed);
    }

    bool take() noexcept {
        // The graph's fork/join barrier orders the callbacks before this read.
        return observed_.exchange(false, std::memory_order_relaxed);
    }

  private:
    const std::thread::id caller_ = std::this_thread::get_id();
    std::atomic<bool> observed_{false};
};

} // namespace pulp::test::mixer
