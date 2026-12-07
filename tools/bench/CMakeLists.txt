# Offline orchestration and analysis; never linked into the audio callback.
add_library(pulp-bench STATIC
    src/statistics.cpp
    src/model.cpp
    src/json.cpp
    src/controls.cpp
    src/coordinator.cpp
    src/report.cpp
    src/worker_stub.cpp)
add_library(pulp::bench ALIAS pulp-bench)
target_compile_features(pulp-bench PUBLIC cxx_std_20)
target_include_directories(pulp-bench PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_include_directories(pulp-bench PRIVATE ${choc_SOURCE_DIR})
install(DIRECTORY schemas/ DESTINATION share/pulp/bench FILES_MATCHING PATTERN "*.json")
install(FILES default_gate.json DESTINATION share/pulp/bench)
