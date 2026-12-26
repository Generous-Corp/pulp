include("${PULP_ROOT_DIR}/tools/cmake/PulpGpuNeutralSources.cmake")

set(_gpu_neutral_sources
    src/gpu_compute.cpp
    include/pulp/render/gpu_compute.hpp
    src/gpu_proc_installer.cpp
    include/pulp/render/gpu_proc_installer.hpp
    src/gpu_proc_installer_native.cpp
    src/gpu_compute_pool.hpp
    src/gpu_diagnostics.cpp
    src/gpu_pass.cpp
    src/gpu_pass_internal.hpp
)
pulp_check_gpu_neutral_sources("${CMAKE_CURRENT_LIST_DIR}" ${_gpu_neutral_sources})
unset(_gpu_neutral_sources)

if(PULP_BUILD_TESTS)
    add_test(
        NAME pulp.render-gpu-neutral-source-scan
        COMMAND "${CMAKE_COMMAND}"
            -DPULP_ROOT_DIR=${PULP_ROOT_DIR}
            -DTEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}
            -P "${PULP_ROOT_DIR}/test/cmake/render_gpu_neutral_sources_tests.cmake")
    set_tests_properties(pulp.render-gpu-neutral-source-scan PROPERTIES
        LABELS "render;gpu-device")
endif()

