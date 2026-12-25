# Scripted editors

An editor can be a JavaScript file instead of C++. The script builds widgets
and binds them to parameters.

Name the script with `UI_SCRIPT` in `pulp_add_plugin()`. With the Apple Silicon
SDK the script runs on Vellum's scripted editor. Elsewhere it runs on Pulp's
in-tree UI layer. The same project configures against either SDK. This page
describes the in-tree layer: its script API, hot reload in its standalone host,
and its themes.
[Choosing a UI](../getting-started/choosing-your-ui.md) compares this with a
C++ Vellum view.

## A knob in script

Create `ui/main.js` next to your sources:

```js
const root = createCol("root");
setFlex("root", "padding", 24);
setFlex("root", "gap", 16);
setFlex("root", "align_items", "center");
setBackground("root", "#1a1a2e");

const title = createLabel("title", "MyGain", "root");
setFontSize("title", 18);
setFontWeight("title", 700);
setTextColor("title", "#e0e0e0");

// A knob that starts at the Gain parameter's value.
const knob = createKnob("gain-knob", "root");
setFlex("gain-knob", "width", 80);
setFlex("gain-knob", "height", 80);
setValue("gain-knob", getParam("Gain"));
setLabel("gain-knob", "Gain");

// A readout that maps the knob's 0..1 position to -60..+24 dB.
const readout = createLabel("readout", "0.0 dB", "root");
setFontSize("readout", 14);
setTextColor("readout", "#888888");

// Runs whenever the user moves the knob.
on("gain-knob", "change", (v) => {
    setParam("Gain", v);
    const db = -60 + v * 84;
    setText("readout", db.toFixed(1) + " dB");
});
```

Do everything an event needs in one handler: a second `on()` call for the same
widget and event replaces the first.

Point the plugin at it:

```cmake
pulp_add_plugin(MyGain
    FORMATS VST3 AU CLAP Standalone
    PLUGIN_NAME "MyGain"
    BUNDLE_ID "com.mycompany.mygain"
    MANUFACTURER "MyCompany"
    PLUGIN_CODE "MyGn"
    MANUFACTURER_CODE "MyCo"
    UI_SCRIPT "ui/main.js"
)
```

Rebuild with `pulp build` and open it with `pulp run`.

## Hot reload

On macOS, edit `ui/main.js` while the standalone app runs and the editor
updates without a rebuild. The standalone host watches the script and
evaluates it again on each change. Widget values carry over; JavaScript
variables do not. Plugin formats load the same script, but live reload inside a
plugin host is not guaranteed on every host.

Reload works because `pulp build`, `pulp dev`, `pulp loop` and `pulp run`
configure with `-DPULP_DEV_BUILD=ON`, which records the script's path in the
build. The script, its `theme.json` and the files beside it are also embedded
in every format, and a shipped build uses only the embedded copy.
`pulp ship sign` and `pulp ship package` build a separate `build-ship/` with
the option off, so the dev build keeps its reload loop.

## Themes

There are three built-in themes: `dark` (the default), `light` and
`pro_audio`. Switch from script with `setTheme("pro_audio")`, or put a
`theme.json` next to `ui/main.js`:

```json
{
    "colors": {
        "background": "#0d1117",
        "surface": "#161b22",
        "accent": "#58a6ff",
        "on_surface": "#c9d1d9",
        "primary": "#58a6ff"
    },
    "dimensions": {
        "corner_radius_sm": 4,
        "corner_radius_md": 8,
        "spacing_sm": 8,
        "spacing_md": 12
    }
}
```

A sibling `theme.json` is applied when the script loads, and on macOS the
standalone host reloads it on change. A token resolves by walking up the view
tree from the widget to the root, then to the built-in default, so a section
can override tokens without affecting the rest.

## More

- [From React and CSS](from-react-css.md): web concepts mapped to the script API
- [Cookbook](cookbook.md): common UI patterns in script
- [JS bridge reference](../reference/js-bridge.md)
- [Design tokens](design-tokens.md)
