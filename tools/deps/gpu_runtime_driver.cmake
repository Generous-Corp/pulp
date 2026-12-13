# Evaluate tools/cmake/PulpGpuRuntime.cmake with real CMake and record what it does.
#
# Threat model: this check defends against accidental misconfiguration, drift and agent error. It does not defend against a hostile author with commit access, who could edit this check itself in the same PR; human and agent review of the diff is the control for that. The deny list and shape-only ID checks are recorded boundaries of that model, not defects.
#
# tools/deps/audit.py runs this from a stub project(Pulp NONE) in a real
# configure (a CMakeLists.txt that include()s this file; it also runs under
# cmake -P) and asserts on the record, so
# comments, quoting, escapes, constant conditions, return() and variable
# expansion all mean exactly what CMake makes them mean.
#
#   cmake -DPULP_DRIVER_ROOT=<repo> [-DPULP_DRIVER_MODULE=<pin file>] -DPULP_DRIVER_RECORD=<file>
#         -DPULP_DRIVER_FETCHED_VERSION=<x.y.z> [-DPULP_DRIVER_CACHE_ROOT=<dir>]
#         [-DPULP_DRIVER_PREFIX_MODE=ON] [-DPULP_VELLUM_LOCK_FILE=<lock>]
#         [-DPULP_DRIVER_PLATFORM=<lock platform>]
#         [-DPULP_DRIVER_HELPER_INCLUDES=<file;...>]
#         -P gpu_runtime_driver.cmake
#
# The module runs with the macOS gpu-runtime conditions it gates on. These
# commands are replaced by recorders:
#   include()                    From the pin file: PulpVellumLock.cmake and
#                                PulpGpuRuntimeRecord.cmake under <repo>/tools/cmake
#                                are really included; every other include is
#                                recorded and skipped, and the audit refuses it.
#                                After the lock reader, a `lock` line records the
#                                PULP_VELLUM_LOCK_FILE and selected platform.
#                                While the shared-cache helpers load: recorded as
#                                helper_include, and really included when it is
#                                one of PULP_DRIVER_HELPER_INCLUDES (absolute
#                                paths); anything else stops the run, so no code
#                                the helpers run in a configure is skipped.
#   FetchContent_Declare()       recorded.
#   FetchContent_MakeAvailable() recorded, with any FetchContent source override
#                                in effect; sets <name>_SOURCE_DIR to a fixed
#                                stand-in directory.
#   get_directory_property()     recorded; PROJECT_VERSION of the stand-in
#                                gpu-runtime directory is PULP_DRIVER_FETCHED_VERSION.
#   find_package()               recorded; finds nothing.
#   pulp_check_gpu_runtime_record(), pulp_check_gpu_runtime_archive()
#                                recorded (the prefix integrity checks have their
#                                own tests).
#   message(FATAL_ERROR|SEND_ERROR)
#                                recorded; FATAL_ERROR then stops as CMake would
#                                and SEND_ERROR carries on, as CMake does. The
#                                mode is the first recorded argument. (Where it
#                                was called from comes from CMake's own trace.)
#   pulp_register_fetchcontent_source(), pulp_check_shared_gpu_runtime_source()
#                                NOT replaced: the tree's own helpers run against
#                                the shared cache root PULP_DRIVER_CACHE_ROOT.
#
# Each record line is the command name and its arguments, tab-separated, each
# argument hex-encoded so empty arguments, semicolons and newlines survive.
cmake_minimum_required(VERSION 3.24)

foreach(_pulp_driver_required PULP_DRIVER_ROOT PULP_DRIVER_RECORD PULP_DRIVER_FETCHED_VERSION)
    if(NOT DEFINED ${_pulp_driver_required})
        message(FATAL_ERROR "gpu_runtime_driver: ${_pulp_driver_required} is required")
    endif()
endforeach()
set(_pulp_driver_cmake_dir "${PULP_DRIVER_ROOT}/tools/cmake")
if(NOT DEFINED PULP_DRIVER_MODULE)
    set(PULP_DRIVER_MODULE "${_pulp_driver_cmake_dir}/PulpGpuRuntime.cmake")
