# GPU device layer closure: pulp-gpu-device-api and pulp-gpu-device link and
# include nothing above themselves, and pulp-gpu-audio reaches the device
# without the 2D renderer.
#
# Three instruments, because each sees a different failure:
#   pulp-gpu-device-api-only-consumer  builds against the API target alone, so
#       a device header that starts naming Dawn, or an inline helper that
#       starts calling into the implementation, fails to compile or link.
#   pulp-gpu-device-only-consumer      links the device target alone and
#       references every device TU, so an undefined symbol only pulp-render
#       could satisfy fails here rather than in a GPU-audio consumer.
#   gpu-device-link-closure            reads the configured link properties and
#       the sources, which is the only place a PRIVATE-vs-PUBLIC link or an
#       upward include is visible: both still build while the renderer is in
#       the final link.
# Its rule set is unit-tested, violation by violation, by
# gpu-device-link-closure-rules.
# Included by render_gpu_tests.cmake under PULP_ENABLE_GPU.

add_executable(pulp-test-gpu-device-api-only-consumer
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/gpu_device_link_closure/api_consumer.cpp)
target_link_libraries(pulp-test-gpu-device-api-only-consumer PRIVATE pulp::gpu-device-api)
add_test(NAME pulp-gpu-device-api-only-consumer
    COMMAND pulp-test-gpu-device-api-only-consumer)

add_executable(pulp-test-gpu-device-only-consumer
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/gpu_device_link_closure/device_consumer.cpp)
target_link_libraries(pulp-test-gpu-device-only-consumer PRIVATE pulp::gpu-device)
add_test(NAME pulp-gpu-device-only-consumer
    COMMAND pulp-test-gpu-device-only-consumer)
set_tests_properties(
    pulp-gpu-device-api-only-consumer
    pulp-gpu-device-only-consumer
    PROPERTIES LABELS "render;gpu-device;link-closure")

# Raw, unevaluated properties: the checker needs `$<LINK_ONLY:...>` intact to
# tell a PRIVATE static-library link from a PUBLIC one.
set(_pulp_gpu_device_props "")
foreach(_pulp_gpu_entry IN ITEMS
        "api.type;pulp-gpu-device-api;TYPE"
        "api.interface_link;pulp-gpu-device-api;INTERFACE_LINK_LIBRARIES"
        "device.type;pulp-gpu-device;TYPE"
        "device.link;pulp-gpu-device;LINK_LIBRARIES"
        "device.interface_link;pulp-gpu-device;INTERFACE_LINK_LIBRARIES"
        "device.sources;pulp-gpu-device;SOURCES"
        "device.source_dir;pulp-gpu-device;SOURCE_DIR"
        "render.link;pulp-render;LINK_LIBRARIES"
        "render.interface_link;pulp-render;INTERFACE_LINK_LIBRARIES"
        "gpu_audio.link;pulp-gpu-audio;LINK_LIBRARIES"
        "gpu_audio.source_dir;pulp-gpu-audio;SOURCE_DIR"
        "compute.type;pulp-gpu-compute;TYPE"
        "compute.interface_link;pulp-gpu-compute;INTERFACE_LINK_LIBRARIES"
        "api_consumer.link;pulp-test-gpu-device-api-only-consumer;LINK_LIBRARIES"
        "device_consumer.link;pulp-test-gpu-device-only-consumer;LINK_LIBRARIES")
    list(GET _pulp_gpu_entry 0 _pulp_gpu_key)
    list(GET _pulp_gpu_entry 1 _pulp_gpu_target)
    list(GET _pulp_gpu_entry 2 _pulp_gpu_property)
    # The in-tree Vellum UI mode has no pulp-render (Vellum serves the renderer);
    # the checker is told so below and skips only the renderer-side rules.
    if(_pulp_gpu_target STREQUAL "pulp-render" AND NOT TARGET pulp-render)
        continue()
    endif()
    get_target_property(_pulp_gpu_value ${_pulp_gpu_target} ${_pulp_gpu_property})
    string(APPEND _pulp_gpu_device_props "${_pulp_gpu_key}\t${_pulp_gpu_value}\n")
