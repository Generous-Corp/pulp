# PulpAuv3.cmake — Audio Unit v3 helpers.
#
# Two AU v3 packaging shapes:
#
# 1. iOS app extension (PULP_IOS) — single .appex inside the iOS HostApp.
#    The .appex carries the AU code directly. Same layout that's shipped
#    via pulp_add_ios_auv3().
#
# 2. macOS framework-inside-container — Apple's "Creating
#    custom audio effects" sample architecture. The AU code lives in a
#    separate .framework bundle; the .appex is a stub that links the
#    framework via AudioComponentBundle. Both are embedded in a tiny
#    .app shell so Launch Services + PlugInKit discover the extension.
#    Required because Apple's docs explicitly say "the extension's main
#    binary cannot be dynamically loaded into another app, so all
#    executable AU code must live in a separate framework bundle."
#
# Per-plugin macOS AU v3 targets created:
#   ${target}_AUv3Framework  — SHARED FRAMEWORK with the AU code
#   ${target}_AUv3           — stub .appex (links framework)
#   ${target}_AUv3Host       — container .app embedding both
#
# Functions:
#   _pulp_add_auv3                    — internal: per-target setup (dispatches by platform)
#   _pulp_add_auv3_macos_framework    — internal: macOS framework target
#   _pulp_add_auv3_macos_appex        — internal: macOS stub .appex
#   _pulp_add_auv3_macos_host         — internal: macOS container .app
#   _pulp_add_auv3_ios                — internal: iOS monolithic .appex (legacy shape)
#   pulp_add_ios_auv3                 — public: scaffold the iOS app + extension

# pulp_add_ios_auv3() puts the build identity and the third-party notices into
# the .appex, and this module can be included on its own without
# PulpUtils.cmake, so pull the helpers in here.
include("${CMAKE_CURRENT_LIST_DIR}/PulpBuildInfo.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/PulpThirdPartyNotices.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/PulpInstall.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/PulpAuv3Entitlements.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/PulpBundleRelocatable.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/PulpPermissions.cmake")

function(_pulp_add_auv3 target name bundle_id version manufacturer category plugin_code manufacturer_code accepts_midi)
    if(NOT APPLE)
        return()
    endif()

    _pulp_metadata_resolve_au(_pulp_auv3_meta
        "pulp_add_plugin(${target}) AUv3"
        "${category}" "${accepts_midi}" "${version}"
        "${plugin_code}" "${manufacturer_code}")
    set(au_type "${_pulp_auv3_meta_TYPE}")
    set(au_tag "${_pulp_auv3_meta_TAG}")
    set(_au_version_int "${_pulp_auv3_meta_VERSION_INT}")
    _pulp_metadata_claim_au_component("${target}"
        "pulp_add_plugin(${target}) AUv3"
        "${au_type}" "${plugin_code}" "${manufacturer_code}")

    # Find per-plugin AU v3 entry (convention: au_v3_entry.cpp in plugin
    # source dir). Uses PULP_AUV3_PLUGIN to register the processor factory
    # at static init.
    set(auv3_entry "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/au_v3_entry.cpp")
        set(auv3_entry "${CMAKE_CURRENT_SOURCE_DIR}/au_v3_entry.cpp")
    endif()
    # A caller whose entry lives elsewhere sets PULP_AUV3_ENTRY_SOURCE to its
    # absolute path before pulp_add_plugin().
    if(PULP_AUV3_ENTRY_SOURCE)
        set(auv3_entry "${PULP_AUV3_ENTRY_SOURCE}")
    endif()

    if(PULP_IOS)
        _pulp_add_auv3_ios(${target}
            "${name}" "${bundle_id}" "${version}" "${manufacturer}"
            "${manufacturer_code}" "${plugin_code}"
            "${au_type}" "${au_tag}" "${_au_version_int}"
            "${auv3_entry}")
    else()
        _pulp_add_auv3_macos_framework(${target}
            "${name}" "${bundle_id}" "${version}" "${auv3_entry}")
        _pulp_add_auv3_macos_appex(${target}
            "${name}" "${bundle_id}" "${version}" "${manufacturer}"
            "${manufacturer_code}" "${plugin_code}"
            "${au_type}" "${au_tag}" "${_au_version_int}")
        _pulp_add_auv3_macos_host(${target}
            "${name}" "${bundle_id}" "${version}")
    endif()
endfunction()

