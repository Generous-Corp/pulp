# Canvas2D Compat

Status of the Canvas2D rendering surface exposed by the web-compat
shim files under `core/view/js/web-compat-canvas*.js` and the native
`canvas*` bridge functions registered through
`core/view/src/widget_bridge_api_manifest.tsv` and
`core/view/src/widget_bridge/canvas2d_api.cpp`.

The authoritative inventory is `compat.json` and the split
`compat/canvas2d.json` catalog (`canvas2d/*` entries). The harness
adapter cross-checks that catalog against the Canvas2D oracle, the
bridge manifest/source, and the JS shim surface.

## Current Counts

Catalog status counts:

| Status | Count |
| --- | ---: |
| supported | 66 |
| partial | 0 |
| missing | 0 |
| noop | 0 |
| wontfix | 0 |

Harness verdict counts after evidence validation:

| Verdict | Count |
| --- | ---: |
| PASS | 18 |
| SUPPORTED-NO-EVIDENCE | 48 |
| DIVERGE | 0 |
| NO-OP | 0 |
| NOT-IMPL | 0 |
| OOS | 0 |

`SUPPORTED-NO-EVIDENCE` means the static implementation checks pass,
but the catalog's `evidence.tests` references are missing, stale, or
point at tags that no longer exist. It is an evidence-refresh problem,
not a Canvas2D bridge/shim support gap.

## Harness Sources

The Canvas2D adapter now scans the monolithic/split C++ source for both
legacy `register_function("canvas...")` calls and split
`register_bridge_function(api, "canvas...")` calls. It uses
`core/view/src/widget_bridge_api_manifest.tsv` only as a last-resort
fallback when source registrations cannot be scanned. This matters
because Canvas2D registrations moved out of the old monolithic
`core/view/src/widget_bridge.cpp` path into the split
`core/view/src/widget_bridge/canvas2d_api.cpp` implementation.

## Evidence Work Remaining

The implementation catalog currently reports every Canvas2D entry as
`supported`, but most rows still need valid `evidence.tests` anchors.
The first cleanup pass should refresh or remove dangling references for
the rows that currently demote to `SUPPORTED-NO-EVIDENCE`:

| Entry group | Current stale reference shape |
| --- | --- |
| Broad bridge backfill rows such as `_native_canvasFillCircle`, `fillRect`, `beginPath`, `getLineDash` | `test/test_widget_bridge.cpp [issue-1711][evidence-backfill]` |
| Shim expansion rows such as `arc`, `bezierCurveTo`, `lineCap`, `lineJoin`, `transform` | `test/test_canvas2d_shim.cpp [issue-1526]` or adjacent stale issue tags |
| Former gotcha rows such as `arcTo`, `filter`, `direction` | catalog entries are supported, but evidence anchors need a current test tag or explicit removal |

Do not reintroduce `partial` or `DIVERGE` just because evidence tags are
stale. Use `SUPPORTED-NO-EVIDENCE` until the evidence references are
reconciled with live tests.

## Backend Notes

Canvas2D is backed by Skia on Linux/Windows and Core Graphics on macOS.
The catalog notes still preserve backend-specific history where it is
useful for future audits, but the current machine-readable status is the
catalog plus harness output above.

## Text Baseline Default

`textBaseline` initializes to `alphabetic`, which is the Canvas2D initial
value: the `y` passed to `fillText` / `strokeText` is the baseline itself,
not the top of the em box. Browser-authored canvas code that never assigns
`ctx.textBaseline` depends on that, so a `top` default silently displaces
every such caption down by one ascent.

All six spec values are honored end to end — `top`, `hanging`, `middle`,
`alphabetic`, `ideographic`, `bottom`. `hanging` and `ideographic` carry no
dedicated font metric in the shaper and are approximated from ascent and
descent, which is how engines behave when the face has no `BASE` table. The
bridge keeps `top`, `middle` and `bottom` on their original wire codes, so a
canvas recorded before the newer values existed replays unchanged.

## Shared WidgetBridge event dispatch

Canvas elements use the same single DOM fan-out as other native widgets. Wheel
input is normalized in `__dispatch__` (including the legacy positional
`deltaX`, `deltaY` form) and dispatched exactly once; the registration callback
only keeps the native channel alive. This changes event delivery, not the
Canvas2D drawing inventory or backend status above.

A handler may close the editor that its canvas belongs to. The rest of the
handler still runs, but the drawing calls it makes after that record nothing.
The same holds for a function that the plug-in calls with a native message.

