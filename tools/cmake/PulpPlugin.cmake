# PulpPlugin.cmake — private plugin target orchestration.
#
# PulpUtils.cmake remains the stable compatibility entry point. This module
# owns pulp_add_plugin() and pulp_add_plugin_bundle() so consumers that include
# the historical PulpPlugin.cmake path still receive the same public commands.
# Direct inclusion bootstraps through PulpUtils; the shim includes this file
# after target aliases, source probes, and focused helper modules are ready.

if(NOT COMMAND _pulp_pick_target)
    set(_pulp_plugin_direct_include TRUE)
    include("${CMAKE_CURRENT_LIST_DIR}/PulpUtils.cmake")
    if(COMMAND pulp_add_plugin)
        message(DEPRECATION
            "PulpPlugin.cmake is deprecated; include PulpUtils.cmake via find_package(Pulp) instead.")
        unset(_pulp_plugin_direct_include)
        return()
    endif()
endif()

if(COMMAND pulp_add_plugin)
    return()
endif()

# Sets `out` to the composition (full, contract or minimal) that the canonical Standalone
# control runtime holds, from its exported PULP_CONTROL_STANDALONE_COMPOSITION
# (inspect/CMakeLists.txt). An SDK installed before the property existed held
# the full one exactly on macOS with the GPU on.
function(_pulp_control_standalone_composition out)
    set(_composition "")
    if(_PULP_CONTROL_STANDALONE_TARGET AND TARGET "${_PULP_CONTROL_STANDALONE_TARGET}")
        get_target_property(_runtime "${_PULP_CONTROL_STANDALONE_TARGET}" ALIASED_TARGET)
        if(NOT _runtime)
            set(_runtime "${_PULP_CONTROL_STANDALONE_TARGET}")
        endif()
        get_target_property(_composition "${_runtime}" PULP_CONTROL_STANDALONE_COMPOSITION)
    endif()
    if(NOT _composition)
        if(APPLE AND PULP_ENABLE_GPU AND NOT IOS AND NOT PULP_IOS)
            set(_composition full)
        else()
            set(_composition minimal)
        endif()
    endif()
    set(${out} "${_composition}" PARENT_SCOPE)
endfunction()

# An argument cmake_parse_arguments() did not recognise is a misspelled or
# unsupported keyword (or a stray value before the first keyword). Ignoring it
# builds something other than what the caller asked for -- a NO_EDITOR passed to
# an SDK that predates it still links the full view stack -- so it is an error.
# `tolerated` names keywords that are reported elsewhere and must not fail here.
function(_pulp_reject_unknown_arguments context unparsed)
    set(_unknown ${unparsed})
    if(ARGN)
        list(REMOVE_ITEM _unknown ${ARGN})
    endif()
    if(_unknown)
        list(JOIN _unknown ", " _unknown_text)
        message(FATAL_ERROR
            "${context}: unknown argument(s): ${_unknown_text}. Check the spelling, or "
            "update the Pulp SDK if the keyword is newer than this one.")
    endif()
endfunction()

# A FORMATS value nothing handles builds nothing for it, silently; a misspelled
# or lower-case format name ("clap", "VST") is an error for the same reason.
function(_pulp_reject_unknown_formats context formats)
    set(_unknown "")
    foreach(_fmt IN LISTS formats)
        if(NOT _fmt IN_LIST ARGN)
            list(APPEND _unknown "${_fmt}")
        endif()
    endforeach()
    if(_unknown)
        list(JOIN _unknown ", " _unknown_text)
        list(JOIN ARGN ", " _known_text)
        message(FATAL_ERROR
            "${context}: unknown format(s): ${_unknown_text}. Known formats: ${_known_text}.")
    endif()
endfunction()

function(_pulp_check_vst3_factory_version target configured_version)
    # Same resolution and precedence as _pulp_add_vst3: the bundle entry wins,
    # and PULP_PLUGIN_ENTRY_DIR is honoured, so this inspects the compiled file.
    set(_entry "")
    _pulp_plugin_entry_path(_entry vst3_bundle_entry.cpp)
    if(NOT _entry)
        _pulp_plugin_entry_path(_entry vst3_entry.cpp)
    endif()
    if(NOT _entry)
        return()
    endif()
    file(READ "${_entry}" _source)
    # Comments and unrelated literals must not influence the verdict: only the
    # version argument of the PULP_VST3_PLUGIN call is inspected. "//" inside a
    # URL string literal (preceded by ':') is not a comment.
    string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/" "" _source "${_source}")
    string(REGEX REPLACE "([^:\"])//[^\n]*" "\\1" _source "${_source}")
    string(FIND "${_source}" "PULP_VST3_PLUGIN" _call_pos)
    if(_call_pos EQUAL -1)
        return()
    endif()
    string(SUBSTRING "${_source}" ${_call_pos} -1 _call)
    # The version is the argument before the URL and factory function, which
    # close the call: <version>, "<url>", <factory_fn> )
    set(_ws "[ \t\r\n]*")
    string(REGEX MATCH
        "(PULP_PLUGIN_VERSION|\"[0-9]+\\.[0-9]+\\.[0-9]+\")${_ws},${_ws}\"[^\"]*\"${_ws},${_ws}[A-Za-z0-9_:]+${_ws}\\)"
        _tail "${_call}")
    if(NOT _tail OR _tail MATCHES "^PULP_PLUGIN_VERSION")
        return()
    endif()
    string(REGEX REPLACE "^\"([0-9.]+)\".*$" "\\1" _factory_version "${_tail}")
    if(NOT _factory_version STREQUAL "${configured_version}")
        if(PULP_STRICT_PLUGIN_IDENTITY)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): VST3 factory version ${_factory_version} "
                "does not match VERSION ${configured_version}")
        endif()
        message(WARNING
            "pulp_add_plugin(${target}): VST3 factory version ${_factory_version} "
            "does not match VERSION ${configured_version}; use PULP_PLUGIN_VERSION")
    endif()
endfunction()

