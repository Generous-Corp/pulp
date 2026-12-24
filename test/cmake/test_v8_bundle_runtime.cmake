#[[
A macOS plug-in or app that links V8 carries libv8.dylib, or its build fails.

The fixture builds a stub libv8.dylib with the real library's install name,
selects it through the real PulpViewJsEngines.cmake and FindV8.cmake, and links
an app, a plug-in bundle and a flat module to it. It then checks that each one
receives the library, that a build whose staging has lost the library fails and
names it, how a library outside the bundle is reported, and that a library the
project copies in itself, after the check was requested, is accepted.

Run with: cmake -DPULP_SOURCE_DIR=<src> -DPULP_BUILD_DIR=<build>
          -P test_v8_bundle_runtime.cmake
]]
cmake_minimum_required(VERSION 3.24)

foreach(_required PULP_SOURCE_DIR PULP_BUILD_DIR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "${_required} is required")
    endif()
endforeach()

set(_root "${PULP_BUILD_DIR}/cmake-v8-bundle-runtime")
file(REMOVE_RECURSE "${_root}")
file(MAKE_DIRECTORY "${_root}/src" "${_root}/v8/include" "${_root}/v8/lib"
    "${_root}/outside")
file(WRITE "${_root}/v8/include/v8.h" "int v8_stub();\n")
file(WRITE "${_root}/src/v8.cpp" "int v8_stub() { return 7; }\n")
file(WRITE "${_root}/src/outside.cpp" "int outside() { return 9; }\n")
file(WRITE "${_root}/src/engine.cpp"
    "#include <v8.h>\nint engine() { return v8_stub(); }\n")
file(WRITE "${_root}/src/main.cpp"
    "int engine();\nint main() { return engine() == 7 ? 0 : 1; }\n")
file(WRITE "${_root}/src/module.cpp"
    "int engine();\nextern \"C\" int entry() { return engine(); }\n")
file(WRITE "${_root}/src/plain.cpp" "int main() { return 0; }\n")
file(WRITE "${_root}/src/outside_main.cpp"
    "int outside();\nint main() { return outside() == 9 ? 0 : 1; }\n")

foreach(_library "v8|v8/lib/libv8.dylib|@rpath/libv8.dylib"
        "outside|outside/liboutside.dylib|${_root}/outside/liboutside.dylib"
        "outside|outside/libown.dylib|@rpath/libown.dylib")
    string(REPLACE "|" ";" _parts "${_library}")
    list(GET _parts 0 _source)
    list(GET _parts 1 _output)
    list(GET _parts 2 _install_name)
    execute_process(
        COMMAND xcrun clang++ -dynamiclib "${_root}/src/${_source}.cpp"
            -install_name "${_install_name}" -o "${_root}/${_output}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "could not build the stub ${_output}:\n${_out}")
    endif()
endforeach()

file(WRITE "${_root}/src/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.24)
project(v8_bundle_runtime LANGUAGES CXX)
option(LOSE_REGISTRATION "Forget the registered runtimes before staging" OFF)
include("${PULP_ROOT_DIR}/tools/cmake/PulpRuntimeStaging.cmake")
include("${PULP_ROOT_DIR}/tools/cmake/PulpBundleRelocatable.cmake")

add_library(pulp-view-script STATIC engine.cpp)
include("${PULP_ROOT_DIR}/core/view/cmake/PulpViewJsEngines.cmake")
if(LOSE_REGISTRATION)
    set_property(GLOBAL PROPERTY PULP_MACHO_LINKED_RUNTIME_DEPENDENCY_TARGETS "")
endif()

add_executable(App MACOSX_BUNDLE main.cpp)
target_link_libraries(App PRIVATE pulp-view-script)
add_library(Plugin MODULE module.cpp)
set_target_properties(Plugin PROPERTIES BUNDLE TRUE BUNDLE_EXTENSION component)
target_link_libraries(Plugin PRIVATE pulp-view-script)
add_library(Flat MODULE module.cpp)
set_target_properties(Flat PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Flat.lv2")
target_link_libraries(Flat PRIVATE pulp-view-script)
add_executable(Plain MACOSX_BUNDLE plain.cpp)
add_executable(Outside MACOSX_BUNDLE outside_main.cpp)
target_link_libraries(Outside PRIVATE "${OUTSIDE_LIBRARY}")

foreach(_target App Plugin Flat Plain Outside)
    pulp_stage_runtime_dependencies(${_target})
endforeach()
_pulp_check_format_bundle(App)
_pulp_check_format_bundle(Plugin)
_pulp_check_format_bundle(Flat BINARY_ONLY)
_pulp_check_format_bundle(Plain)
_pulp_check_format_bundle(Outside)

# A project's own library, copied by steps written after the check: beside the
# binary, and into Contents/Frameworks.
option(COPY_OWN_LIBRARY "Copy the project's own library into its bundles" ON)
foreach(_target Own OwnFramework)
    add_executable(${_target} MACOSX_BUNDLE outside_main.cpp)
    target_link_libraries(${_target} PRIVATE "${OWN_LIBRARY}")
    pulp_stage_runtime_dependencies(${_target})
    _pulp_check_format_bundle(${_target})
endforeach()
set_property(TARGET OwnFramework APPEND PROPERTY
    INSTALL_RPATH "@executable_path/../Frameworks")
if(COPY_OWN_LIBRARY)
    add_custom_command(TARGET Own POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy "${OWN_LIBRARY}" "$<TARGET_FILE_DIR:Own>")
    set(_frameworks "$<TARGET_FILE_DIR:OwnFramework>/../Frameworks")
    add_custom_command(TARGET OwnFramework POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_frameworks}"
        COMMAND "${CMAKE_COMMAND}" -E copy "${OWN_LIBRARY}" "${_frameworks}")
endif()
]=])

