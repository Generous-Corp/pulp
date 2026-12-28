#pragma once

#include "shared_io_completion_notifier.hpp"
#include "shared_io_provider_identity.hpp"
#include "shared_io_slot_ledger.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace pulp::gpu_audio::detail {

// These are provider-certified GPU retirement results, not delivery deadlines,
// Queue::OnSubmittedWorkDone statuses, or device-loss notifications by
// themselves. In particular, an early validation callback cannot free backing
// pages. Failed is emitted only after the provider's explicit drain/disposal
// boundary proves the submitted generation can no longer touch its resources.
enum class SharedIoTerminalStatus : std::uint8_t { RetiredSuccess, RetiredFailed };

// Slot allocation is serialized by each provider, but providers can exist
// concurrently. A process-wide counter prevents an opaque pointer reused by a
// replacement or foreign provider from authenticating stale records.
inline std::uint64_t next_shared_io_allocation_identity() noexcept {
    static std::atomic<std::uint64_t> next{1};
    auto current = next.load(std::memory_order_relaxed);
    for (;;) {
        if (current == 0 || current == std::numeric_limits<std::uint64_t>::max())
            return 0;
        if (next.compare_exchange_weak(current, current + 1, std::memory_order_relaxed,
                                       std::memory_order_relaxed))
            return current;
    }
}

// Independently owned terminal-completion inbox. Each physical slot contributes
// exactly one token-qualified credit. The dispatcher reserves it before submit;
// expiry does not return it. A provider callback turns that same credit Ready,
// and a stale or duplicate callback cannot consume another slot's reservation.
// Keeping this object alive is necessary but not sufficient to free resources:
// only the arena's terminal drain plus ledger quiescence permits destruction.
class SharedIoTerminalInbox {
  public:
    using SlotToken = SharedIoSlotLedger::SlotToken;

    struct Record {
        SlotToken token;
        SharedIoTerminalStatus status = SharedIoTerminalStatus::RetiredFailed;
    };

    enum class PushResult : std::uint8_t { Accepted, Rejected, Busy };

    struct CompletionClaim {
        std::uint32_t slot = 0;
        std::uint64_t completing_control = 0;
    };

    struct ClaimAttempt {
        PushResult result = PushResult::Busy;
        std::optional<CompletionClaim> claim;
    };

    struct CancellationClaim {
        std::uint32_t slot = 0;
        std::uint64_t cancelling_control = 0;
    };

    bool prepare(std::uint32_t capacity);
    bool reserve(const SlotToken& token) noexcept;
    bool cancel(const SlotToken& token) noexcept;
    std::optional<CancellationClaim> try_claim_cancellation(const SlotToken& token) noexcept;
    bool finish_cancellation(CancellationClaim claim) noexcept;
    ClaimAttempt try_claim(std::uint32_t slot) noexcept;
    PushResult finish_claim(CompletionClaim claim, const SlotToken& token,
                            SharedIoTerminalStatus status) noexcept;
    PushResult push(const SlotToken& token, SharedIoTerminalStatus status) noexcept;
    bool try_pop(Record& record) noexcept;
    bool quiescent() const noexcept;
    std::uint64_t rejected_callbacks() const noexcept {
        return rejected_callbacks_.load(std::memory_order_relaxed);
    }

  private:
    enum class CellState : std::uint8_t {
        Free,
        WritingReservation,
        Reserved,
        Completing,
        Publishing,
        Ready,
        Consuming,
        Cancelling,
    };
    struct Cell {
        std::atomic<std::uint64_t> control{0};
        SlotToken token;
        SharedIoTerminalStatus status = SharedIoTerminalStatus::RetiredFailed;
    };

    static constexpr std::uint64_t kStateBits = 3;
    static constexpr std::uint64_t kStateMask = (1u << kStateBits) - 1u;
    static constexpr std::uint64_t kMaxStamp =
        std::numeric_limits<std::uint64_t>::max() >> kStateBits;
    static constexpr std::uint64_t control(std::uint64_t stamp, CellState state) noexcept {
        return (stamp << kStateBits) | static_cast<std::uint64_t>(state);
    }
    static constexpr CellState state_of(std::uint64_t value) noexcept {
        return static_cast<CellState>(value & kStateMask);
    }
    static constexpr std::uint64_t stamp_of(std::uint64_t value) noexcept {
        return value >> kStateBits;
    }

