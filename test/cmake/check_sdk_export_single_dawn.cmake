# In a tree whose UI comes from Vellum, every target the SDK exports reaches
# Dawn only through Vellum's provider library: no exported target may link
# Pulp's static Skia (and the Dawn it carries) or wgpu-native, and the
# build-time WGSL validator, which keeps a static Dawn of its own, must be
# neither exported nor installed.
#
#   -DBUILD_DIR   a configured tree (generated, not necessarily built)
#   -DEXPORT_FILE optional: check this export file instead of the tree's
#
# The control is the export itself: Pulp::gpu-device must be there and link
# Vellum::SkiaDawnProvider, or the file read is not the SDK's export.
if(NOT BUILD_DIR)
    message(FATAL_ERROR "BUILD_DIR is required")
endif()
if(EXPORT_FILE)
    set(_exports "${EXPORT_FILE}")
else()
    file(GLOB _exports "${BUILD_DIR}/CMakeFiles/Export/*/PulpTargets.cmake")
endif()
list(LENGTH _exports _n)
if(NOT _n EQUAL 1)
    message(FATAL_ERROR "expected one generated PulpTargets.cmake, found ${_n}: ${_exports}")
endif()
file(STRINGS "${_exports}" _lines)

set(_target "")
set(_device_links "")
set(_failures "")
foreach(_line IN LISTS _lines)
    if(_line MATCHES "^add_library\\(Pulp::([A-Za-z0-9_+-]+) ")
        set(_target "Pulp::${CMAKE_MATCH_1}")
    elseif(_line MATCHES "^set_target_properties\\((Pulp::[A-Za-z0-9_+-]+) ")
        set(_target "${CMAKE_MATCH_1}")
    endif()
    if(_line MATCHES "INTERFACE_LINK_LIBRARIES \"([^\"]*)\"")
        set(_links "${CMAKE_MATCH_1}")
        if(_target STREQUAL "Pulp::gpu-device")
            set(_device_links "${_links}")
        endif()
        if(_links MATCHES "(skia::[A-Za-z0-9_]+|libskia[A-Za-z0-9_]*\\.a|libdawn[A-Za-z0-9_]*\\.a|(^|;)webgpu(;|$)|libwgpu_native)")
            list(APPEND _failures "${_target} links ${CMAKE_MATCH_1}")
        endif()
    endif()
    if(_line MATCHES "pulp-wgsl-validate")
        list(APPEND _failures "the export names pulp-wgsl-validate")
    endif()
endforeach()
if(NOT _device_links MATCHES "Vellum::SkiaDawnProvider")
    message(FATAL_ERROR "control: Pulp::gpu-device in ${_exports} does not link "
        "Vellum::SkiaDawnProvider (links: '${_device_links}'); this is not a Vellum-UI SDK export")
endif()

if(NOT EXPORT_FILE)
    file(GLOB_RECURSE _install_scripts "${BUILD_DIR}/cmake_install.cmake")
    if(NOT _install_scripts)
        message(FATAL_ERROR "no cmake_install.cmake under ${BUILD_DIR}")
    endif()
    foreach(_script IN LISTS _install_scripts)
        file(STRINGS "${_script}" _hits REGEX "pulp-wgsl-validate")
        if(_hits)
            list(APPEND _failures "${_script} installs pulp-wgsl-validate")
        endif()
    endforeach()
endif()

if(_failures)
    list(JOIN _failures "\n  " _text)
    message(FATAL_ERROR "sdk-export-single-dawn: more than one Dawn could ship:\n  ${_text}")
endif()
message(STATUS "sdk-export-single-dawn: ok (Pulp::gpu-device links the provider; no exported target links Pulp's Skia, Dawn or wgpu-native; pulp-wgsl-validate is neither exported nor installed)")