# ── macOS framework: the real AU code lives here ──────────────────────────
function(_pulp_add_auv3_macos_framework target name bundle_id version auv3_entry)
    set(fw_target ${target}_AUv3Framework)
    set(fw_output_name ${name}AUv3Framework)

    # Sources: the per-plugin Core OBJECT lib + the platform-shared AU
    # adapter + macOS view controller + per-plugin AU v3 entry. NOTE: we
    # intentionally do NOT include au_entry.mm here. That file defined a
    # legacy AudioComponent C factory; AU v3 instead loads the principal
    # class (PulpAUMacViewController, which adopts AUAudioUnitFactory) via
    # _NSExtensionMain.
    add_library(${fw_target} SHARED
        ${PULP_${target}_CORE_OBJECTS}
        ${_PULP_FORMAT_SOURCE_DIR}/au_adapter.mm
        ${_PULP_FORMAT_SOURCE_DIR}/au_view_controller_mac.mm
        ${_PULP_FORMAT_SOURCE_DIR}/au_v3_contract_view.mm
        ${auv3_entry}
    )

    # In an SDK whose UI is Vellum the controller is built without its
    # create_view() editor (PULP_FORMAT_LEGACY_VIEW=0), so it needs no view.
    # A plug-in whose editor comes from a UI package (or that has none) needs
    # none either, as for VST3, CLAP and AU v2: the controller opens the
    # package's editor through the editor-host contract and is built without
    # the create_view() path (PULP_AUV3_VIEW_EDITOR=0). This module can be
    # loaded on its own, without PulpUtils.cmake, so the provider is read only
    # when that helper is defined; Pulp's own view is the answer otherwise.
    set(_pulp_auv3_ui_provider "")
    if(COMMAND _pulp_ui_provider)
        _pulp_ui_provider(_pulp_auv3_ui_provider)
    endif()
    set(_pulp_auv3_view_free FALSE)
    if(_pulp_auv3_ui_provider STREQUAL "vellum")
        set(_pulp_auv3_view_free TRUE)
        set(_pulp_auv3_format_link ${_PULP_FORMAT_CORE_TARGET})
    elseif(PULP_${target}_NO_EDITOR AND _PULP_FORMAT_CORE_TARGET)
        set(_pulp_auv3_view_free TRUE)
        set(_pulp_auv3_format_link ${_PULP_FORMAT_CORE_TARGET})
        target_compile_definitions(${fw_target} PRIVATE PULP_AUV3_VIEW_EDITOR=0)
    else()
        set(_pulp_auv3_format_link ${_PULP_FORMAT_TARGET} ${PULP_${target}_VIEW_TARGET})
    endif()
    target_link_libraries(${fw_target} PRIVATE
        ${target}_Core
        ${_pulp_auv3_format_link}
        "-framework AudioToolbox"
        "-framework AVFoundation"
        "-framework CoreAudioKit"
        "-framework Cocoa"
    )
    target_include_directories(${fw_target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

    # Per-binary-unique macOS view/window/accessibility ObjC class names. macOS
    # AU v3 plug-ins can be loaded in-process (unlike the extension-isolated iOS
    # shape), so two Pulp AU v3 frameworks in one host would otherwise register
    # the same fixed view ObjC class names and shadow each other — same hazard
    # the VST3 / CLAP / AU / Standalone targets already guard against. This
    # framework is the binary that links Pulp::view and registers those classes,
    # so the suffix applies here. The helper is a no-op on iOS, so the
    # extension-isolated iOS AU v3 shape stays untouched.
    if(NOT _pulp_auv3_view_free)
        _pulp_apply_view_mac_objc_suffix(${fw_target})
    endif()

    _pulp_apply_macho_exports(${fw_target} "${fw_target}"
        "_OBJC_CLASS_$_PulpAUMacViewController"
        "_OBJC_METACLASS_$_PulpAUMacViewController"
        "_OBJC_CLASS_$_PulpAudioUnit"
        "_OBJC_METACLASS_$_PulpAudioUnit")

    # Framework Info.plist
    set(PLUGIN_NAME "${name}")
    set(PLUGIN_BUNDLE_ID "${bundle_id}")
    set(PLUGIN_VERSION "${version}")
    configure_file(
        "${_PULP_AUV3_TEMPLATE_DIR}/Framework-Info.plist.template"
        "${CMAKE_BINARY_DIR}/AUv3/${fw_target}-Info.plist"
        @ONLY
    )

    # Framework bundle properties. An @rpath-relative install_name lets the
    # .appex find the framework at runtime.
    set_target_properties(${fw_target} PROPERTIES
        FRAMEWORK TRUE
        FRAMEWORK_VERSION A
        MACOSX_FRAMEWORK_IDENTIFIER "${bundle_id}.AUv3Framework"
        MACOSX_FRAMEWORK_INFO_PLIST "${CMAKE_BINARY_DIR}/AUv3/${fw_target}-Info.plist"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AUv3"
        OUTPUT_NAME "${fw_output_name}"
        MACOSX_RPATH TRUE
        BUILD_WITH_INSTALL_NAME_DIR TRUE
        INSTALL_NAME_DIR "@rpath"
    )

    # Runtime sidecars: the wgpu runtime, the Apple @loader_path rpath, and
    # Skia's icudtl.dat on Windows. Unguarded on purpose —
    # pulp_stage_runtime_dependencies() is defined in both the source and
    # installed-SDK builds, and the old `if(COMMAND ...)` guard is what let
    # a missing definition silently skip staging entirely.
    pulp_stage_runtime_dependencies(${fw_target})
    _pulp_stage_ui_package_runtime(${target} ${fw_target})
    # The framework holds the editor, so it embeds the UI_SCRIPT (and its
    # theme and sibling assets) the editor reads; the appex stub carries none.
    if(COMMAND _pulp_apply_ui_script_definition)
        _pulp_apply_ui_script_definition(${fw_target} "${PULP_${target}_UI_SCRIPT}")
    endif()
    pulp_assert_runtime_dependencies_staged(${fw_target})
    _pulp_check_format_bundle(${fw_target} BINARY_ONLY)

    # Sign package dylibs before the framework is signed by the outer bundle
    # step. Nested code must be signed from the inside out.
    set(_ui_package "${PULP_${target}_UI_PACKAGE}")
    if(_ui_package AND TARGET "${_ui_package}")
        get_target_property(_ui_runtime_libraries "${_ui_package}" PULP_EDITOR_RUNTIME_LIBRARIES)
        if(_ui_runtime_libraries)
            find_program(_pulp_codesign codesign REQUIRED)
            foreach(_ui_runtime_library IN LISTS _ui_runtime_libraries)
                add_custom_command(TARGET ${fw_target} POST_BUILD
                    COMMAND "${_pulp_codesign}" --force --sign -
                        "$<TARGET_FILE_DIR:${fw_target}>/$<TARGET_FILE_NAME:${_ui_runtime_library}>"
                    COMMENT "Signing $<TARGET_FILE_NAME:${_ui_runtime_library}> inside ${fw_target}"
                    VERBATIM)
            endforeach()
        endif()
    endif()
    _pulp_attach_plugin_runtime_manifest(${target} ${fw_target})
    _pulp_attach_control_shipping(${target} ${fw_target} AUv3Framework)
endfunction()

# ── macOS stub .appex: tiny shell linking the framework ────────────────────
function(_pulp_add_auv3_macos_appex target name bundle_id version manufacturer manufacturer_code plugin_code au_type au_tag au_version_int)
    set(appex_target ${target}_AUv3)

    # Generate the stub source. The .appex must contain at least one
    # source file so it has an executable; the source itself does nothing
    # — _NSExtensionMain (Apple-provided via Foundation) reads the
    # NSExtension Info.plist and loads the principal class from the
    # framework.
    set(stub_src "${CMAKE_BINARY_DIR}/AUv3/${appex_target}_stub.mm")
    # Sanitize plugin name into a C identifier for the keep-alive symbol.
    string(MAKE_C_IDENTIFIER "${name}" PLUGIN_NAME_CSYM)
    set(PLUGIN_NAME "${name}")
    configure_file(
        "${_PULP_AUV3_TEMPLATE_DIR}/AppexStub.m.in"
        "${stub_src}"
        @ONLY
    )

    add_executable(${appex_target} MACOSX_BUNDLE ${stub_src})

    # Configure the .appex Info.plist (the existing macOS template,
    # already updated for the framework architecture).
    set(PLUGIN_BUNDLE_ID "${bundle_id}")
    set(PLUGIN_VERSION "${version}")
    set(PLUGIN_MANUFACTURER "${manufacturer}")
    set(PLUGIN_MANUFACTURER_CODE "${manufacturer_code}")
    set(PLUGIN_SUBTYPE_CODE "${plugin_code}")
    set(PLUGIN_AU_TYPE "${au_type}")
    set(PLUGIN_AU_TAG "${au_tag}")
    set(PLUGIN_AU_VERSION_INT "${au_version_int}")
    set(PULP_AUV3_PRINCIPAL_CLASS "PulpAUMacViewController")
    set(PULP_AUV3_EXTENSION_POINT "com.apple.AudioUnit-UI")
    _pulp_permissions_template(${target} auv3-info
        "${_PULP_AUV3_TEMPLATE_DIR}/Info.plist.template" _auv3_info_template)
    configure_file(
        "${_auv3_info_template}"
        "${CMAKE_BINARY_DIR}/AUv3/${appex_target}-Info.plist"
        @ONLY
    )
    # JIT and library-validation entitlements follow the configured JS engine
    # and signing posture (PulpAuv3Entitlements.cmake), never unconditionally.
    pulp_auv3_entitlement_fragments("${PULP_JS_ENGINE}" "${PULP_AUV3_DISABLE_LIBRARY_VALIDATION}")
    _pulp_permissions_template(${target} auv3-entitlements
        "${_PULP_AUV3_TEMPLATE_DIR}/Appex-Entitlements.plist.template"
        _auv3_entitlements_template)
    configure_file(
        "${_auv3_entitlements_template}"
        "${CMAKE_BINARY_DIR}/AUv3/${appex_target}.entitlements"
        @ONLY
    )

    # Bundle shape: .appex with app-extension product type. _NSExtensionMain
    # is the entry point (provided by Foundation; we set -e explicitly).
    # rpath: on macOS the .appex is nested one bundle deeper than an app
    # binary, so @executable_path → Frameworks is 4 parents up, NOT 2:
    #   .app/Contents/PlugIns/X.appex/Contents/MacOS  ← @executable_path
    #   ../ Contents  ../../ X.appex  ../../../ PlugIns  ../../../../ Contents
    # 2 is the app-binary distance (see the container .app below) and is the
    # easy wrong answer here — it resolves inside the .appex and the
    # framework silently fails to load.
    set_target_properties(${appex_target} PROPERTIES
        BUNDLE TRUE
        BUNDLE_EXTENSION "appex"
        XCODE_PRODUCT_TYPE "com.apple.product-type.app-extension"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_BINARY_DIR}/AUv3/${appex_target}-Info.plist"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AUv3"
        OUTPUT_NAME "${name}"
        PREFIX ""
        SUFFIX ""
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@executable_path/../../../../Frameworks"
    )
    # UI package libraries are staged inside the framework. The stub does not
    # link the UI package, so it needs no rpath to them.
    target_link_options(${appex_target} PRIVATE
        "-e" "_NSExtensionMain"
        "-fapplication-extension"
    )

    target_link_libraries(${appex_target} PRIVATE
        ${target}_AUv3Framework
        "-framework Foundation"
    )

    # Force-load the framework so static initializers (PulpAUMacViewController
    # registration, processor factory) run when the host loads the .appex.
    # Apple's _NSExtensionMain reads NSExtensionPrincipalClass and uses
    # NSClassFromString to find PulpAUMacViewController; that lookup
    # requires the framework's Obj-C classes to be registered with the
    # runtime, which happens at framework load.
    target_link_options(${appex_target} PRIVATE
        "-Wl,-force_load,$<TARGET_FILE:${target}_AUv3Framework>")
    _pulp_attach_plugin_runtime_manifest(${target} ${appex_target})
    _pulp_attach_control_shipping(${target} ${appex_target} AUv3Extension)
endfunction()

# ── macOS container .app: holds the .appex + framework ────────────────────
function(_pulp_add_auv3_macos_host target name bundle_id version)
    set(host_target ${target}_AUv3Host)
    set(host_output_name "${name}")

    set(host_src "${CMAKE_BINARY_DIR}/AUv3/${host_target}_main.mm")
    set(PLUGIN_NAME "${name}")
    set(PLUGIN_BUNDLE_ID "${bundle_id}")
    set(PLUGIN_VERSION "${version}")
    configure_file(
        "${_PULP_AUV3_TEMPLATE_DIR}/HostMain.m.in"
        "${host_src}"
        @ONLY
    )
    configure_file(
        "${_PULP_AUV3_TEMPLATE_DIR}/Host-Info.plist.template"
        "${CMAKE_BINARY_DIR}/AUv3/${host_target}-Info.plist"
        @ONLY
    )
    pulp_auv3_entitlement_fragments("${PULP_JS_ENGINE}" "${PULP_AUV3_DISABLE_LIBRARY_VALIDATION}")
    configure_file(
        "${_PULP_AUV3_TEMPLATE_DIR}/Host-Entitlements.plist.template"
        "${CMAKE_BINARY_DIR}/AUv3/${host_target}.entitlements"
        @ONLY
    )

    add_executable(${host_target} MACOSX_BUNDLE ${host_src})

    set_target_properties(${host_target} PROPERTIES
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_BINARY_DIR}/AUv3/${host_target}-Info.plist"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AUv3"
        OUTPUT_NAME "${host_output_name}"
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@executable_path/../Frameworks"
    )
    target_link_libraries(${host_target} PRIVATE "-framework Cocoa")
    # The app links none of the plug-in's code; it contains it.
    set_property(TARGET ${host_target} PROPERTY PULP_NOTICES_EMBEDS ${target}_AUv3)

    _pulp_check_format_bundle(${host_target})

    # Make the host depend on both pieces and copy them into the bundle.
    add_dependencies(${host_target} ${target}_AUv3Framework ${target}_AUv3)

    # Embed framework into Contents/Frameworks. Use cp -RP to preserve
    # symlinks (Apple frameworks use the Versions/A pattern).
    #
    # PROBLEM: a plain POST_BUILD only fires when the host target relinks.
    # A framework-only source edit (the common dev loop) doesn't relink
    # the host, so the .app stays stale and you sign+ship the OLD code.
    # FIX: drive the embed step from a custom target that depends on the
    # framework + appex outputs, and make the host target depend on IT.
    # The custom target's command runs whenever those upstream binaries
    # are newer than the embed sentinel.
    set(host_bundle "$<TARGET_BUNDLE_DIR:${host_target}>")
    set(fw_src "$<TARGET_BUNDLE_DIR:${target}_AUv3Framework>")
    set(appex_src "$<TARGET_BUNDLE_DIR:${target}_AUv3>")
    set(embed_sentinel "${CMAKE_BINARY_DIR}/AUv3/${target}_embed.stamp")

    # Affected-target builds may select only the host target and omit the
    # directory-level `ALL` embed target.  Keep the explicit sentinel target
    # for framework-only rebuilds, but also make every host link self-contained:
    # whenever the host target is built, its AUv3 pieces are copied into the
    # app before the build command returns.  This prevents a successful host
    # build from producing an unregistrable app with empty PlugIns/Frameworks.
    add_custom_command(
        TARGET ${host_target}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${host_bundle}/Contents/Frameworks"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${host_bundle}/Contents/PlugIns"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${host_bundle}/Contents/Frameworks/${name}AUv3Framework.framework"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${host_bundle}/Contents/PlugIns/${name}.appex"
        COMMAND cp -RP "${fw_src}" "${host_bundle}/Contents/Frameworks/"
        COMMAND cp -RP "${appex_src}" "${host_bundle}/Contents/PlugIns/"
        COMMENT "Embedding ${name}AUv3Framework + ${name}.appex into ${name}.app"
        VERBATIM
    )

    # The sentinel depends on the upstream framework + appex outputs so
    # the embed step re-fires when either is rebuilt. We also re-run if
    # the host bundle was relinked (host_target itself is a dep) — that
    # catches the case where someone wiped Contents/Frameworks by hand
    # AND relinked the host; for the rarer "wiped by hand without
    # relink" case, just delete the sentinel and re-build.
    add_custom_command(
        OUTPUT "${embed_sentinel}"
        DEPENDS ${target}_AUv3Framework ${target}_AUv3 ${host_target}
        COMMAND ${CMAKE_COMMAND} -E make_directory "${host_bundle}/Contents/Frameworks"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${host_bundle}/Contents/PlugIns"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${host_bundle}/Contents/Frameworks/${name}AUv3Framework.framework"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${host_bundle}/Contents/PlugIns/${name}.appex"
        COMMAND cp -RP "${fw_src}" "${host_bundle}/Contents/Frameworks/"
        COMMAND cp -RP "${appex_src}" "${host_bundle}/Contents/PlugIns/"
        COMMAND ${CMAKE_COMMAND} -E touch "${embed_sentinel}"
        COMMENT "Embedding ${name}AUv3Framework + ${name}.appex into ${name}.app"
        VERBATIM
    )
    add_custom_target(${host_target}_Embed ALL DEPENDS "${embed_sentinel}")

    # The scan reads every binary in the .app, embedded framework and appex
    # included. Attached after the embed steps, so its POST_BUILD runs after
    # the copies above; its persisted-stamp edge waits for the sentinel edge,
    # which otherwise runs beside it and rewrites the bundle mid-scan.
    _pulp_attach_control_shipping(${target} ${host_target} AUv3Host
        AFTER "${embed_sentinel}" ${host_target}_Embed)
