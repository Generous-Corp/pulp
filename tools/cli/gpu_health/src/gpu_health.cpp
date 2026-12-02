// The renderer probes of the GPU health check: Renderer3D and the headless
// Skia/Graphite surface. The compute probe and the check itself are
// health_check.cpp.
#include "health_support.hpp"

#include <pulp_tooling/gpu_health/health_provider.hpp>

#include <pulp/render/headless_surface.hpp>
#if defined(PULP_ENABLE_SCENE3D)
#include <pulp/render/renderer3d.hpp>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace pulp::tooling::gpu_health {
using namespace detail;
namespace {

#if defined(PULP_ENABLE_SCENE3D)
AdapterIdentity renderer_identity(const render::Scene3DRenderResult& result) {
    AdapterIdentity identity;
    identity.status = result.adapter_info_available
        ? IdentityStatus::unverified
        : IdentityStatus::unavailable;
    identity.classification = AdapterClass::unknown;
    if (result.null_backend_requested || result.adapter_backend_type == "Null")
        identity.classification = AdapterClass::null_adapter;
    identity.backend = bounded_identity(result.adapter_backend);
    identity.name = bounded_identity(result.adapter_name);
    identity.vendor = bounded_identity(result.adapter_vendor);
    identity.architecture = bounded_identity(result.adapter_architecture);
    return identity;
}
#endif

#if defined(PULP_ENABLE_SCENE3D)
std::string renderer_failure_detail(const render::Scene3DRenderResult& result) {
    if (!result.error.empty()) return result.error;
    return "Renderer3D did not complete the bounded render/readback probe";
}
#endif

class DefaultHealthProvider final : public HealthProvider {
public:
    explicit DefaultHealthProvider(HealthProbeOptions options)
        : options_(options) {}

    ProbeEvidence probe_renderer3d() override {
        ProbeEvidence probe;
        probe.probe_id = "renderer3d";

#if !defined(PULP_ENABLE_SCENE3D)
        probe.required = false;
        probe.adapter.status = IdentityStatus::unavailable;
        probe.adapter.classification = AdapterClass::unknown;
        probe.verdict = Verdict::unavailable;
        probe.events.push_back(event(Stage::configuration, Verdict::unavailable,
            "renderer3d_not_compiled",
            "Renderer3D support is not compiled into this Pulp build"));
        return probe;
#else
        render::HardcodedCubeRenderConfig config;
        config.width = 64;
        config.height = 64;
        const auto result = render::Renderer3D::render_hardcoded_textured_cube(config);
        probe.adapter = renderer_identity(result);
        probe.measurements.command_submitted = result.command_submitted;
        probe.measurements.readback_completed = result.readback_completed;
        probe.measurements.pixel_output_produced =
            result.non_transparent_pixel_count > 0;
        probe.measurements.content_floor_passed =
            result.non_transparent_pixel_count > 0 && result.distinct_color_count > 1;
        if (result.non_transparent_pixel_count > 0) {
            probe.measurements.non_transparent_pixel_count =
                result.non_transparent_pixel_count;
            probe.measurements.distinct_color_count = result.distinct_color_count;
        }

        if (result.success) {
            probe.verdict = Verdict::pass;
            probe.events.push_back(event(Stage::render, Verdict::pass,
                "renderer3d_render_completed",
                "Renderer3D completed a bounded Dawn render"));
            probe.events.push_back(event(Stage::submit, Verdict::pass,
                "renderer3d_submit_completed",
                "Renderer3D submitted GPU commands"));
            probe.events.push_back(event(Stage::readback, Verdict::pass,
                "renderer3d_readback_completed",
                "Renderer3D read the rendered frame back to CPU memory"));
            probe.events.push_back(event(Stage::content, Verdict::pass,
                "renderer3d_content_floor_passed",
                "The frame contains non-transparent pixels and multiple colors"));
            return probe;
        }

        const auto detail = renderer_failure_detail(result);
        if (!result.gpu_available) {
            probe.verdict = Verdict::unavailable;
            probe.events.push_back(event(Stage::adapter, Verdict::unavailable,
                "renderer3d_adapter_unavailable", detail));
        } else if (!result.command_submitted) {
            probe.verdict = Verdict::fail;
            probe.events.push_back(event(Stage::pipeline_create, Verdict::fail,
                "renderer3d_setup_failed", detail));
        } else if (!result.readback_completed) {
            probe.verdict = Verdict::fail;
            probe.events.push_back(event(Stage::readback, Verdict::fail,
                "renderer3d_readback_failed", detail));
        } else {
            probe.verdict = Verdict::fail;
            probe.events.push_back(event(Stage::content, Verdict::fail,
                "renderer3d_blank_output", detail));
        }
        return probe;
#endif
    }

