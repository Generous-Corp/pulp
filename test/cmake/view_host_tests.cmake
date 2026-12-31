# View, accessibility, host scanner, platform audio-device, and host hook tests.
# Included by test/CMakeLists.txt; keep related test registrations here.

add_test(NAME sdl-window-host-resize-contract
    COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -P ${CMAKE_CURRENT_LIST_DIR}/test_sdl_window_host_resize_contract.cmake)
set_tests_properties(sdl-window-host-resize-contract PROPERTIES
    LABELS "view;host;gate"
    TIMEOUT 60)

# The overlay-dismissal policy has one implementation, and every platform host
# routes through it. Hand-rolled per-host copies drift silently and did: one
# read the process-global shim mirror so a press in one editor dismissed
# another's popover, one never honoured outside-click consumption, and the DAW
# plugin hosts had no Escape path at all. The behaviour itself is covered by
# pulp-test-overlay-routing; this gate covers whether each host still routes
# through the shared verbs instead of re-deriving the decision from the slot.
add_test(NAME overlay-dismissal-wiring
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/../tools/scripts/overlay_dismissal_wiring_guard.py)
set_tests_properties(overlay-dismissal-wiring PROPERTIES
    LABELS "view;host;gate"
    TIMEOUT 60)

# Grouped executables for this manifest (pulp_add_test_group in
# tools/cmake/PulpTestSuite.cmake): each member keeps its own registration
# and properties; only the binary behind them is shared. Members are grouped
# by the compile line they already had: the pulp::view line (pulp::state,
# pulp::audio and pulp::canvas add nothing to it), pulp::format, pulp::host,
# pulp::midi, pulp::audio with the source root on the include path, and the
# pulp::view + pulp::format line. The ObjC++ suites cannot reuse the C++ test
# PCH (CMake refuses a CXX carrier for an OBJCXX TU), so on macOS they share a
# NO_PCH group of their own; the two suites that carry a .mm companion there
# join that group on macOS and the plain C++ group elsewhere. A suite stays on
# its own when it needs its own process or compile line: the isolated scanner
# (fixture paths baked in with $<TARGET_FILE:...>), the CLAP editor
# audio-continuity RT allocation probe, the plugin-view-host design-viewport
# bundle (its own pulp::view-script + Skia-conditional link line, and it
# swizzles NSTextInputContext for the whole process), the two host-editor
# ObjC++ suites and hosted-editor-migration (a pulp::host line no sibling
# shares), cfrunloop-cooperation (pulp::events + CoreFoundation),
# audio-system-hotplug and udev-monitor (a line no sibling shares), and the
# JACK suite (only built with a JACK dev package).
pulp_add_test_group(pulp-test-group-view-host
    LIBRARIES pulp::view pulp::state pulp::audio pulp::canvas)
pulp_add_test_group(pulp-test-group-view-host-format LIBRARIES pulp::format)
pulp_add_test_group(pulp-test-group-view-host-hosting LIBRARIES pulp::host)
pulp_add_test_group(pulp-test-group-view-host-midi LIBRARIES pulp::midi)
pulp_add_test_group(pulp-test-group-view-host-audio-devices
    LIBRARIES pulp::audio
    INCLUDE_DIRS ${CMAKE_SOURCE_DIR})
pulp_add_test_group(pulp-test-group-view-host-format-view
    LIBRARIES pulp::view pulp::format pulp::state pulp::audio pulp::midi)
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_group(pulp-test-group-view-host-mac NO_PCH
        LIBRARIES pulp::view "-framework AppKit")
    set(_pulp_view_host_native_group pulp-test-group-view-host-mac)
else()
    set(_pulp_view_host_native_group pulp-test-group-view-host)
endif()

# TableModel data/sort layer
pulp_add_test_suite(pulp-test-table-model GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-rmlui-host-bridge GROUP pulp-test-group-view-host
    LIBRARIES pulp::view LABELS "view;rmlui;host")
pulp_add_test_suite(pulp-test-rmlui-importer-adapter GROUP pulp-test-group-view-host
    LIBRARIES pulp::view LABELS "view;rmlui;importer")
