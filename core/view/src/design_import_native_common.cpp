#include "design_import_native_common.hpp"
#include "design_import_form_controls.hpp"
#include "design_import_svg_stroke.hpp"
#include "design_ir_helpers.hpp"

#include "design_binding_metadata.hpp"
#include "design_import_document_checks.hpp"

#include <pulp/view/border_style.hpp>
#include <pulp/view/buttons.hpp>
#include <pulp/view/canvas_widget.hpp>
#include <pulp/view/css_gradient.hpp>
#include <pulp/view/design_fidelity.hpp>
#include <pulp/view/design_frame_view.hpp>
#include <pulp/view/design_capture_lowering.hpp>
#include <pulp/view/svg_path_widget.hpp>
#include <pulp/view/text_editor.hpp>
#include <pulp/view/view.hpp>
#include <pulp/view/designed_control_painter.hpp>
#include <pulp/view/widgets.hpp>
#include <pulp/view/data_display.hpp>
#include <pulp/view/gap_widgets.hpp>
#include <pulp/view/ui_components.hpp>
#include <pulp/view/widgets/svg_line.hpp>
#include <pulp/view/widgets/svg_rect.hpp>

#include <pulp/runtime/base64.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <pulp/view/css_effect_parse.hpp>

#include <unordered_map>
#include <utility>
#include <vector>

