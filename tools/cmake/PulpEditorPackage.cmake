# PulpEditorPackage.cmake — pulp_add_plugin(... UI <package>).
#
# A UI package is a CMake target that supplies a plug-in's default editor
# through the editor-host contract (pulp/format/editor_host.hpp). It declares
# two target properties:
#
#   PULP_EDITOR_FACTORY_FUNCTION  fully qualified name of a function
#                                 `::pulp::format::EditorFactory* name()`
#   PULP_EDITOR_FACTORY_HEADER    the header on the package's include path
#                                 that declares it
#
# and may declare two more:
#
#   PULP_EDITOR_RUNTIME_LIBRARIES shared-library targets the editor loads at
#                                 run time. Each plug-in module copies them
#                                 beside its binary and finds them through an
#                                 @loader_path rpath, so the bundle carries its
#                                 editor's libraries instead of pointing at the
#                                 SDK it was built against.
#   PULP_EDITOR_RUNTIME_DATA      files and directories the editor reads at run
#                                 time from beside its module, as
#                                 <source>|<path beside the module>|<component>.
#
# An installed package lists them in its targets' EXPORT_PROPERTIES so they
# survive install(EXPORT).
#
# For each format and standalone target of the plug-in, pulp_add_plugin links
# the package and generates one source that defines the hook (internal
# linkage) and installs it at static init with
# pulp::format::install_plugin_editor_factory_hook(). The hook lives in that
# target's own image, so two plug-ins in one host process never share or
# replace each other's choice. `UI none`, or no UI argument, generates and
# links nothing.
#
# A UI package plug-in links no Pulp view layer: pulp_add_plugin treats
# UI <package> as NO_EDITOR, and rejects NATIVE_UI, UI_SCRIPT, GPU_UI,
# FULL_EDITOR and LITE_EDITOR beside it.

# Every per-plug-in target that constructs the plug-in's processor.
set(_PULP_UI_PACKAGE_TARGET_SUFFIXES
    VST3 CLAP AU LV2 AAX AUv3 AUv3Framework Standalone ControlHost)

# The formats whose adapter opens an editor through the editor-host contract
# today. A UI package plug-in links no Pulp view layer, so a format missing
# here builds with no editor at all, and pulp_add_plugin says so.
set(_PULP_CONTRACT_EDITOR_FORMATS VST3 CLAP AU AUv3 Standalone)
if(APPLE)
    list(APPEND _PULP_CONTRACT_EDITOR_FORMATS AAX)
endif()

# Warn, naming them, when a UI package plug-in builds formats whose adapter
# does not open contract editors yet.
function(_pulp_warn_ui_package_formats target ui)
    set(_missing "")
    foreach(_format VST3 CLAP AU LV2 AAX AUv3 Standalone)
        if(TARGET "${target}_${_format}" AND NOT _format IN_LIST _PULP_CONTRACT_EDITOR_FORMATS)
            list(APPEND _missing "${_format}")
        endif()
    endforeach()
    if(_missing)
        list(JOIN _missing ", " _missing_text)
        message(WARNING
            "pulp_add_plugin(${target}): UI ${ui}: ${_missing_text} do not open "
            "editor-host contract editors yet, so those builds have no editor.")
    endif()
endfunction()

# Read and check a UI package's declaration. Sets out_function and out_header
# to empty for `none` or an empty value.
function(_pulp_resolve_ui_package context ui out_function out_header)
    set(${out_function} "" PARENT_SCOPE)
    set(${out_header} "" PARENT_SCOPE)
    if("${ui}" STREQUAL "" OR "${ui}" STREQUAL "none")
        return()
    endif()
    if(NOT TARGET "${ui}")
        message(FATAL_ERROR
            "${context}: UI '${ui}' is not a target. Define or find_package() the UI "
            "package before pulp_add_plugin(), or pass UI none for a headless plug-in.")
    endif()
    get_target_property(_function "${ui}" PULP_EDITOR_FACTORY_FUNCTION)
    get_target_property(_header "${ui}" PULP_EDITOR_FACTORY_HEADER)
    if(NOT _function OR NOT _header)
        message(FATAL_ERROR
            "${context}: UI package '${ui}' must set the target properties "
            "PULP_EDITOR_FACTORY_FUNCTION (a function returning "
            "::pulp::format::EditorFactory*) and PULP_EDITOR_FACTORY_HEADER "
            "(the header that declares it).")
    endif()
    if(NOT _function MATCHES "^(::)?[A-Za-z_][A-Za-z0-9_]*(::[A-Za-z_][A-Za-z0-9_]*)*$")
        message(FATAL_ERROR
            "${context}: UI package '${ui}' PULP_EDITOR_FACTORY_FUNCTION "
            "'${_function}' is not a qualified C++ function name.")
    endif()
    set(${out_function} "${_function}" PARENT_SCOPE)
    set(${out_header} "${_header}" PARENT_SCOPE)
