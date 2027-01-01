add_library(pulp-gpu-audio)
add_library(pulp::gpu-audio ALIAS pulp-gpu-audio)

option(PULP_GPU_AUDIO_SESSIONS "Record local GPU audio diagnostics in preview plug-ins" OFF)
if(PULP_GPU_AUDIO_SESSIONS)
    if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "GPU audio sessions require macOS or Linux")
    endif()
    target_compile_definitions(pulp-runtime PUBLIC PULP_LOG_PREFORMATTED_LINES=1)
    target_sources(pulp-gpu-audio PRIVATE src/gpu_audio_session.cpp)
    target_compile_definitions(pulp-gpu-audio PUBLIC PULP_GPU_AUDIO_SESSIONS=1)
endif()

get_filename_component(_pulp_gpu_audio_render_dir "${CMAKE_CURRENT_SOURCE_DIR}/../render" ABSOLUTE)

target_include_directories(pulp-gpu-audio
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        # Some public GPU-toolkit headers (gpu_stft.hpp, spectral_stack.hpp, ...)
        # use render::GpuCompute, so they #include <pulp/render/gpu_compute.hpp>. Those
        # render headers are Dawn-free (opaque void* device/queue handles), so
        # exposing render's include dir keeps the gpu_audio public headers
        # self-contained even in a GPU-off configure where pulp::gpu-device isn't
        # linked (the transport is still built there). $<INSTALL_INTERFACE:include>
        # already covers render's headers in the installed SDK.
        $<BUILD_INTERFACE:${_pulp_gpu_audio_render_dir}/include>
        $<INSTALL_INTERFACE:include>
)

