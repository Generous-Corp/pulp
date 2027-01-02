cmake_minimum_required(VERSION 3.24)

# Installed-SDK consumer proof: a tiny CLAP plugin links the public GPU-audio
# transport and compiles a custom node. This deliberately exercises the SDK
# export and plugin helper, not a full product implementation.
if(NOT DEFINED PULP_BUILD_DIR)
    message(FATAL_ERROR "PULP_BUILD_DIR is required")
endif()

# In an SDK whose UI comes from Vellum (a tree built with
# PULP_UI_FROM_VELLUM_IN_TREE), the plug-in gets the default Vellum editor, so
# it links Vellum's provider library and Pulp's GPU audio in one binary. There
# the test also proves one GPU device layer: a probe that links Pulp::view and
# Pulp::gpu-audio defines no gpu_runtime:: or wgpu symbol of its own, loads the
# provider, and creates a GpuCompute through it; a control that links the
# static device directly defines both, so nm can see a second owner.
file(STRINGS "${PULP_BUILD_DIR}/CMakeCache.txt" _mode_line
    REGEX "^PULP_UI_FROM_VELLUM_IN_TREE:[A-Z]+=")
string(REGEX REPLACE "^[^=]*=" "" _mode_value "${_mode_line}")
set(_vellum_ui OFF)
if(_mode_value)
    set(_vellum_ui ON)
endif()

set(_root "${PULP_BUILD_DIR}/gpu-audio-sdk-consumer")
set(_prefix "${_root}/prefix")
set(_build "${_root}/build")
file(REMOVE_RECURSE "${_root}")
file(MAKE_DIRECTORY "${_root}/src")
execute_process(COMMAND "${CMAKE_COMMAND}" --install "${PULP_BUILD_DIR}"
    --prefix "${_prefix}" --config Release
    RESULT_VARIABLE _install_rc)
if(NOT _install_rc EQUAL 0)
    message(FATAL_ERROR "GPU-audio SDK install failed: ${_install_rc}")
endif()
load_cache("${PULP_BUILD_DIR}" READ_WITH_PREFIX expected_ PULP_GPU_AUDIO_SESSIONS)
if(NOT DEFINED expected_PULP_GPU_AUDIO_SESSIONS)
    message(FATAL_ERROR "Missing SDK session mode")
endif()
set(_sessions "${expected_PULP_GPU_AUDIO_SESSIONS}")
if(NM AND NOT CMAKE_HOST_WIN32)
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DNM=${NM}" "-DSESSIONS=${_sessions}"
        "-DARCHIVE=${_prefix}/lib/libpulp-gpu-audio.a"
        -P "${CMAKE_CURRENT_LIST_DIR}/check_gpu_audio_a2_archive.cmake"
        COMMAND_ERROR_IS_FATAL ANY)
endif()

