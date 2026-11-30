# Defines the three Processor slot probes that compare_slots.cmake reads:
#
#   pulp_legacy_view_slot_probes(<prefix> <shadow dir> [UI_FREE_FROM_INTERFACE])
#
# <prefix>-legacy, <prefix>-ui-free and <prefix>-shifted are executables built
# from slot_probe.cpp with pulp-format-core's interface headers and
# definitions. None links format-core, so each sees exactly what a consumer's
# compiler sees.
#
#   legacy    PULP_FORMAT_LEGACY_VIEW=1, the default SDK.
#   ui-free   PULP_FORMAT_LEGACY_VIEW=0, with a forced-include poison that
#             rejects any use of the pulp::view namespace.
#   shifted   =0 against a copy of processor.hpp missing the on_view_opened
#             slot, written under <shadow dir>. It must move the probed slots,
#             which proves the probe can see a layout change.
#
# Each probe sets the macro itself, so format-core's own value is filtered out
# of the definitions it copies. With UI_FREE_FROM_INTERFACE the ui-free probe
# instead takes format-core's interface definitions as they are and sets no
# value: it is then built in whatever mode format-core publishes, which is how
# a tree configured with PULP_UI_FROM_VELLUM_IN_TREE proves its own interface
# is the =0 one.
function(pulp_legacy_view_slot_probes prefix shadow_dir)
    cmake_parse_arguments(PARSE_ARGV 2 ARG "UI_FREE_FROM_INTERFACE" "" "")
    set(_dir "${CMAKE_SOURCE_DIR}")
    set(_probe "${_dir}/test/format_legacy_view/slot_probe.cpp")
    set(_poison "${_dir}/test/format_legacy_view/view_poison.hpp")
    set(_filtered
        "$<FILTER:$<TARGET_PROPERTY:pulp-format-core,INTERFACE_COMPILE_DEFINITIONS>,EXCLUDE,^PULP_FORMAT_LEGACY_VIEW=>")

    foreach(_kind legacy ui-free shifted)
        add_executable(${prefix}-${_kind} "${_probe}")
        target_compile_features(${prefix}-${_kind} PRIVATE cxx_std_20)
    endforeach()

    # The control header: processor.hpp without the on_view_opened slot.
    # Configure fails if that line is gone, so the control can never silently
    # become a copy.
    file(READ "${_dir}/core/format/include/pulp/format/processor.hpp" _processor_hpp)
    string(REGEX MATCH "\n[^\n]*virtual void PULP_FORMAT_LEGACY_VIEW_NAME\\(on_view_opened\\)[^\n]*"
        _slot "${_processor_hpp}")
    if(NOT _slot)
        message(FATAL_ERROR "pulp_legacy_view_slot_probes: the on_view_opened slot was not "
            "found in processor.hpp; update the shifted-layout control")
    endif()
    string(REPLACE "${_slot}" "" _processor_hpp "${_processor_hpp}")
    file(WRITE "${shadow_dir}/processor.hpp.in" "${_processor_hpp}")
    configure_file("${shadow_dir}/processor.hpp.in"
        "${shadow_dir}/pulp/format/processor.hpp" COPYONLY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_dir}/core/format/include/pulp/format/processor.hpp")
    target_include_directories(${prefix}-shifted BEFORE PRIVATE "${shadow_dir}")

    foreach(_kind legacy ui-free shifted)
        target_include_directories(${prefix}-${_kind} PRIVATE
            $<TARGET_PROPERTY:pulp-format-core,INTERFACE_INCLUDE_DIRECTORIES>)
        if(_kind STREQUAL "ui-free" AND ARG_UI_FREE_FROM_INTERFACE)
            target_compile_definitions(${prefix}-${_kind} PRIVATE
                $<TARGET_PROPERTY:pulp-format-core,INTERFACE_COMPILE_DEFINITIONS>)
        else()
            target_compile_definitions(${prefix}-${_kind} PRIVATE "${_filtered}")
        endif()
    endforeach()
    target_compile_definitions(${prefix}-legacy PRIVATE PULP_FORMAT_LEGACY_VIEW=1)
    if(ARG_UI_FREE_FROM_INTERFACE)
        target_compile_definitions(${prefix}-ui-free PRIVATE PULP_TEST_REQUIRE_NO_VIEW_INCLUDE_PATH=1)
    else()
        target_compile_definitions(${prefix}-ui-free PRIVATE
            PULP_FORMAT_LEGACY_VIEW=0 PULP_TEST_REQUIRE_NO_VIEW_INCLUDE_PATH=1)
    endif()
    target_compile_options(${prefix}-ui-free PRIVATE -include "${_poison}")
    target_compile_definitions(${prefix}-shifted PRIVATE PULP_FORMAT_LEGACY_VIEW=0)
endfunction()
