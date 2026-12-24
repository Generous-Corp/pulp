#pragma once

// The view and canvas layer the SuperConvolver editor is drawn with, included
// and named once.
//
// Pulp's own, unless PULP_WEB_UI_VELLUM_SPELLING is defined
// (integrations/pulp-vellum/cmake/PulpWebUiVellum.cmake). Vellum then provides the same classes in
// namespace vellum. Parameters are pulp::state in both.

#if defined(PULP_WEB_UI_VELLUM_SPELLING)
#include <vellum/canvas/canvas.hpp>
#include <vellum/view/theme.hpp>
#include <vellum/view/theme_presets.hpp>
#include <vellum/view/view.hpp>
namespace pulp::superconvolver {
namespace canvas = ::vellum::canvas;
}
namespace pulp::examples {
namespace cv = ::vellum::canvas;
namespace vw = ::vellum::view;
} // namespace pulp::examples
#else
#include <pulp/canvas/canvas.hpp>
#include <pulp/view/theme.hpp>
#include <pulp/view/theme_presets.hpp>
#include <pulp/view/view.hpp>
namespace pulp::examples {
namespace cv = pulp::canvas;
namespace vw = pulp::view;
} // namespace pulp::examples
#endif
