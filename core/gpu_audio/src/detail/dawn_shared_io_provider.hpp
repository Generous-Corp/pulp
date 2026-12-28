#pragma once

#include "shared_io_a2_spec.hpp"
#include "shared_io_arena.hpp"
#include "shared_io_provider_identity.hpp"
#include "shared_io_wavenet_spec.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pulp::gpu_audio::detail {

inline constexpr unsigned kDawnErrorScopeCount = 3;

template <class Pump, class Now, class SleepUntil> struct DawnCallbackWait {
    std::chrono::steady_clock::time_point deadline;
    Pump pump;
    Now now;
    SleepUntil sleep_until;

    constexpr bool until(const auto& done) const noexcept {
        while (true) {
            if (now() >= deadline)
                return false;
            if (done())
                return now() < deadline;
            pump();
            // Time spent dispatching callbacks counts against the budget.
            const auto current = now();
            if (current >= deadline)
                return false;
            if (done())
                return now() < deadline;
            sleep_until(std::min(deadline, current + std::chrono::milliseconds(1)));
        }
    }

    constexpr bool collect_error_scopes(const auto& pop, const auto& pending,
                                        bool hold_last) const noexcept {
        // Balance the stack even on expiry. All callbacks can then share
        // the first event pump. A held callback always prevents success.
        for (unsigned i = 0; i < kDawnErrorScopeCount; ++i)
            pop(hold_last && i + 1 == kDawnErrorScopeCount);
        const unsigned held = hold_last ? 1u : 0u;
        return until([&] { return pending() <= held; }) && pending() == 0;
    }
};

class DawnSharedIoConvolutionProgram;

struct SharedIoConvolutionProgramSpec {
    std::uint32_t fft_size = 0;
    std::uint32_t channels = 0;
    std::uint32_t logical_frames = 0;
    std::uint32_t ir_length = 0;
    std::span<const float> normalized_ir_spectrum;
    // Nonzero selects immutable-mask WOLA using this prepared FFT graph.
    std::uint32_t spectral_hop = 0;
    bool spectral_per_hop_gains = false;
};

class DawnSharedIoProvider final : public SharedIoArenaProvider {
  public:
    enum class Availability : std::uint8_t { Ready, Unsupported, InvalidProvider, Failed };
    // Completion waiting is owned by the serialized provider dispatcher.  The
    // default ProcessEvents policy remains the compatibility path; the wait
    // policies only change how that dispatcher waits for queue futures and do
    // not move any Dawn call onto the audio callback.
    enum class CompletionPolicy : std::uint8_t {
        ProcessEvents,
        WaitAny,
        TimedWaitAny,
    };
    enum class Fault : std::uint8_t {
        None,
        RefuseAllocation,
        RefuseInputImport,
        RefuseOutputImport,
        RejectBeforeSubmit,
        PoisonAfterSubmit,
        DelayCompletion,
        WrongOutput,
        PlantWriteBuffer,
        PlantCopyBuffer,
        PlantMapAsync,
        InvalidCommandAfterSubmit,
        SyntheticQueueError,
        SyntheticQueueCancelled,
        SyntheticWaitAnyTimeout,
        SyntheticWaitAnyError,
        ForceLossBeforeSubmit,
        ForceLossBetweenSubmitAndCompletionRegistration,
        ForceLossAfterCompletionRegistration,
        HoldTerminalBusy,
        HostAllocationFailure,
        RefuseA2PositionStorage,
        NativeInputOom,
        NativeOutputOom,
        ConvolutionPrepareAfterScopesFailure,
        ConvolutionSubmitAfterScopesFailure,
        CancelReadbackMapping,
        RetireAfterReadbackSuccess,
        FirstDrainFailure,
        CancelA2ReadbackBeforeQueue,
        FailFirstA2HistoryFence,
        FailA2ResetHistoryFence,
        DestroyA2HistoryBeforeResetSubmit,
        ObserveDeviceLossDuringA2Reset,
        ObserveUncapturedErrorDuringA2Reset,
        ObserveDeviceLossDuringA2Prepare,
        ObserveUncapturedErrorDuringA2Prepare,
        DelayLastA2ResetScope,
        RejectA2Dispatch,
        RejectA2DispatchDeferred,
        HoldLastA2SubmissionScope,
        FailA2ResetEncoder,
        FailA2ResetFinish,
    };

