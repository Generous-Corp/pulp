if(TARGET pulp-bench)
    pulp_add_test_suite(pulp-test-bench-statistics
        SOURCES test_bench_statistics.cpp LIBRARIES pulp::bench)
    pulp_add_test_suite(pulp-test-bench-coordinator
        SOURCES test_bench_coordinator.cpp LIBRARIES pulp::bench)
    pulp_add_test_suite(pulp-test-bench-report
        SOURCES test_bench_report.cpp LIBRARIES pulp::bench)
    target_include_directories(pulp-test-bench-report PRIVATE ${CMAKE_SOURCE_DIR} ${choc_SOURCE_DIR})
    pulp_add_test_suite(pulp-test-bench-cli
        SOURCES test_bench_cli.cpp ${CMAKE_SOURCE_DIR}/tools/cli/cmd_bench_parse.cpp
            ${CMAKE_SOURCE_DIR}/tools/cli/cmd_bench_hash.cpp
        LIBRARIES pulp::bench pulp::platform pulp::runtime)
    target_include_directories(pulp-test-bench-cli PRIVATE ${CMAKE_SOURCE_DIR})
    # Target is declared later; generator expressions resolve after configure.
    if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
        target_compile_definitions(pulp-test-bench-cli PRIVATE
            PULP_BENCH_CLI="$<TARGET_FILE:pulp-cli>")
    endif()
    if(Python3_Interpreter_FOUND)
        add_test(NAME bench-schema-contract
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_bench_schema.py)
        if(NOT ANDROID AND NOT IOS AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
            add_test(NAME bench-report-schema-shellout
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_bench_schema.py
                    --cli $<TARGET_FILE:pulp-cli>)
            # The test runs the built CLI, so the focused pre-push build must make it.
            set_tests_properties(bench-report-schema-shellout PROPERTIES
                PULP_SELECT_WITH_TARGETS "pulp-cli"
                REQUIRED_FILES "$<TARGET_FILE:pulp-cli>")
        endif()
    endif()
endif()
