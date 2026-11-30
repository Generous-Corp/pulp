# PulpVellumUiInTree.cmake: Pulp's UI target names served from an installed
# Vellum SDK inside Pulp's own build tree.
#
# An installed SDK built with PULP_SDK_UI_FROM_VELLUM serves Pulp::view,
# Pulp::canvas, Pulp::render, Pulp::design-import, Pulp::view-audio and
# Pulp::view-tooling from Vellum (PulpVellumUiCompat.cmake, read by
# PulpConfig). PULP_UI_FROM_VELLUM_IN_TREE does the same for the source tree:
# Pulp's own UI directories are left out and the same names, plus their
# lower-case pulp:: aliases, come from the same mapping, so in-tree consumers
# link what an installed-SDK consumer links. It is off by default and changes
# nothing while off.
#
# A consumer that names a skipped target outright is reported by the scan
# below. A consumer behind a configure-time if(TARGET <UI name>) guard would
# instead switch itself off, so those guards outside the skipped directories
# are listed here with what each does in this mode:
#   tools/cli (pulp_cli_force_load_archives)  force-loads only the archives
#       that stay Pulp's own (pulp-runtime, pulp-inspect-protocol); the UI names
#       are Vellum's shared libraries. It refuses only when one of Pulp's own UI
#       archives is still defined, which means the mode was not applied.
#   CMakeLists.txt, the lite editor objects   off by design: they replace members
#       of Pulp's own canvas and view archives, which this mode does not build.
#   tools/cmake/PulpJsBytecode.cmake          takes Pulp::view first, which is the
#       Vellum-backed name here.
#   integrations/pulp-native/examples/metal-probe and
#   integrations/pulp-vellum-components/tests  test-only checks of Pulp's own
#       view archive; nothing to check when it is not built.
# Guards in test/ and examples/ belong to the plan rows that port those trees.
#
# The directories it leaves out are listed once, in
# PULP_VELLUM_IN_TREE_SKIPPED_UI_DIRS, each with the reason, so the list can
# only shrink or grow through a reviewed edit.

include_guard(GLOBAL)

include("${CMAKE_CURRENT_LIST_DIR}/PulpVellumUiCompat.cmake")

# <dir>|<reason>. Vellum provides what each directory provides.
set(PULP_VELLUM_IN_TREE_SKIPPED_UI_DIRS
    "core/canvas|Vellum::MirrorCanvas serves pulp::canvas"
    "core/view|Vellum::MirrorView_core and its script and import layers serve pulp::view, and the editor bridge lives in core/editor_bridge"
    "core/timeline_view|its views build on pulp::view-core, which this mode does not define"
)

# The SDK targets the skipped directories define (or, for
# pulp-standalone-native, that link Pulp::view-native, which stays undefined in
# a Vellum-backed tree because no Vellum view is free of a script engine).
set(PULP_VELLUM_IN_TREE_UI_TARGETS
    pulp-canvas pulp-design-ir pulp-view-core pulp-view-tooling pulp-view-platform
    pulp-view-native pulp-view pulp-view-script pulp-design-import
    pulp-design-import-audio-pack pulp-view-webview pulp-view-webview-backend
    pulp-standalone-native)
# The header subsystems those directories install.
set(PULP_VELLUM_IN_TREE_UI_HEADER_SUBSYSTEMS canvas view)

