if(Python3_Interpreter_FOUND)
    add_test(NAME lock-free-reclaim-orderings
        COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/test/test_lock_free_reclaim_orderings.py"
        "${CMAKE_SOURCE_DIR}")
    set_tests_properties(lock-free-reclaim-orderings PROPERTIES LABELS "memory-model" TIMEOUT 30)
endif()
