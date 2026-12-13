#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <pulp/audio/buffer.hpp>
#include <pulp/runtime/result.hpp>

namespace pulp::audio {

/// The broad kind of live source exposed by an external provider.
enum class ExternalSourceKind : std::uint8_t {
    device,
    application,
    system_mix,
    virtual_device,
};

/// A provider capability. The bitmask form keeps descriptor copies small and
/// lets a control surface test capabilities without allocating.
enum class ExternalSourceCapability : std::uint32_t {
    capture = 1u << 0,
    timestamped_capture = 1u << 1,
    multiple_sources = 1u << 2,
    mute_original = 1u << 3,
    redirect_original = 1u << 4,
};

constexpr std::uint32_t operator|(ExternalSourceCapability lhs,
                                  ExternalSourceCapability rhs) noexcept {
    return static_cast<std::uint32_t>(lhs) | static_cast<std::uint32_t>(rhs);
}

constexpr bool has_external_source_capability(std::uint32_t capabilities,
                                              ExternalSourceCapability capability) noexcept {
    return (capabilities & static_cast<std::uint32_t>(capability)) != 0;
}

/// How a provider delivers blocks to the reader.
enum class ExternalSourceDeliveryClass : std::uint8_t {
    realtime_callback,
    asynchronous_callback,
    worker_chunks,
    completed_recording,
};

/// Relationship between the source clock and the consumer's output clock.
enum class ExternalSourceClockRelation : std::uint8_t {
    shared,
    independent,
    unknown,
};

enum class ExternalSourcePermission : std::uint8_t {
    unknown,
    granted,
    denied,
    restricted,
};

enum class ExternalSourceState : std::uint8_t {
    unavailable,
    ready,
    running,
    paused,
    stopped,
    denied,
    disconnected,
    failed,
};

enum class ExternalSourceErrorCode : std::uint8_t {
    invalid_selector,
    unsupported,
    permission_denied,
    unavailable,
    already_open,
    not_running,
    invalid_configuration,
    format_changed,
    disconnected,
    internal,
};

struct ExternalSourceError {
    ExternalSourceErrorCode code = ExternalSourceErrorCode::internal;
    std::string message;
};

struct ExternalSourceStatus {
    ExternalSourceState state = ExternalSourceState::unavailable;
    ExternalSourcePermission permission = ExternalSourcePermission::unknown;
    std::uint64_t generation = 0;
};

struct ExternalSourceDescriptor {
    /// Provider-session identity. It may change when the provider restarts.
    std::string id;
    /// Optional identity suitable for persisted selection, such as a Core Audio
    /// device UID. Empty means the provider cannot promise persistence.
    std::string persistent_id;
    std::string display_name;
    std::string provider_id;
    std::optional<std::string> application_id;
    ExternalSourceKind kind = ExternalSourceKind::device;
    std::uint32_t capabilities = 0;
    ExternalSourceDeliveryClass delivery_class = ExternalSourceDeliveryClass::asynchronous_callback;
    ExternalSourceClockRelation clock_relation = ExternalSourceClockRelation::unknown;
    std::vector<double> sample_rates;
    std::uint32_t max_channels = 0;
};

struct ExternalSourceSelector {
    std::optional<std::string> id;
    std::optional<std::string> persistent_id;
    std::optional<std::string> application_id;
    std::optional<ExternalSourceKind> kind;
};

struct ExternalSourceOpenOptions {
    double requested_sample_rate = 48000.0;
    std::uint32_t requested_channels = 2;
    std::uint32_t max_block_frames = 1024;
    std::uint64_t ring_capacity_frames = 48000;
};

struct ExternalSourceFormat {
    double sample_rate = 0.0;
    std::uint32_t channels = 0;
    std::uint32_t max_block_frames = 0;
};

enum class ExternalSourceBlockFlag : std::uint32_t {
    none = 0,
    discontinuity = 1u << 0,
    silent = 1u << 1,
    protected_content = 1u << 2,
    underrun_filled = 1u << 3,
};

constexpr std::uint32_t operator|(ExternalSourceBlockFlag lhs,
                                  ExternalSourceBlockFlag rhs) noexcept {
    return static_cast<std::uint32_t>(lhs) | static_cast<std::uint32_t>(rhs);
}

struct ExternalSourceBlockMetadata {
    std::uint64_t source_frame = 0;
    std::uint64_t host_time_ns = 0;
    std::uint32_t flags = static_cast<std::uint32_t>(ExternalSourceBlockFlag::none);
};

struct ExternalSourceReadResult {
    std::uint64_t requested_frames = 0;
    std::uint64_t frames = 0;
    std::uint32_t flags = static_cast<std::uint32_t>(ExternalSourceBlockFlag::none);
};

struct ExternalSourceStats {
    std::uint64_t source_frames = 0;
    std::uint64_t delivered_frames = 0;
    std::uint64_t underrun_frames = 0;
    std::uint64_t overrun_frames = 0;
    std::uint64_t discontinuities = 0;
};

/// Prepared source reader. `pull()` is real-time callable after open/start.
/// Implementations must not allocate, lock, block, throw, or perform I/O there.
class ExternalSourceReader {
  public:
    virtual ~ExternalSourceReader() = default;

    virtual ExternalSourceFormat format() const noexcept = 0;
    virtual ExternalSourceReadResult pull(BufferView<float> destination,
                                          ExternalSourceBlockMetadata& metadata) noexcept = 0;
    virtual ExternalSourceStats stats() const noexcept = 0;
};

using ExternalSourceEventCallback = std::function<void(const ExternalSourceStatus& status)>;

class ExternalSourceSession {
  public:
    virtual ~ExternalSourceSession() = default;

    virtual const ExternalSourceDescriptor& descriptor() const noexcept = 0;
    virtual ExternalSourceStatus status() const noexcept = 0;
    virtual ExternalSourceFormat format() const noexcept = 0;
    virtual runtime::Result<void, ExternalSourceError> start() = 0;
    virtual void stop() noexcept = 0;
    virtual ExternalSourceReader& reader() noexcept = 0;
    /// Called from a control thread. Providers must not invoke this callback
    /// from `pull()`.
    virtual void set_event_callback(ExternalSourceEventCallback callback) = 0;
};

class ExternalSourceProvider {
  public:
    virtual ~ExternalSourceProvider() = default;

    virtual std::string_view provider_id() const noexcept = 0;
    /// Discovery runs on a control thread and may allocate.
    virtual std::vector<ExternalSourceDescriptor> enumerate() = 0;
    /// Opening prepares all storage needed by the real-time reader.
    virtual runtime::Result<std::unique_ptr<ExternalSourceSession>, ExternalSourceError>
    open(const ExternalSourceSelector& selector, const ExternalSourceOpenOptions& options) = 0;
};

} // namespace pulp::audio
