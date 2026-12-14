include_guard(GLOBAL)

include("${CMAKE_CURRENT_LIST_DIR}/PulpCollectTargets.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/PulpLinkFloor.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/../../integrations/pulp-vellum/cmake/PulpVellumUiCompat.cmake")

function(_pulp_check_webgpu_link_providers root)
    _pulp_vellum_skia_dawn_target(_vellum_dawn_target)
    pulp_collect_targets_recursive(_images "${root}"
        TYPES EXECUTABLE SHARED_LIBRARY MODULE_LIBRARY)
    foreach(_image IN LISTS _images)
        pulp_link_closure("${_image}" TARGETS_OUT _targets LINK_ITEMS_OUT _items)
        set(_wgpu "")
        set(_dawn "")
        # FindSkia puts the Dawn archive path inside skia::skia's interface.
        # Check target spellings too, before aliases are resolved.
        foreach(_item IN LISTS _items _targets)
            # Drop only the compile-only operands; their linked siblings in
            # the same expression still count.
            string(REGEX REPLACE "\\$<COMPILE_ONLY:([^<>]|\\$<[^<>]*>)*>" "" _item "${_item}")
            if(_item MATCHES "COMPILE_ONLY")
                continue()
            endif()
            if(_item MATCHES "(^|[<:, ])webgpu($|[>, ])"
               OR _item MATCHES "(^|[<:, ])-lwgpu_native($|[>, ])"
               OR _item MATCHES "(^|[/\\\\:,<> ])(lib)?wgpu_native(\\.dll\\.lib|\\.dll|\\.lib|\\.a|\\.dylib|\\.so(\\.[0-9]+)*)($|[>,; ])")
                set(_wgpu "${_item}")
            endif()
            if(_item MATCHES "(^|[<:, ])(${_vellum_dawn_target}|VellumGpuRuntime::(Device|Bootstrap)|skia::dawn)($|[>, ])"
               OR _item MATCHES "(^|[<:, ])-ldawn_combined($|[>, ])"
               OR _item MATCHES "(^|[/\\\\:,<> ])(lib)?dawn_combined(\\.lib|\\.a)($|[>,; ])")
                set(_dawn "${_item}")
            endif()
        endforeach()
        if(_wgpu AND _dawn)
            message(FATAL_ERROR
                "Pulp: ${_image} links both wgpu-native (${_wgpu}) and Dawn (${_dawn}). "
                "Use one WebGPU implementation per image.")
        endif()
    endforeach()
endfunction()
