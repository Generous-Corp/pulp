# ViewBridge

ViewBridge is the editor-lifecycle layer that sits between your `Processor`
and each host adapter that exposes a Pulp editor surface (VST3, AU v2/v3,
CLAP, and standalone today). It owns the constructed view tree, dispatches
open / close / resize callbacks, and lets one processor serve multiple
simultaneous views (editor + inspector).

For an editor that does not depend on Pulp's view layer, see the UI-agnostic
[editor-host contract](editor-host-contract.md) (`Processor::editor_factory()`).
For a Vellum editor's frame, focus and load rules, see
[Keeping a Vellum editor fast](vellum-editor-performance.md).

## Why it exists

Before ViewBridge each format adapter called `build_editor_ui(store, …)`
directly. That meant:

- No `create_view()` hook on `Processor` — you could not return a custom
  view tree without forking the adapter.
- No open / close / resize callbacks — plugins could not react when the
  host actually showed or resized the editor.
- AU v2 on macOS instantiated a *second* `Processor` for the Cocoa view,
  which silently desynchronized parameter state.
- CLAP had no editor wiring at all.

ViewBridge fixes all of those by giving every adapter a single, uniform
path to construct and tear down views.

## The API

```cpp
class Processor {
  // ...existing methods...

  /// Size hints for this editor. Default derives from editor_size().
  virtual ViewSize view_size() const;

  /// Return a custom view tree. Default returns nullptr, which tells
  /// ViewBridge to fall back to the scripted UI (if configured) or AutoUi.
  virtual std::unique_ptr<view::View> create_view();

  virtual void on_view_opened(view::View&);
  virtual void on_view_closed(view::View&);
  virtual void on_view_resized(view::View&, uint32_t w, uint32_t h);

  /// The colour (0xRRGGBB) the host shows before the editor's document has
  /// drawn. Default nullopt: the root theme's bg.primary, else the SDK default.
  virtual std::optional<std::uint32_t> editor_background() const;
};
```

`ViewSize` carries preferred / min / max dimensions in logical pixels. A
zero max means unbounded in that axis.

```cpp
class ViewBridge {
public:
  struct Options {
    bool enable_hot_reload = false;  // Poll scripted UI + theme.json for changes
    ViewRole role = ViewRole::Editor;
  };

  ViewBridge(Processor&, state::StateStore&, Options = {});

  bool open(std::string* error = nullptr);  // Build view (does NOT fire on_view_opened yet)
  void notify_attached();                   // Fire on_view_opened AFTER host attach succeeds
  void close();                             // Fire on_view_closed (only if attached), destroy view
  void resize(uint32_t w, uint32_t h);      // Fire on_view_resized (only if attached)

  bool is_open() const;
  view::View* view();
  const ViewSize& size_hints() const;
  std::uint32_t editor_background_rgb() const;  // resolved in open()
  uint32_t width() const;
  uint32_t height() const;

  // Secondary inspector views
  view::View* attach_secondary_view(std::unique_ptr<view::View>, ViewRole);
  bool        detach_secondary_view(view::View*);
  size_t      view_count() const;
  view::View* view_at(size_t);
  ViewRole    role_at(size_t) const;
};
```

## Usage patterns

### Default AutoUi editor

Do nothing. `Processor::create_view()` returns `nullptr`, and ViewBridge
builds the AutoUi (or the scripted UI the plug-in declares with
`pulp_add_plugin(UI_SCRIPT ...)` or `pulp_use_kit_ui()`, which each format
target registers at load time; see `pulp/format/editor_assets.hpp`). Every plugin gets a working editor for free.

#### Where the default scripted editor's document comes from

`pulp_add_plugin(... UI_SCRIPT ui.js)` compiles the script's bytes, the
`theme.json` beside it, and the image, font and data files beside it into every
format target. The same generated registration unit that records the target's
editor assets carries them, so `pulp::format::register_editor_assets()` hands
ViewBridge one record: the embedded editor every build has, plus the on-disk
paths only a dev build (`PULP_DEV_BUILD`) records. The default editor
(`build_editor_ui_for_assets`) evaluates the embedded bytes through
`ScriptedUiOptions::script_source`: nothing is read from disk, the session's
`script_path()` is empty, a `theme.json` relative to the host's working
directory is never consulted, and the embedded files stand in for the script's
directory (`__loadAssetSync__`, `setImageSource`, sprite strips and
`registerFont` resolve a relative path there first, then in the asset roots).
Persisted stores (`localStorage`, style presets) are keyed by the plug-in's
bundle id and script name instead of a directory.