    std::unique_ptr<Cell[]> cells_;
    std::uint32_t capacity_ = 0;
    std::uint32_t read_cursor_ = 0;
    std::atomic<std::uint64_t> rejected_callbacks_{0};
};

// Private provider boundary for host allocations and GPU buffers. Imported
// backing and the staged control share terminal ownership, but report distinct
// storage kinds and allocation facts. The arena checks the requested kind.
// A Dawn implementation owns allocations behind `opaque`; tests use the same
// transaction boundary with deterministic fake resources.
class SharedIoArenaProvider {
  public:
    using SlotToken = SharedIoSlotLedger::SlotToken;
    enum class StorageKind : std::uint8_t { ImportedHostPointer, Staged };

    struct AllocationLifecycle {
        bool allocated = false;
        bool import_attempted = false;
        bool import_succeeded = false;
        bool dispose_observed = false;
        bool host_freed = false;
    };

    // Non-owning capability for a provider-owned slot buffer pair. The weak
    // lifetime token expires when the provider is destroyed; generation is
    // invalidated at slot retirement. Consumers must validate before encoding.
    struct SlotBufferHandle {
        const void* provider = nullptr;
        const void* device = nullptr;
        const void* input_buffer = nullptr;
        const void* output_buffer = nullptr;
        std::uint32_t slot = 0;
        std::uint64_t generation = 0;
        std::weak_ptr<const void> lifetime;

        bool has_lifetime() const noexcept {
            return !lifetime.expired();
        }
    };

    struct SlotResources {
        std::byte* input = nullptr;
        std::size_t input_size = 0;
        std::byte* output = nullptr;
        std::size_t output_size = 0;
        void* opaque = nullptr;
        AllocationLifecycle input_lifecycle;
        AllocationLifecycle output_lifecycle;
        StorageKind storage_kind = StorageKind::ImportedHostPointer;
        // Private allocation capability. This identity is never reused across
        // providers or slot replacement, including after a provider dies.
        std::uint64_t allocation_identity = 0;
    };

    using CompletionStatus = SharedIoTerminalStatus;

    virtual ~SharedIoArenaProvider() = default;

    // Creation is a transaction. Both successful imports and partial failures
    // expose their allocation/import stages through `resources`; a validation or
    // fake-OOM rejection before import legitimately has no disposal callback.
    // Host memory remains provider-owned until retire_slot(), drain(), and then
    // destroy_slot() complete. A callback records disposal only; it never frees
    // host memory directly.
    virtual bool create_slot(std::uint32_t slot, std::size_t input_bytes, std::size_t output_bytes,
                             SlotResources& resources) noexcept = 0;
    virtual void retire_slot(SlotResources& resources) noexcept = 0;
    virtual void destroy_slot(SlotResources& resources) noexcept = 0;

    // Optional private Dawn interop capability. The default keeps test and
    // non-Dawn providers source-compatible; only a provider that owns the
    // device and imported buffers may issue a valid capability.
    virtual bool acquire_slot_buffers(const SlotResources&, SlotBufferHandle&) const noexcept {
        return false;
    }
    virtual bool validate_slot_buffers(const SlotBufferHandle&) const noexcept {
        return false;
    }

