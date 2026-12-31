# View lifecycle and ownership contract

A `View` calls code it does not control — `on_attached()`, `on_detached()`,
`on_frame_clock_changed()`, focus and overlay hooks, and every `std::function`
slot a widget exposes — and then keeps executing on `this`. In an imported UI
that code is a JavaScript handler, so "user code" means "anything the design
author wrote". This page states the rules that make that safe.

The header is
[`core/view/include/pulp/view/view_lifecycle.hpp`](../../core/view/include/pulp/view/view_lifecycle.hpp);
the tests are `test/test_view_lifecycle_contract.cpp`.

## The three rules

**1. Mutation from a callback is allowed and commits immediately.**
A hook may add, remove, move, or replace views. Nothing is queued and nothing is
rejected. Observe the result through the mutating call's return value or a
`ViewCapture`; never through a pointer you captured before the callback.

**2. Destruction from a callback is deferred.**
Destroying a view while one of its own callbacks is running frees a frame that
is still executing. So a caller that wants a removed view destroyed from inside
a callback hands it to `View::retire()`:

```cpp
void MyWidget::on_frame_clock_changed() {
    if (should_disappear()) {
        View* parent = this->parent();
        root().retire(parent->remove_child(this));   // safe; `this` stays alive
        // execution continues here legally
    }
}
```

Outside a callback `retire()` destroys immediately, so it is always safe to
call. Retiring allocates nothing, which is why a `noexcept` path can use it.

**3. Destroying a view its parent still owns, or one that is actively
dispatching, is a contract violation.** Call `remove_child()` first, or
`retire()`. Debug builds assert; release builds are unchanged.

The ownership test is deliberately "is this view still in its parent's
`children_`", not "is `parent_` set". Two legitimate paths leave `parent_`
intact after transferring ownership: a child destroyed as part of its parent's
own teardown, and realm retirement, which keeps parent links so a draining
native accessibility provider can still navigate the retired graph. Both are
safe — the parent no longer lists the view, so nothing can route to it.

## Identity is address **and** instance id

A raw `View*` is not an identity. A callback can destroy a view and the
allocator can place a new one at the same address, so an address-only re-find
can operate on the wrong view (an ABA). Every re-find after a callback compares
the address **and** `import_binding_instance_id()`:

```cpp
const auto child_id = child->import_binding_instance_id();
const auto is_child = [child, child_id](const auto& candidate) {
    return candidate.get() == child &&
           candidate->import_binding_instance_id() == child_id;
};
```

`ViewCapture` already encapsulates this for cross-callback references and is the
preferred tool; prefer it to a raw pointer whenever a hook runs in between.

`remove_child()` returns ownership when the argument is still this parent's
child under the same instance id, and `nullptr` otherwise. **A null result means
"not ours anymore" — never "moved for you".**

## Attach and detach are transactions

`add_child_transactional()`:

1. clears `detaching_` across the incoming subtree and links `parent_`;
2. inserts into `children_` — the child is fully linked before any hook runs;
3. propagates the host surfaces (virtual, therefore user code);
4. invokes `on_attached()` **on the moved root only**, under a lease;
5. notifies the frame clock across the subtree.

A throw anywhere from step 3 onward unwinds to: not inserted, `parent_` null,
`detaching_` true, `on_detached()` delivered once, and the caller's
`unique_ptr` restored. Host propagation is inside the transaction precisely
because it is virtual: outside it, a throwing override left a child whose
`parent_` already pointed at the new parent with no unwind path.

`remove_child()` retires gesture, drag, popup, and focus state while the subtree
is still attached, sets `detaching_` across the subtree, invokes `on_detached()`
on the moved root under a lease, then severs hosts, extracts ownership,
publishes the structure generation, and notifies the detached subtree's clock.

**`on_attached()` / `on_detached()` fire on the moved root only, not on
descendants.** This is the long-standing public contract and does not change.
The descendant-facing lifecycle funnel is `on_frame_clock_changed()`. A future
requirement for subtree structural hooks should add an opt-in
`on_subtree_attached` / `on_subtree_detached` pair rather than redefining these.

## Frame-clock propagation is exactly-once

`notify_frame_clock_changed()` must notify every node attached under it when the
call began exactly once, survive arbitrary mutation from the hooks it invokes,
and allocate nothing (it is `noexcept`). It uses two stamps rather than scratch
storage:

- a **traversal epoch**, bumped per pass, so one pass visits each node at most
  once even as `children_` is mutated underneath it;
- a **delivery sequence**, bumped once per call, so the call as a whole notifies
  each node at most once — a later pass may walk *through* an already-notified
  node to reach a descendant attached mid-pass.

**Both stamps hold process-global monotonic tokens, never per-root counters.**
This is the invariant to protect. A view does not stay under one root:
`remove_child` hands a detached subtree its own root and refreshes its clock
immediately, so self-subscribing descendants drop a clock they can no longer
reach. With per-root counters those number lines alias — a fresh root's first
walk draws token 1, and every descendant stamped by its previous root's first
walk already reads 1, so the whole subtree is skipped as "already visited" and
never told. A `Meter`, a `LottieView`, or `TextEditor`'s caret blink then keeps a
subscription to a clock it cannot see. Anyone tempted to make these counters
per-root again is reintroducing that silent regression.