function(_configure name)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${_root}/src" -B "${_root}/${name}"
            -DCMAKE_BUILD_TYPE=Release
            "-DPULP_ROOT_DIR=${PULP_SOURCE_DIR}"
            -DPULP_JS_ENGINE=v8
            "-DV8_INCLUDE_DIR=${_root}/v8/include"
            "-DV8_LIB_DIR=${_root}/v8/lib"
            "-DOUTSIDE_LIBRARY=${_root}/outside/liboutside.dylib"
            "-DOWN_LIBRARY=${_root}/outside/libown.dylib"
            ${ARGN}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "${name}: configure failed\n${_out}")
    endif()
endfunction()

function(_build name target out_rc out_text)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" --build "${_root}/${name}" --config Release
            --target ${target}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_out}" PARENT_SCOPE)
endfunction()

# Selecting V8 is enough: every image that loads it has it alongside.
_configure(staged)
foreach(_case "App|App.app/Contents/MacOS" "Plugin|Plugin.component/Contents/MacOS"
        "Flat|Flat.lv2")
    string(REPLACE "|" ";" _parts "${_case}")
    list(GET _parts 0 _target)
    list(GET _parts 1 _dir)
    _build(staged ${_target} _rc _out)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "${_target}: build with V8 failed\n${_out}")
    endif()
    file(GLOB_RECURSE _staged "${_root}/staged/*/libv8.dylib")
    if(NOT "${_staged}" MATCHES "${_dir}/")
        message(FATAL_ERROR "${_target}: no libv8.dylib in ${_dir}; found: ${_staged}")
    endif()
endforeach()

# The app starts with the original library out of reach.
file(RENAME "${_root}/v8/lib/libv8.dylib" "${_root}/v8/lib/moved.dylib")
execute_process(COMMAND "${_root}/staged/App.app/Contents/MacOS/App"
    RESULT_VARIABLE _rc ERROR_VARIABLE _out)
file(RENAME "${_root}/v8/lib/moved.dylib" "${_root}/v8/lib/libv8.dylib")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "App does not start from its own libv8.dylib (${_rc})\n${_out}")
endif()

# An app that does not link the engine does not carry the library.
_build(staged Plain _rc _out)
if(NOT _rc EQUAL 0 OR EXISTS "${_root}/staged/Plain.app/Contents/MacOS/libv8.dylib")
    message(FATAL_ERROR "Plain: unexpected failure or libv8.dylib (${_rc})\n${_out}")
endif()

# A library at an absolute path is a warning, and an error for release builds.
_build(staged Outside _rc _out)
if(NOT _rc EQUAL 0 OR NOT _out MATCHES "liboutside.dylib is outside the bundle")
    message(FATAL_ERROR "Outside: expected a warning (${_rc})\n${_out}")
endif()
_configure(release -DPULP_STRICT_PORTABLE=ON)
_build(release Outside _rc _out)
if(_rc EQUAL 0 OR NOT _out MATCHES "liboutside.dylib not resolvable inside the bundle")
    message(FATAL_ERROR "Outside: PULP_STRICT_PORTABLE did not fail (${_rc})\n${_out}")
endif()

# A library the project copies in itself passes; without the copy it fails.
_configure(uncopied -DCOPY_OWN_LIBRARY=OFF)
foreach(_target Own OwnFramework)
    _build(staged ${_target} _rc _out)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "${_target}: rejected a library the project copies in\n${_out}")
    endif()
    _build(uncopied ${_target} _rc _out)
    if(_rc EQUAL 0 OR NOT _out MATCHES "libown.dylib is missing from the bundle")
        message(FATAL_ERROR "${_target}: did not report libown.dylib (${_rc})\n${_out}")
    endif()
endforeach()

# Without the staged library every kind of bundle fails and names it.
_configure(lost -DLOSE_REGISTRATION=ON)
foreach(_target App Plugin Flat)
    _build(lost ${_target} _rc _out)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "${_target}: built without libv8.dylib and did not fail\n${_out}")
    endif()
    if(NOT _out MATCHES "libv8.dylib is missing from the bundle")
        message(FATAL_ERROR "${_target}: failed without naming libv8.dylib\n${_out}")
    endif()
endforeach()

message(STATUS "v8_bundle_runtime_verified=true")