endfunction()

# Write the source that installs UI package `ui`'s editor factory hook for
# `owner`, and return its path. `function` and `header` come from
# _pulp_resolve_ui_package().
function(_pulp_write_ui_package_hook owner ui function header out_source)
    set(_function "${function}")
    set(_header "${header}")
    set(target "${owner}")
    set(_source "${CMAKE_CURRENT_BINARY_DIR}/pulp_editor_package/${owner}.cpp")
    file(CONFIGURE OUTPUT "${_source}" CONTENT
"// Generated by Pulp for ${target}: the default editor of UI package ${ui}.
#include <pulp/format/editor_package.hpp>
#include <${_header}>

namespace {

::pulp::format::EditorFactory* pulp_plugin_editor_factory_hook() {
    return ${_function}();
}

struct PulpPluginEditorFactoryRegistrar {
    PulpPluginEditorFactoryRegistrar() noexcept {
        ::pulp::format::install_plugin_editor_factory_hook(&pulp_plugin_editor_factory_hook);
    }
} pulp_plugin_editor_factory_registrar;

} // namespace
" @ONLY)
    set(${out_source} "${_source}" PARENT_SCOPE)
endfunction()

# Give every processor-constructing target of `target` the UI package's hook.
function(_pulp_attach_ui_package target ui)
    _pulp_resolve_ui_package("pulp_add_plugin(${target})" "${ui}" _function _header)
    if(NOT _function)
        return()
    endif()
    _pulp_write_ui_package_hook("${target}" "${ui}" "${_function}" "${_header}" _source)

    # iOS AUv3 is a flat extension bundle and needs its own runtime staging.
    # macOS AUv3 stages package libraries beside its framework binary.
    get_target_property(_runtime_libraries "${ui}" PULP_EDITOR_RUNTIME_LIBRARIES)
    if(_runtime_libraries AND PULP_IOS AND TARGET "${target}_AUv3")
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): UI package '${ui}' needs runtime libraries "
            "(${_runtime_libraries}), which iOS AUv3 cannot carry yet; drop AUv3 "
            "from FORMATS for this plug-in")
    endif()

    get_property(_vellum_scripted TARGET "${ui}" PROPERTY PULP_VELLUM_SCRIPTED_EDITOR)
    foreach(_suffix IN LISTS _PULP_UI_PACKAGE_TARGET_SUFFIXES)
        set(_format_target "${target}_${_suffix}")
        # A macOS AUv3 appex is a stub that only loads its framework, and the
        # framework holds the plug-in's code. The editor-package source
        # instantiates the editor, which needs the plug-in's own editor code,
        # so it compiles once, into the framework. The iOS AUv3 appex carries
        # the code itself and keeps the source.
        if(_suffix STREQUAL "AUv3" AND TARGET "${target}_AUv3Framework")
            continue()
        endif()
        if(TARGET "${_format_target}")
            target_sources("${_format_target}" PRIVATE "${_source}")
            target_link_libraries("${_format_target}" PRIVATE "${ui}")
            set_property(TARGET "${_format_target}" PROPERTY PULP_UI_PACKAGE "${ui}")
            if(_vellum_scripted)
                set_property(TARGET "${_format_target}" PROPERTY PULP_VELLUM_SCRIPTED_EDITOR TRUE)
                # The script may have been applied before the package was attached.
                get_property(_script_abs TARGET "${_format_target}" PROPERTY PULP_UI_SCRIPT_ABS_PATH)
                if(_script_abs AND COMMAND _pulp_vellum_embed_script_bytecode)
                    _pulp_vellum_embed_script_bytecode("${_format_target}" "${_script_abs}")
                endif()
            endif()
        endif()
    endforeach()
    _pulp_warn_ui_package_formats("${target}" "${ui}")
endfunction()

