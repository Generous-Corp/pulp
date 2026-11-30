cmake_minimum_required(VERSION 3.24)
project(PulpSysexDumpInspector LANGUAGES CXX)

find_package(Pulp CONFIG REQUIRED COMPONENTS midi)

add_executable(pulp-sysex-inspect main.cpp)
target_compile_features(pulp-sysex-inspect PRIVATE cxx_std_20)
target_link_libraries(pulp-sysex-inspect PRIVATE Pulp::midi)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 3.7 REQUIRED COMPONENTS Interpreter)
    set(capture_fixtures)
    if(CMAKE_SYSTEM_NAME MATCHES "^(Darwin|Linux)$")
        foreach(framing IN ITEMS payload framed)
            add_executable(pulp-sysex-capture-${framing}-fixture main.cpp test_capture_input.cpp)
            target_compile_features(pulp-sysex-capture-${framing}-fixture PRIVATE cxx_std_20)
            target_link_libraries(pulp-sysex-capture-${framing}-fixture PRIVATE Pulp::midi)
            if(framing STREQUAL "framed")
                target_compile_definitions(pulp-sysex-capture-${framing}-fixture
                    PRIVATE PULP_SYSEX_FIXTURE_FRAMED)
                if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
                    target_compile_definitions(pulp-sysex-capture-${framing}-fixture
                        PRIVATE PULP_SYSEX_TEST_FRAMED_INPUT)
                endif()
            elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                target_compile_definitions(pulp-sysex-capture-${framing}-fixture
                    PRIVATE PULP_SYSEX_TEST_PAYLOAD_INPUT)
            endif()
            list(APPEND capture_fixtures "$<TARGET_FILE:pulp-sysex-capture-${framing}-fixture>")
        endforeach()
    endif()
    add_test(NAME sysex-dump-inspector
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_inspector.py"
            "$<TARGET_FILE:pulp-sysex-inspect>" ${capture_fixtures})
    set_tests_properties(sysex-dump-inspector PROPERTIES LABELS "examples;installed-sdk;midi")
endif()
