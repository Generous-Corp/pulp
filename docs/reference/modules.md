# Module Reference

Pulp is organized into independent subsystems under `core/`. Each is a separate CMake library (`pulp::runtime`, `pulp::audio`, etc.) that you link as needed.

```cmake
# Link what you need
target_link_libraries(my_plugin PRIVATE pulp::format pulp::signal pulp::view)
```

---

## platform

Platform detection and operating-system services that higher-level subsystems
use without hard-coding macOS, Windows, Linux, iOS, or Web behavior.

**Link:** `pulp::platform` · **Include prefix:** `<pulp/platform/...>`

| Feature | Header | What It Does |
|---------|--------|--------------|
| Platform detection | `detect.hpp` | Compile-time and runtime platform checks |
| Native handles | `native_handle.hpp` | Typed OS window/device handles for adapters |
| Clipboard | `clipboard.hpp` | Cross-platform text clipboard access where implemented |
| File dialogs | `file_dialog.hpp` | Native open/save panels where implemented. `open_async` / `save_async` / `save_copy_async` are non-blocking sheets on the parent view's window, with one completion on the main thread that is dropped if the `MainThreadScope` dies first; `set_async_backend` lets a host or test supply them |
| Alerts | `alert.hpp` | `show_alert_async`: an OK, OK/Cancel or Yes/No alert as a sheet on the parent view's window (NSAlert on macOS), with its result delivered asynchronously; `unavailable` without a window or a native backend. Where the platform has no main-thread backend (`main_thread_supported() == false`, so off Apple without a registered host loop), results are delivered inline instead of posted |
| Open URL | `open_url.hpp` | Opens http, https and mailto links in the default application; refuses every other scheme |
| Outbound file drag | `file_drag.hpp` | `begin_file_drag` drags existing files out of any native view (macOS: an NSDraggingSession) from inside a pointer-down or drag handler, offering copy and/or move with an optional drag image, and reports the destination's operation once on the main thread. `set_file_drag_recorder` records the request instead, so automation and tests can start a drag without a pointer event |
| Popup windows | `popup_window.hpp` | `PopupWindow::open` gives a borderless child window anchored to a rectangle in an editor view, placed below or above it on that view's screen, with a layer-backed content view to draw into (combo lists that must look like the product). It closes on an outside click (consumed, so it never reaches the editor), Escape, focus loss or the parent closing, and silently when its `MainThreadScope` dies |
| Popup menus | `popup_menu.hpp` | Native menus. `show_menu_async` (preferred in editors) opens an anchored NSMenu at least as wide as its anchor, with submenus, check marks and per-row text colour, without blocking the caller; the choice arrives once on the main thread and is dropped if the `MainThreadScope` dies. The synchronous `PopupMenu::show` / `show_at_view` block until the menu closes and return the chosen id |
| Main-thread work | `main_thread.hpp` | `MainThreadScope` posts work to the main thread from any thread, and `MainThreadTimer` gives one-shot or repeating millisecond timers. Both run in the common run-loop modes, so they keep running during menu tracking, live resize and modal panels, and nothing runs after the scope is destroyed. macOS and iOS run it on the main run loop. Elsewhere the main thread is a host's: an adapter registers the host's own loop as a `HostRunLoop` (`register_host_run_loop`; VST3 `Linux::IRunLoop` timers and fds, CLAP timer-support and posix-fd-support), and posts and timers then run on the host's UI thread through it, with no thread of their own. Without a registered loop `main_thread_supported()` is false and `post` is refused, except on Windows, where the first scope made on a thread opens a message-only window there and posts and timers use `PostMessage` and `SetTimer` while that thread pumps messages (a registered loop is still preferred, and a scope on another thread is refused) |
| Binary-unique names | `binary_unique_name.hpp` | `binary_unique_name(base)` returns `<base>_<image token>`, where the token is the load address of the binary holding the code, so process-wide registrations (Win32 window classes, for example) differ between two Pulp plug-ins in one host |
| Unique Objective-C classes | `objc_unique_class.hpp` | Registers Objective-C classes at run time under `<base>_<image token>`, so two Pulp binaries in one host process never share a class name and run each other's code. It adds methods from C functions and gives each instance a context slot. Apple platforms |

---

## native

`pulp::native` (`integrations/pulp-native`, macOS, Windows and Linux) gives an editor that brings its own renderer a native surface: a child `NSView` backed by a `CAMetalLayer` (`metal_surface.hpp`), a display-linked frame pump (`frame_pump.hpp`) and pointer and key input (`input.hpp`) on macOS; a child window with a WGL context on Windows; and on Linux a child window of the host's X11 window with a GLX context (`gl_surface.hpp`), which follows the host window's size and delivers pointer, wheel, key and text input when the editor calls `dispatch_events()` (or when `event_fd()` is readable). It links Pulp's platform layer and system libraries only, with no view, canvas, render or GPU-runtime target and no Skia, Dawn, Vellum or RmlUi.

## pulp_vellum

