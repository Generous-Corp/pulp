# The installed SDK must contain the Skia tree when its path is written with
# backslashes, as on Windows. Runs on any host: the project below says it is
# Windows, and the path mixes both separators.
cmake_minimum_required(VERSION 3.24)

get_filename_component(_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(_work "${CMAKE_CURRENT_BINARY_DIR}/install-skia-tree-native-path")
file(REMOVE_RECURSE "${_work}")
file(WRITE "${_work}/Users/skia/build/lib.a" "library")
file(WRITE "${_work}/Users/skia/.skia-source-archive.zip" "archive")
file(WRITE "${_work}/src/CMakeLists.txt" "
cmake_minimum_required(VERSION 3.24)
project(InstallSkia LANGUAGES NONE)
set(CMAKE_HOST_WIN32 TRUE)
include(\"${_root}/tools/cmake/PulpSkiaCache.cmake\")
pulp_install_skia_tree([[${_work}\\Users\\skia]])
")

execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_work}/src" -B "${_work}/build"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --install "${_work}/build" --prefix "${_work}/sdk"
    COMMAND_ERROR_IS_FATAL ANY)
if(NOT EXISTS "${_work}/sdk/external/skia-build/build/lib.a")
    message(FATAL_ERROR "the Skia library was not installed")
endif()
if(EXISTS "${_work}/sdk/external/skia-build/.skia-source-archive.zip")
    message(FATAL_ERROR "the downloaded archive was installed too")
endif()
file(REMOVE_RECURSE "${_work}")
