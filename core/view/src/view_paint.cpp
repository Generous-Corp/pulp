// View paint pipeline — extracted from view.cpp (WI-27 decomposition).
//
// Holds View::paint_all and its private paint helpers (apply_canvas_transforms,
// push_effect_layers / pop_effect_layers, paint_outset_shadows,
// apply_overflow_clip, apply_clip_path, paint_background_and_border,
// paint_children_in_order, paint_post_decorations, paint_content) plus the two
// file-local corner-path builders they use. Split out of the 2400-line view.cpp
// purely to move the paint monolith into its own TU — same directory precedent
// as text_editor_paint.cpp. All definitions are View:: members declared in
// view.hpp, so the move needs no friend decls or header churn.

#include <pulp/canvas/resource_counters.hpp>
#include <pulp/view/view.hpp>
#include "view_raster_cache.hpp"
#include <pulp/view/border_style.hpp>
#include <pulp/view/tracing_badge.hpp>
#include <pulp/view/capability_fallback.hpp>
#include <pulp/canvas/canvas.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>
#include <pulp/runtime/trace.hpp>
#ifndef NDEBUG
#include <pulp/view/continuous_frames.hpp>
#include <pulp/runtime/log.hpp>
#include <atomic>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::view {

namespace {
// Build a per-corner rounded-rect path on the canvas. When any
// of setBorderTopLeftRadius / TopRight / BottomLeft / BottomRight has been
// called on the View, the four corners can have independent radii — which
// the canvas's single-radius fill_rounded_rect / stroke_rounded_rect APIs
// cannot express on their own. We approximate each corner with a single
// cubic_to whose control magnitude is r * 0.55228 — the standard
// "kappa" approximation of a quarter-circle by a Bezier. Subclasses of
// Canvas that lack a real cubic_to fall back to line_to via the base class.
//
// Layout (TL, TR, BL, BR are clamped to half the box):
//
//      tl                 tr
//        +---------------+
//        |               |
//      bl|               |br
//        +---------------+
// How far past its own border box a view's OUTSET box-shadows reach, per side.
//
// A compositing layer's bounds are a CLIP, not a hint:
// `SkCanvas::saveLayer(&bounds, ...)` discards everything drawn outside them,
// and `paint_outset_shadows` draws INSIDE that layer because CSS puts a
// shadow in the element's own stacking context. So a layer sized to the border
// box erases every outset shadow the box has — silently, and only on the nodes
// that open a layer at all, which is why it hid until `mix-blend-mode:
// plus-lighter` started opening one.
//
// The extent is GEOMETRY, not a pad. A shadow's silhouette is the box grown by
// `spread` and translated by (offset_x, offset_y); the blur adds its own
// visible reach around that. The reach is `3 * sigma + 2` with
// `sigma = blur / 2`, which is not a guess twice over:
//
//   * `sigma = blur / 2` is what `skia_canvas_box_shadow.cpp:79` actually
//     rasterizes with, and it is MEASURED rather than assumed — a browser
//     oracle fitted it at six radii to ~0.2/255 (`D07-oracle.html`), refuting
//     the competing rule at every one.
//   * `3 * sigma + 2` is the same expression that file already uses to size
//     its own shadow cache (`:98`). Deriving a second, different number here
//     would let the layer clip ink the rasterizer had decided to draw.
//
// INSET shadows are excluded, and must be: an inset shadow paints inside the
// padding box by definition, so it cannot grow the layer. Counting its blur
// would inflate a layer on every node that has one, for no ink.
struct OutsetShadowExtent {
    float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
};

OutsetShadowExtent outset_shadow_extent(
    const std::vector<pulp::view::View::BoxShadow>& shadows) {
    OutsetShadowExtent e;
    for (const auto& s : shadows) {
        if (s.inset) continue;
        const float reach =
            s.blur > 0.0f ? std::ceil(1.5f * s.blur) + 2.0f : 0.0f;
        const float grow = s.spread + reach;
        e.left = std::max(e.left, grow - s.offset_x);
        e.right = std::max(e.right, grow + s.offset_x);
        e.top = std::max(e.top, grow - s.offset_y);
        e.bottom = std::max(e.bottom, grow + s.offset_y);
    }
    // A negative spread shrinks the silhouette; it can never pull the layer
    // inside the box, which would clip the box itself.
    e.left = std::max(0.0f, e.left);
    e.right = std::max(0.0f, e.right);
    e.top = std::max(0.0f, e.top);
    e.bottom = std::max(0.0f, e.bottom);
    return e;
}

void build_per_corner_rounded_rect_path(
    pulp::canvas::Canvas& canvas,
    float w, float h,
    float tl, float tr, float bl, float br) {
    const auto fitted =
        pulp::view::fit_corner_radii(w, h, pulp::view::CornerRadii::circular(tl, tr, br, bl));
    tl = fitted.tl_x;
    tr = fitted.tr_x;
    bl = fitted.bl_x;
    br = fitted.br_x;
    // Cubic kappa for quarter-circle approximation.
    constexpr float k = 0.5522847498f;

    canvas.begin_path();
    // Start at top edge after TL corner.
    canvas.move_to(tl, 0.0f);
    // Top edge → top-right corner.
    canvas.line_to(w - tr, 0.0f);
    if (tr > 0.0f)
        canvas.cubic_to(w - tr + tr * k, 0.0f,
                        w, tr - tr * k,
                        w, tr);
    // Right edge → bottom-right corner.
    canvas.line_to(w, h - br);
    if (br > 0.0f)
        canvas.cubic_to(w, h - br + br * k,
                        w - br + br * k, h,
                        w - br, h);
    // Bottom edge → bottom-left corner.
    canvas.line_to(bl, h);
    if (bl > 0.0f)
        canvas.cubic_to(bl - bl * k, h,
                        0.0f, h - bl + bl * k,
                        0.0f, h - bl);
    // Left edge → top-left corner.
    canvas.line_to(0.0f, tl);
    if (tl > 0.0f)
        canvas.cubic_to(0.0f, tl - tl * k,
                        tl - tl * k, 0.0f,
                        tl, 0.0f);
    canvas.close_path();
}

// iOS "continuous" corner shape (squircle / super-ellipse approximation).
// Apple's continuousCornerShape
// extends the corner curve to ~1.528R from each side of the vertex with
// a flatter cubic profile — visually smoother than the standard
// quarter-circle rounded corner. We approximate via:
//
//   • Extension factor 1.528 — how far the curve reaches along each edge
//   • Flatter kappa 0.85 — pulls the cubic control points further from
//     the vertex, producing the gentler curvature falloff that gives
//     the squircle its characteristic appearance.
//
// For a "max radius" (R == half-axis) the extension would otherwise
// overlap into the adjacent corner. Clamp at half-axis / extension to
// prevent path self-intersection (slightly more conservative than the
// circular path's half-axis clamp, but the squircle look needs the
// elongated curve to read correctly).
void build_continuous_corner_rounded_rect_path(
    pulp::canvas::Canvas& canvas,
    float w, float h,
    float tl, float tr, float bl, float br) {
    constexpr float extension = 1.528f;
    constexpr float k         = 0.85f;
    const float half_w = w * 0.5f;
    const float half_h = h * 0.5f;
    auto clamp = [&](float r) {
        const float lim = std::min(half_w, half_h) / extension;
        return std::max(0.0f, std::min(r, lim));
    };
    tl = clamp(tl);
    tr = clamp(tr);
    bl = clamp(bl);
    br = clamp(br);
    const float etl = tl * extension;
    const float etr = tr * extension;
    const float ebl = bl * extension;
    const float ebr = br * extension;

    canvas.begin_path();
    canvas.move_to(etl, 0.0f);
    canvas.line_to(w - etr, 0.0f);
    if (etr > 0.0f)
        canvas.cubic_to(w - etr + etr * k, 0.0f,
                        w, etr - etr * k,
                        w, etr);
    canvas.line_to(w, h - ebr);
    if (ebr > 0.0f)
        canvas.cubic_to(w, h - ebr + ebr * k,
                        w - ebr + ebr * k, h,
                        w - ebr, h);
    canvas.line_to(ebl, h);
    if (ebl > 0.0f)
        canvas.cubic_to(ebl - ebl * k, h,
                        0.0f, h - ebl + ebl * k,
                        0.0f, h - ebl);
    canvas.line_to(0.0f, etl);
    if (etl > 0.0f)
        canvas.cubic_to(0.0f, etl - etl * k,
                        etl - etl * k, 0.0f,
                        etl, 0.0f);
    canvas.close_path();
}
}  // namespace

// CSS radial sizing (css-images-3 §3.3). The ending shape is measured from the
// gradient's own centre, not the box's, so an off-centre `at` changes every
// radius — which is why a constant fraction of the box cannot stand in for any
// of these keywords.
//
// For an ellipse the two corner keywords are NOT the corner distance: the spec
// gives the ending ellipse the aspect ratio it would have under the matching
// `-side` keyword and then scales it until it passes through that corner.
// Substituting (dx, dy) into (dx/rx)^2 + (dy/ry)^2 = 1 with ry/rx = dy/dx makes
// both terms equal, so the scale factor is exactly sqrt(2) on each axis.
View::ResolvedRadial View::resolve_radial(const BackgroundGradient& g,
                                          float w, float h) {
    const float cx = g.x0 * w;
    const float cy = g.y0 * h;
    // Distances from the centre to each side, folded into a nearest and a
    // farthest per axis.
    const float near_x = std::min(std::fabs(cx), std::fabs(w - cx));
    const float near_y = std::min(std::fabs(cy), std::fabs(h - cy));
    const float far_x = std::max(std::fabs(cx), std::fabs(w - cx));
    const float far_y = std::max(std::fabs(cy), std::fabs(h - cy));
    constexpr float kSqrt2 = 1.41421356f;

    float rx = 0.0f, ry = 0.0f;
    switch (g.radial_size) {
        case BackgroundGradient::RadialSize::explicit_radii:
            rx = g.radial_rx * w + g.radial_rx_px;
            ry = g.radial_ry * h + g.radial_ry_px;
            break;
        case BackgroundGradient::RadialSize::closest_side:
            rx = g.radial_circle ? std::min(near_x, near_y) : near_x;
            ry = g.radial_circle ? std::min(near_x, near_y) : near_y;
            break;
        case BackgroundGradient::RadialSize::farthest_side:
            rx = g.radial_circle ? std::max(far_x, far_y) : far_x;
            ry = g.radial_circle ? std::max(far_x, far_y) : far_y;
            break;
        case BackgroundGradient::RadialSize::closest_corner:
            rx = g.radial_circle ? std::sqrt(near_x * near_x + near_y * near_y)
                                 : near_x * kSqrt2;
            ry = g.radial_circle ? rx : near_y * kSqrt2;
            break;
        case BackgroundGradient::RadialSize::farthest_corner:
            rx = g.radial_circle ? std::sqrt(far_x * far_x + far_y * far_y)
                                 : far_x * kSqrt2;
            ry = g.radial_circle ? rx : far_y * kSqrt2;
            break;
        case BackgroundGradient::RadialSize::max_side:
            rx = ry = g.radius * std::max(w, h);
            break;
    }
    // A zero radius makes the shader degenerate (Skia returns null, which
    // paints nothing at all). CSS treats a zero-size ending shape as the
    // smallest non-zero one, so clamp rather than drop the layer.
    rx = std::max(rx, 0.001f);
    ry = std::max(ry, 0.001f);
    return {cx, cy, rx, ry};
}

void View::apply_canvas_transforms(canvas::Canvas& canvas) {
    // CSS transforms: translate, rotate, scale, skew — around transform-origin
    bool has_transform = (scale_ != 1.0f || rotation_deg_ != 0 ||
                          translate_x_ != 0 || translate_y_ != 0 ||
                          skew_x_ != 0 || skew_y_ != 0);
    if (has_transform) {
        float ox = bounds_.width * origin_x_;
        float oy = bounds_.height * origin_y_;
        canvas.translate(ox, oy);

        // Apply translate
        if (translate_x_ != 0 || translate_y_ != 0)
            canvas.translate(translate_x_, translate_y_);

        // Apply rotation
        if (rotation_deg_ != 0)
            canvas.rotate(rotation_deg_ * 3.14159265f / 180.0f);

        // Apply scale
        if (scale_ != 1.0f)
            canvas.scale(scale_, scale_);

        // Skew is not applied on this scalar transform path. Skew-only views
        // still enter this block but render unchanged; callers needing true CSS
        // skew should use the affine transform matrix path below.

        canvas.translate(-ox, -oy);
    }

    // Full 2D affine transform matrix. Composed onto the current canvas matrix
    // via concat_transform so parent transforms still apply and children
    // inherit. Used by setTransform(id,a,b,c,d,e,f) from JS, including
    // translateX(-50%) centering.
    //
    // transform-origin applies to the matrix path only when the caller has
    // explicitly called setTransformOrigin. setTransform() call sites that
    // never touched the origin continue to get a plain concat. When an explicit
    // origin is set, the canvas op equivalent of "transform around origin
    // (ox, oy)" is
    //   translate(ox, oy) ; concat(M) ; translate(-ox, -oy).
    if (has_transform_matrix_) {
        const bool apply_origin = origin_explicit_;
        const float ox = bounds_.width  * origin_x_;
        const float oy = bounds_.height * origin_y_;
        if (apply_origin) canvas.translate(ox, oy);
        canvas.concat_transform(transform_matrix_a_, transform_matrix_b_,
                                transform_matrix_c_, transform_matrix_d_,
                                transform_matrix_e_, transform_matrix_f_);
        if (apply_origin) canvas.translate(-ox, -oy);
    }
}

