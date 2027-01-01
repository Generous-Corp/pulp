# Generate a concrete pulp_add_plugin UI package for a plug-in root View type.
#
#
# In-tree, integrations/pulp-vellum defines pulp::vellum. An installed SDK
# exports it as Pulp::vellum through PulpTargets.cmake, which find_package(Pulp)
# loads after finding Vellum; the lowercase alias keeps one spelling working in
# both.
if(TARGET Pulp::vellum AND NOT TARGET pulp::vellum)
    add_library(pulp::vellum ALIAS Pulp::vellum)
endif()

# Stage the Skia Dawn dylib only in binaries that load it.
set(_pulp_vellum_provider_type "")
if(TARGET Vellum::SkiaDawnProvider)
    get_target_property(_pulp_vellum_provider_type Vellum::SkiaDawnProvider TYPE)
endif()
# The iOS SDKs link the provider statically: nothing to put beside the binary.
if(APPLE AND _pulp_vellum_provider_type AND NOT _pulp_vellum_provider_type STREQUAL "STATIC_LIBRARY")
    pulp_register_macho_linked_runtime_dependency_target(Vellum::SkiaDawnProvider)
endif()

# The shared libraries in `root`'s link closure: the Vellum dylibs an editor
# loads at run time. Static and interface targets are walked, not listed.
function(_pulp_vellum_runtime_libraries out_var root)
    set(_libraries "")
    set(_seen "")
    set(_pending "${root}")
    while(_pending)
        list(POP_FRONT _pending _item)
        if(_item MATCHES "^\\$<LINK_ONLY:(.+)>$")
            set(_item "${CMAKE_MATCH_1}")
        endif()
        if(NOT TARGET "${_item}")
            continue()
        endif()
        get_target_property(_aliased "${_item}" ALIASED_TARGET)
        if(_aliased)
            set(_item "${_aliased}")
        endif()
        if(_item IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen "${_item}")
        get_target_property(_type "${_item}" TYPE)
        if(_type STREQUAL "SHARED_LIBRARY")
            list(APPEND _libraries "${_item}")
        endif()
        get_target_property(_links "${_item}" INTERFACE_LINK_LIBRARIES)
        if(_links)
            list(APPEND _pending ${_links})
        endif()
    endwhile()
    set(${out_var} "${_libraries}" PARENT_SCOPE)
endfunction()

# The files a Vellum editor reads at run time beside its libraries, as
# <source>|<path beside the module>|<component> entries (PulpEditorPackage.cmake).
# Only Windows needs them there: Skia reads icudtl.dat from the directory of the
# image that holds it, and Vellum looks for its fonts from its own DLL upwards.
# Elsewhere ICU's data is linked in and Vellum's libraries carry their fonts.
function(_pulp_vellum_runtime_data out_var)
    set(_data "")
    if(WIN32)
        get_property(_icu GLOBAL PROPERTY VELLUM_PACKAGE_ICU_DATA)
        if(_icu AND EXISTS "${_icu}")
            list(APPEND _data "${_icu}|icudtl.dat|skia-icu-data")
        endif()
        get_property(_fonts GLOBAL PROPERTY VELLUM_PACKAGE_FONTS)
        if(_fonts AND IS_DIRECTORY "${_fonts}")
            list(APPEND _data "${_fonts}|share/vellum/fonts|vellum-fonts")
        endif()
    endif()
    set(${out_var} "${_data}" PARENT_SCOPE)
endfunction()

# Stop a Windows build that cannot match the C runtime of Vellum's libraries.
#
# Vellum releases hold release libraries for the static runtime (/MT). Code
# compiled with another runtime does not link them (LNK2038), or runs with two
# C++ runtimes that disagree about the layout of a std::string. `bridge` is the
# pulp-vellum target. Call it where find_package(Vellum) has run. A Vellum
# package with debug libraries of its own is not restricted.
function(_pulp_vellum_check_msvc_runtime bridge)
    if(NOT MSVC)
        return()
    endif()
    set(_runtime "${CMAKE_MSVC_RUNTIME_LIBRARY}")
    if(_runtime MATCHES "DLL")
        message(FATAL_ERROR
            "Vellum's Windows libraries use the static C runtime (/MT), but "
            "CMAKE_MSVC_RUNTIME_LIBRARY is '${_runtime}' (/MD). Set it to MultiThreaded, "
            "or remove it: Pulp chooses the matching one.")
    endif()
    if(EXISTS "${Vellum_DIR}/VellumTargets-debug.cmake")
        return()
    endif()
    # What Vellum applies to the tools it builds for a consumer. Some releases
    # ask for the debug runtime in a Debug build although they hold no debug
    # libraries; one that does not ask leaves only the consumer's own choice.
    get_property(_vellum_runtime GLOBAL PROPERTY VELLUM_PACKAGE_MSVC_RUNTIME_LIBRARY)
    if(NOT "${_runtime};${_vellum_runtime}" MATCHES "Debug")
        return()
    endif()
    string(CONCAT _what "This Vellum package has no debug libraries, so a Debug build with the "
        "debug C runtime cannot use it. Build Release, or RelWithDebInfo for debug information.")
    if(CMAKE_CONFIGURATION_TYPES)
        # Visual Studio chooses the configuration at build time. The headers of
        # the bridge stop a Debug compile and say the same.
        set_property(TARGET "${bridge}" APPEND PROPERTY INTERFACE_COMPILE_DEFINITIONS
            "$<BUILD_INTERFACE:$<$<CONFIG:Debug>:PULP_VELLUM_NO_DEBUG_LIBRARIES>>")
        return()
    endif()
    string(TOLOWER "${CMAKE_BUILD_TYPE}" _build_type)
    if(_build_type STREQUAL "debug" OR _runtime STREQUAL "MultiThreadedDebug")
        message(FATAL_ERROR "${_what}")
    endif()
