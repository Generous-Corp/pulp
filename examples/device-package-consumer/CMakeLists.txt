cmake_minimum_required(VERSION 3.24)
project(PulpDevicePackageConsumer LANGUAGES CXX)
find_package(Pulp CONFIG REQUIRED COMPONENTS device)
add_executable(pulp-device-package-consumer main.cpp)
target_link_libraries(pulp-device-package-consumer PRIVATE Pulp::device)
target_compile_features(pulp-device-package-consumer PRIVATE cxx_std_20)

include(CTest)
if(BUILD_TESTING)
    add_test(NAME device-package-consumer-valid
        COMMAND ${CMAKE_COMMAND}
            "-DCONSUMER=$<TARGET_FILE:pulp-device-package-consumer>"
            -DPACKAGE=package-valid.json
            -DEXPECTED_EXIT=0 "-DEXPECTED_STDOUT=org.pulp.fixture.panel1 2" -DEXPECTED_STDERR=
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_package.cmake)
    add_test(NAME device-package-consumer-unknown-field
        COMMAND ${CMAKE_COMMAND}
            "-DCONSUMER=$<TARGET_FILE:pulp-device-package-consumer>"
            -DPACKAGE=package-unknown-field.json
            -DEXPECTED_EXIT=1 -DEXPECTED_STDOUT= -DEXPECTED_STDERR=unknown-field
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_package.cmake)
    set_tests_properties(device-package-consumer-valid device-package-consumer-unknown-field
        PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../../fixtures/device")
endif()