file(WRITE "${_root}/src/consumer.cpp" [=[
#include <pulp/format/processor.hpp>
#include <pulp/gpu_audio/gpu_audio_node.hpp>

namespace {
class ProbeNode final : public pulp::gpu_audio::GpuAudioNode {
public:
    pulp::gpu_audio::GpuAudioNodeDescriptor descriptor() const override {
        pulp::gpu_audio::GpuAudioNodeDescriptor d;
        d.name = "sdk-probe"; d.input_channels = 1; d.output_channels = 1;
        d.block_size = 32; d.sample_rate = 48000; d.latency_blocks = 1;
        d.miss_policy = pulp::gpu_audio::MissPolicy::CpuFallback;
        d.supports_cpu_fallback = true; return d;
    }
    bool prepare() override { return true; }
    bool cpu_fallback_prepared() const noexcept override { return true; }
    void process_block(const pulp::audio::BufferView<const float>& in,
                       pulp::audio::BufferView<float>& out, uint32_t n) override {
        for (uint32_t i = 0; i < n; ++i) out.channel_ptr(0)[i] = in.channel_ptr(0)[i];
    }
    void process_cpu_fallback(const pulp::audio::BufferView<const float>& in,
                              pulp::audio::BufferView<float>& out, uint32_t n) noexcept override {
        for (uint32_t i = 0; i < n; ++i) out.channel_ptr(0)[i] = in.channel_ptr(0)[i];
    }
};

class Consumer final : public pulp::format::Processor {
public:
    pulp::format::PluginDescriptor descriptor() const override {
        return {.name="GpuAudioSdkConsumer", .manufacturer="PulpSmoke",
                .bundle_id="com.pulp.gpu-audio-sdk-consumer", .version="0.1.0",
                .category=pulp::format::PluginCategory::Effect,
                .input_buses={{"In",1}}, .output_buses={{"Out",1}}};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override { node_.prepare(); }
    void process(pulp::audio::BufferView<float>& out,
                 const pulp::audio::BufferView<const float>& in,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        for (size_t i=0; i<out.num_samples(); ++i) out.channel_ptr(0)[i]=in.channel_ptr(0)[i];
    }
private: ProbeNode node_;
};
}
std::unique_ptr<pulp::format::Processor> create_consumer() {
    return std::make_unique<Consumer>();
}
]=])

file(WRITE "${_root}/src/lifecycle_probe.cpp" [=[
#include <pulp/audio/buffer.hpp>
#include <pulp/gpu_audio/gpu_audio_capability.hpp>
#include <pulp/gpu_audio/gpu_audio_node.hpp>
#include <pulp/gpu_audio/gpu_audio_status.hpp>
#include <pulp/gpu_audio/gpu_audio_transport.hpp>
#include <algorithm>
#include <cstdint>

using namespace pulp::gpu_audio;
using pulp::audio::Buffer;
using pulp::audio::BufferView;

class ProbeNode final : public GpuAudioNode {
public:
    GpuAudioNodeDescriptor descriptor() const override {
        return {.name = "sdk-lifecycle-probe", .input_channels = 1,
                .output_channels = 1, .block_size = 32, .sample_rate = 48000,
                .latency_blocks = 2, .miss_policy = MissPolicy::CpuFallback,
                .supports_cpu_fallback = true};
    }
    bool prepare() override { return true; }
    bool cpu_fallback_prepared() const noexcept override { return true; }
    void process_block(const BufferView<const float>& in, BufferView<float>& out,
                       std::uint32_t n) override {
        ++gpu_calls;
        for (std::uint32_t i = 0; i < n; ++i) out.channel_ptr(0)[i] = in.channel_ptr(0)[i] * 2.0f;
    }
    void process_cpu_fallback(const BufferView<const float>& in, BufferView<float>& out,
                              std::uint32_t n) noexcept override {
        ++fallback_calls;
        for (std::uint32_t i = 0; i < n; ++i) out.channel_ptr(0)[i] = -in.channel_ptr(0)[i];
    }
    std::uint32_t gpu_calls = 0;
    std::uint32_t fallback_calls = 0;
};

int main() {
    ProbeNode node;
    GpuAudioTransport transport;
#ifndef EXPECT_SESSIONS
#error Missing expected SDK session mode
#elif EXPECT_SESSIONS
#if PULP_GPU_AUDIO_SESSIONS != 1 || PULP_LOG_PREFORMATTED_LINES != 1
#error Missing preview SDK definitions
#endif
    GpuAudioSession session;
    session.stop();
#elif defined(PULP_GPU_AUDIO_SESSIONS) || defined(PULP_LOG_PREFORMATTED_LINES)
#error Unexpected preview SDK definitions
#endif
    if (!node.prepare() || !transport.prepare(&node, {.ring_blocks = 8})) return 10;
    const auto report = transport.capability_report();
    if (report.path != GpuAudioExecutionPath::Staged ||
        report.provider != GpuAudioProvider::Unknown ||
        report.eligibility != GpuAudioEligibility::Eligible ||
        report.fallback_policy != MissPolicy::CpuFallback ||
        report.prepared_latency_blocks != 2 ||
        report.prepared_lead_blocks != 0 || !report.prepared ||
        !report.fallback_available || !report.diagnostics_available) return 11;
    const auto status = transport.status_snapshot();
    // The installed status contract must not infer GPU execution from a
    // generic staged node whose provider identity is unknown.
    if (status.schema_version != GpuAudioStatus::kSchemaVersion ||
        status.requested_engine != GpuAudioEngine::Unknown ||
        status.selected_engine != GpuAudioEngine::Unknown ||
        status.provider_state != GpuAudioProviderState::Degraded ||
        status.provider != GpuAudioProvider::Unknown ||
        status.sample_rate != 48000 || status.block_size != 32 ||
        status.latency_samples != 64 ||
        status.fallback_policy != MissPolicy::CpuFallback ||
        !status.fallback_available || !status.diagnostics_available) return 16;
    Buffer<float> input(1, 32), output(1, 32);
    for (std::uint32_t block = 1; block <= 4; ++block) {
        std::fill(input.channel(0).begin(), input.channel(0).end(), static_cast<float>(block));
        auto in = static_cast<const Buffer<float>&>(input).view();
        auto out = output.view();
        transport.process(in, out, 32);
        transport.pump();
        if (block > 2 && output.channel(0)[0] != static_cast<float>((block - 2) * 2)) return 12;
    }
    if (transport.stats().miss_blocks != 0 || node.gpu_calls != 4) return 13;
    // Start a fresh, caller-pumped transport so the fallback assertion cannot
    // consume a wet block left queued by the lifecycle loop above. With two
    // latency-prime blocks, the third process without pump() must miss.
    transport.release();
    if (!node.prepare() || !transport.prepare(&node, {.ring_blocks = 8})) return 14;
    std::fill(input.channel(0).begin(), input.channel(0).end(), 3.0f);
    auto in = static_cast<const Buffer<float>&>(input).view();
    auto out = output.view();
    transport.process(in, out, 32);
    transport.process(in, out, 32);
    transport.process(in, out, 32);
    if (output.channel(0)[0] != -3.0f || transport.stats().miss_blocks != 1 ||
        node.fallback_calls == 0) return 15;
    return 0;
}
]=])

# Names both halves of the device layer, a gpu_runtime:: entry point and the
# wgpu C API, and reports which image the wgpu entry point resolved to: a second
# Dawn linked ahead of the provider would win it without defining any
# gpu_runtime:: symbol. Then creates a GpuCompute and, where the host has a GPU,
# runs one dispatch on a real device and checks its result.
file(WRITE "${_root}/src/device_probe.cpp" [=[
#include <gpu_runtime/dawn_native_bootstrap.hpp>
#include <gpu_runtime/gpu_compute.hpp>
#include <dlfcn.h>
#include <string>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#if !defined(PROBE_STATIC_CONTROL)
#include <pulp/gpu_audio/gpu_audio_transport.hpp>
#endif
extern "C" void wgpuAdapterAddRef(void*);
extern "C" void* wgpuCreateInstance(const void*);
int main(int argc, char**) {
    if (argc > 99) wgpuAdapterAddRef(nullptr);
#if !defined(PROBE_STATIC_CONTROL)
    pulp::gpu_audio::GpuAudioTransport transport;
#endif
    Dl_info info{};
    if (!dladdr(reinterpret_cast<const void*>(&wgpuCreateInstance), &info) || !info.dli_fname)
        return 21;
    std::printf("wgpuCreateInstance from %s\n", info.dli_fname);
    // A host registers Dawn's bootstrap before any device exists; a standalone
    // process does it itself. A refused registration is a provider fault, not
    // missing hardware.
    std::string bootstrap_error;
    if (!gpu_runtime::register_native_dawn_bootstrap({}, &bootstrap_error)) {
        std::printf("bootstrap refused: %s\n", bootstrap_error.c_str());
        return 24;
    }
    auto compute = gpu_runtime::GpuCompute::create();
    if (!compute) return 20;
    std::puts("gpu-compute created");
    const bool device = compute->initialize_standalone();
    std::printf("standalone device=%d\n", device ? 1 : 0);
    // A lane that promises a GPU adapter (PULP_REQUIRE_GPU_ADAPTER=1) must run
    // the dispatch; elsewhere no device means no hardware.
    const char* promised = std::getenv("PULP_REQUIRE_GPU_ADAPTER");
    if (!device && promised && promised[0] == '1') return 25;
    if (device) {
        const float pairs[8] = {3, 4, 0, 1, 6, 8, 0, 0};
        float magnitudes[4] = {};
        if (!compute->compute_magnitude(pairs, magnitudes, 4)) return 22;
        std::printf("magnitudes %g %g %g %g\n", magnitudes[0], magnitudes[1],
                    magnitudes[2], magnitudes[3]);
        const float expected[4] = {5, 1, 10, 0};
        for (int i = 0; i < 4; ++i)
            if (!std::isfinite(magnitudes[i]) || !(std::fabs(magnitudes[i] - expected[i]) <= 1e-3f))
                return 23;
    }
    return 0;
}
]=])

file(WRITE "${_root}/clap_entry.cpp" [=[
#include <pulp/format/clap_entry.hpp>
#include <pulp/format/processor.hpp>
#include <memory>
std::unique_ptr<pulp::format::Processor> create_consumer();
PULP_CLAP_PLUGIN(create_consumer)
]=])

file(WRITE "${_root}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(GpuAudioSdkConsumer LANGUAGES CXX)
find_package(Pulp CONFIG REQUIRED)
if(NOT TARGET Pulp::gpu-audio)
  message(FATAL_ERROR "installed SDK does not export Pulp::gpu-audio")
endif()
if(NOT DEFINED PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
  message(FATAL_ERROR
    "installed SDK does not export PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO")
endif()
pulp_add_plugin(GpuAudioSdkConsumer FORMATS CLAP SOURCES src/consumer.cpp
  PROCESSOR_FACTORY create_consumer PLUGIN_NAME "GpuAudioSdkConsumer"
  MANUFACTURER "PulpSmoke" BUNDLE_ID "com.pulp.gpu-audio-sdk-consumer"
  VERSION "0.1.0" CATEGORY Effect PLUGIN_CODE "GAsc" MANUFACTURER_CODE "Pulp")
target_link_libraries(GpuAudioSdkConsumer_Core PUBLIC Pulp::gpu-audio)
add_executable(GpuAudioSdkLifecycleProbe src/lifecycle_probe.cpp)
target_link_libraries(GpuAudioSdkLifecycleProbe PRIVATE Pulp::gpu-audio)
target_compile_definitions(GpuAudioSdkLifecycleProbe PRIVATE EXPECT_SESSIONS=$<BOOL:${EXPECT_SESSIONS}>)
if((PULP_SDK_UI_FROM_VELLUM AND NOT EXPECT_VELLUM_UI) OR (EXPECT_VELLUM_UI AND NOT PULP_SDK_UI_FROM_VELLUM))
  message(FATAL_ERROR "PULP_SDK_UI_FROM_VELLUM is '${PULP_SDK_UI_FROM_VELLUM}', but the "
    "tree was built with PULP_UI_FROM_VELLUM_IN_TREE=${EXPECT_VELLUM_UI}")
endif()
if(EXPECT_VELLUM_UI)
  add_executable(GpuAudioSdkDeviceProbe src/device_probe.cpp)
  target_link_libraries(GpuAudioSdkDeviceProbe PRIVATE Pulp::view Pulp::gpu-audio)
  if(NOT TARGET VellumGpuRuntime::Device)
    message(FATAL_ERROR "the control needs VellumGpuRuntime::Device, which this SDK does not load")
  endif()
  add_executable(GpuAudioSdkStaticDeviceControl src/device_probe.cpp)
  target_compile_definitions(GpuAudioSdkStaticDeviceControl PRIVATE PROBE_STATIC_CONTROL=1)
  target_link_libraries(GpuAudioSdkStaticDeviceControl PRIVATE VellumGpuRuntime::Device)
endif()
]=])
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_root}" -B "${_build}"
    -DCMAKE_PREFIX_PATH=${_prefix} -DPulp_DIR=${_prefix}/lib/cmake/Pulp
    -DEXPECT_SESSIONS=${_sessions}
    -DEXPECT_VELLUM_UI=${_vellum_ui}
    -DCMAKE_BUILD_TYPE=Release RESULT_VARIABLE _configure_rc
    OUTPUT_VARIABLE _configure_out ERROR_VARIABLE _configure_err)
