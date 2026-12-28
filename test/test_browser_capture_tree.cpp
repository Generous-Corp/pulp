// SPDX-License-Identifier: MIT
//
// Whole-tree lowering: every node Chrome painted becomes an IR node drawn at
// Chrome's own solved box, inside a tree that mirrors the captured DOM, so a
// panel is drawn rather than photographed AND can still be edited a section at
// a time.
//
// These cases deliberately assert the SHAPE OF THE TREE — which nodes exist,
// what CONTAINS what, what strings they carry, where they sit, what order they
// paint in — and never a similarity score. A panel can score well while being a
// photograph; that is exactly the defect this work exists to remove, so a score
// cannot be the instrument that proves it gone. Containment is asserted the
// same way, and for the same reason: a flat tree holds every node a nested one
// does, so "the node is present" cannot prove the structure survived.

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "tools/import-design/browser_capture_controls.hpp"
#include "tools/import-design/browser_capture_ir.hpp"
#include "tools/import-design/browser_capture_tree.hpp"

#include <pulp/view/design_import.hpp>
#include <pulp/view/design_ir_io.hpp>
#include <pulp/view/screenshot.hpp>
#include <pulp/view/design_update.hpp>

#include <choc/text/choc_JSON.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <span>
#include <string>
#include <vector>

using namespace pulp::import_design;
using pulp::view::IRNode;
using pulp::view::NodeRenderMode;

namespace {

namespace fs = std::filesystem;

fs::path fixture_envelope() {
    return fs::path(PULP_BROWSER_CAPTURE_STYLE_FIXTURE_DIR) / "capture.json";
}

BrowserCaptureIrResult lower_fixture(bool native) {
    BrowserCaptureIrOptions options;
    options.native_panel_lowering = native;
    return lower_browser_capture_to_ir(fixture_envelope(), options);
}

/// Lower one of the real Chromium captures kept under `test/fixtures`, through
/// the same entry point a `pulp import-design` run uses.
BrowserCaptureIrResult lower_capture(std::string_view fixture) {
    BrowserCaptureIrOptions options;
    options.native_panel_lowering = true;
    return lower_browser_capture_to_ir(
        fs::path(PULP_BROWSER_CAPTURE_FIXTURE_ROOT) / fixture / "capture.json",
        options);
}

/// Depth-first over the whole subtree, not only the direct children: the point
/// of the amendment is that the interesting nodes are no longer siblings.
template <typename Predicate>
const IRNode* find_node(const IRNode& root, Predicate predicate) {
    for (const auto& child : root.children) {
        if (predicate(child)) return &child;
        if (const auto* found = find_node(child, predicate)) return found;
    }
    return nullptr;
}

template <typename Predicate>
int count_nodes(const IRNode& root, Predicate predicate) {
    int total = 0;
    for (const auto& child : root.children) {
        if (predicate(child)) ++total;
        total += count_nodes(child, predicate);
    }
    return total;
}

const IRNode* find_named(const IRNode& root, std::string_view name) {
    return find_node(root, [name](const IRNode& node) {
        return node.name == name;
    });
}

const IRNode* find_by_text(const IRNode& root, std::string_view text) {
    return find_node(root, [text](const IRNode& node) {
        return node.type == "text" && node.text_content == text;
    });
}

/// Index of the first child matching a predicate, or -1.
template <typename Predicate>
int index_where(const IRNode& root, Predicate predicate) {
    for (size_t i = 0; i < root.children.size(); ++i)
        if (predicate(root.children[i])) return static_cast<int>(i);
    return -1;
}

std::string attribute(const IRNode& node, const std::string& key) {
    const auto it = node.attributes.find(key);
    return it == node.attributes.end() ? std::string{} : it->second;
}

bool any_capture_node(const IRNode& node) {
    if (node.render_mode == NodeRenderMode::faithful_capture) return true;
    return std::any_of(node.children.begin(), node.children.end(),
                       [](const IRNode& child) {
                           return any_capture_node(child);
                       });
}

bool contains(const IRNode& ancestor, const IRNode* target) {
    if (target == nullptr) return false;
    for (const auto& child : ancestor.children) {
        if (&child == target || contains(child, target)) return true;
    }
    return false;
}

/// One node with the absolute position its offset chain composes to.
struct Placed {
    const IRNode* node = nullptr;
    double left = 0.0;
    double top = 0.0;
    int depth = 0;
};

/// Walk the tree summing parent-relative offsets. This is the arithmetic a
/// nested absolute layout performs, done by hand, so a test can compare it
/// against the box Chrome solved.
void compose(const IRNode& parent, double frame_left, double frame_top,
             int depth, std::vector<Placed>& out) {
    for (const auto& child : parent.children) {
        const double left = frame_left + child.style.left.value_or(0.0f);
        const double top = frame_top + child.style.top.value_or(0.0f);
        out.push_back({&child, left, top, depth});
        compose(child, left, top, depth + 1, out);
    }
}

std::vector<Placed> composed(const IRNode& root) {
    std::vector<Placed> out;
    compose(root, 0.0, 0.0, 1, out);
    return out;
}

const Placed* placed_for(const std::vector<Placed>& all, const IRNode* node) {
    for (const auto& entry : all)
        if (entry.node == node) return &entry;
    return nullptr;
}

/// Every lowered node's anchor, in composed order.
std::vector<std::string> anchors(const IRNode& root) {
    std::vector<std::string> out;
    for (const auto& entry : composed(root)) {
        if (entry.node->attributes.count("paint_class") == 0) continue;
        out.push_back(entry.node->stable_anchor_id.value_or("<none>"));
    }
    return out;
}


fs::path write_snapshot(const std::string& body, const std::string& name) {
    const auto path =
        fs::temp_directory_path() / ("pulp-native-lowering-" + name + ".json");
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << body;
    out.close();
    return path;
}

/// The parallel arrays of a DOMSnapshot that whole-tree lowering reads.
///
/// Named rather than positional: a snapshot IS the alignment of its arrays, and
/// a run of same-typed arguments makes a mis-slotted one describe a different
/// document than the case says it is about.
struct SnapshotSpec {
    std::string node_names;    ///< node index → string-table index
    std::string node_types;    ///< node index → DOM nodeType
    std::string parents;       ///< node index → parent index, -1 at the root
    std::string attributes;    ///< node index → flat name/value string indices
    std::string layout_nodes;  ///< layout index → node index
    std::string styles;        ///< layout index → one entry per computed name
    std::string bounds;        ///< layout index → [left, top, width, height]
    std::string paint_orders;  ///< layout index → Chrome's paint rank
    /// layout index → string-table index of the laid-out text, -1 for an
    /// element. Empty fills in `-1` for every layout node.
    std::string texts;
    /// The property list every style row is parallel to.
    std::string computed_names = R"(["background-image","display"])";
    /// The string table every index above resolves through. Empty takes the
    /// shared one below; a case needing values the shared table does not hold
    /// supplies its own rather than appending to a table whose indices a
    /// hundred other cases already depend on.
    std::string strings;
    /// Further `nodes` members, written verbatim after `attributes` with a
    /// leading comma — the RareData columns (`nodeValue`, `inputValue`,
    /// `optionSelected`) that only form-control cases need.
    std::string extra_nodes;
    /// Further top-level members, written verbatim after `documents` with a
    /// leading comma — the capture's own sidecar fields such as
    /// `formControlTheme`.
    std::string extra_top;
};

/// The shared string table, in index order:
///    0 #document  1 HTML   2 BODY   3 DIV   4 svg   5 path   6 CANVAS  7 IMG
///    8 src        9 logo.png       10 background-image      11 none
///   12 url("texture.png")          13 display               14 block
///   15 g         16 VIDEO 17 IFRAME 18 EMBED 19 OBJECT 20 math
///   21 image-set("texture.png" 1x)
///   22 -webkit-image-set("texture.png" 1x)
///   23 class     24 wrap  25 inner  26 leaf  27 item  28 #text
///   29 "   " (a collapsed whitespace run)    30 Level
///   31 rgb(9, 11, 16)
///   32 linear-gradient(180deg, rgb(40, 44, 52), rgb(9, 11, 16))
///   33 rgba(0, 0, 0, 0.6) 0px 8px 24px 0px   34 3px  35 rgb(240, 240, 240)
///   36 knob      37 DRIVE   38 TONE   39 MIX
///   40 "panel<TAB>active"   41 "<LF>  card  x"   42 " panel"
///   43 "w-1/2 p-4"          44 a      45 b      46 "a[0]/div.b"
///   47 matrix(0.707107, 0.707107, -0.707107, 0.707107, 0, 0)   — 45° rotation
///   48 matrix(2, 0, 0, 2, 0, 0)                                — 2× scale
///   49 SPAN
///   50 visible   51 hidden   52 static   53 relative   54 absolute
///   55 0px       56 1px      57 circle(50%)
///   58 rgba(0, 0, 0, 0.5) 0px 0px 30px 0px
///   59 12px      60 "12px 12px 0px 0px"
///   61 matrix(0.866025, 0.5, -0.5, 0.866025, 0, 0)          — 30° rotation
/// so a style row of [11,14] is `background-image: none; display: block`.
constexpr std::string_view kSnapshotStrings =
    R"J("#document","HTML","BODY","DIV","svg","path","CANVAS","IMG",)J"
    R"J("src","logo.png","background-image","none","url(\"texture.png\")",)J"
    R"J("display","block","g","VIDEO","IFRAME","EMBED","OBJECT","math",)J"
    R"J("image-set(\"texture.png\" 1x)",)J"
    R"J("-webkit-image-set(\"texture.png\" 1x)",)J"
    R"J("class","wrap","inner","leaf","item","#text","   ","Level",)J"
    R"J("rgb(9, 11, 16)",)J"
    R"J("linear-gradient(180deg, rgb(40, 44, 52), rgb(9, 11, 16))",)J"
    R"J("rgba(0, 0, 0, 0.6) 0px 8px 24px 0px","3px","rgb(240, 240, 240)",)J"
    R"J("knob","DRIVE","TONE","MIX",)J"
    R"J("panel\tactive","\n  card  x"," panel",)J"
    R"J("w-1/2 p-4","a","b","a[0]/div.b",)J"
    R"J("matrix(0.707107, 0.707107, -0.707107, 0.707107, 0, 0)",)J"
    R"J("matrix(2, 0, 0, 2, 0, 0)","SPAN",)J"
    R"J("visible","hidden","static","relative","absolute",)J"
    R"J("0px","1px","circle(50%)","rgba(0, 0, 0, 0.5) 0px 0px 30px 0px",)J"
    R"J("12px","12px 12px 0px 0px",)J"
    R"J("matrix(0.866025, 0.5, -0.5, 0.866025, 0, 0)")J";

/// The property list the clip cases are parallel to. `overflow` decides what
/// clips; `position` and `transform` decide what a clip applies TO; the border
/// widths turn a clipper's border box into the padding box it actually clips
/// to; `clip-path` is a clip whose region is a shape rather than a rectangle.
///
/// Row order: overflow, position, transform, clip-path, and the four border
/// widths clockwise from the top.
constexpr std::string_view kClipProperties =
    R"(["overflow","position","transform","clip-path",)"
    R"("border-top-width","border-right-width",)"
    R"("border-bottom-width","border-left-width"])";

/// A row for the clip property list: no clip of any kind, no border.
constexpr std::string_view kNoClipRow = "[50,52,11,11,55,55,55,55]";

/// The clip property list plus the clipper's own `border-radius`. CSS confines
/// overflow to the ROUNDED padding box, so the curve is part of what a clip is,
/// not decoration on the clipper.
constexpr std::string_view kClipRadiusProperties =
    R"(["overflow","position","transform","clip-path",)"
    R"("border-top-width","border-right-width",)"
    R"("border-bottom-width","border-left-width","border-radius"])";

/// Build a DOMSnapshot carrying exactly the arrays whole-tree lowering reads.
std::string build_snapshot(const SnapshotSpec& spec) {
    std::string texts = spec.texts;
    if (texts.empty()) {
        // No text runs in this snapshot, so one `-1` per layout node.
        const auto entries =
            static_cast<size_t>(std::count(spec.layout_nodes.begin(),
                                           spec.layout_nodes.end(), ',')) + 1;
        texts = "[-1";
        for (size_t i = 1; i < entries; ++i) texts += ",-1";
        texts += "]";
    }
    std::string json;
    json += R"({"strings":[)" +
            (spec.strings.empty() ? std::string(kSnapshotStrings)
                                  : spec.strings) +
            "],";
    json += R"("computedStyleNames":)" + spec.computed_names + ",";
    json += R"("documents":[{"nodes":{"parentIndex":)" + spec.parents + R"(,"nodeType":)" +
            spec.node_types + R"(,"nodeName":)" + spec.node_names + R"(,"backendNodeId":)" +
            spec.node_names + R"(,"attributes":)" + spec.attributes + spec.extra_nodes + "}," +
            R"("layout":{"nodeIndex":)" + spec.layout_nodes + R"(,"styles":)" + spec.styles +
            R"(,"bounds":)" + spec.bounds + R"(,"paintOrders":)" + spec.paint_orders +
            R"(,"text":)" + texts + "}}]" + spec.extra_top + "}";
    return json;
}

/// Load a hand-built snapshot, lower it, and clean the temp file up.
struct LoweredSnapshot {
    PaintedTreeCounts counts;
    IRNode root;
};

/// Lower into a root the caller already shaped — the panel frame a real caller
/// passes in, whose own size and `overflow` are part of what the tree lands in.
PaintedTreeCounts lower_into(const SnapshotSpec& spec, const std::string& name,
                             IRNode& root,
                             const std::unordered_map<int, std::string>&
                                 captured_element_assets = {},
                             bool flatten_to_paint_order = false,
                             double device_scale = 0.0) {
    const auto path = write_snapshot(build_snapshot(spec), name);
    const auto index = CapturedStyleIndex::load(path);
    // The index holds no reference to the file, so it goes now rather than at
    // the end — a failing assertion below throws, and a cleanup after it would
    // leave the snapshot behind exactly on the runs someone wants to inspect.
    fs::remove(path);
    REQUIRE(index);
    return lower_painted_tree(*index, 0.0, 0.0, device_scale, root,
                              captured_element_assets,
                              flatten_to_paint_order);
}

LoweredSnapshot lower_snapshot(const SnapshotSpec& spec,
                               const std::string& name,
                               const std::unordered_map<int, std::string>&
                                   captured_element_assets = {},
                               bool flatten_to_paint_order = false,
                               double device_scale = 0.0) {
    LoweredSnapshot out;
    out.counts = lower_into(spec, name, out.root, captured_element_assets,
                            flatten_to_paint_order, device_scale);
    return out;
}

}  // namespace

namespace {

/// Spectr's shape in six nodes. `body` holds a full-panel `::before` backdrop
/// (paint 3, opaque) and a wrapper (paint 2) whose two cards paint after the
/// backdrop (4 and 5). `wrapper_tag` and `wrapper_style` vary the wrapper: a
/// bare `div` paints nothing and may move; an `<a>`, a pointer cursor or a
/// clip pins it to its own paint order.
///
/// Strings: 0 #document 1 HTML 2 BODY 3 ::before 4 DIV 5 A
///   6 background-color 7 display 8 block 9 rgba(0, 0, 0, 0)
///  10 rgb(5, 7, 10) 11 rgb(200, 60, 60) 12 overflow 13 visible 14 hidden
///  15 cursor 16 auto 17 pointer 18 rgb(60, 200, 60)
/// Style rows are [background-color, display, overflow, cursor].
constexpr std::string_view kBackdropStrings =
    R"J("#document","HTML","BODY","::before","DIV","A","background-color","display",)J"
    R"J("block","rgba(0, 0, 0, 0)","rgb(5, 7, 10)","rgb(200, 60, 60)","overflow",)J"
    R"J("visible","hidden","cursor","auto","pointer","rgb(60, 200, 60)")J";

SnapshotSpec backdrop_spec(int wrapper_tag, std::string_view wrapper_style) {
    return {
        .node_names = "[0,1,2,3," + std::to_string(wrapper_tag) + ",4,4]",
        .node_types = "[9,1,1,1,1,1,1]",
        .parents = "[-1,0,1,2,2,4,4]",
        .attributes = "[[],[],[],[],[],[],[]]",
        .layout_nodes = "[1,2,3,4,5,6]",
        .styles = "[[9,8,13,16],[10,8,13,16],[10,8,13,16]," + std::string(wrapper_style) +
                  ",[11,8,13,16],[18,8,13,16]]",
        .bounds = "[[0,0,300,200],[0,0,300,200],[0,0,300,200],[0,0,300,200],"
                  "[20,20,100,80],[140,40,120,100]]",
        .paint_orders = "[1,2,3,2,4,5]",
        .computed_names = R"(["background-color","display","overflow","cursor"])",
        .strings = std::string(kBackdropStrings),
    };
}

constexpr std::string_view kInklessWrapper = "[9,8,13,16]";

/// Lower `spec` into a 300x200 panel, nested or in Chrome's flat paint order.
LoweredSnapshot lower_panel(const SnapshotSpec& spec, const std::string& name, bool flat) {
    LoweredSnapshot out;
    out.root.style.width = 300.0f;
    out.root.style.height = 200.0f;
    out.counts = lower_into(spec, name, out.root, {}, flat);
    return out;
}

/// The panel drawn through the importer's own materialize-then-raster path.
std::vector<uint8_t> render_panel(const IRNode& root) {
    pulp::view::DesignIR ir;
    ir.root = root;
    auto view = pulp::view::build_native_view_tree(ir, ir.asset_manifest);
    REQUIRE(view != nullptr);
    view->set_bounds({0.0f, 0.0f, 300.0f, 200.0f});
    return pulp::view::render_to_png(*view, 300, 200, 2.0f, pulp::view::ScreenshotBackend::skia);
}

const IRNode* child_named(const IRNode& parent, std::string_view name) {
    for (const auto& child : parent.children)
        if (child.name == name)
            return &child;
    return nullptr;
}

} // namespace

TEST_CASE("an inkless wrapper is drawn where its first ink lands, not at its own paint order",
          "[browser-capture][native-lowering][paint-order]") {
    // Spectr flattened its whole panel over this: ordering body's children by
    // their own paint numbers drew the opaque backdrop over every card.
    const auto nested = lower_panel(backdrop_spec(4, kInklessWrapper), "backdrop-nested", false);
    CHECK(nested.counts.overlapping_reorders == 0);
    const auto* html = child_named(nested.root, "html");
    REQUIRE(html != nullptr);
    const auto* body = child_named(*html, "body");
    REQUIRE(body != nullptr);
    REQUIRE(body->children.size() == 2);
    CHECK(body->children[0].name == "::before");
    CHECK(body->children[1].name == "div");
    CHECK(body->children[1].children.size() == 2);

    // The proof is the pixels: the nested tree draws exactly what Chrome's
    // flat paint order draws.
    if (!pulp::view::raw_rgba_render_available())
        SKIP("no Skia backend in this build");
    const auto flat = lower_panel(backdrop_spec(4, kInklessWrapper), "backdrop-flat", true);
    CHECK(flat.counts.root_children > nested.counts.root_children);
    CHECK(render_panel(nested.root) == render_panel(flat.root));
}

TEST_CASE("a wrapper that takes input or clips keeps its own paint order",
          "[browser-capture][native-lowering][paint-order]") {
    // Each of these may not move, so the backdrop again lands over the cards,
    // and the audit has to say so: both are inked and they overlap.
    const struct {
        const char* name;
        int tag;
        const char* style;
    } cases[] = {
        {"anchor", 5, "[9,8,13,16]"},  // <a>: Chrome routes clicks to it
        {"pointer", 4, "[9,8,13,17]"}, // cursor: pointer
        {"clip", 4, "[9,8,14,16]"},    // overflow: hidden
    };
    for (const auto& c : cases) {
        INFO("wrapper " << c.name);
        const auto nested =
            lower_panel(backdrop_spec(c.tag, c.style), std::string("pinned-") + c.name, false);
        CHECK(nested.counts.overlapping_reorders == 2);
    }
}

TEST_CASE("the reorder audit counts exactly the inversions a render can show",
          "[browser-capture][native-lowering][paint-order]") {
    if (!pulp::view::raw_rgba_render_available())
        SKIP("no Skia backend in this build");
    // The pinned anchor wrapper: the nested tree draws the backdrop over both
    // cards, and the audit's two pairs are a real difference in the pixels.
    const auto pinned = lower_panel(backdrop_spec(5, kInklessWrapper), "audit-pinned", false);
    const auto pinned_flat =
        lower_panel(backdrop_spec(5, kInklessWrapper), "audit-pinned-flat", true);
    CHECK(pinned.counts.overlapping_reorders == 2);
    CHECK(render_panel(pinned.root) != render_panel(pinned_flat.root));

    // The backdrop painting nothing: the same out-of-order tree, but what is
    // drawn on top has no ink to cover the cards with, so nothing differs and
    // nothing may be counted.
    auto spec = backdrop_spec(5, kInklessWrapper);
    spec.styles = "[[9,8,13,16],[10,8,13,16],[9,8,13,16],[9,8,13,16],[11,8,13,16],[18,8,13,16]]";
    const auto bare = lower_panel(spec, "audit-bare", false);
    const auto bare_flat = lower_panel(spec, "audit-bare-flat", true);
    CHECK(bare.counts.overlapping_reorders == 0);
    CHECK(render_panel(bare.root) == render_panel(bare_flat.root));
}

TEST_CASE("an interactive node drawn out of Chrome's order counts even without ink",
          "[browser-capture][native-lowering][paint-order]") {
    // A clipping wrapper (pinned) holds a transparent <a> overlay that Chrome
    // paints AFTER a later inked sibling card covering it. Nothing visible is
    // wrong, but the card now sits over the link and would take its clicks.
    //
    // Nodes: 0 doc, 1 html, 2 body, 3 clipping div, 4 <a> overlay, 5 card.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,4,5,4]",
        .node_types = "[9,1,1,1,1,1]",
        .parents = "[-1,0,1,2,3,2]",
        .attributes = "[[],[],[],[],[],[]]",
        .layout_nodes = "[1,2,3,4,5]",
        .styles = "[[9,8,13,16],[9,8,13,16],[9,8,14,16],[9,8,13,16],[11,8,13,16]]",
        .bounds = "[[0,0,300,200],[0,0,300,200],[0,0,300,200],[40,40,120,80],[20,20,200,140]]",
        .paint_orders = "[1,2,2,4,3]",
        .computed_names = R"(["background-color","display","overflow","cursor"])",
        .strings = std::string(kBackdropStrings),
    };
    const auto nested = lower_panel(spec, "interactive-overlay", false);
    CHECK(nested.counts.overlapping_reorders == 1);
    REQUIRE(nested.counts.overlapping_reorder_pairs.size() == 1);
}

TEST_CASE("capture anchors match the vectors the lab's port is pinned to",
          "[browser-capture][native-lowering][anchors]") {
    // test_importer_differential_lab.py asserts the same file through the
    // lab's Python `capture_anchors`. The lab pairs its two Chromium lanes by
    // these strings, so a spelling change here that the port does not share
    // reads there as every node missing.
    const auto root = fs::path(PULP_BROWSER_CAPTURE_FIXTURE_ROOT);
    const auto read = [](const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        REQUIRE(in.good());
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    const auto vectors = choc::json::parse(read(root / "capture-anchor-vectors.json"));
    const auto cases = vectors["cases"];
    REQUIRE(cases.size() >= 8);
    for (uint32_t c = 0; c < cases.size(); ++c) {
        const auto entry = cases[static_cast<int>(c)];
        const std::string name(entry["name"].toString());
        INFO("case " << name);
        const std::string bytes = entry.hasObjectMember("snapshot")
                                      ? choc::json::toString(entry["snapshot"])
                                      : read(root / std::string(entry["snapshot_path"].toString()));
        const auto index = CapturedStyleIndex::load_bytes(bytes);
        REQUIRE(index.has_value());
        const auto anchors = capture_anchor_paths(*index);
        const auto expected = entry["anchors"];
        REQUIRE(anchors.size() == expected.size());
        for (uint32_t node = 0; node < expected.size(); ++node) {
            INFO("node " << node);
            CHECK(anchors[node] == std::string(expected[static_cast<int>(node)].toString()));
        }
    }
}

TEST_CASE("native lowering draws the panel's real nodes, not a bitmap",
          "[browser-capture][native-lowering]") {
    const auto native = lower_fixture(true);
    REQUIRE(native.error.empty());
    REQUIRE(native.design_ir);
    const auto& root = native.design_ir->root;

    // (1) The photograph is gone. Not "smaller", not "behind" — absent. A
    // faithful_capture anywhere in the tree means the panel is still a picture
    // with native nodes decorating it.
    CHECK_FALSE(any_capture_node(root));
    CHECK_FALSE(root.capture_asset_id.has_value());
    CHECK(attribute(root, "asset_ref").empty());

    // (2) The design's own nodes are present, carrying their real strings. The
    // fixture's two captions live inside the capture bitmap today; here they are
    // text the a11y tree and a translator can both reach.
    const auto* drive = find_by_text(root, "DRIVE");
    const auto* tone = find_by_text(root, "TONE");
    REQUIRE(drive != nullptr);
    REQUIRE(tone != nullptr);

    // (3) The frames are there too, not only the leaves: the panel body and the
    // two knob faces Chrome painted as their own layout objects.
    CHECK(find_named(root, "div.panel") != nullptr);
    CHECK(count_nodes(root, [](const IRNode& node) {
              return node.name == "div.face";
          }) == 2);
}

TEST_CASE("native lowering keeps the design's hierarchy",
          "[browser-capture][native-lowering]") {
    // The reason the tree matters: an agent asked to "tweak the drive knob" has
    // to be able to name it and get its parts with it. Two `div.face` nodes
    // sitting as siblings under the root are indistinguishable, and there is no
    // knob to grab. Presence is therefore not the assertion — CONTAINMENT is,
    // because a flat lowering passes every presence check this file could make.
    const auto native = lower_fixture(true);
    REQUIRE(native.design_ir);
    const auto& root = native.design_ir->root;

    const auto* panel = find_named(root, "div.panel");
    REQUIRE(panel != nullptr);

    // The panel body is a group: both knobs are inside it.
    const auto knobs = count_nodes(*panel, [](const IRNode& node) {
        return node.name == "div.knob";
    });
    CHECK(knobs == 2);

    // Each knob owns its own face and its own caption. This is the assertion a
    // flat tree cannot satisfy: the two faces are identical by name, so only
    // their PARENT tells them apart.
    REQUIRE(panel->children.size() == 2);
    for (const auto& knob : panel->children) {
        CHECK(knob.name == "div.knob");
        CHECK(count_nodes(knob, [](const IRNode& node) {
                  return node.name == "div.face";
              }) == 1);
        CHECK(count_nodes(knob, [](const IRNode& node) {
                  return node.name == "div.cap";
              }) == 1);
        CHECK(count_nodes(knob, [](const IRNode& node) {
                  return node.type == "text";
              }) == 1);
    }

    // The two captions are under DIFFERENT knobs — the whole point.
    const auto* drive = find_by_text(root, "DRIVE");
    const auto* tone = find_by_text(root, "TONE");
    REQUIRE(drive != nullptr);
    REQUIRE(tone != nullptr);
    const auto& first = panel->children[0];
    const auto& second = panel->children[1];
    CHECK(contains(first, drive));
    CHECK_FALSE(contains(first, tone));
    CHECK(contains(second, tone));
    CHECK_FALSE(contains(second, drive));

    // The document's own frame survives too, so the panel is reachable by the
    // path an author would write rather than found by scanning a flat list.
    const auto* body = find_named(root, "body");
    REQUIRE(body != nullptr);
    CHECK(contains(*body, panel));
}

TEST_CASE("native lowering places nodes at Chrome's solved boxes verbatim",
          "[browser-capture][native-lowering]") {
    const auto native = lower_fixture(true);
    REQUIRE(native.design_ir);
    const auto& root = native.design_ir->root;
    const auto all = composed(root);

    // The panel is cropped to its primary surface at (40, 40), so page
    // coordinates shift by -40 and the panel body lands at the origin. It is
    // now nested three deep, so that origin is what its OFFSET CHAIN composes
    // to — which is the property that has to hold, not the value of any one
    // node's `left`.
    const auto* panel = find_named(root, "div.panel");
    REQUIRE(panel != nullptr);
    const auto* body = placed_for(all, panel);
    REQUIRE(body != nullptr);
    CHECK(body->left == 0.0);
    CHECK(body->top == 0.0);
    CHECK(*panel->style.width == 576.0f);
    CHECK(*panel->style.height == 179.0f);
    CHECK(attribute(*panel, "backend_node_id") == "3");

    // Blink lays out on a 1/64px fixed-point grid, so a real design produces
    // fractional boxes. They are DATA: consumed exactly, never rounded to look
    // tidy — 93.921875 is 6011/64 and is what Chrome painted. Composing a chain
    // of such offsets is exact in binary32 (every value is a multiple of 1/64
    // well inside the mantissa), so this is asserted with no tolerance at all:
    // a rounded intermediate would show up here rather than hide in an epsilon.
    const auto* drive = find_by_text(root, "DRIVE");
    REQUIRE(drive != nullptr);
    const auto* drive_box = placed_for(all, drive);
    REQUIRE(drive_box != nullptr);
    CHECK(drive_box->left == 93.921875 - 40.0);
    CHECK(drive_box->top == 176.0 - 40.0);

    // A text run is sized by the box Chrome laid the RUN out in. Asserting only
    // that a size was written accepts 0×0, which draws nothing while satisfying
    // every count and placement check in this file.
    CHECK(*drive->style.width == 46.140625f);
    CHECK(*drive->style.height == 15.0f);

    // Absolute placement is the whole design of this lane: Yoga must have
    // nothing left to solve, at every depth and not merely at the top.
    for (const auto& entry : all) {
        if (entry.node->attributes.count("paint_class") == 0) continue;
        INFO("node " << entry.node->name);
        REQUIRE(entry.node->style.position);
        CHECK(*entry.node->style.position == "absolute");
        REQUIRE(entry.node->style.width);
        REQUIRE(entry.node->style.height);
        CHECK(*entry.node->style.width > 0.0f);
        CHECK(*entry.node->style.height > 0.0f);
    }
}

TEST_CASE("native lowering records Chromium CSS-edge snap rects for box paint",
          "[browser-capture][native-lowering][raster-snap]") {
    // Frozen snapshots predate Chrome's device-scale launch. They emulated
    // DPR 2 over a CSS grid and painted y=32.25 at row 64, y=52.5 at 106,
    // and y=72.75 at 146. That is floor(CSS edge + 0.5) * DPR, never
    // round(CSS edge * DPR). Both far edges are asserted because a box with an
    // integer origin and a fractional height still needs a different painted
    // bottom edge. The known-good integer control must remain untouched.
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3,3,3,3,3,3,3]",
            .node_types = "[9,1,1,1,1,1,1,1,1,1,1,1]",
            .parents = "[-1,0,1,2,2,2,2,2,2,2,9,2]",
            .attributes =
                "[[],[],[],[4,5],[4,6],[4,7],[4,8],[4,9],[4,10],[4,11],[4,16],[4,17]]",
            .layout_nodes = "[0,1,2,3,4,5,6,7,8,9,10,11]",
            .styles = "[[14,12,13],[14,12,13],[14,12,13],[14,12,13],"
                      "[14,12,13],[14,12,13],[14,12,13],[14,12,13],"
                      "[14,12,13],[14,12,15],[14,12,13],[14,12,13]]",
            .bounds = "[[0,0,160,140],[0,0,160,140],[0,0,160,140],"
                      "[10,12,20,8],[10.25,32.25,20,8],"
                      "[10.5,52.5,20,8],[10.75,72.75,20,8],"
                      "[0,90,20,10.5],[-0.25,112.5,20.5,8],"
                      "[30,112.5,20.5,8],[35,117,8,3],[-0.5,122.5,20.5,8]]",
            .paint_orders = "[0,1,1,2,3,4,5,6,7,8,9,10]",
            .computed_names =
                R"(["background-image","display","transform"])",
            .strings = R"J("#document","HTML","BODY","DIV","class","integer","quarter","half","three-quarter","integer-origin-fractional-edge","negative","transformed","block","none","linear-gradient(#f00,#0f0)","matrix(2,0,0,2,0,0)","transformed-descendant","negative-tie")J",
        },
        "browser-css-edge-snap", {}, false, 2.0);

    const auto rect = [&](std::string_view klass) {
        const auto* node = find_named(lowered.root, "div." + std::string(klass));
        REQUIRE(node != nullptr);
        return std::array<std::string, 4>{
            attribute(*node, "browser_box_paint_left_px"),
            attribute(*node, "browser_box_paint_top_px"),
            attribute(*node, "browser_box_paint_right_px"),
            attribute(*node, "browser_box_paint_bottom_px")};
    };
    CHECK(rect("integer") == std::array<std::string, 4>{"20.000000", "24.000000",
                                                           "60.000000", "40.000000"});
    CHECK(rect("quarter") == std::array<std::string, 4>{"20.000000", "64.000000",
                                                           "60.000000", "80.000000"});
    CHECK(rect("half") == std::array<std::string, 4>{"22.000000", "106.000000",
                                                        "62.000000", "122.000000"});
    CHECK(rect("three-quarter") == std::array<std::string, 4>{"22.000000", "146.000000",
                                                                 "62.000000", "162.000000"});
    CHECK(rect("integer-origin-fractional-edge") ==
          std::array<std::string, 4>{"0.000000", "180.000000", "40.000000", "202.000000"});
    CHECK(rect("negative") == std::array<std::string, 4>{"0.000000", "226.000000",
                                                           "40.000000", "242.000000"});
    // Chromium's negative tie is toward +infinity: -0.5 and -0.25 both snap
    // to 0, while -0.75 snaps to -1. C++ std::round(-0.5) is wrong here.
    CHECK(rect("negative-tie") == std::array<std::string, 4>{"0.000000", "246.000000",
                                                               "40.000000", "262.000000"});

    // DOMSnapshot's transformed bounds are post-transform. They cannot be a
    // local background/border paint rect, so the metadata must stay absent.
    const auto* transformed = find_named(lowered.root, "div.transformed");
    REQUIRE(transformed != nullptr);
    CHECK(attribute(*transformed, "browser_box_paint_dpr").empty());
    CHECK(attribute(*transformed, "browser_box_paint_rect_ineligible") == "transform");
    const auto* transformed_descendant =
        find_named(lowered.root, "div.transformed-descendant");
    REQUIRE(transformed_descendant != nullptr);
    CHECK(attribute(*transformed_descendant, "browser_box_paint_dpr").empty());
    CHECK(attribute(*transformed_descendant,
                    "browser_box_paint_rect_ineligible") == "transformed-ancestor");
}