# <target>|<reason>. Targets that stay defined in this mode but do not build,
# because they still include the view, canvas or 2D renderer headers that Vellum
# now serves under its own names, or link a target that does. The mode takes
# them out of `all` (EXCLUDE_FROM_ALL) and warns once. The scan reports
# each one that is defined as `unbuilt <target>: <reason>`, and
# cmake-vellum-ui-in-tree-real requires that report to equal this list, so a
# target that is removed or renamed must leave it. That test only configures, so
# it cannot see a target that starts building: the list was measured by building
# the mode's `all` with `-k 0` once the format and inspect layers no longer link
# Pulp's view core (nothing else failed), and is re-measured the same way.
# A target that starts building must leave the list: it is out of `all` while
# listed.
set(PULP_VELLUM_IN_TREE_UNBUILT_TARGETS
    # The Standalone application chrome (musical typing, updater). The control
    # host links the view-free pulp-standalone-contract in this mode instead.
    "pulp-standalone|the Standalone chrome includes pulp/view/command_registry.hpp and window_host.hpp"
    # The GPU-only inspector overlay, screenshot and script inspector port. The
    # Standalone control runtime holds its minimal composition in this mode, so
    # it does not link them.
    "pulp-inspect|the overlay, window and domain handlers include pulp/view and pulp/canvas"
    "pulp-inspect-runtime-eval|includes pulp/view/script_inspector_port.hpp"
    "pulp-appearance-audit|links the inspector overlay"
    "pulp-inspect-ui-runtime|control_standalone_ui_adapter.cpp includes pulp/view/pointer_dispatch.hpp, and builds once the adapter takes Vellum's view mirror in this mode"
    # The design-import, design and screenshot tools.
    "pulp-import-design|includes pulp/view/design_ir.hpp"
    "pulp-import-design-cli-policy|part of pulp-import-design"
    "pulp-design-import-bench|includes pulp/view/design_ir.hpp"
    "pulp-design-ir-observe|includes pulp/view/design_ir.hpp"
    "pulp-ui-frames-observe|includes pulp/view headers"
    "pulp-svg-probe|includes pulp/view headers"
    "pulp-annotated-capture|includes pulp/view headers"
    "pulp-annotated-capture-import|includes pulp/view headers"
    "pulp-design-ab|tools/design-ab includes pulp/view headers"
    "pulp-design-debug|tools/design includes pulp/view headers"
    "pulp-screenshot|tools/screenshot includes pulp/view headers"
)

# <header>|<reason>. Headers the install rules would ship in an SDK installed
# from this mode, although a Pulp header they include is not installed there
# (the view, canvas and design headers this mode leaves out) or is itself on
# this list, so including one could only fail to compile. They belong to the
# parts of the format, inspect and render layers that are not ported to Vellum,
# and the install removes them (pulp_vellum_in_tree_drop_installed_headers).
# The installed-SDK smoke requires every one to be absent from the install and
# still present in the source tree, so a ported or deleted header must leave the
# list.
set(PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS
    "pulp/format/app_updates_settings_view.hpp|the native Updates settings group, on Pulp views"
    "pulp/format/detail/au_v2_editor_resize.hpp|AU v2 resize over a ViewBridge editor"
    "pulp/format/detail/standalone_editor_chrome.hpp|the Standalone window chrome"
    "pulp/format/detail/standalone_musical_typing.hpp|the Standalone musical typing keyboard"
    "pulp/format/detail/standalone_updater_menu.hpp|the Standalone updater menu"
    "pulp/format/detail/standalone_window_factory.hpp|the Standalone window factory"
    "pulp/format/editor_idle_pump.hpp|ViewBridge's scripted editor idle pump"
    "pulp/format/editor_ui.hpp|ViewBridge's editor builder"
    "pulp/format/gpu_host_select.hpp|ViewBridge's GPU host selection"
    "pulp/format/panic_target.hpp|the Pulp-view panic button"
    "pulp/format/reload/reloadable_shell.hpp|the reload shell over a Pulp view editor"
    "pulp/format/reload/scripted_ui_swap_unit.hpp|the Pulp scripted UI swap unit"
    "pulp/format/settings_panel.hpp|the Pulp-view settings panel"
    "pulp/format/standalone_settings.hpp|the Pulp-view Standalone settings"
    "pulp/format/view_bridge.hpp|ViewBridge, which format-view does not build in this mode"
    "pulp/format/vst3_plug_view.hpp|the VST3 ViewBridge plug view"
    "pulp/inspect/inspector_overlay.hpp|the inspector overlay (pulp-inspect, unbuilt)"
    "pulp/inspect/inspector_window.hpp|the inspector window (pulp-inspect, unbuilt)"
    "pulp/inspect/motion_inspector.hpp|the motion inspector (pulp-inspect, unbuilt)"
    "pulp/inspect/motion_scrubber.hpp|the motion scrubber (pulp-inspect, unbuilt)"
    "pulp/render/headless_surface.hpp|the 2D renderer's headless surface, which Vellum serves"
    "pulp/render/renderer3d.hpp|the 3D renderer over the 2D renderer's headless surface"
    "pulp/render/skia_surface.hpp|the 2D renderer, which Vellum serves"
    "pulp/render/skp_capture.hpp|the 2D renderer, which Vellum serves"
)

