# Processor's legacy view hooks under PULP_FORMAT_LEGACY_VIEW (processor.hpp).
#
# An SDK whose UI comes from Vellum builds format-core with the macro 0: the
# view-named virtuals keep their slots under reserved names and opaque types.
# These tests hold the two promises that makes, in the default build, with no
# Vellum SDK:
#
#   format-legacy-view-slot-layout   the vtable layout is the same in both
#       modes. A probe prints slot positions built both ways, plus once against
#       a processor.hpp with one legacy slot removed, which must move them.
#   format-core-ui-free-compile      every pulp-format-core source compiles
#       with the macro 0, a forced-include poison that rejects any use of the
#       pulp::view namespace, and no pulp/view header on the include path
#       (pulp-test-format-core-ui-free for format.cpp alone, and
#       pulp-test-format-core-ui-free-all for the whole library). A compile
#       failure fails the build.
#   format-core-poison-control       the same poison with the macro 1 must fail
#       to compile, and must fail on the poison: the control's include path does
#       have the view headers, so a missing include cannot pass it.
#
# The probe reads Itanium member function pointers, so these are not
# registered under MSVC.

if(MSVC OR NOT TARGET pulp-format-core)
    return()
endif()

set(_legacy_view_dir "${CMAKE_SOURCE_DIR}/test/format_legacy_view")
set(_legacy_view_poison "${_legacy_view_dir}/view_poison.hpp")

# Headers and definitions only: these never link format-core, so the probes
# see exactly what a consumer's compiler sees in each mode. Each probe sets
# PULP_FORMAT_LEGACY_VIEW itself, so format-core's own value (PUBLIC in a tree
# built with PULP_UI_FROM_VELLUM_IN_TREE) is left out rather than defined twice.
function(_pulp_legacy_view_usage target)
    target_include_directories(${target} PRIVATE
        $<TARGET_PROPERTY:pulp-format-core,INTERFACE_INCLUDE_DIRECTORIES>)
    target_compile_definitions(${target} PRIVATE
        "$<FILTER:$<TARGET_PROPERTY:pulp-format-core,INTERFACE_COMPILE_DEFINITIONS>,EXCLUDE,^PULP_FORMAT_LEGACY_VIEW=>")
    target_compile_features(${target} PRIVATE cxx_std_20)
endfunction()

# Slot probes: their usage (test/format_legacy_view/slot_probes.cmake) is
# shared with cmake-vellum-ui-in-tree-real, which builds them in the mode.
include("${_legacy_view_dir}/slot_probes.cmake")
add_executable(pulp-test-format-slot-probe-legacy "${_legacy_view_dir}/slot_probe.cpp")
pulp_legacy_view_slot_probe(pulp-test-format-slot-probe-legacy legacy)
add_executable(pulp-test-format-slot-probe-ui-free "${_legacy_view_dir}/slot_probe.cpp")
pulp_legacy_view_slot_probe(pulp-test-format-slot-probe-ui-free ui-free)
add_executable(pulp-test-format-slot-probe-shifted "${_legacy_view_dir}/slot_probe.cpp")
pulp_legacy_view_slot_probe(pulp-test-format-slot-probe-shifted shifted
    SHADOW_DIR "${CMAKE_CURRENT_BINARY_DIR}/format_legacy_view_shadow")

add_test(NAME format-legacy-view-slot-layout
    COMMAND ${CMAKE_COMMAND}
        -DLEGACY=$<TARGET_FILE:pulp-test-format-slot-probe-legacy>
        -DUI_FREE=$<TARGET_FILE:pulp-test-format-slot-probe-ui-free>
        -DSHIFTED=$<TARGET_FILE:pulp-test-format-slot-probe-shifted>
        -P "${_legacy_view_dir}/compare_slots.cmake")
set_tests_properties(format-legacy-view-slot-layout PROPERTIES
    LABELS "format"
    PULP_SELECT_WITH_TARGETS "pulp-format-core")

# format.cpp is the one format-core source that included a view header.
add_library(pulp-test-format-core-ui-free OBJECT
    "${CMAKE_SOURCE_DIR}/core/format/src/format.cpp")
_pulp_legacy_view_usage(pulp-test-format-core-ui-free)
target_compile_definitions(pulp-test-format-core-ui-free PRIVATE
    PULP_FORMAT_LEGACY_VIEW=0 PULP_TEST_REQUIRE_NO_VIEW_INCLUDE_PATH=1)
target_compile_options(pulp-test-format-core-ui-free PRIVATE -include "${_legacy_view_poison}")

# The object library builds with the tests, so a compile failure fails the
# build. This test checks the build product: the object exists and is newer
# than the sources it compiles, so a build that skipped the target fails here.
add_test(NAME format-core-ui-free-compile
    COMMAND ${CMAKE_COMMAND}
        "-DOBJECTS=$<TARGET_OBJECTS:pulp-test-format-core-ui-free>"
        "-DINPUTS=${CMAKE_SOURCE_DIR}/core/format/src/format.cpp;${CMAKE_SOURCE_DIR}/core/format/include/pulp/format/processor.hpp"
        "-DPRESENT=$<TARGET_OBJECTS:pulp-test-format-core-ui-free-all>"
        -P "${_legacy_view_dir}/check_objects_built.cmake")
set_tests_properties(format-core-ui-free-compile PROPERTIES
    LABELS "format"
    PULP_SELECT_WITH_TARGETS "pulp-format-core")

# app_updates_bridge.hpp is installed in an SDK with the UI from Vellum, which
# defines the macro 0, so processor.hpp declares the pulp::format::view stand-in
# namespace there. Its definition is compiled in that configuration with
# processor.hpp included first, which is what a consumer that includes both sees:
# a view:: spelled inside pulp::format would resolve to the stand-in and fail.
# EditorBridge itself is UI-free, so its include path is the editor bridge's.
add_library(pulp-test-format-app-updates-ui-free OBJECT EXCLUDE_FROM_ALL
    "${CMAKE_SOURCE_DIR}/core/format/src/app_updates_bridge.cpp")
_pulp_legacy_view_usage(pulp-test-format-app-updates-ui-free)
target_include_directories(pulp-test-format-app-updates-ui-free PRIVATE
    $<TARGET_PROPERTY:pulp-editor-bridge,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(pulp-test-format-app-updates-ui-free PRIVATE
    PULP_FORMAT_LEGACY_VIEW=0)
target_compile_options(pulp-test-format-app-updates-ui-free PRIVATE
    -include pulp/format/processor.hpp)
add_test(NAME format-app-updates-bridge-ui-free-compile
    COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}"
        --target pulp-test-format-app-updates-ui-free -j 1)
