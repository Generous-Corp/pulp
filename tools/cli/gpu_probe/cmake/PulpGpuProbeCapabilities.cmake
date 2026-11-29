# pulp_gpu_probe_capabilities(<native> <gpu> <renderer3d> <threejs>)
#
# Sets each output to 1 or 0 from the current configuration. <native> is
# whether the native recipe implementation is built; the three callable flags
# the probe model publishes are derived from it, so a build that leaves the
# native recipes out never advertises a recipe it cannot run. The recipe IDs
# themselves do not change.
#
# The native recipes render through Pulp's 2D renderer and view widgets and
# link Pulp's own device layer. The in-tree Vellum UI mode serves the renderer
# from Vellum's provider library, which carries its own device layer, so the
# mode leaves the native recipes out.
function(pulp_gpu_probe_capabilities out_native out_gpu out_renderer3d out_threejs)
    set(_native 0)
    if(PULP_ENABLE_GPU AND NOT PULP_UI_FROM_VELLUM_IN_TREE)
        set(_native 1)
    endif()
    set(_renderer3d 0)
    if(_native AND PULP_ENABLE_SCENE3D)
        set(_renderer3d 1)
    endif()
    set(_threejs 0)
    if(_native AND PULP_ENABLE_JS AND PULP_HAS_THREEJS AND PULP_JS_ENGINE STREQUAL "v8")
        set(_threejs 1)
    endif()
    set(${out_native} ${_native} PARENT_SCOPE)
    set(${out_gpu} ${_native} PARENT_SCOPE)
    set(${out_renderer3d} ${_renderer3d} PARENT_SCOPE)
    set(${out_threejs} ${_threejs} PARENT_SCOPE)
endfunction()
