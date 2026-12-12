# PulpVellumUiCompat.cmake: Vellum-backed compatibility targets for the Pulp
# UI names an installed SDK consumer links.
#
# Downstream plug-ins link Pulp::view, Pulp::canvas, Pulp::render,
# Pulp::design-import, Pulp::view-audio and Pulp::view-tooling. Vellum owns the
# implementations behind the first four and installs them as its mirror
# targets; the last two are served by Pulp's own Vellum integration packages.
# In an SDK built
# without Pulp's own UI libraries (PULP_SDK_UI_FROM_VELLUM, which PulpConfig
# checks before including this file), pulp_define_vellum_ui_compat_targets()
# defines each name as an INTERFACE IMPORTED target that links the matching
# Vellum targets, plus the lower-case pulp:: alias the in-tree build provides.
#
# Pulp::view-audio is the audio widgets, and maps to Pulp::vellum-audio
# (integrations/pulp-vellum-audio). Pulp::view-tooling is the editor bridge,
# inspector and screenshot layer. EditorBridge's dispatch core (handlers, JSON
# and WebView message dispatch) is Pulp::editor-bridge, a view-free Pulp target
# that pulp/view/editor_bridge.hpp belongs to; the inspector and screenshot
# surfaces are defined in the provider library behind Vellum::MirrorView_core
# (vellum::view::InspectorFacts, capture_view, has_screenshot_backend), plus the
# script inspector port when the scripted view is present. Pulp::vellum is the
# parameter bridge. A name whose package the SDK does not export stays undefined.
#
# Two guards keep it from ever standing in for part of Pulp's own UI: nothing
# is defined while Pulp::view-core is exported, and a name Pulp still exports
# is left alone.
#
# Pulp::view-native is not defined. It promises a view with no JavaScript
# engine linked, and every Vellum view target carries the provider library,
# which contains one. A consumer that links Pulp::view-native in this SDK is
# refused at configure with that reason (see
# _pulp_vellum_check_view_native_unused) rather than given a script engine.
#
# The caller loads the Vellum package first. A name whose Vellum backing target
# is missing stays undefined, so a consumer fails at generate time on that name
# instead of linking an empty interface.
#
# PULP_SDK_VELLUM_UI_COMPAT_TARGETS lists, in the caller's scope, the names that
# are Vellum-backed: every Pulp:: UI target whose PULP_UI_PROVIDER is "vellum",
# so a second find_package(Pulp) reports the same list as the first.
#
# One GPU device layer per binary. Vellum's provider library, which every
# Vellum-backed name links, carries its own gpu_runtime and Dawn and exports
# both the gpu_runtime:: API and the wgpu C API. In an SDK built with Pulp's
# own UI, Pulp::gpu-device and Pulp::gpu-audio (and Pulp::host through
# Pulp::gpu-audio) link Pulp's static gpu_runtime instead. A binary that links
# both holds two device layers with separate device, bootstrap and logging
# state. The provider keeps its Dawn bootstrap registry and Skia log bridge
# internal, so the static side cannot be pointed at it; configure refuses such a
# binary instead. In an SDK whose UI comes from Vellum, Pulp::gpu-device and
# Pulp::gpu-audio link the provider itself (core/render, core/gpu_audio), so
# they are on the provider's side. Each is classified by what its link closure
# reaches, not by its name. The check runs when the directory that called
# find_package(Pulp) finishes, over every executable, shared library and
# module defined in it or below it.

include_guard(GLOBAL)

set(_PULP_VELLUM_GPU_OWNER_STATIC
    "Pulp's static gpu_runtime (VellumGpuRuntime::Device and its Dawn)")
set(_PULP_VELLUM_GPU_OWNER_PROVIDER
    "the gpu_runtime and Dawn inside Vellum's provider library")

function(_pulp_vellum_skia_dawn_target out)
    set(${out} Vellum::SkiaDawnProvider PARENT_SCOPE)
endfunction()

# Splits one link item, generator expressions included, into the names it may
# refer to. Conditions are not evaluated, so a conditional dependency counts.
# Every generator-expression wrapper, however deeply nested, is stripped down to
# its words: `$<$<CONFIG:Debug>:Pulp::gpu-device>` yields CONFIG, Debug and
# Pulp::gpu-device. The condition words come along as candidates too; a word
# that is not a target is skipped by the walk, so over-collecting is harmless.
# A single colon separates a wrapper from its value, while "::" belongs to a
# namespaced target name and is kept whole.
function(_pulp_vellum_link_tokens item out)
    string(REPLACE "::" "@PULP_NS@" _text "${item}")
    string(REGEX REPLACE "[$<>,:;]+" ";" _text "${_text}")
    set(_tokens "")
    foreach(_token IN LISTS _text)
        string(REPLACE "@PULP_NS@" "::" _token "${_token}")
        if(NOT _token STREQUAL "")
            list(APPEND _tokens "${_token}")
        endif()
    endforeach()
    set(${out} "${_tokens}" PARENT_SCOPE)