# Entries in the lists below are `|`-separated and must not contain a semicolon,
# which would split one entry into two.
#
# <header>|<row>|<reason>. Headers an SDK installed from this mode keeps although
# one of their Pulp includes is not installed, because a library it ships needs
# them. Each names the cutover row that removes it. The installed-SDK smoke
# requires the headers it finds with unresolved Pulp includes to equal this
# list, so the list only shrinks.
set(PULP_VELLUM_IN_TREE_SDK_ORPHAN_HEADERS
    "pulp/view/editor_bridge.hpp|row 11 (b)|libpulp-editor-bridge.a's header, which includes editor_bridge_attach.hpp only under PULP_EDITOR_BRIDGE_VIEW_ATTACHMENTS, which only Pulp's own pulp::view-tooling sets"
)

# Removes PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS from an install of this tree.
# Deferred to the end of the top-level directory, so it runs after every
# directory's header installs.
function(pulp_vellum_in_tree_drop_installed_headers)
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
        CALL _pulp_vellum_in_tree_drop_installed_headers_now)
endfunction()

function(_pulp_vellum_in_tree_drop_installed_headers_now)
    include(GNUInstallDirs)
    set(_code "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS)
        string(REGEX REPLACE "\\|.*" "" _header "${_entry}")
        string(APPEND _code "file(REMOVE \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_INCLUDEDIR}/${_header}\")\n")
    endforeach()
    install(CODE "${_code}")
endfunction()

# Sets `out` to a JSON record of where the Vellum SDK at `sdk_root` (version
# `version`) came from, for an SDK installed from this tree:
#   pinned-release  staged by bundle_vellum_sdk.py with pulp.lock's digest (the
#                   pulp-sdk-digest.txt beside it equals lock_file's sdk_digest)
#   release         staged by bundle_vellum_sdk.py, another release's digest
#   local           any other Vellum_DIR; its contents are not verified
function(pulp_vellum_in_tree_sdk_provenance sdk_root version lock_file out)
    get_filename_component(_root "${sdk_root}" ABSOLUTE)
    get_filename_component(_staging "${_root}/.." ABSOLUTE)
    set(_lock_tag "")
    set(_lock_digest "")
    if(EXISTS "${lock_file}")
        file(READ "${lock_file}" _lock)
        string(JSON _lock_tag ERROR_VARIABLE _ignored GET "${_lock}" vellum tag)
        string(JSON _lock_digest ERROR_VARIABLE _ignored GET "${_lock}" vellum sdk_digest)
    endif()
    set(_json "{}")
    string(JSON _json SET "${_json}" schema "\"pulp.vellum-sdk-provenance.v1\"")
    string(JSON _json SET "${_json}" version "\"${version}\"")
    set(_marker "${_staging}/pulp-sdk-digest.txt")
    get_filename_component(_staging_name "${_staging}" NAME)
    if(EXISTS "${_marker}" AND _staging_name STREQUAL version)
        file(READ "${_marker}" _digest)
        string(STRIP "${_digest}" _digest)
        if(_digest STREQUAL _lock_digest AND _lock_tag STREQUAL "v${version}")
            set(_source "pinned-release")
        else()
            set(_source "release")
        endif()
        string(JSON _json SET "${_json}" source "\"${_source}\"")
        string(JSON _json SET "${_json}" tag "\"v${version}\"")
        string(JSON _json SET "${_json}" sdk_digest "\"${_digest}\"")
        string(JSON _json SET "${_json}" verified "true")
    else()
        string(JSON _json SET "${_json}" source "\"local\"")
        string(JSON _json SET "${_json}" vellum_sdk "\"${_root}\"")
        string(JSON _json SET "${_json}" verified "false")
    endif()
    if(_lock_tag)
        string(JSON _json SET "${_json}" lock_tag "\"${_lock_tag}\"")
        string(JSON _json SET "${_json}" lock_sdk_digest "\"${_lock_digest}\"")
    endif()
    set(${out} "${_json}" PARENT_SCOPE)
endfunction()

# Sets `out` to TRUE when the in-tree Vellum mode leaves `dir` out.
function(pulp_vellum_in_tree_skips dir out)
    set(_skip FALSE)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_SKIPPED_UI_DIRS)
            string(REPLACE "|" ";" _fields "${_entry}")
            list(GET _fields 0 _dir)
            if(_dir STREQUAL dir)
                set(_skip TRUE)
                list(GET _fields 1 _reason)
                set_property(GLOBAL APPEND PROPERTY PULP_VELLUM_IN_TREE_SKIPPED "${dir}")
                message(STATUS "Pulp UI from Vellum (in tree): skipping ${dir}: ${_reason}")
            endif()
        endforeach()
    endif()
    set(${out} ${_skip} PARENT_SCOPE)
