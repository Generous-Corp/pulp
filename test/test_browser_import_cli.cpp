#include "support/unique_temp_dir.hpp"
#include "tools/import-design/browser_import_cli.hpp"
#include "tools/import-design/browser_import_cli_internal.hpp"
#include "tools/import-design/browser_import_session.hpp"
#include "tools/import-design/browser_lane_timing.hpp"
#include "tools/import-design/document_asset_base.hpp"
#include "tools/import-design/import_asset_options.hpp"
#include "tools/import-design/import_png_codec.hpp"
#include "tools/import-design/sprite_skins.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <choc/text/choc_JSON.h>
#include <pulp/runtime/crypto.hpp>
#include <pulp/view/design_import.hpp>
#include <pulp/view/screenshot.hpp>
#include <pulp/view/screenshot_compare.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace id = pulp::import_design;

namespace {

struct TempTree {
    fs::path root = pulp::test::make_unique_temp_dir("pulp-browser-import-cli-test");

    TempTree() = default;
    ~TempTree() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void write(const fs::path& path, std::string_view content) const {
        fs::create_directories(path.parent_path());
        std::ofstream output(path, std::ios::binary);
        output << content;
    }

    void write(const fs::path& path,
               const std::vector<std::uint8_t>& content) const {
        fs::create_directories(path.parent_path());
        std::ofstream output(path, std::ios::binary);
        output.write(
            reinterpret_cast<const char*>(content.data()),
            static_cast<std::streamsize>(content.size()));
    }

    std::string read(const fs::path& path) const {
        std::ifstream input(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), {}};
    }
};

id::BrowserHtmlImportResult captured_import(
    const id::BrowserHtmlImportRequest& request,
    const TempTree& tree) {
    const auto transient = tree.root / "transient-capture";
    fs::create_directories(transient);
    tree.write(transient / "browser.png", "reference");
    tree.write(transient / "capture.json", "{}");

    pulp::view::DesignIR design_ir;
    design_ir.source = request.source;
    design_ir.root.name = "Captured";
    design_ir.root.style.width = 640.0f;
    design_ir.root.style.height = 960.0f;
    fs::path durable_capture;
    if (!request.dry_run) {
        auto parent = request.output_file.parent_path();
        if (parent.empty()) parent = fs::current_path();
        durable_capture =
            parent /
            (request.output_file.stem().string() + "-browser-capture");
    }
    return id::BrowserHtmlCaptured{
        "generic-html",
        std::move(design_ir),
        transient,
        std::move(durable_capture),
        transient / "browser.png",
        {},
        {},
        {}};
}

id::BrowserImportCliRequest request_for(const TempTree& tree) {
    id::BrowserImportCliRequest request;
    request.input_file = tree.root / "input.html";
    request.output_file = tree.root / "nested/output/ui.js";
    request.importer_executable = tree.root / "pulp-import-design";
    request.source = pulp::view::DesignSource::claude;
    request.initial_width = 1280;
    request.initial_height = 800;
    return request;
}

id::BrowserImportSession require_live_session(
    id::BrowserImportCliResult result) {
    auto normalized =
        id::internal::make_browser_import_session(std::move(result));
    REQUIRE(std::holds_alternative<id::BrowserImportSession>(normalized));
    return std::get<id::BrowserImportSession>(std::move(normalized));
}

}  // namespace

TEST_CASE("browser CLI adapter tags non-browser input as not applicable",
          "[import-design][browser-capture][cli-adapter]") {
    TempTree tree;
    auto request = request_for(tree);
    request.validate = true;
    request.reference_image = "explicit.png";

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [](const id::BrowserHtmlImportRequest&, std::string_view) {
            return id::BrowserHtmlImportResult{};
        };
    operations.validate_capture =
        [](const pulp::view::DesignIR&,
           const id::BrowserCaptureValidationOptions&) {
            FAIL("non-browser input must not validate");
            return id::BrowserCaptureValidationResult{};
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) {
        FAIL("non-browser input must not localize");
        return false;
    };

    const auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "not html", operations);
    CHECK(std::holds_alternative<id::BrowserImportNotApplicable>(result));
}

TEST_CASE("browser CLI registers authored frames against the visual surface",
          "[import-design][browser-capture][cli-adapter][authored-frame]") {
    constexpr int surface_width = 16;
    constexpr int surface_height = 12;
    struct Frame {
        const char* name;
        int x;
        int y;
        int width;
        int height;
        int visible_width;
    };
    const Frame frames[] = {{"absent", 0, 0, 0, 0, surface_width},
                            {"equal", 0, 0, surface_width, surface_height, surface_width},
                            {"inset", 3, 2, 8, 6, 8},
                            {"partly outside", 11, 2, 8, 6, 5}};
    for (const auto& frame : frames) {
        for (const bool materialized : {false, true}) {
            for (const int scale : {1, 2}) {
                DYNAMIC_SECTION(frame.name << ", materialized " << materialized << ", DPR "
                                           << scale) {
                    const bool has_frame = frame.width != 0;
                    const bool full_surface = materialized || !has_frame;
                    const int width = full_surface ? surface_width : frame.width;
                    const int height = full_surface ? surface_height : frame.height;
                    const int visible_width = full_surface ? surface_width : frame.visible_width;
                    const bool scored = visible_width == width;
                    const bool pre_cropped = !full_surface && scored && width < surface_width;

                    TempTree tree;
                    auto request = request_for(tree);
                    request.dry_run = true;
                    const auto transient = tree.root / "transient-capture";
                    const auto reference_path = transient / "browser.png";
                    fs::create_directories(transient);

                    pulp::view::DesignIR ir;
                    ir.root.type = "frame";
                    ir.root.style.width = static_cast<float>(width);
                    ir.root.style.height = static_cast<float>(height);
                    ir.root.attributes["browser_device_scale_factor"] = std::to_string(scale);
                    if (has_frame) {
                        ir.root.attributes["browser_authored_frame_x"] = std::to_string(frame.x);
                        ir.root.attributes["browser_authored_frame_y"] = std::to_string(frame.y);
                        ir.root.attributes["browser_authored_frame_width"] =
                            std::to_string(frame.width);
                        ir.root.attributes["browser_authored_frame_height"] =
                            std::to_string(frame.height);
                    }

                    auto root = pulp::view::build_native_view_tree(ir, ir.asset_manifest);
                    REQUIRE(root);
                    const auto render =
                        pulp::view::render_to_png(*root, width, height, static_cast<float>(scale),
                                                  request.screenshot_backend);
                    const auto panel = id::decode_png_rgba(render.data(), render.size());
                    REQUIRE(panel.valid());

                    id::ImportPngImage reference;
                    reference.width = surface_width * scale;
                    reference.height = surface_height * scale;
                    reference.rgba.resize(reference.width * reference.height * 4, 255);
                    const int left = full_surface ? 0 : frame.x * scale;
                    const int top = full_surface ? 0 : frame.y * scale;
                    for (int row = 0; row < panel.height; ++row) {
                        const auto start = ((top + row) * reference.width + left) * 4;
                        std::copy_n(panel.rgba.begin() + row * panel.width * 4,
                                    visible_width * scale * 4, reference.rgba.begin() + start);
                    }
                    if (materialized) {
                        // Give the materialized plate a pixel outside the authored frame.
                        reference.rgba[0] = 255;
                        ir.root.attributes["materialized_visual_authority"] =
                            "browser:chrome+native-canvases";
                        pulp::view::IRNode plate;
                        plate.type = "image";
                        plate.attributes["materialized_role"] = "captured-paint-authority";
                        plate.attributes["asset_ref"] = "plate";
                        ir.root.children.push_back(std::move(plate));
                        ir.asset_manifest.assets.push_back({
                            .asset_id = "plate",
                            .local_path = reference_path.string(),
                            .mime = "image/png",
                        });
                        const auto canvas_path = transient / "canvas.png";
                        auto transparent = reference;
                        std::fill(transparent.rgba.begin(), transparent.rgba.end(), 0);
                        tree.write(canvas_path, id::encode_png_rgba(transparent));
                        ir.root.attributes["materialized_canvas_validation_asset"] = "canvas";
                        ir.asset_manifest.assets.push_back({
                            .asset_id = "canvas",
                            .local_path = canvas_path.string(),
                            .mime = "image/png",
                        });
                    }
                    tree.write(reference_path, id::encode_png_rgba(reference));

                    id::internal::BrowserImportCliOperations operations;
                    operations.import_html = [&](const id::BrowserHtmlImportRequest& capture,
                                                 std::string_view) {
                        ir.source = capture.source;
                        return id::BrowserHtmlCaptured{
                            .shape = "generic-html",
                            .design_ir = ir,
                            .capture_directory = transient,
                            .reference_png = reference_path,
                        };
                    };
                    bool validated = false;
                    operations.validate_capture = [&](const pulp::view::DesignIR& validation_ir,
                                                      const id::BrowserCaptureValidationOptions&
                                                          options) {
                        validated = true;
                        const auto input_width = pre_cropped ? width : surface_width;
                        const auto input_height = pre_cropped ? height : surface_height;
                        CHECK(id::read_png_dimensions(options.reference.string()) ==
                              std::make_pair(input_width * scale, input_height * scale));
                        CHECK((options.reference == reference_path) == !pre_cropped);
                        if (has_frame) {
                            CHECK(validation_ir.root.attributes.at("browser_authored_frame_x") ==
                                  std::to_string(pre_cropped ? 0 : frame.x));
                            CHECK(validation_ir.root.attributes.at("browser_authored_frame_y") ==
                                  std::to_string(pre_cropped ? 0 : frame.y));
                        }
                        const auto result =
                            id::validate_browser_capture_design_ir(validation_ir, options);
                        INFO(result.error);
                        INFO(result.registration_reason);
                        REQUIRE(result.valid);
                        CHECK(id::read_png_dimensions(options.rendered.string()) ==
                              std::make_pair(width * scale, height * scale));
                        CHECK(result.scored == scored);
                        if (scored) {
                            const auto pixels =
                                static_cast<std::uint64_t>(visible_width * height * scale * scale);
                            CHECK(result.total_pixels == pixels);
                            CHECK(result.diff_pixels == 0);
                        } else {
                            const auto size = [scale](int w, int h) {
                                return std::to_string(w * scale) + "x" + std::to_string(h * scale);
                            };
                            CHECK(result.registration_reason ==
                                  "never scored: the registered reference (" +
                                      size(visible_width, height) +
                                      ") is not the size of the render (" + size(width, height) +
                                      ")");
                            const auto bytes = tree.read(options.diff);
                            const auto diff = id::decode_png_rgba(
                                reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
                            REQUIRE(diff.valid());
                            REQUIRE(diff.width == width * scale);
                            REQUIRE(diff.height == height * scale);
                            const auto last_overlap =
                                ((diff.height - 1) * diff.width + visible_width * scale - 1) * 4;
                            CHECK(diff.rgba[0] == panel.rgba[0] / 3);
                            CHECK(diff.rgba[last_overlap] == panel.rgba[0] / 3);
                        }
                        return result;
                    };
                    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                                    const std::vector<fs::path>&, std::string*) {
                        FAIL("dry-run must not localize output assets");
                        return false;
                    };
                    const auto result = id::internal::run_browser_import_cli_with_operations(
                        request, "<html>", operations);
                    CHECK(std::holds_alternative<id::BrowserCapturedImport>(result));
                    CHECK(validated);
                }
            }
        }
    }
}

