#include <pulp/vellum/detail/view_automation.hpp>

#include <vellum/view/geometry.hpp>
#include <vellum/view/pointer_dispatch.hpp>
#include <vellum/view/view.hpp>
#include <vellum/view/widgets.hpp>

#include <choc/containers/choc_Value.h>
#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace pulp::vellum::detail {

namespace {

using ::pulp::format::AutomationResult;
using ::pulp::format::AutomationStatus;
using ::vellum::view::MouseButton;
using ::vellum::view::Point;
using ::vellum::view::View;

constexpr std::string_view tree_schema = "pulp.editor-automation.tree/1";
constexpr std::string_view input_schema = "pulp.editor-automation.input/1";

// A view tree cannot cycle (children are owned), so the walk ends; these keep
// a pathological tree from producing an unbounded reply.
constexpr int max_depth = 256;
constexpr std::size_t max_nodes = 20000;

AutomationResult bad_request(std::string why) {
    return AutomationResult::failure(AutomationStatus::bad_request, std::move(why));
}

std::string kind_of(const View& view) {
    if (dynamic_cast<const ::vellum::view::Knob*>(&view) != nullptr)
        return "knob";
    if (dynamic_cast<const ::vellum::view::Fader*>(&view) != nullptr)
        return "fader";
    if (dynamic_cast<const ::vellum::view::Toggle*>(&view) != nullptr ||
        dynamic_cast<const ::vellum::view::ToggleButton*>(&view) != nullptr)
        return "toggle";
    if (dynamic_cast<const ::vellum::view::Checkbox*>(&view) != nullptr)
        return "checkbox";
    if (dynamic_cast<const ::vellum::view::Label*>(&view) != nullptr)
        return "label";
    return "view";
}

void add_widget_state(const View& view, choc::value::Value& node) {
    if (const auto* knob = dynamic_cast<const ::vellum::view::Knob*>(&view)) {
        node.setMember("value", static_cast<double>(knob->value()));
        node.setMember("label", knob->label());
    } else if (const auto* fader = dynamic_cast<const ::vellum::view::Fader*>(&view)) {
        node.setMember("value", static_cast<double>(fader->value()));
        node.setMember("label", fader->label());
    } else if (const auto* toggle = dynamic_cast<const ::vellum::view::Toggle*>(&view)) {
        node.setMember("value", toggle->is_on());
        node.setMember("label", toggle->label());
    } else if (const auto* button = dynamic_cast<const ::vellum::view::ToggleButton*>(&view)) {
        node.setMember("value", button->is_on());
        node.setMember("label", button->label());
    } else if (const auto* label = dynamic_cast<const ::vellum::view::Label*>(&view)) {
        node.setMember("text", label->text());
    }
}

// The inverse of View::inverse_scale_transform(), which hit testing applies:
// paint applies the explicit matrix, then the scalar scale about the origin.
Point apply_own_transform(const View& view, Point p) {
    const auto bounds = view.bounds();
    if (view.has_transform_matrix()) {
        float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
        view.get_transform_matrix(a, b, c, d, e, f);
        const float ox =
            view.transform_origin_explicit() ? bounds.width * view.transform_origin_x() : 0.0f;
        const float oy =
            view.transform_origin_explicit() ? bounds.height * view.transform_origin_y() : 0.0f;
        const float x = p.x - ox;
        const float y = p.y - oy;
        p = {ox + a * x + c * y + e, oy + b * x + d * y + f};
    }
    const float scale = view.scale();
    if (scale != 1.0f) {
        const float ox = bounds.width * view.transform_origin_x();
        const float oy = bounds.height * view.transform_origin_y();
        p = {ox + (p.x - ox) * scale, oy + (p.y - oy) * scale};
    }
    return p;
}

// A point in `view`'s local space mapped to the root's: the space hit_test()
// and simulate_click()/simulate_drag() take on the root.
Point to_root(const View& view, Point p) {
    const View* v = &view;
    while (true) {
        p = apply_own_transform(*v, p);
        const View* parent = v->parent();
        if (parent == nullptr)
            return p;
        const auto bounds = v->bounds();
        p = {p.x + bounds.x, p.y + bounds.y};
        if (parent->applies_child_paint_offset()) {
            const Point offset = parent->child_paint_offset(*v);
            p = {p.x + offset.x, p.y + offset.y};
        }
        v = parent;
    }
}

// choc writes a non-finite double as the string "NaN" or "Infinity", which
// would change a member's type; such a coordinate is written as null.
void set_number(choc::value::Value& node, const char* name, double value) {
    if (std::isfinite(value))
        node.setMember(name, value);
    else
        node.setMember(name, choc::value::Value());
}

bool effectively_visible(const View& view) {
    for (const View* v = &view; v != nullptr; v = v->parent())
        if (!v->visible())
            return false;
    return true;
}

bool contains(const View& ancestor, const View* view) {
    for (; view != nullptr; view = view->parent())
        if (view == &ancestor)
            return true;
    return false;
}

struct TreeWalk {
    View& root;
    choc::value::Value nodes = choc::value::createEmptyArray();
    std::size_t count = 0;
    bool truncated = false;