namespace {

/// `View::FilterOp` in the shape the canvas layer verbs take. The two types
/// carry the same ten kinds and are kept separate so a canvas-side change is
/// not an ABI change for every View; the translation lives here once and
/// serves both the element layer (`filter`) and the backdrop layer
/// (`backdrop-filter`) rather than each keeping its own copy. The switch has
/// no `default:` so adding a kind to either enum surfaces here.
canvas::Canvas::FilterChainEntry to_canvas_filter_entry(const View::FilterOp& op) {
    using ViewK = View::FilterOp::Kind;
    using CanvK = canvas::Canvas::FilterChainEntry::Kind;
    canvas::Canvas::FilterChainEntry e{};
    switch (op.kind) {
    case ViewK::blur:
        e.kind = CanvK::blur;
        break;
    case ViewK::brightness:
        e.kind = CanvK::brightness;
        break;
    case ViewK::contrast:
        e.kind = CanvK::contrast;
        break;
    case ViewK::grayscale:
        e.kind = CanvK::grayscale;
        break;
    case ViewK::hue_rotate:
        e.kind = CanvK::hue_rotate;
        break;
    case ViewK::invert:
        e.kind = CanvK::invert;
        break;
    case ViewK::opacity:
        e.kind = CanvK::opacity;
        break;
    case ViewK::saturate:
        e.kind = CanvK::saturate;
        break;
    case ViewK::sepia:
        e.kind = CanvK::sepia;
        break;
    case ViewK::drop_shadow:
        e.kind = CanvK::drop_shadow;
        break;
    }
    e.amount = op.amount;
    e.angle_deg = op.angle_deg;
    e.ds_offset_x = op.ds_offset_x;
    e.ds_offset_y = op.ds_offset_y;
    e.ds_blur = op.ds_blur;
    e.ds_color = op.ds_color;
    return e;
}

std::vector<canvas::Canvas::FilterChainEntry>
to_canvas_filter_chain(const std::vector<View::FilterOp>& ops) {
    std::vector<canvas::Canvas::FilterChainEntry> chain;
    chain.reserve(ops.size());
    for (const auto& op : ops)
        chain.push_back(to_canvas_filter_entry(op));
    return chain;
}

// Paint runs inside a ScopedNoAlloc region, so a backdrop list, plus the blur
// and opacity steps push_effect_layers may append, is built on the stack. A
// longer list, which no design emits, goes to the heap rather than losing
// entries.
constexpr std::size_t kInlineBackdropChain = 16;

// Below one 8-bit level of coverage an element paints nothing, so its
// backdrop is not drawn either.
constexpr float kMinVisibleOpacity = 1.0f / 255.0f;

}  // namespace

View::EffectLayerState View::push_effect_layers(canvas::Canvas& canvas) {
    EffectLayerState state;

    // CSS `backdrop-filter: blur(N)`. A separate compositing layer
    // whose initial content is the parent surface blurred — sits BELOW the
    // widget's own opacity/filter layer so background, border, and children
    // composite over the frosted backdrop. Paired with the matching restore()
    // in pop_effect_layers.
    //
    // CSS opacity covers the element's whole rendering, the backdrop-filter
    // result included. Chrome draws the filtered backdrop at the element's
    // opacity and then the element over it at that opacity
    // (tools/import-validation/chrome_backdrop_opacity_oracle.py), so at
    // opacity 0 the layer is not opened at all, and below 1 the chain ends in
    // an opacity() step. An ancestor below opacity 1 needs nothing here: its
    // own layer is open beneath this one, which makes it the backdrop's root,
    // as it is in Chrome.
    const auto& backdrop_chain = backdrop_filter_chain();
    bool needs_backdrop_layer =
        opacity_ >= kMinVisibleOpacity && (!backdrop_chain.empty() || backdrop_blur() > 0.0f);
    if (needs_backdrop_layer) {
        if (!canvas.supports(canvas::CanvasCapability::backdrop_filter)) {
            warn_capability_fallback_once(
                canvas::CanvasCapability::backdrop_filter,
                "canvas backend has no backdrop-filter blur; backdrop-filter "
                "renders as an unblurred tint");
        }
        if (backdrop_chain.empty() && opacity_ >= 1.0f) {
            canvas.save_backdrop_filter(0, 0, bounds_.width, bounds_.height,
                                        backdrop_blur());
        } else {
            // A list beyond a bare blur — `saturate()`, `invert()`, a pair of
            // them — or any backdrop under opacity below 1. A backend without
            // the chain keeps whatever blur the list carries and drops the
            // rest, so the frosting survives but the tint and the fade do not;
            // say so rather than let it pass as faithful.
            if (!canvas.supports(
                    canvas::CanvasCapability::backdrop_filter_chain)) {
                warn_capability_fallback_once(
                    canvas::CanvasCapability::backdrop_filter_chain,
                    "canvas backend does not honor backdrop-filter color ops; "
                    "backdrop-filter collapses to its blur");
            }
            std::array<canvas::Canvas::FilterChainEntry, kInlineBackdropChain> inline_chain{};
            std::vector<canvas::Canvas::FilterChainEntry> long_chain;
            canvas::Canvas::FilterChainEntry* chain = inline_chain.data();
            if (backdrop_chain.size() + 2 > inline_chain.size()) {
                long_chain.resize(backdrop_chain.size() + 2);
                chain = long_chain.data();
            }
            int count = 0;
            for (const auto& op : backdrop_chain)
                chain[count++] = to_canvas_filter_entry(op);
            if (backdrop_chain.empty()) {
                chain[count].kind = canvas::Canvas::FilterChainEntry::Kind::blur;
                chain[count++].amount = backdrop_blur();
            }
            if (opacity_ < 1.0f) {
                chain[count].kind = canvas::Canvas::FilterChainEntry::Kind::opacity;
                chain[count++].amount = opacity_;
            }
            canvas.save_backdrop_filter_chain(0, 0, bounds_.width, bounds_.height, chain, count);
        }
    }
    state.backdrop_pushed = needs_backdrop_layer;
    // Spans the whole backdrop layer, because the cost lands at restore() --
    // that is when the blurred parent surface is composited -- not here at
    // save(). Ended in pop_effect_layers, after that restore. Layers are the
    // expensive canvas op (O(pixels x radius)) and there are tens per frame,
    // not thousands, so instrumenting them is bounded by construction.
    if (needs_backdrop_layer) {
        PULP_TRACE_BEGIN_ARGS("canvas", "backdrop_layer", "w", bounds_.width, "h", bounds_.height,
                              "blur", backdrop_blur());
    }

    // Compositing layer for opacity, blur, or post-effects.
    // Both the outset box-shadow and the overflow clip must be pushed after
    // this saveLayer so that the view's own opacity / filter layer contains
    // them; otherwise CSS opacity stacking can be wrong and subsequent
    // child-layer content can be masked on some Skia paths.
    // `mix-blend-mode` forces a saveLayer the same way opacity / filter does so
    // the subtree composites back through the requested blend mode at restore()
    // time. Default `BlendMode::normal` is a paint-time no-op (kSrcOver) and
    // stays out of `needs_layer`.
    const bool needs_blend_layer = has_non_default_blend_mode();
    // CSS mask-image opens a compositing layer so the masked subtree paints
    // into an offscreen buffer that the mask shader composites against via
    // kDstIn at restore time.
    const bool needs_mask_layer = !mask_image().empty() && mask_image() != "none";
    bool needs_layer = (opacity_ < 1.0f) || (filter_blur_ > 0.0f)
                       || !filter_chain_.empty() || needs_layer_
                       || (effect_ && effect_->needs_layer())
                       || needs_blend_layer
                       || needs_mask_layer;
    // A blur spreads past the box it is drawn in, so a layer sized to the box
    // clips it — a bloom comes out with a straight cut down one side, which
    // reads as a rendering bug rather than a soft edge. Skia's blur reaches
    // about three sigma and CSS defines sigma as half the stated radius, so
    // one and a half radii covers the visible tail; two is used here so the
    // rounding never lands inside it.
    const float blur_pad = filter_blur_ > 0.0f ? filter_blur_ * 2.0f : 0.0f;

    // The layer must also contain the view's OUTSET shadows, which paint
    // inside it. Sized to the box, it deletes them: a node carrying both a
    // blend mode and an outset shadow lost the shadow entirely, and nothing
    // in the corpus had exposed it because no node that opened a layer had a
    // shadow until `plus-lighter` started opening one. The four sides are
    // resolved independently because an OFFSET shadow is not symmetric.
    const OutsetShadowExtent shadow_pad = outset_shadow_extent(shadows_);
    const float pad_l = blur_pad + shadow_pad.left;
    const float pad_t = blur_pad + shadow_pad.top;
    const float pad_r = blur_pad + shadow_pad.right;
    const float pad_b = blur_pad + shadow_pad.bottom;
    // A browser capture records the final device-grid paint rectangle for each
    // box while retaining fractional layout bounds for descendants and hit
    // testing.  A plain opacity layer must use that same snapped rectangle or
    // a child whose ink starts on the snapped edge is clipped by the stale
    // fractional layer.  Keep masks, filters, blends, backdrops and custom
    // effects on their logical bounds because those APIs use the layer rect as
    // their coordinate space.  Resizing those layers would change mask
    // geometry or filter extent rather than merely admitting the painted edge.
    const bool captured_opacity_layer =
        has_captured_box_paint_rect() && opacity_ < 1.0f && !needs_backdrop_layer &&
        !needs_mask_layer && !needs_blend_layer && filter_blur_ <= 0.0f &&
        filter_chain_.empty() && !(effect_ && effect_->needs_layer());
    const Rect layer_paint = captured_opacity_layer ? self_paint_bounds() : local_bounds();
    const float layer_x = layer_paint.x - pad_l;
    const float layer_y = layer_paint.y - pad_t;
    const float layer_w = layer_paint.width + pad_l + pad_r;
    const float layer_h = layer_paint.height + pad_t + pad_b;

    // How many layers we pushed, so we pop exactly that many below. Only an
    // effect can push more than one (EffectChain pushes one per child); every
    // other path pushes a single layer.
    //
    // The effect branch is gated on effect_->needs_layer(), not merely on
    // effect_ being set: an effect that wants no layer (an empty EffectChain)
    // must not swallow the layer that opacity / blur / blend / mask still need.
    int layers_pushed = 0;
    if (needs_layer) {
        if (effect_ && effect_->needs_layer()) {
            if (!canvas.supports(canvas::CanvasCapability::sksl_post_effect)) {
                warn_capability_fallback_once(
                    canvas::CanvasCapability::sksl_post_effect,
                    "canvas backend cannot execute SkSL post-effects; view "
                    "effects render as a plain layer");
            }
            effect_->configure_layer(canvas, 0, 0, bounds_.width, bounds_.height);
            layers_pushed = effect_->layer_count();
        } else if (needs_mask_layer) {
            // CSS mask-image + mask-size composite. SkiaCanvas opens a layer
            // and queues a mask shader; restore() applies the mask via
            // SkBlendMode::kDstIn before closing. RecordingCanvas / CG /
            // fallback backends route through the default implementation,
            // which collapses to plain save_layer and bypasses the mask. The
            // mask layer takes precedence over filter / blend wraps here
            // because the mask is the outermost composite per CSS Masking
            // Module Level 1; nested filter/blend belongs inside the masked
            // content.
            if (!canvas.supports(canvas::CanvasCapability::mask_layer)) {
                warn_capability_fallback_once(
                    canvas::CanvasCapability::mask_layer,
                    "canvas backend cannot apply mask layers; mask-image "
                    "collapses to a plain layer (mask ignored)");
            }
            // Deliberately NOT grown by the shadow extent. A mask's own
            // coordinate space is the layer rect, so widening it would resize
            // and re-anchor the mask image rather than admit more ink. A masked
            // node with an outset shadow still loses the shadow; fixing that
            // means giving the mask an explicit origin, which is its own
            // change.
            canvas.save_layer_with_mask(0, 0, bounds_.width, bounds_.height,
                                         opacity_, mask_image(), mask_size());
        } else if (!filter_chain_.empty()) {
            // Full CSS filter chain. Translate View::FilterOp into
            // canvas::FilterChainEntry and hand off to the canvas backend;
            // Skia composes via SkImageFilters, CG falls back to blur-only.
            if (!canvas.supports(canvas::CanvasCapability::filter_chain)) {
                warn_capability_fallback_once(
                    canvas::CanvasCapability::filter_chain,
                    "canvas backend does not honor CSS filter color ops; "
                    "filter chain collapses to blur/opacity only");
            }
            // A node may carry BOTH, and the branch below is an `else if`, so
            // taking this one used to drop the blend mode entirely. That is
            // not a subtle loss: the idiom it breaks is a blurred bloom set to
            // `screen` or `plus-lighter` over a dark panel, which is how these
            // designs make light. Composited with plain source-over instead,
            // the bloom stops adding light and simply paints over everything —
            // a big soft WHITE blob across the artwork. It reads as a broken
            // renderer, and it is the single most destructive thing that can
            // happen to a dark panel.
            //
            // Two layers, in the order CSS defines: filter applies to the
            // element, THEN the filtered result is blended with the backdrop.
            // So the blend layer is the outer one. `layers_pushed` is what the
            // restore below pops, so counting both keeps the stack balanced.
            if (needs_blend_layer) {
                canvas.save_layer_with_blend(layer_x, layer_y, layer_w, layer_h,
                                             1.0f, 0.0f, mix_blend_mode_);
                ++layers_pushed;
            }
            // The INNER filter layer takes the same bounds. Growing only the
            // outer one would leave the shadow clipped by this one instead,
            // which looks like the fix not working rather than like a second
            // clip. A filter applies to the element's whole rendering, shadow
            // included, so admitting it here is also what CSS asks for.
            const auto chain = to_canvas_filter_chain(filter_chain_);
            canvas.save_layer_with_filters(layer_x, layer_y, layer_w, layer_h,
                                            opacity_, chain.data(),
                                            static_cast<int>(chain.size()));
            ++layers_pushed;
        } else if (needs_blend_layer) {
            // saveLayer with explicit blend mode for CSS / RN `mix-blend-mode`.
            canvas.save_layer_with_blend(layer_x, layer_y, layer_w, layer_h,
                                         opacity_, filter_blur_, mix_blend_mode_);
        } else {
            // Not blend-specific. An opacity or blur layer sized to the box
            // clipped its outset shadows the same way; blend is only where it
            // was noticed, because it is the one layer whose visual signature
            // makes a missing halo obvious.
            canvas.save_layer(layer_x, layer_y, layer_w, layer_h,
                              opacity_, filter_blur_);
        }
        // Every branch above except the effect chain and the filter branch
        // pushes exactly one layer, and those two count their own.
        if (layers_pushed == 0) layers_pushed = 1;
    }
    state.layers_pushed = layers_pushed;
    // One span for the group rather than one per layer: an EffectChain can
    // push several, and the count is an argument you can query on, so a span
    // each would multiply cardinality without telling you anything the count
    // does not. Nests inside the backdrop span above, matching the save order.
    if (layers_pushed > 0) {
        PULP_TRACE_BEGIN_ARGS("canvas", "effect_layer", "layers", layers_pushed, "w", layer_w, "h",
                              layer_h, "blur", filter_blur());
    }
    return state;
}