endfunction()

# Vellum's iOS libraries are built for iOS 16.3. An extension with a lower
# minimum would build and then fail to load on an older system.
function(_pulp_ios_require_vellum_minimum context package)
    get_target_property(_uses_vellum "${package}" PULP_EDITOR_USES_VELLUM)
    if(_uses_vellum AND CMAKE_OSX_DEPLOYMENT_TARGET AND CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS 16.3)
        message(FATAL_ERROR
            "${context}: a Vellum editor requires iOS 16.3 or newer, but CMAKE_OSX_DEPLOYMENT_TARGET "
            "is ${CMAKE_OSX_DEPLOYMENT_TARGET}. Configure with -DCMAKE_OSX_DEPLOYMENT_TARGET=16.3.")
    endif()
endfunction()

# ── iOS monolithic .appex ─────────────────────────────────────────────────
function(_pulp_add_auv3_ios target name bundle_id version manufacturer manufacturer_code plugin_code au_type au_tag au_version_int auv3_entry)
    set(_pulp_ios_uses_vellum FALSE)
    if(PULP_${target}_UI_PACKAGE)
        _pulp_ios_require_vellum_minimum("${target}" "${PULP_${target}_UI_PACKAGE}")
        get_target_property(_pulp_ios_uses_vellum "${PULP_${target}_UI_PACKAGE}" PULP_EDITOR_USES_VELLUM)
    endif()
    # iOS App Extension target: MUST be add_executable (MH_EXECUTE) not
    # add_library MODULE (MH_BUNDLE). PluginKit posix_spawn's the .appex's
    # binary directly; a bundle Mach-O triggers ENOEXEC ("Exec format
    # error") at launch time, surfacing as OSStatus 4 from
    # AVAudioUnit.instantiate. Use NSExtensionMain as the entry point —
    # standard iOS App Extension convention.
    add_executable(${target}_AUv3
        ${PULP_${target}_CORE_OBJECTS}
        ${_PULP_FORMAT_SOURCE_DIR}/au_adapter.mm
        ${_PULP_FORMAT_SOURCE_DIR}/au_entry.mm
        ${_PULP_IOS_VIEW_CONTROLLER_SOURCE}
        ${_PULP_FORMAT_SOURCE_DIR}/au_v3_contract_view.mm
        ${auv3_entry}
    )

    if(PULP_${target}_UI_PACKAGE)
        # Contract editors supplied by a UI package (including Vellum) do not
        # use Pulp's legacy view stack. Keep the AUv3 extension view-free so
        # the package owns the graphics runtime and the bundle has one copy.
        set(_pulp_ios_format_link ${_PULP_FORMAT_CORE_TARGET})
    else()
        set(_pulp_ios_format_link ${_PULP_FORMAT_TARGET} ${PULP_${target}_VIEW_TARGET})
    endif()
    target_link_libraries(${target}_AUv3 PRIVATE
        ${target}_Core
        ${_pulp_ios_format_link}
        "-framework AudioToolbox"
        "-framework AVFoundation"
        "-framework CoreAudioKit"
        "-framework UIKit"
    )
    if(PULP_${target}_UI_PACKAGE)
        target_compile_definitions(${target}_AUv3 PRIVATE PULP_AUV3_VIEW_EDITOR=0)
    endif()
    # Entry point: NSExtensionMain (provided by Foundation on iOS app
    # extensions). -e _NSExtensionMain replaces the default _main entry.
    target_link_options(${target}_AUv3 PRIVATE
        "-e" "_NSExtensionMain"
        "-fapplication-extension"
    )
    target_include_directories(${target}_AUv3 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    # The iOS view controller imports au_audio_unit.h and au_v3_contract_view.h
    # from the format sources; in a source tree the controller lives elsewhere.
    set_property(SOURCE "${_PULP_IOS_VIEW_CONTROLLER_SOURCE}" APPEND PROPERTY
        INCLUDE_DIRECTORIES "${_PULP_FORMAT_SOURCE_DIR}")
    _pulp_apply_macho_exports(${target}_AUv3 "${target}_AUv3"
        "_OBJC_CLASS_$_PulpAUViewController"
        "_OBJC_METACLASS_$_PulpAUViewController"
        "_OBJC_CLASS_$_PulpAudioUnit"
        "_OBJC_METACLASS_$_PulpAudioUnit")

    set(PLUGIN_NAME "${name}")
    set(PLUGIN_BUNDLE_ID "${bundle_id}")
    set(PLUGIN_VERSION "${version}")
    set(PLUGIN_MANUFACTURER "${manufacturer}")
    set(PLUGIN_MANUFACTURER_CODE "${manufacturer_code}")
    set(PLUGIN_SUBTYPE_CODE "${plugin_code}")
    set(PLUGIN_AU_TYPE "${au_type}")
    set(PLUGIN_AU_TAG "${au_tag}")
    set(PLUGIN_AU_VERSION_INT "${au_version_int}")
    set(PULP_AUV3_PRINCIPAL_CLASS "PulpAUViewController")
    set(PULP_AUV3_EXTENSION_POINT "com.apple.AudioUnit-UI")

    if(EXISTS "${_PULP_IOS_AUV3_TEMPLATE_DIR}/Info.plist.in")
        _pulp_permissions_template(${target} ios-info
            "${_PULP_IOS_AUV3_TEMPLATE_DIR}/Info.plist.in" _ios_info_template)
        configure_file(
            "${_ios_info_template}"
            "${CMAKE_BINARY_DIR}/AUv3/${target}.appex/Info.plist"
            @ONLY
        )
        set_target_properties(${target}_AUv3 PROPERTIES
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_BINARY_DIR}/AUv3/${target}.appex/Info.plist"
            # When the target is `add_executable` + `XCODE_PRODUCT_TYPE
            # app-extension`, Xcode's default is `GENERATE_INFOPLIST_FILE=YES`,
            # which synthesizes a fresh Info.plist and overrides our
            # MACOSX_BUNDLE_INFO_PLIST setting on older Xcode versions
            # (observed on Xcode 16 / iOS SDK 18.5 — the github-hosted
            # macos-15 runner). The synthesized plist drops the custom
            # NSExtension dict the AUv3 host needs to register the audio
            # component, which then makes
            # `AVAudioUnitComponentManager.components(matching:)` return
            # zero matches and the host can never instantiate the AU.
            # Force-disable INFOPLIST generation AND set the file
            # explicitly via the XCODE_ATTRIBUTE so both old and new
            # Xcode honor the same template.
            XCODE_ATTRIBUTE_GENERATE_INFOPLIST_FILE "NO"
            XCODE_ATTRIBUTE_INFOPLIST_FILE "${CMAKE_BINARY_DIR}/AUv3/${target}.appex/Info.plist"
        )
    endif()

    # Item 3.10 (macOS plan) — pick the right entitlements template
    # for the active iOS SDK. The Simulator and a real device both use
    # the application-groups entitlement to share preset storage with
    # the containing app, but signing requirements differ enough that
    # we keep two distinct template files so a teams that ships through
    # the App Store can adjust the device variant without affecting the
    # local Simulator dev loop. Mac Catalyst is deliberately excluded
    # per the macOS plan ("3.10 ... Mac Catalyst is deferred post-MVP").
    if(CMAKE_OSX_SYSROOT MATCHES "Simulator" OR
       CMAKE_OSX_SYSROOT MATCHES "iphonesimulator")
        set(_auv3_ios_entitlements_src
            "${_PULP_AUV3_TEMPLATE_DIR}/iOS-Simulator-Entitlements.plist.template")
    else()
        set(_auv3_ios_entitlements_src
            "${_PULP_AUV3_TEMPLATE_DIR}/iOS-Device-Entitlements.plist.template")
    endif()
    if(EXISTS "${_auv3_ios_entitlements_src}")
        configure_file(
            "${_auv3_ios_entitlements_src}"
            "${CMAKE_BINARY_DIR}/AUv3/${target}.entitlements"
            @ONLY
        )
        set_target_properties(${target}_AUv3 PROPERTIES
            XCODE_ATTRIBUTE_CODE_SIGN_ENTITLEMENTS
                "${CMAKE_BINARY_DIR}/AUv3/${target}.entitlements")
    endif()

    # iOS deployment target: prefer the user-supplied
    # CMAKE_OSX_DEPLOYMENT_TARGET (e.g. -DCMAKE_OSX_DEPLOYMENT_TARGET=16.4)
    # so the .appex matches the rest of the build. Fall back to 16.3 — the
    # minimum the iPhoneSimulator26.x SDK's libc++ allows for `std::format`
    # / `std::to_chars` floating-point overloads (older targets fail with
    # "'to_chars' is unavailable: introduced in iOS 16.3 simulator" when
    # any TU instantiates std::format, e.g. core/runtime/log.hpp).
    if(CMAKE_OSX_DEPLOYMENT_TARGET)
        set(_pulp_ios_min "${CMAKE_OSX_DEPLOYMENT_TARGET}")
    else()
        set(_pulp_ios_min "16.3")
    endif()
    set_target_properties(${target}_AUv3 PROPERTIES
        BUNDLE TRUE
        BUNDLE_EXTENSION "appex"
        XCODE_PRODUCT_TYPE "com.apple.product-type.app-extension"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AUv3"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/AUv3"
        OUTPUT_NAME "${name}"
        PREFIX ""
        XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
        XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET "${_pulp_ios_min}"
        XCODE_ATTRIBUTE_WRAPPER_EXTENSION "appex"
        # Stash the AudioComponentDescription on the target so
        # pulp_add_ios_host_app(...) can read them back without
        # re-deriving from the Info.plist on disk. This is the
        # single source of truth for HostApp/Extension descriptor
        # parity — drift between them silently breaks
        # AVAudioUnitComponentManager.components(matching:).
        PULP_AUV3_PLUGIN_NAME       "${name}"
        PULP_AUV3_MANUFACTURER_NAME "${manufacturer}"
        PULP_AUV3_MANUFACTURER_CODE "${manufacturer_code}"
        PULP_AUV3_SUBTYPE_CODE      "${plugin_code}"
        PULP_AUV3_AU_TYPE           "${au_type}"
        PULP_AUV3_AU_TAG            "${au_tag}"
        PULP_AUV3_VERSION_INT       "${au_version_int}"
        PULP_AUV3_BUNDLE_ID         "${bundle_id}"
        PULP_AUV3_USES_VELLUM       "${_pulp_ios_uses_vellum}"
        PULP_AUV3_DECLARING_TARGET  "${target}"
    )

    # Runtime sidecars: the wgpu runtime, the Apple @loader_path rpath, and
    # Skia's icudtl.dat on Windows. Unguarded on purpose —
    # pulp_stage_runtime_dependencies() is defined in both the source and
    # installed-SDK builds, and the old `if(COMMAND ...)` guard is what let
    # a missing definition silently skip staging entirely.
    pulp_stage_runtime_dependencies(${target}_AUv3)
    pulp_assert_runtime_dependencies_staged(${target}_AUv3)
    _pulp_attach_plugin_runtime_manifest(${target} ${target}_AUv3)
    _pulp_attach_control_shipping(${target} ${target}_AUv3 AUv3Extension)

    # Embed three.iife.js + web-compat-three-shim.js into the .appex
    # `threejs/` subdirectory so the JSC engine can load Three.js via plain
    # `evaluate()` at runtime (iOS public JSC API has no ESM module loader).
    #
    # iOS bundle layout is FLAT: `[NSBundle resourcePath]` IS the
    # bundle root, NOT `<appex>/Resources/` (that is macOS-only).
    # The matching loader in `core/view/src/threejs_resources_apple.mm`
    # uses `[bundle pathForResource:@"three.iife" ofType:@"js"
    #                inDirectory:@"threejs"]`, which resolves to
    # `<resourcePath>/threejs/three.iife.js` = `<appex>/threejs/...`.
    # Writing under `<appex>/Resources/threejs/` makes NSBundle silently fail
    # to locate the file at runtime. Writing under `<appex>/threejs/` directly
    # aligns the build-time layout with the runtime lookup.
    #
    # The bundler script runs at build time, reading the pinned
    # three.webgpu.js (ESM) and emitting a self-contained IIFE wrapper.
    # If Node.js is unavailable on the build host, the embed step is
    # skipped (with a STATUS warning) — the .appex still builds, but
    # `pulp::view::threejs_iife_source()` will return std::nullopt at
    # runtime so plugins that try to load Three.js get a clean failure.
    set(_pulp_threejs_runtime_dir "")
    if(PULP_HAS_THREEJS_RUNTIME AND PULP_THREEJS_RUNTIME_DIR)
        set(_pulp_threejs_runtime_dir "${PULP_THREEJS_RUNTIME_DIR}")
    elseif(PULP_HAS_THREEJS AND DEFINED threejs_SOURCE_DIR)
        set(_pulp_threejs_runtime_dir "${threejs_SOURCE_DIR}")
    endif()
    if(_pulp_threejs_runtime_dir)
        find_program(_PULP_NODE_EXE NAMES node nodejs)
        # Resolve sources relative to this .cmake file so the rule works
        # both in Pulp's own source build and in a hypothetical installed
        # consumer build, and so the installed config file does not
        # contain ${CMAKE_SOURCE_DIR} (which would resolve to the
        # consumer's source tree, not Pulp's — see install consumer
        # smoke #2087). PulpAuv3.cmake lives at tools/cmake/, so the
        # shim is two levels up under core/view/js/ and the bundler is
        # one level up under tools/scripts/.
        if(PULP_THREEJS_WEB_COMPAT_SHIM)
            set(_three_shim_src "${PULP_THREEJS_WEB_COMPAT_SHIM}")
        else()
            set(_three_shim_src "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../core/view/js/web-compat-three-shim.js")
        endif()
        if(PULP_THREEJS_BUNDLER_SCRIPT)
            set(_bundler_script "${PULP_THREEJS_BUNDLER_SCRIPT}")
        else()
            set(_bundler_script "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../scripts/bundle_threejs_for_jsc.mjs")
        endif()
        if(_PULP_NODE_EXE AND EXISTS "${_three_shim_src}" AND EXISTS "${_bundler_script}")
            set(_three_in  "${_pulp_threejs_runtime_dir}/build/three.webgpu.js")
            # OrbitControls addon — bundled into the same IIFE and exposed as
            # THREE.OrbitControls so the demo's touch orbit (drag-rotate +
            # pinch-zoom) works on the JSC iOS lane.
            set(_three_orbit "${_pulp_threejs_runtime_dir}/examples/jsm/controls/OrbitControls.js")
            set(_three_iife "$<TARGET_BUNDLE_DIR:${target}_AUv3>/threejs/three.iife.js")
            set(_three_shim_out "$<TARGET_BUNDLE_DIR:${target}_AUv3>/threejs/web-compat-three-shim.js")
            add_custom_command(TARGET ${target}_AUv3 POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory
                        "$<TARGET_BUNDLE_DIR:${target}_AUv3>/threejs"
                COMMAND ${_PULP_NODE_EXE} ${_bundler_script}
                        --input "${_three_in}" --output "${_three_iife}"
                        --orbit-controls "${_three_orbit}"
                COMMAND ${CMAKE_COMMAND} -E copy "${_three_shim_src}" "${_three_shim_out}"
                COMMENT "iOS-D.3b: bundle Three.js IIFE + OrbitControls + shim into ${target}.appex/threejs/"
                VERBATIM
            )
        else()
            message(STATUS
                "Pulp iOS-D.3b: node executable or bundler/shim source not "
                "found — skipping Three.js IIFE bundling for ${target}.appex. "
                "Plugins that load Three.js via "
                "pulp::view::threejs_iife_source() will see std::nullopt at "
                "runtime. Install Node.js to enable.")
        endif()
    endif()
    unset(_pulp_threejs_runtime_dir)
