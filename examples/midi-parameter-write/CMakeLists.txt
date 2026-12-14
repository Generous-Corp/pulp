cmake_minimum_required(VERSION 3.24)
project(PulpMidiParameterWrite LANGUAGES CXX)

find_package(Pulp CONFIG REQUIRED COMPONENTS midi)

add_executable(pulp-midi-parameter-write main.cpp)
target_compile_features(pulp-midi-parameter-write PRIVATE cxx_std_20)
target_link_libraries(pulp-midi-parameter-write PRIVATE Pulp::midi)

enable_testing()
add_test(NAME midi-parameter-write COMMAND pulp-midi-parameter-write)
set_tests_properties(midi-parameter-write PROPERTIES
    LABELS "examples;installed-sdk;midi")