void View::pop_effect_layers(canvas::Canvas& canvas,
                             const EffectLayerState& layers) {
    // End compositing layer(s) — each restore pops one saveLayer, compositing
    // the subtree back through that layer's filter / opacity. An EffectChain
    // pushes one layer per effect, so pop what we actually pushed rather than
    // assuming one.
    for (int i = 0; i < layers.layers_pushed; ++i)
        canvas.restore();
    // Closed AFTER the restores, so the span contains the compositing work
    // rather than just the bookkeeping. Balances the BEGIN in
    // push_effect_layers; both run on the paint thread.
    if (layers.layers_pushed > 0)
        PULP_TRACE_END("canvas");

    // End backdrop-filter layer. Composites the widget's own
    // opacity layer over the blurred parent backdrop.
    if (layers.backdrop_pushed) {
        canvas.restore();
        PULP_TRACE_END("canvas");
    }
}

void View::paint_outset_shadows(canvas::Canvas& canvas) {
    // Outset drop shadows paint inside the compositing layer so the view's
    // opacity / filter / backdrop applies to them (CSS spec — shadows are
    // part of the element's stacking context). The shadow blur halo can
    // still extend past the box bounds when overflow is visible; when
    // overflow is hidden, the clip below limits the halo to the bounds
    // — same behavior browsers exhibit for clipped boxes. Inset shadows
    // paint later, on top of the content, see below.
    //
    // CSS paints a shadow list back-to-front: the FIRST layer in the
    // declaration ends up nearest the viewer, so the list is walked in
    // reverse and each layer paints over the one behind it. Order is
    // load-bearing whenever layers overlap — a soft wide halo declared
    // first must not bury the tight dark contact shadow declared after it.
    if (!shadows_.empty()) {
        const float eff_r = effective_corner_radius(bounds_.width, bounds_.height);
        for (auto it = shadows_.rbegin(); it != shadows_.rend(); ++it) {
            if (it->inset) continue;
            canvas.draw_box_shadow(0, 0, bounds_.width, bounds_.height,
                                   it->offset_x, it->offset_y,
                                   it->blur, it->spread,
                                   it->color, /*inset=*/false, eff_r);
        }
    }
}

void View::apply_overflow_clip(canvas::Canvas& canvas) {
    // Clip only when overflow:hidden / overflow:scroll is explicitly
    // opted into. Default is overflow:visible (CSS default)
    // so absolutely-positioned popover/dropdown children that extend
    // outside the parent's content bounds still paint. `scroll` clips
    // the painted box like `hidden` per CSS spec; it additionally offsets
    // its children by the scroll position, so this clip is what keeps the
    // scrolled-away content from painting over the surrounding UI. A
    // scrollbar layer is still ScrollView's job — a bare `overflow: scroll`
    // container scrolls by wheel without painting chrome.
    if (overflow_ == Overflow::hidden || overflow_ == Overflow::scroll) {
        // Marker overflow tolerance. Common imported-design pattern: an XY pad
        // or similar drag-driven widget sets overflow:hidden on the container
        // and positions a circular dot at left:cx-r, top:cy-r where (cx,cy) is
        // the value-driven center. At edge values (0 or 1) half the dot sits
        // outside the container's content bounds and gets chopped by the strict
        // CSS clip. Detect circle-markers (position:absolute, near-square
        // bounds with border-radius >= 40% of the smaller dimension) and expand
        // the clip rect just enough to admit them. Non-marker children still
        // clip normally because they don't match the circle heuristic.
        //
        // This is an import-only accommodation, so the heuristic — and its
        // O(children) per-frame scan — runs only when a container opted in via
        // set_clip_marker_tolerance(). Native/authored trees keep the strict CSS
        // `overflow:hidden` clip and pay nothing for a feature they don't use.
        float marker_pad = 0.0f;
        if (clip_marker_tolerance_) {
          for (const auto& child : children_) {
            if (!child || !child->visible_) continue;
            if (child->position_ != Position::absolute) continue;
            const auto& cb = child->bounds_;
            if (cb.width <= 0 || cb.height <= 0) continue;
            const float min_dim = std::min(cb.width, cb.height);
            const float max_dim = std::max(cb.width, cb.height);
            // Approximate-circle test: aspect close to 1, corner
            // radius close to half the smaller dim.
            const float aspect = (max_dim > 0) ? (min_dim / max_dim) : 0.0f;
            const float br = child->effective_corner_radius(cb.width, cb.height);
            if (aspect < 0.7f) continue;            // not close to square
            if (br < min_dim * 0.4f) continue;      // not visually circular
            // How far the child extends past each edge.
            const float right_over  = std::max(0.0f, cb.x + cb.width  - bounds_.width);
            const float bottom_over = std::max(0.0f, cb.y + cb.height - bounds_.height);
            const float left_over   = std::max(0.0f, -cb.x);
            const float top_over    = std::max(0.0f, -cb.y);
            marker_pad = std::max({marker_pad, right_over, bottom_over,
                                              left_over, top_over});
          }
        }
        const float clip_w = bounds_.width, clip_h = bounds_.height;
        // A uniform radius (setCornerRadius "All" -> set_border_radius) lives in
        // corner_radius_, read by effective_corner_radius; the per-corner setters
        // fill corner_radii_[]. The rounded clip has to honour BOTH, else a card
        // rounded via the common uniform path clips square. Take the larger of
        // each per-corner value and the uniform base, matching how a background
        // painted with either path rounds.
        const float uni_r = effective_corner_radius(clip_w, clip_h);
        float ctl = std::max(effective_corner_radius_tl(clip_w, clip_h), uni_r);
        float ctr = std::max(effective_corner_radius_tr(clip_w, clip_h), uni_r);
        float cbl = std::max(effective_corner_radius_bl(clip_w, clip_h), uni_r);
        float cbr = std::max(effective_corner_radius_br(clip_w, clip_h), uni_r);
        const bool rounded_clip =
            marker_pad <= 0.0f &&
            (ctl > 0.5f || ctr > 0.5f || cbl > 0.5f || cbr > 0.5f);
        if (marker_pad > 0.0f) {
            canvas.clip_rect(-marker_pad, -marker_pad,
                             bounds_.width  + 2.0f * marker_pad,
                             bounds_.height + 2.0f * marker_pad);
        } else if (rounded_clip) {
            // A rounded frame must clip to its ROUNDED box, not a square: CSS
            // overflow:hidden with border-radius clips to the rounded border box,
            // so a square clip saws the corners off (an imported card lost its
            // rounded top and bottom once it opted into clip). Clip to the same
            // rounded rect the background paints, its radii fitted the same way
            // so a large radius cannot self-cross the path.
            const auto fitted =
                fit_corner_radii(clip_w, clip_h, CornerRadii::circular(ctl, ctr, cbr, cbl));
            ctl = fitted.tl_x;
            ctr = fitted.tr_x;
            cbl = fitted.bl_x;
            cbr = fitted.br_x;
            std::ostringstream d;
            d << "M " << ctl << " 0"
              << " H " << (clip_w - ctr) << " A " << ctr << " " << ctr << " 0 0 1 " << clip_w << " " << ctr
              << " V " << (clip_h - cbr) << " A " << cbr << " " << cbr << " 0 0 1 " << (clip_w - cbr) << " " << clip_h
              << " H " << cbl << " A " << cbl << " " << cbl << " 0 0 1 0 " << (clip_h - cbl)
              << " V " << ctl << " A " << ctl << " " << ctl << " 0 0 1 " << ctl << " 0 Z";
            if (!canvas.supports(canvas::CanvasCapability::clip_path_svg)) {
                warn_capability_fallback_once(
                    canvas::CanvasCapability::clip_path_svg,
                    "canvas backend has no SVG-path clip; rounded overflow "
                    "clip and clip-path silently do not clip");
            }
            canvas.clip_path_svg(d.str());
        } else {
            canvas.clip_rect(0, 0, bounds_.width, bounds_.height);
        }
    }

}

void View::apply_clip_path(canvas::Canvas& canvas) {
    // CSS `clip-path: path("...")`. The View's local coordinate space is
    // (0,0)→(bounds_.width, bounds_.height) at this point, so the SVG-path-d
    // string is interpreted in the border-box coordinate space. The Skia
    // backend parses via SkPath::FromSVGString and intersects the canvas clip;
    // RecordingCanvas captures a `clip_path_svg` command for tests; backends
    // without a path parser silently no-op. The clip is released by the
    // matching `canvas.restore()` at the end of paint_all; the outer
    // `canvas.save()` at function entry already covers it.
    if (!clip_path().empty()) {
        if (!canvas.supports(canvas::CanvasCapability::clip_path_svg)) {
            warn_capability_fallback_once(
                canvas::CanvasCapability::clip_path_svg,
                "canvas backend has no SVG-path clip; rounded overflow "
                "clip and clip-path silently do not clip");
        }
        canvas.clip_path_svg(clip_path());
    }
}

