if(UNIX AND NOT CMAKE_CROSSCOMPILING AND Python3_Interpreter_FOUND AND PULP_ENABLE_GPU)
    pulp_test_retired_in_vellum_mode(cmake-graph-edge-probe-sdk-consumer _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME cmake-graph-edge-probe-sdk-consumer
            COMMAND ${CMAKE_COMMAND}
                "-DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}"
                "-DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}"
                "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
                "-DPULP_PARENT_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
                "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS} ${_sdk_consumer_instrumentation_compile_flags}"
                "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS} ${_sdk_consumer_instrumentation_link_flags}"
                "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
                "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
                "-DPULP_PYTHON=${Python3_EXECUTABLE}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_graph_edge_probe_sdk_consumer.cmake")
        set_tests_properties(cmake-graph-edge-probe-sdk-consumer PROPERTIES
            LABELS "cmake;sdk;host;needs-build" TIMEOUT 600)
    endif()
endif()
include("${CMAKE_CURRENT_LIST_DIR}/graph_control_event_probe_tests.cmake")
