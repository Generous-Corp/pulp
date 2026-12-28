#pragma once

#include "shared_io_trace.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace pulp::gpu_audio::detail {

enum class SharedIoRecoveryReason : std::uint8_t {
    None,
    SequenceGap,
    InputSaturated,
    ProviderFailure,
    ProviderLost,
    OfflineFence,
    InvalidCallback,
    ProviderUnresponsive
};

// Fixed audio records between one callback producer/consumer and one serialized
// worker. The worker owns epoch changes, ingress consumption, and egress
// publication. Neither epoch changes nor output drops reclaim a consumer lease.
// Sample spans are planar [channel][frame], with exactly the prepared channel
// count times block size values.
class SharedIoStampedBridge {
  public:
    static constexpr std::uint64_t kSequenceLimit = std::uint64_t{1} << 63;
    static constexpr std::uint32_t kLeadBlocks = 2;
    struct Stamp {
        std::uint64_t epoch = 0;
        std::uint64_t sequence = 0;
        friend bool operator==(const Stamp&, const Stamp&) = default;
    };
    struct Config {
        std::uint32_t capacity = 0;
        std::uint32_t channels = 0;
        std::uint32_t block_size = 0;
        // Must be at least one and strictly less than capacity. The extra
        // capacity slot keeps the callback producer from colliding with the
        // lead window while a result is in flight.
        std::uint32_t lead_blocks = kLeadBlocks;
        bool capture_callback_timing = false;
    };
    enum class Admission : std::uint8_t { Accepted, Full, CpuOnly, Invalid, SequenceExhausted };
    struct Callback {
        Stamp stamp;
        Admission admission = Admission::Invalid;
        bool valid() const noexcept {
            return admission == Admission::Accepted || admission == Admission::Full ||
                   admission == Admission::CpuOnly;
        }
    };
    enum class Delivery : std::uint8_t { Ready, Priming, Missing, EpochChanged, Invalid };
    enum class Publication : std::uint8_t { Published, DroppedFull, Invalid, CounterExhausted };

    class Lease {
      public:
        // Earliest time a callback needs this input's result; zero if not stated.
        std::uint64_t deadline_ns() const noexcept {
            return deadline_ns_;
        }
        std::uint64_t callback_ingress_ns() const noexcept {
            return callback_ingress_ns_;
        }
        Stamp stamp() const noexcept {
            return stamp_;
        }
        std::span<const float> samples() const noexcept {
            return samples_;
        }

      private:
        friend class SharedIoStampedBridge;
        const void* queue_ = nullptr;
        std::uint64_t cursor_ = 0;
        Stamp stamp_;
        std::uint64_t callback_ingress_ns_ = 0;
        std::uint64_t deadline_ns_ = 0;
        std::span<const float> samples_;
    };
    struct Claim {
        Delivery delivery = Delivery::Invalid;
        std::optional<Lease> lease;
        std::uint32_t stale_drained = 0;
    };

    // Host/quiescent only, one-shot. Destruction also requires both callers to
    // have stopped and returned all leases. Epoch zero means CPU-only.
    bool prepare(Config, std::uint64_t first_epoch, std::uint64_t first_sequence = 0);

    // Host/quiescent only; recorder lifetime covers both producers and the drain.
    void set_trace(SharedIoTraceRecorder* trace, SharedIoTelemetry* telemetry = nullptr) noexcept {
        trace_ = trace;
        trace_telemetry_ = telemetry;
    }

