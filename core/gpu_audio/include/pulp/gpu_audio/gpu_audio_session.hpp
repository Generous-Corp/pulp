#pragma once
#if PULP_GPU_AUDIO_SESSIONS

#include <pulp/gpu_audio/gpu_a2.hpp>
#include <pulp/gpu_audio/gpu_audio_program.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>

namespace pulp::gpu_audio {

class GpuAudioTransport;

/// Supply public display labels only. No file, account or project metadata.
struct GpuAudioSessionInfo {
    std::string_view plugin, version, format, host, host_version;
    std::uint32_t channels = 0;
    GpuAudioProgramKind model = GpuAudioProgramKind::Unknown;
    std::array<std::uint8_t, 32> model_sha256{};
    GpuAudioEngine requested = GpuAudioEngine::Gpu;
    GpuA2Status prepared_a2{};
};

/// Control thread only. Declare after the transport. Stop before preparing
/// or releasing it. Destruction joins the writer. No audio samples are saved.
class GpuAudioSession {
  public:
    GpuAudioSession() noexcept;
    ~GpuAudioSession();
    /// Copies labels before returning. True means the worker started.
    /// Storage is best effort. Unsupported platforms return false.
    bool start(const GpuAudioTransport&, const GpuAudioSessionInfo&) noexcept;
    void stop() noexcept;

  private:
    struct Writer;
    std::unique_ptr<Writer> writer_;
};

} // namespace pulp::gpu_audio
#endif
