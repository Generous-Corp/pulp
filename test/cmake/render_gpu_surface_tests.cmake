# GPU surface, Skia context, headless renderer, and compute smoke tests.
# Included by test/CMakeLists.txt; keep related test registrations here.

    if(PULP_GPU_AUDIO_WGPU_NATIVE_DIAGNOSTIC)
        if(NOT APPLE OR PULP_IOS OR PULP_SKIA_PROVIDES_DAWN OR NOT TARGET webgpu)
            message(FATAL_ERROR
                "The staged wgpu-native diagnostic requires desktop macOS with wgpu-native as the sole WebGPU implementation")
        endif()
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_executable(pulp-gpu-wgpu-native-staged-diagnostic
            ${PROJECT_SOURCE_DIR}/tools/diagnostics/pulp_wgpu_native_staged_adapter.cpp)
        target_link_libraries(pulp-gpu-wgpu-native-staged-diagnostic PRIVATE
            pulp::gpu-audio webgpu)
        target_include_directories(pulp-gpu-wgpu-native-staged-diagnostic PRIVATE
            ${PROJECT_SOURCE_DIR}/core/gpu_audio/src)
        add_test(NAME pulp-gpu-wgpu-native-staged-diagnostic
            COMMAND "${Python3_EXECUTABLE}"
                "${PROJECT_SOURCE_DIR}/tools/diagnostics/verify_wgpu_native_staged.py"
                --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                --asset "${PULP_WGPU_NATIVE_ASSET}"
                --source-tree "${PULP_WGPU_NATIVE_SOURCE_DIR}"
                --linked-runtime "$<TARGET_FILE:webgpu>"
                --executable "$<TARGET_FILE:pulp-gpu-wgpu-native-staged-diagnostic>"
                --receipt "${CMAKE_CURRENT_BINARY_DIR}/wgpu-native-staged-receipt.json")
        set_tests_properties(pulp-gpu-wgpu-native-staged-diagnostic PROPERTIES
            RESOURCE_LOCK pulp_gpu
            TIMEOUT 60
            SKIP_RETURN_CODE 77)
        add_test(NAME pulp-gpu-wgpu-native-staged-identity-negative-control
            COMMAND "${Python3_EXECUTABLE}"
                "${PROJECT_SOURCE_DIR}/tools/diagnostics/test_verify_wgpu_native_staged.py"
                --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                --asset "${PULP_WGPU_NATIVE_ASSET}"
                --source-tree "${PULP_WGPU_NATIVE_SOURCE_DIR}"
                --linked-runtime "$<TARGET_FILE:webgpu>"
                --executable "$<TARGET_FILE:pulp-gpu-wgpu-native-staged-diagnostic>"
                --verifier "${PROJECT_SOURCE_DIR}/tools/diagnostics/verify_wgpu_native_staged.py")
        set_tests_properties(pulp-gpu-wgpu-native-staged-identity-negative-control PROPERTIES
            TIMEOUT 60)
    endif()

    # Typed verifier controls are pure Python and must run even when the
    # opt-in native diagnostic is unavailable. Keep the planted positive and
    # negative controls in the default test graph whenever Python is present.
    if(Python3_Interpreter_FOUND)
        add_test(NAME pulp-gpu-wgpu-native-staged-verifier-typed-controls
            COMMAND "${Python3_EXECUTABLE}"
                "${PROJECT_SOURCE_DIR}/tools/diagnostics/test_verify_wgpu_native_staged.py"
                --typed-only)
        set_tests_properties(pulp-gpu-wgpu-native-staged-verifier-typed-controls PROPERTIES
            TIMEOUT 30)
    endif()

    add_executable(pulp-test-gpu-surface test_gpu_surface.cpp)
    target_link_libraries(pulp-test-gpu-surface PRIVATE pulp::gpu-compute Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-gpu-surface ${PULP_GPU_TEST_DISCOVERY_ARGS})

    # The suites below drive the 2D renderer (surfaces, the Skia context, the
    # typed pass API) or the view layer, which the in-tree Vellum UI mode serves
    # from Vellum under its own API, so the mode leaves them out. The device and
    # compute suites in this file link only pulp::gpu-compute or pulp::gpu-audio
    # and stay. The mode reports each one it retires.
    pulp_tests_retired_in_vellum_mode(_pulp_retired
        pulp-test-skia-surface-readback-macos pulp-test-gpu-surface-swapchain-macos
        pulp-test-plugin-view-resize-macos pulp-test-skia-surface
        pulp-test-text-raster-policy pulp-test-headless-surface pulp-test-gpu-pass
        pulp-test-gpu-capabilities)
    if(NOT _pulp_retired)
        # SkiaSurface readback size on a real CAMetalLayer swapchain.
        if(APPLE AND NOT PULP_IOS AND PULP_HAS_SKIA)
            add_executable(pulp-test-skia-surface-readback-macos
                test_skia_surface_readback_macos.mm)
            target_link_libraries(pulp-test-skia-surface-readback-macos PRIVATE
                pulp::render Catch2::Catch2WithMain
                "-framework Metal" "-framework QuartzCore")
            catch_discover_tests(pulp-test-skia-surface-readback-macos
                ${PULP_GPU_TEST_DISCOVERY_ARGS})
        endif()

        # Swapchain configures counted on a real CAMetalLayer. Reads the acquired
        # wgpu::Texture's size, so it needs the Dawn headers Skia ships.
        if(APPLE AND NOT PULP_IOS AND PULP_HAS_SKIA)
            add_executable(pulp-test-gpu-surface-swapchain-macos
                test_gpu_surface_swapchain_macos.mm)
            target_link_libraries(pulp-test-gpu-surface-swapchain-macos PRIVATE
                pulp::render Catch2::Catch2WithMain
                "-framework AppKit" "-framework Metal" "-framework QuartzCore")
            target_include_directories(pulp-test-gpu-surface-swapchain-macos PRIVATE
                ${SKIA_INCLUDE_DIRS})
            if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
                target_include_directories(pulp-test-gpu-surface-swapchain-macos PRIVATE
                    "${SKIA_INCLUDE_DIRS}/dawn")
            endif()
            catch_discover_tests(pulp-test-gpu-surface-swapchain-macos
                ${PULP_GPU_TEST_DISCOVERY_ARGS})
        endif()

        # Live resize through the GPU plug-in host: a set_size flood, one final
        # set_size, and a native resize with no host call (Logic's AU v2 path).
        # Each frame configures once and notifies the processor once, with the
        # latest size. It reads the host's GpuSurface, so it lives with the GPU
        # tests (this file is included only with PULP_ENABLE_GPU) and links
        # pulp::render, not in the pulp::view-only AppKit group.
        if(APPLE AND NOT PULP_IOS AND PULP_HAS_SKIA)
            add_executable(pulp-test-plugin-view-resize-macos
                test_plugin_view_host_resize_macos.mm)
            target_link_libraries(pulp-test-plugin-view-resize-macos PRIVATE
                pulp::view pulp::render Catch2::Catch2WithMain "-framework AppKit")
            catch_discover_tests(pulp-test-plugin-view-resize-macos
                ${PULP_GPU_TEST_DISCOVERY_ARGS})
        endif()

        # Skia surface test. It also covers SkPicture (.skp) serialization on the
        # Graphite backend. The .skp round-trip cases include
        # Skia headers directly (SkPicture, SkPictureRecorder, SkSerialProcs,
        # SkPngEncoder), so this target needs SKIA_INCLUDE_DIRS even though
        # pulp::render carries Skia privately.
        # pulp::view for the SvgPathWidget gradient-stroke raster proof.
        add_executable(pulp-test-skia-surface test_skia_surface.cpp)
        target_compile_definitions(pulp-test-skia-surface PRIVATE
            PULP_DEV_BUILD=$<BOOL:${PULP_DEV_BUILD}>)
        target_link_libraries(pulp-test-skia-surface PRIVATE pulp::render pulp::view Catch2::Catch2WithMain)
        if(PULP_HAS_SKIA)
            target_compile_definitions(pulp-test-skia-surface PRIVATE PULP_HAS_SKIA=1)
            target_include_directories(pulp-test-skia-surface PRIVATE ${SKIA_INCLUDE_DIRS})
            if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
                target_include_directories(pulp-test-skia-surface PRIVATE
                    "${SKIA_INCLUDE_DIRS}/dawn")
            endif()
        endif()
        catch_discover_tests(pulp-test-skia-surface ${PULP_GPU_TEST_DISCOVERY_ARGS})

        # The glyph preblend every Skia surface is created with: selection rule,
        # props, and that retained layers, screenshots and GPU surfaces carry it.
        # The raster cases run everywhere; the GPU cases skip without an adapter.
        add_executable(pulp-test-text-raster-policy test_text_raster_policy.cpp)
        target_link_libraries(pulp-test-text-raster-policy PRIVATE
            pulp::render pulp::view Catch2::Catch2WithMain)
        target_compile_definitions(pulp-test-text-raster-policy PRIVATE
            PULP_TEST_JETBRAINS_TTF="${CMAKE_SOURCE_DIR}/external/fonts/JetBrainsMono-Regular.ttf")
        if(PULP_HAS_SKIA)
            target_compile_definitions(pulp-test-text-raster-policy PRIVATE PULP_HAS_SKIA=1)
            target_include_directories(pulp-test-text-raster-policy PRIVATE ${SKIA_INCLUDE_DIRS})
        endif()
        pulp_test_data(pulp-test-text-raster-policy NO_DEFINE
            PATHS external/fonts/JetBrainsMono-Regular.ttf)
        catch_discover_tests(pulp-test-text-raster-policy ${PULP_GPU_TEST_DISCOVERY_ARGS})

        # HeadlessSurface CI wrapper: one-call offscreen Dawn/Skia helper
        # for golden-test fixtures. Compiles on every
        # build; runtime cases gate on PULP_HAS_SKIA && __APPLE__ at the
        # source level and otherwise soft-skip when no Dawn adapter is
        # available. Needs Skia headers directly for the SkPngEncoder /
        # SkPixmap symbols the wrapper uses to PNG-encode the readback.
        add_executable(pulp-test-headless-surface test_headless_surface.cpp)
        target_link_libraries(pulp-test-headless-surface PRIVATE
            pulp::render pulp::canvas Catch2::Catch2WithMain)
        if(PULP_HAS_SKIA)
            target_compile_definitions(pulp-test-headless-surface PRIVATE
                PULP_HAS_SKIA=1)
            target_include_directories(pulp-test-headless-surface PRIVATE
                ${SKIA_INCLUDE_DIRS})
        endif()
        catch_discover_tests(pulp-test-headless-surface
            ${PULP_GPU_TEST_DISCOVERY_ARGS})

        # Typed GPU pass API. The pure suite (format table, tier, readback layout,
        # diagnostics) needs no device. The GPU suite draws on a native adapter
        # and SKIPs without one; its validation cases fall back to Dawn's Null
        # adapter, which still runs the WGSL compiler.
        pulp_add_test_suite(pulp-test-gpu-capabilities
            SOURCES test_gpu_capabilities.cpp
            LIBRARIES pulp::render
            INCLUDE_DIRS ${PROJECT_SOURCE_DIR}/core/render/src)
        add_executable(pulp-test-gpu-pass test_gpu_pass.cpp)
        target_link_libraries(pulp-test-gpu-pass PRIVATE
            pulp::render pulp::canvas Catch2::Catch2WithMain)
        # The readback case calls the shared detail::read_padded_buffer helper.
        target_include_directories(pulp-test-gpu-pass PRIVATE
            ${PROJECT_SOURCE_DIR}/core/render/src)
        if(PULP_HAS_SKIA)
            target_include_directories(pulp-test-gpu-pass PRIVATE ${SKIA_INCLUDE_DIRS})
            if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
                target_include_directories(pulp-test-gpu-pass PRIVATE "${SKIA_INCLUDE_DIRS}/dawn")
            endif()
        endif()
        catch_discover_tests(pulp-test-gpu-pass ${PULP_GPU_TEST_DISCOVERY_ARGS})
    endif()

    # pulp_add_wgsl_shaders' validator must reject a broken shader and accept
    # a valid one; 77 (no Null adapter on the host) is a skip.
    if(TARGET pulp-wgsl-validate)
        add_test(NAME pulp-wgsl-validate-accepts-valid
            COMMAND pulp-wgsl-validate
                    "${PROJECT_SOURCE_DIR}/core/render/shaders/renderer3d_scene.wgsl")
        add_test(NAME pulp-wgsl-validate-rejects-invalid
            COMMAND pulp-wgsl-validate
                    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/wgsl/invalid_identifier.wgsl")
        add_test(NAME pulp-wgsl-validate-creates-stamp-dir
            COMMAND ${CMAKE_COMMAND}
                    "-DVALIDATOR=$<TARGET_FILE:pulp-wgsl-validate>"
                    "-DSHADER=${PROJECT_SOURCE_DIR}/core/render/shaders/renderer3d_scene.wgsl"
                    "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/wgsl-stamp-dir-test"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/wgsl/check_stamp_dir.cmake")
        set_tests_properties(pulp-wgsl-validate-creates-stamp-dir PROPERTIES
            RESOURCE_LOCK pulp_gpu LABELS "render;wgsl" TIMEOUT 60)
        set_tests_properties(pulp-wgsl-validate-accepts-valid PROPERTIES
            SKIP_RETURN_CODE 77 RESOURCE_LOCK pulp_gpu LABELS "render;wgsl" TIMEOUT 60)
        # Inverting the exit status would let a skip read as a pass, so the
        # test passes only on the positioned diagnostic, which proves the
        # compiler ran and rejected the file.
        set_tests_properties(pulp-wgsl-validate-rejects-invalid PROPERTIES
            SKIP_REGULAR_EXPRESSION "WGSL was not validated"
            PASS_REGULAR_EXPRESSION "invalid_identifier\\.wgsl:3:[0-9]+: error: .*colour"
            RESOURCE_LOCK pulp_gpu LABELS "render;wgsl" TIMEOUT 60)
    endif()

    # Drives the 2D renderer, which the in-tree Vellum UI mode serves from Vellum.
    pulp_test_retired_in_vellum_mode(pulp-test-runtime-effect-names-gpu _pulp_retired)
    if(NOT _pulp_retired)
        # Caller SkSL whose locals share Graphite's runtime-effect parameter names
        # (pos, inColor, destColor), drawn and read back on offscreen Graphite
        # against a control shader.
        add_executable(pulp-test-runtime-effect-names-gpu
            test_runtime_effect_names_gpu.cpp)
        target_link_libraries(pulp-test-runtime-effect-names-gpu PRIVATE
            pulp::render pulp::canvas Catch2::Catch2WithMain)
        if(PULP_HAS_SKIA)
            target_compile_definitions(pulp-test-runtime-effect-names-gpu PRIVATE
                PULP_HAS_SKIA=1)
            target_include_directories(pulp-test-runtime-effect-names-gpu PRIVATE
                ${SKIA_INCLUDE_DIRS})
        endif()
        catch_discover_tests(pulp-test-runtime-effect-names-gpu
            ${PULP_GPU_TEST_DISCOVERY_ARGS})
    endif()

    # Direct native Metal availability/timing probe. This is test-only: it
    # establishes the host capability before any production backend integration.
    if(APPLE AND NOT IOS AND NOT PULP_IOS)
        add_executable(pulp-test-native-metal-compute
            test_metal_native_compute.mm)
        target_link_libraries(pulp-test-native-metal-compute PRIVATE
            "-framework Metal" "-framework Foundation")
        add_test(NAME pulp-test-native-metal-compute
            COMMAND pulp-test-native-metal-compute)
        set_tests_properties(pulp-test-native-metal-compute PROPERTIES
            RESOURCE_LOCK pulp_gpu
            SKIP_RETURN_CODE 77
            TIMEOUT 20)

        # Matched Dawn-vs-native-Metal comparator (WP-Q): the same convolution
        # program on both sides, paced, idle and under a Skia render load.
        # Test-only; never runs from an audio callback. The ctest is a short
        # smoke plus the planted unmatched-kernel negative; the campaign runs
        # through tools/scripts/gpu_audio_comparator_v2.py run.
        add_executable(pulp-test-native-metal-audio-comparator
            test_metal_native_audio_comparator.mm)
        target_link_libraries(pulp-test-native-metal-audio-comparator PRIVATE
            "-framework Metal" "-framework Foundation" pulp::gpu-audio)
        target_compile_options(pulp-test-native-metal-audio-comparator PRIVATE -fobjc-arc)
        target_include_directories(pulp-test-native-metal-audio-comparator PRIVATE
            "${PROJECT_SOURCE_DIR}/core/gpu_audio/src")
        set(_pulp_comparator_dawn_sha "")
        if(TARGET pulp-gpu-audio)
            get_target_property(_pulp_comparator_dawn_sha pulp-gpu-audio
                PULP_PROVIDER_expected_dawn_sha)
            if(NOT _pulp_comparator_dawn_sha)
                set(_pulp_comparator_dawn_sha "")
            endif()
        endif()
        # Hash the provider WGSL at configure time: that is the WGSL compiled into
        # pulp-gpu-audio, and the comparator refuses a run whose source tree
        # disagrees with it.
        set(_pulp_comparator_provider
            "${PROJECT_SOURCE_DIR}/core/gpu_audio/src/detail/dawn_shared_io_provider.cpp")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${_pulp_comparator_provider}")
        file(READ "${_pulp_comparator_provider}" _pulp_comparator_src)
        foreach(_kernel Fft Mul)
            string(TOUPPER "${_kernel}" _kernel_upper)
            set(_pulp_comparator_${_kernel_upper} "")
            set(_marker "constexpr auto kSharedIo${_kernel}Wgsl = R\"wgsl(")
            string(FIND "${_pulp_comparator_src}" "${_marker}" _begin)
            if(_begin GREATER -1)
                string(LENGTH "${_marker}" _marker_length)
                math(EXPR _begin "${_begin} + ${_marker_length}")
                string(SUBSTRING "${_pulp_comparator_src}" ${_begin} -1 _rest)
                string(FIND "${_rest}" ")wgsl\"" _end)
                if(_end GREATER -1)
                    string(SUBSTRING "${_rest}" 0 ${_end} _body)
                    string(SHA256 _pulp_comparator_${_kernel_upper} "${_body}")
                endif()
            endif()
        endforeach()
        target_compile_definitions(pulp-test-native-metal-audio-comparator PRIVATE
            PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_comparator_dawn_sha}"
            PULP_GPU_AUDIO_PROVIDER_SOURCE="${_pulp_comparator_provider}"
            PULP_COMPARATOR_BUILD_FFT_WGSL_SHA256="${_pulp_comparator_FFT}"
            PULP_COMPARATOR_BUILD_MUL_WGSL_SHA256="${_pulp_comparator_MUL}")
        unset(_pulp_comparator_dawn_sha)
        unset(_pulp_comparator_src)
        # The kernel digest reads the WGSL the provider compiles from its source.
        pulp_test_data(pulp-test-native-metal-audio-comparator NO_DEFINE
            PATHS core/gpu_audio/src/detail/dawn_shared_io_provider.cpp)
        # The render load uses Pulp's 2D renderer; in the in-tree Vellum UI mode
        # pulp::render and pulp::canvas name Vellum's, so the load is left out.
        if(PULP_HAS_SKIA AND TARGET pulp::render AND TARGET pulp::canvas
                AND NOT PULP_UI_FROM_VELLUM_IN_TREE)
            target_link_libraries(pulp-test-native-metal-audio-comparator PRIVATE
                pulp::render pulp::canvas)
            target_compile_definitions(pulp-test-native-metal-audio-comparator PRIVATE
                PULP_COMPARATOR_HAS_RENDER_LOAD=1)
        endif()
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME pulp-test-native-metal-audio-comparator
            COMMAND "${Python3_EXECUTABLE}"
                "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_comparator_v2.py" smoke
                --binary "$<TARGET_FILE:pulp-test-native-metal-audio-comparator>"
                --out-dir "${CMAKE_CURRENT_BINARY_DIR}/gpu-audio-comparator-smoke")
        set_tests_properties(pulp-test-native-metal-audio-comparator PROPERTIES
            RESOURCE_LOCK pulp_gpu
            SKIP_RETURN_CODE 77
            TIMEOUT 300)
    endif()

    # GPU compute tests.
    add_executable(pulp-test-gpu-compute test_gpu_compute.cpp)
    target_link_libraries(pulp-test-gpu-compute PRIVATE pulp::gpu-compute pulp::signal Catch2::Catch2WithMain
        pulp-test-gpu-expectation)
    # On Vellum's provider library the suite is a plain consumer of the public
    # GpuCompute API, with nothing registering Dawn's bootstrap but the device
    # layer itself, which does it as the image loads.
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        target_compile_definitions(pulp-test-gpu-compute PRIVATE PULP_TEST_DAWN_FROM_PROVIDER=1)
    endif()
    catch_discover_tests(pulp-test-gpu-compute ${PULP_GPU_TEST_DISCOVERY_ARGS})

    # Read the production library identity; probes do not initialize it.
    if(APPLE AND NOT IOS AND NOT PULP_IOS AND PULP_SKIA_PROVIDES_DAWN)
        foreach(key expected_dawn_sha asset_sha256 dawn_archive_sha256 dawn_header
                    identity_dir configure_receipt prelink_receipt bound_receipt)
            get_target_property(_pulp_gpu_audio_${key} pulp-gpu-audio "PULP_PROVIDER_${key}")
        endforeach()
        add_executable(pulp-gpu-host-mapped-pointer-probe
            test_gpu_host_mapped_pointer_probe.cpp)
        target_link_libraries(pulp-gpu-host-mapped-pointer-probe PRIVATE
            "${PULP_SKIA_DAWN_ARCHIVE}"
            "-framework Metal"
            "-framework Foundation"
            "-framework IOKit"
            "-framework IOSurface"
            "-framework QuartzCore"
            objc)
        target_include_directories(pulp-gpu-host-mapped-pointer-probe PRIVATE
            ${SKIA_INCLUDE_DIRS})
        if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
            target_include_directories(pulp-gpu-host-mapped-pointer-probe PRIVATE
                "${SKIA_INCLUDE_DIRS}/dawn")
        endif()
        target_compile_definitions(pulp-gpu-host-mapped-pointer-probe PRIVATE
            PULP_GPU_AUDIO_PROVIDER_ASSET_SHA256="${_pulp_gpu_audio_asset_sha256}"
            PULP_GPU_AUDIO_DAWN_ARCHIVE_SHA256="${_pulp_gpu_audio_dawn_archive_sha256}"
            PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_gpu_audio_expected_dawn_sha}"
            PULP_GPU_AUDIO_BUILD_TYPE="$<CONFIG>")
        if(PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
            pulp_gpu_proof_begin()
            find_package(Python3 REQUIRED COMPONENTS Interpreter)
            set_property(TARGET pulp-gpu-host-mapped-pointer-probe APPEND PROPERTY
                LINK_DEPENDS
                    "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/fetch_skia_for_release.py"
                    "${_pulp_gpu_audio_configure_receipt}"
                    "${_pulp_gpu_audio_dawn_header}"
                    "${PULP_SKIA_DAWN_ARCHIVE}"
                    "${SKIA_DIR}/.skia-asset-sha256"
                    "${SKIA_DIR}/.skia-generation-manifest.json"
                    "${SKIA_DIR}/.skia-source-archive.zip")
            add_custom_command(TARGET pulp-gpu-host-mapped-pointer-probe PRE_LINK
                COMMAND "${CMAKE_COMMAND}" -E make_directory
                    "${_pulp_gpu_audio_identity_dir}/$<CONFIG>"
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    prelink
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --result "${_pulp_gpu_audio_prelink_receipt}"
                VERBATIM)
            add_custom_command(TARGET pulp-gpu-host-mapped-pointer-probe POST_BUILD
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    bind
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --prelink-receipt "${_pulp_gpu_audio_prelink_receipt}"
                    --executable "$<TARGET_FILE:pulp-gpu-host-mapped-pointer-probe>"
                    --result "${_pulp_gpu_audio_bound_receipt}"
                VERBATIM)
            add_test(NAME pulp-gpu-audio-provider-identity
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    verify
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --prelink-receipt "${_pulp_gpu_audio_prelink_receipt}"
                    --executable "$<TARGET_FILE:pulp-gpu-host-mapped-pointer-probe>"
                    --receipt "${_pulp_gpu_audio_bound_receipt}")
            set_tests_properties(pulp-gpu-audio-provider-identity PROPERTIES
                FIXTURES_SETUP pulp_gpu_audio_provider_identity
                TIMEOUT 60)
            pulp_gpu_proof_end()
        endif()
        add_test(NAME pulp-gpu-host-mapped-pointer-probe
            COMMAND pulp-gpu-host-mapped-pointer-probe)
        add_test(NAME pulp-gpu-host-mapped-pointer-oracle-negative-control
            COMMAND pulp-gpu-host-mapped-pointer-probe
                --verify-oracle-negative-control)
        add_test(NAME pulp-gpu-host-mapped-pointer-feature-gate-negative-control
            COMMAND pulp-gpu-host-mapped-pointer-probe
                --verify-feature-gate-negative-control)
        add_test(NAME pulp-gpu-host-mapped-pointer-write-buffer-counter-negative-control
            COMMAND pulp-gpu-host-mapped-pointer-probe
                --verify-write-buffer-counter-negative-control)
        add_test(NAME pulp-gpu-host-mapped-pointer-copy-buffer-counter-negative-control
            COMMAND pulp-gpu-host-mapped-pointer-probe
                --verify-copy-buffer-counter-negative-control)
        add_test(NAME pulp-gpu-host-mapped-pointer-map-async-counter-negative-control
            COMMAND pulp-gpu-host-mapped-pointer-probe
                --verify-map-async-counter-negative-control)
        if(_pulp_gpu_audio_target_is_arm64)
            add_test(NAME pulp-gpu-host-mapped-pointer-provider-negative-control
                COMMAND "${CMAKE_COMMAND}"
                    "-DPROBE=$<TARGET_FILE:pulp-gpu-host-mapped-pointer-probe>"
                    -P "${CMAKE_SOURCE_DIR}/test/cmake/verify_gpu_audio_provider_mismatch.cmake")
            set_tests_properties(
                pulp-gpu-host-mapped-pointer-provider-negative-control
                PROPERTIES
                    RESOURCE_LOCK pulp_gpu
                    TIMEOUT 20)
        endif()
        set_tests_properties(
            pulp-gpu-host-mapped-pointer-probe
            pulp-gpu-host-mapped-pointer-oracle-negative-control
            pulp-gpu-host-mapped-pointer-feature-gate-negative-control
            pulp-gpu-host-mapped-pointer-write-buffer-counter-negative-control
            pulp-gpu-host-mapped-pointer-copy-buffer-counter-negative-control
            pulp-gpu-host-mapped-pointer-map-async-counter-negative-control
            PROPERTIES
                RESOURCE_LOCK pulp_gpu
                SKIP_RETURN_CODE 77
                TIMEOUT 20)
        if(PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF)
            pulp_gpu_proof_begin()
            # The host-mapped pointer tests above are ordinary gate tests, not
            # gpu-proof: they check the linked Dawn revision themselves at run
            # time and never read the bound identity receipt. Requiring the
            # identity fixture here would make ctest pull that gpu-proof setup
            # into every selection that runs them, including the gate.

            add_executable(pulp-gpu-dawn-shared-io-provider-probe
                test_gpu_dawn_shared_io_provider_probe.cpp)
            add_dependencies(pulp-gpu-dawn-shared-io-provider-probe
                pulp-gpu-host-mapped-pointer-probe)
            target_link_libraries(pulp-gpu-dawn-shared-io-provider-probe PRIVATE
                pulp::gpu-audio)
            target_include_directories(pulp-gpu-dawn-shared-io-provider-probe PRIVATE
                "${PROJECT_SOURCE_DIR}/core/gpu_audio/src")
            target_include_directories(pulp-gpu-dawn-shared-io-provider-probe PRIVATE
                ${SKIA_INCLUDE_DIRS})
            if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
                target_include_directories(pulp-gpu-dawn-shared-io-provider-probe PRIVATE
                    "${SKIA_INCLUDE_DIRS}/dawn")
            endif()
            target_compile_definitions(pulp-gpu-dawn-shared-io-provider-probe PRIVATE
                PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_gpu_audio_expected_dawn_sha}")
            set(_pulp_gpu_audio_shared_prelink_receipt
                "${_pulp_gpu_audio_identity_dir}/$<CONFIG>/shared-io-pre-link.json")
            set(_pulp_gpu_audio_shared_bound_receipt
                "${_pulp_gpu_audio_identity_dir}/$<CONFIG>/shared-io-bound.json")
            set_property(TARGET pulp-gpu-dawn-shared-io-provider-probe APPEND PROPERTY
                LINK_DEPENDS
                    "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/fetch_skia_for_release.py"
                    "${_pulp_gpu_audio_configure_receipt}"
                    "${_pulp_gpu_audio_dawn_header}"
                    "${PULP_SKIA_DAWN_ARCHIVE}"
                    "${SKIA_DIR}/.skia-asset-sha256"
                    "${SKIA_DIR}/.skia-generation-manifest.json"
                    "${SKIA_DIR}/.skia-source-archive.zip")
            add_custom_command(TARGET pulp-gpu-dawn-shared-io-provider-probe PRE_LINK
                COMMAND "${CMAKE_COMMAND}" -E make_directory
                    "${_pulp_gpu_audio_identity_dir}/$<CONFIG>"
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    prelink
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --result "${_pulp_gpu_audio_shared_prelink_receipt}"
                VERBATIM)
            add_custom_command(TARGET pulp-gpu-dawn-shared-io-provider-probe POST_BUILD
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    bind
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --prelink-receipt "${_pulp_gpu_audio_shared_prelink_receipt}"
                    --executable "$<TARGET_FILE:pulp-gpu-dawn-shared-io-provider-probe>"
                    --result "${_pulp_gpu_audio_shared_bound_receipt}"
                VERBATIM)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-identity
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    verify
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --prelink-receipt "${_pulp_gpu_audio_shared_prelink_receipt}"
                    --executable "$<TARGET_FILE:pulp-gpu-dawn-shared-io-provider-probe>"
                    --receipt "${_pulp_gpu_audio_shared_bound_receipt}")
            set_tests_properties(pulp-gpu-dawn-shared-io-provider-identity PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_audio_provider_identity
                FIXTURES_SETUP pulp_gpu_dawn_shared_io_provider_identity
                TIMEOUT 60)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-probe
                COMMAND pulp-gpu-dawn-shared-io-provider-probe --strict)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-wait-any
                COMMAND pulp-gpu-dawn-shared-io-provider-probe --strict
                    --completion-policy=wait-any)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-timed-wait-any
                COMMAND pulp-gpu-dawn-shared-io-provider-probe --strict
                    --completion-policy=timed-wait-any --completion-wait-ns=1000000)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-wait-any-delay
                COMMAND pulp-gpu-dawn-shared-io-provider-probe --strict
                    --scenario=delay-completion --completion-policy=wait-any)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-wait-any-timeout-recovery
                COMMAND pulp-gpu-dawn-shared-io-provider-probe --strict
                    --scenario=wait-any-timeout --completion-policy=wait-any)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-wait-any-error-recovery
                COMMAND pulp-gpu-dawn-shared-io-provider-probe --strict
                    --scenario=wait-any-error --completion-policy=wait-any)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-wait-any-batch
                COMMAND pulp-gpu-dawn-shared-io-provider-probe --strict
                    --scenario=wait-any-batch --completion-policy=wait-any)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-completion-wait-bound
                COMMAND pulp-gpu-dawn-shared-io-provider-probe
                    --verify-completion-wait-bound)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-timestamp-import-bound
                COMMAND pulp-gpu-dawn-shared-io-provider-probe
                    --verify-timestamp-import-bound)
            add_test(NAME pulp-gpu-dawn-shared-io-provider-timestamp-staged
                COMMAND pulp-gpu-dawn-shared-io-provider-probe --strict
                    --timestamp-staged)
            set_tests_properties(pulp-gpu-dawn-shared-io-provider-probe PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                RESOURCE_LOCK pulp_gpu
                TIMEOUT 20)
            set_tests_properties(
                pulp-gpu-dawn-shared-io-provider-wait-any
                pulp-gpu-dawn-shared-io-provider-timed-wait-any
                pulp-gpu-dawn-shared-io-provider-wait-any-delay
                pulp-gpu-dawn-shared-io-provider-wait-any-timeout-recovery
                pulp-gpu-dawn-shared-io-provider-wait-any-error-recovery
                pulp-gpu-dawn-shared-io-provider-completion-wait-bound
                pulp-gpu-dawn-shared-io-provider-timestamp-import-bound
                pulp-gpu-dawn-shared-io-provider-timestamp-staged
                PROPERTIES
                    FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                    RESOURCE_LOCK pulp_gpu
                    TIMEOUT 20)
            set_tests_properties(pulp-gpu-dawn-shared-io-provider-wait-any-batch PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                RESOURCE_LOCK pulp_gpu
                TIMEOUT 60)

            add_test(NAME pulp-gpu-dawn-shared-io-provider-lifecycle
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/test/verify_gpu_dawn_shared_io_provider.py"
                    --probe "$<TARGET_FILE:pulp-gpu-dawn-shared-io-provider-probe>")
            set_tests_properties(pulp-gpu-dawn-shared-io-provider-lifecycle PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                RESOURCE_LOCK pulp_gpu
                TIMEOUT 60)

            # Exact-provider Forge convolution route probe. This target is
            # deliberately opt-in: it links the host catalog only when the
            # GPU Forge realization is enabled, and it is admitted behind the
            # authenticated provider fixture above. The probe drives paced
            # callbacks through the concrete catalog factory, verifies
            # sample-rate conversion, arbitrary callback partitions, in-place
            # aliasing, PDC, block-boundary automation, finite output, and
            # callback-selected GPU delivery on both lanes.
            if(PULP_HOST_ENABLE_GPU_CONVOLUTION)
                add_executable(pulp-gpu-convolution-reverb-probe
                    test_gpu_convolution_reverb_probe.cpp)
                # Match the catalog exporter's C++23 consumer: inline array
                # initialization must not require the private Lane definition.
                target_compile_features(pulp-gpu-convolution-reverb-probe PRIVATE cxx_std_23)
                target_link_libraries(pulp-gpu-convolution-reverb-probe PRIVATE
                    pulp::host pulp::gpu-audio)
                target_include_directories(pulp-gpu-convolution-reverb-probe PRIVATE
                    "${PROJECT_SOURCE_DIR}/core/gpu_audio/src")
                add_dependencies(pulp-gpu-convolution-reverb-probe
                    pulp-gpu-dawn-shared-io-provider-probe)
                add_test(NAME pulp-gpu-convolution-reverb-probe
                    COMMAND pulp-gpu-convolution-reverb-probe)
                set_tests_properties(pulp-gpu-convolution-reverb-probe PROPERTIES
                    FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                    RESOURCE_LOCK pulp_gpu
                    TIMEOUT 120)
            endif()

            add_executable(pulp-gpu-shared-io-private-convolution-probe
                test_gpu_shared_io_private_convolution_probe.cpp)
            target_link_libraries(pulp-gpu-shared-io-private-convolution-probe PRIVATE
                pulp::gpu-audio)
            target_include_directories(pulp-gpu-shared-io-private-convolution-probe PRIVATE
                ../core/gpu_audio/src)
            target_include_directories(pulp-gpu-shared-io-private-convolution-probe PRIVATE
                ${SKIA_INCLUDE_DIRS})
            if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
                target_include_directories(pulp-gpu-shared-io-private-convolution-probe PRIVATE
                    "${SKIA_INCLUDE_DIRS}/dawn")
            endif()
            add_dependencies(pulp-gpu-shared-io-private-convolution-probe
                pulp-gpu-dawn-shared-io-provider-probe)
            add_test(NAME pulp-gpu-shared-io-private-convolution-probe
                COMMAND pulp-gpu-shared-io-private-convolution-probe)
            add_test(NAME pulp-gpu-shared-io-private-convolution-prepare-scope-negative-control
                COMMAND pulp-gpu-shared-io-private-convolution-probe
                    --scenario=prepare-scope-failure)
            add_test(NAME pulp-gpu-shared-io-private-convolution-submit-scope-negative-control
                COMMAND pulp-gpu-shared-io-private-convolution-probe
                    --scenario=submit-scope-failure)
            set_tests_properties(pulp-gpu-shared-io-private-convolution-probe PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                RESOURCE_LOCK pulp_gpu
                TIMEOUT 60)
            set_tests_properties(
                pulp-gpu-shared-io-private-convolution-prepare-scope-negative-control
                pulp-gpu-shared-io-private-convolution-submit-scope-negative-control
                PROPERTIES
                    FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                    RESOURCE_LOCK pulp_gpu
                    TIMEOUT 60)

            if(PULP_GPU_AUDIO_ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER)
                add_executable(pulp-gpu-shared-io-paced-convolution-probe
                    test_gpu_shared_io_paced_convolution_probe.cpp)
                target_link_libraries(pulp-gpu-shared-io-paced-convolution-probe PRIVATE
                    pulp::gpu-audio)
                target_include_directories(pulp-gpu-shared-io-paced-convolution-probe PRIVATE
                    ../core/gpu_audio/src)
                add_dependencies(pulp-gpu-shared-io-paced-convolution-probe
                    pulp-gpu-dawn-shared-io-provider-probe)
                # The paced P2 target's identity fixture verifies the
                # host-mapped provider executable as well as the shared-I/O
                # probe.  Keep the fixture executable in the focused build
                # closure; otherwise CTest discovers the identity test with a
                # generator-expression path to an unbuilt binary and fails
                # closed as provider_path_missing before the shared provider
                # fixture can run.
                add_dependencies(pulp-gpu-shared-io-paced-convolution-probe
                    pulp-gpu-host-mapped-pointer-probe)
                # Carry the exact provider bindings already authenticated for
                # pulp-gpu-audio into the private campaign probe. Empty values
                # remain explicit and fail closed in its raw receipt.
                get_target_property(_pulp_paced_asset_sha pulp-gpu-audio
                    PULP_PROVIDER_asset_sha256)
                get_target_property(_pulp_paced_archive_sha pulp-gpu-audio
                    PULP_PROVIDER_dawn_archive_sha256)
                set(_pulp_paced_manifest_sha "")
                get_target_property(_pulp_paced_configure_receipt pulp-gpu-audio
                    PULP_PROVIDER_configure_receipt)
                if(_pulp_paced_configure_receipt AND
                   EXISTS "${_pulp_paced_configure_receipt}")
                    file(READ "${_pulp_paced_configure_receipt}" _pulp_paced_identity_json)
                    string(JSON _pulp_paced_manifest_sha ERROR_VARIABLE
                        _pulp_paced_manifest_error GET "${_pulp_paced_identity_json}"
                        manifest_sha256)
                    if(_pulp_paced_manifest_error)
                        set(_pulp_paced_manifest_sha "")
                    endif()
                endif()
                target_compile_definitions(pulp-gpu-shared-io-paced-convolution-probe PRIVATE
                    PULP_GPU_AUDIO_PROVIDER_ASSET_SHA256="${_pulp_paced_asset_sha}"
                    PULP_GPU_AUDIO_DAWN_ARCHIVE_SHA256="${_pulp_paced_archive_sha}"
                    PULP_GPU_AUDIO_PROVIDER_MANIFEST_SHA256="${_pulp_paced_manifest_sha}")
                add_test(NAME pulp-gpu-shared-io-paced-convolution-probe
                    COMMAND "${Python3_EXECUTABLE}"
                        "${PROJECT_SOURCE_DIR}/test/verify_gpu_shared_io_paced_convolution.py"
                        --probe "$<TARGET_FILE:pulp-gpu-shared-io-paced-convolution-probe>")
                set_tests_properties(pulp-gpu-shared-io-paced-convolution-probe PROPERTIES
                    FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                    RESOURCE_LOCK pulp_gpu
                    SKIP_RETURN_CODE 77
                    TIMEOUT 150)

                # Reach the authoritative P2 matrix driver in the configured
                # test graph without starting its 16,000,000-block hardware
                # campaign. This contract invocation proves that the driver
                # exposes all slots/leads, cold/steady runs, and the required
                # measured-block denominator; physical execution remains an
                # explicit operator action with an authenticated provider.
                add_test(NAME pulp-gpu-audio-p2-campaign-contract
                    COMMAND "${Python3_EXECUTABLE}"
                        "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_p2_campaign.py"
                        --plan-only)
                set_tests_properties(pulp-gpu-audio-p2-campaign-contract PROPERTIES
                    TIMEOUT 10)
            endif()

            # This goes through the private session factory rather than
            # driving the plan and executor separately: one real provider
            # creates its paired program, the session owns both, and callback
            # ingress/egress stays free of GPU transfers.
            add_executable(pulp-gpu-shared-io-convolution-session-probe
                test_gpu_shared_io_convolution_session_probe.cpp)
            target_link_libraries(pulp-gpu-shared-io-convolution-session-probe PRIVATE
                pulp::gpu-audio)
            target_include_directories(pulp-gpu-shared-io-convolution-session-probe PRIVATE
                ../core/gpu_audio/src)
            target_include_directories(pulp-gpu-shared-io-convolution-session-probe PRIVATE
                ${SKIA_INCLUDE_DIRS})
            if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
                target_include_directories(pulp-gpu-shared-io-convolution-session-probe PRIVATE
                    "${SKIA_INCLUDE_DIRS}/dawn")
            endif()
            target_compile_definitions(pulp-gpu-shared-io-convolution-session-probe PRIVATE
                PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_gpu_audio_expected_dawn_sha}")
            add_dependencies(pulp-gpu-shared-io-convolution-session-probe
                pulp-gpu-dawn-shared-io-provider-probe)
            add_test(NAME pulp-gpu-shared-io-convolution-session-probe
                COMMAND pulp-gpu-shared-io-convolution-session-probe)
            add_test(NAME pulp-gpu-shared-io-convolution-session-prepare-scope-negative-control
                COMMAND pulp-gpu-shared-io-convolution-session-probe
                    --scenario=prepare-scope-failure)
            add_test(NAME pulp-gpu-shared-io-convolution-session-submit-scope-negative-control
                COMMAND pulp-gpu-shared-io-convolution-session-probe
                    --scenario=submit-scope-failure)
            set_tests_properties(
                pulp-gpu-shared-io-convolution-session-probe
                pulp-gpu-shared-io-convolution-session-prepare-scope-negative-control
                pulp-gpu-shared-io-convolution-session-submit-scope-negative-control
                PROPERTIES
                    FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                    RESOURCE_LOCK pulp_gpu
                    TIMEOUT 60)

            # The provider conformance kit instantiated for the physical Dawn
            # provider (the fake instantiation runs on every lane). Its receipt
            # must derive kind=real from an authenticated identity, skip no
            # scenario and carry a Dawn imported/staged pair. Catch2 exits 4
            # when the device is unavailable; that run deletes the receipt
            # first, so the verify step then skips (77) instead of reading a
            # stale file.
            add_executable(pulp-test-gpu-dawn-shared-io-provider-conformance
                test_gpu_dawn_shared_io_provider_conformance.cpp)
            target_link_libraries(pulp-test-gpu-dawn-shared-io-provider-conformance PRIVATE
                pulp::gpu-audio Catch2::Catch2WithMain pulp-test-gpu-expectation)
            target_include_directories(pulp-test-gpu-dawn-shared-io-provider-conformance PRIVATE
                ../core/gpu_audio/src)
            target_compile_definitions(pulp-test-gpu-dawn-shared-io-provider-conformance PRIVATE
                PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_gpu_audio_expected_dawn_sha}")
            add_dependencies(pulp-test-gpu-dawn-shared-io-provider-conformance
                pulp-gpu-dawn-shared-io-provider-probe)
            set(_pulp_gpu_dawn_conformance_receipt
                "${CMAKE_CURRENT_BINARY_DIR}/gpu-audio-provider-conformance-dawn.json")
            add_test(NAME pulp-test-gpu-dawn-shared-io-provider-conformance
                COMMAND "${CMAKE_COMMAND}" -E env
                    "PULP_PROVIDER_CONFORMANCE_RECEIPT=${_pulp_gpu_dawn_conformance_receipt}"
                    $<TARGET_FILE:pulp-test-gpu-dawn-shared-io-provider-conformance>)
            set_tests_properties(pulp-test-gpu-dawn-shared-io-provider-conformance PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                FIXTURES_SETUP pulp_gpu_dawn_provider_conformance_receipt
                RESOURCE_LOCK pulp_gpu
                SKIP_RETURN_CODE 4
                TIMEOUT 300)
            add_test(NAME pulp-gpu-dawn-provider-conformance-receipt-verify
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/validation/verify_gpu_audio_provider_conformance.py"
                    "${_pulp_gpu_dawn_conformance_receipt}" --forbid-skips --require-pair
                    --require-kind real --skip-if-missing)
            set_tests_properties(pulp-gpu-dawn-provider-conformance-receipt-verify PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_provider_conformance_receipt
                SKIP_RETURN_CODE 77
                TIMEOUT 30)

            # Bounded private one-stream WaveNet qualification. This probe is
            # admitted only after exact provider identity and exercises the
            # resident causal plan, imported audio-slot accounting, CPU oracle,
            # late-result rejection, explicit reprime, immutable receipt
            # digest, and admission-time loss and refusal on the stamped node. It has no installed/public provider or generic runtime
            # surface; unavailable physical Dawn remains a typed skip (77).
            add_executable(pulp-gpu-dawn-wavenet-qualification
                test_gpu_dawn_wavenet_qualification.cpp)
            target_link_libraries(pulp-gpu-dawn-wavenet-qualification PRIVATE
                pulp::gpu-audio)
            target_include_directories(pulp-gpu-dawn-wavenet-qualification PRIVATE
                ../core/gpu_audio/src)
            target_include_directories(pulp-gpu-dawn-wavenet-qualification PRIVATE
                ${SKIA_INCLUDE_DIRS})
            if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
                target_include_directories(pulp-gpu-dawn-wavenet-qualification PRIVATE
                    "${SKIA_INCLUDE_DIRS}/dawn")
            endif()
            target_compile_definitions(pulp-gpu-dawn-wavenet-qualification PRIVATE
                PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_gpu_audio_expected_dawn_sha}")
            add_dependencies(pulp-gpu-dawn-wavenet-qualification
                pulp-gpu-dawn-shared-io-provider-probe)
            # Real-Dawn campaign for the WaveNet node's watchdog window: per-block
            # silence in callback blocks and wall time behind the production
            # session and transport worker, true-hang detection latency, and
            # which cause latches first at each capacity. A measurement tool,
            # not a ctest.
            add_executable(pulp-gpu-dawn-wavenet-watchdog-campaign
                test_gpu_dawn_wavenet_watchdog_campaign.mm)
            target_link_libraries(pulp-gpu-dawn-wavenet-watchdog-campaign PRIVATE
                pulp::gpu-audio "-framework Foundation")
            target_include_directories(pulp-gpu-dawn-wavenet-watchdog-campaign PRIVATE
                ../core/gpu_audio/src)
            target_compile_definitions(pulp-gpu-dawn-wavenet-watchdog-campaign PRIVATE
                PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_gpu_audio_expected_dawn_sha}")
            # Bind this qualification executable to the exact provider inputs
            # just as the shared-I/O probe is bound. A passing runtime result
            # is not sufficient when the executable could have been relinked
            # against a different Dawn archive.
            set(_pulp_gpu_audio_wavenet_prelink_receipt
                "${_pulp_gpu_audio_identity_dir}/$<CONFIG>/wavenet-pre-link.json")
            set(_pulp_gpu_audio_wavenet_bound_receipt
                "${_pulp_gpu_audio_identity_dir}/$<CONFIG>/wavenet-bound.json")
            set_property(TARGET pulp-gpu-dawn-wavenet-qualification APPEND PROPERTY
                LINK_DEPENDS
                    "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/fetch_skia_for_release.py"
                    "${_pulp_gpu_audio_configure_receipt}"
                    "${_pulp_gpu_audio_dawn_header}"
                    "${DAWN_LIBRARY}"
                    "${SKIA_DIR}/.skia-asset-sha256"
                    "${SKIA_DIR}/.skia-generation-manifest.json"
                    "${SKIA_DIR}/.skia-source-archive.zip")
            add_custom_command(TARGET pulp-gpu-dawn-wavenet-qualification PRE_LINK
                COMMAND "${CMAKE_COMMAND}" -E make_directory
                    "${_pulp_gpu_audio_identity_dir}/$<CONFIG>"
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    prelink
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${DAWN_LIBRARY}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --result "${_pulp_gpu_audio_wavenet_prelink_receipt}"
                VERBATIM)
            add_custom_command(TARGET pulp-gpu-dawn-wavenet-qualification POST_BUILD
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    bind
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${DAWN_LIBRARY}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --prelink-receipt "${_pulp_gpu_audio_wavenet_prelink_receipt}"
                    --executable "$<TARGET_FILE:pulp-gpu-dawn-wavenet-qualification>"
                    --result "${_pulp_gpu_audio_wavenet_bound_receipt}"
                VERBATIM)
            add_test(NAME pulp-gpu-dawn-wavenet-qualification-identity
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    verify
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${DAWN_LIBRARY}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --prelink-receipt "${_pulp_gpu_audio_wavenet_prelink_receipt}"
                    --executable "$<TARGET_FILE:pulp-gpu-dawn-wavenet-qualification>"
                    --receipt "${_pulp_gpu_audio_wavenet_bound_receipt}")
            set_tests_properties(pulp-gpu-dawn-wavenet-qualification-identity PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                FIXTURES_SETUP pulp_gpu_dawn_wavenet_qualification_identity
                TIMEOUT 60)
            add_test(NAME pulp-gpu-dawn-wavenet-qualification
                COMMAND pulp-gpu-dawn-wavenet-qualification --strict)
            set_tests_properties(pulp-gpu-dawn-wavenet-qualification PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_wavenet_qualification_identity
                RESOURCE_LOCK pulp_gpu
                SKIP_RETURN_CODE 77
                TIMEOUT 60)

            # Narrow physical proof for the private WaveNet provider's mixed
            # dilation history layout. The test binds the preparation writes to
            # the independently expected per-layer ring sizes and requires a
            # submission to make no copies or host writes; it does not alter the
            # provider's runtime behavior.
            add_executable(pulp-gpu-dawn-wavenet-history-probe
                test_gpu_dawn_wavenet_history_probe.cpp)
            target_link_libraries(pulp-gpu-dawn-wavenet-history-probe PRIVATE
                pulp::gpu-audio)
            target_include_directories(pulp-gpu-dawn-wavenet-history-probe PRIVATE
                ../core/gpu_audio/src)
            target_include_directories(pulp-gpu-dawn-wavenet-history-probe PRIVATE
                ${SKIA_INCLUDE_DIRS})
            if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
                target_include_directories(pulp-gpu-dawn-wavenet-history-probe PRIVATE
                    "${SKIA_INCLUDE_DIRS}/dawn")
            endif()
            target_compile_definitions(pulp-gpu-dawn-wavenet-history-probe PRIVATE
                PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_gpu_audio_expected_dawn_sha}")
            add_dependencies(pulp-gpu-dawn-wavenet-history-probe
                pulp-gpu-dawn-shared-io-provider-probe)
            add_test(NAME pulp-gpu-dawn-wavenet-history-probe
                COMMAND pulp-gpu-dawn-wavenet-history-probe)
            set_tests_properties(pulp-gpu-dawn-wavenet-history-probe PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                RESOURCE_LOCK pulp_gpu
                SKIP_RETURN_CODE 77
                TIMEOUT 60)

            # Physical proof that the private WaveNet provider keeps completing
            # blocks with staged storage plus opt-in GPU timestamps (two slots,
            # six blocks, bounded per-block deadline) and that the audio matches
            # imported storage byte for byte, for an ungated and a gated net.
            add_executable(pulp-gpu-dawn-wavenet-staged-timestamps-probe
                test_gpu_dawn_wavenet_staged_timestamps_probe.cpp)
            target_link_libraries(pulp-gpu-dawn-wavenet-staged-timestamps-probe PRIVATE
                pulp::gpu-audio)
            target_include_directories(pulp-gpu-dawn-wavenet-staged-timestamps-probe PRIVATE
                ../core/gpu_audio/src)
            target_include_directories(pulp-gpu-dawn-wavenet-staged-timestamps-probe PRIVATE
                ${SKIA_INCLUDE_DIRS})
            if(EXISTS "${SKIA_INCLUDE_DIRS}/dawn")
                target_include_directories(pulp-gpu-dawn-wavenet-staged-timestamps-probe PRIVATE
                    "${SKIA_INCLUDE_DIRS}/dawn")
            endif()
            target_compile_definitions(pulp-gpu-dawn-wavenet-staged-timestamps-probe PRIVATE
                PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_gpu_audio_expected_dawn_sha}")
            add_dependencies(pulp-gpu-dawn-wavenet-staged-timestamps-probe
                pulp-gpu-dawn-shared-io-provider-probe)
            add_test(NAME pulp-gpu-dawn-wavenet-staged-timestamps-probe
                COMMAND pulp-gpu-dawn-wavenet-staged-timestamps-probe)
            set_tests_properties(pulp-gpu-dawn-wavenet-staged-timestamps-probe PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                RESOURCE_LOCK pulp_gpu
                SKIP_RETURN_CODE 77
                TIMEOUT 120)

            if(PULP_GPU_AUDIO_ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER)
                # Matched staged/shared lifecycle screening. This is deliberately
                # an intermediate p4.matched.v1 diagnostic and never emits p4.raw.v1:
                # callback/result-visible timing and transfer provenance remain
                # explicit unavailable fields until the strict campaign seam lands.
                add_executable(pulp-gpu-audio-p4-matched-convolution-benchmark
                    test_gpu_audio_p4_matched_convolution_benchmark.cpp)
                target_link_libraries(pulp-gpu-audio-p4-matched-convolution-benchmark PRIVATE
                    pulp::gpu-audio)
                target_include_directories(pulp-gpu-audio-p4-matched-convolution-benchmark PRIVATE
                    ../core/gpu_audio/src)
                add_dependencies(pulp-gpu-audio-p4-matched-convolution-benchmark
                    pulp-gpu-dawn-shared-io-provider-probe)
                add_test(NAME pulp-gpu-audio-p4-matched-convolution-benchmark
                    COMMAND pulp-gpu-audio-p4-matched-convolution-benchmark)
                set_tests_properties(pulp-gpu-audio-p4-matched-convolution-benchmark PROPERTIES
                    FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                    RESOURCE_LOCK pulp_gpu
                    SKIP_RETURN_CODE 77
                    TIMEOUT 120)

                # Release-only entry point for the strict raw campaign. The
                # executable shares the matched harness, but emits p4.raw.v1
                # only when the wrapper supplies complete authenticated
                # provenance and an output path; otherwise it remains the
                # ordinary p4.matched.v1 diagnostic.
                add_executable(pulp-gpu-audio-p4-raw-screening
                    test_gpu_audio_p4_matched_convolution_benchmark.cpp)
                target_link_libraries(pulp-gpu-audio-p4-raw-screening PRIVATE
                    pulp::gpu-audio)
                target_include_directories(pulp-gpu-audio-p4-raw-screening PRIVATE
                    ../core/gpu_audio/src)
                add_dependencies(pulp-gpu-audio-p4-raw-screening
                    pulp-gpu-dawn-shared-io-provider-probe)
                add_test(NAME pulp-gpu-audio-p4-raw-screening
                    COMMAND pulp-gpu-audio-p4-raw-screening)
                set_tests_properties(pulp-gpu-audio-p4-raw-screening PROPERTIES
                    FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                    RESOURCE_LOCK pulp_gpu
                    SKIP_RETURN_CODE 77
                    TIMEOUT 120)

                # Real CoreAudio callback A/B. This remains opt-in at runtime
                # because it opens and starts the user's output device. The
                # worker receives the device's callback_workgroup() handle,
                # while Dawn submission stays off the callback.
                if(APPLE AND NOT IOS AND NOT PULP_IOS)
                    add_executable(pulp-gpu-audio-coreaudio-workgroup-benchmark
                        test_gpu_audio_coreaudio_workgroup_benchmark.cpp)
                    target_link_libraries(pulp-gpu-audio-coreaudio-workgroup-benchmark PRIVATE
                        pulp::gpu-audio pulp::audio)
                    target_include_directories(pulp-gpu-audio-coreaudio-workgroup-benchmark PRIVATE
                        "${PROJECT_SOURCE_DIR}/core/audio/platform/mac"
                        "${PROJECT_SOURCE_DIR}/core/gpu_audio/src")
                    add_dependencies(pulp-gpu-audio-coreaudio-workgroup-benchmark
                        pulp-gpu-dawn-shared-io-provider-probe)
                    add_test(NAME pulp-gpu-audio-coreaudio-workgroup-benchmark
                        COMMAND pulp-gpu-audio-coreaudio-workgroup-benchmark)
                    set_tests_properties(pulp-gpu-audio-coreaudio-workgroup-benchmark PROPERTIES
                        FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                        RESOURCE_LOCK pulp_gpu
                        SKIP_RETURN_CODE 77
                        TIMEOUT 180)
                endif()
            endif()

            # Private A2 provider proof. This target is admitted only with
            # the exact Dawn receipt and never exposes a public session or
            # dispatcher. It drives the provider-owned program through the
            # ordinary shared-I/O arena.
            add_executable(pulp-gpu-dawn-shared-io-a2-probe
                test_gpu_dawn_shared_io_a2.cpp)
            target_link_libraries(pulp-gpu-dawn-shared-io-a2-probe PRIVATE
                pulp::gpu-audio Catch2::Catch2WithMain pulp-test-gpu-expectation)
            target_include_directories(pulp-gpu-dawn-shared-io-a2-probe PRIVATE
                "${PROJECT_SOURCE_DIR}/core/gpu_audio/src"
                ${SKIA_INCLUDE_DIRS})
            target_compile_definitions(pulp-gpu-dawn-shared-io-a2-probe PRIVATE
                PULP_GPU_AUDIO_EXPECTED_DAWN_SHA="${_pulp_gpu_audio_expected_dawn_sha}")
            add_dependencies(pulp-gpu-dawn-shared-io-a2-probe
                pulp-gpu-dawn-shared-io-provider-probe)
            set(_pulp_gpu_audio_a2_prelink_receipt
                "${_pulp_gpu_audio_identity_dir}/$<CONFIG>/a2-pre-link.json")
            set(_pulp_gpu_audio_a2_bound_receipt
                "${_pulp_gpu_audio_identity_dir}/$<CONFIG>/a2-bound.json")
            set_property(TARGET pulp-gpu-dawn-shared-io-a2-probe APPEND PROPERTY
                LINK_DEPENDS
                    "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/fetch_skia_for_release.py"
                    "${_pulp_gpu_audio_configure_receipt}"
                    "${_pulp_gpu_audio_dawn_header}"
                    "${PULP_SKIA_DAWN_ARCHIVE}"
                    "${SKIA_DIR}/.skia-asset-sha256"
                    "${SKIA_DIR}/.skia-generation-manifest.json"
                    "${SKIA_DIR}/.skia-source-archive.zip")
            add_custom_command(TARGET pulp-gpu-dawn-shared-io-a2-probe PRE_LINK
                COMMAND "${CMAKE_COMMAND}" -E make_directory
                    "${_pulp_gpu_audio_identity_dir}/$<CONFIG>"
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    prelink
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --result "${_pulp_gpu_audio_a2_prelink_receipt}"
                VERBATIM)
            add_custom_command(TARGET pulp-gpu-dawn-shared-io-a2-probe POST_BUILD
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    bind
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --prelink-receipt "${_pulp_gpu_audio_a2_prelink_receipt}"
                    --executable "$<TARGET_FILE:pulp-gpu-dawn-shared-io-a2-probe>"
                    --result "${_pulp_gpu_audio_a2_bound_receipt}"
                VERBATIM)
            add_test(NAME pulp-gpu-dawn-shared-io-a2-identity
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                    verify
                    --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                    --platform darwin-arm64
                    --skia-dir "${SKIA_DIR}"
                    --dawn-header "${_pulp_gpu_audio_dawn_header}"
                    --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                    --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                    --prelink-receipt "${_pulp_gpu_audio_a2_prelink_receipt}"
                    --executable "$<TARGET_FILE:pulp-gpu-dawn-shared-io-a2-probe>"
                    --receipt "${_pulp_gpu_audio_a2_bound_receipt}")
            set_tests_properties(pulp-gpu-dawn-shared-io-a2-identity PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_provider_identity
                FIXTURES_SETUP pulp_gpu_dawn_shared_io_a2_identity
                TIMEOUT 60)
            add_test(NAME pulp-gpu-dawn-shared-io-a2-probe
                COMMAND pulp-gpu-dawn-shared-io-a2-probe)
            set_tests_properties(pulp-gpu-dawn-shared-io-a2-probe PROPERTIES
                FIXTURES_REQUIRED pulp_gpu_dawn_shared_io_a2_identity
                RESOURCE_LOCK pulp_gpu
                SKIP_RETURN_CODE 77
                TIMEOUT 60)

            pulp_gpu_proof_end()

            # The ordinary A2 probe remains an honest diagnostic and may skip
            # when no adapter is present. A physical qualification receipt uses
            # this separate owner-run entry point, which converts that skip to
            # a failure so an unexecuted probe cannot count as proof. The
            # identity prerequisite is invoked by the wrapper itself instead
            # of FIXTURES_REQUIRED, because CTest would otherwise omit this
            # required lane when the identity fixture is skipped.
            add_test(NAME pulp-gpu-dawn-shared-io-a2-required
                COMMAND "${Python3_EXECUTABLE}"
                    "${PROJECT_SOURCE_DIR}/tools/scripts/require_gpu_a2.py"
                    --identity "${Python3_EXECUTABLE}"
                        "${PROJECT_SOURCE_DIR}/tools/scripts/gpu_audio_provider_identity.py"
                        verify
                        --manifest "${PROJECT_SOURCE_DIR}/tools/deps/manifest.json"
                        --platform darwin-arm64
                        --skia-dir "${SKIA_DIR}"
                        --dawn-header "${_pulp_gpu_audio_dawn_header}"
                        --dawn-library "${PULP_SKIA_DAWN_ARCHIVE}"
                        --configured-receipt "${_pulp_gpu_audio_configure_receipt}"
                        --prelink-receipt "${_pulp_gpu_audio_a2_prelink_receipt}"
                        --executable "$<TARGET_FILE:pulp-gpu-dawn-shared-io-a2-probe>"
                        --receipt "${_pulp_gpu_audio_a2_bound_receipt}"
                    --probe "$<TARGET_FILE:pulp-gpu-dawn-shared-io-a2-probe>")
            set_tests_properties(pulp-gpu-dawn-shared-io-a2-required PROPERTIES
                LABELS "gpu-proof;gpu-proof-required"
                RESOURCE_LOCK pulp_gpu
                TIMEOUT 60)
        endif()

        unset(_pulp_gpu_audio_asset_sha256)
        unset(_pulp_gpu_audio_dawn_archive_sha256)
        unset(_pulp_gpu_audio_expected_dawn_sha)
    endif()
    unset(_pulp_gpu_audio_target_arch)
    unset(_pulp_gpu_audio_target_arch_count)
    unset(_pulp_gpu_audio_target_archs)
    unset(_pulp_gpu_audio_target_is_arm64)

    # GPU roofline / occupancy harness (tooling, not a test): drives every
    # MAC-dense compute pass and prints a ranked GMAC/s-vs-roofline + occupancy
    # table. Confirms the WaveNet one-thread-per-sample gap and its siblings.
    add_executable(pulp-gpu-roofline-harness
        "${PROJECT_SOURCE_DIR}/tools/gpu_roofline/gpu_roofline_harness.cpp")
    target_link_libraries(pulp-gpu-roofline-harness PRIVATE pulp::gpu-compute pulp::signal)

    # Multi-instance WaveNet scaling bench (tooling, not a test): per-period wall,
    # thread CPU and GPU-busy time for N streams via per-instance or batched
    # forwards, each stream checked against a double-precision CPU reference.
    add_executable(pulp-gpu-wavenet-scaling-bench
        "${PROJECT_SOURCE_DIR}/tools/gpu_roofline/gpu_wavenet_scaling_bench.cpp")
    target_link_libraries(pulp-gpu-wavenet-scaling-bench PRIVATE pulp::gpu-compute pulp::runtime)
