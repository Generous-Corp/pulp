# pulp-vellum-android: what the Android app library needs from an installed
# Vellum SDK. Only pulp-jni links it; core never does.

# pulp_resolve_vellum() set Vellum_DIR. The NDK toolchain would otherwise look
# for packages in its own sysroot only. pulp-jni is made in the root directory,
# which sees the imported targets only if they are global.
find_package(Vellum CONFIG REQUIRED GLOBAL NO_CMAKE_FIND_ROOT_PATH)

add_library(pulp-vellum-android INTERFACE)
target_link_libraries(pulp-vellum-android INTERFACE
    Vellum::MirrorView_script Vellum::MirrorView_core Vellum::MirrorRender_2d
    Vellum::MirrorCanvas Vellum::MirrorFoundation)
