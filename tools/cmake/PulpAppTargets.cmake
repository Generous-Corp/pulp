# PulpAppTargets.cmake — standalone audio app + generic app targets.
#
# App-target helpers shared by source builds and installed SDK consumers.
# Both `_pulp_add_standalone` (the standalone audio-host shell used by
# `pulp_add_plugin(... FORMATS standalone)`) and `pulp_add_app`
# (generic non-plugin Pulp apps) live here.
# Pulp's standalone hosts (pulp::standalone, pulp::standalone-native and the
# view-free pulp::standalone-contract) are three builds of one StandaloneApp, so
# a target linking the contract host and a view host gets two definitions of
# every StandaloneApp member and the linker silently keeps whichever archive
# comes first. Fails configure when `target`'s link closure holds both.
function(_pulp_check_standalone_hosts target)
    if(NOT TARGET "${target}")
        return()
    endif()
    set(_seen "")
    set(_frontier "${target}")
    set(_view_hosts "")
    set(_contract FALSE)
    while(_frontier)
        set(_next "")
        foreach(_current IN LISTS _frontier)
            get_target_property(_aliased "${_current}" ALIASED_TARGET)
            if(_aliased)
                set(_current "${_aliased}")
            endif()
            if(_current IN_LIST _seen)
                continue()
            endif()
            list(APPEND _seen "${_current}")
            if(_current MATCHES "(^|::|-)standalone-contract$")
                set(_contract TRUE)
            elseif(_current MATCHES "(^|::|-)standalone(-native)?$")
                list(APPEND _view_hosts "${_current}")
            endif()
            set(_entries "")
            get_target_property(_type "${_current}" TYPE)
            get_target_property(_imported "${_current}" IMPORTED)
            if(NOT _type STREQUAL "INTERFACE_LIBRARY" AND NOT _imported)
                get_target_property(_direct "${_current}" LINK_LIBRARIES)
                if(_direct)
                    list(APPEND _entries ${_direct})
                endif()
            endif()
            get_target_property(_interface "${_current}" INTERFACE_LINK_LIBRARIES)
            if(_interface)
                list(APPEND _entries ${_interface})
            endif()
            foreach(_entry IN LISTS _entries)
                string(REGEX REPLACE "^\\$<LINK_ONLY:(.*)>$" "\\1" _entry "${_entry}")
                if(TARGET "${_entry}" AND NOT _entry IN_LIST _seen)
                    list(APPEND _next "${_entry}")
                endif()
            endforeach()
        endforeach()
        set(_frontier "${_next}")
    endwhile()
    if(_contract AND _view_hosts)
        list(REMOVE_DUPLICATES _view_hosts)
        list(JOIN _view_hosts ", " _view_text)
        message(FATAL_ERROR
            "${target} links both pulp::standalone-contract (the view-free standalone of a "
            "UI <package> plug-in) and ${_view_text}. They are two builds of the same "
            "StandaloneApp; link one. A UI package plug-in's standalone gets the view-free "
            "host, so it must not also link Pulp's view standalone.")
    endif()
endfunction()

# The generated registrar of a view-free standalone: a definition of
# pulp::format::detail::install_standalone_panels() that installs the panel
# factories UI integrations have announced. An integration announces one by
# appending "<target>|<header>|<function>" to the global property
# PULP_STANDALONE_PANEL_PROVIDERS from its own CMake, where <function> is a
# callable returning bool that installs its StandalonePanelFactory. An
# integration that ships in the SDK also declares it as an exported target
# property, PULP_STANDALONE_PANEL_PROVIDER = "<header>|<function>", and the
# installed PulpConfig.cmake turns that into the same global entry, because an
# installed SDK consumer never runs the integration's own CMakeLists.txt. The
# standalone calls the registrar before it builds its panels, so the factory is
# installed by an explicit call and not by a static-init object an archive could
# drop. Adds nothing when no integration announced a provider.
# Appends an imported SDK target's PULP_STANDALONE_PANEL_PROVIDER to the global
# provider list under its lower-case `pulp::` alias, the form the registrar
# links. Does nothing for a target that does not exist or declares none.
function(_pulp_announce_standalone_panel_provider imported)
    if(NOT TARGET "${imported}")
        return()
    endif()
    get_target_property(_declared "${imported}" PULP_STANDALONE_PANEL_PROVIDER)
    if(NOT _declared)
        return()
    endif()
    string(REGEX REPLACE "^Pulp::" "pulp::" _alias "${imported}")
    set_property(GLOBAL APPEND PROPERTY PULP_STANDALONE_PANEL_PROVIDERS
        "${_alias}|${_declared}")