set_tests_properties(format-app-updates-bridge-ui-free-compile PROPERTIES
    LABELS "format"
    PULP_SELECT_WITH_TARGETS "pulp-format-core")

# The --system-include-dir arguments for `target`: ask CMake to evaluate the
# configured probe's actual compile closure. A small interface context links
# what the probe itself links (its LINK_LIBRARIES, PRIVATE edges included,
# since those are what its compiler sees), so conditional expressions use the
# active configuration and LINK_ONLY edges stay out of transitive compile
# properties. CMake then applies INTERFACE_SYSTEM_INCLUDE_DIRECTORIES
# exactly as it does for the probe's compiler invocation. The checker drops a
# -I directory that is also a system one.
function(_pulp_ui_free_system_include_args out target)
    # CMake's generated compiler command is authoritative for imported SYSTEM
    # includes. Keep the property files as input provenance and diagnostic
    # fixtures; the checker replaces their reconstructed search path with the
    # actual target's ordered -I/-isystem arguments at test time.
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON PARENT_SCOPE)
    set_property(TARGET "${target}" PROPERTY EXPORT_COMPILE_COMMANDS ON)
    string(MAKE_C_IDENTIFIER "${target}" _id)
    set(_context "pulp-ui-free-system-context-${_id}")
    if(NOT TARGET "${_context}")
        add_library("${_context}" INTERFACE)
        target_link_libraries("${_context}" INTERFACE
            "$<GENEX_EVAL:$<TARGET_PROPERTY:${target},LINK_LIBRARIES>>")
    endif()
    # These are configure-generated text inputs, not build products. The
    # changed-surface selector recognizes .txt as such.
    set(_system_file
        "${CMAKE_CURRENT_BINARY_DIR}/ui-free-${_id}-system-$<CONFIG>.txt")
    set(_include_file
        "${CMAKE_CURRENT_BINARY_DIR}/ui-free-${_id}-include-$<CONFIG>.txt")
    file(GENERATE OUTPUT "${_system_file}" CONTENT
        "$<JOIN:$<GENEX_EVAL:$<TARGET_PROPERTY:${_context},INTERFACE_SYSTEM_INCLUDE_DIRECTORIES>>,\n>")
    file(GENERATE OUTPUT "${_include_file}" CONTENT
        "$<JOIN:$<GENEX_EVAL:$<TARGET_PROPERTY:${_context},INTERFACE_INCLUDE_DIRECTORIES>>,\n>")
    set_property(TARGET "${_context}" PROPERTY PULP_UI_FREE_SYSTEM_FILE "${_system_file}")
    set_property(TARGET "${_context}" PROPERTY PULP_UI_FREE_INCLUDE_FILE "${_include_file}")
    set(_args "--system-include-dir-file=${_system_file}"
        "--compile-commands=${CMAKE_BINARY_DIR}/compile_commands.json"
        "--compile-target=${target}" "--compile-config=$<CONFIG>")
    set(${out} "${_args}" PARENT_SCOPE)
endfunction()

function(_pulp_ui_free_include_args out target)
    string(MAKE_C_IDENTIFIER "${target}" _id)
    set(_context "pulp-ui-free-system-context-${_id}")
    get_property(_file TARGET "${_context}" PROPERTY PULP_UI_FREE_INCLUDE_FILE)
    set(_args "--include-dir-file=${_file}")
    set(${out} "${_args}" PARENT_SCOPE)
endfunction()

# Regression for the context above: the active conditional edges contribute
# their system and plain include directories, while an edge wrapped in
# LINK_ONLY is excluded from the compile closure. The test reads the generated
# arguments, so it exercises CMake's configured target graph rather than a
# hand-written traversal.
set(_ui_free_context_regression_dir
    "${CMAKE_CURRENT_BINARY_DIR}/ui-free-system-context-regression")
file(MAKE_DIRECTORY "${_ui_free_context_regression_dir}/system"
    "${_ui_free_context_regression_dir}/conditional"
    "${_ui_free_context_regression_dir}/inactive"
    "${_ui_free_context_regression_dir}/link-only"
    "${_ui_free_context_regression_dir}/plain"
    "${_ui_free_context_regression_dir}/lookup-first"
    "${_ui_free_context_regression_dir}/lookup-second")
add_library(pulp-test-ui-free-context-system INTERFACE)
target_include_directories(pulp-test-ui-free-context-system SYSTEM INTERFACE
    "${_ui_free_context_regression_dir}/system")
add_library(pulp-test-ui-free-context-conditional INTERFACE)
target_include_directories(pulp-test-ui-free-context-conditional SYSTEM INTERFACE
    "${_ui_free_context_regression_dir}/conditional")
add_library(pulp-test-ui-free-context-inactive INTERFACE)
target_include_directories(pulp-test-ui-free-context-inactive SYSTEM INTERFACE
    "${_ui_free_context_regression_dir}/inactive")
add_library(pulp-test-ui-free-context-link-only INTERFACE)
target_include_directories(pulp-test-ui-free-context-link-only SYSTEM INTERFACE
    "${_ui_free_context_regression_dir}/link-only")
add_library(pulp-test-ui-free-context-plain INTERFACE)
target_include_directories(pulp-test-ui-free-context-plain INTERFACE
    "${_ui_free_context_regression_dir}/plain")
add_library(pulp-test-ui-free-context-lookup INTERFACE)
target_include_directories(pulp-test-ui-free-context-lookup INTERFACE
    "${_ui_free_context_regression_dir}/lookup-first"
    "${_ui_free_context_regression_dir}/lookup-second")
file(WRITE "${_ui_free_context_regression_dir}/empty.cpp" "int pulp_ui_free_context_regression() { return 0; }\n")
add_library(pulp-test-ui-free-context-root STATIC EXCLUDE_FROM_ALL
    "${_ui_free_context_regression_dir}/empty.cpp")
target_link_libraries(pulp-test-ui-free-context-root PRIVATE
    pulp-test-ui-free-context-system
    "$<$<BOOL:TRUE>:pulp-test-ui-free-context-conditional>"
    "$<$<BOOL:FALSE>:pulp-test-ui-free-context-inactive>"
    "$<LINK_ONLY:pulp-test-ui-free-context-link-only>"
    pulp-test-ui-free-context-plain
    pulp-test-ui-free-context-lookup)