namespace {

// CSS `background-size` resolved against a box: the size of the tile each
// background-image layer paints into. `background-repeat` decides how many
// copies follow, and it collapses into the same two numbers — an axis that
// does not repeat keeps the element's own extent, so the tile loop below emits
// exactly one row or column there without a second concept.
//
// Only the LENGTH and PERCENTAGE forms resolve here. `cover` / `contain` /
// `auto` size a layer against its INTRINSIC dimensions, and CSS gives a
// gradient none — so for the gradient stack all three mean "the element's own
// box", which is a single untiled pass and exactly what this path did before
// tiling existed.
struct BackgroundTile {
    float w = 0.0f, h = 0.0f;
    bool repeat_x = true, repeat_y = true;
    bool valid = true;
};

struct BackgroundPosition {
    float x = 0.0f, y = 0.0f;
    bool supported = true;
};

constexpr bool css_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string_view trim_css(std::string_view value) {
    while (!value.empty() && css_space(value.front())) value.remove_prefix(1);
    while (!value.empty() && css_space(value.back())) value.remove_suffix(1);
    return value;
}

// CSS background-* properties are lists aligned by image-layer index. The
// parser returns a view into the stored style string rather than allocating a
// vector while painting inside View::paint_all's ScopedNoAlloc region.
std::string_view background_layer_value(std::string_view css,
                                        std::size_t layer_index) {
    css = trim_css(css);
    if (css.empty()) return {};
    std::size_t count = 1;
    int depth = 0;
    for (const char c : css) {
        if (c == '(') ++depth;
        else if (c == ')' && depth > 0) --depth;
        else if (c == ',' && depth == 0) ++count;
    }
    const std::size_t wanted = layer_index % count;
    std::size_t start = 0, current = 0;
    depth = 0;
    for (std::size_t i = 0; i < css.size(); ++i) {
        const char c = css[i];
        if (c == '(') ++depth;
        else if (c == ')' && depth > 0) --depth;
        else if (c == ',' && depth == 0) {
            if (current == wanted) return trim_css(css.substr(start, i - start));
            ++current;
            start = i + 1;
        }
    }
    return trim_css(css.substr(start));
}

struct CssWords {
    std::string_view first, second, third, fourth;
    bool too_many = false;
};

CssWords css_words(std::string_view value) {
    CssWords result;
    value = trim_css(value);
    for (int index = 0; !value.empty(); ++index) {
        std::size_t end = 0;
        int depth = 0;
        while (end < value.size()) {
            const char c = value[end];
            if (c == '(') ++depth;
            else if (c == ')') {
                if (depth == 0) { result.too_many = true; return result; }
                --depth;
            } else if (css_space(c) && depth == 0) {
                break;
            }
            ++end;
        }
        if (depth != 0) { result.too_many = true; return result; }
        const std::string_view word = value.substr(0, end);
        if (index == 0) result.first = word;
        else if (index == 1) result.second = word;
        else if (index == 2) result.third = word;
        else if (index == 3) result.fourth = word;
        else { result.too_many = true; return result; }
        if (end == value.size()) break;
        value = trim_css(value.substr(end + 1));
    }
    return result;
}

std::optional<float> css_number(std::string_view value) {
    if (value.empty()) return std::nullopt;
    std::size_t i = 0;
    bool negative = false;
    if (value[i] == '+' || value[i] == '-') negative = value[i++] == '-';
    const std::size_t whole_start = i;
    float whole = 0.0f;
    while (i < value.size() && value[i] >= '0' && value[i] <= '9')
        whole = whole * 10.0f + static_cast<float>(value[i++] - '0');
    const bool has_whole = i != whole_start;
    float fraction = 0.0f, divisor = 1.0f;
    bool has_fraction = false;
    if (i < value.size() && value[i] == '.') {
        ++i;
        const std::size_t fraction_start = i;
        while (i < value.size() && value[i] >= '0' && value[i] <= '9') {
            fraction = fraction * 10.0f + static_cast<float>(value[i++] - '0');
            divisor *= 10.0f;
        }
        has_fraction = i != fraction_start;
        // A leading decimal point is valid CSS (`.5px`), but a bare or
        // trailing point is not (`.` / `1.`).
        if (!has_fraction) return std::nullopt;
    }
    if (i != value.size() || (!has_whole && !has_fraction))
        return std::nullopt;
    const float result = whole + fraction / divisor;
    if (!std::isfinite(result)) return std::nullopt;
    return negative ? -result : result;
}

// One `background-size` component in pixels, against `extent`. A keyword or a
// unit this does not read returns nullopt, which drops the whole declaration
// rather than tiling one axis on a guess.
std::optional<float> background_size_axis(std::string_view tok, float extent) {
    if (tok.empty() || !std::isfinite(extent)) return std::nullopt;
    if (tok.back() == '%') {
        const auto v = css_number(tok.substr(0, tok.size() - 1));
        if (!v) return std::nullopt;
        const float resolved = *v * 0.01f * extent;
        return std::isfinite(resolved) ? std::optional<float>(resolved) : std::nullopt;
    }
    if (tok.size() > 2 && tok.substr(tok.size() - 2) == "px")
        return css_number(tok.substr(0, tok.size() - 2));
    return std::nullopt;
}

BackgroundTile resolve_background_tile(std::string_view size_css,
                                       std::string_view repeat_css,
                                       float box_w, float box_h) {
    BackgroundTile tile;
    if (box_w <= 0.0f || box_h <= 0.0f) { tile.valid = false; return tile; }
    const CssWords repeat = css_words(repeat_css);
    const auto repeat_axis = [](std::string_view value) -> std::optional<bool> {
        if (value.empty() || value == "repeat") return true;
        if (value == "no-repeat") return false;
        return std::nullopt;  // round/space require distribution arithmetic
    };
    if (repeat.too_many || !repeat.third.empty()) {
        tile.valid = false;
        return tile;
    }
    if (repeat.first == "repeat-x") {
        if (!repeat.second.empty()) { tile.valid = false; return tile; }
        tile.repeat_y = false;
    } else if (repeat.first == "repeat-y") {
        if (!repeat.second.empty()) { tile.valid = false; return tile; }
        tile.repeat_x = false;
    } else {
        const auto x = repeat_axis(repeat.first);
        const auto y = repeat_axis(repeat.second.empty() ? repeat.first : repeat.second);
        if (!x || !y) { tile.valid = false; return tile; }
        tile.repeat_x = *x;
        tile.repeat_y = *y;
    }

    // CSS gradients have no intrinsic size: omitted/auto background-size is
    // one element-sized image. Retain that geometry rather than treating it as
    // "no tile" so a non-zero background-position can still phase repeat or
    // clip a no-repeat layer correctly.
    tile.w = box_w;
    tile.h = box_h;
    if (size_css.empty() || size_css == "auto" || size_css == "auto auto" ||
        size_css == "contain" || size_css == "cover")
        return tile;

    const CssWords parts = css_words(size_css);
    if (parts.first.empty() || parts.too_many || !parts.third.empty()) {
        tile.valid = false;
        return tile;
    }

    const auto w = parts.first == "auto" ? std::optional<float>(box_w)
                                          : background_size_axis(parts.first, box_w);
    // A single value sizes the x axis and leaves y `auto`, which for a gradient
    // is the element's own height.
    const auto h = !parts.second.empty()
        ? (parts.second == "auto" ? std::optional<float>(box_h)
                                    : background_size_axis(parts.second, box_h))
        : std::optional<float>(box_h);
    if (!w || !h || !(*w > 0.0f) || !(*h > 0.0f)) {
        tile.valid = false;
        return tile;
    }
    tile.w = *w;
    tile.h = *h;
    return tile;
}

// One axis of a positioned background image. Percentages are relative to the
// leftover space after the image is sized, which is distinct from the
// background-size percentage basis (the positioning area itself).
std::optional<float> background_position_axis(std::string_view token,
                                              float box_extent,
                                              float tile_extent,
                                              bool horizontal) {
    token = trim_css(token);
    if (token.empty() || !std::isfinite(box_extent) || !std::isfinite(tile_extent))
        return std::nullopt;
    if (token.size() > 6 && token.substr(0, 5) == "calc(" && token.back() == ')') {
        const std::string_view body = trim_css(token.substr(5, token.size() - 6));
        float total = 0.0f;
        std::size_t start = 0;
        float sign = 1.0f;
        while (start < body.size()) {
            while (start < body.size() && css_space(body[start])) ++start;
            if (start == body.size()) return std::nullopt;
            if (body[start] == '+' || body[start] == '-') {
                sign = body[start] == '-' ? -1.0f : 1.0f;
                ++start;
                while (start < body.size() && css_space(body[start])) ++start;
            }
            std::size_t end = start;
            while (end < body.size() && body[end] != '+' && body[end] != '-') ++end;
            // CSS calc requires whitespace around binary +/-. Without it,
            // `100%-2px` is not a valid expression and must not be treated
            // as the visually different `100% - 2px`.
            if (end < body.size() &&
                (end == 0 || !css_space(body[end - 1]) ||
                 end + 1 == body.size() || !css_space(body[end + 1])))
                return std::nullopt;
            const auto term = background_position_axis(trim_css(body.substr(start, end - start)),
                                                       box_extent, tile_extent, horizontal);
            if (!term) return std::nullopt;
            total += sign * *term;
            if (!std::isfinite(total)) return std::nullopt;
            sign = 1.0f;
            start = end;
        }
        return total;
    }
    if (token.back() == '%') {
        const auto value = css_number(token.substr(0, token.size() - 1));
        if (!value) return std::nullopt;
        const float resolved = *value * 0.01f * (box_extent - tile_extent);
        return std::isfinite(resolved) ? std::optional<float>(resolved) : std::nullopt;
    }
    if (token.size() > 2 && token.substr(token.size() - 2) == "px")
        return css_number(token.substr(0, token.size() - 2));
    // CSS permits the unitless zero in a length position (`0 0`), which is
    // what Chromium serializes for the first Dilla checkerboard layer.
    if (const auto value = css_number(token); value && *value == 0.0f)
        return 0.0f;
    if ((horizontal && token == "left") || (!horizontal && token == "top"))
        return 0.0f;
    if (token == "center") return (box_extent - tile_extent) * 0.5f;
    if ((horizontal && token == "right") || (!horizontal && token == "bottom"))
        return box_extent - tile_extent;
    return std::nullopt;
}

bool horizontal_edge(std::string_view token) {
    return token == "left" || token == "right";
}

bool vertical_edge(std::string_view token) {
    return token == "top" || token == "bottom";
}

std::optional<float> background_edge_offset(std::string_view edge,
                                            std::string_view offset,
                                            float box_extent,
                                            float tile_extent,
                                            bool horizontal) {
    const auto amount = background_position_axis(offset, box_extent, tile_extent, horizontal);
    if (!amount) return std::nullopt;
    if ((horizontal && edge == "left") || (!horizontal && edge == "top"))
        return *amount;
    if ((horizontal && edge == "right") || (!horizontal && edge == "bottom"))
        return box_extent - tile_extent - *amount;
    return std::nullopt;
}

BackgroundPosition resolve_background_position(std::string_view position_css,
                                               float box_w, float box_h,
                                               float tile_w, float tile_h) {
    BackgroundPosition position;
    if (position_css.empty()) return position;
    const CssWords words = css_words(position_css);
    if (words.first.empty() || words.too_many) { position.supported = false; return position; }
    if (!words.fourth.empty()) {
        const std::string_view edges[] = {words.first, words.third};
        const std::string_view offsets[] = {words.second, words.fourth};
        bool saw_x = false, saw_y = false;
        for (int i = 0; i < 2; ++i) {
            if (horizontal_edge(edges[i])) {
                if (saw_x) { position.supported = false; return position; }
                const auto x = background_edge_offset(edges[i], offsets[i], box_w, tile_w, true);
                if (!x) { position.supported = false; return position; }
                position.x = *x;
                saw_x = true;
            } else if (vertical_edge(edges[i])) {
                if (saw_y) { position.supported = false; return position; }
                const auto y = background_edge_offset(edges[i], offsets[i], box_h, tile_h, false);
                if (!y) { position.supported = false; return position; }
                position.y = *y;
                saw_y = true;
            } else { position.supported = false; return position; }
        }
        if (!saw_x || !saw_y) position.supported = false;
        return position;
    }
    if (!words.third.empty()) {
        if (horizontal_edge(words.first) &&
            (vertical_edge(words.third) || words.third == "center")) {
            const auto x = background_edge_offset(words.first, words.second, box_w, tile_w, true);
            const auto y = background_position_axis(words.third, box_h, tile_h, false);
            if (!x || !y) { position.supported = false; return position; }
            position.x = *x; position.y = *y;
            return position;
        }
        if (vertical_edge(words.first) &&
            (horizontal_edge(words.third) || words.third == "center")) {
            const auto y = background_edge_offset(words.first, words.second, box_h, tile_h, false);
            const auto x = background_position_axis(words.third, box_w, tile_w, true);
            if (!x || !y) { position.supported = false; return position; }
            position.x = *x; position.y = *y;
            return position;
        }
        if (words.first == "center" && horizontal_edge(words.second)) {
            const auto x = background_edge_offset(words.second, words.third, box_w, tile_w, true);
            if (!x) { position.supported = false; return position; }
            position.x = *x;
            position.y = (box_h - tile_h) * 0.5f;
            return position;
        }
        if (words.first == "center" && vertical_edge(words.second)) {
            const auto y = background_edge_offset(words.second, words.third, box_h, tile_h, false);
            if (!y) { position.supported = false; return position; }
            position.x = (box_w - tile_w) * 0.5f;
            position.y = *y;
            return position;
        }
        position.supported = false;
        return position;
    }
    if (words.second.empty()) {
        if (vertical_edge(words.first)) {
            const auto y = background_position_axis(words.first, box_h, tile_h, false);
            if (!y) { position.supported = false; return position; }
            position.x = (box_w - tile_w) * 0.5f; position.y = *y;
            return position;
        }
        if (horizontal_edge(words.first)) {
            const auto x = background_position_axis(words.first, box_w, tile_w, true);
            if (!x) { position.supported = false; return position; }
            position.x = *x; position.y = (box_h - tile_h) * 0.5f;
            return position;
        }
    }
    // Two keyword values may appear in either order. `center left`, for
    // example, is the same position as `left center`; resolve both values by
    // their axis rather than assuming that the horizontal one comes second.
    const auto horizontal_or_center = [](std::string_view value) {
        return horizontal_edge(value) || value == "center";
    };
    const auto vertical_or_center = [](std::string_view value) {
        return vertical_edge(value) || value == "center";
    };
    if (horizontal_or_center(words.first) && vertical_or_center(words.second)) {
        const auto x = background_position_axis(words.first, box_w, tile_w, true);
        const auto y = background_position_axis(words.second, box_h, tile_h, false);
        if (!x || !y) { position.supported = false; return position; }
        position.x = *x; position.y = *y;
        return position;
    }
    if (vertical_or_center(words.first) && horizontal_or_center(words.second)) {
        const auto x = background_position_axis(words.second, box_w, tile_w, true);
        const auto y = background_position_axis(words.first, box_h, tile_h, false);
        if (!x || !y) { position.supported = false; return position; }
        position.x = *x; position.y = *y;
        return position;
    }
    if (const auto value = background_position_axis(words.first, box_w, tile_w, true))
        position.x = *value;
    else { position.supported = false; return position; }
    const auto y = words.second.empty() ? std::string_view("center") : words.second;
    if (const auto value = background_position_axis(y, box_h, tile_h, false))
        position.y = *value;
    else position.supported = false;
    return position;
}

// The first tile must cover the element's origin. A positive CSS offset of
// 2px on a 4px tile therefore starts its visible sequence at -2px, then 2px.
// The widths each border side paints in a `w` x `h` border box. An explicitly
// set side wins even when it is 0, otherwise the uniform shorthand applies, as
// in yoga_layout.cpp's `resolve_edge`. Opposite sides cannot want more than the
// box has: Chrome gives the NEAR side its full width and the far side only what
// is left (`border-left: 50px; border-right: 50px` on a 60px-wide box paints
// 50 and 10, measured). A `none` or `hidden` border has no width at all.
struct BorderEdges {
    float top = 0.0f, right = 0.0f, bottom = 0.0f, left = 0.0f;
};

struct BorderSide {
    bool set = false;
    float width = 0.0f;
};

BorderEdges resolve_border_edges(bool styled, bool has_uniform, float uniform, BorderSide top,
                                 BorderSide right, BorderSide bottom, BorderSide left, float w,
                                 float h) {
    if (!styled)
        return {};
    const float uniform_w = has_uniform ? std::max(0.0f, uniform) : 0.0f;
    const auto edge = [&](BorderSide side) {
        return side.set ? std::max(0.0f, side.width) : uniform_w;
    };
    BorderEdges out;
    out.top = std::min(edge(top), h);
    out.bottom = std::min(edge(bottom), std::max(0.0f, h - out.top));
    out.left = std::min(edge(left), w);
    out.right = std::min(edge(right), std::max(0.0f, w - out.left));
    return out;
}

// Which box a background layer's `background-origin` keyword positions and
// sizes its tile in. Empty is the initial `padding-box`. `content-box` would
// also inset by the padding, which paint does not resolve, so it positions in
// the padding box.
enum class BackgroundOriginBox { border, padding };

BackgroundOriginBox background_origin_box(std::string_view keyword) {
    return trim_css(keyword) == "border-box" ? BackgroundOriginBox::border
                                             : BackgroundOriginBox::padding;
}

float first_tiled_origin(float offset, float tile_extent) {
    if (!(tile_extent > 0.0f)) return 0.0f;
    return offset - std::ceil(offset / tile_extent) * tile_extent;
}

// A stop list this long fits on the stack. Paint runs inside a ScopedNoAlloc
// region, so resolving raw `px` stop positions must not reach for a vector; a
// longer list keeps its raw positions and paints as it did before, which is
// wrong but bounded and is not a shape a design pass emits.
constexpr int kMaxInlineStops = 64;

// A tile a fraction of a pixel wide would turn one fill into thousands. Past
// this the layer paints once, as it did before tiling existed.
constexpr int kMaxTilesPerAxis = 512;

}  // namespace

