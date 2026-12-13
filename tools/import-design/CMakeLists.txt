# pulp-import-design — design file import tool
# Translates Figma/Stitch/v0/Pencil designs to Pulp web-compat JS.
# The versioned detect-only surface is intentionally self-contained so it can
# be linked into the test target without dragging the full pulp::view pipeline
# along.
add_library(pulp-browser-capture-backend STATIC
    browser_capture_backend.cpp
    browser_capture_provenance.cpp
    browser_discovery.cpp
    browser_capture_diagnostics.cpp
    browser_probe_cache.cpp
    node_runtime.cpp)
add_library(pulp::browser-capture-backend ALIAS
    pulp-browser-capture-backend)
target_include_directories(pulp-browser-capture-backend PUBLIC
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(pulp-browser-capture-backend PRIVATE
    PULP_BROWSER_CAPTURE_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/browser_capture/capture.mjs")
target_link_libraries(pulp-browser-capture-backend PUBLIC
    pulp::platform
    pulp::runtime)

# Keep the pure CLI compatibility policy in one compiled object shared by the
# production tool and its adapter tests. Besides avoiding implementation drift,
# this lets coverage from the tests attribute to the exact production object.
add_library(pulp-import-design-cli-policy STATIC
    browser_import_cli_policy.cpp)
target_include_directories(pulp-import-design-cli-policy PUBLIC
    ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-import-design-cli-policy PUBLIC
    pulp::view)

add_executable(pulp-import-design
    pulp_import_design.cpp
    annotated_capture.cpp
    import_design_cli_help.cpp
    import_document_refusals.cpp
    browser_import_cli.cpp
    browser_import_session.cpp
    browser_html_import.cpp
    browser_capture_fonts.cpp
    browser_capture_workspace.cpp
    browser_capture_ir.cpp
    browser_capture_styles.cpp
    browser_capture_controls.cpp
    browser_capture_tree.cpp
    browser_capture_validation.cpp
    browser_knob_sprites.cpp
    svg_shape_lowering.cpp
    claude_html_dependencies.cpp
    html_project_stager.cpp
    html_intake.cpp
    import_detect.cpp
    fig_lane.cpp
    envelope_merge.cpp
    sprite_skins.cpp
    import_png_codec.cpp
    # miniz lets the CLI auto-unpack .pulp.zip exports from the Figma
    # plugin. Compiled here rather than pulled from
    # pulp::runtime because that target's miniz include dirs are PRIVATE
    # and pulp::view doesn't re-export them.
    ${CMAKE_SOURCE_DIR}/external/miniz/miniz.c
    ${CMAKE_SOURCE_DIR}/external/miniz/miniz_tdef.c
    ${CMAKE_SOURCE_DIR}/external/miniz/miniz_tinfl.c
    ${CMAKE_SOURCE_DIR}/external/miniz/miniz_zip.c)
target_include_directories(pulp-import-design PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/external/miniz)
# The CLI lowers browser-captured text through SkParagraph, which needs ICU data
# beside the executable on Windows.
pulp_stage_skia_icu_data(pulp-import-design)
if(WIN32 AND SKIA_FOUND)
    add_test(NAME windows-icu-beside-import-design
        COMMAND ${CMAKE_COMMAND}
            "-DEXE_DIR=$<TARGET_FILE_DIR:pulp-import-design>"
            -P ${CMAKE_SOURCE_DIR}/test/cmake/test_icu_beside_executable.cmake)
    set_tests_properties(windows-icu-beside-import-design PROPERTIES
        LABELS "cmake;skia;windows;runtime" TIMEOUT 30
        PASS_REGULAR_EXPRESSION "icu_beside_executable_verified=true")
endif()
# Lets the CLI locate the offline .fig decoder (a Node subtool) in a dev build.
# Installed builds fall back to $PULP_FIG_DECODE or an upward tools/ search.
target_compile_definitions(pulp-import-design PRIVATE
    PULP_IMPORT_DESIGN_SRC_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(pulp-import-design PRIVATE
    pulp::browser-capture-backend
    pulp-import-design-cli-policy
    pulp::view
    pulp::state
    pulp::platform)

# Match the SDK's bin/ + lib/ install layout so the installed helper can
# resolve shared dependencies such as wgpu-native from the same prefix.
if(APPLE)
    set_target_properties(pulp-import-design PROPERTIES
        INSTALL_RPATH "@executable_path/../lib"
        BUILD_WITH_INSTALL_RPATH FALSE
        MACOSX_RPATH TRUE)
elseif(UNIX)
    set_target_properties(pulp-import-design PROPERTIES
        INSTALL_RPATH "$ORIGIN/../lib"
        BUILD_WITH_INSTALL_RPATH FALSE)
endif()

file(STRINGS
    "${CMAKE_CURRENT_SOURCE_DIR}/browser_capture/runtime_manifest.txt"
    _pulp_browser_capture_runtime_names)
set(_pulp_browser_capture_runtime_files)
foreach(_runtime_name IN LISTS _pulp_browser_capture_runtime_names)
    list(APPEND _pulp_browser_capture_runtime_files
        "browser_capture/${_runtime_name}")
endforeach()
add_custom_target(pulp-browser-capture-runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:pulp-import-design>/browser_capture-v1"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${_pulp_browser_capture_runtime_files}
        "$<TARGET_FILE_DIR:pulp-import-design>/browser_capture-v1"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS ${_pulp_browser_capture_runtime_files}
    COMMENT "Staging browser-capture runtime beside pulp-import-design")
add_dependencies(pulp-import-design pulp-browser-capture-runtime)

# capture.mjs intentionally imports the shared materialized binding contract
# from the sibling jsx-runtime directory. Keep that source of truth in one
# place while staging the relative layout expected by the packaged helper.
set(_pulp_materialized_binding_contract
    "${CMAKE_CURRENT_SOURCE_DIR}/jsx-runtime/materialized_binding_contract.mjs")
set(_pulp_materialized_source_emitter
    "${CMAKE_CURRENT_SOURCE_DIR}/jsx-runtime/materialized_source_emitter.mjs")
set(_pulp_materialized_ids_map
    "${CMAKE_CURRENT_SOURCE_DIR}/jsx-runtime/materialized_ids_map.mjs")
add_custom_target(pulp-jsx-runtime-materialized-contract
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:pulp-import-design>/jsx-runtime"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_pulp_materialized_binding_contract}"
        "$<TARGET_FILE_DIR:pulp-import-design>/jsx-runtime/materialized_binding_contract.mjs"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS "${_pulp_materialized_binding_contract}"
    COMMENT "Staging shared materialized binding contract beside pulp-import-design")
add_dependencies(pulp-import-design pulp-jsx-runtime-materialized-contract)
add_custom_target(pulp-jsx-runtime-materialized-emitter
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:pulp-import-design>/jsx-runtime"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_pulp_materialized_source_emitter}"
        "$<TARGET_FILE_DIR:pulp-import-design>/jsx-runtime/materialized_source_emitter.mjs"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS "${_pulp_materialized_source_emitter}"
    COMMENT "Staging materialized runtime source emitter beside pulp-import-design")
add_dependencies(pulp-import-design pulp-jsx-runtime-materialized-emitter)
add_custom_target(pulp-jsx-runtime-materialized-ids-map
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:pulp-import-design>/jsx-runtime"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_pulp_materialized_ids_map}"
        "$<TARGET_FILE_DIR:pulp-import-design>/jsx-runtime/materialized_ids_map.mjs"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS "${_pulp_materialized_ids_map}"
    COMMENT "Staging materialized ids map helper beside pulp-import-design")
add_dependencies(pulp-import-design pulp-jsx-runtime-materialized-ids-map)

# Release packaging reads the Illustrator helper from the build directory
# beside the importer (install() alone only covers installed trees), and the
# release product matrix requires it in every CLI archive.
set(_pulp_illustrator_helper
    "${CMAKE_CURRENT_SOURCE_DIR}/illustrator_to_svg.py")
add_custom_target(pulp-illustrator-helper
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_pulp_illustrator_helper}"
        "$<TARGET_FILE_DIR:pulp-import-design>/illustrator_to_svg.py"
    DEPENDS "${_pulp_illustrator_helper}"
    COMMENT "Staging Illustrator SVG converter beside pulp-import-design")
add_dependencies(pulp-import-design pulp-illustrator-helper)

set(PULP_NODE_RUNTIME_EXECUTABLE "" CACHE FILEPATH
    "Self-contained target-architecture Node executable staged with design import")
if(PULP_NODE_RUNTIME_EXECUTABLE)
    if(NOT EXISTS "${PULP_NODE_RUNTIME_EXECUTABLE}")
        message(FATAL_ERROR "PULP_NODE_RUNTIME_EXECUTABLE does not exist: ${PULP_NODE_RUNTIME_EXECUTABLE}")
    endif()
    get_filename_component(_pulp_node_runtime_dir
        "${PULP_NODE_RUNTIME_EXECUTABLE}" DIRECTORY)
    set(_pulp_node_runtime_license "${_pulp_node_runtime_dir}/node.LICENSE")
    if(NOT EXISTS "${_pulp_node_runtime_license}")
        message(FATAL_ERROR "Bundled Node license does not exist: ${_pulp_node_runtime_license}")
    endif()
    if(WIN32)
        set(_pulp_node_runtime_name node.exe)
    else()
        set(_pulp_node_runtime_name node)
    endif()
    add_custom_target(pulp-node-runtime
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:pulp-import-design>/browser_capture-v1"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PULP_NODE_RUNTIME_EXECUTABLE}"
            "$<TARGET_FILE_DIR:pulp-import-design>/browser_capture-v1/${_pulp_node_runtime_name}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_pulp_node_runtime_license}"
            "$<TARGET_FILE_DIR:pulp-import-design>/browser_capture-v1/node.LICENSE"
        DEPENDS "${PULP_NODE_RUNTIME_EXECUTABLE}"
        COMMENT "Staging self-contained Node runtime beside pulp-import-design")
    add_dependencies(pulp-node-runtime pulp-browser-capture-runtime)
    add_dependencies(pulp-import-design pulp-node-runtime)
    if(NOT PULP_UI_FROM_VELLUM_IN_TREE)
        install(PROGRAMS "${PULP_NODE_RUNTIME_EXECUTABLE}"
            DESTINATION bin/browser_capture-v1 RENAME "${_pulp_node_runtime_name}")
        install(FILES "${_pulp_node_runtime_license}"
            DESTINATION bin/browser_capture-v1)
    endif()
endif()

# Keep source-prefix/SDK installs equivalent to release archives: the Rust
# `pulp` frontend delegates design import to this sibling executable, which in
# turn requires the JavaScript capture runtime beside it.
#
# With PULP_UI_FROM_VELLUM_IN_TREE the importer is on the mode's unbuilt list
# (it is built on Pulp's design IR), so an SDK installed from that tree ships
# none of it, and `pulp import-design` points at `vellum import` instead.
if(NOT PULP_UI_FROM_VELLUM_IN_TREE)
install(TARGETS pulp-import-design
    RUNTIME DESTINATION bin
    BUNDLE DESTINATION bin)
# Keep the PDF-compatible Illustrator conversion helper available in SDK
# installs alongside the compiled importer.  It remains an explicit boundary:
# Poppler is discovered at runtime and the helper records its own provenance.
install(PROGRAMS
    "${CMAKE_CURRENT_SOURCE_DIR}/illustrator_to_svg.py"
    DESTINATION bin/import-design)
endif()

# Keep the pure-Python Illustrator boundary on the same source-selftest lane as
# the other importer contracts.  It deliberately runs without a configured
# SDK/build dependency so CI can validate converter provenance on the
# build-free lane as well as locally.
if(Python3_EXECUTABLE)
    add_test(NAME illustrator-to-svg-selftest
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_illustrator_to_svg.py")
    set_tests_properties(illustrator-to-svg-selftest PROPERTIES
        LABELS "source-selftest")
endif()

if(NOT PULP_UI_FROM_VELLUM_IN_TREE)
install(FILES ${_pulp_browser_capture_runtime_files}
    DESTINATION bin/browser_capture-v1)
install(FILES
    "${_pulp_materialized_binding_contract}"
    "${_pulp_materialized_source_emitter}"
    "${_pulp_materialized_ids_map}"
    DESTINATION bin/jsx-runtime)
install(FILES
    "${_pulp_materialized_source_emitter}"
    "${_pulp_materialized_ids_map}"
    DESTINATION bin/jsx-runtime)
endif()

# The allocation probe replaces global operator new in this binary so every
# lane's per-frame allocation count is measured the same way.
add_executable(pulp-design-import-bench
    design_import_benchmark.cpp
    design_import_benchmark_ir.cpp
    design_import_benchmark_measure.cpp
    design_import_benchmark_targets.cpp
    ${CMAKE_SOURCE_DIR}/test/harness/rt_allocation_probe.cpp)
target_include_directories(pulp-design-import-bench PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-design-import-bench PRIVATE
    pulp::view
    pulp::state
    pulp::platform)

# Development-only observer used by the Importer Differential Lab. It reads a
# serialized DesignIR directly, avoiding codegen/QuickJS as a confounding layer
# when measuring the candidate importer's native tree.
add_executable(pulp-design-ir-observe
    design_ir_observe.cpp
    observer_script_lane.cpp)
target_include_directories(pulp-design-ir-observe PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/core/render/src)
target_link_libraries(pulp-design-ir-observe PRIVATE
    pulp::view
    pulp::state
    pulp::platform)

# Fixed-clock frame observer for the parity harness's interaction and time
# lanes: replays a frame schedule (host timestamps, input, parameter, resize and
# view attach/detach events) and records every frame.
add_executable(pulp-ui-frames-observe
    ui_frames_observe.cpp)
target_include_directories(pulp-ui-frames-observe PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-ui-frames-observe PRIVATE
    pulp::view
    pulp::state
    pulp::runtime
    pulp::platform)

# Annotated-capture import lane: manifest parse + DesignFrameView codegen.
# Kept as a small static lib so the test target can link the parser/codegen core
# directly (no CLI process spawn) while the CLI below drives it end-to-end.
add_library(pulp-annotated-capture STATIC annotated_capture.cpp)
target_include_directories(pulp-annotated-capture PUBLIC ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-annotated-capture PUBLIC pulp::view)

add_executable(pulp-annotated-capture-import annotated_capture_import.cpp)
target_include_directories(pulp-annotated-capture-import PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-annotated-capture-import PRIVATE
    pulp-annotated-capture pulp::view pulp::state pulp::platform)

# svg_probe — diagnostic: render an SVG via DesignFrameView (SkSVGDOM) to PNG.
add_executable(pulp-svg-probe svg_probe.cpp)
target_include_directories(pulp-svg-probe PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(pulp-svg-probe PRIVATE pulp::view pulp::state pulp::platform pulp-probe-guard)

# Link-order fix for libskia.a → fontconfig on Linux+GNU ld: re-mention
# fontconfig AFTER pulp::view's transitive skia::skia so the linker resolves
# SkFontMgr_New_FontConfig's Fc* references. Caused v0.100.0 release-cli
# linux-x64 to fail; was already in place for pulp-cli.
include(${CMAKE_SOURCE_DIR}/tools/cmake/PulpLinkFontconfig.cmake)
pulp_link_fontconfig_after_skia(pulp-import-design)
pulp_link_fontconfig_after_skia(pulp-design-import-bench)
pulp_link_fontconfig_after_skia(pulp-design-ir-observe)
pulp_link_fontconfig_after_skia(pulp-ui-frames-observe)
pulp_link_fontconfig_after_skia(pulp-annotated-capture-import)