## Batched path emission

`moveTo` and `lineTo` do not cross the bridge one point at a time. The shim
buffers a contiguous run of path points and ships it as a single
`canvasPathPolyline(canvasId, coords, starts?)` call, where `coords` is a flat
`[x0, y0, x1, y1, …]` array and the optional `starts` lists, in increasing
order, the point indices at which a later `moveTo` opened a new subpath. A
`moveTo` therefore does not end the batch: a path of many disjoint segments —
tick marks, grid lines — still crosses once. The native side expands the call
back into the same `move_to` + `line_to` command sequence the per-point calls
produced. `rect` composes through that same buffer. A run is flushed before it
would exceed the 65536-coordinate cap. A malformed run — odd length, a
non-finite coordinate, more than 65536 values, or a `starts` entry that is not
an increasing in-range point index — is rejected whole, so a bad batch never
records a partial path.

This changes the wire, not the Canvas2D drawing inventory or the recorded
command stream: `moveTo`, `lineTo` and `rect` keep their catalog status and
their observable output. The per-point `canvasMoveTo` / `canvasLineTo`
bridge functions remain registered and are still used when
`canvasPathPolyline` is absent, so a host on an older bridge surface renders
identically.

The invariant that makes it safe is a flush: every other shim method that
emits a `canvas*` bridge call must call `this._fp()` first, or its command
would land ahead of the buffered points and silently reorder the path.
`tools/scripts/check_canvas_path_flush.py` (ctest `canvas-path-flush-lint`)
enforces that for every bridge-emitting method in the shim.

## Cached groups (Pulp extension)

`ctx.pulpCachedGroup(key, drawFn)` is not part of Canvas2D; the `pulp` prefix
marks it as an extension. It draws static content once and replays it by
reference: while `key` stays valid the call is a single
`canvasReplayGroup(canvasId, key)` bridge call and `drawFn` does not run.
`ctx.pulpInvalidateGroup(key)` drops one group, and `ctx.pulpInvalidateGroup()`
drops every group on the canvas; resizing the canvas and creating its context
drop them too.

The native side stores the group's commands, not its pixels, and replays them
in place, inside an implicit `save()`/`restore()` and under the transform in
effect at the replay. Output is therefore identical to calling `drawFn`
directly, including composite operations inside the group and after it, on
the Skia and CoreGraphics backends. Nothing the group sets leaks out: a
`restore()` inside the group cannot pop state saved outside it, and saves it
leaves open close with it. The cached content is a function of the key, so a
group must set every style it depends on inside `drawFn` or be invalidated
when its inputs change. A group inside a group that is being recorded is drawn
directly into the outer one.

## Drawing state across save() and restore()

`restore()` reverts the whole Canvas2D drawing state — fill and stroke style,
line settings and dash, font and text alignment, global alpha, composite
operation, shadows, filter, direction and image smoothing — both in the JS
getters and on the native canvas, identically on the Skia and CoreGraphics
backends. The native replay tracks the state it applies and re-applies what
differs after each `restore()`, because neither backend's own restore reverts
all of it.

Because of that, the shim keeps its record of which state values the native
canvas already holds across `save()`/`restore()`, and only sends a setter when
the value a draw needs differs from that record. `save()` first sends any state
assigned since the last draw, so a value set ahead of a
`save`/draw/`restore` loop crosses the bridge once rather than once per
iteration.

## Native SDF shading commands are outside the Canvas2D inventory

`canvasDrawSdf` is registered alongside the `canvas*` bridge functions in
`core/view/src/widget_bridge_api_manifest.tsv` and
`core/view/src/widget_bridge/canvas2d_api.cpp`, but it is a Pulp-native
command, not a Canvas2D API. It takes a signed-distance-field geometry tree
(bounded to depth 8 and 16 leaves) plus author SkSL, and it is replayed from
retained storage rather than from the recorded Canvas2D command stream.

The same applies to the shader-uniform surface —
`setWidgetShaderUniforms`, `getWidgetShaderUniforms` and
`setWidgetShaderReach`. These reach a widget's installed SkSL shader; the
web Canvas2D specification has no counterpart, so none of them appear in the
`canvas2d/*` catalog and none of them move the counts above.

Nothing here changes the Canvas2D drawing inventory, the recorded command
stream, or any existing backend status: a host that never calls these
commands renders identically.