endfunction()

# ── pulp_add_ios_auv3 (public iOS helper) ─────────────────────────────────
# Public helper for iOS AUv3 app-extension targets. See top-of-file
# header comment for the iOS vs macOS packaging split.
function(pulp_add_ios_auv3)
    # Only the usage sentences are read unsplit: a quoted list such as
    # SOURCES "${files}" has to keep splitting into its items.
    cmake_parse_arguments(PARSE_ARGV 0 _UNSPLIT
        "" "MICROPHONE_USAGE;LOCAL_NETWORK_USAGE" "")
    _pulp_permissions_check_usage("pulp_add_ios_auv3"
        "${_UNSPLIT_MICROPHONE_USAGE}" "${_UNSPLIT_LOCAL_NETWORK_USAGE}")
    cmake_parse_arguments(AUV3
        "ACCEPTS_MIDI"
        "NAME;BUNDLE_ID;MANUFACTURER;MANUFACTURER_CODE;SUBTYPE_CODE;AU_TYPE;VERSION;UI;UI_ENGINE;MICROPHONE_USAGE;LOCAL_NETWORK_USAGE"
        "SOURCES;PERMISSIONS"
        ${ARGN}
    )

    if(NOT PULP_IOS)
        message(FATAL_ERROR
            "pulp_add_ios_auv3(${AUV3_NAME}): iOS-only helper. Configure with "
            "-DCMAKE_SYSTEM_NAME=iOS (optionally -DCMAKE_OSX_SYSROOT=iphonesimulator) "
            "before invoking it.")
    endif()

    foreach(_req IN ITEMS NAME BUNDLE_ID MANUFACTURER MANUFACTURER_CODE SUBTYPE_CODE VERSION)
        if(NOT AUV3_${_req})
            message(FATAL_ERROR "pulp_add_ios_auv3: ${_req} is required")
        endif()
    endforeach()

    _pulp_metadata_require_fourcc(
        "pulp_add_ios_auv3(${AUV3_NAME})" "MANUFACTURER_CODE" "${AUV3_MANUFACTURER_CODE}")
    _pulp_metadata_require_fourcc(
        "pulp_add_ios_auv3(${AUV3_NAME})" "SUBTYPE_CODE" "${AUV3_SUBTYPE_CODE}")

    if(DEFINED AUV3_UI_ENGINE OR "UI_ENGINE" IN_LIST AUV3_KEYWORDS_MISSING_VALUES)
        if(NOT AUV3_UI_ENGINE STREQUAL "vellum")
            message(FATAL_ERROR
                "pulp_add_ios_auv3(${AUV3_NAME}): UI_ENGINE must be vellum")
        endif()
        if(AUV3_UI AND NOT AUV3_UI STREQUAL "none")
            message(FATAL_ERROR
                "pulp_add_ios_auv3(${AUV3_NAME}): UI_ENGINE vellum cannot be combined with UI")
        endif()
        set(_pulp_vellum_editor_package
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../integrations/pulp-vellum/cmake/PulpVellumEditorPackage.cmake")
        if(NOT EXISTS "${_pulp_vellum_editor_package}")
            set(_pulp_vellum_editor_package
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpVellumEditorPackage.cmake")
        endif()
        include("${_pulp_vellum_editor_package}" OPTIONAL)
        if(NOT COMMAND _pulp_vellum_auto_ui_package)
            message(FATAL_ERROR
                "pulp_add_ios_auv3(${AUV3_NAME}): UI_ENGINE vellum requires "
                "PULP_ENABLE_PULP_VELLUM=ON and a Vellum SDK with the iOS view layer")
        endif()
        _pulp_vellum_auto_ui_package("pulp_add_ios_auv3(${AUV3_NAME})" AUV3_UI)
    endif()

    if(NOT AUV3_AU_TYPE)
        set(AUV3_AU_TYPE "aufx")
    endif()
    if(AUV3_AU_TYPE STREQUAL "aumu")
        set(_category "Instrument")
    elseif(AUV3_AU_TYPE STREQUAL "aumi")
        set(_category "MidiEffect")
    elseif(AUV3_AU_TYPE STREQUAL "aufx")
        set(_category "Effect")
    else()
        message(FATAL_ERROR
            "pulp_add_ios_auv3(${AUV3_NAME}): AU_TYPE must be aumu, aumi, or "
            "aufx (got '${AUV3_AU_TYPE}').")
    endif()

    set(target "${AUV3_NAME}")

    # Refuse unused arguments alongside a permission declaration.
    if(AUV3_PERMISSIONS AND AUV3_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR
            "pulp_add_ios_auv3(${AUV3_NAME}): unknown arguments "
            "'${AUV3_UNPARSED_ARGUMENTS}'")
    endif()
    _pulp_permissions_declare(${target} "pulp_add_ios_auv3(${AUV3_NAME})" AUv3
        "${AUV3_PERMISSIONS}" "${AUV3_MICROPHONE_USAGE}"
        "${AUV3_LOCAL_NETWORK_USAGE}" "")
    _pulp_permissions_manifest(${target} "${AUV3_BUNDLE_ID}" AUv3)

    # UI <package>: the extension's editor comes from a UI package through the
    # editor-host contract (PulpEditorPackage.cmake), the way pulp_add_plugin's
    # UI keyword supplies it to the macOS formats. Checked before any target is
    # created so a refusal leaves nothing half-built, and so an extension is
    # never silently built editorless when a UI was asked for.
    set(PULP_${target}_UI_PACKAGE "" CACHE INTERNAL "")
    if(AUV3_UI AND NOT AUV3_UI STREQUAL "none")
        _pulp_resolve_ui_package("pulp_add_ios_auv3(${AUV3_NAME})" "${AUV3_UI}"
            _auv3_ui_function _auv3_ui_header)
        get_target_property(_auv3_ui_runtime "${AUV3_UI}" PULP_EDITOR_RUNTIME_LIBRARIES)
        if(_auv3_ui_runtime)
            message(FATAL_ERROR
                "pulp_add_ios_auv3(${AUV3_NAME}): UI package '${AUV3_UI}' needs shared "
                "runtime libraries (${_auv3_ui_runtime}). An iOS app extension cannot "
                "load loose shared libraries; the package must be built from static "
                "libraries for iOS.")
        endif()
        _pulp_ios_require_vellum_minimum("pulp_add_ios_auv3(${AUV3_NAME})" "${AUV3_UI}")
        if(NOT _PULP_FORMAT_CORE_TARGET)
            message(FATAL_ERROR
                "pulp_add_ios_auv3(${AUV3_NAME} UI ${AUV3_UI}): this Pulp SDK does not export Pulp::format-core")
        endif()
        set(PULP_${target}_UI_PACKAGE "${AUV3_UI}" CACHE INTERNAL "")
    endif()

    # The iOS-only helper bypasses pulp_add_plugin(), so establish the same
    # production shipping declaration before _pulp_add_auv3() attaches its
    # per-format manifest and scanner. Without this, the manifest directory is
    # empty and CMake resolves `${target}.AUv3Extension.json` against `/`.
    _pulp_cache_control_declarations(${target} production-stripped "" FALSE)
    _pulp_configure_control_shipping(
        ${target} "${AUV3_BUNDLE_ID}" "${AUV3_NAME}")

    # With a UI package the plug-in's own code must not bring Pulp's view layer
    # either: its headers and definitions would mix with the package's.
    set(_auv3_core_link ${_PULP_FORMAT_TARGET})
    if(PULP_${target}_UI_PACKAGE)
        set(_auv3_core_link ${_PULP_FORMAT_CORE_TARGET})
    endif()
    if(AUV3_SOURCES)
        add_library(${target}_Core OBJECT ${AUV3_SOURCES})
        target_link_libraries(${target}_Core PUBLIC ${_auv3_core_link})
        target_include_directories(${target}_Core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(${target}_Core PRIVATE
            PULP_PLUGIN_NAME="${AUV3_NAME}"
            PULP_BUNDLE_ID="${AUV3_BUNDLE_ID}"
            PULP_PLUGIN_VERSION="${AUV3_VERSION}"
        )
    else()
        add_library(${target}_Core INTERFACE)
        target_link_libraries(${target}_Core INTERFACE ${_auv3_core_link})
        target_include_directories(${target}_Core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
    endif()
    set(PULP_${target}_CORE_OBJECTS "" CACHE INTERNAL "")

    if(AUV3_ACCEPTS_MIDI)
        set(_auv3_accepts_midi "TRUE")
    else()
        set(_auv3_accepts_midi "FALSE")
    endif()

    _pulp_add_auv3(${target}
        "${AUV3_NAME}"
        "${AUV3_BUNDLE_ID}"
        "${AUV3_VERSION}"
        "${AUV3_MANUFACTURER}"
        "${_category}"
        "${AUV3_SUBTYPE_CODE}"
        "${AUV3_MANUFACTURER_CODE}"
        "${_auv3_accepts_midi}"
    )

    if(TARGET ${target}_AUv3)
        target_link_libraries(${target}_AUv3 PRIVATE ${target}_Core)
    endif()
    if(PULP_${target}_UI_PACKAGE)
        if(NOT TARGET ${target}_AUv3)
            message(FATAL_ERROR
                "pulp_add_ios_auv3(${AUV3_NAME}): UI ${AUV3_UI} was given but no AUv3 "
                "extension target was created for it")
        endif()
        _pulp_attach_ui_package(${target} "${PULP_${target}_UI_PACKAGE}")
    endif()
    set(PULP_${target}_SOURCE_GIT_SHA "" CACHE INTERNAL "")
    set(PULP_${target}_SOURCE_GIT_DIRTY "" CACHE INTERNAL "")
    _pulp_attach_build_info(${target} ${target}_AUv3 AUv3
        "${AUV3_NAME}" "${AUV3_BUNDLE_ID}" "${AUV3_VERSION}"
        "${AUV3_MANUFACTURER}")
    _pulp_attach_third_party_notices(${target} "${AUV3_NAME}")

    message(STATUS "Pulp iOS AUv3: ${target} (type: ${AUV3_AU_TYPE}, subtype: ${AUV3_SUBTYPE_CODE})")
endfunction()