_pulp_ui_free_system_include_args(_ui_free_context_regression_system_args
    pulp-test-ui-free-context-root)
_pulp_ui_free_include_args(_ui_free_context_regression_include_args
    pulp-test-ui-free-context-root)
string(MAKE_C_IDENTIFIER "pulp-test-ui-free-context-root" _ui_free_context_regression_id)
set(_ui_free_context_regression_system_file
    "${CMAKE_CURRENT_BINARY_DIR}/ui-free-${_ui_free_context_regression_id}-system-$<CONFIG>.txt")
set(_ui_free_context_regression_include_file
    "${CMAKE_CURRENT_BINARY_DIR}/ui-free-${_ui_free_context_regression_id}-include-$<CONFIG>.txt")
add_test(NAME format-core-ui-free-system-context-selftest
    COMMAND ${CMAKE_COMMAND}
        "-DSYSTEM_FILE=${_ui_free_context_regression_system_file}"
        "-DINCLUDE_FILE=${_ui_free_context_regression_include_file}"
        "-DROOT=${_ui_free_context_regression_dir}"
        -P "${CMAKE_SOURCE_DIR}/test/format_legacy_view/check_system_context.cmake")
set_tests_properties(format-core-ui-free-system-context-selftest PROPERTIES
    LABELS "format" TIMEOUT 60)

# The hot-reload shell's header is view-coupled with the macro 1, so the
# per-header compile above leaves it out; it is checked here with the macro 0
# (and is also in the macro-0 public header list). With the macro 0 it is the view-free
# ReloadableShellCore a hot-reload plug-in builds on in an SDK whose UI comes
# from Vellum. Its include closure, as the compiler's own preprocessor reads it
# with the macro 0 (`-E -M`, which compiles nothing), must reach no pulp/view,
# pulp/canvas, pulp/render or vellum header. It preprocesses with what
# format-core builds with in this configuration: its include directories and
# definitions, the toolchain and configuration flags (CMAKE_CXX_FLAGS and the
# build type's), its compile options, its language standard and the macOS
# sysroot, deployment target and architecture; the checker applies the
# legacy-view override after all of them. The include directories on the
# command line are also the test's recorded inputs, so a change to any header
# in the closure selects it.
set(_ui_free_closure_flags "")
set(_ui_free_closure_cxx_flags "${CMAKE_CXX_FLAGS}")
if(CMAKE_BUILD_TYPE)
    string(TOUPPER "${CMAKE_BUILD_TYPE}" _ui_free_closure_config)
    string(APPEND _ui_free_closure_cxx_flags " ${CMAKE_CXX_FLAGS_${_ui_free_closure_config}}")
endif()
separate_arguments(_ui_free_closure_cxx_flags NATIVE_COMMAND "${_ui_free_closure_cxx_flags}")
foreach(_flag IN LISTS _ui_free_closure_cxx_flags)
    list(APPEND _ui_free_closure_flags "--flag=${_flag}")