Rect View::self_paint_bounds() const {
    // Browser lowering retains the capture-time browser-compatible paint rect
    // for this box. Layout stays fractional; adjusting only self-paint restores
    // its snapped edges without moving descendants or hit bounds. A transformed
    // node never receives this metadata, and an implausibly distant target is
    // ignored rather than turning stale capture data into a visible jump.
    const Rect local = local_bounds();
    if (!(captured_box_paint_scale_ > 0.0f) || !std::isfinite(captured_box_paint_left_) ||
        !std::isfinite(captured_box_paint_top_) || !std::isfinite(captured_box_paint_right_) ||
        !std::isfinite(captured_box_paint_bottom_))
        return local;
    float actual_x = bounds_.x, actual_y = bounds_.y;
    for (const View* parent = parent_; parent != nullptr; parent = parent->parent_) {
        actual_x += parent->bounds_.x;
        actual_y += parent->bounds_.y;
    }
    const float target_w = captured_box_paint_right_ - captured_box_paint_left_;
    const float target_h = captured_box_paint_bottom_ - captured_box_paint_top_;
    const float dx = captured_box_paint_left_ - actual_x;
    const float dy = captured_box_paint_top_ - actual_y;
    // CSS edges are snapped before DPR is applied, so a valid origin can move
    // by half a CSS pixel at every DPR. Both independently snapped far edges
    // can change the width or height by one CSS pixel.
    constexpr float kOriginLimit = 0.501f;
    constexpr float kExtentLimit = 1.001f;
    if (bounds_.width > 0.0f && bounds_.height > 0.0f && target_w > 0.0f && target_h > 0.0f &&
        std::fabs(dx) <= kOriginLimit && std::fabs(dy) <= kOriginLimit &&
        std::fabs(target_w - bounds_.width) <= kExtentLimit &&
        std::fabs(target_h - bounds_.height) <= kExtentLimit)
        return {dx, dy, target_w, target_h};
    return local;
}

void View::paint_background_and_border(canvas::Canvas& canvas) {
    const Rect snapped = self_paint_bounds();
    const bool captured_box_paint = snapped.x != 0.0f || snapped.y != 0.0f ||
                                    snapped.width != bounds_.width ||
                                    snapped.height != bounds_.height;
    // This is outer paint geometry only. CSS percentage background sizes and
    // positions, gradient vectors, border widths, and radii continue resolving
    // from bounds_ below; only the final coverage rect and border outline use
    // paint_w/paint_h.
    const float paint_w = snapped.width;
    const float paint_h = snapped.height;
    if (captured_box_paint) {
        canvas.save();
        canvas.translate(snapped.x, snapped.y);
    }
    // Per-corner border-radius: when any of the
    // setBorderTopLeftRadius / TopRight / BottomLeft / BottomRight setters
    // has been called we paint backgrounds and the border via a path
    // approximating each corner independently. Otherwise we keep using the
    // canvas's optimized fill_rounded_rect / stroke_rounded_rect with the
    // uniform corner_radius_.
    //
    // `borderCurve: continuous` (RN iOS-style squircle) forces the path-based
    // path generator regardless of per-corner state, because the canvas's
    // optimized fill_rounded_rect uses circular corners only.
    const bool use_continuous = (border_curve_ == BorderCurve::continuous);
    const bool use_per_corner = has_corner_radii_ || use_continuous;
    // Inline dispatcher: pick the path generator (per-corner circular vs
    // continuous squircle) based on the active border-curve mode. Each
    // of the 3 path build sites below uses this same dispatch.
    auto build_corner_path = [&](float w, float h, float t1, float t2, float t3, float t4) {
        if (use_continuous) {
            build_continuous_corner_rounded_rect_path(canvas, w, h, t1, t2, t3, t4);
        } else {
            build_per_corner_rounded_rect_path(canvas, w, h, t1, t2, t3, t4);
        }
    };

    // Paint sites must read effective_* so percent slots
    // (corner_radius_pct_, corner_radii_pct_[]) resolve against the box size.
    // Reading the raw px slots makes `setBorderRadius('50%')` and per-corner
    // percent setters no-op.
    const float eff_r = effective_corner_radius(bounds_.width, bounds_.height);
    const float eff_tl = effective_corner_radius_tl(bounds_.width, bounds_.height);
    const float eff_tr = effective_corner_radius_tr(bounds_.width, bounds_.height);
    const float eff_bl = effective_corner_radius_bl(bounds_.width, bounds_.height);
    const float eff_br = effective_corner_radius_br(bounds_.width, bounds_.height);

    // The background COLOUR goes down first, beneath every image layer.
    //
    // CSS paints background-color under the background-image stack, not
    // instead of it. Painting the colour only when no gradient parsed let
    // every translucent layer show the PARENT through: a dark deck carrying a
    // 7%-alpha grid-line gradient rendered as the cream panel behind it, and
    // the `screen` veneers stacked on that deck then blended against a cream
    // backdrop instead of a dark one — so one condition here accounted for
    // most of a panel's blend, fill and filter error at once.
    //
    // Order is the whole point: this must precede the stack below. Painting it
    // afterwards covers the gradients with the flat colour, which turns a
    // spoked tape reel into a solid disc — right pixels, wrong sequence, and it
    // reads as missing conic support rather than as a paint-order bug.
    if (has_bg_) {
        canvas.set_fill_color(bg_color_);
        if (use_per_corner) {
            build_corner_path(paint_w, paint_h,
                              eff_tl, eff_tr, eff_bl, eff_br);
            canvas.fill_current_path();
        } else if (eff_r > 0) {
            canvas.fill_rounded_rect(0, 0, paint_w, paint_h, eff_r);
        } else {
            canvas.fill_rect(0, 0, paint_w, paint_h);
        }
    }

    // Paint background gradient if set (CSS background: linear/radial/conic).
    // The canvas + Skia/CoreGraphics backends implement all three; the View
    // just dispatches on the stored type. cx/cy are TILE fractions; radial
    // radius is a fraction of the larger tile dimension; conic angle is
    // radians. CSS lists background layers first-on-top, so paint the stack in
    // reverse: the last entry goes down first and the first entry lands over
    // it. Each pass is self-contained (set gradient → fill → clear), so
    // layering needs only the loop.
    //
    // `background-size` sizes the box a layer paints INTO and
    // `background-repeat` tiles that box across the element. Both reached the
    // View and stopped there, so a scanline authored as
    // `linear-gradient(<colour> 1px, transparent 1px)` under
    // `background-size: 100% 32px` painted ONE gradient stretched across the
    // whole element — a monotone wash where the design asked for a stripe every
    // 32px. Size and repeat are CSS layers too: resolve the value paired with
    // each image, cycling a shorter list per the CSS list-matching rule.
    const BorderEdges border_edges = resolve_border_edges(
        border_style_ != BorderStyle::none && border_style_ != BorderStyle::hidden, has_border_,
        border_width_, {border_top_set_, border_top_.width},
        {border_right_set_, border_right_.width}, {border_bottom_set_, border_bottom_.width},
        {border_left_set_, border_left_.width}, bounds_.width, bounds_.height);
    for (std::size_t reverse_index = bg_gradients_.size(); reverse_index > 0;
         --reverse_index) {
        const std::size_t gradient_index = reverse_index - 1;
        const auto layer = bg_gradients_.begin() +
                           static_cast<std::ptrdiff_t>(gradient_index);
        if (layer->type <= 0 || layer->colors.empty()) continue;
        // Gradients are compacted after parsing, whereas CSS background
        // subproperty lists remain indexed by every declared image (including
        // a non-painting `none`).  Keep the authored list association while
        // reverse-walking the compact paint stack.
        const std::size_t css_layer_index = layer->css_image_layer_index;
        // `background-origin` is the box the tile is sized and positioned in;
        // the clip below stays the border box. The initial `padding-box`
        // origin is why a repeating tile wraps into the border strip: under a
        // translucent bottom border Chrome shows the tile's first rows.
        float area_x = 0.0f, area_y = 0.0f;
        float area_w = bounds_.width, area_h = bounds_.height;
        if (background_origin_box(background_layer_value(background_origin(), css_layer_index)) ==
            BackgroundOriginBox::padding) {
            area_x = border_edges.left;
            area_y = border_edges.top;
            area_w = std::max(0.0f, bounds_.width - border_edges.left - border_edges.right);
            area_h = std::max(0.0f, bounds_.height - border_edges.top - border_edges.bottom);
        }
        const BackgroundTile bg_tile = resolve_background_tile(
            background_layer_value(background_size(), css_layer_index),
            background_layer_value(background_repeat(), css_layer_index), area_w, area_h);
        if (!bg_tile.valid || !(bg_tile.w > 0.0f) || !(bg_tile.h > 0.0f))
            continue;  // unsupported authoring must not silently phase at 0,0
        const bool tile_count_safe =
            (!bg_tile.repeat_x || std::ceil(bounds_.width / bg_tile.w) <= kMaxTilesPerAxis) &&
            (!bg_tile.repeat_y || std::ceil(bounds_.height / bg_tile.h) <= kMaxTilesPerAxis);
        if (!tile_count_safe) continue;
        const float tile_w = bg_tile.w;
        const float tile_h = bg_tile.h;
        BackgroundPosition bg_position = resolve_background_position(
            background_layer_value(background_position(), css_layer_index), area_w, area_h, tile_w,
            tile_h);
        if (!bg_position.supported) continue;
        bg_position.x += area_x;
        bg_position.y += area_y;
        const int grad_n = static_cast<int>(layer->colors.size());
        const Color* grad_c = layer->colors.data();
        const float* grad_p = layer->positions.data();
        float stop_buf[kMaxInlineStops];

        // A linear layer's LINE is a function of the tile, not of which tile,
        // so it is resolved once per layer here and only its origin moves
        // below. Untiled, the tile IS the element's box and every expression
        // is what it always was.
        float lx0 = layer->x0, ly0 = layer->y0;
        float lx1 = layer->x1, ly1 = layer->y1;
        float band_span = 0.0f;  // > 0 when a repeating band tiles the line
        if (layer->type == 1) {
            if (layer->linear_from != BackgroundGradient::LinearFrom::endpoints) {
                float radians = layer->linear_angle;
                if (layer->linear_from == BackgroundGradient::LinearFrom::corner) {
                    // A corner gradient's line is perpendicular to the OTHER
                    // diagonal, so its end colour lands exactly on the named
                    // corner — which makes the angle a function of the box's
                    // aspect ratio and impossible to bake before layout.
                    //
                    // The perpendicular to the bottom-left..top-right diagonal
                    // (w, -h) is (h, w), so the angle off vertical is
                    // atan2(HEIGHT, width) — the transposed atan2(w, h) is a
                    // different angle on any box that is not square, and on a
                    // 160x100 box it misses Chrome's boundary by 48px.
                    const float a = std::atan2(tile_h, tile_w);
                    radians = layer->corner_y < 0.0f
                                  ? layer->corner_x * a
                                  : 3.14159265f - layer->corner_x * a;
                }
                // The line runs through the centre; its length is the box's
                // projection onto it, so the end stops sit on the corners.
                const float w = tile_w, h = tile_h;
                const float dx = std::sin(radians), dy = -std::cos(radians);
                const float len = std::fabs(w * dx) + std::fabs(h * dy);
                lx0 = (w * 0.5f - dx * len * 0.5f) / (w != 0.0f ? w : 1.0f);
                ly0 = (h * 0.5f - dy * len * 0.5f) / (h != 0.0f ? h : 1.0f);
                lx1 = (w * 0.5f + dx * len * 0.5f) / (w != 0.0f ? w : 1.0f);
                ly1 = (h * 0.5f + dy * len * 0.5f) / (h != 0.0f ? h : 1.0f);
            }
            const float line_dx = (lx1 - lx0) * tile_w;
            const float line_dy = (ly1 - ly0) * tile_h;
            const float line_len =
                std::sqrt(line_dx * line_dx + line_dy * line_dy);

            // A repeating linear's stops span ONE BAND, so the shader gets the
            // band's endpoints and tiles it along the line rather than being
            // stretched across the box. The band arrives either as a CSS length
            // or as a fraction of the line, and the line's length is only
            // knowable here — which is the whole reason the parser hands the
            // unit forward instead of collapsing it.
            //
            // A band that already covers the line has nothing to repeat and
            // degrades to the plain form, mirroring the conic below.
            const float band =
                layer->linear_repeat_unit == BackgroundGradient::RepeatUnit::px
                    ? layer->linear_repeat
                    : layer->linear_repeat * line_len;
            if (band > 0.0f && line_len > 0.0f && band < line_len)
                band_span = band / line_len;

            // Raw `px` stop positions divide by the line, and the line is the
            // TILE's whenever `background-size` shrank the layer. That is the
            // second half of the same defect and it cannot land separately:
            // against the element's 128px box a one-pixel stop is 1/128 and
            // draws ONE hairline at the top, against the 32px tile it is 1/32
            // and draws the stripe the design asked for, once per tile.
            if (layer->positions_in_px && line_len > 0.0f &&
                grad_n <= kMaxInlineStops) {
                for (int i = 0; i < grad_n; ++i)
                    stop_buf[i] =
                        layer->positions[static_cast<std::size_t>(i)] / line_len;
                grad_p = stop_buf;
            }
        } else if (layer->type == 2 && layer->positions_in_px &&
                   grad_n <= kMaxInlineStops) {
            // CSS radial stops are measured along the horizontal radius. The
            // radius belongs to the painted tile (not the importer-time box),
            // so preserve raw px stops until this point just as linear stops
            // do. This is what turns `circle, white 1px, transparent 1px`
            // into a one-pixel dot instead of a solid tile.
            const auto r = resolve_radial(*layer, tile_w, tile_h);
            if (r.rx > 0.0f) {
                for (int i = 0; i < grad_n; ++i)
                    stop_buf[i] =
                        layer->positions[static_cast<std::size_t>(i)] / r.rx;
                grad_p = stop_buf;
            }
        }

        // Set this layer's shader for ONE tile, whose top-left is (ox, oy) in
        // the view's own coordinates.
        const auto set_layer_shader = [&](float ox, float oy) {
            if (layer->type == 2) {  // radial
                const ResolvedRadial r = resolve_radial(*layer, tile_w, tile_h);
                canvas.set_fill_gradient_radial_elliptical(
                    ox + r.cx, oy + r.cy, r.rx, r.ry, grad_c, grad_p, grad_n);
            } else if (layer->type == 3) {  // conic / sweep
                // One call for both spellings: a plain conic spans a full turn,
                // so the repeating entry point resolves to the same shader.
                canvas.set_fill_gradient_conic_repeating(
                    ox + layer->x0 * tile_w, oy + layer->y0 * tile_h,
                    layer->angle, layer->sweep_turns, grad_c, grad_p, grad_n);
            } else {  // linear
                const float px0 = ox + lx0 * tile_w, py0 = oy + ly0 * tile_h;
                const float px1 = ox + lx1 * tile_w, py1 = oy + ly1 * tile_h;
                if (band_span > 0.0f) {
                    canvas.set_fill_gradient_linear_repeating(
                        px0, py0, px0 + (px1 - px0) * band_span,
                        py0 + (py1 - py0) * band_span, grad_c, grad_p, grad_n);
                } else {
                    canvas.set_fill_gradient_linear(px0, py0, px1, py1,
                                                    grad_c, grad_p, grad_n);
                }
            }
        };

        // A tiled layer fills RECTANGLES, so the element's own shape has to
        // come from the clip rather than from the fill. `clip_rect` is the
        // floor every backend implements; a rounded box additionally clips to
        // its corner path, and a backend without a path clip no-ops that and
        // leaves the tiles square-cornered rather than spilling past the box.
        // The interpolation space is canvas state the shader is built from, so
        // it is set only around a layer that names one and leaves every other
        // command stream untouched.
        const bool custom_interpolation = layer->interpolation != canvas::GradientInterpolation{};
        if (custom_interpolation)
            canvas.set_gradient_interpolation(layer->interpolation);
        canvas.save();
        canvas.clip_rect(0, 0, paint_w, paint_h);
        if (use_per_corner) {
            build_corner_path(paint_w, paint_h,
                              eff_tl, eff_tr, eff_bl, eff_br);
            canvas.clip();
        } else if (eff_r > 0) {
            build_corner_path(paint_w, paint_h,
                              eff_r, eff_r, eff_r, eff_r);
            canvas.clip();
        }
        const float first_y = bg_tile.repeat_y
            ? first_tiled_origin(bg_position.y, tile_h) : bg_position.y;
        const float first_x = bg_tile.repeat_x
            ? first_tiled_origin(bg_position.x, tile_w) : bg_position.x;
        int y_count = 0;
        for (float ty = first_y;
             (bg_tile.repeat_y ? ty < paint_h : y_count == 0) &&
                 y_count <= kMaxTilesPerAxis;
             ty += tile_h, ++y_count) {
            int x_count = 0;
            for (float tx = first_x;
                 (bg_tile.repeat_x ? tx < paint_w : x_count == 0) &&
                     x_count <= kMaxTilesPerAxis;
                 tx += tile_w, ++x_count) {
                set_layer_shader(tx, ty);
                canvas.fill_rect(tx, ty, tile_w, tile_h);
                canvas.clear_fill_gradient();
            }
        }
        canvas.restore();
        if (custom_interpolation)
            canvas.set_gradient_interpolation({});
    }

    paint_border(canvas, paint_w, paint_h, use_per_corner, build_corner_path,
                 eff_r, eff_tl, eff_tr, eff_bl, eff_br);
    if (captured_box_paint) {
        canvas.restore();
    }
}

