#pragma once

// Whether a GPU test may skip for lack of a GPU.
//
// Pulp's GPU tests used to decide that a host has no GPU by asking Pulp's own
// GPU stack, so a stack that failed to start (for example a Dawn proc table
// nobody installed) read as "no GPU" and the tests skipped green. The answer
// here comes from the operating system instead: on macOS, Metal's view of the
// machine. When it reports a device the GPU stack should reach, a GPU test that
// cannot get a device fails with its reason; only a host without one skips.
//
// A virtual machine's paravirtual Metal device does not count unless the lane
// says it has a working adapter (PULP_REQUIRE_GPU_ADAPTER=1): whether Dawn gets
// an adapter there has not been measured (docs/guides/local-ci.md, "Whether the
// gate has a GPU is observed, not assumed"). A requested software adapter
// (PULP_GPU_SOFTWARE_ADAPTER) or a forced GPU-audio state (PULP_GPU_AUDIO_FORCE)
// is an explicit no-GPU run. Off macOS nothing is expected, as before.

#include <catch2/catch_test_macros.hpp>

#include <string>

namespace pulp::test {

/// What the operating system reports about the machine's GPU.
struct GpuDeviceFacts {
    bool has_device = false;
    std::string name;
    bool paravirtual = false;
};

/// The environment's GPU switches.
struct GpuExpectationEnv {
    bool require_adapter = false;  // PULP_REQUIRE_GPU_ADAPTER=1
    bool software_adapter = false; // PULP_GPU_SOFTWARE_ADAPTER truthy
    bool gpu_audio_forced = false; // PULP_GPU_AUDIO_FORCE set
};

struct GpuExpectation {
    bool expected = false;
    /// One line naming the decision and its reason, for the test log.
    std::string summary;
};

/// The decision table, without observing anything.
GpuExpectation decide_gpu_expectation(const GpuDeviceFacts& facts, const GpuExpectationEnv& env);

/// The operating system's GPU, from Metal on macOS; no device elsewhere.
GpuDeviceFacts observe_os_gpu_device();

/// The GPU switches in this process's environment.
GpuExpectationEnv read_gpu_expectation_env();

/// The decision for this process, computed once and printed once to stderr.
bool gpu_device_expected();

/// The decision's one-line summary, e.g. "GPU expected=true (Apple M5 Max)" or
/// "GPU expected=false (paravirtual, unmeasured); ...".
const std::string& gpu_expectation_summary();

/// Ends the current test when a GPU device could not be obtained: it fails
/// with `why` when the operating system reports a device the GPU stack should
/// reach, and skips otherwise.
inline void gpu_unavailable(const std::string& why) {
    if (gpu_device_expected())
        FAIL(gpu_expectation_summary() << ", but " << why);
    SKIP(why << " [" << gpu_expectation_summary() << "]");
}

} // namespace pulp::test
