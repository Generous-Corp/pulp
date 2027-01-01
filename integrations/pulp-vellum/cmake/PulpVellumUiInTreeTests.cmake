# PulpVellumUiInTreeTests.cmake: the tests PULP_UI_FROM_VELLUM_IN_TREE does not
# register, each with its reason and class.
#
# The mode leaves Pulp's own canvas, view, timeline-view and 2D renderer out
# and serves those names from Vellum, whose headers live under vellum/, not
# pulp/. Some tests cannot build or run in the mode. Each is named here, never
# left to fail or to switch itself off through an if(TARGET) guard, and the
# default build still registers every one of them. An entry is in one of three
# classes:
#
#   retired       its subject is Pulp's own UI code (or a control that exists
#                 only beside it), which this mode does not build and which is
#                 deleted with it. Vellum's mirror carries that code; that
#                 Vellum covers it with its own tests is not established here.
#   pending       its subject is code Pulp keeps. The entry names what brings
#                 it back, and the configure fails with
#                   re-enable <test>: ...
#                 once that has happened. A lift is either a CMake target that
#                 does not build in this mode yet ("<key>:<target>"; it is
#                 back once the target is defined and not on
#                 PULP_VELLUM_IN_TREE_UNBUILT_TARGETS), a build flag
#                 ("<key>:flag:<variable>"; it is back once that variable is
#                 true in this mode, and the flag must be defined), or the
#                 test's own source
#                 ("<key>:source:<path>"; it is back once that source no longer
#                 includes a Pulp view or canvas header this mode does not
#                 serve). A lift target must be defined in this mode or be one
#                 of PULP_VELLUM_IN_TREE_DEFAULT_ONLY_TARGETS. The source check
#                 is a text match on #include lines and ignores preprocessor
#                 branches: a source respelled behind a guard that keeps the
#                 Pulp spelling in its #else (PULP_INSPECT_VELLUM_UI, for one)
#                 never fires it, so remove that entry by hand when you port it.
#   container     a pulp_add_test_group() executable, listed because every
#                 member it has in this mode is listed.
#   default-only  it checks a property of the default build only (a committed
#                 census, the extraction graph of Pulp's own UI); it keeps
#                 running there.
#
# Each entry is "<test>|<reason key>" or, for a pending reason,
# "<test>|<reason key>:<lift>". An entry whose test is registered only when a
# feature option is on, or only on one platform, ends in "|<option>"
# (PULP_ENABLE_GPU or APPLE, say), or in several joined with "+" that must all
# be on. With one of them off the entry is not in force: asking about it
# retires nothing (the site's own condition decides), it is not stale for going
# unasked, and its
# test may not be registered or defined (which would mean the condition is
# wrong). A test is a pulp_add_test_suite() suite,
# a pulp_add_test_group() group, a target passed to catch_discover_tests() (it
# stays defined, out of `all`), or a test or block a manifest registers behind
# pulp_test_retired_in_vellum_mode() or pulp_tests_retired_in_vellum_mode().
# The catch_discover_tests() hook covers only calls made while Pulp's definition
# is the current one: a later include(Catch) of the upstream module replaces
# it, so registrations made after that (deferred ones among them) check
# explicitly. In the mode each name is reported once as
#   Pulp UI from Vellum (in tree): retired test <name>: <class>: <reason>
# and the configure fails when a listed name is never asked about (the entry is
# stale), when a listed name is registered with add_test() anyway, when a group
# is left with no member, when a block is retired only in part, or when a
# pending entry's lift has happened or names nothing this build knows.

include_guard(GLOBAL)

# <key>|<class>|<reason>.
set(PULP_VELLUM_IN_TREE_TEST_RETIREMENT_REASONS
    "pulp-ui|retired|tests Pulp's own view, canvas, timeline-view or 2D renderer code, which this mode does not build; Vellum's mirror carries that code, and Vellum test coverage for it is not established"
    "design-import|retired|tests Pulp's design importer in core/view, which this mode does not build; Vellum::MirrorDesign_import carries it"
    "view-seam|retired|tests the format layer's create_view() editor seam (ViewBridge and the legacy GUI halves) built on Pulp's view, which this mode compiles out (PULP_FORMAT_LEGACY_VIEW=0)"
    "plugin-editor|retired|builds a plug-in with Pulp's own view editor, which this mode refuses; the Vellum editor route has its own tests"
    "renderer3d|retired|tests Pulp's 3D renderer, part of the pulp-render target this mode leaves to Vellum"
    "mode-mismatch|retired|provokes a mismatch between a format-core built with Pulp's view layer and a UI-free consumer; in this mode format-core is itself UI-free"
    "legacy-control|retired|compares a UI-free build against a legacy (PULP_FORMAT_LEGACY_VIEW=1) control build; in this mode every format-core build is UI-free, so the control cannot exist"
    "view-core-control|retired|its control links Pulp's own pulp::view-core, which this mode does not define"
    "view-free-control|retired|its positive control is a plug-in linking Pulp's own view, which no plug-in does in this mode, so the control cannot fire"
    "no-pulp-view-archive|retired|checks how pulp-format-view's archive closes over Pulp's own view archives; in this mode it holds only the Vellum editor route"
    "extraction-graph|default-only|grades the extraction of Pulp's own UI targets into Vellum (the D3 closure manifest); this mode builds none of those targets"
    "gate-inventory|default-only|compares a manifest generated from the default gate configure against this build's test registrations, which this mode changes by design"
    "sdk-census|default-only|checks the committed consumption census, which describes the SDK the default build installs"
    "group|container|a shared test executable whose members in this mode are all listed"
    "respell|pending|tests code Pulp keeps, but its source spells Pulp's own view or canvas headers (pulp/view/..., pulp/canvas/...), which this mode serves from Vellum under vellum/; it runs here once the source is respelled or its view cases split out"
    "unbuilt-tool|pending|drives or links a target this mode does not build yet"
    "control-full|pending|needs the full Standalone control composition (ViewBridge, the inspector overlay, UI capture), which this mode builds minimal; it comes back with the Standalone's view layer"
    "sdk-install|pending|stages a cmake --install of this tree, which needs every installed target to build"
    "native-probe|pending|drives the native GPU probe tools, which this mode does not define yet"
    "dawn-native|retired|drives Dawn's native API (dawn::native, dawnProcSetProcs) against Pulp's own static Dawn; in this mode the device layer is Vellum's provider library, which keeps Dawn's native API internal, and Pulp builds no Dawn of its own"
)

# Lift targets the default build defines and this mode does not, so a pending
# entry may name them although they are not targets here.
set(PULP_VELLUM_IN_TREE_DEFAULT_ONLY_TARGETS
    pulp-tool-gpu-probe-recipes pulp-tool-gpu-health-probes pulp-gpu-dpr-native-measurement)

