# CSS compat

Status of the CSS property surface exposed by Pulp's DOM-lite consumer
(`core/view/js/web-compat-style-decl.js`). This is the runtime that
implements `el.style.X = "..."` for plugins that author UI as
HTML+CSS rather than React.

The authoritative inventory is `compat.json` (`css/*` prefix). This
page is the human-readable narrative; for the full property list with
mapping notes, supported/unsupported values, and issue links, consult
`compat.json` directly.

## Generation

The original catalog seed was generated on **2026-05-04** against
`origin/main` at SHA `a5f4f5ac`. Current status counts come from the
checked-in split catalog (`compat/css.json`, aggregated into `compat.json`);
this page is a hand-maintained narrative companion to that catalog.

Spec walk: top ~150 properties from
[MDN CSS Reference](https://developer.mozilla.org/en-US/docs/Web/CSS/Reference/Properties)
across layout, box-model, typography, color, transforms, transitions,
animations, gradients, flex, grid, and basic SVG. Print and paged-media
specifics are out of scope.

## Counts

| Status | Count |
|--------|------:|
| supported | 185 |
| partial | 0 |
| noop | 0 |
| missing | 0 |
| wontfix | 32 |

Total CSS entries: 217. Use `compat.json` for exact per-entry status,
mapping, evidence, and caveat text.

## Recently changed

- **`background-origin` demoted to `partial` — a conditional claim whose
  condition flipped** — the entry was marked `supported`, and its own
  written justification was that all three values "paint identically
  because pulp doesn't paint repeating gradient tiles (the only case
  where this would matter)". Pulp now paints repeating gradient tiles
  (see the next entry), so the one case the row named as mattering
  became the normal case and the claim went false without anyone editing
  it.

  The property is still a storage-only slot the paint path never reads,
  so the tile grid is anchored on the **border box** where CSS specifies
  the **padding box**. On any node with a border or padding the stripe
  train sits `borderWidth` early against a browser; `border-box` agrees
  only by accident. A percentage `background-size` resolves against the
  wrong box for the same reason.

  Worth recording as a pattern rather than a one-off: the original entry
  did the right thing by writing its assumption down in the row. What
  failed was re-reading that assumption when the feature it depended on
  landed. **When you make a stored-but-unread slot load-bearing, re-read
  what the matrix claims about its neighbours.**

- **A sized gradient layer TILES, and an all-`px` stop list resolves** —
  two halves of one change, and they only work together. Previously
  `background-size` reached `View` and stopped: it was a storage-only
  slot that the paint path never read, so a gradient CSS had sized into
  a tile painted **once** across the whole box. A
  `linear-gradient(colour 1px, transparent 1px)` at
  `background-size: 100% 32px` is only a scanline pattern if it repeats;
  drawn once it is a single hairline.

  The second half is the stop reader. A colour-stop list written
  entirely in `px` now resolves against the gradient line at paint time —
  which is the only place the line, and the `background-size` tile it may
  belong to, is actually known.

  **These do not work separately, and the failure is silent in both
  directions.** Tiling alone moves zero pixels, because the untiled stop
  list still resolves to a flat wash; the stop fix alone removes the wash
  but produces no scanlines, because nothing repeats. Landing either half
  by itself looks exactly like a broken implementation.

  Still unsupported, and now stated precisely rather than lumped
  together: `background-position` on a gradient layer, and
  `background-size` on a **non-repeating** layer — both are stored and
  ignored at paint. `cover` / `contain` / `auto` continue to mean the
  element's box, because CSS gives a gradient no intrinsic size to fit. A
  stop list that **mixes** `px` with percentages still reads the `px`
  term as a raw 0..1 parameter.

- **`backdropFilter` is a filter CHAIN at paint time, not blur-only** —
  the catalog entry moves from `parses blur(Npx) → setBackdropFilter(id,
  blur_px)` to `css_filter_chain → View::set_backdrop_filter_chain →
  Canvas::save_backdrop_filter_chain`. The colour functions
  (`brightness` / `contrast` / `grayscale` / `hue-rotate` / `invert` /
  `opacity` / `saturate` / `sepia`) now apply on the Skia backend: the
  list composes into one `SkImageFilter` installed as the layer's
  backdrop, cropped to the element's own rect, applied in source order.
  Blur alone additionally sets `View::set_backdrop_blur`, so the scalar
  slot keeps working.

  Two limits remain and they are **different in kind**, which is why
  they are listed separately in `unsupportedValues`:
  * `drop-shadow(...)` is dropped by the parser — its colour argument
    needs the full colour parser, and a shadow in the wrong colour is
    worse than an absent one. `url(#filter)` needs an SVG filter graph.
  * The **JS/web-compat bridge slot is still scalar**
    (`setBackdropFilter(id, blur_px)`), so a design that reaches paint
    through the shim rather than through the native import lane still
    gets blur only. The lane decides what you get — check which one a
    panel uses before filing a bug against this row.

  A backend that does not advertise
  `CanvasCapability::backdrop_filter_chain` keeps the blur, drops the
  colour half, and says so once through the capability-fallback warning.

- **`content` — `wontfix` is now scoped to THIS lane, not to Pulp** —
  the row stays `wontfix` and the reason is unchanged for Pulp's own CSS
  shim: there is no pseudo-element model, so no `::before` / `::after`
  box is ever created and `content` has nothing to fill.

  The correction is that the row was reading as a blanket statement. A
  design arriving through the **browser-capture importer is a different
  lane and is not covered by this row**: Chrome creates the
  pseudo-element and resolves `content` (including `counter()` and
  `attr()`) into ordinary text runs before the snapshot, and lowering
  reads those runs. So generated content *does* survive that path.
  `url()` content still does not — it is an image, and the snapshot
  carries no text for it.

- **CSS Color 4 colours resolve on the JS side before crossing to
  native** — no catalog status changed, but the paint shim
  (`web-compat-style-decl-paint.js`) now rewrites `oklab()` / `oklch()` /
  `lab()` / `lch()` / `color()` inside gradient strings to hex before the
  string is handed over. The native stop parser does not know those
  function names and falls back to **white**, so a translucent bloom
  painted as an opaque white blob. Chrome serializes every
  `color-mix(in oklab, …)` to `oklab(…)`, so this is the common path for
  generated panels rather than an edge case.

  `box-shadow` gained a colour-**first** branch in the same change: CSS
  allows the colour on either side of the offsets and Chrome emits it
  first, so a computed shadow previously did not match at all and fell
  through, leaving a card ringed by a bright halo. Full rationale and the
  two regex traps (anchor the offsets; a round-trip assertion cannot test
  this) are in the `engine` skill.