endfunction()

function(pulp_add_vellum_editor_package package)
    cmake_parse_arguments(PARSE_ARGV 1 _vellum_pkg "" "VIEW_HEADER;VIEW_TYPE" "VIEW_INCLUDE_DIRS;SOURCES")
    if(NOT _vellum_pkg_VIEW_HEADER OR NOT _vellum_pkg_VIEW_TYPE)
        message(FATAL_ERROR "${package}: VIEW_HEADER and VIEW_TYPE are required")
    endif()
    if(NOT TARGET Vellum::MirrorView_core AND (PULP_IOS OR CMAKE_SYSTEM_NAME STREQUAL "iOS"))
        message(FATAL_ERROR "${package}: this configure targets iOS, and the Vellum SDK "
            "on the prefix path has no iOS slice (Vellum::MirrorView_core is absent). "
            "An iOS AUv3 with a Vellum editor needs a Vellum SDK built for iOS; it will "
            "not be built without an editor.")
    endif()
    if(NOT TARGET Vellum::MirrorView_core)
        message(FATAL_ERROR "${package}: pulp_add_vellum_editor_package needs "
            "Vellum::MirrorView_core, which this Vellum SDK does not provide "
            "(the v0.2.0 release lacks it; use a Vellum SDK that ships the view layer)")
    endif()
    if(TARGET Pulp::vellum)
        set(_pulp_vellum_target Pulp::vellum)
    elseif(TARGET pulp::vellum)
        set(_pulp_vellum_target pulp::vellum)
    else()
        message(FATAL_ERROR "${package}: pulp_add_vellum_editor_package needs "
            "the Pulp SDK's optional pulp-vellum integration; configure Pulp with "
            "PULP_ENABLE_PULP_VELLUM=ON and install that SDK")
    endif()
    if(package MATCHES "::")
        string(REPLACE "::" "-" _package_target "${package}")
    else()
        set(_package_target "${package}")
    endif()
    if(TARGET "${package}" OR TARGET "${_package_target}")
        message(FATAL_ERROR "Vellum editor package target '${package}' already exists")
    endif()
    add_library("${_package_target}" INTERFACE)
    if(package MATCHES "::")
        add_library("${package}" ALIAS "${_package_target}")
    endif()

    string(MAKE_C_IDENTIFIER "${_package_target}" _package_id)
    set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/pulp-vellum/editor-packages")
    file(MAKE_DIRECTORY "${_generated_dir}")
    set(_generated_header "${_generated_dir}/${_package_id}.hpp")
    file(WRITE "${_generated_header}"
"#pragma once\n#include <pulp/vellum/editor.hpp>\n#include <${_vellum_pkg_VIEW_HEADER}>\n\nnamespace pulp::vellum::generated {\ninline ::pulp::format::EditorFactory* ${_package_id}() {\n    return ::pulp::vellum::editor_factory<${_vellum_pkg_VIEW_TYPE}>();\n}\n} // namespace pulp::vellum::generated\n")
    target_include_directories("${_package_target}" INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}" ${_vellum_pkg_VIEW_INCLUDE_DIRS})
    target_link_libraries("${_package_target}" INTERFACE
        ${_pulp_vellum_target} Vellum::MirrorView_core)
    # View sources compile in each target that links the package, where
    # Vellum's include paths are present; the plug-in's audio core never sees
    # them.
    foreach(_source IN LISTS _vellum_pkg_SOURCES)
        cmake_path(ABSOLUTE_PATH _source BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            NORMALIZE OUTPUT_VARIABLE _source_path)
        target_sources("${_package_target}" INTERFACE "${_source_path}")
    endforeach()
    # The editor loads Vellum's dylibs; each plug-in module carries copies so
    # the bundle does not depend on where the Vellum SDK was installed.
    _pulp_vellum_runtime_libraries(_runtime_libraries "${_package_target}")
    _pulp_vellum_runtime_data(_runtime_data)
    set_target_properties("${_package_target}" PROPERTIES
        PULP_EDITOR_FACTORY_FUNCTION "pulp::vellum::generated::${_package_id}"
        PULP_EDITOR_FACTORY_HEADER "pulp-vellum/editor-packages/${_package_id}.hpp"
        PULP_EDITOR_USES_VELLUM TRUE
        PULP_EDITOR_RUNTIME_LIBRARIES "${_runtime_libraries}"
        PULP_EDITOR_RUNTIME_DATA "${_runtime_data}")
    unset(_pulp_vellum_target)