// A border lives INSIDE the border box. `bounds_` is the border box, so the
// outer edge of every side is the box outline and the ink grows inward. A
// stroke is centred on its path, so stroking the outline directly puts half
// the width OUTSIDE the element: measured against Chrome at dpr 2, a 4px
// border landed 4 device pixels wide of where the browser drew it, on all four
// sides, on every bordered node in a captured panel.
//
// The four sides are resolved independently, the same way `apply_border_widths`
// resolves them for layout, because CSS resolves them independently even when
// the author wrote the shorthand. Two shapes come out of that:
//
//   * All four widths AND colours equal — one stroke down the middle of the
//     border band. This is the only shape that can carry `dashed` / `dotted`
//     around a corner, and the only one that follows a corner radius exactly.
//   * Anything else — each side filled as the trapezoid between its outer edge
//     and the padding box, which is how a UA mitres adjacent sides of
//     different widths or colours. A corner radius is applied as a clip on
//     that path rather than followed per side: the outer arc is then right and
//     the inner corner is mitred straight, which is a fraction of a pixel off
//     for the small radii these appear with.
void View::paint_border(canvas::Canvas& canvas, float paint_w, float paint_h,
                        bool use_per_corner,
                        const CornerPathBuilder& build_corner_path,
                        float eff_r, float eff_tl, float eff_tr,
                        float eff_bl, float eff_br) {
    if (border_style_ == BorderStyle::none
            || border_style_ == BorderStyle::hidden) {
        return;
    }

    const float w = paint_w;
    const float h = paint_h;

    // The clamp is also what keeps the inset stroke below from being handed a
    // negative rectangle, which no backend has a sensible answer for.
    const BorderEdges edges = resolve_border_edges(
        border_style_ != BorderStyle::none && border_style_ != BorderStyle::hidden, has_border_,
        border_width_, {border_top_set_, border_top_.width},
        {border_right_set_, border_right_.width}, {border_bottom_set_, border_bottom_.width},
        {border_left_set_, border_left_.width}, w, h);
    const float wt = edges.top;
    const float wb = edges.bottom;
    const float wl = edges.left;
    const float wr = edges.right;
    if (wt <= 0.0f && wr <= 0.0f && wb <= 0.0f && wl <= 0.0f) return;

    const auto edge_c = [&](bool was_set, Color value) {
        return was_set ? value : border_color_;
    };
    const Color ct = edge_c(border_top_color_set_, border_top_.color);
    const Color cr = edge_c(border_right_color_set_, border_right_.color);
    const Color cb = edge_c(border_bottom_color_set_, border_bottom_.color);
    const Color cl = edge_c(border_left_color_set_, border_left_.color);

    // Shaded and multi-line styles are bands of per-side colour, painted by
    // border_style.cpp. A per-corner path that is not circular (a continuous
    // corner curve) is approximated by its circular radii there.
    if (is_banded_border_style(border_style_)) {
        BandedBorder banded;
        banded.style = border_style_;
        banded.width = w;
        banded.height = h;
        banded.top = wt;
        banded.right = wr;
        banded.bottom = wb;
        banded.left = wl;
        banded.top_color = ct;
        banded.right_color = cr;
        banded.bottom_color = cb;
        banded.left_color = cl;
        banded.radius_tl = use_per_corner ? eff_tl : eff_r;
        banded.radius_tr = use_per_corner ? eff_tr : eff_r;
        banded.radius_br = use_per_corner ? eff_br : eff_r;
        banded.radius_bl = use_per_corner ? eff_bl : eff_r;
        paint_banded_border(canvas, banded);
        return;
    }

    if (wt == wr && wr == wb && wb == wl && ct == cr && cr == cb && cb == cl) {
        const float bw = wt;
        const float half = bw * 0.5f;
        canvas.set_stroke_color(ct);
        canvas.set_line_width(bw);

        // Dash cadence read off Chrome's own render of a 3px border at dpr 2:
        // `dashed` paints 12 device px on / 6 off, `dotted` 6 on / 6 off —
        // 2w/1w and 1w/1w. Blink additionally stretches the pattern so a whole
        // number of dashes fits each side exactly; a single path effect cannot,
        // so the cadence is right and the phase drifts along a long edge.
        if (border_style_ == BorderStyle::dashed) {
            const float dashed[2] = { 2.0f * bw, 1.0f * bw };
            canvas.set_line_dash(dashed, 2, 0.0f);
        } else if (border_style_ == BorderStyle::dotted) {
            const float dotted[2] = { 1.0f * bw, 1.0f * bw };
            canvas.set_line_dash(dotted, 2, 0.0f);
        }

        if (use_per_corner) {
            // Fit the OUTER radii to the border box before insetting, so the
            // stroke's outer edge is the background's curve.
            const auto outer =
                fit_corner_radii(w, h, CornerRadii::circular(eff_tl, eff_tr, eff_br, eff_bl));
            canvas.save();
            canvas.translate(half, half);
            build_corner_path(w - bw, h - bw, std::max(0.0f, outer.tl_x - half),
                              std::max(0.0f, outer.tr_x - half), std::max(0.0f, outer.bl_x - half),
                              std::max(0.0f, outer.br_x - half));
            canvas.stroke_current_path();
            canvas.restore();
        } else if (eff_r > 0) {
            canvas.stroke_rounded_rect(half, half, w - bw, h - bw,
                                       std::max(0.0f, eff_r - half));
        } else {
            canvas.stroke_rect(half, half, w - bw, h - bw);
        }

        // Reset the dash so later strokes (outline, children) aren't dashed
        // inadvertently. An empty intervals array disables the path effect on
        // Skia and is a no-op on CG.
        if (border_style_ == BorderStyle::dashed
                || border_style_ == BorderStyle::dotted) {
            canvas.set_line_dash(nullptr, 0, 0.0f);
        }
        return;
    }

    // Mixed sides. Confine the ink to the rounded outline first so a radius is
    // not simply lost, then draw each side.
    const bool rounded = use_per_corner || eff_r > 0;
    if (rounded) {
        canvas.save();
        if (use_per_corner) {
            build_corner_path(w, h, eff_tl, eff_tr, eff_bl, eff_br);
        } else {
            build_per_corner_rounded_rect_path(canvas, w, h, eff_r, eff_r,
                                               eff_r, eff_r);
        }
        canvas.clip();
    }

    const bool patterned = border_style_ == BorderStyle::dashed
                        || border_style_ == BorderStyle::dotted;

    // Sides that differ only in WIDTH are one shape, and drawing them as four
    // abutting fills is not the same picture: two antialiased edges meeting
    // along a mitre composite to about 75% coverage, so a seam of background
    // shows through the diagonal. It is four corner pixels on a hairline and a
    // full diagonal once the sides are thick. One ring — the border box with
    // the padding box knocked out of it — has no interior edge to seam.
    if (!patterned && ct == cr && cr == cb && cb == cl) {
        const float inner_w = std::max(0.0f, w - wl - wr);
        const float inner_h = std::max(0.0f, h - wt - wb);
        canvas.set_fill_color(ct);
        canvas.begin_path();
        canvas.move_to(0.0f, 0.0f);
        canvas.line_to(w, 0.0f);
        canvas.line_to(w, h);
        canvas.line_to(0.0f, h);
        canvas.close_path();
        if (inner_w > 0.0f && inner_h > 0.0f) {
            canvas.move_to(wl, wt);
            canvas.line_to(wl + inner_w, wt);
            canvas.line_to(wl + inner_w, wt + inner_h);
            canvas.line_to(wl, wt + inner_h);
            canvas.close_path();
        }
        canvas.fill_current_path(canvas::FillRule::evenodd);
        if (rounded) canvas.restore();
        return;
    }

    const auto side_dash = [&](float bw) {
        if (border_style_ == BorderStyle::dashed) {
            const float dashed[2] = { 2.0f * bw, 1.0f * bw };
            canvas.set_line_dash(dashed, 2, 0.0f);
        } else {
            const float dotted[2] = { 1.0f * bw, 1.0f * bw };
            canvas.set_line_dash(dotted, 2, 0.0f);
        }
    };
    // A dash pattern is a stroke property, so a patterned side is stroked down
    // its own centre line instead of filled. The mitre is lost, which is what
    // a dashed corner looks like anyway.
    const auto draw_side = [&](float bw, Color c,
                               float ax, float ay, float bx, float by,
                               float cx, float cy, float dx, float dy,
                               float lx0, float ly0, float lx1, float ly1) {
        if (bw <= 0.0f) return;
        if (patterned) {
            canvas.set_stroke_color(c);
            canvas.set_line_width(bw);
            side_dash(bw);
            canvas.begin_path();
            canvas.move_to(lx0, ly0);
            canvas.line_to(lx1, ly1);
            canvas.stroke_current_path();
            canvas.set_line_dash(nullptr, 0, 0.0f);
            return;
        }
        canvas.set_fill_color(c);
        canvas.begin_path();
        canvas.move_to(ax, ay);
        canvas.line_to(bx, by);
        canvas.line_to(cx, cy);
        canvas.line_to(dx, dy);
        canvas.close_path();
        canvas.fill_current_path();
    };

    // Outer edge along the border box, inner edge along the padding box; the
    // two meet on the 45° mitre CSS draws between adjacent sides.
    draw_side(wt, ct, 0, 0, w, 0, w - wr, wt, wl, wt,
              0, wt * 0.5f, w, wt * 0.5f);
    draw_side(wr, cr, w, 0, w, h, w - wr, h - wb, w - wr, wt,
              w - wr * 0.5f, 0, w - wr * 0.5f, h);
    draw_side(wb, cb, w, h, 0, h, wl, h - wb, w - wr, h - wb,
              0, h - wb * 0.5f, w, h - wb * 0.5f);
    draw_side(wl, cl, 0, h, 0, 0, wl, wt, wl, h - wb,
              wl * 0.5f, 0, wl * 0.5f, h);

    if (rounded) canvas.restore();
}

