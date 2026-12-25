---
breaking = false
summary = "VST3 and CLAP editor views now fill the host's view after every resize, and a VST3 editor reopens at its last size"
---

## What changed

- On macOS a VST3 or CLAP editor's native view takes its parent's bounds
  whenever the parent is resized, instead of autoresizing by the change. Hosts
  that state a size and also resize their own view no longer end up with an
  editor larger than its window by the last step.
- When a host forces a size below a `pulp::vellum` editor's smallest, the
  editor keeps its top left corner in the host's window, so the bottom and right
  are cut off and not the header.
- A VST3 editor opened again takes the size the host last gave that instance.

A custom `pulp::format::Editor` that wants the same should also implement
`pulp::format::EditorNativeView`; `pulp::vellum::Editor` already does. No
migration is needed.