TEST_CASE("device-scale box paint and overflow use the browser's page grid before cropping",
          "[browser-capture][native-lowering][raster-snap][clip-model]") {
    // The same box and oversized fill as capture_paint.integration.test.mjs.
    // The additional negative edge exercises a tie towards positive infinity.
    SnapshotSpec spec{
        .node_names = "[0,1,2,3,3,3]",
        .node_types = "[9,1,1,1,1,1]",
        .parents = "[-1,0,1,2,3,2]",
        .attributes = "[[],[],[],[23,24],[23,25],[23,26]]",
        .layout_nodes = "[0,1,2,3,4,5]",
        .styles = "[[50,52,11,11,55,55,55,55,55],"
                  "[50,52,11,11,55,55,55,55,55],"
                  "[50,52,11,11,55,55,55,55,55],"
                  "[51,52,11,11,55,55,55,55,55],"
                  "[50,52,11,11,55,55,55,55,55],"
                  "[50,52,11,11,55,55,55,55,55]]",
        .bounds = "[[0,0,80,60],[0,0,80,60],[0,0,80,60],"
                  "[10.25,12.5,20.5,8.25],[10.25,12.5,40,20],[-0.25,40,15,5]]",
        .paint_orders = "[0,1,1,2,3,4]",
        .computed_names = std::string(kClipRadiusProperties),
        .extra_top = R"(,"paintDeviceScale":2)",
    };
    const auto index = CapturedStyleIndex::load_bytes(build_snapshot(spec));
    REQUIRE(index);
    for (const bool flat : {false, true}) {
        for (const double crop : {0.0, 3.125}) {
            CAPTURE(flat, crop);
            IRNode root;
            const auto counts = lower_painted_tree(*index, -crop, -crop, 2.0, root, {}, flat);
            CHECK(counts.clip_lost == 0);
            CHECK(counts.clip_over_applied == 0);
            const auto* box = find_named(root, "div.wrap");
            REQUIRE(box);
            CHECK(attribute(*box, "browser_box_paint_left_px") == std::to_string(21 - 2 * crop));
            CHECK(attribute(*box, "browser_box_paint_top_px") == std::to_string(25 - 2 * crop));
            CHECK(attribute(*box, "browser_box_paint_right_px") == std::to_string(62 - 2 * crop));
            CHECK(attribute(*box, "browser_box_paint_bottom_px") == std::to_string(42 - 2 * crop));
            CHECK(box->style.width == 20.5f);
            CHECK(box->style.height == 8.25f);
            const auto* fill = find_named(root, "div.inner");
            REQUIRE(fill);
            REQUIRE(fill->style.clip_rect);
            CHECK(fill->style.clip_rect->x == 0.25f);
            CHECK(fill->style.clip_rect->y == 0.0f);
            CHECK(fill->style.clip_rect->width == 20.5f);
            CHECK(fill->style.clip_rect->height == 8.5f);
            const auto* negative = find_named(root, "div.leaf");
            REQUIRE(negative);
            CHECK(attribute(*negative, "browser_box_paint_left_px") ==
                  std::to_string(0 - 2 * crop));
        }
    }

    auto transformed = spec;
    const auto clipper_style = transformed.styles.find("[51,52,11");
    REQUIRE(clipper_style != std::string::npos);
    transformed.styles.replace(clipper_style, 9, "[51,52,48");
    const auto scaled = lower_snapshot(transformed, "device-scale-transformed", {}, false, 2.0);
    const auto* track = find_named(scaled.root, "div.wrap");
    const auto* content = find_named(scaled.root, "div.inner");
    REQUIRE(track);
    REQUIRE(content);
    CHECK(attribute(*track, "browser_box_paint_dpr").empty());
    CHECK(attribute(*content, "browser_box_paint_dpr").empty());
    REQUIRE(content->style.clip_rect);
    CHECK(content->style.clip_rect->x == 0.0f);
    CHECK(content->style.clip_rect->height == 8.25f);

    // Invalid, mismatched or absent launch scales cannot opt a frozen
    // emulation-only capture into the device grid, even with a DPR 2 image.
    for (const auto* marker : {"", "3", "0", "-2", "true", R"("2")"}) {
        CAPTURE(marker);
        spec.extra_top = *marker ? std::string(R"(,"paintDeviceScale":)") + marker : "";
        const auto legacy = lower_snapshot(spec, "legacy-paint-grid", {}, false, 2.0);
        const auto* box = find_named(legacy.root, "div.wrap");
        REQUIRE(box);
        CHECK(attribute(*box, "browser_box_paint_left_px") == "20.000000");
        CHECK(attribute(*box, "browser_box_paint_top_px") == "26.000000");
        const auto* fill = find_named(legacy.root, "div.inner");
        REQUIRE(fill);
        REQUIRE(fill->style.clip_rect);
        CHECK(fill->style.clip_rect->x == -0.25f);
        CHECK(fill->style.clip_rect->y == 0.5f);
    }
}

// A layout engine places an absolutely positioned child against its parent's
// PADDING box, so the parent's border width is added to every child offset.
// Chrome's boxes already include it once — they are measured from the page
// origin — so an offset taken from the parent's BORDER box gets it counted
// twice, and every descendant of a bordered node lands one border-width down
// and to the right of where the browser put it. On a real panel that is a
// card's fill sliding out from under its own frame.
TEST_CASE("a bordered parent does not shift its children",
          "[browser-capture][native-lowering]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV(3px border), 4 DIV(child).
    // The child's page box is (30,30); the parent's is (20,20), so the offset
    // between them is 10. A layout engine then adds the parent's 3px border
    // when it places the child against the padding box, so the value emitted
    // has to be 7 for the sum to land back on Chrome's 30.
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3]",
            .node_types = "[9,1,1,1,1]",
            .parents = "[-1,0,1,2,3]",
            .attributes = "[[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4]",
            // Index 34 is "3px"; 11 is "none", which records no width at all.
            .styles = "[[11,14,11,11,11,11],[11,14,11,11,11,11],"
                      "[11,14,11,11,11,11],[11,14,34,34,34,34],"
                      "[11,14,11,11,11,11]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[20,20,100,100],[30,30,40,40]]",
            .paint_orders = "[0,1,1,2,3]",
            .computed_names =
                R"(["background-image","display","border-top-width",)"
                R"("border-right-width","border-bottom-width",)"
                R"("border-left-width"])",
        },
        "bordered-parent-offset");
    const auto* parent = find_node(lowered.root, [](const IRNode& n) {
        return n.style.border_top_width.value_or(0.0f) > 0.0f;
    });
    REQUIRE(parent != nullptr);
    REQUIRE(parent->children.size() == 1);
    const IRNode& child = parent->children.front();
    CHECK_THAT(child.style.left.value_or(-1.0f),
               Catch::Matchers::WithinAbs(7.0, 1e-4));
    CHECK_THAT(child.style.top.value_or(-1.0f),
               Catch::Matchers::WithinAbs(7.0, 1e-4));
    // And the parent itself is untouched — the compensation belongs to the
    // child's offset, not to the box the border is drawn on.
    CHECK_THAT(parent->style.width.value_or(0.0f),
               Catch::Matchers::WithinAbs(100.0, 1e-4));
}

TEST_CASE("parent-relative offsets compose to Chrome's absolute boxes",
          "[browser-capture][native-lowering]") {
    // Storing a child's box relative to its parent is what makes "move a
    // section and its children follow" true by construction. It is only worth
    // anything if the sum still lands exactly where Chrome put the node, so
    // every lowered node is checked against the snapshot's own bounds.
    const auto native = lower_fixture(true);
    REQUIRE(native.design_ir);
    const auto all = composed(native.design_ir->root);

    // Page coordinates from the committed Chrome capture, shifted by the crop.
    const struct { const char* name; double left; double top; } expected[]{
        {"html", 0.0, 0.0},
        {"body", 0.0, 40.0},
        {"div.panel", 40.0, 40.0},
        {"div.face", 68.0, 68.0},
        {"div.cap", 93.921875, 176.0},
    };
    for (const auto& want : expected) {
        const auto* node = find_named(native.design_ir->root, want.name);
        INFO("node " << want.name);
        REQUIRE(node != nullptr);
        const auto* box = placed_for(all, node);
        REQUIRE(box != nullptr);
        CHECK(box->left == want.left - 40.0);
        CHECK(box->top == want.top - 40.0);
    }

    // A nested node's own `left` is genuinely relative — if it were still the
    // absolute value the composition above would be wrong by the parent's
    // origin, and this is what tells the two apart.
    const auto* cap = find_named(native.design_ir->root, "div.cap");
    REQUIRE(cap != nullptr);
    CHECK(*cap->style.left == static_cast<float>(93.921875 - 68.0));
    CHECK(*cap->style.top == 176.0f - 68.0f);
}

TEST_CASE("moving a container moves everything inside it",
          "[browser-capture][native-lowering]") {
    // The owner's actual use case: grab a section, nudge it, and the section
    // moves as a unit. Asserted on the geometry rather than on the promise.
    auto native = lower_fixture(true);
    REQUIRE(native.design_ir);
    auto& root = native.design_ir->root;

    const auto* found = find_named(root, "div.panel");
    REQUIRE(found != nullptr);
    const auto before = composed(root);

    // A section is only a section if it HAS contents; a flat tree would pass a
    // "shifted by the same delta" check vacuously, over an empty set.
    const int inside = count_nodes(*found, [](const IRNode&) { return true; });
    REQUIRE(inside >= 4);

    // Translate by a deliberately awkward delta: whole pixels would survive a
    // rounding bug that fractions catch.
    const float dx = 17.5f;
    const float dy = -23.25f;
    auto* panel = const_cast<IRNode*>(found);
    panel->style.left = *panel->style.left + dx;
    panel->style.top = *panel->style.top + dy;

    const auto after = composed(root);
    REQUIRE(before.size() == after.size());
    int moved = 0;
    for (size_t i = 0; i < before.size(); ++i) {
        REQUIRE(before[i].node == after[i].node);
        const bool in_panel =
            before[i].node == found || contains(*found, before[i].node);
        const double expected_dx = in_panel ? dx : 0.0;
        const double expected_dy = in_panel ? dy : 0.0;
        INFO("node " << before[i].node->name);
        CHECK(after[i].left - before[i].left == expected_dx);
        CHECK(after[i].top - before[i].top == expected_dy);
        if (in_panel) ++moved;
    }
    CHECK(moved == inside + 1);  // the panel and everything under it
}

TEST_CASE("native lowering emits children in Chrome's paint order",
          "[browser-capture][native-lowering]") {
    const auto native = lower_fixture(true);
    REQUIRE(native.design_ir);
    const auto& root = native.design_ir->root;

    // The knob faces establish their own stacking contexts and Chrome ranks
    // them after the in-flow captions. Document order alone would emit them
    // first and a later overlap would paint the wrong node on top — which is
    // why paint order is CONSUMED from Chromium rather than re-derived here.
    // In a tree that order lives among SIBLINGS: the face is a later child of
    // its own knob than the caption is.
    const auto* panel = find_named(root, "div.panel");
    REQUIRE(panel != nullptr);
    REQUIRE_FALSE(panel->children.empty());
    const auto& knob = panel->children[0];
    const int cap = index_where(knob, [](const IRNode& node) {
        return node.name == "div.cap";
    });
    const int face = index_where(knob, [](const IRNode& node) {
        return node.name == "div.face";
    });
    REQUIRE(cap >= 0);
    REQUIRE(face >= 0);
    CHECK(cap < face);

    // Paint order is non-decreasing THROUGH the tree: a parent paints before
    // everything it contains, and siblings paint left to right. That is the
    // hierarchical form of the flat invariant, and it is what a nested painter
    // actually executes.
    const std::function<void(const IRNode&, int)> check_subtree =
        [&](const IRNode& node, int floor) {
            int previous = floor;
            for (const auto& child : node.children) {
                const auto order = attribute(child, "paint_order");
                if (order.empty()) continue;  // a control overlay
                const int value = std::stoi(order);
                INFO("node " << child.name << " paint_order " << value
                             << " under floor " << previous);
                CHECK(value >= previous);
                previous = value;
                check_subtree(child, value);
            }
        };
    check_subtree(root, -2);

    // Within a context that order is carried as z-index, so it survives any
    // consumer that sorts siblings rather than trusting the vector.
    const std::function<void(const IRNode&)> check_z = [&](const IRNode& node) {
        int expected = 0;
        for (const auto& child : node.children) {
            if (child.attributes.count("paint_class") == 0) continue;
            REQUIRE(child.style.z_index);
            CHECK(*child.style.z_index == expected++);
            check_z(child);
        }
    };
    check_z(root);

    // Controls sit on top of the design they belong to, so they come last.
    const int last_painted = index_where(root, [](const IRNode& node) {
        return node.audio_widget != pulp::view::AudioWidgetType::none;
    });
    REQUIRE(last_painted >= 0);
    for (size_t i = static_cast<size_t>(last_painted);
         i < root.children.size(); ++i) {
        CHECK(root.children[i].audio_widget !=
              pulp::view::AudioWidgetType::none);
    }
}

TEST_CASE("every lowered node carries a stable anchor",
          "[browser-capture][native-lowering]") {
    // An agent's edit is stored against an anchor and replayed after the design
    // is re-captured. An anchor keyed on a position in the capture's own
    // serialization identifies the node within one capture, which is the one
    // job it does not have.
    const auto native = lower_fixture(true);
    REQUIRE(native.design_ir);
    const auto& root = native.design_ir->root;

    int lowered = 0;
    std::set<std::string> unique;
    for (const auto& entry : composed(root)) {
        if (entry.node->attributes.count("paint_class") == 0) continue;
        ++lowered;
        INFO("node " << entry.node->name);
        REQUIRE(entry.node->stable_anchor_id);
        CHECK_FALSE(entry.node->stable_anchor_id->empty());
        // NOT `path`. `AnchorStrategy::path` is an existing, different scheme
        // — `Type[idx]` over the IR's own node types, no prefix — so a
        // consumer that re-derived one against these anchors would compute
        // `frame[0]/frame[0]` and match nothing. The name is asserted, and
        // asserted to be distinct, because nothing re-derives it today and a
        // silent collision would surface only once something did.
        CHECK(entry.node->anchor_strategy.value_or("") == "capture-path");
        CHECK(entry.node->anchor_strategy.value_or("") != "path");
        // Distinct nodes must not collide, or the tweaks layer applies a human
        // edit to whichever node it happened to find first.
        unique.insert(*entry.node->stable_anchor_id);
    }
    CHECK(lowered > 0);
    CHECK(static_cast<int>(unique.size()) == lowered);

    // It is a readable DOM path, so a human reviewing a tweaks file can tell
    // what was edited without resolving it against a capture.
    const auto* drive = find_by_text(root, "DRIVE");
    REQUIRE(drive != nullptr);
    CHECK(*drive->stable_anchor_id ==
          "capture:html[0]/body[0]/div.panel[0]/div.knob[0]/div.cap[0]/"
          "#text[0]");
    const auto* panel = find_named(root, "div.panel");
    REQUIRE(panel != nullptr);
    CHECK(contains(*panel, drive));
    CHECK(drive->stable_anchor_id->find(*panel->stable_anchor_id) == 0);

    // Same design, captured again: the same anchors.
    const auto again = lower_fixture(true);
    REQUIRE(again.design_ir);
    CHECK(anchors(again.design_ir->root) == anchors(root));
}

TEST_CASE("a text node does not repaint its element's box",
          "[browser-capture][native-lowering]") {
    const auto native = lower_fixture(true);
    REQUIRE(native.design_ir);
    const auto* drive = find_by_text(native.design_ir->root, "DRIVE");
    REQUIRE(drive != nullptr);

    // A text run's computed style IS its parent element's. Folding the box half
    // onto it would paint a second copy of the parent's background, border and
    // shadow inside the caption's own rectangle — visible as a dark slab behind
    // every label, and invisible to any test that only counts nodes.
    CHECK_FALSE(drive->style.background_color.has_value());
    CHECK_FALSE(drive->style.background_gradient.has_value());
    CHECK(drive->style.box_shadow.empty());
    CHECK_FALSE(drive->style.border_width.has_value());
    // It keeps the typography it legitimately inherits.
    CHECK(drive->style.color.has_value());
    CHECK(drive->style.font_family.has_value());
    CHECK(drive->style.font_size.has_value());

    // The fixture's caption element carries no fill of its own, so the checks
    // above hold even if the box half WERE folded on. A label over a decorated
    // slab is the case the concern is about, and the parent's decorations are
    // asserted present first — otherwise this is four more absences over an
    // element that never had anything to copy.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV slab, 4 #text "Level".
    // The text run's style row IS the slab's, which is what Chrome serializes.
    const std::string plain = "[11,11,11,11,11,11,11,11,14]";
    const std::string slab_row = "[31,32,33,34,34,34,34,35,14]";
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,28]",
            .node_types = "[9,1,1,1,3]",
            .parents = "[-1,0,1,2,3]",
            .attributes = "[[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4]",
            .styles = "[" + plain + "," + plain + "," + plain + "," +
                      slab_row + "," + slab_row + "]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[10,10,120,40],[14,14,80,20]]",
            .paint_orders = "[0,1,1,2,3]",
            .texts = "[-1,-1,-1,-1,30]",
            .computed_names =
                R"(["background-color","background-image","box-shadow",)"
                R"("border-top-width","border-right-width",)"
                R"("border-bottom-width","border-left-width","color",)"
                R"("display"])",
        },
        "decorated-label");

    const auto* slab = find_named(lowered.root, "div");
    REQUIRE(slab != nullptr);
    CHECK(slab->style.background_color.has_value());
    CHECK(slab->style.background_gradient.has_value());
    CHECK_FALSE(slab->style.box_shadow.empty());
    REQUIRE(slab->style.border_width.has_value());
    CHECK(*slab->style.border_width == 3.0f);

    const auto* label = find_by_text(lowered.root, "Level");
    REQUIRE(label != nullptr);
    CHECK_FALSE(label->style.background_color.has_value());
    CHECK_FALSE(label->style.background_gradient.has_value());
    CHECK(label->style.box_shadow.empty());
    CHECK_FALSE(label->style.border_width.has_value());
    CHECK(label->style.color.has_value());
}

TEST_CASE("native lowering reports a per-class census",
          "[browser-capture][native-lowering]") {
    const auto native = lower_fixture(true);
    REQUIRE(native.design_ir);
    const auto& root = native.design_ir->root;

    const auto number = [&root](const char* key) {
        const auto value = attribute(root, key);
        REQUIRE_FALSE(value.empty());
        return std::stoi(value);
    };
    const int painted = number("native_painted_nodes");
    const int lowered = number("native_nodes_lowered");
    const int native_nodes = number("native_nodes_native");
    const int image_asset = number("native_nodes_image_asset");
    const int fallback = number("native_nodes_element_capture_fallback");

    CHECK(painted == 12);              // every layout object Chrome reported
    CHECK(lowered == 11);              // less the document node itself
    CHECK(native_nodes + image_asset + fallback == lowered);
    CHECK(number("native_nodes_text") == 2);
    // This fixture is pure CSS, so it is entirely drawable — the claim the
    // whole plan rests on, asserted rather than assumed.
    CHECK(native_nodes == 11);
    CHECK(number("native_nodes_missing_paint_order") == 0);

    // The census counts the nodes actually emitted, not a hopeful number.
    const auto emitted = count_nodes(root, [](const IRNode& node) {
        return node.attributes.count("paint_class") != 0;
    });
    CHECK(emitted == lowered);

    // The SHAPE is a number too. A depth of 1 is the flattened lowering that
    // an agent cannot edit a section of, and it would otherwise pass every
    // count above — so the census reports it and a reviewer sees it.
    CHECK(number("native_tree_root_children") == 1);   // <html>
    CHECK(number("native_tree_depth") == 6);           // …/div.cap/#text
    // Nothing in this design paints before its own parent, and nesting it
    // reordered no overlapping pair against Chrome, so neither diagnostic is
    // recorded at all.
    CHECK(attribute(root, "native_nodes_hoisted").empty());
    CHECK(attribute(root, "native_nodes_overlapping_reorders").empty());
}

TEST_CASE("the faithful capture stays the A-side of the A/B",
          "[browser-capture][native-lowering]") {
    // Default options must be byte-for-byte the pipeline that shipped: a
    // capture backdrop with control overlays and nothing else. Native lowering
    // is opt-in precisely so the picture remains the permanent CI oracle.
    const auto capture = lower_fixture(false);
    REQUIRE(capture.design_ir);
    const auto& root = capture.design_ir->root;

    CHECK(any_capture_node(root));
    CHECK(attribute(root, "asset_ref") == "reference:browser");
    CHECK(attribute(root, "native_nodes_lowered").empty());
    for (const auto& child : root.children) {
        const bool is_capture =
            child.render_mode == NodeRenderMode::faithful_capture;
        const bool is_control =
            child.audio_widget != pulp::view::AudioWidgetType::none;
        CHECK((is_capture || is_control));
    }
}

TEST_CASE("a control over a native panel restates its body contract",
          "[browser-capture][native-lowering]") {
    // The value-geometry-vs-body split used to be enforced by the bitmap's
    // EXISTENCE. Remove the bitmap without re-stating it and every control
    // paints an opaque default body over the design it was placed on.
    const auto native = lower_fixture(true);
    REQUIRE(native.design_ir);
    int controls = 0;
    for (const auto& child : native.design_ir->root.children) {
        if (child.audio_widget == pulp::view::AudioWidgetType::none) continue;
        ++controls;
        CHECK(attribute(child, "designed_body") == "underlay");
    }
    CHECK(controls == 2);

    const auto capture = lower_fixture(false);
    REQUIRE(capture.design_ir);
    for (const auto& child : capture.design_ir->root.children) {
        if (child.audio_widget == pulp::view::AudioWidgetType::none) continue;
        CHECK(attribute(child, "designed_body") == "capture");
    }
}

// ── Cases the committed Chrome fixture cannot reach ─────────────────────────
//
// The fixture is pure CSS with nothing hidden, nothing unranked and nothing
// collapsed, so classification, pooling, elision and the diagnostics are
// exercised against hand-built snapshots. That split is deliberate: the cases
// above pin snapshot DECODING against what Chrome really serializes, and these
// pin the tree logic layered on top of the same loader.

TEST_CASE("an svg with no captured paint refuses rather than inventing one",
          "[browser-capture][native-lowering][svg]") {
    // A capture taken before the protocol collected `fill` / `stroke` carries
    // the geometry and no colour for it. SVG's own default fill is black, so
    // defaulting would paint a black icon on a dark panel — a wrong picture
    // that reads as a rendering bug rather than as a stale capture. The subtree
    // stays pooled and the reason says which of the two it is.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 svg, 4 path, 5 path
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,4,5,5]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,3]",
            .attributes = "[[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,100,100],[0,0,100,100],[0,0,100,100],"
                      "[10,10,50,50],[12,12,10,10],[30,30,10,10]]",
            .paint_orders = "[0,1,1,2,3,4]",
        },
        "svg");
    const auto& counts = lowered.counts;
    const auto& root = lowered.root;
    CHECK(counts.painted == 6);
    CHECK(counts.skipped_non_visual == 1);      // the document node
    CHECK(counts.element_capture_fallback == 1);
    // Both <path> children are covered by the captured <svg> above them.
    // Emitting them too would draw the same artwork twice, once wrongly.
    CHECK(counts.pooled_into_fallback == 2);
    CHECK(counts.lowered == 3);                 // html, body, svg
    CHECK(counts.native == 2);

    const auto* svg = find_node(root, [](const IRNode& node) {
        return attribute(node, "paint_class") == "element-capture-fallback";
    });
    REQUIRE(svg != nullptr);
    CHECK(attribute(*svg, "capture_fallback_element") == "svg");
    CHECK(attribute(*svg, "capture_fallback_reason") == "svg-paint-unavailable");
    // Pooling removes the shape children; it must not also strip the ancestry
    // that says WHERE the artwork sits.
    const auto* body = find_named(root, "body");
    REQUIRE(body != nullptr);
    CHECK(contains(*body, svg));
}

TEST_CASE("pooling reaches through a plain element inside the capture",
          "[browser-capture][native-lowering]") {
    // `<g>` is how real SVG groups its shapes, so the depth at which a shape
    // sits under its `<svg>` is arbitrary. Pooling therefore has to be an
    // ANCESTOR question: a parent-only test pools the `<g>` and then emits the
    // `<path>` natively ON TOP of the raster the `<svg>` was captured as, which
    // is the one outcome the capture-fallback class exists to prevent.
    //
    // The intermediate is deliberately NOT another `<svg>`: an inner `<svg>` is
    // itself capture-only, so it would pool under either rule and prove nothing.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 svg, 4 g, 5 path
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,4,15,5]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,4]",
            .attributes = "[[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,100,100],[0,0,100,100],[0,0,100,100],"
                      "[10,10,50,50],[12,12,30,30],[14,14,10,10]]",
            .paint_orders = "[0,1,1,2,3,4]",
        },
        "svg-group");
    const auto& counts = lowered.counts;
    const auto& root = lowered.root;

    CHECK(counts.element_capture_fallback == 1);
    CHECK(counts.pooled_into_fallback == 2);  // the <g> AND the <path> under it
    CHECK(counts.lowered == 3);               // html, body, svg
    CHECK(counts.native == 2);                // html, body

    // Said as the thing that actually goes wrong: no shape may be drawn over
    // the raster that already contains it.
    const auto drawn_over_the_raster =
        count_nodes(root, [](const IRNode& node) {
            const auto tag = attribute(node, "source_tag");
            return tag == "g" || tag == "path";
        });
    CHECK(drawn_over_the_raster == 0);

    // Same document, but Chrome ranks the shapes BEFORE the `<svg>` that
    // contains them, so the walk reaches them first. Pooling is answered from
    // the document tree for exactly this reason: an answer memoized in visit
    // order would record "not under a capture" for the whole chain and then
    // keep giving that answer once the `<svg>` finally arrived.
    const auto reversed = lower_snapshot(
        {
            .node_names = "[0,1,2,4,15,5]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,4]",
            .attributes = "[[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,100,100],[0,0,100,100],[0,0,100,100],"
                      "[10,10,50,50],[12,12,30,30],[14,14,10,10]]",
            // svg 4, g 3, path 2 — the shapes are visited first.
            .paint_orders = "[0,1,1,4,3,2]",
        },
        "svg-group-reversed");
    CHECK(reversed.counts.pooled_into_fallback == 2);
    CHECK(reversed.counts.lowered == 3);
    CHECK(count_nodes(reversed.root, [](const IRNode& node) {
              const auto tag = attribute(node, "source_tag");
              return tag == "g" || tag == "path";
          }) == 0);
}

// ── Inline <svg> ────────────────────────────────────────────────────────────
// An icon is geometry, not a picture: its shapes lower to vector nodes drawn
// from path data, so the panel scales, recolours, and carries no raster.
//
// Every case below reads ONE real Chromium capture
// (test/fixtures/browser-capture-svg-icons) rather than a hand-built snapshot,
// because the whole premise is that the browser resolved the paint —
// `currentColor`, a stylesheet rule, an opacity — and a fixture written by hand
// would agree with the parser by construction about what it resolved to. The
// page is deliberately awkward: non-square viewBoxes, a stroke AND a fill on
// one path, a compound even-odd ring, and two icons that must REFUSE.

