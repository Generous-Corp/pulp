# The bridge's tests, added once Catch2 exists (see the root CMakeLists.txt).
# Sources are rooted at PULP_ROOT_DIR, not PROJECT_SOURCE_DIR: when Pulp is
# embedded with add_subdirectory, PROJECT_SOURCE_DIR is the consumer's tree.

find_package(Threads REQUIRED)

# Pulp's trace categories must equal the Vellum SDK's, by name and order: a
# tracing build compiles Pulp's trace macros against the Vellum foundation's
# category registry (tools/cmake/PulpTracing.cmake). Source level, so it runs in
# every build that resolves a Vellum SDK, tracing or not.
if(PULP_BUILD_TESTS AND Python3_EXECUTABLE)
    get_filename_component(_pulp_vellum_sdk_prefix "${Vellum_DIR}/../../.." ABSOLUTE)
    add_test(NAME pulp-vellum-trace-categories
        COMMAND "${Python3_EXECUTABLE}" -I
            "${PULP_ROOT_DIR}/tools/scripts/trace_categories_check.py"
            "${PULP_ROOT_DIR}/core/runtime/include/pulp/runtime/trace.hpp"
            "${_pulp_vellum_sdk_prefix}/mirror/include/vellum/runtime/trace.hpp")
    set_tests_properties(pulp-vellum-trace-categories PROPERTIES LABELS pulp-vellum)
endif()

