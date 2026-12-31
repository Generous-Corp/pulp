#pragma once

/// @file view_automation.hpp
/// The observation and input half of a Vellum editor's EditorAutomation, over
/// its root view tree, so tooling and tests can check what the editor shows
/// and drive it the way a pointer would. The payloads are provisional (see
/// clap_editor_automation.h): every reply names its `schema`.

#include <pulp/format/editor_automation_result.hpp>

#include <vellum/view/input_events.hpp>
#include <vellum/view/view.hpp>

#include <string_view>

namespace pulp::vellum::detail {

/// Most input steps one drag may take.
inline constexpr int max_drag_steps = 1000;
/// Largest magnitude a coordinate may have, in logical points.
inline constexpr double max_coordinate = 100000.0;

/// The press a `pointer` request opened and has not ended. An editor keeps one
/// for its lifetime and passes it to every `inject_view_input` call.
struct HeldPress {
    ::vellum::view::ViewCapture target;
    ::vellum::view::Point at{};
    ::vellum::view::MouseButton button = ::vellum::view::MouseButton::none;
};

/// Answers an observation query about the tree under `root`. The empty query
/// and `{"what":"tree"}` reply `{"schema":"pulp.editor-automation.tree/1",
/// "generation":n,"nodes":[...]}`. `generation` changes when a view under
/// `root` is added, removed, moved or resized; a value, text or scroll change
/// alone need not move it. `nodes` is every view depth-first in child order
/// (not z order), each with `depth` (0 for the first), `kind` (knob, fader,
/// toggle, checkbox, label or view), `id`, `x`, `y`, `width`, `height`,
/// `visible`, `enabled` and `hittable`, and, where the
/// widget has one, `value` (0..1 for a knob or fader, a bool for a toggle),
/// `label` and `text`. The box is in the root's coordinates, the space
/// `inject_view_input` takes, through each view's offset, scale, transform
/// and scroll; under a rotation it is the bounding box. `hittable` says a
/// pointer at the box's centre reaches this view or one inside it. Ids are the
/// author's `View::id()`, which may be empty or repeated. With `"id":"..."` the
/// reply holds only that view and the views under it, still in the root's
/// coordinates; an id that no view or several views have is `missed`. A query
/// with another `what` is `unknown_request`; one that is not a JSON object, or
/// has a member other than `what` and `id`, is `bad_request`.
format::AutomationResult observe_view_tree(::vellum::view::View& root, std::string_view query_json);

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
///
/// `{"type":"pointer","phase":"down","at":[x,y]}` opens a press that stays open
/// between calls; `move` and `up` take `at` too, and `cancel`, which ends the
/// press without a click, takes none. `down` also takes `button` (left, the
/// default, right or middle). `id` is optional: on `down` the pointer must
/// reach exactly the one view with that id, otherwise the request is `missed`;
/// on the other phases it must be the view that was pressed. The reply adds
/// `held`, whether a press is still open. While one is open, `click`, `drag`
/// and a second `down` are `refused`; so are `move`, `up` and `cancel` when
/// none is. A `move`, `up` or `cancel` whose view has left the tree is
/// `missed` and ends the press.
format::AutomationResult inject_view_input(::vellum::view::View& root,
                                           std::string_view request_json, HeldPress& held);

/// Cancels an open press, so its view ends the parameter gesture it began. For
/// an editor about to close. Does nothing when no press is open.
void cancel_held_press(::vellum::view::View& root, HeldPress& held) noexcept;

} // namespace pulp::vellum::detail
