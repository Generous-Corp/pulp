// SPDX-License-Identifier: MIT
#include "browser_capture_tree.hpp"

#include "browser_capture_controls.hpp"
#include "svg_shape_lowering.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pulp::import_design {
namespace {

using detail::control_value_text;
using detail::px_value;
using pulp::view::IRNode;

constexpr int kElementNode = 1;
constexpr int kTextNode = 3;

/// Bound to the reference a non-`<svg>` node reads, so the classification
/// below can name one `SvgSubtree` unconditionally.
const SvgSubtree kNoSvgSubtree{};

/// A number as compact text for an IR attribute a downstream parser reads back
/// as a float.
std::string format_number(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.6g", value);
    return buffer;
}

/// Stands in for "this edge does not clip". Far outside any page coordinate a
/// capture can hold, and finite so an unclipped edge still survives the
/// arithmetic that intersects, offsets and rounds a clip.
constexpr double kUnbounded = 1e7;

/// Elements that own their whole subtree's pixels: whatever is under them is
/// covered by what they draw, so lowering a descendant separately would paint
/// the same content twice, once wrongly.
///
/// `<svg>` is here because it is one drawing whose children share a coordinate
/// space — it is lowered from its own shape tree, not captured. The rest draw
/// from outside CSS entirely: `<canvas>` is imperative JS, and
/// `<video>`/`<iframe>`/`<embed>`/`<object>` host a separate document or
/// decoder.
bool owns_its_subtree(std::string_view tag) {
    static const std::unordered_set<std::string_view> kTags{
        "canvas", "svg", "video", "iframe", "embed", "object", "math",
    };
    return kTags.count(tag) != 0;
}

/// Of those, the ones with no style-describable content at all — the elements
/// for which capturing the element's own pixels is the correct permanent
/// answer rather than a stopgap.
bool is_capture_only_element(std::string_view tag) {
    return tag != "svg" && owns_its_subtree(tag);
}

bool is_blank(const std::string& text) {
    return std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    });
}

constexpr std::string_view kCssWhitespace = " \t\r\n\f\v";

/// Visit `start`, then each of its ancestors, nearest first, until `visit`
/// returns false or the root is reached.
///
/// Bounded by the node count as well as by `parent_of` returning -1. The DOM
/// snapshot is an untrusted sidecar of the capture bundle, and a `parentIndex`
/// entry that points at itself — or into a longer cycle — would otherwise spin
/// forever while the caller's accumulator grew without bound.
template <typename Visit>
void walk_ancestry(const CapturedStyleIndex& index, int start, Visit&& visit) {
    const int limit = index.node_count();
    int current = start;
    for (int steps = 0; current >= 0 && steps < limit; ++steps) {
        if (!visit(current)) return;
        current = index.parent_of(current);
    }
}

/// The first class in a `class` attribute.
///
/// Split on ANY whitespace, not only a space: every HTML formatter wraps a long
/// class list across lines, so a tab or a newline routinely sits between the
/// tokens — and one left inside would put a line break inside the node's
/// signature and inside every anchor derived from it. Leading whitespace is
/// skipped for the same reason: a template that renders an empty slot
/// (`class=" panel"`) still names the node `div.panel`, not `div.`.
std::string_view first_class(std::string_view classes) {
    const auto begin = classes.find_first_not_of(kCssWhitespace);
    if (begin == std::string_view::npos) return {};
    const auto end = classes.find_first_of(kCssWhitespace, begin);
    return classes.substr(begin, end == std::string_view::npos
                                     ? std::string_view::npos
                                     : end - begin);
}

/// One anchor path segment with the path's own delimiters escaped.
///
/// `id` and `class` text is author-controlled and routinely contains the
/// characters the path is built out of — Tailwind's `w-1/2` is the everyday
/// case — so an unescaped segment yields an anchor that cannot be split back
/// into segments and that two different nodes can spell the same way. A quote
/// or a newline additionally breaks `find_anchored_tag`, which locates
/// `data-pulp-anchor="<anchor>"` by literal scan.
std::string escape_segment(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '/': out += "\\/"; break;
            case '[': out += "\\["; break;
            case ']': out += "\\]"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

/// A fill that needs a decoded raster rather than a paintable gradient.
///
/// `apply_computed_styles` has already split gradients out, so ANY surviving
/// `background_image` needs an asset — testing for `url(` specifically would
/// classify `image-set(...)` and `-webkit-image-set(...)` as `native` and then
/// draw nothing, which is the one answer the census must never give.
/// Whether any side carries a border width, which draws even when the
/// uniform slot is unset because the sides disagree.
bool has_side_border(const pulp::view::IRStyle& style) {
    const auto positive = [](const std::optional<float>& v) { return v && *v > 0.0f; };
    return positive(style.border_width) || positive(style.border_top_width) ||
           positive(style.border_right_width) || positive(style.border_bottom_width) ||
           positive(style.border_left_width);
}

/// Whether Chrome would route pointer input to the node: a control by tag, an
/// author handler or focus stop, an ARIA widget role, a pointer cursor, or a
/// binding the capture lowers into a control.
bool takes_input(const CapturedStyleIndex& index, int node_index, const pulp::view::IRNode& node) {
    static const std::set<std::string, std::less<>> kControlTags = {
        "a",     "audio",  "button", "details", "embed",   "iframe",   "input",
        "label", "object", "option", "select",  "summary", "textarea", "video"};
    if (kControlTags.count(index.tag_name(node_index)) != 0)
        return true;
    for (const char* attribute : {"onclick", "onpointerdown", "onmousedown", "tabindex",
                                  "data-pulp-param", "data-pulp-meter"})
        if (index.has_attribute(node_index, attribute))
            return true;
    const auto editable = index.attribute(node_index, "contenteditable");
    if (index.has_attribute(node_index, "contenteditable") && editable != "false")
        return true;
    if (index.attribute(node_index, "draggable") == "true")
        return true;
    const auto role = index.attribute(node_index, "role");
    if (!role.empty() && role != "presentation" && role != "none" && role != "img" &&
        role != "group" && role != "region" && role != "heading" && role != "separator")
        return true;
    if (node.style.cursor && !node.style.cursor->empty() && *node.style.cursor != "auto" &&
        *node.style.cursor != "default" && *node.style.cursor != "none")
        return true;
    return node.audio_widget != pulp::view::AudioWidgetType::none ||
           node.attributes.count("binding") != 0;
}

bool references_asset(const pulp::view::IRStyle& style) {
    return style.background_image.has_value() &&
           !style.background_image->empty();
}

std::string_view trim_css(std::string_view value) {
    const auto first = value.find_first_not_of(kCssWhitespace);
    if (first == std::string_view::npos) return {};
    const auto last = value.find_last_not_of(kCssWhitespace);
    return value.substr(first, last - first + 1);
}

/// Split a CSS comma-list without confusing a gradient's own comma-separated
/// stop list for a new background layer.
std::vector<std::string_view> css_layers(std::string_view value) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    int depth = 0;
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '(') ++depth;
        else if (value[i] == ')' && depth > 0) --depth;
        else if (value[i] == ',' && depth == 0) {
            out.push_back(trim_css(value.substr(start, i - start)));
            start = i + 1;
        }
    }
    out.push_back(trim_css(value.substr(start)));
    return out;
}

bool gradient_layer(std::string_view value) {
    value = trim_css(value);
    static constexpr std::string_view kFunctions[] = {
        "linear-gradient(", "radial-gradient(", "conic-gradient(",
        "repeating-linear-gradient(", "repeating-radial-gradient(",
        "repeating-conic-gradient(",
    };
    return std::any_of(std::begin(kFunctions), std::end(kFunctions),
                       [value](std::string_view function) {
                           return value.substr(0, function.size()) == function;
                       });
}

bool repeat_layer_needs_distribution(std::string_view value) {
    value = trim_css(value);
    std::size_t start = 0;
    while (start < value.size()) {
        const auto end = value.find_first_of(kCssWhitespace, start);
        const auto token = value.substr(start, end == std::string_view::npos
                                                    ? std::string_view::npos
                                                    : end - start);
        if (token == "round" || token == "space") return true;
        if (end == std::string_view::npos) break;
        start = value.find_first_not_of(kCssWhitespace, end);
        if (start == std::string_view::npos) break;
    }
    return false;
}

/// `round` and `space` need CSS distribution arithmetic. The native painter
/// intentionally implements neither: approximating either as ordinary repeat
/// would draw an authoritative-looking but phase-wrong grid. Refuse only the
/// affected painted gradient layer so browser validation prevents publication
/// before that blank fallback can be scored.
std::optional<std::string> unsupported_gradient_repeat(
    const pulp::view::IRStyle& style) {
    if (!style.background_gradient || !style.background_repeat) return std::nullopt;
    const auto images = css_layers(*style.background_gradient);
    const auto repeats = css_layers(*style.background_repeat);
    if (repeats.empty()) return std::nullopt;
    for (std::size_t index = 0; index < images.size(); ++index) {
        if (!gradient_layer(images[index])) continue;
        const auto repeat = repeats[index % repeats.size()];
        if (repeat_layer_needs_distribution(repeat)) return std::string(repeat);
    }
    return std::nullopt;
}

/// A readable, stable name. Reviewers and structural assertions both need to
/// see WHAT a node is, and `div` alone across two hundred nodes says nothing.
///
/// Also the signature half of a stable anchor's path segment, so one function
/// owns "what identifies this node" for both the human and the machine reader.
std::string describe(const CapturedStyleIndex& index, int node_index) {
    const int type = index.node_type_of(node_index);
    // The document node, the doctype, comments: nothing an edit can be anchored
    // to, and an empty signature keeps them from sharing a sibling tally with
    // the element they are named after.
    if (type != kElementNode && type != kTextNode) return {};
    if (type == kTextNode) return "#text";
    std::string name = index.tag_name(node_index);
    if (name.empty()) return name;
    const auto id = index.attribute(node_index, "id");
    if (!id.empty()) return name + "#" + id;
    // The first class is the identifying one in every design-system idiom we
    // import; appending all of them makes the name unreadable. The attribute is
    // held by value because the view below points into it.
    const auto classes = index.attribute(node_index, "class");
    const auto first = first_class(classes);
    if (first.empty()) return name;
    return name + "." + std::string(first);
}

/// The author-declared sibling key, `data-pulp-key`, read verbatim.
///
/// A key names a node among its siblings the way a list key does in a
/// component framework: a reorder moves the node and its key together, so an
/// anchor built from the key follows the node where an ordinal would stay with
/// the position. Only element nodes can carry one.
std::string declared_key(const CapturedStyleIndex& index, int node_index) {
    if (index.node_type_of(node_index) != kElementNode)
        return {};
    return index.attribute(node_index, "data-pulp-key");
}

/// What identifies each node among its siblings: an author key when it is
/// usable, otherwise an ordinal among the same-signature siblings.
struct SiblingIdentity {
    /// node index -> the key its anchor segment uses, empty for a positional
    /// segment.
    std::vector<std::string> key;
    /// node index -> ordinal among the same-signature siblings that are NOT
    /// keyed. Keyed siblings are excluded so reordering them cannot renumber
    /// an unkeyed neighbour.
    std::vector<int> ordinal;
    int keyed = 0;
    /// Each (parent node, key) declared by more than one child. Those
    /// siblings fall back to positions.
    std::vector<std::pair<int, std::string>> duplicates;
    /// Each (parent node, signature) whose children include both a keyed
    /// sibling and a positional one. The positional ordinals there skip the
    /// keyed siblings, so adding or removing a key renumbers them.
    std::vector<std::pair<int, std::string>> mixed;
};

/// Computed over the WHOLE document rather than over the painted set: an
/// anchor that counted only painted siblings would move whenever a sibling was
/// hidden, which is a change to the page's state and not to its structure.
///
/// A key is used only when no other child of the same parent declares it. Two
/// siblings sharing a key cannot both own it, and choosing one of them by
/// document order would make the anchor silently positional again; both fall
/// back to ordinals and the collision is reported instead.
SiblingIdentity sibling_identity(const CapturedStyleIndex& index) {
    const int count = std::max(index.node_count(), 0);
    SiblingIdentity identity;
    identity.key.assign(static_cast<size_t>(count), {});
    identity.ordinal.assign(static_cast<size_t>(count), 0);

    std::map<std::pair<int, std::string>, int> declared;
    for (int node = 0; node < count; ++node) {
        auto key = declared_key(index, node);
        if (!key.empty())
            ++declared[{index.parent_of(node), std::move(key)}];
    }
    for (const auto& [parent_and_key, uses] : declared) {
        if (uses > 1)
            identity.duplicates.push_back(parent_and_key);
    }

    // DOMSnapshot lists nodes in document order, so a single forward pass
    // visits every parent's children in order and the running tally per
    // (parent, signature) is the ordinal.
    std::map<std::pair<int, std::string>, int> seen;
    std::set<std::pair<int, std::string>> keyed_groups;
    for (int node = 0; node < count; ++node) {
        const int parent = index.parent_of(node);
        auto key = declared_key(index, node);
        if (!key.empty() && declared[{parent, key}] == 1) {
            identity.key[static_cast<size_t>(node)] = std::move(key);
            ++identity.keyed;
            keyed_groups.insert({parent, describe(index, node)});
            continue;
        }
        identity.ordinal[static_cast<size_t>(node)] = seen[{parent, describe(index, node)}]++;
    }
    // An edit stored on a positional sibling's ordinal moves to a different
    // node when a neighbour gains or loses a key, and the anchor it lands on
    // still looks valid, so the mix is reported rather than left to be found.
    for (const auto& group : keyed_groups) {
        if (!group.second.empty() && seen.count(group) != 0)
            identity.mixed.push_back(group);
    }
    return identity;
}

