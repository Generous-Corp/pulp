// SkiaSurface backed by Ganesh on WebGL2 (browser only).
//
// The Graphite/Dawn implementation (skia_surface.cpp) needs a GpuSurface for
// its Dawn device/queue/instance handles. WebGL2 has no such object — the
// GL context IS the device — so this backend owns its context outright and
// takes no GpuSurface. Two consequences the rest of the stack must honor:
//
//   * No presentation step. The browser composites the <canvas> element after
//     the current task yields, so end_frame() only submits.
//   * No GPU render timing. Graphite's kElapsedTime stat is backed by Dawn
//     timestamp queries; WebGL2 has no equivalent, so timing reports
//     unavailable rather than a fabricated number, and no finished-with-stats
//     callback is ever armed (which is why this destructor needs no drain).
//
// Ganesh can abandon its resources while WebGL remains usable. Rebuild at
// the next frame boundary, after Skia returns control to the surface.

#include <pulp/canvas/image_file_cache.hpp>
#include <pulp/render/skia_surface.hpp>

#if defined(__EMSCRIPTEN__) && defined(PULP_HAS_SKIA)

#include <pulp/canvas/skia_canvas.hpp>
#include <pulp/canvas/skia_text_raster_policy.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/trace.hpp>

#if defined(PULP_WEBUI_GANESH_TEST)
#include <emscripten/emscripten.h>
#endif
#include <emscripten/html5.h>
#include <emscripten/html5_webgl.h>
#include <GLES3/gl3.h>

#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkImage.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkMilestone.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkSurface.h"
#include "include/core/SkSurfaceProps.h"
#include "include/gpu/GpuTypes.h"
#include "include/gpu/ganesh/GrBackendSurface.h"
#include "include/gpu/ganesh/GrContextOptions.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include "include/gpu/ganesh/SkSurfaceGanesh.h"
#include "include/gpu/ganesh/gl/GrGLBackendSurface.h"
#include "include/gpu/ganesh/gl/GrGLDirectContext.h"
#include "include/gpu/ganesh/gl/GrGLInterface.h"
#include "include/gpu/ganesh/gl/GrGLMakeWebGLInterface.h"
#include "include/gpu/ganesh/gl/GrGLTypes.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <string>

namespace pulp::render {

namespace {

// Stencil bits requested from the WebGL context and declared on the wrapped
// default framebuffer. Skia's clip stack needs a stencil attachment; the two
// values must agree or WrapBackendRenderTarget rejects the target.
constexpr int kStencilBits = 8;

} // namespace

class SkiaSurfaceGanesh : public SkiaSurface {
  public:
    SkiaSurfaceGanesh(std::string selector, uint32_t width, uint32_t height, float scale,
                      canvas::TextRasterPolicy text_raster_policy)
        : selector_(std::move(selector)), width_(width), height_(height), scale_(scale),
          text_raster_policy_(text_raster_policy) {}

    ~SkiaSurfaceGanesh() override {
        // Unregister FIRST: a lost/restored event delivered after this object is
        // gone would call back into freed memory.
        emscripten_set_webglcontextlost_callback(selector_.c_str(), nullptr, EM_FALSE, nullptr);
        emscripten_set_webglcontextrestored_callback(selector_.c_str(), nullptr, EM_FALSE, nullptr);

        if (context_) {
            if (make_webgl_current() && !ganesh_abandoned()) {
                clear_context_resources();
                submit();
                context_->releaseResourcesAndAbandonContext();
            } else {
                context_->abandonContext();
                clear_context_resources();
            }
            context_.reset();
        }
        if (gl_context_ > 0)
            emscripten_webgl_destroy_context(gl_context_);
    }