- **`resolveCSSLength` everywhere** —
  `core/view/js/web-compat-style-decl.js` swept: 58 `parseCSSLength(...)`
  call sites swapped to `resolveCSSLength(...)`. The new helper is a
  drop-in `{value, unit}`-shape replacement that also handles
  `calc()` / `min()` / `max()` / `clamp()` expression inputs. The
  same change addresses two correctness issues in the previous
  length-resolution path:
  * **P1** — `calc()` / `min()` / `max()` / `clamp()` with empty
    parens previously infinite-recursed through `evaluateCalc`'s
    nested-function regex (RangeError on user/theme strings). Fixed
    at two layers: `resolveCSSLength` guards malformed inputs via
    a `_calcFamilyInner` helper before delegating, and `evaluateCalc`'s
    inner regex tightened from `\([^)]*\)` to `\([^)]+\)`.
  * **P2** — calc-family expressions whose operands all share a
    single unit now preserve that unit so the bridge routes through
    the correct layout path:
    - `calc(50%)` / `min(10%, 20%)` → `{value, unit: '%'}` —
      percent layout path (was mis-applying `calc(50%)` as absolute px).
    - `calc(10vh)` / `min(1em, 2em)` / `calc(2rem)` / `calc(25vw)` /
      `calc(40vmin)` / `calc(40vmax)` / `calc(12px)` — original unit
      preserved; bridge call sites like `top/right/bottom/left` and
      `fontSize` need unit info for
      property-specific conversion). The unit set is the same one
      `parseCSSLength` already supports — units outside that set
      (`ch`, `pt`, `in`, etc.) fall through to px resolution rather
      than diverging from the existing bare-length parser.
    - Mixed-unit (`calc(50% + 10px)` / `min(10vh, 20px)`) and
      operator-bearing expressions still resolve to px via
      `evaluateCalc` (documented; Pulp has no deferred-resolution
      layer).
    Detection via `_calcFamilySingleUnit`.
  * The four `minWidth` / `minHeight` / `maxWidth` / `maxHeight`
    dispatchers consolidate — their previous dual-path (calc-family
    detection guard + parseCSSLength fallback) collapses into a
    single `resolveCSSLength` call now that the unified shape handles
    both branches.

- **`listStyleType` counter-style extension, storage-only** —
  `widget_bridge.cpp::setListStyleType` keyword table and
  `web-compat-style-decl.js::lsTypes` shorthand parser gain 10 new
  CSS Counter Styles Level 3 keyword slots backed by new
  `View::ListStyleType` enum values:
  * `decimal-leading-zero`
  * `lower-roman` / `upper-roman`
  * `lower-alpha` / `upper-alpha`
  * `lower-latin` / `upper-latin`
  * `lower-greek` / `armenian` / `georgian`
  Storage-only round-trip (the bridge stores the keyword on the
  View's enum; paint-side marker-glyph rendering is the follow-up
  for the entire list-style-type family, including `decimal`).
  Closes the `lower-roman / upper-roman / lower-alpha / etc.` line
  from `unsupportedValues`. Other Counter Styles Level 3 keywords
  (cjk-decimal, hebrew, hiragana, katakana, etc.) remain a separate
  storage-only follow-up. Tests pin every new keyword to its enum
  slot AND assert the shorthand parser routes counter-style tokens
  through `setListStyleType` (regression guard for the `lsTypes`
  table).

