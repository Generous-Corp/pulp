add_library(pulp-device
    src/package.cpp
)
add_library(pulp::device ALIAS pulp-device)

target_compile_features(pulp-device PUBLIC cxx_std_20)
target_include_directories(pulp-device
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${PROJECT_SOURCE_DIR}/external/choc
)
target_link_libraries(pulp-device PUBLIC pulp::runtime)
