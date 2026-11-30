# Usage for the three Processor slot probes that compare_slots.cmake reads.
# The caller adds each executable from slot_probe.cpp and passes it here:
#
#   pulp_legacy_view_slot_probe(<target> legacy|ui-free|shifted
#                               [SHADOW_DIR <dir>] [UI_FREE_FROM_INTERFACE])
#
# The probes take pulp-format-core's interface headers and definitions and
# never link it, so each sees exactly what a consumer's compiler sees.
#
#   legacy    PULP_FORMAT_LEGACY_VIEW=1, the default SDK.
#   ui-free   PULP_FORMAT_LEGACY_VIEW=0, with a forced-include poison that
#             rejects any use of the pulp::view namespace.
#   shifted   =0 against a copy of processor.hpp missing the on_view_opened
#             slot, written under SHADOW_DIR. It must move the probed slots,
#             which proves the probe can see a layout change.
#
# Each probe sets the macro itself, so format-core's own value is filtered out
# of the definitions it copies. With UI_FREE_FROM_INTERFACE the ui-free probe
# instead takes format-core's interface definitions as they are and sets no
# value: it is then built in whatever mode format-core publishes, which is how
# a tree configured with PULP_UI_FROM_VELLUM_IN_TREE proves its own interface
# is the =0 one.
function(pulp_legacy_view_slot_probe target kind)
    cmake_parse_arguments(PARSE_ARGV 2 ARG "UI_FREE_FROM_INTERFACE" "SHADOW_DIR" "")
    set(_dir "${CMAKE_SOURCE_DIR}/test/format_legacy_view")

    if(kind STREQUAL "shifted")
        if(NOT ARG_SHADOW_DIR)
            message(FATAL_ERROR "pulp_legacy_view_slot_probe(${target}): shifted needs SHADOW_DIR")
        endif()
        # Configure fails if the slot's line is gone, so the control can never
        # silently become a copy.
        file(READ "${CMAKE_SOURCE_DIR}/core/format/include/pulp/format/processor.hpp" _processor_hpp)
        string(REGEX MATCH "\n[^\n]*virtual void PULP_FORMAT_LEGACY_VIEW_NAME\\(on_view_opened\\)[^\n]*"
            _slot "${_processor_hpp}")
        if(NOT _slot)
            message(FATAL_ERROR "pulp_legacy_view_slot_probe: the on_view_opened slot was not "
                "found in processor.hpp; update the shifted-layout control")
        endif()
        string(REPLACE "${_slot}" "" _processor_hpp "${_processor_hpp}")
        file(WRITE "${ARG_SHADOW_DIR}/processor.hpp.in" "${_processor_hpp}")
        configure_file("${ARG_SHADOW_DIR}/processor.hpp.in"
            "${ARG_SHADOW_DIR}/pulp/format/processor.hpp" COPYONLY)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${CMAKE_SOURCE_DIR}/core/format/include/pulp/format/processor.hpp")
        target_include_directories(${target} BEFORE PRIVATE "${ARG_SHADOW_DIR}")
    elseif(NOT kind STREQUAL "legacy" AND NOT kind STREQUAL "ui-free")
        message(FATAL_ERROR "pulp_legacy_view_slot_probe(${target}): unknown kind '${kind}'")
    endif()

    target_include_directories(${target} PRIVATE
        $<TARGET_PROPERTY:pulp-format-core,INTERFACE_INCLUDE_DIRECTORIES>)
    if(kind STREQUAL "ui-free" AND ARG_UI_FREE_FROM_INTERFACE)
        target_compile_definitions(${target} PRIVATE
            $<TARGET_PROPERTY:pulp-format-core,INTERFACE_COMPILE_DEFINITIONS>)
    else()
        target_compile_definitions(${target} PRIVATE
            "$<FILTER:$<TARGET_PROPERTY:pulp-format-core,INTERFACE_COMPILE_DEFINITIONS>,EXCLUDE,^PULP_FORMAT_LEGACY_VIEW=>")
    endif()
    target_compile_features(${target} PRIVATE cxx_std_20)

    if(kind STREQUAL "legacy")
        target_compile_definitions(${target} PRIVATE PULP_FORMAT_LEGACY_VIEW=1)
    elseif(kind STREQUAL "ui-free")
        if(ARG_UI_FREE_FROM_INTERFACE)
            target_compile_definitions(${target} PRIVATE PULP_TEST_REQUIRE_NO_VIEW_INCLUDE_PATH=1)
        else()
            target_compile_definitions(${target} PRIVATE
                PULP_FORMAT_LEGACY_VIEW=0 PULP_TEST_REQUIRE_NO_VIEW_INCLUDE_PATH=1)
        endif()
        target_compile_options(${target} PRIVATE -include "${_dir}/view_poison.hpp")
    else()
        target_compile_definitions(${target} PRIVATE PULP_FORMAT_LEGACY_VIEW=0)
    endif()
endfunction()
