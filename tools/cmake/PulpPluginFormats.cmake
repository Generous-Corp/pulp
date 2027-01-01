# PulpPluginFormats.cmake — per-format plugin packaging helpers.
#
# Plugin-format helpers shared by source builds and installed SDK consumers.
# Each `_pulp_add_<format>` function is called by `pulp_add_plugin()` (in
# PulpUtils.cmake) when the requested format is enabled. They handle
# bundle structure, manifest generation, code-signing entitlements, and
# format-specific install rules.
#
# Formats covered here:
#   _pulp_add_vst3   — VST3 bundle (.vst3 / .vst3.dll)
#   _pulp_add_clap   — CLAP bundle (.clap)
#   _pulp_add_lv2    — LV2 bundle (.lv2 directory)
#   _pulp_add_aax    — AAX bundle (optional, vendor SDK)
#   _pulp_add_au     — AU v2 component (.component)
#
# AUv3 (which has its own iOS extension shape) lives in PulpAuv3.cmake.
# Standalone + app targets live in PulpAppTargets.cmake.
#
# External consumers configure via `find_package(Pulp)` which loads
# PulpUtils.cmake; that file must `include()` this one transitively so the
# helpers are visible to user-side `pulp_add_plugin(... FORMATS vst3 clap)`
# calls.

if(NOT COMMAND pulp_make_bundle_relocatable)
    include("${CMAKE_CURRENT_LIST_DIR}/PulpBundleRelocatable.cmake")
endif()

# Consumers may keep format entry points under src/entry. Preserve the
# historical project-root lookup while allowing generated projects to use a
# conventional source layout.
function(_pulp_plugin_entry_path out_var filename)
    if(DEFINED PULP_PLUGIN_ENTRY_DIR AND EXISTS "${PULP_PLUGIN_ENTRY_DIR}/${filename}")
        set(${out_var} "${PULP_PLUGIN_ENTRY_DIR}/${filename}" PARENT_SCOPE)
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${filename}")
        set(${out_var} "${CMAKE_CURRENT_SOURCE_DIR}/${filename}" PARENT_SCOPE)
    else()
        set(${out_var} "" PARENT_SCOPE)
    endif()
endfunction()

# Plug-in modules are loaded by hosts through a handful of exported entry
# points, so everything a module does not reach from them is dead weight in the
# shipped binary. On Apple, optimized builds link with -dead_strip. The linker
# keeps everything reachable from an exported symbol, every static initializer
# (and what it reaches, so self-registering factories survive), Objective-C
# class and category metadata, and anything marked __attribute__((used)). Code
# reached ONLY by a runtime name lookup the linker cannot see -- dlsym() of a
# symbol that is not exported, or an Objective-C class looked up by name whose
# object file nothing references -- must be exported or marked used.
#
# Opt out for every plug-in with -DPULP_DEAD_STRIP_PLUGINS=OFF, or for one
# module by setting its PULP_DEAD_STRIP target property to OFF after
# pulp_add_plugin(), e.g.
#   set_target_properties(MyPlugin_VST3 PROPERTIES PULP_DEAD_STRIP OFF)
if(NOT DEFINED PULP_DEAD_STRIP_PLUGINS)
    set(PULP_DEAD_STRIP_PLUGINS ON CACHE BOOL
        "Link Apple plug-in modules with -dead_strip in non-Debug configurations")
endif()
function(_pulp_plugin_module_link_hygiene module_target)
    if(UNIX AND NOT APPLE AND NOT ANDROID)
        include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpLinkFontconfig.cmake")
        pulp_link_fontconfig_after_skia(${module_target})
    endif()
    if(APPLE)
        set_target_properties(${module_target} PROPERTIES
            PULP_DEAD_STRIP "${PULP_DEAD_STRIP_PLUGINS}")
        target_link_options(${module_target} PRIVATE
            "$<$<AND:$<NOT:$<CONFIG:Debug>>,$<BOOL:$<TARGET_PROPERTY:${module_target},PULP_DEAD_STRIP>>>:LINKER:-dead_strip>")
    endif()
endfunction()

# Post-build commands in this file run through the shell of whatever generator
# is in use, and a bundle path carries the user's PLUGIN_NAME verbatim — spaces,
# parentheses, apostrophes and all ("Spectr Freeze (dev)"). Every such command
# therefore passes VERBATIM and never relies on shell syntax: without VERBATIM
# CMake escapes a space but not a parenthesis, so the Ninja/Makefile link step
# that the command is appended to fails with a shell syntax error.
#
# A bundle's Contents/PkgInfo is written by copying a fixed file generated here
# rather than by `echo ... > path`, since a redirect is shell syntax that
# VERBATIM would quote into a literal argument. The file holds the package
# declaration plus a trailing newline, byte-identical to what `cmake -E echo`
# wrote before.
function(_pulp_bundle_pkginfo_file out_var declaration)
    set(_path "${CMAKE_BINARY_DIR}/pulp-bundle-pkginfo/${declaration}.pkginfo")
    string(REPLACE "?" "_" _path "${_path}")
    file(CONFIGURE OUTPUT "${_path}" CONTENT "${declaration}\n" @ONLY)
    set(${out_var} "${_path}" PARENT_SCOPE)
endfunction()

