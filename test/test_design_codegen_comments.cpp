// Document text written into a generated `//` comment must stay on that line.
//
// Names, anchor ids, labels, paths and shortcut excerpts come from the imported
// document. A line terminator in one of them would end the comment and leave the
// rest of the value as a line of the generated program.

#include <catch2/catch_test_macros.hpp>

#include <pulp/view/design_codegen.hpp>
#include <pulp/view/design_import.hpp>
#include <pulp/view/design_ir_io.hpp>

#include <sstream>
#include <string>
#include <vector>

using namespace pulp::view;

namespace {

// Every sequence that ends a line comment in at least one generated language:
// LF, CR, and U+2028 / U+2029 (JavaScript) as UTF-8.
const std::vector<std::string>& line_breaks() {
    static const std::vector<std::string> breaks = {"\n", "\r", "\xE2\x80\xA8", "\xE2\x80\xA9"};
    return breaks;
}

// `<field><break>tail`, so each field is recognisable in the output.
std::string broken(const std::string& field, const std::string& br) {
    return field + br + "tail";
}

bool has(const std::string& out, const std::string& needle) {
    return out.find(needle) != std::string::npos;
}

// The comment holds the whole value, and no comment ends part-way through it.
void check_comment(const std::string& out, const std::string& prefix, const std::string& field,
                   const std::string& br) {
    INFO("field " << field);
    CHECK(has(out, prefix + field + " tail"));
    CHECK_FALSE(has(out, prefix + field + br));
}

IRNode child(std::string type, const std::string& field, const std::string& br) {
    IRNode node;
    node.type = std::move(type);
    node.name = broken(field, br);
    node.style.width = 40.0f;
    node.style.height = 20.0f;
    return node;
}

DesignIR hostile_ir(const std::string& br) {
    DesignIR ir;
    ir.source = DesignSource::figma;
    ir.source_file = broken("sourcefile", br);
    ir.root.type = "frame";
    ir.root.name = broken("rootname", br);
    ir.root.style.width = 200.0f;
    ir.root.style.height = 100.0f;

    auto container = child("frame", "containername", br);
    container.stable_anchor_id = broken("anchorid", br);
    ir.root.children.push_back(container);

    ir.root.children.push_back(child("image", "imagename", br));

    auto vector = child("vector", "vectorname", br);
    vector.attributes["path_data"] = "M0 0 L10 10";
    ir.root.children.push_back(vector);

    auto knob = child("frame", "knobname", br);
    knob.audio_widget = AudioWidgetType::knob;
    knob.audio_label = broken("knoblabel", br);
    ir.root.children.push_back(knob);
    return ir;
}

CodeGenOptions options(CodeGenMode mode, const std::string& br) {
    CodeGenOptions opts;
    opts.mode = mode;
    DetectedShortcut unmapped;
    unmapped.key = broken("shortcutkey", br);
    unmapped.handler_excerpt = broken("handlerexcerpt", br);
    opts.shortcuts.push_back(unmapped);
    return opts;
}

}  // namespace

TEST_CASE("generated bridge-native JavaScript keeps document text inside its comments",
          "[view][import][codegen]") {
    for (const auto& br : line_breaks()) {
        const auto js =
            generate_pulp_js(hostile_ir(br), options(CodeGenMode::bridge_native_js, br));
        check_comment(js, "// Source: ", "sourcefile", br);
        check_comment(js, "// @pulp-anchor ", "anchorid", br);
        check_comment(js, "// ", "containername", br);
        check_comment(js, "// ", "imagename", br);
        check_comment(js, "// ", "vectorname", br);
        check_comment(js, "// ", "knoblabel", br);
        check_comment(js, "unmapped key \"", "shortcutkey", br);
        check_comment(js, "(handler: ", "handlerexcerpt", br);
    }
}

TEST_CASE("generated web-compat JavaScript keeps document text inside its comments",
          "[view][import][codegen]") {
    for (const auto& br : line_breaks()) {
        const auto js = generate_pulp_js(hostile_ir(br), options(CodeGenMode::web_compat, br));
        check_comment(js, "// Source: ", "sourcefile", br);
        check_comment(js, "// @pulp-anchor ", "anchorid", br);
        check_comment(js, "// ", "containername", br);
        check_comment(js, "// ", "knoblabel", br);
        check_comment(js, "unmapped key \"", "shortcutkey", br);
        check_comment(js, "(handler: ", "handlerexcerpt", br);
    }
}

TEST_CASE("generated JavaScript provenance literal survives a line break in the root name",
          "[view][import][codegen]") {
    DesignIR ir;
    ir.source = DesignSource::figma;
    ir.root.type = "frame";
    ir.root.name = "root\ntail\r'end";
    const auto js = generate_pulp_js(ir);
    CHECK(has(js, ":root\\ntail\\r\\'end');"));
}

