cmake_minimum_required(VERSION 3.24)
project(vellum_release_consumer LANGUAGES CXX)

find_package(Pulp CONFIG REQUIRED PATHS "${PULP_SMOKE_PREFIX}" NO_DEFAULT_PATH)
file(GLOB sdk LIST_DIRECTORIES true "${PULP_SMOKE_PREFIX}/share/pulp/vellum-sdk/*/sdk")
find_package(Vellum CONFIG REQUIRED PATHS ${sdk} NO_DEFAULT_PATH)
file(REAL_PATH "${Vellum_DIR}" vellum_config)
list(LENGTH sdk sdk_count)
cmake_path(IS_PREFIX sdk "${vellum_config}" NORMALIZE inside_sdk)
if(NOT sdk_count EQUAL 1 OR NOT inside_sdk OR NOT PULP_SDK_UI_FROM_VELLUM)
    message(FATAL_ERROR "The consumer must use the bundled Vellum UI")
endif()

add_executable(vellum-consumer main.cpp)
target_link_libraries(vellum-consumer PRIVATE Pulp::view Pulp::vellum-scripted)
if(WIN32)
    # No rpath: the program runs from a folder that holds a copy of each DLL. The
    # generator expression keeps Visual Studio from adding a Release folder.
    set_target_properties(vellum-consumer PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}/bin>")
    vellum_copy_windows_runtime(vellum-consumer)
    return()
endif()

file(RELATIVE_PATH vellum_lib "${PULP_SMOKE_PREFIX}/.." "${sdk}/lib")
file(RELATIVE_PATH mirror_lib "${PULP_SMOKE_PREFIX}/.." "${sdk}/mirror/lib")
file(RELATIVE_PATH pulp_lib "${PULP_SMOKE_PREFIX}/.." "${PULP_SMOKE_PREFIX}/lib")
target_link_options(vellum-consumer PRIVATE LINKER:--no-as-needed)
set_target_properties(vellum-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PULP_SMOKE_PREFIX}/.."
    BUILD_WITH_INSTALL_RPATH TRUE
    INSTALL_RPATH "\$ORIGIN/${pulp_lib};\$ORIGIN/${vellum_lib};\$ORIGIN/${mirror_lib}")