    bool init() {
        EmscriptenWebGLContextAttributes attrs{};
        emscripten_webgl_init_context_attributes(&attrs);
        attrs.majorVersion = 2;  // WebGL2 — WebGL1 lacks the GLES3 feature set Skia expects.
        attrs.minorVersion = 0;
        attrs.alpha = EM_TRUE;
        attrs.depth = EM_FALSE;
        attrs.stencil = EM_TRUE;
        attrs.antialias = EM_FALSE;  // Skia does its own AA; MSAA on the default FB just costs.
        // read_current_rgba() reads back the default framebuffer outside the
        // rAF callback that drew it, which the browser is otherwise free to
        // have already cleared.
        attrs.preserveDrawingBuffer = EM_TRUE;
        attrs.premultipliedAlpha = EM_TRUE;

        gl_context_ = emscripten_webgl_create_context(selector_.c_str(), &attrs);
        if (gl_context_ <= 0) {
            runtime::log_error("SkiaSurface(WebGL): failed to create a WebGL2 context for '{}'",
                               selector_);
            return false;
        }
        if (!make_webgl_current() || !rebuild_context()) {
            runtime::log_error("SkiaSurface(WebGL): failed to initialize Ganesh");
            return false;
        }
        apply_canvas_size();

        emscripten_set_webglcontextlost_callback(selector_.c_str(), this, EM_FALSE,
                                                 &SkiaSurfaceGanesh::context_lost_cb);
        emscripten_set_webglcontextrestored_callback(selector_.c_str(), this, EM_FALSE,
                                                     &SkiaSurfaceGanesh::context_restored_cb);

        runtime::log_info("SkiaSurface(WebGL): Ganesh initialized on WebGL2 ('{}', {}x{} @{}x)",
                          selector_, width_, height_, scale_);
        return true;
    }

    void handle_context_lost() {
        lost_ = true;
        if (context_) {
            context_->abandonContext();
            clear_context_resources();
            context_.reset();
        }
    }

    void handle_context_restored() {
        if (!lost_) return;
        lost_ = false;
        if (make_webgl_current()) {
            apply_canvas_size();
            rebuild_context();
        }
    }

    canvas::Canvas* begin_frame() override {
        if (!make_webgl_current())
            return nullptr;
        if ((!context_ || ganesh_abandoned()) && !rebuild_context())
            return nullptr;

        // Images this frame draws are kept for it even past the byte budget.
        canvas::ImageFileCache::instance().begin_frame(context_.get());
        frame_surface_.reset();

        GrGLFramebufferInfo fb_info{};
        fb_info.fFBOID = 0;  // the canvas' default framebuffer
        fb_info.fFormat = GL_RGBA8;

        GrBackendRenderTarget target = GrBackendRenderTargets::MakeGL(
            static_cast<int>(pixel_width()),
            static_cast<int>(pixel_height()),
            /*sampleCnt*/ 0,
            kStencilBits,
            fb_info);

        const SkSurfaceProps props = canvas::surface_props_for(text_raster_policy_);
        frame_surface_ = SkSurfaces::WrapBackendRenderTarget(
            context_.get(), target,
            kBottomLeft_GrSurfaceOrigin, // GL's origin for the default framebuffer
            kRGBA_8888_SkColorType, SkColorSpace::MakeSRGB(), &props);

        SkCanvas* sk_canvas = nullptr;
        if (frame_surface_) {
            // The wrapped render target is rebuilt every frame, so its canvas
            // starts with an identity matrix and takes the HiDPI scale here.
            sk_canvas = frame_surface_->getCanvas();
            if (sk_canvas && scale_ != 1.0f) {
                sk_canvas->scale(scale_, scale_);
            }
        } else {
            runtime::log_warn("SkiaSurface(WebGL): WrapBackendRenderTarget failed — "
                              "falling back to the offscreen target");
            // The offscreen canvas is long-lived; create_offscreen_target()
            // already baked the scale into it.
            sk_canvas = offscreen_surface_ ? offscreen_surface_->getCanvas() : nullptr;
        }
        if (!sk_canvas || !is_available())
            return nullptr;

        canvas_ = std::make_unique<canvas::SkiaCanvas>(
            sk_canvas, /*recorder*/ nullptr, retained_layers_);
        canvas_->set_gpu_upload_context(context_.get());
        idle_trim_.note_frame(GpuIdleTrimSchedule::Clock::now());
        return canvas_.get();
    }

