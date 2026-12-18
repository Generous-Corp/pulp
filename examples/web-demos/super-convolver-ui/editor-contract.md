# Browser editor contract

The web-player shell passes the same [HostAdapter](../../../packages/pulp-web-player/src/adapters/adapter.d.ts)
to a custom editor on WAM and WebCLAP. The editor owns the parameter panel.
The adapter owns the audio node and plug-in state.

## Parameter bridge

- Read metadata with `getParameterInfo()` after the adapter is ready. Register
  each parameter in array order using a zero-based slot and its stable numeric
  plug-in ID. Values use the plug-in's units. The reference glue seeds the
  editor from `defaultValue`. The adapter also offers `getParameterValue(id)`
  for reading the live value.
- Send edits through `setParameterValue(id, value)`. Call `beginGesture(id)` and
  `endGesture(id)` when the adapter supplies them. The module reports slots to
  JavaScript through `Module.onParamChange(slot, value)`,
  `Module.onGestureBegin(slot)` and `Module.onGestureEnd(slot)`. The glue maps
  those slots back to IDs.
- A host push pairs `values[i]` with `params[i].id`. Map the ID back to its
  registered slot even when the host sends parameters in a different order.
  These writes must update the editor without emitting edits or gestures.
  The reference glue preserves the previous `onParamsChanged` handler and
  restores it on teardown.
- A shell integration returns a `CustomUiHandle` with `destroy()`. Supply
  `ready` for an async mount so the shell can fall back to its generated
  parameter grid if mounting fails.

## Module exports

The [reference module](ui_entry.cpp) is an Emscripten ES module factory. It
accepts a canvas and a `locateFile` hook. Emscripten exposes the C functions
below with an underscore prefix on the JavaScript module object.

| C function | Behavior |
| --- | --- |
| `void pulp_ui_add_param(int slot, int id, const char* label, float min, float max, float initial, const char* unit)` | Register before init. The module copies the UTF-8 strings. |
| `int pulp_ui_init(const char* canvas_selector, int width, int height, float dpr)` | Mount by CSS selector. Returns 1 on success and 0 on failure. Width and height are CSS pixels. |
| `void pulp_ui_resize(int width, int height, float dpr)` | Resize the mounted editor. DPR scales the backing buffer. |
| `void pulp_ui_set_param(int slot, float value)` | Apply a host push without an edit callback. |
| `float pulp_ui_get_param(int slot)` | Read the editor's current value for a registered slot. |
| `void pulp_ui_shutdown()` | Release the mounted editor and stop rendering. |

The glue uses `stringToNewUTF8` and `_free` to pass strings. The browser
fixture also uses `pulp_ui_repaint`, `pulp_ui_gpu_available`,
`pulp_ui_widget_rect` and `pulp_ui_capture_png` to probe the reference editor.
The SuperConvolver extensions carry the IR, IR name, spectrum and GPU status
through `pulp_ui_set_ir`, `pulp_ui_set_ir_name`, `pulp_ui_set_spectrum` and
`pulp_ui_set_gpu_status`. The optional `Module.onRequestIr()` opens the source
picker.

The [browser fixture](browser-test/validate.mjs) checks these exports on the
built module, exercises edits and host pushes, and checks teardown.