endfunction()

# Defines the Vellum-backed UI names for the whole source tree. Call it from the
# top-level directory, after integrations/, so the Pulp integration packages
# exist. The names are IMPORTED GLOBAL, so directories configured earlier (all
# of core/) resolve them at generate time.
function(pulp_vellum_in_tree_define_ui_targets)
    if(TARGET pulp-view-core)
        message(FATAL_ERROR
            "PULP_UI_FROM_VELLUM_IN_TREE serves the UI names from Vellum, but "
            "pulp-view-core is defined in this tree: Pulp's own view and Vellum's "
            "cannot both back pulp::view")
    endif()
    # The mapping keys on the package names an installed SDK exports; in the
    # source tree those are aliases of the targets the build defines.
    foreach(_pair IN ITEMS
            "pulp-vellum|vellum" "pulp-vellum-audio|vellum-audio"
            "pulp-editor-bridge|editor-bridge" "pulp-gpu-device|gpu-device"
            "pulp-gpu-audio|gpu-audio")
        string(REPLACE "|" ";" _fields "${_pair}")
        list(GET _fields 0 _target)
        list(GET _fields 1 _name)
        if(TARGET "${_target}" AND NOT TARGET "Pulp::${_name}")
            add_library("Pulp::${_name}" ALIAS "${_target}")
        endif()
    endforeach()
    # pulp-format-view holds no ViewBridge in this mode; the Vellum editor
    # adapter serves its editor role. Core cannot name an integration target,
    # so the link is made here, after both are defined.
    if(TARGET pulp-format-view)
        if(NOT TARGET pulp-vellum)
            message(FATAL_ERROR
                "PULP_UI_FROM_VELLUM_IN_TREE: pulp-format-view needs the Vellum "
                "editor adapter, but pulp-vellum is not defined")
        endif()
        target_link_libraries(pulp-format-view PUBLIC pulp::vellum)
    endif()
    # Every core/ directory is configured before this call, so the names must be
    # global for consumers there to resolve them at generate time.
    set(_PULP_VELLUM_UI_COMPAT_GLOBAL TRUE)
    pulp_define_vellum_ui_compat_targets()
    # Every name must be Vellum-backed, and the lower-case alias in-tree
    # consumers spell must be that same target, not a leftover of Pulp's own.
    foreach(_name IN ITEMS canvas render design-import view view-audio view-tooling)
        if(NOT _name IN_LIST PULP_SDK_VELLUM_UI_COMPAT_TARGETS)
            message(FATAL_ERROR
                "PULP_UI_FROM_VELLUM_IN_TREE: Pulp::${_name} is not Vellum-backed. "
                "The Vellum SDK must export its backing targets, and "
                "PULP_ENABLE_PULP_VELLUM and PULP_ENABLE_PULP_VELLUM_AUDIO must be ON.")
        endif()
        get_target_property(_aliased "pulp::${_name}" ALIASED_TARGET)
        if(NOT _aliased STREQUAL "Pulp::${_name}")
            message(FATAL_ERROR
                "PULP_UI_FROM_VELLUM_IN_TREE: pulp::${_name} resolves to '${_aliased}', "
                "not the Vellum-backed Pulp::${_name}")
        endif()
        get_target_property(_links "Pulp::${_name}" INTERFACE_LINK_LIBRARIES)
        message(STATUS "Pulp UI from Vellum (in tree): pulp::${_name} -> ${_links}")
    endforeach()
    # With the GPU on, core/render keeps its device layer in this mode and leaves
    # only the 2D renderer to Vellum, so pulp::gpu-device must stay Pulp's own.
    if(TARGET pulp::gpu-device)
        get_target_property(_device "pulp::gpu-device" ALIASED_TARGET)
        if(NOT _device STREQUAL "pulp-gpu-device")
            message(FATAL_ERROR
                "PULP_UI_FROM_VELLUM_IN_TREE: pulp::gpu-device resolves to '${_device}', "
                "not Pulp's own pulp-gpu-device")
        endif()
        message(STATUS "Pulp UI from Vellum (in tree): pulp::gpu-device stays Pulp's (${_device})")
    endif()
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
        CALL _pulp_vellum_in_tree_report_unported "${CMAKE_SOURCE_DIR}")
    set(PULP_SDK_VELLUM_UI_COMPAT_TARGETS "${PULP_SDK_VELLUM_UI_COMPAT_TARGETS}" PARENT_SCOPE)