if(NOT _configure_rc EQUAL 0)
    message(FATAL_ERROR "GPU-audio SDK consumer configure failed:\n${_configure_out}\n${_configure_err}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_build}" --config Release
    --target GpuAudioSdkConsumer_CLAP --parallel 2 RESULT_VARIABLE _build_rc
    OUTPUT_VARIABLE _build_out ERROR_VARIABLE _build_err)
if(NOT _build_rc EQUAL 0)
    message(FATAL_ERROR "GPU-audio SDK consumer build failed:\n${_build_out}\n${_build_err}")
endif()
message(STATUS "Installed GPU-audio SDK consumer CLAP built successfully")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_build}" --config Release
    --target GpuAudioSdkLifecycleProbe --parallel 2 RESULT_VARIABLE _probe_build_rc
    OUTPUT_VARIABLE _probe_build_out ERROR_VARIABLE _probe_build_err)
if(NOT _probe_build_rc EQUAL 0)
    message(FATAL_ERROR "GPU-audio SDK lifecycle probe build failed:\n${_probe_build_out}\n${_probe_build_err}")
endif()
set(_probe_executable "${_build}/GpuAudioSdkLifecycleProbe")
if(NOT EXISTS "${_probe_executable}")
    set(_probe_executable "${_build}/Release/GpuAudioSdkLifecycleProbe")