TEST_CASE("browser CLI reads the materialized document only for the imports that publish it",
          "[import-design][browser-capture][cli-adapter]") {
    struct Case {
        bool materialized_runtime_emit;
        bool materialized_canvas_composition;
        bool captured;
    };
    // Plain --emit ir-json keeps the skipped read; the runtime emit and the
    // JSX/Claude --materialized-canvas-composition lane both need the sidecar.
    for (const auto& expected : {Case{false, false, false}, Case{true, false, true},
                                 Case{false, true, true}, Case{true, true, true}}) {
        TempTree tree;
        auto request = request_for(tree);
        request.materialized_runtime_emit = expected.materialized_runtime_emit;
        request.materialized_canvas_composition = expected.materialized_canvas_composition;

        std::optional<bool> captured;
        id::internal::BrowserImportCliOperations operations;
        operations.import_html = [&](const id::BrowserHtmlImportRequest& capture_request,
                                     std::string_view) {
            captured = capture_request.capture_materialized_document;
            return id::BrowserHtmlImportResult{};
        };
        operations.validate_capture = [](const pulp::view::DesignIR&,
                                         const id::BrowserCaptureValidationOptions&) {
            return id::BrowserCaptureValidationResult{};
        };
        operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                        const std::vector<fs::path>&,
                                        std::string*) { return true; };

        id::internal::run_browser_import_cli_with_operations(request, "<html>", operations);
        INFO("runtime emit " << expected.materialized_runtime_emit << ", canvas composition "
                             << expected.materialized_canvas_composition);
        REQUIRE(captured.has_value());
        CHECK(*captured == expected.captured);
    }
}

TEST_CASE("required canvas ink rejects non-browser dispatch",
          "[import-design][browser-capture][cli-adapter]") {
    TempTree tree;
    auto request = request_for(tree);
    request.require_canvas_ink = true;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html = [](const id::BrowserHtmlImportRequest&, std::string_view) {
        return id::BrowserHtmlImportResult{};
    };
    operations.validate_capture = [](const pulp::view::DesignIR&,
                                     const id::BrowserCaptureValidationOptions&) {
        FAIL("non-browser input must not validate");
        return id::BrowserCaptureValidationResult{};
    };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) {
        FAIL("non-browser input must not localize");
        return false;
    };

    const auto result =
        id::internal::run_browser_import_cli_with_operations(request, "not html", operations);
    const auto* failure = std::get_if<id::BrowserImportFailure>(&result);
    REQUIRE(failure);
    CHECK(failure->exit_code == 2);
}

TEST_CASE("authored-frame CLI policy rejects every incompatible route",
          "[import-design][browser-capture][cli-adapter]") {
    using id::validate_browser_import_cli_options;

    CHECK(validate_browser_import_cli_options(
              true, true, false, false, false, false, false, false) == 2);
    CHECK(validate_browser_import_cli_options(
              true, false, true, false, false, false, false, false) == 2);
    CHECK(validate_browser_import_cli_options(
              true, false, false, true, false, false, false, false) == 2);
    CHECK(validate_browser_import_cli_options(
              true, false, false, false, true, false, false, false) == 2);
    CHECK(validate_browser_import_cli_options(
              true, false, false, false, false, true, false, false) == 2);
    CHECK(validate_browser_import_cli_options(
              false, false, false, false, false, false, true, true) == 2);
    CHECK(validate_browser_import_cli_options(false, false, false, false, false, false, false,
                                              false, true) == 2);
    CHECK_FALSE(validate_browser_import_cli_options(false, false, false, false, false, false, false,
                                                    true, true));
    CHECK(validate_browser_import_cli_options(false, false, false, true, false, false, false, true,
                                              true) == 2);
    CHECK(validate_browser_import_cli_options(false, false, false, false, true, false, false, true,
                                              true) == 2);
    CHECK(validate_browser_import_cli_options(false, false, false, false, false, true, false, true,
                                              true) == 2);
    CHECK_FALSE(validate_browser_import_cli_options(
        true, false, false, false, false, false, false, false));

    using id::validate_fit_authored_frame_source_cli;
    CHECK_FALSE(validate_fit_authored_frame_source_cli(true, "html"));
    CHECK_FALSE(validate_fit_authored_frame_source_cli(true, "claude"));
    CHECK_FALSE(validate_fit_authored_frame_source_cli(true, "stitch"));
    CHECK_FALSE(validate_fit_authored_frame_source_cli(false, "figma"));
    CHECK(validate_fit_authored_frame_source_cli(true, "figma") == 2);
}

TEST_CASE("browser CLI forwards a plan and rejects non-browser input",
          "[import-design][browser-capture][cli-adapter]") {
    TempTree tree;
    auto request = request_for(tree);
    std::optional<fs::path> observed;
    std::optional<int> observed_width;
    bool observed_fit_authored_frame = false;
    bool observed_materialized_canvas_composition = false;
    bool observed_require_canvas_ink = false;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            observed = capture_request.browser_interactions;
            observed_width = capture_request.pinned_width;
            observed_fit_authored_frame =
                capture_request.fit_authored_frame;
            observed_materialized_canvas_composition =
                capture_request.materialized_canvas_composition;
            observed_require_canvas_ink = capture_request.require_canvas_ink;
            return id::BrowserHtmlNotApplicable{};
        };
    operations.validate_capture =
        [](const pulp::view::DesignIR&,
           const id::BrowserCaptureValidationOptions&) {
            FAIL("non-browser input must not validate");
            return id::BrowserCaptureValidationResult{};
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) {
        FAIL("non-browser input must not localize");
        return false;
    };

    SECTION("forwards an interaction plan and pinned width") {
        request.browser_interactions = tree.root / "interactions.json";
        request.pinned_width = 1440;

        const auto result =
            id::internal::run_browser_import_cli_with_operations(
                request, "not html", operations);
        const auto* failure =
            std::get_if<id::BrowserImportFailure>(&result);
        REQUIRE(failure);
        CHECK(failure->exit_code == 2);
        REQUIRE(observed);
        CHECK(observed_width == 1440);
        CHECK(*observed == *request.browser_interactions);
        CHECK_FALSE(observed_fit_authored_frame);
    }

    SECTION("forwards authored-frame fitting") {
        request.fit_authored_frame = true;

        const auto result =
            id::internal::run_browser_import_cli_with_operations(
                request, "not html", operations);
        const auto* failure =
            std::get_if<id::BrowserImportFailure>(&result);
        REQUIRE(failure);
        CHECK(failure->exit_code == 2);
        CHECK_FALSE(observed);
        CHECK_FALSE(observed_width);
        CHECK(observed_fit_authored_frame);
    }

    SECTION("forwards opt-in canvas ink requirement") {
        request.materialized_canvas_composition = true;
        request.require_canvas_ink = true;
        request.browser_interactions = tree.root / "interactions.json";

        const auto result =
            id::internal::run_browser_import_cli_with_operations(request, "not html", operations);
        const auto* failure = std::get_if<id::BrowserImportFailure>(&result);
        REQUIRE(failure);
        CHECK(failure->exit_code == 2);
        CHECK(observed_materialized_canvas_composition);
        CHECK(observed_require_canvas_ink);
    }
}

TEST_CASE("browser-only capture policy cannot select the offline parser",
          "[import-design][browser-capture][cli-adapter]") {
    TempTree tree;
    auto request = request_for(tree);
    request.offline = true;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [](const id::BrowserHtmlImportRequest&, std::string_view) {
            return id::BrowserHtmlLegacyFallback{"generic-html"};
        };
    operations.validate_capture =
        [](const pulp::view::DesignIR&,
           const id::BrowserCaptureValidationOptions&) {
            FAIL("offline input must not validate");
            return id::BrowserCaptureValidationResult{};
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) {
        FAIL("offline input must not localize");
        return false;
    };

    SECTION("rejects browser interactions") {
        request.browser_interactions = tree.root / "interactions.json";

        const auto result =
            id::internal::run_browser_import_cli_with_operations(
                request, "<html>", operations);
        const auto* failure =
            std::get_if<id::BrowserImportFailure>(&result);
        REQUIRE(failure);
        CHECK(failure->exit_code == 2);
    }

    SECTION("rejects authored-frame fitting") {
        request.fit_authored_frame = true;

        const auto result =
            id::internal::run_browser_import_cli_with_operations(
                request, "<html>", operations);
        const auto* failure =
            std::get_if<id::BrowserImportFailure>(&result);
        REQUIRE(failure);
        CHECK(failure->exit_code == 2);
    }
}

TEST_CASE("browser import session preserves non-capture result policy",
          "[import-design][browser-capture][session]") {
    std::ostringstream diagnostics;

    SECTION("source-parsed imports pass through publication") {
        auto session =
            require_live_session(id::BrowserImportNotApplicable{});
        CHECK_FALSE(session.has_capture());
        CHECK(session.preparation_policy().runs_source_analysis());
        CHECK_FALSE(session.take_capture_adoption());

        const fs::path destination = "ui.js";
        const auto staged =
            session.stage_primary_output(destination, diagnostics);
        REQUIRE(staged);
        CHECK(*staged == destination);
        CHECK(session.publish(diagnostics));
        CHECK(diagnostics.str().empty());
    }

    SECTION("failures retain their adapter exit code") {
        auto normalized =
            id::internal::make_browser_import_session(
                id::BrowserImportFailure{7});
        const auto* failure =
            std::get_if<id::BrowserImportFailure>(&normalized);
        REQUIRE(failure);
        CHECK(failure->exit_code == 7);
    }
}

TEST_CASE("browser CLI adapter fails before localization when validation fails",
          "[import-design][browser-capture][cli-adapter]") {
    TempTree tree;
    auto request = request_for(tree);
    int localization_calls = 0;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [](const pulp::view::DesignIR&,
           const id::BrowserCaptureValidationOptions&) {
            id::BrowserCaptureValidationResult result;
            result.error = "fixture validation failure";
            return result;
        };
    operations.localize_assets = [&](pulp::view::DesignIR&, const std::string&,
                                     const std::vector<fs::path>&, std::string*) {
        ++localization_calls;
        return true;
    };

    const auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    const auto* failure = std::get_if<id::BrowserImportFailure>(&result);
    REQUIRE(failure);
    CHECK(failure->exit_code == 1);
    CHECK(localization_calls == 0);
}