namespace {

/// Vector nodes, in composed order, under the whole tree.
std::vector<const IRNode*> vector_nodes(const IRNode& root) {
    std::vector<const IRNode*> found;
    const std::function<void(const IRNode&)> walk = [&](const IRNode& node) {
        for (const auto& child : node.children) {
            if (child.type == "path" && child.attributes.count("path_data"))
                found.push_back(&child);
            walk(child);
        }
    };
    walk(root);
    return found;
}

const IRNode* vector_from(const IRNode& root, std::string_view path_data) {
    for (const auto* node : vector_nodes(root))
        if (attribute(*node, "path_data") == path_data) return node;
    return nullptr;
}

}  // namespace

TEST_CASE("an svg icon's shapes lower to vector nodes, not to a capture",
          "[browser-capture][native-lowering][svg]") {
    const auto lowered = lower_capture("browser-capture-svg-icons");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    // Four of the six icons draw; the last two refuse for reasons the case
    // below pins by name.
    CHECK(attribute(root, "native_svg_lowered") == "4");
    CHECK(attribute(root, "native_svg_refused") == "2");

    // The stroke-only waveform: authored `d` reaches the node verbatim, and
    // the stroke Chrome resolved on it comes with the width it was authored in
    // — in the viewBox's user units, which is the space the path data is in.
    const auto* wave = vector_from(root, "M1 15 L5 3 L9 13 L13 1 L17 11 L23 6");
    REQUIRE(wave != nullptr);
    CHECK(attribute(*wave, "svg_stroke") == "rgb(232, 181, 82)");
    CHECK(attribute(*wave, "svg_stroke_width") == "1.8");
    // A shape with no fill must SAY so. SVG's own default fill is opaque
    // black and the renderer's default matches it, so an absent `svg_fill`
    // here does not mean unfilled — it paints a solid black slab inside the
    // stroke that is meant to be the whole icon. Measured, not reasoned: the
    // first render of this fixture did exactly that.
    CHECK(attribute(*wave, "svg_fill") == "none");
    // The viewBox is what turns user units into the icon's box, and it is NOT
    // square — a square one would let a wrong axis pass unnoticed.
    CHECK(attribute(*wave, "svg_viewbox") == "0 0 24 16");

    // One path carrying BOTH roles at once, which is the case a fill-only or
    // stroke-only reader gets half right.
    const auto* filled = vector_from(root, "M2 18 L10 2 L18 18 Z");
    REQUIRE(filled != nullptr);
    CHECK(attribute(*filled, "svg_fill") == "rgb(74, 144, 212)");
    CHECK(attribute(*filled, "svg_stroke") == "rgb(255, 255, 255)");
    CHECK(attribute(*filled, "svg_stroke_width") == "1.2");
}

TEST_CASE("the browser's resolved paint is what reaches a vector node",
          "[browser-capture][native-lowering][svg]") {
    const auto lowered = lower_capture("browser-capture-svg-icons");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    // `fill="currentColor"` on a `<rect>`: the colour lives on the DIV around
    // the icon, so nothing in the SVG markup names it. Reading the authored
    // attribute back would carry the literal string `currentColor` into the
    // IR, where it parses as no colour at all.
    const auto* themed = find_node(root, [](const IRNode& node) {
        return node.type == "path" &&
               attribute(node, "svg_fill") == "rgb(124, 214, 193)";
    });
    INFO("currentColor must arrive as the .cell colour #7cd6c1");
    REQUIRE(themed != nullptr);
    CHECK(attribute(*themed, "source_tag") == "rect");

    // A stylesheet rule (`.themed path { fill: … }`) with no presentation
    // attribute anywhere on the element.
    const auto* styled = vector_from(root, "M2 13 L10 2 L18 13 Z");
    REQUIRE(styled != nullptr);
    CHECK(attribute(*styled, "svg_fill") == "rgb(200, 106, 208)");
    CHECK(attribute(*styled, "svg_stroke") == "rgb(245, 240, 255)");

    // `fill-opacity` is a separate property from the colour; folded into the
    // alpha so a consumer that only understands a CSS colour still gets the
    // right pixel. Its sibling above shares the same rule at full opacity, so
    // the two differ ONLY in the alpha — a fold that silently dropped would
    // make them identical.
    const auto* faded = vector_from(root, "M6 13 L10 7 L14 13 Z");
    REQUIRE(faded != nullptr);
    CHECK(attribute(*faded, "svg_fill") == "rgba(200, 106, 208, 0.45)");
}

TEST_CASE("svg primitives lower through the same path data as a <path>",
          "[browser-capture][native-lowering][svg]") {
    const auto lowered = lower_capture("browser-capture-svg-icons");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    const auto by_tag = [&root](std::string_view tag) -> const IRNode* {
        for (const auto* node : vector_nodes(root))
            if (attribute(*node, "source_tag") == tag) return node;
        return nullptr;
    };

    // `<circle cx="13" cy="1" r="1.6">`. Two half-arcs, because one full-turn
    // arc is degenerate — its start and end coincide, so no ellipse is
    // determined and it renders as nothing.
    const auto* circle = by_tag("circle");
    REQUIRE(circle != nullptr);
    CHECK(attribute(*circle, "path_data") ==
          "M11.4 1 A1.6 1.6 0 0 1 14.6 1 A1.6 1.6 0 0 1 11.4 1 Z");
    CHECK(attribute(*circle, "svg_fill") == "rgb(212, 84, 74)");

    // `<rect x="21" y="5" width="9" height="10" rx="2">`: a missing `ry` takes
    // `rx`, and the corners become arcs rather than being dropped square.
    const auto* rect = by_tag("rect");
    REQUIRE(rect != nullptr);
    CHECK(attribute(*rect, "path_data") ==
          "M23 5 H28 A2 2 0 0 1 30 7 V13 A2 2 0 0 1 28 15 H23 A2 2 0 0 1 21 13"
          " V7 A2 2 0 0 1 23 5 Z");

    // `<polygon points="3,22 8,14 13,22">` closes; a `<polyline>` would not.
    const auto* polygon = by_tag("polygon");
    REQUIRE(polygon != nullptr);
    CHECK(attribute(*polygon, "path_data") == "M3 22 L8 14 L13 22 Z");

    // The compound ring: outer circle plus an inner contour wound the same
    // way. Under nonzero winding the hole fills solid and the icon is a disc,
    // so the rule has to survive the lowering.
    const auto* ring = find_node(root, [](const IRNode& node) {
        return attribute(node, "svg_fill_rule") == "evenodd";
    });
    REQUIRE(ring != nullptr);
    CHECK(attribute(*ring, "svg_fill") == "rgb(99, 179, 237)");
}

TEST_CASE("an svg the vector lowering cannot draw says which construct refused",
          "[browser-capture][native-lowering][svg]") {
    const auto lowered = lower_capture("browser-capture-svg-icons");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    // The residual is meant to be a LIST, not a total: a design's remaining
    // can't-draw work is "one paint server and one group transform", which is
    // actionable, where "two SVGs failed" is not.
    std::vector<std::string> reasons;
    const std::function<void(const IRNode&)> walk = [&](const IRNode& node) {
        for (const auto& child : node.children) {
            if (attribute(child, "capture_fallback_element") == "svg")
                reasons.push_back(attribute(child, "capture_fallback_reason"));
            walk(child);
        }
    };
    walk(root);
    std::sort(reasons.begin(), reasons.end());
    CHECK(reasons ==
          std::vector<std::string>{"svg-paint-reference", "svg-transform"});

    // A refused subtree must not leak half of itself: the `<rect>` filled from
    // `<defs>` and the one inside the rotated `<g>` are both still pooled, so
    // nothing paints on top of the captured element.
    for (const auto* node : vector_nodes(root)) {
        INFO("vector node " << attribute(*node, "path_data"));
        CHECK(attribute(*node, "svg_fill") != "rgb(143, 214, 148)");
    }
}

TEST_CASE("each refusal names the construct that caused it",
          "[browser-capture][native-lowering][svg]") {
    // A second real capture, one icon per refusal, because the residual is
    // meant to be a LIST of constructs a reader can act on. Each of these
    // draws something visibly different from what the vector lowering could
    // produce, which is why the honest answer is the captured element:
    //   <text>            — no shape vocabulary for glyphs
    //   <switch>          — renders ONE child, so a group walk draws too much
    //   stroke-dasharray  — drawn solid it is a different picture
    //   <g opacity>       — composited as a unit, not per shape
    //   width="50%"       — resolves against a viewport the synthesis lacks
    //
    // The sixth icon in the fixture, `preserveAspectRatio="none"`, is NOT one
    // of them: a stretch is a scale per axis, which the renderer can build
    // from the same box and viewBox it already has. It stays in this fixture
    // as the near-miss that proves the refusal list is a list of constructs
    // rather than of attribute names — asserted below.
    const auto lowered = lower_capture("browser-capture-svg-refusals");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    CHECK(attribute(root, "native_svg_lowered") == "1");
    CHECK(attribute(root, "native_svg_refused") == "5");

    std::map<std::string, std::string> refusals;  // reason → detail
    const std::function<void(const IRNode&)> walk = [&](const IRNode& node) {
        for (const auto& child : node.children) {
            if (attribute(child, "capture_fallback_element") == "svg") {
                refusals[attribute(child, "capture_fallback_reason")] =
                    attribute(child, "capture_fallback_detail");
            }
            walk(child);
        }
    };
    walk(root);

    CHECK(refusals["svg-dashed-stroke"] == "circle");
    CHECK(refusals["svg-group-opacity"] == "g");
    CHECK(refusals["svg-shape-geometry"] == "rect");
    // Two different constructs share the `element` reason, so the DETAIL is
    // the only thing that separates them — a reason alone would collapse
    // "add a shape kind" and "this can never be a shape" into one line.
    CHECK(refusals.count("svg-element") == 1);

    std::vector<std::string> element_details;
    const std::function<void(const IRNode&)> details = [&](const IRNode& node) {
        for (const auto& child : node.children) {
            if (attribute(child, "capture_fallback_reason") == "svg-element")
                element_details.push_back(
                    attribute(child, "capture_fallback_detail"));
            details(child);
        }
    };
    details(root);
    std::sort(element_details.begin(), element_details.end());
    CHECK(element_details ==
          std::vector<std::string>{"switch", "text"});

    // Nothing from a refused subtree may reach the tree as geometry. The one
    // path that IS here is the stretched icon's `<rect>`, which no longer
    // refuses — so this counts to exactly one rather than to zero, and a
    // regression that let a refused subtree leak a shape still fails it.
    const auto vector_shapes = vector_nodes(root);
    REQUIRE(vector_shapes.size() == 1);
    // The stretch reaches the renderer as an explicit mapping beside the
    // viewBox. Without it the shape lowers and then paints letterboxed —
    // drawable, wrong, and silent, which is worse than the refusal was.
    CHECK(attribute(*vector_shapes.front(), "svg_preserve_aspect_ratio") ==
          "none");
    CHECK(attribute(*vector_shapes.front(), "svg_viewbox") == "0 0 12 12");
    CHECK(attribute(*vector_shapes.front(), "source_tag") == "rect");
}

// ── SVG stroke style and shape opacity ──────────────────────────────────────
// test/fixtures/browser-capture-svg-stroke-style is a real Chromium capture of
// the stroke constructs icon sets actually use. The first three icons are
// Spectr's PEAK, SCULPT and PRESETS glyphs verbatim; the fourth is the Lucide
// convention of declaring the stroke style once on the root `<svg>`.

TEST_CASE("an svg stroke's cap, join and miter limit reach the IR",
          "[browser-capture][native-lowering][svg]") {
    const auto lowered = lower_capture("browser-capture-svg-stroke-style");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    // PEAK: ten 1.3-unit ticks. Butt caps cut every tick short by the
    // half-disc a round cap adds at each end, which reads as a lighter icon.
    const auto* peak =
        vector_from(root, "M 3 20 L 3 14 M 7 20 L 7 10 M 11 20 L 11 6 M 15 20 L 15 12 "
                          "M 19 20 L 19 8 M 1 14 L 5 14 M 5 10 L 9 10 M 9 6 L 13 6 "
                          "M 13 12 L 17 12 M 17 8 L 21 8");
    REQUIRE(peak != nullptr);
    CHECK(attribute(*peak, "svg_stroke_linecap") == "round");
    CHECK(attribute(*peak, "svg_stroke_linejoin") == "round");
    // The limit only means something under a miter join.
    CHECK(attribute(*peak, "svg_stroke_miterlimit").empty());

    // SCULPT: one curve, round at both ends.
    const auto* sculpt = vector_from(root, "M 2 14 Q 5 4 9 10 T 16 8 T 22 6");
    REQUIRE(sculpt != nullptr);
    CHECK(attribute(*sculpt, "svg_stroke_linecap") == "round");
    CHECK(attribute(*sculpt, "svg_stroke_linejoin") == "round");

    // Lucide: neither shape declares a cap or join; both inherit the root's.
    for (const char* data :
         {"M2 12 A10 10 0 0 1 22 12 A10 10 0 0 1 2 12 Z", "M12 6 L12 12 L16 14"}) {
        const auto* shape = vector_from(root, data);
        REQUIRE(shape != nullptr);
        CHECK(attribute(*shape, "svg_stroke_linecap") == "round");
        CHECK(attribute(*shape, "svg_stroke_linejoin") == "round");
        CHECK(attribute(*shape, "svg_stroke_width") == "2");
    }

    // A miter join carries its limit, authored or not: SVG's initial value is
    // 4 and a 2D canvas's is 10, so leaving it out changes which corners
    // collapse to a bevel.
    const auto* mitred = vector_from(root, "M2 20 L8 4 L14 20");
    REQUIRE(mitred != nullptr);
    CHECK(attribute(*mitred, "svg_stroke_linecap") == "butt");
    CHECK(attribute(*mitred, "svg_stroke_linejoin") == "miter");
    CHECK(attribute(*mitred, "svg_stroke_miterlimit") == "2");
    // An inline `style` declaration is as authored as an attribute.
    const auto* bevelled = vector_from(root, "M18 20 L24 4 L30 20");
    REQUIRE(bevelled != nullptr);
    CHECK(attribute(*bevelled, "svg_stroke_linejoin") == "bevel");
    // A group's inline style is inherited like its attributes are.
    const auto* squared = vector_from(root, "M4 12 L20 12");
    REQUIRE(squared != nullptr);
    CHECK(attribute(*squared, "svg_stroke_linecap") == "square");
    CHECK(attribute(*squared, "svg_stroke_miterlimit") == "4");

    // `pathLength` and `stroke-dashoffset` change nothing on a solid stroke,
    // and are carried so a dash pattern drawn later measures against them.
    const auto* measured = vector_from(root, "M 4 12 H 20");
    REQUIRE(measured != nullptr);
    CHECK(attribute(*measured, "svg_path_length") == "100");
    CHECK(attribute(*measured, "svg_stroke_dashoffset") == "3");
}

TEST_CASE("an svg shape's own opacity folds into its one paint",
          "[browser-capture][native-lowering][svg]") {
    const auto lowered = lower_capture("browser-capture-svg-stroke-style");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    // PRESETS: three waves at 0.45, 0.7 and 1, stroked in an inherited
    // `rgba(255, 255, 255, 0.85)`. The shape's opacity multiplies the alpha
    // the colour already has rather than replacing it.
    const std::pair<const char*, const char*> waves[] = {
        {"M 2 13 Q 7 13 10 9 Q 13 5 17 5 Q 20 5 22 7", "rgba(255, 255, 255, 0.3825)"},
        {"M 2 11 Q 6 11 9 7 Q 13 3 17 7 Q 20 10 22 10", "rgba(255, 255, 255, 0.595)"},
        {"M 2 9 Q 5 4 9 10 Q 13 15 17 9 Q 20 5 22 6", "rgba(255, 255, 255, 0.85)"},
    };
    for (const auto& [data, stroke] : waves) {
        const auto* wave = vector_from(root, data);
        REQUIRE(wave != nullptr);
        CHECK(attribute(*wave, "svg_stroke") == stroke);
        CHECK(attribute(*wave, "svg_fill") == "none");
        CHECK(attribute(*wave, "svg_stroke_linecap") == "round");
    }

    const auto* faded = vector_from(root, "M2 2 H11 V22 H2 Z");
    REQUIRE(faded != nullptr);
    CHECK(attribute(*faded, "svg_fill") == "rgba(143, 214, 148, 0.5)");
    // `fill-opacity` over a colour that already has an alpha multiplies it.
    const auto* translucent = vector_from(root, "M13 2 H22 V22 H13 Z");
    REQUIRE(translucent != nullptr);
    CHECK(attribute(*translucent, "svg_fill") == "rgba(240, 160, 75, 0.4)");
}

TEST_CASE("svg stroke constructs the lowering cannot draw refuse by name",
          "[browser-capture][native-lowering][svg]") {
    const auto lowered = lower_capture("browser-capture-svg-stroke-style");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    CHECK(attribute(root, "native_svg_lowered") == "8");
    CHECK(attribute(root, "native_svg_refused") == "2");

    std::map<std::string, std::string> refusals; // reason → detail
    const std::function<void(const IRNode&)> walk = [&](const IRNode& node) {
        for (const auto& child : node.children) {
            if (attribute(child, "capture_fallback_element") == "svg") {
                refusals[attribute(child, "capture_fallback_reason")] =
                    attribute(child, "capture_fallback_detail");
            }
            walk(child);
        }
    };
    walk(root);
    // A fill and a stroke under one opacity composite as a layer; per-paint
    // alpha would double-darken where the stroke overlaps the fill.
    CHECK(refusals["svg-shape-opacity"] == "circle");
    // A marker is a `<defs>` reference like a clip or a mask: the line drawn
    // without it loses its arrowhead.
    CHECK(refusals["svg-paint-reference"] == "line");
    CHECK(refusals.size() == 2);
}

TEST_CASE("a captured stroke property outranks the authored attribute",
          "[browser-capture][native-lowering][svg]") {
    // A stylesheet rule can override `stroke-linecap="round"`, and only the
    // browser has seen the stylesheet. When the capture collected the
    // property, Chrome's value wins; when it did not, the attribute is the
    // best evidence there is.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 svg, 4 path
    // strings: 0 #document 1 HTML 2 BODY 3 svg 4 path 5 none
    //   6 rgb(1, 2, 3) 7 butt 8 d 9 "M0 0 L10 10" 10 stroke-linecap 11 round
    //   12 viewBox 13 "0 0 10 10"
    SnapshotSpec spec{
        .node_names = "[0,1,2,3,4]",
        .node_types = "[9,1,1,1,1]",
        .parents = "[-1,0,1,2,3]",
        .attributes = "[[],[],[],[12,13],[8,9,10,11]]",
        .layout_nodes = "[0,1,2,3,4]",
        .styles = "[[5,5,7],[5,5,7],[5,5,7],[5,5,7],[5,6,7]]",
        .bounds = "[[0,0,100,100],[0,0,100,100],[0,0,100,100],"
                  "[10,10,20,20],[10,10,20,20]]",
        .paint_orders = "[0,1,1,2,3]",
        .computed_names = R"(["fill","stroke","stroke-linecap"])",
        .strings = R"J("#document","HTML","BODY","svg","path","none",)J"
                   R"J("rgb(1, 2, 3)","butt","d","M0 0 L10 10",)J"
                   R"J("stroke-linecap","round","viewBox","0 0 10 10")J",
    };
    const auto captured = lower_snapshot(spec, "svg");
    const auto captured_shapes = vector_nodes(captured.root);
    REQUIRE(captured_shapes.size() == 1);
    CHECK(attribute(*captured_shapes.front(), "svg_stroke") == "rgb(1, 2, 3)");
    CHECK(attribute(*captured_shapes.front(), "svg_stroke_linecap") == "butt");

    spec.computed_names = R"(["fill","stroke","cursor"])";
    const auto authored = lower_snapshot(spec, "svg");
    const auto authored_shapes = vector_nodes(authored.root);
    REQUIRE(authored_shapes.size() == 1);
    CHECK(attribute(*authored_shapes.front(), "svg_stroke_linecap") == "round");
}

TEST_CASE("a capture with no SVG paint says so out loud",
          "[browser-capture][native-lowering][svg]") {
    // The same six icons, byte-identical, with ONLY the seven SVG paint
    // columns removed — exactly the shape of a snapshot taken before the
    // capture collected them. Every icon then refuses, and a reader sees a
    // panel with no icons and no error: indistinguishable from the defect this
    // lowering exists to remove. It happened; the whole design lost its icons
    // silently because the capture, not the code, was old.
    //
    // Held against the LIVE fixture in the same case, because the claim is a
    // difference between two inputs and asserting one of them alone would pass
    // just as well if the lowering had stopped working entirely.
    const auto stale = lower_capture("browser-capture-svg-stale-protocol");
    REQUIRE(stale.design_ir);
    const auto live = lower_capture("browser-capture-svg-icons");
    REQUIRE(live.design_ir);

    CHECK(attribute(live.design_ir->root, "native_svg_lowered") == "4");
    CHECK(live.warnings.empty());

    CHECK(stale.design_ir->root.attributes.count("native_svg_lowered") == 0);
    CHECK(attribute(stale.design_ir->root, "native_svg_refused") == "6");
    CHECK(count_nodes(stale.design_ir->root, [](const IRNode& node) {
              return node.attributes.count("path_data") != 0;
          }) == 0);

    // The warning has to name the ACTION, not just the symptom: nothing about
    // the design tells a reader that re-capturing is the fix.
    // On the IR too, not only in the warning: a harness that lowers in-process
    // and dumps `native.ir.json` never sees a CLI print, which is exactly how a
    // whole design's missing icons read as a code failure for a full round of
    // debugging.
    CHECK(attribute(stale.design_ir->root, "native_svg_stale_capture") == "6");
    CHECK(live.design_ir->root.attributes.count("native_svg_stale_capture") == 0);

    REQUIRE(stale.warnings.size() == 1);
    INFO(stale.warnings.front());
    CHECK(stale.warnings.front().find("6 of 6") != std::string::npos);
    CHECK(stale.warnings.front().find("Re-run the browser capture") !=
          std::string::npos);

    // And the per-node reason separates "your capture is old" from "this
    // design uses a construct we cannot draw" — the two have different fixes
    // and only one of them is the caller's.
    const auto* icon = find_node(stale.design_ir->root, [](const IRNode& node) {
        return attribute(node, "capture_fallback_element") == "svg";
    });
    REQUIRE(icon != nullptr);
    CHECK(attribute(*icon, "capture_fallback_reason") ==
          "svg-paint-unavailable");
}

TEST_CASE("a drawn icon's vector nodes sit under it and share its box",
          "[browser-capture][native-lowering][svg]") {
    const auto lowered = lower_capture("browser-capture-svg-icons");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    const auto* wave = vector_from(root, "M1 15 L5 3 L9 13 L13 1 L17 11 L23 6");
    REQUIRE(wave != nullptr);

    // Containment, so an editor grabbing the icon moves its geometry with it.
    const auto* icon = find_node(root, [wave](const IRNode& node) {
        return attribute(node, "source_tag") == "svg" &&
               std::any_of(node.children.begin(), node.children.end(),
                           [wave](const IRNode& child) {
                               return &child == wave;
                           });
    });
    REQUIRE(icon != nullptr);
    CHECK(attribute(*icon, "svg_shapes") == "2");
    CHECK(attribute(*icon, "paint_class") == "native");

    // The shapes share ONE user-coordinate space, so they share ONE box: the
    // `<svg>`'s. Sized to its own bounds instead, each path would rescale by a
    // different factor and the icon would come apart. Offsets are relative to
    // that parent, so the vector node sits exactly on it.
    REQUIRE(wave->style.width);
    REQUIRE(wave->style.height);
    CHECK(*wave->style.width == Catch::Approx(54.0));
    CHECK(*wave->style.height == Catch::Approx(36.0));
    REQUIRE(wave->style.left);
    REQUIRE(wave->style.top);
    CHECK(*wave->style.left == Catch::Approx(0.0));
    CHECK(*wave->style.top == Catch::Approx(0.0));

    // The geometry is drawn, so it must not ALSO be counted as pooled away.
    CHECK(attribute(root, "native_svg_shapes") == "8");
}

TEST_CASE("a drawn icon's vector nodes carry their own Chromium identity",
          "[browser-capture][native-lowering][svg]") {
    // Every other lowered node carries the backend id of the DOM node it
    // draws; a shape must too, or a consumer binding by identity finds the
    // icon's `<svg>` and none of the geometry inside it.
    const auto lowered = lower_capture("browser-capture-svg-icons");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;
    const auto index = CapturedStyleIndex::load(fs::path(PULP_BROWSER_CAPTURE_FIXTURE_ROOT) /
                                                "browser-capture-svg-icons" / "dom-snapshot.json");
    REQUIRE(index);

    const auto shapes = vector_nodes(root);
    REQUIRE(shapes.size() == 8);
    std::set<std::string> identities;
    for (const auto* shape : shapes) {
        const auto backend = attribute(*shape, "backend_node_id");
        INFO(shape->stable_anchor_id.value_or(""));
        REQUIRE_FALSE(backend.empty());
        CHECK(identities.insert(backend).second);
        const auto* icon = find_node(root, [shape](const IRNode& node) {
            return std::any_of(node.children.begin(), node.children.end(),
                               [shape](const IRNode& child) { return &child == shape; });
        });
        REQUIRE(icon != nullptr);
        CHECK(attribute(*icon, "backend_node_id") != backend);
        // The id names the very shape element the node draws: same tag, and
        // a DOM child of the icon's own element.
        int dom_node = -1;
        for (int i = 0; i < index->node_count(); ++i)
            if (index->backend_node_id_of(i) == std::stoi(backend))
                dom_node = i;
        REQUIRE(dom_node >= 0);
        CHECK(index->tag_name(dom_node) == attribute(*shape, "source_tag"));
        CHECK(index->backend_node_id_of(index->parent_of(dom_node)) ==
              std::stoi(attribute(*icon, "backend_node_id")));
    }
}

TEST_CASE("a captured canvas that paints in tree order keeps the panel nested",
          "[browser-capture][native-lowering][paint-order]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV(url bg), 4 CANVAS
    // The panel paints, then the canvas inside it: Chromium's list is the
    // same order a nested tree draws, so flattening would buy no fidelity and
    // would cost the panel its sections.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,6]",
        .node_types = "[9,1,1,1,1]",
        .parents = "[-1,0,1,2,3]",
        .attributes = "[[],[],[],[],[]]",
        .layout_nodes = "[0,1,2,3,4]",
        .styles = "[[11,14],[11,14],[11,14],[12,14],[11,14]]",
        .bounds = "[[0,0,200,100],[0,0,200,100],[0,0,200,100],"
                  "[0,0,200,100],[10,20,80,40]]",
        .paint_orders = "[0,1,1,2,3]",
    };
    IRNode root;
    const auto counts = lower_into(spec, "captured-canvas-in-order", root, {{6, "canvas:6"}});
    REQUIRE(counts.overlapping_reorders == 0);

    const auto path = write_snapshot(build_snapshot(spec), "captured-canvas-auto");
    const auto index = CapturedStyleIndex::load(path);
    fs::remove(path);
    REQUIRE(index);
    IRNode preferred;
    const auto chosen = lower_painted_tree_preferring_hierarchy(*index, 0.0, 0.0, 0.0, preferred,
                                                                {{6, "canvas:6"}});
    CHECK(chosen.flattened_overlapping_reorders == 0);
    CHECK(chosen.max_depth > 1);
    const auto* panel = find_node(
        preferred, [](const IRNode& node) { return attribute(node, "source_tag") == "div"; });
    REQUIRE(panel != nullptr);
    REQUIRE(panel->children.size() == 1);
    CHECK(attribute(panel->children[0], "captured_element") == "canvas");
    CHECK(attribute(panel->children[0], "asset_ref") == "canvas:6");
}

TEST_CASE("a captured canvas that interleaves with another subtree is flattened",
          "[browser-capture][native-lowering][paint-order]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV(url bg), 4 CANVAS in 3,
    //        5 DIV(url bg) beside 3, overlapping the canvas.
    // Chromium paints the first panel, then the second panel, then the canvas
    // nested in the first panel ON TOP of the second. A nested tree draws a
    // subtree contiguously, so the second panel would cover the canvas; no
    // hoist can fix it because the canvas already paints after its parent.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,6,3]",
        .node_types = "[9,1,1,1,1,1]",
        .parents = "[-1,0,1,2,3,2]",
        .attributes = "[[],[],[],[],[],[]]",
        .layout_nodes = "[0,1,2,3,4,5]",
        .styles = "[[11,14],[11,14],[11,14],[12,14],[11,14],[12,14]]",
        .bounds = "[[0,0,200,100],[0,0,200,100],[0,0,200,100],"
                  "[0,0,100,100],[10,20,150,40],[100,0,100,100]]",
        .paint_orders = "[0,1,1,2,5,3]",
    };
    IRNode nested;
    const auto audit = lower_into(spec, "captured-canvas-interleaved", nested, {{6, "canvas:6"}});
    REQUIRE(audit.overlapping_reorders == 1);

    const auto path = write_snapshot(build_snapshot(spec), "captured-canvas-interleaved-auto");
    const auto index = CapturedStyleIndex::load(path);
    fs::remove(path);
    REQUIRE(index);
    IRNode root;
    const auto counts =
        lower_painted_tree_preferring_hierarchy(*index, 0.0, 0.0, 0.0, root, {{6, "canvas:6"}});
    CHECK(counts.flattened_overlapping_reorders == 1);
    CHECK(counts.max_depth == 1);
    int canvas_z = -1;
    int later_panel_z = -1;
    for (const auto& child : root.children) {
        CHECK(child.children.empty());
        REQUIRE(child.style.z_index);
        if (attribute(child, "captured_element") == "canvas")
            canvas_z = *child.style.z_index;
        else if (attribute(child, "paint_order") == "3")
            later_panel_z = *child.style.z_index;
    }
    REQUIRE(canvas_z >= 0);
    REQUIRE(later_panel_z >= 0);
    CHECK(later_panel_z < canvas_z);
}

