#pragma once

#include "browser_capture_canvas.hpp"

#include <pulp/view/design_ir.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pulp::import_design {

/// A layout box in capture page coordinates, matching the semantic report's
/// `bounds` / `paint_bounds` and the DOM snapshot's `layout.bounds`.
struct CapturedBox {
    double left = 0.0;
    double top = 0.0;
    double width = 0.0;
    double height = 0.0;
};

/// One inline line box Chrome laid a text run out on.
///
/// A run that wraps produces several of these. The layout node's own `bounds`
/// is their union — the paragraph's block, not any single line — so a measured
/// advance is only comparable against a line box, never against the run's box.
/// `start` and `length` are character offsets into the layout node's text,
/// which is what makes the comparison well-defined: they name exactly the
/// substring whose advance the box records.
///
/// A box can also start to the right of its run's block when the run continues
/// a line an earlier inline sibling began.
struct CapturedTextBox {
    CapturedBox bounds;
    int start = 0;
    int length = 0;
};

/// Coalesces Chrome text fragments that share one visual line.
///
/// `DOMSnapshot.textBoxes` is commonly one rectangle per whitespace-separated
/// fragment, despite the protocol field being documented as line boxes. The
/// importer needs one rectangle per actual line so fragment count cannot be
/// mistaken for a wrap decision. When `text` is provided, omitted same-line
/// CSS-collapsible whitespace is removed and all returned UTF-16 offsets are
/// remapped to that normalized string. A same-line gap that cannot be proved
/// to be collapsible whitespace invalidates the captured line decision and
/// returns an empty vector; representing it as another line would invent a
/// wrap and make downstream layout stack the fragments vertically.
std::vector<CapturedTextBox> coalesce_text_line_fragments(
    std::vector<CapturedTextBox> boxes, std::string* text = nullptr,
    std::string_view white_space = "normal");

/// One node Chrome actually laid out and painted, in the order it painted it.
///
/// The DOM snapshot's layout array holds exactly the nodes that produced a
/// layout object, so it is already the painted set — an element hidden by
/// `display: none` never appears, and neither does anything inside `<head>`.
struct CapturedPaintNode {
    int layout_index = -1;
    int node_index = -1;
    int backend_node_id = -1;
    /// Chrome's own paint order for this layout object. Ties are common (a
    /// paint order groups everything painted in the same phase of the same
    /// stacking context), so a consumer must break them by document order
    /// rather than treat the value as a unique rank.
    int paint_order = -1;
    int node_type = 0;              ///< DOM nodeType: 1 element, 3 text
    std::string tag_name;           ///< lowercase, e.g. "div"; "#text" for text
    std::string text;               ///< laid-out text run, empty for elements
    CapturedBox bounds;
};

/// Chrome's solved appearance for the captured document, indexed for lookup by
/// backend node id.
///
/// `DOMSnapshot.captureSnapshot` returns computed styles as rows of string-table
/// indices parallel to the requested property list, addressed by *layout* node
/// while the semantic report addresses elements by *backend node id*. This type
/// owns that three-hop join (backend id → node index → layout index → style row)
/// so callers can ask for an element's appearance directly.
class CapturedStyleIndex {
  public:
    const std::optional<detail::DocumentCanvasPaint>& document_canvas_paint() const {
        return document_canvas_paint_;
    }

    /// Positive launch scale written by device-scale captures. A screenshot's
    /// DPR alone cannot distinguish these from older emulation-only captures.
    std::optional<double> paint_device_scale() const noexcept {
        return paint_device_scale_;
    }

    /// Read a `dom-snapshot.json` sidecar. Returns nullopt when the file is
    /// absent, unreadable, or does not carry per-node computed styles — a
    /// capture without solved styles still lowers, it just gains no appearance.
    static std::optional<CapturedStyleIndex> load(
        const std::filesystem::path& snapshot_path);

    /// Parse bytes that were already integrity-verified by the capture
    /// consumer. Keeping parsing on the verified buffer avoids a second file
    /// open after the SHA-256 check.
    static std::optional<CapturedStyleIndex> load_bytes(std::string_view snapshot_bytes,
                                                        std::filesystem::path snapshot_path = {});

    /// Computed declarations for the element that paints `paint_box`, searched
    /// within the subtree rooted at `backend_node_id`.
    ///
    /// A control's semantic node is often a wrapper whose own box carries only
    /// text styling while the gradient, radius, and shadow that make it look
    /// like a knob sit on an inner face element. `paint_box` names that face, so
    /// resolving through it is what returns the control's real appearance
    /// rather than its label's. Falls back to the node itself when no
    /// descendant matches.
    std::map<std::string, std::string> styles_for(
        int backend_node_id,
        const std::optional<CapturedBox>& paint_box) const;

