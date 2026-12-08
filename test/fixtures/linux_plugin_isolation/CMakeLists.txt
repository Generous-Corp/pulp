# Two Pulp plug-ins loaded into one Linux host process must not share state.
#
# A Linux plug-in image that exports its internals shares them with every other
# Pulp plug-in in the host: STB_GNU_UNIQUE symbols (inline variables, statics in
# inline functions) bind process-wide even under RTLD_LOCAL, so the second
# CLAP plug-in's registry and extension tables became the first one's, and under
# RTLD_GLOBAL a VST3 module's factory reported the other module's class. pulp-test-plugin-isolation-host loads two distinct editor-less
# plug-ins of each format alone, then together under RTLD_LOCAL and RTLD_GLOBAL
# in both orders, and requires every factory to list only its own plug-in and
# every image to export only its format's entry points
# (_pulp_apply_elf_exports). Mach-O and PE images do not share symbols this way.
if(APPLE AND CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    # Keep the host and fixtures visible to the test-input inventory generator.
    set_property(DIRECTORY PROPERTY EXCLUDE_FROM_ALL TRUE)
elseif(NOT WIN32 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    return()
endif()

set(PULP_ISOLATION_FORMATS "")
set(_isolation_exports_CLAP clap_entry)
set(_isolation_exports_VST3 GetPluginFactory ModuleEntry ModuleExit)
set(_isolation_exports_LV2 lv2_descriptor pulp_lv2_write_bundle_ttl)
set(_isolation_candidate_formats CLAP)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND _isolation_candidate_formats VST3 LV2)
endif()
foreach(_fmt IN LISTS _isolation_candidate_formats)
    if(PULP_HAS_${_fmt})
        list(APPEND PULP_ISOLATION_FORMATS ${_fmt})
    endif()
endforeach()
if(NOT PULP_ISOLATION_FORMATS)
    return()
endif()

add_subdirectory(iso_a)
add_subdirectory(iso_b)

if(WIN32)
    function(_pulp_isolation_provider plugin marker)
        get_target_property(_private_dir ${plugin}_CLAP BINARY_DIR)
        add_library(${plugin}Provider SHARED windows_provider.cpp)
        target_compile_definitions(${plugin}Provider PRIVATE PULP_ISOLATION_MARKER=${marker})
        set_target_properties(${plugin}Provider PROPERTIES
            PREFIX ""
            OUTPUT_NAME "pulp-test-vellum-provider"
            ARCHIVE_OUTPUT_DIRECTORY "${_private_dir}"
            RUNTIME_OUTPUT_DIRECTORY "${_private_dir}")
        set_target_properties(${plugin}_CLAP PROPERTIES
            LIBRARY_OUTPUT_DIRECTORY "${_private_dir}"
            RUNTIME_OUTPUT_DIRECTORY "${_private_dir}")
        add_dependencies(${plugin}_CLAP ${plugin}Provider)
    endfunction()
    _pulp_isolation_provider(PulpIsolationA 1)
    _pulp_isolation_provider(PulpIsolationB 2)
endif()

if(PULP_HAS_CLAP)
    add_executable(pulp-test-clap-slot-isolation clap_slot_isolation.cpp)
    target_link_libraries(pulp-test-clap-slot-isolation PRIVATE pulp::host clap ${CMAKE_DL_LIBS})
    pulp_test_spawns(pulp-test-clap-slot-isolation PulpIsolationA_CLAP PulpIsolationB_CLAP)
endif()

if(APPLE)
    return()
endif()

if(PULP_HAS_CLAP)
    foreach(_order ab ba)
        add_test(NAME clap-slot-isolation-${_order}
            COMMAND pulp-test-clap-slot-isolation ${_order}
                $<TARGET_FILE:PulpIsolationA_CLAP> $<TARGET_FILE:PulpIsolationB_CLAP>)
        set_tests_properties(clap-slot-isolation-${_order} PROPERTIES LABELS "host;clap;isolation")
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            set_tests_properties(clap-slot-isolation-${_order} PROPERTIES
                ENVIRONMENT_MODIFICATION "LD_LIBRARY_PATH=unset:")
        endif()
    endforeach()
endif()

if(WIN32)
    return()
endif()

add_executable(pulp-test-plugin-isolation-host plugin_isolation_host.cpp)
target_link_libraries(pulp-test-plugin-isolation-host PRIVATE pulp::platform ${CMAKE_DL_LIBS})

foreach(_fmt IN LISTS PULP_ISOLATION_FORMATS)
    string(TOLOWER "${_fmt}" _fmt_lower)
    add_dependencies(pulp-test-plugin-isolation-host PulpIsolationA_${_fmt} PulpIsolationB_${_fmt})
    add_test(NAME linux-plugin-isolation-${_fmt_lower}
        COMMAND pulp-test-plugin-isolation-host ${_fmt_lower}
            $<TARGET_FILE:PulpIsolationA_${_fmt}> $<TARGET_FILE:PulpIsolationB_${_fmt}>
            ${_isolation_exports_${_fmt}})
    set_tests_properties(linux-plugin-isolation-${_fmt_lower} PROPERTIES
        LABELS "format;linux;isolation"
        TIMEOUT 120)
endforeach()