TEST_CASE("a canvas captured as a viewport plane is placed rather than squeezed",
          "[browser-capture][native-lowering][canvas]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 CANVAS (1px border, 2px padding)
    // The capture holds the canvas as a 400x300 CSS px viewport plane with the
    // bitmap at its page position. Drawn into the canvas box with `fill`, the
    // whole page would shrink into it; the plane must instead sit at the page
    // origin inside the canvas and be clipped to its content box.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3]",
        .node_types = "[9,1,1,1]",
        .parents = "[-1,0,1,2]",
        .attributes = "[[],[],[],[]]",
        .layout_nodes = "[0,1,2,3]",
        .styles = "[[4,5,5,5,5,5,5,5,5],[4,5,5,5,5,5,5,5,5],"
                  "[4,5,5,5,5,5,5,5,5],[4,6,6,6,6,7,7,7,7]]",
        .bounds = "[[0,0,400,300],[0,0,400,300],[0,0,400,300],"
                  "[20,79.4375,106,66]]",
        .paint_orders = "[0,1,1,2]",
        .computed_names = R"(["display","border-left-width","border-top-width",)"
                          R"("border-right-width","border-bottom-width","padding-left",)"
                          R"("padding-top","padding-right","padding-bottom"])",
        .strings = R"J("#document","HTML","BODY","CANVAS","block","0px","1px","2px")J",
    };
    const std::unordered_map<std::string, CapturedLayerExtent> layers{{"canvas:3", {400.0, 300.0}}};

    IRNode root;
    lower_into(spec, "canvas-plane", root, {{3, "canvas:3"}});
    const auto* canvas = find_node(
        root, [](const IRNode& node) { return attribute(node, "captured_element") == "canvas"; });
    REQUIRE(canvas != nullptr);
    // Element-sized behaviour without a plane extent: the picture is the box.
    CHECK(canvas->type == "image");
    CHECK(attribute(*canvas, "asset_ref") == "canvas:3");

    const auto path = write_snapshot(build_snapshot(spec), "canvas-plane-layer");
    const auto index = CapturedStyleIndex::load(path);
    fs::remove(path);
    REQUIRE(index);
    IRNode placed_root;
    lower_painted_tree(*index, 0.0, 0.0, 0.0, placed_root, {{3, "canvas:3"}}, false, layers);
    const auto* box = find_node(placed_root, [](const IRNode& node) {
        return attribute(node, "captured_element") == "canvas";
    });
    REQUIRE(box != nullptr);
    CHECK(box->type == "frame");
    CHECK(box->attributes.count("asset_ref") == 0);
    REQUIRE(box->children.size() == 1);
    const auto& plane = box->children[0];
    CHECK(plane.type == "image");
    CHECK(attribute(plane, "asset_ref") == "canvas:3");
    CHECK(plane.stable_anchor_id.value_or("") == box->stable_anchor_id.value_or("") + "/layer[0]");
    // The plane's page origin, expressed against the canvas padding box
    // (border box origin plus the 1px border).
    CHECK(*plane.style.left == Catch::Approx(-21.0));
    CHECK(*plane.style.top == Catch::Approx(-80.4375));
    CHECK(*plane.style.width == Catch::Approx(400.0));
    CHECK(*plane.style.height == Catch::Approx(300.0));
    // Clipped to the content box in page coordinates: border + padding in.
    REQUIRE(plane.style.clip_rect);
    CHECK(plane.style.clip_rect->x == Catch::Approx(23.0));
    CHECK(plane.style.clip_rect->y == Catch::Approx(82.4375));
    CHECK(plane.style.clip_rect->width == Catch::Approx(100.0));
    CHECK(plane.style.clip_rect->height == Catch::Approx(60.0));
}

TEST_CASE("canvas and image elements classify away from native",
          "[browser-capture][native-lowering]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 CANVAS, 4 IMG, 5 DIV(url bg)
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,6,7,3]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,2,2]",
            .attributes = "[[],[],[],[],[8,9],[]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[12,14]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[0,0,116,116],[10,10,20,20],[40,40,60,60]]",
            .paint_orders = "[0,1,1,2,2,2]",
        },
        "assets");
    const auto& counts = lowered.counts;
    const auto& root = lowered.root;
    CHECK(counts.element_capture_fallback == 1);  // <canvas>: no styles to draw
    CHECK(counts.image_asset == 2);               // <img> and the url() fill
    CHECK(counts.native == 2);                    // html, body
    CHECK(counts.pooled_into_fallback == 0);      // the canvas has no children

    const auto* image = find_node(root, [](const IRNode& node) {
        return node.type == "image";
    });
    REQUIRE(image != nullptr);
    CHECK(attribute(*image, "src") == "logo.png");
}

TEST_CASE("unsupported gradient repeat distribution becomes an explicit fallback",
          "[browser-capture][native-lowering][background-repeat]") {
    // `round` and `space` change tile geometry/distribution; treating either
    // as ordinary repeat would produce a plausible but wrong grid. The tree
    // must therefore make the gap auditable, while ordinary CSS repeat forms
    // remain native paint.
    struct RepeatCase {
        const char* value;
        int string_index;
        bool fallback;
        int gradient_index;
        const char* expected_detail;
    };
    const std::array cases{
        RepeatCase{"repeat", 10, false, 5, "repeat"},
        RepeatCase{"repeat-x", 11, false, 5, "repeat-x"},
        RepeatCase{"repeat-y", 12, false, 5, "repeat-y"},
        RepeatCase{"no-repeat", 13, false, 5, "no-repeat"},
        RepeatCase{"space", 14, true, 5, "space"},
        RepeatCase{"round", 15, true, 5, "round"},
        RepeatCase{"repeat space", 16, true, 5, "repeat space"},
        RepeatCase{"round no-repeat", 17, true, 5, "round no-repeat"},
        // Per-layer repeat values align with each background-image layer, not
        // with the first gradient's internal comma-separated stop list.
        RepeatCase{"repeat, space", 19, true, 18, "space"},
    };
    for (const auto& probe : cases) {
        DYNAMIC_SECTION(probe.value) {
            const auto lowered = lower_snapshot(
                {
                    .node_names = "[0,1,2,3]",
                    .node_types = "[9,1,1,1]",
                    .parents = "[-1,0,1,2]",
                    .attributes = "[[],[],[],[]]",
                    .layout_nodes = "[0,1,2,3]",
                    .styles = "[[4,10,9],[4,10,9],[4,10,9],[" +
                              std::to_string(probe.gradient_index) + "," +
                              std::to_string(probe.string_index) + ",9]]",
                    .bounds = "[[0,0,100,100],[0,0,100,100],[0,0,100,100],"
                              "[10,10,40,20]]",
                    .paint_orders = "[0,1,1,2]",
                    .computed_names =
                        R"(["background-image","background-repeat","display"])",
                    .strings =
                        R"J("#document","HTML","BODY","DIV","none",)J"
                        R"J("linear-gradient(#f00,#0f0)","background-image",)J"
                        R"J("background-repeat","display","block","repeat",)J"
                        R"J("repeat-x","repeat-y","no-repeat","space","round",)J"
                        R"J("repeat space","round no-repeat",)J"
                        R"J("linear-gradient(#f00,#0f0), linear-gradient(#00f,#fff)",)J"
                        R"J("repeat, space")J",
                },
                "gradient-repeat-" + std::string(probe.value));
            const auto* div = find_node(lowered.root, [](const IRNode& node) {
                return attribute(node, "source_tag") == "div";
            });
            REQUIRE(div != nullptr);
            CHECK((lowered.counts.element_capture_fallback == 1) == probe.fallback);
            if (probe.fallback) {
                CHECK(attribute(*div, "paint_class") == "element-capture-fallback");
                CHECK(attribute(*div, "capture_fallback_reason") == "background-repeat");
                CHECK(attribute(*div, "capture_fallback_detail") == probe.expected_detail);
                CHECK(attribute(*div, "unpainted") == "true");
                CHECK_FALSE(div->style.background_gradient);
                CHECK_FALSE(div->style.background_repeat);
            } else {
                CHECK(attribute(*div, "paint_class") == "native");
                REQUIRE(div->style.background_gradient);
                CHECK(*div->style.background_repeat == probe.value);
            }
        }
    }
}

TEST_CASE("captured canvas lowers as its own integrity-bound image layer",
          "[browser-capture][native-lowering]") {
    // backendNodeId mirrors nodeName in this compact fixture, so the canvas is
    // backend node 6. The browser capture owns the bytes; tree lowering owns
    // only the stable asset reference and exact Chromium box/paint position.
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,6]",
            .node_types = "[9,1,1,1]",
            .parents = "[-1,0,1,2]",
            .attributes = "[[],[],[],[]]",
            .layout_nodes = "[0,1,2,3]",
            .styles = "[[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,200,100],[0,0,200,100],[0,0,200,100],"
                      "[10,20,80,40]]",
            .paint_orders = "[0,1,1,2]",
        },
        "captured-canvas", {{6, "canvas:6"}});

    CHECK(lowered.counts.element_capture_fallback == 0);
    CHECK(lowered.counts.image_asset == 1);
    CHECK(lowered.counts.unpainted_fallback_area == 0.0);

    const auto* canvas = find_node(lowered.root, [](const IRNode& node) {
        return attribute(node, "captured_element") == "canvas";
    });
    REQUIRE(canvas != nullptr);
    CHECK(canvas->type == "image");
    CHECK(attribute(*canvas, "asset_ref") == "canvas:6");
    CHECK(attribute(*canvas, "source_tag") == "canvas");
    REQUIRE(canvas->style.object_fit);
    CHECK(*canvas->style.object_fit == "fill");
    CHECK(canvas->attributes.count("unpainted") == 0);
    REQUIRE(canvas->style.left);
    REQUIRE(canvas->style.top);
    REQUIRE(canvas->style.width);
    REQUIRE(canvas->style.height);
    CHECK(*canvas->style.left == Catch::Approx(10.0));
    CHECK(*canvas->style.top == Catch::Approx(20.0));
    CHECK(*canvas->style.width == Catch::Approx(80.0));
    CHECK(*canvas->style.height == Catch::Approx(40.0));
}

TEST_CASE("captured canvas panel follows Chromium's flat paint order",
          "[browser-capture][native-lowering][paint-order]") {
    // Paint order deliberately disagrees with DOM ancestry: the canvas paints
    // before its parent panel, while a later pseudo/background sibling paints
    // after both. A nested native tree must draw a parent before its child and
    // therefore cannot express this list. The baked canvas lane flattens the
    // solved Chromium layers so the captured program is neither covered by its
    // own parent nor reordered around the later overlay.
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,6,3]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,2]",
            .attributes = "[[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[12,14]]",
            .bounds = "[[0,0,200,100],[0,0,200,100],[0,0,200,100],"
                      "[0,0,200,100],[0,0,200,100],[0,0,200,100]]",
            .paint_orders = "[0,1,1,4,2,5]",
        },
        "captured-canvas-flat", {{6, "canvas:6"}},
        /*flatten_to_paint_order=*/true);

    REQUIRE(lowered.root.children.size() == 5);
    int last_z = -1;
    int canvas_index = -1;
    for (std::size_t i = 0; i < lowered.root.children.size(); ++i) {
        const auto& child = lowered.root.children[i];
        REQUIRE(child.style.z_index);
        CHECK(*child.style.z_index > last_z);
        last_z = *child.style.z_index;
        if (attribute(child, "captured_element") == "canvas")
            canvas_index = static_cast<int>(i);
        CHECK(child.children.empty());
    }
    REQUIRE(canvas_index >= 0);
    CHECK(attribute(lowered.root.children[static_cast<std::size_t>(canvas_index)],
                    "asset_ref") == "canvas:6");
    CHECK(lowered.counts.max_depth == 1);
    CHECK(lowered.counts.root_children == 5);
}

TEST_CASE("a fallback that carries no raster says it paints nothing",
          "[browser-capture][native-lowering]") {
    // The classification is honest and the RENDER is empty: nothing attaches a
    // raster to a fallback node, so the frame it emits paints only whatever
    // background the element's own styles carry — for a `<canvas>`, nothing.
    // Left at that, the node is counted among the lowered and reads downstream
    // as handled by a capture. It has to say otherwise on its face.
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,6]",
            .node_types = "[9,1,1,1]",
            .parents = "[-1,0,1,2]",
            .attributes = "[[],[],[],[]]",
            .layout_nodes = "[0,1,2,3]",
            .styles = "[[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,200,100],[0,0,200,100],[0,0,200,100],"
                      "[0,0,40,20]]",
            .paint_orders = "[0,1,1,2]",
        },
        "unpainted-fallback");
    const auto* canvas = find_node(lowered.root, [](const IRNode& node) {
        return attribute(node, "capture_fallback_element") == "canvas";
    });
    REQUIRE(canvas != nullptr);
    CHECK(attribute(*canvas, "unpainted") == "true");
    // 40x20 of it, and nothing else in the document is unpainted.
    CHECK(lowered.counts.unpainted_fallback_area == 800.0);

    // A node that CAN be drawn from styles must not be tarred with it, or the
    // number stops meaning anything.
    const auto* body = find_node(lowered.root, [](const IRNode& node) {
        return attribute(node, "source_tag") == "body";
    });
    REQUIRE(body != nullptr);
    CHECK(body->attributes.count("unpainted") == 0);
}

TEST_CASE("unpainted area separates an icon-sized hole from a panel-sized one",
          "[browser-capture][native-lowering]") {
    // The count cannot rank these and the area can, which is the whole reason
    // the area exists. Measured on the real corpus: forge's EIGHTEEN fallback
    // nodes are inline `<svg>` icons covering 0.4% of the panel, while SPECTR's
    // TWO are full-window `<canvas>` elements covering it twice over. Read as
    // counts, the eighteen look nine times worse than the two.
    const auto icons = lower_snapshot(
        {
            .node_names = "[0,1,2,4,4,4]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,2,2]",
            .attributes = "[[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,400,200],[0,0,400,200],[0,0,400,200],"
                      "[0,0,16,16],[20,0,16,16],[40,0,16,16]]",
            .paint_orders = "[0,1,1,2,3,4]",
        },
        "unpainted-icons");
    const auto panel = lower_snapshot(
        {
            .node_names = "[0,1,2,6]",
            .node_types = "[9,1,1,1]",
            .parents = "[-1,0,1,2]",
            .attributes = "[[],[],[],[]]",
            .layout_nodes = "[0,1,2,3]",
            .styles = "[[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,400,200],[0,0,400,200],[0,0,400,200],"
                      "[0,0,400,200]]",
            .paint_orders = "[0,1,1,2]",
        },
        "unpainted-panel");

    // Three holes against one: the count ranks the icons as the worse design.
    CHECK(icons.counts.element_capture_fallback == 3);
    CHECK(panel.counts.element_capture_fallback == 1);
    // The area ranks them the other way round, which is the true one — 768 px²
    // of a 80,000 px² document against all 80,000 of it.
    CHECK(icons.counts.unpainted_fallback_area == 768.0);
    CHECK(panel.counts.unpainted_fallback_area == 80000.0);
    CHECK(panel.counts.unpainted_fallback_area >
          icons.counts.unpainted_fallback_area * 100.0);
}

TEST_CASE("every element whose pixels are not CSS is captured, not styled",
          "[browser-capture][native-lowering]") {
    // `<canvas>` and `<svg>` are the two the other cases reach. The rest of the
    // set is here because classifying any of them `native` emits an empty
    // styled box where the design has a video, an embedded document, or a
    // formula — a hole nothing else in the pipeline can attribute.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 VIDEO, 4 IFRAME, 5 EMBED,
    //        6 OBJECT, 7 math
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,16,17,18,19,20]",
            .node_types = "[9,1,1,1,1,1,1,1]",
            .parents = "[-1,0,1,2,2,2,2,2]",
            .attributes = "[[],[],[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5,6,7]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14],"
                      "[11,14],[11,14]]",
            .bounds = "[[0,0,300,300],[0,0,300,300],[0,0,300,300],"
                      "[0,0,160,90],[0,100,160,90],[0,200,40,40],"
                      "[60,200,40,40],[120,200,40,40]]",
            .paint_orders = "[0,1,1,2,3,4,5,6]",
        },
        "capture-only-tags");
    CHECK(lowered.counts.element_capture_fallback == 5);
    CHECK(lowered.counts.native == 2);   // html, body — nothing else
    CHECK(lowered.counts.lowered == 7);

    for (const char* tag : {"video", "iframe", "embed", "object", "math"}) {
        INFO("tag " << tag);
        const auto* node = find_node(lowered.root, [tag](const IRNode& entry) {
            return attribute(entry, "capture_fallback_element") == tag;
        });
        REQUIRE(node != nullptr);
        CHECK(attribute(*node, "paint_class") == "element-capture-fallback");
    }
}

TEST_CASE("a fill that is not a gradient needs an asset whatever names it",
          "[browser-capture][native-lowering]") {
    // `image-set()` is the responsive-image idiom a real design system emits,
    // and it is not the only spelling of "this fill is a picture". Testing for
    // `url(` specifically classifies these `native` — a frame with no fill,
    // drawn as nothing, reported as drawn. Gradients are already split off
    // before this point, so ANY surviving `background-image` is an asset.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV image-set(),
    //        4 DIV -webkit-image-set()
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3]",
            .node_types = "[9,1,1,1,1]",
            .parents = "[-1,0,1,2,2]",
            .attributes = "[[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4]",
            .styles = "[[11,14],[11,14],[11,14],[21,14],[22,14]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[10,10,60,60],[80,10,60,60]]",
            .paint_orders = "[0,1,1,2,3]",
        },
        "image-set");
    CHECK(lowered.counts.image_asset == 2);
    CHECK(lowered.counts.native == 2);   // html and body, and nothing else
    CHECK(lowered.counts.lowered == 4);
    CHECK(count_nodes(lowered.root, [](const IRNode& node) {
              return attribute(node, "paint_class") == "image-asset";
          }) == 2);
}

TEST_CASE("a skipped wrapper elides without orphaning what it contained",
          "[browser-capture][native-lowering]") {
    // A zero-area wrapper is not lowered, and its painted descendants have to
    // land on the nearest ancestor that WAS. Reading only the immediate DOM
    // parent finds nothing for them and grafts the whole subtree onto the IR
    // root — the design's structure silently flattened at the first collapsed
    // box, which every count in this file would still agree with.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV.wrap (0×0),
    //        4 DIV.inner, 5 DIV.leaf
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,4]",
            .attributes = "[[],[],[],[23,24],[23,25],[23,26]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[10,10,0,0],[20,20,100,100],[30,30,40,40]]",
            .paint_orders = "[0,1,1,2,3,4]",
        },
        "elided-wrapper");
    const auto& root = lowered.root;
    CHECK(lowered.counts.skipped_empty_box == 1);
    CHECK(lowered.counts.lowered == 4);

    // Nothing escaped to the root: `<html>` is still the only thing there.
    REQUIRE(root.children.size() == 1);
    const auto* body = find_named(root, "body");
    REQUIRE(body != nullptr);
    REQUIRE(body->children.size() == 1);
    CHECK(body->children[0].name == "div.inner");
    REQUIRE(body->children[0].children.size() == 1);
    CHECK(body->children[0].children[0].name == "div.leaf");

    // Eliding is a placement accommodation, not a claim about the document:
    // the anchor still records the wrapper the node really lives in, so an
    // edit stored against it survives the wrapper gaining an area.
    CHECK(*body->children[0].stable_anchor_id ==
          "capture:html[0]/body[0]/div.wrap[0]/div.inner[0]");
}

TEST_CASE("a hidden sibling does not move its neighbour's anchor",
          "[browser-capture][native-lowering]") {
    // The merge layer keys a human's edits off these anchors. An ordinal
    // counted over the PAINTED siblings alone renumbers a node whenever a
    // sibling is hidden — a change to the page's state, not to its structure —
    // and the edit is then applied to the wrong node or reported as a conflict
    // that never happened.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV.item, 4 DIV.item
    const std::string names = "[0,1,2,3,3]";
    const std::string types = "[9,1,1,1,1]";
    const std::string parents = "[-1,0,1,2,2]";
    const std::string attributes = "[[],[],[],[23,27],[23,27]]";

    // The first `.item` is `display: none`, so Chrome never lays it out and it
    // is absent from the layout array while remaining in the document.
    const auto hidden = lower_snapshot(
        {
            .node_names = names,
            .node_types = types,
            .parents = parents,
            .attributes = attributes,
            .layout_nodes = "[0,1,2,4]",
            .styles = "[[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[70,10,50,50]]",
            .paint_orders = "[0,1,1,2]",
        },
        "ordinals-hidden");
    CHECK(hidden.counts.lowered == 3);
    const auto* survivor = find_named(hidden.root, "div.item");
    REQUIRE(survivor != nullptr);
    CHECK(*survivor->stable_anchor_id ==
          "capture:html[0]/body[0]/div.item[1]");

    // The same document with the sibling shown. The surviving node's anchor is
    // the SAME string — which is the whole property, so it is compared against
    // the hidden capture's answer rather than only against a literal.
    const auto shown = lower_snapshot(
        {
            .node_names = names,
            .node_types = types,
            .parents = parents,
            .attributes = attributes,
            .layout_nodes = "[0,1,2,3,4]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[10,10,50,50],[70,10,50,50]]",
            .paint_orders = "[0,1,1,2,3]",
        },
        "ordinals-shown");
    CHECK(shown.counts.lowered == 4);
    const auto* shown_body = find_named(shown.root, "body");
    REQUIRE(shown_body != nullptr);
    REQUIRE(shown_body->children.size() == 2);
    CHECK(*shown_body->children[0].stable_anchor_id ==
          "capture:html[0]/body[0]/div.item[0]");
    CHECK(*shown_body->children[1].stable_anchor_id ==
          *survivor->stable_anchor_id);
}

namespace {

/// A three-item list whose items carry the given attribute rows, in document
/// order. Item k always lays out at the k-th row, so a reorder is expressed by
/// permuting the attribute rows while the positions stay where they were.
///
/// strings: 0 #document 1 HTML 2 BODY 3 OL 4 LI 5 data-pulp-key
///          6 drive 7 tone 8 mix 9 background-image 10 none 11 display
///          12 block 13 data-pulp-id 14 item-drive 15 t"o/ne
LoweredSnapshot lower_list(const std::string& item_attributes, const std::string& name) {
    return lower_snapshot(
        {
            .node_names = "[0,1,2,3,4,4,4]",
            .node_types = "[9,1,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,3,3]",
            .attributes = "[[],[],[],[]," + item_attributes + "]",
            .layout_nodes = "[0,1,2,3,4,5,6]",
            .styles = "[[10,12],[10,12],[10,12],[10,12],[10,12],[10,12],"
                      "[10,12]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[0,0,200,60],[0,0,200,20],[0,20,200,20],"
                      "[0,40,200,20]]",
            .paint_orders = "[0,1,1,2,3,4,5]",
            .strings = R"("#document","HTML","BODY","OL","LI","data-pulp-key",)"
                       R"("drive","tone","mix","background-image","none",)"
                       R"("display","block","data-pulp-id","item-drive","t\"o/ne")",
        },
        name);
}

/// The lowered list items, in the order they sit under the `<ol>`.
std::vector<const IRNode*> list_items(const IRNode& root) {
    const auto* list = find_named(root, "ol");
    REQUIRE(list != nullptr);
    std::vector<const IRNode*> items;
    for (const auto& child : list->children)
        items.push_back(&child);
    return items;
}

std::string key_of(const IRNode& node) {
    const auto found = node.attributes.find("pulp_key");
    return found == node.attributes.end() ? std::string{} : found->second;
}

} // namespace

TEST_CASE("a keyed list item keeps its anchor when the list is reordered",
          "[browser-capture][native-lowering][anchor]") {
    // An edit stored against "the Drive row" must still reach Drive after the
    // list is reordered. A positional anchor names the first row, which after
    // a reverse is Mix, so the edit lands on the wrong item and reports a
    // clean apply. The author key is the identity a reorder preserves.
    const auto before = lower_list("[5,6,13,14],[5,7],[5,8]", "keyed-before");
    const auto after = lower_list("[5,8],[5,7],[5,6,13,14]", "keyed-after");
    CHECK(before.counts.keyed_anchors == 3);
    CHECK(after.counts.keyed_anchors == 3);
    CHECK(before.counts.duplicate_keys.empty());

    std::map<std::string, std::string> anchor_before;
    std::map<std::string, float> top_before;
    for (const auto* item : list_items(before.root)) {
        anchor_before[key_of(*item)] = item->stable_anchor_id.value_or("");
        top_before[key_of(*item)] = item->style.top.value_or(-1.0f);
    }
    CHECK(anchor_before.at("drive") == "capture:html[0]/body[0]/ol[0]/li[key=drive]");

    const auto items_after = list_items(after.root);
    REQUIRE(items_after.size() == 3);
    for (const auto* item : items_after) {
        const auto key = key_of(*item);
        INFO("key " << key);
        REQUIRE(anchor_before.count(key) == 1);
        CHECK(item->stable_anchor_id.value_or("") == anchor_before.at(key));
    }
    // The anchor followed the node, not the slot: Drive moved from the first
    // row to the last and its anchor came with it.
    const auto* drive = items_after.back();
    CHECK(key_of(*drive) == "drive");
    CHECK(drive->style.top.value_or(-1.0f) != top_before.at("drive"));
    // The page-wide source id travels with the node as well.
    CHECK(drive->attributes.at("pulp_id") == "item-drive");
}

TEST_CASE("an unkeyed list keeps positional anchors",
          "[browser-capture][native-lowering][anchor]") {
    // Without a key there is no identity a reorder preserves, so the anchor
    // stays with the position exactly as it did before keys were read.
    const auto lowered = lower_list("[],[],[]", "unkeyed");
    CHECK(lowered.counts.keyed_anchors == 0);
    CHECK(lowered.counts.duplicate_keys.empty());
    std::vector<std::string> got;
    for (const auto* item : list_items(lowered.root)) {
        CHECK(item->attributes.count("pulp_key") == 0);
        got.push_back(item->stable_anchor_id.value_or(""));
    }
    CHECK(got == std::vector<std::string>{"capture:html[0]/body[0]/ol[0]/li[0]",
                                          "capture:html[0]/body[0]/ol[0]/li[1]",
                                          "capture:html[0]/body[0]/ol[0]/li[2]"});
}

TEST_CASE("a duplicated sibling key is reported and falls back to positions",
          "[browser-capture][native-lowering][anchor]") {
    // Two siblings cannot both own "tone". Picking one by document order
    // would make the anchor positional again while still looking keyed, so
    // both colliding siblings take ordinals and the collision is reported.
    const auto lowered = lower_list("[5,6],[5,7],[5,7]", "duplicate-key");
    CHECK(lowered.counts.keyed_anchors == 1);
    CHECK(lowered.counts.duplicate_keys ==
          std::vector<std::string>{"capture:html[0]/body[0]/ol[0] data-pulp-key=\"tone\""});
    std::vector<std::string> got;
    for (const auto* item : list_items(lowered.root))
        got.push_back(item->stable_anchor_id.value_or(""));
    // Ordinals count only the siblings without a usable key, so the unique
    // key does not shift the colliding pair's numbering.
    CHECK(got == std::vector<std::string>{"capture:html[0]/body[0]/ol[0]/li[key=drive]",
                                          "capture:html[0]/body[0]/ol[0]/li[0]",
                                          "capture:html[0]/body[0]/ol[0]/li[1]"});
    // The collision does not erase what the author wrote.
    CHECK(key_of(*list_items(lowered.root)[1]) == "tone");

    // Every anchor is still unique, which is what bindings and the merge
    // layer require of them.
    const auto all = anchors(lowered.root);
    CHECK(std::set<std::string>(all.begin(), all.end()).size() == all.size());
}

namespace {

/// The `<ol>` children of a lowered list, as the update planner receives them.
std::span<const IRNode> list_children(const LoweredSnapshot& lowered) {
    const auto* list = find_named(lowered.root, "ol");
    REQUIRE(list != nullptr);
    return list->children;
}

/// The key order the keyed-list differential fixture declares, before and
/// after its Reorder button runs.
std::pair<std::vector<std::string>, std::vector<std::string>> keyed_fixture_orders() {
    std::ifstream in(fs::path(PULP_BROWSER_CAPTURE_FIXTURE_ROOT) / "import-differential" /
                     "18-keyed-list-panel.identity.json");
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto identity = choc::json::parse(text);
    const auto read = [&](const char* member) {
        std::vector<std::string> keys;
        const auto list = identity[member];
        for (uint32_t i = 0; i < list.size(); ++i)
            keys.emplace_back(list[i].getString());
        return keys;
    };
    return {read("keys"), read("reordered_keys")};
}

/// `lower_list` attribute rows that declare `keys` in document order.
std::string keyed_rows(const std::vector<std::string>& keys) {
    // String-table indices of the keys `lower_list` knows how to spell.
    const std::map<std::string, int> spelled{{"drive", 6}, {"tone", 7}, {"mix", 8}};
    std::string rows;
    for (const auto& key : keys) {
        REQUIRE(spelled.count(key) == 1);
        if (!rows.empty())
            rows += ",";
        rows += "[5," + std::to_string(spelled.at(key)) + "]";
    }
    return rows;
}

} // namespace

TEST_CASE("a keyed list reorder plans moves, not rewrites",
          "[browser-capture][native-lowering][anchor][update]") {
    // Fixture 18's Reorder button reverses a keyed list. Planned over the two
    // lowered child lists, every row must be found again by its anchor and
    // moved: a rewrite (removed + inserted) would tear down Drive's view and
    // rebuild it from scratch, and a retain-in-place would leave Mix's view
    // showing Drive's content.
    const auto [keys, reordered] = keyed_fixture_orders();
    REQUIRE(keys.size() == 3);
    REQUIRE(reordered == std::vector<std::string>(keys.rbegin(), keys.rend()));
    const auto before = lower_list(keyed_rows(keys), "fixture-18-before");
    const auto after = lower_list(keyed_rows(reordered), "fixture-18-after");

    const auto old_children = list_children(before);
    const auto new_children = list_children(after);
    const auto plan = pulp::view::plan_design_child_updates(old_children, new_children);
    REQUIRE(plan.keyed);
    CHECK_FALSE(plan.ambiguous_keys);
    // Reversing three rows keeps at most one in place, so two moves is the
    // least work that reaches the new order; nothing is rebuilt.
    CHECK(plan.work == pulp::view::DesignUpdateWorkCounters{1, 2, 0, 0});
    for (const auto& update : plan.updates)
        CHECK(update.key.find("/li[key=") != std::string::npos);

    // Applying the plan to the old anchors reproduces the new order exactly.
    std::vector<std::string> working;
    for (const auto& child : old_children)
        working.push_back(child.stable_anchor_id.value_or(""));
    for (const auto& update : plan.updates) {
        REQUIRE(update.kind != pulp::view::DesignUpdateKind::inserted);
        REQUIRE(update.kind != pulp::view::DesignUpdateKind::removed);
        const auto at = std::find(working.begin(), working.end(), update.key);
        REQUIRE(at != working.end());
        auto value = *at;
        working.erase(at);
        working.insert(working.begin() + static_cast<std::ptrdiff_t>(update.new_index),
                       std::move(value));
    }
    std::vector<std::string> expected;
    for (const auto& child : new_children)
        expected.push_back(child.stable_anchor_id.value_or(""));
    CHECK(working == expected);
}