TEST_CASE("browser CLI refuses unsupported gradient repeat before publication",
          "[import-design][browser-capture][cli-adapter][background-repeat]") {
    TempTree tree;
    auto request = request_for(tree);
    request.validate = true;
    std::string validation_error;
    int localization_calls = 0;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            auto captured = captured_import(capture_request, tree);
            auto* html = std::get_if<id::BrowserHtmlCaptured>(&captured);
            REQUIRE(html != nullptr);
            html->design_ir.root.attributes[
                "native_nodes_element_capture_fallback"] = "1";
            html->design_ir.root.attributes[
                "native_nodes_unpainted_area_fraction"] = "0.125";
            pulp::view::IRNode fallback;
            fallback.attributes["capture_fallback_reason"] = "background-repeat";
            fallback.attributes["capture_fallback_detail"] = "round no-repeat";
            html->design_ir.root.children.push_back(std::move(fallback));
            return captured;
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR& ir,
            const id::BrowserCaptureValidationOptions& options) {
            const auto result = id::validate_browser_capture_design_ir(ir, options);
            validation_error = result.error;
            return result;
        };
    operations.localize_assets = [&](pulp::view::DesignIR&, const std::string&,
                                     const std::vector<fs::path>&, std::string*) {
        ++localization_calls;
        return true;
    };

    const auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    const auto* failure = std::get_if<id::BrowserImportFailure>(&result);
    REQUIRE(failure);
    CHECK(failure->exit_code == 1);
    CHECK(localization_calls == 0);
    CHECK(validation_error.find("background-repeat") != std::string::npos);
    CHECK(validation_error.find("round no-repeat") != std::string::npos);
    // Validation rejects before any primary or optional render/diff evidence
    // can become publishable output.
    CHECK_FALSE(fs::exists(request.output_file));
    CHECK_FALSE(fs::exists(
        request.output_file.parent_path() / "ui-claude-design-render.png"));
    CHECK_FALSE(fs::exists(
        request.output_file.parent_path() / "ui-claude-design-diff.png"));
}

TEST_CASE("browser CLI validates canonical assets through an aliased capture directory",
          "[import-design][browser-capture][cli-adapter][capture-base-alias]") {
    TempTree tree;
    auto request = request_for(tree);
    request.dry_run = true;
    request.fail_below_percent = 99.0f;
    const auto capture = tree.root / "transient-capture";
    fs::create_directories(capture);
    const auto alias = tree.root / "capture-alias";
    std::error_code ec;
    fs::create_directory_symlink(capture, alias, ec);
    if (ec)
        SKIP("directory symlinks unavailable: " << ec.message());

    id::ImportPngImage pixels;
    pixels.width = pixels.height = 64;
    pixels.rgba.resize(64 * 64 * 4, 255); // A missing image cannot match this white plate.
    const auto reference = fs::canonical(capture) / "browser.png";
    tree.write(reference, id::encode_png_rgba(pixels));
    auto asset_path = reference;
    bool should_pass = true;
    SECTION("canonical capture asset renders through its directory alias") {}
    SECTION("an outside absolute asset remains refused") {
        asset_path = fs::canonical(tree.root) / "outside.png";
        tree.write(asset_path, id::encode_png_rgba(pixels));
        should_pass = false;
    }
    SECTION("a contained symlink to an outside asset remains refused") {
        const auto outside = fs::canonical(tree.root) / "outside.png";
        tree.write(outside, id::encode_png_rgba(pixels));
        asset_path = fs::canonical(capture) / "escape.png";
        fs::create_symlink(outside, asset_path);
        should_pass = false;
    }

    id::internal::BrowserImportCliOperations operations;
    operations.import_html = [&](const id::BrowserHtmlImportRequest&, std::string_view) {
        pulp::view::DesignIR ir;
        ir.root.type = "image";
        ir.root.style.width = ir.root.style.height = 32.0f;
        ir.root.attributes["asset_ref"] = "reference:browser-static";
        ir.asset_manifest.assets.push_back({
            .asset_id = "reference:browser-static",
            .original_uri = "pulp-capture:///browser.png",
            .local_path = asset_path.string(),
            .mime = "image/png",
            .width = 64,
            .height = 64,
        });
        return id::BrowserHtmlImportResult{id::BrowserHtmlCaptured{
            "generic-html", std::move(ir), alias, {}, reference, {}, {}, {}}};
    };
    int validation_calls = 0;
    operations.validate_capture = [&](const pulp::view::DesignIR& ir,
                                      const id::BrowserCaptureValidationOptions& options) {
        ++validation_calls;
        const auto result = id::validate_browser_capture_design_ir(ir, options);
        INFO(result.error);
        REQUIRE(result.valid);
        REQUIRE(result.scored);
        CHECK(result.passes == should_pass);
        if (should_pass)
            CHECK(result.diff_pixels == 0);
        return result;
    };
    auto session = require_live_session(
        id::internal::run_browser_import_cli_with_operations(request, "<html>", operations));
    CHECK(session.has_capture());
    CHECK(validation_calls == 1);
}

TEST_CASE("browser validation is required with and without --validate",
          "[import-design][browser-capture][cli-adapter][validation-contract]") {
    TempTree tree;
    auto request = request_for(tree);
    bool publish_convenience_artifacts = false;
    SECTION("no flag retains proof only in durable capture evidence") {
        request.validate = false;
    }
    SECTION("--validate also publishes render and diff beside output") {
        request.validate = true;
        publish_convenience_artifacts = true;
    }

    int validation_calls = 0;
    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            ++validation_calls;
            tree.write(options.rendered, "render");
            tree.write(options.diff, "diff");
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = true;
            result.similarity = 1.0f;
            result.total_pixels = 1;
            return result;
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) { return true; };

    auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    auto session = require_live_session(std::move(result));
    REQUIRE(session.take_capture_adoption());
    CHECK(validation_calls == 1);

    std::ostringstream diagnostics;
    const auto staged_primary =
        session.stage_primary_output(request.output_file, diagnostics);
    REQUIRE(staged_primary);
    tree.write(*staged_primary, "primary");
    REQUIRE(session.publish(diagnostics));
    CHECK(diagnostics.str().empty());

    const auto durable =
        request.output_file.parent_path() / "ui-browser-capture";
    CHECK(tree.read(
              durable / "validation-proof/render/render.png") ==
          "render");
    CHECK(tree.read(
              durable / "validation-proof/diff/diff.png") ==
          "diff");
    const auto published_render =
        request.output_file.parent_path() /
        "ui-claude-design-render.png";
    const auto published_diff =
        request.output_file.parent_path() /
        "ui-claude-design-diff.png";
    CHECK(fs::exists(published_render) ==
          publish_convenience_artifacts);
    CHECK(fs::exists(published_diff) ==
          publish_convenience_artifacts);
}

TEST_CASE("browser CLI adapter stages proof and commits evidence once",
          "[import-design][browser-capture][cli-adapter][transaction]") {
    TempTree tree;
    auto request = request_for(tree);
    request.diff_output = (tree.root / "elsewhere/capture.json").string();
    std::vector<std::string> order;
    id::BrowserCaptureValidationOptions observed;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            order.push_back("validate");
            observed = options;
            tree.write(options.rendered, "render");
            tree.write(options.diff, "diff");
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = true;
            result.similarity = 1.0f;
            result.total_pixels = 1;
            return result;
        };
    operations.localize_assets = [&](pulp::view::DesignIR& ir, const std::string& output,
                                     const std::vector<fs::path>&, std::string*) {
        order.push_back("localize");
        const auto staged_output = fs::path(output);
        CHECK(staged_output.parent_path() == tree.root / "transient-capture/localized-output");
        tree.write(staged_output.parent_path() / "assets/reference.png", "localized-pixels");
        pulp::view::IRAssetRef asset;
        asset.asset_id = "reference";
        asset.local_path = "assets/reference.png";
        ir.asset_manifest.assets.push_back(std::move(asset));
        return true;
    };

    auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    auto session = require_live_session(std::move(result));
    REQUIRE(session.has_capture());
    CHECK(session.preparation_policy().is_captured_frame());
    auto adoption = session.take_capture_adoption();
    REQUIRE(adoption);
    CHECK(adoption->render_width == 640);
    CHECK(adoption->render_height == 960);
    CHECK(adoption->design_ir.root.name == "Captured");
    CHECK_FALSE(session.take_capture_adoption());
    REQUIRE(order == std::vector<std::string>{"validate", "localize"});

    const auto transient = tree.root / "transient-capture";
    const auto staging = transient / "validation-proof";
    CHECK(observed.rendered == staging / "render/render.png");
    CHECK(observed.diff == staging / "diff/diff.png");
    CHECK(observed.rendered.parent_path() != fs::current_path());
    CHECK(fs::file_size(transient / "capture.json") == 2);

    const auto durable =
        request.output_file.parent_path() / "ui-browser-capture";
    const auto published_render =
        request.output_file.parent_path() / "ui-claude-design-render.png";
    const auto published_diff = fs::path(request.diff_output);
    const auto published_asset =
        request.output_file.parent_path() / "assets/reference.png";
    CHECK_FALSE(fs::exists(durable));
    CHECK_FALSE(fs::exists(published_render));
    CHECK_FALSE(fs::exists(published_diff));
    CHECK_FALSE(fs::exists(published_asset));
    std::ostringstream diagnostics;
    tree.write(request.output_file, "old-primary");
    const auto staged_primary =
        session.stage_primary_output(request.output_file, diagnostics);
    REQUIRE(staged_primary);
    tree.write(*staged_primary, "new-primary");
    CHECK(tree.read(request.output_file) == "old-primary");
    REQUIRE(session.publish(diagnostics));
    CHECK(diagnostics.str().empty());
    CHECK(fs::exists(
        durable / "validation-proof/render/render.png"));
    CHECK(fs::exists(durable / "validation-proof/diff/diff.png"));
    CHECK(fs::exists(published_render));
    CHECK(fs::exists(published_diff));
    CHECK(tree.read(published_asset) == "localized-pixels");
    CHECK(tree.read(request.output_file) == "new-primary");

    fs::remove_all(transient);
    CHECK(session.publish(diagnostics));

    // A fresh import to the same output must accept its own identical
    // localized asset and replace the owned capture generation.
    order.clear();
    auto rerun =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    auto rerun_session = require_live_session(std::move(rerun));
    REQUIRE(rerun_session.take_capture_adoption());
    const auto rerun_primary =
        rerun_session.stage_primary_output(
            request.output_file, diagnostics);
    REQUIRE(rerun_primary);
    tree.write(*rerun_primary, "rerun-primary");
    REQUIRE(rerun_session.publish(diagnostics));
    CHECK(tree.read(request.output_file) == "rerun-primary");
    CHECK(tree.read(published_asset) == "localized-pixels");
}

