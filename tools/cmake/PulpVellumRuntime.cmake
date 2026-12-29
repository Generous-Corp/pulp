include(GNUInstallDirs)

# The Vellum shared libraries pulp-cpp loads in a tree whose UI comes from
# Vellum, staged for an installed CLI. See tools/cli/CMakeLists.txt.

# Sets `out` to the Vellum dylibs `library` loads through @rpath, itself
# included, each as a path under `sdk_root`, found by following otool -L from
# the provider through the SDK's lib/ and mirror/lib/.
function(_pulp_cli_vellum_runtime_closure library sdk_root out)
    set(_pending "${library}")
    set(_seen "")
    while(_pending)
        list(POP_FRONT _pending _lib)
        if(_lib IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen "${_lib}")
        execute_process(COMMAND otool -L "${_lib}" OUTPUT_VARIABLE _deps RESULT_VARIABLE _rc)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "pulp-cli: otool -L failed on ${_lib}")
        endif()
        string(REGEX MATCHALL "@rpath/libvellum[^ \t\n]+\\.dylib" _names "${_deps}")
        foreach(_name IN LISTS _names)
            string(REPLACE "@rpath/" "" _file "${_name}")
            set(_found "")
            foreach(_dir lib mirror/lib)
                if(EXISTS "${sdk_root}/${_dir}/${_file}")
                    set(_found "${sdk_root}/${_dir}/${_file}")
                    break()
                endif()
            endforeach()
            if(NOT _found)
                message(FATAL_ERROR "pulp-cli: ${_lib} loads ${_name}, which ${sdk_root} does not hold")
            endif()
            list(APPEND _pending "${_found}")
        endforeach()
    endwhile()
    set(${out} "${_seen}" PARENT_SCOPE)
endfunction()

# Adds an install rpath from the CLI to the bundled Vellum SDK's lib/, and an
# install step that copies the provider and the Vellum libraries it loads there
# when they are missing (a CLI-only install; the full SDK install has already
# copied the whole SDK, which this leaves untouched).
function(pulp_set_vellum_runtime_rpath target bindir)
    include(GNUInstallDirs)
    file(RELATIVE_PATH _lib_rel "/prefix/${bindir}" "/prefix/${CMAKE_INSTALL_LIBDIR}")
    if(APPLE)
        set_target_properties(${target} PROPERTIES
            INSTALL_RPATH "@executable_path/${_lib_rel}"
            BUILD_WITH_INSTALL_RPATH FALSE
            MACOSX_RPATH TRUE)
    elseif(UNIX)
        set_target_properties(${target} PROPERTIES
            INSTALL_RPATH "$ORIGIN/${_lib_rel}"
            BUILD_WITH_INSTALL_RPATH FALSE)
    endif()

    get_property(_version GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION)
    get_property(_sdk_dir GLOBAL PROPERTY PULP_VELLUM_SDK_DIR)
    if(NOT _version OR NOT _sdk_dir)
        return()
    endif()
    set(_installed "${CMAKE_INSTALL_DATADIR}/pulp/vellum-sdk/${_version}/sdk")
    file(RELATIVE_PATH _rel "/prefix/${bindir}" "/prefix/${_installed}/lib")
    if(APPLE)
        set_property(TARGET ${target} APPEND PROPERTY INSTALL_RPATH "@executable_path/${_rel}")
    elseif(UNIX)
        set_property(TARGET ${target} APPEND PROPERTY INSTALL_RPATH "$ORIGIN/${_rel}")
    endif()
endfunction()

# Stages the Vellum provider and its bundled runtime closure for an installed CLI.
function(pulp_cli_stage_vellum_provider target bindir)
    include(GNUInstallDirs)
    get_property(_version GLOBAL PROPERTY PULP_VELLUM_SDK_VERSION)
    get_property(_sdk_dir GLOBAL PROPERTY PULP_VELLUM_SDK_DIR)
    if(NOT _version OR NOT _sdk_dir)
        message(FATAL_ERROR "pulp-cli: the Vellum SDK version or location is unknown, so "
            "the installed CLI cannot find Vellum's provider library")
    endif()
    get_filename_component(_sdk_root "${_sdk_dir}/../../.." ABSOLUTE)
    file(GLOB _provider "${_sdk_root}/lib/libvellum-skia-dawn-provider-*.dylib")
    list(LENGTH _provider _n)
    if(NOT _n EQUAL 1)
        message(FATAL_ERROR "pulp-cli: expected one provider library under ${_sdk_root}/lib, found '${_provider}'")
    endif()
    _pulp_cli_vellum_runtime_closure("${_provider}" "${_sdk_root}" _closure)

    pulp_set_vellum_runtime_rpath(${target} "${bindir}")

    set(_copies "")
    foreach(_lib IN LISTS _closure)
        file(RELATIVE_PATH _in_sdk "${_sdk_root}" "${_lib}")
        get_filename_component(_dest_dir "${_in_sdk}" DIRECTORY)
        string(APPEND _copies
            "if(NOT EXISTS \"\${_pulp_vellum_dest}/${_in_sdk}\")\n"
            "  file(COPY \"${_lib}\" DESTINATION \"\${_pulp_vellum_dest}/${_dest_dir}\")\n"
            "endif()\n")
    endforeach()
    install(CODE "set(_pulp_vellum_dest \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${_installed}\")\n${_copies}")
endfunction()
