# Scores a rendered panel against the design it was meant to realize. Kept a
# tool rather than a test: it is pointed at whichever pair is being compared.
add_executable(pulp-design-ab pulp_design_ab.cpp)
include(${CMAKE_SOURCE_DIR}/tools/cli/cmake/PulpCliVellumPin.cmake)
pulp_cli_vellum_pin(pulp-design-ab _pulp_design_ab_vellum_version)

if(PULP_BUILD_TESTS)
    add_test(NAME pulp.design-ab-forward
        COMMAND sh ${CMAKE_SOURCE_DIR}/test/design_ab_forward_test.sh
                $<TARGET_FILE:pulp-design-ab>)
endif()
