#include "gpu_device_expectation.hpp"

#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace pulp::test {

namespace {

bool env_truthy(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr)
        return false;
    const std::string_view text(value);
    return text == "1" || text == "true" || text == "TRUE" || text == "on" || text == "ON";
}

} // namespace

GpuExpectation decide_gpu_expectation(const GpuDeviceFacts& facts, const GpuExpectationEnv& env) {
    if (env.software_adapter)
        return {false,
                "GPU expected=false (PULP_GPU_SOFTWARE_ADAPTER requests a software adapter)"};
    if (env.gpu_audio_forced)
        return {false, "GPU expected=false (PULP_GPU_AUDIO_FORCE forces the GPU-audio state)"};
    if (!facts.has_device)
        return {false, "GPU expected=false (the OS reports no GPU device)"};
    if (facts.paravirtual && !env.require_adapter)
        return {false, "GPU expected=false (paravirtual, unmeasured); set "
                       "PULP_REQUIRE_GPU_ADAPTER=1 to require it"};
    return {true, "GPU expected=true (" + facts.name + ")"};
}

GpuExpectationEnv read_gpu_expectation_env() {
    GpuExpectationEnv env;
    env.require_adapter = env_truthy("PULP_REQUIRE_GPU_ADAPTER");
    env.software_adapter = env_truthy("PULP_GPU_SOFTWARE_ADAPTER");
    env.gpu_audio_forced = std::getenv("PULP_GPU_AUDIO_FORCE") != nullptr;
    return env;
}

#if !defined(__APPLE__)
GpuDeviceFacts observe_os_gpu_device() {
    return {};
}
#endif

namespace {

const GpuExpectation& process_expectation() {
    static const GpuExpectation decision = [] {
        auto made = decide_gpu_expectation(observe_os_gpu_device(), read_gpu_expectation_env());
        std::fprintf(stderr, "%s\n", made.summary.c_str());
        return made;
    }();
    return decision;
}

} // namespace

bool gpu_device_expected() {
    return process_expectation().expected;
}

const std::string& gpu_expectation_summary() {
    return process_expectation().summary;
}

} // namespace pulp::test