endforeach()
get_property(_ui_free_closure_multi GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(_ui_free_closure_multi)
    foreach(_config IN LISTS CMAKE_CONFIGURATION_TYPES)
        string(TOUPPER "${_config}" _config_upper)
        separate_arguments(_config_flags NATIVE_COMMAND "${CMAKE_CXX_FLAGS_${_config_upper}}")
        foreach(_flag IN LISTS _config_flags)
            list(APPEND _ui_free_closure_flags "$<$<CONFIG:${_config}>:--flag=${_flag}>")
        endforeach()
    endforeach()
endif()
# The language standard: the target's CXX_STANDARD raised by any cxx_std_NN
# compile feature it requires, spelled the way CMake spells it for this compiler.
get_target_property(_ui_free_closure_std pulp-format-core CXX_STANDARD)
if(NOT _ui_free_closure_std)
    set(_ui_free_closure_std "${CMAKE_CXX_STANDARD}")
endif()
get_target_property(_ui_free_closure_features pulp-format-core COMPILE_FEATURES)
foreach(_feature IN LISTS _ui_free_closure_features)
    if(_feature MATCHES "^cxx_std_([0-9]+)$" AND CMAKE_MATCH_1 GREATER _ui_free_closure_std)
        set(_ui_free_closure_std "${CMAKE_MATCH_1}")
    endif()
endforeach()
get_target_property(_ui_free_closure_ext pulp-format-core CXX_EXTENSIONS)
if(_ui_free_closure_ext MATCHES "-NOTFOUND$" OR NOT DEFINED _ui_free_closure_ext)
    set(_ui_free_closure_ext "${CMAKE_CXX_EXTENSIONS}")
endif()
if(_ui_free_closure_ext AND CMAKE_CXX${_ui_free_closure_std}_EXTENSION_COMPILE_OPTION)
    set(_ui_free_closure_std_flag "${CMAKE_CXX${_ui_free_closure_std}_EXTENSION_COMPILE_OPTION}")
else()
    set(_ui_free_closure_std_flag "${CMAKE_CXX${_ui_free_closure_std}_STANDARD_COMPILE_OPTION}")
endif()
if(_ui_free_closure_std_flag)
    list(APPEND _ui_free_closure_flags "--flag=${_ui_free_closure_std_flag}")
endif()
if(APPLE AND CMAKE_OSX_SYSROOT)
    list(APPEND _ui_free_closure_flags "--flag=-isysroot" "--flag=${CMAKE_OSX_SYSROOT}")
endif()
if(APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET)
    list(APPEND _ui_free_closure_flags "--flag=-mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()
set(_ui_free_closure_arch_args "")
if(APPLE)
    # Run the preprocessor once for every configured architecture; a universal
    # target must not silently validate only its first slice.
    foreach(_ui_free_closure_arch IN LISTS CMAKE_OSX_ARCHITECTURES)
        list(APPEND _ui_free_closure_arch_args "--arch=${_ui_free_closure_arch}")
    endforeach()
endif()
if(CMAKE_CXX_COMPILER_TARGET)
    list(APPEND _ui_free_closure_flags "--flag=--target=${CMAKE_CXX_COMPILER_TARGET}")
endif()
_pulp_ui_free_system_include_args(_ui_free_shell_system_include_args pulp-format-core)
_pulp_ui_free_include_args(_ui_free_shell_transitive_include_args pulp-format-core)
add_test(NAME format-reloadable-shell-ui-free-closure
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/scripts/ui_free_header_closure.py"
        --compiler "${CMAKE_CXX_COMPILER}"
        --header "${CMAKE_SOURCE_DIR}/core/format/include/pulp/format/reload/reloadable_shell.hpp"
        "--include-dir;$<JOIN:$<TARGET_PROPERTY:pulp-format-core,INCLUDE_DIRECTORIES>,;--include-dir;>"
        "--define=$<JOIN:$<TARGET_PROPERTY:pulp-format-core,COMPILE_DEFINITIONS>,;--define=>"
        ${_ui_free_shell_transitive_include_args}
        ${_ui_free_closure_flags}
        ${_ui_free_closure_arch_args}
        "--flag=$<JOIN:$<TARGET_PROPERTY:pulp-format-core,COMPILE_OPTIONS>,;--flag=>"
        ${_ui_free_shell_system_include_args}
    COMMAND_EXPAND_LISTS)
set_tests_properties(format-reloadable-shell-ui-free-closure PROPERTIES
    LABELS "format;reload" TIMEOUT 60)
add_test(NAME ui-free-header-closure-selftest
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/scripts/test_ui_free_header_closure.py")
set_tests_properties(ui-free-header-closure-selftest PROPERTIES
    LABELS "format" TIMEOUT 60
    ENVIRONMENT "PULP_TEST_CXX=${CMAKE_CXX_COMPILER}")
add_test(NAME format-header-view-boundary-selftest
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/scripts/test_format_header_view_boundary.py")
set_tests_properties(format-header-view-boundary-selftest PROPERTIES
    LABELS "format" TIMEOUT 60)

# A macro-0 consumer linked against this build's pulp-format-core (built with
# Pulp's view layer) must fail to link on the marker that names the mismatch.
# Built only by the test, since its link is meant to fail. With the UI from
# Vellum in tree, format-core is itself the macro-0 build, so there is no
# mismatch to provoke and the test is not registered.
pulp_test_retired_in_vellum_mode(format-core-mode-mismatch-link _pulp_retired)
if(NOT _pulp_retired)
    add_executable(pulp-test-format-mode-mismatch-consumer EXCLUDE_FROM_ALL
        "${_legacy_view_dir}/mode_mismatch_consumer.cpp")
    target_link_libraries(pulp-test-format-mode-mismatch-consumer PRIVATE pulp::format-core)
    target_compile_definitions(pulp-test-format-mode-mismatch-consumer PRIVATE
        PULP_FORMAT_LEGACY_VIEW=0)
    add_test(NAME format-core-mode-mismatch-link
        COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}"
            --target pulp-test-format-mode-mismatch-consumer -j 1)
    set_tests_properties(format-core-mode-mismatch-link PROPERTIES
        LABELS "format"
        PASS_REGULAR_EXPRESSION "pulp_format_core_was_built_with_PULP_FORMAT_LEGACY_VIEW_0"
        PULP_SELECT_WITH_TARGETS "pulp-format-core")
endif()

pulp_test_retired_in_vellum_mode(format-core-poison-control _pulp_retired)
if(TARGET pulp-view-core AND NOT _pulp_retired)
    add_library(pulp-test-format-core-poison-control OBJECT EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/core/format/src/format.cpp")
    _pulp_legacy_view_usage(pulp-test-format-core-poison-control)
    target_include_directories(pulp-test-format-core-poison-control PRIVATE
        $<TARGET_PROPERTY:pulp-view-core,INTERFACE_INCLUDE_DIRECTORIES>)
    target_compile_definitions(pulp-test-format-core-poison-control PRIVATE
        PULP_FORMAT_LEGACY_VIEW=1)
    target_compile_options(pulp-test-format-core-poison-control PRIVATE
        -include "${_legacy_view_poison}")
    add_test(NAME format-core-poison-control
        COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}"
            --target pulp-test-format-core-poison-control -j 1)
    set_tests_properties(format-core-poison-control PROPERTIES
        LABELS "format"
        PASS_REGULAR_EXPRESSION "pulp_format_core_must_not_name_view"
        FAIL_REGULAR_EXPRESSION "file not found|No such file or directory"
        PULP_SELECT_WITH_TARGETS "pulp-format-core")
endif()

# The format adapters in the same mode. The VST3 and CLAP editor-host contract
# tests are compiled again with every adapter source and format.cpp at
# PULP_FORMAT_LEGACY_VIEW=0, under the view poison, with no pulp/view header
# reachable: the adapters an SDK with Vellum UI ships, opening a
# Processor::editor_factory() editor with nothing of Pulp's view behind them.
# format-adapters-ui-free-symbols checks each binary really holds the mode-0
# Processor (its reserved create_view slot, not the legacy one), with the
# mode-1 build of the same test as the control.
set(_ui_free_adapter_pairs "")
function(_pulp_ui_free_adapter_test target)
    cmake_parse_arguments(PARSE_ARGV 1 _arg "" "TEST;LEGACY" "SOURCES;LIBRARIES;DEFINITIONS")
    add_executable(${target} "${CMAKE_SOURCE_DIR}/test/${_arg_TEST}"
        "${CMAKE_SOURCE_DIR}/core/format/src/format.cpp" ${_arg_SOURCES})
    target_include_directories(${target} PRIVATE "${CMAKE_SOURCE_DIR}/test")
    target_link_libraries(${target} PRIVATE ${_arg_LIBRARIES} Catch2::Catch2WithMain)
    target_compile_definitions(${target} PRIVATE
        PULP_FORMAT_LEGACY_VIEW=0 PULP_TEST_REQUIRE_NO_VIEW_INCLUDE_PATH=1 ${_arg_DEFINITIONS})
    target_compile_options(${target} PRIVATE -include "${_legacy_view_poison}")
    catch_discover_tests(${target} TEST_PREFIX "ui-free." PROPERTIES LABELS "format")
    set(_ui_free_adapter_pairs ${_ui_free_adapter_pairs}
        "$<TARGET_FILE:${target}>|$<TARGET_FILE:${_arg_LEGACY}>" PARENT_SCOPE)
endfunction()

set(_ui_free_format_src "${CMAKE_SOURCE_DIR}/core/format/src")
if(PULP_HAS_VST3 AND TARGET pulp-test-vst3-contract-editor)
    set(_vst3_sources
        "${_ui_free_format_src}/vst3_adapter.cpp"
        "${_ui_free_format_src}/vst3_contract_view.cpp")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND _vst3_sources "${_ui_free_format_src}/vst3_host_run_loop.cpp")
    endif()
    _pulp_ui_free_adapter_test(pulp-test-vst3-contract-editor-ui-free
        TEST test_vst3_contract_editor.cpp
        LEGACY pulp-test-vst3-contract-editor
        SOURCES ${_vst3_sources}
        LIBRARIES pulp::format-core
        DEFINITIONS PULP_VST3=1 PULP_VST3_GUI=1)
endif()
if(PULP_HAS_CLAP AND TARGET pulp-test-clap-contract-editor)
    _pulp_ui_free_adapter_test(pulp-test-clap-contract-editor-ui-free
        TEST test_clap_contract_editor.cpp
        LEGACY pulp-test-clap-contract-editor
        SOURCES
            "${_ui_free_format_src}/clap_adapter.cpp"
            "${_ui_free_format_src}/clap_contract_gui.cpp"
            "${_ui_free_format_src}/clap_host_run_loop.cpp"
            "${_ui_free_format_src}/clap_remote_controls.cpp"
            "${_ui_free_format_src}/clap_note_name.cpp"
        LIBRARIES pulp::format-core clap
        DEFINITIONS PULP_CLAP=1)
    if(PULP_HAS_AUSDK)
        set_target_properties(pulp-test-clap-contract-editor-ui-free PROPERTIES CXX_STANDARD 23)
    endif()
endif()
if(APPLE AND NOT PULP_IOS AND PULP_HAS_AUSDK AND TARGET pulp-test-au-v2-contract-view)
    _pulp_ui_free_adapter_test(pulp-test-au-v2-contract-view-ui-free
        TEST test_au_v2_contract_view.mm
        LEGACY pulp-test-au-v2-contract-view
        SOURCES "${_ui_free_format_src}/au_v2_contract_view.mm"
        LIBRARIES pulp::format-core ausdk
            "-framework AppKit" "-framework AudioToolbox" "-framework AudioUnit"
        DEFINITIONS
            PULP_AU_CONTRACT_VIEW_FACTORY_CLASS=PulpAUContractViewFactory_Test
            PULP_AU_CONTRACT_HOST_VIEW_CLASS=PulpAUContractHostView_Test
            PULP_AU_V2_TEST_HOOKS=1)
    set_target_properties(pulp-test-au-v2-contract-view-ui-free PROPERTIES CXX_STANDARD 23)
    target_compile_options(pulp-test-au-v2-contract-view-ui-free PRIVATE
        $<$<COMPILE_LANGUAGE:OBJCXX>:-std=gnu++23>)
    target_link_options(pulp-test-au-v2-contract-view-ui-free PRIVATE -Wl,-export_dynamic)
endif()
# The macOS AU v3 view controller without its create_view() editor: linked
# against format-core with no view target at all, so any view use it kept is a
# link or compile failure here.
if(APPLE AND NOT PULP_IOS AND PULP_HAS_AUSDK AND TARGET pulp-test-au-v3-view-controller)
    _pulp_ui_free_adapter_test(pulp-test-au-v3-view-controller-ui-free
        TEST test_au_v3_view_controller.mm
        LEGACY pulp-test-au-v3-view-controller
        SOURCES
            "${_ui_free_format_src}/au_adapter.mm"
            "${_ui_free_format_src}/au_view_controller_mac.mm"
            "${_ui_free_format_src}/au_v3_contract_view.mm"
        LIBRARIES pulp::format-core ausdk
            "-framework AppKit" "-framework AudioToolbox" "-framework AVFoundation"
            "-framework CoreAudioKit" "-framework Foundation")
    set_target_properties(pulp-test-au-v3-view-controller-ui-free PROPERTIES
        CXX_STANDARD 23 OBJCXX_STANDARD 23)
endif()
# The standalone app's view-free host (pulp-standalone-contract) with every one
# of its sources at mode 0: the standalone a Vellum-UI SDK ships, hosting a
# contract editor and the plug-in's settings editor.
if(APPLE AND NOT PULP_IOS AND TARGET pulp-standalone-contract
   AND TARGET pulp-test-standalone-contract-editor)
    get_target_property(_standalone_contract_sources pulp-standalone-contract SOURCES)
    set(_standalone_ui_free_sources "")
    foreach(_source IN LISTS _standalone_contract_sources)
        if(IS_ABSOLUTE "${_source}" OR _source MATCHES "^\\$<")
            list(APPEND _standalone_ui_free_sources "${_source}")
        else()
            list(APPEND _standalone_ui_free_sources "${CMAKE_SOURCE_DIR}/${_source}")
        endif()
    endforeach()
    _pulp_ui_free_adapter_test(pulp-test-standalone-contract-editor-ui-free
        TEST test_standalone_contract_editor.mm
        LEGACY pulp-test-standalone-contract-editor
        SOURCES ${_standalone_ui_free_sources}
        LIBRARIES pulp::format-core "-framework AppKit"
        DEFINITIONS PULP_ENABLE_INSPECTOR=0)
endif()
if(_ui_free_adapter_pairs AND CMAKE_NM)
    pulp_test_retired_in_vellum_mode(format-adapters-ui-free-symbols _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME format-adapters-ui-free-symbols
            COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} "-DPAIRS=${_ui_free_adapter_pairs}"
                -P "${_legacy_view_dir}/check_ui_free_symbols.cmake")
        set_tests_properties(format-adapters-ui-free-symbols PROPERTIES
            LABELS "format"
            PULP_SELECT_WITH_TARGETS "pulp-format-core")
    endif()
endif()

# Every pulp-format-core source at PULP_FORMAT_LEGACY_VIEW=0, under the view
# poison and with no pulp/view header reachable: the format-core an SDK with
# Vellum UI builds. Same sources, private definitions and dependencies as
# pulp-format-core, minus the view include directories format.cpp used.
get_target_property(_core_sources pulp-format-core SOURCES)
get_target_property(_core_source_dir pulp-format-core SOURCE_DIR)
set(_core_ui_free_sources "")
foreach(_source IN LISTS _core_sources)
    if(_source MATCHES "^\\$<")
        string(REGEX REPLACE ":src/" ":${_core_source_dir}/src/" _source "${_source}")
    elseif(NOT IS_ABSOLUTE "${_source}")
        set(_source "${_core_source_dir}/${_source}")
    endif()
    list(APPEND _core_ui_free_sources "${_source}")
endforeach()
add_library(pulp-test-format-core-ui-free-all OBJECT ${_core_ui_free_sources})
get_target_property(_core_includes pulp-format-core INCLUDE_DIRECTORIES)
list(FILTER _core_includes EXCLUDE REGEX "pulp-view-core")
target_include_directories(pulp-test-format-core-ui-free-all PRIVATE ${_core_includes})
get_target_property(_core_definitions pulp-format-core COMPILE_DEFINITIONS)
if(_core_definitions)
    target_compile_definitions(pulp-test-format-core-ui-free-all PRIVATE ${_core_definitions})
endif()
get_target_property(_core_links pulp-format-core LINK_LIBRARIES)
if(_core_links)
    target_link_libraries(pulp-test-format-core-ui-free-all PRIVATE ${_core_links})
endif()
foreach(_property IN ITEMS CXX_STANDARD OBJCXX_STANDARD)
    get_target_property(_value pulp-format-core ${_property})
    if(_value)
        set_target_properties(pulp-test-format-core-ui-free-all PROPERTIES ${_property} ${_value})
    endif()
endforeach()
target_compile_definitions(pulp-test-format-core-ui-free-all PRIVATE
    PULP_FORMAT_LEGACY_VIEW=0 PULP_TEST_REQUIRE_NO_VIEW_INCLUDE_PATH=1)
target_compile_options(pulp-test-format-core-ui-free-all PRIVATE -include "${_legacy_view_poison}")

# Every public pulp-format-core header on its own at PULP_FORMAT_LEGACY_VIEW=0,
# under the view poison: one generated translation unit per header, so a
# header-only file no source includes is still compiled. The list is what the
# SDK installs from core/format/include (PulpInstallRules.cmake installs every
# *.hpp and *.h there) minus the headers format_header_view_boundary.py
# declares view-coupled, which belong to pulp-format-view. A new header joins
# at the next configure. The generated sources live in the build tree, which
# the header fan-out guard does not count.
file(GLOB_RECURSE _format_public_headers CONFIGURE_DEPENDS
    RELATIVE "${CMAKE_SOURCE_DIR}/core/format/include"
    "${CMAKE_SOURCE_DIR}/core/format/include/pulp/*.hpp"
    "${CMAKE_SOURCE_DIR}/core/format/include/pulp/*.h")
execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/scripts/format_header_view_boundary.py"
        --repo "${CMAKE_SOURCE_DIR}" --print-view-headers
    OUTPUT_VARIABLE _format_view_headers
    RESULT_VARIABLE _format_view_headers_rc)