TEST_CASE("an unkeyed list reorder plans rewrites, not moves",
          "[browser-capture][native-lowering][anchor][update]") {
    // Planted negative for the keyed case above: the same reorder with Drive
    // marked only by `data-pulp-id`, which does not change the anchor. Every
    // anchor is positional, so the planner cannot see that Drive moved. It
    // reports no move at all; the slot Drive left and the slot it arrived in
    // are both rebuilt, because their identity attributes differ.
    const auto before = lower_list("[13,14],[],[]", "unkeyed-before");
    const auto after = lower_list("[],[],[13,14]", "unkeyed-after");
    const auto plan =
        pulp::view::plan_design_child_updates(list_children(before), list_children(after));
    REQUIRE(plan.keyed);
    CHECK(plan.work.moved == 0);
    CHECK(plan.work == pulp::view::DesignUpdateWorkCounters{1, 0, 2, 2});
}

TEST_CASE("a list mixing keyed and unkeyed siblings is reported",
          "[browser-capture][native-lowering][anchor]") {
    // Drive is keyed and its two neighbours are not, so they are numbered
    // li[0] and li[1] over the unkeyed set. Before Drive had its key they were
    // li[1] and li[2]: an edit stored on li[0] for Drive now resolves onto
    // Tone, and that anchor still looks valid. The mix is reported so the
    // moved edit is findable.
    const auto mixed = lower_list("[5,6],[],[]", "mixed");
    CHECK(mixed.counts.keyed_anchors == 1);
    CHECK(mixed.counts.mixed_keyed_siblings ==
          std::vector<std::string>{"capture:html[0]/body[0]/ol[0] li"});

    // Controls: a fully keyed list and a fully unkeyed list carry no
    // positional sibling beside a keyed one, so neither is reported.
    CHECK(lower_list("[5,6],[5,7],[5,8]", "all-keyed").counts.mixed_keyed_siblings.empty());
    CHECK(lower_list("[],[],[]", "unkeyed").counts.mixed_keyed_siblings.empty());
}

TEST_CASE("a duplicated sibling key is reported escaped",
          "[browser-capture][native-lowering][anchor]") {
    // The raw key is author text. Reported verbatim, a quote in it would end
    // the quoted value early and the report would name a different key.
    const auto lowered = lower_list("[5,15],[5,15],[5,8]", "escaped-duplicate");
    // Built outside CHECK: MSVC's preprocessor misreads a raw string literal
    // holding backslashes inside a macro argument (C2017).
    const std::vector<std::string> expected{
        R"(capture:html[0]/body[0]/ol[0] data-pulp-key="t\"o\/ne")"};
    CHECK(lowered.counts.duplicate_keys == expected);
}

TEST_CASE("hiding a middle sibling misapplies no stored edit",
          "[browser-capture][native-lowering]") {
    // The consequence, rather than the mechanism. Three knobs; the MIDDLE one
    // is `display: none` in one capture and visible in the other, and nothing
    // structural changed between them. An ordinal counted over the painted set
    // renumbers MIX from `knob[2]` to `knob[1]` — so an edit stored against MIX
    // silently lands on TONE, and the merge reports a clean apply.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY,
    //        3 DIV.knob 4 #text DRIVE, 5 DIV.knob 6 #text TONE,
    //        7 DIV.knob 8 #text MIX
    const std::string names = "[0,1,2,3,28,3,28,3,28]";
    const std::string types = "[9,1,1,1,3,1,3,1,3]";
    const std::string parents = "[-1,0,1,2,3,2,5,2,7]";
    const std::string attributes =
        "[[],[],[],[23,36],[],[23,36],[],[23,36],[]]";

    const auto hidden = lower_snapshot(
        {
            .node_names = names,
            .node_types = types,
            .parents = parents,
            .attributes = attributes,
            .layout_nodes = "[0,1,2,3,4,7,8]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14],"
                      "[11,14]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[10,10,80,80],[10,10,80,20],"
                      "[190,10,80,80],[190,10,80,20]]",
            .paint_orders = "[0,1,1,2,3,4,5]",
            .texts = "[-1,-1,-1,-1,37,-1,39]",
        },
        "knobs-hidden");
    const auto shown = lower_snapshot(
        {
            .node_names = names,
            .node_types = types,
            .parents = parents,
            .attributes = attributes,
            .layout_nodes = "[0,1,2,3,4,5,6,7,8]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14],"
                      "[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[10,10,80,80],[10,10,80,20],"
                      "[100,10,80,80],[100,10,80,20],"
                      "[190,10,80,80],[190,10,80,20]]",
            .paint_orders = "[0,1,1,2,3,4,5,6,7]",
            .texts = "[-1,-1,-1,-1,37,-1,38,-1,39]",
        },
        "knobs-shown");
    CHECK(hidden.counts.lowered == 6);   // html, body, two knobs, two labels
    CHECK(shown.counts.lowered == 8);    // and the middle knob with its label

    // What an edit is stored against, keyed by the label a human recognises.
    const auto anchor_of_label = [](const IRNode& root) {
        std::map<std::string, std::string> out;
        for (const auto& entry : composed(root)) {
            if (entry.node->text_content.empty()) continue;
            out[entry.node->text_content] =
                entry.node->stable_anchor_id.value_or("<none>");
        }
        return out;
    };
    const auto before = anchor_of_label(hidden.root);
    const auto after = anchor_of_label(shown.root);

    // MIX keeps its ordinal across the sibling appearing, because the tally
    // counts the document's children and not the capture's.
    REQUIRE(before.count("MIX") == 1);
    CHECK(before.at("MIX") ==
          "capture:html[0]/body[0]/div.knob[2]/#text[0]");
    CHECK(after.at("MIX") == before.at("MIX"));
    CHECK(after.at("DRIVE") == before.at("DRIVE"));

    // Said as the failure it prevents: no anchor stored against one label may
    // resolve to a different label after the re-capture.
    std::map<std::string, std::string> label_at_anchor;
    for (const auto& [label, anchor] : after) label_at_anchor[anchor] = label;
    for (const auto& [label, anchor] : before) {
        INFO("anchor " << anchor << " stored against " << label);
        REQUIRE(label_at_anchor.count(anchor) == 1);
        CHECK(label_at_anchor.at(anchor) == label);
    }
}

TEST_CASE("a class list is split on any whitespace, not only a space",
          "[browser-capture][native-lowering]") {
    // Every HTML formatter wraps a long class list across lines, and
    // `prettier-plugin-tailwindcss` reorders one on save, so a tab or a newline
    // between class tokens is ordinary rather than exotic. Splitting on a
    // literal space alone leaves that whitespace INSIDE the node's signature —
    // and inside every anchor derived from it — so reformatting a file that
    // changed nothing renames the node and orphans its stored edits.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY,
    //        3 DIV class="panel<TAB>active", 4 DIV class="<LF>  card  x",
    //        5 DIV class=" panel"  (a template rendering an empty slot first)
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,2,2]",
            .attributes = "[[],[],[],[23,40],[23,41],[23,42]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,300,300],[0,0,300,300],[0,0,300,300],"
                      "[10,10,80,80],[100,10,80,80],[190,10,80,80]]",
            .paint_orders = "[0,1,1,2,3,4]",
        },
        "class-whitespace");
    const auto& root = lowered.root;
    CHECK(lowered.counts.lowered == 5);

    // The tab-separated and the leading-space forms both name the same class
    // the plain form would.
    CHECK(count_nodes(root, [](const IRNode& node) {
              return node.name == "div.panel";
          }) == 2);
    CHECK(find_named(root, "div.card") != nullptr);

    // The two failures this replaces, said directly: whitespace never reaches a
    // name, and an empty leading token never degenerates one to a bare dot.
    CHECK(count_nodes(root, [](const IRNode& node) {
              return node.name.find_first_of(" \t\r\n\f\v") != std::string::npos;
          }) == 0);
    CHECK(count_nodes(root, [](const IRNode& node) {
              return node.name == "div.";
          }) == 0);
}

TEST_CASE("an anchor segment escapes the path's own delimiters",
          "[browser-capture][native-lowering]") {
    // `id` and `class` text is author-controlled and routinely contains the
    // characters the path is built out of. Concatenating it raw makes an anchor
    // that cannot be split back into segments, and — the part that costs a
    // human their edit — lets two different nodes spell the same anchor.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV.a, 4 DIV.b inside it,
    //        5 DIV whose class is literally `a[0]/div.b`,
    //        6 DIV class="w-1/2 p-4"  (the everyday Tailwind spelling)
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3,3]",
            .node_types = "[9,1,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,2,2]",
            .attributes = "[[],[],[],[23,44],[23,45],[23,46],[23,43]]",
            .layout_nodes = "[0,1,2,3,4,5,6]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14],"
                      "[11,14]]",
            .bounds = "[[0,0,300,300],[0,0,300,300],[0,0,300,300],"
                      "[10,10,80,80],[20,20,40,40],[100,10,80,80],"
                      "[190,10,80,80]]",
            .paint_orders = "[0,1,1,2,3,4,5]",
        },
        "anchor-escaping");
    const auto& root = lowered.root;
    CHECK(lowered.counts.lowered == 6);

    // The nested `div.b` and the node whose class merely SPELLS that nesting
    // are different nodes, so they must not be the same anchor. Unescaped they
    // are both `capture:html[0]/body[0]/div.a[0]/div.b[0]`.
    const auto* nested = find_named(root, "div.b");
    const auto* impostor = find_named(root, "div.a[0]/div.b");
    REQUIRE(nested != nullptr);
    REQUIRE(impostor != nullptr);
    CHECK(*nested->stable_anchor_id != *impostor->stable_anchor_id);
    CHECK(*nested->stable_anchor_id ==
          "capture:html[0]/body[0]/div.a[0]/div.b[0]");
    CHECK(*impostor->stable_anchor_id ==
          "capture:html[0]/body[0]/div.a\\[0\\]\\/div.b[0]");

    // A Tailwind fraction is the version of this that ships in real designs.
    const auto* fraction = find_named(root, "div.w-1/2");
    REQUIRE(fraction != nullptr);
    CHECK(*fraction->stable_anchor_id ==
          "capture:html[0]/body[0]/div.w-1\\/2[0]");

    // The invariant the collision breaks, restated over the whole tree.
    const auto all = anchors(root);
    const std::set<std::string> unique(all.begin(), all.end());
    CHECK(unique.size() == all.size());
}

TEST_CASE("a rotated element is not reported as drawn",
          "[browser-capture][native-lowering]") {
    // Snapshot bounds are post-transform, but for a rotation that box is the
    // axis-aligned BOUNDING box and not the element's shape: Chrome reports a
    // 100×20 bar at 45° as an 85×85 square. Drawing the box fills ~3.7× the ink
    // in the wrong outline — and classifying it `native` makes the census claim
    // the panel is fully drawn while it is not.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV rotated 45°,
    //        4 SPAN inside it, 5 DIV scaled 2×
    //
    // The rotated DIV carries a solid background and a shadow, because that is
    // the case the classification exists for: an element whose OWN styles would
    // paint the bounding box. A rotated `<canvas>` proves nothing here — it has
    // no fill to leak.
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,49,3]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,2]",
            .attributes = "[[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[14,11,11,11],[14,11,11,11],[14,11,11,11],"
                      "[14,47,31,33],[14,11,11,11],[14,48,11,11]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[157.5625,157.5625,84.875,84.875],"
                      "[163.21875,161.8125,27.84375,27.828125],"
                      "[95,35,100,100]]",
            .paint_orders = "[0,1,1,2,3,4]",
            .computed_names =
                R"(["display","transform","background-color","box-shadow"])",
        },
        "rotated");
    const auto& root = lowered.root;

    CHECK(lowered.counts.element_capture_fallback == 1);
    // The SPAN inside the rotated box is covered by the raster the box becomes,
    // so it pools rather than drawing over it — the same rule an `<svg>` gets.
    CHECK(lowered.counts.pooled_into_fallback == 1);
    CHECK(lowered.counts.lowered == 4);

    const auto* rotated = find_node(root, [](const IRNode& node) {
        return attribute(node, "paint_class") == "element-capture-fallback";
    });
    REQUIRE(rotated != nullptr);
    CHECK(attribute(*rotated, "capture_fallback_reason") == "transform");

    // `unpainted` is a claim about pixels, so the node has to be stripped of
    // the paint the claim denies. Carrying the fill and the shadow through
    // leaves a consumer painting them into the bounding box — the exact
    // 3.7×-the-ink outline this classification exists to refuse — while the
    // census reports the area as a hole nothing drew.
    CHECK(attribute(*rotated, "unpainted") == "true");
    CHECK_FALSE(rotated->style.background_color.has_value());
    CHECK(rotated->style.box_shadow.empty());
    // The hole stays findable: geometry and ordering are what let a consumer
    // rank it and a human locate it.
    CHECK(rotated->style.width.has_value());
    CHECK(rotated->style.height.has_value());

    // A 2× scale stays native, because ITS bounding box really is its shape.
    // This is why the assumption reads as true until something rotates, so it
    // is pinned rather than left to be rediscovered.
    CHECK(lowered.counts.native == 3);   // html, body, and the scaled div
    const auto* scaled = find_node(root, [](const IRNode& node) {
        return attribute(node, "paint_class") == "native" &&
               node.style.width && *node.style.width == 100.0f;
    });
    REQUIRE(scaled != nullptr);
    // This DIV stays a fallback for TWO independent reasons — 45° is the angle
    // whose bounding box does not determine its rectangle, and the SPAN inside
    // it would have to be un-pooled. The case below separates them.
    CHECK(lowered.counts.rotation_recovered == 0);
}

TEST_CASE("a pure rotation recovers its own box and angle",
          "[browser-capture][native-lowering]") {
    // A rotation is rigid, so the bounding box has not destroyed the shape:
    // `aabb_w = W·cos + H·sin` and `aabb_h = W·sin + H·cos` solve for the
    // rectangle, and the rotated rectangle's centroid IS the box's centre
    // whatever the element pivoted about. Drawing it is strictly better than
    // refusing it — the alternative is a hole where the design has a line.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY,
    //        3 DIV 100×20 rotated 30°, childless — recovered
    //        4 DIV rotated 45°, childless      — refused, ambiguous angle
    //        5 DIV rotated 30° with a child    — recovered, subtree carried
    //        6 SPAN inside 5
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3,49]",
            .node_types = "[9,1,1,1,1,1,1]",
            .parents = "[-1,0,1,2,2,2,5]",
            .attributes = "[[],[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5,6]",
            .styles = "[[14,11],[14,11],[14,11],[14,61],[14,47],[14,61],"
                      "[14,11]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[100,50,96.6025,67.32051],"
                      "[200,200,84.875,84.875],"
                      "[10,300,96.6025,67.32051],"
                      "[20,310,30,20]]",
            .paint_orders = "[0,1,1,2,3,4,5]",
            .computed_names = R"(["display","transform"])",
        },
        "recovered-rotation");
    const auto& root = lowered.root;

    CHECK(lowered.counts.rotation_recovered == 2);
    const auto* bar = find_node(root, [](const IRNode& node) {
        return node.style.transform.has_value();
    });
    REQUIRE(bar != nullptr);
    CHECK(attribute(*bar, "paint_class") == "native");
    CHECK(bar->attributes.count("unpainted") == 0);
    // The authored rectangle, back out of an 96.6×67.3 bounding box.
    REQUIRE(bar->style.width.has_value());
    REQUIRE(bar->style.height.has_value());
    CHECK_THAT(*bar->style.width, Catch::Matchers::WithinAbs(100.0, 0.05));
    CHECK_THAT(*bar->style.height, Catch::Matchers::WithinAbs(20.0, 0.05));
    REQUIRE(bar->style.transform.has_value());
    CHECK(bar->style.transform->rfind("rotate(30", 0) == 0);
    // Centred on the box Chrome reported, which is what makes `transform-origin`
    // something this recovery never has to know.
    REQUIRE(bar->style.left.has_value());
    REQUIRE(bar->style.top.has_value());
    CHECK_THAT(*bar->style.left + *bar->style.width * 0.5f,
               Catch::Matchers::WithinAbs(100.0 + 96.6025 / 2.0, 0.05));
    CHECK_THAT(*bar->style.top + *bar->style.height * 0.5f,
               Catch::Matchers::WithinAbs(50.0 + 67.32051 / 2.0, 0.05));

    // At 45° a 100×20 bar and a 20×100 bar have the SAME bounding box, so the
    // width is not recoverable and a guess would be a fabricated shape rather
    // than a missing one. That refusal stands.
    CHECK(lowered.counts.element_capture_fallback == 1);
    CHECK(lowered.counts.pooled_into_fallback == 0);

    // Node 5's rotation recovers too, and its child comes along: the SPAN is
    // lowered INSIDE the recovered frame, re-expressed in the pre-rotation
    // coordinate system the parent's rectangle is written in.
    CHECK(lowered.counts.rotation_recovered_children == 1);
    const auto* span = find_named(root, "span");
    REQUIRE(span != nullptr);
    CHECK(attribute(*span, "paint_class") == "native");
    CHECK_FALSE(span->style.transform.has_value());
    const auto* carrier = find_node(root, [](const IRNode& node) {
        return node.style.transform.has_value() && !node.children.empty();
    });
    REQUIRE(carrier != nullptr);
    REQUIRE(contains(*carrier, span));
    // The recovered rectangle, solved from the 30×20 bounding box at the
    // ancestor's known 30°: (30·cos − 20·sin) / cos 60° wide, and centred
    // where the inverse turn about the ancestor's centre puts it.
    REQUIRE(span->style.width.has_value());
    REQUIRE(span->style.height.has_value());
    CHECK_THAT(*span->style.width, Catch::Matchers::WithinAbs(31.9615, 0.001));
    CHECK_THAT(*span->style.height, Catch::Matchers::WithinAbs(4.6410, 0.001));
    REQUIRE(span->style.left.has_value());
    REQUIRE(span->style.top.has_value());
    CHECK_THAT(*span->style.left, Catch::Matchers::WithinAbs(7.0095, 0.001));
    CHECK_THAT(*span->style.top, Catch::Matchers::WithinAbs(7.4994, 0.001));

    CHECK(lowered.counts.native == 5);   // html, body, both bars, and the span
}

TEST_CASE("a rotated knob pointer carries its indicator dot",
          "[browser-capture][native-lowering]") {
    // The shape this recovery exists for: a square pointer element rotated
    // −30°, whose only child is the 8×8 dot a knob turns under its value.
    // The dot's box arrives as the bounding box of a turned square, centred
    // where the PARENT's rotation put it — both solved back here.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV.pointer rotated −30°,
    //        4 SPAN.dot inside it
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,4]",
            .node_types = "[9,1,1,1,1]",
            .parents = "[-1,0,1,2,3]",
            .attributes = "[[],[],[],[10,11],[10,12]]",
            .layout_nodes = "[0,1,2,3,4]",
            .styles = "[[6,8,8],[6,8,8],[6,8,8],[6,9,8],[6,8,14]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[92.6795,92.6795,54.641,54.641],"
                      "[110.5359,107.6077,10.9282,10.9282]]",
            .paint_orders = "[0,1,1,2,3]",
            .computed_names =
                R"(["display","transform","background-color"])",
            .strings =
                R"J("#document","HTML","BODY","DIV","SPAN","display","block",)J"
                R"J("transform","none",)J"
                R"J("matrix(0.866025, -0.5, 0.5, 0.866025, 0, 0)",)J"
                R"J("class","pointer","dot","background-color",)J"
                R"J("rgb(240, 240, 240)")J",
        },
        "rotation-carries-dot");
    const auto& root = lowered.root;

    CHECK(lowered.counts.element_capture_fallback == 0);
    CHECK(lowered.counts.pooled_into_fallback == 0);
    CHECK(lowered.counts.rotation_recovered == 1);
    CHECK(lowered.counts.rotation_recovered_children == 1);

    const auto* pointer = find_named(root, "div.pointer");
    REQUIRE(pointer != nullptr);
    // The 40×40 square, back out of its 54.64² bounding box.
    REQUIRE(pointer->style.width.has_value());
    REQUIRE(pointer->style.height.has_value());
    CHECK_THAT(*pointer->style.width, Catch::Matchers::WithinAbs(40.0, 0.01));
    CHECK_THAT(*pointer->style.height, Catch::Matchers::WithinAbs(40.0, 0.01));
    REQUIRE(pointer->style.transform.has_value());
    CHECK(pointer->style.transform->rfind("rotate(-30", 0) == 0);

    // The dot lowers INSIDE the pointer, in the pointer's pre-rotation frame:
    // 8×8, centred across the 40-wide square, 8px from its top. It carries no
    // angle of its own — the parent's rotation draws it.
    const auto* dot = find_named(root, "span.dot");
    REQUIRE(dot != nullptr);
    REQUIRE(contains(*pointer, dot));
    CHECK_FALSE(dot->style.transform.has_value());
    REQUIRE(dot->style.left.has_value());
    REQUIRE(dot->style.top.has_value());
    REQUIRE(dot->style.width.has_value());
    REQUIRE(dot->style.height.has_value());
    CHECK_THAT(*dot->style.left, Catch::Matchers::WithinAbs(16.0, 0.01));
    CHECK_THAT(*dot->style.top, Catch::Matchers::WithinAbs(8.0, 0.01));
    CHECK_THAT(*dot->style.width, Catch::Matchers::WithinAbs(8.0, 0.01));
    CHECK_THAT(*dot->style.height, Catch::Matchers::WithinAbs(8.0, 0.01));
    // And its own fill survived — it is drawn, not pooled into a hole.
    CHECK(dot->style.background_color.has_value());
}

TEST_CASE("a rotated element whose subtree cannot come along stays a hole",
          "[browser-capture][native-lowering]") {
    // One rotating parent per refusal shape, so each reason stays pinned
    // against the one recovery that works:
    //        3 DIV rotated 30°, 4 DIV inside with its OWN rotation
    //        5 DIV rotated 30°, 6 #text inside — line boxes are page
    //          rectangles in the rotated frame, and nothing re-derives them
    //        7 DIV rotated 30°, 8 SPAN inside that Chrome painted FIRST —
    //          it would hoist out of the subtree it is being re-framed into
    //        9 DIV rotated 30°, 10 SPAN inside whose box the known angle
    //          solves to a negative rectangle — a box the rotation did not
    //          produce, so no rectangle it can be given
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3,28,3,49,3,49]",
            .node_types = "[9,1,1,1,1,1,3,1,1,1,1]",
            .parents = "[-1,0,1,2,3,2,5,2,7,2,9]",
            .attributes =
                "[[],[],[],[],[],[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5,6,7,8,9,10]",
            .styles = "[[14,11],[14,11],[14,11],[14,61],[14,47],[14,61],"
                      "[14,11],[14,61],[14,11],[14,61],[14,11]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[10,10,96.6025,67.32051],[20,20,30,20],"
                      "[10,120,96.6025,67.32051],[20,130,30,20],"
                      "[10,230,96.6025,67.32051],[20,240,30,20],"
                      "[10,340,96.6025,67.32051],[20,350,5,60]]",
            .paint_orders = "[0,1,1,2,3,4,5,7,6,8,9]",
            .texts = "[-1,-1,-1,-1,-1,-1,30,-1,-1,-1,-1]",
            .computed_names = R"(["display","transform"])",
        },
        "rotation-subtree-refusals");
    const auto& root = lowered.root;

    CHECK(lowered.counts.rotation_recovered == 0);
    CHECK(lowered.counts.rotation_recovered_children == 0);
    CHECK(lowered.counts.element_capture_fallback == 4);
    CHECK(lowered.counts.pooled_into_fallback == 4);
    CHECK(lowered.counts.native == 2);   // html and body; nothing else drawn
    CHECK(count_nodes(root, [](const IRNode& node) {
              return attribute(node, "capture_fallback_reason") == "transform";
          }) == 4);
}

TEST_CASE("the flattened emission keeps a rotated subtree captured",
          "[browser-capture][native-lowering]") {
    // Flattening hangs every node directly off the root, where a child
    // re-expressed in its ancestor's pre-rotation frame has no ancestor left
    // to turn it back. Subtree recovery is therefore the hierarchical lane's
    // alone; under `flatten_to_paint_order` the same document stays an honest
    // fallback rather than scattering its children across the page.
    //
    // The knob-pointer document from the recovery case above, lowered flat.
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,4]",
            .node_types = "[9,1,1,1,1]",
            .parents = "[-1,0,1,2,3]",
            .attributes = "[[],[],[],[10,11],[10,12]]",
            .layout_nodes = "[0,1,2,3,4]",
            .styles = "[[6,8,8],[6,8,8],[6,8,8],[6,9,8],[6,8,14]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[92.6795,92.6795,54.641,54.641],"
                      "[110.5359,107.6077,10.9282,10.9282]]",
            .paint_orders = "[0,1,1,2,3]",
            .computed_names =
                R"(["display","transform","background-color"])",
            .strings =
                R"J("#document","HTML","BODY","DIV","SPAN","display","block",)J"
                R"J("transform","none",)J"
                R"J("matrix(0.866025, -0.5, 0.5, 0.866025, 0, 0)",)J"
                R"J("class","pointer","dot","background-color",)J"
                R"J("rgb(240, 240, 240)")J",
        },
        "rotation-flat-stays-captured",
        {},
        true);
    CHECK(lowered.counts.rotation_recovered == 0);
    CHECK(lowered.counts.element_capture_fallback == 1);
    CHECK(lowered.counts.pooled_into_fallback == 1);
}

TEST_CASE("a parentIndex cycle terminates instead of hanging the importer",
          "[browser-capture][native-lowering]") {
    // The DOM snapshot is a sidecar of a bundle the pipeline otherwise treats
    // as untrusted, and every ancestry question here walks `parent_of` until it
    // goes negative. A node whose parent is itself never gets there: the walk
    // spins while its accumulator grows, and a self-parented node additionally
    // becomes its own child and recurses the tree walk until the stack is gone.
    //
    // Reaching this assertion at all is the result being asserted.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 and 4 DIVs whose parents form a
    // two-node cycle. This exercises the longer-cycle path in every slot
    // ancestry walk, beyond the self-parent guard in parentage construction.
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3]",
            .node_types = "[9,1,1,1,1]",
            .parents = "[-1,0,1,4,3]",
            .attributes = "[[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[10,10,50,50],[70,10,40,40]]",
            .paint_orders = "[0,1,1,2,3]",
        },
        "parent-cycle");
    CHECK(lowered.counts.lowered == 4);

    // Detach the earlier slot and preserve the later slot as its only child.
    CHECK(count_nodes(lowered.root, [](const IRNode& node) { return node.name == "div"; }) == 2);
    const auto* first = find_named(lowered.root, "div");
    REQUIRE(first);
    REQUIRE(first->children.size() == 1);
    CHECK(first->style.width == 50.0f);
    const auto& last = first->children.front();
    CHECK(last.name == "div");
    CHECK(last.style.width == 40.0f);
    CHECK(last.children.empty());
}

// ── The clip model ──────────────────────────────────────────────────────────
//
// A tree carrying `overflow` clips by DOM parentage, because a renderer applies
// it to whatever the node's children turn out to be. CSS clips along the
// containing-block chain instead, and the two disagree in BOTH directions — an
// absolutely positioned node escapes an `overflow: hidden` ancestor it sits
// inside, and a hoisted node keeps a clip its old parent gave it — so no
// re-parenting fixes both. Lowering therefore resolves each node's real clip
// chain and stores the intersection as ONE RECTANGLE ON THE NODE, relative to
// the node. A rectangle attached to the node travels with the node, so where
// the node ends up in the tree cannot change what it clips.
//
// The two counters stay wired as the audit of that model, read back off the
// emitted tree rather than off the model that produced it.

TEST_CASE("a node escaping a clip along the containing-block chain is not clipped",
          "[browser-capture][native-lowering][clip-model]") {
    // `#esc` is absolutely positioned and its containing block is `#panel`, so
    // `#clip` — statically positioned, in between, `overflow: hidden` — does
    // not clip it: Chrome paints it in full, outside `#clip` entirely. It is
    // still emitted UNDER `#clip`, because the tree mirrors the DOM, so the
    // proof is that being there costs it nothing: no clip rectangle, and no
    // `overflow` left on the parent to impose one.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV#panel (relative),
    //        4 DIV#clip (static, hidden), 5 DIV#esc (absolute)
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,4]",
            .attributes = "[[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[50,52,11,11,55,55,55,55],[50,52,11,11,55,55,55,55],"
                      "[50,52,11,11,55,55,55,55],[50,53,11,11,55,55,55,55],"
                      "[51,52,11,11,55,55,55,55],[50,54,11,11,55,55,55,55]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[0,0,400,400],[40,40,100,100],[120,260,200,40]]",
            .paint_orders = "[0,1,1,2,3,4]",
            .computed_names = std::string(kClipProperties),
        },
        "clip-escape");
    CHECK(lowered.counts.lowered == 5);
    CHECK(lowered.counts.clip_over_applied == 0);
    CHECK(lowered.counts.clip_lost == 0);

    // The escaping node itself: full size, no clip rectangle at all.
    const auto* escaped = find_node(lowered.root, [](const IRNode& node) {
        return node.style.width.value_or(0.0f) == 200.0f &&
               node.style.height.value_or(0.0f) == 40.0f;
    });
    REQUIRE(escaped != nullptr);
    CHECK_FALSE(escaped->style.clip_rect.has_value());
    CHECK(attribute(*escaped, "clip_over_applied").empty());

    // And its emitted parent no longer carries the `overflow` that would clip
    // it by parentage. This is the assertion that makes the one above mean
    // something: an unclipped node under a still-clipping parent is clipped.
    const auto* clipper = find_node(lowered.root, [](const IRNode& node) {
        return node.style.width.value_or(0.0f) == 100.0f;
    });
    REQUIRE(clipper != nullptr);
    CHECK_FALSE(clipper->style.overflow.has_value());
    CHECK(contains(*clipper, escaped));
}

TEST_CASE("a hoisted node keeps the clip its DOM parent gave it",
          "[browser-capture][native-lowering][clip-model]") {
    // The mirror image. `#under` is absolutely positioned inside `#card`, whose
    // `overflow: hidden` DOES clip it — `#card` is its containing block. But
    // `#under` paints before its own parent, so it is hoisted out from under
    // `#card` and no emitted ancestor carries that clip any more. The rectangle
    // on the node is what survives the move.
    //
    // `#card` is 102x102 at (150,150) with a 1px border, so the padding box it
    // clips to is the 100x100 at (151,151) — NOT the box the snapshot reports.
    // `#under` sits at (91,171), so in its own space the clip starts at
    // x = 151-91 = 60, y = 151-171 = -20.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV#panel (relative),
    //        4 DIV#card (absolute, hidden, 1px border),
    //        5 DIV#under (absolute) inside it
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,4]",
            .attributes = "[[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[50,52,11,11,55,55,55,55],[50,52,11,11,55,55,55,55],"
                      "[50,52,11,11,55,55,55,55],[50,53,11,11,55,55,55,55],"
                      "[51,54,11,11,56,56,56,56],[50,54,11,11,55,55,55,55]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[0,0,400,400],[150,150,102,102],[91,171,200,40]]",
            // #under paints before #card, which is what fires the hoist.
            .paint_orders = "[0,1,1,2,5,3]",
            .computed_names = std::string(kClipProperties),
        },
        "clip-hoisted");
    CHECK(lowered.counts.lowered == 5);
    CHECK(lowered.counts.hoisted_escapes == 1);
    CHECK(lowered.counts.clip_lost == 0);
    CHECK(lowered.counts.clip_over_applied == 0);

    const auto* under = find_node(lowered.root, [](const IRNode& node) {
        return attribute(node, "paint_order_hoisted") == "1";
    });
    REQUIRE(under != nullptr);
    REQUIRE(under->style.clip_rect.has_value());
    CHECK(under->style.clip_rect->x == 60.0f);
    CHECK(under->style.clip_rect->y == -20.0f);
    CHECK(under->style.clip_rect->width == 100.0f);
    CHECK(under->style.clip_rect->height == 100.0f);
    // The node itself is still its full solved size — the clip constrains what
    // is drawn, it does not resize the box.
    CHECK(*under->style.width == 200.0f);
}