TEST_CASE("an anchor read from DesignIR JSON cannot leave its comment",
          "[view][import][codegen]") {
    DesignIR source;
    source.source = DesignSource::figma;
    source.root.type = "frame";
    source.root.name = "root";
    source.root.stable_anchor_id = "anchorid\ntail";
    const auto ir = parse_design_ir_json(serialize_design_ir(source));
    REQUIRE(ir.root.stable_anchor_id == "anchorid\ntail");

    const auto js = generate_pulp_js(ir);
    check_comment(js, "// @pulp-anchor ", "anchorid", "\n");
}

TEST_CASE("generated C++ keeps document text inside its comments", "[view][import][cpp-codegen]") {
    for (const auto& br : line_breaks()) {
        DesignIR ir;
        ir.source = DesignSource::figma;
        ir.root.type = "frame";
        ir.root.name = "root";

        auto anchored = child("frame", "anchoredname", br);
        anchored.stable_anchor_id = broken("anchorid", br);
        ir.root.children.push_back(anchored);
        ir.root.children.push_back(child("frame", "plainname", br));

        auto missing = child("frame", "missingname", br);
        missing.render_mode = NodeRenderMode::faithful_svg;
        missing.svg_asset_id = broken("assetid", br);
        ir.root.children.push_back(missing);

        IRAssetRef svg;
        svg.asset_id = "frame0";
        svg.original_uri = "data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg'/>";
        svg.mime = "image/svg+xml";
        ir.asset_manifest.assets.push_back(svg);

        auto swapping = child("frame", "swapping", br);
        swapping.render_mode = NodeRenderMode::faithful_svg;
        swapping.svg_asset_id = "frame0";
        auto alternate = child("frame", "alternatename", br);
        alternate.svg_asset_id = "frame0";
        swapping.alternate_frames.push_back(alternate);
        ir.root.children.push_back(swapping);

        const auto cpp = generate_pulp_cpp(ir, ir.asset_manifest).source;
        check_comment(cpp, "// anchor: ", "anchorid", br);
        check_comment(cpp, " - ", "anchoredname", br);
        check_comment(cpp, "// ", "plainname", br);
        check_comment(cpp, "// faithful_svg asset '", "assetid", br);
        check_comment(cpp, "// frame 1: ", "alternatename", br);
    }
}

TEST_CASE("generated C++ comments never end in a line splice", "[view][import][cpp-codegen]") {
    // A backslash at the end of a line, even with whitespace after it, joins the
    // next generated line to the comment. `?\?/` is the trigraph spelling.
    for (const std::string ending : {"\\", "\\  ", "\\\t", "\\\v\f", "?\?/", "?\?/ "}) {
        DesignIR ir;
        ir.source = DesignSource::figma;
        ir.root.type = "frame";
        ir.root.name = "root";

        auto anchored = child("frame", "x", "\n");
        anchored.name.clear();
        anchored.stable_anchor_id = "anchorid" + ending;
        ir.root.children.push_back(anchored);

        auto named = child("frame", "x", "\n");
        named.name = "plainname" + ending;
        ir.root.children.push_back(named);

        auto both = child("frame", "x", "\n");
        both.stable_anchor_id = "otherid";
        both.name = "othername" + ending;
        ir.root.children.push_back(both);

        IRAssetRef svg;
        svg.asset_id = "frame0";
        svg.original_uri = "data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg'/>";
        svg.mime = "image/svg+xml";
        ir.asset_manifest.assets.push_back(svg);

        auto swapping = child("frame", "x", "\n");
        swapping.render_mode = NodeRenderMode::faithful_svg;
        swapping.svg_asset_id = "frame0";
        auto alternate = child("frame", "x", "\n");
        alternate.name = "alternatename" + ending;
        alternate.svg_asset_id = "frame0";
        swapping.alternate_frames.push_back(alternate);
        ir.root.children.push_back(swapping);

        const auto cpp = generate_pulp_cpp(ir, ir.asset_manifest).source;
        INFO("ending " << ending);
        for (const std::string field : {"anchorid", "plainname", "othername", "alternatename"}) {
            INFO("field " << field);
            std::istringstream lines(cpp);
            bool found = false;
            for (std::string line; std::getline(lines, line);) {
                const auto first = line.find_first_not_of(' ');
                if (first == std::string::npos || line.compare(first, 2, "//") != 0 ||
                    line.find(field) == std::string::npos)
                    continue;
                found = true;
                const auto last = line.find_last_not_of(" \t\v\f\r");
                CHECK(line[last] != '\\');
                CHECK_FALSE((last >= 2 && line.compare(last - 2, 3, "?\?/") == 0));
            }
            CHECK(found);
        }
    }
}