if(NOT _format_view_headers_rc EQUAL 0)
    message(FATAL_ERROR "format_legacy_view_tests: could not read the view-coupled header list")
endif()
string(STRIP "${_format_view_headers}" _format_view_headers)
string(REPLACE "\n" ";" _format_view_headers "${_format_view_headers}")
# View-coupled headers whose PULP_FORMAT_LEGACY_VIEW=0 form is view-free, for
# the mode-0 consumers that include them (a hot-reload plug-in whose editor
# comes from a UI package). They compile here too, so a view include or a view
# override that stops depending on the macro fails this build.
set(_format_macro_zero_view_free_headers pulp/format/reload/reloadable_shell.hpp)
foreach(_header IN LISTS _format_macro_zero_view_free_headers)
    if(NOT _header IN_LIST _format_view_headers)
        message(FATAL_ERROR "format_legacy_view_tests: ${_header} is no longer declared "
            "view-coupled; drop it from _format_macro_zero_view_free_headers")
    endif()
    list(REMOVE_ITEM _format_view_headers "${_header}")
endforeach()
set(_header_tu_dir "${CMAKE_CURRENT_BINARY_DIR}/format_core_ui_free_headers")
set(_header_tus "")
set(_ui_free_public_headers "")
foreach(_header IN LISTS _format_public_headers)
    if(_header IN_LIST _format_view_headers)
        continue()
    endif()
    # The AAX headers need the developer-supplied Avid SDK, which is off by
    # default; they compile here only when it is configured.
    if(_header MATCHES "^pulp/format/aax_" AND NOT TARGET pulp-aax-sdk-interface)
        list(APPEND _format_view_headers "${_header}")
        continue()
    endif()
    string(MAKE_C_IDENTIFIER "${_header}" _id)
    set(_tu "${_header_tu_dir}/${_id}.cpp")
    file(CONFIGURE OUTPUT "${_tu}" CONTENT "#include <${_header}>\n")
    list(APPEND _header_tus "${_tu}")
    list(APPEND _ui_free_public_headers "${_header}")