    // Accepted work completes exactly once through the independently retained
    // inbox. Rejection must not push. A provider must correlate the token with
    // live device/submission state; raw OnSubmittedWorkDone Success/Error/
    // CallbackCancelled is insufficient. Push only after actual retirement or
    // after drain/disposal proves the generation cannot access its resources.
    // Pulp-owned slot, callback-userdata, and terminal records must have been
    // preallocated while creating the fixed slots. Dawn/driver command encoder,
    // command buffer, event, and native submission allocations are permitted
    // only on this serialized non-RT dispatcher and are measured separately;
    // they are not covered by the arena's allocation-free claim. Callbacks may
    // be concurrent. If inbox->push() returns Busy, the provider retains the
    // terminal record and retries later; Accepted or Rejected is final.
    // A true result is required after any Queue::Submit attempt. False is only
    // for a proven pre-submit refusal; asynchronous validation/device errors are
    // accepted work and remain quarantined until certified terminal retirement.
    virtual bool submit(const SlotResources& resources, SlotToken token,
                        std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept = 0;

    // Services provider callbacks on the serialized dispatcher and retries any
    // terminal publication that previously found the inbox busy. This call may
    // make accepted work visible to drain_completions(); it must not wait for a
    // future callback or start a new provider lifecycle phase.
    virtual void poll() noexcept = 0;
    // Serialized non-RT wake service. A zero deadline is strictly
    // nonblocking and is the compatibility path used by poll().
    virtual void service_until(std::uint64_t deadline_ns) noexcept {
        (void)deadline_ns;
        poll();
    }
    // Optional bounded wait budget for a serialized service call.
    virtual std::uint64_t service_wait_ns() const noexcept {
        return 0;
    }
    // Serialized non-RT diagnostic. A lost provider cannot open another epoch;
    // retirement still requires the independent physical drain barrier.
    virtual bool device_lost() const noexcept {
        return false;
    }
    // Affirmative proof that the same prepared provider can accept a fresh
    // logical epoch after drain. Providers that require a new preparation
    // transaction leave this false and remain CPU-only until reconstructed.
    virtual bool can_resume_after_drain() const noexcept {
        return false;
    }

    // Host only, while no service call runs: install a completion notifier, or
    // clear it with {}. Never call it from a backend callback or from inside
    // a notify. The provider invokes the notifier when backend work finishes
    // (see SharedIoCompletionNotifier for the meaning). Once a clearing call
    // returns, no invocation of the previous notifier is still running or can
    // start; providers implement this with an in-flight counter that the clear
    // waits out, and keep that state alive for late or cancelled callbacks.
    // False means the provider has no spontaneous completion source; the
    // caller keeps its timed poll.
    virtual bool set_completion_notifier(SharedIoCompletionNotifier) noexcept {
        return false;
    }

    // Host/quiescent provider-owned identity and semantic capabilities.  The
    // default is intentionally unknown so fake and future providers do not
    // accidentally inherit Dawn/Metal claims.
    virtual SharedIoProviderIdentity provider_identity() const noexcept {
        return {};
    }
    // Read-only identity for authenticated calibration during service. The
    // provider owns the view and keeps it stable through the comparison.
    // Never allocate, block or call the host-only identity accessor here.
    // Providers without a service-safe identity cannot authenticate a row.
    virtual const SharedIoProviderIdentity* calibration_identity_view() const noexcept {
        return nullptr;
    }
    virtual SharedIoProviderCapabilities provider_capabilities() const noexcept {
        return {};
    }

    // Optional diagnostic GPU execution duration for a retired submission.
    // Returning false means the backend cannot provide an authentic GPU
    // timestamp for this token.
    virtual bool gpu_elapsed_ns(SlotToken, std::uint64_t&) const noexcept {
        return false;
    }

    // Repeatable lifecycle-phase barrier over the bounded activity initiated
    // before this call. It stops new submission activity for the current
    // provider generation, crosses its provider-specific loss/cancel or
    // disposal boundary, makes every accepted submission terminal, pushes its
    // result, and returns only when no callback from that prior activity can
    // occur. A later explicit retire_slot() may initiate a disposal-only
    // callback wave; a second drain() closes that phase. After every old slot is
    // destroyed, a later create_slot() may open a new preparation generation.
    // False preserves every backing allocation and makes arena release fail;
    // a deadline is never evidence that callbacks or GPU access have ended.
    virtual bool drain() noexcept = 0;
    // Serialized non-RT: bound the next drain() calls to `budget_ns` (zero
    // restores the provider's default). A drain that runs out of budget must
    // still fail closed, abandoning to quarantine rather than retiring.
    virtual void set_drain_budget_ns(std::uint64_t budget_ns) noexcept {
        (void)budget_ns;
    }
};

// Only a warm provider pool may carry history into another slot generation.
// Its borrower must refill the entire receptive field before delivering audio.
enum class SharedIoHistoryPolicy { Reset, KeepForPool };

// Private backend-neutral owner for a prepared compute program. The arena
// supplies only provider-certified slot capabilities at prepare time and keeps
// the program alive until every accepted submission is terminal. This leaves
// the P1 provider's ordinary submit() contract as its affine mechanism probe
// while later DSP programs reuse the same allocation and retirement machinery.
class SharedIoPreparedProgram {
  public:
    using SlotBufferHandle = SharedIoArenaProvider::SlotBufferHandle;
    using SlotResources = SharedIoArenaProvider::SlotResources;
    using SlotToken = SharedIoArenaProvider::SlotToken;