`pulp::vellum` (`integrations/pulp-vellum`, optional, off unless `PULP_ENABLE_PULP_VELLUM=ON`) presents Pulp's editor-host ports in Vellum's value interfaces, so a Vellum widget binds to a processor's parameters without either side naming the other's types. `ParamPortModel` is a `vellum::value::ParamModel` over a `format::ParamPort`: parameters resolve by name or decimal id (or a plug-in's own resolver), gestures nest and reach the port once, a host change a subscriber echoes back is not written as an edit, and restored state replays through the port's listener. `mapping.hpp` holds the pure value mapping (`to_normalized`, `to_plain`, text parse and format) over Pulp's own `ParamRange`, callable without a model. `VisualPortFeed` presents a `format::VisualPort` as a `vellum::value::ValueFeed`. `editor_factory<T>()` wraps a `vellum::view::View` tree in the editor-host contract and gives each editor its own parameter model and visual feed. `ViewEditorFactory` (`view_editor.hpp`) does the same for a function that returns a ready view tree, the shape of a `Processor::create_view()`: it calls optional opened, resized and closing hooks at the same points ViewBridge fires `on_view_opened`, `on_view_resized` and `on_view_closed`, releases the store's open gestures at close, takes its size hints from `Processor::view_size()`, and stops reaching the processor once the editor's parameter port is disconnected. `ViewProcessor<>` (`view_processor.hpp`) is the base class for such a plug-in in an SDK built with `PULP_FORMAT_LEGACY_VIEW=0`, where `format::Processor` keeps its view hooks only as reserved slots: it declares `create_view()`, `create_view(role)` and the `on_view_*` hooks with Vellum types and returns a shared `ViewEditorFactory` over them from `editor_factory()`, so migrating a `create_view()` plug-in changes its base class. `AppUpdatesSettingsView` (`app_updates_settings_view.hpp`) is the in-app updater's Settings group on Vellum views, over the format-core `AppUpdateService`; a ViewProcessor adds it as a settings section when `app_update_status().available`. Its `settings_sections()` (title and Vellum view per tab) become the settings-role editor a host such as the standalone's "<name> Settings…" window opens, as a `TabPanel` of the sections or the single section's view. `AutoUi` builds the generated parameter editor on Vellum views from a `format::ParamPort` (one knob or toggle tile per parameter, a section per registered group, a scroll once it overflows), with every control bound through the editor's `ParamModel`; `auto_ui_editor_factory()` serves it, opening at its fitting size unless the processor declares one, and `pulp_add_plugin(... UI_ENGINE vellum)` without `UI_SCRIPT` selects it. Vellum's `Vellum::MirrorView_core` defines `PluginViewHost::create()` and its factory registry with the GPU-backed host; Pulp registers Dawn once per plug-in bundle before creating an editor and does not provide a competing raster host. `ScriptedUiSwapUnit` (`scripted_ui_swap_unit.hpp`) is the live-swap UI stage for a Vellum scripted session: it moves the session to another script through `reload_from()` under `format::reload::apply_live_swap()` and rolls it back when a later stage, such as the DSP swap, fails. The scripted editor root reloads its script session once per change of the processor's `editor_reload_generation()`, so a plug-in built on the view-free DAW reload shell (`format::reload::ReloadableShellCore`) keeps its Vellum editor across DSP hot swaps. Modulation readout takes a reader the caller supplies over `StateStore::displayed_modulation`. It needs an installed Vellum SDK on `CMAKE_PREFIX_PATH`, nothing in `core/` links it (`integrations_boundary_check.py`), and its tests run in the Vellum SDK consumer workflow against the newest green Vellum main SDK. Its tests also run the SDK's own `bin/vellum-gpu-adapter-probe` when the SDK provides it, the probe `vellum diagnose-gpu` runs for `pulp doctor gpu`: it must pass on the runner's GPU, and with `--simulate-empty-adapter` it must fail with reason `empty-adapter`. `PULP_UI_FROM_VELLUM_IN_TREE` (off by default; it needs `PULP_ENABLE_PULP_VELLUM` and `PULP_ENABLE_PULP_VELLUM_AUDIO`; with the GPU on, `core/render` keeps `pulp::gpu-device` and `pulp::gpu-compute` and leaves only the 2D renderer to Vellum, and the GPU-on configure is refused while the scan below still finds an unported consumer) leaves Pulp's own UI directories out of the source tree and defines `pulp::view`, `pulp::canvas`, `pulp::render`, `pulp::design-import`, `pulp::view-audio` and `pulp::view-tooling` from the installed Vellum SDK, through the mapping an installed SDK uses. `cmake/PulpVellumUiInTree.cmake` lists the directories it leaves out with the reason for each, and `cmake-vellum-ui-in-tree-real` pins the in-tree consumers that still link Pulp's view core and the targets in `PULP_VELLUM_IN_TREE_UNBUILT_TARGETS`, which stay defined but do not build in the mode; each entry gives its reason. The mode takes them, and every target that depends on one, out of `all` and names them in one warning, so a plain build of a configured tree succeeds. In the mode the GPU device, compute and diagnostics suites stay registered, and `gpu-device-link-closure` runs every rule except the renderer-side ones. Left out are the suites that drive the 2D renderer or the view layer (the Skia surface, swapchain, headless surface, text raster policy, GPU capability, pass and runtime-effect suites, the plug-in view resize test, and the 3D renderer core and probe suites), the DPR calibration failure proof, and the matched-comparator's render load. The native GPU tools that render are not defined in the mode: the health probes render through the 2D renderer (and the scene layer when it is on), and the renderer probe recipes (`renderer3d.hardcoded-cube.v1`, `threejs.multi-pass.v1`) and DPR measurement drive the 2D renderer and view widgets. A binary linking them would reach Pulp's device layer beside the one Vellum's provider library carries, which the GPU owner walk refuses. The compute and STFT recipes (`pulp::tool-gpu-compute-recipes`) need only `pulp::gpu-device` and `pulp::gpu-audio`, so the mode builds them into `pulp-cpp`, which links no Vellum library. The probe model's callable flags come from the same predicate, so the mode reports the renderer recipes unavailable, runs the compute and STFT ones, and keeps every recipe ID. Configuring with `PULP_GPU_RUNTIME_PREFIX` makes the prefix package's imported targets global, so subsystems added before it resolve the device layer. In the mode `pulp::format-core` builds with `PULP_FORMAT_LEGACY_VIEW=0` and `pulp::format-view` is served by `pulp::vellum` (see [format](#format)). `cmake --install` of a tree built in the mode is a Vellum-mode SDK: its PulpConfig records `PULP_SDK_UI_FROM_VELLUM`, so `Pulp::view` and the other UI names resolve to Vellum, and it carries the Vellum it was built against under `share/pulp/vellum-sdk/<version>/sdk`, where PulpConfig looks first. When that Vellum was staged by `bundle_vellum_sdk.py`, the rest of its release archive comes too (the Vellum CLI, `vellum_cli.py`, and the tooling it runs), in the layout a release has, so the CLI's Vellum forwards reach it. Targets the mode does not build, and the targets that depend on them, are not exported, and the design importer is not installed. Neither are the headers of the parts that are not ported (`PULP_VELLUM_IN_TREE_SDK_DROPPED_HEADERS`). The inspector's runtime-eval archive comes with inspect's Vellum copy of `pulp/view/script_inspector_bridge.hpp`. Beside the Vellum it carries, `pulp-vellum-provenance.json` records where it came from. It names the pinned or another release (with the archive digest) only when the Vellum was staged by `bundle_vellum_sdk.py` and every file of the installed copy matches the manifest that staging wrote (`pulp-sdk-manifest.txt`, which covers the whole archive). Anything else is a local `Vellum_DIR`, recorded unverified with the reason. The install refuses a Vellum root that holds more than a Vellum SDK, such as a shared prefix. If that Vellum cannot be found, a `NO_EDITOR` plug-in still configures, and a plug-in that names no editor is refused with a message naming the Vellum version it needs.

`pulp::vellum::AboutNotices` (`about_notices.hpp`) is a ready-made About view for a Vellum editor. It lists a plug-in's third-party notices (name, version, license per row) in a scrolling list, and a click expands one row to show its license text. `AboutNotices()` reads the running module's own `format::third_party_notices()`; `AboutNotices(notices)` takes a `format::ThirdPartyNotices` directly. When there are no notices it shows the document's `reason`. What it displays is the pure `make_about_model(notices, expanded)`, so a test or another surface can read the rows without painting. Add it as a child of an editor's root view (a panel, a tab, or a modal) and size it with ordinary flex layout. It is built only when the Vellum SDK ships its view layer.

## pulp_vellum_audio

`pulp::vellum_audio` (`integrations/pulp-vellum-audio`, optional, off unless `PULP_ENABLE_PULP_VELLUM_AUDIO=ON`) provides `AudioDisplayProvider`, a fixed-channel Vellum `ValueFeed` for audio-thread meter and scope publications. A processor publishes complete frames through `publish_meter()` or `publish_scope()`; each channel uses a `runtime::TripleBuffer`, so the UI reads a coherent latest frame without allocating or blocking the audio thread. The channel list is fixed at construction and tests cover shape checks, frame contents and publish counters. `MultiMeter` is a Vellum view that draws up to `signal::kMaxMeterChannels` smoothed level columns, continuous or segmented, from `signal::MultiChannelMeterData`; its `update()` reports whether a displayed level moved so callers repaint only on change. `CorrelationMeter` is a Vellum view that draws a smoothed stereo correlation needle from -1 to +1 and likewise reports movement from `update()`. `SpectrogramView` is a Vellum view that scrolls `signal::SpectrogramBuffer` columns, coloured through `signal::ColorMapper`, with low frequencies at the bottom; `push_spectrum()` takes dB bins and `configure()` clears the history. `WaveformView` draws pushed samples as mirrored per-column peak bars (with optional zero-crossing triggering), a decoded `audio::WaveformOverview` thumbnail, or a static saw, sine, square or triangle preview, and implements Vellum's `SeriesDisplay` and `InspectorFacts`. `WaveformOverviewView` draws an overview's min/max peak columns over a source-frame viewport. `StepGridView` draws and edits one pattern of a step-sequencer grid backed by a `state::SequencerStateChannel`: a mouse edit only submits a command, and the displayed cells advance when the engine's applied echo arrives, so the view never drifts from engine state. `WaveformRecorderView` renders the Waveform Recorder catalog design through Vellum's design-frame view. `StandaloneTypingPanel` is the musical typing keyboard as a `format::StandalonePanel`: the standalone owns the menu item and the main-modifier+K toggle, and the panel opens a Vellum window beside the editor, sends notes, sustain, pitch bend and modulation through the standalone's UI MIDI queue, and keeps any release the queue refuses for `drain_midi_into` on the audio thread. `install_standalone_typing_panel()` installs its factory, which declines unless `StandaloneConfig::enable_musical_typing_keyboard` is set. `build_widget_gallery(theme)` (in `pulp::vellum-widget-gallery`, built with `PULP_ENABLE_PULP_VELLUM`) assembles the themed catalogue board of Vellum widgets plus these audio controls (level meters and a MIDI keyboard), and `build_scrolling_widget_gallery()` wraps it in a viewport that scrolls in both axes; `examples/widget-gallery` renders it when the target exists. These displays are UI-thread only. The package depends on `pulp::audio`, `pulp::signal`, `pulp::format-core` (for the panel seam) and Vellum's view interfaces (`pulp_vellum`). `register_audio_widgets()` registers the Vellum data displays behind a script's `createMeter` (`pulp.level`, `LevelMeter`), `createWaveform` (`pulp.series`, `WaveformView`) and `createSpectrum` (`pulp.bins`, `AnalyzerScope`); it checks each id, so it can be called again after `clear_data_displays()`. Those three ids are the only audio widgets a design can materialize: the keyboard, EQ curve, audio inspector, multi-channel and correlation meters, spectrogram, piano roll, step grid and waveform editor views are programmatic only, listed in the package README and in `programmatic_audio_widgets()`.

`AudioInspectorPanel` (also in `pulp_vellum_audio`) is the developer Audio Inspector readout over a copied `audio::AudioProbeSnapshot`: a peak and an RMS level bar on a -60 to 0 dBFS scale (`dbfs_meter_fill()`), a fixed-capacity `AudioWaveformView` with optional rising-zero alignment and horizontal zoom, probe-stage, clip, NaN/Inf and silence facts, L/R level match and balance, and a device summary. Signal and Scope modes show the shared probe readout or an `audio::AudioScopeResult`. With no probe or a stalled sequence number it prints an explicit "no probe" or "stale" state and drops the old numbers rather than showing zeros. The window shell that polls a probe stays in the legacy view layer.

`MusicalTypingKeyboard` (also in `pulp_vellum_audio`) is the playable computer-typing and piano keyboard catalog component, drawn from two embedded design frames through Vellum's design-frame view. Typing keys (`a w s e d f t g y h u j k o l p`, with `z`/`x` for the octave) and clicks on either frame raise `on_note_on` / `on_note_off`, and `set_active_notes()` lights keys from a host-held note set. The overview strip is a full-range ruler whose teal window tracks the octave and can be dragged. `MusicalTypingController` is the platform-free key-to-note mapper behind it, with auto-repeat de-duplication and a per-key note record so an octave shift mid-hold releases the right note.
`EqCurveView` (also in `pulp_vellum_audio`) is the parametric EQ curve view with draggable band handles. It draws the true magnitude response of the bands: each band is designed into biquad coefficients and evaluated with `signal::response_curve_db`, so a low-pass rolls off, a notch cuts a null and a shelf plateaus, at the sample rate set with `set_sample_rate()`. It also draws an optional spectrum overlay on its own dBFS scale (drag the left gutter to zoom), and `bind_bands()` records handle drags as host automation gestures and plays host parameter changes back onto the curve. `LogFrequencyScale`, `DecibelScale` and `resample_spectrum_log()` (`graph_scale.hpp`) are the shared axis mapping for frequency-domain plots, so a spectrum overlays an EQ curve by construction.
`waveform_gpu_primitives.hpp` (also in `pulp_vellum_audio`) holds the backend-neutral planning for a GPU-drawn waveform: `build_waveform_gpu_layer_plan()` turns a `WaveformOverview` thumbnail and a `WaveformViewport` into a static layer (an upload key that names the overview level, peak range, channel, baked viewport geometry and source generation) plus a playhead overlay, so a playhead move redraws without re-uploading. `fill_waveform_peak_vertices()` writes the CPU fallback vertex data, and `WaveformGpuResourceCache` tracks opaque, generation-tagged backend handles with least-recently-used eviction and returns replaced or evicted records so the renderer can release its own resources. It owns no Dawn, Skia or Metal resource. `WaveformGpuRenderController` (`waveform_gpu_render_controller.hpp`) turns a layer plan into a deterministic decision (upload the static layer, draw the cached one, redraw only the playhead, fall back to CPU vertices, or do nothing and say why) and keeps only cache metadata; a backend commits a resource after it really creates one and releases whatever the cache returns. `WaveformHeadlessRenderBackend` (`waveform_headless_render_backend.hpp`) is the CPU consumer of those decisions for tests, headless tools and fallback paths: it copies vertices as its opaque resources and exercises the same upload, cache and release lifecycle a Dawn, Skia or Metal adapter has to implement.
`PianoRollView` (also in `pulp_vellum_audio`) is the piano roll over one MIDI clip of a borrowed `timeline::Project`: note rectangles over a pitch lattice, with insert, move, resize, velocity and erase gestures that leave as validated `timeline_editor` note intents to a host (continuous `Begin`/`Update`/`End` phases are opt-in). It consumes the editor kernel's resolved `TickProjection` and `PitchProjection`, culls to the viewport through an interval index, and refuses edits that would leave the clip. `PianoRollPitchRuler` is a vertical chromatic `MidiKeyboard` aligned to the same pitch projection that emits audition requests. The timeline data model stays in the non-UI timeline core.

## pulp_vellum_scene

`pulp::vellum_scene` (`integrations/pulp-vellum-scene`, optional, off unless `PULP_ENABLE_PULP_VELLUM_SCENE=ON`, and it needs `PULP_ENABLE_SCENE3D=ON`) binds Vellum's installed Draco decoder to the glTF loader's decode hook. `make_vellum_draco_decode_callback()` returns a `scene::DracoDecodeCallback` that calls `vellum::render::decode_draco` with the glTF attribute ids and maps the decoded streams back into the loader's mesh; a decode that did not apply the unique ids is reported as a failure. Set it as `scene::LoadOptions::draco_decode` and a `KHR_draco_mesh_compression` primitive loads with no `pulp::render`. `make_draco_decode_callback()` takes the decoder entry points as arguments, which is how the mapping is tested without a Draco-enabled SDK. An SDK whose decoder was built without Draco reports it through `vellum_draco_decoder_available()` and the loader refuses the asset with `gltf.draco_unavailable`. The package links `pulp::scene` and `Vellum::MirrorRender_2d`. Its fixtures are the Khronos BoxTextured GLB and `DracoTriangle.glb`, a Pulp-authored triangle stored only as a Draco stream.

## pulp_vellum_components

`pulp::vellum_components` (`integrations/pulp-vellum-components`, optional, off unless `PULP_ENABLE_PULP_VELLUM_COMPONENTS=ON`) provides the retained Pulp view components as `vellum::view::View` subclasses: `PanicButton` (with `panic_target()` for a `format::Processor`), `LassoComponent`, `PreferencesPanel`, `ModelManagerView` (a block per `runtime::ListedModel` with install, activate and remove actions that carry the model id, and a progress line while a download runs), and `ABCompare` (a two-slot snapshot of a `state::StateStore` with save, load, toggle, copy and swap; it holds bytes and paints nothing, so it is not in the view catalogue). `ArrangerView` is the timeline arranger canvas: track lanes, clip rectangles and the clip-move, clip-create and track-reorder gestures over a borrowed `timeline::Project`; it emits `timeline_editor` intents to a host and never builds a command, so the document model stays in Pulp's non-UI timeline core. It is not in the stable-id catalogue because it needs a project, layout and hosts rather than a context service. `PresetBrowser` is a list over a `state::PresetManager` with search, factory/user filtering and prev/next navigation; with a `state::PresetLibrary` attached it lists library rows with favourite stars, tags, MIDI program numbers and a context menu. `make_pulp_view_component(id, context)` builds one by stable id (`pulp.panic_button`, `pulp.lasso`, `pulp.preferences_panel`, `pulp.model_manager`, `pulp.preset_browser`, `pulp.preset_program_editor`); the `PulpViewComponentContext` carries the Pulp-owned services a component binds to, and `pulp.preset_browser` is built only when its `presets` manager is set, and `pulp.preset_program_editor` only when its `preset_library` is set. A preferences panel restores its stored page when the caller binds a `PropertiesFile` after adding its pages. MIDI Learn is `midi_learn_menu.hpp` (the right-click rows, `attach_midi_learn_menu()` and `MidiLearnOverlay`, which draws a listening outline and chip, a bind confirmation and a mapped dot) and `midi_learn_target.hpp` (`MidiLearnSession`, which connects them to a `state::MidiLearnEngine`, records a learn as one undo step and cancels on Escape). The view side talks only to a `MidiLearnTarget` of callbacks, so it holds no engine or format knowledge. `analyze_png_content()` decodes a captured frame through the Vellum view layer and reports the content statistics and acceptance floor that `inspect::ControlGpuHealthViewAdapter` consumes through its `analyze_png` callback. `PropertyPanel` is the typed property editor for a preferences page: boolean, choice, slider, button, multi-choice and text properties with stable keys, typed getters and setters that clamp to the property's range, per-property change observers, and `bind_persistence()` to seed from and write back to a `PropertiesFile` under each key. It holds the authoritative values and paints no chrome, so a host renders the editors from `properties()`.

The component inspector window is here too. `InspectorWindow` is a view (a host places it in a window or panel and calls `refresh()` once per frame) with a tool strip above an Elements tab: the inspected view tree beside collapsable Identity, Layout, Visual, Widget and Theme Colors sections. Console, Performance and State tabs sit beside it and read their rows through injected sources (console rows, a performance frame, parameter rows), so the window names no Pulp log, render-pass or state type; a host adapts its own sources. A tree-row click selects and fires `on_view_selected`; `reflect_selection()` mirrors a canvas selection without firing it; `set_selection_readonly(true)` shows properties without driving the selection; the tool strip reports Select or Text picks through `on_tool_picked`. A widget outside Vellum's view core shows its rows through `vellum::view::InspectorFacts`.

`pulp::vellum_components::overlay` (`overlay_geometry.hpp`) holds the inspector canvas overlay's pure geometry: `bounds_in_root()`, `effective_scale_in_root()`, `containing_block_of()`, the eight resize handles (`hit_test_handle()`, `hit_test_body()`) and the cursor each asks for (`affordance_at()`, `cursor_style_value()`), `flatten_tree()` with `tree_item_at()`, and `point_in_panel()`. They are plain functions over rectangles and points, so a widget or test can ask where a handle is without an overlay.

`InspectorOverlay` (`inspector_overlay.hpp`) is the inspector's canvas overlay over a Vellum view tree: it tracks the hovered and selected view, selects on a press (Alt+press measures from an anchor), offers follow-the-pointer selection (`M`), and paints the selection box, its eight resize handles when dragging is enabled, and a `type W×H` badge on the hovered view, flipping the badge below the selection near the top of the root (`compute_badge_placement()`). `install_inspector_hooks()` routes the View layer's paint, key, mouse and cursor hooks to it, gated on the inspected root so nothing paints into the inspector window's own surface. It paints no side panel; the inspector window is the tree and property surface.

## pulp_vellum_renderer3d

`pulp::vellum_renderer3d` (`integrations/pulp-vellum-renderer3d`, optional, off unless `PULP_ENABLE_PULP_VELLUM_RENDERER3D=ON`, and it needs `PULP_ENABLE_SCENE3D=ON` and a macOS build with gpu-runtime) is the native scene3d renderer on Vellum's GPU device layer. `Renderer3D::render_scene_data()` draws `pulp::scene` data offscreen with the scene shader (`shaders/renderer3d_scene.wgsl`, embedded and validated at build time), and `render_hardcoded_textured_cube()` draws a fixed cube; both return the same `Scene3DRenderResult` as the legacy `pulp::render::Renderer3D`: the stage flags, the adapter, the frame census, RGBA and a PNG. `rgba_fingerprint()` is the FNV-1a frame fingerprint the renderer goldens record. The Dawn device is gpu-runtime's (`VellumGpuRuntime::Device`): the renderer creates an offscreen `gpu_runtime::GpuSurface` and only borrows its device, queue and instance. It links `pulp::scene`, gpu-runtime and the Skia/Dawn archive gpu-runtime's Dawn comes from, and not `pulp::render`. It lives in Pulp rather than in Vellum because it renders `pulp::scene` data. `pulp-vellum-renderer3d-probe` prints the same fields as `pulp-renderer3d-probe`, so `tools/scene3d/verify_renderer_probe.py` checks it against `renderer3d-goldens.json`.

## pulp_vellum_graph

`pulp::vellum_graph` (`integrations/pulp-vellum-graph`, optional, off unless `PULP_ENABLE_PULP_VELLUM_GRAPH=ON`) is the node editor for `host::SignalGraph` as a `vellum::view::View`. The graph model stays in `pulp::host`; this package is where the plug-in host and Vellum's view layer meet, so an ordinary Vellum editor never links the host. `GraphEditorView` draws each node as a titled box with input ports on the left and output ports on the right, strokes each connection as a cubic curve in a colour per edge kind (audio, MIDI, automation, feedback) and draws a ghost curve while a connection is dragged. Dragging from a port to a port on the other side connects them through the graph; Shift makes the edge a feedback edge and Alt makes it a MIDI edge. `set_node_position()` places a node, `auto_layout()` gives every unplaced node a grid slot, and `selected_node()` reports the last clicked node. A double click on a node calls the handler set with `set_node_activated_handler()`; opening a hosted plug-in window from it is the application's choice. `EditorAttachment` (`pulp/vellum_graph/hosted_editor_attachment.hpp`) is the RAII bridge from a `PluginSlot`'s hosted editor to a `vellum::view::WindowHost`: `create(slot, window, x, y)` embeds the editor's native child view, `set_bounds()` moves it, a plug-in resize request re-bounds the child at the same origin, and `release()` or destruction detaches it and destroys the editor. The attachment co-owns the slot and keeps the window as a non-owning pointer, so release it before the window goes. `PluginManagerPanel` (`pulp/vellum_graph/plugin_manager_panel.hpp`) is the manage-plug-ins panel: three columns (scanned, failed, blacklisted) with a search filter, a Rescan button and progress bar, a right-click menu (rescan one plug-in, toggle its blacklist entry, reveal it in the file manager), per-format search paths, screen-reader labels and a drag-add callback for scanned rows. It draws and edits through a `PluginManagerModel` the application implements over its scanner; `InMemoryPluginManagerModel` is the model for tests and demos. The package links `pulp::host` and `Vellum::MirrorView_core` and none of Pulp's own view targets. It is not built on iOS, where `pulp::host` does not exist.

## simd

Portable block kernels for DSP: elementwise buffer arithmetic (`add`, `sub`,
`mul`, `div`, `negate`, `fma`, `scale`, `abs`, `clamp`), reductions (`sum`,
`mean`, `rms`, `dot`, `sum_squares`, `max_abs`, `maximum`, `minimum`,
`find_maximum` and `find_minimum` with the index), threshold replacement
(`replace_below`, `replace_above`), gain ramps (`ramp_mul`), sample-format
conversion (`from_int16`, `from_int32`, `to_int16`, `to_int32`, with a scale),
stereo `interleave2` / `deinterleave2`, and FIR correlation (`correlate`,
`decimate2`), for `float` and `double`. The conversions to integer round half to
even, saturate, and turn NaN into 0 on every backend. A copy with gain is
`scale`.

Spectral work has its own kernels, for interleaved (`re, im, re, im, ...`, the
layout of `std::complex<T>`) and split (separate real and imaginary arrays,
`_split` suffix) buffers: `complex_multiply`, `complex_multiply_conj`
(`a * conj(b)`), `complex_multiply_accumulate`, `complex_magnitude`,
`complex_magnitude_squared`, `complex_phase` and `complex_power_spectrum`
(`scale * |z|^2`). They use the plain product formulas, so unlike
`std::complex::operator*` they do not recover a NaN from infinity times zero;
use them on finite spectra. The zero-latency convolver's spectral
multiply-accumulate runs on them. On every backend an element's result does
not depend on where it sits in the buffer or on how a long buffer is split
into calls, so chunked processing gives the same bits as one call (checked by
`test/test_simd_complex.cpp`). `complex_multiply_conj(z, z)` can leave a
last-bit imaginary part where the target fuses multiply-add; use
`complex_magnitude_squared` for `|z|^2`.

`mean` and `rms` accumulate in `double`, also for `float` input, so a long
buffer keeps its precision: over four million `float` samples near 1.0 the
measured relative error is 5.8e-9 (mean) and 4.7e-8 (rms), one rounding to
`float`, where a running `float` sum was 5e-4 off. For `double` the bound is
about `n * 2^-53`. `find_maximum` and `find_minimum` return the first NaN and
its index when the buffer holds one, on every backend; `maximum`, `minimum`
and `max_abs` with a NaN in the buffer are unspecified and differ by backend.

### Vector math and accuracy tiers

`exp`, `log`, `sin`, `cos`, `sincos`, `tanh`, `sqrt` and `wrap_phase` run over
buffers of `float` or `double`. Each takes a `pulp::simd::Accuracy`, default
`Accuracy::precise`:

```cpp
pulp::simd::exp(x, y, n);                               // precise
pulp::simd::sincos(phase, s, c, n, pulp::simd::Accuracy::fast);
pulp::simd::log(x, 1e-12f, y, n);                       // ln(max(x, 1e-12))
pulp::simd::wrap_phase(phase, wrapped, n);              // into [-pi, pi]
```

- `precise` is within a stated number of units in the last place (ULP) of the
  true result. Highway uses its `hwy/contrib/math` kernels (Apache-2.0, fetched
  with Highway itself) and Apple platforms use Accelerate's vForce.
- `fast` is for `float` and trades accuracy for fewer operations: a lower-degree
  polynomial in Highway. Accelerate and the scalar backend have one algorithm
  per function and ignore the argument, and a `double` request runs the
  `precise` kernel, so a result is never worse than the tier asked for.
- `log` takes a floor: `ln(max(x, floor))`. A floor at or below zero, or NaN,
  means the smallest normal number, so the result is always finite for finite
  input.
- `sqrt` is correctly rounded on every backend and has no tier; the hardware
  square root is already the fast path. `wrap_phase` has one implementation.
- A result does not depend on where an element sits in the buffer, on the
  buffer length, or on whether the call is in place.
- `wrap_phase` stays within `[-pi, pi]` (one ulp at the ends) on every
  backend, including inputs that sit on a half turn, for `abs x` up to 1e4
  (`float`) and 1e6 (`double`). The test checks every half turn and multiple
  of pi in that range, not only random points.
- `precise` `sin`, `cos` and `sincos` meet the bound for `abs x` up to 39000 on
  every backend, the range Highway documents for its `float` kernels. Past it
  Highway's `float` kernels degrade (measured within 4 ULP to about 4e6, wrong
  past about 1e7), while Accelerate and the scalar backend stay accurate over
  the whole `float` range, and `double` holds to at least 1e8 everywhere. Bring
  an accumulating phase back with `wrap_phase` before taking its sine.

Measured worst case over random inputs in the stated range, on arm64 macOS
(Highway NEON, and Accelerate), as checked by the `[simd][math][accuracy]` cases
in `test/test_simd_math.cpp`. Print the same figures with
`pulp-test-simd-math "[accuracy-report]"`. Highway states at most 4 ULP for
each of these kernels on all its targets; only the arm64 NEON target was
measured here, and the test asserts the bound on whatever machine runs it.

| Function (range) | Tier | float, measured | double, measured | Documented bound |
|---|---|---|---|---|
| exp ([-87, 88]) | precise | 1.4 ULP | 1 ULP | 4 ULP |
| exp (subnormal results: [-103.9, -87.4] float, [-745, -708.5] double) | precise | 0.91 ULP | 1 ULP | 4 ULP |
| log (1e-30 to 1e30) | precise | 2.2 ULP | 2 ULP | 4 ULP |
| sin, cos (abs x up to 39000) | precise | 2.2 ULP | 3 ULP | 4 ULP |
| tanh (abs x up to 10) | precise | 2.4 ULP | 3 ULP | 4 ULP |
| sqrt | both | exact | exact | correctly rounded |
| exp ([-87, 88]) | fast | 3.6e-6 relative | as precise | 4e-6 relative |
| log (floor to float max) | fast | 3.6e-6 relative (1.95e-6 absolute) | as precise | 4.5e-6 relative |
| sin, cos (abs x up to 1e4) | fast | 1.2e-7, 1.9e-7 absolute | as precise | 2.5e-7 absolute |
| tanh | fast | 1.6e-6 absolute | as precise | 2.2e-6 absolute |
| wrap_phase (abs x up to 1e4 float, 1e6 double, half turns included) | one | 1.2e-7 absolute | 8.9e-16 absolute | 3e-7 float, 1e-15 double |

ULP is measured against the C library in double. For `double` that makes the
figure the distance from libm, which is itself well under one ULP. The `fast`
sin and cos are accurate near their zeros in absolute terms only; their relative
error there is not bounded. The `wrap_phase` figure is the distance on the
circle, because `pi` and `-pi` are the same angle.

Edges. The `precise` tier gives `exp(+large)` = +inf, `exp(-large)` = 0,
`log(+inf)` = +inf, `sin` and `cos` of an infinity = NaN, and NaN in gives NaN
out. Accelerate's `double` `cos(0)` is `1 - 1.1e-16`, one ulp below 1, so do
not test `cos(0) == 1` exactly. The `fast` tier does not define NaN or infinity, saturates `exp` at
`exp(88)` and `exp(-87.3)`, and needs `log` input between the floor and the
largest float (so the floor must be a positive normal number, which is the
default when it is zero or negative).
 `pulp::signal` links this module, so DSP headers can call it without
acquiring `pulp::runtime`.

**Link:** `pulp::simd` (also reached through `pulp::signal` and `pulp::runtime`) · **Include prefix:** `<pulp/simd/...>`

```cpp
#include <pulp/simd/simd.hpp>

float a[256], b[256], result[256];
pulp::simd::add(a, b, result, 256);          // result[i] = a[i] + b[i]
float energy = pulp::simd::sum_squares(a, 256);
float peak = pulp::simd::max_abs(a, 256);
// 64-tap FIR over a linear history of 64 - 1 + 256 samples:
// y[i] = sum_k history[i + k] * reversed_taps[k]
pulp::simd::correlate(history, reversed_taps, result, 256, 64);
```

Every kernel has up to three backends, compiled when the target supports them:
`pulp::simd::backend::scalar` (sequential reference loops),
`backend::highway` (Google Highway with run-time dispatch to SSE2 through
AVX-512 on x86 and NEON on arm64) and `backend::accelerate` (vDSP, Apple only).
The unqualified names alias the backend chosen by the `PULP_SIMD_BACKEND`
CMake option: `auto` (default; Accelerate on Apple, Highway elsewhere, scalar
when Highway is unavailable), `accelerate`, `highway` or `scalar`. The alias is
resolved at compile time, so a call carries no backend branch;
`pulp::simd::active_backend_name` reports it. MSVC ARM64EC targets use the
scalar fallback because Highway 1.2.0 rejects the compiler's combined ARM64
and x64 architecture macros; selecting `highway` for such a target fails at
configure time with an actionable error.

Backends agree to rounding, not to the bit: reductions accumulate in each
backend's own order, and Accelerate changes with the OS. Compare against the
scalar backend with a tolerance, and never pin Accelerate output in a fixture.
None of the kernels allocate, lock or throw.

## runtime

Core utilities — the foundation everything else builds on.

**Link:** `pulp::runtime` · **Include prefix:** `<pulp/runtime/...>`

### SIMD — compatibility spelling

`<pulp/runtime/simd.hpp>` keeps the `simd_*` names working as inline wrappers
over the [`simd`](#simd) module. New code should include `<pulp/simd/simd.hpp>`.

### Reload capabilities

`<pulp/runtime/reload_capabilities.hpp>` defines the capability vocabulary a
reloadable or remotely pushed scripted UI declares in its signed pack:
`ReloadCapability`, its stable wire names (`exec`, `clipboard`, `filesystem`,
`storage`, `ai`, `runtime_import`, `network`) and `CapabilitySet`, which fails
closed on an unknown name. The format layer validates a pack's declared names
with it (`format::reload::evaluate_remote_ux_update`) without any UI layer, and
the scripted-UI bridge enforces the grant (`<pulp/view/reload_capabilities.hpp>`
keeps the `pulp::view` names as aliases). Vellum's scripted UI reads the same
wire names; `integrations/pulp-vellum` tests the two lists against each other.
`<pulp/runtime/reload_autocaps.hpp>` infers the least-privilege capability list
from a bundle's JS (`infer_capability_names_from_js`), which
`format::reload::build_signable_manifest` writes into an unsigned pack manifest.

### XML — Parse and generate XML

Wraps pugixml (MIT). Parse from string or file, query with XPath, generate documents.

```cpp
#include <pulp/runtime/xml.hpp>

XmlDocument doc;
doc.parse(R"(<plugin name="MyPlugin"><param>Gain</param></plugin>)");
auto name = doc.root_attribute("name");   // "MyPlugin"
auto params = doc.xpath_strings("//param"); // ["Gain"]
doc.save_file("settings.xml");
```

### Streams — Unified byte I/O

One interface (`pulp::runtime::Stream`) for files, memory, pipes, TCP, and HTTP. See [docs/reference/streams.md](./streams.md) for the full API.

```cpp
#include <pulp/runtime/stream.hpp>
#include <pulp/runtime/async_stream.hpp>

// Synchronous file I/O via the common interface.
FileStream f("preset.bin", FileStream::Mode::Read);
std::uint8_t buf[512]{};
auto r = f.read(buf, sizeof(buf));   // StreamResult{bytes, error}

// Wrap any Stream in AsyncStream for backpressure + cancellation.
AsyncStream async(std::make_unique<FileStream>("large.wav"));
async.on_data([](auto* data, auto n) { /* on worker thread */ });
async.start();
```

### Budget Policy — Graceful degradation

`pulp::runtime::evaluate_runtime_budget()` gives background analysis, cache
refresh, validation helpers, and game-audio-style optional work a shared
run/defer/shed/bypass decision. Critical audio work always runs; interactive
work can defer to preserve reserve; background and opportunistic work can shed
or bypass when overload is active or budget is exhausted.

### HTTP — Network requests

GET, POST, and file download via cpp-httplib (MIT). Use for license checks, cloud presets, update notifications.

```cpp
#include <pulp/runtime/http.hpp>

auto response = http_get("https://api.example.com/presets");
if (response.ok())
    process_presets(response.body);

http_download("https://example.com/ir.wav", "/tmp/impulse.wav");
```

### Crypto — Hashing and encryption

SHA-256 (Pulp's own implementation: the ARMv8 SHA-2 instructions on arm64 targets that have them, portable rounds elsewhere, identical digests), plus MD5 and AES-256-CBC via Mbed TLS (Apache 2.0). Use for license validation, integrity checks, secure preset storage.

```cpp
#include <pulp/runtime/crypto.hpp>

auto hash = sha256_hex("my data");              // 64-char hex string
auto id = machine_id();                          // Deterministic hardware fingerprint

auto encrypted = aes_encrypt(data, size, key32, iv16);
auto decrypted = aes_decrypt(encrypted->data(), encrypted->size(), key32, iv16);
```

### Licensing — Plugin copy protection

Current license keys are v2 AES-256-GCM payloads validated with a 32-byte
shared secret. Legacy v1 RSA-signed keys remain supported for migration and
compatibility. Online activation returns the license key string that your
plugin then validates locally.

```cpp
#include <pulp/runtime/license.hpp>

LicenseValidator validator;
validator.set_shared_secret(shared_secret_32, 32);

auto status = validator.validate(license_key_string);
if (status == LicenseStatus::Valid) { /* unlocked */ }
if (status == LicenseStatus::Expired) { /* show renewal dialog */ }

auto info = validator.validate_and_parse(key);
// info->product_id, info->user_email, info->edition

// Legacy v1 keys can still be validated with the RSA public key.
validator.set_public_key(my_rsa_public_key_pem);
```

### i18n — String translation

Load translations from `.strings` (Apple), `.po` (gettext), or `.json` files. Positional argument substitution with `{0}`, `{1}`.

```cpp
#include <pulp/runtime/i18n.hpp>

LocalisedStrings::instance().load_json_file("lang/de.json");
auto text = tr("hello_user", {{"Max"}});  // "Hallo, Max!"
auto locale = LocalisedStrings::system_locale();  // "de"
```

### Expression — Math evaluator

Parse and evaluate math expressions at runtime. Supports variables, 15+ functions, constants (pi, e). Use for user-defined formulas, automation curves.

```cpp
#include <pulp/runtime/expression.hpp>

auto result = evaluate("sin(pi / 2)");           // 1.0
auto freq = evaluate("base * 2^(note/12)", {{"base", 440.0}, {"note", 7.0}});

ExpressionEvaluator eval;
eval.set("x", 0.5);
eval.evaluate("x * 100 + 10");  // 60.0
```

### Other runtime utilities

| Feature | Header | Description |
|---------|--------|-------------|
| Analytics | `analytics.hpp` | Thread-safe `Analytics::instance().log_event("preset_load", {{"name", "Init"}})` |
| Base64 | `base64.hpp` | `base64_encode(data)` / `base64_decode(text)` |
| BigInteger | `big_integer.hpp` | Arbitrary-precision math for RSA — `a.mod_pow(exp, modulus)` |
| Child Process | `child_process.hpp` | `run_process("/usr/bin/auval", {"-a"})` with stdout capture |
| Dynamic Library | `dynamic_library.hpp` | `lib.open("plugin.dylib"); lib.find_symbol("entry")` |
| Identity | `identity.hpp` | `Uuid::generate()`, typed SessionId/ObjectId/RunId |
| IP Address | `ip_address.hpp` | `local_ipv4_address()`, `hostname()`, `is_valid_ipv4(addr)` |
| IPC Lock | `inter_process_lock.hpp` | Cross-process mutex via file locks |
| Memory Map | `memory_mapped_file.hpp` | Zero-copy large file access via mmap |
| Named Pipes | `named_pipe.hpp` | Cross-platform IPC (directional paired POSIX FIFOs / CreateNamedPipe) |
| Primes | `primes.hpp` | `is_prime(97)`, `generate_prime(32)`, `sieve_primes(1000)` |
| Range | `range.hpp` | `Range<float>(0, 1).contains(0.5)`, intersection, union |
| Scope Guard | `scope_guard.hpp` | `PULP_ON_SCOPE_EXIT(file.close())` |
| Sockets | `socket.hpp` | TCP/UDP plus credential-bearing OS-local streams; local endpoints require an owner-private parent and expose kernel peer credentials |
| System Info | `system.hpp` | CPU model, core count, RAM, OS, SIMD features (runtime detected) |
| Temp File | `temporary_file.hpp` | Auto-deleting temp file — `TemporaryFile tmp(".wav")` |
| Text Diff | `text_diff.hpp` | Line-by-line diff with formatted +/- output |
| Timer | `high_resolution_timer.hpp` | Sub-millisecond periodic callback on a dedicated thread |
| ZIP/GZIP | `zip.hpp` | Compress/decompress data and archives (miniz) |

---

## events

Event loop, timers, IPC, and process management.

**Link:** `pulp::events` · **Include prefix:** `<pulp/events/...>`

### IPC — Inter-process communication

Length-prefixed messages over named pipes, TCP sockets, or OS-local sockets. Use
named pipes for existing worker protocols, TCP only where a network carrier is
actually intended, and `LocalSocket` when a local security boundary needs
kernel-observed peer credentials. Local endpoints require an absolute path in
an owner-owned `0700` directory with no extended ACL, refuse to replace an
existing filesystem object, are created `0600`, and are removed with the owning
listener. macOS additionally exposes a peer audit-token process generation;
unsupported identity-verification platforms fail closed.

```cpp
#include <pulp/events/interprocess_connection.hpp>

// Server side
InterprocessConnection server;
server.on_text_message = [](std::string_view msg) { handle(msg); };
server.create_server("my_pipe", IpcTransport::NamedPipe);

// Client side
InterprocessConnection client;
client.connect("my_pipe", IpcTransport::NamedPipe);
client.send_message("scan_plugin:/path/to/plugin.vst3");
```

`LocalSocket` does not make a peer authorized. It supplies carrier evidence
only. The capability-control verifier combines accepted-socket UID, GID, PID,
and macOS audit-token PID generation with the live process's validated code
signature, identifier, Team ID or per-artifact ad-hoc CDHash. The broker must
still exact-match that observation against launcher- or policy-owned expected
identity before minting a verified peer. Named-pipe and TCP peers cannot be
passed to that verifier. The installed `pulp::inspect-control` component owns
the resulting identity, registration, grant, typed admission, durable receipt,
and artifact state in `ControlBroker`. Installed `ControlService` and
`ControlClient` types expose the same typed protocol used by the canonical
macOS `LocalSocket` endpoint and `ControlClientConnection`. A
`ControlClientTransport` represents one authenticated connection and owns its
client lineage, including artifact reads. Phase 4's runtime adapters add
broker-owned exact T0/T1 instance status plus bounded `StateStore` catalog and
value reads; they add no listener and have no CLI/MCP or legacy Inspector
fallback. The optional
`pulp-control-broker` executable owns the per-user endpoint and currently
serves bounded health requests only; authority-bearing admission remains
fail-closed until signed launcher, host registration, consent, and execution
adapters are connected. Socket, singleton, and liveness state remain in the
temporary owner-private runtime directory. Durable receipts and artifacts live
separately under `~/.pulp/state/control-broker/v1`; stopping or uninstalling the
service does not remove that state. The legacy Inspector session/server is not
exposed as a compatibility transport or second authority path.
The broker is build-ordered after `pulp-control-standalone-host`, the installed
headless host it launches. That host links `pulp::inspect-standalone-runtime`,
whose `PULP_CONTROL_STANDALONE_COMPOSITION` property says which composition it
holds. The full one drives Pulp's own view layer (UI capture and input, the
inspector overlay, GPU health from the editor's frames) and is built on macOS
with the GPU on. Otherwise the archive holds the minimal one, which serves
session describe and state read. The host declares `dev.pulp.gpu/health.read@1`
only with the full composition, and the control-shipping scan refuses a declared
capability whose implementation is not linked. The property is exported, and
`pulp_add_plugin` reads it for a plug-in's `CONTROL_CAPABILITIES`: against the
minimal composition only `dev.pulp.instance/read@1` and `dev.pulp.state/read@1`
are accepted, and any other capability is refused at configure time. With
`PULP_UI_FROM_VELLUM_IN_TREE`, Pulp's view layer is not built, so the archive
holds the minimal composition and the host links the view-free
`pulp::standalone-contract` in place of `pulp::standalone`. The broker and the
host then build in that mode too.
Each service session must negotiate its own protocol version and mandatory
receipt support. The broker validates operation input JSON before admission and
successful output JSON before terminal completion. A started operation that
misses its response deadline remains durably `running` and occupies its active
quota slot until deferred completion settles it, even though the immediate
response reports `unknown-needs-refresh`.

The Phase 3b artifact store is a minimal lineage-bound persistence primitive,
not the Phase 7 artifact lifecycle. Broker reads reauthorize the original grant
and exact producer/receipt lineage, but only per-blob and per-chunk size limits
exist; aggregate quota, retention collection, deletion audit, redaction, and
generalized ACL policy are later work. Owner-private filesystem permissions
exclude other OS users, not a malicious same-UID process, so they do not claim
at-rest secrecy from every local process running as that user.

### Child Process Pool — Crash-isolated workers

Launch child processes with IPC channels. If a child crashes (e.g., while loading a broken plugin), the host survives.

```cpp
#include <pulp/events/child_process_manager.hpp>

ChildProcessManager pool;
auto* worker = pool.launch("/usr/bin/my-scanner", {"--plugin", path});
worker->send_message("scan");
worker->on_message = [](std::string_view result) { update_list(result); };
```

### Other event utilities

| Feature | Header | Description |
|---------|--------|-------------|
| Action Broadcaster | `coalesced_updater.hpp` | `broadcaster.send_action("file_open")` to all listeners |
| Async Updater | `coalesced_updater.hpp` | Coalesce rapid cross-thread triggers into one callback |
| Event Loop | `event_loop.hpp` | `EventLoop loop; loop.dispatch([]{...}); loop.dispatch_after(100ms, []{...})` |
| Service Discovery | `service_discovery.hpp` | `ServicePublisher` / `ServiceBrowser` use a platform default backend when available; use `NetworkServiceDiscovery::install_backend()` for custom or test backends |
| Timer | `timer.hpp` | `Timer timer(loop, 100ms, []{...}); timer.start();` — periodic or one-shot |
| Volume Detector | `volume_detector.hpp` | Poll for USB drive mount/unmount events |

---

## audio

Device I/O, file formats, channel layouts, and offline processing.

**Link:** `pulp::audio` · **Include prefix:** `<pulp/audio/...>`

### Reading and writing audio files

`FormatRegistry` selects the decoder by file extension. For timeline assets, use
`DecodedAudioAssetPool::decode_file()` or pass verified bytes and their
extension to `decode_media()`. They decode WAV, FLAC, AIFF/AIFF-C, MP3, and
Ogg Vorbis off the audio thread under frame, channel, and decoded byte limits.
The returned asset carries the encoded SHA-256 used to verify offline Stretch
media. The timeline renderer consumes the immutable pool through
`ProgramCompileRequest::audio_assets`.

```cpp
#include <pulp/audio/format_registry.hpp>

// Read any supported format
auto data = FormatRegistry::instance().read("drums.flac");
// data->channels[0] = left channel floats, data->sample_rate = 44100

// Write to WAV
FormatRegistry::instance().write("output.wav", *data);

// Read just the metadata (no audio decode)
auto info = FormatRegistry::instance().read_info("song.mp3");
// info->duration_seconds, info->num_channels, info->sample_rate
```

### Ranged reads from a file, memory or byte source

`AudioReader` decodes only the frames you ask for, and its memory does not grow
with the file. Open it from a path, from encoded bytes already in memory, or
from your own `AudioByteSource` (an archive member or a download cache, for
example). The cost of reaching a frame depends on the format:

| Format | Open | Seek to any frame |
|--------|------|-------------------|
| WAV, AIFF | Reads the header | Direct byte offset |
| FLAC | Reads the header | Seeks within the encoded stream |
| Ogg Vorbis | Reads the header (a byte source is copied into memory, up to 2 GiB) | Seeks within the encoded stream |
| MP3 | Reads every frame header once when the file has no Xing or Info header | Forward seeks decode onward; a backward seek decodes from the start of the stream |

```cpp
#include <pulp/audio/audio_reader.hpp>

auto reader = AudioReader::open_file("long_take.flac");
if (reader && reader->supports_ranged_read()) {
    // Two seconds starting one minute in, every channel.
    const auto rate = reader->info().sample_rate;
    auto window = reader->read(60ull * rate, 2ull * rate);
}

// Encoded bytes you already hold; the format is detected from the first bytes.
auto from_memory = AudioReader::open_memory(bytes);
```

The reader applies the same `DecodeLimits` as the registry: the header's
length and channel claims are checked on open, and the allocating `read()`
refuses a window larger than `max_output_bytes`. Reading into your own planar
buffers zero-fills frames past the end and returns how many frames were
decoded. A format with no seekable decoder (AAC, ALAC and CAF on macOS, opened
from a path) is decoded once on open and `supports_ranged_read()` returns
false, as does a FLAC or Ogg stream whose header gives no length. Pass
`AudioReaderFallback::Refuse` to open only readers that seek; such a stream
then returns `nullptr` without being decoded. An empty stream does not open.
Opening and reading decode and allocate, so keep both off the audio callback.

To choose a format before writing, ask the registry what each reader and writer
supports. `reader_capabilities()` and `writer_capabilities()` return one
`FormatCapabilities` per registered handler: its extensions, integer bit
depths, whether it handles float samples, allowed sample rates, channel limit,
whether the stream is compressed or lossy, and the encoder settings `write()`
applies. An empty list means the format does not restrict that value. The
registry write path uses each encoder setting at the value reported; none can
be chosen per call yet.

```cpp
for (const auto& caps : FormatRegistry::instance().writer_capabilities()) {
    // caps.format_name, caps.extensions, caps.bit_depths, caps.sample_rates,
    // caps.max_channels, caps.compressed, caps.lossless, caps.quality_options
}
```

`pulp audio formats` prints the same table for the current build, and
`pulp audio formats --json` emits it as JSON with `readers` and `writers`
arrays; the CLI reference lists every field.

For an already-resident RIFF/WAVE, RF64 or BW64 byte span, `inspect_wav()` and
`decode_wav()` in `wav_decoder.hpp` provide a no-file-I/O, no-exceptions path
with caller-set frame, channel, and decoded-byte ceilings. Sony Wave64 and RIFX
are not read. Keep parsing and allocation off the audio callback.

Every WAV reader (this byte-span API, the format registry, `AudioReader` and
the memory-mapped reader) applies one acceptance policy, defined in
`wave_layout.hpp`. A header that contradicts itself is refused. A header that
declares more than the file holds decodes the whole frames present and reports
`AudioFileInfo::truncated`, with the claim in `declared_frames`.

### Streaming write — large files without loading into memory

```cpp
#include <pulp/audio/streaming_writer.hpp>

StreamingWriter writer;
writer.open("recording.wav", 48000, 2, 24);  // 48kHz stereo 24-bit

while (recording) {
    writer.write_frames(buffer, num_frames);  // Write in chunks
}
writer.close();  // Finalizes WAV header
```

### Audio device I/O

```cpp
#include <pulp/audio/device.hpp>

auto system = create_audio_system();  // Platform-appropriate backend
auto devices = system->enumerate_devices();

DeviceConfig config;
config.sample_rate = 48000;
config.buffer_size = 256;

auto device = system->create_device(devices[0].id);
device->open(config);
if (auto timing = query_audio_io_timing(*device)) {
    // Consume the graph's already-computed PDC total; this does not recompute it.
    auto latency = make_latency_snapshot(
        *timing, graph.latency_samples(), device->sample_rate());
    if (latency && latency->output_scheduling_offset_frames) {
        schedule_output_early_by(*latency->output_scheduling_offset_frames);
    }
}
device->start([](const auto& input, auto& output, const auto& ctx) {
    // Real-time audio callback — no allocation, no locks
    process(input, output, ctx.buffer_size);
});
```

**Device backends:** CoreAudio (macOS), WASAPI (Windows), ALSA + JACK (Linux), Web Audio (browser)

`AudioIoTiming` reports present input/output latency, safety-offset, and I/O
buffer properties in device-rate sample frames, together with the exact sample rate, timestamp
provenance, confidence, and a calibration generation. `LatencySnapshot` is a
control-thread value that composes this with the graph's reported total latency
for input placement, monitoring, and output scheduling. For recording device
loopback, the coordinator also composes the round-trip placement offset from
both device paths with graph latency set to zero. Each directional result
is optional: an output-only route still supports output scheduling, while live
monitoring requires complete input and output properties. Composition refuses a
graph/device rate mismatch. CoreAudio publishes this contract today; other
desktop and mobile backends currently return no timing value rather than guessed
magnitudes.

Snapshot composition fails closed when timestamp domain/source is unspecified
or confidence is unavailable; provenance-free values are not scheduling data.

For CoreAudio, a complete directional presentation path is device latency plus
the directional safety offset plus one I/O buffer. Input placement and output
scheduling each count that buffer once; live monitoring composes both paths and
therefore counts it twice.

### Audio file format support

| Format | Read | Write | Backend |
|--------|:----:|:-----:|---------|
| AAC | macOS, Windows | macOS, Windows, ✓* | Read through ExtAudioFile on macOS and Media Foundation on Windows. Written by the system codec writer (M4A or ADTS on macOS, M4A at 44.1 or 48 kHz on Windows) or optional FDK AAC (`pulp add fdk-aac --accept-license FDK-AAC`). FDK AAC writes an ADTS stream for both `.aac` and `.m4a`, so a `.m4a` it writes is not an MPEG-4 file and some players refuse it |
| AIFF / AIFF-C | ✓ | ✓ | Native (8/16/24/32-bit integer PCM; AIFF-C `NONE`/`twos` big-endian and `sowt` little-endian; writes 16-bit AIFF); the system codec writer adds 24- and 32-bit AIFF on macOS |
| ALAC | macOS | macOS, ✓* | Read through ExtAudioFile on macOS. Written by the system codec writer on macOS or optional Apple ALAC (`pulp add alac`) |
| CAF | macOS | macOS | Read and written through ExtAudioFile on macOS (AAC, ALAC or PCM inside) |
| FLAC | ✓ | ✓* | dr_flac / libflac (`pulp add libflac`) |
| MP3 | ✓ | ✓* | dr_mp3 / LAME (`pulp add lame --accept-license LGPL-2.0`) |
| OGG Vorbis | ✓ | — | stb_vorbis |
| WAV | ✓ | ✓ | dr_wav behind one chunk walk (RIFF, RF64, BW64); written by CHOC and StreamingWriter |
| WMA | Windows | — | Read through Media Foundation on Windows |

The WAV reader decodes integer PCM of any width in a 1- to 4-byte container,
32- and 64-bit float, A-law, mu-law, and MS and IMA ADPCM, up to 256
channels.

*\*Write via optional `pulp add` packages. Those packages do not add portable
AAC/ALAC readers. Permissive (libflac, ALAC) packages install freely; copyleft
(LAME, fdk-aac) packages require `--accept-license`.*

#### Writing through the system codecs

`write_system_audio_file()` in `system_audio_codec.hpp` encodes through the
operating system's own codecs, so it links no third-party encoder and adds no
license terms. Choose the container and encoding, plus the bit depth for ALAC
or integer PCM, float PCM for CAF, or an AAC bitrate:

```cpp
#include <pulp/audio/system_audio_codec.hpp>

SystemAudioWriteOptions options;
options.container = SystemAudioContainer::M4A;
options.encoding = SystemAudioEncoding::ALAC;
options.bit_depth = 24;
if (system_audio_can_write(options.container, options.encoding))
    write_system_audio_file("take.m4a", data, options);
```

| Container | macOS | Windows |
|-----------|-------|---------|
| M4A | AAC, ALAC | AAC (44.1 or 48 kHz; mono or stereo) |
| ADTS (`.aac`) | AAC | — |
| CAF | AAC, ALAC, PCM (integer or float) | — |
| AIFF | PCM (16, 24 or 32-bit integer) | — |

Other platforms refuse every write. `FormatRegistry::write()` uses this
writer for `.m4a`, `.aac`, `.alac` and `.caf` when no installed optional
encoder claims the extension first, so an FDK AAC install keeps `.m4a` and
`.aac`. Through the registry, `.m4a` and `.aac` write AAC at the codec's
default bitrate, `.alac` writes 16-bit ALAC in M4A, and `.caf` writes 32-bit
float PCM. The file is encoded beside its destination and renamed into place
only on success, so a refused write leaves an existing file untouched; the
failing stage is logged. An AAC bitrate is rounded to the nearest one the
encoder accepts. No metadata or channel layout is written. Encoding allocates
and performs file I/O, so keep it off the audio callback.

### Sampler, looper, and analysis primitives

Reusable low-level pieces for building samplers, generated-audio freeze/loop workflows, waveform displays, and offline/background sample analysis. These are primitives, not a full sampler UI. Callback-safe operations are documented in `rt_safety_contract.hpp`; import/export, analysis, waveform thumbnail build, publication writes, and materialization stay off the audio callback.

`unison_voice_stack.hpp` adds the logical-note ownership layer above
`InstrumentVoiceAllocator`. It exclusively owns the allocator, preflights a
complete child stack, steals only complete oldest stacks, and requires exact
voice IDs when renderer tails finish recycled slots.

For a runnable integration of the asset, streaming, interpolation, starvation,
and synthetic-heritage primitives, see the
[PulpSampler example](../examples/pulp-sampler.md).
Start with the [sampler playback chooser](../guides/sampler-playback.md): the
sequential source, shared page service, and resident publication path have
different ownership and traversal contracts.

The Heritage Kit adds a character-processing and profile layer; it does not
replace the existing sampler foundation. Keep these boundaries when composing
the APIs:

| Existing surface | Relationship to Sample Heritage | Consolidation guidance |
|---|---|---|
| `SampleAsset`, resident publication, stream service, and voice readers | Own source storage, generations, page demand, and logical forward/reverse traversal | Reuse them unchanged; feed each voice's ordered samples into its prepared Heritage voice engine |
| `LoopPlaybackCursor`, `LoopReader`, and `LoopRenderer` | Own one-shot/loop regions, wraps, reverse traversal, and loop crossfades | They do not perform Heritage cyclic resynthesis. Resolve traversal first, then run live cyclic stretch in the per-voice character chain |
| `sample_interpolation.hpp` and sinc kernels | Reconstruct samples at playback-rate positions and protect high-rate playback | Heritage converter/hold blocks model the variable machine frame; Heritage reconstruction is the fixed per-voice frame after return conversion. They are complementary, not alternate names for playback interpolation |
| `sample_asset_io.hpp` and edit/bounce metadata | Import, export, and describe audio assets | Heritage JSON imports/exports profiles; record commit emits its own content-addressed audio/provenance envelope. Do not merge these formats |
| Onset, slice, key/tempo, transient, and loop-point analyzers | Derive content metadata and suggested regions | Analysis can inform authoring or zone selection but does not select or mutate Heritage blocks at runtime |
| `signal::OfflineStretch` and realtime pitch/time processors | Conventional high-quality tempo/pitch processing | Use these when transparency or ordinary tempo matching is the goal. Use Heritage fixed/adaptive cyclic stretch only when cyclic resynthesis is the intended character |

In short: consolidate on the existing storage, traversal, interpolation, and
analysis primitives; let Heritage own only its typed profile, per-voice/bus
character path, live cyclic stage, and offline record-commit transaction.

| Feature | Headers | Description |
|---------|---------|-------------|
| Stream handoff and rolling capture | `audio_stream_handoff.hpp`, `planar_audio_ring_buffer.hpp`, `rolling_audio_capture_buffer.hpp`, `realtime_sample_recorder.hpp` | Bridge generated/live/model audio into host-paced processing, keep bounded rolling history, freeze stable windows, and materialize captures off the audio thread |
| Armed take selection | `triggered_take.hpp` | Select pre-roll and take length from caller-provided onset and quiet decisions, then retain the selected range through rolling capture |
| Resident publication and shared paged storage | `published_sample_store.hpp`, `sample_slot_bank.hpp`, `sample_slot_materializer.hpp`, `sample_pool.hpp`, `sample_asset.hpp`, `sample_stream_window.hpp`, `sample_stream_scheduler.hpp`, `sample_stream_service.hpp`, `sample_stream_async_service.hpp`, `sample_stream_decode_pool.hpp`, `sample_memory_governor.hpp`, `sample_preload_contract.hpp`, `sample_stream_voice_reader.hpp`, `sample_stream_loop_voice_reader.hpp` | Publish resident generations or build immutable assets over a shared page cache; bounded commands, fixed-scratch decode, shared memory budgeting, and narrow or loop-aware voice readers keep the two ownership models explicit |
| Sample interpolation | `sample_interpolation.hpp`, `sample_sinc_kernel.hpp` | Share hold, nearest, linear, Hermite, Lagrange, and prepared ratio-tracking sinc footprints across resident and paged playback; build normalized immutable cutoff tables off the callback |
| Sampler octave mips | `sample_mip_builder.hpp`, `sample_mip_sidecar.hpp` | Build resident or persisted octave levels with the sampler decimator; authenticate source and payload identities, then publish sidecar manifests transactionally for strict runtime admission |
| Sample Heritage profiles and processing | `sample_heritage.hpp`, `sample_heritage_schema.hpp`, `sample_heritage_engine.hpp`, `sample_heritage_pitch.hpp`, `sample_heritage_live_cyclic.hpp`, `sample_heritage_bus_dsp.hpp`, `sample_heritage_record_commit.hpp`, `sample_heritage_src.hpp`, `sample_heritage_json.hpp`, `sample_heritage_runtime_state.hpp` | Define strict schema-v3 voice/bus/record-commit profiles; prepare per-voice variable machine-frame character and fixed-frame reconstruction/color, pitch families, converter/hold, live cyclic stretch, post-mix bus color, deterministic state, neutral offline cycle estimation, and content-addressed offline commits without claiming emulation of named hardware |
| Sequential streaming source | `streaming_sample_source.hpp`, `streaming_sample_source_file.hpp` | Play a preload head plus background-filled SPSC tail; WAV and uncompressed AIFF use immutable private mapped snapshots for ranged reads while fallback codec capability remains explicit |
| Stream starvation envelope | `sample_starvation_envelope.hpp` | Supply equal-power fade gains for valid low-water and recovered frames with explicit predicted, insufficient-lead, and emergency telemetry; source-position advancement remains voice-renderer policy |
| Looping and playback | `loop_types.hpp`, `loop_playback_cursor.hpp`, `sample_interpolation.hpp`, `loop_reader.hpp`, `loop_renderer.hpp`, `loop_point_analyzer.hpp`, `sample_voice_renderer.hpp`, `voice_sum_mixer.hpp` | Share `LoopRegion` traversal, cursor plans, prepared interpolation footprints, and tap mapping across resident and paged storage; `LoopRenderer` is the resident rich-loop orchestrator, while `SampleVoiceRenderer` remains a compatible pool/envelope/fade adapter |
| Mapping and instrument policy | `sample_zone_map.hpp`, `sample_key_map.hpp`, `instrument_runtime.hpp`, `instrument_voice_allocator.hpp`, `instrument_envelope.hpp`, `voice_modulation_buffer.hpp` | Represent key/velocity zones, chromatic/fixed-pitch/slice mappings, pool-backed trigger resolution, voice allocation, AHDSR envelopes, and per-voice modulation lanes without requiring products to adopt generic allocator or envelope policy |
| Editing, import/export, and bounce metadata | `sample_edit_document.hpp`, `sample_asset_io.hpp`, `wav_metadata.hpp` | Track non-destructive edit intent, import/export policy, drop classification, and WAV metadata/interchange outside realtime paths |
| Onset, slice, key/tempo, and transient analysis | `onset_detector.hpp`, `slice_point_analyzer.hpp`, `slice_map.hpp`, `sample_key_map.hpp`, `analyzer_provider.hpp`, `built_in_key_tempo_analyzer.hpp`, `built_in_transient_classifier.hpp` | Provide package-free fallback analysis, timeline or strongest-confidence slice selection, near-zero or sign-transition snapping, shared note mapping, and neutral provider/provenance metadata |
| Time/pitch extension point | `analyzer_provider.hpp`, `signalsmith_time_pitch_processor.hpp` | Optional package-backed time-stretch/pitch-shift processor contract; availability and licensing stay explicit |
| Waveform summaries and render backends | `waveform_overview.hpp`, `waveform_gpu_primitives.hpp`, `waveform_gpu_render_controller.hpp`, `waveform_headless_render_backend.hpp` | Build/cache serialized CPU waveform summaries, plan generation-keyed static layer uploads, exercise backend resource lifecycle in CPU/headless paths, and keep future GPU-assisted analysis/rendering off live audio-thread waits |
| Realtime contract labels | `rt_safety_contract.hpp` | Machine-checkable sampler/looper RT-safety labels for representative hot paths and off-thread helpers |

### Other audio features

| Feature | Header | Description |
|---------|--------|-------------|
| Buffering Reader | `buffering_reader.hpp` | Ring buffer with background read thread for streaming |
| Channel Sets | `channel_set.hpp` | `ChannelSet::surround_5_1()`, mono through 7.1.4 Atmos |
| Load Measurer | `load_measurer.hpp` | Track CPU usage of your audio callback; `evaluate_audio_runtime_overload()` classifies process-load/xrun telemetry into nominal, watch, overloaded, or critical validation states with explicit shed/bypass guidance |
| Memory-Mapped Reader | `mmap_reader.hpp` | Zero-copy access for large sample libraries |
| Offline Processor | `offline_processor.hpp` | `offline_process(input, callback, 512)` for simple batch render; `offline_render(input, callback, options)` for deterministic block schedules, absolute sample positions, transport timeline, state generation, render-speed hints, render seeds, and explicit tail policy; `offline_render_stems()` extracts named channel groups; `compare_offline_render_audio()` reports golden/null residuals; `create_offline_render_manifest()` records artifact hashes, render-plan hashes, chunk boundaries, staged resource hashes, and cache-reuse metadata for reproducible offline/distributed renders; `evaluate_offline_render_compute_policy()` keeps GPU-assisted analysis out of live audio-thread scopes and makes CPU fallback explicit |
| Subsection Reader | `subsection_reader.hpp` | Read frame range without copying — `reader.sample(ch, frame)` |
| System Volume | `system_volume.hpp` | `get_system_volume()` / `set_system_volume(0.8f)` |

Offline render manifests intentionally separate artifact identity from render
plan identity. Equivalent renders with different chunk schedules can have the
same `audio_sha256` and a zero residual while still carrying different
`render_plan_sha256` values and chunk metadata for distributed reproduction.

---

## music

Dependency-light 12-tone equal-temperament theory values for sharing musical
intent across audio, MIDI, timeline, and product code. The module does not own a
clock, sequencer, transform chain, event ledger, or tuning system.

**Link:** `pulp::music` · **Include prefix:** `<pulp/music/...>`

`PitchClassSet` is an arbitrary checked 12-bit set. `Scale` adds a root and
supports degree lookup, signed octave-spanning degrees, transposition, and mode
rotation. `NamedScale` retains the existing ten Pulp signal selector values and
appends the scale set currently needed by Forge. The explicit
`kPulpSignalScales`, `kForgeRuntimeScales`, and `kForgePrimitiveScales` tables
carry each existing stored index and spelling; consumers should map through the
matching table rather than cast between product enums.

Pulp's existing signal harmonizer scale table and Timeline chord/scale wire
codec delegate through these compatibility maps. Their public enum ordinals and
stored names remain unchanged while the interval and identity data has one
owner.

`ChordFormula` accepts fixed-capacity ascending semitone formulas. Its
`with_extension()`, `with_suspension()`, and `with_alteration()` transforms add
the common ninth/eleventh/thirteenth vocabulary without allocating or changing
the stored identities of named formulas. `kPulpTimelineChordQualities` and
`kForgeChordQualities` map the two existing stored identities onto the shared
named qualities. `Chord::construct()` builds bounded MIDI pitches and
deterministic inversions, failing when a root, inversion, formula, or resulting
pitch is outside its legal domain.

Pitch spelling is policy-driven: callers select `prefer_sharps`,
`prefer_flats`, or deterministic `minimize_accidentals`. `spell_chord()` keeps
the formula's diatonic letter roles, so a C-sharp major third is E-sharp while
the same pitch-class root under the flat policy is spelled D-flat/F/A-flat.
`minimize_accidentals` chooses a natural spelling when one exists and resolves
equal-cost single-accidental ties toward sharps; it is deterministic rather
than key-signature contextual.

`voice_chord()` applies closed, open, drop-2, drop-3, or spread constraints and
fits the result into an explicit MIDI range. It returns no value when the
spacing or range is impossible. `minimum_motion_voice_leading()` searches the
bounded MIDI domain across every assignment of the formula's fixed tone multiset,
including compound and duplicated pitch classes, for the global minimum summed
motion without voice crossing. Equal-cost answers use ascending pitch order as
the stable tie-break.

`diatonic_chord()` constructs scale-degree third stacks directly from an
arbitrary `Scale`. `recognize_chord()` ranks every stable named quality and root
by missing and extra pitch classes. `best_equivalent_count()` and `ambiguous()`
make symmetric or otherwise tied analyses explicit instead of selecting one
silently; MIDI-note input additionally reports a recognized inversion when the
bass identifies exactly one formula degree. `inversion_match_count` and
`inversion_match_mask` expose duplicate-degree matches; `inversion` remains
empty when a pitch-class bass cannot distinguish them. This inversion evidence
participates in ranking and best-equivalence grouping. The candidate catalog is
deliberately the 12 stable named qualities. Extended or altered input is ranked
against that catalog by its missing and extra tones; recognition does not invent
an extension identity.

The music APIs are pure and deterministic and own no mutable processing state,
so they have no `prepare()` or `reset()` lifecycle. Pitch-class and scale
operations, formula transforms, chord construction and spelling, and diatonic
construction are fixed-capacity, allocation-free, bounded value operations that
may be used on a real-time path. `voice_chord()`,
`minimum_motion_voice_leading()`, and `recognize_chord()` are control/offline
algorithms, not audio-callback operations: they perform bounded searches or
candidate ranking and use comparatively large temporary result/work tables.

```cpp
#include <pulp/music/music.hpp>

using namespace pulp::music;
const auto scale = Scale::named(PitchClass::d, NamedScale::dorian);
const auto base = ChordFormula::for_quality(ChordQuality::minor7);
const auto formula = base->with_extension(ChordExtension::ninth);
const auto first_inversion = Chord::construct(62, *formula, 1);
const auto spelling = spell_chord(*first_inversion, AccidentalPolicy::prefer_flats);

VoicingConstraints constraints;
constraints.mode = VoicingMode::drop2;
constraints.range = {48, 84};
const auto voiced = voice_chord(62, *formula, constraints);
const auto analyses = recognize_chord(first_inversion->pitch_classes());
```

The named collection is a 12-TET compatibility vocabulary, not a claim of
microtonal support. More tuning systems belong in the provider-neutral MIDI
tuning APIs rather than in this representation.

### Generative pattern kernels

`BinaryPattern<MaxSteps>` defaults to a 64-step capacity and reports overflow
instead of truncating. The following operations are bounded, `constexpr`, and
allocation-free during evaluation:

- `euclidean_pattern()` returns a deterministic onset-first canonical rotation,
  accepts a signed rotation, and rejects zero steps, excess pulses, and capacity
  overflow. Positive rotation delays onsets and negative rotation advances them;
  for example, E(3,8) changes from `10010010` to `01001001` at rotation `+1`
  and `00100101` at rotation `-1`. A silent zero-pulse pattern is valid.
  `EuclideanPatternRecipe` gives integrations a versioned named-field contract
  for steps, pulses, and rotation without treating the C++ object bytes as a
  wire format. Conventional E-notation orders arguments `(pulses, steps)`.
- `PatternWalker` supports forward, reverse, ping-pong, and random
  traversal. `reset()` restores index zero for forward/ping-pong and the final
  index for reverse. Random traversal consumes a caller-supplied deterministic
  random word and has no internal stream to rewind; calling `next()` without a
  word in random mode fails explicitly.
- `PreparedMarkovModel<MaxStates>` defaults to 16 states. `prepare()` consumes a
  row-major table of unsigned integer weights on the control thread and rejects
  empty, oversized, malformed, or zero-total rows. Its fixed state capacity and
  32-bit weights make the 64-bit cumulative row total non-overflowing. `next()`
  is a const bounded lookup from a caller-supplied random word, with no
  allocation or failure except an invalid state.
- `cellular_evolve()` applies an elementary 8-bit cellular rule with explicit
  wrapping or fixed-off edges.
- `looping_shift_register()` rotates the last bit to the first and optionally
  flips the copied bit using an integer numerator/denominator mutation chance.
  Mutation consumes a caller-supplied random word. Empty input and invalid
  probabilities fail without changing the input.
- `derive_rhythm_relationship()` creates one lane from another using
  coincident, complementary, or independent candidates. Wrap and proportional
  length mapping, signed target-grid phase, source-collision filtering, and
  exact-onset density are explicit policies. Exact-density selection is a pure
  coordinate-keyed decision over seed, cycle, lane, and step, so evaluation
  order cannot change the result.

### Fixed-capacity pattern development

`pattern_development.hpp` adds a pure record-development layer above the binary
pattern kernels. `DevelopmentPattern<MaxEvents>` defaults to 64 events, keeps
records in canonical onset order, and requires unique nonzero `PatternEventId`
values and unique exact-tick onsets. Each record names an `anchor`, `primary`,
`ornament`, or `fill` role and an integer `0..1000` accent.

- `make_pattern_event_id()` derives a stable nonzero ID from a seed and
  `RandomCoordinate`.
- `pattern_set()` provides onset union, intersection, difference, and symmetric
  difference. Conflicting records at one union onset and capacity overflow fail
  without returning a partial pattern.
- `select_pattern_density()` returns exactly the requested event count, rejects
  a target below the anchor count, and ranks other events by their complete
  musical coordinate. Counts are nested: a selection of `k` is always a subset
  of the same recipe at `k+1`.
- `apply_regional_fill()` changes only a half-open tick region. Events outside
  it are retained exactly, anchors inside it are mandatory, and base plus fill
  candidates use the same exact nested density rule.
- `morph_patterns()` accepts an integer amount from 0 through 1000. The
  endpoints return A and B exactly. Shared event IDs interpolate exact integer
  ticks and accents; unique records disappear or appear at stable
  coordinate-keyed thresholds.

These operations are bounded, allocation-free, `constexpr`, `noexcept`, and
compatible with `-fno-exceptions`. They do not schedule events, own notes,
advance a clock, capture live input, quantize, humanize, or retime audio.

Random words are mapped to bounded choices with full-domain multiply-high
reduction rather than remainder reduction.

Construction and transformation results carry explicit errors rather than
silently truncating or repairing invalid input. None of these APIs owns
mutable randomness, transport, event ordering, a transform chain, or a callback
accumulator. APIs that consume random words take them from the caller;
relationship density instead names its complete stateless draw coordinate, so
callback partition never enters these kernels.

The theory surface does not provide pitch spelling, chord recognition, voicing
constraints, or minimum-motion voice leading; those are not implied
capabilities of `ChordFormula`.

---

## midi

MIDI I/O, file handling, MIDI 2.0 support, and provider-neutral note tuning.

**Link:** `pulp::midi` · **Include prefix:** `<pulp/midi/...>`

### MIDI message sequence — editing and offline processing

```cpp
#include <pulp/midi/midi_message_sequence.hpp>

MidiMessageSequence seq;
seq.add_note_on(0.0, 0, 60, 100);   // C4 at time 0
seq.add_note_off(0.5, 0, 60);       // Release after 0.5s
seq.add_cc(0.25, 0, 1, 64);         // Modulation at 0.25s

auto events = seq.events_in_range(0.0, 1.0);  // All events in first second
auto off = seq.find_note_off(0);               // Find matching note-off
```

### MIDI CI — Device discovery and profiles

```cpp
#include <pulp/midi/midi_ci.hpp>

CiDiscovery ci;
ci.on_device_discovered = [](const CiDeviceInfo& device) {
    log("Found: MUID=" + std::to_string(device.muid.value));
};

auto inquiry = ci.create_discovery_inquiry();
send_sysex(inquiry);  // Send over MIDI port
```

### Other MIDI features

| Feature | Header | Description |
|---------|--------|-------------|
| Buffer | `midi_buffer.hpp` | Timestamped event buffer for `process()` callbacks |
| Device I/O | platform/ | CoreMIDI (macOS/iOS), WinMIDI (Windows), ALSA (Linux); Web MIDI scaffold is not wired into the shipped WASM build |
| Files | `midi_file.hpp` | Read/write Standard MIDI Files |
| Messages | via CHOC | `ShortMessage::noteOn(0, 60, 100)` |
| Raw SysEx dumps | `sysex_dump.hpp` | Validate strict binary dumps under file, frame and count limits, then visit borrowed frame bytes and zero-based source offsets |
| Parameter writes | `parameter_write.hpp` | Encode a checked MIDI 1.0 RPN or NRPN write as three or four ordered Control Change messages, with exact 7-bit or 14-bit data |
| Held-note transpose | `held_pitch_transpose.hpp` | Change the shift for new MIDI 1.0 notes while releasing each held note at the pitch it sounded |
| Tuning | `tuning.hpp`, `mts_esp_tuning.hpp`, `scala_tuning.hpp` | Provider-neutral note-to-frequency API with 12-TET default, optional MTS-ESP session/SysEx provider, and optional Scala SCL/KBM local-file provider |
| UMP | `ump.hpp` | MIDI 2.0 Universal MIDI Packets, MPE zones |
| MPE | `mpe_voice_tracker.hpp`, `mpe_buffer.hpp`, `mpe_synth_voice.hpp` | Per-note pitch bend / pressure / timbre tracking, opt-in sidecar buffer, and voice/allocator helpers. See [docs/guides/mpe.md](../guides/mpe.md) |
| Utility kernels | `utility_kernels.hpp` umbrella; `routing_utility_kernels.hpp`, `note_utility_kernels.hpp`, `controller_utility_kernels.hpp` | Fixed-capacity channel routing, note-range filtering, keyboard splitting, balanced note-length shaping, low/high/last monophonic priority with legato/glide state, CC mapping/smoothing, and scale-aware MPE bend/glide |

The kernels in `utility_kernels.hpp` publish a `MidiUtilityContract` describing maximum event
amplification, fixed state capacity, overflow behavior, same-sample ordering,
and transport requirements. Stateful note kernels retain release debt when an
output buffer fills: stop, seek, loop, reset, and spec replacement call
`flush()`/`reset()` until `complete` is true, so capacity pressure cannot strand
a downstream note. Routing-kernel `flush()` and output-bearing `replace_spec()`
close downstream notes while retaining enough input ownership to consume their
later physical releases; `reset()` closes the notes and then discards that input
ownership for a lifecycle boundary that also resets the source stream. Scheduling
accepts `timebase::SamplePosition`; the kernels do not own or advance another
clock. Realtime calls require output buffers that
were reserved for the contract's worst case and pinned with
`set_realtime_capacity_limit(true)`; an unpinned output is rejected instead of
silently allocating in `add()` or stable `sort()`. Inputs and outputs must be
distinct buffers (as must both split outputs), including their attached UMP
storage; aliased calls are rejected before any block is cleared.
Channel routing, note-range filtering, and keyboard splitting apply the same
channel/note decisions to native MIDI 1.0 and MIDI 2.0 UMP channel-voice
packets. Note-addressed expression (poly pressure plus MIDI 2 per-note
controllers, bend, and management) follows the addressed note through a range
or split. A split duplicates channel-wide voice messages onto both configured
output channels. Other UMP message types and SysEx retain their exact payloads.

`HeldPitchTranspose` appends to the caller's MIDI 1.0 output and keeps a
bounded record of each attack. Reserve and limit the output buffer before
realtime processing. Shift changes apply to subsequent attacks. Releases
keep their original status and velocity and use the stored pitch. If the
output fills, call `process()` on the next block to retry owned releases at
offset zero. Choose clamp or drop for keys shifted outside 0–127. The caller
handles SysEx and UMP sidecars. All Sound Off and All Notes Off end ownership
for their channel. If refused, they retry before individual releases and
new attacks. Call `queue_releases()` on an in-place host reset and `reset()`
after downstream silence or teardown. A host reset consumes late releases
for retired input keys until each key next receives an attack.

`audio/midi_voice_modulation_adapter.hpp` projects a caller-selected voice slot's
note/MPE state into the existing `VoiceModulationBuffer`. Voice ownership stays
with the instrument's allocator, preserving the MIDI-to-audio dependency
direction and avoiding a second voice-allocation policy. Expression and release
updates must carry a nonzero `note_id`: event releases match channel, note, and
generation, while index-based releases match the generation explicitly. A stale
generation therefore cannot mutate or release a reused voice slot. The tracker
uses the 64-bit `MpeNoteGeneration` type, never recycles a generation across
`reset()`, and fails closed after issuing its final nonzero value: further
note-ons are consumed but create no voice or callback. Check
`note_generation_exhausted()` and `refused_note_on_count()` to surface that
terminal condition. `flush()` and
`reset()` are the deliberate identity-free lifecycle clears. Destinations are
preflighted for four lanes and the complete frame capacity before any lane is
written.

### MIDI effects

Pulp's format layer hosts MIDI-only processors. The SDK supplies the bounded
utility kernels above, while Forge supplies a bounded,
hot-swappable ordered transform chain with 20 transforms, fixed host macros,
pattern/chord data, note-balance enforcement, and realtime-safe publication.
See the [MIDI FX guide](../guides/midi-fx.md) for the complete transform
parameter reference, structured authoring schema, cookbook, C++ method API, and
host-validation contract.

---

## signal

Real-time-safe DSP processors, generators, analysis helpers, and composition
primitives. Process methods operate on single samples or buffers and are safe
for the audio thread after the helper's documented
construction/configuration/`prepare()` step. Setup methods that allocate
storage must run off the audio thread.

**Link:** `pulp::signal` · **Include prefix:** `<pulp/signal/...>`

`TiltEqT` provides fixed-state, pivot-normalized tonal slope in signed
dB/octave with exact neutral bypass, transactional retuning, and no audio-thread
allocation. Its full lifecycle and response-inspection surface is listed in the
[advanced DSP API](advanced-dsp-api.md#tilteqtsampletype-channels).

### Spectral cross-synthesis

`SpectralCrossSynthesisT` is a prepared, frame-domain source-filter
cross-synthesizer. It estimates the carrier and modulator log-magnitude
envelopes with the shared `CepstralEnvelopeAnalyzerT`, then preserves the
carrier residual and phase while transferring the modulator envelope:

`log |wet[k]| = log |carrier[k]| + amount * (E_mod[k] - E_carrier[k])`.

This differs from `SpectralMorphT`, which interpolates raw magnitudes and
phases. `lifter_order` bounds envelope detail, true-envelope refinement is
bounded at prepare time, and `envelope_smoothing_frames` applies a deterministic
frame-rate EMA to both envelopes. `mix` blends dry and wet linear magnitudes.
Optional `match_carrier_rms` normalization matches per-channel RMS over the
one-sided bins after envelope transfer and before mixing.

Call `prepare()` off the audio thread; processing allocates nothing afterward.
`set_config()` and rejected re-prepare calls are transactional. `reset()` clears
only temporal envelope history. Non-finite magnitudes enter analysis at the
configured floor, non-finite carrier bins render silence, carrier phase is
preserved, and DC/Nyquist are always real. The processor itself adds no latency
or tail: analysis/synthesis buffering and its latency belong to the surrounding
`SpectralFrameEngineT` instances used to produce the two coherent input frames
and synthesize the result.

```cpp
#include <pulp/signal/spectral_cross_synthesis.hpp>

SpectralCrossSynthesis cross;
cross.prepare({.channels = 2, .fft_size = 2048, .lifter_order = 128});
cross.set_config({.amount = 1.0f, .mix = 0.75f,
                  .envelope_smoothing_frames = 4});
cross.process(carrier_frames, modulator_frames, output_frames, 2, 1025);
```

For synthesized percussion, including the complete voice API, recipes,
provenance, and Forge bake-layer controls, see
[Percussion synthesis](percussion-synthesis.md).

### Using a processor

Every processor follows the same pattern: configure, set sample rate, process.

```cpp
#include <pulp/signal/compressor.hpp>

Compressor comp;
comp.set_params({.threshold_db = -20, .ratio = 4, .attack_ms = 5, .release_ms = 100});
comp.set_sample_rate(48000);

for (int i = 0; i < num_samples; ++i)
    buffer[i] = comp.process(buffer[i]);
```

### Advanced DSP guides

The advanced processors are documented by authoring responsibility. Each guide
includes selection advice, lifecycle and real-time boundaries, and a focused
composition example. The [advanced DSP API](advanced-dsp-api.md) is the
exhaustive public-method inventory across these families.

| Guide | Algorithms covered |
|---|---|
| [Dynamics processors](../guides/dsp-dynamics.md) | Feedforward, VCA, diode-bridge, and FET compressors |
| [Nonlinear and tone processors](../guides/dsp-nonlinear-tone.md) | Saturation, circuit clippers, fuzz, tape, and speaker modeling |
| [Modulation effects](../guides/dsp-modulation-effects.md) | Phaser, three vibrato mechanisms, chorus, flanger, SSB shifting, rotary, and scanner |
| [Pitch, time, and granular](../guides/dsp-pitch-time-granular.md) | Pitch shifting, YIN tracking, harmony, cyclic stretch, and granular clouds |
| [Synthesis and sequencing](../guides/dsp-synthesis-sequencing.md) | Additive synthesis, vocoding, stage/grid/rungler sequencing, scale quantization, and gate utilities |
| [Nonlinear space and convolution](../guides/dsp-space-convolution.md) | Gated/reverse ambience and zero-latency multilevel convolution |

### Applying a mono processor to stereo

```cpp
#include <pulp/signal/processor_duplicator.hpp>

ProcessorDuplicator<Compressor> stereo_comp;
stereo_comp.prepare(2, 48000);
stereo_comp.for_each([](Compressor& c) { c.set_params({...}); });
stereo_comp.process(channels, 2, num_samples);
```

### Dry/wet mixing with latency compensation

```cpp
#include <pulp/signal/dry_wet_mixer.hpp>

DryWetMixer mixer;
mixer.set_mix(0.7f);                    // 70% wet
mixer.set_curve(MixCurve::EqualPower);  // Constant-power crossfade
mixer.set_wet_latency(512);             // Compensate 512 samples of plugin latency
mixer.prepare(2, 1024);

mixer.push_dry(input_channels, 2, num_frames);
// ... run your effect on the wet path ...
mixer.mix_wet(output_channels, 2, num_frames);
```

### Routing and parallel-path alignment

The signal module owns shared routing math so fixed-topology processors and
runtime graphs use the same gain and latency contracts:

| Primitive | Header | Contract |
|---|---|---|
| Orthonormal mid/side | `mid_side.hpp` | Self-inverse, mono-compatible, energy-preserving stereo transform plus mono-safe width |
| Signed audio matrix | `audio_matrix_mixer.hpp` | Fixed 16×16 default capacity, sample-continuous cell automation, explicit raw or peak-normalized headroom |
| N-way crossfade | `nway_crossfade.hpp` | Adjacent-path cosine/sine weights with unit summed power |
| Click-free path switcher | `path_switcher.hpp` | Fixed-capacity, retargetable smoothstep transitions with block-split deterministic weights |
| Path latency aligner | `path_latency_aligner.hpp` | Prepared N-path/channel delay storage with maximum-path latency reporting and impulse-exact alignment |

All process paths are allocation-free after preparation. The matrix copies its
inputs to bounded scratch and therefore supports input/output aliasing. The path
switcher requires disjoint mono source/destination buffers. The latency aligner
supports only exact corresponding in-place pairs, not partial or cross-path
aliases. Overlap checks cover the full processed byte ranges. Latency-set
changes clear alignment history; matrix and switch automation preserve their
sample trajectory across host block boundaries.

### Convolution — load an impulse response

`PartitionedConvolver` is partitioned for one fixed block size, and `process()`
must be handed exactly that many samples. `load_ir()` rounds its `block_size`
argument **up to the next power of two** (its FFT is radix-2), so the size you
must feed is `conv.block_size()` — not necessarily the value you passed in.

```cpp
#include <pulp/signal/convolver.hpp>

PartitionedConvolver conv;
conv.load_ir(impulse_response.data(), ir_length, block_size);  // may round up

// In your process callback — num_samples MUST equal conv.block_size():
conv.process(input, output, conv.block_size());
```

If your host delivers blocks of any other size (variable blocks, or a size that
is not a power of two), re-block the audio into `conv.block_size()` chunks
yourself and report the added delay from `Processor::latency_samples()`.

A loaded convolver handed the wrong block size **fails closed**: it emits
silence and increments `conv.block_size_violations()`. It deliberately does not
pass the input through, because a pass-through is audibly indistinguishable from
a working convolution and would hide the bug. Assert
`conv.block_size_violations() == 0` in your tests.

When the IR is fixed for a whole preparation, `FixedIrConvolver` runs whichever
engine is cheaper for that IR length and block size: a vectorized direct FIR or
the same partitioned FFT. It chooses once in `load_ir()`, never on the audio
thread, and keeps the same zero latency and fail-closed contract. The FFT
engine still needs exactly `block_size()` frames per call; the direct engine
takes any count up to `block_size()`, so a host with a non-power-of-two or
varying callback works without re-blocking. It has no live IR swap; use `PartitionedConvolver` for that, and
`ZeroLatencyConvolver` or `NonUniformPartitionedConvolver` for long IRs at small
callbacks.

```cpp
#include <pulp/signal/fixed_ir_convolver.hpp>

FixedIrConvolver fixed;
fixed.load_ir(impulse_response.data(), ir_length, block_size);  // picks the engine
fixed.process(input, output, fixed.block_size());
// fixed.backend(): direct_fir, partitioned_fft, or none when no IR is loaded.
```

The choice comes from `FixedIrConvolver::choose_backend()`, a pure function
measured in single precision on Apple Silicon Macs with the Accelerate backend;
other targets, and `FixedIrConvolver64`, keep the FFT engine until they have
their own measurements. Pass a
`ConvolutionBackend` as the fourth `load_ir()` argument to pin an engine you
have measured on your target.

### Available processors

#### Filters

| Processor | Header | Description |
|-----------|--------|-------------|
| Biquad | `biquad.hpp` | Second-order IIR filter — low/high/band-pass, notch, shelf, peaking EQ |
| Formant Filter Bank | `formant_filter_bank.hpp` | Fixed-capacity parallel resonant-peak filter with validated ordered recipes, A/E/I/O/U morphing, click-safe whole-bank retunes, normalized headroom, and zero latency |
| Filter Morph | `filter_morph.hpp` | Stable parallel morph between validated second-order filter endpoints |
| Six-band EQ | `six_band_eq.hpp` | Allocation-free low-shelf/four-peak/high-shelf cascade with optional stable cascade crossfades and endpoint response inspection |
| SOS Cascade | `sos_cascade.hpp` | Fixed-capacity transactional runtime executor for stable normalized biquad cascades |
| Graphic EQ | `graphic_eq.hpp` | Fixed-capacity configurable peaking-band cascade with transactional retune and exact endpoint response |
| Filter Design | `filter_design.hpp` | Generate Butterworth and Chebyshev coefficient sets for arbitrary order |
| FIR | `fir_filter.hpp` | Finite impulse response filter with arbitrary tap count for linear-phase EQ |
| [FIR Design](fir-design.md) | `fir_design.hpp` | Bounded weighted sampled-target Type I-IV linear-phase FIR design with rank, conditioning, and measured-error reporting, plus causal minimum-phase reconstruction |
| [Analog VCF](../guides/analog-vcf.md) | `analog_vcf.hpp` / `ota_cascade_filter.hpp` | Four measured Juno, Jupiter-8, Prophet-5, and Minimoog panel voicings over a shared zero-delay nonlinear four-pole cascade |
| Ladder | `ladder_filter.hpp` | Four-pole nonlinear resonant ladder filter; the per-stage saturator is a `LadderSaturation` choice (`exact` `std::tanh`, default `accurate` `FastMath::tanh_accurate`, or `realtime_efficient` `FastMath::tanh_minimax`) |
| Ladder Bank | `ladder_bank.hpp` | `LadderBankT<T, Voices>`: a fixed number of independent ladder voices advanced in lockstep as SIMD lanes (`process()` one sample, `process_voices()` a block; one sample rate for all voices), each bit-identical to a `LadderFilterT` with the default saturator |
| Linkwitz-Riley | `linkwitz_riley.hpp` | Phase-aligned crossover filter for splitting audio into frequency bands |
| State Variable (TPT) | `svf.hpp` / `tpt_filter.hpp` | Topology-preserving transform filter — simultaneous LP/HP/BP/notch outputs |
| SVF Bank | `svf_bank.hpp` | `SvfBankT<T, Voices>`: a fixed number of independent SVF voices, each with its own mode, advanced in lockstep (`process()` one sample, `process_voices()` a block); each voice is bit-identical to `SvfT::process(sample)`. Coefficients come from the pure `SvfT::design()` |

#### Effects

| Processor | Header | Description |
|-----------|--------|-------------|
| Character Delay | `character_delay.hpp` | Wet-only stereo delay with clean, vintage-digital, tape, BBD, and diffusion feedback-loop characters — see the [dedicated guide](../guides/character-delay.md) |
| Chorus | `chorus.hpp` | Modulated delay for stereo widening and detuning effects |
| Convolver | `convolver.hpp` | Partitioned frequency-domain convolution for reverb impulse responses |
| Fixed-IR Convolver | `fixed_ir_convolver.hpp` | Zero-latency fixed-IR convolution that picks direct FIR or partitioned FFT per IR length and block size |
| Delay Line | `delay_line.hpp` | Sample-accurate delay with linear, cubic, or sinc interpolation |
| Diffusion Network | `diffusion_network.hpp` | Fixed-capacity wet-only true-stereo Schroeder cascade with transactional configuration, deterministic decorrelation, and an energy-preserving width matrix |
| [Fractional Delay](fractional-delay.md) | `fractional_delay.hpp` | Prepared Thiran-1/Lagrange delay lines plus bounded shared history with stateless multitap Lagrange-3/5 heads, explicit causal ranges, and typed fault recovery |
| Tempo Delay Wrapper | `tempo_delay_wrapper.hpp` | Prepared wet-only stereo tempo delay with owned fractional history, bounded feedback/crossfeed, transactional BeatDivision targets, and fixed-read-head retiming |
| [Reverse Buffer](reverse-buffer.md) | `reverse_buffer.hpp` | Prepared fixed-capacity streaming window reversal with transactional configuration, explicit raw or raised-cosine boundaries, hard-bypass state, startup latency, and finite tail |
| [Early Reflections](early-reflections.md) | `early_reflections.hpp` | Fixed-capacity true-stereo caller-authored taps with fractional timing, equal-power pan/width routing, transactional publication, and explicit peak-normalized or raw headroom |
| Beat Repeat Kernel | `beat_repeat_kernel.hpp` | Zero-latency tempo-map-quantized capture of exact recent dry history with bounded repeat, gate, forward/reverse/alternate playback, direct `trigger`/`stop`/`seek` gesture controls, and click-safe transitions. Pitch is not included: it remains gated on an interpolated immutable-span reader that does not duplicate the capture buffer. |
| Waveguide primitives | `waveguide_line.hpp`, `waveguide_reflection_filter.hpp`, `waveguide_junction.hpp` | Prepared bidirectional double-precision passive-interpolated delay rails with bounded retuning, passive one-pole reflection boundaries, and lossless fixed-capacity scattering junctions; these are composable building blocks, not a complete instrument loop. |
| Reed exciter | `waveguide_reed_exciter.hpp` | Bounded, allocation-free single-reed valve primitive for waveguide compositions; finite positive bore impedance is not model-capped, and the signed reverse-flow law means zero mouth pressure is not a passive closed termination. It does not own oversampling or the recursive loop. |
| Comb Filter | `comb_filter.hpp` | Fixed-capacity feedforward, stable feedback, and Schroeder allpass combs with transactional configuration, exact integer delays, response inspection, and typed fault recovery |
| Dither Quantizer | `dither.hpp` | Deterministic TPDF dither with opt-in bounded first- or second-order error-feedback noise shaping; zero latency and allocation-free |
| Lo-Fi Chain | `lofi_chain.hpp` | Bit-depth reduction, sample-and-hold rate reduction, and dead-zone saturation; dither/noise shaping are opt-in so the legacy default remains exact |
| Oversampling | `oversampling.hpp` | 2x/4x/8x/16x realtime up/downsampling; minimum-phase IIR and 96/140 dB-prototype linear-phase FIR tiers with exact latency reporting |
| Phaser | `phaser.hpp` | All-pass filter chain with LFO modulation for sweeping comb effects |
| FDN Reverb | [`fdn_reverb.hpp`](../guides/fdn-reverb.md) | 16-line feedback delay network with a selectable internal tank sample rate (16-96 kHz), Jot decay law, granular shimmer, and a provably bounded loop gain; wet-only. Processes a 32-sample control period at a time with vectorized cross-line stages; `set_tier(fdn::Tier::classic)` swaps in the classic tier behind the same controls |
| Classic Reverb | [`classic_reverb.hpp`](../guides/fdn-reverb.md#tiers) | Parallel lowpass-feedback combs into series allpasses at the host rate, driven by the FDN reverb's `fdn::Param` controls (decay as T60, size, predelay, high damping, diffusion, width); wet-only, zero latency, block-processed |
| Reverb | `reverb.hpp` | Algorithmic stereo reverb with room size, damping, and width controls |
| Transfer Curve | `transfer_curve.hpp` | Fixed-capacity arbitrary piecewise transfer curve using shared modulation shapes and transactional RT publication |
| Waveshaper | `waveshaper.hpp` | Static nonlinear distortion with five built-in curve formulas |

#### Dynamics

| Processor | Header | Description |
|-----------|--------|-------------|
| Envelope Follower | `dynamics_contract.hpp` | Exact peak/RMS envelope timing, stereo detector linking, and canonical gain-reduction telemetry; `BallisticsFilter` retains its legacy nominal timing for render compatibility |
| Transient Designer | `transient_designer.hpp` | Zero-latency fast/slow-envelope shaper with independent attack and sustain gain; positive values enhance and negative values attenuate |
| Dynamic EQ Band | `dynamic_eq.hpp` | Zero-latency internally keyed band with threshold activity, signed boost/cut range, detector telemetry, and fixed-state RT processing |
| Compressor | `compressor.hpp` | Soft-knee downward compressor with threshold, ratio, attack, release |
| True-peak limiter | `true_peak_limiter.hpp` | Stereo look-ahead limiter with 8x intersample detection, a fixed 64-sample gain-scheduling horizon plus optional user lookahead, explicit channel linking, latency, tail, and gain-reduction telemetry; larger channel capacities require an explicit template specialization |
| DryWetMixer | `dry_wet_mixer.hpp` | Parallel mix with latency compensation — equal-power or linear crossfade |
| Parallel Dynamics Mixer | `parallel_dynamics.hpp` | Transactional true-stereo dry/processed-wet blend with explicit latency and tail propagation |
| Gain | `gain.hpp` | Scalar gain stage; pair with `smoothed_value.hpp`, `log_ramped_value.hpp`, or audio `apply_gain_ramp()` when transitions need de-clicking |
| Noise Gate | `noise_gate.hpp` | Silence signals below threshold with hysteresis to avoid chatter |

#### Generators and analysis

| Processor | Header | Description |
|-----------|--------|-------------|
| ADSR | `adsr.hpp` | Attack-decay-sustain-release envelope generator for amplitude or filter modulation |
| FFT | `fft.hpp` | Fast Fourier Transform — float transforms use vDSP on Apple and muFFT elsewhere; double precision and transforms under 16 points use a built-in radix-2 |
| Multi-Channel Meter | `multi_channel_meter.hpp` | Sample peak, RMS, stereo correlation, and channel-based BS.1770-5 K-weighted momentary, gated integrated, EBU short-term, and loudness-range readings; not true-peak or a complete EBU Mode meter. Measures a block at a time with vector reductions; `MeterFeatures` leaves out correlation and loudness when nothing reads them |
| Oscillator | `oscillator.hpp` | Legacy polyBLEP oscillator with sine, saw, square, triangle waveforms (float phase, integrated triangle) |
| Oscillator suite (`osc/`) | `osc/va.hpp`, `osc/vco.hpp`, `osc/dco.hpp`, `osc/wt.hpp`, `osc/wt_lofi.hpp`, `osc/minblep.hpp` | Newer VA/VCO/DCO/wavetable family plus shared phase, polynomial BLEP/BLAMP, and fixed-capacity causal minBLEP primitives — see the [oscillators guide](../guides/oscillators.md) |
| Velvet Noise Grid | `velvet_noise.hpp` | Coordinate-keyed jitter/sign draws for sparse velvet-noise tap grids; full and incremental builders produce identical draws |
| Spectrogram | `spectrogram.hpp` | Rolling time-frequency analysis for visual display of spectral content |
| STFT | `stft.hpp` | Short-time Fourier Transform for visualization (analysis-only; for processing use `spectral_frame_engine.hpp`) |

#### Physical modeling

| Processor | Header | Description |
|-----------|--------|-------------|
| Modal Bank | `modal_bank.hpp` | SIMD-friendly bank of coupled-form modes with contact-pulse excitation, independent strike/pickup weights, amplitude-preserving retuning, and up to eight pickup outputs |
| Reed waveguide loop | `reed_waveguide_loop.hpp` | Public fixed-topology single-reed instrument owner: composes the reed, waveguide, bell reflection, and whole-loop 1x/2x/4x oversampling with physical one-way-time tuning |
| Particle percussion | `particle_collision_exciter.hpp`, `particle_percussion_voice.hpp` | Deterministic, depletion-aware collision excitation with selectable shaker, maraca, rattle, and tambourine models; zero-latency prepared voice rendering |
| Modal Specification | `modal_spec.hpp` | Versioned JSON interchange for modal frequencies, T60 values, amplitudes, and optional shapes, with bounded validation before allocation |
| Bridged-T Resonator | `bridged_t_resonator.hpp` | Trapezoidally integrated two-state model of the published TR-808 bridged-T network, exposing physical component values and circuit nodes; it is a resonator primitive, not a complete drum voice |
| Square Oscillator Bank | `square_osc_bank.hpp` | Allocation-free-after-prepare bank of independently tunable, weighted, band-limited square oscillators for inharmonic metallic excitation and other clustered sources |

#### Modulation and utility toolkit

The library layer complex DSP composes from instead of re-implementing inline —
sources, wires, events, envelopes, and the routing between them. Full guide with
worked patches: the [modulation toolkit](modulation-toolkit.md).

| Processor | Header | Description |
|-----------|--------|-------------|
| Deterministic randomness | `rng.hpp` | Xorshift32 with a Box-Muller Gaussian, a stateless purpose-keyed hash, and the Ornstein-Uhlenbeck walk (`OuWalkT`, `DriftT`) behind every analog-drift effect |
| LFO | `lfo.hpp` | Seven waveforms plus a continuous shape morph, pulse width, triangle bias, a random blend, stereo and quadrature output, and a delay/fade-in/repeat/fade-out lifecycle |
| Control-signal tools | `mod_tools.hpp` | `SlewLimiterT`, `SampleHoldT`, `AttenuverterT`, `RectifierT`, `ComparatorT`, `QuantizerT`, `CurveT`, and the shared stage-curve law |
| Trigger and gate kit | `trigger.hpp` | `TriggerDetectT`, `GateGenT`, `ClockDividerT`, `ClockMultT`, `BurstGenT`, `TrigDelayT` — the event domain the modular world calls triggers and gates |
| Envelope family | `envelope.hpp` | `ArT`, `AdT`, `AhdT`, `DahdsrT`, `ModEnvT` with per-stage curves and looping, plus the level-independent `TransientDetectorT` |
| VCA | `vca.hpp` | Control-driven gain with linear or ~40 dB exponential response and a built-in de-clicking control lag; exactly unity at full |
| Low-pass gate | `lpg.hpp` | Vactrol-modelled Buchla gate — loudness and brightness move together, and a re-strike mid-decay accumulates the way a real roll does |
| Mod matrix | `mod_matrix.hpp` | Fixed-capacity source-to-destination routing with depth and a `via` slot; trivially copyable, so it hot-swaps through a `TripleBuffer` |
| Unit conversions | `units.hpp` | dB, MIDI pitch, cents, one-pole and T60 coefficients, tapers, and compatibility spellings for the canonical timebase musical divisions (straight, dotted, triplet) |
| Chaos | `chaos.hpp` | `LogisticMapT` — one control-rate source that runs from periodic to chaotic on a single knob |

`ModalBank::prepare()` allocates its fixed-capacity storage and therefore runs
off the audio thread. After preparation, `process_add()`, `reset()`, and pickup
updates are allocation-free; `set_modes()` is allocation-free but evaluates
transcendentals and should remain control-rate for large banks. Load and
validate modal-spec JSON away from the audio callback, then pass the resulting
mode span into a prepared bank. Link `pulp::signal-modal-spec` in addition to
`pulp::signal` when calling `parse_modal_spec()` or `to_json()`.
`BridgedTResonator::prepare()` and `process()` allocate nothing.

`ParticleCollisionExciterT` models collisions with deterministic white-noise
draws and explicit depletion of stored energy. Each sample decays the energy,
draws a collision using the energy- and particle-count-dependent probability,
then applies an absolute normalized `collision_energy_loss` on a hit; the loss
is not a multiplicative fraction. `reset()` rewinds the purpose-derived random
streams, so repeated preparation/reset and rendering are deterministic. The
exciter is paired by `ParticlePercussionVoiceT` with `TwoPoleResonatorT` bands
for shaker, maraca, and rattle models, or one shared impulse into a prepared
`ModalBankT` for the five-mode tambourine model. `prepare()` and model or
coefficient setters are setup/control-thread operations and may allocate where
the selected modal bank requires it. `excite()`, `next()`, `process()`, and
`reset()` are allocation-free, lock-free realtime methods after preparation.
The voice reports zero latency. Its tail is finite when `sustain_floor > 0`
and includes exciter settling plus the longest configured resonator or modal
decay; a zero sustain floor is unbounded and `tail_samples()` reports `-1`.
Retained memory is the prepared state and selected model storage, with no
hidden graph ownership or Forge integration claim.

#### Spectral processing

| Processor | Header | Description |
|-----------|--------|-------------|
| Spectral Frame Engine | `spectral_frame_engine.hpp` | Streaming STFT analysis + overlap-add synthesis with coherent multichannel frame groups and variable synthesis hop |
| Spectral Mask Processor | `spectral_mask_processor.hpp` | Zoomable 1–64-band streaming isolation with exact categorical mute, race-free frame-boundary publication, gain interpolation, exact latency reporting, a latency-aligned dry path, and optional time-domain wet-source and frame-domain pre-mask stages for freeze/hold sources |
| Realtime Pitch/Time | `realtime_pitch_time_processor.hpp` | Phase-vocoder pitch shifting (fixed duration, exact reported latency) and independent time stretching, with transient preservation, formant follow/preserve, and freeze |
| Phase Coordinator | `multichannel_phase_coordinator.hpp` | Laroche-Dolson phase propagation with identity peak locking, applied as one rotation per bin across a channel group — preserves inter-channel phase exactly |
| Source-filter Analysis | `source_filter_analysis.hpp` | Prepared cepstral and true-envelope analysis plus safely scaled autocorrelation LPC, reflection coefficients, Schur stability, and all-pole response; formant extraction remains explicitly unsupported |
| Envelope Shifter | `spectral_envelope_shifter.hpp` | Cepstral spectral-envelope estimation (true-envelope refinement) and formant warping with exact unity bypass |
| Transient Policy | `transient_phase_policy.hpp` | Spectral-flux transient detection (median + energy-relative gates) driving phase reset at onsets |
| Freeze Hold | `freeze_hold.hpp` | Spectral freeze / infinite hold with de-looped phase evolution, click-free engage/release, a no-mute latch policy, fresh capture after every release, seconds-based timing with a runtime hold length, a public held-state pipeline, and versioned snapshot/restore |
| Pitched Feedback Delay | `pitched_feedback_delay.hpp` | Delay with a latency-bearing processor inside the feedback loop, tempo sync, freeze-aware feedback gating, and a computed minimum delay |
| Control Smoother | `latency_aware_control_smoother.hpp` | Closed-form one-pole smoothing with attack/release asymmetry, semitone/ratio domains, block-size-independent trajectories |
| Windowing | `windowing.hpp` | Hann, Hamming, Blackman, Blackman-Harris, Blackman-Nuttall, flat-top, and Kaiser windows for FFT analysis |

`SpectralMaskProcessor` is the ready-to-compose streaming owner for
`SpectralBandLayout`. `prepare()` fixes FFT, hop, channel, block, and latency
capacities off the audio thread. Control code publishes complete layouts or
precompiled tables; the single chronological audio owner adopts only the latest
complete table at a frame boundary. The default is fully wet. Any dry signal is
delayed by the exact WOLA latency before mixing, so a partial mix cannot leak an
early copy around the isolation mask.

```cpp
#include <pulp/signal/spectral_mask_processor.hpp>

pulp::signal::SpectralMaskProcessor processor;
pulp::signal::SpectralMaskProcessorConfig config;
config.frame = {.fft_size = 2048, .analysis_hop = 512,
                .channels = 2, .max_block = 1024};
config.sample_rate = 48000.0f;
if (!processor.prepare(config))
    return;

pulp::signal::SpectralBandLayout islands;
islands.active_bands = 32;
islands.min_hz = 250.0f;
islands.max_hz = 4000.0f;
for (auto& band : islands.bands) band.muted = true;
islands.bands[2].muted = false;
islands.bands[15].muted = false;
islands.bands[27].muted = false;
if (!processor.publish_layout(islands))
    return;

if (!processor.process(input, output, num_samples))
    return;
```

The installed-SDK compile/link/run example at
`tools/validation/sdk-smoke/spectral_mask_processor_probe.cpp` exercises stereo
nonadjacent islands followed by exact total mute through `find_package(Pulp)`.

#### Math and utilities

| Processor | Header | Description |
|-----------|--------|-------------|
| Bias | `bias.hpp` | Shift a signal's DC offset — useful for asymmetric waveshaping |
| Fast Math | `fast_math.hpp` | Scalar DSP math helpers; approximations are explicitly labeled, while `exp2` follows standard float edge semantics and exact representable integer powers under the ambient FP mode (audio-callback FTZ/FZ may flush subnormals). `FastMath::tanh_accurate` is a branch-free rational tanh within 3.0e-7 of `std::tanh` (3.6e-7 without fused multiply-add) over the inputs its tests scan; `log10_accurate`, `exp10_accurate`, `gain_to_db_accurate` and `db_to_gain_accurate` are branch-free decibel conversions within a few ulps of libm |
| Interpolator | `interpolator.hpp` | Lagrange and Hermite interpolation for fractional-sample delay and resampling |
| Log Ramped Value | `log_ramped_value.hpp` | Logarithmic smoothing for perceptually linear parameter transitions |
| Lookup Table | `lookup_table.hpp` | Pre-computed function table for fast repeated evaluation of expensive functions |
| Matrix | `matrix.hpp` | 2×2 through 4×4 matrix math for mid/side encoding, rotation, spatial processing |
| Routing matrix | `audio_matrix_mixer.hpp` | Fixed-capacity signed audio routing with continuous gain automation and explicit headroom policy |
| Mid/side | `mid_side.hpp` | Orthonormal stereo encode/decode and mono-safe width |
| N-way routing | `nway_crossfade.hpp`, `path_switcher.hpp`, `path_latency_aligner.hpp` | Constant-power path morphing, click-free selection, and exact latency alignment |
| Mirrored History Buffer | `mirrored_history_buffer.hpp` | Fixed-capacity single-thread sample history with a contiguous oldest-to-newest view and deterministic wrap cost |
| Panner | `panner.hpp` | Stereo and surround panning with equal-power or linear law |
| Polynomial Math | `poly_math.hpp` | Polynomial evaluation and Horner's method for waveshaper transfer functions |
| Processor Chain | `processor_chain.hpp` | Connect multiple processors in series — automatic prepare/process forwarding |
| SIMD Buffer | `simd_buffer.hpp` | Aligned memory buffer for SIMD-safe block processing |
| Smoothed Value | `smoothed_value.hpp` | Linear parameter ramps for zipper-noise reduction; use `log_ramped_value.hpp` for multiplicative/log smoothing |
| Special Functions | `special_functions.hpp` | sinc, Bessel, dB↔linear, MIDI note↔frequency conversions |

---

## dsl

External DSP language lanes that generate or adapt source into ordinary Pulp
processors while keeping the third-party toolchain developer-supplied.

**Link:** `pulp::dsl` · **Include prefix:** `<pulp/dsl/...>`

| Lane | What It Does | Guide |
|------|--------------|-------|
| FAUST | Pulp reference DSP adaptation plus optional external code generation | [FAUST guide](../guides/faust.md) |
| Cmajor | External Cmajor toolchain validation and generation | [Cmajor guide](../guides/cmajor.md) |
| JSFX | Bounded source-only JSFX subset parsing and validation | [JSFX guide](../guides/jsfx.md) |

All DSL lanes use the same contract: Pulp owns the processor wrapper and build
integration; the external compiler/runtime remains opt-in and outside the
public repository unless its license allows redistribution.

---

## dataplane

The editor data plane: what an editor reads and writes, with no view, canvas or
render layer linked. A format adapter, a headless host, and an editor built on
any UI toolkit use the same types.

**Link:** `pulp::dataplane`, plus `pulp::dataplane-audio` for the two audio
bridges · **Include prefix:** `<pulp/dataplane/...>`

| Header | What it holds |
|--------|---------------|
| `host_surfaces.hpp` | `HostParamSurface` and `HostActionSurface`, the key-based host parameter and host command contracts |
| `host_param_surface.hpp` | `StateStoreHostParamSurface`, the StateStore-backed `HostParamSurface` |
| `value_source.hpp` | lock-free `ScalarSource`, `MeterSource`, `VectorSource` and `EventSource` channels |
| `value_channel_set.hpp` | `ValueChannelSet`, a processor's named value channels (`Processor::value_channels()`) |
| `value_channel_telemetry.hpp` | the exclusive telemetry attachment over a channel set |
| `value_channel_json.hpp` | the channel list as a `choc::value::Value` |
| `audio_bridge.hpp` (`pulp::dataplane-audio`) | `AudioBridge`, meter publication with ballistics |
| `visualization_bridge.hpp` (`pulp::dataplane-audio`) | `VisualizationBridge`, the spectrum and waveform tap |

`pulp::dataplane` links `pulp::runtime` and `pulp::state` only, so
`pulp::view-core` depends on it and stays audio-free; `pulp::dataplane-audio`
adds `pulp::audio` and `pulp::signal`.

The `<pulp/view/...>` spellings of these headers still compile: they include
the data-plane header and bring each name into `pulp::view` with a
using-declaration, so `pulp::view::ValueChannelSet` and
`pulp::dataplane::ValueChannelSet` are the same class. Forward-declare these
types through `<pulp/dataplane/fwd.hpp>`, not with `namespace pulp::view {
class ValueChannelSet; }`, which would declare a second, unrelated class.

The editor-host contract reaches the data plane through
`pulp::format::ValueChannelVisualPort` (`<pulp/format/value_channel_visual_port.hpp>`,
in `pulp::format-core`), the default `VisualPort` over a processor's
`ValueChannelSet`.

## state

Parameters, state trees, presets, and settings.

**Link:** `pulp::state` · **Include prefix:** `<pulp/state/...>`

### MIDI Learn

`<pulp/state/midi_learn_engine.hpp>` maps hardware controllers (7-bit and 14-bit
CC, NRPN/RPN, pitch bend, pressure) to parameters, learns a mapping from a burst
of messages, saves it with the plug-in state, records edits for undo, and sends
parameter values back to the controller. The pure decoders and the learn
classifier are in `midi_decode.hpp` and `midi_learn.hpp`. See the
[MIDI Learn guide](../guides/midi-learn.md); `MidiParameterMap` is superseded
but still available.

### Plugin parameters — the core state system

```cpp
#include <pulp/state/store.hpp>

StateStore store;
constexpr ParamID kGainId = 1;
constexpr ParamID kMixId = 2;

store.add_parameter({.id = kGainId, .name = "Gain", .unit = "dB",
                     .range = {-60.0f, 12.0f, 0.0f}});
store.add_parameter({.id = kMixId, .name = "Mix",
                     .range = {0.0f, 1.0f, 1.0f}});

// Audio thread reads atomically (no locks)
float gain = store.get_value(kGainId);

// UI thread writes with gesture grouping for undo
store.begin_gesture(kGainId);
store.set_value(kGainId, -6.0f);
store.end_gesture(kGainId);
```

Every live parameter writer advances `StateStore::state_generation()`: normal
and real-time base writes, modulation changes, trigger resets, restore, and
generation-bound gestures share that one monotonic source. Ordinary base
writers claim that generation before publishing, so a paused older writer
cannot overwrite a newer writer. Control-style optimistic writers use
`apply_normalized_gesture_if_generation()`; a stale generation fails before the
host gesture begins, while callback failure rolls back only when doing so
cannot overwrite a newer writer. Each base value also carries a lock-free
per-parameter revision in its packed identity. Conditional feedback compares
that exact identity, which rejects stale and ABA recalls without using a
split generation/value check.

### StateTree — reactive hierarchical state

Like a JSON document that notifies you when anything changes. Use for complex plugin state beyond flat parameters.

```cpp
#include <pulp/state/state_tree.hpp>

auto root = StateTree::create("synth");
root->set("name", std::string("My Patch"));
root->set("polyphony", int64_t(8));

auto osc = StateTree::create("oscillator");
osc->set("waveform", std::string("saw"));
osc->set("detune", 7.0);
root->add_child(osc);

root->add_listener([](StateTree& node, std::string_view prop, auto&, auto& new_val) {
    log(std::string(prop) + " changed");
});

std::string json = root->to_json();           // Serialize
auto restored = StateTree::from_json(json);   // Deserialize
```

`PropertyValue` supports scalar values (`std::monostate`, `bool`, `int64_t`,
`double`, `std::string`) plus provider-neutral structured leaves:

```cpp
root->set("macroState", make_property_object({
    {"name", std::string("Brightness")},
    {"points", make_property_array({0.0, 0.5, 1.0})},
    {"metadata", make_property_object({{"enabled", true}, {"revision", int64_t(2)}})},
}));
```

Use arrays/objects for structured leaf data that belongs to a property
(JSON-like arrays, dictionaries, custom state records, imported `var`-style
values). Use child `StateTree` nodes for owned tree structure: a ValueTree-like
record with child records should become a `StateTree` parent with child nodes,
while each node's non-structural payload can use scalar/array/object
properties. Pulp intentionally does **not** store `StateTree` nodes inside
`PropertyValue`: node ownership lives in the parent/child graph, which keeps
`deep_copy()`, `clone_synced()`, and `StateTreeSynchroniser` free from hidden
aliasing and cycles.

Existing scalar typed getters and `std::get_if` checks keep working; exhaustive
`std::visit` handlers over `PropertyValue` should add Array/Object cases.

#### Transactions, undo and moves

Group edits with an RAII transaction. Edits apply at once; coalesced listeners
receive one burst on commit, `abort()` reverts, and nested transactions join
the outer one. Passing an `UndoManager` turns the whole transaction into one
named undo step.

```cpp
UndoManager undo;
{
    auto tx = root->begin_transaction(&undo, "Rearrange voices");
    StateTree::move_child(*root, 0, *root, 2);   // child_moved
    root->remove_child(1);
}
undo.undo();
```

`move_child`, `remove_all_children`, `for_each_descendant`, `find_descendant`
and `is_equivalent_to` cover structural edits and queries. The `*_checked`
methods and `begin_validated_transaction()` return
`pulp::runtime::Result<std::monostate, TreeEditError>` instead of ignoring an
invalid edit, for scripted and remote callers. See the
[state module guide](../guides/modules/state.md) for the listener contract,
reentrancy rules and delivery modes.

### Persistent settings

```cpp
#include <pulp/state/properties_file.hpp>

PropertiesFile settings;
settings.load("~/.config/MyPlugin/settings.json");
settings.set_string("theme", "dark");
settings.set_int("buffer_size", 512);
settings.save();

// Or use platform-standard paths automatically:
ApplicationProperties app("MyPlugin");
app.load();
app.user_settings().set_bool("first_run", false);
app.save();
```

`PropertiesFile` stores JSON. To share a settings file with programs that use
the flat XML properties format (a `<PROPERTIES>` root holding one
`<VALUE name="..." val="..."/>` per entry), use `XmlPropertiesFile` from
`xml_properties_file.hpp`. It writes that format's canonical bytes (CRLF line
endings, two-space indent, ASCII-only escaping) and reads it tolerantly. It
differs from the format's usual handling in two ways: a file that does not
parse is never written over (it is copied once to `<path>.bak` and the load
returns the error), and a save replaces the file atomically without leaving a
temporary file. A save with no changed entries writes nothing.

```cpp
#include <pulp/state/xml_properties_file.hpp>

pulp::state::XmlPropertiesError error;
if (auto file = pulp::state::XmlPropertiesFile::load(path, &error)) {
    file->set("volume", "8");
    file->save(&error);
}
```

### Other state features

| Feature | Header | Description |
|---------|--------|-------------|
| Binding | `binding.hpp` | Connect UI widget ↔ parameter with undo gesture grouping |
| Cached Property | `cached_property.hpp` | `CachedProperty<double> freq(tree, "freq", 440.0)` — auto-updates |
| Preset Manager | `preset_manager.hpp` | Factory/user presets, next/prev navigation, import/export |
| StateTree Sync | `state_tree_sync.hpp` | Binary delta sync over IPC for multi-process state |
| Undo Manager | `undo_manager.hpp` | `undo_mgr.perform(action)` / `undo_mgr.undo()` |

---

## timebase

Musical and media time primitives for scheduling without accumulated floating-point
drift. `CompiledTempoMap` maps strong integer tick and sample positions across
constant tempos and BPM-linear-in-tick ramps. Tempo-point boundaries use exact
integer sample anchors; `samples_to_ticks()` returns a canonical tick so
sample-to-tick-to-sample conversion is exact while the tick grid is at least as
dense as the sample grid. Arbitrary ticks map monotonically to the integer sample
grid and may canonicalize to a neighboring tick. On a sparser grid,
`resolve_sample()` returns the nearest representable tick plus its exact sample
error; for example, at 48 kHz and 1 BPM, ticks 0 and 1 map to samples 0 and 4, so
sample 2 cannot have an exact integer-tick inverse.

The installed design-time capability `timebase.tempo-map` exposes exactly the
`CompiledTempoMap` type, its validating `compile()` factory,
`ticks_to_samples()`, and `resolve_sample()`. Compilation is a control-thread
operation that owns and validates the authored map. The two published lookup
operations are allocation-free and may run on the audio thread while the
immutable compiled value remains alive. Cursor and fractional interpolation
APIs remain available C++ APIs but are intentionally outside this capability's
v1.0 contract. `TempoCursor::tempo_at_tick()` is observational: inspecting a
future tempo does not change the sample-streaming position used by the next
`advance()` or `advance_fractional()` call.

The module depends only on `pulp::runtime` for typed results. Tick and sample
positions use their full signed 64-bit ranges; tick-position, duration, and `MonotonicBeat`
arithmetic saturates at the nearest endpoint rather than overflowing.
`ticks_to_samples()` likewise saturates when its mathematical result exceeds the
sample domain. When a requested sample lies outside the image of the tick
domain, `resolve_sample()` reports `exact == false`, a nearest canonical edge
representation, and the actual sample error.

`project_ratchet_interval()` subdivides two adjacent clock boundaries into a
bounded number of exact integer-tick hits. Its hit count includes the onset and
the later boundary is excluded, so adjacent intervals neither duplicate nor
orphan a clock-edge event. A count that would collapse multiple hits onto one
integer tick is rejected. Projection into half-open windows is allocation-free
and callback-partition invariant, including across non-divisible spans and the
full signed tick domain.

**Link:** `pulp::timebase` · **Include prefix:** `<pulp/timebase/...>`

```cpp
#include <pulp/timebase/compiled_tempo_map.hpp>

using namespace pulp::timebase;
const TempoPoint points[] = {
    {{0}, 120.0, TempoCurve::LinearInTicks},
    {{8 * kTicksPerQuarter}, 160.0, TempoCurve::Constant},
};
const auto compiled = CompiledTempoMap::compile(points, {48'000, 1});
if (!compiled)
    return handle_tempo_map_error(compiled.error());
const CompiledTempoMap& tempo = compiled.value();
const auto sample = tempo.ticks_to_samples({4 * kTicksPerQuarter});
```

`MonotonicBeat` is the strong type for the transport's non-looping musical
clock; the transport owns advancement while timeline positions may seek or
wrap. `CompiledMeterMap` provides the corresponding validated meter lookup.

`BeatDivision` is an append-only persisted vocabulary for straight, dotted, and
triplet values from whole notes through sixty-fourth notes. `beat_fraction()`
returns the reduced rational quarter-note value and `division_ticks()` converts
it to the exact document lattice, failing explicitly if a future division is
invalid, out of range, or not exactly representable. The older
`signal::units::Division` spellings retain their public names and persisted
ordinals, but convert to `BeatDivision` and derive beat values from this table;
new divisions must be appended to both vocabularies with exhaustive parity
coverage.

`project_grid()` projects those divisions through explicit
`GridProjectionRange` values. Each range carries its document sample/tick
anchors and its independent monotonic anchors, matching the clock domains a
transport publishes without introducing a dependency on playback. A pre-loop
range uses its ordinary document interval; every loop pass reuses the loop's
document sample interval and advances only the monotonic anchor; a seek may
replace the document anchor without resetting the monotonic clock.
Timeline-anchored grids retain global phase and bar-anchored grids restart at
exact bar boundaries. A stopped request emits no points. Callers provide output
storage; insufficient capacity reports the required count without modifying it,
and malformed ranges or sample/tick overflow fail explicitly. A block is bounded
to 65,536 candidate and projected points, with an overflow-safe preflight before
enumeration. Host-beat-mapped ranges retain their precise fractional tick
endpoints and project ticks proportionally into output frames, so session tempo
may differ from the document tempo without silently falling back to the document
sample map. Their `HostGridAnchor` names one normalized source tick at one
absolute output frame plus the source-ticks-per-frame slope; loop ranges add
their document-to-source pass offset. Callers initialize that coordinate from
the first resolved range in a normalization epoch, not from an absolute host
beat that the transport has already wrapped, and reset it when the epoch or
slope changes. Reusing that anchor across callbacks keeps a rounded loop split
from moving a grid tick by one frame when callback partitioning changes. For
document-clock ranges the rounded tick end is
inclusive only as a candidate search bound; the half-open document sample
interval is authoritative. This preserves a grid point in a one-frame range
even when a sparse tick map rounds both range endpoints to the same tick,
without duplicating it in the next range.

`OrderPreservingGrooveKernel` is not the canonical, named, sequence-owned
`timeline::GrooveTemplate`. It is a fixed-capacity realtime projection kernel
for the stricter non-reordering subset of that model. Its independent swing and
table grids, 0..1000 strengths, 0..4000 velocity accents, and 1024-step ceiling
match the timeline value domains so callers can adapt existing authored values
without inventing another format. Timing strength scales both swing and table,
making zero a complete identity. Construction checks the combined
configured transform over a bounded joint period and rejects reorder or a
period too large to validate. Application reports range failure rather than
saturating a document-visible tick.

`coordinate_random()` and `coordinate_chance()` derive deterministic values
from seed, tick, lane, loop cycle, and stream, rather than callback-local mutable
RNG state.

`LoopRegion` is the loop bounds a transport honours, in document ticks. It lives
here rather than beside either consumer because that is all it is — two document
positions and whether they are in force — so the rung that runs the transport
(`playback::LoopRegion`) and the rung that draws the ruler
(`timeline_editor::UiPlayhead::loop`) name one type instead of two structurally
identical ones. A disabled loop keeps its bounds, so turning looping off and back
on returns the user to the region they set up and a view keeps drawing it
meanwhile.

`TriggerGrid` is the allocation-free authored rhythm counterpart: fixed-capacity
track×step cells carry velocity, exact rational probability, and bounded
microtiming. Projection is a pure mapping of one caller-supplied cycle into a
half-open tick window. The caller also supplies one stable random word per grid
coordinate, so probability decisions do not depend on audio callback partition.
The grid deliberately does not own transport advancement, groove or swing,
mutable RNG state, generative pattern algorithms, or note lifetime.

```cpp
#include <pulp/timebase/trigger_grid.hpp>

#include <array>
#include <cstdint>

pulp::timebase::TriggerGrid<8, 16> grid;
grid.configure(2, 16, {pulp::timebase::kTicksPerQuarter / 4});
grid.set_cell(0, 0, {.enabled = true, .velocity = 112});

std::array<std::uint64_t, 32> coordinate_draws{};
std::array<pulp::timebase::TriggerEvent, 32> events{};
const auto projected = grid.project_window({0}, {0},
                                            {pulp::timebase::kTicksPerQuarter},
                                            coordinate_draws, events);
```

## timeline

Immutable document-model foundations and a bounded typed editing core for musical timelines. `Project`,
`Sequence`, `Track`, and `Clip` are cheap copyable snapshots whose construction
factories validate identities, ranges, references, and non-overlapping sparse
arrangement lanes. Tracks retain persistent AVL indexes for both
`(anchor, start, ItemId)` timeline order and `ItemId` lookup. `replace_clip()`
path-copies only affected search paths while older snapshots share untouched
subtrees.

Clip insertion, removal, movement, playback-property changes, note-velocity
edits, and tempo/meter map replacement apply only through atomic transactions.
`DocumentSession` serializes multiple control-thread
writers, publishes pinned immutable snapshots, rejects stale revisions and
typed precondition failures without partial application, and records a precise
dirty set. Its bounded journal rejects when full rather than losing replay
history; inverse-command undo/redo append ordinary new transactions.

**Link:** `pulp::timeline` · **Include prefix:** `<pulp/timeline/...>`

For subsystem contracts and ownership, see the
[Creative Timeline Engine SDK guide](../guides/timeline-sdk.md). For
compile-backed project, transaction, persistence, playback, capture, launch,
interchange, CLI, and MCP tasks, use the
[Timeline cookbook](../guides/timeline-cookbook.md).

```cpp
#include <pulp/timeline/model.hpp>

using namespace pulp::timeline;
auto empty = Clip::create({3}, {0}, {705'600}, EmptyContent{});
if (!empty)
    return;
auto track = Track::create({2}, "Notes", {std::move(empty).value()});
```

Every owned object uses a nonzero monotonic `ItemId`; a `Project` stores the
next never-used value; `UINT64_MAX` is the explicit exhausted allocator state
and is valid project state after ownership reaches `UINT64_MAX - 1`.
`Project::locate()` returns an `ItemLocation` whose `kind` and immediate
`parent_id` are the canonical ownership key. Its sequence, track, and clip IDs
are ancestor-navigation caches, not additional ownership axes. Snapshot decode
derives `parent_id` for older identity records that predate the field, while
canonical output writes it explicitly.
`ClipTimeAnchor` distinguishes tempo-following musical tick ranges from fixed
absolute ranges expressed as `SamplePosition`, integer sample count, and a
normalized `RationalRate`. `ClipPlaybackProperties` carries nonnegative linear
gain plus fade-in and fade-out lengths in the clip anchor's native unit:
canonical ticks for musical clips and timeline samples for absolute clips.
Construction checks both fades against clip duration; compilation maps musical
fades through the tempo map to exact frame counts. Mixed-anchor clips within
one Track are rejected until a context-owned projection can compare those
domains; a Sequence can still contain separate musical and absolute Tracks and
bound both domains.
`remap_ids()` performs two passes: it allocates every destination identity
before rebuilding the immutable hierarchy. Clip, Track, and Sequence subtree
overloads distinguish owned IDs from external media-asset references and accept
an atomic `ExternalIdFixup`; closure-wide duplicate owned IDs are rejected
before allocator state changes. `MidiContent` is a flat POD array sorted by
`(start, ItemId)`, alongside a sparse companion array of per-note playback
modifiers sorted by note ID and an authored seed. A modifier carries a
probability, a loop-pass condition, and a ratchet count; notes that play
unconditionally and once carry no entry. Evaluation is a pure function of the
seed, the note identity, and the loop-pass index, so an identical document and
transport trace always reproduces the same sounding decisions. The same content
carries the clip's controller and expression lanes, one lane per addressed
stream, ordered by address with each lane's points ordered by
`(position, ItemId)`; a lane address is the MIDI wire's own group, channel,
status nibble, controller bank, and controller index, and a point value is the
32-bit channel-voice data width. Clips authoring no controllers carry no lanes.
Lane storage is complete, but playback does not yet emit lane values: compiling a
clip that carries lanes fails with a named error rather than producing a program
that plays the notes and drops the controllers.
Fallible construction uses
`pulp::runtime::Result` and reports `ModelError` without exceptions.

`automation_curve.hpp` provides immutable, position-ordered automation points
with stable IDs, Hold or Continuous interpolation, and bounded monotonic
curvature. Its random-access evaluator is a control/compile-time API. Timeline
lane targeting remains document-model state, while audio-thread cursors and
per-block event coalescing belong to `pulp::playback`; neither concern is folded
into the curve container.

`automation_lane.hpp` provides an immutable binding from one curve to a
format-neutral device-placement identity and opaque 32-bit parameter ID.
Standalone construction validates the lane and placement IDs via
`ItemId::valid()` (neither zero nor the exhausted `UINT64_MAX` sentinel);
Track attachment additionally proves the placement exists, enforces unique
placement/parameter targets, and registers lane and point identities in the
Project. Lanes persist in snapshots and are reachable through typed commands
and `DocumentSession`. `pulp::playback` compiles attached lanes into immutable
cursor programs, while host-graph parameter delivery remains outside Timeline.

`parameter_target.hpp` holds the format-neutral vocabulary for naming a
document parameter — a placed device parameter, or one of the owning track's own
mixer controls. One vocabulary serves every consumer that addresses a parameter,
because "which parameter" is addressing rather than a property of what writes
there. `AutomationTarget` and `ModulationTarget` are both names for it.

`modulation.hpp` provides modulators, macro controls, and modulation routes as
Track-owned document entities distinct from automation. The difference is what
they write: an automation lane authors a parameter's *base* value over time,
while a modulation route contributes a depth-scaled *relative offset* on top of
whatever base is in force, which is CLAP's `param_value`/`param_mod` separation.
Two consequences the document preserves: several routes may reach one parameter
and their offsets sum, where two automation lanes on one parameter is a
contradiction the model rejects; and depth belongs to the connection rather than
to the source, so one macro reaches many parameters with a different amount for
each. A route names its source by identity *and* kind, so a macro can never
stand in for a modulator that shared its ID. Track attachment proves the source
is a modulator or macro of the matching kind on the same track and that any
referenced placement exists in that track's chain. No modulator runtime ships
yet; the schema exists so routing authored now survives to the phase that adds
one.

`device_placement.hpp` defines the durable identity of one logical placement in
a Track-owned device chain. The chain preserves authored processing order
through immutable clip edits, persistence, and ID remapping. A placement is
identity/order-only: runtime instances, graph nodes, plugin formats, paths, and
platform metadata stay outside Timeline. Project snapshots persist the
placement identity and authored order, but do not persist a runtime device
definition or configuration payload.

`Take` and `TakeLane` keep recorded source identity and comp intent in the
document. Takes reference sealed assets in absolute sample time; comp segments
select normalized, non-overlapping ranges from those takes. Tracks retain all
lanes but select at most one active lane for playback, with zero meaning the
original arrangement. `InsertTakeLane`, `InsertTake`, `SetRecordArm`,
`SetActiveTakeLane`, and `SetTakeComp` use the same transactional
precondition/journal/undo machinery as clip and automation edits. Active lanes
and selected takes cannot be removed until their references are cleared.

`TrackFreeze` is an optional immutable selection of a sealed audio asset and
the content hash of the render plan that produced it. It supersedes arrangement
or comp playback without deleting authored clips, takes, automation, or device
placements. Publish `CreateAsset` before `SetTrackFreeze` in one transaction;
clear the freeze before removing the asset. A journal replay selects the sealed
artifact and never performs a hidden render.

`TrackMixer` is the track's own level and stereo placement: a linear
`gain_linear` and a `pan` balance in `[-1, 1]`, edited with `SetTrackMixer`.
`AutomationTarget` accordingly names either a placed device parameter or one of
these mixer controls, so volume and pan automation is expressible without
inventing an out-of-band convention for which device is the fader. Sends, mute,
solo, and routing are not modeled. Playback applies the mixer where the track's
audio is accumulated; the graph binding uses a stable post-device node so
instrument output, effects, and tails are governed too. Hosted chains with a
nontransparent mixer must identify their post-device source and post-mixer
destination in `TimelineTrackGraphRoute`; the binding replaces and later
restores the exact direct edge. A lane supersedes the authored constant rather
than multiplying with it, and pan attenuates the opposite side without ever
boosting.

`assets.hpp` separates durable SHA-256 content identity from optional resolution
hints and alternate representations. An audio asset may also carry typed
`AudioLoopInfo`: musical length and meter, one-shot intent, MIDI root note,
half-open in/out markers, manual or analyzer-suggested loop points, and tags.
Tempo is intentionally derived from musical length, frame count, and sample
rate instead of being stored as a second value that can drift. Loop metadata is
canonicalized at project construction and remains asset-description state; it
does not make Timeline responsible for sample traversal or rendering.
`schema_registry.hpp` provides an explicit
immutable registry with typed extension codecs and bounded per-version
migrations. `schema_release.hpp` exposes release-labeled structural version
maps, and `serialize_project_for_release()` uses them to produce canonical
snapshots for `v0.736.0`, `v0.744.0`, `v0.748.0`, or `v0.750.0`. The latter
records the historical Track-v4 schema set; it predates `SequenceRef` content
and sequence mutation commands. Release export fails
when it would discard populated device, automation, take, audio-loop, or
extension state, including nested-sequence content unsupported by the target.
It removes inactive identity tombstones for kinds the target release cannot
name while preserving `next_item_id` as the durable no-reuse boundary.
`serialize.hpp` reads and writes deterministic JSON snapshots: 64-bit values are
canonical decimal strings, malformed or oversized input is rejected under
`DecodeLimits`, and unknown extension envelopes retain their exact validated
bytes for lossless ordinary re-save. `SerializedSnapshot` flags those opaque
objects so callers can surface compatibility risk.
`peek_project_summary()` uses the caller's load `SchemaRegistry`, validates the
complete structural envelope, and reports project identity, name, root, and
supported-object counts without constructing a `Project` or resolving
references; it is the bounded project-browser and load-admission tier. This is
snapshot JSON only; it does not read or write ZIP/package containers.

`journal.hpp` defines the optional `JournalSink` persistence seam. A session
publishes a transaction only after the sink reports its complete batch durable,
and installs a checkpoint before discarding the covered in-memory entries.
Because a failed write can have reached storage before its error is observable,
any sink error poisons that session for subsequent durable writes. Sink
callbacks run under the session writer lock and must not call lock-taking APIs
on the originating `DocumentSession`.

`file_journal.hpp` provides the native crash-consistent implementation. It
writes canonical snapshots as versioned, checksummed frames and completes each
append only after a platform durability fence. Recovery accepts only a valid
frame prefix, discards and reports a torn trailing frame, and fails closed on
earlier corruption. A checkpoint at the current durable revision replaces the
file through a synced temporary sibling and atomic rename; checkpointing an
older prefix preserves the newer durable frames already on disk. Recovered
sessions resume at their stored nonzero `DocumentRevision` only after the sink
validates an exact canonical-serialization/revision match without mutating
durable state. Symlink paths share one canonical lock identity. Multiply linked
journal files are rejected because atomic checkpoint replacement cannot
preserve hard-link identity. Package containers remain outside this module
surface.

`SequenceRef` clips place another project-owned sequence without transferring
ownership. Project construction rejects missing references, cycles, and depth
greater than eight. Sequence mutation, eager copy-on-edit divergence, and
reference retargeting use typed commands and the ordinary journal/undo path.
Playback expands supported child note/audio content into immutable root-track
programs before publication and fans child dirtiness out through every
transitive placement; unsupported child processing state fails compilation
closed.

This surface intentionally excludes package I/O, playback delivery, runtime
launch arbitration, device implementation and routing, and UI. Authored scenes
and launch slots are durable document state. The compiler accepts Arrangement
only; the embedding application owns runtime launcher interpretation and
scene-to-track arbitration.

## authoring_capsule

A portable authoring capsule is a bounded container plus a canonical manifest
that states exactly what is inside, what it is compatible with, what it depends
on, and what rights attach to each component. This module owns the container
and the admission rules; a registered profile owns what the payload means, so
the substrate needs no knowledge of any product.

`open_archive()` validates the container without expanding a member: budgets,
compression methods, path safety, case and Unicode collisions, and the manifest
being first. `preview_capsule()` then checks the closure in both directions,
recomputes the revision digest, resolves the profile, and reports compatibility,
completeness, dependencies, and rights. Preview executes nothing and opens no
network connection, which is what makes it safe to run on a file a stranger
sent. `admit_to_staging()` extracts only declared members into an owner-private
directory, verifying each digest as it lands, and `StagingArea::publish_no_replace()`
makes the result visible under a name that was previously absent — so an
incoming project identity can never overwrite a project the user already has.

`revision_digest()` covers the semantic subtree only, excluding the title,
timestamps, provenance, attestations, and distribution policy. Two exports of an
unchanged project therefore agree regardless of compression level, member order,
or which machine wrote them.

**Link:** `pulp::authoring-capsule` · **Include prefix:**
`<pulp/authoring_capsule/...>`

```cpp
#include <pulp/authoring_capsule/capsule.hpp>

using namespace pulp::authoring_capsule;

auto archive = open_archive(path);
if (!archive)
    return;
auto preview = preview_capsule(archive.value(), registry, {.product = "my-product"});
if (!preview)
    report(status_token(preview.error().status), preview.error().subject);
```

## project_package

Crash-consistent publication for stable project-package roots and generic
files or directories. `AtomicPublisher::create()` creates a private sibling
directory stage, accepts only safe package-relative paths through `write()`,
and publishes it with `commit_directory()`. File publication instead uses
`create_file()`, which returns one pre-created `staging_file()` that an external
producer may truncate and fill before `commit_file()`. Both modes publish a
previously absent destination without replacing it. `PackageWriter` instead maintains one
stable package root: `stage_blob()` hash-verifies and fences content-addressed
blobs before publishing them no-replace, while `publish()` validates every
package-relative asset reference before atomically replacing the root's
`project.json` generation and fencing the root directory. An interrupted stage
remains unreachable and cannot expose a durable reference to unfenced content;
package-wide abandoned-stage recovery and reachability GC belong to the
follow-on recovery layer.

Writer exclusion is cooperative. All package writers must honor the package
lock, and callers must not concurrently rename or replace package or private
staging entries out of band from another process running as the same account.
Any external producer using `staging_directory()` or `staging_file()` must
finish and release the stage before commit or cancellation begins. On Windows,
staged objects retain a private DACL until the rename succeeds; the still-open
published handle then adopts the destination parent's inheritance. A crash
before or during that adoption can leave the published object or some
descendants owner-private instead of broadly inherited; callers must treat
final permissions as incomplete.
The implementation pins and revalidates identities to reject detected
rebinding, but POSIX does not provide a portable operation that renames an
already-open directory by identity.

**Link:** `pulp::project-package` · **Include prefix:**
`<pulp/project_package/...>`

```cpp
#include <pulp/project_package/atomic_publisher.hpp>

using namespace pulp::project_package;

auto publisher = AtomicPublisher::create(destination);
if (!publisher)
    return;
auto staged = publisher->write("render-manifest.json", manifest_json);
if (!staged || !staged.value())
    return;

auto outcome = publisher->commit_directory();
if (!outcome || outcome.value() != AtomicPublishOutcome::PublishedDurably)
    return;
```

Use `PackageWriter` when the destination is a stable project-package root.
Stage each referenced blob first, then publish the Project that references it;
opening the package revalidates both the generation and its references:

```cpp
#include <pulp/project_package/project_package.hpp>

using namespace pulp::project_package;
using pulp::timeline::make_builtin_timeline_registry;

auto registry = make_builtin_timeline_registry();
if (!registry)
    return;
auto writer = PackageWriter::create(package_root, registry.value());
if (!writer)
    return;

auto blob = writer.value().stage_blob(BlobStore::Media, media_hash, media_bytes);
if (!blob)
    return;
// `project` contains the matching package-relative asset reference.
auto outcome = writer.value().publish(project);
if (!outcome || outcome.value() != AtomicPublishOutcome::PublishedDurably)
    return;

auto opened = open_package(package_root, registry.value());
if (!opened)
    return;
```

`PublishedDurabilityUncertain` means the new `project.json` may already be
visible even though final permission adoption or the directory fence did not
complete; callers must not report that outcome as a definite rollback.

Source builds may set `PULP_ENABLE_PROJECT_PACKAGE=OFF` to omit this component
and the dependent Timeline authoring tools. The resulting installed SDK does
not export `Pulp::project-package`, so requesting the `project-package`
component with `find_package(Pulp REQUIRED COMPONENTS ...)` fails.

The module owns publication and bounded exact-prefix cleanup of its private
staging files, not package-wide recovery, reachability GC, a project schema, or
an archive format. Timeline remains the authority for canonical project JSON;
DAWproject ZIP admission and interchange loss accounting stay in their format
and tooling layers rather than entering this dependency floor.

**Depends on:** `pulp::timeline`, `pulp::runtime`

## interchange

Format-neutral interchange machinery shared by every exporter and importer.
A **capability table** declares, per concept, what a given format can represent;
`plan_export()` walks a `Project` against that table and returns an
`ExportPlan` carrying a `LossManifest` of everything the format cannot hold.

The seam is deliberately **consent-based and fail-closed**: `run_export()`
refuses a plan whose losses the caller has not accepted **concept by concept**.
There is no force flag, so an export cannot silently discard authored material.
New adapters plug in as format-bound `FormatBoundExportWriter` handles whose
callable is private to `run_export()`. The released callable `ExportWriter`
alias remains available for source compatibility. The plan owns the exact
immutable `Project` snapshot the writer receives, so consent measured on one
revision cannot authorize bytes
captured from another. `run_export()` centrally appends the versioned
`pulp-loss-manifest.json` artifact and reserves that name from adapters.

A census pass records which concepts a project actually uses, so a document that
never uses a lossy concept is reported lossless rather than being flagged on the
format's theoretical limits.

**Depends on:** `timeline`, `timebase`, `runtime`

## dawproject

Reader and writer for the [DAWproject](https://github.com/bitwig/dawproject)
interchange format, implemented directly from the published specification over
pugixml. Ships as two libraries so a consumer can take only what it needs:
`pulp::dawproject-import` and `pulp::dawproject-export`.

Both sides cover the same **bounded linear subset** — flat tracks, beats-timed
clips, inline notes, referenced audio, one tempo and one meter — and both fail
closed outside it. The importer refuses nested groups, warps, seconds-timed
lanes, and unknown elements rather than dropping them. The exporter routes every
unrepresentable concept through the `interchange` consent seam and writes an
in-band loss manifest into the package alongside `project.xml`, so the losses
travel with the file instead of scrolling past in a console.

A track's `<Channel>` is admitted on import only when neutral, and refused by its
own concept when it states a volume or pan. On export a neutral channel is
written so a receiving DAW registers the track at all; that is a structural
requirement of the format, not an export of authored mixer state, which the loss
manifest still reports as dropped.

Media identity is sealed by content hash, and package-relative asset paths are
confined to the package at two layers — a lexical check in the model and a
canonicalizing beneath-the-base check in the loader, which is what catches a
symlink that points outside.

**Depends on:** `interchange`, `timeline`, `audio`, `runtime`


## smf

Standard MIDI File import and export, plus a consent-gated interchange adapter.

**Links:** `pulp::smf-interop` / `pulp::smf-interchange` · **Include prefixes:**
`<pulp/timeline/smf.hpp>`, `<pulp/smf/sysex.hpp>` / `<pulp/smf/interchange.hpp>`

The raw codec library provides both the timeline API and `extract_sysex`.
The extraction header accepts SMF bytes and returns bounded, owned SysEx
frames with track and tick provenance. Its interface uses neither a Timeline
project nor MIDI device types.

Import accepts **format 0 and 1 with a metrical division**, note on/off, and the
tempo, time-signature, track-name, and end-of-track meta events. SMPTE divisions,
format 2, and any other event **fail the import** unless the caller explicitly
opts into ignoring non-note events.

The raw export API strictly rejects unsupported clip/event/time-grid shapes it
visits, but it does not census unrelated project-wide state. The separate
`pulp::smf-interchange` adapter binds SMF to `plan_export()` / `run_export()`.
With exact per-concept consent it can omit unsupported concepts, strip note
modifiers, and approximate tempo ramps as discrete authored-point steps; the
central loss manifest records every such decision. Tick rounding remains under
the raw SMF export option and is never implied by concept consent.

Interchange planning is concept-level. `representable()` says that a concept
kind has format support in isolation; it is not an instance survivor list. For
example, notes inside an accepted dropped absolute clip remain a supported note
concept even though the container loss explains why those instances are
omitted. Only the census-backed adapter provides project-wide loss consent; the
raw codec is not a full-project loss audit.

**Depends on:** `pulp::timeline`, `pulp::runtime`; adapter additionally depends
on `pulp::interchange`


## graph

Graph runtime scaffolding shared by the host binding and the `sequence` adapter.

**Link:** `pulp::graph` · **Include prefix:** `<pulp/graph/...>`

Levelization orders nodes into dependency levels, buffer assignment allocates and
reuses the minimum set of intermediate buffers, and the runtime queue drives
execution. The plan is computed on the control thread and consumed as an
immutable snapshot by the audio thread, so the render path performs no allocation
or graph traversal decisions of its own.

**Depends on:** `pulp::midi`, `pulp::runtime`

## scene

Optional 3D scene surface (Scene3D).

**Link:** `pulp::scene` · **Include prefix:** `<pulp/scene/...>`

Loads glTF 2.0 assets, resolves material keys, and emits render packets for the
GPU path. Bake preflight validates a scene before it reaches the renderer. This
module is independent of the 2D view/canvas stack.

**Depends on:** `pulp::runtime`

## sample_bank_manifest

Sample-bank manifest parsing, split out so a consumer can link it without the
whole audio module.

**Link:** `pulp::sample-bank-manifest` · **Include prefix:** `<pulp/audio/...>`

It has no sources of its own — it compiles `core/audio/src/sample_bank.cpp` and
exposes the matching `core/audio/include` headers. `pulp-audio` PUBLIC-links it,
so every consumer of the audio module already has it in their link closure; the
separate target exists for consumers that want manifest handling alone.

**Depends on:** `pulp::runtime`


## timeline_agent_view

Bounded, versioned read projections for agents and other context-limited
consumers. `AgentView` pins an immutable `timeline::DocumentView`; every read
requires the caller's expected revision and refuses mismatches. The outline is
project/sequence/track/clip sized. Rows carry Merkle content commitments, while
each `omitted` count and SHA-256 covers only the directly omitted authored rows,
so omission counts form a non-overlapping partition of the structural census.

Region pages select clip starts in a half-open window and order them by
`(start, id)`. A cursor is accepted only when its version, revision, sequence,
anchor, exact window bounds, and key identify a member of that same window.
`DirtySet` projection additionally requires an adjacent before/after revision
range ending at the pinned view. That range rejects stale and multi-commit
projections, but it cannot authenticate `DirtySet` origin because the public set
type carries no session-issued provenance token; callers must pair it with the
`CommitResult` that produced it. Removed identities map to their tombstoned
nearest outline owner.

**Link:** `pulp::timeline-agent-view` · **Include prefix:**
`<pulp/timeline_agent_view/...>`

**Depends on:** `pulp::timeline`, `pulp::runtime`

## timeline_editor

Interfaces for building a timeline editor over the document model, plus the edit
vocabulary a gesture speaks.

The module exists so an editor view can show a moving playhead, let a user hear
what they are editing, and hand out the edits a gesture produced — without
linking playback. `SequencerUiHost` is that entire coupling: a view holds one,
and whoever owns audio implements it. A plugin that draws a piano roll over its
own engine implements it itself and never acquires a transport.

Two properties make the split hold, and both are enforced rather than asserted.
Everything crosses the interface by value, so a playhead reading a view is
holding cannot be invalidated when the engine adopts a different compiled
program — it goes stale, never dangling, and `UiPlayhead::program_generation`
is how a view tells the difference. `UiPlayhead::continuity_epoch` answers the
separate question of whether the position moved *continuously* between two
readings: a loop wrap, a seek, and a scrub anchor all break continuity without
recompiling anything, so a view that smooths motion between readings must hold
the newer position outright across a change in this value rather than
interpolating into it. And the vocabulary is document-side:
positions are `timebase` ticks, subjects are `timeline::ItemId`s. Nothing here
describes how audio is produced.
`tools/scripts/timeline_engine_dependency_floor_check.py` holds the module to
that closure over both its includes and its CMake links.

**Link:** `pulp::timeline-editor` · **Include prefix:** `<pulp/timeline_editor/...>`

```cpp
#include <pulp/timeline_editor/sequencer_ui_host.hpp>

using namespace pulp::timeline_editor;

// A view repaints its ruler from a value it owns outright.
const UiPlayhead reading = host.playhead();
if (reading.moving())
    draw_playhead_at(reading.position);

// Smoothing between publishes stops at a continuity break, so a loop wrap
// never draws the playhead sliding backwards through the whole timeline.
if (reading.continuity_epoch == previous.continuity_epoch)
    draw_playhead_at(interpolate(previous.position, reading.position, alpha));
else
    draw_playhead_at(reading.position);

// Clicking a note asks to hear it, in document terms only.
AuditionRequest request;
request.track = track_id;
request.pitch = 60;  // pitch, velocity, channel as timeline::NoteEvent spells them
const AuditionResult result = host.begin_audition(request);
if (result.handle.valid())
    host.end_audition(result.handle);  // on mouse-up
```

Edit intents are the editor's own vocabulary, so intent submission lives on
`SequencerUiHostT<Intent>`, a thin templated shim over the same interface. The
non-template base carries the two duties that do not depend on how edits are
expressed.

`EditIntent` is that vocabulary, and `lower_edit_intent` turns one intent into the
ordinary `timeline::Transaction` that performs it — `Draw` to `InsertClip`, `Erase`
to `RemoveClip`, `Move` and `Resize` both to `MoveClip`, since a resize is a move
whose replacement range changes extent. An intent carries no coordinates, no
button, and no pointer id: a front-end resolves those against its hit metrics
first, so mouse, touch, and pen produce identical transactions by construction.
`EditIntentHost` names the concrete `SequencerUiHostT<EditIntent>` a front-end
submits to. The verbs live at this rung rather than in the document model so the
floor check can reject a reducer or serializer that reaches for one; the model's
floor excludes this module, which is the only direction in which the two rungs
differ.

`TrackEditIntent` is a second channel beside it, for arranging tracks rather than
editing clips, and `lower_track_edit_intent` turns one into the `MoveTrack` that
performs it. It is a separate type rather than added fields on `EditIntent`
because the two name different subjects: a clip intent names a clip inside a
track and carries clip time ranges, while a track intent names a track inside a
sequence and carries an insertion point. Folded together, every clip intent would
carry track-destination fields that are always empty and vice versa, with nothing
in the type able to say which combination is meaningful. `TrackEditIntentHost` is
the matching `SequencerUiHostT<TrackEditIntent>`, so a view that only rearranges
tracks never acquires the clip vocabulary.

Insertion is expressed as "before this track", matching the command, so a
front-end that resolved a drop position to a neighbour need not convert it to an
index. A `std::nullopt` destination means last position — a request, not an
omission, and deliberately not a separate append verb.

```cpp
#include <pulp/timeline_editor/track_edit_intent.hpp>

TrackEditIntent intent;                       // drag `moved` above `neighbour`
intent.sequence_id = sequence_id;
intent.track_id = moved;
intent.expected_before_track_id = current_neighbour_of(moved);
intent.replacement_before_track_id = neighbour;
auto transaction = lower_track_edit_intent(intent, identity);
```

Piano-roll gestures use the sibling `NoteEditIntent` vocabulary. Insert carries
only a replacement note, erase carries only the expected note, and move, resize,
and velocity edits carry both snapshots with the same note identity.
`ValidatedNoteEditIntent::create` checks that shape and the note domain, and
`NoteEditIntentHost` accepts only the validated wrapper. Note intents deliberately
have no transaction lowerer yet: granular
note commands own that later boundary, so this editor API does not disguise an
O(clip) `ReplaceNoteContent` rewrite as an interactive note edit.

`undo_gesture_budget` answers how long a gesture can stream before the document
refuses it, which an editor needs *before* it opens one. A gesture coalesces
every `Update` into a single undo group, that group stays open until its `End`,
and only closed groups are evictable — so the charge accumulates with nothing
able to reclaim it, and past `UndoLimits::max_retained_bytes` the next step comes
back `ConflictCode::UndoFull`: a drag that stops responding rather than one that
degrades. The answer is `max_retained_bytes / step_bytes` and does not depend on
what the undo stack already holds, because a session has one open gesture at a
time, so every group present when one opens is closed and evictable.

```cpp
#include <pulp/timeline_editor/gesture_budget.hpp>

// Priced before the gesture opens, from the step the drag is about to repeat.
const auto budget = undo_gesture_budget(limits.undo, forward, inverse);
if (budget.steps < expected_frames)
    hold_the_edit_locally_and_commit_one_single_on_release();
else
    stream_updates_into_one_open_group();
```

A `GesturePhase::Single` edit is closed on admission and therefore immediately
evictable, so the fallback branch has no step ceiling at all — only undo depth.
This is the undo ceiling alone: `JournalLimits` bounds the same gesture
independently, has no automatic eviction, and can bind first.

`ScriptedUiHost<Intent>` is a host whose playhead is written by the caller and
which keeps what a view emitted, so an editor is testable with no audio and no
mocking framework. It is also a legitimate deployment: an editor embedded in a
tool that only writes files gets a stopped playhead and `Unsupported`
auditions, and stays fully usable.

**Depends on:** `pulp::timeline`, `pulp::timebase`


## timeline_view

Views that draw the document and turn a gesture into an edit intent — the first
consumer of the editor rung rather than another declaration of it.

The rung exists so a view can be built, tested and reasoned about without an
engine. Its floor row admits `timeline_editor`, `timeline`, `timebase`, `view`,
`canvas`, `platform` and `runtime`, and **deliberately omits `playback`**: that
omission is the contract, not an oversight. A view's only coupling toward audio
stays the `SequencerUiHost` interface, so an arranger drawn over somebody else's
engine acquires no transport. Wanting to widen the row to reach `playback` means
wanting a host that implements the seam. It also omits `project_package`, which
keeps storage a sibling rung rather than a base: an editor is proven against a
`serialize_project` round trip, and re-hosting it on a package protocol later is
adapter work above the row.

A view takes **resolved values** — an origin tick, a `px_per_tick`, a resolved
`tolerance_px`, or a `TickProjection`/`PitchProjection` that is already a pair of
scalars with a name. What it does not take is **viewport policy**: an object
owning DPI, zoom or scroll state that the view must keep in sync. That line is
what lets a viewport slice and a view slice proceed concurrently without racing,
and it keeps a view testable headlessly with plain numbers.

**Link:** `pulp::timeline-view` · **Include prefix:** `<pulp/timeline_view/...>`

## playback

The master timeline transport publishes integer-authoritative block snapshots.
Normal blocks contain one `TransportRange`; a block crossing a loop boundary
contains exactly two, with the second range marked as a discontinuity. Timeline
ticks wrap while `MonotonicBeat` remains continuous, so launch and scheduling
intent can use a clock that does not repeat. Forward, backward, and stopped
seeks reanchor only the timeline; they never jump the monotonic clock.

Control-thread changes are published as one coherent `SeqLock` state. The audio
thread consumes that state through allocation-free `begin_block()` calls. A
stopped block still covers the callback's frames while holding both musical
clocks. Loops shorter than the configured maximum block are rejected, which
guarantees one block can cross at most one loop boundary.

Snapshots carry first-block-safe transport and meter change flags, while each
range carries its own tempo and `tempo_changed` flag. This keeps a loop split
across tempo regions faithful when projected into per-range `ProcessContext`s.

`metronome.hpp` schedules bar accents and denominator beats from a compiled
meter map and a transport snapshot. It derives a count-in window from the
meter and tempo maps and renders a decaying click on the live monitor path.
Authored tick bounds use `click_tick_output_offset()` for host projection;
document-sample bounds remain available. `TimelineMonitorSession` refuses
unavailable click channels before applying count-in muting.
See [Playback monitor click](../guides/playback-monitor-click.md).

The recording capture engine can mix a tick-spaced metronome into its monitor
output. Configure it through `CaptureSession` in
`pulp/playback/capture_engine.hpp`, including the output channel, interval and
level. The capture metronome follows the recording transport.

**Link:** `pulp::playback` · **Include prefix:** `<pulp/playback/...>`

```cpp
#include <pulp/playback/transport.hpp>

pulp::playback::MasterTransport transport;
transport.prepare(tempo, {
    .max_buffer_size = 1024,
    .initially_playing = true,
});

pulp::playback::TransportSnapshot block;
transport.begin_block(512, block);
for (std::uint8_t i = 0; i < block.range_count; ++i) {
    schedule(block.ranges[i]);
}
```

Plugin/host adapters include
`<pulp/format/playback_context_projection.hpp>` to project a range into the
public `ProcessContext`. That header is the only lossy tick-to-double boundary;
`core/playback` does not depend on format, host, or view code.

The optional backend-neutral `TempoSyncSource` lets `MasterTransport` consume a
session tempo/beat mapping at the output boundary without putting device state
in the timeline document. Its host-time overload accepts an opaque timestamp
tagged by the producing source, preserves precise fractional ticks, and fails
closed when the token belongs to another clock domain or the source is
unavailable. The desktop adapter's realtime-safe `output_host_time()` reads
Link's platform clock and adds device/output latency before producing that
token. A developer can compile the desktop `pulp::ableton-link` adapter from
source with `PULP_ENABLE_ABLETON_LINK=ON` and an out-of-tree
`PULP_ABLETON_LINK_SDK_DIR`; that SDK-backed target is never installed or exported.

The module also compiles immutable `PlaybackProgram` snapshots off the audio
thread. A request carries one immutable Project snapshot, its external document
revision, a precompiled tempo map, and an explicit dirty-track set. Clean
`TrackProgram` objects retain shared-pointer identity while dirty tracks receive
a newer generation; revisions skipped by request coalescing are valid.
Sparse per-track policy deltas select an available provider and whether a stable
shell carries state by ItemId or resets it on stateless adoption. Omitted tracks
retain their published policy, and coalescing merges deltas with latest-track
wins before publication.
The compiler currently accepts arrangement payloads only: launcher/external-input
selections and availability bits are rejected until those provider programs exist.
`DeferredCompileExecutor` advances bounded slices from an idle/UI pump and
`WorkerCompileExecutor` supplies the native background lane, with an explicit
unsupported stub in threadless builds.

`AutomationProgram` separately compiles one immutable automation lane against
the exact shared tempo map. It retains tick endpoints so curved values stay in
musical time across tempo ramps while also storing sample-domain knots for
cursor traversal. A nonzero compile-time instance token distinguishes immutable
programs even when a caller accidentally reuses a generation.
`AutomationCursor` is an allocation-free, single-audio-thread
renderer over the transport's one or two half-open ranges. It emits immediate
or linear-ramp plain-domain control points into a caller-owned span. Selection
work and output are bounded by that explicit capacity. Range seeds and unique
in-range authored knots are mandatory; remaining capacity deterministically
refines continuous spans without erasing authored topology. The cursor reseeds
on loop/seek/adoption and rejects tempo-map or monotonic-generation mismatches.
`TrackAutomationProgram` validates one compiler-supplied track grouping and
retains its exact tempo-map and lane-program owners in lane-ItemId order. The
grouping rejects duplicate lane identities and duplicate device-parameter
targets while allowing unchanged lanes to retain older generations and instance
tokens. It is compiled playback data, not proof of Timeline document
attachment; `PlaybackProgramCompiler` owns authored-lane dirty tracking and
reuse decisions.
This layer deliberately does not know graph nodes or `ParameterEventQueue`; a
host binding must aggregate all lanes for a device, apply one global queue
budget, and inject one batch.

MediaRef clips use an immutable `DecodedAudioAssetPool`. Complete WAV bytes can
be decoded into this pool through the bounded no-file-I/O decoder (a truncated
WAV is refused here, since the timeline assumes its declared length), then the
ordinary incremental compiler lowers source ranges, musical or absolute clip
placement, gain, and fades into each `TrackProgram`. The renderer uses bounded
64-tap, 512-phase Kaiser-windowed sinc sample-rate conversion so media retains
its native wall-clock speed while strongly suppressing out-of-band content
before downsampling. Program compilation builds and shares one immutable
kernel per source/target rate pair; equal-rate media keeps an exact bypass.
Musical anchoring uses the tempo map for placement and extent but does not
silently introduce warp or time-stretch. Missing media, metadata mismatches,
invalid ranges, and capacity excesses reject compilation.

`ArrangementAudioRenderer::process()` consumes the same pinned
`PlaybackProgram` and the transport's complete zero/one-wrap snapshot. It
clears output, mixes arrangement-selected tracks in deterministic ItemId order,
zero-fills stops and source EOF, applies gain and linear fades sample-exactly,
and performs no allocation or lock on the audio thread. Mono sources duplicate
to wider output; multichannel sources average to mono or map like-numbered
channels. Float sums are not clipped or normalized by the engine.

At an audio callback boundary, one `PlaybackProgramBlockLatch` pins the whole
program for the block. Every `StableRendererShell` consults that same pin,
adopts only a newer generation for the same ItemId, and carries its small cursor
snapshot through a `SeqLock`.

Dirty arrangement tracks also compile their note clips into immutable,
tempo-map-resolved event streams. `ArrangementNoteRenderer` consumes the same
block pin plus the transport's one or two half-open ranges and emits
sample-offset MIDI without a graph audio node. Call `prepare()` off the audio
thread to reserve its bounded output buffer; `process()` is guarded by
`ScopedNoAlloc`. The output preserves authored 16-bit note velocity in a native
MIDI-2 UMP sidecar and provides a MIDI-1 compatibility mirror; capacity is
preflighted so a physical event appears in both lanes or neither. Note-offs
precede note-ons at equal samples. Program adoption,
seek, loop wrap, and stop release active notes and reset the cursor; Phase 1 does
not chase a note whose onset precedes the new range. The transport snapshot and
program must name the same compiled tempo-map identity, and overlapping logical
notes on one channel/pitch are reference-counted so the physical note-off waits
for the last overlap. Timeline commands and persistence preserve the clip gain
and fade properties consumed by the audio compiler.

`capture_engine.hpp` is the bounded realtime recording boundary. `prepare()`
allocates fixed take slots, audio storage, MIDI storage, and command/event
queues from caller-supplied limits; `process()` only mutates those prepared
buffers. Completed handles stay immutable until an explicit `ReleaseTake`.
Control-side code drains events, copies captured data, and surfaces queue or
capacity failures from `CaptureEngineStats`.

`recording_commit.hpp` seals captured or retrospective audio into WAV bytes, a
content-hashed `MediaAsset`, a `Take`, and ordered ordinary Timeline commands.
`midi_capture_materializer.hpp` converts captured MIDI frames through the exact
capture-rate `CompiledTempoMap` into note content while retaining MPE expression
as a sidecar. Applications submit the resulting commands through
`DocumentSession` and publish media bytes separately; the callback never edits
the project or journal.

## sequence

Format-facing integration for publishing an immutable timeline playback program
as a Pulp processor.

**Link:** `pulp::sequence` · **Include prefix:** `<pulp/sequence/...>`

`SequenceProcessor` adapts a caller-owned `PlaybackProgramStore` to
`pulp::format::Processor`. It projects host transport into timeline ticks and
executes the compiled track graph for VST3, AU, or CLAP adapters. It does not
own project editing, playback compilation, media resolution, a plugin host,
device I/O, or an editor.

```cpp
#include <pulp/sequence/sequence_processor.hpp>

pulp::playback::PlaybackProgramStore programs;
pulp::sequence::SequenceProcessor processor(programs);
```

This is deliberately a heavier boundary than the engine-only
`pulp::timebase`/`pulp::timeline`/`pulp::playback` stack: linking it also brings
the format, graph, and state integration needed by a plugin processor. Publish
compatible immutable programs from a control or worker thread; the audio
callback only consumes the current program and host transport.

## format

Plugin format adapters — write your plugin once, deploy to 9 formats.

**Link:** `pulp::format` · **Include prefix:** `<pulp/format/...>`

The same module exposes `ProcessorNodeInstance` and
`Processor::process_block(ProcessBlock&)` for retained native processors inside
a `SignalGraph`. A processor that declares
`consumes_audio_rate_modulations` receives borrowed, preallocated
`AudioRateModulationView` lanes through that hook. This in-process path does not
change the hosted format adapters' sparse parameter-event contracts.

In a tree configured with `PULP_UI_FROM_VELLUM_IN_TREE`, `pulp::format-core` is
built with `PULP_FORMAT_LEGACY_VIEW=0`, set PUBLIC so its consumers compile in
the same mode: `Processor`'s view hooks keep their vtable slots under reserved
names, and no format-core source reaches Pulp's view headers.
`pulp::format-view` keeps its name and archive but holds no ViewBridge code;
it links the Vellum editor adapter (`pulp::vellum`: `ViewProcessor<>`,
`ViewEditorFactory`, the Updates settings group) and the CLAP adapter without
its ViewBridge GUI extension (`pulp::format-clap-core`), so `pulp::format`
still names both halves.

### Writing a plugin

```cpp
#include <pulp/format/processor.hpp>

class MyPlugin : public Processor {
public:
    PluginDescriptor descriptor() const override {
        return {
            .name = "MyGain",
            .manufacturer = "MyCompany",
            .bundle_id = "com.myco.gain",
            .version = "1.0.0",
            .category = PluginCategory::Effect,
        };
    }
    
    void define_parameters(state::StateStore& store) override {
        store.add_parameter({.id = gain_id_, .name = "Gain", .unit = "dB",
                             .range = {-60.0f, 12.0f, 0.0f}});
    }
    
    void prepare(const PrepareContext& context) override {}
    
    void process(audio::BufferView<float>& audio_output,
                 const audio::BufferView<const float>& audio_input,
                 midi::MidiBuffer& midi_in, midi::MidiBuffer& midi_out,
                 const ProcessContext& ctx) override {
        float gain = db_to_linear(state().get_value(gain_id_));
        for (std::size_t ch = 0;
             ch < audio_output.num_channels() && ch < audio_input.num_channels();
             ++ch) {
            auto in = audio_input.channel(ch);
            auto out = audio_output.channel(ch);
            for (std::size_t i = 0; i < out.size(); ++i) {
                out[i] = in[i] * gain;
            }
        }
    }

private:
    state::ParamID gain_id_ = 1;
};
```

This single class automatically works as VST3, AU, CLAP, LV2, AAX, Standalone, WAM, and WCLAP.

### Supported formats

| Format | Status | Notes |
|--------|--------|-------|
| AAX | ✓ Usable | Requires developer-supplied Avid SDK |
| AU v2 | ✓ Usable | macOS only, via AudioUnitSDK |
| AU v3 | ✓ Usable | macOS + iOS (always runs sandboxed as `.appex` extension) |
| CLAP | ✓ Stable | First-class — modulation, WebView, note expressions |
| LV2 | ✓ Usable | Linux plugin format |
| Standalone | ✓ Stable | Desktop app with audio settings, test signal |
| VST3 | ✓ Stable | Full parameter sync, state, editor resize |
| WAM | ✓ Experimental | Web Audio Module (browser) |
| WCLAP | ✓ Experimental | Web CLAP (browser) |

### Other format features

| Feature | Header | Description |
|---------|--------|-------------|
| ARA | `ara.hpp` | Audio Random Access document-controller scaffold and SDK-gated companion-factory hooks |
| Host Detection | `host_type.hpp` | `detect_host_type()` → Logic, Reaper, Ableton, etc. |
| Runtime Context | `runtime_context.hpp` | `Processor::runtime_context()` → wrapper format, embedding, host (see `runtime-environment.md`) |
| Settings Panel | `settings_panel.hpp` | Audio/MIDI device selector with test signal and meters |
| ViewBridge | `view_bridge.hpp` | Editor-view lifecycle: `create_view()`, `on_view_{opened,closed,resized}`, multi-view attach (editor + inspector + remote). See `docs/guides/view-bridge.md`. |

The SDK-facing `Processor` and host-side `PluginSlot` surfaces share the
[node ABI policy](./node-abi.md): virtual methods are append-only within a node
ABI generation, and new optional behavior should prefer additive descriptor
capabilities over new virtual methods.

---

## host

The host module owns plugin hosting and the `SignalGraph` binding. `pulp::host` links `pulp::format-core`, not the `pulp::format` umbrella, so a host consumer does not inherit Pulp's view stack; link `pulp::format` for the format adapters and the editor bridge. Its bounded
sample-region surface declares scalar kernels, explicit `UnitDelay` causal
boundaries, promoted parameter contracts, and immutable prepared snapshots.
`SampleRegionExecutionDomain` prevents an old binding and a newly adopted
binding from executing concurrently; exact state identities may be retained,
while changed identities start fresh. Regions lower through the same canonical
executor used by the graph and `BakedGraphProcessor`, including signed
`.pulpbake` verification and re-proof on load.


Plugin *hosting* — the mirror of `format`. Load VST3 / AU / CLAP / LV2
plug-ins, wire them into a DAG, and process audio through the chain.

| Feature | Header | Description |
|---------|--------|-------------|
| Scanner | `pulp/host/scanner.hpp` | Walk system plug-in paths; return `PluginInfo` |
| PluginSlot | `pulp/host/plugin_slot.hpp` | Uniform load/prepare/process interface over every format |
| SignalGraph | `pulp/host/signal_graph.hpp` | DAG topology, retained in-process `ProcessorNodeInstance` insertion, and [configurable levelized routing](../guides/parallel-mixer-routing.md) |
| Mixer routing | `pulp/host/mixer_routing.hpp` | Evaluate pre-fader and post-fader gain and resolve strip audibility for a session's solo state |
| Custom-node descriptor registry | `pulp/host/custom_node_type.hpp` | Versioned custom-node identity, lifecycle/callback admission, deterministic metadata enumeration, and graph reachability. See [DSPX-01 descriptor contract](../guides/dspx01-descriptor-registry.md) |
| Sample-region proof | `pulp/host/sample_region_proof.hpp` | Typed bounded resource proof and hostile parser-shape refusal for sample-region descriptors. See [sample-granular graphs](../guides/sample-granular-graphs.md) |
| Custom-node diagnostics | `pulp/host/custom_node_diagnostics.hpp` | Bounded owned reports from an actual graph instance, qualified by graph generation and serialized against lifecycle changes. See [query contract](../guides/custom-node-diagnostics.md) |
| Bake | `pulp/host/baked_graph_processor.hpp` | Freeze a lowerable `SignalGraph` into an optimized `BakedGraphProcessor` (bit-identical to the live graph). `bake()` is the in-process (trusted) path |
| Baked codec | `pulp/host/baked_codec.hpp` | Signed on-disk `.pulpbake` artifact: `write_baked_signed` + verify-before-parse `load_baked` (Ed25519 trust-set, bounded parse). See [signal-graph](signal-graph.md#baking-a-graph-to-a-shippable-artifact) |

All four format loaders (CLAP, VST3, AU, LV2) are implemented in
`core/host/src/plugin_slot_*`: each opens the bundle, resolves the
format's factory/descriptor, and wires the host-side PluginSlot onto
the format's real processing entry point. Feature coverage varies per
format (parameter automation, MIDI routing, editor views, and state
serialization are each at different stages); see the per-format
source files for the current scope. If an SDK is not compiled in at
configure time (for example, AU on Linux), the matching case in
`PluginSlot::load()` logs a warning and returns `nullptr`. See
[hosting guide](../guides/hosting.md) and
[signal-graph reference](./signal-graph.md).

---

## canvas

2D drawing with GPU acceleration and smart text layout.

**Link:** `pulp::canvas` · **Include prefix:** `<pulp/canvas/...>`

### Drawing

```cpp
void MyWidget::paint(Canvas& canvas) {
    // Background
    canvas.set_fill_color(Color::rgba8(30, 30, 40));
    canvas.fill_rounded_rect(0, 0, width, height, 8);
    
    // Gradient fill
    const Color colors[] = {Color::rgba8(80, 120, 255), Color::rgba8(40, 60, 180)};
    const float positions[] = {0.0f, 1.0f};
    canvas.set_fill_gradient_linear(0, 0, 0, height, colors, positions, 2);
    canvas.fill_rect(10, 10, width - 20, 4);
    canvas.clear_fill_gradient();
    
    // Text
    canvas.set_fill_color(Color::rgba8(220, 220, 230));
    canvas.set_font("Inter", 14);
    canvas.fill_text("Hello Pulp", 10, 30);
    
    // Image
    canvas.draw_image_from_file("icon.png", x, y, 32, 32);
}
```

**Backends:** Skia Graphite (GPU — Metal/Vulkan/D3D12) or CoreGraphics (macOS/iOS native).

### TextShaper — measure once, reflow forever

Inspired by [Cheng Lou's PreText](https://github.com/chenglou/pretext). The expensive text measurement runs once; resizing uses just arithmetic.

```cpp
#include <pulp/canvas/text_shaper.hpp>

TextShaper shaper;
auto prepared = shaper.prepare("Long text that wraps...", "Inter", 14);

// On every resize — pure arithmetic, no font calls:
auto layout = shaper.layout(prepared, container_width);
// layout.line_count, layout.total_height, layout.lines[i].text

float height = shaper.measure_height(prepared, 300.0f);  // Fast
```

**CMake option:** `PULP_TEXT_SHAPING` — ON with GPU (real HarfBuzz metrics via Skia), OFF without (character-width estimation). Same API either way.

### Other canvas features

| Feature | Header | Description |
|---------|--------|-------------|
| Attributed String | `attributed_string.hpp` | Rich text spans — mixed font, color, weight per range |
| View effects | `view_effect.hpp` | Per-view GPU post-processing: blur, bloom, vignette, chromatic aberration, EffectChain |
| Image Convolution | `image_convolution.hpp` | `ImageConvolutionKernel::gaussian_blur_5().apply(pixels, w, h)` |
| Rectangle List | `rectangle_list.hpp` | Clip regions with add/subtract/intersect for dirty tracking |
| SVG | `svg.hpp` | Load and render SVG vector graphics via nanosvg |
| SDF text | `sdf_atlas.hpp` | Single-channel signed distance field glyph atlas for resolution-independent GPU text. See [docs/reference/sdf-text.md](./sdf-text.md). |
| MSDF text | `msdf_atlas.hpp` | Multi-channel SDF atlas scaffold with `median(r,g,b)` sampler plumbing; current generator emits equal RGB placeholder distances until `msdfgen` is wired. |
| PSDF text | `psdf_atlas.hpp` | Pseudo-SDF variant with vector-fallback helper for extreme zoom. |
| SDF effects | `sdf_effects.hpp` | Host-side design-token presets for outline / shadow / glow / bevel; visible rendering waits for the SkSL-backed SDF text draw path. |
| SDF atlas cache | `sdf_atlas_cache.hpp` | Frame-based LRU glyph sharing across `fill_text_sdf` call-sites with dirty-rect upload hints. |
| Path → SDF | `path_to_sdf.hpp` | Runtime EDT of a binary mask to produce an SDF for procedural shapes. |

---

## view

Full widget toolkit with CSS-inspired layout and JS scripting.

**Link:** `pulp::view` · **Include prefix:** `<pulp/view/...>`

`pulp::view` is the full compatibility target and links native widgets, the JS
runtime bridge, and (when `PULP_BUILD_WEBVIEW=ON`) the optional
`pulp::view-webview` backend. A fully native scripted UI that uses
`ScriptedUiSession`, `WidgetBridge`, or `@pulp/react` but must not load a browser
runtime should link `pulp::view-native`; `pulp_add_plugin(... NATIVE_UI)` selects
that composition for every requested format and uses
`pulp::standalone-native` for Standalone. `pulp::standalone-contract` is the
standalone app without any view layer, which `pulp_add_plugin(... UI <package>)`
links for Standalone: it opens the package's editor through the editor-host
contract and carries no Pulp view, canvas, render or Dawn code. `pulp::view-native` is a composition
over `pulp::view-platform`, which holds the native scripted view stack and the
one `detect_webview_backend()` definition with no audio, MIDI or
recognition-pack dependency; the `pulp::view-native` umbrella adds
`pulp::view-audio` and `pulp::design-import-audio-pack`. `pulp::view` links
`pulp::view-platform` too. The detector reports `"none"` until
`pulp::view-webview` installs the per-OS answer, so a composition without
WebView reports `"none"` on every OS. Baked UI code that constructs `View`
trees directly and does not evaluate JS can link `pulp::view-core`.

`pulp::view-core` links no audio, signal or host target. The audio-dependent
widgets are in `pulp::view-audio`, which links `pulp::audio`, `pulp::signal`
and `pulp::midi` but never `pulp::host`:
- meters, waveform and spectrum visualizers;
- the EQ curve;
- the audio inspector and MIDI binding;
- the plug-in manager panel;
- the waveform GPU helpers.

Both view umbrellas link `pulp::view-audio`. A target that links only
`pulp::view-core` and uses one of those widgets adds `pulp::view-audio`.

Pulp's plug-in host and editor tooling is in `pulp::view-tooling`, which links
`pulp::view-core` (and `pulp::view-script` when JS is enabled):
- the component inspector (`ViewInspector`, `InspectorWindow`);
- `EditorBridge`;
- `ScriptInspectorBridge`, the runtime-inspector bridge;
- the platform plug-in editor hosts (macOS, iOS, Windows, Linux), the
  `PluginViewHost` factory and `PluginViewHost::create()`;
- `PluginFrameRenderer`, the frame pipeline the Windows and Linux editor hosts
  share.

`pulp::view` and `pulp::format-view` link it; `pulp::view-core`,
`pulp::view-script` and `pulp::view-native` do not. The `HostParamSurface`
and `HostActionSurface` contracts and the StateStore adapter
`StateStoreHostParamSurface` are in the [data plane](#dataplane)
(`<pulp/dataplane/host_surfaces.hpp>`, `<pulp/dataplane/host_param_surface.hpp>`);
the `<pulp/view/...>` spellings forward to them. The abstract `PluginViewHost` class
(`<pulp/view/plugin_view_host.hpp>`) also stays in `pulp::view-core`, so a view
tree reaches its host without the kept layer; creating a platform host needs
`pulp::view-tooling`. `view_type_name()` (`<pulp/view/inspector_facts.hpp>`, view-core) is the
type classification `ViewInspector::type_name()` reports.

A `ScriptedUiSession` carries a runtime-inspector port only when one was
installed before it was constructed. Call
`pulp::view::install_script_inspector_bridge()` before building the UI, then
read the bridge with `pulp::view::script_inspector(session)`; both are in
`<pulp/view/script_inspector_bridge.hpp>`. A Standalone built with the
`dev.pulp.runtime/evaluate@1` control capability installs it automatically.

`GraphEditorView` (`<pulp/view/widgets/graph_editor_view.hpp>`), which draws and
edits a host `SignalGraph`, is the one view widget that depends on
`pulp::host`. It lives in its own target, `pulp::view-graph-editor`, which none
of the view umbrellas link, so an ordinary view or plug-in UI never pulls in
the plug-in host stack. Link `pulp::view-graph-editor` to use it. It is not
built on iOS, where `pulp::host` is absent. An installed-SDK consumer that
previously reached `GraphEditorView` through `Pulp::host` now links
`Pulp::view-graph-editor` instead.

### Creating a UI

```cpp
#include <pulp/view/widgets.hpp>

auto root = std::make_unique<Panel>();
root->set_background_token("bg.surface");

auto knob = std::make_unique<Knob>();
knob->set_label("Gain");
knob->set_value(0.5f);
knob->on_change = [&](float v) { store.set_value(gain_id, v); };
root->add_child(std::move(knob));

auto meter = std::make_unique<Meter>();
meter->set_orientation(Meter::Orientation::vertical);
root->add_child(std::move(meter));
```

### Available widgets (30+)

#### Controls

| Widget | Description |
|--------|-------------|
| Checkbox | Boolean on/off control rendered as a checkmark box |
| ComboBox | Drop-down menu for selecting one option from a list |
| Fader | Vertical or horizontal slider for continuous parameter control |
| Knob | Rotary control for parameters like gain, frequency, resonance |
| TextButton | Clickable button with a text label — supports toggle mode |
| TextEditor | Single or multi-line text input with native keyboard movement, selection, copy/paste, undo, IME, and grapheme-safe UTF-8 editing |
| Toggle | Two-state switch control for enabling/disabling features |

##### TextEditor Behavior

`TextEditor` is the SDK-level text-entry control used by native views, imported
HTML `<input>`, and imported `<textarea>` controls. It implements platform-style
caret movement and selection by default: character, word, line, document, page,
and Shift-selection variants; word/line delete shortcuts; double-click word
selection with word-granular drag extension; triple-click line selection in
multi-line mode; standard Cut/Copy/Paste/Select All context menus; and
mouse/trackpad scrolling for multi-line fields.

Text positions are stored as UTF-8 byte offsets for host/IME compatibility, but
editing commands snap those offsets to grapheme-cluster boundaries. This keeps
emoji, combining marks, flags, and ZWJ sequences from being split by arrow keys,
Backspace/Delete, hit testing, or selection expansion.

Applications can tune text-field policy without forking key handling:
`read_only` allows focus, navigation, selection, and copy while blocking
mutation; `View::set_enabled(false)` disables interaction entirely;
`tab_behavior` chooses focus traversal, literal tab insertion, commit callback,
or consume/ignore behavior;
`multi_line_return_behavior` chooses Return/Shift-Return behavior; `max_length`
counts grapheme clusters; `paste_sanitizer` handles paste-only cleanup;
`input_filter` sanitizes typed and pasted insertion text; and `validator`
accepts or rejects a whole-buffer candidate before an edit lands.
`line_ending_policy` normalizes, strips, or preserves inserted line endings
where the control shape allows it. `clipboard_policy` can disable clipboard
traffic entirely or explicitly allow password contents to leave the field.
Password fields mask display text and disable selected-text export, copy, and
cut by default unless `allow_password_clipboard` or
`ClipboardPolicy::allow_password_contents` is enabled.

Programmatic `set_text()` is a host/state-sync operation, so it clears the
editor undo stack instead of recording a user-edit undo entry. Use
`set_caret_pos()`, `set_selection()`, `selection_anchor()`,
`selection_active()`, and `selection_range()` when a host, importer, IME, or
test needs explicit caret/selection control; all public offsets are clamped to
grapheme boundaries.

#### Containers

| Widget | Description |
|--------|-------------|
| ConcertinaPanel | Accordion-style stacked panels — expand one section, collapse others |
| Panel | Basic container with optional background, border, and layout |
| ScrollView | Scrollable viewport for content larger than the visible area |
| SplitView | Resizable split between two child views with a draggable divider |
| TabPanel | Tabbed container — switch between child views via tab bar |
| Toolbar | Horizontal or vertical bar of buttons, toggles, separators, and custom views |

#### Data display

| Widget | Description |
|--------|-------------|
| Breadcrumb | Navigation trail showing the current location in a hierarchy |
| FileBrowser | File system browser with navigation, filtering, and selection |
| FileTree | Hierarchical file/folder tree with expand/collapse |
| Label | Static text display with font, color, and alignment options |
| ListBox | Scrollable list of selectable items with virtual rendering for large datasets |
| PropertyList | Two-column key/value editor for inspector-style property panels |
| TableListBox | Sortable, scrollable table with column headers and row selection |
| TreeView | Hierarchical data display with expand/collapse and lazy loading |

#### Audio visualization

`VisualizationBridge` is the reusable audio-to-UI pipeline for custom native or
WebView visualizations. Call `configure()` off the audio thread, then
`process()` from the callback; the callback only performs fixed-capacity SPSC
capture and metering. Exactly one UI thread calls bounded `poll()` to perform
FFT analysis, then uses the cheap snapshot-only `peek_spectrum()` and
`peek_waveform()` reads. Spectrum snapshots are finite, sequence-stamped, and
power-averaged across channels, so swapping left/right or reversing one
channel's polarity does not change the display. The configured channel layout
is invariant: mismatched blocks are metered but not captured. Stop the audio
producer and UI consumer before `configure()` or `reset()`.
Set `max_frames_per_poll` when a UI needs a stricter per-tick analysis budget;
zero still consumes no more than the frames visible when `poll()` begins.
A display that polls from its frame tick, possibly slower than the hop rate,
should set `backlog_policy = VisualizationBacklogPolicy::latest_window`: each
poll then consumes the whole backlog, skips anything older than one analysis
window, and publishes the newest spectrum, instead of lagging until the capture
tap overflows and the analysis resets. The default `in_order` policy keeps
every hop.
The legacy `read_spectrum()` and `read_waveform()` snapshot reads remain
available. The behavioral compatibility break is that `process()` no longer
performs FFT/waveform work or publishes those snapshots. Existing callers must
now explicitly schedule UI-owned `poll()` before reading updated data.

| Widget | Description |
|--------|-------------|
| CorrelationMeter | Displays stereo phase correlation from -1 (out of phase) to +1 (mono) |
| EqCurveView | Interactive frequency response curve for parametric EQ — drag handles to edit bands |
| Meter | Peak/RMS level meter with configurable ballistics and clip indicators |
| MultiMeter | Multiple level meters side-by-side for multi-channel monitoring |
| SpectrogramView | Rolling time-frequency heatmap showing spectral content over time |
| SpectrumView | Spectrum analyzer on a log-frequency axis with built-in lock-free analysis (window, FFT size, overlap, level mode) |
| WaveformView | Audio waveform display with zoom, selection, and playhead |
| XYPad | Two-dimensional control surface for parameters like pan/width or filter freq/res |

#### Specialized

| Widget | Description |
|--------|-------------|
| CanvasWidget | Custom-drawn view — override `paint()` to draw anything with the Canvas API |
| CodeEditor | Syntax-highlighted text editor with line numbers, designed for script editing |
| ColorPicker | HSV color selector with hue ring, saturation/value square, and hex input |
| FileDropZone | Drop target that accepts files dragged from the OS file manager |
| ImageView | Display raster images (PNG, JPEG) with optional scaling and aspect ratio |
| LassoComponent | Rubber-band marquee selection tool for selecting multiple items by dragging |
| LiveConstantEditor | In-app slider overlay for tweaking magic numbers during development |
| MidiKeyboard | Interactive piano keyboard — click to play notes, highlight active voices |
| PresetBrowser | Factory/user preset list with next/prev navigation and search |
| SplashScreen | Timed overlay window for branding or loading screens on app startup |
| SpriteStrip | Filmstrip-based control rendered from a sprite sheet image |
| WaveformEditor | Editable waveform display for drawing custom oscillator shapes |

### Layout — Yoga flexbox + CSS Grid

```cpp
// Flexbox
root->style().set_flex_direction(FlexDirection::Row);
root->style().set_gap(8);

knob->style().set_flex_grow(1);
meter->style().set_width(40);
meter->style().set_height_percent(100);
```

### Theming — design tokens

```cpp
Theme theme;
theme.colors["bg.surface"] = Color::rgba8(25, 25, 35);
theme.colors["control.accent"] = Color::rgba8(80, 130, 255);
theme.colors["text.primary"] = Color::rgba8(220, 220, 230);

// Widgets resolve tokens automatically:
canvas.set_fill_color(resolve_color("bg.surface"));
```

### Design import

Per-source parsers under `core/view/src/design_import_*.cpp` translate
external designs into Pulp's import IR for `pulp import-design`.
`design_import_designmd.cpp` parses Google's DESIGN.md format
(YAML-frontmatter + Markdown body) into a DTCG `tokens.json`;
yaml-cpp (MIT, vendored via CMake FetchContent) provides the
frontmatter parse. See [`reference/imports/designmd.md`](imports/designmd.md).

The design subsystem is three link targets. `pulp::design-ir` is the
header-only DesignIR value model (`design_ir.hpp`, `design_source_types.hpp`);
view-core links it, so generic widgets can carry IR values. `pulp::design-import`
holds the importers and codegen above view-core and is built only with
`PULP_ENABLE_DESIGN_IMPORT=ON`; code that calls an importer or the IR JSON
round-trip (`design_ir_io.hpp`) without the JS runtime links it alongside
`pulp::view-core`. `pulp::design-import-audio-pack` is the built-in Pulp Figma
Library of audio controls for the recognition resolver
(`recognition_resolver_with_builtin_library()`). `pulp::view` and
`pulp::view-native` link all three when design import is enabled.

### JS-scripted UI

Write your plugin UI in JavaScript. Live hot reload is validated in the macOS
standalone development host; plugin targets can load the same `UI_SCRIPT`, but
live reload is not yet guaranteed across hosts:

```javascript
// plugin-ui.js
const knob = new Knob({ label: "Gain", param: "gain" });
const meter = new Meter({ orientation: "vertical" });
document.body.append(knob, meter);
```

**Engines:** QuickJS (default, lightweight), JavaScriptCore (Apple, fast JIT), V8 (full ES2024)

### Accessibility

VoiceOver (macOS + iOS), UIA (Windows), AT-SPI (Linux). Widgets declare their role and Pulp maps to platform accessibility APIs.

```cpp
knob->set_access_role(AccessRole::slider);
knob->set_access_label("Gain");
```

A slider reads its value from its value interface, which takes priority over
`set_access_value()`. Use `set_access_value()` for widgets with no other value
source, such as a combo box's selected item.

---

## osc

Open Sound Control messaging for networked audio control.

**Link:** `pulp::osc` · **Include prefix:** `<pulp/osc/...>`

```cpp
#include <pulp/osc/osc.hpp>
#include <pulp/osc/bundle.hpp>

// Send
pulp::osc::Sender sender;
sender.connect("192.168.1.100", 9000);
sender.send(pulp::osc::Message("/synth/freq").add(440.0f));
sender.send(pulp::osc::Message("/synth/gate").add(1));

// Receive
pulp::osc::Receiver receiver;
receiver.listen(9000, [](const pulp::osc::Message& msg) {
    if (msg.address == "/synth/freq")
        set_frequency(msg.get_float(0, 440.0f));
});

// Bundle
pulp::osc::Bundle bundle;
bundle.add(pulp::osc::Message("/synth/freq").add(880.0f));
sender.send(bundle);
```

Supports bundles with timetags, the optional OSC RGBA colour tag (`r`), raw datagram sends, and address pattern matching (`*`, `?`, `[...]`, `{a,b}`) through receiver routes.

### Binding OSC addresses to parameters

`OscParameterMap` binds incoming OSC addresses to plugin parameters, with a
learn mode — the OSC counterpart of `pulp::state::MidiParameterMap`. A mapping
targets a `pulp::state::ParamID`, the same id a timeline `DeviceParameterTarget`
carries, so OSC, MIDI, and authored automation address one parameter space.

```cpp
#include <pulp/osc/osc_parameter_map.hpp>

pulp::osc::OscParameterMap map;
map.set_mapping("/track/1/fader", kGain);                       // literal address
map.set_mapping("/track/*/mix", kMix, {0.0f, 1.0f, 0.25f, 0.75f});  // pattern + window
map.arm_learn(kCutoff);   // the next incoming address binds to kCutoff

// On the thread dispatching OSC messages:
map.pump();
map.handle_message(store, msg);
```

An `OscMapScale` declares both the range the surface sends (`in_min`..`in_max`)
and the normalized [0, 1] window it drives (`out_min`..`out_max`); input is
clamped to the incoming range and `out_min > out_max` inverts. Mappings live in
fixed-capacity storage, and a literal address dispatches by byte compare without
touching the heap — wildcard patterns route through `address_matches`, which
carries no such guarantee and must not be driven from the audio thread.

Because the binding lives in the interface of `pulp::osc`, the module links
`pulp::state` publicly. The dependency runs protocol → parameter model, keeping
`pulp::state` free of socket code.

---

## native-components

The language-neutral C ABI for opt-in native-language audio components (Rust
first, also C / Zig / generated DSP). A C++ `Processor` adapter owns a
source-built native DSP core through this private, C-shaped FFI.

**Link:** `pulp::native-components` · **Include prefix:** `<pulp/native_components/...>`

```cpp
#include <pulp/native_components/native_core.h>   // the canonical C contract
#include <pulp/native_components/native_core.hpp>  // optional C++ sugar (hash, asserts)
```

The header carries POD structs with leading `size`/`abi_version`, opaque
instance handles, status codes, host-owned borrowed buffers, a sorted
parameter-event view, an opaque versioned state span, and explicit
suspend/resume/reset lifecycle — embodying the twelve forward-compatibility
decisions in [native-components reference](native-components.md). It has **no
Rust dependency**: the module builds on every platform, and the opt-in Rust
staticlib lane lives behind the `PULP_BUILD_NATIVE_COMPONENT_RUST_TESTS` CMake
option (OFF by default).

This is the *Processor-level* FFI, deliberately independent of `SignalGraph`.
The module also ships the public `pulp_node_v1` node ABI (`pulp_node_v1.h`) for
custom graph nodes; its `NativeCoreProcessor` adapter lives in `pulp::format`, and
signed dynamic node-pack loading lives in `pulp::host` (`node_pack.hpp`). See
[node-abi](node-abi.md) for the `pulp_node_v1` contract and node packs.

---

## render

GPU surface management — you rarely use this directly. Canvas and View handle it.

| Feature | What It Does |
|---------|-------------|
| Dawn/WebGPU | Cross-platform GPU abstraction (Metal, Vulkan, D3D12, OpenGL) |
| GPU Compute | Experimental batch processing for >64K element workloads |
| Skia Graphite | 2D rendering on top of Dawn — what Canvas uses internally |

---

## gpu_audio

**Experimental.** A fixed-latency bridge that lets a real-time `process()` block
offload heavy DSP to the GPU without blocking the audio thread. `GpuAudioTransport`
owns lock-free input/output rings and a polling worker; a `GpuAudioNode` submits
whole blocks to `render::GpuCompute` and reads results back one block later, so the
audio thread never waits on the device. When the GPU can't keep up (an offline
bounce running faster than real time, or a cold pipeline), a configurable **miss
policy** falls back to CPU or silence rather than glitching.

**Link:** `pulp::gpu-audio` · **Include prefix:** `<pulp/gpu_audio/...>` ·
**Depends on:** `audio`, `runtime`, `signal` (always) · `render` (GPU builds only)

| Node / primitive | What It Does |
|------------------|-------------|
| `GpuAudioTransport` | Fixed-latency RT↔non-RT bridge: lock-free rings + polling worker over `GpuCompute` |
| `GpuConvolver` | GPU-resident fused / batched partitioned convolution (long IRs, many instances) |
| `GpuMultiConvolver` | Batched multi-IR / multi-room convolution — one GPU submit per block across N IRs |
| `GpuStft` | GPU STFT / ISTFT primitive — the spectral toolkit's analysis/synthesis stage |
| `GpuSpectralFreeze` / `GpuSpectralMorph` / `GpuSpectralStack` | Capture-and-render spectral engines (single freeze, A/B morph, N-layer stack/cloud) |
| `GpuWaveNetSession` | One-stream shared-memory WaveNet model/session lifecycle with opaque provider resources |

The node boundary is **not** real-time-safe at the device level by design — the
GPU round-trip is amortized across a block of fixed latency, not paid per sample.
Only the GPU node *implementations* are gated on `pulp::render`; the
`GpuAudioTransport` bridge and the public node classes still compile and link in
a build without the GPU stack, report `gpu_available() == false`, and route the
`signal::*` CPU fallback.

`GpuWaveNetSession` is an opt-in SDK seam for validating a single causal stream
through the authenticated shared Dawn provider. It accepts a
`GpuWaveNetDescriptor` and flat weights, keeps model resources and history
resident, and exposes only block submission, non-blocking service, completion,
and quiescent release. It does not expose Dawn or Metal handles and does not
claim realtime scheduling. Consumers should retain a continuously prepared CPU
fallback until deadline and contention evidence supports a realtime policy.

**Example plugins built on it** (in-tree, `examples/`):

| Example | Uses | Docs |
|---------|------|------|
| [SuperConvolver](../examples/super-convolver.md) | `GpuConvolver` (single IR) / `GpuMultiConvolver` (many rooms) — convolution reverb with live IR swap; GPU carries very long IRs / many rooms | [super-convolver](../examples/super-convolver.md) |
| [Spectral Lab](../examples/spectral-lab.md) | GPU spectral stack — N-layer freeze / morph "cloud" | [spectral-lab](../examples/spectral-lab.md) |
| [GPU NAM](../examples/gpu-nam.md) | `render::GpuCompute::wavenet_forward` neural-inference primitive (own repo) | [gpu-nam](../examples/gpu-nam.md) |

**SDK guide:** [GPU Audio SDK](../guides/gpu-audio-sdk.md) — building nodes,
the transport contract, and the validation checklist.

---

## ship

Packaging and distribution — from code signing to installer to update feed.

**Link:** `pulp::ship` · **Include prefix:** `<pulp/ship/...>`

```bash
# Sign all plugin bundles
pulp ship sign --identity "Developer ID Application: My Company"

# Package — creates .pkg/.dmg (macOS), NSIS (Windows), or .deb/.tar.gz (Linux)
pulp ship package --version 1.2.0

# Check signing status
pulp ship check
```

| Feature | What It Does |
|---------|-------------|
| Code Signing | macOS `codesign` + Windows `signtool` |
| DMG / PKG | macOS installer creation |
| Linux Packaging | `.deb` and `.tar.gz` |
| Notarization | macOS notarization with `notarytool` |
| Signing Check | Verify signing status of all built plugin bundles |
| Windows Installer | NSIS-based with optional Authenticode |
