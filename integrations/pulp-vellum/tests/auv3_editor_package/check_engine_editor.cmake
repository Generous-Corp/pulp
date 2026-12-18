# Signs a copy of a built macOS AUv3 host app ad hoc, from the inside out,
# verifies the app, its appex and its framework with
# `codesign --verify --deep --strict`, then loads the signed framework into the
# probe, which opens the Vellum editor in an off-screen window and captures it.
#
#   -DCODESIGN=<codesign> -DPROBE=<probe> -DAPP=<host .app> -DNAME=<plug-in name>
#   -DTYPE=<4cc> -DSUBTYPE=<4cc> -DMANUFACTURER=<4cc> -DEXPECT=scripted|auto
#   -DWORK_DIR=<scratch directory> [-DPROBE_MODE=no-window]

foreach(_var CODESIGN PROBE APP NAME TYPE SUBTYPE MANUFACTURER EXPECT WORK_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "${_var} is required")
    endif()
endforeach()
if(NOT IS_DIRECTORY "${APP}")
    message(FATAL_ERROR "not built: ${APP}")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
get_filename_component(_app_name "${APP}" NAME)
set(_app "${WORK_DIR}/${_app_name}")
# cp -RP keeps the framework's Versions/Current symlinks.
execute_process(COMMAND cp -RP "${APP}" "${WORK_DIR}/" RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "copying ${APP} failed")
endif()

set(_framework "${_app}/Contents/Frameworks/${NAME}AUv3Framework.framework")
set(_appex "${_app}/Contents/PlugIns/${NAME}.appex")
set(_framework_binary "${_framework}/Versions/A/${NAME}AUv3Framework")
foreach(_path "${_framework}" "${_appex}" "${_framework_binary}")
    if(NOT EXISTS "${_path}")
        message(FATAL_ERROR "the host app does not carry ${_path}")
    endif()
endforeach()

function(_sign path)
    execute_process(COMMAND "${CODESIGN}" --force --sign - --timestamp=none "${path}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "codesign ${path} failed: ${_out}${_err}")
    endif()
endfunction()

# Inside out: the Vellum dylibs staged beside the framework binary, the
# framework, the appex, then the app.
file(GLOB _dylibs "${_framework}/Versions/A/*.dylib")
foreach(_dylib IN LISTS _dylibs)
    _sign("${_dylib}")
endforeach()
_sign("${_framework}")
_sign("${_appex}")
_sign("${_app}")

foreach(_bundle "${_app}" "${_appex}" "${_framework}")
    execute_process(COMMAND "${CODESIGN}" --verify --deep --strict "${_bundle}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "codesign --verify --deep --strict ${_bundle} failed: ${_out}${_err}")
    endif()
endforeach()

execute_process(COMMAND "${PROBE}" "${_framework_binary}" "${TYPE}" "${SUBTYPE}"
        "${MANUFACTURER}" "${EXPECT}" "${WORK_DIR}/editor.png" ${PROBE_MODE}
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
message(STATUS "${_out}")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the probe failed (${_rc}): ${_err}")
endif()
message(STATUS "auv3 vellum engine editor (${EXPECT}): ok")