    FrameOutcome end_frame() override {
        PULP_TRACE_SCOPE_NAMED("gpu", "gpu_submit");
        canvas_.reset();
        if (!make_webgl_current() || !context_ || ganesh_abandoned())
            return last_outcome_ = FrameOutcome::recreate;

        const bool submitted = submit();
        if (!is_available())
            return last_outcome_ = FrameOutcome::recreate;
        if (!submitted)
            return last_outcome_ = FrameOutcome::failed;

        const auto trim_now = GpuIdleTrimSchedule::Clock::now();
        if (const auto age = idle_trim_.unused_age(trim_now); age && idle_trim_.due(trim_now))
            trim_gpu_resources(TrimLevel::unused_for(*age));
        return last_outcome_ = is_available() ? FrameOutcome::presented : FrameOutcome::recreate;
    }

    FrameOutcome last_frame_outcome() const override { return last_outcome_; }

    // The browser canvas element is always the presentation target — there is
    // no offscreen-by-design mode on this backend.
    bool has_presentable_target() const override { return true; }

    void resize(uint32_t width, uint32_t height, float scale) override {
        if (scale != scale_) {
            canvas_.reset();
            retained_layers_ =
                canvas::SkiaCanvas::create_retained_layer_store();
        }
        width_ = width;
        height_ = height;
        scale_ = scale;
        frame_surface_.reset();  // rewrapped at the new size on the next begin_frame()
        if (!make_webgl_current())
            return;
        apply_canvas_size();
        if (context_ && !ganesh_abandoned())
            create_offscreen_target();
    }

    void set_text_raster_policy(canvas::TextRasterPolicy policy) override {
        if (policy == text_raster_policy_)
            return;
        text_raster_policy_ = policy;
        // Retained layers hold text rasterized under the old preblend.
        canvas_.reset();
        retained_layers_ = canvas::SkiaCanvas::create_retained_layer_store();
        frame_surface_.reset(); // rewrapped with the new props on the next begin_frame()
        if (make_webgl_current() && context_ && !ganesh_abandoned())
            create_offscreen_target();
    }

    canvas::TextRasterPolicy text_raster_policy() const override {
        return text_raster_policy_;
    }

    bool read_current_rgba(std::vector<uint8_t>& pixels,
                           uint32_t& pixel_w,
                           uint32_t& pixel_h) override {
        if (!make_webgl_current() || !is_available())
            return false;
        SkSurface* source = frame_surface_ ? frame_surface_.get() : offscreen_surface_.get();
        if (!source)
            return false;

        canvas_.reset();
        if (!submit() || !is_available())
            return false;
        pixel_w = pixel_width();
        pixel_h = pixel_height();

        auto info = SkImageInfo::Make(static_cast<int>(pixel_w),
                                      static_cast<int>(pixel_h),
                                      kRGBA_8888_SkColorType,
                                      kPremul_SkAlphaType,
                                      SkColorSpace::MakeSRGB());
        const auto row_bytes = static_cast<size_t>(pixel_w) * 4u;
        pixels.resize(static_cast<size_t>(pixel_h) * row_bytes);

        SkPixmap pixmap(info, pixels.data(), row_bytes);
        auto image = source->makeImageSnapshot();
        if (!is_available())
            return false;
        if (image && image->readPixels(context_.get(), pixmap, 0, 0))
            return is_available();
        return is_available() && source->readPixels(pixmap, 0, 0) && is_available();
    }

    bool is_available() const override {
        return webgl_usable() && context_ && !ganesh_abandoned();
    }

    skgpu::graphite::Context* graphite_context() const override { return nullptr; }

    // WebGL2 exposes no timestamp queries, so there is no honest number to
    // report. The inspector renders "GPU timing unavailable".
    double gpu_render_time_ms() const override { return 0.0; }
    bool gpu_render_timing_available() const override { return false; }