# Writes Contents/PkgInfo into the bundle of `module_target`, which lives at
# `bundle_dir`. A static module copies it after every link. A dev-shared module
# (PULP_DEV_SHARED_UI) gets it from a separate build edge that reruns only when
# the bundle lacks the file, so its relink costs only the link.
function(_pulp_bundle_write_pkginfo module_target pkginfo bundle_dir)
    get_filename_component(_bundle_name "${bundle_dir}" NAME)
    get_target_property(_dev_shared ${module_target} PULP_DEV_SHARED_UI)
    if(_dev_shared)
        set(_output "${bundle_dir}/Contents/PkgInfo")
        add_custom_command(OUTPUT "${_output}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${bundle_dir}/Contents"
            COMMAND ${CMAKE_COMMAND} -E copy "${pkginfo}" "${_output}"
            DEPENDS "${pkginfo}"
            COMMENT "Writing PkgInfo into ${_bundle_name} bundle"
            VERBATIM)
        add_custom_target(${module_target}_PkgInfo DEPENDS "${_output}")
        add_dependencies(${module_target} ${module_target}_PkgInfo)
    else()
        add_custom_command(TARGET ${module_target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy "${pkginfo}"
                "$<TARGET_BUNDLE_DIR:${module_target}>/Contents/PkgInfo"
            COMMENT "Writing PkgInfo into ${_bundle_name} bundle"
            VERBATIM)
    endif()
endfunction()

# An editor-less plug-in (pulp_add_plugin NO_EDITOR) links only the audio side
# of the format layer. It stages no GPU runtime because it links none; the
# staging assertion is satisfied explicitly so a missing call on an ordinary
# plug-in still fails.
function(_pulp_mark_editorless_runtime target)
    set_target_properties(${target} PROPERTIES
        PULP_RUNTIME_DEPENDENCIES_STAGED TRUE
        PULP_EDITORLESS_RUNTIME TRUE)
endfunction()

function(_pulp_add_vst3 target name bundle_id version manufacturer category)
    if(NOT _PULP_VST3_SDK_DIR OR NOT _PULP_VST3_SDK_TARGET)
        message(FATAL_ERROR "pulp_add_plugin(${target}): VST3 requested but the VST3 SDK is unavailable")
    endif()
    if(NOT PULP_${target}_VIEW_TARGET AND NOT PULP_${target}_NO_EDITOR)
        _pulp_refuse_view_editor_from_vellum("pulp_add_plugin(${target}) VST3")
        message(FATAL_ERROR "pulp_add_plugin(${target}): VST3 GUI targets require a Pulp view target")
    endif()

    # Platform entry point sources
    set(vst3_platform_src "")
    if(APPLE)
        list(APPEND vst3_platform_src
            ${_PULP_VST3_SDK_DIR}/public.sdk/source/main/macmain.cpp)
    elseif(WIN32)
        list(APPEND vst3_platform_src
            ${_PULP_VST3_SDK_DIR}/public.sdk/source/main/dllmain.cpp)
    elseif(UNIX)
        list(APPEND vst3_platform_src
            ${_PULP_VST3_SDK_DIR}/public.sdk/source/main/linuxmain.cpp)
    endif()

    # Find VST3 entry point. A multi-plugin bundle names its entry
    # `vst3_bundle_entry.cpp` (PULP_VST3_FACTORY_BEGIN/BUNDLE_CLASS×N/END) and
    # takes precedence; a single plugin uses `vst3_entry.cpp` (PULP_VST3_PLUGIN).
    # Both emit exactly one GetPluginFactory symbol, so the export list is
    # unchanged — the bundle's factory just enumerates N classes internally.
    set(vst3_entry "")
    _pulp_plugin_entry_path(vst3_entry vst3_bundle_entry.cpp)
    if(NOT vst3_entry)
        _pulp_plugin_entry_path(vst3_entry vst3_entry.cpp)
    endif()

    if(PULP_${target}_NO_EDITOR)
        set(_vst3_view_src ${_PULP_FORMAT_SOURCE_DIR}/vst3_no_editor.cpp)
    else()
        set(_vst3_view_src ${_PULP_FORMAT_SOURCE_DIR}/vst3_plug_view.cpp)
    endif()
    add_library(${target}_VST3 MODULE
        ${PULP_${target}_CORE_OBJECTS}
        ${vst3_entry}
        ${vst3_platform_src}
        ${_vst3_view_src}
        ${_PULP_VST3_SDK_DIR}/public.sdk/source/main/pluginfactory.cpp
        ${_PULP_VST3_SDK_DIR}/public.sdk/source/main/moduleinit.cpp
    )
    _pulp_plugin_module_link_hygiene(${target}_VST3)
    if(PULP_${target}_NO_EDITOR)
        target_link_libraries(${target}_VST3 PRIVATE
            ${target}_Core
            ${_PULP_FORMAT_CORE_TARGET}
            ${_PULP_VST3_SDK_TARGET}
        )
    else()
        target_link_libraries(${target}_VST3 PRIVATE
            ${target}_Core
            ${_PULP_FORMAT_TARGET}
            ${PULP_${target}_VIEW_TARGET}
            ${_PULP_VST3_SDK_TARGET}
        )
        target_compile_definitions(${target}_VST3 PRIVATE PULP_VST3_GUI=1)
        _pulp_apply_view_mac_objc_suffix(${target}_VST3)
        _pulp_dev_shared_ui_attach(${target} ${target}_VST3 _pulp_dev_shared)
    endif()
    _pulp_apply_ui_script_definition(${target}_VST3 "${PULP_${target}_UI_SCRIPT}")
    _pulp_apply_macho_exports(${target}_VST3 "${target}_VST3"
        "_bundleEntry"
        "_bundleExit"
        "_GetPluginFactory")
    _pulp_apply_elf_exports(${target}_VST3 "${target}_VST3"
        "GetPluginFactory"
        "ModuleEntry"
        "ModuleExit")
    target_include_directories(${target}_VST3 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

    # VST3 bundle structure
    set_target_properties(${target}_VST3 PROPERTIES
        BUNDLE TRUE
        BUNDLE_EXTENSION "vst3"
        OUTPUT_NAME "${name}"
        ARCHIVE_OUTPUT_NAME "${name}_vst3"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/VST3-import"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/VST3"
    )

    # CMake's BUNDLE property is Apple-only.  On Windows a MODULE target
    # otherwise lands as VST3/<name>.dll, while hosts and the VST3 spec expect
    # the portable bundle shape VST3/<name>.vst3/Contents/<arch>-win/<name>.vst3.
    # Keep the linker output in the existing staging directory (the control
    # shipping scanner and runtime staging use TARGET_FILE_DIR), then mirror
    # the completed module and the canonical runtime sidecars into the real
    # bundle.  The assembly command is registered after runtime staging below
    # so direct target builds cannot leave a bundle with sidecars only beside
    # the linker output.  copy_if_different keeps multi-config generators
    # deterministic.
    if(WIN32)
        include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpWindowsTargetArch.cmake")
        pulp_windows_target_arch(_pulp_vst3_windows_arch)
        set(_pulp_vst3_windows_bundle
            "${CMAKE_BINARY_DIR}/VST3/${name}.vst3")
        set(_pulp_vst3_windows_contents
            "${_pulp_vst3_windows_bundle}/Contents/${_pulp_vst3_windows_arch}")
    endif()

    # Linux: the VST3 SDK's layout is <name>.vst3/Contents/<machine>-linux/<name>.so,
    # where <machine> is what `uname -m` reports (the loader builds the path
    # from it). The linker output stays where it is, for the same staging
    # reasons as on Windows, and the assembled bundle is what a host scans.
    if(UNIX AND NOT APPLE AND NOT ANDROID)
        execute_process(
            COMMAND uname -m
            OUTPUT_VARIABLE _pulp_vst3_linux_machine
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        if(NOT _pulp_vst3_linux_machine)
            message(FATAL_ERROR "Unable to determine the Linux VST3 bundle architecture with uname -m")
        endif()
        set(_pulp_vst3_linux_bundle "${CMAKE_BINARY_DIR}/VST3/${name}.vst3")
        set(_pulp_vst3_linux_contents
            "${_pulp_vst3_linux_bundle}/Contents/${_pulp_vst3_linux_machine}-linux")
    endif()

    # Info.plist: use custom if available, otherwise generate from template
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.vst3")
        set_target_properties(${target}_VST3 PROPERTIES
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.vst3")
    elseif(EXISTS "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpInfoPlist.vst3.in")
        set(PULP_PLUGIN_NAME "${name}")
        set(PULP_BUNDLE_ID "${bundle_id}")
        set(PULP_VERSION "${version}")
        set(PULP_MACOS_DEPLOYMENT_TARGET "${CMAKE_OSX_DEPLOYMENT_TARGET}")
        configure_file(
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpInfoPlist.vst3.in"
            "${CMAKE_CURRENT_BINARY_DIR}/${target}_Info.plist.vst3"
            @ONLY)
        set_target_properties(${target}_VST3 PROPERTIES
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/${target}_Info.plist.vst3")
    endif()

    # Write PkgInfo so Finder treats the .vst3 as an opaque bundle (not a folder)
    if(APPLE)
        _pulp_bundle_pkginfo_file(_pkginfo "BNDL????")
        _pulp_bundle_write_pkginfo(${target}_VST3 "${_pkginfo}"
            "${CMAKE_BINARY_DIR}/VST3/${name}.vst3")
    endif()
    # Copy moduleinfo.json if available.
    #
    # It belongs in Contents/Resources/, not Contents/. That is where the VST3
    # spec puts it and where shipping plugins carry it — and on macOS the
    # difference is not cosmetic: a loose non-code file directly under
    # Contents/ makes codesign treat it as an unsigned nested code object, so
    # signing the bundle fails outright with
    #
    #   code object is not signed at all
    #   In subcomponent: .../Contents/moduleinfo.json
    #
    # An unsignable bundle cannot be notarized and therefore cannot ship, and
    # nothing catches it until packaging: the plugin builds, loads, and passes
    # validation happily unsigned.
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/moduleinfo.json")
        add_custom_command(TARGET ${target}_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "${CMAKE_BINARY_DIR}/VST3/${name}.vst3/Contents/Resources"
            COMMAND ${CMAKE_COMMAND} -E copy
                "${CMAKE_CURRENT_SOURCE_DIR}/moduleinfo.json"
                "${CMAKE_BINARY_DIR}/VST3/${name}.vst3/Contents/Resources/moduleinfo.json"
            COMMENT "Copying moduleinfo.json into ${name}.vst3 bundle"
            VERBATIM
        )
    endif()

    # Runtime sidecars: the wgpu runtime, the Apple @loader_path rpath, and
    # Skia's icudtl.dat on Windows. Unguarded on purpose —
    # pulp_stage_runtime_dependencies() is defined in both the source and
    # installed-SDK builds, and the old `if(COMMAND ...)` guard is what let
    # a missing definition silently skip staging entirely.
    if(PULP_${target}_NO_EDITOR)
        _pulp_mark_editorless_runtime(${target}_VST3)
        _pulp_stage_ui_package_runtime(${target} ${target}_VST3)
    else()
        pulp_stage_runtime_dependencies(${target}_VST3)
    endif()
    _pulp_check_format_bundle(${target}_VST3)

    if(WIN32)
        # Copy exactly the files declared by the shared staging helper.  Do
        # not mirror the whole linker directory: it also contains imports and
        # diagnostic outputs that are not part of a portable VST3 bundle.
        add_custom_command(TARGET ${target}_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "${_pulp_vst3_windows_contents}"
            # A reused build directory can contain sidecars from a previous
            # editor/provider configuration.  Remove the managed runtime set
            # before assembling the new bundle so build-info and contents
            # cannot disagree after switching to NO_EDITOR or another GPU
            # provider.
            COMMAND ${CMAKE_COMMAND} -E rm -f
                "${_pulp_vst3_windows_contents}/wgpu_native.dll"
                "${_pulp_vst3_windows_contents}/libwgpu_native.dll"
                "${_pulp_vst3_windows_contents}/icudtl.dat"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:${target}_VST3>"
                "${_pulp_vst3_windows_contents}/${name}.vst3"
            COMMENT "Assembling Windows VST3 bundle ${name}.vst3"
            VERBATIM)
        # NO_EDITOR targets intentionally skip runtime staging because they
        # link only the format core.  Their bundle still needs the module,
        # but it must not copy the editor-only sidecars (for example
        # icudtl.dat), which do not exist beside the target.
        if(NOT PULP_${target}_NO_EDITOR)
            pulp_expected_runtime_dependencies(_pulp_vst3_runtime_files)
            foreach(_pulp_vst3_runtime_file IN LISTS _pulp_vst3_runtime_files)
                add_custom_command(TARGET ${target}_VST3 POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "$<TARGET_FILE_DIR:${target}_VST3>/${_pulp_vst3_runtime_file}"
                        "${_pulp_vst3_windows_contents}/${_pulp_vst3_runtime_file}"
                    COMMENT "Copying ${_pulp_vst3_runtime_file} into ${name}.vst3"
                    VERBATIM)
            endforeach()
            unset(_pulp_vst3_runtime_file)
        endif()
        _pulp_copy_ui_package_runtime(${target}_VST3 "${_pulp_vst3_windows_contents}")
    endif()
    if(UNIX AND NOT APPLE AND NOT ANDROID)
        add_custom_command(TARGET ${target}_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "${_pulp_vst3_linux_contents}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:${target}_VST3>"
                "${_pulp_vst3_linux_contents}/${name}.so"
            COMMENT "Assembling Linux VST3 bundle ${name}.vst3"
            VERBATIM)
        # An editor-less target stages no sidecars. Otherwise the runtime files
        # the shared helper stages beside the module go beside it in the bundle
        # too, where the module's $ORIGIN rpath finds them.
        if(NOT PULP_${target}_NO_EDITOR)
            pulp_expected_runtime_dependencies(_pulp_vst3_runtime_files)
            foreach(_pulp_vst3_runtime_file IN LISTS _pulp_vst3_runtime_files)
                add_custom_command(TARGET ${target}_VST3 POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "$<TARGET_FILE_DIR:${target}_VST3>/${_pulp_vst3_runtime_file}"
                        "${_pulp_vst3_linux_contents}/${_pulp_vst3_runtime_file}"
                    COMMENT "Copying ${_pulp_vst3_runtime_file} into ${name}.vst3"
                    VERBATIM)
            endforeach()
            unset(_pulp_vst3_runtime_file)
        endif()
        _pulp_copy_ui_package_runtime(${target}_VST3 "${_pulp_vst3_linux_contents}")
    endif()
    pulp_assert_runtime_dependencies_staged(${target}_VST3)
    # Attach build-info only after runtime staging has marked the target.  The
    # manifest generator reads PULP_RUNTIME_DEPENDENCIES_STAGED to declare
    # bundled sidecars; doing this earlier silently omitted wgpu_native.dll
    # from otherwise correctly assembled Windows VST3 metadata.
    _pulp_attach_plugin_runtime_manifest(${target} ${target}_VST3)
    _pulp_attach_control_shipping(${target} ${target}_VST3 VST3)
endfunction()

# ── Internal: CLAP target ───────────────────────────────────────────────
function(_pulp_add_clap target name bundle_id version manufacturer category)
    if(NOT _PULP_CLAP_TARGET)
        message(FATAL_ERROR "pulp_add_plugin(${target}): CLAP requested but the CLAP SDK is unavailable")
    endif()
    if(NOT PULP_${target}_VIEW_TARGET AND NOT PULP_${target}_NO_EDITOR)
        _pulp_refuse_view_editor_from_vellum("pulp_add_plugin(${target}) CLAP")
        message(FATAL_ERROR "pulp_add_plugin(${target}): CLAP GUI targets require Pulp::view")
    endif()

    # Find CLAP entry point. A multi-plugin bundle names its entry
    # `clap_bundle_entry.cpp` (N × PULP_CLAP_BUNDLE_PLUGIN + one
    # PULP_CLAP_BUNDLE_ENTRY) and takes precedence; a single plugin uses
    # `clap_entry.cpp` (PULP_CLAP_PLUGIN). Both emit exactly one clap_entry
    # symbol — the bundle's factory enumerates N plugins internally.
    set(clap_entry "")
    _pulp_plugin_entry_path(clap_entry clap_bundle_entry.cpp)
    if(NOT clap_entry)
        _pulp_plugin_entry_path(clap_entry clap_entry.cpp)
    endif()

    add_library(${target}_CLAP MODULE
        ${PULP_${target}_CORE_OBJECTS}
        ${clap_entry}
    )
    _pulp_plugin_module_link_hygiene(${target}_CLAP)
    if(PULP_${target}_NO_EDITOR)
        # The view-free adapter: PULP_CLAP_GUI stays undefined here and in it.
        target_link_libraries(${target}_CLAP PRIVATE
            ${target}_Core
            ${_PULP_FORMAT_CLAP_CORE_TARGET}
            ${_PULP_FORMAT_CORE_TARGET}
            ${_PULP_CLAP_TARGET}
        )
    else()
        target_link_libraries(${target}_CLAP PRIVATE
            ${target}_Core
            ${_PULP_FORMAT_TARGET}
            ${PULP_${target}_VIEW_TARGET}
            ${_PULP_CLAP_TARGET}
        )
        target_compile_definitions(${target}_CLAP PRIVATE PULP_CLAP_GUI=1)
        _pulp_apply_view_mac_objc_suffix(${target}_CLAP)
        _pulp_dev_shared_ui_attach(${target} ${target}_CLAP _pulp_dev_shared)
    endif()
    # Opt-in test-automation CLAP extensions (pulp.editor-automation/1 and /2);
    # the forwarders are compiled out of the plug-in unless the consumer turns
    # this on, and `pulp ship` refuses to distribute a plug-in that has them.
    if(PULP_EDITOR_AUTOMATION_EXTENSION)
        target_compile_definitions(${target}_CLAP PRIVATE PULP_EDITOR_AUTOMATION_EXTENSION=1)
        get_property(_pulp_automation_warned GLOBAL PROPERTY PULP_EDITOR_AUTOMATION_WARNED)
        if(NOT _pulp_automation_warned)
            set_property(GLOBAL PROPERTY PULP_EDITOR_AUTOMATION_WARNED TRUE)
            message(WARNING "PULP_EDITOR_AUTOMATION_EXTENSION is ON: CLAP plug-ins from this "
                "build expose pulp.editor-automation/1 and /2, a test seam any host process "
                "can drive. `pulp ship` refuses to distribute them; reconfigure with it OFF "
                "for a shippable build.")
        endif()
    endif()
    _pulp_apply_ui_script_definition(${target}_CLAP "${PULP_${target}_UI_SCRIPT}")
    _pulp_apply_macho_exports(${target}_CLAP "${target}_CLAP"
        "_clap_entry")
    _pulp_apply_elf_exports(${target}_CLAP "${target}_CLAP"
        "clap_entry")
    target_include_directories(${target}_CLAP PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

    set_target_properties(${target}_CLAP PROPERTIES
        OUTPUT_NAME "${name}"
        ARCHIVE_OUTPUT_NAME "${name}_clap"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/CLAP-import"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/CLAP"
        PREFIX ""
        SUFFIX ".clap"
    )

    if(APPLE)
        set_target_properties(${target}_CLAP PROPERTIES
            BUNDLE TRUE
            BUNDLE_EXTENSION "clap"
        )

        # Without an explicit plist CMake emits its default, which leaves
        # CFBundleIdentifier, CFBundleName and CFBundleShortVersionString EMPTY
        # and stamps CFBundlePackageType as APPL rather than BNDL. codesign then
        # falls back to a synthesised `<name>-<hash>` identifier — tolerable for
        # adhoc, but a Developer ID signature and notarisation want a real
        # bundle id, and the signed artifact is otherwise unidentifiable. Same
        # shape as the VST3 and AU paths above.
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.clap")
            set_target_properties(${target}_CLAP PROPERTIES
                MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.clap")
        elseif(EXISTS "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpInfoPlist.clap.in")
            set(PULP_PLUGIN_NAME "${name}")
            set(PULP_BUNDLE_ID "${bundle_id}")
            set(PULP_VERSION "${version}")
            set(PULP_MACOS_DEPLOYMENT_TARGET "${CMAKE_OSX_DEPLOYMENT_TARGET}")
            configure_file(
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpInfoPlist.clap.in"
                "${CMAKE_CURRENT_BINARY_DIR}/${target}_Info.plist.clap"
                @ONLY)
            set_target_properties(${target}_CLAP PROPERTIES
                MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/${target}_Info.plist.clap")
        endif()

        # Write PkgInfo so Finder treats the .clap as an opaque bundle (not a
        # folder). The VST3 and AU paths above have always done this; CLAP did
        # not, and the difference is visible: a Pulp-built .clap reports
        # kMDItemContentType `public.folder` while the .vst3 from the same
        # build reports `com.apple.generic-bundle`. `.vst3` and `.component`
        # are extensions Launch Services already knows, so they survive the
        # omission better than `.clap`, which it does not know at all --
        # leaving the package declaration as the only signal. A bundle that
        # reads as a folder can be browsed into and dragged apart in Finder,
        # and never renders a bundle icon.
        _pulp_bundle_pkginfo_file(_pkginfo "BNDL????")
        _pulp_bundle_write_pkginfo(${target}_CLAP "${_pkginfo}"
            "${CMAKE_BINARY_DIR}/CLAP/${name}.clap")
    endif()

    # Runtime sidecars: the wgpu runtime, the Apple @loader_path rpath, and
    # Skia's icudtl.dat on Windows. Unguarded on purpose —
    # pulp_stage_runtime_dependencies() is defined in both the source and
    # installed-SDK builds, and the old `if(COMMAND ...)` guard is what let
    # a missing definition silently skip staging entirely.
    if(PULP_${target}_NO_EDITOR)
        _pulp_mark_editorless_runtime(${target}_CLAP)
        _pulp_stage_ui_package_runtime(${target} ${target}_CLAP)
    else()
        pulp_stage_runtime_dependencies(${target}_CLAP)
    endif()
    pulp_assert_runtime_dependencies_staged(${target}_CLAP)
    _pulp_check_format_bundle(${target}_CLAP)
    _pulp_attach_plugin_runtime_manifest(${target} ${target}_CLAP)
    _pulp_attach_control_shipping(${target} ${target}_CLAP CLAP)
endfunction()

# ── Internal: LV2 target ───────────────────────────────────────────────
function(_pulp_add_lv2 target name bundle_id version manufacturer category)
    if(NOT _PULP_LV2_TARGET)
        message(FATAL_ERROR "pulp_add_plugin(${target}): LV2 requested but LV2 headers are unavailable")
    endif()

    # Find LV2 entry point (convention: lv2_entry.cpp in source dir)
    set(lv2_entry "")
    _pulp_plugin_entry_path(lv2_entry lv2_entry.cpp)

    add_library(${target}_LV2 MODULE
        ${PULP_${target}_CORE_OBJECTS}
        ${lv2_entry}
    )
    _pulp_plugin_module_link_hygiene(${target}_LV2)
    if(PULP_${target}_NO_EDITOR)
        target_link_libraries(${target}_LV2 PRIVATE
            ${target}_Core
            ${_PULP_FORMAT_CORE_TARGET}
            ${_PULP_LV2_TARGET}
        )
    else()
        target_link_libraries(${target}_LV2 PRIVATE
            ${target}_Core
            ${_PULP_FORMAT_TARGET}
            ${PULP_${target}_VIEW_TARGET}
            ${_PULP_LV2_TARGET}
        )
    endif()
    target_include_directories(${target}_LV2 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    # lv2_descriptor is the host entry point; pulp-lv2-ttlgen dlopens the
    # module and calls pulp_lv2_write_bundle_ttl to describe it.
    _pulp_apply_elf_exports(${target}_LV2 "${target}_LV2"
        "lv2_descriptor"
        "pulp_lv2_write_bundle_ttl")

    # LV2 bundles: <name>.lv2/ directory containing the .so and .ttl files
    set_target_properties(${target}_LV2 PROPERTIES
        OUTPUT_NAME "${name}"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/LV2/${name}.lv2"
        PREFIX ""
    )

    # Runtime sidecars: editorless LV2 modules link only the audio adapter and
    # therefore need no renderer runtime; editor-enabled modules must stage the
    # same runtime dependencies as the other hosted formats. Keep this call
    # before the manifest/control shipping hooks so every LV2 bundle follows
    # the same configure-time assertion and post-build staging path.
    if(PULP_${target}_NO_EDITOR)
        _pulp_mark_editorless_runtime(${target}_LV2)
        _pulp_stage_ui_package_runtime(${target} ${target}_LV2)
    else()
        pulp_stage_runtime_dependencies(${target}_LV2)
    endif()
    pulp_assert_runtime_dependencies_staged(${target}_LV2)
    _pulp_check_format_bundle(${target}_LV2 BINARY_ONLY)
    _pulp_attach_plugin_runtime_manifest(${target} ${target}_LV2)
    _pulp_attach_control_shipping(${target} ${target}_LV2 LV2)

    # A host discovers a plugin by reading manifest.ttl out of the bundle, so a
    # bundle carrying only the shared object is not a plugin -- nothing finds
    # it, and nothing reports that. The comment above has described this
    # directory as containing .ttl files since it was written; this is what
    # makes that true.
    #
    # The description comes from the module, not from CMake: the port layout is
    # the plugin descriptor's and the control ports are its parameters', so
    # guessing them here would be a second source of truth for a wire format
    # the host and the adapter must agree on exactly. pulp-lv2-ttlgen dlopens
    # the module that was just built and asks it.
    if(TARGET pulp-lv2-ttlgen)
        add_custom_command(TARGET ${target}_LV2 POST_BUILD
            COMMAND pulp-lv2-ttlgen
                "$<TARGET_FILE:${target}_LV2>"
                "$<TARGET_FILE_DIR:${target}_LV2>"
                "$<TARGET_FILE_NAME:${target}_LV2>"
            COMMENT "Describing ${name}.lv2 for host discovery (manifest.ttl)"
            VERBATIM
        )
    else()
        # Cross-compiling, or a consumer build where the driver was not
        # configured. Say so: a bundle without a manifest looks identical to a
        # working one until a host silently fails to list it.
        message(WARNING
            "pulp_add_plugin(${target}): LV2 bundle will carry no manifest.ttl because "
            "pulp-lv2-ttlgen is unavailable (cross-compiling?). No host can discover it.")
    endif()
endfunction()

# ── Internal: AAX target ────────────────────────────────────────────────
function(_pulp_add_aax target name bundle_id version manufacturer category manufacturer_code product_code native_code headless)
    if(NOT APPLE AND NOT WIN32)
        return()
    endif()

    if(NOT PULP_HAS_AAX)
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): AAX requested but PULP_HAS_AAX is false. "
            "Configure with -DPULP_ENABLE_AAX=ON and an out-of-tree PULP_AAX_SDK_DIR.")
    endif()

    pulp_ensure_aax_sdk_targets()

    _pulp_plugin_entry_path(aax_entry aax_entry.cpp)
    if(NOT aax_entry)
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): AAX requested but no aax_entry.cpp was found "
            "in ${CMAKE_CURRENT_SOURCE_DIR}")
    endif()

    add_library(${target}_AAX MODULE
        ${PULP_${target}_CORE_OBJECTS}
        ${aax_entry}
        ${_PULP_FORMAT_SOURCE_DIR}/aax_runtime.cpp
        ${_PULP_FORMAT_SOURCE_DIR}/aax_midi_node.cpp
        $<TARGET_OBJECTS:pulp-aax-export>
    )
    _pulp_plugin_module_link_hygiene(${target}_AAX)
    if(APPLE AND NOT headless)
        target_sources(${target}_AAX PRIVATE
            ${_PULP_FORMAT_SOURCE_DIR}/aax_native_view_mac.mm)
    endif()
    if(NOT headless)
        target_sources(${target}_AAX PRIVATE ${_PULP_FORMAT_SOURCE_DIR}/aax_effect_gui.cpp)
    endif()
    # In an SDK that serves its UI from Vellum the editor glue builds against
    # the UI-free format core (PULP_FORMAT_LEGACY_VIEW=0), which compiles out
    # its create_view() half and keeps the contract editor that
    # Processor::editor_factory() and a UI package open.
    set(_pulp_aax_contract_only FALSE)
    if(NOT headless AND PULP_${target}_NO_EDITOR AND _PULP_UI_PROVIDER STREQUAL "vellum")
        set(_pulp_aax_contract_only TRUE)
    endif()
    if(headless OR _pulp_aax_contract_only)
        # The consumer-resolved name: an installed SDK exports Pulp::format-core
        # and may not define the source tree's lowercase alias.
        target_link_libraries(${target}_AAX PRIVATE ${_PULP_FORMAT_CORE_TARGET})
    else()
        target_link_libraries(${target}_AAX PRIVATE ${_PULP_FORMAT_TARGET})
    endif()
    target_link_libraries(${target}_AAX PRIVATE pulp-aax-library)
    target_link_libraries(${target}_AAX PRIVATE ${target}_Core)
    if(NOT headless AND NOT _pulp_aax_contract_only)
        target_link_libraries(${target}_AAX PRIVATE ${PULP_${target}_VIEW_TARGET})
    endif()
    # The embedded UI script serves Pulp's scripted editor and Vellum's alike.
    if(NOT headless)
        _pulp_apply_ui_script_definition(${target}_AAX "${PULP_${target}_UI_SCRIPT}")
    endif()
    target_include_directories(${target}_AAX PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(${target}_AAX PRIVATE
        PULP_AAX=1
        PULP_MANUFACTURER_CODE="${manufacturer_code}"
        PULP_AAX_PRODUCT_CODE="${product_code}"
        PULP_AAX_NATIVE_CODE="${native_code}"
    )
    if(headless)
        target_compile_definitions(${target}_AAX PRIVATE PULP_AAX_HEADLESS=1)
    endif()
    set_target_properties(${target}_AAX PROPERTIES
        OUTPUT_NAME "${name}"
        PREFIX ""
    )

    if(APPLE)
        set(PULP_PLUGIN_NAME "${name}")
        set(PULP_BUNDLE_ID "${bundle_id}")
        set(PULP_VERSION "${version}")
        configure_file(
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpInfoPlist.aax.in"
            "${CMAKE_CURRENT_BINARY_DIR}/${target}_Info.plist.aax"
            @ONLY
        )
        set_target_properties(${target}_AAX PROPERTIES
            BUNDLE TRUE
            BUNDLE_EXTENSION "aaxplugin"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AAX"
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/${target}_Info.plist.aax"
        )
        _pulp_bundle_pkginfo_file(_pkginfo "TDMwPTul")
        add_custom_command(TARGET ${target}_AAX POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy "${_pkginfo}"
                "$<TARGET_BUNDLE_DIR:${target}_AAX>/Contents/PkgInfo"
            COMMENT "Writing PkgInfo into ${name}.aaxplugin bundle"
            VERBATIM
        )
    else()
        set_target_properties(${target}_AAX PROPERTIES
            SUFFIX ".aaxplugin"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AAX/${name}.aaxplugin/Contents/x64"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AAX/${name}.aaxplugin/Contents/x64"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AAX-import"
        )
    endif()

    # Runtime sidecars: the wgpu runtime, the Apple @loader_path rpath, and
    # Skia's icudtl.dat on Windows. Unguarded on purpose —
    # pulp_stage_runtime_dependencies() is defined in both the source and
    # installed-SDK builds, and the old `if(COMMAND ...)` guard is what let
    # a missing definition silently skip staging entirely.
    # The contract-only glue links no Pulp GPU runtime; the UI package's own
    # libraries are staged beside it instead.
    if(_pulp_aax_contract_only)
        _pulp_mark_editorless_runtime(${target}_AAX)
        _pulp_stage_ui_package_runtime(${target} ${target}_AAX)
    elseif(NOT headless)
        pulp_stage_runtime_dependencies(${target}_AAX)
        pulp_assert_runtime_dependencies_staged(${target}_AAX)
    endif()
    _pulp_check_format_bundle(${target}_AAX)
    _pulp_attach_plugin_runtime_manifest(${target} ${target}_AAX)
    _pulp_attach_control_shipping(${target} ${target}_AAX AAX)
endfunction()

# ── Internal: AU v2 target ──────────────────────────────────────────────
function(_pulp_add_au target name bundle_id version manufacturer category plugin_code manufacturer_code accepts_midi display_name)
    if(NOT _PULP_AUSDK_TARGET)
        message(FATAL_ERROR "pulp_add_plugin(${target}): AU requested but AudioUnitSDK is unavailable")
    endif()
    if(NOT PULP_${target}_VIEW_TARGET AND NOT PULP_${target}_NO_EDITOR)
        _pulp_refuse_view_editor_from_vellum("pulp_add_plugin(${target}) AU")
        message(FATAL_ERROR "pulp_add_plugin(${target}): AU GUI targets require Pulp::view")
    endif()

    # Find AU entry point (convention: au_v2_entry.cpp in source dir)
    _pulp_plugin_entry_path(au_entry au_v2_entry.cpp)

    if(PULP_${target}_NO_EDITOR)
        # No Pulp view editor: without PULP_AU_GUI there is no ViewBridge
        # Cocoa view factory. A plug-in that declares UI <package> gets the
        # view-free contract factory (au_v2_contract_view.mm) instead, which
        # serves the package's editor; any other editor-less AU reports no
        # kAudioUnitProperty_CocoaUI, so hosts show their generic editor. In an
        # SDK whose UI is Vellum a plug-in with no editor keyword gets the
        # contract factory too: its editor is Processor::editor_factory()'s.
        set(_pulp_au_contract_view "")
        if(PULP_${target}_UI_PACKAGE OR PULP_${target}_EDITOR_FROM_FACTORY)
            set(_pulp_au_contract_view ${_PULP_FORMAT_SOURCE_DIR}/au_v2_contract_view.mm)
        endif()
        add_library(${target}_AU MODULE
            ${PULP_${target}_CORE_OBJECTS}
            ${au_entry}
            ${_pulp_au_contract_view}
        )
        _pulp_plugin_module_link_hygiene(${target}_AU)
        target_link_libraries(${target}_AU PRIVATE
            ${target}_Core
            ${_PULP_FORMAT_CORE_TARGET}
            ${_PULP_AUSDK_TARGET}
            "-framework AudioToolbox"
            "-framework CoreFoundation"
            "-framework CoreAudio"
        )
        if(_pulp_au_contract_view)
            target_link_libraries(${target}_AU PRIVATE "-framework Cocoa")
        endif()
    else()
        add_library(${target}_AU MODULE
            ${PULP_${target}_CORE_OBJECTS}
            ${au_entry}
            ${_PULP_FORMAT_SOURCE_DIR}/au_v2_cocoa_view.mm
        )
        _pulp_plugin_module_link_hygiene(${target}_AU)
        target_link_libraries(${target}_AU PRIVATE
            ${target}_Core
            ${_PULP_FORMAT_TARGET}
            ${PULP_${target}_VIEW_TARGET}
            ${_PULP_AUSDK_TARGET}
            "-framework AudioToolbox"
            "-framework CoreFoundation"
            "-framework CoreAudio"
            "-framework Cocoa"
        )
        _pulp_dev_shared_ui_attach(${target} ${target}_AU _pulp_dev_shared)
    endif()
    # Per-plugin-unique Cocoa view factory class name. ObjC class names are
    # process-global, so two Pulp AU components in one host would otherwise
    # collide on a fixed `PulpAUCocoaViewFactory`. Derive a unique name from
    # the manufacturer + plugin 4ccs (sanitized to a valid identifier). The
    # @interface/@implementation in au_v2_cocoa_view.mm and the class name
    # returned in AudioUnitCocoaViewInfo both use this define.
    set(_pulp_au_cocoa_class_suffix "${manufacturer_code}_${plugin_code}")
    string(REGEX REPLACE "[^A-Za-z0-9_]" "_" _pulp_au_cocoa_class_suffix
        "${_pulp_au_cocoa_class_suffix}")
    if(PULP_${target}_NO_EDITOR AND (PULP_${target}_UI_PACKAGE OR PULP_${target}_EDITOR_FROM_FACTORY))
        target_compile_definitions(${target}_AU PRIVATE
            PULP_AU_CONTRACT_VIEW_FACTORY_CLASS=PulpAUContractViewFactory_${_pulp_au_cocoa_class_suffix}
            PULP_AU_CONTRACT_HOST_VIEW_CLASS=PulpAUContractHostView_${_pulp_au_cocoa_class_suffix})
        _pulp_apply_macho_exports(${target}_AU "${target}_AU"
            "_${target}AUFactory"
            "_OBJC_CLASS_$_PulpAUContractViewFactory_${_pulp_au_cocoa_class_suffix}"
            "_OBJC_METACLASS_$_PulpAUContractViewFactory_${_pulp_au_cocoa_class_suffix}")
    elseif(PULP_${target}_NO_EDITOR)
        _pulp_apply_macho_exports(${target}_AU "${target}_AU"
            "_${target}AUFactory")
    else()
        target_compile_definitions(${target}_AU PRIVATE
            PULP_AU_GUI=1
            PULP_AU_COCOA_VIEW_CLASS=PulpAUCocoaViewFactory_${_pulp_au_cocoa_class_suffix})
        _pulp_apply_view_mac_objc_suffix(${target}_AU)
        _pulp_apply_macho_exports(${target}_AU "${target}_AU"
            "_${target}AUFactory"
            "_OBJC_CLASS_$_PulpAUCocoaViewFactory_${_pulp_au_cocoa_class_suffix}"
            "_OBJC_METACLASS_$_PulpAUCocoaViewFactory_${_pulp_au_cocoa_class_suffix}")
    endif()
    # AudioUnitSDK 1.4 headers use std::expected (C++23). CMAKE_CXX_STANDARD=20
    # at the repo root is authoritative under CMake 3.24's policy — target
    # compile_features are ignored when a lower CXX_STANDARD is already set.
    # Pin the per-target property AND the feature (PUBLIC so loaders linking
    # this target also inherit).
    set_target_properties(${target}_AU PROPERTIES CXX_STANDARD 23)
    target_compile_features(${target}_AU PUBLIC cxx_std_23)
    _pulp_apply_ui_script_definition(${target}_AU "${PULP_${target}_UI_SCRIPT}")
    target_include_directories(${target}_AU PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

    # AudioUnitSDK 1.4 headers (`AUUtility.h`) use `std::expected` /
    # `std::unexpected` (C++23). The host pulp-format static lib already
    # marks `cxx_std_23` PUBLIC so downstream C++ TUs inherit it, but
    # per-plugin `.mm` sources added directly to ${target}_AU compile with
    # that target's own CXX_STANDARD. Apple clang's Objective-C++ mode
    # only exposes <expected> at -std=c++23, so pin it explicitly here
    # (same rationale as core/format/CMakeLists.txt L76).
    set_target_properties(${target}_AU PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED ON
        OBJCXX_STANDARD 23
        OBJCXX_STANDARD_REQUIRED ON
        BUNDLE TRUE
        BUNDLE_EXTENSION "component"
        OUTPUT_NAME "${name}"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AU"
    )

    # Info.plist: use custom if available, otherwise generate from template
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.au")
        if(NOT PULP_${target}_AU_SANDBOX_DECLARATION MATCHES "^(safe)?$")
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): the AU v2 sandbox declaration cannot "
                "be written into your own Info.plist.au. State it there and pass "
                "AU_SANDBOX_DECLARATION safe, or remove the file so Pulp "
                "generates the plist.")
        endif()
        set_target_properties(${target}_AU PROPERTIES
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.au")
    elseif(EXISTS "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpInfoPlist.au.in")
        set(PULP_PLUGIN_NAME "${name}")
        set(PULP_BUNDLE_ID "${bundle_id}")
        set(PULP_VERSION "${version}")
        set(PULP_MANUFACTURER "${manufacturer}")
        # The display name lands inside an XML <string>; escape & first.
        set(_pulp_au_display_xml "${display_name}")
        string(REPLACE "&" "&amp;" _pulp_au_display_xml "${_pulp_au_display_xml}")
        string(REPLACE "<" "&lt;" _pulp_au_display_xml "${_pulp_au_display_xml}")
        string(REPLACE ">" "&gt;" _pulp_au_display_xml "${_pulp_au_display_xml}")
        set(PULP_AU_DISPLAY_NAME "${_pulp_au_display_xml}")
        set(PULP_MACOS_DEPLOYMENT_TARGET "${CMAKE_OSX_DEPLOYMENT_TARGET}")
        set(PULP_MANUFACTURER_CODE "${manufacturer_code}")
        set(PULP_PLUGIN_CODE "${plugin_code}")
        _pulp_metadata_resolve_au(_pulp_au_meta
            "pulp_add_plugin(${target}) AU"
            "${category}" "${accepts_midi}" "${version}"
            "${plugin_code}" "${manufacturer_code}")
        set(PULP_AU_TYPE "${_pulp_au_meta_TYPE}")
        _pulp_metadata_claim_au_component("${target}"
            "pulp_add_plugin(${target}) AU"
            "${PULP_AU_TYPE}" "${plugin_code}" "${manufacturer_code}")
        # Factory function name follows the AUSDK_COMPONENT_ENTRY convention
        set(PULP_AU_FACTORY_NAME "${target}AUFactory")
        set(PULP_AU_VERSION_INT "${_pulp_au_meta_VERSION_INT}")
        _pulp_permissions_template(${target} au
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpInfoPlist.au.in" _pulp_au_template)
        configure_file(
            "${_pulp_au_template}"
            "${CMAKE_CURRENT_BINARY_DIR}/${target}_Info.plist.au"
            @ONLY)
        set_target_properties(${target}_AU PROPERTIES
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/${target}_Info.plist.au")
    endif()

    # Write PkgInfo so Finder treats the .component as an opaque bundle (not a folder)
    _pulp_bundle_pkginfo_file(_pkginfo "BNDL????")
    _pulp_bundle_write_pkginfo(${target}_AU "${_pkginfo}"
        "${CMAKE_BINARY_DIR}/AU/${name}.component")

    # Runtime sidecars: the wgpu runtime, the Apple @loader_path rpath, and
    # Skia's icudtl.dat on Windows. Unguarded on purpose —
    # pulp_stage_runtime_dependencies() is defined in both the source and
    # installed-SDK builds, and the old `if(COMMAND ...)` guard is what let
    # a missing definition silently skip staging entirely.
    if(PULP_${target}_NO_EDITOR)
        _pulp_mark_editorless_runtime(${target}_AU)
        _pulp_stage_ui_package_runtime(${target} ${target}_AU)
    else()
        pulp_stage_runtime_dependencies(${target}_AU)
    endif()
    pulp_assert_runtime_dependencies_staged(${target}_AU)
    # AU bundles are loaded by a separate registrar/host process. Add the
    # bundle-local runtime path without replacing CMake's other build rpaths:
    # optional engines such as V8 may still need those during development.
    # The strict post-build check proves every @rpath dependency also resolves
    # inside the bundle, so an external cache path can never be the only route.
    target_link_options(${target}_AU PRIVATE "LINKER:-rpath,@loader_path")
    # A dev-shared AU loads its Pulp code from the build tree by design and the
    # ship commands refuse it, so only a statically linked AU is checked.
    if(NOT _pulp_dev_shared)
        pulp_validate_bundle_relocatable(${target}_AU)
    endif()
    _pulp_attach_plugin_runtime_manifest(${target} ${target}_AU)
    _pulp_attach_control_shipping(${target} ${target}_AU AUv2)
endfunction()

# ── Internal: AUv3 app extension target ────────────────────────────────