endfunction()

# Marks `target` as an owner of one GPU device layer. In a source tree the
# package names are aliases (PulpVellumUiInTree.cmake), and a property can only
# be set on the target an alias names.
function(_pulp_vellum_mark_gpu_runtime_owner target owner)
    get_target_property(_real "${target}" ALIASED_TARGET)
    if(NOT _real)
        set(_real "${target}")
    endif()
    set_property(TARGET "${_real}" PROPERTY PULP_GPU_RUNTIME_OWNER ${owner})
endfunction()

function(_pulp_vellum_mark_gpu_runtime_owners)
    foreach(_target IN ITEMS VellumGpuRuntime::Device VellumGpuRuntime::Bootstrap
            VellumGpuRuntime::SkiaLogBridge)
        if(TARGET "${_target}")
            _pulp_vellum_mark_gpu_runtime_owner("${_target}" static)
        endif()
    endforeach()
    _pulp_vellum_skia_dawn_target(_provider_target)
    if(TARGET "${_provider_target}")
        _pulp_vellum_mark_gpu_runtime_owner("${_provider_target}" provider)
    endif()
    # Pulp's GPU names take the side their link closure reaches, so a binary
    # is named by the Pulp target it links. Only a closure that reaches the
    # provider and nothing static is the provider's; anything else, including a
    # closure that reaches neither (the device package not loaded), stays
    # static, as these names always were.
    foreach(_target IN ITEMS Pulp::gpu-device Pulp::gpu-audio)
        if(TARGET "${_target}")
            _pulp_vellum_gpu_owners_of("${_target}" _static _provider)
            if(_provider AND NOT _static)
                _pulp_vellum_mark_gpu_runtime_owner("${_target}" provider)
            else()
                _pulp_vellum_mark_gpu_runtime_owner("${_target}" static)
            endif()
        endif()
    endforeach()
    foreach(_name IN LISTS ARGN)
        _pulp_vellum_mark_gpu_runtime_owner("Pulp::${_name}" provider)
        get_target_property(_backing "Pulp::${_name}" INTERFACE_LINK_LIBRARIES)
        foreach(_target IN LISTS _backing)
            if(_target MATCHES "^Vellum::" AND TARGET "${_target}")
                _pulp_vellum_mark_gpu_runtime_owner("${_target}" provider)
            endif()
        endforeach()
    endforeach()
endfunction()

function(_pulp_vellum_directories dir out)
    set(_all "${dir}")
    get_property(_children DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_child IN LISTS _children)
        _pulp_vellum_directories("${_child}" _below)
        list(APPEND _all ${_below})
    endforeach()
    set(${out} "${_all}" PARENT_SCOPE)
endfunction()

# Sets `out_static` and `out_provider` to the first target in the link closure
# of `item` that owns each device layer, or to "" when none does.
function(_pulp_vellum_gpu_owners_of item out_static out_provider)
    _pulp_vellum_link_tokens("${item}" _queue)
    set(_seen "")
    set(_static "")
    set(_provider "")
    while(NOT "${_queue}" STREQUAL "")
        list(POP_FRONT _queue _dep)
        if(NOT TARGET "${_dep}" OR "${_dep}" IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen "${_dep}")
        get_target_property(_real "${_dep}" ALIASED_TARGET)
        if(NOT _real)
            set(_real "${_dep}")
        endif()
        get_target_property(_owner "${_real}" PULP_GPU_RUNTIME_OWNER)
        if(_owner STREQUAL "static" AND NOT _static)
            set(_static "${_dep}")
        elseif(_owner STREQUAL "provider" AND NOT _provider)
            set(_provider "${_dep}")
        endif()
        get_target_property(_next "${_real}" INTERFACE_LINK_LIBRARIES)
        # A target without link interface reads back as <name>-NOTFOUND. Queued as
        # a token it would make the whole queue read false and end the walk before
        # a later owner was visited.
        if(NOT _next)
            set(_next "")
        endif()
        # A shared or module library keeps its PRIVATE dependencies inside the
        # binary, so they are in LINK_LIBRARIES and never in the interface.
        get_target_property(_dep_type "${_real}" TYPE)
        if(_dep_type MATCHES "^(SHARED_LIBRARY|MODULE_LIBRARY)$")
            get_target_property(_own_links "${_real}" LINK_LIBRARIES)
            if(_own_links)
                list(APPEND _next ${_own_links})
            endif()
        endif()
        foreach(_next_item IN LISTS _next)
            _pulp_vellum_link_tokens("${_next_item}" _next_tokens)
            list(APPEND _queue ${_next_tokens})
        endforeach()
    endwhile()
    set(${out_static} "${_static}" PARENT_SCOPE)
    set(${out_provider} "${_provider}" PARENT_SCOPE)