# ── pulp_add_plugin ─────────────────────────────────────────────────────────
# Creates plugin targets for each requested format from a single declaration.
#
# Usage:
#   pulp_add_plugin(PulpGain
#       FORMATS         VST3 AU CLAP Standalone
#       PLUGIN_NAME     "PulpGain"
#       BUNDLE_ID       "com.pulp.gain"
#       MANUFACTURER    "Pulp"
#       VENDOR_EMAIL    "support@pulp.audio" # optional VST3 factory email
#       AU_DISPLAY_NAME "Pulp: PulpGain"      # optional AU component name
#       VERSION         "1.0.0"
#       CATEGORY        Effect           # Effect | Instrument | MidiEffect
#       PLUGIN_CODE     "PGan"           # 4-char code for AU
#       MANUFACTURER_CODE "Pulp"         # 4-char code for AU
#       ACCEPTS_MIDI                     # set if descriptor.accepts_midi is true;
#                                        # flips AU component type from aufx to aumf
#                                        # so hosts route inbound MIDI to the plug-in
#       SOURCES         pulp_gain.hpp main.cpp
#       PROCESSOR_FACTORY create_pulp_gain  # Function that returns unique_ptr<Processor>
#       UI              my-ui-package    # optional; a UI package target whose editor
#                                        # factory Processor::editor_factory() returns
#                                        # by default (see PulpEditorPackage.cmake).
#                                        # Implies NO_EDITOR's view-free link;
#                                        # `none` or no UI adds nothing to the link
#       SOURCE_GIT_SHA  "${MY_SHA}"      # optional; commit recorded in each bundle's
#       SOURCE_GIT_DIRTY FALSE           # pulp-build-info.json (default: read from git
#                                        # at build time; see PulpBuildInfo.cmake)
#   )
#
# This creates:
#   ${target}_Core       — Object library with shared processor code
#   ${target}_VST3       — VST3 bundle (.vst3)
#   ${target}_AU         — AU v2 component (.component)
#   ${target}_CLAP       — CLAP bundle (.clap)
#   ${target}_Standalone — Standalone executable
#
function(pulp_add_plugin target)
    _pulp_resolve_consumer_targets()
    if(NOT DEFINED PULP_STRICT_PLUGIN_IDENTITY)
        set(PULP_STRICT_PLUGIN_IDENTITY OFF CACHE BOOL
            "Fail configure when a literal VST3 factory version mismatches VERSION")
    endif()
    # Only the usage sentences are read unsplit: a quoted list such as
    # SOURCES "${files}" has to keep splitting into its items.
    cmake_parse_arguments(PARSE_ARGV 1 _UNSPLIT
        "" "MICROPHONE_USAGE;LOCAL_NETWORK_USAGE" "")
    _pulp_permissions_check_usage("pulp_add_plugin(${target})"
        "${_UNSPLIT_MICROPHONE_USAGE}" "${_UNSPLIT_LOCAL_NETWORK_USAGE}")
    cmake_parse_arguments(PLUGIN
        "ACCEPTS_MIDI;NATIVE_UI;NO_EDITOR;LITE_EDITOR;GPU_UI;FULL_EDITOR;AAX_HEADLESS;SHIP_INSPECTOR;SHIP_INSPECTOR_RUNTIME_EVAL;ACKNOWLEDGE_UNSAFE_RUNTIME_EVAL"
        "PLUGIN_NAME;BUNDLE_ID;VERSION;MANUFACTURER;VENDOR_EMAIL;AU_DISPLAY_NAME;CATEGORY;PLUGIN_CODE;MANUFACTURER_CODE;AAX_PRODUCT_CODE;AAX_NATIVE_CODE;PROCESSOR_FACTORY;UI;UI_SCRIPT;UI_ENGINE;ICON;ICNS;DESIGN_WIDTH;DESIGN_HEIGHT;DESIGN_MIN_WIDTH;DESIGN_MIN_HEIGHT;DESIGN_MAX_WIDTH;DESIGN_MAX_HEIGHT;CONTROL_PROFILE;CONTROL_VENDOR_OPERATIONS;SOURCE_GIT_SHA;SOURCE_GIT_DIRTY;MICROPHONE_USAGE;LOCAL_NETWORK_USAGE;AU_SANDBOX_DECLARATION"
        "FORMATS;SOURCES;CONTENT_CAPABILITIES;CONTENT_KINDS;CONTENT_HOT_RELOAD_KINDS;CONTENT_MANUAL_RESCAN_KINDS;INSPECTOR_CAPABILITIES;CONTROL_CAPABILITIES;CONTROL_VENDOR_SOURCES;PERMISSIONS"
        ${ARGN}
    )
    if("PRODUCES_MIDI" IN_LIST PLUGIN_UNPARSED_ARGUMENTS)
        message(WARNING
            "pulp_add_plugin(${target}): PRODUCES_MIDI is ignored. "
            "Set PluginDescriptor::produces_midi = true in the processor; "
            "MIDI output is format/runtime metadata, not a CMake packaging flag.")
    endif()
    _pulp_reject_unknown_arguments("pulp_add_plugin(${target})" "${PLUGIN_UNPARSED_ARGUMENTS}" PRODUCES_MIDI)
    _pulp_reject_unknown_formats("pulp_add_plugin(${target})" "${PLUGIN_FORMATS}"
        VST3 CLAP AU LV2 AAX AUv3 Standalone)
    if("UI" IN_LIST PLUGIN_KEYWORDS_MISSING_VALUES)
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): UI needs a UI package target, or none")
    endif()

    # In an SDK that serves its UI from Vellum, Vellum's scripted editor is the
    # only engine a UI script can run on, so UI_SCRIPT without UI_ENGINE selects
    # it and the same project configures against either SDK. Its formats are
    # not narrowed as an explicit UI_ENGINE vellum's are: a format whose adapter
    # opens no contract editor builds without one, and the UI package step
    # names it. UI_SCRIPT beside UI, NO_EDITOR or a Pulp view editor keyword is
    # left to the checks below, which refuse it.
    set(_pulp_vellum_script_implied FALSE)
    if(PLUGIN_UI_SCRIPT AND NOT DEFINED PLUGIN_UI_ENGINE
       AND NOT "UI_ENGINE" IN_LIST PLUGIN_KEYWORDS_MISSING_VALUES
       AND NOT DEFINED PLUGIN_UI AND NOT PLUGIN_NO_EDITOR AND NOT PLUGIN_NATIVE_UI
       AND NOT PLUGIN_GPU_UI AND NOT PLUGIN_FULL_EDITOR AND NOT PLUGIN_LITE_EDITOR)
        _pulp_ui_provider(_pulp_script_ui_provider)
        if(_pulp_script_ui_provider STREQUAL "vellum")
            if(NOT COMMAND _pulp_vellum_scripted_package)
                include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpVellumEditorPackage.cmake" OPTIONAL)
            endif()
            if(COMMAND _pulp_vellum_scripted_package)
                set(PLUGIN_UI_ENGINE vellum)
                set(_pulp_vellum_script_implied TRUE)
            endif()
        endif()
    endif()

    set(_pulp_vellum_scripted FALSE)
    if(DEFINED PLUGIN_UI_ENGINE OR "UI_ENGINE" IN_LIST PLUGIN_KEYWORDS_MISSING_VALUES)
        if(NOT PLUGIN_UI_ENGINE STREQUAL "vellum")
            message(FATAL_ERROR "pulp_add_plugin(${target}): UI_ENGINE must be vellum")
        endif()
        if(DEFINED PLUGIN_UI OR PLUGIN_NO_EDITOR)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): UI_ENGINE vellum cannot be combined with UI or NO_EDITOR")
        endif()
        # A macOS AUv3 carries the Vellum editor in its framework. An iOS AUv3
        # uses the same contract editor in its flat extension bundle, with the
        # selected Vellum SDK's iOS slice supplying the view and runtime.
        if(IOS OR PULP_IOS OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
            set(_pulp_vellum_engine_formats VST3 CLAP AU AUv3 Standalone)
        else()
            set(_pulp_vellum_engine_formats VST3 CLAP AU AUv3 Standalone)
        endif()
        # A UI_SCRIPT that only implies the engine keeps every format it
        # declares; a format with no contract editor builds without one.
        if(NOT _pulp_vellum_script_implied)
            _pulp_reject_unknown_formats("pulp_add_plugin(${target} UI_ENGINE vellum)"
                "${PLUGIN_FORMATS}" ${_pulp_vellum_engine_formats})
        endif()
        if(NOT COMMAND _pulp_vellum_scripted_package)
            include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpVellumEditorPackage.cmake" OPTIONAL)
        endif()
        if(NOT COMMAND _pulp_vellum_scripted_package)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): UI_ENGINE vellum requires PULP_ENABLE_PULP_VELLUM=ON")
        endif()
        if(PLUGIN_UI_SCRIPT)
            _pulp_vellum_scripted_package("pulp_add_plugin(${target})" PLUGIN_UI)
            set(_pulp_vellum_scripted TRUE)
        else()
            # No script: the generated parameter editor on Vellum views.
            _pulp_vellum_auto_ui_package("pulp_add_plugin(${target})" PLUGIN_UI)
        endif()
    endif()

    # An SDK that serves its UI from Vellum has no Pulp view layer to link. A
    # plug-in that names no editor there gets what Pulp's default editor was:
    # the generated parameter editor, on Vellum (as UI_ENGINE vellum without
    # UI_SCRIPT), or no editor when the SDK has no Vellum bridge. Either way its
    # modules build view-free and a Processor::editor_factory() override, such as
    # pulp::vellum::ViewProcessor<>, opens instead. A keyword that selects
    # Pulp's own view editor is refused further down.
    set(_pulp_vellum_default_no_editor FALSE)
    if(NOT DEFINED PLUGIN_UI AND NOT PLUGIN_NO_EDITOR)
        _pulp_ui_provider(_pulp_plugin_ui_provider)
        set(_pulp_view_keywords "")
        foreach(_kw NATIVE_UI UI_SCRIPT GPU_UI FULL_EDITOR LITE_EDITOR)
            if(PLUGIN_${_kw})
                list(APPEND _pulp_view_keywords ${_kw})
            endif()
        endforeach()
        if(_pulp_plugin_ui_provider STREQUAL "vellum" AND NOT _pulp_view_keywords)
            if(NOT COMMAND _pulp_vellum_auto_ui_package)
                include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpVellumEditorPackage.cmake" OPTIONAL)
            endif()
            if(COMMAND _pulp_vellum_auto_ui_package)
                _pulp_vellum_auto_ui_package("pulp_add_plugin(${target})" PLUGIN_UI)
            else()
                set(PLUGIN_NO_EDITOR TRUE)
                set(_pulp_vellum_default_no_editor TRUE)
            endif()
        endif()
    endif()

    # Defaults
    if(NOT PLUGIN_PLUGIN_NAME)
        set(PLUGIN_PLUGIN_NAME "${target}")
    endif()
    if(NOT PLUGIN_VERSION)
        set(PLUGIN_VERSION "1.0.0")
    endif()
    if(NOT PLUGIN_MANUFACTURER)
        set(PLUGIN_MANUFACTURER "Unknown")
    endif()
    if(NOT DEFINED PLUGIN_VENDOR_EMAIL)
        set(PLUGIN_VENDOR_EMAIL "")
    endif()
    if(NOT DEFINED PLUGIN_AU_DISPLAY_NAME)
        set(PLUGIN_AU_DISPLAY_NAME "${PLUGIN_MANUFACTURER}: ${PLUGIN_PLUGIN_NAME}")
    endif()
    if(NOT PLUGIN_CATEGORY)
        set(PLUGIN_CATEGORY "Effect")
    endif()

    # ACCEPTS_MIDI mirrors ``PluginDescriptor::accepts_midi`` to CMake so
    # we can pick the correct AU component type (``aumf`` vs ``aufx``).
    # Hosts only route MIDI to AU v2 effects packaged as
    # ``kAudioUnitType_MusicEffect`` (``aumf``); ``aufx``-typed plug-ins
    # never see ``HandleMIDIEvent`` regardless of what the adapter wires.
    # Plug-ins that set ``accepts_midi = true`` in their descriptor MUST
    # also pass ACCEPTS_MIDI to ``pulp_add_plugin`` so the emitted
    # ``.component`` bundle's ``type`` matches.
    if(PLUGIN_ACCEPTS_MIDI)
        set(_plugin_accepts_midi "1")
    else()
        set(_plugin_accepts_midi "0")
    endif()

    # NO_EDITOR: an editor-less plug-in. Its VST3, CLAP, AU v2 and LV2 modules
    # and its macOS AUv3 framework link pulp::format-core (and the view-free CLAP adapter) instead of the
    # format + view umbrella, so the image carries no view, canvas, render,
    # Skia, Dawn or wgpu code and stages no GPU runtime. The processor must not
    # override create_view(); if it does, the link fails on the view symbols.
    # Standalone, the iOS AUv3 and AAX still link the view stack: a standalone
    # app and the iOS extension host need a window, and the AAX GUI glue is not
    # split.
    #
    # UI <package> implies NO_EDITOR: the plug-in's editor is the package's,
    # reached through Processor::editor_factory(), so its modules link no Pulp
    # view layer. Keywords that select or force Pulp's own view editor
    # contradict that and are a configure error. `UI none` selects no package
    # and leaves the link as it would be without UI.
    set(_pulp_no_editor_reason "NO_EDITOR")
    if(_pulp_vellum_default_no_editor)
        set(_pulp_no_editor_reason "editor from Processor::editor_factory()")
    endif()
    # Read by format helpers that build a contract editor of their own (the AU
    # v2 Cocoa view factory); always refreshed so a removed UI leaves nothing.
    set(PULP_${target}_UI_PACKAGE "" CACHE INTERNAL "")
    # `UI none` names no package. In an SDK that serves its UI from Vellum
    # there is no Pulp view editor for it to leave in place, so it is the
    # view-free editor-less plug-in there, as NO_EDITOR is.
    # A keyword that asks for Pulp's own view editor still asks for it beside
    # `UI none`, and that SDK refuses it, as it would without `UI none`.
    if(PLUGIN_UI STREQUAL "none" AND NOT PLUGIN_NO_EDITOR)
        _pulp_ui_provider(_pulp_ui_none_provider)
        if(_pulp_ui_none_provider STREQUAL "vellum")
            foreach(_kw NATIVE_UI UI_SCRIPT GPU_UI FULL_EDITOR LITE_EDITOR)
                if(PLUGIN_${_kw})
                    _pulp_refuse_view_editor_from_vellum("pulp_add_plugin(${target})")
                endif()
            endforeach()
            set(_pulp_no_editor_reason "UI none")
            set(PLUGIN_NO_EDITOR TRUE)
        endif()
    endif()
    if(PLUGIN_UI AND NOT PLUGIN_UI STREQUAL "none")
        set(PULP_${target}_UI_PACKAGE "${PLUGIN_UI}" CACHE INTERNAL "")
        set(_pulp_ui_conflicts "")
        foreach(_kw NATIVE_UI UI_SCRIPT GPU_UI FULL_EDITOR LITE_EDITOR)
            if(PLUGIN_${_kw} AND NOT (_pulp_vellum_scripted AND _kw STREQUAL "UI_SCRIPT"))
                list(APPEND _pulp_ui_conflicts ${_kw})
            endif()
        endforeach()
        if(_pulp_ui_conflicts)
            list(JOIN _pulp_ui_conflicts ", " _pulp_ui_conflicts_text)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): UI ${PLUGIN_UI} cannot be combined with "
                "${_pulp_ui_conflicts_text}. A UI package plug-in links no Pulp view layer "
                "(UI implies NO_EDITOR), and those keywords select Pulp's own view editor.")
        endif()
        if(NOT PLUGIN_NO_EDITOR)
            set(_pulp_no_editor_reason "UI ${PLUGIN_UI}")
        endif()
        set(PLUGIN_NO_EDITOR TRUE)
    endif()
    if(PLUGIN_NO_EDITOR)
        if(PLUGIN_NATIVE_UI OR (PLUGIN_UI_SCRIPT AND NOT _pulp_vellum_scripted))
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): NO_EDITOR cannot be combined with NATIVE_UI or UI_SCRIPT")
        endif()
        if(NOT _PULP_FORMAT_CORE_TARGET)
            message(FATAL_ERROR
                "pulp_add_plugin(${target} ${_pulp_no_editor_reason}): this Pulp SDK does not export Pulp::format-core")
        endif()
        if("CLAP" IN_LIST PLUGIN_FORMATS AND PULP_HAS_CLAP AND NOT _PULP_FORMAT_CLAP_CORE_TARGET)
            message(FATAL_ERROR
                "pulp_add_plugin(${target} ${_pulp_no_editor_reason}): this Pulp SDK does not export Pulp::format-clap-core")
        endif()
        set(PULP_${target}_NO_EDITOR TRUE CACHE INTERNAL "")
        # Read by format helpers that build a contract editor of their own (the
        # AU v2 Cocoa view factory): TRUE when the editor comes from
        # Processor::editor_factory() without a UI package.
        set(PULP_${target}_EDITOR_FROM_FACTORY "${_pulp_vellum_default_no_editor}" CACHE INTERNAL "")
        set(_pulp_core_format_target "${_PULP_FORMAT_CORE_TARGET}")
    else()
        _pulp_refuse_view_editor_from_vellum("pulp_add_plugin(${target})")
        set(PULP_${target}_NO_EDITOR FALSE CACHE INTERNAL "")
        set(PULP_${target}_EDITOR_FROM_FACTORY FALSE CACHE INTERNAL "")
        set(_pulp_core_format_target "${_PULP_FORMAT_TARGET}")
    endif()
    # AAX_HEADLESS: a processor-only AAX artifact (no custom EffectGUI). Its
    # core links the editor-less format library the same way NO_EDITOR does.
    if(PLUGIN_AAX_HEADLESS)
        if(NOT _PULP_FORMAT_CORE_TARGET)
            message(FATAL_ERROR
                "pulp_add_plugin(${target} AAX_HEADLESS): this Pulp SDK does not export Pulp::format-core")
        endif()
        set(_pulp_core_format_target "${_PULP_FORMAT_CORE_TARGET}")
    endif()

    # Editor stack. The lite stack is the default: the editor's binaries leave
    # out the GPU hosts and link the lite replacement objects, so they carry no
    # Skia, Dawn or Tint (see tools/cmake/PulpLiteEditorObjects.cmake). That
    # suits every editor that paints on the CoreGraphics host: AutoUi, and C++
    # views that never ask for the GPU. The full stack is linked when the editor
    # needs it, which the plug-in declares:
    #   UI_SCRIPT    a scripted UI renders on the GPU host;
    #   GPU_UI       C++ views that need the GPU host (requires_gpu_host());
    #   FULL_EDITOR  the escape hatch, the full stack for any other reason.
    # LITE_EDITOR is accepted and states the default explicitly.
    set(_pulp_full_reasons "")
    foreach(_kw UI_SCRIPT GPU_UI FULL_EDITOR)
        if(PLUGIN_${_kw} AND NOT _pulp_vellum_scripted)
            list(APPEND _pulp_full_reasons ${_kw})
        endif()
    endforeach()
    if(PLUGIN_LITE_EDITOR AND _pulp_full_reasons)
        list(JOIN _pulp_full_reasons ", " _pulp_full_reasons_text)
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): LITE_EDITOR cannot be combined with "
            "${_pulp_full_reasons_text}, which need the full editor stack")
    endif()
    if(_pulp_full_reasons)
        set(_PULP_EDITOR_STACK full)
    else()
        set(_PULP_EDITOR_STACK lite)
    endif()
    set(PULP_${target}_EDITOR_STACK "${_PULP_EDITOR_STACK}" CACHE INTERNAL "")

    _pulp_normalize_ui_script_path(_PULP_UI_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}" "${PLUGIN_UI_SCRIPT}")
    set(PULP_${target}_UI_SCRIPT "${_PULP_UI_SCRIPT}" CACHE INTERNAL "")
    # An SDK that serves its UI from Vellum has no Pulp view standalone to
    # build, so every editor-less plug-in's standalone is the view-free one
    # there, an explicit NO_EDITOR included.
    set(_pulp_view_free_standalone FALSE)
    if((PLUGIN_UI AND NOT PLUGIN_UI STREQUAL "none") OR _pulp_vellum_default_no_editor OR
       (PLUGIN_NO_EDITOR AND _PULP_UI_PROVIDER STREQUAL "vellum"))
        set(_pulp_view_free_standalone TRUE)
    endif()
    if(_pulp_view_free_standalone)
        # UI <package> implies a view-free link for the standalone too, and so
        # does an editor from Processor::editor_factory() in an SDK whose UI is
        # Vellum: its editor is the package's (or the processor's), so Pulp's view, render and Dawn stay out of
        # the app, and a package that draws with Dawn brings the only copy.
        set(PULP_${target}_VIEW_TARGET "${_PULP_VIEW_TARGET}" CACHE INTERNAL "")
        set(PULP_${target}_STANDALONE_TARGET "${_PULP_CONTRACT_STANDALONE_TARGET}" CACHE INTERNAL "")
        set(PULP_${target}_VIEW_FREE_STANDALONE TRUE CACHE INTERNAL "")
    elseif(PLUGIN_NATIVE_UI)
        if(NOT _PULP_NATIVE_VIEW_TARGET OR NOT _PULP_NATIVE_STANDALONE_TARGET)
            message(FATAL_ERROR
                "pulp_add_plugin(${target} NATIVE_UI): this Pulp SDK does not export the native-only view/standalone targets")
        endif()
        set(PULP_${target}_VIEW_TARGET "${_PULP_NATIVE_VIEW_TARGET}" CACHE INTERNAL "")
        set(PULP_${target}_STANDALONE_TARGET "${_PULP_NATIVE_STANDALONE_TARGET}" CACHE INTERNAL "")
    else()
        set(PULP_${target}_VIEW_TARGET "${_PULP_VIEW_TARGET}" CACHE INTERNAL "")
        set(PULP_${target}_STANDALONE_TARGET "${_PULP_STANDALONE_TARGET}" CACHE INTERNAL "")
    endif()
    if(NOT _pulp_view_free_standalone)
        set(PULP_${target}_VIEW_FREE_STANDALONE FALSE CACHE INTERNAL "")
    endif()
    set(PULP_${target}_CONTENT_CAPABILITIES "${PLUGIN_CONTENT_CAPABILITIES}" CACHE INTERNAL "")
    set(PULP_${target}_CONTENT_KINDS "${PLUGIN_CONTENT_KINDS}" CACHE INTERNAL "")
    set(PULP_${target}_CONTENT_HOT_RELOAD_KINDS "${PLUGIN_CONTENT_HOT_RELOAD_KINDS}" CACHE INTERNAL "")
    set(PULP_${target}_CONTENT_MANUAL_RESCAN_KINDS "${PLUGIN_CONTENT_MANUAL_RESCAN_KINDS}" CACHE INTERNAL "")
    if(PLUGIN_SHIP_INSPECTOR OR PLUGIN_SHIP_INSPECTOR_RUNTIME_EVAL OR
       PLUGIN_INSPECTOR_CAPABILITIES)
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): SHIP_INSPECTOR and INSPECTOR_CAPABILITIES were removed; use CONTROL_PROFILE and CONTROL_CAPABILITIES")
    endif()

    if(PLUGIN_CONTROL_VENDOR_SOURCES AND NOT PLUGIN_CONTROL_VENDOR_OPERATIONS)
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): CONTROL_VENDOR_SOURCES requires CONTROL_VENDOR_OPERATIONS")
    endif()
    if(PLUGIN_CONTROL_VENDOR_OPERATIONS AND NOT PLUGIN_CONTROL_CAPABILITIES)
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): CONTROL_VENDOR_OPERATIONS requires CONTROL_CAPABILITIES naming its dev.pulp.vendor tiers")
    endif()

    if(PLUGIN_CONTROL_CAPABILITIES AND NOT PLUGIN_CONTROL_PROFILE)
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): CONTROL_CAPABILITIES requires an explicit CONTROL_PROFILE")
    endif()

    if(PLUGIN_CONTROL_CAPABILITIES)
        list(LENGTH PLUGIN_FORMATS _pulp_control_format_count)
        if(NOT _pulp_control_format_count EQUAL 1 OR
           NOT "Standalone" IN_LIST PLUGIN_FORMATS)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): CONTROL_CAPABILITIES currently require an exclusively Standalone artifact; mixed-format siblings remain production-stripped")
        endif()
        if(NOT _PULP_CONTROL_STANDALONE_TARGET)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): CONTROL_CAPABILITIES require the installed canonical Standalone host adapter")
        endif()
        # The contract composition (the UI served from Vellum in tree) serves
        # everything but Pulp's own editor view; the minimal one (the GPU off)
        # serves instance and state read only.
        _pulp_control_standalone_composition(_pulp_control_composition)
        if(_pulp_control_composition STREQUAL "full")
            set(_pulp_standalone_control_capabilities
                dev.pulp.instance/read@1
                dev.pulp.session/control@1
                dev.pulp.state/read@1
                dev.pulp.ui/observe@1
                dev.pulp.diagnostics/read@1
                dev.pulp.logs/read@1
                dev.pulp.ui/capture@1
                dev.pulp.ui/input@1
                dev.pulp.trace/control@1
                dev.pulp.trace/session-control@1
                dev.pulp.state/parameter-gesture@1
                dev.pulp.test/input@1
                dev.pulp.authoring/tweaks@1
                dev.pulp.telemetry/subscribe@1
                dev.pulp.runtime/evaluate@1
                dev.pulp.sequencer/transport.loop.read@1
                dev.pulp.sequencer/transport.loop.write@1
                dev.pulp.vendor/read@1
                dev.pulp.vendor/gesture@1
                dev.pulp.vendor/render@1
                dev.pulp.vendor/destructive@1)
        elseif(_pulp_control_composition STREQUAL "contract")
            # An editor from the editor-host contract: everything above that
            # needs no view layer (no editor view, and no Motion trace control).
            set(_pulp_standalone_control_capabilities
                dev.pulp.instance/read@1
                dev.pulp.session/control@1
                dev.pulp.state/read@1
                dev.pulp.diagnostics/read@1
                dev.pulp.trace/session-control@1
                dev.pulp.state/parameter-gesture@1
                dev.pulp.test/input@1
                dev.pulp.authoring/tweaks@1
                dev.pulp.telemetry/subscribe@1
                dev.pulp.sequencer/transport.loop.read@1
                dev.pulp.sequencer/transport.loop.write@1
                dev.pulp.vendor/read@1
                dev.pulp.vendor/gesture@1
                dev.pulp.vendor/render@1
                dev.pulp.vendor/destructive@1)
        else()
            set(_pulp_standalone_control_capabilities
                dev.pulp.instance/read@1
                dev.pulp.state/read@1)
        endif()
        foreach(_pulp_control_capability IN LISTS PLUGIN_CONTROL_CAPABILITIES)
            if(_pulp_control_composition STREQUAL "contract" AND
               _pulp_control_capability MATCHES
               "^dev\\.pulp\\.(ui/(capture|input|observe)|logs/read|runtime/evaluate|trace/control)@1$")
                message(FATAL_ERROR
                    "pulp_add_plugin(${target}): '${_pulp_control_capability}' needs Pulp's own UI. "
                    "This build takes its UI from Vellum (PULP_UI_FROM_VELLUM_IN_TREE=ON), whose "
                    "Standalone does not serve it yet: "
                    "https://github.com/Generous-Corp/pulp/issues/13175. Remove it from "
                    "CONTROL_CAPABILITIES, or build Pulp with -DPULP_UI_FROM_VELLUM_IN_TREE=OFF.")
            endif()
            if(NOT _pulp_control_capability IN_LIST _pulp_standalone_control_capabilities)
                message(FATAL_ERROR
                    "pulp_add_plugin(${target}): '${_pulp_control_capability}' is not yet implemented by the canonical Standalone adapter")
            endif()
        endforeach()
        if(("dev.pulp.ui/capture@1" IN_LIST PLUGIN_CONTROL_CAPABILITIES OR
            "dev.pulp.ui/input@1" IN_LIST PLUGIN_CONTROL_CAPABILITIES) AND
           NOT _PULP_CONTROL_UI_TARGET)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): UI control capabilities require the installed exact-target UI adapter")
        endif()
        if(("dev.pulp.trace/control@1" IN_LIST PLUGIN_CONTROL_CAPABILITIES OR
            "dev.pulp.trace/session-control@1" IN_LIST PLUGIN_CONTROL_CAPABILITIES OR
            "dev.pulp.telemetry/subscribe@1" IN_LIST PLUGIN_CONTROL_CAPABILITIES) AND
           NOT _PULP_CONTROL_INSPECT_TARGET)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): trace and telemetry capabilities require the installed host observability runtime")
        endif()
        if("dev.pulp.runtime/evaluate@1" IN_LIST PLUGIN_CONTROL_CAPABILITIES AND
           NOT _PULP_CONTROL_RUNTIME_EVAL_TARGET)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): runtime evaluation requires the separately installed high-risk evaluator")
        endif()
    endif()

    if(PLUGIN_CONTROL_PROFILE)
        set(_control_profiles
            production-stripped developer-local test-deterministic
            support-diagnostics research-unsafe)
        if(NOT PLUGIN_CONTROL_PROFILE IN_LIST _control_profiles)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): unknown CONTROL_PROFILE '${PLUGIN_CONTROL_PROFILE}'")
        endif()
        set(_pulp_control_profile "${PLUGIN_CONTROL_PROFILE}")
        set(_pulp_control_capabilities "${PLUGIN_CONTROL_CAPABILITIES}")
        set(_pulp_control_eval_ack "${PLUGIN_ACKNOWLEDGE_UNSAFE_RUNTIME_EVAL}")
    else()
        set(_pulp_control_profile "production-stripped")
        set(_pulp_control_capabilities "")
        set(_pulp_control_eval_ack "")
    endif()
    _pulp_cache_control_declarations(${target}
        "${_pulp_control_profile}"
        "${_pulp_control_capabilities}"
        "${_pulp_control_eval_ack}")
    _pulp_cache_control_vendor_operations(${target} "${PLUGIN_CONTROL_VENDOR_OPERATIONS}"
        "${PLUGIN_CONTROL_VENDOR_SOURCES}")
    _pulp_configure_control_shipping(
        ${target} "${PLUGIN_BUNDLE_ID}" "${PLUGIN_PLUGIN_NAME}")

    if(_PULP_UI_SCRIPT AND NOT EXISTS "${_PULP_UI_SCRIPT}")
        if(_pulp_vellum_scripted)
            message(FATAL_ERROR "pulp_add_plugin(${target}): UI_SCRIPT points to a missing file: ${_PULP_UI_SCRIPT}")
        endif()
        message(WARNING
            "pulp_add_plugin(${target}): UI_SCRIPT points to a missing file: ${_PULP_UI_SCRIPT}. "
            "The editor will fall back to AutoUi until the script exists.")
    endif()
    _pulp_configure_plugin_runtime_manifest(${target} "${PLUGIN_BUNDLE_ID}")
    # Product source identity recorded in each bundle's pulp-build-info.json.
    # Always refreshed so a removed argument does not leave a stale override.
    set(PULP_${target}_SOURCE_GIT_SHA "${PLUGIN_SOURCE_GIT_SHA}" CACHE INTERNAL "")
    set(PULP_${target}_SOURCE_GIT_DIRTY "${PLUGIN_SOURCE_GIT_DIRTY}" CACHE INTERNAL "")

    # ── Core library ────────────────────────────────────────────────────
    # For header-only processors (no SOURCES), create INTERFACE library.
    # For compiled processors, create OBJECT library.
    if(PLUGIN_SOURCES)
        add_library(${target}_Core OBJECT ${PLUGIN_SOURCES})
        # These objects are linked into shared modules (CLAP, VST3, LV2), so they
        # must be position-independent. The Pulp tree sets
        # CMAKE_POSITION_INDEPENDENT_CODE globally, but an SDK consumer project
        # usually does not, and GNU ld then refuses the link ("recompile with
        # -fPIC"); Apple's linker accepts it, so only Linux shows the failure.
        set_target_properties(${target}_Core PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_link_libraries(${target}_Core PUBLIC ${_pulp_core_format_target})
        target_include_directories(${target}_Core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
        set(_PULP_CORE_OBJECTS "${PULP_${target}_CORE_OBJECTS}")
    else()
        add_library(${target}_Core INTERFACE)
        target_link_libraries(${target}_Core INTERFACE ${_pulp_core_format_target})
        target_include_directories(${target}_Core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(${target}_Core INTERFACE
            $<$<PLATFORM_ID:Windows>:NOMINMAX=>
            PULP_PLUGIN_NAME="${PLUGIN_PLUGIN_NAME}"
            PULP_PLUGIN_VENDOR="${PLUGIN_MANUFACTURER}"
            PULP_PLUGIN_MANUFACTURER="${PLUGIN_MANUFACTURER}"
            PULP_BUNDLE_ID="${PLUGIN_BUNDLE_ID}"
            PULP_PLUGIN_VERSION="${PLUGIN_VERSION}"
            PULP_PLUGIN_EMAIL="${PLUGIN_VENDOR_EMAIL}")
        set(_PULP_CORE_OBJECTS "")
    endif()
    # Public processor target for tests, graph nodes and adapters. Keep the
    # historical _Core target so existing consumers continue to link unchanged.
    add_library(${target}::Processor ALIAS ${target}_Core)
    # Store for format target functions (CMake doesn't propagate local vars to functions)
    set(_PULP_CORE_OBJECTS "${_PULP_CORE_OBJECTS}" PARENT_SCOPE)
    set(PULP_${target}_CORE_OBJECTS "${_PULP_CORE_OBJECTS}" CACHE INTERNAL "")
    if(PLUGIN_SOURCES)
        target_compile_definitions(${target}_Core PUBLIC
            $<$<PLATFORM_ID:Windows>:NOMINMAX=>
            PULP_PLUGIN_NAME="${PLUGIN_PLUGIN_NAME}"
            PULP_PLUGIN_VENDOR="${PLUGIN_MANUFACTURER}"
            PULP_PLUGIN_MANUFACTURER="${PLUGIN_MANUFACTURER}"
            PULP_BUNDLE_ID="${PLUGIN_BUNDLE_ID}"
            PULP_PLUGIN_VERSION="${PLUGIN_VERSION}"
            PULP_PLUGIN_EMAIL="${PLUGIN_VENDOR_EMAIL}"
        )
        if(PLUGIN_AAX_HEADLESS)
            target_compile_definitions(${target}_Core PUBLIC PULP_AAX_HEADLESS=1)
        endif()
    endif()

    # ── Design dimensions (auto-sizing for imported-design plugins) ────
    # When DESIGN_WIDTH/HEIGHT are supplied, inject them as compile-defs so
    # `format::Processor::view_size()`'s default returns sensible bounds
    # (derived min = 2/3 preferred, max = 2x preferred, aspect = W/H).
    # Plugins still pull this in via target_compile_definitions on Core,
    # so all linked format adapters see the same defs. Explicit MIN/MAX
    # args override the derived values. See processor.hpp:view_size() and
    # the import-design skill.
    if(PLUGIN_DESIGN_WIDTH AND PLUGIN_DESIGN_HEIGHT)
        if(NOT PLUGIN_DESIGN_MIN_WIDTH)
            set(PLUGIN_DESIGN_MIN_WIDTH 0)
        endif()
        if(NOT PLUGIN_DESIGN_MIN_HEIGHT)
            set(PLUGIN_DESIGN_MIN_HEIGHT 0)
        endif()
        if(NOT PLUGIN_DESIGN_MAX_WIDTH)
            set(PLUGIN_DESIGN_MAX_WIDTH 0)
        endif()
        if(NOT PLUGIN_DESIGN_MAX_HEIGHT)
            set(PLUGIN_DESIGN_MAX_HEIGHT 0)
        endif()
        set(_design_defs
            PULP_PLUGIN_DESIGN_W=${PLUGIN_DESIGN_WIDTH}
            PULP_PLUGIN_DESIGN_H=${PLUGIN_DESIGN_HEIGHT}
            PULP_PLUGIN_DESIGN_MIN_W=${PLUGIN_DESIGN_MIN_WIDTH}
            PULP_PLUGIN_DESIGN_MIN_H=${PLUGIN_DESIGN_MIN_HEIGHT}
            PULP_PLUGIN_DESIGN_MAX_W=${PLUGIN_DESIGN_MAX_WIDTH}
            PULP_PLUGIN_DESIGN_MAX_H=${PLUGIN_DESIGN_MAX_HEIGHT}
        )
        if(PLUGIN_SOURCES)
            target_compile_definitions(${target}_Core PUBLIC ${_design_defs})
        else()
            target_compile_definitions(${target}_Core INTERFACE ${_design_defs})
        endif()
    endif()

    # ── Permissions ─────────────────────────────────────────────────────
    _pulp_permissions_declare(${target} "pulp_add_plugin(${target})"
        "${PLUGIN_FORMATS}" "${PLUGIN_PERMISSIONS}" "${PLUGIN_MICROPHONE_USAGE}"
        "${PLUGIN_LOCAL_NETWORK_USAGE}" "${PLUGIN_AU_SANDBOX_DECLARATION}")
    _pulp_permissions_manifest(${target} "${PLUGIN_BUNDLE_ID}" "${PLUGIN_FORMATS}")

    # ── VST3 ─────────────────────────────────────────────────────────────
    if("VST3" IN_LIST PLUGIN_FORMATS AND PULP_HAS_VST3)
        _pulp_check_vst3_factory_version(${target} "${PLUGIN_VERSION}")
        _pulp_add_vst3(${target} "${PLUGIN_PLUGIN_NAME}" "${PLUGIN_BUNDLE_ID}"
                        "${PLUGIN_VERSION}" "${PLUGIN_MANUFACTURER}" "${PLUGIN_CATEGORY}")
    endif()

    # ── CLAP ─────────────────────────────────────────────────────────────
    if("CLAP" IN_LIST PLUGIN_FORMATS AND PULP_HAS_CLAP)
        _pulp_add_clap(${target} "${PLUGIN_PLUGIN_NAME}" "${PLUGIN_BUNDLE_ID}"
                        "${PLUGIN_VERSION}" "${PLUGIN_MANUFACTURER}" "${PLUGIN_CATEGORY}")
    endif()

    # ── AU v2 ────────────────────────────────────────────────────────────
    if("AU" IN_LIST PLUGIN_FORMATS AND APPLE AND PULP_HAS_AUSDK)
        if(NOT PLUGIN_PLUGIN_CODE OR NOT PLUGIN_MANUFACTURER_CODE)
            message(WARNING "pulp_add_plugin(${target}): AU format requires PLUGIN_CODE and MANUFACTURER_CODE")
        else()
            _pulp_add_au(${target} "${PLUGIN_PLUGIN_NAME}" "${PLUGIN_BUNDLE_ID}"
                          "${PLUGIN_VERSION}" "${PLUGIN_MANUFACTURER}"
                          "${PLUGIN_CATEGORY}" "${PLUGIN_PLUGIN_CODE}" "${PLUGIN_MANUFACTURER_CODE}"
                          "${_plugin_accepts_midi}" "${PLUGIN_AU_DISPLAY_NAME}")
        endif()
    endif()

    # ── LV2 ───────────────────────────────────────────────────────────────
    if("LV2" IN_LIST PLUGIN_FORMATS AND PULP_HAS_LV2)
        _pulp_add_lv2(${target} "${PLUGIN_PLUGIN_NAME}" "${PLUGIN_BUNDLE_ID}"
                       "${PLUGIN_VERSION}" "${PLUGIN_MANUFACTURER}" "${PLUGIN_CATEGORY}")
    endif()

    # ── AAX ───────────────────────────────────────────────────────────────
    if("AAX" IN_LIST PLUGIN_FORMATS)
        if(NOT APPLE AND NOT WIN32)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): AAX is only supported on macOS and Windows. "
                "Remove AAX from FORMATS when configuring on Linux or Ubuntu.")
        endif()
        # add_subdirectory(Pulp) detects the SDK in its own directory scope.
        # A consumer invoking this function from a sibling must resolve it too.
        if(PULP_ENABLE_AAX AND NOT PULP_HAS_AAX)
            pulp_configure_aax_sdk()
        endif()
        if(PULP_HAS_AAX)
            if(NOT PLUGIN_MANUFACTURER_CODE OR NOT PLUGIN_AAX_PRODUCT_CODE OR NOT PLUGIN_AAX_NATIVE_CODE)
                message(FATAL_ERROR
                    "pulp_add_plugin(${target}): AAX format requires "
                    "MANUFACTURER_CODE, AAX_PRODUCT_CODE, and AAX_NATIVE_CODE")
            endif()

            _pulp_add_aax(${target} "${PLUGIN_PLUGIN_NAME}" "${PLUGIN_BUNDLE_ID}"
                          "${PLUGIN_VERSION}" "${PLUGIN_MANUFACTURER}"
                          "${PLUGIN_CATEGORY}" "${PLUGIN_MANUFACTURER_CODE}"
                          "${PLUGIN_AAX_PRODUCT_CODE}" "${PLUGIN_AAX_NATIVE_CODE}"
                          ${PLUGIN_AAX_HEADLESS})
        endif()
    endif()

    # ── AUv3 ──────────────────────────────────────────────────────────────
    if("AUv3" IN_LIST PLUGIN_FORMATS AND APPLE)
        if(NOT PLUGIN_PLUGIN_CODE OR NOT PLUGIN_MANUFACTURER_CODE)
            message(WARNING "pulp_add_plugin(${target}): AUv3 format requires PLUGIN_CODE and MANUFACTURER_CODE")
        else()
            _pulp_add_auv3(${target} "${PLUGIN_PLUGIN_NAME}" "${PLUGIN_BUNDLE_ID}"
                           "${PLUGIN_VERSION}" "${PLUGIN_MANUFACTURER}"
                           "${PLUGIN_CATEGORY}" "${PLUGIN_PLUGIN_CODE}" "${PLUGIN_MANUFACTURER_CODE}"
                           "${_plugin_accepts_midi}")
        endif()
    endif()

    # ── Standalone ───────────────────────────────────────────────────────
    if("Standalone" IN_LIST PLUGIN_FORMATS)
        _pulp_add_standalone(${target} "${PLUGIN_PLUGIN_NAME}" "${PLUGIN_BUNDLE_ID}" "${PLUGIN_VERSION}" "${PLUGIN_PROCESSOR_FACTORY}")
        if(APPLE AND NOT PULP_IOS AND TARGET ${target}_Standalone)
            _pulp_permissions_standalone(${target})
        endif()
    endif()

    # Entry-point translation units are compiled into each format target, so
    # identity must be present on those targets as well as on the shared core.
    foreach(_pulp_identity_format VST3 CLAP AU LV2 AAX AUv3 Standalone)
        if(TARGET ${target}_${_pulp_identity_format})
            target_compile_definitions(${target}_${_pulp_identity_format} PRIVATE
                PULP_PLUGIN_NAME="${PLUGIN_PLUGIN_NAME}"
                PULP_PLUGIN_VENDOR="${PLUGIN_MANUFACTURER}"
                PULP_PLUGIN_MANUFACTURER="${PLUGIN_MANUFACTURER}"
                PULP_BUNDLE_ID="${PLUGIN_BUNDLE_ID}"
                PULP_PLUGIN_VERSION="${PLUGIN_VERSION}"
                PULP_PLUGIN_EMAIL="${PLUGIN_VENDOR_EMAIL}")
        endif()
    endforeach()

    # ── UI package ───────────────────────────────────────────────────────
    # Every target above that constructs the processor links the package and
    # compiles the generated hook, so Processor::editor_factory() returns the
    # package's factory in each of this plug-in's binaries and no other.
    _pulp_attach_ui_package(${target} "${PLUGIN_UI}")

    # ── Product icon ───────────────────────────────────────────────────
    # ICNS bundles a finished .icns as-is; ICON derives one from a 1024x1024
    # PNG. Applied to every bundle this call created, not just the
    # standalone app, because the plug-in Info.plist templates all carry a
    # CFBundleIconFile key and nothing could fill it: the key shipped
    # substituted from the MACOSX_BUNDLE_ICON_FILE target property, which
    # only pulp_app_icon() set, and that helper is documented for apps and
    # dispatches per-platform (a Windows .rc on a MODULE library). A
    # consumer wanting a branded plug-in therefore had to reach past this
    # API and set the property on `${target}_VST3` and friends by hand --
    # internal target names that are not a public contract. That is the gap
    # this closes.
    #
    # Scope, so nobody reads more into it than it does: on a non-.app bundle
    # macOS does not render CFBundleIconFile at all -- Finder draws the
    # generic bundle icon whatever this writes. The key is filled because
    # the templates declare it and an empty declared key is worse than a
    # filled one, not because an icon will appear. The mechanism that does
    # render is a custom Finder icon (an `Icon\r` resource fork plus a
    # com.apple.FinderInfo xattr), which `codesign --strict` rejects as
    # "resource fork, Finder information, or similar detritus not allowed"
    # and which therefore cannot be used by a signed, notarized product.
    # For artwork inside a host, the VST3 Snapshots convention is the path.
    if(APPLE AND (PLUGIN_ICON OR PLUGIN_ICNS))
        if(PLUGIN_ICON AND PLUGIN_ICNS)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): pass ICON or ICNS, not both.")
        endif()
        set(_pulp_plugin_icon_png "")
        set(_pulp_plugin_icon_icns "")
        if(PLUGIN_ICNS)
            _pulp_icon_abs_path(_pulp_plugin_icon_icns
                "${CMAKE_CURRENT_SOURCE_DIR}" "${PLUGIN_ICNS}")
            if(NOT EXISTS "${_pulp_plugin_icon_icns}")
                message(FATAL_ERROR
                    "pulp_add_plugin(${target}): ICNS not found: "
                    "${_pulp_plugin_icon_icns}")
            endif()
        else()
            _pulp_icon_abs_path(_pulp_plugin_icon_png
                "${CMAKE_CURRENT_SOURCE_DIR}" "${PLUGIN_ICON}")
            if(NOT EXISTS "${_pulp_plugin_icon_png}")
                message(FATAL_ERROR
                    "pulp_add_plugin(${target}): ICON not found: "
                    "${_pulp_plugin_icon_png}")
            endif()
        endif()
        foreach(_pulp_icon_bundle
                ${target}_Standalone ${target}_VST3 ${target}_AU
                ${target}_CLAP ${target}_AAX)
            if(TARGET ${_pulp_icon_bundle})
                _pulp_icon_configure_macos(${_pulp_icon_bundle}
                    "${_pulp_plugin_icon_png}" "${_pulp_plugin_icon_icns}")
            endif()
        endforeach()
    endif()

    # ── Build identity ─────────────────────────────────────────────────
    # pulp-build-info.json in every bundle this call produced, written
    # POST_BUILD so it is sealed by whatever signs the bundle afterwards.
    # The AUv3 framework is skipped by the helper: it is embedded in the
    # extension and host app, which carry their own records.
    foreach(_pulp_build_info_format
            VST3 CLAP AU LV2 AAX AUv3 AUv3Host Standalone)
        _pulp_attach_build_info(${target}
            ${target}_${_pulp_build_info_format} ${_pulp_build_info_format}
            "${PLUGIN_PLUGIN_NAME}" "${PLUGIN_BUNDLE_ID}" "${PLUGIN_VERSION}"
            "${PLUGIN_MANUFACTURER}")
    endforeach()

    # ── Third-party notices ────────────────────────────────────────────
    # ThirdPartyNotices.{json,txt} in every bundle, from its link closure.
    _pulp_attach_third_party_notices(${target} "${PLUGIN_PLUGIN_NAME}")

    _pulp_add_plugin_install_target(${target} "${PLUGIN_PLUGIN_NAME}")

    set(_built_formats)
    foreach(_fmt VST3 CLAP AU AUv3 LV2 AAX Standalone)
        if(TARGET ${target}_${_fmt})
            list(APPEND _built_formats ${_fmt})
        endif()
    endforeach()
    if(_built_formats)
        list(JOIN _built_formats ";" _built_formats_display)
    else()
        set(_built_formats_display "none")
    endif()
    message(STATUS "Pulp plugin: ${target} (formats: ${_built_formats_display})")