TEST_CASE("browser CLI adapter attributes every lane stage in import-timings.json",
          "[import-design][browser-capture][cli-adapter][timing]") {
    TempTree tree;
    auto request = request_for(tree);
    request.validate = true;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html = [&](const id::BrowserHtmlImportRequest& capture_request,
                                 std::string_view) {
        auto result = captured_import(capture_request, tree);
        auto& captured = std::get<id::BrowserHtmlCaptured>(result);
        // The capture subprocess spent 1000ms; its script accounted for
        // 900ms of it in two phases, one of them entered twice.
        tree.write(captured.capture_directory / "capture.json", R"({
              "provenance": {
                "timings": {
                  "schema": "pulp-browser-capture-timings-v1",
                  "total_ms": 900,
                  "phases": {"browser-launch": 300, "page-settle": 600},
                  "steps": {"Page.captureScreenshot": {"count": 3, "ms": 120}}
                }
              }
            })");
        captured.timings = {{"html-staging", 20.0, {}},
                            {"browser-discovery", 400.0, {}},
                            {"browser-capture", 1000.0, {}},
                            {"capture-lowering", 80.0, {}}};
        return result;
    };
    operations.validate_capture = [&](const pulp::view::DesignIR&,
                                      const id::BrowserCaptureValidationOptions& options) {
        tree.write(options.rendered, "render");
        tree.write(options.diff, "diff");
        id::BrowserCaptureValidationResult result;
        result.valid = true;
        result.passes = true;
        result.scored = true;
        result.similarity = 1.0f;
        result.total_pixels = 1;
        result.stages = {{"render", 250.0, {}}, {"diff", 50.0, {}}};
        return result;
    };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) { return true; };

    auto session = require_live_session(
        id::internal::run_browser_import_cli_with_operations(request, "<html>", operations));
    REQUIRE(session.take_capture_adoption());

    const auto timings_path = tree.root / "transient-capture/import-timings.json";
    REQUIRE(fs::exists(timings_path));
    const auto document = choc::json::parse(tree.read(timings_path));
    CHECK(document["schema"].toString() == "pulp-browser-import-timings-v1");

    const auto stages = document["stages"];
    std::vector<std::string> names;
    double sum = 0.0;
    for (uint32_t i = 0; i < stages.size(); ++i) {
        names.push_back(stages[i]["name"].toString());
        sum += stages[i]["ms"].get<double>();
    }
    CHECK(names == std::vector<std::string>{"html-staging", "browser-discovery", "browser-capture",
                                            "capture-lowering", "publication-preflight",
                                            "validation", "asset-localization"});
    // Stages are contiguous laps, so they add up to the lane total exactly.
    CHECK(sum == Catch::Approx(document["total_ms"].get<double>()).margin(0.5));

    // The script's phases describe the capture stage, and the subprocess time
    // they do not cover is named instead of disappearing.
    const auto capture = stages[2]["parts"];
    REQUIRE(capture.size() == 3);
    CHECK(capture[0]["name"].toString() == "browser-launch");
    CHECK(capture[0]["ms"].get<double>() == 300.0);
    CHECK(capture[1]["name"].toString() == "page-settle");
    CHECK(capture[1]["ms"].get<double>() == 600.0);
    CHECK(capture[2]["name"].toString() == "process-overhead");
    CHECK(capture[2]["ms"].get<double>() == 100.0);

    const auto validation = stages[5]["parts"];
    REQUIRE(validation.size() == 2);
    CHECK(validation[0]["name"].toString() == "render");
    CHECK(validation[1]["name"].toString() == "diff");

    CHECK(document["capture_steps"]["Page.captureScreenshot"]["count"].get<int>() == 3);

    // Published with the rest of the capture evidence.
    std::ostringstream diagnostics;
    REQUIRE(session.publish(diagnostics));
    CHECK(fs::exists(request.output_file.parent_path() / "ui-browser-capture/import-timings.json"));
}

TEST_CASE("browser lane clock laps are contiguous", "[import-design][browser-capture][timing]") {
    using Clock = id::BrowserLaneClock::Clock;
    id::BrowserLaneClock clock;
    const auto boundary = Clock::now() + std::chrono::milliseconds(30);
    clock.lap("first", boundary);
    // A boundary in the past cannot produce a negative stage.
    clock.lap("second", boundary - std::chrono::milliseconds(10));
    clock.lap("third", boundary + std::chrono::milliseconds(5));
    const auto& stages = clock.stages();
    REQUIRE(stages.size() == 3);
    CHECK(stages[0].elapsed_ms >= 30.0);
    CHECK(stages[1].elapsed_ms == 0.0);
    CHECK(stages[2].elapsed_ms == Catch::Approx(5.0).margin(0.01));
    CHECK(id::format_browser_lane_timing_line(stages).rfind("Browser lane timing: ", 0) == 0);
}

TEST_CASE("browser CLI adapter rejects unowned evidence before localization",
          "[import-design][browser-capture][cli-adapter][transaction]") {
    TempTree tree;
    auto request = request_for(tree);
    const auto durable =
        request.output_file.parent_path() / "ui-browser-capture";
    tree.write(durable / "someones-file.txt", "unowned");

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            tree.write(options.rendered, "render");
            tree.write(options.diff, "diff");
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = true;
            return result;
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) {
        FAIL("unowned evidence must fail before asset localization");
        return false;
    };

    const auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    const auto* failure = std::get_if<id::BrowserImportFailure>(&result);
    REQUIRE(failure);
    CHECK(failure->exit_code == 2);
    CHECK(tree.read(durable / "someones-file.txt") == "unowned");
}

TEST_CASE("browser CLI adapter validates dry-run fail-below in transient state",
          "[import-design][browser-capture][cli-adapter][dry-run]") {
    TempTree tree;
    auto request = request_for(tree);
    request.dry_run = true;
    request.fail_below_percent = 90.0f;
    int validation_calls = 0;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            ++validation_calls;
            CHECK(options.rendered.parent_path() ==
                  tree.root /
                      "transient-capture/validation-proof/render");
            CHECK(options.fail_below_percent == 90.0f);
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = false;
            result.similarity = 0.5f;
            result.diff_pixels = 1;
            result.total_pixels = 1;
            return result;
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) {
        FAIL("dry-run must not localize output assets");
        return false;
    };

    auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    auto* captured = std::get_if<id::BrowserCapturedImport>(&result);
    REQUIRE(captured);
    CHECK(validation_calls == 1);
    CHECK(captured->similarity_failed());
    std::string error;
    CHECK(captured->commit_evidence(error));
}

TEST_CASE("browser CLI adapter separates same-basename proof staging",
          "[import-design][browser-capture][cli-adapter][transaction]") {
    TempTree tree;
    auto request = request_for(tree);
    const auto shared_name = "ui-claude-design-render.png";
    request.diff_output = (tree.root / "elsewhere" / shared_name).string();

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            CHECK(options.rendered.filename() == "render.png");
            CHECK(options.diff.filename() == "diff.png");
            CHECK(options.rendered != options.diff);
            tree.write(options.rendered, "render-bytes");
            tree.write(options.diff, "diff-bytes");
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = true;
            return result;
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) { return true; };

    auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    auto* captured = std::get_if<id::BrowserCapturedImport>(&result);
    REQUIRE(captured);
    std::string error;
    REQUIRE(captured->commit_evidence(error));
    CHECK(tree.read(request.output_file.parent_path() / shared_name) ==
          "render-bytes");
    CHECK(tree.read(request.diff_output) == "diff-bytes");
}

TEST_CASE("browser CLI adapter rejects proof publication collisions",
          "[import-design][browser-capture][cli-adapter][transaction]") {
    TempTree tree;
    auto request = request_for(tree);
    int validation_calls = 0;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions&) {
            ++validation_calls;
            return id::BrowserCaptureValidationResult{};
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) {
        FAIL("colliding destinations must fail before localization");
        return false;
    };

    const auto render_destination =
        request.output_file.parent_path() / "ui-claude-design-render.png";
    const auto durable =
        request.output_file.parent_path() / "ui-browser-capture";

    SECTION("explicit diff cannot overwrite primary output") {
        request.diff_output = request.output_file.string();
    }
    SECTION("explicit diff cannot overwrite a reserved C++ header") {
        const auto header =
            request.output_file.parent_path() / "imported_ui.hpp";
        request.reserved_output_paths.push_back(header);
        request.diff_output = header.string();
    }
    SECTION("explicit diff cannot overwrite source input") {
        request.diff_output = request.input_file.string();
    }
    SECTION("explicit diff cannot overwrite interaction plan") {
        request.browser_interactions =
            tree.root / "interaction-plan.json";
        request.diff_output =
            request.browser_interactions->string();
    }
    SECTION("explicit diff cannot overwrite explicit reference") {
        request.reference_image =
            (tree.root / "reference.png").string();
        request.diff_output = request.reference_image;
    }
    SECTION("explicit diff cannot alias the render target") {
        request.diff_output = render_destination.string();
    }
    SECTION("explicit diff cannot land inside durable evidence") {
        request.diff_output = (durable / "proof.png").string();
    }
    SECTION("durable evidence cannot contain a reserved sidecar") {
        request.reserved_output_paths.push_back(durable / "tokens.json");
    }
    SECTION("canonical-equivalent aliases are collisions") {
        fs::create_directories(request.output_file.parent_path());
        const auto alias = tree.root / "output-alias";
        std::error_code ec;
        fs::create_directory_symlink(
            request.output_file.parent_path(), alias, ec);
        REQUIRE_FALSE(ec);
        request.diff_output =
            (alias / render_destination.filename()).string();
    }
#if defined(__APPLE__) || defined(_WIN32)
    SECTION("nonexistent mixed-case output aliases are collisions") {
        request.diff_output = (request.output_file.parent_path() / "UI.JS").string();
    }
    SECTION("nonexistent mixed-case durable aliases are contained") {
        request.diff_output =
            (request.output_file.parent_path() / "UI-BROWSER-CAPTURE/proof.png").string();
    }
    SECTION("nonexistent mixed-case interaction aliases are collisions") {
        request.browser_interactions =
            request.output_file.parent_path() / "Interaction-Plan.JSON";
        request.diff_output =
            (request.output_file.parent_path() / "interaction-plan.json").string();
    }
#endif

    const auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    const auto* failure = std::get_if<id::BrowserImportFailure>(&result);
    REQUIRE(failure);
    CHECK(failure->exit_code == 2);
    CHECK(validation_calls == 0);
    CHECK_FALSE(fs::exists(request.output_file));
}

TEST_CASE("browser CLI adapter protects localized assets from publication",
          "[import-design][browser-capture][cli-adapter][transaction]") {
    TempTree tree;
    auto request = request_for(tree);
    request.diff_output =
        (request.output_file.parent_path() / "assets/capture.png").string();

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            tree.write(options.rendered, "render");
            tree.write(options.diff, "diff");
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = true;
            return result;
        };
    operations.localize_assets = [](pulp::view::DesignIR& ir, const std::string&,
                                    const std::vector<fs::path>&, std::string*) {
        pulp::view::IRAssetRef asset;
        asset.asset_id = "capture";
        asset.local_path = "assets/capture.png";
        ir.asset_manifest.assets.push_back(std::move(asset));
        return true;
    };

    const auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    const auto* failure = std::get_if<id::BrowserImportFailure>(&result);
    REQUIRE(failure);
    CHECK(failure->exit_code == 2);
    CHECK_FALSE(fs::exists(request.diff_output));
}

