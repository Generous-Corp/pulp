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
    # Match verified project locks to this archive even when the SDK has
    # not been activated. Only cli_delegate.cpp consumes the artifact pin.
    set_property(SOURCE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../cli_delegate.cpp"
        APPEND PROPERTY COMPILE_DEFINITIONS
            PULP_VELLUM_IMPORT_COMMIT="${PULP_VELLUM_sha}"
            PULP_VELLUM_IMPORT_TARGET="${PULP_VELLUM_LOCK_PLATFORM}"
            PULP_VELLUM_IMPORT_DIGEST="${PULP_VELLUM_sdk_digest}"
            PULP_VELLUM_IMPORT_MANIFEST="${PULP_VELLUM_sdk_manifest_digest}")
    set(${out} "${_version}" PARENT_SCOPE)
endfunction()
