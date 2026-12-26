# React compat

Reserved for React-specific features that aren't single-prop entries:
Suspense, ConcurrentMode, Profiler, error boundaries, refs, portals,
hooks edge cases (`useTransition`, `useDeferredValue`, `useId`,
`useSyncExternalStore`).

The single-prop surface (`fontSize`, `border`, `data`, etc.) is
captured under [`rn`](rn.md), which mirrors what
`packages/pulp-react/src/prop-applier.ts` actually dispatches.

## Generation

Last refresh: **2026-05-04** against `origin/main` at SHA `a5f4f5ac`.

## Status

The renderer is built on `react-reconciler@0.29` (React 18, a `LegacyRoot`
container) and supports the basic function-component + `useState` + `useEffect` +
`useRef` + `useMemo` / `useCallback` set; concurrent features are not
exercised. The matrix entries here are currently empty pending a
dedicated end-to-end React-feature audit.

Platform hosts deliver global key events through the core view
script-events hook when `pulp::view-script` is linked. `WidgetBridge`
registers the React/runtime fan-out from the keyboard-input translation
unit, so `window.addEventListener('keydown', ...)` and
`registerShortcut(...)` continue to work for React apps without forcing
core-only `pulp::view-core` consumers to link the JS runtime.

The global-key translation also preserves the W3C punctuation value for the
standard settings chord: Command+Comma on macOS and Control+Comma elsewhere
arrive with `key === ","` (or `"<"` when Shift is held). Applications may
therefore use the same global listener or shortcut registration in native and
browser-backed React surfaces.

A handler may close its editor. It runs to its end, but React updates that it
commits after the close do not reach the native tree. With several editors
open, a global key goes only to those that are still open when their turn comes.
A receiver of native messages that sets state may close the editor in the same way.

The renderer exposes a typed `<VirtualList>` intrinsic for large rich-row
lists. It lowers to the native `VirtualList` widget, keeps a bounded recycled
row pool, and routes `rowCount`, fixed `rowHeight`, `overscan`,
`selectionMode`, `selected`, `scrollToRow`, and `renderRow` through the
bridge. Lowercase `virtual-list` / `virtuallist` DOM tags reach the same native
widget for web-compat consumers.

Follow-up: enumerate observed React features (concurrent rendering,
suspense boundaries, transition state, error boundaries, portal
targets) and populate per-feature entries.

## Suspense

A `<Suspense>` boundary whose children throw a pending promise (`React.lazy`,
a data hook that suspends) mounts its fallback and keeps the primary children
mounted but hidden. Under the `LegacyRoot` container this happens on the first
suspension too: React commits the partial primary tree hidden beside the
fallback, so the host config must implement `hideInstance`,
`unhideInstance`, `hideTextInstance` and `unhideTextInstance`, or the commit
throws and nothing mounts. The renderer hides the top-most widgets under the
boundary with `setVisible(id, false)`; loose text is hidden on its synthetic
Label.

Hiding belongs to the boundary, not to the author's props. Every authored
visibility write — `visible`, `style.display`, the reset when either key is
removed, and `e.currentTarget.style.visibility` in a handler — is remembered
and reaches the widget only while no boundary holds it hidden. On resolve the
widget gets the author's latest value back, so `visible={false}` or
`display: 'none'` survives a suspend and resume, and a parent that flips
`visible` to true while the boundary is suspended does not reveal the widget
early. Bridge calls made outside `@pulp/react` (a web-compat `el.style`
write, or captured import metadata) are not routed through that rule.

## Controlled value controls

A `Knob`, `Fader`, slider, `Stepper`, `Toggle` or `Checkbox` with a `value`
(or, for the two switches, `checked`) prop is controlled, as a React DOM input
is: after an edit it shows the committed prop, not the value the user moved it
to. The native widget moves itself before it reports the edit, so the renderer
records the payload of every `change`, `toggle` or `input` event on a
controlled widget, and when the outermost native dispatch's batch has
committed it compares the committed prop with that payload. A handler that
accepts or clamps the edit commits a new prop, which reaches the widget through
`setValue` as usual, and nothing more is written. A handler that rejects it
(no `setState`, or a `setState` to the value already held) commits nothing, and
the renderer writes the committed prop back with `setValue`, once. That write
dispatches no change event, so a handler is never re-entered.

`defaultValue`, and a control with no `value` or `checked` at all, stay
uncontrolled and keep the user's edit. A widget bound to a parameter with
`bindWidgetToParam` is never restored: the binding re-asserts the store value
on the next frame. Text editors are not covered; their `value` does not reach
the widget through `setValue`.

The hook is `__pulpAfterDiscreteDispatch__`, which `__dispatch__` calls after
the outermost dispatch returns. A vendored runtime older than revision 6 of
`runtime-fingerprint.json` does not install it.

## Hit-test-only props

`hitSlop` is applied by `prop-applier-paint.ts` and reaches
`View::set_hit_slop` without entering layout or paint. The applier accepts
every form the style adapter does — number, 1-4-number shorthand string, and
RN object — so the two authoring surfaces resolve identical input to
identical edges. Emitting only the number form is a silent half-fix: a
string falls through to a slop of zero with no error anywhere, which reads
as "the fix did not work" rather than "the value was not understood". See
`rn/hitSlop` for the grammar.

## Arming: a handler prop is not a subscription

`prop-applier` turns every `on*` prop into `on(id, <lowercased name>, cb)`, but
`on()` is what decides whether native dispatch is ARMED for that name. A name it
does not route reaches `__callbacks__` and nothing else: the handler is
installed, looks correct in the tree, and is never called. `onContextMenu` sat in
that state — the whole `contextmenu` group was missing from `on()` and from
`__ensureNativeRegistered__`, so `registerContextMenu` was never issued and
`View::on_context_menu` stayed null. The routed groups are `click`, `hover`,
`pointer`, `gesture`, `wheel` and `contextmenu`; a prop outside them is inert.

`onDoubleClick` is still in that state, and is the reason to check rather than
assume: `eventNameFor` produces `doubleclick`, which is neither the DOM's
`dblclick` nor the gesture registrar's `doubletap`, so nothing produces it. The
test for "is this prop live" is whether `on()` routes its name to a registrar —
not whether the prop applies without error.

`onContextMenu` receives a DOM-shaped payload: `clientX`/`clientY` in the space
`getBoundingClientRect()` reports (so `e.clientX - rect.left` cancels exactly),
widget-local `offsetX`/`offsetY`, and `button`/`buttons` of 2. `contextmenu`
bubbles, so a listener on a wrapper still fires when the press lands on a child
that has no listener of its own — the common case of a canvas drawn over its
container.

## Delegated event delivery

React's delegated root listener now receives each native wheel tick once.
`__dispatch__` owns the element fan-out and normalizes legacy positional wheel
deltas there; the per-event registration callback does not dispatch again.
Handler exceptions stay inside the bridge dispatch boundary so one component
error cannot terminate requestAnimationFrame rescheduling.