    /// Computed declarations for one layout node, addressed directly.
    ///
    /// `styles_for` resolves an *element* through its semantic identity; whole
    /// -tree lowering already holds the layout index it wants, and going back
    /// through the backend id would re-run the paint-box search for a node that
    /// is its own answer.
    std::map<std::string, std::string> styles_for_layout(
        int layout_index) const;

    /// Computed declarations for one DOM node, or empty when that node
    /// produced no layout object.
    ///
    /// Empty is a real answer, not an error: an SVG `<defs>` subtree, a
    /// `display: none` element, and a comment all legitimately have no solved
    /// style. A caller that needs a property from such a node has to fall back
    /// to the authored attribute.
    std::map<std::string, std::string> styles_for_node(int node_index) const;

    /// Whether the capture asked Chrome for this property at all.
    ///
    /// Distinguishes "the browser resolved it to nothing" from "no consumer
    /// can ever know" — an older capture is missing whole properties, and a
    /// caller that reads absence as a value silently invents one.
    bool has_property(std::string_view name) const;

    /// The box Chrome laid the element out at, in page coordinates.
    std::optional<CapturedBox> bounds_for(int backend_node_id) const;

    /// The layout row that carries a DOM node's own box, or nullopt when the
    /// node produced no layout object.
    ///
    /// Chromium can emit several layout rows for one node: a pseudo-element's
    /// box is followed by a zero-size row for its generated content, a list
    /// marker by its paint record, and a split inline by one row per line box.
    /// The own row is the first with positive area; a node whose rows are all
    /// empty keeps its first row. Every per-node lookup in this index and the
    /// document-canvas proof read this one rule. The differential lab's
    /// `principal_layout_rows` (tools/import-validation/importer_differential/
    /// snapshot.py) is its Python twin; test/fixtures/browser-capture-layout-rows
    /// pins both to the same answer.
    std::optional<int> own_layout_row(int node_index) const;

    /// The inline line boxes Chrome broke one layout node's text across, in
    /// document order.
    ///
    /// Empty for a node that laid out no text. A single-line run returns one
    /// box, which is why a caller must not treat "one box" as "the run's own
    /// bounds": the two agree only when the run happens not to wrap, and code
    /// that reads the bounds instead agrees with this on every unwrapped run
    /// and is wrong on every wrapped one.
    std::vector<CapturedTextBox> text_boxes_for_layout(int layout_index) const;

    /// The PostScript name of the face Blink actually shaped this run with, or
    /// empty when the capture recorded none.
    ///
    /// Read from the `platform-fonts.json` sidecar beside the snapshot. The
    /// computed `font-family` is a REQUEST — a list whose entries may be
    /// webfonts that failed to load or families the host lacks — so it cannot
    /// answer which typeface produced the recorded line breaks. Anything
    /// validating captured layout has to compare against the face, and an
    /// empty answer must be treated as "cannot validate" rather than "matches".
    std::string resolved_face_for_layout(int layout_index) const;

    /// The line metrics Blink used for this run's primary font, or nullopt
    /// when the capture did not measure them.
    std::optional<pulp::view::LineMetrics> line_metrics_for_layout(int layout_index) const;

    /// Whether the metrics sidecar was bound to these exact snapshot bytes.
    bool line_metrics_capture_verified() const noexcept {
        return line_metrics_capture_verified_;
    }

    /// Every laid-out node, in Chrome's paint order, ties broken by document
    /// order. This is the set a native renderer has to draw.
    std::vector<CapturedPaintNode> painted_nodes() const;

    /// An element's authored attribute value, or empty when absent.
    std::string attribute(int node_index, std::string_view name) const;
    /// Whether an element carries the attribute at all, which an empty
    /// `attribute()` cannot tell from an empty value.
    bool has_attribute(int node_index, std::string_view name) const;

    /// A node's lowercase tag name, for any node in the document — not only the
    /// ones that were laid out. Ancestry questions have to reach elements that
    /// never painted themselves.
    std::string tag_name(int node_index) const;

    /// Walk up `parentIndex` from `node_index`. Returns -1 at the root.
    int parent_of(int node_index) const;

    /// The string a form control draws from its own state rather than from a
    /// DOM text node: an `<input>`'s current value (`inputValue`), or the text
    /// of a `<select>`'s selected option (`optionSelected`). Chrome paints both
    /// inside a user-agent shadow tree the snapshot does not serialize, so this
    /// is the only place the string survives. Empty when the node has none.
    std::string control_value(int node_index) const;

