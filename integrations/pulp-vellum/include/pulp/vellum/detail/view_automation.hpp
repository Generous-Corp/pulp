#pragma once

/// @file view_automation.hpp
/// The observation and input half of a Vellum editor's EditorAutomation, over
/// its root view tree, so tooling and tests can check what the editor shows
/// and drive it the way a pointer would.

#include <string>
#include <string_view>

namespace vellum::view {
class View;
}

namespace pulp::vellum::detail {

/// Answers an observation query about the tree under `root`. The empty query
/// and `{"what":"tree"}` return `{"nodes":[...]}`: every view in paint order,
/// each with `kind` (knob, fader, toggle, checkbox, label or view), `id`,
/// `x`, `y`, `width` and `height` in the root's coordinates (logical points),
/// and, where the widget has one, `value` (0..1 for a knob or fader, a bool
/// for a toggle), `label` and `text`. Returns false for any other query.
bool observe_view_tree(const ::vellum::view::View& root, std::string_view query_json,
                       std::string& reply_json);

/// Applies one synthetic pointer request to `root`, in the root's
/// coordinates: `{"type":"click","at":[x,y]}` or
/// `{"type":"drag","from":[x,y],"to":[x,y],"steps":n}` (steps defaults to
/// 10). On a malformed request returns false and says why in `error`.
bool inject_view_input(::vellum::view::View& root, std::string_view request_json,
                       std::string& error);

} // namespace pulp::vellum::detail