# After `module` links, copy each PULP_EDITOR_RUNTIME_DATA entry below `dest`.
function(_pulp_copy_ui_package_data module dest entries)
    foreach(_entry IN LISTS entries)
        if(NOT _entry MATCHES "^([^|]+)\\|([^|]+)\\|([^|]+)$")
            message(FATAL_ERROR
                "PULP_EDITOR_RUNTIME_DATA entry '${_entry}' is not <source>|<path>|<component>")
        endif()
        set(_source "${CMAKE_MATCH_1}")
        set(_path "${CMAKE_MATCH_2}")
        if(IS_DIRECTORY "${_source}")
            set(_copy copy_directory)
        else()
            set(_copy copy_if_different)
        endif()
        add_custom_command(TARGET "${module}" POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${dest}"
            COMMAND "${CMAKE_COMMAND}" -E ${_copy} "${_source}" "${dest}/${_path}"
            COMMENT "Staging ${_path} for ${module}"
            VERBATIM)
    endforeach()
endfunction()

# Stage the UI package's runtime libraries beside `module`, a format or
# standalone target of plug-in `plugin`. Called while the format target is
# created, before its post-build checks, so the relocatable check sees the
# staged copies. A plug-in without a UI package, or a package that declares no
# runtime libraries, is left unchanged.
function(_pulp_stage_ui_package_runtime plugin module)
    set(_ui "${PULP_${plugin}_UI_PACKAGE}")
    if(NOT _ui OR NOT TARGET "${_ui}" OR NOT TARGET "${module}")
        return()
    endif()
    get_target_property(_data "${_ui}" PULP_EDITOR_RUNTIME_DATA)
    if(_data)
        _pulp_copy_ui_package_data("${module}" "$<TARGET_FILE_DIR:${module}>" "${_data}")
        set_property(TARGET "${module}" PROPERTY PULP_UI_PACKAGE_RUNTIME_DATA "${_data}")
    endif()
    get_target_property(_libraries "${_ui}" PULP_EDITOR_RUNTIME_LIBRARIES)
    if(NOT _libraries)
        return()
    endif()
    foreach(_library IN LISTS _libraries)
        if(NOT TARGET "${_library}")
            message(FATAL_ERROR
                "pulp_add_plugin(${plugin}): UI package '${_ui}' lists runtime library "
                "'${_library}', which is not a target")
        endif()
        add_custom_command(TARGET "${module}" POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE:${_library}>" "$<TARGET_FILE_DIR:${module}>"
            COMMENT "Staging $<TARGET_FILE_NAME:${_library}> beside ${module}"
            VERBATIM)
    endforeach()
    if(APPLE)
        set(_origin "@loader_path")
    else()
        set(_origin "$ORIGIN")
    endif()
    # The module finds the staged copies only; the SDK's own directory is not a
    # build rpath, so a missing copy fails here rather than on another machine.
    set_target_properties("${module}" PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE)
    if(APPLE)
        set_target_properties("${module}" PROPERTIES MACOSX_RPATH TRUE)
    endif()
    get_target_property(_rpath "${module}" INSTALL_RPATH)
    if(NOT _rpath OR NOT _origin IN_LIST _rpath)
        set_property(TARGET "${module}" APPEND PROPERTY INSTALL_RPATH "${_origin}")
    endif()
    set_property(TARGET "${module}" PROPERTY PULP_UI_PACKAGE_RUNTIME_LIBRARIES "${_libraries}")
endfunction()

# Copy the UI package runtime libraries staged beside `module` into `dest`, the
# directory of an assembled bundle that carries a copy of the module (the
# Windows and Linux VST3 Contents/<arch> folders). The module's $ORIGIN or
# @loader_path rpath then finds them there too.
function(_pulp_copy_ui_package_runtime module dest)
    if(NOT TARGET "${module}")
        return()
    endif()
    get_target_property(_data "${module}" PULP_UI_PACKAGE_RUNTIME_DATA)
    if(_data)
        _pulp_copy_ui_package_data("${module}" "${dest}" "${_data}")
    endif()
    get_target_property(_libraries "${module}" PULP_UI_PACKAGE_RUNTIME_LIBRARIES)
    if(NOT _libraries)
        return()
    endif()
    foreach(_library IN LISTS _libraries)
        add_custom_command(TARGET "${module}" POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${dest}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE_DIR:${module}>/$<TARGET_FILE_NAME:${_library}>" "${dest}"
            COMMENT "Copying $<TARGET_FILE_NAME:${_library}> into the ${module} bundle"
            VERBATIM)
    endforeach()
endfunction()