# Filled from the measured build of the mode, one entry per test.
set(PULP_VELLUM_IN_TREE_RETIRED_TESTS
    "pulp-test-control-installed-host-lifecycle|control-full:pulp-standalone"
    "control-installed-host-motionless-links-no-motion|control-full:pulp-standalone"
    "AgentToolkitSynth|control-full:pulp-standalone"
    "pulp-test-control-gpu-health-standalone-product|control-full:pulp-standalone"
    "script-test-inputs-drift|gate-inventory"
    "changed-surface-script-families-drift|gate-inventory|APPLE"
    "cmake-rt-allocation-probe-sdk-consumer|sdk-install:pulp-import-design"
    "cmake-control-sdk-consumer|sdk-install:pulp-import-design|APPLE+PULP_ENABLE_GPU"
    "cmake-g6-voice-bank-sdk-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-g6-voice-contract-sdk-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-g2-processor-restore-sdk-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-graph-edge-probe-sdk-consumer|sdk-install:pulp-import-design|PULP_ENABLE_GPU+UNIX"
    "cmake-graph-control-event-probe-sdk-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-pulp-utils-compat|sdk-install:pulp-import-design"
    "cmake-a3-spectral-replay-sdk-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-native-sdk-consumer|sdk-install:pulp-import-design"
    "cmake-g3-resolved-identity-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-g3-d4-prepared-export-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-g4-voice-bank-sdk-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-graph-patch-sdk-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-graph-file-reload-sdk-consumer|sdk-install:pulp-import-design|UNIX"
    "cmake-g9-isolated-clap-sdk-consumer|sdk-install:pulp-import-design"
    "release-artifact-scan-sdk-libraries|sdk-install:pulp-standalone|UNIX"
    "pulp-test-gpu-compute-pool|dawn-native|PULP_ENABLE_GPU"
    "cli-gpu-probe-contract|native-probe:pulp-tool-gpu-probe-recipes|PULP_ENABLE_GPU"
    "cli-gpu-clean-agent-preparer-contract|native-probe:pulp-tool-gpu-probe-recipes|PULP_ENABLE_GPU"
    "pulp-test-control-sample-region-e2e|unbuilt-tool:pulp-standalone"
    "pulp-test-control-dspx04-graph-product-e2e|unbuilt-tool:pulp-standalone"
    "pulp-test-control-vendor-operations-e2e|unbuilt-tool:pulp-standalone"
    "pulp-test-control-graph_file_reload-graph-product-e2e|unbuilt-tool:pulp-standalone"
    "pulp-test-create-template-agent-toolkit|unbuilt-tool:pulp-standalone"
    "pulp-test-timeline-phase1-examples|unbuilt-tool:pulp-standalone"
    "pulp-test-cli-shellout|unbuilt-tool:pulp-import-design"
    "pulp-test-cli-import-figma-url|unbuilt-tool:pulp-import-design"
    "pulp-test-cli-designmd-subcommands|unbuilt-tool:pulp-import-design"
    "visual-harness-self-test|pulp-ui"
    "sdl-native-input|pulp-ui"
    "inspect-view-side-link-closure-control|view-core-control"
    "pulp-motion-frame-stamp-emit|pulp-ui"
    "pulp-motion-frame-stamp-decode-cpp-frames|pulp-ui"
    "pulp-view-core-audio-free|pulp-ui"
    "pulp-view-audio-widgets-gate|pulp-ui"
    "pulp-view-audio-symbol-floor|pulp-ui"
    "pulp-view-audio-symbol-floor-negative-contract|pulp-ui"
    "cmake-view-audio-sdk-consumer|pulp-ui"
    "gpu-health-provider|native-probe:pulp-tool-gpu-health-probes"
    "native-metal-probe-symbol-census-control|view-core-control|APPLE"
    "gpu-dpr-native-measurement|native-probe:pulp-tool-gpu-probe-recipes"
    "pulp-test-gpu-probe-native-recipes|native-probe:pulp-tool-gpu-probe-recipes"
    "render-provider-floor-plugin-images|pulp-ui"
    "vellum-auv3-legacy-editor-route|plugin-editor|APPLE"
    "pulp-editor-first-frame-ab-pulp|pulp-ui"
    "consumption-census-drift|sdk-census"
    "consumption-census-negative-contract|sdk-census"
    "design-unit-boundary|design-import"
    "editor-ui-package-links-no-view|view-free-control"
    "editor-ui-package-standalone-gpu-check-control|view-free-control"
    "format-adapters-ui-free-symbols|legacy-control|UNIX"
    "format-core-mode-mismatch-link|mode-mismatch|UNIX"
    "format-core-poison-control|view-core-control|UNIX"
    "gpu-dpr-calibration-failure-proof|native-probe:pulp-gpu-dpr-native-measurement"
    "import-design-external-asset-localized|unbuilt-tool:pulp-import-design|PULP_ENABLE_GPU"
    "import-design-ir-observe-asset-escape|unbuilt-tool:pulp-design-ir-observe|PULP_ENABLE_GPU"
    "import-design-ir-observe-font-smoothing-label|unbuilt-tool:pulp-design-ir-observe|PULP_ENABLE_GPU"
    "import-design-ir-observe-gpu|unbuilt-tool:pulp-design-ir-observe|PULP_ENABLE_GPU"
    "import-design-ir-observe-half-pixel-label|unbuilt-tool:pulp-design-ir-observe|PULP_ENABLE_GPU"
    "import-design-ir-observe-interactions|unbuilt-tool:pulp-design-ir-observe|PULP_ENABLE_GPU"
    "import-design-ir-observe-malformed|unbuilt-tool:pulp-design-ir-observe|PULP_ENABLE_GPU"
    "import-design-ir-observe-variable-font-label|unbuilt-tool:pulp-design-ir-observe|PULP_ENABLE_GPU"
    "import-layout-parity-gate|unbuilt-tool:pulp-import-design|PULP_ENABLE_GPU"
    "import-ui-frames-observe|unbuilt-tool:pulp-ui-frames-observe|PULP_ENABLE_GPU"
    "importer-lab-capture-scale|unbuilt-tool:pulp-import-design|PULP_ENABLE_GPU"
    "inspect-control-link-closure-control|view-core-control"
    "pulp-bridge-exec-ship-symbol-absence|pulp-ui"
    "pulp-canvas-native-no-ganesh|pulp-ui"
    "pulp-format-view-symbol-closure|no-pulp-view-archive|UNIX"
    "pulp-test-ab-compare|pulp-ui"
    "pulp-test-accessibility-provider|pulp-ui"
    "pulp-test-accessibility-tree|pulp-ui"
    "pulp-test-animation|pulp-ui"
    "pulp-test-animation-3d|pulp-ui"
    "pulp-test-animator-set|pulp-ui"
    "pulp-test-announce|pulp-ui"
    "pulp-test-app-framework|pulp-ui"
    "pulp-test-app-menu-macos|pulp-ui|APPLE"
    "pulp-test-app-updates|unbuilt-tool:pulp-standalone"
    "pulp-test-appearance|pulp-ui"
    "pulp-test-appearance-defects|design-import"
    "pulp-test-aria-roles|pulp-ui"
    "pulp-test-asset-manager|pulp-ui"
    "pulp-test-atspi-mapping|pulp-ui"
    "pulp-test-attributed-string|pulp-ui"
    "pulp-test-au-v2-cocoa-shipping|view-seam|APPLE"
    "pulp-test-au-v2-cocoa-ui|view-seam|APPLE"
    "pulp-test-audio-inspector-window|unbuilt-tool:pulp-standalone"
    "pulp-test-audio-registration|pulp-ui"
    "pulp-test-auto-ui|pulp-ui"
    "pulp-test-bidi-text|pulp-ui"
    "pulp-test-box-shadow-cache|pulp-ui"
    "pulp-test-browser-capture-import|design-import"
    "pulp-test-bubble-message|design-import"
    "pulp-test-buttons|pulp-ui"
    "pulp-test-canvas|pulp-ui"
    "pulp-test-canvas-arcs|pulp-ui"
    "pulp-test-canvas-capabilities|pulp-ui"
    "pulp-test-canvas-cg-gradients|pulp-ui|APPLE"
    "pulp-test-canvas-cg-image|pulp-ui|APPLE"
    "pulp-test-canvas-cg-paths|pulp-ui"
    "pulp-test-canvas-color|pulp-ui"
    "pulp-test-canvas-drawlist-format|pulp-ui"
    "pulp-test-canvas-emoji|pulp-ui"
    "pulp-test-canvas-filter-chain|pulp-ui"
    "pulp-test-canvas-fonts|pulp-ui"
    "pulp-test-canvas-image-fit|pulp-ui"
    "pulp-test-canvas-path|pulp-ui"
    "pulp-test-canvas-path-measure|pulp-ui"
    "pulp-test-canvas-shader-effects|design-import"
    "pulp-test-canvas-svg|pulp-ui"
    "pulp-test-canvas-widget|design-import"
    "pulp-test-canvas-widget-backdrop|design-import"
    "pulp-test-canvas-widget-layer-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-canvas-widget-sanitize|design-import"
    "pulp-test-canvas-widget-shadow|design-import"
    "pulp-test-canvas2d-cached-group|design-import"
    "pulp-test-canvas2d-call-budget|design-import"
    "pulp-test-canvas2d-dommatrix|design-import"
    "pulp-test-canvas2d-shim|design-import"
    "pulp-test-canvas2d-shim-late|design-import"
    "pulp-test-caret|pulp-ui"
    "pulp-test-channel-strip-view|design-import"
    "pulp-test-chart-shader-presets|pulp-ui"
    "pulp-test-cli-import-design|design-import"
    "pulp-test-cluster-step|pulp-ui"
    "pulp-test-code-editor|pulp-ui"
    "pulp-test-code-editor-tokenizer|pulp-ui"
    "pulp-test-combo-dropdown|design-import"
    "pulp-test-command-registry|pulp-ui"
    "pulp-test-component-dragger|design-import"
    "pulp-test-context-menu|design-import"
    "pulp-test-continuous-frames|pulp-ui"
    "pulp-test-control-gpu-health-provider|respell:source:test/test_control_gpu_health_provider.cpp"
    "pulp-test-control-host-ui-executor|respell:source:test/test_control_host_ui_executor.cpp"
    "pulp-test-control-motion-executor|respell:source:test/test_control_motion_executor.cpp|PULP_ENABLE_GPU"
    "pulp-test-coretext-text|pulp-ui"
    "pulp-test-css-backdrop-opacity|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-css-gradient-dither|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-css-gradient-dither-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-css-gradient-geometry|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-css-gradient-interpolation|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-css-gradient-interpolation-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-css-gradient-render|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-css-translator-gaps-1434|pulp-ui"
    "pulp-test-data-display-link-floor|pulp-ui"
    "pulp-test-design-debug-contracts|design-import"
    "pulp-test-design-export|design-import"
    "pulp-test-design-fidelity|design-import"
    "pulp-test-design-frame-momentary|pulp-ui"
    "pulp-test-design-frame-view|design-import"
    "pulp-test-design-import|design-import"
    "pulp-test-design-import-anchors|design-import"
    "pulp-test-design-import-benchmark|unbuilt-tool:pulp-design-import-bench"
    "pulp-test-design-import-benchmark-contracts|design-import"
    "pulp-test-design-import-claude-bundle|design-import"
    "pulp-test-design-import-claude-runtime|design-import"
    "pulp-test-design-import-designmd|design-import"
    "pulp-test-design-import-inert-styles|design-import"
    "pulp-test-design-import-inline-babel|design-import"
    "pulp-test-design-import-jsx-runtime|design-import"
    "pulp-test-design-import-native-common|design-import"
    "pulp-test-design-import-native-materializer|design-import"
    "pulp-test-design-import-react-runtime|design-import"
    "pulp-test-design-import-screenshot-parity|design-import"
    "pulp-test-design-import-shortcuts|design-import"
    "pulp-test-design-import-toggle-binding|design-import"
    "pulp-test-design-import-w3c-tokens|design-import"
    "pulp-test-design-multi-state|design-import"
    "pulp-test-design-swift-codegen|design-import"
    "pulp-test-design-system|pulp-ui"
    "pulp-test-design-system-interaction|pulp-ui"
    "pulp-test-design-token-widget-derive|design-import"
    "pulp-test-design-tokens-w3c|design-import"
    "pulp-test-design-tool-layout|pulp-ui"
    "pulp-test-design-tool-viewport-resolver|pulp-ui"
    "pulp-test-design-viewport-inverse|pulp-ui"
    "pulp-test-dirty-region-consumption|pulp-ui"
    "pulp-test-disabled-input-contract|pulp-ui"
    "pulp-test-dnd|pulp-ui"
    "pulp-test-document-window|pulp-ui"
    "pulp-test-editor-bridge|respell:source:test/test_editor_bridge.cpp"
    "pulp-test-editor-close-inside-call|view-seam"
    "pulp-test-editor-url|respell:source:test/test_editor_url.cpp|PULP_ENABLE_GPU"
    "pulp-test-face-identity-full|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-face-identity-lite|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-faithful-port-toolkit|pulp-ui"
    "pulp-test-faithful-specimens|design-import"
    "pulp-test-file-browser|pulp-ui"
    "pulp-test-file-chooser|pulp-ui"
    "pulp-test-focus-cause|pulp-ui"
    "pulp-test-focused-input|design-import"
    "pulp-test-font-aa-hinting|pulp-ui"
    "pulp-test-font-async-lifecycle|pulp-ui"
    "pulp-test-font-axis-animation|pulp-ui"
    "pulp-test-font-color-mode|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-font-flight-recorder|pulp-ui"
    "pulp-test-font-locale-shaping|pulp-ui"
    "pulp-test-font-options|pulp-ui"
    "pulp-test-font-rendering-goldens|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-font-rendering-goldens-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-font-scope-budget|pulp-ui"
    "pulp-test-font-security|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-font-variable-axes|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-font-weight-match|pulp-ui"
    "pulp-test-font-woff2|pulp-ui"
    "pulp-test-foreign-framework-coexistence|pulp-ui|APPLE"
    "pulp-test-frame-clock|pulp-ui"
    "pulp-test-frame-stamp|pulp-ui"
    "pulp-test-gap-widgets|pulp-ui"
    "pulp-test-gesture-recognizer|pulp-ui"
    "pulp-test-gpu-acquire-diagnostics|pulp-ui"
    "pulp-test-gpu-capabilities|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-gpu-pass|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-gpu-surface-binding|view-seam"
    "pulp-test-gpu-surface-lifecycle|pulp-ui"
    "pulp-test-gpu-surface-swapchain-macos|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-graph-editor-open|pulp-ui"
    "pulp-test-graph-editor-view|pulp-ui"
    "pulp-test-group-app-view|group"
    "pulp-test-group-canvas|group"
    "pulp-test-group-canvas-text-gpu|group|APPLE+PULP_ENABLE_GPU"
    "pulp-test-group-canvas-text-view-gpu|group|APPLE+PULP_ENABLE_GPU"
    "pulp-test-group-core-canvas|group"
    "pulp-test-group-core-view|group"
    "pulp-test-group-design-import-bridge|group"
    "pulp-test-group-design-import-widgets|group"
    "pulp-test-group-design-system|group"
    "pulp-test-group-fmt-format-view|group"
    "pulp-test-group-fmt-reload-view|group"
    "pulp-test-group-graph-editor|group"
    "pulp-test-group-mac-view|group|APPLE"
    "pulp-test-group-motion|group"
    "pulp-test-group-motion-inspect|group|PULP_ENABLE_GPU"
    "pulp-test-group-sampler-view|group"
    "pulp-test-group-script-view|group"
    "pulp-test-group-timeline-view|group"
    "pulp-test-group-view-host-format-view|group"
    "pulp-test-group-view-host-mac|group|APPLE"
    "pulp-test-group-view-widgets|group"
    "pulp-test-gui-components|pulp-ui"
    "pulp-test-headless-frame-pump|pulp-ui"
    "pulp-test-headless-surface|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-hit-slop|design-import"
    "pulp-test-host-drag-coalescer|pulp-ui"
    "pulp-test-host-frame-pump|pulp-ui"
    "pulp-test-host-param-surface|pulp-ui"
    "pulp-test-hosted-editor-migration|pulp-ui"
    "pulp-test-hosting-input-smoke|pulp-ui"
    "pulp-test-hot-reload|pulp-ui"
    "pulp-test-hot-reload-morph|view-seam"
    "pulp-test-hover-cursor|pulp-ui"
    "pulp-test-image-cache|pulp-ui"
    "pulp-test-image-codecs-extended|pulp-ui"
    "pulp-test-image-convolution|pulp-ui"
    "pulp-test-image-decode|pulp-ui"
    "pulp-test-image-file-cache|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-image-view-cache|pulp-ui"
    "pulp-test-image-view-fill|design-import"
    "pulp-test-image-view-fill-gpu|pulp-ui|APPLE"
    "pulp-test-import-design-tool|unbuilt-tool:pulp-import-design"
    "pulp-test-import-object-coverage|design-import"
    "pulp-test-inline-image-cache-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-input-events|pulp-ui"
    "pulp-test-inspect-runtime-eval-component|respell:source:test/test_runtime_eval_component.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector|respell:source:test/test_inspector.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-atlas-viewer|respell:source:test/test_inspector_atlas_viewer.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-domains|respell:source:test/test_inspector_domains.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-drift-reconcile|respell:source:test/test_inspector_drift_reconcile.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-eyedropper|respell:source:test/test_inspector_eyedropper.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-field-edit|respell:source:test/test_inspector_field_edit.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-gpu-passes|respell:source:test/test_inspector_gpu_passes.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-hook-lifecycle|respell:source:test/test_inspector_hook_lifecycle.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-knob-panel-screenshot|respell:source:test/test_inspector_knob_panel_screenshot.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-knobs-host-integration|respell:source:test/test_inspector_knobs_host_integration.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-overlay-knobs|respell:source:test/test_inspector_overlay_knobs.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-source-jump|respell:source:test/test_inspector_source_jump.cpp|PULP_ENABLE_GPU"
    "pulp-test-inspector-wiring|respell:source:test/test_inspector_wiring.cpp|PULP_ENABLE_GPU"
    "pulp-test-interaction-multiinstance|pulp-ui"
    "pulp-test-ios-foundation|pulp-ui"
    "pulp-test-js-bytecode-embed|pulp-ui"
    "pulp-test-js-engine|pulp-ui"
    "pulp-test-js-engine-interrupt|pulp-ui"
    "pulp-test-js-preludes|pulp-ui"
    "pulp-test-jsx-lock|design-import"
    "pulp-test-lasso|pulp-ui"
    "pulp-test-layout-snapshot|design-import"
    "pulp-test-layout-w3c|pulp-ui"
    "pulp-test-lite-editor-host-mac|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-lock-to-source|design-import"
    "pulp-test-lottie-view|pulp-ui"
    "pulp-test-mac-frame-timing|pulp-ui|APPLE"
    "pulp-test-mac-held-button-cursor|pulp-ui|APPLE"
    "pulp-test-mac-hover-cursor-delivery|pulp-ui|APPLE"
    "pulp-test-mac-hover-cursor-live|pulp-ui|APPLE"
    "pulp-test-mac-hover-cursor-stationary|pulp-ui|APPLE"
    "pulp-test-mac-mousedown-stale-focus|pulp-ui|APPLE"
    "pulp-test-mac-native-child-cursor|pulp-ui|APPLE"
    "pulp-test-mac-open-document|pulp-ui|APPLE"
    "pulp-test-mac-perform-key-equivalent|pulp-ui|APPLE"
    "pulp-test-mac-platform-harness|pulp-ui"
    "pulp-test-mac-test-pointer-drag|pulp-ui|APPLE"
    "pulp-test-meter-source|pulp-ui"
    "pulp-test-midi-binding|respell:source:test/test_midi_binding.cpp"
    "pulp-test-midi-learn-example|design-import"
    "pulp-test-midi-learn-menu|design-import"
    "pulp-test-minimal-append|pulp-ui"
    "pulp-test-modal|design-import"
    "pulp-test-model-manager-view|pulp-ui"
    "pulp-test-modifier-keys-changed|pulp-ui"
    "pulp-test-modulation-matrix|respell:source:test/test_modulation_matrix.cpp"
    "pulp-test-modulation-matrix-widget|pulp-ui"
    "pulp-test-motion|pulp-ui"
    "pulp-test-motion-animation-smoke|pulp-ui"
    "pulp-test-motion-cost|pulp-ui"
    "pulp-test-motion-input-replay|pulp-ui"
    "pulp-test-motion-inspector|respell:source:test/test_motion_inspector.cpp|PULP_ENABLE_GPU"
    "pulp-test-motion-preferences|pulp-ui"
    "pulp-test-motion-provenance|pulp-ui"
    "pulp-test-motion-scrubber|respell:source:test/test_motion_scrubber.cpp|PULP_ENABLE_GPU"
    "pulp-test-msdf-atlas|pulp-ui"
    "pulp-test-multi-plugin-coexistence|respell:source:test/test_multi_plugin_coexistence.cpp"
    "pulp-test-multi-window|pulp-ui"
    "pulp-test-musical-typing|pulp-ui"
    "pulp-test-musical-typing-keyboard|design-import"
    "pulp-test-native-canvas-painter|design-import"
    "pulp-test-native-filter-render|design-import"
    "pulp-test-native-view-host|pulp-ui"
    "pulp-test-ns-role-mapping|pulp-ui|APPLE"
    "pulp-test-offscreen-capture-rt-contract|pulp-ui"
    "pulp-test-overflow-scroll|pulp-ui"
    "pulp-test-overlay-routing|design-import"
    "pulp-test-paint-layer-balance|pulp-ui"
    "pulp-test-panel|design-import"
    "pulp-test-panic-button|respell:source:test/test_panic_button.cpp"
    "pulp-test-paragraph-cache|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-paragraph-cache-bridge|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-paragraph-cache-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-param-attachment|pulp-ui"
    "pulp-test-parameter-edit|respell:source:test/test_parameter_edit.cpp"
    "pulp-test-parity|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-partial-invalidation|pulp-ui"
    "pulp-test-partial-repaint-equivalence|pulp-ui"
    "pulp-test-partial-repaint-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-path-to-sdf|pulp-ui"
    "pulp-test-pending-damage|pulp-ui"
    "pulp-test-pending-resize|pulp-ui"
    "pulp-test-phase9-widgets|pulp-ui"
    "pulp-test-platform-key-wireup|design-import"
    "pulp-test-platform-maturity|pulp-ui"
    "pulp-test-plugin-editor-headless-gpu|view-seam|APPLE+PULP_ENABLE_GPU"
    "pulp-test-plugin-editor-host-smoke-mac|view-seam|APPLE+PULP_ENABLE_GPU"
    "pulp-test-plugin-frame-clip|pulp-ui"
    "pulp-test-plugin-frame-renderer|pulp-ui"
    "pulp-test-plugin-key-routing|pulp-ui"
    "pulp-test-plugin-manager-panel|pulp-ui"
    "pulp-test-plugin-view-drag-macos|pulp-ui|APPLE"
    "pulp-test-plugin-view-first-frame-macos|pulp-ui|APPLE"
    "pulp-test-plugin-view-first-mouse-macos|pulp-ui|APPLE"
    "pulp-test-plugin-view-host-design-viewport|design-import"
    "pulp-test-plugin-view-hover-macos|pulp-ui|APPLE"
    "pulp-test-plugin-view-resize-macos|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-plugin-view-teardown-macos|pulp-ui|APPLE"
    "pulp-test-plugin-view-wheel-macos|pulp-ui|APPLE"
    "pulp-test-pointer-coalescer|pulp-ui"
    "pulp-test-pointer-coordinate-mapping|pulp-ui"
    "pulp-test-pointer-delivery|pulp-ui"
    "pulp-test-pointer-focus-lifecycle|pulp-ui"
    "pulp-test-pointer-gestures|pulp-ui"
    "pulp-test-popover-row-template-1147|pulp-ui"
    "pulp-test-preferences-panel|design-import"
    "pulp-test-present-policy|pulp-ui"
    "pulp-test-preset-browser|pulp-ui"
    "pulp-test-preset-program-editor|pulp-ui"
    "pulp-test-press-reach|design-import"
    "pulp-test-property-list|pulp-ui"
    "pulp-test-property-panel|design-import"
    "pulp-test-psdf-atlas|pulp-ui"
    "pulp-test-query-service|pulp-ui"
    "pulp-test-rectangle-list|pulp-ui"
    "pulp-test-relative-point|pulp-ui"
    "pulp-test-reload-capabilities|view-seam"
    "pulp-test-reloadable-shell|view-seam"
    "pulp-test-renderer3d|renderer3d|PULP_ENABLE_GPU"
    "pulp-test-rendering-integration|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-resizable-shell|pulp-ui"
    "pulp-test-retained-layer-store|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-rmlui-host-bridge|pulp-ui"
    "pulp-test-rmlui-importer-adapter|pulp-ui"
    "pulp-test-runtime-effect-names-gpu|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-sample-asset-drop-target|pulp-ui"
    "pulp-test-sampler-starter|pulp-ui"
    "pulp-test-screenshot|pulp-ui"
    "pulp-test-screenshot-cli-contracts|pulp-ui|APPLE"
    "pulp-test-screenshot-compare|pulp-ui|APPLE"
    "pulp-test-screenshot-gpu|pulp-ui|APPLE"
    "pulp-test-script|pulp-ui"
    "pulp-test-script-inspector-bridge|respell:source:test/test_script_inspector_bridge.cpp"
    "pulp-test-scripted-ui|view-seam"
    "pulp-test-scripted-ui-embedded|pulp-ui"
    "pulp-test-scripted-ui-runtime-eval|pulp-ui"
    "pulp-test-scroll-bar|design-import"
    "pulp-test-scroll-view|design-import"
    "pulp-test-sdf-atlas|pulp-ui"
    "pulp-test-sdf-atlas-cache|pulp-ui"
    "pulp-test-sdf-effects|pulp-ui"
    "pulp-test-sdf-software-renderer|pulp-ui"
    "pulp-test-sdf-text|pulp-ui"
    "pulp-test-sdl-native-input|pulp-ui"
    "pulp-test-selectable-text|pulp-ui"
    "pulp-test-settings-sections|view-seam"
    "pulp-test-side-panel|design-import"
    "pulp-test-skia-frame-outcome-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-skia-surface|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-skia-surface-frames-in-flight|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-skia-surface-readback-macos|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-slider-core|pulp-ui"
    "pulp-test-spectr-regression|pulp-ui"
    "pulp-test-splash-screen|pulp-ui"
    "pulp-test-split-view|pulp-ui"
    "pulp-test-sprite-strip|pulp-ui"
    "pulp-test-standalone-audio-inspector|unbuilt-tool:pulp-standalone"
    "pulp-test-standalone-editor-chrome|unbuilt-tool:pulp-standalone"
    "pulp-test-standalone-key-sequence|unbuilt-tool:pulp-standalone"
    "pulp-test-standalone-musical-typing|unbuilt-tool:pulp-standalone"
    "pulp-test-standalone-recording|unbuilt-tool:pulp-standalone"
    "pulp-test-stationary-hover|pulp-ui"
    "pulp-test-step-grid-view|pulp-ui"
    "pulp-test-step-sequencer-roundtrip|pulp-ui"
    "pulp-test-style-pack|pulp-ui"
    "pulp-test-subtree-cache|pulp-ui"
    "pulp-test-subtree-cache-gpu|pulp-ui|APPLE+PULP_ENABLE_GPU"
    "pulp-test-svg|pulp-ui"
    "pulp-test-svg-path-range-orientation-1899|pulp-ui"
    "pulp-test-svg-path-widget|design-import"
    "pulp-test-svg-primitives-1926|pulp-ui"
    "pulp-test-svg-rect-widget|design-import"
    "pulp-test-table-list-box|pulp-ui"
    "pulp-test-table-model|pulp-ui"
    "pulp-test-template-ui-scripts|pulp-ui"
    "pulp-test-text-accessibility|pulp-ui"
    "pulp-test-text-accessibility-linux|pulp-ui"
    "pulp-test-text-accessibility-macos|pulp-ui|APPLE"
    "pulp-test-text-accessibility-windows|pulp-ui"
    "pulp-test-text-editor|pulp-ui"
    "pulp-test-text-editor-mouse|pulp-ui"
    "pulp-test-text-editor-multiline|pulp-ui"
    "pulp-test-text-editor-paint|pulp-ui"
    "pulp-test-text-editor-policy|pulp-ui"
    "pulp-test-text-input|pulp-ui"
    "pulp-test-text-overflow|pulp-ui"
    "pulp-test-text-raster-policy|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-text-run-planner-icu|pulp-ui"
    "pulp-test-text-run-planner-parallel|pulp-ui"
    "pulp-test-text-shaper|pulp-ui"
    "pulp-test-theme|pulp-ui"
    "pulp-test-theme-contrast|pulp-ui"
    "pulp-test-theme-presets|pulp-ui"
    "pulp-test-threejs-bridge|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-threejs-resources|pulp-ui"
    "pulp-test-timeline-arranger-view|pulp-ui"
    "pulp-test-timeline-edit-intents|respell:source:test/test_timeline_edit_intents.cpp"
    "pulp-test-timeline-piano-roll-view|pulp-ui"
    "pulp-test-token-lock|design-import"
    "pulp-test-toolbar|pulp-ui"
    "pulp-test-tooltip-window|design-import"
    "pulp-test-trace-frame-pipeline|pulp-ui"
    "pulp-test-tracing-badge|pulp-ui"
    "pulp-test-tracing-canvas-layers|pulp-ui"
    "pulp-test-tree-view|pulp-ui"
    "pulp-test-typography-inheritance|pulp-ui"
    "pulp-test-ui-components|design-import"
    "pulp-test-ui-preview-viewport|design-import"
    "pulp-test-uia-mapping|pulp-ui"
    "pulp-test-vector-scene|pulp-ui"
    "pulp-test-view|pulp-ui"
    "pulp-test-view-border-render|pulp-ui"
    "pulp-test-view-bridge|view-seam"
    "pulp-test-view-core-link|pulp-ui"
    "pulp-test-view-core-plugin-host-seam|pulp-ui"
    "pulp-test-view-core-window-host-link|pulp-ui"
    "pulp-test-view-corner-radius|pulp-ui"
    "pulp-test-view-design-viewport|pulp-ui"
    "pulp-test-view-geometry|design-import"
    "pulp-test-view-host-bridge|pulp-ui"
    "pulp-test-view-layout-widgets|pulp-ui"
    "pulp-test-view-lifecycle-bridge|pulp-ui"
    "pulp-test-view-lifecycle-contract|pulp-ui"
    "pulp-test-view-mask-overflow|pulp-ui"
    "pulp-test-view-pool|pulp-ui"
    "pulp-test-view-zindex-overflow|pulp-ui"
    "pulp-test-virtual-grid|pulp-ui"
    "pulp-test-virtual-list|pulp-ui"
    "pulp-test-virtual-list-sample-manager|pulp-ui"
    "pulp-test-visual|pulp-ui"
    "pulp-test-visualization|pulp-ui"
    "pulp-test-vst3-plug-view-header|view-seam|PULP_HAS_VST3"
    "pulp-test-w3c-tokens|pulp-ui"
    "pulp-test-waveform-editor|pulp-ui"
    "pulp-test-waveform-gpu-primitives|pulp-ui"
    "pulp-test-waveform-gpu-render-controller|pulp-ui"
    "pulp-test-waveform-headless-render-backend|pulp-ui"
    "pulp-test-waveform-overview|pulp-ui"
    "pulp-test-waveform-overview-view|pulp-ui"
    "pulp-test-waveform-recorder|pulp-ui"
    "pulp-test-web-compat-animation|pulp-ui"
    "pulp-test-web-compat-events|pulp-ui"
    "pulp-test-web-compat-fixture|pulp-ui|APPLE"
    "pulp-test-web-compat-layout|pulp-ui"
    "pulp-test-web-compat-menu-keynav|design-import"
    "pulp-test-web-compat-overlay|design-import"
    "pulp-test-web-compat-parser|pulp-ui"
    "pulp-test-web-compat-prelude|pulp-ui"
    "pulp-test-web-compat-react-shims|design-import"
    "pulp-test-web-compat-reftest|pulp-ui|APPLE"
    "pulp-test-webgpu-mock-buffer|pulp-ui"
    "pulp-test-webgpu-native-draw|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-webview-backend-detect|pulp-ui"
    "pulp-test-webview-backend-platform|pulp-ui"
    "pulp-test-widget-animation|pulp-ui"
    "pulp-test-widget-bounded-repaint|pulp-ui"
    "pulp-test-widget-bridge|pulp-ui"
    "pulp-test-widget-bridge-animation|pulp-ui"
    "pulp-test-widget-bridge-canvas2d|pulp-ui"
    "pulp-test-widget-bridge-canvas2d-bridge-fns|pulp-ui"
    "pulp-test-widget-bridge-canvas2d-wave2|pulp-ui"
    "pulp-test-widget-bridge-capabilities|pulp-ui"
    "pulp-test-widget-bridge-captured-lines|pulp-ui"
    "pulp-test-widget-bridge-child-order|pulp-ui"
    "pulp-test-widget-bridge-clip-mask|pulp-ui"
    "pulp-test-widget-bridge-css-animations|pulp-ui"
    "pulp-test-widget-bridge-css-grid|pulp-ui"
    "pulp-test-widget-bridge-css-misc|pulp-ui"
    "pulp-test-widget-bridge-css-per-edge|pulp-ui"
    "pulp-test-widget-bridge-dispatch-document-event|design-import"
    "pulp-test-widget-bridge-dispatch-global-key|design-import"
    "pulp-test-widget-bridge-flex-text-children|pulp-ui"
    "pulp-test-widget-bridge-gpu-tail|pulp-ui"
    "pulp-test-widget-bridge-html-aria|pulp-ui"
    "pulp-test-widget-bridge-include-fanout|pulp-ui"
    "pulp-test-widget-bridge-param-binding|pulp-ui"
    "pulp-test-widget-bridge-query|pulp-ui"
    "pulp-test-widget-bridge-removal-lifetime|pulp-ui"
    "pulp-test-widget-bridge-rn-oos-fixup|pulp-ui"
    "pulp-test-widget-bridge-rn-outline|pulp-ui"
    "pulp-test-widget-bridge-rn-style|pulp-ui"
    "pulp-test-widget-bridge-runtime-import|pulp-ui"
    "pulp-test-widget-bridge-style-reset|pulp-ui"
    "pulp-test-widget-bridge-svg|pulp-ui"
    "pulp-test-widget-bridge-tier4-oos|pulp-ui"
    "pulp-test-widget-bridge-wave2-cheap|pulp-ui"
    "pulp-test-widget-bridge-wave5-css|pulp-ui"
    "pulp-test-widget-bridge-yoga|pulp-ui"
    "pulp-test-widget-bridge-yoga-a4-oos|pulp-ui"
    "pulp-test-widget-bridge-yoga-border|pulp-ui"
    "pulp-test-widget-characterization|design-import"
    "pulp-test-widget-gallery|pulp-ui"
    "pulp-test-widget-metrics|pulp-ui"
    "pulp-test-widget-painter|pulp-ui"
    "pulp-test-widget-promotion|design-import"
    "pulp-test-widget-regressions|pulp-ui"
    "pulp-test-widgets|pulp-ui"
    "pulp-test-widgets-label|pulp-ui"
    "pulp-test-win-plugin-input-router|pulp-ui"
    "pulp-test-win-pointer-input|pulp-ui"
    "pulp-test-window-host-first-frame-macos|pulp-ui|APPLE"
    "pulp-test-window-host-repaint|pulp-ui|PULP_ENABLE_GPU"
    "pulp-test-window-host-teardown-macos|pulp-ui|APPLE"
    "pulp-test-window-host-web|pulp-ui"
    "pulp-test-window-manager|pulp-ui"
    "pulp-test-yoga-layout-bench|pulp-ui"
    "pulp-test-yoga-tree-reuse|pulp-ui"
    "pulp-view-tooling-symbol-floor|pulp-ui"
    "pulp.vellum-closure-export-units|extraction-graph"
    "pulp.vellum-closure-gate|extraction-graph"
    "pulp.vellum-view-core-pulp-kept|extraction-graph"
    "renderer3d-probe-tests|renderer3d|PULP_ENABLE_GPU"
    "test/fixtures/data_display_editor|pulp-ui"
    "view-webview-detector-owner|pulp-ui"
)

