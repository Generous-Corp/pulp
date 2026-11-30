#include "../core/view/src/design_import_internal.hpp"
#include "../core/view/src/design_import_native_common.hpp"
#include "../core/view/src/design_ir_helpers.hpp"
#include "../core/view/src/design_import_document_checks.hpp"
#include "support/unique_temp_dir.hpp"

#include <pulp/canvas/image_probe.hpp>
#include <pulp/view/design_tokens.hpp>
#include <pulp/view/svg_path_widget.hpp>
#include <pulp/view/widgets.hpp>
#include <pulp/view/widgets/svg_line.hpp>
#include <pulp/view/widgets/svg_rect.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <utility>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

using namespace pulp::view;

namespace {

namespace fs = std::filesystem;

struct TempTree {
    fs::path path = pulp::test::make_unique_temp_dir("pulp-asset-resolution");
    TempTree() = default;
    ~TempTree() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

fs::path write_bytes(const fs::path& path, std::string_view bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    REQUIRE(out.is_open());
    out << bytes;
    REQUIRE(out.good());
    return path;
}

int duplicate_fd(int fd) {
#ifdef _WIN32
    return ::_dup(fd);
#else
    return ::dup(fd);
#endif
}

void restore_fd(int saved, int fd) {
#ifdef _WIN32
    ::_dup2(saved, fd);
    ::_close(saved);
#else
    ::dup2(saved, fd);
    ::close(saved);
#endif
}

int stderr_fd() {
#ifdef _WIN32
    return ::_fileno(stderr);
#else
    return ::fileno(stderr);
#endif
}

// Captures stderr for the scope. runtime::log_* always writes to stderr, so
// this is what turns "and it logs" into an assertion rather than a claim.
class StderrCapture {
public:
    explicit StderrCapture(fs::path sink) : sink_(std::move(sink)) {
        std::fflush(stderr);
        saved_ = duplicate_fd(stderr_fd());
        REQUIRE(std::freopen(sink_.string().c_str(), "w", stderr) != nullptr);
    }

    ~StderrCapture() {
        std::fflush(stderr);
        if (saved_ >= 0) restore_fd(saved_, stderr_fd());
    }

    std::string text() const {
        std::fflush(stderr);
        std::ifstream in(sink_, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

private:
    fs::path sink_;
    int saved_ = -1;
};

bool has_diag(const ResolvedNativeNode& node, std::string_view code) {
    for (const auto& diagnostic : node.diagnostics) {
        if (diagnostic.code == code) return true;
    }
    for (const auto& child : node.children) {
        if (has_diag(child, code)) return true;
    }
    return false;
}

const ResolvedNativeNode& child(const ResolvedNativeNode& node, std::size_t index) {
    REQUIRE(index < node.children.size());
    return node.children[index];
}

std::string resolved_snapshot(const ResolvedNativeNode& node, int depth = 0) {
    std::ostringstream out;
    const std::string indent(static_cast<std::size_t>(depth * 2), ' ');
    out << indent << native_widget_kind_name(node.kind) << "#" << node.id;
    if (node.text) out << " text=" << *node.text;
    out << "\n";
    for (const auto& diagnostic : node.diagnostics) {
        out << indent << "  diag:" << diagnostic.code << ":" << diagnostic.path;
        if (diagnostic.property) out << ":" << *diagnostic.property;
        out << "\n";
    }
    for (const auto& resolved_child : node.children)
        out << resolved_snapshot(resolved_child, depth + 1);
    return out.str();
}

// Channel-wise color check. CSS 8-bit channels round-trip through floats, so
// exact equality is unavailable; naming every expected channel (rather than
// asserting "not the default") is what makes a dropped alpha or a
// wrong-parser result fail instead of passing on a plausible-looking color.
void check_color(const pulp::canvas::Color& actual,
                 float r, float g, float b, float a) {
    CHECK(actual.r == Catch::Approx(r).margin(0.01f));
    CHECK(actual.g == Catch::Approx(g).margin(0.01f));
    CHECK(actual.b == Catch::Approx(b).margin(0.01f));
    CHECK(actual.a == Catch::Approx(a).margin(0.01f));
}

} // namespace

TEST_CASE("native resolver applies mapping precedence and HTML subtype rules",
          "[view][import][native-resolver]") {
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.name = "Panel";
    ir.root.stable_anchor_id = "root-anchor";

    IRNode audio;
    audio.type = "video";
    audio.name = "Gain";
    audio.audio_widget = AudioWidgetType::knob;
    audio.audio_label = "Gain";
    ir.root.children.push_back(audio);

    IRNode range;
    range.type = "input";
    range.name = "MixRange";
    range.attributes["type"] = "range";
    ir.root.children.push_back(range);

    IRNode checkbox;
    checkbox.type = "input";
    checkbox.name = "Bypass";
    checkbox.attributes["type"] = "checkbox";
    checkbox.attributes["label"] = "Bypass";
    ir.root.children.push_back(checkbox);

    IRNode button;
    button.type = "button";
    button.text_content = "Save";
    button.attributes["id"] = "save-button";
    ir.root.children.push_back(button);

    auto resolved = resolve_design_ir_native(ir, {});
    REQUIRE(resolved.kind == NativeWidgetKind::view);
    REQUIRE(resolved.id == "root-anchor");
    REQUIRE(resolved.children.size() == 4);

    REQUIRE(child(resolved, 0).kind == NativeWidgetKind::knob);
    REQUIRE(child(resolved, 0).text == "Gain");
    REQUIRE_FALSE(has_diag(child(resolved, 0), "native-unsupported-node"));

    REQUIRE(child(resolved, 1).kind == NativeWidgetKind::fader);
    REQUIRE(child(resolved, 2).kind == NativeWidgetKind::checkbox);
    REQUIRE(child(resolved, 2).text == "Bypass");
    REQUIRE(child(resolved, 3).kind == NativeWidgetKind::text_button);
    REQUIRE(child(resolved, 3).id == "save-button");
    REQUIRE(child(resolved, 3).text == "Save");
}

TEST_CASE("native resolver consumes frozen DesignIR JSON plus manifest diagnostics",
          "[view][import][native-resolver]") {
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.name = "Root";

    ImportDiagnostic top_level;
    top_level.severity = ImportDiagnosticSeverity::warning;
    top_level.kind = ImportDiagnosticKind::snapshot_semantics_warning;
    top_level.code = "snapshot-dynamic-api";
    top_level.path = "<source>";
    top_level.message = "Date.now";
    ir.diagnostics.push_back(top_level);

    IRNode image;
    image.type = "image";
    image.name = "Logo";
    image.stable_anchor_id = "logo-anchor";
    image.attributes["srcAssetId"] = "asset-logo";
    image.style.background_gradient = "linear-gradient(#000,#fff)";
    ir.root.children.push_back(image);

    IRNode missing;
    missing.type = "image";
    missing.name = "Missing";
    missing.attributes["srcAssetId"] = "asset-missing";
    ir.root.children.push_back(missing);

    IRAssetRef asset;
    asset.asset_id = "asset-logo";
    asset.original_uri = "logo.png";
    ImportDiagnostic asset_diagnostic;
    asset_diagnostic.severity = ImportDiagnosticSeverity::error;
    asset_diagnostic.kind = ImportDiagnosticKind::unresolved_asset;
    asset_diagnostic.code = "asset-unresolved";
    asset_diagnostic.message = "could not resolve logo.png";
    asset.diagnostics.push_back(asset_diagnostic);

    IRAssetManifest manifest;
    manifest.assets.push_back(asset);
    ir.asset_manifest = manifest;

    const auto json = serialize_design_ir(ir);
    const auto memory_resolved = resolve_design_ir_native(ir, {});
    auto resolved = resolve_design_ir_native_json(json, {});
    REQUIRE(resolved_snapshot(memory_resolved) == resolved_snapshot(resolved));
    REQUIRE(resolved.kind == NativeWidgetKind::view);
    REQUIRE(resolved.children.size() == 2);
    REQUIRE(child(resolved, 0).kind == NativeWidgetKind::image_view);
    REQUIRE(child(resolved, 0).id == "logo-anchor");
    REQUIRE_FALSE(has_diag(child(resolved, 0), "native-missing-asset"));
    REQUIRE(has_diag(resolved, "snapshot-dynamic-api"));
    REQUIRE(has_diag(resolved, "asset-unresolved"));
    REQUIRE(has_diag(resolved, "native-missing-asset"));
    REQUIRE(has_diag(resolved, "native-unsupported-property"));
}

TEST_CASE("native resolver falls back gracefully and is bit-stable",
          "[view][import][native-resolver]") {
    DesignIR ir;
    ir.root.type = "frame";

    IRNode unknown;
    unknown.type = "video";
    unknown.style.filter = "blur(2px)";
    unknown.children.push_back(IRNode{});
    unknown.children.back().type = "text";
    unknown.children.back().text_content = "Caption";
    ir.root.children.push_back(unknown);

    IRNode canvas;
    canvas.type = "canvas";
    ir.root.children.push_back(canvas);

    IRNode svg_path;
    svg_path.type = "svg_path";
    ir.root.children.push_back(svg_path);

    IRNode svg_rect;
    svg_rect.type = "rect";
    ir.root.children.push_back(svg_rect);

    IRNode svg_line;
    svg_line.type = "line";
    ir.root.children.push_back(svg_line);

    const auto first = resolve_design_ir_native(ir, {});
    const auto second = resolve_design_ir_native(ir, {});

    REQUIRE(first.kind == NativeWidgetKind::view);
    REQUIRE(child(first, 0).kind == NativeWidgetKind::view);
    REQUIRE(child(first, 0).id == "$/children[0]");
    REQUIRE(child(child(first, 0), 0).kind == NativeWidgetKind::label);
    REQUIRE(child(child(first, 0), 0).text == "Caption");
    REQUIRE(child(first, 1).kind == NativeWidgetKind::canvas);
    REQUIRE(child(first, 2).kind == NativeWidgetKind::svg_path);
    REQUIRE(child(first, 3).kind == NativeWidgetKind::svg_rect);
    REQUIRE(child(first, 4).kind == NativeWidgetKind::svg_line);
    REQUIRE(has_diag(first, "native-unsupported-node"));
    REQUIRE(has_diag(first, "native-unsupported-property"));
    REQUIRE(resolved_snapshot(first) == resolved_snapshot(second));
}

TEST_CASE("native resolver keeps asset diagnostics deterministic across JSON order",
          "[view][import][native-resolver]") {
    DesignIR ir;
    ir.root.type = "frame";

    IRNode image;
    image.type = "image";
    image.attributes["srcAssetId"] = "missing-src";
    image.attributes["backgroundImageAssetId"] = "missing-background";
    ir.root.children.push_back(image);

    const auto memory_resolved = resolve_design_ir_native(ir, {});
    const auto json_resolved = resolve_design_ir_native_json(serialize_design_ir(ir), {});
    const auto memory_snapshot = resolved_snapshot(memory_resolved);

    REQUIRE(memory_snapshot == resolved_snapshot(json_resolved));

    const auto background_pos =
        memory_snapshot.find("diag:native-missing-asset:$/children[0]:backgroundImageAssetId");
    const auto src_pos =
        memory_snapshot.find("diag:native-missing-asset:$/children[0]:srcAssetId");
    REQUIRE(background_pos != std::string::npos);
    REQUIRE(src_pos != std::string::npos);
    REQUIRE(background_pos < src_pos);
}

TEST_CASE("CSS clip-path polygon becomes SVG path data",
          "[view][import][native-resolver][clip-path]") {
    // View::set_clip_path takes SVG path data; CSS gives a shape function.
    // Nobody had written the translation, so the raw "polygon(...)" text
    // reached the path parser, failed, and the clip silently did nothing: an
    // element meant to be clipped to an ADSR curve painted as a full rectangle
    // over its own labels. Silent because a clip that does not clip still
    // renders something.
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.name = "Root";

    IRNode clipped;
    clipped.type = "frame";
    clipped.name = "Envelope";
    clipped.style.width = 200.0f;
    clipped.style.height = 100.0f;
    clipped.style.clip_path = "polygon(0% 100%, 50% 0%, 100% 100%)";
    ir.root.children.push_back(clipped);

    auto root = build_native_view_tree(ir, ir.asset_manifest);
    REQUIRE(root != nullptr);
    REQUIRE(root->child_count() == 1);
    const auto& d = root->child_at(0)->clip_path();

    INFO("clip path emitted: " << d);
    // Percentages resolve against the element's own box, so this is geometry
    // rather than a string swap: 50% of 200 is 100, 100% of 100 is 100.
    REQUIRE_FALSE(d.empty());
    CHECK(d.find("polygon") == std::string::npos);
    CHECK(d.rfind("M ", 0) == 0);
    CHECK(d.find("100 0") != std::string::npos);   // apex: 50% x, 0% y
    CHECK(d.find("200 100") != std::string::npos); // bottom-right corner
    CHECK(d.back() == 'Z');
}

TEST_CASE("an unparseable clip-path shape is dropped rather than passed through",
          "[view][import][native-resolver][clip-path]") {
    // Handing a shape function the path parser cannot read is what produced
    // the original bug. If a polygon cannot be converted, emitting nothing is
    // honest; emitting the CSS text only looks like it did something.
    DesignIR ir;
    ir.root.type = "frame";

    IRNode bad;
    bad.type = "frame";
    bad.style.width = 200.0f;
    bad.style.height = 100.0f;
    bad.style.clip_path = "polygon(nonsense)";
    ir.root.children.push_back(bad);

    auto root = build_native_view_tree(ir, ir.asset_manifest);
    REQUIRE(root != nullptr);
    REQUIRE(root->child_count() == 1);
    CHECK(root->child_at(0)->clip_path().empty());
}

TEST_CASE("clear_baked_knob_antenna removes the antenna without notching the disc",
          "[view][import][knob][antenna]") {
    // Synthetic 40x50 RGBA8: a thin vertical "antenna" (x 18..21) standing above
    // a solid "disc body" block (x 8..31, y 20..44). This mirrors ELYSIUM's disc:
    // a baked indicator stem above the disc. The clear must erase the antenna and
    // leave the disc body byte-for-byte intact (an earlier version cut a notch).
    const int W = 40, H = 50;
    std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 0);
    auto set = [&](int x, int y, uint8_t a) {
        px[(static_cast<size_t>(y) * W + x) * 4 + 0] = 180;
        px[(static_cast<size_t>(y) * W + x) * 4 + 1] = 180;
        px[(static_cast<size_t>(y) * W + x) * 4 + 2] = 180;
        px[(static_cast<size_t>(y) * W + x) * 4 + 3] = a;
    };
    auto alpha = [&](int x, int y) {
        return px[(static_cast<size_t>(y) * W + x) * 4 + 3];
    };
    for (int y = 5; y < 20; ++y)            // antenna: thin column above the disc
        for (int x = 18; x <= 21; ++x) set(x, y, 255);
    for (int y = 20; y < 45; ++y)           // disc body: wide solid block
        for (int x = 8; x <= 31; ++x) set(x, y, 255);

