# pulp-vellum-android: the Android app's screen on an installed Vellum SDK. Only
# pulp-jni links it; core never does.

# The SDK comes from CMAKE_PREFIX_PATH, or from the Vellum_DIR that
# pulp_resolve_vellum() sets for a release it staged. Without the last argument,
# the NDK toolchain would search only its own sysroot. pulp-jni is made in the root directory,
# which sees the imported targets only if they are global.
find_package(Vellum CONFIG REQUIRED GLOBAL NO_CMAKE_FIND_ROOT_PATH)

# INTERFACE, so that the screen's JNI functions are compiled into pulp-jni.
add_library(pulp-vellum-android INTERFACE)
target_sources(pulp-vellum-android INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/demo_synth_screen.cpp")
target_compile_definitions(pulp-vellum-android INTERFACE PULP_ANDROID_VELLUM_UI=1)
target_link_libraries(pulp-vellum-android INTERFACE
    Vellum::MirrorView_script Vellum::MirrorView_core Vellum::MirrorRender_2d
    Vellum::MirrorCanvas Vellum::MirrorFoundation)