TEST_CASE("a rounded clipper cuts its children to the curve, not to a box",
          "[browser-capture][native-lowering][clip-model]") {
    // A card that rounds its corners and clips its overflow puts the curve on
    // the CLIP, not on the child: the child is a plain rectangle and gets its
    // corners cut by the card. Carrying only the rectangle paints that child
    // square into the corner, and the card reads as unrounded even though its
    // own border curves — which is what the forge panel's project cards did.
    //
    // `#card` is 102x102 at (150,150), 1px border, radius 12px, overflow
    // hidden. It clips to the PADDING box (151,151) 100x100, and CSS shrinks
    // the radius by the border it sits behind: 12 - 1 = 11.
    //
    // `#media` spans the card's full width at its top, so it reaches into both
    // top corners and must carry the clip. `#inset` sits well inside every
    // corner square, so the curve cannot cut it and it carries no clip at all —
    // without that second node the model could just clip everything.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV#panel (relative),
    //        4 DIV#card, 5 DIV#media, 6 DIV#inset
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3,3]",
            .node_types = "[9,1,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,4,4]",
            .attributes = "[[],[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5,6]",
            .styles = "[[50,52,11,11,55,55,55,55,55],"
                      "[50,52,11,11,55,55,55,55,55],"
                      "[50,52,11,11,55,55,55,55,55],"
                      "[50,53,11,11,55,55,55,55,55],"
                      "[51,54,11,11,56,56,56,56,59],"
                      "[50,54,11,11,55,55,55,55,55],"
                      "[50,54,11,11,55,55,55,55,55]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[0,0,400,400],[150,150,102,102],"
                      "[151,151,100,40],[181,181,40,40]]",
            .paint_orders = "[0,1,1,2,3,4,5]",
            .computed_names = std::string(kClipRadiusProperties),
        },
        "clip-rounded");
    CHECK(lowered.counts.clip_lost == 0);

    const auto* media = find_node(lowered.root, [](const IRNode& node) {
        return node.style.width && *node.style.width == 100.0f &&
               node.style.height && *node.style.height == 40.0f;
    });
    REQUIRE(media != nullptr);
    REQUIRE(media->style.clip_rect.has_value());
    // The clip is the card's padding box, in the child's own space.
    CHECK(media->style.clip_rect->x == 0.0f);
    CHECK(media->style.clip_rect->y == 0.0f);
    CHECK(media->style.clip_rect->width == 100.0f);
    CHECK(media->style.clip_rect->height == 100.0f);
    // The curve the card cuts with: its outer 12px less the 1px border behind
    // which it sits. Reading the outer radius here would round the clip more
    // sharply than the border hiding inside it.
    CHECK(media->style.clip_rect->radius_tl == 11.0f);
    CHECK(media->style.clip_rect->radius_tr == 11.0f);
    CHECK(media->style.clip_rect->radius_br == 11.0f);
    CHECK(media->style.clip_rect->radius_bl == 11.0f);

    // A node no corner can reach carries no clip: the rectangle already holds
    // it, and so does the curve.
    const auto* inset = find_node(lowered.root, [](const IRNode& node) {
        return node.style.height && *node.style.height == 40.0f &&
               node.style.width && *node.style.width == 40.0f;
    });
    REQUIRE(inset != nullptr);
    CHECK_FALSE(inset->style.clip_rect.has_value());
}

TEST_CASE("a clip lands on the snapped edges its clipper is painted on",
          "[browser-capture][native-lowering][clip-model]") {
    // A rounded `overflow: hidden` track at a half-pixel page offset, with a
    // fill bar in its left corners. The track's own box paints on the snapped
    // CSS edge (206.5 -> 207), and so does Chromium's clip; an unsnapped clip
    // would put the bar's corners and last row one device row above its
    // track.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV#track, 4 DIV#fill
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,3]",
        .node_types = "[9,1,1,1,1]",
        .parents = "[-1,0,1,2,3]",
        .attributes = "[[],[],[],[],[]]",
        .layout_nodes = "[0,1,2,3,4]",
        .styles = "[[50,52,11,11,55,55,55,55,55],"
                  "[50,52,11,11,55,55,55,55,55],"
                  "[50,52,11,11,55,55,55,55,55],"
                  "[51,52,11,11,55,55,55,55,59],"
                  "[50,52,11,11,55,55,55,55,55]]",
        .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                  "[20.25,206.5,180,24],[20.25,206.5,115,24]]",
        .paint_orders = "[0,1,1,2,3]",
        .computed_names = std::string(kClipRadiusProperties),
    };
    const auto fill_of = [](const IRNode& root) {
        return find_node(root, [](const IRNode& node) {
            return node.style.width && *node.style.width == 115.0f;
        });
    };

    const auto snapped = lower_snapshot(spec, "clip-snapped", {}, false, 2.0);
    const auto* fill = fill_of(snapped.root);
    REQUIRE(fill != nullptr);
    REQUIRE(fill->style.clip_rect.has_value());
    CHECK(fill->style.clip_rect->x == Catch::Approx(-0.25));
    CHECK(fill->style.clip_rect->y == Catch::Approx(0.5));
    CHECK(fill->style.clip_rect->width == Catch::Approx(180.0));
    CHECK(fill->style.clip_rect->height == Catch::Approx(24.0));
    CHECK(fill->style.clip_rect->radius_tl == 12.0f);
    // Snapping moves the clip and the audit together: no clip is reported as
    // over-applied or lost for the half pixel the snap trims.
    CHECK(snapped.counts.clip_over_applied == 0);
    CHECK(snapped.counts.clip_lost == 0);

    // Control: without a device scale there is no paint grid to snap to, and
    // the clip stays on the solved layout edges.
    const auto unsnapped = lower_snapshot(spec, "clip-unsnapped");
    const auto* raw = fill_of(unsnapped.root);
    REQUIRE(raw != nullptr);
    REQUIRE(raw->style.clip_rect.has_value());
    CHECK(raw->style.clip_rect->x == Catch::Approx(0.0));
    CHECK(raw->style.clip_rect->y == Catch::Approx(0.0));
}

TEST_CASE("a transformed clipper's clip stays off the grid its paint is not on",
          "[browser-capture][native-lowering][clip-model]") {
    // The snapped-clip case above with a 2x scale on the track. A transformed
    // box's captured rect is post-transform, so its own box paint is not
    // snapped; the clip it imposes must not be either, or the fill's corners
    // land half a pixel away from the track they belong to.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV#track (scaled), 4 DIV#fill
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,3]",
        .node_types = "[9,1,1,1,1]",
        .parents = "[-1,0,1,2,3]",
        .attributes = "[[],[],[],[],[]]",
        .layout_nodes = "[0,1,2,3,4]",
        .styles = "[[50,52,11,11,55,55,55,55,55],"
                  "[50,52,11,11,55,55,55,55,55],"
                  "[50,52,11,11,55,55,55,55,55],"
                  "[51,52,48,11,55,55,55,55,59],"
                  "[50,52,11,11,55,55,55,55,55]]",
        .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                  "[20.25,206.5,180,24],[20.25,206.5,115,24]]",
        .paint_orders = "[0,1,1,2,3]",
        .computed_names = std::string(kClipRadiusProperties),
    };
    const auto lowered = lower_snapshot(spec, "clip-transformed-clipper", {}, false, 2.0);
    const auto* track = find_node(lowered.root, [](const IRNode& node) {
        return node.style.width && *node.style.width == 180.0f;
    });
    const auto* fill = find_node(lowered.root, [](const IRNode& node) {
        return node.style.width && *node.style.width == 115.0f;
    });
    REQUIRE(track != nullptr);
    REQUIRE(fill != nullptr);
    // The clipper's paint is not snapped...
    CHECK(attribute(*track, "browser_box_paint_dpr").empty());
    CHECK(attribute(*track, "browser_box_paint_rect_ineligible") == "transform");
    // ...so neither is its clip: it sits on the solved layout edges.
    REQUIRE(fill->style.clip_rect.has_value());
    CHECK(fill->style.clip_rect->x == Catch::Approx(0.0));
    CHECK(fill->style.clip_rect->y == Catch::Approx(0.0));
    CHECK(fill->style.clip_rect->width == Catch::Approx(180.0));
    CHECK(fill->style.clip_rect->height == Catch::Approx(24.0));
}

TEST_CASE("a clip that really does apply is carried, and a no-op one is not",
          "[browser-capture][native-lowering][clip-model]") {
    // Without this, the model could simply be "never clip anything" and both
    // cases above would still pass. Two shapes where a clip genuinely applies:
    // an in-flow child of a clipping parent, and an absolutely positioned child
    // whose containing block IS that parent — the case that looks like the
    // escape above and is not one. Both children stick out of their clipper, so
    // both must carry the rectangle.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY,
    //        3 DIV.wrap (static, hidden), 4 DIV.inner (static) inside it,
    //        5 DIV.item (relative, hidden), 6 DIV.leaf (absolute) inside it
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3,3]",
            .node_types = "[9,1,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,2,5]",
            .attributes = "[[],[],[],[23,24],[23,25],[23,27],[23,26]]",
            .layout_nodes = "[0,1,2,3,4,5,6]",
            .styles = "[[50,52,11,11,55,55,55,55],[50,52,11,11,55,55,55,55],"
                      "[50,52,11,11,55,55,55,55],[51,52,11,11,55,55,55,55],"
                      "[50,52,11,11,55,55,55,55],[51,53,11,11,55,55,55,55],"
                      "[50,54,11,11,55,55,55,55]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[10,10,100,100],[20,20,140,40],"
                      "[200,10,100,100],[210,20,140,40]]",
            .paint_orders = "[0,1,1,2,3,4,5]",
            .computed_names = std::string(kClipProperties),
        },
        "clip-agrees");
    CHECK(lowered.counts.lowered == 6);
    CHECK(lowered.counts.clip_over_applied == 0);
    CHECK(lowered.counts.clip_lost == 0);

    // `.inner` is in flow inside `.wrap`, so `.wrap`'s box clips it: in its own
    // space the clip runs from (-10,-10) for 100x100.
    const auto* inner = find_named(lowered.root, "div.inner");
    REQUIRE(inner != nullptr);
    REQUIRE(inner->style.clip_rect.has_value());
    CHECK(inner->style.clip_rect->x == -10.0f);
    CHECK(inner->style.clip_rect->y == -10.0f);
    CHECK(inner->style.clip_rect->width == 100.0f);

    // `.leaf` is out of flow but `.item` IS its containing block, so the clip
    // applies to it too — the shape that must NOT be mistaken for an escape.
    const auto* leaf = find_named(lowered.root, "div.leaf");
    REQUIRE(leaf != nullptr);
    REQUIRE(leaf->style.clip_rect.has_value());
    CHECK(leaf->style.clip_rect->width == 100.0f);

    // The clippers themselves are inside nothing that clips, so they carry no
    // rectangle: a clip is stored where it BITES, not on every node under a
    // container that happens to have `overflow`.
    const auto* wrap = find_named(lowered.root, "div.wrap");
    REQUIRE(wrap != nullptr);
    CHECK_FALSE(wrap->style.clip_rect.has_value());
}

TEST_CASE("a clip that cannot bite is not written onto the node",
          "[browser-capture][native-lowering][clip-model]") {
    // A rectangle that already holds everything the node draws would make the
    // renderer install a clip every frame to change nothing, and would put a
    // clip on essentially every node of any panel with an outer
    // `overflow: hidden`. It is skipped — but only when the node's ink IS its
    // box. `.glow` carries a 30px-blur shadow that paints well outside its box,
    // and CSS clips that overspill, so its clip is kept even though its box
    // fits.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV.wrap (static, hidden),
    //        4 DIV.inner (static, plain), 5 DIV.item (static, shadowed)
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3,3]",
            .node_types = "[9,1,1,1,1,1]",
            .parents = "[-1,0,1,2,3,3]",
            .attributes = "[[],[],[],[23,24],[23,25],[23,27]]",
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = "[[50,52,11,11,55,55,55,55,11],"
                      "[50,52,11,11,55,55,55,55,11],"
                      "[50,52,11,11,55,55,55,55,11],"
                      "[51,52,11,11,55,55,55,55,11],"
                      "[50,52,11,11,55,55,55,55,11],"
                      "[50,52,11,11,55,55,55,55,58]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[10,10,200,200],[20,20,40,40],[80,80,40,40]]",
            .paint_orders = "[0,1,1,2,3,4]",
            .computed_names =
                R"(["overflow","position","transform","clip-path",)"
                R"("border-top-width","border-right-width",)"
                R"("border-bottom-width","border-left-width","box-shadow"])",
        },
        "clip-noop");
    CHECK(lowered.counts.lowered == 5);
    CHECK(lowered.counts.clip_over_applied == 0);
    CHECK(lowered.counts.clip_lost == 0);

    const auto* inner = find_named(lowered.root, "div.inner");
    REQUIRE(inner != nullptr);
    CHECK_FALSE(inner->style.clip_rect.has_value());

    const auto* shadowed = find_named(lowered.root, "div.item");
    REQUIRE(shadowed != nullptr);
    REQUIRE_FALSE(shadowed->style.box_shadow.empty());
    REQUIRE(shadowed->style.clip_rect.has_value());
    CHECK(shadowed->style.clip_rect->width == 200.0f);
}

TEST_CASE("a shape clip the rectangle cannot carry is counted as lost",
          "[browser-capture][native-lowering][clip-model]") {
    // `clip-path` clips everything painted inside the element, whatever its
    // position, and its region is a shape. One rectangle cannot stand in for a
    // circle, so the node keeps ink the browser cuts away — which is a real
    // `clip_lost`, and is what keeps that counter able to fire at all now that
    // the rectangular chain is resolved correctly. It is named on the node with
    // the reason, so it reads as a limit of the model rather than as a missing
    // rectangle someone could go add.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY,
    //        3 DIV.wrap (clip-path: circle(50%)), 4 DIV.inner inside it
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3]",
            .node_types = "[9,1,1,1,1]",
            .parents = "[-1,0,1,2,3]",
            .attributes = "[[],[],[],[23,24],[23,25]]",
            .layout_nodes = "[0,1,2,3,4]",
            .styles = "[[50,52,11,11,55,55,55,55],[50,52,11,11,55,55,55,55],"
                      "[50,52,11,11,55,55,55,55],[50,52,11,57,55,55,55,55],"
                      "[50,52,11,11,55,55,55,55]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[10,10,100,100],[20,20,40,40]]",
            .paint_orders = "[0,1,1,2,3]",
            .computed_names = std::string(kClipProperties),
        },
        "clip-shape");
    CHECK(lowered.counts.lowered == 4);
    CHECK(lowered.counts.clip_lost == 1);
    CHECK(lowered.counts.clip_over_applied == 0);

    const auto* inner = find_named(lowered.root, "div.inner");
    REQUIRE(inner != nullptr);
    CHECK(attribute(*inner, "clip_lost") == "1");
    CHECK(attribute(*inner, "clip_inexpressible") == "clip-path");
}

TEST_CASE("a rotated node carries no clip rectangle",
          "[browser-capture][native-lowering][clip-model]") {
    // The renderer applies a node's clip INSIDE that node's own transform, so a
    // rectangle written onto a node that rotates gets rotated with it. A clip
    // meant to trim the bar where it meets the panel edge then cuts across the
    // bar's length instead, and an envelope's attack ramp stops partway with a
    // clean diagonal end — a shape defect, not a clipping one, which is why the
    // rectangle is withheld and the loss is booked by name.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY,
    //        3 DIV.wrap (overflow: hidden, 100×100 at 10,10)
    //        4 DIV.leaf, a 100×20 bar rotated 30° whose bounding box runs past
    //          the wrap's right edge, so CSS really does cut it
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3]",
            .node_types = "[9,1,1,1,1]",
            .parents = "[-1,0,1,2,3]",
            .attributes = "[[],[],[],[23,24],[23,26]]",
            .layout_nodes = "[0,1,2,3,4]",
            .styles = "[[50,52,11,11,55,55,55,55],[50,52,11,11,55,55,55,55],"
                      "[50,52,11,11,55,55,55,55],[51,52,11,11,55,55,55,55],"
                      "[50,52,61,11,55,55,55,55]]",
            .bounds = "[[0,0,400,400],[0,0,400,400],[0,0,400,400],"
                      "[10,10,100,100],[60,30,96.6025,67.32051]]",
            .paint_orders = "[0,1,1,2,3]",
            .computed_names = std::string(kClipProperties),
        },
        "clip-rotated");

    CHECK(lowered.counts.rotation_recovered == 1);
    const auto* bar = find_named(lowered.root, "div.leaf");
    REQUIRE(bar != nullptr);
    REQUIRE(bar->style.transform.has_value());
    CHECK(bar->style.transform->rfind("rotate(30", 0) == 0);
    CHECK_THAT(*bar->style.width, Catch::Matchers::WithinAbs(100.0, 0.05));
    CHECK_FALSE(bar->style.clip_rect.has_value());

    // Said out loud rather than left as a silent omission: the node keeps ink
    // the browser cut, and the reason is the rotation, not a missing rectangle
    // someone could go add.
    CHECK(lowered.counts.clip_lost == 1);
    CHECK(lowered.counts.clip_over_applied == 0);
    CHECK(attribute(*bar, "clip_lost") == "1");
    CHECK(attribute(*bar, "clip_inexpressible") == "rotate");
}

TEST_CASE("the panel frame's crop is not counted as a clip disagreement",
          "[browser-capture][native-lowering][clip-model]") {
    // The root the caller lowers into is a window onto the page, and the crop
    // IS the panel — a node the frame cuts is out of frame, not mis-clipped.
    // Counting it would fire on `<html>` for every cropped capture and bury the
    // one node an ancestor inside the panel clipped by mistake, so the frame is
    // on both sides of the comparison and the verdict is unchanged by it.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV.wrap — which runs 200px past
    // the right edge of the 200x200 frame the root declares.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3]",
        .node_types = "[9,1,1,1]",
        .parents = "[-1,0,1,2]",
        .attributes = "[[],[],[],[23,24]]",
        .layout_nodes = "[0,1,2,3]",
        .styles = "[[50,52,11,11,55,55,55,55],[50,52,11,11,55,55,55,55],"
                  "[50,52,11,11,55,55,55,55],[50,52,11,11,55,55,55,55]]",
        .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                  "[100,100,300,60]]",
        .paint_orders = "[0,1,1,2]",
        .computed_names = std::string(kClipProperties),
    };

    IRNode clipping_root;
    clipping_root.style.width = 200.0f;
    clipping_root.style.height = 200.0f;
    clipping_root.style.overflow = "hidden";
    const auto clipped = lower_into(spec, "clip-frame", clipping_root);
    CHECK(clipped.clip_over_applied == 0);
    CHECK(clipped.clip_lost == 0);

    // And the frame stays the ONLY thing in the emitted tree that clips by
    // parentage. `overflow` reappearing on a lowered node would put DOM
    // parentage back in charge underneath every per-node rectangle, which is
    // the defect the model exists to remove — so it is asserted structurally
    // rather than left to a counter to notice.
    const int with_overflow = count_nodes(clipping_root, [](const IRNode& n) {
        return n.style.overflow.has_value();
    });
    CHECK(with_overflow == 0);
}

// ── The clip model, against Chrome's own captures ───────────────────────────
//
// The cases above build the DOM snapshot by hand, which proves the algorithm
// and nothing about the data. These three run the SAME lowering over real
// `DOMSnapshot.captureSnapshot` output from Chrome, entered the way an import
// enters it, so the property spellings, the serialized `matrix(...)`, the
// sub-pixel boxes and the paint-order ties are Chrome's rather than ours.

TEST_CASE("a real capture of a containing-block escape clips nothing",
          "[browser-capture][native-lowering][clip-model]") {
    // `clip-escape/c.html`: `#esc` is `position: absolute` inside a
    // `position: static; overflow: hidden` box, and its containing block is the
    // `#panel` above that box. Chrome paints it in full at (120,260) — 120px
    // clear of the 100x100 clipper, which does not touch it. Clipped by DOM
    // parentage the node has no pixels left at all.
    const auto lowered = lower_capture("browser-capture-clip-escape");
    REQUIRE(lowered.error.empty());
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    // The counters are absent, not zero: they are recorded only when they fire.
    CHECK(attribute(root, "native_nodes_clip_over_applied").empty());
    CHECK(attribute(root, "native_nodes_clip_lost").empty());

    const auto* escaped = find_named(root, "div#esc");
    REQUIRE(escaped != nullptr);
    CHECK_FALSE(escaped->style.clip_rect.has_value());
    CHECK(*escaped->style.width == 200.0f);
    // It really is emitted under the clipper — the disagreement is resolved by
    // the clip travelling with the node, not by moving the node.
    const auto* clipper = find_named(root, "div#clip");
    REQUIRE(clipper != nullptr);
    CHECK(contains(*clipper, escaped));
    CHECK_FALSE(clipper->style.overflow.has_value());
}

TEST_CASE("a real capture of a hoist keeps the clip on the hoisted node",
          "[browser-capture][native-lowering][clip-model]") {
    // `clip-hoist/h.html`: `#under` has `z-index: -1`, so Chrome paints it
    // before the `#card` that contains it and lowering hoists it out. `#card`
    // is `position: absolute; overflow: hidden` with a 1px border, so it IS
    // `#under`'s containing block and DOES clip it — to its padding box, the
    // 100x100 at (151,151). `#under` is 200 wide at (91,171): without the clip
    // it paints roughly twice the ink Chrome shows.
    const auto lowered = lower_capture("browser-capture-clip-hoist");
    REQUIRE(lowered.error.empty());
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    CHECK(attribute(root, "native_nodes_clip_over_applied").empty());
    CHECK(attribute(root, "native_nodes_clip_lost").empty());
    CHECK(attribute(root, "native_nodes_hoisted") == "1");

    const auto* under = find_named(root, "div#under");
    REQUIRE(under != nullptr);
    CHECK(attribute(*under, "paint_order_hoisted") == "1");
    REQUIRE(under->style.clip_rect.has_value());
    CHECK(under->style.clip_rect->x == 60.0f);
    CHECK(under->style.clip_rect->y == -20.0f);
    CHECK(under->style.clip_rect->width == 100.0f);
    CHECK(under->style.clip_rect->height == 100.0f);
}

TEST_CASE("a real capture where the clip agrees reports no disagreement",
          "[browser-capture][native-lowering][clip-model]") {
    // `clip-transform/rot.html`: an `overflow: hidden` panel holding a rotated
    // bar and a scaled box, both `position: absolute` with the panel as their
    // containing block. Nothing escapes and nothing is hoisted, so both
    // counters must stay silent — the control that keeps the two cases above
    // from passing for the trivial reason that the audit never fires.
    const auto lowered = lower_capture("browser-capture-clip-transform");
    REQUIRE(lowered.error.empty());
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    CHECK(attribute(root, "native_nodes_clip_over_applied").empty());
    CHECK(attribute(root, "native_nodes_clip_lost").empty());
    CHECK(attribute(root, "native_nodes_hoisted").empty());

    // The rotated bar is still reported as un-drawable rather than painted as
    // its bounding box, which is the other claim this capture was made for.
    const auto* bar = find_named(root, "div#bar");
    REQUIRE(bar != nullptr);
    CHECK(attribute(*bar, "capture_fallback_reason") == "transform");
}

// ── Generated content, against Chrome's own capture ─────────────────────────
//
// `generated-content/g.html` declares `content` on five pseudo-elements: two
// strings, one empty, one `counter()`, one `attr()`. Every expected string
// below is the one CHROME put in the snapshot's layout text, never one this
// file computed — Chrome resolves counters and attribute references before it
// serializes, so the resolved forms arrive as ordinary text runs.

TEST_CASE("a pseudo-element's generated text is drawn, not dropped",
          "[browser-capture][native-lowering][generated-content]") {
    // A pseudo-element emits one layout row for its box and one more per
    // generated text run, and EVERY one of them maps back to the pseudo's own
    // element node. A text run identified by its DOM node type is therefore
    // never found here, and the string is lowered as an empty frame.
    const auto lowered = lower_capture("browser-capture-generated-content");
    REQUIRE(lowered.error.empty());
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    const auto* before = find_by_text(root, "BEFORE");
    REQUIRE(before != nullptr);
    const auto* after = find_by_text(root, "AFT");
    REQUIRE(after != nullptr);

    // The text belongs to the pseudo-element, not to the element that carries
    // the pseudo: the pseudo owns the colour and font the run is drawn with.
    const auto* label = find_named(root, "div#label");
    REQUIRE(label != nullptr);
    CHECK(contains(*label, before));
    CHECK(before->style.color.value_or("") == "rgb(255, 209, 102)");
    CHECK(after->style.color.value_or("") == "rgb(6, 214, 160)");

    // Chrome's own box for the run, composed back from the parent-relative
    // offsets: `[24, 20, 82.25, 23]` in the snapshot.
    const auto all = composed(root);
    const auto* placed = placed_for(all, before);
    REQUIRE(placed != nullptr);
    CHECK(placed->left == 24.0);
    CHECK(placed->top == 20.0);
    CHECK(*before->style.width == 82.25f);

    // A text run does not repaint its element's box — the pseudo's own frame
    // already drew it, and a second copy is a slab behind every label.
    CHECK_FALSE(before->style.background_color.has_value());
}

TEST_CASE("Chrome's resolved counters and attribute text are lowered",
          "[browser-capture][native-lowering][generated-content]") {
    // `counter(n) ". "` and `attr(data-tag)` never have to be evaluated here:
    // Chrome resolved them into text runs before serializing, so lowering the
    // runs gets both value forms for free. The strings asserted are Chrome's.
    const auto lowered = lower_capture("browser-capture-generated-content");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    // One counter renders as TWO runs — the number and the ". " suffix — so a
    // pseudo with several runs must yield several text nodes, not just one.
    REQUIRE(find_by_text(root, "1") != nullptr);
    REQUIRE(find_by_text(root, "2") != nullptr);
    CHECK(count_nodes(root, [](const IRNode& node) {
              return node.type == "text" && node.text_content == ". ";
          }) == 2);
    REQUIRE(find_by_text(root, "ATTR-VALUE") != nullptr);

    // Runs of one pseudo-element are separate nodes with separate anchors —
    // sharing one would apply a stored edit to whichever the walk reached
    // first.
    std::set<std::string> unique;
    int lowered_nodes = 0;
    for (const auto& entry : composed(root)) {
        if (entry.node->attributes.count("paint_class") == 0) continue;
        ++lowered_nodes;
        REQUIRE(entry.node->stable_anchor_id);
        unique.insert(*entry.node->stable_anchor_id);
    }
    CHECK(static_cast<int>(unique.size()) == lowered_nodes);

    // The anchor names the run as a child of the pseudo that generated it, so
    // the tweaks layer can select the whole pseudo by prefix.
    const auto* one = find_by_text(root, "1");
    CHECK(one->stable_anchor_id->find("/::before[0]/#text[0]") !=
          std::string::npos);
}

TEST_CASE("an empty content string generates a box and no text",
          "[browser-capture][native-lowering][generated-content]") {
    // The decorative idiom — `content: ""` plus a background — is what almost
    // every generated-content declaration in a real panel is. It must stay a
    // painted frame: a predicate that turned pseudo-elements into text nodes
    // wholesale would lose the dot this design draws. This is the control that
    // keeps the two cases above from passing by treating every pseudo as text.
    const auto lowered = lower_capture("browser-capture-generated-content");
    REQUIRE(lowered.design_ir);
    const auto& root = lowered.design_ir->root;

    const auto* dot = find_named(root, "div#dot");
    REQUIRE(dot != nullptr);
    REQUIRE(dot->children.size() == 1);
    const auto& generated = dot->children.front();
    CHECK(generated.name == "::before");
    CHECK(generated.type == "frame");
    CHECK(generated.text_content.empty());
    CHECK(generated.style.background_color.value_or("") ==
          "rgb(239, 71, 111)");

    // And an ordinary element that happens to contain text is still a frame
    // with a `#text` child, not a text node itself.
    const auto* list_item = find_named(root, "li");
    REQUIRE(list_item != nullptr);
    CHECK(list_item->type == "frame");
    CHECK(find_by_text(*list_item, "alpha") != nullptr);
}