namespace pulp::view {
namespace {

bool ends_with(std::string_view value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.substr(value.size() - suffix.size()) == suffix;
}

/// Convert a CSS `clip-path` shape function to SVG path data in view-local
/// coordinates, or nullopt when the value is not a shape this understands.
///
/// `View::set_clip_path` takes SVG path data, and CSS gives a shape function,
/// so the two need a translation that nobody had written. Without it the raw
/// `polygon(...)` text reached the path parser, failed to parse, and the clip
/// silently did nothing — an element that should have been clipped to an ADSR
/// curve painted as a full rectangle instead.
///
/// Percentages resolve against the element's own box, which is why the box
/// size has to be passed in rather than read later at paint time.
std::optional<std::string> css_clip_path_to_svg(const std::string& value,
                                                float box_w, float box_h) {
    const auto open = value.find('(');
    if (open == std::string::npos || !ends_with(value, ")")) return std::nullopt;
    std::string fn = value.substr(0, open);
    // Trim, and drop a leading fill-rule if present (`polygon(evenodd, …)`).
    while (!fn.empty() && std::isspace(static_cast<unsigned char>(fn.front())))
        fn.erase(fn.begin());
    while (!fn.empty() && std::isspace(static_cast<unsigned char>(fn.back())))
        fn.pop_back();
    if (fn != "polygon") return std::nullopt;
    if (!(box_w > 0.0f) || !(box_h > 0.0f)) return std::nullopt;

    std::string args = value.substr(open + 1, value.size() - open - 2);
    if (const auto rule = args.find(','); rule != std::string::npos) {
        const auto head = args.substr(0, rule);
        if (head.find("evenodd") != std::string::npos ||
            head.find("nonzero") != std::string::npos)
            args = args.substr(rule + 1);
    }

    // One `x y` pair per comma-separated vertex.
    auto to_px = [](const std::string& token, float basis) -> std::optional<float> {
        if (token.empty()) return std::nullopt;
        try {
            const auto number = std::stof(token);
            if (token.find('%') != std::string::npos) return number * 0.01f * basis;
            return number;  // px, or a bare number treated as px
        } catch (const std::exception&) { return std::nullopt; }
    };

    std::ostringstream out;
    std::size_t start = 0;
    bool first = true;
    while (start <= args.size()) {
        auto comma = args.find(',', start);
        if (comma == std::string::npos) comma = args.size();
        std::istringstream pair(args.substr(start, comma - start));
        std::string xs, ys, extra;
        pair >> xs >> ys;
        if (pair >> extra) return std::nullopt;  // more than two components
        const auto x = to_px(xs, box_w);
        const auto y = to_px(ys, box_h);
        if (!x || !y) return std::nullopt;
        out << (first ? "M " : " L ") << *x << " " << *y;
        first = false;
        if (comma == args.size()) break;
        start = comma + 1;
    }
    if (first) return std::nullopt;  // no vertices parsed
    out << " Z";
    return out.str();
}

std::string node_id(const IRNode& node, std::string_view path) {
    if (node.stable_anchor_id && !node.stable_anchor_id->empty())
        return *node.stable_anchor_id;
    if (auto id = attr(node, "id"); id && !id->empty())
        return *id;
    if (node.source_node_id && !node.source_node_id->empty())
        return *node.source_node_id;
    if (!node.name.empty())
        return node.name;
    return std::string(path);
}

ImportDiagnostic diagnostic(ImportDiagnosticSeverity severity,
                            ImportDiagnosticKind kind,
                            std::string code,
                            std::string path,
                            std::string message,
                            const IRNode& node,
                            std::optional<std::string> property = std::nullopt) {
    ImportDiagnostic out;
    out.severity = severity;
    out.kind = kind;
    out.code = std::move(code);
    out.path = std::move(path);
    out.message = std::move(message);
    out.property = std::move(property);
    if (node.stable_anchor_id && !node.stable_anchor_id->empty())
        out.anchor_id = *node.stable_anchor_id;
    return out;
}

bool has_text(const std::optional<std::string>& value) {
    return value && !value->empty();
}

std::string_view text_or_empty(const std::optional<std::string>& value) {
    return value ? std::string_view(*value) : std::string_view{};
}

struct AnchorLookupResult {
    View* first = nullptr;
    std::size_t matches = 0;
};

struct BindingClaim {
    const View* view = nullptr;
    std::uint64_t view_instance_id = 0;
    std::weak_ptr<const std::uint64_t> view_lifetime;
    std::string route_id;
};

std::mutex& binding_claims_mutex() {
    static auto* mutex = new std::mutex();
    return *mutex;
}

std::unordered_map<const NativeImportBindingContext*, std::vector<BindingClaim>>& binding_claims_by_context() {
    // Process-lifetime storage keeps NativeImportBindingContext destruction
    // safe for static/global contexts during process shutdown.
    static auto* claims = new std::unordered_map<const NativeImportBindingContext*, std::vector<BindingClaim>>();
    return *claims;
}

void collect_imported_views_by_anchor(View& root,
                                      std::string_view anchor,
                                      AnchorLookupResult& result) {
    if (root.anchor_id() == anchor) {
        if (result.first == nullptr)
            result.first = &root;
        ++result.matches;
    }
    for (std::size_t i = 0; i < root.child_count(); ++i) {
        collect_imported_views_by_anchor(*root.child_at(i), anchor, result);
    }
}

AnchorLookupResult find_imported_views_by_anchor(View& root, std::string_view anchor) {
    AnchorLookupResult result;
    collect_imported_views_by_anchor(root, anchor, result);
    return result;
}

NativeImportBindingDescriptor scalar_descriptor(const NativeBindingMetadata& md) {
    return NativeImportBindingDescriptor{
        .route_id = text_or_empty(md.route_id),
        .param_key = text_or_empty(md.param_key),
        .binding_module = text_or_empty(md.binding_module),
        .binding_param = text_or_empty(md.binding_param),
        .event_contract = text_or_empty(md.event_contract),
        .gesture_contract = text_or_empty(md.gesture_contract)};
}

bool has_route_required_binding_payload(const NativeBindingMetadata& md) {
    return has_text(md.param_key) ||
           has_text(md.x_param_key) ||
           has_text(md.y_param_key) ||
           has_text(md.meter_source) ||
           has_text(md.meter_channel) ||
           has_text(md.meter_value_key) ||
           has_text(md.waveform_shape) ||
           has_text(md.value_key) ||
           has_text(md.host_action);
}

bool has_binding_payload(const NativeBindingMetadata& md) {
    return has_route_required_binding_payload(md) || has_text(md.initial_value);
}

void append_binding_diagnostic(std::vector<ImportDiagnostic>* diagnostics,
                               const IRNode& node,
                               std::string_view path,
                               std::string code,
                               std::string message,
                               std::optional<std::string> property = std::nullopt) {
    if (diagnostics == nullptr) return;
    diagnostics->push_back(diagnostic(
        ImportDiagnosticSeverity::warning,
        ImportDiagnosticKind::unsupported_property,
        std::move(code),
        std::string(path),
        std::move(message),
        node,
        std::move(property)));
}

bool bind_imported_view(View& view,
                        const NativeBindingMetadata& md,
                        NativeImportBindingContext& ctx) {
    if (auto* knob = dynamic_cast<Knob*>(&view); knob && has_text(md.param_key)) {
        ctx.bind_knob(*knob, scalar_descriptor(md));
        return true;
    }
    if (auto* fader = dynamic_cast<Fader*>(&view); fader && has_text(md.param_key)) {
        ctx.bind_fader(*fader, scalar_descriptor(md));
        return true;
    }
    if (auto* checkbox = dynamic_cast<Checkbox*>(&view); checkbox && has_text(md.param_key)) {
        ctx.bind_checkbox(*checkbox, scalar_descriptor(md));
        return true;
    }
    if (auto* stepper = dynamic_cast<Stepper*>(&view); stepper && has_text(md.param_key)) {
        ctx.bind_stepper(*stepper,
                         NativeImportStepperBindingDescriptor{
                             .route_id = text_or_empty(md.route_id),
                             .param_key = text_or_empty(md.param_key),
                             .binding_module = text_or_empty(md.binding_module),
                             .binding_param = text_or_empty(md.binding_param),
                             .min = stepper->minimum(),
                             .max = stepper->maximum(),
                             .step = stepper->step()});
        return true;
    }
    if (auto* segmented = dynamic_cast<SegmentedControl*>(&view);
        segmented && has_text(md.param_key)) {
        ctx.bind_segmented(*segmented,
                           NativeImportSegmentedBindingDescriptor{
                               .route_id = text_or_empty(md.route_id),
                               .param_key = text_or_empty(md.param_key),
                               .binding_module = text_or_empty(md.binding_module),
                               .binding_param = text_or_empty(md.binding_param),
                               .segment_count =
                                   static_cast<int>(segmented->segments().size())});
        return true;
    }
    if (auto* combo = dynamic_cast<ComboBox*>(&view);
        combo && has_text(md.param_key)) {
        if (auto* combo_ctx =
                dynamic_cast<NativeImportComboBoxBindingContext*>(&ctx)) {
            combo_ctx->bind_combo_box(
                *combo,
                NativeImportSegmentedBindingDescriptor{
                    .route_id = text_or_empty(md.route_id),
                    .param_key = text_or_empty(md.param_key),
                    .binding_module = text_or_empty(md.binding_module),
                    .binding_param = text_or_empty(md.binding_param),
                    .segment_count = static_cast<int>(combo->items().size())});
            return true;
        }
        return false;
    }
    if (auto* pad = dynamic_cast<XYPad*>(&view);
        pad && has_text(md.x_param_key) && has_text(md.y_param_key)) {
        ctx.bind_xy_pad(*pad,
                        NativeImportXYPadBindingDescriptor{
                            .route_id = text_or_empty(md.route_id),
                            .x_param_key = text_or_empty(md.x_param_key),
                            .y_param_key = text_or_empty(md.y_param_key),
                            .x_binding_module = text_or_empty(md.x_binding_module),
                            .x_binding_param = text_or_empty(md.x_binding_param),
                            .y_binding_module = text_or_empty(md.y_binding_module),
                            .y_binding_param = text_or_empty(md.y_binding_param),
                            .event_contract = text_or_empty(md.event_contract),
                            .gesture_contract = text_or_empty(md.gesture_contract)});
        return true;
    }
    if (auto* level = dynamic_cast<LevelDisplay*>(&view); level && md.has_meter_input()) {
        const NativeImportMeterBindingDescriptor descriptor{
            .route_id = text_or_empty(md.route_id),
            .meter_source = text_or_empty(md.meter_source),
            .channel = text_or_empty(md.meter_channel),
            .value_key = text_or_empty(md.meter_value_key),
            .event_contract = text_or_empty(md.event_contract)};
        bind_imported_level_display(ctx, view, *level, descriptor);
        return true;
    }
    if (auto* series = dynamic_cast<SeriesDisplay*>(&view);
        series && has_text(md.param_key) && has_text(md.waveform_shape)) {
        const NativeImportWaveformBindingDescriptor descriptor{
            .route_id = text_or_empty(md.route_id),
            .param_key = text_or_empty(md.param_key),
            .shape = text_or_empty(md.waveform_shape),
            .event_contract = text_or_empty(md.event_contract)};
        bind_imported_series_display(ctx, view, *series, descriptor);
        return true;
    }
    if (auto* editor = dynamic_cast<TextEditor*>(&view);
        editor && (has_text(md.value_key) || has_text(md.initial_value))) {
        ctx.bind_text_editor(*editor,
                             NativeImportTextBindingDescriptor{
                                 .route_id = text_or_empty(md.route_id),
                                 .value_key = text_or_empty(md.value_key),
                                 .initial_value = text_or_empty(md.initial_value),
                                 .placeholder = text_or_empty(md.placeholder),
                                 .event_contract = text_or_empty(md.event_contract),
                                 .focus_contract = text_or_empty(md.focus_contract)});
        return true;
    }
    if (auto* text_button = dynamic_cast<TextButton*>(&view);
        text_button && has_text(md.host_action)) {
        ctx.bind_host_action(*text_button,
                             NativeImportHostActionDescriptor{
                                 .route_id = text_or_empty(md.route_id),
                                 .action = text_or_empty(md.host_action),
                                 .label = text_or_empty(md.host_action_label),
                                 .payload_contract = text_or_empty(md.payload_contract),
                                 .event_contract = text_or_empty(md.event_contract),
                                 .gesture_contract = text_or_empty(md.gesture_contract)});
        return true;
    }
    if (auto* toggle = dynamic_cast<ToggleButton*>(&view);
        toggle && has_text(md.param_key)) {
        if (has_text(md.choice_value)) {
            ctx.bind_choice_button(*toggle,
                                   NativeImportChoiceBindingDescriptor{
                                       .route_id = text_or_empty(md.route_id),
                                       .param_key = text_or_empty(md.param_key),
                                       .choice_value = text_or_empty(md.choice_value),
                                       .choice_label = text_or_empty(md.choice_label),
                                       .event_contract = text_or_empty(md.event_contract),
                                       .gesture_contract = text_or_empty(md.gesture_contract)});
        } else {
            ctx.bind_toggle_button(*toggle, scalar_descriptor(md));
        }
        return true;
    }
    return false;
}

bool can_bind_imported_view(View& view,
                            const NativeBindingMetadata& md,
                            NativeImportBindingContext& ctx) {
    if (dynamic_cast<Knob*>(&view) && has_text(md.param_key))
        return true;
    if (dynamic_cast<Fader*>(&view) && has_text(md.param_key))
        return true;
    if (dynamic_cast<Checkbox*>(&view) && has_text(md.param_key))
        return true;
    if (dynamic_cast<SegmentedControl*>(&view) && has_text(md.param_key))
        return true;
    if (dynamic_cast<ComboBox*>(&view) && has_text(md.param_key))
        return dynamic_cast<NativeImportComboBoxBindingContext*>(&ctx) != nullptr;
    if (dynamic_cast<Stepper*>(&view) && has_text(md.param_key))
        return true;
    if (dynamic_cast<XYPad*>(&view) && has_text(md.x_param_key) && has_text(md.y_param_key))
        return true;
    if (dynamic_cast<LevelDisplay*>(&view) && md.has_meter_input())
        return true;
    if (dynamic_cast<SeriesDisplay*>(&view) && has_text(md.param_key) &&
        has_text(md.waveform_shape))
        return true;
    if (dynamic_cast<TextEditor*>(&view) && (has_text(md.value_key) || has_text(md.initial_value)))
        return true;
    if (dynamic_cast<TextButton*>(&view) && has_text(md.host_action))
        return true;
    if (dynamic_cast<ToggleButton*>(&view) && has_text(md.param_key))
        return true;
    return false;
}

void bind_imported_node_by_anchor(View& root,
                                  const IRNode& node,
                                  NativeImportBindingContext& ctx,
                                  std::string_view path,
                                  std::vector<ImportDiagnostic>* diagnostics) {
    const auto md = NativeBindingMetadata::parse(node);
    if (has_binding_payload(md)) {
        if (!has_text(md.route_id)) {
            if (has_route_required_binding_payload(md)) {
                append_binding_diagnostic(
                    diagnostics,
                    node,
                    path,
                    "native-binding-missing-route",
                    "binding metadata has no pulpRouteId, so no binding callback was installed",
                    "pulpRouteId");
            }
        } else if (!node.stable_anchor_id || node.stable_anchor_id->empty()) {
            append_binding_diagnostic(
                diagnostics,
                node,
                path,
                "native-binding-missing-anchor",
                "binding metadata cannot bind without a stable anchor",
                "stable_anchor_id");
        } else {
            const auto matches = find_imported_views_by_anchor(root, *node.stable_anchor_id);
            if (matches.matches > 1) {
                append_binding_diagnostic(
                    diagnostics,
                    node,
                    path,
                    "native-binding-duplicate-anchor",
                    "binding anchor '" + *node.stable_anchor_id +
                        "' matched multiple materialized native views, so no binding callback was installed",
                    "stable_anchor_id");
            } else if (matches.first != nullptr) {
                if (!can_bind_imported_view(*matches.first, md, ctx)) {
                    append_binding_diagnostic(
                        diagnostics,
                        node,
                        path,
                        "native-binding-not-applied",
                        "binding metadata did not match the materialized widget type or required fields");
                } else if (!ctx.claim_import_binding(*matches.first, *md.route_id)) {
                    // claim_import_binding() happens before callback installation;
                    // keep can_bind_imported_view() in sync with bind_imported_view().
                    append_binding_diagnostic(
                        diagnostics,
                        node,
                        path,
                        "native-binding-already-applied",
                        "binding metadata for route '" + *md.route_id +
                            "' was already applied to this materialized native view",
                        "pulpRouteId");
                } else if (!bind_imported_view(*matches.first, md, ctx)) {
                    append_binding_diagnostic(
                        diagnostics,
                        node,
                        path,
                        "native-binding-not-applied",
                        "binding metadata did not match the materialized widget type or required fields");
                }
            } else {
                append_binding_diagnostic(
                    diagnostics,
                    node,
                    path,
                    "native-binding-anchor-not-found",
                    "no materialized native view found for binding anchor '" +
                        *node.stable_anchor_id + "'");
            }
        }
    }

    for (std::size_t i = 0; i < node.children.size(); ++i) {
        std::ostringstream child_path;
        child_path << path << "/children[" << i << "]";
        bind_imported_node_by_anchor(root, node.children[i], ctx, child_path.str(), diagnostics);
    }
}

std::optional<NativeWidgetKind> kind_from_audio(AudioWidgetType audio_widget) {
    switch (audio_widget) {
        case AudioWidgetType::knob: return NativeWidgetKind::knob;
        case AudioWidgetType::fader: return NativeWidgetKind::fader;
        case AudioWidgetType::meter: return NativeWidgetKind::meter;
        case AudioWidgetType::xy_pad: return NativeWidgetKind::xy_pad;
        case AudioWidgetType::waveform: return NativeWidgetKind::waveform;
        case AudioWidgetType::spectrum: return NativeWidgetKind::spectrum;
        case AudioWidgetType::toggle: return NativeWidgetKind::toggle_button;
        case AudioWidgetType::selector: return NativeWidgetKind::segmented;
        case AudioWidgetType::stepper: return NativeWidgetKind::stepper;
        case AudioWidgetType::none: break;
    }
    return std::nullopt;
}

NativeWidgetKind input_kind(const IRNode& node,
                            std::string_view path,
                            std::vector<ImportDiagnostic>& diagnostics) {
    auto type = attr(node, "type");
    if (!type) type = attr(node, "inputType");
    if (!type) type = attr(node, "html_type");

    const auto subtype = lower_copy(type.value_or("text"));
    if (subtype == "range") return NativeWidgetKind::fader;
    if (subtype == "checkbox") return NativeWidgetKind::checkbox;
    if (subtype == "text" || subtype == "search" || subtype == "email" ||
        subtype == "password" || subtype == "number") {
        return NativeWidgetKind::text_editor;
    }

    diagnostics.push_back(diagnostic(
        ImportDiagnosticSeverity::warning,
        ImportDiagnosticKind::unsupported_property,
        "native-unsupported-input-type",
        std::string(path),
        "input[type=\"" + subtype + "\"] falls back to TextEditor",
        node,
        "type"));
    return NativeWidgetKind::text_editor;
}

std::optional<NativeWidgetKind> kind_from_type(const IRNode& node,
                                               std::string_view path,
                                               std::vector<ImportDiagnostic>& diagnostics) {
    const auto type = lower_copy(node.type);
    if (type.empty()) return std::nullopt;

    if (type == "frame" || type == "view" || type == "div" || type == "section" ||
        type == "group" || type == "container" || type == "stack") {
        return NativeWidgetKind::view;
    }
    if (type == "text" || type == "label" || type == "span" || type == "p")
        return NativeWidgetKind::label;
    if (type == "button" || type == "text_button")
        return NativeWidgetKind::text_button;
    if (type == "toggle_button" || type == "toggle" || type == "switch")
        return NativeWidgetKind::toggle_button;
    if (type == "textarea" || type == "text_editor")
        return NativeWidgetKind::text_editor;
    if (type == "checkbox")
        return NativeWidgetKind::checkbox;
    if (type == "input")
        return input_kind(node, path, diagnostics);
    // Ink & Signal design-system vocabulary: a ComboBox in the library (and the
    // common web select/dropdown idioms) all materialize as the native ComboBox.
    // combo_box had no recognized type string before this — a real gap.
    if (type == "combobox" || type == "combo_box" || type == "dropdown" ||
        type == "select")
        return NativeWidgetKind::combo_box;
    if (type == "slider" || type == "range")
        return NativeWidgetKind::fader;
    // The 1-D PanControl is a linear value control; map it onto the native Fader
    // until it earns a dedicated NativeWidgetKind (see vocabulary note below).
    if (type == "pan" || type == "panner")
        return NativeWidgetKind::fader;
    // A Badge is a compact text pill; the faithful native carrier is a Label.
    if (type == "badge" || type == "chip" || type == "tag" || type == "pill")
        return NativeWidgetKind::label;
    // Structural containers from the design system collapse onto the generic
    // native View (their children import recursively).
    if (type == "panel" || type == "sidebar" || type == "side_panel" ||
        type == "toolbar" || type == "channel_strip" || type == "card")
        return NativeWidgetKind::view;
    if (type == "knob")
        return NativeWidgetKind::knob;
    if (type == "fader")
        return NativeWidgetKind::fader;
    if (type == "meter")
        return NativeWidgetKind::meter;
    if (type == "xy_pad" || type == "xypad")
        return NativeWidgetKind::xy_pad;
    if (type == "waveform")
        return NativeWidgetKind::waveform;
    if (type == "spectrum")
        return NativeWidgetKind::spectrum;
    if (type == "image" || type == "img")
        return NativeWidgetKind::image_view;
    if (type == "canvas")
        return NativeWidgetKind::canvas;
    // Decoded design vectors keep their source kind and carry canonical
    // `path_data`; route every such vector kind through SvgPathWidget before
    // the primitive-kind fallbacks below can turn it into a box.
    if (is_vector_kind(type) && attr(node, "path_data"))
        return NativeWidgetKind::svg_path;
    if (type == "svg_path" || type == "path")
        return NativeWidgetKind::svg_path;
    if (type == "svg_rect" || type == "rect")
        return NativeWidgetKind::svg_rect;
    if (type == "svg_line" || type == "line")
        return NativeWidgetKind::svg_line;

    return std::nullopt;
}

std::optional<std::string> text_for_node(const IRNode& node, NativeWidgetKind kind) {
    if (!node.text_content.empty()) return node.text_content;
    if ((kind == NativeWidgetKind::knob || kind == NativeWidgetKind::fader ||
         kind == NativeWidgetKind::meter || kind == NativeWidgetKind::xy_pad ||
         kind == NativeWidgetKind::waveform || kind == NativeWidgetKind::spectrum) &&
        !node.audio_label.empty()) {
        return node.audio_label;
    }
    if (auto label = attr(node, "aria-label"); label && !label->empty()) return *label;
    if (auto label = attr(node, "label"); label && !label->empty()) return *label;
    return std::nullopt;
}

using AssetIndex = std::unordered_map<std::string, const IRAssetRef*>;

AssetIndex index_assets(const IRAssetManifest& manifest) {
    AssetIndex out;
    for (const auto& asset : manifest.assets) {
        if (!asset.asset_id.empty())
            out.emplace(asset.asset_id, &asset);
    }
    return out;
}

void append_asset_diagnostics(const IRNode& node,
                              std::string_view path,
                              const AssetIndex& assets,
                              std::vector<ImportDiagnostic>& diagnostics) {
    std::vector<std::pair<std::string, std::string>> asset_attributes;
    for (const auto& [key, value] : node.attributes) {
        if (ends_with(key, "AssetId") && !value.empty())
            asset_attributes.emplace_back(key, value);
    }
    std::sort(asset_attributes.begin(), asset_attributes.end());

    for (const auto& [key, value] : asset_attributes) {

        auto found = assets.find(value);
        if (found == assets.end()) {
            diagnostics.push_back(diagnostic(
                ImportDiagnosticSeverity::warning,
                ImportDiagnosticKind::unresolved_asset,
                "native-missing-asset",
                std::string(path),
                "asset id '" + value + "' is not present in the asset manifest",
                node,
                key));
            continue;
        }

        for (auto asset_diagnostic : found->second->diagnostics) {
            if (asset_diagnostic.path.empty()) asset_diagnostic.path = std::string(path);
            if (!asset_diagnostic.property) asset_diagnostic.property = key;
            if (!asset_diagnostic.anchor_id && node.stable_anchor_id)
                asset_diagnostic.anchor_id = *node.stable_anchor_id;
            diagnostics.push_back(std::move(asset_diagnostic));
        }
    }
}

void append_unsupported_property_diagnostics(const IRNode& node,
                                             std::string_view path,
                                             std::vector<ImportDiagnostic>& diagnostics) {
    auto add = [&](const char* property, const std::optional<std::string>& value) {
        if (!value || value->empty()) return;
        diagnostics.push_back(diagnostic(
            ImportDiagnosticSeverity::warning,
            ImportDiagnosticKind::unsupported_property,
            "native-unsupported-property",
            std::string(path),
            std::string(property) + " is not represented by the native resolver yet",
            node,
            property));
    };

    add("backgroundGradient", node.style.background_gradient);
    // boxShadow is applied now (see apply_visual_style), so warning about it
    // would train a reader to ignore this list — the cost of a diagnostic that
    // outlives its gap is that the real ones stop being read.
    add("filter", node.style.filter);
    add("backdropFilter", node.style.backdrop_filter);
    // A lone `rotate()` IS represented now (see apply_visual_style), so only
    // the transforms still dropped are worth a warning — a list, a translate,
    // a scale, a raw matrix. Warning about the honored one would train a
    // reader to skip this list, which costs the real entries their audience.
    if (!node.style.transform ||
        !css_transform_rotation(*node.style.transform).has_value())
        add("transform", node.style.transform);

    if (node.style.position &&
        (*node.style.position == "fixed" || *node.style.position == "sticky")) {
        diagnostics.push_back(diagnostic(
            ImportDiagnosticSeverity::warning,
            ImportDiagnosticKind::unsupported_property,
            "native-unsupported-property",
            std::string(path),
            "position '" + *node.style.position + "' is not represented by the native resolver yet",
            node,
            "position"));
    }
}

// The first text node anywhere under `node` with non-empty content (a dropdown's
// selected value, a search field's placeholder) — returns the node for its style.
const IRNode* first_text_descendant_node(const IRNode& node) {
    for (const auto& c : node.children)
        if (lower_copy(c.type) == "text" && !c.text_content.empty())
            return &c;
    for (const auto& c : node.children)
        if (auto* t = first_text_descendant_node(c)) return t;
    return nullptr;
}

std::optional<std::string> first_text_descendant(const IRNode& node) {
    if (auto* t = first_text_descendant_node(node)) return t->text_content;
    return std::nullopt;
}

// True when this frame is a search field: it wraps a "Search" text (the
// placeholder), typically with a magnifier icon and a background pill. The WHOLE
// box becomes the input, not just the inner text cell.
bool is_search_container(const IRNode& node) {
    if (lower_copy(node.type) != "frame") return false;
    for (const auto& c : node.children) {
        const auto cn = lower_copy(c.name);
        if (lower_copy(c.type) == "text" &&
            (cn == "search" || cn == "searchbox" || cn == "search field"))
            return true;
    }
    return false;
}

// A "Dropdown"-named frame is a REAL dropdown only when it carries a selected
// value AND a single down-chevron. ELYSIUM reuses the "Dropdown" name for two
// other things that must NOT become ComboBoxes:
//   - an unconfigured design-system TEMPLATE whose value is the literal word
//     "Dropdown" (the stray "VST Style" placeholder);
//   - a prev/next preset CYCLER, whose icon is a WIDE "< >" pair (e.g. the
//     42×16 "Frame 41" on the ENVELOPE/FILTER/FX-RACK headers) rather than a
//     square down-chevron. Those stay static (faithful to the design) until a
//     real cycler interaction exists.
// An unconfigured design-system "Dropdown" template: a frame named "Dropdown"
// whose value is the literal word "Dropdown" (ELYSIUM's "VST Style" placeholder).
// The design never shows it; render NOTHING so it can't surface as a stray
// element between panels.
bool is_unconfigured_dropdown_template(const IRNode& node) {
    if (lower_copy(node.type) != "frame" || lower_copy(node.name) != "dropdown")
        return false;
    const auto value = first_text_descendant(node);
    return value && lower_copy(*value) == "dropdown";
}

bool looks_like_real_dropdown(const IRNode& node) {
    const auto value = first_text_descendant(node);
    if (!value || lower_copy(*value) == "dropdown") return false;
    for (const auto& c : node.children) {
        if (lower_copy(c.type) != "image") continue;
        const float w = c.style.width.value_or(0.0f);
        const float h = c.style.height.value_or(0.0f);
        if (w > 0.0f && h > 0.0f && w / h <= 1.8f) return true;  // square chevron
    }
    return false;
}

// Design-import widget recognition by Figma layer name. Designers label these
// containers explicitly (ELYSIUM's FX RACK "Dropdown" frames, the "Search"
// field), so the name is a reliable, source-honest signal — no content
// guessing. Returns nullopt when the node is not one of these.
std::optional<NativeWidgetKind> kind_from_name(const IRNode& node) {
    const auto name = lower_copy(node.name);
    const auto type = lower_copy(node.type);
    if (type == "frame" && name == "dropdown" && looks_like_real_dropdown(node))
        return NativeWidgetKind::combo_box;
    // A search field → an editable TextEditor sized to the whole box. Promote
    // the CONTAINER (not the inner text cell) so the field spans the box and the
    // placeholder isn't truncated.
    if (is_search_container(node))
        return NativeWidgetKind::text_editor;
    return std::nullopt;
}

ResolvedNativeNode resolve_node(const IRNode& node,
                                std::string_view path,
                                const AssetIndex& assets) {
    ResolvedNativeNode out;
    std::vector<ImportDiagnostic> type_scratch;
    if (!node.type.empty() && !kind_from_type(node, path, type_scratch) &&
        !is_vector_kind(lower_copy(node.type)))
        append_unknown_node_type_diagnostic(node, path, out.diagnostics);
    // Browser capture carries both the live parameter role (audio_widget) and
    // the authored presentation (type). A select is collapsed; a tab remains
    // segmented. Respect the more specific presentation before the generic
    // selector audio role can erase it.
    if (auto ua_kind = ua_form_control_kind(node)) {
        out.kind = *ua_kind;
    } else if (node.audio_widget == AudioWidgetType::selector &&
               lower_copy(node.type) == "select") {
        out.kind = NativeWidgetKind::combo_box;
    } else if (auto audio_kind = kind_from_audio(node.audio_widget)) {
        out.kind = *audio_kind;
    } else if (auto name_kind = kind_from_name(node)) {
        out.kind = *name_kind;
    } else if (auto type_kind = kind_from_type(node, path, out.diagnostics)) {
        out.kind = *type_kind;
    } else {
        out.kind = NativeWidgetKind::view;
        out.diagnostics.push_back(diagnostic(
            ImportDiagnosticSeverity::warning,
            ImportDiagnosticKind::unknown,
            "native-unsupported-node",
            std::string(path),
            "node type '" + node.type + "' falls back to View",
            node));
    }

    out.id = node_id(node, path);
    out.text = text_for_node(node, out.kind);
    append_unsupported_property_diagnostics(node, path, out.diagnostics);
    append_asset_diagnostics(node, path, assets, out.diagnostics);

    out.children.reserve(node.children.size());
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        std::ostringstream child_path;
        child_path << path << "/children[" << i << "]";
        out.children.push_back(resolve_node(node.children[i], child_path.str(), assets));
    }
    return out;
}

std::optional<float> parse_float(std::string_view value) {
    const std::string text(value);
    char* end = nullptr;
    const float parsed = std::strtof(text.c_str(), &end);
    if (end == text.c_str()) return std::nullopt;
    while (*end != '\0') {
        if (!std::isspace(static_cast<unsigned char>(*end))) return std::nullopt;
        ++end;
    }
    return parsed;
}

std::optional<float> attr_float(const IRNode& node, std::string_view key) {
    auto value = attr(node, key);
    if (!value) return std::nullopt;
    return parse_float(*value);
}

void apply_imported_image_sizing(View& view, const IRNode& node) {
    const auto sizing = imported_image_sizing_override(node);
    if (!sizing) return;

    auto& flex = view.flex();
    flex.preferred_width = sizing->width;
    flex.preferred_height = sizing->height;
    flex.dim_width = {sizing->width, DimensionUnit::px};
    flex.dim_height = {sizing->height, DimensionUnit::px};
    if (sizing->left) view.set_left(*sizing->left);
    if (sizing->top) view.set_top(*sizing->top);
}

// The native lane wants a canvas Color rather than the raw 0..255 quad.
std::optional<Color> parse_hex_color(std::string_view value) {
    auto rgba = parse_hex_color_rgba(value);
    if (!rgba) return std::nullopt;
    return Color::rgba8(static_cast<uint8_t>((*rgba)[0]),
                        static_cast<uint8_t>((*rgba)[1]),
                        static_cast<uint8_t>((*rgba)[2]),
                        static_cast<uint8_t>((*rgba)[3]));
}

FlexJustify to_flex_justify(LayoutAlign align) {
    switch (align) {
        case LayoutAlign::flex_end: return FlexJustify::end_;
        case LayoutAlign::center: return FlexJustify::center;
        case LayoutAlign::space_between: return FlexJustify::space_between;
        case LayoutAlign::space_around: return FlexJustify::space_around;
        case LayoutAlign::stretch:
        case LayoutAlign::flex_start:
            return FlexJustify::start;
    }
    return FlexJustify::start;
}

FlexAlign to_flex_align(LayoutAlign align) {
    switch (align) {
        case LayoutAlign::flex_end: return FlexAlign::end;
        case LayoutAlign::center: return FlexAlign::center;
        case LayoutAlign::stretch: return FlexAlign::stretch;
        case LayoutAlign::flex_start:
        case LayoutAlign::space_between:
        case LayoutAlign::space_around:
            return FlexAlign::start;
    }
    return FlexAlign::start;
}

std::optional<FlexAlign> parse_flex_align(std::string_view value) {
    const auto lower = lower_copy(std::string(value));
    if (lower == "auto") return FlexAlign::auto_;
    if (lower == "flex-start" || lower == "start") return FlexAlign::start;
    if (lower == "flex-end" || lower == "end") return FlexAlign::end;
    if (lower == "center") return FlexAlign::center;
    if (lower == "stretch") return FlexAlign::stretch;
    if (lower == "baseline") return FlexAlign::baseline;
    return std::nullopt;
}

std::optional<View::Overflow> parse_overflow(std::string_view value) {
    const auto lower = lower_copy(std::string(value));
    if (lower == "hidden" || lower == "clip") return View::Overflow::hidden;
    if (lower == "visible") return View::Overflow::visible;
    if (lower == "scroll" || lower == "auto") return View::Overflow::scroll;
    return std::nullopt;
}

std::optional<View::Position> parse_position(std::string_view value) {
    const auto lower = lower_copy(std::string(value));
    if (lower == "static") return View::Position::static_;
    if (lower == "relative") return View::Position::relative;
    if (lower == "absolute") return View::Position::absolute;
    if (lower == "fixed") return View::Position::fixed;
    if (lower == "sticky") return View::Position::sticky;
    return std::nullopt;
}

LabelAlign parse_label_align(std::string_view value) {
    const auto lower = lower_copy(std::string(value));
    if (lower == "center") return LabelAlign::center;
    if (lower == "right" || lower == "end") return LabelAlign::right;
    if (lower == "auto") return LabelAlign::auto_;
    if (lower == "justify") return LabelAlign::justify;
    if (lower == "match-parent") return LabelAlign::match_parent;
    return LabelAlign::left;
}

float normalized_audio_default_impl(const IRNode& node) {
    if (node.audio_max > node.audio_min)
        return std::clamp((node.audio_default - node.audio_min) /
                              (node.audio_max - node.audio_min),
                          0.0f,
                          1.0f);
    return std::clamp(node.audio_default, 0.0f, 1.0f);
}

float normalized_audio_value_impl(const IRNode& node) {
    if (auto value = attr_float(node, "value")) return std::clamp(*value, 0.0f, 1.0f);
    return normalized_audio_default_impl(node);
}

void append_resolved_diagnostics(const ResolvedNativeNode& node,
                                 std::vector<ImportDiagnostic>& diagnostics) {
    diagnostics.insert(diagnostics.end(), node.diagnostics.begin(), node.diagnostics.end());
    for (const auto& child : node.children)
        append_resolved_diagnostics(child, diagnostics);
}

// ── Faithful-vector import: resolve an SVG asset to its document text ─────────
// Percent-decode a `data:` payload (`%3C` → `<`, `+` stays literal in data URIs).
std::string svg_percent_decode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(in[i + 1]), lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

// resolve_svg_document is defined below in the named pulp::view namespace (it is
// exported via design_import_native_common.hpp so the C++ codegen reuses it).
// make_faithful_svg_frame (this anonymous namespace) calls it through that
// header declaration.

// Translate the IR's typed interactive overlays into DesignFrameView's element
// list. Only `knob` exists today; new kinds map here as they land.
std::vector<DesignFrameElement> to_frame_elements(
    const std::vector<IRInteractiveElement>& elements) {
    std::vector<DesignFrameElement> out;
    out.reserve(elements.size());
    for (const auto& e : elements) {
        DesignFrameElement el;
        switch (e.kind) {
            case InteractiveElementKind::fader:
                el.kind = DesignFrameElement::Kind::fader; break;
            case InteractiveElementKind::toggle:
                el.kind = DesignFrameElement::Kind::toggle; break;
            case InteractiveElementKind::dropdown:
                el.kind = DesignFrameElement::Kind::dropdown; break;
            case InteractiveElementKind::text_field:
                el.kind = DesignFrameElement::Kind::text_field; break;
            case InteractiveElementKind::tab_group:
                el.kind = DesignFrameElement::Kind::tab_group; break;
            case InteractiveElementKind::stepper:
                el.kind = DesignFrameElement::Kind::stepper; break;
            case InteractiveElementKind::swap:
                el.kind = DesignFrameElement::Kind::swap; break;
            case InteractiveElementKind::action:
                el.kind = DesignFrameElement::Kind::action; break;
            case InteractiveElementKind::xy_pad:
                el.kind = DesignFrameElement::Kind::xy_pad; break;
            case InteractiveElementKind::value_label:
                el.kind = DesignFrameElement::Kind::value_label; break;
            case InteractiveElementKind::custom:
                el.kind = DesignFrameElement::Kind::custom; break;
            case InteractiveElementKind::knob:
                el.kind = DesignFrameElement::Kind::knob; break;
        }
        // knob (SVG-patch) data
        el.cx = e.cx;
        el.cy = e.cy;
        el.hit_radius = e.hit_radius;
        el.needle_d = e.svg_patch_d;
        el.value = e.default_value;
        el.flash = e.flash;  // toggle: press-flash command vs sticky flip
        // overlay-control data (dropdown / text_field / tab_group)
        el.x = e.x; el.y = e.y; el.w = e.w; el.h = e.h;
        el.placeholder = e.placeholder;
        el.options = e.options;
        el.selected_index = e.selected_index;
        el.bg_color = e.bg_color;
        // swap / action / xy_pad / value_label data
        el.target_frame = e.target_frame;
        el.action = e.action;
        el.text = e.text;
        el.value_left_align = e.value_left_align;
        el.value_y = e.default_value_y;
        // custom native control — the factory id + opaque props.
        el.factory_id = e.factory_id;
        el.custom_props = e.custom_props;
        // Carry the design-source node id to the live element so the inspector's
        // Wiring lens can map a control back to its Figma node.
        if (e.source_node_id) el.source_node_id = *e.source_node_id;
        // Host-param binding key: lets DesignFrameView resolve this control
        // against the framework-agnostic HostParamSurface (element_for_param_key
        // / sync_from_host_params) when host-param routing is enabled.
        el.param_key = e.param_key;
        out.push_back(std::move(el));
    }
    return out;
}

// Build a DesignFrameView for a faithful_svg node, or nullptr (with a
// diagnostic) when its SVG asset can't be resolved — letting the caller fall
// back to normal materialization.
std::unique_ptr<View> make_faithful_svg_frame(const IRNode& node,
                                              const IRAssetManifest& manifest,
                                              std::string_view path,
                                              const std::filesystem::path& asset_base_directory,
                                              std::vector<ImportDiagnostic>& diagnostics) {
    const std::string asset_id = node.svg_asset_id.value_or("");
    const IRAssetRef* asset = asset_id.empty() ? nullptr : manifest.resolve(asset_id);
    std::string svg = asset ? resolve_svg_document(*asset, asset_base_directory)
                            : std::string{};
    if (svg.empty()) {
        diagnostics.push_back(diagnostic(
            ImportDiagnosticSeverity::warning,
            ImportDiagnosticKind::unresolved_asset,
            "native-materialize-faithful-svg-unresolved",
            std::string(path),
            asset_id.empty()
                ? "faithful_svg node has no svg_asset_id"
                : "faithful_svg asset '" + asset_id + "' could not be resolved to an SVG document",
            node,
            asset_id.empty() ? std::optional<std::string>("svg_asset_id") : std::nullopt));
        return nullptr;
    }
    // A custom control whose factory isn't registered renders inert (the baked
    // SVG underneath still shows). Diagnose it so the gap is SEEN and never
    // becomes a silent knob.
    auto diagnose_custom_controls = [&](const IRNode& n) {
        for (const auto& ie : n.interactive_elements) {
            if (ie.kind != InteractiveElementKind::custom) continue;
            if (ie.factory_id.empty() || !has_design_control_factory(ie.factory_id)) {
                diagnostics.push_back(diagnostic(
                    ImportDiagnosticSeverity::warning,
                    ImportDiagnosticKind::unsupported_property,
                    "native-materialize-custom-factory-unregistered",
                    std::string(path),
                    ie.factory_id.empty()
                        ? "custom interactive element has no factory_id (renders inert)"
                        : "custom interactive element factory '" + ie.factory_id +
                              "' is not registered (renders inert)",
                    n,
                    std::nullopt));
            }
        }
    };
    diagnose_custom_controls(node);

    auto frame = std::make_unique<DesignFrameView>(std::move(svg),
                                                   to_frame_elements(node.interactive_elements));

    // Frames 1..N: the node's alternate states, in capture order. A `swap`
    // element addresses frames POSITIONALLY, so every alternate must produce
    // exactly one add_frame call in order — an alternate whose SVG failed to
    // resolve is added blank (with its overlays) and diagnosed, never skipped,
    // because skipping would silently re-point every later swap target.
    for (std::size_t i = 0; i < node.alternate_frames.size(); ++i) {
        const IRNode& alt = node.alternate_frames[i];
        const std::string alt_id = alt.svg_asset_id.value_or("");
        const IRAssetRef* alt_asset = alt_id.empty() ? nullptr : manifest.resolve(alt_id);
        std::string alt_svg;
        if (alt_asset) alt_svg = resolve_svg_document(*alt_asset, asset_base_directory);
        if (alt_svg.empty()) {
            diagnostics.push_back(diagnostic(
                ImportDiagnosticSeverity::warning,
                ImportDiagnosticKind::unresolved_asset,
                "native-materialize-faithful-svg-frame-unresolved",
                std::string(path),
                "frame " + std::to_string(i + 1) + ": " +
                    (alt_id.empty()
                         ? "alternate frame has no svg_asset_id"
                         : "alternate frame asset '" + alt_id +
                               "' could not be resolved to an SVG document") +
                    " (added blank to keep swap target indices stable)",
                alt,
                alt_id.empty() ? std::optional<std::string>("svg_asset_id") : std::nullopt));
        }
        diagnose_custom_controls(alt);
        frame->add_frame(std::move(alt_svg), to_frame_elements(alt.interactive_elements));
    }

    // If any control carries a host-param binding key, self-wire gestures to the
    // framework-agnostic HostParamSurface so an imported design with bound
    // controls drives host parameters directly. Controls with an empty key still
    // fall back to on_value_changed, so an all-unbound frame stays inert here.
    auto bound = [](const IRNode& n) {
        return std::any_of(n.interactive_elements.begin(), n.interactive_elements.end(),
                           [](const IRInteractiveElement& e) { return !e.param_key.empty(); });
    };
    const bool any_bound =
        bound(node) || std::any_of(node.alternate_frames.begin(),
                                   node.alternate_frames.end(), bound);
    if (any_bound) frame->route_changes_to_host_params(true);
    return frame;
}

bool has_missing_asset_diagnostic(const std::vector<ImportDiagnostic>& diagnostics,
                                  std::string_view path,
                                  std::string_view asset_id) {
    if (asset_id.empty()) return false;
    for (const auto& existing : diagnostics) {
        if (existing.path == path &&
            existing.kind == ImportDiagnosticKind::unresolved_asset &&
            existing.code == "native-missing-asset" &&
            existing.message.find(std::string(asset_id)) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::unique_ptr<View> make_asset_placeholder(const IRNode& node,
                                             std::string_view path,
                                             std::string_view asset_id,
                                             std::vector<ImportDiagnostic>& diagnostics) {
    if (!has_missing_asset_diagnostic(diagnostics, path, asset_id)) {
        diagnostics.push_back(diagnostic(
            ImportDiagnosticSeverity::warning,
            ImportDiagnosticKind::unresolved_asset,
            "native-materialize-unresolved-asset",
            std::string(path),
            asset_id.empty()
                ? "image node has no resolved asset id"
                : "asset id '" + std::string(asset_id) + "' could not be resolved for native materialization",
            node,
            asset_id.empty() ? std::optional<std::string>("srcAssetId") : std::nullopt));
    }
    return std::make_unique<View>();
}

std::unique_ptr<View> make_data_display_placeholder(const IRNode& node, std::string_view path,
                                                    std::string_view id,
                                                    std::vector<ImportDiagnostic>& diagnostics) {
    diagnostics.push_back(diagnostic(ImportDiagnosticSeverity::warning,
                                     ImportDiagnosticKind::unsupported_property,
                                     "data-display-unavailable", std::string(path),
                                     "data display '" + std::string(id) +
                                         "' is unavailable; link pulp::view or pulp::view-audio",
                                     node));
    return std::make_unique<View>();
}

void apply_identity(View& view, const IRNode& node, const ResolvedNativeNode& resolved) {
    view.set_id(resolved.id);
    if (node.stable_anchor_id && !node.stable_anchor_id->empty())
        view.set_anchor_id(*node.stable_anchor_id);
    if (auto hit_testable = attr(node, "pulpHitTestable");
        hit_testable && !attr_bool(node, "pulpHitTestable")) {
        view.set_hit_testable(false);
    }
    if (auto label = resolved.text; label && !label->empty())
        view.set_access_label(*label);
}

void apply_layout(View& view, const IRNode& node, std::optional<LayoutDirection> parent_direction) {
    // Grid signal mirrors the JS codegen: display:grid OR an explicit track
    // template. Templates come from the v0/TSX contract attributes when
    // present, else from the IR layout fields the Figma producers emit
    // (gridTemplateColumns/Rows) — without the fallback a Figma GRID frame
    // switched to grid mode with an empty column list and dropped every child.
    const bool is_grid =
        (node.layout.display && *node.layout.display == "grid") ||
        node.layout.grid_template_columns || node.layout.grid_template_rows;
    if (is_grid) {
        view.set_layout_mode(LayoutMode::grid);
        auto& grid = view.grid();
        if (auto it = node.attributes.find("pulpGridTemplateColumns"); it != node.attributes.end())
            grid.template_columns = GridStyle::parse_template(it->second);
        else if (node.layout.grid_template_columns)
            grid.template_columns = GridStyle::parse_template(*node.layout.grid_template_columns);
        if (auto it = node.attributes.find("pulpGridTemplateRows"); it != node.attributes.end())
            grid.template_rows = GridStyle::parse_template(it->second);
        else if (node.layout.grid_template_rows)
            grid.template_rows = GridStyle::parse_template(*node.layout.grid_template_rows);
        // A grid with no explicit columns gets a single implicit column
        // rather than vanishing — same fallback the JS codegen emits.
        if (grid.template_columns.empty())
            grid.template_columns = GridStyle::parse_template("1fr");
        grid.column_gap = node.layout.column_gap.value_or(node.layout.gap);
        grid.row_gap = node.layout.row_gap.value_or(node.layout.gap);
        // Track flow direction. Without it a `grid-auto-flow: column` design
        // fills row-first, so implicitly-placed children land transposed.
        if (node.layout.grid_auto_flow)
            grid.auto_flow = GridStyle::parse_auto_flow(lower_copy(*node.layout.grid_auto_flow));
    }

    // Per-child grid placement: "N", "N / M", or "N / span S" line strings
    // (CSS 1-based). Named lines / span-only forms stay on auto-placement,
    // matching the JS codegen's emit_js_grid_placement.
    auto apply_grid_track = [&view](const std::optional<std::string>& value,
                                    int GridStyle::*start_field, int GridStyle::*end_field) {
        if (!value || value->empty()) return;
        auto trim = [](std::string s) {
            const auto a = s.find_first_not_of(" \t");
            const auto b = s.find_last_not_of(" \t");
            return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        };
        auto as_int = [](const std::string& t, int& out) {
            if (t.empty()) return false;
            char* end = nullptr;
            const long n = std::strtol(t.c_str(), &end, 10);
            if (end == t.c_str()) return false;
            out = static_cast<int>(n);
            return true;
        };
        const auto slash = value->find('/');
        const std::string lo = trim(slash == std::string::npos ? *value : value->substr(0, slash));
        const std::string hi = slash == std::string::npos ? std::string() : trim(value->substr(slash + 1));
        int lo_i = 0;
        if (!as_int(lo, lo_i)) return;
        view.grid().*start_field = lo_i;
        int hi_i = 0;
        if (as_int(hi, hi_i)) {
            view.grid().*end_field = hi_i;
        } else if (hi.rfind("span", 0) == 0) {
            int span = 0;
            if (as_int(trim(hi.substr(4)), span) && span > 0)
                view.grid().*end_field = lo_i + span;
        }
    };
    apply_grid_track(node.layout.grid_column, &GridStyle::grid_column_start, &GridStyle::grid_column_end);
    apply_grid_track(node.layout.grid_row, &GridStyle::grid_row_start, &GridStyle::grid_row_end);

    auto& flex = view.flex();
    flex.direction = node.layout.direction == LayoutDirection::row
        ? FlexDirection::row
        : FlexDirection::column;
    flex.justify_content = to_flex_justify(node.layout.justify);
    flex.align_items = to_flex_align(node.layout.align);
    flex.gap = node.layout.gap;
    if (node.layout.row_gap) flex.row_gap = *node.layout.row_gap;
    if (node.layout.column_gap) flex.column_gap = *node.layout.column_gap;
    flex.padding_top = node.layout.padding_top;
    flex.padding_right = node.layout.padding_right;
    flex.padding_bottom = node.layout.padding_bottom;
    flex.padding_left = node.layout.padding_left;
    if (node.layout.margin_top) flex.margin_top = *node.layout.margin_top;
    if (node.layout.margin_right) flex.margin_right = *node.layout.margin_right;
    if (node.layout.margin_bottom) flex.margin_bottom = *node.layout.margin_bottom;
    if (node.layout.margin_left) flex.margin_left = *node.layout.margin_left;
    if (node.layout.flex_grow) flex.flex_grow = *node.layout.flex_grow;
    if (node.layout.flex_shrink) flex.flex_shrink = *node.layout.flex_shrink;
    if (node.layout.flex_basis) {
        const auto dim = Dimension::parse(*node.layout.flex_basis);
        flex.dim_flex_basis = dim;
        if (dim.unit == DimensionUnit::px) flex.flex_basis = dim.value;
    }
    if (node.layout.order) flex.order = *node.layout.order;
    if (node.layout.aspect_ratio) flex.aspect_ratio = *node.layout.aspect_ratio;
    if (node.layout.wrap) flex.flex_wrap = FlexWrap::wrap;
    if (node.layout.align_self) {
        if (auto align = parse_flex_align(*node.layout.align_self)) flex.align_self = *align;
    }
    if (node.layout.align_content) {
        const auto align = lower_copy(*node.layout.align_content);
        if (align == "space-between") {
            flex.align_content_space = FlexStyle::AlignContentSpace::space_between;
        } else if (align == "space-around") {
            flex.align_content_space = FlexStyle::AlignContentSpace::space_around;
        } else if (align == "space-evenly") {
            flex.align_content_space = FlexStyle::AlignContentSpace::space_evenly;
        } else if (auto parsed = parse_flex_align(align)) {
            flex.align_content = *parsed;
        }
    }

    if (node.style.width) {
        flex.preferred_width = *node.style.width;
        flex.dim_width = {*node.style.width, DimensionUnit::px};
    }
    if (node.style.height) {
        flex.preferred_height = *node.style.height;
        flex.dim_height = {*node.style.height, DimensionUnit::px};
    }
    if (node.style.min_width) {
        flex.min_width = *node.style.min_width;
        flex.dim_min_width = {*node.style.min_width, DimensionUnit::px};
    }
    if (node.style.min_height) {
        flex.min_height = *node.style.min_height;
        flex.dim_min_height = {*node.style.min_height, DimensionUnit::px};
    }
    if (node.style.max_width) {
        flex.max_width = *node.style.max_width;
        flex.dim_max_width = {*node.style.max_width, DimensionUnit::px};
    }
    if (node.style.max_height) {
        flex.max_height = *node.style.max_height;
        flex.dim_max_height = {*node.style.max_height, DimensionUnit::px};
    }

    const bool parent_is_row = parent_direction && *parent_direction == LayoutDirection::row;
    const bool parent_is_column = parent_direction && *parent_direction == LayoutDirection::column;
    // An authored main-axis height is captured design geometry. Keep it from
    // being compressed by the host viewport, matching the generated-JS path,
    // unless the source supplied its own shrink policy.
    if (parent_is_column && node.style.height && !node.layout.flex_shrink)
        flex.flex_shrink = 0.0f;
    const bool has_explicit_align_self = node.layout.align_self.has_value();
    if (node.layout.width_mode == SizingMode::fill && !node.style.width) {
        if (!parent_direction || parent_is_row) {
            flex.flex_grow = std::max(flex.flex_grow, 1.0f);
        } else if (parent_is_column && !has_explicit_align_self) {
            flex.align_self = FlexAlign::stretch;
        }
    }
    if (node.layout.height_mode == SizingMode::fill && !node.style.height) {
        if (!parent_direction || parent_is_column) {
            flex.flex_grow = std::max(flex.flex_grow, 1.0f);
        } else if (parent_is_row && !has_explicit_align_self) {
            flex.align_self = FlexAlign::stretch;
        }
    }
    if (node.layout.width_mode == SizingMode::hug && !node.style.width)
        flex.dim_width = {0.0f, DimensionUnit::auto_};
    if (node.layout.height_mode == SizingMode::hug && !node.style.height)
        flex.dim_height = {0.0f, DimensionUnit::auto_};

    // Resize constraints, through the shared mapping every lane consults.
    // Translate the requested design axis through the parent's flex direction:
    // main-axis fill is grow, cross-axis fill is stretch.
    const auto constraints = resolve_layout_constraints(node.layout.h_constraint, node.layout.v_constraint);
    if (constraints.margin_left_auto) {
        flex.dim_margin_left = {0.0f, DimensionUnit::auto_};
        flex.margin_left = -1.0f;
    }
    if (constraints.margin_right_auto) {
        flex.dim_margin_right = {0.0f, DimensionUnit::auto_};
        flex.margin_right = -1.0f;
    }
    if (constraints.margin_top_auto) {
        flex.dim_margin_top = {0.0f, DimensionUnit::auto_};
        flex.margin_top = -1.0f;
    }
    if (constraints.margin_bottom_auto) {
        flex.dim_margin_bottom = {0.0f, DimensionUnit::auto_};
        flex.margin_bottom = -1.0f;
    }
    if ((constraints.scale_width || constraints.stretch_width) && parent_is_row)
        flex.flex_grow = std::max(flex.flex_grow, 1.0f);
    if ((constraints.scale_height || constraints.stretch_height) &&
        (!parent_direction || parent_is_column))
        flex.flex_grow = std::max(flex.flex_grow, 1.0f);
    const bool fill_width_cross = constraints.stretch_width &&
                                  (!parent_direction || parent_is_column);
    const bool fill_height_cross = constraints.stretch_height && parent_is_row;
    if ((fill_width_cross || fill_height_cross) && !has_explicit_align_self)
        flex.align_self = FlexAlign::stretch;
    if (fill_width_cross && !has_explicit_align_self && !node.style.min_width)
        flex.dim_min_width = {100.0f, DimensionUnit::percent};
    if (fill_height_cross && !has_explicit_align_self && !node.style.min_height)
        flex.dim_min_height = {100.0f, DimensionUnit::percent};
}

// Every CSS color a design can write, from ONE place: the hex fast path, then
// the shared CSS parser. Every paint site (background, text `color`, border and
// the four per-side borders) goes through it, because a fallback that lives at
// one call site leaves its siblings silently dropping `rgba(...)`: a Figma
// hairline demoted to a 1px frame filled rgba(171,171,171,0.1) vanished, and a
// `color: rgba(...)` lost its text and borders while its background survived.
// The allowlist decides whether a colour reaches the paint site at all, so a
// function missing from it is a colour silently NOT applied. `oklab()` /
// `oklch()` are the forms Chromium serializes every modern colour syntax into;
// without them a captured accent label rendered in the default text colour.
static std::optional<Color> parse_any_css_color(const std::string& value) {
    if (auto color = parse_hex_color(value)) return color;
    if (value.rfind("rgb", 0) == 0 || value.rfind("hsl", 0) == 0 ||
        value.rfind("oklab", 0) == 0 || value.rfind("oklch", 0) == 0 ||
        value == "transparent")
        return parse_css_color(value);
    return std::nullopt;
}

// Indicator provenance changes theme precedence, so a parser fallback must
// never turn malformed authored text into an authoritative colour. Keep this
// validation identical to the generated-JS/WidgetBridge path.
static std::optional<Color> parse_indicator_css_color(const std::string& value) {
    if (!css_color_syntax_supported(value)) return std::nullopt;
    return parse_any_css_color(value);
}

void apply_visual_style(View& view, const IRStyle& style,
                        bool skip_border = false,
                        bool skip_box_shadow = false) {
    if (style.background_color) {
        if (auto color = parse_any_css_color(*style.background_color))
            view.set_background_color(*color);
    }
    // A CSS background-gradient (the light "hero" panels and the cube/prism/
    // cylinder illustration fills in real Figma imports) paints over the solid
    // background_color. Dropping it was the dominant ELYSIUM dark/light parity
    // gap — see core/view/src/css_gradient.cpp for the shared parser.
    if (style.background_gradient && !style.background_gradient->empty())
        apply_css_background_gradient(view, *style.background_gradient);

    // Box-shadows, in CSS author order. A knob whose softness IS its shadow
    // stack (an inset sheen plus spread rings) otherwise renders as a flat,
    // hard-edged disc that reads as a gradient bug. The first layer paints ON
    // TOP (add_box_shadow appends and the painter iterates in reverse), which is
    // the IR's order, so set-then-append reproduces the cascade. `skip_box_shadow`
    // marks a node whose body the layer BENEATH paints (body_is_painted_beneath()):
    // installing the stack there would composite each translucent layer twice.
    if (!skip_box_shadow && !style.box_shadow.empty()) {
        bool first = true;
        for (const auto& layer : style.box_shadow) {
            // A layer whose colour will not parse is DROPPED rather than
            // defaulted to black: a shadow nobody asked for is more visible
            // than a shadow that is missing, and the census below still counts
            // the node as carrying shadows.
            const auto color = parse_any_css_color(layer.color);
            if (!color) continue;
            if (first) {
                view.set_box_shadow(layer.offset_x, layer.offset_y, layer.blur,
                                    layer.spread, *color, layer.inset);
                first = false;
            } else {
                view.add_box_shadow(layer.offset_x, layer.offset_y, layer.blur,
                                    layer.spread, *color, layer.inset);
            }
        }
    }
    if (style.background_repeat)
        view.set_background_repeat(*style.background_repeat);
    if (style.background_position)
        view.set_background_position(*style.background_position);
    if (style.background_size)
        view.set_background_size(*style.background_size);
    if (style.background_origin)
        view.set_background_origin(*style.background_origin);
    // object-fit is honored by ImageView::paint; plain Views keep it in the bridge's
    // style_extras slot, so the native tree matches the JS lane's setObjectFit.
    if (style.object_fit)
        view.set_object_fit(*style.object_fit);
    if (style.color) {
        if (auto color = parse_any_css_color(*style.color))
            view.set_inheritable_text_color(*color);
    }
    if (style.opacity)
        view.set_opacity(*style.opacity);
    if (style.border_radius)
        view.set_border_radius(*style.border_radius);

    // Filters, backdrop filters and blend modes, lowered the way the JS lane does
    // (web-compat-style-decl-paint.js routes the blur radius to setBackdropFilter ->
    // View::set_backdrop_blur) so both lanes render the same document equally soft.
    // An atmospheric design depends on it: a 60px bloom with no blur is a solid shape.
    if (style.filter) {
        if (const auto radius = css_blur_radius(*style.filter))
            view.set_filter_blur(*radius);
    }
    if (style.backdrop_filter) {
        // The blur radius is set whatever else the list holds: repaint damage
        // reads the scalar to size the region a change reaches, and a frosted
        // node that also saturates still spreads by its blur.
        if (const auto radius = css_blur_radius(*style.backdrop_filter))
            view.set_backdrop_blur(*radius);
        // Anything beyond a blur — `saturate()`, `brightness()`, `invert()` —
        // needs the whole list, and is carried separately so a blur-only value
        // still takes the scalar path it always took. Reading only the blur out
        // of such a list renders a desaturating backdrop at full saturation,
        // which reads as a colour bug rather than as a missing filter.
        auto chain = css_filter_chain(*style.backdrop_filter);
        const bool blur_only =
            std::all_of(chain.begin(), chain.end(), [](const auto& entry) {
                return entry.kind ==
                       canvas::Canvas::FilterChainEntry::Kind::blur;
            });
        if (!chain.empty() && !blur_only) {
            std::vector<View::FilterOp> ops;
            ops.reserve(chain.size());
            for (const auto& entry : chain) {
                View::FilterOp op;
                using CanvK = canvas::Canvas::FilterChainEntry::Kind;
                using ViewK = View::FilterOp::Kind;
                switch (entry.kind) {
                    case CanvK::blur:        op.kind = ViewK::blur;        break;
                    case CanvK::brightness:  op.kind = ViewK::brightness;  break;
                    case CanvK::contrast:    op.kind = ViewK::contrast;    break;
                    case CanvK::grayscale:   op.kind = ViewK::grayscale;   break;
                    case CanvK::hue_rotate:  op.kind = ViewK::hue_rotate;  break;
                    case CanvK::invert:      op.kind = ViewK::invert;      break;
                    case CanvK::opacity:     op.kind = ViewK::opacity;     break;
                    case CanvK::saturate:    op.kind = ViewK::saturate;    break;
                    case CanvK::sepia:       op.kind = ViewK::sepia;       break;
                    case CanvK::drop_shadow: op.kind = ViewK::drop_shadow; break;
                }
                op.amount = entry.amount;
                op.angle_deg = entry.angle_deg;
                ops.push_back(op);
            }
            view.set_backdrop_filter_chain(std::move(ops));
        }
    }
    if (style.mix_blend_mode) {
        if (const auto mode = css_blend_mode(*style.mix_blend_mode))
            view.set_mix_blend_mode(*mode);
    }
    // A rotation, about the view's centre — the same reading and the same
    // pivot the JS lane's setRotation uses, so a design that rotates renders
    // the same through both. An importer only sets this once it has put the
    // node's box in the PRE-rotation frame; a box that still includes the
    // rotation would be transformed twice, which is why the shared parser
    // refuses everything but a lone `rotate()`.
    //
    // Without it a 3px bar rotated into a diagonal — the shape every ADSR
    // envelope and every knob pointer is made of — drew as a flat horizontal
    // stub.
    if (style.transform) {
        if (const auto degrees = css_transform_rotation(*style.transform))
            view.set_rotation(*degrees);
    }
    if (style.clip_path && !css_keyword_is_none(*style.clip_path)) {
        // `set_clip_path` takes SVG path data, but CSS gives a shape function.
        // Handing `polygon(4% 87%, …)` straight through produced a string the
        // path parser could not read, so the clip silently did nothing and the
        // element painted as a full rectangle: an ADSR envelope drawn as a
        // clipped gradient came out as solid blocks covering its own labels.
        const auto box_w = style.width.value_or(0.0f);
        const auto box_h = style.height.value_or(0.0f);
        auto path = css_clip_path_to_svg(*style.clip_path, box_w, box_h);
        if (path) view.set_clip_path(*path);
        else if (style.clip_path->find("polygon") == std::string::npos)
            // Anything not a shape function is already path data (or a url()
            // reference we cannot resolve); pass it through unchanged rather
            // than dropping a clip that used to work.
            view.set_clip_path(*style.clip_path);
    }
    // A rasterized-vector image (a Figma vector/line exported as a PNG) carries
    // the source stroke as border_color/border_width, but the stroke is already
    // baked into the raster. Drawing it again paints a spurious box outline —
    // the visible bug was a bright purple rectangle around the FILTER & EQ curve
    // (Vector 3, stroke #7e6aff). Skip the border for those nodes.
    if (!skip_border) {
        if (style.border_width)
            view.set_border_width(*style.border_width);
        if (style.border_color) {
            if (auto color = parse_any_css_color(*style.border_color))
                view.set_border_color(*color);
        }
        if (style.border_top_width) view.set_border_top_width(*style.border_top_width);
        if (style.border_right_width) view.set_border_right_width(*style.border_right_width);
        if (style.border_bottom_width) view.set_border_bottom_width(*style.border_bottom_width);
        if (style.border_left_width) view.set_border_left_width(*style.border_left_width);
        if (style.border_top_color) {
            if (auto color = parse_any_css_color(*style.border_top_color))
                view.set_border_top_color(*color);
        }
        if (style.border_right_color) {
            if (auto color = parse_any_css_color(*style.border_right_color))
                view.set_border_right_color(*color);
        }
        if (style.border_bottom_color) {
            if (auto color = parse_any_css_color(*style.border_bottom_color))
                view.set_border_bottom_color(*color);
        }
        if (style.border_left_color) {
            if (auto color = parse_any_css_color(*style.border_left_color))
                view.set_border_left_color(*color);
        }
        // The same keyword table the bridge's setBorderStyle uses; an unknown
        // keyword keeps the solid default.
        if (style.border_style) {
            if (auto bs = border_style_from_css(*style.border_style))
                view.set_border_style(*bs);
        }
    }
    if (style.border_top_left_radius) view.set_corner_radius_tl(*style.border_top_left_radius);
    if (style.border_top_right_radius) view.set_corner_radius_tr(*style.border_top_right_radius);
    if (style.border_bottom_right_radius) view.set_corner_radius_br(*style.border_bottom_right_radius);
    if (style.border_bottom_left_radius) view.set_corner_radius_bl(*style.border_bottom_left_radius);
    if (style.font_family) view.set_inheritable_font_family(*style.font_family);
    if (style.font_size) view.set_inheritable_font_size(*style.font_size);
    if (style.font_weight) view.set_inheritable_font_weight(*style.font_weight);
    if (style.letter_spacing) view.set_inheritable_letter_spacing(*style.letter_spacing);
    if (style.text_align) view.set_inheritable_text_align(static_cast<int>(parse_label_align(*style.text_align)));
    // The clip an importer resolved for THIS node along CSS's containing-block
    // chain, in the node's own coordinate space. Applied to the node's own ink
    // only — its children carry their own — so a node that escapes an
    // `overflow: hidden` box it is nested inside is not clipped by being there,
    // and a node moved to a new parent keeps the clip its old one gave it.
    // Absent on every source that does not resolve a clip chain, which is why
    // native and authored trees are unaffected.
    if (style.clip_rect) {
        view.set_ancestor_clip_rect(Rect{style.clip_rect->x, style.clip_rect->y,
                                         style.clip_rect->width,
                                         style.clip_rect->height});
        view.set_ancestor_clip_radii(
            style.clip_rect->radius_tl, style.clip_rect->radius_tr,
            style.clip_rect->radius_br, style.clip_rect->radius_bl);
    }
    if (style.overflow) {
        if (auto overflow = parse_overflow(*style.overflow)) {
            view.set_overflow(*overflow);
            // Imported clipping containers opt into circle-marker clip
            // tolerance so an XY-pad-style value dot positioned at an edge value
            // is admitted rather than chopped by the strict clip. Native trees
            // leave this off (default) and clip strictly.
            if (*overflow == View::Overflow::hidden ||
                *overflow == View::Overflow::scroll)
                view.set_clip_marker_tolerance(true);
        }
    }
    // `pointer-events` is a design's only way to say "this layer is decoration,
    // do not let it eat presses". A panel stacks glows, gradient washes and
    // vignette bands over its controls; without this the topmost band wins every
    // hit-test and the panel renders correctly while responding to nothing.
    //
    // Only `none` is honoured. The other CSS values (`visiblePainted`, `stroke`,
    // `fill`, ...) are SVG-specific hit-test modes that this tree has no
    // equivalent for, and treating them as `auto` matches what a browser does
    // for a non-SVG box.
    if (style.pointer_events && *style.pointer_events == "none")
        view.set_pointer_events(View::PointerEvents::none);
    if (style.position) {
        if (auto position = parse_position(*style.position)) view.set_position(*position);
    }
    if (style.top) view.set_top(*style.top);
    if (style.right) view.set_right(*style.right);
    if (style.bottom) view.set_bottom(*style.bottom);
    if (style.left) view.set_left(*style.left);
    if (style.z_index) view.set_z_index(*style.z_index);
}

void apply_label_style(Label& label, const IRStyle& style) {
    if (style.font_family) label.set_font_family(*style.font_family);
    if (style.font_size) label.set_font_size(*style.font_size);
    if (style.font_weight) label.set_font_weight(*style.font_weight);
    if (style.font_style) {
        const auto slant = lower_copy(*style.font_style);
        if (slant == "italic") label.set_font_style(1);
        else if (slant.rfind("oblique", 0) == 0) label.set_font_style(2);
    }
    if (style.letter_spacing) label.set_letter_spacing(*style.letter_spacing);
    if (style.line_height) label.set_line_height(*style.line_height);
    if (style.text_align) label.set_text_align(parse_label_align(*style.text_align));
    if (style.color) {
        if (auto color = parse_any_css_color(*style.color)) label.set_text_color(*color);
    }
    if (style.text_transform) {
        const auto value = lower_copy(*style.text_transform);
        if (value == "uppercase") label.set_text_transform(Label::TextTransform::uppercase);
        else if (value == "lowercase") label.set_text_transform(Label::TextTransform::lowercase);
        else if (value == "capitalize") label.set_text_transform(Label::TextTransform::capitalize);
    }
    if (style.text_overflow)
        label.set_text_overflow_ellipsis(lower_copy(*style.text_overflow) == "ellipsis");
    if (style.white_space) {
        const auto value = lower_copy(*style.white_space);
        using Mode = View::WhiteSpaceMode;
        Mode mode = Mode::normal;
        if      (value == "nowrap")       mode = Mode::nowrap;
        else if (value == "pre")          mode = Mode::pre;
        else if (value == "pre-wrap")     mode = Mode::pre_wrap;
        else if (value == "pre-line")     mode = Mode::pre_line;
        else if (value == "break-spaces") mode = Mode::break_spaces;
        label.set_white_space_mode(mode);
        label.set_multi_line(mode != Mode::nowrap);
    }
    if (style.text_decoration) {
        const auto value = lower_copy(*style.text_decoration);
        if (value.find("underline") != std::string::npos)
            label.set_text_decoration(Label::TextDecoration::underline);
        else if (value.find("line-through") != std::string::npos)
            label.set_text_decoration(Label::TextDecoration::line_through);
        else if (value.find("overline") != std::string::npos)
            label.set_text_decoration(Label::TextDecoration::overline);
    }
    if (style.white_space && lower_copy(*style.white_space) != "nowrap")
        label.set_multi_line(true);
    // The rule every lane shares (design_ir_helpers.hpp); the Label default is top.
    const auto valign = imported_vertical_align(style);
    if (valign == ImportedVerticalAlign::center)
        label.set_vertical_align(canvas::TextVerticalAlign::center);
    else if (valign == ImportedVerticalAlign::bottom)
        label.set_vertical_align(canvas::TextVerticalAlign::bottom);
}

canvas::AttributedString build_attributed_text(const IRNode& node) {
    if (node.text_runs.empty() || node.text_content.empty()) return {};

    canvas::TextSpan base;
    base.inherit_font_family = !node.style.font_family.has_value();
    base.inherit_font_size = !node.style.font_size.has_value();
    base.inherit_font_weight = !node.style.font_weight.has_value();
    base.inherit_font_slant = !node.style.font_style.has_value();
    base.inherit_letter_spacing = !node.style.letter_spacing.has_value();
    base.inherit_color = !node.style.color.has_value();
    if (node.style.font_family) base.font_family = *node.style.font_family;
    if (node.style.font_size) base.font_size = *node.style.font_size;
    if (node.style.font_weight) base.font_weight = *node.style.font_weight;
    if (node.style.font_style) {
        const auto slant = lower_copy(*node.style.font_style);
        base.font_slant = slant.rfind("oblique", 0) == 0 ? 2
                         : slant == "italic" ? 1 : 0;
        base.italic = base.font_slant != 0;
    }
    if (node.style.letter_spacing)
        base.letter_spacing = *node.style.letter_spacing;
    if (node.style.color) {
        if (const auto color = parse_any_css_color(*node.style.color))
            base.color = *color;
    }

    std::vector<const IRTextRun*> runs;
    for (const auto& run : node.text_runs)
        if (run.start < run.end && run.start <
            static_cast<int>(node.text_content.size())) runs.push_back(&run);
    std::sort(runs.begin(), runs.end(), [](const auto* a, const auto* b) {
        return a->start < b->start;
    });

    canvas::AttributedString attributed;
    const int text_size = static_cast<int>(node.text_content.size());
    const auto snap_utf8 = [&](int offset) {
        offset = std::clamp(offset, 0, text_size);
        while (offset > 0 && offset < text_size &&
               (static_cast<unsigned char>(node.text_content[
                    static_cast<std::size_t>(offset)]) & 0xC0) == 0x80) {
            ++offset;
        }
        return offset;
    };
    auto append = [&](int begin, int end, canvas::TextSpan style) {
        if (end <= begin) return;
        style.text = node.text_content.substr(
            static_cast<std::size_t>(begin),
            static_cast<std::size_t>(end - begin));
        attributed.append(std::move(style));
    };
    int cursor = 0;
    for (const auto* run : runs) {
        int begin = std::max(cursor, snap_utf8(run->start));
        int end = std::max(begin, snap_utf8(run->end));
        if (end <= cursor) continue;
        append(cursor, begin, base);
        auto style = base;
        if (run->font_size) {
            style.font_size = *run->font_size;
            style.inherit_font_size = false;
        }
        if (run->font_weight) {
            style.font_weight = *run->font_weight;
            style.inherit_font_weight = false;
        }
        if (run->font_family) {
            style.font_family = *run->font_family;
            style.inherit_font_family = false;
        }
        if (run->font_style) {
            const auto slant = lower_copy(*run->font_style);
            style.font_slant = slant.rfind("oblique", 0) == 0 ? 2
                              : slant == "italic" ? 1 : 0;
            style.italic = style.font_slant != 0;
            style.inherit_font_slant = false;
        }
        if (run->letter_spacing) {
            style.letter_spacing = *run->letter_spacing;
            style.inherit_letter_spacing = false;
        }
        if (run->color) {
            if (const auto color = parse_any_css_color(*run->color)) {
                style.color = *color;
                style.inherit_color = false;
            }
        }
        if (run->text_decoration) {
            style.decoration_override = true;
            const auto decoration = lower_copy(*run->text_decoration);
            if (decoration.find("underline") != std::string::npos)
                style.decoration = canvas::TextDecoration::underline;
            else if (decoration.find("line-through") != std::string::npos)
                style.decoration = canvas::TextDecoration::strikethrough;
            else if (decoration.find("overline") != std::string::npos)
                style.decoration = canvas::TextDecoration::overline;
        }
        append(begin, end, std::move(style));
        cursor = end;
    }
    append(cursor, text_size, base);
    return attributed;
}

void apply_text_runs(Label& label, const IRNode& node) {
    auto attributed = build_attributed_text(node);
    if (!attributed.empty())
        label.set_attributed_string(std::move(attributed));
}

void apply_svg_paint(SvgPathWidget& path, const IRNode& node) {
    for (const char* key : {"svg_fill", "fill"}) {
        if (auto fill = attr(node, key)) {
            if (*fill == "none") path.clear_fill();
            else if (auto color = parse_any_css_color(*fill)) path.set_fill_color(*color);
            break;
        }
    }
    for (const char* key : {"svg_fill_gradient", "fillGradient"}) {
        if (auto gradient = attr(node, key)) {
            if (!gradient->empty()) path.set_fill_gradient(*gradient);
            break;
        }
    }
    // The winding rule decides which regions of a multi-subpath path are
    // holes — a subtracted icon baked as same-direction contours fills solid
    // without it. `svg_fill_rule` is the IR-canonical key (design_ir_json);
    // `fill-rule` / `fillRule` are the raw SVG/JSX spellings this lane's
    // other paint attributes already use.
    for (const char* key : {"svg_fill_rule", "fill-rule", "fillRule"}) {
        if (auto rule = attr(node, key)) {
            if (*rule == "evenodd") path.set_fill_rule(canvas::FillRule::evenodd);
            else if (*rule == "nonzero") path.set_fill_rule(canvas::FillRule::nonzero);
            break;
        }
    }
    for (const char* key : {"svg_stroke", "stroke"}) {
        if (auto stroke = attr(node, key)) {
            if (*stroke == "none") path.clear_stroke();
            else if (auto color = parse_any_css_color(*stroke)) path.set_stroke_color(*color);
            break;
        }
    }
    // Gradient stroke — `svg_stroke_gradient` is the IR-canonical key
    // (design_ir_json), `strokeGradient` the raw envelope/JSX spelling. The
    // widget prefers the gradient over the solid set above and falls back to
    // it when the CSS string won't parse, so order here doesn't matter.
    for (const char* key : {"svg_stroke_gradient", "strokeGradient"}) {
        if (auto grad = attr(node, key)) {
            if (!grad->empty()) path.set_stroke_gradient(*grad);
            break;
        }
    }
    for (const char* key : {"svg_stroke_width", "stroke-width", "strokeWidth"}) {
        if (auto stroke_width = attr_float(node, key)) {
            path.set_stroke_width(*stroke_width);
            break;
        }
    }
    const auto stroke_style = svg_stroke_style_attributes(node);
    if (stroke_style.cap)
        path.set_stroke_cap(*stroke_style.cap);
    if (stroke_style.join)
        path.set_stroke_join(*stroke_style.join);
    if (stroke_style.miter_limit)
        path.set_stroke_miter_limit(*stroke_style.miter_limit);
}

void apply_svg_paint(SvgRectWidget& rect, const IRNode& node) {
    if (auto fill = attr(node, "fill")) {
        if (*fill == "none") rect.clear_fill();
        else if (auto color = parse_any_css_color(*fill)) rect.set_fill_color(*color);
    }
    if (auto stroke = attr(node, "stroke")) {
        if (*stroke == "none") rect.clear_stroke();
        else if (auto color = parse_any_css_color(*stroke)) rect.set_stroke_color(*color);
    }
    if (auto stroke_width = attr_float(node, "stroke-width"))
        rect.set_stroke_width(*stroke_width);
}

void apply_svg_paint(SvgLineWidget& line, const IRNode& node) {
    if (auto stroke = attr(node, "stroke")) {
        if (*stroke == "none") line.clear_stroke();
        else if (auto color = parse_any_css_color(*stroke)) line.set_stroke_color(*color);
    }
    if (auto stroke_width = attr_float(node, "stroke-width"))
        line.set_stroke_width(*stroke_width);
}

// True when this node's BODY is drawn by the layer beneath it — the capture
// bitmap (`capture`) or the lowered native node it was hoisted out of
// (`underlay`). The lowering records Chrome's computed appearance on the
// control regardless, so its geometry survives a round-trip; painting that
// appearance again composites every box-shadow layer TWICE. Doubling a
// 0.5-alpha offset layer takes its halo to 0.75 and stretches the visible
// tail, which reads as a dark crescent under a dial that the browser draws
// with a clean gap.
bool body_is_painted_beneath(const IRNode& node) {
    const auto body = attr(node, "designed_body").value_or("");
    return body == "underlay" || body == "capture";
}

// Skin a knob with its captured body disc when hoist_captured_art_knobs +
// enrich have stamped an absolute asset_path (+ png_natural + opaque-core rect).
// A single-frame sprite renders the design's disc and core-fits it to the box;
// the engine overlays the native rotating notch, so the knob stays interactive.
// No-op when the knob carries no captured-art metadata (a default synth knob).
// A control that describes its OWN body — a gradient, a background, a border or
// shadows — has already had that body painted by the box pipeline. Installing
// the value-only skin makes the widget's stock body rendering unreachable, so
// the two stop fighting over the same pixels.
//
// Without it a model's correct knob idiom (a gradient cap, a hairline border,
// an inset highlight, a drop shadow) was overpainted by the stock arc, wedge
// and indicator — the panel showed a blue arc, a teal wedge and a large orange
// pie slice over a gradient surviving only in patches.
//
// Captured art keeps its own skin: that path already composes correctly, and a
// sprite disc is a body too.
bool apply_designed_body_skin(View& control, const IRNode& node) {
    if (attr(node, "asset_path")) return false;  // captured art owns its skin
    // A control whose body is drawn by the layer beneath it — the capture
    // bitmap (`capture`) or a lowered native node (`underlay`) — has none of
    // its own, so without this skin it paints an opaque default body over the
    // design; the bitmap's EXISTENCE used to be what enforced that.
    const auto body = attr(node, "designed_body").value_or("");
    const bool has_body = node.style.background_gradient || node.style.background_color ||
                          node.style.border_width || !node.style.box_shadow.empty();
    if (!has_body && body != "capture" && body != "underlay") return false;

    // Colours come from the DESIGN's tokens when the importer carried them.
    // A default-constructed skin has a hardcoded teal accent, which is how a
    // warm cream panel ended up with teal arcs and a green meter while the
    // browser capture beside it was perfectly coherent.
    DesignedControlSkin skin;
    if (const auto hex = attr(node, "design_accent"); hex && !hex->empty())
        skin.accent = parse_css_color(*hex);
    if (const auto hex = attr(node, "design_track"); hex && !hex->empty())
        skin.track = parse_css_color(*hex);
    if (const auto hex = attr(node, "design_indicator"); hex && !hex->empty())
        if (const auto parsed = parse_indicator_css_color(*hex))
            skin.indicator = *parsed;
    // Browser capture can isolate a fader's authored thumb even when the
    // static thumb asset is pruned before persistence. Preserve that durable
    // per-control color over the broader design token, just as
    // `knob_ind_color` below preserves a captured knob pointer.
    if (const auto hex = attr(node, "fader_ind_color"); hex && !hex->empty())
        if (const auto parsed = parse_indicator_css_color(*hex)) {
            skin.indicator = *parsed;
            skin.indicator_authored = true;
        }

    // Where the value ring rides.
    //
    // The control's box IS the design's body box — it comes from the author's
    // `[data-pulp-paint]` rect, which is the dial element itself. So ANY scale
    // at or below 0.5 necessarily paints on top of the body, and the old fixed
    // 0.46 put the arc at 92% of the body radius: straight across the brushed
    // cap the design had just drawn. No constant can satisfy "the design owns
    // the body", because the constant is a fraction of the body.
    //
    // Derive it from the body EDGE instead: half the box, plus half the ring's
    // own stroke, plus a hairline. The arc then sits in the gap the design left
    // around its dial — where a decorative bezel or tick ring already lives —
    // rather than over the art. Nothing new has to be measured or emitted.
    const float box = std::min(node.style.width.value_or(0.0f),
                               node.style.height.value_or(0.0f));
    if (box > 0.0f)
        skin.ring_radius_scale = 0.5f + (skin.ring_width * 0.5f + 1.0f) / box;

    // A design that drew its own decorative ring can say exactly where the
    // value belongs, as a fraction of the control box, and that wins over the
    // derivation above. Absent — which is the common case — the derivation is
    // what runs, so this channel refines the result rather than gating it.
    if (const auto declared = attr_float(node, "design_ring_radius");
        declared && *declared > 0.0f)
        skin.ring_radius_scale = *declared;

    // Where the POINTER rides — the same question the ring was just given a
    // design-derived answer to, and the same wrong answer until now.
    //
    // `paint_mod_ring_knob` draws the pointer from the box CENTRE, which is
    // right for a stock knob that owns its whole box and is a spoke straight
    // across the artwork for a knob whose body the design drew. Moving the ring
    // out and leaving the pointer where it was made that worse, not better:
    // before, the spoke ended on the cap; now it crosses the cap AND the gap.
    //
    // Both ends come from edges that exist rather than from a length that reads
    // well: it starts a hairline outside the body (the same hairline the ring
    // clears it by) and ends on the ring's OUTER edge, so the value's own layer
    // is exactly what the pointer spans. On kelvin's CUTOFF that is a tick from
    // 81 to 85 on a 160px box whose dial ends at 80.
    //
    // A design that wants a longer pointer says so by declaring a ring radius —
    // the tick follows the ring out, because it is defined against it.
    if (box > 0.0f) {
        skin.indicator_inner_scale = 0.5f + 1.0f / box;
        skin.indicator_outer_scale =
            skin.ring_radius_scale + (skin.ring_width * 0.5f) / box;
    }

    // The value layer is drawn only where the DESIGN put one. The derivations
    // above answer "where", but "whether" belongs to the author: a knob that is
    // a plain gradient dial in the capture must be a plain gradient dial in the
    // native render. Synthesizing a ring the author never drew — accent fill,
    // grey track, riding outside the authored dial — is our art on their
    // control, and it is exactly what the strict-fidelity diff lit up on every
    // knob of a captured panel. A declared ring radius authorizes the ring (and
    // the tick that reads against it); an authored pointer authorizes only the
    // pointer.
    const bool declared_ring =
        attr_float(node, "design_ring_radius").value_or(0.0f) > 0.0f;
    const bool authored_pointer =
        attr_float(node, "knob_ind_r_out").value_or(0.0f) > 0.0f;
    skin.draw_ring = declared_ring;
    skin.draw_indicator = declared_ring || authored_pointer;

    // A design that DREW its own pointer says exactly where it belongs, and
    // that wins over the derivation above — the derivation is what runs when
    // the design is silent, not a preference.
    //
    // The attributes are the ones the Figma lane already writes
    // (`hoist_captured_art_knobs`) and the browser-capture lane now writes too,
    // so both importers speak one vocabulary. They are fractions of the disc's
    // HALF-extent, while the skin's scales are fractions of the whole shorter
    // side, hence the halving — getting that wrong doubles the pointer and
    // looks like a geometry bug rather than a units one.
    if (const auto r_out = attr_float(node, "knob_ind_r_out");
        r_out && *r_out > 0.0f) {
        const float r_in = attr_float(node, "knob_ind_r_in").value_or(0.0f);
        skin.indicator_outer_scale = *r_out * 0.5f;
        skin.indicator_inner_scale = r_in * 0.5f;
        if (const auto w = attr_float(node, "knob_ind_w"); w && *w > 0.0f && box > 0.0f)
            skin.indicator_width = std::max(1.0f, *w * 0.5f * box);
        if (const auto hex = attr(node, "knob_ind_color"); hex && !hex->empty())
            if (auto parsed = parse_indicator_css_color(*hex)) {
                skin.indicator = *parsed;
                skin.indicator_authored = true;
            }
    }

    apply_designed_control_skin(control, skin);
    return true;
}

std::string captured_art_path(
    std::string path, const NativeMaterializeOptions& options) {
    std::filesystem::path resolved{std::move(path)};
    if (resolved.is_relative() && !options.asset_base_directory.empty())
        resolved = options.asset_base_directory / resolved;
    return resolved.string();
}

void apply_captured_art_knob_skin(
    Knob& knob, const IRNode& node,
    const NativeMaterializeOptions& options) {
    auto skin = attr(node, "asset_path");
    if (!skin || skin->empty()) return;
    const float pw = attr_float(node, "png_natural_w").value_or(0.0f);
    const float ph = attr_float(node, "png_natural_h").value_or(0.0f);
    if (pw <= 0.0f || ph <= 0.0f) return;
    auto strip = std::make_shared<SpriteStrip>();
    strip->load_from_file(captured_art_path(*skin, options),
                          static_cast<int>(pw), static_cast<int>(ph), 1,
                          SpriteStrip::Orientation::vertical);
    knob.set_sprite_strip(std::move(strip));
    const float dpr = attr_float(node, "captured_raster_dpr").value_or(0.0f);
    const float x_px = attr_float(node, "captured_raster_origin_x_px").value_or(0.0f);
    const float y_px = attr_float(node, "captured_raster_origin_y_px").value_or(0.0f);
    if (std::isfinite(dpr) && dpr > 0.0f && std::isfinite(x_px) &&
        std::isfinite(y_px))
        knob.set_captured_raster_origin(x_px / dpr, y_px / dpr, dpr);
    const float cw = attr_float(node, "art_core_w").value_or(0.0f);
    const float ch = attr_float(node, "art_core_h").value_or(0.0f);
    if (cw > 0.0f && ch > 0.0f)
        knob.set_sprite_core(attr_float(node, "art_core_x").value_or(0.0f),
                             attr_float(node, "art_core_y").value_or(0.0f), cw, ch);
}

void apply_durable_knob_indicator(Knob& knob, const IRNode& node) {
    // Design's own pointer geometry (Figma "Vector 7"), captured by
    // hoist_captured_art_knobs as fractions of the disc half-extent. When
    // present, Knob::paint draws THIS pointer over either the captured static
    // disc or its sprite-less procedural body. This metadata is durable and
    // must not be gated on importer-scratch asset paths surviving persistence.
    if (const auto r_out = attr_float(node, "knob_ind_r_out");
        r_out && std::isfinite(*r_out) && *r_out > 0.0f) {
        const auto finite_or = [&](std::string_view key, float fallback) {
            const auto value = attr_float(node, key);
            return value && std::isfinite(*value) ? *value : fallback;
        };
        const float r_in = finite_or("knob_ind_r_in", 0.0f);
        const float w = finite_or("knob_ind_w", 0.0f);
        Color color = Color::rgba(0.92f, 0.92f, 0.92f, 1.0f);
        bool color_authored = false;
        if (auto hex = attr(node, "design_indicator"))
            if (auto parsed = parse_indicator_css_color(*hex)) color = *parsed;
        if (auto hex = attr(node, "knob_ind_color"))
            if (auto parsed = parse_indicator_css_color(*hex)) {
                color = *parsed;
                color_authored = true;
            }
        knob.set_captured_indicator(
            r_in, *r_out, w, color,
            finite_or("knob_ind_phase_rad", 0.0f),
            color_authored);
        if (const auto outline_w = attr_float(node, "knob_ind_outline_w");
            outline_w && std::isfinite(*outline_w) && *outline_w > 0.0f) {
            if (const auto hex = attr(node, "knob_ind_outline_color"))
                if (const auto outline = parse_indicator_css_color(*hex))
                    knob.set_captured_indicator_outline(*outline, *outline_w);
        }
    }
}

void apply_durable_fader_indicator(Fader& fader, const IRNode& node) {
    // The panel-wide indicator is a fallback, not per-control authorship. Keep
    // it on ordinary procedural faders too so native materialization matches
    // the generated-JS path when no designed body or captured art survived.
    if (const auto hex = attr(node, "design_indicator"); hex && !hex->empty())
        if (const auto color = parse_indicator_css_color(*hex))
            fader.set_skin_thumb_fallback_color(*color);

    // The isolated thumb colour is durable control provenance and therefore
    // replaces the fallback regardless of whether captured art survived.
    if (const auto hex = attr(node, "fader_ind_color"); hex && !hex->empty())
        if (const auto color = parse_indicator_css_color(*hex))
            fader.set_skin_thumb_color(*color);
}

// Captured fader art: the importer-scratch path when present, otherwise the
// persisted `<key>AssetId` resolved through the manifest's contained resolver
// (a persisted DesignIR carries only the identity, never a scratch path).
struct FaderArt {
    std::string path;
    float natural_w = 0.0f;
    float natural_h = 0.0f;
};

std::optional<FaderArt> fader_art(const IRNode& node, const IRAssetManifest& manifest,
                                  const NativeMaterializeOptions& options, const std::string& key,
                                  const std::string& natural_prefix) {
    FaderArt art;
    art.natural_w = attr_float(node, natural_prefix + "_w").value_or(0.0f);
    art.natural_h = attr_float(node, natural_prefix + "_h").value_or(0.0f);
    // The manifest identity wins: a stale scratch/absolute path must not
    // shadow the contained, relocatable asset the manifest can resolve.
    if (const auto id = attr(node, key + "AssetId")) {
        if (const auto* asset = manifest.resolve(*id)) {
            if (const auto file = resolve_asset_file(*asset, options.asset_base_directory)) {
                art.path = file->string();
                if (art.natural_w <= 0.0f && asset->width)
                    art.natural_w = static_cast<float>(*asset->width);
                if (art.natural_h <= 0.0f && asset->height)
                    art.natural_h = static_cast<float>(*asset->height);
                return art;
            }
        }
    }
    if (const auto path = attr(node, key); path && !path->empty()) {
        art.path = captured_art_path(*path, options);
        return art;
    }
    return std::nullopt;
}

void apply_captured_art_fader_skin(Fader& fader, const IRNode& node,
                                   const IRAssetManifest& manifest,
                                   const NativeMaterializeOptions& options) {
    const auto body_art =
        fader_art(node, manifest, options, "fader_body_asset_path", "fader_body_natural");
    const auto indicator_art =
        fader_art(node, manifest, options, "fader_indicator_asset_path", "fader_indicator_natural");
    if (!body_art || !indicator_art)
        return;

    const float body_w = body_art->natural_w;
    const float body_h = body_art->natural_h;
    const float indicator_w = indicator_art->natural_w;
    const float indicator_h = indicator_art->natural_h;
    if (body_w <= 0.0f || body_h <= 0.0f ||
        indicator_w <= 0.0f || indicator_h <= 0.0f)
        return;

    auto body = std::make_shared<SpriteStrip>();
    body->load_from_file(body_art->path, static_cast<int>(body_w), static_cast<int>(body_h), 1,
                         SpriteStrip::Orientation::vertical);
    auto indicator = std::make_shared<SpriteStrip>();
    indicator->load_from_file(indicator_art->path, static_cast<int>(indicator_w),
                              static_cast<int>(indicator_h), 1, SpriteStrip::Orientation::vertical);
    if (!body->loaded() || !indicator->loaded()) return;
    fader.set_captured_art(
        std::move(body), std::move(indicator),
        attr_float(node, "fader_indicator_cross").value_or(0.5f),
        attr_float(node, "fader_body_origin_x").value_or(0.0f),
        attr_float(node, "fader_body_origin_y").value_or(0.0f),
        attr_float(node, "fader_control_natural_w").value_or(body_w),
        attr_float(node, "fader_control_natural_h").value_or(body_h),
        attr_bool(node, "fader_body_includes_static_track"));
    const float dpr = attr_float(node, "captured_raster_dpr").value_or(0.0f);
    const float x_px = attr_float(node, "captured_raster_origin_x_px").value_or(0.0f);
    const float y_px = attr_float(node, "captured_raster_origin_y_px").value_or(0.0f);
    if (std::isfinite(dpr) && dpr > 0.0f && std::isfinite(x_px) &&
        std::isfinite(y_px))
        fader.set_captured_raster_origin(x_px / dpr, y_px / dpr, dpr);
}

std::unique_ptr<View> make_widget(const IRNode& node,
                                  const ResolvedNativeNode& resolved,
                                  const IRAssetManifest& manifest,
                                  const NativeMaterializeOptions& options,
                                  std::string_view path,
                                  std::vector<ImportDiagnostic>& diagnostics) {
    const auto semantics = imported_widget_semantics(node, resolved);
    const auto& text = semantics.text;
    switch (resolved.kind) {
        case NativeWidgetKind::label: {
            auto label = std::make_unique<Label>(text);
            apply_label_style(*label, node.style);
            apply_text_runs(*label, node);
            label->set_font_smoothing(captured_font_smoothing(node));
            // Adopt the browser's own line breaking when the capture carried
            // it. Label validates the basis before using it, so a stale cache
            // costs a reflow rather than a wrong layout.
            if (!node.text_line_boxes.empty() && node.text_layout_basis) {
                std::vector<Label::CachedLineBox> boxes;
                boxes.reserve(node.text_line_boxes.size());
                for (const auto& b : node.text_line_boxes) {
                    boxes.push_back({b.left, b.top, b.width, b.height,
                                     b.start, b.length});
                }
                // THE CAPTURE DECIDES WHETHER THIS RUN WRAPS, not our own
                // measurement of it. If the browser put the text on one line
                // then one line is the right answer, and re-deriving that from
                // advances we compute ourselves can only lose: a label sized to
                // fit its own text has no slack, so any positive epsilon breaks
                // the last word onto a second line. Roughly fifteen labels on
                // one panel wrapped that way — "Select model", "My projects",
                // "Browse marketplace" — every one of them a run the browser
                // kept whole.
                //
                // `white-space` still applies where the capture says nothing.
                const bool explicit_nowrap =
                    node.style.white_space &&
                    lower_copy(*node.style.white_space) == "nowrap";
                const bool wrap_on_cache_miss =
                    !explicit_nowrap && node.text_line_boxes.size() == 1;
                label->set_cached_line_boxes(
                    std::move(boxes), node.text_layout_basis->width,
                    node.text_layout_basis->resolved_face,
                    wrap_on_cache_miss);
                if (const auto& m = node.text_layout_basis->line_metrics)
                    label->set_cached_line_metrics(*m);
                if (!explicit_nowrap && node.text_line_boxes.size() > 1)
                    label->set_multi_line(true);
            }
            const bool explicit_nowrap = node.style.white_space &&
                lower_copy(*node.style.white_space) == "nowrap";
            const bool captured_single_line =
                node.text_layout_basis && node.text_line_boxes.size() == 1;
            const bool captured_wrapped =
                node.text_layout_basis && node.text_line_boxes.size() > 1;
            const float font_height = node.style.font_size.value_or(14.0f);
            const float line_height =
                node.style.line_height.value_or(font_height * 1.2f);
            const bool multiline_box = node.style.width && node.style.height &&
                *node.style.height > line_height * 1.8f;
            if (!explicit_nowrap &&
                (captured_wrapped || (multiline_box && !captured_single_line)))
                label->set_multi_line(true);
            return label;
        }
        case NativeWidgetKind::text_button:
            return std::make_unique<TextButton>(text);
        case NativeWidgetKind::text_editor: {
            auto editor = std::make_unique<TextEditor>();
            if (semantics.text_placeholder) {
                editor->placeholder = *semantics.text_placeholder;
            } else if (!node.text_content.empty()) {
                editor->placeholder = node.text_content;
            } else if (const auto* t = first_text_descendant_node(node)) {
                // A promoted search CONTAINER: the inner "SEARCH" text is the
                // placeholder (replaced by a caret on tap); inherit its font size.
                editor->placeholder = t->text_content;
                if (t->style.font_size) editor->set_font_size(*t->style.font_size);
                // Inset the text past the leading magnifier icon (the kept image
                // child) so the placeholder/caret don't overlap it.
                for (const auto& c : node.children) {
                    if (lower_copy(c.type) != "image") continue;
                    const float right = c.style.left.value_or(0.0f) +
                                        c.style.width.value_or(0.0f);
                    editor->set_content_inset_left(right + 6.0f);
                    break;
                }
            }
            if (semantics.text_value)
                editor->set_text(*semantics.text_value);
            return editor;
        }
        case NativeWidgetKind::combo_box: {
            // A captured "Dropdown" frame → an interactive ComboBox. The option
            // list comes from the shared semantic model so the baked C++ lane
            // builds the identical control from the identical list.
            auto combo = std::make_unique<ComboBox>();
            combo->set_items(semantics.combo_items);
            combo->set_selected_silent(semantics.combo_selected_index);
            return combo;
        }
        case NativeWidgetKind::checkbox: {
            auto checkbox = std::make_unique<Checkbox>();
            checkbox->set_checked(semantics.checked);
            apply_ua_checkbox(*checkbox, node);
            return checkbox;
        }
        case NativeWidgetKind::range_slider:
            return make_ua_range_slider(node);
        case NativeWidgetKind::button_surface:
            return make_ua_button_surface(node);
        case NativeWidgetKind::stepper: {
            auto stepper = std::make_unique<Stepper>();
            stepper->set_range(node.audio_min, node.audio_max);
            stepper->set_step(semantics.stepper_step);
            stepper->set_value(stepper_plain_value(semantics.normalized_value,
                                                   node.audio_min, node.audio_max,
                                                   semantics.stepper_step));
            stepper->set_designed_overlay(body_is_painted_beneath(node));
            return stepper;
        }
        case NativeWidgetKind::segmented: {
            // ONE control with a shared track, not a row of adjacent toggles.
            // A row of independent switches can show two lit at once, and even
            // when it does not it reads as several controls that happen to
            // touch rather than as one choice.
            auto segmented = std::make_unique<SegmentedControl>();
            auto labels = semantics.segments;
            const auto count = static_cast<int>(labels.size());
            segmented->set_segments(std::move(labels));
            segmented->set_selected_silent(
                selector_segment_index(semantics.normalized_value, count));
            segmented->set_designed_overlay(body_is_painted_beneath(node));
            return segmented;
        }
        case NativeWidgetKind::toggle_button: {
            auto button = std::make_unique<ToggleButton>();
            if (!text.empty()) button->set_label(text);
            button->set_on(semantics.toggle_on);
            if (semantics.toggle_on_background_color) {
                if (auto parsed = parse_any_css_color(*semantics.toggle_on_background_color)) button->set_on_background_color(*parsed);
            }
            if (semantics.toggle_off_background_color) {
                if (auto parsed = parse_any_css_color(*semantics.toggle_off_background_color)) button->set_off_background_color(*parsed);
            }
            if (semantics.toggle_on_text_color) {
                if (auto parsed = parse_any_css_color(*semantics.toggle_on_text_color)) button->set_on_text_color(*parsed);
            }
            if (semantics.toggle_off_text_color) {
                if (auto parsed = parse_any_css_color(*semantics.toggle_off_text_color)) button->set_off_text_color(*parsed);
            }
            if (semantics.toggle_on_border_color) {
                if (auto parsed = parse_any_css_color(*semantics.toggle_on_border_color)) button->set_on_border_color(*parsed);
            }
            if (semantics.toggle_off_border_color) {
                if (auto parsed = parse_any_css_color(*semantics.toggle_off_border_color)) button->set_off_border_color(*parsed);
            }
            if (semantics.toggle_corner_radius)
                button->set_corner_radius(*semantics.toggle_corner_radius);
            if (semantics.toggle_font_size)
                button->set_font_size(*semantics.toggle_font_size);
            // Same contract the knob and fader take below: a switch whose body
            // is drawn by the layer beneath it owns none of its own pixels, so
            // the widget contributes only the ON state. Without this the stock
            // pill — an opaque fill, a border and a centred label — paints over
            // the switch the design drew and over the caption beside it, and it
            // does so convincingly enough to read as the intended appearance.
            //
            // The ON wash is the design's own accent rather than a theme
            // default, for the reason the value ring is: a panel that chose its
            // palette should not light up in whatever colour the surrounding
            // app happens to use.
            if (body_is_painted_beneath(node)) {
                button->set_label({});
                auto lit = canvas::Color::rgba(1.0f, 1.0f, 1.0f, 1.0f);
                if (const auto hex = attr(node, "design_accent"); hex && !hex->empty())
                    lit = parse_css_color(*hex);
                button->set_on_background_color(lit);
                button->set_designed_overlay(true);
            }
            return button;
        }
        case NativeWidgetKind::knob: {
            auto knob = std::make_unique<Knob>();
            if (!text.empty()) knob->set_label(text);
            knob->set_value(semantics.normalized_value);
            knob->set_default_value(semantics.normalized_default);
            if (semantics.widget_schema)
                knob->set_widget_schema(*semantics.widget_schema);
            if (!semantics.show_internal_label)
                knob->set_show_label(false);
            if (options.preview_mode) knob->set_render_style(WidgetRenderStyle::minimal);
            // Captured-art skin (design's disc + native notch overlay): keeps the
            // knob design-faithful AND interactive. See hoist_captured_art_knobs.
            apply_captured_art_knob_skin(*knob, node, options);
            // Pointer geometry/color outlives the optional sprite body and is
            // therefore installed exactly once on every native knob path.
            apply_durable_knob_indicator(*knob, node);
            apply_designed_body_skin(*knob, node);
            return knob;
        }
        case NativeWidgetKind::fader: {
            auto fader = std::make_unique<Fader>();
            if (!text.empty()) fader->set_label(text);
            fader->set_value(semantics.normalized_value);
            if (semantics.horizontal)
                fader->set_orientation(Fader::Orientation::horizontal);
            if (semantics.widget_schema)
                fader->set_widget_schema(*semantics.widget_schema);
            if (semantics.fader_thumb_shape) {
                if (*semantics.fader_thumb_shape == ImportedFaderThumbShape::rectangle)
                    fader->set_thumb_shape(Fader::ThumbShape::rectangle);
                else if (*semantics.fader_thumb_shape == ImportedFaderThumbShape::circle)
                    fader->set_thumb_shape(Fader::ThumbShape::circle);
            }
            if (semantics.fader_thumb_width || semantics.fader_thumb_height) {
                fader->set_thumb_size(semantics.fader_thumb_width.value_or(0.0f),
                                      semantics.fader_thumb_height.value_or(0.0f));
            }
            if (semantics.fader_thumb_corner_radius)
                fader->set_thumb_corner_radius(*semantics.fader_thumb_corner_radius);
            if (options.preview_mode) fader->set_render_style(WidgetRenderStyle::minimal);
            apply_captured_art_fader_skin(*fader, node, manifest, options);
            // Same contract the knob case takes above: a design that painted its
            // own track owns the body, and the widget contributes only the value
            // layer. Without it a designed fader drew a stock track, fill and
            // thumb over the authored track the box pipeline had already painted.
            if (fader->has_captured_indicator_art()) {
                // The designed painter owns track+fill+thumb as one indivisible
                // operation. Captured art replaces only the thumb, so carry the
                // same design-token colors into the separable stock track/fill
                // renderer instead of dropping the design palette.
                if (const auto hex = attr(node, "design_track"))
                    if (const auto color = parse_any_css_color(*hex))
                        fader->set_skin_track_color(*color);
                if (const auto hex = attr(node, "design_accent"))
                    if (const auto color = parse_any_css_color(*hex))
                        fader->set_skin_fill_color(*color);
                if (const auto hex = attr(node, "design_indicator"))
                    if (const auto color = parse_indicator_css_color(*hex))
                        fader->set_skin_thumb_fallback_color(*color);
            } else {
                apply_designed_body_skin(*fader, node);
            }
            apply_durable_fader_indicator(*fader, node);
            return fader;
        }
        case NativeWidgetKind::meter: {
            auto meter = make_data_display("pulp.level");
            auto* level = meter ? dynamic_cast<LevelDisplay*>(meter.get()) : nullptr;
            if (!level)
                return make_data_display_placeholder(node, path, "pulp.level", diagnostics);
            level->set_levels(semantics.normalized_value, semantics.peak_value);
            if (semantics.horizontal)
                level->set_level_orientation(LevelDisplay::Orientation::horizontal);
            if (options.preview_mode)
                level->set_level_render_style(WidgetRenderStyle::minimal);
            return meter;
        }
        case NativeWidgetKind::xy_pad: {
            auto pad = std::make_unique<XYPad>();
            pad->set_x(semantics.x_value);
            pad->set_y(semantics.y_value);
            if (semantics.x_label) pad->set_x_label(*semantics.x_label);
            if (semantics.y_label) pad->set_y_label(*semantics.y_label);
            return pad;
        }
        case NativeWidgetKind::waveform: {
            auto waveform = make_data_display("pulp.series");
            auto* series = waveform ? dynamic_cast<SeriesDisplay*>(waveform.get()) : nullptr;
            if (!series)
                return make_data_display_placeholder(node, path, "pulp.series", diagnostics);
            if (semantics.waveform_shape)
                series->set_series_preview(*semantics.waveform_shape);
            return waveform;
        }
        case NativeWidgetKind::spectrum: {
            auto spectrum = make_data_display("pulp.bins");
            if (!spectrum || dynamic_cast<BinDisplay*>(spectrum.get()) == nullptr)
                return make_data_display_placeholder(node, path, "pulp.bins", diagnostics);
            return spectrum;
        }
        case NativeWidgetKind::image_view: {
            const auto asset_id = first_asset_id(node);
            if (!asset_id)
                return make_asset_placeholder(node, path, "", diagnostics);
            const IRAssetRef* asset = manifest.resolve(*asset_id);
            if (asset == nullptr)
                return make_asset_placeholder(node, path, *asset_id, diagnostics);
            auto uri = resolved_asset_uri(*asset, options.asset_base_directory);
            if (uri.empty())
                return make_asset_placeholder(node, path, *asset_id, diagnostics);
            append_undecodable_image_diagnostic(node, path, *asset, uri, diagnostics);
            auto image = std::make_unique<ImageView>();
            image->set_image_source(uri);
            // Browser captures use a top-left pixel origin. Native canvas
            // image views on macOS paint decoded bitmaps with the platform
            // bottom-left origin, so captured reference planes need an
            // explicit local y reflection. Keep this scoped to the importer
            // reference asset instead of changing ordinary authored images.
            if (const auto reference = attr(node, "asset_ref");
                reference && reference->starts_with("reference:browser")) {
                const auto height = node.style.height.value_or(0.0f);
                if (height > 0.0f) {
                    image->set_transform_origin(0.0f, 0.0f);
                    image->set_transform_matrix(1.0f, 0.0f, 0.0f, -1.0f, 0.0f, height);
                }
            }
            // Forward the importer-sampled per-shape gradient. Storing it is
            // inert until a fill value is driven (set_fill_value), so it never
            // alters a plainly-rendered image — the shape-fill stays opt-in.
            // When post-import wiring DOES drive the fill, each shape reveals
            // ITS own colors instead of one generic fill color.
            if (auto grad = attr(node, "shape_fill_gradient")) {
                std::vector<Color> stops;
                std::stringstream gs(*grad);
                std::string tok;
                while (std::getline(gs, tok, ','))
                    if (auto c = parse_any_css_color(tok)) stops.push_back(*c);
                if (stops.size() >= 2) image->set_fill_gradient(std::move(stops));
            }
            return image;
        }
        case NativeWidgetKind::canvas:
            return std::make_unique<CanvasWidget>();
        case NativeWidgetKind::svg_path: {
            auto svg = std::make_unique<SvgPathWidget>();
            for (const char* key : {"path_data", "d"}) {
                if (auto path_data = attr(node, key)) {
                    svg->set_path(*path_data);
                    break;
                }
            }
            for (const char* key : {"svg_viewbox", "viewBox"}) {
                if (auto viewbox = attr(node, key)) {
                    std::istringstream input(*viewbox);
                    float min_x = 0.0f, min_y = 0.0f, width = 0.0f, height = 0.0f;
                    if (input >> min_x >> min_y >> width >> height)
                        svg->set_viewbox(width, height);
                    break;
                }
            }
            if (svg->viewbox_width() <= 0.0f && node.style.width && node.style.height) {
                svg->set_viewbox(*node.style.width, *node.style.height);
            }
            if (auto aspect = attr(node, "svg_preserve_aspect_ratio");
                aspect && *aspect == "none") {
                svg->set_stretch_to_bounds(true);
            }
            apply_svg_paint(*svg, node);
            return svg;
        }
        case NativeWidgetKind::svg_rect: {
            auto rect = std::make_unique<SvgRectWidget>();
            rect->set_rect(attr_float(node, "x").value_or(0.0f),
                           attr_float(node, "y").value_or(0.0f),
                           attr_float(node, "width").value_or(node.style.width.value_or(0.0f)),
                           attr_float(node, "height").value_or(node.style.height.value_or(0.0f)));
            apply_svg_paint(*rect, node);
            return rect;
        }
        case NativeWidgetKind::svg_line: {
            auto line = std::make_unique<SvgLineWidget>();
            line->set_line(attr_float(node, "x1").value_or(0.0f),
                           attr_float(node, "y1").value_or(0.0f),
                           attr_float(node, "x2").value_or(0.0f),
                           attr_float(node, "y2").value_or(0.0f));
            apply_svg_paint(*line, node);
            return line;
        }
        case NativeWidgetKind::view:
            return std::make_unique<View>();
    }
    return std::make_unique<View>();
}

std::unique_ptr<View> materialize_node(const IRNode& node,
                                       const ResolvedNativeNode& resolved,
                                       const IRAssetManifest& manifest,
                                       const NativeMaterializeOptions& options,
                                       std::string_view path,
                                       std::optional<LayoutDirection> parent_direction,
                                       std::vector<ImportDiagnostic>& diagnostics) {
    // Faithful-vector lane: render this node's own SVG export via DesignFrameView
    // and overlay native interaction from the typed element list. Falls through
    // to normal materialization (with a diagnostic) if the SVG asset can't be
    // resolved, so a bad asset degrades rather than blanks.
    if (node.render_mode == NodeRenderMode::faithful_svg) {
        if (auto frame = make_faithful_svg_frame(
                node, manifest, path, options.asset_base_directory, diagnostics))
            return frame;
    }
    // An unconfigured "Dropdown" template renders nothing (a zero-size, inert
    // view) — it's a design-system placeholder the design never shows.
    if (is_unconfigured_dropdown_template(node)) {
        auto hidden = std::make_unique<View>();
        hidden->set_hit_testable(false);
        return hidden;
    }
    auto view = make_widget(node, resolved, manifest, options, path, diagnostics);
    apply_identity(*view, node, resolved);
    apply_layout(*view, node, parent_direction);
    apply_visual_style(*view, node.style,
                       /*skip_border=*/resolved.kind == NativeWidgetKind::image_view,
                       /*skip_box_shadow=*/body_is_painted_beneath(node));
    const float box_paint_dpr =
        attr_float(node, "browser_box_paint_dpr").value_or(0.0f);
    const float box_paint_left =
        attr_float(node, "browser_box_paint_left_px").value_or(0.0f);
    const float box_paint_top =
        attr_float(node, "browser_box_paint_top_px").value_or(0.0f);
    const float box_paint_right =
        attr_float(node, "browser_box_paint_right_px").value_or(0.0f);
    const float box_paint_bottom =
        attr_float(node, "browser_box_paint_bottom_px").value_or(0.0f);
    if (std::isfinite(box_paint_dpr) && box_paint_dpr > 0.0f &&
        std::isfinite(box_paint_left) && std::isfinite(box_paint_top) &&
        std::isfinite(box_paint_right) && std::isfinite(box_paint_bottom) &&
        box_paint_right > box_paint_left && box_paint_bottom > box_paint_top)
        view->set_captured_box_paint_rect(
            box_paint_left / box_paint_dpr, box_paint_top / box_paint_dpr,
            box_paint_right / box_paint_dpr, box_paint_bottom / box_paint_dpr,
            box_paint_dpr);
    if (resolved.kind == NativeWidgetKind::image_view)
        apply_imported_image_sizing(*view, node);

    // A ComboBox paints its own box + selected text + chevron, so the captured
    // "Dropdown" frame's text/chevron children must NOT be materialized on top
    // (they would double-render). Treat it as a leaf.
    if (resolved.kind == NativeWidgetKind::combo_box)
        return view;

    // A promoted search CONTAINER → a TextEditor that paints its own box +
    // placeholder. Keep only IMAGE children (the magnifier icon, an overlay);
    // drop the placeholder text + background-pill chrome the editor replaces.
    const bool editor_keeps_images_only =
        resolved.kind == NativeWidgetKind::text_editor && !node.children.empty();

    const auto count = std::min(node.children.size(), resolved.children.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (editor_keeps_images_only &&
            resolved.children[i].kind != NativeWidgetKind::image_view)
            continue;
        std::ostringstream child_path;
        child_path << path << "/children[" << i << "]";
        auto child = materialize_node(node.children[i],
                                      resolved.children[i],
                                      manifest,
                                      options,
                                      child_path.str(),
                                      node.layout.direction,
                                      diagnostics);
        if (native_kind_owns_imported_child_hits(resolved.kind)) {
            switch (promoted_widget_child_hit_policy(node.children[i], resolved.children[i])) {
                case PromotedChildHitPolicy::disabled:
                    child->set_hit_testable(false);
                    break;
                case PromotedChildHitPolicy::pass_through_self:
                    child->set_pointer_events(View::PointerEvents::box_none);
                    // A parent that never descends makes box_none meaningless:
                    // hit_test() stops at the parent, so the interactive
                    // descendant this policy exists to reach is unreachable.
                    // TextButton defaults to box_only, so re-open it here —
                    // the button asked for this child to be reachable.
                    view->set_pointer_events(View::PointerEvents::auto_);
                    break;
                case PromotedChildHitPolicy::unchanged:
                    // Same reasoning: `unchanged` means "this child is itself
                    // interactive, leave it alone", which only holds if the
                    // parent lets hit_test() reach it.
                    view->set_pointer_events(View::PointerEvents::auto_);
                    break;
            }
        }
        view->add_child(std::move(child));
    }
    return view;
}

std::unique_ptr<View> materialize_error_view(const char* message,
                                             std::vector<ImportDiagnostic>* diagnostics) {
    if (diagnostics != nullptr) {
        ImportDiagnostic diagnostic;
        diagnostic.severity = ImportDiagnosticSeverity::error;
        diagnostic.kind = ImportDiagnosticKind::fallback_used;
        diagnostic.code = "native-materialize-failed";
        diagnostic.path = "$";
        diagnostic.message = message;
        diagnostics->push_back(std::move(diagnostic));
    }
    auto view = std::make_unique<View>();
    view->set_id("native-materialize-error");
    return view;
}

} // namespace

canvas::AttributedString attributed_text_for_node(const IRNode& node) {
    return build_attributed_text(node);
}

float normalized_audio_default(const IRNode& node) {
    return normalized_audio_default_impl(node);
}

float normalized_audio_value(const IRNode& node) {
    return normalized_audio_value_impl(node);
}

// Exported (design_import_native_common.hpp). Defined in the named namespace so
// both the runtime materializer and the C++ codegen size an imported image and
// resolve hit ownership from one definition. Call the attr/lower helpers from
// the anonymous namespace above (visible throughout this translation unit).
std::optional<ImportedImageSizing> imported_image_sizing_override(const IRNode& node) {
    const float box_w = node.style.width.value_or(0.0f);
    const float box_h = node.style.height.value_or(0.0f);
    if (box_w <= 0.0f || box_h <= 0.0f) return std::nullopt;

    const float png_w = attr_float(node, "png_natural_w").value_or(0.0f);
    const float png_h = attr_float(node, "png_natural_h").value_or(0.0f);
    const float core_w = attr_float(node, "art_core_w").value_or(0.0f);
    const float core_h = attr_float(node, "art_core_h").value_or(0.0f);
    const float core_x = attr_float(node, "art_core_x").value_or(0.0f);
    const float core_y = attr_float(node, "art_core_y").value_or(0.0f);

    const bool have_core =
        png_w > 0.0f && png_h > 0.0f &&
        core_w > 0.0f && core_h > 0.0f;
    const bool is_bleed_sprite =
        node.style.render_bounds.has_value() ||
        (node.attributes.count("asset_bleed") && node.attributes.at("asset_bleed") == "1");

    ImportedImageSizing out;
    const bool absolute =
        node.style.position && lower_copy(*node.style.position) == "absolute";

    if (have_core) {
        const float scale = std::min(box_w / core_w, box_h / core_h);
        out.width = png_w * scale;
        out.height = png_h * scale;

        const float core_box_w = core_w * scale;
        const float core_box_h = core_h * scale;
        const float pad_x = (box_w - core_box_w) * 0.5f;
        const float pad_y = (box_h - core_box_h) * 0.5f;
        if (absolute && node.style.left)
            out.left = *node.style.left - core_x * scale + pad_x;
        if (absolute && node.style.top)
            out.top = *node.style.top - core_y * scale + pad_y;
        return out;
    }

    if (is_bleed_sprite && png_w > 0.0f && png_h > 0.0f) {
        const float png_aspect = png_w / png_h;
        if (box_w / box_h > png_aspect) {
            out.height = box_h;
            out.width = box_h * png_aspect;
        } else {
            out.width = box_w;
            out.height = box_w / png_aspect;
        }

        if (absolute && node.style.left)
            out.left = *node.style.left + (box_w - out.width) * 0.5f;
        if (absolute && node.style.top)
            out.top = *node.style.top + (box_h - out.height) * 0.5f;
        return out;
    }

    return std::nullopt;
}

bool is_interactive_native_kind(NativeWidgetKind kind) {
    switch (kind) {
        case NativeWidgetKind::stepper:
        case NativeWidgetKind::segmented:
        case NativeWidgetKind::text_button:
        case NativeWidgetKind::text_editor:
        case NativeWidgetKind::checkbox:
        case NativeWidgetKind::range_slider:
        case NativeWidgetKind::button_surface:
        case NativeWidgetKind::toggle_button:
        case NativeWidgetKind::combo_box:
        case NativeWidgetKind::knob:
        case NativeWidgetKind::fader:
        case NativeWidgetKind::xy_pad:
            return true;
        case NativeWidgetKind::view:
        case NativeWidgetKind::label:
        case NativeWidgetKind::meter:
        case NativeWidgetKind::waveform:
        case NativeWidgetKind::spectrum:
        case NativeWidgetKind::image_view:
        case NativeWidgetKind::canvas:
        case NativeWidgetKind::svg_path:
        case NativeWidgetKind::svg_rect:
        case NativeWidgetKind::svg_line:
            return false;
    }
    return false;
}

bool native_kind_owns_imported_child_hits(NativeWidgetKind kind) {
    switch (kind) {
        case NativeWidgetKind::stepper:
        case NativeWidgetKind::segmented:
        case NativeWidgetKind::text_button:
        case NativeWidgetKind::text_editor:
        case NativeWidgetKind::checkbox:
        case NativeWidgetKind::range_slider:
        case NativeWidgetKind::button_surface:
        case NativeWidgetKind::toggle_button:
        case NativeWidgetKind::combo_box:
        case NativeWidgetKind::knob:
        case NativeWidgetKind::fader:
        case NativeWidgetKind::meter:
        case NativeWidgetKind::xy_pad:
        case NativeWidgetKind::waveform:
        case NativeWidgetKind::spectrum:
            return true;
        case NativeWidgetKind::view:
        case NativeWidgetKind::label:
        case NativeWidgetKind::image_view:
        case NativeWidgetKind::canvas:
        case NativeWidgetKind::svg_path:
        case NativeWidgetKind::svg_rect:
        case NativeWidgetKind::svg_line:
            return false;
    }
    return false;
}

bool subtree_contains_interactive_hit_target(const IRNode& node,
                                             const ResolvedNativeNode& resolved) {
    if (auto hit_testable = attr(node, "pulpHitTestable"))
        return attr_bool(node, "pulpHitTestable");
    if (is_interactive_native_kind(resolved.kind))
        return true;

    const auto count = std::min(node.children.size(), resolved.children.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (subtree_contains_interactive_hit_target(node.children[i], resolved.children[i]))
            return true;
    }
    return false;
}

PromotedChildHitPolicy promoted_widget_child_hit_policy(const IRNode& child,
                                                        const ResolvedNativeNode& resolved_child) {
    if (auto hit_testable = attr(child, "pulpHitTestable"))
        return attr_bool(child, "pulpHitTestable")
            ? PromotedChildHitPolicy::unchanged
            : PromotedChildHitPolicy::disabled;
    if (is_interactive_native_kind(resolved_child.kind))
        return PromotedChildHitPolicy::unchanged;
    if (subtree_contains_interactive_hit_target(child, resolved_child))
        return PromotedChildHitPolicy::pass_through_self;
    return PromotedChildHitPolicy::disabled;
}

// Exported (design_import_native_common.hpp). Defined in the named namespace so
// both the runtime materializer and the C++ codegen lower a faithful_svg node
// from identical resolved bytes. Calls svg_percent_decode from the anonymous
// namespace above (visible throughout this translation unit).
std::string resolve_svg_document(const IRAssetRef& asset,
                                 const std::filesystem::path& asset_base_directory) {
    const std::string& uri = asset.original_uri;
    if (uri.rfind("data:", 0) == 0) {
        const auto comma = uri.find(',');
        if (comma == std::string::npos) return {};
        const std::string meta = uri.substr(5, comma - 5);
        const std::string payload = uri.substr(comma + 1);
        if (meta.find(";base64") != std::string::npos) {
            if (auto decoded = runtime::base64_decode(payload))
                return std::string(decoded->begin(), decoded->end());
            return {};
        }
        return svg_percent_decode(payload);
    }
    return read_asset_text(asset, asset_base_directory);
}

const char* native_widget_kind_name(NativeWidgetKind kind) {
    switch (kind) {
        case NativeWidgetKind::view: return "view";
        case NativeWidgetKind::label: return "label";
        case NativeWidgetKind::text_button: return "text_button";
        case NativeWidgetKind::text_editor: return "text_editor";
        case NativeWidgetKind::checkbox: return "checkbox";
        case NativeWidgetKind::range_slider:
            return "range_slider";
        case NativeWidgetKind::button_surface:
            return "button_surface";
        case NativeWidgetKind::toggle_button: return "toggle_button";
        case NativeWidgetKind::segmented: return "segmented";
        case NativeWidgetKind::stepper: return "stepper";
        case NativeWidgetKind::combo_box: return "combo_box";
        case NativeWidgetKind::knob: return "knob";
        case NativeWidgetKind::fader: return "fader";
        case NativeWidgetKind::meter: return "meter";
        case NativeWidgetKind::xy_pad: return "xy_pad";
        case NativeWidgetKind::waveform: return "waveform";
        case NativeWidgetKind::spectrum: return "spectrum";
        case NativeWidgetKind::image_view: return "image_view";
        case NativeWidgetKind::canvas: return "canvas";
        case NativeWidgetKind::svg_path: return "svg_path";
        case NativeWidgetKind::svg_rect: return "svg_rect";
        case NativeWidgetKind::svg_line: return "svg_line";
    }
    return "view";
}

double imported_stepper_step(const IRNode& node) noexcept {
    const auto found = node.attributes.find("pulpStep");
    if (found == node.attributes.end() || found->second.empty()) return 1.0;
    try {
        std::size_t consumed = 0;
        const double value = std::stod(found->second, &consumed);
        if (consumed == found->second.size() && std::isfinite(value) &&
            value > 0.0)
            return value;
    } catch (const std::exception&) {
    }
    return 1.0;
}

ImportedWidgetSemantics imported_widget_semantics(const IRNode& node,
                                                  const ResolvedNativeNode& resolved) {
    ImportedWidgetSemantics out;
    out.text = resolved.text.value_or(node.text_content);

    // Single typed parse of the pulp* binding contract; all pulp* reads below
    // go through this model. Non-pulp* attributes (checked/value/orientation/
    // x/y/jsxTag/...) stay on the raw attr() helpers.
    const auto md = NativeBindingMetadata::parse(node);

    auto non_empty = [](const std::optional<std::string>& value)
        -> std::optional<std::string> {
        if (value && !value->empty()) return value;
        return std::nullopt;
    };

    out.text_placeholder = non_empty(md.placeholder);
    if (auto value = non_empty(md.initial_value))
        out.text_value = value;
    else if (auto value = attr(node, "value"); value && !value->empty())
        out.text_value = value;
    else if (!out.text.empty()) {
        // Only treat display text as the editor's value for a <textarea>, whose
        // element body IS the value. For other controls the node's text_content
        // is typically an adjacent label/heading, not editable contents —
        // injecting it would prefill the editor with a label.
        const auto& family = md.source_family;
        const auto tag = attr(node, "jsxTag");
        const bool is_textarea =
            (family && lower_copy(*family) == "textarea") ||
            (tag && lower_copy(*tag) == "textarea");
        if (is_textarea)
            out.text_value = out.text;
    }

    out.normalized_value = normalized_audio_value_impl(node);
    out.normalized_default = normalized_audio_default(node);
    out.peak_value = attr_float(node, "peak").value_or(out.normalized_value);

    // `pulpChoices` is a pipe-separated list, because a segment label may
    // legitimately contain a comma ("1, 2 & 4") and a comma-separated list
    // would silently split it into two segments.
    if (const auto choices = attr(node, "pulpChoices"); choices && !choices->empty()) {
        std::string current;
        for (const char c : *choices) {
            if (c == '|') { out.segments.push_back(current); current.clear(); }
            else current.push_back(c);
        }
        out.segments.push_back(current);
    }
    // A selector is still one real segment when capture metadata has no
    // explicit choice table. Keep this in the shared semantic model so runtime
    // materialization and baked C++ agree on both the visible label and the
    // binding descriptor's count.
    if (resolved.kind == NativeWidgetKind::segmented && out.segments.empty())
        out.segments.push_back(out.text.empty() ? std::string("1") : out.text);
    // A browser-authored dropdown carries the full declared choice table;
    // static design-system dropdowns carry only their shown text. Resolve both
    // here so runtime materialization and baked C++ build the same ComboBox.
    if (resolved.kind == NativeWidgetKind::combo_box) {
        if (!out.segments.empty()) {
            out.combo_items = out.segments;
            out.combo_selected_index = selector_segment_index(
                out.normalized_value,
                static_cast<int>(out.combo_items.size()));
        } else {
            std::string selected = first_text_descendant(node).value_or(out.text);
            if (!selected.empty()) out.combo_items.push_back(std::move(selected));
        }
    }
    out.stepper_step = imported_stepper_step(node);
    out.checked = attr_bool(node, "checked");
    out.toggle_on = out.checked || attr_bool(node, "value");
    out.toggle_on_background_color = non_empty(md.on_background_color);
    out.toggle_off_background_color = non_empty(md.off_background_color);
    out.toggle_on_text_color = non_empty(md.on_text_color);
    out.toggle_off_text_color = non_empty(md.off_text_color);
    out.toggle_on_border_color = non_empty(md.on_border_color);
    out.toggle_off_border_color = non_empty(md.off_border_color);
    out.toggle_corner_radius = md.corner_radius_value();
    out.toggle_font_size = md.font_size_value();

    if (resolved.kind == NativeWidgetKind::fader) {
        if (auto orientation = attr(node, "orientation");
            orientation && lower_copy(*orientation) == "horizontal") {
            out.horizontal = true;
        } else if (auto type = attr(node, "type"); type && lower_copy(*type) == "range") {
            out.horizontal = true;
        } else if (node.style.width && node.style.height && *node.style.width >= *node.style.height) {
            out.horizontal = true;
        }
    } else if (resolved.kind == NativeWidgetKind::meter) {
        if (auto orientation = attr(node, "orientation");
            orientation && lower_copy(*orientation) == "horizontal") {
            out.horizontal = true;
        }
    }

    out.widget_schema = non_empty(md.widget_schema);
    out.show_internal_label = md.show_internal_label_value();

    if (md.thumb_shape) {
        const auto lower = lower_copy(*md.thumb_shape);
        if (lower == "rectangle" || lower == "rect" || lower == "rounded_rect")
            out.fader_thumb_shape = ImportedFaderThumbShape::rectangle;
        else if (lower == "circle" || lower == "round" || lower == "dot")
            out.fader_thumb_shape = ImportedFaderThumbShape::circle;
    }
    out.fader_thumb_width = md.thumb_width_value();
    out.fader_thumb_height = md.thumb_height_value();
    out.fader_thumb_corner_radius = md.thumb_corner_radius_value();

    out.x_value = attr_float(node, "x").value_or(0.5f);
    out.y_value = attr_float(node, "y").value_or(0.5f);
    out.x_label = non_empty(attr(node, "xLabel"));
    out.y_label = non_empty(attr(node, "yLabel"));
    out.waveform_shape = non_empty(md.waveform_shape);

    return out;
}

ResolvedNativeNode resolve_design_ir_native(const DesignIR& ir,
                                            const IRAssetManifest& manifest) {
    const auto& effective_manifest = manifest.assets.empty() ? ir.asset_manifest : manifest;
    auto resolved = resolve_node(ir.root, "$", index_assets(effective_manifest));
    append_document_version_diagnostic(ir, resolved.diagnostics);
    append_duplicate_anchor_diagnostics(ir.root, resolved.diagnostics);
    resolved.diagnostics.insert(resolved.diagnostics.end(),
                                ir.diagnostics.begin(),
                                ir.diagnostics.end());
    return resolved;
}

ResolvedNativeNode resolve_design_ir_native_json(std::string_view frozen_design_ir_json,
                                                 const IRAssetManifest& manifest) {
    auto ir = parse_design_ir_json(std::string(frozen_design_ir_json));
    return resolve_design_ir_native(ir, manifest);
}

NativeImportBindingContext::~NativeImportBindingContext() {
    reset_import_binding_claims();
}

bool NativeImportBindingContext::claim_import_binding(View& view, std::string_view route_id) {
    std::lock_guard<std::mutex> lock(binding_claims_mutex());
    auto& claims = binding_claims_by_context()[this];
    claims.erase(std::remove_if(claims.begin(),
                                claims.end(),
                                [](const BindingClaim& claim) {
                                    return claim.view_lifetime.expired();
                                }),
                 claims.end());
    for (const auto& claim : claims) {
        if (claim.view == &view &&
            claim.view_instance_id == view.import_binding_instance_id() &&
            claim.route_id == route_id) {
            return false;
        }
    }
    claims.push_back(BindingClaim{
        .view = &view,
        .view_instance_id = view.import_binding_instance_id(),
        .view_lifetime = view.import_binding_lifetime_token(),
        .route_id = std::string(route_id)});
    return true;
}

void NativeImportBindingContext::reset_import_binding_claims() {
    std::lock_guard<std::mutex> lock(binding_claims_mutex());
    binding_claims_by_context().erase(this);
}

DesignIR prepare_native_design_ir(const DesignIR& ir) {
    DesignIR prepared = ir;
    // Capture authority is resolved before widget recognition or geometry
    // normalization. Otherwise a semantic hint such as "knob" can win first
    // and replace the authored capture with a silver native widget.
    lower_faithful_captures_in_place(prepared.root);
    normalize_border_shorthand(prepared.root);
    reconnect_slider_fill(prepared.root);
    synthesize_primitive_paths(prepared.root);
    return prepared;
}

std::unique_ptr<View> build_native_view_tree(const DesignIR& ir,
                                             const IRAssetManifest& manifest,
                                             const NativeMaterializeOptions& options) {
    try {
        const auto& effective_manifest = manifest.assets.empty() ? ir.asset_manifest : manifest;
        const DesignIR prepared = prepare_native_ir_with_fonts(ir, effective_manifest, options);
        auto resolved = resolve_design_ir_native(prepared, effective_manifest);

        std::vector<ImportDiagnostic> materialize_diagnostics;
        append_resolved_diagnostics(resolved, materialize_diagnostics);
        auto root = materialize_node(prepared.root,
                                     resolved,
                                     effective_manifest,
                                     options,
                                     "$",
                                     std::nullopt,
                                     materialize_diagnostics);
        if (options.apply_token_theme) {
            // A widget key the design states no source for is left unset, so
            // the widget paints its own built-in colour instead of the
            // design's. That is a gap in what was captured, not a rendering
            // bug, and it is invisible in the pixels — the render just quietly
            // carries a colour from nowhere. Name it.
            std::vector<std::string> unresolved;
            root->set_theme(ir_tokens_to_theme(ir.tokens, &unresolved));
            if (auto gap = unmapped_widget_token_diagnostic(unresolved))
                materialize_diagnostics.push_back(std::move(*gap));
        }
        // Imported geometry is already solved at fractional coordinates;
        // Yoga's whole-pixel grid rounding would move concentric siblings
        // relative to each other (see View::set_subpixel_layout). The flag
        // is discovered pass-wide, so setting it on the imported root also
        // covers a host that embeds this tree under its own layout root.
        root->set_subpixel_layout(true);
        // Captured text snaps its baselines to this frame's grid.
        root->set_captured_frame_root(true);
        if (options.diagnostics_out != nullptr) {
            options.diagnostics_out->insert(options.diagnostics_out->end(),
                                            materialize_diagnostics.begin(),
                                            materialize_diagnostics.end());
        }
        return root;
    } catch (const std::exception& e) {
        return materialize_error_view(e.what(), options.diagnostics_out);
    } catch (...) {
        return materialize_error_view("unknown native materialization failure",
                                      options.diagnostics_out);
    }
}

void bind_native_view_tree(View& root,
                           const DesignIR& ir,
                           NativeImportBindingContext& ctx,
                           const NativeImportBindingOptions& options) {
    bind_imported_node_by_anchor(root, ir.root, ctx, "$", options.diagnostics_out);
}

} // namespace pulp::view