# The Windows native factory exercises the legacy HWND editor host.
# The Windows ledger audit (tools/scripts/vellum_mode_ledger_audit.py) fails any Windows
# registration that lacks a row in this table, so a row and its guard land together.
set(PULP_VELLUM_IN_TREE_WINDOWS_RETIRED_TESTS
    "pulp-test-plugin-view-host-factory|pulp-ui|PULP_ENABLE_GPU"
)
if(WIN32)
    list(APPEND PULP_VELLUM_IN_TREE_RETIRED_TESTS ${PULP_VELLUM_IN_TREE_WINDOWS_RETIRED_TESTS})
endif()

# The class and reason text of `key`, or a refusal naming `name`.
function(_pulp_vellum_in_tree_reason name key out_class out_text)
    foreach(_r IN LISTS PULP_VELLUM_IN_TREE_TEST_RETIREMENT_REASONS)
        if(_r MATCHES "^${key}\\|([a-z-]+)\\|(.*)$")
            set(${out_class} "${CMAKE_MATCH_1}" PARENT_SCOPE)
            set(${out_text} "${CMAKE_MATCH_2}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    message(FATAL_ERROR
        "PULP_UI_FROM_VELLUM_IN_TREE: retired test ${name} names the unknown reason '${key}'")
endfunction()