# ModulationMatrix data model
pulp_add_test_suite(pulp-test-modulation-matrix GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# ModulationMatrixWidget canvas widget
pulp_add_test_suite(pulp-test-modulation-matrix-widget GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Lasso selection overlay
pulp_add_test_suite(pulp-test-lasso GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# WaveformRecorder three-state recorder widget (Ink & Signal design system)
pulp_add_test_suite(pulp-test-waveform-recorder GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-design-frame-momentary GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Split pane layout widget
pulp_add_test_suite(pulp-test-split-view GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# CommandRegistry + KeyMappingEditor (Pulp-native names)
pulp_add_test_suite(pulp-test-command-registry GROUP pulp-test-group-view-host
    LIBRARIES pulp::view pulp::state)
# Audio Inspector developer tool window
pulp_add_test_suite(pulp-test-audio-inspector-window GROUP pulp-test-group-view-host
    LIBRARIES pulp::view pulp::audio)
# PluginDescriptor vendor_url + vendor_email
pulp_add_test_suite(pulp-test-vendor-url GROUP pulp-test-group-view-host-format
    LIBRARIES pulp::format)
# Image cache + ImageView↔ImageCache wiring
pulp_add_test_suite(pulp-test-image-cache GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-image-view-cache GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Accessibility tree snapshot
pulp_add_test_suite(pulp-test-accessibility-tree GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Per-class recycling ViewPool + View::prepare_for_reuse
pulp_add_test_suite(pulp-test-view-pool GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Hover-cursor tracking: platform cursor APIs re-ask only on pointer motion, so
# this is the portable half of keeping the cursor correct under a still pointer.
pulp_add_test_suite(pulp-test-hover-cursor GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# View mutation/lifetime contract: identity across callbacks, transactional
# attach, root-owned retirement, exactly-once frame-clock propagation.
pulp_add_test_suite(pulp-test-view-lifecycle-contract GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Recycling virtualized list primitive
pulp_add_test_suite(pulp-test-virtual-list GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-virtual-list-sample-manager GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Recycling virtualized 2D grid primitive
pulp_add_test_suite(pulp-test-virtual-grid GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Text-accessibility scaffold
pulp_add_test_suite(pulp-test-text-accessibility GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# macOS NSAccessibility backend for TextAccessibilityNode
# macOS menu-bar assembly: app-menu placement, Quit ordering, separator rules.
# The menu is written once via [NSApp setMainMenu:] and never read back by
# other code, so nothing else can catch a regression here.
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-app-menu-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_app_menu_mac.mm
        LIBRARIES pulp::view "-framework AppKit")
endif()
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-text-accessibility-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_text_accessibility_macos.mm
        LIBRARIES pulp::view "-framework AppKit")
endif()
# macOS hover delivery for a hosted PluginViewHost (tracking area +
# host-window acceptsMouseMovedEvents).
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-plugin-view-hover-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_plugin_view_host_hover_macos.mm
        LIBRARIES pulp::view "-framework AppKit")
endif()
# A press into a hosted editor whose window is not key reaches the control
# (-acceptsFirstMouse: on both plug-in host views), driven through NSWindow.
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-plugin-view-first-mouse-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_plugin_view_host_first_mouse_macos.mm
        LIBRARIES pulp::view "-framework AppKit")
endif()
# Both macOS plug-in host views register for file and text drags and carry the
# drop methods of their NSDraggingDestination category, linked from the library.
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-plugin-view-drag-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_plugin_view_host_drag_macos.mm
        LIBRARIES pulp::view "-framework AppKit")
endif()
# A plug-in editor opens on its own declared background: the backing layer and
# every pixel of a frame painted before the document mounts, on both macOS
# plug-in hosts (PluginViewHost::Options::background_rgb).
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-plugin-view-first-frame-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_plugin_view_host_first_frame_macos.mm
        LIBRARIES pulp::view "-framework AppKit")
    # A closed plug-in editor releases its view and layer on every reopen, and
    # a layer still held after close has given up its drawables. ARC for the
    # weak references the test watches the view and layer through.
    pulp_add_test_suite(pulp-test-plugin-view-teardown-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_plugin_view_host_teardown_macos.mm
        LIBRARIES pulp::view "-framework AppKit")
    set_source_files_properties(test_plugin_view_host_teardown_macos.mm
        PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    # The same contract for standalone app windows (WindowOptions::background_rgb).
    pulp_add_test_suite(pulp-test-window-host-first-frame-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_window_host_first_frame_macos.mm
        LIBRARIES pulp::view "-framework AppKit")
    # A destroyed standalone window host releases its window, view and layer
    # on every reopen, and a layer still held after it has given up its
    # drawables. ARC for the weak references the test watches them through.
    pulp_add_test_suite(pulp-test-window-host-teardown-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_window_host_teardown_macos.mm
        LIBRARIES pulp::view "-framework AppKit")
    set_source_files_properties(test_window_host_teardown_macos.mm
        PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    # A plug-in editor's wheel event says whether its deltas are wheel lines
    # or points (MouseEvent::scroll_precise from hasPreciseScrollingDeltas).
    pulp_add_test_suite(pulp-test-plugin-view-wheel-macos GROUP pulp-test-group-view-host-mac
        SOURCES test_plugin_view_host_wheel_macos.mm
        LIBRARIES pulp::view "-framework AppKit")
endif()

# The lite editor stack's plug-in view host. The executable compiles the macOS
# plug-in host sources itself with PULP_VIEW_LITE_HOST=1 and its own ObjC
# suffix, exactly as a LITE_EDITOR plug-in's cluster does, so its objects stand
# in for the library's: an editor that asks for the GPU host must get the
# CoreGraphics host and one warning, and the GPU view class must be absent.
if(APPLE AND NOT PULP_IOS AND PULP_HAS_SKIA)
    set(_pulp_mac_view_dir ${CMAKE_SOURCE_DIR}/core/view/platform/mac)
    pulp_add_test_suite(pulp-test-lite-editor-host-mac
        SOURCES test_lite_editor_host_mac.mm
            ${_pulp_mac_view_dir}/plugin_view_host_mac.mm
            ${_pulp_mac_view_dir}/plugin_view_host_mac_text_input.mm
            ${_pulp_mac_view_dir}/plugin_view_host_mac_drag.mm
        LIBRARIES pulp::view "-framework AppKit"
        COMPILE_DEFINITIONS PULP_VIEW_LITE_HOST=1 PULP_VIEW_OBJC_SUFFIX=_LiteHostTest)
    unset(_pulp_mac_view_dir)
    # The same face-identity table against the full and the lite text stack.
    pulp_tests_retired_in_vellum_mode(_pulp_retired
        pulp-test-face-identity-full pulp-test-face-identity-lite)
    if(TARGET pulp-canvas-lite-objects AND NOT _pulp_retired)
        pulp_add_test_suite(pulp-test-face-identity-full
            SOURCES test_face_identity_stacks.cpp
            LIBRARIES pulp::canvas
            COMPILE_DEFINITIONS PULP_FACE_IDENTITY_LITE=0)
        pulp_add_test_suite(pulp-test-face-identity-lite
            SOURCES test_face_identity_stacks.cpp $<TARGET_OBJECTS:pulp-canvas-lite-objects>
            LIBRARIES pulp::canvas
            COMPILE_DEFINITIONS PULP_FACE_IDENTITY_LITE=1)
    endif()
endif()
# Windows UIA backend — compile-gated on _WIN32 in the
# source. The sentinel test case keeps the binary present + named
# consistently on non-Windows hosts so ctest output stays stable.
pulp_add_test_suite(pulp-test-text-accessibility-windows GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Linux AccessKit backend — compile-gated on
# __linux__ && !__ANDROID__; sentinel on other hosts.
pulp_add_test_suite(pulp-test-text-accessibility-linux GROUP pulp-test-group-view-host
    SOURCES ${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/tests/test_text_accessibility_linux.cpp
    LIBRARIES pulp::view)
# A/B compare
pulp_add_test_suite(pulp-test-ab-compare GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# ViewSize::aspect_ratio field
pulp_add_test_suite(pulp-test-view-size-aspect GROUP pulp-test-group-view-host-format
    LIBRARIES pulp::format)

# Declarative gesture recognizers and arbiter state.
pulp_add_test_suite(pulp-test-gesture-recognizer GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# WindowHost::set_design_viewport pure-math
# coverage. Locks down the scale + letterbox transform that the mac
# GPU host (and any other future platform host) uses to fit
# fixed-design content into the current window.
pulp_add_test_suite(pulp-test-view-design-viewport GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# Shared continuous-frame predicate (needs_continuous_frames) the window /
# plugin-view hosts and a foreign-host embed tick gate repaint on.
pulp_add_test_suite(pulp-test-continuous-frames GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# Frame-pipeline Perfetto instrumentation: drives frames headlessly through the
# offscreen GPU path and proves the render/layout/canvas/gpu spans land in the
# flushed trace (PULP_TRACING=ON), or the no-op contract holds (OFF). Self-skips
# without a GPU capture backend. pulp::view carries the tracing interface + GPU
# frame path transitively.
pulp_add_test_suite(pulp-test-trace-frame-pipeline GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# Presentation + GPU-diagnostics policy (WAH-13): the embedded-editor
# non-blocking default that both the Windows and Linux hosts now read from one
# place, and the opt-in gate on Dawn timestamp queries.
# pulp::view only: pulp::render does not exist in a no-GPU build, which is
# the configuration the diff-coverage lane uses. The GpuSurface::Config
# assertions are __has_include-guarded in the source.
pulp_add_test_suite(pulp-test-present-policy GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# Shared window->root inverse transform (WAH-10). Round-trip against the
# forward transform, because that is the property that matters: the point paint
# places at X must be the point input recovers from a click at X.
pulp_add_test_suite(pulp-test-design-viewport-inverse GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# Sub-view rect-level partial invalidation: View::request_repaint(Rect) →
# WindowHost dirty-region accumulation. Pins the local->root mapping, the
# bounding-box union, and the full-repaint escalations (no-arg, transform,
# empty rect, sticky-full).
pulp_add_test_suite(pulp-test-partial-invalidation GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# Host-side consumption of the accumulated dirty region: WindowHost::paint_root
# clips the canvas to pending_dirty_bounds() for a bounded frame and paints
# unclipped for a full one, clearing the pending region after each paint.
pulp_add_test_suite(pulp-test-dirty-region-consumption GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# PendingDamage's take()/restore() consume-and-return contract — the operation
# that stops a host from reading three accessors and then clearing a different
# logical state, and that lets a frame which never reached the screen keep its
# damage for the retry.
pulp_add_test_suite(pulp-test-pending-damage GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# PendingResize: a host's resize notification runs once per frame with the
# latest size, however many size events the frame absorbed.
pulp_add_test_suite(pulp-test-pending-resize GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# X11ResizeEcho: the Linux plug-in host drops a ConfigureNotify older than its
# own last XResizeWindow, so a stale echo cannot revert the size. Serial
# arithmetic only, so it runs on every platform.
pulp_add_test_suite(pulp-test-x11-resize-echo GROUP pulp-test-group-view-host
    SOURCES ${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/tests/test_x11_resize_echo.cpp
    LIBRARIES pulp::view)

# PluginViewHost GPU-surface lifecycle notification: delayed creation (the
# Windows attach-time ordering), detach, destruction, reattach, mid-session
# recreation, and no-callback-after-unsubscribe. Deliberately does NOT link
# pulp::render — the contract is about pointer publication, so the suite runs
# in no-GPU configurations too.
pulp_add_test_suite(pulp-test-gpu-surface-lifecycle GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# The SHARED adapter binding (bind_gpu_surface) that wires a host's surface
# lifecycle into a scripted UI session, plus the CPU-fallback diagnostic that
# must stay silent while the surface is merely `pending`. Five format adapters
# depend on this one helper.
pulp_add_test_suite(pulp-test-gpu-surface-binding GROUP pulp-test-group-view-host-format-view
    LIBRARIES pulp::format pulp::view pulp::state)

# The PURE half of the shared Windows/Linux frame pipeline: the damage -> clip
# decision (hazard model, design-viewport mapping, pixel snapping) and the
# scene paint body. Skia-free on purpose, so the logic the Windows and Linux
# hosts share is exercised by the macOS gate.
pulp_add_test_suite(pulp-test-plugin-frame-clip GROUP pulp-test-group-view-host
    LIBRARIES pulp::view pulp::canvas)

# The GPU drive on top of it: the visible-frame success contract (a failed
# native wrap / blit / submit is never a rendered frame), damage retention
# across a failed frame, and the bounded surface-recreate policy. Compiles to a
# sentinel without Skia.
pulp_add_test_suite(pulp-test-plugin-frame-renderer GROUP pulp-test-group-view-host
    LIBRARIES pulp::view pulp::canvas)

# paint_all compositing-layer contract (WI-27). After the FU-4 decomposition,
# pins the push_effect_layers / pop_effect_layers save-depth invariant across
# the full layer-inducing config matrix (opacity / filter / mask / blend /
# backdrop / effect-chain / combos) with and without an overflow clip: save
# stack balanced, save_layer* count == expected layers_pushed, backdrop wraps
# the effect layer. RecordingCanvas — no raster backend.
pulp_add_test_suite(pulp-test-paint-layer-balance GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# Root-View "◉ TRACING" reminder badge: painted only in a PULP_TRACING=ON build
# and suppressible via set_tracing_badge_visible(). Config-agnostic — asserts the
# badge is present under ON and wholly absent under the default OFF build, using a
# RecordingCanvas (no raster backend).
pulp_add_test_suite(pulp-test-tracing-badge GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# PluginViewHost design-viewport wiring (mac CPU + GPU). The pure
# math is already pinned by `pulp-test-view-design-viewport`; covers the
# PluginViewHost virtuals + CPU-host inverse mouse mapping (GPU section
# soft-skips without Dawn; foundation for CLAP/VST3 resize negotiation)
# and the keyboard-focus host-etiquette contract (prior-responder
# restore, host-grab ends text input — keeps Musical Typing alive).
# Embedded-plugin key routing: which keys the editor consumes, and which it
# must hand back to the DAW (transport, Musical Typing, host shortcuts). The
# policy is portable, so this suite runs on every lane; the macOS NSView seam
# that consumes it is pinned by the [host-forward] case below.
pulp_add_test_suite(pulp-test-plugin-key-routing GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

pulp_test_retired_in_vellum_mode(pulp-test-plugin-view-host-design-viewport _pulp_retired)
if(NOT _pulp_retired)
    if(APPLE AND NOT PULP_IOS)
        add_executable(pulp-test-plugin-view-host-design-viewport
            test_plugin_view_host_design_viewport.mm
            test_plugin_view_host_key_focus.mm
            test_plugin_view_host_script_keys.mm
            test_plugin_view_host_text_input.mm)
        target_link_libraries(pulp-test-plugin-view-host-design-viewport PRIVATE
            pulp::view pulp::view-script pulp::canvas Catch2::Catch2WithMain "-framework AppKit")
        if(PULP_HAS_SKIA)
            target_link_libraries(pulp-test-plugin-view-host-design-viewport
                PRIVATE pulp::render skia::skia)
            target_compile_definitions(pulp-test-plugin-view-host-design-viewport
                PRIVATE PULP_HAS_SKIA=1)
            target_include_directories(pulp-test-plugin-view-host-design-viewport
                PRIVATE ${SKIA_INCLUDE_DIRS})
        endif()
        catch_discover_tests(pulp-test-plugin-view-host-design-viewport)
    endif()
endif()

# Design-tool viewport resolver probe-layout pattern. Locks in the
# yoga-measured-height path that the design-tool
# example uses to auto-size its window for grid + row trees where
# View::intrinsic_height returns 0.
pulp_add_test_suite(pulp-test-design-tool-viewport-resolver GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# NativeViewHost widget (R1) — native child embed geometry + lifecycle
set(_pulp_native_view_host_sources test_native_view_host.cpp)
if(APPLE AND NOT PULP_IOS)
    # macOS companion: exercises the real CALayer-mask clip helper.
    list(APPEND _pulp_native_view_host_sources test_native_view_host_mac.mm)
endif()
pulp_add_test_suite(pulp-test-native-view-host GROUP ${_pulp_view_host_native_group}
    SOURCES ${_pulp_native_view_host_sources}
    LIBRARIES pulp::view)

# View host bridges — screenshot/window/plugin-view
set(_pulp_view_host_bridge_sources test_view_host_bridge.cpp)
if(APPLE AND NOT PULP_IOS)
    list(APPEND _pulp_view_host_bridge_sources test_view_host_bridge_mac.mm)
endif()
pulp_add_test_suite(pulp-test-view-host-bridge GROUP ${_pulp_view_host_native_group}
    SOURCES ${_pulp_view_host_bridge_sources}
    LIBRARIES pulp::view)
# The only [lifecycle] case lives in the macOS companion, so the lifecycle
# registration exists only where that source is compiled; elsewhere a grouped
# member spec that matches nothing fails the post-build discovery.
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-view-host-bridge GROUP ${_pulp_view_host_native_group}
        SOURCES ${_pulp_view_host_bridge_sources}
        LIBRARIES pulp::view
        TEST_SPEC "[lifecycle]"
        TEST_PREFIX "lifecycle::"
        LABELS lifecycle)
endif()
# Scan blacklist
# `slow`: file-mtime sleep loops (rebuilt-plugin-not-blacklisted
# flow waits on filesystem timestamp resolution). Each test ~1s.
pulp_add_test_suite(pulp-test-scan-blacklist GROUP pulp-test-group-view-host-hosting
    LIBRARIES pulp::host
    LABELS slow)
# Crash-isolated scanner. Skipped on iOS/Android
# where pulp-scan-worker isn't built (sandboxed platforms can't fork).
if(NOT IOS AND NOT ANDROID)
    add_executable(pulp-isolated-scanner-crash-helper
        fixtures/isolated_scanner_crash_helper.cpp)
    set_target_properties(pulp-isolated-scanner-crash-helper PROPERTIES
        OUTPUT_NAME "pulp-isolated-scanner-crash-helper")

    add_executable(pulp-test-isolated-scanner test_isolated_scanner.cpp)
    # pulp::platform comes transitively via pulp::host (it's a PRIVATE
    # dep there, but the static-archive link still pulls in the symbols
    # the test needs through pulp::host's USAGE side). We only have to
    # list Catch2 + the public dep.
    target_link_libraries(pulp-test-isolated-scanner PRIVATE
        pulp::host
        Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-isolated-scanner PRIVATE
        PULP_ISOLATED_SCANNER_REAL_WORKER="$<TARGET_FILE:pulp-scan-worker>"
        PULP_ISOLATED_SCANNER_CRASH_HELPER="$<TARGET_FILE:pulp-isolated-scanner-crash-helper>")
    add_dependencies(pulp-test-isolated-scanner
        pulp-scan-worker
        pulp-isolated-scanner-crash-helper)
    if(PULP_HAS_CLAP)
        # Two bundles from one source (fixtures/scan_probe_clap.cpp): the
        # probe marks the file PULP_TEST_DLOPEN_MARKER names when it is
        # loaded and lists one descriptor; the other aborts in
        # clap_entry.init. Flat `.clap` files, so every platform's scanner
        # and loader open them the same way.
        add_library(pulp-test-fixture-clap-probe MODULE fixtures/scan_probe_clap.cpp)
        target_link_libraries(pulp-test-fixture-clap-probe PRIVATE clap)
        set_target_properties(pulp-test-fixture-clap-probe PROPERTIES
            OUTPUT_NAME "PulpScanProbe" PREFIX "" SUFFIX ".clap")
        add_library(pulp-test-fixture-clap-abort MODULE fixtures/scan_probe_clap.cpp)
        target_link_libraries(pulp-test-fixture-clap-abort PRIVATE clap)
        target_compile_definitions(pulp-test-fixture-clap-abort PRIVATE
            PULP_SCAN_FIXTURE_ABORT_ON_INIT=1)
        set_target_properties(pulp-test-fixture-clap-abort PROPERTIES
            OUTPUT_NAME "PulpScanAbort" PREFIX "" SUFFIX ".clap")
        target_compile_definitions(pulp-test-isolated-scanner PRIVATE
            PULP_SCAN_FIXTURE_PROBE_CLAP="$<TARGET_FILE:pulp-test-fixture-clap-probe>"
            PULP_SCAN_FIXTURE_ABORT_CLAP="$<TARGET_FILE:pulp-test-fixture-clap-abort>")
        add_dependencies(pulp-test-isolated-scanner
            pulp-test-fixture-clap-probe
            pulp-test-fixture-clap-abort)
    endif()
    catch_discover_tests(pulp-test-isolated-scanner)
endif()
# How the hosts load a plug-in library. The two fixtures get a directory of
# their own, away from the test program.
if(NOT IOS AND NOT ANDROID)
    add_library(pulp-test-dl-shim-leaf SHARED fixtures/dl_shim_library.cpp)
    add_library(pulp-test-dl-shim-dependent MODULE fixtures/dl_shim_library.cpp)
    target_compile_definitions(pulp-test-dl-shim-dependent PRIVATE PULP_DL_SHIM_FIXTURE_DEPENDENT=1)
    target_link_libraries(pulp-test-dl-shim-dependent PRIVATE pulp-test-dl-shim-leaf)
    set_target_properties(pulp-test-dl-shim-leaf pulp-test-dl-shim-dependent PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/dl-shim/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/dl-shim/$<CONFIG>")
    pulp_add_test_suite(pulp-test-dl-shim
        LIBRARIES pulp::host
        COMPILE_DEFINITIONS
            PULP_DL_SHIM_FIXTURE_LEAF_PATH="$<TARGET_FILE:pulp-test-dl-shim-leaf>"
            PULP_DL_SHIM_FIXTURE_DEPENDENT_PATH="$<TARGET_FILE:pulp-test-dl-shim-dependent>")
    pulp_test_spawns(pulp-test-dl-shim pulp-test-dl-shim-dependent)
    # A shared library is not a target that pulp_test_spawns() records.
    add_dependencies(pulp-test-dl-shim pulp-test-dl-shim-leaf)
endif()
# Hosted editor API
pulp_add_test_suite(pulp-test-hosted-editor GROUP pulp-test-group-view-host-hosting
    LIBRARIES pulp::host)
# HostedEditor → WindowHost attachment migration
pulp_add_test_suite(pulp-test-hosted-editor-migration LIBRARIES pulp::view pulp::host)
# CLAP gui-extension negotiation against a fake plugin. Reaches into
# core/host/src for the slot factory that skips dlopen. ObjC++ + Apple-only:
# the negotiation hands the plugin a real NSView parent, and no other platform
# has a WindowHost implementing the native-child seam to parent an editor into.
if(APPLE)
    add_executable(pulp-test-clap-hosted-editor test_clap_hosted_editor.mm)
    target_link_libraries(pulp-test-clap-hosted-editor
        PRIVATE pulp::host clap Catch2::Catch2WithMain "-framework AppKit")
    target_include_directories(pulp-test-clap-hosted-editor PRIVATE ${PULP_ROOT_DIR}/core/host/src)
    catch_discover_tests(pulp-test-clap-hosted-editor)

    # editor_container_adopt_view: the AU-style path where the plug-in RETURNS
    # a view (Cocoa UI) that the host adopts into the shared container, vs the
    # CLAP/VST3 parent-consuming path. Real NSViews.
    add_executable(pulp-test-hosted-editor-container-adopt
        test_hosted_editor_container_adopt.mm)
    target_link_libraries(pulp-test-hosted-editor-container-adopt
        PRIVATE pulp::host Catch2::Catch2WithMain "-framework AppKit")
    catch_discover_tests(pulp-test-hosted-editor-container-adopt)

    # Proves the editor lifecycle is inaudible: a tone-emitting fake plugin
    # renders while the editor opens/resizes/closes, and the audio-analysis
    # metrics catch any dropout, NaN, or clip the editor path introduces.
    add_executable(pulp-test-clap-editor-audio-continuity
        test_clap_editor_audio_continuity.mm harness/rt_allocation_probe.cpp)
    target_link_libraries(pulp-test-clap-editor-audio-continuity
        PRIVATE pulp::host pulp::audio-analysis clap Catch2::Catch2WithMain "-framework AppKit")
    target_include_directories(pulp-test-clap-editor-audio-continuity
        PRIVATE ${PULP_ROOT_DIR}/core/host/src)
    catch_discover_tests(pulp-test-clap-editor-audio-continuity)
endif()
# CFRunLoop cooperation — plugin-mode MainThreadDispatcher
pulp_add_test_suite(pulp-test-cfrunloop-cooperation LIBRARIES pulp::events)
if(APPLE)
    target_link_libraries(pulp-test-cfrunloop-cooperation PRIVATE "-framework CoreFoundation")
endif()
# High-level window classes
pulp_add_test_suite(pulp-test-document-window GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Accessibility announcements
pulp_add_test_suite(pulp-test-announce GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# ARA core type layer
pulp_add_test_suite(pulp-test-ara-types GROUP pulp-test-group-view-host-format
    LIBRARIES pulp::format)
# Processor on_host_transport_changed hook
pulp_add_test_suite(pulp-test-transport-hook GROUP pulp-test-group-view-host-format
    LIBRARIES pulp::format)
# Scan cache
# `slow`: each scenario waits for filesystem mtime resolution
# (~1s each on every platform). Excluded from fast-CI.
pulp_add_test_suite(pulp-test-scan-cache GROUP pulp-test-group-view-host-hosting
    LIBRARIES pulp::host
    LABELS slow)
# Processor memory-pressure hook
pulp_add_test_suite(pulp-test-memory-pressure GROUP pulp-test-group-view-host-format
    LIBRARIES pulp::format)
# iOS background-audio descriptor flag
pulp_add_test_suite(pulp-test-ios-background-audio-flag GROUP pulp-test-group-view-host-format
    LIBRARIES pulp::format)

# MidiBuffer UMP sidecar
pulp_add_test_suite(pulp-test-midi-buffer-ump GROUP pulp-test-group-view-host-midi
    LIBRARIES pulp::midi)
# MidiBuffer SysEx sidecar — full MIDI vocabulary
pulp_add_test_suite(pulp-test-midi-buffer-sysex GROUP pulp-test-group-view-host-midi
    LIBRARIES pulp::midi)
# Win MIDI MIM_LONGDATA SysEx + QPC timestamps. Cross-platform, with
# Windows-only cases guarded by #ifdef _WIN32.
pulp_add_test_suite(pulp-test-winmidi-sysex GROUP pulp-test-group-view-host-midi
    LIBRARIES pulp::midi)
# Port-list diffing + polling notifier (Windows multimedia hotplug) and
# long-SysEx buffer joining. Platform-independent.
pulp_add_test_suite(pulp-test-midi-port-change-watcher GROUP pulp-test-group-view-host-midi
    LIBRARIES pulp::midi)
pulp_add_test_suite(pulp-test-sysex-chunk-assembler GROUP pulp-test-group-view-host-midi
    LIBRARIES pulp::midi)
# WinRT MIDI 2.0 (UMP) backend — W3 (UMP↔MIDI1 + shared sysex7 reassembly + F0..F7 framing; WinRT TU opt-in via PULP_HAS_WINRT_MIDI, #error-guarded off non-Windows).
pulp_add_test_suite(pulp-test-winrt-midi GROUP pulp-test-group-view-host-midi
    LIBRARIES pulp::midi)
# Accessibility provider cross-platform entry
pulp_add_test_suite(pulp-test-accessibility-provider GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# PluginDescriptor validation
pulp_add_test_suite(pulp-test-descriptor-validation GROUP pulp-test-group-view-host-format
    LIBRARIES pulp::format)
# PluginInfo metadata shape
pulp_add_test_suite(pulp-test-plugin-info-metadata GROUP pulp-test-group-view-host-hosting
    LIBRARIES pulp::host)
# A11y role mapping tables — UIA + AT-SPI
pulp_add_test_suite(pulp-test-uia-mapping GROUP pulp-test-group-view-host
    SOURCES ${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/tests/test_uia_mapping.cpp
    LIBRARIES pulp::view)
add_test(NAME uia-provider-contract
    COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/tests/test_uia_provider_contract.py"
            "${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/win/src/accessibility_win_providers.hpp")
set_tests_properties(uia-provider-contract PROPERTIES LABELS "view;host;gate" TIMEOUT 60)
pulp_add_test_suite(pulp-test-atspi-mapping GROUP pulp-test-group-view-host
    SOURCES ${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/tests/test_atspi_mapping.cpp
    LIBRARIES pulp::view)
# Keep the Linux backend fixtures on the platform that owns their headers.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    pulp_add_test_suite(pulp-test-linux-pure-helpers
        SOURCES ${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/tests/test_linux_pure_helpers.cpp
        LIBRARIES pulp::view pulp::platform)
endif()
# The Avahi and libnotify backends against fake libraries. The test includes the
# backend sources to reach their internals, so it is built where they are.
if(UNIX AND NOT APPLE AND NOT ANDROID)
    pulp_add_test_suite(pulp-test-linux-backends
        LIBRARIES pulp::events pulp::platform)
endif()
# ARIA role token -> View::AccessRole (shared by the JS bridge).
pulp_add_test_suite(pulp-test-aria-roles GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# macOS NSAccessibility role table (shared by the window host and the
# plug-in editor host).
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_suite(pulp-test-ns-role-mapping GROUP pulp-test-group-view-host-mac
        SOURCES test_ns_role_mapping.mm
        LIBRARIES pulp::view "-framework AppKit")
endif()
# AudioSystem hotplug base plumbing
pulp_add_test_suite(pulp-test-audio-system-hotplug LIBRARIES pulp::audio)

# WASAPI capture path. Windows-only; cross-platform stub keeps
# CI green elsewhere. Skips at runtime on hosts without a default
# capture endpoint. The source root is on the group's include path.
pulp_add_test_suite(pulp-test-wasapi-input GROUP pulp-test-group-view-host-audio-devices
    LIBRARIES pulp::audio)

# WASAPI share-mode coverage contract. Pins "shared-mode only"
# surface; static_asserts fire on every platform so a Windows-only
# DeviceConfig extension still trips this on macOS/Linux CI.
pulp_add_test_suite(pulp-test-wasapi-share-modes GROUP pulp-test-group-view-host-audio-devices
    LIBRARIES pulp::audio)

# ALSA capture + real device metadata. Linux-only;
# cross-platform stub keeps CI green elsewhere. Skips at runtime on
# hosts without an ALSA-routable default device.
pulp_add_test_suite(pulp-test-alsa-input GROUP pulp-test-group-view-host-audio-devices
    LIBRARIES pulp::audio)

# Conversion of driver-reported PCM capabilities into DeviceInfo lists
# (used by the ALSA backend). Platform-independent.
pulp_add_test_suite(pulp-test-pcm-capabilities GROUP pulp-test-group-view-host-audio-devices
    LIBRARIES pulp::audio)

# Cross-platform device-hotplug monitor. Lives in pulp::runtime so
# both audio (AlsaSystem) and MIDI (AlsaMidiSystem) share it; libudev is the
# Linux backend, no-op elsewhere — so this test runs on every platform.
add_executable(pulp-test-udev-monitor test_udev_monitor.cpp)
target_link_libraries(pulp-test-udev-monitor PRIVATE pulp::runtime Catch2::Catch2WithMain)
target_include_directories(pulp-test-udev-monitor PRIVATE ${CMAKE_SOURCE_DIR})
catch_discover_tests(pulp-test-udev-monitor)

# JACK device-enumeration contract. Registered only when CMake
# detected a JACK dev package and compiled the backend into pulp-audio — the
# test calls JackSystem symbols that exist only in that configuration, and it
# is the regression guard for the enumerate_devices() build break.
if(PULP_JACK_AVAILABLE)
    add_executable(pulp-test-jack-device test_jack_device.cpp)
    target_link_libraries(pulp-test-jack-device PRIVATE pulp::audio Catch2::Catch2WithMain)
    target_include_directories(pulp-test-jack-device PRIVATE ${CMAKE_SOURCE_DIR})
    target_compile_definitions(pulp-test-jack-device PRIVATE PULP_HAS_JACK=1)
    catch_discover_tests(pulp-test-jack-device)
endif()
# Processor on_host_tempo_changed hook.
pulp_add_test_suite(pulp-test-tempo-hook GROUP pulp-test-group-view-host-format
    LIBRARIES pulp::format)
# Resizable plugin shell.
pulp_add_test_suite(pulp-test-resizable-shell GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Background scanner.
pulp_add_test_suite(pulp-test-background-scanner GROUP pulp-test-group-view-host-hosting
    LIBRARIES pulp::host)

# Right-click routing + root->local coordinate conversion shared by the window
# hosts (test/test_pointer_dispatch.cpp).
# Pointer dispatch, split into four focused suites (WAH-7). The single file
# was ~1,370 lines spanning focus, coordinate mapping, delivery/capture/
# reentrancy, and gestures — four subjects with four reasons to change, where a
# failure in one told you little about where to look. Fixtures stayed LOCAL to
# each suite rather than moving to a shared helper.
pulp_add_test_suite(pulp-test-pointer-focus-lifecycle GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-pointer-coordinate-mapping GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-pointer-coalescer GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# The host-side half of coalescing — fail-safe, one-dirty-edge-per-run, the
# flush-before-transition ordering, and the summed relative delta. Portable, so
# the rules the macOS plug-in editor host relies on are covered on the required
# gate without a window.
pulp_add_test_suite(pulp-test-host-drag-coalescer GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-pointer-delivery GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
pulp_add_test_suite(pulp-test-pointer-gestures GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Input contract of a disabled view: no key/text/gesture/hover-enter/press/
# drag/double-click, but the release and exit that finish an interaction in
# progress still arrive (test/test_disabled_input_contract.cpp).
pulp_add_test_suite(pulp-test-disabled-input-contract GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Modifier-key change notifications to the focused view and to the view a
# pointer drag is captured by (test/test_modifier_keys_changed.cpp).
pulp_add_test_suite(pulp-test-modifier-keys-changed GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Focus cause, :focus-visible and :focus-within, and the descendant-focus
# notification delivered to every ancestor (test/test_focus_cause.cpp).
pulp_add_test_suite(pulp-test-focus-cause GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# Hover re-evaluated after content moves under a stationary pointer
# (test/test_stationary_hover.cpp).
pulp_add_test_suite(pulp-test-stationary-hover GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)
# The Windows editor's input state machine. Deliberately NOT gated on WIN32:
# win_plugin_input_router.hpp carries no <windows.h> dependency precisely so its
# re-entrancy and capture rules run on the required macOS gate.
pulp_add_test_suite(pulp-test-win-plugin-input-router GROUP pulp-test-group-view-host
    SOURCES ${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/tests/test_win_plugin_input_router.cpp
    LIBRARIES pulp::view)

# Windows plug-in editor host: LPARAM coordinate unpacking, physical->logical
# scaling, WPARAM modifier mapping, and the GPU surface attach/detach contract
# (integrations/legacy-platform-hosts/tests/test_win_pointer_input.cpp). Deliberately NOT gated on WIN32; the
# logic is HWND-free precisely so it runs on the required macOS gate.
pulp_add_test_suite(pulp-test-win-pointer-input GROUP pulp-test-group-view-host
    SOURCES ${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/tests/test_win_pointer_input.cpp
    LIBRARIES pulp::view)

# Headless characterization of the hosting/DAW input stack — mouse down/up/click
# routing, keyboard focus protocol, and overlay/popup lifecycle — that the
# window hosts drive. Anchors the S11 (root-owned interaction context) and S31
# (portable mouse down/up dispatch) refactors under pulp #6223
# (test/test_hosting_input_smoke.cpp).
pulp_add_test_suite(pulp-test-hosting-input-smoke GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# Multi-instance ISOLATION proof for S11 (pulp #6223): two independent root
# View trees in one process must not share a focus slot, active overlay, open
# popup, or overlay paint queue. This is the delta the root-owned interaction
# context delivers — it cannot be expressed with the pre-S11 process-wide
# statics (test/test_interaction_multiinstance.cpp).
pulp_add_test_suite(pulp-test-interaction-multiinstance GROUP pulp-test-group-view-host
    LIBRARIES pulp::view)

# Three REAL plugin instances — a MIDI effect, an instrument, and an audio
# effect — alive in one process at the same time, the shape macOS gives a DAW
# that loads a product family into one shared AUHostingServiceXPC. Covers what
# the two suites above stop short of: live `Processor`s with their own state and
# concurrent render threads, three editors painting side by side, and the
# pointer-ROUTING verbs the hosts call (which read the process-global popup
# mirror, not just the per-root slots) (test/test_multi_plugin_coexistence.cpp).
pulp_add_test_suite(pulp-test-multi-plugin-coexistence GROUP pulp-test-group-view-host-format-view
    LIBRARIES pulp::view pulp::format pulp::state pulp::audio pulp::midi)

# Browser (Emscripten) window host: the CSS-pixel <-> root coordinate mapping,
# the HiDPI backing-store rule, browser-event translation, and View-tree routing
# from pulp/view/web/web_event_translate.hpp. Header-only and
# Emscripten-free by design, so it runs on every native host; the live canvas
# host is proven by the web-UI headless-Chrome pixel fixture.
pulp_add_test_suite(pulp-test-window-host-web GROUP pulp-test-group-view-host
    SOURCES ${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/tests/test_window_host_web.cpp
    LIBRARIES pulp::view)

# The stage classifier behind tools/editor-open/editor_open_oop_probe.mm (what
# a host window showed while an editor opened). Pure C++, every platform.
pulp_add_test_suite(pulp-test-editor-open-stages
    INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/../tools/editor-open
    LABELS "view;editor-open;tools")

# View-core must remain independent of product audio/host edges, the view
# umbrellas carry the host-free audio widgets but never the host-linked graph
# editor, and the audio widgets never reach pulp::host. The source lint excludes
# core/view/audio, whose targets own the audio-dependent headers.
pulp_test_retired_in_vellum_mode(pulp-view-core-audio-free _pulp_retired)
if(TARGET pulp-view-core AND TARGET pulp-view AND TARGET pulp-view-audio AND TARGET pulp-view-platform
        AND NOT _pulp_retired)
    # Each target's LINK_LIBRARIES, read after the whole configure has run so a
    # link added by any later directory is seen. The file sets one variable per
    # target, with the list joined by "|".
    set(_pulp_view_boundary_links_file "${CMAKE_CURRENT_BINARY_DIR}/view-boundary-links.cmake")
    function(_pulp_record_view_boundary_links output)
        set(_content "")
        foreach(_pair
                "pulp-view-core;PULP_VIEW_CORE_LINKS"
                "pulp-view;PULP_VIEW_LINKS"
                "pulp-view-native;PULP_VIEW_NATIVE_LINKS"
                "pulp-view-platform;PULP_VIEW_PLATFORM_LINKS"
                "pulp-view-audio;PULP_VIEW_AUDIO_LINKS")
            list(GET _pair 0 _target)
            list(GET _pair 1 _var)
            get_target_property(_links ${_target} LINK_LIBRARIES)
            if(NOT _links)
                set(_links "")
            endif()
            string(REPLACE ";" "|" _links "${_links}")
            string(APPEND _content "set(${_var} [==[${_links}]==])\n")
        endforeach()
        file(WRITE "${output}" "${_content}")
    endfunction()
    cmake_language(EVAL CODE "
        cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]]
            CALL _pulp_record_view_boundary_links
                [[${_pulp_view_boundary_links_file}]])")
    # pulp-view-audio's own INTERFACE_COMPILE_DEFINITIONS, read after the whole
    # configure has run so a definition added anywhere is seen. The only one it
    # may publish is the widgets.hpp compatibility gate; the design-import binder
    # switch stays PRIVATE so consumer headers do not depend on it.
    set(_pulp_view_audio_interface_definitions_file
        "${CMAKE_CURRENT_BINARY_DIR}/view-audio-interface-definitions.txt")
    # A definition can also arrive as a -D in INTERFACE_COMPILE_OPTIONS, so the
    # options are recorded beside the definitions.
    function(_pulp_record_view_audio_interface_definitions output)
        get_target_property(_definitions pulp-view-audio INTERFACE_COMPILE_DEFINITIONS)
        if(NOT _definitions)
            set(_definitions "")
        endif()
        file(WRITE "${output}" "${_definitions}")
        get_target_property(_options pulp-view-audio INTERFACE_COMPILE_OPTIONS)
        if(NOT _options)
            set(_options "")
        endif()
        file(WRITE "${output}.options" "${_options}")
    endfunction()
    # Deferred arguments are expanded when the call runs, in the top-level
    # scope, so the path is baked in here.
    cmake_language(EVAL CODE "
        cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]]
            CALL _pulp_record_view_audio_interface_definitions
                [[${_pulp_view_audio_interface_definitions_file}]])")
    add_test(NAME pulp-view-core-audio-free
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            "-DPULP_VIEW_BOUNDARY_LINKS_FILE=${_pulp_view_boundary_links_file}"
            "-DPULP_VELLUM_POLICY=${CMAKE_SOURCE_DIR}/tools/scripts/vellum_policy.json"
            "-DPULP_VIEW_AUDIO_INTERFACE_DEFINITIONS_FILE=${_pulp_view_audio_interface_definitions_file}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_view_core_audio_free.cmake)
    # It reads the link and definition interfaces CMake records for these
    # targets, not an artifact of them.
    set_tests_properties(pulp-view-core-audio-free PROPERTIES LABELS "pr;view;gate"
        PULP_SELECT_WITH_TARGETS "pulp-view-core;pulp-view-audio")
endif()

# The include half of the same boundary: no core/view source outside
# core/view/audio may reach an audio, signal, host, midi, format, timebase,
# graph, playback, content or sample-bank header, or an audio widget's header,
# in any spelling (angle, quoted, #import, relative).
# The self-test plants each spelling and must turn red.
add_test(NAME pulp-view-core-include-boundary
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/include_boundary.py"
        --boundary view-core --root "${CMAKE_SOURCE_DIR}")
add_test(NAME pulp-view-core-include-boundary-negative-contract
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_include_boundary.py")
set_tests_properties(pulp-view-core-include-boundary
    pulp-view-core-include-boundary-negative-contract
    PROPERTIES LABELS "pr;view;gate" TIMEOUT 60)

# widgets.hpp declares the audio widgets only behind PULP_VIEW_HAS_AUDIO_WIDGETS,
# which pulp::view-audio alone publishes. Compile probes with each extracted
# unit's own include directories and definitions (as the build computes them)
# and with a pulp::view-audio consumer's, in a separate configure.
pulp_test_retired_in_vellum_mode(pulp-view-audio-widgets-gate _pulp_retired)
if(TARGET pulp-view-audio AND TARGET pulp-view-core AND NOT _pulp_retired)
    set(_widgets_gate_targets pulp-view-core)
    foreach(_widgets_gate_target pulp-view-script pulp-design-import)
        if(TARGET ${_widgets_gate_target})
            list(APPEND _widgets_gate_targets ${_widgets_gate_target})
        endif()
    endforeach()
    set(_widgets_gate_content "set(WIDGETS_GATE_EXTRACTED_TARGETS ${_widgets_gate_targets})\n")
    foreach(_widgets_gate_target IN LISTS _widgets_gate_targets)
        string(APPEND _widgets_gate_content
            "set(WIDGETS_GATE_${_widgets_gate_target}_INCLUDES [==[$<TARGET_PROPERTY:${_widgets_gate_target},INCLUDE_DIRECTORIES>]==])\n"
            "set(WIDGETS_GATE_${_widgets_gate_target}_DEFINITIONS [==[$<TARGET_PROPERTY:${_widgets_gate_target},COMPILE_DEFINITIONS>]==])\n")
    endforeach()
    string(APPEND _widgets_gate_content
        "set(WIDGETS_GATE_AUDIO_INCLUDES [==[$<TARGET_PROPERTY:pulp-view-audio,INTERFACE_INCLUDE_DIRECTORIES>]==])\n"
        "set(WIDGETS_GATE_AUDIO_DEFINITIONS [==[$<TARGET_PROPERTY:pulp-view-audio,INTERFACE_COMPILE_DEFINITIONS>]==])\n")
    file(GENERATE
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/view-audio-widgets-gate-$<CONFIG>.cmake"
        CONTENT "${_widgets_gate_content}")
    add_test(NAME pulp-view-audio-widgets-gate
        COMMAND ${CMAKE_COMMAND}
            "-DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}"
            "-DPULP_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DFLAGS_FILE=${CMAKE_CURRENT_BINARY_DIR}/view-audio-widgets-gate-$<CONFIG>.cmake"
            "-DGENERATOR=${CMAKE_GENERATOR}"
            "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
            "-DOSX_SYSROOT=${CMAKE_OSX_SYSROOT}"
            "-DOSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_view_audio_widgets_gate.cmake")
    # FLAGS_FILE is generated from these targets' include and definition
    # properties, so the test reads the targets, not an artifact of them.
    set_tests_properties(pulp-view-audio-widgets-gate PROPERTIES
        LABELS "pr;view;gate" TIMEOUT 300
        PULP_SELECT_WITH_TARGETS "${_widgets_gate_targets};pulp-view-audio")
endif()

# Explicit registration without the build-tree convenience shim: the support
# library links pulp::view-audio PRIVATE, which does not forward the shim's
# INTERFACE_SOURCES to the executable, so the only registration is the explicit
# call. The executable fails if anything registered before main().
pulp_test_retired_in_vellum_mode(pulp-test-audio-registration _pulp_retired)
if(TARGET pulp-view-audio AND NOT _pulp_retired)
    add_library(pulp-test-audio-registration-support STATIC
        support/audio_registration_check.cpp)
    target_link_libraries(pulp-test-audio-registration-support PRIVATE pulp::view-audio)
    add_executable(pulp-test-audio-registration test_audio_registration_main.cpp)
    target_link_libraries(pulp-test-audio-registration PRIVATE
        pulp-test-audio-registration-support)
    add_test(NAME pulp-test-audio-registration COMMAND pulp-test-audio-registration)
    set_tests_properties(pulp-test-audio-registration PROPERTIES LABELS "pr;view;gate")
endif()

# The two deferred view-audio seam debts and their pending Vellum-package
# inertness proof must describe the headers as they are.
add_test(NAME view-audio-seam-debts
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/view_audio_seam_debts.py"
        --root "${CMAKE_SOURCE_DIR}")
set_tests_properties(view-audio-seam-debts PROPERTIES LABELS "pr;view;gate" TIMEOUT 60)

# G2h Pulp C: the remaining audio widget implementations and public headers
# belong to pulp-view-audio.  This source-level check complements the target
# link and include-boundary checks above; a clean link list alone cannot prove
# that a moved file was not silently re-added to view-core.
add_test(NAME pulp-view-audio-carve
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_view_audio_carve.py"
        --root "${CMAKE_SOURCE_DIR}")
set_tests_properties(pulp-view-audio-carve PROPERTIES LABELS "pr;view;gate" TIMEOUT 60)

# The symbol half: neither header nor link checks see an object that needs
# another library's code (a dynamic_cast to Meter compiles against a view-core
# header but needs Meter's typeinfo from pulp-view-audio). This reads the
# archives. view-script and design-import still bind audio widgets directly;
# those edges are tracked debts, removed by the audio-widget seam (P19).
pulp_tests_retired_in_vellum_mode(_pulp_retired
    pulp-view-audio-symbol-floor pulp-view-audio-symbol-floor-negative-contract)
if(NOT WIN32 AND TARGET pulp-view-audio AND TARGET pulp-view-script AND TARGET pulp-design-import
        AND NOT _pulp_retired)
    add_test(NAME pulp-view-audio-symbol-floor
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/archive_symbol_closure_check.py"
            --nm "${CMAKE_NM}"
            --forbidden "$<TARGET_FILE:pulp-view-audio>" --forbidden-defines any
            --weak-rtti-contamination --no-control
            --check "view-core=$<TARGET_FILE:pulp-view-core>"
            --check "view-script=$<TARGET_FILE:pulp-view-script>"
            --check "design-import=$<TARGET_FILE:pulp-design-import>"
)
    add_test(NAME pulp-view-audio-symbol-floor-negative-contract
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_view_audio_symbol_floor.py")
    set_tests_properties(pulp-view-audio-symbol-floor
        pulp-view-audio-symbol-floor-negative-contract
        PROPERTIES LABELS "pr;view;gate" TIMEOUT 60)
    # --weak-rtti-contamination reads ownership through c++filt or
    # llvm-cxxfilt. A host with neither on PATH exits 77 and says so; a
    # demangler that is there but reads nothing still fails.
    set_tests_properties(pulp-view-audio-symbol-floor PROPERTIES SKIP_RETURN_CODE 77)
    # The negative contract reads the floor's registered command back from
    # ctest, so the flags it checks are the ones that actually run.
    set_tests_properties(pulp-view-audio-symbol-floor-negative-contract
        PROPERTIES ENVIRONMENT "PULP_CTEST_BUILD_DIR=${CMAKE_BINARY_DIR}")
endif()

# The platform plug-in editor hosts, the frame pipeline and the PluginViewHost
# factory registration build in the Pulp-kept pulp-view-tooling target,
# and the abstract contract stays in view-core. The seam test links view-core
# alone and drives a host through the View back-pointer; the symbol floor reads
# the archives, because an edge-closed view-core can still hold an object (an
# Objective-C category on a hosted editor view, say) that needs tooling's code.
pulp_test_retired_in_vellum_mode(pulp-test-view-core-plugin-host-seam _pulp_retired)
if(NOT _pulp_retired)
    add_executable(pulp-test-view-core-plugin-host-seam test_view_core_plugin_host_seam.cpp)
    target_link_libraries(pulp-test-view-core-plugin-host-seam
        PRIVATE pulp::view-core Catch2::Catch2WithMain)
    catch_discover_tests(pulp-test-view-core-plugin-host-seam
        PROPERTIES LABELS "pr;view")
endif()
pulp_test_retired_in_vellum_mode(pulp-view-tooling-symbol-floor _pulp_retired)
if(NOT WIN32 AND TARGET pulp-view-tooling AND TARGET pulp-canvas AND NOT _pulp_retired)
    add_test(NAME pulp-view-tooling-symbol-floor
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/archive_symbol_closure_check.py"
            --nm "${CMAKE_NM}"
            --subject "$<TARGET_FILE:pulp-view-core>"
            --forbidden "$<TARGET_FILE:pulp-view-tooling>"
            --control "$<TARGET_FILE:pulp-canvas>")
    set_tests_properties(pulp-view-tooling-symbol-floor
        PROPERTIES LABELS "pr;view;gate" TIMEOUT 60)
endif()

# The shared probe launch guard's decisions, independent of how ctest started.
if(PROJECT_IS_TOP_LEVEL AND NOT WIN32)
    add_executable(pulp-test-probe-guard ${CMAKE_SOURCE_DIR}/tools/probe-guard/test_probe_guard.c)
    target_link_libraries(pulp-test-probe-guard PRIVATE pulp-probe-guard)
    add_test(NAME probe-guard-decisions COMMAND pulp-test-probe-guard)
    set_tests_properties(probe-guard-decisions PROPERTIES LABELS "tools" TIMEOUT 30)
endif()

# pulp-host-lane-probe (tools/editor-open/host_lane_probe.mm) must refuse to
# run without plug-ins and must report an unloadable bundle as a setup error
# (exit 2), never as written observations. The functional lane needs built
# example bundles and is driven by the Vellum parity host lane.
if(APPLE AND NOT IOS AND TARGET pulp::host AND PROJECT_IS_TOP_LEVEL)
    add_test(NAME host-lane-probe-requires-plugins
        COMMAND sh -c "\"$1\" >/dev/null 2>&1; test $? -eq 2" sh $<TARGET_FILE:pulp-host-lane-probe>)
    add_test(NAME host-lane-probe-unloadable-bundle-is-setup-error
        COMMAND sh -c "out=$(\"$1\" --plugin /nonexistent/Missing.clap --out \"$2\" 2>&1); rc=$?; test $rc -eq 2 && printf '%s' \"$out\" | grep -q 'load /nonexistent/Missing.clap failed' && test ! -e \"$2/host-observation.json\""
            sh $<TARGET_FILE:pulp-host-lane-probe> ${CMAKE_CURRENT_BINARY_DIR}/host-lane-probe-missing)
    # ctest runs over ssh on CI's VM runners and the build gates, so the probe's
    # launch guard (tools/probe-guard) would refuse; the marker waives it here.
    set_tests_properties(host-lane-probe-requires-plugins host-lane-probe-unloadable-bundle-is-setup-error
        PROPERTIES LABELS "view;editor-open;tools" TIMEOUT 60
        ENVIRONMENT "PULP_PROBE_UNATTENDED=1")
endif()

# editor_ab.py (tools/editor-open): every gate passes a well-behaved candidate and fails the
# defect it exists to catch, on synthetic probe runs. pulp-editor-ab-probe must refuse to run
# without a plug-in (exit 2) and report an unloadable bundle as a load failure (exit 3) without
# writing observations.
if(APPLE AND NOT IOS AND PROJECT_IS_TOP_LEVEL)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME editor-endurance-unit
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/editor-open/test_editor_endurance.py)
        set_tests_properties(editor-endurance-unit PROPERTIES LABELS "view;editor-open;tools" TIMEOUT 120)
        add_test(NAME editor-ab-gates
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/editor-open/test_editor_ab.py)
        # The suite is pure-Python signal maths, CPU-bound: keep the per-sample loops in C (null_energies).
        set_tests_properties(editor-ab-gates PROPERTIES LABELS "view;editor-open;tools" TIMEOUT 120)
    endif()
    # The probe target is defined later (tools/editor-open); test on the same condition it uses.
    if(TARGET clap)
        add_test(NAME editor-ab-probe-requires-plugin
            COMMAND sh -c "\"$1\" >/dev/null 2>&1; test $? -eq 2" sh $<TARGET_FILE:pulp-editor-ab-probe>)
        add_test(NAME editor-ab-probe-unloadable-bundle
            COMMAND sh -c "rm -f \"$2\"; \"$1\" --format clap --plugin /nonexistent/Missing.clap --out \"$2\" >/dev/null 2>&1; test $? -eq 3 && test ! -e \"$2\""
                sh $<TARGET_FILE:pulp-editor-ab-probe> ${CMAKE_CURRENT_BINARY_DIR}/editor-ab-missing.json)
        # The probe's launch guard refuses an ssh-started ctest; the marker waives it.
        set_tests_properties(editor-ab-probe-requires-plugin editor-ab-probe-unloadable-bundle
            PROPERTIES LABELS "view;editor-open;tools" TIMEOUT 60
            ENVIRONMENT "PULP_PROBE_UNATTENDED=1")
        # The probe on its fixture plug-in (tools/editor-open/fixture): each fixture mode plants
        # one behaviour and the named observation must report it. The first test opens no
        # window; the second opens the editor in an off-screen window and is labelled windowed.
        if(Python3_Interpreter_FOUND)
            add_test(NAME editor-ab-probe-fixture
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/editor-open/fixture/test_probe_fixture.py
                    --probe $<TARGET_FILE:pulp-editor-ab-probe>
                    --fixture $<TARGET_FILE:pulp-editor-ab-fixture>)
            set_tests_properties(editor-ab-probe-fixture PROPERTIES
                LABELS "view;editor-open;tools" TIMEOUT 120
                ENVIRONMENT "PULP_PROBE_UNATTENDED=1")
            # Keep the native runs balanced across required tests: 7 input, 8 payload,
            # and 7 bus/wildcard runs, plus the bus group's setup-error control.
            add_test(NAME editor-ab-probe-midi-input-fixture
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/editor-open/fixture/test_probe_fixture.py
                    --case midi_input_drives_notes_in_each_supported_dialect
                    --probe $<TARGET_FILE:pulp-editor-ab-probe>
                    --fixture $<TARGET_FILE:pulp-editor-ab-fixture>)
            add_test(NAME editor-ab-probe-midi-payload-fixture
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/editor-open/fixture/test_probe_fixture.py
                    --case midi_payloads_ports_and_failed_blocks_are_observed
                    --probe $<TARGET_FILE:pulp-editor-ab-probe>
                    --fixture $<TARGET_FILE:pulp-editor-ab-fixture>)
            add_test(NAME editor-ab-probe-midi-bus-fixture
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/editor-open/fixture/test_probe_fixture.py
                    --case midi_only_plugins_report_their_buses_and_notes
                    --case midi_note_on_needs_a_channel_and_key_but_note_off_can_use_wildcards
                    --case audio_note_outputs_and_auxiliary_buses_keep_audio_gating
                    --probe $<TARGET_FILE:pulp-editor-ab-probe>
                    --fixture $<TARGET_FILE:pulp-editor-ab-fixture>)
            set_tests_properties(editor-ab-probe-midi-input-fixture
                editor-ab-probe-midi-payload-fixture editor-ab-probe-midi-bus-fixture PROPERTIES
                LABELS "view;editor-open;tools" TIMEOUT 120
                ENVIRONMENT "PYTHONPATH=${CMAKE_SOURCE_DIR}/tools/editor-open;PULP_PROBE_UNATTENDED=1")
            add_test(NAME editor-ab-probe-startup-overrun-fixture
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/editor-open/fixture/test_probe_fixture.py
                    --case startup_overrun_is_counted_outside_steps
                    --probe $<TARGET_FILE:pulp-editor-ab-probe>
                    --fixture $<TARGET_FILE:pulp-editor-ab-fixture>)
            set_tests_properties(editor-ab-probe-startup-overrun-fixture PROPERTIES
                LABELS "view;editor-open;tools" TIMEOUT 60
                ENVIRONMENT "PULP_PROBE_UNATTENDED=1")
            add_test(NAME editor-ab-probe-fixture-windowed
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tools/editor-open/fixture/test_probe_fixture.py
                    --windowed --probe $<TARGET_FILE:pulp-editor-ab-probe>
                    --fixture $<TARGET_FILE:pulp-editor-ab-fixture>)
            # Without a logged-in GUI session the windowed cases report a skip (77), never a pass.
            # They open and drive a real editor many times, which takes minutes, so they run in
            # the slow lane rather than on the per-PR gate.
            set_tests_properties(editor-ab-probe-fixture-windowed PROPERTIES
                LABELS "view;editor-open;tools;windowed;slow" TIMEOUT 300 SKIP_RETURN_CODE 77
                ENVIRONMENT "PULP_PROBE_UNATTENDED=1")
        endif()
    endif()
endif()

if(WIN32 AND PROJECT_IS_TOP_LEVEL AND TARGET clap)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME editor-ab-win-judge
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/editor-open/test_editor_ab_win.py)
        set_tests_properties(editor-ab-win-judge PROPERTIES LABELS "view;editor-open;tools" TIMEOUT 30)
        add_test(NAME editor-ab-win-probe-fixture
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/editor-open/fixture/test_probe_fixture_win.py
                --probe $<TARGET_FILE:pulp-editor-ab-probe>
                --fixture $<TARGET_FILE:pulp-editor-ab-fixture>)
        set_tests_properties(editor-ab-win-probe-fixture PROPERTIES
            LABELS "view;editor-open;tools;windowed" TIMEOUT 120)
    endif()
endif()

# Exact CLAP descriptor selection uses a hermetic multi-descriptor factory.
if(PULP_HAS_CLAP AND NOT IOS AND NOT ANDROID)
    add_library(pulp-test-fixture-clap-identity MODULE fixtures/clap_identity/plugin.cpp)
    target_link_libraries(pulp-test-fixture-clap-identity PRIVATE clap)
    set_target_properties(pulp-test-fixture-clap-identity PROPERTIES
        PREFIX "" SUFFIX ".clap")
    add_executable(pulp-test-clap-identity test_clap_identity.cpp)
    target_link_libraries(pulp-test-clap-identity PRIVATE pulp::host Catch2::Catch2WithMain)
    target_compile_definitions(pulp-test-clap-identity PRIVATE
        PULP_CLAP_IDENTITY_FIXTURE="$<TARGET_FILE:pulp-test-fixture-clap-identity>"
        PULP_CLAP_IDENTITY_WORKER="$<TARGET_FILE:pulp-scan-worker>")
    add_dependencies(pulp-test-clap-identity pulp-test-fixture-clap-identity pulp-scan-worker)
    # Every CLAP plugin exports the same C symbol, `clap_entry`, by ABI. This
    # test copies the one fixture to several paths and loads more than one of
    # them in the scan worker, so under ASan the copies' identical globals are
    # reported as an odr-violation. That is a property of the CLAP ABI, not a
    # bug in the host or the fixture, and a no_sanitize attribute does not
    # affect the check. Turn off only the ODR check for this test; every other
    # ASan check stays on. The scan worker inherits the environment.
    catch_discover_tests(pulp-test-clap-identity
        PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_odr_violation=0:detect_leaks=0:halt_on_error=1")
endif()

if(PULP_HAS_SDL3)
    pulp_tests_retired_in_vellum_mode(_pulp_retired pulp-test-sdl-native-input sdl-native-input)
    if(NOT _pulp_retired)
        add_executable(pulp-test-sdl-native-input test_sdl_native_input.cpp)
        target_link_libraries(pulp-test-sdl-native-input PRIVATE pulp::view-core SDL3::SDL3-static)
        add_test(NAME sdl-native-input COMMAND pulp-test-sdl-native-input)
        set_tests_properties(sdl-native-input PROPERTIES LABELS "view;host;gate" TIMEOUT 30)
    endif()
endif()
