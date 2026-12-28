#pragma once

#include <pulp/gpu_audio/gpu_a2.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulp::gpu_audio::detail {

using A2Refusal = GpuA2Refusal;

// Least evidence for one cell, per instance, taken at the host's real callback
// rate. One A2 quantum is 128 frames at 48 kHz, so 112,500 quanta are five
// minutes. If none of n independent quanta misses, the true miss rate is below
// 3/n with 95 % confidence: here one in 37,500, or one in 100 s. Quanta are not
// fully independent (heat, other GPU work), so this is a floor and not proof.
// The callback minimum keeps the count honest for large host buffers.
inline constexpr std::uint64_t kA2MinimumPacedQuanta = 112'500;
inline constexpr std::uint64_t kA2MinimumPacedCallbacks = 10'000;
// Time kept free on top of the slowest measured quantum.
inline constexpr std::uint64_t kA2ReservePercent = 20;

// Pulp cannot count the instances in other processes, so fewer than this many
// are admitted only on evidence for this many, together with the single-instance
// cells of the same host rate.
inline constexpr std::uint32_t kA2LeastInstances = 4;

// The first blocks of a new session take several times as long as the rest. The
// node and the measurement both run this many blocks of silence first.
inline constexpr std::uint32_t kA2WarmUpBlocks = 8;

enum class A2RecordKind : std::uint8_t { Lite, Full };

// What was measured, or what is running now. Every field must match.
struct A2CalibrationTarget {
    // Source revision of the running SDK, 40 hex digits. A build from a
    // modified tree is never eligible.
    std::string sdk_revision;
    bool sdk_modified = false;
    std::string dawn_revision;
    // SHA-256 over the A2 shader source and program layout.
    std::string program_sha256;
    std::string hardware_model;
    std::string macos_build;
    std::string gpu_name;
    std::uint64_t gpu_vendor_id = 0;
    // Zero when none is reported, as on Apple Silicon.
    std::uint64_t gpu_device_id = 0;
    std::uint64_t native_device_id = 0;
    bool native_authenticated = false;
    A2RecordKind kind = A2RecordKind::Lite;
    std::uint32_t model_sample_rate = 0;
    std::uint32_t model_block_size = 0;
    std::uint32_t slots = 0;
    friend bool operator==(const A2CalibrationTarget&, const A2CalibrationTarget&) = default;
};

struct A2HostCell {
    std::uint32_t sample_rate = 0;
    std::uint32_t block_size = 0;
    std::uint32_t instances = 0;
    friend bool operator==(const A2HostCell&, const A2HostCell&) = default;
};

struct A2CalibrationCell {
    A2HostCell host;
    std::uint64_t paced_callbacks = 0;
    std::uint64_t paced_quanta = 0; // all instances together
    std::uint64_t worst_us = 0;     // submission to delivery
    bool passed = false;
};

// Immutable once read; the audio thread never touches it.
struct A2CalibrationRecord {
    A2CalibrationTarget target;
    std::vector<A2CalibrationCell> cells;
};

struct A2CalibrationRead {
    std::shared_ptr<const A2CalibrationRecord> record;
    A2Refusal refusal = A2Refusal::NoRecord;
};

// Tests and examples only. Nothing in the product path passes Accept.
enum class A2SyntheticRecords : std::uint8_t { Refuse, Accept };

// Allocates and parses; never call it from the audio thread.
A2CalibrationRead
read_a2_calibration(std::string_view json,
                    A2SyntheticRecords synthetic = A2SyntheticRecords::Refuse) noexcept;

// A macOS update can change GPU drivers and scheduling, so a new build needs a
// new measurement. This is the only place that decides it.
bool same_macos_for_a2(std::string_view measured, std::string_view running) noexcept;

// Host thread, before the first submission. `cell.instances` counts every A2
// instance that will run at once, this one included. `time_available_ns` runs
// from submission to the moment the host callback takes the result; zero means
// that the host stated none. On None, `needed_ns` receives the time that every
// block needs: the slowest measured one plus the reserve.
A2Refusal a2_calibration_refusal(const A2CalibrationRecord* record,
                                 const A2CalibrationTarget& running, const A2HostCell& cell,
                                 std::uint64_t time_available_ns,
                                 std::uint64_t* needed_ns = nullptr) noexcept;

} // namespace pulp::gpu_audio::detail

namespace pulp::gpu_audio {
class GpuA2Calibration {
  public:
    explicit GpuA2Calibration(std::shared_ptr<const detail::A2CalibrationRecord> from) noexcept
        : record(std::move(from)) {}
    const std::shared_ptr<const detail::A2CalibrationRecord> record;
};
} // namespace pulp::gpu_audio