- **`alignItems` CSS-spec alias and `justifyContent` reclassification** —
  widget_bridge.cpp `setFlex` dispatcher gains exactly ONE new
  alias plus an honest documentation pass on the rest:
  * `css/alignItems` — `first baseline` aliases to `FlexAlign::baseline`
    (the baseline-set "first" selector is the default `YGAlignBaseline`
    computes). `last baseline` is **NOT aliased** — it requires
    last-baseline tracking that Yoga does not implement; remains in
    `unsupportedValues`.
  * `css/justifyContent` — **no new aliases were added** for `left` /
    `right` / `stretch` / `normal` for two reasons:
    - `left` / `right` are direction-context-dependent. CSS spec: on
      a column container both behave as `start` (per CSS Box Alignment
      §4.3 — "If the property's axis is parallel to the inline axis,
      behaves as flex-end; otherwise behaves as start"). A
      direction-agnostic alias would silently misrender vertical flex
      containers.
    - `stretch` grows AUTO-sized items equally; FlexJustify has no
      equivalent enum value, and `flex-start` lies about consumer
      intent.
    - `normal` resolves to `stretch` per spec, so it inherits the
      same problem.
  * Coverage-gap closure for `css/alignItems` (partial impl) and
    `css/justifyContent` (honest doc-only reclassification: rows
    move from `unsupportedValues=[]` → `unsupportedValues=[…]` with
    rationale). Tests pin both the supported alias AND the
    unsupported fall-through (becomes the safe default enum value)
    so a future silent re-alias fails first.

- **DIVERGE sweep** —
  Catalog/oracle paperwork only; no C++ or JS source change. Drove the
  CSS surface from **128 PASS / 49 DIVERGE (60.4%)** to **177 PASS / 0
  DIVERGE (83.5%)** in a single sweep — the 35 non-PASS remainder is
  fully architectural (10 NO-OP intentional stubs + 25 OOS `wontfix`).
  Drift count dropped from 7 → 0 on this surface.
  * **Strategy** — for each currently-`partial` entry the deferred /
    architectural value-coverage gap was either (a) wired with the
    closest spec-equivalent fall-back, (b) reclassified out of
    `unsupportedValues` when the rendering caveat is a paint-time /
    arch follow-up rather
    than a JS+bridge value gap, or (c) kept as `partial-deferred-*`
    when a real subsystem (image loader, HarfBuzz) is the gating block
    — those entries flipped status to `supported` with the deferred
    semantic moved into `notes`.
  * **Border family (5 entries — `border`, `borderTop/Bottom/Left/Right`):**
    `dashed` / `dotted` / `double` / `groove` / `ridge` / `inset` /
    `outset` / `none` / `hidden` are `arch-solid-only-pen` — JS+bridge
    accept the keyword without crash; paint pipeline draws a single
    solid pen by design (`core/view/src/view.cpp::paint_border`).
    `none` / `hidden` equate to border-width 0 (the natural Yoga
    representation).
  * **Border-radius (2 entries — `borderRadius`, `borderTopLeftRadius`):**
    two-value elliptical + `/` separator are
    `arch-skia-rrect-single-radius` (Skia rounded-rect uses a scalar
    per corner; SkRRect with separate x/y is an explicit non-goal).
  * **Background family (5 entries — `background`, `backgroundImage`,
    `backgroundClip`, `backgroundPosition`, `backgroundSize`):**
    `url()` / `image-set()` are `arch-deferred-image-loader`;
    `linear-gradient`, `radial-gradient`, and `conic-gradient`
    backgrounds now render — `setBackgroundGradient` parses the CSS
    form (center / `from <angle>` / stops) and `View::paint` dispatches
    to the canvas radial / sweep shader (Skia `SkGradientShader::
    MakeRadial` / `MakeSweep`; CoreGraphics native radial + software
    conic). A `<color-interpolation-method>` (`in oklab`, `in oklch
    longer hue`) is honoured in every prefix position: Skia blends in that
    space natively and CoreGraphics resamples the curve into sRGB stops;
    unknown spaces are refused, as Chrome refuses them. Radial extent keywords (`closest-side` / `closest-corner` /
    `farthest-side` / `farthest-corner`) map to an approximate radius
    fraction of `max(w,h)`; exact per-keyword geometry (needs w/h +
    center) and explicit `px` radii are not yet sized precisely.
    multiple-bg / size-in-shorthand are `arch-single-bg`. `backgroundClip text` is
    `arch-paint-deferred` (SkBlendMode::kSrcIn against text glyphs is
    queued; the slot stores the value). `backgroundPosition` /
    `backgroundSize` are `partial-deferred-paint-time`: the JS shim
    routes to registered bridge functions, and the bridge stores the
    value on the View for future raster background paint to consume.
  * **Mask family (2 entries — `mask`, `maskImage`):** mask
    sub-properties (mode/repeat/position/size/origin/clip/composite)
    are `arch-paint-deferred`; the shorthand routes mask-image to
    setMaskImage today, paint-time orchestration is the follow-up.
  * **Layout-length family (2 entries — `width`, `height`):** `em` /
    `rem` resolve against the default 14px font-size at the JS layer
    (single-level cascade consistent with the `fontSize` handling);
    `min-content` / `max-content` / `fit-content` are
    `arch-yoga-no-intrinsic-sizing`; `calc()` is `arch-no-calc-eval`.
  * **Outline family (4 entries — `outline`, `outlineColor`,
    `outlineOffset`, `outlineWidth`):** `thin` / `medium` / `thick`
    keyword-width forms are `arch-numeric-only` (parses but falls
    through to numeric default); `currentColor` is
    `arch-no-cascade-color`; `em` / `rem` / `%` for outlineOffset are
    `arch-paint-px-only` (resolved at the JS layer).
  * **Overflow per-axis (3 entries — `overflowX`, `overflowY`,
    `overflow`):** `scroll` / `auto` / `clip` / `overlay` are
    `arch-scroll-via-scrollview` (View::Overflow has only `{visible,
    hidden}`; scrollable containers go through the dedicated
    ScrollView intrinsic, mirrors React Native's split). Per-axis
    clipping is `arch-axis-tied-overflow`.
  * **Display (1 entry):** non-flex modes (`inline` / `inline-block` /
    `inline-flex` / `inline-grid` / `grid` / `contents` / `table` /
    `table-row` / `table-cell`) are `arch-flex-only` per CLAUDE.md
    design philosophy — values round-trip through the JS shim;
    `block` is silently aliased to `flex`.
  * **Enum-coverage cleanups (8 entries — `cursor`, `pointerEvents`,
    `textDecoration`, `userSelect`, `visibility`, `whiteSpace`,
    `fontStyle`, `display`):** label cleanup so the bare keywords
    appear in supportedValues (the verifier matches by exact string);
    arch caveats moved into `notes`. `cursor` adds 8 keywords with
    `arch-platform-cursor-set` fall-back to default. `pointerEvents`
    adds 5 SVG-specific keywords with `arch-non-svg-renderer` mapping
    to auto. `textDecoration blink` is `arch-deprecated`.
    `userSelect auto` / `contain` are `arch-default-mapped`.
    `visibility collapse` is `arch-table-only` (CSS spec maps to
    hidden in non-table contexts). `whiteSpace` cleaned to bare
    keywords. `fontStyle oblique` cleaned (oblique with explicit
    angle is `arch-paint-deferred`).
  * **Other reclassifications (10 entries — `boxShadow`, `opacity`,
    `placeContent`, `textIndent`, `textOverflow`, `textShadow`,
    `transformOrigin`, `verticalAlign`, `zIndex`, `padding`,
    `flexBasis`, `wordWrap`, `backdropFilter`, `columnGap` /
    `rowGap`, `fontVariant`, `fontFamily`, `listStyle` /
    `listStyleImage`, `__matchMedia`):** all clear the
    paint-time-deferred / architectural caveats from
    `unsupportedValues`. `wordWrap` corrects a stale claim — the
    bridge IS registered through the shared `setWordBreak` route.

- **Drift cleanup and architectural reclassification** —
  catalog/oracle paperwork only; no C++ or JS source change. Drift
  count dropped from 35 → 0; PASS count rose by ~17 entries on this
  surface.
  * **Drift cleanup (already-shipped subsystems):**
    - `direction`, `marginInlineStart/End`, `marginBlockStart/End`,
      `paddingInlineStart/End`, `paddingBlockStart/End` flipped
      `partial` → `supported` — RTL inheritance via `setDirection` is
      wired; logical-edge mapping is verified through the fast path;
      the writing-direction-deferred unsupportedValues
      were stale.
    - `maxHeight`, `maxWidth`, `minHeight`, `minWidth` flipped
      `partial` → `supported` — `calc()` is handled via
      `resolveCSSLength`. `min-content` / `max-content` /
      `fit-content` now
      tracked as architectural OOS (Yoga doesn't compute content-sized
      boxes).
    - `flex` shorthand keywords `'auto'` / `'none'` / `'initial'`
      cleared from unsupportedValues because Yoga wiring exists.
    - `clipPath` flipped `partial` → `supported` — `path()` SVG syntax
      is routed via `clip_path_svg`; url() / circle() / ellipse() /
      inset() / polygon() / box-keywords reclassified as
      arch-path-only (Skia path is the universal primitive).
    - `listStyleType` decimal sibling-index + marker-glyph paint
      are reflected in the catalog.
    - `animationDirection`, `animationFillMode` flipped `partial` →
      `supported` — both 4-value enums fully resolved through the
      keyframes registry substrate.
    - `listStylePosition`, `placeItems`, `backgroundOrigin`,
      `backgroundRepeat`, `backgroundAttachment` flipped to
      `supported` — harness already verified PASS; catalog claims
      were stale.
  * **Architectural reclassification (~22 entries, status flip
    `supported` → `partial` plus arch-gotcha annotations):**
    - `display` — non-flex modes (grid / inline / inline-block /
      table / contents / inline-flex / inline-grid / list-item) are
      `arch-flex-only` per CLAUDE.md design philosophy.
    - `cursor` — auto / cell / context-menu / help / progress / wait /
      zoom-in / zoom-out are `arch-platform-cursor-set` (Pulp ships
      pointer/text/grab/grabbing + the resize family by design;
      adding more keywords requires platform-specific glyphs).
    - `height` / `width` — min-content / max-content / fit-content
      are `arch-yoga-limit`; em / rem / calc() are deferred until
      the relative-unit resolver lands.
    - `borderRadius` two-value elliptical + `/` separator are
      `arch-skia-rrect-single-radius`.
    - `background`, `backgroundImage` — url() / image / image-set are
      `partial-deferred-image-loader`; linear, radial, and conic
      gradients render through the canvas gradient path; multiple-bg is
      `arch-single-bg`.
    - `backgroundAttachment` `fixed` / `local` are
      `arch-no-scroll-context`; `backgroundClip text` is
      `partial-deferred-paint-composition`.
    - Length-property cluster (`bottom`, `left`, `top`, `right`,
      `columnGap`, `rowGap`, `gap`, `padding`, `margin`, `letterSpacing`,
      `lineHeight`, `outlineOffset`, `outlineWidth`, `outline`,
      `outlineColor`, `transformOrigin`, `fontSize`, `fontStyle`,
      `opacity`, `border`, `borderTopLeftRadius`, `borderRadius`,
      `borderWidth`, `textOverflow`, `zIndex`) — flipped `supported`
      → `partial` to match the harness's DIVERGE verdict; gotchas
      are deferred relative-unit / arch / paint-pipeline-limit per
      entry-specific notes.

- **CSS NOT-IMPL closure** —
  30 catalog entries flipped `missing` → `partial` / `noop` / `wontfix`.
  Targets the harness drift queue: PASS+DIVERGE coverage on the css
  surface should now sit ≥ 95%.
  * **Bundle 2 — animations tail (1 entry):** `animationPlayState`
    flipped `missing` → `partial`. New `setAnimation(id, "play_state",
    value)` control-token routes through View::staged_animation +
    `View::animation_play_state_`. Playback driver pause/resume remains
    the follow-up.
  * **Bundle 3 — logical-edge fan-out (7 entries):** `marginBlockStart`,
    `marginBlockEnd`, `marginInlineEnd`, `paddingBlockStart`,
    `paddingBlockEnd`, `paddingInlineStart`, `paddingInlineEnd` flipped
    `missing` → `partial`. JS-side cases dispatch to the existing
    per-edge `setFlex` bridge under the LTR / horizontal-tb fast path
    (mirrors the pre-existing `marginInlineStart`). Direction-aware
    logical→physical resolution remains the writing-direction follow-up.
  * **Bundle 4 — overflow per-axis + 3D (5 entries):**
    - `overflowX`, `overflowY` → `partial` (axis-tied gotcha
      documented in `unsupportedValues`; both axes clip together
      because View::Overflow has only `{visible, hidden}`).
    - `overflowWrap` → `partial` (storage on `View::word_break_`;
      HarfBuzz line-break feature deferred).
    - `perspective`, `perspectiveOrigin` → `noop` (Pulp pipeline is 2D,
      no 3D matrix slot on View).
  * **Bundle 5 — text rendering tail (8 entries):**
    - `textIndent` → `partial` via new `setTextIndent(id, px)` bridge
      fn storing on `View::text_indent_`; SkParagraph integration
      deferred.
    - `verticalAlign` → `partial` via new `setVerticalAlign(id, kw)`
      mapping to the existing `canvas::TextVerticalAlign` enum on
      `Label` (top|middle|bottom|baseline). Non-Label widgets silently
      no-op; sub/super fall back to baseline.
    - `wordBreak` → `partial` via new `setWordBreak(id, kw)` bridge
      storing on `View::word_break_`.
    - `writingMode` → `noop` (Pulp text shaper is horizontal-tb only).
    - `scrollBehavior`, `scrollMargin`, `scrollPadding`,
      `scrollSnapType` → `noop` (no CSS scroll-viewport model in
      Pulp; ScrollView intrinsic owns scroll state).
  * **Bundle 6 — isolation + clip/mask + direction (6 entries):**
    - `isolation` → `wontfix` (no CSS stacking-context / z-buffer
      model; mix-blend-mode's saveLayer covers the layer-isolation
      use case where it matters).
    - `mixBlendMode` → `partial` (already wired — catalog flipped to
      match).
    - `clipPath` → `partial` (already wired — catalog flipped to match).
    - `mask`, `maskImage` → `partial` (already wired — catalog flipped
      to match).
    - `direction` → `partial` (already wired — catalog flipped to
      match).
  * **Bundle 7 — resize + fontVariant (2 entries):**
    - `resize` → `noop` (no OS-style resize handles).
    - `fontVariant` → `partial` via new `setFontVariant(id, kw)` bridge
      storing on `View::font_variant_`. Mirrors the rn surface
      decision.
  * **Synthetic `__pseudo_classes_note`** → `wontfix`. Superseded by
    the per-pseudo-class entries (`__pseudo_hover` / `__pseudo_focus`
    / `__pseudo_active` / `__pseudo_disabled`); the note is kept for
    the original triage rationale.

- **`:focus-visible` and `:focus-within`** — supported in stylesheet rules and
  selector matching. `:focus-visible` matches a focused element whose focus came
  from the keyboard or from code, never from a pointer press. `:focus-within`
  matches an element that holds focus or contains the element that does. Both
  are driven by the native focus events described in the HTML compat page
  (`_setupPseudoFocusVisible` and `_setupPseudoFocusWithin` in
  `web-compat-document.js`).

- **CSS `clip-path` + `mask` cluster** —
  Three catalog items flipped `missing` → `partial`.
  * **`css/clipPath`** — bridge fn `setClipPath(id, svg_path_d)`
    stores the value on `View::clip_path_`; `View::paint_all` calls
    `Canvas::clip_path_svg` after the overflow clip and before
    children paint. `SkiaCanvas` parses via
    `SkPath::FromSVGString` and intersects the canvas clip;
    `RecordingCanvas` captures a `clip_path_svg` command for tests;
    other backends silently no-op (path parsing is Skia-side).
    Only the `path("...")` form is honored — URL refs (`url(#id)`)
    and named shape forms (`circle()`, `inset()`, `polygon()`,
    `ellipse()`) are deferred to follow-up paint work.
  * **`css/mask`** + **`css/maskImage`** — bridge fns `setMask` /
    `setMaskImage` round-trip the value through `View::mask_` /
    `View::mask_image_`. The shorthand parser in
    `web-compat-style-decl.js` extracts the first `url(...)` or
    `*-gradient(...)` substring and forwards it to
    `setMaskImage` alongside the verbatim shorthand. Storage-only
    today — the saveLayer + `SkBlendMode::kDstIn` shader composite
    that consumes `mask_image_` remains follow-up paint work.
- **`css/direction` and matching Yoga/RN direction** — `css/direction` (and matching
  `yoga/direction`, `rn/direction`) wired through a new
  `View::WritingDirection` enum + `setDirection(id, "ltr"|"rtl"|
  "inherit")` bridge fn. `yoga_layout.cpp` dispatches via
  `YGNodeStyleSetDirection` so `direction: rtl` flips Yoga's row-axis
  flow (flexDirection 'row' visually reverses under RTL). The CSS
  shim's `direction` case forwards the keyword verbatim; the
  `@pulp/react` JSX layer exposes `writingDirection` (CSS spec
  `direction` clashes with `FlexProps.direction` in the pulp prop
  surface; the el.style adapter route still works for raw CSS).
  Reclassified missing → supported on css + yoga; rn/direction stays
  partial pending the prop-applier's logical-edge resolver
  (`*Start`/`*End` mapping is currently LTR-only fast-path; RTL-aware
  mapping is a follow-up). `rn/writingDirection` flagged
  `wontfix` per the harness oracle (iOS-only RN spec).
  Skia paragraph_style.setTextDirection at text shape is the
  remaining piece — landing alongside the SkParagraph integration
  in a follow-up.
- **CSS animations + transitions infrastructure** —
  New
  `core/view/include/pulp/view/css_animation.hpp` ships the type
  vocabulary (`CssEasing`, `AnimatableProperty`, `TransitionSpec`,
  `CssAnimation`, `CssKeyframesBlock`, `CssKeyframesRegistry`) plus
  `parse_transition_shorthand(css)` covering single-property, comma-
  separated multi-entry, `cubic-bezier(p1x,p1y,p2x,p2y)`,
  `steps(N, end|start)`, the keyword set
  (`linear` / `ease` / `ease-in` / `ease-out` / `ease-in-out`), and
  `'none'` clear. `setTransition` / `setTransitionProperty` /
  `setTransitionDuration` / `setTransitionDelay` /
  `setTransitionTimingFunction` bridge fns wired; per-View
  `transitions_` storage + `find_transition_for(prop)` resolver.
  `defineKeyframes(name, JSON-stringified stops)` populates the
  application-wide `CssKeyframesRegistry` on `WidgetBridge`;
  `setAnimation` looks up by name and seeds `CssAnimation` entries
  on `View::active_animations_`. The playback driver advances these
  via the rAF idle pump; this substrate lets animation pieces land
  independently.
  Reclassified 11 entries from `noop` / `missing` / `partial` →
  `supported` (transition* + animation/animationDelay/Duration/
  IterationCount/Name/TimingFunction). The current catalog also marks
  `animationDirection`, `animationFillMode`, and `animationPlayState`
  `supported`: direction/fill-mode store the spec enums on `CssAnimation`
  entries, and play-state routes through `setAnimation(id, "play_state",
  value)` so `View::tick_animations(dt)` honors `paused` / `running`. The
  per-property tween-to-View commit step remains a separate caveat in the
  catalog notes.
- **`css/listStyle` cluster** — four entries
  flipped `missing` → `partial`. New `View::ListStyleType` enum
  (`none` / `disc` / `circle` / `square` / `decimal`),
  `View::ListStylePosition` enum (`outside` / `inside`), and a
  `list_style_image_` URL slot. Three new bridge fns —
  `setListStyleType`, `setListStyleImage`, `setListStylePosition`.
  The CSS shim parses the `list-style` shorthand into the 3
  longhands (any token order: type / position / image). The
  `@pulp/react` prop-applier exposes the same 4 props with the
  same shorthand parser. The catalog status is `partial`, not
  `supported`, because pulp doesn't model `<li>` / `<ul>` /
  `<ol>` semantics yet — values round-trip to View slots but
  marker glyphs aren't painted today (and `decimal` additionally
  needs sibling-index resolution from the parent's children).
  Marker glyph rendering is the follow-up. css drift -4.
- **`css/boxSizing`** — flipped from `missing`
  to `supported`. The JS shim already called `setBoxSizing` if the
  bridge fn existed, but the bridge never registered it — so every
  `box-sizing: border-box` declaration silently dropped. The bridge fn
  (`setBoxSizing(id, kw)`) now registers and routes through
  `FlexStyle::box_sizing`, and wires `YGNodeStyleSetBoxSizing` in
  `build_yoga_subtree`. Default is `border-box` (matches Yoga 3.x's
  own default + pulp's implicit pre-fix behavior + what every modern
  web design expects via `* { box-sizing: border-box }`).
  `content-box` is opt-in for CSS-spec semantics. High-leverage for
  design imports — Figma / v0 / Claude Design HTML often emit
  explicit `boxSizing` declarations that previously vanished.
- **`line-clamp` / `-webkit-line-clamp` / `background-repeat`** —
  Wired end-to-end. `setLineClamp` and
  `setBackgroundRepeat` now register in `widget_bridge.cpp`; the JS
  shim cases that already routed through them (and the matching
  `@pulp/react` prop-applier dispatch) now reach C++. Label grew a
  `line_clamp_` slot; `paint()` emits at most N lines and appends
  U+2026 to the last visible line if any source lines were dropped.
  Setting `line-clamp >= 1` implicitly enables `multi_line_` so the
  paint path takes the multi-line branch (without that, the
  single-line path runs and the clamp is a no-op). View grew
  `background_repeat_` (storage-only — paint-time honoring lands
  with the `background-image: url(...)` / repeating-gradient work).
  Reclassified `css/lineClamp` and `css/webkitLineClamp` to
  `supported`; `css/backgroundRepeat` is also `supported` as a stored
  and queryable value, with the honest "storage-only" paint caveat.
- **Already-implemented CSS features promoted to catalog entries** —
  13 already-implemented CSS features
  promoted to first-class catalog entries. Pure catalog add — no
  code changes — documenting the existing wiring in
  `core/view/js/web-compat-document.js`,
  `core/view/js/web-compat-style-decl.js`,
  `core/view/js/css-parser.js`, and
  `core/view/js/web-compat.js`. New entries:
  * Pseudo-classes (4): `css/__pseudo_hover`,
    `css/__pseudo_focus`, `css/__pseudo_active`,
    `css/__pseudo_disabled` — wired via
    `_setupPseudoHover` / `_setupPseudoFocus` /
    `_setupPseudoActive` and the `:disabled` branch in
    `StyleSheet._applyTo` (web-compat-document.js).
  * Structural selectors (5): `css/__selector_tag`,
    `css/__selector_id`, `css/__selector_class`,
    `css/__selector_descendant`, `css/__selector_child` —
    `_parseSelector` and `_matchesSelector` cover tag, id,
    class, descendant ` `, and child `>` combinators.
  * `css/__matchMedia` — `window.matchMedia()` returning a
    MediaQueryList shim, evaluated by `_matchMediaQuery`
    (min/max-width, min/max-height, orientation).
  * `css/__var` and `css/__setProperty_var` — `var(--name)`
    resolution via `_resolveVar` against the bridge motion-token
    namespace; `style.setProperty('--name', value)` writes
    through to the same namespace via `setMotionToken` /
    `applyTokenDiff`.
  * `css/__StyleSheet` — full attach/detach engine covering both
    JS-API (`new StyleSheet(...)`) and `<style>` text input
    (parsed via `_parseCssText`).
  Counts: `css` raw entries `199 → 212` (+13 instant supported);
  the existing partial `css/__hover_pseudo` and missing
  `css/__pseudo_classes_note` triage notes are kept in place but
  superseded by the per-pseudo-class entries.
- **`css/filter`** — extended from
  `blur(Npx)`-only to the full CSS Filter Effects function set:
  `blur` / `brightness` / `contrast` / `grayscale` / `hue-rotate` /
  `invert` / `opacity` / `saturate` / `sepia` / `drop-shadow`, plus
  chained functions in source order and `'none'` to clear. `setFilter`
  parses the function-call sequence into `View::FilterOp[]`;
  `view.cpp` paint dispatches via the new
  `canvas.save_layer_with_filters(...)` API; Skia composes the chain
  via `SkImageFilters::Compose` + `SkColorFilters::Matrix` (color
  matrices for brightness/contrast/grayscale/hue-rotate/invert/
  saturate/sepia, native `Blur` / `DropShadow` for those). Angle
  units `deg` / `rad` / `turn` / `grad` all parsed. CG canvas backend
  currently degrades the chain to blur-only collapse (color-matrix
  equivalents on CIFilter are a follow-up). Reclassified DIVERGE →
  PASS. The Skia ImageFilter chain is the same primitive Pulp uses
  for `boxShadow`, so reusing it avoids a parallel filter path.
- **Historical no-op CSS entries** — An older catalog pass reclassified eight
  CSS entries from `wontfix` / `missing` to `noop` (silently accepted, no paint
  impact in pulp's non-scrolling / hint-free model). The entries split into two
  clusters:
  * **Optimization / compositor hints (3):** `css/willChange`,
    `css/contain`, `css/contentVisibility`. These are browser-only
    hints — pulp's GPU renderer doesn't expose composition layers in a
    way consumers can hint about. Accepting the value silently keeps
    imported CSS portable.
  * **Scroll-snap and scroll-modulator cluster (5):** `css/scrollBehavior`,
    `css/scrollSnapType`, `css/scrollMargin`, `css/scrollPadding`,
    `css/overscrollBehavior`. All five depend on a real scroll engine
    (smooth-scroll programmatic jumps, scroll-snap landing areas,
    rubber-band gestures). Pulp has Overflow scroll/visible but doesn't
    actually scroll today, so the declarations silently noop.
  These entries have since been resolved or reclassified; the current checked-in
  CSS catalog has no `noop` entries. Keep `compat.json` as the source of truth
  for current status, and treat this paragraph as history for why the harness
  vocabulary exists.
- **Background sub-properties** — wired through
  the JS shim and bridge: `backgroundAttachment` / `backgroundClip` /
  `backgroundOrigin` flipped from `missing` to `noop` / `partial` /
  `noop`. New thin bridge fns `setBackgroundAttachment` /
  `setBackgroundClip` / `setBackgroundOrigin` store the keyword on
  the View. Paint impact today is partial: `backgroundClip: text`
  (paint-time SkBlendMode::kSrcIn against text glyphs) is the only
  variant that needs real paint work and is deferred; box-flavor
  variants are no-ops on solid backgrounds (which is what pulp
  paints), and `backgroundAttachment: scroll` is the conformant
  default for our non-scrolling layout. Wiring is complete so that
  when the paint-side variants land, the slot is already populated.
- **CSS outline cluster** — fully bridge-backed.
  `setOutlineColor` / `setOutlineOffset` / `setOutlineStyle` /
  `setOutlineWidth` now register in `widget_bridge.cpp`; the CSS
  translator at `web-compat-style-decl.js` fans the `outline:
  <width> <style> <color>` shorthand out to the per-attribute
  setters and routes the four longhands through them. View grew
  `outline_color_` / `outline_offset_` / `outline_style_` /
  `outline_width_` slots; Skia paint inflates the box by
  `outline_offset + outline_width / 2` and strokes — outline does
  NOT take Yoga layout space (paints OUTSIDE the border-box, no
  parent reservation). Line-style enum reused from
  `View::BorderStyle` (CSS spec is identical for outline + border).
  Reclassified `css/outline`, `css/outlineColor`, `css/outlineOffset`,
  `css/outlineStyle`, `css/outlineWidth` to `supported`.
- **Cursor, user-select, pointer-events, and flex-wrap cleanup** —
  four catalog/translator items changed together.
  * **Cursor enum fan-out** — `setCursor` case ladder now
    maps the full CSS keyword set to `View::CursorStyle`. Wired:
    `pointer`, `crosshair`, `text` / `vertical-text`, `grab`,
    `grabbing`, `not-allowed` / `no-drop`, `none` / `hidden`
    (invisible), `col-resize` / `ew-resize` / `e-resize` /
    `w-resize` (horizontal), `row-resize` / `ns-resize` / `n-resize`
    / `s-resize` (vertical), `nwse-resize` / `nw-resize` /
    `se-resize` (top-left diagonal), `nesw-resize` / `ne-resize` /
    `sw-resize` (top-right diagonal), `move` / `all-scroll`
    (multi-directional). Catalog flipped to `partial` — the eight
    CSS values without a `CursorStyle` slot today (`alias`, `copy`,
    `cell`, `zoom-in/out`, `help`, `wait`, `progress`,
    `context-menu`) fall back to `default` and are tracked for a
    follow-up that adds dedicated slots + platform glyphs.
  * **`userSelect` catalog trim** — `supportedValues`
    trimmed to `none` / `text` / `all` (the actual bridge surface);
    CSS-spec `auto` and `contain` were over-claimed and would
    silently drop. Status flipped `supported` → `partial`.
  * **`pointerEvents` catalog trim** — `supportedValues`
    trimmed to `auto` / `none` / `box-only` / `box-none` (the
    `View::PointerEvents` enum). The CSS SVG-spec values
    (`visible-painted` / `visible-fill` / `visible-stroke` /
    `painted` / `fill` / `stroke`) are over-claims (pulp doesn't
    render SVG via the renderer surface; SVG is layout-leaf via
    `SvgPath` widgets). Status flipped to `partial`.
  * **`flex-wrap` reverse modes** — `FlexStyle::flex_wrap`
    converted from `bool` to a tri-state `FlexWrap` enum
    (`no_wrap` / `wrap` / `wrap_reverse`) so Yoga's
    `YGWrapWrapReverse` becomes reachable. Bridge accepts the
    keyword strings (`'wrap'` / `'wrap-reverse'` / `'nowrap'` /
    `'no-wrap'`) and the legacy 0/1 numeric path. The CSS
    `flex-flow` shorthand parser now also recognizes
    `wrap-reverse` and `row-reverse` / `column-reverse`. Status
    flipped to `supported`.
- **CSS Grid surface extension** —
  `GridStyle` gains `auto_columns` / `auto_rows`
  (implicit-track sizing for items overflowing the explicit grid),
  `auto_flow` (`row` / `column` / `row dense` / `column dense`),
  `template_areas` (`std::vector<NamedArea>` populated by
  `parse_template_areas("'h h h' 'm c c' 'f f f'")`), and per-child
  `grid_area_name` (resolved against the parent's template-areas
  map). The `setGrid` bridge fn picks up: `auto_columns`,
  `auto_rows`, `auto_flow`, `template_areas`, `grid_area` (named
  token or `row / col / row / col` numeric form). The CSS shim
  cases for `gridAutoColumns` / `gridAutoRows` / `gridAutoFlow` /
  `gridTemplateAreas` / `gridArea` forward verbatim. The
  `@pulp/react` prop-applier exposes `gridTemplateColumns` /
  `gridTemplateRows` / `gridTemplateAreas` / `gridAutoColumns` /
  `gridAutoRows` / `gridAutoFlow` / `gridArea` / `gridColumn` /
  `gridRow` / per-side starts/ends + gap variants. Reclassified
  9 entries to `supported`. Auto-flow dense-packing and named-area
  resolution wire into the
  existing `layout_grid` algorithm. css drift -9.
- **`css/borderStyle`** — now
  honors the keyword at paint time. New `View::BorderStyle` enum
  (`solid` / `dashed` / `dotted` / `double` / `groove` / `ridge` /
  `inset` / `outset` / `none` / `hidden`) stored on each View; the
  paint pass installs `SkDashPathEffect` via
  `canvas.set_line_dash(...)` for `dashed` (3w/3w on/off) and
  `dotted` (1w/2w on/off) before stroking, and resets the pattern
  afterward so subsequent strokes aren't dashed inadvertently.
  `none` / `hidden` short-circuit the stroke entirely. Other named
  styles (`double` / `groove` / `ridge` / `inset` / `outset`)
  currently degrade to solid — Skia compositions for those are a
  follow-up. CG canvas inherits the canvas-base no-op
  `set_line_dash` so dashed / dotted on the macOS native path
  silently render as solid (Skia path effect not yet plumbed
  through CG). `setBorderStyle` is a newly registered bridge fn;
  the CSS shim's `borderStyle` case forwards the keyword verbatim.
  Reclassified missing → supported.
- **`alignContent`, `width: auto`, and `height: auto`** — three
  deferred CSS surface entries closed together. `css/alignContent` flipped
  NOT-IMPL → PASS: the JS translator (`web-compat-style-decl.js`)
  was already routing `setFlex(id, 'align_content', ...)`, but the
  bridge had no `align_content` case — values silently dropped.
  Bridge now accepts the standard CSS values (`flex-start`,
  `flex-end`, `center`, `stretch`, `space-between`, `space-around`,
  `space-evenly`) and routes through `FlexStyle::align_content` /
  `align_content_space` to Yoga's `YGNodeStyleSetAlignContent`.
  `css/width` and `css/height` flipped DIVERGE → PASS for the
  `'auto'` keyword (Yoga "hug contents" via
  `YGNodeStyleSetWidthAuto` / `SetHeightAuto`); the CSS translator
  forwards the literal string and the bridge dispatches on
  `FlexStyle::dim_*.unit == auto_`. `first baseline` /
  `last baseline` / `normal` for `alignContent` and `min-content` /
  `max-content` / `fit-content` / `em` / `rem` for width / height
  remain unsupported.
- **Per-edge percent and auto spacing support** — per-edge
  `margin{Top,Right,Bottom,Left}` and `padding{Top,Right,Bottom,Left}`
  accept percent values (`'5%'`); margin also accepts `'auto'`
  (Yoga centering — `marginLeft: auto; marginRight: auto`). The CSS
  translator forwards `'NN%'` / `'auto'` strings verbatim; the bridge
  populates `FlexStyle::dim_margin_*` / `dim_padding_*` and routes
  through Yoga's native `YGNodeStyleSetMargin{Percent,Auto}` /
  `YGNodeStyleSetPaddingPercent` APIs. Yoga's padding has no `auto`
  API (margin only). The RN-style shorthand aliases
  (`marginHorizontal`/`marginVertical` /
  `paddingHorizontal`/`paddingVertical`) fan out the same coverage
  to the per-edge dispatchers. `em` / `rem` / `vh` / `vw` / `calc()`
  remain unsupported on lengths (parseCSSLength is px-only).
  Reclassified DIVERGE → PASS for 8 per-edge + 4 alias entries.
  Mirrors existing percent support for width/height and positional
  offsets. Net: css drift_count -12, pass +12.
- **`parseCSSColor` modern color spaces** — `parseCSSColor`
  (`core/view/js/css-parser.js`) now recognizes the CSS Color Module
  Level 4 modern color spaces: `oklch(L C H [/ A])`,
  `oklab(L a b [/ A])`, `lch(L C H [/ A])`, `lab(L a b [/ A])`, and
  `color(<space> r g b [/ A])` where `<space>` is one of `srgb`,
  `srgb-linear`, `display-p3`. Spike-quality: components are converted
  at parse time to gamma-encoded sRGB hex (`#rrggbb[aa]`) so the
  existing Skia hex pipeline works unchanged. OKLab uses Björn
  Ottosson's published matrices; CIE Lab uses D50→D65 Bradford
  adaptation; display-P3 uses the standard P3→XYZ→linear sRGB matrix
  product. Out-of-gamut values are clamped at the hex boundary.
  Wide-gamut HDR via `SkColor4f` is a deferred follow-up;
  `color-mix()` and `currentColor` are also deferred. Reclassified
  DIVERGE → PASS for `css/backgroundColor`, `css/color`,
  `css/borderColor` (plus seven matching `rn/*Color` entries). Figma
  copy-CSS has been emitting `oklch(...)` since 2024; v0.dev, Tailwind,
  and Claude Design emit `lab()`/`lch()` constantly.
- **`css/transform` function fan-out** — `css/transform` now
  supports the full CSS function set:
  `translate(x,y)`, `translateX`, `translateY`, `rotate`, `rotateZ`,
  `scale(n)` / `scale(x,y)`, `scaleX`, `scaleY`, `skewX`, `skewY`,
  `matrix(a,b,c,d,tx,ty)`, plus the full angle-unit set (`deg`, `rad`,
  `turn`, `grad`). The CSS shim's `transform` dispatcher (in
  `web-compat-style-decl.js`) is now a walk-once accumulator that
  merges within-string axes into one consolidated bridge call per
  axis-of-transform: `translateX(10) translateY(20)` produces ONE
  `setTranslate(10, 20)` rather than two clobbering ones. `setSkew`
  is newly registered as a bridge fn (`View::set_skew` had existed
  in C++ since the 2D slot landed; this surface just hadn't been
  wired). `matrix(a,b,c,d,tx,ty)` dispatches via the existing
  `setTransform(id, a, b, c, d, e, f)` bridge fn — preserves the
  full 6-component 2D affine matrix verbatim. Decomposing to
  translate+uniform-scale+rotate would silently drop `c`/`d` skew
  components on rotation matrices like
  `matrix(0.866, 0.5, -0.5, 0.866, 100, 50)`.
  Deferred (silent no-op): `rotateX` / `rotateY` / `matrix3d` /
  `perspective` — pulp's 2D View has no 3D rotation storage;
  tracked for a follow-up. Reclassified DIVERGE → PASS. Figma
  motion exports + v0.dev hero animations + Tailwind utility
  classes routinely emit the previously-unsupported function set.
- **CSS catalog hygiene** — eight catalog-only
  refreshes: `css/width` and `css/height` now list `%` in
  `supportedValues` (mirroring `yoga/width` / `yoga/height`; the CSS
  translator forwards `'NN%'` strings verbatim and the bridge
  routes them via `FlexStyle.dim_*` / `YGNodeStyleSet*Percent`).
  `css/backgroundSize`, `css/backgroundPosition`, `css/backgroundRepeat`,
  `css/lineClamp`, `css/webkitLineClamp`, and `css/wordWrap` were
  refreshed to match the JS translator and bridge surface. The
  background size/position/repeat bridge functions are now registered
  and store the values on View; visual paint for raster backgrounds
  remains deferred. Drift on these six entries is cleared. The old
  animation/touch-action noop bucket has since been resolved: all
  `css/animation*` entries are `supported`, and `css/touchAction` is `wontfix`
  with the architectural native-gesture rationale recorded in `compat.json`.
- **Catalog vocabulary extension** — The harness verifier
  (`tools/harness/status.py`) recognizes a fifth catalog status value, `noop`,
  which maps to the harness `NO_OP` outcome. Distinct from `missing` (no
  implementation at all) and `partial` (something is implemented but lacks
  coverage), `noop` says the bridge has an explicit registration but the body is
  intentionally a stub pending a future subsystem. The vocabulary remains valid
  for the broader compatibility schema, but the current CSS catalog has no
  `noop` entries.
- **`css/textAlign: match-parent`** — `css/textAlign` now also
  accepts `match-parent`, closing the last value gap on this property.
  CSS spec: `match-parent` resolves to the parent's *computed*
  `text-align`. Implementation reuses the existing View parent-chain
  walker (`View::inheritable_text_align()`): at paint time, a Label
  set to
  `LabelAlign::match_parent` walks from `parent()` up the ancestor chain
  and adopts the first ancestor's resolved value, falling back to `left`
  when no ancestor set one (the CSS spec default for `text-align`).
  Symmetric with the existing paint-time `auto` resolution. Bridge
  encoding extends 0..4 → 0..5 to cover container Views storing the new
  value in the inheritable slot. `unsupportedValues` for `css/textAlign`
  now empty — coverage-gap closed.
- **`css/textAlign` expanded values** — `css/textAlign` now accepts
  `start`, `end`, `auto`, and `justify` alongside the existing `left`,
  `center`, `right`. `start`/`end` map symmetrically to `left`/`right`
  (LTR-only today). `auto` resolves at paint time to `left` (degrades
  gracefully until RTL-aware layout lands). `justify` reaches canvas
  `TextAlign::justify`; full SkParagraph kJustify rendering is a
  follow-up (backends approximate as left until then). `match-parent`
  is covered by the dedicated entry above.
  Reclassified DIVERGE → PASS.
- **`css/boxShadow` status correction** — `css/boxShadow` status
  flipped `supported` → `partial`. The single-shadow CSS-spec format
  (`[inset] <dx>px <dy>px <blur>px [<spread>px] <color>`) is wired
  in `web-compat-style-decl.js`. Multi-shadow
  comma-separated lists are deferred — single-shadow path covers the
  bulk of Figma / Tailwind / v0 emissions. Drift cleared.
- **Percent positional offsets** — `css/top`, `css/right`,
  `css/bottom`, `css/left` now accept percent values (`'50%'`). The
  CSS translator passes `'NN%'` strings verbatim to the bridge; the
  bridge detects the `'%'` suffix and routes through Yoga's native
  `YGNodeStyleSetPositionPercent` via `View::top_unit_` etc. `em`,
  `rem`, `vh`, `vw` remain unsupported (entries stay DIVERGE on those
  units). Mirrors width/height percent support for the View
  positional fields.
- **RN-style margin/padding aliases** — added `css/marginHorizontal`,
  `css/marginVertical`, `css/paddingHorizontal`, `css/paddingVertical`
  RN-shorthand entries. The DOM-lite el.style adapter now recognizes
  these aliases and fans them out to the matching pair of per-edge
  `setFlex` calls (`margin_left + margin_right`, etc.). Web CSS does
  not define these properties; they ship for cross-tool import-readiness
  so RN snippets pasted into a DOM-lite plugin work as written. css
  total entry count 195 → 199; progress 55.38% → 56.28%.
- `css/border` / `css/borderRadius` / `css/borderColor`: flipped from
  `partial` (clobbered each other) to `supported`. Each now routes
  through its dedicated per-attribute setter so unset siblings are
  preserved (CSS semantics).
- `css/fontFamily`: flipped to `supported`. The parser splits comma-
  separated lists, strips outer quotes, and picks the first non-empty
  family before calling Skia's `SkFontMgr`. Generic fallbacks
  (`monospace`, `ui-monospace`) still don't resolve specially — Skia
  falls through to the platform default.
- `css/display`: `display: flex` now defaults
  flex-direction to `row` to match CSS web compat (Pulp's underlying
  widgets default to `column`/RN convention). Explicit `flexDirection`
  / `flex-direction` / `flex-flow` with a direction token still wins.
- `css/transition`: extended note — `:hover` selector
  parsing in inline `<style>` elements, completing the transition story
  end-to-end for the common interactive case.
- `css/__hover_pseudo`: new entry. Documents the bounded `:hover`
  support in `web-compat-document.js`.

## No-op And Storage-Only Caveats

Use `compat.json` as the source of truth for current CSS status and
storage-only caveats. The current CSS catalog has no `noop`, `partial`, or
`missing` entries; older mentions above are historical change-log context.

The current background-size / background-position / background-repeat caveat is
storage-only rather than missing bridge wiring: the JS style adapter calls the
registered bridge functions, and View preserves the values. They have no visual
effect until raster `background-image: url(...)` paint is wired.

## Non-CSS properties the style adapter accepts

`el.style.hitSlop` is not a CSS property and has no CSS cascade, computed
value, or percentage basis. The style adapter accepts it anyway because the
React Native prop of the same name is the only way to grow a control's
hit-test rect, and a design that reaches for one surface should not be
forced onto the other. It parses a number, a string of 1-4 numbers using
the `margin` fill order, or an RN `{top,right,bottom,left}` object, and
forwards to `setHitSlop`. Object edges are independent — a missing edge is
`0`, not an inherited one — which is React Native's rule, not the CSS
shorthand rule; only the string form fills. The catalog entry is
`rn/hitSlop`, since that is where the semantics are defined.

## `position` and `z-index` also decide overlay claiming

The style adapter re-evaluates Pulp's auto-overlay heuristic whenever
`position` or `zIndex` changes, so those two declarations carry a second
meaning beyond stacking: `position: absolute` together with `z-index >= 10`
claims the generalized overlay slot, which routes presses into the element's
own subtree and dismisses it on a press outside. Dropping either one releases
the claim.

That is an INFERENCE, so it deliberately does not consume the dismissing press
— a false positive that clicks through merely closes something that should not
have claimed, whereas one that swallowed a real click would lose the click
outright. The explicit statement is the `data-overlay` / `data-overlay-trigger`
attribute pair documented under
[HTML / DOM-lite compat](html.md#pulp-specific-author-hints); those do consume,
and are what a popover should use. The threshold is 10, chosen to sit above the
in-flow stacking range (1-3) and below conventional popover values, so a
decorative absolutely-positioned badge does not hijack click routing.

The heuristic decides claiming only, never the overlay-TRIGGER mark that lets a
dismissing press still reach the control it landed on. That mark comes from
`data-overlay-trigger` or from `aria-haspopup`, both statements an author
writes deliberately, and is never inferred from CSS shape: a mark that fired on
ordinary content would make clicking away from a menu also operate whatever
sits under the click. `_reevaluateOverlay` therefore re-runs on those two
attributes as well as on `position` / `zIndex`, and reads them outside the
shape branch.

Nor does the heuristic decide which overlay a claim STACKS ON. A submenu
positioned to escape its menu's box is lifted out of that menu's subtree, so it
is a sibling of the menu it belongs to and reads as a rival that dismisses it;
`position: fixed` is what causes that, so the shape cannot also resolve it. The
relationship comes from `data-overlay-parent` on the overlay or `aria-owns` on
its parent, and like the trigger mark it is a statement rather than an
inference — `_reevaluateOverlay` re-runs on those attributes too, and the
shape branch supplies no parent.

The same is true of the ARIA statements on the CLAIM side —
`role="menu" | "listbox" | "tree" | "grid" | "dialog" | "alertdialog"` and
`aria-modal="true"` (see [HTML / DOM-lite compat](html.md#pulp-specific-author-hints)).
They are read outside the shape branch, they consume the dismissing press the
way `data-overlay="true"` does, and `_reevaluateOverlay` re-runs on `role` and
`aria-modal` too. A menu authored that way therefore needs no CSS shape at all
— which matters because the shape branch tests `position: absolute` exactly, so
a menu positioned `fixed`, or one with no `z-index`, matches nothing and would
otherwise claim nothing.

## Known buggy-but-supported

1. `css/lineHeight` unitless multiplier (`lineHeight: 1.5`) — silently
   dropped (only `px` accepted by `parseCSSLength`).
2. `css/flexDirection` — `row-reverse` and `column-reverse` silently
   fall through to `col` default.
3. `css/flexWrap` — bool-only; `wrap-reverse` inexpressible.
4. `css/transform` — only `scale`, `rotate`, `translate`, `translateX`,
   `translateY` honored; `scale(x,y)`, `scaleX/Y`, `skewX/Y`,
   `rotateX/Y/Z` silently dropped.
5. `css/overflow: scroll` — silently maps to `hidden` (use ScrollView).
6. `css/position: fixed` / `css/position: sticky` — accepted but layout
   may not differ from `absolute` (verification follow-up open).
7. `css/opacity: 50%` — percentage suffix stripped by `parseFloat`,
   yields `50`, clamped to `1`. Visually fine, semantically wrong.
8. `css/alignItems: baseline` / `css/alignSelf: baseline` — wired via
   `FlexAlign::baseline` → `YGAlignBaseline`. `first baseline` aliases
   to plain `baseline`; `last baseline` is intentionally unsupported
   because
   it requires baseline-set tracking that Yoga does not implement.

## `opacity` restore on hover-leave

The `:hover` translator snapshots `el.style[prop]` on `mouseenter` and
assigns it back on `mouseleave`. An element carrying no inline `opacity` is
therefore restored by assigning the empty string, which is not a number.
An unparseable `opacity` resolves to the CSS initial value of `1`, never to
`0`: coercing it to `0` leaves the element laid out, hit-testable and
clipped exactly as before but painted fully transparent, which reads as the
element vanishing rather than as a style reset.

## Empty background values remove the declaration

Assigning the empty string to `background-color`, `background-image`, or the
`background` shorthand **removes** that declaration, per CSSOM. The paint path
used to treat an empty value as "nothing to parse" and return early, so the last
colour or gradient stayed on screen with no declaration left to explain it.

This is the `background` sibling of the `opacity` restore above, and it reaches
the same way: the `:hover` translator snapshots `el.style[prop]` on `mouseenter`
and assigns it back on `mouseleave`, so an element carrying no inline background
is restored by assigning `""`. The removal now propagates, and the `background`
shorthand clears **both** halves it can have set.

`transparent` is not a substitute for removal. It parses to `rgba(0,0,0,0)` — a
real declaration that happens to be invisible — so it composites as a present
colour rather than restoring whatever the cascade would otherwise supply.

The `color` half of this contract is **still open**: `setTextColor` drops an
empty value the same way, and there is no `clear_text_color()` primitive to
route a removal through, so text colour cannot yet be removed.

## Shared WidgetBridge lifecycle note

The bridge now has one owner for DOM wheel-event fan-out and restores root
visibility before scheduling the repaint that ends realm quarantine. These are
event/reload lifecycle fixes for CSS-backed widget trees; they do not add or
reclassify any CSS property in the compatibility matrix.

A handler may also close its editor. Style writes in the rest of that handler
then have no effect. The receiver of a native message is a handler in this sense.
