#pragma once

// GPU audio refuses a software renderer, and hosted Linux and Windows have
// nothing else. A case that proves GPU audio's kernels, not its choice of
// device, puts one of these first; otherwise the kernels would be tested on
// macOS alone.

#include "../../core/gpu_audio/src/detail/gpu_compute_acquisition.hpp"

namespace pulp::test {

/// Lets GPU audio take a software device while it lives.
class ScopedSoftwareGpuAudio {
  public:
    ScopedSoftwareGpuAudio() {
        gpu_audio::detail::allow_software_device_for_test(true);
    }
    ~ScopedSoftwareGpuAudio() {
        gpu_audio::detail::allow_software_device_for_test(before_);
    }
    ScopedSoftwareGpuAudio(const ScopedSoftwareGpuAudio&) = delete;
    ScopedSoftwareGpuAudio& operator=(const ScopedSoftwareGpuAudio&) = delete;

  private:
    const bool before_ = gpu_audio::detail::software_device_allowed_for_test();
};

} // namespace pulp::test
