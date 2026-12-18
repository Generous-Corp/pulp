#pragma once

#include <pulp/format/graph_runtime_worker_pool.hpp>

#include <atomic>

namespace pulp::test::mixer {

struct WorkerAdmissions {
    using Pool = format::GraphRuntimeWorkerPool;

    std::atomic<unsigned> mask{0};

    static void record(const Pool::SchedulingReceipt& receipt, void* context) noexcept {
        if (receipt.phase == Pool::SchedulingReceiptPhase::WorkerAdmission) {
            // The dispatch barrier orders these writes before the test reads the mask.
            static_cast<WorkerAdmissions*>(context)->mask.fetch_or(1u << receipt.worker_index,
                                                                   std::memory_order_relaxed);
        }
    }
};

} // namespace pulp::test::mixer
