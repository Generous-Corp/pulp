if(Python3_Interpreter_FOUND)
    add_test(NAME vellum-mode-ledger-windows-audit
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_vellum_mode_ledger_audit.py")
    set_tests_properties(vellum-mode-ledger-windows-audit PROPERTIES
        LABELS "cmake;vellum"
        TIMEOUT 120)
    if(NOT PULP_VELLUM_LEDGER_AUDIT)
        add_test(NAME vellum-mode-ledger-linux-audit
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_vellum_mode_ledger_audit.py")
        set_tests_properties(vellum-mode-ledger-linux-audit PROPERTIES
            LABELS "cmake;vellum"
            TIMEOUT 120)
    endif()
endif()
