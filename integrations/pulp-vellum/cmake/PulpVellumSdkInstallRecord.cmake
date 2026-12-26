# Install step, after the Vellum SDK is copied (PulpInstallRules.cmake). Writes
# pulp-vellum-provenance.json beside the copy, from the copy itself.
#   PULP_VELLUM_SDK_ROOT, PULP_VELLUM_SDK_VERSION, PULP_VELLUM_SDK_DEST, PULP_VELLUM_LOCK_FILE
include("${CMAKE_CURRENT_LIST_DIR}/PulpVellumSdkProvenance.cmake")
pulp_vellum_sdk_provenance("${PULP_VELLUM_SDK_ROOT}" "${PULP_VELLUM_SDK_DEST}"
    "${PULP_VELLUM_SDK_VERSION}" "${PULP_VELLUM_LOCK_FILE}" "${PULP_VELLUM_LOCK_PLATFORM}" _pulp_vellum_record)
file(WRITE "${PULP_VELLUM_SDK_DEST}/pulp-vellum-provenance.json" "${_pulp_vellum_record}\n")
string(JSON _pulp_vellum_source GET "${_pulp_vellum_record}" source)
message(STATUS "Vellum ${PULP_VELLUM_SDK_VERSION} provenance: ${_pulp_vellum_source}")
if(_pulp_vellum_source STREQUAL "pinned-release")
    file(INSTALL "${PULP_VELLUM_SDK_ROOT}/../pulp-sdk-manifest.txt"
        DESTINATION "${PULP_VELLUM_SDK_DEST}/../.."
        TYPE FILE RENAME "vellum-sdk-manifest.txt")
endif()
