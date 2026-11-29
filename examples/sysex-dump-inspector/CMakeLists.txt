cmake_minimum_required(VERSION 3.24)
project(PulpSysexDumpInspector LANGUAGES CXX)

find_package(Pulp CONFIG REQUIRED COMPONENTS midi)

add_executable(pulp-sysex-inspect main.cpp)
target_compile_features(pulp-sysex-inspect PRIVATE cxx_std_20)
target_link_libraries(pulp-sysex-inspect PRIVATE Pulp::midi)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 3.7 REQUIRED COMPONENTS Interpreter)
    add_test(NAME sysex-dump-inspector
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_inspector.py"
            "$<TARGET_FILE:pulp-sysex-inspect>")
    set_tests_properties(sysex-dump-inspector PROPERTIES LABELS "examples;installed-sdk;midi")
endif()
