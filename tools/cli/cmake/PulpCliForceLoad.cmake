# Apple ld scans a static archive once. The CLI intentionally exposes the
# complete design/import and inspector command surface, so a single archive
# can contain both the public entry point and its implementation-only helper
# TUs (for example WindowHost/design/inspector RPC). Those helper objects can
# become newly-needed while the archive is being scanned and are then skipped,
# leaving the otherwise valid CLI with undefined symbols. Force-load only the
# CLI's implementation archives; this keeps plugin consumers unchanged while
# making the installed SDK CLI link deterministic on arm64 macOS.
#
# Four of those archives are Pulp's own view, canvas and design-import
# libraries. PULP_UI_FROM_VELLUM_IN_TREE leaves them out and serves the same
# names from Vellum's shared libraries, which a linker resolves whole, so there
# is no archive to load for them and only the two that stay Pulp's own are
# force-loaded. A Pulp UI archive that is still defined under that mode means
# the mode was not applied, and the CLI is refused rather than linked against
# both.
function(pulp_cli_force_load_archives target)
    if(NOT APPLE)
        return()
    endif()
    set(_ui_archives pulp-view-core pulp-design-import pulp-view-script pulp-canvas)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        foreach(_archive IN LISTS _ui_archives)
            if(TARGET ${_archive})
                message(FATAL_ERROR
                    "${target}: ${_archive} is defined, but PULP_UI_FROM_VELLUM_IN_TREE "
                    "serves the UI from Vellum's shared libraries and must not link "
                    "Pulp's own UI archives (${_ui_archives}) as well.")
            endif()
        endforeach()
        set(_ui_archives)
    endif()
    foreach(_archive IN LISTS _ui_archives ITEMS pulp-runtime pulp-inspect-protocol)
        if(TARGET ${_archive})
            target_link_options(${target} PRIVATE
                "-Wl,-force_load,$<TARGET_FILE:${_archive}>")
        endif()
    endforeach()
endfunction()