    struct Options {
        std::string expected_dawn_revision;
        // Test-only table prepared before any Dawn object. The provider still
        // authenticates and performs the sole process-global installation.
        const void* proc_table_override_for_testing = nullptr;
        Fault fault = Fault::None;
        std::uint32_t fault_slot = 0;
        CompletionPolicy completion_policy = CompletionPolicy::ProcessEvents;
        // Used only by TimedWaitAny.  A zero value uses the provider's
        // dispatcher deadline for each wait; this is not an audio deadline.
        // Each serialized wait is capped at one millisecond.
        // Values above std::chrono::nanoseconds::max().count() fail closed.
        std::uint64_t completion_wait_ns = 0;
        // Private matched-storage experiment; production remains imported.
        StorageKind storage_kind = StorageKind::ImportedHostPointer;
        // Opt-in diagnostic timing. When enabled, every accepted submission
        // gets a per-slot timestamp query and an asynchronous mapped readback.
        // The default remains completely query/map-free.
        bool enable_timestamps = false;
        // Budget for each drain() and the WaveNet reset queue wait. Zero uses
        // the 15 s cap. A reset timeout forbids reuse and pins the program
        // until the callback runs. A drain timeout also destroys the device
        // and pins every slot until a later drain observes disposal.
        std::uint64_t drain_budget_ns = 0;
        // Test-only: replace single lookups of the native observer, for an
        // adapter that reports `adapter_device_id`.
        struct NativeDeviceOverride {
            NativeLookupsForTesting lookups;
            std::uint32_t adapter_device_id = 0;
        };
        std::optional<NativeDeviceOverride> native_device_for_testing;
        // Opt-in quiescent readback for the A2 counter wrap test only.
        bool enable_a2_position_probe_for_testing = false;
    };

    struct CreateResult {
        std::unique_ptr<DawnSharedIoProvider> provider;
        Availability availability = Availability::Failed;
        std::string reason;
    };

    struct Stats {
        std::uint64_t runtime_write_buffer_calls = 0;
        std::uint64_t runtime_copy_buffer_calls = 0;
        std::uint64_t runtime_map_async_calls = 0;
        std::uint64_t slots_created = 0;
        std::uint64_t slots_destroyed = 0;
        std::uint64_t allocations = 0;
        std::uint64_t import_attempts = 0;
        std::uint64_t import_successes = 0;
        std::uint64_t retired_success = 0;
        std::uint64_t retired_failure = 0;
        std::uint64_t disposals_observed = 0;
        std::uint64_t host_frees = 0;
        std::uint64_t drain_calls = 0;
        std::uint64_t failed_drains = 0;
        std::uint64_t wavenet_resets_completed = 0;
        std::uint64_t a2_history_fences = 0;
        std::uint64_t a2_position_submissions = 0;
        std::uint64_t a2_history_completions = 0;
        std::uint64_t terminal_busy_retries = 0;
        std::uint64_t fault_injections = 0;
        // Distinguish captured validation failures from unrelated device errors.
        std::uint64_t captured_validation_errors = 0;
        unsigned pending_error_scopes = 0;
        std::uint64_t uncaptured_error_generation = 0;
        std::uint64_t process_events_calls = 0;
        std::uint64_t wait_any_calls = 0;
        std::uint64_t wait_any_timed_calls = 0;
        std::uint64_t wait_any_timeouts = 0;
        std::uint64_t wait_any_errors = 0;
        std::uint64_t wait_any_unsupported = 0;
        std::uint64_t wait_any_max_futures = 0;
        std::uint64_t wait_any_max_timeout_ns = 0;
        // Host-side timing for the serialized completion dispatcher. These
        // values describe the wait/service machinery, never GPU execution.
        std::uint64_t service_calls = 0;
        std::uint64_t service_wall_ns = 0;
        std::uint64_t wait_any_wall_ns = 0;
        std::uint64_t wait_any_max_wall_ns = 0;
        std::uint64_t timestamp_submissions = 0;
        std::uint64_t timestamp_samples = 0;
        std::uint64_t timestamp_failures = 0;
        // Set inside the device-lost callback: steady-clock time of the
        // callback and the numeric WGPUDeviceLostReason. Zero means no loss
        // callback has run.
        std::uint64_t device_lost_callback_ns = 0;
        std::uint32_t device_lost_reason = 0;
    };