# Splits an entry into its name, key, lift target ("" unless pending) and
# feature option ("" when it always applies), and refuses a pending entry
# without a lift target or another with one.
function(_pulp_vellum_in_tree_entry entry out_name out_key out_lift out_option out_class out_text)
    if(NOT entry MATCHES "^([^|]+)\\|([a-z0-9-]+)(:([A-Za-z0-9_./:+-]+))?(\\|([A-Z][A-Z0-9_]*(\\+[A-Z][A-Z0-9_]*)*))?$")
        message(FATAL_ERROR "PULP_UI_FROM_VELLUM_IN_TREE: malformed retired-test entry '${entry}'")
    endif()
    set(_name "${CMAKE_MATCH_1}")
    set(_key "${CMAKE_MATCH_2}")
    set(_lift "${CMAKE_MATCH_4}")
    set(_option "${CMAKE_MATCH_6}")
    _pulp_vellum_in_tree_reason("${_name}" "${_key}" _class _text)
    if(_class STREQUAL "pending" AND _lift STREQUAL "")
        message(FATAL_ERROR
            "PULP_UI_FROM_VELLUM_IN_TREE: pending test ${_name} (${_key}) names no lift "
            "target; write it as ${_name}|${_key}:<target>")
    endif()
    if(NOT _class STREQUAL "pending" AND NOT _lift STREQUAL "")
        message(FATAL_ERROR
            "PULP_UI_FROM_VELLUM_IN_TREE: ${_class} test ${_name} (${_key}) names a lift "
            "target; only a pending reason has one")
    endif()
    set(${out_name} "${_name}" PARENT_SCOPE)
    set(${out_key} "${_key}" PARENT_SCOPE)
    set(${out_lift} "${_lift}" PARENT_SCOPE)
    set(${out_option} "${_option}" PARENT_SCOPE)
    set(${out_class} "${_class}" PARENT_SCOPE)
    set(${out_text} "${_text}" PARENT_SCOPE)
