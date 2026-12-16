# WGSL tooling Pulp keeps: the compile helper and diagnostics formatter, and
# the build-time validator behind pulp_add_wgsl_shaders().
#
#   pulp-wgsl           static library. wgsl_diagnostics.cpp always, and
#                       wgsl_compile.cpp where Dawn's C++ headers are present
#                       (Skia's slice with WebGPU). The sources stay in
#                       core/render/src for now and are compiled from there.
#                       It links only the device API, never the 2D renderer,
#                       canvas or view; wgsl-link-closure checks that.
#   pulp-wgsl-validate  compiles each shader on Dawn's Null adapter. It links
#                       the device layer only, so pulp-render's own shaders can
#                       be validated while pulp-render builds.
#
# pulp-render links pulp-wgsl, so the installed export carries it, and the
# Vellum closure carries it in the gpu-device unit. Added from
# core/render/CMakeLists.txt after the device layer and before pulp-render,
# because the validator links the one and pulp_add_wgsl_shaders() looks it
# up for the other.

set(PULP_WGSL_SOURCE_DIR "${PULP_ROOT_DIR}/core/render/src")
add_library(pulp-wgsl STATIC "${PULP_WGSL_SOURCE_DIR}/wgsl_diagnostics.cpp")
target_include_directories(pulp-wgsl PRIVATE "${PULP_WGSL_SOURCE_DIR}")
target_link_libraries(pulp-wgsl PUBLIC pulp::gpu-device-api)
if(PULP_HAS_SKIA AND PULP_HAS_WEBGPU)
    target_sources(pulp-wgsl PRIVATE "${PULP_WGSL_SOURCE_DIR}/wgsl_compile.cpp")
    # The same WebGPU implementation choice as the renderer, so these objects
    # compile against the headers pulp-render's own sources see.
    include("${PULP_ROOT_DIR}/tools/cmake/PulpGpuProvider.cmake")
    pulp_link_gpu_provider(pulp-wgsl PRIVATE PRIVATE)
    target_include_directories(pulp-wgsl PRIVATE ${SKIA_INCLUDE_DIRS})
    # Declared like the device layer, so the closure records the Skia link input it compiles against.
    target_compile_definitions(pulp-wgsl PRIVATE PULP_HAS_SKIA=1)
    if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
        target_include_directories(pulp-wgsl PRIVATE "${SKIA_INCLUDE_DIRS}/dawn")
    endif()
endif()

# The validator needs a host build with Dawn linked statically inside the Skia
# slice, so running it as a build step never depends on finding a WebGPU
# runtime library. The Tint compiler it reaches is part of the pinned Dawn
# (BSD-3-Clause) and is used only through Dawn's public WebGPU API.
if(PULP_HAS_SKIA AND PULP_HAS_WEBGPU AND PULP_SKIA_PROVIDES_DAWN AND NOT CMAKE_CROSSCOMPILING
   AND NOT EMSCRIPTEN AND NOT ANDROID AND NOT PULP_IOS)
    add_executable(pulp-wgsl-validate pulp_wgsl_validate.cpp)
    target_include_directories(pulp-wgsl-validate PRIVATE "${PULP_WGSL_SOURCE_DIR}" ${SKIA_INCLUDE_DIRS})
    if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
        target_include_directories(pulp-wgsl-validate PRIVATE "${SKIA_INCLUDE_DIRS}/dawn")
    endif()
    target_link_libraries(pulp-wgsl-validate PRIVATE pulp-wgsl)
    if(PULP_UI_FROM_VELLUM_IN_TREE AND PULP_HAS_GPU_RUNTIME)
        # In a Vellum-UI tree the device layer is Vellum's provider library,
        # which does not export Dawn's native API. This build tool is never
        # shipped and links no UI, so it keeps its own static device and Dawn,
        # isolated from the provider: the in-tree Vellum integration links it
        # (PulpVellumUiInTree.cmake), since core names no Vellum target.
        # Pulp runtime would pull in the UI provider when tracing forwards
        # to its Perfetto session.
        target_link_libraries(pulp-wgsl-validate PRIVATE pulp::gpu-device-api)
    else()
        target_link_libraries(pulp-wgsl-validate PRIVATE pulp::gpu-device)
    endif()
endif()
