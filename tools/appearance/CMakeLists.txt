# pulp-appearance-audit — painted-appearance defect detectors over a scripted UI.
# Needs the script engine: the tree it measures is the one a script builds.
if(PULP_ENABLE_JS)
    add_executable(pulp-appearance-audit appearance_audit.cpp)
    target_link_libraries(pulp-appearance-audit PRIVATE pulp::view pulp::state)
    target_compile_features(pulp-appearance-audit PRIVATE cxx_std_20)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        target_compile_definitions(pulp-appearance-audit PRIVATE PULP_INSPECT_VELLUM_SPELLING=1)
    endif()
endif()