endfunction()

# Sets `out` to TRUE when every option of an entry ("" for none, else names
# joined with "+") is on.
function(_pulp_vellum_in_tree_in_force option out)
    set(_on TRUE)
    string(REPLACE "+" ";" _options "${option}")
    foreach(_one IN LISTS _options)
        if(NOT ${_one})
            set(_on FALSE)
        endif()
    endforeach()
    set(${out} ${_on} PARENT_SCOPE)
endfunction()

# Sets `out` to TRUE when `name` is a retired test in this mode, and reports it.
function(pulp_vellum_in_tree_test_retired name out)
    set(_retired FALSE)
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_RETIRED_TESTS)
        string(REGEX REPLACE "\\|.*$" "" _entry_name "${_entry}")
        if(NOT _entry_name STREQUAL name)
            continue()
        endif()
        _pulp_vellum_in_tree_entry("${_entry}" _n _key _lift _option _class _text)
        _pulp_vellum_in_tree_in_force("${_option}" _in_force)
        if(NOT _in_force)
            break()
        endif()
        get_property(_seen GLOBAL PROPERTY PULP_VELLUM_IN_TREE_RETIRED_SEEN)
        if(NOT name IN_LIST _seen)
            set_property(GLOBAL APPEND PROPERTY PULP_VELLUM_IN_TREE_RETIRED_SEEN "${name}")
            set(_lift_text "")
            if(_lift MATCHES "^source:(.+)$")
                set(_lift_text " (re-enable when ${CMAKE_MATCH_1} no longer includes Pulp's view or canvas headers)")
            elseif(_lift MATCHES "^flag:(.+)$")
                set(_lift_text " (re-enable when ${CMAKE_MATCH_1} is true in this mode)")
            elseif(_lift)
                set(_lift_text " (re-enable when ${_lift} builds in this mode)")
            endif()
            message(STATUS
                "Pulp UI from Vellum (in tree): retired test ${name}: ${_class}: ${_text}${_lift_text}")
        endif()
        set(_retired TRUE)
        break()
    endforeach()
    set(${out} ${_retired} PARENT_SCOPE)
