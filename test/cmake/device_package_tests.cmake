if(NOT TARGET pulp-device)
    return()
endif()

pulp_add_test_suite(pulp-test-device-package
    SOURCES test_device_package.cpp
    LIBRARIES pulp::device)

if(NOT CMAKE_CROSSCOMPILING)
    add_test(NAME cmake-device-package-sdk-consumer
        COMMAND ${CMAKE_COMMAND}
            "-DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}"
            "-DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}"
            "-DPULP_INSTALL_LIBDIR=${CMAKE_INSTALL_LIBDIR}"
            "-DPULP_PARENT_BUILD_TYPE=$<CONFIG>"
            "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
            "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS} ${_sdk_consumer_instrumentation_compile_flags}"
            "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS} ${_sdk_consumer_instrumentation_link_flags}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_device_package_sdk_consumer.cmake)
    set_tests_properties(cmake-device-package-sdk-consumer PROPERTIES
        LABELS "cmake;sdk;device;slow" TIMEOUT 180)
endif()
