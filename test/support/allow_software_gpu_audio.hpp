#pragma once

// Include this in a suite that proves GPU audio's kernels, not its choice of
// device. Hosted Linux and Windows have only a software renderer, which GPU
// audio refuses; without this the kernels would be tested on macOS alone.

#include "../../core/gpu_audio/src/detail/gpu_compute_acquisition.hpp"

namespace pulp::test {

inline const bool software_gpu_audio_allowed =
    (gpu_audio::detail::allow_software_device_for_test(true), true);

} // namespace pulp::test