endfunction()

# pulp_vellum_in_tree_record_suite(<name> SOURCES ... LIBRARIES ...
#     INCLUDE_DIRS ... COMPILE_DEFINITIONS ... TEST_SPEC <spec>)
# Records the registration of a retired pulp_add_test_suite() suite, with its
# sources resolved against the registering directory. The final check writes
# them all to pulp-vellum-in-tree-retired-suites.json in the build directory,
# which tools/scripts/vellum_suite_lane.py reads to rebuild a suite against the
# installed SDK.
function(pulp_vellum_in_tree_record_suite name)
    cmake_parse_arguments(R "" "TEST_SPEC" "SOURCES;LIBRARIES;INCLUDE_DIRS;COMPILE_DEFINITIONS" ${ARGN})
    set(_json "{}")
    string(JSON _json SET "${_json}" name "\"${name}\"")
    string(JSON _json SET "${_json}" directory "\"${CMAKE_CURRENT_SOURCE_DIR}\"")
    foreach(_field SOURCES LIBRARIES INCLUDE_DIRS COMPILE_DEFINITIONS)
        set(_array "[]")
        set(_i 0)
        foreach(_value IN LISTS R_${_field})
            if(_field STREQUAL "SOURCES" AND NOT IS_ABSOLUTE "${_value}" AND NOT _value MATCHES "^\\$<")
                set(_value "${CMAKE_CURRENT_SOURCE_DIR}/${_value}")
            endif()
            string(REPLACE "\\" "\\\\" _value "${_value}")
            string(REPLACE "\"" "\\\"" _value "${_value}")
            string(JSON _array SET "${_array}" ${_i} "\"${_value}\"")
            math(EXPR _i "${_i} + 1")
        endforeach()
        string(TOLOWER "${_field}" _key)
        string(JSON _json SET "${_json}" ${_key} "${_array}")
    endforeach()
    string(REPLACE "\"" "\\\"" _spec "${R_TEST_SPEC}")
    string(JSON _json SET "${_json}" test_spec "\"${_spec}\"")
    set_property(GLOBAL APPEND PROPERTY PULP_VELLUM_IN_TREE_RECORDED_SUITES "${name}")
    set_property(GLOBAL PROPERTY "PULP_VELLUM_IN_TREE_SUITE_${name}" "${_json}")