endif()
# The inputs move to the driver's own variables and leave the cache, so the
# files evaluated below find no PULP_DRIVER_* entry to tell the driver by.
foreach(_pulp_driver_input ROOT MODULE RECORD FETCHED_VERSION CACHE_ROOT PREFIX_MODE PLATFORM HELPER_INCLUDES)
    string(TOLOWER "_pulp_driver_${_pulp_driver_input}" _pulp_driver_own)
    if(DEFINED PULP_DRIVER_${_pulp_driver_input})
        set(${_pulp_driver_own} "${PULP_DRIVER_${_pulp_driver_input}}")
    endif()
    unset(PULP_DRIVER_${_pulp_driver_input} CACHE)
    unset(PULP_DRIVER_${_pulp_driver_input})
endforeach()
set(_pulp_driver_fetched_dir "/pulp-driver/vellum_gpu_runtime")
file(WRITE "${_pulp_driver_record}" "")

# Records the calling command. A macro, so it reads the caller's ARGV<n>
# variables through ${ARGV${_i}}; the caller sets _pulp_driver_argc first.
macro(_pulp_driver_capture name)
    set(_pulp_driver_line "${name}")
    if(_pulp_driver_argc GREATER 0)
        math(EXPR _pulp_driver_last "${_pulp_driver_argc} - 1")
        foreach(_pulp_driver_i RANGE 0 ${_pulp_driver_last})
            string(HEX "${ARGV${_pulp_driver_i}}" _pulp_driver_hex)
            string(APPEND _pulp_driver_line "\t${_pulp_driver_hex}")
        endforeach()
    endif()
    file(APPEND "${_pulp_driver_record}" "${_pulp_driver_line}\n")
endmacro()

function(FetchContent_Declare)
    set(_pulp_driver_argc ${ARGC})
    _pulp_driver_capture(FetchContent_Declare)
endfunction()

function(FetchContent_MakeAvailable)
    set(_pulp_driver_argc ${ARGC})
    _pulp_driver_capture(FetchContent_MakeAvailable)
    foreach(_pulp_driver_name ${ARGV})
        string(TOUPPER "${_pulp_driver_name}" _pulp_driver_upper)
        set(_pulp_driver_argc 3)
        set(ARGV0 "FETCHCONTENT_SOURCE_DIR_${_pulp_driver_upper}")
        set(ARGV1 "${FETCHCONTENT_SOURCE_DIR_${_pulp_driver_upper}}")
        set(ARGV2 "${FETCHCONTENT_FULLY_DISCONNECTED}")
        _pulp_driver_capture(FetchContentOverrides)
        set(${_pulp_driver_name}_SOURCE_DIR "${_pulp_driver_fetched_dir}" PARENT_SCOPE)
    endforeach()
endfunction()

function(get_directory_property out)
    set(_pulp_driver_argc ${ARGC})
    _pulp_driver_capture(get_directory_property)
    set(_pulp_driver_value "")
    if(ARGC EQUAL 5 AND ARGV1 STREQUAL "DIRECTORY"
       AND ARGV2 STREQUAL "${_pulp_driver_fetched_dir}/gpu-runtime"
       AND ARGV3 STREQUAL "DEFINITION" AND ARGV4 STREQUAL "PROJECT_VERSION")
        set(_pulp_driver_value "${_pulp_driver_fetched_version}")
    endif()
    set(${out} "${_pulp_driver_value}" PARENT_SCOPE)
endfunction()

function(find_package)
    set(_pulp_driver_argc ${ARGC})
    _pulp_driver_capture(find_package)
    set(${ARGV0}_FOUND FALSE PARENT_SCOPE)
endfunction()

function(message)
    if(ARGV0 STREQUAL "FATAL_ERROR" OR ARGV0 STREQUAL "SEND_ERROR")
        set(_pulp_driver_mode "${ARGV0}")
        set(_pulp_driver_argc ${ARGC})
        _pulp_driver_capture(message)
        # As CMake does: FATAL_ERROR stops processing at once; SEND_ERROR marks
        # the configure as failed but lets it go on to the next command.
        if(_pulp_driver_mode STREQUAL "FATAL_ERROR")
            _message(FATAL_ERROR "gpu_runtime_driver: stopped by message(FATAL_ERROR)")
        endif()
    endif()
endfunction()