endfunction()

# "X" when the binary links the owner itself, "X (through Y)" otherwise.
function(_pulp_vellum_gpu_route root owner out)
    if(root STREQUAL owner)
        set(${out} "${owner}" PARENT_SCOPE)
    else()
        set(${out} "${owner} (through ${root})" PARENT_SCOPE)
    endif()
endfunction()

function(_pulp_vellum_check_gpu_runtime_owners dir)
    _pulp_vellum_directories("${dir}" _dirs)
    foreach(_dir IN LISTS _dirs)
        get_property(_targets DIRECTORY "${_dir}" PROPERTY BUILDSYSTEM_TARGETS)
        foreach(_target IN LISTS _targets)
            get_target_property(_type "${_target}" TYPE)
            if(NOT _type MATCHES "^(EXECUTABLE|SHARED_LIBRARY|MODULE_LIBRARY)$")
                continue()
            endif()
            get_target_property(_links "${_target}" LINK_LIBRARIES)
            if(NOT _links)
                continue()
            endif()
            set(_static_route "")
            set(_provider_route "")
            foreach(_item IN LISTS _links)
                _pulp_vellum_link_tokens("${_item}" _roots)
                foreach(_root IN LISTS _roots)
                    _pulp_vellum_gpu_owners_of("${_root}" _static _provider)
                    if(_static AND NOT _static_route)
                        _pulp_vellum_gpu_route("${_root}" "${_static}" _static_route)
                    endif()
                    if(_provider AND NOT _provider_route)
                        _pulp_vellum_gpu_route("${_root}" "${_provider}" _provider_route)
                    endif()
                endforeach()
            endforeach()
            if(_static_route AND _provider_route)
                message(FATAL_ERROR
                    "Pulp: ${_target} links two GPU device layers: "
                    "${_PULP_VELLUM_GPU_OWNER_STATIC} from ${_static_route}, and "
                    "${_PULP_VELLUM_GPU_OWNER_PROVIDER} from ${_provider_route}. "
                    "A binary may hold only one. In an SDK that serves its UI "
                    "targets from Vellum, link either those UI targets or "
                    "Pulp::gpu-device, Pulp::gpu-audio and Pulp::host, not both.")
            endif()
        endforeach()
    endforeach()
endfunction()

