add_executable(pulp-design-ab pulp_design_ab.cpp)
include(${CMAKE_SOURCE_DIR}/tools/cli/cmake/PulpCliVellumPin.cmake)
pulp_cli_vellum_pin(pulp-design-ab _pulp_design_ab_vellum_version)