TEST_CASE("the reorder audit counts a real inversion and only a visible one",
          "[browser-capture][native-lowering]") {
    // The other cases assert this diagnostic is zero, which a counter wired to
    // zero also satisfies — deleting the audit outright passes them all. So it
    // is driven to a known non-zero value here, over a document whose subtrees
    // interleave in Chrome's numbering.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV outer, 4 DIV inside it,
    //        5 DIV sibling of outer. Chrome paints outer(2), sibling(3),
    //        inner(4); nesting composes outer, inner, sibling — so the
    //        inner/sibling pair is emitted against Chrome's order.
    // All three carry a background COLOUR. The audit counts an inversion only
    // where both nodes put ink down: the sibling drawn last now covers the
    // inner node, which shows only if both paint. And `outer` must paint too,
    // or it would be drawn where its first ink lands (after the sibling) and
    // the inversion would not exist at all. A fixture of style-less divs would
    // drive this to zero and assert nothing. Index 31 is "rgb(9, 11, 16)".
    const std::string names = "[0,1,2,3,3,3]";
    const std::string types = "[9,1,1,1,1,1]";
    const std::string parents = "[-1,0,1,2,3,2]";
    const std::string attributes = "[[],[],[],[],[],[]]";
    const std::string styles =
        "[[11,11,14],[11,11,14],[11,11,14],[31,11,14],[31,11,14],[31,11,14]]";
    const std::string inkless_styles =
        "[[11,11,14],[11,11,14],[11,11,14],[11,11,14],[11,11,14],[11,11,14]]";
    const std::string paint_names =
        R"(["background-color","background-image","display"])";
    const std::string paint_orders = "[0,1,1,2,4,3]";

    const auto overlapping = lower_snapshot(
        {
            .node_names = names,
            .node_types = types,
            .parents = parents,
            .attributes = attributes,
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = styles,
            .bounds = "[[0,0,300,300],[0,0,300,300],[0,0,300,300],"
                      "[20,20,100,100],[40,40,60,60],[60,60,100,100]]",
            .paint_orders = paint_orders,
            .computed_names = paint_names,
        },
        "reorder-visible");
    CHECK(overlapping.counts.lowered == 5);
    CHECK(overlapping.counts.hoisted_escapes == 0);  // not the same effect
    CHECK(overlapping.counts.overlapping_reorders == 1);
    // Named, not just counted: a bare total says a panel can paint wrong
    // without saying where, and finding the pair by eye means diffing two
    // renders.
    CHECK(overlapping.counts.overlapping_reorder_pairs.size() == 1);

    // The SAME document, over the same overlapping boxes, with nothing painting.
    // The painter has no ink to show out of order, so this must not count —
    // which is what stops the number being a tally of how hierarchical a
    // document happens to be.
    const auto inkless = lower_snapshot(
        {
            .node_names = names,
            .node_types = types,
            .parents = parents,
            .attributes = attributes,
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = inkless_styles,
            .bounds = "[[0,0,300,300],[0,0,300,300],[0,0,300,300],"
                      "[20,20,100,100],[40,40,60,60],[60,60,100,100]]",
            .paint_orders = paint_orders,
            .computed_names = paint_names,
        },
        "reorder-inkless");
    CHECK(inkless.counts.lowered == 5);
    CHECK(inkless.counts.overlapping_reorders == 0);

    // The identical inversion with the two boxes moved apart. A painter cannot
    // show a reorder of disjoint boxes, so the audit must NOT count it — which
    // is what makes the number above a fidelity measure rather than a tally of
    // how hierarchical the document happens to be.
    const auto disjoint = lower_snapshot(
        {
            .node_names = names,
            .node_types = types,
            .parents = parents,
            .attributes = attributes,
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = styles,
            .bounds = "[[0,0,300,300],[0,0,300,300],[0,0,300,300],"
                      "[20,20,100,100],[40,40,60,60],[200,200,50,50]]",
            .paint_orders = paint_orders,
        },
        "reorder-invisible");
    CHECK(disjoint.counts.lowered == 5);
    CHECK(disjoint.counts.overlapping_reorders == 0);
}

TEST_CASE("a layout object Chrome did not rank is counted, not assumed",
          "[browser-capture][native-lowering]") {
    // Absent paint order is reported rather than defaulted, because zero is a
    // legitimate rank: silently reading it as zero reorders the panel into
    // document order while every number still looks like real data. The other
    // cases assert this counter is zero, so it is driven non-zero here.
    //
    // nodes: 0 #document, 1 HTML (unranked), 2 BODY, 3 DIV
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3]",
            .node_types = "[9,1,1,1]",
            .parents = "[-1,0,1,2]",
            .attributes = "[[],[],[],[]]",
            .layout_nodes = "[0,1,2,3]",
            .styles = "[[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,50,50],[0,0,50,50],[0,0,50,50],[10,10,20,20]]",
            .paint_orders = "[0,-1,0,1]",
        },
        "unranked");
    CHECK(lowered.counts.missing_paint_order == 1);
    CHECK(lowered.counts.lowered == 3);
    CHECK(lowered.counts.hoisted_escapes == 0);
    // It is still lowered, carrying the rank Chrome did not give it, so a
    // consumer sees the gap rather than a plausible zero.
    const auto* unranked = find_named(lowered.root, "html");
    REQUIRE(unranked != nullptr);
    CHECK(attribute(*unranked, "paint_order") == "-1");
}

TEST_CASE("a collapsed whitespace run is dropped and a real one is not",
          "[browser-capture][native-lowering]") {
    // Chrome lays out the whitespace between elements as its own text run with
    // a real box. Emitting it adds an invisible node to every gap in the
    // design; dropping ALL text is the failure in the other direction, and a
    // counter only ever asserted at zero cannot tell the two apart.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV, 4 #text "   ",
    //        5 DIV, 6 #text "Level"
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,28,3,28]",
            .node_types = "[9,1,1,1,3,1,3]",
            .parents = "[-1,0,1,2,3,2,5]",
            .attributes = "[[],[],[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4,5,6]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14],"
                      "[11,14]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[10,10,80,20],[10,10,80,20],[10,40,80,20],"
                      "[10,40,80,20]]",
            .paint_orders = "[0,1,1,2,3,4,5]",
            .texts = "[-1,-1,-1,-1,29,-1,30]",
        },
        "blank-text");
    CHECK(lowered.counts.skipped_blank_text == 1);
    // Not the zero-area gate: the whitespace run has a real box, and only the
    // blank-text test can be what dropped it.
    CHECK(lowered.counts.skipped_empty_box == 0);
    CHECK(lowered.counts.text == 1);
    CHECK(lowered.counts.lowered == 5);

    const auto* text = find_by_text(lowered.root, "Level");
    REQUIRE(text != nullptr);
    CHECK(count_nodes(lowered.root, [](const IRNode& node) {
              return node.type == "text";
          }) == 1);
}

TEST_CASE("a zero-area layout object is not lowered",
          "[browser-capture][native-lowering]") {
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3]",
            .node_types = "[9,1,1,1]",
            .parents = "[-1,0,1,2]",
            .attributes = "[[],[],[],[]]",
            .layout_nodes = "[0,1,2,3]",
            .styles = "[[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,50,50],[0,0,50,50],[0,0,50,50],[10,10,0,0]]",
            .paint_orders = "[0,1,1,2]",
        },
        "empty");
    CHECK(lowered.counts.skipped_empty_box == 1);
    CHECK(lowered.counts.lowered == 2);
}

TEST_CASE("a child that paints before its parent is hoisted and flagged",
          "[browser-capture][native-lowering]") {
    // A nested painter draws a parent's own box before anything inside it, so
    // a negative-`z-index` child — or a descendant that escaped to an outer
    // stacking context — has an order that cannot be expressed in place. It is
    // moved out and SAID SO. Silently leaving it nested would paint it over the
    // parent it belongs under, which looks deliberate and is not.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV, 4 DIV inside it painting first
    const auto lowered = lower_snapshot(
        {
            .node_names = "[0,1,2,3,3]",
            .node_types = "[9,1,1,1,1]",
            .parents = "[-1,0,1,2,3]",
            .attributes = "[[],[],[],[],[]]",
            .layout_nodes = "[0,1,2,3,4]",
            .styles = "[[11,14],[11,14],[11,14],[11,14],[11,14]]",
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[20,20,100,100],[30,30,40,40]]",
            .paint_orders = "[0,1,1,5,2]",
        },
        "hoist");
    const auto& counts = lowered.counts;
    const auto& root = lowered.root;
    CHECK(counts.lowered == 4);
    CHECK(counts.hoisted_escapes == 1);

    const auto* body = find_named(root, "body");
    REQUIRE(body != nullptr);
    // Both DIVs are now siblings under <body>, in Chrome's order.
    REQUIRE(body->children.size() == 2);
    const auto& escaped = body->children[0];
    const auto& outer = body->children[1];
    CHECK(attribute(escaped, "paint_order") == "2");
    CHECK(attribute(outer, "paint_order") == "5");

    // The diagnostic is on the node, naming what it was taken out of.
    CHECK(attribute(escaped, "paint_order_hoisted") == "1");
    CHECK(attribute(escaped, "hoisted_from") == *outer.stable_anchor_id);
    CHECK(attribute(outer, "paint_order_hoisted").empty());

    // Its anchor still records where it lives in the DOM. Hoisting is a
    // rendering accommodation, not a claim about the design's structure, and an
    // edit stored against it has to survive the accommodation going away.
    CHECK(*escaped.stable_anchor_id == "capture:html[0]/body[0]/div[0]/div[0]");

    // Hoisting is what keeps the composed order faithful, so nothing was
    // reordered against Chrome in the process.
    CHECK(counts.overlapping_reorders == 0);
}

TEST_CASE("anchors survive a differently serialized capture",
          "[browser-capture][native-lowering]") {
    // The same document, captured twice: the layout array is in a different
    // order and the paint orders differ, which is what a re-capture of a live
    // page routinely produces. The anchors an agent's edits are stored against
    // must not notice. An anchor keyed on a position within one capture's own
    // serialization — a layout index — fails exactly here.
    //
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 DIV, 4 DIV, 5 DIV inside node 3
    const std::string names = "[0,1,2,3,3,3]";
    const std::string types = "[9,1,1,1,1,1]";
    const std::string parents = "[-1,0,1,2,2,3]";
    const std::string attributes = "[[],[],[],[],[],[]]";
    const std::string styles =
        "[[11,14],[11,14],[11,14],[11,14],[11,14],[11,14]]";

    const auto a = lower_snapshot(
        {
            .node_names = names,
            .node_types = types,
            .parents = parents,
            .attributes = attributes,
            .layout_nodes = "[0,1,2,3,4,5]",
            .styles = styles,
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[10,10,80,80],[100,10,80,80],[20,20,40,40]]",
            .paint_orders = "[0,1,1,2,3,4]",
        },
        "anchors-a");
    const auto b = lower_snapshot(
        {
            .node_names = names,
            .node_types = types,
            .parents = parents,
            .attributes = attributes,
            // node 4 serialized before node 3, and ranked differently
            .layout_nodes = "[0,1,2,4,3,5]",
            .styles = styles,
            .bounds = "[[0,0,200,200],[0,0,200,200],[0,0,200,200],"
                      "[100,10,80,80],[10,10,80,80],[20,20,40,40]]",
            .paint_orders = "[0,1,1,3,2,4]",
        },
        "anchors-b");
    CHECK(a.counts.lowered == 5);
    CHECK(b.counts.lowered == 5);

    const auto list_a = anchors(a.root);
    const auto list_b = anchors(b.root);
    const std::set<std::string> set_a(list_a.begin(), list_a.end());
    const std::set<std::string> set_b(list_b.begin(), list_b.end());
    CHECK(set_a == set_b);
    CHECK(set_a == std::set<std::string>{
                       "capture:html[0]",
                       "capture:html[0]/body[0]",
                       "capture:html[0]/body[0]/div[0]",
                       "capture:html[0]/body[0]/div[0]/div[0]",
                       "capture:html[0]/body[0]/div[1]",
                   });
}

TEST_CASE("native lowering refuses a capture with no DOM snapshot",
          "[browser-capture][native-lowering]") {
    // Falling back to the photograph here would report a native panel that is
    // a picture — the exact failure this work exists to end.
    const auto directory =
        fs::temp_directory_path() / "pulp-native-lowering-no-snapshot";
    fs::remove_all(directory);
    fs::create_directories(directory);
    for (const auto& name : {"browser.png", "semantic-report.json",
                             "tokens.json", "capture.json"}) {
        fs::copy_file(fs::path(PULP_BROWSER_CAPTURE_STYLE_FIXTURE_DIR) / name,
                      directory / name,
                      fs::copy_options::overwrite_existing);
    }

    BrowserCaptureIrOptions options;
    options.native_panel_lowering = true;
    const auto result =
        lower_browser_capture_to_ir(directory / "capture.json", options);
    CHECK_FALSE(result);
    CHECK(result.error.find("DOM snapshot") != std::string::npos);

    // The same capture still lowers on the A-side, so this is a native-mode
    // refusal rather than a broken envelope.
    const auto capture = lower_browser_capture_to_ir(
        directory / "capture.json", BrowserCaptureIrOptions{});
    CHECK(capture);
    fs::remove_all(directory);
}

// Census over a capture directory named by the environment, so the numbers in a
// report come from running the real path over a real design rather than from a
// fixture sized to be readable. Hidden by default (`[.]`) because it needs a
// capture that is not committed; selecting it without one FAILS rather than
// passing quietly, so it can never become a test that proves nothing.
// Tagged ONLY `[.real-design]`: it must not be swept up by a `[native-lowering]`
// or `[browser-capture]` filter, which would fail a clean run for want of a
// capture nobody asked it to supply.
//   PULP_NATIVE_LOWERING_CAPTURE=<capture-dir> \
//     pulp-test-browser-capture-import "[.real-design]" -s
TEST_CASE("whole-tree lowering census over a real captured design",
          "[.real-design]") {
    const char* directory = std::getenv("PULP_NATIVE_LOWERING_CAPTURE");
    REQUIRE(directory != nullptr);
    const auto envelope = fs::path(directory) / "capture.json";
    REQUIRE(fs::is_regular_file(envelope));

    BrowserCaptureIrOptions capture_options;
    const auto capture =
        lower_browser_capture_to_ir(envelope, capture_options);
    INFO("A-side error: " << capture.error);
    REQUIRE(capture.design_ir);

    BrowserCaptureIrOptions native_options;
    native_options.native_panel_lowering = true;
    const auto native = lower_browser_capture_to_ir(envelope, native_options);
    INFO("native error: " << native.error);
    REQUIRE(native.design_ir);

    const auto& before = capture.design_ir->root;
    const auto& after = native.design_ir->root;
    const auto report = [](const IRNode& root, const char* label) {
        WARN(label << " root children: " << root.children.size());
        WARN("  total nodes in tree: "
             << count_nodes(root, [](const IRNode&) { return true; }));
        for (const char* key : {"native_painted_nodes", "native_nodes_lowered",
                                "native_nodes_native",
                                "native_nodes_image_asset",
                                "native_nodes_element_capture_fallback",
                                "native_nodes_text", "native_nodes_pooled",
                                "native_nodes_missing_paint_order",
                                "native_tree_root_children",
                                "native_tree_depth",
                                "native_nodes_hoisted",
                                "native_nodes_overlapping_reorders",
                                "native_nodes_clip_over_applied",
                                "native_nodes_clip_lost",
                                "native_nodes_skipped_empty_box",
                                "native_nodes_skipped_blank_text",
                                "native_nodes_skipped_non_visual",
                                "controls_lowered"}) {
            const auto it = root.attributes.find(key);
            if (it != root.attributes.end())
                WARN("  " << key << " = " << it->second);
        }
    };
    report(before, "capture");
    report(after, "native");

    CHECK_FALSE(any_capture_node(after));
    CHECK(count_nodes(after, [](const IRNode&) { return true; }) >
          count_nodes(before, [](const IRNode&) { return true; }));

    // A real design is nested, and every node in it is anchorable. Both are
    // asserted here rather than only read off the report, so a regression that
    // reflattens the tree fails a test instead of changing a printed number
    // nobody diffs.
    const auto tree_depth = [&after]() {
        int deepest = 0;
        for (const auto& entry : composed(after))
            deepest = std::max(deepest, entry.depth);
        return deepest;
    }();
    CHECK(tree_depth >= 3);
    for (const auto& entry : composed(after)) {
        if (entry.node->attributes.count("paint_class") == 0) continue;
        INFO("node " << entry.node->name);
        REQUIRE(entry.node->stable_anchor_id);
        CHECK_FALSE(entry.node->stable_anchor_id->empty());
    }
}

// Writes the natively-lowered IR for a capture directory so the panel can be
// rendered from its own nodes and scored against Chrome's pixels. Separate tag
// from the census so neither drags the other into a run that has no capture.
//   PULP_NATIVE_LOWERING_CAPTURE=<capture-dir> \
//   PULP_NATIVE_LOWERING_IR_OUT=<path.ir.json> \
//     pulp-test-browser-capture-import "[.native-ir-emit]" -s
TEST_CASE("natively lowered IR is emitted for a real captured design",
          "[.native-ir-emit]") {
    const char* directory = std::getenv("PULP_NATIVE_LOWERING_CAPTURE");
    const char* out = std::getenv("PULP_NATIVE_LOWERING_IR_OUT");
    REQUIRE(directory != nullptr);
    REQUIRE(out != nullptr);
    const auto envelope = fs::path(directory) / "capture.json";
    REQUIRE(fs::is_regular_file(envelope));

    BrowserCaptureIrOptions native_options;
    native_options.native_panel_lowering = true;
    const auto native = lower_browser_capture_to_ir(envelope, native_options);
    INFO("native error: " << native.error);
    REQUIRE(native.design_ir);

    // The photograph must be gone from the tree before anything downstream
    // reads it. Asserted here as well as on the written artifact, because a
    // score over a composite that still contains the capture measures nothing.
    REQUIRE_FALSE(any_capture_node(native.design_ir->root));

    for (const char* key : {"native_painted_nodes", "native_nodes_native",
                            "native_nodes_image_asset",
                            "native_nodes_element_capture_fallback",
                            "native_nodes_text", "native_nodes_pooled",
                            "native_nodes_missing_paint_order",
                            "native_tree_depth", "native_nodes_hoisted",
                            "native_nodes_overlapping_reorders",
                            "native_nodes_clip_over_applied",
                            "native_nodes_clip_lost",
                            "native_nodes_skipped_empty_box",
                            "native_nodes_skipped_blank_text",
                            "native_nodes_skipped_non_visual"}) {
        const auto it = native.design_ir->root.attributes.find(key);
        if (it != native.design_ir->root.attributes.end())
            WARN("  " << key << " = " << it->second);
    }
    WARN("  root_width = " << native.design_ir->root.style.width.value_or(-1));
    WARN("  root_height = " << native.design_ir->root.style.height.value_or(-1));

    std::ofstream stream(out, std::ios::binary);
    REQUIRE(stream.good());
    stream << pulp::view::serialize_design_ir(*native.design_ir);
    stream.close();
    REQUIRE(fs::is_regular_file(out));
    REQUIRE(fs::file_size(out) > 0);
}

// ── Form controls ───────────────────────────────────────────────────────────
//
// An `<input>`'s value and a closed `<select>`'s selected option are painted by
// Chrome inside a user-agent shadow tree DOMSnapshot never serializes. The only
// trace of either string is control state (`inputValue`, `optionSelected`), so
// a lowering that reads DOM text alone draws every field empty.

TEST_CASE("form controls draw the string their own state holds",
          "[browser-capture][native-lowering][form-controls]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 INPUT[type=text] (themed), 4 SELECT
    // (appearance:none) holding 5 OPTION (selected) / 6 its text and 7 OPTION /
    // 8 its text, 9 INPUT[type=checkbox] (themed), 10 SELECT (themed) holding
    // 11 OPTION (selected) / 12 its text. Options have no layout row, exactly
    // as Chrome reports them for a closed select.
    //
    // Row order: display, appearance, padding (top, right, bottom, left),
    // border widths (top, right, bottom, left), font-size, color, text-align.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,4,5,6,5,6,3,4,5,6]",
        .node_types = "[9,1,1,1,1,1,3,1,3,1,1,1,3]",
        .parents = "[-1,0,1,2,2,4,5,4,7,2,2,10,11]",
        .attributes = "[[],[],[],[7,8],[],[],[],[],[],[7,12],[],[],[]]",
        .layout_nodes = "[1,2,3,4,9,10]",
        .styles = "[[14,15,17,17,17,17,17,17,17,17,20,21,22],"
                  "[14,15,17,17,17,17,17,17,17,17,20,21,22],"
                  "[24,16,18,19,18,19,18,18,18,18,20,21,22],"
                  "[24,15,17,19,17,19,18,18,18,18,20,21,22],"
                  "[24,16,17,17,17,17,17,17,17,17,20,21,22],"
                  "[24,16,17,19,17,19,18,18,18,18,20,21,22]]",
        .bounds = "[[0,0,200,140],[0,0,200,140],[10,10,150,24],"
                  "[10,40,150,24],[10,70,13,13],[10,90,150,24]]",
        .paint_orders = "[0,1,2,3,4,5]",
        .computed_names = R"(["display","appearance","padding-top","padding-right",)"
                          R"("padding-bottom","padding-left","border-top-width",)"
                          R"("border-right-width","border-bottom-width","border-left-width",)"
                          R"("font-size","color","text-align"])",
        .strings = R"J("#document","HTML","BODY","INPUT","SELECT","OPTION","#text",)J"
                   R"J("type","text","Patch 1","  Bank\n A ","Bank B","checkbox",)J"
                   R"J("on","block","none","auto","0px","1px","6px","13px",)J"
                   R"J("rgb(31, 41, 51)","start","Auto","inline-block")J",
        .extra_nodes = R"(,"nodeValue":[-1,-1,-1,-1,-1,-1,10,-1,11,-1,-1,-1,23])"
                       R"(,"inputValue":{"index":[3,9],"value":[9,13]})"
                       R"(,"optionSelected":{"index":[5,11]})",
        // The text field's author box styling dropped the theme; the checkbox
        // is the theme's; the themed select has no verdict at all.
        .extra_top = R"(,"formControlTheme":{"controls":[)"
                     R"({"node_index":3,"theme":"author"},)"
                     R"({"node_index":4,"theme":"none"},)"
                     R"({"node_index":9,"theme":"native"}]})",
    };
    const auto lowered = lower_snapshot(spec, "form-control-values");

    std::vector<const IRNode*> values;
    std::vector<const IRNode*> owners;
    const std::function<void(const IRNode&)> collect = [&](const IRNode& node) {
        for (const auto& child : node.children) {
            if (child.name == "#control-value") {
                values.push_back(&child);
                owners.push_back(&node);
            }
            collect(child);
        }
    };
    collect(lowered.root);

    // The text field (themed or not, its value sits in the content box) and
    // the author-styled select. Not the checkbox, whose `on` is never drawn,
    // and not the themed select, whose arrow room no computed length records.
    REQUIRE(values.size() == 2);
    CHECK(lowered.counts.control_value_text == 2);

    CHECK(values[0]->type == "text");
    CHECK(values[0]->text_content == "Patch 1");
    CHECK(attribute(*owners[0], "source_tag") == "input");
    // Placed in the content box: border 1px plus padding 1px/6px in from
    // (10,10), inside a 150x24 border box. A child is offset from its parent's
    // padding box, so only the padding shows in the offsets.
    CHECK(values[0]->style.left.value_or(-1.0f) == Catch::Approx(6.0f));
    CHECK(values[0]->style.top.value_or(-1.0f) == Catch::Approx(1.0f));
    CHECK(values[0]->style.width.value_or(-1.0f) == Catch::Approx(136.0f));
    CHECK(values[0]->style.height.value_or(-1.0f) == Catch::Approx(20.0f));
    CHECK(values[0]->style.font_size.value_or(-1.0f) == Catch::Approx(13.0f));
    CHECK(values[0]->style.color.value_or("") == "rgb(31, 41, 51)");
    CHECK(values[0]->style.white_space.value_or("") == "nowrap");

    // The selected option's label, whitespace collapsed as the closed select
    // shows it — and never the unselected option's.
    CHECK(values[1]->text_content == "Bank A");
    CHECK(attribute(*owners[1], "source_tag") == "select");
    CHECK(values[1]->style.left.value_or(-1.0f) == Catch::Approx(6.0f));
    CHECK(values[1]->style.top.value_or(-1.0f) == Catch::Approx(0.0f));
    CHECK(values[1]->style.height.value_or(-1.0f) == Catch::Approx(22.0f));

    // Every control whose computed appearance is not `none` records it, but
    // only the capture's verdict says whether the theme painted: an
    // `appearance: auto` control with author box styling is painted from CSS.
    const int auto_appearance = count_nodes(
        lowered.root, [](const IRNode& n) { return attribute(n, "native_appearance") == "auto"; });
    CHECK(auto_appearance == 3);
    CHECK(lowered.counts.native_appearance_controls == 1);
    CHECK(attribute(*owners[0], "native_theme") == "author");
    const auto* checkbox = find_node(
        lowered.root, [](const IRNode& n) { return attribute(n, "native_theme") == "native"; });
    REQUIRE(checkbox != nullptr);
    CHECK(attribute(*checkbox, "source_tag") == "input");
    const int unresolved = count_nodes(
        lowered.root, [](const IRNode& n) { return attribute(n, "native_theme") == "unresolved"; });
    CHECK(unresolved == 1);
}

TEST_CASE("theme-painted ranges, checkboxes and radios record the state the theme paints",
          "[browser-capture][native-lowering][form-controls]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 INPUT[type=range] (themed,
    // disabled, accented), 4 INPUT[type=checkbox] (themed, checked by state
    // only), 5 INPUT[type=radio name=mode] (themed, checked), 6
    // INPUT[type=range] whose author styling dropped the theme.
    //
    // Row order: display, appearance, accent-color, color-scheme,
    // background-color.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,3,3,3]",
        .node_types = "[9,1,1,1,1,1,1]",
        .parents = "[-1,0,1,2,2,2,2]",
        .attributes = "[[],[],[],[4,5,6,7,8,9,10,11,12,13],[4,14],[4,15,16,17],[4,5]]",
        .layout_nodes = "[1,2,3,4,5,6]",
        .styles = "[[18,19,19,21,26],[18,19,19,21,26],[22,19,20,21,25],[22,19,19,24,25],"
                  "[22,19,19,21,25],[22,19,19,21,25]]",
        .bounds = "[[0,0,300,200],[0,0,300,200],[10.59375,10.5,129,16],"
                  "[10,40,13,13],[30,40,13,13],[10,70,129,16]]",
        .paint_orders = "[0,1,2,3,4,5]",
        .computed_names =
            R"(["display","appearance","accent-color","color-scheme","background-color"])",
        .strings = R"J("#document","HTML","BODY","INPUT","type","range","min","0","max","1",)J"
                   R"J("step","0.001","disabled","","checkbox","radio","name","mode","block",)J"
                   R"J("auto","rgb(71, 180, 235)","normal","inline-block","0.25","dark",)J"
                   R"J("rgb(255, 255, 255)","rgba(0, 0, 0, 0)")J",
        .extra_nodes = R"(,"inputValue":{"index":[3],"value":[23]})"
                       R"(,"inputChecked":{"index":[4,5]})",
        .extra_top = R"(,"formControlTheme":{"controls":[)"
                     R"({"node_index":3,"theme":"native"},)"
                     R"({"node_index":4,"theme":"native"},)"
                     R"({"node_index":5,"theme":"native"},)"
                     R"({"node_index":6,"theme":"author"}]})",
    };
    const auto lowered = lower_snapshot(spec, "form-control-theme-state");
    const auto by_control = [&](const std::string& control) {
        return find_node(lowered.root,
                         [&](const IRNode& n) { return attribute(n, "ua_control") == control; });
    };

    const auto* range = by_control("range");
    REQUIRE(range != nullptr);
    CHECK(attribute(*range, "ua_min") == "0");
    CHECK(attribute(*range, "ua_max") == "1");
    CHECK(attribute(*range, "ua_step") == "0.001");
    // The live value, from control state rather than the `value` attribute.
    CHECK(attribute(*range, "ua_value") == "0.25");
    CHECK(attribute(*range, "ua_disabled") == "1");
    CHECK(attribute(*range, "ua_accent") == "rgb(71, 180, 235)");
    CHECK(attribute(*range, "ua_color_scheme") == "normal");
    CHECK_FALSE(range->attributes.contains("ua_checked"));

    const auto* checkbox = by_control("checkbox");
    REQUIRE(checkbox != nullptr);
    // Checked by `inputChecked` alone: no `checked` attribute was authored.
    CHECK(attribute(*checkbox, "ua_checked") == "1");
    CHECK(attribute(*checkbox, "ua_color_scheme") == "dark");
    // `auto` is the theme's own accent, so nothing is recorded for it.
    CHECK_FALSE(checkbox->attributes.contains("ua_accent"));
    CHECK_FALSE(checkbox->attributes.contains("ua_disabled"));

    const auto* radio = by_control("radio");
    REQUIRE(radio != nullptr);
    CHECK(attribute(*radio, "ua_checked") == "1");
    CHECK(attribute(*radio, "ua_radio_group") == "mode");

    // The white background a range or checkbox reports is the user-agent
    // default the theme replaces, so a theme-painted control carries none.
    CHECK_FALSE(range->style.background_color.has_value());
    CHECK_FALSE(checkbox->style.background_color.has_value());

    // The author-styled range is painted from CSS: no theme state at all, and
    // its computed background is kept.
    const int recorded = count_nodes(
        lowered.root, [](const IRNode& n) { return n.attributes.contains("ua_control"); });
    CHECK(recorded == 3);
    const auto* styled = find_node(
        lowered.root, [](const IRNode& n) { return attribute(n, "native_theme") == "author"; });
    REQUIRE(styled != nullptr);
    CHECK(styled->style.background_color.value_or("") == "rgb(255, 255, 255)");
}

TEST_CASE("theme-painted buttons record their scheme and lose the UA box paint",
          "[browser-capture][native-lowering][form-controls]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 BUTTON (themed, disabled), 4
    // BUTTON (themed, dark scheme), 5 BUTTON whose author background dropped
    // the theme.
    //
    // Row order: display, appearance, color-scheme, background-color,
    // border-top-width, border-top-style.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,3,3]",
        .node_types = "[9,1,1,1,1,1]",
        .parents = "[-1,0,1,2,2,2]",
        .attributes = "[[],[],[],[4,5],[],[]]",
        .layout_nodes = "[1,2,3,4,5]",
        .styles = "[[6,7,8,12,15,16],[6,7,8,12,15,16],[9,7,8,11,14,17],[9,7,10,11,14,17],"
                  "[9,7,8,13,14,17]]",
        .bounds = "[[0,0,300,200],[0,0,300,200],[10,10,80,24],[10,40,80,24],[10,70,80,24]]",
        .paint_orders = "[0,1,2,3,4]",
        .computed_names = R"(["display","appearance","color-scheme","background-color",)"
                          R"("border-top-width","border-top-style"])",
        .strings = R"J("#document","HTML","BODY","BUTTON","disabled","","block","auto",)J"
                   R"J("normal","inline-block","dark","rgb(239, 239, 239)","rgba(0, 0, 0, 0)",)J"
                   R"J("rgb(200, 0, 0)","2px","0px","none","outset")J",
        .extra_top = R"(,"formControlTheme":{"controls":[)"
                     R"({"node_index":3,"theme":"native"},)"
                     R"({"node_index":4,"theme":"native"},)"
                     R"({"node_index":5,"theme":"author"}]})",
    };
    const auto lowered = lower_snapshot(spec, "form-control-theme-button");
    std::vector<const IRNode*> buttons;
    const std::function<void(const IRNode&)> collect = [&](const IRNode& node) {
        if (attribute(node, "source_tag") == "button")
            buttons.push_back(&node);
        for (const auto& child : node.children)
            collect(child);
    };
    collect(lowered.root);
    REQUIRE(buttons.size() == 3);

    CHECK(attribute(*buttons[0], "ua_control") == "button");
    CHECK(attribute(*buttons[0], "ua_disabled") == "1");
    CHECK(attribute(*buttons[0], "ua_color_scheme") == "normal");
    CHECK(attribute(*buttons[1], "ua_control") == "button");
    CHECK(attribute(*buttons[1], "ua_color_scheme") == "dark");
    CHECK_FALSE(buttons[1]->attributes.contains("ua_disabled"));
    // The grey fill and 2px outset border are the UA stylesheet's, which the
    // theme paints over; a theme-painted button carries neither.
    for (const auto* themed : {buttons[0], buttons[1]}) {
        CHECK_FALSE(themed->style.background_color.has_value());
        CHECK_FALSE(themed->style.border_top_width.has_value());
    }

    // The author-styled button is painted from CSS: no theme state, and its
    // own background and border are kept.
    CHECK(attribute(*buttons[2], "native_theme") == "author");
    CHECK_FALSE(buttons[2]->attributes.contains("ua_control"));
    CHECK(buttons[2]->style.background_color.value_or("") == "rgb(200, 0, 0)");
    CHECK(buttons[2]->style.border_top_width.value_or(0.0f) == Catch::Approx(2.0f));
}

