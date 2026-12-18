#include <pulp/canvas/skia_canvas.hpp>

#include "include/core/SkCanvas.h"
#include "include/core/SkSurface.h"

#include <emscripten/emscripten.h>

namespace {

constexpr int kWidth = 768;
constexpr int kHeight = 480;
sk_sp<SkSurface> surface;

} // namespace

extern "C" EMSCRIPTEN_KEEPALIVE const void* pulp_raster_benchmark_frame(int frame) {
    if (!surface) {
        surface = SkSurfaces::Raster(
            SkImageInfo::Make(kWidth, kHeight, kRGBA_8888_SkColorType, kPremul_SkAlphaType));
        if (!surface)
            return nullptr;
    }
    surface->getCanvas()->clear(SkColorSetRGB(20, 24, 32));
    pulp::canvas::SkiaCanvas canvas(surface->getCanvas());

    for (int panel = 0; panel < 6; ++panel) {
        const float x = 16.0f + (panel % 3) * 250.0f;
        const float y = 16.0f + (panel / 3) * 232.0f;
        canvas.save_layer(x - 10, y - 10, 246, 224, 1.0f, 4.0f + frame % 3);
        canvas.set_fill_color(pulp::canvas::Color::rgba(0.18f, 0.44f, 0.67f, 0.85f));
        canvas.fill_rounded_rect(x + frame % 5, y, 224, 200, 10);
        canvas.restore();

        for (int line = 0; line < 10; ++line) {
            canvas.set_font("Inter", 13.0f + line % 3);
            canvas.set_fill_color(pulp::canvas::Color::rgba(0.89f, 0.93f, 1.0f, 0.95f));
            canvas.fill_text("Frequency  12.5 kHz  -3.0 dB", x + 10, y + 20 + line * 18);
        }
    }

    SkPixmap pixels;
    if (!surface->peekPixels(&pixels) || pixels.rowBytes() != kWidth * 4)
        return nullptr;
    return pixels.addr();
}
