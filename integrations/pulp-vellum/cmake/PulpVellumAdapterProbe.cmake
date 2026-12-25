# The Vellum SDK's GPU adapter probe, which `vellum diagnose-gpu` runs for
# `pulp doctor gpu` in the Vellum mode. Vellum ships it in the SDK's bin/ from
# 0.2.5.
#
# pulp_vellum_sdk_adapter_probe(<out_var> SDK_PREFIX <dir> VERSION <version>)
# sets <out_var> to the probe's path, or to "" for an SDK older than 0.2.5
# that has none. An SDK of 0.2.5 or later without it is a configure error, so
# doctor gpu never loses its rendering check silently. It is called only where
# the bridge's tests are registered (a configure with PULP_BUILD_TESTS and
# Catch2), so a configure without tests does not check for the probe.
function(pulp_vellum_sdk_adapter_probe out_var)
    cmake_policy(PUSH)
    if(POLICY CMP0174)
        cmake_policy(SET CMP0174 NEW)
    endif()
    cmake_parse_arguments(PARSE_ARGV 1 _probe "" "SDK_PREFIX;VERSION" "")
    cmake_policy(POP)
    if("${_probe_VERSION}" STREQUAL "")
        message(FATAL_ERROR "pulp_vellum_sdk_adapter_probe: no Vellum SDK version given")
    endif()
    set(_path "${_probe_SDK_PREFIX}/bin/vellum-gpu-adapter-probe")
    if(WIN32)
        string(APPEND _path ".exe")
    endif()
    if(EXISTS "${_path}" AND NOT IS_DIRECTORY "${_path}")
        set(${out_var} "${_path}" PARENT_SCOPE)
    elseif(_probe_VERSION VERSION_GREATER_EQUAL 0.2.5)
        message(FATAL_ERROR "The Vellum ${_probe_VERSION} SDK at ${_probe_SDK_PREFIX} has no "
            "bin/vellum-gpu-adapter-probe, which `pulp doctor gpu` reaches through "
            "`vellum diagnose-gpu`.")
    else()
        set(${out_var} "" PARENT_SCOPE)
    endif()
endfunction()