    // Opaque bbox covers antenna + disc: x 8..31 (w=24), y 5..44 (h=40).
    clear_baked_knob_antenna(px, W, H, /*core_x=*/8, /*core_y=*/5,
                             /*core_w=*/24, /*core_h=*/40);

    // Antenna is gone (every antenna pixel cleared)...
    for (int y = 5; y < 20; ++y)
        for (int x = 18; x <= 21; ++x)
            REQUIRE(alpha(x, y) == 0);
    // ...and the disc body is untouched — no notch at its top edge or anywhere.
    for (int y = 20; y < 45; ++y)
        for (int x = 8; x <= 31; ++x)
            REQUIRE(alpha(x, y) == 255);
}

TEST_CASE("clear_baked_knob_antenna is a no-op when there is no antenna",
          "[view][import][knob][antenna]") {
    // A disc with no baked antenna (just the body) must be left fully intact —
    // the scan hits the wide disc row immediately and stops.
    const int W = 40, H = 40;
    std::vector<uint8_t> px(static_cast<size_t>(W) * H * 4, 0);
    auto a = [&](int x, int y) { return px[(static_cast<size_t>(y) * W + x) * 4 + 3]; };
    for (int y = 8; y < 32; ++y)
        for (int x = 8; x <= 31; ++x) px[(static_cast<size_t>(y) * W + x) * 4 + 3] = 255;

    clear_baked_knob_antenna(px, W, H, 8, 8, 24, 24);

    for (int y = 8; y < 32; ++y)
        for (int x = 8; x <= 31; ++x)
            REQUIRE(a(x, y) == 255);
}

TEST_CASE("native resolver recognizes the Ink & Signal design-system vocabulary",
          "[view][import][native-resolver][design-system]") {
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.stable_anchor_id = "root";

    auto add = [&](const char* type) {
        IRNode n;
        n.type = type;
        ir.root.children.push_back(n);
    };
    // Design-system / common-web aliases that must map to native widgets.
    add("toggle");        // 0 → toggle_button
    add("switch");        // 1 → toggle_button
    add("combobox");      // 2 → combo_box (previously unmapped — real gap)
    add("dropdown");      // 3 → combo_box
    add("select");        // 4 → combo_box
    add("pan");           // 5 → fader (1-D control)
    add("badge");         // 6 → label (text pill)
    add("panel");         // 7 → view (container)
    add("channel_strip"); // 8 → view (container)
    add("sidebar");       // 9 → view (container)

    auto resolved = resolve_design_ir_native(ir, {});
    REQUIRE(resolved.children.size() == 10);
    REQUIRE(child(resolved, 0).kind == NativeWidgetKind::toggle_button);
    REQUIRE(child(resolved, 1).kind == NativeWidgetKind::toggle_button);
    REQUIRE(child(resolved, 2).kind == NativeWidgetKind::combo_box);
    REQUIRE(child(resolved, 3).kind == NativeWidgetKind::combo_box);
    REQUIRE(child(resolved, 4).kind == NativeWidgetKind::combo_box);
    REQUIRE(child(resolved, 5).kind == NativeWidgetKind::fader);
    REQUIRE(child(resolved, 6).kind == NativeWidgetKind::label);
    REQUIRE(child(resolved, 7).kind == NativeWidgetKind::view);
    REQUIRE(child(resolved, 8).kind == NativeWidgetKind::view);
    REQUIRE(child(resolved, 9).kind == NativeWidgetKind::view);

    // None of these should be flagged as an unsupported node anymore.
    REQUIRE_FALSE(has_diag(resolved, "native-unsupported-node"));
}

TEST_CASE("native hit-ownership contract is exhaustive across widget kinds",
          "[design-import][hit-policy]") {
    // The runtime materializer and the baked-C++ codegen share one definition of
    // these predicates, so this table is the single canonical contract. Every
    // NativeWidgetKind is listed explicitly; a new kind or a flipped answer must
    // be reconciled here, which is what keeps the two lowerers from drifting
    // (combo_box, in particular, is interactive and owns its children's hits).
    struct HitPolicyRow {
        NativeWidgetKind kind;
        bool interactive;
        bool owns_child_hits;
    };
    const HitPolicyRow rows[] = {
        {NativeWidgetKind::view,          false, false},
        {NativeWidgetKind::label,         false, false},
        {NativeWidgetKind::text_button,   true,  true},
        {NativeWidgetKind::text_editor,   true,  true},
        {NativeWidgetKind::checkbox,      true,  true},
        {NativeWidgetKind::toggle_button, true,  true},
        {NativeWidgetKind::combo_box,     true,  true},
        {NativeWidgetKind::knob,          true,  true},
        {NativeWidgetKind::fader,         true,  true},
        {NativeWidgetKind::meter,         false, true},
        {NativeWidgetKind::xy_pad,        true,  true},
        {NativeWidgetKind::waveform,      false, true},
        {NativeWidgetKind::spectrum,      false, true},
        {NativeWidgetKind::image_view,    false, false},
        {NativeWidgetKind::canvas,        false, false},
        {NativeWidgetKind::svg_path,      false, false},
        {NativeWidgetKind::svg_rect,      false, false},
        {NativeWidgetKind::svg_line,      false, false},
    };

    for (const auto& row : rows) {
        INFO("kind=" << native_widget_kind_name(row.kind));
        CHECK(is_interactive_native_kind(row.kind) == row.interactive);
        CHECK(native_kind_owns_imported_child_hits(row.kind) == row.owns_child_hits);
    }
}

TEST_CASE("every per-side border color accepts non-hex CSS",
          "[view][import][native-common][css-color]") {
    // The four per-side border colors are the paint sites furthest from the one
    // branch that historically owned the rgb()/rgba() fallback, so they are where
    // a call-site-local fix silently stops. Each side carries a DIFFERENT color
    // syntax: a per-side assertion fails loudly if a side reverts to hex-only,
    // where a single shared color would let a copy-paste slip through.
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.stable_anchor_id = "grid";
    ir.root.style.width = 100.0f;
    ir.root.style.height = 40.0f;
    ir.root.style.border_top_width = 1.0f;
    ir.root.style.border_right_width = 1.0f;
    ir.root.style.border_bottom_width = 1.0f;
    ir.root.style.border_left_width = 1.0f;
    // The real Figma shape: a hairline stroke demoted to a 1px frame whose fill
    // carries the alpha. Dropping the alpha renders the grid at full opacity;
    // dropping the color renders it not at all. Assert the alpha, not just a>0.
    ir.root.style.border_top_color = "rgba(171, 171, 171, 0.1)";
    ir.root.style.border_right_color = "rgb(137, 180, 250)";
    ir.root.style.border_bottom_color = "#89b4fa";
    ir.root.style.border_left_color = "transparent";

    auto root = build_native_view_tree(ir, {}, {});
    REQUIRE(root != nullptr);

    check_color(root->border_top_color(), 171.0f / 255.0f, 171.0f / 255.0f,
                171.0f / 255.0f, 0.1f);
    check_color(root->border_right_color(), 137.0f / 255.0f, 180.0f / 255.0f,
                250.0f / 255.0f, 1.0f);
    // The hex fast path shares the helper's first branch — asserted here so a
    // regression that breaks hex while chasing rgb() is caught in the same test.
    check_color(root->border_bottom_color(), 137.0f / 255.0f, 180.0f / 255.0f,
                250.0f / 255.0f, 1.0f);
    check_color(root->border_left_color(), 0.0f, 0.0f, 0.0f, 0.0f);
}

TEST_CASE("border_style dashed reaches View::BorderStyle in the native materializer",
          "[view][import][native-common][strokes]") {
    // A Figma dashPattern lowers at the producers to border_style "dashed";
    // without the native application the JS-bridge lane dashed the border
    // while the live-native materializer painted it solid.
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.stable_anchor_id = "panel";
    ir.root.style.width = 100.0f;
    ir.root.style.height = 40.0f;
    ir.root.style.border_color = "#89b4fa";
    ir.root.style.border_width = 2.0f;
    ir.root.style.border_style = "dashed";

    auto root = build_native_view_tree(ir, {}, {});
    REQUIRE(root != nullptr);
    CHECK(root->border_style() == View::BorderStyle::dashed);

    // Solid keeps the default.
    DesignIR solid = ir;
    solid.root.style.border_style = "solid";
    auto solid_root = build_native_view_tree(solid, {}, {});
    REQUIRE(solid_root != nullptr);
    CHECK(solid_root->border_style() == View::BorderStyle::solid);

    // The shaded and double styles reach View too, which paints them in
    // per-side bands; dropped here, a user-agent button's `2px outset` drew as
    // a flat black frame.
    const std::pair<const char*, View::BorderStyle> banded[] = {
        {"double", View::BorderStyle::double_}, {"groove", View::BorderStyle::groove},
        {"ridge", View::BorderStyle::ridge},    {"inset", View::BorderStyle::inset},
        {"outset", View::BorderStyle::outset},
    };
    for (const auto& [keyword, expected] : banded) {
        INFO("border-style " << keyword);
        DesignIR styled = ir;
        styled.root.style.border_style = keyword;
        auto styled_root = build_native_view_tree(styled, {}, {});
        REQUIRE(styled_root != nullptr);
        CHECK(styled_root->border_style() == expected);
    }
}

TEST_CASE("an unparseable CSS color leaves the paint site untouched",
          "[view][import][native-common][css-color]") {
    // A color the helper recognizes neither as hex nor as a functional syntax
    // must yield nullopt so the paint site keeps its default. This matters
    // because the shared CSS parser returns opaque WHITE for anything it fails
    // to understand: routing an unknown token into it would repaint the border
    // white rather than leave it alone — a wrong color is worse than no color,
    // since it can't be told apart from a deliberate one downstream.
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.stable_anchor_id = "panel";
    ir.root.style.width = 100.0f;
    ir.root.style.height = 40.0f;
    ir.root.style.border_width = 1.0f;
    ir.root.style.border_color = "chartreuse";

    auto root = build_native_view_tree(ir, {}, {});
    REQUIRE(root != nullptr);

    // View's untouched default — NOT the parser's white fallback.
    check_color(root->border_color(), 0.0f, 0.0f, 0.0f, 1.0f);
}

TEST_CASE("hsl() paints the color it names",
          "[view][import][native-common][css-color]") {
    // This case was first written to characterize a gap: the helper admitted an
    // `hsl(` prefix and handed it to a parser that implemented only #hex, rgb(),
    // rgba() and `transparent`, so hsl() fell off the end and took that parser's
    // opaque-WHITE default. That is worse than refusing it — an unparseable
    // token leaves a paint site untouched, but a wrong color is
    // indistinguishable downstream from a deliberate one, so an hsl() design
    // painted white and looked like someone had chosen white.
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.stable_anchor_id = "panel";
    ir.root.style.width = 100.0f;
    ir.root.style.height = 40.0f;
    ir.root.style.border_width = 1.0f;
    ir.root.style.border_color = "hsl(210, 90%, 60%)";

    auto root = build_native_view_tree(ir, {}, {});
    REQUIRE(root != nullptr);
    // rgb(61, 153, 245), checked against a reference implementation rather than
    // taken on trust — the value this replaced said 138 and was simply wrong.
    check_color(root->border_color(), 61.0f / 255.0f, 153.0f / 255.0f, 245.0f / 255.0f, 1.0f);
}

TEST_CASE("hsl() handles the forms designs actually ship",
          "[view][import][native-common][css-color]") {
    auto border_of = [](const char* css) {
        DesignIR ir;
        ir.root.type = "frame";
        ir.root.stable_anchor_id = "panel";
        ir.root.style.width = 100.0f;
        ir.root.style.height = 40.0f;
        ir.root.style.border_width = 1.0f;
        ir.root.style.border_color = css;
        return build_native_view_tree(ir, {}, {})->border_color();
    };

    // Saturation 0 is grey at every hue — the cheapest check that the maths is
    // not accidentally hue-driven.
    check_color(border_of("hsl(0, 0%, 50%)"), 0.5f, 0.5f, 0.5f, 1.0f);
    // Alpha must survive: a dropped alpha is the silent flattening this branch
    // has hit over and over.
    check_color(border_of("hsla(120, 100%, 50%, 0.5)"), 0.0f, 1.0f, 0.0f, 0.5f);
    // Hue wraps rather than clamps: hsl(370) is hsl(10), and clamping to 360
    // would turn a red into a wrong red rather than an obviously broken one.
    check_color(border_of("hsl(370, 100%, 50%)"), border_of("hsl(10, 100%, 50%)").r,
                border_of("hsl(10, 100%, 50%)").g, border_of("hsl(10, 100%, 50%)").b, 1.0f);
    // The modern space-separated spelling is the one Figma and most token
    // pipelines emit today.
    check_color(border_of("hsl(120 100% 50%)"), 0.0f, 1.0f, 0.0f, 1.0f);
}

TEST_CASE("SVG fill and stroke accept non-hex CSS across every shape widget",
          "[view][import][native-common][css-color]") {
    // The three SVG paint helpers are separate overloads, each with its own
    // fill/stroke pair, so each is its own chance to miss the shared helper.
    // A Figma vector export writes rgba() strokes directly, so a hex-only site
    // here renders the shape in the widget's default black.
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.stable_anchor_id = "vector-root";

    IRNode path;
    path.type = "path";
    path.stable_anchor_id = "curve";
    path.attributes["d"] = "M0 0L10 10";
    path.attributes["fill"] = "rgba(126, 106, 255, 0.25)";
    path.attributes["stroke"] = "rgb(137, 180, 250)";
    ir.root.children.push_back(path);

    IRNode rect;
    rect.type = "rect";
    rect.stable_anchor_id = "pad";
    rect.attributes["width"] = "10";
    rect.attributes["height"] = "10";
    rect.attributes["fill"] = "rgb(255, 0, 128)";
    rect.attributes["stroke"] = "#89b4fa";
    ir.root.children.push_back(rect);

    IRNode line;
    line.type = "line";
    line.stable_anchor_id = "hairline";
    line.attributes["x2"] = "10";
    line.attributes["stroke"] = "rgba(171, 171, 171, 0.1)";
    ir.root.children.push_back(line);

    auto root = build_native_view_tree(ir, {}, {});
    REQUIRE(root != nullptr);
    REQUIRE(root->child_count() == 3);

    auto* svg_path = dynamic_cast<SvgPathWidget*>(root->child_at(0));
    REQUIRE(svg_path != nullptr);
    check_color(svg_path->fill_color(), 126.0f / 255.0f, 106.0f / 255.0f,
                255.0f / 255.0f, 0.25f);
    check_color(svg_path->stroke_color(), 137.0f / 255.0f, 180.0f / 255.0f,
                250.0f / 255.0f, 1.0f);

    auto* svg_rect = dynamic_cast<SvgRectWidget*>(root->child_at(1));
    REQUIRE(svg_rect != nullptr);
    check_color(svg_rect->fill_color(), 1.0f, 0.0f, 128.0f / 255.0f, 1.0f);
    // Hex kept under assertion alongside its rgb() sibling on the same widget.
    check_color(svg_rect->stroke_color(), 137.0f / 255.0f, 180.0f / 255.0f,
                250.0f / 255.0f, 1.0f);

    auto* svg_line = dynamic_cast<SvgLineWidget*>(root->child_at(2));
    REQUIRE(svg_line != nullptr);
    check_color(svg_line->stroke_color(), 171.0f / 255.0f, 171.0f / 255.0f,
                171.0f / 255.0f, 0.1f);
}

TEST_CASE("native SVG path and baked C++ take the imported stroke cap, join and miter limit",
          "[view][import][native-common][svg-stroke]") {
    const auto vector = [](std::string cap, std::string join, std::string limit) {
        IRNode path;
        path.type = "vector";
        path.attributes["path_data"] = "M4 12L12 4L20 12";
        path.attributes["svg_viewbox"] = "0 0 24 24";
        path.attributes["svg_fill"] = "none";
        path.attributes["svg_stroke"] = "#89b4fa";
        path.attributes["svg_stroke_width"] = "2";
        if (!cap.empty())
            path.attributes["svg_stroke_linecap"] = std::move(cap);
        if (!join.empty())
            path.attributes["svg_stroke_linejoin"] = std::move(join);
        if (!limit.empty())
            path.attributes["svg_stroke_miterlimit"] = std::move(limit);
        return path;
    };
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.children.push_back(vector("round", "round", ""));
    ir.root.children.push_back(vector("square", "miter-clip", "8"));
    // Values the browser would also reject leave the widget on its own state.
    ir.root.children.push_back(vector("pointed", "spiky", "0.5"));
    ir.root.children.push_back(vector("", "", ""));

    auto root = build_native_view_tree(ir, {}, {});
    REQUIRE(root->child_count() == 4);
    auto* round = dynamic_cast<SvgPathWidget*>(root->child_at(0));
    auto* square = dynamic_cast<SvgPathWidget*>(root->child_at(1));
    auto* invalid = dynamic_cast<SvgPathWidget*>(root->child_at(2));
    auto* plain = dynamic_cast<SvgPathWidget*>(root->child_at(3));
    REQUIRE((round && square && invalid && plain));
    CHECK(round->stroke_cap() == pulp::canvas::LineCap::round);
    CHECK(round->stroke_join() == pulp::canvas::LineJoin::round);
    CHECK_FALSE(round->stroke_miter_limit().has_value());
    CHECK(square->stroke_cap() == pulp::canvas::LineCap::square);
    CHECK(square->stroke_join() == pulp::canvas::LineJoin::miter);
    CHECK(square->stroke_miter_limit() == 8.0f);
    for (auto* widget : {invalid, plain}) {
        CHECK_FALSE(widget->stroke_cap().has_value());
        CHECK_FALSE(widget->stroke_join().has_value());
        CHECK_FALSE(widget->stroke_miter_limit().has_value());
    }

    const auto cpp = generate_pulp_cpp(ir, ir.asset_manifest, {}).source;
    CHECK(cpp.find("->set_stroke_cap(pulp::canvas::LineCap::round);") != std::string::npos);
    CHECK(cpp.find("->set_stroke_join(pulp::canvas::LineJoin::round);") != std::string::npos);
    CHECK(cpp.find("->set_stroke_cap(pulp::canvas::LineCap::square);") != std::string::npos);
    CHECK(cpp.find("->set_stroke_join(pulp::canvas::LineJoin::miter);") != std::string::npos);
    CHECK(cpp.find("->set_stroke_miter_limit(8") != std::string::npos);
    CHECK(cpp.find("pointed") == std::string::npos);
}

TEST_CASE("native SVG path consumes canonical imported stroke channels",
          "[view][import][native-common][svg-stroke]") {
    DesignIR ir;
    ir.root.type = "frame";

    IRNode path;
    path.type = "vector";
    path.attributes["path_data"] = "M0 0L10 10";
    path.attributes["svg_viewbox"] = "0 0 10 10";
    path.attributes["svg_fill"] = "#11111b";
    path.attributes["svg_fill_gradient"] =
        "linear-gradient(to bottom, #11111b, #313244)";
    path.attributes["svg_stroke"] = "#89b4fa";
    path.attributes["svg_stroke_gradient"] =
        "linear-gradient(to right, #89b4fa, #cba6f7)";
    path.attributes["svg_stroke_width"] = "2.5";
    ir.root.children.push_back(path);

    IRNode ellipse;
    ellipse.type = "ellipse";
    ellipse.style.width = 20.0f;
    ellipse.style.height = 12.0f;
    ellipse.attributes["svg_stroke"] = "#89b4fa";
    ellipse.attributes["svg_stroke_gradient"] =
        "linear-gradient(to right, #89b4fa, #cba6f7)";
    ellipse.attributes["svg_stroke_width"] = "1.5";
    ir.root.children.push_back(ellipse);

    auto root = build_native_view_tree(ir, {}, {});
    REQUIRE(root != nullptr);
    REQUIRE(root->child_count() == 2);
    auto* svg_path = dynamic_cast<SvgPathWidget*>(root->child_at(0));
    REQUIRE(svg_path != nullptr);
    REQUIRE(svg_path->path_data() == "M0 0L10 10");
    REQUIRE(svg_path->viewbox_width() == Catch::Approx(10.0f));
    REQUIRE(svg_path->fill_gradient() ==
            "linear-gradient(to bottom, #11111b, #313244)");
    check_color(svg_path->stroke_color(), 137.0f / 255.0f, 180.0f / 255.0f,
                250.0f / 255.0f, 1.0f);
    REQUIRE(svg_path->stroke_gradient() ==
            "linear-gradient(to right, #89b4fa, #cba6f7)");
    REQUIRE(svg_path->stroke_width() == Catch::Approx(2.5f));

    auto* svg_ellipse = dynamic_cast<SvgPathWidget*>(root->child_at(1));
    REQUIRE(svg_ellipse != nullptr);
    REQUIRE_FALSE(svg_ellipse->path_data().empty());
    REQUIRE(svg_ellipse->viewbox_width() == Catch::Approx(20.0f));
    REQUIRE(svg_ellipse->viewbox_height() == Catch::Approx(12.0f));
    REQUIRE(svg_ellipse->stroke_gradient() ==
            "linear-gradient(to right, #89b4fa, #cba6f7)");
    REQUIRE(svg_ellipse->stroke_width() == Catch::Approx(1.5f));
}
// ── Shared design-IR helpers ─────────────────────────────────────────────
// design_ir_helpers.hpp holds the one definition of the accessors and parsers
// every design lane (native materializer, C++ emitter, Swift emitter) reads the
// IR through. These pin the contract each lane now depends on, so a change here
// is a deliberate cross-lane decision rather than a silent per-copy drift.

TEST_CASE("shared attr accessors read design-IR attributes", "[design-ir-helpers]") {
    IRNode node;
    node.attributes["src"] = "logo.png";
    node.attributes["empty"] = "";

    CHECK(attr(node, "src") == std::optional<std::string>("logo.png"));
    CHECK(attr(node, "empty") == std::optional<std::string>(""));
    CHECK_FALSE(attr(node, "absent").has_value());
}

TEST_CASE("shared attr_bool accepts both polarities and falls back", "[design-ir-helpers]") {
    IRNode node;
    for (const char* truthy : {"true", "1", "yes", "on", "TRUE", "On", "YES"}) {
        node.attributes["flag"] = truthy;
        INFO("value=" << truthy);
        CHECK(attr_bool(node, "flag"));
        CHECK(attr_bool(node, "flag", true));
    }
    for (const char* falsy : {"false", "0", "no", "off", "FALSE", "Off"}) {
        node.attributes["flag"] = falsy;
        INFO("value=" << falsy);
        CHECK_FALSE(attr_bool(node, "flag"));
        CHECK_FALSE(attr_bool(node, "flag", true));
    }
    // An unrecognized spelling and an absent attribute both yield the fallback.
    node.attributes["flag"] = "maybe";
    CHECK_FALSE(attr_bool(node, "flag"));
    CHECK(attr_bool(node, "flag", true));
    CHECK_FALSE(attr_bool(node, "absent"));
    CHECK(attr_bool(node, "absent", true));
}

TEST_CASE("shared first_asset_id honors key priority then sorts", "[design-ir-helpers]") {
    IRNode node;
    node.attributes["zAssetId"] = "z";
    node.attributes["hrefAssetId"] = "href";
    node.attributes["backgroundImageAssetId"] = "bg";
    node.attributes["srcAssetId"] = "src";
    CHECK(first_asset_id(node) == std::optional<std::string>("src"));

    node.attributes.erase("srcAssetId");
    CHECK(first_asset_id(node) == std::optional<std::string>("bg"));
    node.attributes.erase("backgroundImageAssetId");
    CHECK(first_asset_id(node) == std::optional<std::string>("href"));
    node.attributes.erase("hrefAssetId");

    // asset_ref is the last explicit key, ahead of the sorted `*AssetId` scan.
    node.attributes["asset_ref"] = "ref";
    CHECK(first_asset_id(node) == std::optional<std::string>("ref"));
    node.attributes.erase("asset_ref");

    // Fallback scan: lowest key wins, deterministically, and an empty value is
    // not a match.
    node.attributes["aAssetId"] = "a";
    CHECK(first_asset_id(node) == std::optional<std::string>("a"));
    node.attributes["aAssetId"] = "";
    CHECK(first_asset_id(node) == std::optional<std::string>("z"));

    IRNode bare;
    bare.attributes["notAnAsset"] = "x";
    CHECK_FALSE(first_asset_id(bare).has_value());
}

TEST_CASE("shared asset_uri prefers a local file and rejects remote", "[design-ir-helpers]") {
    IRAssetRef asset;
    asset.local_path = "/tmp/art.png";
    asset.original_uri = "https://example.com/art.png";
    CHECK(asset_uri(asset) == "file:///tmp/art.png");

    asset.local_path.reset();
    // A remote URI is not loadable by anything downstream — report unresolved.
    CHECK(asset_uri(asset).empty());

    for (const char* self_contained : {"data:image/png;base64,AA==",
                                       "resource://icons/knob.png",
                                       "memory://cache/0"}) {
        asset.original_uri = self_contained;
        INFO("uri=" << self_contained);
        CHECK(asset_uri(asset) == self_contained);
    }

    asset.original_uri.clear();
    CHECK(asset_uri(asset).empty());
}

// The manifest's local_path is not always usable. A writer that records a bare
// `<content_hash>.<ext>` filename produces an entry that resolves against the
// document's own directory while the bytes were materialized into a shared
// content-addressed folder beside it. The node kept an absolute path, so the
// web-compat lane (which reads the node) rendered while the native lane (which
// reads the manifest) dropped the image with no error at all.
TEST_CASE("runtime asset resolution recovers a manifest asset by content hash",
          "[design-ir-helpers][asset-resolution]") {
    // A content-addressed file is named by the SHA-256 of its own bytes.
    const std::string hash = pulp::runtime::sha256_hex("pulp-test-asset-bytes");

    TempTree tree;
    const auto document_directory = tree.path / "1785608386335-001";
    fs::create_directories(document_directory);
    // Bytes live one level up, in the asset folder shared by sibling documents.
    const auto bytes = write_bytes(tree.path / "design-assets" / (hash + ".png"),
                                   "pulp-test-asset-bytes");

    IRAssetRef asset;
    asset.asset_id = "reference:browser";
    asset.original_uri = "pulp-capture:///browser.png";
    asset.local_path = hash + ".png";  // bare filename — not under the document
    asset.content_hash = hash;
    asset.mime = "image/png";

    // The recorded path resolves to nothing under the document directory.
    CHECK_FALSE(fs::exists(document_directory / *asset.local_path));

    auto resolved = resolve_asset_file(asset, document_directory);
    REQUIRE(resolved.has_value());
    CHECK(*resolved == bytes.lexically_normal());
    CHECK(resolved_asset_uri(asset, document_directory) ==
          "file://" + bytes.lexically_normal().generic_string());

    // An algorithm-prefixed hash names the same file.
    asset.content_hash = "sha256:" + hash;
    CHECK(resolved_asset_uri(asset, document_directory) ==
          "file://" + bytes.lexically_normal().generic_string());
}

TEST_CASE("runtime asset resolution leaves a resolvable manifest path alone",
          "[design-ir-helpers][asset-resolution]") {
    TempTree tree;
    const auto document_directory = tree.path / "doc";
    const auto relative = write_bytes(document_directory / "assets" / "browser.png",
                                      "pulp-test-asset-bytes");
    const auto absolute = write_bytes(tree.path / "elsewhere" / "logo.png",
                                      "pulp-test-asset-bytes");

    IRAssetRef relative_asset;
    relative_asset.asset_id = "browser";
    relative_asset.local_path = "assets/browser.png";
    relative_asset.content_hash = "unused-because-the-path-resolves";
    CHECK(resolved_asset_uri(relative_asset, document_directory) ==
          "file://" + relative.lexically_normal().generic_string());

    // An absolute path inside the document resolves; one outside it does not,
    // even with a matching declared SHA-256.
    IRAssetRef absolute_asset;
    absolute_asset.asset_id = "logo";
    absolute_asset.local_path = relative.string();
    CHECK(resolved_asset_uri(absolute_asset, document_directory) ==
          "file://" + relative.lexically_normal().generic_string());
    absolute_asset.local_path = absolute.string();
    absolute_asset.content_hash = pulp::runtime::sha256_hex("pulp-test-asset-bytes");
    CHECK(resolve_asset_file(absolute_asset, document_directory) == std::nullopt);

    // A self-contained URI still wins over an absent file, unchanged.
    IRAssetRef inline_asset;
    inline_asset.asset_id = "inline";
    inline_asset.original_uri = "data:image/png;base64,AA==";
    CHECK(resolved_asset_uri(inline_asset, document_directory) ==
          "data:image/png;base64,AA==");
}

TEST_CASE("runtime asset resolution refuses a manifest path that leaves the document",
          "[design-ir-helpers][asset-resolution][path-escape]") {
    TempTree tree;
    const auto document_directory = tree.path / "doc";
    write_bytes(document_directory / "assets" / "inside.png", "inside-bytes");
    const auto outside = write_bytes(tree.path / "escape.png", "outside-bytes");

    const auto refused = [&](IRAssetRef asset) {
        std::string logged;
        std::optional<fs::path> resolved;
        {
            StderrCapture capture(tree.path / "stderr.log");
            resolved = resolve_asset_file(asset, document_directory);
            logged = capture.text();
        }
        CHECK(resolved == std::nullopt);
        CHECK(logged.find("refused") != std::string::npos);
        CHECK(logged.find("outside the document directory") != std::string::npos);
    };

    IRAssetRef asset;
    asset.asset_id = "swatch";

    SECTION("a relative path climbing out with ..") {
        asset.local_path = "../escape.png";
        refused(asset);
    }
    SECTION("an absolute path elsewhere on the host") {
        asset.local_path = outside.string();
        refused(asset);
    }
    SECTION("a file:// original_uri elsewhere on the host") {
        asset.original_uri = "file://" + outside.generic_string();
        refused(asset);
    }
    SECTION("a symlinked directory inside the document pointing out") {
        std::error_code ec;
        fs::create_directory_symlink(tree.path, document_directory / "linked", ec);
        REQUIRE_FALSE(ec);
        asset.local_path = "linked/escape.png";
        refused(asset);
    }
    SECTION("an escape whose target does not exist is refused the same way") {
        // Refusing by text, before any lookup, keeps the answer from revealing
        // whether a file exists outside the document.
        asset.local_path = "../absent.png";
        refused(asset);
        asset.local_path = "../escape.png";
        refused(asset);
    }
    SECTION("a backslash-separated escape") {
        asset.local_path = "..\\escape.png";
        refused(asset);
    }
    SECTION("a drive-letter root") {
        asset.local_path = "C:escape.png";
        refused(asset);
        asset.local_path = "C:\\escape.png";
        refused(asset);
    }
    SECTION("a UNC root") {
        asset.local_path = "//server/share/escape.png";
        refused(asset);
        asset.local_path = "\\\\server\\share\\escape.png";
        refused(asset);
    }
    SECTION("a declared sha256 that matches the outside file does not admit it") {
        // The document controls the hash, so a matching hash proves nothing
        // about whether the document may read that file.
        asset.local_path = "../escape.png";
        asset.content_hash = pulp::runtime::sha256_hex("outside-bytes");
        refused(asset);
        asset.local_path = outside.string();
        refused(asset);
    }
    SECTION("paths that stay inside the document still resolve") {
        asset.local_path = "assets/../assets/inside.png";
        CHECK(resolve_asset_file(asset, document_directory).has_value());
        asset.local_path = "other/../assets/inside.png";
        CHECK(resolve_asset_file(asset, document_directory).has_value());
        asset.local_path = (document_directory / "assets" / "inside.png").string();
        CHECK(resolve_asset_file(asset, document_directory).has_value());
    }
}

TEST_CASE("runtime asset resolution admits Pulp's asset cache only for a matching hash",
          "[design-ir-helpers][asset-resolution][path-escape]") {
    TempTree tree;
    const auto document_directory = tree.path / "project" / "doc";
    fs::create_directories(document_directory);
    const auto cache = tree.path / "cache";
    const auto cached = write_bytes(cache / "by-hash" / "fetched.png", "fetched-bytes");
    const auto elsewhere = write_bytes(tree.path / "elsewhere.png", "fetched-bytes");

    struct CacheEnv {
        std::optional<std::string> saved;
        explicit CacheEnv(const fs::path& value) {
            if (const char* previous = std::getenv("PULP_IMPORT_ASSET_CACHE"))
                saved = previous;
            set(value.string());
        }
        ~CacheEnv() {
            saved ? set(*saved) : set("");
        }
        static void set(const std::string& value) {
#ifdef _WIN32
            _putenv_s("PULP_IMPORT_ASSET_CACHE", value.c_str());
#else
            if (value.empty())
                ::unsetenv("PULP_IMPORT_ASSET_CACHE");
            else
                ::setenv("PULP_IMPORT_ASSET_CACHE", value.c_str(), 1);
#endif
        }
    } cache_env(cache);

    IRAssetRef asset;
    asset.asset_id = "fetched";
    asset.content_hash = pulp::runtime::sha256_hex("fetched-bytes");

    SECTION("a cache path with a matching hash loads") {
        asset.local_path = cached.string();
        CHECK(resolve_asset_file(asset, document_directory) == cached.lexically_normal());
    }
    SECTION("a cache path with a different hash is refused") {
        asset.local_path = cached.string();
        asset.content_hash = pulp::runtime::sha256_hex("other-bytes");
        CHECK(resolve_asset_file(asset, document_directory) == std::nullopt);
    }
    SECTION("a document-relative path climbing into the cache is refused") {
        asset.local_path = "../../cache/by-hash/fetched.png";
        CHECK(resolve_asset_file(asset, document_directory) == std::nullopt);
    }
    SECTION("an absolute path outside the cache is refused even with a matching hash") {
        asset.local_path = elsewhere.string();
        CHECK(resolve_asset_file(asset, document_directory) == std::nullopt);
    }
#ifndef _WIN32
    SECTION("cache membership follows the resolved file, not the manifest text") {
        std::error_code ec;
        fs::create_directory_symlink(tree.path, cache / "up", ec);
        REQUIRE_FALSE(ec);
        asset.local_path = (cache / "up" / "elsewhere.png").string();
        CHECK(resolve_asset_file(asset, document_directory) == std::nullopt);
    }
#endif
}

TEST_CASE("runtime asset resolution verifies a packaged asset before recovering a stale path",
          "[design-ir-helpers][asset-resolution][package]") {
    TempTree tree;
    const auto document_directory = tree.path / "bundle";
    const auto bytes = write_bytes(document_directory / "assets" / "illustration.png",
                                   "verified-package-asset");

    IRAssetRef asset;
    asset.asset_id = "illustration";
    asset.local_path = "/tmp/export-host/assets/illustration.png";
    asset.content_hash = pulp::runtime::sha256_hex("verified-package-asset");
    asset.mime = "image/png";

    CHECK(resolved_asset_uri(asset, document_directory) ==
          "file://" + bytes.lexically_normal().generic_string());

    asset.content_hash = pulp::runtime::sha256_hex("different-bytes");
    CHECK(resolve_asset_file(asset, document_directory) == std::nullopt);
    CHECK(resolved_asset_uri(asset, document_directory).empty());
}

TEST_CASE("runtime packaged-asset recovery refuses a symlink pointing outside the document",
          "[design-ir-helpers][asset-resolution][package][path-escape]") {
    TempTree tree;
    const auto document_directory = tree.path / "bundle";
    fs::create_directories(document_directory / "assets");
    const auto outside = write_bytes(tree.path / "secret.png", "outside-bytes");
    std::error_code ec;
    fs::create_symlink(outside, document_directory / "assets" / "illustration.png", ec);
    REQUIRE_FALSE(ec);

    IRAssetRef asset;
    asset.asset_id = "illustration";
    asset.local_path = "/tmp/export-host/assets/illustration.png";
    // The document controls the hash, so a match proves nothing about access.
    asset.content_hash = pulp::runtime::sha256_hex("outside-bytes");
    asset.mime = "image/png";
    CHECK(resolve_asset_file(asset, document_directory) == std::nullopt);
}

TEST_CASE("runtime asset recovery by content hash stays inside its root and checks the bytes",
          "[design-ir-helpers][asset-resolution][path-escape]") {
    TempTree tree;
    const auto document_directory = tree.path / "doc";
    fs::create_directories(document_directory);
    const std::string bytes_text = "recovered-asset-bytes";
    const std::string hash = pulp::runtime::sha256_hex(bytes_text);

    IRAssetRef asset;
    asset.asset_id = "swatch";
    asset.local_path = "missing.png"; // never resolves, so recovery runs
    asset.mime = "image/png";

    SECTION("a matching hash-named file inside the document is recovered") {
        const auto file = write_bytes(document_directory / (hash + ".png"), bytes_text);
        asset.content_hash = hash;
        CHECK(resolve_asset_file(asset, document_directory) == file.lexically_normal());
    }
    SECTION("a hash that is not a bare digest is never used as a file name") {
        // The stem is document text; a separator or `..` in it would name a
        // file outside every search root. It is never looked up, so the
        // answer cannot reveal whether that outside file exists.
        write_bytes(tree.path / "outside.png", bytes_text);
        for (const char* crafted : {"../outside", "sha256:../outside"}) {
            asset.content_hash = crafted;
            std::string logged;
            std::optional<fs::path> resolved;
            {
                StderrCapture capture(tree.path / "stderr.log");
                resolved = resolve_asset_file(asset, document_directory);
                logged = capture.text();
            }
            CHECK(resolved == std::nullopt);
            CHECK(logged.find("outside.png") == std::string::npos);
        }
    }
    SECTION("a hash-named file whose bytes do not match is refused") {
        write_bytes(document_directory / (hash + ".png"), "different-bytes");
        asset.content_hash = hash;
        CHECK(resolve_asset_file(asset, document_directory) == std::nullopt);
    }
    SECTION("a hash-named symlink pointing outside the document is refused") {
        const auto outside = write_bytes(tree.path / "secret.png", bytes_text);
        std::error_code ec;
        fs::create_symlink(outside, document_directory / (hash + ".png"), ec);
        REQUIRE_FALSE(ec);
        asset.content_hash = hash;
        CHECK(resolve_asset_file(asset, document_directory) == std::nullopt);
    }
}

TEST_CASE("an unresolvable manifest asset reports empty and logs",
          "[design-ir-helpers][asset-resolution]") {
    TempTree tree;
    const auto document_directory = tree.path / "doc";
    fs::create_directories(document_directory);

    IRAssetRef asset;
    asset.asset_id = "reference:missing";
    asset.original_uri = "pulp-capture:///missing.png";
    asset.local_path = "deadbeef.png";
    asset.content_hash = "deadbeef";
    asset.mime = "image/png";

    std::string uri;
    std::string logged;
    {
        StderrCapture capture(tree.path / "stderr.log");
        uri = resolved_asset_uri(asset, document_directory);
        logged = capture.text();
    }

    // Never a file:// URI naming a file that is not there — the loader
    // downstream drops that silently, which is how this read as a rendering bug.
    CHECK(uri.empty());
    CHECK(logged.find("reference:missing") != std::string::npos);
    CHECK(logged.find("deadbeef.png") != std::string::npos);
    CHECK(logged.find("unresolvable") != std::string::npos);
}

TEST_CASE("the native materializer renders a hash-recovered manifest asset",
          "[design-ir-helpers][asset-resolution][native-materializer]") {
    // A content-addressed file is named by the SHA-256 of its own bytes.
    const std::string hash = pulp::runtime::sha256_hex("pulp-test-asset-bytes");

    TempTree tree;
    const auto document_directory = tree.path / "1785608386335-001";
    fs::create_directories(document_directory);
    const auto bytes = write_bytes(tree.path / "design-assets" / (hash + ".png"),
                                   "pulp-test-asset-bytes");

    DesignIR ir;
    ir.root.type = "image";
    ir.root.attributes["srcAssetId"] = "reference:browser";
    ir.root.style.width = 2560.0f;
    ir.root.style.height = 1708.0f;

    IRAssetRef asset;
    asset.asset_id = "reference:browser";
    asset.original_uri = "pulp-capture:///browser.png";
    asset.local_path = hash + ".png";
    asset.content_hash = hash;
    asset.mime = "image/png";
    asset.width = 2560;
    asset.height = 1708;
    ir.asset_manifest.assets.push_back(std::move(asset));

    std::vector<ImportDiagnostic> diagnostics;
    auto root = build_native_view_tree(
        ir, ir.asset_manifest,
        {.diagnostics_out = &diagnostics, .asset_base_directory = document_directory});
    REQUIRE(root != nullptr);
    auto* image = dynamic_cast<ImageView*>(root.get());
    REQUIRE(image != nullptr);
    CHECK(image->image_source() ==
          "file://" + bytes.lexically_normal().generic_string());
    for (const auto& diagnostic : diagnostics)
        CHECK(diagnostic.code != "native-materialize-unresolved-asset");
}

TEST_CASE("shared lower_copy lowercases ASCII only", "[design-ir-helpers]") {
    CHECK(lower_copy("Flex-Start") == "flex-start");
    CHECK(lower_copy("") == "");
    // Non-ASCII bytes pass through untouched.
    CHECK(lower_copy("Ünicode") == "Ünicode");
}

TEST_CASE("shared hex_digit maps hex characters", "[design-ir-helpers]") {
    CHECK(hex_digit('0') == 0);
    CHECK(hex_digit('9') == 9);
    CHECK(hex_digit('a') == 10);
    CHECK(hex_digit('F') == 15);
    CHECK(hex_digit('g') == -1);
    CHECK(hex_digit('#') == -1);
}

TEST_CASE("shared parse_hex_color_rgba covers every hex shape", "[design-ir-helpers]") {
    using Rgba = std::array<unsigned, 4>;

    // Short forms expand each nibble to a byte; alpha defaults to opaque.
    CHECK(parse_hex_color_rgba("#abc") == std::optional<Rgba>(Rgba{0xaa, 0xbb, 0xcc, 0xff}));
    CHECK(parse_hex_color_rgba("#abcd") == std::optional<Rgba>(Rgba{0xaa, 0xbb, 0xcc, 0xdd}));
    CHECK(parse_hex_color_rgba("#1a2b3c") == std::optional<Rgba>(Rgba{0x1a, 0x2b, 0x3c, 0xff}));
    CHECK(parse_hex_color_rgba("#1a2b3c4d") == std::optional<Rgba>(Rgba{0x1a, 0x2b, 0x3c, 0x4d}));
    CHECK(parse_hex_color_rgba("#ABCDEF") == std::optional<Rgba>(Rgba{0xab, 0xcd, 0xef, 0xff}));

    // Anything that is not a well-formed hex triplet is the caller's problem —
    // notably a CSS rgb()/rgba() token, which only the Swift lane parses.
    CHECK_FALSE(parse_hex_color_rgba("").has_value());
    CHECK_FALSE(parse_hex_color_rgba("abc").has_value());
    CHECK_FALSE(parse_hex_color_rgba("#ab").has_value());
    CHECK_FALSE(parse_hex_color_rgba("#abcde").has_value());
    CHECK_FALSE(parse_hex_color_rgba("#gggggg").has_value());
    CHECK_FALSE(parse_hex_color_rgba("rgb(1,2,3)").has_value());
    CHECK_FALSE(parse_hex_color_rgba("rebeccapurple").has_value());
}

TEST_CASE("build_native_view_tree opts the imported root into sub-pixel layout",
          "[view][import][native][subpixel]") {
    // Imported geometry is already solved at fractional coordinates; the
    // materialized root must carry the subpixel_layout flag so the layout
    // pass skips Yoga's whole-pixel grid rounding (the knob-ring
    // off-center regression). Pass-wide discovery means the flag works
    // even when a host embeds this tree under its own layout root.
    DesignIR ir;
    ir.source = DesignSource::figma_plugin;
    ir.root.type = "frame";
    auto root = build_native_view_tree(ir, {}, {});
    REQUIRE(root != nullptr);
    REQUIRE(root->subpixel_layout());
    // The import root is also the captured frame its text baselines snap to.
    CHECK(root->captured_frame_root());
}

TEST_CASE("sub-pixel layout keeps concentric siblings on one centre",
          "[view][import][native][subpixel]") {
    // The property the flag exists to protect, asserted on solved geometry
    // rather than on the flag: two siblings that share a centre at
    // fractional coordinates must still share it after layout. Yoga's
    // whole-pixel grid rounding moves each box independently, which
    // de-centres a knob's value ring from its body.
    auto make_pair = [](bool subpixel) {
        auto root = std::make_unique<View>();
        root->set_subpixel_layout(subpixel);
        root->set_bounds({0, 0, 200, 200});

        // Outer 81x81 at (10.25, 20.25); inner 40x40 sharing its centre. All
        // four edge coordinates are off the pixel grid, and none of them is a
        // rounding tie, so snapping moves the two boxes by different amounts.
        struct Box { float x, y, size; };
        const Box outer{10.25f, 20.25f, 81.0f};
        const Box inner{outer.x + (outer.size - 40.0f) * 0.5f,
                        outer.y + (outer.size - 40.0f) * 0.5f,
                        40.0f};
        for (const auto& box : {outer, inner}) {
            auto child = std::make_unique<View>();
            child->set_position(View::Position::absolute);
            child->set_left(box.x);
            child->set_top(box.y);
            child->flex().preferred_width = box.size;
            child->flex().preferred_height = box.size;
            child->flex().dim_width = {box.size, DimensionUnit::px};
            child->flex().dim_height = {box.size, DimensionUnit::px};
            root->add_child(std::move(child));
        }
        root->layout_children();
        return root;
    };

    auto centre = [](const View& v) {
        const auto b = v.bounds();
        return std::pair<float, float>{b.x + b.width * 0.5f, b.y + b.height * 0.5f};
    };

    auto subpixel = make_pair(true);
    const auto outer_c = centre(*subpixel->child_at(0));
    const auto inner_c = centre(*subpixel->child_at(1));
    CHECK(std::abs(outer_c.first - inner_c.first) < 0.001f);
    CHECK(std::abs(outer_c.second - inner_c.second) < 0.001f);
    // The fractional geometry itself survived — nothing snapped it.
    CHECK(std::abs(subpixel->child_at(0)->bounds().y - 20.25f) < 0.001f);

    // Negative control: with the pixel grid on, the same tree drifts, so the
    // check above is measuring the flag and not an invariant of the layout.
    auto snapped = make_pair(false);
    const auto snapped_outer = centre(*snapped->child_at(0));
    const auto snapped_inner = centre(*snapped->child_at(1));
    CHECK((std::abs(snapped_outer.first - snapped_inner.first) > 0.001f ||
           std::abs(snapped_outer.second - snapped_inner.second) > 0.001f));
}

TEST_CASE("an imported design names the widget colours it did not state",
          "[view][import][native][tokens]") {
    // A widget key the design supplies no colour for is left unset, and the
    // widget paints its own built-in default. That is invisible in the pixels
    // — the render simply carries a colour from nowhere — so materialization
    // has to say which keys went unfilled. Without this the "no fallback
    // palette" contract has no observable failure mode.
    DesignIR ir;
    ir.source = DesignSource::figma_plugin;
    ir.root.type = "frame";
    ir.tokens.colors["css/accent"] = "#C4622A";  // stated; must NOT be named

    std::vector<ImportDiagnostic> diagnostics;
    NativeMaterializeOptions options;
    options.diagnostics_out = &diagnostics;
    auto root = build_native_view_tree(ir, {}, options);
    REQUIRE(root != nullptr);

    const auto gap = std::find_if(
        diagnostics.begin(), diagnostics.end(),
        [](const ImportDiagnostic& d) { return d.code == "design-token-unmapped"; });
    REQUIRE(gap != diagnostics.end());
    CHECK(gap->severity == ImportDiagnosticSeverity::warning);
    CHECK(gap->kind == ImportDiagnosticKind::fallback_used);
    // The design said nothing about a signal ramp, so the meter's zones are
    // unfilled and must be named.
    CHECK(gap->message.find("meter.green") != std::string::npos);
    // It DID state an accent, so the keys that accent supplies are not gaps.
    CHECK(gap->message.find("control.fill") == std::string::npos);
    CHECK(gap->message.find("knob.arc,") == std::string::npos);
}

TEST_CASE("a design that states every widget colour reports no gap",
          "[view][import][native][tokens]") {
    // The other half of the contract: the diagnostic must be able to be
    // absent, or its presence above proves nothing.
    // Ask the mapper which keys it cannot fill, then state exactly those. This
    // stays true as the rule table grows — a hardcoded list would go stale the
    // next time a key is added and would then assert nothing. It is also the
    // stronger property: every key reported as a gap must be closable by
    // stating it.
    DesignIR ir;
    ir.source = DesignSource::figma_plugin;
    ir.root.type = "frame";
    std::vector<std::string> gaps;
    ir_tokens_to_theme(ir.tokens, &gaps);
    REQUIRE_FALSE(gaps.empty());
    for (const auto& key : gaps) ir.tokens.colors[key] = "#C4622A";

    std::vector<ImportDiagnostic> diagnostics;
    NativeMaterializeOptions options;
    options.diagnostics_out = &diagnostics;
    auto root = build_native_view_tree(ir, {}, options);
    REQUIRE(root != nullptr);

    CHECK(std::none_of(diagnostics.begin(), diagnostics.end(),
                       [](const ImportDiagnostic& d) {
                           return d.code == "design-token-unmapped";
                       }));
}

namespace {

bool has_code(const std::vector<ImportDiagnostic>& diagnostics, std::string_view code) {
    return std::any_of(diagnostics.begin(), diagnostics.end(),
                       [&](const ImportDiagnostic& d) { return d.code == code; });
}

void collect_codes(const ResolvedNativeNode& node, std::vector<ImportDiagnostic>& out) {
    out.insert(out.end(), node.diagnostics.begin(), node.diagnostics.end());
    for (const auto& c : node.children)
        collect_codes(c, out);
}

// A 1x1 RGBA PNG with valid chunk CRCs (IHDR, IDAT, IEND).
constexpr std::uint8_t kTinyPng[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
    0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00,
    0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41, 0x54, 0x78,
    0xda, 0x63, 0x50, 0x68, 0xf8, 0xff, 0x1f, 0x00, 0x05, 0x02, 0x02, 0x9f, 0xa9, 0xf6,
    0x54, 0xd9, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

} // namespace

TEST_CASE("native resolver names a node type it does not recognize",
          "[design-import][native][fail-closed]") {
    DesignIR ir;
    ir.root.type = "frame";
    for (const char* type : {"hologram", "text", "image", "rectangle", "knob", "Frame"}) {
        IRNode n;
        n.type = type;
        n.name = std::string("n-") + type;
        ir.root.children.push_back(n);
    }
    const auto resolved = resolve_design_ir_native(ir, {});
    std::vector<ImportDiagnostic> all;
    collect_codes(resolved, all);
    std::vector<std::string> unknown;
    for (const auto& d : all)
        if (d.code == "node-type-unknown")
            unknown.push_back(d.path + " " + d.message);
    REQUIRE(unknown.size() == 1);
    CHECK(unknown[0] == "$/children[0] unknown node type 'hologram'");
}

TEST_CASE("native resolver names every repeat of a stable anchor",
          "[design-import][native][fail-closed]") {
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.stable_anchor_id = "root";
    for (const char* anchor : {"swatch", "other", "swatch", "swatch"}) {
        IRNode n;
        n.type = "frame";
        n.stable_anchor_id = anchor;
        ir.root.children.push_back(n);
    }
    const auto resolved = resolve_design_ir_native(ir, {});
    std::vector<std::string> duplicates;
    for (const auto& d : resolved.diagnostics)
        if (d.code == "identity-duplicate")
            duplicates.push_back(d.path + " " + d.message);
    REQUIRE(duplicates.size() == 2);
    CHECK(duplicates[0] ==
          "$/children[2] duplicate stable anchor 'swatch' (first at $/children[0])");
    CHECK(duplicates[1] ==
          "$/children[3] duplicate stable anchor 'swatch' (first at $/children[0])");
}

TEST_CASE("native materializer preserves stable identity while applying child order",
          "[design-import][native][identity][reorder]") {
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.stable_anchor_id = "root";
    ir.root.layout.direction = LayoutDirection::row;
    ir.root.style.width = 300.0f;
    ir.root.style.height = 40.0f;

    const std::array<std::pair<const char*, int>, 3> children = {{
        {"drive", 2},
        {"tone", 0},
        {"mix", 1},
    }};
    for (const auto& [anchor, order] : children) {
        IRNode child;
        child.type = "frame";
        child.name = anchor;
        child.stable_anchor_id = anchor;
        child.style.width = 100.0f;
        child.style.height = 40.0f;
        child.layout.order = order;
        ir.root.children.push_back(std::move(child));
    }

    std::vector<ImportDiagnostic> diagnostics;
    auto root = build_native_view_tree(ir, ir.asset_manifest, {.diagnostics_out = &diagnostics});
    REQUIRE(root);
    CHECK_FALSE(has_code(diagnostics, "identity-duplicate"));
    root->set_bounds({0, 0, 300, 40});
    root->layout_children();

    REQUIRE(root->child_count() == 3);
    // Materialization keeps authored child storage order while Yoga applies
    // the CSS order to solved geometry. The identity must stay attached to
    // the authored view, rather than being inferred from its visual position.
    CHECK(root->child_at(0)->anchor_id() == "drive");
    CHECK(root->child_at(1)->anchor_id() == "tone");
    CHECK(root->child_at(2)->anchor_id() == "mix");
    CHECK(root->child_at(0)->bounds().x == Catch::Approx(200.0f));
    CHECK(root->child_at(1)->bounds().x == Catch::Approx(0.0f));
    CHECK(root->child_at(2)->bounds().x == Catch::Approx(100.0f));
}

TEST_CASE("native materializer diagnoses duplicate stable identity before reorder proof",
          "[design-import][native][identity][fail-closed]") {
    DesignIR ir;
    ir.root.type = "frame";
    ir.root.stable_anchor_id = "root";
    for (int order = 0; order < 2; ++order) {
        IRNode child;
        child.type = "frame";
        child.stable_anchor_id = "duplicate";
        child.style.width = 100.0f;
        child.style.height = 40.0f;
        child.layout.order = order;
        ir.root.children.push_back(std::move(child));
    }

    std::vector<ImportDiagnostic> diagnostics;
    auto root = build_native_view_tree(ir, ir.asset_manifest, {.diagnostics_out = &diagnostics});
    REQUIRE(root);
    CHECK(has_code(diagnostics, "identity-duplicate"));
}

TEST_CASE("native materializer names an image asset the renderer cannot decode",
          "[design-import][native][fail-closed]") {
    TempTree tree;
    const std::string good(std::begin(kTinyPng), std::end(kTinyPng));
    const auto materialize = [&](std::string_view bytes) {
        write_bytes(tree.path / "assets" / "swatch.png", bytes);
        DesignIR ir;
        ir.root.type = "frame";
        IRNode image;
        image.type = "image";
        image.attributes["asset_ref"] = "swatch";
        ir.root.children.push_back(image);
        IRAssetRef asset;
        asset.asset_id = "swatch";
        asset.mime = "image/png";
        asset.local_path = "assets/swatch.png";
        ir.asset_manifest.assets.push_back(asset);
        std::vector<ImportDiagnostic> diagnostics;
        auto root = build_native_view_tree(
            ir, ir.asset_manifest,
            {.diagnostics_out = &diagnostics, .asset_base_directory = tree.path});
        REQUIRE(root);
        return diagnostics;
    };
    if (pulp::canvas::probe_image_file((tree.path / "missing.png").string()) ==
        pulp::canvas::ImageFileProbe::unavailable)
        SKIP("no raster decoder in this build");

    CHECK_FALSE(has_code(materialize(good), "asset-undecodable"));
    CHECK(has_code(materialize(good.substr(0, 33)), "asset-undecodable")); // header, no pixel data
    // Cut inside the pixel data: Skia's decoder fills the missing rows and
    // reports success, so only the PNG's own structure shows the loss.
    CHECK(has_code(materialize(good.substr(0, 45)), "asset-undecodable"));
    std::string flipped = good;
    flipped[43] = static_cast<char>(flipped[43] ^ 0x01); // IDAT byte; CRC no longer matches
    CHECK(has_code(materialize(flipped), "asset-undecodable"));
    CHECK(has_code(materialize("GIF89a this is not an image\n"), "asset-undecodable"));
}

TEST_CASE("native resolver warns on a DesignIR envelope newer than it knows",
          "[design-import][native][fail-closed]") {
    const auto version_warnings = [](int version) {
        DesignIR ir;
        ir.version = version;
        ir.root.type = "frame";
        std::vector<std::string> out;
        for (const auto& d : resolve_design_ir_native(ir, {}).diagnostics)
            if (d.code == "document-version-unsupported")
                out.push_back(d.message);
        return out;
    };
    CHECK(version_warnings(kDesignIrNewestKnownVersion).empty());
    const auto newer = version_warnings(99);
    REQUIRE(newer.size() == 1);
    CHECK(newer[0] == "unsupported DesignIR version 99");
}
