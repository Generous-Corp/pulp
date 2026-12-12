# pulp-probe-guard: the shared launch guard every host probe calls first in
# main() (see pulp_probe_guard.h). Header-only, so linking the target only adds
# the include path.
add_library(pulp-probe-guard INTERFACE)
target_include_directories(pulp-probe-guard INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