endforeach()
# pulp-gpu-audio's GPU path is compiled exactly when the device target exists,
# which is always the case inside this PULP_ENABLE_GPU manifest.
string(APPEND _pulp_gpu_device_props "gpu_audio.expects_device\t1\n")
if(TARGET pulp-render)
    string(APPEND _pulp_gpu_device_props "render.present\t1\n")
else()
    string(APPEND _pulp_gpu_device_props "render.present\t0\n")
endif()
if(PULP_HAS_GPU_RUNTIME)
    string(APPEND _pulp_gpu_device_props "gpu_runtime\t1\n")
else()
    string(APPEND _pulp_gpu_device_props "gpu_runtime\t0\n")
endif()
set(_pulp_gpu_device_props_file
    "${CMAKE_CURRENT_BINARY_DIR}/gpu_device_link_closure.properties")
file(WRITE "${_pulp_gpu_device_props_file}" "${_pulp_gpu_device_props}")

if(Python3_Interpreter_FOUND)
    # Without pulp-render (the in-tree Vellum UI mode) the checker skips only the
    # renderer-side rules; the device, compute, include and deletion-list rules
    # still run.
    add_test(NAME gpu-device-link-closure
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/gpu_device_link_closure_check.py
                --properties "${_pulp_gpu_device_props_file}"
                --render-include "${CMAKE_SOURCE_DIR}/core/render/include"
                --cutover-inputs "${CMAKE_SOURCE_DIR}/tools/scripts/cutover_trial_inputs.json"
                --repo-root "${CMAKE_SOURCE_DIR}")
    set_tests_properties(gpu-device-link-closure
        PROPERTIES LABELS "render;gpu-device;link-closure" TIMEOUT 60)
    add_test(NAME gpu-device-link-closure-rules
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_gpu_device_link_closure_check.py)
    set_tests_properties(gpu-device-link-closure-rules
        PROPERTIES LABELS "render;gpu-device;link-closure" TIMEOUT 60)
endif()

# pulp-gpu-compute is the consumption target for compute and diagnostics code:
# the device layer plus the provider usage requirements pulp-render exports,
# with no canvas, view or renderer behind it. The walk is transitive, so a
# forbidden layer that arrives through an intermediate archive, or through a
# PRIVATE static link, is found too. Also checked: no device-layer header or
# source is on the cutover deletion list, which is how the carve fails when the
# list drifts from the layering.
set(_pulp_link_closure_checker "${CMAKE_SOURCE_DIR}/tools/scripts/link_closure_check.py")
set(_pulp_gpu_compute_forbidden
    --forbid "pulp-view*" --forbid "pulp-canvas*" --forbid "pulp-render"
    --forbid "pulp-design*" --forbid "pulp-bundled*" --forbid "pulp-vellum*"
    # Threads::Threads is a directory-scoped import of CMake's own FindThreads
    # that the native writer records as an opaque placeholder; named, not wildcarded.
    --external-ok "threads::threads")
if(PULP_UI_FROM_VELLUM_IN_TREE AND PULP_HAS_GPU_RUNTIME)
    # The device layer is Vellum's provider library there. Pulp's Skia (and
    # the Dawn it carries) or wgpu-native beside it would put a second set of
    # wgpu entry points in every binary, ahead of the provider's.
    list(APPEND _pulp_gpu_compute_forbidden --forbid "skia::*" --forbid "webgpu")