TEST_CASE("evidence commit rechecks filesystem aliases",
          "[import-design][browser-capture][cli-adapter][transaction]") {
    TempTree tree;
    auto request = request_for(tree);
    request.diff_output = (tree.root / "proof/diff.png").string();

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            tree.write(options.rendered, "render");
            tree.write(options.diff, "diff");
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = true;
            return result;
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) { return true; };

    auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    auto session = require_live_session(std::move(result));
    REQUIRE(session.has_capture());
    tree.write(request.output_file, "primary-output");
    fs::create_directories(fs::path(request.diff_output).parent_path());
    fs::create_hard_link(request.output_file, request.diff_output);

    std::ostringstream diagnostics;
    CHECK_FALSE(session.publish(diagnostics));
    CHECK(diagnostics.str().find("Error: ") == 0);
    CHECK(diagnostics.str().find("aliases a protected path") !=
          std::string::npos);
    CHECK(tree.read(request.output_file) == "primary-output");
}

TEST_CASE("evidence commit rechecks aliases against the interaction plan",
          "[import-design][browser-capture][cli-adapter][transaction][security]") {
    TempTree tree;
    auto request = request_for(tree);
    request.browser_interactions =
        tree.root / "interaction-plan.json";
    request.diff_output = (tree.root / "proof/diff.png").string();
    tree.write(*request.browser_interactions, "interaction-plan");

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            tree.write(options.rendered, "render");
            tree.write(options.diff, "diff");
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = true;
            return result;
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) { return true; };

    auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    auto session = require_live_session(std::move(result));
    REQUIRE(session.has_capture());
    fs::create_directories(fs::path(request.diff_output).parent_path());
    fs::create_hard_link(
        *request.browser_interactions, request.diff_output);

    std::ostringstream diagnostics;
    CHECK_FALSE(session.publish(diagnostics));
    CHECK(diagnostics.str().find("aliases a protected path") !=
          std::string::npos);
    CHECK(tree.read(*request.browser_interactions) == "interaction-plan");
}

TEST_CASE("browser primary output cannot replace the interaction plan",
          "[import-design][browser-capture][cli-adapter][transaction][security]") {
    TempTree tree;
    auto request = request_for(tree);
    request.browser_interactions =
        tree.root / "interaction-plan.json";
    request.output_file = *request.browser_interactions;
    tree.write(*request.browser_interactions, "interaction-plan");
    bool capture_called = false;

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest&, std::string_view) {
            capture_called = true;
            return id::BrowserHtmlImportResult{};
        };
    operations.validate_capture =
        [](const pulp::view::DesignIR&,
           const id::BrowserCaptureValidationOptions&) {
            FAIL("colliding primary output must not validate");
            return id::BrowserCaptureValidationResult{};
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) {
        FAIL("colliding primary output must not localize");
        return false;
    };

    const auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    const auto* failure = std::get_if<id::BrowserImportFailure>(&result);
    REQUIRE(failure);
    CHECK(failure->exit_code == 2);
    CHECK_FALSE(capture_called);
    CHECK(tree.read(*request.browser_interactions) == "interaction-plan");
}

TEST_CASE("late evidence failure restores primary, tokens, and required assets",
          "[import-design][browser-capture][cli-adapter][transaction]") {
    TempTree tree;
    auto request = request_for(tree);
    const auto w3c_tokens =
        request.output_file.parent_path() / "design-tokens.json";
    request.reserved_output_paths.push_back(w3c_tokens);
    tree.write(request.output_file, "old-primary");
    tree.write(w3c_tokens, "old-tokens");

    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            tree.write(options.rendered, "render");
            tree.write(options.diff, "diff");
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = true;
            return result;
        };
    operations.localize_assets = [&](pulp::view::DesignIR& ir, const std::string& output,
                                     const std::vector<fs::path>&, std::string*) {
        const auto asset = fs::path(output).parent_path() / "assets/reference.png";
        tree.write(asset, "new-asset");
        pulp::view::IRAssetRef reference;
        reference.asset_id = "reference";
        reference.local_path = "assets/reference.png";
        ir.asset_manifest.assets.push_back(std::move(reference));
        return true;
    };

    auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    auto session = require_live_session(std::move(result));
    REQUIRE(session.has_capture());
    std::ostringstream diagnostics;
    const auto staged_tokens =
        session.stage_primary_output(w3c_tokens, diagnostics);
    const auto staged_primary =
        session.stage_primary_output(request.output_file, diagnostics);
    REQUIRE(staged_tokens);
    REQUIRE(staged_primary);
    CHECK(*staged_tokens != w3c_tokens);
    CHECK(*staged_primary != request.output_file);
    tree.write(*staged_tokens, "new-tokens");
    tree.write(*staged_primary, "new-primary");
    CHECK(tree.read(w3c_tokens) == "old-tokens");
    CHECK(tree.read(request.output_file) == "old-primary");

    const auto durable =
        request.output_file.parent_path() / "ui-browser-capture";
    tree.write(durable / "unowned.txt", "race");
    REQUIRE_FALSE(session.publish(diagnostics));
    CHECK(diagnostics.str().find("unowned capture directory") !=
          std::string::npos);
    CHECK(tree.read(request.output_file) == "old-primary");
    CHECK(tree.read(w3c_tokens) == "old-tokens");
    CHECK_FALSE(fs::exists(
        request.output_file.parent_path() / "assets/reference.png"));
    CHECK(tree.read(durable / "unowned.txt") == "race");

    std::error_code cleanup_error;
    fs::remove_all(durable, cleanup_error);
    REQUIRE_FALSE(cleanup_error);
    diagnostics.str({});
    diagnostics.clear();

    REQUIRE(session.publish(diagnostics));
    CHECK(tree.read(request.output_file) == "new-primary");
    CHECK(tree.read(w3c_tokens) == "new-tokens");
    CHECK(tree.read(
        request.output_file.parent_path() / "assets/reference.png")
          == "new-asset");
}

TEST_CASE("browser output transaction rejects non-file primary destinations",
          "[import-design][browser-capture][transaction]") {
    TempTree tree;
    auto request = request_for(tree);
    fs::create_directories(request.output_file);
    id::internal::BrowserImportCliOperations operations;
    operations.import_html =
        [&](const id::BrowserHtmlImportRequest& capture_request,
            std::string_view) {
            return captured_import(capture_request, tree);
        };
    operations.validate_capture =
        [&](const pulp::view::DesignIR&,
            const id::BrowserCaptureValidationOptions& options) {
            tree.write(options.rendered, "render");
            tree.write(options.diff, "diff");
            id::BrowserCaptureValidationResult result;
            result.valid = true;
            result.passes = true;
            return result;
        };
    operations.localize_assets = [](pulp::view::DesignIR&, const std::string&,
                                    const std::vector<fs::path>&, std::string*) { return true; };
    auto result =
        id::internal::run_browser_import_cli_with_operations(
            request, "<html>", operations);
    auto session = require_live_session(std::move(result));
    REQUIRE(session.has_capture());
    std::ostringstream diagnostics;
    CHECK_FALSE(session.stage_primary_output(
        request.output_file, diagnostics));
    CHECK(diagnostics.str().find("Error: ") == 0);
    CHECK(diagnostics.str().find("regular file or absent") !=
          std::string::npos);
}

TEST_CASE("browser capture validator creates nested proof directories",
          "[import-design][browser-capture][validation]") {
    TempTree tree;
    pulp::view::DesignIR ir;
    ir.root.type = "frame";
    ir.root.style.width = 32.0f;
    ir.root.style.height = 32.0f;
    auto root =
        pulp::view::build_native_view_tree(ir, ir.asset_manifest);
    REQUIRE(root);
    const auto reference = pulp::view::render_to_png(
        *root, 32, 32, 2.0f, pulp::view::ScreenshotBackend::skia);
    REQUIRE_FALSE(reference.empty());
    const auto reference_path = tree.root / "reference.png";
    tree.write(reference_path, reference);

    const auto rendered =
        tree.root / "proof/render/deep/render.png";
    const auto diff = tree.root / "proof/diff/deep/diff.png";
    const auto result = id::validate_browser_capture_design_ir(
        ir, {.reference = reference_path,
             .rendered = rendered,
             .diff = diff,
             .width = 32,
             .height = 32,
             .asset_base_directory = std::filesystem::path(reference_path).parent_path()});
    INFO(result.error);
    CHECK(result.valid);
    CHECK(fs::is_regular_file(rendered));
    CHECK(fs::is_regular_file(diff));
}