endfunction()

# A name Pulp's own UI directories define: pulp-<x>, pulp::<x> or Pulp::<x> for
# a canvas, design-ir, design-import, view or timeline-view target.
set(_PULP_VELLUM_IN_TREE_UI_NAME
    "^(pulp-|pulp::|Pulp::)(canvas|design-ir|design-import|view|timeline-view)(-[a-z0-9-]+)?$")
# The raw 2D renderer target. The mode leaves it out and Vellum serves the
# namespaced pulp::render, so only the plain name is a consumer of something that
# no longer exists (it would link as -lpulp-render and fail at link time).
set(_PULP_VELLUM_IN_TREE_RAW_RENDER_NAME "^pulp-render$")

# Reports, once the whole tree is configured, every target that still names a
# UI target this mode does not define, as
#   Pulp UI from Vellum (in tree): unported <target> -> <name>
# It reads link libraries, include directories and compile definitions, raw
# names and generator expressions alike, so it sees what CMake's own generate
# errors do not: a plain name such as pulp-canvas (which CMake would pass to
# the linker as -lpulp-canvas) and every missing name of a target, not only
# the first.
function(_pulp_vellum_in_tree_report_unported dir)
    _pulp_vellum_directories("${dir}" _dirs)
    set(_found "")
    foreach(_dir IN LISTS _dirs)
        get_property(_targets DIRECTORY "${_dir}" PROPERTY BUILDSYSTEM_TARGETS)
        foreach(_target IN LISTS _targets)
            foreach(_property IN ITEMS LINK_LIBRARIES INTERFACE_LINK_LIBRARIES
                    INCLUDE_DIRECTORIES INTERFACE_INCLUDE_DIRECTORIES
                    COMPILE_DEFINITIONS INTERFACE_COMPILE_DEFINITIONS
                    LINK_OPTIONS INTERFACE_LINK_OPTIONS)
                get_target_property(_value "${_target}" ${_property})
                if(NOT _value)
                    continue()
                endif()
                foreach(_item IN LISTS _value)
                    _pulp_vellum_link_tokens("${_item}" _tokens)
                    foreach(_token IN LISTS _tokens)
                        # Every name the skipped directories would define counts,
                        # in its pulp-, pulp:: or Pulp:: spelling, not only the
                        # families the pattern above covers (pulp-standalone-native).
                        string(REGEX REPLACE "^(pulp::|Pulp::)" "pulp-" _plain "${_token}")
                        if((_token MATCHES "${_PULP_VELLUM_IN_TREE_UI_NAME}"
                                OR _token MATCHES "${_PULP_VELLUM_IN_TREE_RAW_RENDER_NAME}"
                                OR _plain IN_LIST PULP_VELLUM_IN_TREE_UI_TARGETS)
                                AND NOT TARGET "${_token}")
                            list(APPEND _found "${_target} -> ${_token}")
                        endif()
                    endforeach()
                endforeach()
            endforeach()
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES _found)
    list(SORT _found)
    foreach(_entry IN LISTS _found)
        message(STATUS "Pulp UI from Vellum (in tree): unported ${_entry}")
    endforeach()
    # The unbuilt targets stay defined, so a test or tool that names them still
    # configures, but they leave `all`, and so does every target that depends on
    # one (it could not build either): a plain build of a configured tree must
    # not stop on them.
    set(_unbuilt "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS)
        string(REPLACE "|" ";" _fields "${_entry}")
        list(GET _fields 0 _target)
        list(GET _fields 1 _reason)
        if(TARGET "${_target}")
            message(STATUS "Pulp UI from Vellum (in tree): unbuilt ${_target}: ${_reason}")
            list(APPEND _unbuilt "${_target}")
        endif()
    endforeach()
    _pulp_vellum_in_tree_dependents("${dir}" "${_unbuilt}" _followers)
    foreach(_target IN LISTS _unbuilt _followers)
        set_property(TARGET "${_target}" PROPERTY EXCLUDE_FROM_ALL TRUE)
    endforeach()
    if(_unbuilt)
        list(LENGTH _unbuilt _unbuilt_count)
        list(JOIN _unbuilt ", " _unbuilt_names)
        set(_follow_text "")
        if(_followers)
            list(LENGTH _followers _follower_count)
            list(JOIN _followers ", " _follower_names)
            set(_follow_text ", and ${_follower_count} that depend on them: ${_follower_names}")
        endif()
        message(WARNING
            "PULP_UI_FROM_VELLUM_IN_TREE: ${_unbuilt_count} targets stay defined but are left "
            "out of `all` because they do not build in this mode yet: ${_unbuilt_names}${_follow_text}")
    endif()
    # With the GPU on, the retained device layer is only usable by a tree that
    # generates, so the GPU stays off while any consumer is unported. The refusal
    # lifts by itself once the scan above finds none.
    if(_found AND PULP_ENABLE_GPU)
        list(JOIN _found "\n  " _list)
        message(FATAL_ERROR
            "PULP_UI_FROM_VELLUM_IN_TREE needs PULP_ENABLE_GPU=OFF while consumers still "
            "link a UI target this mode leaves out:\n  ${_list}\n"
            "Port them first; the GPU-on mode is allowed once none is left.")
    endif()
endfunction()

# Sets `out` to every target under `dir` that depends, directly or through
# another, on one of `targets`: by linking it (aliases resolved), through
# add_dependencies(), or as the control-shipping scan of its artifact.
function(_pulp_vellum_in_tree_dependents dir targets out)
    _pulp_vellum_directories("${dir}" _dirs)
    set(_candidates "")
    foreach(_dir IN LISTS _dirs)
        get_property(_in_dir DIRECTORY "${_dir}" PROPERTY BUILDSYSTEM_TARGETS)
        list(APPEND _candidates ${_in_dir})
    endforeach()
    set(_excluded ${targets})
    set(_followers "")
    set(_changed TRUE)
    while(_changed)
        set(_changed FALSE)
        foreach(_target IN LISTS _excluded)
            set(_scan_var "PULP_${_target}_CONTROL_SHIPPING_SCAN_TARGET")
            if(DEFINED ${_scan_var} AND TARGET "${${_scan_var}}"
                    AND NOT "${${_scan_var}}" IN_LIST _excluded)
                list(APPEND _excluded "${${_scan_var}}")
                list(APPEND _followers "${${_scan_var}}")
                set(_changed TRUE)
            endif()
        endforeach()
        foreach(_target IN LISTS _candidates)
            if(_target IN_LIST _excluded)
                continue()
            endif()
            set(_deps "")
            foreach(_property IN ITEMS LINK_LIBRARIES MANUALLY_ADDED_DEPENDENCIES)
                get_target_property(_value "${_target}" ${_property})
                if(_value)
                    foreach(_item IN LISTS _value)
                        _pulp_vellum_link_tokens("${_item}" _tokens)
                        list(APPEND _deps ${_tokens})
                    endforeach()
                endif()
            endforeach()
            foreach(_dep IN LISTS _deps)
                if(NOT TARGET "${_dep}")
                    continue()
                endif()
                get_target_property(_real "${_dep}" ALIASED_TARGET)
                if(NOT _real)
                    set(_real "${_dep}")
                endif()
                if(_real IN_LIST _excluded)
                    list(APPEND _excluded "${_target}")
                    list(APPEND _followers "${_target}")
                    set(_changed TRUE)
                    break()
                endif()
            endforeach()
        endforeach()
    endwhile()
    set(${out} "${_followers}" PARENT_SCOPE)
endfunction()

# Removes the UI targets the skipped directories would have defined from the
# SDK export list `list_var`. A listed name that is still a target is refused:
# Pulp's own UI and Vellum's must not both be exported.
function(pulp_vellum_in_tree_drop_ui_targets list_var)
    set(_targets ${${list_var}})
    foreach(_target IN LISTS PULP_VELLUM_IN_TREE_UI_TARGETS)
        if(TARGET "${_target}")
            message(FATAL_ERROR
                "PULP_UI_FROM_VELLUM_IN_TREE: ${_target} is defined in this tree, "
                "but this mode serves the UI from Vellum and must not export Pulp's own")
        endif()
        list(REMOVE_ITEM _targets "${_target}")
    endforeach()
    set(${list_var} "${_targets}" PARENT_SCOPE)
endfunction()

# Sets `out` to TRUE when this tree uses the mode and `target` is defined but
# does not build in it (PULP_VELLUM_IN_TREE_UNBUILT_TARGETS). An install rule
# for such a target would fail, since its artifact is never produced.
function(pulp_vellum_in_tree_unbuilt target out)
    set(_unbuilt FALSE)
    if(PULP_UI_FROM_VELLUM_IN_TREE AND TARGET "${target}")
        foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS)
            string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
            if(_name STREQUAL target)
                set(_unbuilt TRUE)
            endif()
        endforeach()
    endif()
    set(${out} ${_unbuilt} PARENT_SCOPE)