    struct GpuTimestamp {
        SlotToken token;
        std::uint64_t elapsed_ns = 0;
    };

    struct AdapterIdentity {
        std::string name;
        std::string backend;
        // Native runtime identity is observed independently from AdapterInfo.
        std::string native_runtime_name;
        std::string native_runtime_backend;
        std::string native_runtime_revision;
        std::uint64_t native_runtime_registry_id = 0;
        std::uint64_t native_runtime_device_id = 0;
        std::uint32_t vendor_id = 0;
        std::uint32_t device_id = 0;
    };

    static CreateResult create(const Options& options) noexcept;
    std::unique_ptr<SharedIoPreparedProgram>
    make_convolution_program(const SharedIoConvolutionProgramSpec& spec) noexcept;
    // Factory for the authenticated WaveNet preparation boundary. The current
    // private implementation is intentionally mono-only; multi-instance models
    // require an instance-qualified submit token before they can be enabled.
    std::unique_ptr<SharedIoPreparedProgram>
    make_wavenet_program(const WavenetProgramSpec& spec) noexcept;
    // Factory for the provider-owned A2 causal neural program. Its weights,
    // parameters, and history remain in provider-owned Dawn buffers.
    std::unique_ptr<SharedIoPreparedProgram> make_a2_program(const A2ProgramSpec& spec) noexcept;
    ~DawnSharedIoProvider() override;

    DawnSharedIoProvider(const DawnSharedIoProvider&) = delete;
    DawnSharedIoProvider& operator=(const DawnSharedIoProvider&) = delete;