endfunction()

# Built-in package for UI_SCRIPT. Keep its script library out of other Vellum editors.
# An SDK whose UI comes from Vellum serves its editors from the exact Vellum it
# was built against. When PulpConfig did not find that package the editor
# cannot be built, so say which Vellum is missing and how to go without it.
function(_pulp_vellum_require_package context)
    if(NOT TARGET Vellum::MirrorView_core)
        set(_version "")
        if(TARGET Pulp::vellum)
            get_target_property(_version Pulp::vellum PULP_VELLUM_SDK_VERSION)
        endif()
        if(NOT _version)
            set(_version "(version not recorded)")
        endif()
        message(FATAL_ERROR
            "${context}: this Pulp SDK serves its editors from Vellum ${_version}, "
            "but that Vellum package was not found. Reinstall the Pulp SDK (it carries "
            "it under share/pulp/vellum-sdk) or put Vellum ${_version} on "
            "CMAKE_PREFIX_PATH; NO_EDITOR or UI none builds the plug-in without an editor.")
    endif()
endfunction()

function(_pulp_vellum_scripted_package context out_var)
    if(PULP_SDK_UI_FROM_VELLUM)
        _pulp_vellum_require_package("${context}")
    endif()
    if(TARGET Pulp::vellum-scripted)
        set(_scripted Pulp::vellum-scripted)
    elseif(TARGET pulp::vellum-scripted)
        set(_scripted pulp::vellum-scripted)
    else()
        message(FATAL_ERROR
            "${context}: UI_ENGINE vellum requires PULP_ENABLE_PULP_VELLUM=ON "
            "and a Vellum SDK with Vellum::MirrorView_script")
    endif()
    if(NOT TARGET pulp-vellum-scripted-package)
        add_library(pulp-vellum-scripted-package INTERFACE)
        target_link_libraries(pulp-vellum-scripted-package INTERFACE "${_scripted}")
        _pulp_vellum_runtime_libraries(_runtime_libraries Vellum::MirrorView_script)
        _pulp_vellum_runtime_data(_runtime_data)
        set_target_properties(pulp-vellum-scripted-package PROPERTIES
            PULP_EDITOR_FACTORY_FUNCTION "pulp::vellum::scripted_editor_factory"
            PULP_EDITOR_FACTORY_HEADER "pulp/vellum/scripted_editor.hpp"
            PULP_EDITOR_USES_VELLUM TRUE
            PULP_EDITOR_RUNTIME_LIBRARIES "${_runtime_libraries}"
            PULP_EDITOR_RUNTIME_DATA "${_runtime_data}"
            PULP_VELLUM_SCRIPTED_EDITOR TRUE)
    endif()
    set(${out_var} pulp-vellum-scripted-package PARENT_SCOPE)
endfunction()

# Build-time QuickJS bytecode for a scripted Vellum editor's UI script.
#
# Called by _pulp_apply_ui_script_definition for each target that embeds a
# UI_SCRIPT, when the UI provider is Vellum. It compiles the script to a bytecode
# blob during the build (Vellum's vellum_add_js_bytecode, against the same
# Vellum::MirrorView_script the product links) and adds a registrar that hands
# the blob to the script engine when the image loads, before any editor opens.
# The engine uses a blob only for the exact source (length and SHA-256) and
# engine build it was compiled from; a script that changed, or an engine built
# differently, compiles from source as before. The blob is a build output that
# depends on the script file, so it is regenerated whenever the script changes.
#
# PULP_VELLUM_EMBED_SCRIPT_BYTECODE (default ON) turns it off. Scripts below the
# engine's 2 KiB bytecode-cache floor are skipped.
option(PULP_VELLUM_EMBED_SCRIPT_BYTECODE
    "Embed build-time QuickJS bytecode for scripted Vellum editors' UI scripts" ON)