endfunction()

# Removes from the SDK export list `list_var` every target the mode does not
# build: the listed unbuilt targets and every target that depends on one. They
# are not part of an SDK installed from this tree. Each one dropped is named
# once. Once the tree is configured, an exported target that the mode left out
# of `all` is refused, so a target that only becomes unbuilt later in the
# configure cannot reach the install either.
function(pulp_vellum_in_tree_drop_unbuilt_targets list_var)
    set(_targets ${${list_var}})
    set(_unbuilt "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS)
        string(REGEX REPLACE "\\|.*" "" _name "${_entry}")
        if(TARGET "${_name}")
            list(APPEND _unbuilt "${_name}")
        endif()
    endforeach()
    _pulp_vellum_in_tree_dependents("${CMAKE_SOURCE_DIR}" "${_unbuilt}" _followers)
    set(_dropped "")
    foreach(_target IN LISTS _unbuilt _followers)
        if(_target IN_LIST _targets)
            list(REMOVE_ITEM _targets "${_target}")
            list(APPEND _dropped "${_target}")
        endif()
    endforeach()
    if(_dropped)
        list(JOIN _dropped ", " _names)
        message(STATUS "Pulp UI from Vellum (in tree): not exported, as they do not build in this mode: ${_names}")
    endif()
    set_property(GLOBAL PROPERTY PULP_VELLUM_IN_TREE_EXPORTED "${_targets}")
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
        CALL _pulp_vellum_in_tree_check_exported)
    set(${list_var} "${_targets}" PARENT_SCOPE)