endforeach()
list(LENGTH _header_tus _header_tu_count)
list(LENGTH _format_view_headers _format_view_header_count)
list(LENGTH _format_public_headers _format_public_header_count)
math(EXPR _expected "${_format_public_header_count} - ${_format_view_header_count}")
if(NOT _header_tu_count EQUAL _expected OR _header_tu_count LESS 50)
    message(FATAL_ERROR "format_legacy_view_tests: ${_header_tu_count} format-core header TUs from "
        "${_format_public_header_count} headers less ${_format_view_header_count} view-coupled; "
        "the header list is wrong")
endif()
add_library(pulp-test-format-core-ui-free-headers OBJECT ${_header_tus})
target_include_directories(pulp-test-format-core-ui-free-headers PRIVATE ${_core_includes})
if(_core_definitions)
    target_compile_definitions(pulp-test-format-core-ui-free-headers PRIVATE ${_core_definitions})
endif()
if(_core_links)
    target_link_libraries(pulp-test-format-core-ui-free-headers PRIVATE ${_core_links})
endif()
# Headers that format-core installs for its sibling targets name those
# targets' third-party and Pulp dependencies: the CLAP adapter's clap headers,
# the transport projection's pulp::playback, the AAX SDK.
foreach(_header_dep IN ITEMS clap pulp::playback pulp-aax-sdk-interface)
    if(TARGET ${_header_dep})
        target_link_libraries(pulp-test-format-core-ui-free-headers PRIVATE ${_header_dep})
    endif()