endfunction()

# Records a pulp_add_test_group() group created in the mode, so the final check
# can refuse one that no member joined.
function(pulp_vellum_in_tree_note_test_group name)
    set_property(GLOBAL APPEND PROPERTY PULP_VELLUM_IN_TREE_TEST_GROUPS "${name}")
endfunction()

# Sets `out` to a failure line when the source a pending entry waits on is
# gone, or no longer includes a Pulp view or canvas header this mode does not
# serve (one under core/editor_bridge is Pulp's own and stays).
function(_pulp_vellum_in_tree_source_lift name path out)
    set(${out} "" PARENT_SCOPE)
    set(_file "${CMAKE_SOURCE_DIR}/${path}")
    if(NOT EXISTS "${_file}")
        set(${out} "${name} waits on source ${path}, which does not exist" PARENT_SCOPE)
        return()
    endif()
    file(STRINGS "${_file}" _includes REGEX "^[ \t]*#[ \t]*include[ \t]*[<\"]pulp/(view|canvas)/")
    foreach(_line IN LISTS _includes)
        string(REGEX REPLACE "^.*[<\"](pulp/(view|canvas)/[^>\"]+)[>\"].*$" "\\1" _header "${_line}")
        if(NOT EXISTS "${CMAKE_SOURCE_DIR}/core/editor_bridge/include/${_header}")
            return()
        endif()
    endforeach()
    set(${out} "re-enable ${name}: ${path} no longer includes a Pulp view or canvas header" PARENT_SCOPE)
endfunction()

