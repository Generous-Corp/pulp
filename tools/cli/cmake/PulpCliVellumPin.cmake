# pulp_cli_vellum_pin(<target> <out-version>)
# Compiles pulp.lock's pinned Vellum version into <target> as
# PULP_VELLUM_PINNED_VERSION (cli_delegate.cpp), and sets <out-version> to it
# (the tag without its "v"). The CLI's Vellum forwards look for the Vellum an installed SDK
# carries under share/pulp/vellum-sdk/<that version>, and name it when they
# print how to install Vellum.
include_guard(GLOBAL)

function(pulp_cli_vellum_pin target out)
    if(NOT DEFINED PULP_VELLUM_tag)
        include("${PROJECT_SOURCE_DIR}/tools/cmake/PulpVellumLock.cmake")
    endif()
    string(REGEX REPLACE "^v" "" _version "${PULP_VELLUM_tag}")
    target_compile_definitions(${target} PRIVATE PULP_VELLUM_PINNED_VERSION="${_version}")
    set(${out} "${_version}" PARENT_SCOPE)
endfunction()