    /// Whether Chromium's native theme painted a form control, as the capture
    /// recorded it from matched-rule origins: "native", "author" (computed
    /// appearance is not `none`, but author box styling dropped the theme),
    /// "author-arrow" (a select whose box is CSS but whose arrow is the
    /// theme's), or "none". Empty when the capture holds no verdict for the
    /// node, which means unknown — computed `appearance` cannot answer it.
    std::string control_theme(int node_index) const;

    /// Whether a checkbox or radio is checked (`inputChecked`): the live state,
    /// which a script or a click can leave different from the `checked`
    /// attribute.
    bool control_checked(int node_index) const;

    /// The product of every ancestor `transform` scale above `node_index`.
    ///
    /// Nested transforms multiply, so a run three levels down inherits the
    /// product rather than its nearest wrapper's factor. Type carries one
    /// scalar — a `font-size` — so only a uniform, positive, unrotated scale
    /// can be folded into it: `scale(0.9, 1.2)` needs two axes and a flip or a
    /// rotation needs a matrix. Those are REFUSED rather than approximated,
    /// because a plausible wrong number is harder to find later than a
    /// recorded refusal.
    struct InheritedTypeScale {
        double scale = 1.0;
        /// Empty when the chain reduced. Otherwise the offending computed
        /// `transform`, so the refusal names the value that caused it.
        std::string refused;
        bool ok() const { return refused.empty(); }
    };
    InheritedTypeScale inherited_type_scale(int node_index) const;

    /// The per-axis scale a node's own paint carries: the product of its own
    /// computed `transform` and every ancestor's. The box is placed
    /// post-transform, while border widths, corner radii and shadow lengths
    /// are the untransformed computed values, so a bordered box under
    /// `scale(0.05, 1)` keeps a 1px border inside a 0.3px box. Unlike type,
    /// paint can carry two axes: a border has a width per side. A rotation
    /// keeps the factor when every scale in the chain is uniform; a flip, a
    /// skew, a `matrix3d`, or a rotation anywhere in a chain with a
    /// non-uniform scale is refused, because the per-axis factors no longer
    /// line up with the box's sides.
    struct InheritedPaintScale {
        double x = 1.0;
        double y = 1.0;
        /// Empty when the chain reduced; otherwise the computed `transform`
        /// that refused it.
        std::string refused;
        bool ok() const {
            return refused.empty();
        }
    };
    InheritedPaintScale inherited_paint_scale(int node_index) const;

    /// A node's DOM `nodeType` (1 element, 3 text), or 0 when out of range.
    ///
    /// A doctype carries the same `nodeName` as the root element, so tag name
    /// alone cannot tell them apart — and an anchor that counted the doctype as
    /// an `html` sibling would number the real root element `html[1]`.
    int node_type_of(int node_index) const noexcept {
        if (node_index < 0 || node_index >= static_cast<int>(node_type_.size()))
            return 0;
        return node_type_[static_cast<size_t>(node_index)];
    }

    /// A node's Chromium `backendNodeId`, or -1 when absent or out of range.
    ///
    /// The painted-node list carries this for every laid-out row, but a node
    /// lowered outside that list (an SVG shape emitted beside its `<svg>`)
    /// still needs the same identity to bind to the DOM node it draws.
    int backend_node_id_of(int node_index) const noexcept {
        if (node_index < 0 || node_index >= static_cast<int>(node_to_backend_.size()))
            return -1;
        return node_to_backend_[static_cast<size_t>(node_index)];
    }

    /// How many nodes the document declares, laid out or not.
    ///
    /// A stable anchor is a DOM path, and a path segment's ordinal has to count
    /// ALL same-signature siblings — not only the ones that painted — or the
    /// anchor moves when a sibling is hidden rather than when the design
    /// changes.
    int node_count() const noexcept {
        return static_cast<int>(parent_index_.size());
    }

    bool empty() const noexcept { return style_rows_.empty(); }

  private:
    std::optional<detail::DocumentCanvasPaint> document_canvas_paint_;
    std::optional<double> paint_device_scale_;
    bool is_descendant(int node_index, int ancestor_index) const;
    std::string string_at(int index) const;