Children are found by scanning `children_` for the next unstamped node, resuming
where the last scan stopped and restarting from index 0 whenever the structure
generation moved across a callback. An index cannot simply be incremented across
a hook — an earlier sibling may have been removed, so the same index now names a
different node, which is exactly how the previous bounded-index walker skipped
nodes (remove yourself and an earlier sibling from a hook and the next sibling
was never notified). But re-deriving the cursor from zero after *every* child is
quadratic in the sibling count, and the no-mutation case is the quadratic one.
Correctness comes from the stamp, which makes revisiting impossible; the cursor
is only an optimisation, and a final sweep from zero catches anything a mutation
shifted behind it.

Exactly-once is a property of a single **walk**, and is a floor rather than a
ceiling for an *operation*. A node whose clock genuinely changes more than once
is told each time: a view removed mid-walk is notified by that walk and again by
the separate `notify_frame_clock_changed()` that `remove_child` makes on the
detached subtree, because its clock really did become null in between. Two
walks, one notification each — not one walk delivering twice. Handlers are
expected to be drop-then-resubscribe idempotent, and every in-tree one is.

A node attached *during* a pass is stamped with that pass's traversal epoch, so
the running pass skips it and a hook that attaches on every notification cannot
extend the walk without end. Its delivery stamp is left alone, so a follow-up
pass notifies it exactly once. Follow-up passes are bounded: a hook that
generates work indefinitely loses the remaining notifications rather than
hanging the UI thread.

A root can also have no clock at all: a plug-in host may never set one, and
then `frame_clock()` stays null. A view that animates must not depend on the
clock existing; the fallback pattern is in
[Keeping a Vellum editor fast](../guides/vellum-editor-performance.md).

## Exceptions: first error wins

Cleanup and rollback run under `catch (...)` and complete even if they
themselves fail. **A failing rollback must never replace the original
exception**, and must never let a view die on unwind while a non-owning registry
still names it. When neither parent will accept a view back, drop the registry
records first, then `retire()` it, then rethrow the original error.

## Bridge integration

The retirement queue belongs to the tree root, not to `WidgetBridge`, so a view
removed by a JS handler and one removed by a native hook obey one contract with
one owner. `BridgeCallbackScope` raises the root's gate for the duration of a
native callback. That lease is **deferred-drain**: the scope is constructed as
the first statement of the callback's own `std::function` body, so its
destructor still runs inside `std::function::operator()` — draining there could
destroy the closure that is executing. Retired views are instead freed when the
next outermost lease opens.

Bridge registries (`widgets_`, `owned_widgets_`, `scroll_wrappers_`) are
non-owning caches. **Publish an identity only after the native transaction
commits**, so a rejected attach cannot leave a registry naming a view that is
about to be destroyed.

## Closing an editor from inside one of its own calls

A host may close an editor while the editor is still running: in the callback
of a parameter that the editor's script just set, in a resize, in a frame. The
script engine, the views and the native host are then all on the stack.

`EditorCallScope` (`<pulp/view/view_lifecycle.hpp>`) covers this. A native host
opens one for every call it makes into the editor: an input event, a key, a
frame, an idle tick, a resize, a load. A close takes effect at once: the script's
native calls do nothing from then on, open gestures are ended, and the editor
leaves its native parent. What the close hands to `EditorCallScope::release()`
is destroyed when the outermost scope on that thread ends, or at once when none
is open. Nothing waits and nothing is posted.

Rules for code that takes part:

- **After any call that can reach the host, check that the editor is still
  there** before using a member. Copy a callback before calling it, because the
  callback may replace or clear it.
- **What is destroyed late must not use the processor, the `StateStore` or the
  host's window.** The host may have destroyed all three. Use them last in the
  close itself, as `ScriptedUiSession::release_root()` does.
- **End the native host with `PluginViewHost::close()`**, then the bridge with
  the static `ViewBridge::close(std::move(bridge))`. Do this last: ending an open
  gesture calls the host, which may close again or destroy the instance there.
- **A close inside a frame ends the frame.** Take the root off its clock with
  `set_frame_clock(nullptr)`. `advance_host_frame()` then runs no further
  animation and returns false. A callback that was subscribed to the `FrameClock`
  directly can still run in that frame, so it must not use the closed editor.
- A view that reads the plug-in in its destructor must observe
  `EditorOwnerObserver::on_owner_released()`. The close itself does not call it.
  The views hear it if the plug-in ends before the call returns.
- **A released view is not closed with its bridge.** It keeps its clock, which
  belongs to the window that shows it now (`ViewBridge::release_view()`).

Not covered: a host that unloads the plug-in's binary before its own call into
the editor has returned. The tests are in
`test/test_editor_close_inside_call.cpp`. They are only conclusive under
AddressSanitizer or Guard Malloc.

## Why this matters for imported UIs

Every design-import lane — Figma, Claude Design HTML, JSX/React, Stitch, v0,
Pencil — reaches the native tree through the same `__domAppend` / `__domRemove`
path, so all of them inherit this contract with no per-lane code. Re-running an
`edit source → reimport → materialize` loop is exactly the workload that stresses
it: retained identity is preserved across reparenting, a container can be
upgraded to a `ScrollView` in place, and the callbacks that fire during those
moves are author-written and free to mutate the tree.