    virtual ~SharedIoPreparedProgram() = default;
    virtual bool prepare(SharedIoArenaProvider& provider,
                         std::span<const SlotBufferHandle> slots) noexcept = 0;

  private:
    // Only the owning arena can claim a published ledger token and reserve its
    // inbox credit, or prove both owners quiescent before reset and teardown.
    friend class SharedIoArena;

    // The provider submit contract applies unchanged: after any backend queue
    // submission attempt this must return true and retire exactly once through
    // the supplied inbox. False is reserved for proven pre-submit refusal.
    virtual bool submit(SharedIoArenaProvider& provider, const SlotResources& resources,
                        SlotToken token,
                        std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept = 0;
    // Reset stateful DSP history and stream admission before a fresh logical
    // epoch is exposed. This runs only after provider and ledger quiescence.
    // Stateless programs retain the default no-op implementation.
    virtual bool reprime_when_quiescent() noexcept {
        return true;
    }
    // Pool reuse requires explicit support. It starts a new submission
    // sequence but preserves resident history without touching the GPU queue.
    virtual bool recycle_when_quiescent() noexcept {
        return false;
    }
    // Called only after provider drain and ledger/inbox quiescence, before slot
    // buffers retire. False preserves the complete prepared transaction.
    virtual bool release() noexcept = 0;
};

// Prepared, fixed-capacity owner for shared CPU/GPU I/O slots. All methods other
// than the provider callback are called by one serialized non-RT dispatcher.
// prepare()/release() establish and destroy allocation ownership. Pulp-owned
// arena/ledger bookkeeping and preallocated callback/terminal records allocate
// nothing during the prepared runtime; provider/Dawn dispatcher allocations are
// outside that claim and must be measured separately. The provider must outlive
// the arena and every explicit release() call.
class SharedIoArena {
  public:
    using SlotToken = SharedIoSlotLedger::SlotToken;
    using CompletionStatus = SharedIoArenaProvider::CompletionStatus;

    struct Config {
        enum class PrepareFault : std::uint8_t {
            None,
            AfterLedger,
            AfterResourceTables,
            AfterInbox,
        };

        std::uint32_t slots = 0;
        std::size_t input_bytes_per_slot = 0;
        std::size_t output_bytes_per_slot = 0;
        // Deterministic private fault injection for the bool transaction.
        PrepareFault prepare_fault = PrepareFault::None;
        SharedIoArenaProvider::StorageKind storage_kind =
            SharedIoArenaProvider::StorageKind::ImportedHostPointer;
    };

    struct WriteLease {
        SlotToken token;
        std::span<std::byte> bytes;
    };

    struct PublishRecord {
        SlotToken token;
    };

    struct OutputLease {
        SlotToken token;
        std::span<const std::byte> bytes;
    };

    struct ReleaseRecord {
        SlotToken token;
    };

    struct CompletionDrain {
        std::size_t accepted = 0;
        std::size_t rejected_stale_or_duplicate = 0;
    };

    struct CompletionObserver {
        using Callback = void (*)(void*, const SlotToken&, CompletionStatus) noexcept;
        void* context = nullptr;
        Callback callback = nullptr;
        explicit operator bool() const noexcept {
            return callback != nullptr;
        }
    };