endfunction()

# ── pulp_add_plugin_bundle — ONE binary per format hosting MANY plugins ────
#
# The cross-format counterpart to the AU/VST3/CLAP bundle macros: a single
# .vst3 / .clap that exposes N distinct plugins (Expert Sleepers Silent Way
# style). Each format's entry TU (`<fmt>_bundle_entry.cpp` in the source dir)
# uses the bundle macros to register N plugins into one binary; per-plugin
# metadata (category, UI script, and — for AU — component codes) lives in the
# macro calls, not in CMake args. The single-plugin path (`pulp_add_plugin`)
# is unchanged and remains the default (see PULP_PLUGIN_PACKAGING).
#
# v1 supports the internally-enumerating formats CLAP and VST3 (each emits one
# entry symbol whose factory lists N plugins). AU/AUv3/AAX bundles additionally
# need a multi-component Info.plist and multi-symbol export, so they land as a
# separate slice; requesting one here errors with that note rather than emitting
# a silently-single-plugin binary.
#
#   pulp_add_plugin_bundle(MyBundle
#       BUNDLE_NAME  "MyBundle"
#       BUNDLE_ID    "com.example.mybundle"
#       VERSION      "1.0.0"
#       MANUFACTURER "Example"
#       FORMATS      CLAP VST3
#       SOURCES      plugin_a.cpp plugin_b.cpp   # union of the bundled plugins
#   )
function(pulp_add_plugin_bundle target)
    _pulp_resolve_consumer_targets()
    cmake_parse_arguments(BUNDLE
        ""
        "BUNDLE_NAME;BUNDLE_ID;VERSION;MANUFACTURER"
        "FORMATS;SOURCES"
        ${ARGN}
    )
    _pulp_reject_unknown_arguments("pulp_add_plugin_bundle(${target})" "${BUNDLE_UNPARSED_ARGUMENTS}")
    # AU, AUv3 and AAX are recognised so the dedicated "not yet supported"
    # error below explains them.
    _pulp_reject_unknown_formats("pulp_add_plugin_bundle(${target})" "${BUNDLE_FORMATS}"
        VST3 CLAP AU AUv3 AAX)
    if(NOT BUNDLE_BUNDLE_NAME)
        set(BUNDLE_BUNDLE_NAME "${target}")
    endif()
    if(NOT BUNDLE_VERSION)
        set(BUNDLE_VERSION "1.0.0")
    endif()
    if(NOT BUNDLE_MANUFACTURER)
        set(BUNDLE_MANUFACTURER "Unknown")
    endif()

    foreach(_fmt ${BUNDLE_FORMATS})
        if(_fmt STREQUAL "AU" OR _fmt STREQUAL "AUv3" OR _fmt STREQUAL "AAX")
            message(FATAL_ERROR
                "pulp_add_plugin_bundle(${target}): ${_fmt} bundles are not yet "
                "supported. An ${_fmt} bundle needs a multi-component Info.plist and "
                "multi-symbol export (a separate slice). Use CLAP and/or VST3 here.")
        endif()
    endforeach()

    # Multi-plugin bundles are ordinary production artifacts until a future
    # bundle-level capability contract exists. They still receive the same
    # per-format negative scan, so this path cannot bypass strip enforcement.
    _pulp_cache_control_declarations(${target} production-stripped "" FALSE)
    _pulp_configure_control_shipping(
        ${target} "${BUNDLE_BUNDLE_ID}" "${BUNDLE_BUNDLE_NAME}")
    _pulp_configure_plugin_runtime_manifest(${target} "${BUNDLE_BUNDLE_ID}")

    # All bundled plugins' code flows into each format binary. With SOURCES, an
    # OBJECT library carries them; header-only plugins (inline factories pulled in
    # by the per-format entry TU) use an INTERFACE library. Either way the objects
    # reach the binary through the link (target_link_libraries(<fmt> PRIVATE
    # ${target}_Core) in the format functions), so CORE_OBJECTS stays empty —
    # mirroring pulp_add_plugin.
    #
    # A bundle's plug-ins share Pulp's view editor host. An SDK that serves its
    # UI from Vellum has none, so there the bundle builds view-free, as a
    # pulp_add_plugin() with no editor keyword does: its modules link the
    # UI-free format core, and each bundled processor opens the generated
    # parameter editor on Vellum (or its own Processor::editor_factory()).
    _pulp_ui_provider(_pulp_bundle_ui_provider)
    set(_pulp_bundle_format_target "${_PULP_FORMAT_TARGET}")
    set(PULP_${target}_UI_PACKAGE "" CACHE INTERNAL "")
    set(PULP_${target}_NO_EDITOR FALSE CACHE INTERNAL "")
    set(PULP_${target}_EDITOR_FROM_FACTORY FALSE CACHE INTERNAL "")
    if(_pulp_bundle_ui_provider STREQUAL "vellum")
        if(NOT _PULP_FORMAT_CORE_TARGET OR
           ("CLAP" IN_LIST BUNDLE_FORMATS AND PULP_HAS_CLAP AND NOT _PULP_FORMAT_CLAP_CORE_TARGET))
            message(FATAL_ERROR
                "pulp_add_plugin_bundle(${target}): this Pulp SDK serves Pulp::view from "
                "Vellum but does not export Pulp::format-core and Pulp::format-clap-core")
        endif()
        if(NOT COMMAND _pulp_vellum_auto_ui_package)
            include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpVellumEditorPackage.cmake" OPTIONAL)
        endif()
        set(_pulp_bundle_ui "")
        if(COMMAND _pulp_vellum_auto_ui_package)
            _pulp_vellum_auto_ui_package("pulp_add_plugin_bundle(${target})" _pulp_bundle_ui)
        endif()
        set(PULP_${target}_UI_PACKAGE "${_pulp_bundle_ui}" CACHE INTERNAL "")
        set(PULP_${target}_NO_EDITOR TRUE CACHE INTERNAL "")
        set(PULP_${target}_EDITOR_FROM_FACTORY TRUE CACHE INTERNAL "")
        set(_pulp_bundle_format_target "${_PULP_FORMAT_CORE_TARGET}")
    endif()
    if(BUNDLE_SOURCES)
        add_library(${target}_Core OBJECT ${BUNDLE_SOURCES})
        # Linked into shared modules; see pulp_add_plugin's Core library.
        set_target_properties(${target}_Core PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_link_libraries(${target}_Core PUBLIC ${_pulp_bundle_format_target})
        target_include_directories(${target}_Core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(${target}_Core PUBLIC $<$<PLATFORM_ID:Windows>:NOMINMAX=>)
        target_compile_definitions(${target}_Core PRIVATE
            PULP_PLUGIN_NAME="${BUNDLE_BUNDLE_NAME}"
            PULP_BUNDLE_ID="${BUNDLE_BUNDLE_ID}"
            PULP_PLUGIN_VERSION="${BUNDLE_VERSION}")
    else()
        add_library(${target}_Core INTERFACE)
        target_link_libraries(${target}_Core INTERFACE ${_pulp_bundle_format_target})
        target_include_directories(${target}_Core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
        target_compile_definitions(${target}_Core INTERFACE $<$<PLATFORM_ID:Windows>:NOMINMAX=>)
    endif()
    set(PULP_${target}_CORE_OBJECTS "" CACHE INTERNAL "")
    # Bundle formats use the same editor host as ordinary non-native plugins.
    # Keep this per-target selection in lockstep with pulp_add_plugin(): format
    # helpers no longer consult the process-global _PULP_VIEW_TARGET directly.
    set(PULP_${target}_VIEW_TARGET "${_PULP_VIEW_TARGET}" CACHE INTERNAL "")
    # No bundle-wide compile-time UI script: a bundle's plugins each resolve
    # their own editor assets from the keyed registry at runtime, rather than
    # from a single compile-time PULP_UI_SCRIPT_PATH shared by the whole binary.
    set(PULP_${target}_UI_SCRIPT "" CACHE INTERNAL "")

    if("VST3" IN_LIST BUNDLE_FORMATS AND PULP_HAS_VST3)
        _pulp_add_vst3(${target} "${BUNDLE_BUNDLE_NAME}" "${BUNDLE_BUNDLE_ID}"
                        "${BUNDLE_VERSION}" "${BUNDLE_MANUFACTURER}" "Effect")
    endif()
    if("CLAP" IN_LIST BUNDLE_FORMATS AND PULP_HAS_CLAP)
        _pulp_add_clap(${target} "${BUNDLE_BUNDLE_NAME}" "${BUNDLE_BUNDLE_ID}"
                        "${BUNDLE_VERSION}" "${BUNDLE_MANUFACTURER}" "Effect")
    endif()
    _pulp_attach_ui_package(${target} "${PULP_${target}_UI_PACKAGE}")

    set(_built_formats)
    foreach(_fmt VST3 CLAP)
        if(TARGET ${target}_${_fmt})
            list(APPEND _built_formats ${_fmt})
        endif()
    endforeach()
    set(PULP_${target}_SOURCE_GIT_SHA "" CACHE INTERNAL "")
    set(PULP_${target}_SOURCE_GIT_DIRTY "" CACHE INTERNAL "")
    foreach(_fmt IN LISTS _built_formats)
        _pulp_attach_build_info(${target} ${target}_${_fmt} ${_fmt}
            "${BUNDLE_BUNDLE_NAME}" "${BUNDLE_BUNDLE_ID}" "${BUNDLE_VERSION}"
            "${BUNDLE_MANUFACTURER}")
        # Keyed editors have no per-target asset source to carry this.
        _pulp_attach_dev_hot_reload_source(${target}_${_fmt})
    endforeach()
    # Same ThirdPartyNotices.{json,txt} as pulp_add_plugin(), so a multi-plugin
    # bundle does not ship third-party code without its notices.
    _pulp_attach_third_party_notices(${target} "${BUNDLE_BUNDLE_NAME}")
    if(_built_formats)
        list(JOIN _built_formats ";" _built_formats_display)
    else()
        set(_built_formats_display "none")
    endif()
    message(STATUS "Pulp plugin BUNDLE: ${target} (formats: ${_built_formats_display})")
endfunction()
