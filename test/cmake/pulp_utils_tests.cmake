# Compatibility smoke for the PulpUtils shim and every helper it includes.
pulp_test_retired_in_vellum_mode(cmake-pulp-utils-compat _pulp_retired)
if(NOT _pulp_retired)
    add_test(NAME cmake-pulp-utils-compat
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            "-DPULP_PARENT_BUILD_TYPE=$<CONFIG>"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_utils_compat.cmake)
    set_tests_properties(cmake-pulp-utils-compat PROPERTIES
        LABELS "cmake;sdk;compat"
        TIMEOUT 180)
endif()

add_test(NAME cmake-executable-export-hygiene
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_executable_export_hygiene.cmake)
set_tests_properties(cmake-executable-export-hygiene PROPERTIES
    LABELS "cmake;sdk;exports"
    TIMEOUT 60)

add_test(NAME cmake-shared-test-seams-contract
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_shared_test_seams.cmake)
set_tests_properties(cmake-shared-test-seams-contract PROPERTIES
    LABELS "cmake;sdk;test-seams"
    TIMEOUT 60)