    SharedIoArena() = default;
    ~SharedIoArena();

    SharedIoArena(const SharedIoArena&) = delete;
    SharedIoArena& operator=(const SharedIoArena&) = delete;
    SharedIoArena(SharedIoArena&&) = delete;
    SharedIoArena& operator=(SharedIoArena&&) = delete;

    bool prepare(SharedIoArenaProvider& provider, const Config& config);
    bool prepare(SharedIoArenaProvider& provider, const Config& config,
                 std::unique_ptr<SharedIoPreparedProgram> program);
    // Host/quiescent teardown. Calling this explicitly asserts every producer
    // has returned its write lease and every consumer has stopped reading its
    // output lease. The provider is then terminally drained before resources are
    // destroyed. A false result deliberately preserves backing allocations.
    bool release() noexcept;

    bool prepared() const noexcept {
        return prepared_;
    }
    // Host only, while no service call runs (see the provider hook).
    bool set_completion_notifier(SharedIoCompletionNotifier notifier) noexcept {
        return provider_ != nullptr && provider_->set_completion_notifier(notifier);
    }
    bool retiring() const noexcept {
        return ledger_.retiring();
    }
    bool quiescent() const noexcept {
        return ledger_.quiescent();
    }
    std::uint64_t preparation_epoch() const noexcept {
        return ledger_.preparation_epoch();
    }
    std::size_t available_slots() const noexcept {
        return ledger_.available_slots();
    }
    std::uint64_t rejected_terminal_callbacks() const noexcept {
        return terminal_inbox_ ? terminal_inbox_->rejected_callbacks() : 0;
    }

    // Dispatcher grants a known absolute sequence. The producer writes only the
    // lease bytes, then sends PublishRecord back; it never touches the ledger.
    std::optional<WriteLease> grant_write(std::uint64_t stream_sequence) noexcept;
    bool publish_written(const PublishRecord& record) noexcept {
        return ledger_.publish(record.token);
    }
    bool submit(const SlotToken& token) noexcept;
    bool expire_delivery(const SlotToken& token) noexcept {
        return ledger_.expire_delivery(token);
    }
    CompletionDrain drain_completions(CompletionObserver observer,
                                      std::uint64_t service_deadline_ns = 0) noexcept;
    CompletionDrain drain_completions() noexcept {
        return drain_completions(CompletionObserver{});
    }
    std::optional<OutputLease> acquire_output(std::uint64_t expected_epoch,
                                              std::uint64_t expected_sequence) noexcept;
    bool release_output(const ReleaseRecord& record) noexcept {
        return ledger_.release(record.token);
    }
    // Acquired write/output spans must already have been relinquished before
    // the dispatcher discards their generation.
    bool discard(const SlotToken& token) noexcept {
        return ledger_.discard(token);
    }

    void begin_retirement() noexcept;
    bool
    reset_when_quiescent(SharedIoHistoryPolicy history = SharedIoHistoryPolicy::Reset) noexcept;

  private:
    struct RejectedSubmission {
        SlotToken token;
        bool pending = false;
    };

    bool rollback_rejected_submission(const SlotToken& token) noexcept;
    void retry_rejected_submissions() noexcept;
    void discard_cpu_owned_after_quiescence() noexcept;
    const SharedIoArenaProvider::SlotResources*
    resources_for(const SlotToken& token) const noexcept;

    SharedIoSlotLedger ledger_;
    SharedIoArenaProvider* provider_ = nullptr;
    std::vector<SharedIoArenaProvider::SlotResources> resources_;
    std::vector<RejectedSubmission> rejected_submissions_;
    std::shared_ptr<SharedIoTerminalInbox> terminal_inbox_;
    std::unique_ptr<SharedIoPreparedProgram> program_;
    // A program that refused release remains the owner of its prepared
    // resources. Do not open a new ledger epoch until the same release
    // operation succeeds on a later host-quiescent retry.
    bool program_release_failed_ = false;
    bool prepared_ = false;
};

} // namespace pulp::gpu_audio::detail