`select_editor_ui_source()` in `editor_ui.hpp` is the pure decision and is
tested as such. The on-disk path is honored only by a hot-reloading editor and
only while that file exists, so the standalone host and a DAW launched with
`PULP_DEV_HOT_RELOAD=1` keep reading the file a developer is editing, while a
release build, which records no path, depends on nothing outside the bundle.
The variable works in a plug-in built with `PULP_DEV_BUILD=ON`, which is what
`pulp build` configures, also with an installed SDK. The build `pulp ship`
makes does not contain it.

An embedded session asked for `enable_hot_reload` has nothing to watch: it
keeps the flag, creates no `HotReloader` (`hot_reload_watching()` stays false),
and logs once. `reload()` re-evaluates the embedded bytes; `reload_from(path)`
switches to a file and `reload_from({})` returns to the embedded source, which
is how `ScriptedUiSwapUnit` rolls an embedded editor back.

### Custom view tree

```cpp
std::unique_ptr<view::View> MyPlugin::create_view() {
    auto root = std::make_unique<view::View>();
    root->set_theme(view::Theme::dark());
    // … build custom widget hierarchy …
    return root;
}
```

### Opening on the editor's own background

A plug-in host shows the editor before its scripted document has drawn: the
view's backing layer, then frames over an empty tree, then the UI. Declare the
colour those show so the editor opens looking like itself:

```cpp
std::optional<std::uint32_t> MyPlugin::editor_background() const {
    return 0x05070A;  // the page background of the editor's own design
}
```

Format adapters pass it to the host through `editor_host_options()`; every
macOS, Windows, Linux and iOS plug-in host paints it on the backing layer,
under the tree, and in any letterbox bars around a pinned design viewport.

### Reacting to lifecycle

```cpp
void MyPlugin::on_view_opened(view::View& v) {
    // Register parameter listeners, start meters, etc.
}

void MyPlugin::on_view_resized(view::View&, uint32_t w, uint32_t h) {
    // Recompute layout constants, update cached metrics, etc.
}

void MyPlugin::on_view_closed(view::View&) {
    // Tear down anything registered in on_view_opened.
}
```

### Embedding native child views inside plugin editors

`PluginViewHost` mirrors `WindowHost`'s native-child attach / resize /
detach API, and `View::plugin_view_host()` is populated across the whole
editor subtree before `on_view_opened()` fires. That means a nested custom
view can embed a `WebViewPanel` (or any other native child surface) without
singletons or format-specific hooks when the concrete host supports native
child embedding:

```cpp
class WebViewSlot : public view::View {
public:
  void attach_if_needed() {
    if (attached_ || !plugin_view_host() || !panel_) return;
    auto child = panel_->native_handle();
    if (!child) return;

    auto size = plugin_view_host()->get_size();
    attached_ = plugin_view_host()->attach_native_child_view(
        child, 0, 0, size.width, size.height);
  }

  void sync_to_host() {
    if (!attached_ || !plugin_view_host() || !panel_) return;
    auto child = panel_->native_handle();
    if (!child) return;

    auto size = plugin_view_host()->get_size();
    plugin_view_host()->set_native_child_view_bounds(
        child, 0, 0, size.width, size.height);
  }

  void detach_if_needed() {
    if (!attached_ || !plugin_view_host() || !panel_) return;
    if (auto child = panel_->native_handle()) {
      plugin_view_host()->detach_native_child_view(child);
    }
    attached_ = false;
  }

private:
  std::unique_ptr<view::WebViewPanel> panel_;
  bool attached_ = false;
};

void MyPlugin::on_view_opened(view::View& root) {
  static_cast<MyRootView&>(root).webview_slot().attach_if_needed();
}

void MyPlugin::on_view_resized(view::View& root, uint32_t, uint32_t) {
  static_cast<MyRootView&>(root).webview_slot().sync_to_host();
}

void MyPlugin::on_view_closed(view::View& root) {
  static_cast<MyRootView&>(root).webview_slot().detach_if_needed();
}
```