    void trim_gpu_resources(TrimLevel level) override {
        if (canvas_ || !make_webgl_current() || !is_available())
            return;
        context_->checkAsyncWorkCompletion();
        if (!is_available())
            return;
        if (level.frees_everything())
            context_->freeGpuResources();
        else
            context_->performDeferredCleanup(level.idle());
    }

    // GrDirectContext has no budgeted-bytes query, so `budgeted` is the
    // cache's whole footprint, budgeted or not.
    GpuCacheBytes gpu_cache_bytes() const override {
        if (!is_available())
            return {};
        size_t bytes = 0;
        context_->getResourceCacheUsage(nullptr, &bytes);
        return {bytes, context_->getResourceCachePurgeableBytes()};
    }

    std::uint64_t idle_trim_count() const override {
        return idle_trim_.trims();
    }

  private:
#if defined(PULP_WEBUI_GANESH_TEST)
    friend int test_ganesh_recovery(SkiaSurfaceGanesh&);
#endif

    bool webgl_usable() const {
        return !lost_ && gl_context_ > 0 && !emscripten_is_webgl_context_lost(gl_context_);
    }

    bool make_webgl_current() const {
        return webgl_usable() &&
               emscripten_webgl_make_context_current(gl_context_) == EMSCRIPTEN_RESULT_SUCCESS;
    }

    bool ganesh_abandoned() const {
        return abandon_reason_.has_value() || context_->abandoned();
    }

    bool submit() {
        context_->flush();
        return is_available() && context_->submit();
    }

    void clear_context_resources() {
        canvas_.reset();
        retained_layers_.reset();
        frame_surface_.reset();
        offscreen_surface_.reset();
        canvas::ImageFileCache::instance().clear_backend(context_.get());
    }

    bool rebuild_context() {
        if (context_) {
            if (abandon_reason_) {
                runtime::log_warn("SkiaSurface(WebGL): Ganesh abandoned (reason {})",
                                  *abandon_reason_);
            } else {
                runtime::log_warn("SkiaSurface(WebGL): Ganesh abandoned");
            }
            clear_context_resources();
            context_.reset();
        }

        abandon_reason_.reset();
        GrContextOptions options;
#if SK_MILESTONE >= 161
        options.fContextWillAbandonContext = this;
        options.fContextWillAbandonProc = [](void* owner, GrContextAbandonReason reason) {
            // Skia still owns the stack that is abandoning the context.
            static_cast<SkiaSurfaceGanesh*>(owner)->abandon_reason_ = static_cast<int>(reason);
        };
#endif
        context_ = GrDirectContexts::MakeGL(GrGLInterfaces::MakeWebGL(), options);
        if (!context_)
            return false;

        retained_layers_ = canvas::SkiaCanvas::create_retained_layer_store();
        create_offscreen_target();
        return is_available();
    }

    // Returning EM_TRUE calls preventDefault() on the webglcontextlost event,
    // which is what tells the browser we WANT the context back (without it, no
    // webglcontextrestored event is ever fired).
    static EM_BOOL context_lost_cb(int, const void*, void* user_data) {
        static_cast<SkiaSurfaceGanesh*>(user_data)->handle_context_lost();
        return EM_TRUE;
    }
    static EM_BOOL context_restored_cb(int, const void*, void* user_data) {
        static_cast<SkiaSurfaceGanesh*>(user_data)->handle_context_restored();
        return EM_TRUE;
    }

    uint32_t pixel_width() const {
        return static_cast<uint32_t>(std::max(1, static_cast<int>(width_ * scale_)));
    }
    uint32_t pixel_height() const {
        return static_cast<uint32_t>(std::max(1, static_cast<int>(height_ * scale_)));
    }

    // The <canvas> backing store must be sized in device pixels; CSS sizing is
    // the page's job.
    void apply_canvas_size() {
        emscripten_set_canvas_element_size(selector_.c_str(),
                                           static_cast<int>(pixel_width()),
                                           static_cast<int>(pixel_height()));
    }