# Runs once the whole tree is configured.
function(_pulp_vellum_in_tree_check_retired_tests)
    get_property(_seen GLOBAL PROPERTY PULP_VELLUM_IN_TREE_RETIRED_SEEN)
    set(_failures "")
    # A listed name must never be registered: one registered with a plain
    # add_test() means its site lacks the retire guard.
    set(_listed "")
    set(_listed_off "")
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_RETIRED_TESTS)
        string(REGEX REPLACE "\\|.*$" "" _name "${_entry}")
        list(APPEND _listed "${_name}")
        if(_entry MATCHES "\\|([A-Z][A-Z0-9_+]*)$")
            _pulp_vellum_in_tree_in_force("${CMAKE_MATCH_1}" _in_force)
            if(NOT _in_force)
                list(APPEND _listed_off "${_name}")
            endif()
        endif()
    endforeach()
    _pulp_vellum_directories("${CMAKE_SOURCE_DIR}" _test_dirs)
    foreach(_dir IN LISTS _test_dirs)
        get_property(_dir_tests DIRECTORY "${_dir}" PROPERTY TESTS)
        foreach(_test IN LISTS _dir_tests)
            if(_test IN_LIST _listed AND NOT _test IN_LIST _listed_off)
                list(APPEND _failures
                    "${_test} is retired but registered with add_test() in ${_dir}; guard its site with pulp_test_retired_in_vellum_mode()")
            endif()
        endforeach()
    endforeach()
    # Stale entries, and pending entries whose lift target now builds.
    set(_unbuilt "")
    foreach(_u IN LISTS PULP_VELLUM_IN_TREE_UNBUILT_TARGETS)
        string(REGEX REPLACE "\\|.*$" "" _u "${_u}")
        list(APPEND _unbuilt "${_u}")
    endforeach()
    set(_counts_retired 0)
    set(_counts_pending 0)
    set(_counts_default 0)
    set(_counts_container 0)
    set(_counts_off 0)
    foreach(_entry IN LISTS PULP_VELLUM_IN_TREE_RETIRED_TESTS)
        _pulp_vellum_in_tree_entry("${_entry}" _name _key _lift _option _class _text)
        _pulp_vellum_in_tree_in_force("${_option}" _in_force)
        if(NOT _in_force)
            # Not in force: its test must be compiled out with the option, so
            # one registered or defined anyway means the condition is wrong.
            set(_registered FALSE)
            foreach(_dir IN LISTS _test_dirs)
                get_property(_dir_tests DIRECTORY "${_dir}" PROPERTY TESTS)
                if(_name IN_LIST _dir_tests)
                    set(_registered TRUE)
                endif()
            endforeach()
            if(_registered OR TARGET "${_name}")
                list(APPEND _failures
                    "${_name} is listed for ${_option} builds only, but is registered or defined with ${_option} off; drop the condition")
            endif()
            math(EXPR _counts_off "${_counts_off} + 1")
            continue()
        endif()
        if(NOT _name IN_LIST _seen)
            list(APPEND _failures
                "${_name} is listed but never asked about, so its entry is stale")
        endif()
        if(_class STREQUAL "pending")
            math(EXPR _counts_pending "${_counts_pending} + 1")
            if(_lift MATCHES "^source:(.+)$")
                _pulp_vellum_in_tree_source_lift("${_name}" "${CMAKE_MATCH_1}" _lift_failure)
                if(_lift_failure)
                    list(APPEND _failures "${_lift_failure}")
                endif()
            elseif(_lift MATCHES "^flag:(.+)$")
                set(_flag "${CMAKE_MATCH_1}")
                if(NOT DEFINED ${_flag})
                    list(APPEND _failures
                        "${_name} waits on the flag ${_flag}, which this build never defines")
                elseif(${_flag})
                    list(APPEND _failures
                        "re-enable ${_name}: ${_flag} is now true in this mode")
                endif()
            elseif(TARGET "${_lift}")
                get_target_property(_real "${_lift}" ALIASED_TARGET)
                if(NOT _real)
                    set(_real "${_lift}")
                endif()
                if(NOT _real IN_LIST _unbuilt)
                    list(APPEND _failures
                        "re-enable ${_name}: ${_lift} now builds in this mode")
                endif()
            elseif(NOT _lift IN_LIST PULP_VELLUM_IN_TREE_DEFAULT_ONLY_TARGETS)
                list(APPEND _failures
                    "${_name} waits on ${_lift}, which is no target in this mode and not in PULP_VELLUM_IN_TREE_DEFAULT_ONLY_TARGETS")
            endif()
        elseif(_class STREQUAL "container")
            math(EXPR _counts_container "${_counts_container} + 1")
        elseif(_class STREQUAL "retired")
            math(EXPR _counts_retired "${_counts_retired} + 1")
        else()
            math(EXPR _counts_default "${_counts_default} + 1")
        endif()
    endforeach()
    get_property(_groups GLOBAL PROPERTY PULP_VELLUM_IN_TREE_TEST_GROUPS)
    foreach(_group IN LISTS _groups)
        get_target_property(_members "${_group}" PULP_TEST_GROUP_MEMBERS)
        if(NOT _members)
            list(APPEND _failures
                "every member of test group ${_group} is retired, so retire the group too")
        endif()
    endforeach()
    if(_failures)
        list(JOIN _failures "\n  " _list)
        message(FATAL_ERROR "PULP_UI_FROM_VELLUM_IN_TREE: the retired-test list does not hold:\n  ${_list}")
    endif()
    # A retired test that a manifest defines itself (add_executable plus
    # catch_discover_tests) stays a target but is not registered; it leaves
    # `all`, with everything that depends on it.
    set(_defined "")
    foreach(_name IN LISTS _seen)
        if(TARGET "${_name}")
            list(APPEND _defined "${_name}")
        endif()
    endforeach()
    if(_defined)
        _pulp_vellum_in_tree_dependents("${CMAKE_SOURCE_DIR}" "${_defined}" _followers)
        foreach(_target IN LISTS _defined _followers)
            set_property(TARGET "${_target}" PROPERTY EXCLUDE_FROM_ALL TRUE)
        endforeach()
    endif()
    # The registrations of the retired suites, for the Vellum suite lane.
    get_property(_recorded GLOBAL PROPERTY PULP_VELLUM_IN_TREE_RECORDED_SUITES)
    set(_suites "{}")
    foreach(_name IN LISTS _recorded)
        get_property(_suite GLOBAL PROPERTY "PULP_VELLUM_IN_TREE_SUITE_${_name}")
        string(JSON _suites SET "${_suites}" "${_name}" "${_suite}")
    endforeach()
    set(_doc "{}")
    string(JSON _doc SET "${_doc}" schema "\"pulp.vellum-in-tree-retired-suites.v1\"")
    string(JSON _doc SET "${_doc}" source_dir "\"${CMAKE_SOURCE_DIR}\"")
    string(JSON _doc SET "${_doc}" suites "${_suites}")
    file(WRITE "${CMAKE_BINARY_DIR}/pulp-vellum-in-tree-retired-suites.json" "${_doc}\n")
    # The applied list, for checks that excuse a retired name (pr-fast-tier-contract).
    list(JOIN _seen "\n" _seen_lines)
    file(WRITE "${CMAKE_BINARY_DIR}/pulp-vellum-in-tree-retired-tests.txt" "${_seen_lines}\n")
    list(LENGTH _seen _count)
    set(_off_text "")
    if(_counts_off GREATER 0)
        set(_off_text "; ${_counts_off} more listed for a feature option this build has off")
    endif()
    message(STATUS "Pulp UI from Vellum (in tree): ${_count} tests retired from this mode "
        "(${_counts_retired} retired, ${_counts_pending} pending, ${_counts_default} default-only, "
        "${_counts_container} containers)${_off_text}")
endfunction()
