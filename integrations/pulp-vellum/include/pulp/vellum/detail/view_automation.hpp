#pragma once

/// @file view_automation.hpp
/// The observation and input half of a Vellum editor's EditorAutomation, over
/// its root view tree, so tooling and tests can check what the editor shows
/// and drive it the way a pointer would. The payloads are provisional (see
/// clap_editor_automation.h): every reply names its `schema`.

#include <pulp/format/editor_automation_requests.hpp>

#include <string_view>

namespace vellum::view {
class View;
}

namespace pulp::vellum::detail {

/// Most input steps one drag may take.
inline constexpr int max_drag_steps = 1000;
/// Largest magnitude a coordinate may have, in logical points.
inline constexpr double max_coordinate = 100000.0;

/// Answers an observation query about the tree under `root`. The empty query
/// and `{"what":"tree"}` reply `{"schema":"pulp.editor-automation.tree/1",
/// "nodes":[...]}`: every view depth-first in child order (not z order), each
/// with `kind` (knob, fader, toggle, checkbox, label or view), `id`, `x`,
/// `y`, `width`, `height`, `visible`, `enabled` and `hittable`, and, where the
/// widget has one, `value` (0..1 for a knob or fader, a bool for a toggle),
/// `label` and `text`. The box is in the root's coordinates, the space
/// `inject_view_input` takes, through each view's offset, scale, transform
/// and scroll; under a rotation it is the bounding box. `hittable` says a
/// pointer at the box's centre reaches this view or one inside it. Ids are the
/// author's `View::id()`, which may be empty or repeated. A query with another
/// `what` is `unknown_request`; one that is not a JSON object, or has a member
/// other than `what`, is `bad_request`.
format::AutomationResult observe_view_tree(::vellum::view::View& root,
                                           std::string_view query_json);

/// Applies one synthetic pointer request to `root`, in the root's
/// coordinates: `{"type":"click","at":[x,y]}` or
/// `{"type":"drag","from":[x,y],"to":[x,y],"steps":n}` (`steps` an integer
/// from 1 to `max_drag_steps`, default 10). Every coordinate is a finite
/// number within `max_coordinate`; any other member is refused. A request
/// whose start point hits nothing that takes input is `missed` and applies
/// nothing. On `ok` the reply is `{"schema":"pulp.editor-automation.input/1",
/// "hit":{"id":...,"kind":...}}`, the element the press reached. The
/// synthetic pointer is mouse 0, so a person dragging at the same moment has
/// that gesture ended by the synthetic release.
format::AutomationResult inject_view_input(::vellum::view::View& root,
                                           std::string_view request_json);

} // namespace pulp::vellum::detail