# The required macOS lane reuses warm CMake trees.  Keep additions/removals in
# this exported public root as configure inputs so the consumption-census facts
# are regenerated when a new SDK header lands, rather than retaining the prior
# header count until an unrelated CMakeLists change occurs.
file(GLOB _pulp_gpu_audio_public_headers CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/pulp/gpu_audio/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/pulp/gpu_audio/*.hpp")

target_sources(pulp-gpu-audio
    PRIVATE
        src/gpu_audio_transport.cpp
        # The force seam and adapter-facts cache; Dawn-free, built everywhere.
        src/gpu_audio_availability.cpp
        src/gpu_convolution_reverb.cpp
        src/gpu_wavenet.cpp
        src/gpu_a2.cpp
        src/gpu_spectral_mask.cpp
        src/gpu_wavenet_realtime_node.cpp
        src/gpu_audio_provider_pool.cpp
        src/gpu_neural_realtime_node.cpp
        src/gpu_neural_model.cpp
        src/detail/wavenet_streaming_backend.cpp
        src/detail/neural_shadow_worker.cpp
        src/detail/realtime_gpu_audio_path.cpp
        src/detail/shared_io_arena.cpp
        src/detail/dawn_submission_tracker.cpp
        src/detail/shared_io_compute_plan.cpp
        src/detail/shared_io_program_session.cpp
        src/detail/shared_io_convolution_executor.cpp
        src/detail/shared_io_transport_bridge.cpp
        src/detail/shared_io_stamped_bridge.cpp
        src/detail/shared_io_convolution_pipeline.cpp
        src/detail/shared_io_convolution_session.cpp
        src/detail/shared_io_trace.cpp
        # Host-memory shared-I/O provider; Dawn-free, built on every platform.
        src/detail/cpu_shared_io_provider.cpp
        # Calibration records decide whether A2 may use the GPU; plain C++.
        src/detail/a2_calibration_record.cpp
        src/detail/a2_cpu_reference.cpp
        src/detail/a2_running_facts.cpp
)

# An A2 calibration is valid only for the exact source it was measured with. The
# stamp is off by default, because it relinks this library after every commit.
# A library without it can never use A2 on the GPU. release-cli.yml turns the
# stamp on for every source that declares this name, also when it builds an older
# tag. If a release needs more from the stamp later, give the option a new name.
option(PULP_GPU_AUDIO_RELEASE_SOURCE_STAMP "Record the source commit in pulp-gpu-audio" OFF)
if(PULP_GPU_AUDIO_RELEASE_SOURCE_STAMP)
    set(_pulp_gpu_audio_stamp "${CMAKE_CURRENT_BINARY_DIR}/source_stamp/a2_source_stamp.inc")
    add_custom_target(pulp-gpu-audio-source-stamp
        COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${PULP_ROOT_DIR}"
            "-DOUTPUT=${_pulp_gpu_audio_stamp}"
            -P "${PULP_ROOT_DIR}/tools/cmake/PulpSourceStamp.cmake"
        BYPRODUCTS "${_pulp_gpu_audio_stamp}"
        VERBATIM)
    add_dependencies(pulp-gpu-audio pulp-gpu-audio-source-stamp)
    target_include_directories(pulp-gpu-audio PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/source_stamp")
    target_compile_definitions(pulp-gpu-audio PRIVATE PULP_GPU_AUDIO_HAS_SOURCE_STAMP=1)
endif()

# In a Vellum-UI tree the GPU device layer is Vellum's provider library, which
# pulp::gpu-device links there (PulpVellumUiInTree.cmake). It exports the wgpu
# C API and gpu-runtime's native Dawn bootstrap, and keeps Dawn's native API
# internal, so the Dawn code here is built against only what it exports.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    target_compile_definitions(pulp-gpu-audio PRIVATE PULP_GPU_AUDIO_DAWN_FROM_PROVIDER=1)
endif()

if(APPLE AND NOT PULP_IOS AND PULP_SKIA_PROVIDES_DAWN)
    # The native observer is private qualification tooling; keep Objective-C++
    # and Metal linkage out of non-Apple and iOS builds.
    target_sources(pulp-gpu-audio PRIVATE src/detail/native_runtime_identity_mac.mm)
    target_link_libraries(pulp-gpu-audio PRIVATE "-framework Metal" "-framework IOKit"
                          "-framework QuartzCore" "-framework CoreFoundation" objc)
else()
    target_sources(pulp-gpu-audio PRIVATE src/detail/native_runtime_identity_stub.cpp)
endif()

target_compile_features(pulp-gpu-audio PUBLIC cxx_std_20)

# Marks the producer capability tuple understood by official SDK provenance.
set(PULP_GPU_AUDIO_CAPABILITY_SCHEMA 1 CACHE INTERNAL
    "GPU-audio installed capability metadata schema" FORCE)

set(PULP_GPU_AUDIO_ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER OFF CACHE BOOL
    "Enable the experimental shared-I/O realtime path inside GpuConvolver")
if(PULP_GPU_AUDIO_ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER)
    if(NOT PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF AND NOT PULP_UI_FROM_VELLUM_IN_TREE)
        message(FATAL_ERROR
            "Experimental shared-I/O convolver requires exact provider proof, or Vellum's authenticated provider")
    endif()
    target_compile_definitions(pulp-gpu-audio PRIVATE
        PULP_GPU_AUDIO_ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER=1)
endif()

# The installed SDK and its release provenance still read these values; the
# Vellum D15 provider they described is retired (the Dawn proc table now has
# one owner, gpu-runtime's coordinator), so they are always empty and false.
# Removing them from the SDK provenance schema is a separate change.
set(PULP_GPU_AUDIO_HAS_VELLUM_D15 FALSE CACHE INTERNAL
    "Retired: the Vellum D15 GPU-audio provider" FORCE)
set(PULP_GPU_AUDIO_VELLUM_RUNTIME_NAME "" CACHE INTERNAL
    "Retired: the Vellum D15 runtime filename" FORCE)
set(PULP_GPU_AUDIO_VELLUM_NOTICE_DIR "" CACHE INTERNAL
    "Retired: the Vellum D15 attribution directory" FORCE)
set(PULP_GPU_AUDIO_VELLUM_D15_RELEASE_ELIGIBLE FALSE CACHE INTERNAL
    "Retired: the Vellum D15 provider's provenance state" FORCE)
set(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO FALSE CACHE INTERNAL
    "Pulp GPU-audio includes the Dawn shared-I/O provider" FORCE)

if(APPLE AND NOT PULP_IOS AND PULP_SKIA_PROVIDES_DAWN)
    set(PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO TRUE CACHE INTERNAL
        "Pulp GPU-audio includes the Dawn shared-I/O provider" FORCE)
    target_sources(pulp-gpu-audio PRIVATE
        src/detail/dawn_shared_io_provider.cpp
        src/detail/dawn_shared_io_a2_program.cpp
        src/detail/dawn_shared_io_wavenet_program.cpp
        src/detail/dawn_wavenet_factory.cpp)
    target_compile_definitions(pulp-gpu-audio PRIVATE PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO=1)
    target_sources(pulp-gpu-audio PRIVATE src/detail/dawn_revision_text.cpp)
    # The provider's WaveNet program runs the same layer kernel as GpuCompute;
    # the WGSL source lives with the render module (wavenet_layer_wgsl.hpp).
    target_include_directories(pulp-gpu-audio PRIVATE "${_pulp_gpu_audio_render_dir}/src")
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        # Dawn, its headers and gpu-runtime's bootstrap all come from Vellum's
        # provider library through pulp::gpu-device. Linking Skia's Dawn or
        # gpu-runtime's static device here would put a second Dawn in the
        # binary, which the one-device check refuses.
        if(NOT PULP_HAS_GPU_RUNTIME)
            message(FATAL_ERROR
                "PULP_UI_FROM_VELLUM_IN_TREE: the Dawn shared-I/O provider needs "
                "gpu-runtime's native Dawn bootstrap, which the Vellum provider exports "
                "only with gpu-runtime")
        endif()
    else()
        target_link_libraries(pulp-gpu-audio PRIVATE skia::skia)
        target_include_directories(pulp-gpu-audio PRIVATE ${SKIA_INCLUDE_DIRS})
        if(PULP_HAS_GPU_RUNTIME)
            # The shared-I/O provider bootstraps Dawn's proc table through
            # gpu-runtime's coordinator, the image's only installer.
            # PULP_GPU_RUNTIME itself arrives through pulp::platform.
            target_link_libraries(pulp-gpu-audio PRIVATE VellumGpuRuntime::Device)
        endif()
    endif()
endif()

# Option combinations GPU audio cannot build, refused at configure
# (PulpGpuAudioProviderIdentity.cmake).
include("${PROJECT_SOURCE_DIR}/tools/cmake/PulpGpuAudioProviderIdentity.cmake")
pulp_gpu_audio_check_option_combinations()

# GPU-agnostic real-time transport: depends only on the audio buffer/ring
# primitives and the lock-free runtime. The public convolver classes are also
# defined in GPU-off builds so examples and SDK consumers can compile the same
# source and observe gpu_available() == false.
find_package(Threads REQUIRED)
target_link_libraries(pulp-gpu-audio
    PUBLIC
        pulp::audio
        pulp::runtime
    PRIVATE
        Threads::Threads
)

# The GPU convolver node uses render::GpuCompute (FFT) + signal::Convolver (CPU
# fallback). GpuCompute is implemented by the GPU device layer, so the GPU path
# links pulp::gpu-device and never reaches the 2D renderer. Without the device
# layer, compile no-render definitions that satisfy the public API and let
# callers fall back cleanly at runtime.
if(TARGET pulp::gpu-device)
    # src/web/web_gpu_convolver.cpp is the submit/collect (never-blocking)
    # counterpart of the GpuConvolver node, written for a single-threaded event
    # loop. It is plain C++ over the GpuCompute interface, so it builds and is
    # unit-tested natively here even though its reason to exist is the browser
    # worker (which compiles the same TU through tools/cmake/PulpGpuWasm.cmake,
    # not through this target).
    target_sources(pulp-gpu-audio PRIVATE
        src/detail/gpu_compute_acquisition.cpp
        src/gpu_convolver.cpp src/gpu_convolver_fallback.cpp src/gpu_multi_convolver.cpp
        src/gpu_stft.cpp
        src/gpu_spectral_freeze.cpp src/gpu_spectral_morph.cpp
        src/spectral_stack.cpp src/web/web_gpu_convolver.cpp)
    # software_adapter.hpp lives with the render module.
    target_include_directories(pulp-gpu-audio PRIVATE "${_pulp_gpu_audio_render_dir}/src")
    target_link_libraries(pulp-gpu-audio PUBLIC pulp::gpu-device pulp::signal)
else()
    target_sources(pulp-gpu-audio PRIVATE src/gpu_convolver_no_render.cpp
        src/gpu_convolver_fallback.cpp)
    target_link_libraries(pulp-gpu-audio PUBLIC pulp::signal)
endif()

# Provider authentication is needed in installed SDK builds even when tests are off.
include("${PROJECT_SOURCE_DIR}/tools/cmake/PulpGpuAudioProviderIdentity.cmake")
pulp_gpu_audio_configure_provider_identity(pulp-gpu-audio)
