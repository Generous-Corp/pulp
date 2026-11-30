#include <pulp/vellum/detail/view_automation.hpp>

#include <vellum/view/geometry.hpp>
#include <vellum/view/view.hpp>
#include <vellum/view/widgets.hpp>

#include <choc/containers/choc_Value.h>
#include <choc/text/choc_JSON.h>

#include <exception>

namespace pulp::vellum::detail {

namespace {

using ::vellum::view::View;

void describe(const View& view, float origin_x, float origin_y, choc::value::Value& nodes) {
    const auto bounds = view.bounds();
    const float x = origin_x + bounds.x;
    const float y = origin_y + bounds.y;
    auto node = choc::value::createObject("Node");
    std::string kind = "view";
    if (const auto* knob = dynamic_cast<const ::vellum::view::Knob*>(&view)) {
        kind = "knob";
        node.setMember("value", static_cast<double>(knob->value()));
        node.setMember("label", knob->label());
    } else if (const auto* fader = dynamic_cast<const ::vellum::view::Fader*>(&view)) {
        kind = "fader";
        node.setMember("value", static_cast<double>(fader->value()));
        node.setMember("label", fader->label());
    } else if (const auto* toggle = dynamic_cast<const ::vellum::view::Toggle*>(&view)) {
        kind = "toggle";
        node.setMember("value", toggle->is_on());
        node.setMember("label", toggle->label());
    } else if (const auto* button = dynamic_cast<const ::vellum::view::ToggleButton*>(&view)) {
        kind = "toggle";
        node.setMember("value", button->is_on());
        node.setMember("label", button->label());
    } else if (dynamic_cast<const ::vellum::view::Checkbox*>(&view) != nullptr) {
        kind = "checkbox";
    } else if (const auto* label = dynamic_cast<const ::vellum::view::Label*>(&view)) {
        kind = "label";
        node.setMember("text", label->text());
    }
    node.setMember("kind", kind);
    node.setMember("id", view.id());
    node.setMember("x", static_cast<double>(x));
    node.setMember("y", static_cast<double>(y));
    node.setMember("width", static_cast<double>(bounds.width));
    node.setMember("height", static_cast<double>(bounds.height));
    nodes.addArrayElement(node);
    for (std::size_t i = 0; i < view.child_count(); ++i)
        describe(*view.child_at(i), x, y, nodes);
}

bool read_point(const choc::value::ValueView& value, ::vellum::view::Point& point) {
    if (!value.isArray() || value.size() != 2)
        return false;
    point.x = static_cast<float>(value[0].getWithDefault<double>(0.0));
    point.y = static_cast<float>(value[1].getWithDefault<double>(0.0));
    return true;
}

} // namespace

bool observe_view_tree(const View& root, std::string_view query_json, std::string& reply_json) {
    if (!query_json.empty()) {
        try {
            const auto query = choc::json::parse(query_json);
            if (!query.isObject() || !query.hasObjectMember("what") ||
                query["what"].getWithDefault<std::string>("") != "tree")
                return false;
        } catch (const std::exception&) {
            return false;
        }
    }
    auto nodes = choc::value::createEmptyArray();
    describe(root, 0.0f, 0.0f, nodes);
    auto reply = choc::value::createObject("Tree");
    reply.setMember("nodes", nodes);
    reply_json = choc::json::toString(reply);
    return true;
}

bool inject_view_input(View& root, std::string_view request_json, std::string& error) {
    choc::value::Value request;
    try {
        request = choc::json::parse(request_json);
    } catch (const std::exception& e) {
        error = std::string("the input request is not JSON: ") + e.what();
        return false;
    }
    if (!request.isObject() || !request.hasObjectMember("type")) {
        error = "the input request has no type";
        return false;
    }
    const auto type = request["type"].getWithDefault<std::string>("");
    if (type == "click") {
        ::vellum::view::Point at{};
        if (!request.hasObjectMember("at") || !read_point(request["at"], at)) {
            error = "a click needs \"at\": [x, y]";
            return false;
        }
        root.simulate_click(at);
        return true;
    }
    if (type == "drag") {
        ::vellum::view::Point from{};
        ::vellum::view::Point to{};
        if (!request.hasObjectMember("from") || !read_point(request["from"], from) ||
            !request.hasObjectMember("to") || !read_point(request["to"], to)) {
            error = "a drag needs \"from\": [x, y] and \"to\": [x, y]";
            return false;
        }
        int steps = 10;
        if (request.hasObjectMember("steps"))
            steps = static_cast<int>(request["steps"].getWithDefault<double>(10.0));
        root.simulate_drag(from, to, steps < 1 ? 1 : steps);
        return true;
    }
    error = "unknown input type '" + type + "' (expected click or drag)";
    return false;
}

} // namespace pulp::vellum::detail