endif()
if(Python3_Interpreter_FOUND)
    add_test(NAME gpu-compute-link-closure
        COMMAND ${Python3_EXECUTABLE}
                "${_pulp_link_closure_checker}"
                --graph "${CMAKE_BINARY_DIR}/link-closure-graph.tsv"
                --root pulp-gpu-compute --root pulp-gpu-device
                --root pulp-gpu-device-api --root pulp-gpu-audio
                ${_pulp_gpu_compute_forbidden})
    # The same walk over a control chain that reaches pulp::canvas the way the
    # failure it guards would: through an intermediate static archive, by a
    # PRIVATE link. The control must be reported, or the walk is blind to
    # transitive and PRIVATE edges and the pass above proves nothing.
    add_library(pulp-gpu-compute-closure-control-leaf STATIC EXCLUDE_FROM_ALL
        ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/link_closure_control/empty.cpp)
    target_link_libraries(pulp-gpu-compute-closure-control-leaf PRIVATE pulp::canvas)
    add_library(pulp-gpu-compute-closure-control INTERFACE)
    target_link_libraries(pulp-gpu-compute-closure-control INTERFACE
        pulp::gpu-compute pulp-gpu-compute-closure-control-leaf)
    add_test(NAME gpu-compute-link-closure-control
        COMMAND ${Python3_EXECUTABLE}
                "${_pulp_link_closure_checker}"
                --graph "${CMAKE_BINARY_DIR}/link-closure-graph.tsv"
                --root pulp-gpu-compute-closure-control
                ${_pulp_gpu_compute_forbidden})
    set_tests_properties(gpu-compute-link-closure-control PROPERTIES
        PASS_REGULAR_EXPRESSION
            "FAIL pulp-gpu-compute-closure-control reaches pulp-canvas: .*-> pulp-gpu-compute-closure-control-leaf -> pulp-canvas")
    set_tests_properties(gpu-compute-link-closure gpu-compute-link-closure-control
        PROPERTIES LABELS "render;gpu-device;link-closure" TIMEOUT 60)
endif()
unset(_pulp_gpu_compute_forbidden)

