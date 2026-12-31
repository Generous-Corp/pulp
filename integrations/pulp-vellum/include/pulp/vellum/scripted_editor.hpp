#pragma once

// Set on Windows, where Vellum's libraries exist in Release only
// (_pulp_vellum_check_msvc_runtime in PulpVellumEditorPackage.cmake).
#ifdef PULP_VELLUM_NO_DEBUG_LIBRARIES
#error "This Vellum package has no debug libraries. Build Release, or RelWithDebInfo for debug information."
#endif

namespace pulp::format {
class EditorFactory;
}

namespace pulp::vellum {

/// Factory for a plug-in's declared UI_SCRIPT and its embedded assets.
format::EditorFactory* scripted_editor_factory();

} // namespace pulp::vellum