if(PULP_BUILD_TESTS AND TARGET Catch2::Catch2WithMain)
    # test_reload_capabilities_vellum.cpp checks Pulp's reload capability names
    # against Vellum's and runs the remote UX update gate with no Pulp view.
    add_executable(pulp-test-pulp-vellum
        ${PULP_ROOT_DIR}/test/test_pulp_vellum_param_bridge.cpp
        test_first_frame_settle.cpp
        test_reload_capabilities_vellum.cpp)
    target_link_libraries(pulp-test-pulp-vellum PRIVATE
        pulp::vellum Catch2::Catch2WithMain Threads::Threads)
    include(Catch)
    catch_discover_tests(pulp-test-pulp-vellum PROPERTIES LABELS pulp-vellum)
    # The first-frame settle's round override, read once per process: run in a
    # process of its own with the variable set.
    add_test(NAME pulp-vellum-first-frame-settle-rounds-env
        COMMAND pulp-test-pulp-vellum "[.settle-rounds-env]")
    set_tests_properties(pulp-vellum-first-frame-settle-rounds-env PROPERTIES
        ENVIRONMENT "PULP_VELLUM_FIRST_FRAME_SETTLE_ROUNDS=0" LABELS pulp-vellum)

    # The SDK's GPU adapter probe, which `pulp doctor gpu` reaches through
    # `vellum diagnose-gpu`.
    include(${CMAKE_CURRENT_LIST_DIR}/adapter_probe_tests.cmake)
    # That registration, exercised through this production configure: the
    # whole project is configured against the found SDK staged intact (both
    # probe tests registered) and with only its probe left out (configure
    # fails with the guard's message). Registered here, not in the included
    # file, so dropping the include fails it rather than removing it.
    # Only an SDK that must ship the probe (0.2.5 and later) gets this test,
    # decided by the recorded version and not by whether the probe tests
    # registered; the test itself also configures a pre-0.2.5 SDK without the
    # probe and requires that to pass.
    get_filename_component(_bridge_sdk_prefix "${Vellum_DIR}/../../.." ABSOLUTE)
    get_property(_bridge_sdk_version GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION)
    if(_bridge_sdk_version VERSION_GREATER_EQUAL 0.2.5)
        add_test(NAME pulp-vellum-adapter-probe-configure
            COMMAND ${CMAKE_COMMAND}
                -DPULP_SOURCE_DIR=${PULP_ROOT_DIR}
                -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/adapter-probe-configure
                -DVELLUM_SDK=${_bridge_sdk_prefix}
                "-DPULP_GENERATOR=${CMAKE_GENERATOR}"
                -P ${CMAKE_CURRENT_LIST_DIR}/check_adapter_probe_configure.cmake)
        set_tests_properties(pulp-vellum-adapter-probe-configure PROPERTIES
            LABELS pulp-vellum TIMEOUT 900)
    endif()
    # The result parser refuses malformed probe output (the control for the
    # two probe tests above).
    add_test(NAME pulp-vellum-adapter-probe-result-parser
        COMMAND ${CMAKE_COMMAND}
            -DRUNNER=${CMAKE_CURRENT_LIST_DIR}/run_adapter_probe.cmake
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/adapter-probe-result-parser
            -P ${CMAKE_CURRENT_LIST_DIR}/check_adapter_probe_result.cmake)
    set_tests_properties(pulp-vellum-adapter-probe-result-parser PROPERTIES
        LABELS pulp-vellum TIMEOUT 60)

    # The SDK's imported targets can be scoped to the integration directory.
    get_property(_has_swift_motion TARGET pulp-vellum PROPERTY PULP_VELLUM_HAS_SWIFT_MOTION)
    if(_has_swift_motion)
        add_executable(pulp-test-motion-swift-bridge
            test_motion_swift_bridge.cpp
            ${PULP_ROOT_DIR}/apple/Sources/PulpSwift/PulpBridge.cpp)
        target_include_directories(pulp-test-motion-swift-bridge PRIVATE
            ${PULP_ROOT_DIR}/apple/Sources/PulpSwift)
        target_link_libraries(pulp-test-motion-swift-bridge PRIVATE
            pulp::vellum Catch2::Catch2WithMain Threads::Threads)
        catch_discover_tests(pulp-test-motion-swift-bridge PROPERTIES
            LABELS pulp-vellum TIMEOUT 30)
    endif()

    # The editor tests need Vellum's mirrored view layer; skip them for an SDK
    # without it so the parameter-bridge tests still build.
    if(TARGET Vellum::MirrorView_core)
        if(APPLE AND NOT PULP_IOS)
            add_executable(pulp-test-editor-view-fills-host
                ${PULP_ROOT_DIR}/test/test_editor_view_fills_host.mm)
            target_link_libraries(pulp-test-editor-view-fills-host PRIVATE
                pulp::vellum Vellum::MirrorView_core Catch2::Catch2WithMain
                Threads::Threads "-framework AppKit")
            set_target_properties(pulp-test-editor-view-fills-host PROPERTIES CXX_STANDARD 20)
            catch_discover_tests(pulp-test-editor-view-fills-host
                PROPERTIES LABELS pulp-vellum-editor)
        endif()
        add_executable(pulp-test-pulp-vellum-editor
            ${PULP_ROOT_DIR}/test/test_pulp_vellum_editor.cpp)
        target_link_libraries(pulp-test-pulp-vellum-editor PRIVATE
            pulp::vellum Vellum::MirrorView_core Catch2::Catch2WithMain
            Threads::Threads)
        # A tracing build that traces through the Vellum foundation's Perfetto
        # (PulpVellumTracing.cmake): the editor test image carries no
        # Perfetto runtime of its own. Its trace case proves the attach mark
        # and the host's first-present mark land in one session.
        if(TARGET pulp-vellum-tracing AND APPLE)
            add_test(NAME pulp-vellum-trace-single-perfetto
                COMMAND "${Python3_EXECUTABLE}" -I
                    "${PULP_ROOT_DIR}/tools/scripts/check_perfetto_consumer.py"
                    $<TARGET_FILE:pulp-test-pulp-vellum-editor>)
            set_tests_properties(pulp-vellum-trace-single-perfetto PROPERTIES
                LABELS pulp-vellum-editor)
        endif()
        # Header weight: each public header preprocesses on its own within
        # budget and pulls in none of the implementation headers it keeps out.
        # The budgets are measured on the macos-15 runner (Xcode 16.4, whose
        # libc++ and SDK headers preprocess heavier than a current local
        # toolchain) plus about 5%: view_editor 86807, settings_view 78533,
        # view_processor 101991 lines. settings_view includes only <memory>,
        # <string> and <vector>, so most of each figure is the standard library.
        # The check asks the compiler with GCC's options (-E -H), which MSVC does
        # not have; the macOS and Linux builds run it.
        if(NOT MSVC)
            include("${PULP_ROOT_DIR}/test/support/PulpHeaderWeight.cmake")
            pulp_add_header_weight_test(pulp-vellum-header-weight-view-editor
                HEADER pulp/vellum/view_editor.hpp USAGE pulp-vellum
                FORBID "pulp/vellum/editor\\.hpp|/vellum/view/view\\.hpp"
                MAX_LINES 91200 LABELS "pulp-vellum;header-weight")
            pulp_add_header_weight_test(pulp-vellum-header-weight-settings-view
                HEADER pulp/vellum/settings_view.hpp USAGE pulp-vellum
                FORBID "/vellum/view/"
                MAX_LINES 82500 LABELS "pulp-vellum;header-weight")
            pulp_add_header_weight_test(pulp-vellum-header-weight-view-processor
                HEADER pulp/vellum/view_processor.hpp USAGE pulp-vellum
                DEFINITIONS PULP_FORMAT_LEGACY_VIEW=0
                FORBID "ui_components\\.hpp|pulp/vellum/editor\\.hpp"
                MAX_LINES 107200 LABELS "pulp-vellum;header-weight")
        endif()

        # ViewProcessor<> in the mode an SDK with Vellum UI builds:
        # PULP_FORMAT_LEGACY_VIEW=0. format.cpp is compiled here in that mode
        # and wins over the archive's copy; every other Processor slot keeps
        # its position in both modes, which format-legacy-view-slot-layout
        # proves, so the rest of pulp-format-core links as built.
        add_executable(pulp-test-pulp-vellum-view-processor
            test_view_processor.cpp
            ${PULP_ROOT_DIR}/core/format/src/format.cpp)
        target_compile_definitions(pulp-test-pulp-vellum-view-processor PRIVATE
            PULP_FORMAT_LEGACY_VIEW=0)
        target_link_libraries(pulp-test-pulp-vellum-view-processor PRIVATE
            pulp::vellum Vellum::MirrorView_core Catch2::Catch2WithMain Threads::Threads)
        catch_discover_tests(pulp-test-pulp-vellum-view-processor
            PROPERTIES LABELS pulp-vellum-editor)
        # The Updates settings group on Vellum views, over the format-core
        # AppUpdateService.
        add_executable(pulp-test-pulp-vellum-app-updates test_app_updates_settings_view.cpp)
        target_link_libraries(pulp-test-pulp-vellum-app-updates PRIVATE
            pulp::vellum Vellum::MirrorView_core Catch2::Catch2WithMain Threads::Threads)
        catch_discover_tests(pulp-test-pulp-vellum-app-updates PROPERTIES LABELS pulp-vellum)
        # A CLAP host opening a Vellum editor through the view-free contract
        # GUI: the plug-in entry compiles without PULP_CLAP_GUI and links the
        # view-free CLAP adapter, as a `UI <package>` plug-in does.
        if(TARGET pulp-format-clap-core)
            target_link_libraries(pulp-test-pulp-vellum-editor PRIVATE
                pulp::format-clap-core clap)
            target_compile_definitions(pulp-test-pulp-vellum-editor PRIVATE
                PULP_TEST_VELLUM_CLAP=1)
        endif()
        # An editor registers Dawn on behalf of its plug-in's bundle: the
        # editor binary must import Vellum's bundle-scoped bootstrap, which
        # Vellum uses to name both bundles when a second plug-in built against
        # another gpu-runtime is refused. The test file calls only Pulp's
        # register_editor_dawn_bootstrap, so the import comes from editor.hpp.
        if(APPLE)
            add_test(NAME pulp-vellum-editor-registers-dawn-per-bundle
                COMMAND ${CMAKE_COMMAND}
                    -DSYMBOL=register_native_dawn_bootstrap_for_bundle
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/check_imported_symbol.cmake
                    $<TARGET_FILE:pulp-test-pulp-vellum-editor>)
            set_tests_properties(pulp-vellum-editor-registers-dawn-per-bundle PROPERTIES
                LABELS pulp-vellum-editor TIMEOUT 30)
        endif()
        if(TARGET Vellum::MirrorView_script)
            target_link_libraries(pulp-test-pulp-vellum-editor PRIVATE Vellum::MirrorView_script)
            target_compile_definitions(pulp-test-pulp-vellum-editor PRIVATE
                PULP_TEST_VELLUM_SCRIPTED_UI=1)
            # The live-swap UI stage over a real Vellum scripted session.
            target_sources(pulp-test-pulp-vellum-editor PRIVATE test_scripted_ui_swap_unit.cpp)
        endif()
        if(TARGET Vellum::MirrorView_script AND COMMAND _pulp_vellum_embed_script_bytecode)
            # The build-time bytecode a scripted editor target embeds for its UI
            # script (the helper _pulp_apply_ui_script_definition calls).
            add_executable(pulp-test-vellum-embedded-bytecode test_embedded_script_bytecode.cpp)
            target_link_libraries(pulp-test-vellum-embedded-bytecode PRIVATE
                Vellum::MirrorView_script Catch2::Catch2WithMain Threads::Threads)
            target_compile_definitions(pulp-test-vellum-embedded-bytecode PRIVATE
                PULP_TEST_EMBEDDED_BYTECODE_SCRIPT="${PULP_ROOT_DIR}/test/fixtures/scripted-editor/embedded-bytecode.js")
            _pulp_vellum_embed_script_bytecode(pulp-test-vellum-embedded-bytecode
                "${PULP_ROOT_DIR}/test/fixtures/scripted-editor/embedded-bytecode.js")
            # A kit can replace the script the target was declared with
            # (pulp_use_kit_ui), so the helper is called again with the final
            # selection; both scripts must end up with a blob.
            _pulp_vellum_embed_script_bytecode(pulp-test-vellum-embedded-bytecode
                "${PULP_ROOT_DIR}/test/fixtures/scripted-editor/embedded-bytecode-kit.js")
            target_compile_definitions(pulp-test-vellum-embedded-bytecode PRIVATE
                PULP_TEST_EMBEDDED_BYTECODE_KIT_SCRIPT="${PULP_ROOT_DIR}/test/fixtures/scripted-editor/embedded-bytecode-kit.js")
            # The positive case holds only where a blob was generated: not with
            # the option off, and not when cross-compiling (placeholders). The
            # production route into the helper is exercised by the fixture
            # plug-in tests (ui-script-plugin-editor-*, ui-script-plugin-clap-embeds-bytecode).
            get_property(_bytecode_embedded TARGET pulp-test-vellum-embedded-bytecode
                PROPERTY PULP_VELLUM_BYTECODE_EMBEDDED)
            if(_bytecode_embedded AND NOT CMAKE_CROSSCOMPILING)
                set(_bytecode_expected 1)
            else()
                set(_bytecode_expected 0)
            endif()
            target_compile_definitions(pulp-test-vellum-embedded-bytecode PRIVATE
                PULP_TEST_EMBEDDED_BYTECODE_EXPECTED=${_bytecode_expected})
            catch_discover_tests(pulp-test-vellum-embedded-bytecode PROPERTIES
                LABELS pulp-vellum-editor TIMEOUT 60)
        endif()
        if(TARGET pulp-vellum-scripted AND UNIX AND NOT APPLE AND NOT ANDROID)
            # One scripted editor per plug-in format in a real X11 window, from
            # open to close. No X server is a failure, not a skip.
            find_program(PULP_XVFB_RUN xvfb-run)
            find_library(PULP_X11_XTEST_LIBRARY Xtst)
            find_path(PULP_X11_XTEST_INCLUDE_DIR X11/extensions/XTest.h)
            if(NOT PULP_X11_XTEST_LIBRARY OR NOT PULP_X11_XTEST_INCLUDE_DIR)
                message(FATAL_ERROR "The X11 editor test needs the X test extension (libxtst-dev)")
            endif()
            # The VST3 adapter also names Pulp's own view; this mode answers with none.
            add_executable(pulp-test-editor-formats-x11
                "${PULP_ROOT_DIR}/test/test_editor_formats_x11.cpp"
                "${PULP_ROOT_DIR}/core/format/src/vst3_no_editor.cpp")
            target_include_directories(pulp-test-editor-formats-x11 PRIVATE
                "${PULP_ROOT_DIR}/test" "${PULP_X11_XTEST_INCLUDE_DIR}")
            target_link_libraries(pulp-test-editor-formats-x11 PRIVATE
                pulp::format-clap-core clap pulp-vellum-scripted Catch2::Catch2WithMain
                "${PULP_X11_XTEST_LIBRARY}" X11)
            if(PULP_XVFB_RUN)
                set_property(TARGET pulp-test-editor-formats-x11 PROPERTY
                    CROSSCOMPILING_EMULATOR "${PULP_XVFB_RUN};-a")
            endif()
            include("${PULP_ROOT_DIR}/tools/cmake/PulpTestTimeout.cmake")
            pulp_scaled_test_timeout(_pulp_formats_x11_timeout 180)
            include(Catch)
            # xvfb-run -a races when several start at once, hence the lock.
            catch_discover_tests(pulp-test-editor-formats-x11
                PROPERTIES TIMEOUT "${_pulp_formats_x11_timeout}" RESOURCE_LOCK pulp_xvfb)
        endif()
        if(TARGET pulp-vellum-scripted)
            add_executable(pulp-test-vellum-scripted-wiring test_scripted_editor_wiring.cpp)
            target_include_directories(pulp-test-vellum-scripted-wiring PRIVATE ${PULP_ROOT_DIR}/test)
            target_link_libraries(pulp-test-vellum-scripted-wiring PRIVATE
                pulp-vellum-scripted Vellum::MirrorView_script Catch2::Catch2WithMain Threads::Threads)
            # Keep format-core's environment gate deterministic in CI. This
            # executable records the external GPU/session and scheduler edges.
            add_test(NAME pulp-vellum-scripted-wiring
                COMMAND ${CMAKE_COMMAND} -E env CI=0 PULP_HEADLESS=0 PULP_TEST_MODE=0
                    PULP_DISABLE_PLUGIN_EDITOR=0 PULP_EDITOR_PREWARM=1 DISPLAY=:0
                    $<TARGET_FILE:pulp-test-vellum-scripted-wiring>)
            set_tests_properties(pulp-vellum-scripted-wiring PROPERTIES
                LABELS pulp-vellum-editor TIMEOUT 30)
            # The view-free reload shell under the Vellum scripted editor. It
            # links format-core and Vellum only, so a Pulp view include in the
            # shell fails this build, and it hot-swaps the logic fixtures that
            # test/cmake/format_reload_tests.cmake builds.
            if(TARGET pulp-reload-logic-unity AND NOT WIN32)
                add_executable(pulp-test-vellum-reload-shell test_reloadable_shell_editor.cpp)
                target_link_libraries(pulp-test-vellum-reload-shell PRIVATE
                    pulp-vellum-scripted Vellum::MirrorView_script Catch2::Catch2WithMain
                    Threads::Threads ${CMAKE_DL_LIBS})
                add_dependencies(pulp-test-vellum-reload-shell
                    pulp-reload-logic-unity pulp-reload-logic-compat pulp-reload-logic-incompat)
                target_compile_definitions(pulp-test-vellum-reload-shell PRIVATE
                    RELOAD_LOGIC_UNITY="$<TARGET_FILE:pulp-reload-logic-unity>"
                    RELOAD_LOGIC_COMPATIBLE="$<TARGET_FILE:pulp-reload-logic-compat>"
                    RELOAD_LOGIC_INCOMPATIBLE="$<TARGET_FILE:pulp-reload-logic-incompat>"
                    # In the build tree: macOS dyld refuses an unsigned image
                    # from a world-writable temp directory.
                    RELOAD_WATCH_DIR="${CMAKE_CURRENT_BINARY_DIR}")
                # The real scripted editor, opened through a host-driven editor
                # session, reads the knob-and-label fixture script.
                _pulp_vellum_scripted_package("reload shell editor fixture" _reload_package)
                target_link_libraries(pulp-test-vellum-reload-shell PRIVATE "${_reload_package}")
                _pulp_apply_ui_script_definition(pulp-test-vellum-reload-shell
                    "${PULP_ROOT_DIR}/test/fixtures/scripted-editor/main-core.js")
                set_property(TARGET pulp-test-vellum-reload-shell
                    PROPERTY PULP_VELLUM_SCRIPTED_EDITOR TRUE)
                catch_discover_tests(pulp-test-vellum-reload-shell PROPERTIES
                    LABELS pulp-vellum-editor TIMEOUT 60)
            endif()
            target_compile_definitions(pulp-test-pulp-vellum-editor PRIVATE
                PULP_TEST_VELLUM_SCRIPTED_EDITOR=1)
            if(TARGET pulp-vellum-audio)
                target_compile_definitions(pulp-test-vellum-scripted-wiring PRIVATE
                    PULP_VELLUM_AUDIO=1)
                target_compile_definitions(pulp-test-pulp-vellum-editor PRIVATE
                    PULP_TEST_VELLUM_SCRIPTED_AUDIO=1)
            endif()
            _pulp_vellum_scripted_package("scripted editor fixture" _scripted_package)
            target_link_libraries(pulp-test-pulp-vellum-editor PRIVATE "${_scripted_package}")
            # The audio display widgets (meter, spectrum) need the view-audio
            # provider, so without pulp-vellum-audio the script is the knob and
            # label alone; main.js would throw at its first createMeter.
            set(_scripted_fixture main-core.js)
            if(TARGET pulp-vellum-audio)
                set(_scripted_fixture main.js)
            endif()
            _pulp_apply_ui_script_definition(pulp-test-pulp-vellum-editor
                "${PULP_ROOT_DIR}/test/fixtures/scripted-editor/${_scripted_fixture}")
            set_property(TARGET pulp-test-pulp-vellum-editor PROPERTY PULP_VELLUM_SCRIPTED_EDITOR TRUE)
        endif()
        catch_discover_tests(pulp-test-pulp-vellum-editor PROPERTIES LABELS pulp-vellum-editor)
        add_test(NAME pulp-vellum-editor-bootstrap-failure
            COMMAND pulp-test-pulp-vellum-editor "[.bootstrap-failure]")
        set_tests_properties(pulp-vellum-editor-bootstrap-failure PROPERTIES
            LABELS pulp-vellum-editor)

        # The `pulp create --ui vellum` editor views, expanded from their
        # templates the way the CLI expands them, for the editor test's cases
        # on the generated output meter: it moves with sound, stays clean on
        # an unchanged reading, and clears on the final quiet one.
        set(_tpl_view_dir "${CMAKE_CURRENT_BINARY_DIR}/create-template-views")
        file(MAKE_DIRECTORY "${_tpl_view_dir}")
        foreach(_tpl_type effect instrument)
            set(_tpl_in "${PULP_ROOT_DIR}/tools/templates/${_tpl_type}/view.hpp.template")
            file(READ "${_tpl_in}" _tpl_text)
            string(REPLACE "{{NAMESPACE}}" "tpl_${_tpl_type}" _tpl_text "${_tpl_text}")
            string(REPLACE "{{CLASS_NAME}}" "Tpl_${_tpl_type}" _tpl_text "${_tpl_text}")
            # Rewrite only on change, so a reconfigure does not recompile the
            # editor test.
            set(_tpl_out "${_tpl_view_dir}/tpl_${_tpl_type}_view.hpp")
            set(_tpl_old "")
            if(EXISTS "${_tpl_out}")
                file(READ "${_tpl_out}" _tpl_old)
            endif()
            if(NOT _tpl_old STREQUAL _tpl_text)
                file(WRITE "${_tpl_out}" "${_tpl_text}")
            endif()
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_tpl_in}")
        endforeach()
        target_include_directories(pulp-test-pulp-vellum-editor PRIVATE "${_tpl_view_dir}")

        # A VST3 host opening a Vellum editor through the view-free contract
        # view. The cases define make_plug_view() themselves, so the
        # create_view() path's view layer is never linked.
        if(PULP_HAS_VST3)
            target_compile_definitions(pulp-test-pulp-vellum-editor PRIVATE
                PULP_TEST_VELLUM_VST3=1)
            # The capture case decodes the host's back buffer with ImageIO.
            if(APPLE)
                target_link_libraries(pulp-test-pulp-vellum-editor PRIVATE
                    "-framework CoreGraphics" "-framework ImageIO")
            endif()
        endif()

        add_executable(pulp-test-pulp-vellum-about-notices
            ${PULP_ROOT_DIR}/test/test_pulp_vellum_about_notices.cpp)
        target_link_libraries(pulp-test-pulp-vellum-about-notices PRIVATE
            pulp::vellum Vellum::MirrorView_core Catch2::Catch2WithMain Threads::Threads)
        catch_discover_tests(pulp-test-pulp-vellum-about-notices PROPERTIES LABELS pulp-vellum-editor)

        # The AAX GUI's contract-editor shell hosting a Vellum editor: the
        # SDK-free AAX editor test source built a second time against Pulp's
        # Vellum bridge, running only its Vellum cases. Needs no AAX SDK.
        add_executable(pulp-test-aax-vellum-editor ${PULP_ROOT_DIR}/test/test_aax_editor.cpp)
        target_include_directories(pulp-test-aax-vellum-editor PRIVATE ${PULP_ROOT_DIR}/test)
        target_link_libraries(pulp-test-aax-vellum-editor PRIVATE
            pulp::vellum Vellum::MirrorView_core Catch2::Catch2WithMain Threads::Threads)
        target_compile_definitions(pulp-test-aax-vellum-editor PRIVATE PULP_TEST_AAX_VELLUM=1)
        catch_discover_tests(pulp-test-aax-vellum-editor TEST_SPEC "[vellum]"
            PROPERTIES LABELS pulp-vellum-editor)

        # A macOS AUv3 plug-in with a Vellum editor package: the appex stub
        # must link, and the editor code must live in the framework.
        if(APPLE AND NOT PULP_IOS)
            add_subdirectory(auv3_editor_package)
        endif()

        # An AU v2 host opening a Vellum editor. The target defines a test-only
        # macro, so its definition lives under test/ with the other test targets.
        include(${PULP_ROOT_DIR}/test/cmake/au_v2_vellum_view_tests.cmake)

        # An AU v3 host opening a Vellum editor: the AU v3 contract view test
        # source built a second time against Pulp's Vellum bridge, running only
        # its Vellum cases.
        if(APPLE AND NOT PULP_IOS)
            add_executable(pulp-test-au-v3-vellum-view
                ${PULP_ROOT_DIR}/test/test_au_v3_contract_view.mm
                ${PULP_ROOT_DIR}/core/format/src/au_v3_contract_view.mm)
            target_include_directories(pulp-test-au-v3-vellum-view PRIVATE ${PULP_ROOT_DIR}/test)
            target_link_libraries(pulp-test-au-v3-vellum-view PRIVATE
                pulp::vellum Vellum::MirrorView_core Catch2::Catch2WithMain "-framework AppKit")
            target_compile_definitions(pulp-test-au-v3-vellum-view PRIVATE
                PULP_AUV3_CONTRACT_VIEW_CLASS=PulpAUv3ContractView_Test PULP_TEST_AU_VELLUM=1)
            set_target_properties(pulp-test-au-v3-vellum-view PROPERTIES CXX_STANDARD 23)
            target_compile_options(pulp-test-au-v3-vellum-view PRIVATE
                $<$<COMPILE_LANGUAGE:OBJCXX>:-std=gnu++23>)
            catch_discover_tests(pulp-test-au-v3-vellum-view TEST_SPEC "[vellum]"
                PROPERTIES LABELS pulp-vellum-editor)
        endif()

        # The standalone app's contract window hosting a Vellum editor: its
        # test source built a second time against Pulp's Vellum bridge and the
        # view-free standalone core, running only its Vellum cases.
        if(APPLE AND NOT PULP_IOS AND TARGET pulp-standalone-contract)
            add_executable(pulp-test-standalone-vellum-editor
                ${PULP_ROOT_DIR}/test/test_standalone_contract_editor.mm)
            target_include_directories(pulp-test-standalone-vellum-editor PRIVATE
                ${PULP_ROOT_DIR}/test)
            target_link_libraries(pulp-test-standalone-vellum-editor PRIVATE
                pulp::vellum pulp::standalone-contract Vellum::MirrorView_core
                Catch2::Catch2WithMain "-framework AppKit")
            target_compile_definitions(pulp-test-standalone-vellum-editor PRIVATE
                PULP_TEST_STANDALONE_VELLUM=1)
            catch_discover_tests(pulp-test-standalone-vellum-editor TEST_SPEC "[vellum]"
                PROPERTIES LABELS pulp-vellum-editor)
        endif()
        # The first frame a plug-in editor presents, measured on both editor
        # stacks with the same scripted documents. One source, built once per
        # stack: each process carries one GPU stack and one copy of each
        # statically linked runtime. Measurements only; the table goes to
        # stdout. The environment keeps format-core's editor gate open. A
        # tree whose UI comes from Vellum has no Pulp editor stack, so it
        # builds the Vellum side only and retires the Pulp side by name
        # (PulpVellumUiInTreeTests.cmake). It asks before the platform
        # condition, so the name is asked about wherever this block runs.
        pulp_test_retired_in_vellum_mode(pulp-editor-first-frame-ab-pulp _ffab_pulp_retired)
        if(APPLE AND NOT PULP_IOS AND TARGET pulp-vellum-scripted AND TARGET pulp-format-view)
            set(_ffab_src ${PULP_ROOT_DIR}/test/test_editor_open_first_frame_ab_macos.mm)
            set(_ffab_env CI=0 PULP_HEADLESS=0 PULP_TEST_MODE=0 PULP_DISABLE_PLUGIN_EDITOR=0
                MTL_DEBUG_LAYER=0)
            set(_ffab_stacks vellum)
            if(NOT _ffab_pulp_retired)
                list(PREPEND _ffab_stacks pulp)
                add_executable(pulp-test-editor-first-frame-ab-pulp ${_ffab_src})
                target_compile_definitions(pulp-test-editor-first-frame-ab-pulp PRIVATE
                    PULP_FFAB_STACK_PULP=1)
                target_link_libraries(pulp-test-editor-first-frame-ab-pulp PRIVATE
                    pulp::format pulp::view Catch2::Catch2WithMain "-framework AppKit"
                    "-framework ImageIO" "-framework CoreGraphics")
            endif()
            add_executable(pulp-test-editor-first-frame-ab-vellum ${_ffab_src})
            target_compile_definitions(pulp-test-editor-first-frame-ab-vellum PRIVATE
                PULP_FFAB_STACK_VELLUM=1)
            target_link_libraries(pulp-test-editor-first-frame-ab-vellum PRIVATE
                pulp-vellum-scripted Vellum::MirrorView_script Catch2::Catch2WithMain
                Threads::Threads "-framework AppKit" "-framework ImageIO"
                "-framework CoreGraphics")
            # A measurement, not a contract: about 20 s across both on a Mac
            # and about three times that on a hosted runner, so it is `slow`
            # and stays off the required macOS gate.
            foreach(_ffab_stack IN LISTS _ffab_stacks)
                add_test(NAME pulp-editor-first-frame-ab-${_ffab_stack}
                    COMMAND ${CMAKE_COMMAND} -E env --unset=PULP_EDITOR_OPEN ${_ffab_env}
                        $<TARGET_FILE:pulp-test-editor-first-frame-ab-${_ffab_stack}>)
                set_tests_properties(pulp-editor-first-frame-ab-${_ffab_stack} PROPERTIES
                    LABELS "pulp-vellum-editor;first-frame;slow" TIMEOUT 120
                    SKIP_RETURN_CODE 4)
            endforeach()
        endif()
    else()
        message(STATUS "pulp-vellum: Vellum::MirrorView_core not in this Vellum SDK; "
            "skipping pulp-test-pulp-vellum-editor")
    endif()
endif()