TEST_CASE("materialized validation composes captured canvas evidence without shipping it",
          "[import-design][browser-capture][validation][materialized]") {
    TempTree tree;
    pulp::view::DesignIR ir;
    ir.root.type = "frame";
    ir.root.style.width = 32.0f;
    ir.root.style.height = 32.0f;
    ir.root.attributes["materialized_visual_authority"] =
        "browser:chrome+native-canvases";
    ir.root.attributes["materialized_canvas_validation_asset"] =
        "canvas:proof";

    pulp::view::IRNode canvas;
    canvas.type = "canvas";
    canvas.attributes["materialized_role"] =
        "executable-canvas-target";
    canvas.attributes["asset_ref"] = "canvas:proof";
    ir.root.children.push_back(std::move(canvas));

    auto root =
        pulp::view::build_native_view_tree(ir, ir.asset_manifest);
    REQUIRE(root);
    const auto native_base = pulp::view::render_to_png(
        *root, 32, 32, 2.0f, pulp::view::ScreenshotBackend::skia);
    REQUIRE_FALSE(native_base.empty());
    auto expected = id::decode_png_rgba(
        native_base.data(), native_base.size());
    REQUIRE(expected.valid());

    const auto plate_path = tree.root / "chrome-proof.png";
    tree.write(plate_path, native_base);
    pulp::view::IRNode plate;
    plate.type = "image";
    plate.attributes["materialized_role"] =
        "captured-paint-authority";
    plate.attributes["asset_ref"] = "reference:chrome-proof";
    ir.root.children.insert(ir.root.children.begin(), std::move(plate));
    ir.asset_manifest.assets.push_back({
        .asset_id = "reference:chrome-proof",
        .original_uri = "pulp-capture:///chrome-proof.png",
        .local_path = plate_path.string(),
        .mime = "image/png",
        .width = expected.width,
        .height = expected.height,
    });

    id::ImportPngImage evidence;
    evidence.width = expected.width;
    evidence.height = expected.height;
    evidence.rgba.resize(expected.rgba.size(), 0);
    for (int y = 6; y < 22; ++y) {
        for (int x = 6; x < 22; ++x) {
            const auto pixel = static_cast<std::size_t>(
                (y * evidence.width + x) * 4);
            // Deliberately dark paint: the gate measures opaque coverage so a
            // valid dark canvas cannot be rejected by an absolute brightness
            // threshold.
            evidence.rgba[pixel] = 5;
            evidence.rgba[pixel + 1] = 6;
            evidence.rgba[pixel + 2] = 9;
            evidence.rgba[pixel + 3] = 255;
            expected.rgba[pixel] = evidence.rgba[pixel];
            expected.rgba[pixel + 1] = evidence.rgba[pixel + 1];
            expected.rgba[pixel + 2] = evidence.rgba[pixel + 2];
            expected.rgba[pixel + 3] = 255;
        }
    }

    const auto evidence_path = tree.root / "canvas-proof.png";
    const auto reference_path = tree.root / "reference.png";
    tree.write(evidence_path, id::encode_png_rgba(evidence));
    tree.write(reference_path, id::encode_png_rgba(expected));
    ir.asset_manifest.assets.push_back({
        .asset_id = "canvas:proof",
        .original_uri = "pulp-capture:///canvas-proof.png",
        .local_path = evidence_path.string(),
        .mime = "image/png",
        .width = evidence.width,
        .height = evidence.height,
    });

    const auto result = id::validate_browser_capture_design_ir(
        ir, {.reference = reference_path,
             .rendered = tree.root / "render.png",
             .diff = tree.root / "diff.png",
             .width = 32,
             .height = 32,
             .require_canvas_ink = true,
             .asset_base_directory = std::filesystem::path(reference_path).parent_path()});
    INFO(result.error);
    INFO(result.registration_reason);
    REQUIRE(result.valid);
    REQUIRE(result.scored);
    CHECK(result.diff_pixels == 0);
    CHECK(result.similarity == 1.0f);

    SECTION("validation without the capture's asset base is refused") {
        // An empty base would let the DesignIR name any local path, so the
        // same evidence is refused rather than read uncontained.
        const auto refused = id::validate_browser_capture_design_ir(
            ir, {.reference = reference_path,
                 .rendered = tree.root / "render-no-base.png",
                 .diff = tree.root / "diff-no-base.png",
                 .width = 32,
                 .height = 32,
                 .require_canvas_ink = true});
        CHECK_FALSE(refused.valid);
        CHECK(refused.error.find("asset base directory") != std::string::npos);
        CHECK_FALSE(std::filesystem::exists(tree.root / "render-no-base.png"));
    }

    SECTION("zero-ink sparse evidence is rejected only when requested") {
        id::ImportPngImage empty;
        empty.width = evidence.width;
        empty.height = evidence.height;
        empty.rgba.resize(evidence.rgba.size(), 0);
        tree.write(evidence_path, id::encode_png_rgba(empty));

        const auto rejected = id::validate_browser_capture_design_ir(
            ir, {.reference = reference_path,
                 .rendered = tree.root / "render-zero-ink.png",
                 .diff = tree.root / "diff-zero-ink.png",
                 .width = 32,
                 .height = 32,
                 .require_canvas_ink = true,
                 .asset_base_directory = std::filesystem::path(reference_path).parent_path()});
        CHECK_FALSE(rejected.valid);
        CHECK(rejected.error.find("at least 256 opaque canvas pixels") != std::string::npos);

        const auto allowed = id::validate_browser_capture_design_ir(
            ir, {.reference = reference_path,
                 .rendered = tree.root / "render-zero-ink-default.png",
                 .diff = tree.root / "diff-zero-ink-default.png",
                 .width = 32,
                 .height = 32,
                 .asset_base_directory = std::filesystem::path(reference_path).parent_path()});
        CHECK(allowed.valid);
        CHECK(allowed.scored);
    }

    SECTION("127 isolated opaque specks do not satisfy the coverage floor") {
        id::ImportPngImage specks;
        specks.width = evidence.width;
        specks.height = evidence.height;
        specks.rgba.resize(evidence.rgba.size(), 0);
        for (std::size_t pixel = 0; pixel < 127; ++pixel) {
            const auto offset = pixel * 4;
            // Deliberately dark and opaque: brightness must not be part of the
            // contract, while isolated coverage must still fail closed.
            specks.rgba[offset] = 5;
            specks.rgba[offset + 1] = 6;
            specks.rgba[offset + 2] = 9;
            specks.rgba[offset + 3] = 255;
        }
        tree.write(evidence_path, id::encode_png_rgba(specks));

        const auto rejected = id::validate_browser_capture_design_ir(
            ir, {.reference = reference_path,
                 .rendered = tree.root / "render-low-contrast.png",
                 .diff = tree.root / "diff-low-contrast.png",
                 .width = 32,
                 .height = 32,
                 .require_canvas_ink = true,
                 .asset_base_directory = std::filesystem::path(reference_path).parent_path()});
        CHECK_FALSE(rejected.valid);
        CHECK(rejected.error.find("at least 256 opaque canvas pixels") != std::string::npos);
    }

    SECTION("removing the evidence fails closed") {
        fs::remove(evidence_path);
        const auto missing = id::validate_browser_capture_design_ir(
            ir, {.reference = reference_path,
                 .rendered = tree.root / "render-missing.png",
                 .diff = tree.root / "diff-missing.png",
                 .width = 32,
                 .height = 32,
                 .asset_base_directory = std::filesystem::path(reference_path).parent_path()});
        CHECK_FALSE(missing.valid);
        CHECK(missing.error.find(
                  "could not read materialized canvas composite evidence") !=
              std::string::npos);
    }
}

TEST_CASE("native browser validation refuses unpainted fallbacks before scoring",
          "[import-design][browser-capture][validation]") {
    TempTree tree;
    pulp::view::DesignIR ir;
    ir.root.type = "frame";
    ir.root.style.width = 32.0f;
    ir.root.style.height = 32.0f;
    ir.root.attributes["native_nodes_element_capture_fallback"] = "2";
    ir.root.attributes["native_nodes_unpainted_area_fraction"] = "2.0000";
    pulp::view::IRNode fallback;
    fallback.attributes["capture_fallback_reason"] = "background-repeat";
    fallback.attributes["capture_fallback_detail"] = "repeat space";
    ir.root.children.push_back(std::move(fallback));

    auto root = pulp::view::build_native_view_tree(ir, ir.asset_manifest);
    REQUIRE(root);
    const auto reference = pulp::view::render_to_png(
        *root, 32, 32, 2.0f, pulp::view::ScreenshotBackend::skia);
    REQUIRE_FALSE(reference.empty());
    const auto reference_path = tree.root / "reference.png";
    tree.write(reference_path, reference);

    const auto result = id::validate_browser_capture_design_ir(
        ir, {.reference = reference_path,
             .rendered = tree.root / "render.png",
             .diff = tree.root / "diff.png",
             .width = 32,
             .height = 32,
             .asset_base_directory = std::filesystem::path(reference_path).parent_path()});
    CHECK_FALSE(result.valid);
    CHECK_FALSE(result.scored);
    CHECK(result.error.find("2 painted element fallback(s)") !=
          std::string::npos);
    CHECK(result.error.find("background-repeat") != std::string::npos);
    CHECK(result.error.find("repeat space") != std::string::npos);
    CHECK(result.error.find("2.000000") != std::string::npos);
    CHECK_FALSE(fs::exists(tree.root / "render.png"));
    CHECK_FALSE(fs::exists(tree.root / "diff.png"));
}

TEST_CASE("native browser validation rejects malformed fallback metadata",
          "[import-design][browser-capture][validation]") {
    TempTree tree;
    pulp::view::DesignIR ir;
    ir.root.type = "frame";
    ir.root.style.width = 32.0f;
    ir.root.style.height = 32.0f;
    const auto reference_path = tree.root / "reference.png";
    tree.write(reference_path, "unused");

    for (const auto* malformed : {"2oops", "1.5", "-1", "nan"}) {
        DYNAMIC_SECTION("fallback count " << malformed) {
            auto probe = ir;
            probe.root.attributes[
                "native_nodes_element_capture_fallback"] = malformed;
            const auto result = id::validate_browser_capture_design_ir(
                probe,
                {.reference = reference_path,
                 .rendered = tree.root / "render.png",
                 .diff = tree.root / "diff.png",
                 .width = 32,
                 .height = 32,
                 .asset_base_directory = std::filesystem::path(reference_path).parent_path()});
            CHECK_FALSE(result.valid);
            CHECK(result.error.find("malformed fallback coverage") !=
                  std::string::npos);
        }
    }
}