    void create_offscreen_target() {
        if (!context_) return;

        SkImageInfo info = SkImageInfo::MakeN32Premul(static_cast<int>(pixel_width()),
                                                      static_cast<int>(pixel_height()));
        const SkSurfaceProps props = canvas::surface_props_for(text_raster_policy_);
        offscreen_surface_ =
            SkSurfaces::RenderTarget(context_.get(), skgpu::Budgeted::kYes, info, 0, &props);

        if (offscreen_surface_ && scale_ != 1.0f) {
            offscreen_surface_->getCanvas()->scale(scale_, scale_);
        }
    }

    std::string selector_;
    uint32_t width_ = 0, height_ = 0;
    float scale_ = 1.0f;
    canvas::TextRasterPolicy text_raster_policy_ = canvas::TextRasterPolicy::legacy;

    EMSCRIPTEN_WEBGL_CONTEXT_HANDLE gl_context_ = 0;
    std::optional<int> abandon_reason_;
    sk_sp<GrDirectContext> context_;
    bool lost_ = false;   // true between webglcontextlost and webglcontextrestored
    FrameOutcome last_outcome_ = FrameOutcome::presented;
    GpuIdleTrimSchedule idle_trim_{GpuIdleTrimSchedule::Clock::now()};

    sk_sp<SkSurface> frame_surface_;
    sk_sp<SkSurface> offscreen_surface_;

    std::shared_ptr<canvas::SkiaCanvas::RetainedLayerStore> retained_layers_;
    std::unique_ptr<canvas::SkiaCanvas> canvas_;
};

#if defined(PULP_WEBUI_GANESH_TEST)
int test_ganesh_recovery(SkiaSurfaceGanesh& surface) {
    std::vector<uint8_t> pixels;
    uint32_t width = 0, height = 0;
    const auto draw = [&](uint8_t red) {
        auto* canvas = surface.begin_frame();
        if (!canvas)
            return false;
        canvas->set_fill_color(canvas::Color::rgba8(red, 0, 0));
        canvas->fill_rect(0, 0, 8, 8);
        return surface.end_frame() == FrameOutcome::presented &&
               surface.read_current_rgba(pixels, width, height) && width == 8 && height == 8 &&
               pixels.size() == 8 * 8 * 4 && pixels[0] == red && pixels[1] == 0 && pixels[2] == 0 &&
               pixels[3] == 255;
    };

    const auto original = surface.context_;
    if (!draw(64) || !draw(128) || surface.context_.get() != original.get())
        return 2;
    const auto original_layers = surface.retained_layers_;
    if (!surface.begin_frame())
        return 3;
    original->releaseResourcesAndAbandonContext();
    if (!surface.webgl_usable() || surface.is_available())
        return 4;
#if SK_MILESTONE >= 161
    if (surface.abandon_reason_ != static_cast<int>(GrContextAbandonReason::kClientRequested))
        return 5;
#endif
    if (surface.read_current_rgba(pixels, width, height))
        return 6;
    if (surface.end_frame() != FrameOutcome::recreate)
        return 7;
    if (!draw(192) || surface.context_.get() == original.get() ||
        surface.retained_layers_ == original_layers)
        return 8;
    return 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE int pulp_ui_test_ganesh_recovery() {
    SkiaSurfaceGanesh surface("#ganesh-test", 8, 8, 1.0f, canvas::TextRasterPolicy::legacy);
    if (!surface.init())
        return 1;
    return test_ganesh_recovery(surface);
}
#endif

std::unique_ptr<SkiaSurface> SkiaSurface::create_webgl(const WebGlConfig& config) {
    auto surface = std::make_unique<SkiaSurfaceGanesh>(
        config.canvas_selector ? config.canvas_selector : "#pulp", config.width, config.height,
        config.scale_factor, config.text_raster_policy);
    if (!surface->init()) return nullptr;
    return surface;
}

} // namespace pulp::render

#elif defined(__EMSCRIPTEN__)

namespace pulp::render {
std::unique_ptr<SkiaSurface> SkiaSurface::create_webgl(const WebGlConfig&) {
    return nullptr;
}
} // namespace pulp::render

#endif