endfunction()

# Deferred after the unbuilt marking: an exported target the mode took out of
# `all` would make `cmake --install` stop on a missing archive.
function(_pulp_vellum_in_tree_check_exported)
    get_property(_targets GLOBAL PROPERTY PULP_VELLUM_IN_TREE_EXPORTED)
    set(_bad "")
    foreach(_target IN LISTS _targets)
        if(TARGET "${_target}")
            get_target_property(_excluded "${_target}" EXCLUDE_FROM_ALL)
            if(_excluded)
                list(APPEND _bad "${_target}")
            endif()
        endif()
    endforeach()
    if(_bad)
        list(JOIN _bad ", " _names)
        message(FATAL_ERROR
            "PULP_UI_FROM_VELLUM_IN_TREE: the SDK exports ${_names}, which this mode does not "
            "build; add each to PULP_VELLUM_IN_TREE_UNBUILT_TARGETS or port it")
    endif()
endfunction()

# Removes the header subsystems of the skipped directories from `list_var`.
function(pulp_vellum_in_tree_drop_ui_headers list_var)
    set(_subsystems ${${list_var}})
    list(REMOVE_ITEM _subsystems ${PULP_VELLUM_IN_TREE_UI_HEADER_SUBSYSTEMS})
    set(${list_var} "${_subsystems}" PARENT_SCOPE)
endfunction()