    std::vector<std::string> property_names_;
    std::vector<std::string> strings_;
    std::vector<int> parent_index_;                  ///< node index → parent
    std::vector<int> node_type_;                     ///< node index → nodeType
    std::vector<int> node_name_;                     ///< node index → string
    std::vector<std::vector<int>> node_attributes_;  ///< node index → name/value
    std::vector<int> node_value_;                    ///< node index → nodeValue
    std::unordered_map<int, int> input_value_;       ///< node index → string
    std::vector<int> option_selected_;               ///< selected option nodes
    std::vector<int> input_checked_;                 ///< checked input nodes
    std::unordered_map<int, std::string> control_theme_; ///< node → verdict
    std::unordered_map<int, int> backend_to_node_;
    std::vector<int> node_to_backend_;               ///< node index → backend
    std::unordered_map<int, int> node_to_layout_;    ///< node → own row
    std::vector<int> layout_to_node_;                ///< layout index → node
    std::vector<int> layout_text_;                   ///< layout index → string
    /// Text with only browser-omitted, same-line collapsible whitespace
    /// removed, so cached line offsets name the pixels Chrome actually laid out.
    std::vector<std::string> layout_normalized_text_;
    std::vector<int> layout_paint_order_;            ///< layout index → order
    std::vector<std::vector<int>> style_rows_;       ///< layout index → strings
    std::vector<CapturedBox> layout_bounds_;
    /// layout index → its line boxes. Sized with the layout, so a lookup for a
    /// node that laid out no text is a bounds check rather than a miss.
    std::vector<std::vector<CapturedTextBox>> layout_text_boxes_;
    /// layout index → the PostScript name Blink resolved, when the capture
    /// carried a platform-fonts sidecar.
    std::unordered_map<int, std::string> layout_resolved_face_;
    /// layout index → the measured primary-font line metrics, when present.
    std::unordered_map<int, pulp::view::LineMetrics> layout_line_metrics_;
    bool line_metrics_capture_verified_ = false;
};

/// Which half of an element's appearance to fold onto a node.
///
/// A text run's computed style IS its parent element's, so writing the box half
/// onto a text node repaints the parent's background, border and shadow inside
/// the text's own rectangle — a second, smaller copy of the panel's every
/// surface. Naming the scope keeps one owner of the property list; clearing the
/// fields afterwards would silently leak every property added later.
enum class ComputedStyleScope {
    box_and_text,  ///< an element: fills, borders, effects, and typography
    text_only,     ///< a text run: typography and colour, no box decoration
};

/// Fold Chrome's computed declarations onto an IR node's style.
///
/// Appearance only: geometry (position, offsets, width/height, z-index) and
/// `display` are deliberately not written, because the caller has already
/// placed the node from the design's paint box and the page's own layout values
/// would fight that placement.
///
/// `type_scale` is the uniform scale the node's box already carries from an
/// ancestor `transform` — see `inherited_type_scale`. The snapshot's box is
/// post-transform while `font-size` and `letter-spacing` are the untransformed
/// computed values, so placing that box and filling it with unscaled type
/// draws every run `1 / scale` too wide. Multiplying the type lengths by the
/// same factor the box already carries is what puts them in one space.
void apply_computed_styles(
    const std::map<std::string, std::string>& computed,
    const std::optional<CapturedBox>& box,
    pulp::view::IRStyle& style,
    ComputedStyleScope scope = ComputedStyleScope::box_and_text,
    double type_scale = 1.0);

/// What `apply_paint_scale` did with one node's style.
struct PaintScaleResult {
    /// A border, radius or shadow length was multiplied.
    bool scaled = false;
    /// The properties left unscaled because one factor per axis cannot
    /// express them (an elliptical corner, a blur under two axes), joined
    /// with ", ". Empty when nothing was refused.
    std::string refused;
};

/// Multiply the lengths `apply_computed_styles` read in the untransformed
/// space by the scale the node's box already carries: left and right border
/// widths by `sx`, top and bottom by `sy`, and corner radii and shadow blur
/// and spread by the factor only when the two axes agree. Shadow offsets take
/// one axis each. Anything a per-axis factor cannot express is left as it
/// was and named in the result.
PaintScaleResult apply_paint_scale(pulp::view::IRStyle& style, double sx, double sy);

/// Whether `style` paints anything whose size does not follow the box:
/// a border width, a corner radius, or a shadow.
bool has_scale_variant_paint(const pulp::view::IRStyle& style);

/// Split a CSS list on top-level commas, ignoring commas nested in functions
/// (`rgba(0, 0, 0, .5)` is one value, not four).
std::vector<std::string> split_css_list(const std::string& value);

/// Parse a CSS `box-shadow` declaration into ordered layers.
std::vector<pulp::view::IRBoxShadow> parse_box_shadow(const std::string& value);

}  // namespace pulp::import_design
