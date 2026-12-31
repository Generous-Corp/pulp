# Optional integration packages: glue between Pulp and a UI technology that
# Pulp core does not depend on. Each package has its own PULP_ENABLE_* option
# and builds only when asked for (or, for a package that needs nothing but
# system frameworks, by default on the platforms it supports). Nothing in core
# links a package.

if((APPLE AND NOT IOS AND NOT PULP_IOS) OR WIN32 OR
   (UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN))
    set(_pulp_native_default ON)
else()
    set(_pulp_native_default OFF)
endif()
option(PULP_ENABLE_PULP_NATIVE
    "Build integrations/pulp-native, the native surface for editors that bring their own renderer"
    ${_pulp_native_default})
unset(_pulp_native_default)
option(PULP_NATIVE_REQUIRE_X11
    "Fail configure when pulp-native cannot build its X11 GLX backend (release SDK builds)" OFF)

if(PULP_ENABLE_PULP_NATIVE)
    if(NOT ((APPLE AND NOT IOS AND NOT PULP_IOS) OR WIN32 OR
            (UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN)))
        message(FATAL_ERROR
            "PULP_ENABLE_PULP_NATIVE=ON: pulp-native supports macOS, Windows and Linux")
    endif()
    add_subdirectory(pulp-native)
endif()

# RmlUi on the native surface, over Vellum's installed VellumRmlUi::Native.
# Off by default: nothing fetches or finds RmlUi unless this is ON. Point
# CMAKE_PREFIX_PATH at an installed VellumRmlUi package that carries the Native
# component.
option(PULP_ENABLE_RMLUI_ADAPTER
    "Build integrations/rmlui-native (RmlUi on pulp-native, needs an installed VellumRmlUi Native)" OFF)
if(PULP_ENABLE_RMLUI_ADAPTER)
    if(NOT PULP_ENABLE_PULP_NATIVE)
        message(FATAL_ERROR "PULP_ENABLE_RMLUI_ADAPTER=ON needs PULP_ENABLE_PULP_NATIVE=ON")
    endif()
    add_subdirectory(rmlui-native)
endif()

# The parameter bridge between Pulp's editor-host contract and Vellum's value
# interfaces, over an installed Vellum SDK (Vellum::Value). Off by default:
# nothing finds or fetches Vellum unless this is ON. Point CMAKE_PREFIX_PATH
# at an installed Vellum SDK.
option(PULP_ENABLE_PULP_VELLUM
    "Build integrations/pulp-vellum (ParamPort/VisualPort as Vellum ParamModel/ValueFeed, needs an installed Vellum SDK)" OFF)
if(PULP_ENABLE_PULP_VELLUM)
    add_subdirectory(pulp-vellum)
    set_property(GLOBAL APPEND PROPERTY PULP_INTEGRATION_TEST_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/pulp-vellum/tests")
endif()

option(PULP_ENABLE_PULP_VELLUM_AUDIO
    "Build integrations/pulp-vellum-audio (TripleBuffer audio meters/scopes for Vellum)" OFF)
if(PULP_ENABLE_PULP_VELLUM_AUDIO)
    add_subdirectory(pulp-vellum-audio)
    set_property(GLOBAL APPEND PROPERTY PULP_INTEGRATION_TEST_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/pulp-vellum-audio/tests")
endif()

# The in-tree Vellum UI mode builds it unless the configure says otherwise: the
# inspector's component tree walker (ViewInspector) lives here.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    set(_pulp_vellum_components_default ON)
else()
    set(_pulp_vellum_components_default OFF)
endif()
option(PULP_ENABLE_PULP_VELLUM_COMPONENTS
    "Build integrations/pulp-vellum-components (retained Pulp view components on Vellum views)"
    ${_pulp_vellum_components_default})
unset(_pulp_vellum_components_default)
if(PULP_ENABLE_PULP_VELLUM_COMPONENTS)
    add_subdirectory(pulp-vellum-components)
    set_property(GLOBAL APPEND PROPERTY PULP_INTEGRATION_TEST_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/pulp-vellum-components/tests")
endif()

option(PULP_ENABLE_PULP_VELLUM_SCENE
    "Build integrations/pulp-vellum-scene (Vellum's Draco decoder behind the glTF loader hook; needs PULP_ENABLE_SCENE3D)" OFF)
if(PULP_ENABLE_PULP_VELLUM_SCENE)
    add_subdirectory(pulp-vellum-scene)
    set_property(GLOBAL APPEND PROPERTY PULP_INTEGRATION_TEST_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/pulp-vellum-scene/tests")
endif()

# The native scene3d renderer on gpu-runtime, Vellum's GPU device layer. Off by
# default; it needs PULP_ENABLE_SCENE3D and a macOS build with gpu-runtime.
option(PULP_ENABLE_PULP_VELLUM_RENDERER3D
    "Build integrations/pulp-vellum-renderer3d (the scene3d renderer on gpu-runtime's device; needs PULP_ENABLE_SCENE3D)" OFF)
if(PULP_ENABLE_PULP_VELLUM_RENDERER3D)
    add_subdirectory(pulp-vellum-renderer3d)
    set_property(GLOBAL APPEND PROPERTY PULP_INTEGRATION_TEST_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/pulp-vellum-renderer3d/tests")
endif()

option(PULP_ENABLE_PULP_VELLUM_GRAPH
    "Build integrations/pulp-vellum-graph (the SignalGraph node editor as a Vellum view; links pulp::host)" OFF)
if(PULP_ENABLE_PULP_VELLUM_GRAPH)
    add_subdirectory(pulp-vellum-graph)
    set_property(GLOBAL APPEND PROPERTY PULP_INTEGRATION_TEST_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/pulp-vellum-graph/tests")
endif()

# The Vellum SDK for the Android app library, pulp-jni. The option is in
# tools/cmake/PulpAndroidOptions.cmake.
if(PULP_ANDROID_VELLUM_UI)
    add_subdirectory(pulp-vellum-android)
endif()
