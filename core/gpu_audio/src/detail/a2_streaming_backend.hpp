#pragma once

#include "a2_calibration_record.hpp"
#include "gpu_a2_session_access.hpp"
#include "streaming_model.hpp"

#include <pulp/gpu_audio/gpu_a2.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::gpu_audio::detail {

// What runs here now, as a record must name it. The node and the calibration
// command both use this, so they cannot disagree. Without an identity the GPU
// fields stay empty. Host thread.
A2CalibrationTarget a2_running_target(const GpuA2Session::Config&,
                                      const GpuA2SessionAccess::Identity* gpu);

/// Serialized worker-side adapter for one provider-owned A2 causal stream.
/// The node remains responsible for CPU shadow priming and realtime delivery.
/// This class never runs on the audio callback and never performs a blocking
/// readback. Its slots retain caller output spans until ordered terminals.
class A2StreamingBackend : public StreamingBackend {
  public:
    struct Config {
        GpuA2Session::Config session{};
        std::uint32_t max_inflight = 0;
        DawnSharedIoProvider::Fault fault = DawnSharedIoProvider::Fault::None;
        // Without a calibration that covers this machine and host setup the
        // backend refuses to prepare, before it opens a device if it can.
        GpuA2CalibrationResult calibration{};
        GpuA2HostSetup host{};
        // The caller accepts a machine that no record covers.
        bool allow_uncalibrated = false;
        // A calibration covers imported memory only.
        DawnSharedIoProvider::StorageKind storage =
            DawnSharedIoProvider::StorageKind::ImportedHostPointer;
        // Copied identity binds the private provider topology to the public
        // model that owns this backend. A backend cannot be transplanted to a
        // different artifact by a later prepare context.
        std::string model_id;
        std::string architecture;
        std::string model_version;
        std::string artifact_sha256;
    };

    explicit A2StreamingBackend(Config config);
    ~A2StreamingBackend() override;
    A2StreamingBackend(const A2StreamingBackend&) = delete;
    A2StreamingBackend& operator=(const A2StreamingBackend&) = delete;

    bool prepare(const StreamingPrepareContext&) noexcept override;
    std::size_t service_until(std::uint64_t deadline_ns) noexcept override;
    bool receive(StreamingTerminal&) noexcept override;
    bool begin_epoch(std::uint64_t epoch, StreamingResetReason) noexcept override;
    bool reprepare_after_device_loss(std::uint64_t) noexcept override {
        return false;
    }
    bool quiesce() noexcept override;
    bool release() noexcept override;
    bool device_lost() const noexcept override {
        return device_lost_;
    }
    std::uint32_t max_inflight() const noexcept override {
        return config_.max_inflight;
    }
    SteadyHost steady_host(std::uint32_t lead_blocks) const noexcept override {
        return detail::steady_host(config_.host.host_sample_rate, config_.host.host_block_size,
                                   config_.session.sample_rate, config_.session.block_size,
                                   lead_blocks, config_.host.steady_callback_gap_ns);
    }
    bool production_provider() const noexcept override;
    SharedIoProviderIdentity provider_identity() const noexcept override;
    // Any thread, except during prepare. Why A2 is not on the GPU. It survives
    // release() until the next prepare(). A running stream names its cause here
    // before it closes delivery, so it means nothing until delivery has closed.
    A2Refusal refusal() const noexcept {
        return refusal_.load(std::memory_order_acquire);
    }
    // The last prepare refused before the provider itself could fail.
    bool not_calibrated() const noexcept {
        const auto cause = refusal();
        return cause != A2Refusal::None && cause != A2Refusal::ProviderUnavailable;
    }
    // Any thread, except during prepare. False when only the caller's consent let A2 run.
    bool calibrated() const noexcept {
        return calibrated_;
    }
    // Silent blocks the node must run before the first live one.
    virtual std::uint32_t warm_up_blocks() const noexcept {
        return kA2WarmUpBlocks;
    }
    // Worker or quiescent. Blocks handed to the GPU since construction.
    std::uint64_t submitted_blocks() const noexcept {
        return submitted_;
    }
    // The model's state runs through every block, so none may be missed.
    bool refuse_late_block() noexcept override {
        refuse(A2Refusal::DeadlineMissed);
        return true;
    }
    // The calibration was measured at the worker's interactive priority.
    bool refuse_worker_priority() noexcept override {
        refuse(A2Refusal::NoWorkerPriority);
        return true;
    }

  protected:
    StreamingAdmission enqueue_validated(const StreamingBlock&) noexcept override;
    virtual std::uint64_t clock_ns() const noexcept;
    // What would run here. Without an identity the GPU fields stay empty.
    virtual A2CalibrationTarget running_target(const GpuA2SessionAccess::Identity* gpu) const;
    // Called without an identity before a device opens, when every fact except
    // the GPU is checked, and then with it. None lets A2 run.
    virtual A2Refusal calibration_refusal(std::uint32_t lead_blocks,
                                          const GpuA2SessionAccess::Identity* gpu);

  private:
    A2Refusal record_refusal(std::uint32_t lead_blocks, const GpuA2SessionAccess::Identity* gpu);

    struct Slot {
        StreamingBlockStamp stamp{};
        std::uint64_t deadline_ns = 0;
        std::span<float> output{};
        std::vector<float> input;
        bool occupied = false;
        bool done = false;
        StreamingBackendTerminalDisposition disposition =
            StreamingBackendTerminalDisposition::ProviderFailed;

        void reset() noexcept {
            stamp = {};
            deadline_ns = 0;
            output = {};
            occupied = false;
            done = false;
            disposition = StreamingBackendTerminalDisposition::ProviderFailed;
        }
    };

    Config config_;
    std::vector<float> weights_;
    std::unique_ptr<GpuA2Session> session_;
    std::optional<GpuA2SessionAccess::Identity> identity_;
    std::vector<Slot> slots_;
    std::vector<float> scratch_;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::uint64_t epoch_ = 0;
    std::uint64_t session_epoch_ = 0;
    std::uint32_t block_size_ = 0;
    bool prepared_ = false;
    bool device_lost_ = false;
    bool calibrated_ = false;

    std::atomic<A2Refusal> refusal_{A2Refusal::None};
    // What the calibration says each block needs.
    std::uint64_t needed_ns_ = 0;
    std::uint64_t submitted_ = 0;

    void observe_terminal_failure() noexcept;
    // Keeps the first cause. A2 needs every block in order, so one refused
    // block ends GPU delivery until the next prepare().
    void refuse(A2Refusal cause) noexcept;
    void refuse_running(A2Refusal cause) noexcept;
};

} // namespace pulp::gpu_audio::detail