endforeach()
target_compile_features(pulp-test-format-core-ui-free-headers PRIVATE cxx_std_20)
set_target_properties(pulp-test-format-core-ui-free-headers PROPERTIES
    CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_definitions(pulp-test-format-core-ui-free-headers PRIVATE
    PULP_FORMAT_LEGACY_VIEW=0 PULP_TEST_REQUIRE_NO_VIEW_INCLUDE_PATH=1)
target_compile_options(pulp-test-format-core-ui-free-headers PRIVATE
    -include "${_legacy_view_poison}")
if(APPLE)
    # Some format headers declare Objective-C classes for the AU adapters.
    set_source_files_properties(${_header_tus} PROPERTIES COMPILE_OPTIONS "-xobjective-c++")
endif()

# Every header above, and the shell header in the macro-0 header list: each
# one's include closure as the preprocessor reads it at macro 0 must reach no pulp/view,
# pulp/canvas, pulp/render or vellum header. The compile above catches a
# header that names pulp::view; this catches one that includes the UI layer
# or Vellum without naming it. Each header is preprocessed in an isolated
# translation unit that includes it with the same angle-bracket spelling as
# the per-header compile. It uses the effective language mode, include path,
# definitions and options of the header target (including linked dependencies).
# The headers are named by their source paths, so a change to any of them
# selects the test.
set(_ui_free_header_args "")
foreach(_header IN LISTS _ui_free_public_headers)
    list(APPEND _ui_free_header_args --header "${CMAKE_SOURCE_DIR}/core/format/include/${_header}")
endforeach()
set(_ui_free_header_flags ${_ui_free_closure_flags})
list(REMOVE_ITEM _ui_free_header_flags "--flag=${_ui_free_closure_std_flag}")
get_target_property(_ui_free_header_std pulp-test-format-core-ui-free-headers CXX_STANDARD)
if(NOT _ui_free_header_std)
    set(_ui_free_header_std "${CMAKE_CXX_STANDARD}")
endif()
get_target_property(_ui_free_header_features pulp-test-format-core-ui-free-headers COMPILE_FEATURES)
foreach(_feature IN LISTS _ui_free_header_features)
    if(_feature MATCHES "^cxx_std_([0-9]+)$" AND CMAKE_MATCH_1 GREATER _ui_free_header_std)
        set(_ui_free_header_std "${CMAKE_MATCH_1}")
    endif()
endforeach()
get_target_property(_ui_free_header_ext pulp-test-format-core-ui-free-headers CXX_EXTENSIONS)
if(_ui_free_header_ext MATCHES "-NOTFOUND$" OR NOT DEFINED _ui_free_header_ext)
    set(_ui_free_header_ext "${CMAKE_CXX_EXTENSIONS}")
endif()
if(_ui_free_header_ext AND CMAKE_CXX${_ui_free_header_std}_EXTENSION_COMPILE_OPTION)
    set(_ui_free_header_std_flag "${CMAKE_CXX${_ui_free_header_std}_EXTENSION_COMPILE_OPTION}")
else()
    set(_ui_free_header_std_flag "${CMAKE_CXX${_ui_free_header_std}_STANDARD_COMPILE_OPTION}")
endif()
if(_ui_free_header_std_flag)
    list(APPEND _ui_free_header_flags "--flag=${_ui_free_header_std_flag}")
endif()
if(APPLE)
    list(APPEND _ui_free_header_flags "--flag=-xobjective-c++")
endif()
_pulp_ui_free_system_include_args(_ui_free_header_system_include_args
    pulp-test-format-core-ui-free-headers)
_pulp_ui_free_include_args(_ui_free_header_transitive_include_args
    pulp-test-format-core-ui-free-headers)
add_test(NAME format-core-public-headers-ui-free-closure
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/scripts/ui_free_header_closure.py"
        --compiler "${CMAKE_CXX_COMPILER}"
        ${_ui_free_header_args}
        "--include-dir;$<JOIN:$<TARGET_PROPERTY:pulp-test-format-core-ui-free-headers,INCLUDE_DIRECTORIES>,;--include-dir;>"
        "--define=$<JOIN:$<TARGET_PROPERTY:pulp-test-format-core-ui-free-headers,COMPILE_DEFINITIONS>,;--define=>"
        ${_ui_free_header_transitive_include_args}
        ${_ui_free_header_system_include_args}
        ${_ui_free_header_flags}
        ${_ui_free_closure_arch_args}
        "--flag=$<JOIN:$<TARGET_PROPERTY:pulp-test-format-core-ui-free-headers,COMPILE_OPTIONS>,;--flag=>"
    COMMAND_EXPAND_LISTS)
# Compiles every public format-core header; 111-112s alone on m1 at load 6-11
# (3 runs), so 240s keeps a 2x margin. Stays on the required gate, unlabelled.
set_tests_properties(format-core-public-headers-ui-free-closure PROPERTIES
    LABELS "format" TIMEOUT 240
    # Kept off a hosted runner's three cores' other tests: it missed this limit
    # there while passing in under 100 s elsewhere.
    PROCESSORS 3
    RESOURCE_LOCK pulp_python_heavy_selftests
    PULP_SELECT_WITH_TARGETS "pulp-format-core")
unset(_ui_free_header_args)
unset(_ui_free_header_flags)
unset(_ui_free_public_headers)
unset(_ui_free_closure_flags)
unset(_ui_free_closure_cxx_flags)
unset(_ui_free_closure_std)
unset(_ui_free_closure_std_flag)
unset(_ui_free_closure_arch_args)
unset(_ui_free_shell_system_include_args)
unset(_ui_free_shell_transitive_include_args)
unset(_ui_free_header_system_include_args)
unset(_ui_free_header_transitive_include_args)
unset(_ui_free_header_std)
unset(_ui_free_header_std_flag)
unset(_ui_free_context_regression_system_args)
unset(_ui_free_context_regression_include_args)
unset(_ui_free_context_regression_system_file)
unset(_ui_free_context_regression_include_file)

# ReloadableEditorShell at mode 0 against logic fixtures built in each mode:
# two generations at mode 0 (a swap rebuilds the editor and never calls the
# retired logic) and one at mode 1 (refused by the build fingerprint). With the
# UI from Vellum in tree, format-core's interface sets mode 0 and its archive
# has no mode-1 slots, so the mode-1 fixture cannot be built: the test gets
# RELOAD_EDITOR_NO_LEGACY_FIXTURE in its place and compiles that case out.
if(NOT WIN32 AND TARGET pulp-format-core)
    # The public reload shell header defaults the watcher to enabled.  The
    # format-core target must publish the profile binding so release archives
    # compile the watcher out and consumers see the same declaration set.
    if(PULP_PROFILE STREQUAL "release")
        set(_expected_reload_watcher 0)
    else()
        set(_expected_reload_watcher 1)
    endif()
    foreach(_reload_property COMPILE_DEFINITIONS INTERFACE_COMPILE_DEFINITIONS)
        get_target_property(_reload_definitions pulp-format-core ${_reload_property})
        set(_reload_values "")
        foreach(_reload_definition IN LISTS _reload_definitions)
            if(_reload_definition MATCHES "PULP_RELOAD_DEV_WATCHER=([01])")
                list(APPEND _reload_values "${CMAKE_MATCH_1}")
            endif()
        endforeach()
        list(REMOVE_DUPLICATES _reload_values)
        list(LENGTH _reload_values _reload_value_count)
        if(NOT _reload_value_count EQUAL 1 OR
           NOT "${_reload_values}" STREQUAL "${_expected_reload_watcher}")
            message(FATAL_ERROR
                "format-core ${_reload_property} must contain exactly one "
                "PULP_RELOAD_DEV_WATCHER=${_expected_reload_watcher}; "
                "got [${_reload_definitions}]")
        endif()
    endforeach()
    unset(_reload_property)
    unset(_reload_definitions)
    unset(_reload_definition)
    unset(_reload_values)
    unset(_reload_value_count)
    add_test(NAME format-reload-watcher-profile-binding
        COMMAND ${CMAKE_COMMAND} -E true)
    set_tests_properties(format-reload-watcher-profile-binding PROPERTIES
        LABELS "format;reload;cmake")

    function(_pulp_reload_editor_fixture target generation legacy_view)
        add_library(${target} MODULE "${CMAKE_SOURCE_DIR}/test/fixtures/reload_logic_editor.cpp")
        set_target_properties(${target} PROPERTIES PREFIX "" POSITION_INDEPENDENT_CODE ON)
        target_link_libraries(${target} PRIVATE pulp::format-core)
        target_compile_definitions(${target} PRIVATE
            PULP_RELOAD_FIXTURE_GEN=${generation} PULP_FORMAT_LEGACY_VIEW=${legacy_view})
        # Build at -O0, as a Debug build is, so a fingerprint function with
        # external linkage would be emitted as a weak symbol dyld coalesces
        # with the shell's copy even in a Release lane.
        target_compile_options(${target} PRIVATE -O0)
        if(NOT legacy_view)
            # Processor's mode-0 slots are defined by format.cpp built in that mode.
            target_sources(${target} PRIVATE "${CMAKE_SOURCE_DIR}/core/format/src/format.cpp")
        endif()
    endfunction()
    _pulp_reload_editor_fixture(pulp-reload-logic-editor-gen1 1 0)
    _pulp_reload_editor_fixture(pulp-reload-logic-editor-gen2 2 0)
    set(_reload_editor_fixtures pulp-reload-logic-editor-gen1 pulp-reload-logic-editor-gen2)
    set(_reload_editor_legacy_definition RELOAD_EDITOR_NO_LEGACY_FIXTURE=1)
    if(NOT PULP_UI_FROM_VELLUM_IN_TREE)
        _pulp_reload_editor_fixture(pulp-reload-logic-editor-legacy 1 1)
        list(APPEND _reload_editor_fixtures pulp-reload-logic-editor-legacy)
        set(_reload_editor_legacy_definition
            RELOAD_EDITOR_LEGACY_MODE="$<TARGET_FILE:pulp-reload-logic-editor-legacy>")
    endif()

    add_executable(pulp-test-reloadable-editor-shell
        "${CMAKE_SOURCE_DIR}/test/test_reloadable_editor_shell.cpp"
        # Built here at mode 0, like format.cpp, rather than taken from
        # format-core's archive.
        "${CMAKE_SOURCE_DIR}/core/format/src/reloadable_editor_shell.cpp"
        "${CMAKE_SOURCE_DIR}/core/format/src/format.cpp")
    target_link_libraries(pulp-test-reloadable-editor-shell PRIVATE
        pulp::format-core Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
    find_package(Threads REQUIRED)
    target_link_libraries(pulp-test-reloadable-editor-shell PRIVATE Threads::Threads)
    target_compile_options(pulp-test-reloadable-editor-shell PRIVATE -O0)
    target_compile_definitions(pulp-test-reloadable-editor-shell PRIVATE
        PULP_FORMAT_LEGACY_VIEW=0 PULP_TEST_REQUIRE_NO_VIEW_INCLUDE_PATH=1
        PULP_RELOAD_DEV_WATCHER=1
        RELOAD_EDITOR_GEN1="$<TARGET_FILE:pulp-reload-logic-editor-gen1>"
        RELOAD_EDITOR_GEN2="$<TARGET_FILE:pulp-reload-logic-editor-gen2>"
        ${_reload_editor_legacy_definition}
        # In the build tree: macOS dyld refuses an unsigned image from a
        # world-writable temp directory.
        RELOAD_WATCH_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    set_property(TARGET pulp-test-reloadable-editor-shell
        PROPERTY PULP_RELOAD_DEV_WATCHER_OVERRIDE ON)
    target_compile_options(pulp-test-reloadable-editor-shell PRIVATE -include "${_legacy_view_poison}")
    add_dependencies(pulp-test-reloadable-editor-shell ${_reload_editor_fixtures})
    catch_discover_tests(pulp-test-reloadable-editor-shell PROPERTIES LABELS "format;reload")

    # The shell's public header is an interface: the reload stack it is built
    # on stays in its .cpp, out of every TU that names the shell.
    include("${PULP_ROOT_DIR}/test/support/PulpHeaderWeight.cmake")
    pulp_add_header_weight_test(format-header-weight-reloadable-editor-shell
        HEADER pulp/format/reload/reloadable_editor_shell.hpp USAGE pulp-format-core
        DEFINITIONS PULP_FORMAT_LEGACY_VIEW=0
        FORBID "reload/(reloadable_shell_core|processor_hotswap_slot|reload_controller|reload_library|reload_transaction)\\.hpp"
        # About 5,000 lines over each measurement: 80,282 with libc++, 102,790
        # with GCC 15's libstdc++. Pulp's and choc's share is the same 7,400
        # lines in both; the difference is the standard library.
        MAX_LINES 85000 MAX_LINES_LIBSTDCXX 108000
        LABELS "format;reload;header-weight")
endif()

# A target that defines one PULP_FORMAT_LEGACY_VIEW value while linking a
# format target whose interface sets the other compiles in whichever -D comes
# last. Every target in this directory is checked once it is fully configured.
include("${_legacy_view_dir}/legacy_view_define_check.cmake")
cmake_language(DEFER DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    CALL pulp_legacy_view_check_definitions pulp-format-core "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME format-legacy-view-define-conflicts
    COMMAND ${CMAKE_COMMAND}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/format-legacy-view-define-check
        -P "${_legacy_view_dir}/check_define_conflicts.cmake")
set_tests_properties(format-legacy-view-define-conflicts PROPERTIES
    LABELS "format;cmake" TIMEOUT 120)