endfunction()

function(_pulp_add_standalone_panel_registrar exe)
    get_property(_providers GLOBAL PROPERTY PULP_STANDALONE_PANEL_PROVIDERS)
    set(_includes "")
    set(_calls "")
    foreach(_provider IN LISTS _providers)
        string(REPLACE "|" ";" _parts "${_provider}")
        list(GET _parts 0 _provider_target)
        list(GET _parts 1 _provider_header)
        list(GET _parts 2 _provider_function)
        if(NOT TARGET ${_provider_target})
            continue()
        endif()
        string(APPEND _includes "#include <${_provider_header}>\n")
        string(APPEND _calls " ${_provider_function}();")
        target_link_libraries(${exe} PRIVATE ${_provider_target})
    endforeach()
    if(NOT _calls)
        return()
    endif()
    set(_registrar "${CMAKE_CURRENT_BINARY_DIR}/${exe}_standalone_panel_registrar.cpp")
    file(GENERATE OUTPUT "${_registrar}" CONTENT
        "#include <pulp/format/standalone_panel.hpp>\n${_includes}namespace pulp::format::detail { void install_standalone_panels() {${_calls} } }\n")
    target_sources(${exe} PRIVATE "${_registrar}")
endfunction()

# Installs <target>_ControlHost into the host catalog of the broker that will
# launch it. A broker reads only the catalog under its own prefix.
#
# An installed SDK sets PULP_CONTROL_BROKER_PREFIX to its own directory, which
# holds the broker, so there the host always goes to the SDK. A source build
# installs the broker beside the host, so the catalog follows the install prefix,
# `cmake --install --prefix` included. <target>_RemoveControlHost has no install
# prefix to follow and uses the configured one.
function(_pulp_install_control_host target host_id)
    if(NOT CMAKE_INSTALL_LIBEXECDIR)
        set(CMAKE_INSTALL_LIBEXECDIR libexec)
    endif()
    if(PULP_CONTROL_BROKER_PREFIX)
        set(_prefix "${PULP_CONTROL_BROKER_PREFIX}")
        set(_install_prefix "${PULP_CONTROL_BROKER_PREFIX}")
    else()
        set(_prefix "${CMAKE_INSTALL_PREFIX}")
        # Read when the install script runs, not now.
        set(_install_prefix "\${CMAKE_INSTALL_PREFIX}")
    endif()
    set(_catalog "${CMAKE_INSTALL_LIBEXECDIR}/pulp/control-hosts")
    if(NOT PULP_SKIP_CONTROL_HOST_INSTALL)
        set(_script
            "${CMAKE_CURRENT_BINARY_DIR}/${target}_install_control_host_$<CONFIG>.cmake")
        file(GENERATE OUTPUT "${_script}" CONTENT
            "set(PULP_CONTROL_HOST_ID \"${host_id}\")
set(PULP_CONTROL_HOST_SOURCE \"$<TARGET_FILE:${target}_ControlHost>\")
set(PULP_CONTROL_HOST_MANIFEST \"$<TARGET_FILE_DIR:${target}_ControlHost>/${target}.inspector-capabilities.json\")
set(PULP_CONTROL_HOST_RUNTIME_DIR \"$<TARGET_FILE_DIR:${target}_ControlHost>\")
# CMake passes a relative --prefix through as typed.
get_filename_component(PULP_CONTROL_HOST_ROOT \"\$ENV{DESTDIR}${_install_prefix}/${_catalog}\" ABSOLUTE)
include(\"${CMAKE_CURRENT_FUNCTION_LIST_DIR}/install_control_host.cmake\")
")
        install(SCRIPT "${_script}" COMPONENT Runtime)
    endif()
    add_custom_target(${target}_RemoveControlHost
        COMMAND "${CMAKE_COMMAND}"
            -DPULP_CONTROL_HOST_ID=${host_id}
            -DPULP_CONTROL_HOST_ROOT=${_prefix}/${_catalog}
            -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/remove_control_host.cmake"
        VERBATIM)
endfunction()

function(_pulp_add_standalone target name bundle_id version processor_factory)
    if(NOT PULP_${target}_STANDALONE_TARGET)
        if(PULP_${target}_VIEW_FREE_STANDALONE)
            message(FATAL_ERROR "pulp_add_plugin(${target}): Standalone requested for a UI package plug-in, but this Pulp SDK does not export the view-free Pulp::standalone-contract")
        endif()
        message(FATAL_ERROR "pulp_add_plugin(${target}): Standalone requested but Pulp::standalone is unavailable")
    endif()

    # Find the standalone entry in the project root or src/.
    set(standalone_entry "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp")
        set(standalone_entry "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
        set(standalone_entry "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
    endif()

    if(APPLE)
        add_executable(${target}_Standalone MACOSX_BUNDLE
            ${PULP_${target}_CORE_OBJECTS}
            ${standalone_entry}
        )
    else()
        add_executable(${target}_Standalone
            ${PULP_${target}_CORE_OBJECTS}
            ${standalone_entry}
        )
    endif()
    set(_standalone_target "${PULP_${target}_STANDALONE_TARGET}")
    if(NOT _standalone_target)
        message(FATAL_ERROR
            "pulp_add_plugin(${target}): declared inspector shipping component is unavailable; configure/install Pulp with Inspector support")
    endif()
    target_link_libraries(${target}_Standalone PRIVATE ${target}_Core ${_standalone_target})
    if(PULP_${target}_VIEW_FREE_STANDALONE)
        _pulp_add_standalone_panel_registrar(${target}_Standalone)
    endif()
    # Checked once the directory is done, when every link has been added.
    cmake_language(DEFER DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        CALL _pulp_check_standalone_hosts "${target}_Standalone")
    _pulp_dev_shared_ui_attach(${target} ${target}_Standalone _pulp_dev_shared)
    if(PULP_${target}_CONTROL_CAPABILITIES)
        set(_control_factory_source
            "${CMAKE_CURRENT_BINARY_DIR}/${target}_standalone_control_factory.cpp")
        file(GENERATE OUTPUT "${_control_factory_source}" CONTENT
            "#include <pulp/format/standalone_control_host.hpp>\n#include <pulp/inspect/control_standalone_host.hpp>\nnamespace { [[maybe_unused]] const bool pulp_control_factory_installed = pulp::format::detail::install_standalone_control_host_factory(&pulp::inspect::make_control_standalone_host); }\n")
        target_sources(${target}_Standalone PRIVATE "${_control_factory_source}")
        target_link_libraries(${target}_Standalone PRIVATE
            ${_PULP_CONTROL_STANDALONE_TARGET})
        if(PULP_${target}_CONTROL_VENDOR_SOURCES)
            target_sources(${target}_Standalone PRIVATE ${PULP_${target}_CONTROL_VENDOR_SOURCES})
            if(_PULP_CONTROL_AGENT_TOOLKIT_TARGET)
                target_link_libraries(${target}_Standalone PRIVATE ${_PULP_CONTROL_AGENT_TOOLKIT_TARGET})
            endif()
        endif()

        if("dev.pulp.ui/capture@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES OR
           "dev.pulp.ui/input@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES)
            target_link_libraries(${target}_Standalone PRIVATE ${_PULP_CONTROL_UI_TARGET})
        endif()
        if("dev.pulp.trace/control@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES OR
           "dev.pulp.trace/session-control@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES OR
           "dev.pulp.telemetry/subscribe@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES)
            target_link_libraries(${target}_Standalone PRIVATE ${_PULP_CONTROL_INSPECT_TARGET})
        endif()
        if("dev.pulp.graph/modulation-route.edit@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES)
            set(_control_graph_authority_factory_source
                "${CMAKE_CURRENT_BINARY_DIR}/${target}_standalone_graph_authority_factory.cpp")
            file(GENERATE OUTPUT "${_control_graph_authority_factory_source}" CONTENT
                "#include <pulp/host/processor_signal_graph_binding.hpp>\n#include <pulp/inspect/control_standalone_host.hpp>\nnamespace { [[maybe_unused]] const bool pulp_control_graph_authority_factory_installed = pulp::inspect::detail::install_standalone_signal_graph_authority_factory(&pulp::host::create_processor_signal_graph_authority); }\n")
            target_sources(${target}_Standalone PRIVATE
                "${_control_graph_authority_factory_source}")
            target_link_libraries(${target}_Standalone PRIVATE pulp::host)
        endif()

        if("dev.pulp.runtime/evaluate@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES)
            set(_control_runtime_eval_factory_source
                "${CMAKE_CURRENT_BINARY_DIR}/${target}_standalone_runtime_eval_factory.cpp")
            file(GENERATE OUTPUT "${_control_runtime_eval_factory_source}" CONTENT
                "#include <pulp/format/processor.hpp>\n#include <pulp/format/view_bridge.hpp>\n#include <pulp/inspect/control_standalone_host.hpp>\n#include <pulp/inspect/runtime_eval_component.hpp>\n#include <pulp/view/script_inspector_bridge.hpp>\n#include <memory>\nnamespace { std::shared_ptr<pulp::inspect::RuntimeEvaluator> pulp_make_control_runtime_evaluator(pulp::format::Processor&, pulp::format::ViewBridge& bridge) { return std::shared_ptr<pulp::inspect::RuntimeEvaluator>(pulp::inspect::make_script_runtime_evaluator([&bridge](const auto& visitor) { bridge.visit_scripted_ui(visitor); })); } [[maybe_unused]] const bool pulp_control_runtime_eval_factory_installed = (pulp::view::install_script_inspector_bridge(), pulp::inspect::detail::install_standalone_runtime_evaluator_factory(&pulp_make_control_runtime_evaluator)); }\n")
            target_sources(${target}_Standalone PRIVATE
                "${_control_runtime_eval_factory_source}")
            target_link_libraries(${target}_Standalone PRIVATE
                ${_PULP_CONTROL_RUNTIME_EVAL_TARGET})
        endif()

        # The visible Standalone remains an ordinary application bundle. The
        # broker launches a separate flat, host-only realization because the
        # trusted inventory deliberately rejects bundle-internal executables.
        if(NOT processor_factory)
            message(FATAL_ERROR
                "pulp_add_plugin(${target}): CONTROL_CAPABILITIES require PROCESSOR_FACTORY for the dedicated host")
        endif()
        set(_control_host_entry
            "${CMAKE_CURRENT_BINARY_DIR}/${target}_control_host_entry.cpp")
        file(GENERATE OUTPUT "${_control_host_entry}" CONTENT
            "#include <pulp/format/headless.hpp>\n#include <pulp/format/standalone.hpp>\n#include <pulp/inspect/control_standalone_host.hpp>\n#include <algorithm>\n#include <atomic>\n#include <chrono>\n#include <cmath>\n#include <csignal>\n#include <memory>\n#include <thread>\nstd::unique_ptr<pulp::format::Processor> ${processor_factory}();\nnamespace { constexpr double sample_rate = 48000.0; constexpr int block_size = 64; std::atomic<bool> stopping{false}; void stop(int) { stopping.store(true, std::memory_order_relaxed); } }\nint main() { pulp::format::HeadlessHost app(&${processor_factory}); if (!app.valid() || app.processor() == nullptr) return 64; const auto& descriptor = app.descriptor(); const int input_channels = descriptor.input_buses.empty() ? 0 : std::max(descriptor.input_buses.front().default_channels, 0); const int output_channels = descriptor.output_buses.empty() ? 0 : std::max(descriptor.output_buses.front().default_channels, 0); app.prepare(sample_rate, block_size, input_channels, output_channels); pulp::format::detail::StandaloneTestInputHost test_input; test_input.prepare(true, 120.0); pulp::audio::Buffer<float> input(static_cast<std::size_t>(input_channels), block_size); pulp::audio::Buffer<float> output(static_cast<std::size_t>(output_channels), block_size); pulp::midi::MidiBuffer midi_in; pulp::midi::MidiBuffer midi_out; std::signal(SIGINT, stop); std::signal(SIGTERM, stop); auto control = pulp::inspect::make_control_standalone_host(); if (!control || !control->start(*app.processor(), app.state(), &test_input, sample_rate)) return 65; while (!stopping.load(std::memory_order_relaxed) && control->ready()) { control->poll(); midi_in.clear(); midi_in.clear_sysex(); midi_out.clear(); midi_out.clear_sysex(); const auto transport = test_input.begin_audio_block(); test_input.drain_midi_into(midi_in, block_size); midi_in.sort(); pulp::format::ProcessContext context; context.sample_rate = sample_rate; context.num_samples = block_size; context.process_mode = pulp::format::ProcessMode::Realtime; context.render_speed_hint = pulp::format::RenderSpeedHint::Realtime; context.is_playing = transport.playing; context.tempo_bpm = transport.tempo_bpm; context.position_samples = transport.position_samples; context.position_beats = static_cast<double>(transport.position_samples) / sample_rate * transport.tempo_bpm / 60.0; context.bar = static_cast<std::int64_t>(std::floor(context.position_beats / 4.0)); auto const_input_view = static_cast<const pulp::audio::Buffer<float>&>(input).view(); auto output_view = output.view(); app.process(output_view, const_input_view, midi_in, midi_out, context); test_input.end_audio_block(block_size); std::this_thread::sleep_for(std::chrono::milliseconds(1)); } control->stop(); test_input.release_test_input(); app.release(); return 0; }\n")
        add_executable(${target}_ControlHost
            ${PULP_${target}_CORE_OBJECTS}
            "${_control_host_entry}")
        target_link_libraries(${target}_ControlHost PRIVATE
            ${target}_Core ${_standalone_target} ${_PULP_CONTROL_STANDALONE_TARGET})
        if(PULP_${target}_CONTROL_VENDOR_SOURCES)
            target_sources(${target}_ControlHost PRIVATE ${PULP_${target}_CONTROL_VENDOR_SOURCES})
            if(_PULP_CONTROL_AGENT_TOOLKIT_TARGET)
                target_link_libraries(${target}_ControlHost PRIVATE ${_PULP_CONTROL_AGENT_TOOLKIT_TARGET})
            endif()
        endif()
        if("dev.pulp.graph/modulation-route.edit@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES)
            target_sources(${target}_ControlHost PRIVATE
                "${_control_graph_authority_factory_source}")
            target_link_libraries(${target}_ControlHost PRIVATE pulp::host)
        endif()
        if("dev.pulp.ui/capture@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES OR
           "dev.pulp.ui/input@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES)
            target_link_libraries(${target}_ControlHost PRIVATE ${_PULP_CONTROL_UI_TARGET})
        endif()
        if("dev.pulp.trace/control@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES OR
           "dev.pulp.trace/session-control@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES OR
           "dev.pulp.telemetry/subscribe@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES)
            target_link_libraries(${target}_ControlHost PRIVATE ${_PULP_CONTROL_INSPECT_TARGET})
        endif()
        if("dev.pulp.runtime/evaluate@1" IN_LIST PULP_${target}_CONTROL_CAPABILITIES)
            target_sources(${target}_ControlHost PRIVATE
                "${_control_runtime_eval_factory_source}")
            target_link_libraries(${target}_ControlHost PRIVATE
                ${_PULP_CONTROL_RUNTIME_EVAL_TARGET})
        endif()
        if(APPLE)
            target_link_options(${target}_ControlHost PRIVATE
                "LINKER:-dead_strip_dylibs")
        endif()
        target_include_directories(${target}_ControlHost PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        _pulp_apply_ui_script_definition(${target}_ControlHost "${PULP_${target}_UI_SCRIPT}")
        _pulp_apply_view_mac_objc_suffix(${target}_ControlHost)
        set_target_properties(${target}_ControlHost PROPERTIES
            OUTPUT_NAME host
            RUNTIME_OUTPUT_DIRECTORY
                "${CMAKE_CURRENT_BINARY_DIR}/${target}_control_host")
        pulp_stage_runtime_dependencies(${target}_ControlHost)
        pulp_assert_runtime_dependencies_staged(${target}_ControlHost)
        include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpPortable.cmake")
        pulp_assert_portable_bundle(${target}_ControlHost)
        _pulp_attach_control_shipping(${target} ${target}_ControlHost Standalone
            "${target}.ControlHost.Standalone")

        # A bundle identifier is globally stable across target renames and
        # avoids unrelated projects replacing one another's catalog entries.
        string(TOLOWER "${bundle_id}" _pulp_control_host_id)
        string(REGEX REPLACE "[^a-z0-9_-]" "-" _pulp_control_host_id
            "${_pulp_control_host_id}")
        string(LENGTH "${_pulp_control_host_id}" _pulp_control_host_id_length)
        if(_pulp_control_host_id_length GREATER 111)
            string(SUBSTRING "${_pulp_control_host_id}" 0 111
                _pulp_control_host_id)
        endif()
        string(SHA256 _pulp_control_host_id_digest "${bundle_id}")
        string(SUBSTRING "${_pulp_control_host_id_digest}" 0 16
            _pulp_control_host_id_digest)
        string(APPEND _pulp_control_host_id "-${_pulp_control_host_id_digest}")
        _pulp_install_control_host(${target} "${_pulp_control_host_id}")
        set(PULP_${target}_CONTROL_HOST_ID "${_pulp_control_host_id}"
            CACHE INTERNAL "" FORCE)
    endif()
    _pulp_apply_ui_script_definition(${target}_Standalone "${PULP_${target}_UI_SCRIPT}")
    _pulp_apply_macho_executable_exports(${target}_Standalone "${target}_Standalone")
    # The view layer's per-binary Objective-C classes; a view-free standalone
    # (UI <package>) has no view layer for them.
    if(NOT PULP_${target}_VIEW_FREE_STANDALONE)
        _pulp_apply_view_mac_objc_suffix(${target}_Standalone)
    endif()
    target_include_directories(${target}_Standalone PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(${target}_Standalone PROPERTIES
        OUTPUT_NAME "${name}"
    )
    if(APPLE)
        set_target_properties(${target}_Standalone PROPERTIES
            MACOSX_BUNDLE TRUE
            MACOSX_BUNDLE_BUNDLE_NAME "${name}"
            MACOSX_BUNDLE_GUI_IDENTIFIER "${bundle_id}"
            MACOSX_BUNDLE_BUNDLE_VERSION "${version}"
            MACOSX_BUNDLE_SHORT_VERSION_STRING "${version}"
        )
    endif()
    # Runtime sidecars: the wgpu runtime, the Apple @loader_path rpath, and
    # Skia's icudtl.dat on Windows. Unguarded on purpose —
    # pulp_stage_runtime_dependencies() is defined in both the source and
    # installed-SDK builds, and the old `if(COMMAND ...)` guard is what let
    # a missing definition silently skip staging entirely.
    pulp_stage_runtime_dependencies(${target}_Standalone)
    _pulp_stage_ui_package_runtime(${target} ${target}_Standalone)
    pulp_assert_runtime_dependencies_staged(${target}_Standalone)
    _pulp_check_format_bundle(${target}_Standalone)
    # Portability guard (runs AFTER the WebGPU dylib is bundled, so a correctly
    # set-up standalone is clean): fail/warn if the binary bakes a build-tree
    # absolute path — the "works on the build box, breaks when shared" footgun.
    # A dev-shared standalone loads its Pulp code from this build tree by
    # design; the ship commands refuse it, so the portability scan would only
    # report that absolute rpath.
    if(NOT _pulp_dev_shared)
        include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpPortable.cmake")
        pulp_assert_portable_bundle(${target}_Standalone)
    endif()
    _pulp_attach_plugin_runtime_manifest(${target} ${target}_Standalone)
    _pulp_attach_control_shipping(${target} ${target}_Standalone Standalone)
    # Linux+GNU-ld link-order fix: libskia.a → fontconfig. Same helper
    # used for pulp-cli (#1986) and pulp-import-design (#2018). Standalone
    # transitively pulls in pulp::view → pulp::canvas → libskia.a, which
    # references Fc* symbols. Re-mention fontconfig AFTER the archive so
    # the linker resolves them. No-op on macOS/Windows/Android.
    #
    # CMAKE_CURRENT_FUNCTION_LIST_DIR (NOT CMAKE_CURRENT_LIST_DIR or
    # CMAKE_SOURCE_DIR) — CMake's CMAKE_CURRENT_LIST_DIR inside a function
    # body resolves to the *caller's* dir, not where the function was
    # defined. CMAKE_CURRENT_FUNCTION_LIST_DIR (CMake 3.17+; Pulp pins
    # 3.24) is the one that consistently resolves to PulpUtils.cmake's
    # own dir — i.e., the in-tree tools/cmake/ during a source build,
    # and ~/.pulp/sdk/<ver>/lib/cmake/Pulp/ after install. The sibling
    # PulpLinkFontconfig.cmake ships alongside via root CMakeLists.txt's
    # install(FILES) block. Using CMAKE_SOURCE_DIR here broke Linux/Android
    # consumers because it resolved to the consumer's source tree.
    include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpLinkFontconfig.cmake")
    pulp_link_fontconfig_after_skia(${target}_Standalone)
endfunction()

# ── pulp_add_app ────────────────────────────────────────────────────────
# Usage:
#   pulp_add_app(MyApp
#       APP_NAME "My App"
#       BUNDLE_ID "com.mycompany.myapp"
#       VERSION "1.0.0"
#   )
function(pulp_add_app target)
    _pulp_resolve_consumer_targets()
    cmake_parse_arguments(APP
        ""
        "APP_NAME;BUNDLE_ID;VERSION"
        ""
        ${ARGN}
    )

    if(APPLE)
        add_executable(${target} MACOSX_BUNDLE)
    else()
        add_executable(${target})
    endif()

    if(APP_APP_NAME)
        target_compile_definitions(${target} PRIVATE
            PULP_APP_NAME="${APP_APP_NAME}"
        )
    endif()

    if(APP_BUNDLE_ID)
        target_compile_definitions(${target} PRIVATE
            PULP_BUNDLE_ID="${APP_BUNDLE_ID}"
        )
    endif()

    _pulp_apply_macho_executable_exports(${target} "${target}")

    message(STATUS "Pulp app: ${target}")
endfunction()

# ── pulp_link_standalone_host ───────────────────────────────────────────
# Usage:
#   pulp_link_standalone_host(MyApp)
#
# Links the standalone host that a program running
# pulp::format::StandaloneApp needs: Pulp's standalone, or the view-free one in
# an SDK that serves its UI from Vellum, which has no Pulp view standalone.
# pulp::format alone carries no StandaloneApp.
#
# The view-free standalone opens an editor only through
# Processor::editor_factory(). So in such an SDK the program also gets the
# default editor a plug-in that names no editor gets there: the generated
# parameter editor on Vellum views (_pulp_vellum_auto_ui_package), installed
# as the program's editor factory hook, with its runtime libraries staged
# beside the program. A processor that overrides editor_factory() still opens
# its own. Without a Vellum bridge in the SDK the program has no editor.
function(pulp_link_standalone_host target)
    _pulp_resolve_consumer_targets()
    if(_PULP_UI_PROVIDER STREQUAL "vellum")
        set(_host "${_PULP_CONTRACT_STANDALONE_TARGET}")
    else()
        set(_host "${_PULP_STANDALONE_TARGET}")
    endif()
    if(NOT _host)
        message(FATAL_ERROR
            "pulp_link_standalone_host(${target}): this Pulp SDK exports no standalone host")
    endif()
    target_link_libraries(${target} PRIVATE ${_host})
    if(NOT _PULP_UI_PROVIDER STREQUAL "vellum")
        return()
    endif()
    if(NOT COMMAND _pulp_vellum_auto_ui_package)
        include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PulpVellumEditorPackage.cmake" OPTIONAL)
    endif()
    if(NOT COMMAND _pulp_vellum_auto_ui_package)
        return()
    endif()
    _pulp_vellum_auto_ui_package("pulp_link_standalone_host(${target})" _ui)
    _pulp_resolve_ui_package("pulp_link_standalone_host(${target})" "${_ui}" _function _header)
    if(NOT _function)
        return()
    endif()
    _pulp_write_ui_package_hook("${target}" "${_ui}" "${_function}" "${_header}" _source)
    target_sources(${target} PRIVATE "${_source}")
    target_link_libraries(${target} PRIVATE "${_ui}")
    set_property(TARGET ${target} PROPERTY PULP_UI_PACKAGE "${_ui}")
    # _pulp_stage_ui_package_runtime reads the package per owner.
    set(PULP_${target}_UI_PACKAGE "${_ui}" CACHE INTERNAL "")
    _pulp_stage_ui_package_runtime("${target}" "${target}")
endfunction()

# pulp_declare_standalone_document_type() lives in PulpDocumentTypes.cmake —
# it is a post-hoc overlay on an existing app target, not part of creating one,
# and keeping it separate lets it be included and tested without pulling in the
# rest of the app-target machinery.
include("${CMAKE_CURRENT_LIST_DIR}/PulpDocumentTypes.cmake")

# pulp_add_binary_data() lives in PulpEmbedData.cmake so callers (e.g.
# core/canvas — bundled-font registration, #932) can include it before the
# Pulp targets exist. The function definition is unchanged; this PulpUtils
# include() preserves the existing public surface of `include(PulpUtils)`.
include("${CMAKE_CURRENT_LIST_DIR}/PulpEmbedData.cmake")

# pulp_add_wgsl_shaders(): embed .wgsl files as string constants and validate
# them at build time where the host can run Dawn.
include("${CMAKE_CURRENT_LIST_DIR}/PulpWgslShaders.cmake")

# pulp_register_font() — public font-registration macro for plugin authors.
# Lives in its own file so SDK consumers who only want
# pulp_add_binary_data don't pay for the extra includes/parsing, and so the
# install layout can ship the font macro alongside the rest of the Pulp
# CMake helpers.
include("${CMAKE_CURRENT_LIST_DIR}/PulpFonts.cmake")
