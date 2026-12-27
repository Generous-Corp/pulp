#include "a2_running_facts.hpp"

#include "a2_wgsl.hpp"

#include <pulp/runtime/crypto.hpp>

#if defined(PULP_GPU_AUDIO_HAS_SOURCE_STAMP)
#include "a2_source_stamp.inc"
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <sys/sysctl.h>
#endif

namespace pulp::gpu_audio::detail {
namespace {

#if defined(__APPLE__) && TARGET_OS_OSX
std::string system_text(const char* name) {
    std::size_t size = 0;
    if (sysctlbyname(name, nullptr, &size, nullptr, 0) != 0 || size < 2)
        return {};
    std::string value(size, '\0');
    if (sysctlbyname(name, value.data(), &size, nullptr, 0) != 0)
        return {};
    value.resize(value.find('\0') == std::string::npos ? size : value.find('\0'));
    return value;
}
#endif

} // namespace

A2SourceStamp a2_source_stamp() noexcept {
#if defined(PULP_GPU_AUDIO_HAS_SOURCE_STAMP)
    return {.revision = kSourceRevision, .modified = kSourceModified};
#else
    return {};
#endif
}

A2Machine a2_machine() {
#if defined(__APPLE__) && TARGET_OS_OSX
    return {.hardware_model = system_text("hw.model"),
            .macos_build = system_text("kern.osversion")};
#else
    return {};
#endif
}

std::string a2_program_sha256(const A2ProgramSpec& spec) {
    const auto plan = make_a2_shader_plan(spec);
    auto text = a2_shader_source(spec);
    if (!plan || text.empty())
        return {};
    text += "\nlayout";
    for (const auto value : plan->params)
        text += ' ' + std::to_string(value);
    text += ' ' + std::to_string(plan->state_samples);
    return runtime::sha256_hex(text);
}

} // namespace pulp::gpu_audio::detail