    void describe(const View& view, int depth) {
        if (count >= max_nodes || depth > max_depth) {
            truncated = true;
            return;
        }
        ++count;
        const auto local = view.local_bounds();
        const Point corners[] = {to_root(view, {local.x, local.y}),
                                 to_root(view, {local.right(), local.y}),
                                 to_root(view, {local.x, local.bottom()}),
                                 to_root(view, {local.right(), local.bottom()})};
        float left = corners[0].x, top = corners[0].y, right = left, bottom = top;
        for (const auto& c : corners) {
            left = std::min(left, c.x);
            top = std::min(top, c.y);
            right = std::max(right, c.x);
            bottom = std::max(bottom, c.y);
        }
        const Point centre = to_root(view, {local.x + local.width / 2, local.y + local.height / 2});

        auto node = choc::value::createObject("Node");
        node.setMember("depth", depth);
        node.setMember("kind", kind_of(view));
        node.setMember("id", view.id());
        set_number(node, "x", left);
        set_number(node, "y", top);
        set_number(node, "width", right - left);
        set_number(node, "height", bottom - top);
        node.setMember("visible", effectively_visible(view));
        node.setMember("enabled", view.effectively_enabled());
        node.setMember("hittable", contains(view, root.hit_test(centre)));
        add_widget_state(view, node);
        nodes.addArrayElement(node);
        for (std::size_t i = 0; i < view.child_count(); ++i)
            describe(*view.child_at(i), depth + 1);
    }
};

// Refuses any member of `object` not named in `allowed`.
bool only_members(const choc::value::ValueView& object,
                  std::initializer_list<std::string_view> allowed, std::string& unknown) {
    for (uint32_t i = 0; i < object.size(); ++i) {
        const std::string_view name = object.getObjectMemberAt(i).name;
        if (std::find(allowed.begin(), allowed.end(), name) == allowed.end()) {
            unknown = std::string(name);
            return false;
        }
    }
    return true;
}

bool finite_number(const choc::value::ValueView& value, double& out) {
    if (!value.isInt() && !value.isFloat())
        return false;
    out = value.getWithDefault<double>(std::numeric_limits<double>::quiet_NaN());
    return std::isfinite(out);
}

// Reads `[x, y]`, two finite numbers within max_coordinate.
bool read_point(const choc::value::ValueView& request, const char* member, Point& point,
                std::string& why) {
    const std::string name = member;
    if (!request.hasObjectMember(member)) {
        why = "missing \"" + name + "\": [x, y]";
        return false;
    }
    const auto value = request[member];
    double x = 0, y = 0;
    if (!value.isArray() || value.size() != 2 || !finite_number(value[0], x) ||
        !finite_number(value[1], y)) {
        why = "\"" + name + "\" must be [x, y], two finite numbers";
        return false;
    }
    if (std::abs(x) > max_coordinate || std::abs(y) > max_coordinate) {
        why = "\"" + name + "\" is out of range";
        return false;
    }
    point = {static_cast<float>(x), static_cast<float>(y)};
    return true;
}

// Reads the optional string member `name`; false when it is not a string.
bool read_optional_string(const choc::value::ValueView& object, const char* name,
                          std::optional<std::string>& out) {
    if (!object.hasObjectMember(name))
        return true;
    if (!object[name].isString())
        return false;
    out = object[name].getWithDefault<std::string>("");
    return true;
}

// The one view with this id, or null with the reason.
View* find_unique(View& root, const std::string& id, std::string& why) {
    View* match = nullptr;
    int matches = 0;
    const auto visit = [&](const auto& self, View& view, int depth) -> void {
        if (view.id() == id && ++matches == 1)
            match = &view;
        if (depth < max_depth)
            for (std::size_t i = 0; i < view.child_count(); ++i)
                self(self, *view.child_at(i), depth + 1);
    };
    visit(visit, root, 0);
    if (matches == 1)
        return match;
    why = matches == 0 ? "no view has the id \"" + id + "\""
                       : std::to_string(matches) + " views have the id \"" + id + "\"";
    return nullptr;
}

AutomationResult missed(std::string why) {
    return AutomationResult::failure(AutomationStatus::missed, std::move(why));
}

AutomationResult nothing_at(Point at) {
    return missed("nothing that takes input at [" + std::to_string(at.x) + ", " +
                  std::to_string(at.y) + "]");
}

choc::value::Value describe_hit(const View& target) {
    auto hit = choc::value::createObject("Hit");
    hit.setMember("id", target.id());
    hit.setMember("kind", kind_of(target));
    return hit;
}

AutomationResult input_reply(const choc::value::Value& hit, std::optional<bool> held = {}) {
    auto reply = choc::value::createObject("Input");
    reply.setMember("schema", std::string(input_schema));
    reply.setMember("hit", hit);
    if (held)
        reply.setMember("held", *held);
    return AutomationResult::success(choc::json::toString(reply));
}

AutomationResult apply_pointer(View& root, const choc::value::ValueView& request, HeldPress& held) {
    std::optional<std::string> phase, id, button_name;
    if (!read_optional_string(request, "phase", phase) || !phase)
        return bad_request("a pointer: \"phase\" is missing or not a string");
    const bool down = *phase == "down";
    const bool cancel = *phase == "cancel";
    if (!down && !cancel && *phase != "move" && *phase != "up")
        return AutomationResult::failure(AutomationStatus::unknown_request,
                                         "unknown pointer phase '" + *phase +
                                             "' (expected down, move, up or cancel)");
    std::string why;
    const bool known = down ? only_members(request, {"type", "phase", "at", "id", "button"}, why)
                       : cancel ? only_members(request, {"type", "phase", "id"}, why)
                                : only_members(request, {"type", "phase", "at", "id"}, why);
    if (!known)
        return bad_request("a pointer " + *phase + " has no member \"" + why + "\"");
    if (!read_optional_string(request, "id", id))
        return bad_request("a pointer: \"id\" is not a string");
    Point at{};
    if (!cancel && !read_point(request, "at", at, why))
        return bad_request("a pointer: " + why);

    if (down) {
        MouseButton button = MouseButton::left;
        if (!read_optional_string(request, "button", button_name))
            return bad_request("a pointer: \"button\" is not a string");
        if (button_name == "right")
            button = MouseButton::right;
        else if (button_name == "middle")
            button = MouseButton::middle;
        else if (button_name && *button_name != "left")
            return bad_request("a pointer: \"button\" must be left, right or middle");
        if (held.target.live_in(root) != nullptr)
            return AutomationResult::failure(AutomationStatus::refused, "a press is already open");
        View* target = root.hit_test(at);
        if (id) {
            const View* named = find_unique(root, *id, why);
            if (named == nullptr)
                return missed(why);
            if (target != named)
                return missed("the pointer at [" + std::to_string(at.x) + ", " +
                              std::to_string(at.y) + "] does not reach \"" + *id + "\"");
        }
        if (target == nullptr)
            return nothing_at(at);
        const auto hit = describe_hit(*target);
        // Kept before the press is delivered: a handler that closes the editor
        // then finds the press and cancels it.
        held.target.set(target);
        held.at = at;
        held.button = button;
        if (!::vellum::view::deliver_mouse_down(root, target, at, 0, 1, true, button))
            held = {};
        return input_reply(hit, held.target.has_value());
    }

    if (!held.target.has_value())
        return AutomationResult::failure(AutomationStatus::refused, "no press is open");
    View* target = held.target.live_in(root);
    if (target == nullptr) {
        held = {};
        return missed("the pressed view is no longer in the editor");
    }
    if (id && target->id() != *id)
        return bad_request("the open press is on \"" + target->id() + "\", not \"" + *id + "\"");
    const auto hit = describe_hit(*target);
    if (*phase == "move") {
        held.at = at;
        ::vellum::view::deliver_mouse_drag(root, target, at, 0, 1,
                                           ::vellum::view::PointerType::mouse, 0.5f, held.button);
    } else if (cancel) {
        cancel_held_press(root, held);
    } else {
        // Cleared first: a click handler may close the editor or press again.
        const MouseButton button = std::exchange(held, {}).button;
        ::vellum::view::MouseUpHost host;
        host.fire_click = [](const std::function<void()>& click, const std::string&,
                             std::uint16_t) {
            if (click)
                click();
        };
        ::vellum::view::deliver_mouse_up(root, target, at, 0, 1, host, button);
    }
    return input_reply(hit, held.target.live_in(root) != nullptr);
}

AutomationResult apply_input(View& root, std::string_view request_json, HeldPress& held) {
    choc::value::Value request;
    try {
        request = choc::json::parse(request_json);
    } catch (const std::exception& e) {
        return bad_request(std::string("the input request is not JSON: ") + e.what());
    }
    if (!request.isObject() || !request.hasObjectMember("type"))
        return bad_request("the input request has no type");
    if (!request["type"].isString())
        return bad_request("the input request's type is not a string");
    const auto type = request["type"].getWithDefault<std::string>("");
    if (type == "pointer")
        return apply_pointer(root, request, held);
    std::string why;
    Point start{};
    Point end{};
    int steps = 10;
    if (type == "click") {
        if (!only_members(request, {"type", "at"}, why))
            return bad_request("a click has no member \"" + why + "\"");
        if (!read_point(request, "at", start, why))
            return bad_request("a click: " + why);
    } else if (type == "drag") {
        if (!only_members(request, {"type", "from", "to", "steps"}, why))
            return bad_request("a drag has no member \"" + why + "\"");
        if (!read_point(request, "from", start, why) || !read_point(request, "to", end, why))
            return bad_request("a drag: " + why);
        if (request.hasObjectMember("steps")) {
            double value = 0;
            if (!finite_number(request["steps"], value) || value != std::floor(value) ||
                value < 1 || value > max_drag_steps)
                return bad_request("\"steps\" must be an integer from 1 to " +
                                   std::to_string(max_drag_steps));
            steps = static_cast<int>(value);
        }
    } else {
        return AutomationResult::failure(AutomationStatus::unknown_request,
                                         "unknown input type '" + type +
                                             "' (expected click, drag or pointer)");
    }

    if (held.target.live_in(root) != nullptr)
        return AutomationResult::failure(AutomationStatus::refused,
                                         "a pointer press is open; end it with up or cancel");
    View* target = root.hit_test(start);
    if (target == nullptr)
        return nothing_at(start);
    const auto hit = describe_hit(*target);
    if (type == "click")
        root.simulate_click(start);
    else
        root.simulate_drag(start, end, steps);
    return input_reply(hit);
}

AutomationResult answer_query(View& root, std::string_view query_json) {
    const View* first = &root;
    if (!query_json.empty()) {
        choc::value::Value query;
        try {
            query = choc::json::parse(query_json);
        } catch (const std::exception& e) {
            return bad_request(std::string("the query is not JSON: ") + e.what());
        }
        std::string unknown;
        if (!query.isObject())
            return bad_request("the query is not a JSON object");
        if (!only_members(query, {"what", "id"}, unknown))
            return bad_request("a query has no member \"" + unknown + "\"");
        if (!query.hasObjectMember("what") || !query["what"].isString())
            return bad_request("the query's \"what\" is missing or not a string");
        const auto what = query["what"].getWithDefault<std::string>("");
        if (what != "tree")
            return AutomationResult::failure(AutomationStatus::unknown_request,
                                             "unknown query '" + what + "' (expected tree)");
        std::optional<std::string> id;
        if (!read_optional_string(query, "id", id))
            return bad_request("the query's \"id\" is not a string");
        if (id && (first = find_unique(root, *id, unknown)) == nullptr)
            return missed(unknown);
    }
    TreeWalk walk{root};
    walk.describe(*first, 0);
    auto reply = choc::value::createObject("Tree");
    reply.setMember("schema", std::string(tree_schema));
    // Vellum's structure generation does not move when a view is added; the
    // layout generation does, and also when one is removed, moved or resized.
    reply.setMember("generation", static_cast<std::int64_t>(root.tree_layout_generation()));
    reply.setMember("nodes", walk.nodes);
    if (walk.truncated)
        reply.setMember("truncated", true);
    return AutomationResult::success(choc::json::toString(reply));
}

} // namespace

format::AutomationResult observe_view_tree(View& root, std::string_view query_json) {
    try {
        return answer_query(root, query_json);
    } catch (const std::exception& e) {
        return AutomationResult::failure(AutomationStatus::internal_error, e.what());
    }
}

format::AutomationResult inject_view_input(View& root, std::string_view request_json,
                                           HeldPress& held) {
    try {
        return apply_input(root, request_json, held);
    } catch (const std::exception& e) {
        return AutomationResult::failure(AutomationStatus::internal_error, e.what());
    }
}

void cancel_held_press(View& root, HeldPress& held) noexcept {
    const HeldPress press = std::exchange(held, {});
    if (View* target = press.target.live_in(root)) {
        try {
            ::vellum::view::deliver_mouse_cancel(root, target, press.at, 0, 1, press.button);
        } catch (...) {
            // The press is over either way; a handler's failure must not stop
            // the editor from closing.
        }
    }
}

} // namespace pulp::vellum::detail
