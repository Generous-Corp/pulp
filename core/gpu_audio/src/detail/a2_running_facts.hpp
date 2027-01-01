#pragma once

#include "shared_io_a2_spec.hpp"

#include <string>
#include <string_view>

namespace pulp::gpu_audio::detail {

// Facts about this build and this machine that an A2 calibration record must
// match. A fact that cannot be read stays empty, and an empty fact matches no
// record. Host thread only.

struct A2SourceStamp {
    // The commit this library was built from, 40 hex digits. Empty unless the
    // build was configured with PULP_GPU_AUDIO_RELEASE_SOURCE_STAMP.
    std::string_view revision;
    // True as well when the state of the source tree is not known.
    bool modified = true;
};
A2SourceStamp a2_source_stamp() noexcept;

struct A2Machine {
    std::string hardware_model;
    std::string macos_build;
};
// Empty on every system except macOS.
A2Machine a2_machine();

// SHA-256 over the complete shader source for this model shape and the buffer
// layout passed to it. The weights are not part of it. Empty for a refused spec.
std::string a2_program_sha256(const A2ProgramSpec& spec);

} // namespace pulp::gpu_audio::detail
