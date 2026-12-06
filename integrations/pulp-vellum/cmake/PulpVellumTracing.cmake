# One Perfetto runtime for a plug-in with a Vellum UI.
#
# Included by integrations/pulp-vellum/CMakeLists.txt after find_package(Vellum).
# A tracing build (PULP_TRACING=ON) against a Vellum SDK built with tracing
# (the package config's Vellum_TRACING) traces through the runtime the Vellum
# foundation library carries and exports: pulp-vellum-tracing forwards
# pulp::runtime::Tracing to vellum::runtime::Tracing, and
# pulp_tracing_set_runtime_provider() makes it pulp::tracing's runtime, so no
# Pulp image links a Perfetto of its own. Pulp's trace macros then compile
# against the foundation's category registry, so configure stops unless the
# SDK was built from Pulp's Perfetto release and declares the same categories
# in the same order. A Vellum SDK without tracing carries no Perfetto; Pulp
# keeps its own and the Vellum UI's own events are not traced.

if(NOT PULP_TRACING)
    return()
endif()
if(NOT Vellum_TRACING)
    message(STATUS
        "pulp-vellum: PULP_TRACING=ON with a Vellum SDK built without tracing: Vellum UI "
        "trace events (editor_first_present, the renderer's graphics.* tracks) are not "
        "recorded with this SDK; use a tracing Vellum SDK (VELLUM_ENABLE_TRACING=ON, "
        "through Vellum_DIR). Pulp's own events are traced with Pulp's Perfetto.")
    return()
endif()
if(NOT Vellum_PERFETTO_VERSION STREQUAL PULP_PERFETTO_VERSION OR
   NOT Vellum_PERFETTO_SHA256 STREQUAL PULP_PERFETTO_SHA256)
    message(FATAL_ERROR
        "pulp-vellum: PULP_TRACING=ON traces through the Vellum SDK's Perfetto, built "
        "from ${Vellum_PERFETTO_VERSION} (${Vellum_PERFETTO_SHA256}), but Pulp pins "
        "${PULP_PERFETTO_VERSION} (${PULP_PERFETTO_SHA256}). Both sides compile "
        "Perfetto's inline code against one runtime, so the releases must match.")
endif()
get_filename_component(_pulp_vellum_tracing_prefix "${Vellum_DIR}/../../.." ABSOLUTE)
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -I
        "${PULP_ROOT_DIR}/tools/scripts/trace_categories_check.py"
        "${PULP_ROOT_DIR}/core/runtime/include/pulp/runtime/trace.hpp"
        "${_pulp_vellum_tracing_prefix}/mirror/include/vellum/runtime/trace.hpp"
    RESULT_VARIABLE _pulp_vellum_tracing_result
    OUTPUT_VARIABLE _pulp_vellum_tracing_output
    ERROR_VARIABLE _pulp_vellum_tracing_output)
if(NOT _pulp_vellum_tracing_result EQUAL 0)
    message(FATAL_ERROR
        "pulp-vellum: PULP_TRACING=ON traces through the Vellum SDK's Perfetto, but the "
        "trace categories differ. Each trace macro compiles in its category's index, "
        "so the lists must hold the same names in the same order.\n"
        "${_pulp_vellum_tracing_output}")
endif()

# The forwarder needs Pulp's runtime headers, not its archive: pulp-runtime
# links pulp::tracing, which will link this library.
add_library(pulp-vellum-tracing STATIC
    "${PULP_ROOT_DIR}/integrations/pulp-vellum/src/trace_through_vellum.cpp")
target_include_directories(pulp-vellum-tracing PRIVATE
    "$<TARGET_PROPERTY:pulp-runtime,INTERFACE_INCLUDE_DIRECTORIES>")
target_compile_features(pulp-vellum-tracing PUBLIC cxx_std_20)
target_compile_definitions(pulp-vellum-tracing PRIVATE
    PULP_TRACING_ENABLED=1 PULP_TRACING_EXTERNAL_RUNTIME=1)
target_link_libraries(pulp-vellum-tracing PUBLIC Vellum::MirrorFoundation)
pulp_tracing_set_runtime_provider(pulp-vellum-tracing)
message(STATUS
    "pulp-vellum: tracing through the Vellum foundation library's Perfetto "
    "(${Vellum_PERFETTO_VERSION}); no Pulp image links a Perfetto of its own.")