# The GPU device layer sits below the 2D renderer as two targets.
#
#   pulp-gpu-device-api  INTERFACE. The seven device headers (gpu_surface,
#                        gpu_compute, gpu_diagnostics, gpu_proc_installer,
#                        gpu_startup_report, gpu_render_time,
#                        bench/perf_counters). They expose
#                        opaque handles only, so this target names no Dawn,
#                        WebGPU or Skia dependency and no Pulp module.
#   pulp-gpu-device      The device implementation: the Dawn surface and
#                        compute TUs, GPU diagnostics, the startup report and
#                        the Apple Metal-layer helpers. It links the same
#                        Skia/Dawn and webgpu providers as pulp-render, but
#                        PRIVATE (native Dawn is libdawn_combined inside
#                        skia::skia; FindSkia defines no skia::dawn target).
#
# pulp-render links the API PUBLIC and the implementation PRIVATE, so every
# existing pulp::render consumer keeps the same headers, definitions and
# linked objects. pulp-gpu-audio links pulp::gpu-device directly and no longer
# reaches the 2D renderer. The headers stay in this include directory, so
# `#include <pulp/render/gpu_compute.hpp>` is unchanged for every consumer.
# Which headers belong to the API is checked by gpu-device-link-closure
# (test/cmake/render_gpu_device_closure_tests.cmake).
add_library(pulp-gpu-device-api INTERFACE)
add_library(pulp::gpu-device-api ALIAS pulp-gpu-device-api)
target_include_directories(pulp-gpu-device-api
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_compile_features(pulp-gpu-device-api INTERFACE cxx_std_20)

add_library(pulp-gpu-device)
add_library(pulp::gpu-device ALIAS pulp-gpu-device)
target_compile_definitions(pulp-gpu-device PRIVATE
    GPU_SOFTWARE_ADAPTER_ENV="PULP_GPU_SOFTWARE_ADAPTER"
    GPU_LOG_BRIDGE_ENV="PULP_GPU_LOG_BRIDGE")
if(PULP_HAS_GPU_RUNTIME)
    # ELF uses the C symbol directly; Darwin decorates it with an underscore.
    set(_pulp_gpu_anchor_prefix "_")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(_pulp_gpu_anchor_prefix "")
    endif()
    # macOS: the device layer is gpu-runtime's (tools/cmake/PulpGpuRuntime.cmake).
    # The Pulp headers forward to it under PULP_GPU_RUNTIME, so a pulp::render
    # GpuSurface is a gpu_runtime::GpuSurface, and the image has one Dawn
    # proc-table coordinator for rendering and GPU audio alike. This library
    # keeps only the hooks that route gpu-runtime's log, trace, environment and
    # Skia log bridge into Pulp; its anchor is named on the link line so every
    # consumer loads them.
    target_link_libraries(pulp-gpu-device-api INTERFACE VellumGpuRuntime::DeviceApi)
    target_compile_definitions(pulp-gpu-device-api INTERFACE PULP_GPU_RUNTIME=1 GPU_RUNTIME=1)
    # render_observer.cpp is the development-only observer design_ir_observe uses.
    target_sources(pulp-gpu-device PRIVATE src/render_observer.cpp)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        # The UI comes from Vellum, whose provider library carries gpu-runtime
        # and Dawn and exports the gpu_runtime:: API and the wgpu C API. The
        # device layer is that copy, so a binary with a Vellum editor and GPU
        # audio holds one device; the integration that serves the UI names
        # links it here (PulpVellumUiInTree.cmake), since core names no Vellum
        # target. gpu-runtime is pinned to the same build as the provider's
        # (pulp.lock), so these headers describe its ABI. The provider installs
        # its own log, trace and Skia log hooks; Pulp's would replace them, so
        # they are not built here.
        target_link_libraries(pulp-gpu-device
            PUBLIC pulp::gpu-device-api
            PRIVATE pulp::runtime
        )
        # The provider leaves Dawn's proc table to its host. As it loads, the
        # device layer registers the provider's native bootstrap, which keeps no
        # pointer into the loading image, so an app, offline render or plug-in
        # with no editor open gets a device and an unloaded plug-in leaves
        # nothing behind. Its anchor is named on the link line so every consumer
        # loads it.
        target_sources(pulp-gpu-device PRIVATE src/gpu_provider_dawn_bootstrap.cpp)
        target_link_options(pulp-gpu-device INTERFACE
            "LINKER:-u,${_pulp_gpu_anchor_prefix}pulp_gpu_provider_dawn_bootstrap_anchor")
    else()
        target_sources(pulp-gpu-device PRIVATE src/gpu_runtime_hooks.cpp)
        target_link_libraries(pulp-gpu-device
            PUBLIC pulp::gpu-device-api VellumGpuRuntime::Device
            PRIVATE pulp::runtime VellumGpuRuntime::SkiaLogBridge
        )
        target_link_options(pulp-gpu-device INTERFACE "LINKER:-u,${_pulp_gpu_anchor_prefix}pulp_gpu_runtime_hooks_anchor")
    endif()
    unset(_pulp_gpu_anchor_prefix)
else()
    target_sources(pulp-gpu-device PRIVATE
        src/gpu_diagnostics.cpp
        src/gpu_proc_installer.cpp
        src/gpu_proc_installer_native.cpp
        src/gpu_startup_report.cpp
        src/gpu_surface_dawn.cpp
        src/render_observer.cpp
        src/gpu_compute.cpp
    )
    target_link_libraries(pulp-gpu-device
        PUBLIC pulp::gpu-device-api
        PRIVATE pulp::runtime
    )
endif()

# Who installs Dawn's process-global proc table. OFF (Pulp's default): Pulp
# installs Dawn's native procs once, on first use. ON: an embedding host owns
# the table, Pulp compiles no proc-table setter, and every GpuSurface or
# GpuCompute creation fails until the host registers an installer with
# pulp::render::set_dawn_proc_installer(). The source list is the same either
# way; only this definition differs.
option(PULP_DAWN_PROCS_HOST_OWNED
    "An embedding host owns Dawn's proc table; Pulp never installs it" OFF)
if(PULP_DAWN_PROCS_HOST_OWNED)
    target_compile_definitions(pulp-gpu-device PRIVATE
        PULP_DAWN_PROCS_HOST_OWNED=1 GPU_DAWN_PROCS_HOST_OWNED=1)
endif()

# Apple Metal surface helpers for Dawn rendering (gpu-runtime carries its own)
if(PULP_HAS_GPU_RUNTIME)
elseif(PULP_MACOS OR (APPLE AND NOT PULP_IOS))
    target_sources(pulp-gpu-device PRIVATE
        src/metal_surface_mac.mm
    )
    target_link_libraries(pulp-gpu-device PRIVATE
        "-framework Cocoa"
        "-framework Metal"
        "-framework QuartzCore"
    )
elseif(PULP_IOS)
    target_sources(pulp-gpu-device PRIVATE
        src/metal_surface_ios.mm
    )
    target_link_libraries(pulp-gpu-device PRIVATE
        "-framework UIKit"
        "-framework Metal"
        "-framework QuartzCore"
    )
endif()

include("${PULP_ROOT_DIR}/tools/cmake/PulpWgslShaders.cmake")

# The WGSL compile helper and the build-time validator behind
# pulp_add_wgsl_shaders() are Pulp-kept tooling, not renderer code. They come
# after the device layer, which the validator links, and before pulp-render,
# whose shaders it validates.
add_subdirectory("${PULP_ROOT_DIR}/tools/wgsl" "${CMAKE_CURRENT_BINARY_DIR}/wgsl")

# pulp-render is the 2D renderer (surfaces, the render loop, GPU passes, the 3D
# renderer). The in-tree Vellum UI mode serves pulp::render from Vellum, so it
# leaves this half out and keeps the device layer above, which the GPU audio
# code and the compute and diagnostics tools link directly.
if(NOT PULP_UI_FROM_VELLUM_IN_TREE)
add_library(pulp-render)
add_library(pulp::render ALIAS pulp-render)

target_include_directories(pulp-render
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_sources(pulp-render PRIVATE
    src/gpu_capabilities.cpp
    src/gpu_pass.cpp
    src/headless_surface.cpp
    src/skia_surface.cpp
    src/skp_capture.cpp
    src/render_loop.cpp
    src/draco_decoder.cpp
    src/ktx2_decoder.cpp
    src/texture_atlas.cpp
)
# Development hooks read from the environment are in a dev build only; a release
# library must not carry their names.
target_compile_definitions(pulp-render PRIVATE PULP_DEV_BUILD=$<BOOL:${PULP_DEV_BUILD}>)
if(PULP_ENABLE_SCENE3D)
    target_sources(pulp-render PRIVATE
        src/renderer3d.cpp
    )
    # The scene shader is a .wgsl file, embedded (and validated where the
    # host can run Dawn) at build time.
    pulp_add_wgsl_shaders(pulp-render
        FILES shaders/renderer3d_scene.wgsl
        NAMESPACE pulp::render::shaders)
    target_compile_definitions(pulp-render PUBLIC PULP_ENABLE_SCENE3D=1)
    target_include_directories(pulp-render PRIVATE
        ${PULP_ROOT_DIR}/core/scene/include
    )

    add_executable(pulp-renderer3d-probe
        src/renderer3d_probe.cpp
    )
    target_link_libraries(pulp-renderer3d-probe PRIVATE
        pulp::render
        pulp::scene
    )

    add_executable(pulp-scene3d-inspect-native
        ${PULP_ROOT_DIR}/core/scene/src/scene3d_inspect.cpp
    )
    target_compile_definitions(pulp-scene3d-inspect-native PRIVATE
        PULP_SCENE3D_INSPECT_NATIVE_DRACO=1)
    target_link_libraries(pulp-scene3d-inspect-native PRIVATE
        pulp::render
        pulp::scene
    )
endif()
# SDL3 surface is desktop-only (Android uses PulpSurfaceView via JNI)
if(NOT ANDROID)
    target_sources(pulp-render PRIVATE src/sdl3_surface.cpp)
endif()

# VBlank-locked RenderLoop platform backends.
# iOS uses CADisplayLink; Android uses AChoreographer. macOS (CVDisplayLink),
# Windows (DwmFlush) and the Linux/timer fallback all live in render_loop.cpp.
if(PULP_IOS)
    target_sources(pulp-render PRIVATE src/render_loop_apple.mm)
elseif(ANDROID)
    target_sources(pulp-render PRIVATE src/render_loop_android.cpp)
endif()

# DRACO mesh decompression (optional)
if(PULP_HAS_DRACO)
    target_link_libraries(pulp-render PRIVATE draco::draco)
    target_compile_definitions(pulp-render PRIVATE PULP_HAS_DRACO)
    target_include_directories(pulp-render PRIVATE
        "${draco_SOURCE_DIR}/src"
        "${draco_BINARY_DIR}"
        "${CMAKE_BINARY_DIR}")
endif()

# The Metal surface helpers now live in pulp-gpu-device; pulp-render keeps the
# same framework links for its own Apple sources.
if(PULP_MACOS OR (APPLE AND NOT PULP_IOS))
    target_link_libraries(pulp-render PRIVATE
        "-framework Cocoa"
        "-framework Metal"
        "-framework QuartzCore"
    )
elseif(PULP_IOS)
    target_link_libraries(pulp-render PRIVATE
        "-framework UIKit"
        "-framework Metal"
        "-framework QuartzCore"
    )
endif()

target_link_libraries(pulp-render
    PUBLIC pulp::runtime pulp::canvas pulp::gpu-device-api
    PRIVATE pulp::gpu-device
)

# SDL3 for cross-platform surface extraction
if(PULP_HAS_SDL3)
    target_link_libraries(pulp-render PRIVATE
        $<BUILD_INTERFACE:SDL3::SDL3-static>
        $<INSTALL_INTERFACE:Pulp::sdl3-static>
    )
    target_compile_definitions(pulp-render PRIVATE PULP_HAS_SDL3=1)
endif()

# RenderLoop vblank sources:
#   macOS — CVDisplayLink (CoreVideo)
#   iOS   — CADisplayLink (QuartzCore, already linked above for Metal)
#   Win   — DwmFlush (dwmapi)
if(APPLE AND NOT PULP_IOS)
    target_link_libraries(pulp-render PRIVATE "-framework CoreVideo")
endif()
if(WIN32)
    target_link_libraries(pulp-render PRIVATE dwmapi)
endif()
endif()

# Link wgpu-native only when it is the renderer's WebGPU implementation.
# When the Skia prebuilt carries Dawn, every WebGPU call the renderer, the
# GPU-compute layer, gpu_audio and the JS WebGPU bridge make is Dawn's C++ API
# and binds inside the image to that static Dawn; wgpu-native would add a
# second implementation of every wgpu* C entry point that nothing calls. As a
# load command it still costs: every plug-in bundle would ship and load its own
# libwgpu_native.dylib, and dyld shares one copy per process by install name,
# so a second Pulp plug-in in a host binds to whichever copy loaded first.
# Without a Skia Dawn archive (no Skia, or a slice without Dawn), wgpu-native
# backs the fallback GpuSurface in gpu_surface_dawn.cpp. Android bundles Dawn
# in Skia and has no webgpu target.
#
# pulp-gpu-device receives the same provider links and definitions as
# pulp-render, but PRIVATE: its public headers name no provider type, so a
# consumer of the device layer inherits the provider archives only as link-only
# dependencies and never their include directories or feature definitions.
# pulp-render keeps them PUBLIC, unchanged for its existing consumers.
#
# In a Vellum-UI tree the device layer is Vellum's provider library, which
# carries its own Skia and Dawn and their headers. There pulp-gpu-device keeps
# the definitions but links neither Pulp's Skia (whose Dawn would put a second
# set of wgpu symbols in every binary linking the device layer, ahead of the
# provider's) nor wgpu-native, and compiles against the provider's headers.
set(_pulp_gpu_device_on_provider FALSE)
if(PULP_UI_FROM_VELLUM_IN_TREE AND PULP_HAS_GPU_RUNTIME)
    set(_pulp_gpu_device_on_provider TRUE)
endif()
set(_pulp_gpu_provider_targets pulp-gpu-device)
if(TARGET pulp-render)
    list(APPEND _pulp_gpu_provider_targets pulp-render)
endif()
foreach(_pulp_gpu_target IN LISTS _pulp_gpu_provider_targets)
    if(_pulp_gpu_target STREQUAL "pulp-gpu-device")
        set(_pulp_gpu_provider_scope PRIVATE)
        set(_pulp_gpu_provider_def_scope PRIVATE)
    else()
        set(_pulp_gpu_provider_scope PUBLIC)
        set(_pulp_gpu_provider_def_scope PUBLIC)
    endif()
    # A native Skia slice owns the Dawn implementation when its archive is
    # present; linking wgpu-native as well duplicates every wgpu* symbol.
    # FindSkia records that once (PULP_SKIA_PROVIDES_DAWN, see
    # tools/cmake/PulpSkiaDawnProvider.cmake), so read the decision rather
    # than re-deriving it from DAWN_LIBRARY.
    set(_pulp_webgpu_target_exists FALSE)
    if(TARGET webgpu)
        set(_pulp_webgpu_target_exists TRUE)
    endif()
    pulp_gpu_links_wgpu_native(_pulp_gpu_links_wgpu
        WEBGPU_TARGET ${_pulp_webgpu_target_exists})
    if(_pulp_gpu_links_wgpu AND NOT (_pulp_gpu_target STREQUAL "pulp-gpu-device"
                                     AND _pulp_gpu_device_on_provider))
        target_link_libraries(${_pulp_gpu_target} ${_pulp_gpu_provider_scope} webgpu)
    endif()
    if(PULP_HAS_WEBGPU)
        target_compile_definitions(${_pulp_gpu_target} ${_pulp_gpu_provider_def_scope}
            PULP_HAS_WEBGPU=1 GPU_HAS_WEBGPU=1)
    endif()
endforeach()

# Link Skia Graphite if available
if(PULP_HAS_SKIA)
  foreach(_pulp_gpu_target IN LISTS _pulp_gpu_provider_targets)
    if(_pulp_gpu_target STREQUAL "pulp-gpu-device")
        set(_pulp_gpu_provider_scope PRIVATE)
        set(_pulp_gpu_provider_def_scope PRIVATE)
    else()
        set(_pulp_gpu_provider_scope PUBLIC)
        set(_pulp_gpu_provider_def_scope PUBLIC)
    endif()
    set(_pulp_gpu_target_on_provider FALSE)
    if(_pulp_gpu_target STREQUAL "pulp-gpu-device" AND _pulp_gpu_device_on_provider)
        set(_pulp_gpu_target_on_provider TRUE)
    endif()
    if(NOT _pulp_gpu_target_on_provider)
        target_link_libraries(${_pulp_gpu_target} ${_pulp_gpu_provider_scope} skia::skia)
        if(TARGET skia::dawn)
            target_link_libraries(${_pulp_gpu_target} ${_pulp_gpu_provider_scope} skia::dawn)
        endif()
    endif()
    target_compile_definitions(${_pulp_gpu_target} ${_pulp_gpu_provider_def_scope}
        PULP_HAS_SKIA=1 GPU_HAS_SKIA=1)
    # The GPU-compute layer (gpu_compute.cpp / gpu_compute_pool.hpp) contains no
    # Skia — it needs Dawn. On native, Dawn arrives inside the Skia prebuilt
    # slice (skia::dawn + ${SKIA_INCLUDE_DIRS}/dawn below), so the two travel
    # together here; a browser build gets Dawn from Emscripten's emdawnwebgpu
    # port with no Skia at all and defines PULP_HAS_DAWN on its own.
    target_compile_definitions(${_pulp_gpu_target} ${_pulp_gpu_provider_def_scope}
        PULP_HAS_DAWN=1 GPU_HAS_DAWN=1
        GPU_SOFTWARE_ADAPTER_ENV="PULP_GPU_SOFTWARE_ADAPTER"
        GPU_LOG_BRIDGE_ENV="PULP_GPU_LOG_BRIDGE")
    if(_pulp_gpu_target_on_provider)
        continue()
    endif()
    target_include_directories(${_pulp_gpu_target} PRIVATE ${SKIA_INCLUDE_DIRS})

    # Dawn headers from Skia's bundled Dawn
    if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
        target_include_directories(${_pulp_gpu_target} PRIVATE "${SKIA_INCLUDE_DIRS}/dawn")
    endif()
  endforeach()
endif()
unset(_pulp_gpu_target)
unset(_pulp_gpu_provider_targets)
unset(_pulp_gpu_provider_scope)
unset(_pulp_gpu_provider_def_scope)

# pulp-gpu-compute is the consumption target for GPU compute and diagnostics
# code that needs the device layer and nothing above it: GPU audio, the
# roofline and health tools, and the compute and diagnostics tests. It carries
# the usage requirements pulp-render exports to its consumers (the Skia/Dawn
# providers, the PULP_HAS_* feature definitions, the runtime include roots) with
# no canvas, view or renderer source or link behind it, so a consumer keeps
# compiling when the 2D renderer is absent. pulp-render links it PUBLIC, so
# every pulp::render consumer sees the same requirements as before. Its closure
# is checked by gpu-compute-link-closure (test/cmake/render_gpu_device_closure_tests.cmake).
add_library(pulp-gpu-compute INTERFACE)
add_library(pulp::gpu-compute ALIAS pulp-gpu-compute)
target_link_libraries(pulp-gpu-compute INTERFACE pulp::gpu-device pulp::runtime)
# In a Vellum-UI tree the Skia, Dawn and wgpu a consumer needs come from the
# provider library behind pulp::gpu-device, for the same reason as above:
# Pulp's static Skia beside it would be a second Skia and Dawn in the binary.
if(_pulp_gpu_links_wgpu AND NOT _pulp_gpu_device_on_provider)
    target_link_libraries(pulp-gpu-compute INTERFACE webgpu)
endif()
if(PULP_HAS_WEBGPU)
    target_compile_definitions(pulp-gpu-compute INTERFACE PULP_HAS_WEBGPU=1 GPU_HAS_WEBGPU=1)
endif()
if(PULP_HAS_SKIA)
    if(NOT _pulp_gpu_device_on_provider)
        target_link_libraries(pulp-gpu-compute INTERFACE skia::skia)
        if(TARGET skia::dawn)
            target_link_libraries(pulp-gpu-compute INTERFACE skia::dawn)
        endif()
    endif()
    target_compile_definitions(pulp-gpu-compute INTERFACE
        PULP_HAS_SKIA=1 GPU_HAS_SKIA=1 PULP_HAS_DAWN=1 GPU_HAS_DAWN=1
        GPU_SOFTWARE_ADAPTER_ENV="PULP_GPU_SOFTWARE_ADAPTER"
        GPU_LOG_BRIDGE_ENV="PULP_GPU_LOG_BRIDGE")
endif()
if(TARGET pulp-render)
    target_link_libraries(pulp-render PUBLIC pulp::gpu-compute)
endif()

# The readback helper the typed GPU pass API and Renderer3D share. It needs
# the Dawn headers, which arrive with Skia, and builds under the same condition
# as Renderer3D's Dawn path.
if(TARGET pulp-render AND PULP_HAS_SKIA AND PULP_HAS_WEBGPU)
    target_sources(pulp-render PRIVATE
        src/gpu_readback.cpp
    )
endif()

# GpuDevice::create_shader_module() and the WGSL diagnostics formatter come from
# pulp-wgsl (tools/wgsl), which compiles them from this directory.
if(TARGET pulp-render)
    target_link_libraries(pulp-render PRIVATE pulp-wgsl)
endif()
