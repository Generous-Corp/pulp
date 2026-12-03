# Stage the CLI with its own install script into an empty prefix and launch the
# installed pulp-cpp. In a Vellum-UI tree pulp-cpp loads Vellum's provider
# library, so the launch proves the CLI install staged it where pulp-cpp's
# install rpath looks.
#   -DINSTALL_SCRIPT  tools/cli/cmake_install.cmake of a built tree
#   -DPREFIX          an install prefix, emptied first
foreach(_input INSTALL_SCRIPT PREFIX)
    if(NOT ${_input})
        message(FATAL_ERROR "${_input} is required")
    endif()
endforeach()
file(REMOVE_RECURSE "${PREFIX}")
execute_process(COMMAND "${CMAKE_COMMAND}" "-DCMAKE_INSTALL_PREFIX=${PREFIX}"
        -DCMAKE_INSTALL_CONFIG_NAME=Release -P "${INSTALL_SCRIPT}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the CLI-only install failed:\n${_out}${_err}")
endif()
set(_cli "${PREFIX}/bin/pulp-cpp")
if(NOT EXISTS "${_cli}")
    message(FATAL_ERROR "the CLI-only install staged no bin/pulp-cpp")
endif()
execute_process(COMMAND otool -L "${_cli}" OUTPUT_VARIABLE _libs)
if(NOT _libs MATCHES "libvellum-skia-dawn-provider-")
    message(FATAL_ERROR "control: the staged pulp-cpp does not load Vellum's provider library, so this launch proves nothing:\n${_libs}")
endif()
execute_process(COMMAND "${_cli}" help
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the CLI-only pulp-cpp did not launch (${_rc}):\n${_out}${_err}")
endif()
message(STATUS "cli-only-install: pulp-cpp launches from a CLI-only prefix and loads the staged provider")
