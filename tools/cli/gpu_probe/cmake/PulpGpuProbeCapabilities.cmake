# pulp_gpu_probe_capabilities(<native> <gpu> <renderer3d> <threejs>)
#
# Sets each output to 1 or 0 from the current configuration. <native> is
# whether the renderer recipes (renderer3d, Three.js) are built and <gpu> is
# whether the compute and STFT recipes are; the callable flags the probe model
# publishes come from them, so a build never advertises a recipe it cannot run.
# The recipe IDs themselves do not change.
#
# The renderer recipes render through Pulp's 2D and 3D renderers and view
# widgets. The in-tree Vellum UI mode serves the renderer from Vellum's
# provider library, so the mode leaves them out. The compute and STFT recipes
# need only the GPU device layer and GPU audio, which the mode keeps, so they
# build wherever the GPU is on.
function(pulp_gpu_probe_capabilities out_native out_gpu out_renderer3d out_threejs)
    set(_native 0)
    if(PULP_ENABLE_GPU AND NOT PULP_UI_FROM_VELLUM_IN_TREE)
        set(_native 1)
    endif()
    set(_gpu 0)
    if(PULP_ENABLE_GPU)
        set(_gpu 1)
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
    set(${out_gpu} ${_gpu} PARENT_SCOPE)
    set(${out_renderer3d} ${_renderer3d} PARENT_SCOPE)
    set(${out_threejs} ${_threejs} PARENT_SCOPE)
endfunction()