bool View::paint_children_overlay_last(canvas::Canvas& canvas) {
    RootInteractionState* state = existing_interaction();
    if (state == nullptr || state->overlay_stack.empty()) return false;

    // Which of MY children lead to an open overlay? Bounded on purpose: the
    // stack is a nest of submenus, not an unbounded list, and a fixed buffer
    // keeps this allocation-free inside paint_all's no-alloc region.
    constexpr std::size_t kMaxHoisted = 8;
    View* hoisted[kMaxHoisted];
    std::size_t hoisted_n = 0;
    for (View* overlay : state->overlay_stack) {
        for (View* v = overlay; v != nullptr && v->parent_ != nullptr;
             v = v->parent_) {
            if (v->parent_ != this) continue;
            bool already = false;
            for (std::size_t i = 0; i < hoisted_n; ++i)
                already = already || hoisted[i] == v;
            if (!already && hoisted_n < kMaxHoisted) hoisted[hoisted_n++] = v;
            break;
        }
    }
    if (hoisted_n == 0) return false;

    const auto is_hoisted = [&hoisted, &hoisted_n](const View* c) {
        for (std::size_t i = 0; i < hoisted_n; ++i)
            if (hoisted[i] == c) return true;
        return false;
    };

    // Two passes over the SAME order the normal path would use, so z-index and
    // insertion order still decide everything within each group. The only
    // change is that the overlay's branch lands after its siblings — applied
    // at every level between the overlay and the root, which is what makes an
    // overlay outrank all non-overlay content in the whole tree rather than
    // only its immediate siblings.
    if (children_in_z_order()) {
        for (const auto& child : children_)
            if (!is_hoisted(child.get())) child->paint_all(canvas);
        for (const auto& child : children_)
            if (is_hoisted(child.get())) child->paint_all(canvas);
    } else {
        auto paint_order = sorted_children_by_z_index();
        for (View* child : paint_order)
            if (!is_hoisted(child)) child->paint_all(canvas);
        for (View* child : paint_order)
            if (is_hoisted(child)) child->paint_all(canvas);
    }
    return true;
}

void View::paint_children_in_order(canvas::Canvas& canvas) {
    // An open overlay outranks sibling order AND z-index: a menu that a slider
    // or a header row can paint over is not a menu. Gated on the process-wide
    // live-claim count so an ordinary frame with nothing open pays one integer
    // compare, and on child_count so a leaf never walks to its root.
    if (overlay_claims_live_ != 0 && children_.size() > 1 &&
        paint_children_overlay_last(canvas))
        return;

    // Paint children. CSS z-index ordering: stable-sort
    // ascending by z_index() so siblings with equal z keep insertion
    // order (CSS painting-order rule). Higher z paints later, ending
    // up visually on top. The default z_index_ is 0, so views that never call
    // set_z_index() retain insertion order.
    // Fast path: when children are already in non-decreasing z_index order
    // (the dominant case — the default z_index_ is 0, so any tree that never
    // calls set_z_index() qualifies), a stable_sort by z is the identity, so we
    // can paint children_ in place. This avoids allocating a fresh sorted
    // vector for every interior view on every frame — paint_all runs inside a
    // ScopedNoAlloc region, so that per-frame allocation is a real-time-safety
    // violation. Only fall back to the allocating sorted copy when z-index
    // actually reorders siblings.
    //
    // An `overflow: scroll` container paints each child translated by
    // child_paint_offset(child) — the SAME function View::hit_test subtracts
    // before descending, so a scrolled child cannot paint in one place and
    // respond in another. The offset is per-child rather than one translate
    // around the loop because it is not uniform: a `position: sticky` child
    // stays pinned while its siblings scroll.
    const bool offsets_children = applies_child_paint_offset();
    const auto paint_child = [&](View* child) {
        if (!offsets_children) {
            child->paint_all(canvas);
            return;
        }
        const Point offset = child_paint_offset(*child);
        if (offset.x == 0.0f && offset.y == 0.0f) {
            child->paint_all(canvas);
            return;
        }
        canvas.save();
        canvas.translate(offset.x, offset.y);
        child->paint_all(canvas);
        canvas.restore();
    };

    if (children_in_z_order()) {
        for (const auto& child : children_) {
            paint_child(child.get());
        }
    } else {
        auto paint_order = sorted_children_by_z_index();
        for (View* child : paint_order) {
            paint_child(child);
        }
    }
}

void View::paint_post_decorations(canvas::Canvas& canvas,
                                  const EffectLayerState& layers) {
    // eff_r is a pure function of bounds_ + corner state (paint does not mutate
    // either), so it is identical to the value paint_background_and_border
    // computes; recomputed here so the inset shadows and outline read the same
    // radius they read in the monolithic paint_all.
    const float eff_r = effective_corner_radius(bounds_.width, bounds_.height);

    // Lowercase HTML buttons and other imported semantic controls retain
    // their authored background/border painter instead of becoming a stock
    // Pulp widget. Give that complete rendered face browser-like pointer
    // feedback without replacing its resting or selected appearance. The
    // importer owns the opt-in flag, so authored hover treatments can disable
    // this overlay rather than receiving two competing effects.
    if (default_hover_feedback_ && hovered_ && enabled_) {
        const auto hover_tint = resolve_color("text.primary", canvas::Color::rgba8(255, 255, 255));
        canvas.set_fill_color(hover_tint.with_alpha(15.0f / 255.0f));
        if (eff_r > 0.0f) {
            canvas.fill_rounded_rect(0, 0, bounds_.width, bounds_.height, eff_r);
        } else {
            canvas.fill_rect(0, 0, bounds_.width, bounds_.height);
        }
    }

    // Inset box shadows paint over the content so the inner darkening
    // shows through children (CSS spec: inset shadows are above the
    // background but below the border-image, here approximated as above
    // children too).
    // Reverse order for the same reason as the outset pass above.
    for (auto it = shadows_.rbegin(); it != shadows_.rend(); ++it) {
        if (!it->inset) continue;
        canvas.draw_box_shadow(0, 0, bounds_.width, bounds_.height,
                               it->offset_x, it->offset_y,
                               it->blur, it->spread,
                               it->color, /*inset=*/true,
                               eff_r);
    }

    // CSS / RN outline. Paints OUTSIDE the border-box and
    // does NOT take up Yoga layout space (parent never reserves room
    // for it). The stroke is centered on the inflated rect, so the
    // visual outline edge lies at offset (outline_offset + outline_width)
    // beyond the border-box. Reuses border_style enum + dash plumbing —
    // CSS spec lists the same line-style keyword set for outline.
    // none/hidden/zero-width short-circuit. Paints after children so
    // it stays on top of everything inside the box.
    if (outline_width_ > 0
            && outline_style_ != BorderStyle::none
            && outline_style_ != BorderStyle::hidden) {
        canvas.set_stroke_color(outline_color_);
        canvas.set_line_width(outline_width_);

        const float w = outline_width_;
        if (outline_style_ == BorderStyle::dashed) {
            const float dashed[2] = { 3.0f * w, 3.0f * w };
            canvas.set_line_dash(dashed, 2, 0.0f);
        } else if (outline_style_ == BorderStyle::dotted) {
            const float dotted[2] = { 1.0f * w, 2.0f * w };
            canvas.set_line_dash(dotted, 2, 0.0f);
        }

        // Inflate around all four sides: stroke center at offset+w/2.
        const float inflate = outline_offset_ + outline_width_ * 0.5f;
        const float ox = -inflate;
        const float oy = -inflate;
        const float ow = bounds_.width + 2.0f * inflate;
        const float oh = bounds_.height + 2.0f * inflate;
        // Outline corner radius mirrors the border-box corner radius
        // expanded by the same inflate distance — matches CSS UA
        // behavior where the outline follows the box's corner curvature.
        if (eff_r > 0) {
            canvas.stroke_rounded_rect(ox, oy, ow, oh,
                                       eff_r + inflate);
        } else {
            canvas.stroke_rect(ox, oy, ow, oh);
        }

        if (outline_style_ == BorderStyle::dashed
                || outline_style_ == BorderStyle::dotted) {
            canvas.set_line_dash(nullptr, 0, 0.0f);
        }
    }

    // No generic focus ring is painted here; text-capable widgets provide
    // their own focus affordance.
    if (has_focus_ && focusable_ &&
        access_role_ != AccessRole::slider &&
        access_role_ != AccessRole::toggle &&
        access_role_ != AccessRole::meter) {
        // Intentionally empty: TextEditor handles its own focus border, so
        // skip the generic ring.
    }

    // Effect overlay — painted on TOP of the subtree but INSIDE the effect's
    // compositing layer(s), so it composites as part of the effect (e.g. a
    // vignette's radial-gradient edge darkening). Only meaningful when the
    // effect actually pushed a layer.
    //
    // LIMITATION (revisit when overlays-in-chains matter): this draws into the
    // INNERMOST (top) still-open layer — correct for the single-effect path
    // (the only non-chain path today). In a multi-effect EffectChain like
    // [vignette, blur], the layers stack vignette→blur, so the vignette's
    // overlay would draw into the blur layer and get blurred. Wiring an overlay
    // to composite into a SPECIFIC effect's layer (pop-interleaved with the
    // overlay draws) is the fix if/when that combination is needed.
    if (effect_ && layers.layers_pushed > 0)
        effect_->paint_overlay(canvas, 0, 0, bounds_.width, bounds_.height);
}

void View::paint_content(canvas::Canvas& canvas, const EffectLayerState& layers,
                         std::int64_t& children_ns) {
    // The subtree's own content, painted INSIDE the effect/opacity layers that
    // push_effect_layers opened. Kept as one unit so FU-3's subtree cache can
    // wrap exactly this (background/border/paint()/children/decorations) while
    // the animatable layer wrappers stay outside the cache.
    // An import-resolved ancestor clip wraps this view's OWN ink — its shadow,
    // its box, its widget painting — and is released before the children, each
    // of which carries the rectangle its own CSS clip chain resolves to. That
    // asymmetry against `overflow` below is the point: `overflow` clips the
    // subtree, this clips the view, and only the latter can express a child
    // that escapes a clip its parent is inside.
    const bool has_ancestor_clip = ancestor_clip_rect().has_value();
    const auto open_ancestor_clip = [&] {
        if (!has_ancestor_clip) return;
        const Rect& r = *ancestor_clip_rect();
        canvas.save();
        // CSS clips overflow to the clipper's ROUNDED padding box, so a child
        // with square corners inside a rounded card is cut to the card's curve.
        // Clipping to the bare rectangle paints that child square into the
        // corner and the card reads as unrounded even though its border curves.
        const auto& cr = ancestor_clip_radii();
        const float m = 0.5f * std::min(r.width, r.height);
        const float tl = std::min(cr[0], m), tr = std::min(cr[1], m);
        const float br = std::min(cr[2], m), bl = std::min(cr[3], m);
        const bool rounded =
            (tl > 0.5f || tr > 0.5f || br > 0.5f || bl > 0.5f) &&
            canvas.supports(canvas::CanvasCapability::clip_path_svg);
        if (!rounded) {
            canvas.clip_rect(r.x, r.y, r.width, r.height);
            return;
        }
        const float x = r.x, y = r.y, w = r.width, h = r.height;
        std::ostringstream d;
        d << "M " << (x + tl) << " " << y
          << " H " << (x + w - tr)
          << " A " << tr << " " << tr << " 0 0 1 " << (x + w) << " " << (y + tr)
          << " V " << (y + h - br)
          << " A " << br << " " << br << " 0 0 1 " << (x + w - br) << " " << (y + h)
          << " H " << (x + bl)
          << " A " << bl << " " << bl << " 0 0 1 " << x << " " << (y + h - bl)
          << " V " << (y + tl)
          << " A " << tl << " " << tl << " 0 0 1 " << (x + tl) << " " << y << " Z";
        canvas.clip_path_svg(d.str());
    };
    const auto close_ancestor_clip = [&] {
        if (has_ancestor_clip) canvas.restore();
    };

    // The shadow is painted before the view's own `overflow` clip is installed
    // — a box does not clip its own outset shadow — but an ANCESTOR's clip does
    // cut it, so when there IS a shadow it gets its own scope. Skipped
    // otherwise, so the common case installs the rectangle exactly once.
    const bool clip_shadows = has_ancestor_clip && has_box_shadow();
    if (clip_shadows) open_ancestor_clip();
    paint_outset_shadows(canvas);
    if (clip_shadows) close_ancestor_clip();

    // A captured browser paint rect can extend one snapped device edge past
    // the solved fractional bounds. Defer only this view's own overflow clip
    // until after its background/border paint so that edge is not cut back to
    // the stale logical box. Descendants still receive the original solved
    // overflow clip, and no layout or hit-testing geometry changes.
    const bool defer_self_overflow_clip = has_captured_box_paint_rect() &&
        (has_background_color() || has_background_gradient() || has_border());
    if (!defer_self_overflow_clip)
        apply_overflow_clip(canvas);
    apply_clip_path(canvas);

    open_ancestor_clip();
    paint_background_and_border(canvas);

    // `open_ancestor_clip()` owns a canvas save/restore pair. Install the
    // deferred overflow clip only after that temporary scope closes: overflow
    // is a subtree clip, so it must remain live while children paint.
    // Re-open the ancestor scope for this view's widget ink; the persistent
    // outer canvas scope still carries both clip-path and overflow into the
    // child traversal below.
    if (defer_self_overflow_clip) {
        close_ancestor_clip();
        apply_overflow_clip(canvas);
        open_ancestor_clip();
    }

    // Widget-specific painting. The outer timer wraps the whole paint_all body,
    // so `paint(canvas)` no-op overrides on styled containers still get
    // accurate self-time attribution.
    paint(canvas);
    close_ancestor_clip();

    // Time only the recursive child paint so self_ns = outer - children in
    // paint_all correctly attributes framework drawing to this view.
    auto children_t0 = std::chrono::steady_clock::now();
    paint_children_in_order(canvas);
    children_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now() - children_t0).count();

    paint_post_decorations(canvas, layers);
}