    ProbeEvidence probe_headless_surface() override {
        ProbeEvidence probe;
        probe.probe_id = "skia-graphite-headless";
        probe.adapter.status = IdentityStatus::unavailable;
        probe.adapter.classification = AdapterClass::unknown;

        render::HeadlessSurface::Config config;
        config.width = 64;
        config.height = 64;
        config.clear_r = 19;
        config.clear_g = 113;
        config.clear_b = 197;
        config.clear_a = 255;

        std::string create_error;
        auto surface = render::HeadlessSurface::create(config, &create_error);
        if (!surface || !surface->is_ready()) {
            probe.verdict = Verdict::unavailable;
            probe.events.push_back(event(Stage::configuration, Verdict::unavailable,
                "skia_graphite_unavailable",
                create_error.empty() ? "The headless Skia/Graphite surface is unavailable"
                                     : create_error));
            return probe;
        }

        auto rgba = surface->render_rgba(nullptr);
        if (rgba.empty()) {
            probe.verdict = Verdict::fail;
            probe.measurements.pixel_output_produced = false;
            probe.measurements.content_floor_passed = false;
            probe.events.push_back(event(Stage::render, Verdict::fail,
                "skia_graphite_frame_failed",
                surface->last_error().empty()
                    ? "The headless Skia/Graphite frame did not return pixels; the existing API cannot distinguish a pre-submit failure from readback failure"
                    : surface->last_error()));
            return probe;
        }

        probe.measurements.command_submitted = true;
        probe.measurements.readback_completed = true;

        std::uint64_t non_transparent = 0;
        bool expected_clear = rgba.pixels.size()
            == static_cast<std::size_t>(config.width) * config.height * 4;
        for (std::size_t i = 0; i + 3 < rgba.pixels.size(); i += 4) {
            if (rgba.pixels[i + 3] != 0) ++non_transparent;
            expected_clear = expected_clear
                && rgba.pixels[i] == config.clear_r
                && rgba.pixels[i + 1] == config.clear_g
                && rgba.pixels[i + 2] == config.clear_b
                && rgba.pixels[i + 3] == config.clear_a;
        }
        if (options_.seed_headless_content_mismatch)
            expected_clear = false;

        probe.measurements.pixel_output_produced = non_transparent > 0;
        probe.measurements.content_floor_passed = expected_clear;
        probe.measurements.non_transparent_pixel_count = non_transparent;
        probe.measurements.distinct_color_count = 1;
        probe.measurements.rgba_fingerprint =
            render::HeadlessSurface::rgba_fingerprint(rgba)
            & static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

        if (!expected_clear) {
            probe.verdict = Verdict::fail;
            probe.events.push_back(event(Stage::content, Verdict::fail,
                "skia_graphite_content_mismatch",
                "The readback did not match the deterministic clear color"));
            return probe;
        }

        probe.verdict = Verdict::pass;
        probe.events.push_back(event(Stage::render, Verdict::pass,
            "skia_graphite_render_completed",
            "HeadlessSurface completed a bounded Skia/Graphite frame"));
        probe.events.push_back(event(Stage::readback, Verdict::pass,
            "skia_graphite_readback_completed",
            "HeadlessSurface read the frame back to CPU memory"));
        probe.events.push_back(event(Stage::content, Verdict::pass,
            "skia_graphite_content_floor_passed",
            "The frame matches the deterministic clear-color oracle"));
        return probe;
    }

    ProbeEvidence probe_compute() override {
        return probe_gpu_compute();
    }

private:
    HealthProbeOptions options_;
};

} // namespace

std::unique_ptr<HealthProvider> make_default_health_provider(
    HealthProbeOptions options) {
    return std::make_unique<DefaultHealthProvider>(options);
}

} // namespace pulp::tooling::gpu_health
