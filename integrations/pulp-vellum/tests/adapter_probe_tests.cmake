# Registers the Vellum SDK's GPU adapter probe as two pulp-vellum ctests.
# Included by this directory's CMakeLists.txt in a configure with
# PULP_BUILD_TESTS and Catch2 (the only configure that registers the bridge's
# tests, so only that configure runs the guard below); expects Vellum_DIR and
# the PULP_VELLUM_SDK_VERSION global property pulp-vellum records.
#
# `pulp doctor gpu` hands rendering health to `vellum diagnose-gpu`, which
# runs the SDK's own `vellum-gpu-adapter-probe`. Run that probe against the
# real GPU runtime: it must pass (exit 0), and with the adapter name dropped
# it must fail for that reason (exit 1). run_adapter_probe.cmake checks the
# exit status and parses the one JSON result exactly. The tests directory is added outside
# pulp-vellum's scope, so Vellum_VERSION is not visible here; pulp-vellum
# records it.
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/PulpVellumAdapterProbe.cmake)
get_filename_component(_vellum_sdk_prefix "${Vellum_DIR}/../../.." ABSOLUTE)
get_property(_vellum_sdk_version GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION)
pulp_vellum_sdk_adapter_probe(_vellum_adapter_probe
    SDK_PREFIX "${_vellum_sdk_prefix}" VERSION "${_vellum_sdk_version}")
if(_vellum_adapter_probe)
    add_test(NAME vellum-sdk-gpu-adapter-probe
        COMMAND ${CMAKE_COMMAND} -DPROBE=${_vellum_adapter_probe} -DEXPECT_RC=0
            -DEXPECT_VERDICT=pass -DEXPECT_REASON=ok
            -P ${CMAKE_CURRENT_LIST_DIR}/run_adapter_probe.cmake)
    set_tests_properties(vellum-sdk-gpu-adapter-probe PROPERTIES
        LABELS pulp-vellum TIMEOUT 60 ENVIRONMENT "MTL_DEBUG_LAYER=0")
    add_test(NAME vellum-sdk-gpu-adapter-probe-empty-adapter
        COMMAND ${CMAKE_COMMAND} -DPROBE=${_vellum_adapter_probe} -DEXPECT_RC=1
            -DARGS=--simulate-empty-adapter
            -DEXPECT_VERDICT=fail -DEXPECT_REASON=empty-adapter
            -P ${CMAKE_CURRENT_LIST_DIR}/run_adapter_probe.cmake)
    set_tests_properties(vellum-sdk-gpu-adapter-probe-empty-adapter PROPERTIES
        LABELS pulp-vellum TIMEOUT 60 ENVIRONMENT "MTL_DEBUG_LAYER=0")
endif()