    // Callback only. Valid blocks advance absolute sequence even on a full
    // ingress or while GPU delivery is disabled. Finish each callback's output
    // before beginning another callback; fallback priming belongs to the owner.
    Callback begin_callback(std::span<const float> samples) noexcept {
        return begin_callback(samples, next_sequence_, 0);
    }
    Callback begin_callback(std::span<const float> samples, std::uint64_t sequence,
                            std::uint64_t callback_start_ns = 0,
                            std::uint64_t deadline_ns = 0) noexcept;
    void
    request_recovery(SharedIoRecoveryReason reason,
                     std::uint64_t sequence = std::numeric_limits<std::uint64_t>::max()) noexcept;
    SharedIoRecoveryReason recovery_reason() const noexcept {
        return recovery_reason_.load(std::memory_order_acquire);
    }
    std::uint64_t recovery_sequence() const noexcept {
        return recovery_sequence_.load(std::memory_order_acquire);
    }
    bool complete_callback_delivery(const Callback&, SharedIoDeliveryDisposition,
                                    std::uint64_t callback_end_ns = 0,
                                    std::uint64_t result_visible_ns = 0) noexcept;
    // Callback only: how many results the worker has published so far.
    std::uint64_t outputs_published() const noexcept {
        return egress_.write.load(std::memory_order_acquire);
    }
    // Callback only, before begin_callback(): whether the result that the next
    // block needs is among the first `published` ones. True while none is due.
    // Blocks of one host callback use one outputs_published() value, so a result
    // that arrives while the host callback runs does not count for any of them.
    bool output_visible(std::uint64_t published) const noexcept;
    Claim claim_output(const Callback&) noexcept;
    Delivery finish_output(const Lease&, std::span<float> output) noexcept;
    Delivery consume_output(const Callback&, std::span<float> output, bool* finalized = nullptr,
                            bool defer_delivery = false) noexcept;

    // Worker only. Input and output samples stay immutable until the consumer
    // returns its lease. Output publication may skip sequences but never reorder
    // them; a future front record therefore cannot fill an earlier hole.
    // An admission reserved before a recovery request may finish. Closing the
    // gate prevents every later reservation without waiting on the callback.
    bool begin_worker_admission() noexcept;
    void end_worker_admission() noexcept;
    std::optional<Lease> acquire_input() noexcept;
    bool release_input(const Lease&) noexcept;
    Publication publish_output(Stamp, std::span<const float> samples) noexcept;
    std::optional<Stamp> finalized_through() const noexcept {
        return finalized_;
    }

    // Host/quiescent only, after stopping old submissions and callback invocation. Physical provider drain and
    // history reprime remain the owner's obligation before activate_epoch().
    // The first ingress record with the new epoch acknowledges the transition.
    void suspend_delivery() noexcept;
    bool activate_epoch(std::uint64_t epoch) noexcept;
    // Worker only, while delivery is suspended and no admission is reserved:
    // open `epoch` without stopping the callback. The worker clears the
    // latched recovery cause and its own publication state now; the callback
    // adopts the epoch at its next begin_callback and stamps that block with
    // it, so the stream stays contiguous. Records still queued from the old
    // epoch are the owner's to discard on admission; the callback drains old
    // egress records on its own. A recovery request between this call and the
    // adoption wins: the callback does not reopen delivery over it. Priming is
    // not repeated, so due blocks without output are ordinary misses.
    bool request_epoch(std::uint64_t epoch) noexcept;
    // Worker only: withdraw a request the callback has not adopted yet.
    // False if the callback has already claimed it.
    bool cancel_requested_epoch() noexcept {
        auto pending = pending_epoch_.load(std::memory_order_acquire);
        if (pending == 0)
            return true;
        if (cancel_epoch_hook_ != nullptr)
            cancel_epoch_hook_(cancel_epoch_hook_context_);
        if (pending_epoch_.compare_exchange_strong(pending, 0, std::memory_order_acq_rel))
            return true;
        // The callback claimed it first. If it refused the adoption, delivery
        // is still closed and nothing is pending: the caller may proceed.
        return pending_epoch_.load(std::memory_order_acquire) == 0 && delivery_epoch() == 0;
    }
    // Test seam: runs inside cancel_requested_epoch between its load and its
    // withdrawal, to let a callback claim the request first.
    void set_cancel_epoch_hook_for_testing(void (*hook)(void*), void* context) noexcept {
        cancel_epoch_hook_ = hook;
        cancel_epoch_hook_context_ = context;
    }
    bool epoch_requested() const noexcept {
        return pending_epoch_.load(std::memory_order_acquire) != 0;
    }
    // Test seam: runs inside request_epoch between its suspension snapshot and
    // its clearing of the latched cause, to place a racing recovery there.
    void set_request_epoch_hook_for_testing(void (*hook)(void*), void* context) noexcept {
        request_epoch_hook_ = hook;
        request_epoch_hook_context_ = context;
    }
    std::uint64_t delivery_epoch() const noexcept {
        return delivery_epoch_.load(std::memory_order_acquire);
    }
    // First sequence of the current epoch; written only while the callback is
    // quiescent, so the serialized worker may read it.
    std::uint64_t epoch_first_sequence() const noexcept {
        return epoch_first_sequence_;
    }
    // Callback-owned absolute stream position. The serialized worker uses this
    // at an epoch boundary so its collector starts at the exact record the
    // callback will stamp next; epochs never restart a sequence at zero.
    std::uint64_t next_sequence() const noexcept {
        return next_sequence_;
    }
    std::size_t samples_per_block() const noexcept {
        return sample_count_;
    }
    std::uint32_t lead_blocks() const noexcept {
        return lead_blocks_;
    }

