#pragma once

#include "gpu_a2_session_access.hpp"
#include "streaming_model.hpp"

#include <pulp/gpu_audio/gpu_a2.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::gpu_audio::detail {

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
        // Copied identity binds the private provider topology to the public
        // model that owns this backend. A backend cannot be transplanted to a
        // different artifact by a later prepare context.
        std::string model_id;
        std::string architecture;
        std::string model_version;
        std::string artifact_sha256;
    };

    explicit A2StreamingBackend(const Config& config);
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
    bool production_provider() const noexcept override;
    SharedIoProviderIdentity provider_identity() const noexcept override;
    // The model's state runs through every block, so none may be missed.
    bool refuse_late_block() noexcept override {
        return true;
    }

  protected:
    StreamingAdmission enqueue_validated(const StreamingBlock&) noexcept override;
    // Nothing proves yet that A2 meets a realtime deadline on this machine, so
    // no product build runs it on the GPU.
    virtual bool admitted() const noexcept {
        return false;
    }

  private:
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

    void observe_terminal_failure() noexcept;
};

} // namespace pulp::gpu_audio::detail
