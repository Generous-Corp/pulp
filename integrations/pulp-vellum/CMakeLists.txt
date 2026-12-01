# pulp-vellum: the parameter bridge between Pulp's editor-host contract and
# Vellum's value interfaces (ParamModel, ValueFeed). It depends on Pulp's
# format-core and on an installed Vellum SDK found through CMAKE_PREFIX_PATH
# (or Vellum_DIR); it brings no UI and fetches nothing. Core never links it.

# GLOBAL: the imported Vellum targets must resolve outside this directory too,
# where the plug-in link-floor checks walk pulp-vellum's link closure.
find_package(Vellum CONFIG REQUIRED GLOBAL)
# Recorded for the installed PulpConfig, which requires this exact version, and,
# for an SDK installed from a tree whose UI comes from Vellum, the package it
# stages beside the Pulp archives (PulpInstallRules.cmake).
set_property(GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION "${Vellum_VERSION}")
set_property(GLOBAL PROPERTY PULP_VELLUM_SDK_DIR "${Vellum_DIR}")

add_library(pulp-vellum STATIC
    src/mapping.cpp
    src/param_port_model.cpp
    src/visual_port_feed.cpp)
add_library(pulp::vellum ALIAS pulp-vellum)
target_include_directories(pulp-vellum PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_features(pulp-vellum PUBLIC cxx_std_20)
target_link_libraries(pulp-vellum PUBLIC pulp::format-core Vellum::Value)
# An SDK whose UI comes from Vellum records the Vellum its editors need on the
# exported bridge, so a consumer that cannot find that Vellum is told which one
# (PulpVellumEditorPackage.cmake). Only that SDK exports it.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    set_target_properties(pulp-vellum PROPERTIES
        PULP_VELLUM_SDK_VERSION "${Vellum_VERSION}"
        EXPORT_PROPERTIES PULP_VELLUM_SDK_VERSION)
endif()
include("${PULP_ROOT_DIR}/integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake")

# Vellum owns PluginViewHost::create(), its factory registry, and the GPU
# editor host. Pulp must not provide a competing static definition: the linker
# could silently select the raster implementation. Fail closed for old SDKs.
if(NOT TARGET Vellum::MirrorView_core)
    message(FATAL_ERROR
        "pulp-vellum requires a Vellum SDK exporting Vellum::MirrorView_core "
        "and vellum::view::PluginViewHost::create(); the SDK is too old")
endif()
# The About view, the Updates settings group and the Swift motion bridge are
# built on Vellum's view layer.
target_sources(pulp-vellum PRIVATE src/about_notices.cpp src/app_updates_settings_view.cpp
    src/swift_motion_bridge.cpp src/view_editor.cpp src/settings_view.cpp
    src/view_automation.cpp)
set_property(TARGET pulp-vellum PROPERTY PULP_VELLUM_HAS_SWIFT_MOTION TRUE)
target_include_directories(pulp-vellum PRIVATE ${PULP_ROOT_DIR}/apple/Sources/PulpSwift)
target_link_libraries(pulp-vellum PUBLIC Vellum::MirrorView_core)

option(PULP_ENABLE_PULP_VELLUM_SCRIPTED
    "Build Pulp's optional scripted Vellum editor bridge" ON)

if(PULP_ENABLE_PULP_VELLUM_SCRIPTED AND TARGET Vellum::MirrorView_script)
    add_library(pulp-vellum-scripted STATIC src/scripted_editor.cpp)
    add_library(pulp::vellum-scripted ALIAS pulp-vellum-scripted)
    target_link_libraries(pulp-vellum-scripted PUBLIC pulp::vellum
        PRIVATE Vellum::MirrorView_script)
endif()

# GPU adapter probe over the installed Vellum GPU runtime. The verdict rules
# are Pulp's own and compile here directly, so this directory does not depend
# on tools/cli being configured. Needs the SDK's GPU and Dawn header targets.
if(TARGET Vellum::Gpu AND TARGET Vellum::DawnHeaders)
    add_executable(pulp-vellum-gpu-adapter-probe
        src/gpu_adapter_probe_main.cpp
        ${PULP_ROOT_DIR}/tools/cli/gpu_probe/src/adapter_probe.cpp)
    target_compile_features(pulp-vellum-gpu-adapter-probe PRIVATE cxx_std_20)
    target_include_directories(pulp-vellum-gpu-adapter-probe PRIVATE
        ${PULP_ROOT_DIR}/tools/cli/gpu_probe/include)
    target_link_libraries(pulp-vellum-gpu-adapter-probe PRIVATE
        Vellum::Gpu Vellum::DawnHeaders)
endif()