/// A DOM path an edit can be stored against and re-found after a re-capture.
///
/// The old key was the layout index, which is a position in whatever order the
/// capture happened to serialize — it identifies the node only within one
/// capture, which is the one job an anchor has to do ACROSS captures. A path of
/// `tag#id` / `tag.class` segments with sibling ordinals is derived from the
/// document's own structure, so the same design yields the same anchor however
/// it was captured. A node with a usable author key spells its segment
/// `tag[key=<key>]` instead, which the escaped `[` of any author text keeps
/// distinct from every ordinal segment.
std::string anchor_path(const CapturedStyleIndex& index, const SiblingIdentity& identity,
                        int node_index) {
    std::vector<std::string> segments;
    walk_ancestry(index, node_index, [&](int node) {
        const auto signature = describe(index, node);
        if (!signature.empty()) {
            const bool known = node >= 0 && node < static_cast<int>(identity.key.size());
            const std::string* key = known ? &identity.key[static_cast<size_t>(node)] : nullptr;
            if (key && !key->empty()) {
                segments.push_back(escape_segment(signature) + "[key=" + escape_segment(*key) +
                                   "]");
            } else {
                const int position = known ? identity.ordinal[static_cast<size_t>(node)] : 0;
                segments.push_back(escape_segment(signature) + "[" + std::to_string(position) +
                                   "]");
            }
        }
        return true;
    });
    std::string path = "capture:";
    for (auto segment = segments.rbegin(); segment != segments.rend();
         ++segment) {
        path += *segment;
        if (segment + 1 != segments.rend()) path += '/';
    }
    return path;
}

/// One node that survived filtering, before it is placed in the tree.
struct LoweredNode {
    pulp::view::IRNode node;
    int node_index = -1;
    int paint_order = -1;
    CapturedBox box;              ///< absolute page coordinates, verbatim
    /// Where the node's ink actually lands on the page. The same rectangle as
    /// `box` for everything that is not rotated; for a recovered rotation
    /// `box` is the element's own pre-rotation rectangle and this is the
    /// bounding box Chrome reported. Anything reasoning in PAGE space — what a
    /// clip cuts, what overlaps what — has to read this one.
    CapturedBox page_box;
    /// Whether `box` is expressed in a frame a `rotate()` on the node itself —
    /// or on the ancestor whose recovery carried it — turns. A page-space
    /// rectangle has no equivalent in that frame, so a clip cannot be written
    /// onto such a node at all.
    bool rotated = false;
    int parent_slot = -1;         ///< -1 means "child of the IR root"
    int dom_parent_slot = -1;     ///< where DOM parentage alone would put it
    /// The slot that OWNS this one when DOM parentage cannot say so: a
    /// pseudo-element's generated run maps back to the pseudo's own node, so
    /// walking its `parentIndex` reaches the pseudo's host and would make the
    /// run a sibling of the box it belongs inside. -1 for every other node.
    int owner_slot = -1;
    std::vector<int> children;    ///< slots, already in Chrome's paint order
    /// Whether this node puts anything on the canvas. Settled BEFORE the tree
    /// is materialized, because materializing MOVES `node` into its parent and
    /// a moved-from style would answer "paints nothing" for every node.
    bool paints_ink = false;
    /// Whether the node takes pointer input. Sibling order decides which of
    /// two overlapping views a click reaches as surely as it decides which
    /// one is drawn on top, so an interactive node is never moved and an
    /// interactive pair drawn out of Chrome's order counts as a reorder.
    bool interactive = false;
    /// Whether the node may be drawn where its first ink lands rather than at
    /// its own paint order: it paints nothing, takes no input, and does not
    /// clip, composite as a group or transform what it holds.
    bool reorderable = false;
};