void View::paint_content_maybe_cached(canvas::Canvas& canvas,
                                      const EffectLayerState& layers,
                                      std::int64_t& children_ns) {
    if (auto* cache = dynamic_cast<detail::RasterContentCache*>(scene_cache_.get())) {
        const auto m = canvas.current_transform();
        const auto paint_bounds = self_paint_bounds();
        const bool paint_bounds_match_border_box =
            paint_bounds.x == 0.0f && paint_bounds.y == 0.0f &&
            paint_bounds.width == bounds_.width && paint_bounds.height == bounds_.height;
        const float device_width = bounds_.width * m.a;
        const float device_height = bounds_.height * m.d;
        const bool integral_device_extents =
            std::isfinite(device_width) && std::isfinite(device_height) && device_width >= 1.0f &&
            device_height >= 1.0f && device_width == std::floor(device_width) &&
            device_height == std::floor(device_height);
        const bool eligible =
            child_count() == 0 && canvas.supports(canvas::CanvasCapability::retained_layer_cache) &&
            m.b == 0.0f && m.c == 0.0f && m.a > 0.0f && m.d > 0.0f && std::isfinite(m.a) &&
            std::isfinite(m.d) && std::isfinite(m.e) && std::isfinite(m.f) &&
            m.e == std::floor(m.e) && m.f == std::floor(m.f) && bounds_.width > 0.0f &&
            bounds_.height > 0.0f && shadows_.empty() &&
            // Snapshot dimensions round up to whole pixels. Replaying that
            // image into a fractional device extent would squeeze its pixels.
            integral_device_extents &&
            // Captured browser paint can extend beyond the layout box by a
            // snapped edge. The retained layer is still border-box sized, so
            // record such views directly until the cache can retain that full
            // paint extent and key it for invalidation.
            paint_bounds_match_border_box &&
            // The retained layer covers only the border box. Painted outlines,
            // like shadows, can extend beyond it and must stay on the direct path.
            !(outline_width_ > 0.0f && outline_style_ != BorderStyle::none &&
              outline_style_ != BorderStyle::hidden);
        if (!eligible) {
            PULP_TRACE_INSTANT_ARGS("canvas", "view_raster_cache_bypass", "view_id", id_.c_str());
            scene_cache_valid_ = false;
            canvas.invalidate_layer(cache->layer);
            cache->layer = {};
            paint_content(canvas, layers, children_ns);
            return;
        }
        if (!scene_cache_valid_ || !canvas.layer_valid(cache->layer) ||
            cache->width != bounds_.width || cache->height != bounds_.height ||
            cache->scale_x != m.a || cache->scale_y != m.d) {
            PULP_TRACE_INSTANT_ARGS("canvas", "view_raster_cache_miss", "view_id", id_.c_str());
            canvas.invalidate_layer(cache->layer);
            cache->layer = {};
            scene_cache_valid_ = false;
            pulp::runtime::ScopedAllocAllowed allow;
            const auto opened =
                canvas.begin_layer({0.0f, 0.0f, bounds_.width, bounds_.height}, true);
            if (!opened) {
                paint_content(canvas, layers, children_ns);
                return;
            }
            paint_content(canvas, layers, children_ns);
            cache->layer = canvas.end_layer();
            cache->width = bounds_.width;
            cache->height = bounds_.height;
            cache->scale_x = m.a;
            cache->scale_y = m.d;
            scene_cache_valid_ = canvas.layer_valid(cache->layer);
            if (!scene_cache_valid_) {
                paint_content(canvas, layers, children_ns);
                return;
            }
        } else {
            PULP_TRACE_INSTANT_ARGS("canvas", "view_raster_cache_hit", "view_id", id_.c_str());
        }
        canvas.draw_layer(cache->layer);
        return;
    }
    // Not caching, or a backend that cannot record (CoreGraphics,
    // RecordingCanvas, base): paint the subtree directly, every frame. This is
    // the honest fallback — nothing blanks on a non-scene_cache backend.
    if (!subtree_cached_ ||
        !canvas.supports(canvas::CanvasCapability::scene_cache)) {
        paint_content(canvas, layers, children_ns);
        return;
    }

    if (!scene_cache_valid_) {
#ifndef NDEBUG
        // A cached subtree only re-records on mutation (see
        // invalidate_subtree_caches_up). A descendant that animates on its own
        // clock — updating a uniform every vsync WITHOUT calling
        // request_repaint() — would therefore freeze at this recorded frame.
        // set_subtree_cached() documents this as caller error, but a descendant
        // can START animating AFTER opt-in, so check at RECORD time and log-warn
        // once, turning a silent freeze into a loud, actionable diagnostic. Debug
        // builds only; zero cost in release.
        static std::atomic<bool> s_warned_frozen{false};
        if (needs_continuous_frames(this) &&
            !s_warned_frozen.exchange(true, std::memory_order_relaxed)) {
            pulp::runtime::log_warn(
                "set_subtree_cached: a cached subtree contains a "
                "needs_continuous_frames() descendant; it will freeze at its "
                "recorded frame until an unrelated mutation invalidates the "
                "cache. Do not cache continuously-animating subtrees.");
        }
#endif
        // Cache MISS: record the subtree once. Recording re-walks the tree and
        // legitimately allocates (the SkPicture command buffer, per-view
        // corner-path strings, gradient marshalling). That is a non-realtime
        // event by definition — it replaces the N allocating frames that would
        // otherwise re-walk — so suspend the paint no-alloc contract for exactly
        // this record via ScopedAllocAllowed (narrow, cache-miss-only). The
        // lambda paints paint_content INTO the recording canvas; children_ns is
        // filled through the captured reference so self-time attribution still
        // works on the miss frame.
        pulp::runtime::ScopedAllocAllowed alloc_ok;
        scene_cache_ = canvas.record_scene(
            bounds_.width, bounds_.height,
            [this, &layers, &children_ns](canvas::Canvas& rec) {
                paint_content(rec, layers, children_ns);
            });
        scene_cache_valid_ = (scene_cache_ != nullptr);
        if (scene_cache_valid_)
            canvas::note_scene_record();
    }

    // Replay the recording. On a cache HIT children are NOT re-walked, so
    // children_ns stays 0 and the whole replay is attributed as self-time
    // (which it is — one drawPicture). If replay is refused (foreign recording,
    // defensive), fall back to a direct paint so the frame is never blank.
    if (scene_cache_valid_ && scene_cache_ && canvas.draw_scene(*scene_cache_)) {
        canvas::note_scene_replay();
        return;
    }
    paint_content(canvas, layers, children_ns);
}

void View::paint_all(canvas::Canvas& canvas) {
    if (!visible_) return;

    // Treat paint like the audio thread. Any allocation inside this scope is a
    // real-time-safety bug. The guard is a thread-local counter in debug builds
    // and compiles away under NDEBUG; sanitizer / debug-allocator hooks read
    // pulp::runtime::is_in_no_alloc_scope() to detect violations.
    pulp::runtime::ScopedNoAlloc no_alloc_guard;

    // Time the whole paint_all body: background, border, gradients, clipping,
    // shadows, layer setup, the paint() override, inset shadows, outlines, and
    // layer restores. With the outer-scope timer,
    // self_ns = (outer total) - (children total), which correctly attributes
    // framework drawing to the view.
    auto outer_t0 = std::chrono::steady_clock::now();
    std::int64_t children_ns = 0;

    canvas.save();
    canvas.translate(bounds_.x, bounds_.y);

    // Disabled state: reduce opacity (CSS :disabled equivalent)
    if (!enabled_) canvas.set_opacity(0.4f);

    apply_canvas_transforms(canvas);

    // Open the backdrop + effect/opacity/filter/mask/blend compositing layers.
    // The returned state is the EXACT imbalance pop_effect_layers must unwind —
    // the one deliberate save-depth asymmetry, owned by this greppable pair.
    const EffectLayerState layers = push_effect_layers(canvas);

    // Everything painted INSIDE those layers (the FU-3 subtree-cache unit).
    // Routed through the cache wrapper: when set_subtree_cached(true) and the
    // backend records, this replays a recorded scene instead of re-walking the
    // subtree; otherwise it is a straight-through paint_content call. The
    // effect/opacity layers above stay LIVE (outside the cache) so animating
    // them never re-records.
    paint_content_maybe_cached(canvas, layers, children_ns);

    pop_effect_layers(canvas, layers);

    // Always-visible tracing reminder. In a PULP_TRACING=ON build the root View
    // stamps a small "◉ TRACING" corner pill on every frame so a developer can
    // never forget that Perfetto tracing is compiled into this binary while
    // looking at the plugin UI. `if constexpr (kTracingEnabled)` discards the
    // entire block in the default OFF build: no branch, no symbols, no per-frame
    // cost. Drawn here — after the view's own compositing-layer restores but
    // before the outer restore — so it lands on top of the whole subtree, is not
    // dimmed by any root-level opacity/filter layer, and is still positioned in
    // the root's local coordinate space. The literal label is 11 UTF-8 bytes,
    // so the temporary std::string the canvas API builds stays in SSO and never
    // heap-allocates inside the paint_all no-alloc scope. Only the root paints
    // it (parent_ == nullptr); a golden-screenshot harness can suppress it via
    // set_tracing_badge_visible(false), and an application can move it onto its
    // own header line with set_tracing_badge_placement(). The label is centred on
    // its measured ink rather than placed at a fraction of the pill height.
    if constexpr (pulp::runtime::kTracingEnabled) {
        if (parent_ == nullptr && tracing_badge_should_paint()) {
            const auto placement = tracing_badge_placement();
            canvas.set_font("system", placement.font_px);
            const auto metrics = canvas.measure_text_full(kTracingBadgeLabel);
            const auto layout = tracing_badge_layout(
                bounds_.width, metrics.width, metrics.ascent, metrics.descent,
                placement);
            // High-contrast: near-black translucent pill, bright amber glyph.
            // Fixed diagnostic-overlay colors by design — this dev-only tracing
            // badge is deliberately not themeable, so the literals are not routed
            // through resolve_color.
            canvas.set_fill_color(canvas::Color::rgba8(20, 20, 24, 220));  // token-lint:allow
            canvas.fill_rounded_rect(layout.pill_x, layout.pill_y,
                                     layout.pill_width, layout.pill_height,
                                     layout.pill_height * 0.5f);
            canvas.set_fill_color(canvas::Color::rgba8(255, 190, 60, 255));  // token-lint:allow
            canvas.fill_text(kTracingBadgeLabel, layout.text_x, layout.baseline_y);
        }
    }

    canvas.restore();

    // Timing write-back. Outer delta covers all framework drawing + paint() +
    // inset shadows + layer restores. Subtract children to get true self-time
    // even when the view has no paint() override. Saturating cast at uint32_t
    // max (~4.29s) so a pathological frame doesn't wrap.
    auto outer_dt = std::chrono::steady_clock::now() - outer_t0;
    auto total_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(outer_dt).count();
    // children_ns was filled by paint_content (the recursive child-paint time).
    auto self_ns = total_ns - children_ns;
    if (self_ns < 0) self_ns = 0;  // defensive against clock skew on a single core
    last_paint_self_ns_ = static_cast<std::uint32_t>(
        std::min<std::int64_t>(self_ns, std::numeric_limits<std::uint32_t>::max()));
    last_paint_with_children_ns_ = static_cast<std::uint32_t>(
        std::min<std::int64_t>(total_ns, std::numeric_limits<std::uint32_t>::max()));
}

}  // namespace pulp::view