# Defined after PulpGpuRuntimeRecord.cmake is included, replacing its checks.
# Kept as text because a function written inside a macro body would have its
# ${ARGC} substituted by the macro.
set(_pulp_driver_prefix_stubs [=[
function(pulp_check_gpu_runtime_record)
    set(_pulp_driver_argc ${ARGC})
    _pulp_driver_capture(pulp_check_gpu_runtime_record)
endfunction()
function(pulp_check_gpu_runtime_archive)
    set(_pulp_driver_argc ${ARGC})
    _pulp_driver_capture(pulp_check_gpu_runtime_archive)
endfunction()
]=])

function(_pulp_driver_record_lock)
    set(_pulp_driver_argc ${ARGC})
    _pulp_driver_capture(lock)
endfunction()

# A function, so its argument is exactly what CMake passed (a macro would
# re-expand an escaped \${...}). A passed-through file runs here, and every
# variable it set or changed is copied to the including scope, as include()
# would leave it.
function(include)
    set(_pulp_driver_argc ${ARGC})
    set(_pulp_driver_target "")
    if(ARGC EQUAL 1)
        get_filename_component(_pulp_driver_target "${ARGV0}" REALPATH)
    endif()
    if(_pulp_driver_loading_helpers)
        # What the shared-cache helpers include runs in a real configure too:
        # it is evaluated here, or the run stops. Never skipped.
        _pulp_driver_capture(helper_include)
        if(NOT ARGC EQUAL 1 OR NOT IS_ABSOLUTE "${ARGV0}"
           OR NOT _pulp_driver_target IN_LIST _pulp_driver_helper_includes)
            _message(FATAL_ERROR "gpu_runtime_driver: the shared-cache helpers include "
                "'${ARGV}', which the audit does not model")
        endif()
    else()
        _pulp_driver_capture(include)
        if(NOT _pulp_driver_target STREQUAL "${_pulp_driver_cmake_dir}/PulpVellumLock.cmake"
           AND NOT _pulp_driver_target STREQUAL "${_pulp_driver_cmake_dir}/PulpGpuRuntimeRecord.cmake")
            return()
        endif()
    endif()
    get_cmake_property(_pulp_driver_before VARIABLES)
    foreach(_pulp_driver_var IN LISTS _pulp_driver_before)
        set("_pulp_driver_old_${_pulp_driver_var}" "${${_pulp_driver_var}}")
    endforeach()
    _include("${_pulp_driver_target}")
    if(_pulp_driver_loading_helpers)
    elseif(_pulp_driver_target STREQUAL "${_pulp_driver_cmake_dir}/PulpVellumLock.cmake")
        _pulp_driver_record_lock("${PULP_VELLUM_LOCK_FILE}" "${PULP_VELLUM_LOCK_PLATFORM}")
    else()
        cmake_language(EVAL CODE "${_pulp_driver_prefix_stubs}")
    endif()
    get_cmake_property(_pulp_driver_after VARIABLES)
    foreach(_pulp_driver_var IN LISTS _pulp_driver_after)
        if(_pulp_driver_var MATCHES "^(_pulp_driver_|ARG[VCN])")
            continue()
        endif()
        if(NOT DEFINED "_pulp_driver_old_${_pulp_driver_var}"
           OR NOT "${${_pulp_driver_var}}" STREQUAL "${_pulp_driver_old_${_pulp_driver_var}}")
            set(${_pulp_driver_var} "${${_pulp_driver_var}}" PARENT_SCOPE)
        endif()
    endforeach()
    foreach(_pulp_driver_var IN LISTS _pulp_driver_before)
        if(NOT DEFINED ${_pulp_driver_var})
            unset(${_pulp_driver_var} PARENT_SCOPE)
        endif()
    endforeach()
endfunction()

# The conditions PulpGpuRuntime.cmake gates on for a macOS gpu-runtime build.
set(APPLE TRUE)
set(PULP_IOS FALSE)
set(PULP_SKIA_PROVIDES_DAWN TRUE)
set(SKIA_DIR "/pulp-driver/skia")
set(PULP_BENCHMARK OFF)
set(PULP_DAWN_PROCS_HOST_OWNED OFF)
if(_pulp_driver_prefix_mode)
    set(PULP_GPU_RUNTIME_PREFIX "/pulp-driver/prefix" CACHE PATH "" FORCE)
    set(PULP_GPU_RUNTIME_ARCHIVE "/pulp-driver/archive.tar.gz" CACHE FILEPATH "" FORCE)
endif()