  private:
    static constexpr std::uint64_t kNoLease = std::numeric_limits<std::uint64_t>::max();
    struct Queue {
        std::vector<Stamp> stamps;
        std::vector<std::uint64_t> callback_ingress_ns;
        std::vector<std::uint64_t> deadline_ns;
        std::vector<float> samples;
        alignas(64) std::atomic<std::uint64_t> read{0};
        alignas(64) std::atomic<std::uint64_t> write{0};
        std::uint64_t claimed = kNoLease; // consumer only
    };
    Publication publish(Queue&, Stamp, std::span<const float>, std::uint64_t ingress_ns = 0,
                        std::uint64_t deadline_ns = 0) noexcept;
    std::optional<Lease> acquire(Queue&) noexcept;
    bool release(Queue&, const Lease&) noexcept;
    bool current_callback(const Callback&) const noexcept;
    void adopt_requested_epoch() noexcept; // callback only

    void trace_delivery(Delivery) noexcept;
    Queue ingress_, egress_;
    SharedIoTraceRecorder* trace_ = nullptr;
    SharedIoTelemetry* trace_telemetry_ = nullptr;
    bool capture_callback_timing_ = false;
    std::uint64_t epoch_first_sequence_ = 0; // changes only while callback is quiescent
    bool defer_delivery_ = false;
    bool delivery_pending_ = false;
    Delivery observed_delivery_ = Delivery::Invalid;
    std::atomic<unsigned> admission_gate_{0}; // open bit 1, worker reservation bit 2
    std::atomic<SharedIoRecoveryReason> recovery_reason_{SharedIoRecoveryReason::None};
    std::atomic<std::uint64_t> recovery_sequence_{std::numeric_limits<std::uint64_t>::max()};
    bool trace_output_eligible_ = false; // callback only
    std::atomic<std::uint64_t> delivery_epoch_{0};
    // Live epoch handoff: the worker publishes the requested epoch with the
    // suspension count it observed; the callback adopts it only while no
    // later suspension has happened.
    std::atomic<std::uint64_t> pending_epoch_{0};
    std::atomic<std::uint64_t> pending_suspensions_{0};
    std::atomic<std::uint64_t> suspensions_{0};
    // The latest recovery request, latched or not. A refused adoption puts it
    // back if the request cleared the cause it was racing.
    std::atomic<SharedIoRecoveryReason> last_requested_reason_{SharedIoRecoveryReason::None};
    std::atomic<std::uint64_t> last_requested_sequence_{std::numeric_limits<std::uint64_t>::max()};
    void (*request_epoch_hook_)(void*) = nullptr;
    void* request_epoch_hook_context_ = nullptr;
    void (*cancel_epoch_hook_)(void*) = nullptr;
    void* cancel_epoch_hook_context_ = nullptr;
    void relatch_refused_recovery() noexcept; // callback only
    std::uint64_t last_epoch_ = 0;    // worker only
    std::optional<Stamp> finalized_;  // worker/offline pump only
    std::uint64_t next_sequence_ = 0; // callback only
    Stamp current_;
    std::uint64_t callback_start_ns_ = 0;
    bool callback_open_ = false;
    std::size_t sample_count_ = 0;
    std::uint32_t capacity_ = 0;
    std::uint32_t lead_blocks_ = kLeadBlocks;
    bool prepared_ = false;
};

static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<unsigned>::is_always_lock_free);
static_assert(std::atomic<SharedIoRecoveryReason>::is_always_lock_free);

} // namespace pulp::gpu_audio::detail
