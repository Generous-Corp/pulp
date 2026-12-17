# WGSL tooling closure: pulp-wgsl and the build-time validator reach no 2D
# renderer, canvas or view target, so they outlive the 2D renderer.
#
# The walk is transitive over the link graph, so a forbidden layer that arrives
# through an intermediate archive or a PRIVATE link is found too. The control
# walks a chain that reaches a forbidden layer behind pulp-wgsl the way such a
# regression would, and must be reported, or a pass proves nothing. The forbidden
# layer is a test-only sentinel target, not pulp::canvas, so the control does not
# depend on which UI stack is configured: in-tree Vellum mode resolves
# pulp::canvas to a target with another name and has no pulp-canvas target.
# Included by render_gpu_tests.cmake under PULP_ENABLE_GPU.

if(NOT Python3_Interpreter_FOUND)
    return()
endif()

set(_pulp_wgsl_closure_checker "${CMAKE_SOURCE_DIR}/tools/scripts/link_closure_check.py")
set(_pulp_wgsl_closure_forbidden
    --forbid "pulp-render" --forbid "pulp-canvas*" --forbid "pulp-view*"
    --forbid "pulp-design*" --forbid "pulp-bundled*"
    # Threads::Threads is a directory-scoped import of CMake's own FindThreads
    # that the native writer records as an opaque placeholder; named, not wildcarded.
    --external-ok "threads::threads")
set(_pulp_wgsl_closure_roots --root pulp-wgsl)
if(TARGET pulp-wgsl-validate)
    list(APPEND _pulp_wgsl_closure_roots --root pulp-wgsl-validate)
endif()
add_test(NAME wgsl-link-closure
    COMMAND ${Python3_EXECUTABLE} "${_pulp_wgsl_closure_checker}"
            --graph "${CMAKE_BINARY_DIR}/link-closure-graph.tsv"
            ${_pulp_wgsl_closure_roots} ${_pulp_wgsl_closure_forbidden})

add_library(pulp-wgsl-closure-control-leaf STATIC EXCLUDE_FROM_ALL
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/link_closure_control/empty.cpp)
# The sentinel's name matches the forbidden pulp-canvas* pattern in every UI mode.
add_library(pulp-canvas-wgsl-closure-sentinel STATIC EXCLUDE_FROM_ALL
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/link_closure_control/empty.cpp)
target_link_libraries(pulp-wgsl-closure-control-leaf PRIVATE
    pulp-canvas-wgsl-closure-sentinel)
add_library(pulp-wgsl-closure-control INTERFACE)
target_link_libraries(pulp-wgsl-closure-control INTERFACE
    pulp-wgsl pulp-wgsl-closure-control-leaf)
add_test(NAME wgsl-link-closure-control
    COMMAND ${Python3_EXECUTABLE} "${_pulp_wgsl_closure_checker}"
            --graph "${CMAKE_BINARY_DIR}/link-closure-graph.tsv"
            --root pulp-wgsl-closure-control ${_pulp_wgsl_closure_forbidden})
set_tests_properties(wgsl-link-closure-control PROPERTIES
    PASS_REGULAR_EXPRESSION
        "FAIL pulp-wgsl-closure-control reaches pulp-canvas-wgsl-closure-sentinel: .*-> pulp-wgsl-closure-control-leaf -> pulp-canvas-wgsl-closure-sentinel")
set_tests_properties(wgsl-link-closure wgsl-link-closure-control
    PROPERTIES LABELS "render;gpu-device;link-closure" TIMEOUT 60)

unset(_pulp_wgsl_closure_checker)
unset(_pulp_wgsl_closure_forbidden)
unset(_pulp_wgsl_closure_roots)
