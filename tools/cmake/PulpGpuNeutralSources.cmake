function(pulp_check_gpu_neutral_sources source_root)
    foreach(_gpu_neutral_source IN LISTS ARGN)
        file(READ "${source_root}/${_gpu_neutral_source}" _gpu_neutral_contents)
        if(_gpu_neutral_contents MATCHES "PULP_[A-Z0-9_]+|pulp-[A-Za-z0-9_-]+")
            message(FATAL_ERROR
                "GPU source retains a package or target spelling: ${_gpu_neutral_source}")
        endif()
    endforeach()
endfunction()