# The shared source cache is the tree's own: the real helpers (registration and
# cache root) are loaded exactly as the top-level configure loads them, with
# every file they include (PULP_DRIVER_HELPER_INCLUDES), and the cache root is
# a directory the audit controls, so the selection the pin file makes is the
# production selection. A missing PulpFetchContent.cmake is recorded and stops
# the run.
# Script mode leaves these set and a configure does not; the audit also
# refuses a file that reads them (GPU_RUNTIME_AUDIT_AWARE).
if(DEFINED CMAKE_ARGC)
    math(EXPR _pulp_driver_last_arg "${CMAKE_ARGC} - 1")
    foreach(_pulp_driver_arg RANGE 0 ${_pulp_driver_last_arg})
        unset(CMAKE_ARGV${_pulp_driver_arg})
    endforeach()
endif()
unset(CMAKE_ARGC)
unset(CMAKE_SCRIPT_MODE_FILE)
set(_pulp_driver_helper_inputs "${_pulp_driver_helper_includes}")
set(_pulp_driver_helper_includes "")
foreach(_pulp_driver_helper IN LISTS _pulp_driver_helper_inputs)
    get_filename_component(_pulp_driver_helper "${_pulp_driver_helper}" REALPATH)
    list(APPEND _pulp_driver_helper_includes "${_pulp_driver_helper}")
endforeach()
set(PULP_USE_SHARED_FETCHCONTENT_SOURCES ON)
unset(ENV{PULP_FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME})
if(DEFINED _pulp_driver_cache_root)
    set(ENV{PULP_SHARED_FETCHCONTENT_SOURCE_DIR} "${_pulp_driver_cache_root}")
endif()
if(NOT EXISTS "${_pulp_driver_cmake_dir}/PulpFetchContent.cmake")
    set(_pulp_driver_argc 1)
    set(ARGV0 "${_pulp_driver_cmake_dir}/PulpFetchContent.cmake")
    _pulp_driver_capture(helper_missing)
    _message(FATAL_ERROR "gpu_runtime_driver: ${ARGV0} is missing")
endif()
set(_pulp_driver_loading_helpers TRUE)
_include("${_pulp_driver_cmake_dir}/PulpFetchContent.cmake")
set(_pulp_driver_loading_helpers FALSE)

# Keep the module's device gate enabled while exercising the lock reader's
# target selection. Clear host inputs so even script-mode probes are repeatable.
foreach(_pulp_driver_target_var CMAKE_SYSTEM_NAME CMAKE_SYSTEM_PROCESSOR CMAKE_OSX_ARCHITECTURES
                                CMAKE_OSX_SYSROOT MSVC_CXX_ARCHITECTURE_ID CMAKE_ANDROID_ARCH_ABI)
    unset(${_pulp_driver_target_var})
    unset(${_pulp_driver_target_var} CACHE)
endforeach()
if(_pulp_driver_platform STREQUAL "wasm32")
    set(CMAKE_SYSTEM_NAME Emscripten)
    set(CMAKE_SYSTEM_PROCESSOR wasm32)
elseif(_pulp_driver_platform MATCHES "^ios-(device|simulator)-(.+)$")
    set(CMAKE_SYSTEM_NAME iOS)
    set(CMAKE_OSX_ARCHITECTURES "${CMAKE_MATCH_2}")
    if(CMAKE_MATCH_1 STREQUAL "simulator")
        set(CMAKE_OSX_SYSROOT iphonesimulator)
    else()
        set(CMAKE_OSX_SYSROOT iphoneos)
    endif()
elseif(_pulp_driver_platform MATCHES "^([^-]+)-(.+)$")
    set(CMAKE_SYSTEM_NAME "${CMAKE_MATCH_1}")
    set(CMAKE_SYSTEM_PROCESSOR "${CMAKE_MATCH_2}")
    if(CMAKE_SYSTEM_NAME STREQUAL "android")
        set(CMAKE_ANDROID_ARCH_ABI "${CMAKE_SYSTEM_PROCESSOR}")
    elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "x64")
        set(CMAKE_SYSTEM_PROCESSOR x86_64)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "linux" AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
        set(CMAKE_SYSTEM_PROCESSOR aarch64)
    endif()
endif()

_include("${_pulp_driver_module}")
file(APPEND "${_pulp_driver_record}" "end\n")
