cmake_minimum_required(VERSION 3.24)
project(PulpVellumModePlugin LANGUAGES CXX)

# A CLAP plug-in built against an installed SDK whose UI comes from Vellum,
# configured from scratch against the install prefix alone. The processor is the
# editor-less gain fixture (PULP_FIXTURE_DIR) with its own CLAP entry, and
# PROBE_KEYWORD is passed to pulp_add_plugin as is: empty for a plug-in that
# names no editor (it gets the generated Vellum editor), NO_EDITOR for one
# without an editor.
if(NOT PULP_FIXTURE_DIR)
    message(FATAL_ERROR "PULP_FIXTURE_DIR is required")
endif()
find_package(Pulp CONFIG REQUIRED)
set(PULP_PLUGIN_ENTRY_DIR "${PULP_FIXTURE_DIR}")
pulp_add_plugin(VellumModeProbe
    BUNDLE_ID dev.pulp.vellum-mode-probe
    FORMATS CLAP
    PLUGIN_NAME VellumModeProbe
    SOURCES "${PULP_FIXTURE_DIR}/no_editor_gain.hpp"
    PROCESSOR_FACTORY pulp::test_fixtures::create_no_editor_gain
    ${PROBE_KEYWORD})
