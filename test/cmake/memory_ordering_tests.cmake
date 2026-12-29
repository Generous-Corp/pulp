if(Python3_Interpreter_FOUND)
    add_test(NAME memory-ordering-model
        COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/test/test_memory_ordering_model.py"
        "${CMAKE_SOURCE_DIR}")
    set_tests_properties(memory-ordering-model PROPERTIES LABELS "memory-model" TIMEOUT 30)
endif()