    bool create_slot(std::uint32_t slot, std::size_t input_bytes, std::size_t output_bytes,
                     SlotResources& resources) noexcept override;
    void retire_slot(SlotResources& resources) noexcept override;
    void destroy_slot(SlotResources& resources) noexcept override;
    bool acquire_slot_buffers(const SlotResources& resources,
                              SlotBufferHandle& handle) const noexcept override;
    bool validate_slot_buffers(const SlotBufferHandle& handle) const noexcept override;
    bool submit(const SlotResources& resources, SlotToken token,
                std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept override;
    void poll() noexcept override;
    bool device_lost() const noexcept override;
    bool drain() noexcept override;
    void set_drain_budget_ns(std::uint64_t budget_ns) noexcept override;
    bool can_resume_after_drain() const noexcept override;
    bool gpu_elapsed_ns(SlotToken token, std::uint64_t& elapsed) const noexcept override;

    std::uint32_t alignment() const noexcept;
    std::uint64_t proc_table_install_count() const noexcept;
    Stats stats() const noexcept;
    CompletionPolicy completion_policy() const noexcept;
    void service_until(std::uint64_t deadline_ns) noexcept override;
    AdapterIdentity adapter_identity() const;
    std::string dawn_revision() const;
    // The revision of the Dawn library linked here, 40 hex digits, whether or
    // not this build pins one. Opens no device. A provider starts only when
    // Dawn's own functions report the same revision.
    static std::string linked_dawn_revision();
    SharedIoProviderIdentity provider_identity() const noexcept override;
    const SharedIoProviderIdentity* calibration_identity_view() const noexcept override {
        return &calibration_identity_;
    }
    SharedIoProviderCapabilities provider_capabilities() const noexcept override;
    // Quiescent only: no slots/programs/futures; failed device cannot be reused.
    bool reconfigure_storage_kind(StorageKind kind) noexcept;
    StorageKind storage_kind() const noexcept;
    std::uint64_t device_owner_generation() const noexcept;
    bool timestamps_enabled() const noexcept;
    std::optional<GpuTimestamp> gpu_timestamp(const SlotToken& token) const noexcept;

    bool prepare_wavenet_program(const WavenetProgramSpec& spec,
                                 std::span<const SlotBufferHandle> slots) noexcept;
    bool submit_wavenet_program(const SlotResources&, SlotToken,
                                std::shared_ptr<SharedIoTerminalInbox>) noexcept;
    bool release_wavenet_program() noexcept;
    // Zeroes the prepared WaveNet program's causal history and sets the stream
    // position of the next block (for a host reset or a transport jump). Only
    // while no submission is in flight; returns false otherwise or when no
    // WaveNet program is prepared. Control thread only. Waits for validation
    // and queue completion before the stream can resume or be released.
    bool reset_wavenet_history(std::uint32_t next_position = 0) noexcept;
    // Pool-only operation. Preserve the rings and device position, and
    // accept the next borrower's initial sequence after physical retirement.
    bool restart_wavenet_sequence() noexcept;
    // Diagnostic readback of the WaveNet program's device stream position (the
    // sample index of the next block). Blocks until the read completes or a
    // 2 s deadline passes; host-thread test and diagnostic use only, while the
    // provider is reusable and no submission is in flight.
    bool read_wavenet_stream_position(std::uint32_t& position) noexcept;

    bool prepare_a2_program(const A2ProgramSpec& spec,
                            std::span<const SlotBufferHandle> slots) noexcept;
    bool submit_a2_program(const SlotResources&, SlotToken,
                           std::shared_ptr<SharedIoTerminalInbox>) noexcept;
    bool submit_a2_program(const SlotResources&, SlotToken, std::shared_ptr<SharedIoTerminalInbox>,
                           std::uint64_t preparation_generation) noexcept;
    bool release_a2_program() noexcept;
    // Generation-qualified lifecycle calls are used by a prepared wrapper.
    // A stale wrapper cannot submit, reset, or release a replacement model.
    bool release_a2_program(std::uint64_t preparation_generation) noexcept;
    // Serialized, non-realtime reset. Waits for validation and a bounded
    // queue fence before the caller can publish a new epoch. No readback.
    bool reset_a2_history(std::uint32_t next_position = 0) noexcept;
    bool reset_a2_history(std::uint32_t next_position,
                          std::uint64_t preparation_generation) noexcept;
    std::uint64_t a2_program_generation() const noexcept;
    // Turns false when this provider is destroyed. A replacement at the same
    // address has its own.
    std::shared_ptr<const bool> alive() const noexcept;
    // Includes failures still quarantined until the physical drain.
    bool a2_failed() const noexcept;
    // Deliver Dawn callbacks without consuming them, as synchronous scope collection can.
    void pump_a2_callbacks_for_testing() noexcept;
    // Test-only dispatcher observation before the physical drain.
    // Does not pump callbacks or alter submission state.
    struct A2CallbackEvidence {
        bool queue_success = false;
        bool queue_failed = false;
        bool scopes_clean = false;
        bool validation_error = false;
        bool readback_success = false;
        bool readback_failed = false;
        bool terminal_pending = false;
        bool queue_and_scopes_consumed = false;
        bool scopes_pending = false;
    };
    A2CallbackEvidence a2_callbacks_for_testing(std::uint64_t sequence) const noexcept;
    // Host-only diagnostic. Requires explicit opt-in and zero pending submissions.
    // The budget is capped at two seconds. Zero tests timeout without pumping callbacks.
    std::optional<std::uint32_t>
    read_a2_position_for_testing(std::uint64_t timeout_ns = 2'000'000'000) noexcept;
    // True while slots or late callbacks still use provider storage, so the
    // destructor must cross the physical drain before it frees anything.
    bool teardown_needs_drain() const noexcept;

  private:
    friend class DawnSharedIoConvolutionProgram;
    bool prepare_convolution_program(const SharedIoConvolutionProgramSpec&) noexcept;
    bool submit_convolution_program(const SlotResources&, SlotToken,
                                    std::shared_ptr<SharedIoTerminalInbox> terminal_inbox) noexcept;
    bool release_convolution_program() noexcept;
    bool submit_impl(const SlotResources&, SlotToken,
                     std::shared_ptr<SharedIoTerminalInbox> terminal_inbox, unsigned kind) noexcept;
    struct Impl;
    explicit DawnSharedIoProvider(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
    // This provider is bound to one initialized device for its entire lifetime.
    const SharedIoProviderIdentity calibration_identity_;
};

} // namespace pulp::gpu_audio::detail