function(_pulp_vellum_embed_script_bytecode target ui_script_path)
    if(NOT PULP_VELLUM_EMBED_SCRIPT_BYTECODE OR NOT ui_script_path OR NOT EXISTS "${ui_script_path}")
        return()
    endif()
    if(NOT COMMAND vellum_add_js_bytecode OR NOT TARGET Vellum::MirrorView_script)
        return()
    endif()
    # One blob per distinct script: pulp_use_kit_ui can replace the script a
    # target was declared with, so the final selection is embedded in addition
    # to (not instead of) an earlier one; the unused blob costs only its size.
    get_property(_attached TARGET "${target}" PROPERTY _PULP_VELLUM_BYTECODE_SCRIPTS)
    if("${ui_script_path}" IN_LIST _attached)
        return()
    endif()
    file(SIZE "${ui_script_path}" _script_size)
    if(_script_size LESS 2048)
        # The size is read at configure time; a script edited across the floor
        # needs a reconfigure to gain or lose its blob.
        message(STATUS "pulp: ${target}: UI script is under 2 KiB, so no embedded "
                       "bytecode (the size is checked at configure time)")
        return()
    endif()
    list(LENGTH _attached _index)
    set(_suffix "")
    if(_index GREATER 0)
        set(_suffix "_${_index}")
    endif()
    get_filename_component(_script_name "${ui_script_path}" NAME)
    string(MAKE_C_IDENTIFIER "${_script_name}" _script_id)
    string(MAKE_C_IDENTIFIER "${target}" _target_id)
    set(_lib "${target}_vellum_bytecode${_suffix}")
    set(_namespace "pulp_vellum_bytecode_${_target_id}${_suffix}")
    vellum_add_js_bytecode("${_lib}"
        SOURCES "${ui_script_path}"
        NAMESPACE "${_namespace}"
        WIDGET_BRIDGE_SCRIPT)
    set(_registrar "${CMAKE_CURRENT_BINARY_DIR}/pulp_vellum_bytecode/${target}${_suffix}.cpp")
    file(GENERATE OUTPUT "${_registrar}" CONTENT
"// Generated by Pulp for ${target}: registers the build-time bytecode of its UI script.
#include \"${_lib}_data.hpp\"
#include <vellum/view/js_engine.hpp>

namespace {
[[maybe_unused]] const bool pulp_vellum_bytecode_registered = [] {
    ::vellum::view::register_embedded_script_bytecode(
        ::${_namespace}::${_script_id}_vjsbc, ::${_namespace}::${_script_id}_vjsbc_size);
    return true;
}();
}  // namespace
")
    target_sources("${target}" PRIVATE "${_registrar}")
    target_link_libraries("${target}" PRIVATE "${_lib}" Vellum::MirrorView_core)
    set_property(TARGET "${target}" APPEND PROPERTY _PULP_VELLUM_BYTECODE_SCRIPTS "${ui_script_path}")
    set_property(TARGET "${target}" PROPERTY PULP_VELLUM_BYTECODE_EMBEDDED TRUE)
endfunction()

# Built-in package for UI_ENGINE vellum without UI_SCRIPT: the generated
# parameter editor (pulp::vellum::AutoUi), which needs no script runtime.
function(_pulp_vellum_auto_ui_package context out_var)
    if(PULP_SDK_UI_FROM_VELLUM)
        _pulp_vellum_require_package("${context}")
    endif()
    if(TARGET Pulp::vellum)
        set(_vellum Pulp::vellum)
    elseif(TARGET pulp::vellum)
        set(_vellum pulp::vellum)
    else()
        message(FATAL_ERROR "${context}: UI_ENGINE vellum requires PULP_ENABLE_PULP_VELLUM=ON")
    endif()
    if(NOT TARGET pulp-vellum-auto-ui-package)
        add_library(pulp-vellum-auto-ui-package INTERFACE)
        target_link_libraries(pulp-vellum-auto-ui-package INTERFACE "${_vellum}")
        _pulp_vellum_runtime_libraries(_runtime_libraries Vellum::MirrorView_core)
        _pulp_vellum_runtime_data(_runtime_data)
        set_target_properties(pulp-vellum-auto-ui-package PROPERTIES
            PULP_EDITOR_FACTORY_FUNCTION "pulp::vellum::auto_ui_editor_factory"
            PULP_EDITOR_FACTORY_HEADER "pulp/vellum/auto_ui.hpp"
            PULP_EDITOR_USES_VELLUM TRUE
            PULP_EDITOR_RUNTIME_LIBRARIES "${_runtime_libraries}"
            PULP_EDITOR_RUNTIME_DATA "${_runtime_data}")
    endif()
    set(${out_var} pulp-vellum-auto-ui-package PARENT_SCOPE)
endfunction()
