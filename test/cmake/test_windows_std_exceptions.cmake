#[[
Exceptions thrown by a consumer's own library, linked after Pulp's Skia and Dawn
archives. The archives are built without exceptions; FindSkia.cmake links an
object that keeps their exception classes out of the image.

  cmake -DWORK_DIR=<scratch> -DPLATFORM=<x64|ARM64>
        (-DSDK_DIR=<installed SDK> | -DPULP_BUILD_DIR=<build> [-DCONFIG=<config>])
        -P test_windows_std_exceptions.cmake
]]
cmake_minimum_required(VERSION 3.24)

foreach(_name IN ITEMS WORK_DIR PLATFORM)
    if(NOT ${_name})
        message(FATAL_ERROR "-D${_name}= is required")
    endif()
endforeach()
if(NOT CONFIG)
    set(CONFIG Release)
endif()
file(REMOVE_RECURSE "${WORK_DIR}")

function(_run)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE _result
        OUTPUT_VARIABLE _output ERROR_VARIABLE _output)
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "failed (${_result}): ${ARGN}\n${_output}")
    endif()
endfunction()

if(NOT SDK_DIR)
    set(SDK_DIR "${WORK_DIR}/sdk")
    _run("${CMAKE_COMMAND}" --install "${PULP_BUILD_DIR}" --config "${CONFIG}" --prefix "${SDK_DIR}")
endif()
cmake_path(ABSOLUTE_PATH SDK_DIR NORMALIZE)

function(_build name)
    _run("${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools/validation/sdk-smoke/windows-std-exceptions"
        -B "${WORK_DIR}/${name}" -A "${PLATFORM}" "-DPulp_DIR=${SDK_DIR}/lib/cmake/Pulp" ${ARGN})
    _run("${CMAKE_COMMAND}" --build "${WORK_DIR}/${name}" --config "${CONFIG}"
        --target app Probe_CLAP load)
endfunction()

# Runs every case and lists the failing ones.
function(_failures out_var name)
    file(READ "${WORK_DIR}/${name}/plugin-${CONFIG}.txt" _plugin)
    set(_found)
    foreach(_program IN ITEMS app plugin)
        set(_command "${WORK_DIR}/${name}/${CONFIG}/app.exe")
        if(_program STREQUAL "plugin")
            set(_command "${WORK_DIR}/${name}/${CONFIG}/load.exe" "${_plugin}")
        endif()
        set(_ended FALSE)
        foreach(_case RANGE 50)
            execute_process(COMMAND ${_command} ${_case} RESULT_VARIABLE _result
                OUTPUT_VARIABLE _output ERROR_VARIABLE _output OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(_result EQUAL 99)
                set(_ended TRUE)
                break()
            endif()
            message(STATUS "${name}, ${_program}: ${_output} (${_result})")
            if(NOT _result EQUAL 0)
                list(APPEND _found "${_program}: ${_output} (${_result})")
            endif()
        endforeach()
        if(NOT _ended OR _case EQUAL 0)
            message(FATAL_ERROR "${name}, ${_program}: the cases did not run to their end")
        endif()
    endforeach()
    set(${out_var} "${_found}" PARENT_SCOPE)
endfunction()

_build(protected)
_failures(_failed protected)
if(_failed)
    list(JOIN _failed "\n" _failed)
    message(FATAL_ERROR "exceptions lost with Pulp's object linked:\n${_failed}")
endif()

# The object must be on the link line ahead of the archives, and the classes
# must come from it. The consumer's library must be behind them, or the
# programs above prove nothing.
foreach(_program IN ITEMS app Probe_CLAP)
    file(GLOB_RECURSE _logs "${WORK_DIR}/protected/${_program}.dir/link*.command*.tlog")
    if(NOT _logs)
        message(FATAL_ERROR "no link command recorded for ${_program}")
    endif()
    set(_command)
    foreach(_log IN LISTS _logs)
        file(STRINGS "${_log}" _lines ENCODING UTF-16LE)
        string(APPEND _command "${_lines}")
    endforeach()
    string(TOLOWER "${_command}" _command)
    string(FIND "${_command}" "windows_std_exceptions.obj" _object)
    string(FIND "${_command}" "dawn_combined.lib" _archive)
    string(FIND "${_command}" "thrower.lib" _thrower)
    if(_object LESS 0 OR _archive LESS _object OR _thrower LESS _archive)
        message(FATAL_ERROR "${_program} links the object at ${_object}, dawn_combined.lib at "
            "${_archive} and thrower.lib at ${_thrower}; expected that order")
    endif()
endforeach()
foreach(_map IN ITEMS app plugin)
    foreach(_symbol IN ITEMS "??0runtime_error@std@@QEAA@AEBV" "??0bad_variant_access@std@@QEAA@XZ"
            "??0bad_optional_access@std@@QEAA@XZ" "?_Raise@exception@stdext@@QEBAXXZ")
        string(REPLACE "?" "[?]" _regex "${_symbol}")
        file(STRINGS "${WORK_DIR}/protected/${_map}.map" _lines REGEX "^ *[0-9a-f]+:[0-9a-f]+ +${_regex}")
        if(NOT _lines)
            message(FATAL_ERROR "${_map}.map has no ${_symbol}")
        endif()
        foreach(_line IN LISTS _lines)
            if(NOT _line MATCHES "windows_std_exceptions[.]obj$")
                message(FATAL_ERROR "${_map} does not take this from Pulp's object:\n${_line}")
            endif()
        endforeach()
    endforeach()
endforeach()

# Control: the same programs without the object.
_build(unprotected -DUNPROTECTED=ON)
_failures(_failed unprotected)
foreach(_program IN ITEMS app plugin)
    set(_of_program ${_failed})
    list(FILTER _of_program INCLUDE REGEX "^${_program}: ")
    if(NOT _of_program)
        message(FATAL_ERROR "the ${_program} keeps its exceptions without Pulp's object. If the "
            "archives are now built with exceptions, remove windows_std_exceptions.cpp and this test.")
    endif()
endforeach()
message(STATUS "Windows exceptions behind the Skia and Dawn archives: ok")