Views added before the host exists still inherit the final
`PluginViewHost*` when the editor opens, so deeply nested children can call
`plugin_view_host()` just like children added later. See
`examples/webview-plugin/` for a complete runnable example.

`plugin_view_host()` being non-null only proves that the editor has a host.
Native child embedding is an instance capability: the child surface must expose
a non-null native handle and `attach_native_child_view()` must return true. The
built-in plugin hosts support that contract on macOS and iOS. On
Windows/Linux/Android, applications or format hosts provide it by registering a
`PluginViewHost::Factory`; the default factory/stub path returns false rather
than pretending native child embedding exists.

### Multiple views for one processor

ViewBridge can host a primary editor plus secondary inspector views. They all
share the processor's `StateStore`, so parameter binding keeps them in sync.

```cpp
format::ViewBridge bridge(processor, store);
bridge.open();

// Attach an inspector as a secondary view
auto inspector = make_inspector_view(processor);
bridge.attach_secondary_view(std::move(inspector), ViewRole::Inspector);
```

## Thread model

- All ViewBridge methods run on the UI / host thread.
- `open()` builds the view but does **not** fire `on_view_opened`. The
  adapter calls `notify_attached()` only after the host has successfully
  attached the view to its native parent window (`attach_to_parent`,
  CLAP `gui_set_parent`, VST3 `CPluginView::attached`). This guarantees
  `on_view_opened` fires only when host-window-dependent resources can
  actually be used, and keeps open/close dispatch balanced — if attach
  fails, `close()` tears down the view without a spurious `on_view_closed`.
- `close()` fires `on_view_closed` only when `notify_attached` had fired.
- `resize()` dispatches `on_view_resized` only when attached; pre-attach
  resizes just update the cached dimensions.
- Parameter propagation to all attached views happens through the
  existing `Binding::poll()` loop driven by each view's frame clock —
  ViewBridge itself does not touch the audio thread.

## Format adapter mapping

| Format     | Adapter code                              | Construction site             |
|------------|-------------------------------------------|-------------------------------|
| VST3       | `core/format/src/vst3_plug_view.cpp`      | `createView()`                |
| AU v2      | `core/format/src/au_v2_cocoa_view.mm`     | `CocoaView` init              |
| AU v3      | `core/format/src/au_adapter.mm`           | `AUAudioUnitViewController`   |
| CLAP       | `core/format/include/pulp/format/clap_entry.hpp` | `gui_create` / `gui_show` |
| Standalone | `core/format/src/standalone.cpp`          | `run()` / window open         |
| AAX        | `core/format/src/aax_effect_gui.cpp`      | `CreateViewContainer()`       |

Each adapter constructs one `ViewBridge` per editor window and forwards
host lifecycle events to `open()` / `close()` / `resize()`.

The optional AAX adapter exposes a custom editor through
`AAX_CEffectGUI`, registered with the host under
`kAAX_ProcPtrID_Create_EffectGUI`. Without that registration Pro Tools has no
plugin GUI to instantiate and falls back to its auto-generated parameter strip,
so the proc pointer — not the view code — is what makes a custom UI appear at
all. Two AAX-specific details differ from the other adapters:

- **The editor has its own `Processor`.** AAX separates the host-side data model
  (`AAX_CEffectParameters`) from the real-time algorithm, whose `Processor`
  lives in its private data block and is unreachable from the model. The model
  therefore builds a second `Processor` for `create_view()` and mirrors its
  store against the AAX parameter manager, which stays the value authority.
  This is the opposite of the AU v2 rule, where a second `Processor` would be a
  bug — there, one instance serves both audio and UI.
- **Sizing is plugin-driven.** AAX never asks the plugin to accept a size; it
  reads one from `GetViewSize()` and the plugin pushes later changes through
  `AAX_IViewContainer::SetViewSize`, closer to the AU v2 model than to VST3's.

Editor gestures map to `AAX_IEffectParameters::TouchParameter` /
`ReleaseParameter` so a knob drag records one automation stroke rather than a
scatter of isolated points. The editor requires a Skia-enabled build.

## Example

See `examples/view-bridge-demo/` for a runnable demo that:

1. Implements a `Processor` subclass with a custom `create_view()`.
2. Attaches a secondary inspector view via `attach_secondary_view()`.
3. Exercises lifecycle callbacks and a resize.
