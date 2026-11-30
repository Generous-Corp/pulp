#pragma once

// The view, canvas and 2D render layer the inspector builds on, spelled once.
//
// A tree that serves the UI from Vellum has no <pulp/view/...> headers: the
// same units come from the installed SDK's mirror as <vellum/...> in namespace
// vellum. Inside pulp::inspect the names view, canvas and render then resolve
// to those namespaces, so source written as view::View compiles against either
// layer. pulp::view stays a real namespace in that tree (it holds the editor
// bridge), so the aliases live here and never at pulp scope.
//
// A source that includes a UI header does it through the same switch:
//
//   #if PULP_INSPECT_VELLUM_UI
//   #include <vellum/view/view.hpp>
//   #else
//   #include <pulp/view/view.hpp>
//   #endif

// The mode sets PULP_INSPECT_VELLUM_SPELLING from CMake on every target that
// compiles this layer; it is never inferred from which headers are on the path.
#if defined(PULP_INSPECT_VELLUM_SPELLING)
#if !__has_include(<vellum/view/view.hpp>)
#error                                                                                             \
    "PULP_INSPECT_VELLUM_SPELLING is set but the Vellum view mirror headers are not on the include path"
#endif
#define PULP_INSPECT_VELLUM_UI 1
#else
#define PULP_INSPECT_VELLUM_UI 0
#endif

#if PULP_INSPECT_VELLUM_UI

namespace vellum::view {
class TextEditor;
class View;
class WindowHost;
} // namespace vellum::view
namespace vellum::render {
class DirtyTracker;
class RenderPassManager;
} // namespace vellum::render
namespace vellum::canvas {}
namespace vellum::design {}

// The component inspector's tree walker is Vellum-view code of Pulp's own.
namespace pulp::vellum_components {
class ViewInspector;
}

namespace pulp::inspect {
namespace view = ::vellum::view;
namespace canvas = ::vellum::canvas;
namespace render = ::vellum::render;
namespace design = ::vellum::design;
using ::pulp::vellum_components::ViewInspector;
} // namespace pulp::inspect

#else

namespace pulp::view {
class TextEditor;
class View;
class ViewInspector;
class WindowHost;
} // namespace pulp::view
namespace pulp::render {
class DirtyTracker;
class RenderPassManager;
} // namespace pulp::render

namespace pulp::inspect {
using ::pulp::view::ViewInspector;
}

#endif