TEST_CASE("theme-painted button inputs record push-button state and keep their label",
          "[browser-capture][native-lowering][form-controls]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 INPUT[type=submit] (themed, no
    // value), 4 INPUT[type=button value=Go] whose author background dropped
    // the theme, 5 INPUT[type=reset disabled] (themed, dark scheme).
    //
    // Row order: display, appearance, color-scheme, background-color, the
    // four border widths, border-top-style, the four paddings, font-size,
    // color.
    const std::string page = "[12,13,14,18,21,21,21,21,22,21,21,21,21,26,27]";
    const std::string themed = "[15,13,14,17,20,20,20,20,23,25,24,25,24,26,27]";
    const std::string styled = "[15,13,14,19,20,20,20,20,23,25,24,25,24,26,27]";
    const std::string dark = "[15,13,16,17,20,20,20,20,23,25,24,25,24,26,27]";
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,3,3]",
        .node_types = "[9,1,1,1,1,1]",
        .parents = "[-1,0,1,2,2,2]",
        .attributes = "[[],[],[],[4,5],[4,6,7,8],[4,9,10,11]]",
        .layout_nodes = "[1,2,3,4,5]",
        .styles = "[" + page + "," + page + "," + themed + "," + styled + "," + dark + "]",
        .bounds = "[[0,0,300,200],[0,0,300,200],[10,10,80,24],[10,40,80,24],[10,70,80,24]]",
        .paint_orders = "[0,1,2,3,4]",
        .computed_names = R"(["display","appearance","color-scheme","background-color",)"
                          R"("border-top-width","border-right-width","border-bottom-width",)"
                          R"("border-left-width","border-top-style","padding-top",)"
                          R"("padding-right","padding-bottom","padding-left","font-size",)"
                          R"("color"])",
        .strings = R"J("#document","HTML","BODY","INPUT","type","submit","button","value",)J"
                   R"J("Go","reset","disabled","","block","auto","normal","inline-block",)J"
                   R"J("dark","rgb(239, 239, 239)","rgba(0, 0, 0, 0)","rgb(200, 0, 0)",)J"
                   R"J("2px","0px","none","outset","6px","1px","13.3333px","rgb(0, 0, 0)")J",
        .extra_nodes = R"(,"inputValue":{"index":[4],"value":[8]})",
        .extra_top = R"(,"formControlTheme":{"controls":[)"
                     R"({"node_index":3,"theme":"native"},)"
                     R"({"node_index":4,"theme":"author"},)"
                     R"({"node_index":5,"theme":"native"}]})",
    };
    const auto lowered = lower_snapshot(spec, "form-control-theme-input-button");
    std::vector<const IRNode*> inputs;
    const std::function<void(const IRNode&)> collect = [&](const IRNode& node) {
        if (attribute(node, "source_tag") == "input")
            inputs.push_back(&node);
        for (const auto& child : node.children)
            collect(child);
    };
    collect(lowered.root);
    REQUIRE(inputs.size() == 3);
    const auto label = [](const IRNode& node) -> std::string {
        for (const auto& child : node.children)
            if (child.name == "#control-value")
                return child.text_content;
        return {};
    };

    // A submit input is the same theme part as a <button>; its label is the
    // UA default, drawn as the control's own text child.
    CHECK(attribute(*inputs[0], "ua_control") == "button");
    CHECK_FALSE(inputs[0]->style.background_color.has_value());
    CHECK_FALSE(inputs[0]->style.border_top_width.has_value());
    CHECK(label(*inputs[0]) == "Submit");

    CHECK(attribute(*inputs[2], "ua_control") == "button");
    CHECK(attribute(*inputs[2], "ua_disabled") == "1");
    CHECK(attribute(*inputs[2], "ua_color_scheme") == "dark");
    CHECK(label(*inputs[2]) == "Reset");

    // The author-styled input keeps its own paint and records no theme state.
    CHECK(attribute(*inputs[1], "native_theme") == "author");
    CHECK_FALSE(inputs[1]->attributes.contains("ua_control"));
    CHECK(inputs[1]->style.background_color.value_or("") == "rgb(200, 0, 0)");
    CHECK(label(*inputs[1]) == "Go");
}

namespace {

/// True when `needle` appears in any text run, name, or attribute value of the
/// lowered tree.
bool tree_mentions(const IRNode& node, const std::string& needle) {
    if (node.text_content.find(needle) != std::string::npos)
        return true;
    if (node.name.find(needle) != std::string::npos)
        return true;
    for (const auto& [key, value] : node.attributes) {
        if (value.find(needle) != std::string::npos)
            return true;
    }
    for (const auto& child : node.children) {
        if (tree_mentions(child, needle))
            return true;
    }
    return false;
}

} // namespace

TEST_CASE("an input's type is read as HTML reads it",
          "[browser-capture][native-lowering][form-controls]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 INPUT[type=Bogus],
    // 4 INPUT[type=" password "], 5 INPUT[type=PASSWORD]. An unknown type is
    // the Text state, the attribute is not trimmed, and it matches ASCII
    // case-insensitively: Chromium paints the first two as text fields with
    // their value in clear and masks the third.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,3,3]",
        .node_types = "[9,1,1,1,1,1]",
        .parents = "[-1,0,1,2,2,2]",
        .attributes = "[[],[],[],[4,5],[4,6],[4,7]]",
        .layout_nodes = "[1,2,3,4,5]",
        .styles = "[[11,17,13,13,13,13,13,13,13,13,16,18,19],"
                  "[11,17,13,13,13,13,13,13,13,13,16,18,19],"
                  "[11,12,14,15,14,15,14,14,14,14,16,18,19],"
                  "[11,12,14,15,14,15,14,14,14,14,16,18,19],"
                  "[11,12,14,15,14,15,14,14,14,14,16,18,19]]",
        .bounds = "[[0,0,200,110],[0,0,200,110],[10,10,150,24],"
                  "[10,40,150,24],[10,70,150,24]]",
        .paint_orders = "[0,1,2,3,4]",
        .computed_names = R"(["display","appearance","padding-top","padding-right",)"
                          R"("padding-bottom","padding-left","border-top-width",)"
                          R"("border-right-width","border-bottom-width","border-left-width",)"
                          R"("font-size","color","text-align"])",
        .strings = R"J("#document","HTML","BODY","INPUT","type","Bogus"," password ",)J"
                   R"J("PASSWORD","bogus-value","spaced-value","upper-secret",)J"
                   R"J("block","auto","0px","1px","6px","13px","none",)J"
                   R"J("rgb(31, 41, 51)","start")J",
        .extra_nodes = R"(,"nodeValue":[-1,-1,-1,-1,-1,-1])"
                       R"(,"inputValue":{"index":[3,4,5],"value":[8,9,10]})",
        .extra_top = R"(,"formControlTheme":{"controls":[)"
                     R"({"node_index":3,"theme":"native"},)"
                     R"({"node_index":4,"theme":"native"},)"
                     R"({"node_index":5,"theme":"native"}]})",
    };
    const auto lowered = lower_snapshot(spec, "input-type-normalisation");

    CHECK(find_by_text(lowered.root, "bogus-value") != nullptr);
    CHECK(find_by_text(lowered.root, "spaced-value") != nullptr);
    CHECK(find_by_text(lowered.root, "upper-secret") == nullptr);
    CHECK(lowered.counts.control_value_text == 2);

    CHECK(detail::normalized_input_type("") == "text");
    CHECK(detail::normalized_input_type("Bogus") == "text");
    CHECK(detail::normalized_input_type("CheckBox") == "checkbox");
    CHECK(detail::normalized_input_type(" password ") == "text");
}

TEST_CASE("a submit or reset button without a value draws the default label",
          "[browser-capture][native-lowering][form-controls]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 INPUT[type=submit],
    // 4 INPUT[type=reset], 5 INPUT[type=submit value=""], 6 INPUT[type=button].
    // Chrome labels the first two "Submit" and "Reset" in an en-US capture; an
    // empty `value` and a plain button label nothing.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,3,3,3]",
        .node_types = "[9,1,1,1,1,1,1]",
        .parents = "[-1,0,1,2,2,2,2]",
        .attributes = "[[],[],[],[4,5],[4,6],[4,5,7,8],[4,9]]",
        .layout_nodes = "[1,2,3,4,5,6]",
        .styles = "[[10,16,12,12,12,12,12,12,12,12,15,17,18],"
                  "[10,16,12,12,12,12,12,12,12,12,15,17,18],"
                  "[10,11,13,14,13,14,13,13,13,13,15,17,18],"
                  "[10,11,13,14,13,14,13,13,13,13,15,17,18],"
                  "[10,11,13,14,13,14,13,13,13,13,15,17,18],"
                  "[10,11,13,14,13,14,13,13,13,13,15,17,18]]",
        .bounds = "[[0,0,200,140],[0,0,200,140],[10,10,150,24],"
                  "[10,40,150,24],[10,70,150,24],[10,100,150,24]]",
        .paint_orders = "[0,1,2,3,4,5]",
        .computed_names = R"(["display","appearance","padding-top","padding-right",)"
                          R"("padding-bottom","padding-left","border-top-width",)"
                          R"("border-right-width","border-bottom-width","border-left-width",)"
                          R"("font-size","color","text-align"])",
        .strings = R"J("#document","HTML","BODY","INPUT","type","submit","reset",)J"
                   R"J("value","","button","block","auto","0px","1px","6px","13px",)J"
                   R"J("none","rgb(31, 41, 51)","center")J",
        .extra_nodes = R"(,"nodeValue":[-1,-1,-1,-1,-1,-1,-1])"
                       R"(,"inputValue":{"index":[3,4,5,6],"value":[-1,-1,8,-1]})",
    };
    const auto lowered = lower_snapshot(spec, "default-button-labels");

    CHECK(find_by_text(lowered.root, "Submit") != nullptr);
    CHECK(find_by_text(lowered.root, "Reset") != nullptr);
    CHECK(lowered.counts.control_value_text == 2);
}

TEST_CASE("a control masked by -webkit-text-security never draws its value",
          "[browser-capture][native-lowering][form-controls][security]") {
    // nodes: 0 #document, 1 HTML, 2 BODY, 3 INPUT[type=text] under
    // `-webkit-text-security: disc`, 4 INPUT[type=text] unmasked. Both are text
    // fields Chrome lays out identically; only the mask differs.
    //
    // Row order: display, appearance, padding (top, right, bottom, left),
    // border widths (top, right, bottom, left), font-size, color, text-align,
    // -webkit-text-security.
    const SnapshotSpec spec{
        .node_names = "[0,1,2,3,3]",
        .node_types = "[9,1,1,1,1]",
        .parents = "[-1,0,1,2,2]",
        .attributes = "[[],[],[],[4,5],[4,5]]",
        .layout_nodes = "[1,2,3,4]",
        .styles = "[[8,17,10,10,10,10,10,10,10,10,13,14,15,17],"
                  "[8,17,10,10,10,10,10,10,10,10,13,14,15,17],"
                  "[8,9,11,12,11,12,11,11,11,11,13,14,15,16],"
                  "[8,9,11,12,11,12,11,11,11,11,13,14,15,17]]",
        .bounds = "[[0,0,200,80],[0,0,200,80],[10,10,150,24],[10,40,150,24]]",
        .paint_orders = "[0,1,2,3]",
        .computed_names = R"(["display","appearance","padding-top","padding-right",)"
                          R"("padding-bottom","padding-left","border-top-width",)"
                          R"("border-right-width","border-bottom-width","border-left-width",)"
                          R"("font-size","color","text-align","-webkit-text-security"])",
        .strings = R"J("#document","HTML","BODY","INPUT","type","text","hunter2",)J"
                   R"J("visible-value","block","auto","0px","1px","6px","13px",)J"
                   R"J("rgb(31, 41, 51)","start","disc","none")J",
        .extra_nodes = R"(,"nodeValue":[-1,-1,-1,-1,-1])"
                       R"(,"inputValue":{"index":[3,4],"value":[6,7]})",
        .extra_top = R"(,"formControlTheme":{"controls":[)"
                     R"({"node_index":3,"theme":"native"},)"
                     R"({"node_index":4,"theme":"native"}]})",
    };
    const auto lowered = lower_snapshot(spec, "masked-control-value");

    // The unmasked twin is the positive control: the same lowering on the same
    // shape does draw a value, so an absent secret is the mask's doing.
    CHECK(find_by_text(lowered.root, "visible-value") != nullptr);
    CHECK(lowered.counts.control_value_text == 1);
    CHECK_FALSE(tree_mentions(lowered.root, "hunter2"));
}

namespace {

/// A panel of plain `div`s for the compositing-group cases: `display`,
/// `opacity`, `overflow`, `transform` and `background-color` per row.
///
/// Strings: 0 #document  1 HTML  2 BODY  3 DIV  4 block  5 "1"  6 "0.5"
///          7 none  8 visible  9 rgb(200, 200, 200)  10 rgba(0, 0, 0, 0)
///          11 matrix(2, 0, 0, 2, 0, 0)
constexpr std::string_view kGroupProperties =
    R"(["display","opacity","overflow","transform","background-color"])";
constexpr std::string_view kGroupStrings =
    R"J("#document","HTML","BODY","DIV","block","1","0.5","none","visible",)J"
    R"J("rgb(200, 200, 200)","rgba(0, 0, 0, 0)","matrix(2, 0, 0, 2, 0, 0)")J";
constexpr std::string_view kPlainRow = "[4,5,8,7,10]";
constexpr std::string_view kFilledRow = "[4,5,8,7,9]";
constexpr std::string_view kGroupRow = "[4,6,8,7,10]";
constexpr std::string_view kTransformedGroupRow = "[4,6,8,11,10]";

/// Six nodes: #document, HTML, BODY, then three `div`s whose parents, rows,
/// boxes and paint ranks the case supplies.
SnapshotSpec group_spec(std::string parents, std::string_view row3, std::string_view row4,
                        std::string_view row5, std::string box3, std::string box4, std::string box5,
                        std::string paint_orders) {
    const auto plain = std::string(kPlainRow);
    return SnapshotSpec{
        .node_names = "[0,1,2,3,3,3]",
        .node_types = "[9,1,1,1,1,1]",
        .parents = std::move(parents),
        .attributes = "[[],[],[],[],[],[]]",
        .layout_nodes = "[0,1,2,3,4,5]",
        .styles = "[" + plain + "," + plain + "," + plain + "," + std::string(row3) + "," +
                  std::string(row4) + "," + std::string(row5) + "]",
        .bounds =
            "[[0,0,200,100],[0,0,200,100],[0,0,200,100]," + box3 + "," + box4 + "," + box5 + "]",
        .paint_orders = std::move(paint_orders),
        .computed_names = std::string(kGroupProperties),
        .strings = std::string(kGroupStrings),
    };
}

const IRNode* translucent_node(const IRNode& root) {
    return find_node(
        root, [](const IRNode& node) { return node.style.opacity && *node.style.opacity < 1.0f; });
}

} // namespace

TEST_CASE("a flattened panel keeps a translucent group's descendants inside it",
          "[browser-capture][native-lowering][paint-order][opacity]") {
    // div.group{opacity:.5} holding one filled child, beside a filled sibling.
    // Hung off the root, the child would paint at full strength next to an
    // empty translucent box; the browser composites the two as one layer.
    const auto lowered = lower_snapshot(
        group_spec("[-1,0,1,2,3,2]", kGroupRow, kFilledRow, kFilledRow, "[10,10,100,60]",
                   "[20,20,40,20]", "[150,10,40,40]", "[0,1,1,2,3,4]"),
        "group-opacity-nested", {}, /*flatten_to_paint_order=*/true);

    CHECK(lowered.counts.isolating_groups_nested == 1);
    CHECK(lowered.counts.isolating_groups_refused == 0);
    CHECK(lowered.counts.max_depth == 2);
    const auto* group = translucent_node(lowered.root);
    REQUIRE(group != nullptr);
    CHECK(*group->style.opacity == Catch::Approx(0.5f));
    REQUIRE(group->children.size() == 1);
    const auto& child = group->children[0];
    CHECK(attribute(child, "paint_order") == "3");
    // Re-expressed against the group, and carrying no alpha of its own: the
    // group's layer applies it once.
    CHECK(*child.style.left == Catch::Approx(10.0f));
    CHECK(*child.style.top == Catch::Approx(10.0f));
    CHECK_FALSE(child.style.opacity.has_value());
    // Everything else stays a root child, in paint order.
    for (const auto& top : lowered.root.children)
        if (&top != group)
            CHECK(top.children.empty());
    CHECK(std::any_of(lowered.root.children.begin(), lowered.root.children.end(),
                      [](const IRNode& node) { return attribute(node, "paint_order") == "4"; }));
}

TEST_CASE("a translucent group inside a translucent group nests twice",
          "[browser-capture][native-lowering][paint-order][opacity]") {
    const auto lowered = lower_snapshot(group_spec("[-1,0,1,2,3,4]", kGroupRow, kGroupRow,
                                                   kFilledRow, "[10,10,100,60]", "[15,15,80,40]",
                                                   "[20,20,40,20]", "[0,1,1,2,3,4]"),
                                        "group-opacity-twice", {}, /*flatten_to_paint_order=*/true);

    CHECK(lowered.counts.isolating_groups_nested == 2);
    CHECK(lowered.counts.max_depth == 3);
    const auto* outer = translucent_node(lowered.root);
    REQUIRE(outer != nullptr);
    REQUIRE(outer->children.size() == 1);
    const auto& inner = outer->children[0];
    REQUIRE(inner.style.opacity);
    CHECK(*inner.style.opacity == Catch::Approx(0.5f));
    REQUIRE(inner.children.size() == 1);
    CHECK_FALSE(inner.children[0].style.opacity.has_value());
    CHECK(*inner.children[0].style.left == Catch::Approx(5.0f));
}

TEST_CASE("a translucent group that cannot be nested exactly stays flat and says why",
          "[browser-capture][native-lowering][paint-order][opacity]") {
    const auto refused = [](const SnapshotSpec& spec, const std::string& name) {
        const auto lowered = lower_snapshot(spec, name, {}, /*flatten_to_paint_order=*/true);
        CHECK(lowered.counts.isolating_groups_nested == 0);
        CHECK(lowered.counts.isolating_groups_refused == 1);
        CHECK(lowered.counts.max_depth == 1);
        const auto* group = translucent_node(lowered.root);
        REQUIRE(group != nullptr);
        CHECK(group->children.empty());
        return attribute(*group, "isolating_group_refused");
    };
    SECTION("a descendant reaching past the group's box") {
        // The group's layer is the size of its box, so nesting would cut the
        // child where it overhangs.
        CHECK(
            refused(group_spec("[-1,0,1,2,3,2]", kGroupRow, kFilledRow, kFilledRow, "[10,10,60,60]",
                               "[50,20,40,20]", "[150,10,40,40]", "[0,1,1,2,3,4]"),
                    "group-opacity-overhang") == "descendant-ink-outside-group");
    }
    SECTION("an outside node painting between the group and its descendant") {
        CHECK(
            refused(group_spec("[-1,0,1,2,3,2]", kGroupRow, kFilledRow, kFilledRow,
                               "[10,10,100,60]", "[20,20,40,20]", "[30,30,40,40]", "[0,1,1,2,4,3]"),
                    "group-opacity-interleaved") == "interleaved-paint-order");
    }
}

TEST_CASE("a scaled translucent group still nests, at its scaled page box",
          "[browser-capture][native-lowering][paint-order][opacity]") {
    // An axis-preserving transform reaches the IR only through the boxes,
    // which are already Chrome's post-transform page boxes, so nesting adds no
    // second transform and the group stays exact.
    const auto lowered = lower_snapshot(
        group_spec("[-1,0,1,2,3,2]", kTransformedGroupRow, kFilledRow, kFilledRow, "[10,10,100,60]",
                   "[20,20,40,20]", "[150,10,40,40]", "[0,1,1,2,3,4]"),
        "group-opacity-scaled", {}, /*flatten_to_paint_order=*/true);
    CHECK(lowered.counts.isolating_groups_nested == 1);
    const auto* group = translucent_node(lowered.root);
    REQUIRE(group != nullptr);
    CHECK_FALSE(group->style.transform.has_value());
    REQUIRE(group->children.size() == 1);
    CHECK(*group->children[0].style.left == Catch::Approx(10.0f));
}

TEST_CASE("device-grid opacity groups contain ink on the same edge as the clip",
          "[browser-capture][native-lowering][paint-order][opacity][device-grid]") {
    // The group starts at 10.625 CSS px. At DPR 2 its first painted edge is
    // 10.5. Preserve the group alpha while leaving solved layout fractional.
    for (const bool clips : {false, true}) {
        CAPTURE(clips);
        auto spec = group_spec("[-1,0,1,2,3,2]", clips ? "[4,6,12,7,10]" : kGroupRow, kFilledRow,
                               kFilledRow, "[10.625,10,100,60]",
                               clips ? "[9,20,104,20]" : "[10.5,20,40,20]", "[150,10,40,40]",
                               "[0,1,1,2,3,4]");
        spec.strings += R"(,"hidden")";
        spec.extra_top = R"(,"paintDeviceScale":2)";
        const auto lowered = lower_snapshot(spec, "group-opacity-device-grid", {}, true, 2.0);
        CHECK(lowered.counts.isolating_groups_nested == 1);
        CHECK(lowered.counts.isolating_groups_refused == 0);
        const auto* group = translucent_node(lowered.root);
        REQUIRE(group != nullptr);
        REQUIRE(group->children.size() == 1);
        CHECK(*group->style.opacity == Catch::Approx(0.5f));
        CHECK(*group->style.left == Catch::Approx(10.625f));
        const auto& child = group->children.front();
        CHECK_FALSE(child.style.opacity.has_value());
        if (clips) {
            REQUIRE(child.style.clip_rect);
            CHECK(child.style.clip_rect->x == Catch::Approx(1.5f));
            CHECK(child.style.clip_rect->width == Catch::Approx(100.0f));
            CHECK_FALSE(group->style.overflow.has_value());
        } else {
            // A mismatched launch scale uses the legacy CSS-edge snap for both
            // the captured box paint and the opacity containment audit.
            const auto legacy = lower_snapshot(spec, "group-opacity-legacy", {}, true, 1.0);
            CHECK(legacy.counts.isolating_groups_nested == 1);
            CHECK(legacy.counts.isolating_groups_refused == 0);
        }
    }
}

TEST_CASE("device-grid opacity groups use snapped descendant ink for containment",
          "[browser-capture][native-lowering][paint-order][opacity][device-grid]") {
    // Both boxes begin at 10.375 CSS px. At DPR 2 Chromium paints that edge
    // at 10.5. The containment audit must compare the snapped child ink with
    // the snapped opacity layer, or it incorrectly refuses the group and
    // emits the child at full opacity.
    auto spec =
        group_spec("[-1,0,1,2,3,2]", kGroupRow, kFilledRow, kFilledRow, "[10.375,10,100,60]",
                   "[10.375,20,40,20]", "[150,10,40,40]", "[0,1,1,2,3,4]");
    spec.extra_top = R"(,"paintDeviceScale":2)";
    const auto lowered = lower_snapshot(spec, "group-opacity-device-grid-inward", {},
                                        /*flatten_to_paint_order=*/true, 2.0);

    CHECK(lowered.counts.isolating_groups_nested == 1);
    CHECK(lowered.counts.isolating_groups_refused == 0);
    const auto* group = translucent_node(lowered.root);
    REQUIRE(group != nullptr);
    REQUIRE(group->children.size() == 1);
    CHECK(*group->style.opacity == Catch::Approx(0.5f));
    CHECK_FALSE(group->children.front().style.opacity.has_value());
}

TEST_CASE("device-grid opacity audit keeps transformed descendants on logical bounds",
          "[browser-capture][native-lowering][paint-order][opacity][device-grid]") {
    // A transformed descendant never receives browser_box_paint_* metadata:
    // its captured box is already post-transform. The opacity audit must use
    // that same fractional box, or it can accept a layer whose renderer clips
    // the child on a different edge.
    auto spec =
        group_spec("[-1,0,1,2,3,2]", kGroupRow, "[4,5,8,11,10]", kFilledRow, "[10.375,10,100,60]",
                   "[10.375,20,40,20]", "[150,10,40,40]", "[0,1,1,2,3,4]");
    spec.extra_top = R"(,"paintDeviceScale":2)";
    const auto lowered = lower_snapshot(spec, "group-opacity-transformed-child", {},
                                        /*flatten_to_paint_order=*/true, 2.0);

    CHECK(lowered.counts.isolating_groups_nested == 0);
    CHECK(lowered.counts.isolating_groups_refused == 1);
    const auto* group = translucent_node(lowered.root);
    REQUIRE(group != nullptr);
    CHECK(group->children.empty());
    CHECK(attribute(*group, "isolating_group_refused") == "descendant-ink-outside-group");
}

TEST_CASE("device-grid opacity under a logical ancestor keeps logical layer bounds",
          "[browser-capture][native-lowering][paint-order][opacity][device-grid][compositing]") {
    // The mask ancestor disables captured paint rectangles for its subtree.
    // The opacity group and its child retain the same fractional layout edge;
    // using the group's snapped edge here would falsely reject the group.
    auto spec =
        group_spec("[-1,0,1,2,3,4]", "[4,5,8,7,10,12]", kGroupRow, kFilledRow, "[0,0,200,100]",
                   "[10.375,10,100,60]", "[10.375,20,40,20]", "[0,1,1,2,3,4]");
    spec.computed_names.pop_back();
    spec.computed_names += R"(,"mask-image"])";
    spec.strings += R"J(,"linear-gradient(black, transparent)")J";
    spec.extra_top = R"(,"paintDeviceScale":2)";
    const auto lowered = lower_snapshot(spec, "group-opacity-under-mask", {}, true, 2.0);

    CHECK(lowered.counts.isolating_groups_nested == 2);
    CHECK(lowered.counts.isolating_groups_refused == 0);
    const auto* mask = find_node(lowered.root, [](const IRNode& node) {
        return node.style.mask_image == "linear-gradient(black, transparent)";
    });
    REQUIRE(mask != nullptr);
    REQUIRE(mask->children.size() == 1);
    const auto& group = mask->children.front();
    REQUIRE(group.style.opacity);
    CHECK(*group.style.opacity == Catch::Approx(0.5f));
    REQUIRE(group.style.left);
    CHECK(*group.style.left == Catch::Approx(10.375f));
    CHECK_FALSE(group.attributes.contains("browser_box_paint_left_px"));
    REQUIRE(group.children.size() == 1);
    const auto& child = group.children.front();
    REQUIRE(child.style.left);
    CHECK(*child.style.left == Catch::Approx(0.0f));
    CHECK_FALSE(child.attributes.contains("browser_box_paint_left_px"));
    CHECK_FALSE(child.style.opacity.has_value());
}

TEST_CASE("device-grid clipping respects the coordinate space of each layer",
          "[browser-capture][native-lowering][opacity][device-grid]") {
    const auto lower = [](SnapshotSpec spec) {
        spec.extra_top = R"(,"paintDeviceScale":2)";
        spec.computed_names.pop_back();
        spec.computed_names += R"(,"mix-blend-mode","mask-image"])";
        spec.strings += R"J(,"hidden","screen","linear-gradient(black, transparent)")J";
        return lower_snapshot(spec, "layer-coordinate-spaces", {}, true, 2.0);
    };
    SECTION("the clipper owns the overflow edge even when its child blends") {
        for (const bool masked : {false, true}) {
            CAPTURE(masked);
            const auto spec =
                group_spec("[-1,0,1,2,3,2]", masked ? "[4,6,12,7,9,7,14]" : "[4,6,12,7,9]",
                           "[4,5,8,7,9,13]", kFilledRow, "[10.625,10,100,60]", "[9,20,40,20]",
                           "[150,10,40,40]", "[0,1,1,2,3,4]");
            const auto result = lower(spec);
            const auto* group = translucent_node(result.root);
            REQUIRE(group != nullptr);
            REQUIRE(group->children.size() == 1);
            const auto& child = group->children[0];
            REQUIRE(child.style.clip_rect);
            CHECK(child.style.clip_rect->x == Catch::Approx(masked ? 1.625f : 1.5f));
            CHECK(group->attributes.contains("browser_box_paint_dpr") == !masked);
        }
    }
    SECTION("nested clippers intersect only after resolving their own edges") {
        // An outer edge at 10.375 snaps to 10.5 while the mask starts at
        // 10.625. Rounding after intersection would move both to 10.5.
        auto spec = group_spec("[-1,0,1,2,3,4]", "[4,5,12,7,9]", "[4,6,12,7,9,7,14]", kFilledRow,
                               "[10.375,10,110,70]", "[10.625,10,100,60]", "[9,20,120,20]",
                               "[0,1,1,2,3,4]");
        const auto result = lower(spec);
        const auto* mask = translucent_node(result.root);
        REQUIRE(mask);
        REQUIRE(mask->children.size() == 1);
        const auto& child = mask->children.front();
        REQUIRE(child.style.clip_rect);
        CHECK(child.style.clip_rect->x == Catch::Approx(1.625f));
        CHECK(child.style.clip_rect->width == Catch::Approx(100.f));
        CHECK(result.counts.isolating_groups_refused == 0);
    }
    SECTION("a sub-1x capture cannot move a layer beyond the native correction limit") {
        auto spec =
            group_spec("[-1,0,1,2,3,2]", kGroupRow, kFilledRow, kFilledRow, "[10.75,10,100,60]",
                       "[10,20,40,20]", "[150,10,40,20]", "[0,1,1,2,3,4]");
        spec.extra_top = R"(,"paintDeviceScale":0.5)";
        const auto result = lower_snapshot(spec, "sub-unit-grid", {}, true, 0.5);
        CHECK(result.counts.isolating_groups_refused == 1);
        const auto* group = translucent_node(result.root);
        REQUIRE(group);
        CHECK_FALSE(group->attributes.contains("browser_box_paint_dpr"));
    }
    SECTION("transformed and collapsed paint boxes cannot hide logical overhang") {
        for (const bool transformed : {false, true}) {
            CAPTURE(transformed);
            const auto spec = group_spec(
                "[-1,0,1,2,3,2]", kGroupRow, transformed ? "[4,5,8,11,9]" : kFilledRow, kFilledRow,
                "[10.5,10,100,60]", transformed ? "[10.25,20,40,20]" : "[9,20,40,0.125]",
                "[150,10,40,40]", "[0,1,1,2,3,4]");
            CHECK(lower(spec).counts.isolating_groups_refused == 1);
        }
    }
}
