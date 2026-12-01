cmake_minimum_required(VERSION 3.24)
project(PulpHardwareGraphVirtualPilot LANGUAGES CXX)

find_package(Pulp CONFIG REQUIRED COMPONENTS audio host midi)

add_executable(pulp-hardware-graph-virtual-pilot main.cpp)
target_compile_features(pulp-hardware-graph-virtual-pilot PRIVATE cxx_std_20)
target_link_libraries(pulp-hardware-graph-virtual-pilot PRIVATE Pulp::audio Pulp::host Pulp::midi)

enable_testing()
add_test(NAME hardware-graph-virtual-pilot-positive
         COMMAND pulp-hardware-graph-virtual-pilot)
add_test(NAME hardware-graph-virtual-pilot-wrong-route
         COMMAND pulp-hardware-graph-virtual-pilot --planted-wrong-route)
set_tests_properties(hardware-graph-virtual-pilot-positive PROPERTIES
    LABELS "examples;installed-sdk;graph;hardware-virtual")
set_tests_properties(hardware-graph-virtual-pilot-wrong-route PROPERTIES
    LABELS "examples;installed-sdk;graph;hardware-virtual;negative"
    PASS_REGULAR_EXPRESSION "HARDWARE PILOT planted defect detected: wrong-route")
