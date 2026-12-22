# Offline orchestration and analysis; never linked into the audio callback.
add_library(pulp-bench STATIC
    src/statistics.cpp
    src/model.cpp
    src/json.cpp
    src/controls.cpp
    src/coordinator.cpp
    src/report.cpp)
add_library(pulp::bench ALIAS pulp-bench)
target_compile_features(pulp-bench PUBLIC cxx_std_20)
target_include_directories(pulp-bench PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_include_directories(pulp-bench PRIVATE ${choc_SOURCE_DIR})
install(DIRECTORY schemas/ DESTINATION share/pulp/bench FILES_MATCHING PATTERN "*.json")
install(FILES default_gate.json DESTINATION share/pulp/bench)

# Optional unavailable implementation for tools that do not host plugins.
add_library(pulp-bench-worker-stub STATIC src/worker_stub.cpp)
target_link_libraries(pulp-bench-worker-stub PUBLIC pulp::bench)
target_include_directories(pulp-bench-worker-stub PRIVATE ${choc_SOURCE_DIR})

# Shared worker object is also compilable in CPU-only development builds.
# Plugin hosting is intentionally absent from iOS, so omit this desktop-only
# worker there while retaining the host-free bench library and stub.
if(TARGET pulp::host)
    add_library(pulp-bench-cpu-worker STATIC ../cli/bench_worker.cpp)
    target_link_libraries(pulp-bench-cpu-worker PUBLIC pulp::bench pulp::host pulp::events)
    target_include_directories(pulp-bench-cpu-worker PRIVATE ${choc_SOURCE_DIR})
    if(APPLE AND NOT PULP_IOS)
        target_sources(pulp-bench-cpu-worker PRIVATE src/macos_gate.mm)
        target_compile_definitions(pulp-bench-cpu-worker PRIVATE PULP_BENCH_MACOS_GATE=1)
        target_link_libraries(pulp-bench-cpu-worker PRIVATE
            "-framework CoreGraphics" "-framework Foundation" "-framework IOKit")
    endif()
endif()