# One Dawn per shipped binary in a Vellum-UI tree. No target the SDK exports may
# link Pulp's Skia, Dawn or wgpu-native, and the build-time WGSL validator,
# which keeps Pulp's static device and Dawn (core/render/CMakeLists.txt), must
# be neither exported nor installed. The export check stands on its own; the
# cases test proves it refuses every spelling of a forbidden link and passes a
# clean export.
if(PULP_UI_FROM_VELLUM_IN_TREE AND PULP_HAS_GPU_RUNTIME)
    add_test(NAME sdk-export-single-dawn
        COMMAND ${CMAKE_COMMAND} "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_sdk_export_single_dawn.cmake")
    add_test(NAME sdk-export-single-dawn-control
        COMMAND ${CMAKE_COMMAND} "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
                "-DEXPORT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/cmake/fixtures/sdk_export_single_dawn/PulpTargets.cmake"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_sdk_export_single_dawn.cmake")
    set_tests_properties(sdk-export-single-dawn-control PROPERTIES
        PASS_REGULAR_EXPRESSION "Pulp::gpu-compute links skia::skia")
    add_test(NAME sdk-export-single-dawn-cases
        COMMAND ${CMAKE_COMMAND}
                "-DCHECKER=${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_sdk_export_single_dawn.cmake"
                "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/sdk-export-single-dawn-cases"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_sdk_export_single_dawn_cases.cmake")
    set_tests_properties(sdk-export-single-dawn sdk-export-single-dawn-control
        sdk-export-single-dawn-cases
        PROPERTIES LABELS "render;gpu-device;link-closure" TIMEOUT 60)
endif()

# The validator must never reach the provider or the device layer. The control
# walks pulp-gpu-device with the validator's rules and must see it reach the
# provider, so a pass means the validator is clean rather than the walk blind.
# core/render builds the validator under the condition below; when it holds
# and the target is missing, the closure test fails and says so instead of
# disappearing.
if(PULP_UI_FROM_VELLUM_IN_TREE AND PULP_HAS_GPU_RUNTIME AND Python3_Interpreter_FOUND)
    if(PULP_HAS_SKIA AND PULP_HAS_WEBGPU AND PULP_SKIA_PROVIDES_DAWN AND NOT CMAKE_CROSSCOMPILING
       AND NOT EMSCRIPTEN AND NOT ANDROID AND NOT PULP_IOS)
        set(_pulp_wgsl_validate_expected TRUE)
    else()
        set(_pulp_wgsl_validate_expected FALSE)
    endif()
    if(TARGET pulp-wgsl-validate)
        set(_pulp_wgsl_validate_forbidden
            --forbid "pulp-gpu-device" --forbid "vellum::*" --external-ok "threads::threads")
        add_test(NAME wgsl-validate-link-closure
            COMMAND ${Python3_EXECUTABLE} "${_pulp_link_closure_checker}"
                    --graph "${CMAKE_BINARY_DIR}/link-closure-graph.tsv"
                    --root pulp-wgsl-validate ${_pulp_wgsl_validate_forbidden})
        add_test(NAME wgsl-validate-link-closure-control
            COMMAND ${Python3_EXECUTABLE} "${_pulp_link_closure_checker}"
                    --graph "${CMAKE_BINARY_DIR}/link-closure-graph.tsv"
                    --root pulp-gpu-device ${_pulp_wgsl_validate_forbidden})
        set_tests_properties(wgsl-validate-link-closure-control PROPERTIES
            PASS_REGULAR_EXPRESSION "FAIL pulp-gpu-device reaches vellum::skiadawnprovider")
        set_tests_properties(wgsl-validate-link-closure wgsl-validate-link-closure-control
            PROPERTIES LABELS "render;gpu-device;link-closure" TIMEOUT 60)
        unset(_pulp_wgsl_validate_forbidden)
    elseif(_pulp_wgsl_validate_expected)
        add_test(NAME wgsl-validate-link-closure
            COMMAND ${CMAKE_COMMAND} -E echo
                    "FAIL pulp-wgsl-validate is missing although this tree has Skia's static Dawn; its link closure is unchecked")
        set_tests_properties(wgsl-validate-link-closure PROPERTIES
            FAIL_REGULAR_EXPRESSION "FAIL pulp-wgsl-validate is missing"
            LABELS "render;gpu-device;link-closure" TIMEOUT 60)
    endif()
    unset(_pulp_wgsl_validate_expected)
endif()
unset(_pulp_link_closure_checker)

# On Vellum's provider library (a Vellum-UI tree) the device layer registers the
# provider's Dawn bootstrap as each image loads. Two consumers prove it holds
# where a plug-in or product actually meets it.
if(PULP_UI_FROM_VELLUM_IN_TREE AND PULP_HAS_GPU_RUNTIME AND APPLE)
    # A GPU consumer that links Pulp::render alone still gets a device.
    add_executable(pulp-test-gpu-render-only-consumer test_gpu_render_only_consumer.cpp)
    target_link_libraries(pulp-test-gpu-render-only-consumer PRIVATE
        pulp::render pulp::runtime Catch2::Catch2WithMain pulp-test-gpu-expectation)
    catch_discover_tests(pulp-test-gpu-render-only-consumer ${PULP_GPU_TEST_DISCOVERY_ARGS})

    # Two plug-in images on one provider: the first is unloaded before any
    # device exists, and the second must still get one without calling into
    # it. The host executable links the provider but not the device layer.
    foreach(_pulp_image IN ITEMS a b)
        add_library(pulp-test-gpu-provider-image-${_pulp_image} MODULE
            ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/gpu_provider_images/plugin_image.cpp)
        target_link_libraries(pulp-test-gpu-provider-image-${_pulp_image} PRIVATE pulp::gpu-device)
        set_target_properties(pulp-test-gpu-provider-image-${_pulp_image} PROPERTIES
            CXX_VISIBILITY_PRESET hidden)
    endforeach()
    unset(_pulp_image)
    add_executable(pulp-test-gpu-provider-image-unload test_gpu_provider_image_unload.cpp)
    target_link_libraries(pulp-test-gpu-provider-image-unload PRIVATE
        Vellum::SkiaDawnProvider Catch2::Catch2WithMain pulp-test-gpu-expectation)
    target_compile_definitions(pulp-test-gpu-provider-image-unload PRIVATE
        PULP_TEST_PROVIDER_IMAGE_A="$<TARGET_FILE:pulp-test-gpu-provider-image-a>"
        PULP_TEST_PROVIDER_IMAGE_B="$<TARGET_FILE:pulp-test-gpu-provider-image-b>")
    add_dependencies(pulp-test-gpu-provider-image-unload
        pulp-test-gpu-provider-image-a pulp-test-gpu-provider-image-b)
    catch_discover_tests(pulp-test-gpu-provider-image-unload ${PULP_GPU_TEST_DISCOVERY_ARGS})
endif()

# The device-layer mode is one fact for every consumer: PULP_GPU_RUNTIME sits
# on pulp::platform and pulp::gpu-device-api exactly when this build forwards to
# gpu-runtime, and a PULP_USE_GPU_RUNTIME=OFF build leaks it nowhere.
get_target_property(_pulp_platform_defs pulp-platform INTERFACE_COMPILE_DEFINITIONS)
get_target_property(_pulp_device_api_defs pulp-gpu-device-api INTERFACE_COMPILE_DEFINITIONS)
foreach(_pulp_defs_var _pulp_platform_defs _pulp_device_api_defs)
    if(NOT ${_pulp_defs_var})
        set(${_pulp_defs_var} "")
    endif()
    string(REPLACE ";" "|" ${_pulp_defs_var} "${${_pulp_defs_var}}")
endforeach()
# The define is a usage requirement, so a target inherits it only through a
# link to a target that carries it directly. Every direct carrier must also
# link VellumGpuRuntime::DeviceApi, so the <gpu_runtime/...> include path
# reaches every target the define reaches. The carriers are collected once
# every target exists.
set(_pulp_gpu_runtime_carriers_file "${CMAKE_BINARY_DIR}/gpu-runtime-carriers.txt")
include(${CMAKE_CURRENT_LIST_DIR}/GpuRuntimeCarriers.cmake)
# Deferred calls expand their arguments when they run, so the path is built
# here rather than passed in.
function(_pulp_gpu_runtime_write_carriers)
    pulp_gpu_runtime_write_carriers("${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/gpu-runtime-carriers.txt")
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
    CALL _pulp_gpu_runtime_write_carriers)
add_test(NAME gpu-runtime-mode-consistency
    COMMAND ${CMAKE_COMMAND}
        -DHAS_GPU_RUNTIME=${PULP_HAS_GPU_RUNTIME}
        "-DPLATFORM_DEFS=${_pulp_platform_defs}"
        "-DAPI_DEFS=${_pulp_device_api_defs}"
        "-DCARRIERS_FILE=${_pulp_gpu_runtime_carriers_file}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_gpu_runtime_mode.cmake)
unset(_pulp_gpu_runtime_carriers_file)
set_tests_properties(gpu-runtime-mode-consistency
    PROPERTIES LABELS "render;gpu-device;link-closure" TIMEOUT 20)
# One Dawn proc-table installer per image: the device-only consumer always, and
# the GPU-audio provider probe (render plus gpu_audio) where it is configured.
if(APPLE AND Python3_Interpreter_FOUND)
    if(PULP_HAS_GPU_RUNTIME AND PULP_UI_FROM_VELLUM_IN_TREE)
        # The device layer is Vellum's provider library, which owns Dawn.
        set(_pulp_gpu_topology_mode vellum-provider)
    elseif(PULP_HAS_GPU_RUNTIME)
        set(_pulp_gpu_topology_mode gpu-runtime)
    else()
        set(_pulp_gpu_topology_mode pulp)
    endif()
    set(_pulp_gpu_topology_binaries "$<TARGET_FILE:pulp-test-gpu-device-only-consumer>")
    if(TARGET pulp-gpu-dawn-shared-io-provider-probe)
        list(APPEND _pulp_gpu_topology_binaries --provider
            "$<TARGET_FILE:pulp-gpu-dawn-shared-io-provider-probe>")
    endif()
    add_test(NAME gpu-runtime-installer-topology
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_gpu_runtime_topology.py
            --mode ${_pulp_gpu_topology_mode} ${_pulp_gpu_topology_binaries})
    set_tests_properties(gpu-runtime-installer-topology
        PROPERTIES LABELS "render;gpu-device;link-closure" TIMEOUT 30)
    unset(_pulp_gpu_topology_mode)
    unset(_pulp_gpu_topology_binaries)
endif()

add_test(NAME gpu-runtime-prefix-record
    COMMAND ${CMAKE_COMMAND}
        -DMODULE=${CMAKE_SOURCE_DIR}/tools/cmake/PulpGpuRuntimeRecord.cmake
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/gpu-runtime-prefix-record
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_gpu_runtime_record.cmake)
set_tests_properties(gpu-runtime-prefix-record PROPERTIES LABELS "render;gpu-device" TIMEOUT 20)
# The carrier collector and check, driven through a fixture project that plants
# each shape they must refuse.
add_test(NAME gpu-runtime-carrier-cases
    COMMAND ${CMAKE_COMMAND}
        -DFIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/gpu_runtime_carriers
        -DCHECK=${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_gpu_runtime_mode.cmake
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/gpu-runtime-carrier-cases
        "-DGENERATOR=${CMAKE_GENERATOR}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_gpu_runtime_carrier_cases.cmake)
set_tests_properties(gpu-runtime-carrier-cases PROPERTIES LABELS "render;gpu-device" TIMEOUT 180)
add_test(NAME gpu-runtime-benchmark-flavour
    COMMAND ${CMAKE_COMMAND}
        -DMODULE=${CMAKE_SOURCE_DIR}/tools/cmake/PulpGpuRuntimeRecord.cmake
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_gpu_runtime_benchmark_flavour.cmake)
set_tests_properties(gpu-runtime-benchmark-flavour PROPERTIES LABELS "render;gpu-device" TIMEOUT 20)
add_test(NAME gpu-runtime-apple-targets
    COMMAND ${CMAKE_COMMAND}
        -DRUNTIME_MODULE=${CMAKE_SOURCE_DIR}/tools/cmake/PulpGpuRuntime.cmake
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_gpu_runtime_apple_targets.cmake)
set_tests_properties(gpu-runtime-apple-targets PROPERTIES LABELS "render;gpu-device" TIMEOUT 30)
add_test(NAME gpu-runtime-imported-global
    COMMAND ${CMAKE_COMMAND}
        -DMODULE=${CMAKE_SOURCE_DIR}/tools/cmake/PulpGpuRuntimeRecord.cmake
        -DMODULE_DIR=${CMAKE_SOURCE_DIR}/tools/cmake
        -DLOCK_FILE=${CMAKE_SOURCE_DIR}/pulp.lock
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/gpu-runtime-imported-global
        "-DGENERATOR=${CMAKE_GENERATOR}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_gpu_runtime_imported_global.cmake)
set_tests_properties(gpu-runtime-imported-global PROPERTIES LABELS "render;gpu-device" TIMEOUT 60)
# The installed SDK finds gpu-runtime through pulp_find_gpu_runtime_package(),
# checked here against the gpu-runtime this build fetched.
if(PULP_HAS_GPU_RUNTIME AND DEFINED vellum_gpu_runtime_BINARY_DIR AND NOT PULP_GPU_RUNTIME_PREFIX)
    add_test(NAME gpu-runtime-package-find
        COMMAND ${CMAKE_COMMAND}
            -DMODULE=${CMAKE_SOURCE_DIR}/tools/cmake/PulpGpuRuntimeRecord.cmake
            -DRUNTIME_BUILD_DIR=${vellum_gpu_runtime_BINARY_DIR}
            -DSKIA_DIR=${SKIA_DIR}
            -DVERSION=${PULP_GPU_RUNTIME_VERSION}
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/gpu-runtime-package-find
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_gpu_runtime_package_find.cmake)
    set_tests_properties(gpu-runtime-package-find PROPERTIES LABELS "render;gpu-device" TIMEOUT 60)
endif()
unset(_pulp_platform_defs)
unset(_pulp_device_api_defs)

unset(_pulp_gpu_device_props)
unset(_pulp_gpu_device_props_file)
unset(_pulp_gpu_entry)
unset(_pulp_gpu_key)
unset(_pulp_gpu_target)
unset(_pulp_gpu_property)
unset(_pulp_gpu_value)
