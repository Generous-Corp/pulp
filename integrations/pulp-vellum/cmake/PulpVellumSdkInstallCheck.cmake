# Install step, before the Vellum SDK is copied into an SDK installed from a tree
# built with PULP_UI_FROM_VELLUM_IN_TREE (PulpInstallRules.cmake). Refuses a
# Vellum that is not an installed SDK root, or a root that holds more than
# Vellum, so the install never copies a shared prefix.
#   PULP_VELLUM_SDK_DIR, PULP_VELLUM_SDK_ROOT, PULP_VELLUM_SDK_VERSION
include("${CMAKE_CURRENT_LIST_DIR}/PulpVellumSdkProvenance.cmake")
if(PULP_VELLUM_SDK_VERSION STREQUAL ""
        OR NOT EXISTS "${PULP_VELLUM_SDK_ROOT}/lib/cmake/Vellum/VellumConfig.cmake")
    message(FATAL_ERROR "PULP_SDK_UI_FROM_VELLUM: the Vellum package this tree was built "
        "against ('${PULP_VELLUM_SDK_DIR}', version '${PULP_VELLUM_SDK_VERSION}') is not an "
        "installed SDK root with lib/cmake/Vellum, so the install cannot carry it. Configure "
        "against an installed Vellum SDK.")
endif()
pulp_vellum_sdk_dedicated_root("${PULP_VELLUM_SDK_ROOT}" _pulp_vellum_root_reason)
if(_pulp_vellum_root_reason)
    message(FATAL_ERROR "PULP_SDK_UI_FROM_VELLUM: ${PULP_VELLUM_SDK_ROOT} is not a dedicated "
        "Vellum SDK (${_pulp_vellum_root_reason}), so the install would copy more than Vellum. "
        "Configure against a Vellum SDK installed into its own prefix.")
endif()