// The capture's own frame is checked against the box the design DECLARED.
//
// `resolve_reference_registration` deliberately does not do this: it snaps a
// one-pixel disagreement to the render (a fractional CSS height rounds
// independently on the two sides) and lets anything larger through, because a
// larger disagreement means the frame and the root describe different boxes and
// the crop has to happen before that can be seen. So the refusal lives after
// the crop -- and the render's extent IS the declared root box, resolved in
// browser_import_cli.cpp from `design_ir.root.style.{width,height}`.
//
// Scored and refused are asserted as a PAIR on the same fixtures. A refusal
// test alone passes when nothing can be decoded at all, which is the shape of
// failure this lane is most exposed to.
TEST_CASE("a capture frame that is not the declared root box is refused",
          "[import-design][browser-capture][registration]") {
    TempTree tree;

    // The render: a 32x32 root at device scale 2, so 64x64 device pixels.
    pulp::view::DesignIR ir;
    ir.root.type = "frame";
    ir.root.style.width = 32.0f;
    ir.root.style.height = 32.0f;
    ir.root.attributes["browser_device_scale_factor"] = "2.000000";

    // The reference: a LARGER capture, 48x48 CSS at the same scale, so the
    // authored frame has somewhere to sit inside it and a crop is real work.
    pulp::view::DesignIR reference_ir;
    reference_ir.root.type = "frame";
    reference_ir.root.style.width = 48.0f;
    reference_ir.root.style.height = 48.0f;
    auto reference_root = pulp::view::build_native_view_tree(
        reference_ir, reference_ir.asset_manifest);
    REQUIRE(reference_root);
    const auto reference = pulp::view::render_to_png(
        *reference_root, 48, 48, 2.0f, pulp::view::ScreenshotBackend::skia);
    REQUIRE_FALSE(reference.empty());
    const auto reference_path = tree.root / "reference.png";
    tree.write(reference_path, reference);

    const auto validate = [&](double x, double y, double w, double h,
                              const std::string& tag) {
        auto probe = ir;
        probe.root.attributes["browser_authored_frame_x"] = std::to_string(x);
        probe.root.attributes["browser_authored_frame_y"] = std::to_string(y);
        probe.root.attributes["browser_authored_frame_width"] =
            std::to_string(w);
        probe.root.attributes["browser_authored_frame_height"] =
            std::to_string(h);
        return id::validate_browser_capture_design_ir(
            probe, {.reference = reference_path,
                    .rendered = tree.root / ("render-" + tag + ".png"),
                    .diff = tree.root / ("diff-" + tag + ".png"),
                    .width = 32,
                    .height = 32,
                    .asset_base_directory = std::filesystem::path(reference_path).parent_path()});
    };

    // A build with no PNG pixel decoder refuses every crop, which would make
    // the negative sections below pass for a reason that has nothing to do with
    // the code under test. Establish that a CORRECT frame scores first, and
    // skip if it cannot.
    const auto agreeing = validate(4.0, 4.0, 32.0, 32.0, "agreeing");
    INFO(agreeing.error);
    INFO(agreeing.registration_reason);
    REQUIRE(agreeing.valid);
    if (!agreeing.scored) {
        SKIP("PNG cropping is unavailable in this build");
    }

    SECTION("a frame agreeing with the root scores") {
        // The control, restated as an assertion so the pairing is visible in
        // the report rather than only in the guard above.
        CHECK(agreeing.scored);
        CHECK(agreeing.registration_reason.empty());
    }

    // The case the whole item exists for: the capture recorded a frame the
    // design's own root does not describe. Registration succeeds -- the rect is
    // well formed and lies inside the reference -- and the crop then produces a
    // 48x48 picture to compare against a 64x64 render. Scoring that reads the
    // same pixel box out of two pictures holding different content there.
    SECTION("a frame smaller than the root is refused, not scored") {
        const auto result = validate(4.0, 4.0, 24.0, 24.0, "small");
        INFO(result.registration_reason);
        // The import is fine; only its oracle is unusable.
        CHECK(result.valid);
        CHECK_FALSE(result.scored);
        CHECK(result.registration_reason.rfind("never scored", 0) == 0);
        CHECK(result.registration_reason.find(
                  "is not the size of the render") != std::string::npos);
        // A refused comparison's numbers are meaningless and must not be
        // reported as measurements.
        CHECK(result.similarity == 0.0f);
        CHECK(result.diff_pixels == 0);
    }

    SECTION("a frame larger than the root is refused, not scored") {
        const auto result = validate(4.0, 4.0, 40.0, 40.0, "large");
        INFO(result.registration_reason);
        CHECK(result.valid);
        CHECK_FALSE(result.scored);
        CHECK(result.registration_reason.rfind("never scored", 0) == 0);
    }

    // A pixel of rounding is arithmetic, not a misregistration: a fractional
    // CSS height rounds independently on the two sides. This is the boundary
    // the snap exists for, and it is asserted here so a future tightening of
    // the refusal cannot quietly start rejecting every panel with a fractional
    // root height -- which is all three agent panels.
    SECTION("a pixel of rounding still scores") {
        const auto result = validate(4.0, 4.0, 32.0, 32.25, "rounding");
        INFO(result.registration_reason);
        CHECK(result.valid);
        CHECK(result.scored);
    }

    // The same misregistration wearing a correct-looking rect: crop_png CLAMPS
    // a rect that overruns its image and returns a SMALLER picture rather than
    // an error, so a frame positioned off the edge yields a plausible
    // registration and an impossible comparison. Either refusal string is
    // correct here -- which one fires depends on whether the clamp leaves any
    // pixels at all -- so the assertion is on the refusal, not on its wording.
    SECTION("a frame overrunning the reference is refused, not clamped") {
        const auto result = validate(40.0, 40.0, 32.0, 32.0, "overrun");
        INFO(result.registration_reason);
        CHECK(result.valid);
        CHECK_FALSE(result.scored);
        CHECK(result.registration_reason.rfind("never scored", 0) == 0);
    }
}

TEST_CASE("asset localization stamps a portable path from asset_ref",
          "[import-design][browser-capture][assets]") {
    TempTree tree;
    const auto source = tree.root / "capture/browser.png";
    const auto output = tree.root / "published/ui.js";
    tree.write(source, "browser-pixels");

    pulp::view::DesignIR ir;
    pulp::view::IRAssetRef asset;
    asset.asset_id = "reference:browser";
    asset.local_path = source.string();
    ir.asset_manifest.assets.push_back(asset);
    ir.root.attributes["asset_ref"] = asset.asset_id;

    std::string error;
    REQUIRE(id::localize_ir_assets(ir, output.string(), {tree.root / "capture"}, &error));
    REQUIRE(ir.asset_manifest.assets[0].local_path.has_value());
    CHECK(fs::path(*ir.asset_manifest.assets[0].local_path).is_relative());
    REQUIRE(ir.root.attributes.contains("asset_path"));
    CHECK(ir.root.attributes.at("asset_path") ==
          *ir.asset_manifest.assets[0].local_path);
    CHECK(fs::is_regular_file(
        output.parent_path() / ir.root.attributes.at("asset_path")));
}

TEST_CASE("asset localization preserves split captured fader art",
          "[import-design][browser-capture][assets][fader]") {
    TempTree tree;
    const auto body = tree.root / "capture/fader-body.png";
    const auto indicator = tree.root / "capture/fader-indicator.png";
    const auto output = tree.root / "published/ui.js";
    tree.write(body, "clean-body-pixels");
    tree.write(indicator, "moving-indicator-pixels");

    pulp::view::DesignIR ir;
    ir.root.attributes["fader_body_asset_path"] = body.string();
    ir.root.attributes["fader_indicator_asset_path"] = indicator.string();

    std::string error;
    REQUIRE(id::localize_ir_assets(ir, output.string(), {tree.root / "capture"}, &error));
    for (const char* key : {"fader_body_asset_path",
                            "fader_indicator_asset_path"}) {
        const auto& localized = ir.root.attributes.at(key);
        CHECK(fs::path(localized).is_relative());
        CHECK(fs::is_regular_file(output.parent_path() / localized));
    }
}

TEST_CASE("asset localization copies only contained sources whose declared hash matches",
          "[import-design][assets][path-escape]") {
    TempTree tree;
    const auto design = tree.root / "design";
    const auto inside = design / "art/logo.png";
    const auto secret = tree.root / "secret.png";
    const auto output = tree.root / "published/ui.js";
    tree.write(inside, "logo-pixels");
    tree.write(secret, "secret-bytes");
    const std::vector<fs::path> roots{design};

    const auto manifest_ir = [](const fs::path& source, std::string hash = {}) {
        pulp::view::DesignIR ir;
        pulp::view::IRAssetRef asset;
        asset.asset_id = "logo";
        asset.local_path = source.string();
        asset.content_hash = std::move(hash);
        ir.asset_manifest.assets.push_back(asset);
        return ir;
    };
    const auto refused = [&](pulp::view::DesignIR ir, std::string_view expected) {
        std::string error;
        CHECK_FALSE(id::localize_ir_assets(ir, output.string(), roots, &error));
        INFO(error);
        CHECK(error.find(expected) != std::string::npos);
        CHECK_FALSE(fs::exists(output.parent_path() / "assets" / "secret.png"));
    };

    SECTION("a contained source with a matching sha256: digest is copied") {
        auto ir = manifest_ir(inside, "sha256:" + pulp::runtime::sha256_hex("logo-pixels"));
        std::string error;
        REQUIRE(id::localize_ir_assets(ir, output.string(), roots, &error));
        const auto& localized = *ir.asset_manifest.assets[0].local_path;
        CHECK(fs::path(localized).is_relative());
        CHECK(tree.read(output.parent_path() / localized) == "logo-pixels");
    }
    SECTION("an absolute path elsewhere on the host is refused") {
        refused(manifest_ir(secret), "outside the design directory: " + secret.string());
    }
    SECTION("a .. escape spelled inside the design directory is refused") {
        refused(manifest_ir(design / ".." / "secret.png"), "outside the design directory");
    }
    SECTION("a node asset_path naming a host file is refused") {
        pulp::view::DesignIR ir;
        ir.root.attributes["asset_path"] = secret.string();
        refused(std::move(ir), "outside the design directory");
    }
    SECTION("a relative node or font path climbing out of the artifact is refused") {
        pulp::view::DesignIR ir;
        ir.root.attributes["asset_path"] = "../../secret.png";
        refused(std::move(ir), "outside the design directory: ../../secret.png");
        pulp::view::DesignIR fonts;
        fonts.font_family_assets.push_back({});
        fonts.font_family_assets.back().resolved_path = "..\\..\\secret.png";
        refused(std::move(fonts), "outside the design directory");
    }
    SECTION("a file:// node or font path naming a host file is refused") {
        pulp::view::DesignIR ir;
        ir.root.attributes["asset_path"] = "file://" + secret.generic_string();
        refused(std::move(ir), "outside the design directory: " + secret.string());
        pulp::view::DesignIR fonts;
        fonts.font_family_assets.push_back({});
        fonts.font_family_assets.back().resolved_path = "file://" + secret.generic_string();
        refused(std::move(fonts), "outside the design directory");
    }
    SECTION("a relative path that stays beside the artifact is kept") {
        pulp::view::DesignIR ir;
        ir.root.attributes["asset_path"] = "assets/../assets/logo.png";
        std::string error;
        CHECK(id::localize_ir_assets(ir, output.string(), roots, &error));
        CHECK(ir.root.attributes.at("asset_path") == "assets/../assets/logo.png");
    }
    SECTION("a file:// path inside the design is copied") {
        pulp::view::DesignIR ir;
        ir.root.attributes["asset_path"] = "file://" + inside.generic_string();
        std::string error;
        REQUIRE(id::localize_ir_assets(ir, output.string(), roots, &error));
        CHECK(tree.read(output.parent_path() / ir.root.attributes.at("asset_path")) ==
              "logo-pixels");
    }
    SECTION("a sibling directory sharing the design's name prefix is refused") {
        tree.write(tree.root / "design-evil/art.png", "evil-bytes");
        refused(manifest_ir(tree.root / "design-evil/art.png"), "outside the design directory");
    }
    SECTION("drive-letter and UNC references are refused") {
        for (const char* raw : {"C:secret.png", "C:\\secret.png", "//server/share/secret.png",
                                "\\\\server\\share\\secret.png"}) {
            pulp::view::DesignIR ir;
            ir.root.attributes["asset_path"] = raw;
            refused(std::move(ir), "outside the design directory");
        }
    }
    SECTION("a symlink inside the design pointing out is refused") {
        std::error_code ec;
        fs::create_symlink(secret, design / "art/linked.png", ec);
        REQUIRE_FALSE(ec);
        refused(manifest_ir(design / "art/linked.png"), "outside the design directory");
    }
    SECTION("a declared digest that does not match the bytes is refused") {
        const auto other = pulp::runtime::sha256_hex("other-bytes");
        refused(manifest_ir(inside, other), "does not match declared sha256");
        refused(manifest_ir(inside, "sha256:" + other), "does not match declared sha256");
    }
}