# Refuses every target in `dir` or below that links Pulp::view-native (or its
# lower-case alias) directly, before generation reports the missing target
# without saying why it is missing.
function(_pulp_vellum_check_view_native_unused dir)
    _pulp_vellum_directories("${dir}" _dirs)
    foreach(_dir IN LISTS _dirs)
        get_property(_targets DIRECTORY "${_dir}" PROPERTY BUILDSYSTEM_TARGETS)
        foreach(_target IN LISTS _targets)
            set(_links "")
            foreach(_property IN ITEMS LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
                get_target_property(_value "${_target}" ${_property})
                if(_value)
                    list(APPEND _links ${_value})
                endif()
            endforeach()
            foreach(_item IN LISTS _links)
                _pulp_vellum_link_tokens("${_item}" _tokens)
                foreach(_name IN ITEMS Pulp::view-native pulp::view-native)
                    if(_name IN_LIST _tokens AND NOT TARGET "${_name}")
                        message(FATAL_ERROR
                            "Pulp: ${_target} links ${_name}, which this SDK does not "
                            "define. Pulp::view-native is the view with no JavaScript "
                            "engine linked; this SDK serves its UI targets from Vellum, "
                            "whose view library carries a script engine, so it cannot "
                            "keep that promise. Link Pulp::view (the Vellum-backed view, "
                            "script engine included), or build against a Pulp SDK that "
                            "ships Pulp's own UI for a JS-free native view.")
                    endif()
                endforeach()
            endforeach()
        endforeach()
    endforeach()
endfunction()

function(_pulp_vellum_ui_compat_define name)
    cmake_parse_arguments(PARSE_ARGV 1 _compat "" "" "REQUIRES;OPTIONAL")
    set(_target "Pulp::${name}")
    if(TARGET "${_target}")
        return()
    endif()
    foreach(_dependency IN LISTS _compat_REQUIRES)
        if(NOT TARGET "${_dependency}")
            return()
        endif()
    endforeach()
    set(_links ${_compat_REQUIRES})
    foreach(_dependency IN LISTS _compat_OPTIONAL)
        if(TARGET "${_dependency}")
            list(APPEND _links "${_dependency}")
        endif()
    endforeach()
    add_library("${_target}" INTERFACE IMPORTED)
    # In a source tree (PulpVellumUiInTree.cmake) the names are defined after
    # the directories that link them, so they must be global to resolve there;
    # the alias below inherits that. An installed SDK leaves them directory-scoped.
    if(_PULP_VELLUM_UI_COMPAT_GLOBAL)
        set_property(TARGET "${_target}" PROPERTY IMPORTED_GLOBAL TRUE)
    endif()
    set_target_properties("${_target}" PROPERTIES
        INTERFACE_LINK_LIBRARIES "${_links}"
        INTERFACE_COMPILE_FEATURES cxx_std_20
        PULP_UI_PROVIDER vellum)
    if(NOT TARGET "pulp::${name}")
        add_library("pulp::${name}" ALIAS "${_target}")
    endif()
endfunction()

# Pulp::vellum is the Pulp-owned editor bridge (format-core plus the Vellum
# parameter ports). It rides along with the view names when the SDK exports
# it, because those are the names a plug-in editor links.
function(pulp_define_vellum_ui_compat_targets)
    if(NOT TARGET Pulp::view-core)
        _pulp_vellum_ui_compat_define(canvas
            REQUIRES Vellum::MirrorCanvas)
        # Pulp::render also carries Pulp's GPU device layer when that layer is
        # Vellum's provider library (plus the Dawn bootstrap Pulp registers as
        # it loads), so a consumer that reaches GpuCompute or GpuSurface through
        # Pulp::render alone still gets a device. A device layer that reaches
        # Pulp's static gpu_runtime would be a second one beside the UI, so it
        # is left out. An installed SDK exports it as Pulp::gpu-device; a source
        # tree defines pulp-gpu-device.
        _pulp_vellum_mark_gpu_runtime_owners()
        set(_pulp_compat_render_device "")
        foreach(_pulp_compat_device IN ITEMS Pulp::gpu-device pulp-gpu-device)
            if(TARGET "${_pulp_compat_device}")
                _pulp_vellum_gpu_owners_of("${_pulp_compat_device}" _pulp_static _pulp_provider)
                if(_pulp_provider AND NOT _pulp_static)
                    set(_pulp_compat_render_device "${_pulp_compat_device}")
                endif()
                break()
            endif()
        endforeach()
        _pulp_vellum_ui_compat_define(render
            REQUIRES Vellum::MirrorRender_2d
            OPTIONAL ${_pulp_compat_render_device})
        _pulp_vellum_ui_compat_define(design-import
            REQUIRES Vellum::MirrorDesign_import)
        _pulp_vellum_ui_compat_define(view-audio
            REQUIRES Pulp::vellum-audio)
        _pulp_vellum_ui_compat_define(view-tooling
            REQUIRES Vellum::MirrorView_core Pulp::vellum Pulp::editor-bridge
            OPTIONAL Vellum::MirrorView_script)
        # The umbrella keeps the importer, the scripted view and the audio and
        # tooling layers, as Pulp::view does in an SDK built with them. It is
        # defined after the two names it links so their presence is known.
        _pulp_vellum_ui_compat_define(view
            REQUIRES Vellum::MirrorView_core Vellum::MirrorDesign_import
            OPTIONAL Vellum::MirrorView_script Pulp::vellum Pulp::view-audio Pulp::view-tooling)
    endif()
    set(_defined "")
    foreach(_name IN ITEMS canvas render design-import view view-audio view-tooling)
        if(TARGET "Pulp::${_name}")
            get_target_property(_provider "Pulp::${_name}" PULP_UI_PROVIDER)
            if(_provider STREQUAL "vellum")
                list(APPEND _defined "${_name}")
            endif()
        endif()
    endforeach()
    if(_defined)
        _pulp_vellum_mark_gpu_runtime_owners(${_defined})
        get_property(_armed DIRECTORY PROPERTY _PULP_VELLUM_GPU_OWNER_CHECK)
        if(NOT _armed)
            set_property(DIRECTORY PROPERTY _PULP_VELLUM_GPU_OWNER_CHECK ON)
            cmake_language(DEFER DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                CALL _pulp_vellum_check_gpu_runtime_owners "${CMAKE_CURRENT_SOURCE_DIR}")
            cmake_language(DEFER DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                CALL _pulp_vellum_check_view_native_unused "${CMAKE_CURRENT_SOURCE_DIR}")
        endif()
    endif()
    set(PULP_SDK_VELLUM_UI_COMPAT_TARGETS "${_defined}" PARENT_SCOPE)
endfunction()