endif()
if(NOT EXISTS "${_probe_executable}")
    message(FATAL_ERROR "GPU-audio SDK lifecycle probe executable is missing")
endif()
execute_process(COMMAND "${_probe_executable}"
    RESULT_VARIABLE _probe_run_rc OUTPUT_VARIABLE _probe_run_out ERROR_VARIABLE _probe_run_err)
if(NOT _probe_run_rc EQUAL 0)
    message(FATAL_ERROR "GPU-audio SDK lifecycle probe failed (${_probe_run_rc}):\n${_probe_run_out}\n${_probe_run_err}")
endif()
message(STATUS "Installed GPU-audio SDK lifecycle and fallback probe passed")

if(NOT _vellum_ui)
    return()
endif()

# One GPU device layer in the Vellum-UI SDK.
find_program(_nm nm)
find_program(_otool otool)
if(NOT _nm OR NOT _otool)
    message(FATAL_ERROR "the one-device check needs nm and otool")
endif()
foreach(_target GpuAudioSdkDeviceProbe GpuAudioSdkStaticDeviceControl)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_build}" --config Release
        --target ${_target} --parallel 2 RESULT_VARIABLE _rc
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "${_target} build failed:\n${_out}\n${_err}")
    endif()
endforeach()
# Counts the gpu_runtime::, wgpu and Dawn native symbols `file` defines. Dawn
# is counted on its own because a static Skia carries a Dawn that defines no
# gpu_runtime:: symbol.
function(_gpu_owned file out_runtime out_wgpu out_dawn)
    if(NOT EXISTS "${file}")
        message(FATAL_ERROR "${file} was not built")
    endif()
    execute_process(COMMAND "${_nm}" -U -C "${file}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _syms ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "nm failed on ${file}: ${_err}")
    endif()
    string(REGEX MATCHALL "\n[0-9a-f]+ [A-Za-z] gpu_runtime::" _runtime "\n${_syms}")
    string(REGEX MATCHALL "\n[0-9a-f]+ [A-Za-z] _?wgpu[A-Z]" _wgpu "\n${_syms}")
    string(REGEX MATCHALL "\n[0-9a-f]+ [A-Za-z] dawn::native::" _dawn "\n${_syms}")
    list(LENGTH _runtime _n_runtime)
    list(LENGTH _wgpu _n_wgpu)
    list(LENGTH _dawn _n_dawn)
    set(${out_runtime} ${_n_runtime} PARENT_SCOPE)
    set(${out_wgpu} ${_n_wgpu} PARENT_SCOPE)
    set(${out_dawn} ${_n_dawn} PARENT_SCOPE)
endfunction()
# Single-config generators put the executables in the build directory,
# multi-config ones in a Release subdirectory, as for the lifecycle probe.
function(_built_path name out)
    foreach(_candidate "${_build}/${name}" "${_build}/Release/${name}")
        if(EXISTS "${_candidate}")
            set(${out} "${_candidate}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    message(FATAL_ERROR "${name} was not built under ${_build}")
endfunction()
_built_path(GpuAudioSdkDeviceProbe _probe)
_built_path(GpuAudioSdkStaticDeviceControl _control)
# The bundle also carries the Vellum libraries it loads; the plug-in is the
# executable named after it.
_built_path(CLAP/GpuAudioSdkConsumer.clap/Contents/MacOS/GpuAudioSdkConsumer _clap_binary)
_gpu_owned("${_probe}" _probe_runtime _probe_wgpu _probe_dawn)
_gpu_owned("${_clap_binary}" _clap_runtime _clap_wgpu _clap_dawn)
_gpu_owned("${_control}" _control_runtime _control_wgpu _control_dawn)
message(STATUS "one-device: probe defines gpu_runtime=${_probe_runtime} wgpu=${_probe_wgpu} "
    "dawn=${_probe_dawn}; plug-in gpu_runtime=${_clap_runtime} wgpu=${_clap_wgpu} dawn=${_clap_dawn}; "
    "static control gpu_runtime=${_control_runtime} wgpu=${_control_wgpu} dawn=${_control_dawn}")
# Control: the same count on a binary that holds the static device must see it.
if(_control_runtime EQUAL 0 OR _control_wgpu EQUAL 0 OR _control_dawn EQUAL 0)
    message(FATAL_ERROR "the static-device control defines no gpu_runtime::, wgpu or Dawn symbol, "
        "so nm cannot see a second owner here")
endif()
# The probe must reference both halves, so zero defined means resolved from the
# provider rather than never linked.
execute_process(COMMAND "${_nm}" -u -C "${_probe}" OUTPUT_VARIABLE _undefined)
if(NOT _undefined MATCHES "gpu_runtime::GpuCompute::create" OR NOT _undefined MATCHES "_?wgpuAdapterAddRef")
    message(FATAL_ERROR "the probe does not reference the device layer:\n${_undefined}")
endif()
if(NOT _probe_runtime EQUAL 0 OR NOT _probe_wgpu EQUAL 0
        OR NOT _probe_dawn EQUAL 0
        OR NOT _clap_runtime EQUAL 0 OR NOT _clap_wgpu EQUAL 0 OR NOT _clap_dawn EQUAL 0)
    message(FATAL_ERROR "a binary with the Vellum UI and GPU audio defines its own "
        "gpu_runtime::, wgpu or Dawn symbols beside the provider's")
endif()
foreach(_binary "${_probe}" "${_clap_binary}")
    execute_process(COMMAND "${_otool}" -L "${_binary}" OUTPUT_VARIABLE _libs)
    if(NOT _libs MATCHES "libvellum-skia-dawn-provider-")
        message(FATAL_ERROR "${_binary} does not load Vellum's provider library:\n${_libs}")
    endif()
endforeach()
# Which image the wgpu entry point resolved to. The control must resolve it in
# itself (the static device it links), so the probe's answer is a reading,
# not a default.
execute_process(COMMAND "${_control}" RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0 OR NOT _out MATCHES "wgpuCreateInstance from ([^\n]+)")
    message(FATAL_ERROR "the static-device control did not report its wgpu entry point (${_rc}):\n${_out}${_err}")
endif()
get_filename_component(_control_image "${CMAKE_MATCH_1}" NAME)
if(NOT _control_image STREQUAL "GpuAudioSdkStaticDeviceControl")
    message(FATAL_ERROR "the static-device control resolved wgpuCreateInstance from ${CMAKE_MATCH_1}, not itself")
endif()
execute_process(COMMAND "${_probe}" RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
message(STATUS "one-device probe:\n${_out}")
if(NOT _rc EQUAL 0 OR NOT _out MATCHES "gpu-compute created")
    message(FATAL_ERROR "the probe could not create a GpuCompute or run its dispatch through the provider (${_rc}):\n${_out}${_err}")
endif()
if(NOT _out MATCHES "wgpuCreateInstance from [^\n]*libvellum-skia-dawn-provider-")
    message(FATAL_ERROR "the probe's wgpuCreateInstance does not resolve to Vellum's provider library:\n${_out}")
endif()
if(_out MATCHES "standalone device=1")
    message(STATUS "one-device: a dispatch ran on a real device through the provider")
else()
    message(STATUS "one-device: no GPU device on this host; the dispatch was not run")
endif()
message(STATUS "one-device: the Vellum UI and GPU audio share the provider's device layer")

# The installed CLI links the device layer too, so it loads the provider. Every
# @rpath library it loads must resolve inside the prefix through its own
# @executable_path rpaths, with no absolute (build-tree) rpath, so a relocated
# prefix still launches.
set(_cli "${_prefix}/bin/pulp-cpp")
if(NOT EXISTS "${_cli}")
    message(FATAL_ERROR "the installed SDK has no bin/pulp-cpp")
endif()
execute_process(COMMAND "${_otool}" -l "${_cli}" OUTPUT_VARIABLE _load_commands)
string(REGEX MATCHALL "path ([^ \n]+) \\(offset" _rpath_lines "${_load_commands}")
set(_cli_rpaths "")
foreach(_line IN LISTS _rpath_lines)
    string(REGEX REPLACE "^path ([^ ]+) \\(offset$" "\\1" _rpath "${_line}")
    if(NOT _rpath MATCHES "^@executable_path/")
        message(FATAL_ERROR "installed pulp-cpp has an rpath not relative to itself: ${_rpath}")
    endif()
    string(REPLACE "@executable_path" "${_prefix}/bin" _rpath "${_rpath}")
    list(APPEND _cli_rpaths "${_rpath}")
endforeach()
execute_process(COMMAND "${_otool}" -L "${_cli}" OUTPUT_VARIABLE _cli_libs)
string(REGEX MATCHALL "@rpath/[^ ]+" _cli_rpath_libs "${_cli_libs}")
if(NOT _cli_rpath_libs MATCHES "libvellum-skia-dawn-provider-")
    message(FATAL_ERROR "installed pulp-cpp does not load Vellum's provider library:\n${_cli_libs}")
endif()
foreach(_lib IN LISTS _cli_rpath_libs)
    string(REPLACE "@rpath/" "" _name "${_lib}")
    set(_found FALSE)
    foreach(_dir IN LISTS _cli_rpaths)
        if(EXISTS "${_dir}/${_name}")
            set(_found TRUE)
        endif()
    endforeach()
    if(NOT _found)
        message(FATAL_ERROR "installed pulp-cpp loads ${_lib}, which none of its rpaths "
            "(${_cli_rpaths}) finds inside the prefix")
    endif()
endforeach()
message(STATUS "one-device: installed pulp-cpp resolves its @rpath libraries inside the prefix")

# The staged SDK is the bulk of the fixture and a Debug one is large. Drop it
# once the proof has passed; a failed run stops above and keeps it.
file(REMOVE_RECURSE "${_prefix}")
