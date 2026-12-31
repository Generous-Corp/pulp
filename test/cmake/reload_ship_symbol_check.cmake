cmake_minimum_required(VERSION 3.24)
include("${PULP_SOURCE_DIR}/tools/cmake/PulpReleaseArtifactScan.cmake")
pulp_release_artifact_load()
pulp_release_artifact_require(ARTIFACT "${DEV_BIN}" GATES reload-ship IDS devenv.reload-logic-path
    LABEL "dev fixture watcher and environment lookup")
if(DEV_BUILD)
    # The forced fixture links development view/render libraries. Their own
    # hooks are legitimate here, but both reload path lookups must be absent.
    pulp_release_artifact_forbid(ARTIFACT "${SHIP_BIN}" GATES reload-ship
        IDS devenv.reload-logic-path devenv.resolve-logic-path
        LABEL "shipping reload fixture with development dependencies")
else()
    pulp_release_artifact_forbid(ARTIFACT "${SHIP_BIN}" GATES reload-ship dev-env-off
        LABEL "shipping fixture")
endif()

if(NOT PROFILE MATCHES "^(dev|release)$")
    message(FATAL_ERROR "Missing or unknown reload profile '${PROFILE}'")
endif()
foreach(_artifact IN ITEMS "${CONSUMER_BIN}" "${CORE_BIN}")
    if(PROFILE STREQUAL "release")
        pulp_release_artifact_forbid(ARTIFACT "${_artifact}" GATES reload-ship dev-env-off)
    elseif(NOT DEV_BUILD)
        pulp_release_artifact_forbid(ARTIFACT "${_artifact}" GATES dev-env-off)
    endif()
endforeach()