TEST_CASE("sprite skin resolution leaves a manifest path outside the design unresolved",
          "[import-design][assets][path-escape]") {
    TempTree tree;
    const auto design = tree.root / "design";
    const auto envelope = design / "scene.pulp.json";
    tree.write(envelope, "{}");
    tree.write(design / "assets/inside.png", "inside-pixels");
    tree.write(tree.root / "secret.png", "secret-bytes");

    tree.write(tree.root / "shared/art.png", "shared-pixels");

    const auto resolved_path = [&](std::string local_path,
                                   std::vector<fs::path> roots) -> std::optional<std::string> {
        pulp::view::DesignIR ir;
        pulp::view::IRAssetRef asset;
        asset.asset_id = "art";
        asset.local_path = std::move(local_path);
        ir.asset_manifest.assets.push_back(asset);
        ir.root.attributes["asset_ref"] = "art";
        id::resolve_sprite_skins(ir, envelope.string(), roots, true, false, false);
        if (auto it = ir.root.attributes.find("asset_path"); it != ir.root.attributes.end())
            return it->second;
        return std::nullopt;
    };

    CHECK(resolved_path("assets/inside.png", {design}).has_value());
    CHECK_FALSE(resolved_path("../secret.png", {design}).has_value());
    CHECK_FALSE(resolved_path((tree.root / "secret.png").string(), {design}).has_value());

    // An allowed root admits a path that leaves the design, and nothing more.
    const std::vector<fs::path> with_shared{design, tree.root / "shared"};
    CHECK(resolved_path("../shared/art.png", with_shared).has_value());
    CHECK_FALSE(resolved_path("../secret.png", with_shared).has_value());
    std::error_code ec;
    fs::create_symlink(tree.root / "secret.png", tree.root / "shared/linked.png", ec);
    REQUIRE_FALSE(ec);
    CHECK_FALSE(resolved_path("../shared/linked.png", with_shared).has_value());

    // A sibling whose name starts with the design's name is still outside it.
    tree.write(tree.root / "design-evil/art.png", "evil-pixels");
    CHECK_FALSE(resolved_path((tree.root / "design-evil/art.png").string(), {design}).has_value());

    // A file symlink inside the design pointing out is refused.
    fs::create_symlink(tree.root / "secret.png", design / "assets/linked.png", ec);
    REQUIRE_FALSE(ec);
    CHECK_FALSE(resolved_path("assets/linked.png", {design}).has_value());
    CHECK_FALSE(resolved_path((design / "assets/linked.png").string(), {design}).has_value());

    // `..` after a symlinked directory: the kernel resolves deep/../.. to the
    // design itself while the text folds it to the design's parent. The path
    // that was checked is the one returned, so the outside file is never named.
    fs::create_directories(design / "a/b");
    fs::create_directory_symlink(design / "a/b", design / "deep", ec);
    REQUIRE_FALSE(ec);
    const auto escaped = resolved_path(design.string() + "/deep/../../secret.png", {design});
    if (escaped) {
        CHECK(fs::weakly_canonical(*escaped) != fs::weakly_canonical(tree.root / "secret.png"));
        CHECK(fs::weakly_canonical(*escaped).string().rfind(fs::weakly_canonical(design).string(),
                                                            0) == 0);
    }

    // A font local_path outside the design is left unresolved too.
    pulp::view::DesignIR fonts;
    pulp::view::IRAssetRef face;
    face.asset_id = "face";
    face.local_path = (tree.root / "secret.png").string();
    fonts.asset_manifest.assets.push_back(face);
    fonts.font_family_assets.push_back({});
    fonts.font_family_assets.back().asset_id = "face";
    id::resolve_sprite_skins(fonts, envelope.string(), {design}, true, false, false);
    CHECK(fonts.font_family_assets.back().resolved_path.empty());
}

TEST_CASE("sprite skin resolution follows a symlinked parent of the design directory",
          "[import-design][assets][path-escape]") {
    TempTree tree;
    tree.write(tree.root / "real/design/scene.pulp.json", "{}");
    tree.write(tree.root / "real/design/assets/inside.png", "inside-pixels");
    std::error_code ec;
    fs::create_directory_symlink(tree.root / "real", tree.root / "link", ec);
    REQUIRE_FALSE(ec);
    const auto design = tree.root / "link/design";

    pulp::view::DesignIR ir;
    pulp::view::IRAssetRef asset;
    asset.asset_id = "art";
    asset.local_path = "assets/inside.png";
    ir.asset_manifest.assets.push_back(asset);
    ir.root.attributes["asset_ref"] = "art";
    id::resolve_sprite_skins(ir, (design / "scene.pulp.json").string(), {design}, true, false,
                             false);
    REQUIRE(ir.root.attributes.contains("asset_path"));
    CHECK(tree.read(ir.root.attributes.at("asset_path")) == "inside-pixels");
}

TEST_CASE("browser CLI detection and direct inference preserve CLI disposition",
          "[import-design][browser-capture][cli-adapter][detect]") {
    TempTree tree;
    const auto html = tree.root / "Screen.HTML";
    tree.write(html, "<!doctype html><main>screen</main>");

    SECTION("browser readiness is metadata after a positive match") {
        const auto result = id::run_browser_detect_cli(
            html, tree.root / "missing-browser");
        REQUIRE(result.has_value());
        CHECK(*result == 0);
    }

    SECTION("read failure is handled instead of falling through") {
        const auto result = id::run_browser_detect_cli(
            tree.root / "missing.html");
        REQUIRE(result.has_value());
        CHECK(*result == 1);
    }

    SECTION("normalized HTML and HTM paths infer the browser source") {
        std::string source;
        CHECK(id::infer_browser_html_source_cli(html, source));
        CHECK(source == "html");

        source.clear();
        CHECK(id::infer_browser_html_source_cli(
            tree.root / "legacy.HTM", source));
        CHECK(source == "html");

        const auto extensionless = tree.root / "export";
        tree.write(extensionless, "  <!doctype html><main>screen</main>");
        source.clear();
        CHECK(id::infer_browser_html_source_cli(extensionless, source));
        CHECK(source == "html");

        const auto claude = tree.root / "component.dc.html";
        tree.write(claude,
                   R"(<script type="text/x-dc">export default {}</script>)");
        source.clear();
        CHECK(id::infer_browser_html_source_cli(claude, source));
        CHECK(source == "claude");

        source = "stitch";
        CHECK_FALSE(id::infer_browser_html_source_cli(html, source));
        CHECK(source == "stitch");
    }
}

TEST_CASE("sprite skin resolution judges the path it opens, not a symlink-resolved twin",
          "[import-design][assets][path-escape]") {
    TempTree tree;
    const auto design = tree.root / "design";
    const auto envelope = design / "scene.pulp.json";
    tree.write(envelope, "{}");
    tree.write(design / "real/a/b/keep.txt", "x");
    tree.write(design / "secret.png", "decoy-inside");
    tree.write(tree.root / "secret.png", "secret-bytes");
    std::error_code ec;
    fs::create_directories(design / "art", ec);
    fs::create_directory_symlink(design / "real/a/b", design / "art/link", ec);
    if (ec)
        SKIP("symlinks unavailable");

    // On disk this reaches design/secret.png (inside); textually it names
    // <tree>/secret.png (outside). The returned path is what gets opened.
    const std::string tricky = (design / "art/link").string() + "/../../../secret.png";

    pulp::view::DesignIR ir;
    pulp::view::IRAssetRef asset;
    asset.asset_id = "art";
    asset.local_path = tricky;
    ir.asset_manifest.assets.push_back(asset);
    ir.root.attributes["asset_ref"] = "art";
    id::resolve_sprite_skins(ir, envelope.string(), {design}, true, false, false);
    CHECK_FALSE(ir.root.attributes.contains("asset_path"));
}

TEST_CASE("dry-run asset verification refuses what the real run refuses and writes nothing",
          "[import-design][assets][path-escape][dry-run]") {
    TempTree tree;
    const auto design = tree.root / "design";
    const auto inside = design / "art/logo.png";
    const auto secret = tree.root / "secret.png";
    const auto output = tree.root / "published/ui.js";
    tree.write(inside, "logo-pixels");
    tree.write(secret, "secret-bytes");
    const std::vector<fs::path> roots{design};

    const auto manifest_ir = [](const fs::path& source, std::string hash = {}) {
        pulp::view::DesignIR ir;
        pulp::view::IRAssetRef asset;
        asset.asset_id = "logo";
        asset.local_path = source.string();
        asset.content_hash = std::move(hash);
        ir.asset_manifest.assets.push_back(asset);
        return ir;
    };

    SECTION("an outside file is refused and nothing is created") {
        const auto ir = manifest_ir(secret);
        std::string error;
        CHECK_FALSE(id::verify_ir_asset_containment(ir, output.string(), roots, &error));
        CHECK(error.find("outside the design directory") != std::string::npos);
        CHECK_FALSE(fs::exists(output.parent_path()));
    }
    SECTION("a wrong declared digest is refused") {
        const auto ir = manifest_ir(inside, pulp::runtime::sha256_hex("other"));
        std::string error;
        CHECK_FALSE(id::verify_ir_asset_containment(ir, output.string(), roots, &error));
        CHECK(error.find("does not match declared sha256") != std::string::npos);
    }
    SECTION("a contained file passes, leaves the IR alone and writes nothing") {
        const auto ir = manifest_ir(inside);
        std::string error;
        CHECK(id::verify_ir_asset_containment(ir, output.string(), roots, &error));
        CHECK(*ir.asset_manifest.assets[0].local_path == inside.string());
        CHECK_FALSE(fs::exists(output.parent_path()));
    }
}

// A bare file name's parent_path() is empty, which the asset reader takes as
// "no containment". The base is always the absolute directory that holds the
// document, whatever form the caller passed.
TEST_CASE("the asset base of a document is its absolute directory", "[import-design][assets]") {
    namespace fs = std::filesystem;
    const auto cwd = fs::current_path();
    CHECK(fs::path("ui.json").parent_path().empty());
    CHECK(pulp::import_design::document_asset_base("ui.json") == fs::weakly_canonical(cwd));
    CHECK(pulp::import_design::document_asset_base("nested/dir/ui.json") ==
          fs::weakly_canonical(cwd / "nested/dir"));
    CHECK(pulp::import_design::document_asset_base("nested/../ui.json") ==
          fs::weakly_canonical(cwd));
    const auto absolute = fs::weakly_canonical(fs::temp_directory_path()) / "doc" / "ui.json";
    CHECK(pulp::import_design::document_asset_base(absolute) == absolute.parent_path());
    CHECK_FALSE(pulp::import_design::document_asset_base("ui.json").empty());
}

TEST_CASE("pulp-import-design reads a bare input file name with an absolute asset base",
          "[import-design][assets]") {
    namespace fs = std::filesystem;
    const auto options =
        pulp::import_design::make_asset_options("panel.html", "", false, 1000, "", {});
    CHECK_FALSE(options.base_directory.empty());
    CHECK(options.base_directory.is_absolute());
    CHECK(options.base_directory == fs::weakly_canonical(fs::current_path()));
    // A fetched URL is read from the file it was staged to, so it gets that
    // file's directory as its base and keeps the URL for remote references.
    const auto staged = fs::weakly_canonical(fs::temp_directory_path()) / "fetch" / "download.html";
    const auto fetched = pulp::import_design::make_asset_options(
        staged.string(), "https://example.invalid/panel", false, 1000, "", {});
    CHECK(fetched.base_directory == staged.parent_path());
    CHECK(fetched.base_url == "https://example.invalid/panel");
}