/// The six components of a computed `matrix(a, b, c, d, e, f)`, or nothing for
/// any other spelling — including `matrix3d`, whose out-of-plane terms the
/// two-dimensional readers below cannot speak to.
std::optional<std::array<double, 6>> parse_transform_matrix(
    const std::string& value) {
    if (value.rfind("matrix(", 0) != 0 || value.back() != ')') return std::nullopt;
    std::vector<double> numbers;
    const std::string body = value.substr(7, value.size() - 8);
    size_t start = 0;
    while (start <= body.size()) {
        const auto comma = body.find(',', start);
        const auto piece = body.substr(
            start, comma == std::string::npos ? std::string::npos
                                              : comma - start);
        try {
            numbers.push_back(std::stod(piece));
        } catch (const std::exception&) {
            return std::nullopt;
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    if (numbers.size() != 6) return std::nullopt;
    return std::array<double, 6>{numbers[0], numbers[1], numbers[2],
                                 numbers[3], numbers[4], numbers[5]};
}

/// Whether a computed `transform` leaves the element's painted shape equal to
/// the box the snapshot reports for it.
///
/// DOMSnapshot bounds ARE post-transform, but for anything that rotates or
/// skews, that box is the axis-aligned BOUNDING box rather than the shape: a
/// 100×20 bar at 45° is reported as an 85×85 square, and painting the box fills
/// roughly 3.7× the ink in the wrong outline. A scale is safe precisely because
/// its bounding box IS its shape, which is why the assumption reads as true
/// until something rotates.
///
/// A false answer is not the end of it: `recover_rotation` below solves the
/// shape back out for the rotations where the box still determines it, and only
/// what it refuses becomes a captured element.
bool is_axis_preserving_transform(const std::string& value) {
    if (value.empty() || value == "none") return true;
    // Chrome serializes computed `transform` as a matrix, so the numbers are
    // the whole answer.
    const auto matrix = parse_transform_matrix(value);
    if (!matrix) return false;
    constexpr double kFlat = 1e-6;
    // b and c zero is a translation, a scale, or a flip. a and d zero is a
    // quarter turn, whose bounding box is still the shape. Anything else has
    // put the element's outline off the axes.
    return (std::abs((*matrix)[1]) < kFlat && std::abs((*matrix)[2]) < kFlat) ||
           (std::abs((*matrix)[0]) < kFlat && std::abs((*matrix)[3]) < kFlat);
}

/// The rectangle and angle a rotation was applied to, solved back out of the
/// bounding box the snapshot reports for it.
struct RecoveredRotation {
    double width = 0.0;      ///< the painted rectangle, in its own frame
    double height = 0.0;
    double angle_deg = 0.0;  ///< clockwise, matching CSS `rotate()`
};

/// Bound to the reference a text run reads: a run carries no computed
/// `transform` of its own, so it never asks the memo and still names one
/// answer unconditionally.
const std::optional<RecoveredRotation> kNoRotation{};

/// Recover a rotated element's own rectangle from its axis-aligned bounding
/// box, so it can be drawn as the shape it is rather than refused as a hole.
///
/// A rotation is rigid, so it loses nothing: for an angle whose absolute sine
/// and cosine are `s0` and `c0`,
///
///     aabb_w = W·c0 + H·s0
///     aabb_h = W·s0 + H·c0
///
/// is two equations in the two unknowns, and the rotated rectangle's centroid
/// IS the centre of the bounding box, so `transform-origin` need not be
/// recovered at all — wherever the element pivoted, it ends up centred on the
/// box Chrome reported.
///
/// Refused, rather than approximated, when:
///   - the matrix is not a rotation (a skew or a non-uniform scale changes the
///     shape, not just its orientation, and a flip is not a rotation);
///   - the angle is near a multiple of 45° off the axes, where `c0 == s0` makes
///     the two equations the same one: a 100×20 bar and a 20×100 bar have the
///     SAME bounding box at 45°, so the width is genuinely unrecoverable and a
///     guess would be a fabricated shape rather than a missing one;
///   - the solution is not a positive rectangle, which means the box did not
///     come from this rotation.
std::optional<RecoveredRotation> recover_rotation(const std::string& value,
                                                  double aabb_w,
                                                  double aabb_h) {
    if (value.empty() || value == "none") return std::nullopt;
    const auto matrix = parse_transform_matrix(value);
    if (!matrix) return std::nullopt;
    const double a = (*matrix)[0], b = (*matrix)[1];
    const double c = (*matrix)[2], d = (*matrix)[3];
    const double scale = std::hypot(a, b);
    if (scale <= 0.0) return std::nullopt;
    // A rotation, possibly with a uniform positive scale, is exactly
    // `a == d` and `b == -c`. The scale divides out below, so the recovered
    // rectangle is the one that was PAINTED, not the pre-scale layout box.
    constexpr double kSquare = 1e-4;
    if (std::abs(a - d) > kSquare * scale) return std::nullopt;
    if (std::abs(b + c) > kSquare * scale) return std::nullopt;

    const double c0 = std::abs(a) / scale;
    const double s0 = std::abs(b) / scale;
    const double det = c0 * c0 - s0 * s0;   // |cos 2θ|
    // 0.05 keeps the solve away from the singularity without narrowing the
    // useful range: it excludes about 1.4° either side of each 45° diagonal.
    if (std::abs(det) < 0.05) return std::nullopt;

    RecoveredRotation out;
    out.width = (aabb_w * c0 - aabb_h * s0) / det;
    out.height = (aabb_h * c0 - aabb_w * s0) / det;
    if (!(out.width > 0.0) || !(out.height > 0.0)) return std::nullopt;
    constexpr double kPi = 3.14159265358979323846;
    out.angle_deg = std::atan2(b, a) * 180.0 / kPi;
    return out;
}

/// The computed facts about one element that decide what clips what.
struct ClipFacts {
    bool clips = false;             ///< `overflow` is not `visible`
    bool out_of_flow = false;       ///< `position` is `absolute` or `fixed`
    bool viewport_relative = false; ///< `position: fixed`
    /// Establishes a containing block for out-of-flow descendants: any
    /// non-`static` position, and also a `transform` or `filter`, which take
    /// over as the containing block even on a statically positioned element.
    bool containing_block = false;
    /// `clip-path` is not `none`. A clip-path clips the whole painted subtree
    /// regardless of position, and its region is a shape rather than a
    /// rectangle — so it reaches nodes the `overflow` chain does not, and a
    /// rectangle cannot stand in for it.
    bool shape_clips = false;
    /// Border widths, so a clip can be taken against the PADDING box.
    /// `overflow` clips descendants to the padding box, not the border box: a
    /// 1px-bordered card that clips is one pixel tighter on every side than the
    /// box the snapshot reports for it.
    double border_left = 0.0;
    double border_top = 0.0;
    double border_right = 0.0;
    double border_bottom = 0.0;

    /// The element's own `border-radius`, per corner. A clipper's curve belongs
    /// to what it clips: CSS confines overflow to the rounded padding box, so a
    /// square-cornered child of a rounded card is cut to the card's curve.
    double radius_tl = 0.0;
    double radius_tr = 0.0;
    double radius_br = 0.0;
    double radius_bl = 0.0;
};

bool boxes_overlap(const CapturedBox& a, const CapturedBox& b) {
    return a.left < b.left + b.width && b.left < a.left + a.width &&
           a.top < b.top + b.height && b.top < a.top + a.height;
}

/// A clip region in page coordinates, held by edge so intersection is a max/min
/// per side and an unclipped region is simply the whole plane.
struct ClipRect {
    double left = -kUnbounded;
    double top = -kUnbounded;
    double right = kUnbounded;
    double bottom = kUnbounded;
    // The curve of the clipper that contributed each corner. CSS clips overflow
    // to the ROUNDED padding box, so a rectangle alone cuts a rounded card's
    // media area square into the corner and the card reads as unrounded.
    double radius_tl = 0, radius_tr = 0, radius_br = 0, radius_bl = 0;

    bool empty() const { return right <= left || bottom <= top; }
    bool rounded() const {
        return radius_tl > 0 || radius_tr > 0 || radius_br > 0 || radius_bl > 0;
    }
};

ClipRect intersect(const ClipRect& a, const ClipRect& b) {
    ClipRect r{std::max(a.left, b.left), std::max(a.top, b.top),
               std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
    // A corner keeps a curve only while it is still the corner the rounded
    // clipper contributed. Where a second, tighter clipper cuts the corner
    // away, the surviving corner is that clipper's square one — rounding it
    // anyway would carve a curve out of an edge nothing rounded. When both
    // inputs still hold the corner, the larger radius wins: it removes more,
    // and an intersection can only remove.
    const auto corner = [](bool a_owns, double ra, bool b_owns, double rb) {
        double out = 0;
        if (a_owns) out = std::max(out, ra);
        if (b_owns) out = std::max(out, rb);
        return out;
    };
    // One Blink layout quantum, matching the tolerance `contains` already uses.
    // A tighter epsilon reads two edges that differ by a single 1/64px step as
    // DIFFERENT, concludes the corner was cut away by another clipper, and drops
    // a radius the design has — squaring off a corner Chrome curves. Snapshots
    // routinely carry those values: a fractional border width insets a clip box
    // by a non-integer amount, so a nested clipper's edge lands a quantum off
    // its parent's. Erring the other way is harmless by comparison: treating two
    // edges 0.01px apart as the same corner applies a radius that is right to
    // within a hundredth of a pixel.
    const auto same = [](double x, double y) {
        return std::fabs(x - y) < 1.0 / 64.0;
    };
    r.radius_tl = corner(same(a.left, r.left) && same(a.top, r.top), a.radius_tl,
                         same(b.left, r.left) && same(b.top, r.top), b.radius_tl);
    r.radius_tr = corner(same(a.right, r.right) && same(a.top, r.top), a.radius_tr,
                         same(b.right, r.right) && same(b.top, r.top), b.radius_tr);
    r.radius_br = corner(same(a.right, r.right) && same(a.bottom, r.bottom), a.radius_br,
                         same(b.right, r.right) && same(b.bottom, r.bottom), b.radius_br);
    r.radius_bl = corner(same(a.left, r.left) && same(a.bottom, r.bottom), a.radius_bl,
                         same(b.left, r.left) && same(b.bottom, r.bottom), b.radius_bl);
    return r;
}

ClipRect rect_of(const CapturedBox& box) {
    return ClipRect{box.left, box.top, box.left + box.width,
                    box.top + box.height};
}

/// Whether `box` reaches into any rounded corner of `clip`, and so is actually
/// cut by the curve. A box that clears every corner square is unaffected by the
/// rounding, which lets a node fully inside a rounded clip skip carrying one.
bool intrudes_on_rounded_corner(const ClipRect& clip, const ClipRect& box) {
    if (!clip.rounded()) return false;
    // The corner square is the r x r box at the clip's corner; anything
    // overlapping it may be cut by the arc inside it.
    const auto overlaps = [&](double r, double x0, double y0, double x1, double y1) {
        if (r <= 0) return false;
        const double cx0 = std::min(x0, x1), cx1 = std::max(x0, x1);
        const double cy0 = std::min(y0, y1), cy1 = std::max(y0, y1);
        return box.left < cx1 && box.right > cx0 && box.top < cy1 &&
               box.bottom > cy0;
    };
    return overlaps(clip.radius_tl, clip.left, clip.top,
                    clip.left + clip.radius_tl, clip.top + clip.radius_tl) ||
           overlaps(clip.radius_tr, clip.right - clip.radius_tr, clip.top,
                    clip.right, clip.top + clip.radius_tr) ||
           overlaps(clip.radius_br, clip.right - clip.radius_br,
                    clip.bottom - clip.radius_br, clip.right, clip.bottom) ||
           overlaps(clip.radius_bl, clip.left,
                    clip.bottom - clip.radius_bl,
                    clip.left + clip.radius_bl, clip.bottom);
}

/// Whether `outer` holds every pixel of `inner`, allowing for the sub-pixel
/// values Blink's 1/64px layout grid produces. An empty `inner` is contained by
/// anything: there is no ink to lose.
bool contains(const ClipRect& outer, const ClipRect& inner) {
    if (inner.empty()) return true;
    if (outer.empty()) return false;
    constexpr double kGrid = 1.0 / 64.0;
    return outer.left <= inner.left + kGrid && outer.top <= inner.top + kGrid &&
           outer.right >= inner.right - kGrid &&
           outer.bottom >= inner.bottom - kGrid;
}

/// Why a node's captured box cannot be snapped to Chromium's CSS-pixel grid as
/// a local paint rect: `"transform"` when the node itself is transformed,
/// `"transformed-ancestor"` when an ancestor is, and empty when neither is.
/// DOMSnapshot boxes are post-transform for the whole transformed subtree, so
/// a snapped absolute rect cannot be turned back into a local one. Both the
/// box paint rect and an overflow clip taken from a clipper's box are snapped
/// only when this is empty, so a clipper and the clip it imposes always land
/// on the same pixels.
std::string transformed_ancestry(const CapturedStyleIndex& index, int node_index) {
    for (int cursor = node_index, steps = 0; cursor >= 0 && steps < index.node_count();
         cursor = index.parent_of(cursor), ++steps) {
        const auto styles = index.styles_for_node(cursor);
        const auto transform = styles.find("transform");
        if (transform == styles.end() || transform->second.empty() || transform->second == "none")
            continue;
        return cursor == node_index ? "transform" : "transformed-ancestor";
    }
    return {};
}

/// Where a browser would actually clip a node, resolved from the snapshot.
///
/// A pure function of the captured document — it holds no opinion about the
/// tree being emitted, which is the point: the emitted clip has to be compared
/// against something derived independently of it, or the comparison agrees with
/// itself by construction.
///
/// Two chains, because CSS clips along two different ones. `overflow` clips
/// along the CONTAINING-BLOCK chain, so an absolutely positioned node whose
/// containing block sits above an `overflow: hidden` ancestor is not clipped by
/// it — the escape DOM parentage gets wrong in both directions. `clip-path`
/// clips the painted subtree, so it reaches every DOM descendant whatever its
/// position, and its region is a shape one rectangle cannot stand in for.
class CssClipChain {
public:
    struct Result {
        ClipRect rect;              ///< intersection of every rect clipper
        bool clipped = false;       ///< at least one rect clipper applies
        bool inexpressible = false; ///< a shape clipper this model cannot carry
        /// Every rect clipper's own box paint is snapped to the CSS-pixel
        /// grid (`transformed_ancestry` is empty for each), so the clip may be
        /// snapped the same way.
        bool clippers_snap = true;
    };

    explicit CssClipChain(const CapturedStyleIndex& index) : index_(index) {
        for (const auto& node : index.painted_nodes()) {
            layout_of_[node.node_index] = node.layout_index;
            box_of_[node.node_index] = node.bounds;
        }
    }

    Result resolve(int node_index) {
        Result out;
        // The shape chain first: plain DOM ancestry, because a `clip-path`
        // applies to everything painted inside the element.
        walk_ancestry(index_, index_.parent_of(node_index), [&](int node) {
            if (facts_of(node).shape_clips) {
                out.inexpressible = true;
                return false;
            }
            return true;
        });
        const int total = index_.node_count();
        int current = node_index;
        for (int steps = 0; steps < total; ++steps) {
            const auto self = facts_of(current);
            int ancestor = -1;
            if (self.out_of_flow) {
                // Its containing block is the viewport: nothing in the document
                // clips it.
                if (self.viewport_relative) break;
                walk_ancestry(index_, index_.parent_of(current), [&](int node) {
                    if (!facts_of(node).containing_block) return true;
                    ancestor = node;
                    return false;
                });
            } else {
                ancestor = index_.parent_of(current);
            }
            if (ancestor < 0) break;
            if (facts_of(ancestor).clips) {
                out.rect = intersect(out.rect, clip_box_of(ancestor));
                out.clipped = true;
                if (!transformed_ancestry(index_, ancestor).empty())
                    out.clippers_snap = false;
            }
            current = ancestor;
        }
        return out;
    }

    /// The rounded padding box `node_index` confines its overflow to, whether
    /// or not the node actually clips.
    ClipRect overflow_box(int node_index) {
        return clip_box_of(node_index);
    }

private:
    ClipFacts facts_of(int node_index) {
        const auto seen = facts_.find(node_index);
        if (seen != facts_.end()) return seen->second;
        ClipFacts facts;
        // A text run's computed style row IS its parent element's, so reading
        // `position` off it would report the parent's — and a text run is
        // always in flow inside the element it belongs to.
        if (index_.node_type_of(node_index) == kElementNode) {
            const auto layout = layout_of_.find(node_index);
            if (layout != layout_of_.end()) {
                const auto computed = index_.styles_for_layout(layout->second);
                const auto value = [&](const char* name) {
                    const auto found = computed.find(name);
                    return found == computed.end() ? std::string{}
                                                   : found->second;
                };
                const auto overflow = value("overflow");
                facts.clips = !overflow.empty() && overflow != "visible";
                const auto position = value("position");
                facts.viewport_relative = position == "fixed";
                facts.out_of_flow =
                    position == "absolute" || facts.viewport_relative;
                const auto transform = value("transform");
                const auto filter = value("filter");
                facts.containing_block =
                    (!position.empty() && position != "static") ||
                    (!transform.empty() && transform != "none") ||
                    (!filter.empty() && filter != "none");
                const auto clip_path = value("clip-path");
                facts.shape_clips = !clip_path.empty() && clip_path != "none";
                facts.border_left = px_value(value("border-left-width"));
                facts.border_top = px_value(value("border-top-width"));
                facts.border_right = px_value(value("border-right-width"));
                facts.border_bottom = px_value(value("border-bottom-width"));
                // Chrome serializes the computed radius as a shorthand of one
                // to four corners; a clip that reads only the first squares off
                // every card whose corners differ.
                const auto radius = value("border-radius");
                std::vector<double> corners;
                for (std::size_t at = 0; at < radius.size();) {
                    while (at < radius.size() && radius[at] == ' ') ++at;
                    const auto end = radius.find(' ', at);
                    const auto token = radius.substr(
                        at, end == std::string::npos ? end : end - at);
                    // An elliptical radius ("12px / 6px") is beyond a single
                    // scalar per corner; the horizontal axis is nearer the
                    // truth than dropping the curve.
                    if (token == "/") break;
                    if (!token.empty()) corners.push_back(px_value(token));
                    if (end == std::string::npos) break;
                    at = end + 1;
                }
                switch (corners.size()) {
                    case 0: break;
                    case 1:
                        facts.radius_tl = facts.radius_tr = facts.radius_br =
                            facts.radius_bl = corners[0];
                        break;
                    case 2:
                        facts.radius_tl = facts.radius_br = corners[0];
                        facts.radius_tr = facts.radius_bl = corners[1];
                        break;
                    case 3:
                        facts.radius_tl = corners[0];
                        facts.radius_tr = facts.radius_bl = corners[1];
                        facts.radius_br = corners[2];
                        break;
                    default:
                        facts.radius_tl = corners[0];
                        facts.radius_tr = corners[1];
                        facts.radius_br = corners[2];
                        facts.radius_bl = corners[3];
                        break;
                }
            }
        }
        facts_[node_index] = facts;
        return facts;
    }

    /// The rectangle an `overflow` clip confines descendants to: the element's
    /// PADDING box. CSS clips overflow inside the border, so taking the box the
    /// snapshot reports verbatim leaks one border width on each side — visible
    /// as a hairline of content drawn over a card's own frame.
    ClipRect clip_box_of(int node_index) {
        const auto found = box_of_.find(node_index);
        if (found == box_of_.end()) return ClipRect{};
        const auto facts = facts_of(node_index);
        auto rect = rect_of(found->second);
        rect.left += facts.border_left;
        rect.top += facts.border_top;
        rect.right -= facts.border_right;
        rect.bottom -= facts.border_bottom;
        // The inner curve is the outer one minus the border it sits behind, per
        // CSS's inner-radius rule. Taking the outer radius here would round the
        // clip more sharply than the border it hides inside, leaving a sliver of
        // the border's own colour uncovered along each corner.
        const auto inner = [](double r, double a, double b) {
            return std::max(0.0, r - std::max(a, b));
        };
        rect.radius_tl = inner(facts.radius_tl, facts.border_left, facts.border_top);
        rect.radius_tr = inner(facts.radius_tr, facts.border_right, facts.border_top);
        rect.radius_br = inner(facts.radius_br, facts.border_right, facts.border_bottom);
        rect.radius_bl = inner(facts.radius_bl, facts.border_left, facts.border_bottom);
        return rect;
    }

    const CapturedStyleIndex& index_;
    std::unordered_map<int, int> layout_of_;
    std::unordered_map<int, CapturedBox> box_of_;
    std::unordered_map<int, ClipFacts> facts_;
};

}  // namespace

std::vector<std::string> capture_anchor_paths(const CapturedStyleIndex& index) {
    const auto identity = sibling_identity(index);
    std::vector<std::string> anchors(static_cast<size_t>(std::max(index.node_count(), 0)));
    for (int node = 0; node < static_cast<int>(anchors.size()); ++node) {
        if (!describe(index, node).empty())
            anchors[static_cast<size_t>(node)] = anchor_path(index, identity, node);
    }
    return anchors;
}

std::string_view to_string(PaintClass paint_class) {
    switch (paint_class) {
        case PaintClass::native: return "native";
        case PaintClass::image_asset: return "image-asset";
        case PaintClass::element_capture_fallback:
            return "element-capture-fallback";
    }
    return "native";
}

PaintedTreeCounts
lower_painted_tree(const CapturedStyleIndex& index, double dx, double dy, double device_scale,
                   IRNode& root,
                   const std::unordered_map<int, std::string>& captured_element_assets,
                   bool flatten_to_paint_order,
                   const std::unordered_map<std::string, CapturedLayerExtent>& captured_layers) {
    PaintedTreeCounts counts;
    const auto painted = index.painted_nodes();
    counts.painted = static_cast<int>(painted.size());

    // Emulating a DPR affected the screenshot size even when Blink painted
    // on a whole CSS pixel grid. Only a matching launch scale proves that
    // paint and line metrics came from the device grid.
    const bool has_scale = device_scale > 0.0 && std::isfinite(device_scale);
    const bool device_grid = has_scale && index.paint_device_scale() == device_scale;

    // Which layout row carries each painted node's computed style, and the box
    // Chrome reported for it. Ancestry questions have to reach a node's
    // declarations, not only its tag — and a rotation is answered from its box.
    std::unordered_map<int, int> layout_of;
    std::unordered_map<int, CapturedBox> box_of;
    std::unordered_map<int, const CapturedPaintNode*> painted_by_node;
    // A node's position in the paint list IS the slot order the walk below
    // assigns; the rotation-subtree checks read it before any slot exists.
    std::unordered_map<int, int> paint_position_of;
    for (size_t order = 0; order < painted.size(); ++order) {
        layout_of[painted[order].node_index] = painted[order].layout_index;
        box_of[painted[order].node_index] = painted[order].bounds;
        painted_by_node[painted[order].node_index] = &painted[order];
        paint_position_of[painted[order].node_index] = static_cast<int>(order);
    }

    // The document's child lists, built once and shared. Both the rotation
    // recovery below and the `<svg>` resolution further down ask the same
    // question — "what hangs off this node?" — and building it twice would put
    // the answer in two places that can drift.
    std::optional<std::vector<std::vector<int>>> child_index;
    const auto children_of = [&](int node_index) -> const std::vector<int>& {
        static const std::vector<int> kNone;
        if (!child_index) child_index = build_child_index(index);
        if (node_index < 0 ||
            static_cast<size_t>(node_index) >= child_index->size())
            return kNone;
        return (*child_index)[static_cast<size_t>(node_index)];
    };

    constexpr double kPi = 3.14159265358979323846;

    /// The pre-rotation size of a box turned by a KNOWN angle: the same pair
    /// of equations `recover_rotation` solves, with the angle already settled
    /// by the ancestor whose recovery carries this node.
    const auto rect_before_rotation =
        [](double cos_abs, double sin_abs, double aabb_w, double aabb_h)
        -> std::optional<std::pair<double, double>> {
        const double det = cos_abs * cos_abs - sin_abs * sin_abs;
        // The tolerance keeps the solve away from the 45° singularity, as in
        // `recover_rotation` — whose own call already enforced it on the
        // ancestor, so a descendant can only fail here on a box the rotation
        // did not produce: a clipped child reports its VISIBLE part, which is
        // not the rectangle that was turned.
        if (std::abs(det) < 0.05) return std::nullopt;
        const double width = (aabb_w * cos_abs - aabb_h * sin_abs) / det;
        const double height = (aabb_h * cos_abs - aabb_w * sin_abs) / det;
        if (!(width > 0.0) || !(height > 0.0)) return std::nullopt;
        return std::pair<double, double>{width, height};
    };

    // Whether a recovered rotation can carry the node's whole subtree into the
    // IR with it. Every descendant the walk would EMIT arrives with its box in
    // the rotated frame, so each one is checked against what the lowering can
    // re-derive for it:
    //
    //   - a text run is refused: its cached line boxes are page rectangles in
    //     the rotated frame and nothing re-derives them. An element child has
    //     no such sidecar, which is the asymmetry that makes a knob pointer
    //     carrying its indicator dot recoverable and a rotated label not;
    //   - an element that owns its subtree (`<svg>`, `<canvas>`, ...) is
    //     refused: it lowers from its own geometry, which has the same frame
    //     problem the text runs do;
    //   - a descendant with its OWN non-axis-preserving transform is refused:
    //     two rotations do not compose into one recovered angle;
    //   - a descendant whose box the known angle cannot solve back is refused;
    //   - a descendant Chrome painted BEFORE the rotating node is refused: it
    //     would be hoisted out of the subtree, and a hoisted node's box is
    //     written in the frame of the ancestor it lands on, which is no longer
    //     this one.
    //
    // A refusal keeps the rotating node an honest capture fallback with its
    // descendants pooled into it.
    const auto rotation_carries_subtree = [&](int node_index, double cos_abs,
                                              double sin_abs) {
        bool carries = true;
        std::vector<int> pending;
        const auto push_children = [&](int node) {
            const auto& kids = children_of(node);
            pending.insert(pending.end(), kids.begin(), kids.end());
        };
        push_children(node_index);
        while (!pending.empty() && carries) {
            const int descendant = pending.back();
            pending.pop_back();
            push_children(descendant);
            const auto painted_node = painted_by_node.find(descendant);
            if (painted_node == painted_by_node.end()) continue;
            const auto& pn = *painted_node->second;
            // The walk's own skip conditions, mirrored: a node the walk
            // discards puts nothing in the subtree to carry.
            if (pn.node_type != kElementNode && pn.node_type != kTextNode)
                continue;
            if (pn.bounds.width <= 0.0 || pn.bounds.height <= 0.0) continue;
            const bool is_text = pn.node_type == kTextNode ||
                                 (pn.node_type == kElementNode &&
                                  !pn.text.empty());
            if (is_text) {
                if (is_blank(pn.text)) continue;
                carries = false;
                continue;
            }
            if (owns_its_subtree(pn.tag_name)) {
                carries = false;
                continue;
            }
            const auto computed = index.styles_for_layout(pn.layout_index);
            const auto transform = computed.find("transform");
            if (transform != computed.end() &&
                !is_axis_preserving_transform(transform->second)) {
                carries = false;
                continue;
            }
            if (!rect_before_rotation(cos_abs, sin_abs, pn.bounds.width,
                                      pn.bounds.height)) {
                carries = false;
                continue;
            }
            if (paint_position_of[descendant] < paint_position_of[node_index])
                carries = false;
        }
        return carries;
    };

    // A rotation the element's own rectangle can be solved back out of. Two
    // conditions matter:
    //
    //   - the SOLVE has to succeed, and it is refused near the diagonals where
    //     the bounding box stops determining the rectangle (see
    //     `recover_rotation`);
    //   - every descendant the walk would emit must come along into the
    //     pre-rotation frame, because un-refusing the element also un-pools
    //     them, and a child's box arrives as a bounding box in the ROTATED
    //     frame. The known angle makes that frame recoverable for the shapes
    //     `rotation_carries_subtree` accepts; anything richer stays an honest
    //     hole.
    std::unordered_map<int, std::optional<RecoveredRotation>> rotation_memo;
    const auto recovered_rotation_of =
        [&](int node_index) -> const std::optional<RecoveredRotation>& {
        const auto seen = rotation_memo.find(node_index);
        if (seen != rotation_memo.end()) return seen->second;
        std::optional<RecoveredRotation> answer;
        const auto layout = layout_of.find(node_index);
        const auto box = box_of.find(node_index);
        if (layout != layout_of.end() && box != box_of.end()) {
            const auto computed = index.styles_for_layout(layout->second);
            const auto transform = computed.find("transform");
            // Only a transform that took the outline OFF the axes needs
            // recovering. A scale, a flip and a quarter turn all have the
            // property that their bounding box is their shape, so solving them
            // would rewrite a correct box and hang a `rotate(0deg)` off every
            // scaled node — a counter that ticks on designs with no rotation
            // in them at all.
            if (transform != computed.end() &&
                !is_axis_preserving_transform(transform->second)) {
                answer = recover_rotation(transform->second, box->second.width,
                                          box->second.height);
                if (answer && !children_of(node_index).empty()) {
                    // The flattened emission hangs every node directly off the
                    // root, where a child re-expressed in its ancestor's frame
                    // has no ancestor left to turn it back — so subtree
                    // recovery is the hierarchical lane's alone.
                    const double radians = answer->angle_deg * kPi / 180.0;
                    if (flatten_to_paint_order ||
                        !rotation_carries_subtree(
                            node_index, std::abs(std::cos(radians)),
                            std::abs(std::sin(radians))))
                        answer.reset();
                }
            }
        }
        return rotation_memo.emplace(node_index, answer).first->second;
    };

    // "Does this element own every pixel under it?" Two separate reasons say
    // yes: the tag is one drawing (an `<svg>`) or draws from outside CSS (a
    // `<canvas>`), or a transform has taken the element's outline off the axes
    // so the box the snapshot reports is its bounding box rather than its
    // shape. Either way its descendants must not be lowered separately.
    std::unordered_map<int, bool> capture_only_memo;
    const auto capture_only_node = [&](int node_index) {
        const auto seen = capture_only_memo.find(node_index);
        if (seen != capture_only_memo.end()) return seen->second;
        bool answer = owns_its_subtree(index.tag_name(node_index));
        if (!answer) {
            const auto layout = layout_of.find(node_index);
            if (layout != layout_of.end()) {
                const auto computed = index.styles_for_layout(layout->second);
                const auto transform = computed.find("transform");
                answer = transform != computed.end() &&
                         !is_axis_preserving_transform(transform->second) &&
                         // A recoverable rotation is drawn, not captured, so it
                         // keeps its subtree in play. This is the ONE place the
                         // two agree; deciding it again at lowering time would
                         // let a node draw its own shape while its children
                         // stayed pooled into a capture that no longer exists.
                         !recovered_rotation_of(node_index).has_value();
            }
        }
        capture_only_memo[node_index] = answer;
        return answer;
    };

    // "Is some ancestor of this node captured as one element?" — answered from
    // the DOCUMENT tree, never from what the walk has already visited. Paint
    // order is not document order, so a node inside an `<svg>` can be reached
    // before the `<svg>` itself; a memo seeded by visit order would record
    // "not under a capture" for that whole chain and then keep answering it.
    std::unordered_map<int, bool> under_capture_only_memo;
    const auto under_capture_only = [&](int node_index) {
        // The chain is back-filled so each node is walked once.
        std::vector<int> chain;
        bool answer = false;
        walk_ancestry(index, index.parent_of(node_index), [&](int current) {
            const auto seen = under_capture_only_memo.find(current);
            if (seen != under_capture_only_memo.end()) {
                answer = seen->second;
                return false;
            }
            if (capture_only_node(current)) {
                answer = true;
                return false;
            }
            chain.push_back(current);
            return true;
        });
        for (const int node : chain) under_capture_only_memo[node] = answer;
        return answer;
    };

    const auto identity = sibling_identity(index);
    counts.keyed_anchors = identity.keyed;
    for (const auto& [parent, key] : identity.duplicates) {
        counts.duplicate_keys.push_back(
            (parent >= 0 ? anchor_path(index, identity, parent) : std::string("capture:")) +
            " data-pulp-key=\"" + escape_segment(key) + "\"");
    }
    for (const auto& [parent, signature] : identity.mixed) {
        counts.mixed_keyed_siblings.push_back(
            (parent >= 0 ? anchor_path(index, identity, parent) : std::string("capture:")) + " " +
            escape_segment(signature));
    }
    // Slots in Chrome's paint order (ties already broken by document order),
    // and the reverse map that turns DOM parentage into tree parentage.
    std::vector<LoweredNode> slots;
    std::unordered_map<int, int> node_to_slot;
    // How many generated text runs a pseudo-element has already contributed.
    // A `content: counter(n) ". "` renders as TWO runs, so the count is what
    // separates their anchors — and it is a position among that pseudo's own
    // runs, which is content order, not a position in the serialization.
    std::unordered_map<int, int> generated_runs;

    // ── Every `<svg>`, resolved before the walk ──────────────────────────────
    // A shape's fate is decided by the `<svg>` above it, and Chrome's paint
    // order does not guarantee the root is visited first (it ranks a whole
    // stacking phase together, and a shape can sort ahead of its own root). So
    // the answer is settled here, keyed by node, and the walk only reads it —
    // the same reason ancestry is answered from the document tree rather than
    // from what the walk has already seen.
    std::unordered_map<int, SvgSubtree> svg_subtrees;
    std::unordered_set<int> vector_shapes;
    {
        for (const auto& node : painted) {
            if (node.node_type != kElementNode || node.tag_name != "svg")
                continue;
            // A nested `<svg>` is covered by the outer one, which refuses on it
            // as an unsupported element. Lowering it too would draw its shapes
            // on top of that capture.
            if (under_capture_only(node.node_index)) continue;
            children_of(node.node_index);   // materializes the shared index
            auto subtree =
                lower_svg_subtree(index, *child_index, node.node_index);
            for (const auto& shape : subtree.shapes)
                vector_shapes.insert(shape.node_index);
            svg_subtrees.emplace(node.node_index, std::move(subtree));
        }
    }


    for (const auto& node : painted) {
        if (node.node_type != kElementNode && node.node_type != kTextNode) {
            ++counts.skipped_non_visual;
            continue;
        }
        if (node.paint_order < 0) ++counts.missing_paint_order;

        const bool capture_only = node.node_type == kElementNode &&
                                  capture_only_node(node.node_index);
        if (under_capture_only(node.node_index)) {
            // The captured ancestor covers this node's pixels already. Emitting
            // it too would draw the same content twice, once wrongly. A nested
            // `<svg>` inside an `<svg>` pools for the same reason.
            //
            // A shape inside a DRAWN `<svg>` is the exception: it is not pooled
            // away, it is emitted as a vector node alongside its root below.
            // Counting it here too would report a design as pooling the very
            // geometry it draws.
            if (vector_shapes.count(node.node_index) == 0)
                ++counts.pooled_into_fallback;
            continue;
        }

        if (node.bounds.width <= 0.0 || node.bounds.height <= 0.0) {
            ++counts.skipped_empty_box;
            continue;
        }
        // A layout row that carries text IS a text run, whatever DOM node it
        // maps back to. `content` reaches the capture only this way: Chrome
        // gives a pseudo-element one row for its box and one more per generated
        // run, and every one of them maps back to the pseudo's ELEMENT node —
        // so a text run identified by its DOM node type misses all of them and
        // the string lowers as an empty frame. Reading the rows also resolves
        // `counter()` and `attr()` for free, because Chrome evaluated both
        // before serializing. No element row in the corpus carries text, so
        // this widens the predicate over generated content alone.
        const bool generated_text =
            node.node_type == kElementNode && !node.text.empty();
        const bool is_text = node.node_type == kTextNode || generated_text;
        if (is_text && (node.text.empty() || is_blank(node.text))) {
            ++counts.skipped_blank_text;
            continue;
        }

        IRNode lowered;
        lowered.name = describe(index, node.node_index);
        CapturedBox box = node.bounds;
        const auto computed = index.styles_for_layout(node.layout_index);

        // A rotation solved back into a rectangle plus an angle. The reported
        // box is replaced by the recovered one, CENTRED on it — a rotation is
        // rigid, so the two share a centroid whatever the element pivoted
        // about. Everything below then reads the rectangle the element really
        // is: percentage lengths resolve against it, the clip audit measures
        // it, and `place()` writes it out as the node's left/top/width/height.
        const auto& rotation =
            node.node_type == kElementNode
                ? recovered_rotation_of(node.node_index)
                : kNoRotation;
        if (rotation) {
            box.left += (box.width - rotation->width) * 0.5;
            box.top += (box.height - rotation->height) * 0.5;
            box.width = rotation->width;
            box.height = rotation->height;
            ++counts.rotation_recovered;
        }

        // A node INSIDE a recovered rotation arrives with its box in the
        // rotated frame: Chrome turned the whole subtree, so each descendant's
        // bounds are the bounding box of its own rectangle after the ancestor's
        // angle. The ancestor's recovery already proved every emitted
        // descendant solvable; map the box back here so the node is placed in
        // the same pre-rotation frame the ancestor's recovered rectangle is
        // written in, and let the ancestor's `rotate()` carry it from there.
        // The inverse turn is taken about the ancestor's reported centre,
        // which a rigid rotation makes pivot-independent: the renderer rotates
        // about the view's own centre, and re-centring plus a centre turn
        // reproduces the browser's image whatever `transform-origin` said.
        const RecoveredRotation* frame_rotation = nullptr;
        CapturedBox frame_ancestor_box;
        if (!rotation) {
            walk_ancestry(index, index.parent_of(node.node_index),
                          [&](int current) {
                              const auto& recovered =
                                  recovered_rotation_of(current);
                              if (recovered) {
                                  frame_rotation = &recovered.value();
                                  frame_ancestor_box = box_of[current];
                                  return false;
                              }
                              return true;
                          });
        }
        if (frame_rotation != nullptr) {
            const double cx =
                frame_ancestor_box.left + frame_ancestor_box.width * 0.5;
            const double cy =
                frame_ancestor_box.top + frame_ancestor_box.height * 0.5;
            const double radians = frame_rotation->angle_deg * kPi / 180.0;
            const double cosine = std::cos(radians);
            const double sine = std::sin(radians);
            const double off_x =
                node.bounds.left + node.bounds.width * 0.5 - cx;
            const double off_y =
                node.bounds.top + node.bounds.height * 0.5 - cy;
            const auto size =
                rect_before_rotation(std::abs(cosine), std::abs(sine),
                                     node.bounds.width, node.bounds.height);
            // The ancestor's recovery proved this solve; a failure here means
            // the two passes disagreed, which is a defect to surface rather
            // than geometry to invent.
            if (size) {
                box.left = cx + off_x * cosine + off_y * sine -
                           size->first * 0.5;
                box.top = cy - off_x * sine + off_y * cosine -
                          size->second * 0.5;
                box.width = size->first;
                box.height = size->second;
                ++counts.rotation_recovered_children;
            }
        }

        // `transform` is deliberately not carried into the IR, because the box
        // this node is placed by is ALREADY the transformed rectangle. That is
        // true of the box and false of everything inside it: Chrome scales the
        // glyphs along with the box, so a pre-scaled box filled with the
        // untransformed `font-size` draws every run `1 / scale` too wide.
        // Folding the same factor into the type lengths is what puts the two
        // back in one space. A chain that cannot reduce to one positive
        // uniform scale is refused and counted, not approximated.
        const auto type_scale = index.inherited_type_scale(node.node_index);
        if (!type_scale.ok()) {
            ++counts.type_scale_refused;
            lowered.attributes["type_scale_refused"] = type_scale.refused;
        } else if (type_scale.scale != 1.0) {
            ++counts.type_scaled;
        }
        apply_computed_styles(computed, box, lowered.style,
                              is_text ? ComputedStyleScope::text_only
                                      : ComputedStyleScope::box_and_text,
                              type_scale.ok() ? type_scale.scale : 1.0);
        // The same post-transform box holds untransformed border, radius and
        // shadow lengths. Scale them per axis where one factor per axis can
        // carry them; refuse and record the rest.
        if (!is_text && has_scale_variant_paint(lowered.style)) {
            const auto paint_scale = index.inherited_paint_scale(node.node_index);
            const auto applied =
                paint_scale.ok() ? apply_paint_scale(lowered.style, paint_scale.x, paint_scale.y)
                                 : PaintScaleResult{false, "transform"};
            if (applied.scaled)
                ++counts.paint_scaled;
            if (!applied.refused.empty()) {
                ++counts.paint_scale_refused;
                lowered.attributes["paint_scale_refused"] =
                    applied.refused + " under " +
                    (paint_scale.ok() ? "scale(" + format_number(paint_scale.x) + ", " +
                                            format_number(paint_scale.y) + ")"
                                      : paint_scale.refused);
            }
        }
        // The style carrier deliberately drops most transforms because the
        // captured box is already post-transform. A descendant's page-space
        // rect is post-transform too, even when it has no transform of its
        // own, so exclude the entire transformed ancestry from local paint
        // rect adjustment. It is not safe to turn an absolute captured rect
        // back into a local untransformed background/border extent.
        auto rect_ineligible = transformed_ancestry(index, node.node_index);
        if (!rect_ineligible.empty())
            lowered.attributes["browser_box_paint_rect_ineligible"] =
                std::move(rect_ineligible);
        // Written after the computed styles, which deliberately drop
        // `transform` — the box they were handed is post-transform, so the only
        // node entitled to an angle is one whose box was rewritten back to the
        // pre-rotation rectangle above.
        if (rotation)
            lowered.style.transform =
                "rotate(" + format_number(rotation->angle_deg) + "deg)";

        // A run whose FIRST line box starts to the right of its own block is
        // continuing a line an earlier inline sibling began — an inline `<span>`
        // splits one visual paragraph into several sibling runs, and the run
        // after the span resumes mid-line before returning to the left edge.
        // Its `bounds` is the UNION of the lines it shares with those siblings,
        // so no single box describes where its text goes: wrapping inside that
        // union lays the first line on top of the sibling's text, and refusing
        // to wrap freezes it at one line. Both are wrong, in opposite ways.
        const auto line_boxes =
            is_text ? index.text_boxes_for_layout(node.layout_index)
                    : std::vector<CapturedTextBox>{};

        // An `<svg>` whose shapes all lower: the element itself keeps whatever
        // CSS gave its box, and its geometry arrives as vector children below.
        const auto resolved_svg = svg_subtrees.find(node.node_index);
        const bool svg_root = resolved_svg != svg_subtrees.end();
        const SvgSubtree& svg_subtree =
            svg_root ? resolved_svg->second : kNoSvgSubtree;

        PaintClass paint_class = PaintClass::native;

        // The ONE place a node becomes a captured element.
        //
        // TWO conditions reach it — an element whose pixels style cannot
        // describe, and an `<svg>` whose shape tree refused — and everything
        // that is true of BOTH belongs in here rather than in the branch that
        // happened to decide it. A property attached to one branch alone reads
        // as a property of every fallback while silently omitting the other
        // half of them, and the two then disagree with the `element_capture_
        // fallback` tally below, which counts them together.
        const auto capture_fallback = [&](const std::string& reason,
                                          const std::string& detail) {
            paint_class = PaintClass::element_capture_fallback;
            lowered.type = "frame";
            lowered.attributes["capture_fallback_element"] = node.tag_name;
            lowered.attributes["capture_fallback_reason"] = reason;
            if (!detail.empty())
                lowered.attributes["capture_fallback_detail"] = detail;
            // Nothing attaches a raster to a fallback node, and the box it
            // would draw into is the element's BOUNDING box rather than its
            // shape — so every fill, border and shadow the styles carry is
            // stripped here, and the frame emitted really does paint nothing.
            //
            // Leaving them on is not a smaller version of the same hole, it is
            // a different and louder defect: an ADSR envelope built from 3px
            // bars rotated into diagonals painted as three solid rounded
            // blocks, each filling its whole bounding box, while the census
            // beside them called the area unpainted. A `<canvas>` hid this,
            // because a canvas has no fill of its own to leak.
            //
            // Stripping runs for BOTH kinds of fallback, including the ones
            // whose box really is their shape. It costs a `<canvas>` or an
            // `<svg>` the CSS background it could have kept, and buys one
            // invariant worth more than that background: the area recorded
            // below is exactly what the renderer leaves blank, so ranking
            // holes by it is arithmetic rather than an estimate.
            //
            // What stays is what makes the hole FINDABLE: the geometry, the
            // paint order, and the attributes above. Modulation-only
            // properties (opacity, blend mode, filters) stay too — they have
            // nothing left to modulate once the ink is gone, and dropping them
            // would lose the record of what the element was.
            lowered.attributes["unpainted"] = "true";
            lowered.style.background_color.reset();
            lowered.style.background_gradient.reset();
            lowered.style.background_image.reset();
            lowered.style.background_repeat.reset();
            lowered.style.background_position.reset();
            lowered.style.background_size.reset();
            lowered.style.box_shadow.clear();
            lowered.style.border.reset();
            lowered.style.border_width.reset();
            lowered.style.border_color.reset();
            lowered.style.border_style.reset();
            lowered.style.border_top_width.reset();
            lowered.style.border_right_width.reset();
            lowered.style.border_bottom_width.reset();
            lowered.style.border_left_width.reset();
            lowered.style.border_top_color.reset();
            lowered.style.border_right_color.reset();
            lowered.style.border_bottom_color.reset();
            lowered.style.border_left_color.reset();
            // The AREA is what ranks these, and it belongs here for the same
            // reason the rest of this lambda does: it is true of both kinds of
            // fallback. Accumulating it in only one branch leaves the tally
            // disagreeing with the `element_capture_fallback` count beside it —
            // which is exactly what happened, and read as eighteen icons
            // covering no area at all.
            counts.unpainted_fallback_area +=
                node.bounds.width * node.bounds.height;
        };

        if (const auto unsupported_repeat = unsupported_gradient_repeat(lowered.style)) {
            capture_fallback("background-repeat", *unsupported_repeat);
        } else if (svg_root && svg_subtree.drawable()) {
            lowered.type = "frame";
            lowered.attributes["svg_shapes"] =
                std::to_string(svg_subtree.shapes.size());
            ++counts.svg_lowered;
        } else if (svg_root) {
            // An `<svg>` the vector lowering refused. It is still one drawing
            // that owns its subtree, so it falls back to the captured element —
            // carrying WHICH construct refused, because that is the whole
            // can't-draw list for this design in one string.
            capture_fallback("svg-" + std::string(to_string(svg_subtree.refusal)),
                             svg_subtree.refusal_detail);
            ++counts.svg_refused;
            if (svg_subtree.refusal == SvgRefusal::paint_unavailable)
                ++counts.svg_refused_stale_capture;
        } else if (capture_only &&
                   captured_element_assets.count(node.backend_node_id) != 0) {
            paint_class = PaintClass::image_asset;
            const auto& asset = captured_element_assets.at(node.backend_node_id);
            lowered.attributes["captured_element"] = node.tag_name;
            const auto layer = captured_layers.find(asset);
            if (layer == captured_layers.end()) {
                // An element-sized raster: the picture IS the element.
                lowered.type = "image";
                lowered.attributes["asset_ref"] = asset;
                lowered.style.object_fit = "fill";
            } else {
                // A viewport-plane raster, hung inside the element's box.
                lowered.type = "frame";
                lowered.children.push_back(detail::captured_viewport_plane(
                    lowered.name, asset, layer->second, box, computed));
            }
        } else if (capture_only) {
            // WHY it cannot be drawn, because the two reasons have different
            // fixes: an uncaptured `<canvas>` needs a native painter (or a
            // same-frame snapshot in the baked lane), while a rotation is a
            // transform the IR does not carry yet.
            capture_fallback(
                is_capture_only_element(node.tag_name) ? "element" : "transform",
                {});
        } else if (is_text) {
            lowered.type = "text";
            lowered.text_content = node.text;
            // `auto` and `subpixel-antialiased` rasterize alike on macOS, so
            // only `antialiased` is recorded; a capture without the property
            // reads as `auto`.
            if (const auto smoothing = computed.find("-webkit-font-smoothing");
                smoothing != computed.end() && smoothing->second == "antialiased")
                lowered.attributes["font_smoothing"] = "antialiased";
            // Chrome's own line breaking, kept BESIDE the paragraph rather than
            // in place of it. The node stays semantic — full text, one style,
            // one box — and a renderer that finds the basis still holding draws
            // these verbatim, so no disagreement between our advances and
            // Blink's can move a line. One that finds it stale reflows.
            //
            // This matters most where it is least visible: a box sized BY its
            // own text (an auto-width tab label) leaves no slack at all, so any
            // positive epsilon in our advance pushes the last word onto a
            // second line. Re-deriving a break inside a box that the break
            // itself determined is not a metrics problem that can be ground
            // down; the only robust answer is not to re-derive it.
            // Every run with line boxes, INCLUDING single-line ones. A one-box
            // run is not a trivial case to skip — it is the assertion "this
            // text did not break", and it is the one most easily got wrong:
            // an auto-width label's box was sized BY its own text, so it has
            // no slack and any positive epsilon in our advance pushes the last
            // word onto a second line. Caching only multi-line runs would fix
            // the paragraphs and leave every tab label broken.
            if (!line_boxes.empty()) {
                for (const auto& line : line_boxes) {
                    if (line.length <= 0 || line.start < 0) continue;
                    pulp::view::IRTextLineBox cached;
                    cached.left =
                        static_cast<float>(line.bounds.left - box.left);
                    cached.top = static_cast<float>(line.bounds.top - box.top);
                    cached.width = static_cast<float>(line.bounds.width);
                    cached.height = static_cast<float>(line.bounds.height);
                    cached.start = line.start;
                    cached.length = line.length;
                    lowered.text_line_boxes.push_back(cached);
                }
                if (!lowered.text_line_boxes.empty()) {
                    pulp::view::IRTextLayoutBasis basis;
                    basis.width = static_cast<float>(box.width);
                    basis.resolved_face =
                        index.resolved_face_for_layout(node.layout_index);
                    basis.line_metrics = index.line_metrics_for_layout(node.layout_index);
                    if (device_grid && basis.line_metrics && index.line_metrics_capture_verified())
                        lowered.attributes["browser_text_metrics_dpr"] =
                            std::to_string(device_scale);
                    // Boxes without the face they were broken against are
                    // boxes the renderer will refuse, so this run reflows and
                    // any mid-line resume it needed is lost. Counted here
                    // rather than inferred later, because by the time it shows
                    // up it looks like a text-layout bug rather than a capture
                    // that is missing a field.
                    if (basis.resolved_face.empty())
                        ++counts.text_line_boxes_without_face;
                    lowered.text_layout_basis = std::move(basis);
                }
            }
        } else if (node.tag_name == "img") {
            paint_class = PaintClass::image_asset;
            lowered.type = "image";
            const auto src = index.attribute(node.node_index, "src");
            if (!src.empty()) lowered.attributes["src"] = src;
        } else if (references_asset(lowered.style)) {
            paint_class = PaintClass::image_asset;
            lowered.type = "frame";
        } else {
            lowered.type = "frame";
        }

        // Geometry is stamped when the tree is assembled, because a node's
        // offsets are relative to WHERE IT LANDS. What is fixed here is that
        // Chrome's solved box is the placement authority and no computed
        // declaration may move it — its sub-pixel values are Blink's 1/64px
        // layout grid arriving as data, consumed verbatim, never rounded.
        lowered.style.position = "absolute";
        // `overflow` is NOT carried onto a lowered node. A renderer applies it
        // to whatever the node's children turn out to be, which makes DOM
        // parentage the clip authority — and DOM parentage is not the chain CSS
        // clips along. The per-node clip rectangle resolved below is the
        // authority instead; leaving `overflow` here too would re-impose the
        // parentage clip underneath it and clip an escaping node twice.
        lowered.style.overflow.reset();

        lowered.attributes["paint_class"] =
            std::string(to_string(paint_class));
        lowered.attributes["paint_order"] = std::to_string(node.paint_order);
        lowered.attributes["source_tag"] = node.tag_name;
        // Preserve the same Chromium identity used by semantic-report.json.
        // Geometry/style lowering and interaction discovery are independent
        // passes over one frozen DOMSnapshot; carrying this key into DesignIR
        // lets a native behavior layer bind to the exact painted node instead
        // of guessing from duplicate text, approximate bounds, or tree order.
        if (node.backend_node_id > 0)
            lowered.attributes["backend_node_id"] =
                std::to_string(node.backend_node_id);
        // Author identity travels with the node, not only inside its anchor:
        // `pulp_key` is the sibling key the anchor segment was built from (or
        // refused for a collision), and `pulp_id` is the page-wide source id
        // the materialized-runtime lane keys its ids map on.
        if (!generated_text) {
            if (auto key = declared_key(index, node.node_index); !key.empty())
                lowered.attributes["pulp_key"] = std::move(key);
            if (index.node_type_of(node.node_index) == kElementNode) {
                if (auto id = index.attribute(node.node_index, "data-pulp-id"); !id.empty())
                    lowered.attributes["pulp_id"] = std::move(id);
            }
        }
        lowered.stable_anchor_id = anchor_path(index, identity, node.node_index);
        if (generated_text) {
            // The pseudo's box already claims the path that names the pseudo,
            // so its runs need a segment of their own or every run of one
            // pseudo shares an anchor and a stored edit lands on whichever the
            // walk reached first. `#text[k]` is the segment a real text child
            // would carry, which also keeps the pseudo selectable by prefix.
            *lowered.stable_anchor_id +=
                "/#text[" +
                std::to_string(generated_runs[node.node_index]++) + "]";
        }
        // NOT `path`: that name is already owned by `AnchorStrategy::path`,
        // which is `Type[idx]` over the IR's own node types with no prefix. A
        // consumer re-deriving one of those against an anchor built here would
        // compute `frame[0]/frame[0]` and match nothing.
        lowered.anchor_strategy = "capture-path";
        // A captured element's raster plane is addressed under the element
        // it paints, so an edit to the canvas finds its pixels with it.
        for (auto& child : lowered.children) {
            if (!child.attributes.count("captured_layer"))
                continue;
            child.stable_anchor_id = *lowered.stable_anchor_id + "/layer[0]";
            child.anchor_strategy = "capture-path";
        }

        switch (paint_class) {
            case PaintClass::native: ++counts.native; break;
            case PaintClass::image_asset: ++counts.image_asset; break;
            case PaintClass::element_capture_fallback:
                ++counts.element_capture_fallback;
                break;
        }
        if (is_text) ++counts.text;
        ++counts.lowered;

        LoweredNode slot;
        // A pseudo-element occupies several slots — its box and each of its
        // generated runs. The FIRST is the one parentage should resolve to:
        // it is the box, and the runs belong inside it. `emplace` keeps it;
        // `operator[]` would leave the map pointing at the last run.
        const auto claim =
            node_to_slot.emplace(node.node_index,
                                 static_cast<int>(slots.size()));
        if (generated_text && !claim.second)
            slot.owner_slot = claim.first->second;
        slot.node = std::move(lowered);
        slot.node_index = node.node_index;
        slot.paint_order = node.paint_order;
        slot.box = box;
        slot.page_box = node.bounds;
        // True of a node inside a recovered rotation too: the renderer applies
        // a stored clip inside the node's own canvas, which the ancestor's
        // `rotate()` has already turned out of page space.
        slot.rotated = rotation.has_value() || frame_rotation != nullptr;
        const int control_slot = static_cast<int>(slots.size());
        const auto control_anchor = slot.node.stable_anchor_id;
        slots.push_back(std::move(slot));

        if (node.node_type == kElementNode && !is_text) {
            const auto appearance = computed.find("appearance");
            const auto tag = node.tag_name;
            if (appearance != computed.end() && appearance->second != "none" &&
                (tag == "input" || tag == "button" || tag == "select" || tag == "textarea" ||
                 tag == "meter" || tag == "progress")) {
                // Computed appearance stays `auto` on a control whose author
                // box styling made Chromium paint it from CSS, so it is the
                // capture's verdict that says whether the theme painted.
                const auto theme = index.control_theme(node.node_index);
                auto& attributes = slots.back().node.attributes;
                attributes["native_appearance"] = appearance->second;
                attributes["native_theme"] = theme.empty() ? "unresolved" : theme;
                if (theme == "native") {
                    ++counts.native_appearance_controls;
                    if (detail::record_ua_control_state(index, node.node_index, tag, computed,
                                                        attributes))
                        detail::drop_theme_replaced_box_paint(slots.back().node.style);
                }
            }
        }

        // The string a control draws from its own state, as a text run owned
        // by the control. A rotated control is left alone: the content box is
        // derived from page-space lengths that the rotated frame no longer
        // shares.
        if (node.node_type == kElementNode && !is_text && paint_class == PaintClass::native &&
            !slots.back().rotated) {
            if (auto value = control_value_text(index, node.node_index, box, computed)) {
                IRNode text_node;
                text_node.type = "text";
                text_node.name = "#control-value";
                text_node.text_content = value->text;
                apply_computed_styles(computed, value->content_box, text_node.style,
                                      ComputedStyleScope::text_only,
                                      type_scale.ok() ? type_scale.scale : 1.0);
                // One line, never wrapped: a single-line field scrolls its
                // value rather than breaking it.
                text_node.style.white_space = "nowrap";
                text_node.style.vertical_align = "middle";
                text_node.style.position = "absolute";
                text_node.attributes["paint_class"] = std::string(to_string(PaintClass::native));
                text_node.attributes["paint_order"] = std::to_string(node.paint_order);
                text_node.attributes["source_tag"] = "#control-value";
                text_node.attributes["control_value_of"] = node.tag_name;
                if (control_anchor)
                    text_node.stable_anchor_id = *control_anchor + "/#control-value[0]";
                text_node.anchor_strategy = "capture-path";
                ++counts.native;
                ++counts.lowered;
                ++counts.text;
                ++counts.control_value_text;
                LoweredNode value_slot;
                value_slot.node = std::move(text_node);
                value_slot.node_index = node.node_index;
                value_slot.owner_slot = control_slot;
                value_slot.paint_order = node.paint_order;
                value_slot.box = value->content_box;
                value_slot.page_box = value->content_box;
                slots.push_back(std::move(value_slot));
            }
        }

        // One vector node per shape, immediately after the `<svg>` that owns
        // them, in document order — which for a shape tree IS paint order, and
        // which the slot order already encodes.
        //
        // Every shape gets the `<svg>` element's OWN box, not the shape's. The
        // shapes share one user-coordinate space (the root `viewBox`), so
        // giving each its own box would rescale each path by a different factor
        // and scatter the icon; carrying the same box and the same viewBox on
        // all of them reproduces the single transform SVG defines. It is the
        // one place a lowered node's geometry is deliberately not the box
        // Chrome solved for that node.
        for (const auto& shape : svg_subtree.shapes) {
            IRNode vector_node;
            vector_node.type = "path";
            vector_node.name = describe(index, shape.node_index);
            vector_node.attributes["path_data"] = shape.path_data;
            if (svg_subtree.viewbox_width > 0.0 &&
                svg_subtree.viewbox_height > 0.0) {
                vector_node.attributes["svg_viewbox"] =
                    "0 0 " + format_number(svg_subtree.viewbox_width) + " " +
                    format_number(svg_subtree.viewbox_height);
                // Only ever written beside a viewBox, and only for the
                // non-default mapping. Without a viewBox the shapes are
                // already in CSS pixels and there is no aspect to preserve, so
                // an attribute there would describe a transform nobody applies.
                if (svg_subtree.stretch_to_box) {
                    vector_node.attributes["svg_preserve_aspect_ratio"] =
                        "none";
                }
            }
            // Both paints are ALWAYS stated, `none` included. SVG's own
            // default fill is opaque black and the renderer's default matches
            // it, so omitting the fill on a stroke-only icon does not leave it
            // unfilled — it fills the outline solid black, which is how a
            // waveform becomes a blob.
            vector_node.attributes["svg_fill"] = shape.fill.value_or("none");
            if (shape.even_odd_fill)
                vector_node.attributes["svg_fill_rule"] = "evenodd";
            vector_node.attributes["svg_stroke"] =
                shape.stroke.value_or("none");
            if (shape.stroke) {
                vector_node.attributes["svg_stroke_width"] =
                    format_number(shape.stroke_width);
                // Cap and join are stated even at their SVG initial values,
                // for the same reason as the paints: the renderer's defaults
                // are a 2D canvas's, and its miter limit (10) is not SVG's (4).
                vector_node.attributes["svg_stroke_linecap"] = shape.stroke_linecap;
                vector_node.attributes["svg_stroke_linejoin"] = shape.stroke_linejoin;
                if (shape.stroke_linejoin == "miter") {
                    vector_node.attributes["svg_stroke_miterlimit"] =
                        format_number(shape.stroke_miterlimit);
                }
                if (shape.stroke_dashoffset != 0.0) {
                    vector_node.attributes["svg_stroke_dashoffset"] =
                        format_number(shape.stroke_dashoffset);
                }
            }
            if (shape.path_length) {
                vector_node.attributes["svg_path_length"] = format_number(*shape.path_length);
            }
            vector_node.style.position = "absolute";
            vector_node.attributes["paint_class"] =
                std::string(to_string(PaintClass::native));
            vector_node.attributes["paint_order"] =
                std::to_string(node.paint_order);
            vector_node.attributes["source_tag"] = shape.tag;
            // The same Chromium identity every other lowered node carries, so
            // a shape binds to the DOM element it draws rather than only to a
            // path that renumbers when a sibling shape is added.
            if (const int backend = index.backend_node_id_of(shape.node_index); backend > 0)
                vector_node.attributes["backend_node_id"] = std::to_string(backend);
            vector_node.stable_anchor_id = anchor_path(index, identity, shape.node_index);
            vector_node.anchor_strategy = "capture-path";

            ++counts.native;
            ++counts.lowered;
            ++counts.svg_shapes;
            node_to_slot[shape.node_index] = static_cast<int>(slots.size());
            LoweredNode shape_slot;
            shape_slot.node = std::move(vector_node);
            shape_slot.node_index = shape.node_index;
            shape_slot.paint_order = node.paint_order;
            shape_slot.box = box;
            shape_slot.page_box = box;
            slots.push_back(std::move(shape_slot));
        }
    }

    // ── Parentage ───────────────────────────────────────────────────────────
    // The nearest EMITTED DOM ancestor, so a skipped wrapper (a zero-area box,
    // a collapsed whitespace run) elides rather than orphaning its subtree.
    for (size_t i = 0; i < slots.size(); ++i) {
        int parent = slots[i].owner_slot;
        if (parent < 0)
            walk_ancestry(index, index.parent_of(slots[i].node_index),
                          [&](int walk) {
                              const auto found = node_to_slot.find(walk);
                              if (found == node_to_slot.end()) return true;
                              parent = found->second;
                              return false;
                          });
        // A node that reaches itself is a `parentIndex` cycle, not parentage.
        // Left alone it becomes its own child, and materializing the tree then
        // recurses until the stack is gone.
        if (parent == static_cast<int>(i)) parent = -1;
        slots[i].dom_parent_slot = parent;
    }

    // Hoisting reads the whole parentage map, so it cannot share the pass that
    // builds it: the ancestor a node needs to skip past may paint LATER than
    // the node itself, which is exactly the case being handled, and its own
    // parent would still be unresolved.
    for (size_t i = 0; i < slots.size(); ++i) {
        int parent = slots[i].dom_parent_slot;
        // A nested painter draws a parent's own box before any descendant, so
        // a child that Chrome painted FIRST cannot be expressed in place. Walk
        // out until it can be, and say so — never reorder it quietly. Slots are
        // in paint order, so "paints first" is simply the lower slot index, and
        // each step moves to a strict DOM ancestor so the walk terminates.
        const bool hoisted = parent > static_cast<int>(i);
        // Each step moves to a strict DOM ancestor, so this terminates on any
        // well-formed document; the slot count bounds it on a malformed one,
        // where the parentage above can have been cut short mid-cycle.
        for (size_t step = 0;
             parent > static_cast<int>(i) && step < slots.size(); ++step)
            parent = slots[static_cast<size_t>(parent)].dom_parent_slot;
        if (parent > static_cast<int>(i)) parent = -1;
        // A longer parent cycle can return to this slot after passing through
        // a later slot. Detach the current member before child lists are built;
        // later members in the cycle then attach to this new root instead of
        // leaving the whole cycle unreachable from the emitted tree.
        if (parent == static_cast<int>(i)) parent = -1;
        slots[i].parent_slot = parent;
        if (!hoisted) continue;
        ++counts.hoisted_escapes;
        slots[i].node.attributes["paint_order_hoisted"] = "1";
        slots[i].node.attributes["hoisted_from"] =
            slots[static_cast<size_t>(slots[i].dom_parent_slot)]
                .node.stable_anchor_id.value_or("");
    }

    // Where a browser would actually clip each node, resolved from the
    // snapshot alone.
    CssClipChain css_chain(index);

    // Snap once in the browser's paint space, then express that same edge
    // both on the page (for overflow clips) and in the panel (for box ink).
    // A crop moves the panel origin without changing Chrome's pixel grid.
    // Preserve the panel-local CSS rounding of pre-device-scale captures.
    // floor(x + 0.5) rounds negative ties toward positive infinity in both.
    struct PaintEdge {
        double page_css;
        double panel_px;
    };
    const auto paint_edge = [device_grid, device_scale](double edge, double shift) -> PaintEdge {
        if (device_grid) {
            const double px = std::floor(edge * device_scale + 0.5);
            return {px / device_scale, px + shift * device_scale};
        }
        const double css = std::floor(edge + shift + 0.5);
        return {css - shift, css == 0.0 ? 0.0 : css * device_scale};
    };
    const auto paint_page_rect = [&](const ClipRect& input) {
        if (!has_scale)
            return input;
        ClipRect output = input;
        output.left = paint_edge(input.left, dx).page_css;
        output.top = paint_edge(input.top, dy).page_css;
        output.right = paint_edge(input.right, dx).page_css;
        output.bottom = paint_edge(input.bottom, dy).page_css;
        return output;
    };

    // A snapped box is safe only while every compositing layer between it and
    // the panel uses the same paint rectangle. Masks, filters, blends and
    // backdrop filters define their coordinate space from the logical border
    // box; snapping a descendant underneath one of them would put the ink on
    // a different edge than the layer that clips it. Plain opacity is the one
    // layer whose native materializer consumes the captured paint rectangle.
    const auto has_logical_compositing_layer = [](const IRNode& node) {
        const auto set_and_not = [](const std::optional<std::string>& value,
                                    std::string_view none) {
            return value && !value->empty() && *value != none;
        };
        const auto& style = node.style;
        return set_and_not(style.mask_image, "none") ||
               set_and_not(style.filter, "none") ||
               set_and_not(style.backdrop_filter, "none") ||
               set_and_not(style.mix_blend_mode, "normal") ||
               (style.opacity && *style.opacity < 1.0f &&
                (set_and_not(style.mask_image, "none") ||
                 set_and_not(style.filter, "none") ||
                 set_and_not(style.backdrop_filter, "none") ||
                 set_and_not(style.mix_blend_mode, "normal")));
    };
    std::vector<bool> paint_snap_allowed(slots.size(), true);
    for (size_t i = 0; i < slots.size(); ++i) {
        for (int ancestor = static_cast<int>(i), step = 0;
             ancestor >= 0 && static_cast<size_t>(ancestor) < slots.size() &&
             static_cast<size_t>(step) < slots.size();
             ancestor = slots[static_cast<size_t>(ancestor)].dom_parent_slot, ++step) {
            if (has_logical_compositing_layer(slots[static_cast<size_t>(ancestor)].node)) {
                paint_snap_allowed[i] = false;
                break;
            }
        }
    }

    // This is the exact eligibility predicate used by record_paint_rect below.
    // The containment audit and renderer must agree on whether a box has a
    // captured paint rectangle. Transformed boxes and descendants of logical
    // compositing ancestors retain their fractional geometry.
    const auto paint_rect_eligible = [&](size_t slot) {
        const auto& node = slots[slot].node;
        return has_scale && paint_snap_allowed[slot] &&
               !node.attributes.contains("browser_box_paint_rect_ineligible") &&
               !(node.style.transform && !node.style.transform->empty() &&
                 *node.style.transform != "none");
    };

    // ── The clip each node carries ──────────────────────────────────────────
    // Stored ON the node, relative to the node, so it travels with the node
    // instead of with its position in the tree. That is what makes hoisting
    // safe: a node regrafted onto a new ancestor keeps the clip CSS gives it,
    // and a node nested under an ancestor CSS does not clip is not clipped by
    // being there. The renderer applies it to the node's own ink only —
    // descendants carry their own, resolved the same way — so the rectangle
    // never has to be monotone down the tree, which is exactly the constraint
    // an inherited clip could not satisfy.
    std::vector<CssClipChain::Result> css_clip(slots.size());
    for (size_t i = 0; i < slots.size(); ++i) {
        css_clip[i] = css_chain.resolve(slots[i].node_index);
        if (!css_clip[i].clipped) continue;
        // The clipper's own background and border are painted on the snapped
        // edge rectangle (see `record_paint_rect`), and Chromium clips its
        // overflow on that same rectangle. Snapping the clip edges the same
        // way keeps a clipped child's rounded corners and last row on the
        // pixels where the clipper itself is drawn; an unsnapped clip at a
        // half-pixel offset lands one device row away from its own track.
        // Snapped here, before the clip is judged or stored, so the fidelity
        // audit in `place()` compares the same rectangle the node carries.
        // A clipper whose box paint is not snapped (a transformed clipper or
        // one inside a transformed ancestor) leaves its clip unsnapped too.
        if (has_scale && !slots[i].rotated && css_clip[i].clippers_snap) {
            auto& clip = css_clip[i].rect;
            clip.left = paint_edge(clip.left, dx).page_css;
            clip.top = paint_edge(clip.top, dy).page_css;
            clip.right = paint_edge(clip.right, dx).page_css;
            clip.bottom = paint_edge(clip.bottom, dy).page_css;
        }
        // The PAGE footprint, which for a recovered rotation is not the box the
        // node carries. A clip is a page-space rectangle; comparing it against
        // a rectangle written in the node's own turned frame compares two
        // different spaces and gets both the skip and the geometry wrong.
        const auto& box = slots[i].page_box;
        // A clip that already holds everything the node draws is a rectangle
        // the renderer would install once a frame to change nothing. Skipped —
        // but only for a node whose ink IS its box: a shadow or a blur paints
        // outside the border box, and CSS clips that overspill too.
        const bool draws_outside_box =
            !slots[i].node.style.box_shadow.empty() ||
            slots[i].node.style.filter.has_value();
        // A rounded clip still cuts a node that sits inside the rectangle but
        // reaches into a corner — which is exactly the card whose media area
        // fills the full width and must lose its top two corners to the card.
        if (!draws_outside_box && contains(css_clip[i].rect, rect_of(box)) &&
            !intrudes_on_rounded_corner(css_clip[i].rect, rect_of(box)))
            continue;
        // A rotated node's clip is UNWRITABLE, not merely awkward. The renderer
        // applies `clip_rect` inside the node's own transform, so a rectangle
        // stored on a node that rotates gets rotated too — and a clip meant to
        // trim a bar's shadow at the panel edge instead cuts the bar itself off
        // partway along its length, which looks like a line that stops early.
        // Leaving it off keeps the shape; `place()` books the loss below, in
        // the one branch that already owns "this clip could not be written".
        if (slots[i].rotated) continue;
        pulp::view::IRStyle::ClipRect rect{};
        rect.x = static_cast<float>(css_clip[i].rect.left - box.left);
        rect.y = static_cast<float>(css_clip[i].rect.top - box.top);
        // Two clippers that do not overlap leave nothing, which IS the answer —
        // the node draws no pixels. Held at zero rather than passed on as a
        // negative extent, which a canvas clip is not defined for.
        rect.width = static_cast<float>(std::max(
            0.0, css_clip[i].rect.right - css_clip[i].rect.left));
        rect.height = static_cast<float>(std::max(
            0.0, css_clip[i].rect.bottom - css_clip[i].rect.top));
        rect.radius_tl = static_cast<float>(css_clip[i].rect.radius_tl);
        rect.radius_tr = static_cast<float>(css_clip[i].rect.radius_tr);
        rect.radius_br = static_cast<float>(css_clip[i].rect.radius_br);
        rect.radius_bl = static_cast<float>(css_clip[i].rect.radius_bl);
        slots[i].node.style.clip_rect = rect;
    }

    // Whether each node puts anything on the canvas, settled while `node` is
    // still readable. A node that draws no ink cannot occlude what it is
    // reordered above — a bare positioning `div` overlapping a painted sibling
    // is an empty rectangle in front of it, not a fidelity loss.
    for (auto& slot : slots) {
        const auto& s = slot.node.style;
        slot.paints_ink = (s.background_color && *s.background_color != "transparent" &&
                           *s.background_color != "rgba(0, 0, 0, 0)") ||
                          (s.background_image && *s.background_image != "none") ||
                          !s.box_shadow.empty() || (s.border_width && *s.border_width > 0.0f) ||
                          !slot.node.text_content.empty() || slot.node.type == "image" ||
                          slot.node.attributes.count("captured_element") != 0 ||
                          slot.node.type == "vector" || slot.node.type == "text" ||
                          slot.node.type == "path" || has_side_border(s);
        slot.interactive = takes_input(index, slot.node_index, slot.node);
        const auto set_and_not = [](const std::optional<std::string>& value,
                                    std::string_view none) {
            return value && !value->empty() && *value != none;
        };
        slot.reorderable =
            !slot.paints_ink && !slot.interactive && !slot.rotated &&
            !set_and_not(s.clip_path, "none") && !set_and_not(s.mask_image, "none") &&
            !(s.opacity && *s.opacity < 1.0f) && !set_and_not(s.mix_blend_mode, "normal") &&
            !set_and_not(s.filter, "none") && !set_and_not(s.backdrop_filter, "none") &&
            !set_and_not(s.transform, "none");
        // A lowered node carries neither `overflow` (its descendants carry the
        // clip it imposes, see above) nor `transform` (only a recovered
        // rotation) nor `isolation`, so all three are read from the node's
        // computed style.
        if (slot.reorderable && transformed_ancestry(index, slot.node_index) == "transform")
            slot.reorderable = false;
        if (slot.reorderable) {
            const auto computed = index.styles_for_node(slot.node_index);
            const auto value_is = [&](const char* name, std::string_view value) {
                const auto it = computed.find(name);
                return it != computed.end() && it->second == value;
            };
            const auto clips = [&](const char* name) {
                const auto it = computed.find(name);
                return it != computed.end() && !it->second.empty() && it->second != "visible";
            };
            if (value_is("isolation", "isolate") || clips("overflow") || clips("overflow-x") ||
                clips("overflow-y"))
                slot.reorderable = false;
        }
    }

    // Children in slot order, which IS Chrome's paint order among siblings.
    std::vector<int> root_slots;
    for (size_t i = 0; i < slots.size(); ++i) {
        const int parent = slots[i].parent_slot;
        if (parent < 0) {
            root_slots.push_back(static_cast<int>(i));
        } else {
            slots[static_cast<size_t>(parent)].children.push_back(
                static_cast<int>(i));
        }
    }

    // ── Siblings in the order their ink lands ───────────────────────────────
    // Chrome's paint order numbers a node by when its OWN box paints, and a
    // box that paints nothing still holds a number. Ordering siblings by that
    // number put Spectr's inkless `div#root` (paint 2) ahead of the full-panel
    // `body::before` behind it (paint 3), so the nested painter drew the
    // backdrop over every one of #root's descendants (4 and on) and the whole
    // panel had to be flattened. A node that draws nothing changes no pixel
    // wherever it sits, so a reorderable one takes the earliest position at
    // which its subtree draws. A node that takes input, clips, composites or
    // transforms keeps its own number, and the audit below still judges the
    // result; anything this cannot express falls back to the flat emission.
    {
        std::vector<int> key(slots.size(), -1);
        const auto ink_key = [&](auto&& self, int slot) -> int {
            auto& memo = key[static_cast<size_t>(slot)];
            if (memo >= 0)
                return memo;
            memo = slot; // a malformed cycle reads as "stays put"
            const auto& entry = slots[static_cast<size_t>(slot)];
            if (!entry.reorderable)
                return memo;
            int earliest = -1;
            for (const int child : entry.children) {
                const int child_key = self(self, child);
                if (earliest < 0 || child_key < earliest)
                    earliest = child_key;
            }
            if (earliest >= 0)
                memo = earliest;
            return memo;
        };
        const auto by_ink = [&](std::vector<int>& list) {
            std::stable_sort(list.begin(), list.end(), [&](int a, int b) {
                return ink_key(ink_key, a) < ink_key(ink_key, b);
            });
        };
        for (auto& slot : slots)
            by_ink(slot.children);
        by_ink(root_slots);
    }

    // ── Materialize ─────────────────────────────────────────────────────────
    // Recursive over slot indices rather than over IRNode references: appending
    // to a parent's `children` vector reallocates it, so any pointer taken into
    // it beforehand is dangling by the time the next child arrives.
    //
    // `frame_left`/`frame_top` are the parent's own page origin. The IR root's
    // origin is the crop shift, so a root child's relative box is its page box
    // plus `dx`/`dy` — unchanged from the flat lowering — and every deeper
    // child subtracts one more solved box. The sums therefore telescope back to
    // Chrome's absolute box exactly.
    //
    // The clip audit rides along here, because this is where the ARTIFACT
    // exists: the rectangle a consumer will read off the node, composed with
    // the clips its emitted ancestors impose, against the page coordinates the
    // offsets telescope back to. Deriving the emitted side from the model that
    // produced it would agree with itself by construction; reading it back is
    // what makes a rectangle written in the wrong space, dropped, or silently
    // re-inherited from a parent's `overflow` show up as a number.
    const auto overflow_clip_of = [](const IRNode& node, double left,
                                     double top) {
        ClipRect clip;
        if (!node.style.overflow) return clip;
        const auto& value = *node.style.overflow;
        if (value.empty() || value == "visible") return clip;
        // A clip needs a box. A node that says it clips but never says how big
        // it is would otherwise clip to a point and read as every descendant
        // being over-clipped — a counter storm from a missing field.
        if (!node.style.width || !node.style.height) return clip;
        clip.left = left;
        clip.top = top;
        clip.right = left + *node.style.width;
        clip.bottom = top + *node.style.height;
        return clip;
    };

    // The panel frame's own clip. The caller sizes the frame to the crop it
    // asked for, so this is the window every lowered node is drawn through.
    const ClipRect root_clip = overflow_clip_of(root, -dx, -dy);

    // Leave layout and hit testing fractional. Only background and border
    // paint use these edges. A transformed box was measured after the
    // transform and cannot supply a local paint adjustment.
    const auto record_paint_rect = [&](IRNode& node, const CapturedBox& box, int slot) {
        if (!paint_rect_eligible(static_cast<size_t>(slot)))
            return;
        node.attributes["browser_box_paint_left_px"] =
            std::to_string(paint_edge(box.left, dx).panel_px);
        node.attributes["browser_box_paint_top_px"] =
            std::to_string(paint_edge(box.top, dy).panel_px);
        node.attributes["browser_box_paint_right_px"] =
            std::to_string(paint_edge(box.left + box.width, dx).panel_px);
        node.attributes["browser_box_paint_bottom_px"] =
            std::to_string(paint_edge(box.top + box.height, dy).panel_px);
        node.attributes["browser_box_paint_dpr"] = std::to_string(device_scale);
    };

    // A baked browser panel is a paint artifact, not a DOM runtime. Chromium's
    // paint order can interleave nodes from separate DOM subtrees (pseudo
    // elements and canvas overlays do this routinely), which no nested View
    // tree can express without repainting an ancestor after one of its own
    // descendants. For the native-panel lane, emit the solved paint list
    // directly under the root. Every node already carries absolute browser
    // geometry and its resolved CSS clip, so flattening loses no placement or
    // clipping information and makes sibling order exactly Chromium's order.
    // The hierarchical form remains the default for callers that need source
    // ancestry rather than a pixel-faithful baked panel.
    //
    // The one structure the flat list keeps is a group that COMPOSITES as one
    // layer: `opacity < 1`, `mix-blend-mode`, `filter`, `backdrop-filter` or a
    // mask applies to the element's whole rendering, descendants included, so
    // hung off the root its descendants would paint at full strength beside an
    // empty translucent box. Pushing the alpha down into each descendant is no
    // substitute wherever they overlap: a button's label over its own fill
    // blends twice and comes out lighter than the browser's. Each of those
    // properties starts a stacking context, so the group's descendants are one
    // contiguous run of Chromium's paint list, and nesting them under the group
    // reorders nothing. A group that cannot be nested exactly stays flat and
    // says why in `isolating_group_refused`.
    if (flatten_to_paint_order) {
        const auto set_and_not = [](const std::optional<std::string>& value,
                                    std::string_view none) {
            return value && !value->empty() && *value != none;
        };
        const auto composites_as_group = [&](const IRNode& node) {
            const auto& s = node.style;
            return (s.opacity && *s.opacity < 1.0f) || set_and_not(s.mix_blend_mode, "normal") ||
                   set_and_not(s.filter, "none") || set_and_not(s.backdrop_filter, "none") ||
                   set_and_not(s.mask_image, "none");
        };

        // Every emitted descendant of each group root, ascending. Slots are
        // pushed in index order, so each list is already sorted.
        std::vector<std::vector<int>> members(slots.size());
        std::vector<bool> isolating(slots.size(), false);
        for (size_t i = 0; i < slots.size(); ++i)
            isolating[i] = composites_as_group(slots[i].node);
        for (size_t i = 0; i < slots.size(); ++i) {
            int ancestor = slots[i].dom_parent_slot;
            // Bounded by the slot count: a malformed `parentIndex` cycle must
            // not spin here any more than it may in the parentage pass.
            for (size_t step = 0; ancestor >= 0 && step < slots.size(); ++step) {
                if (isolating[static_cast<size_t>(ancestor)])
                    members[static_cast<size_t>(ancestor)].push_back(static_cast<int>(i));
                ancestor = slots[static_cast<size_t>(ancestor)].dom_parent_slot;
            }
        }

        // Why a group root cannot carry its descendants as one layer, or empty
        // when it can. Each reason is a case where the nested tree would draw
        // something the browser did not.
        const auto refusal = [&](size_t group) -> std::string {
            const auto& owner = slots[group];
            const auto& list = members[group];
            // A nested child is drawn inside its parent's transform, and its
            // box is already the post-transform page box.
            if (owner.rotated || set_and_not(owner.node.style.transform, "none"))
                return "transform";
            // Slots are in paint order. Contiguity means nothing outside the
            // group paints between the root and its last descendant, which a
            // stacking context guarantees and a captured raster can break.
            if (list.front() < static_cast<int>(group) ||
                list.back() - static_cast<int>(group) != static_cast<int>(list.size()))
                return "interleaved-paint-order";
            // The renderer's group layer is bounded by the root's box, so a
            // descendant reaching past it would lose that ink. Plain opacity
            // is the one compositing path whose native materializer uses the
            // captured device-grid paint rectangle. Masks, filters, blend,
            // backdrop-filter and custom effects retain their logical layer
            // bounds because those APIs use the layer rect as their coordinate
            // space. Keeping this predicate identical to View's
            // `captured_opacity_layer` avoids fixing opacity by changing mask
            // geometry or filter extent.
            const auto& owner_style = owner.node.style;
            const bool plain_opacity_layer =
                paint_rect_eligible(group) && owner_style.opacity &&
                *owner_style.opacity < 1.0f &&
                !set_and_not(owner_style.mix_blend_mode, "normal") &&
                !set_and_not(owner_style.filter, "none") &&
                !set_and_not(owner_style.backdrop_filter, "none") &&
                !set_and_not(owner_style.mask_image, "none") &&
                !set_and_not(owner_style.transform, "none") &&
                !owner.node.attributes.contains("browser_box_paint_rect_ineligible");
            const ClipRect layer = plain_opacity_layer ? paint_page_rect(rect_of(owner.page_box))
                                                       : rect_of(owner.page_box);
            const bool root_clips = owner.node.style.overflow &&
                                    !owner.node.style.overflow->empty() &&
                                    *owner.node.style.overflow != "visible";
            const ClipRect overflow = css_chain.overflow_box(owner.node_index);
            for (const int member : list) {
                const auto& entry = slots[static_cast<size_t>(member)];
                const auto& css = css_clip[static_cast<size_t>(member)];
                const bool spills =
                    !entry.node.style.box_shadow.empty() || entry.node.style.filter.has_value();
                // The refusal check must use the same page-space artifact the
                // renderer will paint. A device-grid child can retain
                // fractional layout bounds while its box ink starts on the
                // snapped edge; comparing that raw box with a snapped plain
                // opacity layer spuriously ejects the whole group to the flat
                // path and loses the group alpha.
                ClipRect ink = (plain_opacity_layer &&
                                paint_rect_eligible(static_cast<size_t>(member)))
                                   ? paint_page_rect(rect_of(entry.page_box))
                                   : rect_of(entry.page_box);
                if (css.clipped)
                    ink = spills ? css.rect : intersect(ink, css.rect);
                else if (spills)
                    return "descendant-ink-outside-group";
                if (!contains(layer, ink))
                    return "descendant-ink-outside-group";
                // Nested, the root's `overflow` clips the descendant too. That
                // is harmless only where it would cut nothing.
                if (root_clips && (!contains(overflow, ink) ||
                                   (!css.clipped && intrudes_on_rounded_corner(overflow, ink))))
                    return "descendant-escapes-group-clip";
            }
            return {};
        };

        std::vector<bool> nests(slots.size(), false);
        for (size_t i = 0; i < slots.size(); ++i) {
            if (!isolating[i] || members[i].empty())
                continue;
            auto reason = refusal(i);
            if (reason.empty()) {
                nests[i] = true;
                ++counts.isolating_groups_nested;
            } else {
                ++counts.isolating_groups_refused;
                slots[i].node.attributes["isolating_group_refused"] = std::move(reason);
            }
        }

        // Each slot hangs off its nearest nesting group, or the root.
        std::vector<std::vector<int>> group_children(slots.size());
        std::vector<int> top_level;
        for (size_t i = 0; i < slots.size(); ++i) {
            int group = slots[i].dom_parent_slot;
            for (size_t step = 0; group >= 0 && step < slots.size(); ++step) {
                if (nests[static_cast<size_t>(group)])
                    break;
                group = slots[static_cast<size_t>(group)].dom_parent_slot;
            }
            if (group >= 0 && nests[static_cast<size_t>(group)])
                group_children[static_cast<size_t>(group)].push_back(static_cast<int>(i));
            else
                top_level.push_back(static_cast<int>(i));
        }

        // Same offset arithmetic as the nested emission below: a root child
        // is its page box plus the crop shift, and a group's child is placed
        // against the group's padding box.
        const auto emit = [&](auto&& self, int slot, double frame_left, double frame_top, int depth,
                              int z, IRNode& parent) -> void {
            auto& entry = slots[static_cast<size_t>(slot)];
            record_paint_rect(entry.node, entry.box, slot);
            entry.node.style.left = static_cast<float>(entry.box.left - frame_left);
            entry.node.style.top = static_cast<float>(entry.box.top - frame_top);
            entry.node.style.width = static_cast<float>(entry.box.width);
            entry.node.style.height = static_cast<float>(entry.box.height);
            entry.node.style.z_index = z;
            counts.max_depth = std::max(counts.max_depth, depth);
            const auto border = [](const std::optional<float>& side,
                                   const std::optional<float>& uniform) {
                if (side)
                    return static_cast<double>(std::max(0.0f, *side));
                if (uniform)
                    return static_cast<double>(std::max(0.0f, *uniform));
                return 0.0;
            };
            const double child_left = entry.box.left + border(entry.node.style.border_left_width,
                                                              entry.node.style.border_width);
            const double child_top = entry.box.top + border(entry.node.style.border_top_width,
                                                            entry.node.style.border_width);
            parent.children.push_back(std::move(entry.node));
            IRNode& placed = parent.children.back();
            int child_z = 0;
            for (const int child : group_children[static_cast<size_t>(slot)])
                self(self, child, child_left, child_top, depth + 1, child_z++, placed);
        };
        int flat_z = 0;
        for (const int slot : top_level)
            emit(emit, slot, -dx, -dy, 1, flat_z++, root);
        counts.root_children = static_cast<int>(top_level.size());
        return counts;
    }

    std::vector<int> composed_order;   // slots in composed pre-order
    composed_order.reserve(slots.size());
    const auto place = [&](auto&& self, int slot, double frame_left,
                           double frame_top, int depth, IRNode& parent,
                           ClipRect ancestor_clip) -> void {
        auto& entry = slots[static_cast<size_t>(slot)];
        record_paint_rect(entry.node, entry.box, slot);
        entry.node.style.left = static_cast<float>(entry.box.left - frame_left);
        entry.node.style.top = static_cast<float>(entry.box.top - frame_top);
        entry.node.style.width = static_cast<float>(entry.box.width);
        entry.node.style.height = static_cast<float>(entry.box.height);
        // Within a stacking context Chrome's paint order IS the sibling order,
        // so it maps to z-index directly. Carrying it explicitly keeps the
        // order a property of the node instead of an accident of the vector.
        int z = 0;
        for (const int child : entry.children)
            slots[static_cast<size_t>(child)].node.style.z_index = z++;
        counts.max_depth = std::max(counts.max_depth, depth);
        composed_order.push_back(slot);

        // What the emitted tree clips this node's own ink to: whatever its
        // emitted ancestors impose, plus the rectangle the node itself carries.
        // The node's own rectangle deliberately does NOT descend — a child
        // resolves its own chain, and a child can legitimately need a WIDER
        // clip than its parent when it escapes a clipper the parent is inside.
        ClipRect emitted = ancestor_clip;
        if (const auto& own = entry.node.style.clip_rect) {
            emitted = intersect(
                emitted, ClipRect{entry.box.left + own->x,
                                  entry.box.top + own->y,
                                  entry.box.left + own->x + own->width,
                                  entry.box.top + own->y + own->height});
        }
        const auto& css = css_clip[static_cast<size_t>(slot)];
        // Two shapes of clip the rectangle model cannot carry, so the node
        // keeps ink the browser cuts away. Named by the reason rather than
        // folded into the geometric verdict, which would report either as an
        // ordinary missing rectangle someone could go "fix": a `clip-path` is
        // not a rectangle at all, and a rotated node has no frame in which a
        // page-space rectangle stays one.
        const bool rotated_clip = entry.rotated && css.clipped;
        if (css.inexpressible || rotated_clip) {
            ++counts.clip_lost;
            entry.node.attributes["clip_lost"] = "1";
            entry.node.attributes["clip_inexpressible"] =
                css.inexpressible ? "clip-path" : "rotate";
        } else {
            // The PAGE footprint on both sides: `entry.box` is the node's own
            // rectangle, which a rotation has turned out of page space.
            const auto box = rect_of(entry.page_box);
            // The panel frame is on BOTH sides of the comparison. A frame is a
            // window onto the page and the crop is its definition, so a node
            // the frame cuts is not a node the tree got wrong — counting it
            // would report `<html>` on every cropped capture and bury the one
            // node an ancestor inside the panel clipped by mistake.
            const auto ink_css = intersect(intersect(box, css.rect), root_clip);
            const auto ink_emitted = intersect(box, emitted);
            if (!contains(ink_emitted, ink_css)) {
                ++counts.clip_over_applied;
                entry.node.attributes["clip_over_applied"] = "1";
            }
            if (!contains(ink_css, ink_emitted)) {
                ++counts.clip_lost;
                entry.node.attributes["clip_lost"] = "1";
            }
        }

        const auto children = entry.children;
        // Children are placed against the parent's PADDING box, not its border
        // box, because that is where a layout engine puts an absolutely
        // positioned child — the containing block is the padding box, so the
        // parent's border width is added to every child offset.
        //
        // Chrome's boxes are already final and already measured from the page
        // origin, so an offset taken from the parent's border box has that
        // border width in it once. Letting Yoga add it again counts it twice,
        // and every descendant of a bordered node lands one border-width down
        // and to the right of where the browser put it — visible as a card's
        // fill sliding out from under its own frame.
        const auto edge_border = [](const std::optional<float>& side,
                                    const std::optional<float>& uniform) {
            // Mirrors `apply_border_widths`: an explicitly set edge wins even
            // at 0, otherwise the uniform shorthand applies.
            if (side) return static_cast<double>(std::max(0.0f, *side));
            if (uniform) return static_cast<double>(std::max(0.0f, *uniform));
            return 0.0;
        };
        const double child_left =
            entry.box.left + edge_border(entry.node.style.border_left_width,
                                         entry.node.style.border_width);
        const double child_top =
            entry.box.top + edge_border(entry.node.style.border_top_width,
                                        entry.node.style.border_width);
        const ClipRect child_clip =
            intersect(ancestor_clip,
                      overflow_clip_of(entry.node, entry.box.left,
                                       entry.box.top));
        parent.children.push_back(std::move(entry.node));
        IRNode& placed = parent.children.back();
        for (const int child : children)
            self(self, child, child_left, child_top, depth + 1, placed,
                 child_clip);
    };

    int z = 0;
    for (const int slot : root_slots)
        slots[static_cast<size_t>(slot)].node.style.z_index = z++;
    for (const int slot : root_slots)
        place(place, slot, -dx, -dy, 1, root, root_clip);
    counts.root_children = static_cast<int>(root_slots.size());

    // ── Fidelity audit ──────────────────────────────────────────────────────
    // Re-expressing one flat paint order as a hierarchy reorders nodes whose
    // subtrees interleave in Chrome's numbering. That is free where the boxes
    // are disjoint — the painter's algorithm cannot show it — and a real
    // regression where they overlap. Count only the visible half, so the claim
    // "nesting cost no fidelity" is a number rather than an assurance.
    for (size_t a = 0; a < composed_order.size(); ++a) {
        const auto& first = slots[static_cast<size_t>(composed_order[a])];
        // `first` is drawn BEFORE `second` here although Chrome painted it
        // after, so `second` now covers it. That shows only where both put ink
        // down; it changes where a click lands wherever either takes input.
        // Read from the slot, never from `first.node` — materializing has
        // already moved that out.
        if (!first.paints_ink && !first.interactive)
            continue;
        for (size_t b = a + 1; b < composed_order.size(); ++b) {
            const auto& second = slots[static_cast<size_t>(composed_order[b])];
            if (first.paint_order <= second.paint_order) continue;
            const bool hidden = first.paints_ink && second.paints_ink;
            if (!hidden && !first.interactive && !second.interactive)
                continue;
            // Page footprints: an overlap is a fact about where ink lands, and
            // a rotated node's own rectangle is not written in that space.
            if (!boxes_overlap(first.page_box, second.page_box)) continue;
            ++counts.overlapping_reorders;
            // Anchor first, name second, paint order last: an anchor that is
            // absent OR empty still has to name something a reader can find.
            const auto label = [](const LoweredNode& slot) {
                const auto& id = slot.node.stable_anchor_id;
                if (id && !id->empty()) return *id;
                if (!slot.node.name.empty())
                    return slot.node.name + "#" + std::to_string(slot.paint_order);
                return "paint#" + std::to_string(slot.paint_order);
            };
            counts.overlapping_reorder_pairs.push_back(label(first) + "<" +
                                                       label(second));
        }
    }
    return counts;
}

PaintedTreeCounts lower_painted_tree_preferring_hierarchy(
    const CapturedStyleIndex& index, double dx, double dy, double device_scale, IRNode& root,
    const std::unordered_map<int, std::string>& captured_element_assets,
    const std::unordered_map<std::string, CapturedLayerExtent>& captured_layers) {
    // Lower into a copy so the flat fallback starts from the caller's root
    // exactly as it was handed in, not from a half-built nested tree.
    IRNode nested = root;
    auto counts = lower_painted_tree(index, dx, dy, device_scale, nested, captured_element_assets,
                                     /*flatten_to_paint_order=*/false, captured_layers);
    if (counts.overlapping_reorders == 0) {
        root = std::move(nested);
        return counts;
    }
    const int inversions = counts.overlapping_reorders;
    counts = lower_painted_tree(index, dx, dy, device_scale, root, captured_element_assets,
                                /*flatten_to_paint_order=*/true, captured_layers);
    counts.flattened_overlapping_reorders = inversions;
    return counts;
}

}  // namespace pulp::import_design
